#!/usr/bin/env python3
"""render_lerobot_sim.py — real LeRobot camera vs MuJoCo SO-100 sim.

Left: the real top camera of episode 22 of 00ri/so100_battery (LeRobot
v3 video, decoded over HTTP).  Right: the MuJoCo SO-100 model
(trs_so_arm100) driven by the same joint targets from the pretrained
tree.  Bottom: the joint targets.

The sim is a kinematic visualisation of the real joint targets, not a
calibrated digital twin: the SO-100 zero pose and gripper scale differ.

    MUJOCO_GL=cgl python3 demo/render_lerobot_sim.py
    # -> demo/lit_lerobot_sim.mp4
"""
import os
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

if sys.platform == "darwin":
    os.environ.setdefault("MUJOCO_GL", "cgl")
else:
    os.environ.setdefault("MUJOCO_GL", "osmesa")

from tree_io import (CKPT, REPO, SUB, chain_from, children_map,  # noqa: E402
                     load_snapshot)

OUT = os.path.join(HERE, "lit_lerobot_sim.mp4")
MODEL = os.path.join(HERE, "so_arm100", "scene.xml")
CAM_URL = ("https://huggingface.co/datasets/lerobot/community_dataset_v3/"
           "resolve/main/00ri/so100_battery/videos/"
           "observation.images.top/chunk-000/file-000.mp4")
EP_START_S = 11290 / 30.0          # episode 22 of the first subdataset
VIDEO_TOP = "observation.images.top"


def real_frames(url, start):
    import av
    c = av.open(url)
    c.seek(int(start * av.time_base), backward=True)
    stream = c.streams.video[0]
    for fr in c.decode(stream):
        t = fr.time if fr.time is not None else 0.0
        if t < start - 1e-3:
            continue
        yield fr.to_ndarray(format="rgb24")
    c.close()


def ctrl_from_action(a, model):
    c = np.zeros(6)
    c[:5] = np.radians(np.clip(
        a[:5],
        [-110.0, -190.0, -10.0, -95.0, -160.0],
        [110.0, 10.0, 180.0, 95.0, 160.0]))
    q5 = float(np.clip(a[5], 0.0, 35.682))
    c[5] = -0.174 + q5 / 35.682 * (1.75 + 0.174)
    return np.clip(c, model.actuator_ctrlrange[:, 0],
                   model.actuator_ctrlrange[:, 1])


def main():
    import av  # noqa: F401  (fail early if missing)
    import imageio
    import mujoco
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    snap = load_snapshot(CKPT)
    parent, g = snap["parent"], snap["g"]
    act_id, act_x = snap["act_id"], snap["act_x"]
    path = chain_from(children_map(parent), g, 22601)
    from lit_stream import make_codec
    codec, _info = make_codec(REPO, SUB)

    def code(i):
        return int(act_id[i]) | (int(act_x[i]) << 32)

    acts = np.array([codec.action_vec(code(i)) for i in path])
    n = len(acts)
    print("episode frames", n)

    model = mujoco.MjModel.from_xml_path(MODEL)
    data = mujoco.MjData(model)
    data.qpos[:] = ctrl_from_action(acts[0], model)
    data.ctrl[:] = ctrl_from_action(acts[0], model)
    mujoco.mj_forward(model, data)

    renderer = mujoco.Renderer(model, 480, 640)
    cam = mujoco.MjvCamera()
    cam.lookat[:] = [0.10, 0.0, 0.13]
    cam.distance = 0.80
    cam.azimuth = 45
    cam.elevation = -22
    nsub = max(1, int(round((1.0 / 30.0) / model.opt.timestep)))

    real_gen = real_frames(CAM_URL, EP_START_S)
    last_real = np.zeros((480, 640, 3), dtype=np.uint8)

    fig = plt.figure(figsize=(12, 9), dpi=100)
    fig.subplots_adjust(left=0.03, right=0.97, bottom=0.04, top=0.93)
    ax_real = fig.add_axes([0.03, 0.46, 0.44, 0.44])
    ax_sim = fig.add_axes([0.53, 0.46, 0.44, 0.44])
    ax_curve = fig.add_axes([0.08, 0.05, 0.86, 0.30])
    ax_real.set_axis_off()
    ax_sim.set_axis_off()
    ax_real.set_title("LeRobot real top camera · episode 22", fontsize=10)
    ax_sim.set_title("MuJoCo SO-100 · same joint targets", fontsize=10)
    im_real = ax_real.imshow(last_real)
    im_sim = ax_sim.imshow(np.zeros((480, 640, 3), dtype=np.uint8))
    ax_curve.plot(acts[:, :5], linewidth=1.0)
    ax_curve.set_xlim(0, n - 1)
    ax_curve.set_xlabel("frame")
    ax_curve.set_ylabel("joint target (deg)")
    ax_curve.grid(True, alpha=0.25)
    ax_curve.legend(["q0", "q1", "q2", "q3", "q4"], fontsize=7,
                    loc="upper right")
    vline = ax_curve.axvline(0, color="k", linewidth=1.0)
    fig.suptitle("LITOperator · real LeRobot camera + MuJoCo SO-100",
                 fontsize=12)

    writer = imageio.get_writer(OUT, fps=30, codec="libx264", quality=8,
                                macro_block_size=None)
    try:
        for k in range(n):
            try:
                last_real = next(real_gen)
            except StopIteration:
                pass
            data.ctrl[:] = ctrl_from_action(acts[k], model)
            for _ in range(nsub):
                mujoco.mj_step(model, data)
            renderer.update_scene(data, camera=cam)
            sim = renderer.render()
            im_real.set_data(last_real)
            im_sim.set_data(sim)
            vline.set_xdata([k, k])
            fig.canvas.draw()
            buf = np.asarray(fig.canvas.buffer_rgba())[:, :, :3]
            writer.append_data(buf)
            if k % 50 == 0:
                print("frame", k, "/", n, flush=True)
    finally:
        writer.close()
        renderer.close()
    print("saved", OUT, os.path.getsize(OUT))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
