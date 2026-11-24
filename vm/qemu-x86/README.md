# QEMU x86 glue for LIT

This directory holds the small out-of-tree QEMU x86 glue. The QEMU source
tree stays external at `build/qemu-x86/` (v10.2.4, gitignored); do not copy
it into the repository.

## Build

```sh
./vm/qemu-x86/build.sh
```

`apply.sh` copies the original layer and the glue into the external QEMU
tree, then applies `lit-x86.patch` once with `git apply`. Re-running is
idempotent; a dirty or wrong-version tree fails loudly. `build.sh` then
configures (if needed) and runs ninja.

QEMU is built with `--disable-plugins` (required for hidden-cluster
exceptions), `--enable-opengl`, `--enable-virglrenderer`, `--enable-pa`,
`--enable-spice`, and `--enable-slirp` so the Ubuntu VM can use
`virtio-vga-gl` with host GPU rendering, HDA audio, SPICE clipboard/agent,
and user-mode networking. `-display egl-headless` is paired with VNC.
Host build packages on Fedora: `virglrenderer-devel`, `libepoxy-devel`,
`pulseaudio-libs-devel`, `spice-protocol`, `spice-server-devel`,
`libslirp-devel`, and `SDL2-devel`. SDL is enabled for the direct-boot
SDL/KMSDRM display; GTK stays disabled. VNC remains available for the
host-side VM script.
BIOS/keymaps are found via `-L build/qemu-x86/pc-bios`.

## Usage

`lit` is a CPU model, not a machine-specific accelerator. It can be passed
to a stock x86 machine:

```sh
qemu-system-x86_64 -M q35 -cpu lit,cluster-count=32 -m 8G ...
qemu-system-x86_64 -M q35 -cpu lit,linux-mode=on -smp 4 -m 4G ...
```

`-M lit-soc` is only a convenience machine on top of microvm: default CPU
type `lit`, default 4 vCPUs, default 8 GiB UMA. Both forms use the same
LIT CPU, TB hook, group port I/O, and group MMIO. `-M q35 -cpu lit` was
observed with `model=lit` CPUs, `cluster-count=8`, and `-smp 2`.

## Observed prototype (2026-11-24)

A real closed loop was observed with a 32-bit multiboot guest. The debug
probes and dev-only guest that produced this output have since been removed
from the product tree; the evidence is recorded in
[`memory/status.md`](../../memory/status.md), not shipped as a test.

```text
lit: cpu0 200 cycles, clusters=32, d=2, pc=100019, hidden_exc=0
lit: cpu0 cluster  0 rax=1043 rbx=9500
lit: cpu0 cluster  1 rax=1044 rbx=9500
...
lit: cpu0 cluster 31 rax=1062 rbx=9500
```

What ran:

- `-cpu lit` is a QOM subtype of the QEMU `max` CPU model.
- One guest-visible CPU; 32 cluster `X86CPU` states inside `LITX86CPU`.
- The exact prototype ran with `-accel tcg,one-insn-per-tb=on`; each TB
  was one guest instruction, executed once on the visible CPU and once on
  each hidden cluster CPU, then the LIT graph committed. The experimental
  Ubuntu VM script omits that option for throughput, so the graph commits
  once per TB.
- Each cluster has a real `CPUState`/`X86CPU` layout and its own TLB, so
  `env_cpu()`, `env_archcpu()`, and softmmu helpers are valid.
- The guest was a 32-bit multiboot kernel that stores to RAM and increments
  `%eax`. The probe gave every cluster a different initial `%eax`; after
  200 cycles the printed values differed by exactly the cluster index.
- `d=2` came from a one-hot ring in the shadow graph.
- `-cpu lit,cluster-count=8` was observed with 8 clusters.
- `-M lit-soc` was observed with 2 and 12 `model=lit` vCPUs (8 GiB default).
- `-M q35 -cpu lit` was observed with one and two `model=lit` CPUs;
  `cluster-count=8` and `linux-mode=on` both work on q35.
- Group port I/O produced one debugcon byte per group (67 bytes), not 32×.
- Group MMIO: APIC ID read, guest ICR write (IPI request), and IOAPIC
  IOREGSEL/IOWIN writes each happened exactly once, on `cpu 0`; no hidden
  cluster (`cpu 1001+`) repeated them.
- A hidden divide-by-zero test caught 1240 hidden `#DE` exceptions and let
  cluster 0 finish 200 cycles without crashing QEMU.
- `linux-mode=on` executed the whole vCPU (all clusters), not cluster 0
  alone.

**This is not a Linux boot.** The observed guest was a dev-only multiboot
kernel. Linux and the n-vCPU guest bring-up are intentionally **not**
attempted here; Linux is the user's call. MMIO device and APIC/IPI group
filtering are implemented and were observed separately.

## Files

```text
lit-x86.h           minimal TB-hook declarations
lit-x86-cpu.h/.c    LITX86CPU QOM subtype + cluster execution
lit-soc.c           lit-soc machine (microvm subtype)
lit-x86.patch       one unified patch for the QEMU core integration
apply.sh            copy glue + apply patch (idempotent)
build.sh            apply + configure + ninja qemu-system-x86_64
```

The patch is small and covers four things:

1. compile `lit_original.c` and `lit-x86-cpu.c` into the i386 target and
   `lit-soc.c` into `hw/i386`;
2. add a generic `CPUClass::lit_exec_tb` hook and route
   `cpu_tb_exec()` through it;
3. add `lit_owner`/`lit_cluster` to `CPUX86State` and group port I/O in the
   x86 helpers;
4. discard hidden-cluster exceptions before QEMU's triple-fault path, and
   make `x86_restore_state_to_opc` use `cpu_env(cs)` (hidden cluster
   `CPUState`s are not QOM objects).

## Known limitations

- `LITX86CPU` exposes `cluster-count` (tested with 8), `linux-mode`, and
  `group-exec` QOM properties. `linux-mode=on` uses the shadow graph.
  `group-exec=on` (default) executes all clusters; `group-exec=off` runs
  only cluster 0 and is required for scalar Linux, whose shared stack and
  kernel memory would otherwise be corrupted by 32 cluster copies.
- Firmware and guest are split by PC: `<1 MiB`, the OVMF DXE window
  (`0x00800000..0x00c00000`), OVMF PEI low RAM
  (`0x70000000..0x80000000`), and 32-bit pflash
  (`0xffc00000..0x100000000`) run on cluster 0 only; other guest code
  (including high-canonical Linux kernel text) is broadcast. This is a
  board-level gate retained for UEFI/GRUB use; the Ubuntu installer script
  itself uses SeaBIOS + direct `-kernel/-initrd`, so it bypasses this gate.
- The `lit-soc` machine subclasses microvm: default CPU type `lit`,
  default 4 LIT vCPUs, default 8 GiB UMA. `-smp N` changes the vCPU count.
  `info cpus` has shown 2 and 12 `model=lit` CPUs.
- Group port I/O is implemented: cluster 0 performs the transaction, hidden
  clusters replay `IN` or skip `OUT`. Group MMIO is implemented the same
  way in the cputlb slow path: cluster 0 performs the read/write, hidden
  clusters replay the read value or skip the write. This covers APIC/IPI
  and any MMIO device (serial, disk, IOAPIC, ...).
- Hidden interrupts are masked, hidden exceptions are caught with a
  per-cluster `sigsetjmp` and do not escape the vCPU. APIC state is shared
  with cluster 0; APIC MMIO/IPI requests are leader-only. Deep interrupt
  tests and a real Linux boot are still incomplete.
- Do not claim Linux, Ubuntu, or a desktop boot from this tree.
