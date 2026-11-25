#!/bin/bash
# Lit stub: the two-idiots assembler (the "stump", the make).
#
# Two idiots:
#   - The first idiot is the classic modern CPU, driven by the upstream
#     Linux kernel.  It executes the low-level bytecode: 64-bit
#     instructions, 32-bit immediate fields, everything reduced to 64-bit
#     adds and subtracts.  Every OS runs on it, which is why Python has to
#     compile down to it first and is slow at seconds scale.
#   - The second idiot is LIT.  It executes Python's high-level bytecode.
#     Python can turn a whole callable/code/bytes object, an ELF, a live
#     PID, even QEMU's 16-bit code units into bytecode, and LIT runs it in
#     <=65 strict-less steps over 64-bit symbols, broadcast across parallel
#     clusters.  `lit flat` is the six-item graph sequence F^2, F^4, F^8,
#     F^16, F^32, F^64; one tick applies the last item, the 64x apply that
#     flattens a whole high-level program into one apply.
#
# Division of labour: LIT runs the high-level bytecode; the CPU drives the
# Linux kernel (the first operator layer) to run LIT's low-level bytecode;
# the only userland above the kernel is /init + /lit (the second idiot),
# with QEMU as the guest's machine.
#
# This stub is the assembler of the two idiots, the one "make":
#   1. mkdir img
#   2. put the OS image you want in img/ (Alpine virt ISO, raw .img, .qcow2)
#      -- that is QEMU's guest machine, and its 16-bit code units become
#      the second idiot's bytecode.
#   3. ./stub.sh [--flash /dev/diskN] [--system-size 56G] [--march x86-64-v3]
#      pulls the first idiot (upstream Linux source: KERNEL_REF=stable,
#      KERNEL_REF=master, or KERNEL_SRC=tree), assembles the second idiot
#      (the LIT userland: Miniconda CPython + /init + /lit + QEMU + the lit
#      extension), assembles the two idiots into the install/live ISO and
#      the raw P1/P2/P3 system disk, and with --flash burns them to a USB.
#      The two idiots then spread to any x86 machine that boots it.
#
# The kernel is upstream Linux with linuxLIT/kernel.config, no distro kernel,
# no distro userland; the only userland program is /init + /lit, the ABI
# that runs LIT.  Not Apple-exclusive: any x86 Linux kernel (upstream
# stable/master, or KERNEL_SRC) plus the LIT userland; the operation level
# is Apple (KISS, one dumb interface), not the hardware.
#
# The build runs natively on a Linux x86_64 host, or inside a Linux x86_64
# container (Docker/Podman) on macOS/ARM.  The container is the build
# toolchain only; the product stays upstream Linux + Miniconda + QEMU + LIT.
#
# The kernel source is fetched to .linuxLIT/linux (or KERNEL_SRC).  That is
# the upstream Linux source, not a distro tree.  Commit and ship the stub,
# not the source tree.
#
# Native = build on the machine that will run it.  On a container host the
# default is x86-64-v3 (AVX2); set LIT_MARCH=x86-64-v2 for the i3 floor, or
# run the stub natively on the R9 for -march=native.  An i3 must see an
# effect: CPU-first, no GPU dependency.
#
# It never guesses about the target: --flash requires the word FLASH.
set -euo pipefail

root=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
imgdir=${IMG_DIR:-"$root/img"}
outdir=${OUT_DIR:-"$imgdir"}
system_size=${SYSTEM_SIZE:-32G}
system_size_set=0
if [ -n "${SYSTEM_SIZE:-}" ]; then system_size_set=1; fi
march=${LIT_MARCH:-}
kernel_ref=${KERNEL_REF:-stable}
kernel_src=${KERNEL_SRC:-}
flash=""
want_disk=0
list=0
force_native=0
force_container=0
build_image=${LIT_BUILD_IMAGE:-linuxlit-build}
build_platform=${LIT_BUILD_PLATFORM:-linux/amd64}
if [ "${LIT_CONTAINER:-}" = 1 ]; then force_container=1; fi
if [ "${LIT_NATIVE:-}" = 1 ]; then force_native=1; fi

