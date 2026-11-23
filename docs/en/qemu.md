# LIT as a QEMU CPU

[中文说明](../cn/qemu.md)

**Status (2026-11-23): M0c/M0.4 complete.** The C model is the authority;
the LIT library stays pure C. The vendored QEMU 10.0.2 tree registers
`lit-softmmu`, `lit-cpu`, and `lit-soc`. The machine creates 128 QEMU vCPUs,
each mapped to one 128-lane `M`; the board binds a QEMU-owned 8 GiB RAM
region to `LitSoc`, and `-m` is fixed at 8 GiB. Acceptance with `-smp 128`:
`hello.elf` (55 bytes, status 13), `broadcast.elf` (85 bytes, status 13),
and `allharts.elf` (57 bytes, status 13) all print the expected transcripts.
QEMU TCG plugins are built; `libhotblocks.so` with `-d plugin` prints the
translated-block table. Eight QEMU VirtIO transports are forwarded to the
guest; `virtio_probe.elf` reads the transport magic and prints `V` with
status 13. `-kernel` also accepts a raw arm64 Linux Image and the machine
generates a DTB, but a stock Linux boot is not verified here. The M0a/M0.3
notes below are historical and superseded by this block.

## 1. Product decision

LIT is a CPU and a SoC, not a peripheral. The product path is to
register the 128-vCPU machine as a QEMU **CPU target** running on a LIT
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
the CPU/SoC target. RAM and the eight device pages stay inside the LIT model
so the guest-visible behavior is exact; QEMU supplies the host-side devices
and interfaces rather than us writing an emulated disk or NIC by hand. A
canonical computer needs no GPU, and this machine asks for no display. A
future disk or NIC would arrive as a proper QEMU device behind a bus, never
as a LIT lane peripheral. That is why the target, not a device, is the
product.

Out-of-order control is likewise not a device. `lit_ooo` is a CPU-internal
finite-state machine — predecessor counts, deterministic issue, in-order
commit — but after M0a it is a standalone module: the 128 lanes of one `M`
share one PC and issue one instruction per cycle, so there is nothing to
reorder inside a vCPU, and neither `m_cycle_*` nor the QEMU helper calls it.
`tools/ooo_check.c` is its gate; modern-CPU scheduling belongs to the SoC's
128-vCPU layer (M0c), not to a robot group.
Plugging the CPU into a QEMU machine therefore needs no bus, no MMIO page,
and no extra peripheral. If the model later grows a multi-instruction
window, the QEMU helper and barrier do not change: the guest still sees one
machine cycle per barrier.

The CPU model, its host APIs, and `CPUArchState.pc` now use 64-bit
addresses, and the target declares 40-bit physical/virtual widths. The
library now has the M0.2 external-RAM seam: a host can attach its own
aligned buffer up to `0x2_0000_0000` (8 GiB), and every size-dependent
board path follows it. M0.3 has moved the five MMIO pages to the 8 GiB
boundary, so the remaining requirement is QEMU-owned RAM: the machine
still attaches nothing and maps the native 1 MiB fallback, and a 4 GB
Fedora-style guest needs `machine->ram_size` attached before boot (M0.4).
That is a memory
change, not a peripheral. Disk, network, and display are then selected
from QEMU's device catalogue behind proper buses.

## 2. Execution contract (M0a)

One `M` is one vCPU: 128 compute clusters (lanes) that share one PC and one
instruction stream. Lane `c` owns graph slot `c`:

```text
lane c:  x0 = V[c]   x1 = src[c]   x2 = gain[c]   x3 = weight[c]
```

One vCPU cycle is global over its 128 lanes:

1. snapshot `V` and `weight` for all 128 slots;
2. compute `V_next[i] = oldV[src[i]] * gain[i]` for every slot;
3. issue one A64 instruction to the whole group (one fetch, all lanes);
4. commit all 128 graph slots and measure weighted Hamming over all 128.

Step 2 must read the old V, not values changed by step 3. A group halted at
the cycle boundary opens no cycle; a group that halts during the cycle still
commits this one transition. A64 effects land when the group issues. A store
to one address ends with lane 127's value, and a data abort at lane `k` stops
lanes above `k` while earlier lane effects stand.

The public CPU API exposes the cycle in two equivalent forms:

