/*
 * excl_check — M3 CAS and LL/SC gate.
 *
 * The LSE arithmetic family is covered by atomic_check.  This check
 * covers the other two shapes a real kernel uses: compare-and-swap and
 * the load/store-exclusive pair with a per-lane monitor.  Same-address
 * accesses are serialized lane 0..127, so the first lane wins and later
 * lanes see the updated memory.
 */

#include "lit.h"

#include <stdio.h>

static uint8_t ram[1u << 16];
static M m;
static int checks;
static int failures;

static void ck(int cond, const char *what, unsigned long long got,
               unsigned long long want) {
    ++checks;
    if (!cond) {
        ++failures;
        printf("FAIL %s: got 0x%llx, want 0x%llx\n", what, got, want);
    }
}

static void put(uint64_t addr, uint32_t word) {
    if (!m_mem_write(&m, addr, 4, word)) {
        ++failures;
        printf("FAIL instruction write at 0x%llx\n",
               (unsigned long long)addr);
    }
}

static uint64_t mem(uint64_t addr, int size) {
    uint64_t value = 0;

    (void)m_mem_read(&m, addr, size, &value);
    return value;
}

static void step_at(uint32_t word) {
    put(0x1000, word);
    m_set_pc(&m, 0x1000);
    m_step(&m);
}

int main(void) {
    uint64_t addr = 0x8000;
    uint64_t addr2 = 0x8100;

    printf("excl_check: M3 CAS + LL/SC acceptance\n");
    m_clear(&m);
    m_attach_memory(&m, ram, sizeof ram, 0, 0, 0);

    /* CAS hit: memory old -> new, and Rs receives the old value. */
    (void)m_mem_write(&m, addr, 4, 0x11111111u);
    for (int l = 0; l < LIT_N; ++l) {
        m_set_reg(&m, l, 5, addr);
        m_set_reg(&m, l, 6, 0x11111111u);
        m_set_reg(&m, l, 7, 0x22222222u);
    }
    step_at(lit_a64_cas(2, 6, 7, 5));
    ck(mem(addr, 4) == 0x22222222u, "CAS stores new", mem(addr, 4),
       0x22222222u);
    ck(m_get_reg(&m, 0, 6) == 0x11111111u, "CAS lane 0 old",
       m_get_reg(&m, 0, 6), 0x11111111u);
    ck(m_get_reg(&m, 127, 6) == 0x22222222u, "CAS lane 127 sees new",
       m_get_reg(&m, 127, 6), 0x22222222u);

    /* CAS miss leaves memory untouched but still returns the old word. */
    for (int l = 0; l < LIT_N; ++l) {
        m_set_reg(&m, l, 5, addr);
        m_set_reg(&m, l, 6, 0x99999999u);
        m_set_reg(&m, l, 7, 0x33333333u);
    }
    step_at(lit_a64_cas(2, 6, 7, 5));
    ck(mem(addr, 4) == 0x22222222u, "CAS miss keeps memory",
       mem(addr, 4), 0x22222222u);
    ck(m_get_reg(&m, 0, 6) == 0x22222222u, "CAS miss returns old",
       m_get_reg(&m, 0, 6), 0x22222222u);

    /* 64-bit CAS. */
    (void)m_mem_write(&m, addr2, 8, 0x0102030405060708ull);
    for (int l = 0; l < LIT_N; ++l) {
        m_set_reg(&m, l, 5, addr2);
        m_set_reg(&m, l, 6, 0x0102030405060708ull);
        m_set_reg(&m, l, 7, 0x1112131415161718ull);
    }
    step_at(lit_a64_cas(3, 6, 7, 5));
    ck(mem(addr2, 8) == 0x1112131415161718ull, "CAS X stores",
       mem(addr2, 8), 0x1112131415161718ull);
    ck(m_get_reg(&m, 0, 6) == 0x0102030405060708ull, "CAS X old",
       m_get_reg(&m, 0, 6), 0x0102030405060708ull);

    /* LDXR opens the monitor; STXR consumes it and reports success. */
    (void)m_mem_write(&m, addr, 4, 0xAAAA5555u);
    for (int l = 0; l < LIT_N; ++l) {
        m_set_reg(&m, l, 5, addr);
        m_set_reg(&m, l, 9, 0x12345678u);
    }
    step_at(lit_a64_ldxr(2, 4, 5));
    ck(m_get_reg(&m, 0, 4) == 0xAAAA5555u, "LDXR loads",
       m_get_reg(&m, 0, 4), 0xAAAA5555u);
    step_at(lit_a64_stxr(2, 8, 9, 5));
    ck(m_get_reg(&m, 0, 8) == 0, "STXR lane 0 succeeds",
       m_get_reg(&m, 0, 8), 0);
    ck(m_get_reg(&m, 1, 8) == 1, "STXR lane 1 fails",
       m_get_reg(&m, 1, 8), 1);
    ck(mem(addr, 4) == 0x12345678u, "STXR stored once",
       mem(addr, 4), 0x12345678u);

    /* A second STXR without a new LDXR must fail. */
    step_at(lit_a64_stxr(2, 8, 9, 5));
    ck(m_get_reg(&m, 0, 8) == 1, "STXR without monitor fails",
       m_get_reg(&m, 0, 8), 1);

    /* A normal store between LDXR and STXR invalidates the monitor. */
    step_at(lit_a64_ldxr(2, 4, 5));
    step_at(lit_a64_str_imm(2, 9, 5, 0));
    step_at(lit_a64_stxr(2, 8, 9, 5));
    ck(m_get_reg(&m, 0, 8) == 1, "store clears monitor",
       m_get_reg(&m, 0, 8), 1);

    /* Acquire/release spellings use the same monitor path. */
    step_at(lit_a64_ldaxr(2, 4, 5));
    step_at(lit_a64_stlxr(2, 8, 9, 5));
    ck(m_get_reg(&m, 0, 8) == 0, "LDAXR/STLXR succeeds",
       m_get_reg(&m, 0, 8), 0);

    /* 64-bit LL/SC. */
    (void)m_mem_write(&m, addr2, 8, 0xDEADBEEFCAFEBABEull);
    for (int l = 0; l < LIT_N; ++l) {
        m_set_reg(&m, l, 5, addr2);
        m_set_reg(&m, l, 9, 0x0011223344556677ull);
    }
    step_at(lit_a64_ldxr(3, 4, 5));
    ck(m_get_reg(&m, 0, 4) == 0xDEADBEEFCAFEBABEull, "LDXR X loads",
       m_get_reg(&m, 0, 4), 0xDEADBEEFCAFEBABEull);
    step_at(lit_a64_stxr(3, 8, 9, 5));
    ck(m_get_reg(&m, 0, 8) == 0, "STXR X succeeds",
       m_get_reg(&m, 0, 8), 0);
    ck(mem(addr2, 8) == 0x0011223344556677ull, "STXR X stores",
       mem(addr2, 8), 0x0011223344556677ull);

    printf("%d checks, %d failures\n", checks, failures);
    printf("M3 CAS/LL-SC status: %s\n", failures == 0 ? "MET" : "NOT MET");
    return failures == 0 ? 0 : 1;
}
