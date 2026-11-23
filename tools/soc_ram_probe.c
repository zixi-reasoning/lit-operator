/* soc_ram_probe.c - M0.2/M0.3 acceptance gate: external RAM and the
 * relocated MMIO board map on the LitSoc.
 *
 * The probe exercises the seam from both sides:
 *
 *   1. the native 1 MiB fallback still boots, runs, and reports the
 *      documented syscon values;
 *   2. attach rejects a NULL machine or buffer, zero or undersized
 *      buffers, misaligned pointers and sizes, oversized buffers, the
 *      inline fallback itself, and a second attachment while one is
 *      live, always leaving the current binding unchanged;
 *   3. a real 2 MiB host buffer holds the program and data above the
 *      fallback; the CPU fetches from it, stores into it, boots with
 *      stacks derived from its size, and keeps MMIO at the 8 GiB
 *      boundary working;
 *   4. the ELF loader uses the runtime image limit (size - 256 KiB)
 *      but still validates every PT_LOAD before writing;
 *   5. detach and lit_soc_init restore the fallback without clearing
 *      the host buffer;
 *   6. two LitSoc instances keep separate attachments;
 *   7. if the host can reserve 8 GiB, the exact attach cap is accepted,
 *      the top of RAM is usable, and the first MMIO page still responds.
 *
 * Exit status: 0 MET, 1 NOT MET, 77 means every check that could run
 * passed but the host could not reserve 8 GiB, so the exact-cap branch
 * is explicitly unverified.  Any failure is NOT MET and exit 1 even on
 * such a host.
 *
 * Build:
 *   ./sw/build.sh
 *   cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude \
 *      tools/soc_ram_probe.c lib/liblit.a -o /tmp/soc_ram_probe
 *   /tmp/soc_ram_probe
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

#define EXT_BYTES   (2u << 20)
#define GIANT_BYTES ((size_t)LIT_SOC_RAM_ATTACH_MAX)
#define PATTERN     0xDEADBEEFCAFEF00Dull
#define PATTERN2    0x0123456789ABCDEFull

static LitSoc soc;
static LitSoc soc2;

/* Host RAM must be page aligned.  The explicit alignment also makes the
 * bad-pointer test unambiguous. */
static _Alignas(4096) uint8_t ext_ram[EXT_BYTES];
static _Alignas(4096) uint8_t other_ram[EXT_BYTES];

static int checks;
static int failures;

static uint64_t stack_limit(uint64_t size) {
    uint64_t slots;

    if (size <= LIT_SOC_IMAGE_MIN)
        return 0;
    slots = (size - LIT_SOC_IMAGE_MIN) / LIT_SOC_STACK_VCPU;
    if (slots > LIT_SOC_VCPUS)
        slots = LIT_SOC_VCPUS;
    return size - slots * LIT_SOC_STACK_VCPU;
}

#define CHECK(cond) do {                                              \
    ++checks;                                                         \
    if (!(cond)) {                                                    \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);        \
        ++failures;                                                   \
    }                                                                 \
} while (0)

#define CHECK_EQ(a, b) do {                                           \
    unsigned long long va_ = (unsigned long long)(a);                 \
    unsigned long long vb_ = (unsigned long long)(b);                 \
    ++checks;                                                         \
    if (va_ != vb_) {                                                 \
        printf("FAIL %s:%d: %s = 0x%llx, expected 0x%llx\n",          \
               __FILE__, __LINE__, #a, va_, vb_);                     \
        ++failures;                                                   \
    }                                                                 \
} while (0)

static void put16le(uint8_t *p, size_t at, uint16_t v);
static void put32le(uint8_t *p, size_t at, uint32_t v);
static void put64le(uint8_t *p, size_t at, uint64_t v);
static void make_elf(uint8_t *img);

static uint64_t syscon(LitSoc *s, uint64_t off) {
    uint64_t v = 0;

    CHECK(m_mem_read(&s->cpu, LIT_SOC_SYSCON_BASE + off, 4, &v));
    return v;
}

