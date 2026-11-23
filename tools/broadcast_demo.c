/* broadcast_demo.c - run the one-vCPU, 128-lane broadcast guest.
 *
 * One M is one vCPU: 128 lanes share one program and one instruction
 * issue.  Every lane reads its own TPIDRRO_EL0 identity and rewrites
 * its own graph edge with lit_graph_ring_self().  No guest code writes
 * a broadcast instruction: the shared program and the machine cycle
 * are the broadcast.
 *
 * The host checks the transcript, the exit code, and that all 128
 * lanes wrote their own ring edge, so the graph is one permutation
 * built entirely by guest code.
 *
 * Build:  cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude \
 *             tools/broadcast_demo.c lib/liblit.a -o /tmp/broadcast_demo
 * Run:    /tmp/broadcast_demo [image.elf]
 *         (default image: build/guest/broadcast.elf) */

#include "lit_soc.h"

#include <stdio.h>
#include <string.h>

#define IMAGE_CAP (512u * 1024u)
#define EXIT_CODE 0x600Du
#define ENTRY_EXPECTED 0x10000u
#define HARTS 128

static LitSoc soc;                       /* 7.7 MiB: never on the stack */
static uint8_t image[IMAGE_CAP];

static int failures;

static void check(int ok, const char *what) {
    if (!ok) {
        printf("FAIL: %s\n", what);
        ++failures;
    }
}

int main(int argc, char **argv) {
    const char *path = argc > 1 ? argv[1] : "build/guest/broadcast.elf";
    static const char expect[] =
        "broadcast: vcpu group\n"
        "broadcast: 128 lanes online\n"
        "broadcast: ring live\n"
        "broadcast: ok\n";
    char out[256];
    uint64_t entry = 0;
    uint64_t got;
    long n;
    int rc;
    FILE *f;

    f = fopen(path, "rb");
    if (f == 0) {
        fprintf(stderr, "broadcast_demo: cannot open %s\n", path);
        return 2;
    }
    if (fseek(f, 0, SEEK_END) != 0 || (n = ftell(f)) <= 0
        || (unsigned long)n > IMAGE_CAP) {
        fprintf(stderr, "broadcast_demo: bad image size\n");
        fclose(f);
        return 2;
    }
    rewind(f);
    if (fread(image, 1, (size_t)n, f) != (size_t)n || ferror(f)) {
        fprintf(stderr, "broadcast_demo: short read\n");
        fclose(f);
        return 2;
    }
    fclose(f);

    lit_soc_init(&soc);
    check(lit_soc_load_elf(&soc, image, (uint64_t)n, &entry), "ELF loads");
    check(entry == ENTRY_EXPECTED, "ELF entry is the linked base");

    lit_soc_boot(&soc, entry);
    check(lit_soc_hart_running(&soc, 0), "hart 0 is running");
    check(!lit_soc_hart_running(&soc, 1), "hart 1 starts halted");
    check(m_get_reg(&soc.cpu, 0, 0) == 1, "boot seeds V[0] = 1");

    rc = lit_soc_run(&soc, 2000000);
    check(rc == LIT_SOC_RUN_EXITED, "guest powers off");
    check(lit_soc_powered_off(&soc), "powered_off is set");
    check(lit_soc_exit_code(&soc) == EXIT_CODE, "exit code matches");
    check(lit_soc_ticks(&soc) > 0, "timer advanced");

    for (int h = 0; h < HARTS; ++h) {
        check(!lit_soc_hart_running(&soc, h), "every hart stopped");
    }

    /* Every lane, including lane 0, derived its own ring source from
     * TPIDRRO_EL0 without any host per-slot wiring.  Together the 128
     * edges are one permutation over the slots. */
    for (int h = 0; h < HARTS; ++h) {
        check(m_get_reg(&soc.cpu, h, 1) == (uint64_t)((h + 1) % HARTS),
              "lane wrote its own ring src");
        check(m_get_reg(&soc.cpu, h, 2) == 1, "ring gain is 1");
        check(m_get_reg(&soc.cpu, h, 3) == 1, "ring weight is 1");
    }

    got = lit_soc_console_read(&soc, out, sizeof out - 1);
    out[got] = '\0';
    check(got == strlen(expect), "console length matches");
    check(strcmp(out, expect) == 0, "console contents match");
    check(lit_soc_console_available(&soc) == 0, "console drained");

    printf("%s", out);
    printf("broadcast_demo: entry=0x%llx exit=%u ticks=%llu %s\n",
           (unsigned long long)entry, lit_soc_exit_code(&soc),
           (unsigned long long)lit_soc_ticks(&soc),
           failures == 0 ? "ok" : "FAILED");
    return failures == 0 ? 0 : 1;
}
