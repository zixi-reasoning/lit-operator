/* vm_check.c - bare-metal verification for the LIT vCPU.
 *
 * This is not a unit-test framework.  It is one program that boots the
 * one-vCPU robot group (128 lanes sharing one PC) in both memory modes,
 * runs real A64 words out of attached RAM, and checks the architectural
 * results: the legacy graph ring, the 16 KiB fetch window, unaligned
 * loads and stores, SP writeback, all-lane MMIO, self-modifying code,
 * and EL1 synchronous exceptions with scalar ELR/ESR/FAR and per-lane
 * SPSR.
 *
 * Build and run:
 *   ./sw/build.sh
 *   cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude \
 *      tools/vm_check.c lib/liblit.a -o /tmp/vm_check
 *   /tmp/vm_check
 */

#include "lit.h"
#include "lit_soc.h"

#include <stdio.h>
#include <string.h>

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

static M m;
static uint8_t ram[1u << 20];

/* Program builder: emit words, then place the buffer at a RAM address. */
static uint32_t code[1024];
static int nwords;

static void emit(uint32_t w) {
    if (nwords < (int)(sizeof code / sizeof code[0]))
        code[nwords++] = w;
}

static void begin(void) {
    nwords = 0;
}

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

static void put_code(uint32_t addr) {
    for (int i = 0; i < nwords; ++i)
        put32(addr + (uint32_t)i * 4u, code[i]);
}

/* A cold machine with RAM attached.  One shared PC starts the whole
 * group at `entry`; every lane is live. */
static void vm_cold(uint32_t entry) {
    m_clear(&m);
    memset(ram, 0, sizeof ram);
    CHECK(m_attach_memory(&m, ram, sizeof ram, 0, 0, 0));
    m_set_pc(&m, entry);
}

static uint64_t reg(int core, int r) {
    return m_get_reg(&m, core, r);
}

/* ------------------------------------------------------------------ */
/* 1. legacy mode: the graph ring and the old program contract        */
/* ------------------------------------------------------------------ */

static void test_legacy_ring(void) {
    uint32_t hlt = lit_a64_hlt(0);

    m_clear(&m);
    m_graph_init(&m);
    for (int i = 0; i < LIT_N; ++i)
        CHECK(m_graph_set_edge(&m, i, (uint32_t)((i + 1) % LIT_N), 1));
    m.x[0][LIT_GRAPH_V] = 1;

    CHECK_EQ(m_load_program(&m, &hlt, 1), 1);
    m_step(&m);

    CHECK_EQ(m.x[127][LIT_GRAPH_V], 1);
    CHECK_EQ(m.x[0][LIT_GRAPH_V], 0);
    CHECK_EQ(m_graph_distance(&m), 2);
    CHECK_EQ(m_done(&m), 1);

    /* The graph still owns x0 on the halting cycle. */
    CHECK_EQ(m.x[0][LIT_GRAPH_WEIGHT], 1);
}

static void test_legacy_program(void) {
    uint32_t prog[4];

    m_clear(&m);
    m_graph_init(&m);
    prog[0] = lit_a64_mrs_coreid(4);
    prog[1] = lit_a64_add_imm(1, 5, 4, 3, 0);
    prog[2] = lit_a64_hlt(0);
    CHECK_EQ(m_load_program(&m, prog, 3), 3);
    m_run(&m, 8);
    CHECK_EQ(m_done(&m), 1);
    /* MPIDR_EL1 is the vCPU id, and every lane of one M reads it. */
    for (int l = 0; l < LIT_N; ++l) {
        CHECK_EQ(reg(l, 4), 0x40000000u);
        CHECK_EQ(reg(l, 5), 0x40000003u);
    }

    /* A bad branch target still freezes the group, as before. */
    m_clear(&m);
    prog[0] = lit_a64_b(0x1000);
    prog[1] = lit_a64_hlt(0);
    CHECK_EQ(m_load_program(&m, prog, 2), 2);
    m_run(&m, 4);
    CHECK_EQ(m_done(&m), 1);
    CHECK_EQ(m_get_pc(&m), 0u);
}

/* ------------------------------------------------------------------ */
/* 2. von Neumann fetch: window refill at 16 KiB boundaries           */
/* ------------------------------------------------------------------ */

static void test_fetch_window(void) {
    uint32_t tmp[4];
    uint32_t k;

    /* Far from zero: the first fetch fills a window at 0x10000. */
    vm_cold(0x10000);
    begin();
    emit(lit_a64_movz(1, 4, 0x1234, 0));
    emit(lit_a64_movk(1, 4, 0x5678, 1));
    emit(lit_a64_hlt(0));
    put_code(0x10000);
    m_run(&m, 8);
    CHECK_EQ(m_done(&m), 1);
    CHECK_EQ(reg(0, 4), 0x56781234u);

    /* Forward and backward across 0x4000. */
    vm_cold(0x3FFC);
    put32(0x3FFC, lit_a64_b(4));          /* -> 0x4000 */
    begin();
    emit(lit_a64_movz(1, 5, 7, 0));
    emit(lit_a64_hlt(0));
    put_code(0x4000);
    m_run(&m, 8);
    CHECK_EQ(m_done(&m), 1);
    CHECK_EQ(reg(0, 5), 7u);

    vm_cold(0x4000);
    put32(0x400C, lit_a64_hlt(0));        /* 0x400C: halt, if reached */
    begin();
    emit(lit_a64_movz(1, 5, 0x55, 0));    /* 0x3FF8 */
    emit(lit_a64_b(0x104));               /* 0x3FFC -> 0x4100 */
    put_code(0x3FF8);
    put32(0x4000, lit_a64_b(-8));         /* 0x4000 -> 0x3FF8 */
    put32(0x4100, lit_a64_hlt(0));
    m_run(&m, 8);
    CHECK_EQ(m_done(&m), 1);
    CHECK_EQ(reg(0, 5), 0x55u);

    /* Self-modifying code: a store into the current window invalidates
     * it, and the next fetch sees the new instruction. */
    vm_cold(0);
    begin();
    emit(lit_a64_movz(1, 4, 16, 0));      /* x4 = 16 */
    k = lit_a64_mov_imm(1, 5, lit_a64_movz(1, 7, 0x99, 0), tmp, 4);
    CHECK(k > 0);
    for (uint32_t i = 0; i < k; ++i)
        emit(tmp[i]);
    emit(lit_a64_str_imm(2, 5, 4, 0));    /* store W5 at address 16 */
    emit(lit_a64_nop());                  /* 16: placeholder */
    emit(lit_a64_hlt(0));                 /* 20 */
    put_code(0);
    m_run(&m, 12);
    CHECK_EQ(m_done(&m), 1);
    CHECK_EQ(reg(0, 7), 0x99u);
    CHECK_EQ(get32(16), lit_a64_movz(1, 7, 0x99, 0));
}

/* ------------------------------------------------------------------ */
/* 3. load/store matrix, ADR/ADRP, logical immediate, CSEL            */
/* ------------------------------------------------------------------ */

