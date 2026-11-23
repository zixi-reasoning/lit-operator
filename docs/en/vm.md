# LIT VM and SoC

[中文说明](../cn/vm.md)

**Status (2026-11-23): M0 is complete.** `LitSoc` composes 128 M/vCPUs
(16,384 lanes); each `M` is one vCPU whose 128 lanes share one PC and one
instruction stream and halt as a group. M0b/M0c/M0.4 are implemented: the
SoC has 128 M instances and the full 128-word start/stop page, QEMU creates
128 QEMU vCPUs mapped one-to-one to 128 M, and the QEMU board binds a
QEMU-owned 8 GiB fixed-UMA region (`-m` is fixed at 8 GiB). Guest
`hello.elf`, the one-vCPU/128-lane `broadcast.elf`, and the 128-vCPU
`allharts.elf` pass both natively and in QEMU. M1 now has IRQ/FIQ, WFI/WFE,
the architected generic timer, per-vCPU banked GICv2 CPU interfaces, and
SEV; M2 has virtio-mmio version 2 with virtio-blk (four split queues,
indirect descriptors, feature negotiation, polling, and a host-owned image);
M3 has LSE atomics, CAS, and LDXR/STXR. The CPU also has EL0/EL1, a 4 KiB
stage-1 MMU, PSCI over SMC/HVC, a Linux register mode with a shadow graph, a
16550 console page, a GICv3 distributor/redistributor/ICC model, an
FP/SIMD/BF16 compatibility subset, a generated device tree, and QEMU VirtIO
transport forwarding. The wider virtio device family and full AdvSIMD are
not implemented; a stock Linux boot is not verified in this tree. The LIT library remains pure C; no Linux
code is present. The port registers this machine as a CPU target, not as a
device: see `qemu.md`.

The port registers this machine as a CPU target, not as a device:
see `qemu.md`.

## 1. Goal and order

The long-term order is fixed:

1. **bare metal first** — memory, exceptions, boot, console (done);
2. **then integration** — QEMU or another VM stack;
3. **Linux last**, and optional.

A machine that cannot boot anything is not worth wiring into QEMU. The
bare-metal machine is the CPU; QEMU integration is a second host for it.

## 2. Inventory

| Part | Status |
|---|---|
| 128 lanes with `x0..x30`, SP, NZCV, DAIF, SPSR; one shared PC/group halt | yes |
| official A64 integer subset (see `isa.md`) | yes |
| flat attached RAM, little-endian, byte-accurate unaligned | yes |
| load/store: offset, unscaled, pre/post, pair, literal, signed | yes |
| EL1 synchronous exceptions and `ERET` | yes |
| von Neumann fetch from RAM through a 16 KiB window | yes |
| graph in `x0..x3`, one transition per `m_step` | yes |
| weighted Hamming per step | yes |
| UART, cycle timer, vCPU start/stop, poweroff, syscon | yes |
| ELF64 `PT_LOAD` image loader with `.bss` clearing | yes |
| freestanding C guest SDK, crt0, linker script, build gate | yes |
| static `M`/`LitSoc`, no allocator, no host I/O | yes |
| vCPU reset/start/stop and per-M split cycle API | yes |
| IRQ/FIQ, WFI/WFE, architected timer, banked GICv2, LSE/CAS/LL-SC | yes (M1/M3) |
| EL0/EL1, 4 KiB MMU, PSCI, DTB builder, Linux register mode | yes |
| GICv3 distributor/redistributor/ICC | yes |
| FP/SIMD compatibility subset (scalar S/D, vector integer, BF16) | yes; full AdvSIMD no |
| virtio-mmio + virtio-blk, four split queues, indirect descriptors, feature negotiation, polling, host image | yes (M2) |
| QEMU CPU target and machine | yes; 128 vCPUs, 8 GiB, VirtIO transports, raw Image/DTB path |

## 3. Architecture decisions

### 3.1 Von Neumann, not Harvard

