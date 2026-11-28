/*
 * vanilla_arc.c — Vanilla Search over a free-growing ARC-AGI-3 level tree,
 * with a live color monitor.  The metal is the backend; Python is the
 * frontend.
 *
 * The local REST server's RESET route does not find the game, so this
 * file bypasses REST.  It forks a Python bridge that owns the SDK's
 * local EnvironmentWrapper:
 *
 *     Arcade(OFFLINE).make(game_id)  ->  env.step / K base, L restore
 *
 * The C side sends S / A <n> / K / L / V|T <n> <a...> / P / Q over a
 * pipe.  S/A/K/L/V answers carry the rendered frame:
 *
 *     OK <state> <levels> <win_levels> <n_actions> <a1,a2,...> \
 *        0 <w> <h> <frames> <frame_hex>
 *
 * frame_hex is one byte per pixel, two hex digits per pixel.  T is the
 * search's restore-only visit: same fields with w = h = 0 and no hex,
 * because the node's frame is already in the metal arena.  P returns
 * the cached picture on demand.  SDK logs go to stderr; stdout is
 * results-only.
 *
 * The metal is the backend; Python is the frontend.  The frontend only
 * steps the game and renders; it hashes no search state and stores no
 * node state.  The C side packs the frame into the LIT machine's V (16
 * four-bit symbols per 64-bit word) and hashes that register.  The A*
 * node is a lit_donode — the DO tree node — carrying the action, the
 * parent link, the depth, and a state_id into the metal state arena;
 * the arena holds a copy of the machine V for every node.  The open
 * list is a min-heap of node indices; the closed set is the shared seen
 * memory.
 *
 * V/T visit a path: the bridge restores the level base (level index and
 * score), rebuilds the level from its clean state, and replays the full
 * action path.  T is the search's form and sends no frame; V sends one.
 * The tree stores only paths and observations; there are no
 * intermediate checkpoints.  A*'s forward step is this DO: restore the
 * level, replay to the node, then expand.
 *
 * A is a fast step: the bridge runs the engine's internal action loop
 * (step/complete_action), then renders exactly the settled frame and
 * sends it.  The observation key is the metal hash of the packed frame
 * plus the game, level, state, and action list; the recursive Python
 * hash is gone.  The monitor is fed from the metal arena, so the
 * frontend's sandbox traffic is never drawn.
 *
 * K records the level base (index and score) and the root observation.
 * At K the bridge also tests whether set_level alone reproduces the
 * root frame; when it does, restores use the fast path (~0.45 ms)
 * instead of level_reset (~0.9 ms), and fall back to level_reset if the
 * frame differs.  L restores that base and the level's clean state and
 * emits the root observation.  The restore is a level-state rebuild,
 * not a RESET action: the score and level are set to the node's level
 * and no game action can restart the episode.  Backtracking is L/T
 * plus a replay of game actions; the old per-visit copy.deepcopy is
 * gone (deepcopy was ~8.6 ms).
 *
 * The monitor draws the 64x64 frame as half-block cells (upper half =
 * top pixel, lower half = bottom pixel) in truecolor on the alternate
 * screen of /dev/tty.  It uses a display palette derived from the
 * ARC-AGI-3 COLOR_MAP: the neutrals are lifted and the saturated
 * colours brightened, so a dark playfield stays visible on a dark
 * terminal instead of collapsing into one moving sprite.  The frame
 * has a dim border and a dark status bar.  The screen shows only the
 * A* main node: the node A* pops as best.  The sandbox traffic — L
 * restores, path replays, fast steps, probe actions — is never
 * rendered.  The monitor is redrawn on every main-process event (an A*
 * node pop or a committed weight action), with no FPS timer and no
 * intermediate samples, so the screen clock is exactly the search
 * clock.  The screen
 * stays on the main process and cannot display a RESET or a left-right
 * probe.  The status shows the game, level, absolute committed steps T,
 * node depth D, state, wins, and the metal state hash.  The picture is downsampled
 * to fit the terminal including the border and status bar, so the
 * alternate screen never scrolls.
 *
 * One or more game ids may be given.  The bridge hosts one environment
 * per game; S <i> selects the active one without changing its state.
 * All games share one seen tree keyed by (game, frame, levels, state,
 * actions): the games are branches of one memory.  The traversal is A*:
 * the open list is a min-heap and the closed set is the shared seen
 * memory.
 *
 * RESET is never part of the player's alphabet and the search never
 * sends it.  The bridge filters GameAction.RESET (id 0) out of
 * available_actions and refuses A 0; the search skips action 0 as a
 * last guard.  The env.reset() inside make() only starts an episode;
 * after that, backtracking uses K/L level bases.  The committed sequence
 * is made of game actions only, and no RESET can end or restart an
 * episode while the player is alive.
 *
 * The search takes no depth.  Each ARC level is its own tree, rooted at
 * that level's start.  A* grows the tree until the level is won, a
 * state repeats (the seen set is the closed/second-order memory), or
 * the game ends.  A level win commits the winning action sequence and
 * the next level becomes the new root; the winning observation is never
 * inserted into the seen memory, because it is that new root and must
 * stay expandable.  win_levels is the win count
 * (7 for LS20).  The cost g is the absolute step count (1 per action,
 * every step penalized); the value function is J = w - g with w = +1
 * WIN, -1 GAME_OVER, 0 otherwise; the heuristic is h = -w, so
 * f = g + h = g - w and A* pops the highest-value node.  With this
 * consistent heuristic the first WIN popped is a shortest action
 * sequence.  No discount and no small-step bonus is applied.
 *
 * Level-base semantics: at each level root the search sends K, which
 * records the level index, the score, and the root observation.  To
 * visit any node, it sends L, V, or T: the bridge restores that base,
 * rebuilds the level from _clean_levels[index] (set_level when the K
 * frame check passes, level_reset otherwise; both rerun on_set_level
 * and rebuild the game's hidden state), and replays the node's game
 * actions.  This is a level-state restore, not a RESET action; the
 * score and level are exactly the node's level and no game action can
 * restart the episode.  A probe that wins a level advances the game;
 * the next restore sets the base index and score back first.  After a
 * level win the environment is already at the next level; the next
 * search takes a fresh K there.
 *
 * Solutions (weights): after a level win the shortest action sequence
 * is saved to vanilla_weights_<game_id>.txt, one line per level:
 *
 *     level <index> <count> <total> <a1> <a2> ...
 *
 * where total is the absolute accumulated step count after that level.
 * The file is loaded at each game start.  If the current level has an
 * entry, the main process replays it from the level root (K base,
 * actions, screen) and the level is committed without blind search.
 * A stale entry that fails to win is discarded by falling back to A*.
 * After an A* win the entry is overwritten and the optimal path is
 * replayed on the main screen before the next level.  The weights
 * files live in the current directory; delete one to force a fresh
 * search.
 *
 * Build:
 *   cc -O2 -std=c11 -Wall -Wextra lit/vanilla_arc.c lit/lit_core.c \
 *      lit/lit_vanilla.c -o /tmp/vanilla_arc
 *
 * Run:
 *   /tmp/vanilla_arc ls20-9607627b [game_id ...]
 *   (one or more game ids; local wrapper, no REST, no SSL)
 */
