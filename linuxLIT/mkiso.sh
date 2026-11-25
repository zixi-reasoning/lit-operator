#!/bin/bash
# Lit: the two-idiots assembler, part two: the ISO.
#
# mkiso.sh takes the two idiots built by build.sh and packs them into one
# hybrid install/live ISO: the first idiot (the upstream Linux kernel)
# and the second idiot (the LIT userland: Miniconda + CPython + lit, with
# /init + /lit as the only ABI above the kernel).  The ISO carries the
# LIT rootfs, not a distro.
#
#   ./linuxLIT/mkiso.sh                 # build (stable upstream kernel)
#   KERNEL_REF=master ./linuxLIT/mkiso.sh
#   LIT_SKIP_BUILD=1 OUT_DIR=img ./linuxLIT/mkiso.sh
#
# BIOS + UEFI El Torito, dd-able to a USB stick: burn it, boot it, and
# the two idiots spread to any x86 machine.  The install entry passes
# lit.install=auto + lit.medium=LABEL=LITINSTALL; the live entry boots the
# same rootfs in system mode (guest on LITGUEST, no host OS).
#
# Not Apple-exclusive: any x86 Linux kernel (upstream stable/master, or
# KERNEL_SRC) plus the LIT userland is enough; the operation level is
# Apple (KISS, one dumb interface), not the hardware.
set -euo pipefail

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$here/.." && pwd)
work=${LINUXLIT_DIR:-"$root/.linuxLIT"}
outdir=${OUT_DIR:-"$root/build"}
kver=${KVER:-$(cat "$root/build/kver" 2>/dev/null || true)}
iso_test=${ISO_TEST:-0}
volid=LITINSTALL

say() { printf 'linuxlit-iso: %s\n' "$*"; }
die() { printf 'linuxlit-iso: %s\n' "$*" >&2; exit 1; }

[ "$(uname -s)" = Linux ] || die "run on the Fedora/Linux build host, not $(uname -s)"
[ "$(uname -m)" = x86_64 ] || die "the ISO target is x86_64"
grub_mkrescue=$(command -v grub2-mkrescue || command -v grub-mkrescue || true)
grub_script_check=$(command -v grub2-script-check || command -v grub-script-check || true)
[ -n "$grub_mkrescue" ] || die "missing grub2-mkrescue/grub-mkrescue"
[ -n "$grub_script_check" ] || die "missing grub2-script-check/grub-script-check"
for t in xorriso mformat; do
    command -v "$t" >/dev/null || die "missing $t"
done
[ -d /usr/lib/grub/x86_64-efi ] && [ -d /usr/lib/grub/i386-pc ] ||
    die "missing GRUB module trees (grub-efi-amd64-bin + grub-pc-bin)"

if [ "${LIT_SKIP_BUILD:-0}" != 1 ]; then
    KERNEL_REF="${KERNEL_REF:-stable}" "$here/build.sh"
    kver=$(cat "$root/build/kver")
fi
[ -n "$kver" ] || die "no build/kver; run build.sh first"
mkdir -p "$outdir"
out=${ISO_OUT:-"$outdir/linuxlit-install-$kver.iso"}
stage="$outdir/iso-$kver"
kernel="$work/rootfs/opt/lit/vmlinuz-$kver"
initrd="$root/build/linuxlit-install-$kver.img"
[ -f "$kernel" ] || die "missing upstream kernel: $kernel"
[ -f "$initrd" ] || die "missing install initramfs: $initrd"

say "first idiot: $kernel"
say "second idiot: $initrd"
say "staging $stage"
rm -rf "$stage"
mkdir -p "$stage/boot/grub" "$stage/boot/grub2"
install -m 0644 "$kernel" "$stage/boot/vmlinuz-$kver"
install -m 0644 "$initrd" "$stage/boot/linuxlit-install-$kver.img"
default=0
[ "$iso_test" = 1 ] && default=1
cat >"$stage/boot/grub/grub.cfg" <<EOF
set default=$default
set timeout=10
set timeout_style=menu
set gfxmode=1920x1080x32,1600x900x32,1280x720x32,1024x768x32,auto
set gfxpayload=keep
insmod all_video
insmod serial
insmod part_gpt
insmod part_msdos
insmod iso9660
insmod fat
insmod ext2
insmod linux
if serial --unit=0 --speed=115200; then
    terminal_input console serial
    terminal_output console serial
