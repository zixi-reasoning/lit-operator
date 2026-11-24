# LIT SoC boot paths

This directory has two deliberately separate paths.

## 1. Parasitic QEMU (what the GRUB `LIT SoC` entry uses)

GRUB boots the host Linux kernel plus a custom dracut initramfs.  The
initramfs `pre-pivot` hook execs the LIT QEMU before systemd pivots into
Fedora, so **no Fedora userspace runs**.  The host kernel supplies the
hardware and buses; QEMU runs the LIT SoC with TCG.

Build:

```sh
./vm/baremetal/initramfs/build.sh
# /boot/lit-initramfs-$(uname -r).img
sudo ./vm/baremetal/install-grub.sh
```

The installer backs up `/boot/grub2/grub.cfg`, writes
`/etc/grub.d/40_lit_soc`, and regenerates GRUB.  Fedora remains the
default entry; select `LIT SoC` at the menu.

The hook mounts the btrfs `home` subvolume read-write so QEMU can use
`img/ubuntu-26.04.1.qcow2` and the installer ISO.  It starts:

- `-vga virtio` (2D) with VNC on `0.0.0.0:1` (port 5901);
- `-serial stdio` on the machine console;
- the LIT `-cpu lit,linux-mode=on,group-exec=off` 12-vCPU shape;
- guest RAM defaults to host `MemTotal` minus 1 GiB (26633 MiB on this
  27.6 GiB host); override with `LIT_MEM=...` when building the
  initramfs;
- user-mode `virtio-net`.

**Not boot-tested on this host yet.**  If the hook cannot find the
images or QEMU exits, dracut falls through and boots Fedora.  VNC is
unauthenticated and exposed on the LAN; use only on a trusted network.

## 2. True bare-metal multiboot2 stub

`lit.elf` is a real multiboot2 kernel: GRUB loads it directly, it enters
long mode, prints on serial and VGA text, parses the multiboot2 memory
map, and runs the LIT V/F graph for 10,000 cycles.

```sh
./vm/baremetal/build.sh
# build/baremetal/lit.elf
```

It has **no commodity x86 execution backend, no block/network driver,
and no QEMU**.  It is a milestone, not a usable SoC.  The old stub
`LIT SoC` GRUB entry has been replaced by the parasitic QEMU entry.

## Why not multiboot2 -> QEMU directly?

`qemu-system-x86_64` is a Linux userspace ELF: it has an INTERP
(`/lib64/ld-linux-x86-64.so.2`), glibc, pthreads, mmap, signals, and
Linux syscalls.  Multiboot2 provides a 32-bit entry with no Linux ABI.
Directly loading QEMU is impossible without porting QEMU/TCG into a
bare-metal unikernel.  The initramfs hook is the thinnest path that can
actually run the existing QEMU binary.