Data and instructions share one address space. With RAM attached, PC is a
real address and fetch reads RAM. `prog[4096]` is a 16 KiB instruction
window, refilled whenever the PC leaves the current 16 KiB-aligned block:

```text
run:  PC = 0x0003_4F0C
      window base = PC & ~0x3FFF = 0x0003_4000
      fetch [0x0003_4000, 0x0003_8000) from RAM
```

A store into the window clears its valid bit, so self-modifying code and
loader patching work with the normal one-cycle visibility. There is no
read-only code segment at the machine level: if software stores into the
window, the store succeeds and fetch sees it.

Without RAM, the legacy behavior remains: PC indexes `prog[]` directly and
there is no data memory. This keeps the old graph experiments reproducible.

### 3.2 The graph is a CPU feature, not a device

There is no `m_vm_enable`, no mode switch, no graph MMIO page, and no runtime
host "reconnect" call. (`m_graph_set_edge` and `m_graph_init` exist only as
host-side setup aids for loading a starting topology, such as inside
`lit_soc_boot`; the running guest never needs them.) `x0..x3` are reserved for
the graph in every mode:

```text
x0 V    x1 src    x2 gain    x3 weight
```

The graph transition runs on every machine cycle. Software reconnects it by
writing `x1`/`x2` with ordinary A64 instructions; the new rule is read on
the next cycle. The graph commit owns `x0`.

This is deliberate. A manual MMIO page would turn the defining feature of
the machine into an optional peripheral and would remove the automatic
per-cycle transition that makes it an LIT CPU. The cost is that `x0..x3`
cannot be compiler scratch registers. Freestanding A64 compilers can be told
that explicitly, for example:

```sh
aarch64-elf-gcc -ffreestanding \
      -ffixed-x0 -ffixed-x1 -ffixed-x2 -ffixed-x3 ...
```

Fixing the registers is necessary but not sufficient: AAPCS still assigns
arguments to `x0..x3` and returns values in `x0`. The guest ABI therefore
uses only `void f(void)` out-of-line functions, exchanges data through
globals, and makes argument-taking helpers `static inline`. `guest/graph.S`
is the only compiled guest code allowed to name `x0..x3`, and
`guest/build.sh` disassembles every other object to enforce that rule.

Hand-written A64 can still use `x1`/`x2` to program F, and can read them to
inspect the graph. Register 0 is read-only in practice: the commit replaces
it at the end of each cycle.

The SoC seeds the identity map (`src=i`, `gain=1`, `weight=1`) and
`V[0] = 1`, so the canonical one-hot state survives while software is
booting. Nothing forces software to touch the graph; it advances by itself.

### 3.3 Exceptions: EL0/EL1, synchronous plus IRQ/FIQ

EL0 and EL1 are implemented; there is no EL2/EL3. `SVC`/`BRK` from EL0 use
`VBAR_EL1 + 0x400`, while EL1 synchronous exceptions use `+0x200`. Data and
instruction aborts carry the MMU fault status when `SCTLR_EL1.M` is set. The M1 layer adds async IRQ (`VBAR_EL1 + 0x280`) and FIQ (`+0x300`),
level-sensitive `m_set_irq`/`m_set_fiq` inputs, `WFI`/`WFE`, a banked
GICv2 CPU interface per vCPU, the architected generic timer, and an MMIO
timer compare interrupt. The timer is a GIC PPI; its level enters the
vCPU through the GIC rather than bypassing it. The group takes an async interrupt only when every lane has the
matching DAIF bit clear. `ERET` returns. `VBAR_EL1 == 0` means no handler;
the core halts (the legacy contract).

The full syndrome layout is in `isa.md`. The important status codes are
translation fault `0x05` for an unmapped or rejected address, alignment
`0x21`, and ISS bit `0x40` for a write.

### 3.4 Static state and no I/O

