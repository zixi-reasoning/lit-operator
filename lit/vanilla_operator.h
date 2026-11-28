/*
 * vanilla_operator.h — the Vanilla operator(): brute-force
 * enumeration, the most original method.  One intervention per DO
 * node, one machine V per node in the state pool.
 *
 * A DO is one wire or one load.  The generic operator owns the DO node
 * arena, the state pool, the BFS layer frontier, and the flat C array;
 * the caller supplies the node vector, V, and the oracle.  There is no
 * game, no DFS engine, no heap ordering, and no metadata hash.
 */
#ifndef VANILLA_OPERATOR_H
#define VANILLA_OPERATOR_H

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

/* One machine V per node.  The enumeration captures a node's state
 * here; a restore is a copy from the pool. */
typedef struct {
    uint64_t *v;
    size_t n;
    size_t cap;
    uint32_t words;
} lit_state_pool;

/* Append one raw V; returns its id in *id. */
int lit_state_pool_capture(lit_state_pool *p, const uint64_t *v,
                           uint32_t words, uint32_t *id);
const uint64_t *lit_state_pool_get(const lit_state_pool *p, uint32_t id);
void lit_state_pool_free(lit_state_pool *p);

/* Stable chunked DO node arena: the tree. */
#define LIT_DO_CHUNK 65536

typedef struct {
    lit_donode **chunk;
    size_t nchunk;
    size_t used;
    size_t cap;
} lit_do_arena;

lit_donode *lit_do_alloc(lit_do_arena *a, lit_donode *parent,
                         const lit_do *op, uint32_t depth);
void lit_do_arena_free(lit_do_arena *a);

/* Flat, high-dimensional C array of the DO tree + state pool.  This is
 * the weight, not a walkthrough: parent/op/depth/state_id plus the raw V
 * of every node.  It can be saved as a binary sidecar and emitted as a
 * static const C source. */
typedef struct {
    uint32_t n;
    uint32_t words;
    uint32_t *parent;    /* UINT32_MAX = root */
    uint32_t *op;
    uint32_t *depth;
    uint32_t *state_id;
    uint64_t *state;     /* n * words */
} vanilla_tree;

int vanilla_tree_flatten(vanilla_tree *t, const lit_do_arena *a,
                         const lit_state_pool *p);
void vanilla_tree_free(vanilla_tree *t);
int vanilla_tree_save(const vanilla_tree *t, const char *path);
int vanilla_tree_load(vanilla_tree *t, const char *path);
int vanilla_tree_write_c(const vanilla_tree *t, const char *path,
                         const char *name);

/* The frontier is one BFS layer: a plain vector of caller indices.  The
 * caller expands the whole layer, builds the next layer, and swaps; there
 * is no heap and no pop-front queue. */
typedef struct {
    uint32_t *v;
    size_t n;
    size_t cap;
} lit_frontier;

void lit_frontier_init(lit_frontier *f);
int lit_frontier_push(lit_frontier *f, uint32_t idx);
void lit_frontier_clear(lit_frontier *f);
void lit_frontier_free(lit_frontier *f);

#ifdef __cplusplus
}
#endif
#endif /* VANILLA_OPERATOR_H */
