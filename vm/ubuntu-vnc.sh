#!/bin/sh
# One-click Ubuntu desktop VM on the LIT x86 CPU, plain QEMU invocation.
#
# Install path: SeaBIOS + QEMU -kernel/-initrd, ISO attached with -cdrom
# for casper.  After install, the same script boots the virtio disk.
# Graphics: virtio-vga-gl (virgl, host GPU) + egl-headless paired with VNC.
# Modern services are on by default: xHCI USB tablet, virtio-net with SSH
# forward, virtio-rng, balloon, HDA audio, TPM 2.0, virtiofs, SPICE
# clipboard/agent, QMP, watchdog.  UEFI/Secure Boot are opt-in because the
# fast installer path is SeaBIOS + direct kernel.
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

tpm_mode=${TPM:-1}
virtiofs_mode=${VIRTIOFS:-1}
spice_mode=${SPICE:-1}
audio_mode=${AUDIO:-auto}
iommu_mode=${IOMMU:-0}
watchdog_mode=${WATCHDOG:-1}
qmp_mode=${QMP:-1}
uefi_mode=${UEFI:-0}
secure_boot=${SECURE_BOOT:-0}
share_dir=${SHARE_DIR:-"$root/img/share"}
spice_port=${SPICE_PORT:-5930}
ssh_port=${SSH_PORT:-2222}

install=0
case "${1:-}" in
    --install|install) install=1 ;;
esac

quiet=${QUIET:-0}
say() { [ "$quiet" = 1 ] || printf '%s\n' "$*"; }
warn() { printf '%s\n' "$*" >&2; }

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

mkdir -p "$logdir" "$share_dir" "$logdir/tpmstate"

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

swtpm_pid=
vfs_pid=
qmp_sock=$logdir/qmp.sock
cleanup() {
    [ -n "${vfs_pid:-}" ] && kill "$vfs_pid" 2>/dev/null || true
    [ -n "${swtpm_pid:-}" ] && kill "$swtpm_pid" 2>/dev/null || true
    rm -f "$qmp_sock" "$logdir/qemu.pid"
}
trap cleanup EXIT INT TERM

wait_sock() {
    i=0
    while [ ! -S "$1" ] && [ "$i" -lt 50 ]; do
        i=$((i + 1))
        sleep 0.1
    done
    [ -S "$1" ]
}

# TPM 2.0 through swtpm.  State persists under img/tpmstate.
swtpm_sock=$logdir/swtpm.sock
if [ "$tpm_mode" = 1 ] && command -v swtpm >/dev/null 2>&1; then
    rm -f "$swtpm_sock" "$logdir/swtpm.pid"
    swtpm socket --tpm2 --tpmstate "dir=$logdir/tpmstate" \
        --ctrl "type=unixio,path=$swtpm_sock,terminate" \
        --pid "file=$logdir/swtpm.pid" \
        --log "file=$logdir/swtpm.log" >/dev/null 2>&1 &
    swtpm_pid=$!
    if ! wait_sock "$swtpm_sock"; then
        warn "TPM: swtpm did not create $swtpm_sock; continuing without TPM"
        kill "$swtpm_pid" 2>/dev/null || true
        swtpm_pid=
        tpm_mode=0
    fi
else
    [ "$tpm_mode" = 1 ] && warn "TPM: swtpm not installed; continuing without TPM"
    tpm_mode=0
fi

# virtiofs shared folder; guest mounts it with:
#   sudo mount -t virtiofs hostshare /mnt
vfs_sock=$logdir/virtiofsd.sock
if [ "$virtiofs_mode" = 1 ] && [ -x /usr/libexec/virtiofsd ]; then
    rm -f "$vfs_sock"
    /usr/libexec/virtiofsd --socket-path="$vfs_sock" --shared-dir="$share_dir" \
        --cache=auto --sandbox=none --log-level=error \
        >"$logdir/virtiofsd.log" 2>&1 &
    vfs_pid=$!
    if ! wait_sock "$vfs_sock"; then
        warn "virtiofs: daemon did not create $vfs_sock; continuing without share"
        kill "$vfs_pid" 2>/dev/null || true
        vfs_pid=
        virtiofs_mode=0
    fi
elif [ "$virtiofs_mode" = 1 ]; then
    warn "virtiofs: /usr/libexec/virtiofsd not found; continuing without share"
    virtiofs_mode=0
fi

if [ "$audio_mode" = auto ]; then
    if command -v pactl >/dev/null 2>&1 && pactl info >/dev/null 2>&1; then
        audio_mode=pa
    else
        audio_mode=none
    fi
fi

say "LIT host: Ubuntu VM on -cpu lit (plain QEMU)"
say "  vCPU: $cpus × $clusters clusters   RAM: ${mem} MiB   disk: $size"
say "  cpu: $cpu"
say "  boot: $([ "$install" = 1 ] && echo 'installer (SeaBIOS + direct kernel)' || echo disk)"
say "  VNC: $vnc_addr:$vnc_display (port $((5900 + vnc_display)))"
say "  SPICE: $([ "$spice_mode" = 1 ] && echo "$vnc_addr:$spice_port" || echo off)"
say "  TPM: $([ "$tpm_mode" = 1 ] && echo 2.0 || echo off)   audio: $audio_mode"
say "  share: $([ "$virtiofs_mode" = 1 ] && echo "$share_dir (virtiofs tag hostshare)" || echo off)"
say "  QMP: $([ "$qmp_mode" = 1 ] && echo "$qmp_sock" || echo off)   SSH: $([ "$ssh_port" = 0 ] && echo off || echo "127.0.0.1:$ssh_port")"
say "  kernel log: $logdir/kernel-serial.log"
[ "$display_mode" = viewer ] && say "  opening $viewer on the host display"

