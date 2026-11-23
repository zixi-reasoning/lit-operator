/* boot_demo.c - a bare-metal robot-group image for the LIT SoC.
 *
 * One vCPU is one M: 128 lanes share one program counter and one
 * instruction stream.  The image below makes every lane write one byte
 * to the UART (128 identical bytes, because the shared program is the
 * broadcast) and then write the poweroff port.  Every instruction is a
 * real A64 word built by the lit_a64_* encoders, and the image is
 * fetched from the attached RAM by the CPU's normal fetch path.
 *
 * x0..x3 are the LIT graph and are never used as scratch here.
 *
 * Build:  cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude \
 *             tools/boot_demo.c lib/liblit.a -o /tmp/boot_demo
 * Run:    /tmp/boot_demo */

#include "lit_soc.h"

#include <stdio.h>

#define EXIT_CODE 0x600Du

static LitSoc soc;                       /* 7.7 MiB: never on the stack */

static int failures;

static void check(int ok, const char *what) {
    if (!ok) {
        printf("FAIL: %s\n", what);
        ++failures;
    }
}

int main(void) {
    uint32_t code[16];
    uint32_t k;
    int n = 0;
    char out[256];

    /* mov x9, UART base ; movz w10, #'L' ; strb w10,[x9] ;
     * mov x9, exit base ; movz w10, #code ; str w10,[x9] ; hlt. */
    k = lit_a64_mov_imm(1, 9, LIT_SOC_UART_BASE, code + n, 4);
    check(k > 0, "encode the UART base");
    n += (int)k;
    code[n++] = lit_a64_movz(0, 10, 'L', 0);
    code[n++] = lit_a64_str_imm(0, 10, 9, 0);

    k = lit_a64_mov_imm(1, 9, LIT_SOC_EXIT_BASE, code + n, 4);
    check(k > 0, "encode the poweroff base");
    n += (int)k;
    code[n++] = lit_a64_movz(0, 10, EXIT_CODE, 0);
    code[n++] = lit_a64_str_imm(2, 10, 9, 0);
    code[n++] = lit_a64_hlt(0);

    lit_soc_init(&soc);
    check(lit_soc_load_words(&soc, 0, code, n), "code loads");
    lit_soc_boot(&soc, 0);
    check(lit_soc_hart_running(&soc, 0), "the vCPU group is running");
    check(!lit_soc_hart_running(&soc, 1), "the M0a template has no vCPU 1");

    check(lit_soc_run(&soc, 1000) == LIT_SOC_RUN_EXITED,
          "the guest powers off");
    check(lit_soc_powered_off(&soc), "powered_off is set");
    check(lit_soc_exit_code(&soc) == EXIT_CODE, "exit code matches");
    check(!lit_soc_hart_running(&soc, 0), "the group is halted");
    check(lit_soc_ticks(&soc) == 7, "seven cycles reach the poweroff store");

    /* The shared program reached all 128 lanes: 128 UART bytes. */
    check(lit_soc_console_available(&soc) == LIT_N,
          "one UART byte per lane");
    {
        uint64_t got = lit_soc_console_read(&soc, out, sizeof out);
        int all_l = got == LIT_N;

        for (uint64_t i = 0; i < got; ++i)
            if (out[i] != 'L')
                all_l = 0;
        check(all_l, "every lane wrote 'L'");
    }
    check(lit_soc_console_available(&soc) == 0, "console drained");

    /* The graph kept the one-hot identity map. */
    check(m_get_reg(&soc.cpu, 0, LIT_GRAPH_V) == 1,
          "graph keeps V[0] = 1");
    check(m_get_reg(&soc.cpu, 1, LIT_GRAPH_V) == 0,
          "other slots stay 0");
    check(m_get_reg(&soc.cpu, 42, LIT_GRAPH_V) == 0,
          "the 43rd slot stays 0");
    for (int lane = 0; lane < LIT_N; ++lane) {
        if (m_get_reg(&soc.cpu, lane, LIT_GRAPH_SRC) != (uint64_t)lane
            || m_get_reg(&soc.cpu, lane, LIT_GRAPH_WEIGHT) != 1) {
            check(0, "identity graph map survives every lane");
            break;
        }
    }

    printf("boot_demo: %d lanes, exit=%u ticks=%llu %s\n",
           LIT_N, lit_soc_exit_code(&soc),
           (unsigned long long)lit_soc_ticks(&soc),
           failures == 0 ? "ok" : "FAILED");
    return failures == 0 ? 0 : 1;
}
