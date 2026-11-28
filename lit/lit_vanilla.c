/* lit_vanilla.c — Vanilla (vanilla vanilla): DFS over LITCORE interventions. */
#include "lit_vanilla.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    uint64_t *V;
    uint32_t *src;
    uint64_t *gain;
    uint64_t *weight;
    uint64_t *dist;
    int pending;
} lit_state;

#define NODE_CHUNK 65536

struct lit_search {
    lit_machine *m;
    lit_do_gen gen;
    lit_do_eval eval;
    void *ctx;
    uint32_t max_depth;
    size_t nwords;

    lit_do *path;
    lit_state *states;
    uint32_t nstates;
    uint32_t states_cap;

    lit_donode *root;
    lit_donode *cur;
    lit_donode **chunks;
    size_t nchunks;
    size_t used, cap;

    uint64_t evals;
    uint64_t nodes;

    uint64_t *seen;
    uint32_t seen_cap, seen_used;
};

static struct lit_search *g_vanilla;

static uint64_t mix64(uint64_t x)
{
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

static uint64_t struct_hash(const lit_machine *m)
{
    size_t nw = (size_t)m->n * m->k;
    uint64_t h = 0x243f6a8885a308d3ULL ^ ((uint64_t)m->bits << 8) ^ m->k;

    for (size_t i = 0; i < nw; i++) {
        h = mix64(h ^ m->V[i]);
    }
    for (size_t i = 0; i < nw; i++) {
        h = mix64(h ^ (uint64_t)m->src[i]);
    }
    for (size_t i = 0; i < nw; i++) {
        h = mix64(h ^ m->gain[i]);
    }
    for (size_t i = 0; i < nw; i++) {
        h = mix64(h ^ m->weight[i]);
    }
    return h;
}

static void seen_insert(uint64_t *seen, uint32_t cap, uint64_t h)
{
    uint32_t i = (uint32_t)(mix64(h) & (cap - 1));

    while (seen[i]) {
        i = (i + 1) & (cap - 1);
    }
    seen[i] = h + 1;
}

static void seen_grow(struct lit_search *s)
{
    uint32_t cap = s->seen_cap ? s->seen_cap * 2 : 1024;
    uint64_t *seen = calloc(cap, sizeof(uint64_t));

    if (!seen) {
        abort();
    }
    for (uint32_t i = 0; i < s->seen_cap; i++) {
        if (s->seen[i]) {
            seen_insert(seen, cap, s->seen[i] - 1);
        }
    }
    free(s->seen);
    s->seen = seen;
    s->seen_cap = cap;
}

static int seen_has(const struct lit_search *s, uint64_t h)
{
    uint32_t i;

    if (!s->seen_cap) {
        return 0;
    }
    i = (uint32_t)(mix64(h) & (s->seen_cap - 1));
    while (s->seen[i]) {
        if (s->seen[i] == h + 1) {
            return 1;
        }
        i = (i + 1) & (s->seen_cap - 1);
    }
    return 0;
}

static void seen_add(struct lit_search *s, uint64_t h)
{
    if ((s->seen_used + 1) * 10 >= s->seen_cap * 7) {
        seen_grow(s);
    }
    seen_insert(s->seen, s->seen_cap, h);
    s->seen_used++;
}

static lit_donode *node_alloc(struct lit_search *s, lit_donode *parent,
                              const lit_do *op, uint32_t depth)
{
    lit_donode *n;

    if (s->used == s->cap) {
        lit_donode **chunks = realloc(s->chunks,
                                      (s->nchunks + 1) * sizeof(*chunks));

        if (!chunks) {
            abort();
        }
        s->chunks = chunks;
        s->chunks[s->nchunks] = malloc(NODE_CHUNK *
                                       sizeof(lit_donode));
        if (!s->chunks[s->nchunks]) {
            abort();
        }
        s->nchunks++;
        s->cap += NODE_CHUNK;
    }
    n = &s->chunks[s->used / NODE_CHUNK][s->used % NODE_CHUNK];
    s->used++;
    memset(n, 0, sizeof(*n));
    n->parent = parent;
    n->op = *op;
    n->depth = depth;
    n->state = LIT_DO_OPEN;
    if (parent) {
        n->next_sibling = parent->first_child;
        parent->first_child = n;
    }
    return n;
}

static struct lit_search *engine_new(void)
{
    struct lit_search *s = calloc(1, sizeof(*s));

    if (!s) {
        abort();
    }
    s->root = calloc(1, sizeof(lit_donode));
    if (!s->root) {
        abort();
    }
    s->root->state = LIT_DO_OPEN;
    s->cur = s->root;
    return s;
}

static struct lit_search *engine_ensure(uint32_t max_depth, size_t nwords)
{
    struct lit_search *s = g_vanilla ? g_vanilla
                                     : (g_vanilla = engine_new());

    if (s->max_depth != max_depth || s->nwords != nwords) {
        free(s->path);
        s->path = calloc(max_depth, sizeof(lit_do));
        if (!s->path) {
            abort();
        }
        s->max_depth = max_depth;
        s->nwords = nwords;
    }
    s->cur = s->root;
    return s;
}

static uint32_t state_capture(struct lit_search *s)
{
    size_t nw = s->nwords;
    uint32_t k = s->m->k;
    lit_state *st;

    if (s->nstates == s->states_cap) {
        uint32_t ncap = s->states_cap ? s->states_cap * 2 : 1024;
        lit_state *v = realloc(s->states, (size_t)ncap * sizeof(*v));

        if (!v) {
            abort();
        }
        s->states = v;
        s->states_cap = ncap;
    }
    st = &s->states[s->nstates];
    st->V = malloc(nw * sizeof(uint64_t));
    st->src = malloc(nw * sizeof(uint32_t));
    st->gain = malloc(nw * sizeof(uint64_t));
    st->weight = malloc(nw * sizeof(uint64_t));
    st->dist = malloc((size_t)k * sizeof(uint64_t));
    if (!st->V || !st->src || !st->gain || !st->weight || !st->dist) {
        abort();
    }
    memcpy(st->V, s->m->V, nw * sizeof(uint64_t));
    memcpy(st->src, s->m->src, nw * sizeof(uint32_t));
    memcpy(st->gain, s->m->gain, nw * sizeof(uint64_t));
    memcpy(st->weight, s->m->weight, nw * sizeof(uint64_t));
    memcpy(st->dist, s->m->dist, (size_t)k * sizeof(uint64_t));
    st->pending = s->m->pending;
    return s->nstates++;
}

static void state_restore(struct lit_search *s, uint32_t id)
{
    const lit_state *st = &s->states[id];
    size_t nw = s->nwords;
    uint32_t k = s->m->k;

    memcpy(s->m->V, st->V, nw * sizeof(uint64_t));
    memcpy(s->m->src, st->src, nw * sizeof(uint32_t));
    memcpy(s->m->gain, st->gain, nw * sizeof(uint64_t));
    memcpy(s->m->weight, st->weight, nw * sizeof(uint64_t));
    memcpy(s->m->dist, st->dist, (size_t)k * sizeof(uint64_t));
    s->m->pending = st->pending;
    s->m->flat_dirty = 1;
}

static void apply(struct lit_search *s, const lit_do *d)
{
    if (d->kind == LIT_DO_WIRE) {
        lit_machine_connect(s->m, d->slot, d->src, d->gain,
                            &d->weight, -1);
    } else {
        s->m->V[d->slot] = d->value & s->m->mask;
        s->m->pending = 0;
    }
    lit_machine_step(s->m);
}

static void dfs(struct lit_search *s, uint32_t depth)
{
    lit_do list[LIT_DO_MAX];
    size_t n;

    if (depth == s->max_depth) {
        return;
    }
    n = s->gen ? s->gen(s->ctx, s->m, depth, list, LIT_DO_MAX) : 0;
    if (n > LIT_DO_MAX) {
        n = LIT_DO_MAX;
    }
    for (size_t i = 0; i < n; i++) {
        lit_do *d = &list[i];
        lit_donode *node;
        uint64_t h;
        int goal;

        apply(s, d);
        s->path[depth] = *d;
        h = struct_hash(s->m);
        if (seen_has(s, h)) {
            state_restore(s, s->cur->state_id);
            continue;
        }
        seen_add(s, h);
        node = node_alloc(s, s->cur, d, depth + 1);
        node->state_id = state_capture(s);
        s->cur = node;
        s->nodes++;
        s->evals++;
        goal = s->eval ? s->eval(s->ctx, s->m, depth + 1, s->path,
                                 depth + 1) : 0;
        if (!goal) {
            dfs(s, depth + 1);
        }
        state_restore(s, node->parent->state_id);
        s->cur = node->parent;
        node->state = LIT_DO_CLOSED;
    }
}

uint64_t lit_vanilla(lit_machine *m, lit_do_gen gen, lit_do_eval eval,
                     void *ctx, uint32_t max_depth)
{
    struct lit_search *s;

    if (!m || max_depth == 0) {
        return 0;
    }
    s = engine_ensure(max_depth, (size_t)m->n * m->k);
    s->m = m;
    s->gen = gen;
    s->eval = eval;
    s->ctx = ctx;
    s->evals = 0;
    s->root->state_id = state_capture(s);
    dfs(s, 0);
    return s->evals;
}

uint64_t lit_vanilla_nodes(void)
{
    return g_vanilla ? g_vanilla->nodes : 0;
}

uint64_t lit_vanilla_evals(void)
{
    return g_vanilla ? g_vanilla->evals : 0;
}

const lit_donode *lit_vanilla_tree(void)
{
    return g_vanilla ? g_vanilla->root : NULL;
}