#define _POSIX_C_SOURCE 200809L

#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "lit_vanilla.h"

#define ARC_ACTIONS_MAX 8

#define BRIDGE \
"import sys, logging\n" \
"import numpy as np\n" \
"from arc_agi import Arcade, OperationMode\n" \
"from arc_agi.wrapper import GameAction\n" \
"from arcengine import ActionInput\n" \
"from arcengine.enums import GameState\n" \
"ids = sys.argv[1:]\n" \
"log = logging.getLogger('arc_bridge')\n" \
"log.setLevel(logging.INFO)\n" \
"log.handlers.clear()\n" \
"log.addHandler(logging.StreamHandler(sys.stderr))\n" \
"a = Arcade(operation_mode=OperationMode.OFFLINE, " \
"environments_dir='/tmp/environment_files', logger=log)\n" \
"envs = [a.make(g) for g in ids]\n" \
"bases = [None] * len(envs)\n" \
"frames = [None] * len(envs)\n" \
"fast = [False] * len(envs)\n" \
"cur = 0\n" \
"MAX_FRAMES = 100000\n" \
"def render_frame(g):\n" \
"    fr = g.camera.render(g.current_level.get_sprites())\n" \
"    a2 = np.asarray(fr, dtype=np.uint8)\n" \
"    if a2.ndim == 3:\n" \
"        a2 = a2[..., 0]\n" \
"    return np.ascontiguousarray(a2)\n" \
"def emit_compact(g, idx):\n" \
"    st = g._state\n" \
"    acts = [int(x) for x in (g._available_actions or []) " \
"if int(x) != 0]\n" \
"    fr = render_frame(g)\n" \
"    frames[idx] = fr\n" \
"    fh, fw = fr.shape\n" \
"    print('OK', st.name, g._score, g._win_score, len(acts), " \
"','.join(str(x) for x in acts), 0, fw, fh, 0, " \
"fr.tobytes().hex(), flush=True)\n" \
"def emit_meta(g):\n" \
"    st = g._state\n" \
"    acts = [int(x) for x in (g._available_actions or []) " \
"if int(x) != 0]\n" \
"    print('OK', st.name, g._score, g._win_score, len(acts), " \
"','.join(str(x) for x in acts), 0, 0, 0, 0, flush=True)\n" \
"def fast_step(g, action):\n" \
"    if g._state != GameState.GAME_OVER and " \
"g._state != GameState.WIN:\n" \
"        g._full_reset = False\n" \
"        g._set_action(ActionInput(id=action))\n" \
"        count = 0\n" \
"        while not g.is_action_complete():\n" \
"            if count > MAX_FRAMES:\n" \
"                raise ValueError('action took too many frames')\n" \
"            count += 1\n" \
"            if g._next_level:\n" \
"                g._really_set_next_level()\n" \
"            else:\n" \
"                g.step()\n" \
"    return g\n" \
"def base_restore(g):\n" \
"    b = bases[cur]\n" \
"    if b is None:\n" \
"        raise RuntimeError('no base')\n" \
"    g._score = b[1]\n" \
"    g._current_level_index = b[0]\n" \
"    if fast[cur]:\n" \
"        g.set_level(b[0])\n" \
"        g._state = GameState.NOT_FINISHED\n" \
"        g._next_level = False\n" \
"    else:\n" \
"        g.level_reset()\n" \
"def visit(g, path):\n" \
"    g = envs[cur]._game\n" \
"    base_restore(g)\n" \
"    for a in path:\n" \
"        fast_step(g, getattr(GameAction, " \
"'ACTION' + str(a)))\n" \
"    return g\n" \
"for line in sys.stdin:\n" \
"    cmd = line.strip()\n" \
"    g = envs[cur]._game if envs[cur] is not None else None\n" \
"    if cmd.startswith('A '):\n" \
"        try:\n" \
"            k = int(cmd[2:])\n" \
"            if k == 0:\n" \
"                raise ValueError('reset')\n" \
"            emit_compact(fast_step(g, getattr(GameAction, " \
"'ACTION' + str(k))), cur)\n" \
"        except Exception:\n" \
"            print('ERR', flush=True)\n" \
"    elif cmd.startswith('S '):\n" \
"        cur = int(cmd[2:])\n" \
"        emit_compact(envs[cur]._game, cur)\n" \
"    elif cmd == 'K':\n" \
"        try:\n" \
"            bases[cur] = (g._current_level_index, g._score)\n" \
"            fast[cur] = True\n" \
"            f0 = render_frame(g)\n" \
"            base_restore(g)\n" \
"            f1 = render_frame(g)\n" \
"            fast[cur] = bool(np.array_equal(f0, f1))\n" \
"            if not fast[cur]:\n" \
"                g._score = bases[cur][1]\n" \
"                g._current_level_index = bases[cur][0]\n" \
"                g.level_reset()\n" \
"            emit_compact(g, cur)\n" \
"        except Exception:\n" \
"            print('ERR', flush=True)\n" \
"    elif cmd == 'L':\n" \
"        try:\n" \
"            base_restore(g)\n" \
"            emit_compact(g, cur)\n" \
"        except Exception:\n" \
"            print('ERR', flush=True)\n" \
"    elif cmd.startswith('V '):\n" \
"        try:\n" \
"            parts = [int(x) for x in cmd.split()[1:]]\n" \
"            if not parts:\n" \
"                raise ValueError('bad path')\n" \
"            n = parts[0]\n" \
"            if len(parts) != n + 1:\n" \
"                raise ValueError('bad path')\n" \
"            emit_compact(visit(g, parts[1:]), cur)\n" \
"        except Exception:\n" \
"            print('ERR', flush=True)\n" \
"    elif cmd.startswith('T '):\n" \
"        try:\n" \
"            parts = [int(x) for x in cmd.split()[1:]]\n" \
"            if not parts:\n" \
"                raise ValueError('bad path')\n" \
"            n = parts[0]\n" \
"            if len(parts) != n + 1:\n" \
"                raise ValueError('bad path')\n" \
"            emit_meta(visit(g, parts[1:]))\n" \
"        except Exception:\n" \
"            print('ERR', flush=True)\n" \
"    elif cmd == 'P':\n" \
"        try:\n" \
"            fr = frames[cur]\n" \
"            if fr is None:\n" \
"                fr = render_frame(g)\n" \
"                frames[cur] = fr\n" \
"            fh, fw = fr.shape\n" \
"            print('PIC', fw, fh, fr.tobytes().hex(), flush=True)\n" \
"        except Exception:\n" \
"            print('ERR', flush=True)\n" \
"    elif cmd == 'Q':\n" \
"        break\n"

typedef struct {
    int state;              /* +1 WIN, -1 GAME_OVER, 0 otherwise */
    uint32_t levels;
    uint32_t win_levels;
    uint32_t actions[ARC_ACTIONS_MAX];
    int n_actions;
    uint64_t frame_hash;
} arc_obs;

