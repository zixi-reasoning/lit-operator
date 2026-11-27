/*
 * litabi — the LIT ABI exposed to the embedded Python world.
 *
 * The top-level unit is the Python code-unit stream, not an opcode
 * trace.  Python compiles source with compile(); litabi.code_units()
 * turns the resulting code object into 16-bit units; litabi.run()
 * advances those units on the quartz clock (CLOCK_MONOTONIC), one F^64
 * tick per clock edge.  The embedded Python backend keeps scheduling
 * whatever it wants; this ABI only freezes/controls the top-level code
 * execution and inherits the system clock.
 */
#define _GNU_SOURCE
#include <Python.h>

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "lit_core.h"

static uint64_t next_tick_ns;
static uint64_t tick_period_ns;
static uint64_t tick_count;

static void arm_clock(unsigned hz)
{
    struct timespec now;

    if (hz == 0) {
        hz = 1000;
    }
    tick_period_ns = 1000000000ULL / hz;
    if (tick_period_ns == 0) {
        tick_period_ns = 1;
    }
    clock_gettime(CLOCK_MONOTONIC, &now);
    next_tick_ns = (uint64_t)now.tv_sec * 1000000000ULL +
                   (uint64_t)now.tv_nsec + tick_period_ns;
}

/* Wait for the next quartz edge; one call is one clock period. */
static void wait_tick(void)
{
    struct timespec ts;

    if (tick_period_ns == 0) {
        arm_clock(1000);
    }
    ts.tv_sec = (time_t)(next_tick_ns / 1000000000ULL);
    ts.tv_nsec = (long)(next_tick_ns % 1000000000ULL);
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) != 0) {
        /* EINTR: wait for the same absolute edge. */
    }
    next_tick_ns += tick_period_ns;
    tick_count++;
}

static PyObject *abi_clock_ns(PyObject *self, PyObject *args)
{
    struct timespec ts;

    (void)self;
    (void)args;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return PyLong_FromLongLong((long long)ts.tv_sec * 1000000000LL +
                               (long long)ts.tv_nsec);
}

static PyObject *abi_wait_tick(PyObject *self, PyObject *args)
{
    unsigned hz = 1000;

    (void)self;
    if (!PyArg_ParseTuple(args, "|I", &hz)) {
        return NULL;
    }
    arm_clock(hz);
    wait_tick();
    return PyLong_FromUnsignedLongLong(tick_count);
}

static PyObject *abi_code_units(PyObject *self, PyObject *obj)
{
    PyObject *code = obj;
    PyObject *list;
    Py_ssize_t n, units;
    const unsigned char *bytes;

    (void)self;
    if (PyObject_HasAttrString(obj, "co_code")) {
        code = PyObject_GetAttrString(obj, "co_code");
        if (!code) {
            return NULL;
        }
    } else {
        Py_INCREF(code);
    }
    if (!PyBytes_Check(code)) {
        Py_DECREF(code);
        PyErr_SetString(PyExc_TypeError,
                        "litabi.code_units: code object or bytes required");
        return NULL;
    }
    bytes = (const unsigned char *)PyBytes_AS_STRING(code);
    n = PyBytes_GET_SIZE(code);
    units = (n + 1) / 2;
    list = PyList_New(units);
    if (!list) {
        Py_DECREF(code);
        return NULL;
    }
    for (Py_ssize_t i = 0; i < units; i++) {
        unsigned word = bytes[2 * i];
        if (2 * i + 1 < n) {
            word |= (unsigned)bytes[2 * i + 1] << 8;
        }
        PyList_SET_ITEM(list, i, PyLong_FromUnsignedLong(word));
    }
    Py_DECREF(code);
    return list;
}

/*
 * run(units, hz=1000, max_ticks=0) -> dict
 *
 * The top-level code units are the initial LIT state, wired as the
 * forward shift graph.  Each clock edge applies one F^64 tick.  Returns
 * the tick count, the final distances and the halt flag.  Python's own
 * scheduling inside the backend is untouched.
 */
