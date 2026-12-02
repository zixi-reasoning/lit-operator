# LITOperator

**Li Tsz-Kai's Typeball Operator** — the exact world robot operator.

LITOperator is a small, brainless, integer-only operator that turns a
world into exact action. It does not predict; it searches. It does not
diffuse; it decides. One small C core, one persistent causal tree, one
16-hex wire format: the operator eats industrial robot data and emits
exact control.

---

## 1. A world robot operator

A world is a state space, an action space, and a transition. A robot is
a body that lives in it. LITOperator is the operator between them:

- **state** — a canonical 64-slot u64 key (16 hex digits);
- **action** — an opaque 64-bit code (16 hex digits);
- **transition** — the world's tick, the real robot, or the causal edge
  in the tree;
- **judge** — one line of IF at the halt (win / task complete / done).

The operator never interprets a symbol, a joint, a task, or a language.
The host supplies the world; the operator supplies the exact search. The
search path, flattened, is the program.

The product core is `lit_operator/`:

| file | role |
| --- | --- |
| `lit_core.c/.h` | LITCORE: the algebraic executor. transfer → strict-less weighted Hamming reduce → rewire; one tick = F^64; hard halt 65. |
| `lit_operator.c/.h` | the DO counterfactual search: one node per intervention, a flat causal tree, a max-heap frontier, a persistent session. |
| `dense.c/.h` | the dense body: symbols × symbols × time, zero materialization, O(1) cell jumps. |
| `lit_main.c` | the foolproof world main (`lit go 19`, `lit dense ...`). |

## 2. Self-play has no body

The self-loop does not need a body. The brain plays itself:

- the tree is the world; the counterfactual edges are the moves;
- every edge is a legal causal transition; recombining two paths at the
  same state key yields a legal counterfactual trajectory;
- the judge is one line at the halt; a win stops, a non-win continues;
- the loop runs for hours, and the tree is the only thing that grows.

This is AlphaGo's shape without a board and without a body: the operator
searches itself, the judge is the only oracle, and every generated datum
is legal by construction. A car body can probe the tree, but a body also
constrains the self-search; the brain's self-play is the mainline. The
car is optional. The brain is not.

## 3. Why exact

- integer-only: u64 state, u64 action, u64 score; no float, no softmax;
- hard halt: one rollout never exceeds 65 ticks;
- deterministic: the same tree and the same judge give the same plan;
- verifiable: the plan is a path; every node is a causal edge; the judge
  is one IF;
- no diffusion ambiguity: the operator does not sample a blurry action;
  it returns the exact path that passed the judge.

This is why the robot benchmark is the natural next step: exact control
is not a distribution to be sampled; it is a path to be found. The
operator is built to top exact-control benchmarks, and the public run is
the next step.

## 4. What it eats

LeRobot v3 real-robot datasets, streamed over HTTPS, never written to
disk. LeRobot already names and tokenizes every feature; one glue layer
(`lit_codec.FeatureCodec`) translates all of it into 16-hex u64 codes:

- `meta/info.json`, `meta/stats.json`, `meta/tasks.parquet`, `data/*.parquet`;
- state, action, cameras/video, text/task, effort, reward, GPS, IMU,
  wheel RPMs, and every other feature the dataset declares: numeric dims
  get one u64 slot each; a camera gets one 8x8 ahash slot; a task gets
  one hash slot; the action gets one packed u64 code;
- the raw video is never stored and never downloaded whole: the MP4
  sample table (`stsz`/`stco`/`stsc`) is the address map, each frame
  hashes its compressed sample bytes over HTTP Range, and the
  per-episode `from_timestamp` gives the sample offset;
- every frame is one causal edge; the episode end is the judge.

The menu is the whole `lerobot` real-robot org: SO-100/101, ALOHA, Koch,
Piper, UMI, DROID, ABC, the OXE datasets, and more. Simulation corpora
are excluded: the operator is trained on the world, not on a toy.

## 5. The tree

- one flat node per intervention: parent, action, key, g, depth, judge,
  child links;
- the frontier is a max-heap: largest score, ties earlier, O(log n);
- the edge index is C-side: Python streams, the tree remembers;
- ~68 bytes per node; 20M edges ≈ 1.4 GB; 100M ≈ 6.8 GB. A laptop can
  hold a robot's mechanical knowledge;
- the tree persists as safetensors/JSON; a continue resumes it.

## 6. Quick start

Build the product core:

```sh
clang -O2 -std=c11 -Wall -Wextra -Ilit_operator -fsyntax-only lit_operator/*.c
clang -O2 -std=c11 -Wall -Wextra -Ilit_operator lit_operator/*.c -o lit
./lit go 19
```

Pretrain the brain on real robot data (host adapter, outside the product
tree; stream, no disk):

```sh
cd sandbox/lerobot_host
/opt/homebrew/Caskroom/miniconda/base/bin/python lit_pretrain.py \
    --minutes 120 --checkpoint-every 10
```

The 2-hour run is a slice; 8 hours is fine. `--resume pretrain.json`
continues the tree. The output is the tree, not a checkpoint of weights.

## 7. The machine

The real machine is the EarthRover Mini Plus, a Mecanum car:

- action: `linear_velocity`, `angular_velocity` in [-1, 1];
- observation: 22 telemetry floats + front/rear cameras;
- bridge: LeRobot `EarthRoverMiniPlus` + the Frodobots SDK;
- judge: a GPS target or the task's success IF.

The car is a probe, not the brain. LIBERO is a test bed, not the
product. The operator's self-play does not need either.

## 8. The standard

- the product tree is C only: no Python, no harness, no agent wrapper;
- host adapters live outside the product tree and link the cores;
- the wire format is 16-hex u64; the tree is safetensors/JSON;
- the data format is LeRobot v3; the robot interface is LeRobot;
- the operator is small; the data and the robot are industrial.

## The name

Li Tsz-Kai's Typeball Operator. A typeball is a small interchangeable
sphere that carries an entire alphabet and types it precisely: change
the ball, change the world; keep the machine, keep the exactness.
LITOperator is that ball for worlds: one small operator, every world's
alphabet, exact action.

---

*The operator is small. The world is the data. The search is exact.*
