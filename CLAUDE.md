# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## What this repository is

LIT: the brainless search operator. The product is one unified machine
with two faces: a **robot model** (observation + instruction -> exact
action) and a **robot world model** (the persistent causal tree of what
actions do). The committed product tree is `lit_operator/` only. Host
adapters live outside the product tree — here in `sandbox/` and
`ClockNStone/`, both gitignored — and are linked against `lit_operator/`,
never copied into it. A macro miner (the Coder) can supply material, but
it is not the mainline and its core is not in the product tree.

The mainline is program synthesis by DO search: a search path,
flattened, is the program -- the actions from the root to a goal are
exactly the program text. The oracle can be a parser (a dead branch is
an unformable prefix, a goal is a parsed program). There is no lambda
arithmetic, no ReAct layer, and no host-visible term type.

The machine belongs on the physical machine. Everything between the cores
and the metal — Linux, compilers, UML, brute-force translators, host
drivers — is a showpiece, not the product. If it differs from the metal, it
cannot reach the optimum.

No Python, no UML, no third-party Linux port, no build harness, no samples,
no agent wrapper, no prompt packaging in the product tree.

## The robot model and the world model

- The tree is the **world model**: one node per intervention, a causal
  edge with parent, action, key, DO score, goal/dead, child links. It
  persists as JSON/safetensors with a progress sidecar; the host streams
  the world in and the tree remembers it.
- The drive host is the **robot model**: it roots a search at the current
  observation key, supplies the tree's children plus one sampled action,
  expands by the bound world's step (or the kinematic rule: the action
  target is the next proprioceptive state), and judges with the task's
  one-line IF. The first action of the found path drives; no path means
  no action (`None`), never a fabricated one.
- **Open set everywhere**: data ingestion pairs each observed edge with
  one sampled counterfactual action (one open step); self-bootstrapping
  samples one new DO per expansion; inference opens the search set from
  the observation. There is no nearest-neighbor estimate and no
  closed-set fallback. One open step, one sampled action: breadth, not
  depth.

## Commands

The product cores are checked from the repository root; this is the whole
build the product tree needs:

```sh
clang -O2 -std=c11 -Wall -Wextra -Ilit_operator -fsyntax-only lit_operator/*.c   # zero warnings
clang -O2 -std=c11 -Wall -Wextra -Ilit_operator lit_operator/*.c -o lit        # the product main
./lit go 19
```

There is no test harness in the product tree. Verification is the run
itself: a host links the cores and drives them. A minimal C host compiles
every core in directly — the gitignored `sandbox/dna/dna_search.c` DNA
host documents this pattern at the top of its source:

```sh
clang -O2 -std=c11 -Wall -Wextra -I../../lit_operator \
    ../../lit_operator/lit_core.c \
    ../../lit_operator/lit_operator.c \
    ../../lit_operator/dense.c dna_search.c -o dna_search
```

Do not add a test framework to the product tree.

## Product cores (`lit_operator/`)

- `lit_core.c/.h` — LITCORE, the LIT algebraic core: a brainless hard-halt
  operator. A `lit_machine` is n slots × k clusters: state V, wiring
  (src/gain/weight), the L bit mask, and the folded flat graph
  (`flat_src`/`flat_gain`). A tick is transfer then strict-less weighted
  Hamming reduce; `lit_machine_run` is one tick (F^64) with early halt.
  VF state, reconnect, strict-less weighted Hamming, the L mask,
  clusters, `LIT_FLAT=6` (one tick applies F^64), `LIT_HALT=65` (the hard
  bound; a run is one tick with early halt, never more than 65). The reduce
  also retains the per-slot strict-less mask in `diff`; an observation, not
  a semantic change. `lit_machine_run_bytecode` executes the LIT bytecode
  (LOAD, WIRE, BROADCAST, VF_TRANSFER, HAMMING_REDUCE, HALT).
  `lit_machine_init_borrowed` pins caller memory (nothing is copied); the
  borrowed state is never freed. It never interprets a symbol: broadcast
  the instruction, compute, reduce, rewire, repeat. **Do not change the
  semantics.**
