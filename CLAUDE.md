# Lit

LIT: the brainless search operator. The product is the operator and its
DO tree, nothing above it.

- `lit/lit_core.c` / `lit/lit_core.h` — LITCORE, the LIT operator: a
  brainless hard-halt operator. VF state, reconnect, strict-less
  weighted Hamming, the L mask, clusters, `LIT_FLAT=6` (one tick
  applies F^64), `LIT_HALT=65` (the hard bound; a run is one tick with
  early halt, never more than 65 even if asked). It never interprets
  what a symbol means: broadcast the instruction, compute, reduce,
  rewire, repeat. Do not change the semantics.
- `lit/lit_vanilla.c` / `lit/lit_vanilla.h` — Vanilla (原味搜索 /
  vanilla vanilla): the DO operator, the discrete search tree over
  LIT. A DO is one wire or one load; DFS enumerates the alphabet in
  canonical order; backtrack restores the machine. The tree is always
  kept and every visited structure is remembered; the next call reuses
  the second-order memory. One entry, no options. No heuristic, no
  model, no gradients.

The machine belongs on the physical machine. Everything between the
cores and the metal — Linux, compilers, UML, brute-force translators,
host drivers — is a showpiece, not the product. If it differs from the
metal, it cannot reach the optimum.

No Python, no UML, no third-party Linux port, no build harness, no
samples, no agent wrapper, no prompt packaging. Just the operator and
its DO tree.
