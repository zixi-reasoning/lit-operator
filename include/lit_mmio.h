#ifndef LIT_MMIO_H
#define LIT_MMIO_H

/* guest/crt0.S is preprocessed and includes this header for the board
 * constants.  Hide the C declarations and static assertions from the
 * assembler so the same header stays the single source of the map. */
#ifndef __ASSEMBLER__
#include "lit.h"
#endif

/* The LIT board contract, shared by the host-side SoC wrapper and
 * freestanding guest code.  It is header-only: no host function, no
 * allocator, and no C library are needed to use these constants from a
 * guest image.
 *
 * Memory map (64-bit addresses, little-endian):
 *
 *   0x0000_0000 .. LIT_SOC_RAM_SIZE-1   RAM (flat; also holds the image)
 *   0x2_0000_0000                      UART
 *   0x2_0000_1000                      cycle timer
 *   0x2_0000_2000                      vCPU start/stop registers
 *   0x2_0000_3000                      poweroff
 *   0x2_0000_4000                      syscon (read-only identity)
 *   0x2_0000_5000                      GIC distributor (minimal GICv2)
 *   0x2_0000_6000                      GIC CPU interface (8 KiB)
 *   0x2_0000_8000                      native virtio-mmio (virtio-blk)
 *   0x2_0000_9000                      16550-compatible console
 *   0x2_0001_0000                      QEMU-owned VirtIO transports
 *   0x2_0002_0000                      GICv3 distributor (64 KiB)
 *   0x2_0010_0000                      GICv3 redistributors (16 MiB)
 *
 * The top of RAM is reserved for per-lane stacks (one vCPU owns all 128):
 *
 *   stack top for lane l = LIT_SOC_RAM_SIZE - l * LIT_SOC_STACK_SIZE
 *
 * so a loaded image must end at or below LIT_SOC_IMAGE_LIMIT. */

/* These constants describe the native 1 MiB fallback board that a stock
 * guest links against.  A host LitSoc may attach a larger buffer below
 * the MMIO window; a guest that needs the active size or limit reads
 * the 64-bit syscon RAM/LIMIT values instead.  Stack tops are relative
 * to the active RAM size, so the default board keeps the familiar 1 MiB
 * addresses. */
#define LIT_SOC_RAM_SIZE    (1u << 20)          /* 1 MiB */
#define LIT_SOC_STACK_SIZE  2048u               /* bytes per lane */
#define LIT_SOC_STACK_VCPU  (LIT_N * LIT_SOC_STACK_SIZE)
#define LIT_SOC_STACK_RESERVE LIT_SOC_STACK_VCPU /* one-vCPU legacy name */
#define LIT_SOC_NATIVE_STACK_VCPUS 3u
#define LIT_SOC_IMAGE_MIN   0x10000u
#define LIT_SOC_IMAGE_LIMIT (LIT_SOC_RAM_SIZE \
                             - LIT_SOC_NATIVE_STACK_VCPUS * LIT_SOC_STACK_VCPU)

/* Fixed SoC unified memory (UMA).  The product SoC has one 8 GiB pool
 * below the MMIO window; there is no DIMM and no variable -m.  8 GiB is
 * one popular memory die: a future SoC may stack N dies, which also moves
 * the MMIO window with the maximum die count.  The bandwidth is a
 * hardware specification, not a guarantee of the functional C/QEMU model:
 * it is the ceiling tools and guests read. */
#define LIT_SOC_MEM_DIE_SIZE  (8ull << 30)      /* one popular 8 GiB die */
#define LIT_SOC_MEM_DIES      1u                /* current base: one die */
#define LIT_SOC_MEM_SIZE     (LIT_SOC_MEM_DIE_SIZE * LIT_SOC_MEM_DIES)
#define LIT_SOC_MEM_BW_LOG2  7u                 /* per die: 2^7 = 128 B/cycle */
#define LIT_SOC_MEM_BW_BYTES (1ull << LIT_SOC_MEM_BW_LOG2)