say() { printf 'stub: %s\n' "$*"; }
die() { printf 'stub: %s\n' "$*" >&2; exit 1; }

clean_dir() {
    # Every burn starts from an empty work tree.  On a macOS host the
    # repo is a virtiofs mount, and Finder can drop .DS_Store back into a
    # directory between the last unlink and the rmdir, which makes
    # `rm -rf` fail with "Directory not empty".  Retry the wipe; a second
    # pass always wins the race.
    local d i
    for d in "$@"; do
        for i in 1 2 3 4 5; do
            rm -rf "$d" 2>/dev/null && break
            sleep 0.2
        done
        rm -rf "$d" || die "cannot clean $d"
    done
}

usage() {
    cat <<'EOF'
Lit stub: the two-idiots assembler (the "stump", the make).

Two idiots:
  the first idiot is the classic modern CPU, driven by the upstream Linux
  kernel; it executes the low-level bytecode (64-bit instructions, 32-bit
  immediate fields).  The second idiot is LIT; it executes Python's
  high-level bytecode -- a whole callable/code/bytes object, an ELF, a
  live PID, even QEMU's 16-bit code units -- in <=65 strict-less steps
  over 64-bit symbols, broadcast across parallel clusters.  lit flat is
  the six-item graph sequence F^2..F^64; one tick applies F^64, the 64x
  apply.

  LIT runs the high-level bytecode; the CPU drives the Linux kernel (the
  first operator layer) to run LIT's low-level bytecode; the only userland
  above the kernel is /init + /lit (the second idiot), with QEMU as the
  guest's machine.

The stub assembles them, the one "make":
  1. mkdir img
  2. put the OS image you want in img/ (Alpine virt ISO, raw .img, .qcow2)
  3. ./stub.sh [--flash /dev/diskN] [--disk]
     pull the first idiot (upstream Linux: KERNEL_REF=stable|master, or
     KERNEL_SRC=tree) -> assemble the second idiot (the LIT userland:
     Miniconda CPython + /init + /lit + QEMU + the lit extension) ->
     assemble the two idiots into the install/live ISO -> --flash burns
     that one-time install medium to a USB.  Boot it on the host and the
     installer writes P1/P2 to the host disk and P3 = the rest of that
     disk (1 TB or 800 TB, it does not matter).
     --disk builds the raw P1/P2/P3 system disk instead (a ready system
     on the USB itself, P3 sized by --system-size).

Not Apple-exclusive: any x86 Linux kernel (upstream stable/master, or
KERNEL_SRC) plus the LIT userland; the operation level is Apple (KISS, one
dumb interface), not the hardware.  The build runs natively on Linux
x86_64, or in a Linux x86_64 container (Docker/Podman) on macOS/ARM; the
container is the toolchain only.

Options:
  --flash DEV          write the install medium (ISO) to DEV; the USB is
                       one-time media: boot it on the host, the installer
                       puts P1/P2 on the host disk and P3 = the rest
  --disk               build/flash a ready P1/P2/P3 system disk instead
                       of the install medium (P3 sized by --system-size)
  --system-size SIZE   ready system disk size (with --disk; default 32G,
                       auto from the flash device)
  --march MARCH        native, x86-64-v2 (i3), x86-64-v3 (AVX2)
  --kernel-ref REF     stable (default), master, or a version
  --kernel-src PATH    existing upstream Linux tree
  --img-dir PATH       guest image directory (default img/)
  --out PATH           output directory (default img/)
  --list               list guest images and exit
  --native             force a native Linux x86_64 build
  --container          force the Docker/Podman build container
  -h, --help           this text
EOF
}

sha256() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | cut -d' ' -f1
    else
        shasum -a 256 "$1" | cut -d' ' -f1
    fi
}

