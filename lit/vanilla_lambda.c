/*
 * vanilla_lambda.c — the Vanilla λ arithmetic core.
 *
 * Nothing here interprets a symbol.  A term is a node in a hash-consed
 * DAG; a binder owns a globally unique slot, so beta is substitution by
 * slot and never needs alpha-renaming.  Church arithmetic is pure term
 * construction.  The normalizer is call-by-need: environments hold
 * memoized thunks, so the death loop in `fix` runs once per use and
 * only the caller's fuel stops it.  The readout is structural.
 */
#include "vanilla_lambda.h"

#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------- */
/* The term arena: hash-consing, constructors, substitution, beta.   */
/* ---------------------------------------------------------------- */

void vanilla_terms_init(vanilla_terms *t)
{
    if (!t) {
        return;
    }
    memset(t, 0, sizeof(*t));
}

void vanilla_terms_free(vanilla_terms *t)
{
    if (!t) {
        return;
    }
    free(t->v);
    free(t->hc);
    memset(t, 0, sizeof(*t));
}

static uint64_t term_key(uint32_t kind, uint64_t id, uint32_t a, uint32_t b)
{
    uint64_t h = 0x9e3779b97f4a7c15ULL ^ kind;

    h ^= id + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    h *= 0x100000001b3ULL;
    h ^= (uint64_t)a + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    h *= 0x100000001b3ULL;
    h ^= (uint64_t)b + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    h *= 0x100000001b3ULL;
    return h;
}

static int hc_rebuild(vanilla_terms *t, uint32_t cap)
{
    uint32_t *hc;
    uint32_t i;

    if (cap < 1024) {
        cap = 1024;
    }
    hc = calloc(cap, sizeof(uint32_t));
    if (!hc) {
        return -1;
    }
    for (i = 0; i < t->n; i++) {
        uint64_t h = term_key(t->v[i].kind, t->v[i].id, t->v[i].a,
                              t->v[i].b);
        uint32_t j = (uint32_t)h & (cap - 1);

        while (hc[j]) {
            j = (j + 1) & (cap - 1);
        }
        hc[j] = i + 1;
    }
    free(t->hc);
    t->hc = hc;
    t->hcap = cap;
    t->hn = t->n;
    return 0;
}

uint32_t vanilla_term_add(vanilla_terms *t, uint32_t kind, uint64_t id,
                          uint32_t a, uint32_t b)
{
    uint32_t slot = 0;

    if (!t) {
        return UINT32_MAX;
    }
    /* the arena was reset: drop the hash-cons table with it */
    if (t->n == 0 && t->hcap != 0) {
        memset(t->hc, 0, (size_t)t->hcap * sizeof(uint32_t));
        t->hn = 0;
    }
    if (t->hcap == 0 && t->n > 0) {
        uint32_t cap = 1024;

        while ((uint64_t)cap < (uint64_t)t->n * 2) {
            if (cap > UINT32_MAX / 2) {
                break;
            }
            cap *= 2;
        }
        (void)hc_rebuild(t, cap);
    } else if (t->hcap == 0) {
        (void)hc_rebuild(t, 1024);
    } else if ((uint64_t)(t->hn + 1) * 10 >= (uint64_t)t->hcap * 7) {
        if (t->hcap <= UINT32_MAX / 2) {
            (void)hc_rebuild(t, t->hcap * 2);
        }
    }
    if (t->hcap) {
        uint32_t mask = t->hcap - 1;
        uint64_t h = term_key(kind, id, a, b);

        slot = (uint32_t)h & mask;
        while (t->hc[slot]) {
            uint32_t idx = t->hc[slot] - 1;
            const vanilla_term *e = &t->v[idx];

            if (e->kind == kind && e->id == id &&
                e->a == a && e->b == b) {
                return idx;   /* shared node: the DAG, not a copy */
            }
            slot = (slot + 1) & mask;
        }
    }
    if (t->n == t->cap) {
        uint32_t cap = t->cap ? t->cap * 2 : 64;
        vanilla_term *v;

        if (cap < t->cap) {
            return UINT32_MAX;
        }
        v = realloc(t->v, (size_t)cap * sizeof(*v));
        if (!v) {
            return UINT32_MAX;
        }
        t->v = v;
        t->cap = cap;
    }
    t->v[t->n].kind = kind;
    t->v[t->n].id = id;
    t->v[t->n].a = a;
    t->v[t->n].b = b;
    if (t->hcap) {
        t->hc[slot] = t->n + 1;
        t->hn++;
    }
    return t->n++;
}

uint64_t vanilla_term_fresh(vanilla_terms *t)
{
    return t ? t->fresh++ : UINT64_MAX;
}

/* ---------------------------------------------------------------- */
/* Constructors: every shape checks its inputs, so a failed intern   */
/* propagates as UINT32_MAX instead of a malformed node.             */
/* ---------------------------------------------------------------- */

int vanilla_index(uint64_t base, uint32_t ndim, const uint64_t *sub,
                  const uint64_t *stride, uint64_t *flat)
{
    uint64_t v = base;
    uint32_t k;

    if ((ndim && (!sub || !stride)) || !flat) {
        return -1;
    }
    for (k = 0; k < ndim; k++) {
        if (stride[k] && sub[k] > (UINT64_MAX - v) / stride[k]) {
            return -1;
        }
        v += sub[k] * stride[k];
    }
    *flat = v;
    return 0;
}

int vanilla_symbol_at(uint32_t kind, uint64_t base, uint32_t ndim,
                      const uint64_t *sub, const uint64_t *stride,
                      vanilla_symbol *out)
{
    uint64_t flat;

    if (!out || (kind != VANILLA_HASH && kind != VANILLA_STAR)) {
        return -1;
    }
    if (vanilla_index(base, ndim, sub, stride, &flat) != 0) {
        return -1;
    }
    out->kind = kind;
    out->id = flat;
    return 0;
}

void vanilla_symbol_set_init(vanilla_symbol_set *s)
{
    if (s) {
        memset(s, 0, sizeof(*s));
    }
}

void vanilla_symbol_set_free(vanilla_symbol_set *s)
{
    if (!s) {
        return;
    }
    free(s->v);
    memset(s, 0, sizeof(*s));
}

int vanilla_symbol_set_add(vanilla_symbol_set *s, vanilla_symbol sym)
{
    vanilla_symbol *v;

    if (!s) {
        return -1;
    }
    if (s->n == s->cap) {
        uint32_t cap = s->cap ? s->cap * 2 : 8;

        v = realloc(s->v, (size_t)cap * sizeof(*v));
        if (!v) {
            return -1;
        }
        s->v = v;
        s->cap = cap;
    }
    s->v[s->n++] = sym;
    return 0;
}

uint32_t vanilla_symbol_term(vanilla_terms *t, vanilla_symbol s)
{
    if (!t) {
        return UINT32_MAX;
    }
    if (s.kind == VANILLA_HASH) {
        if (s.id == UINT64_MAX) {
            return UINT32_MAX;
        }
        return vanilla_term_add(t, VANILLA_VAR, s.id,
                                UINT32_MAX, UINT32_MAX);
    }
    if (s.kind == VANILLA_STAR) {
        return vanilla_term_add(t, VANILLA_OP, s.id,
                                UINT32_MAX, UINT32_MAX);
    }
    return UINT32_MAX;
}

uint32_t vanilla_var(vanilla_terms *t, uint64_t slot)
{
    return vanilla_symbol_term(t, (vanilla_symbol){ VANILLA_HASH, slot });
}

uint32_t vanilla_op(vanilla_terms *t, uint64_t id)
{
    return vanilla_symbol_term(t, (vanilla_symbol){ VANILLA_STAR, id });
}

uint32_t vanilla_app(vanilla_terms *t, uint32_t f, uint32_t x)
{
    if (!t || f == UINT32_MAX || x == UINT32_MAX) {
        return UINT32_MAX;
    }
    return vanilla_term_add(t, VANILLA_APP, 0, f, x);
}

uint32_t vanilla_abs(vanilla_terms *t, uint64_t slot, uint32_t body)
{
    if (!t || slot == UINT64_MAX || body == UINT32_MAX) {
        return UINT32_MAX;
    }
    return vanilla_term_add(t, VANILLA_ABS, slot, body, UINT32_MAX);
}

uint32_t vanilla_let(vanilla_terms *t, uint64_t slot, uint32_t val,
                     uint32_t body)
{
    if (!t || slot == UINT64_MAX || val == UINT32_MAX ||
        body == UINT32_MAX) {
        return UINT32_MAX;
    }
    return vanilla_term_add(t, VANILLA_LET, slot, val, body);
}

uint32_t vanilla_fix(vanilla_terms *t, uint64_t slot, uint32_t body)
{
    if (!t || slot == UINT64_MAX || body == UINT32_MAX) {
        return UINT32_MAX;
    }
    return vanilla_term_add(t, VANILLA_FIX, slot, body, UINT32_MAX);
}

static void uses_walk(const vanilla_terms *t, uint32_t r, uint64_t slot,
                      uint8_t *seen, uint32_t *count)
{
    const vanilla_term *n;

    if (r == UINT32_MAX || seen[r]) {
        return;
    }
    seen[r] = 1;
    n = &t->v[r];
    if (n->kind == VANILLA_VAR) {
        return;
    }
    if (n->a != UINT32_MAX) {
        const vanilla_term *c = &t->v[n->a];

        if (c->kind == VANILLA_VAR && c->id == slot) {
            (*count)++;
        } else {
            uses_walk(t, n->a, slot, seen, count);
        }
    }
    if (n->b != UINT32_MAX) {
        const vanilla_term *c = &t->v[n->b];

        if (c->kind == VANILLA_VAR && c->id == slot) {
            (*count)++;
        } else {
            uses_walk(t, n->b, slot, seen, count);
        }
    }
}

