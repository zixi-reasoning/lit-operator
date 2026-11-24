#!/bin/sh
# Install the LIT SoC GRUB entry.  The entry boots the host kernel plus
# a custom initramfs that execs LIT QEMU; it never pivots into Fedora.
# Fedora remains the default boot entry.
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$here/../.." && pwd)
kver=${KVER:-$(uname -r)}
initrd=/boot/lit-initramfs-$kver.img
kernel=/boot/vmlinuz-$kver

[ "$(id -u)" -eq 0 ] || {
    printf '%s\n' "run as root: sudo $0" >&2
    exit 1
}
[ -f "$initrd" ] || {
    printf '%s\n' "missing $initrd; build it with ./vm/baremetal/initramfs/build.sh" >&2
    exit 1
}
[ -f "$kernel" ] || {
    printf '%s\n' "missing $kernel" >&2
    exit 1
}

rootdev=$(findmnt -no SOURCE / | sed 's/\[.*//')
uuid=$(blkid -s UUID -o value "$rootdev")
[ -n "$uuid" ] || {
    printf '%s\n' "cannot read filesystem UUID from $rootdev" >&2
    exit 1
}

stamp=$(date +%Y%m%d-%H%M%S)
backup=/boot/grub2/grub.cfg.lit-backup-$stamp
cp -a /boot/grub2/grub.cfg "$backup"
if [ -f /etc/grub.d/40_lit_soc ]; then
    cp -a /etc/grub.d/40_lit_soc "/root/lit-grub-backup-$stamp-40_lit_soc"
    chmod 0644 "/root/lit-grub-backup-$stamp-40_lit_soc"
fi

sed -e "s/@KVER@/$kver/g" -e "s/@UUID@/$uuid/g" \
    "$here/grub/40_lit_soc" > /etc/grub.d/40_lit_soc
chmod 0755 /etc/grub.d/40_lit_soc

grub2-mkconfig -o /boot/grub2/grub.cfg
grep -q "LIT SoC" /boot/grub2/grub.cfg || {
    printf '%s\n' "GRUB entry was not generated; restoring $backup" >&2
    cp -a "$backup" /boot/grub2/grub.cfg
    exit 1
}

printf '%s\n' "installed LIT SoC entry for $kver"
printf '%s\n' "kernel: $kernel"
printf '%s\n' "initramfs: $initrd (runs QEMU before pivot)"
printf '%s\n' "backup: $backup"
printf '%s\n' "Fedora remains the default. Select 'LIT SoC' in the GRUB menu."
