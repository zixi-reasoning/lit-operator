# LIT

One discrete machine: one vCPU built from 128 AArch64 compute clusters
(lanes), with the LIT dynamic graph in their register files, plus a bare-metal
SoC wrapper. Implemented as a static C11 library.

The state-machine layer stays small:

```text
S = (X, F),   T = (S, d),   A(t+1) = F(A(t))
```

`V[i]` is the 64-bit potential at slot `i`, a natural number. Each slot names
one source `src[i]` and one gain `gain[i]`. One transition multiplies the old
potential by the mapping and assigns the result straight to the out-edge:

```text
V_next[i] = oldV[src[i]] * gain[i]
```

There is no summation, combine rule, XOR, or product mode.

All reads come from the old V snapshot, so cross-slot reads do not depend on
update order. `d` is weighted Hamming distance on the bit patterns.

## Why this shape

An algorithm has three classical elements: finiteness, discreteness, and
sequential execution (sequential iteration). LIT takes them as the machine
contract and names both halves of `S` with a finite symbol description length:

```text
S = (X, F),   X = V_{L=32},   F = f_{L=32},   T = (S, d)
```

`L` is the naming length. 32 is the recommended value, not a fixed constant;
this build realizes it in 32-bit instruction words and 32 registers per lane.
One cycle is one application of `F`, and the parallel lanes are coordinates
inside that one iteration, not separate programs. The convergence guarantee is
external: the machine supplies a finite discrete space and an exact weighted
Hamming measurement, so a certified `F` reaches a fixed point or a cycle after
finitely many cycles. The full rationale is in `docs/en/architecture.md`.

## One machine, not two layers

The graph is not a second design and not a second state array. It is mapped
into the register file of the one-vCPU A64 robot group: 128 compute clusters
(lanes) share one PC and one instruction stream, and lane `i` owns graph
slot `i`:

```text
x0   V[i]                potential
x1   src[i]              source slot
x2   gain[i]             mapping gain F[i]
x3   weight[i]           Hamming weight
```

`x4..x30` are ordinary A64 scratch registers. One `m_step()` is one unified
machine cycle:

1. snapshot the old `x0` and `x3`;
2. compute `V_next` for every slot from the old V and the current
   `x1`/`x2`; the graph assignment is global over all 128 slots;
3. issue the same official A64 instruction on all 128 lanes (one shared
   PC, one fetch, one group issue);
4. install `V_next` into `x0` of every lane and measure `d(old V, new V)`
   over all 128 slots in `m->distance`. The A64 writes of step 3 already
   landed; commit does not replay them.

A64 software writes `x1`/`x2` to reconnect the graph from computed results;
because all lanes execute the shared word, one write moves every lane's
edge it applies to, and the new connection is read by the next cycle. This
is automatic: there is no mode switch, enable bit, or graph device to
program. An A64 write to `x0` is visible to that cycle's instruction but
the graph commit overwrites it. HLT is a group halt: the group is one issue
slot, so a halted group opens no cycle. A group that halts during a cycle
still commits that cycle's transition; `done` rises at that commit. The
graph commit is global: a collapse `F` reaches the collapsed state for all
128 slots in that one step.

### Three claims in the clock loop

The machine's selling point is three steps that happen unconditionally in
every cycle, and that a guest cannot address at all:

1. **Broadcast.** One instruction is issued on all 128 lanes from the
   shared program store. There is no broadcast opcode; the group issue
   port is the broadcast.
2. **Dynamic graph move.** The snapshot computes
   `V_next[i] = oldV[src[i]] * gain[i]`, moving potential along the graph.
   Writing `x1`/`x2` with ordinary A64 code changes the move for the next
   cycle.
3. **Weighted Hamming.** At commit the machine measures
   `d = sum over all 128 slots of weight[i] * popcount(oldV[i] ^ newV[i])`.
   The graph commit is global; every slot contributes. This is the lock on
   the state: `d = 0` is a fixed point.

No guest instruction, MMIO register, or mode bit enables, disables, or
addresses any of the three. They are CPU behavior, like a clock, not an API.

Out-of-order issue is no longer part of the M cycle: the lanes of one vCPU
share a PC, so there is nothing to reorder inside it. `lit_ooo` remains a
standalone, separately checked issue-control module; modern-CPU scheduling
belongs to the SoC's 128-vCPU layer, not to a robot group.

## Von Neumann memory

