/*
 * vanilla_dream.c — the pure-dreaming DreamCoder.
 *
 * A frontier of terms, with no penalty at all.  One DO grows a term:
 * wrap it in a lambda, apply it to a fresh leaf on either side, bind it
 * in a let, tie it with fix, or split its leftmost leaf into an
 * application.  The frontier is insertion order: dreaming prices
 * nothing.  The only penalty is exponential, h = e^g - 1, and it is on
 * the total number of states the caller executes — the operator's and
 * the ReAct frontend's key, never the dreamer's.  There is no goal and
 * no score.  The caller's halt is the only stop.
 */
#include "vanilla_dream.h"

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
    uint64_t seq;
} dream_node;

typedef struct {
    uint32_t root;    /* a closed abstraction of `arity` arguments */
    uint32_t arity;
} dream_lib;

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
    /* the DreamCoder library and the dream corpus: both grow without a
       cap, the counterfactuals are the point */
    dream_lib *lib;
    uint32_t nlib, libcap;
    /* O(1) dedupe of learned roots: open addressing over root ids */
    uint32_t *root_tab;
    uint32_t root_cap, root_n;
    uint32_t *corpus;
    uint32_t ncorpus, ccap;
    vanilla_miner *miner;
};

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

/* No penalty: the frontier is insertion order, exactly the order in
 * which the dreams were grown. */
static int node_less(const vanilla_dream *d, uint32_t ia, uint32_t ib)
{
    return d->nodes[ia].seq < d->nodes[ib].seq;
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
    d->nodes[d->n] = (dream_node){ root, size, depth, steps, d->seq++ };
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

    /* DreamCoder's library application: a program learned earlier
       composes with the dream being grown.  The library function takes
       the current dream as its first argument and fresh leaves for the
       rest, so old programs and the current one join into a higher-level
       program.  A closed library term can also be passed as an
       argument. */
    if (d->nlib) {
        /* no window: the library is unbounded, so a dream forks against
           every entry it has */
        for (uint32_t i = 0; i < d->nlib; i++) {
            uint32_t term = d->lib[i].root;
            uint32_t arity = d->lib[i].arity;

            term = vanilla_app(t, term, p->root);
            for (uint32_t k = 1; k < arity && term != UINT32_MAX; k++) {
                uint64_t fresh = vanilla_term_fresh(t);

                term = vanilla_app(t, term, vanilla_var(t, fresh));
            }
            dream_child(d, p, term);
            if (arity == 0) {
                dream_child(d, p, vanilla_app(t, p->root, d->lib[i].root));
            }
        }
    }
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

static int root_seen(const vanilla_dream *d, uint32_t root)
{
    uint32_t s;

    if (!d->root_cap) {
        return 0;
    }
    s = (uint32_t)(root * 2654435761u) & (d->root_cap - 1);
    while (d->root_tab[s]) {
        if (d->root_tab[s] == root + 1) {
            return 1;
        }
        s = (s + 1) & (d->root_cap - 1);
    }
    return 0;
}

static int root_put(vanilla_dream *d, uint32_t root)
{
    if ((uint64_t)(d->root_n + 1) * 10 >= (uint64_t)d->root_cap * 7) {
        uint32_t cap = d->root_cap ? d->root_cap * 2 : 4096;
        uint32_t *tab = calloc(cap, sizeof(*tab));

        if (!tab) {
            return -1;
        }
        for (uint32_t i = 0; i < d->nlib; i++) {
            uint32_t s = (uint32_t)(d->lib[i].root * 2654435761u) &
                         (cap - 1);

            while (tab[s]) {
                s = (s + 1) & (cap - 1);
            }
            tab[s] = d->lib[i].root + 1;
        }
        free(d->root_tab);
        d->root_tab = tab;
        d->root_cap = cap;
    }
    {
        uint32_t s = (uint32_t)(root * 2654435761u) & (d->root_cap - 1);

        while (d->root_tab[s]) {
            s = (s + 1) & (d->root_cap - 1);
        }
        d->root_tab[s] = root + 1;
        d->root_n++;
    }
    return 0;
}

int vanilla_dream_learn(vanilla_dream *d, uint32_t root, uint32_t arity)
{
    if (!d || root == UINT32_MAX || root >= d->t->n) {
        return -1;
    }
    if (root_seen(d, root)) {
        return 0;   /* the same program, hash-consed */
    }
    if (d->nlib == d->libcap) {
        uint32_t cap = d->libcap ? d->libcap * 2 : 64;
        dream_lib *q = realloc(d->lib, (size_t)cap * sizeof(*q));

        if (!q) {
            return -1;
        }
        d->lib = q;
        d->libcap = cap;
    }
    d->lib[d->nlib].root = root;
    d->lib[d->nlib].arity = arity;
    d->nlib++;
    (void)root_put(d, root);
    return 0;
}

static int corpus_push(vanilla_dream *d, uint32_t root)
{
    if (d->ncorpus == d->ccap) {
        uint32_t cap = d->ccap ? d->ccap * 2 : 256;
        uint32_t *q = realloc(d->corpus, (size_t)cap * sizeof(*q));

        if (!q) {
            return -1;
        }
        d->corpus = q;
        d->ccap = cap;
    }
    d->corpus[d->ncorpus++] = root;
    return 0;
}

int vanilla_dream_mine(vanilla_dream *d, uint32_t min_size)
{
    vanilla_library l;
    uint32_t added, learned = 0;

    if (!d || d->ncorpus == 0) {
        return 0;
    }
    vanilla_library_init(&l);
    added = vanilla_mine_n(d->t, d->corpus, d->ncorpus, &l,
                           min_size ? min_size : 1,
                           d->o.mine_min_count ? d->o.mine_min_count : 1);
    for (uint32_t i = 0; i < added; i++) {
        uint32_t root = l.v[i].body;

        for (uint32_t k = l.v[i].arity; k-- > 0;) {
            root = vanilla_abs(d->t, l.v[i].params[k], root);
        }
        if (root != UINT32_MAX &&
            vanilla_dream_learn(d, root, l.v[i].arity) == 0) {
            learned++;
        }
    }
    vanilla_library_free(&l);
    return (int)learned;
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
    (void)corpus_push(d, nd.root);
    /* the DreamCoder loop is autonomous: every dream is mined and every
       abstraction learned, no cap and no interval unless the caller
       asks for one */
    if (d->o.mine_every == 0 ||
        (d->o.mine_every && d->dreams % d->o.mine_every == 0)) {
        if (!d->miner) {
            d->miner = vanilla_miner_new(d->t, d->o.mine_min_size,
                                         d->o.mine_min_count);
        }
        if (d->miner && vanilla_miner_add(d->miner, nd.root) == 0) {
            vanilla_library l;

            vanilla_library_init(&l);
            if (vanilla_miner_harvest(d->miner, &l) > 0) {
                for (uint32_t i = 0; i < l.n; i++) {
                    uint32_t root = l.v[i].body;

                    for (uint32_t k = l.v[i].arity; k-- > 0;) {
                        root = vanilla_abs(d->t, l.v[i].params[k], root);
                    }
                    if (root != UINT32_MAX) {
                        (void)vanilla_dream_learn(d, root, l.v[i].arity);
                    }
                }
            }
            vanilla_library_free(&l);
        }
    }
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
    free(d->lib);
    free(d->corpus);
    free(d->root_tab);
    vanilla_miner_free(d->miner);
    free(d);
}
