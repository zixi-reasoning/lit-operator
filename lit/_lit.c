/*
 * lit/_lit.c — LIT Machine as a CPython extension.
 *
 * One tick is four steps, in this order:
 *
 *   1. snapshot:  old[i] = V[i]
 *   2. transition: next[i] = old[src[i]] * gain[i]
 *   3. reduction:  d += weight[i] * popcount(old[i] & ~next[i])
 *   4. commit:     V[i] = next[i]
 *
 * The reduction is the strict-less Hamming: it counts only the bits that
 * turned OFF, old=1 -> next=0.  The integer-lattice iteration only ever
 * goes strictly down (there is no <=, hence no self-connection loop); a
 * self-edge or an increase contributes d=0, which is the natural halt.
 *
 * The graph (src/gain/weight) lives in the same machine as V.  Writing
 * src/gain is the reconnect; it takes effect on the next tick and does
 * not itself trigger a commit.  The old[] snapshot is what keeps
 * "rewire" and "read" from racing inside one tick.
 *
 * A machine owns `clusters` independent copies of that 32-slot (n-slot)
 * table.  The same transition is applied to every cluster: that is the
 * broadcast.  Clusters are independent; the reduction is exact integer
 * weighted Hamming per cluster.
 */
#define PY_SSIZE_T_CLEAN
#include <Python.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef _OPENMP
#include <omp.h>
#endif

/* LIT bytecode: the five stages of the design document.  Operands are
 * little-endian: LOAD slot:u32, value:u64; WIRE slot:u32, src:u32,
 * gain:u64, weight:u64.  Everything else is one byte. */
#define LIT_BC_LOAD            0x01
#define LIT_BC_WIRE            0x02
#define LIT_BC_BROADCAST       0x03
#define LIT_BC_VF_TRANSFER     0x04
#define LIT_BC_HAMMING_REDUCE  0x05
#define LIT_BC_HALT            0x06

typedef struct {
    PyObject_HEAD
    uint32_t n;        /* slots per cluster */
    uint32_t k;        /* clusters */
    uint64_t *V;       /* k*n, state */
    uint64_t *old;     /* k*n, one-tick snapshot */
    uint64_t *next;    /* k*n, F output */
    uint32_t *src;     /* k*n, wiring */
    uint64_t *gain;    /* k*n */
    uint64_t *weight;  /* k*n */
    uint64_t *dist;    /* k, last per-cluster distance */
    int pending;       /* a VF_TRANSFER awaits HAMMING_REDUCE */
    uint32_t bits;     /* L: symbol width, 1..64 */
    uint64_t mask;     /* (1<<L)-1, or ~0 for L=64 */
} Machine;

static inline uint64_t lit_popcount_u64(uint64_t x)
{
    return (uint64_t)__builtin_popcountll(x);
}

static void machine_free_arrays(Machine *m)
{
    PyMem_Free(m->V);
    PyMem_Free(m->old);
    PyMem_Free(m->next);
    PyMem_Free(m->src);
    PyMem_Free(m->gain);
    PyMem_Free(m->weight);
    PyMem_Free(m->dist);
    m->V = NULL;
    m->old = NULL;
    m->next = NULL;
    m->src = NULL;
    m->gain = NULL;
    m->weight = NULL;
    m->dist = NULL;
}

static int machine_alloc(Machine *m)
{
    size_t count = (size_t)m->k * (size_t)m->n;

    m->V = PyMem_Malloc(count * sizeof(uint64_t));
    m->old = PyMem_Malloc(count * sizeof(uint64_t));
    m->next = PyMem_Malloc(count * sizeof(uint64_t));
    m->src = PyMem_Malloc(count * sizeof(uint32_t));
    m->gain = PyMem_Malloc(count * sizeof(uint64_t));
    m->weight = PyMem_Malloc(count * sizeof(uint64_t));
    m->dist = PyMem_Malloc((size_t)m->k * sizeof(uint64_t));
    if (!m->V || !m->old || !m->next || !m->src || !m->gain ||
        !m->weight || !m->dist) {
        machine_free_arrays(m);
        PyErr_NoMemory();
        return -1;
    }
    memset(m->old, 0, count * sizeof(uint64_t));
    memset(m->next, 0, count * sizeof(uint64_t));
    return 0;
}

