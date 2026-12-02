#!/usr/bin/env python3
"""lit_pretrain.py — 2-hour world-machine pretraining, C-side edge index.

Stream LeRobot v3 real-robot datasets over HTTPS (no dataset on disk),
encode every causal edge with the 16-hex codec, ingest it into the C
flat tree, run the per-edge open-pool search, discard the raw data, and
checkpoint the tree.

The datasets are polled round-robin: each gets an equal slice of the
run (total minutes / number of datasets) before the next one, so one
large corpus cannot eat the whole window.  Data inside a dataset stays
in its natural order; search does not need a shuffled feed.

Ingestion is open-set too: every expansion returns the stored children
plus freshly sampled counterfactual actions whose next proprioceptive
state is the action target itself.  The tree grows states the data never
showed; the closed edge set is never the only frontier.

The C tree is the only edge table: ``lit_search_ingest`` appends a node,
``lit_search_follow`` walks a path through the child links, and
``lit_search_node`` reads one view.  Python keeps no per-edge dict, so
memory is the operator's ~68 B/node, not a tuple/list graph.  That is
what lets a laptop hold the pretraining.
"""
import argparse
import ctypes as C
import hashlib
import os
import random
import time

from lit_libero import (
    ACTIONS_FN,
    EVENT_FN,
    EXPAND_FN,
    LIB,
    LitAction,
    LitHost,
    LitKey,
    LitNodeView,
    LitPath,
    LitSearchOpts,
    ROOT_FN,
)
from lit_stream import community_roots, iter_transitions

LIB.lit_search_ingest.argtypes = [
    C.c_void_p, C.c_uint32, C.POINTER(LitAction), LitKey, C.c_uint64,
    C.c_int, C.c_int]
LIB.lit_search_ingest.restype = C.c_uint32
LIB.lit_search_follow.argtypes = [
    C.c_void_p, C.POINTER(LitAction), C.c_size_t, C.POINTER(LitKey)]
LIB.lit_search_follow.restype = C.c_uint32
LIB.lit_search_node.argtypes = [
    C.c_void_p, C.c_uint32, C.POINTER(LitNodeView)]
LIB.lit_search_node.restype = C.c_int
LIB.lit_search_stats.argtypes = [
    C.c_void_p, C.POINTER(C.c_uint64), C.POINTER(C.c_uint64),
    C.POINTER(C.c_uint64)]
LIB.lit_search_save_json.argtypes = [C.c_void_p, C.c_char_p]
LIB.lit_search_save_json.restype = C.c_int
LIB.lit_search_save_safetensors.argtypes = [C.c_void_p, C.c_char_p]
LIB.lit_search_save_safetensors.restype = C.c_int
LIB.lit_search_load_json.argtypes = [C.POINTER(LitHost), C.c_char_p]
LIB.lit_search_load_json.restype = C.c_void_p
LIB.lit_search_load_safetensors.argtypes = [C.POINTER(LitHost), C.c_char_p]
LIB.lit_search_load_safetensors.restype = C.c_void_p


def read_progress(stem):
    for path in (stem + ".progress", os.path.splitext(stem)[0] + ".progress"):
        try:
            with open(path) as f:
                return f.read().strip()
        except OSError:
            pass
    return ""


def write_progress(stem, label):
    try:
        with open(stem + ".progress", "w") as f:
            f.write(label)
    except OSError:
        pass

REAL_DATASETS = [
    "lerobot/svla_so101_pickplace",
    "lerobot/droid_100",
    "lerobot/svla_so100_pickplace",
    "lerobot/aloha_static_coffee",
    "lerobot/aloha_mobile_cabinet",
    "lerobot/koch_pick_place_1_lego",
    "lerobot/piper-collect",
    "lerobot/abc_130k_v3_smoke",
    "lerobot/umi_cup_in_the_wild",
    "lerobot/droid_1.0.1",
    "lerobot/abc_130k_v3_train",
    "lerobot/full_folding",
]


