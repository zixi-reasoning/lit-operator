/*
 * QEMU LIT CPU
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/qemu-print.h"
#include "qemu/module.h"
#include "exec/exec-all.h"
#include "exec/translation-block.h"
#include "exec/cputlb.h"
#include "exec/page-protection.h"
#include "hw/core/sysemu-cpu-ops.h"
#include "accel/tcg/cpu-ops.h"
#include "hw/lit/lit-board.h"
#include "cpu.h"

static void lit_cpu_set_pc(CPUState *cs, vaddr value)
{
    LitCPU *cpu = LIT_CPU(cs);

    cpu->env.pc = value;
}

static vaddr lit_cpu_get_pc(CPUState *cs)
{
    LitCPU *cpu = LIT_CPU(cs);

    return cpu->env.pc;
}

/*
 * Each vCPU advances inside helper_lit_cycle() behind the board
 * barrier, so QEMU itself has no interrupt source.  A running hart
 * still has work on every cycle: it must enter the barrier and issue
 * one instruction.  Reporting false here would let QEMU classify an
 * unhalted vCPU as idle and put it to sleep, while the barrier waits
 * for its arrival.  A parked hart reports no work and sleeps until the
 * cycle commit that starts it kicks it.
 */
static bool lit_cpu_has_work(CPUState *cs)
{
    LitCPU *cpu = LIT_CPU(cs);

    return lit_board_hart_has_work(cpu->env.hart);
}

static bool lit_cpu_exec_halt(CPUState *cs)
{
    return false;
}

static bool lit_cpu_exec_interrupt(CPUState *cs, int interrupt_request)
{
    return false;
}

static int lit_cpu_mmu_index(CPUState *cs, bool ifetch)
{
    return 0;
}

static void lit_cpu_synchronize_from_tb(CPUState *cs,
                                             const TranslationBlock *tb)
{
    tcg_debug_assert(!tcg_cflags_has(cs, CF_PCREL));
    cpu_env(cs)->pc = tb->pc;
}

static void lit_restore_state_to_opc(CPUState *cs,
                                          const TranslationBlock *tb,
                                          const uint64_t *data)
{
    cpu_env(cs)->pc = data[0];
}

static void lit_cpu_reset_hold(Object *obj, ResetType type)
{
    CPUState *cs = CPU(obj);
    LitCPU *cpu = LIT_CPU(obj);
    LitCPUClass *tcc = LIT_CPU_GET_CLASS(obj);
    CPUArchState *env = &cpu->env;

    if (tcc->parent_phases.hold) {
        tcc->parent_phases.hold(obj, type);
    }

    env->hart = cs->cpu_index >= 0 ? (uint32_t)cs->cpu_index : 0;
    if (env->hart >= lit_board_hart_count()) {
        env->hart = 0;
    }
    /*
     * The board has already been loaded and booted by the machine's init
     * hook.  Reset must not reboot it: QEMU resets the CPU again after
     * machine creation, and the guest image is not a reset vector.
     * Park the vCPU of a hart that the model is not running; a later
     * hart-start MMIO write wakes it from the cycle commit.
     */
    env->pc = lit_board_hart_pc(env->hart);
    cs->halted = lit_board_hart_running(env->hart) ? 0 : 1;
}

static bool lit_cpu_tlb_fill(CPUState *cs, vaddr address, int size,
                                  MMUAccessType access_type, int mmu_idx,
                                  bool probe, uintptr_t retaddr)
{
    /*
     * There is no MMU.  The 1 MiB RAM is mapped at zero by the machine,
     * and QEMU only needs this translation to obtain the host pointer for
     * an instruction page; instruction bytes themselves are consumed by
     * the C model, not by the generated TCG code.
     */
    tlb_set_page(cs, address & TARGET_PAGE_MASK, address & TARGET_PAGE_MASK,
                 PAGE_READ | PAGE_WRITE | PAGE_EXEC, mmu_idx,
                 TARGET_PAGE_SIZE);
    return true;
}

static hwaddr lit_cpu_get_phys_page_debug(CPUState *cs, vaddr addr)
{
    return addr;
}

static void lit_cpu_dump_state(CPUState *cs, FILE *f, int flags)
{
    CPUArchState *env = cpu_env(cs);
    uint64_t graph[4];

    qemu_fprintf(f, "PC=%016" PRIx64 " hart=%u",
                 env->pc, env->hart);
    if (lit_board_graph(env->hart, graph)) {
        qemu_fprintf(f, " V=%016" PRIx64 " src=%u gain=%016" PRIx64
                     " weight=%016" PRIx64,
                     graph[0], (unsigned)graph[1], graph[2], graph[3]);
    }
    qemu_fprintf(f, "\n");
}

static void lit_cpu_realize(DeviceState *dev, Error **errp)
{
    CPUState *cs = CPU(dev);
    LitCPUClass *tcc = LIT_CPU_GET_CLASS(dev);
    Error *local_err = NULL;

    cpu_exec_realizefn(cs, &local_err);
    if (local_err != NULL) {
        error_propagate(errp, local_err);
        return;
    }
    qemu_init_vcpu(cs);
    cpu_reset(cs);

    tcc->parent_realize(dev, errp);
}

static const SysemuCPUOps lit_sysemu_ops = {
    .has_work = lit_cpu_has_work,
    .get_phys_page_debug = lit_cpu_get_phys_page_debug,
};

static const TCGCPUOps lit_tcg_ops = {
    .initialize = lit_translate_init,
    .translate_code = lit_translate_code,
    .synchronize_from_tb = lit_cpu_synchronize_from_tb,
    .restore_state_to_opc = lit_restore_state_to_opc,
    .tlb_fill = lit_cpu_tlb_fill,
    .cpu_exec_interrupt = lit_cpu_exec_interrupt,
    .cpu_exec_halt = lit_cpu_exec_halt,
};

static ObjectClass *lit_cpu_class_by_name(const char *cpu_model)
{
    return object_class_by_name(cpu_model);
}

static void lit_cpu_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    CPUClass *cc = CPU_CLASS(oc);
    LitCPUClass *tcc = LIT_CPU_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    device_class_set_parent_realize(dc, lit_cpu_realize,
                                    &tcc->parent_realize);
    resettable_class_set_parent_phases(rc, NULL, lit_cpu_reset_hold, NULL,
                                       &tcc->parent_phases);

    cc->class_by_name = lit_cpu_class_by_name;
    cc->mmu_index = lit_cpu_mmu_index;
    cc->dump_state = lit_cpu_dump_state;
    cc->set_pc = lit_cpu_set_pc;
    cc->get_pc = lit_cpu_get_pc;
    cc->sysemu_ops = &lit_sysemu_ops;
    cc->tcg_ops = &lit_tcg_ops;
}

static const TypeInfo lit_cpu_type_info[] = {
    {
        .name = TYPE_LIT_CPU,
        .parent = TYPE_CPU,
        .instance_size = sizeof(LitCPU),
        .instance_align = __alignof__(LitCPU),
        .class_size = sizeof(LitCPUClass),
        .class_init = lit_cpu_class_init,
    },
};

DEFINE_TYPES(lit_cpu_type_info)