static void Machine_dealloc(Machine *m)
{
    machine_free_arrays(m);
    Py_TYPE(m)->tp_free((PyObject *)m);
}

static int Machine_init(Machine *m, PyObject *args, PyObject *kwds)
{
    PyObject *data = NULL;
    int clusters = 1;
    long n_arg = 0;
    int bits = 64;
    static char *kwlist[] = {"data", "clusters", "n", "L", NULL};
    Py_ssize_t len;
    uint32_t n, k;
    int filled = 0;

    if (!PyArg_ParseTupleAndKeywords(args, kwds, "O|ili", kwlist,
                                     &data, &clusters, &n_arg, &bits)) {
        return -1;
    }
    if (bits < 1 || bits > 64) {
        PyErr_SetString(PyExc_ValueError, "L must be in [1, 64]");
        return -1;
    }
    len = PyObject_Length(data);
    if (len < 0) {
        return -1;
    }
    if (clusters <= 0) {
        PyErr_SetString(PyExc_ValueError, "clusters must be positive");
        return -1;
    }
    if (n_arg > 0) {
        if (len % n_arg != 0) {
            PyErr_SetString(PyExc_ValueError,
                            "len(data) must be a multiple of n");
            return -1;
        }
        n = (uint32_t)n_arg;
        k = (uint32_t)(len / n_arg);
    } else {
        if (len % clusters != 0) {
            PyErr_SetString(PyExc_ValueError,
                            "len(data) must be a multiple of clusters");
            return -1;
        }
        n = (uint32_t)(len / clusters);
        k = (uint32_t)clusters;
    }
    if (n == 0) {
        PyErr_SetString(PyExc_ValueError, "a machine needs at least one slot");
        return -1;
    }

    machine_free_arrays(m);
    m->n = n;
    m->k = k;
    m->bits = (uint32_t)bits;
    m->mask = (bits == 64) ? ~(uint64_t)0 : (((uint64_t)1 << bits) - 1);
    if (machine_alloc(m) != 0) {
        return -1;
    }

    /* A uint64 buffer is copied as-is (array('Q'), memoryview('Q'),
     * contiguous numpy uint64).  Anything else is read as a sequence. */
    if (PyObject_CheckBuffer(data)) {
        Py_buffer view;

        if (PyObject_GetBuffer(data, &view, PyBUF_SIMPLE) == 0) {
            if (view.len == (Py_ssize_t)(len * (Py_ssize_t)sizeof(uint64_t))) {
                memcpy(m->V, view.buf, (size_t)view.len);
                filled = 1;
            }
            PyBuffer_Release(&view);
        } else {
            PyErr_Clear();
        }
    }
    if (!filled) {
        PyObject *fast = PySequence_Fast(
            data, "data must be a sequence or a uint64 buffer");

        if (!fast) {
            return -1;
        }
        for (Py_ssize_t i = 0; i < len; i++) {
            unsigned long long v = PyLong_AsUnsignedLongLong(
                PySequence_Fast_GET_ITEM(fast, i));

            if (v == (unsigned long long)-1 && PyErr_Occurred()) {
                Py_DECREF(fast);
                return -1;
            }
            m->V[i] = (uint64_t)v;
        }
        Py_DECREF(fast);
    }

    /* L is the symbol width: drop bits above it in the initial state. */
    for (size_t i = 0; i < (size_t)len; i++) {
        m->V[i] &= m->mask;
    }

    /* Identity graph: src[i] = i, gain[i] = 1, weight[i] = 1. */
    for (uint32_t c = 0; c < k; c++) {
        for (uint32_t i = 0; i < n; i++) {
            size_t idx = (size_t)c * n + i;

            m->src[idx] = i;
            m->gain[idx] = 1;
            m->weight[idx] = 1;
        }
    }
    memset(m->dist, 0, (size_t)k * sizeof(uint64_t));
    return 0;
}

