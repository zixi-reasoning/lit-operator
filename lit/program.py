"""Whole-program feeding: the second idiot eats the program image itself.

Two idiots run every program.  The first idiot is the CPU; it drives the
Linux kernel (the first operator layer) to run LIT's low-level bytecode.
The second idiot is LIT, and this module is its whole-program mouth: an
ELF's PT_LOAD segments, a live process's readable mappings, or the guest
RAM shared-memory file fed to QEMU are read as raw bytes, shattered into
64-bit LIT variables (QEMU's instantiated 16-bit code units included),
and fed to the VF machine.  The mapping records (address range,
permissions, path, clock) stay next to the result.  ``lit flat`` is the
6-item graph sequence F^2..F^64, the 64x apply.  Not Apple-exclusive:
any x86 Linux kernel plus this userland is enough.

【物化后的 guest 把所有物理&虚拟设备 mapping 冻结扭结】
     -> lit 在每个石英步上
lit石英 = ABI石英(【物化后的 guest（一定是冻结）】)   -kvm / -tcg
     -> 【lit 再回写到虚拟磁盘块里面】

No guest instruction logic and no decoder.  An ELF's PT_LOAD segments, a
live process's readable mappings, or the guest RAM shared-memory file fed
to QEMU are read as raw bytes, shattered into 64-bit LIT variables, and
fed to the VF machine.  The mapping records (address range, permissions,
path, clock) stay next to the result.

    r = lit.operator("/usr/bin/qemu-system-x86_64")   # an ELF file
    r = lit.operator(1234)                            # a live process
    r = feed_guest("/dev/shm/lit-guest")              # the paused guest

Each program gets its own machine, so several programs are isolated.  The
operator does not decode x86 or QEMU semantics; it eats the whole program
image exactly as it is.  lit is brainless, but lifted by the discrete
lattice iteration: the strict-less d is exact.

Discrete lattice well-ordering (strict-less knot):
    |D| < 65        (64 bit positions + the final halt tick; +1 worst)
This is the natural-number guarantee for a knot where every tick only
turns bits off.  A shift/ring is a rotation, not a strict-less knot: its d
can stay constant forever (measured: d0 = d64 = 8,689,468 on 4 MiB of
random RAM + BIOS), so |D| < 65 does not apply to the ring placeholder.
"""
import mmap
import os
import struct
import time
from collections import namedtuple

from . import LitMachine
from ._lit import ring_tick
from .ingest import IngestResult

__all__ = ["program", "feed_guest", "Mapping", "LATTICE_HALT_TICKS",
           "LIT_OP_BASE", "LIT_OP_SIZE"]

WORD = 8                    # one LIT variable: the machine's uint64 word
WINDOW_WORDS = 1 << 15      # 256 KiB per bite; the machine's n
PT_LOAD = 1
LATTICE_HALT_TICKS = 65     # |D| < 65 for a strict-less knot (+1 worst)

# The lit operator root device: a 64 KiB window at the top of the 32-bit
# PCI hole in the guest physical space.  It is part of the frozen guest
# space fed to the operator (appended after RAM + BIOS/ROM); the mapping
# record names it "lit-operator"/"device".  Layout:
#
#   0x00  magic   8s   b"LITOP\0\0\0"
#   0x08  version u32  1
#   0x0c  L       u32  64
#   0x10  slots   u64  guest words n
#   0x18  clusters u32 1
#   0x1c  halt    u32  LATTICE_HALT_TICKS
#   0x20  base    u64  LIT_OP_BASE
#   0x28  size    u64  LIT_OP_SIZE
#   0x30  words   u64  guest words n
#   0x38  flags   u64  1 (frozen)
#   0x40..0x10000      zero (the device is frozen; nothing writes it)
LIT_OP_BASE = 0xFEBF0000
LIT_OP_SIZE = 64 << 10
LIT_OP_MAGIC = b"LITOP\0\0\0"
LIT_OP_VERSION = 1

Mapping = namedtuple("Mapping", "start end perms offset path kind")


def lit_operator_window(n):
    """The 64 KiB lit operator root-device window for a guest of n words."""
    w = bytearray(LIT_OP_SIZE)
    struct.pack_into("<8sIIQIIQQQQ", w, 0,
                     LIT_OP_MAGIC, LIT_OP_VERSION, 64, n,
                     1, LATTICE_HALT_TICKS, LIT_OP_BASE, LIT_OP_SIZE,
                     n, 1)
    return w


def _clock_word():
    return time.clock_gettime_ns(time.CLOCK_MONOTONIC)


