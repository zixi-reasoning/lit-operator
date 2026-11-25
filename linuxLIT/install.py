"""Install Lit onto one whole disk, replacing whatever is there.

The installer assembles the two idiots on one disk.  The first idiot is
the classic CPU: it executes the low-level bytecode (64-bit
instructions, 32-bit immediate fields) and drives the Linux kernel, the
first operator layer.  The second idiot is LIT: the only userland above
that kernel is ``/init`` + ``/lit``, and LIT executes Python's
high-level bytecode -- a whole callable/code/bytes object, an ELF, a
live PID, even QEMU's 16-bit code units -- in <=65 strict-less steps on
64-bit symbols, across parallel clusters; ``lit flat`` is the 6-item
graph sequence F^2..F^64, the 64x apply.  QEMU is the guest's machine.
LIT runs the high-level bytecode; the CPU runs LIT's low-level bytecode
through the kernel.  The operation level is Apple (KISS, one dumb
interface), not Apple hardware.

The disk is partitioned into three territories before anything is written:

    p1   1 GiB vfat  LITEFI     ESP: GRUB, BOOTX64.EFI
    p2   fixed ext4  LITROOT    LIT rootfs, kernel, guest image (hidden)
    p3   rest  raw   LITGUEST   the one whole disk exposed to QEMU

P1 boots the first idiot's kernel; P2 carries the second idiot's
userland (``/init`` + ``/lit``) and the upstream kernel image; P3 is
left raw as the guest's machine.  Once written, the system disk -- or
the USB it was burned to -- spreads the two idiots to any x86 machine
that boots it.

The LIT root (p2) and the ESP (p1) are never attached to QEMU by default.
QEMU only receives p3 as a whole SATA/AHCI disk, so a guest installer sees
one blank disk and cannot see the LIT layer.  The optional root-exposure
file can attach p2 read-only as a second SATA disk.

Runs from the install initramfs when the kernel command line carries
``lit.install=DEV`` or ``lit.install=auto``.  It runs exactly once, from
RAM, and then reboots.
"""
import ctypes
import fcntl
import os
import re
import stat
import struct
import uuid
import zlib
import subprocess
import time

NEWROOT = "/newroot"
ESP = NEWROOT + "/boot/efi"
ESP_START = "1MiB"
ESP_END = "1025MiB"
EFI_LABEL = "LITEFI"
ROOT_LABEL = "LITROOT"
GUEST_LABEL = "LITGUEST"
ROOT_MAX_MIB = 16384
ROOT_MIN_MIB = 10240
MIN_GUEST_MIB = 4096
KVER = os.uname().release
RAW_NAME = "LITFS9.img"          # legacy name, only used in exclude lists
GUEST_IMAGE = "/opt/lit/guest.img"
TOOL_PATH = "/usr/sbin:/usr/bin:/sbin:/bin"
os.environ["PATH"] = TOOL_PATH

RB_AUTOBOOT = 0x01234567
RB_POWER_OFF = 0x4321FEDC
LIBC = ctypes.CDLL("libc.so.6", use_errno=True)
_MOUNT = LIBC.mount
_MOUNT.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_char_p,
                   ctypes.c_ulong, ctypes.c_char_p]
_MOUNT.restype = ctypes.c_int
_UMOUNT2 = LIBC.umount2
_UMOUNT2.argtypes = [ctypes.c_char_p, ctypes.c_int]
_UMOUNT2.restype = ctypes.c_int
MNT_DETACH = 2

PSEUDO = re.compile(r"^(loop|ram|zram|sr|fd|nbd|rbd|dm-|md|mtdblock)")
WHOLE = re.compile(r"^(nvme\d+(?:c\d+)?n\d+|mmcblk\d+|sd[a-z]+|"
                   r"vd[a-z]+|xvd[a-z]+|hd[a-z]+)$")
SECURE_BOOT = ("/sys/firmware/efi/efivars/"
               "SecureBoot-8be4df61-93ca-11d2-aa0d-00e098032b8c")

