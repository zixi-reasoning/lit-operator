#!/bin/sh
# One-click Ubuntu desktop VM on the LIT x86 CPU, plain QEMU invocation.
#
# Install path: SeaBIOS + QEMU -kernel/-initrd, ISO attached with -cdrom
# for casper.  No OVMF/pflash, no GRUB, and no hand-written -device/bus
# topology.  After install, the same script boots the virtio disk.
# Graphics: virtio-vga-gl renders through virgl on the host GPU; egl-headless
# is paired with VNC so the 2D scanout reaches the viewer.
# Default all 12 host cores as LIT vCPUs (VM_CPUS overrides), 8 GiB RAM,
# 256 GB disk.  TCG is multi-threaded; no host frequency cap is imposed.
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$here/.." && pwd)

iso=${ISO:-"$root/img/ubuntu-26.04.1-desktop-amd64.iso"}
disk=${DISK:-"$root/img/ubuntu-26.04.1.qcow2"}
vmlinuz=${VMLINUZ:-"$root/img/ubuntu-26.04.1-vmlinuz"}
initrd=${INITRD:-"$root/img/ubuntu-26.04.1-initrd"}
cpus=${VM_CPUS:-12}
mem=${VM_MEM:-8192}
size=${VM_DISK:-256G}
clusters=${CLUSTERS:-32}
vnc_display=${VNC_DISPLAY:-1}
vnc_addr=${VNC_ADDR:-127.0.0.1}
cpu=${CPU:-"lit,linux-mode=on,group-exec=off,cluster-count=$clusters"}
qemu=${QEMU:-"$root/build/qemu-x86-build/qemu-system-x86_64"}
qemu_data=${QEMU_DATA:-"$root/build/qemu-x86/pc-bios"}
logdir=${LOG_DIR:-"$root/img"}

install=0
case "${1:-}" in
    --install|install) install=1 ;;
esac

quiet=${QUIET:-0}
say() { [ "$quiet" = 1 ] || printf '%s\n' "$*"; }

[ -f "$iso" ] || {
    printf '%s\n' "ISO not found: $iso" >&2
    exit 1
}
[ -x "$qemu" ] || {
    printf '%s\n' "LIT QEMU not found: $qemu" >&2
    printf '%s\n' "build it first: ./vm/qemu-x86/build.sh" >&2
    exit 1
}
[ -f "$vmlinuz" ] && [ -f "$initrd" ] || {
    printf '%s\n' "kernel/initrd not found: $vmlinuz / $initrd" >&2
    exit 1
}

if [ ! -f "$disk" ]; then
    printf '%s\n' "creating $disk ($size, qcow2)"
    qemu-img create -f qcow2 "$disk" "$size" >/dev/null
    install=1
elif [ "$(wc -c < "$disk")" -lt 1048576 ]; then
    # An empty qcow2 or an install killed before partitioning: boot the ISO.
    install=1
fi

viewer=
for v in vncviewer remote-viewer gvncviewer; do
    command -v "$v" >/dev/null 2>&1 && viewer=$v && break
done
display_mode=${DISPLAY_MODE:-}
if [ -z "$display_mode" ]; then
    if [ -n "$viewer" ] && { [ -n "${DISPLAY:-}" ] || [ -n "${WAYLAND_DISPLAY:-}" ]; }; then
        display_mode=viewer
    else
        display_mode=vnc
    fi
fi
case "$display_mode" in
    viewer|vnc|none) ;;
    *) printf '%s\n' "DISPLAY_MODE must be viewer, vnc or none" >&2; exit 1 ;;
esac
[ "$display_mode" = viewer ] && [ -z "$viewer" ] && {
    printf '%s\n' "no VNC viewer found; install tigervnc or use DISPLAY_MODE=vnc" >&2
    exit 1
}

mkdir -p "$logdir"
say "LIT host: Ubuntu VM on -cpu lit (plain QEMU)"
say "  vCPU: $cpus × $clusters clusters   RAM: ${mem} MiB   disk: $size"
say "  cpu: $cpu"
say "  boot: $([ "$install" = 1 ] && echo 'installer (SeaBIOS + direct kernel)' || echo disk)"
say "  VNC: $vnc_addr:$vnc_display (port $((5900 + vnc_display)))"
say "  kernel log: $logdir/kernel-serial.log"
[ "$display_mode" = viewer ] && say "  opening $viewer on the host display"

set -- "$qemu" \
    -L "$qemu_data" \
    -name "LIT SoC" \
    -machine q35 \
    -accel tcg,thread=multi \
    -cpu "$cpu" \
    -smp "$cpus" \
    -m "$mem" \
    -drive "file=$disk,if=virtio,format=qcow2" \
    -device virtio-vga-gl \
    -display egl-headless \
    -vnc "$vnc_addr:$vnc_display" \
    -rtc base=utc \
    -serial "file:$logdir/kernel-serial.log"

if [ "$install" = 1 ]; then
    set -- "$@" \
        -kernel "$vmlinuz" \
        -initrd "$initrd" \
        -append "console=ttyS0 console=tty0" \
        -cdrom "$iso" \
        -no-reboot
else
    set -- "$@" -boot order=c
fi

if [ "$display_mode" = viewer ]; then
    "$@" &
    qpid=$!
    sleep 2
    vpid=
    if kill -0 "$qpid" 2>/dev/null; then
        "$viewer" "$vnc_addr:$vnc_display" &
        vpid=$!
    fi
    wait "$qpid"
    [ -n "$vpid" ] && kill "$vpid" 2>/dev/null || true
else
    exec "$@"
fi
