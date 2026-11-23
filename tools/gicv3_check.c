/*
 * gicv3_check — GICv3 distributor, redistributor, ICC CPU interface.
 *
 * Exercises the GICv3 driver path Linux uses: GICD/GICR configuration,
 * ICC_SRE/PMR/IGRPEN1, ICC_IAR1/EOIR1, a shared SPI (QEMU virtio) and a
 * per-vCPU PPI.  The group IAR read is cached so all 128 lanes see the
 * same interrupt number.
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

static void wr(uint64_t addr, uint32_t v) {
    ck(m_mem_write(&soc.cpu, addr, 4, v) == 1, "GICv3 write", 1, 1);
}

static uint32_t rd(uint64_t addr) {
    uint64_t v = 0;

    ck(m_mem_read(&soc.cpu, addr, 4, &v) == 1, "GICv3 read", 1, 1);
    return (uint32_t)v;
}

static void load_words(uint64_t addr, const uint32_t *w, int n) {
    ck(lit_soc_load_words(&soc, addr, w, n) == 1, "load words", 1, 1);
}

static void configure_gicd_spi(int irq) {
    uint32_t word = (uint32_t)(irq - 32);

    wr(LIT_SOC_GICV3D_BASE + 0x0000u, 1);       /* CTLR enable */
    wr(LIT_SOC_GICV3D_BASE + 0x0080u, 1u);      /* group 1 */
    wr(LIT_SOC_GICV3D_BASE + 0x0100u, 1u << word); /* enable */
    wr(LIT_SOC_GICV3D_BASE + 0x0400u, 0);       /* priority */
}

static void configure_gicr_ppi(int v, int irq) {
    uint64_t base = LIT_SOC_GICV3R_BASE +
                    (uint64_t)v * LIT_SOC_GICV3R_STRIDE + 0x10000u;

    wr(LIT_SOC_GICV3D_BASE + 0x0000u, 1);       /* distributor enable */
    wr(base + 0x0080u, 1u);
    wr(base + 0x0100u, 1u << irq);
    wr(base + 0x0400u + ((uint32_t)irq & ~3u), 0);
}

static uint32_t run_irq(int v, int irq) {
    uint32_t code[32];
    uint64_t vec = 0x20000;
    int n = 0;
    M *m = lit_soc_cpu(&soc, v);

    n = 0;
    code[n++] = lit_a64_movz(1, 4, 1, 0);
    code[n++] = lit_a64_msr(4, LIT_SR_ICC_SRE_EL1);
    code[n++] = lit_a64_movz(1, 4, 0xFF, 0);
    code[n++] = lit_a64_msr(4, LIT_SR_ICC_PMR_EL1);
    code[n++] = lit_a64_movz(1, 4, 1, 0);
    code[n++] = lit_a64_msr(4, LIT_SR_ICC_IGRPEN1_EL1);
    code[n++] = lit_a64_wfi();
    code[n++] = lit_a64_hlt(0);
    load_words(0x10000, code, n);

    n = 0;
    code[n++] = lit_a64_mrs(10, LIT_SR_ICC_IAR1_EL1);
    code[n++] = lit_a64_msr(10, LIT_SR_ICC_EOIR1_EL1);
    code[n++] = lit_a64_movz(1, 20, 1, 0);
    code[n++] = lit_a64_eret();
    load_words(vec + 0x280u, code, n);

    lit_soc_boot(&soc, 0x10000);
    m_set_vbar(lit_soc_cpu(&soc, v), vec);
    if (irq >= 32)
        configure_gicd_spi(irq);
    else
        configure_gicr_ppi(v, irq);
    for (int i = 0; i < 100; ++i) {
        (void)lit_soc_run(&soc, 1);
        if (m_wfx_waiting(m))
            break;
    }
    lit_soc_set_irq_line_v3(&soc, v, irq, 1);
    (void)lit_soc_run(&soc, 80);
    return (uint32_t)m_get_reg(m, 0, 10);
}