LAST_STAGE = "select"
TOUCHED = False


def say(msg):
    print("lit-install: %s" % msg, flush=True)


def sh(cmd, **kw):
    say("$ " + " ".join(cmd))
    return subprocess.run(cmd, check=True, **kw)


def read(path, default=""):
    try:
        with open(path, "r", encoding="utf-8") as fh:
            return fh.read().strip()
    except OSError:
        return default


def karg(key):
    prefix = key + "="
    try:
        with open("/proc/cmdline", "r", encoding="utf-8") as fh:
            toks = fh.read().split()
    except OSError:
        return None
    for tok in toks:
        if tok.startswith(prefix):
            return tok[len(prefix):]
    return None


def human(n):
    if n >= 1 << 30:
        return "%.1f GiB" % (n / (1 << 30))
    return "%.0f MiB" % (n / (1 << 20))


def partition_node(dev, n):
    name = os.path.basename(os.path.realpath(dev))
    if name.startswith(("nvme", "mmcblk")):
        return dev + "p%d" % n
    if WHOLE.match(name):
        return dev + str(n)
    raise ValueError("cannot derive partition name for %s" % dev)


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
    rc = _UMOUNT2(target.encode(), MNT_DETACH)
    if rc != 0:
        say("umount %s: %s" % (target, os.strerror(ctypes.get_errno())))
    return rc == 0


def partuuid(part):
    name = os.path.basename(part)
    for line in read("/sys/class/block/%s/uevent" % name).splitlines():
        if line.startswith("PARTUUID="):
            return line.split("=", 1)[1]
    return None


def fsuuid(dev):
    out = subprocess.check_output(["blkid", "-s", "UUID", "-o", "value", dev],
                                  text=True)
    uuid = out.strip()
    if not uuid:
        raise RuntimeError("no filesystem UUID on %s" % dev)
    return uuid


def disk_bytes(dev):
    name = os.path.basename(os.path.realpath(dev))
    return int(read("/sys/class/block/%s/size" % name, "0")) * 512


def transport(name):
    rp = os.path.realpath("/sys/class/block/%s/device" % name)
    for tag, label in (("/usb", "usb"), ("/nvme", "nvme"),
                       ("/virtio", "virtio"), ("/mmc", "mmc"),
                       ("/ata", "sata")):
        if tag in rp:
            return label
    return "scsi"


def is_iso(dev):
    try:
        with open(dev, "rb") as fh:
            fh.seek(0x8001)
            return fh.read(5) == b"CD001"
    except OSError:
        return False


def secure_boot():
    try:
        with open(SECURE_BOOT, "rb") as fh:
            data = fh.read()
    except OSError:
        return False
    return len(data) >= 5 and data[4] == 1


def mounted_disks():
    names = set()
    try:
        with open("/proc/self/mountinfo", "r", encoding="utf-8") as fh:
            lines = fh.readlines()
    except OSError:
        return names
    for line in lines:
        fields = line.split()
        if len(fields) < 3:
            continue
        link = os.path.realpath("/sys/dev/block/" + fields[2])
        name = os.path.basename(link)
        if os.path.exists("/sys/class/block/%s/partition" % name):
            name = os.path.basename(os.path.dirname(link))
        names.add(name)
    return names


def medium_disks():
    """Whole disks that carry the install medium (label or ISO9660)."""
    names = set()
    serials = set()
    spec = karg("lit.medium")
    paths = []
    if spec:
        if spec.startswith("LABEL="):
            out = subprocess.run(["blkid", "-L", spec[6:]],
                                 capture_output=True, text=True)
            paths = out.stdout.split()
        elif spec.startswith("UUID="):
            out = subprocess.run(["blkid", "-U", spec[5:]],
                                 capture_output=True, text=True)
            paths = out.stdout.split()
        elif spec.startswith("PARTUUID="):
            out = subprocess.run(["blkid", "-t", "PARTUUID=" + spec[9:]],
                                 capture_output=True, text=True)
            paths = [p.rstrip(":") for p in out.stdout.split()
                     if p.startswith("/dev/")]
        elif spec.startswith("/dev/"):
            paths = [spec]
    for path in paths:
        real = os.path.realpath(path)
        name = os.path.basename(real)
        if os.path.exists("/sys/class/block/%s/partition" % name):
            name = os.path.basename(
                os.path.dirname(os.path.realpath("/sys/class/block/" + name)))
        names.add(name)
    for name in sorted(os.listdir("/sys/class/block")):
        if not WHOLE.match(name):
            continue
        dev = "/dev/" + name
        if os.path.exists(dev) and is_iso(dev):
            names.add(name)
    return names