typedef struct {
    FILE *to;
    FILE *from;
    pid_t pid;
    arc_obs obs;

    uint8_t *pix;
    size_t pix_cap;
    uint32_t fw;
    uint32_t fh;
    uint32_t play_frames;

    lit_machine metal;      /* metal state register: V = packed frame */
    int metal_ok;
    uint32_t metal_words;

    FILE *tty;
    int mon_on;
    int mon_paused;
    uint32_t mon_game;
    uint32_t mon_ngames;
    uint32_t mon_level;
    uint32_t mon_depth;
    uint64_t mon_nodes;
    uint64_t mon_total;
} arc_ctx;

typedef struct {
    uint64_t *keys;
    unsigned char *used;
    size_t cap;
    size_t count;
} seen_set;

#define DO_CHUNK 65536

typedef struct {
    lit_donode **chunk;
    size_t nchunk;
    size_t used;
    size_t cap;
} do_arena;

typedef struct {
    uint64_t *v;
    size_t n;
    size_t cap;
    uint32_t words;
} state_arena;

typedef struct {
    lit_donode *node;   /* DO tree node: parent, action, depth, state */
    arc_obs obs;
    double f;
} astar_node;

typedef struct {
    astar_node *v;
    size_t n;
    size_t cap;
} node_vec;

typedef struct {
    uint32_t *v;
    size_t n;
    size_t cap;
} node_heap;

typedef struct {
    int won;
    int error;
    uint32_t len;
    uint32_t *moves;
    uint64_t nodes;
} level_result;

typedef struct {
    uint8_t r;
    uint8_t g;
    uint8_t b;
} rgb;

/* Display palette derived from the ARC-AGI-3 COLOR_MAP.  The neutrals
 * are lifted so a black playfield stays visible on a black terminal,
 * and the saturated colours are brightened for the half-block cells. */
static const rgb arc_display[16] = {
    {0xE6, 0xE8, 0xF0},   /*  0 White, softened */
    {0xC2, 0xC6, 0xD2},   /*  1 Off-white */
    {0x92, 0x98, 0xA8},   /*  2 Light grey */
    {0x62, 0x68, 0x78},   /*  3 Grey */
    {0x34, 0x3A, 0x4A},   /*  4 Off-black, lifted */
    {0x12, 0x18, 0x26},   /*  5 Black, lifted to dark slate */
    {0xE5, 0x3A, 0xA3},   /*  6 Magenta */
    {0xFF, 0x7B, 0xCC},   /*  7 Light magenta */
    {0xFF, 0x4B, 0x3E},   /*  8 Red */
    {0x2A, 0x9B, 0xFF},   /*  9 Blue */
    {0x8F, 0xE0, 0xF8},   /* 10 Light blue */
    {0xFF, 0xD8, 0x4A},   /* 11 Yellow */
    {0xFF, 0x8A, 0x2A},   /* 12 Orange */
    {0xC2, 0x3A, 0x5A},   /* 13 Maroon, lifted */
    {0x5A, 0xDB, 0x3C},   /* 14 Green */
    {0xB3, 0x6A, 0xE8},   /* 15 Purple */
};

static int g_tty_fd = -1;

static void on_signal(int sig)
{
    static const char restore[] = "\x1b[0m\x1b[?25h\x1b[?1049l";
    ssize_t n;

    (void)sig;
    if (g_tty_fd >= 0) {
        n = write(g_tty_fd, restore, sizeof(restore) - 1);
        (void)n;
    }
    _exit(130);
}

static void monitor_draw(arc_ctx *c)
{
    const char *state;
    char status[256];
    struct winsize ws;
    int term_rows = 24;
    int term_cols = 80;
    uint32_t stride = 1;
    uint32_t cols, rows;

    if (!c->mon_on || c->mon_paused || !c->tty ||
        c->fw == 0 || c->fh == 0) {
        return;
    }
    if (ioctl(fileno(c->tty), TIOCGWINSZ, &ws) == 0 &&
        ws.ws_row > 0 && ws.ws_col > 0) {
        term_rows = ws.ws_row;
        term_cols = ws.ws_col;
    }
    for (;;) {
        cols = (c->fw + stride - 1) / stride;
        rows = (c->fh + 2 * stride - 1) / (2 * stride);
        if ((int)(cols + 2) <= term_cols &&
            (int)(rows + 3) <= term_rows) {
            break;
        }
        if (stride >= 64) {
            break;
        }
        stride++;
    }
    state = c->obs.state > 0 ? "WIN"
          : (c->obs.state < 0 ? "OVER" : "RUN");
    fputs("\x1b[H", c->tty);
    fputs("\x1b[48;2;30;52;72m", c->tty);
    for (uint32_t i = 0; i < cols + 2; i++) {
        fputc(' ', c->tty);
    }
    fputs("\x1b[0m\n", c->tty);
    for (uint32_t y = 0; y < c->fh; y += 2 * stride) {
        fputs("\x1b[48;2;30;52;72m ", c->tty);
        for (uint32_t x = 0; x < c->fw; x += stride) {
            uint32_t by = y + stride;
            uint8_t top = c->pix[(size_t)y * c->fw + x] & 15;
            uint8_t bot = by < c->fh
                        ? (c->pix[(size_t)by * c->fw + x] & 15)
                        : 5;
            const rgb *tp = &arc_display[top];
            const rgb *bp = &arc_display[bot];

            fprintf(c->tty,
                    "\x1b[38;2;%u;%u;%um\x1b[48;2;%u;%u;%um"
                    "\xe2\x96\x80",
                    tp->r, tp->g, tp->b, bp->r, bp->g, bp->b);
        }
        fputs("\x1b[0m", c->tty);
        fputs("\x1b[48;2;30;52;72m ", c->tty);
        fputs("\x1b[0m\n", c->tty);
    }
    fputs("\x1b[48;2;30;52;72m", c->tty);
    for (uint32_t i = 0; i < cols + 2; i++) {
        fputc(' ', c->tty);
    }
    fputs("\x1b[0m\n", c->tty);
    snprintf(status, sizeof(status),
             "G%u/%u L%u T%llu D%u %s %u/%u %016llx",
             c->mon_game, c->mon_ngames, c->mon_level,
             (unsigned long long)c->mon_total, c->mon_depth,
             state, c->obs.levels, c->obs.win_levels,
             (unsigned long long)c->obs.frame_hash);
    fprintf(c->tty,
            "\x1b[48;2;12;20;32m\x1b[38;2;160;216;255m%.*s"
            "\x1b[K\x1b[0m\x1b[J",
            term_cols, status);
    fflush(c->tty);
}

static void monitor_start(arc_ctx *c)
{
    c->tty = fopen("/dev/tty", "w");
    if (!c->tty) {
        return;
    }
    g_tty_fd = fileno(c->tty);
    fputs("\x1b[?1049h\x1b[?25l\x1b[2J", c->tty);
    fflush(c->tty);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGHUP, on_signal);
    c->mon_on = 1;
    c->mon_paused = 0;
}