machine=q35
[ "$secure_boot" = 1 ] && machine=q35,smm=on

set -- "$qemu" \
    -L "$qemu_data" \
    -name "LIT SoC" \
    -machine "$machine" \
    -accel tcg,thread=multi \
    -cpu "$cpu" \
    -smp "$cpus",sockets=1,cores="$cpus",threads=1 \
    -m "$mem" \
    -device virtio-vga-gl,blob=on,hostmem=256M \
    -display egl-headless \
    -vnc "$vnc_addr:$vnc_display" \
    -device qemu-xhci \
    -device usb-tablet \
    -device virtio-rng-pci \
    -device virtio-balloon-pci \
    -rtc base=utc \
    -serial "file:$logdir/kernel-serial.log"

if [ "$virtiofs_mode" = 1 ]; then
    # vhost-user-fs needs a shared memory backend for the guest RAM.
    set -- "$@" \
        -object "memory-backend-memfd,id=mem,size=$((mem * 1024 * 1024)),share=on" \
        -numa node,memdev=mem
fi

if [ "$ssh_port" = 0 ]; then
    set -- "$@" -nic "user,model=virtio-net-pci"
else
    set -- "$@" -nic "user,model=virtio-net-pci,hostfwd=tcp:127.0.0.1:$ssh_port-:22"
fi

if [ "$audio_mode" = pa ]; then
    set -- "$@" \
        -audiodev pa,id=snd0 \
        -device ich9-intel-hda \
        -device hda-duplex,audiodev=snd0
fi

if [ "$spice_mode" = 1 ]; then
    set -- "$@" -spice "port=$spice_port,addr=127.0.0.1,disable-ticketing=on"
fi

if [ "$tpm_mode" = 1 ]; then
    set -- "$@" \
        -chardev "socket,id=chrtpm,path=$swtpm_sock" \
        -tpmdev emulator,id=tpm0,chardev=chrtpm \
        -device tpm-crb,tpmdev=tpm0
fi

if [ "$virtiofs_mode" = 1 ]; then
    set -- "$@" \
        -chardev "socket,id=charfs,path=$vfs_sock" \
        -device vhost-user-fs-pci,chardev=charfs,tag=hostshare
fi

if [ "$qmp_mode" = 1 ] || [ "$spice_mode" = 1 ]; then
    set -- "$@" -device virtio-serial-pci
fi
if [ "$qmp_mode" = 1 ]; then
    set -- "$@" \
        -chardev "socket,id=qga,path=$logdir/qga.sock,server=on,wait=off" \
        -device virtserialport,chardev=qga,name=org.qemu.guest_agent.0
    rm -f "$qmp_sock" "$logdir/qemu.pid" "$logdir/qga.sock"
    set -- "$@" -qmp "unix:$qmp_sock,server=on,wait=off" \
        -pidfile "$logdir/qemu.pid"
fi
if [ "$spice_mode" = 1 ]; then
    set -- "$@" \
        -chardev spicevmc,id=vdagent,name=vdagent \
        -device virtserialport,chardev=vdagent,name=com.redhat.spice.0
fi

[ "$iommu_mode" = 1 ] && set -- "$@" -device intel-iommu
[ "$watchdog_mode" = 1 ] && set -- "$@" -device i6300esb

if [ "$uefi_mode" = 1 ]; then
    if [ "$secure_boot" = 1 ]; then
        ovmf_code=${OVMF_CODE:-/usr/share/edk2/ovmf/OVMF_CODE.secboot.fd}
        ovmf_vars_src=${OVMF_VARS:-/usr/share/edk2/ovmf/OVMF_VARS.secboot.fd}
    else
        ovmf_code=${OVMF_CODE:-/usr/share/edk2/ovmf/OVMF_CODE.fd}
        ovmf_vars_src=${OVMF_VARS:-/usr/share/edk2/ovmf/OVMF_VARS.fd}
    fi
    ovmf_vars=$logdir/OVMF_VARS.fd
    [ -f "$ovmf_vars" ] || cp "$ovmf_vars_src" "$ovmf_vars"
    set -- "$@" \
        -drive "if=pflash,format=raw,unit=0,readonly=on,file=$ovmf_code" \
        -drive "if=pflash,format=raw,unit=1,file=$ovmf_vars"
    [ "$secure_boot" = 1 ] && set -- "$@" \
        -global driver=cfi.pflash01,property=secure,value=on
fi

set -- "$@" -drive "file=$disk,if=virtio,format=qcow2"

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
    wait "$qpid" || true
    [ -n "$vpid" ] && kill "$vpid" 2>/dev/null || true
else
    "$@" || true
fi