def _elf_image(path):
    with open(path, "rb") as fh:
        data = fh.read()
    if data[:4] != b"\x7fELF":
        raise ValueError("%s is not an ELF file" % path)
    if data[4] != 2 or data[5] != 1:
        raise ValueError("%s is not a little-endian ELF64 file" % path)
    phoff = struct.unpack_from("<Q", data, 0x20)[0]
    phentsize = struct.unpack_from("<H", data, 0x36)[0]
    phnum = struct.unpack_from("<H", data, 0x38)[0]
    chunks = []
    mappings = []
    for i in range(phnum):
        off = phoff + i * phentsize
        (p_type, p_flags, p_offset, p_vaddr, _p_paddr, p_filesz,
         p_memsz, _p_align) = struct.unpack_from("<IIQQQQQQ", data, off)
        if p_type != PT_LOAD:
            continue
        seg = data[p_offset:p_offset + p_filesz]
        if len(seg) < p_memsz:
            seg += b"\x00" * (p_memsz - len(seg))
        chunks.append(seg)
        perms = ("r" if p_flags & 4 else "-") + \
                ("w" if p_flags & 2 else "-") + \
                ("x" if p_flags & 1 else "-")
        mappings.append(Mapping(p_vaddr, p_vaddr + p_memsz, perms,
                                p_offset, str(path), "elf"))
    if not chunks:
        raise ValueError("%s has no PT_LOAD segment" % path)
    return b"".join(chunks), tuple(mappings)


def _read_pages(fd, start, end):
    """Read a readable mapping page by page; unreadable pages become zero."""
    buf = bytearray()
    for addr in range(start, end, 4096):
        size = min(4096, end - addr)
        try:
            part = os.pread(fd, size, addr)
        except OSError:
            part = b""
        if len(part) < size:
            part += b"\x00" * (size - len(part))
        buf += part
    return bytes(buf)


def _pid_image(pid):
    with open("/proc/%d/maps" % pid, "r", encoding="utf-8") as fh:
        lines = fh.readlines()
    mappings = []
    chunks = []
    fd = os.open("/proc/%d/mem" % pid, os.O_RDONLY)
    try:
        for line in lines:
            fields = line.split(None, 5)
            start_s, end_s = fields[0].split("-")
            start, end = int(start_s, 16), int(end_s, 16)
            perms = fields[1]
            offset = int(fields[2], 16)
            path = fields[5].strip() if len(fields) > 5 else ""
            kind = "device" if path.startswith(("/dev/", "/sys/")) else \
                   "process"
            mappings.append(Mapping(start, end, perms, offset, path, kind))
            if "r" not in perms or path in ("[vvar]", "[vsyscall]"):
                continue
            chunks.append(_read_pages(fd, start, end))
    finally:
        os.close(fd)
    if not chunks:
        raise ValueError("pid %d has no readable mapping" % pid)
    return b"".join(chunks), tuple(mappings)


def _feed(image, mappings, source, ticks):
    clock = _clock_word()
    image = image + struct.pack("<Q", clock)
    mappings = mappings + (Mapping(0, 0, "r", 0, "CLOCK_MONOTONIC", "clock"),)
    if len(image) % WORD:
        image += b"\x00" * (WORD - len(image) % WORD)
    words = memoryview(image).cast("Q")
    total = len(words)
    window = min(WINDOW_WORDS, total)
    m = LitMachine([0] * window, n=window, L=64, clusters=1)
    m.graph([0] + list(range(window - 1)), [1] * window)
    distances = []
    for start in range(0, total, window):
        chunk = words[start:start + window]
        if len(chunk) < window:
            pad = bytearray(window * WORD)
            pad[:len(chunk) * WORD] = memoryview(chunk).cast("B")
            chunk = memoryview(pad).cast("Q")
        m._load(chunk)
        for _ in range(ticks):
            d = m.step()[0]
            distances.append(d)
            if d == 0:
                break
    return IngestResult(words, m._v0, distances, ticks, L=64,
                        mappings=mappings, source=source)


def program(obj, ticks=1):
    """ELF path or live PID -> one isolated LIT machine over its image."""
    if isinstance(obj, int):
        image, mappings = _pid_image(obj)
        source = "pid:%d" % obj
    else:
        image, mappings = _elf_image(obj)
        source = str(obj)
    return _feed(image, mappings, source, ticks)


