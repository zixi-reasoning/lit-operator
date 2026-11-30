/*
 * vanilla_operator.h — the Vanilla operator(): brute-force
 * enumeration, the most original method.  One intervention per DO
 * node.  The tree stores the interventions, not the machine states:
 * any node's state is replayed from the root DO chain on the metal.
 *
 * A DO is one wire or one load.  The generic operator owns the DO node
 * arena, the A* priority queue, and the flat C array; the caller
 * supplies the machine, the node vector/actions, and the oracle.  There
 * is no game, no DFS engine, and no metadata hash.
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
    uint8_t state;
} lit_donode;

#define LIT_DO_OPEN 0
#define LIT_DO_CLOSED 1
#define LIT_DO_CUT 2

/* Apply one DO to a settled machine, in every cluster: a LOAD writes
 * value at slot (masked to L), a WIRE reconnects slot.  No tick; the
 * caller calls lit_machine_step() next.  Returns 0 or -1. */
int lit_do_apply(lit_machine *m, const lit_do *d);

/* Rebuild a node's machine state by replaying its DO chain from the
 * root: `m` must already hold the root machine state (before the first
 * intervention), and the root node replays nothing.  Wiring made by
 * WIRE DOs is replayed too, so counterfactual worlds never contaminate
 * each other.  Returns 0 or -1. */
int lit_do_restore(const lit_donode *node, lit_machine *m);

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

/* Flat, high-dimensional C array of the DO tree.  This is the weight,
 * not a walkthrough: parent, the full DO (kind/slot/src/gain/weight/
 * value), depth, plus the root machine state stored once.  Every other
 * node's state is replayed from its DO chain; no per-node state is
 * stored.  Root has parent UINT32_MAX and no usable DO.  It can be
 * saved as a binary sidecar and emitted as a static const C source. */
typedef struct {
    uint32_t n;
    uint32_t words;     /* slots * clusters */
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
    /* the root machine state, one copy */
    uint64_t *root_v;       /* words */
    uint32_t *root_src;     /* words */
    uint64_t *root_gain;    /* words */
    uint64_t *root_weight;  /* words */
    uint64_t *root_dist;    /* clusters */
    uint64_t *root_diff;    /* words */
} vanilla_tree;

int vanilla_tree_flatten(vanilla_tree *t, const lit_do_arena *a,
                         const lit_machine *root);
/* Replay flat-tree node i from the stored root state into m. */
int vanilla_tree_restore(const vanilla_tree *t, uint32_t i,
                         lit_machine *m);
void vanilla_tree_free(vanilla_tree *t);
int vanilla_tree_save(const vanilla_tree *t, const char *path);
int vanilla_tree_load(vanilla_tree *t, const char *path);
int vanilla_tree_write_c(const vanilla_tree *t, const char *path,
                         const char *name);

/* A* open list: a binary min-heap of caller node indices ordered by
 * f = g + h, where the heuristic h is the operator's own exploding
 * step penalty, h(g) = e^g - 1.  The host has no heuristic and none is
 * trusted: the explosion is the only signal.  The heap compares f in
 * the negative-log domain, -log(1/(1+f)) = log1p(f) = log(e^g + g),
 * which is monotone in f and never overflows: the order is exactly the
 * explosion's order, but deep keys stay finite and distinguishable.
 * Ties prefer smaller g, then earlier insertion.  The caller owns g
 * and the closed set; the queue only orders.  Duplicate entries are
 * allowed: the caller skips stale pops.  There is no BFS layer. */
typedef struct {
    uint32_t node;   /* caller node index */
    double f;        /* log1p(g + h): the negative-log ranking key */
    double g;        /* step count */
    double h;        /* e^g - 1: the operator's explosion heuristic */
    uint64_t seq;    /* insertion order, for stable ties */
} lit_astar_entry;

typedef struct {
    lit_astar_entry *v;
    size_t n;
    size_t cap;
    uint64_t seq;
} lit_astar;

void lit_astar_init(lit_astar *a);
int lit_astar_push(lit_astar *a, uint32_t node, double g);
int lit_astar_pop(lit_astar *a, lit_astar_entry *out);
const lit_astar_entry *lit_astar_peek(const lit_astar *a);
size_t lit_astar_size(const lit_astar *a);
void lit_astar_clear(lit_astar *a);
void lit_astar_free(lit_astar *a);