- `lit_operator.c/.h` — the LIT DO search operator. A DO is one
  intervention on a settled machine: LOAD writes a value at a slot (every
  cluster), WIRE reconnects a slot; `lit_do_apply` does not tick, the
  caller steps next. It owns the DO node arena (`lit_donode`, chunked at
  `LIT_DO_CHUNK`), the generic `lit_search_run` host-callback search
  driver, the persistent cross-level session (`lit_search_new` /
  `lit_search_continue` / `lit_search_free`), the path-as-memory
  `lit_memory_search`, and the flattened `lit_tree` weight array
  (parent, the full DO, depth, plus the root machine state; every other
  state is replayed from its DO chain; it saves as a binary sidecar or
  emits as a static const C source). It has no game and no oracle; the
  caller supplies the machine, actions, keys, and the oracle. The session
  stores one node per intervention — parent index, the action, the host's
  key, the accumulated DO score g, depth, goal/dead/expanded — plus the
  seen hash table. Each node carries its dynamic DO score (the action's
  cost, accumulated along the path). There is no heuristic and no estimate
  of the goal: the goal is only the stopping condition. There is no open
  list: the frontier is every unexpanded, non-dead node, and the next node
  is the one with the largest score, chosen by a direct comparison. An
  optional `lit_host.seek(key)` hook lets a host restore a popped node in
  O(1) by its key; an optional `lit_host.choose` hook lets the host pick
  any node (jump/backtrack) from the read-only `lit_node_view` array, with
  the seen set bypassed. An optional `lit_host.score` hook is the global
  attention: the host fills one integer score per node view, the operator
  expands the largest by a direct comparison (dead nodes skipped, expanded
  nodes may be revisited, a chosen goal returns its path). Sessions persist as JSON or safetensors
  (`lit_search_save_json` / `lit_search_save_safetensors` and their
  loaders) so the next continue resumes the tree. The operator never
  interprets an action: a host action is a counterfactual intervention on
  its own machine. The search path, flattened, is the program: the
  actions from the root to a goal are exactly the program text.
- `dense.c/.h` — the dense body simulator: symbols × symbols × time.
  Nothing is materialized. Every cell is a node of a complete graph; no
  edge is stored, and a DO names a cell by its linear index and jumps
  there in O(1). The structural mask (cut) is a callback evaluated on
  demand; the body stores no per-cell state. The body is dense in names,
  sparse in memory: a search spends only the tree it walks.
- `lit_main.c` — the product's world main: the foolproof world interface.
  `lit [go [rows [cols]] | dense [x y z]]` exposes the world kind and
  shape (default go 19×19), creates the dense gel, and assembles the
  fixed LIT operator. The go world is {black,white} × {black,white} ×
  board_cells; the board cells are the orthogonal time axis. The search
  is global: the operator picks the next node from the whole tree, and
  the host never walks branches. As soon as a node reaches the last time
  slice it has stopped, and the player's IF runs at that moment. If it is
  not a win, the global search simply continues. Winning is not a search
  goal and never steers the search; change the one-line IF to change the
  win. The whole tree is saved as JSON/safetensors. LIT itself is not
  customized; hosts that provide their own main link the cores without
  this file.

## Working notes

- Keep host-only code out of `git`: `sandbox/` and `ClockNStone/` are
  gitignored on purpose. A host links the cores; it never copies them.
- The DO score is the only score. The operator never adds a size, depth,
  or count gate of its own.
- Selection is hard and integer: the host scores node views with
  `uint64_t`, the operator compares; no float, no softmax in the cores.
- The operator never interprets a symbol, a token, or an action. The host
  supplies frames, tokens, actions, and the oracle; no term type crosses
  the interface.
- The tree stores interventions, not states: the only machine state kept
  is the root, and a host restore is a replay of the path (`seek` is the
  O(1) shortcut).
- Open set is the product rule: one open step and one sampled action per
  expansion. A host must not add a nearest-neighbor match or a closed-set
  fallback; an unseen observation opens the search instead.
- The retired `lit/` tree (lambda, dream, react) is deleted for good; do
  not resurrect those files.
