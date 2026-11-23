/*
 * mmu_check — EL0/EL1 stage-1 MMU gate.
 *
 * Builds a three-level 4 KiB page table, enables SCTLR.M, executes and
 * accesses memory through virtual addresses, then enters EL0 and takes
 * a permission fault on a read-only user page.  The handler reads
 * ESR_EL1/FAR_EL1, so the test distinguishes translation from
 * permission failure and checks the lower-EL vector.
 */

#include "lit.h"

#include <stdio.h>
#include <string.h>

static uint8_t ram[1u << 18];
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

static int emit(uint32_t *code, int n, uint32_t word) {
    code[n] = word;
    return n + 1;
}

static int emit_mov(uint32_t *code, int n, int reg, uint64_t value) {
    return n + (int)lit_a64_mov_imm(1, reg, value, code + n, 8);
}

static uint64_t page_desc(uint64_t pa, uint64_t ap) {
    return (pa & ~0xFFFull) | 0x3ull | (1ull << 10) | (ap << 6);
}

static void build_tables(int user_ro) {
    uint64_t l1 = 0x8000;
    uint64_t l2 = 0x9000;
    uint64_t l3 = 0xA000;

    (void)m_mem_write(&m, l1, 8, 0x3ull | (l2 & 0xFFFFF000ull));
    (void)m_mem_write(&m, l2, 8, 0x3ull | (l3 & 0xFFFFF000ull));
    for (uint64_t i = 0; i < 0x40; ++i) {
        uint64_t ap = (user_ro && i == 0x21) ? 3ull : 1ull;
        (void)m_mem_write(&m, l3 + i * 8u,
                          8, page_desc(i * 0x1000u, ap));
    }
}

static void put_code(uint64_t addr, const uint32_t *code, int n) {
    for (int i = 0; i < n; ++i) {
        if (!m_mem_write(&m, addr + (uint64_t)i * 4u, 4, code[i])) {
            ++failures;
            printf("FAIL code write at 0x%llx\n",
                   (unsigned long long)(addr + (uint64_t)i * 4u));
        }
    }
}

static int setup_mmu(uint32_t *c, int n) {
    n = emit_mov(c, n, 5, 0x8000);       /* TTBR0 */
    n = emit(c, n, lit_a64_msr(5, LIT_SR_TTBR0_EL1));
    n = emit_mov(c, n, 6, 0x0000000200000019ull);  /* T0SZ=25, IPS=2 */
    n = emit(c, n, lit_a64_msr(6, LIT_SR_TCR_EL1));
    n = emit_mov(c, n, 7, 0);
    n = emit(c, n, lit_a64_msr(7, LIT_SR_MAIR_EL1));
    n = emit_mov(c, n, 8, 1);            /* SCTLR.M */
    n = emit(c, n, lit_a64_msr(8, LIT_SR_SCTLR_EL1));
    n = emit(c, n, 0xD5033FDFu);         /* ISB */
    return n;
}