/*
 * VF_TRANSFER: snapshot old, compute next = F(old), commit V = next.
 * Each cluster only touches its own slice, so the cluster loop is the
 * broadcast parallel loop.
 */
static void machine_transfer(Machine *m)
{
    const uint32_t k = m->k;
    const uint32_t n = m->n;

#ifdef _OPENMP
#pragma omp parallel for schedule(static) if (k > 1)
#endif
    for (long cc = 0; cc < (long)k; cc++) {
        size_t base = (size_t)cc * n;
        uint64_t *V = m->V + base;
        uint64_t *old = m->old + base;
        uint64_t *next = m->next + base;
        const uint32_t *src = m->src + base;
        const uint64_t *gain = m->gain + base;

        for (uint32_t i = 0; i < n; i++) {
            old[i] = V[i];
        }
        for (uint32_t i = 0; i < n; i++) {
            next[i] = (old[src[i]] * gain[i]) & m->mask;
        }
        for (uint32_t i = 0; i < n; i++) {
            V[i] = next[i];
        }
    }
    m->pending = 1;
}

/*
 * HAMMING_REDUCE: strict-less weighted Hamming, exact: the bits of the
 * snapshot that turned off in the committed state (old & ~V), never the
 * bits that turned on.  Without a pending transfer every distance is 0.
 */
static void machine_reduce(Machine *m)
{
    const uint32_t k = m->k;
    const uint32_t n = m->n;

    if (!m->pending) {
        memset(m->dist, 0, (size_t)k * sizeof(uint64_t));
        return;
    }
#ifdef _OPENMP
#pragma omp parallel for schedule(static) if (k > 1)
#endif
    for (long cc = 0; cc < (long)k; cc++) {
        size_t base = (size_t)cc * n;
        const uint64_t *V = m->V + base;
        const uint64_t *old = m->old + base;
        const uint64_t *weight = m->weight + base;
        uint64_t d = 0;

        for (uint32_t i = 0; i < n; i++) {
            d += weight[i] *
                 lit_popcount_u64((old[i] & ~V[i]) & m->mask);
        }
        m->dist[cc] = d;
    }
    m->pending = 0;
}

/* One complete tick: transfer then reduce. */
static void machine_step_arrays(Machine *m)
{
    machine_transfer(m);
    machine_reduce(m);
}

static PyObject *distances_list(Machine *m)
{
    PyObject *list = PyList_New((Py_ssize_t)m->k);

    if (!list) {
        return NULL;
    }
    for (uint32_t c = 0; c < m->k; c++) {
        PyObject *v = PyLong_FromUnsignedLongLong(m->dist[c]);

        if (!v) {
            Py_DECREF(list);
            return NULL;
        }
        PyList_SET_ITEM(list, (Py_ssize_t)c, v);
    }
    return list;
}

static PyObject *Machine_step(Machine *m, PyObject *Py_UNUSED(ignored))
{
    Py_BEGIN_ALLOW_THREADS
    machine_step_arrays(m);
    Py_END_ALLOW_THREADS
    return distances_list(m);
}

static PyObject *Machine_run(Machine *m, PyObject *args, PyObject *kwds)
{
    unsigned long long max_cycles = 1024;
    unsigned long long cycles = 0;
    int converged = 0;
    PyObject *dlist, *cyc, *res;
    static char *kwlist[] = {"max_cycles", NULL};

    if (!PyArg_ParseTupleAndKeywords(args, kwds, "|K", kwlist,
                                     &max_cycles)) {
        return NULL;
    }
    if (max_cycles == 0) {
        max_cycles = 1u << 20;   /* a hard safety cap, not convergence */
    }

    for (;;) {
        Py_BEGIN_ALLOW_THREADS
        machine_step_arrays(m);
        Py_END_ALLOW_THREADS
        cycles++;

        converged = 1;
        for (uint32_t c = 0; c < m->k; c++) {
            if (m->dist[c] != 0) {
                converged = 0;
                break;
            }
        }
        if (converged || cycles >= max_cycles) {
            break;
        }
    }

    dlist = distances_list(m);
    if (!dlist) {
        return NULL;
    }
    cyc = PyLong_FromUnsignedLongLong(cycles);
    if (!cyc) {
        Py_DECREF(dlist);
        return NULL;
    }
    res = PyTuple_Pack(3, dlist, cyc, converged ? Py_True : Py_False);
    Py_DECREF(dlist);
    Py_DECREF(cyc);
    return res;
}

