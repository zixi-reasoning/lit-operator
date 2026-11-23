# LIT: an architecture taken from algorithmic convergence

[中文说明](../cn/architecture.md)

LIT is a processor architecture, not an algorithm library that happens to run
on a CPU. The state-transition structure that makes an algorithm an algorithm
is the same structure that makes this machine a machine. The name comes from
an external convergence framework by the author; this repository is the
operational side of that idea in C.

## 1. Three elements, one skeleton

The classical definition of an algorithm has three elements:

1. **finiteness** — a finite description, a finite set of states, a finite
   number of steps;
2. **discreteness** — states are distinct symbols, not a continuum;
3. **sequential execution** — the state evolves in a definite order, one
   iteration after another.

A conventional CPU already has the first two in its registers and its
instruction encoding, but it exposes only "run instructions". It does not
expose iteration as a first-class structure, and it does not measure how much
the state changed. LIT takes the three elements literally and makes the
iteration the machine cycle:

```text
S = (X, F),    T = (S, d),    A(t+1) = F(A(t))
```

- `S` is a state space with a transition family `F`.
- `T` adds a distance `d` to `S`.
- `A(t)` is the current state of the whole machine at discrete time `t`.
- One cycle is one application of `F`.

Parallelism lives *inside* one application. The outer iteration stays
sequential, so the parallel machine still computes one well-defined sequence
of states.

## 2. The formal core

The architecture names the state space and the transition family with a finite
naming length `L`:

```text
S = (X, F)
X = V_{L=32}
F = f_{L=32}
T = (S, d)
```

Here `V` is the value part of the state, `f` is the transition part, and the
subscript records the naming length. `L` is the **finite symbol description
length** — the length of a name for a state. It is recommended to take
`L = 32`, but it is a parameter, not a fixed constant: another build may choose
another finite `L`.

The naming length is not decoration. Finiteness and discreteness only mean
something if a state can be written down, enumerated, compared, and counted.
`L` bounds that name. In this build the choice shows up twice: an AArch64
instruction is a 32-bit word, and each lane names 32 architectural registers
(`x0..x30` plus SP). A program is therefore a finite sequence of 32-bit
symbols, and a lane's visible state is a finite vector of symbols. The C model
uses 64-bit register storage and 128 lanes per vCPU as concrete engineering choices;
they do not change the formal shape `S = (X, F)`.

## 3. Finiteness

Finiteness is enforced at every level:

- 128 lanes, 32 registers per lane, 64-bit words: a finite state space per vCPU.
- One shared instruction window and one finite RAM: a finite program and
  finite data.
- An integer-valued distance with positive weights: only finitely many
  possible distances.

The last point is the Hamming guarantee used by the architecture. With every
weight positive, equal V vectors give `d = 0` and any change gives at least 1,
so `d` either is 0 or is at least a positive minimum `δ_min`. A sequence whose
consecutive distances form a Cauchy sequence therefore cannot converge
asymptotically: it must become **exactly constant after finitely many steps**.
This is the discrete-space lemma, and it is the reason the machine can promise
exact convergence detection instead of "converged to within a tolerance".

The implementation takes `w_i` from the low 32 bits of `x3`. The boot path
installs weight 1, but a program may write 0 or a larger value. A zero weight
makes `d` a pseudometric — that coordinate contributes nothing — so the exact
fixed-point reading below applies to the positively weighted coordinates. The
implementation always uses the low 32 bits; higher bits of `x3` do not enter
`d`.

The host observes the guarantee directly:

- `d = 0` at a cycle boundary with all weights positive: a fixed point;
- a state seen before with `d ≠ 0`: a cycle.

No floating point, sampling, or statistical stopping rule is involved.

## 4. Discreteness

`X` is not a continuum. Every value is a fixed-width integer, every
instruction is a 32-bit symbol, and every state change happens at a cycle
boundary. The metric is weighted Hamming distance:

```text
d_H(a, b) = sum_i w_i * popcount(a_i XOR b_i)
```

Weighted Hamming is the natural metric for a finite product of discrete
coordinates: it compares coordinate by coordinate and counts disagreements.
The implementation uses the low 32 bits of `x3` as `w_i`. A positive weight
counts disagreements; a zero weight deliberately ignores that coordinate.
Weights say which coordinates matter; they do not turn the space continuous.

