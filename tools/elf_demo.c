/* elf_demo.c - boot a compiled C guest from an ELF64 image.
 *
 * The host reads build/guest/hello.elf, lets lit_soc_load_elf() place its
 * PT_LOAD segments in RAM, boots hart 0 at e_entry, runs the machine,
 * and checks the console transcript, the exit code, and the final graph
 * state.  The guest is freestanding C: no C library, no host calls.
 *
 * Build:  cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude \
 *             tools/elf_demo.c lib/liblit.a -o /tmp/elf_demo
 * Run:    /tmp/elf_demo [image.elf]
 *         (default image: build/guest/hello.elf) */

#include "lit_soc.h"

#include <stdio.h>
#include <string.h>

#define IMAGE_CAP (512u * 1024u)
#define EXIT_CODE 0x600Du
#define ENTRY_EXPECTED 0x10000u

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
    const char *path = argc > 1 ? argv[1] : "build/guest/hello.elf";
    static const char expect[] =
        "elf guest: boot\n"
        "hart 1: online\n"
        "graph: v 1 -> 0\n"
        "elf: ok\n";
    char out[256];
    uint64_t entry = 0;
    uint64_t got;
    long n;
    int rc;
    FILE *f;

    f = fopen(path, "rb");
    if (f == 0) {
        fprintf(stderr, "elf_demo: cannot open %s\n", path);
        return 2;
    }
    if (fseek(f, 0, SEEK_END) != 0 || (n = ftell(f)) <= 0
        || (unsigned long)n > IMAGE_CAP) {
        fprintf(stderr, "elf_demo: bad image size\n");
        fclose(f);
        return 2;
    }
    rewind(f);
    if (fread(image, 1, (size_t)n, f) != (size_t)n || ferror(f)) {
        fprintf(stderr, "elf_demo: short read\n");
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

    rc = lit_soc_run(&soc, 500000);
    check(rc == LIT_SOC_RUN_EXITED, "guest powers off");
    check(lit_soc_powered_off(&soc), "powered_off is set");
    check(lit_soc_exit_code(&soc) == EXIT_CODE, "exit code matches");
    check(!lit_soc_hart_running(&soc, 1), "hart 1 halted itself");
    check(lit_soc_ticks(&soc) > 0, "timer advanced");

    /* Hart 0 reconnected slot 0 to read slot 1, which is zero. */
    check(m_get_reg(&soc.cpu, 0, 0) == 0, "V[0] settled at 0");
    check(m_get_reg(&soc.cpu, 0, 1) == 1, "slot 0 src became 1");
    check(m_get_reg(&soc.cpu, 0, 2) == 1, "slot 0 gain is 1");
    check(m_get_reg(&soc.cpu, 1, 0) == 0, "V[1] is 0");
    check(m_get_reg(&soc.cpu, 1, 1) == 1, "slot 1 keeps the identity map");

    got = lit_soc_console_read(&soc, out, sizeof out - 1);
    out[got] = '\0';
    check(got == strlen(expect), "console length matches");
    check(strcmp(out, expect) == 0, "console contents match");
    check(lit_soc_console_available(&soc) == 0, "console drained");

    printf("%s", out);
    printf("elf_demo: entry=0x%llx exit=%u ticks=%llu %s\n",
           (unsigned long long)entry, lit_soc_exit_code(&soc),
           (unsigned long long)lit_soc_ticks(&soc),
           failures == 0 ? "ok" : "FAILED");
    return failures == 0 ? 0 : 1;
}
