/*
 * litclock — run a frozen LIT state at the system clock (quartz) rate.
 *
 * A frozen program is one file:
 *
 *   "LITF" n:u32 k:u32 bits:u32 pad:u32
 *   state[n*k]:u64
 *   src[n*k]:u32
 *   gain[n*k]:u64
 *   weight[n*k]:u64
 *
 * There is no opcode loop here.  Every timerfd expiry is one clock edge
 * (CLOCK_MONOTONIC, i.e. the kernel's quartz-driven timebase); the C
 * loop applies one F^64 tick to the frozen state and writes the state
 * back to the file.  The program advances because the clock advances,
 * not because an interpreter executes instructions.
 */
#define _GNU_SOURCE
#include "lit_core.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t stop;

static void on_sigint(int sig)
{
    (void)sig;
    stop = 1;
}

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [--hz N] [--ticks N] [--writeback FILE] FROZEN\n",
            argv0);
}

static int read_exact(FILE *fh, void *buf, size_t len)
{
    return fread(buf, 1, len, fh) == len ? 0 : -1;
}

int main(int argc, char **argv)
{
    uint32_t hdr[4];
    uint32_t n, k, bits;
    size_t count, i;
    uint64_t *state = NULL, *gain = NULL, *weight = NULL;
    uint32_t *src = NULL;
    uint64_t *snap = NULL;
    lit_machine m;
    const char *frozen = NULL;
    const char *writeback = NULL;
    unsigned hz = 1000;
    uint64_t max_ticks = 0, tick = 0;
    int fd_out = -1;
    int tfd = -1;
    int rc = 1;

    for (int a = 1; a < argc; a++) {
        if (strcmp(argv[a], "--hz") == 0 && a + 1 < argc) {
            hz = (unsigned)strtoul(argv[++a], NULL, 0);
        } else if (strcmp(argv[a], "--ticks") == 0 && a + 1 < argc) {
            max_ticks = strtoull(argv[++a], NULL, 0);
        } else if (strcmp(argv[a], "--writeback") == 0 && a + 1 < argc) {
            writeback = argv[++a];
        } else if (strcmp(argv[a], "-h") == 0 ||
                   strcmp(argv[a], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else if (argv[a][0] == '-') {
            usage(argv[0]);
            return 2;
        } else if (!frozen) {
            frozen = argv[a];
        } else {
            usage(argv[0]);
            return 2;
        }
    }
    if (!frozen) {
        usage(argv[0]);
        return 2;
    }
    if (hz == 0) {
        hz = 1000;
    }

    FILE *fh = fopen(frozen, "rb");
    if (!fh) {
        fprintf(stderr, "litclock: %s: %s\n", frozen, strerror(errno));
        return 1;
    }
    if (read_exact(fh, hdr, sizeof(hdr)) != 0 ||
        memcmp(hdr, "LITF", 4) != 0) {
        fprintf(stderr, "litclock: %s: not a LITF frozen file\n", frozen);
        fclose(fh);
        return 1;
    }
    n = hdr[0];
    k = hdr[1];
    bits = hdr[2];
    if (n == 0 || k == 0 || bits < 1 || bits > 64) {
        fprintf(stderr, "litclock: bad geometry\n");
        fclose(fh);
        return 1;
    }
    if ((size_t)k > SIZE_MAX / n) {
        fprintf(stderr, "litclock: geometry overflow\n");
        fclose(fh);
        return 1;
    }
    count = (size_t)k * n;
    state = malloc(count * sizeof(uint64_t));
    snap = malloc(count * sizeof(uint64_t));
    src = malloc(count * sizeof(uint32_t));
    gain = malloc(count * sizeof(uint64_t));
    weight = malloc(count * sizeof(uint64_t));
    if (!state || !snap || !src || !gain || !weight) {
        fprintf(stderr, "litclock: out of memory\n");
        goto out;
    }
    if (read_exact(fh, state, count * sizeof(uint64_t)) != 0 ||
        read_exact(fh, src, count * sizeof(uint32_t)) != 0 ||
        read_exact(fh, gain, count * sizeof(uint64_t)) != 0 ||
        read_exact(fh, weight, count * sizeof(uint64_t)) != 0) {
        fprintf(stderr, "litclock: %s: truncated frozen file\n", frozen);
        goto out;
    }
    fclose(fh);
    fh = NULL;

    if (lit_machine_init(&m, state, n, k, bits) != 0) {
        fprintf(stderr, "litclock: cannot initialize the machine\n");
        goto out;
    }
    if (lit_machine_graph(&m, src, gain, weight, -1) != 0) {
        fprintf(stderr, "litclock: invalid graph\n");
        lit_machine_free(&m);
        goto out;
    }

    fd_out = open(writeback ? writeback : frozen, O_RDWR);
    if (fd_out < 0) {
        fprintf(stderr, "litclock: writeback: %s\n", strerror(errno));
        lit_machine_free(&m);
        goto out;
    }

    tfd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
    if (tfd < 0) {
        fprintf(stderr, "litclock: timerfd: %s\n", strerror(errno));
        lit_machine_free(&m);
        close(fd_out);
        goto out;
    }
    {
        struct itimerspec its;
        memset(&its, 0, sizeof(its));
        its.it_interval.tv_nsec = 1000000000L / (long)hz;
        its.it_value = its.it_interval;
        if (timerfd_settime(tfd, 0, &its, NULL) != 0) {
            fprintf(stderr, "litclock: timerfd_settime: %s\n",
                    strerror(errno));
            lit_machine_free(&m);
            close(tfd);
            close(fd_out);
            goto out;
        }
    }

    signal(SIGINT, on_sigint);
    signal(SIGTERM, on_sigint);

    fprintf(stderr, "litclock: n=%u k=%u L=%u hz=%u, clock-driven F^64\n",
            n, k, bits, hz);

    while (!stop && (max_ticks == 0 || tick < max_ticks)) {
        uint64_t expirations = 0;
        ssize_t got = read(tfd, &expirations, sizeof(expirations));
        int halted = 1;

        if (got != (ssize_t)sizeof(expirations)) {
            break;
        }
        while (expirations-- > 0 &&
               (max_ticks == 0 || tick < max_ticks)) {
            lit_machine_step(&m);
            tick++;
            memcpy(snap, m.V, count * sizeof(uint64_t));
            if (pwrite(fd_out, snap, count * sizeof(uint64_t), 16) !=
                (ssize_t)(count * sizeof(uint64_t))) {
                fprintf(stderr, "litclock: writeback failed\n");
                stop = 1;
                break;
            }
        }
        for (uint32_t c = 0; c < k; c++) {
            if (m.dist[c] != 0) {
                halted = 0;
            }
        }
        if (halted) {
            fprintf(stderr, "litclock: halted at tick %llu (d=0)\n",
                    (unsigned long long)tick);
            break;
        }
    }
    {
        char line[256];
        int len = snprintf(line, sizeof(line), "litclock: ticks=%llu d=",
                           (unsigned long long)tick);
        for (uint32_t c = 0; c < k && len < (int)sizeof(line) - 32; c++) {
            len += snprintf(line + len, sizeof(line) - (size_t)len,
                            "%s%llu", c ? "," : "",
                            (unsigned long long)m.dist[c]);
        }
        fprintf(stderr, "%s\n", line);
    }
    /* Stay up after the halt: litclock may be PID 1, and exiting would
     * panic the box.  A signal still exits for debugging. */
    while (!stop) {
        pause();
    }
    lit_machine_free(&m);
    close(tfd);
    close(fd_out);
    rc = 0;

out:
    if (fh) {
        fclose(fh);
    }
    free(state);
    free(snap);
    free(src);
    free(gain);
    free(weight);
    return rc;
}
