"""LITMini -- the whole LIT machine in Python, for teaching.

This is the full core, not a crippled subset: the VF graph (src/gain/
weight), reconnect (effective on the next tick), the strict-less weighted
Hamming (only 1->0 counts), the L mask, the cluster broadcast, the
6-item lit-flat graph sequence F^2..F^64 composed at runtime, the
LOAD/WIRE/BROADCAST/VF_TRANSFER/HAMMING_REDUCE/HALT bytecode VM, and the
d=0 halt.  The C machine in lit/_lit.c is the product; this file is the
same math spelled out in Python so a human can read it in one sitting.

One tick is the three steps, in this order:

    snapshot  old[i] = V[i]
    F^64      next[i] = old[src[i]] * gain[i] & mask
    Hamming   d = sum weight[i] * popcount(old[i] & ~next[i] & mask)
    commit    V = next

The 6-item flat sequence is the local recurrence G_{i+1} = G_i o G_i:
F^2, F^4, F^8, F^16, F^32, F^64.  One tick applies the last item.

    m = LITMini([1, 2, 3, 4], L=8)
    m.ring()                    # slot i reads slot i-1
    r = m.run()
    print(r.state, r.distances, r.cycles, r.converged)

    python3 LITMini.py          # interactive: garbage in, descent out
"""
import struct

LIT_FLAT = 6            # 6 is the optimal operation; do not touch it.

LIT_BC_LOAD = 0x01
LIT_BC_WIRE = 0x02
LIT_BC_BROADCAST = 0x03
LIT_BC_VF_TRANSFER = 0x04
LIT_BC_HAMMING_REDUCE = 0x05
LIT_BC_HALT = 0x06


def _split_rows(data, clusters, n):
    if isinstance(data, (list, tuple)) and data and \
            isinstance(data[0], (list, tuple)):
        rows = [list(row) for row in data]
        nn = len(rows[0])
        if any(len(row) != nn for row in rows):
            raise ValueError("all rows must have the same length")
        return rows, len(rows), nn
    if n <= 0:
        n = len(data) // clusters if clusters else 0
    if n <= 0:
        raise ValueError("need data or a positive n")
    flat = list(data)
    if len(flat) < n * clusters:
        flat += [0] * (n * clusters - len(flat))
    rows = [flat[c * n:(c + 1) * n] for c in range(clusters)]
    return rows, clusters, n


class MiniResult:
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
        return ("MiniResult(distance=%d, cycles=%d, converged=%s, "
                "state=%r)" % (self.distance, self.cycles, self.converged,
                               self.state))


class MiniBytecodeResult:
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
        return [sum(row) for row in self.reductions]


