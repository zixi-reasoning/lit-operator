# LIT VM and SoC

[中文说明](../cn/vm.md)

**Status: the bare-metal VM exists and runs compiled C.** `src/lit.c`
is the CPU and `src/lit_soc.c` is the board around it. An ELF64 or raw
image loads into RAM, hart 0 boots, harts start and stop through MMIO, the
UART carries a console, and a poweroff port ends the run with an exit code.
`guest/` builds freestanding C for the board. The CPU contract for a VMM is
implemented, including per-hart reset/start/stop and a split machine cycle.
QEMU integration is vendored under `qemu/`: the QEMU 10.0.2 tree registers the
machine as a CPU target and boots `hello.elf` and `broadcast.elf` with 128
vCPUs (Q2). The LIT library remains pure C; no Linux code is present. The port
registers this machine as a CPU target, not as a device: see `qemu.md`.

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
| 128 harts with `x0..x30`, SP, NZCV, PC, halt | yes |
| official A64 integer subset (see `isa.md`) | yes |
| flat attached RAM, little-endian, byte-accurate unaligned | yes |
| load/store: offset, unscaled, pre/post, pair, literal, signed | yes |
| EL1 synchronous exceptions and `ERET` | yes |
| von Neumann fetch from RAM through a 16 KiB window | yes |
| graph in `x0..x3`, one transition per `m_step` | yes |
| weighted Hamming per step | yes |
| UART, cycle timer, hart start/stop, poweroff, syscon | yes |
| ELF64 `PT_LOAD` image loader with `.bss` clearing | yes |
| freestanding C guest SDK, crt0, linker script, build gate | yes |
| static `M`/`LitSoc`, no allocator, no host I/O | yes |
| per-hart reset/start/stop and split cycle API | yes |
| interrupts, MMU, atomics/LSE, FP/SIMD, PSCI | no |
| QEMU CPU target and machine | Q2 done in the vendored `qemu/` tree |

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

### 3.3 Exceptions: EL1 only, synchronous only

There are no interrupts, no EL0, no MMU, and no privilege changes. `SVC`,
`BRK`, undefined words, data aborts, and instruction aborts raise
synchronous exceptions to EL1 through `VBAR_EL1 + 0x200`. `ERET` returns.
`VBAR_EL1 == 0` means no handler; the core halts (the legacy contract).

The full syndrome layout is in `isa.md`. The important status codes are
translation fault `0x05` for an unmapped or rejected address, alignment
`0x21`, and ISS bit `0x40` for a write.

### 3.4 Static state and no I/O

`M` is 55,744 bytes and `LitSoc` is 1,170,664 bytes. Both must be static or
global. The library never calls `malloc`, never prints, and never reads the
host stdin. The host owns the console transport as two byte rings inside the
SoC.

## 4. SoC memory map and ABI

| Range | Use |
|---|---|
| `0x0000_0000`–`0x000F_FFFF` | 1 MiB flat RAM (image, data, stacks) |
| `0x4000_0000`–`0x4000_0FFF` | UART |
| `0x4000_1000`–`0x4000_1FFF` | cycle timer |
| `0x4000_2000`–`0x4000_2FFF` | hart start/stop registers |
| `0x4000_3000`–`0x4000_3FFF` | poweroff |
| `0x4000_4000`–`0x4000_4FFF` | syscon (read-only) |

Each device occupies exactly one `LIT_SOC_DEVICE_WINDOW` (4 KiB) page, so a
host board model can map one region per row.

Boot policy (`lit_soc_boot`):

- the CPU is cold-reset; RAM survives;
- hart 0 runs at `entry`, harts `1..127` are halted;
- `sp[h] = 1 MiB - h * 2048`, so each hart has its own 2 KiB stack;
- the top 256 KiB of RAM is stack space; images must end at or below
  `LIT_SOC_IMAGE_LIMIT = 0xC0000`;
- the identity one-hot graph, device state, exit code, and timer are reset.

Hart identity is `MPIDR_EL1 = 0x40000000 | hart`. Hart 0 boots the rest by
writing a nonzero entry PC to its start register; writing zero stops a hart.

`lit_soc_load_elf` accepts ELF64 little-endian AArch64 `ET_EXEC` files. It
validates the header, the program-header table, and every `PT_LOAD` segment
before writing RAM; each segment must fit below `LIT_SOC_IMAGE_LIMIT`. It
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

### 5.1 UART at `0x4000_0000`

| Offset | Name | Meaning |
|---|---|---|
| `+0x00` | RBR / THR | read: receive byte; write: transmit byte (byte access) |
| `+0x04` | LSR | bit 0 TX ready, bit 1 RX ready, bit 2 TX overrun, bit 3 TX empty |
| `+0x08` | CR | write bit 0 clears RX, bit 1 clears overrun |

Transmit never blocks. When the 64 KiB transmit ring is full the byte is
dropped and the overrun bit is set, which is how a real UART behaves when
software ignores status. The receive ring holds 256 bytes. The host drains
and fills these rings; the UART itself only moves bytes in and out of them.