int main(void) {
    uint32_t code[64];
    uint64_t value = 0;
    int n;

    printf("mmu_check: stage-1 translation + EL0 permission fault\n");
    m_clear(&m);
    m_attach_memory(&m, ram, sizeof ram, 0, 0, 0);
    build_tables(0);
    (void)m_mem_write(&m, 0x20000, 8, 0x1234);
    m_set_sp(&m, 0, 0x7000);

    n = 0;
    n = setup_mmu(code, n);
    n = emit_mov(code, n, 5, 0x20000);
    n = emit(code, n, lit_a64_movz(1, 6, 0x1234, 0));
    n = emit(code, n, lit_a64_str_imm(3, 6, 5, 0));
    n = emit(code, n, lit_a64_ldr_imm(3, 7, 5, 0));
    n = emit(code, n, lit_a64_hlt(0));
    put_code(0x1000, code, n);
    m_set_pc(&m, 0x1000);
    for (int i = 0; i < 40 && !m_done(&m); ++i)
        m_step(&m);
    ck(m_done(&m), "MMU program halted", m_done(&m), 1);
    ck(m_get_reg(&m, 0, 7) == 0x1234, "load through VA",
       m_get_reg(&m, 0, 7), 0x1234);
    ck(m_mem_read(&m, 0x20000, 8, &value) == 1 && value == 0x1234,
       "store through VA", value, 0x1234);
    ck(m_get_esr(&m) == 0, "no fault on valid page", m_get_esr(&m), 0);
    /* Permission failure from EL0: 0x21000 is user-readable but
     * read-only, so the STR must fault with EC 0x24 and DFSC 0x0F. */
    m_clear(&m);
    m_attach_memory(&m, ram, sizeof ram, 0, 0, 0);
    build_tables(1);
    (void)m_mem_write(&m, 0x20000, 8, 0xAAAA);
    (void)m_mem_write(&m, 0x21000, 8, 0xBBBB);
    m_set_vbar(&m, 0x4000);
    m_set_sp(&m, 0, 0x7000);

    n = 0;
    n = setup_mmu(code, n);
    n = emit_mov(code, n, 5, 0x7000);
    n = emit(code, n, lit_a64_msr(5, LIT_SR_SP_EL0));
    n = emit(code, n, lit_a64_movz(1, 6, 0, 0));
    n = emit(code, n, lit_a64_msr(6, LIT_SR_SPSR_EL1));
    n = emit_mov(code, n, 7, 0x3000);
    n = emit(code, n, lit_a64_msr(7, LIT_SR_ELR_EL1));
    n = emit(code, n, lit_a64_eret());
    put_code(0x1000, code, n);

    n = 0;
    n = emit_mov(code, n, 5, 0x20000);
    n = emit(code, n, lit_a64_ldr_imm(3, 4, 5, 0));
    n = emit_mov(code, n, 5, 0x21000);
    n = emit(code, n, lit_a64_ldr_imm(3, 6, 5, 0));
    n = emit(code, n, lit_a64_movz(1, 7, 0x55, 0));
    n = emit(code, n, lit_a64_str_imm(3, 7, 5, 0));
    n = emit(code, n, lit_a64_hlt(0));
    put_code(0x3000, code, n);

    n = 0;
    n = emit(code, n, lit_a64_mrs(10, LIT_SR_ESR_EL1));
    n = emit(code, n, lit_a64_mrs(11, LIT_SR_FAR_EL1));
    n = emit(code, n, lit_a64_hlt(0));
    put_code(0x4400, code, n);

    m_set_pc(&m, 0x1000);
    for (int i = 0; i < 80 && !m_done(&m); ++i)
        m_step(&m);

    ck(m_done(&m), "EL0 fault handler halted", m_done(&m), 1);
    ck(m_get_reg(&m, 0, 4) == 0xAAAA, "EL0 read allowed",
       m_get_reg(&m, 0, 4), 0xAAAA);
    ck(m_get_reg(&m, 0, 6) == 0xBBBB, "EL0 read-only page readable",
       m_get_reg(&m, 0, 6), 0xBBBB);
    ck((m_get_esr(&m) >> 26) == 0x24u, "lower-EL data abort EC",
       m_get_esr(&m) >> 26, 0x24);
    ck((m_get_esr(&m) & 0x3Fu) == 0x0Fu, "permission fault FSC",
       m_get_esr(&m) & 0x3Fu, 0x0F);
    ck((m_get_esr(&m) & 0x40u) != 0, "fault is a write",
       m_get_esr(&m) & 0x40u, 0x40);
    ck(m_get_far(&m) == 0x21000, "FAR is the faulting VA",
       m_get_far(&m), 0x21000);
    ck(m_get_reg(&m, 0, 10) == m_get_esr(&m), "handler read ESR",
       m_get_reg(&m, 0, 10), m_get_esr(&m));
    ck(m_get_reg(&m, 0, 11) == 0x21000, "handler read FAR",
       m_get_reg(&m, 0, 11), 0x21000);


    /* TTBR1: a high kernel VA selects the upper translation table. */
    m_clear(&m);
    m_attach_memory(&m, ram, sizeof ram, 0, 0, 0);
    build_tables(0);
    (void)m_mem_write(&m, 0xB000, 8, 0x3ull | 0x9000ull);
    (void)m_mem_write(&m, 0x20000, 8, 0xCAFE);
    m_set_sp(&m, 0, 0x7000);
    n = 0;
    n = setup_mmu(code, n);
    n = emit_mov(code, n, 5, 0xB000);
    n = emit(code, n, lit_a64_msr(5, LIT_SR_TTBR1_EL1));
    n = emit_mov(code, n, 6, 0x0000000200190019ull);
    n = emit(code, n, lit_a64_msr(6, LIT_SR_TCR_EL1));
    n = emit_mov(code, n, 5, 0xFFFFFF8000020000ull);
    n = emit(code, n, lit_a64_ldr_imm(3, 7, 5, 0));
    n = emit(code, n, lit_a64_hlt(0));
    put_code(0x1000, code, n);
    m_set_pc(&m, 0x1000);
    for (int i = 0; i < 60 && !m_done(&m); ++i)
        m_step(&m);
    ck(m_done(&m), "TTBR1 program halted", m_done(&m), 1);
    ck(m_get_reg(&m, 0, 7) == 0xCAFE, "TTBR1 high VA load",
       m_get_reg(&m, 0, 7), 0xCAFE);
    ck(m_get_esr(&m) == 0, "TTBR1 no fault", m_get_esr(&m), 0);

    /* Translation fault: an invalid L3 entry. */
    m_clear(&m);
    m_attach_memory(&m, ram, sizeof ram, 0, 0, 0);
    build_tables(0);
    (void)m_mem_write(&m, 0xA000 + 0x22 * 8, 8, 0);
    m_set_vbar(&m, 0x4000);
    (void)m_mem_write(&m, 0x4200, 4, lit_a64_mrs(10, LIT_SR_ESR_EL1));
    (void)m_mem_write(&m, 0x4204, 4, lit_a64_mrs(11, LIT_SR_FAR_EL1));
    (void)m_mem_write(&m, 0x4208, 4, lit_a64_hlt(0));
    m_set_sp(&m, 0, 0x7000);
    n = 0;
    n = setup_mmu(code, n);
    n = emit_mov(code, n, 5, 0x22000);
    n = emit(code, n, lit_a64_ldr_imm(3, 7, 5, 0));
    n = emit(code, n, lit_a64_hlt(0));
    put_code(0x1000, code, n);
    m_set_pc(&m, 0x1000);
    for (int i = 0; i < 60 && !m_done(&m); ++i)
        m_step(&m);
    ck(m_done(&m), "translation fault handler halted", m_done(&m), 1);
    ck((m_get_esr(&m) >> 26) == 0x25u, "same-EL data abort EC",
       m_get_esr(&m) >> 26, 0x25);
    ck((m_get_esr(&m) & 0x3Fu) == 0x05u, "translation fault FSC",
       m_get_esr(&m) & 0x3Fu, 0x05);
    ck(m_get_far(&m) == 0x22000, "translation FAR",
       m_get_far(&m), 0x22000);
    ck(m_get_reg(&m, 0, 10) == m_get_esr(&m), "translation handler ESR",
       m_get_reg(&m, 0, 10), m_get_esr(&m));

    /* UXN: EL0 cannot execute a user page marked UXN. */
    m_clear(&m);
    m_attach_memory(&m, ram, sizeof ram, 0, 0, 0);
    build_tables(0);
    (void)m_mem_write(&m, 0xA000 + 0x23 * 8, 8,
                      page_desc(0x23000, 1) | (1ull << 54));
    m_set_vbar(&m, 0x4000);
    (void)m_mem_write(&m, 0x4400, 4, lit_a64_mrs(10, LIT_SR_ESR_EL1));
    (void)m_mem_write(&m, 0x4404, 4, lit_a64_mrs(11, LIT_SR_ELR_EL1));
    (void)m_mem_write(&m, 0x4408, 4, lit_a64_hlt(0));
    m_set_sp(&m, 0, 0x7000);
    n = 0;
    n = setup_mmu(code, n);
    n = emit_mov(code, n, 5, 0x7000);
    n = emit(code, n, lit_a64_msr(5, LIT_SR_SP_EL0));
    n = emit(code, n, lit_a64_movz(1, 6, 0, 0));
    n = emit(code, n, lit_a64_msr(6, LIT_SR_SPSR_EL1));
    n = emit_mov(code, n, 7, 0x23000);
    n = emit(code, n, lit_a64_msr(7, LIT_SR_ELR_EL1));
    n = emit(code, n, lit_a64_eret());
    put_code(0x1000, code, n);
    m_set_pc(&m, 0x1000);
    for (int i = 0; i < 60 && !m_done(&m); ++i)
        m_step(&m);
    ck(m_done(&m), "UXN handler halted", m_done(&m), 1);
    ck((m_get_esr(&m) >> 26) == 0x20u, "lower-EL instruction abort EC",
       m_get_esr(&m) >> 26, 0x20);
    ck((m_get_esr(&m) & 0x3Fu) == 0x0Fu, "UXN permission FSC",
       m_get_esr(&m) & 0x3Fu, 0x0F);
    ck(m_get_elr(&m) == 0x23000, "UXN ELR",
       m_get_elr(&m), 0x23000);
    ck(m_get_reg(&m, 0, 11) == 0x23000, "UXN handler ELR",
       m_get_reg(&m, 0, 11), 0x23000);

    printf("%d checks, %d failures\n", checks, failures);
    printf("MMU status: %s\n", failures == 0 ? "MET" : "NOT MET");
    return failures == 0 ? 0 : 1;
}
