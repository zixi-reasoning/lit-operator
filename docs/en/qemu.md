# LIT as a QEMU CPU

[中文说明](../cn/qemu.md)

**Status: Q2 is done.** The C side is the CPU contract and the authority;
this repository stays C-only and contains no QEMU code. A QEMU 10.0.2 branch
(a source tree outside this repository at
`/Users/lizixi/Desktop/lit-qemu`) registers the machine as a
`lit-softmmu` target with a `lit-cpu` QOM class and a
`lit-soc` machine. It creates 128 QEMU vCPUs under multi-threaded TCG and
boots both `build/guest/hello.elf` (including a hart started at run time
through MMIO) and `build/guest/broadcast.elf` (all 128 harts, each writing
its own graph edge). Q3 is observability and devices; Linux is not started.

## 1. Product decision

LIT is a CPU and a SoC, not a peripheral. The product path is to
register the 128-hart machine as a QEMU **CPU target** running on a LIT
**machine**. The following paths are rejected:

- a PCI or MMIO device that exposes 128 lanes to some other guest CPU;
- a QEMU plugin (plugins instrument an existing CPU, they do not add one);
- a stock `-cpu` name under `target/arm` that silently means something else.

A device host would make the machine a large smart peripheral. It would not
be the 128-vCPU computer that this project is.

There is no supported out-of-tree CPU execution backend in QEMU. Registering
LIT as a CPU therefore requires a QEMU source change: a new target, CPU
class, and machine, carried as a patch series or branch. The C library stays
the authoritative CPU model. The QEMU branch is a host for it, not a second
implementation.

The exchange is deliberately one-sided. QEMU is a large all-in-one package:
it already supplies the machine plumbing around a CPU — chardevs, monitor,
timers, block and network backends, migration machinery. LIT plugs in only
the CPU/SoC target. RAM and the five device pages stay inside the LIT model
so the guest-visible behavior is exact; QEMU supplies the host-side devices
and interfaces rather than us writing an emulated disk or NIC by hand. A
canonical computer needs no GPU, and this machine asks for no display. A
future disk or NIC would arrive as a proper QEMU device behind a bus, never
as a LIT lane peripheral. That is why the target, not a device, is the
product.

Out-of-order control is likewise not a device. `lit_ooo` is a CPU-internal
finite-state machine — predecessor counts, deterministic issue, in-order
commit — and it runs inside the model that every QEMU vCPU already calls.
Plugging the CPU into a QEMU machine therefore needs no bus, no MMIO page,
and no extra peripheral. If the model later grows a multi-instruction
window, the QEMU helper and barrier do not change: the guest still sees one
machine cycle per barrier.

The current `LitSoc` carries 1 MiB of static RAM and five MMIO pages. A
4 GB Fedora-style guest would need RAM to become a QEMU-provided backend
plus a matching change to the model's memory map; that is a memory change,
not a peripheral. Disk, network, and display are then selected from QEMU's
device catalogue behind proper buses.

## 2. Execution contract

The 128 harts are not 128 independent CPUs in the ordinary sense. They are
128 slots of one machine whose graph state lives in their register files:

```text
hart c:  x0 = V[c]   x1 = src[c]   x2 = gain[c]   x3 = weight[c]
```

One machine cycle is global:

1. snapshot all 128 `V` and `weight` values;
2. compute all 128 `V_next[i] = oldV[src[i]] * gain[i]`;
3. execute one A64 instruction on every running hart;
4. commit all 128 graph slots and measure weighted Hamming.

Step 2 must read the old V, not values changed by step 3. Step 4 must
transition every slot, including slots whose hart is halted. This is what
makes the graph transition independent of hart execution order. A64 effects
land when a hart is stepped, so harts sharing RAM must synchronize.

The public CPU API exposes the cycle in two equivalent forms:

```c
/* Whole machine in one call. */
m_step(&m);

/* The same cycle, split for a VMM. */
if (m_cycle_begin(&m)) {
    for (int hart = 0; hart < LIT_N; ++hart)
        m_cycle_step(&m, hart);      /* any order */
    m_cycle_commit(&m);              /* graph commit, distance, done */
}
```

