#!/bin/sh
# Build the bare-metal LIT SoC multiboot2 ELF.
#
# Milestone 1: GRUB -> multiboot2 -> long mode -> serial + memory map +
# the LIT original layer's V/F graph.  No commodity x86 backend yet.
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$here/../.." && pwd)
out=${OUT:-"$root/build/baremetal"}
cc=${CC:-gcc}
ld=${LD:-ld}

mkdir -p "$out"

cflags="-m64 -std=c11 -O2 -ffreestanding -fno-pie -fno-pic \
        -fno-stack-protector -mno-red-zone -Wall -Wextra -I$root/include"

$cc $cflags -c "$root/src/lit_original.c" -o "$out/lit_original.o"
$cc $cflags -c "$here/main.c" -o "$out/main.o"
$cc -m64 -c "$here/boot.S" -o "$out/boot.o"

$ld -m elf_x86_64 -nostdlib -T "$here/linker.ld" \
    -o "$out/lit.elf" "$out/boot.o" "$out/main.o" "$out/lit_original.o"

if command -v grub-file >/dev/null 2>&1; then
    grub-file --is-x86-multiboot2 "$out/lit.elf" ||
        { printf '%s\n' "not a multiboot2 ELF" >&2; exit 1; }
elif command -v grub2-file >/dev/null 2>&1; then
    grub2-file --is-x86-multiboot2 "$out/lit.elf" ||
        { printf '%s\n' "not a multiboot2 ELF" >&2; exit 1; }
fi

printf '%s\n' "$out/lit.elf"