class LITMini:
    """A set of independent clusters sharing one VF transition (Python).

    ``L`` is the symbol width in bits (1..64): one uint64 per symbol.
    The same F and the same strict-less Hamming run on every cluster.
    """

    def __init__(self, data, clusters=1, n=0, L=64):
        if not 1 <= L <= 64:
            raise ValueError("L must be in [1, 64]")
        rows, k, nn = _split_rows(data, clusters, n)
        self.k = k
        self.n = nn
        self.L = L
        self.mask = (1 << L) - 1 if L < 64 else (1 << 64) - 1
        self.V = [[v & self.mask for v in row] for row in rows]
        # Identity graph: src[i] = i, gain[i] = 1, weight[i] = 1.
        self.src = [[i for i in range(nn)] for _ in range(k)]
        self.gain = [[1] * nn for _ in range(k)]
        self.weight = [[1] * nn for _ in range(k)]
        self.prev = [list(row) for row in self.V]
        self.dist = [0] * k
        self._pending = False
        self._dirty = True
        self._flat_src = None
        self._flat_gain = None

    # -- the wiring ------------------------------------------------------

    @property
    def v(self):
        return [list(row) for row in self.V]

    def load(self, words):
        """Load one n-word window into every cluster; no tick."""
        if len(words) != self.n:
            raise ValueError("load needs exactly n words")
        for c in range(self.k):
            self.V[c] = [w & self.mask for w in words]

    def copy_v(self, words):
        """Copy cluster 0's committed V into a writable n-word buffer."""
        words[:] = list(self.V[0])

    def connect(self, slot, src, gain=1, weight=None, cluster=-1):
        if not 0 <= slot < self.n or not 0 <= src < self.n:
            raise ValueError("slot and src must be in [0, n)")
        c0 = 0 if cluster < 0 else cluster
        c1 = self.k if cluster < 0 else cluster + 1
        if not 0 <= c0 < c1 <= self.k:
            raise ValueError("cluster must be -1 (all) or a cluster index")
        for c in range(c0, c1):
            self.src[c][slot] = src
            self.gain[c][slot] = gain
            if weight is not None:
                self.weight[c][slot] = weight
        self._dirty = True

    def graph(self, src, gain, weight=None, cluster=-1):
        if len(src) != self.n or len(gain) != self.n:
            raise ValueError("src and gain must have length n")
        if weight is not None and len(weight) != self.n:
            raise ValueError("weight must have length n")
        c0 = 0 if cluster < 0 else cluster
        c1 = self.k if cluster < 0 else cluster + 1
        if not 0 <= c0 < c1 <= self.k:
            raise ValueError("cluster must be -1 (all) or a cluster index")
        for c in range(c0, c1):
            self.src[c] = [int(s) for s in src]
            self.gain[c] = [int(g) for g in gain]
            if weight is not None:
                self.weight[c] = [int(w) for w in weight]
        self._dirty = True

    def ring(self):
        """Wire every cluster as a ring: slot i reads slot i-1."""
        n = self.n
        for c in range(self.k):
            self.src[c] = [(i - 1) % n for i in range(n)]
            self.gain[c] = [1] * n
            self.weight[c] = [1] * n
        self._dirty = True

    # -- lit flat: F^2 .. F^64 by G_{i+1} = G_i o G_i --------------------

    @staticmethod
    def _compose(sf, gf, sg, gg):
        """(G o F): src'[i] = sg[sf[i]], gain'[i] = gg[sf[i]] * gf[i]."""
        n = len(sf)
        return ([sg[sf[i]] for i in range(n)],
                [gg[sf[i]] * gf[i] for i in range(n)])

    def _rebuild_flat(self):
        self._flat_src = []
        self._flat_gain = []
        for c in range(self.k):
            as_, ag_ = list(self.src[c]), list(self.gain[c])
            items_s, items_g = [], []
            for _ in range(LIT_FLAT):
                as_, ag_ = self._compose(as_, ag_, as_, ag_)
                items_s.append(as_)
                items_g.append(ag_)
            self._flat_src.append(items_s)
            self._flat_gain.append(items_g)
        self._dirty = False

    # -- the tick --------------------------------------------------------

    def _transfer(self):
        if self._dirty:
            self._rebuild_flat()
        last = LIT_FLAT - 1
        for c in range(self.k):
            old = self.V[c]
            src = self._flat_src[c][last]
            gain = self._flat_gain[c][last]
            self.prev[c] = old
            self.V[c] = [(old[src[i]] * gain[i]) & self.mask
                         for i in range(self.n)]
        self._pending = True

    def _reduce(self):
        if not self._pending:
            self.dist = [0] * self.k
            return list(self.dist)
        out = []
        for c in range(self.k):
            old = self.prev[c]
            new = self.V[c]
            w = self.weight[c]
            d = 0
            for i in range(self.n):
                d += w[i] * (old[i] & ~new[i] & self.mask).bit_count()
            self.dist[c] = d
            out.append(d)
        self._pending = False
        return out

    def step(self):
        """One tick (F^64 + strict-less Hamming); returns per-cluster d."""
        self._transfer()
        return self._reduce()

    def run(self, max_cycles=1024):
        """Tick until every cluster has d=0, or max_cycles."""
        cycles = 0
        while True:
            self.step()
            cycles += 1
            if all(d == 0 for d in self.dist) or cycles >= max_cycles:
                break
        converged = all(d == 0 for d in self.dist)
        return MiniResult(self.v, list(self.dist), cycles, converged)

    # -- the bytecode VM -------------------------------------------------

    def run_bytecode(self, code):
        rows = []
        ticks = 0
        halted = False
        broadcast = False
        pc = 0
        while pc < len(code):
            op = code[pc]
            pc += 1
            if op == LIT_BC_LOAD:
                slot, value = struct.unpack_from("<IQ", code, pc)
                pc += 12
                for c in range(self.k):
                    self.V[c][slot] = value & self.mask
            elif op == LIT_BC_WIRE:
                slot, src, gain, weight = struct.unpack_from("<IIQQ",
                                                             code, pc)
                pc += 24
                for c in range(self.k):
                    self.src[c][slot] = src
                    self.gain[c][slot] = gain
                    self.weight[c][slot] = weight
                self._dirty = True
            elif op == LIT_BC_BROADCAST:
                broadcast = True
            elif op == LIT_BC_VF_TRANSFER:
                self._transfer()
                ticks += 1
            elif op == LIT_BC_HAMMING_REDUCE:
                self._reduce()
                rows.append(list(self.dist))
            elif op == LIT_BC_HALT:
                halted = True
                break
            else:
                raise ValueError("unknown LIT opcode %r" % op)
        return MiniBytecodeResult(rows, ticks, halted, broadcast, self.v,
                                  list(self.dist))


# -- the assembler (same wire format as lit/__init__.py) ----------------

def load(slot, value):
    return struct.pack("<BIQ", LIT_BC_LOAD, slot, value)


def wire(slot, src, gain=1, weight=1):
    return struct.pack("<BIIQQ", LIT_BC_WIRE, slot, src, gain, weight)


def broadcast():
    return bytes((LIT_BC_BROADCAST,))


def vf_transfer():
    return bytes((LIT_BC_VF_TRANSFER,))


def hamming_reduce():
    return bytes((LIT_BC_HAMMING_REDUCE,))


def halt():
    return bytes((LIT_BC_HALT,))


def execute(code, data=None, clusters=1, n=0, L=64):
    if data is None:
        if n <= 0:
            raise ValueError("execute() needs data or n")
        data = [0] * (clusters * n)
    return LITMini(data, clusters=clusters, n=n, L=L).run_bytecode(code)


# -- the user port: garbage in, descent out ----------------------------

def _ints(text):
    out = []
    for tok in text.replace(",", " ").replace(";", " ").split():
        try:
            out.append(int(tok, 0))
        except ValueError:
            pass            # junk is ignored, never fatal
    return out


def _ask(prompt, default):
    try:
        answer = input(prompt)
    except EOFError:
        return default
    return answer if answer.strip() else default


def _clamp(value, lo, hi, default):
    try:
        value = int(value, 0)
    except (TypeError, ValueError):
        return default
    return max(lo, min(hi, value))