### 5.2 Cycle timer at `0x4000_1000`

| Offset | Name | Meaning |
|---|---|---|
| `+0x00` | TIME | 64-bit tick count; also readable as two 32-bit halves |
| `+0x08` | HZ | nominal ticks per second (`1_000_000`) |
| `+0x0C` | STEP | ticks added per machine cycle, writable |

`lit_soc_run` adds `STEP` ticks after every executed cycle. Setting `STEP`
to zero freezes time while the CPU keeps running. The timer is not wired to
an interrupt controller yet; polling is the only use today.

### 5.3 Hart start/stop at `0x4000_2000`

128 consecutive 32-bit words, `+4*h` for hart `h`. A nonzero write sets the
hart's PC and wakes it; zero stops it. Reading returns the entry word. A
hart cannot usefully start itself: its PC write would be overwritten by the
same cycle's commit.

### 5.4 Poweroff at `0x4000_3000`

A 32-bit write stops every hart and ends `lit_soc_run` with
`LIT_SOC_RUN_EXITED`. The written value becomes the exit code. After
poweroff, waking a hart is ignored until the host cold-boots again.

### 5.5 Syscon at `0x4000_4000`

| Offset | Value |
|---|---|
| `+0x00` | magic `0x4C495431` (`LIT1`) |
| `+0x04` | hart count, 128 |
| `+0x08` | RAM size, 1 MiB |
| `+0x0C` | version, 2 |
| `+0x10` | image limit, `0xC0000` |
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
uint32_t entry;
if (!lit_soc_load_elf(&soc, image, size, &entry))
    /* malformed or out of range */;