def disk_info(name):
    base = "/sys/class/block/" + name
    if not WHOLE.match(name) or not os.path.exists(base + "/device"):
        return None
    if os.path.exists(base + "/partition"):
        return None
    path = "/dev/" + name
    if not os.path.exists(path):
        return None
    size = int(read(base + "/size", "0")) * 512
    if size <= 0:
        return None
    holders = []
    for d in ("holders", "slaves"):
        try:
            holders += os.listdir(base + "/" + d)
        except OSError:
            pass
    return {
        "name": name,
        "path": path,
        "key": os.path.realpath(base),
        "model": read(base + "/device/model") or "?",
        "vendor": read(base + "/device/vendor"),
        "serial": read(base + "/device/serial") or read(base + "/serial"),
        "size": size,
        "removable": read(base + "/removable", "0") == "1",
        "ro": read(base + "/ro", "0") == "1",
        "transport": transport(name),
        "holders": holders,
    }


def whole_disks():
    end = time.monotonic() + 10.0
    while True:
        out = []
        try:
            names = sorted(os.listdir("/sys/class/block"))
        except OSError:
            names = []
        for name in names:
            if PSEUDO.match(name):
                continue
            info = disk_info(name)
            if info:
                out.append(info)
        if out or time.monotonic() >= end:
            return out
        time.sleep(0.1)


def min_size():
    floor = (1 << 30) + (ROOT_MIN_MIB << 20) + (MIN_GUEST_MIB << 20)
    override = karg("lit.min_size")
    if override:
        try:
            return max(floor, int(override) << 30)
        except ValueError:
            pass
    return floor + (512 << 20)


def exclude_reason(info, medium, mounted):
    if info["removable"] and karg("lit.include_removable") != "1":
        return "removable"
    if info["name"] in medium or (
            info["serial"] and info["serial"] in medium):
        return "install medium"
    if info["name"] in mounted:
        return "mounted"
    if info["ro"]:
        return "read-only"
    if info["holders"]:
        return "holder/slave: " + ",".join(info["holders"])
    if info["size"] < min_size():
        return "too small (%s < %s)" % (human(info["size"]),
                                        human(min_size()))
    return None


def describe(info):
    serial = " sn=" + info["serial"] if info["serial"] else ""
    return "/dev/%s [%s] %s %s %s%s" % (
        info["name"], info["transport"], info["model"],
        human(info["size"]), "removable" if info["removable"] else "fixed",
        serial)


def show_candidates(disks, medium, mounted):
    for info in disks:
        why = exclude_reason(info, medium, mounted)
        if why is None:
            say("  candidate: " + describe(info))
        else:
            say("  skip:      %s (%s)" % (describe(info), why))


