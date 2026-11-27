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
# The second idiot is LIT, the universal bytecode idiot.  The C core
# (lit_core.c, interface lit_core.h) has no CPython dependency: any
# frontend that emits LIT bytecode can drive it, and `litc` does exactly
# that with no libpython.  `litc --python` ingests raw Python 16-bit
# code units into the same VF machine; there is no CPython interface.
# LIT grinds the bytecode over 64-bit symbols in <=65 strict-less steps,
# broadcast across parallel clusters; lit flat is the 6-item graph
# sequence F^2..F^64.
#
# build.sh assembles the two idiots: it pulls, configures and makes the
# first idiot (the upstream Linux kernel), builds the C core, the
# `/lit` dispatcher, and the C-only `litc`, and packs the install
# initramfs:
#   build/linuxlit-install-$kver.img  the whole rootfs, the upstream
#       kernel, install.py, and the partition/mkfs/rsync/GRUB tools.
#       The installer writes P1 ESP + P2 LITROOT; the C engine owns P2.
#
# There is no guest disk and no guest image; the only storage is LITROOT,
# the ext4 filesystem the native Python host drives.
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
lit_medium=${LIT_MEDIUM:-0}
lit_incremental=${LIT_INCREMENTAL:-0}
url=${MINICONDA_URL:-https://mirror.sysu.edu.cn/anaconda/miniconda/Miniconda3-latest-Linux-x86_64.sh}
installer="$cache/Miniconda3-latest-Linux-x86_64.sh"

say() { printf 'linuxLIT: %s\n' "$*"; }

# Every burn starts from an empty work tree: never reuse a stale rootfs,
# package cache, kernel tree, or half-installed Miniconda prefix.  On a
# macOS virtiofs mount Finder can drop .DS_Store back into a directory
# between the last unlink and the rmdir ("Directory not empty"); a retry
# always wins that race.
if [ "$lit_incremental" = 1 ] && [ -d "$work" ]; then
    say "incremental: reusing $work (kernel objects, Miniconda, rootfs)"
    mkdir -p "$cache" "$rootfs/opt"
else
    for _ in 1 2 3 4 5; do
        rm -rf "$work" && break
        sleep 0.2
    done
    rm -rf "$work"
    mkdir -p "$cache" "$rootfs/opt"
fi

if [ ! -x "$prefix/bin/python" ]; then
    rm -rf "$prefix"
    [ -f "$installer" ] || curl -fL --retry 3 -o "$installer" "$url"
    say "second idiot: installing Miniconda into $prefix"
    bash "$installer" -b -p "$prefix" >/dev/null
fi
# The package cache is not part of the runtime, but it is also the
# hardlink source for the base environment: do not rm it.  Miniconda is
# the Python runtime for the world/installer; init is C, and the LIT
# interface/engine is C (lit_core + litc).  There is no distribution,
# no shell, no init system.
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

# glibc iconv needs its gconv modules for locale/UTF-8 conversion in the
# native Python host.  They are not shared libraries, so ldd never sees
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
    "$rootfs/var/lit" "$rootfs/boot" "$rootfs/etc/dropbear" "$rootfs/opt/lit"
chmod 0700 "$rootfs/etc/dropbear"
# The box is headless: root's shell is the agent, not a login prompt.
# Dropbear reads this shell field, so `ssh root@<box>` enters Hermes.
cat >"$rootfs/etc/passwd" <<'PASSWD'
root:x:0:0:root:/root:/opt/lit/agent-shell
PASSWD
cat >"$rootfs/etc/group" <<'GROUP'
root:x:0:
GROUP
# SSH root login uses this one-time password; change it on first login.
root_hash=$(openssl passwd -6 -salt lit lit)
printf 'root:%s:19000:0:99999:7:::\n' "$root_hash" >"$rootfs/etc/shadow"
chmod 0600 "$rootfs/etc/shadow"
printf '/bin/sh\n/bin/bash\n/opt/lit/agent-shell\n' >"$rootfs/etc/shells"
printf '127.0.0.1 localhost lit\n' >"$rootfs/etc/hosts"
cat >"$rootfs/etc/nsswitch.conf" <<'NSS'
passwd: files
group: files
shadow: files
hosts: files dns
NSS
# The C init fills this from /proc/net/pnp (kernel ip=dhcp).
: >"$rootfs/etc/resolv.conf"
if [ ! -e "$rootfs/var/run" ] && [ ! -L "$rootfs/var/run" ]; then
    ln -s ../run "$rootfs/var/run"
fi

# The C core is the interface.  There is no CPython extension, no
# adapter, and no Python package in the product; the Miniconda runtime
# below remains only for the /init + install.py boot nanny.
mkdir -p "$rootfs/usr/bin"
march=${LIT_MARCH:-native}
say "second idiot: building the C core (march=$march)"
gcc -O3 -march="$march" -std=c11 -fPIC -fopenmp \
    -c "$root/lit/lit_core.c" -o "$work/lit_core.o"

say "second idiot: building the C dispatcher /lit (no CPython)"
gcc -O2 -std=c11 -o "$rootfs/lit" "$root/lit/main.c"
copy_runtime_deps "$rootfs/lit"

say "second idiot: building litc (C-only LIT/Python-code-unit engine)"
gcc -O3 -march="$march" -std=c11 -fPIC -fopenmp \
    -c "$root/lit/litc.c" -o "$work/litc.o"
gcc -fopenmp -o "$rootfs/usr/bin/litc" "$work/litc.o" "$work/lit_core.o" -lm
copy_runtime_deps "$rootfs/usr/bin/litc"

# The clock-driven frozen runner: a LITF state is advanced by clock
# edges (CLOCK_MONOTONIC) instead of an opcode loop.
say "second idiot: building litclock (clock-driven frozen runner)"
gcc -O2 -std=c11 -fopenmp -o "$rootfs/usr/bin/litclock" \
    "$root/lit/litclock.c" "$work/lit_core.o" -lm
copy_runtime_deps "$rootfs/usr/bin/litclock"
install -m 0755 "$root/lit/freeze.py" "$rootfs/opt/lit/freeze.py"

# The C loop that hosts the Python world: Python is embedded with
# libpython, so /init execs this C program and Hermes runs inside it.
say "second idiot: building litworld (C loop hosting Python)"
pyver=$("$py" -c 'import sys; print("python%d.%d" % sys.version_info[:2])')
if [ -f "$prefix/include/$pyver/Python.h" ] &&
   [ -e "$prefix/lib/lib$pyver.so" ]; then
    gcc -O2 -fopenmp -I"$prefix/include/$pyver" -L"$prefix/lib" \
        -Wl,-rpath,/opt/miniconda3/lib \
        -o "$rootfs/usr/bin/litworld" \
        "$root/lit/litworld.c" "$root/lit/litabi.c" "$work/lit_core.o" \
        -l"$pyver" -lm
else
    say "second idiot: Python.h/lib$pyver not found in $prefix; litworld skipped"
fi

# No Python package, no _lit.so, no lit-python: the C engine is the
# only LIT interface.  Miniconda is boot/install plumbing, not a LIT
# interface.

# --- the one shell, the wire, the agent --------------------------------
# BusyBox is the only shell/toolbox: one static C binary, symlinked
# applets.  Dropbear is the SSH wire; root's shell is the agent.  Hermes
# runs from its source tree with dependencies in Miniconda (no editable
# wheel: a .pth would bake the build-time path into the rootfs).
say "second idiot: installing BusyBox (the one shell/toolbox)"
mkdir -p "$rootfs/bin" "$rootfs/usr/sbin" "$rootfs/usr/bin"
if [ -x /bin/busybox ]; then
    install -m 0755 /bin/busybox "$rootfs/bin/busybox"
    for applet in $("$rootfs/bin/busybox" --list); do
        [ "$applet" = busybox ] && continue
        ln -sf busybox "$rootfs/bin/$applet"
    done
    if [ ! -e "$rootfs/bin/bash" ]; then
        printf '#!/bin/sh\nexec /bin/sh "$@"\n' >"$rootfs/bin/bash"
        chmod 0755 "$rootfs/bin/bash"
    fi
    [ -e "$rootfs/usr/bin/env" ] || ln -s /bin/busybox "$rootfs/usr/bin/env"
else
    say "missing /bin/busybox; install busybox-static in the build container"
    exit 1
fi

say "second idiot: installing Dropbear SSH"
for t in /usr/sbin/dropbear /usr/bin/dropbearkey /usr/sbin/dropbearkey; do
    copy_tool "$t"
done
if [ ! -x "$rootfs/usr/sbin/dropbear" ]; then
    say "missing /usr/sbin/dropbear; install dropbear-bin in the build container"
    exit 1
fi

say "second idiot: installing the agent login shell"
install -m 0755 "$here/agent-shell" "$rootfs/opt/lit/agent-shell"

# Hermes source: HERMES_SRC points at an existing checkout (the stub
# mounts ~/.hermes/hermes-agent when present); otherwise fetch upstream.
hermes_src=${HERMES_SRC:-}
if [ -z "$hermes_src" ]; then
    hermes_src="$work/hermes-agent"
    if [ ! -d "$hermes_src/.git" ]; then
        say "second idiot: fetching Hermes (upstream source)"
        git clone --depth 1 https://github.com/NousResearch/hermes-agent \
            "$hermes_src"
    fi
    if [ -n "${HERMES_REF:-}" ]; then
        say "second idiot: checking out Hermes $HERMES_REF"
        git -C "$hermes_src" fetch --depth 1 origin "$HERMES_REF"
        git -C "$hermes_src" checkout FETCH_HEAD
    fi
fi
if [ ! -d "$hermes_src" ]; then
    say "missing Hermes source: $hermes_src"
    exit 1
fi
say "second idiot: installing Hermes source + dependencies (the long step)"
mkdir -p "$rootfs/opt/hermes"
# Keep the checkout's .git: Hermes treats a git checkout without a
# self-managed install stamp as a developer tree and skips the managed
# venv sync.  The box has its dependencies in Miniconda and must not try
# to build an isolated runtime at boot.
rsync -a --delete \
    --exclude '.venv/' --exclude 'node_modules/' \
    --exclude '__pycache__/' --exclude '.env' --exclude '.env.*' \
    "$hermes_src/" "$rootfs/opt/hermes/hermes-agent/"
chmod 0755 "$rootfs/opt/hermes/hermes-agent/hermes"
# A fresh Hermes home: no Mac config, no history, no memories.  The
# gentle SOUL.md is the only identity the box starts with.
say "second idiot: seeding a fresh Hermes home (gentle starting persona)"
install -d -m 0700 "$rootfs/root/.hermes"
install -m 0644 "$here/SOUL.md" "$rootfs/root/.hermes/SOUL.md"
hermes_pyproject="$rootfs/opt/hermes/hermes-agent/pyproject.toml"
if [ -f "$hermes_pyproject" ]; then
    mapfile -t hermes_deps < <("$py" - "$hermes_pyproject" <<'PY'
import sys
import tomllib

with open(sys.argv[1], "rb") as fh:
    project = tomllib.load(fh).get("project", {})
for dep in project.get("dependencies", []):
    print(dep)
PY
    )
    # browser-harness==0.1.13 pins pillow==12.3.0; Hermes's [tool.uv]
    # override-dependencies holds Pillow==13.0.0.  pip has no override
    # mechanism, so reproduce the uv resolution: everything else, then
    # Pillow 13, then browser-harness --no-deps plus its non-pillow deps.
    hermes_rest=()
    for dep in "${hermes_deps[@]}"; do
        case "$dep" in
            browser-harness*|Pillow*) ;;
            *) hermes_rest+=("$dep") ;;
        esac
    done
    if [ "${#hermes_rest[@]}" -gt 0 ]; then
        "$py" -m pip install --no-input "${hermes_rest[@]}"
    fi
    "$py" -m pip install --no-input "Pillow==13.0.0"
    "$py" -m pip install --no-input --no-deps "browser-harness==0.1.13"
    "$py" -m pip install --no-input cdp-use fetch-use websockets
    # Wheel .pth files can carry the build-time rootfs path; rewrite it
    # to the runtime path so the installed site-packages works as /.
    for pth in "$prefix"/lib/python*/site-packages/*.pth; do
        [ -f "$pth" ] || continue
        sed -i "s|$rootfs||g" "$pth"
    done
fi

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

# --- build medium: the machine compiles its own kernel ----------------
# LIT_MEDIUM=1 turns the ISO into a self-build medium: it carries the
# x86_64 toolchain, the upstream kernel source, the repo, and
# build-target.sh.  lit.build=1 on the target scans that machine,
# compiles its own kernel, installs P1/P2, and reboots.
if [ "$lit_medium" = 1 ]; then
    say "build medium: installing the on-target toolchain"
    for t in /usr/bin/gcc /usr/bin/make /usr/bin/as /usr/bin/ld \
             /usr/bin/ar /usr/bin/nm /usr/bin/objcopy /usr/bin/objdump \
             /usr/bin/readelf /usr/bin/strip /usr/bin/ranlib \
             /usr/bin/flex /usr/bin/bison /usr/bin/m4 /usr/bin/bc /usr/bin/perl \
             /usr/bin/pkg-config /usr/bin/lspci /usr/bin/lsusb; do
        copy_tool "$t"
    done
    # The kernel's build scripts assume GNU tools.  BusyBox awk has no
    # libm (arch/x86/tools/cpufeaturemasks.awk uses 2^j) and several
    # applets lack options, so carry the GNU userland the build expects.
    for t in /usr/bin/awk /usr/bin/sed /usr/bin/grep /usr/bin/find \
             /usr/bin/xargs /usr/bin/sort /usr/bin/uniq /usr/bin/tr \
             /usr/bin/cut /usr/bin/wc /usr/bin/cmp /usr/bin/diff \
             /usr/bin/install /usr/bin/mktemp /usr/bin/readlink \
             /usr/bin/realpath /usr/bin/date /usr/bin/stat \
             /usr/bin/expr /usr/bin/tee /usr/bin/seq /usr/bin/env \
             /usr/bin/yes /usr/bin/gzip /usr/bin/xz /usr/bin/tar; do
        copy_tool "$t"
    done
    # The rest of the standard gcc package: versioned drivers, g++,
    # cpp, gcc-ar/nm/ranlib and the gcov tools.
    for t in /usr/bin/gcc* /usr/bin/g++* /usr/bin/cpp* /usr/bin/gcov* \
             /usr/bin/lto-dump* /usr/bin/x86_64-linux-gnu-gcc* \
             /usr/bin/x86_64-linux-gnu-g++* /usr/bin/x86_64-linux-gnu-cpp*; do
        [ -e "$t" ] && copy_tool "$t"
    done
    # Give the target the whole gcc development environment: gcc's
    # private directory, its libexec programs (cc1, cc1plus, collect2,
    # lto1, lto-wrapper, liblto_plugin.so), every development and runtime
    # library in the multiarch directory (crt objects, linker scripts,
    # .a archives, .so linker names, pkg-config files, libelf, libcrypto),
    # and the libc headers.  Copying individual libraries kept leaving
    # one more linker input missing at the next stage.
    gcc_dir=$(gcc -print-libgcc-file-name | xargs dirname)
    libexec_dir=$(dirname "$(gcc -print-prog-name=cc1)")
    multiarch=$(gcc -print-multiarch 2>/dev/null || true)
    [ -n "$multiarch" ] || multiarch=x86_64-linux-gnu
    # Debian 13 keeps the kernel UAPI headers under /usr/lib/linux and
    # points /usr/include/<arch>/asm/* at them; without this tree every
    # <asm/errno.h> include is a dangling symlink.
    for d in "$gcc_dir" "$libexec_dir" "/usr/lib/$multiarch" \
             /usr/lib/linux /usr/include /usr/share/bison; do
        [ -d "$d" ] || continue
        mkdir -p "$rootfs$d"
        cp -a "$d/." "$rootfs$d/"
    done
    # Debian's /lib is a symlink to /usr/lib, but the medium has a real
    # /lib; linker scripts name absolute /lib/<multiarch> paths.  The
    # runtime sonames are already there; add the one file libm.so names.
    p=$(gcc -print-file-name=libmvec.so.1 2>/dev/null)
    case "$p" in /*) ;; *) p="" ;; esac
    if [ -n "$p" ]; then
        d=$(readlink -f "$(dirname "$p")")
        if [ -e "$d/libmvec.so.1" ]; then
            for dd in "/lib/$multiarch" /lib64 /usr/lib64; do
                [ -d "$dd" ] || continue
                mkdir -p "$rootfs$dd"
                cp -aL "$d/libmvec.so.1" "$rootfs$dd/libmvec.so.1"
            done
        fi
    fi
    # Preflight inside the medium rootfs: run the kernel's own compiler
    # probe, then a full compile/link/run with libelf and OpenMP.  This
    # catches a half-copied toolchain at build time instead of after a
    # reflash.
    if [ "$(id -u)" = 0 ] && [ "$(uname -m)" = x86_64 ] && [ -d "$rootfs/tmp" ]; then
        mkdir -p "$rootfs/dev"
        made_null=0
        if [ ! -e "$rootfs/dev/null" ]; then
            mknod -m 666 "$rootfs/dev/null" c 1 3 2>/dev/null && made_null=1 || true
        fi
        if [ -e "$rootfs/dev/null" ] && chroot "$rootfs" /bin/true >/dev/null 2>&1; then
            cat >"$rootfs/tmp/lit-cc-check.c" <<'EOF'
#include <libelf.h>
int main(void) { elf_version(EV_CURRENT); return 0; }
EOF
            if chroot "$rootfs" /usr/bin/gcc -E -x c /dev/null >/dev/null 2>&1 &&
               chroot "$rootfs" /usr/bin/awk 'BEGIN{print 2 ^ 3}' >/dev/null 2>&1 &&
               chroot "$rootfs" /usr/bin/gcc -fopenmp -o /tmp/lit-cc-check \
                   /tmp/lit-cc-check.c -lelf >/dev/null 2>&1 &&
               chroot "$rootfs" /tmp/lit-cc-check >/dev/null 2>&1; then
                say "build medium: gcc preflight passed (preprocess, compile, link, run)"
            else
                die "build medium: gcc preflight failed; the on-target build would fail"
            fi
            rm -f "$rootfs/tmp/lit-cc-check" "$rootfs/tmp/lit-cc-check.c"
        else
            say "build medium: skipping the gcc preflight (chroot unavailable)"
        fi
        [ "$made_null" = 1 ] && rm -f "$rootfs/dev/null"
    fi
    install -m 0755 "$here/build-target.sh" "$rootfs/opt/lit/build-target.sh"
    install -m 0644 "$here/kernel.config" "$rootfs/opt/lit/kernel.config"
    say "build medium: copying the upstream kernel source (this is large)"
    mkdir -p "$rootfs/opt/lit/linux"
    rsync -a --delete "$kernel_src/" "$rootfs/opt/lit/linux/"
fi

# --- the second idiot: C init, Python world/install, C engine -------
say "assembling the second idiot: C init, Python world/install, C engine"
install -m 0755 "$here/install.py" "$rootfs/opt/lit/install.py"
install -m 0644 "$here/world.py" "$rootfs/opt/lit/world.py"
say "compiling the C init (PID 1: mount, switch-root, enter Python)"
gcc -O2 -std=c11 -o "$rootfs/init" "$here/init.c"
copy_runtime_deps "$rootfs/init"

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
mods=${LIT_MODULES:-"nvme ahci sd_mod usb_storage uas xhci_pci usbhid hid_generic i2c_hid i2c_hid_acpi atkbd i8042 ext4 vfat efivarfs"}

say "first idiot: collecting modules from the upstream tree"
mkdir -p "$rootfs/opt/lit"
: >"$work/modules.list"
for m in $mods; do
    modprobe -S "$kver" -d "$rootfs" --show-depends "$m" 2>/dev/null |
        awk '/^insmod/{print $2}' || true
done | awk '!seen[$0]++' >"$work/modules.list"
cp "$work/modules.list" "$rootfs/opt/lit/modules.list"
say "first idiot modules: $(wc -l < "$work/modules.list") entries"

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
say "next: assemble the two idiots into the install/live ISO:"
say "  ./linuxLIT/mkiso.sh     # hybrid install + live ISO (burn to USB)"
say "the stub is the two-idiots assembler: ./stub.sh --flash /dev/sdX"
