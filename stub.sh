#!/bin/bash
# Linux LIT stub: the mimetic front door.
#
#   1. mkdir img
#   2. put the OS image you want in img/  (Arch ISO, raw .img, .qcow2)
#   3. ./stub.sh [--flash /dev/sdX]
#
# The stub scans img/, picks the image, prints this machine's CPU, builds
# the LIT rootfs with -march=native (the operator is a mimetic parasite:
# it becomes this machine), stages the guest image at /opt/lit/guest.img,
# and calls linuxLIT/mkiso.sh + linuxLIT/mkdisk.sh when they exist.
# Native = build on the machine that will run it; for a different i3
# target set LIT_MARCH=x86-64-v2 (SSE4.2 floor) or x86-64-v3 (AVX2).
# It never guesses about the target: --flash requires the word FLASH.
set -euo pipefail

root=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
imgdir=${IMG_DIR:-"$root/img"}
outdir=${OUT_DIR:-"$imgdir"}
march=${LIT_MARCH:-native}
system_size=${SYSTEM_SIZE:-32G}
flash=""
list=0

say() { printf 'stub: %s\n' "$*"; }
die() { printf 'stub: %s\n' "$*" >&2; exit 1; }

usage() {
    sed -n '2,12p' "$0" | sed 's/^# \{0,1\}//'
}

while [ $# -gt 0 ]; do
    case "$1" in
        --flash) [ $# -ge 2 ] || die "--flash needs a device"; flash=$2; shift 2 ;;
        --img-dir) [ $# -ge 2 ] || die "--img-dir needs a path"; imgdir=$2; shift 2 ;;
        --out) [ $# -ge 2 ] || die "--out needs a directory"; outdir=$2; shift 2 ;;
        --system-size) [ $# -ge 2 ] || die "--system-size needs a size"; system_size=$2; shift 2 ;;
        --list) list=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) die "unknown argument: $1" ;;
    esac
done

mkdir -p "$imgdir" "$outdir"
images=()
while IFS= read -r f; do
    images+=("$f")
done < <(find "$imgdir" -maxdepth 1 -type f \
    \( -iname '*.iso' -o -iname '*.img' -o -iname '*.raw' -o -iname '*.qcow2' \) \
    ! -iname 'linuxlit-*' ! -iname 'lit-*' ! -iname '*.sha256' | sort)
count=${#images[@]}

cpu="unknown"
if [ -r /proc/cpuinfo ]; then
    cpu=$(sed -n 's/^model name[[:space:]]*: //p' /proc/cpuinfo | head -1)
elif command -v sysctl >/dev/null 2>&1; then
    cpu=$(sysctl -n machdep.cpu.brand_string 2>/dev/null || echo unknown)
fi

say "CPU: ${cpu:-unknown}"
say "march: $march (native = the operator mimics this machine)"

if [ "$list" = 1 ] || [ "$count" -eq 0 ]; then
    if [ "$count" -eq 0 ]; then
        say "no image in $imgdir"
        say "put an Arch ISO or a raw/qcow2 image there, then run $0 again"
        say "  e.g. cp ~/Downloads/archlinux-*.iso $imgdir/"
        exit 1
    fi
    say "images in $imgdir:"
    for i in "${!images[@]}"; do
        printf '  [%d] %s (%s)\n' "$((i+1))" "${images[$i]}" \
            "$(du -h "${images[$i]}" | cut -f1)"
    done
    exit 0
fi

if [ "$count" -eq 1 ]; then
    image=${images[0]}
else
    say "choose the guest image:"
    for i in "${!images[@]}"; do
        printf '  [%d] %s\n' "$((i+1))" "${images[$i]}"
    done
    read -r -p 'image number: ' n
    case "$n" in ''|*[!0-9]*) die "invalid choice" ;; esac
    { [ "$n" -ge 1 ] && [ "$n" -le "$count" ]; } || die "invalid choice"
    image=${images[$((n-1))]}
fi
[ -s "$image" ] || die "image is empty: $image"
say "guest image: $image ($(du -h "$image" | cut -f1))"

[ "$(uname -s)" = Linux ] || die "build/flash must run on the Fedora 44 R9 (Linux), not $(uname -s)"
[ -x "$root/linuxLIT/build.sh" ] || die "missing linuxLIT/build.sh"

guest_image=$image
case "$image" in
    *.qcow2|*.QCOW2)
        command -v qemu-img >/dev/null || die "qemu-img is needed to convert $image"
        guest_image="$imgdir/.guest-raw.img"
        say "converting qcow2 -> raw: $guest_image"
        qemu-img convert -O raw "$image" "$guest_image"
        ;;
esac

say "building the LIT rootfs (the upstream kernel is built here too)"
KERNEL_REF="${KERNEL_REF:-stable}" KERNEL_SRC="${KERNEL_SRC:-}" \
    LIT_MARCH="$march" GUEST_IMAGE="$guest_image" \
    "$root/linuxLIT/build.sh"
kver=$(cat "$root/build/kver" 2>/dev/null || true)
[ -n "$kver" ] || die "build.sh did not write build/kver"
say "kernel: $kver (upstream, not the distro kernel)"

if [ -x "$root/linuxLIT/mkiso.sh" ]; then
    say "building the install/live ISO"
    LIT_SKIP_BUILD=1 KVER="$kver" LIT_MARCH="$march" \
        GUEST_IMAGE="$guest_image" OUT_DIR="$outdir" \
        "$root/linuxLIT/mkiso.sh"
fi
if [ -x "$root/linuxLIT/mkdisk.sh" ]; then
    say "building the raw system disk (P3 = LITGUEST)"
    LIT_SKIP_BUILD=1 KVER="$kver" LIT_MARCH="$march" \
        GUEST_IMAGE="$guest_image" OUT_DIR="$outdir" \
        SYSTEM_SIZE="$system_size" "$root/linuxLIT/mkdisk.sh"
fi

artifact=""
for f in "$outdir/linuxlit-system-$kver.img" \
         "$outdir/linuxlit-install-$kver.iso" \
         "$root/build/linuxlit-system-$kver.img" \
         "$root/build/linuxlit-install-$kver.iso"; do
    [ -f "$f" ] && { artifact=$f; break; }
done
if [ -z "$artifact" ]; then
    say "rootfs/initramfs built; no system-disk artifact yet"
    say "next: linuxLIT/mkiso.sh + linuxLIT/mkdisk.sh (P1 ESP / P2 LITROOT / P3 LITGUEST)"
    exit 0
fi
say "artifact: $artifact ($(du -h "$artifact" | cut -f1))"
say "sha256: $(sha256sum "$artifact" | cut -d' ' -f1)"

if [ -n "$flash" ]; then
    [ -b "$flash" ] || die "$flash is not a block device"
    say "target:"
    lsblk -o NAME,SIZE,TYPE,TRAN,MODEL,SERIAL "$flash" 2>/dev/null || true
    printf 'Type FLASH to write %s to %s: ' "$artifact" "$flash"
    read -r answer
    [ "$answer" = FLASH ] || die "aborted"
    for p in "$flash"*; do
        mountpoint -q "$p" && umount "$p" || true
    done
    dd if="$artifact" of="$flash" bs=4M status=progress conv=fsync
    sync
    say "done; boot the USB on the target machine"
else
    say "write it to a USB:"
    say "  sudo dd if=$artifact of=/dev/sdX bs=4M status=progress conv=fsync"
    say "or rerun: $0 --flash /dev/sdX"
fi
