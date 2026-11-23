#ifndef LIT_SOC_H
#define LIT_SOC_H

#include "lit_mmio.h"

/* LIT SoC: the board around 128 vCPU robot groups.  M0b composes 128 M
 * instances (LIT_SOC_VCPUS == 128, 16,384 lanes total).  A vCPU is 128
 * compute clusters (lanes) that share one PC and one instruction
 * stream; the SoC adds the flat RAM, MMIO bus, UART, cycle timer, vCPU
 * start/stop registers, poweroff port, GICv2 and GICv3, native
 * virtio-mmio block device, 16550 console page, external-bus hook, and
 * system information block.  The board contract itself lives in
 * lit_mmio.h so freestanding guests can share it without including the
 * host-side wrapper.
 *
 * There is no allocator: a LitSoc carries 128 M instances plus a native
 * 1 MiB RAM fallback inline, is about 16.7 MiB, and must live in static
 * or global storage, never on the stack.  A host that wants more RAM may
 * bind its own aligned buffer with lit_soc_attach_ram(); the SoC stores
 * only the pointer and size and never allocates, clears, or frees that
 * buffer.  The library performs no I/O itself.  The host loads an image
 * into RAM, boots the vCPU group, runs the machine, and drains the UART
 * transmit ring when it wants to.
 *
 * ABI: x0..x3 hold the LIT graph (V, src, gain, weight) and are
 * not ordinary compiler registers; x4..x30 and SP are.  The SoC boots
 * each vCPU's graph as the identity map (src=i, gain=1, weight=1)
 * seeded with V[0] = 1, so the canonical one-hot state is preserved
 * until software reconnects it by writing x1/x2.  The graph advances on
 * every machine cycle by construction; it is a CPU feature, not an MMIO
 * device.  MPIDR_EL1 identifies the vCPU, not the lane; TPIDRRO_EL0 is
 * the read-only per-lane identity 0..127.
 *
 * The top of the active RAM is reserved for lane stacks, so a loaded
 * image must end at or below lit_soc_image_limit(soc) (the fallback
 * limit is LIT_SOC_IMAGE_LIMIT). */

#define LIT_SOC_UART_TX_CAP 65536u              /* power of two */
#define LIT_SOC_UART_RX_CAP 256u                /* power of two */

enum {
    LIT_SOC_RUN_HALTED = 1,   /* the vCPU group halted */
    LIT_SOC_RUN_EXITED = 2,   /* the guest wrote the poweroff port */
    LIT_SOC_RUN_LIMIT  = 3    /* max_steps reached */
};

/* lit_soc_attach_ram() result codes.  A negative result leaves the
 * current RAM binding exactly as it was. */
enum {
    LIT_SOC_RAM_OK        = 1,   /* buffer bound */
    LIT_SOC_RAM_BAD_ARG   = -1,  /* NULL soc/buffer, or a pointer into the SoC */
    LIT_SOC_RAM_BAD_ALIGN = -2,  /* pointer or size is not 4 KiB aligned */
    LIT_SOC_RAM_TOO_SMALL = -3,  /* size < LIT_SOC_RAM_SIZE (zero included) */
    LIT_SOC_RAM_TOO_LARGE = -4,  /* size > LIT_SOC_RAM_ATTACH_MAX */
    LIT_SOC_RAM_BUSY      = -5   /* an external buffer is already bound */
};

/* Flat RAM cannot cross the first MMIO page: an attached buffer must end
 * at or below 0x2_0000_0000 (8 GiB).  The native fallback is much
 * smaller than this bound.  Host RAM must be page-aligned in both pointer
 * and size so the same buffer can later be mapped by QEMU or a VMM page
 * table. */
#define LIT_SOC_RAM_ATTACH_MAX   ((uint64_t)LIT_SOC_MEM_SIZE)
#define LIT_SOC_RAM_ATTACH_ALIGN ((uint64_t)LIT_SOC_DEVICE_WINDOW)

#define LIT_SOC_VIRTIO_QUEUES 4u

typedef struct {
    uint32_t num;
    uint32_t ready;
    uint64_t desc_addr;
    uint64_t driver_addr;
    uint64_t device_addr;
    uint16_t last_avail;
    uint16_t used_idx;
} LitVioQueue;

