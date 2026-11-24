#!/bin/sh
# Install the Linux LIT GRUB menu: default plain black/white GRUB at
# 1920x1080, two levels, English only.
#
#   Run LIT                           host kernel + linuxlit initramfs
#   LIT System Selector
#       Install from live medium      loopback live/*.iso (Ubuntu casper)
#       Boot existing virtual disk    LIT with /9qcow/LITFS9qcow as the
#                                     only writable virtual disk
#
# The live ISOs are read in place from live/; install-grub.sh translates
# each path to the view GRUB has of the filesystem (btrfs default
# subvolume), and feeds that same path to casper via iso-scan.  The qcow
# is attached by /init; all other guest mappings stay frozen/read-only.
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$here/.." && pwd)
kver=${KVER:-$(uname -r)}
img=${IMG:-"$root/build/linuxlit-$kver.img"}
kernel=/boot/vmlinuz-$kver
stamp=$(date +%Y%m%d-%H%M%S)

[ "$(id -u)" -eq 0 ] || {
    printf 'linuxLIT: run as root: sudo %s\n' "$0" >&2
    exit 1
}
[ -f "$img" ] || {
    printf 'linuxLIT: missing %s; run %s/build.sh\n' "$img" "$here" >&2
    exit 1
}
[ -f "$kernel" ] || {
    printf 'linuxLIT: missing %s\n' "$kernel" >&2
    exit 1
}

install -m 0644 "$img" "/boot/linuxlit-$kver.img"
cp -a /boot/grub2/grub.cfg "/boot/grub2/grub.cfg.linuxlit-backup-$stamp"
cp -a /etc/default/grub "/root/linuxlit-default-grub-$stamp"

# Retire the old x86 LIT SoC menu/image; the two-level LIT menu replaces it.
if [ -f /etc/grub.d/40_lit_soc ]; then
    cp -a /etc/grub.d/40_lit_soc "/root/linuxlit-retired-$stamp-40_lit_soc"
    rm -f /etc/grub.d/40_lit_soc
fi
rm -f "/boot/lit-runtime-$kver.img"

# --- plain default GRUB look; only the resolution changes -------------
# No background image, no theme file, no color overrides: the stock
# black/white GRUB menu.
if [ -f /etc/grub.d/05_lit_look ]; then
    cp -a /etc/grub.d/05_lit_look "/root/linuxlit-retired-$stamp-05_lit_look"
    rm -f /etc/grub.d/05_lit_look
fi
if grep -q '^GRUB_THEME=' /etc/default/grub; then
    sed -i '/^GRUB_THEME=/d' /etc/default/grub
fi
rm -rf /boot/grub2/themes/linuxlit

set_grub_var() {
    key=$1
    val=$2
    if grep -q "^${key}=" /etc/default/grub; then
        sed -i "s|^${key}=.*|${key}=${val}|" /etc/default/grub
    else
        printf '%s=%s\n' "$key" "$val" >>/etc/default/grub
    fi
}
set_grub_var GRUB_GFXMODE '"1920x1080,auto"'
set_grub_var GRUB_GFXPAYLOAD_LINUX '"keep"'
set_grub_var GRUB_TERMINAL_OUTPUT '"gfxterm"'
set_grub_var GRUB_TIMEOUT_STYLE 'menu'
set_grub_var GRUB_TIMEOUT '10'