```c
/* One vCPU cycle in one call. */
m_step(&m);

/* The same cycle, split for a VMM. */
if (m_cycle_begin(&m)) {
    m_cycle_step(&m);                /* the one group issue */
    m_cycle_commit(&m);              /* graph commit, distance, done */
}
```

`m_cycle_step` issues the group's one instruction; a repeated call is
ignored. `m_cycle_commit` issues it if the host skipped the step, commits the
global graph over all 128 slots, and returns the cycle distance. The graph
result is identical to `m_step`. The cycle snapshot lives in each `M`.

A VMM also needs vCPU lifecycle control:

```c
m_vcpu_reset(&m, entry);   /* full vCPU reset: all 128 lanes */
m_vcpu_start(&m, entry);   /* wake, keep registers */
m_vcpu_stop(&m);
m_vcpu_running(&m);
m_set_vcpu_id(&m, id);     /* MPIDR_EL1 identity */
```

`m_vcpu_reset` clears every lane's A64 state, including its graph quartet
`x0..x3`, plus scalar EL1 state. The board must re-seed the slots it wants
to survive. `m_vcpu_start` changes the shared PC and the group halt bit only.

### 2.1 Concurrency contract

The 16 KiB instruction window and register file are shared by the 128 lanes
of one `M`, but the V snapshot and computed V_next live inside that `M`.
This has three consequences:

- two `M` instances may have cycles open at the same time;
- the calls for one `M` are not thread-safe by themselves;
- the lanes of one `M` must not fetch and execute concurrently without a
  machine lock.

A QEMU vCPU accelerator must serialize `m_cycle_step` calls for one `M` on
one lock, or run that vCPU's group cycle on one scheduler thread. This is not
a device detail; it is the price of the deterministic group cycle. A SoC of
128 `M` instances can schedule its vCPUs normally; M0c does that mapping.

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
| CPU QOM class | one CPU object per vCPU (128 `M`), reset hook | `m_vcpu_reset`, `M` |
| vCPU execute | one instruction, barrier, graph commit | `m_cycle_*` |
| RAM | QEMU-owned 8 GiB fixed UMA | `lit_soc_attach_ram`, `lit_soc_ram_size`, `m_attach_memory` |
| MMIO | eight 4 KiB pages at `0x2_0000_0000` | `lit_mmio.h`, bus callbacks |
| vCPU control | start/stop MMIO plus CPU park | `m_vcpu_start/stop/running` |
| timer | virtual clock advanced once per cycle | `lit_soc_run` tick rule |
| UART | chardev behind the documented registers | `LIT_SOC_UART_*` |
| poweroff | stop every vCPU, request QEMU shutdown | `LIT_SOC_EXIT_*`, exit code |
| image | ELF64 `ET_EXEC` entry into RAM | `lit_soc_load_elf` |
| graph | a CPU feature, no MemoryRegion | automatic `x0..x3` transition |

The eight device pages are exactly one `LIT_SOC_DEVICE_WINDOW` each. In Q1 the
model owns RAM and all five pages: the machine only maps the board's RAM into
the QEMU address space (QEMU needs an executable page at the PC to build a
translation block) and drains the UART transmit ring through a chardev; MMIO
stays inside the model's bus callbacks. Q3 may add QEMU-side device views for
introspection, but the guest-visible registers must always match
`lit_mmio.h`. A UART device inside the machine is normal; the CPU itself
is not a device.

## 4. The QEMU branch as built

The vendored tree is a QEMU 10.0.2 source tree under `qemu/` in this
repository. The LIT model is not copied: `qemu/hw/lit/model/` holds relative
symlinks up to this repository's `src/lit.c`, `src/lit_soc.c`,
`src/lit_ooo.c`, `include/lit.h`, `include/lit_mmio.h`, `include/lit_soc.h`,
and `include/lit_ooo.h`, so the library and the QEMU host share one
implementation. `lit_ooo` is still compiled into the QEMU build, but after
M0a no per-cycle path calls it.