typedef struct {
    /* vCPU 0 is the legacy `cpu` member so existing host code and tests
     * that mean "the first vCPU" stay valid.  vCPU v > 0 lives in
     * vcpu_extra[v-1]; use lit_soc_cpu() instead of indexing directly. */
    M cpu;
    M vcpu_extra[LIT_SOC_VCPUS - 1];

    /* Native fallback RAM.  A host may bind a larger, host-owned buffer
     * with lit_soc_attach_ram(); ram_ptr then points at it and ram_size
     * is its byte size.  Otherwise ram_ptr == ram and ram_size is the
     * fallback size.  These two fields are the board's authority; do not
     * write them or call m_attach_memory on cpu directly. */
    uint8_t ram[LIT_SOC_RAM_SIZE];
    uint8_t *ram_ptr;
    uint64_t ram_size;

    uint64_t ticks;
    uint32_t ticks_per_step;

    /* Generic timer compare/control.  The timer raises the vCPU IRQ line
     * while ticks >= compare and the enable bit is set.  Control bits:
     * ENABLE, IMASK, and the read-only ISTATUS snapshot. */
    uint64_t timer_compare;
    uint32_t timer_ctrl;
    uint8_t  timer_line;

    /* GICv2 state: a global distributor and one banked CPU interface
     * per vCPU.  The model has 32 lines (SGIs/PPIs); enabled, pending,
     * active and priority are banked like the architecture's per-CPU
     * registers, while GICD_CTLR is global.  bus_vcpu names the bank an
     * MMIO access belongs to; lit_soc_cycle_step sets it before issue. */
    uint32_t gicd_ctlr;
    LitGicv3Spi gicv3_spi;
    uint32_t gicc_ctlr[LIT_SOC_VCPUS];
    uint32_t gicc_pmr[LIT_SOC_VCPUS];
    uint32_t gic_enabled[LIT_SOC_VCPUS];
    uint32_t gic_pending[LIT_SOC_VCPUS];
    uint32_t gic_active[LIT_SOC_VCPUS];
    uint32_t gic_group[LIT_SOC_VCPUS];
    uint32_t gic_config[LIT_SOC_VCPUS];
    uint8_t  gic_priority[LIT_SOC_VCPUS][32];
    uint32_t bus_vcpu;

    /* virtio-mmio block device: four independent split queues, direct
     * or indirect descriptor chains, and negotiated feature bits. */
    uint32_t vio_status;
    uint32_t vio_int_status;
    uint32_t vio_queue_sel;
    uint64_t vio_driver_features;
    uint32_t vio_dev_feat_sel;
    uint32_t vio_drv_feat_sel;
    LitVioQueue vio_q[LIT_SOC_VIRTIO_QUEUES];
    /* A host-owned block image may replace the inline 4 KiB disk.  The
     * pointer and size are borrowed, never allocated or freed here. */
    uint8_t *vio_disk_ptr;
    uint64_t vio_disk_size;
    uint8_t  vio_disk[LIT_SOC_VIRTIO_DISK_SIZE];

    uint8_t  tx[LIT_SOC_UART_TX_CAP];
    uint32_t tx_head;
    uint32_t tx_tail;
    uint8_t  tx_overflow;

    uint8_t  rx[LIT_SOC_UART_RX_CAP];
    uint32_t rx_head;
    uint32_t rx_tail;

    /* 16550-compatible console page.  It shares the byte rings above,
     * so the host drains one console regardless of which UART the guest
     * used. */
    uint8_t  u16550_ier;
    uint8_t  u16550_fcr;
    uint8_t  u16550_lcr;
    uint8_t  u16550_mcr;
    uint8_t  u16550_scr;
    uint8_t  u16550_dll;
    uint8_t  u16550_dlm;

    /* Host-side entry PC per vCPU.  All 128 entries are live in M0b;
     * the MMIO page exposes only the low 32 bits of each word, while the
     * host API is 64-bit. */
    uint64_t hart_entry[LIT_N];

    /* Board-level external MMIO.  QEMU uses this to forward addresses
     * that no LIT device claims into the QEMU address space, so the
     * guest can use QEMU's virtio-mmio transports. */
    int (*ext_read)(void *ctx, uint64_t addr, int size, uint64_t *out);
    int (*ext_write)(void *ctx, uint64_t addr, int size, uint64_t value);
    void *ext_ctx;

    uint32_t exit_code;
    uint8_t  powered_off;
} LitSoc;