static PyObject *Machine_connect(Machine *m, PyObject *args, PyObject *kwds)
{
    unsigned int slot, src;
    unsigned long long gain = 1;
    PyObject *weight = Py_None;
    int cluster = -1;
    uint64_t w = 0;
    int set_w = 0;
    uint32_t c0, c1;
    static char *kwlist[] = {"slot", "src", "gain", "weight", "cluster", NULL};

    if (!PyArg_ParseTupleAndKeywords(args, kwds, "II|KOi", kwlist,
                                     &slot, &src, &gain, &weight, &cluster)) {
        return NULL;
    }
    if (slot >= m->n || src >= m->n) {
        PyErr_SetString(PyExc_ValueError, "slot and src must be in [0, n)");
        return NULL;
    }
    if (cluster < -1 || cluster >= (int)m->k) {
        PyErr_SetString(PyExc_ValueError,
                        "cluster must be -1 (all) or a cluster index");
        return NULL;
    }
    if (weight != Py_None) {
        w = PyLong_AsUnsignedLongLong(weight);
        if (PyErr_Occurred()) {
            return NULL;
        }
        set_w = 1;
    }

    c0 = (cluster < 0) ? 0 : (uint32_t)cluster;
    c1 = (cluster < 0) ? m->k : (uint32_t)cluster + 1;
    for (uint32_t c = c0; c < c1; c++) {
        size_t idx = (size_t)c * m->n + slot;

        m->src[idx] = src;
        m->gain[idx] = (uint64_t)gain;
        if (set_w) {
            m->weight[idx] = w;
        }
    }
    Py_RETURN_NONE;
}

