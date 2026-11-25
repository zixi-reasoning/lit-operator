# CLAUDE.md

This repository is **Lit**: the LIT Operator project.

## What it is

A Python-facing compute backend. One CPython extension `.so` owns the
machine; Python only feeds it.

Two idiots: the CPU executes the low-level bytecode; LIT executes the
high-level Python bytecode.  The CPU drives the Linux kernel (the first
operator layer), and the only userland above it is `/init` + `/lit`
(the second idiot), with QEMU as the guest's machine.  LIT runs Python's
whole-object bytecode in <=65 strict-less steps; `lit flat` gives the
64x apply (`F^64`).  Not Apple-exclusive: any x86 Linux kernel, upstream
or `KERNEL_SRC`, plus the LIT userland; the operation level is Apple
(KISS, one dumb interface), not the hardware.

Do not change Linus's kernel: Linux dispatches one userland program to
all physical devices and squeezes the hardware; that part is done and is
not ours to compete with.  LIT is the algebraic processor on top: VF
graph, strict-less Hamming, <=65 steps, lit flat's F^64 64x apply.  The
product is the algebraic structure on the CPU: 1+1>3, 1+1>NVIDIA, with
wall-clock absolute time as the only judge.  The CPU is not dumb -- it
is the Turing machine, and the GPU also goes through the CPU; a faster
GPU cannot save a CPU that cannot keep up.

The LIT's algebraic structure is ticked by the physical host clock (the
crystal/quartz, `CLOCK_MONOTONIC` via `_clock_word`), not by QEMU's
internal timer.  QEMU is the guest's machine; in feed mode it is paused
(`-S`) and the host ticks the guest RAM in place.  The CPU is the
motherboard scheduler; a CUDA GPU is an add-on; CPU+GPU can be 1+1>bigger,
but a downclocked CPU makes the whole motherboard -- and the absolute
wall-clock -- fall behind.

- **VF state**: `V` and the wiring (`src`, `gain`, `weight`) live in the
  same table.
- **One tick**: snapshot `old[i] = V[i]` -> `V'[i] = old[src[i]] * gain[i]`
  -> `d = Σ weight[i] * popcount(old[i] & ~V'[i])` -> commit `V = V'`.
  Only the bits that turn OFF count (the strict-less reduction); a
  self-edge or an increase contributes zero and is the natural halt.
- **Reconnect**: writing `src`/`gain` takes effect on the next tick; the
  write itself does not commit.
- **Broadcast**: the same F runs over every cluster (OpenMP cluster loop).
- **L**: the symbol width, shared by the whole VF graph; F and Hamming
  mask to `2^L`.  One symbol is one uint64, `1 <= L <= 64`.  The slot
  count `n` is a separate dimension (32 product slots).

## The operator is brainless

CPython compiles everything to bytecode; a code unit is uniformly 16
bits (3.11+ inline caches are 2-byte units too). One code unit is one
LIT variable: the opcode goes straight into V, the same VF graph runs
over every variable, and the whole stream is broadcast over **1024
lanes**. No packing, no width search.

```python
r = lit.operator(lambda x: x * 6)   # also fn.__code__ or co_code
r.words, r.state, r.distances       # 16-bit variables, 1024 clusters
```

There is no classifier, no supported subset, no CPython fallback, no
argument binding. Callable, code object and raw bytes are the same
entry. `litmachine(..., L=...)` is the one machine interface: one
uint64 symbol, `1 <= L <= 64`. Do not add a "which AST is supported"
brain back, and do not add a wide multi-word machine back.

## No frame-evaluation takeover

Frame evaluation is CPython's internal scheduling, not the ABI. The
final execution end has only the LIT machine as its one ABI; do not hook
`_PyInterpreterState_SetEvalFrameFunc`, do not install a mini-evaluator,
and do not add `takeover`/`release`/`takeover_stats`/`eval`. The
delivered interface was rolled back on 2026-11-24 as superfluous.

## System disk and QEMU

The installed disk has three territories; only the last is visible to the
guest:

```text
p1   1 GiB vfat   LITEFI     ESP / GRUB
p2   fixed ext4   LITROOT    LIT rootfs, upstream kernel, guest image
p3   rest   raw   LITGUEST   the one whole disk exposed to QEMU
```