`M` is 127,800 bytes and `LitSoc` is 17,486,000 bytes (about 16.7 MiB). Both must be static or
global. The vCPU PC and `mem_size` are 64-bit, so a host that can back it may
attach more than 4 GiB at the CPU layer; the SoC seam caps host-attached
board RAM at `0x2_0000_0000` (8 GiB), and keeps a native 1 MiB fallback
inline. The QEMU machine still maps that fallback.
The library never calls `malloc`, never prints, and never reads the
host stdin. The host owns the console transport as two byte rings inside the
SoC.

## 4. SoC memory map and ABI

| Range | Use |
|---|---|
| `0x0000_0000`–`0x1_FFFF_FFFF` | flat RAM: native 1 MiB fallback, or a host-attached buffer up to 8 GiB |
| `0x2_0000_0000`–`0x2_0000_0FFF` | UART |
| `0x2_0000_1000`–`0x2_0000_1FFF` | cycle timer |
| `0x2_0000_2000`–`0x2_0000_2FFF` | vCPU start/stop registers |
| `0x2_0000_3000`–`0x2_0000_3FFF` | poweroff |
| `0x2_0000_4000`–`0x2_0000_4FFF` | syscon (read-only) |

Each device occupies exactly one `LIT_SOC_DEVICE_WINDOW` (4 KiB) page, so a
host board model can map one region per row.

Boot policy (`lit_soc_boot`):

- the vCPU is cold-reset; RAM survives and a live external attachment is kept;
- the whole 128-lane robot group starts at the one shared `entry`;
- `sp[lane] = ram_size - lane * 2048`, so each lane has its own 2 KiB stack;
- the board reserves `LIT_SOC_NATIVE_STACK_VCPUS` (3) per-vCPU stack
  regions, 256 KiB each, below the top of RAM; images must end at or below
  `lit_soc_image_limit(soc)` (`0x40000` on the 1 MiB fallback);
- the identity one-hot graph, device state, exit code, and timer are reset.

Identity is `MPIDR_EL1 = 0x40000000 | vcpu_id`, the same value in all 128
lanes. Each of the 128 start/stop words controls its own vCPU: a nonzero
entry starts that vCPU, and zero stops it. Lanes are not separately
startable; a vCPU is one 128-lane robot group.

`lit_soc_load_elf` accepts ELF64 little-endian AArch64 `ET_EXEC` files. It
validates the header, the program-header table, and every `PT_LOAD` segment
before writing RAM; each segment must fit below `lit_soc_image_limit(soc)`.
It
zeroes `p_memsz` bytes and copies `p_filesz` bytes, so `.bss` needs no file
space, and returns `e_entry` without booting. Non-`PT_LOAD` headers such as
`PT_GNU_STACK` are ignored. A rejected image leaves RAM untouched.

The tree ships no C library. `guest/` supplies what a compiled guest needs:
`lit_guest.h` (MMIO, timer, harts, poweroff, graph access), `crt0.S`,
`graph.S`, `linker.ld`, `hello.c`, and `build.sh`. There is no heap; use
static storage. The guest C ABI is the restricted one described in 3.2, not
AAPCS.

There is no protected kernel boundary: the guest has the whole machine.

## 5. Devices

### 5.1 UART at `0x2_0000_0000`

| Offset | Name | Meaning |
|---|---|---|
| `+0x00` | RBR / THR | read: receive byte; write: transmit byte (byte access) |
| `+0x04` | LSR | bit 0 TX ready, bit 1 RX ready, bit 2 TX overrun, bit 3 TX empty |
| `+0x08` | CR | write bit 0 clears RX, bit 1 clears overrun |

Transmit never blocks. When the 64 KiB transmit ring is full the byte is
dropped and the overrun bit is set, which is how a real UART behaves when
software ignores status. The receive ring holds 256 bytes. The host drains
and fills these rings; the UART itself only moves bytes in and out of them.

### 5.2 Cycle timer at `0x2_0000_1000`

| Offset | Name | Meaning |
|---|---|---|
| `+0x00` | TIME | 64-bit tick count; also readable as two 32-bit halves |
| `+0x08` | HZ | nominal ticks per second (`1_000_000`) |
| `+0x0C` | STEP | ticks added per machine cycle, writable |

