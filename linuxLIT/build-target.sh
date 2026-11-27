#!/bin/sh
# On-target LIT build: this machine scans itself, compiles its own kernel,
# installs the result on P1/P2, and reboots into it.
#
# Runs from the build medium after `lit.build=1`; the medium carries the
# upstream kernel source, the lit-arch checkout, the x86_64 toolchain, and
# this script.  There is no cross compiler and no Rosetta here: the R9's
# own gcc/make produce the R9's kernel.
#
# Observability (the box is headless):
#   - the serial/screen console prints every stage;
#   - /run/lit-build/status holds the current stage;
#   - /run/lit-build/build.log holds the full output;
#   - Dropbear is started before the long kernel build, so you can
#     `ssh -t root@<box> /bin/sh` and `tail -f /run/lit-build/build.log`.
set -eu
set -o pipefail 2>/dev/null || true
# Make the on-target log visible on the machine's own console, and print
# the failing line instead of dying silently.
exec >/dev/console 2>&1
trap 'echo "lit-build: FAILED at line $LINENO" >/dev/console' ERR
set -x

ROOT=/opt/lit
SRC=$ROOT/linux
REPO=$ROOT/repo
FRAGMENT=$ROOT/kernel.config
WORK=/run/lit-build
LOG=$WORK/build.log
STATUS=$WORK/status
PYTHON=/opt/miniconda3/bin/python

say() { printf 'lit-build: %s\n' "$*" | tee -a "$LOG"; }
die() { printf 'lit-build: %s\n' "$*" >&2 | tee -a "$LOG"; exit 1; }

# Record which step is running before it starts, so a hang is visible.
stage() {
    printf 'stage=%s\nupdated=%s\n' "$1" "$(date +%s)" >"$STATUS"
    say "stage: $1"
}

start_ssh() {
    if [ -x /usr/sbin/dropbear ]; then
        mkdir -p /etc/dropbear
        /usr/sbin/dropbear -R -p 22 -P /run/dropbear.pid \
            </dev/null >/dev/null 2>&1 || true
        say "ssh: build medium reachable on 22 (password: lit)"
        say "ssh: use 'ssh -t root@<box> /bin/sh' for the build shell"
    fi
}

show_net() {
    ip -4 -o addr show 2>/dev/null | while read -r _ _ _ cidr _; do
        case "$cidr" in
            *.*.*.*/*) say "network: $cidr" ;;
        esac
    done
}

mkdir -p "$WORK"
: >"$LOG"
stage boot
start_ssh
show_net

# --- 1. scan this machine ---------------------------------------------
stage scan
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
stage configure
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
# Merge the LIT fragment over the bootstrap config.  Kconfig's reader
# applies duplicate assignments in order, so appending the fragment
# makes its values win; olddefconfig below resolves dependencies.
# Do not call merge_config.sh here: this kernel's version needs GNU
# coreutils (readlink -m), and the medium has BusyBox only.
{
    printf '\n'
    cat "$FRAGMENT"
} >> .config
# Keep the drivers this boot actually used.  The fragment already covers
# the critical ones; localmodconfig trims the rest and adds the R9's own
# discovered modules.
if command -v lsmod >/dev/null 2>&1; then
    yes "" | make ARCH=x86_64 localmodconfig >/dev/null 2>&1 || true
fi
make ARCH=x86_64 olddefconfig

stage compile
say "compiling the kernel with $(nproc) jobs; tail -f $LOG to follow"
make ARCH=x86_64 -j"$(nproc)" bzImage 2>&1 | tee -a "$LOG"
kver=$(make ARCH=x86_64 -s kernelrelease)
say "kernel: $kver"
cp arch/x86/boot/bzImage "$ROOT/vmlinuz-$kver"
printf 'stage=kernel-built\nkver=%s\nupdated=%s\n' \
    "$kver" "$(date +%s)" >"$STATUS"

# --- 3. build the C engine for this machine ---------------------------
stage engine
say "building the C engine with -march=native"
gcc -O3 -march=native -std=c11 -fPIC -fopenmp \
    -c "$REPO/lit/lit_core.c" -o "$WORK/lit_core.o" 2>&1 | tee -a "$LOG"
gcc -O3 -march=native -std=c11 -fPIC -fopenmp \
    -c "$REPO/lit/litc.c" -o "$WORK/litc.o" 2>&1 | tee -a "$LOG"
gcc -fopenmp -o /usr/bin/litc "$WORK/litc.o" "$WORK/lit_core.o" -lm
gcc -O2 -std=c11 -o /lit "$REPO/lit/main.c"

# --- 4. install P1/P2 and reboot into the new kernel ------------------
stage install
say "installing P1/P2 and rebooting into $kver"
LIT_KVER="$kver" LIT_BUILD=1 "$PYTHON" -c \
    "import sys; sys.path.insert(0, '$ROOT'); import install; install.run('auto')"