QEMU receives LITGUEST as an AHCI/SATA whole disk (`/dev/litguest` in the
sealed `/dev`); a guest installer sees one blank disk and can partition it
freely.  P1/P2 are never attached.  The root-exposure file (default off)
additionally attaches LITROOT read-only as a second SATA disk and appends
the lit-operator window to the feed; without that file the operator is
invisible.

The kernel is built from upstream Linux (`KERNEL_REF=stable` for the
latest stable, `KERNEL_REF=master` for Linus's nightly, or `KERNEL_SRC`
for an existing tree).  No distro kernel, config, or patch is copied; the
build host's distro supplies the toolchain only.  `build.sh` writes the
upstream version to `build/kver`; `mkiso.sh`/`mkdisk.sh`/`stub.sh` use it.

The rootfs is the minimal LIT userland: Miniconda CPython, QEMU, the lit
extension; no busybox, no distribution, no init system.  The guest runs on
KVM with `-cpu host` and all logical CPUs when `/dev/kvm` exists (TCG
`-cpu max` otherwise); the whole physical CPU feature set is passed
through, not a cut-down model.  `Run LIT` defaults to guest run.
`lit.feed=1` is the LIT feed mode: QEMU is paused with `-S` and
`feed_guest` ticks the guest RAM mapping in place — the state stays in
memory, a guest of G bytes costs G, not 2G; `d` is the strict-less
Hamming.  `lit.feed.compact=1` keeps the old RAM+BIOS/ROM+operator
compact window for comparison.  Root exposure is the P2 read-only SATA
disk, not a copied window.

`Run LIT (feed)` passes `lit.feed.panel=1`; `init` runs `htop` (or `top`)
as a console child while the feed runs, and `lit.htop(fn)` runs the
operator under the same tool.  There is no custom Python UI: Python is
the dumb execution port, htop is the screen.  There is no guest instruction decoding, no AST classifier, and
no second compute engine.

The ring is forward and in place: one uint64 array, `next[i] = V[i-1]`,
`d = Σ popcount(old & ~next)` — the binary strict less, never `<=`.  The
ring is a rotation, not a strict-less knot; `|D| < 65` does not apply to
it.  `lit.operator` still accepts an ELF path or a live PID for debugging;
the live-PID path feeds the whole process and is not the boot path.

## Build, install, run

```sh
./stub.sh                    # img/ -> upstream kernel -> install/live ISO
./stub.sh --flash /dev/diskN # ... and write the one-time install medium (asks FLASH)
./stub.sh --disk --flash /dev/diskN  # ... or a ready P1/P2/P3 system disk
./linuxLIT/build.sh          # upstream kernel + rootfs + install initramfs
./linuxLIT/mkiso.sh          # hybrid install+live ISO (dd to USB)
./linuxLIT/mkdisk.sh         # raw P1/P2/P3 system disk image
./linuxLIT/boot-test.sh      # QEMU installer smoke on a scratch disk
```

The stub is the mimetic front door: put the OS image you want in `img/`
(e.g. the Alpine virt ISO); `stub.sh` scans it, fetches the upstream Linux
source to `.linuxLIT/linux` (`KERNEL_REF=stable|master`, or `KERNEL_SRC=tree`),
builds the kernel and the LIT userland, and assembles the install/live ISO.
The USB is one-time install media: boot it on the host and the installer
writes P1/P2 to the host disk and P3 = the rest of that disk (1 TB or
800 TB, it does not matter).  `--disk` builds a ready P1/P2/P3 system disk
instead (a self-contained system on the USB itself; P3 sized by
`--system-size`, auto from the flash device).  The host's remaining space
is never baked into the install medium.
The build runs natively on Linux x86_64, or in a Linux x86_64 container
(Docker/Podman) on macOS/ARM; `linuxLIT/Containerfile` is the toolchain image.
The container is the toolchain only: the kernel is the first operator layer,
and the only userland is `/init` + `/lit` (the LIT ABI), with no distro.
On a container host `LIT_MARCH` defaults to `x86-64-v3`; use
`x86-64-v2` for the i3 floor, or run natively on the R9 for `-march=native`.
The macOS flash path is `diskutil unmountDisk` + `dd` to `/dev/rdiskN`.
`install-grub.sh` is a dev-only host-chroot shortcut guarded by `LIT_DEV=1`.

