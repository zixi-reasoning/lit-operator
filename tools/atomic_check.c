/* atomic_check.c - M3 LSE atomic memory-operation gate.
 *
 * One instruction is issued to the whole robot group.  The lanes run in
 * fixed order 0..127, so 128 same-address atomics are serialized and the
 * last lane's update is the one left in memory.  Rt receives the value
 * each lane observed before its own update (the usual LDADD/SWP return).
 */

#include "lit.h"

#include <stdio.h>
#include <string.h>

#define CODE 0x2000u
#define DATA 0x3000u

static uint8_t ram[0x4000] __attribute__((aligned(4096)));
static M m;
static int checks;
static int failures;

static void ck(int cond, const char *what) {
    ++checks;
    if (!cond) {
        ++failures;
        printf("FAIL: %s\n", what);
    }
}

/* LSE atomic encoding: size 0=8/1=16/2=32/3=64, op 0..8, rs/rn/rt. */
static uint32_t lse(int size, int op, int rs, int rn, int rt) {
    return 0x38200000u
         | ((uint32_t)size << 30)
         | ((uint32_t)(rs & 31) << 16)
         | ((uint32_t)(op & 15) << 12)
         | ((uint32_t)(rn & 31) << 5)
         | ((uint32_t)rt & 31);
}

static uint64_t rdmem(uint64_t addr, int size) {
    uint64_t v = 0;

    ck(m_mem_read(&m, addr, size, &v) == 1, "read test memory");
    return v;
}

static void wrinsn(uint32_t insn) {
    ck(m_mem_write(&m, CODE, 4, insn) == 1, "write instruction");
}

static void start(uint64_t addr, uint64_t src) {
    m_clear(&m);
    memset(ram, 0, sizeof ram);
    ck(m_attach_memory(&m, ram, sizeof ram, 0, 0, 0) == 1, "attach RAM");
    for (int lane = 0; lane < LIT_N; ++lane) {
        m.x[lane][4] = src;              /* Rs */
        m.x[lane][5] = addr;             /* Rn */
        m.x[lane][6] = 0;                /* Rt */
        m.x[lane][7] = 0;                /* second Rt */
    }
    m_set_pc(&m, CODE);
}

static void test_ldadd64(void) {
    start(DATA, 1);
    wrinsn(lse(3, 0, 4, 5, 6));          /* ldadd x4, x6, [x5] */
    m_step(&m);
    ck(rdmem(DATA, 8) == 128, "ldadd64 memory = 128");
    ck(m.x[0][6] == 0, "ldadd64 lane0 returns 0");
    ck(m.x[LIT_N - 1][6] == 127, "ldadd64 lane127 returns 127");
}

static void test_ldadd32_wrap(void) {
    start(DATA, 1);
    ck(m_mem_write(&m, DATA, 4, 0xFFFFFFFFu) == 1, "seed 32-bit memory");
    wrinsn(lse(2, 0, 4, 5, 6));
    m_step(&m);
    ck(rdmem(DATA, 4) == 0x7Fu, "ldadd32 wraps to 0x7f");
    ck(m.x[0][6] == 0xFFFFFFFFull, "ldadd32 lane0 old value");
    ck(m.x[LIT_N - 1][6] == 126, "ldadd32 lane127 old value");
}

static void test_ldclr(void) {
    start(DATA, 0x0F);
    ck(m_mem_write(&m, DATA, 4, 0xFF) == 1, "seed ldclr");
    wrinsn(lse(2, 1, 4, 5, 6));
    m_step(&m);
    ck(rdmem(DATA, 4) == 0xF0, "ldclr clears bits");
    ck(m.x[0][6] == 0xFF, "ldclr returns old");
}

static void test_ldeor(void) {
    start(DATA, 0x0F);
    wrinsn(lse(2, 2, 4, 5, 6));
    m_step(&m);
    ck(rdmem(DATA, 4) == 0, "ldeor toggles 128 times");
    ck(m.x[0][6] == 0, "ldeor lane0 old");
    ck(m.x[1][6] == 0x0F, "ldeor lane1 old");
}

