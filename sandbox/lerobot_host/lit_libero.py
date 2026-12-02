#!/usr/bin/env python3
"""lit_libero.py — LIBERO arm adapter for the LIT DO search operator.

The operator is the product core (liblit.dylib / liblit.so).  This file
is only the host: it names the world (one LIBERO task), supplies the
action space (one 7-dim grid per robot), encodes a canonical task-space
state key, and runs the one-line success judge at the halt.

The operator never sees a robot, a joint, or a task.  The action space
lives here and can change per robot; the tree stores only lit_action
and lit_key.
"""
import ctypes as C
import os
import sys

import numpy as np

from lit_codec import FeatureCodec

HERE = os.path.dirname(os.path.abspath(__file__))
SANDBOX = os.path.dirname(HERE)
REPO = os.path.dirname(SANDBOX)
OP = os.path.join(REPO, "lit_operator")
if OP not in sys.path:
    sys.path.insert(0, OP)

from lit_world import (  # noqa: E402
    ACTIONS_FN, CHOOSE_FN, EVAL_FN, EVENT_FN, EXPAND_FN, LIB,
    LIT_SEARCH_BUDGET, LIT_SEARCH_EMPTY, LIT_SEARCH_FOUND, LitAction,
    LitHost, LitKey, LitNodeView, LitPath, LitSearchOpts, ROOT_FN,
    SCORE_FN, SEEK_FN)


# ------------------------------------------------------------- the host
class LiberoHost:
    """The arm world as the operator sees it: opaque actions and keys.

    The action space (the grid) is assembled here, per robot.  The
    operator stores only LitAction; nothing about Panda / LIBERO crosses
    the ABI.  The judge is check_success() at the halt, one line of IF.
    """

    def __init__(self, env, grid, max_depth=3, verbose=False):
        self.env = env
        self.grid = [np.asarray(a, dtype=np.float32) for a in grid]
        self.max_depth = max_depth
        self.verbose = verbose
        self.root_state = None
        self.expansions = 0
        obs = self.env.reset()
        features = {}
        for k, v in obs.items():
            arr = np.asarray(v)
            features[k] = {"dtype": "float32",
                           "shape": list(arr.shape) or [1]}
        action_features = {"action%d" % i: float
                           for i in range(len(self.grid[0]))}
        self.codec = FeatureCodec.from_robot("libero", features,
                                             action_features)

        n = len(self.grid)
        self.acts_buf = (LitAction * n)()
        for i in range(n):
            self.acts_buf[i].kind = i      # the grid index is the action
            self.acts_buf[i].cost = 1      # the DO score

        self._root_cb = ROOT_FN(self._root)
        self._actions_cb = ACTIONS_FN(self._actions)
        self._expand_cb = EXPAND_FN(self._expand)
        self._event_cb = EVENT_FN(self._event)

        self.host = LitHost()
        self.host.ctx = None
        self.host.root = self._root_cb
        self.host.actions = self._actions_cb
        self.host.expand = self._expand_cb
        self.host.event = self._event_cb

    # -- state encoding: canonical task-space features, quantized -----
    def state_key(self, obs):
        return (self.codec.state_key(self.codec.state_words(obs)), 0)

    # -- replay a path from the seeded root ---------------------------
    def _replay(self, path, path_len):
        self.env.seed(0)
        obs = self.env.reset()
        for i in range(path_len):
            a = self.grid[path[i].kind]
            obs, _, _, _ = self.env.step(a)
        return obs

    # -- callbacks ----------------------------------------------------
    def _root(self, ctx, key, goal, dead):
        _ = ctx
        self.env.seed(0)
        obs = self.env.reset()
        self.root_state = self.env.get_sim_state()
        key[0].hi, key[0].lo = self.state_key(obs)
        goal[0] = 0
        dead[0] = 0
        return 0

    def _actions(self, ctx, path, path_len, acts_out, n_out):
        _ = ctx, path
        if path_len >= self.max_depth:
            n_out[0] = 0
            return 0
        acts_out[0] = C.cast(self.acts_buf, C.POINTER(LitAction))
        n_out[0] = len(self.grid)
        return 0

    def _expand(self, ctx, path, path_len, acts, child_g, nacts,
                keys, goals, deads):
        _ = ctx, child_g
        self._replay(path, path_len)
        state = self.env.get_sim_state()
        for i in range(nacts):
            self.env.set_state(state)
            self.env.env.sim.forward()
            a = self.grid[acts[i].kind]
            obs2, _, _, _ = self.env.step(a)
            success = self.env.check_success()      # one line of IF
            key = self.state_key(obs2)
            keys[i].hi, keys[i].lo = key
            goals[i] = 1 if success else 0
            deads[i] = 0
        self.env.set_state(state)
        self.env.env.sim.forward()
        self.expansions += 1
        return 0

    def _event(self, ctx, path, path_len, pops, nodes, open_n, g, score,
               goal):
        _ = ctx, path, open_n, g, score
        if self.verbose:
            print("event: pops=%d nodes=%d depth=%d goal=%d"
                  % (pops, nodes, path_len, goal))


# ------------------------------------------------------------- the run
def make_env(task_index=0, suite_name="libero_spatial"):
    from libero.libero import benchmark, get_libero_path
    from libero.libero.envs.env_wrapper import ControlEnv

    suite = benchmark.get_benchmark_dict()[suite_name]()
    task = suite.get_task(task_index)
    bddl = os.path.join(get_libero_path("bddl_files"),
                        task.problem_folder, task.bddl_file)
    print("task:", task.name)
    print("language:", task.language)
    env = ControlEnv(
        bddl_file_name=bddl,
        use_camera_obs=False,
        has_offscreen_renderer=False,
        has_renderer=False,
        hard_reset=True,
        camera_heights=64,
        camera_widths=64,
    )
    return env, task


def main(argv):
    task_index = int(argv[1]) if len(argv) > 1 else 0
    max_depth = int(argv[2]) if len(argv) > 2 else 3
    max_nodes = int(argv[3]) if len(argv) > 3 else 40

    env, _ = make_env(task_index)
    # Three actions for the first smoke: stay, push +x, push -x; the
    # gripper stays open.  The external action space can be anything.
    grid = [
        [0.0, 0.0, 0.0, 0.0, 0.0, 0.0, -1.0],
        [0.5, 0.0, 0.0, 0.0, 0.0, 0.0, -1.0],
        [-0.5, 0.0, 0.0, 0.0, 0.0, 0.0, -1.0],
    ]
    host = LiberoHost(env, grid, max_depth=max_depth, verbose=True)
    s = LIB.lit_search_new(C.byref(host.host))
    if not s:
        raise SystemExit("lit_search_new failed")

    opts = LitSearchOpts(max_steps=0, max_nodes=max_nodes)
    path = LitPath()
    rc = LIB.lit_search_continue(s, C.byref(opts), C.byref(path))
    print("search rc=%d pops=%d nodes=%d path=%d expansions=%d"
          % (rc, path.pops, path.nodes, path.n, host.expansions))
    if rc == LIT_SEARCH_FOUND and path.n:
        acts = [path.acts[i].kind for i in range(path.n)]
        print("found path:", acts)

    out = os.path.join(HERE, "lit_libero.json")
    if LIB.lit_search_save_json(s, out.encode()) != 0:
        print("save failed")
    else:
        print("tree:", out)

    LIB.lit_path_free(C.byref(path))
    LIB.lit_search_free(s)
    env.close()
    return 0 if rc in (LIT_SEARCH_FOUND, LIT_SEARCH_EMPTY,
                       LIT_SEARCH_BUDGET) else 1


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