uint32_t vanilla_slot_uses(const vanilla_terms *t, uint32_t root,
                           uint64_t slot)
{
    uint8_t *seen;
    uint32_t count = 0;

    if (!t || root == UINT32_MAX || t->n == 0) {
        return 0;
    }
    seen = calloc(t->n, 1);
    if (!seen) {
        return 0;
    }
    uses_walk(t, root, slot, seen, &count);
    free(seen);
    return count;
}

static uint32_t subst_rec(vanilla_terms *t, uint32_t r, uint64_t slot,
                          uint32_t arg, uint32_t *memo)
{
    vanilla_term n;
    uint32_t a, b, nr;

    if (r == UINT32_MAX) {
        return UINT32_MAX;
    }
    if (memo[r] != UINT32_MAX) {
        return memo[r];
    }
    n = t->v[r];
    if (n.kind == VANILLA_VAR) {
        nr = (n.id == slot) ? arg : r;
    } else if ((n.kind == VANILLA_ABS || n.kind == VANILLA_LET ||
                n.kind == VANILLA_FIX) && n.id == slot) {
        /* the binder shadows the slot: only a let's value is outer */
        if (n.kind == VANILLA_LET) {
            a = subst_rec(t, n.a, slot, arg, memo);
            nr = (a == n.a) ? r : vanilla_term_add(t, n.kind, n.id, a, n.b);
        } else {
            nr = r;
        }
    } else {
        a = (n.a == UINT32_MAX) ? UINT32_MAX
            : subst_rec(t, n.a, slot, arg, memo);
        b = (n.b == UINT32_MAX) ? UINT32_MAX
            : subst_rec(t, n.b, slot, arg, memo);
        nr = (a == n.a && b == n.b) ? r
            : vanilla_term_add(t, n.kind, n.id, a, b);
    }
    memo[r] = nr;
    return nr;
}

uint32_t vanilla_subst(vanilla_terms *t, uint32_t root, uint64_t slot,
                       uint32_t arg)
{
    uint32_t *memo;
    uint32_t r, i;

    if (!t || root == UINT32_MAX) {
        return root;
    }
    memo = malloc((size_t)(t->n ? t->n : 1) * sizeof(*memo));
    if (!memo) {
        return UINT32_MAX;
    }
    for (i = 0; i < t->n; i++) {
        memo[i] = UINT32_MAX;
    }
    r = subst_rec(t, root, slot, arg, memo);
    free(memo);
    return r;
}

static uint32_t beta_rec(vanilla_terms *t, uint32_t r, uint32_t depth)
{
    vanilla_term n;
    uint32_t a, b, uses;

    if (r == UINT32_MAX || depth > 256) {
        return r;
    }
    n = t->v[r];
    if (n.kind == VANILLA_APP) {
        if (t->v[n.a].kind == VANILLA_ABS) {
            const vanilla_term *f = &t->v[n.a];
            uint32_t arg = beta_rec(t, n.b, depth + 1);
            uint32_t sub = vanilla_subst(t, f->a, f->id, arg);

            return beta_rec(t, sub, depth + 1);
        }
        a = beta_rec(t, n.a, depth + 1);
        b = beta_rec(t, n.b, depth + 1);
        if (a != UINT32_MAX && t->v[a].kind == VANILLA_ABS) {
            const vanilla_term *f = &t->v[a];
            uint32_t sub = vanilla_subst(t, f->a, f->id, b);

            return beta_rec(t, sub, depth + 1);
        }
        return (a == n.a && b == n.b) ? r
            : vanilla_term_add(t, VANILLA_APP, 0, a, b);
    }
    if (n.kind == VANILLA_LET) {
        a = beta_rec(t, n.a, depth + 1);
        b = beta_rec(t, n.b, depth + 1);
        uses = vanilla_slot_uses(t, b, n.id);
        if (uses <= 1) {
            uint32_t sub = vanilla_subst(t, b, n.id, a);

            return beta_rec(t, sub, depth + 1);
        }
        return (a == n.a && b == n.b) ? r
            : vanilla_term_add(t, VANILLA_LET, n.id, a, b);
    }
    a = (n.a == UINT32_MAX) ? UINT32_MAX : beta_rec(t, n.a, depth + 1);
    b = (n.b == UINT32_MAX) ? UINT32_MAX : beta_rec(t, n.b, depth + 1);
    return (a == n.a && b == n.b) ? r : vanilla_term_add(t, n.kind, n.id, a, b);
}

uint32_t vanilla_beta(vanilla_terms *t, uint32_t root)
{
    return beta_rec(t, root, 0);
}

/* ---------------------------------------------------------------- */
/* Church arithmetic: closed terms, no host symbol.                  */
/* ---------------------------------------------------------------- */

uint32_t vanilla_church(vanilla_terms *t, uint32_t n)
{
    uint64_t f, x, i;
    uint32_t body;

    if (!t) {
        return UINT32_MAX;
    }
    f = vanilla_term_fresh(t);
    x = vanilla_term_fresh(t);
    body = vanilla_var(t, x);
    for (i = 0; i < n; i++) {
        body = vanilla_app(t, vanilla_var(t, f), body);
        if (body == UINT32_MAX) {
            return UINT32_MAX;
        }
    }
    body = vanilla_abs(t, x, body);
    if (body == UINT32_MAX) {
        return UINT32_MAX;
    }
    return vanilla_abs(t, f, body);
}

uint32_t vanilla_true(vanilla_terms *t)
{
    uint64_t a, b;
    uint32_t body;

    if (!t) {
        return UINT32_MAX;
    }
    a = vanilla_term_fresh(t);
    b = vanilla_term_fresh(t);
    body = vanilla_abs(t, b, vanilla_var(t, a));
    return vanilla_abs(t, a, body);
}

uint32_t vanilla_false(vanilla_terms *t)
{
    uint64_t a, b;
    uint32_t body;

    if (!t) {
        return UINT32_MAX;
    }
    a = vanilla_term_fresh(t);
    b = vanilla_term_fresh(t);
    body = vanilla_abs(t, b, vanilla_var(t, b));
    return vanilla_abs(t, a, body);
}

uint32_t vanilla_succ(vanilla_terms *t)
{
    uint64_t n, f, x;
    uint32_t body;

    if (!t) {
        return UINT32_MAX;
    }
    n = vanilla_term_fresh(t);
    f = vanilla_term_fresh(t);
    x = vanilla_term_fresh(t);
    body = vanilla_app(t, vanilla_var(t, n), vanilla_var(t, f));
    body = vanilla_app(t, body, vanilla_var(t, x));
    body = vanilla_app(t, vanilla_var(t, f), body);
    body = vanilla_abs(t, x, body);
    body = vanilla_abs(t, f, body);
    return vanilla_abs(t, n, body);
}

uint32_t vanilla_add(vanilla_terms *t)
{
    uint64_t m, n, f, x;
    uint32_t mf, nfx;

    if (!t) {
        return UINT32_MAX;
    }
    m = vanilla_term_fresh(t);
    n = vanilla_term_fresh(t);
    f = vanilla_term_fresh(t);
    x = vanilla_term_fresh(t);
    /* \m.\n.\f.\x. m f (n f x) */
    mf = vanilla_app(t, vanilla_var(t, m), vanilla_var(t, f));
    nfx = vanilla_app(t, vanilla_var(t, n), vanilla_var(t, f));
    nfx = vanilla_app(t, nfx, vanilla_var(t, x));
    nfx = vanilla_app(t, mf, nfx);
    nfx = vanilla_abs(t, x, nfx);
    nfx = vanilla_abs(t, f, nfx);
    nfx = vanilla_abs(t, n, nfx);
    return vanilla_abs(t, m, nfx);
}

uint32_t vanilla_mul(vanilla_terms *t)
{
    uint64_t m, n, f;
    uint32_t body;

    if (!t) {
        return UINT32_MAX;
    }
    m = vanilla_term_fresh(t);
    n = vanilla_term_fresh(t);
    f = vanilla_term_fresh(t);
    body = vanilla_app(t, vanilla_var(t, n), vanilla_var(t, f));
    body = vanilla_app(t, vanilla_var(t, m), body);
    body = vanilla_abs(t, f, body);
    body = vanilla_abs(t, n, body);
    return vanilla_abs(t, m, body);
}

uint32_t vanilla_pow(vanilla_terms *t)
{
    uint64_t m, n;
    uint32_t body;

    if (!t) {
        return UINT32_MAX;
    }
    m = vanilla_term_fresh(t);
    n = vanilla_term_fresh(t);
    body = vanilla_app(t, vanilla_var(t, n), vanilla_var(t, m));
    body = vanilla_abs(t, n, body);
    return vanilla_abs(t, m, body);
}

uint32_t vanilla_pred(vanilla_terms *t)
{
    uint64_t n, f, x, g, h, u1, u2;
    uint32_t step, zero, ident, body;

    if (!t) {
        return UINT32_MAX;
    }
    n = vanilla_term_fresh(t);
    f = vanilla_term_fresh(t);
    x = vanilla_term_fresh(t);
    g = vanilla_term_fresh(t);
    h = vanilla_term_fresh(t);
    u1 = vanilla_term_fresh(t);
    u2 = vanilla_term_fresh(t);
    /* step = \g.\h. h (g f) */
    step = vanilla_app(t, vanilla_var(t, g), vanilla_var(t, f));
    step = vanilla_app(t, vanilla_var(t, h), step);
    step = vanilla_abs(t, h, step);
    step = vanilla_abs(t, g, step);
    /* zero = \u. x, ident = \u. u */
    zero = vanilla_abs(t, u1, vanilla_var(t, x));
    ident = vanilla_abs(t, u2, vanilla_var(t, u2));
    /* body = n step zero ident */
    body = vanilla_app(t, vanilla_var(t, n), step);
    body = vanilla_app(t, body, zero);
    body = vanilla_app(t, body, ident);
    body = vanilla_abs(t, x, body);
    body = vanilla_abs(t, f, body);
    return vanilla_abs(t, n, body);
}

