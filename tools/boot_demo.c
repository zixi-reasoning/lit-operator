/* boot_demo.c - a bare-metal image for the LIT SoC.
 *
 * Hart 0 prints a banner, starts hart 1 through the hart-start MMIO
 * register, waits on a shared-memory flag that hart 1 sets, prints the
 * final line, and powers the SoC off with a nonzero exit code.  Every
 * instruction is a real A64 word built by the lit_a64_* encoders, and the
 * image is fetched from the attached RAM by the CPU's normal fetch path.
 *
 * x0..x3 are the LIT graph and are never used as scratch here.
 *
 * Build:  cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude \
 *             tools/boot_demo.c lib/liblit.a -o /tmp/boot_demo
 * Run:    /tmp/boot_demo */

#include "lit_soc.h"

#include <stdio.h>
#include <string.h>

#define CODE_WORDS   2048
#define SECONDARY    0x800u             /* fixed entry of hart 1 */
#define MSG0_ADDR    0x1000u
#define MSG1_ADDR    0x1020u
#define MSG2_ADDR    0x1040u
#define FLAG_ADDR    0x2000u
#define FLAG_VALUE   0x5442u
#define EXIT_CODE    0x600Du

static LitSoc soc;                       /* 1.2 MiB: never on the stack */

static const char msg0[] = "hart 0: boot\n";
static const char msg1[] = "hart 1: online\n";
static const char msg2[] = "soc: ok\n";

typedef struct {
    uint32_t *w;
    int n;
    int cap;
} Asm;

static int emit(Asm *a, uint32_t insn) {
    int at = a->n;

    if (a->n >= a->cap) {
        fprintf(stderr, "boot_demo: code buffer full\n");
        return -1;
    }
    a->w[a->n++] = insn;
    return at;
}

static void mov(Asm *a, int sf, int rd, uint64_t value) {
    uint32_t buf[8];
    uint32_t k = lit_a64_mov_imm(sf, rd, value, buf, 8);

    for (uint32_t i = 0; i < k; ++i)
        emit(a, buf[i]);
}

/* x9 = UART base, x10 = NUL-terminated string; clobbers w11. */
static void print_string(Asm *a) {
    int loop = a->n;
    int cbz;
    int back;
    int end;

    emit(a, lit_a64_ldr_indexed(0, 11, 10, 1, LIT_LDST_POST));
    cbz = emit(a, 0);
    emit(a, lit_a64_str_imm(0, 11, 9, 0));
    back = emit(a, 0);
    end = a->n;
    a->w[cbz] = lit_a64_cbz(0, 11, (end - cbz) * 4);
    a->w[back] = lit_a64_b((loop - back) * 4);
}

static int failures;

static void check(int ok, const char *what) {
    if (!ok) {
        printf("FAIL: %s\n", what);
        ++failures;
    }
}

int main(void) {
    static uint32_t code[CODE_WORDS];
    Asm a;
    char out[256];
    uint64_t got;
    int rc;

    /* ---- hart 0 ---- */
    a.w = code;
    a.n = 0;
    a.cap = CODE_WORDS;

    mov(&a, 1, 9, LIT_SOC_UART_BASE);
    mov(&a, 1, 10, MSG0_ADDR);
    print_string(&a);

    mov(&a, 1, 12, LIT_SOC_HART_BASE);
    mov(&a, 1, 13, SECONDARY);
    emit(&a, lit_a64_str_imm(2, 13, 12, 1));   /* start hart 1 */

    mov(&a, 1, 14, FLAG_ADDR);
    mov(&a, 0, 16, FLAG_VALUE);
    {
        int poll = a.n;

        emit(&a, lit_a64_ldr_imm(2, 15, 14, 0));
        emit(&a, lit_a64_cmp_reg(0, 15, 16, 0, 0));
        {
            int bne = emit(&a, 0);

            a.w[bne] = lit_a64_bcond(LIT_COND_NE, (poll - bne) * 4);
        }
    }

    mov(&a, 1, 10, MSG2_ADDR);
    print_string(&a);

    mov(&a, 1, 12, LIT_SOC_EXIT_BASE);
    mov(&a, 0, 13, EXIT_CODE);
    emit(&a, lit_a64_str_imm(2, 13, 12, 0));
    emit(&a, lit_a64_hlt(0));

    check(a.n <= (int)SECONDARY / 4, "hart 0 fits below the secondary entry");
    while (a.n < (int)SECONDARY / 4)
        emit(&a, lit_a64_nop());

    /* ---- hart 1 ---- */
    mov(&a, 1, 9, LIT_SOC_UART_BASE);
    mov(&a, 1, 10, MSG1_ADDR);
    print_string(&a);
    mov(&a, 1, 14, FLAG_ADDR);
    mov(&a, 0, 15, FLAG_VALUE);
    emit(&a, lit_a64_str_imm(2, 15, 14, 0));
    emit(&a, lit_a64_hlt(0));

    /* ---- load and boot ---- */
    lit_soc_init(&soc);
    check(lit_soc_load_words(&soc, 0, code, a.n), "code loads");
    check(lit_soc_load(&soc, MSG0_ADDR, msg0, sizeof msg0), "msg0 loads");
    check(lit_soc_load(&soc, MSG1_ADDR, msg1, sizeof msg1), "msg1 loads");
    check(lit_soc_load(&soc, MSG2_ADDR, msg2, sizeof msg2), "msg2 loads");

    lit_soc_boot(&soc, 0);
    check(lit_soc_hart_running(&soc, 0), "hart 0 is running");
    check(!lit_soc_hart_running(&soc, 1), "hart 1 starts halted");

    rc = lit_soc_run(&soc, 200000);
    check(rc == LIT_SOC_RUN_EXITED, "guest powers off");
    check(lit_soc_powered_off(&soc), "powered_off is set");
    check(lit_soc_exit_code(&soc) == EXIT_CODE, "exit code matches");
    check(!lit_soc_hart_running(&soc, 1), "hart 1 halted itself");
    check(lit_soc_ticks(&soc) > 0, "timer advanced");
    check(m_get_reg(&soc.cpu, 0, 0) == 1, "graph keeps V[0] = 1");
    check(m_get_reg(&soc.cpu, 1, 0) == 0, "graph keeps other slots at 0");
    check(m_get_reg(&soc.cpu, 2, 0) == 0, "graph state is one-hot");
    check(m_get_reg(&soc.cpu, 0, 1) == 0, "graph src of slot 0 is 0");
    check(m_get_reg(&soc.cpu, 5, 1) == 5, "identity map survives");

    got = lit_soc_console_read(&soc, out, sizeof out - 1);
    out[got] = '\0';
    check(got == strlen("hart 0: boot\nhart 1: online\nsoc: ok\n"),
          "console length matches");
    check(strcmp(out, "hart 0: boot\nhart 1: online\nsoc: ok\n") == 0,
          "console contents match");
    check(lit_soc_console_available(&soc) == 0, "console drained");

    printf("%s", out);
    printf("boot_demo: exit=%u ticks=%llu %s\n",
           lit_soc_exit_code(&soc),
           (unsigned long long)lit_soc_ticks(&soc),
           failures == 0 ? "ok" : "FAILED");
    return failures == 0 ? 0 : 1;
}
