#!/bin/sh
# Smoke-test the installer by building a scratch raw system disk with the
# same upstream kernel + install initramfs the ISO uses.  This is the
# fast logic gate; the ISO/USB gates are in mkiso.sh / mkdisk.sh.
#
#   ./linuxLIT/boot-test.sh
#   LIT_TEST_SIZE=64G ./linuxLIT/boot-test.sh
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$here/.." && pwd)

[ "$(uname -s)" = Linux ] || {
    printf 'linuxLIT: run the installer smoke on the Fedora/Linux build host\n' >&2
    exit 1
}
[ -f "$root/build/kver" ] || {
    printf 'linuxLIT: run ./linuxLIT/build.sh first\n' >&2
    exit 1
}

exec env LIT_SKIP_BUILD=1 \
    IMG_OUT="${LIT_TEST_DISK:-$root/build/test-disk.img}" \
    SYSTEM_SIZE="${LIT_TEST_SIZE:-32G}" \
    "$here/mkdisk.sh"