static void test_load_store(void) {
    uint32_t tmp[4];
    uint32_t k;
    uint64_t v;

    vm_cold(0);
    put32(0x100, 0x55667788u);           /* 64-bit literal at 0x100 */
    put32(0x104, 0x11223344u);

    begin();
    emit(lit_a64_movz(1, 4, 0x2000, 0));   /* x4 = data base */
    k = lit_a64_mov_imm(1, 5, 0x1122334455667788ull, tmp, 4);
    for (uint32_t i = 0; i < k; ++i)
        emit(tmp[i]);

    /* Unsigned-immediate addressing scales imm12 by the access size,
     * so the immediates below are element indices. */
    emit(lit_a64_str_imm(3, 5, 4, 0));    /* [x4+0] = x5 */
    emit(lit_a64_ldr_imm(3, 6, 4, 0));    /* x6 = X */
    emit(lit_a64_str_imm(0, 5, 4, 8));    /* byte at +8 */
    emit(lit_a64_ldr_imm(0, 7, 4, 8));    /* x7 = 0x88 */
    emit(lit_a64_str_imm(1, 5, 4, 5));    /* half at +10 */
    emit(lit_a64_ldr_imm(1, 8, 4, 5));    /* x8 = 0x7788 */
    emit(lit_a64_str_imm(2, 5, 4, 3));    /* word at +12 */
    emit(lit_a64_ldr_imm(2, 9, 4, 3));    /* x9 = 0x55667788 */
    emit(lit_a64_ldur(3, 25, 4, 12));     /* X load of a word: zero-extend */

    emit(lit_a64_movz(1, 10, 0xFF, 0));
    emit(lit_a64_str_imm(0, 10, 4, 64));  /* [x4+64] = 0xFF */
    emit(lit_a64_ldr_signed_imm(0, 11, 4, 64));  /* x11 = -1 */

    /* Unaligned 32-bit store/load and a signed word load. */
    k = lit_a64_mov_imm(0, 10, 0xFFFFFF80u, tmp, 4);
    for (uint32_t i = 0; i < k; ++i)
        emit(tmp[i]);
    emit(lit_a64_stur(2, 10, 4, 72));
    emit(lit_a64_ldur(2, 26, 4, 72));     /* raw 32-bit read */
    emit(lit_a64_ldur_signed(2, 27, 4, 72));  /* x27 = -128 */

    /* Pair, with offset and writeback. */
    emit(lit_a64_stp(1, 5, 6, 4, 24, LIT_LDST_OFFSET));
    emit(lit_a64_ldp(1, 12, 13, 4, 24, LIT_LDST_OFFSET));
    emit(lit_a64_stp(1, 5, 6, 4, 40, LIT_LDST_PRE));   /* x4 += 40 */
    emit(lit_a64_ldp(1, 14, 15, 4, -40, LIT_LDST_POST)); /* x4 back */

    /* PC-relative forms.  The offsets are from the current word. */
    emit(lit_a64_ldr_literal(1, 16, (int32_t)(0x100 - nwords * 4)));
    emit(lit_a64_adr(17, (int32_t)(0x100 - nwords * 4)));
    emit(lit_a64_adrp(18, 0, 0x5100));
    emit(lit_a64_logic_imm(1, LIT_LOGIC_AND, 19, 5, 0xFF));
    emit(lit_a64_cmp_reg(1, 5, 5, 0, 0));
    emit(lit_a64_csel(1, 20, 5, 6, LIT_COND_EQ));

    /* Unaligned 64-bit store/load. */
    emit(lit_a64_movz(1, 21, 0x2080, 0));
    emit(lit_a64_stur(3, 5, 21, 1));
    emit(lit_a64_ldur(3, 22, 21, 1));

    emit(lit_a64_hlt(0));
    put_code(0);
    m_run(&m, 200);

    CHECK_EQ(m_done(&m), 1);
    CHECK_EQ(reg(0, 6), 0x1122334455667788ull);
    CHECK_EQ(reg(0, 7), 0x88u);
    CHECK_EQ(reg(0, 8), 0x7788u);
    CHECK_EQ(reg(0, 9), 0x55667788u);
    CHECK_EQ(reg(0, 25), 0x55667788u);
    CHECK_EQ(reg(0, 11), 0xFFFFFFFFFFFFFFFFull);
    CHECK_EQ(reg(0, 26), 0xFFFFFF80u);
    CHECK_EQ(reg(0, 27), 0xFFFFFFFFFFFFFF80ull);
    CHECK_EQ(reg(0, 12), 0x1122334455667788ull);
    CHECK_EQ(reg(0, 13), 0x1122334455667788ull);
    CHECK_EQ(reg(0, 14), 0x1122334455667788ull);
    CHECK_EQ(reg(0, 15), 0x1122334455667788ull);
    CHECK_EQ(reg(0, 4), 0x2000u);        /* post-index put it back */
    CHECK_EQ(reg(0, 16), 0x1122334455667788ull);
    CHECK_EQ(reg(0, 17), 0x100u);
    CHECK_EQ(reg(0, 18), 0x5000u);
    CHECK_EQ(reg(0, 19), 0x88u);
    CHECK_EQ(reg(0, 20), 0x1122334455667788ull);
    CHECK_EQ(reg(0, 22), 0x1122334455667788ull);

    CHECK_EQ(get32(0x2000), 0x55667788u);
    CHECK_EQ(get32(0x2004), 0x11223344u);
    CHECK_EQ(ram[0x2008], 0x88u);
    CHECK_EQ(get32(0x200C), 0x55667788u);
    CHECK_EQ(ram[0x2040], 0xFFu);
    CHECK_EQ(get32(0x2048), 0xFFFFFF80u);
    CHECK_EQ(get32(0x2081), 0x55667788u);
    CHECK_EQ(get32(0x2085), 0x11223344u);

    CHECK_EQ(m_mem_read(&m, 0x2000, 8, &v), 1);
    CHECK_EQ(v, 0x1122334455667788ull);
    CHECK_EQ(m_mem_read(&m, (uint64_t)sizeof ram - 2, 4, &v), 0);
    CHECK_EQ(m_mem_read(&m, (uint64_t)sizeof ram, 1, &v), 0);

    /* LDPSW: hand-encoded official word, opc=01 for the integer pair. */
    vm_cold(0);
    put32(0x1040, 0xFFFFFF80u);
    put32(0x1044, 0x0000007Fu);
    begin();
    emit(lit_a64_movz(1, 4, 0x1040, 0));
    emit(0x69401885u);                   /* ldpsw x5, x6, [x4] */
    emit(lit_a64_hlt(0));
    put_code(0);
    m_run(&m, 8);
    CHECK_EQ(m_done(&m), 1);
    CHECK_EQ(reg(0, 5), 0xFFFFFFFFFFFFFF80ull);
    CHECK_EQ(reg(0, 6), 0x7Fu);
}

/* A legal LDR literal with a negative imm19: the address arithmetic
 * must treat the sign-extended offset as unsigned before shifting. */
static void test_negative_literal(void) {
    vm_cold(0x200);
    put32(0x1FC, 0xDEADBEEFu);

    begin();
    emit(lit_a64_ldr_literal(0, 5, -4));   /* LDR W5, [PC-4] */
    emit(lit_a64_hlt(0));
    put_code(0x200);

    m_run(&m, 4);
    CHECK_EQ(m_done(&m), 1);
    CHECK_EQ(reg(0, 5), 0xDEADBEEFu);
}

/* Hand-encode a register-offset load/store with an arbitrary option
 * field, so the tests can cover UXTW/SXTW/SXTX and reserved options. */
static uint32_t ldst_reg_word(
    int size, int opc, int rt, int rn, int rm, int option, int scaled
) {
    return 0x38200800u | ((uint32_t)size << 30)
         | ((uint32_t)opc << 22) | ((uint32_t)(rm & 31) << 16)
         | ((uint32_t)option << 13) | (scaled ? 0x1000u : 0u)
         | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31);
}

static void test_load_store_reg_offset(void) {
    uint32_t tmp[4];
    uint32_t k;

    /* Official words: LDR W0,[X1,X2,LSL #2] and STR X0,[X1,X2]. */
    CHECK_EQ(lit_a64_ldr_reg(2, 0, 1, 2, 1), 0xB8627820u);
    CHECK_EQ(lit_a64_str_reg(3, 0, 1, 2, 0), 0xF8226820u);
    CHECK_EQ(lit_a64_ldr_reg(4, 0, 1, 2, 0), 0u);        /* bad size */
    CHECK_EQ(lit_a64_ldr_reg_signed(3, 0, 1, 2, 0), 0u); /* bad size */

    vm_cold(0);
    put32(0x3008, 0xFFFFFF80u);          /* signed word */
    put32(0x300C, 0x00008000u);          /* signed half (0x8000) */
    put32(0x2FF8, 0xCAFEBABEu);          /* below the base */
    put32(0x2FFC, 0x0BADF00Du);
    ram[0x3000] = 0x11;
    ram[0x3001] = 0x7E;
    ram[0x3002] = 0x5A;
    ram[0x300E] = 0x80;                  /* signed byte */
    ram[0x2FF0] = 0x42;                  /* base - 16 */
    for (int l = 0; l < LIT_N; ++l)
        m_set_sp(&m, l, 0x3000);         /* lane-identical group state */

    begin();
    emit(lit_a64_movz(1, 4, 0x3000, 0));  /* base */
    emit(lit_a64_movz(1, 5, 2, 0));       /* scaled index */
    emit(lit_a64_movz(1, 6, 1, 0));       /* index 1 */
    k = lit_a64_mov_imm(1, 7, 0x1122334455667788ull, tmp, 4);
    for (uint32_t i = 0; i < k; ++i)
        emit(tmp[i]);
    emit(lit_a64_movz(1, 9, 0xFFF8, 0));  /* 9 = -8 */
    emit(lit_a64_movk(1, 9, 0xFFFF, 1));
    emit(lit_a64_movk(1, 9, 0xFFFF, 2));
    emit(lit_a64_movk(1, 9, 0xFFFF, 3));
    emit(lit_a64_movz(1, 10, 2, 0));      /* 10 = 0xFFFFFFFF00000002 */
    emit(lit_a64_movk(1, 10, 0xFFFF, 2));
    emit(lit_a64_movk(1, 10, 0xFFFF, 3));
    emit(lit_a64_movz(0, 11, 0xFFF0, 0)); /* 11 = 0xFFFFFFF0 (SXTW -16) */
    emit(lit_a64_movk(0, 11, 0xFFFF, 1));

    /* Scaled register offset: [x4 + x5*8] and [x4 + x6*4]. */
    emit(lit_a64_str_reg(3, 7, 4, 5, 1));
    emit(lit_a64_ldr_reg(3, 8, 4, 5, 1));
    emit(lit_a64_str_reg(2, 7, 4, 6, 1));
    emit(lit_a64_ldr_reg(2, 12, 4, 6, 1));
    /* Unscaled byte offset. */
    emit(lit_a64_str_reg(0, 7, 4, 6, 0));
    emit(lit_a64_ldr_reg(0, 13, 4, 6, 0));
    /* Signed register-offset loads. */
    emit(lit_a64_movz(1, 6, 8, 0));
    emit(lit_a64_ldr_reg_signed(2, 14, 4, 6, 0));
    emit(lit_a64_movz(1, 6, 12, 0));
    emit(lit_a64_ldr_reg_signed(1, 15, 4, 6, 0));
    emit(lit_a64_movz(1, 6, 14, 0));
    emit(lit_a64_ldr_reg_signed(0, 16, 4, 6, 0));
    /* Negative index (LSL uses the 64-bit value). */
    emit(lit_a64_ldr_reg(3, 17, 4, 9, 0));
    /* UXTW, SXTW, SXTX. */
    emit(ldst_reg_word(0, 1, 18, 4, 10, 2, 0));
    emit(ldst_reg_word(0, 1, 19, 4, 11, 6, 0));
    emit(lit_a64_ldr_reg(3, 20, 4, 9, 0));
    /* XZR as the index reads zero. */
    emit(lit_a64_ldr_reg(0, 21, 4, 31, 0));
    /* SP as the base; x5 = 2 scales to +16. */
    emit(lit_a64_ldr_reg(3, 22, 31, 5, 1));
    /* PRFM (register) is a no-op, and execution continues. */
    emit(ldst_reg_word(3, 2, 0, 4, 5, 3, 0));
    emit(lit_a64_movz(1, 23, 1, 0));
    emit(lit_a64_hlt(0));
    put_code(0);
    m_run(&m, 200);

    CHECK_EQ(m_done(&m), 1);
    CHECK_EQ(reg(0, 8), 0x1122334455667788ull);
    CHECK_EQ(get32(0x3010), 0x55667788u);
    CHECK_EQ(get32(0x3014), 0x11223344u);
    CHECK_EQ(reg(0, 12), 0x55667788u);
    CHECK_EQ(get32(0x3004), 0x55667788u);
    CHECK_EQ(reg(0, 13), 0x88u);
    CHECK_EQ(ram[0x3001], 0x88u);
    CHECK_EQ(reg(0, 14), 0xFFFFFFFFFFFFFF80ull);
    CHECK_EQ(reg(0, 15), 0xFFFFFFFFFFFF8000ull);
    CHECK_EQ(reg(0, 16), 0xFFFFFFFFFFFFFF80ull);
    CHECK_EQ(reg(0, 17), 0x0BADF00DCAFEBABEull);
    CHECK_EQ(reg(0, 18), 0x5Au);
    CHECK_EQ(reg(0, 19), 0x42u);
    CHECK_EQ(reg(0, 20), 0x0BADF00DCAFEBABEull);
    CHECK_EQ(reg(0, 21), 0x11u);
    CHECK_EQ(reg(0, 22), 0x1122334455667788ull);
    CHECK_EQ(reg(0, 23), 1u);

    /* Reserved option, unallocated space, bad signed width, and bad
     * PRFM options halt through the undefined-instruction path. */
    {
        uint32_t words[4];

        words[0] = ldst_reg_word(2, 1, 5, 4, 6, 0, 0); /* option 000 */
        words[1] = 0x3B000000u;                          /* unallocated */
        words[2] = ldst_reg_word(2, 3, 5, 4, 6, 3, 0); /* LDRS W, size 2 */
        words[3] = ldst_reg_word(3, 2, 0, 4, 6, 2, 0); /* PRFM option 010 */
        for (int i = 0; i < 4; ++i) {
            vm_cold(0);
            begin();
            emit(lit_a64_movz(1, 7, 1, 0));
            emit(words[i]);
            emit(lit_a64_movz(1, 7, 2, 0));
            emit(lit_a64_hlt(0));
            put_code(0);
            m_run(&m, 10);
            CHECK_EQ(m_done(&m), 1);
            CHECK_EQ(reg(0, 7), 1u);
        }
    }
}

