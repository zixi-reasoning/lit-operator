/* vanilla_operator.c — the generic Vanilla operator: DO node arena, state
 * pool, and the A* priority queue.  No game, no ARC, no Python: the
 * caller supplies the machine, the indices, and the oracle. */
#include "vanilla_operator.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------- */
/* State pool: V + wiring + dist, one complete machine per node.     */
/* ---------------------------------------------------------------- */

static int pool_grow(lit_state_pool *p)
{
    size_t cap;
    size_t words = p->words;
    size_t clusters = p->clusters;
    uint64_t *v, *gain, *weight, *dist, *diff;
    uint32_t *src;

    if (p->cap == 0) {
        cap = 1024;
    } else {
        if (p->cap > SIZE_MAX / 2) {
            return -1;
        }
        cap = p->cap * 2;
    }
    if (words == 0 || clusters == 0 ||
        cap > SIZE_MAX / words / sizeof(uint64_t) ||
        cap > SIZE_MAX / words / sizeof(uint32_t) ||
        cap > SIZE_MAX / clusters / sizeof(uint64_t)) {
        return -1;
    }
    v = realloc(p->v, cap * words * sizeof(uint64_t));
    if (!v) {
        return -1;
    }
    p->v = v;
    src = realloc(p->src, cap * words * sizeof(uint32_t));
    if (!src) {
        return -1;
    }
    p->src = src;
    gain = realloc(p->gain, cap * words * sizeof(uint64_t));
    if (!gain) {
        return -1;
    }
    p->gain = gain;
    weight = realloc(p->weight, cap * words * sizeof(uint64_t));
    if (!weight) {
        return -1;
    }
    p->weight = weight;
    diff = realloc(p->diff, cap * words * sizeof(uint64_t));
    if (!diff) {
        return -1;
    }
    p->diff = diff;
    dist = realloc(p->dist, cap * clusters * sizeof(uint64_t));
    if (!dist) {
        return -1;
    }
    p->dist = dist;
    p->cap = cap;
    return 0;
}

int lit_state_pool_capture(lit_state_pool *p, const lit_machine *m,
                           uint32_t *id)
{
    uint64_t words64;
    size_t words;

    if (!p || !m || !id || !m->V || !m->src || !m->gain ||
        !m->weight || !m->dist || !m->diff || m->n == 0 || m->k == 0 ||
        m->bits < 1 || m->bits > 64 || m->pending) {
        return -1;
    }
    words64 = (uint64_t)m->n * m->k;
    if (words64 > UINT32_MAX) {
        return -1;
    }
    words = (size_t)words64;
    if (p->words == 0) {
        p->words = (uint32_t)words;
        p->slots = m->n;
        p->clusters = m->k;
        p->bits = m->bits;
    } else if (p->words != (uint32_t)words || p->slots != m->n ||
               p->clusters != m->k || p->bits != m->bits) {
        return -1;
    }
    if (p->n >= UINT32_MAX) {
        return -1;
    }
    if (p->n == p->cap && pool_grow(p) != 0) {
        return -1;
    }
    {
        size_t base = p->n * words;
        size_t dbase = p->n * (size_t)p->clusters;

        memcpy(p->v + base, m->V, words * sizeof(uint64_t));
        memcpy(p->src + base, m->src, words * sizeof(uint32_t));
        memcpy(p->gain + base, m->gain, words * sizeof(uint64_t));
        memcpy(p->weight + base, m->weight, words * sizeof(uint64_t));
        memcpy(p->diff + base, m->diff, words * sizeof(uint64_t));
        memcpy(p->dist + dbase, m->dist,
               (size_t)p->clusters * sizeof(uint64_t));
    }
    *id = (uint32_t)p->n;
    p->n++;
    return 0;
}

int lit_state_pool_restore(const lit_state_pool *p, uint32_t id,
                           lit_machine *m)
{
    size_t words;
    size_t base;
    size_t dbase;

    if (!p || !m || !m->V || !m->src || !m->gain || !m->weight ||
        !m->dist || !m->diff || p->words == 0 || id >= p->n) {
        return -1;
    }
    if (m->n != p->slots || m->k != p->clusters ||
        m->bits != p->bits ||
        (uint64_t)m->n * m->k != p->words) {
        return -1;
    }
    words = p->words;
    base = (size_t)id * words;
    dbase = (size_t)id * p->clusters;
    memcpy(m->V, p->v + base, words * sizeof(uint64_t));
    memcpy(m->src, p->src + base, words * sizeof(uint32_t));
    memcpy(m->gain, p->gain + base, words * sizeof(uint64_t));
    memcpy(m->weight, p->weight + base, words * sizeof(uint64_t));
    memcpy(m->diff, p->diff + base, words * sizeof(uint64_t));
    memcpy(m->dist, p->dist + dbase,
           (size_t)p->clusters * sizeof(uint64_t));
    m->pending = 0;
    m->flat_dirty = 1;
    return 0;
}

const uint64_t *lit_state_pool_get(const lit_state_pool *p, uint32_t id)
{
    if (!p || p->words == 0 || id >= p->n) {
        return NULL;
    }
    return p->v + (size_t)id * p->words;
}

void lit_state_pool_free(lit_state_pool *p)
{
    if (!p) {
        return;
    }
    free(p->v);
    free(p->src);
    free(p->gain);
    free(p->weight);
    free(p->dist);
    free(p->diff);
    memset(p, 0, sizeof(*p));
}