```text
configs/targets/lit-softmmu.mak          TARGET_ARCH=lit
configs/devices/lit-softmmu/default.mak  CONFIG_LIT_SOC=y
target/lit/Kconfig
target/lit/meson.build
target/lit/cpu-param.h                   4 KiB pages, 40-bit target addresses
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

The CPU object stores the hart number and a view of the board instance it
belongs to. Since M0a the cycle snapshot and the 16 KiB fetch window live
inside each `M`; calls for one `M` must be serialized, while separate `M` and
`LitSoc` instances are supported (`group_check`, `vm_check`, and
`soc_ram_probe` exercise two instances). Only the standalone `lit_ooo` module
remains process-wide state. The CPU object is a view of one vCPU, not a copy
of the register file.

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
the machine maps the model's active board RAM (`lit_soc_ram`,
`lit_soc_ram_size`; the QEMU-owned 8 GiB fixed UMA) with
`memory_region_init_ram_ptr`; monitor and `info mtree` views then agree with
the model.

`-kernel` accepts either an ELF64 AArch64 `ET_EXEC` demo or a raw arm64 Linux
`Image`. ELF images use `lit_soc_load_elf`/`lit_soc_boot`; a raw Image is
loaded at `0x4000_0000 + 2 MiB + text_offset`, the machine builds an FDT,
loads `-initrd` when supplied, boots with `lit_soc_boot_linux`, and passes the
DTB in x0. The machine creates eight QEMU `virtio-mmio` transports at
`0x2_0001_0000`; the LIT external-bus hook forwards unclaimed MMIO into
QEMU's address space; virtio IRQs drive GICv3 SPIs 32..39 and the legacy GICv2 PPIs 16..23 on vCPU 0. The generated DTB lists all 128 CPUs and describes the GICv3 distributor/redistributor with `arm,gic-v3`; each redistributor reports its affinity and processor number in `GICR_TYPER`, so an Image uses the SPI path and can start secondaries through PSCI. Use QEMU's normal
`-device virtio-blk-device,drive=...`, `virtio-net-device`, and so on.
A 1 ms realtime timer drains the UART transmit ring through `serial_hd(0)`.
When the board finishes
(poweroff or no live hart remains), the timer requests a QEMU shutdown with the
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
| Q0. CPU contract | done, M0a-updated | vCPU reset/start/stop, per-M split cycle, checks |
| Q1. Minimal target | done; current tree passes | one QEMU vCPU, 127 parked, boot `hello.elf` |
| Q2. 128 vCPUs | done; current tree passes | MTTCG, 128-way barrier, hart 1 SMP transcript |
| Q3. Devices | next | monitor introspection, QEMU device views |
| Q4. Maturity | future | performance, parallel windows, QEMU tests |

### Q0 — CPU contract (done)

- `m_vcpu_reset`, `m_vcpu_start`, `m_vcpu_stop`, `m_vcpu_running`, and
  `m_set_vcpu_id`/`m_get_vcpu_id` define the vCPU lifecycle and identity.
- `m_cycle_begin`, `m_cycle_step`, and `m_cycle_commit` expose the same
  graph transition (V and distance) as `m_step`.
- The per-M serialization rules above are part of the public header, not
  folklore.
- `group_check` exercises shared PC/group halt, all-lane issue, branches,
  and two simultaneously open M cycles; `vm_check` covers vCPU reset and
  split cycles.
- `LIT_SOC_DEVICE_WINDOW` makes the board map directly usable by a QEMU
  machine.
- `lit_soc_cycle_begin`, `lit_soc_cycle_step`, and `lit_soc_cycle_commit`
  expose the same split cycle at the board level, and the timer advances once
  per commit exactly as `lit_soc_run` does. A QEMU machine can drive harts
  through either layer; the tick rule is shared.

### Q1 — Minimal QEMU target (historical; Q2 supersedes)

The first port boots hart 0 at the ELF entry with harts 1..127 parked. One
QEMU vCPU runs one complete 128-hart cycle per translated instruction; no
barrier is needed yet. The record below was built and verified against
QEMU 10.0.2 before M0.3 moved the MMIO pages and changed `guest/crt0.S`;
it has not been rebuilt or re-run in the current tree.

```sh
qemu/build/qemu-system-lit \
    -M lit-soc \
    -kernel build/guest/hello.elf \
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
0–0xFFFFF. In Q1, `-smp` above 1 was rejected (Q2 pins 128); the QEMU
machine binds a QEMU-owned 8 GiB fixed-UMA region and `-m` is fixed at 8 GiB;
value, even though the library seam now exists. QEMU-owned RAM is M0.4.

Acceptance items in the earlier record:

- QEMU loads `build/guest/hello.elf`;
- the console transcript matches the native `elf_demo`;
- `graph: v 1 -> 0` is observable through `info registers`;
- poweroff ends the QEMU run cleanly.

### Q2 — 128 vCPUs (done; current tree passes)

