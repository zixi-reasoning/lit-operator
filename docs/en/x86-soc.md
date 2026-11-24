# LIT SoC: the x86-64 nested architecture

> One name everywhere: **LIT SoC**. A LIT SoC is made of n **LIT vCPUs
> (LIT cores)**. A LIT vCPU defaults to **32 compute clusters**; a compute
> cluster is a **32-slot 64-bit register file**. Broadcast happens only
> inside a vCPU, across its clusters; vCPUs do not broadcast to each
> other. They cooperate through shared UMA and SoC devices.
> **`cluster_count` and `vcpu_count` are runtime configuration**; 32 and 4
> are only the product defaults.

## 1. Hierarchy

```text
LIT SoC
├─ LIT vCPU 0
│  ├─ cluster 0   32 × 64-bit registers
│  ├─ cluster 1
│  ├─ ...
│  └─ cluster 31
├─ LIT vCPU 1
│  └─ ...
└─ LIT vCPU n-1
```

- Default `vcpu_count = 4`; silicon target 128. The host may change it at
  init time.
- Default `cluster_count = 32`; the host may configure it per vCPU.
- Each vCPU has its own instruction stream, one shared PC, and one group
  halt bit.
- vCPUs have no broadcast, no lockstep, and no shared PC; they are
  independent cores in the SoC.
- All vCPUs share one **8 GiB single-die UMA** and the SoC devices. For
  more memory, stack N 8 GiB die granules (N × 8 GiB); a single die is not
  a variable-size allocation.

## 2. Compute cluster (register cluster)

```c
#define LIT_N 32              /* default cluster_count, not a runtime limit */
#define LIT_CLUSTER_REGS 32

typedef struct {
    uint64_t r[LIT_CLUSTER_REGS];
} LitCluster;
```

A cluster is a register group, not a small core:

- No independent PC, scheduling, or exception context.
- `cluster_count` clusters share the vCPU's PC and instruction stream;
  every cycle they receive the same x86-64 instruction. Default 32,
  configurable.
- Suggested x86-64 mapping:
  - `r[0..15]`: RAX, RBX, RCX, RDX, RSI, RDI, RBP, RSP, R8..R15;
  - `r[16..31]`: SIMD/control/scratch slots (plan for the 32 AVX-512
    vector registers if needed);
  - the graph always uses `r[0..3]`: `V`, `src`, `gain`, `weight`.
- A host may keep registers elsewhere and provide `LitClusterOps` over its
  `CPUX86State` instead of the inline `cluster[]`; the semantics are the
  same.

## 3. The three claims

### 3.1 VF dynamic graph

The graph lives in the cluster registers:

```text
r[0] = V[i]        potential
r[1] = src[i]      source cluster
r[2] = gain[i]     mapping gain
r[3] = weight[i]   Hamming weight
```

Every cycle:

```text
V_next[i] = oldV[src[i]] * gain[i]
```

All reads come from the old `V` snapshot; all `cluster_count` clusters commit
globally; the weighted Hamming distance is:

```text
d = sum_i weight[i] * popcount(oldV[i] xor V_next[i])
```

Writing `r[1]` / `r[2]` reconnects the graph on the next cycle. There is
no mode bit, no graph MMIO page, and no host commit call. Linux mode moves
the graph into the `g_v/g_src/g_gain/g_weight` shadow slots so `r[0..3]`
stay ordinary x86 registers.

### 3.2 Broadcast

- **Broadcast is inside a vCPU, over its `cluster_count` clusters**: one
  shared PC, one x86-64 instruction per cycle to all clusters, each
  executing with its own registers.
- Group halt is atomic: all clusters stop on the final cycle; there is
  no per-cluster PC, early halt, wait, or time lock.
- **vCPUs do not broadcast to each other.** vCPU 0 and vCPU 1 have their
  own PCs; they interact only through memory and devices.
- `lit_original_run()` hard-wires the three phases into one foolproof loop:

```text
broadcast issue(ctx) once (all clusters)
-> VF transition (V_next[i] = oldV[src[i]] * gain[i])
-> commit (write V, accumulate Hamming d)
```

A host calls only `lit_original_run()` or `lit_original_step()`; it never
drives begin/commit by hand. Those are internal phases.

### 3.3 Hamming reduction

`distance_hamming()` is exact integer weighted Hamming, not a heuristic
or a sample:

```c
uint64_t distance_hamming(const uint64_t *a,
                          const uint64_t *b,
                          const uint32_t *w,
                          uint32_t cluster_count);
```

`d = 0` is a fixed point; the convergence certificate stays outside the
machine. The machine only provides finite state, exact distance, and an
ordered cycle.

## 4. Data structures

