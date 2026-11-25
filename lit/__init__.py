"""LIT Machine: the second idiot, a Python-facing compute backend.

Two idiots run every program.  The first idiot is the classic modern CPU:
64-bit instructions, 32-bit immediate fields, every operating system on
top of it.  It drives the Linux kernel (the first operator layer) to
execute LIT's low-level bytecode.  The second idiot is LIT, this package
and the C extension behind it: it eats the high-level bytecode that
Python compiles -- a whole callable, code object or bytes object, an
ELF, a live PID, even QEMU's 16-bit code units -- and runs it within the
strict-less lattice bound (at most 65 steps; 17 for a 16-bit code-unit
variable) over 64-bit symbols, broadcasting the same F over parallel
clusters.  The only userland above the kernel is /init + /lit (the
second idiot), with QEMU as the guest's machine.

``lit flat`` is the 6-item graph sequence F^2, F^4, F^8, F^16, F^32,
F^64: the 64x apply that collapses a high-level program into one apply.
None of this is Apple-exclusive; any x86 Linux kernel (upstream
stable/master, or KERNEL_SRC) plus the LIT userland will do.  The stub
is the two-idiots assembler: pull upstream Linux, assemble the two
idiots, build the ISO and the P1/P2/P3 system disk, and burn it to a
USB; the two idiots then spread to any x86 machine that boots it.

One tick is

    snapshot  old[i] = V[i]
    F         next[i] = old[src[i]] * gain[i]
    Hamming   d[i] = sum_i weight[i] * popcount(old[i] & ~next[i])  # strict less
    commit    V[i] = next[i]

The graph (src/gain/weight) lives next to V.  ``connect`` rewires; the
new wiring is used by the next tick.  A machine may own several
independent clusters; the same operation is applied to all of them.

    import lit

    m = lit.litmachine([1, 2, 3, 4])
    for i in range(m.n):
        m.connect(i, 0, 0)          # every slot reads slot 0, gain 0
    r = m.run()
    print(r.state, r.distance, r.cycles, r.converged)
"""
import struct as _struct

from ._lit import Machine as _Machine
from ._lit import (LOAD, WIRE, BROADCAST, VF_TRANSFER, HAMMING_REDUCE, HALT)

__all__ = [
    "litmachine", "LitMachine", "LitResult", "execute", "BytecodeResult",
    "load", "wire", "broadcast", "vf_transfer", "hamming_reduce", "halt",
    "LOAD", "WIRE", "BROADCAST", "VF_TRANSFER", "HAMMING_REDUCE", "HALT",
    "L",
]

# --- LIT bytecode assembler -------------------------------------------
#
#   LOAD            slot:u32 value:u64
#   WIRE            slot:u32 src:u32 gain:u64 weight:u64
#   BROADCAST       (marker: the same F goes to every cluster)
#   VF_TRANSFER     one snapshot/F/commit, no distance
#   HAMMING_REDUCE  d over the last transfer
#   HALT            stop and return
#
# All operands are little-endian.

def load(slot, value):
    return _struct.pack("<BIQ", LOAD, slot, value)


def wire(slot, src, gain=1, weight=1):
    return _struct.pack("<BIIQQ", WIRE, slot, src, gain, weight)


def broadcast():
    return bytes((BROADCAST,))


def vf_transfer():
    return bytes((VF_TRANSFER,))


def hamming_reduce():
    return bytes((HAMMING_REDUCE,))


def halt():
    return bytes((HALT,))


class LitResult:
    """What run() returns: final state, per-cluster d, cycles, verdict."""

    __slots__ = ("state", "distances", "cycles", "converged")

    def __init__(self, state, distances, cycles, converged):
        self.state = state
        self.distances = distances
        self.cycles = cycles
        self.converged = converged

    @property
    def distance(self):
        return sum(self.distances)

    def __repr__(self):
        return ("LitResult(distance=%d, cycles=%d, converged=%s, state=%r)"
                % (self.distance, self.cycles, self.converged, self.state))


def _split_rows(data):
    """A list of lists is k clusters of n slots; return flat data + k + n."""
    if isinstance(data, (list, tuple)) and data and \
            isinstance(data[0], (list, tuple)):
        rows = [list(row) for row in data]
        n = len(rows[0])
        if any(len(row) != n for row in rows):
            raise ValueError("all rows must have the same length")
        return [x for row in rows for x in row], len(rows), n
    return data, None, None