static void monitor_pause(arc_ctx *c)
{
    if (!c->mon_on || c->mon_paused || !c->tty) {
        return;
    }
    fputs("\x1b[0m\x1b[?25h\x1b[?1049l", c->tty);
    fflush(c->tty);
    c->mon_paused = 1;
}

static void monitor_resume(arc_ctx *c)
{
    if (!c->mon_on || !c->mon_paused || !c->tty) {
        return;
    }
    fputs("\x1b[?1049h\x1b[?25l\x1b[2J", c->tty);
    fflush(c->tty);
    c->mon_paused = 0;
}

static void monitor_stop(arc_ctx *c)
{
    if (!c->tty) {
        c->mon_on = 0;
        return;
    }
    if (!c->mon_paused) {
        fputs("\x1b[0m\x1b[?25h\x1b[?1049l", c->tty);
    }
    fflush(c->tty);
    fclose(c->tty);
    c->tty = NULL;
    c->mon_on = 0;
    c->mon_paused = 0;
    g_tty_fd = -1;
}

static uint64_t mix64(uint64_t x)
{
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

/* Pack the current frame into the metal's V: 16 four-bit symbols per
 * 64-bit word, one slot per word.  The metal is the state register; it
 * never interprets the pixels. */
static int metal_load(arc_ctx *c)
{
    size_t npix = (size_t)c->fw * c->fh;
    uint32_t words = (uint32_t)((npix + 15) / 16);

    if (npix == 0) {
        return -1;
    }
    if (!c->metal_ok || c->metal_words != words) {
        uint64_t *zero;

        if (c->metal_ok) {
            lit_machine_free(&c->metal);
            c->metal_ok = 0;
        }
        zero = calloc(words, sizeof(uint64_t));
        if (!zero) {
            return -1;
        }
        if (lit_machine_init(&c->metal, zero, words, 1, 64) != 0) {
            free(zero);
            return -1;
        }
        free(zero);
        c->metal_ok = 1;
        c->metal_words = words;
    }
    memset(c->metal.V, 0, (size_t)words * sizeof(uint64_t));
    for (size_t i = 0; i < npix; i++) {
        c->metal.V[i >> 4] |=
            (uint64_t)(c->pix[i] & 15) << ((i & 15) * 4);
    }
    return 0;
}

/* The metal state hash: the DO engine's mix64 fold over V, minus the
 * graph arrays (the search state is the frame). */
static uint64_t metal_hash(const lit_machine *m)
{
    size_t nw = (size_t)m->n * m->k;
    uint64_t h = 0x243f6a8885a308d3ULL ^ ((uint64_t)m->bits << 8) ^ m->k;

    for (size_t i = 0; i < nw; i++) {
        h = mix64(h ^ m->V[i]);
    }
    return h;
}

static uint64_t obs_key(uint32_t game, const arc_obs *o)
{
    uint64_t h = mix64(o->frame_hash ^ ((uint64_t)game << 48) ^
                       ((uint64_t)o->levels << 32) ^
                       (uint64_t)(o->state + 2));

    h = mix64(h ^ (uint64_t)o->n_actions);
    for (int i = 0; i < o->n_actions; i++) {
        h = mix64(h ^ o->actions[i]);
    }
    return h;
}

static int seen_init(seen_set *s)
{
    s->cap = 1024;
    s->count = 0;
    s->keys = calloc(s->cap, sizeof(uint64_t));
    s->used = calloc(s->cap, 1);
    if (!s->keys || !s->used) {
        free(s->keys);
        free(s->used);
        s->keys = NULL;
        s->used = NULL;
        return -1;
    }
    return 0;
}

static void seen_free(seen_set *s)
{
    free(s->keys);
    free(s->used);
    s->keys = NULL;
    s->used = NULL;
}

/* 0 = inserted, 1 = already present, -1 = allocation failure. */
static int seen_put(seen_set *s, uint64_t key)
{
    size_t i;

    if ((s->count + 1) * 10 >= s->cap * 7) {
        size_t ncap = s->cap * 2;
        uint64_t *keys = calloc(ncap, sizeof(uint64_t));
        unsigned char *used = calloc(ncap, 1);

        if (!keys || !used) {
            free(keys);
            free(used);
            return -1;
        }
        for (i = 0; i < s->cap; i++) {
            if (s->used[i]) {
                size_t j = (size_t)(mix64(s->keys[i]) & (ncap - 1));

                while (used[j]) {
                    j = (j + 1) & (ncap - 1);
                }
                used[j] = 1;
                keys[j] = s->keys[i];
            }
        }
        free(s->keys);
        free(s->used);
        s->keys = keys;
        s->used = used;
        s->cap = ncap;
    }
    i = (size_t)(mix64(key) & (s->cap - 1));
    while (s->used[i]) {
        if (s->keys[i] == key) {
            return 1;
        }
        i = (i + 1) & (s->cap - 1);
    }
    s->keys[i] = key;
    s->used[i] = 1;
    s->count++;
    return 0;
}

static int node_push(node_vec *nv, astar_node n, uint32_t *idx)
{
    if (nv->n == nv->cap) {
        size_t ncap = nv->cap ? nv->cap * 2 : 1024;
        astar_node *v = realloc(nv->v, ncap * sizeof(astar_node));

        if (!v) {
            return -1;
        }
        nv->v = v;
        nv->cap = ncap;
    }
    nv->v[nv->n] = n;
    *idx = (uint32_t)nv->n;
    nv->n++;
    return 0;
}

static int f_less(const node_vec *nv, uint32_t a, uint32_t b)
{
    double fa = nv->v[a].f;
    double fb = nv->v[b].f;

    if (fa != fb) {
        return fa < fb;
    }
    if (nv->v[a].node->depth != nv->v[b].node->depth) {
        return nv->v[a].node->depth < nv->v[b].node->depth;
    }
    return a < b;
}

static int heap_push(node_heap *h, const node_vec *nv, uint32_t idx)
{
    size_t i;

    if (h->n == h->cap) {
        size_t ncap = h->cap ? h->cap * 2 : 1024;
        uint32_t *v = realloc(h->v, ncap * sizeof(uint32_t));

        if (!v) {
            return -1;
        }
        h->v = v;
        h->cap = ncap;
    }
    i = h->n++;
    h->v[i] = idx;
    while (i > 0) {
        size_t p = (i - 1) / 2;

        if (!f_less(nv, h->v[i], h->v[p])) {
            break;
        }
        {
            uint32_t t = h->v[i];

            h->v[i] = h->v[p];
            h->v[p] = t;
        }
        i = p;
    }
    return 0;
}

static uint32_t heap_pop(node_heap *h, const node_vec *nv)
{
    uint32_t top = h->v[0];
    size_t i = 0;

    h->n--;
    if (h->n == 0) {
        return top;
    }
    h->v[0] = h->v[h->n];
    for (;;) {
        size_t l = 2 * i + 1;
        size_t r = l + 1;
        size_t m = i;

        if (l < h->n && f_less(nv, h->v[l], h->v[m])) {
            m = l;
        }
        if (r < h->n && f_less(nv, h->v[r], h->v[m])) {
            m = r;
        }
        if (m == i) {
            break;
        }
        {
            uint32_t t = h->v[i];

            h->v[i] = h->v[m];
            h->v[m] = t;
        }
        i = m;
    }
    return top;
}

static int path_reserve(uint32_t **path, size_t *cap, size_t need)
{
    if (need > *cap) {
        size_t ncap = *cap ? *cap * 2 : 256;
        uint32_t *p;

        while (ncap < need) {
            ncap *= 2;
        }
        p = realloc(*path, ncap * sizeof(uint32_t));
        if (!p) {
            return -1;
        }
        *path = p;
        *cap = ncap;
    }
    return 0;
}

static int build_path(const node_vec *nv, uint32_t idx,
                      uint32_t **path, size_t *cap)
{
    const lit_donode *n = nv->v[idx].node;
    uint32_t d = n->depth;

    if (path_reserve(path, cap, d) != 0) {
        return -1;
    }
    for (uint32_t k = d; k > 0; k--) {
        if (!n->parent) {
            return -1;
        }
        (*path)[k - 1] = (uint32_t)n->op.value;
        n = n->parent;
    }
    return 0;
}

static int hexval(int ch)
{
    if (ch >= '0' && ch <= '9') {
        return ch - '0';
    }
    if (ch >= 'a' && ch <= 'f') {
        return ch - 'a' + 10;
    }
    if (ch >= 'A' && ch <= 'F') {
        return ch - 'A' + 10;
    }
    return -1;
}

static int set_frame(arc_ctx *c, const char *hex, uint32_t w, uint32_t h)
{
    size_t npix;

    if (w == 0 || h == 0) {
        return 0;   /* terminal frame: keep the last picture */
    }
    if ((uint64_t)w * h > (1u << 20)) {
        return -1;
    }
    npix = (size_t)w * h;
    if (npix > c->pix_cap) {
        uint8_t *np = realloc(c->pix, npix);

        if (!np) {
            return -1;
        }
        c->pix = np;
        c->pix_cap = npix;
    }
    for (size_t i = 0; i < npix; i++) {
        int hi = hexval((unsigned char)hex[2 * i]);
        int lo = hexval((unsigned char)hex[2 * i + 1]);

        if (hi < 0 || lo < 0) {
            return -1;
        }
        c->pix[i] = (uint8_t)((hi << 4) | lo);
    }
    c->fw = w;
    c->fh = h;
    return 0;
}

static int parse_obs(arc_ctx *c, const char *line)
{
    arc_obs *o = &c->obs;
    char st[32];
    unsigned lv, wl, n, fw, fh, nfr;
    int consumed = 0;
    int consumed2 = 0;
    const char *p;

    c->play_frames = 0;
    if (sscanf(line, "OK %31s %u %u %u %n",
               st, &lv, &wl, &n, &consumed) < 4) {
        return -1;
    }
    o->state = strcmp(st, "WIN") == 0 ? 1
             : (strcmp(st, "GAME_OVER") == 0 ? -1 : 0);
    o->levels = lv;
    o->win_levels = wl;
    o->n_actions = (int)n;
    p = line + consumed;
    for (int i = 0; i < (int)n && i < ARC_ACTIONS_MAX; i++) {
        while (*p == ' ' || *p == ',') {
            p++;
        }
        if (!*p) {
            break;
        }
        o->actions[i] = (uint32_t)strtoul(p, (char **)&p, 10);
    }
    while (*p == ' ' || *p == ',') {
        p++;
    }
    o->frame_hash = *p ? strtoull(p, NULL, 16) : 0;
    while (*p && *p != ' ' && *p != '\n') {
        p++;
    }
    if (sscanf(p, " %u %u %u %n",
               &fw, &fh, &nfr, &consumed2) < 3) {
        return 0;   /* no pixels in this protocol version */
    }
    p += consumed2;
    if (nfr > 100000) {
        return -1;
    }
    if (fw == 0 || fh == 0) {
        return 0;   /* terminal frame: keep the last picture */
    }
    c->play_frames = nfr;
    if (set_frame(c, p, fw, fh) != 0) {
        return -1;
    }
    if (metal_load(c) != 0) {
        return -1;
    }
    o->frame_hash = metal_hash(&c->metal);
    return 0;
}

static int arc_cmd(arc_ctx *c, const char *cmd)
{
    char line[65536];

    fprintf(c->to, "%s\n", cmd);
    fflush(c->to);
    if (!fgets(line, sizeof(line), c->from)) {
        return -1;
    }
    return parse_obs(c, line);
}

static int arc_keep(arc_ctx *c)
{
    return arc_cmd(c, "K");
}

static int arc_load(arc_ctx *c)
{
    return arc_cmd(c, "L");
}

static int arc_action(arc_ctx *c, uint32_t action)
{
    char cmd[32];

    snprintf(cmd, sizeof(cmd), "A %u", action);
    return arc_cmd(c, cmd);
}

static int arc_select(arc_ctx *c, int index)
{
    char cmd[32];

    snprintf(cmd, sizeof(cmd), "S %d", index);
    return arc_cmd(c, cmd);
}

/* A DO tree node, allocated in stable chunks so parent links survive
 * vector growth.  The op is the action that led here; the state_id
 * points into the metal state arena. */
static lit_donode *do_alloc(do_arena *a, lit_donode *parent,
                            uint32_t action, uint32_t depth,
                            uint32_t state_id)
{
    lit_donode *n;

    if (a->used == a->cap) {
        lit_donode **chunk = realloc(a->chunk,
                                     (a->nchunk + 1) * sizeof(*chunk));

        if (!chunk) {
            return NULL;
        }
        a->chunk = chunk;
        a->chunk[a->nchunk] = malloc(DO_CHUNK * sizeof(lit_donode));
        if (!a->chunk[a->nchunk]) {
            return NULL;
        }
        a->nchunk++;
        a->cap += DO_CHUNK;
    }
    n = &a->chunk[a->used / DO_CHUNK][a->used % DO_CHUNK];
    a->used++;
    memset(n, 0, sizeof(*n));
    n->parent = parent;
    n->op.kind = LIT_DO_LOAD;
    n->op.slot = 0;
    n->op.value = action;
    n->depth = depth;
    n->state_id = state_id;
    n->state = LIT_DO_OPEN;
    if (parent) {
        n->next_sibling = parent->first_child;
        parent->first_child = n;
    }
    return n;
}

static void do_free(do_arena *a)
{
    for (size_t i = 0; i < a->nchunk; i++) {
        free(a->chunk[i]);
    }
    free(a->chunk);
    memset(a, 0, sizeof(*a));
}

/* Capture the metal's current V as one node state.  The arena is the
 * node state pool; a node is its state_id, not a Python object. */
static uint32_t state_capture(state_arena *a, const lit_machine *m)
{
    size_t nw = (size_t)m->n * m->k;

    if (nw == 0 || nw > UINT32_MAX) {
        return UINT32_MAX;
    }
    if (a->words == 0) {
        a->words = (uint32_t)nw;
    }
    if (a->words != nw) {
        return UINT32_MAX;
    }
    if (a->n == a->cap) {
        size_t ncap = a->cap ? a->cap * 2 : 1024;
        uint64_t *v = realloc(a->v, ncap * a->words *
                                     sizeof(uint64_t));

        if (!v) {
            return UINT32_MAX;
        }
        a->v = v;
        a->cap = ncap;
    }
    memcpy(a->v + a->n * a->words, m->V, nw * sizeof(uint64_t));
    return (uint32_t)a->n++;
}

static void state_free(state_arena *a)
{
    free(a->v);
    memset(a, 0, sizeof(*a));
}

static void state_unpack(const state_arena *a, uint32_t id,
                         uint8_t *pix, size_t npix)
{
    const uint64_t *V;
    size_t limit = (size_t)a->words * 16;

    if (id >= a->n) {
        return;
    }
    V = a->v + (size_t)id * a->words;
    if (npix > limit) {
        npix = limit;
    }
    for (size_t i = 0; i < npix; i++) {
        pix[i] = (uint8_t)((V[i >> 4] >> ((i & 15) * 4)) & 15);
    }
}

/* Draw a node from the metal arena: the screen is fed by the state the
 * backend stored when the node was first observed, never by a sandbox
 * restore or probe response. */
static void monitor_show_state(arc_ctx *c, const state_arena *states,
                               uint32_t state_id, const arc_obs *obs)
{
    c->obs = *obs;
    if (c->pix && c->pix_cap >= (size_t)c->fw * c->fh) {
        state_unpack(states, state_id, c->pix,
                     (size_t)c->fw * c->fh);
    }
    monitor_draw(c);
}

/* Track a node in the frontend without rendering: the search already
 * has the node's observation and its frame in the metal arena.  The
 * frontend still restores and replays, but sends no pixels. */
static int arc_visit(arc_ctx *c, const uint32_t *path, uint32_t len)
{
    char cmd[65536];
    size_t n = (size_t)snprintf(cmd, sizeof(cmd), "T %u", len);

    for (uint32_t i = 0; i < len; i++) {
        if (n + 16 >= sizeof(cmd)) {
            return -1;
        }
        n += (size_t)snprintf(cmd + n, sizeof(cmd) - n, " %u",
                              path[i]);
    }
    return arc_cmd(c, cmd);
}

typedef struct {
    uint32_t level;
    uint32_t count;
    uint64_t total;
    uint32_t *actions;
} weight_entry;

typedef struct {
    weight_entry *v;
    size_t n;
} weight_table;

static void weights_path(char *buf, size_t n, const char *game_id)
{
    snprintf(buf, n, "vanilla_weights_%s.txt", game_id);
}

static const weight_entry *weights_get(const weight_table *wt,
                                       uint32_t level)
{
    for (size_t i = 0; i < wt->n; i++) {
        if (wt->v[i].level == level) {
            return &wt->v[i];
        }
    }
    return NULL;
}

static weight_entry *weights_find(weight_table *wt, uint32_t level)
{
    for (size_t i = 0; i < wt->n; i++) {
        if (wt->v[i].level == level) {
            return &wt->v[i];
        }
    }
    return NULL;
}

static int weights_set(weight_table *wt, uint32_t level,
                       const uint32_t *actions, uint32_t count,
                       uint64_t total)
{
    weight_entry *e = NULL;

    for (size_t i = 0; i < wt->n; i++) {
        if (wt->v[i].level == level) {
            e = &wt->v[i];
            break;
        }
    }
    if (!e) {
        weight_entry *v = realloc(wt->v, (wt->n + 1) * sizeof(*v));

        if (!v) {
            return -1;
        }
        wt->v = v;
        e = &wt->v[wt->n++];
        e->level = level;
        e->count = 0;
        e->total = 0;
        e->actions = NULL;
    }
    {
        uint32_t *a = count
            ? malloc((size_t)count * sizeof(uint32_t)) : NULL;

        if (count && !a) {
            return -1;
        }
        if (count) {
            memcpy(a, actions, (size_t)count * sizeof(uint32_t));
        }
        free(e->actions);
        e->actions = a;
        e->count = count;
        e->total = total;
    }
    return 0;
}

static void weights_free(weight_table *wt)
{
    for (size_t i = 0; i < wt->n; i++) {
        free(wt->v[i].actions);
    }
    free(wt->v);
    memset(wt, 0, sizeof(*wt));
}

static int weights_load(weight_table *wt, const char *path)
{
    FILE *f;
    char line[65536];

    memset(wt, 0, sizeof(*wt));
    f = fopen(path, "r");
    if (!f) {
        return 0;
    }
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        char *end;
        unsigned long level, count;
        unsigned long long total;

        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (strncmp(p, "level", 5) != 0) {
            continue;
        }
        p += 5;
        level = strtoul(p, &end, 10);
        if (end == p) {
            continue;
        }
        p = end;
        count = strtoul(p, &end, 10);
        if (end == p) {
            continue;
        }
        p = end;
        total = strtoull(p, &end, 10);
        if (end == p) {
            continue;
        }
        p = end;
        if (level > 1000 || count > 100000) {
            continue;
        }
        {
            uint32_t *acts = count
                ? malloc((size_t)count * sizeof(uint32_t)) : NULL;
            unsigned long i;

            if (count && !acts) {
                continue;
            }
            for (i = 0; i < count; i++) {
                unsigned long a = strtoul(p, &end, 10);

                if (end == p) {
                    break;
                }
                acts[i] = (uint32_t)a;
                p = end;
            }
            if (i == count) {
                weights_set(wt, (uint32_t)level, acts,
                            (uint32_t)count, (uint64_t)total);
            }
            free(acts);
        }
    }
    fclose(f);
    return 0;
}