int lit_do_apply(lit_machine *m, const lit_do *d)
{
    if (!m || !d || !m->V || m->pending || d->slot >= m->n) {
        return -1;
    }
    switch (d->kind) {
    case LIT_DO_LOAD: {
        uint64_t value = d->value & m->mask;

        for (uint32_t c = 0; c < m->k; c++) {
            m->V[(size_t)c * m->n + d->slot] = value;
        }
        return 0;
    }
    case LIT_DO_WIRE:
        if (d->src >= m->n) {
            return -1;
        }
        return lit_machine_connect(m, d->slot, d->src, d->gain,
                                   &d->weight, -1);
    default:
        return -1;
    }
}

/* ---------------------------------------------------------------- */
/* DO node arena                                                     */
/* ---------------------------------------------------------------- */

lit_donode *lit_do_alloc(lit_do_arena *a, lit_donode *parent,
                         const lit_do *op, uint32_t depth)
{
    lit_donode *n;

    if (a->used == a->cap) {
        lit_donode **chunk = realloc(a->chunk,
                                     (a->nchunk + 1) * sizeof(*chunk));

        if (!chunk) {
            return NULL;
        }
        a->chunk = chunk;
        a->chunk[a->nchunk] = malloc(LIT_DO_CHUNK * sizeof(lit_donode));
        if (!a->chunk[a->nchunk]) {
            return NULL;
        }
        a->nchunk++;
        a->cap += LIT_DO_CHUNK;
    }
    n = &a->chunk[a->used / LIT_DO_CHUNK][a->used % LIT_DO_CHUNK];
    a->used++;
    memset(n, 0, sizeof(*n));
    n->parent = parent;
    if (op) {
        n->op = *op;
    }
    n->depth = depth;
    n->state = LIT_DO_OPEN;
    if (parent) {
        n->next_sibling = parent->first_child;
        parent->first_child = n;
    }
    return n;
}

void lit_do_arena_free(lit_do_arena *a)
{
    for (size_t i = 0; i < a->nchunk; i++) {
        free(a->chunk[i]);
    }
    free(a->chunk);
    memset(a, 0, sizeof(*a));
}

/* ---------------------------------------------------------------- */
/* A* open list: binary min-heap on f = g + h                        */
/* ---------------------------------------------------------------- */

static int astar_less(const lit_astar_entry *a, const lit_astar_entry *b)
{
    if (a->f != b->f) {
        return a->f < b->f;
    }
    if (a->h != b->h) {
        return a->h < b->h;
    }
    return a->seq < b->seq;
}

static void astar_sift_up(lit_astar *a, size_t i)
{
    lit_astar_entry e = a->v[i];

    while (i > 0) {
        size_t p = (i - 1) / 2;

        if (!astar_less(&e, &a->v[p])) {
            break;
        }
        a->v[i] = a->v[p];
        i = p;
    }
    a->v[i] = e;
}

static void astar_sift_down(lit_astar *a, size_t i)
{
    lit_astar_entry e = a->v[i];

    for (;;) {
        size_t l, r, m;

        if (i > (SIZE_MAX - 1) / 2) {
            break;
        }
        l = i * 2 + 1;
        if (l >= a->n) {
            break;
        }
        r = l + 1;
        m = l;
        if (r < a->n && astar_less(&a->v[r], &a->v[l])) {
            m = r;
        }
        if (!astar_less(&a->v[m], &e)) {
            break;
        }
        a->v[i] = a->v[m];
        i = m;
    }
    a->v[i] = e;
}

void lit_astar_init(lit_astar *a)
{
    memset(a, 0, sizeof(*a));
}

int lit_astar_push(lit_astar *a, uint32_t node, double g, double h)
{
    lit_astar_entry e;

    if (!a) {
        return -1;
    }
    e.node = node;
    e.g = g;
    e.h = h;
    e.f = g + h;
    if (e.f != e.f) {          /* NaN: g + h was undefined */
        return -1;
    }
    e.seq = a->seq++;
    if (a->n == a->cap) {
        size_t cap;
        lit_astar_entry *v;

        if (a->cap == 0) {
            cap = 64;
        } else {
            if (a->cap > SIZE_MAX / 2) {
                return -1;
            }
            cap = a->cap * 2;
        }
        if (cap > SIZE_MAX / sizeof(*v)) {
            return -1;
        }
        v = realloc(a->v, cap * sizeof(*v));
        if (!v) {
            return -1;
        }
        a->v = v;
        a->cap = cap;
    }
    a->v[a->n] = e;
    astar_sift_up(a, a->n);
    a->n++;
    return 0;
}

int lit_astar_pop(lit_astar *a, lit_astar_entry *out)
{
    if (!a || a->n == 0) {
        return -1;
    }
    if (out) {
        *out = a->v[0];
    }
    a->n--;
    if (a->n > 0) {
        a->v[0] = a->v[a->n];
        astar_sift_down(a, 0);
    }
    return 0;
}

const lit_astar_entry *lit_astar_peek(const lit_astar *a)
{
    if (!a || a->n == 0) {
        return NULL;
    }
    return &a->v[0];
}

size_t lit_astar_size(const lit_astar *a)
{
    return a ? a->n : 0;
}