The machine is not Harvard. With RAM attached (`m_attach_memory`), a PC is a
real address into that RAM and instructions are fetched from it. The shared
`prog[4096]` array is a 16 KiB instruction window: whenever the PC leaves the
current 16 KiB-aligned window, the CPU refills it from RAM. A store into the
window invalidates it, so self-modifying code is coherent.

Data and code share the same address space. Unaligned RAM access is
byte-accurate. Addresses outside RAM go to the MMIO bus; a rejected bus
access becomes an EL1 data abort. Without RAM attached, the CPU keeps the
legacy program-only mode where the PC indexes `prog[]`.

## Bare-metal SoC

`include/lit_soc.h` wraps the CPU as a board:

| Range | Device |
|---|---|
| `0x0000_0000`–`0x1_FFFF_FFFF` | RAM: native 1 MiB fallback, or a host-attached buffer up to 8 GiB |
| `0x2_0000_0000` | UART: RBR/THR, LSR, CR |
| `0x2_0000_1000` | 64-bit cycle timer, HZ, ticks per cycle |
| `0x2_0000_2000` | vCPU start/stop registers; word 0 is live |
| `0x2_0000_3000` | poweroff port; written value is the exit code |
| `0x2_0000_4000` | syscon: magic `LIT1`, vCPU count, RAM, version, limit, HZ |

`lit_soc_boot` cold-boots the vCPU and starts the whole 128-lane robot group
at the one shared entry; lane `l` gets a stack top at `ram_size - l*2048`.
The top 256 KiB of RAM is stack space, so images end at or below
`ram_size - 256 KiB` (`0xC0000` on the fallback). Lanes are not separately
startable: `MPIDR_EL1` is the vCPU id and is the same in every lane. The
vCPU-0 start/stop word is the only live word of the 128-word page.

A host can bind its own wired, 4 KiB-aligned buffer with
`lit_soc_attach_ram(soc, ram, size)`: at least 1 MiB, and at most
`LIT_SOC_RAM_ATTACH_MAX` (`0x2_0000_0000`, 8 GiB). The SoC
stores only the pointer and size and never allocates, clears, or frees it.
`lit_soc_detach_ram` and `lit_soc_init` restore the inline 1 MiB fallback
without touching the host buffer; `lit_soc_boot` keeps a live attachment.
Invalid, undersized, misaligned, oversized, fallback-aliasing, or repeated
attachments return a documented negative code and leave the binding unchanged.
`lit_soc_ram`, `lit_soc_ram_size`, and `lit_soc_image_limit` expose the active
binding, and the syscon RAM/limit fields report it. QEMU still maps the
fallback in this step; QEMU-owned RAM is a later milestone.

The host loads raw words or an ELF64 image (`lit_soc_load_elf`), runs the
machine, and drains the UART transmit ring itself; the library never performs
I/O. In M0b all 128 vCPU start/stop words are live; the vCPU-0 word controls the
whole robot group, words 1..127 read 0 and reject writes, a guest reads the
timer as an ordinary MMIO word, and powers off by writing the exit port.

The ABI reserves `x0..x3` for the graph; `x4..x30`, SP, and the stack are
ordinary. The graph advances on every cycle because it is part of the CPU,
not because software asked it to.

Below the board, the CPU API exposes what a VMM needs: `m_vcpu_reset`,
`m_vcpu_start`, `m_vcpu_stop`, and `m_vcpu_running` for the group's lifecycle;
`m_cycle_begin`, `m_cycle_step`, and `m_cycle_commit` to run the same global
graph transition with an explicit issue/commit split. The cycle snapshot now
lives inside each M, so two M instances may have cycles open at once; the
register file and shared fetch window still require a host to serialize the
calls for one M. Registering this machine in QEMU therefore means adding a
CPU target and machine, not a PCI device. The vendored QEMU 10.0.2 tree under
`qemu/` contains that CPU target and machine. The Q2 record — 128 QEMU vCPUs
and a lockstep barrier, booting `build/guest/hello.elf` and
`build/guest/broadcast.elf`, UART to a chardev, poweroff to a clean
shutdown — is now re-run in this tree against the M0b/M0c guest ABI. M0c/M0.4
are implemented: 128 QEMU vCPUs map one-to-one to 128 M, and QEMU binds a
QEMU-owned 8 GiB fixed-UMA region (`-m` fixed at 8 GiB). `hello.elf`,
`broadcast.elf` (one vCPU / 128 lanes), and `allharts.elf` (128 vCPUs) all
pass with status 13. The C model remains authoritative. The staged plan and the integration file list
are in `docs/en/qemu.md`.