static int weights_save(const weight_table *wt, const char *path)
{
    FILE *f = fopen(path, "w");

    if (!f) {
        return -1;
    }
    fprintf(f, "# vanilla weights\n");
    for (size_t i = 0; i < wt->n; i++) {
        const weight_entry *e = &wt->v[i];

        fprintf(f, "level %u %u %llu", e->level, e->count,
                (unsigned long long)e->total);
        for (uint32_t j = 0; j < e->count; j++) {
            fprintf(f, " %u", e->actions[j]);
        }
        fputc('\n', f);
    }
    fclose(f);
    return 0;
}

/* Replay a committed solution on the main process; each action updates
 * the screen, but no sandbox restore/probe is drawn. */
static int replay_main(arc_ctx *c, const uint32_t *path, uint32_t len,
                       uint32_t level, uint64_t base)
{
    for (uint32_t i = 0; i < len; i++) {
        c->mon_level = level + 1;
        c->mon_depth = i + 1;
        c->mon_total = base + i + 1;
        if (arc_action(c, path[i]) != 0) {
            return -1;
        }
        monitor_draw(c);
    }
    return 0;
}

static int bridge_start(arc_ctx *c, char **games, int ngames)
{
    int in[2], out[2];
    pid_t pid;

    if (pipe(in) != 0 || pipe(out) != 0) {
        return -1;
    }
    pid = fork();
    if (pid < 0) {
        return -1;
    }
    if (pid == 0) {
        char **args = calloc((size_t)ngames + 4, sizeof(char *));

        dup2(in[0], 0);
        dup2(out[1], 1);
        close(in[0]);
        close(in[1]);
        close(out[0]);
        close(out[1]);
        if (!args) {
            _exit(127);
        }
        args[0] = "python3";
        args[1] = "-c";
        args[2] = BRIDGE;
        for (int i = 0; i < ngames; i++) {
            args[3 + i] = games[i];
        }
        args[3 + ngames] = NULL;
        execvp("python3", args);
        _exit(127);
    }
    close(in[0]);
    close(out[1]);
    c->to = fdopen(in[1], "w");
    c->from = fdopen(out[0], "r");
    c->pid = pid;
    return (c->to && c->from) ? 0 : -1;
}

