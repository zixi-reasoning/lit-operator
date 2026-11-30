/*
 * vanilla_react.c — the game console: observe, dream, act.
 *
 * The frontend owns the lambda arena and a persistent dreamer.  The
 * host sees only frames, tokens, and legal actions.  On each tick the
 * frame is copied in, the dreamer is stepped, the latest dream is
 * applied to the frame as Church numerals, the normal form is read
 * out, and one legal action is chosen.  There is no score: the token
 * index is a hash of the readout, dreaming has no order and no
 * penalty, and every executed state pays the exponential step penalty
 * log(e^S + S) — the cost is on states, never on the term.
 */
#include "vanilla_react.h"

#include "vanilla_dream.h"
#include "vanilla_lambda.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Frame words are Church numeral inputs; cap the numeral so a huge
 * cell cannot build a huge term. */
#define VANILLA_REACT_NUMERAL_MAX 4096u

/* The exponential penalty belongs to the total number of states the
 * console has executed, never to the lambda term: h = e^g - 1, ranked
 * in the negative-log domain as log1p(g + h) = log(e^g + g).  Without
 * this a ReAct loop just wastes steps. */
static double state_key(uint64_t states)
{
    double g = (double)states;

    if (g > 700.0) {
        return g;               /* log(e^g + g) ~ g */
    }
    return log(exp(g) + g);
}

struct vanilla_react {
    vanilla_react_host h;
    vanilla_react_opts o;
    vanilla_terms t;
    vanilla_dream *d;
    vanilla_react_frame f;
    uint64_t cell[VANILLA_REACT_CELLS];
    uint64_t tick;
    uint64_t states;   /* total states executed: the step penalty's g */
    uint32_t church[VANILLA_REACT_NUMERAL_MAX + 1];
    uint32_t root;
    uint32_t steps, size, depth;
    double key;
    uint64_t shape;
    uint32_t last_dreams;
    uint32_t ntoken;
    uint64_t token[VANILLA_REACT_TOKENS];
    int have_frame, have_dream, has_act, done;
    vanilla_react_action act;
};

static void react_view_fill(const vanilla_react *r, vanilla_react_view *v)
{
    memset(v, 0, sizeof(*v));
    v->tick = r->tick;
    v->dreams = r->last_dreams;
    v->steps = r->steps;
    v->states = r->states;
    v->size = r->size;
    v->depth = r->depth;
    v->key = r->key;
    v->shape = r->shape;
    v->ntoken = r->ntoken;
    if (r->ntoken) {
        memcpy(v->token, r->token, (size_t)r->ntoken * sizeof(*r->token));
    }
    v->has_act = r->has_act;
    v->act = r->act;
    v->done = r->done;
}

static uint32_t token_index(const uint64_t *tok, uint32_t n, uint32_t acts)
{
    uint64_t h = 1469598103934665603ULL;
    uint32_t i;

    for (i = 0; i < n; i++) {
        h ^= tok[i];
        h *= 1099511628211ULL;
    }
    return (uint32_t)(h % acts);
}

static uint32_t react_church(vanilla_react *r, uint64_t value)
{
    uint32_t v;

    if (value > VANILLA_REACT_NUMERAL_MAX) {
        value = VANILLA_REACT_NUMERAL_MAX;
    }
    v = r->church[value];
    if (v == UINT32_MAX) {
        v = vanilla_church(&r->t, (uint32_t)value);
        r->church[value] = v;
    }
    return v;
}

static void react_execute(vanilla_react *r)
{
    uint32_t term = r->root;
    uint32_t nf, i, n;
    uint64_t fuel;

    r->ntoken = 0;
    if (!r->have_dream || !r->have_frame) {
        return;
    }
    n = r->f.n;
    for (i = 0; i < n; i++) {
        uint32_t arg = react_church(r, r->cell[i]);

        if (arg == UINT32_MAX) {
            return;
        }
        term = vanilla_app(&r->t, term, arg);
        if (term == UINT32_MAX) {
            return;
        }
    }
    fuel = r->o.fuel ? r->o.fuel : VANILLA_FUEL_DEFAULT;
    if (vanilla_normal_form(&r->t, term, fuel, &nf) != VANILLA_OK) {
        return;
    }
    {
        uint32_t num;
        int truth;

        if (vanilla_church_value(&r->t, nf, &num) == VANILLA_OK) {
            r->token[0] = num;
            r->ntoken = 1;
            return;
        }
        if (vanilla_bool_value(&r->t, nf, &truth) == VANILLA_OK) {
            r->token[0] = truth ? 1u : 0u;
            r->ntoken = 1;
            return;
        }
    }
    r->ntoken = vanilla_readout(&r->t, nf, r->token, VANILLA_REACT_TOKENS);
}

static void react_seed_math(vanilla_react *r)
{
    uint32_t (*fn[])(vanilla_terms *) = {
        vanilla_add,
        vanilla_mul,
        vanilla_pow,
        vanilla_sub,
        vanilla_leq
    };
    size_t i;

    for (i = 0; i < sizeof(fn) / sizeof(fn[0]); i++) {
        uint32_t root = fn[i](&r->t);

        if (root != UINT32_MAX) {
            (void)vanilla_dream_seed(r->d, root);
        }
    }
}

