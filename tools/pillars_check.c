/* pillars_check.c - the clock loop, checked as one machine sequence.
 *
 * Three architectural claims are hardwired into every cycle; software
 * cannot configure any of them:
 *
 *   1. broadcast      one shared program issues once on every live hart
 *                     in every cycle; there is no broadcast instruction;
 *   2. dynamic graph  x1/x2 are read from the same register file and an
 *                     A64 write moves data along the new edge next cycle;
 *   3. Hamming        every commit measures weighted Hamming distance
 *                     from the x3 weights; there is no mode.
 *
 * Out-of-order issue is the secondary adaptation to modern parallel CPUs,
 * not a fourth architectural claim: every cycle opens a slot-op window
 * with p_i = 0, executes harts in arrival order, and retires in slot order
 * 0..LIT_N-1 without changing V or d.
 *
 * This program runs one sequence that exercises the three claims and the
 * secondary control path on the same machine.  It is the acceptance check
 * for the "dumb interface": the guest gets none of them as an opcode, MMIO
 * register, or mode bit.
 *
 * Build:
 *   cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude \
 *      tools/pillars_check.c lib/liblit.a -o /tmp/pillars_check
 * Run:
 *   /tmp/pillars_check
 */

#include "lit.h"
#include "lit_ooo.h"

#include <stdio.h>

static M m;
static int failures;
static int checks;

#define CHECK(cond) do {                                              \
    ++checks;                                                         \
    if (!(cond)) {                                                    \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);        \
        ++failures;                                                   \
    }                                                                 \
} while (0)

#define CHECK_EQ(a, b) do {                                           \
    unsigned long long va_ = (unsigned long long)(a);                 \
    unsigned long long vb_ = (unsigned long long)(b);                 \
    ++checks;                                                         \
    if (va_ != vb_) {                                                 \
        printf("FAIL %s:%d: %s = 0x%llx, expected 0x%llx\n",          \
               __FILE__, __LINE__, #a, va_, vb_);                     \
        ++failures;                                                   \
    }                                                                 \
} while (0)

/* Step one cycle with harts arriving in reverse order.  The result must
 * be the same as m_step(), and the issue order must be the arrival
 * order while the commit order stays ascending. */
static uint64_t step_reverse(void) {
    uint64_t d;

    CHECK(m_cycle_begin(&m));
    for (int c = LIT_N - 1; c >= 0; --c)
        m_cycle_step(&m, c);
    d = m_cycle_commit(&m);

    CHECK(lit_ooo_issued_count() == LIT_N);
    CHECK(lit_ooo_committed_count() == LIT_N);
    CHECK(lit_ooo_issue_order(0) == LIT_N - 1);
    CHECK(lit_ooo_issue_order(LIT_N - 1) == 0);
    CHECK(lit_ooo_commit_order(0) == 0);
    CHECK(lit_ooo_commit_order(LIT_N - 1) == LIT_N - 1);
    return d;
}

int main(void) {
    uint32_t prog[] = {
        lit_a64_movz(0, 4, 1, 0),        /* cycle 1: x4 = 1           */
        lit_a64_movz(0, LIT_GRAPH_SRC, 0, 0),   /* cycle 2: x1 = 0   */
        lit_a64_movz(0, LIT_GRAPH_GAIN, 1, 0),  /* cycle 3: x2 = 1   */
        lit_a64_add_imm(0, 4, 4, 1, 0),  /* cycle 4: x4 += 1          */
        lit_a64_hlt(0)                   /* cycle 5: halt             */
    };
    uint64_t d;

    printf("sizeof(M) = %zu bytes\n", sizeof(M));

    m_clear(&m);
    m_graph_init(&m);

    /* A one-hot ring: slot i reads slot i+1.  Slot 127 carries weight
     * 5 so the Hamming result distinguishes weighted from unweighted. */
    for (int i = 0; i < LIT_N; ++i)
        CHECK(m_graph_set_edge(&m, i, (uint32_t)((i + 1) % LIT_N), 1));
    m.x[0][LIT_GRAPH_V] = 1;
    m.x[127][LIT_GRAPH_WEIGHT] = 5;

    CHECK_EQ(m_load_program(&m, prog, 5), 5);

    /* Cycle 1: ring transition V[0] -> V[127], distance 6: slot 0
     * loses weight 1 and slot 127 gains weight 5.  Every hart executes
     * the same MOVZ, so broadcast is automatic. */
    d = step_reverse();
    CHECK_EQ(m.x[127][LIT_GRAPH_V], 1);
    CHECK_EQ(m.x[0][LIT_GRAPH_V], 0);
    CHECK_EQ(d, 6);
    for (int c = 0; c < LIT_N; ++c)
        CHECK(m.x[c][4] == 1);
    printf("pillars: broadcast   128/128 harts issued the shared MOVZ\n");
    printf("pillars: hamming     weighted distance = 6\n");

    /* Cycle 2: the MOVZ writes x1=0, but this cycle's graph still used
     * the ring snapshot.  The one-hot value moves 127 -> 126. */
    d = step_reverse();
    CHECK_EQ(m.x[126][LIT_GRAPH_V], 1);
    CHECK_EQ(m.x[127][LIT_GRAPH_V], 0);
    CHECK_EQ(d, 6);

    /* Cycle 3: the x1=0 write is now read by every slot, so
     * V_next[i] = old V[0] = 0.  The reconnection was automatic. */
    d = step_reverse();
    for (int c = 0; c < LIT_N; ++c)
        CHECK(m.x[c][LIT_GRAPH_V] == 0);
    CHECK_EQ(d, 1);
    printf("pillars: dynamic graph  x1 write applied on the next cycle\n");

    /* Cycle 4: every hart increments x4 again. */
    d = step_reverse();
    for (int c = 0; c < LIT_N; ++c)
        CHECK(m.x[c][4] == 2);
    CHECK_EQ(d, 0);
    printf("pillars: out-of-order  127..0 issued, 0..127 committed (secondary)\n");

    /* Cycle 5: halt.  The graph still commits once, then done rises. */
    (void)step_reverse();
    CHECK(m_done(&m));

    printf("pillars: three claims + secondary control on one machine, "
           "%d checks, %d failures\n", checks, failures);
    return failures != 0;
}
