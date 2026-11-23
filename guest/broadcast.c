/* broadcast.c - one vCPU's 128 lanes share one program and reconnect
 * every slot.
 *
 * The broadcast is automatic hardware behavior: the vCPU issues one
 * shared instruction to all 128 lanes every cycle.  There is no
 * broadcast instruction in this guest.  Each lane reads its own
 * TPIDRRO_EL0 lane id and rewrites its own graph edge with
 * lit_graph_ring_self(), so the 128 edges form one ring permutation.
 *
 * The host checks the transcript, the exit code, and every lane's ring
 * edge.  This is the M0a/M0b group demo; starting 128 vCPUs is a
 * separate SoC-level test. */

#include "lit_guest.h"

volatile uint64_t lit_graph_v[LIT_N];
volatile uint64_t lit_graph_src;
volatile uint64_t lit_graph_gain;

void main(void) {
    lit_puts("broadcast: vcpu group\n");

    lit_graph_ring_self();
    lit_puts("broadcast: 128 lanes online\n");
    lit_puts("broadcast: ring live\n");
    lit_puts("broadcast: ok\n");
    lit_exit(0x600Du);
}
