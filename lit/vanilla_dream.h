/*
 * vanilla_dream.h — the pure-dreaming DreamCoder.
 *
 * No task, no oracle, no scoring function, no penalty on the term:
 * every counterfactual is equal.  The dreamer grows lambda terms one
 * DO at a time, pops the frontier in insertion order, and emits it.
 * Anything it dreams, it spits out.  The only halt is the caller's
 * condition.
 *
 * The machine's only penalty is exponential, h = e^g - 1, and it is on
 * the total number of states the caller executes — the operator's
 * astar_key and the ReAct state key.  Dreaming prices nothing.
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
} vanilla_dream_view;

/* Observe one dream.  Return nonzero to stop the dreamer. */
typedef int (*vanilla_dream_fn)(void *ctx, const vanilla_dream_view *v);

typedef struct {
    void *ctx;
    vanilla_dream_fn halt;  /* the halt condition; NULL = never halt */
    uint64_t max_dreams;    /* 0 = no cap */
    uint32_t max_size;      /* 0 = unbounded; tree nodes */
    uint32_t max_depth;     /* 0 = unbounded */
    /* The DreamCoder loop is autonomous: 0 = mine and learn after every
       dream (the default); N = every N dreams. */
    uint32_t mine_every;
    uint32_t mine_min_size;  /* 0 = 1 */
    uint32_t mine_min_count; /* 0 = 1: every subterm, no gate */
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

/* Seed a primitive term (a library function, a Church combinator): it
 * is part of the language, not a grown dream.  Returns 0, or -1 on a
 * bad term/OOM. */
int vanilla_dream_seed(vanilla_dream *d, uint32_t root);

/* DreamCoder's library: learn a program so that later DOs can compose
 * it with the dream being grown.  `root` is a closed abstraction of
 * `arity` arguments (a mined abstraction wrapped in lambdas); the
 * library function is applied to the current dream as its first
 * argument and to fresh leaves for the rest, and the current dream is
 * also applied to the library term, so old programs and the current one
 * join freely into higher-level programs.  The library is unbounded:
 * an identical root is not learned twice, everything else is appended.
 * Dreaming still prices nothing: the library only widens the shapes
 * that can be grown.  Returns 0, or -1 on a bad root. */
int vanilla_dream_learn(vanilla_dream *d, uint32_t root, uint32_t arity);

/* The mining half of the loop: mine the dreams emitted so far and learn
 * every abstraction into the library (unbounded).  min_size is the
 * smallest subterm mined (0 = 1, every subterm).  Returns the number of abstractions
 * learned, or -1. */
int vanilla_dream_mine(vanilla_dream *d, uint32_t min_size);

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