#define LIT_SOC_UART_BASE    0x200000000ull
#define LIT_SOC_TIMER_BASE   0x200001000ull
#define LIT_SOC_HART_BASE    0x200002000ull
#define LIT_SOC_EXIT_BASE    0x200003000ull
#define LIT_SOC_SYSCON_BASE  0x200004000ull
#define LIT_SOC_GICD_BASE    0x200005000ull
#define LIT_SOC_GICC_BASE    0x200006000ull
#define LIT_SOC_VIRTIO_BASE  0x200008000ull
#define LIT_SOC_UART16550_BASE 0x200009000ull
/* QEMU-owned virtio-mmio transports, outside the LIT device window. */
#define LIT_SOC_QEMU_VIRTIO_BASE 0x200010000ull
#define LIT_SOC_GICV3D_BASE 0x200020000ull
#define LIT_SOC_GICV3R_BASE 0x200100000ull
#define LIT_SOC_GICV3R_STRIDE 0x20000ull
#define LIT_SOC_GICV3R_WINDOW (LIT_SOC_VCPUS * LIT_SOC_GICV3R_STRIDE)
#define LIT_SOC_QEMU_VIRTIO_NUM  8u

/* RAM must stay below the first device page.  The first device page is
 * now at the 8 GiB boundary, so flat RAM may grow to 8 GiB without
 * shadowing MMIO. */
#ifndef __ASSEMBLER__
_Static_assert(LIT_SOC_RAM_SIZE <= LIT_SOC_UART_BASE,
               "LIT SoC RAM overlaps the MMIO window");
_Static_assert(LIT_SOC_MEM_SIZE == LIT_SOC_UART_BASE,
               "fixed UMA must end at the MMIO window");
#endif

/* Every device occupies one 4 KiB page.  A host board model maps one
 * MemoryRegion (or equivalent) per entry, with no holes inside a page. */
#define LIT_SOC_DEVICE_WINDOW 0x1000u

/* The eight device pages are one contiguous window.  Making the layout
 * structural keeps a future base edit from leaving a hole or overlap. */
#ifndef __ASSEMBLER__
_Static_assert(LIT_SOC_TIMER_BASE ==
                   LIT_SOC_UART_BASE + LIT_SOC_DEVICE_WINDOW,
               "timer page must follow UART");
_Static_assert(LIT_SOC_HART_BASE ==
                   LIT_SOC_TIMER_BASE + LIT_SOC_DEVICE_WINDOW,
               "vCPU page must follow the timer");
_Static_assert(LIT_SOC_EXIT_BASE ==
                   LIT_SOC_HART_BASE + LIT_SOC_DEVICE_WINDOW,
               "poweroff page must follow the vCPU page");
_Static_assert(LIT_SOC_SYSCON_BASE ==
                   LIT_SOC_EXIT_BASE + LIT_SOC_DEVICE_WINDOW,
               "syscon page must follow poweroff");
_Static_assert(LIT_SOC_GICD_BASE ==
                   LIT_SOC_SYSCON_BASE + LIT_SOC_DEVICE_WINDOW,
               "GIC distributor page must follow syscon");
_Static_assert(LIT_SOC_GICC_BASE ==
                   LIT_SOC_GICD_BASE + LIT_SOC_DEVICE_WINDOW,
               "GIC CPU-interface page must follow the distributor");
_Static_assert(LIT_SOC_VIRTIO_BASE ==
                   LIT_SOC_GICC_BASE + 2u * LIT_SOC_DEVICE_WINDOW,
               "virtio-mmio page must follow the 8 KiB GIC CPU interface");
_Static_assert(LIT_SOC_UART16550_BASE ==
                   LIT_SOC_VIRTIO_BASE + LIT_SOC_DEVICE_WINDOW,
               "16550 page must follow virtio-mmio");
#endif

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

/* Timer registers.  64-bit time at +0 (also as two 32-bit halves).  The
 * compare register is 64-bit at +0x10 (two 32-bit halves); control is at
 * +0x18 and the read-only status snapshot at +0x1C.  The timer asserts
 * the vCPU IRQ line while ticks >= compare and ENABLE is set. */