void lit_astar_clear(lit_astar *a)
{
    if (a) {
        a->n = 0;
        a->seq = 0;
    }
}

void lit_astar_free(lit_astar *a)
{
    if (!a) {
        return;
    }
    free(a->v);
    memset(a, 0, sizeof(*a));
}

/* ---------------------------------------------------------------- */
/* Flat DO tree + full machine state                                 */
/* ---------------------------------------------------------------- */

/* Find the arena index of a node; chunk pointers stay stable. */
static int node_index(const lit_do_arena *a, const lit_donode *node,
                      uint32_t *out)
{
    uintptr_t addr = (uintptr_t)node;
    size_t bytes = LIT_DO_CHUNK * sizeof(lit_donode);

    for (size_t c = 0; c < a->nchunk; c++) {
        uintptr_t base = (uintptr_t)a->chunk[c];

        if (addr >= base && addr < base + bytes) {
            size_t off = (addr - base) / sizeof(lit_donode);
            size_t idx = c * LIT_DO_CHUNK + off;

            if (idx > UINT32_MAX) {
                return -1;
            }
            *out = (uint32_t)idx;
            return 0;
        }
    }
    return -1;
}

static int tree_alloc(vanilla_tree *t, uint32_t n, uint32_t words,
                      uint32_t slots, uint32_t clusters, uint32_t bits)
{
    size_t nsz = n;
    size_t wsz = words;
    size_t ksz = clusters;

    if (n == 0 || words == 0 || slots == 0 || clusters == 0 ||
        bits < 1 || bits > 64 ||
        (uint64_t)slots * clusters != words) {
        return -1;
    }
    if (nsz > SIZE_MAX / sizeof(uint32_t) ||
        nsz > SIZE_MAX / wsz / sizeof(uint32_t) ||
        nsz > SIZE_MAX / wsz / sizeof(uint64_t) ||
        ksz > SIZE_MAX / sizeof(uint64_t) ||
        nsz > SIZE_MAX / ksz / sizeof(uint64_t)) {
        return -1;
    }
    memset(t, 0, sizeof(*t));
    t->n = n;
    t->words = words;
    t->slots = slots;
    t->clusters = clusters;
    t->bits = bits;
    t->parent = malloc(nsz * sizeof(uint32_t));
    t->kind = malloc(nsz * sizeof(uint32_t));
    t->slot = malloc(nsz * sizeof(uint32_t));
    t->do_src = malloc(nsz * sizeof(uint32_t));
    t->gain = malloc(nsz * sizeof(uint64_t));
    t->weight = malloc(nsz * sizeof(uint64_t));
    t->value = malloc(nsz * sizeof(uint64_t));
    t->depth = malloc(nsz * sizeof(uint32_t));
    t->state_id = malloc(nsz * sizeof(uint32_t));
    t->state = malloc(nsz * wsz * sizeof(uint64_t));
    t->state_src = malloc(nsz * wsz * sizeof(uint32_t));
    t->state_gain = malloc(nsz * wsz * sizeof(uint64_t));
    t->state_weight = malloc(nsz * wsz * sizeof(uint64_t));
    t->state_dist = malloc(nsz * ksz * sizeof(uint64_t));
    t->state_diff = malloc(nsz * wsz * sizeof(uint64_t));
    if (!t->parent || !t->kind || !t->slot || !t->do_src ||
        !t->gain || !t->weight || !t->value || !t->depth ||
        !t->state_id || !t->state || !t->state_src ||
        !t->state_gain || !t->state_weight || !t->state_dist ||
        !t->state_diff) {
        vanilla_tree_free(t);
        return -1;
    }
    return 0;
}

int vanilla_tree_flatten(vanilla_tree *t, const lit_do_arena *a,
                         const lit_state_pool *p)
{
    size_t n;
    size_t words;
    size_t clusters;

    if (!t || !a || !p || p->words == 0 || p->clusters == 0 ||
        (uint64_t)p->slots * p->clusters != p->words) {
        return -1;
    }
    n = a->used;
    if (n == 0 || n > UINT32_MAX) {
        return -1;
    }
    memset(t, 0, sizeof(*t));
    if (tree_alloc(t, (uint32_t)n, p->words, p->slots, p->clusters,
                   p->bits) != 0) {
        return -1;
    }
    words = t->words;
    clusters = t->clusters;
    for (size_t i = 0; i < n; i++) {
        const lit_donode *node =
            &a->chunk[i / LIT_DO_CHUNK][i % LIT_DO_CHUNK];
        uint32_t sid = node->state_id;

        t->parent[i] = UINT32_MAX;
        if (node->parent &&
            node_index(a, node->parent, &t->parent[i]) != 0) {
            vanilla_tree_free(t);
            return -1;
        }
        if (t->parent[i] != UINT32_MAX && t->parent[i] >= (uint32_t)n) {
            vanilla_tree_free(t);
            return -1;
        }
        if (sid >= p->n) {
            vanilla_tree_free(t);
            return -1;
        }
        t->kind[i] = (uint32_t)node->op.kind;
        t->slot[i] = node->op.slot;
        t->do_src[i] = node->op.src;
        t->gain[i] = node->op.gain;
        t->weight[i] = node->op.weight;
        t->value[i] = node->op.value;
        t->depth[i] = node->depth;
        t->state_id[i] = sid;
        memcpy(t->state + i * words,
               p->v + (size_t)sid * words,
               words * sizeof(uint64_t));
        memcpy(t->state_src + i * words,
               p->src + (size_t)sid * words,
               words * sizeof(uint32_t));
        memcpy(t->state_gain + i * words,
               p->gain + (size_t)sid * words,
               words * sizeof(uint64_t));
        memcpy(t->state_weight + i * words,
               p->weight + (size_t)sid * words,
               words * sizeof(uint64_t));
        memcpy(t->state_diff + i * words,
               p->diff + (size_t)sid * words,
               words * sizeof(uint64_t));
        memcpy(t->state_dist + i * clusters,
               p->dist + (size_t)sid * clusters,
               clusters * sizeof(uint64_t));
    }
    return 0;
}

