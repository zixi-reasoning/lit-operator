# CLAUDE.md

This repository is **Linux LIT**: the LIT Operator project.

## What it is

A Python-facing compute backend. One CPython extension `.so` owns the
machine; Python only feeds it.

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

## Whole program (the main path)

The ABI's only compute is lit; Python is the glue. The boot nanny does
not feed the QEMU process: QEMU host code is not the guest. It starts a
paused QEMU whose guest RAM is a shared-memory file and feeds only the
frozen guest space: RAM + BIOS/ROM + the lit operator device in one
compact ring machine; mapping records (guest/rom/lit-operator/clock)
stay on the result. The guest is sized to the machine: `MemTotal - 3
GiB` (`lit.guest=NG` overrides), and QEMU gets one vCPU per physical
core. The ring is forward (slot i reads slot i-1), so the boot tick is
an in-place backward walk over the guest image itself: one uint64
array, no snapshot, no src/gain/weight tables. `ring_tick` computes
`d = Σ popcount(old & ~next)` — the binary strict less, never `<=`.
lit is wired into the guest hub from the ABI physical side as an
operator device: a 64 KiB window at `0xFEBF0000` (kind `device`,
`lit-operator`), appended after RAM+BIOS/ROM; it is frozen like every
other mapping and never written back. The only writable virtual device
is `LITFS9.img`, a **raw sparse ext4 file** attached as virtio with
`format=raw`; QEMU's block layer does normal writes. There is no qcow2
layer anywhere and no second system on the physical disk. The init
never rewrites the whole guest space or the whole virtual disk.

QEMU is a cyber hub: memory, devices, ABI.

```text
【物化后的 guest 把所有物理&虚拟设备 mapping 冻结扭结】
     -> lit 在每个石英步上
lit石英 = ABI石英(【物化后的 guest（一定是冻结）】)   -kvm / -tcg
     -> 【lit 再回写到虚拟磁盘块里面】
```

`lit.operator` still accepts an ELF path or a live PID for debugging;
the live-PID path feeds the whole process and is not the boot path. The
program is not decoded.

Discrete lattice well-ordering (strict-less knot):

```text
|D| < 65        (64 bit positions + the final halt tick; +1 worst)
```

This is the natural-number guarantee when every tick only turns bits
off. The ring placeholder is a rotation, not a strict-less knot: its d
can stay constant forever (measured d0 = d64 = 8,689,468 on 4 MiB
random RAM+BIOS; 298,527 on zero RAM+BIOS). `|D| < 65` does not apply to
the ring; the bound needs the strict-less guest knot.

## Build, install, run

```sh
./linuxLIT/build.sh              # rootfs + install initramfs
sudo ./linuxLIT/install-grub.sh  # GRUB: "Install LIT (erase this disk)"
# reboot, pick the entry, type ERASE; the installer writes LIT to the
# whole disk and reboots into it.  After that the disk has no Fedora,
# no busybox, no qcow2: one ESP and one ext4 LIT root.
```

## Linux LIT installed machine

The installed disk has exactly two partitions:

```text
p1   1 GiB vfat   LITEFI   -> /boot/efi   (GRUB EFI, BOOTX64.EFI)
p2   the rest     ext4     -> /           (LIT rootfs)
     /boot/vmlinuz-$kver
     /boot/linuxlit-$kver.img     (boot initramfs, made at install time)
     /var/lit/LITFS9.img          (raw sparse ext4, the one virtio disk)
```

The final GRUB menu has one entry, `Run LIT`:

```text
linux /boot/vmlinuz-$kver root=PARTUUID=... ro \
      console=tty0 loglevel=7 sysrq=0 init=/init
initrd /boot/linuxlit-$kver.img
```

The boot initramfs is generated by the installer from the installed
rootfs (`cpio | zstd`), so disk and initramfs are the same bits by
construction; there is no separate image to drift.

`/init` is a Miniconda CPython script and PID 1 (the lit machine itself
is the C extension). Three stages in one file:

- **install**: kernel line `lit.install=DEV` -> `install.py` partitions
  the whole disk, copies the rootfs, generates the boot initramfs,
  creates `/var/lit/LITFS9.img`, installs GRUB (`--removable` plus an
  efibootmgr `Linux LIT` entry), writes the one-entry grub.cfg, reboots.
  One `ERASE` confirmation is required before any write.
- **early** (boot initramfs): `root=PARTUUID=...` -> load nvme, mount
  the root, move /proc /sys /dev /run /tmp over, chroot, exec the
  installed `/init` with `LIT_ROOTED=1`.
- **system** (disk root): mount the hardware tree, load modules, start
  a paused QEMU (`-S`; TCG never executes), feed only the frozen guest
  space to lit forever.

Boot input is not read. `/init` ignores SIGINT/SIGQUIT/SIGTSTP/SIGHUP/
SIGTERM, QEMU runs in its own session with stdin closed, and the kernel
line carries `sysrq=0`: a key pressed at boot cannot leave the nanny.

`/lit` is the root command: the Miniconda interpreter itself (script,
`-c`, `-m`, stdin, REPL) with `/opt/lit` on `PYTHONPATH`, interactive
sessions pre-import `lit`. The file is the interpreter; only its data
path runs through the parallel LIT machine.

The only writable virtual device is `/var/lit/LITFS9.img`: raw sparse
ext4 (at most 256G, sized to the disk), attached as virtio with
`format=raw`. QEMU's block layer writes the file directly; the guest
RAM/ROM/device mappings stay frozen and are fed read-only.

