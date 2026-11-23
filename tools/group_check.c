/* group_check.c - M0a acceptance: one M is one vCPU robot group.
 *
 * The check pins the robot-group contract: 128 compute clusters share
 * one PC and one instruction stream, a group halt stops them together,
 * branches are group-uniform (a mixed predicate or indirect target is a
 * control-divergence fault), lanes keep independent registers/flags/
 * SPSR, memory effects apply in lane order, the graph commit is global
 * over all 128 slots, and split-cycle state lives inside one M so two
 * machines may have cycles open at once.
 *
 * Build:
 *   ./sw/build.sh
 *   cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude \
 *      tools/group_check.c lib/liblit.a -o /tmp/group_check
 * Run:
 *   /tmp/group_check
 */

#include "lit.h"

#include <stdio.h>
#include <string.h>

static int checks;
static int failures;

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

#define ESR(ec, il, iss) ((((uint64_t)(ec)) << 26) \
                        | ((uint64_t)(il) << 25) | (uint64_t)(iss))

static M m;
static M m2;
static uint8_t ram[1u << 20];

static void put32(uint32_t addr, uint32_t v) {
    ram[addr + 0] = (uint8_t)v;
    ram[addr + 1] = (uint8_t)(v >> 8);
    ram[addr + 2] = (uint8_t)(v >> 16);
    ram[addr + 3] = (uint8_t)(v >> 24);
}

static uint32_t get32(uint32_t addr) {
    return (uint32_t)ram[addr]
         | ((uint32_t)ram[addr + 1] << 8)
         | ((uint32_t)ram[addr + 2] << 16)
         | ((uint32_t)ram[addr + 3] << 24);
}

static uint64_t get64(uint32_t addr) {
    return (uint64_t)get32(addr) | ((uint64_t)get32(addr + 4) << 32);
}

static void cold(uint32_t entry) {
    m_clear(&m);
    memset(ram, 0, sizeof ram);
    CHECK(m_attach_memory(&m, ram, sizeof ram, 0, 0, 0));
    m_set_pc(&m, entry);
}

static uint64_t lane_reg(int lane, int r) {
    return m_get_reg(&m, lane, r);
}

/* ------------------------------------------------------------------ */
/* 1. shared PC, all-lane issue, group halt                           */
/* ------------------------------------------------------------------ */

static void test_group_issue(void) {
    CHECK_EQ(sizeof(M), 127800u);

    cold(0);
    put32(0, lit_a64_movz(1, 4, 0x11, 0));
    put32(4, lit_a64_add_imm(1, 4, 4, 1, 0));
    put32(8, lit_a64_hlt(0));
    m_run(&m, 8);

    CHECK(m_done(&m));
    CHECK(!m_vcpu_running(&m));
    CHECK_EQ(m_get_pc(&m), 8u);         /* PC stays at the HLT word */
    for (int l = 0; l < LIT_N; ++l)
        CHECK_EQ(lane_reg(l, 4), 0x12u);

    /* Per-lane register banks: one shared ADD updates 128 lanes. */
    cold(0);
    for (int l = 0; l < LIT_N; ++l)
        m_set_reg(&m, l, 5, (uint64_t)l * 3u);
    put32(0, lit_a64_add_imm(1, 5, 5, 7, 0));
    put32(4, lit_a64_hlt(0));
    m_run(&m, 8);
    CHECK(m_done(&m));
    for (int l = 0; l < LIT_N; ++l)
        CHECK_EQ(lane_reg(l, 5), (uint64_t)l * 3u + 7u);
}

/* ------------------------------------------------------------------ */
/* 2. per-lane flags and CSEL                                         */
/* ------------------------------------------------------------------ */

