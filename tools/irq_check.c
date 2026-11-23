/* irq_check.c - M1 interrupt/timer/WFI acceptance.
 *
 * This is a small, direct check of the first M1 slice:
 *   - IRQ/FIQ vectors at VBAR_EL1 + 0x280 / + 0x300
 *   - ELR/SPSR/DAIF save and ERET restore
 *   - group-wide mask semantics (all lanes must be unmasked)
 *   - WFI parks the group until an interrupt is pending
 *   - the SoC timer compare register asserts the vCPU IRQ line
 *
 * The test is deliberately bare metal: it loads A64 words into RAM and
 * drives the machine through m_step()/lit_soc_run().  No host I/O is
 * performed by the library itself.
 */

#include "lit.h"
#include "lit_mmio.h"
#include "lit_soc.h"

#include <stdio.h>
#include <string.h>

#define WFI   0xD503207Fu
#define ERET  0xD69F03E0u
#define HLT   0xD4400000u
#define NOP   0xD503201Fu

#define MOVZ_X(rd, imm16) (0xD2800000u | (((uint32_t)(imm16) & 0xFFFFu) << 5) | ((rd) & 31u))

#define CODE   0x2000u
#define VEC    0x1000u
#define IRQ_V  (VEC + 0x280u)
#define FIQ_V  (VEC + 0x300u)

static int checks;
static int failures;

static void ck(int cond, const char *what) {
    ++checks;
    if (!cond) {
        ++failures;
        printf("FAIL: %s\n", what);
    }
}

static uint8_t ram[0x4000] __attribute__((aligned(4096)));
static M m;
static LitSoc soc;

static void put32(uint64_t addr, uint32_t word) {
    ck(m_mem_write(&m, addr, 4, word) == 1, "load word");
}

static void setup_m(void) {
    m_clear(&m);
    ck(m_attach_memory(&m, ram, sizeof ram, 0, 0, 0) == 1, "attach RAM");
    m_set_vbar(&m, VEC);
    m_set_pc(&m, CODE);
}

static void load_wfi_then_mov_hlt(void) {
    put32(CODE + 0, WFI);
    put32(CODE + 4, MOVZ_X(4, 0x1234));
    put32(CODE + 8, HLT);
}

static void test_irq_and_eret(void) {
    setup_m();
    load_wfi_then_mov_hlt();
    put32(IRQ_V + 0, MOVZ_X(5, 1));
    put32(IRQ_V + 4, ERET);

    m_step(&m);                          /* WFI executes and parks */
    ck(m_get_pc(&m) == CODE + 4, "WFI advances PC");
    ck(m_wfx_waiting(&m) == 1, "WFI sets wait state");

    m_set_irq(&m, 1);
    ck(m_irq_pending(&m) == 1, "IRQ pending is visible");
    m_step(&m);                          /* take IRQ */
    ck(m_get_pc(&m) == IRQ_V, "IRQ vector");
    ck(m_get_elr(&m) == CODE + 4, "IRQ ELR");
    ck(m_get_spsr(&m, 0) == 5u, "IRQ SPSR saves PSTATE (EL1h)");
    ck(m.daif[0] == 0xFu && m.daif[LIT_N - 1] == 0xFu, "IRQ masks DAIF");
    ck(m_irq_pending(&m) == 0, "IRQ pending clears on entry");
    ck(m_wfx_waiting(&m) == 0, "IRQ ends WFI wait");

    m_step(&m);                          /* handler MOVZ x5,#1 */
    ck(m_get_pc(&m) == IRQ_V + 4, "handler advances");
    ck(m.x[0][5] == 1 && m.x[LIT_N - 1][5] == 1, "handler runs all lanes");

    m_step(&m);                          /* ERET */
    ck(m_get_pc(&m) == CODE + 4, "ERET returns to ELR");
    ck(m.daif[0] == 0 && m.daif[LIT_N - 1] == 0, "ERET restores DAIF");

    m_step(&m);                          /* MOVZ x4,#0x1234 */
    ck(m_get_pc(&m) == CODE + 8, "post-IRQ instruction executes");
    ck(m.x[0][4] == 0x1234 && m.x[LIT_N - 1][4] == 0x1234,
       "post-IRQ register write");

    m_step(&m);                          /* HLT */
    ck(m.halted == 1 && m.done == 1, "HLT ends the group");
}