## Layout

```text
include/lit.h        the CPU type, encoders, graph register map, bus
include/lit_ooo.h    the four-state out-of-order issue controller
include/lit_mmio.h   the board contract shared by host and guest
include/lit_soc.h    the SoC memory map, devices, and host API
src/lit.c            the one-vCPU robot group (128 lanes) in C
src/lit_soc.c        the SoC wrapper and ELF64 image loader in C
src/lit_ooo.c        standalone predecessor-count execution control in C
guest/                    freestanding C guest SDK, crt0, linker script
sw/                       no-make C build scripts
tools/                    bench.sh, group_check.c, vm_check.c, boot_demo.c,
                          elf_demo.c, broadcast_demo.c, ooo_check.c,
                          pillars_check.c, addr_probe.c, soc_ram_probe.c
docs/cn|en/               machine notes, ISA, VM/SoC, and QEMU CPU port
qemu/                     vendored QEMU 10.0.2 plus the LIT CPU target
memory/                   exported development notes (documentation only)
```

## Build

```sh
./sw/build.sh
```

Outputs:

```text
lib/liblit.a
lib/liblit.dylib        # Linux: liblit.so
```

All three translation units (`lit.c`, `lit_soc.c`, `lit_ooo.c`) are included. Link it; no math library is needed:

```sh
cc -std=c11 -Iinclude my.c lib/liblit.a
```

Remove generated binaries, objects, and libraries while keeping the build
scripts:

```sh
./sw/clean.sh
```

## Graph in the register file

```c
#include "lit.h"

/* x0..x3 are the graph map; x4..x30 stay ordinary A64 scratch. */

void m_graph_init(M *m);                       /* identity src, gain 0,
                                                  weight 1 */
int  m_graph_set_edge(M *m, int i,             /* one in-edge per slot */
                          uint32_t src, uint64_t gain);

uint64_t m_graph_distance(const M *m);         /* last m_step() result */
```

`m_graph_set_edge()` writes the same words the A64 program sees: `x1` is the
source and `x2` is the gain. There is exactly one in-edge per slot.

A ring of slots uses cross-slot reads directly:

```c
static M m;

m_clear(&m);
m_graph_init(&m);
for (int i = 0; i < LIT_N; ++i)
    m_graph_set_edge(&m, i, (i + 1) % LIT_N, 1);
m.x[0][LIT_GRAPH_V] = 1;                 /* one-hot V at slot 0 */

m_load_program(&m, (const uint32_t[]){ lit_a64_hlt(0) }, 1);
m_step(&m);

/* V moved from slot 0 to slot 127; the weighted Hamming distance is 2. */
```

## Machine state

```c
#include "lit.h"

typedef struct {
    uint64_t x[LIT_N][LIT_REGS];  /* 128 lanes x 32 registers */
    uint64_t sp[LIT_N];
    uint8_t  nzcv[LIT_N];
    uint8_t  daif[LIT_N];
    uint32_t spsr[LIT_N];

    uint64_t pc;                 /* one PC shared by all 128 lanes */
    uint8_t  halted;             /* one group halt flag */
    uint8_t  done;
    uint8_t  icache_valid;
    uint32_t id;                 /* MPIDR_EL1 vCPU id */

    uint32_t prog[LIT_PROG_MAX]; /* 16 KiB instruction window */
    int      prog_len;
    uint64_t distance;           /* last graph transition */

    /* attached memory and bus */
    uint8_t *mem;  uint64_t mem_size;
    lit_bus_read_fn bus_read;  lit_bus_write_fn bus_write;  void *bus_ctx;
    uint64_t icache_base;

    /* scalar EL1 exception state; SPSR_EL1/DAIF are per lane */
    uint64_t vbar, elr, esr, far;

    LitCycle cycle;              /* per-M split-cycle snapshot */
} M;
```

`LIT_N` is 128, `LIT_REGS` is 32, and `LIT_PROG_MAX` is 4096 words. `M` is
127,800 bytes and lives in static storage; the per-lane 128-bit vector
register file is most of that size. PC and `mem_size` are 64-bit,
so the CPU can address an attached RAM larger than 4 GiB; the SoC seam
caps host-attached board RAM at `0x2_0000_0000` (8 GiB), because the flat
RAM must not shadow the MMIO window. Register 31 reads as XZR;
the add/subtract-immediate forms use it as SP, which lives in `sp[lane]`.