cpu_name() {
    if [ -r /proc/cpuinfo ]; then
        sed -n 's/^model name[[:space:]]*: //p' /proc/cpuinfo | head -1
    elif command -v sysctl >/dev/null 2>&1; then
        sysctl -n machdep.cpu.brand_string 2>/dev/null || echo unknown
    else
        echo unknown
    fi
}

while [ $# -gt 0 ]; do
    case "$1" in
        --flash) [ $# -ge 2 ] || die "--flash needs a device"; flash=$2; shift 2 ;;
        --disk) want_disk=1; shift ;;
        --img-dir) [ $# -ge 2 ] || die "--img-dir needs a path"; imgdir=$2; shift 2 ;;
        --out) [ $# -ge 2 ] || die "--out needs a directory"; outdir=$2; shift 2 ;;
        --system-size) [ $# -ge 2 ] || die "--system-size needs a size"; system_size=$2; system_size_set=1; shift 2 ;;
        --march) [ $# -ge 2 ] || die "--march needs a value"; march=$2; shift 2 ;;
        --kernel-ref) [ $# -ge 2 ] || die "--kernel-ref needs a value"; kernel_ref=$2; shift 2 ;;
        --kernel-src) [ $# -ge 2 ] || die "--kernel-src needs a path"; kernel_src=$2; shift 2 ;;
        --list) list=1; shift ;;
        --native) force_native=1; shift ;;
        --container) force_container=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) die "unknown argument: $1" ;;
    esac
done

host_os=$(uname -s)
host_arch=$(uname -m)
native=0
if [ "${LIT_IN_CONTAINER:-0}" = 1 ]; then
    native=1
elif [ "$host_os" = Linux ] && [ "$host_arch" = x86_64 ]; then
    native=1
fi
container=0
if [ "$native" = 0 ]; then container=1; fi
if [ "$force_native" = 1 ]; then
    if [ "$host_os" != Linux ] || [ "$host_arch" != x86_64 ]; then
        if [ "${LIT_IN_CONTAINER:-0}" != 1 ]; then
            die "--native needs a Linux x86_64 host; use --container here"
        fi
    fi
    native=1; container=0
fi
if [ "$force_container" = 1 ]; then
    native=0; container=1
fi
if [ -z "$march" ]; then
    if [ "$native" = 1 ] && [ "${LIT_IN_CONTAINER:-0}" != 1 ]; then
        march=native
    else
        march=x86-64-v3
    fi
fi
if [ -n "$flash" ] && [ "$want_disk" = 1 ] && [ "$system_size_set" = 0 ]; then
    bytes=""
    if [ "$host_os" = Darwin ]; then
        bytes=$(diskutil info -plist "$flash" 2>/dev/null |
            plutil -extract TotalSize raw -o - - 2>/dev/null || true)
    else
        bytes=$(blockdev --getsize64 "$flash" 2>/dev/null || true)
    fi
    if [ -n "$bytes" ]; then
        if [ "$bytes" -gt 0 ] 2>/dev/null; then
            gib=$((bytes / 1073741824))
            if [ "$gib" -gt 2 ]; then system_size="$((gib - 2))G"; fi
            say "system disk: $system_size (auto from $flash; P1/P2/P3, the home of the two idiots)"
        fi
    fi
fi

