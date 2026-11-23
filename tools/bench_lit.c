/*
 * bench_lit.c — measure the two things that make this machine
 * LIT rather than a plain ARM processor:
 *
 *   1. broadcast: one 32-bit A64 word reaches all 128 cores, each
 *      with its own registers and PC;
 *   2. weighted Hamming: sum_i w[i] * popcount(a[i] xor b[i]).
 *
 * The benchmark is a host-side C simulation, so its absolute numbers
 * are software-model throughput, not hardware throughput.  It measures
 * the two core mechanisms and gives a stable performance baseline.
 *
 * Build with tools/bench.sh; run one mode at a time under hyperfine.
 */

#define _POSIX_C_SOURCE 200809L

#include "lit.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static M g_m;
static uint64_t g_a[LIT_N];
static uint64_t g_b[LIT_N];
static uint32_t g_w[LIT_N];

static void die(const char *msg) {
    fprintf(stderr, "bench_lit: %s\n", msg);
    exit(1);
}

static double now_sec(void) {
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        die("clock_gettime failed");
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* ----- weighted Hamming ------------------------------------------------ */

static void hamming_fill(void) {
    int i;

    for (i = 0; i < LIT_N; ++i) {
        g_a[i] = (uint64_t)i * 0x9E3779B97F4A7C15ull + 1u;
        g_b[i] = (g_a[i] >> 7) ^ ((uint64_t)i << 32);
        g_w[i] = (uint32_t)(i % 5 + 1);
    }
}

static void hamming_run(int reps) {
    uint64_t acc = 0;
    uint64_t slots = (uint64_t)reps * (uint64_t)LIT_N;
    double t0;
    double dt;
    int r;

    hamming_fill();

    t0 = now_sec();
    for (r = 0; r < reps; ++r)
        acc += distance_hamming(g_a, g_b, g_w);
    dt = now_sec() - t0;

    printf("hamming: %d passes, %" PRIu64 " slots, %.3f s, "
           "%.2f Gslot/s, ~%.2f GB/s, checksum=%" PRIu64 "\n",
           reps, slots, dt, (double)slots / dt / 1e9,
           (double)slots * 20.0 / dt / 1e9, acc);
}

/* ----- broadcast execution -------------------------------------------- */

static void broadcast_run(int steps) {
    uint32_t code[2];
    double t0;
    double dt;
    int s;

    if (steps < 2 || (steps & 1) != 0)
        die("broadcast steps must be an even number >= 2");

    code[0] = lit_a64_add_imm(1, 12, 12, 1, 0); /* add x12, x12, #1 */
    code[1] = lit_a64_b(-4);                    /* b .-4 */

    m_clear(&g_m);
    if (m_load_program(&g_m, code, 2) != 2)
        die("m_load_program failed");

    t0 = now_sec();
    for (s = 0; s < steps; ++s)
        m_step(&g_m);
    dt = now_sec() - t0;

    printf("broadcast: %d steps, %.3f s, %.2f Ginst/s "
           "(%.2f Gcore-step/s)\n",
           steps, dt,
           (double)steps * (double)LIT_N / dt / 1e9,
           (double)steps * (double)LIT_N / dt / 1e9);
}

/* ----- modes ----------------------------------------------------------- */

int main(int argc, char **argv) {
    const char *mode;
    int a = 0;
    int b = 0;

    if (argc < 2) {
        fprintf(stderr,
                "usage: %s broadcast|hamming|both [count [count]]\n",
                argv[0]);
        return 2;
    }
    mode = argv[1];
    if (argc > 2)
        a = atoi(argv[2]);
    if (argc > 3)
        b = atoi(argv[3]);
    if (a <= 0)
        a = 400;
    if (b <= 0)
        b = 200;

    if (strcmp(mode, "broadcast") == 0) {
        broadcast_run(a);
        return 0;
    }
    if (strcmp(mode, "hamming") == 0) {
        hamming_run(a);
        return 0;
    }
    if (strcmp(mode, "both") == 0) {
        broadcast_run(a);
        hamming_run(b);
        return 0;
    }

    fprintf(stderr, "bench_lit: unknown mode '%s'\n", mode);
    return 2;
}