uint32_t vanilla_sub(vanilla_terms *t)
{
    uint64_t m, n;
    uint32_t body, pred;

    if (!t) {
        return UINT32_MAX;
    }
    pred = vanilla_pred(t);
    if (pred == UINT32_MAX) {
        return UINT32_MAX;
    }
    m = vanilla_term_fresh(t);
    n = vanilla_term_fresh(t);
    body = vanilla_app(t, vanilla_var(t, n), pred);
    body = vanilla_app(t, body, vanilla_var(t, m));
    body = vanilla_abs(t, n, body);
    return vanilla_abs(t, m, body);
}

uint32_t vanilla_iszero(vanilla_terms *t)
{
    uint64_t n, x;
    uint32_t k, body, t0, f0;

    if (!t) {
        return UINT32_MAX;
    }
    t0 = vanilla_true(t);
    f0 = vanilla_false(t);
    if (t0 == UINT32_MAX || f0 == UINT32_MAX) {
        return UINT32_MAX;
    }
    n = vanilla_term_fresh(t);
    x = vanilla_term_fresh(t);
    k = vanilla_abs(t, x, f0);          /* \x. false */
    body = vanilla_app(t, vanilla_var(t, n), k);
    body = vanilla_app(t, body, t0);
    return vanilla_abs(t, n, body);
}

uint32_t vanilla_leq(vanilla_terms *t)
{
    uint64_t m, n;
    uint32_t body, sub, z;

    if (!t) {
        return UINT32_MAX;
    }
    sub = vanilla_sub(t);
    z = vanilla_iszero(t);
    if (sub == UINT32_MAX || z == UINT32_MAX) {
        return UINT32_MAX;
    }
    m = vanilla_term_fresh(t);
    n = vanilla_term_fresh(t);
    body = vanilla_app(t, sub, vanilla_var(t, m));
    body = vanilla_app(t, body, vanilla_var(t, n));
    body = vanilla_app(t, z, body);
    body = vanilla_abs(t, n, body);
    return vanilla_abs(t, m, body);
}

/* ---------------------------------------------------------------- */
/* The call-by-need normalizer.                                      */
/*                                                                   */
/* A value is a closure (a lambda plus its environment) or a neutral */
/* (an unbound variable or an opaque op, with a spine of unevaluated */
/* argument thunks).  A thunk memoizes its value, so the fix knot is  */
/* tied by the environment and is forced only when it is used.       */
/* Readback evaluates each closure body under a fresh neutral for    */
/* its binder, which produces a normal form with no LET and no FIX.  */
/* ---------------------------------------------------------------- */

typedef struct vchunk vchunk;
typedef struct vval vval;
typedef struct vthunk vthunk;
typedef struct venv venv;

struct vchunk {
    vchunk *next;
    size_t used;
    size_t cap;
    unsigned char data[];
};

typedef struct {
    vchunk *head;
} varena;

struct vthunk {
    uint32_t term;
    venv *env;
    vval *val;      /* memoized; NULL until forced */
};

struct venv {
    venv *next;
    uint64_t slot;
    vthunk *th;
};

struct vval {
    uint8_t kind;   /* 0 = closure, 1 = neutral */
    uint32_t term;  /* closure: the ABS node; neutral: the VAR/OP node */
    venv *env;      /* closure environment */
    vthunk **args;  /* neutral spine */
    uint32_t nargs, cap;
};

typedef struct {
    vanilla_terms *t;
    uint64_t fuel;
    uint32_t depth;
    int fail;
    int fuel_out;
    varena arena;
} vctx;

/* The C stack is finite even when the fuel is not.  A death loop that
 * never reaches a value stops here as a fuel failure. */
#define VCTX_MAX_DEPTH 8192u

#define VARENA_CHUNK ((size_t)64 * 1024)

static void *va_alloc(varena *a, size_t size)
{
    const size_t align = sizeof(void *);
    const size_t need = (size + align - 1) & ~(align - 1);
    vchunk *c = a->head;
    uintptr_t p;

    if (c) {
        uintptr_t base = (uintptr_t)c->data;

        p = (base + c->used + align - 1) & ~(uintptr_t)(align - 1);
        if (p + need <= base + c->cap) {
            void *r = (void *)p;

            c->used = (size_t)(p - base) + need;
            memset(r, 0, size);
            return r;
        }
    }
    {
        size_t cap = need + align > VARENA_CHUNK ? need + align : VARENA_CHUNK;
        vchunk *n = malloc(sizeof(*n) + cap);

        if (!n) {
            return NULL;
        }
        n->next = a->head;
        n->used = 0;
        n->cap = cap;
        a->head = n;
        p = ((uintptr_t)n->data + align - 1) & ~(uintptr_t)(align - 1);
        n->used = (size_t)(p - (uintptr_t)n->data) + need;
        memset((void *)p, 0, size);
        return (void *)p;
    }
}

static void varena_free(varena *a)
{
    vchunk *c = a->head;

    while (c) {
        vchunk *next = c->next;

        free(c);
        c = next;
    }
    a->head = NULL;
}

static int vspend(vctx *c)
{
    if (c->fail) {
        return 0;
    }
    if (c->fuel == 0) {
        c->fail = 1;
        c->fuel_out = 1;
        return 0;
    }
    c->fuel--;
    return 1;
}

static vval *vval_new(vctx *c)
{
    vval *v = va_alloc(&c->arena, sizeof(*v));

    if (!v) {
        c->fail = 1;
    }
    return v;
}

static vthunk *vthunk_new(vctx *c, uint32_t term, venv *env)
{
    vthunk *th = va_alloc(&c->arena, sizeof(*th));

    if (!th) {
        c->fail = 1;
        return NULL;
    }
    th->term = term;
    th->env = env;
    return th;
}

static venv *venv_push(vctx *c, venv *next, uint64_t slot, vthunk *th)
{
    venv *e = va_alloc(&c->arena, sizeof(*e));

    if (!e) {
        c->fail = 1;
        return NULL;
    }
    e->next = next;
    e->slot = slot;
    e->th = th;
    return e;
}

static int vdepth_enter(vctx *c)
{
    if (c->fail) {
        return 0;
    }
    if (c->depth >= VCTX_MAX_DEPTH) {
        c->fail = 1;
        c->fuel_out = 1;
        return 0;
    }
    c->depth++;
    return 1;
}

static vval *veval_inner(vctx *c, uint32_t r, venv *env);
static uint32_t vquote_inner(vctx *c, vval *v);

static vval *veval(vctx *c, uint32_t r, venv *env)
{
    vval *v;

    if (!vdepth_enter(c)) {
        return NULL;
    }
    v = veval_inner(c, r, env);
    c->depth--;
    return v;
}

static uint32_t vquote(vctx *c, vval *v)
{
    uint32_t q;

    if (!vdepth_enter(c)) {
        return UINT32_MAX;
    }
    q = vquote_inner(c, v);
    c->depth--;
    return q;
}

static vval *vforce(vctx *c, vthunk *th)
{
    if (th->val) {
        return th->val;
    }
    if (!vspend(c)) {
        return NULL;
    }
    th->val = veval(c, th->term, th->env);
    return th->val;
}

static vval *vneutral(vctx *c, uint32_t term)
{
    vval *v = vval_new(c);

    if (!v) {
        return NULL;
    }
    v->kind = 1;
    v->term = term;
    return v;
}

/* Neutral application is copy-on-append: a memoized neutral is shared
 * by every use of its thunk, so appending in place would let one use
 * poison another (and `x x` would create a cycle).  The copy keeps the
 * shared value immutable. */
static vval *vneutral_apply(vctx *c, vval *f, vthunk *th)
{
    uint32_t n = f->nargs;
    vval *out = vval_new(c);

    if (!out) {
        return NULL;
    }
    out->kind = 1;
    out->term = f->term;
    out->env = f->env;
    out->args = va_alloc(&c->arena, (size_t)(n + 1) * sizeof(*out->args));
    if (!out->args) {
        c->fail = 1;
        return NULL;
    }
    if (n) {
        memcpy(out->args, f->args, (size_t)n * sizeof(*out->args));
    }
    out->args[n] = th;
    out->nargs = n + 1;
    out->cap = n + 1;
    return out;
}

static vval *veval_inner(vctx *c, uint32_t r, venv *env)
{
    const vanilla_term *n;
    vval *out;

    if (!vspend(c)) {
        return NULL;
    }
    if (r >= c->t->n) {
        c->fail = 1;
        return NULL;
    }
    n = &c->t->v[r];
    switch (n->kind) {
    case VANILLA_VAR:
        for (venv *e = env; e; e = e->next) {
            if (e->slot == n->id) {
                return vforce(c, e->th);
            }
        }
        return vneutral(c, r);
    case VANILLA_OP:
        return vneutral(c, r);
    case VANILLA_ABS:
        out = vval_new(c);
        if (!out) {
            return NULL;
        }
        out->kind = 0;
        out->term = r;
        out->env = env;
        return out;
    case VANILLA_APP: {
        vval *f = veval(c, n->a, env);

        if (!f || c->fail) {
            return NULL;
        }
        if (f->kind == 0) {
            vanilla_term a = c->t->v[f->term];
            vthunk *th = vthunk_new(c, n->b, env);
            venv *e2;

            if (!th) {
                return NULL;
            }
            e2 = venv_push(c, f->env, a.id, th);
            if (!e2) {
                return NULL;
            }
            return veval(c, a.a, e2);
        }
        {
            vthunk *th = vthunk_new(c, n->b, env);

            if (!th) {
                return NULL;
            }
            return vneutral_apply(c, f, th);
        }
    }
    case VANILLA_LET: {
        vthunk *th = vthunk_new(c, n->a, env);
        venv *e2;

        if (!th) {
            return NULL;
        }
        e2 = venv_push(c, env, n->id, th);
        if (!e2) {
            return NULL;
        }
        return veval(c, n->b, e2);
    }
    case VANILLA_FIX: {
        vthunk *th = vthunk_new(c, r, env);
        venv *e2;

        if (!th) {
            return NULL;
        }
        e2 = venv_push(c, env, n->id, th);
        if (!e2) {
            return NULL;
        }
        return veval(c, n->a, e2);
    }
    default:
        c->fail = 1;
        return NULL;
    }
}