scan_images() {
    images=()
    while IFS= read -r f; do
        images+=("$f")
    done < <(find "$imgdir" -maxdepth 1 -type f \
        \( -iname '*.iso' -o -iname '*.img' -o -iname '*.raw' -o -iname '*.qcow2' \) \
        ! -iname 'linuxlit-*' ! -iname 'lit-*' ! -iname '*.sha256' | sort)
    count=${#images[@]}
}

list_images() {
    scan_images
    if [ "$count" -eq 0 ]; then
        say "no guest image in $imgdir"
        say "put the OS image there (Alpine virt ISO, raw .img, .qcow2) -- QEMU turns it into 16-bit code units -- then run $0 again"
        exit 1
    fi
    say "guest images in $imgdir (QEMU's machine):"
    for i in "${!images[@]}"; do
        printf '  [%d] %s (%s)\n' "$((i+1))" "${images[$i]}" \
            "$(du -h "${images[$i]}" | cut -f1)"
    done
}

select_image() {
    if [ -n "${GUEST_IMAGE:-}" ]; then
        image=$GUEST_IMAGE
        return 0
    fi
    scan_images
    if [ "$count" -eq 0 ]; then
        say "no guest image in $imgdir"
        say "put the OS image there (Alpine virt ISO, raw .img, .qcow2) -- QEMU turns it into 16-bit code units -- then run $0 again"
        exit 1
    fi
    if [ "$count" -eq 1 ]; then
        image=${images[0]}
        return 0
    fi
    say "choose the guest image (QEMU runs it as 16-bit code units):"
    for i in "${!images[@]}"; do
        printf '  [%d] %s\n' "$((i+1))" "${images[$i]}"
    done
    read -r -p 'image number: ' n
    case "$n" in ''|*[!0-9]*) die "invalid choice" ;; esac
    if [ "$n" -lt 1 ] || [ "$n" -gt "$count" ]; then die "invalid choice"; fi
    image=${images[$((n-1))]}
}

build_native() {
    # Every burn starts clean: no stale .linuxLIT, no stale build/, no
    # stale linuxlit-* artifact in the output directory.  This runs inside
    # the container in container mode, where root can unlink whatever the
    # previous burn left behind.
    clean_dir "$root/.linuxLIT" "$root/build"
    rm -f "$outdir"/linuxlit-*.img "$outdir"/linuxlit-*.iso "$outdir"/linuxlit-*.sha256
    select_image
    [ -s "$image" ] || die "image is empty: $image"
    say "guest image: $image ($(du -h "$image" | cut -f1)); QEMU's 16-bit code units, the second idiot's input"
    guest_image=$image
    case "$image" in
        *.qcow2|*.QCOW2)
            command -v qemu-img >/dev/null || die "qemu-img is needed to convert $image"
            guest_image="$imgdir/.guest-raw.img"
            say "converting qcow2 -> raw for QEMU: $guest_image"
            qemu-img convert -O raw "$image" "$guest_image"
            ;;
    esac
    [ -x "$root/linuxLIT/build.sh" ] || die "missing linuxLIT/build.sh"
    say "pulling the first idiot (upstream Linux kernel source) and assembling the second idiot (the LIT userland)"
    KERNEL_REF="$kernel_ref" KERNEL_SRC="$kernel_src" LIT_MARCH="$march" \
        GUEST_IMAGE="$guest_image" "$root/linuxLIT/build.sh"
    kver=$(cat "$root/build/kver" 2>/dev/null || true)
    [ -n "$kver" ] || die "build.sh did not write build/kver"
    say "first idiot: Linux $kver (upstream source, not the distro kernel)"
    if [ -x "$root/linuxLIT/mkiso.sh" ]; then
        say "assembling the two idiots into the install/live ISO"
        LIT_SKIP_BUILD=1 KVER="$kver" LIT_MARCH="$march" \
            GUEST_IMAGE="$guest_image" OUT_DIR="$outdir" \
            "$root/linuxLIT/mkiso.sh"
    fi
    if [ "$want_disk" = 1 ] && [ -x "$root/linuxLIT/mkdisk.sh" ]; then
        say "assembling the two idiots into the raw system disk (P1/P2/P3)"
        LIT_SKIP_BUILD=1 KVER="$kver" LIT_MARCH="$march" \
            GUEST_IMAGE="$guest_image" OUT_DIR="$outdir" \
            SYSTEM_SIZE="$system_size" "$root/linuxLIT/mkdisk.sh"
    elif [ "$want_disk" = 0 ]; then
        say "install medium only (the USB is one-time media); pass --disk for a ready P1/P2/P3 system disk"
    fi
}

