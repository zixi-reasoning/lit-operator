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
stay on the result. lit is wired into the guest hub from the ABI
physical side as an operator device: a 64 KiB window at `0xFEBF0000`
(kind `device`, `lit-operator`), appended after RAM+BIOS/ROM; it is
frozen like every other mapping and never written back. The guest space
is frozen and read-only. The only writable virtual device is
`LITFS9qcow`, attached as a virtio block disk; QEMU's block layer does
normal cluster writes. The init never rewrites the whole guest space or
the whole disk. QEMU is a cyber hub: memory, devices, ABI.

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

This is the natural-number guarantee when every tick only turns bits off.
The ring placeholder is a rotation, not a strict-less knot: its d can
stay constant forever (measured d0 = d64 = 8,689,468 on 4 MiB random
RAM+BIOS; 298,527 on zero RAM+BIOS). `|D| < 65` does not apply to the
ring; the bound needs the strict-less guest knot.

Observed 2026-11-24 (45 s cold-boot smoke, paused QEMU, guest-only):
67,141,632 words (512 MiB RAM + 256 KiB BIOS), 3 mappings,
d0 = last_d = 298,527 (ring), ~1.3 s/pass; QEMU host code not fed; QEMU
used no CPU.

## Build and run

```sh
python3 setup.py build_ext --inplace
python3 demo.py
```

## Linux LIT boot ABI

GRUB loads the host kernel plus `build/linuxlit-$kver.img`. There is no
busybox, no dnf5, no distribution. `/init` is a Python script (the
nanny): mount proc/sys/dev/run, decompress-time-loaded device modules via
`finit_module`, then start a **paused** QEMU whose guest RAM is a shared
memory file:

```text
qemu-system-x86_64 -machine q35,memory-backend=pc.ram \
  -object memory-backend-file,id=pc.ram,size=536870912,\
mem-path=/dev/shm/lit-guest,share=on \
  -cpu max -accel tcg -S -smp 4 -m 512 \
  -display none -nodefaults -nic none
```

`/lit` is the root command of the machine: the Miniconda interpreter
itself (script, `-c`, `-m`, stdin, REPL) with `/opt/lit` on
`PYTHONPATH`, and interactive sessions pre-import `lit`. It is not a
separate evaluator — the file is the interpreter; only its data path
runs through the parallel LIT machine. Anyone can run it and the LIT
backend is always reachable.

```text
qemu-system-x86_64 -machine q35,memory-backend=pc.ram \
  -object memory-backend-file,id=pc.ram,size=536870912,\
mem-path=/dev/shm/lit-guest,share=on \
  -cpu max -accel tcg -S -smp 4 -m 512 \
  -display none -nodefaults -nic none
```

`-S` stops the CPU before the first guest instruction: TCG never
translates or executes, so it cannot consume CPU or insert its own time.
QEMU is only the memory/device/ABI/clock shell. `/init` feeds the guest
RAM file + BIOS/ROM (not QEMU host code) with `feed_guest` read-only in a
forever loop; lit is the only compute. Every boot presents exactly one
virtual disk: `LITFS9qcow` (virtio, qcow2), and nothing else of the host;
all other guest mappings stay frozen. `lit.mode=disk|operator` only
labels the GRUB entry, not the storage view. The kernel/rootfs are only
the nanny.
`libvirt-python` is installed as an optional control plane for QEMU
systems; the boot loop starts QEMU directly.

The GRUB menu is installed by `install-grub.sh`: the stock plain
black/white GRUB look, only the resolution changed to 1920x1080, English
two levels — `Run LIT`, and `LIT System Selector` with `Install
from live medium` (loopback of `live/*.iso`, path translated to GRUB's
filesystem view) and `Boot
existing virtual disk (LITFS9qcow)`. No background image and no theme file. The
old `LIT SoC` menu is retired. `9qcow/LITFS9qcow` is created at make
time: 256G qcow2, 196K on disk. It is never copied into the initramfs
(no qcow data in the boot image). At boot `/init` mounts the host
subvolume just long enough to bind this one file at
`/run/lit/LITFS9qcow`, then lazily detaches the whole host tree; only
that single file stays reachable. `/dev` is then replaced by a minimal
static tree (null/zero/full/random/urandom/tty/console, no block
devices), and every capability except `CAP_DAC_OVERRIDE` is dropped.
Both menu entries (`Run LIT` and `Boot existing virtual disk`) pass the
disk args, so the LIT machine's storage view is exactly the one qcow on
every boot; the host's 1T disk is not reachable by path, node, or
capability.