/* vCPU accessor.  Index 0 is &soc->cpu; 1..LIT_SOC_VCPUS-1 are the
 * extra M instances.  Returns NULL for an out-of-range index. */
M *lit_soc_cpu(LitSoc *soc, int vcpu);
const M *lit_soc_cpu_const(const LitSoc *soc, int vcpu);

/* Bind a host-owned external RAM buffer.  The buffer must be writable,
 * at least LIT_SOC_RAM_SIZE bytes, at most LIT_SOC_RAM_ATTACH_MAX bytes,
 * and 4 KiB aligned in both pointer and size.  On success the CPU is
 * rebound to it, the instruction window is invalidated, and the SoC
 * keeps no copy and does not touch the contents.  The host must call
 * lit_soc_boot() afterwards to recompute stacks and PCs.  Attach is a
 * stop-the-machine operation: do not call it while a split cycle is
 * open, and keep the buffer alive until detach, init, or exit.
 *
 * Returns LIT_SOC_RAM_OK or one of the negative LIT_SOC_RAM_* codes.
 * While an external buffer is bound, another attach returns
 * LIT_SOC_RAM_BUSY; detach first to replace it or grow later. */
int lit_soc_attach_ram(LitSoc *soc, void *ram, uint64_t size);

/* Restore the native 1 MiB fallback and rebind the CPU to it.  The
 * previous host buffer is neither cleared nor freed.  Does not boot;
 * call lit_soc_boot() afterwards. */
void lit_soc_detach_ram(LitSoc *soc);

/* The active RAM and its byte size.  These are safe on a zeroed or
 * never-initialized LitSoc. */
uint8_t *lit_soc_ram(LitSoc *soc);
uint64_t lit_soc_ram_size(const LitSoc *soc);

/* The active image limit: active RAM size minus the per-lane stack
 * reserve.  Images must end at or below this address. */
uint64_t lit_soc_image_limit(const LitSoc *soc);

/* Bind a host-owned virtio-blk image.  The image must be at least 512
 * bytes and a multiple of 512; the SoC borrows it and never allocates,
 * clears, or frees it.  A NULL image or zero size restores the inline
 * 4 KiB disk.  The capacity field in virtio config follows the active
 * image.  Returns 1 on success, 0 on a bad argument. */
int lit_soc_attach_disk(LitSoc *soc, void *image, uint64_t size);
void lit_soc_detach_disk(LitSoc *soc);

/* Install an external MMIO bus for addresses no LIT device claims.  The
 * QEMU board uses this to expose QEMU's virtio-mmio transports; the
 * library itself stays host-I/O free. */
void lit_soc_set_external_bus(
    LitSoc *soc,
    int (*read_fn)(void *ctx, uint64_t addr, int size, uint64_t *out),
    int (*write_fn)(void *ctx, uint64_t addr, int size, uint64_t value),
    void *ctx);

/* Drive one GIC line for one vCPU.  QEMU virtio IRQs arrive here; the
 * line stays pending until the guest acknowledges it through the GIC. */
int lit_soc_set_irq_line(LitSoc *soc, int vcpu, int irq, int level);

/* GICv3 line injection.  PPIs (0..31) are banked per vCPU; SPIs
 * (32..63) live in the shared distributor state.  QEMU VirtIO uses
 * SPIs 32..39. */
int lit_soc_set_irq_line_v3(LitSoc *soc, int vcpu, int irq, int level);

/* Zero the SoC, install the bus, set the identity graph, and leave the
 * vCPU-0 robot group at entry 0.  The SoC reverts to the native
 * fallback RAM and clears it; a previously attached host buffer is left
 * untouched and becomes unreferenced. */
void lit_soc_init(LitSoc *soc);

