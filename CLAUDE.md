# CLAUDE.md

This repository is **Lit**: the LIT Operator project.

## What it is

A C compute engine with a Python agent as the world's front door:
**no guest VM and no Python LIT interface**.  The LIT interface is
**C**: `lit/lit_core.h` is the engine API, `lit/lit_core.c` has no
CPython dependency, and `litc` is the C-only engine.  `litc` reads LIT
bytecode or a raw Python 16-bit code-unit stream (`litc --python`) and
runs the VF machine.  There is no CPython, no Python package, and no
Python glue.  The installed machine is a headless agent: one Linux
kernel (Ethernet, NICs, `ip=dhcp`), `/init` (C), `/lit` (C),
`/usr/bin/litc` (C), BusyBox (the one shell/toolbox), Dropbear (SSH),
and a Python world (`world.py`) that starts SSH and execs Hermes.
Hermes is the agent, not a LIT interface; its home is fresh
(`/root/.hermes`) and seeded with a gentle `SOUL.md`.  A Mac or other
host uses the box over Ethernet+SSH; the box has no monitor, and UTF-8
Chinese is input and rendered on the client.  There is no Python LIT
interface, no QEMU, no guest OS, no P3, and no second compute engine.

Two idiots: the CPU executes the low-level bytecode; LIT executes the
high-level bytecode.  The CPU drives the Linux kernel (the first
operator layer).  The core is C; Python code units are one input
stream, not a runtime.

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

The algebraic structure is ticked by the physical host clock
(`CLOCK_MONOTONIC` via `_clock_word`), not by an emulator's internal
timer.  The CPU is the motherboard scheduler; a CUDA GPU is an add-on;
CPU+GPU can be 1+1>bigger, but a downclocked CPU makes the whole
motherboard -- and the absolute wall-clock -- fall behind.

## The C interface

The interface is `lit/lit_core.h`: VF state, reconnect, strict-less
Hamming, the L mask, clusters, the six-item lit-flat sequence, and the
LIT bytecode VM.  `lit/lit_core.c` is the engine; it has no CPython
dependency and no facade logic.

```sh
litc [-n slots] [-k clusters] [-L bits] [file]      # LIT bytecode
litc --python [-k lanes] [-t ticks] codeunits.bin   # Python code units
lit bytecode ...                                    # C dispatcher -> litc
```

`litc --python` is the C ingest: one Python 16-bit code unit is one LIT
variable, `L=16`, wired as the shift graph (slot i reads i-1) and
broadcast over `lanes` clusters.  It computes the VF state and the
strict-less distances; it is not a CPython VM.  The raw code-unit
stream can be produced by any frontend; no CPython is involved.

The agent layer is Python (Hermes), not a LIT interface.  Hermes is a
general Python agent; it may call `/usr/bin/litc` when it wants LIT
computation, but the model API, the shell, and the agent's outputs are
the agent's, not LIT's.  The C engine still runs only LIT bytecode or
code-unit ingests; no Python LIT API exists.

`lit flat` is the six-item graph sequence `F^2, F^4, F^8, F^16, F^32,
F^64`; one tick applies the last item (F^64).  6 is the optimal
operation and a static constant (`LIT_FLAT`); do not touch it.

## Semantic honesty

The C engine runs LIT bytecode; `litc --python` ingests Python 16-bit
code units into the VF machine.  It does not implement CPython's opcode
semantics and does not produce the Python program's result; the output
is LIT's state and strict-less distances.  The 65-step bound is the
operator's strict-less lattice bound, not a universal Python execution
bound.  Running Python semantics without CPython would require a
CPython-compatible VM in C or a translator to LIT bytecode; this engine
is not that.  Keep semantic and performance claims falsifiable.

## Boot and disk

The installed disk has two territories:

```text
p1  1 GiB vfat  LITEFI    ESP / GRUB
p2  rest ext4   LITROOT   the LIT rootfs, kernel, and bytecode programs
```

