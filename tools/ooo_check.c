/* ooo_check.c - checks for the out-of-order finite-state scheduler.
 *
 * The tests cover the two properties that matter for correctness:
 *
 *   - an op is issued only after every predecessor has committed;
 *   - issue order may differ from program order, while commit order
 *     stays exactly 0..n-1.
 *
 * They also cover external predecessor holds, cycles, input rejection,
 * the 128-op limit, and repeatability.  There is no timing assertion
 * beyond determinism: width and latency are performance choices.
 *
 * Build:  cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude \
 *             tools/ooo_check.c lib/liblit.a -o /tmp/ooo_check
 * Run:    /tmp/ooo_check
 */

#include "lit_ooo.h"

#include <stdio.h>
#include <string.h>

static int failures;

static void check(int ok, const char *what) {
    if (!ok) {
        printf("FAIL: %s\n", what);
        ++failures;
    }
}

static int issue_at(int nth, int op) {
    return lit_ooo_issue_order(nth) == op;
}

static int commit_at(int nth, int op) {
    return lit_ooo_commit_order(nth) == op;
}

/* A -> C -> E, B -> C, D -> F.  All three roots are ready at once;
 * C waits for both A and B; E waits for C; F waits for D. */
static void test_diamond(void) {
    static const int expect_issue[] = { 0, 1, 2, 3, 4, 5 };
    static const int expect_commit[] = { 0, 1, 2, 3, 4, 5 };
    int rc;

    check(lit_ooo_begin(6), "diamond: begin");
    check(lit_ooo_depend(2, 0), "diamond: C <- A");
    check(lit_ooo_depend(2, 1), "diamond: C <- B");
    check(lit_ooo_depend(4, 2), "diamond: E <- C");
    check(lit_ooo_depend(5, 3), "diamond: F <- D");

    check(lit_ooo_ready(0), "diamond: A ready");
    check(lit_ooo_ready(1), "diamond: B ready");
    check(lit_ooo_ready(3), "diamond: D ready");
    check(!lit_ooo_ready(2), "diamond: C waits");
    check(!lit_ooo_ready(4), "diamond: E waits");
    check(!lit_ooo_ready(5), "diamond: F waits");
    check(lit_ooo_pred_count(2) == 2, "diamond: C p_i = 2");
    check(lit_ooo_pred_count(4) == 1, "diamond: E p_i = 1");
    check(lit_ooo_pred_count(5) == 1, "diamond: F p_i = 1");

    rc = lit_ooo_run();
    check(rc > 0, "diamond: run completes");
    check(lit_ooo_committed_count() == 6, "diamond: all committed");
    check(lit_ooo_issued_count() == 6, "diamond: all issued once");
    for (int i = 0; i < 6; ++i) {
        check(lit_ooo_state(i) == LIT_OP_COMMIT, "diamond: state COMMIT");
        check(issue_at(i, expect_issue[i]), "diamond: issue order");
        check(commit_at(i, expect_commit[i]), "diamond: commit order");
    }
}

/* Out-of-order issue with in-order commit.
 *
 * op 0 holds an external predecessor, so op 1 (independent) and then
 * op 3 (independent) issue first.  op 2 depends on op 0.  While op 1
 * is EXEC but its commit is blocked behind op 0, op 2 is still not
 * eligible: a predecessor is spent at COMMIT, not at EXEC.
 *
 * Releasing op 0 lets 0 execute and commit; 1 and then 2 follow in
 * order, and 3 retires last even though it executed early.
 */
static void test_out_of_order(void) {
    int rc;

    check(lit_ooo_begin(4), "ooo: begin");
    check(lit_ooo_depend(2, 0), "ooo: 2 <- 0");
    check(lit_ooo_hold(0), "ooo: 0 has an external pred");
    check(lit_ooo_pred_count(0) == 1, "ooo: hold counts in p_i");
    check(!lit_ooo_ready(0), "ooo: held op is not ready");

    check(lit_ooo_tick() == 1, "ooo: tick 1");
    check(lit_ooo_state(1) == LIT_OP_ISSUE, "ooo: op 1 selected first");
    check(lit_ooo_tick() == 1, "ooo: tick 2");
    check(lit_ooo_state(1) == LIT_OP_EXEC, "ooo: op 1 executed early");
    check(lit_ooo_state(3) == LIT_OP_ISSUE, "ooo: op 3 issues while 0 holds");
    check(!lit_ooo_ready(2), "ooo: exec is not enough for a successor");
    check(lit_ooo_pred_count(2) == 1, "ooo: op 2 still waits");
    check(lit_ooo_tick() == 1, "ooo: tick 3");
    check(lit_ooo_state(3) == LIT_OP_EXEC, "ooo: op 3 executed early");
    check(lit_ooo_committed_count() == 0, "ooo: in-order commit blocks");

    check(lit_ooo_release(0), "ooo: external result arrives");
    check(lit_ooo_ready(0), "ooo: op 0 now ready");
    rc = lit_ooo_run();
    check(rc > 0, "ooo: schedule completes after release");
    check(lit_ooo_committed_count() == 4, "ooo: all committed");
    check(issue_at(0, 1) && issue_at(1, 3) && issue_at(2, 0)
          && issue_at(3, 2), "ooo: issue order is 1, 3, 0, 2");
    for (int i = 0; i < 4; ++i)
        check(commit_at(i, i), "ooo: commit order is 0, 1, 2, 3");
}

/* A cycle cannot make progress, and that is reported rather than
 * silently dropped. */