/* Read a syscon word with an 8-byte access.  This is the ABI a guest
 * needs when the active RAM size no longer fits in 32 bits.  The check
 * itself does not need a large mapping; test_external exercises it on
 * the 2 MiB binding, so a host that cannot reserve 8 GiB still covers
 * the access width. */
static uint64_t syscon64(LitSoc *s, uint64_t off) {
    uint64_t v = 0;

    CHECK(m_mem_read(&s->cpu, LIT_SOC_SYSCON_BASE + off, 8, &v));
    return v;
}

/* mov_imm x9, base ; movz w10, #'X' ; strb w10,[x9] ;
 * mov_imm x9, exit ; movz w10, #code ; str w10,[x9] ; hlt.
 * The program uses x9/x10 only, never the graph quartet. */
static int emit_uart_exit(uint32_t *w, uint32_t code) {
    uint32_t buf[4];
    uint32_t k;
    int n = 0;

    k = lit_a64_mov_imm(1, 9, LIT_SOC_UART_BASE, buf, 4);
    if (k == 0)
        return 0;
    for (uint32_t i = 0; i < k; ++i)
        w[n++] = buf[i];
    w[n++] = lit_a64_movz(0, 10, 'X', 0);
    w[n++] = lit_a64_str_imm(0, 10, 9, 0);

    k = lit_a64_mov_imm(1, 9, LIT_SOC_EXIT_BASE, buf, 4);
    if (k == 0)
        return 0;
    for (uint32_t i = 0; i < k; ++i)
        w[n++] = buf[i];
    w[n++] = lit_a64_movz(1, 10, (uint16_t)code, 0);
    w[n++] = lit_a64_str_imm(2, 10, 9, 0);
    w[n++] = lit_a64_hlt(0);
    return n;
}

/* Run the UART/poweroff program at `entry`, then check the transcript,
 * exit code, and tick count.  Seven instructions execute before the
 * poweroff store stops every hart; HLT stays pending. */
static void run_uart_exit(LitSoc *s, uint64_t entry) {
    uint32_t prog[16];
    char buf[256];
    int n = emit_uart_exit(prog, 0x600Du);
    int all_x = 1;

    CHECK(n > 0);
    CHECK(lit_soc_load_words(s, entry, prog, n));
    lit_soc_boot(s, entry);
    /* The shared program is the broadcast: all 128 lanes execute it,
     * so the UART receives one byte per lane. */
    CHECK_EQ(lit_soc_run(s, 64), LIT_SOC_RUN_EXITED);
    CHECK(lit_soc_powered_off(s));
    CHECK_EQ(lit_soc_exit_code(s), 0x600Du);
    CHECK_EQ(lit_soc_ticks(s), 7u);
    CHECK_EQ(lit_soc_console_available(s), LIT_N);
    CHECK_EQ(lit_soc_console_read(s, buf, sizeof buf), LIT_N);
    for (int i = 0; i < LIT_N; ++i)
        if (buf[i] != 'X')
            all_x = 0;
    CHECK(all_x);
}

static void test_sizes(void) {
    CHECK_EQ(sizeof(M), 127800u);
    CHECK_EQ(sizeof(LitSoc), 17486000u);
    CHECK_EQ(LIT_SOC_UART_BASE, 0x200000000ull);
    CHECK_EQ(LIT_SOC_TIMER_BASE, 0x200001000ull);
    CHECK_EQ(LIT_SOC_HART_BASE, 0x200002000ull);
    CHECK_EQ(LIT_SOC_EXIT_BASE, 0x200003000ull);
    CHECK_EQ(LIT_SOC_SYSCON_BASE, 0x200004000ull);
    CHECK_EQ(LIT_SOC_RAM_ATTACH_MAX, 0x200000000ull);
    CHECK_EQ(LIT_SOC_VERSION, 7u);
    CHECK_EQ(LIT_SOC_VCPUS, 128u);
    CHECK_EQ(LIT_SOC_RAM_ATTACH_MAX, LIT_SOC_UART_BASE);
    CHECK_EQ(LIT_SOC_RAM_ATTACH_ALIGN, LIT_SOC_DEVICE_WINDOW);
    /* Fixed UMA smoke: one 8 GiB die, 2^7 = 128 B/cycle, RAM ends exactly
     * at the first MMIO page. */
    CHECK_EQ(LIT_SOC_MEM_DIE_SIZE, 8ull << 30);
    CHECK_EQ(LIT_SOC_MEM_DIES, 1u);
    CHECK_EQ(LIT_SOC_MEM_SIZE, LIT_SOC_UART_BASE);
    CHECK_EQ(LIT_SOC_MEM_BW_LOG2, 7u);
    CHECK_EQ(LIT_SOC_RAM_ATTACH_MAX, LIT_SOC_MEM_SIZE);
}