def choose_target(spec):
    medium = medium_disks()
    mounted = mounted_disks()
    disks = whole_disks()
    show_candidates(disks, medium, mounted)

    if spec and spec != "auto":
        real = os.path.realpath(spec)
        name = os.path.basename(real)
        info = disk_info(name)
        if info is None:
            raise ValueError("%s is not a whole disk" % spec)
        why = exclude_reason(info, medium, mounted)
        if why is not None:
            raise ValueError("%s: %s" % (spec, why))
        return info

    good = [d for d in disks if exclude_reason(d, medium, mounted) is None]
    if not good:
        raise RuntimeError("no install target disk found; refusing to guess")
    if len(good) == 1:
        say("target: " + describe(good[0]))
        return good[0]
    say("select the target disk:")
    for i, info in enumerate(good, 1):
        say("  [%d] %s" % (i, describe(info)))
    while True:
        answer = input("Select target disk 1-%d (q to abort): " % len(good))
        if answer.strip().lower() == "q":
            raise RuntimeError("aborted")
        try:
            n = int(answer)
        except ValueError:
            continue
        if 1 <= n <= len(good):
            info = good[n - 1]
            again = disk_info(info["name"])
            if again is None:
                raise RuntimeError("target disappeared")
            why = exclude_reason(again, medium, mounted_disks())
            if why is not None:
                raise RuntimeError("%s: %s" % (info["name"], why))
            return again


def confirm(info):
    say("target disk: %s" % describe(info))
    if secure_boot() and karg("lit.force_sb") != "1":
        raise RuntimeError(
            "Secure Boot is ON; the LIT GRUB/kernel are unsigned. "
            "Disable Secure Boot in firmware (or lit.force_sb=1 for a "
            "throwaway test) before erasing this disk.")
    say("EVERY partition and all data on this disk will be erased; "
        "p3 LITGUEST is left as one raw whole disk for QEMU.")
    if karg("lit.install.erase") == "1":
        say("lit.install.erase=1: ERASE is implicit; installing")
        return True
    try:
        answer = input("Type ERASE to install Lit on this disk: ")
    except EOFError:
        return False
    return answer.strip() == "ERASE"


def _guid_bytes(text):
    return uuid.UUID(text).bytes_le


def _crc32(data):
    return zlib.crc32(data) & 0xFFFFFFFF