container_build() {
    # Every burn starts clean: no stale .linuxLIT, no stale build/, no
    # stale linuxlit-* artifact in the output directory.  The clean runs
    # inside the container (as root), not on this host: files created by
    # the build container through virtiofs are root-owned, and the host
    # user cannot unlink them (rm: Directory not empty).  The inner stub's
    # build_native does `rm -rf .linuxLIT build` and the linuxlit-*
    # artifacts before it assembles anything.
    engine=""
    for c in docker podman; do
        if command -v "$c" >/dev/null 2>&1; then engine=$c; break; fi
    done
    if [ -z "$engine" ]; then
        say "no Docker/Podman on this $host_os/$host_arch host to assemble the two idiots"
        say "either run this stub on Linux x86_64 (native), or install a Linux x86_64 container:"
        say "  brew install colima docker"
        say "  colima start --arch x86_64 --cpu 8 --memory 8"
        exit 1
    fi
    say "build host: $host_os/$host_arch -> Linux x86_64 container ($build_image); the toolchain that assembles the two idiots"
    say "the container is the toolchain only; the product is the two idiots: upstream Linux + LIT"
    if ! "$engine" image inspect "$build_image" >/dev/null 2>&1; then
        [ -f "$root/linuxLIT/Containerfile" ] || die "missing linuxLIT/Containerfile"
        say "building the build container image $build_image ($build_platform); the toolchain only"
        "$engine" build --platform "$build_platform" -t "$build_image" \
            -f "$root/linuxLIT/Containerfile" "$root"
    fi
    select_image
    [ -s "$image" ] || die "image is empty: $image"
    say "guest image: $image ($(du -h "$image" | cut -f1)); QEMU's 16-bit code units, the second idiot's input"
    guest_image=$image
    case "$image" in
        *.qcow2|*.QCOW2)
            command -v qemu-img >/dev/null || die "qemu-img is needed to convert $image"
            guest_image="$imgdir/.guest-raw.img"
            say "converting qcow2 -> raw for QEMU: $guest_image"
            qemu-img convert -O raw "$image" "$guest_image"
            ;;
    esac
    guest_c=/img/$(basename "$guest_image")
    mounts=(-v "$root:/work" -v "$imgdir:/img" -v "$outdir:/out")
    kernel_arg=""
    disk_arg=""
    if [ "$want_disk" = 1 ]; then disk_arg="--disk"; fi
    kernel_env=()
    if [ -n "$kernel_src" ]; then
        mounts+=(-v "$kernel_src:/kernel-src")
        kernel_arg="--kernel-src /kernel-src"
        kernel_env=(-e KERNEL_SRC=/kernel-src)
    fi
    "$engine" run --rm --platform "$build_platform" "${mounts[@]}" -w /work \
        -e LIT_IN_CONTAINER=1 -e LIT_MARCH="$march" \
        -e KERNEL_REF="$kernel_ref" \
        -e MINICONDA_URL="${MINICONDA_URL:-https://mirror.sysu.edu.cn/anaconda/miniconda/Miniconda3-latest-Linux-x86_64.sh}" \
        -e GUEST_IMAGE="$guest_c" -e OUT_DIR=/out -e SYSTEM_SIZE="$system_size" \
        ${kernel_env[@]+"${kernel_env[@]}"} \
        "$build_image" \
        /work/stub.sh --native --img-dir /img --out /out \
            --system-size "$system_size" --march "$march" \
            --kernel-ref "$kernel_ref" $kernel_arg $disk_arg
}

