#!/usr/bin/env python3
"""LIT Machine — one run shows the three pieces.

    VF struct   : V and the wiring (src/gain/weight) live together
    VF reconnect: writing src/gain is used by the *next* tick
    Hamming     : d = sum_i weight[i] * popcount(old[i] & ~next[i])

Run:  python3 demo.py
"""
import os
import subprocess
import sys
import time

import lit


def show(tag, m, d=None):
    print("  %-22s V=%s" % (tag, m.v))
    if d is not None:
        print("  %-22s d=%s" % ("", d))


def rule(n):
    print("\n" + "=" * 66)
    print("n=%d" % n)
    print("=" * 66)


print("LIT Machine")
print("tick = snapshot -> F -> hamming -> commit")
print("F[i]: next[i] = old[src[i]] * gain[i]")
print("d    : sum_i weight[i] * popcount(old[i] & ~next[i])   # strict less")

# ---------------------------------------------------------------------
# 1. identity: no rewiring, d = 0 after one tick
# ---------------------------------------------------------------------
rule(4)
m = lit.litmachine([1, 2, 3, 4])
r = m.run(max_cycles=1)
show("identity run", m, r.distances)
assert r.distances == [0] and r.converged and r.cycles == 1
print("  identity: d=0, converged.")

# ---------------------------------------------------------------------
# 2. collapse: every slot reads slot 0 with gain 0 -> V'=0 everywhere
#    One tick collapses the state; the tick after that has d=0.
# ---------------------------------------------------------------------
print("\ncollapse: connect(i, 0, 0) for all i")
m = lit.litmachine([1, 2, 3, 4])
for i in range(4):
    m.connect(i, 0, 0)
d1 = m.step()
show("after tick 1", m, d1)
# d = popcount(1)+popcount(2)+popcount(3)+popcount(4) = 1+1+2+1
assert d1 == [5] and m.v == [[0, 0, 0, 0]]
d2 = m.step()
show("after tick 2", m, d2)
assert d2 == [0]
print("  one-step collapse: state -> 0 in one tick, d=0 on the next.")

# ---------------------------------------------------------------------
# 3. reconnect: a ring, then rewire to the collapse graph.
#    The tick right after connect() already uses the new wiring.
# ---------------------------------------------------------------------
print("\nreconnect: ring first, then connect(i, 0, 0)")
m = lit.litmachine([1, 0, 0, 0])
m.graph([3, 0, 1, 2], [1, 1, 1, 1])
show("ring start", m)
d = m.step()
show("ring tick 1", m, d)
assert d == [1] and m.v == [[0, 1, 0, 0]]
d = m.step()
show("ring tick 2", m, d)
assert d == [1] and m.v == [[0, 0, 1, 0]]
for i in range(4):
    m.connect(i, 0, 0)
show("rewired, not ticked", m)          # connect must not commit by itself
assert m.v == [[0, 0, 1, 0]]
d = m.step()
show("tick after reconnect", m, d)      # new wiring, next tick
assert d == [1] and m.v == [[0, 0, 0, 0]]
d = m.step()
show("tick after that", m, d)
assert d == [0]
print("  reconnect is state, used on the next tick; connect() alone commits nothing.")

# ---------------------------------------------------------------------
# 4. strict-less weighted Hamming: same ring, weight 3 on every slot
# ---------------------------------------------------------------------
print("\nstrict-less weighted hamming: ring with weight=3")
m = lit.litmachine([1, 0, 0, 0])
m.graph([3, 0, 1, 2], [1, 1, 1, 1], [3, 3, 3, 3])
d = m.step()
show("ring tick 1", m, d)
# one bit turns off, 3 * popcount(1) = 3
assert d == [3]
print("  d = 3: strict-less weighted Hamming: only the bit that turned off.")

# ---------------------------------------------------------------------
# 5. broadcast: four clusters, one operation, independent states
# ---------------------------------------------------------------------
print("\nbroadcast: 4 clusters, same ring graph")
rows = [[1, 0, 0, 0],
        [0, 1, 0, 0],
        [0, 0, 1, 0],
        [0, 0, 0, 1]]
m = lit.litmachine(rows)
m.graph([3, 0, 1, 2], [1, 1, 1, 1])
print("  clusters=%d n=%d" % (m.clusters, m.n))
r = m.run(max_cycles=3)
for c, (row, d) in enumerate(zip(r.state, r.distances)):
    print("  cluster %d: V=%s d=%d" % (c, row, d))
assert r.distances == [1, 1, 1, 1]       # ring: d stays 1, never converges
assert not r.converged and r.cycles == 3
print("  one F applied to all clusters; each cluster keeps its own state.")