One cycle is defined precisely:

1. snapshot the old `V` and the weights;
2. compute every next value from the old snapshot and the current transition
   data;
3. issue exactly one official AArch64 instruction to the whole robot group
   (one shared PC, one fetch, 128 lanes);
4. install the next `V` into `x0` of every lane; the graph commit is global
   over all 128 slots; record the weighted Hamming distance over all 128
   slots.

The A64 effects of a step — register writes, PC, RAM, MMIO — happen during
step 3, not at commit. Commit installs `V` and measures `d`; it does not
replay the other architectural writes.

Nothing else changes state. There is no hidden clock, no microarchitectural
state that the model consults, and no floating-point path.

## 5. Sequential iteration

The outer iteration is a lockstep cycle. `m_step()` performs one full cycle;
`m_cycle_begin()`, `m_cycle_step()`, and `m_cycle_commit()` expose the same
cycle as an explicit issue/commit split. The group issues one instruction;
the graph transition and the distance are fixed by the start-of-cycle
snapshot, because:

- every `V_next` was computed from the old snapshot when the cycle began;
- each `x0` is installed once, at commit; the graph commit is global over
  all 128 slots;
- the distance is computed once, at commit.

The A64 effects of a step — lane registers, the shared PC, RAM, MMIO — take
effect when the group issues. The cycle snapshot lives in each `M`, so two
`M` instances may have cycles open at once. The calls for one `M` must still
be serialized because its register file and 16 KiB fetch window are shared.

### 5.1 Broadcast: the automatic group issue

The lanes share one PC, one program store, and one 16 KiB fetch window. Every
cycle, the hardware fetches the one instruction word and issues it to all 128
lanes. This is the broadcast, and it is automatic: it is the instruction port
of the vCPU, performed on every step. It is not an instruction a guest writes.
A guest writes an ordinary A64 program; it has no broadcast opcode, broadcast
register, or broadcast MMIO page to reach for. There is nothing for a user to
program, and therefore nothing a user program can hard-code around.

The 128 lanes are independent execution contexts for data: each has its own
registers, SP, NZCV, DAIF, and SPSR. They are not independent control
contexts: there is no per-lane PC, early halt, or wait. Broadcast is the
shared issue stream, not one lane doing the work while the other 127 watch.
Because the graph edges live in `x1`/`x2`, one shared A64 write moves every
lane's edge it applies to; the next cycle commits the new topology. There is
no host loop over slots, no graph MMIO page, and no mode bit.

At the host level, `m_load_program()` installs the shared program.
`m_broadcast()` is only a host-side test shim that installs a one-word
program and puts the group at PC 0; no guest program calls it, and it is not
part of the machine's programming model. `MPIDR_EL1` identifies the vCPU, not
the lane. The production SoC composes 128 such vCPUs; the QEMU target's 128
QEMU vCPUs map to those 128 `M` instances, each internally a 128-lane group.
The current SoC carries 128 vCPUs and the QEMU 128-vCPU record is re-run in
this tree.

Every word is official AArch64; the broadcast is a property of the shared
program store and the group issue, not a private opcode.

### 5.2 Out-of-order execution: a standalone four-state controller

Out-of-order execution is no longer part of the `M` cycle: the 128 lanes of
one vCPU share one PC, so there is nothing to reorder inside a robot group.
Modern-CPU scheduling belongs to the SoC's 128-vCPU layer. The module remains
a standalone, separately checked adaptation. It does not need a heuristic
scheduler. It is a predecessor relation plus a deterministic state machine. For a micro-op
`f_i`, let `Pred(f_i)` be the operations whose results it reads and let `D_t`
be the predecessors that have committed by time `t`. The op's remaining
predecessor count is

```text
p_i = |Pred(f_i) \ D_t|.
```

When `p_i = 0`, and its operands and execution resource are available, the op
is eligible. It then advances through exactly four states:

```c
typedef enum { READY, ISSUE, EXEC, COMMIT } OpState;
```

There is no fifth `WAIT` value: an op with `p_i > 0` is simply not in the
eligible set. A successor becomes eligible when its predecessors **commit**,
not merely when they execute, so architectural state stays exact. The state
lives in the micro-op descriptor, never in an A64 encoding: guest words stay
official AArch64, and the four states are control metadata the CPU keeps
about in-flight work.

