/* addr_probe.c - M0.1 acceptance gate: an 8 GiB guest RAM on a 64-bit CPU.
 *
 * The probe attaches a real 8 GiB MAP_NORESERVE buffer to the bare M,
 * then proves four things at addresses above 4 GiB:
 *
 *   1. attach: m_attach_memory() no longer rejects the buffer;
 *   2. data: a high store does not alias the 32-bit-truncated address;
 *   3. fetch: high-PC MOVZ+HLT executes on all 128 harts;
 *   4. control flow: a high-PC B target, ADRP plus STR/LDR, an SVC
 *      vector, and ERET all reach high addresses without truncation.
 *
 * Exit status: 0 MET, 1 NOT MET, 77 SKIP (host cannot reserve 8 GiB).
 * The M0.3 (MMIO relocation) line reports whether the device window now
 * sits at 8 GiB; it is informational and does not change this exit status.
 *
 * Build and run:
 *   ./sw/build.sh
 *   cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude \
 *      tools/addr_probe.c lib/liblit.a -o /tmp/addr_probe
 *   /tmp/addr_probe
 */

#define _DEFAULT_SOURCE

#include "lit.h"
#include "lit_soc.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif
#ifndef MAP_NORESERVE
#define MAP_NORESERVE 0
#endif

#define RAM_BYTES  (8ull * 1024ull * 1024ull * 1024ull)
#define HIGH_DATA  0x100001000ull
#define TOP_DATA   0x1FFFFFFF8ull
#define HIGH_CODE  0x140002340ull
#define LOW_CODE   ((uint32_t)HIGH_CODE)     /* 32-bit-truncation trap */
#define CPU_DATA   0x100000000ull
#define PATTERN    0xDEADBEEFCAFEF00Dull
#define SENTINEL   0x0123456789ABCDEFull
#define LOW_SENT   0x1111222233334444ull

static M m;
static int failures;

static void check(int cond, const char *what) {
    if (!cond) {
        printf("FAIL: %s\n", what);
        ++failures;
    }
}

static int put_words(uint64_t addr, const uint32_t *words, int n) {
    for (int i = 0; i < n; ++i) {
        if (!m_mem_write(&m, addr + (uint64_t)i * 4u, 4, words[i]))
            return 0;
    }
    return 1;
}

static int run_all_at(uint64_t entry, uint64_t limit, uint64_t *steps_out) {
    m_reset(&m);
    m_set_pc(&m, entry);
    *steps_out = m_run(&m, limit);
    return m_done(&m) != 0;
}

/* If any PC, fetch-window base, or fall-through path truncates to 32
 * bits, execution lands on this low-code trap and writes 0xDEAD to x4,
 * which cannot match any of the expected high-address results. */
static void arm_low_trap(void) {
    const uint32_t trap[2] = {
        lit_a64_movz(1, 4, 0xDEAD, 0),
        lit_a64_hlt(0)
    };

    check(put_words(LOW_CODE, trap, 2), "arm low-PC truncation trap");
}

/* Program A: MOVZ x4, #0x1234 ; HLT.  This is the basic high-PC fetch. */
static void test_high_fetch(void) {
    const uint32_t words[2] = {
        lit_a64_movz(1, 4, 0x1234, 0),
        lit_a64_hlt(0)
    };
    uint64_t steps = 0;
    int all_pc = 1;
    int all_x4 = 1;

    check(put_words(HIGH_CODE, words, 2), "write high MOVZ+HLT program");
    check(run_all_at(HIGH_CODE, 8, &steps), "MOVZ+HLT reaches done");
    for (int c = 0; c < LIT_N; ++c) {
        if (m_get_pc(&m) != HIGH_CODE + 4u)
            all_pc = 0;
        if (m_get_reg(&m, c, 4) != 0x1234u)
            all_x4 = 0;
    }
    check(steps == 2, "MOVZ+HLT takes two cycles");
    check(all_pc, "every PC is HIGH_CODE+4 after HLT");
    check(all_x4, "every hart executed the high MOVZ");
    printf("high PC MOVZ+HLT @ 0x%llx: steps=%llu done=%d pc=0x%llx "
           "x4=0x%llx all=%s\n",
           (unsigned long long)HIGH_CODE,
           (unsigned long long)steps, m_done(&m),
           (unsigned long long)m_get_pc(&m),
           (unsigned long long)m_get_reg(&m, 0, 4),
           (all_pc && all_x4) ? "128/128" : "MISMATCH");
}

