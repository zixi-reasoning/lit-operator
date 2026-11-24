# LIT SoC direct boot

The product path is: GRUB boots the host Linux kernel with a custom
initramfs; the initramfs `pre-pivot` hook execs LIT QEMU before systemd
pivots into Fedora.  **Fedora userspace never runs.**  The host kernel
supplies hardware and buses; QEMU shows the guest on the physical
display through SDL/KMSDRM.

## Build and install

```sh
./vm/baremetal/initramfs/build.sh
sudo ./vm/baremetal/install-grub.sh
```

`build.sh` creates `/boot/lit-initramfs-$(uname -r).img` with:

- the LIT-built `qemu-system-x86_64`, all `ldd` libraries, SDL2/SDL3,
  libinput, libdrm/gbm, xkb data, and `pc-bios`;
- a dracut `pre-pivot` hook that mounts the btrfs `home` subvolume
  read-write and execs QEMU.

The GRUB entry uses the host kernel and that initramfs.  Fedora remains
the default boot entry; select `LIT SoC` at the menu.  The installer
backs up `/boot/grub2/grub.cfg`; if the hook fails, dracut falls through
and boots Fedora.

The host kernel and initramfs entry is a two-item GRUB submenu:

```text
LIT SoC
├─ Install from ISO in img/
└─ Boot installed disk
```

`lit.mode=install` or `lit.mode=disk` is passed on the kernel command
line.  The hook auto-detects the first `img/*.iso` and the first
`img/*.qcow2`/`*.img`/`*.raw`; no ISO name or OS name is hardcoded.

## Images

Put any bootable ISO in `img/`; replace it to switch systems:

```sh
mkdir -p img
cp ~/Downloads/ubuntu-26.04.1-desktop-amd64.iso img/
# or: curl -L -o img/ubuntu.iso '<mirror-url>'
```

- `img/*.iso` — first one wins; keep one to avoid ambiguity.
- `img/litdisk.qcow2` — 512 GiB system disk.  Install mode creates it
  if missing; do not give it the same name as the ISO.

## Display

QEMU runs with `-display sdl,gl=off` and:

```text
SDL_VIDEO_DRIVER=kmsdrm
SDL_VIDEODRIVER=kmsdrm
SDL_KMSDRM_DEVICE_INDEX=<card number>
SDL_RENDER_DRIVER=software
```

so the guest framebuffer goes straight to the host DRM device
(`/dev/dri/card0` by default, override with `LIT_DRM_DEVICE`).  This is
the installer UI on the physical monitor.  There is no VNC path; if no
DRM device exists, the hook exits and dracut falls through to Fedora.

## Shape

- LIT `-cpu lit,linux-mode=on,group-exec=off,cluster-count=32`
- 12 vCPU × 32 clusters
- guest RAM = host `MemTotal` − 1 GiB (26633 MiB on this 27.6 GiB host);
  override with `LIT_MEM=...`
- `-vga virtio`, `-serial stdio`, virtio-net, xHCI USB tablet
- qcow2/ISO from `img/`, reached through the host btrfs `home` subvolume;
  `img/litdisk.qcow2` is the 512 GiB target, `img/*.iso` is the installer

**Not boot-tested on the host yet.**  Direct multiboot2 loading of QEMU
is impossible: QEMU is a Linux userspace ELF with `INTERP`, glibc,
pthreads, mmap, signals, and Linux syscalls; multiboot2 provides no
Linux ABI.  The initramfs hook is the thinnest path that can run the
existing QEMU binary.
