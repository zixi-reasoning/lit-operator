/*
 * vanilla_operator.h — the Vanilla operator(): brute-force
 * enumeration, the most original method.  One intervention per DO
 * node, one complete machine state per node in the state pool.
 *
 * A DO is one wire or one load.  The generic operator owns the DO node
 * arena, the state pool, the A* priority queue, and the flat C array;
 * the caller supplies the machine, the node vector/actions, and the
 * oracle.  There is no game, no DFS engine, and no metadata hash.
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

/* One complete settled machine state per node: V, the wiring
 * (src/gain/weight), dist, and the last strict-less difference mask
 * (diff, per slot).  Wiring is machine state: if a branch reconnects, a
 * restore must put the wiring back too, or counterfactual worlds
 * contaminate each other.  The mask is machine state too: it is the
 * spatial half of the reduction and must survive a restore.  Capture
 * requires pending == 0; a state is taken between ticks, never in the
 * middle of one. */
typedef struct {
    uint64_t *v;        /* cap * words */
    uint32_t *src;      /* cap * words */
    uint64_t *gain;     /* cap * words */
    uint64_t *weight;   /* cap * words */
    uint64_t *dist;     /* cap * clusters */
    uint64_t *diff;     /* cap * words */
    size_t n;
    size_t cap;
    uint32_t words;     /* slots * clusters */
    uint32_t slots;
    uint32_t clusters;
    uint32_t bits;
} lit_state_pool;

/* Capture the whole machine into the pool; returns its id in *id.
 * Restore writes V, wiring, dist, and diff back and forces the flat
 * graph to rebuild on the next tick.  Returns 0, or -1 on mismatch/OOM. */
int lit_state_pool_capture(lit_state_pool *p, const lit_machine *m,
                           uint32_t *id);
int lit_state_pool_restore(const lit_state_pool *p, uint32_t id,
                           lit_machine *m);
const uint64_t *lit_state_pool_get(const lit_state_pool *p, uint32_t id);
void lit_state_pool_free(lit_state_pool *p);

/* Apply one DO to a settled machine, in every cluster: a LOAD writes
 * value at slot (masked to L), a WIRE reconnects slot.  No tick; the
 * caller calls lit_machine_step() next.  Returns 0 or -1. */
int lit_do_apply(lit_machine *m, const lit_do *d);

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
 * the weight, not a walkthrough: parent, the full DO (kind/slot/src/
 * gain/weight/value), depth, state_id, plus the complete machine state
 * (V + wiring + dist + diff) of every node.  Root has parent UINT32_MAX
 * and no usable DO.  It can be saved as a binary sidecar and emitted as
 * a static const C source. */
typedef struct {
    uint32_t n;
    uint32_t words;     /* slots * clusters per state */
    uint32_t slots;
    uint32_t clusters;
    uint32_t bits;
    uint32_t *parent;   /* UINT32_MAX = root */
    uint32_t *kind;
    uint32_t *slot;
    uint32_t *do_src;
    uint64_t *gain;     /* DO gain */
    uint64_t *weight;   /* DO weight */
    uint64_t *value;    /* LOAD value */
    uint32_t *depth;
    uint32_t *state_id;
    uint64_t *state;         /* n * words: V */
    uint32_t *state_src;     /* n * words */
    uint64_t *state_gain;    /* n * words */
    uint64_t *state_weight;  /* n * words */
    uint64_t *state_dist;    /* n * clusters */
    uint64_t *state_diff;    /* n * words */
} vanilla_tree;

int vanilla_tree_flatten(vanilla_tree *t, const lit_do_arena *a,
                         const lit_state_pool *p);
void vanilla_tree_free(vanilla_tree *t);
int vanilla_tree_save(const vanilla_tree *t, const char *path);
int vanilla_tree_load(vanilla_tree *t, const char *path);
int vanilla_tree_write_c(const vanilla_tree *t, const char *path,
                         const char *name);

