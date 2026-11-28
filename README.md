# Lit

LIT: the brainless search operator. The product is the operator and its
DO tree, nothing above it.

## The two cores

### LITCORE — `lit/lit_core.c`, `lit/lit_core.h`

LITCORE is a brainless, hard-halting operator. It broadcasts the graph,
multiplies, reduces by strict-less weighted Hamming, rewires, and
repeats. It never interprets what a symbol or a program means.

- V/F state, the L mask, clusters.
- One tick applies F^64 (`LIT_FLAT=6`).
- `LIT_HALT=65`: a run is one tick with early halt, never more than 65
  even if asked.
- Do not change the semantics.

### Vanilla — `lit/lit_vanilla.c`, `lit/lit_vanilla.h`

Vanilla (原味搜索 / vanilla vanilla) is the DO operator, the discrete
search tree over LITCORE.

- A DO is one wire or one load.
- DFS enumerates the alphabet in canonical order; the tree is always
  kept and every visited structure is remembered (second-order memory).
- Every node carries its post-DO machine state (V, F, dist) in a state
  arena; a backtrack is a memcpy restore, not a path replay.
- One entry, no options. No heuristic, no model, no gradients.

## The ARC-AGI-3 driver — `lit/vanilla_arc.c`

`vanilla_arc` plays ARC-AGI-3 locally, with no REST and no network. It
forks a Python bridge that owns the SDK's local `EnvironmentWrapper`
(`Arcade(OFFLINE).make(game_id)`), and the C side owns the search.

Build:

```sh
cc -O2 -std=c11 -Wall -Wextra lit/vanilla_arc.c lit/lit_core.c \
   lit/lit_vanilla.c -o /tmp/vanilla_arc
```

Run:

```sh
/tmp/vanilla_arc ls20-9607627b [game_id ...]
```

The bridge needs the local `arc_agi` / `arcengine` SDK, `numpy`, and the
environment files under `/tmp/environment_files` (the path is compiled
into the bridge). One or more game ids may be given; the bridge hosts
one environment per game, and all games share one seen tree.

### Search

- Each ARC level is its own tree, rooted at the level's start. There is
  no depth parameter.
- A* with `g` = absolute action count and `J = w - g`, where `w = +1`
  WIN, `-1` GAME_OVER, `0` otherwise; `h = -w`, so `f = g - w`. With
  this consistent heuristic the first WIN popped is a shortest action
  sequence. For non-terminal states `w = 0`, so the frontier is ordered
  by depth: the search is shortest-first BFS until a win is in reach.
- The open list is a min-heap; the closed set is one shared seen memory
  keyed by `(game, frame, levels, state, actions)`.
- A WIN is returned before it can enter the seen memory: its observation
  is also the next level's root, which must stay expandable.

### Metal backend

- Every observation from the bridge carries the rendered 64x64 frame.
- The C side packs the frame into the LIT machine's V: 16 four-bit
  symbols per 64-bit word (256 words at 64x64), `bits=64`.
- The state key is the DO engine's mix64 fold over V, plus the game,
  level, state, and action list. Python does no hashing.
- An A* node is a `lit_donode` — the DO tree node — carrying the action,
  the parent link, the depth, and a `state_id` into a metal state arena.
  The arena stores a copy of the machine V for every node.
- The monitor is fed from the arena. Sandbox restores, path replays, and
  probe actions are never drawn.

### Restore and the no-RESET rule

- `K` records the level base (level index and score) and the root
  observation.
- `L` / `V` / `T` restore that base, rebuild the level from its clean
  state, and replay the node's game actions. `T` is the search's
  restore-only form and sends no frame; `V` sends one.
- At `K` the bridge checks whether `set_level` alone reproduces the root
  frame. If it does, restores use that fast path (~0.45 ms); otherwise
  they fall back to `level_reset` (~0.9 ms). This is a level-state
  rebuild, not a RESET action.
- RESET (`GameAction.RESET`, id 0) is never in the player's alphabet.
  The bridge filters it out of `available_actions` and refuses `A 0`;
  the search skips action 0 as a last guard. No committed sequence
  contains RESET.

### Monitor

A live truecolor half-block view of the main A* node on the alternate
screen of `/dev/tty`; the picture is downsampled to fit the terminal.
The screen shows only the node A* pops as best. The status bar shows the
game, level, absolute committed steps, node depth, state, wins, and the
metal state hash. Ctrl-C restores the terminal.

## Weights

After a level win the shortest action sequence is written to
`vanilla_weights_<game_id>.txt` in the current directory:

```
level <index> <count> <total> <a1> <a2> ...
```

`total` is the absolute accumulated step count after that level. At
game start the harness loads the file; if the current level has an
entry, the main process replays it from the level root and the level is
committed without blind search. A stale entry that fails to win is
discarded and the level is searched. After an A* win the entry is
overwritten and the optimal path is replayed on the main screen.

The weights are the frozen result of the search — the artifact to take
to a competition. They are run state, not source, and are not committed;
delete one to force a fresh search.

## Persisting the tree

The weights are the per-level shortest paths. The full search tree can
also be serialized as a flat C array for reuse and analysis:

```c
struct tree_header {
    uint32_t magic, version;
    uint32_t nodes, states, words;   /* words = n*k of the metal V */
    uint32_t level;
};

struct tree_node {
    uint32_t parent;     /* UINT32_MAX for the root */
    uint32_t action;
    uint32_t depth;
    uint32_t state_id;
    int8_t   obs_state;
    uint32_t levels, win_levels, n_actions;
    uint32_t actions[8];
    uint64_t frame_hash;
    double   f;
};

/* header, nodes[nodes], uint64_t states[states][words] */
```

This keeps the visited structure, not just the winning path, in one flat
C array: no Python object graph, no pointer chasing, and the metal frame
states are directly addressable. The weights format is the minimal form;
the tree array is the full form.

## Layout

```
lit/lit_core.c / .h      LITCORE operator
lit/lit_vanilla.c / .h   Vanilla DO tree
lit/vanilla_arc.c        ARC-AGI-3 A* driver + monitor
```

## Performance (LS20, this machine)

| item | cost |
| --- | --- |
| one action observation (step + render + frame hex + pipe) | ~0.28 ms |
| `T` restore visit (no frame) | ~0.52 ms |
| `V` restore visit (frame) | ~0.80 ms |
| fast level restore (`set_level`) | ~0.45 ms |
| safe level restore (`level_reset`) | ~0.9 ms |
| old per-visit `copy.deepcopy` | ~8.6 ms |

The per-visit deepcopy is gone. The remaining cost is the game's own
level rebuild and the rendered frame, which is the state key.
