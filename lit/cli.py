"""lit — run a Python file through the LIT machine.

    lit program.py            # compile to bytecode, one opcode per variable
    lit program.py -t 4       # four machine ticks
    lit -                      # read the source from stdin

The machine does not execute Python semantics.  It takes the compiled
bytecode, one 16-bit code unit per LIT variable, broadcasts the same
stream to 1024 lanes, runs the shift graph, and reports the exact
strict-less Hamming per tick plus the final table.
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


def main(argv=None):
    ap = argparse.ArgumentParser(
        prog="lit",
        description="LIT machine: Python bytecode in, machine table out.")
    ap.add_argument("path", help="Python source file, or - for stdin")
    ap.add_argument("-t", "--ticks", type=int, default=1,
                    help="machine ticks (default 1)")
    ap.add_argument("-n", "--show", type=int, default=16,
                    help="how many words of state to print (default 16)")
    args = ap.parse_args(argv)
    if args.ticks < 0:
        ap.error("ticks must be >= 0")

    source, name = _read(args.path)
    try:
        code = compile(source, name, "exec")
    except SyntaxError as exc:
        print("lit: %s" % exc, file=sys.stderr)
        return 2

    r = operator(code, ticks=args.ticks)
    print("lit: %s  L=%d  words=%d  ticks=%d"
          % (name, r.L, len(r.words), r.ticks))
    print("  opcodes[:%d]=%s" % (args.show, r.words[:args.show]))
    for t, d in enumerate(r.distances, 1):
        print("  tick %d: d=%d" % (t, d))
    print("  state[:%d]=%s" % (args.show, r.state[:args.show]))
    return 0