/* Program B: B +8 ; MOVZ x4,#0x0BAD ; MOVZ x4,#0x5A5A ; HLT.
 * A high branch target must not be rejected at the old 4 GiB boundary. */
static void test_high_branch(void) {
    const uint32_t words[4] = {
        lit_a64_b(8),
        lit_a64_movz(1, 4, 0x0BAD, 0),
        lit_a64_movz(1, 4, 0x5A5A, 0),
        lit_a64_hlt(0)
    };
    uint64_t steps = 0;
    int all_pc = 1;
    int all_x4 = 1;

    check(put_words(HIGH_CODE, words, 4), "write high B program");
    check(run_all_at(HIGH_CODE, 8, &steps), "high B reaches done");
    for (int c = 0; c < LIT_N; ++c) {
        if (m_get_pc(&m) != HIGH_CODE + 12u)
            all_pc = 0;
        if (m_get_reg(&m, c, 4) != 0x5A5Au)
            all_x4 = 0;
    }
    check(steps == 3, "B+MOVZ+HLT takes three cycles");
    check(all_pc, "every PC is HIGH_CODE+12 after the branch path");
    check(all_x4, "the branch skipped the 0x0BAD arm on every hart");
    printf("high PC B+8 @ 0x%llx: steps=%llu done=%d pc=0x%llx "
           "x4=0x%llx all=%s\n",
           (unsigned long long)HIGH_CODE,
           (unsigned long long)steps, m_done(&m),
           (unsigned long long)m_get_pc(&m),
           (unsigned long long)m_get_reg(&m, 0, 4),
           (all_pc && all_x4) ? "128/128" : "MISMATCH");
}

/* Program C: ADRP x4,#:pg:CPU_DATA ; MOVZ x5,#0xBEEF ;
 *             STR x5,[x4] ; LDR x6,[x4] ; HLT.
 * The low-RAM sentinel catches an effective address truncated to 32 bits. */
static void test_high_adrp_mem(void) {
    uint32_t adrp = lit_a64_adrp(4, HIGH_CODE, CPU_DATA);
    uint32_t words[5];
    uint64_t steps = 0;
    uint64_t v = 0;
    int all_pc = 1;
    int all_addr = 1;
    int all_data = 1;
    int low_ok;

    check(adrp != 0, "ADRP encodes a high-PC page delta");
    words[0] = adrp;
    words[1] = lit_a64_movz(1, 5, 0xBEEF, 0);
    words[2] = lit_a64_str_imm(3, 5, 4, 0);
    words[3] = lit_a64_ldr_imm(3, 6, 4, 0);
    words[4] = lit_a64_hlt(0);

    check(m_mem_write(&m, 0, 8, SENTINEL), "seed low RAM sentinel");
    check(put_words(HIGH_CODE, words, 5), "write high ADRP/STR/LDR program");
    check(run_all_at(HIGH_CODE, 8, &steps), "ADRP/STR/LDR reaches done");
    for (int c = 0; c < LIT_N; ++c) {
        if (m_get_pc(&m) != HIGH_CODE + 16u)
            all_pc = 0;
        if (m_get_reg(&m, c, 4) != CPU_DATA)
            all_addr = 0;
        if (m_get_reg(&m, c, 6) != 0xBEEFu)
            all_data = 0;
    }
    check(steps == 5, "ADRP/STR/LDR/HLT takes five cycles");
    check(all_pc, "every PC is HIGH_CODE+16 after the program");
    check(all_addr, "ADRP formed the high CPU_DATA address on every hart");
    check(all_data, "LDR read back the stored value on every hart");
    check(m_mem_read(&m, CPU_DATA, 8, &v) && v == 0xBEEFu,
          "the high store landed at CPU_DATA");
    low_ok = m_mem_read(&m, 0, 8, &v) && v == SENTINEL;
    check(low_ok, "the high store did not alias address 0");
    printf("high PC ADRP/STR/LDR @ 0x%llx: steps=%llu done=%d pc=0x%llx "
           "x4=0x%llx x6=0x%llx all=%s, low RAM @ 0x0 %s\n",
           (unsigned long long)HIGH_CODE,
           (unsigned long long)steps, m_done(&m),
           (unsigned long long)m_get_pc(&m),
           (unsigned long long)m_get_reg(&m, 0, 4),
           (unsigned long long)m_get_reg(&m, 0, 6),
           (all_pc && all_addr && all_data) ? "128/128" : "MISMATCH",
           low_ok ? "intact" : "CLOBBERED");
}