`m_cycle_step` executes one instruction for one hart. A halted hart still
counts as arrived. `m_cycle_commit` commits all 128 slots and returns the
cycle distance. The graph result (V and distance) is identical to `m_step`
for any order in which the harts are stepped. A hart is stepped at most once
per cycle.

A VMM also needs per-hart lifecycle control:

```c
m_core_reset(&m, hart, entry);  /* full CPU reset of one hart */
m_core_start(&m, hart, entry);  /* wake, keep registers */
m_core_stop(&m, hart);
m_core_running(&m, hart);
m_running_count(&m);
```

`m_core_reset` clears the hart's A64 state, including its graph quartet
`x0..x3`. The board must re-seed that slot if it resets one hart without a
whole-machine reset. `m_core_start` is the MMIO hart-wake operation: it
changes PC and halt only.

### 2.1 Concurrency contract

The V snapshot, the computed V_next, and the 16 KiB instruction window are
process-wide static state. This has three consequences:

- only one cycle may be open at a time;
- the calls for one cycle are not thread-safe by themselves;
- harts must not fetch and execute concurrently without a machine lock.

A QEMU vCPU accelerator must serialize `m_cycle_step` calls on one lock, or
run the whole 128-hart cycle on one scheduler thread. This is not a device
detail; it is the price of the deterministic machine cycle. Parallel
execution would require per-hart instruction windows and is a later
performance project, not a semantic change.

The same restriction explains why a naive QEMU `-smp 128` TCG setup is not
enough by itself. QEMU with single-threaded TCG runs one vCPU at a time and
cannot satisfy an instruction-granularity barrier. Two bridges are possible:

- multi-threaded TCG plus an explicit 128-way barrier and a machine lock; or
- a scheduler accelerator that executes a full cycle whenever the runnable
  vCPU is scheduled.

Q1 took the second bridge: the machine created one QEMU vCPU, and every
translated instruction ran one complete 128-hart cycle through the model.
The other 127 harts still executed inside that cycle — they were parked, not
absent. Q2 now uses 128 QEMU vCPU objects, multi-threaded TCG, and the real
barrier: each vCPU's helper arrives once per cycle, the last arrival commits
the model cycle, and the commit publishes every running hart's next PC and
wakes any hart started during the cycle. The barrier state is protected by
the machine lock; QEMU halt/wake changes are made under the BQL, in that
order, so a parked vCPU cannot miss its wakeup. Waiters track a cycle
generation counter rather than a single open flag: a vCPU released by an
earlier commit may recheck after the next cycle has already opened, and a
boolean would make it wait forever for a close it missed.

## 3. What QEMU has to provide

| QEMU piece | Requirement | Existing C contract |
|---|---|---|
| target | a `lit-softmmu` build target | `M` and A64 subset |
| CPU QOM class | one CPU object per hart (128), reset hook | `m_core_reset`, `M` |
| vCPU execute | one instruction, barrier, graph commit | `m_cycle_*` |
| RAM | 1 MiB flat at 0 | `m_attach_memory`, `LIT_SOC_RAM_SIZE` |
| MMIO | five 4 KiB pages at `0x4000_0000` | `lit_mmio.h`, bus callbacks |
| hart control | start/stop MMIO plus CPU park | `m_core_start/stop/running` |
| timer | virtual clock advanced once per cycle | `lit_soc_run` tick rule |
| UART | chardev behind the documented registers | `LIT_SOC_UART_*` |
| poweroff | stop every vCPU, request QEMU shutdown | `LIT_SOC_EXIT_*`, exit code |
| image | ELF64 `ET_EXEC` entry into RAM | `lit_soc_load_elf` |
| graph | a CPU feature, no MemoryRegion | automatic `x0..x3` transition |

The five device pages are exactly one `LIT_SOC_DEVICE_WINDOW` each. In Q1 the
model owns RAM and all five pages: the machine only maps the board's RAM into
the QEMU address space (QEMU needs an executable page at the PC to build a
translation block) and drains the UART transmit ring through a chardev; MMIO
stays inside the model's bus callbacks. Q3 may add QEMU-side device views for
introspection, but the guest-visible registers must always match
`lit_mmio.h`. A UART device inside the machine is normal; the CPU itself
is not a device.

## 4. The QEMU branch as built

