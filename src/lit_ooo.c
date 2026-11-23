/* lit_ooo.c - deterministic out-of-order issue over a predecessor DAG.
 *
 * One static schedule is open at a time.  Each tick:
 *
 *   1. EXEC   - the op issued last tick finishes;
 *   2. COMMIT - retire from the head of the window while it is EXEC,
 *               so architectural order is exact;
 *   3. ISSUE  - take the lowest-numbered READY op whose p_i is 0.
 *
 * p_i counts every predecessor that has not committed plus any external
 * hold.  A predecessor is spent at COMMIT, not at EXEC, because a
 * precise machine lets dependent work observe only architectural
 * results.  If no stage moves, the schedule is stuck: a cycle in the
 * graph, or an external predecessor still outstanding.
 *
 * There is no speculation, no ranking function, and no randomness.
 * The lowest index is the whole issue policy.  Width, latency, and
 * critical path are performance knobs for another layer.
 */

#include "lit_ooo.h"

typedef struct LitOOORec {
    uint64_t deps[2];   /* bit p set: this op reads op p */
    uint16_t remaining; /* uncommitted window preds + external holds */
    uint16_t holds;     /* the external part of remaining */
    uint8_t state;      /* LitOpState */
} LitOOORec;

static LitOOORec ooo_ops[LIT_OOO_MAX];
static int ooo_count;
static int ooo_head;        /* lowest op not yet committed */
static int ooo_pending;     /* op in ISSUE waiting to EXEC, or -1 */
static int ooo_ticks;
static int ooo_issue_n;
static int ooo_commit_n;
static uint8_t ooo_issue_trace[LIT_OOO_MAX];
static uint8_t ooo_commit_trace[LIT_OOO_MAX];

static int ooo_valid(int op) {
    return op >= 0 && op < ooo_count;
}

static int ooo_has_dep(int op, int pred) {
    return (ooo_ops[op].deps[pred >> 6] >> (pred & 63)) & 1u;
}

static void ooo_set_dep(int op, int pred) {
    ooo_ops[op].deps[pred >> 6] |= (uint64_t)1u << (pred & 63);
}

void lit_ooo_clear(void) {
    for (int i = 0; i < LIT_OOO_MAX; ++i) {
        ooo_ops[i].deps[0] = 0;
        ooo_ops[i].deps[1] = 0;
        ooo_ops[i].remaining = 0;
        ooo_ops[i].holds = 0;
        ooo_ops[i].state = LIT_OP_READY;
    }
    ooo_count = 0;
    ooo_head = 0;
    ooo_pending = -1;
    ooo_ticks = 0;
    ooo_issue_n = 0;
    ooo_commit_n = 0;
}

int lit_ooo_begin(int count) {
    if (count <= 0 || count > LIT_OOO_MAX)
        return 0;
    lit_ooo_clear();
    ooo_count = count;
    return 1;
}

int lit_ooo_depend(int op, int pred) {
    if (!ooo_valid(op) || !ooo_valid(pred) || op == pred)
        return 0;
    /* The predecessor relation is configuration, not a runtime input. */
    if (ooo_issue_n != 0 || ooo_commit_n != 0 || ooo_pending >= 0)
        return 0;
    if (ooo_has_dep(op, pred))
        return 0;
    ooo_set_dep(op, pred);
    ooo_ops[op].remaining++;
    return 1;
}

int lit_ooo_hold(int op) {
    if (!ooo_valid(op))
        return 0;
    if (ooo_issue_n != 0 || ooo_commit_n != 0 || ooo_pending >= 0)
        return 0;
    ooo_ops[op].holds++;
    ooo_ops[op].remaining++;
    return 1;
}

int lit_ooo_release(int op) {
    if (!ooo_valid(op) || ooo_ops[op].holds == 0)
        return 0;
    ooo_ops[op].holds--;
    ooo_ops[op].remaining--;
    return 1;
}

int lit_ooo_pred_count(int op) {
    return ooo_valid(op) ? (int)ooo_ops[op].remaining : -1;
}

int lit_ooo_ready(int op) {
    return ooo_valid(op)
        && ooo_ops[op].state == LIT_OP_READY
        && ooo_ops[op].remaining == 0;
}

int lit_ooo_state(int op) {
    return ooo_valid(op) ? (int)ooo_ops[op].state : -1;
}

int lit_ooo_execute(int op) {
    if (!ooo_valid(op))
        return 0;
    if (ooo_ops[op].state != LIT_OP_READY
        || ooo_ops[op].remaining != 0)
        return 0;

    /* Issue and execute complete in this call.  The trace still records
     * execution order, and lit_ooo_tick() retires from the head, so a
     * later call may execute while an earlier one waits to commit. */
    ooo_ops[op].state = LIT_OP_ISSUE;
    ooo_issue_trace[ooo_issue_n++] = (uint8_t)op;
    ooo_ops[op].state = LIT_OP_EXEC;
    return 1;
}

int lit_ooo_tick(void) {
    int progress = 0;

    if (ooo_count == 0)
        return 0;
    if (ooo_commit_n == ooo_count)
        return 0;

    /* EXEC: last tick's issue completes. */
    if (ooo_pending >= 0) {
        ooo_ops[ooo_pending].state = LIT_OP_EXEC;
        ooo_pending = -1;
        progress = 1;
    }

    /* COMMIT: retire in order from the head of the window. */
    while (ooo_head < ooo_count
           && ooo_ops[ooo_head].state == LIT_OP_EXEC) {
        int done = ooo_head;

        ooo_ops[done].state = LIT_OP_COMMIT;
        ooo_commit_trace[ooo_commit_n++] = (uint8_t)done;
        for (int i = done + 1; i < ooo_count; ++i)
            if (ooo_has_dep(i, done))
                ooo_ops[i].remaining--;
        ooo_head++;
        progress = 1;
    }
    if (ooo_commit_n == ooo_count) {
        if (progress)
            ooo_ticks++;
        return 0;
    }

    /* ISSUE: lowest-numbered eligible op.  This is the only policy. */
    for (int i = 0; i < ooo_count; ++i) {
        if (ooo_ops[i].state == LIT_OP_READY
            && ooo_ops[i].remaining == 0) {
            ooo_ops[i].state = LIT_OP_ISSUE;
            ooo_issue_trace[ooo_issue_n++] = (uint8_t)i;
            ooo_pending = i;
            progress = 1;
            break;
        }
    }

    if (!progress)
        return -1;
    ooo_ticks++;
    return 1;
}

int lit_ooo_run(void) {
    for (;;) {
        int rc = lit_ooo_tick();

        if (rc <= 0)
            return rc == 0 ? ooo_ticks : -1;
    }
}

int lit_ooo_ticks(void) {
    return ooo_ticks;
}

int lit_ooo_issued_count(void) {
    return ooo_issue_n;
}

int lit_ooo_committed_count(void) {
    return ooo_commit_n;
}

int lit_ooo_issue_order(int nth) {
    return nth >= 0 && nth < ooo_issue_n ? (int)ooo_issue_trace[nth] : -1;
}

int lit_ooo_commit_order(int nth) {
    return nth >= 0 && nth < ooo_commit_n ? (int)ooo_commit_trace[nth] : -1;
}
