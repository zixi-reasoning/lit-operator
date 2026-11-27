# The Two Idiots

*A story about Lit, the algebraic processor, and the dumb machine that
runs programs and descends.*

The name is Lit — a theorem written in a mathematics textbook, not a
product of Linux. Linux is only the substrate it runs on.

---

## 1. The first idiot

The first idiot is the classic modern CPU.

It executes the low-level bytecode: 64-bit instructions, 32-bit immediate
fields, everything reduced to 64-bit adds and subtracts. Every operating
system runs on it. Python has to compile its programs down to this idiot
first, which is exactly why Python is slow at seconds scale.

It drives the Linux kernel, and the kernel is the first operator layer.
It is not a calculator; it is the motherboard scheduler. Every physical
device goes through it. A GPU is an add-on: CPU + GPU can be 1+1 and beat
something bigger, but a downclocked CPU drags the whole board — and the
absolute wall clock — behind.

## 2. The second idiot

The second idiot is LIT.

It eats Python's high-level bytecode. A whole callable, a code object, raw
bytes, an ELF, a live PID, any 16-bit code-unit stream: they
all enter the same dumb door and come out as one VF machine run over 64-bit
symbols. It runs them in at most 65 strict-less steps, broadcast across
1024 lanes.

`lit flat` is the six-item graph sequence:

```
F^2, F^4, F^8, F^16, F^32, F^64
```

built by the local recurrence `G_{i+1} = G_i ∘ G_i`. One tick applies the
last item, `F^64`: the 64x apply that collapses a whole high-level program
into one apply.

Six is the optimal operation. Do not touch it.
Six is a static constant. Do not touch it.

This is function composition into a heap, not floating-point power and not
nested machines. Composition is closed: if `F` is `(src, gain)` and `G` is
`(r, h)`, then `G ∘ F` is still just arrays —
`src'[i] = src_F[src_G[i]]`, `gain'[i] = gain_F[src_G[i]] * gain_G[i]`.
The array does not grow.

## 3. The division of labour

LIT runs the high-level bytecode.
The CPU drives the Linux kernel to run LIT's low-level bytecode.
The kernel is the first operator layer.
The entry above it is a C `/init`; it mounts, switch-roots, and enters
the Python world.  Python controls the system and the disk install, and
calls the C engine `litc` for LIT computation.  `litc --python` ingests
Python 16-bit code units into the same VF machine.  There is no Python
LIT interface and no QEMU.

Two idiots together beat Zhuge Liang.

## 4. Linus's kernel, untouched

The kernel distributes programs to every physical device and squeezes the
hardware. Linus has been doing that for thirty years; it is not ours to
compete with. Not one line of his kernel changes.

LIT is the algebraic processor on top: the VF graph, the strict-less
Hamming, at most 65 steps, and lit flat's `F^64`.

The product statement is simple: run our algebraic structure on Linus's
kernel. 1+1>3. 1+1>NVIDIA. Wall-clock absolute time is the only judge.

The algebraic structure is ticked by the physical crystal — the quartz,
`CLOCK_MONOTONIC`. The C engine executes the bytecode directly on the
kernel; there is no guest VM and no emulated clock.

## 5. The residual lesson

A program is not a solver. A program is a program. Write it, feed it to the
machine, let the machine run it.

The formal shape is a two-level residual:

- **inner**: `F_i(theta2) = Forward_theta2(X_i) - Y_i` — solve the batch;
- **outer**: `R(theta, theta2) = theta2 - theta` — the parameter fixed point;
- **global**: `F_all(theta2)` — verify the fit.

No backpropagation. No Adam. No autograd. Solve the residual program
exactly, then assign:

```
theta <- theta2
```

The inner loop is the product. The outer fixed point `theta*` is a
mathematical ideal, not a generalization guarantee. It can be deleted. An
"aha time" is not something a program can promise — a Transformer is not
trained to a global fixed point in two steps, and nobody should ask it to
be.

Finding a global fixed point in a high-dimensional energy space is the
no-free-lunch problem. It is a God problem. This is mathematics, not
metaphysics: the falsifiable conditions are the strict-less count (only
bit 1→0 counts), the `d = 0` halt, and the step bound.

## 6. The neutral optimizer

LIT is a neutral optimizer.

An optimizer is neutral: it trains a Transformer, an FFN, an RNN, anything
you can write as a program. It does not tell you "now that a Transformer is
here, you will find a fixed point." It only guarantees strict descent, no
wild jumps, and a one-step descent.

The contract has exactly three clauses:

