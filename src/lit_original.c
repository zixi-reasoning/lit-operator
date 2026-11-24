/*
 * lit_original.c — LIT original layer: broadcast group, V/F graph, Hamming
 *
 * ISA-agnostic by construction.  The commodity instruction engine
 * (QEMU x86-64) owns the cluster register file; this file owns the shared
 * PC, the group halt/done bits, the graph transition/commit, and the
 * weighted Hamming distance.  Cluster count is runtime configuration;
 * all storage is supplied by the host.  No allocation, no host I/O, no
 * commodity instruction table.
 */

#include "lit_original.h"

#include <string.h>

static uint64_t lit_popcount_u64(uint64_t x)
{
    uint64_t n = 0;

    while (x != 0) {
        x &= x - 1;
        ++n;
    }
    return n;
}

/* Slot indices wrap modulo the runtime cluster count, so a value written
 * directly into a graph register can never index outside the machine. */
static unsigned graph_slot_index(const LitOriginal *o, uint64_t src)
{
    return (unsigned)(src % (uint64_t)o->cluster_count);
}

static uint64_t graph_term(const LitOriginal *o, const uint64_t *old_v,
                           uint64_t src, uint64_t gain)
{
    return old_v[graph_slot_index(o, src)] * gain;
}

/* Native mode reads/writes the cluster register file (inline or through
 * host callbacks); Linux mode uses the shadow arrays and leaves the
 * commodity ABI untouched. */
static uint64_t slot_v(const LitOriginal *o, int i)
{
    if (o->linux_mode)
        return o->g_v[i];
    if (o->cluster_ops.get)
        return o->cluster_ops.get(o->cluster_ctx, i, LIT_GRAPH_V);
    return o->cluster[i].r[LIT_GRAPH_V];
}

static uint64_t slot_src(const LitOriginal *o, int i)
{
    if (o->linux_mode)
        return o->g_src[i];
    if (o->cluster_ops.get)
        return o->cluster_ops.get(o->cluster_ctx, i, LIT_GRAPH_SRC);
    return o->cluster[i].r[LIT_GRAPH_SRC];
}

static uint64_t slot_gain(const LitOriginal *o, int i)
{
    if (o->linux_mode)
        return o->g_gain[i];
    if (o->cluster_ops.get)
        return o->cluster_ops.get(o->cluster_ctx, i, LIT_GRAPH_GAIN);
    return o->cluster[i].r[LIT_GRAPH_GAIN];
}

static uint64_t slot_weight(const LitOriginal *o, int i)
{
    if (o->linux_mode)
        return o->g_weight[i];
    if (o->cluster_ops.get)
        return o->cluster_ops.get(o->cluster_ctx, i, LIT_GRAPH_WEIGHT);
    return o->cluster[i].r[LIT_GRAPH_WEIGHT];
}

static void slot_set_native(LitOriginal *o, int i, int slot, uint64_t value)
{
    if (o->cluster_ops.set)
        o->cluster_ops.set(o->cluster_ctx, i, slot, value);
    else
        o->cluster[i].r[slot] = value;
}

int lit_original_init(LitOriginal *o, const LitOriginalConfig *cfg,
                      const LitClusterOps *ops, void *ctx)
{
    if (o == 0 || cfg == 0 || cfg->cluster_count == 0)
        return 0;
    if (cfg->cluster == 0 &&
        (ops == 0 || ops->get == 0 || ops->set == 0))
        return 0;
    if (cfg->g_v == 0 || cfg->g_src == 0 ||
        cfg->g_gain == 0 || cfg->g_weight == 0 || cfg->old_v == 0 ||
        cfg->next_v == 0 || cfg->old_w == 0)
        return 0;
    memset(o, 0, sizeof(*o));
    o->cluster = cfg->cluster;
    o->g_v = cfg->g_v;
    o->g_src = cfg->g_src;
    o->g_gain = cfg->g_gain;
    o->g_weight = cfg->g_weight;
    o->cycle.old_v = cfg->old_v;
    o->cycle.next_v = cfg->next_v;
    o->cycle.old_w = cfg->old_w;
    o->cycle.count = cfg->cluster_count;
    o->cluster_count = cfg->cluster_count;
    if (ops != 0)
        o->cluster_ops = *ops;
    o->cluster_ctx = ctx;
    o->halted = 0;
    o->done = 0;
    o->linux_mode = 0;
    o->graph_identity = 0;
    o->cycle.active = 0;
    o->cycle.issued = 0;
    return 1;
}

void lit_original_reset(LitOriginal *o)
{
    if (o == 0)
        return;
    o->pc = 0;
    o->distance = 0;
    o->halted = 0;
    o->done = 0;
    o->cycle.active = 0;
    o->cycle.issued = 0;
}