static PyObject *Machine_graph(Machine *m, PyObject *args, PyObject *kwds)
{
    PyObject *src_seq, *gain_seq, *weight_seq = Py_None;
    PyObject *src_fast = NULL, *gain_fast = NULL, *weight_fast = NULL;
    uint32_t *src = NULL;
    uint64_t *gain = NULL, *weight = NULL;
    int cluster = -1;
    uint32_t c0, c1;
    PyObject *result = NULL;
    static char *kwlist[] = {"src", "gain", "weight", "cluster", NULL};

    if (!PyArg_ParseTupleAndKeywords(args, kwds, "OO|Oi", kwlist,
                                     &src_seq, &gain_seq, &weight_seq,
                                     &cluster)) {
        return NULL;
    }
    if (cluster < -1 || cluster >= (int)m->k) {
        PyErr_SetString(PyExc_ValueError,
                        "cluster must be -1 (all) or a cluster index");
        return NULL;
    }
    c0 = (cluster < 0) ? 0 : (uint32_t)cluster;
    c1 = (cluster < 0) ? m->k : (uint32_t)cluster + 1;

    src_fast = PySequence_Fast(src_seq, "src must be a sequence");
    gain_fast = PySequence_Fast(gain_seq, "gain must be a sequence");
    if (!src_fast || !gain_fast) {
        goto out;
    }
    if (PySequence_Fast_GET_SIZE(src_fast) != (Py_ssize_t)m->n ||
        PySequence_Fast_GET_SIZE(gain_fast) != (Py_ssize_t)m->n) {
        PyErr_SetString(PyExc_ValueError, "src and gain must have length n");
        goto out;
    }
    if (weight_seq != Py_None) {
        weight_fast = PySequence_Fast(weight_seq, "weight must be a sequence");
        if (!weight_fast) {
            goto out;
        }
        if (PySequence_Fast_GET_SIZE(weight_fast) != (Py_ssize_t)m->n) {
            PyErr_SetString(PyExc_ValueError, "weight must have length n");
            goto out;
        }
    }

    src = PyMem_Malloc((size_t)m->n * sizeof(uint32_t));
    gain = PyMem_Malloc((size_t)m->n * sizeof(uint64_t));
    weight = PyMem_Malloc((size_t)m->n * sizeof(uint64_t));
    if (!src || !gain || !weight) {
        PyErr_NoMemory();
        goto out;
    }
    for (uint32_t i = 0; i < m->n; i++) {
        unsigned long s = PyLong_AsUnsignedLong(
            PySequence_Fast_GET_ITEM(src_fast, (Py_ssize_t)i));
        unsigned long long g = PyLong_AsUnsignedLongLong(
            PySequence_Fast_GET_ITEM(gain_fast, (Py_ssize_t)i));

        if (PyErr_Occurred()) {
            goto out;
        }
        if (s >= m->n) {
            PyErr_SetString(PyExc_ValueError, "src must be in [0, n)");
            goto out;
        }
        src[i] = (uint32_t)s;
        gain[i] = (uint64_t)g;
        if (weight_fast) {
            weight[i] = (uint64_t)PyLong_AsUnsignedLongLong(
                PySequence_Fast_GET_ITEM(weight_fast, (Py_ssize_t)i));
            if (PyErr_Occurred()) {
                goto out;
            }
        } else {
            weight[i] = m->weight[(size_t)c0 * m->n + i];
        }
    }

    for (uint32_t c = c0; c < c1; c++) {
        size_t base = (size_t)c * m->n;

        memcpy(m->src + base, src, (size_t)m->n * sizeof(uint32_t));
        memcpy(m->gain + base, gain, (size_t)m->n * sizeof(uint64_t));
        memcpy(m->weight + base, weight, (size_t)m->n * sizeof(uint64_t));
    }
    Py_INCREF(Py_None);
    result = Py_None;

out:
    PyMem_Free(src);
    PyMem_Free(gain);
    PyMem_Free(weight);
    Py_XDECREF(src_fast);
    Py_XDECREF(gain_fast);
    Py_XDECREF(weight_fast);
    return result;
}

static PyObject *Machine_get_n(Machine *m, void *Py_UNUSED(closure))
{
    return PyLong_FromUnsignedLong(m->n);
}

static PyObject *Machine_get_clusters(Machine *m, void *Py_UNUSED(closure))
{
    return PyLong_FromUnsignedLong(m->k);
}

static PyObject *Machine_get_L(Machine *m, void *Py_UNUSED(closure))
{
    return PyLong_FromUnsignedLong(m->bits);
}

static PyObject *Machine_get_distances(Machine *m, void *Py_UNUSED(closure))
{
    return distances_list(m);
}

static PyObject *Machine_get_v(Machine *m, void *Py_UNUSED(closure))
{
    PyObject *rows = PyList_New((Py_ssize_t)m->k);

    if (!rows) {
        return NULL;
    }
    for (uint32_t c = 0; c < m->k; c++) {
        PyObject *row = PyList_New((Py_ssize_t)m->n);

        if (!row) {
            Py_DECREF(rows);
            return NULL;
        }
        for (uint32_t i = 0; i < m->n; i++) {
            PyObject *v = PyLong_FromUnsignedLongLong(
                m->V[(size_t)c * m->n + i]);

            if (!v) {
                Py_DECREF(row);
                Py_DECREF(rows);
                return NULL;
            }
            PyList_SET_ITEM(row, (Py_ssize_t)i, v);
        }
        PyList_SET_ITEM(rows, (Py_ssize_t)c, row);
    }
    return rows;
}

static PyObject *Machine_get_v0(Machine *m, void *Py_UNUSED(closure))
{
    PyObject *row = PyList_New((Py_ssize_t)m->n);

    if (!row) {
        return NULL;
    }
    for (uint32_t i = 0; i < m->n; i++) {
        PyObject *v = PyLong_FromUnsignedLongLong(m->V[i]);

        if (!v) {
            Py_DECREF(row);
            return NULL;
        }
        PyList_SET_ITEM(row, (Py_ssize_t)i, v);
    }
    return row;
}

