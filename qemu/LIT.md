# Vendored QEMU with the LIT CPU target

This directory is the QEMU 10.0.2 source tree with the LIT port applied. It is
included so the CPU model and its QEMU host travel as one repository instead of
two side-by-side directories.

The LIT library remains the authority. QEMU does not contain a second CPU
model: `hw/lit/model/` holds relative symlinks back to the repository's
`src/lit.c`, `src/lit_soc.c`, `src/lit_ooo.c`, `include/lit.h`,
`include/lit_mmio.h`, `include/lit_soc.h`, and `include/lit_ooo.h`. Moving
this repository as a whole keeps those links valid, and the QEMU cycle runs
the same per-cycle out-of-order control path as the native library.

## LIT integration files

```text
configs/targets/lit-softmmu.mak          TARGET_ARCH=lit
configs/devices/lit-softmmu/default.mak  CONFIG_LIT_SOC=y
target/lit/                              QOM CPU class, translator, helpers
hw/lit/                                  lit-soc machine and board bridge
include/hw/lit/lit-board.h               bridge header used by the target
hw/Kconfig, hw/meson.build               hooks for hw/lit
target/Kconfig, target/meson.build       hooks for target/lit
include/system/arch_init.h               arch_init hook
```

Everything else is upstream QEMU 10.0.2.

## Build

From this directory:

```sh
./configure --target-list=lit-softmmu
ninja -C build qemu-system-lit
```

On macOS, QEMU links `qemu-system-lit-unsigned` and a separate target adds the
entitlements, producing `qemu-system-lit`; naming the target explicitly is
required because plain `ninja` does not build it. On Linux the same target
command works and is equivalent to `ninja -C build`.

On a minimal Debian/Ubuntu machine the build dependencies are approximately:

```sh
sudo apt install build-essential ninja-build pkg-config python3 \
    libglib2.0-dev libpixman-1-dev
```

The build directory is untracked; `qemu/.gitignore` already excludes it.

## Run from the repository root

```sh
qemu/build/qemu-system-lit \
    -M lit-soc \
    -kernel build/guest/hello.elf \
    -display none -serial stdio
```

The 128-hart acceptance guest:

```sh
qemu/build/qemu-system-lit \
    -M lit-soc -smp 128 \
    -kernel build/guest/broadcast.elf \
    -display none -serial stdio
```

The native `lit_soc_*` runner remains the reference for transcripts, exit
codes, and exact ticks. See `docs/en/qemu.md` and `docs/cn/qemu.md` for the
port's design and the Q1/Q2 acceptance records.

## License

QEMU is distributed under GPLv2; see `COPYING` in this directory. The LIT
integration follows the rest of this repository.
