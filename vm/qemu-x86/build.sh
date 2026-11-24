#!/bin/sh
# Apply the glue and build qemu-system-x86_64 in an external build tree.
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$here/../.." && pwd)
qemu=${QEMU_SRC:-"$root/build/qemu-x86"}
build=${QEMU_BUILD:-"$root/build/qemu-x86-build"}
jobs=${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}

"$here/apply.sh"

mkdir -p "$build"
if [ ! -f "$build/build.ninja" ]; then
    (cd "$build" && "$qemu/configure" \
        --target-list=x86_64-softmmu \
        --disable-werror --disable-docs --disable-gtk --enable-sdl \
        --enable-opengl --enable-virglrenderer \
        --enable-pa --disable-spice --disable-vnc \
        --enable-slirp \
        --disable-usb-redir \
        --disable-plugins)
fi

ninja -C "$build" -j"$jobs" qemu-system-x86_64 qemu-img
printf '%s\n' "$build/qemu-system-x86_64"