static void test_sp(void) {
    vm_cold(0);
    for (int l = 0; l < LIT_N; ++l)
        m_set_sp(&m, l, 0x1000);
    begin();
    emit(lit_a64_movz(1, 5, 0x55, 0));
    emit(lit_a64_str_imm(3, 5, 31, 8));        /* [sp+8] */
    emit(lit_a64_add_imm(1, 31, 31, 16, 0));   /* sp += 16 */
    emit(lit_a64_str_indexed(3, 5, 31, -8, LIT_LDST_PRE)); /* sp = 0x1008 */
    emit(lit_a64_ldr_indexed(3, 6, 31, 8, LIT_LDST_POST)); /* sp = 0x1010 */
    emit(lit_a64_hlt(0));
    put_code(0);
    m_run(&m, 20);
    CHECK_EQ(m_done(&m), 1);
    for (int l = 0; l < LIT_N; ++l) {
        CHECK_EQ(m_get_sp(&m, l), 0x1010u);
        CHECK_EQ(reg(l, 6), 0x55u);
    }
    CHECK_EQ(get32(0x1008), 0x55u);
    CHECK_EQ(get32(0x1008), 0x55u);
}

/* ------------------------------------------------------------------ */
/* 4. MMIO bus                                                         */
/* ------------------------------------------------------------------ */

typedef struct {
    int reads;
    int writes;
    uint64_t last_addr;
    uint64_t last_value;
} TestBus;

static int bus_read(void *ctx, uint64_t addr, int size, uint64_t *out) {
    TestBus *b = (TestBus *)ctx;

    b->reads++;
    b->last_addr = addr;
    if (addr == 0x40000000ull && size == 8) {
        *out = 0x123456789ABCDEF0ull;
        return 1;
    }
    return 0;
}

static int bus_write(void *ctx, uint64_t addr, int size, uint64_t value) {
    TestBus *b = (TestBus *)ctx;

    b->writes++;
    b->last_addr = addr;
    b->last_value = value;
    return addr == 0x40000000ull && size == 8;
}

static void test_mmio(void) {
    TestBus bus;

    memset(&bus, 0, sizeof bus);
    m_clear(&m);
    memset(ram, 0, sizeof ram);
    CHECK(m_attach_memory(&m, ram, sizeof ram, bus_read, bus_write, &bus));

    begin();
    emit(lit_a64_movz(1, 4, 0x4000, 1));  /* x4 = 0x40000000 */
    emit(lit_a64_ldr_imm(3, 5, 4, 0));
    emit(lit_a64_movz(1, 6, 0x77, 0));
    emit(lit_a64_str_imm(3, 6, 4, 0));
    emit(lit_a64_hlt(0));
    put_code(0);
    m_run(&m, 12);

    CHECK_EQ(m_done(&m), 1);
    CHECK_EQ(reg(0, 5), 0x123456789ABCDEF0ull);
    /* Every live lane executes the load and the store: the group does
     * not coalesce device accesses in M0a. */
    CHECK_EQ(bus.reads, LIT_N);
    CHECK_EQ(bus.writes, LIT_N);
    CHECK_EQ(bus.last_addr, 0x40000000u);
    CHECK_EQ(bus.last_value, 0x77u);
}

/* ------------------------------------------------------------------ */
/* 5. one shared PC, all lanes, MPIDR, per-lane flags                 */
/* ------------------------------------------------------------------ */

static void test_group_lanes(void) {
    /* The shared program is the broadcast: every lane executes the
     * same MRS/ADD/HLT.  MPIDR is the vCPU id in all lanes. */
    vm_cold(0);
    begin();
    emit(lit_a64_mrs_coreid(4));
    emit(lit_a64_add_imm(1, 5, 4, 3, 0));
    emit(lit_a64_hlt(0));
    put_code(0);
    m_run(&m, 8);
    CHECK_EQ(m_done(&m), 1);
    CHECK_EQ(m_get_pc(&m), 8u);
    for (int l = 0; l < LIT_N; ++l) {
        CHECK_EQ(reg(l, 4), 0x40000000u);
        CHECK_EQ(reg(l, 5), 0x40000003u);
    }

    /* A vCPU id changes MPIDR for every lane of this one M. */
    vm_cold(0);
    m_set_vcpu_id(&m, 5);
    begin();
    emit(lit_a64_mrs_coreid(4));
    emit(lit_a64_hlt(0));
    put_code(0);
    m_run(&m, 8);
    CHECK_EQ(m_done(&m), 1);
    for (int l = 0; l < LIT_N; ++l)
        CHECK_EQ(reg(l, 4), 0x40000005u);

    /* Per-lane CSEL: lanes keep independent flags even though they
     * share the instruction stream. */
    vm_cold(0);
    for (int l = 0; l < LIT_N; ++l) {
        m_set_reg(&m, l, 4, (uint64_t)l);
        m_set_reg(&m, l, 5, 0x100u + (uint64_t)l);
        m.nzcv[l] = (l & 1) ? 0u : 4u;
    }
    begin();
    emit(lit_a64_csel(1, 6, 4, 5, LIT_COND_EQ));
    emit(lit_a64_hlt(0));
    put_code(0);
    m_run(&m, 8);
    CHECK_EQ(m_done(&m), 1);
    for (int l = 0; l < LIT_N; ++l)
        CHECK_EQ(reg(l, 6),
                 (l & 1) ? 0x100u + (uint64_t)l : (uint64_t)l);
}

/* ------------------------------------------------------------------ */
/* 5b. vCPU lifecycle and the split machine cycle                     */
/* ------------------------------------------------------------------ */