There is no P3 and no guest disk.  `/init` is C and PID 1: it mounts the
pseudo filesystems, performs the early switch-root, and enters Python.
Install mode runs the Python installer (`install.py`) under C init;
system mode runs the Python world (`world.py`).  The kernel gets
Ethernet via `ip=dhcp` before any userland runs; the C init copies the
nameservers from `/proc/net/pnp` into `/etc/resolv.conf`.  The world
starts Dropbear on port 22, prints the DHCP address on the serial
console, then execs Hermes (`hermes --cli`).  The SSH login shell is
`/opt/lit/agent-shell`, which runs the same Hermes TUI; a plain shell is
`ssh -t root@<box> /bin/sh`.  Root's one-time SSH password is `lit`.
The box is headless: the serial console is the local screen, and the
Mac/terminal client supplies the IME, font, and UTF-8 rendering.  A
`lit.program` karg can instead boot the C engine directly:

```text
linux /boot/vmlinuz-$kver root=PARTUUID=... rw console=tty0 \
      loglevel=7 sysrq=0 init=/init
initrd /boot/linuxlit-$kver.img
```

- **install**: `lit.install=DEV|auto` -> `install.py` writes P1/P2.
  The install initramfs is generated from the installed rootfs; the ISO
  install entries pass `lit.install.erase=1`, power off after the write,
  and require USB removal.  A manual `lit.install` still needs `ERASE`.
- **early**: `root=PARTUUID=...` -> mount LITROOT, move the pseudo
  filesystems, pivot_root (chroot fallback), exec the installed `/init`.
- **system**: `/init` mounts `/proc`, `/sys`, `/dev` (devtmpfs), `/run`,
  `/tmp`; then execs the Python world (`world.py`).  Python drives the
  filesystem and can call the C engine (`/usr/bin/litc`) whenever it
  wants LIT computation.  There is no Python LIT interface, no sealed
  `/dev`, no QEMU nanny, no feed path.

The boot initramfs is generated from the installed rootfs, so there is
no second image to keep in sync.  The product menu has one entry,
`Run LIT`; there is no guest entry and no feed entry.

## Build, install, run

```sh
./stub.sh                    # upstream kernel -> C core + /lit + litc -> install/live ISO
./stub.sh --flash /dev/diskN # ... and write the one-time install medium (asks FLASH)
./linuxLIT/build.sh          # upstream kernel + native /lit host + rootfs + install initramfs
./linuxLIT/mkiso.sh          # hybrid install+live ISO (dd to USB)
./linuxLIT/run.sh            # chroot into the rootfs
```

`stub.sh` fetches upstream Linux (`KERNEL_REF=stable|master`, or
`KERNEL_SRC=tree`), builds the kernel with `linuxLIT/kernel.config`,
builds the C core, the `/lit` dispatcher, and `litc`, then assembles the
install/live ISO with BusyBox (the one shell), Dropbear (SSH), and a
fresh upstream Hermes checkout.  Hermes's Python dependencies are
installed into the rootfs Miniconda; the source keeps its `.git` and is
treated as a developer checkout, so the box does not run the managed
`uv sync`.  The box gets a fresh `/root/.hermes` containing only the
gentle `linuxLIT/SOUL.md` persona; the Mac's config, history, memories,
and keys are never copied.  `HERMES_SRC` mounts an existing checkout
instead of fetching upstream; `HERMES_REF` pins a git ref.  The USB is
one-time install media: boot it on the host, the installer writes
P1/P2, and after `Run LIT` the box is reachable as
`ssh root@<box-ip>` (password `lit`).  The build runs natively on Linux
x86_64, or in a Linux x86_64 container (Docker/Podman) on macOS/ARM;
`linuxLIT/Containerfile` is the toolchain only.  The container is not
the product, and QEMU is not part of the product.

