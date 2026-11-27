/*
 * litc — the bare LIT bytecode driver: no Python, no VM, no guest.
 *
 * Two input modes, one C core:
 *
 *   litc [-n slots] [-k clusters] [-L bits] [file]
 *       Raw LIT bytecode (LOAD/WIRE/BROADCAST/VF_TRANSFER/
 *       HAMMING_REDUCE/HALT) from file or stdin.
 *
 *   litc --python [-k lanes] [-t ticks] codeunits.bin
 *       A raw Python 16-bit code-unit stream.  One code unit is one LIT
 *       variable, L=16, wired as the shift graph (slot i reads i-1)
 *       broadcast over `lanes` clusters.  This is the C replacement for
 *       the old Python ingest glue: CPython is not involved.
 *
 * Any frontend (Rust, Haskell, Lua, C) that emits LIT bytecode or a
 * 16-bit code-unit stream can drive this binary.
 */
#include "lit_core.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [-n slots] [-k clusters] [-L bits] [file]\n"
            "       %s --python [-k lanes] [-t ticks] codeunits.bin\n",
            argv0, argv0);
}

static int read_all(FILE *fh, uint8_t **out, size_t *out_len)
{
    size_t cap = 1 << 16, len = 0;
    uint8_t *buf = malloc(cap);

    if (!buf) {
        return -1;
    }
    for (;;) {
        size_t got;
        if (len == cap) {
            size_t ncap = cap * 2;
            uint8_t *nbuf = realloc(buf, ncap);
            if (!nbuf) {
                free(buf);
                return -1;
            }
            buf = nbuf;
            cap = ncap;
        }
        got = fread(buf + len, 1, cap - len, fh);
        len += got;
        if (got == 0) {
            if (ferror(fh)) {
                free(buf);
                return -1;
            }
            break;
        }
    }
    *out = buf;
    *out_len = len;
    return 0;
}

static int run_lit(const uint8_t *code, size_t len,
                   uint32_t n, uint32_t k, uint32_t bits)
{
    uint64_t *state = NULL, *hist = NULL;
    size_t nred = 0;
    uint64_t ticks = 0;
    int halted = 0, broadcast = 0, rc;
    char err[128] = {0};
    lit_machine m;

    state = calloc((size_t)n * k, sizeof(uint64_t));
    if (!state) {
        fprintf(stderr, "litc: out of memory\n");
        return 1;
    }
    if (lit_machine_init(&m, state, n, k, bits) != 0) {
        fprintf(stderr, "litc: cannot initialize the machine\n");
        free(state);
        return 1;
    }
    free(state);
    rc = lit_machine_run_bytecode(&m, code, len, &hist, &nred, &ticks,
                                  &halted, &broadcast, err, sizeof(err));
    if (rc != 0) {
        fprintf(stderr, "litc: %s\n", err[0] ? err : "bytecode error");
        lit_machine_free(&m);
        free(hist);
        return 1;
    }
    printf("litc: n=%u k=%u L=%u ticks=%llu reductions=%zu "
           "halted=%d broadcast=%d\n",
           n, k, bits, (unsigned long long)ticks, nred, halted, broadcast);
    for (size_t r = 0; r < nred; r++) {
        printf("d[%zu]:", r);
        for (uint32_t c = 0; c < k; c++) {
            printf(" %llu",
                   (unsigned long long)hist[r * (size_t)k + c]);
        }
        printf("\n");
    }
    printf("distances:");
    for (uint32_t c = 0; c < k; c++) {
        printf(" %llu", (unsigned long long)m.dist[c]);
    }
    printf("\nstate:");
    for (uint32_t i = 0; i < n; i++) {
        printf(" %llu", (unsigned long long)m.V[i]);
    }
    printf("\n");
    lit_machine_free(&m);
    free(hist);
    return 0;
}

