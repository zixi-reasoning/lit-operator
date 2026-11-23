/*
 * linux_compat_check — Linux-mode system-register and PSTATE surface.
 *
 * Linux probes unmodelled system registers, executes DC/IC/TLBI as
 * cache/TLB maintenance, and changes DAIF with MSR (immediate).  Linux
 * mode treats unknown registers as RAZ/WI and system instructions as
 * no-ops; native LIT guests still halt on an unsupported word.
 */

#include "lit.h"

#include <stdio.h>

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

int main(void) {
    uint32_t code[32];
    int n = 0;

    printf("linux_compat_check: RAZ/WI sysregs + DAIF/SPSel\n");

    /* Unknown MRS/MSR: op0=3, op1=7, CRn=15, CRm=15, op2=7. */
    code[n++] = 0xD53FFFE4u;             /* MRS x4, <unknown> */
    code[n++] = lit_a64_movz(1, 5, 0x55, 0);
    code[n++] = 0xD51FFFE5u;             /* MSR <unknown>, x5 */
    code[n++] = 0xD53FFFE6u;             /* MRS x6, <unknown> */
    code[n++] = lit_a64_movz(1, 9, 0x99, 0);
    code[n++] = 0xD50B7B29u;             /* DC CVAC, x9 */
    code[n++] = lit_a64_msr_daifset(2);
    code[n++] = lit_a64_mrs(7, LIT_SR_DAIF);
    code[n++] = lit_a64_msr_daifclr(2);
    code[n++] = lit_a64_mrs(8, LIT_SR_DAIF);
    code[n++] = lit_a64_msr_spsel(1);
    code[n++] = lit_a64_mrs(10, LIT_SR_SPSEL);
    code[n++] = lit_a64_hlt(0);

    m_clear(&m);
    m_set_linux_mode(&m, 1);
    (void)m_load_program(&m, code, n);
    for (int i = 0; i < 40 && !m_done(&m); ++i)
        m_step(&m);

    ck(m_done(&m), "Linux-mode program halted", m_done(&m), 1);
    ck(m_get_reg(&m, 0, 4) == 0, "unknown MRS reads zero",
       m_get_reg(&m, 0, 4), 0);
    ck(m_get_reg(&m, 0, 6) == 0, "unknown MSR ignored",
       m_get_reg(&m, 0, 6), 0);
    ck(m_get_reg(&m, 0, 9) == 0x99, "DC does not clobber Rt",
       m_get_reg(&m, 0, 9), 0x99);
    ck(m_get_reg(&m, 0, 7) == (2ull << 6), "DAIFSet sets I",
       m_get_reg(&m, 0, 7), 2ull << 6);
    ck(m_get_reg(&m, 0, 8) == 0, "DAIFClr clears I",
       m_get_reg(&m, 0, 8), 0);
    ck(m_get_reg(&m, 0, 10) == 1, "SPSel reads back",
       m_get_reg(&m, 0, 10), 1);

    /* Native mode: the same unknown MRS is an undefined instruction;
     * with no vector table the group halts. */
    m_clear(&m);
    m_set_linux_mode(&m, 0);
    (void)m_load_program(&m, code, 1);
    m_step(&m);
    ck(m_done(&m), "native unknown MRS halts", m_done(&m), 1);

    printf("%d checks, %d failures\n", checks, failures);
    printf("Linux compat status: %s\n",
           failures == 0 ? "MET" : "NOT MET");
    return failures == 0 ? 0 : 1;
}
