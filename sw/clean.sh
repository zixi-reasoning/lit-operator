#!/bin/sh
# clean.sh — remove generated C-build and library artifacts
#
# Keeps the build scripts.  Everything under build/ and lib/ is generated
# output and is recreated by build.sh and guest/build.sh.  No make; no network.

set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$here/.." && pwd)

for f in "$here"/*; do
    [ -e "$f" ] || continue
    case "${f##*/}" in
        build.sh|clean.sh)
            ;;
        *)
            rm -rf -- "$f"
            ;;
    esac
done

rm -rf "$root/build"
rm -rf "$root/lib"

rm -f "$root/.DS_Store" "$here/.DS_Store"
find "$root" -name .DS_Store -type f -delete

printf '%s\n' "clean: generated artifacts removed"