static void test_default_and_rejections(void) {
    uint8_t marker = 0;
    uint8_t *fallback;

    lit_soc_init(&soc);
    fallback = soc.ram;

    CHECK(lit_soc_ram(&soc) == fallback);
    CHECK_EQ(lit_soc_ram_size(&soc), LIT_SOC_RAM_SIZE);
    CHECK_EQ(lit_soc_image_limit(&soc), LIT_SOC_IMAGE_LIMIT);
    CHECK_EQ(syscon(&soc, LIT_SOC_SYSCON_RAM), LIT_SOC_RAM_SIZE);
    CHECK_EQ(syscon(&soc, LIT_SOC_SYSCON_LIMIT), LIT_SOC_IMAGE_LIMIT);
    CHECK_EQ(syscon(&soc, LIT_SOC_SYSCON_HARTS), LIT_SOC_VCPUS);
    CHECK_EQ(m_get_sp(&soc.cpu, 0), LIT_SOC_RAM_SIZE);
    CHECK_EQ(m_get_sp(&soc.cpu, 127),
             LIT_SOC_RAM_SIZE - 127u * LIT_SOC_STACK_SIZE);

    /* All 128 vCPU words are live.  vCPU 1 starts stopped; the fallback
     * has three per-vCPU stack regions, so vCPU 1 is startable. */
    {
        uint64_t v = 1;

        CHECK(m_mem_read(&soc.cpu,
                         LIT_SOC_HART_BASE + LIT_SOC_HART_ENTRY(1),
                         4, &v));
        CHECK_EQ(v, 0u);
        CHECK(!lit_soc_hart_running(&soc, 1));
        CHECK(m_mem_write(&soc.cpu,
                          LIT_SOC_HART_BASE + LIT_SOC_HART_ENTRY(1),
                          4, 0x1000u));
        CHECK(lit_soc_hart_running(&soc, 1));
        CHECK_EQ(lit_soc_hart_entry(&soc, 1), 0x1000u);
        lit_soc_stop_hart(&soc, 1);
        CHECK(!lit_soc_hart_running(&soc, 1));
        CHECK_EQ(lit_soc_hart_entry(&soc, 1), 0u);
    }

    /* Every rejected attachment must leave the fallback binding in
     * place. */
    CHECK_EQ(lit_soc_attach_ram(0, ext_ram, EXT_BYTES),
             LIT_SOC_RAM_BAD_ARG);
    CHECK_EQ(lit_soc_attach_ram(&soc, 0, EXT_BYTES),
             LIT_SOC_RAM_BAD_ARG);
    CHECK_EQ(lit_soc_attach_ram(&soc, ext_ram, 0),
             LIT_SOC_RAM_TOO_SMALL);
    CHECK_EQ(lit_soc_attach_ram(&soc, ext_ram + 1, EXT_BYTES),
             LIT_SOC_RAM_BAD_ALIGN);
    CHECK_EQ(lit_soc_attach_ram(&soc, ext_ram, EXT_BYTES + 1),
             LIT_SOC_RAM_BAD_ALIGN);
    CHECK_EQ(lit_soc_attach_ram(&soc, ext_ram,
                                LIT_SOC_RAM_SIZE - 4096u),
             LIT_SOC_RAM_TOO_SMALL);
    CHECK_EQ(lit_soc_attach_ram(&soc, ext_ram,
                                LIT_SOC_RAM_ATTACH_MAX + 4096u),
             LIT_SOC_RAM_TOO_LARGE);
    CHECK_EQ(lit_soc_attach_ram(&soc, fallback, LIT_SOC_RAM_SIZE),
             LIT_SOC_RAM_BAD_ARG);
    CHECK(lit_soc_ram(&soc) == fallback);
    CHECK_EQ(lit_soc_ram_size(&soc), LIT_SOC_RAM_SIZE);

    /* Null accessors are safe. */
    CHECK(lit_soc_ram(0) == 0);
    CHECK_EQ(lit_soc_ram_size(0), 0);
    CHECK_EQ(lit_soc_image_limit(0), 0);
    lit_soc_detach_ram(0);

    /* The fallback is a real machine, not just storage. */
    run_uart_exit(&soc, 0x30000);

    /* A zeroed or hand-built LitSoc still normalizes to the fallback. */
    memset(&soc2, 0, sizeof soc2);
    CHECK(lit_soc_ram(&soc2) == soc2.ram);
    CHECK_EQ(lit_soc_ram_size(&soc2), LIT_SOC_RAM_SIZE);
    marker = 0x5A;
    CHECK(lit_soc_load(&soc2, 0, &marker, 1));
    CHECK_EQ(soc2.ram[0], 0x5A);
    (void)marker;
}

