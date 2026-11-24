/*
 * lit-soc: microvm-derived machine with LIT cluster-group CPUs.
 *
 * Defaults are the product baseline: 4 LIT vCPUs, 8 GiB UMA, CPU type
 * "lit".  The host capacity plan can still override with -smp 12.  The
 * guest sees ordinary x86 CPUs; each LIT vCPU hides its compute clusters
 * behind cluster 0.
 */

#include "qemu/osdep.h"
#include "hw/boards.h"
#include "hw/i386/microvm.h"
#include "qemu/units.h"
#include "target/i386/lit/lit-x86-cpu.h"

#define TYPE_LIT_SOC_MACHINE MACHINE_TYPE_NAME("lit-soc")

static void lit_soc_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "LIT SoC (x86-64 cluster-group machine)";
    mc->default_cpu_type = TYPE_LIT_X86_CPU;
    mc->default_cpus = 4;
    mc->default_ram_size = 8 * GiB;
}

static const TypeInfo lit_soc_info = {
    .name = TYPE_LIT_SOC_MACHINE,
    .parent = TYPE_MICROVM_MACHINE,
    .class_init = lit_soc_class_init,
};

static void lit_soc_register(void)
{
    type_register_static(&lit_soc_info);
}

type_init(lit_soc_register);