static void bridge_stop(arc_ctx *c)
{
    if (c->to) {
        fprintf(c->to, "Q\n");
        fflush(c->to);
        fclose(c->to);
    }
    if (c->from) {
        fclose(c->from);
    }
    if (c->pid > 0) {
        waitpid(c->pid, NULL, 0);
    }
}

/*
 * A* over one level's tree.  g is the absolute step count from the
 * level root (1 per action); the value function is J = w - g, with
 * w = +1 WIN, -1 GAME_OVER, 0 otherwise, so the heuristic is h = -w
 * and f = g + h = g - w.  The open list is a min-heap on f.  A* pops
 * the best node, makes it the main-process frame, and expands it; the
 * sandbox L restores and probe actions are not drawn.  With this
 * consistent heuristic the first WIN popped is a shortest action
 * sequence.  The environment is restored to the level root by K and
 * every node is reached with L plus a replay of its game actions.  A
 * WIN node returns before seen_put: its observation is the next
 * level's root, which must stay expandable.
 */
static level_result search_level(arc_ctx *c, seen_set *seen,
                                 uint32_t game, uint32_t level_index,
                                 uint64_t base)
{
    level_result r;
    node_vec nodes;
    node_heap open;
    do_arena tree;
    state_arena states;
    uint32_t *path = NULL;
    size_t path_cap = 0;
    uint32_t root_levels;
    uint64_t popped = 0;
    int rc;

    memset(&r, 0, sizeof(r));
    memset(&nodes, 0, sizeof(nodes));
    memset(&open, 0, sizeof(open));
    memset(&tree, 0, sizeof(tree));
    memset(&states, 0, sizeof(states));
    root_levels = c->obs.levels;
    c->mon_level = level_index + 1;
    c->mon_nodes = 0;
    c->mon_depth = 0;
    c->mon_total = base;
    if (c->obs.state != 0) {
        return r;
    }
    if (arc_keep(c) != 0) {
        r.error = 1;
        return r;
    }
    {
        astar_node root;
        uint32_t idx;
        uint32_t sid;
        int w = c->obs.state > 0 ? 1
              : (c->obs.state < 0 ? -1 : 0);

        sid = state_capture(&states, &c->metal);
        if (sid == UINT32_MAX) {
            r.error = 1;
            goto done;
        }
        root.node = do_alloc(&tree, NULL, 0, 0, sid);
        root.obs = c->obs;
        root.f = -(double)w;
        if (!root.node ||
            node_push(&nodes, root, &idx) != 0 ||
            heap_push(&open, &nodes, idx) != 0) {
            r.error = 1;
            goto done;
        }
    }
    while (open.n > 0) {
        uint32_t idx = heap_pop(&open, &nodes);
        astar_node cur = nodes.v[idx];

        /* A WIN is the answer, not a closed state: its observation is
         * also the next level's root, so inserting it into the shared
         * seen memory would make that root look already searched. */
        if (cur.obs.levels > root_levels || cur.obs.state > 0) {
            popped++;
            cur.node->state = LIT_DO_CLOSED;
            if (build_path(&nodes, idx, &path, &path_cap) != 0) {
                r.error = 1;
                goto done;
            }
            r.won = 1;
            r.len = cur.node->depth;
            if (cur.node->depth) {
                r.moves = malloc((size_t)cur.node->depth *
                                 sizeof(uint32_t));
                if (!r.moves) {
                    r.error = 1;
                    goto done;
                }
                memcpy(r.moves, path,
                       (size_t)cur.node->depth * sizeof(uint32_t));
            }
            r.nodes = popped;
            goto done;   /* first WIN popped is optimal */
        }
        {
            uint64_t key = obs_key(game, &cur.obs);

            rc = seen_put(seen, key);
            if (rc < 0) {
                r.error = 1;
                goto done;
            }
            if (rc > 0) {
                continue;   /* already closed: a cheaper path won */
            }
        }
        popped++;
        cur.node->state = LIT_DO_CLOSED;
        if (cur.obs.state < 0) {
            continue;    /* terminal loss: no expansion */
        }
        if (build_path(&nodes, idx, &path, &path_cap) != 0) {
            r.error = 1;
            goto done;
        }
        c->mon_depth = cur.node->depth;
        c->mon_total = base + cur.node->depth;
        monitor_show_state(c, &states, cur.node->state_id, &cur.obs);
        if (arc_visit(c, path, cur.node->depth) != 0) {
            r.error = 1;
            goto done;
        }
        for (uint32_t i = 0; i < (uint32_t)cur.obs.n_actions; i++) {
            uint32_t a = cur.obs.actions[i];
            int more = 0;
            astar_node child;
            uint32_t cidx;
            uint32_t sid;
            int wc;

            if (a == 0) {
                continue;   /* RESET is never a player action */
            }
            for (uint32_t j = i + 1;
                 j < (uint32_t)cur.obs.n_actions; j++) {
                if (cur.obs.actions[j] != 0) {
                    more = 1;
                    break;
                }
            }
            c->mon_depth = cur.node->depth + 1;
            c->mon_total = base + cur.node->depth + 1;
            if (arc_action(c, a) != 0) {
                r.error = 1;
                goto done;
            }
            wc = c->obs.state > 0 ? 1
               : (c->obs.state < 0 ? -1 : 0);
            child.obs = c->obs;
            sid = state_capture(&states, &c->metal);
            if (sid == UINT32_MAX) {
                r.error = 1;
                goto done;
            }
            child.node = do_alloc(&tree, cur.node, a,
                                  cur.node->depth + 1, sid);
            if (!child.node) {
                r.error = 1;
                goto done;
            }
            child.f = (double)child.node->depth - (double)wc;
            if (node_push(&nodes, child, &cidx) != 0 ||
                heap_push(&open, &nodes, cidx) != 0) {
                r.error = 1;
                goto done;
            }
            if (more) {
                c->mon_depth = cur.node->depth;
                c->mon_total = base + cur.node->depth;
                if (arc_visit(c, path, cur.node->depth) != 0) {
                    r.error = 1;
                    goto done;
                }
            }
        }
    }
    r.nodes = popped;
done:
    free(path);
    free(nodes.v);
    free(open.v);
    do_free(&tree);
    state_free(&states);
    return r;
}

