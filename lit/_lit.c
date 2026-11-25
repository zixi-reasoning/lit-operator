/*
 * lit/_lit.c — LIT Machine as a CPython extension: the second idiot.
 *
 * Two idiots run every program.  The first idiot is the classic modern
 * CPU (64-bit instructions, 32-bit immediate fields); it drives the
 * Linux kernel, the first operator layer, to execute LIT's low-level
 * bytecode.  The second idiot is LIT, this .so: it eats Python's
 * high-level bytecode -- a whole callable/code/bytes object, an ELF, a
 * live PID, QEMU's 16-bit code units -- over 64-bit symbols, and halts
 * within the strict-less lattice bound (<=65 steps; <=17 for a 16-bit
 * code-unit variable).  The same F runs on independent clusters in
 * parallel.  lit flat is the six-item graph sequence F^2..F^64, the 64x
 * apply.  The only userland above the kernel is /init + /lit (the
 * second idiot); QEMU is the guest's machine.  Not Apple-exclusive: any
 * x86 Linux kernel plus this userland.
 *
 * One tick is three steps, in this order:
 *
 *   1. transition: next[i] = V[src[i]] * gain[i]
 *   2. swap:       prev = V (the snapshot), V = next
 *   3. reduction:  d += weight[i] * popcount(prev[i] & ~V[i])
 *
 * The machine holds two arrays, V and prev, and swaps their roles; there
 * is no third snapshot array.  The reduction is the strict-less Hamming:
 * it counts only the bits that turned OFF, prev=1 -> V=0.  The
 * integer-lattice iteration only ever goes strictly down (there is no
 * <=, hence no self-connection loop); a self-edge or an increase
 * contributes d=0, which is the natural halt.
 *
 * The graph (src/gain/weight) lives in the same machine as V.  Writing
 * src/gain is the reconnect; it takes effect on the next tick and does
 * not itself trigger a commit.  The prev snapshot is what keeps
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

/* lit flat: the six-item graph sequence.  The base VF graph F plus the
 * local recurrence G_{i+1} = G_i o G_i gives F^2, F^4, F^8, F^16,
 * F^32, F^64.  The step applies the last item; 2^6 = 64 is the 64/65
 * halt edge.
 *
 * 6 is the optimal operation; DO NOT TOUCH IT.
 * 6 is a static constant; DO NOT TOUCH IT. */
#define LIT_FLAT 6

typedef struct {
    PyObject_HEAD
    uint32_t n;        /* slots per cluster */
    uint32_t k;        /* clusters */
    uint64_t *a;       /* owned state allocation A, or NULL when borrowed */
    uint64_t *b;       /* owned transition buffer B, always present */
    uint64_t *V;       /* current state (a, b, or the borrowed buffer) */
    uint64_t *prev;    /* state before the last transfer (the other one) */
    uint32_t *src;     /* k*n, wiring */
    uint64_t *gain;    /* k*n */
    uint64_t *weight;  /* k*n */
    uint64_t *dist;    /* k, last per-cluster distance */
    uint32_t *flat_src;   /* LIT_FLAT-item graph sequence, k*6*n */
    uint64_t *flat_gain;  /* k*6*n */
    uint32_t *flat_as;    /* n-word scratch for the recurrence */
    uint32_t *flat_bs;
    uint64_t *flat_ag;
    uint64_t *flat_bg;
    int flat_dirty;       /* the base graph changed; rebuild on the tick */
    Py_buffer ext;     /* writable caller buffer backing V, when has_ext */
    int has_ext;       /* ext is held and must be released */
    int pending;       /* a VF_TRANSFER awaits HAMMING_REDUCE */
    uint32_t bits;     /* L: symbol width, 1..64 */
    uint64_t mask;     /* (1<<L)-1, or ~0 for L=64 */
} Machine;

static void compose_flat(const uint32_t *sf, const uint64_t *gf,
                         const uint32_t *sg, const uint64_t *gg,
                         uint32_t *so, uint64_t *go,
                         size_t count, uint32_t n);

static inline uint64_t lit_popcount_u64(uint64_t x)
{
    return (uint64_t)__builtin_popcountll(x);
}

