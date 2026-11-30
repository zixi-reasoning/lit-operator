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

- `lit/vanilla_lambda.c` / `lit/vanilla_lambda.h` — the Vanilla λ
  arithmetic core (香草 λ 算子盒): pure lambda, a hash-consed term DAG,
  globally unique binder registers (`#0xN`), function/operator pointer
  symbols (`*0xN`), Church numerals and Church arithmetic, `fix` for
  unbounded loops, a call-by-need normalizer with caller fuel, and the
  DreamCoder mining walk.  A symbol is one braced struct; a set is a
  braced array.  `#0xN_i_j` is a contiguous multidimensional register
  index, flattened row-major by `vanilla_index` (host strides, any
  ndim), so scalars never need a pool.  There is no scoring function
  and no host op semantics.
- `lit/vanilla_dream.c` / `lit/vanilla_dream.h` — the pure-dreaming
  DreamCoder: no task, no oracle, no score.  It grows lambda terms one
  DO at a time, pops the cheapest from the frontier, and emits every
  dream.  The only order is Occam: each DO step and the tree depth feed
  the operator's explosion `h = e^g - 1`, ranked as `log(e^g + g)` in
  the negative-log domain.  The caller's halt condition is the only
  stop.
- `lit/vanilla_react.c` / `lit/vanilla_react.h` — the ReAct frontend,
  a game console: observe a plain frame, dream in the isolated
  backend, execute the latest dream on the frame as Church numerals,
  read out, and act through a plain legal-action interface.  The host
  sees frames, tokens, and actions only; no lambda type crosses the
  interface.  One tick is observe -> dream -> execute -> act, and the
  persistent dreamer can be stepped separately for the foreground /
  background split.  `lit/vanilla_operator.*` is only the operator and
  its DO tree.

The machine belongs on the physical machine. Everything between the
cores and the metal — Linux, compilers, UML, brute-force translators,
host drivers — is a showpiece, not the product. If it differs from the
metal, it cannot reach the optimum.

No Python, no UML, no third-party Linux port, no build harness, no
samples, no agent wrapper, no prompt packaging. Just the operator, its
DO tree, the λ arithmetic core, and the dreamer.