#define LIT_SOC_TIMER_TIME_LO 0x00u
#define LIT_SOC_TIMER_TIME_HI 0x04u
#define LIT_SOC_TIMER_HZ      0x08u
#define LIT_SOC_TIMER_STEP    0x0Cu             /* ticks added per cycle */
#define LIT_SOC_TIMER_CMP_LO  0x10u
#define LIT_SOC_TIMER_CMP_HI  0x14u
#define LIT_SOC_TIMER_CTRL    0x18u
#define LIT_SOC_TIMER_ISTATUS 0x1Cu
#define LIT_SOC_TIMER_CTRL_ENABLE  0x1u
#define LIT_SOC_TIMER_CTRL_IMASK   0x2u
#define LIT_SOC_TIMER_CTRL_ISTATUS 0x4u

/* Minimal GICv2-compatible distributor and CPU interface.  IRQ 30 is the
 * timer PPI.  The model implements one CPU interface and 32 interrupt
 * lines; it is the first M1 slice, not a complete GICv2. */
#define LIT_SOC_GICD_CTLR       0x000u
#define LIT_SOC_GICD_ISENABLER0 0x100u
#define LIT_SOC_GICD_ICENABLER0 0x180u
#define LIT_SOC_GICD_ISPENDR0   0x200u
#define LIT_SOC_GICD_ICPENDR0   0x280u
#define LIT_SOC_GICD_IPRIORITYR 0x400u
#define LIT_SOC_GICD_ITARGETSR  0x800u
#define LIT_SOC_GICC_CTLR       0x000u
#define LIT_SOC_GICC_PMR        0x004u
#define LIT_SOC_GICC_BPR        0x008u
#define LIT_SOC_GICC_IAR        0x00Cu
#define LIT_SOC_GICC_EOIR       0x010u
#define LIT_SOC_GICC_RPR        0x014u
#define LIT_SOC_GICC_HPPIR      0x018u
#define LIT_SOC_GICC_APR0       0xD00u
#define LIT_SOC_GICC_IIDR       0xFCu
#define LIT_SOC_GICC_DIR        0x1000u
#define LIT_SOC_GICD_TYPER      0x004u
#define LIT_SOC_GICD_IIDR       0x008u
#define LIT_SOC_GICD_IGROUPR0   0x080u
#define LIT_SOC_GICD_ISACTIVER0 0x300u
#define LIT_SOC_GICD_ICACTIVER0 0x380u
#define LIT_SOC_GICD_ICFGR0     0xC00u
#define LIT_SOC_GICD_SGIR       0xF00u

/* 16550 register offsets, byte-wide. */
#define LIT_SOC_UART16550_RBR   0x00u
#define LIT_SOC_UART16550_THR   0x00u
#define LIT_SOC_UART16550_IER   0x01u
#define LIT_SOC_UART16550_IIR   0x02u
#define LIT_SOC_UART16550_FCR   0x02u
#define LIT_SOC_UART16550_LCR   0x03u
#define LIT_SOC_UART16550_MCR   0x04u
#define LIT_SOC_UART16550_LSR   0x05u
#define LIT_SOC_UART16550_MSR   0x06u
#define LIT_SOC_UART16550_SCR   0x07u
#define LIT_SOC_UART16550_DLL   0x00u
#define LIT_SOC_UART16550_DLM   0x01u
#define LIT_SOC_GIC_IRQ_TIMER   30u
#define LIT_SOC_GIC_IRQ_VIRTIO  1u

/* virtio-mmio transport for one virtio-blk device (version 2, four
 * split queues, indirect descriptors, feature negotiation, polling or
 * one used-ring interrupt). */