def all_real_datasets():
    """One-click select-all: every real-robot LeRobot dataset.

    Simulation corpora, assets, hardware-modification repos and benchmark
    result dumps are excluded; a real dataset whose name merely contains
    e.g. "pusht_real" is kept.  If the Hub is unreachable, the curated
    REAL_DATASETS list is the fallback.
    """
    try:
        from huggingface_hub import HfApi
        ids = [d.id for d in HfApi().list_datasets(author="lerobot",
                                                   limit=500)]
    except Exception:
        return list(REAL_DATASETS)
    sim_prefix = (
        "libero", "pusht", "metaworld", "behavior1k", "robocasa",
        "robotwin", "vlabench", "calvin", "aloha_sim", "robomme",
        "usc_cloth_sim",
    )
    non_data = (
        "assets", "urdfs", "usds", "hardware-modifications",
        "config_examples", "benchmark", "smpl", "cosmos3", "depth",
    )
    out = []
    for i in ids:
        name = i.split("/", 1)[-1].lower()
        if any(name.startswith(p) for p in sim_prefix):
            continue
        if any(n in name for n in non_data):
            continue
        out.append(i)
    return out or list(REAL_DATASETS)


class DataHost:
    """The C tree is the only edge table; the search set is open.

    Every expansion returns the ingested children plus freshly sampled
    counterfactual actions.  A sampled action's next state is predicted
    by the kinematic rule: the action is the target, so the next
    proprioceptive state is the action vector itself, encoded with the
    same 16-hex codec.  Training therefore grows states the data never
    showed, instead of only replaying the closed edge set.
    """

    def __init__(self, open_actions=1, new_actions=1, seed=0):
        self.root_key = None
        self.s = None
        self.current_children = []
        self.current_samples = []
        self.codec = None
        self.open_actions = int(open_actions) > 0
        self.new_actions = int(new_actions)
        self.rng = random.Random(seed)
        self._buf = None
        self._root_cb = ROOT_FN(self._root)
        self._actions_cb = ACTIONS_FN(self._actions)
        self._expand_cb = EXPAND_FN(self._expand)
        self._event_cb = EVENT_FN(self._event)
        self.host = LitHost()
        self.host.root = self._root_cb
        self.host.actions = self._actions_cb
        self.host.expand = self._expand_cb
        self.host.event = self._event_cb

    @staticmethod
    def _start_code(repo, ep):
        h = hashlib.blake2b(("%s:%s" % (repo, ep)).encode(),
                            digest_size=8).digest()
        return 0x8000000000000000 | (int.from_bytes(h, "little") &
                                     0x7FFFFFFFFFFFFFFF)

    def set_root(self, key):
        self.root_key = key

    def add_start(self, sess, repo, ep, codec, frame):
        self.codec = codec
        sk = codec.state_key(codec.state_words(frame))
        sc = self._start_code(repo, ep)
        act = LitAction(0, sc & 0xFFFFFFFF, (sc >> 32) & 0xFFFFFFFF, 0, 1)
        return LIB.lit_search_ingest(sess, 0, C.byref(act),
                                     LitKey(sk, 0), 0, 0, 0)

    def add_edge(self, sess, parent, codec, action, next_frame, done):
        self.codec = codec
        nk = codec.state_key(codec.state_words(next_frame))
        ac = codec.action_code(action)
        act = LitAction(0, ac & 0xFFFFFFFF, (ac >> 32) & 0xFFFFFFFF, 0, 1)
        goal = 1 if done else 0
        return LIB.lit_search_ingest(sess, parent, C.byref(act),
                                     LitKey(nk, 0), 0, goal, 0)

    def _root(self, ctx, key, goal, dead):
        _ = ctx
        k = self.root_key if self.root_key is not None else (0, 0)
        key[0].hi, key[0].lo = k
        goal[0] = 0
        dead[0] = 0
        return 0

    def _view(self, node):
        v = LitNodeView()
        if LIB.lit_search_node(self.s, node, C.byref(v)) != 0:
            return None
        return v

    def _actions(self, ctx, path, path_len, acts_out, n_out):
        _ = ctx, acts_out
        node = LIB.lit_search_follow(self.s, path, path_len, None)
        if node == 0xFFFFFFFF:
            self.current_children = []
            self.current_samples = []
            n_out[0] = 0
            return 0
        v = self._view(node)
        if v is None:
            self.current_children = []
            self.current_samples = []
            n_out[0] = 0
            return 0
        children = []
        c = v.first_child
        while c != 0xFFFFFFFF:
            cv = self._view(c)
            if cv is None:
                break
            children.append(cv)
            c = cv.next_sibling
        self.current_children = children

        samples = []
        if self.open_actions and self.codec is not None and \
                self.codec.action_dims:
            for _ in range(self.new_actions):
                code = 0
                shift = 0
                for d in self.codec.action_dims:
                    code |= self.rng.randrange(1 << d.bits) << shift
                    shift += d.bits
                samples.append(code & ((1 << 64) - 1))
        self.current_samples = samples

        total = len(children) + len(samples)
        if total == 0:
            n_out[0] = 0
            return 0
        if self._buf is None or len(self._buf) < total:
            self._buf = (LitAction * total)()
        for i, cv in enumerate(children):
            self._buf[i] = cv.act
        for j, code in enumerate(samples):
            self._buf[len(children) + j] = LitAction(
                0, code & 0xFFFFFFFF, (code >> 32) & 0xFFFFFFFF, 0, 1)
        acts_out[0] = C.cast(self._buf, C.POINTER(LitAction))
        n_out[0] = total
        return 0

    def _expand(self, ctx, path, path_len, acts, child_g, nacts,
                keys, goals, deads):
        _ = ctx, path, path_len, child_g
        nc = len(self.current_children)
        for i in range(nacts):
            if i < nc:
                cv = self.current_children[i]
                keys[i].hi, keys[i].lo = cv.key.hi, cv.key.lo
                goals[i] = cv.goal
                deads[i] = 0
                continue
            # kinematic world model: the action is the next proprio state
            code = (acts[i].id | (acts[i].x << 32)) & ((1 << 64) - 1)
            vec = self.codec.action_vec(code)
            words = [0] * 64
            for j, (_name, _j, d) in enumerate(self.codec.state_slots[:64]):
                if j < len(vec):
                    words[j] = d.state_word(vec[j])
            nk = self.codec.state_key(words)
            keys[i].hi, keys[i].lo = nk, 0
            goals[i] = 0
            deads[i] = 0
        return 0

    def _event(self, ctx, path, path_len, pops, nodes, open_n, g, score,
               goal):
        _ = ctx, path, g, score
        if goal or pops % 100 == 0:
            print("search: pops=%d nodes=%d open=%d depth=%d goal=%d"
                  % (pops, nodes, open_n, path_len, goal), flush=True)


