#!/bin/bash
# Lit stub: build the native LIT host system (kernel + /lit + ISO).
#
# Two idiots:
#   - The first idiot is the classic modern CPU, driven by the upstream
#     Linux kernel.  It executes the low-level bytecode: 64-bit
#     instructions, 32-bit immediate fields, everything reduced to 64-bit
#     adds and subtracts.
#   - The second idiot is LIT.  It is a native C executable that links the
#     algebraic core.  `litc` runs LIT bytecode, and `litc --python`
#     ingests raw Python 16-bit code units into the same VF machine;
#     there is no CPython interface, no QEMU and no guest VM.
#
# The stub is the assembler of the two idiots, the one "make":
#   ./stub.sh [--flash /dev/diskN] [--march x86-64-v3]
#     pull upstream Linux (KERNEL_REF=stable|master, or KERNEL_SRC=tree),
#     assemble the LIT rootfs (C core + /lit + litc), and build the
#     install/live ISO.  --flash burns that one-time install medium to a
#     USB; boot it on the host and the installer writes P1 (ESP) + P2
#     (LITROOT).  After that, Run LIT starts the C init, which enters
#     the Python world.
#
# The kernel is upstream Linux with linuxLIT/kernel.config, no distro
# kernel and no distro userland.  The only userland is /init + /lit.
# Not Apple-exclusive: any x86 Linux kernel plus the LIT host; the
# operation level is Apple (KISS, one dumb interface), not the hardware.
#
# The build runs natively on a Linux x86_64 host, or inside a Linux x86_64
# container (Docker/Podman) on macOS/ARM.  The container is the build
# toolchain only; there is no QEMU in the product.
#
# Native = build on the machine that will run it.  On a container host the
# default is x86-64-v3 (AVX2); set LIT_MARCH=x86-64-v2 for the i3 floor, or
# run the stub natively on the R9 for -march=native.
#
# It never guesses about the target: --flash requires the word FLASH.
set -euo pipefail

root=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
outdir=${OUT_DIR:-"$root/img"}
march=${LIT_MARCH:-}
kernel_ref=${KERNEL_REF:-stable}
kernel_src=${KERNEL_SRC:-}
flash=""
build_medium=${LIT_MEDIUM:-0}
build_incremental=${LIT_INCREMENTAL:-0}
force_native=0
force_container=0
build_image=${LIT_BUILD_IMAGE:-linuxlit-build}
build_platform=${LIT_BUILD_PLATFORM:-linux/amd64}
# Hermes source: fetch a fresh upstream checkout by default.  HERMES_SRC
# can point at a local checkout instead; the box still gets a brand-new
# /root/.hermes (no Mac config, no history) from build.sh.
hermes_src=${HERMES_SRC:-}
hermes_ref=${HERMES_REF:-}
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
Lit stub: build the native LIT host system (kernel + /lit + ISO).

Two idiots:
  the first idiot is the classic modern CPU, driven by the upstream Linux
  kernel; it executes the low-level bytecode (64-bit instructions, 32-bit
  immediate fields).  The second idiot is LIT: the C core (`lit_core.h`)
  and the C-only `litc` engine.  `litc --python` ingests raw Python
  16-bit code units; there is no CPython interface, no QEMU, and no
  guest VM.

The stub assembles them, the one "make":
  ./stub.sh [--flash /dev/diskN]
     pull the first idiot (upstream Linux: KERNEL_REF=stable|master, or
     KERNEL_SRC=tree) -> assemble the LIT rootfs (C core + /lit + litc)
     -> build the install/live ISO -> --flash burns that one-time install
     medium to a USB.  Boot it on the host; the installer writes P1
     (ESP) + P2 (LITROOT).  Run LIT then starts the C init and enters
     the Python world.

Not Apple-exclusive: any x86 Linux kernel (upstream stable/master, or
KERNEL_SRC) plus the LIT host; the operation level is Apple (KISS, one
dumb interface), not the hardware.  The build runs natively on Linux
x86_64, or in a Linux x86_64 container (Docker/Podman) on macOS/ARM; the
container is the toolchain only.

Options:
  --flash DEV          write the install medium (ISO) to DEV; the USB is
                       one-time media: boot it on the host and the
                       installer writes P1 (ESP) + P2 (LITROOT)
  --build-medium       build a self-build medium instead of a prebuilt
                       install medium: the target scans itself, compiles
                       its own kernel, installs, and reboots
  --incremental        keep .linuxLIT/build and reuse kernel objects,
                       Miniconda, and the rootfs; only rebuild what changed
  --march MARCH        native, x86-64-v2 (i3), x86-64-v3 (AVX2)
  --kernel-ref REF     stable (default), master, or a version
  --kernel-src PATH    existing upstream Linux tree
  --out PATH           output directory (default img/)
  --native             force a native Linux x86_64 build
  --container          force the Docker/Podman build container
  -h, --help           this text

