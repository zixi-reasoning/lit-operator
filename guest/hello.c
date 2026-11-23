/* hello.c - a freestanding LIT ELF guest.
 *
 * It prints over the UART, starts hart 1 through the hart register,
 * waits on a shared flag, reads and reconnects the LIT graph from
 * C, and powers off with exit code 0x600D.
 *
 * Only void(void) functions are out of line: see guest/include/lit_guest.h
 * for the reason x0..x3 must never be C scratch. */

#include "lit_guest.h"

static volatile uint32_t flag;

/* Referenced by guest/graph.S. */
volatile uint64_t lit_graph_v[LIT_N];
volatile uint64_t lit_graph_src;
volatile uint64_t lit_graph_gain;

static void secondary(void) {
    flag = 0x5442u;
    lit_halt();
    for (;;)
        ;
}

void main(void) {
    lit_puts("elf guest: boot\n");

    lit_start_hart(1, (uint32_t)(uintptr_t)secondary);
    while (flag != 0x5442u)
        ;
    lit_puts("hart 1: online\n");

    /* The boot seed is V[0] = 1 and the identity map keeps it there. */
    lit_graph_read();
    if (lit_graph_v[0] != 1)
        lit_exit(0xBAD1u);

    /* Reconnect slot 0 to read slot 1 instead.  Slot 1 is 0, so V[0]
     * becomes 0 on the next cycle and stays there.  This is ordinary
     * A64 code writing x1: no mode switch and no graph device. */
    lit_graph_src = 1;
    lit_graph_gain = 1;
    lit_graph_connect();
    lit_nop();
    lit_nop();
    lit_nop();
    lit_nop();
    lit_graph_read();
    if (lit_graph_v[0] != 0)
        lit_exit(0xBAD2u);

    lit_puts("graph: v 1 -> 0\n");
    lit_puts("elf: ok\n");
    lit_exit(0x600Du);
}