static PyObject *Machine_load(Machine *m, PyObject *args)
{
    Py_buffer view;

    if (!PyArg_ParseTuple(args, "y*:load", &view)) {
        return NULL;
    }
    if ((size_t)view.len != (size_t)m->n * sizeof(uint64_t)) {
        PyBuffer_Release(&view);
        PyErr_SetString(PyExc_ValueError, "load needs n uint64 words");
        return NULL;
    }
    for (uint32_t c = 0; c < m->k; c++) {
        memcpy(m->V + (size_t)c * m->n, view.buf, (size_t)view.len);
    }
    m->pending = 0;
    PyBuffer_Release(&view);
    Py_RETURN_NONE;
}

static PyObject *Machine_ring(Machine *m, PyObject *Py_UNUSED(ignored))
{
    const uint32_t n = m->n;

    for (uint32_t c = 0; c < m->k; c++) {
        size_t base = (size_t)c * n;

        for (uint32_t i = 0; i < n; i++) {
            m->src[base + i] = (i == 0) ? n - 1 : i - 1;
            m->gain[base + i] = 1;
            m->weight[base + i] = 1;
        }
    }
    Py_RETURN_NONE;
}

static PyObject *Machine_copy_v(Machine *m, PyObject *args)
{
    Py_buffer view;

    if (!PyArg_ParseTuple(args, "w*:copy_v", &view)) {
        return NULL;
    }
    if ((size_t)view.len != (size_t)m->n * sizeof(uint64_t)) {
        PyBuffer_Release(&view);
        PyErr_SetString(PyExc_ValueError, "copy_v needs n uint64 words");
        return NULL;
    }
    memcpy(view.buf, m->V, (size_t)view.len);   /* cluster 0 */
    PyBuffer_Release(&view);
    Py_RETURN_NONE;
}

static inline uint32_t bc_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t bc_u64(const uint8_t *p)
{
    uint64_t v = 0;

    for (int i = 7; i >= 0; i--) {
        v = (v << 8) | p[i];
    }
    return v;
}

/*
 * Validate the stream and count reductions before running anything.
 * Returns 1 if HALT was seen, 0 if the stream ended, -1 truncated,
 * -2 unknown opcode, -3 slot/src out of range.
 */
static int bc_scan(const uint8_t *code, size_t len, uint32_t n,
                   size_t *reductions)
{
    size_t pc = 0, red = 0;

    while (pc < len) {
        uint8_t op = code[pc++];

        switch (op) {
        case LIT_BC_LOAD:
            if (len - pc < 12) {
                return -1;
            }
            if (bc_u32(code + pc) >= n) {
                return -3;
            }
            pc += 12;
            break;
        case LIT_BC_WIRE:
            if (len - pc < 24) {
                return -1;
            }
            if (bc_u32(code + pc) >= n || bc_u32(code + pc + 4) >= n) {
                return -3;
            }
            pc += 24;
            break;
        case LIT_BC_BROADCAST:
        case LIT_BC_VF_TRANSFER:
            break;
        case LIT_BC_HAMMING_REDUCE:
            red++;
            break;
        case LIT_BC_HALT:
            *reductions = red;
            return 1;
        default:
            return -2;
        }
    }
    *reductions = red;
    return 0;
}