static void machine_free_arrays(Machine *m)
{
    if (m->has_ext) {
        PyBuffer_Release(&m->ext);
        m->has_ext = 0;
    }
    PyMem_Free(m->a);
    PyMem_Free(m->b);
    PyMem_Free(m->src);
    PyMem_Free(m->gain);
    PyMem_Free(m->weight);
    PyMem_Free(m->dist);
    PyMem_Free(m->flat_src);
    PyMem_Free(m->flat_gain);
    PyMem_Free(m->flat_as);
    PyMem_Free(m->flat_bs);
    PyMem_Free(m->flat_ag);
    PyMem_Free(m->flat_bg);
    m->a = NULL;
    m->b = NULL;
    m->V = NULL;
    m->prev = NULL;
    m->src = NULL;
    m->gain = NULL;
    m->weight = NULL;
    m->dist = NULL;
    m->flat_src = NULL;
    m->flat_gain = NULL;
    m->flat_as = NULL;
    m->flat_bs = NULL;
    m->flat_ag = NULL;
    m->flat_bg = NULL;
}

static int machine_alloc(Machine *m, int own_state)
{
    size_t count = (size_t)m->k * (size_t)m->n;
    size_t n = (size_t)m->n;

    m->a = own_state ? PyMem_Malloc(count * sizeof(uint64_t)) : NULL;
    m->b = PyMem_Malloc(count * sizeof(uint64_t));
    m->src = PyMem_Malloc(count * sizeof(uint32_t));
    m->gain = PyMem_Malloc(count * sizeof(uint64_t));
    m->weight = PyMem_Malloc(count * sizeof(uint64_t));
    m->dist = PyMem_Malloc((size_t)m->k * sizeof(uint64_t));
    m->flat_src = PyMem_Malloc(count * LIT_FLAT * sizeof(uint32_t));
    m->flat_gain = PyMem_Malloc(count * LIT_FLAT * sizeof(uint64_t));
    m->flat_as = PyMem_Malloc(n * sizeof(uint32_t));
    m->flat_bs = PyMem_Malloc(n * sizeof(uint32_t));
    m->flat_ag = PyMem_Malloc(n * sizeof(uint64_t));
    m->flat_bg = PyMem_Malloc(n * sizeof(uint64_t));
    if ((own_state && !m->a) || !m->b || !m->src || !m->gain ||
        !m->weight || !m->dist || !m->flat_src || !m->flat_gain ||
        !m->flat_as || !m->flat_bs || !m->flat_ag || !m->flat_bg) {
        machine_free_arrays(m);
        PyErr_NoMemory();
        return -1;
    }
    m->V = m->a;               /* borrowed case sets V = ext.buf */
    m->prev = m->b;
    m->flat_dirty = 1;
    memset(m->b, 0, count * sizeof(uint64_t));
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
    int borrowed = 0;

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

    /* A writable uint64 buffer of exactly len words is borrowed, not
     * copied: feed_guest hands the whole compact guest space (up to
     * (RAM-3G)/2), and a second full copy would not fit in physical
     * memory.  The caller keeps the buffer alive; the machine owns its
     * reference and never touches it after dealloc.  A read-only
     * buffer, a wrongly sized one, or a sequence takes the copy path. */
    if (PyObject_CheckBuffer(data)) {
        Py_buffer view;

        if (PyObject_GetBuffer(data, &view, PyBUF_SIMPLE | PyBUF_WRITABLE)
            == 0) {
            if (view.len == (Py_ssize_t)(len * (Py_ssize_t)sizeof(uint64_t))
                && ((uintptr_t)view.buf % sizeof(uint64_t)) == 0) {
                m->ext = view;
                m->has_ext = 1;
                borrowed = 1;
            } else {
                PyBuffer_Release(&view);
            }
        } else {
            PyErr_Clear();
        }
    }
    if (machine_alloc(m, !borrowed) != 0) {
        return -1;
    }
    if (borrowed) {
        m->V = (uint64_t *)m->ext.buf;
        filled = 1;
    } else if (PyObject_CheckBuffer(data)) {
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
 * The six-item graph sequence: the base VF graph F plus the local
 * recurrence G_{i+1} = G_i o G_i gives F^2, F^4, F^8, F^16, F^32,
 * F^64.  It is built once per wiring change; the step applies the last
 * item, so one tick is F^64 and 2^6 = 64 is the 64/65 edge.
 */
static void machine_rebuild_flat(Machine *m)
{
    const uint32_t k = m->k;
    const uint32_t n = m->n;
    uint32_t *as = m->flat_as;
    uint32_t *bs = m->flat_bs;
    uint64_t *ag = m->flat_ag;
    uint64_t *bg = m->flat_bg;

    for (uint32_t cc = 0; cc < k; cc++) {
        memcpy(as, m->src + (size_t)cc * n, (size_t)n * sizeof(uint32_t));
        memcpy(ag, m->gain + (size_t)cc * n, (size_t)n * sizeof(uint64_t));
        for (uint32_t c = 0; c < LIT_FLAT; c++) {
            compose_flat(as, ag, as, ag, bs, bg, n, n);
            { uint32_t *p = as; as = bs; bs = p; }
            { uint64_t *p = ag; ag = bg; bg = p; }
            memcpy(m->flat_src + ((size_t)cc * LIT_FLAT + c) * n, as,
                   (size_t)n * sizeof(uint32_t));
            memcpy(m->flat_gain + ((size_t)cc * LIT_FLAT + c) * n, ag,
                   (size_t)n * sizeof(uint64_t));
        }
    }
    m->flat_dirty = 0;
}

/*
 * VF_TRANSFER: next = F(V), then swap: V becomes the committed state and
 * prev keeps the snapshot.  Two arrays total (V and prev), not three.
 * Each cluster only touches its own slice, so the cluster loop is the
 * broadcast parallel loop.
 */
static void machine_transfer(Machine *m)
{
    const uint32_t k = m->k;
    const uint32_t n = m->n;

    if (m->flat_dirty) {
        machine_rebuild_flat(m);
    }
#ifdef _OPENMP
#pragma omp parallel for schedule(static) if (k > 1)
#endif
    for (long cc = 0; cc < (long)k; cc++) {
        size_t base = (size_t)cc * n;
        const uint64_t *V = m->V + base;
        uint64_t *next = m->prev + base;
        const uint32_t *src = m->flat_src +
            ((size_t)cc * LIT_FLAT + (LIT_FLAT - 1)) * n;
        const uint64_t *gain = m->flat_gain +
            ((size_t)cc * LIT_FLAT + (LIT_FLAT - 1)) * n;

        for (uint32_t i = 0; i < n; i++) {
            next[i] = (V[src[i]] * gain[i]) & m->mask;
        }
    }
    {
        uint64_t *tmp = m->V;

        m->V = m->prev;
        m->prev = tmp;
    }
    m->pending = 1;
}

/*
 * HAMMING_REDUCE: strict-less weighted Hamming, exact: the bits of the
 * snapshot that turned off in the committed state (prev & ~V), never the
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
        const uint64_t *prev = m->prev + base;
        const uint64_t *weight = m->weight + base;
        uint64_t d = 0;

        for (uint32_t i = 0; i < n; i++) {
            d += weight[i] *
                 lit_popcount_u64((prev[i] & ~V[i]) & m->mask);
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
    m->flat_dirty = 1;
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
    m->flat_dirty = 1;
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
    m->flat_dirty = 1;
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
                m->flat_dirty = 1;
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

/*
 * VF map composition: the map is arrays, not a machine stack.
 *
 *     F(V)_i = V[s_i] * g_i          (self)
 *     G(V)_i = V[r_i] * h_i          (other)
 *     (G o F)(V)_i = V[s_{r_i}] * (g_{r_i} * h_i)
 *
 * so the composed wiring is src'[i] = s[r_i], gain'[i] = g[r_i] * h[i].
 * One new machine holds the arrays; nothing is nested, and the state can
 * be returned on the spot.
 */
static void compose_flat(const uint32_t *sf, const uint64_t *gf,
                         const uint32_t *sg, const uint64_t *gg,
                         uint32_t *so, uint64_t *go,
                         size_t count, uint32_t n)
{
    for (size_t i = 0; i < count; i++) {
        size_t base = (i / n) * (size_t)n;
        size_t j = base + sf[i];    /* first map's source, same cluster */

        so[i] = sg[j];              /* second map reads it */
        go[i] = gg[j] * gf[i];
    }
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
     "One tick: snapshot, the lit-flat F^64, reduce, commit.  Returns "
     "per-cluster d."},
    {"run", (PyCFunction)(void (*)(void))Machine_run,
     METH_VARARGS | METH_KEYWORDS,
     "run(max_cycles=1024) -> (distances, cycles, converged)\n\n"
     "d=0 is the only halt; there is no <= threshold."},
    {"run_bytecode", (PyCFunction)Machine_run_bytecode, METH_VARARGS,
     "run_bytecode(code) -> (reductions, ticks, halted, broadcast, distances)\n\n"
     "Execute LOAD/WIRE/BROADCAST/VF_TRANSFER/HAMMING_REDUCE/HALT."},
    {NULL, NULL, 0, NULL}
};

/*
 * ring_tick: one in-place tick of the compact forward ring.
 *
 * The graph is the one the boot nanny uses: slot i reads slot i-1
 * (gain 1, weight 1); slot 0 reads the last slot (wrap) or itself
 * (shift).  Every dependency is forward, so the walk goes backwards and
 * slot i-1 is still the old value when slot i is written.  The state is
 * the guest image itself: one uint64 array, no snapshot, no
 * src/gain/weight tables.
 *
 *     next[i] = V[i-1]
 *     d = sum popcount(V[i] & ~next[i])    # strict less, weight 1
 *     V = next
 *
 * Returns d.  ``data`` is a writable uint64 buffer of n words.
 */
static PyObject *ring_tick(PyObject *self, PyObject *args, PyObject *kwds)
{
    static char *kwlist[] = {"data", "L", "wrap", NULL};
    Py_buffer view;
    int L = 64;
    int wrap = 1;
    uint64_t mask, *V, last, d = 0;
    Py_ssize_t count;

    if (!PyArg_ParseTupleAndKeywords(args, kwds, "w*|ip", kwlist,
                                     &view, &L, &wrap)) {
        return NULL;
    }
    if (L < 1 || L > 64) {
        PyBuffer_Release(&view);
        PyErr_SetString(PyExc_ValueError, "L must be in [1, 64]");
        return NULL;
    }
    if (view.len % (Py_ssize_t)sizeof(uint64_t)) {
        PyBuffer_Release(&view);
        PyErr_SetString(PyExc_ValueError,
                        "data must be whole uint64 words");
        return NULL;
    }
    count = view.len / (Py_ssize_t)sizeof(uint64_t);
    if (count == 0) {
        PyBuffer_Release(&view);
        return PyLong_FromLong(0);
    }
    V = (uint64_t *)view.buf;
    mask = (L == 64) ? ~(uint64_t)0 : (((uint64_t)1 << L) - 1);
    last = V[count - 1];
    for (Py_ssize_t i = count - 1; i > 0; i--) {
        uint64_t old = V[i];
        uint64_t nx = V[i - 1];          /* the source is still old */

        d += lit_popcount_u64(old & ~nx & mask);
        V[i] = nx;
    }
    {
        uint64_t old = V[0];
        uint64_t nx = wrap ? last : old;

        d += lit_popcount_u64(old & ~nx & mask);
        V[0] = nx;
    }
    PyBuffer_Release(&view);
    return PyLong_FromUnsignedLongLong(d);
}

static PyMethodDef module_methods[] = {
    {"ring_tick", (PyCFunction)(void (*)(void))ring_tick,
     METH_VARARGS | METH_KEYWORDS,
     "ring_tick(data, L=64, wrap=True) -> int\n\n"
     "One in-place forward ring tick over a writable uint64 buffer; "
     "returns the strict-less distance.  One array, no snapshot."},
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
    .tp_doc = "LIT Machine: clusters x slots, lit flat (6-item graph "
              "sequence) + strict-less Hamming",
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
    .m_methods = module_methods,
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
