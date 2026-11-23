/* allharts.c - start all 128 vCPUs of the M0b SoC.
 *
 * Each vCPU is a 128-lane robot group.  vCPU 0 starts vCPUs 1..127 at
 * the same secondary entry; each secondary reads its own MPIDR_EL1
 * vCPU id and marks itself online.  vCPU 0 waits for all flags, prints
 * the transcript, and powers off with 0x600D.
 *
 * This is the SoC-level (M0b/M0c) test, not the 128-lane group demo in
 * broadcast.c. */

#include "lit_guest.h"

volatile uint64_t lit_graph_v[LIT_N];
volatile uint64_t lit_graph_src;
volatile uint64_t lit_graph_gain;

static volatile uint8_t online[LIT_N];

static void secondary(void) {
    uint32_t id = lit_hart_id();

    if (id < LIT_N)
        online[id] = 1u;

    /* Stay live so the QEMU barrier keeps every vCPU in the cycle. */
    for (;;)
        lit_nop();
}

void main(void) {
    lit_puts("allharts: vcpu 0\n");

    for (uint32_t v = 1; v < LIT_N; ++v)
        lit_start_hart(v, (uint32_t)(uintptr_t)secondary);

    for (uint32_t v = 1; v < LIT_N; ++v) {
        while (online[v] == 0u)
            ;
    }

    lit_puts("allharts: 128 vcpus online\n");
    lit_puts("allharts: ok\n");
    lit_exit(0x600Du);
}
