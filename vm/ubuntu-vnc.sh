#!/bin/sh
# One-click Ubuntu desktop VM on the LIT x86 CPU.
#
# The guest runs on the patched QEMU at build/qemu-x86-build/ with
#   -machine q35 -cpu lit,linux-mode=on
# so each guest translation block outside the firmware windows is
# broadcast to all compute clusters of each LIT vCPU.  This is TCG, not
# KVM: boot is slow, and Linux on LIT is experimental, not a claimed boot.
# one-insn-per-tb is intentionally off here: the LIT graph commits once
# per TB instead of once per instruction, trading exact per-instruction
# cycles for throughput.
#
# Default 4 LIT vCPUs (VM_CPUS overrides), 8 GiB RAM, 256 GB disk.
# Display: VNC :1, with a local vncviewer window when a display server
# and viewer are available.  DISPLAY_MODE=viewer|vnc|none overrides it.
# Firmware is normal UEFI (OVMF), not SeaBIOS/legacy BIOS.
# QUIET=1 suppresses this script's informational lines.  Stock OVMF still
# prints its own pre-GRUB console text inside the VM; that is firmware
# output, not this script's stdout.
# EFI_VERBOSE=1 (default) captures OVMF/GRUB serial console, pflash trace,
# QEMU exception log, and debugcon; EFI_VERBOSE=0 disables.  Stock Fedora
# OVMF has no DEBUG output, so the serial console is the real verbose EFI
# channel and efi-debug.log stays empty unless a debug OVMF is used.
# The first run creates the disk and boots the installer; later runs boot
# the installed disk.  Pass --install to boot the ISO again.
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$here/.." && pwd)

iso=${ISO:-"$root/img/ubuntu-26.04.1-desktop-amd64.iso"}
disk=${DISK:-"$root/img/ubuntu-26.04.1.qcow2"}
vmlinuz=${VMLINUZ:-"$root/img/ubuntu-26.04.1-vmlinuz"}
initrd=${INITRD:-"$root/img/ubuntu-26.04.1-initrd"}
cpus=${VM_CPUS:-4}
mem=${VM_MEM:-8192}
size=${VM_DISK:-256G}
clusters=${CLUSTERS:-32}
vnc_display=${VNC_DISPLAY:-1}
vnc_addr=${VNC_ADDR:-127.0.0.1}
cpu=${CPU:-"lit,linux-mode=on,group-exec=off,cluster-count=$clusters"}
qemu=${QEMU:-"$root/build/qemu-x86-build/qemu-system-x86_64"}
qemu_data=${QEMU_DATA:-"$root/build/qemu-x86/pc-bios"}
ovmf_code=${OVMF_CODE:-/usr/share/edk2/ovmf/OVMF_CODE.fd}
ovmf_vars_src=${OVMF_VARS:-/usr/share/edk2/ovmf/OVMF_VARS.fd}
ovmf_vars=${OVMF_VARS_FILE:-"$root/img/ubuntu-26.04.1-vars.fd"}
efi_verbose=${EFI_VERBOSE:-1}
logdir=${LOG_DIR:-"$root/img"}

install=0
case "${1:-}" in
    --install|install) install=1 ;;
esac

quiet=${QUIET:-0}
[ "$efi_verbose" = 1 ] && quiet=0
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
[ -f "$ovmf_code" ] && [ -f "$ovmf_vars_src" ] || {
    printf '%s\n' "OVMF firmware not found; install edk2-ovmf" >&2
    printf '%s\n' "  expected: $ovmf_code and $ovmf_vars_src" >&2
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

[ -f "$ovmf_vars" ] || cp "$ovmf_vars_src" "$ovmf_vars"

# Normal install path: UEFI/GRUB boots the ISO from sr0.  The ISO's
# grub.cfg has a cosmetic bare `grub_platform` line; it does not prevent
# the Try/Install entry from loading.  DIRECT=1 is a debug fallback that
# boots the extracted vmlinuz/initrd through OVMF fw_cfg instead.
direct_install=0
if [ "${DIRECT:-0}" = 1 ] && [ "$install" = 1 ] &&
   [ -f "$vmlinuz" ] && [ -f "$initrd" ]; then
    direct_install=1
fi

boot=order=c,menu=off
[ "$install" = 1 ] && boot=order=dc,menu=off

# Local viewer window when possible; plain VNC otherwise.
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

net=0
if "$qemu" -netdev help 2>/dev/null | grep -qx user; then
    net=1
fi

say "LIT host: Ubuntu VM on -cpu lit"
say "  vCPU: $cpus × $clusters clusters   RAM: ${mem} MiB   disk: $size"
say "  cpu: $cpu"
say "  firmware: UEFI (OVMF)"
say "  boot: $([ "$install" = 1 ] && { [ "$direct_install" = 1 ] && echo 'installer (direct UEFI kernel, DIRECT=1)' || echo 'installer (GRUB from sr0)'; } || echo disk)"
say "  network: $([ "$net" = 1 ] && echo user || echo none)"
say "  VNC: $vnc_addr:$vnc_display (port $((5900 + vnc_display)))"
say "  note: LIT TCG broadcasts each TB to all clusters; the graph commits per TB."
say "        one-insn-per-tb is off for throughput; this is not the exact per-instruction LIT cycle."
if [ "$efi_verbose" = 1 ]; then
    mkdir -p "$logdir"
    say "  EFI logs:"
    say "    $logdir/efi-serial.log   OVMF BDS + GRUB console"
    say "    $logdir/efi-debug.log    OVMF DEBUG (empty for release OVMF)"
    say "    $logdir/efi-pflash.log   pflash trace"
    say "    $logdir/efi-qemu.log     QEMU int/guest_errors/cpu_reset"
fi
[ "$display_mode" = viewer ] && say "  opening $viewer on the host display"

set -- "$qemu" \
    -L "$qemu_data" \
    -name "LIT SoC" \
    -machine q35 \
    -accel tcg \
    -cpu "$cpu" \
    -smp "$cpus" \
    -m "$mem" \
    -drive if=pflash,format=raw,readonly=on,file="$ovmf_code" \
    -drive if=pflash,format=raw,file="$ovmf_vars" \
    -drive "file=$disk,if=virtio,format=qcow2" \
    -device qemu-xhci -device usb-tablet \
    -vga std \
    -display none \
    -vnc "$vnc_addr:$vnc_display" \
    -rtc base=utc

if [ "$direct_install" = 1 ]; then
    set -- "$@" -kernel "$vmlinuz" -initrd "$initrd" \
        -append "console=ttyS0" -no-reboot
else
    set -- "$@" -boot "$boot"
fi

[ "$net" = 1 ] && set -- "$@" -netdev user,id=net0 \
    -device virtio-net-pci,netdev=net0

if [ "$efi_verbose" = 1 ]; then
    set -- "$@" \
        -serial "file:$logdir/efi-serial.log" \
        -debugcon "file:$logdir/efi-debug.log" \
        -trace "enable=pflash_*,file=$logdir/efi-pflash.log" \
        -d int,guest_errors,cpu_reset -D "$logdir/efi-qemu.log"
fi

if [ "$install" = 1 ]; then
    set -- "$@" -cdrom "$iso"
fi

if [ "$display_mode" = viewer ]; then
    # Start QEMU, give it a moment to bind VNC, then open the window.
    # If QEMU dies early, do not leave an orphan viewer behind.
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