`lit_soc_run` adds `STEP` ticks after every executed cycle. Setting `STEP`
to zero freezes time while the CPU keeps running. The timer is not wired to
an interrupt controller yet; polling is the only use today.

### 5.3 vCPU start/stop at `0x2_0000_2000`

The page is a 128-word, one-word-per-vCPU register file, `+4*v` for vCPU `v`.
In M0b all 128 words are live: a nonzero write sets the low 32
bits of the vCPU's shared PC and wakes the whole robot group; zero stops it.
Reading returns the low 32 bits of the entry word. All 128 words are live in
M0b; the host-side
`lit_soc_start_hart`/`lit_soc_stop_hart` and the PC getters use the full
64-bit entry and accept all 128 vCPUs. A vCPU cannot usefully start itself: its
PC write would be overwritten by the same cycle's commit. M0b restores the
full 128-vCPU page.

### 5.4 Poweroff at `0x2_0000_3000`

A 32-bit write stops every hart and ends `lit_soc_run` with
`LIT_SOC_RUN_EXITED`. The written value becomes the exit code. After
poweroff, waking a hart is ignored until the host cold-boots again.

### 5.5 Syscon at `0x2_0000_4000`

| Offset | Value |
|---|---|
| `+0x00` | magic `0x4C495431` (`LIT1`) |
| `+0x04` | vCPU count, 1 (`LIT_SOC_VCPUS`) |
| `+0x08` | active RAM size: 4-byte read is the low 32 bits; 8-byte read is the full 64-bit value (`1 MiB` fallback, or the attached size) |
| `+0x0C` | version, 4 |
| `+0x10` | active image limit: 4-byte read is the low 32 bits; 8-byte read is the full 64-bit value (active RAM size minus the native stack pool) |
| `+0x14` | timer HZ |

Read-only; unknown offsets are rejected by the bus.

## 6. Host API

```c
#include "lit_soc.h"

static LitSoc soc;

lit_soc_init(&soc);                       /* zero devices, boot at 0 */
lit_soc_load_words(&soc, addr, words, n); /* write image bytes into RAM */
lit_soc_boot(&soc, entry);                /* cold CPU boot, RAM survives */

int why = lit_soc_run(&soc, max_steps);   /* EXITED, HALTED, or LIMIT */
```

For a compiled image, replace the raw load with the ELF loader; it does not
boot, so the explicit `lit_soc_boot` is still required:

```c
uint64_t entry;
if (!lit_soc_load_elf(&soc, image, size, &entry))
    /* malformed or out of range */;
lit_soc_boot(&soc, entry);
```

For more RAM, bind a host-owned buffer before booting:

```c
static uint8_t ram[64u << 20] __attribute__((aligned(4096)));

if (lit_soc_attach_ram(&soc, ram, sizeof ram) != LIT_SOC_RAM_OK)
    /* reject: bad arg/alignment/size, oversized, or already attached */;
lit_soc_boot(&soc, entry);                /* recompute stacks and PCs */
```

The buffer must be writable, 4 KiB aligned in pointer and size, at least
1 MiB, and at most `LIT_SOC_RAM_ATTACH_MAX` (`0x2_0000_0000`, the first MMIO
page at 8 GiB). The SoC stores the pointer and size only and never allocates, clears,
or frees the buffer. `lit_soc_detach_ram` restores the inline fallback;
`lit_soc_init` drops the attachment and clears only the fallback;
`lit_soc_boot` preserves a live attachment. A second attach returns
`LIT_SOC_RAM_BUSY`; every rejection leaves the previous binding unchanged.
Attach/detach are stop-the-machine operations and must not overlap an open
split cycle. `lit_soc_ram`, `lit_soc_ram_size`, and `lit_soc_image_limit`
expose the active binding, and the syscon RAM/limit words follow it.

