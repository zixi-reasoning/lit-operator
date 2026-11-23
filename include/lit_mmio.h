#ifndef LIT_MMIO_H
#define LIT_MMIO_H

#include "lit.h"

/* The LIT board contract, shared by the host-side SoC wrapper and
 * freestanding guest code.  It is header-only: no host function, no
 * allocator, and no C library are needed to use these constants from a
 * guest image.
 *
 * Memory map (64-bit addresses, little-endian):
 *
 *   0x0000_0000 .. LIT_SOC_RAM_SIZE-1   RAM (flat; also holds the image)
 *   0x4000_0000                        UART
 *   0x4000_1000                        cycle timer
 *   0x4000_2000                        hart start/stop registers
 *   0x4000_3000                        poweroff
 *   0x4000_4000                        syscon (read-only identity)
 *
 * The top of RAM is reserved for per-hart stacks:
 *
 *   stack top for hart h = LIT_SOC_RAM_SIZE - h * LIT_SOC_STACK_SIZE
 *
 * so a loaded image must end at or below LIT_SOC_IMAGE_LIMIT. */

#define LIT_SOC_RAM_SIZE    (1u << 20)          /* 1 MiB */
#define LIT_SOC_STACK_SIZE  2048u               /* bytes per hart */
#define LIT_SOC_STACK_RESERVE (LIT_N * LIT_SOC_STACK_SIZE)
#define LIT_SOC_IMAGE_LIMIT (LIT_SOC_RAM_SIZE - LIT_SOC_STACK_RESERVE)

#define LIT_SOC_UART_BASE    0x40000000ull
#define LIT_SOC_TIMER_BASE   0x40001000ull
#define LIT_SOC_HART_BASE    0x40002000ull
#define LIT_SOC_EXIT_BASE    0x40003000ull
#define LIT_SOC_SYSCON_BASE  0x40004000ull

/* Every device occupies one 4 KiB page.  A host board model maps one
 * MemoryRegion (or equivalent) per entry, with no holes inside a page. */
#define LIT_SOC_DEVICE_WINDOW 0x1000u

/* UART registers. */
#define LIT_SOC_UART_RBR     0x00u              /* read: receive byte */
#define LIT_SOC_UART_THR     0x00u              /* write: transmit byte */
#define LIT_SOC_UART_LSR     0x04u              /* line status */
#define LIT_SOC_UART_CR      0x08u              /* write: control */
#define LIT_SOC_UART_LSR_TX_READY   0x1u
#define LIT_SOC_UART_LSR_RX_READY   0x2u
#define LIT_SOC_UART_LSR_TX_OVER    0x4u
#define LIT_SOC_UART_LSR_TX_EMPTY   0x8u
#define LIT_SOC_UART_CR_CLEAR_RX    0x1u
#define LIT_SOC_UART_CR_CLEAR_OVER  0x2u

/* Timer registers.  64-bit time at +0 (also as two 32-bit halves). */
#define LIT_SOC_TIMER_TIME_LO 0x00u
#define LIT_SOC_TIMER_TIME_HI 0x04u
#define LIT_SOC_TIMER_HZ      0x08u
#define LIT_SOC_TIMER_STEP    0x0Cu             /* ticks added per cycle */

/* Hart start/stop: 128 words, one per hart, at the base.  Writing a
 * nonzero entry PC starts that hart there; writing zero stops it. */
#define LIT_SOC_HART_WORDS    LIT_N
#define LIT_SOC_HART_ENTRY(h) ((uint32_t)(h) * 4u)

/* Poweroff: any accepted write stops every hart and ends lit_soc_run.
 * The write value becomes the 32-bit exit code. */
#define LIT_SOC_EXIT_CODE     0x00u

/* Syscon, read-only. */
#define LIT_SOC_SYSCON_MAGIC   0x00u
#define LIT_SOC_SYSCON_HARTS   0x04u
#define LIT_SOC_SYSCON_RAM     0x08u
#define LIT_SOC_SYSCON_VERSION 0x0Cu
#define LIT_SOC_SYSCON_LIMIT   0x10u
#define LIT_SOC_SYSCON_HZ      0x14u
#define LIT_SOC_MAGIC  0x4C495431u              /* "LIT1" */
#define LIT_SOC_VERSION 2u

/* The timer counts this many ticks per nominal second.  It advances by
 * ticks_per_step on every machine cycle executed by lit_soc_run(). */
#define LIT_SOC_TIMEBASE_HZ 1000000u

#endif