/* Generic A* program search.  The operator owns the open list, the
 * path nodes, the seen set, and the heuristic; the host owns the game.
 * The host supplies the root observation, the actions at a state, and
 * the transition/oracle; the operator never interprets an action.
 *
 * kind 0 is a primitive host action (id, plus x/y for a click), kind 1
 * is a host macro (id is its index).  cost is the expanded step cost.
 * The queue ranks by f = g + h with the operator's exploding step
 * heuristic h = e^g - 1, compared in the negative-log domain; nothing
 * else is trusted.  Keys are 128-bit host observations.  Goal is
 * checked when a node is popped; duplicates are dropped when they are
 * generated (seen set). */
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

/* A read-only view of one node of the search tree, for a host that
 * chooses the next intervention itself (jump/backtrack to any node,
 * not just the open frontier).  Indices are stable: a node index never
 * changes and nodes are only appended. */
typedef struct {
    uint32_t parent;   /* UINT32_MAX = root */
    uint32_t depth;
    uint64_t g;
    lit_key key;
    uint8_t goal;
    uint8_t dead;
} lit_node_view;

/* Optional host choice.  When set on the host, the operator does not
 * pop the open list: it asks the host for any node index in [0, n) and
 * expands that node (a node already expanded may be chosen again:
 * backtracking).  The seen set is bypassed, so every intervention
 * creates a new branch; dead nodes are kept in the tree for the host.
 * Return 0 and write the index, or non-zero to stop the search (the
 * driver returns LIT_SEARCH_EMPTY).  The host owns the policy; the
 * operator only exposes the tree. */
typedef int (*lit_choose_fn)(void *ctx, const lit_node_view *nodes,
                             size_t n, uint32_t *node);

typedef struct {
    void *ctx;
    int (*root)(void *ctx, lit_key *key, int *goal, int *dead);
    /* The host rebuilds the state by replaying `path` from the root; no
       per-node machine state is stored anywhere.  With choose set the
       key is informational only. */
    int (*actions)(void *ctx, const lit_action *path, size_t path_len,
                   const lit_action **acts, size_t *n);
    /* Batch expansion: one game-engine round trip per parent.  The host
       evaluates acts[0..nacts) from the state at path and fills keys,
       goals, and deads.  Returns 0. */
    int (*expand)(void *ctx, const lit_action *path, size_t path_len,
                  const lit_action *acts, const uint64_t *child_g,
                  size_t nacts, lit_key *keys, int *goals,
                  int *deads);
    int (*eval)(void *ctx, const lit_action *path, size_t path_len,
                const lit_action *act, uint64_t child_g,
                lit_key *child, int *goal, int *dead);
    /* Optional O(1) restore.  The operator calls it with the popped
       node's key before asking the host for actions; returning 0 means
       the world is already at that node, so the host may skip the reset
       plus path replay.  Non-zero is not an error: the host falls back
       to its own restore. */
    int (*seek)(void *ctx, const lit_key *key);
    void (*event)(void *ctx, const lit_action *path, size_t path_len,
                  uint64_t pops, uint64_t nodes, size_t open,
                  double g, double f, int goal);
    lit_choose_fn choose;   /* optional: jump/backtrack policy */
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

/* Persist a search session: the tree nodes (parent, action, key, g,
 * depth, goal, dead), the open list, and the anchor.  JSON is the
 * inspectable text form; safetensors is the tensor form, one U32/U64/U8
 * tensor per node array, little-endian.  Loading rebinds the host
 * without calling its root callback, so the next continue resumes the
 * tree; the game itself stays in the host. */
int lit_search_save_json(const lit_search *s, const char *path);
int lit_search_save_safetensors(const lit_search *s, const char *path);
lit_search *lit_search_load_json(const lit_host *host, const char *path);
lit_search *lit_search_load_safetensors(const lit_host *host,
                                        const char *path);

/* ---------------------------------------------------------------- */
/* The Vanilla lambda arithmetic core lives in vanilla_lambda.h:     */
/* terms, Church numerals, fix, the normalizer, and the mining walk. */
/* This header is only the operator and its DO tree.                 */
/* ---------------------------------------------------------------- */

#ifdef __cplusplus
}
#endif
#endif /* VANILLA_OPERATOR_H */