Environment:
  HERMES_SRC=PATH      existing Hermes checkout (default: fetch upstream)
  HERMES_REF=REF       Hermes git ref when fetching upstream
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
        --build-medium) build_medium=1; shift ;;
        --incremental) build_incremental=1; shift ;;
        --out) [ $# -ge 2 ] || die "--out needs a directory"; outdir=$2; shift 2 ;;
        --march) [ $# -ge 2 ] || die "--march needs a value"; march=$2; shift 2 ;;
        --kernel-ref) [ $# -ge 2 ] || die "--kernel-ref needs a value"; kernel_ref=$2; shift 2 ;;
        --kernel-src) [ $# -ge 2 ] || die "--kernel-src needs a path"; kernel_src=$2; shift 2 ;;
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

build_native() {
    # Every burn starts clean: no stale .linuxLIT, no stale build/, no
    # stale linuxlit-* artifact in the output directory.  This runs inside
    # the container in container mode, where root can unlink whatever the
    # previous burn left behind.
    if [ "$build_incremental" = 1 ]; then
        say "incremental: keeping .linuxLIT/build (kernel objects, Miniconda, rootfs)"
    else
        clean_dir "$root/.linuxLIT" "$root/build"
    fi
    rm -f "$outdir"/linuxlit-*.iso "$outdir"/linuxlit-*.sha256
    [ -x "$root/linuxLIT/build.sh" ] || die "missing linuxLIT/build.sh"
    say "pulling the first idiot (upstream Linux kernel source) and assembling the native LIT host"
    KERNEL_REF="$kernel_ref" KERNEL_SRC="$kernel_src" LIT_MARCH="$march" \
        LIT_MEDIUM="$build_medium" LIT_INCREMENTAL="$build_incremental" \
        HERMES_SRC="$hermes_src" HERMES_REF="$hermes_ref" \
        "$root/linuxLIT/build.sh"
    kver=$(cat "$root/build/kver" 2>/dev/null || true)
    [ -n "$kver" ] || die "build.sh did not write build/kver"
    say "first idiot: Linux $kver (upstream source, not the distro kernel)"
    [ -x "$root/linuxLIT/mkiso.sh" ] || die "missing linuxLIT/mkiso.sh"
    say "assembling the native LIT host into the install/live ISO"
    LIT_SKIP_BUILD=1 KVER="$kver" LIT_MARCH="$march" OUT_DIR="$outdir" \
        "$root/linuxLIT/mkiso.sh"
}

container_build() {
    # The clean and the build run inside the container (as root): files
    # created through virtiofs are root-owned, and the host user cannot
    # unlink them.  The inner stub's build_native cleans .linuxLIT/build
    # and the linuxlit-* artifacts before it assembles anything.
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
    say "the container is the toolchain only; the product is upstream Linux + the native LIT host"
    [ -f "$root/linuxLIT/Containerfile" ] || die "missing linuxLIT/Containerfile"
    say "building the build container image $build_image ($build_platform); the toolchain only"
    "$engine" build --platform "$build_platform" -t "$build_image" \
        -f "$root/linuxLIT/Containerfile" "$root"
    mounts=(-v "$root:/work" -v "$outdir:/out")
    kernel_arg=""
    kernel_env=()
    if [ -n "$kernel_src" ]; then
        mounts+=(-v "$kernel_src:/kernel-src")
        kernel_arg="--kernel-src /kernel-src"
        kernel_env=(-e KERNEL_SRC=/kernel-src)
    fi
    hermes_env=()
    if [ -n "$hermes_src" ]; then
        [ -d "$hermes_src" ] || die "HERMES_SRC is not a directory: $hermes_src"
        mounts+=(-v "$hermes_src:/hermes-src:ro")
        hermes_env=(-e HERMES_SRC=/hermes-src)
    fi
    if [ -n "$hermes_ref" ]; then
        hermes_env+=(-e HERMES_REF="$hermes_ref")
    fi
    "$engine" run --rm --platform "$build_platform" "${mounts[@]}" -w /work \
        -e LIT_IN_CONTAINER=1 -e LIT_MARCH="$march" \
        -e LIT_MEDIUM="$build_medium" -e LIT_INCREMENTAL="$build_incremental" \
        -e KERNEL_REF="$kernel_ref" \
        -e MINICONDA_URL="${MINICONDA_URL:-https://mirror.sysu.edu.cn/anaconda/miniconda/Miniconda3-latest-Linux-x86_64.sh}" \
        ${kernel_env[@]+"${kernel_env[@]}"} \
        ${hermes_env[@]+"${hermes_env[@]}"} \
        "$build_image" \
        /work/stub.sh --native --out /out --march "$march" \
            --kernel-ref "$kernel_ref" $kernel_arg
}

finish() {
    [ -n "${kver:-}" ] || kver=$(cat "$root/build/kver" 2>/dev/null || true)
    artifact="$outdir/linuxlit-install-$kver.iso"
    if [ ! -f "$artifact" ]; then
        artifact="$root/build/linuxlit-install-$kver.iso"
    fi
    if [ ! -f "$artifact" ]; then
        say "the native LIT rootfs/initramfs is built; no ISO yet"
        say "next: assemble the install/live ISO with linuxLIT/mkiso.sh"
        exit 0
    fi
    say "install medium (one-time USB): $artifact ($(du -h "$artifact" | cut -f1))"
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
        diskutil unmountDisk force "$flash" >/dev/null 2>&1 ||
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
    say "done; boot the USB on any x86 machine; the installer writes P1/P2 and Run LIT enters the Python world"
}

mkdir -p "$outdir"
say "CPU: $(cpu_name) (the first idiot)"
say "march: $march (the first idiot's dialect; native = the operator mimics this machine)"
if [ "$container" = 1 ]; then
    container_build
else
    build_native
fi
finish