def search_pass(s, max_nodes=0):
    """One open-pool search; with open actions the per-edge budget bounds it."""
    opts = LitSearchOpts(max_steps=0, max_nodes=max_nodes)
    path = LitPath()
    rc = LIB.lit_search_continue(s, C.byref(opts), C.byref(path))
    pops, nodes, n = path.pops, path.nodes, path.n
    LIB.lit_path_free(C.byref(path))
    return rc, pops, nodes, n


def save_tree(s, stem):
    if LIB.lit_search_save_safetensors(s, (stem + ".safetensors").encode()) != 0:
        print("save safetensors failed", flush=True)
    if LIB.lit_search_save_json(s, (stem + ".json").encode()) != 0:
        print("save json failed", flush=True)
    else:
        print("tree saved:", stem + ".json", flush=True)


def stats(s):
    nodes = C.c_uint64()
    unique = C.c_uint64()
    open_n = C.c_uint64()
    LIB.lit_search_stats(s, C.byref(nodes), C.byref(unique),
                         C.byref(open_n))
    return nodes.value, unique.value, open_n.value


def main(argv):
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--minutes", type=float, default=120.0)
    p.add_argument("--datasets", default="all")
    p.add_argument("--checkpoint-every", type=float, default=10.0)
    p.add_argument("--no-video", action="store_true",
                   help="skip cameras; state/action/text/peripherals only")
    p.add_argument("--max-edges", type=int, default=0)
    p.add_argument("--community", action="store_true",
                   help="datasets are community repos: stream every "
                        "<contributor>/<dataset> subdataset")
    p.add_argument("--roots", default="",
                   help="comma-separated subdataset roots for --community")
    p.add_argument("--start-root", default="",
                   help="resume a community pass at this root")
    p.add_argument("--seed", type=int, default=0)
    p.add_argument("--out", default="pretrain")
    p.add_argument("--resume", default=None)
    args = p.parse_args(argv[1:])

    host = DataHost(open_actions=1, new_actions=1, seed=args.seed)
    s = None
    edges = 0
    passes = 0
    found = 0
    if args.resume:
        loader = (LIB.lit_search_load_safetensors
                  if args.resume.endswith(".safetensors")
                  else LIB.lit_search_load_json)
        s = loader(C.byref(host.host), args.resume.encode())
        if not s:
            print("resume failed", flush=True)
            return 1
        host.s = s
        print("resume: tree loaded", flush=True)
        if not args.start_root:
            args.start_root = read_progress(args.out)
            if args.start_root:
                print("resume: start root", args.start_root, flush=True)

    if args.datasets.strip().lower() == "all":
        repos = all_real_datasets()
    else:
        repos = [r.strip() for r in args.datasets.split(",") if r.strip()]
    print("datasets: %d" % len(repos), flush=True)

    if args.community:
        want = [r.strip() for r in args.roots.split(",") if r.strip()]
        units = []
        for repo in repos:
            roots = community_roots(repo)
            if want:
                roots = [r for r in roots
                         if r in want or any(r.endswith("/" + w)
                                             or r == w for w in want)]
            units.extend((repo, r) for r in roots)
        print("community units: %d" % len(units), flush=True)
    else:
        units = [(repo, "") for repo in repos]

    start = time.time()
    deadline = (start + args.minutes * 60.0 if args.minutes > 0
                else float("inf"))
    per_unit = (None if args.community or args.minutes <= 0
                else args.minutes * 60.0 / max(1, len(units)))
    last_ckpt = start
    last_print = start
    prev_node = None
    cur_ep = None
    try:
        skip_until = bool(args.start_root)
        while time.time() < deadline and \
                not (args.max_edges and edges >= args.max_edges):
            for repo, root in units:
                label = repo if not root else repo + "/" + root
                if skip_until:
                    if args.start_root in (root, label):
                        skip_until = False
                    else:
                        continue
                if time.time() >= deadline or \
                        (args.max_edges and edges >= args.max_edges):
                    break
                unit_deadline = (deadline if per_unit is None
                                 else min(deadline,
                                          time.time() + per_unit))
                prev_node = None
                cur_ep = None
                repo_edges = 0
                try:
                    for ep, fi, frame, ac, nframe, done, sch, _task in \
                            iter_transitions(repo, args.no_video, root):
                        _ = fi, _task
                        if time.time() >= unit_deadline and repo_edges >= 200:
                            break
                        repo_edges += 1
                        if time.time() >= deadline:
                            break
                        if args.max_edges and edges >= args.max_edges:
                            break
                        if s is None:
                            sk = sch.state_key(sch.state_words(frame))
                            host.set_root((sk, 0))
                            s = LIB.lit_search_new(C.byref(host.host))
                            if not s:
                                raise RuntimeError("lit_search_new failed")
                            host.s = s
                            prev_node = 0
                            cur_ep = ep
                        if cur_ep != ep:
                            prev_node = host.add_start(s, label, ep, sch,
                                                       frame)
                            cur_ep = ep
                            if prev_node == 0xFFFFFFFF:
                                continue
                        child = host.add_edge(s, prev_node, sch, ac, nframe,
                                              done)
                        if child == 0xFFFFFFFF:
                            continue
                        prev_node = child
                        edges += 1
                        if done:
                            found += 1
                        rc, pops, nodes, path_n = search_pass(s, 1)
                        passes += 1
                        if rc == 0 and path_n:
                            found += 1
                        if edges % 2000 == 0:
                            tn, un, on = stats(s)
                            print("edges=%d tree=%d unique=%d open=%d "
                                  "search rc=%d pops=%d found=%d "
                                  "elapsed=%.1fs"
                                  % (edges, tn, un, on, rc, pops, found,
                                     time.time() - start), flush=True)
                        now = time.time()
                        if now - last_print >= 10.0:
                            tn, un, on = stats(s)
                            print("hb: repo=%s edges=%d tree=%d unique=%d "
                                  "open=%d elapsed=%.1fs"
                                  % (label, edges, tn, un, on,
                                     now - start), flush=True)
                            last_print = now
                        if now - last_ckpt >= args.checkpoint_every * 60.0:
                            save_tree(s, args.out)
                            write_progress(args.out, label)
                            last_ckpt = now
                except Exception as e:
                    print("dataset %s failed: %s" % (label, e), flush=True)
                    continue
                if time.time() >= deadline:
                    break
                if args.max_edges and edges >= args.max_edges:
                    break
            if args.minutes <= 0:
                break
        if s is not None:
            save_tree(s, args.out)
            write_progress(args.out, locals().get("label", ""))
            tn, un, on = stats(s)
            print("final: edges=%d tree=%d unique=%d open=%d passes=%d "
                  "found=%d elapsed=%.1fs"
                  % (edges, tn, un, on, passes, found,
                     time.time() - start), flush=True)
    finally:
        if s is not None:
            LIB.lit_search_free(s)
    return 0


if __name__ == "__main__":
    raise SystemExit(main(__import__("sys").argv))
