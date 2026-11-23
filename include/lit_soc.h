#ifndef LIT_SOC_H
#define LIT_SOC_H

#include "lit_mmio.h"

/* LIT SoC: the 128-core CPU plus the flat RAM, MMIO bus, UART,
 * cycle timer, hart-start registers, poweroff port, and system
 * information block that make it a bare-metal machine.  The board
 * contract itself lives in lit_mmio.h so freestanding guests can
 * share it without including the host-side wrapper.
 *
 * There is no allocator: a LitSoc is about 1.2 MiB and must live in
 * static or global storage, never on the stack.  The library performs
 * no I/O itself.  The host loads an image into RAM, boots hart 0, runs
 * the machine, and drains the UART transmit ring when it wants to.
 *
 * ABI: x0..x3 hold the LIT graph (V, src, gain, weight) and are
 * not ordinary compiler registers; x4..x30 and SP are.  The SoC boots
 * the graph as the identity map (src=i, gain=1, weight=1) seeded with
 * V[0] = 1, so the canonical one-hot state is preserved from cycle to
 * cycle until software reconnects it by writing x1/x2.  The graph
 * advances on every machine cycle by construction; it is a CPU feature,
 * not an MMIO device.
 *
 * The top of RAM is reserved for per-hart stacks, so a loaded image
 * must end at or below LIT_SOC_IMAGE_LIMIT. */

#define LIT_SOC_UART_TX_CAP 65536u              /* power of two */
#define LIT_SOC_UART_RX_CAP 256u                /* power of two */

enum {
    LIT_SOC_RUN_HALTED = 1,   /* every hart is halted */
    LIT_SOC_RUN_EXITED = 2,   /* the guest wrote the poweroff port */
    LIT_SOC_RUN_LIMIT  = 3    /* max_steps reached */
};

typedef struct {
    M cpu;
    uint8_t ram[LIT_SOC_RAM_SIZE];

    uint64_t ticks;
    uint32_t ticks_per_step;

    uint8_t  tx[LIT_SOC_UART_TX_CAP];
    uint32_t tx_head;
    uint32_t tx_tail;
    uint8_t  tx_overflow;

    uint8_t  rx[LIT_SOC_UART_RX_CAP];
    uint32_t rx_head;
    uint32_t rx_tail;

    uint32_t hart_entry[LIT_N];

    uint32_t exit_code;
    uint8_t  powered_off;
} LitSoc;

/* Zero the SoC, install the bus, set the identity graph, and leave hart 0
 * at entry 0 with every other hart halted.  RAM is cleared. */
void lit_soc_init(LitSoc *soc);

/* Cold-boot the CPU without touching RAM.  Registers, flags, exception
 * state, PCs, and the graph are reset; hart 0 runs at `entry`; harts
 * 1..127 are halted with PC 0 and a stack pointer ready.  The timer is
 * zeroed (a zero ticks-per-cycle setting becomes 1), the UART rings and
 * exit code are cleared, and hart entries are cleared.  The loaded image
 * survives. */
void lit_soc_boot(LitSoc *soc, uint32_t entry);

/* Load bytes into RAM.  The region must be inside LIT_SOC_RAM_SIZE; it is
 * recommended to stay below LIT_SOC_IMAGE_LIMIT so the stacks are safe.
 * Returns 1 on success, 0 on a bad range. */
int lit_soc_load(LitSoc *soc, uint32_t addr, const void *data, uint64_t size);
int lit_soc_load_words(LitSoc *soc, uint32_t addr,
                      const uint32_t *words, int n);

/* Load an ELF64 little-endian AArch64 executable image into RAM.  Every
 * PT_LOAD segment must fit below LIT_SOC_IMAGE_LIMIT; its p_memsz bytes
 * are zeroed and its p_filesz bytes copied, so .bss is cleared.  ET_EXEC
 * images (the normal output of a freestanding cross-link) are accepted.
 * Returns 1 and writes the entry address on success, 0 on a malformed,
 * truncated, out-of-range, or non-AArch64 image.  This does not boot the
 * machine: call lit_soc_boot(soc, entry) afterwards. */
int lit_soc_load_elf(LitSoc *soc, const void *image, uint64_t size,
                    uint32_t *entry_out);

/* Run until the guest powers off, every hart halts, or max_steps cycles
 * have executed.  The timer advances once per cycle.  Returns one of
 * LIT_SOC_RUN_*. */
int lit_soc_run(LitSoc *soc, uint64_t max_steps);

/* Split-cycle control for a host that drives harts from separate vCPUs.
 * lit_soc_cycle_begin opens one machine cycle; lit_soc_cycle_step executes
 * one hart (any order, halted harts count as arrived); and
 * lit_soc_cycle_commit commits the graph, adds ticks_per_step once, and
 * returns the cycle distance.  For the same cycles, V, the distance, and
 * ticks match lit_soc_run; A64 effects of a hart land when that hart is
 * stepped, as in m_cycle_step.  The CPU contract applies: one open cycle
 * per process and the host must serialize the calls.  Only call
 * cycle_commit after a successful cycle_begin. */
int lit_soc_cycle_begin(LitSoc *soc);
void lit_soc_cycle_step(LitSoc *soc, int hart);
uint64_t lit_soc_cycle_commit(LitSoc *soc);

int lit_soc_powered_off(const LitSoc *soc);
uint32_t lit_soc_exit_code(const LitSoc *soc);
uint64_t lit_soc_ticks(const LitSoc *soc);

/* Host-side control, mirroring what a guest can do through MMIO. */
void lit_soc_start_hart(LitSoc *soc, int hart, uint32_t entry);
void lit_soc_stop_hart(LitSoc *soc, int hart);
int  lit_soc_hart_entry(const LitSoc *soc, int hart);
uint32_t lit_soc_hart_pc(const LitSoc *soc, int hart);
int  lit_soc_hart_running(const LitSoc *soc, int hart);

/* Console transport.  The guest writes the UART; the host drains the
 * transmit ring into its own buffer.  The host may inject receive bytes.
 * Neither function performs I/O. */
uint32_t lit_soc_console_available(const LitSoc *soc);
uint64_t lit_soc_console_read(LitSoc *soc, void *buf, uint64_t cap);
int lit_soc_console_inject(LitSoc *soc, uint8_t byte);
int lit_soc_uart_tx_overflow(const LitSoc *soc);

#endif