/* SVC at a high PC must take the vector at VBAR_EL1 + 0x200 > 4 GiB.
 * The handler reads the SVC's ELR with MRS, overwrites ELR_EL1 with a
 * high return address using MSR, and ERETs there. */
static void test_high_exception(void) {
    const uint64_t vbar = 0x100000800ull;      /* 0x800-aligned */
    const uint64_t handler = vbar + 0x200u;    /* 0x100000A00 */
    const uint64_t return_pc = 0x100001000ull;
    const uint32_t svc_prog[2] = {
        lit_a64_svc(0),
        lit_a64_hlt(0)
    };
    const uint32_t return_prog[2] = {
        lit_a64_movz(1, 7, 0x77, 0),
        lit_a64_hlt(0)
    };
    uint32_t mov[4];
    uint32_t handler_prog[8];
    uint32_t n;
    int hn = 0;
    uint64_t steps = 0;
    int all = 1;

    n = lit_a64_mov_imm(1, 9, return_pc, mov, 4);
    check(n >= 1 && n <= 4, "encode the high ERET target");
    handler_prog[hn++] = lit_a64_mrs(6, LIT_SR_ELR_EL1);
    for (uint32_t i = 0; i < n; ++i)
        handler_prog[hn++] = mov[i];
    handler_prog[hn++] = lit_a64_msr(9, LIT_SR_ELR_EL1);
    handler_prog[hn++] = lit_a64_eret();
    handler_prog[hn++] = lit_a64_hlt(0);

    check(put_words(HIGH_CODE, svc_prog, 2), "write high SVC program");
    check(put_words(handler, handler_prog, hn), "write high vector handler");
    check(put_words(return_pc, return_prog, 2), "write high ERET target");
    m_reset(&m);
    m_set_vbar(&m, vbar);
    m_set_pc(&m, HIGH_CODE);
    steps = m_run(&m, 16);
    for (int c = 0; c < LIT_N; ++c) {
        if (m_get_pc(&m) != return_pc + 4u
            || m_get_reg(&m, c, 6) != HIGH_CODE + 4u
            || m_get_reg(&m, c, 7) != 0x77u
            || m_get_esr(&m) != (((uint64_t)0x15u << 26) | (1ull << 25)))
            all = 0;
    }
    check(steps == 8, "SVC/MRS/MSR/ERET path takes eight cycles");
    check(m_done(&m) == 1, "the high exception path halts");
    check(all, "SVC took VBAR+0x200, MRS saw ELR, ERET reached high RAM");
    printf("high PC SVC/ERET: vbar=0x%llx vector=0x%llx steps=%llu "
           "done=%d pc=0x%llx x6=0x%llx x7=0x%llx all=%s\n",
           (unsigned long long)vbar, (unsigned long long)handler,
           (unsigned long long)steps, m_done(&m),
           (unsigned long long)m_get_pc(&m),
           (unsigned long long)m_get_reg(&m, 0, 6),
           (unsigned long long)m_get_reg(&m, 0, 7),
           all ? "128/128" : "MISMATCH");
}

