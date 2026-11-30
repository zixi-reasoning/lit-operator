/*
 * vanilla_dream.h — the pure-dreaming DreamCoder.
 *
 * No task, no oracle, no scoring function: every counterfactual is
 * equal.  The dreamer grows lambda terms one DO at a time, pops the
 * cheapest from its frontier, and emits it.  Anything it dreams, it
 * spits out.  The only halt is the caller's condition.
 *
 * The frontier is Occam's razor, in the operator's own form: each DO
 * step and the term depth feed the explosion penalty h = e^g - 1, and
 * the rank is the negative-log key log1p(g + h) = log(e^g + g).  No
 * task score is involved; the penalty only decides which dream comes
 * next.
 */
#ifndef VANILLA_DREAM_H
#define VANILLA_DREAM_H

#include "vanilla_lambda.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t root;    /* the dreamed term in the caller's arena */
    uint32_t size;    /* tree nodes, capped at the metric bound */
    uint32_t depth;   /* tree depth */
    uint32_t steps;   /* DO operations taken from the seed */
    uint64_t dream;   /* 0-based dream number */
    double key;       /* log(e^g + g): the negative-log Occam key */
} vanilla_dream_view;

/* Observe one dream.  Return nonzero to stop the dreamer. */
typedef int (*vanilla_dream_fn)(void *ctx, const vanilla_dream_view *v);

typedef struct {
    void *ctx;
    vanilla_dream_fn halt;  /* the halt condition; NULL = never halt */
    uint64_t max_dreams;    /* 0 = no cap */
    uint32_t max_size;      /* 0 = unbounded; tree nodes */
    uint32_t max_depth;     /* 0 = unbounded */
} vanilla_dream_opts;

typedef struct vanilla_dream vanilla_dream;

enum {
    VANILLA_DREAM_OK = 0,
    VANILLA_DREAM_HALT = 1,
    VANILLA_DREAM_EMPTY = 2,
    VANILLA_DREAM_ERROR = -1
};

/* Seed the frontier with #0xN and *0xN.  The opts are copied. */
vanilla_dream *vanilla_dream_new(vanilla_terms *t,
                                 const vanilla_dream_opts *opts);

/* Seed a primitive term (a library function, a Church combinator) at
 * zero Occam cost: it is part of the language, not a grown dream.
 * Returns 0, or -1 on a bad term/OOM. */
int vanilla_dream_seed(vanilla_dream *d, uint32_t root);

/* Pop one dream and emit it through the halt callback.  A halt returns
 * OK for the dream it just saw, and HALT on the next call.  `out` may
 * be NULL. */
int vanilla_dream_next(vanilla_dream *d, vanilla_dream_view *out);

/* Dream until the halt condition fires or the frontier empties.  The
 * count is every dream emitted, including the one that halted. */
int vanilla_dream_run(vanilla_dream *d, uint64_t *dreamed);

void vanilla_dream_free(vanilla_dream *d);

#ifdef __cplusplus
}
#endif
#endif /* VANILLA_DREAM_H */