/* Cold-boot the vCPU without touching RAM.  Every lane's registers,
 * flags, exception state, and the graph are reset; the vCPU-0 group
 * runs at the one shared `entry`.  Every lane gets a stack derived from
 * the active RAM size (sp[l] = ram_size - l*2048).  The timer is zeroed
 * (a zero ticks-per-cycle setting becomes 1), the UART rings and exit
 * code are cleared, and vCPU entries are cleared.  The loaded image
 * survives and any external RAM attachment is preserved. */
void lit_soc_boot(LitSoc *soc, uint64_t entry);

/* Same cold boot, but with the Linux register ABI: x0..x3 are ordinary
 * AArch64 registers and the LIT graph advances in per-vCPU shadow slots.
 * This is the boot mode a Linux kernel needs; it is not switchable by a
 * guest.  The native graph ABI is unchanged for lit_soc_boot(). */
void lit_soc_boot_linux(LitSoc *soc, uint64_t entry);

/* Load bytes into RAM.  The region must be inside the active RAM size; it
 * is recommended to stay below lit_soc_image_limit(soc) so the stacks are
 * safe.  `addr` is a 64-bit address; the active RAM bounds it.
 * Returns 1 on success, 0 on a bad range. */
int lit_soc_load(LitSoc *soc, uint64_t addr, const void *data, uint64_t size);
int lit_soc_load_words(LitSoc *soc, uint64_t addr,
                      const uint32_t *words, int n);

/* Load an ELF64 little-endian AArch64 executable image into RAM.  Every
 * PT_LOAD segment must fit below lit_soc_image_limit(soc); its p_memsz
 * bytes are zeroed and its p_filesz bytes copied, so .bss is cleared.
 * ET_EXEC images (the normal output of a freestanding cross-link) are
 * accepted.
 * Returns 1 and writes the entry address on success, 0 on a malformed,
 * truncated, out-of-range, or non-AArch64 image.  This does not boot the
 * machine: call lit_soc_boot(soc, entry) afterwards. */
int lit_soc_load_elf(LitSoc *soc, const void *image, uint64_t size,
                    uint64_t *entry_out);

/* Run until the guest powers off, the group halts, or max_steps
 * cycles have executed.  The timer advances once per cycle.  Returns
 * one of LIT_SOC_RUN_*. */
int lit_soc_run(LitSoc *soc, uint64_t max_steps);

/* Split-cycle control for a host that drives the vCPUs in phases.
 * lit_soc_cycle_begin opens one machine cycle for every running M;
 * lit_soc_cycle_step(soc, vcpu) issues that M's one shared instruction;
 * lit_soc_cycle_commit commits each active M's graph over its 128 slots,
 * adds ticks_per_step once, and returns the sum of the M distances.  For
 * the same cycles, V, the distances, and ticks match lit_soc_run.  The
 * cycle snapshot lives in each M, so two LitSoc instances may have
 * cycles open at once; calls for one instance must be serialized.  Only
 * call cycle_commit after a successful cycle_begin. */
int lit_soc_cycle_begin(LitSoc *soc);
void lit_soc_cycle_step(LitSoc *soc, int vcpu);
uint64_t lit_soc_cycle_commit(LitSoc *soc);

int lit_soc_powered_off(const LitSoc *soc);
uint32_t lit_soc_exit_code(const LitSoc *soc);
uint64_t lit_soc_ticks(const LitSoc *soc);

/* Host-side control, mirroring what a guest can do through MMIO.  "hart"
 * means vCPU here; all 128 indices are live in M0b.  An out-of-range
 * index is a no-op and reports zero. */
void lit_soc_start_hart(LitSoc *soc, int hart, uint64_t entry);
void lit_soc_stop_hart(LitSoc *soc, int hart);
uint64_t lit_soc_hart_entry(const LitSoc *soc, int hart);
uint64_t lit_soc_hart_pc(const LitSoc *soc, int hart);
int  lit_soc_hart_running(const LitSoc *soc, int hart);

/* Console transport.  The guest writes the UART; the host drains the
 * transmit ring into its own buffer.  The host may inject receive bytes.
 * Neither function performs I/O. */
uint32_t lit_soc_console_available(const LitSoc *soc);
uint64_t lit_soc_console_read(LitSoc *soc, void *buf, uint64_t cap);
int lit_soc_console_inject(LitSoc *soc, uint8_t byte);
int lit_soc_uart_tx_overflow(const LitSoc *soc);

#endif
