/*
 * psci_check — PSCI over SMC in Linux mode.
 *
 * A Linux kernel calls PSCI for its version, secondary CPU bring-up, and
 * system off.  This guest program exercises PSCI_VERSION, CPU_ON (which
 * starts a second vCPU with the context in x0), and SYSTEM_OFF.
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

static int emit(uint32_t *c, int n, uint32_t w) {
    c[n] = w;
    return n + 1;
}

static int emit_mov(uint32_t *c, int n, int r, uint64_t v) {
    return n + (int)lit_a64_mov_imm(1, r, v, c + n, 8);
}

static void load(uint64_t addr, uint32_t *c, int n) {
    if (!lit_soc_load_words(&soc, addr, c, n)) {
        ++failures;
        printf("FAIL load at 0x%llx\n", (unsigned long long)addr);
    }
}

static void run_guest(uint64_t *out_version, uint64_t *out_on) {
    uint32_t code[64];
    uint64_t value = 0;
    int n = 0;

    n = emit_mov(code, n, 5, 0x30000);
    n = emit_mov(code, n, 0, 0x84000000u);
    n = emit(code, n, lit_a64_smc(0));
    n = emit(code, n, lit_a64_str_imm(3, 0, 5, 0));
    n = emit_mov(code, n, 0, 0xC4000003u);
    n = emit_mov(code, n, 1, 0x40000001u);
    n = emit_mov(code, n, 2, 0x20000);
    n = emit_mov(code, n, 3, 0x1234);
    n = emit(code, n, lit_a64_smc(0));
    n = emit(code, n, lit_a64_str_imm(3, 0, 5, 1));
    n = emit(code, n, lit_a64_hlt(0));
    load(0x10000, code, n);

    n = 0;
    n = emit(code, n, lit_a64_hlt(0));
    load(0x20000, code, n);

    lit_soc_boot_linux(&soc, 0x10000);
    (void)lit_soc_run(&soc, 200);
    (void)m_mem_read(lit_soc_cpu(&soc, 0), 0x30000, 8, &value);
    *out_version = value;
    (void)m_mem_read(lit_soc_cpu(&soc, 0), 0x30008, 8, &value);
    *out_on = value;
}

int main(void) {
    uint64_t version = 0;
    uint64_t on = 0;
    uint32_t code[8];
    int n;

    printf("psci_check: PSCI_VERSION/CPU_ON/SYSTEM_OFF\n");
    lit_soc_init(&soc);
    run_guest(&version, &on);

    ck(version == 0x00010001ull, "PSCI_VERSION", version, 0x10001);
    ck(on == 0, "CPU_ON returned success", on, 0);
    ck(lit_soc_hart_entry(&soc, 1) == 0x20000, "vCPU 1 entry",
       lit_soc_hart_entry(&soc, 1), 0x20000);
    ck(lit_soc_hart_pc(&soc, 1) == 0x20000, "vCPU 1 started at entry",
       lit_soc_hart_pc(&soc, 1), 0x20000);
    ck(m_get_reg(lit_soc_cpu(&soc, 1), 0, 0) == 0x1234,
       "CPU_ON context in x0",
       m_get_reg(lit_soc_cpu(&soc, 1), 0, 0), 0x1234);

    lit_soc_init(&soc);
    n = 0;
    n = emit_mov(code, n, 0, 0x84000008u);
    n = emit(code, n, lit_a64_smc(0));
    n = emit(code, n, lit_a64_hlt(0));
    load(0x10000, code, n);
    lit_soc_boot_linux(&soc, 0x10000);
    (void)lit_soc_run(&soc, 50);
    ck(lit_soc_powered_off(&soc) == 1, "SYSTEM_OFF powers off",
       lit_soc_powered_off(&soc), 1);

    printf("%d checks, %d failures\n", checks, failures);
    printf("PSCI status: %s\n", failures == 0 ? "MET" : "NOT MET");
    return failures == 0 ? 0 : 1;
}
