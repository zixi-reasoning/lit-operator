/*
 * linux_mode_check — the Linux register-ABI gate.
 *
 * Native LIT guests keep the graph in x0..x3.  A Linux kernel needs
 * x0..x3 for arguments and returns, so a Linux-mode vCPU moves the graph
 * to shadow slots and leaves the A64 register file alone.  This check
 * proves both halves and that the shadow graph still advances.
 */

#include "lit.h"
#include "lit_soc.h"

#include <stdio.h>

static LitSoc soc;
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

static void put_words(uint64_t addr, const uint32_t *words, int n) {
    if (!lit_soc_load_words(&soc, addr, words, n)) {
        ++failures;
        printf("FAIL load at 0x%llx\n", (unsigned long long)addr);
    }
}

int main(void) {
    uint32_t words[8];
    uint64_t base = 0x10000;
    M *c0;

    printf("linux_mode_check: x0..x3 as ordinary registers\n");
    m_clear(&m);
    m_set_linux_mode(&m, 1);
    m_graph_init(&m);
    for (int i = 0; i < LIT_N; ++i)
        (void)m_graph_set_edge(&m, i, (uint32_t)((i + LIT_N - 1) % LIT_N), 1);
    m.g_v[0] = 1;
    for (int l = 0; l < LIT_N; ++l) {
        m_set_reg(&m, l, 0, 10);
        m_set_reg(&m, l, 1, 20);
        m_set_reg(&m, l, 2, 30);
        m_set_reg(&m, l, 3, 40);
    }
    m_broadcast(&m, lit_a64_add_imm(1, 0, 0, 5, 0));
    m_step(&m);
    ck(m_get_reg(&m, 0, 0) == 15, "x0 keeps A64 result",
       m_get_reg(&m, 0, 0), 15);
    ck(m_get_reg(&m, 0, 1) == 20, "x1 untouched",
       m_get_reg(&m, 0, 1), 20);
    ck(m_get_reg(&m, 0, 2) == 30, "x2 untouched",
       m_get_reg(&m, 0, 2), 30);
    ck(m_get_reg(&m, 0, 3) == 40, "x3 untouched",
       m_get_reg(&m, 0, 3), 40);
    ck(m.g_v[1] == 1, "shadow graph moved", m.g_v[1], 1);
    ck(m.g_v[0] == 0, "shadow old slot cleared", m.g_v[0], 0);

    /* SoC boot selects the Linux ABI for every vCPU and still seeds the
     * shadow one-hot graph. */
    lit_soc_init(&soc);
    words[0] = lit_a64_movz(1, 0, 7, 0);
    words[1] = lit_a64_add_imm(1, 1, 0, 1, 0);
    words[2] = lit_a64_add_imm(1, 2, 1, 1, 0);
    words[3] = lit_a64_add_imm(1, 3, 2, 1, 0);
    words[4] = lit_a64_hlt(0);
    put_words(base, words, 5);
    lit_soc_boot_linux(&soc, base);
    c0 = lit_soc_cpu(&soc, 0);
    ck(m_linux_mode(c0) == 1, "SoC selects Linux mode",
       m_linux_mode(c0), 1);
    ck(c0->x[0][LIT_GRAPH_V] == 0, "x0 starts zero", c0->x[0][0], 0);
    ck(c0->g_v[0] == 1, "shadow V0 seeded", c0->g_v[0], 1);
    ck(m_linux_mode(lit_soc_cpu(&soc, 1)) == 1,
       "all vCPUs use Linux mode",
       m_linux_mode(lit_soc_cpu(&soc, 1)), 1);
    (void)lit_soc_run(&soc, 100);
    ck(m_get_reg(c0, 0, 0) == 7, "guest x0", m_get_reg(c0, 0, 0), 7);
    ck(m_get_reg(c0, 0, 1) == 8, "guest x1", m_get_reg(c0, 0, 1), 8);
    ck(m_get_reg(c0, 0, 2) == 9, "guest x2", m_get_reg(c0, 0, 2), 9);
    ck(m_get_reg(c0, 0, 3) == 10, "guest x3", m_get_reg(c0, 0, 3), 10);
    ck(c0->g_v[0] == 1, "shadow graph survives guest",
       c0->g_v[0], 1);

    printf("%d checks, %d failures\n", checks, failures);
    printf("Linux register ABI: %s\n",
           failures == 0 ? "MET" : "NOT MET");
    return failures == 0 ? 0 : 1;
}