static void test_high_data(void) {
    uint64_t high_v = 0;
    uint64_t low_v = 0;
    uint64_t top_v = 0;
    int high_ok;
    int low_ok;
    int top_ok;

    /* A 32-bit truncation of HIGH_DATA is 0x1000.  Seed that low alias
     * with a different value; the high write must not touch it. */
    check(m_mem_write(&m, 0x1000, 8, LOW_SENT), "seed low alias");
    check(m_mem_write(&m, HIGH_DATA, 8, PATTERN), "write high data");
    high_ok = m_mem_read(&m, HIGH_DATA, 8, &high_v) && high_v == PATTERN;
    low_ok = m_mem_read(&m, 0x1000, 8, &low_v) && low_v == LOW_SENT;
    check(high_ok, "read back high data");
    check(low_ok, "low alias survived the high write");
    printf("high data @ 0x%llx = 0x%llx (alias @ 0x1000 %s)\n",
           (unsigned long long)HIGH_DATA, (unsigned long long)high_v,
           low_ok ? "intact" : "CLOBBERED");

    check(m_mem_write(&m, TOP_DATA, 8, SENTINEL), "write last 8 bytes of RAM");
    top_ok = m_mem_read(&m, TOP_DATA, 8, &top_v) && top_v == SENTINEL;
    check(top_ok, "read last 8 bytes of RAM");
    printf("top data @ 0x%llx = 0x%llx\n",
           (unsigned long long)TOP_DATA, (unsigned long long)top_v);
}

int main(void) {
    void *ram;
    int attached;

    printf("addr_probe: M0.1 64-bit guest-RAM acceptance\n");
    printf("sizeof(M) = %zu bytes\n", sizeof(M));
    printf("sizeof(LitSoc) = %zu bytes\n", sizeof(LitSoc));
    printf("LIT_SOC_RAM_SIZE = %u MiB\n",
           (unsigned)(LIT_SOC_RAM_SIZE >> 20));
    printf("LIT_SOC_UART_BASE = 0x%llx\n",
           (unsigned long long)LIT_SOC_UART_BASE);
    printf("target = 8 GiB (0x%llx)\n", (unsigned long long)RAM_BYTES);

    /* M0.3 is an address-map claim, independent of whether this host can
     * reserve the 8 GiB buffer.  Report it before any early return. */
    {
        int m03_met = LIT_SOC_UART_BASE == 0x200000000ull
                   && RAM_BYTES <= LIT_SOC_UART_BASE;

        printf("M0.3 MMIO relocation: %s "
               "(UART base 0x%llx, expected 0x200000000; "
               "RAM top 0x%llx %s UART base)\n",
               m03_met ? "MET" : "NOT MET",
               (unsigned long long)LIT_SOC_UART_BASE,
               (unsigned long long)(RAM_BYTES - 1),
               RAM_BYTES > LIT_SOC_UART_BASE ? ">" : "<=");
    }

    if (sizeof(void *) < 8 || sizeof(size_t) < 8) {
        printf("host: not 64-bit\n");
        printf("M0.1 status: SKIP (host is not 64-bit)\n");
        return 77;
    }
    printf("host: 64-bit\n");

    ram = mmap(NULL, (size_t)RAM_BYTES, PROT_READ | PROT_WRITE,
               MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (ram == MAP_FAILED) {
        printf("mmap(8 GiB, MAP_NORESERVE): SKIP (%s)\n", strerror(errno));
        printf("M0.1 status: SKIP (cannot reserve 8 GiB)\n");
        return 77;
    }
    printf("mmap(8 GiB, MAP_NORESERVE): ok\n");

    m_clear(&m);
    attached = m_attach_memory(&m, ram, RAM_BYTES, 0, 0, 0);
    if (!attached || m.mem_size != RAM_BYTES) {
        printf("m_attach_memory(8 GiB): %s\n",
               attached ? "accepted with wrong size" : "REJECTED");
        check(0, "m_attach_memory must accept an 8 GiB buffer");
        goto finish;
    }
    printf("m_attach_memory(8 GiB): accepted (mem_size=0x%llx)\n",
           (unsigned long long)m.mem_size);

    arm_low_trap();
    test_high_data();
    test_high_fetch();
    test_high_branch();
    test_high_adrp_mem();
    test_high_exception();

finish:
    printf("M0.1 status: %s\n", failures == 0 ? "MET" : "NOT MET");

    m_detach_memory(&m);
    munmap(ram, (size_t)RAM_BYTES);
    return failures == 0 ? 0 : 1;
}
