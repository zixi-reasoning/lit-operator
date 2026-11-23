/*
 * timer_check — M1 architected generic timer and WFE/SEV gate.
 *
 * This checks the ARMv8-A EL1 timer system registers, not the board's
 * MMIO timer page: CNTFRQ/CNTPCT/CNTVCT, physical and virtual compare
 * and TVAL forms, ISTATUS, and the level IRQ the timer contributes to
 * one vCPU.  It also checks that WFE parks and wakes on SEV or an
 * external event instead of being a NOP.
 *
 * The programs are real A64 words loaded into attached RAM.  The host
 * plays the board: it calls m_timer_tick() with the current count and
 * drives whole machine cycles.
 */

#include "lit.h"

#include <stdio.h>
#include <string.h>

static int checks;
static int failures;

static void check(int cond, const char *what, unsigned long long got,
                  unsigned long long want) {
    ++checks;
    if (!cond) {
        ++failures;
        printf("FAIL %s: got 0x%llx, want 0x%llx\n", what, got, want);
    }
}

static void put(M *m, uint64_t addr, uint32_t word) {
    if (!m_mem_write(m, addr, 4, word)) {
        printf("FAIL cannot write instruction at 0x%llx\n",
               (unsigned long long)addr);
        ++failures;
    }
}

static void timer_tick(M *m, uint64_t count) {
    m_timer_tick(m, count);
    m_set_irq(m, m_timer_level(m));
}

static void run_steps(M *m, uint64_t timer, int n) {
    for (int i = 0; i < n && !m_done(m); ++i) {
        timer_tick(m, timer);
        m_step(m);
    }
}

