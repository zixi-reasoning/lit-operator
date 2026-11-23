#!/bin/sh
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$here/.." && pwd)
out="$root/build/guest"

cc=${AARCH64_ELF_GCC:-aarch64-elf-gcc}
ld=${AARCH64_ELF_LD:-aarch64-elf-ld}
objcopy=${AARCH64_ELF_OBJCOPY:-aarch64-elf-objcopy}
objdump=${AARCH64_ELF_OBJDUMP:-aarch64-elf-objdump}

mkdir -p "$out"
if ! command -v "$cc" >/dev/null 2>&1; then
    if [ -z "${AARCH64_ELF_GCC:-}" ] \
        && command -v clang >/dev/null 2>&1 \
        && command -v ld.lld >/dev/null 2>&1; then
        # clang has no AArch64 -ffixed-xN.  Drop those flags and let the
        # objdump gate below prove the compiled objects did not touch
        # x0..x3.
        wrapper="$out/aarch64-elf-gcc-clang"
        cat > "$wrapper" <<'EOF'
#!/usr/bin/env bash
args=()
for a in "$@"; do
    case "$a" in
        -ffixed-x0|-ffixed-x1|-ffixed-x2|-ffixed-x3) ;;
        *) args+=("$a") ;;
    esac
done
exec clang --target=aarch64-none-elf "${args[@]}"
EOF
        chmod +x "$wrapper"
        cc="$wrapper"
        [ -n "${AARCH64_ELF_LD:-}" ] || ld=ld.lld
        [ -n "${AARCH64_ELF_OBJCOPY:-}" ] || objcopy=llvm-objcopy
        [ -n "${AARCH64_ELF_OBJDUMP:-}" ] || objdump=llvm-objdump
    else
        echo "missing $cc (install an aarch64-elf cross GCC, or clang + ld.lld)" >&2
        exit 1
    fi
fi

rm -f "$out"/*.o "$out/hello.elf" "$out/hello.bin" \
      "$out/broadcast.elf" "$out/broadcast.bin" \
      "$out/allharts.elf" "$out/allharts.bin" \
      "$out/virtio_probe.elf" "$out/virtio_probe.bin"

# x0..x3 are the LIT graph, so compiled guest C must never use them.
cflags="-std=c11 -O2 -ffreestanding -fno-builtin -fno-stack-protector \
-fno-asynchronous-unwind-tables -fno-unwind-tables -fno-pic -fno-pie \
-ffixed-x0 -ffixed-x1 -ffixed-x2 -ffixed-x3 \
-mgeneral-regs-only -march=armv8-a -Wall -Wextra -Werror \
-I$root/include -I$root/guest/include"

$cc $cflags -c "$here/crt0.S" -o "$out/crt0.o"
$cc $cflags -c "$here/graph.S" -o "$out/graph.o"
$cc $cflags -c "$here/hello.c" -o "$out/hello.o"
$cc $cflags -c "$here/broadcast.c" -o "$out/broadcast.o"
$cc $cflags -c "$here/allharts.c" -o "$out/allharts.o"
$cc $cflags -c "$here/virtio_probe.c" -o "$out/virtio_probe.o"

# graph.S is the one file allowed to name x0..x3.  Every other guest
# object is checked here so a compiler cannot quietly steal a graph
# register through the standard calling convention.
for obj in "$out/crt0.o" "$out/hello.o" "$out/broadcast.o" "$out/allharts.o" "$out/virtio_probe.o"; do
    if "$objdump" -d "$obj" | grep -nE '(^|[^A-Za-z0-9_])[wx][0-3]([^0-9A-Za-z_]|$)'; then
        echo "guest object uses a reserved graph register: $obj" >&2
        exit 1
    fi
done

"$ld" -T "$here/linker.ld" -nostdlib \
    "$out/crt0.o" "$out/hello.o" "$out/graph.o" -o "$out/hello.elf"
"$objcopy" -O binary "$out/hello.elf" "$out/hello.bin"

"$ld" -T "$here/linker.ld" -nostdlib \
    "$out/crt0.o" "$out/broadcast.o" "$out/graph.o" -o "$out/broadcast.elf"
"$objcopy" -O binary "$out/broadcast.elf" "$out/broadcast.bin"

"$ld" -T "$here/linker.ld" -nostdlib \
    "$out/crt0.o" "$out/allharts.o" "$out/graph.o" -o "$out/allharts.elf"
"$objcopy" -O binary "$out/allharts.elf" "$out/allharts.bin"

"$ld" -T "$here/linker.ld" -nostdlib \
    "$out/crt0.o" "$out/virtio_probe.o" -o "$out/virtio_probe.elf"
"$objcopy" -O binary "$out/virtio_probe.elf" "$out/virtio_probe.bin"

printf '%s\n' "$out/hello.elf" "$out/hello.bin" \
    "$out/broadcast.elf" "$out/broadcast.bin" \
    "$out/allharts.elf" "$out/allharts.bin" \
    "$out/virtio_probe.elf" "$out/virtio_probe.bin"