The installer image (`build/linuxlit-install-$kver.img`) carries the
whole rootfs plus the kernel, `install.py`, parted/mkfs/rsync/cpio/
zstd/grub2 tools. It runs from RAM only; nothing of the old system is
read. The installed machine keeps the source tree at `/opt/lit/repo`.

Observed 2026-11-24 (paused QEMU, guest-only, 512 MiB RAM at the time):
67,149,824 words, 4 mappings (guest, rom, lit-operator, clock), d0 =
last_d = 298,563 (ring), ~1.2 s/pass, stable. QEMU host code is never
fed; QEMU uses no CPU. The ring d is dominated by BIOS/ROM + the
operator window, so zero RAM does not raise it. 2026-11-25: `ring_tick`
matches the snapshot reference at every block size and L=16; a 256 MiB
image (33,595,392 words) ticks in ~0.15 s. The default guest on this
29 GiB machine is 26 GiB (3.49G words).

```sh
./linuxLIT/build.sh             # rootfs + install initramfs
./linuxLIT/boot-test.sh         # QEMU install smoke on a scratch disk
sudo ./linuxLIT/install-grub.sh # GRUB entry on the current Fedora
sudo ./linuxLIT/run.sh          # chroot into the same rootfs
```

Why not start from a distro: the point is the LIT operator
interpreter's wall clock — cross-platform bytecode plus a parallel
compute backend — not the OS. Installing an OS is basic skill.

## Layout

| path | role |
|---|---|
| `lit/_lit.c` | C machine: VF table, reconnect, Hamming, L mask, clusters, LIT bytecode VM, forward in-place `ring_tick` |
| `lit/__init__.py` | Python API: `litmachine`, `step`, `run`, bytecode assembler, `execute`; one `LitMachine` with a uint64 symbol |
| `lit/ingest.py` | CPython 16-bit code units -> LIT variables, shift graph |
| `lit/program.py` | ELF / live-PID debug feed; `feed_guest` freezes the compact guest space (RAM+ROM) and never writes it |
| `lit/_operator.py` | `lit.operator`: the brainless entry for bytecode, ELF, and live PIDs |
| `linuxLIT/init` | PID 1: installer stage, early switch-root, system nanny |
| `linuxLIT/install.py` | whole-disk installer: GPT, ext4, rootfs, GRUB, reboot |
| `linuxLIT/build.sh` | rootfs + install initramfs |
| `linuxLIT/install-grub.sh` | adds `Install LIT (erase this disk)` to the current GRUB |
| `linuxLIT/boot-test.sh` | QEMU installer smoke test on a scratch disk |
| `linuxLIT/run.sh` | chroot into the rootfs and run the demo |
| `linuxLIT/lit` | the `/lit` root command: Miniconda Python wired to the LIT backend |
| `litfs/` | `LITFS9.img`: raw sparse ext4, the dev template virtual disk; the installed machine creates `/var/lit/LITFS9.img` itself |
| `live/` | ISO images kept for recovery; `install-grub.sh` does not touch them |
| `DESIGN.md` | the Linux LIT design document |

## Invariants

- The `.so` owns the machine; Python only feeds it.
- VF struct + reconnect + Hamming are the product; everything else is
  plumbing.
- Python bytecode: one 16-bit code unit is one LIT variable, broadcast
  over 1024 lanes; no width choice, no packing, no classification.
- Whole program: the boot path feeds only the frozen guest space (guest
  RAM shared memory + BIOS/ROM + the lit operator device) into one
  64-bit ring machine, read-only; QEMU host code is never part of the
  image. No guest instruction decoding, no AST classifier, no second
  compute engine. `lit.operator(pid)` is a debug whole-process path,
  not the boot path.
- The boot ring is forward and in place: one uint64 array is the guest
  image, `next[i] = V[i-1]`, `d = Σ popcount(V[i] & ~next[i])` — the
  binary strict less, never `<=`. No snapshot array and no
  src/gain/weight tables on this path. Guest RAM is `MemTotal - 3 GiB`
  (`lit.guest=NG` overrides) and `-smp` is the physical core count.
- The installed disk is LIT only: one 1 GiB vfat ESP with GRUB and one
  ext4 root with the LIT rootfs, kernel and boot initramfs. No Fedora,
  no distribution, no package manager, no busybox, no second system.
- Storage: exactly one writable virtual device, `/var/lit/LITFS9.img`,
  a raw sparse ext4 file attached as virtio `format=raw`; no qcow2,
  no image metadata layer, no host filesystem bind. Guest RAM/ROM/
  device mappings are frozen; the init never rewrites the whole guest
  space or the whole virtual disk.
- Installation runs once, from RAM, from the install initramfs
  (`lit.install=DEV`), with a typed `ERASE` confirmation; it writes the
  whole disk and reboots. The boot initramfs is generated from the
  installed rootfs, so there is no second image to keep in sync.
- Boot input is locked: `/init` ignores SIGINT/SIGQUIT/SIGTSTP/SIGHUP/
  SIGTERM, QEMU has no controlling tty and stdin is closed, and the
  kernel line carries `sysrq=0`. A key at boot cannot leave the nanny.
- Discrete lattice: for a strict-less knot, `|D| < 65` (64 bit positions
  + the final halt tick; +1 worst). The ring placeholder is a rotation,
  not a strict-less knot, so its d can stay constant; do not claim the
  bound for the ring.
- QEMU is the paused memory/device/ABI/clock shell, not a second compute
  engine. `-S` stops the CPU before the first guest instruction; TCG
  never translates or executes. Its guest memory is materialized; lit
  is the only compute. No KVM required.
- The final GRUB menu is one entry, `Run LIT`, default 0, 3 s timeout;
  the installer writes it. The current Fedora's GRUB only carries an
  additional install entry; its look is not managed by this project.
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
