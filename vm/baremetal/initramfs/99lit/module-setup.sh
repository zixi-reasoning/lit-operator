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
    local qemu_img
    local lib

    qemu_img=$(dirname "$qemu")/qemu-img
    inst "$qemu" /usr/bin/qemu-system-x86_64
    [ -x "$qemu_img" ] && inst "$qemu_img" /usr/bin/qemu-img
    while read -r lib; do
        [ -n "$lib" ] && [ -e "$lib" ] && inst "$lib"
    done < <(ldd "$qemu" | awk '/=>/ {print $3} /ld-linux/ {print $1}')

    mkdir -p "$initdir/usr/share/qemu/pc-bios"
    cp -a "$bios"/. "$initdir/usr/share/qemu/pc-bios/"

    # QEMU's SDL2 compat dynamically loads SDL3, and SDL3's KMSDRM
    # backend loads libinput/drm/gbm/xkbcommon at runtime.
    mkdir -p "$initdir/usr/lib64" "$initdir/usr/share/X11"
    cp -a /usr/lib64/libSDL3.so.0* "$initdir/usr/lib64/" 2>/dev/null || true
    cp -a /usr/lib64/libinput.so.10* "$initdir/usr/lib64/" 2>/dev/null || true
    cp -a /usr/lib64/libgudev-1.0.so.0* "$initdir/usr/lib64/" 2>/dev/null || true
    cp -a /usr/lib64/libxkbcommon.so.0* "$initdir/usr/lib64/" 2>/dev/null || true
    cp -a /usr/lib64/libmtdev.so.1* "$initdir/usr/lib64/" 2>/dev/null || true
    cp -a /usr/lib64/libdisplay-info.so.3* "$initdir/usr/lib64/" 2>/dev/null || true
    cp -a /usr/lib64/libwacom.so.9* "$initdir/usr/lib64/" 2>/dev/null || true
    copy_ldd() {
        local lib dep
        for lib in "$@"; do
            [ -e "$lib" ] || continue
            while read -r dep; do
                [ -e "$dep" ] || continue
                mkdir -p "$initdir$(dirname "$dep")"
                cp -Lf "$dep" "$initdir$dep"
            done < <(ldd "$lib" | awk '/=>/ {print $3}')
        done
    }
    copy_ldd /usr/lib64/libinput.so.10 /usr/lib64/libSDL3.so.0 \
        /usr/lib64/libdrm.so.2 /usr/lib64/libgbm.so.1 \
        /usr/lib64/libxkbcommon.so.0 /usr/lib64/libdisplay-info.so.3 \
        /usr/lib64/libwacom.so.9
    [ -x "$qemu_img" ] && copy_ldd "$qemu_img"
    cp -a /usr/share/X11/xkb "$initdir/usr/share/X11/" 2>/dev/null || true
    cp -a /usr/share/libinput "$initdir/usr/share/" 2>/dev/null || true

    inst "$moddir/lit-qemu.sh" /usr/bin/lit-qemu
    inst_hook pre-pivot 99 "$moddir/lit-qemu.sh"

    cat > "$initdir/etc/lit-qemu.env" <<EOF
LIT_IMG_DIR=$LIT_IMG_DIR
LIT_HOME_UUID=$LIT_HOME_UUID
LIT_DISK_SIZE=$LIT_DISK_SIZE
LIT_CPUS=$LIT_CPUS
LIT_MEM=$LIT_MEM
LIT_CLUSTERS=$LIT_CLUSTERS
LIT_DRM_DEVICE=$LIT_DRM_DEVICE
EOF
}