# ---------------------------------------------------------------------
# 6. 32 slots, the product shape
# ---------------------------------------------------------------------
print("\n32 slots: one-hot ring")
m = lit.litmachine([1] + [0] * 31)
m.graph([(i - 1) % 32 for i in range(32)], [1] * 32)
d = m.step()
print("  V[0:6]=%s ... d=%s" % (m.v[0][:6], d))
assert d == [1]
r = m.run(max_cycles=5)
print("  after 5 more: d=%s converged=%s" % (r.distances, r.converged))
assert r.distances == [1] and not r.converged

# ---------------------------------------------------------------------
# 7. bytecode: the big calculator eats bytes and spits out d
#    LOAD -> BROADCAST -> VF_TRANSFER -> HAMMING_REDUCE -> HALT
# ---------------------------------------------------------------------
print("\nbytecode: one program, four reductions")
program = b"".join([
    lit.load(0, 1), lit.load(1, 0), lit.load(2, 0), lit.load(3, 0),
    lit.wire(0, 3), lit.wire(1, 0), lit.wire(2, 1), lit.wire(3, 2),
    lit.broadcast(),
    lit.vf_transfer(), lit.hamming_reduce(),        # ring tick 1: d=1
    lit.vf_transfer(), lit.hamming_reduce(),        # ring tick 2: d=1
    lit.wire(0, 0, 0), lit.wire(1, 0, 0),           # reconnect to collapse
    lit.wire(2, 0, 0), lit.wire(3, 0, 0),
    lit.vf_transfer(), lit.hamming_reduce(),        # d=1
    lit.vf_transfer(), lit.hamming_reduce(),        # d=0
    lit.halt(),
])
r = lit.execute(program, n=4)
print("  ticks=%d halted=%s broadcast=%s" %
      (r.ticks, r.halted, r.broadcast))
print("  trajectory=%s" % (r.trajectory,))
print("  final V=%s" % (r.state,))
assert r.trajectory == [1, 1, 1, 0]
assert r.state == [[0, 0, 0, 0]] and r.halted and r.broadcast
print("  bytes in, d out: the .so loop is the whole machine.")

# ---------------------------------------------------------------------
# 8. lit operator: opcode in, machine table out.  No classifier.
#    One 16-bit code unit is one LIT variable; the same stream is
#    broadcast to 1024 lanes.
# ---------------------------------------------------------------------
print("\nlit operator: opcode in, machine out (L=16, 1024 lanes)")
fn = lambda x: x * 6
r = lit.operator(fn)
print("  opcodes: %s ..." % (r.words[:8],))
print("  L=%d n=%d state[:8]=%s d=%s"
      % (r.L, len(r.state), r.state[:8], r.distances))
assert r.L == 16 and len(r.state) == len(r.words)
assert len(r.words) == len(fn.__code__.co_code) // 2
assert all(0 <= w < (1 << 16) for w in r.words)

# the same bytes through every entry: callable, code object, raw bytes
assert lit.operator(fn.__code__).state == r.state
assert lit.operator(fn.__code__.co_code).state == r.state
print("  callable / code object / bytes -> the same table.")
print("  no supported subset, no fallback, no arguments: just F + strict-less Hamming.")

# ---------------------------------------------------------------------
# 9. whole program: the program's own mappings feed the operator.
#    No guest instruction logic.  ELF PT_LOAD segments, or a live
#    process's readable mappings, are shattered into 64-bit LIT
#    variables and eaten in windows; mapping + clock records stay.
# ---------------------------------------------------------------------
print("\nwhole program: mappings -> LIT variables (L=64)")
r = lit.operator(sys.executable)
print("  %s: %d words, %d mappings, d=%s"
      % (r.source, len(r.words), len(r.mappings), r.distances))
assert r.L == 64 and len(r.mappings) >= 4 and len(r.words) > 0
assert any(m.kind == "elf" for m in r.mappings)
assert any(m.kind == "clock" for m in r.mappings)

env = dict(os.environ, LC_ALL="C")     # a small live test system
ps = [subprocess.Popen(
    [sys.executable, "-c", "import time; time.sleep(30)"], env=env)
    for _ in range(2)]
try:
    time.sleep(0.2)
    rs = [lit.operator(p.pid) for p in ps]
    for p, x in zip(ps, rs):
        print("  pid %d: %d words, %d mappings, %d windows"
              % (p.pid, len(x.words), len(x.mappings), len(x.distances)))
        assert x.L == 64 and x.mappings and len(x.words) > 0
        assert any(m.kind == "clock" for m in x.mappings)
    assert list(rs[0].state) != list(rs[1].state)
    assert all(p.poll() is None for p in ps)
    print("  two live systems isolated: separate machines, separate state.")
finally:
    for p in ps:
        p.terminate()
    for p in ps:
        p.wait()

print("\nALL ASSERTIONS PASSED")
