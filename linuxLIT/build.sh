#!/bin/bash
# Linux LIT: the minimal ABI and its boot image.
#
# The rootfs is Miniconda3 + CPython + the lit extension, built with the
# Miniconda Python's own headers.  There is no busybox, no dnf5 and no
# distribution: /init is a Python script that mounts the hardware tree,
# loads the device modules, starts a *paused* QEMU (-S; TCG never executes)
# and feeds the whole QEMU process to the lit operator forever.  run.sh
# enters the same rootfs with chroot (host kernel).  The boot image packs
# the rootfs, /init, QEMU, the device modules and the GPU firmware into one
# initramfs.
set -euo pipefail

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$here/.." && pwd)
work=${LINUXLIT_DIR:-"$root/.linuxLIT"}
rootfs="$work/rootfs"
cache="$work/cache"
prefix="$rootfs/opt/miniconda3"
url=${MINICONDA_URL:-https://repo.anaconda.com/miniconda/Miniconda3-latest-Linux-x86_64.sh}
installer="$cache/Miniconda3-latest-Linux-x86_64.sh"

say() { printf 'linuxLIT: %s\n' "$*"; }

mkdir -p "$cache" "$rootfs/opt"

if [ ! -x "$prefix/bin/python" ]; then
    [ -f "$installer" ] || curl -fL --retry 3 -o "$installer" "$url"
    say "installing Miniconda into $prefix"
    bash "$installer" -b -p "$prefix" >/dev/null
fi
# The package cache is not part of the runtime.  The rootfs is Miniconda
# + CPython + lit and the glibc the interpreter needs; there is no
# distribution, no shell, no init system.
rm -rf "$prefix/pkgs"/*
py="$prefix/bin/python"
say "python: $("$py" -c 'import platform; print(platform.python_version())')"

# numpy is the clock-race baseline; keep it in the ABI.
if ! "$py" -c 'import numpy' >/dev/null 2>&1; then
    say "installing numpy"
    "$py" -m pip install --no-input numpy >/dev/null
fi

# The chroot needs the dynamic loader and the glibc the interpreter was
# built against.  Miniconda's own libraries are already inside the
# prefix; copy only host paths that live outside the rootfs (follow
# symlinks, since the link target may be elsewhere).
copy_runtime_deps() {
    ldd "$1" | while read -r line; do
        line=${line#"${line%%[![:space:]]*}"}
        case "$line" in
            *"=> "*) lib=${line##*=> }; lib=${lib%% *} ;;
            /*)      lib=${line%% *} ;;
            *)       continue ;;
        esac
        case "$lib" in
            *vdso*|"") continue ;;
            "$rootfs"/*) continue ;;
        esac
        [ -f "$lib" ] || continue
        dest="$rootfs$lib"
        mkdir -p "$(dirname "$dest")"
        cp -L "$lib" "$dest"
    done
}

copy_runtime_deps "$py"

# A few files a userspace expects to exist.
mkdir -p "$rootfs/etc" "$rootfs/tmp" "$rootfs/proc" "$rootfs/dev" "$rootfs/root" \
    "$rootfs/sys" "$rootfs/run" "$rootfs/var"
[ -f "$rootfs/etc/passwd" ] ||
    printf 'root:x:0:0:root:/root:/bin/sh\n' >"$rootfs/etc/passwd"
[ -f "$rootfs/etc/group" ] ||
    printf 'root:x:0:\n' >"$rootfs/etc/group"
if [ ! -e "$rootfs/var/run" ] && [ ! -L "$rootfs/var/run" ]; then
    ln -s ../run "$rootfs/var/run"
fi

# Build the extension with the Miniconda Python's headers.  A CPython
# extension is not linked against libpython on Linux; the interpreter
# resolves the module's symbols.
inc=$("$py" -c 'import sysconfig; print(sysconfig.get_paths()["include"])')
suffix=$("$py" -c 'import sysconfig; print(sysconfig.get_config_var("EXT_SUFFIX"))')
mkdir -p "$rootfs/opt/lit/lit"
say "building lit$suffix"
gcc -O3 -std=c11 -fPIC -shared -fopenmp -I"$inc" \
    -o "$rootfs/opt/lit/lit/_lit$suffix" "$root/lit/_lit.c"
copy_runtime_deps "$rootfs/opt/lit/lit/_lit$suffix"
cp "$root/lit/"*.py "$rootfs/opt/lit/lit/"
cp "$root/demo.py" "$rootfs/opt/lit/"
if [ -d "$root/lab" ]; then
    rm -rf "$rootfs/opt/lit/lab"
    mkdir -p "$rootfs/opt/lit/lab"
    cp "$root/lab/"*.py "$rootfs/opt/lit/lab/"
    [ -f "$root/lab/README.md" ] && cp "$root/lab/README.md" "$rootfs/opt/lit/lab/"
else
    rm -rf "$rootfs/opt/lit/lab"
fi

# The only virtual disk: 256G qcow2 under 9qcow/.  It is never copied
# into the boot image: the LIT machine must see exactly this one file
# (bound in by /init) and no other host storage.  An old build's copy
# is removed from the rootfs so the image cannot carry qcow data.
qcow="$root/9qcow/LITFS9qcow"
mkdir -p "$root/9qcow"
if [ ! -f "$qcow" ]; then
    say "creating 9qcow/LITFS9qcow (256G qcow2)"
    qemu-img create -f qcow2 "$qcow" 256G >/dev/null
fi
rm -f "$rootfs/opt/lit/LITFS9qcow"
say "LITFS9qcow: $qcow ($(du -h "$qcow" | cut -f1) on disk, 256G virtual)"

say "rootfs: $rootfs ($(du -sh "$rootfs" | cut -f1))"

# --- Linux LIT boot image ---------------------------------------------
# One initramfs: the rootfs above + /init + QEMU + the modules and
# firmware Linux needs to map the physical world in.  No distribution,
# no systemd, no busybox, no package manager.
kver=${KVER:-$(uname -r)}
bootout=${BOOT_OUT:-"$root/build/linuxlit-$kver.img"}
mods=${LIT_MODULES:-"amdgpu nvme ahci xhci_pci usbhid hid_generic i2c_hid ext4 btrfs xfs vfat virtio_pci virtio_gpu"}

# Strip the old nanny tools from an existing rootfs.
rm -f "$rootfs/bin/busybox" "$rootfs/usr/bin/dnf5"
rm -rf "$rootfs/etc/dnf" "$rootfs/etc/yum.repos.d" "$rootfs/usr/lib/rpm"
rmdir "$rootfs/bin" 2>/dev/null || true

say "installing /init and /lit"
install -m 0755 "$here/init" "$rootfs/init"
install -m 0755 "$here/lit" "$rootfs/lit"
install -m 0644 "$here/litstartup.py" "$rootfs/opt/lit/litstartup.py"

say "copying modules and firmware"
# Keep the dependency order printed by modprobe; dedupe without sorting.
# The kernel's finit_module does not take .ko.xz/.zst/.gz directly, so
# decompress at build time and give /init the uncompressed paths.
raw="$work/modules.raw"
for m in $mods; do
    modprobe --show-depends "$m" 2>/dev/null | awk '/^insmod/{print $2}'
done | awk '!seen[$0]++' >"$raw"
mkdir -p "$rootfs/opt/lit"
: >"$work/modules.list"
while read -r ko; do
    [ -f "$ko" ] || continue
    case "$ko" in
        *.xz)  out="${ko%.xz}" ;;
        *.zst) out="${ko%.zst}" ;;
        *.gz)  out="${ko%.gz}" ;;
        *)     out="$ko" ;;
    esac
    dest="$rootfs$out"
    mkdir -p "$(dirname "$dest")"
    case "$ko" in
        *.xz)  xz -dc "$ko" >"$dest" ;;
        *.zst) zstd -dc "$ko" >"$dest" ;;
        *.gz)  gzip -dc "$ko" >"$dest" ;;
        *)     cp -L "$ko" "$dest" ;;
    esac
    echo "$out" >>"$work/modules.list"
done <"$raw"
cp "$work/modules.list" "$rootfs/opt/lit/modules.list"
# /init loads the uncompressed paths; the compressed originals are junk.
find "$rootfs/lib/modules" \( -name '*.ko.xz' -o -name '*.ko.zst' \
    -o -name '*.ko.gz' \) -delete 2>/dev/null || true
if [ -d /usr/lib/firmware/amdgpu ]; then
    mkdir -p "$rootfs/usr/lib/firmware"
    rm -rf "$rootfs/usr/lib/firmware/amdgpu"
    cp -a /usr/lib/firmware/amdgpu "$rootfs/usr/lib/firmware/"
fi
depmod -b "$rootfs" "$kver" 2>/dev/null || true

# QEMU is the paused device/memory/ABI shell the lit operator eats.
# -S stops the CPU before the first guest instruction: TCG never
# translates/executes, so it cannot consume CPU or insert its own time.
# The guest RAM lives in the QEMU process and is part of the mappings
# fed to lit.
if [ "${LIT_QEMU:-1}" = 1 ] && [ -x /usr/bin/qemu-system-x86_64 ]; then
    say "installing qemu-system-x86_64"
    mkdir -p "$rootfs/usr/bin" "$rootfs/usr/share"
    install -m 0755 /usr/bin/qemu-system-x86_64 \
        "$rootfs/usr/bin/qemu-system-x86_64"
    copy_runtime_deps /usr/bin/qemu-system-x86_64
    for d in /usr/share/qemu /usr/share/seabios /usr/share/ipxe \
             /usr/share/edk2 /usr/lib64/qemu; do
        [ -d "$d" ] || continue
        rm -rf "$rootfs$d"
        mkdir -p "$(dirname "$rootfs$d")"
        cp -a "$d" "$rootfs$d"
    done
fi

say "packing $bootout"
find "$rootfs/opt/lit" -name '__pycache__' -type d -prune \
    -exec rm -rf {} + 2>/dev/null || true
mkdir -p "$(dirname "$bootout")"
(
    cd "$rootfs"
    find . -print0 | cpio --null -o -H newc 2>/dev/null |
        zstd -12 -T0 -q -f -o "$bootout"
)
say "boot image: $bootout ($(du -h "$bootout" | cut -f1))"
say "chroot: sudo $here/run.sh"
say "GRUB:   sudo $here/install-grub.sh"
