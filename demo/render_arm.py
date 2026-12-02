#!/usr/bin/env python3
"""render_arm.py — play the pretrained tree on an SO-100 arm.

Loads the safetensors snapshot directly with numpy (the C loader rejects
checkpoints with duplicate keys, which an open-set tree produces), walks
the first data path from the root (children with g == 0), and renders
the arm.  At every step an open node (g > 0, the sampled counterfactual)
is drawn as a dashed ghost: that is the extrapolation.

    python demo/render_arm.py
    # -> demo/lit_arm_control.mp4
"""
import json
import os
import struct
import sys

import numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "sandbox", "lerobot_host"))

from lit_stream import make_codec  # noqa: E402

CKPT = os.path.join(ROOT, "sandbox", "lerobot_host",
                    "community_open_pretrain.safetensors")
OUT = os.path.join(ROOT, "demo", "lit_arm_control.mp4")
REPO = "lerobot/community_dataset_v3"
SUB = "00ri/so100_battery"

_DT = {"U32": "<u4", "U64": "<u8", "U8": "u1"}
LINK = (0.10, 0.12, 0.12, 0.08)


def load_snapshot(path):
    with open(path, "rb") as f:
        hlen = struct.unpack("<Q", f.read(8))[0]
        hdr = json.loads(f.read(hlen))
        data = f.read()

    def tensor(name):
        h = hdr[name]
        dt = _DT[h["dtype"]]
        a, _b = h["data_offsets"]
        n = int(np.prod(h["shape"]))
        return np.frombuffer(data, dtype=dt, count=n, offset=a).reshape(
            h["shape"])

    return {k: tensor(k) for k in hdr if k != "__metadata__"}


def data_path(parent, g, limit=4000):
    children = {}
    for i in range(1, len(parent)):
        children.setdefault(int(parent[i]), []).append(i)
    cur = 0
    path = []
    for _ in range(limit):
        ch = children.get(cur, [])
        data = [c for c in ch if int(g[c]) == 0]
        if not data:
            break
        nxt = min(data)
        path.append(nxt)
        cur = nxt
    return path, children


def fk(a):
    """Side-view 5-link arm; q1..q4 are the pitch chain, q0 is yaw."""
    q = np.radians(np.asarray(a[:5], dtype=np.float64))
    ang = q[1] if len(q) > 1 else 0.0
    x, y = 0.0, 0.0
    pts = [(x, y)]
    for i in range(4):
        if i > 0 and i + 1 < len(q):
            ang += q[i + 1]
        x += LINK[i] * np.cos(ang)
        y += LINK[i] * np.sin(ang)
        pts.append((x, y))
    return np.asarray(pts)


def draw_arm(ax, a, ghost=False):
    pts = fk(a)
    style = "--" if ghost else "-"
    color = "#1c7ed6" if ghost else "#d9480f"
    alpha = 0.45 if ghost else 1.0
    ax.plot(pts[:, 0], pts[:, 1], style, color=color, linewidth=3,
            alpha=alpha)
    if not ghost:
        tip = pts[-1]
        q5 = float(a[5]) if len(a) > 5 else 0.0
        spread = 0.018 if q5 > 0.5 else 0.007
        ang = np.arctan2(pts[-1, 1] - pts[-2, 1],
                         pts[-1, 0] - pts[-2, 0])
        for s in (-1, 1):
            ax.plot([tip[0], tip[0] + spread * np.cos(ang + s * 0.5)],
                    [tip[1], tip[1] + spread * np.sin(ang + s * 0.5)],
                    "-", color="#343a40", linewidth=2)


def main():
    import shutil
    tmp = "/tmp/lit_ckpt.safetensors"
    shutil.copyfile(CKPT, tmp)
    snap = load_snapshot(tmp)
    parent, g = snap["parent"], snap["g"]
    act_id, act_x = snap["act_id"], snap["act_x"]
    n = len(parent)
    print("tree nodes", n)

    path, children = data_path(parent, g)
    codec, _info = make_codec(REPO, SUB)
    root_open = [c for c in children.get(0, []) if int(g[c]) > 0]
    if not root_open:
        root_open = [int(i) for i in np.nonzero(g > 0)[0][:2000]]
    print("data path", len(path), "open ghost nodes", len(root_open))

    def code(i):
        return int(act_id[i]) | (int(act_x[i]) << 32)

    data_acts = np.array([codec.action_vec(code(i)) for i in path])
    ghost_acts = np.array([codec.action_vec(code(i)) for i in root_open])

    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    from matplotlib.animation import FFMpegWriter

    stride = max(1, len(path) // 240)
    frames = list(range(0, len(path), stride))
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(10, 5))

    def update(k):
        ax1.cla()
        ax1.set_xlim(-0.38, 0.38)
        ax1.set_ylim(-0.38, 0.38)
        ax1.set_aspect("equal")
        ax1.grid(True, alpha=0.25)
        ax1.plot([0], [0], "ko", markersize=5)
        draw_arm(ax1, data_acts[k])
        draw_arm(ax1, ghost_acts[k % len(ghost_acts)], ghost=True)
        ax1.set_title("SO-100 control: tree data (solid) + open (dashed)",
                      fontsize=10)

        ax2.cla()
        ax2.plot(data_acts[:, :5], linewidth=1.0)
        ax2.axvline(k, color="k", linewidth=1.0)
        ax2.set_title("joint targets (deg)", fontsize=10)
        ax2.set_xlabel("frame")
        ax2.set_ylabel("deg")
        ax2.grid(True, alpha=0.25)
        ax2.legend(["q0", "q1", "q2", "q3", "q4"], fontsize=7, loc="upper right")

        fig.suptitle("LITOperator — pretrained tree  frame %d/%d"
                     % (k, len(path) - 1), fontsize=10)
        return []

    anim = matplotlib.animation.FuncAnimation(
        fig, update, frames=frames, interval=1000 // 30, blit=False)
    writer = FFMpegWriter(fps=30, bitrate=2400)
    anim.save(OUT, writer=writer, dpi=110)
    print("saved", OUT, os.path.getsize(OUT))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