The branch is a QEMU 10.0.2 source tree outside this repository
(`/Users/lizixi/Desktop/lit-qemu`). The LIT model is not copied:
`hw/lit/model/` holds relative symlinks to this repository's
`src/lit.c`, `src/lit_soc.c`, `include/lit.h`,
`include/lit_mmio.h`, and `include/lit_soc.h`, so the library and
the QEMU host share one implementation.

```text
configs/targets/lit-softmmu.mak          TARGET_ARCH=lit
configs/devices/lit-softmmu/default.mak  CONFIG_LIT_SOC=y
target/lit/Kconfig
target/lit/meson.build
target/lit/cpu-param.h                   4 KiB pages, 32-bit addresses
target/lit/cpu-qom.h                     TYPE_LIT_CPU
target/lit/cpu.h                         CPUArchState { pc, hart }
target/lit/cpu.c                         QOM class, reset, PC hooks
target/lit/translate.c                   one TB per 4-byte PC
target/lit/helper.h
target/lit/helper.c                      helper_lit_cycle
hw/lit/Kconfig
hw/lit/meson.build
hw/lit/lit.c                        machine, board bridge, console
hw/lit/model/                            symlinks to the C model
include/hw/lit/lit-board.h          bridge used by the CPU target
target/Kconfig  target/meson.build            source/subdir wiring
hw/Kconfig      hw/meson.build
include/system/arch_init.h                    QEMU_ARCH_LIT
```

QOM names are stable and explicit:

```text
target:  lit-softmmu
CPU:     lit-cpu
machine: lit-soc
graph:   CPU feature, not a device
```

The CPU object stores the hart number and a view of the shared board. The
`M`/`LitSoc` state is single-instance static state owned by the machine; the
library is not designed to run two machines in one process. The CPU object is
a view of one hart, not a copy of the register file.

Execution: every translated instruction is one call to
`helper_lit_cycle()`, which enters `lit_board_vcpu_cycle()` for that vCPU's
hart. The first arrival of a cycle opens it with `lit_soc_cycle_begin()`;
each arrival executes that hart's one instruction with
`lit_soc_cycle_step()`; when the arrived count equals the set of harts that
were running at the cycle boundary, the committer calls
`lit_soc_cycle_commit()`, publishes the post-commit PC and running state of
every hart, and wakes newly started harts. A vCPU then continues from its own
`env->pc`. The translation block exits to the main loop
(`tcg_gen_exit_tb(NULL, 0)`). TCG never decodes a LIT instruction; the C
model remains the only decoder. QEMU needs executable guest RAM at the PC, so
the machine maps the model's 1 MiB RAM with `memory_region_init_ram_ptr`;
monitor and `info mtree` views then agree with the model.

The machine requires `-kernel <ELF64 AArch64 ET_EXEC>`, loads it with
`lit_soc_load_elf`, and boots it with `lit_soc_boot`. A 1 ms realtime timer
drains the UART transmit ring through `serial_hd(0)`. When the board finishes
(poweroff or every hart halted), the timer requests a QEMU shutdown with the
guest exit code, or 0 for a plain halt.

Two execution bridges were acceptable in order: helper-per-instruction with a
128-way barrier, or a scheduler accelerator. Q1 implemented the second; Q2
replaced it with the real 128-vCPU barrier. Neither may move the graph into
MMIO or add a graph mode bit.

Guest memory access in Q1 goes through the model's own bus, not the QEMU
address space; the QEMU RAM region exists for translation-block allocation and
for monitor/gdb views. Instruction fetch still reads RAM only, and a fetch
from MMIO still faults inside the model. The shared 16 KiB fetch window and
its self-modifying-code invalidation stay in the CPU model. A later stage may
route guest memory through the QEMU address space, but it must not change
guest-visible behavior.

## 5. Staged delivery

| Stage | State | Result |
|---|---|---|
| Q0. CPU contract | done | per-hart reset/start/stop, split cycle, checks |
| Q1. Minimal target | done | one QEMU vCPU, 127 parked, boot `hello.elf` |
| Q2. 128 vCPUs | done | MTTCG, 128-way barrier, hart 1 SMP transcript |
| Q3. Devices | next | monitor introspection, QEMU device views |
| Q4. Maturity | future | performance, parallel windows, QEMU tests |

