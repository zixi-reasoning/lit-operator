/*
 * QEMU LIT CPU helpers
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/main-loop.h"
#include "cpu.h"
#include "exec/helper-proto.h"
#include "exec/cpu-common.h"
#include "hw/lit/lit-board.h"

/*
 * One QEMU instruction is one hart's slot in one machine cycle.  The
 * board barrier waits for every running hart, runs one AArch64
 * instruction per hart, commits the graph transition, publishes each
 * hart's next PC, and then returns every vCPU to its own program.
 * The guest never issues a broadcast: the shared translated program
 * and the barrier are the broadcast.
 *
 * A vCPU whose hart is halted parks here instead of spinning, and the
 * commit that starts that hart wakes it.  Both the halted test and the
 * wake happen under the BQL, which is the lock QEMU's idle loop uses,
 * so a wakeup cannot fall between the idle test and the sleep.
 */
static G_NORETURN void lit_park(CPUState *cs)
{
    cs->exception_index = EXCP_HALTED;
    cpu_loop_exit(cs);
}

static bool lit_should_park(CPUState *cs, unsigned hart)
{
    bool park;

    bql_lock();
    park = !lit_board_hart_running(hart) || lit_board_finished();
    /*
     * A guest can power off while this vCPU is between two helper
     * calls.  The open cycle still expects its arrival, so entering
     * QEMU halt now would deadlock the barrier.  Stay runnable for one
     * more helper, arrive, and only park after the cycle closes.
     */
    if (park && lit_board_hart_owes_arrival(hart)) {
        park = false;
    }
    if (park) {
        qatomic_set(&cs->halted, 1);
    }
    bql_unlock();
    return park;
}

void helper_lit_cycle(CPUArchState *env)
{
    CPUState *cs = env_cpu(env);
    unsigned hart = env->hart;

    if (hart >= lit_board_hart_count()) {
        qatomic_set(&cs->halted, 1);
        lit_park(cs);
    }

    lit_board_vcpu_cycle(cs, hart);

    if (lit_should_park(cs, hart)) {
        lit_park(cs);
    }
}