static uint32_t vquote_inner(vctx *c, vval *v)
{
    if (!vspend(c) || !v) {
        return UINT32_MAX;
    }
    if (v->kind == 0) {
        /* Copy the node: interning the quoted body below can realloc
         * t->v, and a pointer into the old array would dangle. */
        vanilla_term a = c->t->v[v->term];
        uint64_t s = vanilla_term_fresh(c->t);
        uint32_t vt = vanilla_var(c->t, s);
        vthunk *th;
        venv *e2;
        vval *body;
        uint32_t b;

        if (vt == UINT32_MAX) {
            c->fail = 1;
            return UINT32_MAX;
        }
        th = vthunk_new(c, vt, NULL);
        if (!th) {
            return UINT32_MAX;
        }
        e2 = venv_push(c, v->env, a.id, th);
        if (!e2) {
            return UINT32_MAX;
        }
        body = veval(c, a.a, e2);
        if (!body) {
            return UINT32_MAX;
        }
        b = vquote(c, body);
        if (b == UINT32_MAX) {
            return UINT32_MAX;
        }
        return vanilla_abs(c->t, s, b);
    }
    {
        vanilla_term h = c->t->v[v->term];
        uint32_t out;

        if (h.kind == VANILLA_OP) {
            out = vanilla_term_add(c->t, VANILLA_OP, h.id,
                                   UINT32_MAX, UINT32_MAX);
        } else if (h.kind == VANILLA_VAR) {
            out = vanilla_var(c->t, h.id);
        } else {
            c->fail = 1;
            return UINT32_MAX;
        }
        if (out == UINT32_MAX) {
            c->fail = 1;
            return UINT32_MAX;
        }
        for (uint32_t i = 0; i < v->nargs; i++) {
            vval *arg = vforce(c, v->args[i]);
            uint32_t aq;

            if (!arg) {
                return UINT32_MAX;
            }
            aq = vquote(c, arg);
            if (aq == UINT32_MAX) {
                return UINT32_MAX;
            }
            out = vanilla_app(c->t, out, aq);
            if (out == UINT32_MAX) {
                c->fail = 1;
                return UINT32_MAX;
            }
        }
        return out;
    }
}

int vanilla_normal_form(vanilla_terms *t, uint32_t root, uint64_t fuel,
                        uint32_t *out)
{
    vctx c;
    vval *v;
    uint32_t nf;
    int rc;

    if (!t || !out || root == UINT32_MAX || root >= t->n) {
        return VANILLA_ERR_TERM;
    }
    memset(&c, 0, sizeof(c));
    c.t = t;
    c.fuel = fuel ? fuel : VANILLA_FUEL_DEFAULT;
    v = veval(&c, root, NULL);
    nf = v ? vquote(&c, v) : UINT32_MAX;
    if (!c.fail && nf != UINT32_MAX) {
        *out = nf;
        rc = VANILLA_OK;
    } else {
        rc = c.fuel_out ? VANILLA_ERR_FUEL : VANILLA_ERR_TERM;
    }
    varena_free(&c.arena);
    return rc;
}

int vanilla_church_value(const vanilla_terms *t, uint32_t root,
                         uint32_t *num)
{
    const vanilla_term *outer, *inner;
    uint64_t f, x;
    uint32_t body, count = 0;

    if (!t || !num || root == UINT32_MAX || root >= t->n) {
        return VANILLA_ERR_TERM;
    }
    outer = &t->v[root];
    if (outer->kind != VANILLA_ABS || outer->a >= t->n) {
        return VANILLA_ERR_TERM;
    }
    f = outer->id;
    inner = &t->v[outer->a];
    if (inner->kind != VANILLA_ABS || inner->a >= t->n) {
        return VANILLA_ERR_TERM;
    }
    x = inner->id;
    body = inner->a;
    while (body < t->n && t->v[body].kind == VANILLA_APP) {
        const vanilla_term *ap = &t->v[body];

        if (ap->a >= t->n || ap->b >= t->n) {
            return VANILLA_ERR_TERM;
        }
        if (t->v[ap->a].kind != VANILLA_VAR || t->v[ap->a].id != f) {
            return VANILLA_ERR_TERM;
        }
        if (count == UINT32_MAX) {
            return VANILLA_ERR_TERM;
        }
        count++;
        body = ap->b;
    }
    if (body >= t->n || t->v[body].kind != VANILLA_VAR ||
        t->v[body].id != x) {
        return VANILLA_ERR_TERM;
    }
    *num = count;
    return VANILLA_OK;
}

int vanilla_bool_value(const vanilla_terms *t, uint32_t root, int *truth)
{
    const vanilla_term *outer, *inner, *body;

    if (!t || !truth || root == UINT32_MAX || root >= t->n) {
        return VANILLA_ERR_TERM;
    }
    outer = &t->v[root];
    if (outer->kind != VANILLA_ABS || outer->a >= t->n) {
        return VANILLA_ERR_TERM;
    }
    inner = &t->v[outer->a];
    if (inner->kind != VANILLA_ABS || inner->a >= t->n) {
        return VANILLA_ERR_TERM;
    }
    body = &t->v[inner->a];
    if (body->kind != VANILLA_VAR) {
        return VANILLA_ERR_TERM;
    }
    if (body->id == outer->id) {
        *truth = 1;
        return VANILLA_OK;
    }
    if (body->id == inner->id) {
        *truth = 0;
        return VANILLA_OK;
    }
    return VANILLA_ERR_TERM;
}

int vanilla_run(vanilla_terms *t, uint32_t root, uint64_t fuel,
                uint32_t *num)
{
    uint32_t nf;
    int rc = vanilla_normal_form(t, root, fuel, &nf);

    if (rc != VANILLA_OK) {
        return rc;
    }
    return vanilla_church_value(t, nf, num);
}

int vanilla_run_bool(vanilla_terms *t, uint32_t root, uint64_t fuel,
                     int *truth)
{
    uint32_t nf;
    int rc = vanilla_normal_form(t, root, fuel, &nf);

    if (rc != VANILLA_OK) {
        return rc;
    }
    return vanilla_bool_value(t, nf, truth);
}

/* ---------------------------------------------------------------- */
/* The DreamCoder abstraction step: the library and the mining walk. */
/* ---------------------------------------------------------------- */

uint32_t vanilla_mine(vanilla_terms *t, const uint32_t *roots,
                      uint32_t nroots, vanilla_library *l,
                      uint32_t min_size)
{
    return vanilla_mine_n(t, roots, nroots, l, min_size, 1);
}

void vanilla_library_init(vanilla_library *l)
{
    if (!l) {
        return;
    }
    memset(l, 0, sizeof(*l));
}

void vanilla_library_free(vanilla_library *l)
{
    uint32_t i;

    if (!l) {
        return;
    }
    for (i = 0; i < l->n; i++) {
        free(l->v[i].params);
    }
    free(l->v);
    memset(l, 0, sizeof(*l));
}

uint32_t vanilla_library_add(vanilla_library *l, uint32_t body,
                             uint32_t arity, const uint64_t *params)
{
    vanilla_abst *v;
    uint32_t cap, i;

    if (!l) {
        return UINT32_MAX;
    }
    if (l->n == l->cap) {
        cap = l->cap ? l->cap * 2 : 16;
        v = realloc(l->v, (size_t)cap * sizeof(*v));
        if (!v) {
            return UINT32_MAX;
        }
        l->v = v;
        l->cap = cap;
    }
    l->v[l->n].params = arity ?
        malloc((size_t)arity * sizeof(uint64_t)) : NULL;
    if (arity && !l->v[l->n].params) {
        return UINT32_MAX;
    }
    l->v[l->n].body = body;
    l->v[l->n].arity = arity;
    l->v[l->n].shape = 0;
    for (i = 0; i < arity; i++) {
        l->v[l->n].params[i] = params ? params[i] : i;
    }
    return l->n++;
}

static uint64_t lkey_mix(uint64_t x)
{
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebULL;
    x ^= x >> 31;
    return x;
}

/* The mining walk: the bound slots get a de Bruijn index, the free
 * slots get the canonical index of their first occurrence. */
typedef struct {
    uint64_t *binder;
    uint32_t nbind, cbind;
    uint64_t *free_old;
    uint32_t nfree, cfree;
    uint32_t size;
} mwalk;

typedef struct {
    uint64_t hash;
    uint32_t count;
    uint32_t size;
    uint32_t nfree;
    uint64_t *free_old;    /* owned */
    uint32_t rep;
} mcand;

static int mvec_grow(uint64_t **v, uint32_t *cap, uint32_t need)
{
    uint32_t c = *cap ? *cap : 16;
    uint64_t *p;

    while (c < need) {
        if (c > UINT32_MAX / 2) {
            return -1;
        }
        c *= 2;
    }
    if (c == *cap) {
        return 0;
    }
    p = realloc(*v, (size_t)c * sizeof(*p));
    if (!p) {
        return -1;
    }
    *v = p;
    *cap = c;
    return 0;
}

static uint32_t mfree(mwalk *w, uint64_t slot)
{
    uint32_t i;

    for (i = 0; i < w->nfree; i++) {
        if (w->free_old[i] == slot) {
            return i;
        }
    }
    if (mvec_grow(&w->free_old, &w->cfree, w->nfree + 1) != 0) {
        return 0;
    }
    w->free_old[w->nfree] = slot;
    return w->nfree++;
}

static uint64_t ltag(uint64_t tag, uint64_t v)
{
    return lkey_mix(0x9e3779b97f4a7c15ULL + tag) ^
           lkey_mix(0xc2b2ae3d27d4eb4fULL + v);
}

