/*
 * uart16550_check — Linux console UART page.
 *
 * Linux's 8250 driver expects a 16550 register file at a byte-addressable
 * page.  The model shares the SoC byte rings but exposes THR/RBR/IER/
 * LCR/LSR/MSR/SCR with the standard offsets.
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

static uint32_t rd8(uint64_t off) {
    uint64_t v = 0;

    ck(m_mem_read(&soc.cpu, LIT_SOC_UART16550_BASE + off, 1, &v) == 1,
       "16550 read", 1, 1);
    return (uint32_t)v;
}

static void wr8(uint64_t off, uint8_t v) {
    ck(m_mem_write(&soc.cpu, LIT_SOC_UART16550_BASE + off, 1, v) == 1,
       "16550 write", 1, 1);
}

int main(void) {
    uint8_t buf[8] = {0};
    uint64_t n;

    printf("uart16550_check: Linux console register file\n");
    lit_soc_init(&soc);
    wr8(LIT_SOC_UART16550_THR, 'L');
    wr8(LIT_SOC_UART16550_THR, 'I');
    wr8(LIT_SOC_UART16550_THR, 'T');
    n = lit_soc_console_read(&soc, buf, sizeof buf);
    ck(n == 3 && buf[0] == 'L' && buf[1] == 'I' && buf[2] == 'T',
       "THR feeds console", n, 3);

    ck(rd8(LIT_SOC_UART16550_LSR) == 0x60u, "LSR THRE|TEMT",
       rd8(LIT_SOC_UART16550_LSR), 0x60);
    ck(rd8(LIT_SOC_UART16550_IIR) == 0x01u, "IIR no interrupt",
       rd8(LIT_SOC_UART16550_IIR), 0x01);
    ck(rd8(LIT_SOC_UART16550_MSR) == 0xB0u, "MSR modem lines",
       rd8(LIT_SOC_UART16550_MSR), 0xB0);

    wr8(LIT_SOC_UART16550_LCR, 0x80);    /* DLAB */
    wr8(LIT_SOC_UART16550_DLL, 0x12);
    wr8(LIT_SOC_UART16550_IER, 0x34);    /* DLM while DLAB */
    ck(rd8(LIT_SOC_UART16550_DLL) == 0x12, "DLL",
       rd8(LIT_SOC_UART16550_DLL), 0x12);
    ck(rd8(LIT_SOC_UART16550_IER) == 0x34, "DLM",
       rd8(LIT_SOC_UART16550_IER), 0x34);
    wr8(LIT_SOC_UART16550_LCR, 0x03);
    wr8(LIT_SOC_UART16550_SCR, 0x5A);
    ck(rd8(LIT_SOC_UART16550_SCR) == 0x5A, "SCR",
       rd8(LIT_SOC_UART16550_SCR), 0x5A);

    ck(lit_soc_console_inject(&soc, 'A') == 1, "inject RX", 1, 1);
    { uint32_t lsr = rd8(LIT_SOC_UART16550_LSR);
      uint32_t rbr;
      ck((lsr & 1u) != 0, "LSR data ready", lsr & 1u, 1);
      rbr = rd8(LIT_SOC_UART16550_RBR);
      ck(rbr == 'A', "RBR reads RX", rbr, 'A'); }

    printf("%d checks, %d failures\n", checks, failures);
    printf("UART16550 status: %s\n",
           failures == 0 ? "MET" : "NOT MET");
    return failures == 0 ? 0 : 1;
}