```c
/* Host-supplied storage; cluster_count is runtime configuration. */
typedef struct {
    uint32_t cluster_count;
    LitCluster *cluster;   /* [cluster_count] */
    uint64_t *g_v, *g_src, *g_gain, *g_weight; /* [cluster_count] */
    uint64_t *old_v, *next_v;                  /* [cluster_count] */
    uint32_t *old_w;                           /* [cluster_count] */
} LitOriginalConfig;

typedef struct {
    LitCluster *cluster;
    uint64_t *g_v, *g_src, *g_gain, *g_weight;
    LitCycle cycle;           /* old V snapshot + next V, host arrays */
    LitClusterOps cluster_ops;
    void *cluster_ctx;
    uint64_t pc;              /* one shared PC */
    uint64_t distance;        /* weighted Hamming of the last commit */
    uint32_t cluster_count;   /* runtime cluster count */
    uint32_t id;
    uint8_t halted, done, linux_mode, graph_identity;
} LitOriginal;                /* sizeof = 128 bytes; storage is host-owned */
```

- `LitOriginal` is the **LIT vCPU / LIT core**; it holds pointers only and
  never allocates storage.
- `LitClusterOps` is the commodity-register seam; when NULL, the
  `cluster[]` array is used.
- At the default 32 clusters, one vCPU needs about
  `32 × (256 + 32 + 16 + 4) + 128 = 9,984` bytes of host storage.
- `LitSoc` is the logical container; the vCPU array is host-supplied:

```c
typedef struct {
    LitOriginal *vcpu;   /* [vcpu_count] */
    uint32_t vcpu_count; /* default 4, silicon 128, configurable */
    uint8_t *ram;        /* 8 GiB single-die UMA, host-provided; stack N */
    uint64_t ram_size;
    uint32_t soc_id;
} LitSoc;                /* sizeof = 40 bytes; vCPU array is host-owned */
```

`lit_soc_init(&soc, vcpu, vcpu_count, ram, ram_size, soc_id)` binds the
vCPU array and UMA; each `LitOriginal` is still initialised separately by
the host. `vcpu_count` is the customization point exposed to the QEMU
machine.

## 5. QEMU x86 registration (observed prototype)

`-cpu lit` is a QOM subtype of QEMU's `max` CPU model:

```c
struct LITX86CPU {
    X86CPU parent_obj;                       /* cluster 0 */
    X86CPU cluster[LIT_X86_MAX_CLUSTERS - 1]; /* hidden clusters, full X86CPU */
    LitOriginal lit;                         /* shared PC, halt, graph, d */
    /* g_* shadow graph, cycle scratch, cluster_count */
};
```

- Each hidden cluster is a full `X86CPU`, so `env_cpu()` / `env_archcpu()`
  and the softmmu helpers see a valid layout; each cluster has its own TLB.
- Registration is a standard QOM `TypeInfo`; `CPUClass::lit_exec_tb` is a
  new generic TB-execution hook installed only by the LIT CPU.
- `LitClusterOps` maps `LIT_GRAPH_*` to `CPUX86State->regs`:

```text
LIT_GRAPH_V      -> regs[R_EAX]
LIT_GRAPH_SRC    -> regs[R_EBX]
LIT_GRAPH_GAIN   -> regs[R_ECX]
LIT_GRAPH_WEIGHT -> regs[R_EDX]
```

- QOM properties `cluster-count` (tested at 8) and `linux-mode` are
  wired. The prototype array cap is still `LIT_X86_MAX_CLUSTERS = 32`;
  the original layer supports runtime `cluster_count`.
- The `lit-soc` machine is implemented: a microvm subtype with default
  CPU type `lit`, default 4 LIT vCPUs, and 8 GiB UMA; `-smp N` changes
  the vCPU count. The machine creates multiple `LITX86CPU` objects and
  does **not** broadcast between vCPUs.
- `lit` is a CPU model, not tied to `lit-soc`: `-M q35 -cpu lit` passes
  the LIT CPU to a stock q35 machine; observed with `model=lit`,
  `cluster-count=8`, and `-smp 2`. `lit-soc` only supplies defaults.

## 6. Execution loop

QEMU's **exact mode** runs with `one-insn-per-tb=on`, so each TB contains
one x86-64 instruction. The Ubuntu VM script disables it for throughput,
so the graph commits once per TB instead. Every TB:

```text
1. lit_x86_cycle_begin: graph snapshot + VF transition
2. execute the same TB once on lane 0 and once on each hidden cluster
3. lit_x86_cycle_commit: write V, accumulate Hamming d
```

- QEMU TCG translates the commodity instruction; LIT never hand-writes
  x86 semantics.
- Firmware windows (`<1 MiB`, OVMF DXE `0x00800000..0x00c00000`, and
  pflash `>=0xFFC00000`) run on cluster 0 only; other guest addresses
  (GRUB/Linux) are broadcast to all clusters.
- Native LIT guests and Linux mode both execute every cluster; the vCPU
  is the supervision granularity.
- `lit_original_run()` / `lit_original_step()` remain the stand-alone
  foolproof loop; the QEMU hook calls begin/commit directly because TB
  execution is the issue phase.
- Group halt: all clusters stop on the final cycle, that cycle still
  commits once, then `done` rises.
- vCPUs do not share the loop; a future n-vCPU machine can advance them
  in parallel.

## 7. Observed vs. not implemented, stated honestly