finish() {
    [ -n "${kver:-}" ] || kver=$(cat "$root/build/kver" 2>/dev/null || true)
    if [ "$want_disk" = 1 ]; then
        order=("$outdir/linuxlit-system-$kver.img" \
               "$root/build/linuxlit-system-$kver.img" \
               "$outdir/linuxlit-install-$kver.iso" \
               "$root/build/linuxlit-install-$kver.iso")
    else
        order=("$outdir/linuxlit-install-$kver.iso" \
               "$root/build/linuxlit-install-$kver.iso" \
               "$outdir/linuxlit-system-$kver.img" \
               "$root/build/linuxlit-system-$kver.img")
    fi
    artifact=""
    for f in "${order[@]}"; do
        if [ -f "$f" ]; then artifact=$f; break; fi
    done
    if [ -z "$artifact" ]; then
        say "the second idiot's rootfs/initramfs is built; no two-idiots artifact yet"
        say "next: assemble the two idiots with linuxLIT/mkiso.sh + linuxLIT/mkdisk.sh"
        exit 0
    fi
    if [ "$want_disk" = 1 ]; then
        say "ready system disk (P1/P2/P3): $artifact ($(du -h "$artifact" | cut -f1))"
    else
        say "install medium (one-time USB): $artifact ($(du -h "$artifact" | cut -f1))"
    fi
    say "sha256: $(sha256 "$artifact")"
    if [ -n "$flash" ]; then
        flash_device
    else
        say "burn the two idiots to a USB:"
        if [ "$host_os" = Darwin ]; then
            say "  diskutil unmountDisk /dev/diskN; sudo dd if=$artifact of=/dev/rdiskN bs=4m; sync"
        else
            say "  sudo dd if=$artifact of=/dev/sdX bs=4M status=progress conv=fsync"
        fi
        say "or rerun: $0 --flash /dev/diskN (the two idiots spread from here)"
    fi
}

flash_device() {
    if [ "$host_os" = Darwin ]; then
        [ -e "$flash" ] || die "$flash does not exist"
        say "flash target:"
        diskutil info "$flash" 2>/dev/null |
            sed -n 's/^ *\(Device \/ Media Name\|Disk Size\|Protocol\|Removable Media\):/  \1:/p' || true
        printf 'Type FLASH to write %s to %s: ' "$artifact" "$flash"
        read -r answer || die "no FLASH on stdin; run this in a terminal"
        answer=$(printf '%s' "$answer" | tr '[:lower:]' '[:upper:]')
        [ "$answer" = FLASH ] || die "aborted (got '$answer')"
        diskutil unmountDisk "$flash" >/dev/null
        raw=/dev/r${flash#/dev/}
        sudo dd if="$artifact" of="$raw" bs=4m
        sync
        say "flashed; the medium now reports:"
        diskutil list "$flash" 2>/dev/null | sed -n '1,9p' || true
        diskutil eject "$flash" >/dev/null 2>&1 || true
    else
        [ -b "$flash" ] || die "$flash is not a block device"
        say "flash target:"
        lsblk -o NAME,SIZE,TYPE,TRAN,MODEL,SERIAL "$flash" 2>/dev/null || true
        printf 'Type FLASH to write %s to %s: ' "$artifact" "$flash"
        read -r answer || die "no FLASH on stdin; run this in a terminal"
        answer=$(printf '%s' "$answer" | tr '[:lower:]' '[:upper:]')
        [ "$answer" = FLASH ] || die "aborted (got '$answer')"
        for p in "$flash"*; do
            [ "$p" = "$flash" ] && continue
            if mountpoint -q "$p"; then sudo umount "$p"; fi
        done
        sudo dd if="$artifact" of="$flash" bs=4M status=progress conv=fsync
        sync
    fi
    say "done; boot the USB on any x86 machine and the two idiots spread"
}

mkdir -p "$imgdir" "$outdir"
if [ "$list" = 1 ]; then
    list_images
    exit 0
fi
say "CPU: $(cpu_name) (the first idiot)"
say "march: $march (the first idiot's dialect; native = the operator mimics this machine)"
if [ "$container" = 1 ]; then
    container_build
else
    build_native
fi
finish
