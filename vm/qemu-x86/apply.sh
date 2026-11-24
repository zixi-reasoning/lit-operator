#!/bin/sh
# Install the LIT x86 glue into an external QEMU source tree.
# QEMU_SRC defaults to <repo>/build/qemu-x86 (v10.2.4, gitignored).
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$here/../.." && pwd)
qemu=${QEMU_SRC:-"$root/build/qemu-x86"}
patch=$here/lit-x86.patch

if [ ! -f "$qemu/target/i386/cpu.h" ]; then
    printf '%s\n' "lit-qemu-x86: QEMU source not found at $qemu" >&2
    printf '%s\n' "clone it externally, for example:" >&2
    printf '%s\n' "  git clone --depth 1 --branch v10.2.4 https://github.com/qemu/qemu.git build/qemu-x86" >&2
    exit 1
fi

# Product sources are copied, never vendored.
mkdir -p "$qemu/target/i386/lit"
cp "$root/include/lit_original.h" "$qemu/target/i386/lit/"
cp "$root/src/lit_original.c" "$qemu/target/i386/lit/"
cp "$here/lit-x86.h" "$here/lit-x86-cpu.h" "$here/lit-x86-cpu.c" \
   "$qemu/target/i386/lit/"
cp "$here/lit-soc.c" "$qemu/hw/i386/"

# The core integration is one patch, applied once.
cd "$qemu"
if git apply --check "$patch" 2>/dev/null; then
    git apply "$patch"
    printf '%s\n' "lit-qemu-x86: patch applied"
elif git apply --reverse --check "$patch" 2>/dev/null; then
    : # already applied
else
    printf '%s\n' "lit-qemu-x86: patch does not apply; use a clean v10.2.4 tree" >&2
    exit 1
fi
