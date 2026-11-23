/*
 * el0_check — EL0/EL1 transition gate.
 *
 * EL1 executes ERET to EL0, EL0 reads CurrentEL and SP_EL0, issues SVC,
 * and the lower-EL synchronous vector (VBAR_EL1 + 0x400) returns to
 * EL1 with ERET.  This is the privilege foundation Linux needs before
 * the MMU can be enabled.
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

int main(void) {
    uint64_t mainpc = 0x1000;
    uint64_t userpc = 0x2000;
    uint64_t vec = 0x4000;
    uint64_t svcvec = vec + 0x400;
    int i;

    printf("el0_check: EL0/EL1 SVC/ERET acceptance\n");
    m_clear(&m);
    m_attach_memory(&m, ram, sizeof ram, 0, 0, 0);
    m_set_vbar(&m, vec);
    m_set_sp(&m, 0, 0x9000);             /* SP_EL1 */

    i = 0;
    put(mainpc + (uint64_t)(i++) * 4, lit_a64_movz(1, 5, 0x8000, 0));
    put(mainpc + (uint64_t)(i++) * 4, lit_a64_msr(5, LIT_SR_SP_EL0));
    put(mainpc + (uint64_t)(i++) * 4, lit_a64_movz(1, 6, 0, 0));
    put(mainpc + (uint64_t)(i++) * 4, lit_a64_msr(6, LIT_SR_SPSR_EL1));
    put(mainpc + (uint64_t)(i++) * 4, lit_a64_movz(1, 7, 0x2000, 0));
    put(mainpc + (uint64_t)(i++) * 4, lit_a64_msr(7, LIT_SR_ELR_EL1));
    put(mainpc + (uint64_t)(i++) * 4, lit_a64_eret());

    i = 0;
    put(userpc + (uint64_t)(i++) * 4, lit_a64_add_imm(1, 5, 31, 0, 0));
    put(userpc + (uint64_t)(i++) * 4,
        lit_a64_mrs(4, LIT_SR_CURRENTEL));
    put(userpc + (uint64_t)(i++) * 4, lit_a64_svc(0x42));
    put(userpc + (uint64_t)(i++) * 4, lit_a64_movz(1, 20, 1, 0));
    put(userpc + (uint64_t)(i++) * 4, lit_a64_hlt(0));

    i = 0;
    put(svcvec + (uint64_t)(i++) * 4,
        lit_a64_mrs(10, LIT_SR_ESR_EL1));
    put(svcvec + (uint64_t)(i++) * 4,
        lit_a64_mrs(11, LIT_SR_ELR_EL1));
    put(svcvec + (uint64_t)(i++) * 4,
        lit_a64_mrs(12, LIT_SR_SPSR_EL1));
    put(svcvec + (uint64_t)(i++) * 4,
        lit_a64_mrs(13, LIT_SR_CURRENTEL));
    put(svcvec + (uint64_t)(i++) * 4, lit_a64_movz(1, 14, 5, 0));
    put(svcvec + (uint64_t)(i++) * 4,
        lit_a64_msr(14, LIT_SR_SPSR_EL1));
    put(svcvec + (uint64_t)(i++) * 4, lit_a64_eret());

    m_set_pc(&m, mainpc);
    for (int n = 0; n < 40 && !m_done(&m); ++n)
        m_step(&m);

    ck(m_done(&m), "program halted", m_done(&m), 1);
    ck(m_get_reg(&m, 0, 5) == 0x8000, "EL0 used SP_EL0",
       m_get_reg(&m, 0, 5), 0x8000);
    ck(m_get_reg(&m, 0, 4) == 0, "CurrentEL at EL0",
       m_get_reg(&m, 0, 4), 0);
    ck((m_get_reg(&m, 0, 10) >> 26) == 0x15u, "ESR EC SVC",
       m_get_reg(&m, 0, 10) >> 26, 0x15);
    ck((m_get_reg(&m, 0, 10) & 0xFFFFu) == 0x42u,
       "ESR SVC immediate", m_get_reg(&m, 0, 10) & 0xFFFFu, 0x42);
    ck(m_get_reg(&m, 0, 11) == 0x200c, "ELR after SVC",
       m_get_reg(&m, 0, 11), 0x200c);
    ck((m_get_reg(&m, 0, 12) & 0xFu) == 0, "SPSR saved EL0",
       m_get_reg(&m, 0, 12) & 0xFu, 0);
    ck(m_get_reg(&m, 0, 13) == 4, "CurrentEL at handler",
       m_get_reg(&m, 0, 13), 4);
    ck(m_get_reg(&m, 0, 20) == 1, "ERET resumed EL0",
       m_get_reg(&m, 0, 20), 1);
    ck(m_get_elr(&m) == 0x200c, "scalar ELR_EL1",
       m_get_elr(&m), 0x200c);
    ck(m_get_esr(&m) == (0x15ull << 26 | 1ull << 25 | 0x42ull),
       "scalar ESR_EL1", m_get_esr(&m),
       0x15ull << 26 | 1ull << 25 | 0x42ull);

    printf("%d checks, %d failures\n", checks, failures);
    printf("EL0 status: %s\n", failures == 0 ? "MET" : "NOT MET");
    return failures == 0 ? 0 : 1;
}