static void test_per_lane_csel(void) {
    cold(0);
    for (int l = 0; l < LIT_N; ++l) {
        m_set_reg(&m, l, 4, (uint64_t)l);
        m_set_reg(&m, l, 5, 0x100u + (uint64_t)l);
        m.nzcv[l] = (l & 1) ? 0u : 4u;     /* even lanes: Z = 1 */
    }
    put32(0, lit_a64_csel(1, 6, 4, 5, LIT_COND_EQ));
    put32(4, lit_a64_hlt(0));
    m_run(&m, 8);
    CHECK(m_done(&m));
    for (int l = 0; l < LIT_N; ++l)
        CHECK_EQ(lane_reg(l, 6),
                 (l & 1) ? 0x100u + (uint64_t)l : (uint64_t)l);
}

/* ------------------------------------------------------------------ */
/* 3. group-uniform branches and divergence                           */
/* ------------------------------------------------------------------ */

static void test_uniform_branch(void) {
    /* B.EQ +8; MOVZ x4,#0x0BAD; MOVZ x5,#0x5A5A; HLT. */
    cold(0);
    put32(0, lit_a64_bcond(LIT_COND_EQ, 8));
    put32(4, lit_a64_movz(1, 4, 0x0BAD, 0));
    put32(8, lit_a64_movz(1, 5, 0x5A5A, 0));
    put32(12, lit_a64_hlt(0));

    for (int l = 0; l < LIT_N; ++l)
        m.nzcv[l] = 0;                      /* every predicate false */
    m_run(&m, 8);
    CHECK(m_done(&m));
    for (int l = 0; l < LIT_N; ++l)
        CHECK_EQ(lane_reg(l, 4), 0x0BADu);   /* not taken */

    cold(0);
    put32(0, lit_a64_bcond(LIT_COND_EQ, 8));
    put32(4, lit_a64_movz(1, 4, 0x0BAD, 0));
    put32(8, lit_a64_movz(1, 5, 0x5A5A, 0));
    put32(12, lit_a64_hlt(0));
    for (int l = 0; l < LIT_N; ++l)
        m.nzcv[l] = 4;                      /* every predicate true */
    m_run(&m, 8);
    CHECK(m_done(&m));
    for (int l = 0; l < LIT_N; ++l) {
        CHECK_EQ(lane_reg(l, 4), 0u);        /* taken: skipped 0x0BAD */
        CHECK_EQ(lane_reg(l, 5), 0x5A5Au);
    }
}

static void put_handler(void) {
    put32(0xA00, lit_a64_mrs(20, LIT_SR_ESR_EL1));
    put32(0xA04, lit_a64_mrs(21, LIT_SR_ELR_EL1));
    put32(0xA08, lit_a64_mrs(22, LIT_SR_FAR_EL1));
    put32(0xA0C, lit_a64_hlt(0));
}

static void test_divergence(void) {
    /* Mixed Z across lanes with B.EQ: control divergence, EC 0x00,
     * ISS 0, ELR = the branch word. */
    cold(0);
    m_set_vbar(&m, 0x800);
    put_handler();
    put32(0, lit_a64_bcond(LIT_COND_EQ, 8));
    put32(4, lit_a64_movz(1, 4, 1, 0));
    put32(8, lit_a64_hlt(0));
    for (int l = 0; l < LIT_N; ++l)
        m.nzcv[l] = (l & 1) ? 4u : 0u;
    m_run(&m, 16);
    CHECK(m_done(&m));
    CHECK_EQ(m_get_esr(&m), ESR(0x00, 0, 0));
    CHECK_EQ(m_get_elr(&m), 0u);
    CHECK_EQ(m_get_far(&m), 0u);
    for (int l = 0; l < LIT_N; ++l) {
        CHECK_EQ(lane_reg(l, 4), 0u);        /* no arm ran */
        CHECK_EQ(lane_reg(l, 20), ESR(0x00, 0, 0));
        CHECK_EQ(lane_reg(l, 21), 0u);
    }

    /* Without VBAR the legacy contract holds: the group halts and no
     * ESR/ELR/FAR is recorded. */
    cold(0);
    put32(0, lit_a64_bcond(LIT_COND_EQ, 8));
    put32(4, lit_a64_movz(1, 4, 1, 0));
    put32(8, lit_a64_hlt(0));
    for (int l = 0; l < LIT_N; ++l)
        m.nzcv[l] = (l & 1) ? 4u : 0u;
    m_run(&m, 8);
    CHECK(m_done(&m));
    CHECK_EQ(m_get_esr(&m), 0u);
    CHECK_EQ(m_get_elr(&m), 0u);
    CHECK_EQ(m_get_far(&m), 0u);
    CHECK_EQ(m_get_pc(&m), 0u);
}