static void test_fiq(void) {
    setup_m();
    load_wfi_then_mov_hlt();
    put32(FIQ_V + 0, MOVZ_X(6, 2));
    put32(FIQ_V + 4, ERET);

    m_step(&m);                          /* WFI */
    m_set_fiq(&m, 1);
    m_step(&m);                          /* take FIQ */
    ck(m_get_pc(&m) == FIQ_V, "FIQ vector");
    ck(m_get_elr(&m) == CODE + 4, "FIQ ELR");
    ck((m.daif[0] & 1u) != 0, "FIQ masks F bit");

    m_step(&m);                          /* MOVZ x6,#2 */
    ck(m.x[0][6] == 2 && m.x[LIT_N - 1][6] == 2, "FIQ handler all lanes");
    m_step(&m);                          /* ERET */
    ck(m_get_pc(&m) == CODE + 4, "FIQ ERET");
}

static void test_masked_irq(void) {
    setup_m();
    load_wfi_then_mov_hlt();
    put32(IRQ_V + 0, MOVZ_X(5, 1));
    put32(IRQ_V + 4, HLT);

    for (int lane = 0; lane < LIT_N; ++lane)
        m.daif[lane] = 0x2u;             /* I = 1 */
    m_set_irq(&m, 1);
    m_step(&m);                          /* WFI executes and parks */
    ck(m_wfx_waiting(&m) == 1, "masked IRQ: WFI parks");

    m_step(&m);                          /* pending, masked: wait ends */
    ck(m_wfx_waiting(&m) == 0, "masked IRQ: wait ends");
    ck(m_get_pc(&m) == CODE + 8, "masked IRQ: execution continues");
    ck(m.x[0][4] == 0x1234, "masked IRQ: following instruction runs");

    m_step(&m);                          /* HLT */
    ck(m.halted == 1, "masked IRQ: HLT");
}

static void test_mixed_mask_defers(void) {
    setup_m();
    load_wfi_then_mov_hlt();
    put32(IRQ_V + 0, MOVZ_X(5, 1));
    put32(IRQ_V + 4, HLT);

    for (int lane = 1; lane < LIT_N; ++lane)
        m.daif[lane] = 0x2u;             /* lane 0 unmasked */
    m_set_irq(&m, 1);
    m_step(&m);                          /* WFI parks */
    m_step(&m);                          /* mixed mask: defer */
    ck(m_get_pc(&m) == CODE + 8, "mixed mask: no IRQ entry");
    ck(m_irq_pending(&m) == 1, "mixed mask: pending retained");
}

static void test_no_vector_halts(void) {
    setup_m();
    m_set_vbar(&m, 0);
    put32(CODE, NOP);
    m_set_irq(&m, 1);
    m_step(&m);
    ck(m.halted == 1, "no vector: group halts");
    ck(m_get_elr(&m) == 0 && m_get_esr(&m) == 0 && m_get_far(&m) == 0,
       "no vector: no exception record");
}

static void test_gic_mmio(void) {
    uint64_t v;

    lit_soc_init(&soc);
    ck(m_mem_write(&soc.cpu, LIT_SOC_GICD_BASE + LIT_SOC_GICD_CTLR,
                   4, 1) == 1, "GICD_CTLR write");
    ck(m_mem_read(&soc.cpu, LIT_SOC_GICD_BASE + LIT_SOC_GICD_CTLR,
                  4, &v) == 1 && v == 1, "GICD_CTLR read");
    ck(m_mem_write(&soc.cpu, LIT_SOC_GICD_BASE + LIT_SOC_GICD_ISENABLER0,
                   4, 1u << LIT_SOC_GIC_IRQ_TIMER) == 1,
       "GICD_ISENABLER0 write");
    ck(m_mem_write(&soc.cpu,
                   LIT_SOC_GICD_BASE + LIT_SOC_GICD_IPRIORITYR
                       + LIT_SOC_GIC_IRQ_TIMER,
                   1, 0) == 1, "GICD_IPRIORITYR write");
    ck(m_mem_write(&soc.cpu, LIT_SOC_GICC_BASE + LIT_SOC_GICC_CTLR,
                   4, 1) == 1, "GICC_CTLR write");
    ck(m_mem_write(&soc.cpu, LIT_SOC_GICC_BASE + LIT_SOC_GICC_PMR,
                   4, 0xFF) == 1, "GICC_PMR write");

    ck(m_mem_write(&soc.cpu, LIT_SOC_GICD_BASE + LIT_SOC_GICD_ISPENDR0,
                   4, 1u << LIT_SOC_GIC_IRQ_TIMER) == 1,
       "GICD_ISPENDR0 write");
    ck(m_irq_pending(&soc.cpu) == 1, "GIC asserts CPU IRQ");
    ck(m_mem_read(&soc.cpu, LIT_SOC_GICC_BASE + LIT_SOC_GICC_IAR,
                  4, &v) == 1 && v == LIT_SOC_GIC_IRQ_TIMER,
       "GICC_IAR returns timer IRQ");
    ck(m_irq_pending(&soc.cpu) == 0, "GICC_IAR deasserts CPU IRQ");
    ck(m_mem_read(&soc.cpu, LIT_SOC_GICC_BASE + LIT_SOC_GICC_IAR,
                  4, &v) == 1 && v == 1023u, "GICC_IAR spurious when empty");
    ck(m_mem_write(&soc.cpu, LIT_SOC_GICC_BASE + LIT_SOC_GICC_EOIR,
                   4, LIT_SOC_GIC_IRQ_TIMER) == 1, "GICC_EOIR write");
}