```c
static M m;

uint32_t program[] = {
    lit_a64_mrs_coreid(4),           /* x4 = 0x40000000 | vcpu id */
    lit_a64_add_imm(1, 5, 4, 3, 0),  /* x5 = x4 + 3, in every lane */
    lit_a64_hlt(0)                   /* group halt */
};

m_clear(&m);
m_load_program(&m, program, 3);
m_run(&m, 16);

printf("lane 0 x5 = %llu\n",
       (unsigned long long)m_get_reg(&m, 0, 5));
```

`m_load_program` writes attached RAM too, resets the shared PC and group halt
state, and keeps lane registers, so use `m_clear` first for a cold start.
`m_run` stops when the group halts or when its step limit is reached.

## Bare-metal example

```c
#include "lit_soc.h"

static LitSoc soc;                       /* about 16.7 MiB: static storage */

uint32_t image[] = {
    lit_a64_movz(1, 4, 2, 2),            /* x4 = 0x200000000 (UART) */
    lit_a64_movz(0, 5, 'A', 0),
    lit_a64_str_imm(0, 5, 4, 0),         /* STRB w5, [x4] */
    lit_a64_add_imm(1, 4, 4, 3, 1),      /* x4 += 0x3000 -> poweroff */
    lit_a64_movz(0, 5, 0, 0),
    lit_a64_str_imm(2, 5, 4, 0),         /* exit code 0 */
    lit_a64_hlt(0)
};

lit_soc_init(&soc);
lit_soc_load_words(&soc, 0, image, 7);
lit_soc_boot(&soc, 0);

lit_soc_run(&soc, 1000);                 /* LIT_SOC_RUN_EXITED */
char c = 0;
lit_soc_console_read(&soc, &c, 1);       /* c == 'A' */
```

`tools/boot_demo.c` is the full one-vCPU version: the shared program makes
all 128 lanes write one UART byte each (128 identical bytes, because the
group issue is the broadcast), then every lane writes the poweroff port with
exit code `0x600D` on cycle 7.

## Compiled guest images

`lit_soc_load_elf` loads an ELF64 little-endian AArch64 `ET_EXEC` image. Every
`PT_LOAD` segment must fit below `lit_soc_image_limit(soc)`; `p_memsz` bytes are
zeroed and `p_filesz` bytes copied, so `.bss` is cleared. All segments are
validated before RAM is touched, and the loader returns the entry address
without booting the machine.

`guest/` is a small freestanding C SDK for that format:

```text
guest/include/lit_guest.h   UART, timer, harts, poweroff, graph helpers
guest/crt0.S               _start: fallback stack check, call main
guest/graph.S              the only code that names x0..x3
guest/linker.ld            flat image at 0x10000, below 0xC0000
guest/hello.c              demo guest
guest/build.sh             cross-compile, register gate, link
```

The build needs an `aarch64-elf` GCC toolchain:

```sh
./guest/build.sh             # hello.elf/.bin and broadcast.elf/.bin
```

In this tree `aarch64-elf-gcc` and `build/guest/` are absent, so that command
and the guest transcripts below are historical records, not current
acceptance. The native library gates in the previous section are the checks
that run here.

The guest C ABI is **not** AAPCS. Because `x0..x3` are the graph, out-of-line
functions are `void f(void)` and exchange data through globals; argument-taking
helpers are `static inline`. The build passes `-ffixed-x0..x3` and then
disassembles every compiled guest object except `graph.S` to prove those
registers are never used. `tools/elf_demo.c` loads the result and checks it:

```text
elf guest: boot
hart 1: online
graph: v 1 -> 0
elf: ok
elf_demo: entry=0x10000 exit=24589 ticks=297 ok
```

That transcript is the pre-M0a shape. Under M0a one M is one vCPU: all 128
lanes see the same MPIDR value, and per-lane identity comes from `TPIDRRO_EL0`
and the per-lane graph array. The current `broadcast.elf` and
`allharts.elf` are rebased and pass natively and in QEMU.

`build/guest/broadcast.elf` takes the other direction (transcript is a
pre-M0a record; the image is not present in this tree): the old guest starts
127 secondaries at one shared entry and derives a slot from `MPIDR_EL1`. In
the M0a model the kernel of the idea survives without any start call: one
shared program issuing to all 128 lanes per cycle *is* the broadcast.
`tools/broadcast_demo.c` remains a non-gate until M0b rebases the guest:

