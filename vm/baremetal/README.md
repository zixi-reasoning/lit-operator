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
  `img/` keeps exactly one 512 GiB qcow2 and the installer ISO

**Not boot-tested on the host yet.**  Direct multiboot2 loading of QEMU
is impossible: QEMU is a Linux userspace ELF with `INTERP`, glibc,
pthreads, mmap, signals, and Linux syscalls; multiboot2 provides no
Linux ABI.  The initramfs hook is the thinnest path that can run the
existing QEMU binary.
