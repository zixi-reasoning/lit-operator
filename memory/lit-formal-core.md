---
name: lit-formal-core
description: LIT's user-supplied formal core S=(X,F), X=V_{L=32}, F=f_{L=32}, T=(S,d); L is the finite symbol description length, recommended 32, configurable; convergence certificate stays external
metadata:
  node_type: memory
  type: project
  originSessionId: 7b344f12-1212-48f4-86ed-fc3018d88d7f
  modified: 2026-11-23T09:10:27.666Z
---

On 2026-11-23 the user gave the formal core of the architecture verbatim, for the pre-Q2 "LIT architecture" presentation:

```text
S = (X, F)
X = V_{L=32},  F = f_{L=32}
T = (S, d)
A(t+1) = F(A(t))
```

`L` is the **finite symbol description length** (naming length); recommended `L=32`, but freely settable, not a fixed constant. The value part `V` and transition part `f` are both named at that length. In this build the choice shows up as 32-bit A64 instruction words and 32 architectural registers per hart (`x0..x30` + SP); the C model's 64-bit registers and 128 harts are concrete engineering choices that do not change the formal shape.

The rationale: the three classical elements of an algorithm are finiteness, discreteness, and sequential execution (sequential iteration). The processor is designed from that convergence skeleton, not as a CPU that happens to run algorithms. Instruction-set states are the states; they jump. Parallelism is admitted inside one iteration because all graph reads use the old snapshot, and reconnection (`x1`/`x2` writes) takes effect next cycle. With a finite discrete space and an integer weighted-Hamming distance, a Cauchy sequence is eventually exactly constant: the Hamming guarantee. The convergence certificate for a particular `F` is **external** to the machine — no prover, mode bit, special instruction, MMIO page, or host commit call. The machine only supplies finite/discrete state, exact distance, and the ordered cycle.

Docs written for this: `docs/en/architecture.md` and mirrored `docs/cn/architecture.md`; `docs/en/lit.md` and `docs/cn/lit.md` carry the formal core at the top; README has a "Why this shape" section; CLAUDE.md lists architecture.md in the mirrored docs.

Honesty boundary: the companion Lean/LaTeX development lives at `/Users/lizixi/Desktop/LIT` (`LIT_PROOF.md`, `Lit.lean`, `LIT.pdf`), outside the C repo. The docs may reference it but must not present its results as this repository's results, and must not claim arbitrary `F` converges. The C repo stays C-only.

**Why:** the user is a mathematician (algorithm-convergence background) and named the architecture after this framework; packaging it accurately matters as much as the code.

**How to apply:** keep the formalization and the three-element story in the architecture docs; keep EN/CN mirrored. Do not internalize the certificate into an instruction, graph mode, or device. Related: [[lit-project-state]], [[lit-dynamic-graph]], [[lit-vm-roadmap]], [[lit-style]].
