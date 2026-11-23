/* pillars_check.c - the clock loop, checked as one machine sequence.
 *
 * Three architectural claims are hardwired into every cycle; software
 * cannot configure any of them:
 *
 *   1. broadcast      one shared program issues once on the whole robot
 *                     group in every cycle; there is no broadcast
 *                     instruction;
 *   2. dynamic graph  x1/x2 are read from the same register file; one
 *                     A64 write moves every lane's edge next cycle;
 *   3. Hamming        every commit measures weighted Hamming distance
 *                     from the x3 weights; there is no mode.
 *
 * Out-of-order issue is no longer part of the M cycle: the robot group
 * shares one PC, so there is nothing to reorder inside a vCPU.  The
 * standalone lit_ooo module and its own check remain.
 *
 * This program runs one sequence that exercises the three claims on the
 * same machine.  It is the acceptance check for the "dumb interface":
 * the guest gets none of them as an opcode, MMIO register, or mode bit.
 *
 * Build:
 *   cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude \
 *      tools/pillars_check.c lib/liblit.a -o /tmp/pillars_check
 * Run:
 *   /tmp/pillars_check
 */

#include "lit.h"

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

static uint64_t step_group(void) {
    m_step(&m);
    return m_graph_distance(&m);
}

int main(void) {
    uint32_t prog[] = {
        lit_a64_movz(0, 4, 1, 0),               /* cycle 1: x4 = 1       */
        lit_a64_movz(0, LIT_GRAPH_SRC, 0, 0),   /* cycle 2: x1 = 0       */
        lit_a64_movz(0, LIT_GRAPH_GAIN, 1, 0),  /* cycle 3: x2 = 1       */
        lit_a64_add_imm(0, 4, 4, 1, 0),         /* cycle 4: x4 += 1      */
        lit_a64_hlt(0)                          /* cycle 5: halt         */
    };
    uint32_t ring_prog[] = {
        lit_a64_add_imm(0, LIT_GRAPH_SRC, LIT_GRAPH_SRC, 1, 0),
        lit_a64_hlt(0)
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
     * loses weight 1 and slot 127 gains weight 5.  The shared MOVZ
     * reaches all 128 lanes. */
    d = step_group();
    CHECK_EQ(m.x[127][LIT_GRAPH_V], 1);
    CHECK_EQ(m.x[0][LIT_GRAPH_V], 0);
    CHECK_EQ(d, 6);
    for (int l = 0; l < LIT_N; ++l)
        CHECK(m.x[l][4] == 1);
    printf("pillars: broadcast   128/128 lanes issued the shared MOVZ\n");
    printf("pillars: hamming     weighted distance = 6\n");

    /* Cycle 2: the MOVZ writes x1=0, but this cycle's graph still used
     * the ring snapshot.  The one-hot value moves 127 -> 126. */
    d = step_group();
    CHECK_EQ(m.x[126][LIT_GRAPH_V], 1);
    CHECK_EQ(m.x[127][LIT_GRAPH_V], 0);
    CHECK_EQ(d, 6);

    /* Cycle 3: the x1=0 write is now read by every slot, so
     * V_next[i] = old V[0] = 0.  The reconnection was automatic. */
    d = step_group();
    for (int l = 0; l < LIT_N; ++l)
        CHECK(m.x[l][LIT_GRAPH_V] == 0);
    CHECK_EQ(d, 1);
    printf("pillars: dynamic graph  x1 write applied on the next cycle\n");

    /* Cycle 4: every lane increments x4 again. */
    d = step_group();
    for (int l = 0; l < LIT_N; ++l)
        CHECK(m.x[l][4] == 2);
    CHECK_EQ(d, 0);
    printf("pillars: all lanes     128/128 executed the shared ADD\n");

    /* Cycle 5: halt.  The graph still commits once, then done rises. */
    (void)step_group();
    CHECK(m_done(&m));

    /* A per-lane src increment rewrites all 128 edges at once.  The
     * first commit still uses the old identity map; the second moves
     * the one-hot value into slot 127 with weight 5. */
    m_clear(&m);
    m_graph_init(&m);
    for (int i = 0; i < LIT_N; ++i)
        CHECK(m_graph_set_edge(&m, i, (uint32_t)i, 1));
    m.x[0][LIT_GRAPH_V] = 1;
    m.x[127][LIT_GRAPH_WEIGHT] = 5;
    CHECK_EQ(m_load_program(&m, ring_prog, 2), 2);
    d = step_group();
    CHECK_EQ(d, 0);
    CHECK_EQ(m.x[0][LIT_GRAPH_V], 1);
    for (int l = 0; l < LIT_N; ++l)
        CHECK_EQ(m.x[l][LIT_GRAPH_SRC], (uint64_t)l + 1u);
    d = step_group();
    CHECK(m_done(&m));
    CHECK_EQ(m.x[127][LIT_GRAPH_V], 1);
    CHECK_EQ(d, 6);
    printf("pillars: per-lane src  one ADD reconnected all 128 edges\n");

    /* One-step collapse: every slot reads slot 0 with gain 1.  All 128
     * lanes become old V[0] in one commit; d = 127. */
    m_clear(&m);
    m_graph_init(&m);
    for (int i = 0; i < LIT_N; ++i)
        CHECK(m_graph_set_edge(&m, i, 0, 1));
    m.x[0][LIT_GRAPH_V] = 1;
    CHECK_EQ(m_load_program(&m, (const uint32_t[]){ lit_a64_hlt(0) }, 1), 1);
    d = step_group();
    CHECK(m_done(&m));
    for (int l = 0; l < LIT_N; ++l)
        CHECK_EQ(m.x[l][LIT_GRAPH_V], 1u);
    CHECK_EQ(d, 127);
    printf("pillars: collapse     128 slots in one step, d = 127\n");

    printf("pillars: three claims on one robot group, "
           "%d checks, %d failures\n", checks, failures);
    return failures != 0;
}