static void test_vcpu_control(void) {
    m_clear(&m);

    m_vcpu_reset(&m, 0x1000);
    CHECK(m_vcpu_running(&m));
    CHECK_EQ(m_get_pc(&m), 0x1000u);
    CHECK_EQ(reg(0, 0), 0);
    CHECK_EQ(reg(127, 4), 0);
    CHECK_EQ(m_get_sp(&m, 0), 0);
    CHECK_EQ(m_get_esr(&m), 0);
    CHECK(!m_done(&m));

    /* A start preserves every lane; a reset clears every lane. */
    m_set_reg(&m, 0, 4, 0x33);
    m_set_reg(&m, 127, 4, 0x77);
    m_set_sp(&m, 0, 0x80000);
    m_set_vbar(&m, 0x2000);
    m_vcpu_stop(&m);
    CHECK(!m_vcpu_running(&m));
    CHECK(m_done(&m));

    m_vcpu_start(&m, 0x2000);
    CHECK(m_vcpu_running(&m));
    CHECK_EQ(m_get_pc(&m), 0x2000u);
    CHECK_EQ(reg(0, 4), 0x33u);
    CHECK_EQ(reg(127, 4), 0x77u);
    CHECK_EQ(m_get_sp(&m, 0), 0x80000u);
    CHECK(!m_done(&m));

    m_vcpu_reset(&m, 0x3000);
    CHECK(m_vcpu_running(&m));
    CHECK_EQ(m_get_pc(&m), 0x3000u);
    CHECK_EQ(reg(0, 4), 0);
    CHECK_EQ(reg(127, 4), 0);
    CHECK_EQ(m_get_sp(&m, 0), 0);
    CHECK_EQ(m_get_esr(&m), 0);
    CHECK(!m_done(&m));

    /* A null machine is a no-op. */
    CHECK(!m_vcpu_running(0));
    m_vcpu_reset(0, 0);
    m_vcpu_start(0, 0);
    m_vcpu_stop(0);
    CHECK_EQ(m_get_pc(0), 0u);
    CHECK_EQ(m_get_vcpu_id(0), 0u);
}

static void test_cycle_split(void) {
    static M other;
    uint32_t hlt = lit_a64_hlt(0);

    /* Same setup twice: once through the split API, once through
     * m_step().  Both produce the identical one-hot rotation. */
    m_clear(&m);
    m_graph_init(&m);
    for (int i = 0; i < LIT_N; ++i)
        CHECK(m_graph_set_edge(&m, i, (uint32_t)((i + 1) % LIT_N), 1));
    m.x[0][LIT_GRAPH_V] = 1;
    CHECK_EQ(m_load_program(&m, &hlt, 1), 1);

    CHECK(m_cycle_begin(&m));
    CHECK(!m_cycle_begin(&m));               /* one open cycle per M */
    m_cycle_step(&m);
    m_cycle_step(&m);                        /* repeated step is ignored */
    CHECK_EQ(m_cycle_commit(&m), 2);
    CHECK_EQ(m_cycle_commit(&m), 0);         /* already closed */
    CHECK_EQ(m.x[127][LIT_GRAPH_V], 1);
    CHECK_EQ(m.x[0][LIT_GRAPH_V], 0);
    CHECK_EQ(m_graph_distance(&m), 2);
    CHECK(m_done(&m));

    m_clear(&m);
    m_graph_init(&m);
    for (int i = 0; i < LIT_N; ++i)
        CHECK(m_graph_set_edge(&m, i, (uint32_t)((i + 1) % LIT_N), 1));
    m.x[0][LIT_GRAPH_V] = 1;
    CHECK_EQ(m_load_program(&m, &hlt, 1), 1);
    m_step(&m);
    CHECK_EQ(m.x[127][LIT_GRAPH_V], 1);
    CHECK_EQ(m_graph_distance(&m), 2);
    CHECK(m_done(&m));

    /* A group halted at the cycle boundary opens no cycle: done rises
     * and no graph transition is committed. */
    m_clear(&m);
    m_graph_init(&m);
    for (int i = 0; i < LIT_N; ++i)
        CHECK(m_graph_set_edge(&m, i, (uint32_t)((i + 1) % LIT_N), 1));
    m.x[0][LIT_GRAPH_V] = 1;
    CHECK_EQ(m_load_program(&m, &hlt, 1), 1);
    m.halted = 1;
    m.done = 0;
    CHECK(!m_cycle_begin(&m));
    CHECK(m_done(&m));
    CHECK_EQ(m.x[0][LIT_GRAPH_V], 1);
    CHECK_EQ(m.x[127][LIT_GRAPH_V], 0);

    /* The graph commit is global: every lane's slot still transitions
     * in the cycle that halts the group. */
    m_clear(&m);
    m_graph_init(&m);
    CHECK(m_graph_set_edge(&m, 0, 1, 1));
    CHECK(m_graph_set_edge(&m, 1, 0, 1));
    m.x[0][LIT_GRAPH_V] = 1;
    m.x[1][LIT_GRAPH_V] = 2;
    CHECK_EQ(m_load_program(&m, &hlt, 1), 1);
    m_step(&m);
    CHECK_EQ(m.x[0][LIT_GRAPH_V], 2);
    CHECK_EQ(m.x[1][LIT_GRAPH_V], 1);      /* graph transitioned */
    CHECK_EQ(m_graph_distance(&m), 4);     /* both slots counted in d */
    CHECK(m_done(&m));

    /* One-step collapse: every slot reads slot 0 with gain 1.  In one
     * cycle all 128 slots become old V[0]; d = 127 for V0=1, others 0. */
    m_clear(&m);
    m_graph_init(&m);
    for (int i = 0; i < LIT_N; ++i)
        (void)m_graph_set_edge(&m, i, 0, 1);
    m.x[0][LIT_GRAPH_V] = 1;
    CHECK_EQ(m_load_program(&m, &hlt, 1), 1);
    m_step(&m);
    CHECK_EQ(m.x[0][LIT_GRAPH_V], 1);
    CHECK_EQ(m.x[127][LIT_GRAPH_V], 1);
    CHECK_EQ(m_graph_distance(&m), 127);
    CHECK(m_done(&m));

    /* Per-M cycle state: both machines open a cycle at the same time,
     * and each commits its own identical ring result. */
    m_clear(&m);
    m_clear(&other);
    m_graph_init(&m);
    m_graph_init(&other);
    for (int i = 0; i < LIT_N; ++i) {
        CHECK(m_graph_set_edge(&m, i, (uint32_t)((i + 1) % LIT_N), 1));
        CHECK(m_graph_set_edge(&other, i,
                               (uint32_t)((i + 1) % LIT_N), 1));
    }
    m.x[0][LIT_GRAPH_V] = 1;
    other.x[0][LIT_GRAPH_V] = 1;
    CHECK_EQ(m_load_program(&m, &hlt, 1), 1);
    CHECK_EQ(m_load_program(&other, &hlt, 1), 1);
    CHECK(m_cycle_begin(&m));
    CHECK(m_cycle_begin(&other));
    m_cycle_step(&m);
    m_cycle_step(&other);
    CHECK_EQ(m_cycle_commit(&m), 2);
    CHECK_EQ(m_cycle_commit(&other), 2);
    CHECK_EQ(m.x[127][LIT_GRAPH_V], 1);
    CHECK_EQ(other.x[127][LIT_GRAPH_V], 1);
    CHECK(m_done(&m));
    CHECK(m_done(&other));

    /* The SoC wrapper advances the timer once per committed split
     * cycle, not once per lane, and only vCPU 0 is live in M0a. */
    {
        static LitSoc tsoc;
        uint32_t prog[2];

        lit_soc_init(&tsoc);
        prog[0] = lit_a64_nop();
        prog[1] = lit_a64_hlt(0);
        CHECK(lit_soc_load_words(&tsoc, 0x30000, prog, 2));
        lit_soc_boot(&tsoc, 0x30000);
        CHECK(m_mem_write(&tsoc.cpu, LIT_SOC_TIMER_BASE + LIT_SOC_TIMER_STEP,
                          4, 3));
        CHECK(lit_soc_cycle_begin(&tsoc));
        lit_soc_cycle_step(&tsoc, 1);        /* no such vCPU: ignored */
        lit_soc_cycle_step(&tsoc, 0);
        CHECK_EQ(lit_soc_cycle_commit(&tsoc), 0);
        CHECK_EQ(lit_soc_ticks(&tsoc), 3);
        CHECK(!m_done(&tsoc.cpu));

        CHECK(lit_soc_cycle_begin(&tsoc));
        lit_soc_cycle_step(&tsoc, 0);
        CHECK_EQ(lit_soc_cycle_commit(&tsoc), 0);
        CHECK_EQ(lit_soc_ticks(&tsoc), 6);
        CHECK(m_done(&tsoc.cpu));
    }
}

/* ------------------------------------------------------------------ */
/* 6. EL1 synchronous exceptions                                      */
/* ------------------------------------------------------------------ */

#define ESR(ec, il, iss) ((((uint64_t)(ec)) << 26) \
                        | ((uint64_t)(il) << 25) | (uint64_t)(iss))

static void handler_esr_elr_far(void) {
    begin();
    emit(lit_a64_mrs(20, LIT_SR_ESR_EL1));
    emit(lit_a64_mrs(21, LIT_SR_ELR_EL1));
    emit(lit_a64_mrs(22, LIT_SR_FAR_EL1));
    emit(lit_a64_hlt(0));
    put_code(0x2200);
}

