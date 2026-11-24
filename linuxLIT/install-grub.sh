#!/bin/sh
# Put the Linux LIT installer on this machine's GRUB menu.
#
#   Install LIT (erase this disk)
#
# Reboot, pick that entry, and type ERASE at the prompt.  The installer
# runs from RAM, partitions the whole disk (this Fedora included),
# copies the LIT rootfs, installs GRUB with a single 'Run LIT' entry and
# reboots.  The installed disk has no second system.
#
# The entry stays out of the default path: the stock GRUB default keeps
# booting this Fedora until the installer has actually run.
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$here/.." && pwd)
kver=${KVER:-$(uname -r)}
img=${IMG:-"$root/build/linuxlit-install-$kver.img"}
kernel=/boot/vmlinuz-$kver
stamp=$(date +%Y%m%d-%H%M%S)

[ "$(id -u)" -eq 0 ] || {
    printf 'linuxLIT: run as root: sudo %s\n' "$0" >&2
    exit 1
}
[ -f "$img" ] || {
    printf 'linuxLIT: missing %s; run %s/build.sh\n' "$img" "$here" >&2
    exit 1
}
[ -f "$kernel" ] || {
    printf 'linuxLIT: missing %s\n' "$kernel" >&2
    exit 1
}

# The disk that holds this Fedora: the whole device under /.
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

install -m 0644 "$img" "/boot/linuxlit-install-$kver.img"
cp -a /boot/grub2/grub.cfg "/boot/grub2/grub.cfg.linuxlit-backup-$stamp"

# Retire the old x86 LIT SoC menu/image if a previous run left them.
if [ -f /etc/grub.d/40_lit_soc ]; then
    cp -a /etc/grub.d/40_lit_soc \
        "/root/linuxlit-retired-$stamp-40_lit_soc"
    rm -f /etc/grub.d/40_lit_soc
fi
rm -f "/boot/lit-runtime-$kver.img"

# One menu entry, no submenu, no theme: the installer image is the whole
# payload; everything else (layout, rootfs, GRUB on the disk) is written
# by install.py when the entry is chosen.
tmp=$(mktemp)
{
    printf '#!/bin/sh\nexec tail -n +3 "$0"\n'
    cat <<EOF
menuentry 'Install LIT (erase this disk)' --class linux {
    search --no-floppy --file --set=root /boot/linuxlit-install-$kver.img
    linux /boot/vmlinuz-$kver console=tty0 loglevel=7 sysrq=0 rdinit=/init lit.install=$disk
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

printf 'linuxLIT: installer entry installed in GRUB\n'
printf '  disk to be rewritten: %s\n' "$disk"
printf '  reboot, pick "Install LIT (erase this disk)", type ERASE\n'