Other host calls: `lit_soc_load` for byte images, `lit_soc_load_elf`,
`lit_soc_console_available`,
`lit_soc_console_read`, `lit_soc_console_inject`, `lit_soc_uart_tx_overflow`,
`lit_soc_ticks`, `lit_soc_powered_off`, `lit_soc_exit_code`,
`lit_soc_start_hart`, `lit_soc_stop_hart`, `lit_soc_hart_entry`,
`lit_soc_hart_pc`, and `lit_soc_hart_running`. A host that schedules harts
itself uses `lit_soc_cycle_begin`, `lit_soc_cycle_step`, and
`lit_soc_cycle_commit`; the timer advances once per commit, exactly as in
`lit_soc_run`.

Below the SoC, `lit.h` exposes the vCPU-facing API a VMM uses:
`m_vcpu_reset`, `m_vcpu_start`, `m_vcpu_stop`, `m_vcpu_running`,
`m_set_vcpu_id`/`m_get_vcpu_id`, and the split cycle `m_cycle_begin`,
`m_cycle_step`, `m_cycle_commit`. The SoC's vCPU-0 start/stop word is
built on those calls; there is no `m_running_count`.

`tools/boot_demo.c` uses the whole path. The M0a image is one shared
program:

1. every lane writes one `L` byte to the UART (128 bytes);
2. every lane writes `0x600D` to the poweroff port on cycle 7;
3. the group is halted by the poweroff write, so the trailing HLT never
   issues.

The host output is:

```text
boot_demo: 128 lanes, exit=24589 ticks=7 ok
```

`tools/elf_demo.c` is the compiled-guest path. It loads `build/guest/hello.elf`
with `lit_soc_load_elf`, boots the vCPU group at `e_entry`, runs the machine,
and checks the console, exit code, and final graph. The current tree builds
`build/guest/hello.elf` and the demo passes.

```text
elf guest: boot
hart 1: online
graph: v 1 -> 0
elf: ok
elf_demo: entry=0x10000 exit=24589 ticks=436 ok
```

The guest is `guest/hello.c` plus `crt0.S` and `graph.S`, built by
`guest/build.sh`. Its C code reconnects slot 0 to read slot 1 (zero), so
`V[0]` goes from 1 to 0. That edit is ordinary compiled A64 writing `x1`;
there is no graph device involved.

`tools/group_check.c` is the M0a gate: 3530 checks cover shared PC/group
halt, all-lane issue, per-lane registers/flags/CSEL, uniform and mixed
branches, indirect-target agreement and divergence EC `0x00`, per-lane
memory scatter, last-lane-wins, first-lane data abort, per-lane SPSR/ERET,
one-step collapse, two simultaneously open M cycles, MPIDR, and
`sizeof(M)`. `tools/vm_check.c` adds 2437 checks over the legacy program
mode and the SoC: the fetch window at 16 KiB boundaries, self-modifying
code, unaligned accesses, SP writeback, all-lane MMIO, group execution,
vCPU reset/start/stop, split cycles, SVC/ERET with scalar ELR/ESR/FAR,
aborts, device registers, boot policy, the graph seed, and the ELF loader.

`tools/addr_probe.c` is the 64-bit address gate: it attaches an 8 GiB
`MAP_NORESERVE` buffer and executes high-PC A64 above 4 GiB (fetch, branch,
`ADRP` plus store/load, and `SVC`/`ERET`). It prints `M0.1 status: MET`
and exits 0; 77 is a host that cannot reserve the buffer. Its
`M0.3 MMIO relocation` line reports `MET` with UART base `0x200000000`;
it is informational and does not change the M0.1 exit status.

`tools/soc_ram_probe.c` is the M0.2/M0.3 external-RAM gate. Its 198 checks
cover the fallback, the attach rejection matrix, a real 2 MiB buffer with
fetch, data, UART, poweroff, boot stacks, and both syscon access widths, the
runtime ELF limit with validate-before-write, detach/init, two independent
machines, the eight device bases at the 8 GiB boundary, and the exact 8 GiB
cap when the host can reserve it. It prints `198 checks, 0 failures`,
`M0.3 status: MET`, and `M0.2 status: MET`, and exits 0. A host that cannot
reserve the mapping skips the exact-cap branch, prints
`M0.3 status: MET (8 GiB exact-cap branch SKIPPED: unverified)` and the same
qualifier on `M0.2`, and exits 77; a failed check always prints
`M0.3 status: NOT MET` and `M0.2 status: NOT MET` and exits 1. The gate also
checks syscon `HARTS = LIT_SOC_VCPUS = 128` and the live vCPU-1 start/stop
word.