```text
broadcast: hart 0
broadcast: 128 harts online
broadcast: ring live
broadcast: ok
broadcast_demo: entry=0x10000 exit=24589 ticks=1642 ok
```

## Official A64 subset

Every executed word is an official ARMv8-A A64 encoding. There is no private
instruction format and no private meaning for an unsupported word: such a
word halts the core.

Implemented:

- `NOP`, `HLT #imm16`, hints and barriers as no-ops
- `MRS`/`MSR` for `MPIDR_EL1`, `CurrentEL`, `DAIF`, `VBAR_EL1`, `ESR_EL1`,
  `ELR_EL1`, `SPSR_EL1`, `FAR_EL1`
- `MOVN` / `MOVZ` / `MOVK`, `MOV`/`MVN`
- `ADD`/`SUB` immediate and shifted register, with and without flags,
  including SP
- `AND`/`ORR`/`EOR`/`ANDS`, `BIC`/`ORN`/`EON`/`BICS`, logical immediates
- `LSL`/`LSR`/`ASR` immediate and register forms, raw `UBFM`/`SBFM`
- `MADD`/`MSUB`/`MUL`, `UDIV`/`SDIV`, `CMP`/`CMN`
- `CSEL`/`CSINC`/`CSINV`/`CSNEG`
- `ADR`/`ADRP`
- `LDR`/`STR` (unsigned offset, unscaled, pre/post, register offset with
  LSL/UXTW/SXTW/SXTX index options), `LDP`/`STP`, `LDPSW`, `LDR` literal,
  signed byte/half/word loads, 8/16/32/64-bit widths
- `B`/`BL`, `B.cond` (all 16 encodings; NV is never taken), `CBZ`/`CBNZ`,
  `BR`/`BLR`/`RET`
- `SVC #imm16`, `BRK #imm16`, `ERET`, `WFI`/`WFE`/`SEV`
- LSE `LDADD`/`LDCLR`/`LDEOR`/`LDSET`/`LDSMAX`/`LDSMIN`/`LDUMAX`/`LDUMIN`/`SWP`,
  `CAS`, and `LDXR`/`STXR` (`LDAXR`/`STLXR`) (8/16/32/64-bit)

Implemented beyond the integer subset: EL0/EL1, a 4 KiB stage-1 MMU,
GICv2 (banked per vCPU), GICv3 (distributor, per-vCPU redistributor, ICC
system registers), the architected generic timer, WFI/WFE/SEV, PSCI over
SMC/HVC, a 16550 console, a generated device tree, QEMU VirtIO-mmio
forwarding, LSE/CAS/LL-SC atomics, and a FP/SIMD compatibility subset
(scalar S/D arithmetic, FMOV, Q/D/S access, vector integer ADD/SUB and
AND/ORR/EOR, and BF16 `BFCVT`/`BFCVTN`/`BFDOT`/`BFMLALB`/`BFMLALT`/
`BFMMLA`). `ID_AA64PFR0_EL1` advertises FP/AdvSIMD and
`ID_AA64ISAR1_EL1` advertises FEAT_BF16. Full AdvSIMD is not claimed, and a
stock Linux boot is not verified. M1 adds IRQ/FIQ, WFI/WFE, the architected
generic timer, per-vCPU banked GICv2, and SEV; M2 adds virtio-mmio with
virtio-blk, four split queues, indirect descriptors, feature negotiation,
and a host-owned image; M3 adds the LSE arithmetic family plus `CAS`/LL-SC.
`PRFM` is accepted as a no-op because there are no data caches. There is one
address space shared by fetch and data.

The encoders build official A64 words. For example:

```text
mrs x3, mpidr_el1   = 0xD53800A3
hlt #1              = 0xD4400020
ret                 = 0xD65F03C0
```

## Checks and benchmarks

`tools/group_check.c` is the M0a acceptance gate: shared PC and group halt,
all-lane issue, per-lane registers/flags/CSEL, uniform and mixed branch
predicates, indirect-target agreement, divergence EC `0x00` with
ELR = branch word, per-lane memory scatter, last-lane-wins, first-lane data
abort, per-lane SPSR/ERET, one-step collapse, two M instances with cycles
open simultaneously, MPIDR as the vCPU id, and `sizeof(M) = 127,800`:
`3530 checks, 0 failures`, `M0a status: MET`.

