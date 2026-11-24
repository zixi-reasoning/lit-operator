#!/bin/sh
# Smoke-test the LIT installer in QEMU: install onto a scratch raw disk.
# The host disk is never touched; the target is build/test-disk.img.
#
#   ./linuxLIT/boot-test.sh [image]
#
# At the prompt type ERASE.  The installer partitions the scratch disk,
# copies the rootfs and reboots; -no-reboot ends QEMU there.  Inspect
# the disk with `qemu-system-x86_64 -drive file=...,format=raw` or a
# loop mount if needed.
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$here/.." && pwd)
kver=${KVER:-$(uname -r)}
img=${1:-"$root/build/linuxlit-install-$kver.img"}
disk=${LIT_TEST_DISK:-"$root/build/test-disk.img"}
smp=${LIT_SMP:-$(lscpu -p=Core,Socket 2>/dev/null | grep -v '^#' |
    sort -u | wc -l)}
[ "${smp:-0}" -ge 2 ] || smp=2

[ -f "$img" ] || {
    printf 'linuxLIT: missing %s; run %s/build.sh\n' "$img" "$here" >&2
    exit 1
}
if [ ! -f "$disk" ]; then
    qemu-img create -f raw "$disk" 8G >/dev/null
fi

exec qemu-system-x86_64 -enable-kvm -cpu host -m 8192 -smp "$smp" \
    -kernel "/boot/vmlinuz-$kver" -initrd "$img" \
    -append "console=ttyS0 rdinit=/init sysrq=0 lit.install=/dev/vda" \
    -drive file="$disk",if=virtio,format=raw \
    -display none -monitor none -serial stdio -no-reboot
