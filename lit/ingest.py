"""Feed Python's high-level bytecode straight into the second idiot.

The first idiot is the CPU; the second idiot is LIT, and it only knows
the high-level bytecode that Python compiles.  A whole callable, code
object or bytes object is one feed, and QEMU's instantiated 16-bit code
units are the same feed.  CPython bytecode is a stream of fixed-width
16-bit code units (opcode + oparg; the 3.11+ inline caches are 2-byte
units too).  One code unit is one LIT variable: no packing, no width
choice, no classifier.

    import lit
    r = lit.ingest(lambda x: x * 6)
    r.words       # the 16-bit code units
    r.state       # the machine's final table
    r.distances   # per-tick strict-less Hamming, 16 bits per variable

The stream is wired as a shift graph: variable i reads variable i-1 with
gain 1.  One tick computes the strict-less popcount (bits that turn off)
over adjacent-code-unit differences; the machine's own F and reduction do
it.  One tick is the 64x apply of ``lit flat`` (the 6-item graph sequence
F^2..F^64).  The 16-bit symbol gives the <=17 strict-less halt bound; the
same F is broadcast over every cluster (the operator entry uses 1024
lanes).
"""
import types

from . import LitMachine

__all__ = ["ingest", "codewords", "IngestResult", "L"]

L = 16   # one CPython code unit: the operator's symbol width
CU = 2   # code unit size in bytes


class IngestResult:
    __slots__ = ("words", "state", "distances", "ticks", "L", "mappings",
                 "source", "total_words")

    def __init__(self, words, state, distances, ticks, L=L, mappings=(),
                 source=None, total_words=None):
        self.words = words
        self.state = state
        self.distances = distances
        self.ticks = ticks
        self.L = L
        self.mappings = mappings
        self.source = source
        self.total_words = len(words) if total_words is None else total_words

    @property
    def first_d(self):
        """The first tick's exact strict-less Hamming d (delta0)."""
        return self.distances[0] if self.distances else 0

    @property
    def last_d(self):
        """The last computed strict-less Hamming d."""
        return self.distances[-1] if self.distances else 0

    def __repr__(self):
        ds = self.distances
        if len(ds) > 8:
            ds = "%d values, first=%r last=%r" % (len(ds), ds[0], ds[-1])
        else:
            ds = repr(ds)
        return ("IngestResult(L=%d, words=%d, mappings=%d, distances=%s)"
                % (self.L, self.total_words, len(self.mappings), ds))


def _code_bytes(obj):
    if isinstance(obj, types.CodeType):
        return obj.co_code
    if callable(obj):
        return obj.__code__.co_code
    if isinstance(obj, (bytes, bytearray, memoryview)):
        return bytes(obj)
    raise TypeError("ingest needs a code object, a callable, or bytes")


def codewords(obj):
    """Split the bytecode into 16-bit code units (little-endian)."""
    code = _code_bytes(obj)
    if len(code) % CU:
        code += b"\x00"          # complete the last code unit
    return [int.from_bytes(code[i:i + CU], "little")
            for i in range(0, len(code), CU)]


def ingest(obj, ticks=1, clusters=1):
    """Turn Python bytecode into a LIT machine run."""
    if clusters <= 0:
        raise ValueError("clusters must be positive")
    words = codewords(obj)
    n = len(words)
    if n == 0:
        raise ValueError("empty bytecode")
    m = LitMachine(words * clusters, n=n, L=L, clusters=clusters)
    m.graph([0] + list(range(n - 1)), [1] * n)
    distances = []
    for _ in range(ticks):
        d = m.step()[0]
        distances.append(d)
        if d == 0:                 # the natural halt; <= L+1 ticks
            break
    return IngestResult(words, m._v0, distances, ticks, L=L)
