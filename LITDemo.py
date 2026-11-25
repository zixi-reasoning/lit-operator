"""LITDemo.py -- the LIT optimizer idea, tested with the real machine.

LIT is a neutral optimizer, not a solver: it does not promise a solution,
only strict descent and halt.  FFN, RNN, Transformer are all just
programs; the optimizer does not inspect them.  The story behind this
demo is in story.md.

Disposable by design: delete it when the real work starts.

The corrected architecture (the inner loop is the product):

    inner   per batch: solve the residual program exactly, then ASSIGN.
            No backprop, no Adam, no gradient steps.
    outer   theta* -- a mathematical fixed point, NOT a generalization
            guarantee.  It is recorded as a diagnostic here and never
            gates the loop: "aha time" is not something a program can
            promise, so the solver does not require it.  A blind descent
            cannot promise a global fixed point in a high-dimensional
            energy space -- that is the no-free-lunch problem; global
            structure has to come from the architecture, not the operator.

What is real here:

  * The residual program itself goes through the one universal entry,
    lit.operator(): a real Python callable becomes 16-bit code units and
    runs on the machine (<=65 strict-less steps, 1024 lanes).  That is
    "feed the program to the machine", not hand-written numerics.
  * The assignment step is measured by the existing LIT machine:
    lit.litmachine packs the integer parameters as trit bits, two
    clusters run a copy graph, and the strict-less Hamming
    d = popcount(old & ~next) gives the exact residual of theta -> theta2.
  * Three different programs run through the same loop: a ternary XOR
    net, a two-moons classifier with a fixed random feature layer, and
    a toy next-token model (a one-token-context "GPT" at toy scale).

What is still the program's own arithmetic, not a native LIT kernel:

  * Each program's exact local solve (3^9 enumeration / batch least
    squares).  The machine's F is next[i] = V[src[i]] * gain[i] -- copy
    and multiply only, no comparator -- so it cannot yet evaluate the
    network or generate candidates.  The probe labels this boundary and
    does not sell reference timings as LIT performance.

Wall clock is the only judge: perf_counter_ns per phase.
"""
import dis
import itertools
import math
import random
import time

import lit

# The reference residual expression itself: 8 semantic state codes.
LEAN_RESIDUAL = compile("model.forward(x) - y", "<residual>", "eval")


# --- a tiny exact least-squares solver (normal equations) --------------

def lstsq(rows, targets):
    """Solve min ||A theta - b|| exactly; A is m x d, d small."""
    m = len(rows)
    d = len(rows[0])
    M = [[0.0] * d for _ in range(d)]
    v = [0.0] * d
    for k in range(m):
        row = rows[k]
        bk = targets[k]
        for i in range(d):
            ai = row[i]
            v[i] += ai * bk
            for j in range(i, d):
                M[i][j] += ai * row[j]
    for i in range(d):
        for j in range(i):
            M[i][j] = M[j][i]
    for i in range(d):
        p = max(range(i, d), key=lambda r: abs(M[r][i]))
        if abs(M[p][i]) < 1e-12:
            continue
        if p != i:
            M[i], M[p] = M[p], M[i]
            v[i], v[p] = v[p], v[i]
        piv = M[i][i]
        for j in range(i, d):
            M[i][j] /= piv
        v[i] /= piv
        for r in range(d):
            if r != i and M[r][i]:
                f = M[r][i]
                for j in range(i, d):
                    M[r][j] -= f * M[i][j]
                v[r] -= f * v[i]
    return v


# --- shared loop: run the residual program, solve locally, assign -----

def solve_and_assign(program, batches, epochs):
    """The product: exact local solve + assignment, no fixed-point gate."""
    out = []
    for epoch in range(1, epochs + 1):
        t = time.perf_counter_ns()
        for xs, ys in batches:
            program.load(program.solve(xs, ys))
        out.append((epoch, (time.perf_counter_ns() - t) / 1e6))
    return out


# --- program 1: ternary XOR, exact enumeration ------------------------

XOR_X = ((0, 0), (0, 1), (1, 0), (1, 1))
XOR_Y = (0, 1, 1, 0)


class XorProgram:
    n = 9

    def __init__(self):
        self.theta = [1] * self.n

    def load(self, theta):
        self.theta = list(theta)

    def forward(self, theta, x):
        w00, w01, w10, w11, b0, b1, v0, v1, c = theta
        h0 = x[0] * w00 + x[1] * w10 + b0 > 0
        h1 = x[0] * w01 + x[1] * w11 + b1 > 0
        return int(h0 * v0 + h1 * v1 + c > 0)

    def solve(self, xs, ys):
        best = best_d = None
        for cand in itertools.product((-1, 0, 1), repeat=self.n):
            d = sum(self.forward(cand, x) != y for x, y in zip(xs, ys))
            if best_d is None or d < best_d:
                best, best_d = cand, d
                if d == 0:
                    break
        return list(best)

    def residual(self, x, y):
        return self.forward(self.theta, x) - y

    def accuracy(self, xs, ys):
        return sum(self.forward(self.theta, x) == y for x, y in zip(xs, ys))


