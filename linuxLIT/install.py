"""Install Linux LIT onto one whole disk, replacing whatever is there.

Runs from the install initramfs when the kernel command line carries
``lit.install=DEV``.  The LIT rootfs is already in memory, the target
disk is not mounted and no file of the old system is read: the installer
runs exactly once, from RAM, and then reboots into the installed system.

Layout it writes:

    p1   1 GiB vfat   LITEFI   -> /boot/efi   (GRUB EFI, BOOTX64.EFI)
    p2   the rest     ext4     -> /           (LIT rootfs)
         /boot/vmlinuz-KVER
         /boot/linuxlit-KVER.img   (boot initramfs, made here on the disk)
         /var/lit/LITFS9.img       (raw ext4 virtual disk, QEMU format=raw)

The final GRUB menu has one entry, ``Run LIT``; there is no second
system and no qcow2 layer anywhere.  The boot initramfs is generated at
install time from the installed rootfs, so the disk and the initramfs
are the same bits by construction.
"""
import ctypes
import os
import stat
import subprocess
import time

NEWROOT = "/newroot"
ESP = NEWROOT + "/boot/efi"
ESP_START = "1MiB"
ESP_END = "1025MiB"          # 1 MiB alignment + 1 GiB ESP
RAW_MAX = 256 << 30          # LITFS9.img: raw ext4, at most 256G
RAW_NAME = "LITFS9.img"
KVER = os.uname().release

LIBC = ctypes.CDLL("libc.so.6", use_errno=True)
_MOUNT = LIBC.mount
_MOUNT.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_char_p,
                   ctypes.c_ulong, ctypes.c_char_p]
_MOUNT.restype = ctypes.c_int
_UMOUNT2 = LIBC.umount2
_UMOUNT2.argtypes = [ctypes.c_char_p, ctypes.c_int]
_UMOUNT2.restype = ctypes.c_int

RB_AUTOBOOT = 0x01234567

# PID 1 starts with a minimal environment (there is no login shell), so
# subprocess must not rely on an inherited PATH.
TOOL_PATH = "/usr/sbin:/usr/bin:/sbin:/bin"
os.environ["PATH"] = TOOL_PATH


def say(msg):
    print("lit-install: %s" % msg, flush=True)


def sh(cmd, **kw):
    say("$ " + " ".join(cmd))
    return subprocess.run(cmd, check=True, **kw)


def node(dev, n):
    """Partition n of a whole disk: nvme0n1p1, sda1, vda1."""
    return "%sp%d" % (dev, n) if dev[-1].isdigit() else "%s%d" % (dev, n)


def wait_node(path, timeout=15.0):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if os.path.exists(path):
            return True
        time.sleep(0.05)
    return os.path.exists(path)


def mount(source, target, fstype=None, flags=0):
    rc = _MOUNT(source.encode() if source else None, target.encode(),
                fstype.encode() if fstype else None, ctypes.c_ulong(flags),
                None)
    if rc == 0:
        return True
    say("mount %s on %s: %s" % (fstype or "bind", target,
                                os.strerror(ctypes.get_errno())))
    return False


def unmount(target):
    rc = _UMOUNT2(target.encode(), 2)  # MNT_DETACH
    if rc != 0:
        say("umount %s: %s" % (target, os.strerror(ctypes.get_errno())))
    return rc == 0


def partuuid(path):
    name = os.path.basename(path)
    try:
        with open("/sys/class/block/%s/uevent" % name, "r",
                  encoding="utf-8") as fh:
            for line in fh:
                if line.startswith("PARTUUID="):
                    return line.strip().split("=", 1)[1]
    except OSError:
        pass
    return None


def fsuuid(dev):
    out = subprocess.check_output(
        ["blkid", "-s", "UUID", "-o", "value", dev], text=True)
    uuid = out.strip()
    if not uuid:
        raise RuntimeError("no filesystem UUID on %s" % dev)
    return uuid


def disk_bytes(dev):
    name = os.path.basename(dev)
    with open("/sys/class/block/%s/size" % name, "r", encoding="utf-8") as fh:
        return int(fh.read().strip()) * 512