static void test_indirect(void) {
    /* One target from all lanes: BR x5 reaches 0x100. */
    cold(0);
    for (int l = 0; l < LIT_N; ++l)
        m_set_reg(&m, l, 5, 0x100);
    put32(0, lit_a64_br(5));
    put32(4, lit_a64_hlt(0));
    put32(0x100, lit_a64_movz(1, 6, 0x77, 0));
    put32(0x104, lit_a64_hlt(0));
    m_run(&m, 8);
    CHECK(m_done(&m));
    CHECK_EQ(m_get_pc(&m), 0x104u);
    for (int l = 0; l < LIT_N; ++l)
        CHECK_EQ(lane_reg(l, 6), 0x77u);

    /* Mixed targets: divergence fault, neither arm executes. */
    cold(0);
    m_set_vbar(&m, 0x800);
    put_handler();
    for (int l = 0; l < LIT_N; ++l)
        m_set_reg(&m, l, 5, (l & 1) ? 0x104u : 0x100u);
    put32(0, lit_a64_br(5));
    put32(4, lit_a64_hlt(0));
    put32(0x100, lit_a64_movz(1, 6, 1, 0));
    put32(0x104, lit_a64_movz(1, 6, 2, 0));
    put32(0x108, lit_a64_hlt(0));
    m_run(&m, 16);
    CHECK(m_done(&m));
    CHECK_EQ(m_get_esr(&m), ESR(0x00, 0, 0));
    CHECK_EQ(m_get_elr(&m), 0u);
    CHECK_EQ(m_get_pc(&m), 0xA0Cu);
    for (int l = 0; l < LIT_N; ++l)
        CHECK_EQ(lane_reg(l, 6), 0u);
}

/* ------------------------------------------------------------------ */
/* 4. memory: per-lane scatter, last lane wins, first lane aborts     */
/* ------------------------------------------------------------------ */

static void test_lane_memory(void) {
    /* Every lane stores to its own address. */
    cold(0);
    for (int l = 0; l < LIT_N; ++l) {
        m_set_reg(&m, l, 4, 0x2000u + (uint64_t)l * 8u);
        m_set_reg(&m, l, 5, 0x1000u + (uint64_t)l);
    }
    put32(0, lit_a64_str_imm(3, 5, 4, 0));
    put32(4, lit_a64_hlt(0));
    m_run(&m, 8);
    CHECK(m_done(&m));
    for (int l = 0; l < LIT_N; ++l)
        CHECK_EQ(get64(0x2000u + (uint32_t)l * 8u), 0x1000u + (uint64_t)l);

    /* Every lane stores to the same address: lane 127's value wins. */
    cold(0);
    for (int l = 0; l < LIT_N; ++l) {
        m_set_reg(&m, l, 4, 0x4000);
        m_set_reg(&m, l, 5, 0xA000u + (uint64_t)l);
    }
    put32(0, lit_a64_str_imm(3, 5, 4, 0));
    put32(4, lit_a64_hlt(0));
    m_run(&m, 8);
    CHECK(m_done(&m));
    CHECK_EQ(get64(0x4000), 0xA000u + 127u);

    /* Lane 10 takes a data abort: lanes 0..9 already stored, lanes
     * 11..127 must not run, and the handler sees lane 10's FAR/ESR. */
    cold(0);
    m_set_vbar(&m, 0x800);
    put_handler();
    for (int l = 0; l < LIT_N; ++l) {
        m_set_reg(&m, l, 4,
                  (l == 10) ? 0x200000u : 0x3000u + (uint64_t)l * 8u);
        m_set_reg(&m, l, 5, 0xC00Du + (uint64_t)l);
    }
    put32(0, lit_a64_str_imm(3, 5, 4, 0));
    put32(4, lit_a64_hlt(0));
    m_run(&m, 16);
    CHECK(m_done(&m));
    CHECK_EQ(m_get_esr(&m), ESR(0x25, 1, 0x45));
    CHECK_EQ(m_get_far(&m), 0x200000u);
    CHECK_EQ(lane_reg(5, 20), ESR(0x25, 1, 0x45));
    CHECK_EQ(lane_reg(5, 22), 0x200000u);
    for (int l = 0; l < 10; ++l)
        CHECK_EQ(get64(0x3000u + (uint32_t)l * 8u), 0xC00Du + (uint64_t)l);
    for (int l = 11; l < LIT_N; ++l)
        CHECK_EQ(get64(0x3000u + (uint32_t)l * 8u), 0u);
}

