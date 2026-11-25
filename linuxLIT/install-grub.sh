#!/bin/sh
# DEV-ONLY: put the LIT installer on this machine's GRUB menu.
#
# The product path is the self-contained system disk:
#   ./linuxLIT/mkiso.sh    -> dd to USB -> install
#   ./linuxLIT/mkdisk.sh   -> dd a ready P1/P2/P3 image to USB
# This script edits the running distro's GRUB and is only for the chroot
# development loop.  It is guarded by LIT_DEV=1 and uses the upstream
# kernel built by build.sh, never the distro kernel.
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$here/.." && pwd)
work=${LINUXLIT_DIR:-"$root/.linuxLIT"}
kver=$(cat "$root/build/kver" 2>/dev/null || true)
img=${IMG:-"$root/build/linuxlit-install-$kver.img"}
kernel="$work/rootfs/opt/lit/vmlinuz-$kver"
install_spec=${LIT_INSTALL:-auto}
stamp=$(date +%Y%m%d-%H%M%S)

[ "${LIT_DEV:-0}" = 1 ] || {
    printf 'linuxLIT: dev-only; use linuxLIT/mkiso.sh + USB or mkdisk.sh\n' >&2
    printf 'linuxLIT: set LIT_DEV=1 only for the chroot development loop\n' >&2
    exit 1
}
[ "$(id -u)" -eq 0 ] || {
    printf 'linuxLIT: run as root: sudo LIT_DEV=1 %s\n' "$0" >&2
    exit 1
}
[ -n "$kver" ] && [ -f "$kernel" ] && [ -f "$img" ] || {
    printf 'linuxLIT: run %s/build.sh first (upstream kernel + initramfs)\n' "$here" >&2
    exit 1
}

# The disk that holds this distro: the whole device under /.
src=$(findmnt -no SOURCE / 2>/dev/null || true)
[ -n "$src" ] || {
    printf 'linuxLIT: cannot find the root device\n' >&2
    exit 1
}
parent=$(lsblk -no PKNAME "$src" 2>/dev/null | head -1 || true)
if [ -z "$parent" ]; then
    parent=$(basename "$src" | sed 's/p[0-9]*$//; s/[0-9]*$//')
fi
disk=/dev/$parent
[ -b "$disk" ] || {
    printf 'linuxLIT: %s is not a block device\n' "$disk" >&2
    exit 1
}

install -m 0644 "$kernel" "/boot/linuxlit-vmlinuz-$kver"
install -m 0644 "$img" "/boot/linuxlit-install-$kver.img"
cp -a /boot/grub2/grub.cfg "/boot/grub2/grub.cfg.linuxlit-backup-$stamp"

# Retire the old x86 LIT SoC menu/image if a previous run left them.
if [ -f /etc/grub.d/40_lit_soc ]; then
    cp -a /etc/grub.d/40_lit_soc \
        "/root/linuxlit-retired-$stamp-40_lit_soc"
    rm -f /etc/grub.d/40_lit_soc
fi
rm -f "/boot/lit-runtime-$kver.img"

tmp=$(mktemp)
{
    printf '#!/bin/sh\nexec tail -n +3 "$0"\n'
    cat <<EOF
menuentry 'Install LIT (erase this disk)' --class linux {
    search --no-floppy --file --set=root /boot/linuxlit-install-$kver.img
    linux /boot/linuxlit-vmlinuz-$kver console=tty0 loglevel=7 sysrq=0 rdinit=/init lit.install=$install_spec
    initrd /boot/linuxlit-install-$kver.img
}
EOF
} >"$tmp"
install -m 0755 "$tmp" /etc/grub.d/40_linuxlit
rm -f "$tmp"

if ! grub2-mkconfig -o /boot/grub2/grub.cfg; then
    cp -a "/boot/grub2/grub.cfg.linuxlit-backup-$stamp" /boot/grub2/grub.cfg
    printf 'linuxLIT: grub2-mkconfig failed; restored grub.cfg\n' >&2
    exit 1
fi
if ! grub2-script-check /boot/grub2/grub.cfg; then
    cp -a "/boot/grub2/grub.cfg.linuxlit-backup-$stamp" /boot/grub2/grub.cfg
    printf 'linuxLIT: generated grub.cfg failed script check; restored\n' >&2
    exit 1
fi

printf 'linuxLIT: DEV installer entry installed in GRUB\n'
printf '  kernel: %s (upstream)\n' "$kernel"
printf '  host disk: %s; install spec: %s\n' "$disk" "$install_spec"
printf '  product path: mkiso.sh + USB or mkdisk.sh\n'
