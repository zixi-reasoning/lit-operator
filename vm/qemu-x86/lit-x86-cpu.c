/*
 * LIT x86 CPU: QOM subtype of X86CPU with a LitOriginal cluster group.
 *
 * One guest-visible CPU, cluster_count cluster register files.  Every
 * cluster executes the same TB; group port I/O is performed once, and
 * the LIT graph commits each instruction.  linux-mode=on only moves the
 * graph into the g_* shadow arrays so the x86 ABI stays untouched; the
 * supervision granularity is the whole vCPU in both modes.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qom/object.h"
#include "hw/core/cpu.h"
#include "cpu.h"
#include "tcg/tcg.h"
#include "exec/translation-block.h"
#include "accel/tcg/internal-common.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "lit-x86-cpu.h"
#include "lit-x86.h"

/* Firmware runs on cluster 0 only; guest code is broadcast to the group.
 * Legacy firmware/SMM lives below 1 MiB, OVMF's DXE FV is shadowed at
 * 8 MiB, its PEI temporary RAM sits just below the 2 GiB low-RAM top,
 * and OVMF's pflash mapping is the top 4 MiB of the 32-bit address space.
 * The pflash check must stay below 4 GiB: Linux kernel text is high
 * canonical (0xffffffff8...), not firmware. */
#define LIT_X86_FW_LOW_END   0x00100000ull
#define LIT_X86_FW_DXE_BASE  0x00800000ull
#define LIT_X86_FW_DXE_END   0x00c00000ull
#define LIT_X86_FW_PEI_BASE  0x70000000ull
#define LIT_X86_FW_PEI_END   0x80000000ull
#define LIT_X86_FW_PFLASH    0xffc00000ull
#define LIT_X86_FW_4G        0x100000000ull

static bool lit_x86_firmware_pc(uint64_t pc)
{
    return pc < LIT_X86_FW_LOW_END ||
           (pc >= LIT_X86_FW_DXE_BASE && pc < LIT_X86_FW_DXE_END) ||
           (pc >= LIT_X86_FW_PEI_BASE && pc < LIT_X86_FW_PEI_END) ||
           (pc >= LIT_X86_FW_PFLASH && pc < LIT_X86_FW_4G);
}

static CPUX86State *lit_x86_cluster_env(LITX86CPU *cpu, int cluster)
{
    if (cluster == 0)
        return &cpu->parent_obj.env;
    return &cpu->cluster[cluster - 1].env;
}

static uint64_t lit_x86_get(void *ctx, int cluster, int slot)
{
    LITX86CPU *cpu = ctx;
    CPUX86State *env = lit_x86_cluster_env(cpu, cluster);

    switch (slot) {
    case LIT_GRAPH_V:
        return env->regs[R_EAX];
    case LIT_GRAPH_SRC:
        return env->regs[R_EBX];
    case LIT_GRAPH_GAIN:
        return env->regs[R_ECX];
    case LIT_GRAPH_WEIGHT:
        return env->regs[R_EDX];
    default:
        return 0;
    }
}

static void lit_x86_set(void *ctx, int cluster, int slot, uint64_t value)
{
    LITX86CPU *cpu = ctx;
    CPUX86State *env = lit_x86_cluster_env(cpu, cluster);

    switch (slot) {
    case LIT_GRAPH_V:
        env->regs[R_EAX] = value;
        break;
    case LIT_GRAPH_SRC:
        env->regs[R_EBX] = value;
        break;
    case LIT_GRAPH_GAIN:
        env->regs[R_ECX] = value;
        break;
    case LIT_GRAPH_WEIGHT:
        env->regs[R_EDX] = value;
        break;
    }
}

/* ----- group port I/O ------------------------------------------------ */