## Installed machine

```text
p1  1 GiB vfat  LITEFI     ESP / GRUB (BOOTX64.EFI)
p2  fixed ext4  LITROOT    /: LIT rootfs, /boot/vmlinuz-$kver,
                           /boot/linuxlit-$kver.img, /opt/lit/guest.img
p3  rest raw    LITGUEST   no host filesystem; QEMU's whole SATA disk
```

The final GRUB menu has `Run LIT` (default 0), `Run LIT (feed,
diagnostic)`, and, when the guest image is present, `Install guest OS in
QEMU`:

```text
linux /boot/vmlinuz-$kver root=PARTUUID=... ro console=tty0 \
      loglevel=7 sysrq=0 init=/init lit.guest.run=1
initrd /boot/linuxlit-$kver.img
```

The boot initramfs is generated from the installed rootfs; the installer
writes P1/P2/P3 and leaves P3 raw.  `/init` is PID 1 (Miniconda CPython);
the machine is the C extension.  Stages:

- **install**: `lit.install=DEV|auto` -> `install.py` enumerates whole
  disks, excludes the install medium/removable/mounted/too-small disks,
  asks for a numbered choice when needed, and requires the word `ERASE`.
  It writes P1/P2/P3, copies the rootfs, installs GRUB, records the EFI
  entry, and reboots.  `lit.test=1` skips only the USB-removal gate for
  QEMU.
- **early**: `root=PARTUUID=...` -> mount LITROOT, move the pseudo
  filesystems, pivot_root (chroot fallback), exec the installed `/init`.
- **system**: mount efivarfs, find LITGUEST/LITROOT, seal `/dev` to
  `/dev/litguest` (+ `/dev/litroot` only when exposed) and `/dev/kvm`,
  then run the guest (KVM/AHCI) or the explicit feed.

Boot input is not read by PID 1: signals are ignored, QEMU runs in its
own session, `sysrq=0`.  A key at boot cannot leave the nanny.

The 2026-11-24 paused-feed observation (512 MiB, 67,149,824 words, 4
mappings, d0 = last_d = 298,563, ~1.2 s/pass) and the 2026-11-25 ring
measurements are the compact-window feed history; the default is now
in-place guest RAM, and the default system mode is guest run.
`/lit` is the Miniconda interpreter with `/opt/lit` on `PYTHONPATH`;
the installed source tree lives at `/opt/lit/repo`.

```sh
./stub.sh                       # img/ -> upstream kernel -> install/live ISO
./linuxLIT/mkiso.sh             # hybrid install+live ISO (dd to USB)
./linuxLIT/mkdisk.sh            # raw P1/P2/P3 system disk image
./linuxLIT/run.sh               # chroot into the rootfs
```

Why upstream Linux, not a distro: the kernel comes from kernel.org or
torvalds/linux and is built with `linuxLIT/kernel.config`; the native host
or the Debian build container supplies only the toolchain (gcc/make, GRUB,
QEMU).  No distro kernel, config, or patch is copied into the product.
The kernel is the first operator layer: the only userland above it is
`/init` + `/lit` (the LIT ABI), Miniconda CPython + QEMU + the LIT
extension, not a distribution.

## Layout