int main(void) {
    static uint8_t ram[1u << 16];
    static M m;
    uint64_t base = 0x1000;
    uint64_t vec = 0x2000;
    uint64_t irq = vec + 0x280;
    int i;

    printf("timer_check: M1 architected generic timer + WFE/SEV\n");
    printf("sizeof(M) = %zu bytes\n", sizeof(M));
    check(sizeof(M) == 127800, "sizeof(M)", sizeof(M), 127800);

    m_clear(&m);
    m_attach_memory(&m, ram, sizeof ram, 0, 0, 0);
    m_set_vbar(&m, vec);
    timer_tick(&m, 0);

    /* Main: read the counter, arm CVAL at +100, enable, and park in WFI.
     * The IRQ handler records the CTL word (ENABLE|ISTATUS), disables the
     * timer, and returns to the instruction after WFI. */
    i = 0;
    put(&m, base + (uint64_t)(i++) * 4,
        lit_a64_mrs(4, LIT_SR_CNTFRQ_EL0));
    put(&m, base + (uint64_t)(i++) * 4,
        lit_a64_mrs(5, LIT_SR_CNTPCT_EL0));
    put(&m, base + (uint64_t)(i++) * 4,
        lit_a64_add_imm(1, 5, 5, 100, 0));
    put(&m, base + (uint64_t)(i++) * 4,
        lit_a64_msr(5, LIT_SR_CNTP_CVAL_EL0));
    put(&m, base + (uint64_t)(i++) * 4,
        lit_a64_movz(1, 6, 1, 0));
    put(&m, base + (uint64_t)(i++) * 4,
        lit_a64_msr(6, LIT_SR_CNTP_CTL_EL0));
    put(&m, base + (uint64_t)(i++) * 4, lit_a64_wfi());
    put(&m, base + (uint64_t)(i++) * 4,
        lit_a64_movz(1, 22, 1, 0));          /* resumed after ERET */
    put(&m, base + (uint64_t)(i++) * 4, lit_a64_hlt(0));

    i = 0;
    put(&m, irq + (uint64_t)(i++) * 4, lit_a64_movz(1, 20, 1, 0));
    put(&m, irq + (uint64_t)(i++) * 4,
        lit_a64_mrs(23, LIT_SR_CNTP_CTL_EL0));
    put(&m, irq + (uint64_t)(i++) * 4, lit_a64_movz(1, 21, 0, 0));
    put(&m, irq + (uint64_t)(i++) * 4,
        lit_a64_msr(21, LIT_SR_CNTP_CTL_EL0));
    put(&m, irq + (uint64_t)(i++) * 4, lit_a64_eret());

    m_set_pc(&m, base);
    m_set_sp(&m, 0, 0x8000);
    run_steps(&m, 0, 1);
    check(m_get_reg(&m, 0, 4) == 1000000ull, "CNTFRQ_EL0",
          m_get_reg(&m, 0, 4), 1000000ull);
    check(!m_timer_level(&m), "timer idle before CVAL", 0, 0);

    run_steps(&m, 0, 10);                    /* execute through WFI */
    check(m_wfx_waiting(&m), "WFI parked", m_wfx_waiting(&m), 1);
    check(!m_timer_level(&m), "timer not expired at 0", 0, 0);

    timer_tick(&m, 100);
    check(m_timer_level(&m), "timer level at CVAL", m_timer_level(&m), 1);
    check(m_irq_pending(&m), "m_irq_pending sees timer", 1, 1);
    m_step(&m);                              /* take IRQ */
    check(!m_wfx_waiting(&m), "WFI duty ends on IRQ", 0, 1);
    m_step(&m);                              /* first handler word */
    check(m_get_reg(&m, 0, 20) == 1, "IRQ handler ran",
          m_get_reg(&m, 0, 20), 1);
    run_steps(&m, 100, 10);
    check((m_get_reg(&m, 0, 23) & 5u) == 5u, "CTL ENABLE|ISTATUS",
          m_get_reg(&m, 0, 23), 5);
    check(m_get_esr(&m) == 0, "async IRQ leaves ESR", m_get_esr(&m), 0);
    check(m_get_elr(&m) == base + 7u * 4u, "ELR resumes after WFI",
          m_get_elr(&m), base + 7u * 4u);
    check(!m_timer_level(&m), "handler disabled timer", 0, 0);
    check(m_get_reg(&m, 0, 22) == 1, "ERET resumed main",
          m_get_reg(&m, 0, 22), 1);
    check(m_done(&m), "HLT ended program", m_done(&m), 1);

    /* Physical TVAL and the virtual offset/view. */
    m_clear(&m);
    m_attach_memory(&m, ram, sizeof ram, 0, 0, 0);
    timer_tick(&m, 1000);
    i = 0;
    put(&m, base + (uint64_t)(i++) * 4,
        lit_a64_movz(1, 5, 0x100, 0));
    put(&m, base + (uint64_t)(i++) * 4,
        lit_a64_msr(5, LIT_SR_CNTP_TVAL_EL0));
    put(&m, base + (uint64_t)(i++) * 4,
        lit_a64_mrs(6, LIT_SR_CNTP_CVAL_EL0));
    put(&m, base + (uint64_t)(i++) * 4,
        lit_a64_movz(1, 5, 100, 0));
    put(&m, base + (uint64_t)(i++) * 4,
        lit_a64_msr(5, LIT_SR_CNTVOFF_EL2));
    put(&m, base + (uint64_t)(i++) * 4,
        lit_a64_mrs(7, LIT_SR_CNTVCT_EL0));
    put(&m, base + (uint64_t)(i++) * 4,
        lit_a64_movz(1, 5, 50, 0));
    put(&m, base + (uint64_t)(i++) * 4,
        lit_a64_msr(5, LIT_SR_CNTV_TVAL_EL0));
    put(&m, base + (uint64_t)(i++) * 4,
        lit_a64_mrs(8, LIT_SR_CNTV_CVAL_EL0));
    put(&m, base + (uint64_t)(i++) * 4, lit_a64_hlt(0));
    m_set_pc(&m, base);
    run_steps(&m, 1000, 20);
    check(m_get_reg(&m, 0, 6) == 1256ull, "CNTP TVAL -> CVAL",
          m_get_reg(&m, 0, 6), 1256);
    check(m_get_reg(&m, 0, 7) == 900ull, "CNTVCT = count - CNTVOFF",
          m_get_reg(&m, 0, 7), 900);
    check(m_get_reg(&m, 0, 8) == 950ull, "CNTV TVAL -> CVAL",
          m_get_reg(&m, 0, 8), 950);

    /* Virtual timer IRQ uses the same level line. */
    m_clear(&m);
    m_attach_memory(&m, ram, sizeof ram, 0, 0, 0);
    m_set_vbar(&m, vec);
    timer_tick(&m, 500);
    i = 0;
    put(&m, base + (uint64_t)(i++) * 4,
        lit_a64_movz(1, 5, 600, 0));
    put(&m, base + (uint64_t)(i++) * 4,
        lit_a64_msr(5, LIT_SR_CNTV_CVAL_EL0));
    put(&m, base + (uint64_t)(i++) * 4,
        lit_a64_movz(1, 6, 1, 0));
    put(&m, base + (uint64_t)(i++) * 4,
        lit_a64_msr(6, LIT_SR_CNTV_CTL_EL0));
    put(&m, base + (uint64_t)(i++) * 4, lit_a64_wfi());
    put(&m, base + (uint64_t)(i++) * 4, lit_a64_hlt(0));
    i = 0;
    put(&m, irq + (uint64_t)(i++) * 4, lit_a64_movz(1, 20, 2, 0));
    put(&m, irq + (uint64_t)(i++) * 4, lit_a64_movz(1, 21, 0, 0));
    put(&m, irq + (uint64_t)(i++) * 4,
        lit_a64_msr(21, LIT_SR_CNTV_CTL_EL0));
    put(&m, irq + (uint64_t)(i++) * 4, lit_a64_eret());
    m_set_pc(&m, base);
    run_steps(&m, 500, 10);
    check(m_wfx_waiting(&m), "virtual WFI parked", m_wfx_waiting(&m), 1);
    timer_tick(&m, 600);
    check(m_timer_level(&m), "virtual timer level", m_timer_level(&m), 1);
    m_step(&m);
    m_step(&m);
    check(m_get_reg(&m, 0, 20) == 2, "virtual IRQ handler",
          m_get_reg(&m, 0, 20), 2);
    check(m_get_elr(&m) == base + 5u * 4u, "virtual ELR",
          m_get_elr(&m), base + 5u * 4u);

    /* SEV posts an event that the following WFE consumes. */
    m_clear(&m);
    m_attach_memory(&m, ram, sizeof ram, 0, 0, 0);
    i = 0;
    put(&m, base + (uint64_t)(i++) * 4, lit_a64_sev());
    put(&m, base + (uint64_t)(i++) * 4, lit_a64_wfe());
    put(&m, base + (uint64_t)(i++) * 4,
        lit_a64_movz(1, 24, 1, 0));
    put(&m, base + (uint64_t)(i++) * 4, lit_a64_hlt(0));
    m_set_pc(&m, base);
    run_steps(&m, 0, 10);
    check(m_get_reg(&m, 0, 24) == 1, "SEV wakes following WFE",
          m_get_reg(&m, 0, 24), 1);
    check(!m_wfx_waiting(&m), "WFE consumed event", 0, 1);

    /* A lone WFE parks; an external event wakes it at the same PC. */
    m_clear(&m);
    m_attach_memory(&m, ram, sizeof ram, 0, 0, 0);
    i = 0;
    put(&m, base + (uint64_t)(i++) * 4, lit_a64_wfe());
    put(&m, base + (uint64_t)(i++) * 4,
        lit_a64_movz(1, 25, 1, 0));
    put(&m, base + (uint64_t)(i++) * 4, lit_a64_hlt(0));
    m_set_pc(&m, base);
    m_step(&m);
    check(m_wfx_waiting(&m), "lone WFE parked", m_wfx_waiting(&m), 1);
    check(m_get_reg(&m, 0, 25) == 0, "no progress while parked",
          m_get_reg(&m, 0, 25), 0);
    m_step(&m);
    check(m_wfx_waiting(&m), "WFE still parked", m_wfx_waiting(&m), 1);
    m_set_event(&m);
    m_step(&m);
    check(m_get_reg(&m, 0, 25) == 1, "event woke WFE",
          m_get_reg(&m, 0, 25), 1);
    check(!m_event_pending(&m), "event consumed", 0, 1);

    printf("%d checks, %d failures\n", checks, failures);
    printf("M1 timer status: %s\n", failures == 0 ? "MET" : "NOT MET");
    return failures == 0 ? 0 : 1;
}
