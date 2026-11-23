---
name: lit-dynamic-graph
description: "LIT's V/F graph is unified into the 128-core A64 register file, one C machine and one m_step cycle"
metadata:
  node_type: memory
  type: project
  originSessionId: 029df8ab-8a7d-443f-9b60-7a7acdfe3066
  modified: 2026-11-23T07:18:27.126Z
---

The user rejected a separate V/F layer and design 2 ("不是，你要把它统一到那个128核的处理器里啊…你C语言也要统一，RTL也要统一啊"). The graph is mapped into the same 128-core A64 register files. There are no `S`/`F` C types and no `evolve`/`graph_run`/reconnect APIs. Since 2026-11-23 the project is C-only; the RTL that once mirrored this map is deleted (backup at `/tmp/TypeBall-rtl-backup-20261123.tar.gz`).

**Register map:**

```text
x0  V        x1  src       x2  gain       x3  weight
x4..x30 ordinary A64 scratch
```

Each slot has exactly one in-edge. The transition is a direct assignment, not a mode: `V_next[i] = oldV[src[i]] * gain[i]`.

**Wiring conflicts are structurally impossible** (user's point, 2026-11-23): treat it as a 128-state model with one scalar potential per state. Each slot stores exactly one `src`, every coordinate reads the same old-V snapshot and is computed independently, and the commit writes each slot once. Any source value — including garbage written by A64 — is masked to a legal slot 0..127, so no wrong wire is representable.

The user calls "自环/自我打架" the case of two wires landing on one state (fan-in ≥ 2). It cannot happen: an edge is not an entry in an edge list but the owning slot's single `(src, gain)` register pair, so edge i always targets slot i and every destination has in-degree exactly 1; a second `m_graph_set_edge` overwrites rather than appends. Fan-out (many slots reading the same source) is allowed. Trajectories may still merge (F is not injective; gain 0 collapses, the same state can be reached at different times); that is attraction/fixed-point behaviour, a different thing from fan-in wiring. On 2026-11-23 the user removed first the `combine` register and the `SUM/PRODUCT/XOR/MAX` enum, then the extra fan-in edges and the summation as well ("就是V×F直接赋值就可以了，不要相加，也不要什么product，也不要异或…势能乘函数然后再直接赋值给那个出边"). Do not add a combine/sum/product selector or multi-edge summation back.

`include/lit.h` exposes `LIT_GRAPH_*` indices, `m_graph_init`, `m_graph_set_edge(M*, i, src, gain)`, `m_graph_distance`; `M` is 127,800 bytes (the per-lane 128-bit vector register file is 64 KiB of that); `distance` is followed by the memory-bus fields, the fetch window, scalar EL1 state, and the per-M `LitCycle` snapshot. Lane `i` owns slot `i`.

**Cycle (`m_step`):** snapshot old V/x3 into `m->cycle`; compute every `V_next` from the old V and current F registers; issue one shared A64 instruction to all 128 lanes (loads/stores and exceptions included); commit `V_next` into every lane's x0 and accumulate weighted Hamming. A64 writes to x1/x2 reconnect the graph on the next cycle; A64 writes to x0 are visible to the instruction but overwritten by the commit. In Linux mode the graph lives in the `g_v/g_src/g_gain/g_weight` shadow slots instead of x0..x3, so Linux gets the ordinary AArch64 calling convention; the graph still advances every cycle. The mode is selected only by `lit_soc_boot_linux`, never by a guest instruction. A group halted at the boundary opens no cycle; a group that halts during the cycle still commits that cycle once, then `done` rises. The graph commit is global over all 128 slots, so one shared ADD on x1 rewrites every lane's edge at once.

**The reconnection must never become a manual port** (user's hard constraint, 2026-11-23): "这个硬冲突不能手动，重连必须是自动的东西…它不是暴露出来的端口，它是这个CPU的特性." There is no `m_vm_enable`, no graph MMIO page, and no host reconnect call. The SoC boots the identity map with `V[0]=1` and keeps x0..x3 reserved; normal A64 writes to x1/x2 are the whole reconnection mechanism. See [[lit-vm-roadmap]].

**Check:** a 128-slot one-hot ring `V_next[i]=V[(i+1)%128]` moves the single 1 from slot 0 to slot 127, so weighted Hamming is 2. The smoke test prints `V[127]=1 distance=2 done=1 M=127800`.

Do not reintroduce a separate V/F design, second state array, second clock, per-element multiplication as "the graph", or any hardware/RTL layer. Related: [[lit-project-state]], [[lit-style]], [[lit-isa-replacement]].
