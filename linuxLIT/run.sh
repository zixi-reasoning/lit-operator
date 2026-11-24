#!/bin/bash
# Enter the Linux LIT rootfs and run the LIT demo.
#
# /proc, /dev, /sys, /run and /tmp are bind-mounted from the host; the
# rootfs has no init of its own.  /run carries the host's libvirt sockets,
# so libvirt-python inside the LIT rootfs can control the host's systems.
set -euo pipefail

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$here/.." && pwd)
work=${LINUXLIT_DIR:-"$root/.linuxLIT"}
rootfs="$work/rootfs"

[ -x "$rootfs/opt/miniconda3/bin/python" ] || {
    printf 'linuxLIT: run build.sh first\n' >&2
    exit 1
}

sudo mkdir -p "$rootfs/proc" "$rootfs/dev" "$rootfs/tmp" "$rootfs/sys" \
    "$rootfs/run"
mounts=()
for d in proc dev tmp sys run; do
    if ! mountpoint -q "$rootfs/$d"; then
        sudo mount --bind "/$d" "$rootfs/$d"
        mounts+=("$rootfs/$d")
    fi
done
cleanup() {
    for m in "${mounts[@]+"${mounts[@]}"}"; do
        sudo umount "$m" 2>/dev/null || true
    done
}
trap cleanup EXIT

sudo chroot "$rootfs" /opt/miniconda3/bin/python -B /opt/lit/demo.py "$@"
