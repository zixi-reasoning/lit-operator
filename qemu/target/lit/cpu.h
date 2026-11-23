/*
 * QEMU LIT CPU
 *
 * LIT is a 128-hart AArch64-style machine whose register files also
 * hold the dynamic LIT graph.  QEMU runs one vCPU per hart; every
 * translated instruction enters the board barrier, and one machine
 * cycle commits after all running harts have arrived.  Each vCPU keeps
 * its own hart's PC.  The C model in hw/lit/model/ remains the
 * authority for instruction execution.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef TARGET_LIT_CPU_H
#define TARGET_LIT_CPU_H

#include "cpu-qom.h"
#include "exec/cpu-defs.h"

#define CPU_RESOLVING_TYPE TYPE_LIT_CPU

typedef struct CPUArchState {
    /* This vCPU's hart PC after its last committed cycle. */
    uint64_t pc;
    /* Hart index (0..127); matches the vCPU index. */
    uint32_t hart;
} CPUArchState;

struct ArchCPU {
    CPUState parent_obj;
    CPUArchState env;
};

/**
 * LitCPUClass:
 * @parent_realize: The parent class' realize handler.
 * @parent_phases: The parent class' reset phase handlers.
 */
struct LitCPUClass {
    CPUClass parent_class;
    DeviceRealize parent_realize;
    ResettablePhases parent_phases;
};

void lit_translate_init(void);
void lit_translate_code(CPUState *cs, TranslationBlock *tb,
                             int *max_insns, vaddr pc, void *host_pc);

static inline void cpu_get_tb_cpu_state(CPUArchState *env, vaddr *pc,
                                        uint64_t *cs_base, uint32_t *pflags)
{
    *pc = env->pc;
    *cs_base = 0;
    *pflags = 0;
}

#include "exec/cpu-all.h"

#endif /* TARGET_LIT_CPU_H */