/* A* open list: a binary min-heap of caller node indices ordered by
 * f = g + h.  Ties prefer smaller h, then earlier insertion.  The caller
 * owns g/h and the closed set; the queue only orders.  Duplicate entries
 * are allowed: the caller skips stale pops.  There is no BFS layer. */
typedef struct {
    uint32_t node;   /* caller node index */
    double f;        /* g + h */
    double g;
    double h;
    uint64_t seq;    /* insertion order, for stable ties */
} lit_astar_entry;

typedef struct {
    lit_astar_entry *v;
    size_t n;
    size_t cap;
    uint64_t seq;
} lit_astar;

void lit_astar_init(lit_astar *a);
int lit_astar_push(lit_astar *a, uint32_t node, double g, double h);
int lit_astar_pop(lit_astar *a, lit_astar_entry *out);
const lit_astar_entry *lit_astar_peek(const lit_astar *a);
size_t lit_astar_size(const lit_astar *a);
void lit_astar_clear(lit_astar *a);
void lit_astar_free(lit_astar *a);

/* Generic A* program search.  The operator owns the open list, the
 * path nodes, and the seen set; the host owns the game.  The host
 * supplies the root observation, the actions at a state, and the
 * transition/oracle; the operator never interprets an action.
 *
 * kind 0 is a primitive host action (id, plus x/y for a click), kind 1
 * is a host macro (id is its index).  cost is the expanded step cost.
 * The host returns h for each child (survival, distance, 0, ...); the
 * queue orders by f = g + h.  Keys are 128-bit host observations.
 * Goal is checked when a node is popped; duplicates are dropped when
 * they are generated (seen set). */
typedef struct {
    uint32_t kind;
    uint32_t id;
    uint32_t x;
    uint32_t y;
    uint32_t cost;
} lit_action;

typedef struct {
    uint64_t hi;
    uint64_t lo;
} lit_key;

typedef struct {
    void *ctx;
    int (*root)(void *ctx, lit_key *key, int *goal, int *dead);
    int (*actions)(void *ctx, const lit_key *key,
                   const lit_action **acts, size_t *n);
    /* Batch expansion: one game-engine round trip per parent.  The host
       evaluates acts[0..nacts) from the state at path and fills keys,
       goals, deads, and hs.  Returns 0. */
    int (*expand)(void *ctx, const lit_action *path, size_t path_len,
                  const lit_action *acts, const uint64_t *child_g,
                  size_t nacts, lit_key *keys, int *goals,
                  int *deads, double *hs);
    int (*eval)(void *ctx, const lit_action *path, size_t path_len,
                const lit_action *act, uint64_t child_g,
                lit_key *child, int *goal, int *dead, double *h);
    double (*h)(void *ctx, int goal, uint64_t g);  /* root/anchor */
    void (*event)(void *ctx, const lit_action *path, size_t path_len,
                  uint64_t pops, uint64_t nodes, size_t open,
                  double g, double f, int goal);
} lit_host;

typedef struct {
    uint64_t max_steps;   /* 0 = unlimited */
    uint64_t max_nodes;   /* 0 = unlimited; counts pops */
} lit_search_opts;

typedef struct {
    lit_action *acts;
    size_t n;
    uint64_t pops;
    uint64_t nodes;
} lit_path;

enum {
    LIT_SEARCH_FOUND = 0,
    LIT_SEARCH_EMPTY = 1,
    LIT_SEARCH_BUDGET = 2,
    LIT_SEARCH_ERROR = -1
};

int lit_search_run(const lit_host *host, const lit_search_opts *opts,
                   lit_path *out);

/* A persistent search session: the tree, seen set, and open list keep
 * growing.  A found path becomes the anchor for the next level; the
 * next continue clears the open list and grows from that node.  The
 * host's root callback is used once, at session creation. */
typedef struct lit_search lit_search;
lit_search *lit_search_new(const lit_host *host);
int lit_search_continue(lit_search *s, const lit_search_opts *opts,
                        lit_path *out);
void lit_search_free(lit_search *s);
void lit_path_free(lit_path *p);

#ifdef __cplusplus
}
#endif
#endif /* VANILLA_OPERATOR_H */