static uint64_t mcanon(const vanilla_terms *t, uint32_t r, mwalk *w,
                       uint32_t depth)
{
    const vanilla_term *n;
    uint64_t ha, hb;

    (void)depth;
    if (r == UINT32_MAX || r >= t->n) {
        return 0;
    }
    n = &t->v[r];
    w->size++;
    switch (n->kind) {
    case VANILLA_VAR: {
        uint32_t i;
        int db = -1;

        for (i = w->nbind; i-- > 0; ) {
            if (w->binder[i] == n->id) {
                db = (int)(w->nbind - 1 - i);
                break;
            }
        }
        if (db >= 0) {
            return ltag(1, (uint64_t)db);
        }
        if (t->param_base && n->id >= t->param_base) {
            return ltag(2, (uint64_t)mfree(w, n->id));
        }
        /* a constant register: the concrete token is part of the shape */
        return ltag(3, n->id);
    }
    case VANILLA_OP:
        /* *0xN is opaque and has no children. */
        return ltag(4, n->id);
    case VANILLA_APP:
        ha = mcanon(t, n->a, w, depth + 1);
        hb = mcanon(t, n->b, w, depth + 1);
        return lkey_mix(0x4000 + ha) ^ lkey_mix(0x5000 + hb);
    case VANILLA_ABS:
    case VANILLA_LET:
    case VANILLA_FIX: {
        uint64_t hv = 0;
        uint32_t body = (n->kind == VANILLA_LET) ? n->b : n->a;

        if (n->kind == VANILLA_LET) {
            hv = mcanon(t, n->a, w, depth + 1);
        }
        if (mvec_grow(&w->binder, &w->cbind, w->nbind + 1) != 0) {
            return 0;
        }
        w->binder[w->nbind] = n->id;
        w->nbind++;
        hb = mcanon(t, body, w, depth + 1);
        w->nbind--;
        return lkey_mix(0x6000 + hv) ^ lkey_mix(0x7000 + hb + n->kind);
    }
    default:
        return 0;
    }
}

static int mcand_grow(mcand **cs, uint32_t *cap, uint32_t need)
{
    uint32_t c = *cap ? *cap : 1024;
    mcand *p;

    while (c < need) {
        if (c > UINT32_MAX / 2) {
            return -1;
        }
        c *= 2;
    }
    if (c == *cap) {
        return 0;
    }
    p = realloc(*cs, (size_t)c * sizeof(*p));
    if (!p) {
        return -1;
    }
    *cs = p;
    *cap = c;
    return 0;
}

static void mine_subterms(const vanilla_terms *t, uint32_t root,
                          uint32_t min_size, mcand **csp, uint32_t *nc,
                          uint32_t *cap)
{
    uint8_t *vis;
    uint32_t *stack;
    uint32_t sp = 0, v, i;
    mwalk w;

    if (root == UINT32_MAX) {
        return;
    }
    vis = calloc(t->n, 1);
    stack = malloc((size_t)t->n * sizeof(*stack));
    if (!vis || !stack) {
        free(vis);
        free(stack);
        return;
    }
    memset(&w, 0, sizeof(w));
    stack[sp++] = root;
    vis[root] = 1;
    while (sp) {
        mcand *cs = *csp;
        uint64_t h;

        v = stack[--sp];
        w.nbind = 0;
        w.nfree = 0;
        w.size = 0;
        h = mcanon(t, v, &w, 0);
        if (w.size >= min_size) {
            for (i = 0; i < *nc; i++) {
                if (cs[i].hash == h) {
                    break;
                }
            }
            if (i == *nc) {
                if (mcand_grow(csp, cap, *nc + 1) != 0) {
                    break;
                }
                cs = *csp;
                memset(&cs[i], 0, sizeof(cs[i]));
                cs[i].free_old = w.nfree ?
                    malloc((size_t)w.nfree * sizeof(uint64_t)) : NULL;
                if (w.nfree && !cs[i].free_old) {
                    break;
                }
                cs[i].hash = h;
                cs[i].size = w.size;
                cs[i].nfree = w.nfree;
                memcpy(cs[i].free_old, w.free_old,
                       (size_t)w.nfree * sizeof(uint64_t));
                cs[i].rep = v;
                (*nc)++;
            }
            cs[i].count++;
        }
        {
            const vanilla_term *n = &t->v[v];

            if (n->a != UINT32_MAX && n->a < t->n && !vis[n->a]) {
                vis[n->a] = 1;
                stack[sp++] = n->a;
            }
            if (n->b != UINT32_MAX && n->b < t->n && !vis[n->b]) {
                vis[n->b] = 1;
                stack[sp++] = n->b;
            }
        }
    }
    free(w.binder);
    free(w.free_old);
    free(vis);
    free(stack);
}

static uint32_t mcopy(vanilla_terms *t, uint32_t r,
                      const uint64_t *free_old, const uint64_t *param,
                      uint32_t nfree, uint64_t *oldb, uint64_t *newb,
                      uint32_t nbind)
{
    /* By value: recursion can realloc t->v. */
    vanilla_term n = t->v[r];
    uint32_t i;

    switch (n.kind) {
    case VANILLA_VAR:
        for (i = nbind; i-- > 0; ) {
            if (oldb[i] == n.id) {
                return vanilla_var(t, newb[i]);
            }
        }
        for (i = 0; i < nfree; i++) {
            if (free_old[i] == n.id) {
                return vanilla_var(t, param[i]);
            }
        }
        /* a constant register stays a concrete token in the body */
        if (t->param_base && n.id < t->param_base) {
            return vanilla_var(t, n.id);
        }
        return UINT32_MAX;
    case VANILLA_OP:
        /* an operator is a leaf: it has no children to copy */
        return vanilla_term_add(t, VANILLA_OP, n.id, UINT32_MAX,
                                UINT32_MAX);
    case VANILLA_APP: {
        uint32_t a = mcopy(t, n.a, free_old, param, nfree, oldb, newb,
                           nbind);
        uint32_t b = mcopy(t, n.b, free_old, param, nfree, oldb, newb,
                           nbind);

        if (a == UINT32_MAX || b == UINT32_MAX) {
            return UINT32_MAX;
        }
        return vanilla_term_add(t, n.kind, n.id, a, b);
    }
    case VANILLA_ABS:
    case VANILLA_FIX: {
        uint64_t ns = vanilla_term_fresh(t);
        uint32_t body;

        oldb[nbind] = n.id;
        newb[nbind] = ns;
        body = mcopy(t, n.a, free_old, param, nfree, oldb, newb,
                     nbind + 1);
        if (body == UINT32_MAX) {
            return UINT32_MAX;
        }
        return vanilla_term_add(t, n.kind, ns, body, UINT32_MAX);
    }
    case VANILLA_LET: {
        uint64_t ns = vanilla_term_fresh(t);
        uint32_t val, body;

        val = mcopy(t, n.a, free_old, param, nfree, oldb, newb, nbind);
        oldb[nbind] = n.id;
        newb[nbind] = ns;
        body = mcopy(t, n.b, free_old, param, nfree, oldb, newb,
                     nbind + 1);
        if (val == UINT32_MAX || body == UINT32_MAX) {
            return UINT32_MAX;
        }
        return vanilla_term_add(t, VANILLA_LET, ns, val, body);
    }
    default:
        return UINT32_MAX;
    }
}

uint32_t vanilla_mine_n(vanilla_terms *t, const uint32_t *roots,
                        uint32_t nroots, vanilla_library *l,
                        uint32_t min_size, uint32_t min_count)
{
    mcand *cs = NULL;
    uint32_t nc = 0, cap = 0, added = 0, i;
    uint64_t *oldb = NULL, *newb = NULL;

    if (!t || !l || !roots || nroots == 0) {
        return 0;
    }
    if (mcand_grow(&cs, &cap, 1024) != 0) {
        return 0;
    }
    if (t->n) {
        oldb = malloc((size_t)t->n * sizeof(uint64_t));
        newb = malloc((size_t)t->n * sizeof(uint64_t));
        if (!oldb || !newb) {
            free(oldb);
            free(newb);
            free(cs);
            return 0;
        }
    }
    for (i = 0; i < nroots; i++) {
        mine_subterms(t, roots[i], min_size, &cs, &nc, &cap);
    }
    for (i = 0; i < nc; i++) {
        mcand *c = &cs[i];
        uint64_t *param;
        uint32_t body, k, libid, q;

        if (c->count < (min_count ? min_count : 1)) {
            continue;
        }
        if (c->hash != 0) {
            for (q = 0; q < l->n; q++) {
                if (l->v[q].shape == c->hash) {
                    break;
                }
            }
            if (q < l->n) {
                c->count = 0;
                continue;
            }
        }
        param = c->nfree ?
            malloc((size_t)c->nfree * sizeof(uint64_t)) : NULL;
        if (c->nfree && !param) {
            c->count = 0;
            continue;
        }
        for (k = 0; k < c->nfree; k++) {
            param[k] = vanilla_term_fresh(t);
        }
        body = mcopy(t, c->rep, c->free_old, param, c->nfree, oldb,
                     newb, 0);
        if (body == UINT32_MAX) {
            free(param);
            c->count = 0;
            continue;
        }
        libid = vanilla_library_add(l, body, c->nfree, param);
        if (libid == UINT32_MAX) {
            free(param);
            c->count = 0;
            continue;
        }
        l->v[libid].shape = c->hash;
        free(param);
        added++;
        c->count = 0;
    }
    for (i = 0; i < nc; i++) {
        free(cs[i].free_old);
    }
    free(cs);
    free(oldb);
    free(newb);
    return added;
}

/* ---- the incremental miner: a persistent candidate table ---- */

struct vanilla_miner {
    vanilla_terms *t;
    uint32_t min_size, min_count;
    mcand *cs;
    uint32_t n, cap;
    uint32_t *tab;      /* hash -> candidate index + 1 */
    uint32_t tcap;
    uint8_t *learned;   /* per candidate */
    uint32_t *dirty;
    uint32_t nd, dcap;
    uint8_t *vis;
    uint32_t *stack;
    uint32_t vcap;
};

