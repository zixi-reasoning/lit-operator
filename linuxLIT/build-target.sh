#!/bin/sh
# On-target LIT build: this machine scans itself, compiles its own kernel,
# installs the result on P1/P2, and reboots into it.
#
# Runs from the build medium after `lit.build=1`; the medium carries the
# upstream kernel source, the lit-arch checkout, the x86_64 toolchain, and
# this script.  There is no cross compiler and no Rosetta here: the R9's
# own gcc/make produce the R9's kernel.
set -eu

ROOT=/opt/lit
SRC=$ROOT/linux
REPO=$ROOT/repo
FRAGMENT=$ROOT/kernel.config
WORK=/run/lit-build
PYTHON=/opt/miniconda3/bin/python

say() { printf 'lit-build: %s\n' "$*"; }
die() { printf 'lit-build: %s\n' "$*" >&2; exit 1; }

mkdir -p "$WORK"

# --- 1. scan this machine ---------------------------------------------
say "scanning this machine"
{
    echo "== dmi =="
    cat /sys/class/dmi/id/sys_vendor /sys/class/dmi/id/product_name \
        /sys/class/dmi/id/board_name 2>/dev/null || true
    echo "== pci =="
    lspci -nn 2>/dev/null || true
    echo "== usb =="
    lsusb 2>/dev/null || true
    echo "== net =="
    for n in /sys/class/net/*; do
        echo "$n"
        readlink -f "$n/device/driver" 2>/dev/null || true
    done
    echo "== block =="
    for b in /sys/block/*; do
        echo "$b"
        readlink -f "$b/device/driver" 2>/dev/null || true
    done
} >"$WORK/hardware.txt" 2>&1 || true
say "hardware scan: $WORK/hardware.txt"

# --- 2. configure and compile this machine's kernel -------------------
say "configuring the kernel for this machine"
[ -d "$SRC" ] || die "missing kernel source: $SRC"
[ -f "$FRAGMENT" ] || die "missing kernel fragment: $FRAGMENT"

cd "$SRC"
make ARCH=x86_64 tinyconfig
if [ -r /proc/config.gz ]; then
    zcat /proc/config.gz >.config
elif [ -r "/boot/config-$(uname -r)" ]; then
    cp "/boot/config-$(uname -r)" .config
fi
# Merge the LIT fragment over the bootstrap config.  The fragment carries
# the storage/NIC/USB drivers needed to reach the box after reboot.
scripts/kconfig/merge_config.sh -O "$SRC" -m .config "$FRAGMENT"
# Keep the drivers this boot actually used.  The fragment already covers
# the critical ones; localmodconfig trims the rest and adds the R9's own
# discovered modules.
if command -v lsmod >/dev/null 2>&1; then
    yes "" | make ARCH=x86_64 localmodconfig >/dev/null 2>&1 || true
fi
make ARCH=x86_64 olddefconfig
say "compiling the kernel with $(nproc) jobs"
make ARCH=x86_64 -j"$(nproc)" bzImage
kver=$(make ARCH=x86_64 -s kernelrelease)
say "kernel: $kver"
cp arch/x86/boot/bzImage "$ROOT/vmlinuz-$kver"
printf '%s\n' "$kver" >"$WORK/kver"

# --- 3. build the C engine for this machine ---------------------------
say "building the C engine with -march=native"
gcc -O3 -march=native -std=c11 -fPIC -fopenmp \
    -c "$REPO/lit/lit_core.c" -o "$WORK/lit_core.o"
gcc -O3 -march=native -std=c11 -fPIC -fopenmp \
    -c "$REPO/lit/litc.c" -o "$WORK/litc.o"
gcc -fopenmp -o /usr/bin/litc "$WORK/litc.o" "$WORK/lit_core.o" -lm
gcc -O2 -std=c11 -o /lit "$REPO/lit/main.c"

# --- 4. install P1/P2 and reboot into the new kernel ------------------
say "installing P1/P2 and rebooting into $kver"
LIT_KVER="$kver" LIT_BUILD=1 "$PYTHON" -c \
    "import sys; sys.path.insert(0, '$ROOT'); import install; install.run('auto')"