static void test_cycle(void) {
    check(lit_ooo_begin(2), "cycle: begin");
    check(lit_ooo_depend(0, 1), "cycle: 0 <- 1");
    check(lit_ooo_depend(1, 0), "cycle: 1 <- 0");
    check(lit_ooo_tick() == -1, "cycle: tick stalls");
    check(lit_ooo_committed_count() == 0, "cycle: nothing commits");
    check(lit_ooo_state(0) == LIT_OP_READY, "cycle: state untouched");
}

static void test_reject(void) {
    check(!lit_ooo_begin(0), "reject: count 0");
    check(!lit_ooo_begin(-1), "reject: negative count");
    check(!lit_ooo_begin(LIT_OOO_MAX + 1), "reject: count too large");
    check(lit_ooo_begin(3), "reject: valid begin");
    check(!lit_ooo_depend(0, 0), "reject: self edge");
    check(lit_ooo_depend(1, 0), "reject: first edge");
    check(!lit_ooo_depend(1, 0), "reject: duplicate edge");
    check(!lit_ooo_depend(0, 3), "reject: pred out of range");
    check(!lit_ooo_depend(3, 0), "reject: op out of range");
    check(!lit_ooo_hold(3), "reject: hold out of range");
    check(!lit_ooo_release(0), "reject: release without a hold");
    check(lit_ooo_state(-1) == -1, "reject: state sentinel");
    check(lit_ooo_state(3) == -1, "reject: state op sentinel");
    check(lit_ooo_pred_count(-1) == -1, "reject: pred sentinel");
    check(lit_ooo_issue_order(-1) == -1, "reject: trace sentinel");
    check(lit_ooo_commit_order(0) == -1, "reject: empty trace sentinel");
    check(lit_ooo_tick() == 1, "reject: schedule opens");
    check(!lit_ooo_depend(2, 0), "reject: depend after issue");
    check(!lit_ooo_hold(2), "reject: hold after issue");
}

/* Long chains and 128 independent ops both fit the static limit. */
static void test_full_width(void) {
    int sum;

    check(lit_ooo_begin(LIT_OOO_MAX), "chain: begin 128");
    for (int i = 1; i < LIT_OOO_MAX; ++i)
        check(lit_ooo_depend(i, i - 1), "chain: edge");
    check(lit_ooo_pred_count(0) == 0, "chain: head ready");
    check(lit_ooo_pred_count(127) == 1, "chain: tail waits");
    check(lit_ooo_run() > 0, "chain: completes");
    sum = 0;
    for (int i = 0; i < LIT_OOO_MAX; ++i) {
        sum += issue_at(i, i) && commit_at(i, i);
        check(lit_ooo_state(i) == LIT_OP_COMMIT, "chain: committed");
    }
    check(sum == LIT_OOO_MAX, "chain: identity order");

    check(lit_ooo_begin(LIT_OOO_MAX), "wide: begin 128");
    check(lit_ooo_run() > 0, "wide: completes");
    sum = 0;
    for (int i = 0; i < LIT_OOO_MAX; ++i)
        sum += issue_at(i, i) && commit_at(i, i);
    check(sum == LIT_OOO_MAX, "wide: identity order");
}

/* Same graph, same traces.  No hashing, no randomness, no ties left
 * to the host scheduler. */
static void test_repeat(void) {
    uint8_t i1[6], c1[6];
    int t1;
    int t2;

    (void)lit_ooo_begin(6);
    (void)lit_ooo_depend(2, 0);
    (void)lit_ooo_depend(2, 1);
    (void)lit_ooo_depend(4, 2);
    (void)lit_ooo_depend(5, 3);
    t1 = lit_ooo_run();
    for (int i = 0; i < 6; ++i) {
        i1[i] = (uint8_t)lit_ooo_issue_order(i);
        c1[i] = (uint8_t)lit_ooo_commit_order(i);
    }

    (void)lit_ooo_begin(6);
    (void)lit_ooo_depend(2, 0);
    (void)lit_ooo_depend(2, 1);
    (void)lit_ooo_depend(4, 2);
    (void)lit_ooo_depend(5, 3);
    t2 = lit_ooo_run();
    check(t1 == t2, "repeat: same tick count");
    for (int i = 0; i < 6; ++i) {
        check((uint8_t)lit_ooo_issue_order(i) == i1[i],
              "repeat: same issue order");
        check((uint8_t)lit_ooo_commit_order(i) == c1[i],
              "repeat: same commit order");
    }
}

/* The per-cycle form used by the CPU: execute ops in arbitrary order,
 * then retire the whole window in program order. */
static void test_execute_order(void) {
    check(lit_ooo_begin(4), "execute: begin");
    check(lit_ooo_execute(3), "execute: op 3");
    check(lit_ooo_execute(2), "execute: op 2");
    check(lit_ooo_execute(1), "execute: op 1");
    check(lit_ooo_execute(0), "execute: op 0");
    check(lit_ooo_state(3) == LIT_OP_EXEC, "execute: 3 is EXEC");
    check(!lit_ooo_execute(0), "execute: repeat rejected");
    check(lit_ooo_tick() == 0, "execute: tick retires all");
    check(lit_ooo_committed_count() == 4, "execute: four committed");
    check(issue_at(0, 3) && issue_at(1, 2)
          && issue_at(2, 1) && issue_at(3, 0),
          "execute: issue order 3,2,1,0");
    for (int i = 0; i < 4; ++i)
        check(commit_at(i, i), "execute: commit order 0..3");
}

int main(void) {
    test_diamond();
    test_execute_order();
    test_out_of_order();
    test_cycle();
    test_reject();
    test_full_width();
    test_repeat();

    printf("ooo: 4 states, deterministic issue, in-order commit, "
           "%s\n", failures == 0 ? "ok" : "FAILED");
    printf("ooo: %d failures\n", failures);
    return failures == 0 ? 0 : 1;
}
