/*
 * LIT board bridge
 *
 * QEMU's TCG backend and the LIT machine meet here.  The C model in
 * hw/lit/model/ owns the board: native 1 MiB fallback RAM (a host may
 * attach more, but this machine does not yet), UART, timer, vCPU
 * control, and poweroff.  After M0a one M is one vCPU: 128 compute
 * clusters (lanes) share one PC and one instruction stream, halt as a
 * group, and hold the graph in their register files.
 *
 * M0b composes 128 M on the board; M0c maps one QEMU vCPU to each
 * 128-lane M, and M0.4 binds a QEMU-owned 8 GiB fixed-UMA region.  The
 * 128-way barrier is the cycle boundary; each running hart steps its
 * own M and the last arrival commits all M.  hello, broadcast, and
 * allharts pass with 128 QEMU vCPUs.
 *
 * The barrier was meant to make the hardware broadcast visible to QEMU:
 * the translated program is shared and one instruction issue reaches all
 * running harts.  It is internal to the machine, not a guest-visible
 * device.
 *
 * This is a CPU/SoC bridge, not a peripheral ABI.  The board is a CPU
 * and SoC, not a lane device.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_LIT_LIT_BOARD_H
#define HW_LIT_LIT_BOARD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Zero the board, install the identity one-hot graph, stop every hart. */
void lit_board_init(void);

/* Bind QEMU-owned RAM to the model.  The buffer must satisfy
 * lit_soc_attach_ram() (4 KiB aligned, 1 MiB..8 GiB). */
bool lit_board_attach_ram(void *ram, uint64_t size);

/* Load an ELF64 little-endian AArch64 ET_EXEC image into board RAM.
 * Returns true and writes the entry address, or false if the image is
 * rejected; on failure RAM is untouched. */
bool lit_board_load_elf(const void *image, uint64_t size,
                             uint64_t *entry);

/* Cold-boot the vCPU group at entry.  The M0a board carries one group;
 * the pre-M0a bridge's per-hart park policy is M0c work. */
void lit_board_boot(uint64_t entry);

/* The active instruction/data RAM, mapped at guest address zero.  It is
 * the native 1 MiB fallback unless the board attaches host RAM through
 * lit_soc_attach_ram().  The model-internal MMIO window starts at the
 * 8 GiB boundary (0x2_0000_0000), but the QEMU machine still uses the
 * fallback RAM. */
void *lit_board_ram(void);
size_t lit_board_ram_size(void);

unsigned lit_board_hart_count(void);
uint64_t lit_board_hart_pc(unsigned hart);
bool lit_board_hart_running(unsigned hart);

/* Register one QEMU vCPU with the pre-M0a bridge.  Slot h is the hart
 * index of the old mapping; M0c maps one QEMU vCPU to one 128-lane M. */
struct CPUState;
void lit_board_register_vcpu(struct CPUState *cs, unsigned hart);

/* One vCPU's instruction slot in the current machine cycle.  The call
 * blocks until all running harts have arrived, commits the cycle, then
 * returns with the model PC already recorded.  A non-running hart
 * returns immediately and must park itself. */
void lit_board_vcpu_cycle(struct CPUState *cs, unsigned hart);

/* Reference single-caller cycle used by the standalone model tests.
 * It does not participate in the vCPU barrier. */
void lit_board_run_cycle(void);

/* True once every hart halted, or once the guest wrote the poweroff port. */
bool lit_board_finished(void);

/* True once finished and no machine cycle is open.  The console timer
 * uses this for shutdown: a guest may power off from inside a cycle,
 * and the other expected harts must still arrive and commit. */
bool lit_board_quiescent(void);

/* True if this vCPU must be scheduled: either a cycle is open and the
 * hart owes an arrival in it, or the hart is running and the machine
 * is not finished.  Used for QEMU's has_work hook so an unhalted vCPU
 * is not classified as idle and left asleep outside the barrier. */
bool lit_board_hart_has_work(unsigned hart);

/* True if an open cycle expects this hart and it has not arrived yet.
 * A vCPU must fulfill that arrival before it is allowed to park, even
 * if the guest stopped or powered off the machine mid-cycle. */
bool lit_board_hart_owes_arrival(unsigned hart);
bool lit_board_powered_off(void);
uint32_t lit_board_exit_code(void);

uint32_t lit_board_console_available(void);
uint64_t lit_board_console_read(void *buf, uint64_t cap);

/* Copy x0..x3 of one hart (V, src, gain, weight) for CPU state dumps. */
bool lit_board_graph(unsigned hart, uint64_t out[4]);

#endif /* HW_LIT_LIT_BOARD_H */