| path | role |
|---|---|
| `lit/_lit.c` | C machine: VF table, reconnect, Hamming, L mask, clusters, LIT bytecode VM, forward in-place `ring_tick` |
| `lit/__init__.py` | Python API: `litmachine`, `step`, `run`, bytecode assembler, `execute`; one `LitMachine` with a uint64 symbol |
| `lit/ingest.py` | CPython 16-bit code units -> LIT variables, shift graph |
| `lit/program.py` | ELF / live-PID debug feed; `feed_guest` ticks the guest RAM in place (compact window optional), `expose` gates the compact operator window |
| `lit/operator`/`lit` | the one universal entry: callable/code/bytes/ELF/PID; `ticks=0` walks at most L+1 (17 bytecode, 65 whole) and halts at d=0 |
| `lit/_operator.py` | `lit.operator`: the brainless entry for bytecode, ELF, and live PIDs |
| `linuxLIT/init` | PID 1: installer stage, early switch-root, system nanny; KVM/AHCI, root exposure, guest run/feed |
| `linuxLIT/install.py` | P1/P2/P3 installer: P3 raw LITGUEST, auto disk selection, ERASE, GRUB, EFI |
| `linuxLIT/build.sh` | upstream Linux source + rootfs + install initramfs; writes `build/kver` |
| `linuxLIT/kernel.config` | minimal upstream kernel fragment |
| `linuxLIT/Containerfile` | Debian linux/amd64 build toolchain for `stub.sh` on macOS/ARM; not the product |
| `linuxLIT/mkiso.sh` | hybrid install+live ISO |
| `linuxLIT/mkdisk.sh` | raw P1/P2/P3 system disk image |
| `linuxLIT/install-grub.sh` | dev-only host GRUB shortcut (`LIT_DEV=1`) |
| `linuxLIT/boot-test.sh` | QEMU installer smoke test on a scratch disk |
| `linuxLIT/run.sh` | chroot into the rootfs |
| `linuxLIT/lit` | the `/lit` root command: Miniconda Python wired to the LIT backend |
| `stub.sh` | `img/` -> upstream kernel + LIT userland -> install medium; native Linux x86_64 or Docker/Podman; `--flash`, `--disk`, `--system-size` |
| `img/` | user OS images; gitignored |
| `DESIGN.md` | the Lit design document |

## Invariants

- The `.so` owns the machine; Python only feeds it.
- VF struct + reconnect + Hamming are the product; everything else is
  plumbing.
- The kernel is the first operator layer: upstream Linux, no distro
  kernel and no distro userland; above it there is only `/init` + `/lit`
  (the LIT ABI) and QEMU for the guest.  The kernel is the cyber mapper,
  not a distribution, and it does not attach peripherals it does not
  need.  The build container (`linuxLIT/Containerfile`) is the toolchain
  only, never the product.
- lit flat: the machine wraps one VF graph into the six-item graph
  sequence `F^2, F^4, F^8, F^16, F^32, F^64` by the local recurrence
  `G_{i+1}=G_i∘G_i`; one tick applies the last item (F^64).  6 is the
  optimal operation; do not touch it.  6 is a static constant
  (`LIT_FLAT`); do not touch it.  This is function composition into a
  heap, not numeric power and not floating point.  The Python side and
  the system side do not change; `lit.operator` is still the one dumb
  interface.
- Python bytecode: one 16-bit code unit is one LIT variable, broadcast
  over 1024 lanes; no width choice, no packing, no classification.
- System disk: P1 ESP + P2 LITROOT + P3 LITGUEST; P3 is the only whole
  disk QEMU sees, via AHCI/SATA. P1/P2 are never attached; the root
  exposure file is the only way to attach P2 read-only and append the
  operator window. No guest instruction decoding, no AST classifier, no
  second compute engine.
- The feed ring is forward and in place: one uint64 array is the guest
  RAM mapping (or the compact RAM+BIOS/ROM window when
  `lit.feed.compact=1`), `next[i] = V[i-1]`,
  `d = Σ popcount(V[i] & ~next[i])` — the binary strict less, never
  `<=`. No snapshot array and no src/gain/weight tables on this path.
  Guest RAM is `MemTotal - 3 GiB` (`lit.guest=NG` overrides). Guest run
  uses KVM `-cpu host` and all logical CPUs; feed is `lit.feed=1`.
- Storage: exactly one writable guest device, the raw LITGUEST partition
  (`/dev/litguest`), attached to QEMU as a whole AHCI/SATA disk; no
  qcow2, no host filesystem bind, no LITFS9.img. In feed mode the
  in-place ring writes the guest RAM mapping itself; the compact
  RAM+BIOS/ROM+operator window is `lit.feed.compact=1`, and the root
  exposure file gates the P2 read-only SATA disk.
- Installation runs once, from RAM, from the install initramfs
  (`lit.install=DEV|auto`); it writes P1/P2/P3. The ISO install entries
  pass `lit.install.erase=1`: no keyboard, auto-erase, then power off so
  the medium can be removed (booting the installer again would erase the
  same disk). A manual `lit.install` still needs the typed `ERASE`. The
  boot initramfs is generated from the installed rootfs, so there is no
  second image to keep in sync.
- Boot input is not read by PID 1: `/init` ignores SIGINT/SIGQUIT/
  SIGTSTP/SIGHUP/SIGTERM, QEMU runs in its own session, and the kernel
  line carries `sysrq=0`. A key at boot cannot leave the nanny.