class LitMachine:
    """A set of independent clusters sharing one VF transition.

    ``L`` is the symbol width in bits (1..64): one uint64 per symbol.
    The same VF graph and strict-less Hamming run on every cluster.
    """

    def __init__(self, data, clusters=1, n=0, L=64):
        if L < 1 or L > 64:
            raise ValueError("L must be in [1, 64]")
        flat, k, nn = _split_rows(data)
        if k is not None:
            self._m = _Machine(flat, clusters=k, n=nn, L=L)
        else:
            self._m = _Machine(data, clusters=clusters, n=n, L=L)

    @property
    def n(self):
        return self._m.n

    @property
    def clusters(self):
        return self._m.clusters

    @property
    def L(self):
        return self._m.L

    @property
    def v(self):
        return self._m.v

    @property
    def _v0(self):
        """Cluster 0's state: the broadcast row every cluster shares."""
        return self._m.v0

    def _load(self, words):
        """Load one n-word window into every cluster; no tick."""
        return self._m.load(words)

    def _ring(self):
        """Wire the whole cluster as a ring: slot i reads slot i-1."""
        return self._m.ring()

    def _copy_v(self, words):
        """Copy cluster 0's V into a writable n-word buffer."""
        return self._m.copy_v(words)

    @property
    def distances(self):
        return self._m.distances

    def connect(self, slot, src, gain=1, weight=None, cluster=-1):
        """Rewire one slot; effective on the next tick."""
        return self._m.connect(slot, src, gain, weight, cluster)

    def graph(self, src, gain, weight=None, cluster=-1):
        """Rewrite a whole cluster's wiring (or every cluster)."""
        return self._m.graph(src, gain, weight, cluster)

    def step(self):
        """One tick; returns the strict-less weighted Hamming distance."""
        return self._m.step()

    def run(self, max_cycles=1024):
        """Tick until d=0 (the natural-number halt) or max_cycles.

        ``cycles`` is the natural stopping index N when ``converged``.
        There is no <= threshold: only d=0 halts.
        """
        dists, cycles, converged = self._m.run(max_cycles)
        return LitResult(self._m.v, dists, cycles, converged)

    def run_bytecode(self, code):
        """Execute a LIT bytecode program on this machine."""
        reds, ticks, halted, broadcast, dists = self._m.run_bytecode(code)
        return BytecodeResult(reds, ticks, halted, broadcast, self._m.v,
                              dists)


def litmachine(data, clusters=1, n=0, L=64):
    """Entry point: lit.litmachine(array)."""
    return LitMachine(data, clusters=clusters, n=n, L=L)


class BytecodeResult:
    """Result of run_bytecode(): per-reduction d, ticks, final state."""

    __slots__ = ("reductions", "ticks", "halted", "broadcast", "state",
                 "distances")

    def __init__(self, reductions, ticks, halted, broadcast, state,
                 distances):
        self.reductions = reductions
        self.ticks = ticks
        self.halted = halted
        self.broadcast = broadcast
        self.state = state
        self.distances = distances

    @property
    def trajectory(self):
        """Total d of each HAMMING_REDUCE, in program order."""
        return [sum(row) for row in self.reductions]

    def __repr__(self):
        return ("BytecodeResult(trajectory=%r, ticks=%d, halted=%s, "
                "state=%r)" % (self.trajectory, self.ticks, self.halted,
                               self.state))


def execute(code, data=None, clusters=1, n=0, L=64):
    """Feed LIT bytecode to a fresh machine and return its result.

    Either pass an initial state (``data``) or the slot count ``n``; the
    program's LOAD instructions can fill the state itself.  ``L`` is the
    symbol width used by the machine's F and strict-less Hamming.
    """
    if data is None:
        if n <= 0:
            raise ValueError("execute() needs data or n")
        data = [0] * (clusters * n)
    return LitMachine(data, clusters=clusters, n=n, L=L).run_bytecode(code)


# The front ends live at the end: they import the assembler and execute()
# above, and lit.operator is the function, not a submodule.
from .ingest import IngestResult, L, codewords, ingest  # noqa: E402
from ._operator import OperatorResult, operator  # noqa: E402

__all__ += ["operator", "OperatorResult",
            "ingest", "codewords", "IngestResult"]