/* ------------------------------------------------------------------ */
/* 5. per-lane SPSR and ERET                                          */
/* ------------------------------------------------------------------ */

static void test_spsr_eret(void) {
    cold(0);
    m_set_vbar(&m, 0x800);
    put32(0, lit_a64_svc(0));
    put32(4, lit_a64_movz(1, 6, 0x55, 0));
    put32(8, lit_a64_hlt(0));

    put32(0xA00, lit_a64_mrs(20, LIT_SR_SPSR_EL1));
    put32(0xA04, lit_a64_eret());

    for (int l = 0; l < LIT_N; ++l)
        m.nzcv[l] = (uint8_t)((l % 3 == 0) ? 8u
                            : (l % 3 == 1) ? 4u : 0u);
    m_run(&m, 16);
    CHECK(m_done(&m));
    CHECK_EQ(m_get_pc(&m), 8u);
    for (int l = 0; l < LIT_N; ++l) {
        uint64_t expect = (l % 3 == 0) ? (1ull << 31)
                        : (l % 3 == 1) ? (1ull << 30) : 0ull;
        CHECK_EQ(lane_reg(l, 20) & 0xF0000000ull, expect);
        CHECK_EQ(lane_reg(l, 6), 0x55u);
        CHECK_EQ(m_get_spsr(&m, l) & 0xF0000000u, (uint32_t)expect);
        CHECK_EQ(m.nzcv[l], (l % 3 == 0) ? 8u
                          : (l % 3 == 1) ? 4u : 0u);
    }
}

/* ------------------------------------------------------------------ */
/* 6. graph: one-step collapse, global commit, per-lane reconnect      */
/* ------------------------------------------------------------------ */

static void test_graph_collapse(void) {
    cold(0);
    m_graph_init(&m);
    for (int i = 0; i < LIT_N; ++i)
        CHECK(m_graph_set_edge(&m, i, 0, 1));
    m.x[0][LIT_GRAPH_V] = 1;
    put32(0, lit_a64_hlt(0));
    m_step(&m);
    CHECK(m_done(&m));
    for (int l = 0; l < LIT_N; ++l)
        CHECK_EQ(m.x[l][LIT_GRAPH_V], 1u);
    CHECK_EQ(m_graph_distance(&m), 127u);

    /* A per-lane src increment rewrites all 128 edges; the ring moves
     * the one-hot value in one commit. */
    cold(0);
    m_graph_init(&m);
    for (int i = 0; i < LIT_N; ++i)
        CHECK(m_graph_set_edge(&m, i, (uint32_t)i, 1));
    m.x[0][LIT_GRAPH_V] = 1;
    m.x[127][LIT_GRAPH_WEIGHT] = 5;
    put32(0, lit_a64_add_imm(1, LIT_GRAPH_SRC, LIT_GRAPH_SRC, 1, 0));
    put32(4, lit_a64_hlt(0));
    m_step(&m);                          /* F snapshot: old identity map */
    CHECK_EQ(m_graph_distance(&m), 0u);
    CHECK_EQ(m.x[0][LIT_GRAPH_V], 1u);
    for (int l = 0; l < LIT_N; ++l)
        CHECK_EQ(m.x[l][LIT_GRAPH_SRC], (uint64_t)l + 1u);
    m_step(&m);                          /* x1 now reads the successor */
    CHECK(m_done(&m));
    CHECK_EQ(m.x[127][LIT_GRAPH_V], 1u);
    CHECK_EQ(m.x[0][LIT_GRAPH_V], 0u);
    CHECK_EQ(m_graph_distance(&m), 6u);  /* weight 5 at slot 127 */
}

