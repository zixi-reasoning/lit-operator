/*
 * lit_original.h — the LIT original layer, independent of the commodity ISA
 *
 * A LIT SoC is n LIT vCPUs.  A LIT vCPU is cluster_count compute clusters
 * sharing one PC and one instruction stream.  A compute cluster is a
 * 32-slot 64-bit register file.  Broadcast happens only inside one vCPU,
 * across its clusters; vCPUs have independent PCs and never broadcast to
 * each other.
 *
 * The commodity instruction set owns the cluster register file (x86-64
 * in the QEMU backend).  This layer owns only the original architecture:
 *
 *   - one shared PC and one group halt/done bit;
 *   - the V/F graph, one in-edge per slot;
 *   - the global per-cycle transition/commit over all clusters;
 *   - the weighted Hamming distance.
 *
 * Native graph ABI: cluster i uses r[0]=V, r[1]=src, r[2]=gain,
 * r[3]=weight.  The host supplies LitClusterOps to read/write those four
 * slots in its own register file.  Linux mode moves the graph into the
 * g_* shadow arrays so r[0..3] stay ordinary commodity registers; the
 * graph still advances every cycle.
 *
 * cluster_count and the SoC vcpu_count are runtime configuration, not
 * compile-time constants.  The host supplies all storage; this layer has
 * no allocator and no host I/O.
 */

#ifndef LIT_ORIGINAL_H
#define LIT_ORIGINAL_H

#include <stdint.h>

/* Default product sizes.  The actual counts live in cluster_count /
 * vcpu_count and may be changed by the host at init time. */
#define LIT_N 32
#define LIT_SOC_VCPUS 4
#define LIT_SOC_SILICON_VCPUS 128

/* UMA is built from fixed 8 GiB die granules; the SoC stacks N of them. */
#define LIT_SOC_MEM_DIE_SIZE (8ull * 1024ull * 1024ull * 1024ull)

#define LIT_CLUSTER_REGS 32

/* One compute cluster is one 32-slot register file.  The x86-64 host
 * maps its GPR/SIMD/control slots into this file; the LIT graph uses
 * slots 0..3.  A host that keeps the commodity registers elsewhere can
 * supply LitClusterOps instead of using the cluster array. */
typedef struct {
    uint64_t r[LIT_CLUSTER_REGS];
} LitCluster;

/* Graph register map, relative to a cluster's register file. */
#define LIT_GRAPH_V       0
#define LIT_GRAPH_SRC     1
#define LIT_GRAPH_GAIN    2
#define LIT_GRAPH_WEIGHT  3

/* Split-cycle scratch for one vCPU.  All arrays are host-supplied and
 * have cycle.count entries. */
typedef struct {
    uint64_t *old_v;
    uint64_t *next_v;
    uint32_t *old_w;
    uint32_t count;
    uint8_t  active;
    uint8_t  issued;
} LitCycle;

/* Commodity register-file adapter.  The LIT layer never dereferences a
 * host CPU struct; the host supplies these callbacks.  In native mode
 * both must be non-NULL when the cluster array is not the register file.
 * In Linux mode they are not used for the graph because the shadow
 * arrays are authoritative. */
typedef struct {
    uint64_t (*get)(void *ctx, int cluster, int slot);
    void     (*set)(void *ctx, int cluster, int slot, uint64_t value);
} LitClusterOps;

/* One commodity issue for the whole group.  The host must apply the same
 * instruction to all cluster_count cluster register banks; this callback is
 * the only place where the commodity ISA is allowed to run. */
typedef void (*LitIssueFn)(void *ctx);

/* Host-supplied storage for one vCPU.  Every pointer must reference at
 * least cluster_count entries; the layer never allocates or frees them.
 * `cluster` may be NULL when `ops` supplies both get and set (the QEMU
 * CPUX86State path); otherwise it must point to cluster_count clusters. */
typedef struct {
    uint32_t cluster_count;
    LitCluster *cluster;   /* [cluster_count], native register file */
    uint64_t *g_v;         /* [cluster_count], Linux shadow graph */
    uint64_t *g_src;
    uint64_t *g_gain;
    uint64_t *g_weight;
    uint64_t *old_v;       /* [cluster_count], cycle scratch */
    uint64_t *next_v;
    uint32_t *old_w;
} LitOriginalConfig;

