/* graph.S - the only guest code that touches x0..x3 on purpose.
 *
 * The LIT C ABI reserves x0..x3 for V, src, gain, and weight.
 * Compiled C cannot use them, so the two operations a normal program
 * needs are exposed as void(void) functions:
 *
 *   void lit_graph_read(void)     publish every lane's x0 into
 *                                lit_graph_v[lane]; slot 0 is element 0
 *   void lit_graph_connect(void)  write x1/x2 from the C globals
 *                                lit_graph_src / lit_graph_gain
 *
 * lit_graph_connect reconnects the graph automatically: the new edge is
 * used by the next machine cycle.  There is no mode bit and no device. */

    .text
    .global lit_graph_read
    .type lit_graph_read, %function
lit_graph_read:
    mrs     x4, tpidrro_el0
    adrp    x5, lit_graph_v
    add     x5, x5, :lo12:lit_graph_v
    str     x0, [x5, x4, lsl #3]
    ret
    .size lit_graph_read, .-lit_graph_read

    .global lit_graph_connect
    .type lit_graph_connect, %function
lit_graph_connect:
    adrp    x4, lit_graph_src
    add     x4, x4, :lo12:lit_graph_src
    ldr     x1, [x4]
    adrp    x4, lit_graph_gain
    add     x4, x4, :lo12:lit_graph_gain
    ldr     x2, [x4]
    ret
    .size lit_graph_connect, .-lit_graph_connect

    .section .note.GNU-stack, "", @progbits

/* void lit_graph_ring_self(void)
 *
 * One vCPU's 128 lanes run this same routine.  Lane l reads its own
 * TPIDRRO_EL0 identity and rewrites its own slot to read (l+1)%128, so
 * the one-hot V rotates around the 128 slots one cycle at a time.
 * There is no broadcast instruction; the shared issue and the ordinary
 * A64 write to x1 are the broadcast. */
    .text
    .global lit_graph_ring_self
    .type lit_graph_ring_self, %function
lit_graph_ring_self:
    mrs     x4, tpidrro_el0
    add     x4, x4, #1
    and     x4, x4, #0x7f
    mov     x1, x4
    mov     x2, #1
    ret
    .size lit_graph_ring_self, .-lit_graph_ring_self