# --- live media: translate live/*.iso to GRUB's filesystem view --------
# GRUB opens a device at its filesystem root, not at the Linux mount
# point: a file under /home appears as /zixi/... to GRUB.  On btrfs GRUB
# opens the *default* subvolume; this machine has subvolumes root/home
# with FS_TREE (ID 5) still the default, so GRUB sees /home/... .  Pass
# the same translated path to iso-scan/filename, because casper's
# initramfs also mounts the btrfs default subvolume.
grub_visible_path() {
    real=$1
    mnt=$(findmnt -no TARGET -T "$real" 2>/dev/null || true)
    fstype=$(findmnt -no FSTYPE -T "$real" 2>/dev/null || true)
    opts=$(findmnt -no OPTIONS -T "$real" 2>/dev/null || true)
    [ -n "$mnt" ] || mnt=/
    inner=${real#"$mnt"}
    [ -n "$inner" ] || inner=/
    out=$inner
    if [ "$fstype" = btrfs ]; then
        subvol=$(printf '%s\n' "$opts" | tr ',' '\n' | sed -n 's|^subvol=||p')
        subvol=${subvol#/}
        svid=$(btrfs subvolume show "$mnt" 2>/dev/null |
               sed -n 's/^[[:space:]]*Subvolume ID:[[:space:]]*//p')
        dflt=$(btrfs subvolume get-default "$mnt" 2>/dev/null |
               awk '{print $2}')
        if [ -n "$svid" ] && [ "$svid" = "$dflt" ]; then
            out=$inner
        elif [ "$dflt" = 5 ] && [ -n "$subvol" ]; then
            out="/$subvol$inner"
        fi
    fi
    printf '%s' "$out"
}

# Scan live/ for *.iso; every ISO found gets one menu entry, in name
# order.  Keep each real path next to its GRUB-visible path.
isofile=$(mktemp)
if [ -d "$root/live" ]; then
    find "$root/live" -type f -name '*.iso' -print 2>/dev/null |
        sort >"$isofile"
fi
live_pairs=$(mktemp)
while IFS= read -r iso; do
    printf '%s\n%s\n' "$iso" "$(grub_visible_path "$iso")" >>"$live_pairs"
done <"$isofile"
rm -f "$isofile"

# --- the one virtual disk --------------------------------------------
qcow="$root/9qcow/LITFS9qcow"
mkdir -p "$root/9qcow"
if [ ! -f "$qcow" ]; then
    printf 'linuxLIT: creating %s (256G qcow2)\n' "$qcow"
    qemu-img create -f qcow2 "$qcow" 256G >/dev/null
fi

src=$(findmnt -no SOURCE /home 2>/dev/null || true)
[ -n "$src" ] || src=$(findmnt -no SOURCE / 2>/dev/null || true)
diskfstype=$(findmnt -no FSTYPE /home 2>/dev/null || true)
[ -n "$diskfstype" ] || diskfstype=$(findmnt -no FSTYPE / 2>/dev/null || true)
[ -n "$diskfstype" ] || diskfstype=btrfs
diskdev=${src%%\[*}
disksub=""
case "$src" in
    *\[*\]*)
        disksub=${src#*\[}
        disksub=${disksub%\]}
        disksub=${disksub#/}
        ;;
esac
case "$qcow" in
    /home/*) diskpath="/${qcow#/home/}" ;;
    *)       diskpath="$qcow" ;;
esac

# --- the two-level menu ----------------------------------------------
tmp=$(mktemp)
{
    printf '#!/bin/sh\nexec tail -n +3 "$0"\n'
    cat <<'EOF'
# Linux LIT: stock black/white GRUB at 1920x1080, two-level menu.
insmod search_fs_file
insmod linux
insmod loopback
insmod iso9660
insmod btrfs
insmod ext2

menuentry 'Run LIT' {
    search --no-floppy --file --set=root /vmlinuz-KVER
    if [ -f /vmlinuz-KVER ]; then
        set litk=/vmlinuz-KVER
        set litr=/linuxlit-KVER.img
    else
        search --no-floppy --file --set=root /boot/vmlinuz-KVER
        set litk=/boot/vmlinuz-KVER
        set litr=/boot/linuxlit-KVER.img
    fi
    if [ -f $litk ]; then
        linux $litk console=tty0 loglevel=7 rdinit=/init lit.mode=operator lit.diskdev=DISKDEV lit.diskfstype=DISKFSTYPE lit.disksubvol=DISKSUB lit.diskpath=DISKPATH
        initrd $litr
    else
        echo 'Linux LIT: vmlinuz-KVER / linuxlit-KVER.img not found'
        sleep 5
    fi
}

submenu 'LIT System Selector' {
EOF
    if [ -s "$live_pairs" ]; then
        while IFS= read -r iso && IFS= read -r grubiso; do
            b=$(basename "$iso")
            cat <<EOF
    menuentry 'Install from live medium: $b' {
        set isofile='$grubiso'
        search --no-floppy --file --set=root \$isofile
        if [ -f \$isofile ]; then
            loopback loop \$isofile
            if [ -f (loop)/casper/vmlinuz ]; then
                set gfxpayload=keep
                linux (loop)/casper/vmlinuz boot=casper iso-scan/filename=\$isofile quiet splash ---
                initrd (loop)/casper/initrd
            else
                echo 'Linux LIT: no casper kernel in $b'
                sleep 5
            fi
        else
            echo 'Linux LIT: GRUB cannot see $grubiso'
            sleep 5
        fi
    }
EOF
        done <"$live_pairs"
    else
        cat <<'EOF'
    menuentry 'No live medium found in live/' {
        echo 'Put an installer ISO in live/ and re-run install-grub.sh'
        sleep 5
    }
EOF
    fi
    cat <<EOF
    menuentry 'Boot existing virtual disk (LITFS9qcow)' {
        search --no-floppy --file --set=root /vmlinuz-KVER
        if [ -f /vmlinuz-KVER ]; then
            set litk=/vmlinuz-KVER
            set litr=/linuxlit-KVER.img
        else
            search --no-floppy --file --set=root /boot/vmlinuz-KVER
            set litk=/boot/vmlinuz-KVER
            set litr=/boot/linuxlit-KVER.img
        fi
        if [ -f \$litk ]; then
            linux \$litk console=tty0 loglevel=7 rdinit=/init lit.mode=disk lit.diskdev=$diskdev lit.diskfstype=$diskfstype lit.disksubvol=$disksub lit.diskpath=$diskpath
            initrd \$litr
        else
            echo 'Linux LIT: vmlinuz-KVER / linuxlit-KVER.img not found'
            sleep 5
        fi
    }
}
EOF
} >"$tmp"
rm -f "$live_pairs"
esc() { printf '%s' "$1" | sed 's/[&|\\]/\\&/g'; }
sed -i "s|KVER|$kver|g
s|DISKDEV|$(esc "$diskdev")|g
s|DISKFSTYPE|$(esc "$diskfstype")|g
s|DISKSUB|$(esc "$disksub")|g
s|DISKPATH|$(esc "$diskpath")|g" "$tmp"
install -m 0755 "$tmp" /etc/grub.d/40_linuxlit
rm -f "$tmp"

if ! grub2-mkconfig -o /boot/grub2/grub.cfg; then
    cp -a "/boot/grub2/grub.cfg.linuxlit-backup-$stamp" /boot/grub2/grub.cfg
    printf 'linuxLIT: grub2-mkconfig failed; restored grub.cfg\n' >&2
    exit 1
fi
if ! grub2-script-check /boot/grub2/grub.cfg; then
    cp -a "/boot/grub2/grub.cfg.linuxlit-backup-$stamp" /boot/grub2/grub.cfg
    printf 'linuxLIT: generated grub.cfg failed script check; restored\n' >&2
    exit 1
fi

printf 'linuxLIT: GRUB default black/white + two-level menu installed\n'
printf '  Run LIT / LIT System Selector -> live install or LITFS9qcow\n'
printf '  qcow: %s (256G qcow2, only writable virtual disk)\n' "$qcow"