Three decisions remain separate:

- the predecessor relation decides **whether** an op may execute;
- a deterministic rule decides **which** eligible op goes first;
- the commit rule decides **when** a result becomes architectural.

The reference controller issues the lowest-numbered eligible op and retires
from the head of the window in program order. Thus execution order may differ
from program order while commit order is exactly `0, 1, 2, ...`. A
predecessor that lives outside the window — an older instruction still in
flight — is an external hold and counts in `p_i` until its result arrives.
No prediction, ranking function, hash, or randomness is involved; the whole
issue policy is "lowest eligible index". Issue width, execution-unit
occupancy, and critical-path priority are performance choices for a later
layer, not conditions for correctness.

This fits the LIT framework rather than replacing it. One cycle is a dataflow
layer over the live set: the broadcast and the V snapshot make every live
slot's operands available at the cycle boundary, so the live slot operations have
`p_i = 0` and may be enumerated in any order with the same result. The
four-state controller is the execution mechanism for a mapping; it does not
change

```text
V_{t+1} = V_t F_t.
```

`include/lit_ooo.h` and `src/lit_ooo.c` implement the controller with static
state and no allocator; `tools/ooo_check.c` checks the predecessor rule,
out-of-order issue with in-order commit, external holds, cycle detection, the
128-op limit, and repeatability. It is no longer wired into the `M` cycle:
all 128 lanes of a vCPU share one PC and issue one instruction together, so
there is nothing to reorder inside a robot group. Out-of-order scheduling is
a secondary adaptation at the SoC's 128-vCPU layer, not an architectural
claim: it changes neither `V` nor `d`. A future multi-instruction window
widens the same standalone controller without changing the one-group-issue
contract.

## 6. The convergence certificate is external

LIT deliberately does **not** contain a convergence prover, a mode bit, or a
special instruction. The machine supplies three things:

- a finite, discrete state space;
- an exact weighted-Hamming measurement at every cycle;
- a sequential iteration whose graph transition is fixed by the
  start-of-cycle snapshot and is independent of host scheduling.

The guarantee that a particular `F` converges belongs to the algorithm
designer as an **external certificate** about `F` and `d`. A typical
certificate is a contraction condition such as

```text
d(F(a_n), F(a_{n+1})) <= q^n * d(a_n, a_{n+1}),    0 <= q < 1
```

or a monotone decreasing measure bounded below. The machine does not need to
know which certificate applies. It only needs to run the iteration and report
the exact distance. This separation is the point of the design: one small
machine can host many algorithms, and changing the algorithm never changes the
ISA.

Combining an external certificate with the discrete-space lemma gives the
usable statement:

```text
certified F + finite discrete X + exact Hamming measurement
    => the iteration reaches a fixed point in finitely many cycles
```

The conclusion is observed on the machine as `d = 0` (fixed point) or as a
repeated state (cycle).

A companion Lean/LaTeX development by the author, outside this repository,
formalizes the space `(X_L, d)`, weighted Hamming, the eventual-constancy
argument for Cauchy sequences, and resident models on both sides of the
`L`-parameterized construction. This repository contains no proof code and
makes no claim that an arbitrary `F` converges. Only an `F` with a valid
certificate does.

## 7. State-read reconnection

The graph is not a second state array. It lives in the register file, and that
is what makes reconnection an ordinary register write:

```text
x0   V[i]        potential
x1   src[i]      source slot (low 7 bits)
x2   gain[i]     mapping gain
x3   weight[i]   Hamming weight
```

Each slot has exactly one in-edge. One transition is

```text
V_next[i] = oldV[src[i]] * gain[i]
```

with every slot reading the same old snapshot. A program writes `x1` or `x2`
with ordinary A64 instructions; the new connection is read on the next cycle.
There is no enable bit, no mode switch, no graph MMIO page, and no host
"commit" call.

Two properties follow directly from the snapshot rule:

- **parallel-safe state reads** — no lane can observe a half-written
  transition, because no transition is read until the next cycle;
- **order-independent reconnection** — changing `F` during a cycle changes
  `F` for `A(t+1)`, not for the cycle that is already running.

