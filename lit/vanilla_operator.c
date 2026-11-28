/* vanilla_operator.c — the generic Vanilla operator: DO node arena, state
 * pool, and the BFS layer frontier.  No game, no ARC, no Python: the
 * caller supplies the indices. */
#include "vanilla_operator.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int lit_state_pool_capture(lit_state_pool *p, const uint64_t *v,
                           uint32_t words, uint32_t *id)
{
    uint64_t *nv;

    if (words == 0 || !v) {
        return -1;
    }
    if (p->words == 0) {
        p->words = words;
    } else if (p->words != words) {
        return -1;
    }
    if (p->n == p->cap) {
        size_t cap = p->cap ? p->cap * 2 : 1024;
        size_t bytes;

        if (cap > SIZE_MAX / sizeof(uint64_t) / words) {
            return -1;
        }
        bytes = cap * (size_t)words * sizeof(uint64_t);
        nv = realloc(p->v, bytes);
        if (!nv) {
            return -1;
        }
        p->v = nv;
        p->cap = cap;
    }
    memcpy(p->v + (size_t)p->n * words, v,
           (size_t)words * sizeof(uint64_t));
    *id = (uint32_t)p->n;
    p->n++;
    return 0;
}

const uint64_t *lit_state_pool_get(const lit_state_pool *p, uint32_t id)
{
    if (id >= p->n) {
        return NULL;
    }
    return p->v + (size_t)id * p->words;
}

void lit_state_pool_free(lit_state_pool *p)
{
    free(p->v);
    memset(p, 0, sizeof(*p));
}

lit_donode *lit_do_alloc(lit_do_arena *a, lit_donode *parent,
                         const lit_do *op, uint32_t depth)
{
    lit_donode *n;

    if (a->used == a->cap) {
        lit_donode **chunk = realloc(a->chunk,
                                     (a->nchunk + 1) * sizeof(*chunk));

        if (!chunk) {
            return NULL;
        }
        a->chunk = chunk;
        a->chunk[a->nchunk] = malloc(LIT_DO_CHUNK * sizeof(lit_donode));
        if (!a->chunk[a->nchunk]) {
            return NULL;
        }
        a->nchunk++;
        a->cap += LIT_DO_CHUNK;
    }
    n = &a->chunk[a->used / LIT_DO_CHUNK][a->used % LIT_DO_CHUNK];
    a->used++;
    memset(n, 0, sizeof(*n));
    n->parent = parent;
    if (op) {
        n->op = *op;
    }
    n->depth = depth;
    n->state = LIT_DO_OPEN;
    if (parent) {
        n->next_sibling = parent->first_child;
        parent->first_child = n;
    }
    return n;
}

void lit_do_arena_free(lit_do_arena *a)
{
    for (size_t i = 0; i < a->nchunk; i++) {
        free(a->chunk[i]);
    }
    free(a->chunk);
    memset(a, 0, sizeof(*a));
}

void lit_frontier_init(lit_frontier *f)
{
    memset(f, 0, sizeof(*f));
}

int lit_frontier_push(lit_frontier *f, uint32_t idx)
{
    if (f->n == f->cap) {
        size_t cap = f->cap ? f->cap * 2 : 1024;
        uint32_t *v = realloc(f->v, cap * sizeof(*v));

        if (!v) {
            return -1;
        }
        f->v = v;
        f->cap = cap;
    }
    f->v[f->n++] = idx;
    return 0;
}

void lit_frontier_clear(lit_frontier *f)
{
    f->n = 0;
}

void lit_frontier_free(lit_frontier *f)
{
    free(f->v);
    memset(f, 0, sizeof(*f));
}

int vanilla_tree_flatten(vanilla_tree *t, const lit_do_arena *a,
                         const lit_state_pool *p)
{
    size_t n;

    if (!t || !a || !p || p->words == 0) {
        return -1;
    }
    n = a->used;
    if (n == 0 || n > UINT32_MAX) {
        return -1;
    }
    memset(t, 0, sizeof(*t));
    t->n = (uint32_t)n;
    t->words = p->words;
    t->parent = malloc(n * sizeof(uint32_t));
    t->op = malloc(n * sizeof(uint32_t));
    t->depth = malloc(n * sizeof(uint32_t));
    t->state_id = malloc(n * sizeof(uint32_t));
    t->state = malloc(n * (size_t)p->words * sizeof(uint64_t));
    if (!t->parent || !t->op || !t->depth || !t->state_id || !t->state) {
        vanilla_tree_free(t);
        return -1;
    }
    for (size_t i = 0; i < n; i++) {
        const lit_donode *node =
            &a->chunk[i / LIT_DO_CHUNK][i % LIT_DO_CHUNK];

        t->parent[i] = UINT32_MAX;
        if (node->parent) {
            for (size_t c = 0; c < a->nchunk; c++) {
                const lit_donode *base = a->chunk[c];

                if (node->parent >= base &&
                    node->parent < base + LIT_DO_CHUNK) {
                    t->parent[i] = (uint32_t)(c * LIT_DO_CHUNK +
                                             (size_t)(node->parent - base));
                    break;
                }
            }
            if (t->parent[i] == UINT32_MAX ||
                t->parent[i] >= (uint32_t)n) {
                vanilla_tree_free(t);
                return -1;
            }
        }
        if (node->state_id >= p->n) {
            vanilla_tree_free(t);
            return -1;
        }
        t->op[i] = (uint32_t)node->op.value;
        t->depth[i] = node->depth;
        t->state_id[i] = node->state_id;
        memcpy(t->state + i * (size_t)t->words,
               p->v + (size_t)node->state_id * p->words,
               (size_t)t->words * sizeof(uint64_t));
    }
    return 0;
}