void vanilla_tree_free(vanilla_tree *t)
{
    if (!t) {
        return;
    }
    free(t->parent);
    free(t->kind);
    free(t->slot);
    free(t->do_src);
    free(t->gain);
    free(t->weight);
    free(t->value);
    free(t->depth);
    free(t->state_id);
    free(t->state);
    free(t->state_src);
    free(t->state_gain);
    free(t->state_weight);
    free(t->state_dist);
    free(t->state_diff);
    memset(t, 0, sizeof(*t));
}

static int tree_valid(const vanilla_tree *t)
{
    if (!t || t->n == 0 || t->words == 0 || t->slots == 0 ||
        t->clusters == 0 || t->bits < 1 || t->bits > 64 ||
        (uint64_t)t->slots * t->clusters != t->words) {
        return 0;
    }
    return t->parent && t->kind && t->slot && t->do_src &&
           t->gain && t->weight && t->value && t->depth &&
           t->state_id && t->state && t->state_src &&
           t->state_gain && t->state_weight && t->state_dist &&
           t->state_diff;
}

#define VANILLA_TREE_MAGIC 0x4c495433u /* LIT3 */

int vanilla_tree_save(const vanilla_tree *t, const char *path)
{
    FILE *f;
    uint32_t magic = VANILLA_TREE_MAGIC;
    uint32_t n, words, slots, clusters, bits;
    size_t count;
    size_t dcount;
    int bad = 0;

    if (!tree_valid(t) || !path) {
        return -1;
    }
    f = fopen(path, "wb");
    if (!f) {
        return -1;
    }
    n = t->n;
    words = t->words;
    slots = t->slots;
    clusters = t->clusters;
    bits = t->bits;
    count = (size_t)n * words;
    dcount = (size_t)n * clusters;
    if (fwrite(&magic, sizeof(magic), 1, f) != 1 ||
        fwrite(&n, sizeof(n), 1, f) != 1 ||
        fwrite(&words, sizeof(words), 1, f) != 1 ||
        fwrite(&slots, sizeof(slots), 1, f) != 1 ||
        fwrite(&clusters, sizeof(clusters), 1, f) != 1 ||
        fwrite(&bits, sizeof(bits), 1, f) != 1 ||
        fwrite(t->parent, sizeof(uint32_t), n, f) != n ||
        fwrite(t->kind, sizeof(uint32_t), n, f) != n ||
        fwrite(t->slot, sizeof(uint32_t), n, f) != n ||
        fwrite(t->do_src, sizeof(uint32_t), n, f) != n ||
        fwrite(t->gain, sizeof(uint64_t), n, f) != n ||
        fwrite(t->weight, sizeof(uint64_t), n, f) != n ||
        fwrite(t->value, sizeof(uint64_t), n, f) != n ||
        fwrite(t->depth, sizeof(uint32_t), n, f) != n ||
        fwrite(t->state_id, sizeof(uint32_t), n, f) != n ||
        fwrite(t->state, sizeof(uint64_t), count, f) != count ||
        fwrite(t->state_src, sizeof(uint32_t), count, f) != count ||
        fwrite(t->state_gain, sizeof(uint64_t), count, f) != count ||
        fwrite(t->state_weight, sizeof(uint64_t), count, f) != count ||
        fwrite(t->state_diff, sizeof(uint64_t), count, f) != count ||
        fwrite(t->state_dist, sizeof(uint64_t), dcount, f) != dcount) {
        bad = 1;
    }
    if (fclose(f) != 0) {
        bad = 1;
    }
    return bad ? -1 : 0;
}