Why upstream Linux, not a distro: the kernel comes from kernel.org or
torvalds/linux and is built with `linuxLIT/kernel.config`; the native
host or the Debian build container supplies only the toolchain
(gcc/make, GRUB, xorriso).  No distro kernel, config, or patch is
copied into the product.  The kernel is the first operator layer: the
only userland above it is `/init` + `/lit` + `litc` (the LIT ABI); the
core is C.  Miniconda remains only for the `/init`/`install.py` boot
nanny, not as a LIT interface or a distribution.

## Layout

| path | role |
|---|---|
| `lit/lit_core.h` | the C interface: VF state, reconnect, strict-less Hamming, clusters, LIT bytecode, `lit_ring_tick` |
| `lit/lit_core.c` | the C engine; no CPython dependency, no facade |
| `lit/litc.c` | `litc`: the C-only engine for LIT bytecode and raw Python 16-bit code units (`--python`); no libpython |
| `lit/main.c` | C dispatcher: `lit bytecode` execs `litc`; no CPython |
| `linuxLIT/init.c` | PID 1 C init: mount, early switch-root, enter Python (install.py or world.py) |
| `linuxLIT/world.py` | the Python world: starts Dropbear, prints the DHCP address, execs Hermes; fallback REPL, `install()`, calls the C engine `litc` |
| `linuxLIT/agent-shell` | SSH login shell: execs `hermes --cli`; a gentle agent TTY, not a bare shell |
| `linuxLIT/SOUL.md` | the fresh `/root/.hermes/SOUL.md` persona seeded by `build.sh`: warm, no profanity, matches the user's language |
| `linuxLIT/install.py` | Python P1/P2 installer: Python controls disk selection, ERASE, GRUB, EFI |
| `linuxLIT/build.sh` | upstream Linux source + C core + `/lit` + `litc` + BusyBox + Dropbear + Hermes + fresh SOUL + rootfs + install initramfs; writes `build/kver` |
| `linuxLIT/kernel.config` | minimal upstream kernel fragment: INET/NIC/IP_PNP_DHCP + the first operator layer |
| `linuxLIT/Containerfile` | Debian linux/amd64 build toolchain for `stub.sh` on macOS/ARM: gcc/GRUB/xorriso + busybox-static/dropbear-bin; no QEMU; not the product |
| `linuxLIT/mkiso.sh` | hybrid install+live ISO |
| `linuxLIT/run.sh` | chroot into the rootfs |
| `stub.sh` | upstream kernel + C core + `/lit` + `litc` + BusyBox/Dropbear + fresh upstream Hermes -> install medium; native Linux x86_64 or Docker/Podman; `HERMES_SRC`/`HERMES_REF`; `--flash` |
| `img/` | build output (the ISO); no guest images |
| `DESIGN.md` | the Lit design document |

## Invariants

- The C core owns the VF state; nothing else feeds it.  VF struct +
  reconnect + Hamming are the product; everything else is plumbing.
- LIT's interface is C (`lit_core.h`).  `litc` links no libpython;
  there is no Python LIT interface.  `/init` is C and enters Python;
  Python is the world/installer, not a LIT API.
- One program on the CPU: the operator.  The high-level work above it
  is digested into VF state, not left to the CPU; there is no second
  compute engine.
- lit flat: the machine wraps one VF graph into the six-item graph
  sequence `F^2, F^4, F^8, F^16, F^32, F^64` by the local recurrence
  `G_{i+1}=G_i∘G_i`; one tick applies the last item (F^64).  6 is the
  optimal operation and a static constant (`LIT_FLAT`); do not touch it.
  This is function composition into a heap, not numeric power and not
  floating point.
- Python bytecode: one 16-bit code unit is one LIT variable, broadcast
  over 1024 lanes; no width choice, no packing, no classification.
  `litc --python` is the C ingest; it does not execute CPython
  semantics.
- The dispatcher: `/lit` is a C program; `lit bytecode` calls the
  C-only `litc`.  There is no Python launcher and no CPython path.