Observed 2026-11-24 (current image, e2e cold boot with a host-disk
simulation): 339 MB image; the nanny binds the single qcow, seals /dev,
drops caps, starts the paused QEMU and feeds 67,149,824 words (512 MiB
RAM + 256 KiB BIOS + 64 KiB lit operator device), 4 mappings (guest,
rom, lit-operator, clock), d0 = last_d = 298,563, ~1.2 s/pass, stable;
QEMU host code was never part of the image. The older 67,141,632-word /
3-mapping / d0 = 298,527 boot used the now-retired initramfs fallback
qcow.

```sh
./linuxLIT/build.sh             # rootfs + boot initramfs
./linuxLIT/boot-test.sh         # QEMU cold boot (serial)
sudo ./linuxLIT/install-grub.sh # /boot image + GRUB 'Linux LIT'
sudo ./linuxLIT/run.sh          # chroot into the same rootfs
```

Why not start from a distro: the point is the LIT operator
interpreter's wall clock — cross-platform bytecode plus a parallel
compute backend — not the OS. Installing an OS is basic skill.

## Layout

| path | role |
|---|---|
| `lit/_lit.c` | C machine: VF table, reconnect, Hamming, L mask, clusters, LIT bytecode VM |
| `lit/__init__.py` | Python API: `litmachine`, `step`, `run`, bytecode assembler, `execute`; one `LitMachine` with a uint64 symbol |
| `lit/ingest.py` | CPython 16-bit code units -> LIT variables, shift graph |
| `lit/program.py` | ELF / live-PID debug feed; `feed_guest` freezes the compact guest space (RAM+ROM) and never writes it |
| `lit/_operator.py` | `lit.operator`: the brainless entry for bytecode, ELF, and live PIDs |
| `demo.py` | self-proving demo; every claim has an assertion |
| `live/` | installer ISOs; `install-grub.sh` scans them and translates each path to GRUB's filesystem view for loopback |
| `9qcow/` | `LITFS9qcow`: 256G qcow2, the only writable virtual disk; created by `build.sh` |
| `linuxLIT/` | rootfs + boot initramfs + `init` + `/lit` + GRUB/chroot/boot-test scripts |
| `linuxLIT/lit` | the `/lit` root command: Miniconda Python wired to the LIT backend |
| `linuxLIT/install-grub.sh` | default black/white GRUB at 1920x1080, English two-level menu |
| `DESIGN.md` | the Linux LIT design document |
| `bin/lit` | `lit program.py` wrapper (also `python3 -m lit`) |

## Invariants

- The `.so` owns the machine; Python only feeds it.
- VF struct + reconnect + Hamming are the product; everything else is
  plumbing.
- Python bytecode: one 16-bit code unit is one LIT variable, broadcast
  over 1024 lanes; no width choice, no packing, no classification.
- Whole program: the boot path feeds only the frozen guest space (guest
  RAM shared memory + BIOS/ROM) into one 64-bit ring machine, read-only;
  QEMU host code is never part of the image. No guest instruction
  decoding, no AST classifier, no second compute engine.
  `lit.operator(pid)` is a debug whole-process path, not the boot path.
- Only `9qcow/LITFS9qcow` is virtual and writable: a 256G qcow2 attached
  as a virtio block disk; QEMU's block layer does normal cluster writes.
  The guest RAM/ROM/physical-device mappings are frozen; the init never
  rewrites the whole guest space or the whole disk. The LIT machine sees
  exactly that one file and nothing else of the host: the host
  subvolume is bound to the single qcow file and then detached, `/dev`
  is a minimal static tree with no host block devices, and capabilities
  are dropped to `CAP_DAC_OVERRIDE`. No qcow copy is baked into the
  boot image.
- Discrete lattice: for a strict-less knot, `|D| < 65` (64 bit positions
  + the final halt tick; +1 worst). The ring placeholder is a rotation,
  not a strict-less knot, so its d can stay constant; do not claim the
  bound for the ring.
- QEMU is the paused memory/device/ABI/clock shell, not a second compute
  engine. `-S` stops the CPU before the first guest instruction; TCG
  never translates or executes. Its guest memory is materialized; lit is
  the only compute. No KVM required. No distribution, no systemd, no
  busybox, no package manager.
- The GRUB menu is the stock default black/white GRUB at 1920x1080,
  English two-level: `Run LIT` / `LIT System Selector`; no
  background image and no theme file. The old `LIT SoC` menu is retired
  by `install-grub.sh`.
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