void vanilla_tree_free(vanilla_tree *t)
{
    if (!t) {
        return;
    }
    free(t->parent);
    free(t->op);
    free(t->depth);
    free(t->state_id);
    free(t->state);
    memset(t, 0, sizeof(*t));
}

#define VANILLA_TREE_MAGIC 0x4c495454u /* LITT */

int vanilla_tree_save(const vanilla_tree *t, const char *path)
{
    FILE *f;
    uint32_t magic = VANILLA_TREE_MAGIC;
    uint32_t n;
    uint32_t words;

    if (!t || !path || t->n == 0 || t->words == 0) {
        return -1;
    }
    f = fopen(path, "wb");
    if (!f) {
        return -1;
    }
    n = t->n;
    words = t->words;
    if (fwrite(&magic, sizeof(magic), 1, f) != 1 ||
        fwrite(&n, sizeof(n), 1, f) != 1 ||
        fwrite(&words, sizeof(words), 1, f) != 1 ||
        fwrite(t->parent, sizeof(uint32_t), n, f) != n ||
        fwrite(t->op, sizeof(uint32_t), n, f) != n ||
        fwrite(t->depth, sizeof(uint32_t), n, f) != n ||
        fwrite(t->state_id, sizeof(uint32_t), n, f) != n ||
        fwrite(t->state, sizeof(uint64_t), (size_t)n * words, f) !=
            (size_t)n * words) {
        fclose(f);
        return -1;
    }
    fclose(f);
    return 0;
}

int vanilla_tree_load(vanilla_tree *t, const char *path)
{
    FILE *f;
    uint32_t magic;
    uint32_t n;
    uint32_t words;

    if (!t || !path) {
        return -1;
    }
    memset(t, 0, sizeof(*t));
    f = fopen(path, "rb");
    if (!f) {
        return -1;
    }
    if (fread(&magic, sizeof(magic), 1, f) != 1 ||
        fread(&n, sizeof(n), 1, f) != 1 ||
        fread(&words, sizeof(words), 1, f) != 1 ||
        magic != VANILLA_TREE_MAGIC || n == 0 || words == 0) {
        fclose(f);
        return -1;
    }
    t->n = n;
    t->words = words;
    t->parent = malloc((size_t)n * sizeof(uint32_t));
    t->op = malloc((size_t)n * sizeof(uint32_t));
    t->depth = malloc((size_t)n * sizeof(uint32_t));
    t->state_id = malloc((size_t)n * sizeof(uint32_t));
    t->state = malloc((size_t)n * words * sizeof(uint64_t));
    if (!t->parent || !t->op || !t->depth || !t->state_id || !t->state) {
        vanilla_tree_free(t);
        fclose(f);
        return -1;
    }
    if (fread(t->parent, sizeof(uint32_t), n, f) != n ||
        fread(t->op, sizeof(uint32_t), n, f) != n ||
        fread(t->depth, sizeof(uint32_t), n, f) != n ||
        fread(t->state_id, sizeof(uint32_t), n, f) != n ||
        fread(t->state, sizeof(uint64_t), (size_t)n * words, f) !=
            (size_t)n * words) {
        vanilla_tree_free(t);
        fclose(f);
        return -1;
    }
    fclose(f);
    return 0;
}

int vanilla_tree_write_c(const vanilla_tree *t, const char *path,
                         const char *name)
{
    FILE *f;

    if (!t || !path || !name || t->n == 0 || t->words == 0) {
        return -1;
    }
    f = fopen(path, "w");
    if (!f) {
        return -1;
    }
    fprintf(f, "/* generated by the Vanilla operator: DO tree C array */\n");
    fprintf(f, "#include <stdint.h>\n\n");
    fprintf(f, "#define %s_N %u\n", name, t->n);
    fprintf(f, "#define %s_WORDS %u\n\n", name, t->words);
    fprintf(f, "static const uint32_t %s_parent[%u] = {", name, t->n);
    for (uint32_t i = 0; i < t->n; i++) {
        fprintf(f, "%s%u", i ? "," : "", t->parent[i]);
    }
    fprintf(f, "};\n");
    fprintf(f, "static const uint32_t %s_op[%u] = {", name, t->n);
    for (uint32_t i = 0; i < t->n; i++) {
        fprintf(f, "%s%u", i ? "," : "", t->op[i]);
    }
    fprintf(f, "};\n");
    fprintf(f, "static const uint32_t %s_depth[%u] = {", name, t->n);
    for (uint32_t i = 0; i < t->n; i++) {
        fprintf(f, "%s%u", i ? "," : "", t->depth[i]);
    }
    fprintf(f, "};\n");
    fprintf(f, "static const uint32_t %s_state_id[%u] = {", name, t->n);
    for (uint32_t i = 0; i < t->n; i++) {
        fprintf(f, "%s%u", i ? "," : "", t->state_id[i]);
    }
    fprintf(f, "};\n");
    fprintf(f, "static const uint64_t %s_state[%zu] = {", name,
            (size_t)t->n * t->words);
    for (size_t i = 0; i < (size_t)t->n * t->words; i++) {
        fprintf(f, "%s%llu", i ? "," : "",
                (unsigned long long)t->state[i]);
    }
    fprintf(f, "};\n");
    fclose(f);
    return 0;
}
