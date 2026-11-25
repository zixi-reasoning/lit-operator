"""lit operator: the second idiot's one universal entry.

Two idiots run every program.  The first idiot is the CPU; it drives the
Linux kernel (the first operator layer) to execute LIT's low-level
bytecode.  The second idiot is LIT, and this is its one dumb door: a
callable, code object, raw bytes, an ELF path, or a live PID all enter
here and come out as one VF machine run over 64-bit symbols.

Python's high-level bytecode: Python can turn a whole callable, code or
bytes object into code units, and QEMU's instantiated 16-bit code units
are the same feed.  A 16-bit code unit is one LIT variable; the same VF
graph runs over every variable and is broadcast over LANES clusters.
There is no classifier, no supported subset, no fallback, and no width
decision; the machine halts by strict-less d=0 within the lattice bound
(at most 65 steps; 17 for a 16-bit code-unit variable).

Whole program: an ELF path or a live PID is read as raw mappings, without
any guest instruction logic.  The bytes are shattered into 64-bit LIT
variables and fed to one isolated machine; the mapping/clock records stay
on the result.

``lit flat`` is the 6-item graph sequence F^2..F^64, the 64x apply: the
high-level program collapses into one apply.  Not Apple-exclusive: any
x86 Linux kernel (upstream stable/master, or KERNEL_SRC) plus this
userland; the operation level is Apple (KISS, one dumb interface), not
the hardware.

    r = lit.operator(lambda x: x * 6)   # Python bytecode
    r = lit.operator("/bin/true")       # ELF PT_LOAD image
    r = lit.operator(pid)               # live process mappings + clock
    r.words, r.state, r.distances, r.mappings
"""
import os

from .ingest import IngestResult, L, ingest
from .program import program

__all__ = ["operator", "OperatorResult", "L"]

LANES = 1024  # the Python-bytecode broadcast: same F over 1024 clusters


def operator(obj, ticks=0):
    """Callable/code/bytes, ELF path, or live PID -> LIT machine result.

    ``ticks=0`` is the strict-less bound: the machine walks at most L+1
    steps (17 for a 16-bit bytecode variable, 65 for a whole 64-bit
    program) and halts at d=0.  A positive value caps it.  No per-program
    interface: ``lit /usr/bin/htop`` is the same entry as a lambda.
    """
    if isinstance(obj, int) and not isinstance(obj, bool):
        return program(obj, ticks=ticks or 65)
    if isinstance(obj, (str, os.PathLike)):
        return program(os.fspath(obj), ticks=ticks or 65)
    return ingest(obj, ticks=ticks or 17, clusters=LANES)


OperatorResult = IngestResult
