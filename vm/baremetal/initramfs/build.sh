#!/bin/sh
# Build a minimal initramfs whose /init hook execs LIT QEMU directly.
#
# This is the parasitic path: GRUB boots the host Linux kernel, but the
# initramfs never pivots into Fedora.  It runs QEMU with LIT and uses the
# host kernel for hardware/buses.
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$here/../../.." && pwd)
kver=${KVER:-$(uname -r)}
qemu=${QEMU:-"$root/build/qemu-x86-build/qemu-system-x86_64"}
bios=${QEMU_DATA:-"$root/build/qemu-x86/pc-bios"}
imgdir=${IMG_DIR:-"$root/img"}
out=${OUT:-"/boot/lit-initramfs-$kver.img"}
moddir=${MODDIR:-/usr/lib/dracut/modules.d/99lit}

[ -x "$qemu" ] || { printf '%s\n' "missing QEMU: $qemu" >&2; exit 1; }
[ -d "$bios" ] || { printf '%s\n' "missing pc-bios: $bios" >&2; exit 1; }
[ -f "/boot/vmlinuz-$kver" ] || {
    printf '%s\n' "missing /boot/vmlinuz-$kver" >&2
    exit 1
}

rootdev=$(findmnt -no SOURCE / | sed 's/\[.*//')
home_uuid=$(blkid -s UUID -o value "$rootdev")
[ -n "$home_uuid" ] || { printf '%s\n' "cannot read btrfs UUID" >&2; exit 1; }

# Give the LIT guest the host's RAM, minus 1 GiB for the kernel/initramfs
# and QEMU itself.  LIT_MEM can override this.
host_mib=$(awk '/MemTotal/ {print int($2 / 1024)}' /proc/meminfo)
default_mem=$((host_mib - 1024))
[ "$default_mem" -ge 1024 ] || default_mem=1024

sudo rm -rf "$moddir"
sudo install -d "$moddir"
sudo install -m 0755 "$here/99lit/module-setup.sh" "$moddir/module-setup.sh"
sudo install -m 0755 "$here/99lit/lit-qemu.sh" "$moddir/lit-qemu.sh"

printf 'LIT guest memory: %s MiB (host %s MiB)\n' \
    "${LIT_MEM:-$default_mem}" "$host_mib" >&2

sudo env \
    LIT_QEMU="$qemu" \
    LIT_BIOS="$bios" \
    LIT_IMG_DIR="$imgdir" \
    LIT_HOME_UUID="$home_uuid" \
    LIT_DISK="$imgdir/ubuntu-26.04.1.qcow2" \
    LIT_ISO="$imgdir/ubuntu-26.04.1-desktop-amd64.iso" \
    LIT_VMLINUZ="$imgdir/ubuntu-26.04.1-vmlinuz" \
    LIT_INITRD="$imgdir/ubuntu-26.04.1-initrd" \
    LIT_CPUS="${LIT_CPUS:-12}" \
    LIT_MEM="${LIT_MEM:-$default_mem}" \
    LIT_CLUSTERS="${LIT_CLUSTERS:-32}" \
    LIT_VNC_ADDR="${LIT_VNC_ADDR:-0.0.0.0}" \
    LIT_VNC_DISPLAY="${LIT_VNC_DISPLAY:-1}" \
    LIT_VNC_FALLBACK="${LIT_VNC_FALLBACK:-0}" \
    LIT_DRM_DEVICE="${LIT_DRM_DEVICE:-/dev/dri/card0}" \
    dracut --force --add "lit network" --add-drivers "nvme btrfs" \
        --kver "$kver" "$out"

printf '%s\n' "$out"
