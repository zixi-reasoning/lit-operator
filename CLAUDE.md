# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## What this repository is

LIT: the brainless search operator. The product is the operator and its DO
tree, nothing above it. The committed product tree is `lit/` only. Host
adapters (games, benchmarks, code generation) live outside the product
tree — here in `sandbox/` and `ClockNStone/`, both gitignored — and are
linked against `lit/`, never copied into it.

The machine belongs on the physical machine. Everything between the cores
and the metal — Linux, compilers, UML, brute-force translators, host
drivers — is a showpiece, not the product. If it differs from the metal, it
cannot reach the optimum.

No Python, no UML, no third-party Linux port, no build harness, no samples,
no agent wrapper, no prompt packaging in the product tree.

## Commands

The product cores are checked from the repository root; this is the whole
build the product tree needs:

```sh
clang -O2 -std=c11 -Wall -Wextra -Ilit -fsyntax-only lit/*.c   # zero warnings
```

There is no test harness in the product tree. Verification is the run
itself: a host links `lit/` and drives `vanilla_react` (frames, tokens,
actions) or `vanilla_operator` (the DO search). Do not add a test
framework to the product tree. The current host is a game world; the
book-tape natural-language host was removed.

## Product cores (`lit/`)

- `lit_core.c/.h` — LITCORE, the LIT operator: a brainless hard-halt
  operator. VF state, reconnect, strict-less weighted Hamming, the L mask,
  clusters, `LIT_FLAT=6` (one tick applies F^64), `LIT_HALT=65` (the hard
  bound; a run is one tick with early halt, never more than 65). The reduce
  also retains the per-slot strict-less mask in `diff`; an observation, not
  a semantic change. It never interprets a symbol: broadcast the
  instruction, compute, reduce, rewire, repeat. **Do not change the
  semantics.**
- `vanilla_operator.c/.h` — the Vanilla operator (香草算子): brute-force
  enumeration, the most original method. Owns the DO node arena, the state
  pool (one complete machine state per node), the A* priority queue, the
  generic `lit_search_run` host-callback search driver (with the persistent
  cross-level `lit_search_new` / `lit_search_continue` / `lit_search_free`
  session), and the flat high-dimensional C array. It has no game, no
  oracle, no seen key; the caller supplies the machine, actions, and the
  oracle. The DO tree is the weight: one flattened C array of parent, the
  full DO, depth, state_id, plus the complete state of every node. The
  rank is `h = e^g − 1`, compared as `log(e^g + g)`. An optional
  `lit_host.seek(key)` hook lets a host restore a popped node in O(1) by
  its key; when it returns 0 the operator skips building the action path.
- `vanilla_lambda.c/.h` — the Vanilla λ arithmetic core (香草 λ 算子盒):
  pure lambda, a hash-consed term DAG, globally unique binder registers
  (`#0xN`), function/operator pointer symbols (`*0xN`), Church numerals and
  Church arithmetic, `fix` for unbounded loops, a call-by-need normalizer
  with caller fuel, and a DreamCoder mining walk. A symbol is one braced
  struct; a set is a braced array. `#0xN_i_j` is a contiguous
  multidimensional register, flattened row-major (host strides, any ndim),
  so scalars never need a pool. There is no scoring function and no host op
  semantics. The surface writer (`vanilla_array`, `vanilla_surface`,
  `vanilla_term_write_set`, `vanilla_term_write_surface`) prints the box's
  high-level forms — `#S = { #0xA, *0x0 }`, the struct syntax — as a
  read-only view; it never changes the DAG, the normalizer, or any
  meaning. A struct is a braced set bound to a name (a register): it can
  be declared (`#0xN;`), defined (`#0xN = { ... };`), reused as a member
  of another struct (`#0x2 = { #0x1, *0x0 };`), and nested at any depth
  (`{ #0xB, { #0xC } }`). A reference prints its name, never its
  expansion, so the text can never cycle.
- `vanilla_dream.c/.h` — the pure-dreaming DreamCoder: no task, no
  oracle, no score, **no penalty**. Grows lambda terms one DO at a time,
  pops the frontier in insertion order, emits every dream. The machine's
  only penalty is exponential, `h = e^g − 1`, and it is on the total
  number of states the caller executes — never on the lambda term. The
  caller's halt condition is the only stop.
- `vanilla_react.c/.h` — the ReAct frontend, a game console: observe a
  plain frame, dream in the isolated backend, execute the latest dream on
  the frame as Church numerals, read out, act through a plain legal-action
  interface. Each observed frame is a state and the console key is
  `log(e^S + S)` on the total state count `S`: the step penalty is on
  executed states, so the loop cannot just waste steps. The host sees
  frames, tokens, and actions only; no lambda type crosses the interface.

## Working notes

- Keep host-only code out of `git`: `sandbox/` and `ClockNStone/` are
  gitignored on purpose. A host links the cores; it never copies them.
- The dreamer prices nothing. If you find a penalty on a lambda term —
  size, depth or DO steps — it is a bug: the only penalty is
  `log(e^g + g)`, applied to the total state count `g` by the operator
  and by the ReAct console.
- The surface writer is a view. Struct declarations, reuse and nesting
  change only the text; the DAG, the normalizer and every meaning stay
  put.

