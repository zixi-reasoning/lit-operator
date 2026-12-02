---
license: mit
pipeline_tag: robotics
tags:
- robotics
- robot-learning
- robot-world-model
- world-model
- imitation-learning
- lerobot
- so101
- earthrover
- exact-control
datasets:
- lerobot/community_dataset_v3
---

# LITOperator

LITOperator is an exact robot model and robot world model. It is a
small, brainless, integer-only operator that turns an observation and
an instruction into an exact action, and stores what actions do as one
persistent causal tree. It does not predict a distribution; it searches.
It does not diffuse; it decides. One C core, one tree, one 16-hex wire
format.

The model has two faces. The **robot model** reads a 64-slot u64 state
(camera hashes, proprio, instruction hash), opens the search set, and
returns the first action of a path that passes the task's one-line IF.
The **robot world model** is the tree: every node is a causal edge
(parent, action, resulting key, DO score, goal/dead), and the next state
is the action target (kinematic) or the bound world's step.

The product core is `lit_operator/` (C only). Host adapters live in
`sandbox/lerobot_host/` and link the core; they are never copied into
it. The demo is `demo/demo.py`.

![LITOperator architecture](LITOperator_architecture.png)

## Observation and action contract

- **Observation** — 64 u64 slots. Numeric dims take one slot each, raw
  IEEE-754 bits, no normalization. A camera takes one 8×8 hard-hash slot.
  An instruction takes one hash slot. The state key is 128 bits.
- **Action** — one packed u64. Each dim is hard-quantized from the
  dataset's `min`/`max`; a 6-dim SO-101 arm uses 10 bits per dim.
- **Judge** — one line of IF at the halt. Win stops, non-win continues.
- **Open set** — one open step, one sampled action per decision. There
  is no nearest-neighbor estimate and no closed-set fallback. If no
  action passes the judge, the host returns `None`; it never fabricates
  an action.
- **Determinism** — integer state, action, and score; seeded sampling;
  the same observation and tree give the same decision.

## Open-set training

Closed-set training makes a narrow tree. Every stage opens the search
set:

- **data ingestion** — every observed edge is paired with one sampled
  counterfactual action; the next state is the action target itself,
  encoded with the same codec. One open step per edge; the tree grows
  states the data never showed.
- **self-bootstrapping** — every expansion samples one new DO; the action
  set itself opens.
- **inference** — root = the current observation key; actions = the
  tree's children + one sampled action; expand = the world step or the
  kinematic rule; judge = the task IF; the first action drives.

One step, one action is deliberate: breadth, not depth. A deep synthetic
rollout compounds model error; one open neighbor per edge keeps the tree
anchored to the data manifold and keeps growth linear.

## Calibration and normalization

- State slots are the raw IEEE-754 bit pattern. No range, no rounding,
  no normalization.
- Action bins use the dataset's `meta/stats.json` min/max and truncation,
  never rounding.
- Camera slots use one channel, an 8×8 grid, and a hard threshold of
  128. No pooling, no channel mean.
- Video is never decoded for the feed: the MP4 sample table
  (`stsz`/`stco`/`stsc`) gives each frame's compressed bytes, which are
  hashed over HTTP Range. The drive host may hash live pixels with the
  same 8×8 code.
- The tree stores interventions, not states. The only machine state kept
  is the root; a host restore is a replay of the path.

## Training data

