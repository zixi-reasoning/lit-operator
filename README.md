# LITOperator

**Li Tsz-Kai's Typeball Operator** — the exact robot model and robot
world model.

LITOperator is one small, brainless, integer-only operator with two
faces: a **robot model** that turns an observation and an instruction
into exact action, and a **robot world model** that stores what actions
do as one persistent causal tree. It does not predict a distribution;
it searches. It does not diffuse; it decides. One C core, one tree, one
16-hex wire format.

---

## 1. One model, two faces

A world is a state space, an action space, and a transition. A robot is
a body that lives in it. LITOperator is both the model of the robot and
the model of its world:

- **robot model** — observation + instruction → action. The observation
  is a 64-slot u64 key (camera hashes, proprio, instruction hash); the
  action is an opaque 64-bit code; the judge is one IF. The drive host
  returns the first action of the path that passes the judge.
- **world model** — the tree is the world. Every node is a causal edge:
  parent, action, resulting key, DO score, goal/dead. The next state is
  the action target (kinematic) or the bound world's step.
- **exact** — integer state, action, and score; 16 hex digits on the
  wire; deterministic; one rollout never exceeds 65 ticks.
- **no estimate** — there is no nearest-neighbor guess, no softmax, no
  diffusion sample. An observation the tree has not seen opens the
  search set; it is not replaced by a nearest demo.

The operator never interprets a symbol, a joint, a task, or a language.
The host supplies the world; the operator supplies the exact search. The
search path, flattened, is the program.

## 2. Open set everywhere

Closed-set training makes a narrow tree. LIT opens the search set at
every stage:

- **data ingestion** — every observed edge is paired with one freshly
  sampled counterfactual action. The next state is the action target
  itself (kinematic world model), encoded with the same 16-hex codec.
  One open step per edge; the tree grows states the data never showed.
- **self-bootstrapping** — every expansion samples one new DO. The action
  set itself opens; the tree grows without a body.
- **inference** — root = the current observation key; actions = the
  tree's children + one sampled action; expand = the kinematic or bound
  world step; judge = the task's IF. The first action of the found path
  drives. If no action passes, the host returns `None`; it does not
  fabricate one.
- **one step, one action** — breadth, not depth. A deep synthetic
  rollout compounds model error; one open neighbor per edge keeps the
  tree anchored to the data manifold and keeps growth linear.

## 3. The tree

- one flat node per intervention: parent, action, key, g, depth,
  goal/dead, child links;
- the frontier is a max-heap: largest score, ties earlier, O(log n);
- the edge index is C-side: Python streams, the tree remembers;
- ~68 bytes per node; one-step open is about 2× the data edges;
  20M edges ≈ 1.4 GB; 100M ≈ 6.8 GB;
- the tree persists as JSON or safetensors; a progress sidecar records
  the last subdataset so the next run resumes there.

## 4. What it eats

LeRobot v3 datasets, streamed over HTTPS, never written to disk. The
product corpus is `lerobot/community_dataset_v3`: 791 datasets across
46 robot types and 25.97M frames on the card (the repository currently
serves 1,755 `<contributor>/<dataset>` roots). LeRobot already names and
tokenizes every feature; one glue layer (`lit_codec.FeatureCodec`)
translates all of it into 16-hex u64 codes:

- `meta/info.json`, `meta/stats.json`, `meta/tasks.parquet`,
  `meta/episodes/*.parquet`, `data/*.parquet`;
- state, action, cameras/video, text/instruction, effort, reward, GPS,
  IMU, wheel RPMs: numeric dims get one u64 slot each; a camera gets one
  8×8 hard-hash slot; an instruction gets one hash slot; the action gets
  one packed u64 code;
- the raw video is never downloaded whole and never decoded for the
  feed: the MP4 sample table (`stsz`/`stco`/`stsc`) is the address map,
  each frame hashes its compressed sample bytes over HTTP Range, and
  `from_timestamp` gives the episode offset;
- every frame is one causal edge; the episode end is the judge.

## 5. Checkpoints

A full pass writes `community_open.json` and `community_open.safetensors`
(every `--checkpoint-every` minutes and at exit) plus
`community_open.progress`. Resume from the shorter safetensors file:

```sh
python lit_pretrain.py --minutes 0 --datasets lerobot/community_dataset_v3 \
    --community --checkpoint-every 10 --out community_open \
    --resume community_open.safetensors
```

The progress sidecar supplies `--start-root` automatically. Resume is at
subdataset granularity: the interrupted subdataset restarts from its
first episode, earlier subdatasets are not replayed.

## 6. Quick start

Build the product core:

```sh
clang -O2 -std=c11 -Wall -Wextra -Ilit_operator -fsyntax-only lit_operator/*.c
clang -O2 -std=c11 -Wall -Wextra -Ilit_operator lit_operator/*.c -o lit
./lit go 19
```

Train the robot world model on the community corpus (host adapter,
outside the product tree; stream, no disk; one open step, one action):

```sh
cd sandbox/lerobot_host
python lit_pretrain.py \
    --minutes 0 \
    --datasets lerobot/community_dataset_v3 \
    --community \
    --checkpoint-every 10 \
    --out community_open
```

The drive host is the robot model. It roots a search at the current
observation and samples one open action per decision:

```sh
python lit_drive.py --demo     # synthetic judge, one-step open search
```

On a real robot the host binds a world:

```python
world.step(words, code) -> (next_words, success)
```

`success` is the task's one-line IF. The first action of the found path
drives the arm; no path means no action.

## 7. The machine

The product is a robot model, not a vendor SDK. The probes are:

- the EarthRover Mini Plus: `linear_velocity` / `angular_velocity` in
  [-1, 1], 22 telemetry floats, front/rear cameras, Frodobots SDK;
- an SO-100 / SO-101 arm: 6 joint targets + gripper, LeRobot datasets;
- the judge: a GPS target, a task IF, or the simulator's success.

A car or an arm is a probe, not the brain. The tree is the brain.

## 8. The standard

- the product tree is C only: no Python, no harness, no agent wrapper;
- host adapters live outside the product tree and link the cores;
- the wire format is 16-hex u64; the tree is JSON/safetensors;
- the data format is LeRobot v3; the robot interface is LeRobot;
- open-set ingestion, open-set self-bootstrapping, open-set inference;
  one open step, one sampled action;
- the operator is small; the data and the robot are industrial.

## The name

Li Tsz-Kai's Typeball Operator. A typeball is a small interchangeable
sphere that carries an entire alphabet and types it precisely: change
the ball, change the world; keep the machine, keep the exactness.
LITOperator is that ball for robot worlds: one small operator, every
world's alphabet, exact action.

---

*The operator is small. The world is the tree. The search is exact.*
