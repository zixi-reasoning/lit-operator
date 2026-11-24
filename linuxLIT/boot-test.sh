#!/bin/sh
# QEMU smoke test: boot the host kernel + the Linux LIT initramfs and
# land in the Miniconda interpreter on the serial console.
#
#   ./linuxLIT/boot-test.sh [image]
#
# Ctrl-C exits QEMU; inside the guest, `exit()` leaves the Python REPL.
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$here/.." && pwd)
kver=${KVER:-$(uname -r)}
img=${1:-"$root/build/linuxlit-$kver.img"}

[ -f "$img" ] || {
    printf 'linuxLIT: missing %s; run %s/build.sh\n' "$img" "$here" >&2
    exit 1
}

exec qemu-system-x86_64 -enable-kvm -cpu host -m 8192 -smp 2 \
    -kernel "/boot/vmlinuz-$kver" -initrd "$img" \
    -append "console=ttyS0 rdinit=/init" \
    -display none -monitor none -serial stdio -no-reboot
