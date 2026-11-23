# Vendored QEMU with the LIT CPU target

This directory is the QEMU 10.0.2 source tree with the LIT port applied. It is
included so the CPU model and its QEMU host travel as one repository instead of
two side-by-side directories.

The LIT library remains the authority. QEMU does not contain a second CPU
model: `hw/lit/model/` holds relative symlinks back to the repository's
`src/lit.c`, `src/lit_soc.c`, `src/lit_ooo.c`, `include/lit.h`,
`include/lit_mmio.h`, `include/lit_soc.h`, and `include/lit_ooo.h`. Moving
this repository as a whole keeps those links valid. The standalone `lit_ooo`
module is still compiled into the QEMU build, but after M0a no per-cycle
path calls it.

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
./configure --target-list=lit-softmmu --enable-plugins --disable-docs
ninja -C build qemu-system-lit contrib-plugins
```

The `lit-softmmu` config enables `CONFIG_VIRTIO_MMIO`; rerun `./configure`
after changing `configs/devices/lit-softmmu/default.mak`.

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

**Status (2026-11-23): M0c/M0.4 are implemented.** The QEMU target creates
128 QEMU vCPUs, each mapped to one 128-lane `M`; the board binds a
QEMU-owned 8 GiB fixed-UMA region and `-m` is fixed at 8 GiB. The 128-way
barrier commits all running M each cycle. `hello.elf`, the one-vCPU
128-lane `broadcast.elf`, and the 128-vCPU `allharts.elf` all pass with
exit status 13 (the low byte of `0x600D`). The build directory is
untracked; reconfigure and build with the command below if needed. QEMU
TCG plugins are built under `qemu/build/contrib/plugins/`.

```sh
qemu/build/qemu-system-lit \
    -M lit-soc -smp 128 \
    -kernel build/guest/hello.elf \
    -display none -serial stdio
```

The one-vCPU/128-lane ring and the 128-vCPU SoC guests:

```sh
qemu/build/qemu-system-lit \
    -M lit-soc -smp 128 \
    -kernel build/guest/broadcast.elf \
    -display none -serial stdio

qemu/build/qemu-system-lit \
    -M lit-soc -smp 128 \
    -kernel build/guest/allharts.elf \
    -display none -serial stdio
```

The machine also creates eight QEMU `virtio-mmio` transports at
`0x2_0001_0000`; unclaimed MMIO is forwarded into QEMU's address space and
the transport IRQs drive LIT GICv3 SPIs 32..39 (plus the legacy GICv2 PPIs
16..23) on vCPU 0. The generated DTB uses `arm,gic-v3`. Use the normal QEMU VirtIO
devices, for example:

```sh
qemu/build/qemu-system-lit -M lit-soc -smp 128 \
    -drive if=none,id=hd0,format=raw,file=disk.img \
    -device virtio-blk-device,drive=hd0 \
    -kernel /path/to/Image -initrd /path/to/initrd \
    -append "console=ttyS0 earlycon=uart,mmio,0x200009000 root=/dev/vda rw" \
    -display none -serial stdio
```

`-kernel` also still accepts ELF demo guests. For a raw arm64 Image the
machine generates a DTB (memory, 128 CPUs, PSCI, GICv3, timer, 16550,
eight virtio-mmio nodes), loads `-initrd`, boots in Linux register mode, and
passes the DTB in x0. A stock Linux boot is not verified in this tree.

The native `lit_soc_*` runner remains the reference for transcripts, exit
codes, and exact ticks. See `docs/en/qemu.md` and `docs/cn/qemu.md` for the
port's design and the pre-M0.3 Q1/Q2 acceptance records.

## License

QEMU is distributed under GPLv2; see `COPYING` in this directory. The LIT
integration follows the rest of this repository.