vanilla_miner *vanilla_miner_new(vanilla_terms *t, uint32_t min_size,
                                 uint32_t min_count)
{
    vanilla_miner *m;

    if (!t) {
        return NULL;
    }
    m = calloc(1, sizeof(*m));
    if (!m) {
        return NULL;
    }
    m->t = t;
    m->min_size = min_size ? min_size : 2;
    /* no gate by default: a subterm is learned the first time it is
       seen; the gate is optional insurance, not a requirement */
    m->min_count = min_count ? min_count : 1;
    return m;
}

static int miner_dirty(vanilla_miner *m, uint32_t idx)
{
    if (m->nd == m->dcap) {
        uint32_t cap = m->dcap ? m->dcap * 2 : 256;
        uint32_t *q = realloc(m->dirty, (size_t)cap * sizeof(*q));

        if (!q) {
            return -1;
        }
        m->dirty = q;
        m->dcap = cap;
    }
    m->dirty[m->nd++] = idx;
    return 0;
}

static int miner_tab_grow(vanilla_miner *m)
{
    uint32_t cap = m->tcap ? m->tcap * 2 : 4096;
    uint32_t *tab = calloc(cap, sizeof(*tab));

    if (!tab) {
        return -1;
    }
    for (uint32_t i = 0; i < m->n; i++) {
        uint32_t s = (uint32_t)(m->cs[i].hash * 2654435761u) & (cap - 1);

        while (tab[s]) {
            s = (s + 1) & (cap - 1);
        }
        tab[s] = i + 1;
    }
    free(m->tab);
    m->tab = tab;
    m->tcap = cap;
    return 0;
}

static int miner_find(const vanilla_miner *m, uint64_t h, uint32_t *idx)
{
    uint32_t s;

    if (!m->tcap) {
        return 0;
    }
    s = (uint32_t)(h * 2654435761u) & (m->tcap - 1);
    while (m->tab[s]) {
        uint32_t i = m->tab[s] - 1;

        if (m->cs[i].hash == h) {
            *idx = i;
            return 1;
        }
        s = (s + 1) & (m->tcap - 1);
    }
    return 0;
}

int vanilla_miner_add(vanilla_miner *m, uint32_t root)
{
    vanilla_terms *t;
    mwalk w;
    int had = 0;

    if (!m || root == UINT32_MAX || root >= m->t->n) {
        return -1;
    }
    t = m->t;
    if (m->vcap < t->n) {
        uint8_t *vis = realloc(m->vis, t->n);
        uint32_t *st = realloc(m->stack, (size_t)t->n * sizeof(*st));

        if (!vis || !st) {
            free(vis);
            free(st);
            return -1;
        }
        m->vis = vis;
        m->stack = st;
        m->vcap = t->n;
    }
    memset(m->vis, 0, t->n);
    memset(&w, 0, sizeof(w));
    m->stack[0] = root;
    m->vis[root] = 1;
    {
        uint32_t sp = 1;

        while (sp) {
            uint32_t v = m->stack[--sp];
            const vanilla_term *node = &t->v[v];
            uint64_t h;

            w.nbind = 0;
            w.nfree = 0;
            w.size = 0;
            h = mcanon(t, v, &w, 0);
            if (h && w.size >= m->min_size) {
                uint32_t idx;

                if (miner_find(m, h, &idx)) {
                    m->cs[idx].count++;
                    (void)miner_dirty(m, idx);
                } else {
                    if (m->n == m->cap) {
                        uint32_t cap = m->cap ? m->cap * 2 : 4096;
                        mcand *q = realloc(m->cs, (size_t)cap * sizeof(*q));
                        uint8_t *lq = realloc(m->learned, cap);

                        if (q) {
                            m->cs = q;
                            m->cap = cap;
                        }
                        if (lq) {
                            m->learned = lq;
                        }
                        if (!q || !lq) {
                            break;
                        }
                    }
                    if ((uint64_t)(m->n + 1) * 10 >= (uint64_t)m->tcap * 7) {
                        if (miner_tab_grow(m) != 0) {
                            break;
                        }
                    }
                    idx = m->n++;
                    memset(&m->cs[idx], 0, sizeof(m->cs[idx]));
                    m->learned[idx] = 0;
                    m->cs[idx].hash = h;
                    m->cs[idx].size = w.size;
                    m->cs[idx].nfree = w.nfree;
                    m->cs[idx].free_old = w.nfree
                        ? malloc((size_t)w.nfree * sizeof(uint64_t)) : NULL;
                    if (w.nfree && !m->cs[idx].free_old) {
                        m->n--;
                        break;
                    }
                    memcpy(m->cs[idx].free_old, w.free_old,
                           (size_t)w.nfree * sizeof(uint64_t));
                    m->cs[idx].rep = v;
                    m->cs[idx].count = 1;
                    {
                        uint32_t s = (uint32_t)(h * 2654435761u) &
                                     (m->tcap - 1);

                        while (m->tab[s]) {
                            s = (s + 1) & (m->tcap - 1);
                        }
                        m->tab[s] = idx + 1;
                    }
                    (void)miner_dirty(m, idx);
                }
            }
            if (node->kind != VANILLA_VAR && node->kind != VANILLA_OP) {
                if (node->a != UINT32_MAX && node->a < t->n &&
                    !m->vis[node->a]) {
                    m->vis[node->a] = 1;
                    m->stack[sp++] = node->a;
                }
                if (node->b != UINT32_MAX && node->b < t->n &&
                    !m->vis[node->b]) {
                    m->vis[node->b] = 1;
                    m->stack[sp++] = node->b;
                }
            }
        }
    }
    free(w.binder);
    free(w.free_old);
    (void)had;
    return 0;
}

uint32_t vanilla_miner_harvest(vanilla_miner *m, vanilla_library *l)
{
    vanilla_terms *t;
    uint64_t *oldb = NULL, *newb = NULL;
    uint32_t added = 0;

    if (!m || !l) {
        return 0;
    }
    t = m->t;
    if (t->n) {
        oldb = malloc((size_t)t->n * sizeof(uint64_t));
        newb = malloc((size_t)t->n * sizeof(uint64_t));
        if (!oldb || !newb) {
            free(oldb);
            free(newb);
            return 0;
        }
    }
    for (uint32_t d = 0; d < m->nd; d++) {
        uint32_t idx = m->dirty[d];
        mcand *c = &m->cs[idx];
        uint64_t *param;
        uint32_t body, libid;

        if (m->learned[idx] || c->count < m->min_count) {
            continue;
        }
        param = c->nfree ?
            malloc((size_t)c->nfree * sizeof(uint64_t)) : NULL;
        if (c->nfree && !param) {
            continue;
        }
        for (uint32_t k = 0; k < c->nfree; k++) {
            param[k] = vanilla_term_fresh(t);
        }
        body = mcopy(t, c->rep, c->free_old, param, c->nfree, oldb,
                     newb, 0);
        if (body != UINT32_MAX) {
            libid = vanilla_library_add(l, body, c->nfree, param);
            if (libid != UINT32_MAX) {
                l->v[libid].shape = c->hash;
                m->learned[idx] = 1;
                added++;
            }
        }
        free(param);
    }
    m->nd = 0;
    free(oldb);
    free(newb);
    return added;
}

void vanilla_miner_free(vanilla_miner *m)
{
    if (!m) {
        return;
    }
    for (uint32_t i = 0; i < m->n; i++) {
        free(m->cs[i].free_old);
    }
    free(m->cs);
    free(m->tab);
    free(m->learned);
    free(m->dirty);
    free(m->vis);
    free(m->stack);
    free(m);
}

uint64_t vanilla_shape(const vanilla_terms *t, uint32_t body)
{
    mwalk w;
    uint64_t h;

    if (!t || body == UINT32_MAX || body >= t->n) {
        return 0;
    }
    memset(&w, 0, sizeof(w));
    h = mcanon(t, body, &w, 0);
    free(w.binder);
    free(w.free_old);
    return h;
}

/* The register readout: the free slots of the normal form, left to
 * right.  A bound slot is a parameter, not a value, so it is skipped. */
#define RO_MAXB 32

static void readout_rec(const vanilla_terms *t, uint32_t r, uint64_t *bind,
                        uint32_t nbind, uint64_t *out, uint32_t max,
                        uint32_t *n, uint32_t depth)
{
    const vanilla_term *nd;

    if (r == UINT32_MAX || depth > 256 || *n >= max) {
        return;
    }
    nd = &t->v[r];
    switch (nd->kind) {
    case VANILLA_VAR: {
        uint32_t i;
        int bound = 0;

        for (i = 0; i < nbind; i++) {
            if (bind[i] == nd->id) {
                bound = 1;
                break;
            }
        }
        if (!bound) {
            out[(*n)++] = nd->id;
        }
        break;
    }
    case VANILLA_ABS:
    case VANILLA_FIX:
        if (nbind < RO_MAXB) {
            bind[nbind] = nd->id;
        }
        readout_rec(t, nd->a, bind, nbind + 1, out, max, n, depth + 1);
        break;
    case VANILLA_LET:
        if (nbind < RO_MAXB) {
            bind[nbind] = nd->id;
        }
        readout_rec(t, nd->b, bind, nbind + 1, out, max, n, depth + 1);
        break;
    default:
        readout_rec(t, nd->a, bind, nbind, out, max, n, depth + 1);
        readout_rec(t, nd->b, bind, nbind, out, max, n, depth + 1);
        break;
    }
}

uint32_t vanilla_readout(const vanilla_terms *t, uint32_t root,
                         uint64_t *out, uint32_t max)
{
    uint64_t bind[RO_MAXB];
    uint32_t n = 0;

    if (!t || root == UINT32_MAX || !out || max == 0) {
        return 0;
    }
    readout_rec(t, root, bind, 0, out, max, &n, 0);
    return n;
}