The transcript, exit status, and stress counts in this section are the
earlier record; they were re-run after M0.3 moved the MMIO board map
and changed `guest/crt0.S`, so they are not current acceptance.

The pre-M0a machine creates 128 vCPUs, one per hart, under
`TARGET_SUPPORTS_MTTCG=y`. M0a redefines the QEMU vCPU's payload as one
128-lane robot-group `M`; that rewrite is M0c and is implemented in the current tree (see the status block). The machine class pins `min_cpus = max_cpus =
default_cpus = 128`, so omitting `-smp` gives 128 and any other value is
rejected before the guest starts:

```text
qemu-system-lit: Invalid SMP CPUs 2. The min CPUs supported by machine 'lit-soc' is 128
```

The run is the Q1 command unchanged:

```sh
qemu/build/qemu-system-lit \
    -M lit-soc \
    -kernel build/guest/hello.elf \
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
it wakes it. A hart halted at the boundary is out of the A64 issue window;
the global graph commit still writes its V and the live harts do not wait.

The second acceptance guest is `guest/broadcast.c`, built by the same
`guest/build.sh`. It exercises the automatic issue port with all 128 harts:

```sh
qemu/build/qemu-system-lit \
    -M lit-soc -smp 128 \
    -kernel build/guest/broadcast.elf \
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

- one machine cycle is open at a time in the current bridge; vCPU helpers
  serialize on the machine lock around the model's register file and 16 KiB
  fetch window. The V snapshot is per `M` (`m->cycle`), not process-wide
  static state;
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

Stress validation (earlier record, not repeated in this session): before the
poweroff fixes, 150 sequential hello boots plus 64 concurrent hello boots
all produced the transcript above and status 13. After the fixes, 30
sequential broadcast boots and 100 sequential hello boots all exited with
status 13. The monitor cannot enumerate 128 CPUs with
`info cpus` because the out-of-tree `lit` target is not in QAPI's
`SysEmuTarget` enum; use host thread counts, `info registers`, and `info
mtree` instead.

Acceptance items in the earlier record:

- the same transcript and graph state as Q1;
- starting hart 1 through MMIO works;
- different vCPU scheduling does not change V or the distance;
- a hart halted at the boundary leaves the A64 issue window (the global
  graph commit still writes its V) and does not deadlock the barrier;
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

Performance work may add per-lane-group fetch windows and a parallel safe
cycle at the 128-vCPU layer. Migration and savevm remain unsupported until
the QEMU bridge can hand off its board and device state; the library's
`M`/`LitSoc` state is instance-owned, with only the standalone `lit_ooo`
module process-wide. EL0/EL1, the 4 KiB stage-1 MMU, PSCI, the DTB builder,
the 16550 console, QEMU VirtIO forwarding, GICv3, and the FP/SIMD/BF16
compatibility subset are implemented and gated. Full AdvSIMD and the wider
virtio device family remain; a stock Linux boot has not been verified in
this tree. The product test kernel is custom-built
and run on the target hardware, not in this repository's checks.

## 6. Limits to state honestly

- QEMU mainline is unlikely to accept a 128-vCPU instruction-lockstep target
  with a C-model MMU. Maintain a branch and keep the C model authoritative.
- A barrier per instruction is expensive. Correctness comes first; do not
  silently weaken the cycle definition for speed.
- QEMU is one host. The native `lit_soc_*` runner remains the reference for
  exit codes, exact tick counts, and regression transcripts.
- QEMU's process exit status is 8 bits. A guest that asks for `0x600D` yields
  status 13; only the native runner carries the full code.
- The CPU has EL0/EL1, a 4 KiB stage-1 MMU, the architected timer, banked
  GICv2, GICv3, PSCI, `CAS`/`LL-SC`, a Linux register mode, and an
  FP/SIMD/BF16 compatibility subset. It still lacks full AdvSIMD and a
  verified stock Linux boot.
- Calls for one `M` must be serialized, but separate `M`/`LitSoc` instances
  are supported; only the standalone `lit_ooo` module is process-wide.
  Multiple QEMU machines are out of scope for the first port because the
  bridge owns one board.

## 7. Non-goals

- a PCI, virtio, or MMIO "LIT lane accelerator";
- graph registers behind a device or a mode switch;
- an out-of-tree QEMU plugin pretending to be a CPU;
- calling the 16 KiB window a Harvard split;
- Linux or a stock distro image in the first QEMU port.
