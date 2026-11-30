/*
 * vanilla_dream.c — the pure-dreaming DreamCoder.
 *
 * A frontier of terms, ranked only by Occam.  One DO grows a term:
 * wrap it in a lambda, apply it to a fresh leaf on either side, bind it
 * in a let, tie it with fix, or split its leftmost leaf into an
 * application.  Every child costs one more step; the key folds the
 * step count and the tree depth into the operator's explosion
 * h = e^g - 1 and ranks it as log1p(g + h) = log(e^g + g).  There is
 * no goal and no score.  The caller's halt is the only stop.
 */
#include "vanilla_dream.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* Tree metrics recurse; this is also the recursion bound and the
 * largest size/depth the view can report. */
#define DREAM_METRIC_CAP 4096u

typedef struct {
    uint32_t root;
    uint32_t size;
    uint32_t depth;
    uint32_t steps;
    double key;
    uint64_t seq;
} dream_node;

struct vanilla_dream {
    vanilla_terms *t;
    vanilla_dream_opts o;
    dream_node *nodes;
    uint32_t n, cap;
    uint32_t *heap;     /* indices into nodes */
    uint32_t hn, hcap;
    uint64_t seq;
    uint64_t dreams;
    int halted;
};

/* g = DO steps + (depth - 1).  The penalty is the operator's:
 * h = e^g - 1, and the rank is log1p(g + h) = log(e^g + g), in the
 * negative-log domain so it never overflows. */
static double dream_key(uint32_t steps, uint32_t depth)
{
    double g = (double)steps + (depth ? (double)(depth - 1) : 0.0);

    if (g > 700.0) {
        return g;               /* log(e^g + g) ~ g */
    }
    return log(exp(g) + g);
}

static uint32_t term_nodes(const vanilla_terms *t, uint32_t r,
                           uint32_t cap)
{
    const vanilla_term *n;
    uint32_t a, b, total;

    if (r == UINT32_MAX || r >= t->n) {
        return 0;
    }
    if (cap == 0) {
        return 1;               /* signal: beyond the bound */
    }
    n = &t->v[r];
    if (n->kind == VANILLA_VAR || n->kind == VANILLA_OP) {
        return 1;
    }
    a = (n->a == UINT32_MAX) ? 0 : term_nodes(t, n->a, cap - 1);
    b = (n->b == UINT32_MAX) ? 0 : term_nodes(t, n->b, cap - 1);
    total = a + b + 1;
    if (a > cap || b > cap || total > cap) {
        return cap + 1;
    }
    return total;
}

static uint32_t term_depth(const vanilla_terms *t, uint32_t r,
                           uint32_t cap)
{
    const vanilla_term *n;
    uint32_t a, b;

    if (r == UINT32_MAX || r >= t->n) {
        return 0;
    }
    if (cap == 0) {
        return 1;
    }
    n = &t->v[r];
    if (n->a == UINT32_MAX && n->b == UINT32_MAX) {
        return 1;
    }
    a = (n->a == UINT32_MAX) ? 0 : term_depth(t, n->a, cap - 1);
    b = (n->b == UINT32_MAX) ? 0 : term_depth(t, n->b, cap - 1);
    return 1 + (a > b ? a : b);
}

static int node_less(const vanilla_dream *d, uint32_t ia, uint32_t ib)
{
    const dream_node *a = &d->nodes[ia];
    const dream_node *b = &d->nodes[ib];

    if (a->key != b->key) {
        return a->key < b->key;
    }
    if (a->steps != b->steps) {
        return a->steps < b->steps;
    }
    return a->seq < b->seq;
}

static int heap_push(vanilla_dream *d, uint32_t idx)
{
    uint32_t i;

    if (d->hn == d->hcap) {
        uint32_t cap = d->hcap ? d->hcap * 2 : 64;
        uint32_t *h = realloc(d->heap, (size_t)cap * sizeof(*h));

        if (!h) {
            return -1;
        }
        d->heap = h;
        d->hcap = cap;
    }
    i = d->hn++;
    d->heap[i] = idx;
    while (i > 0) {
        uint32_t parent = (i - 1) / 2;
        uint32_t tmp;

        if (!node_less(d, d->heap[i], d->heap[parent])) {
            break;
        }
        tmp = d->heap[i];
        d->heap[i] = d->heap[parent];
        d->heap[parent] = tmp;
        i = parent;
    }
    return 0;
}

static int heap_pop(vanilla_dream *d, uint32_t *idx)
{
    uint32_t i = 0;

    if (d->hn == 0) {
        return -1;
    }
    *idx = d->heap[0];
    d->hn--;
    if (d->hn == 0) {
        return 0;
    }
    d->heap[0] = d->heap[d->hn];
    for (;;) {
        uint32_t l = 2 * i + 1;
        uint32_t r = l + 1;
        uint32_t best = i;
        uint32_t tmp;

        if (l < d->hn && node_less(d, d->heap[l], d->heap[best])) {
            best = l;
        }
        if (r < d->hn && node_less(d, d->heap[r], d->heap[best])) {
            best = r;
        }
        if (best == i) {
            break;
        }
        tmp = d->heap[i];
        d->heap[i] = d->heap[best];
        d->heap[best] = tmp;
        i = best;
    }
    return 0;
}