### Q0 — CPU contract (done)

- `m_core_reset`, `m_core_start`, `m_core_stop`, `m_core_running`, and
  `m_running_count` define the per-vCPU lifecycle.
- `m_cycle_begin`, `m_cycle_step`, and `m_cycle_commit` expose the same
  graph transition (V and distance) as `m_step`, in any hart order.
- The static-state and serialization rules above are part of the public
  header, not folklore.
- `vm_check` exercises per-hart reset and out-of-order split cycles.
- `LIT_SOC_DEVICE_WINDOW` makes the board map directly usable by a QEMU
  machine.
- `lit_soc_cycle_begin`, `lit_soc_cycle_step`, and `lit_soc_cycle_commit`
  expose the same split cycle at the board level, and the timer advances once
  per commit exactly as `lit_soc_run` does. A QEMU machine can drive harts
  through either layer; the tick rule is shared.

### Q1 — Minimal QEMU target (done)

The first port boots hart 0 at the ELF entry with harts 1..127 parked. One
QEMU vCPU runs one complete 128-hart cycle per translated instruction; no
barrier is needed yet. Built and verified against QEMU 10.0.2:

```sh
/Users/lizixi/Desktop/lit-qemu/build/qemu-system-lit \
    -M lit-soc \
    -kernel /Users/lizixi/Desktop/lit-arch/build/guest/hello.elf \
    -display none -serial stdio
```

```text
elf guest: boot
hart 1: online
graph: v 1 -> 0
elf: ok
```

The transcript matches `tools/elf_demo.c`. The guest asks for exit code
`0x600D`; POSIX keeps only the low byte, so the process status is 13. Under
`-S`, `info registers` shows hart 0 at `PC=0x10000` with
`V=1 src=0 gain=1 weight=1`, and `info mtree` shows `lit.ram` at
0–0xFFFFF. `-smp` above 1 is rejected; RAM is fixed at 1 MiB and `-m` is not
wired yet.

Acceptance items:

- QEMU loads `build/guest/hello.elf`;
- the console transcript matches the native `elf_demo`;
- `graph: v 1 -> 0` is observable through `info registers`;
- poweroff ends the QEMU run cleanly.

### Q2 — 128 vCPUs (done)

The machine creates 128 vCPUs, one per hart, under
`TARGET_SUPPORTS_MTTCG=y`. The machine class pins `min_cpus = max_cpus =
default_cpus = 128`, so omitting `-smp` gives 128 and any other value is
rejected before the guest starts:

```text
qemu-system-lit: Invalid SMP CPUs 2. The min CPUs supported by machine 'lit-soc' is 128
```

The run is the Q1 command unchanged:

```sh
/Users/lizixi/Desktop/lit-qemu/build/qemu-system-lit \
    -M lit-soc \
    -kernel /Users/lizixi/Desktop/lit-arch/build/guest/hello.elf \
    -display none -serial stdio
```

```text
elf guest: boot
hart 1: online
graph: v 1 -> 0
elf: ok
```

The process status is 13, as in Q1. The transcript matches `tools/elf_demo.c`.
The guest starts hart 1 through the MMIO hart-start register; that hart's
vCPU was parked by the model's boot policy, and the cycle commit that starts
it wakes it. A halted hart still takes part in the graph commit — the model
commits every slot — and does not block the barrier.

The second acceptance guest is `guest/broadcast.c`, built by the same
`guest/build.sh`. It exercises the automatic issue port with all 128 harts:

```sh
/Users/lizixi/Desktop/lit-qemu/build/qemu-system-lit \
    -M lit-soc -smp 128 \
    -kernel /Users/lizixi/Desktop/lit-arch/build/guest/broadcast.elf \
    -display none -serial stdio
```

```text
broadcast: hart 0
broadcast: 128 harts online
broadcast: ring live
broadcast: ok
```

The process status is 13. Hart 0 starts harts 1..127 at one shared entry; each
hart reads its own number from `MPIDR_EL1` and rewrites only its own edge with
ordinary A64 writes to `x1`/`x2`. No guest instruction names a broadcast: the
shared program and the barrier are the broadcast. The resulting graph is one
ring permutation. `tools/broadcast_demo.c` runs the same image through the
native runner and checks the transcript, the exit code, and
`src[h] = (h + 1) % 128`, `gain = weight = 1` for every hart.

