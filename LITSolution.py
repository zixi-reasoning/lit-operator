"""LITSolution -- a LeetCode-style Solution class that calls the LIT machine.

LeetCode never asks for input/output code: it hands you a class and calls
its methods with the test cases.  That is exactly the shape LIT wants:
the class's fields are the machine's state, the method is a lookup, and
the machine does the work.

This file takes the three smallest LeetCode problems whose answer IS the
machine's native operation -- the strict-less Hamming popcount:

    191. Number of 1 Bits      hammingWeight(n)
    338. Counting Bits         countBits(n)
    231. Power of Two          isPowerOfTwo(n)

The state space is built once, in __init__: one cluster per 16-bit value,
V = [i], and the zero graph (src 0, gain 0).  One tick applies F^64, so
every bit of V turns 1 -> 0; the strict-less d of each cluster is
popcount(i).  The whole table is flattened in one tick, in parallel over
every cluster, and each method is a table lookup -- no I/O, no loops in
the submitted class.

    s = Solution()
    s.hammingWeight(11)      # 3
    s.countBits(5)           # [0, 1, 1, 2, 1, 2]
    s.isPowerOfTwo(16)       # True

    python3 LITSolution.py   # the local judge
"""
import time

import lit

LIMIT = 100000          # LeetCode 338's upper bound


class Solution:
    """The submitted class.  All state lives in __init__."""

    def __init__(self, limit=LIMIT):
        t0 = time.perf_counter_ns()
        # The state space: one cluster per value 0..limit, V = [i].
        self.limit = limit
        self._m = lit.litmachine([[i] for i in range(limit + 1)], L=64)
        # The zero graph: next = V[0] * 0, so every bit turns off.
        self._m.graph([0], [0])
        # One tick = F^64: d[i] = popcount(i) for every cluster.
        self.table = list(self._m.step())
        self.build_ms = (time.perf_counter_ns() - t0) / 1e6

    def _one(self, n):
        m = lit.litmachine([[n]], L=64)
        m.graph([0], [0])
        return m.step()[0]

    def hammingWeight(self, n: int) -> int:
        """191. Number of 1 Bits."""
        if 0 <= n <= self.limit:
            return self.table[n]
        return self._one(n)

    def countBits(self, n: int):
        """338. Counting Bits: the popcount of every 0..n."""
        return [self.hammingWeight(i) for i in range(n + 1)]

    def isPowerOfTwo(self, n: int) -> bool:
        """231. Power of Two: exactly one bit set."""
        return n > 0 and self.hammingWeight(n) == 1


def judge():
    """A tiny LeetCode judge: class in, answers out, no I/O code."""
    t0 = time.perf_counter_ns()
    s = Solution()
    init_ms = (time.perf_counter_ns() - t0) / 1e6
    print("Solution(): %d clusters, one tick, %.2f ms" % (s.limit + 1, init_ms))
    print("machine: %r" % (s._m,))
    print()

    cases = [
        ("hammingWeight", (11,), 3),
        ("hammingWeight", (128,), 1),
        ("hammingWeight", (0,), 0),
        ("isPowerOfTwo", (16,), True),
        ("isPowerOfTwo", (15,), False),
        ("countBits", (5,), [0, 1, 1, 2, 1, 2]),
        ("countBits", (16,), [0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3,
                              4, 1]),
    ]
    ok = 0
    for name, args, want in cases:
        got = getattr(s, name)(*args)
        good = got == want
        ok += good
        print("  %-16s %-18r -> %-18r %s"
              % (name, args, got, "OK" if good else "FAIL want %r" % (want,)))
    print("\n%d/%d passed" % (ok, len(cases)))

    # The teaching class agrees with the product machine.
    import LITMini
    m = LITMini.LITMini([[11]], L=64)
    m.graph([0], [0])
    assert m.step()[0] == s.hammingWeight(11)
    print("LITMini agrees on hammingWeight(11)")


if __name__ == "__main__":
    judge()
