/* allharts_demo.c - native M0b 128-vCPU SoC acceptance.
 *
 * Attaches a 64 MiB host RAM pool (enough for 128 per-vCPU stack
 * regions), loads build/guest/allharts.elf, starts vCPU 0, and checks
 * that the guest starts vCPUs 1..127 and powers off with 0x600D.
 */

#include "lit_soc.h"

#include <stdio.h>
#include <string.h>

#define RAM_SIZE (64ull << 20)
#define IMAGE_CAP (512u * 1024u)
#define EXIT_CODE 0x600Du

static LitSoc soc;
static uint8_t ram[RAM_SIZE] __attribute__((aligned(4096)));
static uint8_t image[IMAGE_CAP];
static int failures;

static void check(int ok, const char *what) {
    if (!ok) {
        printf("FAIL: %s\n", what);
        ++failures;
    }
}

int main(int argc, char **argv) {
    const char *path = argc > 1 ? argv[1] : "build/guest/allharts.elf";
    static const char expect[] =
        "allharts: vcpu 0\n"
        "allharts: 128 vcpus online\n"
        "allharts: ok\n";
    char out[256];
    uint64_t entry = 0;
    uint64_t got;
    long n;
    FILE *f = fopen(path, "rb");

    if (f == 0) {
        fprintf(stderr, "allharts_demo: cannot open %s\n", path);
        return 2;
    }
    if (fseek(f, 0, SEEK_END) != 0 || (n = ftell(f)) <= 0
        || (unsigned long)n > IMAGE_CAP) {
        fprintf(stderr, "allharts_demo: bad image size\n");
        fclose(f);
        return 2;
    }
    rewind(f);
    if (fread(image, 1, (size_t)n, f) != (size_t)n || ferror(f)) {
        fprintf(stderr, "allharts_demo: short read\n");
        fclose(f);
        return 2;
    }
    fclose(f);

    lit_soc_init(&soc);
    check(lit_soc_attach_ram(&soc, ram, RAM_SIZE) == LIT_SOC_RAM_OK,
          "64 MiB RAM attaches");
    check(lit_soc_load_elf(&soc, image, (uint64_t)n, &entry), "ELF loads");
    lit_soc_boot(&soc, entry);
    check(lit_soc_hart_running(&soc, 0), "vCPU 0 starts");
    check(!lit_soc_hart_running(&soc, 1), "vCPU 1 starts stopped");

    check(lit_soc_run(&soc, 2000000) == LIT_SOC_RUN_EXITED,
          "guest powers off");
    check(lit_soc_exit_code(&soc) == EXIT_CODE, "exit code 0x600D");
    for (int v = 0; v < (int)LIT_SOC_VCPUS; ++v)
        check(!lit_soc_hart_running(&soc, v), "all vCPUs stopped");

    got = lit_soc_console_read(&soc, out, sizeof out - 1);
    out[got] = '\0';
    check(got == strlen(expect), "console length matches");
    check(strcmp(out, expect) == 0, "console contents match");

    printf("%s", out);
    printf("allharts_demo: entry=0x%llx exit=%u ticks=%llu %s\n",
           (unsigned long long)entry, lit_soc_exit_code(&soc),
           (unsigned long long)lit_soc_ticks(&soc),
           failures == 0 ? "ok" : "FAILED");
    return failures == 0 ? 0 : 1;
}
