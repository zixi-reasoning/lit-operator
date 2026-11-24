#!/bin/bash
# Dracut module: run the LIT QEMU directly from a minimal initramfs.

check() {
    return 0
}

depends() {
    echo "network"
    return 0
}

install() {
    local qemu=${LIT_QEMU:?LIT_QEMU is not set}
    local bios=${LIT_BIOS:?LIT_BIOS is not set}
    local lib

    inst "$qemu" /usr/bin/qemu-system-x86_64
    while read -r lib; do
        [ -n "$lib" ] && [ -e "$lib" ] && inst "$lib"
    done < <(ldd "$qemu" | awk '/=>/ {print $3} /ld-linux/ {print $1}')

    mkdir -p "$initdir/usr/share/qemu/pc-bios"
    cp -a "$bios"/. "$initdir/usr/share/qemu/pc-bios/"

    inst "$moddir/lit-qemu.sh" /usr/bin/lit-qemu
    inst_hook pre-pivot 99 "$moddir/lit-qemu.sh"

    cat > "$initdir/etc/lit-qemu.env" <<EOF
LIT_IMG_DIR=$LIT_IMG_DIR
LIT_HOME_UUID=$LIT_HOME_UUID
LIT_DISK=$LIT_DISK
LIT_ISO=$LIT_ISO
LIT_VMLINUZ=$LIT_VMLINUZ
LIT_INITRD=$LIT_INITRD
LIT_CPUS=$LIT_CPUS
LIT_MEM=$LIT_MEM
LIT_CLUSTERS=$LIT_CLUSTERS
LIT_VNC_ADDR=$LIT_VNC_ADDR
LIT_VNC_DISPLAY=$LIT_VNC_DISPLAY
EOF
}