# --- program 2: two moons, fixed random features, exact readout -------

def two_moons(n, noise=0.10, seed=7):
    rng = random.Random(seed)
    xs, ys = [], []
    for i in range(n):
        t = math.pi * rng.random()
        if i % 2 == 0:
            x0, y0 = math.cos(t), math.sin(t)          # upper moon
        else:
            x0, y0 = 1.0 - math.cos(t), 0.5 - math.sin(t)  # lower moon
        xs.append((x0 + rng.gauss(0.0, noise), y0 + rng.gauss(0.0, noise)))
        ys.append(0 if i % 2 == 0 else 1)
    return xs, ys


class MoonProgram:
    """Fixed nonlinear hidden layer (random Fourier features); the
    trainable part is a linear readout, solved exactly per batch."""

    def __init__(self, m=32, seed=11):
        rng = random.Random(seed)
        self.w = [(rng.gauss(0.0, 1.5), rng.gauss(0.0, 1.5)) for _ in range(m)]
        self.b = [rng.uniform(-math.pi, math.pi) for _ in range(m)]
        self.n = m + 1
        self.theta = [0.0] * self.n

    def features(self, x):
        out = [1.0]
        for (w0, w1), b in zip(self.w, self.b):
            out.append(math.cos(w0 * x[0] + w1 * x[1] + b))
        return out

    def load(self, theta):
        self.theta = list(theta)

    def solve(self, xs, ys):
        rows = [self.features(x) for x in xs]
        return lstsq(rows, [-1.0 if y == 0 else 1.0 for y in ys])

    def residual(self, x, y):
        z = sum(a * b for a, b in zip(self.features(x), self.theta))
        return z - (-1.0 if y == 0 else 1.0)

    def accuracy(self, xs, ys):
        hit = 0
        for x, y in zip(xs, ys):
            z = sum(a * b for a, b in zip(self.features(x), self.theta))
            hit += (1 if z > 0 else 0) == y
        return hit


# --- program 3: toy one-token "GPT", exact one-hot readout ------------

class TinyLM:
    """Vocabulary of four tokens; predict the next token from the
    previous one.  One-token context, linear readout, exact solve."""

    vocab = 4
    n = 4 * (vocab + 1)          # readout: 4 classes x 5 features

    def __init__(self, seq):
        self.seq = seq
        self.theta = [0.0] * self.n

    def features(self, token):
        row = [0.0] * (self.vocab + 1)
        row[0] = 1.0
        row[1 + token] = 1.0
        return row

    def load(self, theta):
        self.theta = list(theta)

    def solve(self, xs, ys):
        rows = [self.features(x) for x in xs]
        theta = []
        for cls in range(self.vocab):
            targets = [1.0 if y == cls else -1.0 for y in ys]
            theta += lstsq(rows, targets)
        return theta

    def predict(self, token):
        f = self.features(token)
        scores = [sum(f[i] * self.theta[c * (self.vocab + 1) + i]
                      for i in range(self.vocab + 1))
                  for c in range(self.vocab)]
        return max(range(self.vocab), key=lambda c: scores[c])

    def accuracy(self):
        pairs = list(zip(self.seq, self.seq[1:] + self.seq[:1]))
        return sum(self.predict(a) == b for a, b in pairs)


# --- the LIT machine on the assignment step ---------------------------

TRIT_CODE = {-1: 0b10, 0: 0b00, 1: 0b01}


def pack(theta):
    bits = []
    for t in theta:
        code = TRIT_CODE[t]
        bits.append(code & 1)
        bits.append((code >> 1) & 1)
    return bits


def machine_residual(theta, theta2):
    """Strict-less Hamming of theta -> theta2 on the real machine.

    Cluster 0: popcount(theta2 & ~theta); cluster 1: the opposite.
    Sum == 0 iff the two integer parameter arrays are identical.
    """
    a, b = pack(theta2), pack(theta)
    half = len(a)
    m = lit.litmachine([a + b, b + a], L=1)
    m.graph([half + i for i in range(half)] * 2, [1] * (2 * half))
    dists = m.step()           # one tick = F^64; the copy graph is idempotent
    return dists, sum(dists)


def run_program_on_machine(program, xs, ys):
    """Feed the residual program itself to lit.operator (the one door)."""
    def residual():
        return [program.residual(x, y) for x, y in zip(xs, ys)]
    return lit.operator(residual)


