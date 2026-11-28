/*
 * lit_do.h — Vanilla(), a.k.a. vanilla vanilla: the DO operator.
 *
 * One call, no options.  The tree is always kept; every visited
 * structure is recorded; the next call reuses that second-order
 * memory.  There is no keep flag, no memory switch, no configuration.
 *
 * A DO is one intervention: wire one slot, or load one word.  The
 * engine enumerates the caller's alphabet in canonical order, applies
 * the DO, runs one LIT tick, hashes the resulting structure, and
 * descends only if that structure has never been seen.  No heuristic,
 * no model, no gradients: the machine exhausts; the DO tree remembers.
 *
 * Every node also carries the post-DO machine state (V, F, dist) in a
 * state arena; a backtrack is a machine restore, not a path replay.
 */
#ifndef LIT_VANILLA_H
#define LIT_VANILLA_H

#include "lit_core.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LIT_DO_MAX 256

typedef enum {
    LIT_DO_WIRE = 0,
    LIT_DO_LOAD = 1
} lit_do_kind;

typedef struct {
    lit_do_kind kind;
    uint32_t slot;
    uint32_t src;
    uint64_t gain;
    uint64_t weight;
    uint64_t value;
} lit_do;

typedef struct lit_donode {
    struct lit_donode *parent;
    struct lit_donode *first_child;
    struct lit_donode *next_sibling;
    lit_do op;
    uint32_t depth;
    uint32_t state_id;
    uint8_t state;
} lit_donode;

#define LIT_DO_OPEN 0
#define LIT_DO_CLOSED 1
#define LIT_DO_CUT 2

/* Fill out[0..max) with the legal DOs at this node, in canonical order.
 * Return the number written. */
typedef size_t (*lit_do_gen)(void *ctx, const lit_machine *m,
                             uint32_t depth, lit_do *out, size_t max);

/* Called after every DO and one tick.  Return 1 to make this node a
 * leaf (goal or prune); 0 to descend. */
typedef int (*lit_do_eval)(void *ctx, const lit_machine *m,
                           uint32_t depth, const lit_do *path,
                           uint32_t path_len);

/* The only entry.  The second-order memory is built in and persists
 * across calls in this process.  Returns the number of newly evaluated
 * structures (seen structures are skipped). */
uint64_t lit_vanilla(lit_machine *m, lit_do_gen gen, lit_do_eval eval,
                     void *ctx, uint32_t max_depth);

/* Read-only stats; no configuration. */
uint64_t lit_vanilla_nodes(void);
uint64_t lit_vanilla_evals(void);
const lit_donode *lit_vanilla_tree(void);

#ifdef __cplusplus
}
#endif
#endif /* LIT_VANILLA_H */