bool lit_x86_group_in(void *venv, uint32_t port, int size, uint32_t *value)
{
    CPUX86State *env = venv;
    LITX86CPU *owner = env->lit_owner;
    MemTxAttrs attrs;

    if (owner == 0)
        return false;
    if (env->lit_cluster != 0) {
        for (uint32_t i = 0; i < owner->group_io_count; ++i) {
            if (owner->group_io[i].port == port &&
                owner->group_io[i].size == (uint32_t)size) {
                *value = owner->group_io[i].value;
                return true;
            }
        }
        *value = 0;
        return true;
    }

    attrs = cpu_get_mem_attrs(env);
    switch (size) {
    case 1:
        *value = address_space_ldub(&address_space_io, port, attrs, NULL);
        break;
    case 2:
        *value = address_space_lduw(&address_space_io, port, attrs, NULL);
        break;
    case 4:
        *value = address_space_ldl(&address_space_io, port, attrs, NULL);
        break;
    default:
        return false;
    }
    if (owner->group_io_count < LIT_X86_IO_CACHE) {
        LitGroupIo *e = &owner->group_io[owner->group_io_count++];

        e->port = port;
        e->value = *value;
        e->size = (uint32_t)size;
    }
    return true;
}

bool lit_x86_group_out(void *venv, uint32_t port, int size, uint32_t data)
{
    CPUX86State *env = venv;
    LITX86CPU *owner = env->lit_owner;
    MemTxAttrs attrs;

    if (owner == 0)
        return false;
    if (env->lit_cluster != 0)
        return true; /* one group transaction; hidden clusters skip */

    attrs = cpu_get_mem_attrs(env);
    switch (size) {
    case 1:
        address_space_stb(&address_space_io, port, data, attrs, NULL);
        break;
    case 2:
        address_space_stw(&address_space_io, port, data, attrs, NULL);
        break;
    case 4:
        address_space_stl(&address_space_io, port, data, attrs, NULL);
        break;
    default:
        return false;
    }
    return true;
}

/* ----- group MMIO ---------------------------------------------------- */

/* Cluster 0 performs every MMIO transaction.  A hidden cluster replays
 * the leader's read value and skips the write, so an APIC, serial port,
 * disk or any other MMIO device sees one group transaction, not 32. */
static bool lit_x86_mmio_read(CPUState *cs, vaddr addr, unsigned size,
                              uint64_t *value)
{
    CPUX86State *env = (CPUX86State *)cpu_env(cs);
    LITX86CPU *owner = env->lit_owner;

    if (owner == 0 || env->lit_cluster == 0)
        return false;
    for (uint32_t i = 0; i < owner->group_mmio_count; ++i) {
        if (owner->group_mmio[i].addr == addr &&
            owner->group_mmio[i].size == size) {
            *value = owner->group_mmio[i].value;
            return true;
        }
    }
    *value = 0;
    return true;
}

static void lit_x86_mmio_read_done(CPUState *cs, vaddr addr, unsigned size,
                                   uint64_t value)
{
    CPUX86State *env = (CPUX86State *)cpu_env(cs);
    LITX86CPU *owner = env->lit_owner;

    if (owner == 0 || env->lit_cluster != 0)
        return;
    if (owner->group_mmio_count < LIT_X86_MMIO_CACHE) {
        LitGroupMmio *e = &owner->group_mmio[owner->group_mmio_count++];

        e->addr = addr;
        e->value = value;
        e->size = size;
    }
}

static bool lit_x86_mmio_write(CPUState *cs, vaddr addr, unsigned size,
                               uint64_t value)
{
    CPUX86State *env = (CPUX86State *)cpu_env(cs);

    return env->lit_owner != 0 && env->lit_cluster != 0;
}

/* ----- cluster state ------------------------------------------------- */