static void term_print(FILE *f, const vanilla_terms *t, uint32_t i)
{
    const vanilla_term *n;

    if (i >= t->n) {
        fputc('?', f);
        return;
    }
    n = &t->v[i];
    switch (n->kind) {
    case VANILLA_VAR:
        fprintf(f, "#0x%llx", (unsigned long long)n->id);
        break;
    case VANILLA_OP:
        fprintf(f, "*0x%llx", (unsigned long long)n->id);
        break;
    case VANILLA_ABS:
        fprintf(f, "(\\#0x%llx. ", (unsigned long long)n->id);
        term_print(f, t, n->a);
        fputc(')', f);
        break;
    case VANILLA_APP:
        fputc('(', f);
        term_print(f, t, n->a);
        fputc(' ', f);
        term_print(f, t, n->b);
        fputc(')', f);
        break;
    case VANILLA_LET:
        fprintf(f, "(let #0x%llx = ", (unsigned long long)n->id);
        term_print(f, t, n->a);
        fputs(" in ", f);
        term_print(f, t, n->b);
        fputc(')', f);
        break;
    case VANILLA_FIX:
        fprintf(f, "(fix #0x%llx. ", (unsigned long long)n->id);
        term_print(f, t, n->a);
        fputc(')', f);
        break;
    default:
        fputc('?', f);
        break;
    }
}

int vanilla_term_write(const vanilla_terms *t, uint32_t root, FILE *f)
{
    if (!t || !f || root >= t->n) {
        return -1;
    }
    term_print(f, t, root);
    return 0;
}

/* ---------------------------------------------------------------- */
/* Surface syntax: braced symbol sets, underscore array cells, star  */
/* symbols, and named (let-bound) shared subterms.  Every walk is    */
/* reachable-only: the cost is the term, never the whole arena.      */
/* Read-only: the term, the DAG and every semantic stay put.         */
/* ---------------------------------------------------------------- */

typedef struct {
    uint64_t *v;
    uint32_t n, cap;
} id_vec;

static int id_push(id_vec *a, uint64_t id)
{
    if (a->n == a->cap) {
        uint32_t cap = a->cap ? a->cap * 2 : 16;
        uint64_t *v = realloc(a->v, (size_t)cap * sizeof(*v));

        if (!v) {
            return -1;
        }
        a->v = v;
        a->cap = cap;
    }
    a->v[a->n++] = id;
    return 0;
}

static int id_cmp(const void *pa, const void *pb)
{
    uint64_t a = *(const uint64_t *)pa;
    uint64_t b = *(const uint64_t *)pb;

    return a < b ? -1 : (a > b ? 1 : 0);
}

static int id_has(const id_vec *a, uint64_t id)
{
    uint32_t lo = 0, hi = a->n;

    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;

        if (a->v[mid] == id) {
            return 1;
        }
        if (a->v[mid] < id) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return 0;
}

typedef struct {
    uint32_t *v;
    uint32_t n, cap;
} uvec;

static int u32_push(uvec *a, uint32_t id)
{
    if (a->n == a->cap) {
        uint32_t cap = a->cap ? a->cap * 2 : 16;
        uint32_t *v = realloc(a->v, (size_t)cap * sizeof(*v));

        if (!v) {
            return -1;
        }
        a->v = v;
        a->cap = cap;
    }
    a->v[a->n++] = id;
    return 0;
}

static int u32_cmp(const void *pa, const void *pb)
{
    uint32_t a = *(const uint32_t *)pa;
    uint32_t b = *(const uint32_t *)pb;

    return a < b ? -1 : (a > b ? 1 : 0);
}

/* An open-addressed set of node indices: a DFS never scans the arena. */
typedef struct {
    uint32_t *key;
    uint8_t *used;
    uint32_t mask, n;
} id_set;

static void set_free(id_set *s)
{
    free(s->key);
    free(s->used);
    memset(s, 0, sizeof(*s));
}

static int set_grow(id_set *s)
{
    uint32_t oldcap = s->mask ? s->mask + 1 : 0;
    uint32_t cap = oldcap ? oldcap * 2 : 64;
    uint32_t *key = malloc((size_t)cap * sizeof(*key));
    uint8_t *used = calloc(cap, 1);
    uint32_t i;

    if (!key || !used) {
        free(key);
        free(used);
        return -1;
    }
    for (i = 0; i < oldcap; i++) {
        uint32_t h;

        if (!s->used[i]) {
            continue;
        }
        h = (s->key[i] * 2654435761u) & (cap - 1);
        while (used[h]) {
            h = (h + 1) & (cap - 1);
        }
        used[h] = 1;
        key[h] = s->key[i];
    }
    free(s->key);
    free(s->used);
    s->key = key;
    s->used = used;
    s->mask = cap - 1;
    return 0;
}

static int set_add(id_set *s, uint32_t id)
{
    uint32_t h;

    if (!s->mask || (s->n + 1) * 10 >= (s->mask + 1) * 7) {
        if (set_grow(s) != 0) {
            return -1;
        }
    }
    h = (id * 2654435761u) & s->mask;
    while (s->used[h]) {
        if (s->key[h] == id) {
            return 0;
        }
        h = (h + 1) & s->mask;
    }
    s->used[h] = 1;
    s->key[h] = id;
    s->n++;
    return 0;
}

static int set_has(const id_set *s, uint32_t id)
{
    uint32_t h;

    if (!s->mask) {
        return 0;
    }
    h = (id * 2654435761u) & s->mask;
    while (s->used[h]) {
        if (s->key[h] == id) {
            return 1;
        }
        h = (h + 1) & s->mask;
    }
    return 0;
}

/* Every node reachable from root, sorted by arena index (children
 * first: a constructor is interned after its children). */
static int reachable(const vanilla_terms *t, uint32_t root, uvec *out)
{
    id_set seen = { 0 };
    uvec stack = { 0 }, vec = { 0 };

    memset(out, 0, sizeof(*out));
    if (u32_push(&stack, root) != 0) {
        return -1;
    }
    while (stack.n) {
        uint32_t r = stack.v[--stack.n];
        const vanilla_term *n;

        if (r == UINT32_MAX || r >= t->n || set_has(&seen, r)) {
            continue;
        }
        if (set_add(&seen, r) != 0 || u32_push(&vec, r) != 0) {
            goto fail;
        }
        n = &t->v[r];
        if (n->a != UINT32_MAX && u32_push(&stack, n->a) != 0) {
            goto fail;
        }
        if (n->b != UINT32_MAX && u32_push(&stack, n->b) != 0) {
            goto fail;
        }
    }
    if (vec.n) {
        qsort(vec.v, vec.n, sizeof(*vec.v), u32_cmp);
    }
    *out = vec;
    free(stack.v);
    set_free(&seen);
    return 0;
fail:
    free(stack.v);
    free(vec.v);
    set_free(&seen);
    return -1;
}

static uint32_t find_pos(const uvec *v, uint32_t id)
{
    uint32_t lo = 0, hi = v->n;

    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;

        if (v->v[mid] == id) {
            return mid;
        }
        if (v->v[mid] < id) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return UINT32_MAX;
}

int vanilla_array_cell(const vanilla_array *a, uint64_t v, uint32_t *sub)
{
    uint64_t off, stride = 1;
    int k;

    if (!a || !sub || a->ndim == 0 || a->ndim > VANILLA_ARRAY_MAX_DIM ||
        v < a->base) {
        return -1;
    }
    off = v - a->base;
    for (k = (int)a->ndim - 1; k >= 0; k--) {
        if (a->extent[k] == 0) {
            return -1;
        }
        sub[k] = (uint32_t)((off / stride) % a->extent[k]);
        stride *= a->extent[k];
    }
    return off < stride ? 0 : -1;
}

/* #0xN, or #0xN_i_j when the register is a cell of a declared array. */
static void surface_reg(FILE *f, uint64_t id, const vanilla_surface *s)
{
    uint32_t i, k, sub[VANILLA_ARRAY_MAX_DIM];

    if (s) {
        for (i = 0; i < s->narrays; i++) {
            if (vanilla_array_cell(&s->arrays[i], id, sub) != 0) {
                continue;
            }
            fprintf(f, "#0x%llx", (unsigned long long)s->arrays[i].base);
            for (k = 0; k < s->arrays[i].ndim; k++) {
                fprintf(f, "_%u", sub[k]);
            }
            return;
        }
    }
    fprintf(f, "#0x%llx", (unsigned long long)id);
}

/* One struct member: a symbol, a struct's name (reuse), or an inline
 * braced set (nesting).  A name prints as a name, never expanded. */
static void surface_member(FILE *f, const vanilla_member *m,
                           const vanilla_surface *s)
{
    uint32_t i;

    switch (m->kind) {
    case VANILLA_MEMBER_SYMBOL:
        if (m->sym.kind == VANILLA_STAR) {
            fprintf(f, "*0x%llx", (unsigned long long)m->sym.id);
        } else {
            surface_reg(f, m->sym.id, s);
        }
        break;
    case VANILLA_MEMBER_STRUCT:
        fprintf(f, "#0x%llx", (unsigned long long)m->id);
        break;
    default:   /* VANILLA_MEMBER_SET */
        fputc('{', f);
        for (i = 0; i < m->nset; i++) {
            if (i) {
                fputs(", ", f);
            } else {
                fputc(' ', f);
            }
            surface_member(f, &m->set[i], s);
        }
        fputs(m->nset ? " }" : "}", f);
        break;
    }
}

int vanilla_term_write_structs(const vanilla_surface *s, FILE *f)
{
    uint32_t i, k;

    if (!s || !f) {
        return -1;
    }
    for (i = 0; i < s->nstructs; i++) {
        const vanilla_struct *st = &s->structs[i];

        if (!st->defined) {
            fprintf(f, "#0x%llx; ", (unsigned long long)st->id);
            continue;
        }
        fprintf(f, "#0x%llx = {", (unsigned long long)st->id);
        for (k = 0; k < st->nmembers; k++) {
            if (k) {
                fputc(',', f);
            }
            fputc(' ', f);
            surface_member(f, &st->members[k], s);
        }
        fputs(" }; ", f);
    }
    return 0;
}

/* Every variable in this subtree is bound inside it: the subtree can
 * be hoisted to a let without capturing anything. */