static void test_external(void) {
    uint32_t prog[16];
    uint32_t w = 0x11223344u;
    uint8_t b = 0;
    uint64_t v = 0;
    uint64_t limit;
    int n;
    int all_bytes = 1;

    lit_soc_init(&soc);
    CHECK_EQ(lit_soc_attach_ram(&soc, ext_ram, EXT_BYTES),
             LIT_SOC_RAM_OK);
    CHECK(lit_soc_ram(&soc) == ext_ram);
    CHECK_EQ(lit_soc_ram_size(&soc), EXT_BYTES);
    limit = stack_limit((uint64_t)EXT_BYTES);
    CHECK_EQ(lit_soc_image_limit(&soc), limit);
    CHECK_EQ(syscon(&soc, LIT_SOC_SYSCON_RAM), EXT_BYTES);
    CHECK_EQ(syscon(&soc, LIT_SOC_SYSCON_LIMIT), limit);
    /* The 8-byte syscon access is tested even on a host that later
     * cannot reserve 8 GiB: the ABI does not depend on the mapping. */
    CHECK_EQ(syscon64(&soc, LIT_SOC_SYSCON_RAM), EXT_BYTES);
    CHECK_EQ(syscon64(&soc, LIT_SOC_SYSCON_LIMIT), limit);

    /* A second attach is refused without disturbing the first. */
    other_ram[0] = 0xA5u;
    CHECK_EQ(lit_soc_attach_ram(&soc, other_ram, EXT_BYTES),
             LIT_SOC_RAM_BUSY);
    CHECK(lit_soc_ram(&soc) == ext_ram);
    CHECK_EQ(lit_soc_ram_size(&soc), EXT_BYTES);
    CHECK_EQ(other_ram[0], 0xA5u);

    /* Boot recomputes stacks from the attached size. */
    lit_soc_boot(&soc, 0x180000);
    CHECK_EQ(m_get_sp(&soc.cpu, 0), EXT_BYTES);
    CHECK_EQ(m_get_sp(&soc.cpu, 127),
             EXT_BYTES - 127u * LIT_SOC_STACK_SIZE);

    /* Raw loads follow the attached size. */
    CHECK(lit_soc_load(&soc, EXT_BYTES, &b, 0));
    CHECK(!lit_soc_load(&soc, (uint64_t)EXT_BYTES - 1u, &b, 2));
    CHECK(!lit_soc_load(&soc, (uint64_t)EXT_BYTES + 1u, &b, 0));
    CHECK(lit_soc_load_words(&soc, (uint64_t)EXT_BYTES - 4u, &w, 1));
    CHECK(!lit_soc_load_words(&soc, (uint64_t)EXT_BYTES - 4u, &w, 2));
    CHECK(lit_soc_load_words(&soc, EXT_BYTES, 0, 0));

    /* A real program above the 1 MiB fallback: the CPU must fetch it
     * from the external buffer, and MMIO must still work at the 8 GiB
     * boundary. */
    n = emit_uart_exit(prog, 0x600Du);
    CHECK(n > 0);
    CHECK(lit_soc_load_words(&soc, 0x180000, prog, n));
    CHECK_EQ(ext_ram[0x180000], (uint8_t)prog[0]);
    CHECK_EQ(ext_ram[0x180001], (uint8_t)(prog[0] >> 8));
    lit_soc_boot(&soc, 0x180000);
    CHECK_EQ(lit_soc_run(&soc, 64), LIT_SOC_RUN_EXITED);
    CHECK_EQ(lit_soc_exit_code(&soc), 0x600Du);
    CHECK_EQ(lit_soc_ticks(&soc), 7u);
    CHECK_EQ(lit_soc_console_available(&soc), LIT_N);

    /* Data above the fallback lands in ext_ram.  Seed the fallback at
     * the 1 MiB-wrapped alias to prove there is no aliasing. */
    soc.ram[0x1F0000u & (LIT_SOC_RAM_SIZE - 1u)] = 0x11u;
    CHECK(m_mem_write(&soc.cpu, 0x1F0000, 8, PATTERN));
    for (int i = 0; i < 8; ++i) {
        if (ext_ram[0x1F0000 + i] != (uint8_t)(PATTERN >> (8 * i)))
            all_bytes = 0;
    }
    CHECK(all_bytes);
    CHECK_EQ(soc.ram[0x1F0000u & (LIT_SOC_RAM_SIZE - 1u)], 0x11u);
    CHECK(m_mem_read(&soc.cpu, 0x1F0000, 8, &v));
    CHECK_EQ(v, PATTERN);

    /* The ELF loader uses the runtime image limit and still validates
     * every PT_LOAD before writing. */
    {
        static uint8_t img[0x120];
        uint64_t entry = 0;

        /* The first segment is valid and the second one crosses the
         * runtime limit.  A loader that validated and wrote segment by
         * segment would already have copied 0x11/0x12 to 0x1000 before
         * rejecting the second, so the untouched sentinel proves the
         * validate-everything-first rule. */
        ext_ram[0x1000] = 0xEEu;
        ext_ram[0x1001] = 0xEEu;
        make_elf(img);
        put64le(img, 136, limit);           /* 2nd vaddr == image limit */
        CHECK(!lit_soc_load_elf(&soc, img, sizeof img, &entry));
        CHECK_EQ(ext_ram[0x1000], 0xEEu);   /* first segment not written */
        CHECK_EQ(ext_ram[0x1001], 0xEEu);

        make_elf(img);
        put64le(img, 80, limit - 0x20u);    /* last valid segment */
        put64le(img, 104, 0x10u);
        CHECK(lit_soc_load_elf(&soc, img, sizeof img, &entry));
        CHECK_EQ(entry, 0x2000);
        CHECK_EQ(ext_ram[limit - 0x20u], 0x11u);
        CHECK_EQ(ext_ram[limit - 0x19u], 0x18u);
        CHECK_EQ(ext_ram[limit - 0x10u], 0u);

        make_elf(img);
        put64le(img, 24, limit);            /* e_entry == image limit */
        CHECK(!lit_soc_load_elf(&soc, img, sizeof img, &entry));
    }

    /* Detach restores the fallback; the host buffer survives. */
    ext_ram[0] = 0x77u;
    lit_soc_detach_ram(&soc);
    CHECK(lit_soc_ram(&soc) == soc.ram);
    CHECK_EQ(lit_soc_ram_size(&soc), LIT_SOC_RAM_SIZE);
    CHECK_EQ(lit_soc_image_limit(&soc), LIT_SOC_IMAGE_LIMIT);
    CHECK_EQ(syscon(&soc, LIT_SOC_SYSCON_RAM), LIT_SOC_RAM_SIZE);
    CHECK_EQ(syscon(&soc, LIT_SOC_SYSCON_LIMIT), LIT_SOC_IMAGE_LIMIT);
    CHECK_EQ(ext_ram[0], 0x77u);
    run_uart_exit(&soc, 0x30000);

    /* The minimum accepted size is a usable machine: the 128 stacks
     * still fit, and detach returns to the fallback. */
    CHECK_EQ(lit_soc_attach_ram(&soc, ext_ram, LIT_SOC_RAM_SIZE),
             LIT_SOC_RAM_OK);
    CHECK(lit_soc_ram(&soc) == ext_ram);
    CHECK_EQ(lit_soc_ram_size(&soc), LIT_SOC_RAM_SIZE);
    lit_soc_boot(&soc, 0x30000);
    CHECK_EQ(m_get_sp(&soc.cpu, 0), LIT_SOC_RAM_SIZE);
    CHECK_EQ(m_get_sp(&soc.cpu, 127),
             LIT_SOC_RAM_SIZE - 127u * LIT_SOC_STACK_SIZE);
    lit_soc_detach_ram(&soc);
    CHECK(lit_soc_ram(&soc) == soc.ram);

    /* init drops a live attachment without clearing the host buffer. */
    CHECK_EQ(lit_soc_attach_ram(&soc, ext_ram, EXT_BYTES),
             LIT_SOC_RAM_OK);
    ext_ram[0x100] = 0x33u;
    lit_soc_init(&soc);
    CHECK(lit_soc_ram(&soc) == soc.ram);
    CHECK_EQ(lit_soc_ram_size(&soc), LIT_SOC_RAM_SIZE);
    CHECK_EQ(ext_ram[0x100], 0x33u);
}