static void lit_x86_init(LITX86CPU *cpu)
{
    static const LitClusterOps ops = { lit_x86_get, lit_x86_set };
    LitOriginalConfig cfg;
    CPUX86State *lane0;
    CPUState *pcs;
    int count;

    if (cpu->lit_initialized)
        return;
    count = (int)cpu->cluster_count;
    if (count < 1)
        count = 1;
    if (count > LIT_X86_MAX_CLUSTERS)
        count = LIT_X86_MAX_CLUSTERS;
    cpu->cluster_count = (uint32_t)count;

    pcs = (CPUState *)&cpu->parent_obj;
    lane0 = &cpu->parent_obj.env;
    lane0->lit_owner = cpu;
    lane0->lit_cluster = 0;

    for (int c = 1; c < count && cpu->group_exec; ++c) {
        X86CPU *cc = &cpu->cluster[c - 1];
        CPUState *cs = (CPUState *)cc;
        X86CPU *pcpu = &cpu->parent_obj;

        memset(cc, 0, sizeof(*cc));
        cs->cc = pcs->cc;
        cs->as = pcs->as;
        cs->cpu_ases = pcs->cpu_ases;
        cs->num_ases = pcs->num_ases;
        cs->memory = pcs->memory;
        cs->thread = pcs->thread;
        cs->cpu_index = 1000 + c;
        cs->created = true;
        cs->running = true;
        cs->exception_index = -1;
        cs->neg.can_do_io = 1;
        /* Hidden clusters run on the leader's vCPU thread and share its
         * jump cache; without this tb_lookup() dereferences NULL. */
        cs->tb_jmp_cache = pcs->tb_jmp_cache;
        tlb_init(cs);
        cc->env = *lane0;
        cc->env.lit_owner = cpu;
        cc->env.lit_cluster = (uint32_t)c;
        cc->apic_state = pcpu->apic_state;
        cc->phys_bits = pcpu->phys_bits;
        cc->enable_pmu = pcpu->enable_pmu;
        cc->ucode_rev = pcpu->ucode_rev;
    }

    memset(&cfg, 0, sizeof(cfg));
    cfg.cluster_count = (uint32_t)count;
    cfg.cluster = NULL;
    cfg.g_v = cpu->g_v;
    cfg.g_src = cpu->g_src;
    cfg.g_gain = cpu->g_gain;
    cfg.g_weight = cpu->g_weight;
    cfg.old_v = cpu->old_v;
    cfg.next_v = cpu->next_v;
    cfg.old_w = cpu->old_w;
    if (!lit_original_init(&cpu->lit, &cfg, &ops, cpu)) {
        fprintf(stderr, "lit: bad original-layer config\n");
        exit(1);
    }
    cpu->lit.linux_mode = cpu->linux_mode ? 1 : 0;
    lit_original_graph_init(&cpu->lit);
    for (int i = 0; i < count; ++i) {
        lit_original_set_edge(&cpu->lit, i, (uint32_t)i, 1);
        cpu->g_weight[i] = 1;
    }
    cpu->lit_initialized = 1;
}

static void lit_x86_sync_clusters(LITX86CPU *cpu)
{
    CPUX86State *lane0 = &cpu->parent_obj.env;
    CPUState *pcs = (CPUState *)&cpu->parent_obj;
    int count = (int)cpu->lit.cluster_count;

    if (!cpu->group_exec)
        return;
    for (int c = 1; c < count; ++c) {
        X86CPU *cc = &cpu->cluster[c - 1];
        CPUX86State *env = &cc->env;
        CPUState *cs = (CPUState *)cc;

        env->eip = lane0->eip;
        env->hflags = lane0->hflags;
        env->hflags2 = lane0->hflags2;
        memcpy(env->segs, lane0->segs, sizeof(env->segs));
        env->cr[0] = lane0->cr[0];
        env->cr[3] = lane0->cr[3];
        env->cr[4] = lane0->cr[4];
        env->efer = lane0->efer;
        cs->interrupt_request = 0;
        cs->halted = 0;
        cs->exception_index = -1;
        cs->singlestep_enabled = pcs->singlestep_enabled;
        cs->neg.can_do_io = 1;
    }
}

static void lit_x86_cycle_begin(LITX86CPU *cpu)
{
    CPUX86State *lane0 = &cpu->parent_obj.env;

    lit_x86_init(cpu);
    lane0->lit_owner = cpu;
    lane0->lit_cluster = 0;
    cpu->group_io_count = 0;
    cpu->group_mmio_count = 0;
    lit_x86_sync_clusters(cpu);
    (void)lit_original_cycle_begin(&cpu->lit);
}