int vanilla_tree_load(vanilla_tree *t, const char *path)
{
    FILE *f;
    uint32_t magic;
    uint32_t n, words, slots, clusters, bits;
    size_t count;
    size_t dcount;
    int bad = 0;

    if (!t || !path) {
        return -1;
    }
    memset(t, 0, sizeof(*t));
    f = fopen(path, "rb");
    if (!f) {
        return -1;
    }
    if (fread(&magic, sizeof(magic), 1, f) != 1 ||
        fread(&n, sizeof(n), 1, f) != 1 ||
        fread(&words, sizeof(words), 1, f) != 1 ||
        fread(&slots, sizeof(slots), 1, f) != 1 ||
        fread(&clusters, sizeof(clusters), 1, f) != 1 ||
        fread(&bits, sizeof(bits), 1, f) != 1 ||
        magic != VANILLA_TREE_MAGIC) {
        fclose(f);
        return -1;
    }
    if (tree_alloc(t, n, words, slots, clusters, bits) != 0) {
        fclose(f);
        return -1;
    }
    count = (size_t)n * words;
    dcount = (size_t)n * clusters;
    if (fread(t->parent, sizeof(uint32_t), n, f) != n ||
        fread(t->kind, sizeof(uint32_t), n, f) != n ||
        fread(t->slot, sizeof(uint32_t), n, f) != n ||
        fread(t->do_src, sizeof(uint32_t), n, f) != n ||
        fread(t->gain, sizeof(uint64_t), n, f) != n ||
        fread(t->weight, sizeof(uint64_t), n, f) != n ||
        fread(t->value, sizeof(uint64_t), n, f) != n ||
        fread(t->depth, sizeof(uint32_t), n, f) != n ||
        fread(t->state_id, sizeof(uint32_t), n, f) != n ||
        fread(t->state, sizeof(uint64_t), count, f) != count ||
        fread(t->state_src, sizeof(uint32_t), count, f) != count ||
        fread(t->state_gain, sizeof(uint64_t), count, f) != count ||
        fread(t->state_weight, sizeof(uint64_t), count, f) != count ||
        fread(t->state_diff, sizeof(uint64_t), count, f) != count ||
        fread(t->state_dist, sizeof(uint64_t), dcount, f) != dcount) {
        bad = 1;
    }
    if (fclose(f) != 0) {
        bad = 1;
    }
    if (!bad) {
        for (uint32_t i = 0; i < n; i++) {
            if (t->parent[i] != UINT32_MAX && t->parent[i] >= n) {
                bad = 1;
                break;
            }
        }
    }
    if (bad) {
        vanilla_tree_free(t);
        return -1;
    }
    return 0;
}

static void put_u32(FILE *f, const char *name, const char *field,
                    const uint32_t *v, size_t n)
{
    fprintf(f, "static const uint32_t %s_%s[%zu] = {", name, field, n);
    for (size_t i = 0; i < n; i++) {
        fprintf(f, "%s%u", i ? "," : "", v[i]);
    }
    fprintf(f, "};\n");
}

static void put_u64(FILE *f, const char *name, const char *field,
                    const uint64_t *v, size_t n)
{
    fprintf(f, "static const uint64_t %s_%s[%zu] = {", name, field, n);
    for (size_t i = 0; i < n; i++) {
        fprintf(f, "%s%llu", i ? "," : "",
                (unsigned long long)v[i]);
    }
    fprintf(f, "};\n");
}

int vanilla_tree_write_c(const vanilla_tree *t, const char *path,
                         const char *name)
{
    FILE *f;
    size_t count;
    size_t dcount;
    int bad;

    if (!tree_valid(t) || !path || !name) {
        return -1;
    }
    f = fopen(path, "w");
    if (!f) {
        return -1;
    }
    count = (size_t)t->n * t->words;
    dcount = (size_t)t->n * t->clusters;
    fprintf(f, "/* generated by the Vanilla operator: DO tree C array */\n");
    fprintf(f, "#include <stdint.h>\n\n");
    fprintf(f, "#define %s_N %u\n", name, t->n);
    fprintf(f, "#define %s_WORDS %u\n", name, t->words);
    fprintf(f, "#define %s_SLOTS %u\n", name, t->slots);
    fprintf(f, "#define %s_CLUSTERS %u\n", name, t->clusters);
    fprintf(f, "#define %s_BITS %u\n\n", name, t->bits);
    put_u32(f, name, "parent", t->parent, t->n);
    put_u32(f, name, "kind", t->kind, t->n);
    put_u32(f, name, "slot", t->slot, t->n);
    put_u32(f, name, "do_src", t->do_src, t->n);
    put_u64(f, name, "gain", t->gain, t->n);
    put_u64(f, name, "weight", t->weight, t->n);
    put_u64(f, name, "value", t->value, t->n);
    put_u32(f, name, "depth", t->depth, t->n);
    put_u32(f, name, "state_id", t->state_id, t->n);
    put_u64(f, name, "state", t->state, count);
    put_u32(f, name, "state_src", t->state_src, count);
    put_u64(f, name, "state_gain", t->state_gain, count);
    put_u64(f, name, "state_weight", t->state_weight, count);
    put_u64(f, name, "state_diff", t->state_diff, count);
    put_u64(f, name, "state_dist", t->state_dist, dcount);
    bad = ferror(f);
    if (fclose(f) != 0) {
        bad = 1;
    }
    return bad ? -1 : 0;
}

/* ---------------------------------------------------------------- */
/* Generic A* program-search driver.  The operator owns the open     */
/* list, the path nodes, and the seen set; the host owns the game.   */
/* ---------------------------------------------------------------- */

typedef struct {
    uint32_t parent;   /* UINT32_MAX = root */
    lit_action act;
    lit_key key;
    uint64_t g;
    uint32_t depth;
    uint8_t goal;
    uint8_t dead;
} lit_snode;

typedef struct {
    lit_snode *v;
    size_t n;
    size_t cap;
} lit_sarena;

static void sarena_free(lit_sarena *a)
{
    free(a->v);
    a->v = NULL;
    a->n = 0;
    a->cap = 0;
}

