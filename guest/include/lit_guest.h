#ifndef LIT_GUEST_H
#define LIT_GUEST_H

#include "lit_mmio.h"

#include <stdint.h>

/* Freestanding guests for the LIT SoC.
 *
 * THE C ABI IS NOT AAPCS.  x0..x3 are V, src, gain, and weight for the
 * graph and the machine commits them on every cycle.  Compiled code
 * must never use them as scratch.  Build guest C with
 *
 *     -ffixed-x0 -ffixed-x1 -ffixed-x2 -ffixed-x3
 *
 * and make every out-of-line function `void f(void)`.  Arguments and
 * return values would otherwise be assigned to x0..x3 by the standard
 * calling convention.  Data is exchanged through globals; helpers that
 * take arguments are `static inline` here and are always inlined.
 * Hand-written assembly may touch x0..x3 only for the graph itself
 * (guest/graph.S).
 *
 * x4..x30, SP, and the per-hart stack are ordinary. */

#if !defined(__aarch64__)
#error "LIT guests must be compiled for AArch64"
#endif

#define LIT_MMIO8(addr)  (*(volatile uint8_t *)(uintptr_t)(addr))
#define LIT_MMIO32(addr) (*(volatile uint32_t *)(uintptr_t)(addr))
#define LIT_MMIO64(addr) (*(volatile uint64_t *)(uintptr_t)(addr))

#define LIT_ALWAYS_INLINE static inline __attribute__((always_inline))

/* Per-lane identity.  TPIDRRO_EL0 is a read-only per-lane register on
 * this CPU: lane l reads l.  It is the lane analogue of MPIDR_EL1. */
LIT_ALWAYS_INLINE uint32_t lit_lane_id(void) {
    uint64_t v;

    __asm__ volatile ("mrs x4, tpidrro_el0\n\tmov %0, x4" : "=r"(v) : : "x4");
    return (uint32_t)(v & 0x7fu);
}

/* UART console.  All 128 lanes execute the same store; lane 0 writes the
 * UART and the other lanes write a private sink.  The select is a CSEL,
 * not a branch, because a per-lane branch would be a group divergence. */
LIT_ALWAYS_INLINE void lit_putc(int c) {
    static volatile uint8_t lit_lane_sink[LIT_N];
    uint32_t lane = lit_lane_id();
    uintptr_t uart = (uintptr_t)(LIT_SOC_UART_BASE + LIT_SOC_UART_THR);
    uintptr_t sink = (uintptr_t)&lit_lane_sink[lane];
    uintptr_t addr = lane == 0 ? uart : sink;

    *(volatile uint8_t *)addr = (uint8_t)c;
}

LIT_ALWAYS_INLINE void lit_puts(const char *s) {
    while (*s != '\0')
        lit_putc((unsigned char)*s++);
}

LIT_ALWAYS_INLINE uint32_t lit_uart_lsr(void) {
    return LIT_MMIO32(LIT_SOC_UART_BASE + LIT_SOC_UART_LSR);
}

/* Poweroff.  The written value is the 32-bit exit code.  Does not
 * return; the whole machine stops in lit_soc_run(). */
LIT_ALWAYS_INLINE void lit_exit(uint32_t code) {
    LIT_MMIO32(LIT_SOC_EXIT_BASE + LIT_SOC_EXIT_CODE) = code;
    for (;;)
        ;
}

/* Timer.  ticks_per_cycle defaults to 1; see LIT_SOC_TIMEBASE_HZ. */
LIT_ALWAYS_INLINE uint64_t lit_time(void) {
    return LIT_MMIO64(LIT_SOC_TIMER_BASE + LIT_SOC_TIMER_TIME_LO);
}

LIT_ALWAYS_INLINE uint32_t lit_hz(void) {
    return LIT_MMIO32(LIT_SOC_TIMER_BASE + LIT_SOC_TIMER_HZ);
}

/* Harts.  A started hart begins at `entry` with the stack set by the
 * SoC boot protocol.  Writing zero stops a hart. */
LIT_ALWAYS_INLINE void lit_start_hart(uint32_t hart, uint32_t entry) {
    LIT_MMIO32(LIT_SOC_HART_BASE + LIT_SOC_HART_ENTRY(hart)) = entry;
}

LIT_ALWAYS_INLINE void lit_stop_hart(uint32_t hart) {
    LIT_MMIO32(LIT_SOC_HART_BASE + LIT_SOC_HART_ENTRY(hart)) = 0;
}

/* Hints. */
LIT_ALWAYS_INLINE void lit_halt(void) {
    __asm__ volatile ("hlt #0" ::: "memory");
}

LIT_ALWAYS_INLINE void lit_nop(void) {
    __asm__ volatile ("nop" ::: "memory");
}

/* Graph access from C.  The implementations are the two void(void)
 * functions in guest/graph.S, which are the only compiled guest code
 * allowed to name x0..x3. */
extern volatile uint64_t lit_graph_v[LIT_N];
extern volatile uint64_t lit_graph_src;
extern volatile uint64_t lit_graph_gain;

void lit_graph_read(void);
void lit_graph_connect(void);

/* Rewrite this hart's own slot to read the next slot (src =
 * (hart + 1) % 128, gain = 1).  Every hart runs the same routine; the
 * per-hart index comes from MPIDR_EL1.  Used by the broadcast demo. */
void lit_graph_ring_self(void);

/* This hart's number (0..127), from MPIDR_EL1.  Compiled as an inline
 * read into x4, so it never names a graph register. */
LIT_ALWAYS_INLINE uint32_t lit_hart_id(void) {
    uint64_t v;
    __asm__ volatile ("mrs x4, mpidr_el1\n\tmov %0, x4" : "=r"(v) : : "x4");
    return (uint32_t)(v & 0x7fu);
}

#endif