- Boot: `/init` is C; it mounts and switch-roots, then enters Python
  (install.py for the install, world.py for the system).  The C engine
  (`/usr/bin/litc`) is called by Python when LIT computation is wanted;
  a `lit.program` karg can boot it directly.  There is no Python LIT
  interface, no sealed `/dev`, and no guest disk.
- Headless agent: Ethernet+SSH is the product wire.  The kernel gets
  `ip=dhcp`, the C init writes `/etc/resolv.conf`, Dropbear serves SSH,
  and the SSH login shell is `/opt/lit/agent-shell` -> Hermes.  The box
  has no monitor; the serial console is the local screen; UTF-8 Chinese
  is input and rendered on the client.
- Fresh agent home: the box's `/root/.hermes` is new, seeded only with
  the gentle `SOUL.md`; never copy a host's config, history, memories,
  or keys into the product.  Hermes's source keeps `.git` and is a
  developer checkout (no managed `uv sync`); its dependencies live in
  the rootfs Miniconda.
- BusyBox is the only shell/toolbox; Dropbear is the only SSH server;
  root's one-time SSH password is `lit`.  No distro userland and no
  second shell stack.
- System disk: P1 ESP + P2 LITROOT; no P3, no LITGUEST, no QEMU.  The
  installer writes P1/P2; the product menu has one `Run LIT` entry.
- Upstream kernel: `KERNEL_REF=stable|master` or `KERNEL_SRC`, built by
  `build.sh` with `linuxLIT/kernel.config`; no distro kernel or config.
- The kernel is the first operator layer: upstream Linux, no distro
  userland; above it there is only `/init` + `/lit` + `litc` (the LIT
  ABI).  Miniconda is boot/install plumbing only.
- The one interface is bytecode: `litc` (LIT bytecode, or raw Python
  16-bit code units via `--python`); the 65-step bound is the
  operator's strict-less bound and the machine halts at d=0.  There is
  no per-program Python API.  The Python agent is the world, not a LIT
  API.
- No QEMU, no KVM, no VFIO, no IOMMU, no guest instruction decoder, no
  guest OS.  QEMU is retired with the old VM architecture.
- No frame-evaluation takeover: CPython frame evaluation is the host's
  internal scheduling; lit is the final execution ABI.  Do not install
  `_PyInterpreterState_SetEvalFrameFunc` or a mini-evaluator, and do not
  add `takeover`/`release`/`takeover_stats`/`eval`.
- CPU-first democratization: the operator runs on the user's CPU and
  the memory they have; no CUDA/GPU/remote dependency for LIT
  computation.  The agent's model API is a separate network dependency;
  it does not move LIT computation off the box.  An i3 must see an
  effect.  The extension/host is built with `-march=native` on the
  target (cross-build with `LIT_MARCH=x86-64-v2` for the SSE4.2 floor
  or `x86-64-v3` for AVX2).  64x64/per-core/register scheduling is
  later constrained optimization, not a new mathematical core.
- Semantic claims stay falsifiable: `litc --python` ingests code units
  into the VF machine; it is not a CPython interpreter and the 65-step
  bound is not a Python execution bound.  Hermes is a Python agent; its
  model outputs are not LIT semantics.
- Unsupported ideas stay out of the build; the causal record is kept
  internally, not as a repository memo directory.

## Retired

The guest VM architecture (QEMU, TCG/AHCI guest, LITGUEST P3, feed,
root exposure, SeaBIOS, QMP/passt) was removed on 2026-11-27.  The
CPython embedding/facade (`lit python`, `_lit.c`, `lit-python`, the
Python package) was removed on 2026-11-27 as well.  Do not add QEMU, a
guest disk, a feed path, a VM menu entry, or a Python LIT interface
back.  The
previous QEMU/x86 LIT SoC project was removed on 2026-11-24; its archive
was deleted at the user's request.  Do not add an external memo
directory back.