# --- main --------------------------------------------------------------

def main():
    wall0 = time.perf_counter_ns()
    print("LIT optimizer probe: inner solve + assign; theta* is only a diagnostic")
    print("no backprop, no Adam, no autograd")
    print()

    # 1. XOR: derive, assign, then observe the parameter move.
    prog = XorProgram()
    before = list(prog.theta)
    for epoch, ms in solve_and_assign(prog, [(XOR_X, XOR_Y)], epochs=2):
        pass
    dists, residual = machine_residual(before, prog.theta)
    r = run_program_on_machine(prog, XOR_X, XOR_Y)
    print("[xor]     clean=%d/4  theta*=%r" % (prog.accuracy(XOR_X, XOR_Y),
                                               prog.theta))
    print("          machine d(theta -> theta*) = %r  R = %d"
          % (dists, residual))
    print("          lit.operator(residual): words=%d L=%d ticks=%d d=%r"
          % (len(r.words), r.L, r.ticks, r.distances[:4]))

    # 2. Two moons: a classification set, exact readout per batch.
    tr_x, tr_y = two_moons(200, seed=7)
    te_x, te_y = two_moons(200, seed=13)
    prog = MoonProgram()
    batches = [(tr_x[i:i + 40], tr_y[i:i + 40]) for i in range(0, 200, 40)]
    t = time.perf_counter_ns()
    for epoch, ms in solve_and_assign(prog, batches, epochs=2):
        print("[moons]   epoch %d: train=%d/200 test=%d/200  %.1f ms"
              % (epoch, prog.accuracy(tr_x, tr_y),
                 prog.accuracy(te_x, te_y), ms))
    moon_ms = (time.perf_counter_ns() - t) / 1e6
    r = run_program_on_machine(prog, tr_x[:8], tr_y[:8])
    print("          lit.operator(residual): words=%d ticks=%d d=%r"
          % (len(r.words), r.ticks, r.distances[:4]))

    # 3. Toy "GPT": next token from the previous token, exact readout.
    seq = [(i * 3) % 4 for i in range(40)]
    prog = TinyLM(seq)
    batches = [(list(seq[i:i + 8]), [seq[(j + 1) % 40] for j in range(i, i + 8)])
               for i in range(0, 40, 8)]
    for epoch, ms in solve_and_assign(prog, batches, epochs=2):
        print("[lm]      epoch %d: next-token accuracy=%d/40  %.1f ms"
              % (epoch, prog.accuracy(), ms))

    # The lean residual: Python emits 8 state codes; the machine grinds them.
    semantic = len(list(dis.get_instructions(LEAN_RESIDUAL)))
    raw = len(LEAN_RESIDUAL.co_code) // 2
    r = lit.operator(LEAN_RESIDUAL)
    print()
    print("[resid]   semantic state codes=%d  raw 16-bit variables=%d"
          % (semantic, raw))
    print("          lit.operator(code): words=%d L=%d ticks=%d d=%r"
          % (len(r.words), r.L, r.ticks, r.distances[:4]))

    # Binary classification on top: two more semantic codes, same machine.
    classify = compile("(model.forward(x) - y) > 0", "<classify>", "eval")
    c_sem = len(list(dis.get_instructions(classify)))
    c_raw = len(classify.co_code) // 2
    rc = lit.operator(classify)
    print("          classify (> 0): semantic=%d raw=%d words=%d ticks=%d "
          "d=%r" % (c_sem, c_raw, len(rc.words), rc.ticks,
                    rc.distances[:4]))

    # Occam / Kolmogorov view: the state-code count is the description
    # length.  Same residual math, three descriptions; the dumb machine
    # runs all of them, but the short one is the one that is "smart".
    wrapped = compile("[model.forward(x) - y for x, y in zip(xs, ys)]",
                      "<wrapped>", "eval")
    w_sem = len(list(dis.get_instructions(wrapped)))
    w_raw = len(wrapped.co_code) // 2
    print("          occam: residual=8/21, classify=%d/%d, comprehension="
          "%d/%d (same math, longer description)"
          % (c_sem, c_raw, w_sem, w_raw))

    print()
    print("theta* is a mathematical fixed point, not a generalization")
    print("guarantee: the loop never waited for it; every assignment was the")
    print("program's exact local solve.  The numeric solve is the program's")
    print("own arithmetic; the machine runs the residual program and measures")
    print("integer-lattice assignments (above).")
    print("wall clock: %.1f ms (moons loop %.1f ms)"
          % ((time.perf_counter_ns() - wall0) / 1e6, moon_ms))


if __name__ == "__main__":
    main()
