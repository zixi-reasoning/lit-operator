#!/bin/bash
# Lit: the two-idiots assembler, part one.
#
# The first idiot is the classic modern CPU running the upstream Linux
# kernel.  It executes the low-level bytecode: 64-bit instructions,
# 32-bit immediates/instruction fields; it cracks everything into 64-bit
# add/subtract.  The kernel is the first operator layer: the CPU drives
# it to run LIT's low-level bytecode.  It is NOT the build host's distro
# kernel; it is built from the pure upstream Linux tree (latest stable,
# or Linus's nightly master), with linuxLIT/kernel.config as a minimal
# fragment.  The build host's distro supplies only gcc/make; no distro
# kernel, config, or patches are copied into the product.
#
# The second idiot is LIT, the universal bytecode idiot.  It executes
# Python's high-level bytecode: Python turns a whole callable/code/bytes
# object, an ELF, a live PID, even QEMU's 16-bit code units into
# bytecode, and LIT grinds it out over 64-bit symbols in <=65
# strict-less steps, broadcast across parallel clusters.  lit flat gives
# the 64x apply: the 6-item graph sequence F^2..F^64.  Its userland is
# the only ABI above the kernel: Miniconda + CPython + the lit
# extension, with /init (PID 1) + /lit; there is no busybox, no dnf5
# and no distribution.
#
# build.sh assembles the two idiots: it pulls, configures and makes the
# first idiot (the upstream Linux kernel), installs the second idiot
# (Miniconda + /init + /lit + QEMU + lit), and packs the install
# initramfs:
#   build/linuxlit-install-$kver.img  the whole rootfs, the upstream
#       kernel, install.py, and the partition/mkfs/rsync/GRUB tools.
#       The installer writes P1 ESP / P2 LITROOT / P3 LITGUEST; P3 is the
#       one raw whole disk exposed to QEMU.
#
# The only storage is LITGUEST, a raw partition; never a qcow2 and never a
# host filesystem share.
#
# Not Apple-exclusive: any x86 Linux kernel (upstream stable/master, or
# KERNEL_SRC) plus the LIT userland is enough; the operation level is
# Apple (KISS, one dumb interface), not the hardware.
set -euo pipefail

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$here/.." && pwd)
work=${LINUXLIT_DIR:-"$root/.linuxLIT"}
rootfs="$work/rootfs"
cache="$work/cache"
prefix="$rootfs/opt/miniconda3"
url=${MINICONDA_URL:-https://mirror.sysu.edu.cn/anaconda/miniconda/Miniconda3-latest-Linux-x86_64.sh}
installer="$cache/Miniconda3-latest-Linux-x86_64.sh"

say() { printf 'linuxLIT: %s\n' "$*"; }

# Every burn starts from an empty work tree: never reuse a stale rootfs,
# package cache, kernel tree, or half-installed Miniconda prefix.  On a
# macOS virtiofs mount Finder can drop .DS_Store back into a directory
# between the last unlink and the rmdir ("Directory not empty"); a retry
# always wins that race.
for _ in 1 2 3 4 5; do
    rm -rf "$work" && break
    sleep 0.2
done
rm -rf "$work"
mkdir -p "$cache" "$rootfs/opt"

if [ ! -x "$prefix/bin/python" ]; then
    rm -rf "$prefix"
    [ -f "$installer" ] || curl -fL --retry 3 -o "$installer" "$url"
    say "second idiot: installing Miniconda into $prefix"
    bash "$installer" -b -p "$prefix" >/dev/null
fi
# The package cache is not part of the runtime, but it is also the
# hardlink source for the base environment: do not rm it.  The rootfs is
# Miniconda + CPython + lit and the glibc the interpreter needs; there is
# no distribution, no shell, no init system.
py="$prefix/bin/python"
say "second idiot python: $("$py" -c 'import platform; print(platform.python_version())')"

# numpy is the clock-race baseline; keep it in the ABI.
if ! "$py" -c 'import numpy' >/dev/null 2>&1; then
    say "second idiot: installing numpy"
    "$py" -m pip install --no-input numpy >/dev/null
fi

# The root needs the dynamic loader and the glibc the interpreter was
# built against.  Miniconda's own libraries are already inside the
# prefix; copy only host paths that live outside the rootfs (follow
# symlinks, since the link target may be elsewhere).
copy_runtime_deps() {
    ldd "$1" 2>/dev/null | while read -r line; do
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

copy_tool() {
    src=$1
    if [ ! -e "$src" ]; then
        say "missing tool: $src"
        return 0
    fi
    dest="$rootfs$src"
    mkdir -p "$(dirname "$dest")"
    cp -L "$src" "$dest"
    chmod 0755 "$dest"
    copy_runtime_deps "$dest"
}

copy_runtime_deps "$py"

# glibc iconv needs its gconv modules: QEMU's curses backend converts the
# VGA font from CP437 and fails ("Could not convert font glyphs") when the
# modules are missing.  They are not shared libraries, so ldd never sees
# them.
for d in /usr/lib/x86_64-linux-gnu/gconv /usr/lib/gconv /usr/lib64/gconv; do
    [ -d "$d" ] || continue
    rm -rf "$rootfs$d"
    mkdir -p "$(dirname "$rootfs$d")"
    cp -a "$d" "$rootfs$d"
done

# A few files a userspace expects to exist.
mkdir -p "$rootfs/etc" "$rootfs/tmp" "$rootfs/proc" "$rootfs/dev" \
    "$rootfs/root" "$rootfs/sys" "$rootfs/run" "$rootfs/var" \
    "$rootfs/var/lit" "$rootfs/boot"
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
march=${LIT_MARCH:-native}
say "second idiot: building lit$suffix (march=$march)"
gcc -O3 -march="$march" -std=c11 -fPIC -shared -fopenmp -I"$inc" \
    -o "$rootfs/opt/lit/lit/_lit$suffix" "$root/lit/_lit.c"
copy_runtime_deps "$rootfs/opt/lit/lit/_lit$suffix"
cp "$root/lit/"*.py "$rootfs/opt/lit/lit/"
if [ -f "$root/demo.py" ]; then
    cp "$root/demo.py" "$rootfs/opt/lit/"
else
    rm -f "$rootfs/opt/lit/demo.py"
fi
if [ -d "$root/lab" ]; then
    rm -rf "$rootfs/opt/lit/lab"
    mkdir -p "$rootfs/opt/lit/lab"
    cp "$root/lab/"*.py "$rootfs/opt/lit/lab/"
    [ -f "$root/lab/README.md" ] && cp "$root/lab/README.md" "$rootfs/opt/lit/lab/"
else
    rm -rf "$rootfs/opt/lit/lab"
fi

# The guest OS image the user dropped in img/ is staged on the LIT root.
# It is not the host system; it is what QEMU will install/run on P3.
if [ -n "${GUEST_IMAGE:-}" ]; then
    [ -f "$GUEST_IMAGE" ] || { say "missing GUEST_IMAGE: $GUEST_IMAGE"; exit 1; }
    cp -f "$GUEST_IMAGE" "$rootfs/opt/lit/guest.img"
    say "QEMU guest image: $rootfs/opt/lit/guest.img ($(du -h "$GUEST_IMAGE" | cut -f1))"
else
    rm -f "$rootfs/opt/lit/guest.img"
fi

# The guest disk is a raw partition (LITGUEST), not a file; the installer
# creates it on the target disk.  Nothing is preallocated here.

say "second idiot rootfs: $rootfs ($(du -sh "$rootfs" | cut -f1))"

# --- installer tools ---------------------------------------------------
# The install initramfs partitions, formats, copies and installs GRUB on
# the target disk.  These are the only host binaries in the image; the
# installer itself is Python (install.py).
say "installing installer tools"
for t in /usr/sbin/grub2-install /usr/sbin/grub-install \
         /usr/sbin/grub2-mkimage /usr/bin/grub2-mkimage \
         /usr/bin/grub-mkimage /usr/sbin/grub2-probe \
         /usr/sbin/grub-probe /usr/sbin/grub2-mkdevicemap \
         /usr/sbin/grub-mkdevicemap /usr/sbin/parted \
         /usr/sbin/mkfs.ext4 /usr/sbin/mkfs.vfat /usr/sbin/mkfs.fat \
         /usr/bin/rsync /usr/bin/cpio /usr/bin/zstd /usr/bin/blkid \
         /usr/sbin/blkid /usr/sbin/efibootmgr /usr/bin/efibootmgr \
         /usr/bin/find /usr/bin/du \
         /usr/sbin/wipefs /usr/bin/wipefs /usr/sbin/blockdev \
         /usr/bin/blockdev /usr/bin/htop /usr/bin/mount /usr/bin/umount; do
    copy_tool "$t"
done
# Debian names the GRUB tools grub-*; the installer calls grub2-install.
for pair in "grub-install grub2-install" "grub-mkimage grub2-mkimage" \
            "grub-probe grub2-probe" "grub-mkdevicemap grub2-mkdevicemap"; do
    set -- $pair
    for d in /usr/sbin /usr/bin; do
        if [ -e "$rootfs$d/$1" ] && [ ! -e "$rootfs$d/$2" ]; then
            ln -s "$1" "$rootfs$d/$2"
        fi
    done
done
# The installer cannot complete without these; copy_tool only warns.
for req in find du parted mkfs.ext4 mkfs.vfat rsync cpio zstd blkid \
           efibootmgr grub2-install wipefs; do
    if ! find "$rootfs/usr/bin" "$rootfs/usr/sbin" -maxdepth 1 \
            -name "$req" 2>/dev/null | grep -q .; then
        say "missing required installer tool: $req"
        exit 1
    fi
done
# htop is the Run LIT (feed) panel; it needs the terminfo database.
if [ -d /usr/share/terminfo ]; then
    rm -rf "$rootfs/usr/share/terminfo"
    mkdir -p "$rootfs/usr/share"
    cp -a /usr/share/terminfo "$rootfs/usr/share/"
fi
if [ -d /usr/lib/grub/x86_64-efi ]; then
    rm -rf "$rootfs/usr/lib/grub/x86_64-efi"
    mkdir -p "$rootfs/usr/lib/grub"
    cp -a /usr/lib/grub/x86_64-efi "$rootfs/usr/lib/grub/"
else
    say "missing /usr/lib/grub/x86_64-efi; GRUB install will fail"
fi

# --- the first idiot: the upstream Linux kernel -----------------------
# The installed kernel is built from the pure upstream tree.  The build
# host's distro supplies only gcc/make; no distro kernel, config, or
# patches are copied into the product.  KERNEL_SRC points at an existing
# tree; KERNEL_REF=stable fetches the latest stable tarball;
# KERNEL_REF=master clones Linus's nightly tree (depth 1).
kernel_src=${KERNEL_SRC:-"$work/linux"}
kernel_ref=${KERNEL_REF:-stable}
kernel_repo=${KERNEL_REPO:-"https://git.kernel.org/pub/scm/linux/kernel/git/torvalds/linux.git"}

if [ ! -d "$kernel_src" ]; then
    if [ "$kernel_ref" = master ] || [ "$kernel_ref" = torvalds ]; then
        say "first idiot: fetching upstream Linux (torvalds master, depth 1)"
        git clone --depth 1 "$kernel_repo" "$kernel_src"
    else
        if [ "$kernel_ref" = stable ]; then
            version=$(curl -fsSL https://www.kernel.org/releases.json |
                python3 -c 'import json,sys; print(json.load(sys.stdin)["latest_stable"]["version"])')
        else
            version=$kernel_ref
        fi
        major=${version%%.*}
        tarball="$cache/linux-$version.tar.xz"
        [ -f "$tarball" ] || curl -fL --retry 3 -o "$tarball" \
            "https://cdn.kernel.org/pub/linux/kernel/v$major.x/linux-$version.tar.xz"
        # GNU tar 1.35 on the macOS virtiofs share returns EACCES for the
        # tarball's symlink entries and leaves 0-mode placeholders behind
        # (the same archive extracts correctly with Python's tarfile and
        # with macOS bsdtar).  Use Python's tarfile, which goes through
        # plain symlink(2) and works on every host we build on.
        python3 - "$tarball" "$work" <<'PY'
import sys
import tarfile

src, dst = sys.argv[1], sys.argv[2]
with tarfile.open(src) as t:
    try:
        t.extractall(dst, filter="fully_trusted")
    except TypeError:      # Python < 3.12 has no extraction filters
        t.extractall(dst)
PY
        kernel_src="$work/linux-$version"
    fi
fi
[ -d "$kernel_src" ] || { say "missing kernel source: $kernel_src"; exit 1; }
say "first idiot source: $kernel_src"
kernel_base=${KERNEL_BASE:-tinyconfig}
say "first idiot: configuring a minimal LIT kernel (base=$kernel_base, no distro config)"
make -C "$kernel_src" ARCH=x86_64 "$kernel_base"
"$kernel_src/scripts/kconfig/merge_config.sh" -O "$kernel_src" -m \
    "$kernel_src/.config" "$here/kernel.config"
make -C "$kernel_src" ARCH=x86_64 olddefconfig
if grep -q '^CONFIG_MODULES=y' "$kernel_src/.config"; then
    say "first idiot: building bzImage + modules"
    make -C "$kernel_src" ARCH=x86_64 -j"$(nproc)" bzImage modules
else
    say "first idiot: building bzImage only (everything needed is built in)"
    make -C "$kernel_src" ARCH=x86_64 -j"$(nproc)" bzImage
fi
kver=$(make -C "$kernel_src" ARCH=x86_64 -s kernelrelease)
say "first idiot kernel: $kver"
mkdir -p "$root/build"
printf '%s\n' "$kver" > "$root/build/kver"
if grep -q '^CONFIG_MODULES=y' "$kernel_src/.config"; then
    make -C "$kernel_src" ARCH=x86_64 INSTALL_MOD_PATH="$rootfs" \
        INSTALL_MOD_STRIP=1 modules_install
    depmod -b "$rootfs" "$kver"
fi
install -D -m 0644 "$kernel_src/arch/x86/boot/bzImage" \
    "$rootfs/opt/lit/vmlinuz-$kver"

# --- the second idiot: installer, init, source tree -------------------
say "assembling the second idiot: installer, /init, /lit"
install -m 0755 "$here/install.py" "$rootfs/opt/lit/install.py"
install -m 0755 "$here/init" "$rootfs/init"
install -m 0755 "$here/lit" "$rootfs/lit"
install -m 0644 "$here/litstartup.py" "$rootfs/opt/lit/litstartup.py"

# The installed machine keeps the source tree at /opt/lit/repo so the
# system on the disk is inspectable without any other machine.
say "copying the repository into /opt/lit/repo"
mkdir -p "$rootfs/opt/lit/repo"
rsync -a --delete \
    --exclude '.linuxLIT/' --exclude 'build/' --exclude 'litfs/' \
    --exclude 'live/' --exclude '__pycache__/' --exclude '*.so' \
    --exclude '*.egg-info/' --exclude 'img/' --exclude '.DS_Store' \
    "$root/" "$rootfs/opt/lit/repo/"

# --- modules ----------------------------------------------------------
# The kernel is upstream; its modules are already in $rootfs/lib/modules.
# The list is generated against that tree, not against the build host's
# running kernel.  Built-ins need no entry; finit_module gets the rest.
mods=${LIT_MODULES:-"nvme ahci sd_mod usb_storage uas xhci_pci usbhid hid_generic i2c_hid i2c_hid_acpi atkbd i8042 virtio_pci virtio_blk kvm kvm_amd kvm_intel ext4 vfat efivarfs"}

say "first idiot: collecting modules from the upstream tree"
mkdir -p "$rootfs/opt/lit"
: >"$work/modules.list"
for m in $mods; do
    modprobe -S "$kver" -d "$rootfs" --show-depends "$m" 2>/dev/null |
        awk '/^insmod/{print $2}' || true
done | awk '!seen[$0]++' >"$work/modules.list"
cp "$work/modules.list" "$rootfs/opt/lit/modules.list"
say "first idiot modules: $(wc -l < "$work/modules.list") entries"

# QEMU is the device/memory/ABI shell.  The nanny can run the guest on
# KVM/TCG or freeze it for the LIT feed; SeaBIOS only, no EDK2/IPXE.
if [ "${LIT_QEMU:-1}" = 1 ] && [ -x /usr/bin/qemu-system-x86_64 ]; then
    say "second idiot: installing qemu-system-x86_64 (the guest's machine)"
    mkdir -p "$rootfs/usr/bin" "$rootfs/usr/share"
    install -m 0755 /usr/bin/qemu-system-x86_64 \
        "$rootfs/usr/bin/qemu-system-x86_64"
    copy_runtime_deps /usr/bin/qemu-system-x86_64
    for d in /usr/share/qemu /usr/share/seabios /usr/lib64/qemu \
             /usr/lib/x86_64-linux-gnu/qemu; do
        [ -d "$d" ] || continue
        rm -rf "$rootfs$d"
        mkdir -p "$(dirname "$rootfs$d")"
        cp -a "$d" "$rootfs$d"
    done
    [ -f "$rootfs/usr/share/seabios/bios-256k.bin" ] || {
        say "missing SeaBIOS (seabios-bin); the nanny cannot boot the guest"
        exit 1
    }
fi

# --- the install initramfs --------------------------------------------
bootout=${BOOT_OUT:-"$root/build/linuxlit-install-$kver.img"}
say "packing the install initramfs: $bootout"
find "$rootfs/opt/lit" -name '__pycache__' -type d -prune \
    -exec rm -rf {} + 2>/dev/null || true
find "$rootfs" -name '.DS_Store' -type f -delete 2>/dev/null || true
mkdir -p "$(dirname "$bootout")"
(
    cd "$rootfs"
    find . -print0 | cpio --null -o -H newc --owner=0:0 2>/dev/null |
        zstd -12 -T0 -q -f -o "$bootout"
)
say "install initramfs (both idiots): $bootout ($(du -h "$bootout" | cut -f1))"
say "next: assemble the two idiots into the ISO or the system disk:"
say "  ./linuxLIT/mkiso.sh     # hybrid install + live ISO (burn to USB)"
say "  ./linuxLIT/mkdisk.sh    # raw system disk image (P1/P2/P3)"
say "the stub is the two-idiots assembler: ./stub.sh --flash /dev/sdX"