/* ------------------------------------------------------------------ */
/* 7. two machines, two open cycles, and vCPU identity                */
/* ------------------------------------------------------------------ */

static void setup_ring(M *machine) {
    m_clear(machine);
    m_graph_init(machine);
    for (int i = 0; i < LIT_N; ++i)
        CHECK(m_graph_set_edge(machine, i, (uint32_t)((i + 1) % LIT_N), 1));
    machine->x[0][LIT_GRAPH_V] = 1;
    m_broadcast(machine, lit_a64_hlt(0));
}

static void test_two_machines(void) {
    setup_ring(&m);
    setup_ring(&m2);

    CHECK(m_cycle_begin(&m));
    CHECK(m_cycle_begin(&m2));           /* per-M cycle state */
    m_cycle_step(&m);
    m_cycle_step(&m2);
    CHECK_EQ(m_cycle_commit(&m), 2u);
    CHECK_EQ(m_cycle_commit(&m2), 2u);
    CHECK_EQ(m.x[127][LIT_GRAPH_V], 1u);
    CHECK_EQ(m2.x[127][LIT_GRAPH_V], 1u);
    CHECK(m_done(&m));
    CHECK(m_done(&m2));

    /* A repeated begin on one M is refused without disturbing another. */
    setup_ring(&m);
    setup_ring(&m2);
    CHECK(m_cycle_begin(&m));
    CHECK(!m_cycle_begin(&m));
    CHECK(m_cycle_begin(&m2));
    m_cycle_step(&m);
    m_cycle_step(&m);
    m_cycle_step(&m2);
    CHECK_EQ(m_cycle_commit(&m), 2u);
    CHECK_EQ(m_cycle_commit(&m2), 2u);

    /* Commit with no step still issues the group instruction. */
    setup_ring(&m);
    CHECK(m_cycle_begin(&m));
    CHECK_EQ(m_cycle_commit(&m), 2u);
    CHECK(m_done(&m));

    /* MPIDR is the vCPU id in every lane. */
    cold(0);
    m_set_vcpu_id(&m, 7);
    CHECK_EQ(m_get_vcpu_id(&m), 7u);
    put32(0, lit_a64_mrs_coreid(4));
    put32(4, lit_a64_hlt(0));
    m_run(&m, 8);
    CHECK(m_done(&m));
    for (int l = 0; l < LIT_N; ++l)
        CHECK_EQ(lane_reg(l, 4), 0x40000007u);
}

int main(void) {
    printf("group_check: M0a one-vCPU robot-group acceptance\n");
    printf("sizeof(M) = %zu bytes\n", sizeof(M));

    test_group_issue();
    test_per_lane_csel();
    test_uniform_branch();
    test_divergence();
    test_indirect();
    test_lane_memory();
    test_spsr_eret();
    test_graph_collapse();
    test_two_machines();

    printf("%d checks, %d failures\n", checks, failures);
    if (failures != 0) {
        printf("M0a status: NOT MET\n");
        return 1;
    }
    printf("M0a status: MET\n");
    return 0;
}