static PyObject *abi_run(PyObject *self, PyObject *args)
{
    PyObject *seq, *fast = NULL, *result = NULL, *dist = NULL;
    PyObject *callback = NULL;
    unsigned hz = 1000;
    unsigned long long max_ticks = 0;
    uint64_t *state = NULL, *gain = NULL, *weight = NULL;
    uint32_t *src = NULL;
    lit_machine m;
    Py_ssize_t n;
    int halted = 0, ready = 0;

    (void)self;
    if (!PyArg_ParseTuple(args, "O|IKO", &seq, &hz, &max_ticks,
                          &callback)) {
        return NULL;
    }
    if (callback == Py_None) {
        callback = NULL;
    }
    if (callback && !PyCallable_Check(callback)) {
        PyErr_SetString(PyExc_TypeError,
                        "litabi.run: frame callback must be callable");
        return NULL;
    }
    fast = PySequence_Fast(seq, "litabi.run: sequence of code units");
    if (!fast) {
        return NULL;
    }
    n = PySequence_Fast_GET_SIZE(fast);
    if (n == 0) {
        PyErr_SetString(PyExc_ValueError, "litabi.run: empty code units");
        Py_DECREF(fast);
        return NULL;
    }
    state = calloc((size_t)n, sizeof(uint64_t));
    src = malloc((size_t)n * sizeof(uint32_t));
    gain = malloc((size_t)n * sizeof(uint64_t));
    weight = malloc((size_t)n * sizeof(uint64_t));
    if (!state || !src || !gain || !weight) {
        PyErr_NoMemory();
        goto out;
    }
    for (Py_ssize_t i = 0; i < n; i++) {
        unsigned long v = PyLong_AsUnsignedLong(
            PySequence_Fast_GET_ITEM(fast, i));
        if (PyErr_Occurred()) {
            goto out;
        }
        state[i] = v & 0xffff;
        src[i] = i ? (uint32_t)(i - 1) : 0;
        gain[i] = 1;
        weight[i] = 1;
    }
    if (lit_machine_init(&m, state, (uint32_t)n, 1, 16) != 0) {
        PyErr_SetString(PyExc_RuntimeError, "litabi.run: machine init");
        goto out;
    }
    ready = 1;
    if (lit_machine_graph(&m, src, gain, weight, -1) != 0) {
        PyErr_SetString(PyExc_RuntimeError, "litabi.run: graph");
        lit_machine_free(&m);
        ready = 0;
        goto out;
    }
    arm_clock(hz);
    for (unsigned long long t = 0;
         max_ticks == 0 || t < max_ticks; t++) {
        wait_tick();
        lit_machine_step(&m);
        if (callback) {
            PyObject *frame = PyList_New(n);
            PyObject *dist_obj = PyLong_FromUnsignedLongLong(m.dist[0]);
            PyObject *args3, *ret;
            if (!frame || !dist_obj) {
                Py_XDECREF(frame);
                Py_XDECREF(dist_obj);
                goto out;
            }
            for (Py_ssize_t i = 0; i < n; i++) {
                PyList_SET_ITEM(frame, i,
                                PyLong_FromUnsignedLongLong(
                                    (unsigned long long)m.V[i]));
            }
            args3 = Py_BuildValue("(KOO)",
                                  (unsigned long long)tick_count, frame,
                                  dist_obj);
            Py_DECREF(frame);
            Py_DECREF(dist_obj);
            if (!args3) {
                goto out;
            }
            ret = PyObject_CallObject(callback, args3);
            Py_DECREF(args3);
            if (!ret) {
                goto out;
            }
            Py_DECREF(ret);
        }
        if (m.dist[0] == 0) {
            halted = 1;
            break;
        }
    }
    dist = PyLong_FromUnsignedLongLong(m.dist[0]);
    result = PyDict_New();
    if (dist && result) {
        PyDict_SetItemString(result, "ticks",
                             PyLong_FromUnsignedLongLong(tick_count));
        PyDict_SetItemString(result, "dist", dist);
        PyDict_SetItemString(result, "halted",
                             PyBool_FromLong(halted));
    }
    lit_machine_free(&m);
    ready = 0;

out:
    if (ready) {
        lit_machine_free(&m);
    }
    Py_XDECREF(fast);
    Py_XDECREF(dist);
    free(state);
    free(src);
    free(gain);
    free(weight);
    return result;
}

static PyMethodDef litabi_methods[] = {
    { "clock_ns", abi_clock_ns, METH_NOARGS,
      "Monotonic (quartz-driven) nanoseconds." },
    { "wait_tick", abi_wait_tick, METH_VARARGS,
      "Wait for the next clock edge at HZ (default 1000)." },
    { "code_units", abi_code_units, METH_O,
      "Turn a code object (or co_code bytes) into 16-bit LIT units." },
    { "run", abi_run, METH_VARARGS,
      "run(units, hz=1000, max_ticks=0, frame_cb=None): advance the "
      "top-level code units on the quartz clock, one F^64 tick per edge; "
      "frame_cb(tick, state, dist) receives every frame for writeback." },
    { NULL, NULL, 0, NULL }
};

static struct PyModuleDef litabi_module = {
    PyModuleDef_HEAD_INIT,
    "litabi",
    "LIT ABI: quartz clock, top-level code units, clock-driven F^64.",
    -1,
    litabi_methods,
};

PyMODINIT_FUNC PyInit_litabi(void)
{
    return PyModule_Create(&litabi_module);
}