static void test_svc(void) {
    vm_cold(0);
    m_set_vbar(&m, 0x2000);

    begin();
    emit(lit_a64_movz(1, 4, 1, 0));
    emit(lit_a64_movz(1, 5, 0xAA, 0));
    emit(lit_a64_movz(1, 6, 0xBB, 0));
    emit(lit_a64_cmp_reg(1, 4, 4, 0, 0));     /* Z = 1 */
    emit(lit_a64_svc(0x42));                 /* 16 */
    emit(lit_a64_movz(1, 24, 0xAA, 0));      /* 20: resumed here */
    emit(lit_a64_csel(1, 25, 5, 6, LIT_COND_EQ));
    emit(lit_a64_hlt(0));
    put_code(0);

    begin();
    emit(lit_a64_mrs(20, LIT_SR_ESR_EL1));
    emit(lit_a64_mrs(21, LIT_SR_ELR_EL1));
    emit(lit_a64_mrs(22, LIT_SR_FAR_EL1));
    emit(lit_a64_msr(21, LIT_SR_ELR_EL1));    /* ELR already points past SVC */
    emit(lit_a64_eret());
    put_code(0x2200);

    m_run(&m, 32);
    CHECK_EQ(m_done(&m), 1);
    CHECK_EQ(reg(0, 20), ESR(0x15, 1, 0x42));
    CHECK_EQ(reg(0, 21), 20u);
    CHECK_EQ(reg(0, 22), 0u);
    CHECK_EQ(reg(0, 24), 0xAAu);
    CHECK_EQ(reg(0, 25), 0xAAu);            /* flags survived ERET */
    /* Every lane executed the same flag-setting path and each lane owns
     * its SPSR_EL1; the saved PSTATE is Z, C, M=EL1h. */
    for (int l = 0; l < LIT_N; ++l)
        CHECK_EQ(m_get_spsr(&m, l), 0x60000005u);
}

static void test_data_abort(void) {
    vm_cold(0);
    m_set_vbar(&m, 0x2000);
    begin();
    emit(lit_a64_movz(1, 7, 0x20, 1));        /* x7 = 0x200000 */
    emit(lit_a64_ldr_imm(3, 8, 7, 0));
    emit(lit_a64_hlt(0));
    put_code(0);
    handler_esr_elr_far();
    m_run(&m, 12);
    CHECK_EQ(m_done(&m), 1);
    CHECK_EQ(reg(0, 20), ESR(0x25, 1, 0x05));
    CHECK_EQ(reg(0, 21), 4u);
    CHECK_EQ(reg(0, 22), 0x200000u);
    CHECK_EQ(reg(0, 8), 0u);

    vm_cold(0);
    m_set_vbar(&m, 0x2000);
    begin();
    emit(lit_a64_movz(1, 7, 0x20, 1));
    emit(lit_a64_movz(1, 8, 0x55, 0));
    emit(lit_a64_str_imm(3, 8, 7, 0));
    emit(lit_a64_hlt(0));
    put_code(0);
    handler_esr_elr_far();
    m_run(&m, 12);
    CHECK_EQ(m_done(&m), 1);
    CHECK_EQ(reg(0, 20), ESR(0x25, 1, 0x45));  /* WnR set */
    CHECK_EQ(reg(0, 21), 8u);
    CHECK_EQ(reg(0, 22), 0x200000u);
}

static void test_undef_and_ifetch(void) {
    vm_cold(0);
    m_set_vbar(&m, 0x2000);
    put32(0, 0x00000000u);
    put32(4, lit_a64_hlt(0));
    handler_esr_elr_far();
    m_run(&m, 12);
    CHECK_EQ(m_done(&m), 1);
    CHECK_EQ(reg(0, 20), 0u);                /* EC 0, IL 0 */
    CHECK_EQ(reg(0, 21), 0u);
    CHECK_EQ(reg(0, 22), 0u);

    vm_cold(0x200000);
    m_set_vbar(&m, 0x2000);
    handler_esr_elr_far();
    m_run(&m, 12);
    CHECK_EQ(m_done(&m), 1);
    CHECK_EQ(reg(0, 20), ESR(0x21, 1, 0x05));
    CHECK_EQ(reg(0, 21), 0x200000u);
    CHECK_EQ(reg(0, 22), 0x200000u);

    vm_cold(0x102);                          /* misaligned PC */
    m_set_vbar(&m, 0x2000);
    handler_esr_elr_far();
    m_run(&m, 12);
    CHECK_EQ(m_done(&m), 1);
    CHECK_EQ(reg(0, 20), ESR(0x21, 1, 0x21));
    CHECK_EQ(reg(0, 21), 0x102u);
    CHECK_EQ(reg(0, 22), 0x102u);
}

static void test_no_vector(void) {
    /* Without VBAR the legacy contract holds: a fault halts the core. */
    vm_cold(0);
    begin();
    emit(lit_a64_svc(0));
    emit(lit_a64_hlt(0));
    put_code(0);
    m_step(&m);
    CHECK_EQ(m_done(&m), 1);
    CHECK_EQ(reg(0, 0), 0u);

    vm_cold(0);
    put32(0, 0x00000000u);
    m_step(&m);
    CHECK_EQ(m_done(&m), 1);

    vm_cold(0);
    begin();
    emit(lit_a64_movz(1, 7, 0x20, 1));
    emit(lit_a64_ldr_imm(3, 8, 7, 0));
    put_code(0);
    m_step(&m);
    m_step(&m);
    CHECK_EQ(m_done(&m), 1);
}

/* ------------------------------------------------------------------ */
/* 8. the SoC wrapper: RAM, bus, devices, harts, poweroff             */
/* ------------------------------------------------------------------ */

static LitSoc soc;

static uint64_t soc_read(uint64_t addr, int size) {
    uint64_t v = 0;

    CHECK(m_mem_read(&soc.cpu, addr, size, &v));
    return v;
}

static int soc_write(uint64_t addr, int size, uint64_t v) {
    return m_mem_write(&soc.cpu, addr, size, v);
}

static void test_soc_boot(void) {
    lit_soc_init(&soc);

    CHECK(!lit_soc_powered_off(&soc));
    CHECK(lit_soc_hart_running(&soc, 0));
    CHECK(!lit_soc_hart_running(&soc, 1));
    CHECK(!lit_soc_hart_running(&soc, 127));
    CHECK_EQ(lit_soc_hart_pc(&soc, 0), 0);
    CHECK_EQ(m_get_sp(&soc.cpu, 0), LIT_SOC_RAM_SIZE);
    CHECK_EQ(m_get_sp(&soc.cpu, 127),
             LIT_SOC_RAM_SIZE - 127u * LIT_SOC_STACK_SIZE);
    CHECK_EQ(lit_soc_ticks(&soc), 0);
    CHECK_EQ(lit_soc_exit_code(&soc), 0);

    /* The graph boots one-hot under the identity map. */
    CHECK_EQ(m_get_reg(&soc.cpu, 0, 0), 1);
    CHECK_EQ(m_get_reg(&soc.cpu, 1, 0), 0);
    CHECK_EQ(m_get_reg(&soc.cpu, 42, 0), 0);
    CHECK_EQ(m_get_reg(&soc.cpu, 42, 1), 42);   /* src */
    CHECK_EQ(m_get_reg(&soc.cpu, 42, 2), 1);    /* gain */
    CHECK_EQ(m_get_reg(&soc.cpu, 42, 3), 1);    /* weight */

    for (int i = 0; i < 16; ++i)
        CHECK_EQ(soc.ram[i], 0);

    /* A boot after a load keeps the image. */
    CHECK(lit_soc_load_words(&soc, 0x40, (const uint32_t[]){ 0xAABBCCDDu }, 1));
    lit_soc_boot(&soc, 0x40);
    CHECK_EQ(soc.ram[0x40], 0xDD);
    CHECK_EQ(lit_soc_hart_pc(&soc, 0), 0x40);
}