static int dream_push(vanilla_dream *d, uint32_t root, uint32_t steps,
                      uint32_t size, uint32_t depth)
{
    dream_node *v;

    if (d->n == d->cap) {
        uint32_t cap = d->cap ? d->cap * 2 : 256;

        v = realloc(d->nodes, (size_t)cap * sizeof(*v));
        if (!v) {
            return -1;
        }
        d->nodes = v;
        d->cap = cap;
    }
    d->nodes[d->n] = (dream_node){ root, size, depth, steps,
                                   dream_key(steps, depth), d->seq++ };
    return heap_push(d, d->n++);
}

/* Replace the leftmost leaf with a fresh application #a #b. */
static uint32_t split_leftmost(vanilla_terms *t, uint32_t r, int *done)
{
    vanilla_term n = t->v[r];
    uint32_t na;

    if (n.kind == VANILLA_VAR || n.kind == VANILLA_OP) {
        uint32_t a = vanilla_var(t, vanilla_term_fresh(t));
        uint32_t b = vanilla_var(t, vanilla_term_fresh(t));

        *done = 1;
        return vanilla_app(t, a, b);
    }
    if (n.a != UINT32_MAX) {
        na = split_leftmost(t, n.a, done);
        if (*done) {
            return vanilla_term_add(t, n.kind, n.id, na, n.b);
        }
    }
    if (n.b != UINT32_MAX) {
        na = split_leftmost(t, n.b, done);
        if (*done) {
            return vanilla_term_add(t, n.kind, n.id, n.a, na);
        }
    }
    return r;
}

static void dream_child(vanilla_dream *d, const dream_node *p,
                        uint32_t root)
{
    uint32_t size, depth;

    if (root == UINT32_MAX) {
        return;
    }
    size = term_nodes(d->t, root, DREAM_METRIC_CAP);
    depth = term_depth(d->t, root, DREAM_METRIC_CAP);
    if (d->o.max_size && size > d->o.max_size) {
        return;
    }
    if (d->o.max_depth && depth > d->o.max_depth) {
        return;
    }
    (void)dream_push(d, root, p->steps + 1, size, depth);
}

static void dream_expand(vanilla_dream *d, const dream_node *p)
{
    vanilla_terms *t = d->t;
    uint64_t s;
    int done;

    s = vanilla_term_fresh(t);
    dream_child(d, p, vanilla_abs(t, s, p->root));

    s = vanilla_term_fresh(t);
    dream_child(d, p, vanilla_app(t, p->root, vanilla_var(t, s)));

    s = vanilla_term_fresh(t);
    dream_child(d, p, vanilla_app(t, vanilla_var(t, s), p->root));

    s = vanilla_term_fresh(t);
    dream_child(d, p, vanilla_let(t, s, p->root, vanilla_var(t, s)));

    s = vanilla_term_fresh(t);
    dream_child(d, p, vanilla_fix(t, s, p->root));

    done = 0;
    dream_child(d, p, split_leftmost(t, p->root, &done));
}

vanilla_dream *vanilla_dream_new(vanilla_terms *t,
                                 const vanilla_dream_opts *opts)
{
    vanilla_dream *d;
    uint32_t leaf;

    if (!t) {
        return NULL;
    }
    d = calloc(1, sizeof(*d));
    if (!d) {
        return NULL;
    }
    d->t = t;
    if (opts) {
        d->o = *opts;
    }
    leaf = vanilla_var(t, vanilla_term_fresh(t));
    if (leaf == UINT32_MAX || dream_push(d, leaf, 0, 1, 1) != 0) {
        vanilla_dream_free(d);
        return NULL;
    }
    leaf = vanilla_op(t, vanilla_term_fresh(t));
    if (leaf == UINT32_MAX || dream_push(d, leaf, 0, 1, 1) != 0) {
        vanilla_dream_free(d);
        return NULL;
    }
    return d;
}

int vanilla_dream_seed(vanilla_dream *d, uint32_t root)
{
    if (!d || root == UINT32_MAX || root >= d->t->n) {
        return -1;
    }
    return dream_push(d, root, 0, 1, 1);
}

int vanilla_dream_next(vanilla_dream *d, vanilla_dream_view *out)
{
    uint32_t idx;
    dream_node nd;
    vanilla_dream_view v;

    if (!d) {
        return VANILLA_DREAM_ERROR;
    }
    if (d->halted) {
        return VANILLA_DREAM_HALT;
    }
    if (d->o.max_dreams && d->dreams >= d->o.max_dreams) {
        d->halted = 1;
        return VANILLA_DREAM_HALT;
    }
    if (heap_pop(d, &idx) != 0) {
        return VANILLA_DREAM_EMPTY;
    }
    nd = d->nodes[idx];
    memset(&v, 0, sizeof(v));
    v.root = nd.root;
    v.size = nd.size;
    v.depth = nd.depth;
    v.steps = nd.steps;
    v.dream = d->dreams++;
    v.key = nd.key;
    if (out) {
        *out = v;
    }
    if (d->o.halt && d->o.halt(d->o.ctx, &v) != 0) {
        d->halted = 1;
        return VANILLA_DREAM_OK;
    }
    dream_expand(d, &nd);
    return VANILLA_DREAM_OK;
}

int vanilla_dream_run(vanilla_dream *d, uint64_t *dreamed)
{
    uint64_t n = 0;
    int rc;

    if (!d) {
        return VANILLA_DREAM_ERROR;
    }
    for (;;) {
        rc = vanilla_dream_next(d, NULL);
        if (rc != VANILLA_DREAM_OK) {
            break;
        }
        n++;
    }
    if (dreamed) {
        *dreamed = n;
    }
    return rc;
}

void vanilla_dream_free(vanilla_dream *d)
{
    if (!d) {
        return;
    }
    free(d->nodes);
    free(d->heap);
    free(d);
}