**Observed (2026-11-24, QEMU x86 prototype):** this output came from
dev-only probes. The probes were removed from the product tree; the
evidence is kept in `memory/status.md` and is not a currently reproducible
test command.

```text
lit: cpu0 200 cycles, clusters=32, d=2, pc=100019, hidden_exc=0
lit: cpu0 cluster  0 rax=1043 rbx=9500
lit: cpu0 cluster  1 rax=1044 rbx=9500
...
lit: cpu0 cluster 31 rax=1062 rbx=9500
```

- A 32-bit multiboot guest ran under `-cpu lit`; each cluster started
  with a different `%eax` and after 200 cycles the values differ by
  exactly the cluster index.
- The guest includes a RAM store (softmmu helper path), proving the
  hidden-cluster `CPUState`/TLB path works.
- `d=2` comes from a one-hot ring in the shadow graph
  (`src=(i+1)%32`, `gain=1`).
- `-cpu lit,cluster-count=8` was observed: only 8 clusters, `%eax` from
  `0x1043` to `0x104a`.
- `-M lit-soc` defaults to 12 `model=lit` vCPUs and 8 GiB UMA;
  `info cpus` with `-smp 2` shows 2 LIT vCPUs.
- `-M q35 -cpu lit` was observed: q35 reports `model=lit`, and both
  `cluster-count=8` and `-smp 2` work.
- Group port I/O was observed: 32 clusters execute the same
  `outb $0xE9`, and debugcon receives one byte per group (67 bytes),
  not 32 per group.
- Group MMIO was observed: one APIC ID read, one guest ICR write (IPI
  request), and one IOAPIC IOREGSEL/IOWIN write each, all on `cpu 0`;
  no hidden cluster (`cpu 1001+`) repeated them. Cluster 0 performs the
  transaction; hidden clusters replay reads and skip writes.
- `linux-mode=on` also executes the whole vCPU; the vCPU is the
  supervision granularity, not cluster 0 alone.
- Hidden interrupts are masked; hidden-cluster exceptions are caught
  with a per-cluster `sigsetjmp` and do not escape the vCPU. A divide-by-
  zero test discarded 1240 hidden `#DE` exceptions while cluster 0
  completed 200 cycles.

**This is not Linux.** Linux is the user's decision; nothing here claims
a Linux, Ubuntu, or desktop boot.

**Still not implemented:**

- Any Linux, Ubuntu, or desktop boot. APIC MMIO/IPI group semantics and
  MMIO device group filtering are implemented; what remains is verifying
  the group semantics inside a real Linux boot.

## 8. Naming

- Machine: **LIT SoC**
- Core: **LIT vCPU / LIT core**
- Unit: **compute cluster / register cluster**
- Commodity layer: **x86-64 QEMU** (external dependency, never vendored)
- Do not use A64, flat table, A64 SoC, or QEMU-A64 names for the product.

## 9. Best configuration for this host (2026-11-24)

Measured host: AMD Ryzen AI 9 HX 370 (Zen 5), 12 cores / 24 threads, max
5.158 GHz, AVX-512 (including VPOPCNTDQ/BF16), 2×16 GB DDR5-5600
(89.6 GB/s theoretical), 1 TB NVMe.

| Item | Best value | Why |
|---|---|---|
| `cluster_count` | **32 / vCPU** | 32 clusters = 4 × 512-bit ZMM per guest register; 8 KiB/vCPU fits in 48 KiB L1d; 32 slots match the graph and Hamming |
| `vcpu_count` | **12** | 12 physical cores, one heavy vCPU per core; the other 12 SMT siblings serve VMM/IO |
| Total clusters | **384** | 12 × 32 |
| UMA | **8 GiB** | 8 GiB die granule; 8 GiB / 12 = 682.67 MiB per vCPU |
| Disk | **256 GB** | carved from the 1 TB NVMe; remainder for images/snapshots |
| LIT virtual clock | **2.4 GHz** | product target; host all-core frequency is separate |

Honest bandwidth:

```text
LIT 2^8 B/cycle × 2.4 GHz   = 614.4 GB/s theoretical
LIT 2^8 B/cycle × 5.158 GHz = 1,320.4 GB/s theoretical
Physical DDR5-5600 dual     = 89.6 GB/s theoretical (~70–80 real)
Ratios                       = 6.86× / 14.74×
At 2.4 GHz physical DRAM     ≈ 37.3 B/cycle
```

The 32/12 choice is the maximum-throughput configuration by **cores, L1 and
AVX-512**. The 2^8 B/cycle width is a silicon/virtual peak this host's DRAM
cannot sustain; memory-heavy guests are bounded by physical bandwidth, and
614.4 GB/s must not be presented as a measured host number.

GRUB direct boot plan: a black-and-white menu showing **LIT**
(`terminal_output console`, `menu_color_normal=white/black`,
`menu_color_highlight=black/white`); GRUB loads `lit.elf` (bare-metal VMM)
with multiboot2; the VMM takes E820/ACPI, sets up 12 vCPUs, 8 GiB UMA, a
256 GB NVMe partition, then boots the guest. Linux is the user's decision;
this is only a plan.
