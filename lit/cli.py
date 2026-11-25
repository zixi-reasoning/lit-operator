"""lit — the second idiot's command line: run anything through the machine.

    lit program.py            # compile to bytecode, one code unit per variable
    lit /usr/bin/htop         # an ELF is fed as raw bytes, not decoded
    lit program.py -t 4       # four machine ticks
    lit -                      # read the source from stdin

The first idiot is the CPU, which runs this process and the Linux kernel
under it.  LIT is the second idiot, and this command is its one dumb
door.  The machine does not execute Python semantics.  It takes the
compiled high-level bytecode or the raw program image, one symbol per
LIT variable, runs the same VF graph over 64-bit symbols broadcast to
every cluster, and reports the strict-less Hamming per tick plus the
final table.  ticks=0 (default) is the strict-less bound: <=17 for
bytecode, <=65 for a whole program; the machine halts at d=0.  ``lit
flat`` is the 6-item graph sequence F^2..F^64, the 64x apply.  Not
Apple-exclusive: any x86 Linux kernel plus this userland.
"""
import argparse
import sys

from ._operator import operator

__all__ = ["main"]


def _read(path):
    if path == "-":
        return sys.stdin.read(), "<stdin>"
    with open(path, "r", encoding="utf-8") as fh:
        return fh.read(), path


def _elf(path):
    try:
        with open(path, "rb") as fh:
            return fh.read(4) == b"\x7fELF"
    except OSError:
        return False


def main(argv=None):
    ap = argparse.ArgumentParser(
        prog="lit",
        description="LIT machine: any program in, machine table out.")
    ap.add_argument("path", help="Python source, ELF path, or - for stdin")
    ap.add_argument("-t", "--ticks", type=int, default=0,
                    help="machine ticks; 0 = strict-less bound "
                         "(<=17 bytecode, <=65 whole)")
    ap.add_argument("-n", "--show", type=int, default=16,
                    help="how many words of state to print (default 16)")
    args = ap.parse_args(argv)
    if args.ticks < 0:
        ap.error("ticks must be >= 0")

    if args.path != "-" and _elf(args.path):
        r = operator(args.path, ticks=args.ticks)
        print("lit: %s  ELF  L=%d  words=%d  ticks=%d  walked=%d  "
              "mappings=%d"
              % (args.path, r.L, r.total_words, r.ticks,
                 len(r.distances), len(r.mappings)))
        print("  distances[:%d]=%s" % (args.show, r.distances[:args.show]))
        print("  state[:%d]=%s" % (args.show, r.state[:args.show]))
        print("  sources=%s" % [m.path for m in r.mappings[:4]])
        return 0

    try:
        source, name = _read(args.path)
        code = compile(source, name, "exec")
    except (OSError, UnicodeError) as exc:
        print("lit: %s" % exc, file=sys.stderr)
        return 2
    except SyntaxError as exc:
        print("lit: %s" % exc, file=sys.stderr)
        return 2

    r = operator(code, ticks=args.ticks)
    print("lit: %s  L=%d  words=%d  ticks=%d  walked=%d"
          % (name, r.L, len(r.words), r.ticks, len(r.distances)))
    print("  opcodes[:%d]=%s" % (args.show, r.words[:args.show]))
    for t, d in enumerate(r.distances, 1):
        print("  tick %d: d=%d" % (t, d))
    print("  state[:%d]=%s" % (args.show, r.state[:args.show]))
    return 0
