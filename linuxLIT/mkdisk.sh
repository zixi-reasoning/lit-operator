#!/bin/bash
# Linux LIT: the two-idiots assembler, part two: the system disk.
#
# mkdisk.sh takes the two idiots built by build.sh and installs them into
# a raw Linux LIT system disk image (P1 ESP / P2 LITROOT / P3 LITGUEST)
# by running the installer in QEMU with the first idiot (the upstream
# Linux kernel) and the second idiot's install initramfs.  No ISO, no
# distribution, no host GRUB.
#
#   ./linuxLIT/mkdisk.sh                 # 32G raw image in build/
#   SYSTEM_SIZE=64G OUT_DIR=img ./linuxLIT/mkdisk.sh
#
# The installer sees the image as /dev/vda, writes the three territories,
# leaves P3 raw, and reboots; -no-reboot ends QEMU.  The image is the
# system disk: dd it to a USB, boot it on any x86 machine, and use the
# guest install entry.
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
system_size=${SYSTEM_SIZE:-32G}
mem_mib=$(awk '/^MemTotal:/{print int($2/1024)}' /proc/meminfo 2>/dev/null || echo 8192)
qmem=${LIT_MEM:-$((mem_mib - 2048))}
[ "$qmem" -gt 8192 ] && qmem=8192
[ "$qmem" -lt 4096 ] && qmem=4096

say() { printf 'linuxlit-disk: %s\n' "$*"; }
die() { printf 'linuxlit-disk: %s\n' "$*" >&2; exit 1; }

[ "$(uname -s)" = Linux ] || die "run on the Fedora/Linux build host, not $(uname -s)"
[ "$(uname -m)" = x86_64 ] || die "the system disk target is x86_64"
for t in qemu-system-x86_64 qemu-img python3; do
    command -v "$t" >/dev/null || die "missing $t"
done

if [ "${LIT_SKIP_BUILD:-0}" != 1 ]; then
    KERNEL_REF="${KERNEL_REF:-stable}" "$here/build.sh"
    kver=$(cat "$root/build/kver")
fi
[ -n "$kver" ] || die "no build/kver; run build.sh first"
mkdir -p "$outdir"
kernel="$work/rootfs/opt/lit/vmlinuz-$kver"
initrd="$root/build/linuxlit-install-$kver.img"
img=${IMG_OUT:-"$outdir/linuxlit-system-$kver.img"}
[ -f "$kernel" ] || die "missing upstream kernel: $kernel"
[ -f "$initrd" ] || die "missing install initramfs: $initrd"

say "first idiot: $kernel"
say "second idiot: $initrd"
say "two-idiots system disk: $img ($system_size)"
rm -f "$img"
qemu-img create -f raw "$img" "$system_size" >/dev/null

say "installer QEMU RAM: ${qmem} MiB (LIT_MEM overrides; follows this machine)"
cmd=(qemu-system-x86_64 -machine q35 -nodefaults -m "$qmem" -smp 4
     -kernel "$kernel" -initrd "$initrd"
     -append "console=ttyS0 rdinit=/init sysrq=0 lit.install=/dev/vda lit.test=1"
     -drive "file=$img,if=virtio,format=raw"
     -display none -serial stdio -no-reboot)
if [ -e /dev/kvm ]; then
    cmd+=(-accel kvm -cpu host)
else
    say "no /dev/kvm; using TCG (slower)"
    cmd+=(-accel tcg -cpu max)
fi

say "installing the two idiots into $img"
python3 - "${cmd[@]}" <<'PY'
import os
import pty
import select
import subprocess
import sys
import time

master, slave = pty.openpty()
p = subprocess.Popen(sys.argv[1:], stdin=slave, stdout=slave,
                     stderr=slave, close_fds=True)
os.close(slave)
buf = b""
end = time.time() + 1800
while True:
    if time.time() > end:
        p.kill()
        p.wait()
        sys.exit("installer timed out")
    r, _, _ = select.select([master], [], [], 1.0)
    if r:
        try:
            data = os.read(master, 4096)
        except OSError:
            data = b""
        if data:
            sys.stdout.buffer.write(data)
            sys.stdout.buffer.flush()
            buf += data
            if b"Type ERASE" in buf:
                os.write(master, b"ERASE\n")
                buf = b""
    if p.poll() is not None:
        break
sys.exit(p.returncode or 0)
PY

[ -s "$img" ] || die "installer did not produce $img"
say "verifying $img"
sha256sum "$img" >"$img.sha256"
say "two-idiots system disk: $img ($(du -h "$img" | cut -f1) on disk, $system_size sparse)"
say "sha256: $(cut -d' ' -f1 "$img.sha256")"
say "burn to USB: sudo dd if=$img of=/dev/sdX bs=4M status=progress conv=fsync"
say "then boot the USB on any x86 machine; the guest install entry writes Arch/whatever into P3"