`tools/vm_check.c` runs 2437 architectural checks over the vCPU and SoC: the
legacy ring, the 16 KiB fetch window, self-modifying code, the load/store
matrix, SP writeback, all-lane MMIO, shared-PC group execution, per-lane
CSEL, vCPU reset/start/stop, split cycles with per-M snapshots, the SoC
split-cycle tick rule, SVC/ERET with scalar ELR/ESR/FAR and per-lane SPSR,
data and instruction aborts, the UART/timer/vCPU/poweroff devices, boot
policy, the graph seed, and the ELF64 loader. `tools/ooo_check.c` checks the
standalone four-state issue controller; it is no longer part of the M cycle.

`tools/soc_ram_probe.c` is the M0.2/M0.3 external-RAM acceptance gate
updated for the 128-M M0b template. It runs 198 checks over the native
fallback, the full attach rejection matrix, a real 2 MiB host buffer (fetch,
data, UART, poweroff, boot stacks, syscon, both syscon access widths),
runtime ELF limits with validate-before-write, detach/init semantics, two
independent machines, the device bases at the 8 GiB boundary, syscon
`HARTS = LIT_SOC_VCPUS = 128`, the live vCPU-1 start/stop word, and the exact
8 GiB attach cap when the host can reserve it. It prints `198 checks, 0 failures`,
`M0.3 status: MET`, and `M0.2 status: MET`, and exits 0. On a host that
cannot reserve 8 GiB it skips the exact-cap branch, prints both status lines
with the SKIPPED qualifier, and exits 77. On any host a failed check prints
`M0.3 status: NOT MET` and `M0.2 status: NOT MET` and exits 1; the skip can
never mask a failure.

`tools/addr_probe.c` is the 64-bit address-space acceptance gate. It maps
an 8 GiB `MAP_NORESERVE` buffer, attaches it with `m_attach_memory`, and
executes official A64 words above 4 GiB: high data stores, a high-PC
MOVZ/HLT, a high branch, high `ADRP` plus store/load, and an `SVC`/`ERET`
round trip through a high `VBAR_EL1` and `ELR_EL1`. It prints
`M0.1 status: MET` and exits 0; 77 means the host could not reserve
8 GiB, and 1 is a real failure. The `M0.3 MMIO relocation` line reports
`MET` with UART base `0x200000000`; it is informational and does not
change the M0.1 exit status.

The Linux/SoC layer has separate gates: `irq_check` (82), `timer_check` (29),
`gic_check` (43), `timer_gic_check` (12), `virtio_check` (194),
`virtio_mq_check` (88), `atomic_check` (72), `excl_check` (17),
`el0_check` (11), `mmu_check` (26), `linux_mode_check` (15),
`linux_compat_check` (8), `psci_check` (6), `uart16550_check` (32),
`gic_linux_check` (24), `gicv3_check` (45), and `fpsimd_check` (80), all
0 failures. QEMU acceptance adds `virtio_probe.elf` (`V`, status 13) and a
raw Image/DTB path (`D`×128, status 13). A stock Linux boot remains
unverified; the native gate suite is not a booted-Linux claim.

`tools/pillars_check.c` is the single acceptance gate for the clock loop. It
runs one machine sequence that exercises broadcast (all 128 lanes execute the
shared instruction), the dynamic graph move (an `x1` write reconnects the
next cycle), weighted Hamming (the `x3` weights produce distance 6), a
per-lane src increment that rewrites all 128 edges at once, and one-step
collapse: `1043 checks, 0 failures`.

```sh
cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude \
   tools/pillars_check.c lib/liblit.a -o /tmp/pillars_check
/tmp/pillars_check
cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude \
   tools/addr_probe.c lib/liblit.a -o /tmp/addr_probe
/tmp/addr_probe
```

`tools/bench.sh` uses hyperfine (`dnf install hyperfine` or `brew install hyperfine`) and measures one
shared A64 program advancing all 128 lanes, weighted Hamming over all 128 slots,
and both together:

```sh
./tools/bench.sh
```

These are C-model numbers on one host core.

## Docs

- `docs/en/architecture.md` — the algorithmic-convergence rationale
- `docs/en/lit.md` — the state machine and its mathematical picture
- `docs/en/isa.md` — the A64 subset, memory, load/store, and exceptions
- `docs/en/vm.md` — the bare-metal VM and SoC, plus the QEMU/Linux roadmap
- `docs/en/qemu.md` — registering LIT as a QEMU CPU target and machine