#define LIT_SOC_VIRTIO_MAGIC       0x000u
#define LIT_SOC_VIRTIO_VERSION     0x004u
#define LIT_SOC_VIRTIO_DEVICE_ID   0x008u
#define LIT_SOC_VIRTIO_VENDOR_ID   0x00Cu
#define LIT_SOC_VIRTIO_DEV_FEAT    0x010u
#define LIT_SOC_VIRTIO_DEV_FEAT_SEL 0x014u
#define LIT_SOC_VIRTIO_DRV_FEAT    0x020u
#define LIT_SOC_VIRTIO_DRV_FEAT_SEL 0x024u
#define LIT_SOC_VIRTIO_QUEUE_SEL   0x030u
#define LIT_SOC_VIRTIO_QUEUE_NUM_MAX 0x034u
#define LIT_SOC_VIRTIO_QUEUE_NUM   0x038u
#define LIT_SOC_VIRTIO_QUEUE_READY 0x044u
#define LIT_SOC_VIRTIO_QUEUE_NOTIFY 0x050u
#define LIT_SOC_VIRTIO_INT_STATUS  0x060u
#define LIT_SOC_VIRTIO_INT_ACK     0x064u
#define LIT_SOC_VIRTIO_STATUS      0x070u
#define LIT_SOC_VIRTIO_DESC_LO     0x080u
#define LIT_SOC_VIRTIO_DESC_HI     0x084u
#define LIT_SOC_VIRTIO_DRIVER_LO   0x090u
#define LIT_SOC_VIRTIO_DRIVER_HI   0x094u
#define LIT_SOC_VIRTIO_DEVICE_LO   0x0A0u
#define LIT_SOC_VIRTIO_DEVICE_HI   0x0A4u
#define LIT_SOC_VIRTIO_CONFIG      0x100u
#define LIT_SOC_VIRTIO_DISK_SIZE   4096u
#define LIT_SOC_VIRTIO_QUEUE_MAX   8u
#define LIT_SOC_VIRTIO_F_VERSION_1 (1ull << 32)
#define LIT_SOC_VIRTIO_F_SIZE_MAX  (1ull << 1)
#define LIT_SOC_VIRTIO_F_SEG_MAX   (1ull << 2)
#define LIT_SOC_VIRTIO_F_BLK_SIZE  (1ull << 6)
#define LIT_SOC_VIRTIO_F_INDIRECT_DESC (1ull << 28)
#define LIT_SOC_VIRTIO_F_BLK_MQ   (1ull << 12)

/* The board carries LIT_SOC_VCPUS vCPUs.  Each vCPU is a robot group of
 * LIT_N compute clusters (lanes) with one shared PC; lanes are not
 * separately startable.  M0b restores the full 128-vCPU SoC: 128 M
 * instances, 16,384 lanes. */
#define LIT_SOC_VCPUS        LIT_N

/* vCPU start/stop: 128 words, one per vCPU, at the base.  Writing a
 * nonzero entry PC starts that vCPU's group there; writing zero stops
 * it.  Only words 0..LIT_SOC_VCPUS-1 are live: the rest read 0 and
 * reject writes. */
#define LIT_SOC_HART_WORDS    LIT_N
#define LIT_SOC_HART_ENTRY(h) ((uint32_t)(h) * 4u)

/* Poweroff: any accepted write stops every vCPU and ends lit_soc_run.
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
/* Version 3 moved the five device pages to the 8 GiB boundary: RAM may
 * occupy [0, 0x2_0000_0000) and the UART page starts exactly at
 * 0x2_0000_0000.  The syscon RAM and LIMIT fields accept a 4-byte read
 * (the low 32 bits, as before) and an 8-byte read at the same offset
 * (the full 64-bit value), because an 8 GiB active size no longer fits
 * in one 32-bit word.  Version 4 changes HARTS to LIT_SOC_VCPUS: one
 * vCPU is a robot group of 128 lanes sharing one PC.  Version 5 adds the
 * GIC distributor/CPU-interface pages and the virtio-mmio block page.
 * Version 6 restores LIT_SOC_VCPUS = 128: the board composes 128 M
 * instances / 16,384 lanes and the full 128-word start/stop page.
 * Version 7 makes the GICC page 8 KiB and moves the native virtio-mmio
 * page to 0x2_0000_8000, adds the 16550 page at 0x2_0000_9000, and
 * reserves 0x2_0001_0000 for QEMU VirtIO transports. */
#define LIT_SOC_VERSION 7u

/* The timer counts this many ticks per nominal second.  It advances by
 * ticks_per_step on every machine cycle executed by lit_soc_run(). */
#define LIT_SOC_TIMEBASE_HZ 1000000u

#endif