fi

menuentry 'Install Lit (screen)' --class linux {
    linux /boot/vmlinuz-$kver rdinit=/init lit.install=auto lit.install.erase=1 \
          lit.medium=LABEL=$volid console=tty0 loglevel=7 sysrq=0 fbcon=font:VGA8x8
    initrd /boot/linuxlit-install-$kver.img
}
menuentry 'Install Lit (serial)' --class linux {
    linux /boot/vmlinuz-$kver rdinit=/init lit.install=auto lit.install.erase=1 \
          lit.medium=LABEL=$volid console=ttyS0,115200n8 loglevel=7 sysrq=0 fbcon=font:VGA8x8
    initrd /boot/linuxlit-install-$kver.img
}
menuentry 'Run Lit (live, screen)' --class linux {
    linux /boot/vmlinuz-$kver rdinit=/init console=tty0 loglevel=7 \
          sysrq=0 lit.guest.run=1
    initrd /boot/linuxlit-install-$kver.img
}
menuentry 'Run Lit (live, serial)' --class linux {
    linux /boot/vmlinuz-$kver rdinit=/init console=ttyS0,115200n8 \
          loglevel=7 sysrq=0 lit.guest.run=1
    initrd /boot/linuxlit-install-$kver.img
}
menuentry 'Run Lit (feed, screen)' --class linux {
    linux /boot/vmlinuz-$kver rdinit=/init console=tty0 loglevel=7 \
          sysrq=0 lit.feed=1 lit.feed.panel=1
    initrd /boot/linuxlit-install-$kver.img
}
menuentry 'Run Lit (feed, serial)' --class linux {
    linux /boot/vmlinuz-$kver rdinit=/init console=ttyS0,115200n8 \
          loglevel=7 sysrq=0 lit.feed=1 lit.feed.panel=1
    initrd /boot/linuxlit-install-$kver.img
}
EOF
cp "$stage/boot/grub/grub.cfg" "$stage/boot/grub2/grub.cfg"
"$grub_script_check" "$stage/boot/grub/grub.cfg"

say "assembling the two idiots into $out"
rm -f "$out" "$out.sha256"
"$grub_mkrescue" -o "$out" -volid "$volid" "$stage"

say "verifying $out"
xorriso -indev "$out" -report_el_torito plain 2>/dev/null |
    grep 'El Torito' >/dev/null || die "no El Torito boot catalog"
xorriso -indev "$out" -report_system_area plain 2>/dev/null |
    grep -iE 'GPT|protective|MBR' >/dev/null || die "no hybrid system area"
xorriso -indev "$out" -pvd_info 2>/dev/null |
    grep "$volid" >/dev/null || die "volume label is not $volid"
for f in "/boot/vmlinuz-$kver" "/boot/linuxlit-install-$kver.img" \
         "/boot/grub/grub.cfg" "/boot/grub2/grub.cfg"; do
    xorriso -indev "$out" -find "$f" -exec report_lba >/dev/null 2>&1 ||
        die "missing $f in the ISO"
done
zstd -dc "$initrd" 2>/dev/null | cpio -it 2>/dev/null |
    grep -E '(^|/)(init|install\.py|modules\.list|find|du|grub2-install|mkfs\.ext4)$' \
        >/dev/null || die "install initramfs is missing a required file"
sha256sum "$out" >"$out.sha256"

say "two-idiots ISO: $out ($(du -h "$out" | cut -f1))"
say "sha256: $(cut -d' ' -f1 "$out.sha256")"
say "burn to USB: sudo dd if=$out of=/dev/sdX bs=16M iflag=fullblock oflag=direct conv=fsync status=progress"
say "macOS burn: diskutil unmountDisk /dev/diskN; sudo dd if=$out of=/dev/rdiskN bs=4m; sync"
say "QEMU: qemu-system-x86_64 -machine q35 -m ${LIT_MEM:-8192} -smp 4 -cdrom $out -boot d -serial stdio -display none"
