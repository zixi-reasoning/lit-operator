#!/bin/bash
# Dracut pre-pivot hook: keep the machine in the initramfs and run LIT
# QEMU directly.  The host kernel supplies hardware and buses; there is
# no Fedora userspace.

exec >/dev/console 2>&1
. /etc/lit-qemu.env

mode=auto
for arg in $(cat /proc/cmdline); do
    case "$arg" in
        lit.mode=*) mode=${arg#lit.mode=} ;;
    esac
done

echo
echo "LIT SoC: entering QEMU from initramfs (mode=$mode)"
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

disk=
for f in "$imgbase"/*.qcow2 "$imgbase"/*.img "$imgbase"/*.raw; do
    [ -f "$f" ] || continue
    disk=$f
    break
done

iso=
for f in "$imgbase"/*.iso; do
    [ -f "$f" ] || continue
    iso=$f
    break
done

install=0
case "$mode" in
    install) install=1 ;;
    disk)
        [ -n "$disk" ] || {
            echo "LIT SoC: no disk image in $imgbase" >&2
            exit 1
        }
        ;;
    auto|*)
        [ -n "$disk" ] || install=1
        ;;
esac

if [ "$install" = 1 ]; then
    [ -n "$iso" ] || {
        echo "LIT SoC: no *.iso in $imgbase; falling through to Fedora" >&2
        exit 1
    }
    if [ -z "$disk" ]; then
        disk="$imgbase/litdisk.qcow2"
        echo "LIT SoC: creating $disk (${LIT_DISK_SIZE:-512G})"
        /usr/bin/qemu-img create -f qcow2 "$disk" "${LIT_DISK_SIZE:-512G}" ||
            exit 1
    fi
fi

[ -n "$disk" ] || exit 1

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

if [ "$install" = 1 ]; then
    set -- "$@" -cdrom "$iso" -boot order=d -no-reboot
else
    set -- "$@" -boot order=c
fi

echo "LIT SoC: disk=$disk"
[ "$install" = 1 ] && echo "LIT SoC: ISO=$iso (installer)"
exec "$@"
