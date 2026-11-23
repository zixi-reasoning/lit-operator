# LIT: a small discrete iteration machine

[中文说明](../cn/lit.md)

## What it is

LIT is not a model and not an algorithm library. It is a loop:

- There is a set of states, the space \(X\).
- There is a ball \(A\), a subset of \(X\).
- There is a rule \(F\) that maps \(A\) to the next ball \(F(A)\).
- Repeat: \(A_{t+1}=F(A_t)\).

To say how much one step changed, add a distance \(d(A,B)\). That is all.

\[
S=(X,F),\qquad T=(S,d),\qquad A_{t+1}=F(A_t)
\]

The architecture writes the two halves of \(S\) with an explicit naming length:

\[
X=V_{L=32},\qquad F=f_{L=32}
\]

\(L\) is the finite symbol description length (naming length). \(32\) is the
recommended value, not a hard constant. Naming is what makes the space finite
and discrete in an operational sense: a state is a symbol of bounded length,
so it can be written down, enumerated, and compared. This build reflects
\(L=32\) in its 32-bit instruction words and its 32 architectural registers
per lane.

The design rationale is in [architecture.md](architecture.md).

## States as a space

List every possible state and \(X\) is the space. A state can be anything:
an integer, a struct, a grid, a tuple. One state is a point; a ball is a
pile of points. \(F\) moves the pile to the next pile.


## The graph lives in the 128-lane register file

The current implementation is one vCPU: a robot group of 128 A64 compute
clusters (lanes) sharing one PC and one instruction stream, with von Neumann
memory and EL1 exceptions. Lane `i` owns graph slot `i`. The potential V and
the connection rule F live in those lanes' register files. They are not a
second array, a second design, or an MMIO device.

```text
x0   V[i]                potential of slot i
x1   src[i]              source slot (low 7 bits)
x2   gain[i]             gain of slot i
x3   weight[i]           Hamming weight
```

`x4..x30` remain ordinary A64 scratch registers.

Each slot has exactly one in-edge. One transition is the potential
multiplied by the mapping and assigned straight to the out-edge:

\[
V'_i = V_{\text{src}[i]}\cdot \operatorname{gain}[i]
\]

There is no summation, combine rule, XOR, or product mode. `src[i]` may
point at any slot, which gives cross-slot reads. Every slot reads the same
old-V snapshot, so update order cannot change the result.

### It is not a bipartite graph