typedef struct {
    LitCluster *cluster;
    uint64_t *g_v;
    uint64_t *g_src;
    uint64_t *g_gain;
    uint64_t *g_weight;
    LitCycle cycle;
    LitClusterOps cluster_ops;
    void *cluster_ctx;
    uint64_t pc;              /* one shared byte address for the group */
    uint64_t distance;        /* weighted Hamming of the last commit */
    uint32_t cluster_count;   /* runtime cluster count for this vCPU */
    uint32_t id;              /* vCPU identity, not cluster identity */
    uint8_t  halted;          /* group halt flag; stops the whole group */
    uint8_t  done;            /* halted and no cycle remains */
    uint8_t  linux_mode;      /* graph uses g_*; commodity regs untouched */
    uint8_t  graph_identity;  /* Linux fast path: src[i]=i, gain[i]=1 */
    uint8_t  pad[4];
} LitOriginal;

/* Logical SoC container.  The host supplies the vCPU array; vcpu_count
 * is runtime configuration (product default 4, silicon target 128). */
typedef struct {
    LitOriginal *vcpu;       /* [vcpu_count] */
    uint32_t vcpu_count;
    uint8_t *ram;            /* 8 GiB die granule UMA, host-provided */
    uint64_t ram_size;
    uint32_t soc_id;
} LitSoc;

/* Initialise the logical SoC container.  The host still initialises each
 * LitOriginal in vcpu[]; this call only binds the vCPU array and UMA.
 * Returns 1 on success, 0 on bad arguments. */
int lit_soc_init(LitSoc *s, LitOriginal *vcpu, uint32_t vcpu_count,
                 uint8_t *ram, uint64_t ram_size, uint32_t soc_id);

/* Initialise a vCPU from host storage.  Returns 1 on success, 0 on bad
 * arguments (zero count, missing storage pointers). */
int lit_original_init(LitOriginal *o, const LitOriginalConfig *cfg,
                      const LitClusterOps *ops, void *ctx);

/* Reset PC, halt/done and any open cycle; keep cluster registers/graph. */
void lit_original_reset(LitOriginal *o);

/* Install the boot graph: V=0, src=i, gain=0, weight=1. */
void lit_original_graph_init(LitOriginal *o);

/* Set one in-edge.  Returns 0 on bad arguments. */
int lit_original_set_edge(LitOriginal *o, int i, uint32_t src, uint64_t gain);

/* Open one group cycle.  Returns 1 when the host must issue one
 * commodity instruction to all clusters, 0 when the group is halted/done
 * or a cycle is already open. */
int lit_original_cycle_begin(LitOriginal *o);

/* Commit the graph globally over all clusters.  The host must have
 * issued exactly one broadcast instruction since cycle_begin().  Returns
 * the weighted Hamming distance for this cycle. */
uint64_t lit_original_cycle_commit(LitOriginal *o);

/* Run one full LIT cycle: broadcast -> VF transition -> commit ->
 * Hamming.  The three phases are hard-wired here; a normal host calls
 * only this function and never drives the phases by hand.  Returns the
 * weighted Hamming distance for this cycle. */
uint64_t lit_original_step(LitOriginal *o, LitIssueFn issue, void *ctx);

/* Run the LIT cycle: begin, one broadcast issue, commit.  This is the
 * hard-wired group loop; the commodity ISA only appears in `issue`.
 * Returns the number of cycles run (stopping at done or max_cycles). */
uint64_t lit_original_run(LitOriginal *o, LitIssueFn issue, void *ctx,
                          uint64_t max_cycles);

uint64_t lit_original_distance(const LitOriginal *o);

/* Standalone weighted Hamming over cluster_count slots:
 *     sum_i w[i] * popcount(a[i] xor b[i]). */
uint64_t distance_hamming(const uint64_t *a, const uint64_t *b,
                          const uint32_t *w, uint32_t cluster_count);

#endif /* LIT_ORIGINAL_H */