lit_soc_boot(&soc, entry);
```

Other host calls: `lit_soc_load` for byte images, `lit_soc_load_elf`,
`lit_soc_console_available`,
`lit_soc_console_read`, `lit_soc_console_inject`, `lit_soc_uart_tx_overflow`,
`lit_soc_ticks`, `lit_soc_powered_off`, `lit_soc_exit_code`,
`lit_soc_start_hart`, `lit_soc_stop_hart`, `lit_soc_hart_entry`,
`lit_soc_hart_pc`, and `lit_soc_hart_running`. A host that schedules harts
itself uses `lit_soc_cycle_begin`, `lit_soc_cycle_step`, and
`lit_soc_cycle_commit`; the timer advances once per commit, exactly as in
`lit_soc_run`.

Below the SoC, `lit.h` exposes the CPU-facing API a VMM uses:
`m_core_reset`, `m_core_start`, `m_core_stop`, `m_core_running`,
`m_running_count`, and the split cycle `m_cycle_begin`, `m_cycle_step`,
`m_cycle_commit`. The SoC's hart registers are built on those calls.

`tools/boot_demo.c` uses the whole path. The guest image:

1. prints `hart 0: boot`;
2. writes `0x800` to hart 1's start register;
3. polls a RAM flag until hart 1 stores the value `0x5442`;
4. prints `soc: ok`;
5. writes `0x600D` to the poweroff port.

Hart 1 prints `hart 1: online`, sets the flag, and halts. The host output is:

```text
hart 0: boot
hart 1: online
soc: ok
boot_demo: exit=24589 ticks=170 ok
```

`tools/elf_demo.c` is the compiled-guest path. It loads `build/guest/hello.elf`
with `lit_soc_load_elf`, boots hart 0 at `e_entry`, runs the machine, and checks
the console, exit code, and final graph:

```text
elf guest: boot
hart 1: online
graph: v 1 -> 0
elf: ok
elf_demo: entry=0x10000 exit=24589 ticks=297 ok
```

The guest is `guest/hello.c` plus `crt0.S` and `graph.S`, built by
`guest/build.sh`. Its C code reconnects slot 0 to read slot 1 (zero), so
`V[0]` goes from 1 to 0. That edit is ordinary compiled A64 writing `x1`;
there is no graph device involved.

`tools/vm_check.c` is the architectural check: 1243 checks cover both the
legacy program mode and the SoC, including the fetch window at 16 KiB
boundaries, self-modifying code, unaligned accesses, SP writeback, MMIO,
128-core divergence, SVC/ERET, aborts, device registers, boot policy, the
graph seed, per-hart reset and stop, out-of-order split cycles, the SoC
split-cycle tick rule, and the ELF loader (segment loading, `.bss` clearing,
entry extraction, and malformed-image rejection).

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
  the subject of `qemu.md`. Q1 registers one QEMU vCPU that runs the whole
  128-hart cycle per instruction; Q2 turns all 128 harts into QEMU vCPUs.

The CPU cycle is global: every running hart executes one instruction and all
128 graph slots transition together. A QEMU port therefore needs an explicit
hart barrier (or a scheduler accelerator), not a device. Q1 takes the
scheduler route: the single QEMU vCPU serializes the cycle. The public API
exposes that cycle in split form, `m_cycle_begin` / `m_cycle_step` /
`m_cycle_commit`, plus per-hart `m_core_reset` / `m_core_start` /
`m_core_stop`. The 16 KiB fetch window and graph snapshot state are static,
so those calls must be serialized; a parallel port needs per-hart windows
first.

## 8. Roadmap

| Phase | Effort | Depends on | Outcome |
|---|---|---|---|
| 1. bare-metal CPU | done | — | memory, load/store, EL1, von Neumann fetch |
| 2. SoC | done | 1 | RAM, UART, timer, harts, poweroff, boot |
| 3. image loader and guest C | done | 2 | ELF64 loading, freestanding C guest |
| 4. QEMU CPU target | L | 3, CPU contract done | Q1/Q2 done; 128 QEMU vCPUs boot `hello` and `broadcast` |
| 5. Linux | XL | 2 | 128-vCPU Linux on the SoC |

### Phase 3 — image loading and freestanding C (done)

The loader and the guest SDK exist:

- `lit_soc_load_elf` takes ELF64 little-endian AArch64 `ET_EXEC` images and
  validates every `PT_LOAD` before writing RAM;
- `guest/linker.ld` places a flat image at `0x10000`, below `0xC0000`;
- `guest/build.sh` compiles freestanding C with `aarch64-elf-gcc`, fixes
  `x0..x3`, rejects any compiled object that mentions them, links with
  `crt0.S`, and produces `hello.elf` and `hello.bin`;
- console and exit use the board's UART and poweroff ports; there is no
  hypervisor, so no `SVC` hypercall convention is needed;
- `tools/elf_demo.c` loads and runs the result, and `vm_check` covers the
  loader's positive and negative cases.

### Phase 4 — QEMU CPU target and LIT machine (Q2 done)

Register the machine as a CPU, not as a peripheral. This is a QEMU source
branch, because QEMU has no out-of-tree CPU backend. The C model has the
VMM-facing contract:

- `m_core_reset`, `m_core_start`, `m_core_stop`, `m_core_running`, and
  `m_running_count` for one vCPU's lifecycle;
- `m_cycle_begin`, `m_cycle_step`, and `m_cycle_commit` for the same graph
  transition (V and distance) as `m_step`, in any hart order;
- a documented serialization rule for the shared fetch window and graph
  snapshot.

The QEMU branch adds a `lit-softmmu` target, a `lit-cpu` QOM class,
and a `lit-soc` machine. Q1 runs one vCPU and parks the other 127; every
translated instruction executes a complete 128-hart cycle, and the QEMU PC
follows hart 0. Q2 brings up a 128-way lockstep barrier and the real 128
QEMU vCPUs. RAM is mapped into QEMU's address space so translation blocks can
be allocated and the monitor agrees with the model; the UART transmit ring is
drained to a chardev by a realtime timer; MMIO stays inside the model. The
graph stays a CPU feature. `docs/en/qemu.md` carries the full staged plan,
the built file list, and the honest limits. A PCI or MMIO lane accelerator is
explicitly not this phase.

The native `lit_soc_*` runner remains the reference for transcripts, exit
codes, and exact tick counts.

### Phase 5 — Linux

This is the deep end, and optional. Remaining work includes:

- MMU: `TTBR0/TTBR1`, `TCR`, `MAIR`, `SCTLR.M`, page faults, a small TLB;
- GICv3 or v2, a generic timer with interrupts, `WFI`;
- `LDXR/STXR` or LSE atomics, real barriers, cache maintenance as no-ops;
- FP/SIMD for userspace;
- PSCI over `HVC`/`SMC`, SMP boot for 128 harts;
- a device tree and a `virt`-like map so a stock `Image` can boot.

Until then, the bare-metal SoC is the VM.

## 9. Invariants

- `sizeof(M) = 55,744`, `sizeof(LitSoc) = 1,170,664`; both in static storage.
- `m_step`, the split cycle, and `lit_soc_run` are not reentrant; only one
  cycle may be open process-wide, and harts must be serialized.
- The split cycle must produce exactly the same V and distance as `m_step`
  for any hart order. A64 effects, including memory and MMIO, land in step
  order.
- `m_core_reset` clears one hart's `x0..x3`, so a board that resets one hart
  must re-seed that graph slot.
- No `malloc` anywhere; loaders use static buffers.
- The graph transitions every cycle and `x0..x3` stay reserved. No mode bit
  and no graph MMIO page.
- Compiled guest objects outside `guest/graph.S` never name `x0..x3`;
  `guest/build.sh` fails the build if they do.
- The ELF loader validates every `PT_LOAD` before writing RAM; images end at
  or below `LIT_SOC_IMAGE_LIMIT`.
- `docs/en` and `docs/cn` stay mirrored; `isa.md` lists every new word.
- Legacy graph behavior and the one-hot ring still pass after every change.
