/* lit_ooo.h - out-of-order issue as a finite-state machine.
 *
 * A micro-op f_i is legal to issue only when every predecessor it still
 * needs is done.  There is no heuristic and no speculation: the caller
 * gives the predecessor relation, and this module advances each op
 * through READY -> ISSUE -> EXEC -> COMMIT under a deterministic rule.
 *
 * Three decisions are deliberately separate:
 *
 *   predecessor relation   decides whether an op may execute;
 *   deterministic order    decides which READY op is issued first;
 *   commit rule            decides when a result becomes architectural.
 *
 * This module issues the lowest-numbered READY op and commits strictly
 * in op order.  A later op may execute early, but its result waits in
 * EXEC until every lower-numbered op has committed.  That is the usual
 * precise-retirement rule; it keeps the architectural state exact even
 * though execution order is not.
 *
 * An op may also hold a predecessor that lives outside this window,
 * for example a longer instruction still in flight from the previous
 * window.  lit_ooo_hold() counts it in p_i; lit_ooo_release() says its
 * result arrived.  Such an op stays out of READY without needing a
 * fifth state.
 *
 * The state is static: one schedule is open process-wide, there is no
 * allocator, and the module is not reentrant.  It is a standalone,
 * secondary issue-control layer for a modern parallel CPU, not part of
 * the M robot-group cycle (all 128 lanes of one vCPU share one PC) and
 * not a change to
 *     V_{t+1} = V_t F_t.
 */

#ifndef LIT_OOO_H
#define LIT_OOO_H

#include <stdint.h>

#define LIT_OOO_MAX 128

typedef enum LitOpState {
    LIT_OP_READY = 0,   /* not issued; eligible only while p_i == 0 */
    LIT_OP_ISSUE,       /* selected, waiting for EXEC */
    LIT_OP_EXEC,        /* executed; result waits for its commit turn */
    LIT_OP_COMMIT       /* architectural; predecessors may now proceed */
} LitOpState;

/* Reset to an empty, closed schedule. */
void lit_ooo_clear(void);

/* Open a schedule with count ops, numbered 0..count-1.  Old state and
 * traces are discarded.  Returns 1, or 0 if count is out of range. */
int lit_ooo_begin(int count);

/* Declare that op reads the result of pred.  Returns 1, or 0 for an
 * out-of-range index, a self edge, or a duplicate edge. */
int lit_ooo_depend(int op, int pred);

/* Add one unresolved predecessor that is not an op of this window.
 * Returns 1, or 0 for a bad index. */
int lit_ooo_hold(int op);

/* Retire one external predecessor of op.  Returns 1 if a hold was
 * outstanding, 0 otherwise. */
int lit_ooo_release(int op);

/* Remaining predecessors: uncommitted window ops plus external holds. */
int lit_ooo_pred_count(int op);

/* True while op has never been issued and its predecessor count is 0. */
int lit_ooo_ready(int op);

/* Execute one eligible op immediately: READY -> ISSUE -> EXEC in one
 * call.  The ISSUE state is transient, but the issue trace records this
 * op, and a later lit_ooo_tick() retires it at its program-order turn.
 * The M robot-group cycle no longer calls this: one vCPU issues one
 * shared instruction to all 128 lanes.  The function remains for a host
 * that uses this standalone module, for example the 128-vCPU scheduling
 * layer.  Returns 1 if the op was eligible, 0 otherwise. */
int lit_ooo_execute(int op);

/* State value, or -1 for an out-of-range op. */
int lit_ooo_state(int op);

/* Advance one tick: finish last tick's ISSUE, commit from the head of
 * the window while it is EXEC, then issue at most one READY op.
 * Returns 1 if the tick made progress, 0 if every op has committed,
 * and -1 if nothing can move (an external hold or a cycle). */
int lit_ooo_tick(void);

/* Tick until complete.  Returns the number of ticks on success, -1 on
 * a stall.  With outstanding holds this stops once only holds remain;
 * the caller must lit_ooo_release() and call again. */
int lit_ooo_run(void);

int lit_ooo_ticks(void);
int lit_ooo_issued_count(void);
int lit_ooo_committed_count(void);

/* nth op in issue or commit order, or -1.  Issue order is execution
 * order; commit order is always 0, 1, 2, ... in this module. */
int lit_ooo_issue_order(int nth);
int lit_ooo_commit_order(int nth);

#endif /* LIT_OOO_H */