static void test_two_instances(void) {
    uint64_t v = 0;

    lit_soc_init(&soc);
    lit_soc_init(&soc2);
    CHECK_EQ(lit_soc_attach_ram(&soc, ext_ram, EXT_BYTES),
             LIT_SOC_RAM_OK);
    CHECK_EQ(lit_soc_attach_ram(&soc2, other_ram, EXT_BYTES),
             LIT_SOC_RAM_OK);
    CHECK(lit_soc_ram(&soc) == ext_ram);
    CHECK(lit_soc_ram(&soc2) == other_ram);

    other_ram[0x180000] = 0xCCu;
    run_uart_exit(&soc, 0x30000);          /* low address: external RAM */
    CHECK_EQ(other_ram[0x180000], 0xCCu);

    CHECK(m_mem_write(&soc2.cpu, 0x1E0000, 8, PATTERN2));
    CHECK_EQ(other_ram[0x1E0000], (uint8_t)PATTERN2);
    CHECK(m_mem_read(&soc2.cpu, 0x1E0000, 8, &v));
    CHECK_EQ(v, PATTERN2);
    CHECK_EQ(ext_ram[0x1E0000], 0u);

    lit_soc_detach_ram(&soc);
    CHECK(lit_soc_ram(&soc) == soc.ram);
    CHECK(lit_soc_ram(&soc2) == other_ram);
    CHECK_EQ(lit_soc_ram_size(&soc2), EXT_BYTES);
    lit_soc_detach_ram(&soc2);
    CHECK(lit_soc_ram(&soc2) == soc2.ram);
}