The corpus is [`lerobot/community_dataset_v3`](https://huggingface.co/datasets/lerobot/community_dataset_v3):
791 datasets across 46 robot types and 25.97M frames on the card (the
repository currently serves 1,755 `<contributor>/<dataset>` roots). The
stream is HTTPS-only; nothing is written to disk. Features include
state, action, cameras/video, text/instruction, effort, reward, GPS, IMU,
and wheel RPMs. Simulation corpora are excluded.

Every frame is one causal edge. The episode end is the judge.

## Weights

The released checkpoint is
`weights/LITOperator-community_open_pretrain.safetensors`: 535,140 nodes,
267,799 open, after reaching the subdataset
`1g0rrr/demo2_upart_peeloff`. Load it with
`lit_search_load_safetensors` in C, or inspect/play it with
`demo/tree_io.py` and `demo/render_arm_3d.py`. The tree is append-only:
node indices are stable across snapshots. Duplicate keys are intentional
in an open-set tree (a sampled counterfactual can land on a seen state).

## Repository layout

| path | role |
| --- | --- |
| `lit_operator/lit_core.c` | LITCORE: transfer, strict-less weighted Hamming reduce, rewire; one tick = F^64; hard halt 65. |
| `lit_operator/lit_operator.c` | the DO search: one node per intervention, a flat causal tree, a max-heap frontier, persistent sessions, JSON/safetensors checkpoints. |
| `lit_operator/dense.c` | the dense body: symbols × symbols × time, zero materialization. |
| `lit_operator/lit_main.c` | the product world main (`./lit go 19`, `./lit dense ...`). |
| `sandbox/lerobot_host/` | the LeRobot host: codec, stream, pretraining, drive host, self-loop. |
| `demo/demo.py` | one open-set decision on a synthetic world. |
| `demo/render_arm_3d.py` | a smooth SO-100 episode from a pretrained tree, dark 3D orthographic view. |
| `demo/render_lerobot_sim.py` | real LeRobot top camera next to a MuJoCo SO-100 simulation, same joint targets. |
| `demo/so_arm100/` | the MuJoCo Menagerie SO-100 model (Apache-2.0). |
| `weights/` | the released causal tree checkpoint (safetensors) and its progress label. |

## Usage

Build the C core and the host library:

```sh
make lib        # sandbox/lerobot_host/liblit.dylib (macOS) or liblit.so (Linux)
make product    # ./lit
./lit go 19
```

Run the one-step open-set demo:

```sh
make demo
```

Render a smooth episode from a pretrained tree (the checkpoint is
produced by the training command below and is not stored in git).  The
selected episode sweeps the base yaw 92.7° with low jerk; the view is a
dark 3D orthographic frame (base yaw q0 around z, q1..q4 the pitch
chain):

```sh
python3 demo/render_arm_3d.py
# -> demo/lit_arm_control_3d.mp4
```

![LITOperator 3D control](demo/lit_arm_control_3d.gif)

<video controls autoplay loop muted playsinline width="100%"
       src="demo/lit_arm_control_3d.mp4"></video>

[Open the 3D control video](demo/lit_arm_control_3d.mp4)

Real LeRobot camera + MuJoCo SO-100 simulation (episode 22 of
`00ri/so100_battery`, same joint targets).  The camera is the actual
LeRobot v3 video; the simulation is the MuJoCo Menagerie SO-100 model:

```sh
pip install mujoco   # MuJoCo simulation demo
MUJOCO_GL=cgl python3 demo/render_lerobot_sim.py
# -> demo/lit_lerobot_sim.mp4
```

![Real LeRobot camera and MuJoCo SO-100](demo/lit_lerobot_sim.gif)

[Open the real+sim video](demo/lit_lerobot_sim.mp4)

Train the robot world model on the community corpus (one open step, one
action per edge):

```sh
cd sandbox/lerobot_host
python3 lit_pretrain.py \
    --minutes 0 \
    --datasets lerobot/community_dataset_v3 \
    --community \
    --checkpoint-every 10 \
    --out community_open
```

Checkpoints are `community_open.json` and `community_open.safetensors`,
plus `community_open.progress`. Resume from the safetensors file:

```sh
python3 lit_pretrain.py --minutes 0 \
    --datasets lerobot/community_dataset_v3 --community \
    --checkpoint-every 10 --out community_open \
    --resume community_open.safetensors
```

The drive host is the robot model:

```python
from lit_drive import act

action, rc, path_len = act(codec, frame, judge=judge)
# action is None when no one-step open path passes the judge
```

On a real robot, bind a world:

```python
world.step(words, code) -> (next_words, success)
```

`success` is the task's IF. The first action of the found path drives
the arm.

## Documentation

- Product core: [`lit_operator/`](lit_operator/)
- LeRobot host: [`sandbox/lerobot_host/`](sandbox/lerobot_host/)
- Demo: [`demo/demo.py`](demo/demo.py)

## Out-of-scope use

- No safety certification. Joint targets are unbounded by the model;
  velocity, force, workspace, and hardware-stop limits must be enforced
  by the robot controller.
- No operation near people, animals, or property without an independent
  safety layer.
- No high-risk, legal, medical, or employment decisions.
- No surveillance, harassment, or harm to minors.
- No use outside the licenses of the datasets and robot hardware.

## Responsible AI development

LITOperator is a research operator, not a certified controller. The tree
is inspectable and every decision is a path; still, a path that passed
the judge is not a guarantee about the physical world. Keep the judge
honest, keep the hardware limits external, and test on the real machine.

## License

MIT. See [`LICENSE`](LICENSE).

## Trademarks and IP

LeRobot, Hugging Face, SO-101, and EarthRover are the property of their
respective owners. This project is not endorsed by them.

## Citation

```bibtex
@misc{litoperator2026,
  author = {Li, Zixi},
  title  = {LITOperator: the exact robot model and robot world model},
  year   = {2026},
  url    = {https://github.com/zixi-reasoning/lit-arch}
}
```

---

*The operator is small. The world is the tree. The search is exact.*
