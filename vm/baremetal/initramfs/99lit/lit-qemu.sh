#!/bin/bash
# Dracut pre-pivot hook: keep the machine in the initramfs and run LIT
# QEMU directly.  The host kernel supplies hardware and buses; there is
# no Fedora userspace.

exec >/dev/console 2>&1
. /etc/lit-qemu.env

echo
echo "LIT SoC: entering QEMU from initramfs"
echo "  home UUID: $LIT_HOME_UUID"
echo "  display: SDL/KMSDRM on ${LIT_DRM_DEVICE:-/dev/dri/card0}"

imgbase=
mkdir -p /lit/home
for dev in "/dev/disk/by-uuid/$LIT_HOME_UUID" /dev/nvme0n1p3; do
    [ -e "$dev" ] || continue
    if mount -t btrfs -o subvol=/home,rw "$dev" /lit/home 2>/dev/null; then
        break
    fi
done
if [ -d "/lit/home/${LIT_IMG_DIR#/home/}" ]; then
    imgbase="/lit/home/${LIT_IMG_DIR#/home/}"
elif [ -d "/sysroot/${LIT_IMG_DIR#/}" ]; then
    imgbase="/sysroot/${LIT_IMG_DIR#/}"
fi

if [ -z "$imgbase" ]; then
    echo "LIT SoC: cannot find $LIT_IMG_DIR; falling through to Fedora" >&2
    exit 1
fi

disk="$imgbase/$(basename "$LIT_DISK")"
iso="$imgbase/$(basename "$LIT_ISO")"

set -- /usr/bin/qemu-system-x86_64 \
    -L /usr/share/qemu/pc-bios \
    -name "LIT SoC (initramfs)" \
    -machine q35 \
    -accel tcg,thread=multi \
    -cpu "lit,linux-mode=on,group-exec=off,cluster-count=$LIT_CLUSTERS" \
    -smp "$LIT_CPUS",sockets=1,cores="$LIT_CPUS",threads=1 \
    -m "$LIT_MEM" \
    -vga virtio \
    -device qemu-xhci \
    -device usb-tablet \
    -nic user,model=virtio-net-pci \
    -rtc base=utc \
    -monitor none \
    -serial stdio \
    -drive "file=$disk,if=virtio,format=qcow2"

if [ ! -e "${LIT_DRM_DEVICE:-/dev/dri/card0}" ]; then
    echo "LIT SoC: no DRM device ${LIT_DRM_DEVICE:-/dev/dri/card0}; falling through to Fedora" >&2
    exit 1
fi
drm_dev=${LIT_DRM_DEVICE:-/dev/dri/card0}
drm_index=${drm_dev##*card}
export SDL_VIDEO_DRIVER=kmsdrm
export SDL_VIDEODRIVER=kmsdrm
export SDL_KMSDRM_DEVICE_INDEX="${drm_index:-0}"
export SDL_VIDEO_KMSDRM_DEVICE="$drm_dev"
export SDL_RENDER_DRIVER=software
set -- "$@" -display sdl,gl=off

if [ ! -f "$disk" ] || [ "$(wc -c < "$disk" 2>/dev/null || echo 0)" -lt 1048576 ]; then
    set -- "$@" -cdrom "$iso" -boot order=d -no-reboot
else
    set -- "$@" -boot order=c
fi

echo "LIT SoC: QEMU disk=$disk"
exec "$@"