void lit_original_graph_init(LitOriginal *o)
{
    if (o == 0)
        return;
    o->graph_identity = 0;
    for (int i = 0; i < (int)o->cluster_count; ++i) {
        if (o->linux_mode) {
            o->g_v[i] = 0;
            o->g_src[i] = (uint64_t)i;
            o->g_gain[i] = 0;
            o->g_weight[i] = 1;
        } else {
            slot_set_native(o, i, LIT_GRAPH_V, 0);
            slot_set_native(o, i, LIT_GRAPH_SRC, (uint64_t)i);
            slot_set_native(o, i, LIT_GRAPH_GAIN, 0);
            slot_set_native(o, i, LIT_GRAPH_WEIGHT, 1);
        }
    }
}

int lit_original_set_edge(LitOriginal *o, int i, uint32_t src, uint64_t gain)
{
    if (o == 0 || i < 0 || i >= (int)o->cluster_count ||
        src >= o->cluster_count)
        return 0;
    if (o->linux_mode) {
        o->g_src[i] = src;
        o->g_gain[i] = gain;
        o->graph_identity = 1;
        for (int j = 0; j < (int)o->cluster_count; ++j) {
            if (o->g_src[j] != (uint64_t)j || o->g_gain[j] != 1) {
                o->graph_identity = 0;
                break;
            }
        }
        return 1;
    }
    slot_set_native(o, i, LIT_GRAPH_SRC, src);
    slot_set_native(o, i, LIT_GRAPH_GAIN, gain);
    return 1;
}

int lit_original_cycle_begin(LitOriginal *o)
{
    int n;

    if (o == 0 || o->done || o->cycle.active)
        return 0;
    if (o->halted) {
        o->done = 1;
        return 0;
    }
    n = (int)o->cluster_count;
    /* The Linux shadow graph is not guest-writable; when it is the
     * identity, V_next is V and d is zero.  This is exact, not an
     * approximation, and avoids a cluster walk on every Linux cycle. */
    if (o->linux_mode && o->graph_identity) {
        o->cycle.active = 1;
        o->cycle.issued = 0;
        return 1;
    }
    for (int i = 0; i < n; ++i) {
        o->cycle.old_v[i] = slot_v(o, i);
        o->cycle.old_w[i] = (uint32_t)slot_weight(o, i);
    }
    for (int i = 0; i < n; ++i) {
        o->cycle.next_v[i] = graph_term(o, o->cycle.old_v, slot_src(o, i),
                                        slot_gain(o, i));
    }
    o->cycle.active = 1;
    o->cycle.issued = 0;
    return 1;
}

uint64_t lit_original_cycle_commit(LitOriginal *o)
{
    uint64_t dist = 0;
    int n;

    if (o == 0 || !o->cycle.active)
        return 0;
    if (o->linux_mode && o->graph_identity) {
        o->distance = 0;
        o->cycle.active = 0;
        if (o->halted)
            o->done = 1;
        return 0;
    }
    n = (int)o->cluster_count;
    /* The graph commit is global over all clusters, including the final
     * transition of a group that halted during this cycle. */
    for (int i = 0; i < n; ++i) {
        if (o->linux_mode)
            o->g_v[i] = o->cycle.next_v[i];
        else
            slot_set_native(o, i, LIT_GRAPH_V, o->cycle.next_v[i]);
        dist += (uint64_t)o->cycle.old_w[i]
              * lit_popcount_u64(o->cycle.old_v[i] ^ o->cycle.next_v[i]);
    }
    o->distance = dist;
    o->cycle.active = 0;
    if (o->halted)
        o->done = 1;
    return dist;
}

uint64_t lit_original_step(LitOriginal *o, LitIssueFn issue, void *ctx)
{
    if (o == 0)
        return 0;
    if (!lit_original_cycle_begin(o))
        return 0;
    if (issue != 0)
        issue(ctx);
    return lit_original_cycle_commit(o);
}

uint64_t lit_original_run(LitOriginal *o, LitIssueFn issue, void *ctx,
                          uint64_t max_cycles)
{
    uint64_t cycles = 0;

    if (o == 0)
        return 0;
    while (cycles < max_cycles && !o->done) {
        if (!lit_original_cycle_begin(o))
            break;
        if (issue != 0)
            issue(ctx);
        (void)lit_original_cycle_commit(o);
        ++cycles;
    }
    return cycles;
}

uint64_t lit_original_distance(const LitOriginal *o)
{
    return o ? o->distance : 0;
}

int lit_soc_init(LitSoc *s, LitOriginal *vcpu, uint32_t vcpu_count,
                 uint8_t *ram, uint64_t ram_size, uint32_t soc_id)
{
    if (s == 0 || vcpu == 0 || vcpu_count == 0)
        return 0;
    s->vcpu = vcpu;
    s->vcpu_count = vcpu_count;
    s->ram = ram;
    s->ram_size = ram_size;
    s->soc_id = soc_id;
    return 1;
}

uint64_t distance_hamming(const uint64_t *a, const uint64_t *b,
                          const uint32_t *w, uint32_t cluster_count)
{
    uint64_t d = 0;

    if (a == 0 || b == 0 || w == 0)
        return 0;
    for (uint32_t i = 0; i < cluster_count; ++i) {
        uint64_t diff = a[i] ^ b[i];

        d += (uint64_t)w[i] * lit_popcount_u64(diff);
    }
    return d;
}