static int sarena_add(lit_sarena *a, const lit_snode *node,
                      uint32_t *idx)
{
    if (a->n >= UINT32_MAX) {
        return -1;
    }
    if (a->n == a->cap) {
        size_t cap = a->cap ? a->cap * 2 : 1024;
        lit_snode *v;

        if (cap < a->cap || cap > SIZE_MAX / sizeof(*v)) {
            return -1;
        }
        v = realloc(a->v, cap * sizeof(*v));
        if (!v) {
            return -1;
        }
        a->v = v;
        a->cap = cap;
    }
    a->v[a->n] = *node;
    *idx = (uint32_t)a->n;
    a->n++;
    return 0;
}

typedef struct {
    lit_key key;
    uint32_t node;
    uint8_t used;
} lit_kslot;

typedef struct {
    lit_kslot *v;
    size_t cap;   /* power of two, or zero */
    size_t n;
} lit_ktab;

static uint64_t key_mix(uint64_t x)
{
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebULL;
    x ^= x >> 31;
    return x;
}

static int key_eq(lit_key a, lit_key b)
{
    return a.hi == b.hi && a.lo == b.lo;
}

static size_t ktab_slot(const lit_ktab *t, lit_key k)
{
    size_t mask = t->cap - 1;
    size_t i = (size_t)key_mix(k.hi ^ (k.lo +
        0x9e3779b97f4a7c15ULL + (k.hi << 6) + (k.hi >> 2))) & mask;

    while (t->v[i].used && !key_eq(t->v[i].key, k)) {
        i = (i + 1) & mask;
    }
    return i;
}

static void lit_ktab_free(lit_ktab *t)
{
    free(t->v);
    t->v = NULL;
    t->cap = 0;
    t->n = 0;
}

static int ktab_resize(lit_ktab *t, size_t cap)
{
    lit_kslot *v;
    size_t i;

    if (cap < 1024) {
        cap = 1024;
    }
    v = calloc(cap, sizeof(*v));
    if (!v) {
        return -1;
    }
    for (i = 0; i < t->cap; i++) {
        if (t->v[i].used) {
            size_t j = (size_t)key_mix(t->v[i].key.hi ^
                (t->v[i].key.lo + 0x9e3779b97f4a7c15ULL +
                 (t->v[i].key.hi << 6) + (t->v[i].key.hi >> 2))) &
                (cap - 1);

            while (v[j].used) {
                j = (j + 1) & (cap - 1);
            }
            v[j] = t->v[i];
        }
    }
    free(t->v);
    t->v = v;
    t->cap = cap;
    return 0;
}

static int ktab_insert(lit_ktab *t, lit_key key, uint32_t node)
{
    size_t i;

    if (t->cap == 0) {
        if (ktab_resize(t, 1024) != 0) {
            return -1;
        }
    } else if ((t->n + 1) * 10 >= t->cap * 7) {
        if (t->cap > SIZE_MAX / 2 ||
            ktab_resize(t, t->cap * 2) != 0) {
            return -1;
        }
    }
    i = ktab_slot(t, key);
    if (t->v[i].used) {
        return 0;
    }
    t->v[i].key = key;
    t->v[i].node = node;
    t->v[i].used = 1;
    t->n++;
    return 1;
}

static int build_path(const lit_sarena *a, uint32_t idx,
                      lit_action *buf, size_t cap, size_t *len)
{
    size_t d = a->v[idx].depth;
    size_t pos = d;
    uint32_t cur = idx;

    if (d > cap) {
        return -1;
    }
    while (cur != UINT32_MAX && a->v[cur].depth > 0) {
        if (pos == 0) {
            return -1;
        }
        buf[--pos] = a->v[cur].act;
        cur = a->v[cur].parent;
    }
    if (pos != 0) {
        return -1;
    }
    *len = d;
    return 0;
}

static int fill_out_path(const lit_sarena *a, uint32_t idx,
                         lit_path *out)
{
    size_t d = a->v[idx].depth;
    lit_action *p;

    out->acts = NULL;
    out->n = 0;
    if (d == 0) {
        return 0;
    }
    if (d > SIZE_MAX / sizeof(*p)) {
        return -1;
    }
    p = malloc(d * sizeof(*p));
    if (!p) {
        return -1;
    }
    if (build_path(a, idx, p, d, &out->n) != 0) {
        free(p);
        return -1;
    }
    out->acts = p;
    return 0;
}

struct lit_search {
    lit_host host;
    lit_sarena nodes;
    lit_ktab seen;
    lit_astar open;
    lit_action *pathbuf;
    size_t pathcap;
    lit_action *actbuf;
    size_t actcap;
    lit_key *kbuf;
    int *gbuf;
    int *dbuf;
    double *hbuf;
    uint64_t *cgbuf;
    size_t rescap;
    uint32_t anchor;
    int anchor_valid;
};

lit_search *lit_search_new(const lit_host *host)
{
    lit_search *s;
    lit_key root_key = {0, 0};
    int root_goal = 0;
    int root_dead = 0;
    lit_snode root;
    uint32_t root_idx;

    if (!host || !host->root || !host->actions ||
        (!host->eval && !host->expand)) {
        return NULL;
    }
    s = calloc(1, sizeof(*s));
    if (!s) {
        return NULL;
    }
    s->host = *host;
    lit_astar_init(&s->open);
    s->anchor = UINT32_MAX;
    s->anchor_valid = 0;
    if (host->root(host->ctx, &root_key, &root_goal,
                   &root_dead) != 0) {
        lit_search_free(s);
        return NULL;
    }
    memset(&root, 0, sizeof(root));
    root.parent = UINT32_MAX;
    root.key = root_key;
    root.goal = (uint8_t)(root_goal != 0);
    root.dead = (uint8_t)(root_dead != 0);
    {
        double root_h = host->h ? host->h(host->ctx, root_goal, 0)
                                : -1.0;

        if (sarena_add(&s->nodes, &root, &root_idx) != 0 ||
            ktab_insert(&s->seen, root_key, root_idx) != 1 ||
            lit_astar_push(&s->open, root_idx, 0.0, root_h) != 0) {
            lit_search_free(s);
            return NULL;
        }
    }
    return s;
}

