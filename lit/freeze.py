#!/usr/bin/env python3
"""Freeze Python bytecode into a LITF state file.

The frozen file is what litclock drives from the system clock:

    "LITF" n:u32 k:u32 bits:u32 pad:u32
    state[n*k]:u64
    src[n*k]:u32
    gain[n*k]:u64
    weight[n*k]:u64

For this first freezer the graph is the forward shift graph (slot i
reads i-1), L=16, and the initial state is the Python code-unit stream:
one 16-bit code unit per slot.  It is the same ingest model as
`litc --python`, but now the state is advanced by clock edges instead
of an opcode interpreter loop.
"""
import struct
import sys
import types


def code_units(code):
    out = bytearray()
    chunk = code.co_code
    # Python 3.11+ co_code includes inline caches; the frozen state keeps
    # the raw stream as data.
    if len(chunk) & 1:
        chunk += b"\x00"
    out.extend(chunk)
    for const in code.co_consts:
        if isinstance(const, types.CodeType):
            out.extend(code_units(const))
    return bytes(out)


def main():
    if len(sys.argv) != 3:
        print("usage: freeze.py INPUT.py OUTPUT.litf", file=sys.stderr)
        return 2
    source = open(sys.argv[1], "rb").read()
    code = compile(source, sys.argv[1], "exec")
    units = code_units(code)
    n = (len(units) + 1) // 2
    if n == 0:
        print("freeze: empty program", file=sys.stderr)
        return 1
    state = [0] * n
    for i in range(n):
        lo = units[2 * i]
        hi = units[2 * i + 1] if 2 * i + 1 < len(units) else 0
        state[i] = lo | (hi << 8)
    src = [(i - 1 if i else 0) for i in range(n)]
    gain = [1] * n
    weight = [1] * n
    with open(sys.argv[2], "wb") as fh:
        fh.write(b"LITF")
        fh.write(struct.pack("<IIII", n, 1, 16, 0))
        fh.write(struct.pack("<%dQ" % n, *state))
        fh.write(struct.pack("<%dI" % n, *src))
        fh.write(struct.pack("<%dQ" % n, *gain))
        fh.write(struct.pack("<%dQ" % n, *weight))
    print("freeze: %s -> %s (%d slots, L=16)" %
          (sys.argv[1], sys.argv[2], n), file=sys.stderr)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