## 7. What "attach LIT to QEMU" can mean

Three readings are technically possible, but they are not equal products.

- **As a device.** QEMU emulates some other guest CPU; that guest drives a
  128-lane LIT peripheral through MMIO. This is rejected as the product
  direction: it turns the machine into a giant smart mouse.
- **As the whole VM.** The native SoC is already a CPU and a machine, with a
  host runner. The QEMU Q1 branch is now a second host for the same model.
- **As a QEMU CPU target.** A new target, CPU class, and LIT machine
  register the harts in QEMU. QEMU has no out-of-tree CPU execution backend,
  so this requires a QEMU source patch or branch. It is the chosen path and
  the subject of `qemu.md`. In the pre-M0a record, Q1 registers one QEMU
  vCPU that runs the whole 128-hart cycle per instruction, and Q2 turns all
  128 harts into QEMU vCPUs. Under M0a each QEMU vCPU maps to one `M` (M0c),
  whose 128 lanes share one cycle.

The vCPU cycle is global over its 128 lanes: one shared instruction and all
128 graph slots transition together. A QEMU port therefore needs one M per
QEMU vCPU, not a device. Q1 takes the scheduler route: the single QEMU vCPU
serializes the cycle. The public API exposes that cycle in split form,
`m_cycle_begin` / `m_cycle_step` / `m_cycle_commit`, plus vCPU
`m_vcpu_reset` / `m_vcpu_start` / `m_vcpu_stop`. The 16 KiB fetch window is
shared by the lanes of one M, so the calls for one M must be serialized; the
cycle snapshot is per M, so different M instances may be stepped
independently.

## 8. Roadmap

| Phase | Effort | Depends on | Outcome |
|---|---|---|---|
| 1. bare-metal CPU | done | — | memory, load/store, EL1, von Neumann fetch |
| 2. board template (one vCPU) | done | 1 | RAM, UART, timer, one vCPU start/stop, poweroff, boot |
| 2b. 128-vCPU SoC | M0b | 2 | 128 vCPUs = 128 M; 16,384 lanes; full start/stop page |
| 3. image loader and guest C | done | 2 | ELF64 loading, freestanding C guest |
| 4. QEMU CPU target | done | 3 | 128 vCPUs, 8 GiB, VirtIO transports, raw Image/DTB path |
| 5. Linux | XL | 2b | EL0/MMU/PSCI/DTB/VirtIO pieces done; stock boot unverified |

### Phase 3 — image loading and freestanding C (done)

The loader and the guest SDK exist:

- `lit_soc_load_elf` takes ELF64 little-endian AArch64 `ET_EXEC` images and
  validates every `PT_LOAD` before writing RAM;
- `guest/linker.ld` places a flat image at `0x10000`, below `0x40000`;
- `guest/build.sh` compiles freestanding C with `aarch64-elf-gcc`, fixes
  `x0..x3`, rejects any compiled object except `graph.S` that mentions
  them, links with `crt0.S` and `graph.S`, and produces
  `hello.elf`/`hello.bin` and `broadcast.elf`/`broadcast.bin`;
- console and exit use the board's UART and poweroff ports; there is no
  hypervisor, so no `SVC` hypercall convention is needed;
- `tools/elf_demo.c` loads and runs the result, and `vm_check` covers the
  loader's positive and negative cases.

### Phase 4 — QEMU CPU target and LIT machine (done)

