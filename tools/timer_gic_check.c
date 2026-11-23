/*
 * timer_gic_check — M1 end-to-end architected timer + GIC + IRQ gate.
 *
 * A guest program arms CNTP_CVAL/CNTP_CTL, parks in WFI, and handles the
 * resulting IRQ through the GIC CPU interface.  This is the path a real
 * kernel uses; timer_check and gic_check cover the pieces separately.
 */

#include "lit.h"
#include "lit_soc.h"

#include <stdio.h>

static LitSoc soc;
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

static void put(int n, uint64_t addr, uint32_t word) {
    uint32_t words[2];

    words[0] = word;
    if (!lit_soc_load_words(&soc, addr + (uint64_t)n * 4u, words, 1)) {
        ++failures;
        printf("FAIL load at 0x%llx\n", (unsigned long long)addr);
    }
}

int main(void) {
    uint64_t base = 0x10000;
    uint64_t vec = 0x20000;
    uint64_t irq = vec + 0x280;
    M *c0;
    int i;

    printf("timer_gic_check: architected timer -> GIC -> IRQ -> ERET\n");
    lit_soc_init(&soc);
    c0 = lit_soc_cpu(&soc, 0);

    i = 0;
    put(i++, base, lit_a64_mrs(4, LIT_SR_CNTPCT_EL0));
    put(i++, base, lit_a64_add_imm(1, 4, 4, 20, 0));
    put(i++, base, lit_a64_msr(4, LIT_SR_CNTP_CVAL_EL0));
    put(i++, base, lit_a64_movz(1, 5, 1, 0));
    put(i++, base, lit_a64_msr(5, LIT_SR_CNTP_CTL_EL0));
    put(i++, base, lit_a64_wfi());
    put(i++, base, lit_a64_movz(1, 6, 1, 0));
    put(i++, base, lit_a64_hlt(0));

    i = 0;
    put(i++, irq, lit_a64_movz(1, 20, 1, 0));
    /* x24 = 0x2_0000_6000, the GIC CPU interface. */
    put(i++, irq, lit_a64_movz(1, 24, 0x6000, 0));
    put(i++, irq, lit_a64_movk(1, 24, 2, 2));
    put(i++, irq, lit_a64_ldr_imm(2, 23, 24, LIT_SOC_GICC_IAR / 4u));
    put(i++, irq, lit_a64_str_imm(2, 23, 24, LIT_SOC_GICC_EOIR / 4u));
    put(i++, irq, lit_a64_movz(1, 22, 0, 0));
    put(i++, irq, lit_a64_msr(22, LIT_SR_CNTP_CTL_EL0));
    put(i++, irq, lit_a64_eret());

    lit_soc_boot(&soc, base);
    m_set_vbar(c0, vec);

    /* Program the distributor and the vCPU-0 CPU interface exactly as a
     * driver would. */
    ck(m_mem_write(c0, LIT_SOC_GICD_BASE + LIT_SOC_GICD_CTLR, 4, 1) == 1,
       "distributor enable", 1, 1);
    ck(m_mem_write(c0, LIT_SOC_GICD_BASE + LIT_SOC_GICD_IPRIORITYR +
                   LIT_SOC_GIC_IRQ_TIMER, 1, 0) == 1,
       "timer priority", 1, 1);
    ck(m_mem_write(c0, LIT_SOC_GICD_BASE + LIT_SOC_GICD_ISENABLER0, 4,
                   1u << LIT_SOC_GIC_IRQ_TIMER) == 1,
       "timer enable", 1, 1);
    ck(m_mem_write(c0, LIT_SOC_GICC_BASE + LIT_SOC_GICC_CTLR, 4, 1) == 1,
       "CPU interface enable", 1, 1);
    ck(m_mem_write(c0, LIT_SOC_GICC_BASE + LIT_SOC_GICC_PMR, 4, 0xFF) == 1,
       "priority mask", 1, 1);

    (void)lit_soc_run(&soc, 1000);

    ck(m_done(c0), "program halted after handler", m_done(c0), 1);
    ck(m_get_reg(c0, 0, 20) == 1, "IRQ handler ran",
       m_get_reg(c0, 0, 20), 1);
    ck(m_get_reg(c0, 0, 6) == 1, "ERET resumed after WFI",
       m_get_reg(c0, 0, 6), 1);
    ck(m_get_reg(c0, 0, 23) == LIT_SOC_GIC_IRQ_TIMER,
       "IAR returned timer PPI", m_get_reg(c0, 0, 23),
       LIT_SOC_GIC_IRQ_TIMER);
    ck(m_timer_level(c0) == 0, "handler disabled timer",
       m_timer_level(c0), 0);
    ck(m_get_esr(c0) == 0, "async IRQ leaves ESR", m_get_esr(c0), 0);
    ck(soc.ticks >= 20, "timer advanced", soc.ticks, 20);

    printf("%d checks, %d failures\n", checks, failures);
    printf("M1 timer+GIC status: %s\n", failures == 0 ? "MET" : "NOT MET");
    return failures == 0 ? 0 : 1;
}