static void test_soc_bus(void) {
    static uint8_t drain[LIT_SOC_UART_TX_CAP];
    uint64_t v = 0;
    int ok = 1;
    char c = 0;

    lit_soc_init(&soc);

    CHECK_EQ(soc_read(LIT_SOC_SYSCON_BASE + LIT_SOC_SYSCON_MAGIC, 4),
             LIT_SOC_MAGIC);
    CHECK_EQ(soc_read(LIT_SOC_SYSCON_BASE + LIT_SOC_SYSCON_HARTS, 4),
             LIT_SOC_VCPUS);
    CHECK_EQ(LIT_SOC_VCPUS, 128u);
    CHECK_EQ(soc_read(LIT_SOC_SYSCON_BASE + LIT_SOC_SYSCON_RAM, 4),
             LIT_SOC_RAM_SIZE);
    CHECK_EQ(soc_read(LIT_SOC_SYSCON_BASE + LIT_SOC_SYSCON_VERSION, 4),
             LIT_SOC_VERSION);
    CHECK_EQ(soc_read(LIT_SOC_SYSCON_BASE + LIT_SOC_SYSCON_LIMIT, 4),
             LIT_SOC_IMAGE_LIMIT);
    CHECK_EQ(soc_read(LIT_SOC_SYSCON_BASE + LIT_SOC_SYSCON_HZ, 4),
             LIT_SOC_TIMEBASE_HZ);
    CHECK(soc_write(LIT_SOC_SYSCON_BASE + LIT_SOC_SYSCON_MAGIC, 4, 0xDEADu));
    CHECK_EQ(soc_read(LIT_SOC_SYSCON_BASE + LIT_SOC_SYSCON_MAGIC, 4),
             LIT_SOC_MAGIC);
    CHECK(!m_mem_read(&soc.cpu, LIT_SOC_SYSCON_BASE + 0x40, 4, &v));
    CHECK(!m_mem_read(&soc.cpu, LIT_SOC_SYSCON_BASE, 8, &v));

    CHECK_EQ(soc_read(LIT_SOC_TIMER_BASE + LIT_SOC_TIMER_HZ, 4),
             LIT_SOC_TIMEBASE_HZ);
    CHECK_EQ(soc_read(LIT_SOC_TIMER_BASE + LIT_SOC_TIMER_STEP, 4), 1);
    CHECK(soc_write(LIT_SOC_TIMER_BASE + LIT_SOC_TIMER_STEP, 4, 5));
    CHECK_EQ(soc_read(LIT_SOC_TIMER_BASE + LIT_SOC_TIMER_STEP, 4), 5);
    soc.ticks = 0x123456789ull;
    CHECK_EQ(soc_read(LIT_SOC_TIMER_BASE + LIT_SOC_TIMER_TIME_LO, 8),
             0x123456789ull);
    CHECK_EQ(soc_read(LIT_SOC_TIMER_BASE + LIT_SOC_TIMER_TIME_LO, 4),
             0x23456789u);
    CHECK_EQ(soc_read(LIT_SOC_TIMER_BASE + LIT_SOC_TIMER_TIME_HI, 4), 1u);
    CHECK(!m_mem_read(&soc.cpu, LIT_SOC_TIMER_BASE + 4, 8, &v));

    /* UART status, transmit, and receive. */
    CHECK_EQ(soc_read(LIT_SOC_UART_BASE + LIT_SOC_UART_LSR, 1),
             LIT_SOC_UART_LSR_TX_READY | LIT_SOC_UART_LSR_TX_EMPTY);
    CHECK(soc_write(LIT_SOC_UART_BASE + LIT_SOC_UART_THR, 1, 'h'));
    CHECK(soc_write(LIT_SOC_UART_BASE + LIT_SOC_UART_THR, 1, 'i'));
    CHECK_EQ(soc_read(LIT_SOC_UART_BASE + LIT_SOC_UART_LSR, 1),
             LIT_SOC_UART_LSR_TX_READY);
    CHECK_EQ(lit_soc_console_available(&soc), 2);
    CHECK_EQ(lit_soc_console_read(&soc, &c, 1), 1);
    CHECK_EQ(c, 'h');
    CHECK_EQ(lit_soc_console_read(&soc, &c, 1), 1);
    CHECK_EQ(c, 'i');
    CHECK_EQ(lit_soc_console_available(&soc), 0);

    CHECK(lit_soc_console_inject(&soc, 'Q'));
    CHECK_EQ(soc_read(LIT_SOC_UART_BASE + LIT_SOC_UART_LSR, 1),
             LIT_SOC_UART_LSR_TX_READY | LIT_SOC_UART_LSR_TX_EMPTY
             | LIT_SOC_UART_LSR_RX_READY);
    CHECK_EQ(soc_read(LIT_SOC_UART_BASE + LIT_SOC_UART_RBR, 1), 'Q');
    CHECK_EQ(soc_read(LIT_SOC_UART_BASE + LIT_SOC_UART_RBR, 1), 0);
    CHECK_EQ(soc_read(LIT_SOC_UART_BASE + LIT_SOC_UART_LSR, 1),
             LIT_SOC_UART_LSR_TX_READY | LIT_SOC_UART_LSR_TX_EMPTY);

    CHECK(lit_soc_console_inject(&soc, 'Z'));
    CHECK(soc_write(LIT_SOC_UART_BASE + LIT_SOC_UART_CR, 4,
                    LIT_SOC_UART_CR_CLEAR_RX));
    CHECK_EQ(soc_read(LIT_SOC_UART_BASE + LIT_SOC_UART_LSR, 1),
             LIT_SOC_UART_LSR_TX_READY | LIT_SOC_UART_LSR_TX_EMPTY);
    for (uint32_t i = 0; i < LIT_SOC_UART_RX_CAP; ++i)
        ok &= lit_soc_console_inject(&soc, (uint8_t)i);
    CHECK(ok);
    CHECK(!lit_soc_console_inject(&soc, 0));
    CHECK(soc_write(LIT_SOC_UART_BASE + LIT_SOC_UART_CR, 4,
                    LIT_SOC_UART_CR_CLEAR_RX));

    /* Fill the transmit ring, overflow on the next byte, then drain. */
    ok = 1;
    for (uint32_t i = 0; i < LIT_SOC_UART_TX_CAP; ++i)
        ok &= soc_write(LIT_SOC_UART_BASE + LIT_SOC_UART_THR, 1, i & 0xFFu);
    CHECK(ok);
    CHECK(!lit_soc_uart_tx_overflow(&soc));
    CHECK(soc_write(LIT_SOC_UART_BASE + LIT_SOC_UART_THR, 1, 'x'));
    CHECK(lit_soc_uart_tx_overflow(&soc));
    CHECK_EQ(soc_read(LIT_SOC_UART_BASE + LIT_SOC_UART_LSR, 1),
             LIT_SOC_UART_LSR_TX_READY | LIT_SOC_UART_LSR_TX_OVER);
    CHECK_EQ(lit_soc_console_available(&soc), LIT_SOC_UART_TX_CAP);
    CHECK_EQ(lit_soc_console_read(&soc, drain, sizeof drain),
             LIT_SOC_UART_TX_CAP);
    CHECK_EQ(drain[0], 0);
    CHECK_EQ(drain[255], 255);
    CHECK_EQ(drain[256], 0);
    CHECK_EQ(drain[LIT_SOC_UART_TX_CAP - 1], 255);
    CHECK(soc_write(LIT_SOC_UART_BASE + LIT_SOC_UART_CR, 4,
                    LIT_SOC_UART_CR_CLEAR_OVER));
    CHECK(!lit_soc_uart_tx_overflow(&soc));
    CHECK_EQ(soc_read(LIT_SOC_UART_BASE + LIT_SOC_UART_LSR, 1),
             LIT_SOC_UART_LSR_TX_READY | LIT_SOC_UART_LSR_TX_EMPTY);

    /* Bad widths and unmapped addresses fail the bus. */
    CHECK(!soc_write(LIT_SOC_UART_BASE + LIT_SOC_UART_THR, 2, 0x61));
    CHECK(!soc_write(0x50000000ull, 4, 1));
    CHECK(!m_mem_read(&soc.cpu, 0x50000000ull, 4, &v));
}