static PyObject *Machine_run_bytecode(Machine *m, PyObject *args)
{
    Py_buffer view;
    const uint8_t *code;
    size_t len, nred = 0, red_i = 0, hist_count;
    int scan, halted, broadcast = 0;
    uint64_t ticks = 0;
    uint64_t *hist = NULL;
    PyObject *rows = NULL, *dlist = NULL, *p_ticks = NULL, *result = NULL;

    if (!PyArg_ParseTuple(args, "y*:run_bytecode", &view)) {
        return NULL;
    }
    code = view.buf;
    len = (size_t)view.len;

    scan = bc_scan(code, len, m->n, &nred);
    if (scan < 0) {
        PyBuffer_Release(&view);
        if (scan == -1) {
            PyErr_SetString(PyExc_ValueError, "truncated LIT bytecode");
        } else if (scan == -3) {
            PyErr_SetString(PyExc_ValueError,
                            "LIT bytecode slot/src out of range");
        } else {
            PyErr_SetString(PyExc_ValueError, "unknown LIT opcode");
        }
        return NULL;
    }
    halted = (scan == 1);

    hist_count = nred * (size_t)m->k;
    if (hist_count) {
        hist = PyMem_Malloc(hist_count * sizeof(uint64_t));
        if (!hist) {
            PyBuffer_Release(&view);
            return PyErr_NoMemory();
        }
    }

    Py_BEGIN_ALLOW_THREADS
    {
        size_t pc = 0;

        while (pc < len) {
            uint8_t op = code[pc++];

            switch (op) {
            case LIT_BC_LOAD: {
                uint32_t slot = bc_u32(code + pc);
                uint64_t value = bc_u64(code + pc + 4);

                pc += 12;
                for (uint32_t c = 0; c < m->k; c++) {
                    m->V[(size_t)c * m->n + slot] = value & m->mask;
                }
                break;
            }
            case LIT_BC_WIRE: {
                uint32_t slot = bc_u32(code + pc);
                uint32_t src = bc_u32(code + pc + 4);
                uint64_t gain = bc_u64(code + pc + 8);
                uint64_t weight = bc_u64(code + pc + 16);

                pc += 24;
                for (uint32_t c = 0; c < m->k; c++) {
                    size_t idx = (size_t)c * m->n + slot;

                    m->src[idx] = src;
                    m->gain[idx] = gain;
                    m->weight[idx] = weight;
                }
                break;
            }
            case LIT_BC_BROADCAST:
                broadcast = 1;
                break;
            case LIT_BC_VF_TRANSFER:
                machine_transfer(m);
                ticks++;
                break;
            case LIT_BC_HAMMING_REDUCE:
                machine_reduce(m);
                if (hist) {
                    for (uint32_t c = 0; c < m->k; c++) {
                        hist[red_i * m->k + c] = m->dist[c];
                    }
                }
                red_i++;
                break;
            case LIT_BC_HALT:
                pc = len;
                break;
            }
        }
    }
    Py_END_ALLOW_THREADS
    PyBuffer_Release(&view);

    rows = PyList_New((Py_ssize_t)nred);
    if (!rows) {
        goto out;
    }
    for (size_t r = 0; r < nred; r++) {
        PyObject *row = PyList_New((Py_ssize_t)m->k);

        if (!row) {
            goto out;
        }
        for (uint32_t c = 0; c < m->k; c++) {
            PyObject *v = PyLong_FromUnsignedLongLong(hist[r * m->k + c]);

            if (!v) {
                Py_DECREF(row);
                goto out;
            }
            PyList_SET_ITEM(row, (Py_ssize_t)c, v);
        }
        PyList_SET_ITEM(rows, (Py_ssize_t)r, row);
    }
    dlist = distances_list(m);
    p_ticks = PyLong_FromUnsignedLongLong(ticks);
    if (!dlist || !p_ticks) {
        goto out;
    }
    result = PyTuple_Pack(5, rows, p_ticks,
                          halted ? Py_True : Py_False,
                          broadcast ? Py_True : Py_False, dlist);

out:
    Py_XDECREF(rows);
    Py_XDECREF(dlist);
    Py_XDECREF(p_ticks);
    PyMem_Free(hist);
    return result;
}

