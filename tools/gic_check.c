/*
 * gic_check — M1 per-vCPU GICv2 bank gate.
 *
 * The distributor is global, but GICv2's CPU interface and the
 * enabled/pending/active/priority state of SGIs and PPIs are banked per
 * CPU.  This check drives the MMIO page as two different vCPUs and
 * proves that one vCPU's timer and interrupt state cannot signal the
 * other.  It complements irq_check, which covers the single-vCPU path.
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

static int rd(int v, uint64_t addr, uint32_t *out) {
    uint64_t value = 0;
    int ok;

    soc.bus_vcpu = (uint32_t)v;
    ok = m_mem_read(lit_soc_cpu(&soc, 0), addr, 4, &value);
    *out = (uint32_t)value;
    return ok;
}

static int wr(int v, uint64_t addr, uint32_t value) {
    soc.bus_vcpu = (uint32_t)v;
    return m_mem_write(lit_soc_cpu(&soc, 0), addr, 4, value);
}

static void config_bank(int v, int enable_irq30) {
    ck(wr(v, LIT_SOC_GICC_CTLR + LIT_SOC_GICC_BASE, 1) == 1,
       "GICC CTLR write", 1, 1);
    ck(wr(v, LIT_SOC_GICC_PMR + LIT_SOC_GICC_BASE, 0xFF) == 1,
       "GICC PMR write", 1, 1);
    if (enable_irq30) {
        ck(wr(v, LIT_SOC_GICD_IPRIORITYR +
                 LIT_SOC_GICD_BASE + LIT_SOC_GIC_IRQ_TIMER, 0) == 1,
           "GICD priority byte", 1, 1);
        ck(wr(v, LIT_SOC_GICD_ISENABLER0 + LIT_SOC_GICD_BASE,
             1u << LIT_SOC_GIC_IRQ_TIMER) == 1,
           "GICD enable", 1, 1);
    }
}

int main(void) {
    M *c0;
    M *c1;
    uint32_t v0;
    uint32_t v1;

    printf("gic_check: M1 per-vCPU GICv2 bank acceptance\n");
    lit_soc_init(&soc);
    c0 = lit_soc_cpu(&soc, 0);
    c1 = lit_soc_cpu(&soc, 1);
    lit_soc_stop_hart(&soc, 0);
    soc.ticks = 99;
    soc.ticks_per_step = 1;

    ck(wr(0, LIT_SOC_GICD_CTLR + LIT_SOC_GICD_BASE, 1) == 1,
       "distributor enable", 1, 1);
    config_bank(0, 1);
    config_bank(1, 1);

    /* The enable bitmap is banked: disabling IRQ 30 as vCPU 0 leaves
     * vCPU 1's copy enabled. */
    ck(wr(0, LIT_SOC_GICD_ICENABLER0 + LIT_SOC_GICD_BASE,
          1u << LIT_SOC_GIC_IRQ_TIMER) == 1, "disable bank 0", 1, 1);
    ck(rd(0, LIT_SOC_GICD_ISENABLER0 + LIT_SOC_GICD_BASE, &v0) == 1,
       "read enabled bank 0", 1, 1);
    ck(rd(1, LIT_SOC_GICD_ISENABLER0 + LIT_SOC_GICD_BASE, &v1) == 1,
       "read enabled bank 1", 1, 1);
    ck((v0 & (1u << LIT_SOC_GIC_IRQ_TIMER)) == 0, "bank 0 disabled",
       v0, 0);
    ck((v1 & (1u << LIT_SOC_GIC_IRQ_TIMER)) != 0, "bank 1 enabled",
       v1, 1);

    /* Pending is banked too.  A software pending on vCPU 1 must not
     * assert vCPU 0's IRQ line or its IAR. */
    ck(wr(1, LIT_SOC_GICD_ISPENDR0 + LIT_SOC_GICD_BASE,
          1u << LIT_SOC_GIC_IRQ_TIMER) == 1, "pend bank 1", 1, 1);
    ck(m_irq_pending(c0) == 0, "vCPU 0 line stays low", 0, 0);
    ck(m_irq_pending(c1) == 1, "vCPU 1 line high", 1, 1);
    ck(rd(0, LIT_SOC_GICC_IAR + LIT_SOC_GICC_BASE, &v0) == 1,
       "read IAR 0", 1, 1);
    ck(v0 == 1023u, "vCPU 0 IAR spurious", v0, 1023);
    ck(rd(1, LIT_SOC_GICC_IAR + LIT_SOC_GICC_BASE, &v1) == 1,
       "read IAR 1", 1, 1);
    ck(v1 == LIT_SOC_GIC_IRQ_TIMER, "vCPU 1 IAR timer", v1,
       LIT_SOC_GIC_IRQ_TIMER);
    ck(m_irq_pending(c1) == 0, "IAR acknowledges line", 0, 0);
    ck(wr(1, LIT_SOC_GICC_EOIR + LIT_SOC_GICC_BASE,
          LIT_SOC_GIC_IRQ_TIMER) == 1, "EOI bank 1", 1, 1);
    ck(soc.gic_active[1] == 0, "bank 1 active cleared",
       soc.gic_active[1], 0);

    /* The architected timer is a private PPI per vCPU.  Arm only vCPU
     * 1; the commit routes its level into bank 1. */
    c1->cntv_cval = 100;
    c1->cntv_ctl = 1;
    c0->cntv_ctl = 0;
    (void)lit_soc_cycle_commit(&soc);         /* ticks to 100 */
    ck(m_timer_level(c1) == 1, "vCPU 1 timer expired", 1, 1);
    ck(m_timer_level(c0) == 0, "vCPU 0 timer idle", 0, 0);
    ck(m_irq_pending(c1) == 1, "timer PPI reached vCPU 1", 1, 1);
    ck(m_irq_pending(c0) == 0, "timer PPI skipped vCPU 0", 0, 0);
    ck(rd(1, LIT_SOC_GICC_IAR + LIT_SOC_GICC_BASE, &v1) == 1,
       "timer IAR 1", 1, 1);
    ck(v1 == LIT_SOC_GIC_IRQ_TIMER, "timer IAR value", v1,
       LIT_SOC_GIC_IRQ_TIMER);
    ck(wr(1, LIT_SOC_GICC_EOIR + LIT_SOC_GICC_BASE,
          LIT_SOC_GIC_IRQ_TIMER) == 1, "timer EOI", 1, 1);
    c1->cntv_ctl = 0;
    m_timer_tick(c1, soc.ticks);
    (void)lit_soc_cycle_commit(&soc);
    ck(m_irq_pending(c1) == 0, "timer disable lowers line", 0, 0);

    /* CPU-interface control is banked; the distributor CTLR is global. */
    ck(wr(0, LIT_SOC_GICC_CTLR + LIT_SOC_GICC_BASE, 0) == 1,
       "disable GICC 0", 1, 1);
    ck(rd(0, LIT_SOC_GICC_CTLR + LIT_SOC_GICC_BASE, &v0) == 1,
       "read GICC CTLR 0", 1, 1);
    ck(rd(1, LIT_SOC_GICC_CTLR + LIT_SOC_GICC_BASE, &v1) == 1,
       "read GICC CTLR 1", 1, 1);
    ck(v0 == 0, "GICC 0 disabled", v0, 0);
    ck(v1 == 1, "GICC 1 still enabled", v1, 1);
    ck(wr(0, LIT_SOC_GICC_PMR + LIT_SOC_GICC_BASE, 0) == 1,
       "PMR 0 write", 1, 1);
    ck(rd(1, LIT_SOC_GICC_PMR + LIT_SOC_GICC_BASE, &v1) == 1,
       "PMR 1 read", 1, 1);
    ck(v1 == 0xFFu, "PMR banked", v1, 0xFF);
    ck(wr(1, LIT_SOC_GICD_CTLR + LIT_SOC_GICD_BASE, 0) == 1,
       "distributor disable from vCPU 1", 1, 1);
    ck(rd(0, LIT_SOC_GICD_CTLR + LIT_SOC_GICD_BASE, &v0) == 1,
       "read distributor CTLR from vCPU 0", 1, 1);
    ck(v0 == 0, "distributor CTLR is global", v0, 0);

    printf("%d checks, %d failures\n", checks, failures);
    printf("M1 GIC status: %s\n", failures == 0 ? "MET" : "NOT MET");
    return failures == 0 ? 0 : 1;
}