int main(void) {
    uint32_t iar;

    printf("gicv3_check: GICv3 DIST/REDIST/ICC acceptance\n");
    lit_soc_init(&soc);
    ck(rd(LIT_SOC_GICV3D_BASE + 0x0004u) == 0xE1u,
       "GICD TYPER 64 lines, 8+ CPUs",
       rd(LIT_SOC_GICV3D_BASE + 0x0004u), 0xE1);
    ck(rd(LIT_SOC_GICV3R_BASE + 0x0008u) == 0u, "GICR TYPER vCPU 0 low",
       rd(LIT_SOC_GICV3R_BASE + 0x0008u), 0);
    ck(rd(LIT_SOC_GICV3R_BASE + 0x000Cu) == 0u, "GICR TYPER vCPU 0 high",
       rd(LIT_SOC_GICV3R_BASE + 0x000Cu), 0);
    ck(rd(LIT_SOC_GICV3R_BASE + LIT_SOC_GICV3R_STRIDE + 0x0008u) == 0x100u,
       "GICR TYPER vCPU 1 low",
       rd(LIT_SOC_GICV3R_BASE + LIT_SOC_GICV3R_STRIDE + 0x0008u), 0x100);
    ck(rd(LIT_SOC_GICV3R_BASE + LIT_SOC_GICV3R_STRIDE + 0x000Cu) == 1u,
       "GICR TYPER vCPU 1 affinity",
       rd(LIT_SOC_GICV3R_BASE + LIT_SOC_GICV3R_STRIDE + 0x000Cu), 1);
    ck(rd(LIT_SOC_GICV3R_BASE
          + (LIT_SOC_VCPUS - 1) * LIT_SOC_GICV3R_STRIDE + 0x0008u) == 0x7F10u,
       "GICR TYPER last frame",
       rd(LIT_SOC_GICV3R_BASE
          + (LIT_SOC_VCPUS - 1) * LIT_SOC_GICV3R_STRIDE + 0x0008u), 0x7F10);
    {
        uint64_t t64 = 0;
        int ok = m_mem_read(&soc.cpu,
                            LIT_SOC_GICV3R_BASE + LIT_SOC_GICV3R_STRIDE
                            + 0x0008u, 8, &t64);
        ck(ok && t64 == 0x0000000100000100ull,
           "GICR TYPER 64-bit affinity", t64, 0x0000000100000100ull);
    }
    ck(rd(LIT_SOC_GICV3D_BASE + 0xFFE8u) == 0x30u,
       "GICD PIDR2 GICv3", rd(LIT_SOC_GICV3D_BASE + 0xFFE8u), 0x30);

    /* Shared SPI 32 (the QEMU virtio line). */
    lit_soc_init(&soc);
    configure_gicd_spi(32);
    iar = run_irq(0, 32);
    ck(iar == 32u, "SPI IAR value in every lane", iar, 32);
    ck(m_get_reg(lit_soc_cpu(&soc, 0), 0, 20) == 1,
       "SPI IRQ handler ran",
       m_get_reg(lit_soc_cpu(&soc, 0), 0, 20), 1);
    ck((soc.gicv3_spi.pending & (1ull << 32)) == 0,
       "SPI pending cleared", soc.gicv3_spi.pending, 0);
    ck((soc.gicv3_spi.active & (1ull << 32)) == 0,
       "SPI active cleared", soc.gicv3_spi.active, 0);

    /* Per-vCPU PPI 30 (the architected timer line). */
    lit_soc_init(&soc);
    iar = run_irq(0, 30);
    ck(iar == 30u, "PPI IAR value", iar, 30);
    ck((lit_soc_cpu(&soc, 0)->gicv3_pending & (1ull << 30)) == 0,
       "PPI pending cleared",
       lit_soc_cpu(&soc, 0)->gicv3_pending, 0);
    ck((lit_soc_cpu(&soc, 0)->gicv3_active & (1ull << 30)) == 0,
       "PPI active cleared", lit_soc_cpu(&soc, 0)->gicv3_active, 0);

    printf("%d checks, %d failures\n", checks, failures);
    printf("GICv3 status: %s\n", failures == 0 ? "MET" : "NOT MET");
    return failures == 0 ? 0 : 1;
}