- Discrete lattice: for a strict-less knot, `|D| < 65` (64 bit positions
  + the final halt tick; +1 worst). The ring placeholder is a rotation,
  not a strict-less knot, so its d can stay constant; do not claim the
  bound for the ring.
- QEMU is the guest's machine: KVM `-cpu host`/all logical CPUs when
  `/dev/kvm` exists, TCG `-cpu max` otherwise. The feed mode (`-S`) is
  the LIT-only path; the default `Run LIT` runs the guest. In the safe
  default the host keeps the display: `console=tty0` + efifb at 8x8
  font, and QEMU renders the guest's text screen with
  `-display curses -device VGA` (the keyboard goes to the guest). With
  `lit.devices=all` the display group is passed instead: `x-vga=on`,
  `-display none`, and the host goes serial (`console=ttyS0`,
  `video=efifb:off`) so it never holds the GPU's display engine. No
  second compute engine, no guest instruction decoder.
- Physical devices: guest run passes the real machine. `/init` scans
  every PCI endpoint, keeps the disk controller's IOMMU group on the
  host and binds the rest to `vfio-pci`; QEMU attaches them as-is
  (`-device vfio-pci,host=...`), so the guest sees the real APU/GPU/NIC/
  USB, never models. The default is `lit.devices=safe`: every whole
  group that can be passed goes to the guest, but the display group
  stays on the host (an iGPU has no usable FLR and QEMU can stall in its
  reset). `lit.devices=all` opts into the display group too;
  `lit.devices=host` disables passthrough. The disk
  is the one seam: LITGUEST is the only
  whole disk QEMU sees; P1/P2 are never attached. The installed kernel
  line carries `amd_iommu=on intel_iommu=on iommu=pt`. Feed mode keeps
  the devices on the host (the htop panel owns the console);
  `lit.devices=host` opts out.
- The installed GRUB has `Run LIT` (default 0), `Run LIT (feed,
  diagnostic)`, and, when `/opt/lit/guest.img` exists, `Install guest OS
  in QEMU`. The ISO has install + live + feed entries; the current
  distro's GRUB only carries the dev-only install entry.
- The kernel is upstream Linux (`KERNEL_REF=stable|master`, or
  `KERNEL_SRC`), built by `build.sh`; no distro kernel/config is copied.
- Diagnostics use the system tool: `Run LIT (feed)` calls htop/top
  directly; no stdlib panel, no psutil, no extra daemon.
- The operator is the one interface: `lit.operator` (and `lit /path`)
  accepts callable/code/bytes/ELF/PID; `ticks=0` is the strict-less
  bound (≤17 bytecode, ≤65 whole program) and the machine halts at d=0.
  There is no per-program port; `lit /usr/bin/htop` is the same entry as
  a lambda.
- CPU-first democratization: the operator runs on the user's CPU and the
  memory they have; no CUDA/GPU/remote dependency. An i3 must see an
  effect. The first hardware gate is an i3-class machine, not the R9.
  Guest size follows `MemTotal`; the extension is built with
  `-march=native` on the target (cross-build with `LIT_MARCH=x86-64-v2`
  for the SSE4.2 floor or `x86-64-v3` for AVX2); the installer QEMU
  memory follows the host, not a hardcoded server. The kernel config
  carries both `KVM_AMD` and `KVM_INTEL`. 64x64/per-core/register
  scheduling is later constrained optimization, not a new mathematical
  core.
- No frame-evaluation takeover: CPython frame evaluation is the host's
  internal scheduling; lit is the final execution ABI. Do not install
  `_PyInterpreterState_SetEvalFrameFunc` or a mini-evaluator, and do not
  add `takeover`/`release`/`takeover_stats`/`eval` back.
- Unsupported ideas stay out of the build; the causal record is kept
  internally, not as a repository memo directory.

## Retired x86 LIT SoC

The previous QEMU/x86 LIT SoC project was removed on 2026-11-24 and its
archive was deleted at the user's request; only the assistant's causal
memory remains. Do not add an external memo directory back. The host
`/boot/lit-runtime-*.img` and the GRUB `LIT SoC` entry are retired by
`linuxLIT/install-grub.sh` when it runs.
