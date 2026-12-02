#!/usr/bin/env python3
"""render_arm_3d.py — the pretrained tree in a 3D orthographic view.

Same checkpoint and path as render_arm.py, but the arm lives in a 3D
orthographic frame: base yaw q0 turns the arm around z, q1..q4 form the
pitch chain.  Solid: the tree's data path.  Dashed: an open node (g > 0),
the sampled counterfactual.  Right panel: the joint targets.

    python demo/render_arm_3d.py
    # -> demo/lit_arm_control_3d.mp4
"""
import os
import shutil
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.dirname(HERE))

from render_arm import (CKPT, LINK, REPO, SUB, data_path,  # noqa: E402
                        load_snapshot)

ROOT = os.path.dirname(HERE)
OUT = os.path.join(HERE, "lit_arm_control_3d.mp4")


def fk3(a):
    """3D arm: yaw q0 around z, pitch chain q1..q4."""
    q = np.radians(np.asarray(a[:5], dtype=np.float64))
    yaw = q[0] if len(q) > 0 else 0.0
    ang = q[1] if len(q) > 1 else 0.0
    r, z = 0.0, 0.02
    pts = [(0.0, 0.0, z)]
    for i in range(4):
        if i > 0 and i + 1 < len(q):
            ang += q[i + 1]
        r += LINK[i] * np.cos(ang)
        z += LINK[i] * np.sin(ang)
        pts.append((r * np.cos(yaw), r * np.sin(yaw), z))
    return np.asarray(pts)


def draw_arm(ax, a, ghost=False):
    pts = fk3(a)
    style = "--" if ghost else "-"
    color = "#1c7ed6" if ghost else "#d9480f"
    alpha = 0.40 if ghost else 1.0
    ax.plot(pts[:, 0], pts[:, 1], pts[:, 2], style, color=color,
            linewidth=3, alpha=alpha)
    if not ghost:
        tip = pts[-1]
        d = pts[-1] - pts[-2]
        side = np.array([-d[1], d[0], 0.0])
        side = side / (np.linalg.norm(side) + 1e-9)
        q5 = float(a[5]) if len(a) > 5 else 0.0
        spread = 0.018 if q5 > 0.5 else 0.007
        for s in (-1, 1):
            ax.plot([tip[0], tip[0] + s * spread * side[0]],
                    [tip[1], tip[1] + s * spread * side[1]],
                    [tip[2], tip[2] + s * spread * side[2]],
                    "-", color="#343a40", linewidth=2)


def main():
    tmp = "/tmp/lit_ckpt_3d.safetensors"
    shutil.copyfile(CKPT, tmp)
    snap = load_snapshot(tmp)
    parent, g = snap["parent"], snap["g"]
    act_id, act_x = snap["act_id"], snap["act_x"]
    print("tree nodes", len(parent))

    path, children = data_path(parent, g)
    from lit_stream import make_codec
    codec, _info = make_codec(REPO, SUB)
    root_open = [c for c in children.get(0, []) if int(g[c]) > 0]
    if not root_open:
        root_open = [int(i) for i in np.nonzero(g > 0)[0][:2000]]
    print("data path", len(path), "open ghost nodes", len(root_open))

    def code(i):
        return int(act_id[i]) | (int(act_x[i]) << 32)

    data_acts = np.array([codec.action_vec(code(i)) for i in path])
    ghost_acts = np.array([codec.action_vec(code(i)) for i in root_open])
    eef = np.array([fk3(a)[-1] for a in data_acts])

    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    from matplotlib.animation import FFMpegWriter

    stride = max(1, len(path) // 240)
    frames = list(range(0, len(path), stride))
    fig = plt.figure(figsize=(11, 5.4))
    ax = fig.add_subplot(121, projection="3d")
    ax2 = fig.add_subplot(122)

    def update(k):
        ax.cla()
        ax.set_proj_type("ortho")
        ax.view_init(elev=22, azim=-55)
        ax.set_xlim(-0.38, 0.38)
        ax.set_ylim(-0.38, 0.38)
        ax.set_zlim(0.0, 0.5)
        ax.set_box_aspect((1, 1, 1.2))
        ax.set_xlabel("x")
        ax.set_ylabel("y")
        ax.set_zlabel("z")
        ax.grid(True, alpha=0.3)
        ax.plot([0], [0], [0], "ko", markersize=4)
        ax.plot(eef[:k + 1, 0], eef[:k + 1, 1], eef[:k + 1, 2],
                "-", color="#adb5bd", linewidth=1.0, alpha=0.8)
        draw_arm(ax, data_acts[k])
        draw_arm(ax, ghost_acts[k % len(ghost_acts)], ghost=True)
        ax.set_title("3D orthographic: data (solid) + open (dashed)",
                     fontsize=10)

        ax2.cla()
        ax2.plot(data_acts[:, :5], linewidth=1.0)
        ax2.axvline(k, color="k", linewidth=1.0)
        ax2.set_xlabel("frame")
        ax2.set_ylabel("deg")
        ax2.set_title("joint targets (deg)", fontsize=10)
        ax2.grid(True, alpha=0.25)
        ax2.legend(["q0", "q1", "q2", "q3", "q4"], fontsize=7,
                   loc="upper right")
        fig.suptitle("LITOperator — pretrained tree (3D ortho)  frame %d/%d"
                     % (k, len(path) - 1), fontsize=10)
        return []

    anim = matplotlib.animation.FuncAnimation(
        fig, update, frames=frames, interval=1000 // 30, blit=False)
    anim.save(OUT, writer=FFMpegWriter(fps=30, bitrate=2400), dpi=110)
    print("saved", OUT, os.path.getsize(OUT))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