static void test_ldset(void) {
    start(DATA, 0x80);
    wrinsn(lse(2, 3, 4, 5, 6));
    m_step(&m);
    ck(rdmem(DATA, 4) == 0x80, "ldset sets bit");
}

static void test_signed_minmax(void) {
    start(DATA, 1);
    ck(m_mem_write(&m, DATA, 4, 0xFFFFFFFFu) == 1, "seed signed");
    wrinsn(lse(2, 4, 4, 5, 6));          /* ldsmax */
    m_step(&m);
    ck(rdmem(DATA, 4) == 1, "ldsmax signed");
    ck(m.x[0][6] == 0xFFFFFFFFull, "ldsmax lane0 saw -1");

    start(DATA, 1);
    ck(m_mem_write(&m, DATA, 4, 0xFFFFFFFFu) == 1, "seed signed min");
    wrinsn(lse(2, 5, 4, 5, 6));          /* ldsmin */
    m_step(&m);
    ck(rdmem(DATA, 4) == 0xFFFFFFFFu, "ldsmin keeps -1");
}

static void test_unsigned_minmax(void) {
    start(DATA, 1);
    wrinsn(lse(2, 6, 4, 5, 6));          /* ldumax */
    m_step(&m);
    ck(rdmem(DATA, 4) == 1, "ldumax unsigned");

    start(DATA, 1);
    ck(m_mem_write(&m, DATA, 4, 0xFFFFFFFFu) == 1, "seed unsigned min");
    wrinsn(lse(2, 7, 4, 5, 6));          /* ldumin */
    m_step(&m);
    ck(rdmem(DATA, 4) == 1, "ldumin unsigned");
}

static void test_swap(void) {
    start(DATA, 0x9ABCDEF0u);
    ck(m_mem_write(&m, DATA, 4, 0x12345678u) == 1, "seed swap");
    wrinsn(lse(2, 8, 4, 5, 7));          /* swp w4, w7, [x5] */
    m_step(&m);
    ck(rdmem(DATA, 4) == 0x9ABCDEF0u, "swap writes source");
    ck(m.x[0][7] == 0x12345678u, "swap lane0 returns old");
    ck(m.x[1][7] == 0x9ABCDEF0u, "swap lane1 returns previous");
}

static void test_small_widths(void) {
    start(DATA, 1);
    ck(m_mem_write(&m, DATA, 2, 0xFFFEu) == 1, "seed 16-bit");
    wrinsn(lse(1, 0, 4, 5, 6));          /* ldaddh */
    m_step(&m);
    ck(rdmem(DATA, 2) == 0x007Eu, "ldaddh wraps");
    ck(m.x[0][6] == 0xFFFEu, "ldaddh returns zero-extended old");
    ck(m.x[LIT_N - 1][6] == 0x007Du, "ldaddh lane127 old");

    start(DATA, 1);
    ck(m_mem_write(&m, DATA, 1, 0xFEu) == 1, "seed 8-bit");
    wrinsn(lse(0, 0, 4, 5, 6));          /* ldaddb */
    m_step(&m);
    ck(rdmem(DATA, 1) == 0x7Eu, "ldaddb wraps");
    ck(m.x[0][6] == 0xFEu, "ldaddb returns old");
}

static void test_fault(void) {
    start(0x10000u, 1);                  /* outside the 16 KiB RAM */
    wrinsn(lse(3, 0, 4, 5, 6));
    m_step(&m);
    ck(m.halted == 1, "atomic fault halts without a vector");
}

int main(void) {
    printf("atomic_check: M3 LSE atomic memory operations\n");

    test_ldadd64();
    test_ldadd32_wrap();
    test_ldclr();
    test_ldeor();
    test_ldset();
    test_signed_minmax();
    test_unsigned_minmax();
    test_swap();
    test_small_widths();
    test_fault();

    printf("%d checks, %d failures\n", checks, failures);
    printf("M3 atomics status: %s\n", failures == 0 ? "MET" : "NOT MET");
    return failures == 0 ? 0 : 1;
}
