/*
 * LIT board bridge
 *
 * QEMU's TCG backend and the LIT machine meet here.  The C model in
 * hw/lit/model/ owns the whole SoC: 128 harts, 1 MiB of RAM, UART,
 * timer, hart control, and poweroff.  The machine initializes one static
 * board and creates one QEMU vCPU per hart.  Each vCPU's helper enters
 * lit_board_vcpu_cycle(); a 128-way barrier collects one instruction
 * from every running hart, commits one machine cycle, and then lets
 * every vCPU continue from its own PC.
 *
 * That barrier is the hardware broadcast made visible to QEMU: the
 * translated program is shared, one instruction issue reaches all
 * running harts, and a guest never writes a broadcast instruction.  The
 * barrier is internal to the machine, not a guest-visible device.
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

/* Load an ELF64 little-endian AArch64 ET_EXEC image into board RAM.
 * Returns true and writes the entry address, or false if the image is
 * rejected; on failure RAM is untouched. */
bool lit_board_load_elf(const void *image, uint64_t size,
                             uint32_t *entry);

/* Boot hart 0 at entry and leave harts 1..127 parked. */
void lit_board_boot(uint32_t entry);

/* The flat 1 MiB instruction/data RAM, mapped at guest address zero. */
void *lit_board_ram(void);
size_t lit_board_ram_size(void);

unsigned lit_board_hart_count(void);
uint32_t lit_board_hart_pc(unsigned hart);
bool lit_board_hart_running(unsigned hart);

/* Register one QEMU vCPU with the board.  Hart h is served by vCPU h. */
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