def write_gpt(dev, total_bytes, root_mib):
    """Write the GPT ourselves: protective MBR, header, 128 entries, backup.

    parted 3.x segfaults in `mklabel gpt` on the minimal kernel, and
    sfdisk is not in the image.  The GPT is small and fully specified:
    writing it in Python removes both tools from the install path.
    """
    lba = 512
    total = total_bytes // lba
    last = total - 1
    first_usable = 34                 # LBA 2 + 128 entries * 128 bytes
    last_usable = last - 33
    esp_start = (1 << 20) // lba
    esp_last = (1025 << 20) // lba - 1
    p2_start = esp_last + 1
    p2_last = p2_start + root_mib * ((1 << 20) // lba) - 1
    p3_start = p2_last + 1
    p3_last = last_usable
    if p3_start > p3_last:
        raise RuntimeError("disk too small for LITGUEST")

    entries = bytearray(128 * 128)

    def put(index, type_guid, name, first, last_lba):
        off = index * 128
        entries[off:off + 16] = _guid_bytes(type_guid)
        entries[off + 16:off + 32] = uuid.uuid4().bytes_le
        struct.pack_into("<Q", entries, off + 32, first)
        struct.pack_into("<Q", entries, off + 40, last_lba)
        encoded = name.encode("utf-16-le")[:72]
        entries[off + 56:off + 56 + len(encoded)] = encoded

    put(0, "C12A7328-F81F-11D2-BA4B-00A0C93EC93B", EFI_LABEL,
        esp_start, esp_last)
    put(1, "0FC63DAF-8483-4772-8E79-3D69D8477DE4", ROOT_LABEL,
        p2_start, p2_last)
    put(2, "0FC63DAF-8483-4772-8E79-3D69D8477DE4", GUEST_LABEL,
        p3_start, p3_last)
    entries = bytes(entries)
    entries_crc = _crc32(entries)
    disk_guid = uuid.uuid4().bytes_le

    def header(current, backup, entries_lba):
        h = bytearray(92)
        h[0:8] = b"EFI PART"
        struct.pack_into("<I", h, 8, 0x00010000)
        struct.pack_into("<I", h, 12, 92)
        struct.pack_into("<Q", h, 24, current)
        struct.pack_into("<Q", h, 32, backup)
        struct.pack_into("<Q", h, 40, first_usable)
        struct.pack_into("<Q", h, 48, last_usable)
        h[56:72] = disk_guid
        struct.pack_into("<Q", h, 72, entries_lba)
        struct.pack_into("<I", h, 80, 128)
        struct.pack_into("<I", h, 84, 128)
        struct.pack_into("<I", h, 88, entries_crc)
        struct.pack_into("<I", h, 16, _crc32(bytes(h)))
        return bytes(h)

    mbr = bytearray(512)
    mbr[450] = 0xEE
    struct.pack_into("<I", mbr, 454, 1)
    struct.pack_into("<I", mbr, 458, min(total - 1, 0xFFFFFFFF))
    mbr[510:512] = b"\x55\xaa"

    with open(dev, "r+b", buffering=0) as fh:
        fh.write(bytes(mbr))
        fh.seek(lba)
        fh.write(header(1, last, 2))
        fh.seek(2 * lba)
        fh.write(entries)
        fh.seek((last - 32) * lba)
        fh.write(entries)
        fh.seek(last * lba)
        fh.write(header(last, 1, last - 32))
        fh.flush()
        os.fsync(fh.fileno())
    try:
        fd = os.open(dev, os.O_RDONLY)
        try:
            fcntl.ioctl(fd, 0x125F)           # BLKRRPART
        finally:
            os.close(fd)
    except OSError:
        subprocess.run(["blockdev", "--rereadpt", dev], check=False)
    say("gpt: LITEFI %d-%d LITROOT %d-%d LITGUEST %d-%d (last LBA %d)"
        % (esp_start, esp_last, p2_start, p2_last, p3_start, p3_last, last))


def make_partitions(dev):
    global TOUCHED, LAST_STAGE
    total = disk_bytes(dev)
    disk_mib = total >> 20
    root_mib = min(ROOT_MAX_MIB, max(ROOT_MIN_MIB, disk_mib // 6))
    override = karg("lit.rootmib")
    if override:
        try:
            root_mib = int(override)
        except ValueError:
            pass
    root_mib = max(ROOT_MIN_MIB,
                   min(root_mib, disk_mib - 1025 - MIN_GUEST_MIB - 64))
    p2_end = 1025 + root_mib
    if p2_end + MIN_GUEST_MIB + 64 > disk_mib:
        root_mib = max(ROOT_MIN_MIB, disk_mib - 1025 - MIN_GUEST_MIB - 64)
        p2_end = 1025 + root_mib
    if p2_end + 64 >= disk_mib:
        raise RuntimeError("disk too small for ESP + LITROOT + LITGUEST")

    LAST_STAGE = "wipefs"
    sh(["wipefs", "-a", dev])
    TOUCHED = True
    LAST_STAGE = "partitions"
    write_gpt(dev, total, root_mib)
    p1, p2, p3 = (partition_node(dev, n) for n in (1, 2, 3))
    for p in (p1, p2, p3):
        if not wait_node(p):
            raise FileNotFoundError("partition never appeared: %s" % p)
    if not wait_node(p2):
        raise FileNotFoundError(p2)
    time.sleep(0.2)
    root_uuid = partuuid(p2)
    if not root_uuid:
        raise RuntimeError("no PARTUUID for %s" % p2)
    say("partitions: p1=%s p2=%s (%d MiB) p3=%s (raw guest disk)"
        % (p1, p2, root_mib, p3))
    return p1, p2, p3, root_uuid


def make_filesystems(p1, p2, p3):
    global LAST_STAGE
    LAST_STAGE = "filesystems"
    sh(["mkfs.vfat", "-F", "32", "-n", EFI_LABEL, p1])
    sh(["mkfs.ext4", "-F", "-q", "-m", "0", "-L", ROOT_LABEL, p2])
    # p3 stays raw: wipe old signatures but never format it on the host.
    sh(["wipefs", "-a", p3])
    say("guest disk p3 left raw (whole disk for QEMU)")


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
    global LAST_STAGE
    LAST_STAGE = "rootfs"
    cmd = ["rsync", "-aHAX", "--one-file-system"]
    for path in (NEWROOT, "/proc", "/sys", "/dev", "/run", "/tmp"):
        cmd += ["--exclude", path]
    cmd += ["/", NEWROOT + "/"]
    sh(cmd)


def install_kernel():
    """Copy the upstream kernel image: the first idiot's half of the disk."""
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

    The boot initramfs is generated from the installed rootfs, so the
    second idiot (``/init`` + ``/lit``) travels as one image; there is
    no second rootfs to keep in sync.
    """
    global LAST_STAGE
    LAST_STAGE = "boot-initramfs"
    find = subprocess.Popen(
        ["find", ".", "-xdev",
         "(", "-path", "./opt/lit/vmlinuz-*", "-o",
         "-path", "./opt/lit/" + RAW_NAME, "-o",
         "-path", "./opt/lit/guest.img", ")",
         "-prune", "-o", "-print0"],
        cwd="/", stdout=subprocess.PIPE)
    cpio = subprocess.Popen(
        ["cpio", "--null", "-o", "-H", "newc", "--owner=0:0"],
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


def prepare_guest(p3):
    """P3 is the guest's machine: leave it raw, QEMU gets it whole."""
    say("guest disk: %s (raw whole disk; QEMU gets only this partition)" % p3)


def write_grub_cfg(fs_uuid, part_uuid):
    """Write the menu that boots the first idiot and, via init=, the second."""
    global LAST_STAGE
    LAST_STAGE = "grub.cfg"
    os.makedirs(NEWROOT + "/boot/grub2", exist_ok=True)
    path = NEWROOT + "/boot/grub2/grub.cfg"
    # Safe default: the host keeps the display (tty0 + efifb), the
    # guest gets an emulated VGA rendered by QEMU curses.  lit.devices=
    # all is the opt-in full passthrough (x-vga, host goes serial).
    common = ("root=PARTUUID=%s ro console=tty0 loglevel=7 sysrq=0 "
              "init=/init amd_iommu=on intel_iommu=on iommu=pt "
              "fbcon=font:VGA8x8"
              % part_uuid)
    entries = [
        "menuentry 'Run LIT' --class linux {\n"
        "    insmod part_gpt\n"
        "    insmod ext2\n"
        "    search --no-floppy --fs-uuid --set=root %s\n"
        "    linux /boot/vmlinuz-%s %s lit.feed=1 lit.feed.panel=1\n"
        "    initrd /boot/linuxlit-%s.img\n"
        "}\n" % (fs_uuid, KVER, common, KVER),
        "menuentry 'Run LIT (feed, diagnostic)' --class linux {\n"
        "    insmod part_gpt\n"
        "    insmod ext2\n"
        "    search --no-floppy --fs-uuid --set=root %s\n"
        "    linux /boot/vmlinuz-%s %s lit.feed=1 lit.feed.panel=1\n"
        "    initrd /boot/linuxlit-%s.img\n"
        "}\n" % (fs_uuid, KVER, common, KVER),
    ]
    if os.path.exists(NEWROOT + GUEST_IMAGE):
        entries.append(
            "menuentry 'Install guest OS in QEMU' --class linux {\n"
            "    insmod part_gpt\n"
            "    insmod ext2\n"
            "    search --no-floppy --fs-uuid --set=root %s\n"
            "    linux /boot/vmlinuz-%s %s lit.guest.install=1 "
            "lit.guest.image=%s\n"
            "    initrd /boot/linuxlit-%s.img\n"
            "}\n" % (fs_uuid, KVER, common, GUEST_IMAGE, KVER))
    text = ("set default=0\nset timeout=3\nset timeout_style=menu\n"
            "set gfxmode=1920x1080x32,1600x900x32,1280x720x32,1024x768x32,auto\n"
            "set gfxpayload=keep\n"
            "insmod all_video\n\n"
            + "\n".join(entries))
    with open(path, "w", encoding="utf-8") as fh:
        fh.write(text)
    os.chmod(path, 0o644)
    # grub-install here is Debian's: its prefix is /boot/grub, while the
    # menu lives in /boot/grub2; a removable EFI core may also search its
    # own ESP.  The config is self-contained (each entry searches the LIT
    # root by UUID), so put the same text at every prefix in play.
    copies = [NEWROOT + "/boot/grub/grub.cfg",
              ESP + "/EFI/BOOT/grub.cfg",
              ESP + "/boot/grub/grub.cfg",
              ESP + "/boot/grub2/grub.cfg"]
    for copy in copies:
        os.makedirs(os.path.dirname(copy), exist_ok=True)
        with open(copy, "w", encoding="utf-8") as fh:
            fh.write(text)
        os.chmod(copy, 0o644)
    say("grub.cfg: %s (%d entries, +%d prefix copies)"
        % (path, len(entries), len(copies)))


def install_grub():
    env = dict(os.environ, PATH=TOOL_PATH)
    sh(["grub2-install", "--target=x86_64-efi",
        "--efi-directory=" + ESP,
        "--boot-directory=" + NEWROOT + "/boot",
        "--removable", "--no-nvram"], env=env)


def add_efi_entry(dev):
    if not os.path.isdir("/sys/firmware/efi/efivars"):
        say("no efivars: the fallback ESP path \\EFI\\BOOT\\BOOTX64.EFI boots")
        return
    subprocess.run(
        ["efibootmgr", "-c", "-d", dev, "-p", "1", "-L", "Lit",
         "-l", r"\EFI\BOOT\BOOTX64.EFI"], check=False)


def prompt_remove_usb(info):
    if karg("lit.install.erase") == "1":
        # No keyboard, no loop: power off and let the human unplug the
        # medium.  Booting the installer again would erase the same disk.
        say("installed; powering off -- REMOVE THE INSTALL MEDIUM, then "
            "power on and boot Lit")
        os.sync()
        LIBC.reboot(ctypes.c_int(RB_POWER_OFF))
        while True:
            time.sleep(3600)
    if karg("lit.test") == "1":
        say("lit.test=1: skipping the removal gate")
        return True
    if karg("lit.no_reboot") == "1":
        say("installed; power off and remove the install medium")
        return False
    say("The install medium must not boot again before the internal disk.")
    say("Remove the USB/ISO now, then press Enter to reboot.")
    try:
        input("Remove the medium, press Enter to reboot: ")
    except EOFError:
        time.sleep(5)
    return True


def reboot():
    os.sync()
    say("reboot into Lit")
    LIBC.reboot(ctypes.c_int(RB_AUTOBOOT))
    while True:
        time.sleep(3600)


def run(spec):
    """Assemble the two idiots onto one whole disk, then reboot.

    The USB or system disk written here spreads them to any x86 machine
    that boots it.
    """
    global LAST_STAGE, TOUCHED
    LAST_STAGE = "select"
    TOUCHED = False
    try:
        info = choose_target(spec or "auto")
        if not confirm(info):
            say("aborted; the disk was not touched")
            return False
        p1, p2, p3, root_uuid = make_partitions(info["path"])
        make_filesystems(p1, p2, p3)
        mount_target(p1, p2)
        try:
            copy_rootfs()
            install_kernel()
            make_boot_initramfs(NEWROOT + "/boot/linuxlit-" + KVER + ".img")
            prepare_guest(p3)
            fs_uuid = fsuuid(p2)
            install_grub()
            write_grub_cfg(fs_uuid, root_uuid)
            add_efi_entry(info["path"])
            os.sync()
        finally:
            unmount(ESP)
            unmount(NEWROOT)
        if prompt_remove_usb(info):
            reboot()
        return True
    except Exception:
        if TOUCHED:
            say("install failed at stage %s; the disk is PARTIALLY WRITTEN"
                % LAST_STAGE)
            say("keep the install USB: it is the recovery medium")
        else:
            say("install failed at stage %s; the disk was not touched"
                % LAST_STAGE)
        raise