static void test_exact_cap(int *skipped) {
    void *giant;
    uint32_t top = 0xBEEFu;
    uint64_t v = 0;
    uint64_t full = 0;
    uint8_t *ram;

    *skipped = 0;
    /* A 32-bit host cannot express an 8 GiB size_t at all; report a
     * truthful SKIP instead of an EINVAL from mmap(0). */
    if (sizeof(size_t) < 8 || sizeof(void *) < 8) {
        printf("host: not 64-bit\n");
        *skipped = 1;
        return;
    }
    giant = mmap(NULL, GIANT_BYTES, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (giant == MAP_FAILED) {
        printf("8 GiB mmap: SKIP (%s)\n", strerror(errno));
        *skipped = 1;
        return;
    }
    printf("8 GiB mmap: ok\n");
    ram = (uint8_t *)giant;

    lit_soc_init(&soc);
    CHECK_EQ(lit_soc_attach_ram(&soc, giant, LIT_SOC_RAM_ATTACH_MAX),
             LIT_SOC_RAM_OK);
    CHECK(lit_soc_ram(&soc) == ram);
    CHECK_EQ(lit_soc_ram_size(&soc), LIT_SOC_RAM_ATTACH_MAX);
    CHECK_EQ(lit_soc_image_limit(&soc),
             stack_limit(LIT_SOC_RAM_ATTACH_MAX));
    /* The 4-byte syscon fields are the low words; the 8-byte reads at
     * the same offsets carry the full 64-bit board value.  The 8-byte
     * access width itself is also covered by test_external on the
     * 2 MiB binding; this branch additionally proves that an 8 GiB
     * value survives without a 32-bit truncation. */
    CHECK_EQ(syscon(&soc, LIT_SOC_SYSCON_RAM),
             (uint32_t)LIT_SOC_RAM_ATTACH_MAX);
    CHECK_EQ(syscon(&soc, LIT_SOC_SYSCON_LIMIT),
             (uint32_t)(stack_limit(LIT_SOC_RAM_ATTACH_MAX)));
    CHECK(m_mem_read(&soc.cpu, LIT_SOC_SYSCON_BASE + LIT_SOC_SYSCON_RAM,
                     8, &full));
    CHECK_EQ(full, LIT_SOC_RAM_ATTACH_MAX);
    CHECK(m_mem_read(&soc.cpu, LIT_SOC_SYSCON_BASE + LIT_SOC_SYSCON_LIMIT,
                     8, &full));
    CHECK_EQ(full, stack_limit(LIT_SOC_RAM_ATTACH_MAX));

    /* The last word of RAM and the first MMIO page share one boundary:
     * RAM stops at 0x2_0000_0000, where the UART begins. */
    CHECK(lit_soc_load_words(&soc, LIT_SOC_RAM_ATTACH_MAX - 4u, &top, 1));
    CHECK_EQ(ram[LIT_SOC_RAM_ATTACH_MAX - 4u], 0xEFu);
    CHECK_EQ(ram[LIT_SOC_RAM_ATTACH_MAX - 3u], 0xBEu);
    CHECK(!lit_soc_load_words(&soc, LIT_SOC_RAM_ATTACH_MAX - 4u,
                              &top, 2));
    CHECK(m_mem_write(&soc.cpu, LIT_SOC_RAM_ATTACH_MAX - 16u, 8, PATTERN));
    CHECK(m_mem_read(&soc.cpu, LIT_SOC_RAM_ATTACH_MAX - 16u, 8, &v));
    CHECK_EQ(v, PATTERN);

    /* A high program still reaches the UART and poweroff ports. */
    run_uart_exit(&soc, stack_limit(LIT_SOC_RAM_ATTACH_MAX)
                        - 0x1000u);

    /* The cap is a hard boundary. */
    CHECK_EQ(lit_soc_attach_ram(&soc, giant,
                                LIT_SOC_RAM_ATTACH_MAX + 4096u),
             LIT_SOC_RAM_TOO_LARGE);
    CHECK_EQ(lit_soc_ram_size(&soc), LIT_SOC_RAM_ATTACH_MAX);

    lit_soc_detach_ram(&soc);
    CHECK(lit_soc_ram(&soc) == soc.ram);
    munmap(giant, GIANT_BYTES);
}

/* Minimal ELF64 builder: one code segment at 0x1000 (8 file bytes,
 * 0x20 memory bytes), one data segment at 0x2000 (4 file bytes, 0x10
 * memory bytes), entry 0x2000.  Copied from vm_check so this probe is
 * a standalone gate. */
static void put16le(uint8_t *p, size_t at, uint16_t v) {
    p[at + 0] = (uint8_t)v;
    p[at + 1] = (uint8_t)(v >> 8);
}

static void put32le(uint8_t *p, size_t at, uint32_t v) {
    for (int i = 0; i < 4; ++i)
        p[at + (size_t)i] = (uint8_t)(v >> (8 * i));
}

static void put64le(uint8_t *p, size_t at, uint64_t v) {
    for (int i = 0; i < 8; ++i)
        p[at + (size_t)i] = (uint8_t)(v >> (8 * i));
}

static void make_elf(uint8_t *img) {
    memset(img, 0, 0x120);
    img[0] = 0x7Fu;
    img[1] = 'E';
    img[2] = 'L';
    img[3] = 'F';
    img[4] = 2u;
    img[5] = 1u;
    img[6] = 1u;
    put16le(img, 16, 2u);                   /* ET_EXEC */
    put16le(img, 18, 183u);                 /* EM_AARCH64 */
    put32le(img, 20, 1u);
    put64le(img, 24, 0x2000);               /* e_entry */
    put64le(img, 32, 64);                   /* e_phoff */
    put16le(img, 52, 64);
    put16le(img, 54, 56);
    put16le(img, 56, 2);

    put32le(img, 64, 1u);                   /* PT_LOAD */
    put32le(img, 68, 5u);
    put64le(img, 72, 0x100);
    put64le(img, 80, 0x1000);
    put64le(img, 88, 0x1000);
    put64le(img, 96, 8);
    put64le(img, 104, 0x20);
    put64le(img, 112, 0x1000);

    put32le(img, 120, 1u);                  /* second PT_LOAD */
    put32le(img, 124, 6u);
    put64le(img, 128, 0x110);
    put64le(img, 136, 0x2000);
    put64le(img, 144, 0x2000);
    put64le(img, 152, 4);
    put64le(img, 160, 0x10);
    put64le(img, 168, 0x1000);

    for (int i = 0; i < 8; ++i)
        img[0x100 + i] = (uint8_t)(0x11 + i);
    img[0x110] = 0xAAu;
    img[0x111] = 0xBBu;
    img[0x112] = 0xCCu;
    img[0x113] = 0xDDu;
}

int main(void) {
    int giant_skipped = 0;

    printf("soc_ram_probe: M0.2/M0.3 external-RAM and board-map "
           "acceptance\n");
    printf("sizeof(M) = %zu bytes\n", sizeof(M));
    printf("sizeof(LitSoc) = %zu bytes\n", sizeof(LitSoc));
    printf("LIT_SOC_RAM_SIZE = %u MiB, attach max = 0x%llx\n",
           (unsigned)(LIT_SOC_RAM_SIZE >> 20),
           (unsigned long long)LIT_SOC_RAM_ATTACH_MAX);

    test_sizes();
    test_default_and_rejections();
    test_external();
    test_two_instances();
    test_exact_cap(&giant_skipped);

    /* One more fallback run after all external work. */
    lit_soc_init(&soc);
    run_uart_exit(&soc, 0x30000);

    printf("%d checks, %d failures\n", checks, failures);
    if (failures != 0) {
        /* A failed check is a failed gate on every host; the 8 GiB
         * branch being skipped must never mask it. */
        printf("M0.3 status: NOT MET\n");
        printf("M0.2 status: NOT MET\n");
        return 1;
    }
    if (giant_skipped) {
        printf("M0.3 status: MET (8 GiB exact-cap branch SKIPPED: "
               "unverified)\n");
        printf("M0.2 status: MET (8 GiB exact-cap branch SKIPPED: "
               "unverified)\n");
        return 77;
    }
    printf("M0.3 status: MET\n");
    printf("M0.2 status: MET\n");
    return 0;
}