static int closed_local(const vanilla_terms *t, uint32_t r)
{
    id_set seen = { 0 };
    uvec stack = { 0 };
    id_vec vars = { 0 }, binders = { 0 };
    int closed = 1;
    uint32_t i;

    if (u32_push(&stack, r) != 0) {
        closed = 0;
    }
    while (closed && stack.n) {
        uint32_t x = stack.v[--stack.n];
        const vanilla_term *n;

        if (x == UINT32_MAX || x >= t->n || set_has(&seen, x)) {
            continue;
        }
        if (set_add(&seen, x) != 0) {
            closed = 0;
            break;
        }
        n = &t->v[x];
        switch (n->kind) {
        case VANILLA_VAR:
            if (id_push(&vars, n->id) != 0) {
                closed = 0;
            }
            break;
        case VANILLA_OP:
            break;
        case VANILLA_ABS:
        case VANILLA_FIX:
            if (id_push(&binders, n->id) != 0 ||
                u32_push(&stack, n->a) != 0) {
                closed = 0;
            }
            break;
        case VANILLA_LET:
            if (id_push(&binders, n->id) != 0 ||
                u32_push(&stack, n->a) != 0 ||
                u32_push(&stack, n->b) != 0) {
                closed = 0;
            }
            break;
        case VANILLA_APP:
            if (u32_push(&stack, n->a) != 0 ||
                u32_push(&stack, n->b) != 0) {
                closed = 0;
            }
            break;
        default:
            break;
        }
    }
    if (closed && binders.n) {
        qsort(binders.v, binders.n, sizeof(*binders.v), id_cmp);
    }
    for (i = 0; closed && i < vars.n; i++) {
        if (!id_has(&binders, vars.v[i])) {
            closed = 0;
        }
    }
    free(stack.v);
    free(vars.v);
    free(binders.v);
    set_free(&seen);
    return closed;
}

int vanilla_term_write_set(const vanilla_terms *t, uint32_t root,
                           const vanilla_surface *s, FILE *f)
{
    uvec vec;
    id_vec vars = { 0 }, ops = { 0 }, binders = { 0 };
    uint32_t i;
    int first = 1, ok = 1, rc = -1;

    if (!t || !f || root >= t->n) {
        return -1;
    }
    if (reachable(t, root, &vec) != 0) {
        return -1;
    }
    for (i = 0; i < vec.n; i++) {
        const vanilla_term *n = &t->v[vec.v[i]];

        switch (n->kind) {
        case VANILLA_VAR:
            if (id_push(&vars, n->id) != 0) {
                ok = 0;
            }
            break;
        case VANILLA_OP:
            if (id_push(&ops, n->id) != 0) {
                ok = 0;
            }
            break;
        case VANILLA_ABS:
        case VANILLA_LET:
        case VANILLA_FIX:
            if (id_push(&binders, n->id) != 0) {
                ok = 0;
            }
            break;
        default:
            break;
        }
    }
    if (!ok) {
        goto out;
    }
    if (binders.n) {
        qsort(binders.v, binders.n, sizeof(*binders.v), id_cmp);
    }
    if (vars.n) {
        qsort(vars.v, vars.n, sizeof(*vars.v), id_cmp);
    }
    if (ops.n) {
        qsort(ops.v, ops.n, sizeof(*ops.v), id_cmp);
    }
    fputs("#S = { ", f);
    for (i = 0; i < vars.n; i++) {
        if ((i && vars.v[i] == vars.v[i - 1]) ||
            id_has(&binders, vars.v[i])) {
            continue;
        }
        if (!first) {
            fputs(", ", f);
        }
        first = 0;
        surface_reg(f, vars.v[i], s);
    }
    for (i = 0; i < ops.n; i++) {
        if (i && ops.v[i] == ops.v[i - 1]) {
            continue;
        }
        if (!first) {
            fputs(", ", f);
        }
        first = 0;
        fprintf(f, "*0x%llx", (unsigned long long)ops.v[i]);
    }
    fputs(" }", f);
    rc = 0;
out:
    free(vec.v);
    free(vars.v);
    free(ops.v);
    free(binders.v);
    return rc;
}

static void sw_expr(const vanilla_terms *t, const vanilla_surface *s,
                    const uvec *vec, const uint64_t *name, uint32_t r,
                    uint32_t self, FILE *f)
{
    const vanilla_term *n;
    uint32_t pos;

    if (r == UINT32_MAX || r >= t->n) {
        fputc('?', f);
        return;
    }
    pos = find_pos(vec, r);
    if (pos != UINT32_MAX && r != self && name[pos] != UINT64_MAX) {
        fprintf(f, "#0x%llx", (unsigned long long)name[pos]);
        return;
    }
    /* Struct view over terms: a spine headed by the surface's star
       constructor prints as a braced struct; members print recursively,
       so a struct can nest. */
    if (s && s->carity && s->carity <= 8) {
        uint32_t args[8];
        uint32_t cur = r;
        int ok = 1;

        for (uint32_t k = s->carity; k-- > 0;) {
            const vanilla_term *node;

            if (cur >= t->n) {
                ok = 0;
                break;
            }
            node = &t->v[cur];
            if (node->kind != VANILLA_APP) {
                ok = 0;
                break;
            }
            args[k] = node->b;
            cur = node->a;
        }
        if (ok && cur < t->n && t->v[cur].kind == VANILLA_OP &&
            t->v[cur].id == s->ctor) {
            fputc('{', f);
            for (uint32_t k = 0; k < s->carity; k++) {
                if (k) {
                    fputs(", ", f);
                } else {
                    fputc(' ', f);
                }
                sw_expr(t, s, vec, name, args[k], UINT32_MAX, f);
            }
            fputs(" }", f);
            return;
        }
    }
    n = &t->v[r];
    switch (n->kind) {
    case VANILLA_VAR:
        surface_reg(f, n->id, s);
        break;
    case VANILLA_OP:
        fprintf(f, "*0x%llx", (unsigned long long)n->id);
        break;
    case VANILLA_APP:
        fputc('(', f);
        sw_expr(t, s, vec, name, n->a, UINT32_MAX, f);
        fputc(' ', f);
        sw_expr(t, s, vec, name, n->b, UINT32_MAX, f);
        fputc(')', f);
        break;
    case VANILLA_ABS:
        fputs("(\\", f);
        surface_reg(f, n->id, s);
        fputs(". ", f);
        sw_expr(t, s, vec, name, n->a, UINT32_MAX, f);
        fputc(')', f);
        break;
    case VANILLA_LET:
        fputs("(let ", f);
        surface_reg(f, n->id, s);
        fputs(" = ", f);
        sw_expr(t, s, vec, name, n->a, UINT32_MAX, f);
        fputs(" in ", f);
        sw_expr(t, s, vec, name, n->b, UINT32_MAX, f);
        fputc(')', f);
        break;
    case VANILLA_FIX:
        fputs("(fix ", f);
        surface_reg(f, n->id, s);
        fputs(". ", f);
        sw_expr(t, s, vec, name, n->a, UINT32_MAX, f);
        fputc(')', f);
        break;
    default:
        fputc('?', f);
        break;
    }
}

int vanilla_term_write_surface(const vanilla_terms *t, uint32_t root,
                               const vanilla_surface *s, FILE *f)
{
    uvec vec;
    uint64_t *occ = NULL, *name = NULL, next_name = 1;
    uint32_t i, k, rootpos, nlets = 0;
    int rc = -1;

    if (!t || !f || root >= t->n) {
        return -1;
    }
    if (s && s->nstructs && vanilla_term_write_structs(s, f) != 0) {
        return -1;
    }
    if (vanilla_term_write_set(t, root, s, f) != 0) {
        return -1;
    }
    fputc(' ', f);
    if (reachable(t, root, &vec) != 0) {
        return -1;
    }
    k = vec.n;
    occ = calloc(k ? k : 1, sizeof(*occ));
    name = malloc((size_t)(k ? k : 1) * sizeof(*name));
    if (!occ || !name) {
        goto out;
    }
    for (i = 0; i < k; i++) {
        const vanilla_term *n = &t->v[vec.v[i]];

        name[i] = UINT64_MAX;
        if (n->kind != VANILLA_APP && n->id + 1 > next_name) {
            next_name = n->id + 1;
        }
    }
    rootpos = find_pos(&vec, root);
    if (rootpos == UINT32_MAX) {
        goto out;
    }
    occ[rootpos] = 1;
    for (i = k; i-- > 0;) {
        const vanilla_term *n = &t->v[vec.v[i]];
        uint64_t c = occ[i];

        if (c == 0) {
            continue;
        }
        if (c > (1ULL << 40)) {
            c = 1ULL << 40;
        }
        if (n->a != UINT32_MAX) {
            uint32_t p = find_pos(&vec, n->a);

            if (p != UINT32_MAX) {
                occ[p] = (occ[p] > (1ULL << 40) - c)
                    ? (1ULL << 40) : occ[p] + c;
            }
        }
        if (n->b != UINT32_MAX) {
            uint32_t p = find_pos(&vec, n->b);

            if (p != UINT32_MAX) {
                occ[p] = (occ[p] > (1ULL << 40) - c)
                    ? (1ULL << 40) : occ[p] + c;
            }
        }
    }
    for (i = 0; i < k; i++) {
        const vanilla_term *n = &t->v[vec.v[i]];

        if (occ[i] > 1 && n->kind != VANILLA_VAR &&
            n->kind != VANILLA_OP && closed_local(t, vec.v[i])) {
            name[i] = next_name++;
            nlets++;
        }
    }
    for (i = 0; i < k; i++) {
        if (name[i] == UINT64_MAX) {
            continue;
        }
        fprintf(f, "(let #0x%llx = ", (unsigned long long)name[i]);
        sw_expr(t, s, &vec, name, vec.v[i], vec.v[i], f);
        fputs(" in ", f);
    }
    sw_expr(t, s, &vec, name, root, UINT32_MAX, f);
    for (i = 0; i < nlets; i++) {
        fputc(')', f);
    }
    rc = 0;
out:
    free(occ);
    free(name);
    free(vec.v);
    return rc;
}