static int search_continue(lit_search *s, const lit_search_opts *opts,
                           lit_path *out)
{
    uint64_t pops = 0;
    uint64_t max_steps = opts ? opts->max_steps : 0;
    uint64_t max_nodes = opts ? opts->max_nodes : 0;
    uint64_t base_g = 0;
    int rc = LIT_SEARCH_ERROR;

    if (s->anchor_valid) {
        lit_astar_clear(&s->open);
        s->nodes.v[s->anchor].goal = 0;
        s->nodes.v[s->anchor].dead = 0;
        base_g = s->nodes.v[s->anchor].g;
        /* Keep the tree; the seen set belongs to the new level. */
        lit_ktab_free(&s->seen);
        if (ktab_insert(&s->seen, s->nodes.v[s->anchor].key,
                        s->anchor) != 1) {
            return -1;
        }
        {
            double anchor_h = s->host.h
                ? s->host.h(s->host.ctx, 0, base_g) : -1.0;

            if (lit_astar_push(&s->open, s->anchor,
                               (double)base_g, anchor_h) != 0) {
                return -1;
            }
        }
        s->anchor_valid = 0;
    }
    for (;;) {
        lit_astar_entry e;
        lit_snode parent;
        const lit_action *acts = NULL;
        size_t nact = 0;
        size_t plen;
        size_t i;

        if (lit_astar_size(&s->open) == 0) {
            rc = LIT_SEARCH_EMPTY;
            break;
        }
        if (lit_astar_pop(&s->open, &e) != 0) {
            rc = LIT_SEARCH_EMPTY;
            break;
        }
        parent = s->nodes.v[e.node];
        if (max_steps && parent.g - base_g > max_steps) {
            rc = LIT_SEARCH_BUDGET;
            break;
        }
        pops++;
        if (parent.goal) {
            if (fill_out_path(&s->nodes, e.node, out) != 0) {
                rc = LIT_SEARCH_ERROR;
                break;
            }
            s->anchor = e.node;
            s->anchor_valid = 1;
            rc = LIT_SEARCH_FOUND;
            break;
        }
        if (parent.dead) {
            continue;
        }
        plen = parent.depth;
        if (plen > s->pathcap) {
            lit_action *p;

            if (plen > SIZE_MAX / sizeof(*p)) {
                rc = LIT_SEARCH_ERROR;
                break;
            }
            p = realloc(s->pathbuf, plen * sizeof(*p));
            if (!p) {
                rc = LIT_SEARCH_ERROR;
                break;
            }
            s->pathbuf = p;
            s->pathcap = plen;
        }
        if (build_path(&s->nodes, e.node, s->pathbuf, s->pathcap,
                       &plen) != 0) {
            rc = LIT_SEARCH_ERROR;
            break;
        }
        if (s->host.actions(s->host.ctx, &parent.key, &acts,
                            &nact) != 0) {
            rc = LIT_SEARCH_ERROR;
            break;
        }
        if (nact != 0 && !acts) {
            rc = LIT_SEARCH_ERROR;
            break;
        }
        if (nact > s->actcap) {
            lit_action *p;

            if (nact > SIZE_MAX / sizeof(*p)) {
                rc = LIT_SEARCH_ERROR;
                break;
            }
            p = realloc(s->actbuf, nact * sizeof(*p));
            if (!p) {
                rc = LIT_SEARCH_ERROR;
                break;
            }
            s->actbuf = p;
            s->actcap = nact;
        }
        if (nact != 0) {
            memcpy(s->actbuf, acts, nact * sizeof(*s->actbuf));
        }
        if (s->host.expand) {
            if (nact > s->rescap) {
                lit_key *nk = realloc(s->kbuf, nact * sizeof(*nk));
                int *ng;
                int *nd;
                double *nh;
                uint64_t *ncg;

                if (!nk) {
                    rc = LIT_SEARCH_ERROR;
                    break;
                }
                s->kbuf = nk;
                ng = realloc(s->gbuf, nact * sizeof(*ng));
                if (!ng) {
                    rc = LIT_SEARCH_ERROR;
                    break;
                }
                s->gbuf = ng;
                nd = realloc(s->dbuf, nact * sizeof(*nd));
                if (!nd) {
                    rc = LIT_SEARCH_ERROR;
                    break;
                }
                s->dbuf = nd;
                nh = realloc(s->hbuf, nact * sizeof(*nh));
                if (!nh) {
                    rc = LIT_SEARCH_ERROR;
                    break;
                }
                s->hbuf = nh;
                ncg = realloc(s->cgbuf, nact * sizeof(*ncg));
                if (!ncg) {
                    rc = LIT_SEARCH_ERROR;
                    break;
                }
                s->cgbuf = ncg;
                s->rescap = nact;
            }
            for (i = 0; i < nact; i++) {
                uint64_t cost = s->actbuf[i].cost
                    ? s->actbuf[i].cost : 1;

                s->cgbuf[i] = (UINT64_MAX - parent.g < cost)
                    ? UINT64_MAX : parent.g + cost;
            }
            if (s->host.expand(s->host.ctx, s->pathbuf, plen,
                               s->actbuf, s->cgbuf, nact,
                               s->kbuf, s->gbuf, s->dbuf,
                               s->hbuf) != 0) {
                rc = LIT_SEARCH_ERROR;
                break;
            }
            for (i = 0; i < nact; i++) {
                lit_action act = s->actbuf[i];
                uint64_t child_g = s->cgbuf[i];
                lit_key ck;
                int goal;
                int dead;
                double h;
                int fresh;
                lit_snode child;
                uint32_t idx;

                if (child_g == UINT64_MAX) {
                    continue;
                }
                if (max_steps && child_g - base_g > max_steps) {
                    continue;
                }
                ck = s->kbuf[i];
                goal = s->gbuf[i];
                dead = s->dbuf[i];
                h = s->hbuf[i];
                if (dead) {
                    continue;
                }
                if (h != h) {
                    h = 0.0;
                }
                fresh = ktab_insert(&s->seen, ck,
                                    (uint32_t)s->nodes.n);
                if (fresh < 0) {
                    rc = LIT_SEARCH_ERROR;
                    goto done;
                }
                if (fresh == 0) {
                    continue;
                }
                memset(&child, 0, sizeof(child));
                child.parent = e.node;
                child.act = act;
                child.key = ck;
                child.g = child_g;
                child.depth = parent.depth + 1;
                child.goal = (uint8_t)(goal != 0);
                if (sarena_add(&s->nodes, &child, &idx) != 0 ||
                    lit_astar_push(&s->open, idx,
                                   (double)child_g, h) != 0) {
                    rc = LIT_SEARCH_ERROR;
                    goto done;
                }
            }
        } else {
            for (i = 0; i < nact; i++) {
                lit_action act = s->actbuf[i];
                uint64_t cost = act.cost ? act.cost : 1;
                uint64_t child_g;
                lit_key ck = {0, 0};
                int goal = 0;
                int dead = 0;
                double h = 0.0;
                int fresh;
                lit_snode child;
                uint32_t idx;

                if (UINT64_MAX - parent.g < cost) {
                    continue;
                }
                child_g = parent.g + cost;
                if (max_steps && child_g - base_g > max_steps) {
                    continue;
                }
                if (s->host.eval(s->host.ctx, s->pathbuf, plen, &act,
                                 child_g, &ck, &goal, &dead, &h) != 0) {
                    continue;
                }
                if (dead) {
                    continue;
                }
                if (h != h) {
                    h = 0.0;
                }
                fresh = ktab_insert(&s->seen, ck,
                                    (uint32_t)s->nodes.n);
                if (fresh < 0) {
                    rc = LIT_SEARCH_ERROR;
                    goto done;
                }
                if (fresh == 0) {
                    continue;
                }
                memset(&child, 0, sizeof(child));
                child.parent = e.node;
                child.act = act;
                child.key = ck;
                child.g = child_g;
                child.depth = parent.depth + 1;
                child.goal = (uint8_t)(goal != 0);
                if (sarena_add(&s->nodes, &child, &idx) != 0 ||
                    lit_astar_push(&s->open, idx,
                                   (double)child_g, h) != 0) {
                    rc = LIT_SEARCH_ERROR;
                    goto done;
                }
            }
        }
        if (s->host.event) {
            s->host.event(s->host.ctx, s->pathbuf, plen, pops,
                          s->nodes.n, lit_astar_size(&s->open),
                          parent.g, e.f, parent.goal);
        }
        if (max_nodes && pops >= max_nodes) {
            rc = LIT_SEARCH_BUDGET;
            break;
        }
    }
done:
    out->pops = pops;
    if (s->nodes.n != 0) {
        out->nodes = s->nodes.n;
    }
    if (rc != LIT_SEARCH_FOUND) {
        free(out->acts);
        out->acts = NULL;
        out->n = 0;
    }
    return rc == LIT_SEARCH_ERROR ? -1 : rc;
}

int lit_search_continue(lit_search *s, const lit_search_opts *opts,
                        lit_path *out)
{
    if (!s || !out) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    return search_continue(s, opts, out);
}

int lit_search_run(const lit_host *host, const lit_search_opts *opts,
                   lit_path *out)
{
    lit_search *s;
    int rc;

    if (!out) {
        return -1;
    }
    s = lit_search_new(host);
    if (!s) {
        return -1;
    }
    rc = lit_search_continue(s, opts, out);
    lit_search_free(s);
    return rc;
}

void lit_search_free(lit_search *s)
{
    if (!s) {
        return;
    }
    free(s->pathbuf);
    free(s->actbuf);
    free(s->kbuf);
    free(s->gbuf);
    free(s->dbuf);
    free(s->hbuf);
    free(s->cgbuf);
    lit_ktab_free(&s->seen);
    sarena_free(&s->nodes);
    lit_astar_free(&s->open);
    free(s);
}

void lit_path_free(lit_path *p)
{
    if (!p) {
        return;
    }
    free(p->acts);
    p->acts = NULL;
    p->n = 0;
    p->pops = 0;
    p->nodes = 0;
}