static int run_python(const uint8_t *code, size_t len,
                      uint32_t lanes, uint32_t ticks)
{
    size_t units = (len + 1) / 2;
    uint64_t *state = NULL;
    uint32_t *src = NULL;
    uint64_t *gain = NULL, *weight = NULL;
    lit_machine m;
    int rc;

    if (units == 0) {
        fprintf(stderr, "litc: empty Python code-unit stream\n");
        return 1;
    }
    state = calloc(units * (size_t)lanes, sizeof(uint64_t));
    src = malloc(units * sizeof(uint32_t));
    gain = malloc(units * sizeof(uint64_t));
    weight = malloc(units * sizeof(uint64_t));
    if (!state || !src || !gain || !weight) {
        fprintf(stderr, "litc: out of memory\n");
        goto fail;
    }
    for (uint32_t c = 0; c < lanes; c++) {
        for (size_t i = 0; i < units; i++) {
            size_t off = 2 * i;
            uint16_t word = code[off];
            if (off + 1 < len) {
                word |= (uint16_t)code[off + 1] << 8;
            }
            state[(size_t)c * units + i] = word;
        }
    }
    for (size_t i = 0; i < units; i++) {
        src[i] = (i == 0) ? 0 : (uint32_t)(i - 1);
        gain[i] = 1;
        weight[i] = 1;
    }
    if (lit_machine_init(&m, state, (uint32_t)units, lanes, 16) != 0) {
        fprintf(stderr, "litc: cannot initialize the machine\n");
        goto fail;
    }
    free(state);
    state = NULL;
    rc = lit_machine_graph(&m, src, gain, weight, -1);
    if (rc != 0) {
        fprintf(stderr, "litc: cannot wire the shift graph\n");
        lit_machine_free(&m);
        goto fail;
    }
    printf("litc python: units=%zu lanes=%u L=16 ticks=%u\n",
           units, lanes, ticks);
    for (uint32_t t = 0; t < ticks; t++) {
        uint64_t d;
        lit_machine_step(&m);
        d = m.dist[0];
        printf("d[%u]: %llu\n", t, (unsigned long long)d);
        if (d == 0) {
            break;
        }
    }
    printf("state:");
    for (size_t i = 0; i < units; i++) {
        printf(" %llu", (unsigned long long)m.V[i]);
    }
    printf("\n");
    lit_machine_free(&m);
    free(src);
    free(gain);
    free(weight);
    return 0;

fail:
    free(state);
    free(src);
    free(gain);
    free(weight);
    return 1;
}

int main(int argc, char **argv)
{
    uint32_t n = 32, k = 1, bits = 64;
    uint32_t lanes = 1024, ticks = 17;
    int python_mode = 0;
    const char *path = NULL;
    FILE *fh = stdin;
    uint8_t *code = NULL;
    size_t len = 0;
    int rc;
    int argi;

    for (argi = 1; argi < argc; argi++) {
        if (strcmp(argv[argi], "-p") == 0 ||
            strcmp(argv[argi], "--python") == 0) {
            python_mode = 1;
        } else if ((strcmp(argv[argi], "-n") == 0) && argi + 1 < argc) {
            n = (uint32_t)strtoul(argv[++argi], NULL, 0);
        } else if ((strcmp(argv[argi], "-k") == 0 ||
                    strcmp(argv[argi], "--lanes") == 0) &&
                   argi + 1 < argc) {
            k = (uint32_t)strtoul(argv[++argi], NULL, 0);
            lanes = k;
        } else if (strcmp(argv[argi], "-L") == 0 && argi + 1 < argc) {
            bits = (uint32_t)strtoul(argv[++argi], NULL, 0);
        } else if ((strcmp(argv[argi], "-t") == 0 ||
                    strcmp(argv[argi], "--ticks") == 0) &&
                   argi + 1 < argc) {
            ticks = (uint32_t)strtoul(argv[++argi], NULL, 0);
        } else if (strcmp(argv[argi], "-h") == 0 ||
                   strcmp(argv[argi], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else if (argv[argi][0] == '-') {
            usage(argv[0]);
            return 2;
        } else if (!path) {
            path = argv[argi];
        } else {
            usage(argv[0]);
            return 2;
        }
    }
    if (python_mode) {
        if (k == 0 || lanes == 0) {
            usage(argv[0]);
            return 2;
        }
    } else if (n == 0 || k == 0 || bits < 1 || bits > 64) {
        usage(argv[0]);
        return 2;
    }
    if (path) {
        fh = fopen(path, "rb");
        if (!fh) {
            fprintf(stderr, "litc: %s: %s\n", path, strerror(errno));
            return 1;
        }
    }
    if (read_all(fh, &code, &len) != 0) {
        fprintf(stderr, "litc: cannot read bytecode\n");
        if (fh != stdin) {
            fclose(fh);
        }
        return 1;
    }
    if (fh != stdin) {
        fclose(fh);
    }
    if (python_mode) {
        rc = run_python(code, len, lanes, ticks);
    } else {
        rc = run_lit(code, len, n, k, bits);
    }
    free(code);
    return rc;
}