`src[]` and `gain[]` are a storage trick for a dense N x N transition
matrix, not a bipartite data structure. Row `i` of the matrix has exactly
one nonzero coefficient, so the machine stores only its (source, gain)
pair. The dense product \(V'_i=\sum_j M[i][j]V_j\) becomes one indexed
multiply \(V'_i=V_{\text{src}[i]}\cdot\text{gain}[i]\). This is an old
informatics-Olympiad technique, bipartite-graph linearization: keep N
index/coefficient pairs instead of N^2 coefficients, and use the index to
linearize the two sides during the computation. O(N^2) storage becomes
O(N), and one transition becomes O(N) indexed multiplies. Drawing old
slots on one side and new slots on the other is only a picture; the stored
state is two 128-entry arrays, not a graph. `F` is still `F` and `X` is
still `V`, just encoded compactly. The model allows one in-edge per slot
precisely because that is the compression the register file can hold; a
general dense matrix would need a different machine.

## One unified cycle

`m_step()` advances the A64 program and one graph transition together:

1. snapshot the old `x0` and `x3`;
2. compute `V_next` for every slot from the old V and the current
   `x1`/`x2`; the graph assignment is global over all 128 slots;
3. issue one official A64 instruction on all 128 lanes, including loads
   and stores through the shared memory bus (one fetch, one shared PC);
4. install `V_next` into `x0` of every lane and measure
   \(\sum_{i=0}^{127} w_i\cdot\operatorname{popcount}(V_i\oplus V'_i)\).
   The A64 writes of step 3 already landed; commit does not replay them.

The graph read happens before A64 execution, so an `src` / `gain` written by
this cycle's A64 instruction takes effect on the next cycle. That is live
reconnection. An A64 write to `x0` is visible to this cycle's instruction
but is overwritten by the graph commit at the end of the cycle. The group
halt flag is one bit: a group halted at the boundary opens no cycle, while a
group that halts during the cycle still commits that cycle's transition and
then raises `done`. The global graph commit writes every lane's V, so a
collapse F reaches the collapsed state for all 128 slots in one step.

## Broadcast

All 128 lanes share one PC and one program. Every cycle the hardware issues
the one current instruction to all 128 lanes, each using its own registers
and PSTATE. That automatic group issue is the broadcast: it happens every
step and the guest has no instruction, register, or MMIO page with which to
write it. A guest writes an ordinary A64 program; nothing in a user program
can hard-code a broadcast.

`m_load_program()` installs the shared program. Each lane still has its own
registers, so one shared topology pass can write a different `src`/`gain`
into each lane and reconnect all 128 graph edges at once. The words are
ordinary A64 encodings; the broadcast is the shared issue, not a private
opcode.

`m_broadcast()` is only a host-side test shim that installs a one-word
program and puts the group at PC 0. No guest calls it, and the programming
model does not depend on it.

```c
m_clear(&m);
m_load_program(&m, (const uint32_t[]){ lit_a64_nop() }, 1);
m_step(&m);                     /* 128 lane executions in one cycle */
```

## Code

```c
#include "lit.h"

static M m;

m_clear(&m);
m_graph_init(&m);                   /* identity src, gain 0, weight 1 */

m.x[1][LIT_GRAPH_V] = 5;
m_graph_set_edge(&m, 0, 1, 3);      /* slot 0 <- old V[1] * 3 */

m_load_program(&m, (const uint32_t[]){ lit_a64_hlt(0) }, 1);
m_step(&m);                         /* m.x[0][0] == 15 */
```

`m_graph_init` writes only `x0..x3` in native mode; in Linux mode it writes the shadow graph and leaves x0..x30 alone. `m_graph_set_edge` writes `x1` (the
source) and `x2` (the gain). The host may also use `m_set_reg` directly.

The example above uses the legacy program-only mode. With RAM attached, the
same graph runs during ordinary A64 programs: loads and stores address RAM,
exceptions deliver to EL1, and the graph still transitions on every cycle.
A program reconnects it by writing `x1`/`x2`; no mode switch or device call
is involved. The SoC wrapper (`lit_soc.h`) boots the identity graph
with `V[0] = 1` and never exposes the graph as a peripheral.

`F` may be any mapping. Each slot picks one source and one gain:

```c
m_graph_set_edge(&m, 0, 1, 2);      /* slot 0 <- old V[1] * 2 */
m_graph_set_edge(&m, 1, 7, 5);      /* slot 1 <- old V[7] * 5 */
```

Interface:

```c
void m_clear(M *m);
int  m_load_program(M *m, const uint32_t *code, int n);
void m_graph_init(M *m);
int  m_graph_set_edge(M *m, int i, uint32_t src, uint64_t gain);
uint64_t m_graph_distance(const M *m);
void m_step(M *m);
uint64_t m_run(M *m, uint64_t max_steps);

int      m_cycle_begin(M *m);
void     m_cycle_step(M *m);
uint64_t m_cycle_commit(M *m);
```

`m_cycle_begin` / `m_cycle_step` / `m_cycle_commit` split one `m_step()` into
the same three phases. `m_cycle_step` issues the group's one instruction;
`m_cycle_commit` issues it if the host skipped the step, installs V_next, and
returns the distance. The graph result is identical to `m_step`. The cycle
snapshot lives in each M, so two M instances may have cycles open at once;
the calls for one M must still be serialized because its register file and
fetch window are shared. `m_vcpu_reset`, `m_vcpu_start`, and `m_vcpu_stop`
provide vCPU lifecycle.

`m_graph_distance()` returns the distance computed by the latest `m_step()`
or `m_cycle_commit()`. It is only weighted Hamming:

\[
d_H(a,b)=\sum_i w_i\cdot\operatorname{popcount}(a_i\oplus b_i)
\]

It does not multiply and does not modify F. The weight `w_i` is the low
32 bits of `x3`; with every weight positive, `d = 0` exactly when the V
vector did not change. A zero weight makes `d` a pseudometric.

## A fixed point

Take gains `gain[0]=1`, `gain[1]=0`, `gain[2]=1`, all others zero, and
initial potentials \(V_0=3\), \(V_1=7\), \(V_2=5\):

```c
uint64_t w[LIT_N];

m_clear(&m);
m_graph_init(&m);
for (int i = 0; i < LIT_N; ++i)
    w[i] = 1;

m.x[0][LIT_GRAPH_GAIN] = 1;
m.x[1][LIT_GRAPH_GAIN] = 0;
m.x[2][LIT_GRAPH_GAIN] = 1;
m.x[0][LIT_GRAPH_V] = 3;
m.x[1][LIT_GRAPH_V] = 7;
m.x[2][LIT_GRAPH_V] = 5;

m_load_program(&m, (const uint32_t[]){ lit_a64_hlt(0) }, 1);
m_step(&m);
/* V0=3, V1=0, V2=5, other slots 0; the next step has distance 0. */
```

Here `src` is still the identity. A fixed point means every slot satisfies
\(V_i\cdot\operatorname{gain}_i=V_i\), or is cleared by
\(\operatorname{gain}_i=0\).

If an A64 program rewrites `x1`/`x2` every step, the trajectory is set by a
changing \(F_t\), not by one fixed F. That is an ordinary register write in
the same machine; it needs no extra callback or second clock.

## Any mapping F

Each slot has exactly one input edge: a source slot and a gain. F is
therefore an arbitrary array of (src, gain) pairs and can be enumerated
like any other mapping. The implementation does not build an
\(N\times N\) dense table and does not allocate dynamically.

Generalising the gains to reals gives a wider reading: let \(F_{i,j}\)
be the weight from slot \(i\) to slot \(j\), then

\[
w_j=\sum_i v_iF_{i,j}
\]

A dense relation would let several sources contribute to one slot. The
current code keeps one edge per slot instead, so `src` is a function
\([N]\to[N]\) with a gain attached to each slot. Both readings use the
same old-V snapshot and need no second clock.

## How to use it

1. Choose \(X\): enumerate every possible state, or know how to represent it.
2. Fill F: give every slot its source and gain with `m_graph_set_edge`.
3. Fill the initial potential V with one unsigned integer per slot.
4. Loop and record total potential, weighted Hamming distance, support, and
   whether it reached a fixed point or a cycle.

```text
for each step:
    prev = V snapshot
    m_step(&m)
    print sum(V), m_graph_distance(&m)
    if V == prev: stop          # fixed point
    if V seen before: stop      # cycle
    # the A64 program may rewrite x1/x2 in the same cycle
```

The code only moves V forward on this integer lattice and measures \(d_H\).

## Build

```sh
./sw/build.sh            # C model of the one-vCPU robot group and graph
./tools/bench.sh         # broadcast + weighted-Hamming hyperfine baseline
./sw/clean.sh            # remove generated files, keep the build scripts
```

`lit.c`, `lit_soc.c`, and `lit_ooo.c` have no `main`, no host I/O, and
no `malloc`. `M` is 127,800 bytes (about 125 KiB, including the per-lane
128-bit vector register file) and `LitSoc` is 17,486,000 bytes (about
16.7 MiB); both must stay in static storage, not on the stack. The shared PC and
`mem_size` are 64-bit, so the CPU can attach RAM above 4 GiB; the SoC
wrapper caps host-attached board RAM at `0x2_0000_0000` (8 GiB), with a
native 1 MiB fallback. The repository contains no SAT code and no extension
package.

## What to watch

- Total potential \(\sum_iV_i\): does the ball grow or shrink?
- Support \(\{i:V_i\ne0\}\): which slots does the ball occupy?
- \(d_H\) between consecutive steps: how much changed.
- Fixed point \(d_H=0\): the ball stopped.
- Cycle: the ball returns to a state it has seen but did not stop.

## A small reminder

`LIT_N` is 128, the native graph map is `x0..x3`, and the weight is `x3`. Linux mode keeps the same graph rule in shadow slots and frees x0..x3 for the AArch64 ABI.
`S=(X,F)` is a discrete iteration model; do not add deep learning,
backpropagation, attention, or complex solver special cases without an
explicit request.