The QEMU target now creates 128 vCPUs, binds QEMU-owned 8 GiB RAM, and
exposes eight QEMU `virtio-mmio` transports at `0x2_0001_0000`. The LIT
model forwards unclaimed MMIO to QEMU's address space and routes virtio
IRQs into the banked GIC. `-kernel` accepts an AArch64 ELF guest or a raw
arm64 Linux `Image`; the machine builds a DTB, loads `-initrd` when
present, and boots Linux in the shadow-graph register mode. Stock Linux
boot is not verified in this tree.

Register the machine as a CPU, not as a peripheral. This is a QEMU source
branch, because QEMU has no out-of-tree CPU backend. The C model has the
VMM-facing contract:

- `m_vcpu_reset`, `m_vcpu_start`, `m_vcpu_stop`, `m_vcpu_running`, and
  `m_set_vcpu_id`/`m_get_vcpu_id` for one vCPU's lifecycle and identity;
- `m_cycle_begin`, `m_cycle_step`, and `m_cycle_commit` for the same graph
  transition (V and distance) as `m_step`;
- a documented serialization rule for one M's shared fetch window and
  register file (the cycle snapshot itself is per M).

The QEMU branch adds a `lit-softmmu` target, a `lit-cpu` QOM class,
and a `lit-soc` machine. In the pre-M0a record, Q1 runs one vCPU and parks
the other 127; every translated instruction executes a complete 128-hart
cycle, and the QEMU PC follows hart 0. Q2 brings up a 128-way lockstep
barrier and the real 128 QEMU vCPUs. Under M0a each QEMU vCPU must run one
`M` cycle over its 128 lanes (M0c), so those records are historical. RAM is
mapped into QEMU's address space so translation blocks can be allocated and
the monitor agrees with the model; the UART transmit ring is drained to a
chardev by a realtime timer; MMIO stays inside the model. The graph stays a
CPU feature. `docs/en/qemu.md` carries the full staged plan,
the integration file list, and the honest limits. A PCI or MMIO lane
accelerator is explicitly not this phase.

The native `lit_soc_*` runner remains the reference for transcripts, exit
codes, and exact tick counts.

### Phase 5 — Linux

The platform requirements are now implemented: EL0/EL1, the 4 KiB stage-1
MMU (`TTBR0/TTBR1`, `TCR`, `MAIR`, `SCTLR.M`, faults), GICv2 and GICv3,
the architected timer, WFI/WFE, LSE/CAS/LL-SC, PSCI over `SMC`/`HVC`, a
`virt`-like device tree, virtio-mmio transports, a 16550 console, and an
FP/SIMD/BF16 compatibility subset. Cache-maintenance instructions are
architectural no-ops because the model has no data caches.

Remaining work for the product Linux track:

- a verified stock arm64 `Image` boot (the product test is a custom image
  run on the target, not this repository's gate suite);
- the wider virtio device family and full AdvSIMD, if a workload needs
  them;
- the Ubuntu Core install flow and the Fedora/LIT boot menu.

Until then, the bare-metal SoC is the VM.

## 9. Invariants

- `sizeof(M) = 127,800`, `sizeof(LitSoc) = 17,486,000`; both in static storage.
- `m_step` and the split cycle are not reentrant on one M; the cycle
  snapshot is per M, so two M instances may have cycles open at once, but a
  host must serialize the calls for one M.
- The split cycle must produce exactly the same V and distance as `m_step`.
  A64 effects, including memory and MMIO, land when the group issues.
- `m_vcpu_reset` clears all 128 lanes' `x0..x3`, so a board that resets a
  vCPU must re-seed the graph slots it wants to survive.
- No `malloc` anywhere; loaders use static buffers.
- The graph transitions every cycle and `x0..x3` stay reserved. No mode bit
  and no graph MMIO page.
- Compiled guest objects outside `guest/graph.S` never name `x0..x3`;
  `guest/build.sh` fails the build if they do.
- The ELF loader validates every `PT_LOAD` before writing RAM; images end at
  or below `lit_soc_image_limit(soc)`.
- `docs/en` and `docs/cn` stay mirrored; `isa.md` lists every new word.
- Legacy graph behavior and the one-hot ring still pass after every change.