static void lit_x86_cycle_commit(LITX86CPU *cpu)
{
    CPUX86State *lane0 = &cpu->parent_obj.env;
    int count = (int)cpu->lit.cluster_count;

    (void)lit_original_cycle_commit(&cpu->lit);

    if (!cpu->group_exec)
        return;
    for (int c = 1; c < count; ++c) {
        X86CPU *cc = &cpu->cluster[c - 1];
        CPUX86State *env = &cc->env;
        CPUState *cs = (CPUState *)cc;

        /* One group, one PC: hidden clusters follow the leader. */
        env->eip = lane0->eip;
        cs->interrupt_request = 0;
        cs->halted = 0;
        cs->exception_index = -1;
    }
}

uintptr_t lit_x86_exec_tb(CPUState *cpu, TranslationBlock *tb)
{
    LITX86CPU *s = LIT_X86_CPU(cpu);
    CPUX86State *lane0 = &s->parent_obj.env;
    uintptr_t ret;
    int count;

    if (lit_x86_firmware_pc(lane0->eip)) {
        return tcg_qemu_tb_exec(lane0, tb->tc.ptr);
    }

    lit_x86_cycle_begin(s);
    ret = tcg_qemu_tb_exec(lane0, tb->tc.ptr);
    count = (int)s->lit.cluster_count;
    for (int c = 1; c < count && s->group_exec; ++c) {
        X86CPU *cc = &s->cluster[c - 1];
        CPUState *cs = (CPUState *)cc;

        if (sigsetjmp(cs->jmp_env, 1) == 0) {
            (void)tcg_qemu_tb_exec(&cc->env, tb->tc.ptr);
        } else {
            /* A hidden-cluster exception must not escape the group. */
            cs->exception_index = -1;
        }
    }
    lit_x86_cycle_commit(s);
    return ret;
}

static bool lit_x86_get_linux_mode(Object *obj, Error **errp)
{
    return LIT_X86_CPU(obj)->linux_mode;
}

static void lit_x86_set_linux_mode(Object *obj, bool value, Error **errp)
{
    LIT_X86_CPU(obj)->linux_mode = value;
}

static bool lit_x86_get_group_exec(Object *obj, Error **errp)
{
    return LIT_X86_CPU(obj)->group_exec;
}

static void lit_x86_set_group_exec(Object *obj, bool value, Error **errp)
{
    LITX86CPU *cpu = LIT_X86_CPU(obj);

    if (cpu->lit_initialized) {
        error_setg(errp, "group-exec must be set before the first guest TB");
        return;
    }
    cpu->group_exec = value;
}

static void lit_x86_cpu_initfn(Object *obj)
{
    LITX86CPU *cpu = LIT_X86_CPU(obj);

    cpu->cluster_count = LIT_X86_MAX_CLUSTERS;
    cpu->linux_mode = false;
    cpu->group_exec = true;
    cpu->lit_initialized = 0;
    object_property_add_uint32_ptr(obj, "cluster-count",
                                   &cpu->cluster_count,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_add_bool(obj, "linux-mode",
                             lit_x86_get_linux_mode,
                             lit_x86_set_linux_mode);
    object_property_add_bool(obj, "group-exec",
                             lit_x86_get_group_exec,
                             lit_x86_set_group_exec);
}

static void lit_x86_cpu_class_init(ObjectClass *oc, const void *data)
{
    CPUClass *cc = CPU_CLASS(oc);

    cc->lit_exec_tb = lit_x86_exec_tb;
    cc->lit_mmio_read = lit_x86_mmio_read;
    cc->lit_mmio_read_done = lit_x86_mmio_read_done;
    cc->lit_mmio_write = lit_x86_mmio_write;
}

static const TypeInfo lit_x86_cpu_type_info = {
    .name = TYPE_LIT_X86_CPU,
    .parent = X86_CPU_TYPE_NAME("max"),
    .instance_size = sizeof(LITX86CPU),
    .instance_align = __alignof__(LITX86CPU),
    .instance_init = lit_x86_cpu_initfn,
    .class_init = lit_x86_cpu_class_init,
};

static void lit_x86_cpu_register_types(void)
{
    type_register_static(&lit_x86_cpu_type_info);
}

type_init(lit_x86_cpu_register_types);
