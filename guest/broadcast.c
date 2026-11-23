/* broadcast.c - 128 harts share one program and reconnect every slot.
 *
 * Hart 0 closes its own edge and starts harts 1..127 at the same entry.
 * Every hart runs the same ordinary code: it reads its own number from
 * MPIDR_EL1 and rewrites only its own graph edge with
 * lit_graph_ring_self().  The broadcast is automatic hardware behavior -
 * one shared program issuing one instruction per live hart per cycle -
 * so there is no broadcast instruction anywhere in this guest.
 *
 * Together the 128 edges form one ring permutation.  Hart 0 waits for
 * all flags, closes the last edge, prints the transcript, and powers
 * off with 0x600D. */

#include "lit_guest.h"

#define HARTS 128

/* Referenced by guest/graph.S, even though this demo uses only the
 * self-derived ring routine. */
volatile uint64_t lit_graph_v;
volatile uint64_t lit_graph_src;
volatile uint64_t lit_graph_gain;

static volatile uint8_t online[HARTS];

static void secondary(void) {
    uint32_t hart = lit_hart_id();

    if (hart != 0 && hart < HARTS) {
        lit_graph_ring_self();
        online[hart] = 1u;
    }

    /* Stay live so the barrier keeps all 128 harts in the cycle. */
    for (;;) {
        lit_graph_ring_self();
        lit_nop();
    }
}

void main(void) {
    lit_puts("broadcast: hart 0\n");

    for (uint32_t hart = 1; hart < HARTS; ++hart) {
        lit_start_hart(hart, (uint32_t)(uintptr_t)secondary);
    }

    for (uint32_t hart = 1; hart < HARTS; ++hart) {
        while (online[hart] == 0u) {
            ;
        }
    }

    lit_puts("broadcast: 128 harts online\n");

    /* Close the last edge only after every secondary is live.  Closing
     * 0 -> 1 completes one permutation over all 128 slots: from here
     * on, whatever V holds is carried around the ring unchanged. */
    lit_graph_ring_self();

    lit_puts("broadcast: ring live\n");
    lit_puts("broadcast: ok\n");
    lit_exit(0x600Du);
}