int main(int argc, char **argv)
{
    arc_ctx c;
    seen_set seen;
    int ngames = argc - 1;
    int games_cleared = 0;
    uint64_t total_levels = 0;
    uint64_t total_moves = 0;
    int stop = 0;

    if (argc < 2) {
        fprintf(stderr, "usage: %s game_id [game_id ...]\n", argv[0]);
        return 1;
    }
    memset(&c, 0, sizeof(c));
    c.mon_ngames = (uint32_t)ngames;
    c.mon_game = 1;
    c.mon_level = 1;
    if (seen_init(&seen) != 0) {
        fprintf(stderr, "seen init failed\n");
        return 1;
    }
    if (bridge_start(&c, argv + 1, ngames) != 0) {
        fprintf(stderr, "bridge start failed\n");
        seen_free(&seen);
        return 1;
    }
    if (arc_select(&c, 0) != 0) {
        fprintf(stderr, "bridge select failed\n");
        bridge_stop(&c);
        seen_free(&seen);
        return 1;
    }
    printf("game 1/%d %s state %+d levels %u/%u actions %d frame %016llx\n",
           ngames, argv[1], c.obs.state, c.obs.levels,
           c.obs.win_levels, c.obs.n_actions,
           (unsigned long long)c.obs.frame_hash);
    fflush(stdout);
    monitor_start(&c);
    monitor_draw(&c);
    for (int g = 0; g < ngames && !stop; g++) {
        uint64_t game_moves = 0;

        if (g > 0) {
            c.mon_game = (uint32_t)g + 1;
            c.mon_level = 1;
            c.mon_nodes = 0;
            c.mon_depth = 0;
            c.mon_total = 0;
            if (arc_select(&c, g) != 0) {
                monitor_stop(&c);
                fprintf(stderr, "bridge select failed for game %d\n",
                        g + 1);
                stop = 1;
                break;
            }
            monitor_pause(&c);
            printf("game %d/%d %s state %+d levels %u/%u actions %d "
                   "frame %016llx\n",
                   g + 1, ngames, argv[g + 1], c.obs.state,
                   c.obs.levels, c.obs.win_levels, c.obs.n_actions,
                   (unsigned long long)c.obs.frame_hash);
            fflush(stdout);
            monitor_resume(&c);
        }
        weight_table wt;
        char wpath[512];

        memset(&wt, 0, sizeof(wt));
        weights_path(wpath, sizeof(wpath), argv[g + 1]);
        weights_load(&wt, wpath);
        while (!stop && c.obs.state == 0 &&
               c.obs.levels < c.obs.win_levels) {
            uint32_t level = c.obs.levels;
            const weight_entry *we = weights_get(&wt, level);
            int used_weights = 0;

            if (we) {
                c.mon_total = game_moves;
                if (arc_keep(&c) != 0) {
                    monitor_stop(&c);
                    fprintf(stderr,
                            "weights snapshot failed at game %d level %u\n",
                            g + 1, level + 1);
                    stop = 1;
                    break;
                }
                if (replay_main(&c, we->actions, we->count, level,
                                game_moves) == 0 &&
                    (c.obs.levels > level || c.obs.state > 0)) {
                    weight_entry *w;

                    used_weights = 1;
                    game_moves += we->count;
                    w = weights_find(&wt, level);
                    if (w) {
                        w->total = game_moves;
                    }
                    if (weights_save(&wt, wpath) != 0) {
                        fprintf(stderr, "weights save failed: %s\n",
                                wpath);
                    }
                    c.mon_total = game_moves;
                    monitor_pause(&c);
                    printf("game %d/%d %s level %u/%u: weights win "
                           "over %u moves (total %llu):",
                           g + 1, ngames, argv[g + 1], level + 1,
                           c.obs.win_levels, we->count,
                           (unsigned long long)game_moves);
                    for (uint32_t i = 0; i < we->count; i++) {
                        printf(" %u", we->actions[i]);
                    }
                    printf("\n");
                    fflush(stdout);
                    monitor_resume(&c);
                } else {
                    if (arc_load(&c) != 0) {
                        monitor_stop(&c);
                        fprintf(stderr,
                                "weights restore failed at game %d "
                                "level %u\n", g + 1, level + 1);
                        stop = 1;
                        break;
                    }
                    c.mon_total = game_moves;
                    fprintf(stderr,
                            "game %d level %u: weights failed; searching\n",
                            g + 1, level + 1);
                }
            }
            if (used_weights) {
                continue;
            }
            {
                level_result r = search_level(&c, &seen, (uint32_t)g,
                                              level, game_moves);

                if (r.error) {
                    monitor_stop(&c);
                    fprintf(stderr,
                            "bridge error at game %d level %u\n",
                            g + 1, level + 1);
                    free(r.moves);
                    stop = 1;
                    break;
                }
                if (!r.won) {
                    monitor_pause(&c);
                    printf("game %d/%d %s level %u/%u: no win after "
                           "%llu nodes\n",
                           g + 1, ngames, argv[g + 1], level + 1,
                           c.obs.win_levels,
                           (unsigned long long)r.nodes);
                    fflush(stdout);
                    monitor_resume(&c);
                    free(r.moves);
                    break;
                }
                game_moves += r.len;
                weights_set(&wt, level, r.moves, r.len, game_moves);
                if (weights_save(&wt, wpath) != 0) {
                    fprintf(stderr, "weights save failed: %s\n", wpath);
                }
                if (arc_load(&c) != 0 ||
                    replay_main(&c, r.moves, r.len, level,
                                game_moves - r.len) != 0) {
                    monitor_stop(&c);
                    fprintf(stderr,
                            "optimal replay failed at game %d level %u\n",
                            g + 1, level + 1);
                    free(r.moves);
                    stop = 1;
                    break;
                }
                c.mon_total = game_moves;
                monitor_pause(&c);
                printf("game %d/%d %s level %u/%u: win over %u moves "
                       "(total %llu):",
                       g + 1, ngames, argv[g + 1], level + 1,
                       c.obs.win_levels, r.len,
                       (unsigned long long)game_moves);
                for (uint32_t i = 0; i < r.len; i++) {
                    printf(" %u", r.moves[i]);
                }
                printf("\n");
                fflush(stdout);
                monitor_resume(&c);
                free(r.moves);
            }
        }
        total_levels += c.obs.levels;
        if (c.obs.levels == c.obs.win_levels) {
            games_cleared++;
        }
        total_moves += game_moves;
        weights_free(&wt);
    }
    monitor_stop(&c);
    printf("all games: %llu levels won in %llu moves; "
           "%d/%d games cleared\n",
           (unsigned long long)total_levels,
           (unsigned long long)total_moves, games_cleared, ngames);
    if (c.metal_ok) {
        lit_machine_free(&c.metal);
    }
    bridge_stop(&c);
    seen_free(&seen);
    return 0;
}