1. every effective tick counts only bits that turn from 1 to 0;
2. the machine halts at `d = 0`;
3. a strict-less knot has at most 64 effective steps plus one halt
   confirmation, `|D| < 65`; a 16-bit bytecode variable has 17.

It guarantees descent. It does not guarantee a global fixed point, and it
does not guarantee generalization. Those belong to the architecture.

## 7. Mindless computation + strict criterion

Its power is not a divine formula.

It is mindless computation plus a strict mathematical criterion. The
criterion is the Hamming side: whatever "magic pill" program you feed it,
the machine counts only 1→0 and strictly descends.

The residual itself is tiny. The expression

```python
model.forward(x) - y
```

is eight semantic state codes:

```
RESUME, LOAD_NAME, LOAD_ATTR, LOAD_NAME, CALL,
LOAD_NAME, BINARY_OP, RETURN_VALUE
```

In 3.11+ the inline caches are also 2-byte units, and each becomes its own
LIT variable: 21 words measured, 8 semantic plus 13 cache units. The bound
is per variable — 17 steps for a 16-bit variable (`8 × 2 + 1`) — and the
machine halts at `d: 20 → 0` after two reductions.

Python emits at most those eight state codes, and the residual machine
exists. Do not hand-write a residual solver.

Binary classification on top costs two more semantic codes:

```
(model.forward(x) - y) > 0      # 10 codes, 24 words, d: 27 → 0
```

Every variable still stays within 17 steps. A longer program means more
variables, not a bigger bound.

## 8. The Occam machine

The number of state codes is the description length.

This is Kolmogorov complexity measured in 16-bit units, and the machine is
an Occam's razor machine: it tells you how many bytecodes it takes to
describe a program.

The same residual mathematics, three descriptions:

| description | semantic codes | raw 16-bit variables |
|---|---|---|
| `model.forward(x) - y` | 8 | 21 |
| `(model.forward(x) - y) > 0` | 10 | 24 |
| `[model.forward(x) - y for x, y in zip(xs, ys)]` | 36 | 55 |

The dumb machine runs all three. But the short description is the smart
program. The programmer's only lever is description length; the machine's
work per variable is fixed at 17 steps.

## 9. The dumb machine

"Dumb" means the machine, not the person.

The dumb machine enumerates and descends inside the eight-code space. It
collects the debt of dumb work. A dumb person can always write something
even more boring; the machine will still run it, strictly descend, and
halt.

The human writes the program. The machine runs it mindlessly.

## 10. What we measured

A disposable demo (`LITDemo.py`, not part of the product) put the real
machine on the loop:

- ternary XOR: 4/4 correct, exact local solve, machine `d(theta -> theta*)`
  as a diagnostic only;
- two moons: 196/200 train, 196/200 test, 6.8 ms per epoch;
- a one-token "GPT": 40/40 next-token accuracy, 0.3 ms;
- the lean residual: 8 semantic codes, 21 words, `ticks = 17`,
  `d: 20 → 0`;
- binary classification: 10 codes, 24 words, `d: 27 → 0`;
- total wall clock: 25.4 ms, backpropagation count: zero.

The numeric local solve is the program's own arithmetic. The machine runs
the residual program and measures the integer-lattice assignments. No
reference timing is sold as LIT performance.

## 11. The next falsifiable task

Compile the residual program into a VF graph with a provable descent rank
`rho`, so the machine itself generates the candidates. Then measure the
wall clock.

Until that is done, there is no performance claim.
After it is done, the clock is the only judge.

## 12. The headless agent

The box has no screen. It has one wire: Ethernet. The kernel gets an
address by DHCP before any userland runs; C init writes the nameservers;
the Python world starts Dropbear, prints the address on the serial
console, and execs Hermes. SSH is the wire: `ssh root@<box>` lands in
the agent TUI, and `ssh -t root@<box> /bin/sh` is the plain BusyBox
shell behind it.

Hermes starts from a fresh home: no Mac config, no history, no keys.
The only identity is `SOUL.md`: be warm, be patient, never swear, match
the user's language. The source is an upstream git checkout, so it does
not try to build a managed runtime at boot; its dependencies live in
the rootfs Miniconda.

The first idiot still runs the machine. The second idiot still runs the
program. The agent is the mouth; the C engine is the algebra. The wire
is one Ethernet cable, and the screen is wherever the user is.

---

*The first idiot runs the machine. The second idiot runs the program. The
two idiots together are the algebraic processor: mindless computation plus
strict descent — an Occam machine that runs what you write and never jumps.*