static void test_soc_timer_irq(void) {
    lit_soc_init(&soc);

    uint32_t code[] = {
        WFI,
        MOVZ_X(4, 0x5678),
        HLT,
    };
    uint32_t handler[] = {
        MOVZ_X(5, 1),
        HLT,
    };

    ck(lit_soc_load_words(&soc, CODE, code, 3) == 1, "SoC code load");
    ck(lit_soc_load_words(&soc, IRQ_V, handler, 2) == 1, "SoC handler load");
    lit_soc_boot(&soc, CODE);
    m_set_vbar(&soc.cpu, VEC);
    m_set_irq(&soc.cpu, 0);
    soc.ticks = 0;
    soc.ticks_per_step = 1;

    ck(m_mem_write(&soc.cpu, LIT_SOC_GICD_BASE + LIT_SOC_GICD_CTLR,
                   4, 1) == 1, "timer: GICD_CTLR");
    ck(m_mem_write(&soc.cpu, LIT_SOC_GICD_BASE + LIT_SOC_GICD_ISENABLER0,
                   4, 1u << LIT_SOC_GIC_IRQ_TIMER) == 1,
       "timer: enable PPI");
    ck(m_mem_write(&soc.cpu,
                   LIT_SOC_GICD_BASE + LIT_SOC_GICD_IPRIORITYR
                       + LIT_SOC_GIC_IRQ_TIMER,
                   1, 0) == 1, "timer: priority");
    ck(m_mem_write(&soc.cpu, LIT_SOC_GICC_BASE + LIT_SOC_GICC_CTLR,
                   4, 1) == 1, "timer: GICC_CTLR");
    ck(m_mem_write(&soc.cpu, LIT_SOC_GICC_BASE + LIT_SOC_GICC_PMR,
                   4, 0xFF) == 1, "timer: PMR");
    ck(m_mem_write(&soc.cpu, LIT_SOC_TIMER_BASE + LIT_SOC_TIMER_CMP_LO,
                   8, 5) == 1, "timer: compare");
    ck(m_mem_write(&soc.cpu, LIT_SOC_TIMER_BASE + LIT_SOC_TIMER_CTRL,
                   4, LIT_SOC_TIMER_CTRL_ENABLE) == 1, "timer: enable");

    int run = lit_soc_run(&soc, 100);
    ck(run == LIT_SOC_RUN_HALTED, "timer: group halts");
    ck(soc.cpu.x[0][5] == 1 && soc.cpu.x[LIT_N - 1][5] == 1,
       "timer: handler ran");
    ck(m_get_elr(&soc.cpu) == CODE + 4, "timer: ELR after WFI");
    ck(soc.ticks >= 5, "timer: compare reached");
    ck((soc.timer_ctrl & LIT_SOC_TIMER_CTRL_ISTATUS) != 0,
       "timer: ISTATUS set");
}

int main(void) {
    printf("irq_check: M1 IRQ/FIQ/WFI/timer acceptance\n");

    test_irq_and_eret();
    test_fiq();
    test_masked_irq();
    test_mixed_mask_defers();
    test_no_vector_halts();
    test_gic_mmio();
    test_soc_timer_irq();

    printf("%d checks, %d failures\n", checks, failures);
    printf("M1 status: %s\n", failures == 0 ? "MET" : "NOT MET");
    return failures == 0 ? 0 : 1;
}
