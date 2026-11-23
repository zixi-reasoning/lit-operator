/*
 * gic_linux_check — GICv2 registers Linux's driver probes.
 *
 * Covers TYPER/IIDR, banked group/active/config words, SGIR IPIs,
 * IAR/EOIR/DIR, and the CPU-interface identity/APR registers.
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

static int wr(uint64_t base, uint64_t off, uint32_t v) {
    soc.bus_vcpu = 0;
    return m_mem_write(&soc.cpu, base + off, 4, v);
}

static uint32_t rd(uint64_t base, uint64_t off) {
    uint64_t v = 0;

    soc.bus_vcpu = 0;
    (void)m_mem_read(&soc.cpu, base + off, 4, &v);
    return (uint32_t)v;
}

int main(void) {
    uint32_t v;

    printf("gic_linux_check: GICv2 Linux register surface\n");
    lit_soc_init(&soc);

    ck(rd(LIT_SOC_GICD_BASE, LIT_SOC_GICD_TYPER) == 0,
       "GICD TYPER 32 lines", rd(LIT_SOC_GICD_BASE, LIT_SOC_GICD_TYPER), 0);
    ck(rd(LIT_SOC_GICD_BASE, LIT_SOC_GICD_IIDR) != 0,
       "GICD IIDR nonzero", rd(LIT_SOC_GICD_BASE, LIT_SOC_GICD_IIDR), 1);
    ck(rd(LIT_SOC_GICC_BASE, LIT_SOC_GICC_IIDR) != 0,
       "GICC IIDR nonzero", rd(LIT_SOC_GICC_BASE, LIT_SOC_GICC_IIDR), 1);

    ck(wr(LIT_SOC_GICD_BASE, LIT_SOC_GICD_IGROUPR0, 0xFFFFFFFFu) == 1,
       "IGROUPR write", 1, 1);
    ck(rd(LIT_SOC_GICD_BASE, LIT_SOC_GICD_IGROUPR0) == 0xFFFFFFFFu,
       "IGROUPR read", rd(LIT_SOC_GICD_BASE, LIT_SOC_GICD_IGROUPR0),
       0xFFFFFFFFu);
    ck(wr(LIT_SOC_GICD_BASE, LIT_SOC_GICD_ISACTIVER0, 1u << 30) == 1,
       "ISACTIVER", 1, 1);
    ck((rd(LIT_SOC_GICD_BASE, LIT_SOC_GICD_ISACTIVER0) & (1u << 30)) != 0,
       "active bit set", rd(LIT_SOC_GICD_BASE, LIT_SOC_GICD_ISACTIVER0),
       1u << 30);
    ck(wr(LIT_SOC_GICD_BASE, LIT_SOC_GICD_ICACTIVER0, 1u << 30) == 1,
       "ICACTIVER", 1, 1);
    ck((rd(LIT_SOC_GICD_BASE, LIT_SOC_GICD_ISACTIVER0) & (1u << 30)) == 0,
       "active bit clear", 0, 0);
    ck(wr(LIT_SOC_GICD_BASE, LIT_SOC_GICD_ICFGR0, 0xAAAA5555u) == 1,
       "ICFGR write", 1, 1);
    ck(rd(LIT_SOC_GICD_BASE, LIT_SOC_GICD_ICFGR0) == 0xAAAA5555u,
       "ICFGR read", rd(LIT_SOC_GICD_BASE, LIT_SOC_GICD_ICFGR0),
       0xAAAA5555u);

    /* Enable the distributor/CPU interface and take an SGIR IPI. */
    ck(wr(LIT_SOC_GICD_BASE, LIT_SOC_GICD_CTLR, 1) == 1, "GICD enable", 1, 1);
    ck(wr(LIT_SOC_GICC_BASE, LIT_SOC_GICC_CTLR, 1) == 1, "GICC enable", 1, 1);
    ck(wr(LIT_SOC_GICC_BASE, LIT_SOC_GICC_PMR, 0xFF) == 1, "PMR", 1, 1);
    ck(wr(LIT_SOC_GICD_BASE, LIT_SOC_GICD_IPRIORITYR + 5, 0) == 1,
       "SGI priority", 1, 1);
    ck(wr(LIT_SOC_GICD_BASE, LIT_SOC_GICD_ISENABLER0, 1u << 5) == 1,
       "SGI enable", 1, 1);
    ck(wr(LIT_SOC_GICD_BASE, LIT_SOC_GICD_SGIR, (2u << 24) | 5u) == 1,
       "SGIR self", 1, 1);
    ck((rd(LIT_SOC_GICD_BASE, LIT_SOC_GICD_ISPENDR0) & (1u << 5)) != 0,
       "SGI pending", rd(LIT_SOC_GICD_BASE, LIT_SOC_GICD_ISPENDR0),
       1u << 5);
    ck(m_irq_pending(&soc.cpu) == 1, "SGI line", 1, 1);
    v = rd(LIT_SOC_GICC_BASE, LIT_SOC_GICC_IAR);
    ck(v == 5u, "IAR SGI", v, 5);
    ck((rd(LIT_SOC_GICD_BASE, LIT_SOC_GICD_ISACTIVER0) & (1u << 5)) != 0,
       "SGI active", rd(LIT_SOC_GICD_BASE, LIT_SOC_GICD_ISACTIVER0),
       1u << 5);
    ck(wr(LIT_SOC_GICC_BASE, LIT_SOC_GICC_DIR, 5) == 1, "DIR", 1, 1);
    ck((rd(LIT_SOC_GICD_BASE, LIT_SOC_GICD_ISACTIVER0) & (1u << 5)) == 0,
       "DIR deactivates", 0, 0);
    ck(rd(LIT_SOC_GICC_BASE, LIT_SOC_GICC_APR0) == 0, "APR0", 0, 0);

    printf("%d checks, %d failures\n", checks, failures);
    printf("GIC Linux status: %s\n",
           failures == 0 ? "MET" : "NOT MET");
    return failures == 0 ? 0 : 1;
}