def feed_guest(ram_path="/dev/shm/lit-guest", ticks=1, write_back=False,
               expose=False, in_place=False):
    """Feed the frozen guest space.

    ``in_place=True`` is the first-principles path: the guest RAM mapping
    is the state, and `ring_tick` walks it backwards in place.  The result
    stays in the guest RAM; there is no compact copy and no ROM/operator
    window, so a guest of G bytes costs G (not 2G).  Root exposure is the
    P2 read-only SATA disk, not a copied window.

    Without ``in_place`` the RAM + BIOS/ROM (+ optional operator window)
    are flattened into one compact uint64 array; ``expose`` gates the
    operator window.  The ring is forward and in place either way.

    For a strict-less knot the discrete lattice well-ordering gives
    |D| < 65 (64 bit positions + the final halt tick; +1 worst case).
    The ring used here is a rotation, not a strict-less knot, so its d can
    stay constant; the bound is not claimed for this placeholder.
    """
    if in_place:
        fd = os.open(ram_path, os.O_RDWR)
        try:
            ram_size = os.fstat(fd).st_size
            if ram_size < WORD or ram_size % WORD:
                raise ValueError("guest RAM must be whole 64-bit words")
            mm = mmap.mmap(fd, ram_size, access=mmap.ACCESS_WRITE)
            view = memoryview(mm)
            try:
                distances = []
                for _ in range(ticks):
                    d = ring_tick(view, L=64, wrap=True)
                    distances.append(d)
                    if d == 0:
                        break
                mm.flush()
            finally:
                view.release()
                mm.close()
        finally:
            os.close(fd)
        clock = time.clock_gettime_ns(time.CLOCK_MONOTONIC)
        mappings = (
            Mapping(0, ram_size, "rw-", 0, ram_path, "guest"),
            Mapping(0, 0, "r", 0, "CLOCK_MONOTONIC=%d" % clock, "clock"),
        )
        return IngestResult((), (), distances, ticks, L=64,
                            mappings=mappings, source="guest:" + ram_path,
                            total_words=ram_size // WORD)

    bios = "/usr/share/seabios/bios-256k.bin"
    fd = os.open(ram_path, os.O_RDWR if write_back else os.O_RDONLY)
    try:
        ram_size = os.fstat(fd).st_size
        if ram_size < WORD or ram_size % WORD:
            raise ValueError("guest RAM must be whole 64-bit words")
        rom = b""
        if os.path.exists(bios):
            with open(bios, "rb") as fh:
                rom = fh.read()
        if len(rom) % WORD:
            rom += b"\x00" * (WORD - len(rom) % WORD)
        acc = mmap.ACCESS_WRITE if write_back else mmap.ACCESS_READ
        mm = mmap.mmap(fd, ram_size, access=acc)
        try:
            # space is the compact ABI image: RAM, BIOS/ROM, then the
            # optional lit operator device.  The ring graph is forward
            # (slot i reads slot i-1), so the tick is an in-place backward
            # walk over this very image: one uint64 array, no snapshot
            # copy and no src/gain/weight tables.  A guest of G bytes
            # costs G plus the operator window only when exposed.
            op_size = LIT_OP_SIZE if expose else 0
            n = (ram_size + len(rom) + op_size) // WORD
            space = bytearray(n * WORD)
            space[:ram_size] = mm
            space[ram_size:ram_size + len(rom)] = rom
            if expose:
                space[ram_size + len(rom):] = lit_operator_window(n)
            view = memoryview(space)
            distances = []
            for _ in range(ticks):
                d = ring_tick(view, L=64, wrap=True)
                distances.append(d)
                if d == 0:
                    break
            if write_back:
                mm[:ram_size] = space[:ram_size]
                mm.flush()
        finally:
            mm.close()
    finally:
        os.close(fd)

    clock = time.clock_gettime_ns(time.CLOCK_MONOTONIC)
    mappings = (
        Mapping(0, ram_size, "rw-", 0, ram_path, "guest"),
    )
    if rom:
        mappings += (Mapping(0x100000000 - len(rom), 0x100000000, "r-x",
                             0, bios, "rom"),)
    if expose:
        mappings += (
            # lit as an operator device on the ABI physical side of the
            # guest hub; its bytes sit in the compact space after RAM+ROM.
            Mapping(LIT_OP_BASE, LIT_OP_BASE + LIT_OP_SIZE, "rw-",
                    ram_size + len(rom), "lit-operator", "device"),
        )
    mappings += (
        Mapping(0, 0, "r", 0, "CLOCK_MONOTONIC=%d" % clock, "clock"),
    )
    return IngestResult((), (), distances, ticks, L=64, mappings=mappings,
                        source="guest:" + ram_path, total_words=n)