def describe(dev):
    name = os.path.basename(dev)
    model = ""
    try:
        with open("/sys/class/block/%s/device/model" % name, "r",
                  encoding="utf-8") as fh:
            model = " " + fh.read().strip()
    except OSError:
        pass
    return "%s (%s%.1f GiB)" % (dev, model, disk_bytes(dev) / (1 << 30))


def confirm(dev):
    say("target disk: %s" % describe(dev))
    subprocess.run(["parted", "-s", dev, "unit", "MiB", "print"],
                   check=False)
    say("EVERY partition and all data on this disk will be erased.")
    say("The installed Fedora is not kept; the disk becomes LIT only.")
    try:
        answer = input("Type ERASE to install Linux LIT on this disk: ")
    except EOFError:
        return False
    return answer.strip() == "ERASE"


def make_partitions(dev):
    sh(["parted", "-s", dev, "mklabel", "gpt"])
    sh(["parted", "-s", dev, "mkpart", "LITEFI", "fat32",
        ESP_START, ESP_END])
    sh(["parted", "-s", dev, "set", "1", "esp", "on"])
    sh(["parted", "-s", dev, "mkpart", "LITROOT", "ext4",
        ESP_END, "100%"])
    p1, p2 = node(dev, 1), node(dev, 2)
    for p in (p1, p2):
        if not wait_node(p):
            raise FileNotFoundError("partition never appeared: %s" % p)
    return p1, p2


def make_filesystems(p1, p2):
    sh(["mkfs.vfat", "-F", "32", "-n", "LITEFI", p1])
    sh(["mkfs.ext4", "-F", "-m", "0", "-L", "LITROOT", p2])


def mount_target(p1, p2):
    os.makedirs(NEWROOT, exist_ok=True)
    if not mount(p2, NEWROOT, "ext4"):
        raise OSError("cannot mount %s" % p2)
    os.makedirs(ESP, exist_ok=True)
    if not mount(p1, ESP, "vfat"):
        unmount(NEWROOT)
        raise OSError("cannot mount %s" % p1)


def copy_rootfs():
    """The running initramfs root is the rootfs: copy it, skip mountpoints."""
    cmd = ["rsync", "-aHAX", "--one-file-system"]
    for path in (NEWROOT, "/proc", "/sys", "/dev", "/run", "/tmp"):
        cmd += ["--exclude", path]
    cmd += ["/", NEWROOT + "/"]
    sh(cmd)


def install_kernel():
    src = "/opt/lit/vmlinuz-" + KVER
    if not os.path.exists(src):
        raise FileNotFoundError(src)
    dst = NEWROOT + "/boot/vmlinuz-" + KVER
    os.makedirs(NEWROOT + "/boot", exist_ok=True)
    with open(src, "rb") as fh_in, open(dst, "wb") as fh_out:
        while True:
            block = fh_in.read(1 << 20)
            if not block:
                break
            fh_out.write(block)
    os.chmod(dst, 0o644)
    say("kernel: %s" % dst)


def make_boot_initramfs(out):
    """Pack the installed rootfs into the initramfs this disk will boot.

    -xdev keeps /proc, /sys, /dev, /run, /tmp and the mounted /newroot
    out; the kernel copy under /opt/lit is not part of the early image.
    """
    find = subprocess.Popen(
        ["find", ".", "-xdev",
         "(", "-path", "./opt/lit/vmlinuz-*", "-o",
         "-path", "./opt/lit/" + RAW_NAME, ")",
         "-prune", "-o", "-print0"],
        cwd="/", stdout=subprocess.PIPE)
    cpio = subprocess.Popen(
        ["cpio", "--null", "-o", "-H", "newc"],
        cwd="/", stdin=find.stdout, stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL)
    find.stdout.close()
    zstd = subprocess.Popen(
        ["zstd", "-12", "-T0", "-q", "-f", "-o", out],
        stdin=cpio.stdout)
    cpio.stdout.close()
    rc_z = zstd.wait()
    rc_c = cpio.wait()
    rc_f = find.wait()
    if rc_z or rc_c or rc_f:
        raise RuntimeError("initramfs pipeline failed (%d/%d/%d)"
                           % (rc_f, rc_c, rc_z))
    say("boot initramfs: %s (%d MiB)"
        % (out, os.path.getsize(out) >> 20))