static PyMethodDef Machine_methods[] = {
    {"load", (PyCFunction)Machine_load, METH_VARARGS,
     "load(words) -> None\n\n"
     "Load one n-word window into every cluster; no tick, no commit."},
    {"ring", (PyCFunction)Machine_ring, METH_NOARGS,
     "ring() -> None\n\n"
     "Wire every cluster as a ring: slot i reads slot i-1 (slot 0 reads "
     "n-1), gain 1, weight 1."},
    {"copy_v", (PyCFunction)Machine_copy_v, METH_VARARGS,
     "copy_v(words) -> None\n\n"
     "Copy cluster 0's committed V into a writable n-word buffer."},
    {"connect", (PyCFunction)(void (*)(void))Machine_connect,
     METH_VARARGS | METH_KEYWORDS,
     "connect(slot, src, gain=1, weight=None, cluster=-1)\n\n"
     "Rewire one slot.  Takes effect on the next tick; does not commit."},
    {"graph", (PyCFunction)(void (*)(void))Machine_graph,
     METH_VARARGS | METH_KEYWORDS,
     "graph(src, gain, weight=None, cluster=-1)\n\n"
     "Rewrite a whole cluster's wiring (or every cluster)."},
    {"step", (PyCFunction)Machine_step, METH_NOARGS,
     "step() -> list[int]\n\n"
     "One tick: snapshot, F, reduce, commit.  Returns per-cluster d."},
    {"run", (PyCFunction)(void (*)(void))Machine_run,
     METH_VARARGS | METH_KEYWORDS,
     "run(max_cycles=1024) -> (distances, cycles, converged)\n\n"
     "d=0 is the only halt; there is no <= threshold."},
    {"run_bytecode", (PyCFunction)Machine_run_bytecode, METH_VARARGS,
     "run_bytecode(code) -> (reductions, ticks, halted, broadcast, distances)\n\n"
     "Execute LOAD/WIRE/BROADCAST/VF_TRANSFER/HAMMING_REDUCE/HALT."},
    {NULL, NULL, 0, NULL}
};

static PyGetSetDef Machine_getset[] = {
    {"n", (getter)Machine_get_n, NULL, "slots per cluster", NULL},
    {"clusters", (getter)Machine_get_clusters, NULL, "cluster count", NULL},
    {"L", (getter)Machine_get_L, NULL, "symbol width in bits (1..64)", NULL},
    {"v", (getter)Machine_get_v, NULL, "state as clusters x slots", NULL},
    {"v0", (getter)Machine_get_v0, NULL, "state of cluster 0", NULL},
    {"distances", (getter)Machine_get_distances, NULL,
     "last per-cluster strict-less weighted Hamming", NULL},
    {NULL, NULL, NULL, NULL, NULL}
};

static PyTypeObject MachineType = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name = "lit._lit.Machine",
    .tp_basicsize = sizeof(Machine),
    .tp_dealloc = (destructor)Machine_dealloc,
    .tp_flags = Py_TPFLAGS_DEFAULT,
    .tp_doc = "LIT Machine: clusters x slots, VF graph + strict-less Hamming",
    .tp_methods = Machine_methods,
    .tp_getset = Machine_getset,
    .tp_init = (initproc)Machine_init,
    .tp_new = PyType_GenericNew,
};

static struct PyModuleDef lit_module = {
    PyModuleDef_HEAD_INIT,
    .m_name = "lit._lit",
    .m_doc = "Native LIT Machine core (C).",
    .m_size = -1,
};

PyMODINIT_FUNC PyInit__lit(void)
{
    PyObject *mod;

    if (PyType_Ready(&MachineType) < 0) {
        return NULL;
    }
    mod = PyModule_Create(&lit_module);
    if (!mod) {
        return NULL;
    }
    Py_INCREF(&MachineType);
    if (PyModule_AddObject(mod, "Machine", (PyObject *)&MachineType) < 0) {
        Py_DECREF(&MachineType);
        Py_DECREF(mod);
        return NULL;
    }
    PyModule_AddIntConstant(mod, "LOAD", LIT_BC_LOAD);
    PyModule_AddIntConstant(mod, "WIRE", LIT_BC_WIRE);
    PyModule_AddIntConstant(mod, "BROADCAST", LIT_BC_BROADCAST);
    PyModule_AddIntConstant(mod, "VF_TRANSFER", LIT_BC_VF_TRANSFER);
    PyModule_AddIntConstant(mod, "HAMMING_REDUCE", LIT_BC_HAMMING_REDUCE);
    PyModule_AddIntConstant(mod, "HALT", LIT_BC_HALT);
    return mod;
}