static void test_soc_harts(void) {
    uint64_t v = 0;
    uint32_t prog[3];

    lit_soc_init(&soc);
    CHECK(soc_write(LIT_SOC_HART_BASE + LIT_SOC_HART_ENTRY(0), 4, 0x30000u));
    CHECK(lit_soc_hart_running(&soc, 0));
    CHECK_EQ(lit_soc_hart_pc(&soc, 0), 0x30000);
    CHECK_EQ(lit_soc_hart_entry(&soc, 0), 0x30000);
    CHECK_EQ(soc_read(LIT_SOC_HART_BASE + LIT_SOC_HART_ENTRY(0), 4),
             0x30000u);
    /* M0b: all 128 words are live, but the 1 MiB fallback has only
     * three per-vCPU stack regions.  vCPU 1 starts; vCPU 3 is rejected
     * because its stack region would overlap the image area. */
    CHECK(m_mem_read(&soc.cpu, LIT_SOC_HART_BASE + LIT_SOC_HART_ENTRY(1),
                     4, &v));
    CHECK_EQ(v, 0u);
    CHECK(m_mem_read(&soc.cpu, LIT_SOC_HART_BASE + LIT_SOC_HART_ENTRY(3),
                     4, &v));
    CHECK_EQ(v, 0u);
    CHECK(soc_write(LIT_SOC_HART_BASE + LIT_SOC_HART_ENTRY(1), 4,
                    0x30000u));
    CHECK(!soc_write(LIT_SOC_HART_BASE + LIT_SOC_HART_ENTRY(3), 4,
                     0x30000u));
    CHECK(lit_soc_hart_running(&soc, 1));
    CHECK_EQ(lit_soc_hart_entry(&soc, 1), 0x30000u);
    CHECK_EQ(lit_soc_hart_pc(&soc, 1), 0x30000u);
    CHECK_EQ(soc_read(LIT_SOC_HART_BASE + LIT_SOC_HART_ENTRY(1), 4),
             0x30000u);
    CHECK(!m_mem_read(&soc.cpu, LIT_SOC_HART_BASE + LIT_N * 4u, 4, &v));
    CHECK(soc_write(LIT_SOC_HART_BASE + LIT_SOC_HART_ENTRY(0), 4, 0));
    CHECK(!lit_soc_hart_running(&soc, 0));
    CHECK_EQ(lit_soc_hart_entry(&soc, 0), 0);

    /* Three cycles of work: NOP, NOP, HLT. */
    prog[0] = lit_a64_nop();
    prog[1] = lit_a64_nop();
    prog[2] = lit_a64_hlt(0);
    CHECK(lit_soc_load_words(&soc, 0x30000, prog, 3));
    lit_soc_boot(&soc, 0x30000);
    CHECK(soc_write(LIT_SOC_TIMER_BASE + LIT_SOC_TIMER_STEP, 4, 3));
    CHECK_EQ(lit_soc_run(&soc, 100), LIT_SOC_RUN_HALTED);
    CHECK_EQ(lit_soc_ticks(&soc), 9);

    /* An infinite loop hits the step limit instead. */
    prog[0] = lit_a64_b(0);
    CHECK(lit_soc_load_words(&soc, 0x30000, prog, 1));
    lit_soc_boot(&soc, 0x30000);
    CHECK(soc_write(LIT_SOC_TIMER_BASE + LIT_SOC_TIMER_STEP, 4, 2));
    CHECK_EQ(lit_soc_run(&soc, 10), LIT_SOC_RUN_LIMIT);
    CHECK_EQ(lit_soc_ticks(&soc), 20);

    /* A guest write to the poweroff port ends the run with a code. */
    begin();
    emit(lit_a64_movz(1, 4, 2, 2));              /* x4 = 0x200000000 */
    emit(lit_a64_add_imm(1, 4, 4, 3, 1));        /* x4 = 0x200003000 */
    emit(lit_a64_movz(0, 5, 7, 0));
    emit(lit_a64_str_imm(2, 5, 4, 0));
    CHECK(lit_soc_load_words(&soc, 0x30000, code, nwords));
    lit_soc_boot(&soc, 0x30000);
    CHECK(soc_write(LIT_SOC_TIMER_BASE + LIT_SOC_TIMER_STEP, 4, 3));
    CHECK_EQ(lit_soc_run(&soc, 100), LIT_SOC_RUN_EXITED);
    CHECK(lit_soc_powered_off(&soc));
    CHECK_EQ(lit_soc_exit_code(&soc), 7);
    CHECK_EQ(lit_soc_ticks(&soc), 12);
    CHECK(!lit_soc_hart_running(&soc, 0));
    lit_soc_start_hart(&soc, 1, 0x30000);
    CHECK(!lit_soc_hart_running(&soc, 1));
    CHECK_EQ(lit_soc_run(&soc, 100), LIT_SOC_RUN_EXITED);
    CHECK_EQ(lit_soc_ticks(&soc), 12);

    /* Booting again clears the exit state but keeps the image. */
    lit_soc_boot(&soc, 0x30000);
    CHECK(!lit_soc_powered_off(&soc));
    CHECK_EQ(lit_soc_exit_code(&soc), 0);
    CHECK_EQ(lit_soc_ticks(&soc), 0);
    CHECK(lit_soc_hart_running(&soc, 0));
    CHECK_EQ(soc.ram[0x30000] & 0xFFu, code[0] & 0xFFu);

    /* Unmapped MMIO from the guest is a write translation abort.
     * Install a vector table first so the handler can be observed. */
    begin();
    emit(lit_a64_mrs(20, LIT_SR_ESR_EL1));
    emit(lit_a64_mrs(21, LIT_SR_FAR_EL1));
    emit(lit_a64_hlt(0));
    CHECK(lit_soc_load_words(&soc, 0x30000 + 0x200, code, nwords));

    begin();
    emit(lit_a64_movz(1, 4, 0x3, 1));             /* x4 = 0x30000 */
    emit(lit_a64_msr(4, LIT_SR_VBAR_EL1));
    emit(lit_a64_movz(1, 4, 0x5000, 1));          /* unmapped MMIO */
    emit(lit_a64_movz(0, 5, 1, 0));
    emit(lit_a64_str_imm(2, 5, 4, 0));
    emit(lit_a64_hlt(0));
    CHECK(lit_soc_load_words(&soc, 0x40000, code, nwords));
    lit_soc_boot(&soc, 0x40000);
    CHECK_EQ(lit_soc_run(&soc, 100), LIT_SOC_RUN_HALTED);
    CHECK_EQ(m_get_esr(&soc.cpu), ESR(0x25, 1, 0x45));
    CHECK_EQ(m_get_far(&soc.cpu), 0x50000000ull);
    CHECK_EQ(m_get_reg(&soc.cpu, 0, 20), ESR(0x25, 1, 0x45));
    CHECK_EQ(m_get_reg(&soc.cpu, 0, 21), 0x50000000ull);
}

static void test_soc_icache_invalidate(void) {
    uint32_t prog[2];

    lit_soc_init(&soc);
    prog[0] = lit_a64_b(0);
    CHECK(lit_soc_load_words(&soc, 0x30000, prog, 1));
    lit_soc_boot(&soc, 0x30000);
    CHECK_EQ(lit_soc_run(&soc, 1), LIT_SOC_RUN_LIMIT);

    /* Replace the already-fetched window; the next fetch must see it. */
    begin();
    emit(lit_a64_movz(0, 5, 9, 0));
    emit(lit_a64_hlt(0));
    CHECK(lit_soc_load_words(&soc, 0x30000, code, nwords));
    CHECK_EQ(lit_soc_run(&soc, 10), LIT_SOC_RUN_HALTED);
    CHECK_EQ(m_get_reg(&soc.cpu, 0, 5), 9);
}

static void test_soc_null_and_bounds(void) {
    uint32_t w = 0x11223344u;
    uint8_t b = 0;
    char buf[4];

    lit_soc_init(&soc);
    CHECK(lit_soc_load(&soc, LIT_SOC_RAM_SIZE, &b, 0));
    CHECK(!lit_soc_load(&soc, LIT_SOC_RAM_SIZE - 1, &b, 2));
    CHECK(!lit_soc_load(&soc, LIT_SOC_RAM_SIZE + 1, &b, 0));
    CHECK(!lit_soc_load(&soc, 0, 0, 1));
    CHECK(lit_soc_load_words(&soc, LIT_SOC_RAM_SIZE - 4, &w, 1));
    CHECK(!lit_soc_load_words(&soc, LIT_SOC_RAM_SIZE - 4, &w, 2));
    CHECK(!lit_soc_load_words(&soc, 0, 0, 1));
    CHECK(lit_soc_load_words(&soc, 0, 0, 0));
    CHECK(!lit_soc_load_words(&soc, 0, &w, -1));
    CHECK(lit_soc_load_words(&soc, 0x80, &w, 1));
    CHECK_EQ(soc.ram[0x80], 0x44);
    CHECK_EQ(soc.ram[0x83], 0x11);

    CHECK_EQ(lit_soc_console_available(0), 0);
    CHECK_EQ(lit_soc_console_read(0, buf, sizeof buf), 0);
    CHECK_EQ(lit_soc_console_read(&soc, 0, sizeof buf), 0);
    CHECK(!lit_soc_console_inject(0, 'a'));
    CHECK(!lit_soc_uart_tx_overflow(0));
    CHECK(lit_soc_powered_off(0));
    CHECK_EQ(lit_soc_exit_code(0), 0);
    CHECK_EQ(lit_soc_ticks(0), 0);
    CHECK_EQ(lit_soc_hart_pc(0, 0), 0);
    CHECK_EQ(lit_soc_hart_entry(0, 0), 0);
    CHECK(!lit_soc_hart_running(0, 0));
    CHECK_EQ(lit_soc_hart_pc(&soc, -1), 0);
    CHECK_EQ(lit_soc_hart_pc(&soc, LIT_N), 0);
    lit_soc_start_hart(0, 0, 4);
    lit_soc_stop_hart(0, 0);
    lit_soc_boot(0, 0);
    lit_soc_load(0, 0, 0, 0);
    lit_soc_load_words(0, 0, 0, 0);
    CHECK_EQ(lit_soc_run(0, 0), LIT_SOC_RUN_HALTED);
}

/* ------------------------------------------------------------------ */

static void put16le(uint8_t *p, size_t at, uint16_t v) {
    p[at + 0] = (uint8_t)v;
    p[at + 1] = (uint8_t)(v >> 8);
}

static void put32le(uint8_t *p, size_t at, uint32_t v) {
    for (int i = 0; i < 4; ++i)
        p[at + (size_t)i] = (uint8_t)(v >> (8 * i));
}

static void put64le(uint8_t *p, size_t at, uint64_t v) {
    for (int i = 0; i < 8; ++i)
        p[at + (size_t)i] = (uint8_t)(v >> (8 * i));
}

/* A minimal ET_EXEC image: one code segment at 0x1000 with 8 file bytes
 * and 0x20 memory bytes, one data segment at 0x2000 with 4 file bytes
 * and 0x10 memory bytes, entry at 0x2000. */