Barrier rules that the host must keep:

- one machine cycle is open process-wide; vCPU helpers serialize on the
  machine lock around the model snapshot, because the model's V snapshot and
  16 KiB fetch window are static state;
- lock order is BQL first, then the machine lock. Commit builds its wake list
  under the machine lock, releases it, and changes QEMU halted flags and PCs
  under the BQL, because QEMU's idle loop tests and sleeps under the BQL;
- the expected set is the running harts at the cycle boundary. A hart started
  by another hart's instruction joins the next cycle; a hart stopped during
  the cycle still arrives without an instruction, because it belonged to the
  cycle that began;
- waiters synchronize on a cycle generation counter, not on an "open" flag.
  A late waiter can recheck after the next cycle has already opened; comparing
  generations tells it that its own cycle closed, so it returns and re-enters
  the barrier for the new cycle instead of sleeping through it;
- a guest can power off from inside a cycle. The "finished" test is therefore
  skipped while a cycle is open: every expected hart still arrives (with or
  without an instruction), the cycle commits, and only then may vCPUs park;
- shutdown is gated on quiescence, meaning finished and no cycle open. The
  console timer must not pause the vCPUs for shutdown while a barrier is
  half-open;
- a vCPU that owes an arrival in the open cycle is never parked, even if its
  hart was stopped or the guest powered off during that cycle. Its `has_work`
  hook reports the open cycle's expected set, so QEMU cannot classify it as
  idle and leave it asleep outside the barrier.

Stress validation: before the poweroff fixes, 150 sequential hello boots plus
64 concurrent hello boots all produced the transcript above and status 13.
After the fixes, 30 sequential broadcast boots and 100 sequential hello boots
all exited with status 13. The monitor cannot enumerate 128 CPUs with
`info cpus` because the out-of-tree `lit` target is not in QAPI's
`SysEmuTarget` enum; use host thread counts, `info registers`, and `info
mtree` instead.

Acceptance items met:

- the same transcript and graph state as Q1;
- starting hart 1 through MMIO works;
- different vCPU scheduling does not change V or the distance;
- a halted hart still participates in the graph commit and does not deadlock
  the barrier;
- 128 harts started by one guest all receive the shared program, reconnect
  their own edges, and exit cleanly through the poweroff port.

### Q3 — Devices and observability

Q1 already has a UART chardev and a clean poweroff, with MMIO kept inside the
model. Q3 adds QEMU-side introspection: a monitor command or properties for
PC, halt, V, and distance, and optionally QEMU memory-region views of the five
device pages while the model stays authoritative. Guest exit codes should be
reported through a machine property or log; standard QEMU process status does
not carry an arbitrary `0x600D` (Q1 truncates it to 13).

### Q4 — Maturity and Linux

Performance work may add per-hart instruction windows and a parallel safe
cycle. Migration and savevm remain unsupported until the static state is
made instance-owned. Linux stays last: it needs an MMU, interrupts, atomics,
FP/SIMD, PSCI, and a device tree, none of which this machine has yet.

## 6. Limits to state honestly

- QEMU mainline is unlikely to accept a 128-hart instruction-lockstep target
  with no MMU. Maintain a branch and keep the C model authoritative.
- A barrier per instruction is expensive. Correctness comes first; do not
  silently weaken the cycle definition for speed.
- QEMU is one host. The native `lit_soc_*` runner remains the reference for
  exit codes, exact tick counts, and regression transcripts.
- QEMU's process exit status is 8 bits. A guest that asks for `0x600D` yields
  status 13; only the native runner carries the full code.
- The CPU has no EL0, MMU, interrupts, LSE atomics, or FP/SIMD. A guest that
  needs any of these is not ready for this CPU.
- One machine per process is the current static-state contract. Multiple
  QEMU machines would require moving the snapshot and window state into `M`
  and is out of scope for the first port.

## 7. Non-goals

- a PCI, virtio, or MMIO "LIT lane accelerator";
- graph registers behind a device or a mode switch;
- an out-of-tree QEMU plugin pretending to be a CPU;
- calling the 16 KiB window a Harvard split;
- Linux or a stock distro image in the first QEMU port.
