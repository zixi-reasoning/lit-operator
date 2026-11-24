#ifndef LIT_X86_CPU_H
#define LIT_X86_CPU_H

#include "qom/object.h"
#include "cpu.h"
#include "lit_original.h"

#define TYPE_LIT_X86_CPU X86_CPU_TYPE_NAME("lit")
OBJECT_DECLARE_SIMPLE_TYPE(LITX86CPU, LIT_X86_CPU)

/* Prototype fixed maximum; the runtime count is cluster_count. */
#define LIT_X86_MAX_CLUSTERS 32

/* Group port-I/O cache: cluster 0 performs the access, hidden clusters
 * replay an IN value or skip an OUT.  One TB may contain several INs, so
 * the cache is an array, not a single slot. */
#define LIT_X86_IO_CACHE 16

typedef struct {
    uint32_t port;
    uint32_t value;
    uint32_t size;
} LitGroupIo;

/* Group MMIO cache: cluster 0 performs the transaction; hidden clusters
 * replay the leader's read values and skip writes. */
#define LIT_X86_MMIO_CACHE 64

typedef struct {
    uint64_t addr;
    uint64_t value;
    uint32_t size;
} LitGroupMmio;

struct LITX86CPU {
    X86CPU parent_obj;

    /* cluster 0 is parent_obj; these are clusters 1..count-1.
     * Each is a full X86CPU so env_cpu()/env_archcpu() and the x86
     * helpers see a valid CPUState/ArchCPU layout. */
    X86CPU cluster[LIT_X86_MAX_CLUSTERS - 1];

    LitOriginal lit;
    uint64_t g_v[LIT_X86_MAX_CLUSTERS];
    uint64_t g_src[LIT_X86_MAX_CLUSTERS];
    uint64_t g_gain[LIT_X86_MAX_CLUSTERS];
    uint64_t g_weight[LIT_X86_MAX_CLUSTERS];
    uint64_t old_v[LIT_X86_MAX_CLUSTERS];
    uint64_t next_v[LIT_X86_MAX_CLUSTERS];
    uint32_t old_w[LIT_X86_MAX_CLUSTERS];
    LitGroupIo group_io[LIT_X86_IO_CACHE];
    uint32_t group_io_count;
    LitGroupMmio group_mmio[LIT_X86_MMIO_CACHE];
    uint32_t group_mmio_count;

    uint32_t cluster_count;
    bool linux_mode;
    bool group_exec;
    uint8_t lit_initialized;
};

#endif