If the program rewrites the graph every cycle, the trajectory is driven by a
time-varying `F_t`. That is a legitimate LIT program, but the external
certificate must then cover `F_t`, not one fixed `F`.

### 7.1 How F is stored: bipartite linearization

People often look at `src[]` and `gain[]` and ask why the transition turned
into a bipartite graph. It did not. The two arrays are a storage trick for
one dense N x N transition matrix, not a graph data structure.

Write the transition as a matrix `M`, where `M[i][j]` is the gain from old
slot `j` to new slot `i`. Then

```text
V'_i = sum_j M[i][j] * V_j
```

For N = 128 a dense matrix costs 128 * 128 = 16,384 coefficients (128 KiB at
8 bytes each). LIT never stores it that way. Its transition has exactly one
in-edge per slot, so each row of `M` has exactly one nonzero entry: row `i`
is `(src[i], gain[i])`. Store the 128 pairs instead of the 16,384-entry
table, and the product becomes one indexed lookup per row:

```text
V'_i = V[src[i]] * gain[i]
```

This is the old informatics-Olympiad trick called bipartite-graph
linearization: instead of materializing the N x N matrix, keep N source
indices and N coefficients, and linearize the two sides with an index
lookup as you compute. Storage drops from O(N^2) to O(N), and one
transition drops from O(N^2) multiply-adds to O(N) indexed multiplies.
Every coefficient that would be zero in the dense matrix is simply never
stored.

The "bipartite" picture is only a drawing: old slots on one side, new slots
on the other, one arrow per new slot. The stored objects are two 128-entry
arrays (in fact registers `x1` and `x2` of the 128 lanes): for each row, one
source index and one coefficient. Calling it a bipartite graph confuses a
visualization with the representation.

This does not betray `S = (X, F)`. `X` is still `V`, and `F` is still a
function on `V`. The matrix is `F`; the two arrays are a compact encoding of
`F`. The machine chooses a restricted linear `F` with one source per target,
which is exactly the compression that makes the register-file graph
possible. A general dense linear map would need more coefficients than the
register layout holds and would require the host to write an N x N table;
that would be a different machine, not a correction to this one. Within its
chosen class of `F`, the compressed form is exact: each row's single term is
the matrix-vector product for that row, and the old-`V` snapshot makes all
rows read simultaneously.

## 8. What the architecture buys, and what it does not

What it buys:

- exact convergence detection (`d = 0` or a cycle), with no tolerance, when
  every weight is positive;
- a graph transition and distance fixed by the start-of-cycle snapshot,
  independent of host scheduling;
- the automatic group issue gives all 128 lanes one instruction per cycle
  from the shared program, so one topology pass can rewrite every graph edge
  without user-written broadcast machinery;
- a small, allocation-free state: `M` is 127,800 bytes and `LitSoc` is
  17,486,000 bytes (about 16.7 MiB), both static;
- an ISA with no private encodings: every executed word is official AArch64,
  and an unsupported word halts the group;
- live reconnection with no extra device or mode.

What it does not claim:

- 128 lanes are not a free 128× speedup; they are 128 coordinates of one
  iteration executed by one vCPU;
- the automatic broadcast is one instruction per group per cycle, not a
  magic whole-graph operation; a topology program still pays one shared
  instruction per edge and cannot be written by hand as a broadcast;
- convergence is not automatic; it is certified per `F`;
- this repository is not a solver, a SAT tool, or a deep-learning runtime.
  The state machine, the iteration, and the Hamming measurement are the whole
  contract.

## 9. Reading the implementation

- `include/lit.h` — the CPU, the graph register map, the encoders, and the
  split-cycle API.
- `src/lit.c` — the one-vCPU 128-lane robot group; `m_step()` is the reference cycle.
- `include/lit_soc.h` and `src/lit_soc.c` — RAM, UART, timer, vCPU control,
  poweroff, and the ELF image loader.
- `docs/en/lit.md` — the operational description with code examples.
- `docs/en/isa.md` — the official AArch64 subset and the exception model.
- `docs/en/vm.md` — the bare-metal VM and the QEMU/Linux roadmap.

The short version: LIT is the three elements of an algorithm turned into a
processor — a finite space, a discrete step, a sequential iteration — plus an
exact distance, so that an externally certified algorithm can run in parallel
without changing its iterates.