def make_virtual_disk():
    """The one writable virtual device: a raw ext4 file, no qcow2 layer.

    Sparse, and sized to the installed root: 256G on a full machine,
    less on a small test disk.  QEMU attaches it with format=raw; the
    block layer writes the file directly.
    """
    var = NEWROOT + "/var/lit"
    os.makedirs(var, exist_ok=True)
    raw = var + "/" + RAW_NAME
    st = os.statvfs(NEWROOT)
    total = st.f_frsize * st.f_blocks
    want = min(RAW_MAX, max(1 << 30, total // 3))
    with open(raw, "wb") as fh:
        fh.truncate(want)
    sh(["mkfs.ext4", "-F", "-q", "-m", "0", "-L", "LITFS9", raw])
    on_disk = subprocess.check_output(["du", "-h", raw],
                                      text=True).split()[0]
    say("virtual disk: %s (%d GiB raw, %s on disk)" % (raw, want >> 30,
                                                       on_disk))


def write_grub_cfg(fs_uuid, part_uuid):
    os.makedirs(NEWROOT + "/boot/grub2", exist_ok=True)
    path = NEWROOT + "/boot/grub2/grub.cfg"
    text = (
        "set default=0\n"
        "set timeout=3\n"
        "menuentry 'Run LIT' {\n"
        "    insmod part_gpt\n"
        "    insmod ext2\n"
        "    search --no-floppy --fs-uuid --set=root %s\n"
        "    linux /boot/vmlinuz-%s root=PARTUUID=%s ro "
        "console=tty0 loglevel=7 sysrq=0 init=/init\n"
        "    initrd /boot/linuxlit-%s.img\n"
        "}\n" % (fs_uuid, KVER, part_uuid, KVER))
    with open(path, "w", encoding="utf-8") as fh:
        fh.write(text)
    os.chmod(path, 0o644)
    say("grub.cfg: %s (one entry: Run LIT)" % path)


def install_grub():
    env = dict(os.environ, PATH="/usr/sbin:/usr/bin:/sbin:/bin")
    sh(["grub2-install", "--target=x86_64-efi",
        "--efi-directory=" + ESP,
        "--boot-directory=" + NEWROOT + "/boot",
        "--removable", "--no-nvram"], env=env)


def add_efi_entry(dev):
    if not os.path.isdir("/sys/firmware/efi/efivars"):
        say("no efivars: the fallback ESP path \\EFI\\BOOT\\BOOTX64.EFI boots")
        return
    subprocess.run(
        ["efibootmgr", "-c", "-d", dev, "-p", "1", "-L", "Linux LIT",
         "-l", r"\EFI\BOOT\BOOTX64.EFI"], check=False)


def reboot():
    os.sync()
    say("reboot into Linux LIT")
    LIBC.reboot(ctypes.c_int(RB_AUTOBOOT))
    while True:
        time.sleep(3600)


def run(dev):
    say("Linux LIT installer")
    if not dev or not dev.startswith("/dev/"):
        raise ValueError("lit.install= must be a whole-disk /dev path")
    if not wait_node(dev):
        raise FileNotFoundError("target disk never appeared: %s" % dev)
    st = os.stat(dev)
    if not stat.S_ISBLK(st.st_mode):
        raise ValueError("%s is not a block device" % dev)
    name = os.path.basename(dev)
    if os.path.exists("/sys/class/block/%s/partition" % name):
        raise ValueError("%s is a partition; give the whole disk" % dev)
    if not confirm(dev):
        say("aborted; the disk was not touched")
        return False

    p1, p2 = make_partitions(dev)
    make_filesystems(p1, p2)
    mount_target(p1, p2)
    try:
        copy_rootfs()
        install_kernel()
        make_boot_initramfs(NEWROOT + "/boot/linuxlit-" + KVER + ".img")
        make_virtual_disk()
        fs_uuid = fsuuid(p2)
        part_uuid = partuuid(p2) or ""
        if not part_uuid:
            raise RuntimeError("no PARTUUID for %s" % p2)
        install_grub()
        write_grub_cfg(fs_uuid, part_uuid)
        add_efi_entry(dev)
        os.sync()
    finally:
        unmount(ESP)
        unmount(NEWROOT)
    say("installed: %s is LIT only (Run LIT)" % dev)
    reboot()
    return True