static void make_elf(uint8_t *img) {
    memset(img, 0, 0x120);
    img[0] = 0x7Fu;
    img[1] = 'E';
    img[2] = 'L';
    img[3] = 'F';
    img[4] = 2u;                            /* ELFCLASS64 */
    img[5] = 1u;                            /* ELFDATA2LSB */
    img[6] = 1u;                            /* EV_CURRENT */
    put16le(img, 16, 2u);                   /* ET_EXEC */
    put16le(img, 18, 183u);                 /* EM_AARCH64 */
    put32le(img, 20, 1u);
    put64le(img, 24, 0x2000);               /* e_entry */
    put64le(img, 32, 64);                   /* e_phoff */
    put16le(img, 52, 64);                   /* e_ehsize */
    put16le(img, 54, 56);                   /* e_phentsize */
    put16le(img, 56, 2);                    /* e_phnum */

    put32le(img, 64, 1u);                   /* PT_LOAD */
    put32le(img, 68, 5u);
    put64le(img, 72, 0x100);                /* p_offset */
    put64le(img, 80, 0x1000);               /* p_vaddr */
    put64le(img, 88, 0x1000);               /* p_paddr */
    put64le(img, 96, 8);                    /* p_filesz */
    put64le(img, 104, 0x20);                /* p_memsz */
    put64le(img, 112, 0x1000);              /* p_align */

    put32le(img, 120, 1u);                  /* second PT_LOAD */
    put32le(img, 124, 6u);
    put64le(img, 128, 0x110);
    put64le(img, 136, 0x2000);
    put64le(img, 144, 0x2000);
    put64le(img, 152, 4);
    put64le(img, 160, 0x10);
    put64le(img, 168, 0x1000);

    for (int i = 0; i < 8; ++i)
        img[0x100 + i] = (uint8_t)(0x11 + i);
    img[0x110] = 0xAAu;
    img[0x111] = 0xBBu;
    img[0x112] = 0xCCu;
    img[0x113] = 0xDDu;
}

static void test_elf_loader(void) {
    static uint8_t img[0x120];
    uint64_t entry = 0xDEADBEEFu;
    const uint64_t n = sizeof img;

    lit_soc_init(&soc);
    make_elf(img);
    for (int i = 0; i < 0x20; ++i)
        soc.ram[0x1000 + i] = 0xEEu;
    for (int i = 0; i < 0x10; ++i)
        soc.ram[0x2000 + i] = 0xEEu;
    soc.ram[0x1020] = 0x77u;
    soc.ram[0x2010] = 0x77u;
    soc.cpu.icache_valid = 1;

    CHECK(lit_soc_load_elf(&soc, img, n, &entry));
    CHECK_EQ(entry, 0x2000);
    CHECK_EQ(soc.cpu.icache_valid, 0);
    for (int i = 0; i < 8; ++i)
        CHECK_EQ(soc.ram[0x1000 + i], 0x11 + i);
    for (int i = 8; i < 0x20; ++i)
        CHECK_EQ(soc.ram[0x1000 + i], 0);
    CHECK_EQ(soc.ram[0x2000], 0xAA);
    CHECK_EQ(soc.ram[0x2003], 0xDD);
    for (int i = 4; i < 0x10; ++i)
        CHECK_EQ(soc.ram[0x2000 + i], 0);
    CHECK_EQ(soc.ram[0x1020], 0x77);        /* outside every segment */
    CHECK_EQ(soc.ram[0x2010], 0x77);
    CHECK(lit_soc_load_elf(&soc, img, n, 0)); /* entry_out is optional */

    CHECK(!lit_soc_load_elf(0, img, n, &entry));
    CHECK(!lit_soc_load_elf(&soc, 0, n, &entry));
    CHECK(!lit_soc_load_elf(&soc, img, 63, &entry));
    CHECK(!lit_soc_load_elf(&soc, img, 64, &entry));

    make_elf(img);
    img[0] = 0;
    CHECK(!lit_soc_load_elf(&soc, img, n, &entry));
    make_elf(img);
    img[4] = 1;
    CHECK(!lit_soc_load_elf(&soc, img, n, &entry));
    make_elf(img);
    img[5] = 2;
    CHECK(!lit_soc_load_elf(&soc, img, n, &entry));
    make_elf(img);
    img[6] = 0;
    CHECK(!lit_soc_load_elf(&soc, img, n, &entry));
    make_elf(img);
    put16le(img, 16, 1);                    /* ET_REL */
    CHECK(!lit_soc_load_elf(&soc, img, n, &entry));
    make_elf(img);
    put16le(img, 18, 62);                   /* EM_X86_64 */
    CHECK(!lit_soc_load_elf(&soc, img, n, &entry));
    make_elf(img);
    put32le(img, 20, 0);
    CHECK(!lit_soc_load_elf(&soc, img, n, &entry));
    make_elf(img);
    put16le(img, 52, 63);
    CHECK(!lit_soc_load_elf(&soc, img, n, &entry));
    make_elf(img);
    put16le(img, 54, 55);
    CHECK(!lit_soc_load_elf(&soc, img, n, &entry));
    make_elf(img);
    put64le(img, 32, 0x1000);               /* phdr table outside file */
    CHECK(!lit_soc_load_elf(&soc, img, n, &entry));
    make_elf(img);
    put16le(img, 56, 5);                    /* phdr table runs past the file */
    CHECK(!lit_soc_load_elf(&soc, img, n, &entry));
    make_elf(img);
    put64le(img, 104, 4);                   /* filesz > memsz */
    CHECK(!lit_soc_load_elf(&soc, img, n, &entry));
    make_elf(img);
    put64le(img, 72, 0x2000);               /* segment offset outside file */
    CHECK(!lit_soc_load_elf(&soc, img, n, &entry));
    make_elf(img);
    put64le(img, 96, 0x100);                /* segment runs past the file */
    CHECK(!lit_soc_load_elf(&soc, img, n, &entry));
    make_elf(img);
    put64le(img, 80, LIT_SOC_IMAGE_LIMIT);
    CHECK(!lit_soc_load_elf(&soc, img, n, &entry));
    make_elf(img);
    put64le(img, 80, LIT_SOC_IMAGE_LIMIT - 8);
    put64le(img, 104, 0x10);                /* memsz crosses the limit */
    CHECK(!lit_soc_load_elf(&soc, img, n, &entry));
    make_elf(img);
    put64le(img, 24, LIT_SOC_IMAGE_LIMIT);
    CHECK(!lit_soc_load_elf(&soc, img, n, &entry));
    make_elf(img);
    put64le(img, 24, 0x2001);               /* misaligned entry */
    CHECK(!lit_soc_load_elf(&soc, img, n, &entry));
    make_elf(img);
    put32le(img, 64, 2);                    /* PT_DYNAMIC */
    put32le(img, 120, 4);                   /* PT_NOTE: no PT_LOAD at all */
    CHECK(!lit_soc_load_elf(&soc, img, n, &entry));

    /* Non-PT_LOAD headers are allowed beside a PT_LOAD. */
    make_elf(img);
    put32le(img, 64, 4);
    CHECK(lit_soc_load_elf(&soc, img, n, &entry));

    /* A rejected image must not partially load. */
    make_elf(img);
    put64le(img, 136, LIT_SOC_IMAGE_LIMIT);
    soc.ram[0x1000] = 0xEEu;
    soc.ram[0x1001] = 0xEEu;
    CHECK(!lit_soc_load_elf(&soc, img, n, &entry));
    CHECK_EQ(soc.ram[0x1000], 0xEE);
    CHECK_EQ(soc.ram[0x1001], 0xEE);
}

/* ------------------------------------------------------------------ */
/* 64-bit address surface: sizes and the public PC/entry APIs.         */
/* ------------------------------------------------------------------ */

static void test_wide_addresses(void) {
    m_clear(&m);
    m_set_pc(&m, 0x100000000ull);
    CHECK_EQ(m_get_pc(&m), 0x100000000ull);

    m_clear(&m);
    m_vcpu_start(&m, 0x123456789ull);
    CHECK_EQ(m_get_pc(&m), 0x123456789ull);

    CHECK(lit_a64_adrp(0, 0x100000000ull, 0x100001000ull) != 0);
    CHECK(lit_a64_adrp(0, 0, 0x200000000ull) == 0);

    lit_soc_init(&soc);
    lit_soc_start_hart(&soc, 0, 0x100002000ull);
    CHECK_EQ(lit_soc_hart_entry(&soc, 0), 0x100002000ull);
    CHECK_EQ(lit_soc_hart_pc(&soc, 0), 0x100002000ull);
    /* Non-existent vCPUs do not alias vCPU 0. */
    lit_soc_start_hart(&soc, 5, 0x100003000ull);
    CHECK_EQ(lit_soc_hart_entry(&soc, 5), 0u);
    CHECK_EQ(lit_soc_hart_pc(&soc, 5), 0u);

    CHECK_EQ(sizeof(M), 127800u);
    CHECK_EQ(sizeof(LitSoc), 17486000u);
}

/* ------------------------------------------------------------------ */

int main(void) {
    printf("sizeof(M) = %zu bytes\n", sizeof(M));
    printf("checks begin\n");

    test_legacy_ring();
    test_legacy_program();
    test_fetch_window();
    test_load_store();
    test_negative_literal();
    test_load_store_reg_offset();
    test_sp();
    test_mmio();
    test_group_lanes();
    test_vcpu_control();
    test_cycle_split();
    test_wide_addresses();
    test_svc();
    test_data_abort();
    test_undef_and_ifetch();
    test_no_vector();
    test_soc_boot();
    test_soc_bus();
    test_soc_harts();
    test_soc_icache_invalidate();
    test_soc_null_and_bounds();
    test_elf_loader();

    printf("%d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
