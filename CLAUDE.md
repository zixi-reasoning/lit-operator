# Lit

LIT: the brainless search operator. The product is the operator and its
DO tree, nothing above it.

- `lit/lit_core.c` / `lit/lit_core.h` — LITCORE, the LIT operator: a
  brainless hard-halt operator. VF state, reconnect, strict-less
  weighted Hamming, the L mask, clusters, `LIT_FLAT=6` (one tick
  applies F^64), `LIT_HALT=65` (the hard bound; a run is one tick with
  early halt, never more than 65 even if asked). The reduce also retains
  the per-slot strict-less mask in `diff`; it is an observation, not a
  change to V/dist/tick/halt semantics. It never interprets
  what a symbol means: broadcast the instruction, compute, reduce,
  rewire, repeat. Do not change the semantics.
- `lit/vanilla_operator.c` / `lit/vanilla_operator.h` — the Vanilla operator
  (香草算子): brute-force enumeration, the most original method. The
  generic core owns the DO node arena, the state pool (one complete
  machine state — V, wiring, dist, diff — per node), the A* priority
  queue, the generic `lit_search_run` host-callback search driver (with
  the persistent cross-level `lit_search_new` / `lit_search_continue` /
  `lit_search_free` session), and
  the flat high-dimensional C array. It has no game, no oracle, and no
  seen key; the caller supplies the machine, actions, and the oracle.
  No DFS engine; no metadata hash. The DO tree is the
  weight: one flattened C array of parent, the full DO, depth, state_id,
  plus the complete state of every node. Host adapters (games,
  benchmarks, code generation) live outside the product tree and are not
  committed.

The machine belongs on the physical machine. Everything between the
cores and the metal — Linux, compilers, UML, brute-force translators,
host drivers — is a showpiece, not the product. If it differs from the
metal, it cannot reach the optimum.

No Python, no UML, no third-party Linux port, no build harness, no
samples, no agent wrapper, no prompt packaging. Just the operator and
its DO tree.