vanilla_react *vanilla_react_new(const vanilla_react_host *host,
                                 const vanilla_react_opts *opts)
{
    vanilla_react *r;
    vanilla_dream_opts dopt;
    uint32_t i;

    if (!host || !host->observe || !host->legal || !host->act) {
        return NULL;
    }
    r = calloc(1, sizeof(*r));
    if (!r) {
        return NULL;
    }
    r->h = *host;
    if (opts) {
        r->o = *opts;
    }
    if (r->o.dreams_per_tick == 0) {
        r->o.dreams_per_tick = 1;
    }
    vanilla_terms_init(&r->t);
    memset(&dopt, 0, sizeof(dopt));
    dopt.max_size = r->o.max_size;
    dopt.max_depth = r->o.max_depth;
    r->d = vanilla_dream_new(&r->t, &dopt);
    if (!r->d) {
        vanilla_terms_free(&r->t);
        free(r);
        return NULL;
    }
    for (i = 0; i <= VANILLA_REACT_NUMERAL_MAX; i++) {
        r->church[i] = UINT32_MAX;
    }
    react_seed_math(r);
    r->f.cell = r->cell;
    r->root = UINT32_MAX;
    return r;
}

int vanilla_react_observe(vanilla_react *r, const vanilla_react_frame *f)
{
    uint32_t n;

    if (!r || !f || (!f->cell && f->n)) {
        return -1;
    }
    n = f->n < VANILLA_REACT_CELLS ? f->n : VANILLA_REACT_CELLS;
    if (n) {
        memcpy(r->cell, f->cell, (size_t)n * sizeof(*r->cell));
    }
    r->f.cell = r->cell;
    r->f.n = n;
    r->f.tick = f->tick;
    r->tick = f->tick;
    r->states++;   /* one more state executed */
    r->have_frame = 1;
    return 0;
}

int vanilla_react_dream(vanilla_react *r, uint32_t n)
{
    uint32_t i, got = 0;
    vanilla_dream_view v;

    if (!r) {
        return -1;
    }
    for (i = 0; i < n; i++) {
        int rc = vanilla_dream_next(r->d, &v);

        if (rc != VANILLA_DREAM_OK) {
            break;
        }
        r->root = v.root;
        r->steps = v.steps;
        r->size = v.size;
        r->depth = v.depth;
        /* the only penalty: the exponential step cost on the total
           number of states executed.  The dream itself is free. */
        r->key = state_key(r->states);
        r->shape = vanilla_shape(&r->t, v.root);
        r->have_dream = 1;
        got++;
    }
    r->last_dreams = got;
    return (int)got;
}

int vanilla_react_act(vanilla_react *r, vanilla_react_view *out)
{
    const vanilla_react_action *acts = NULL;
    uint32_t na = 0;

    if (!r) {
        return -1;
    }
    r->has_act = 0;
    memset(&r->act, 0, sizeof(r->act));
    react_execute(r);
    if (r->ntoken && r->h.legal(r->h.ctx, &r->f, &acts, &na) == 0 &&
        na > 0 && acts) {
        int done = 0;
        uint32_t idx = r->o.act_mod == 1
            ? (uint32_t)(r->token[0] % na)
            : token_index(r->token, r->ntoken, na);

        r->act = acts[idx];
        r->has_act = 1;
        if (r->h.act(r->h.ctx, &r->act, &done) != 0 || done) {
            r->done = 1;
        }
    }
    if (out) {
        react_view_fill(r, out);
    }
    return 0;
}

int vanilla_react_tick(vanilla_react *r, vanilla_react_view *out)
{
    vanilla_react_frame f;
    uint32_t n;

    if (!r) {
        return -1;
    }
    memset(&f, 0, sizeof(f));
    if (r->h.observe(r->h.ctx, &f) != 0) {
        return -1;
    }
    if (vanilla_react_observe(r, &f) != 0) {
        return -1;
    }
    n = r->o.dreams_per_tick ? r->o.dreams_per_tick : 1;
    (void)vanilla_react_dream(r, n);
    return vanilla_react_act(r, out);
}

int vanilla_react_write_dream(const vanilla_react *r, FILE *f)
{
    if (!r || !f || !r->have_dream || r->root >= r->t.n) {
        return -1;
    }
    return vanilla_term_write(&r->t, r->root, f);
}

void vanilla_react_dream_info(const vanilla_react *r, uint32_t *size,
                              uint32_t *depth, double *key)
{
    if (!r) {
        return;
    }
    if (size) {
        *size = r->size;
    }
    if (depth) {
        *depth = r->depth;
    }
    if (key) {
        *key = r->key;
    }
}

int vanilla_react_eval(vanilla_react *r, uint64_t token, uint64_t *out)
{
    uint32_t arg, term, nf, num;
    uint64_t tok[VANILLA_REACT_TOKENS];
    int n;

    if (!r || !out || !r->have_dream) {
        return -1;
    }
    arg = react_church(r, token);
    if (arg == UINT32_MAX) {
        return -1;
    }
    term = vanilla_app(&r->t, r->root, arg);
    if (term == UINT32_MAX) {
        return -1;
    }
    if (vanilla_normal_form(&r->t, term,
                            r->o.fuel ? r->o.fuel : VANILLA_FUEL_DEFAULT,
                            &nf) != VANILLA_OK) {
        return -1;
    }
    if (vanilla_church_value(&r->t, nf, &num) == VANILLA_OK) {
        *out = num;
        return 0;
    }
    n = vanilla_readout(&r->t, nf, tok, VANILLA_REACT_TOKENS);
    *out = n ? tok[0] : 0;
    return 0;
}

void vanilla_react_free(vanilla_react *r)
{
    if (!r) {
        return;
    }
    vanilla_dream_free(r->d);
    vanilla_terms_free(&r->t);
    free(r);
}
