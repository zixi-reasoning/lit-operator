/*
 * vanilla_lambda.h — the Vanilla λ arithmetic core (香草 λ 算子盒).
 *
 * Pure lambda, nothing else.  Terms are a hash-consed DAG; every binder
 * has a globally unique register, so substitution is capture-free
 * without alpha-renaming and a shared node always means the same term.
 * The box knows Church numerals and Church arithmetic, and a
 * call-by-need normalizer with an explicit fuel.  There is no scoring
 * function and no host semantics: a *0xN symbol is neutral and is
 * never interpreted.  The caller's fuel is the only halt.
 *
 *   t ::= #0xN | #0xN_i_j... | *0xN | let #0xN = t in t | \#0xN. t
 *        | t t | fix #0xN. t
 *
 * #0xN is a variable register; its id grows without bound.  A
 * subscript is a natural number: #0xN_i_j is a contiguous
 * multidimensional register, flattened row-major (vanilla_index).
 * *0xN is a function/operator pointer symbol; its id grows without
 * bound too.  The box never interprets either: the host may bind a *
 * id to a pointer, but the lambda core only carries the symbol.
 * \#0xN. t is the lambda, and application is juxtaposition.
 *
 * Church arithmetic is term-level: a number n is \f.\x. f^n x, so
 * addition, multiplication, exponentiation, predecessor and the
 * is-zero test are ordinary closed terms.  `fix` ties the knot, which
 * is the death loop: the recursion is unbounded and only the fuel
 * stops it.  The readout is structural: normalize the term and count
 * the f-nesting; no integer primitive is involved anywhere.
 */
#ifndef VANILLA_LAMBDA_H
#define VANILLA_LAMBDA_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    VANILLA_VAR = 0,   /* #0xN */
    VANILLA_OP = 1,    /* *0xN: a function pointer symbol, opaque */
    VANILLA_LET = 2,   /* let #0xN = a in b */
    VANILLA_ABS = 3,   /* \#0xN. a */
    VANILLA_APP = 4,   /* a b */
    VANILLA_FIX = 5    /* fix #0xN. a */
} vanilla_term_kind;

typedef struct {
    uint32_t kind;
    uint64_t id;      /* VAR/LET/ABS/FIX: the register; OP: the host id */
    uint32_t a, b;    /* children; UINT32_MAX = absent */
} vanilla_term;

/* One symbol, written with braces:
 *
 *     vanilla_symbol v = { VANILLA_HASH, 0x7 };   // #0x7
 *     vanilla_symbol f = { VANILLA_STAR, 0x2 };   // *0x2
 *
 * The variable and the function/operator are the same shape; only the
 * kind differs.  The box never interprets either.
 *
 * A register may be an element of a contiguous multidimensional
 * array: #0xN_i_j is the row-major flat index
 *
 *     base + i * stride0 + j * stride1
 *
 * (see vanilla_index).  The subscripts are natural numbers, the number
 * of dimensions is the host's, and there is no pool: the flat index is
 * the whole register name. */
typedef enum {
    VANILLA_HASH = 0,   /* #0xN: a variable register */
    VANILLA_STAR = 1    /* *0xN: a function/operator pointer symbol */
} vanilla_symbol_kind;

typedef struct {
    uint32_t kind;      /* VANILLA_HASH or VANILLA_STAR */
    uint64_t id;        /* the flat register, or the function pointer id */
} vanilla_symbol;

static inline vanilla_symbol vanilla_hash(uint64_t slot)
{
    vanilla_symbol s = { VANILLA_HASH, slot };

    return s;
}

static inline vanilla_symbol vanilla_star(uint64_t id)
{
    vanilla_symbol s = { VANILLA_STAR, id };

    return s;
}

/* A set of symbols, written with braces:
 *
 *     vanilla_symbol_set s;
 *     vanilla_symbol_set_init(&s);
 *     vanilla_symbol_set_add(&s, (vanilla_symbol){ VANILLA_HASH, 0xA });
 *     vanilla_symbol_set_add(&s, (vanilla_symbol){ VANILLA_STAR, 0xf });
 *
 * #S = { #A, #B, *f, *g } is just this array.  The function
 * *h(#S) -> #T is the host's; the box only carries the symbols.  To
 * index the set as a contiguous array instead, use the underscore
 * subscript: vanilla_index(base, ndim, sub, stride, &flat). */
typedef struct {
    vanilla_symbol *v;
    uint32_t n, cap;
} vanilla_symbol_set;

void vanilla_symbol_set_init(vanilla_symbol_set *s);
void vanilla_symbol_set_free(vanilla_symbol_set *s);
int vanilla_symbol_set_add(vanilla_symbol_set *s, vanilla_symbol sym);

typedef struct {
    vanilla_term *v;
    uint32_t n, cap;
    uint64_t fresh;   /* the next fresh register: # grows forever */
    /* The abstraction boundary.  A free register >= param_base is a
     * parameter (a hole); a free register below it is a constant.
     * Mining abstracts only the parameters.  0 = every free register is
     * a parameter. */
    uint64_t param_base;
    uint32_t *hc;     /* hash-cons: term index + 1, 0 = empty */
    uint32_t hcap, hn;
} vanilla_terms;

void vanilla_terms_init(vanilla_terms *t);
void vanilla_terms_free(vanilla_terms *t);

/* Write a term in the box's own syntax: (\#0xN. ...), (a b), #0xN,
 * *0xN, (let ...), (fix ...).  Read-only: it prints, it does not run
 * or change the term.  Returns 0, or -1 on a bad root. */
int vanilla_term_write(const vanilla_terms *t, uint32_t root, FILE *f);

/* ---------------------------------------------------------------- */
/* Surface syntax.  The box's own high-level forms, written out:     */
/*                                                                   */
/*   #S = { #0xA, *0x0 }   a braced struct: a set of symbols         */
/*   #0xN;                  a struct declaration                     */
/*   #0xN = { ... };        a struct definition                      */
/*   { #0xB, #0xN }         reuse and nesting inside a struct        */
/*   { *0xN, #0xN, ... }    a struct term: the ctor star and members  */
/*   #0xN_i_j              an underscore array register: cell (i,j)  */
/*   *0xN                  a star: a host function/operator symbol  */
/*   let #0xN = t in t     a name: a shared subterm, a function      */
/*                                                                   */
/* A struct name is a register, so it is used like a value: a member
 * of another struct, declared before its definition, nested at any
 * depth.  The term's own free symbols still print as #S = { ... }. */
/* A shared DAG subterm is bound once by let and referred to by its  */
/* register afterwards, so the text is the term's size, not the size */
/* of its tree expansion.  A register that is a cell of a declared   */
/* array prints with underscores; a star prints as a star.  Writing  */
/* changes nothing: the term, the DAG and its meaning stay put.      */
/* ---------------------------------------------------------------- */

#define VANILLA_ARRAY_MAX_DIM 4
#define VANILLA_SURFACE_MAX_ARRAYS 8

typedef struct {
    uint64_t base;                          /* #0xbase */
    uint32_t ndim;                          /* 1..VANILLA_ARRAY_MAX_DIM */
    uint32_t extent[VANILLA_ARRAY_MAX_DIM]; /* row-major extents */
} vanilla_array;

/* A braced struct is a set of symbols bound to a name.  The name is a
 * register, and it is a value like any other: it can be declared
 * without a body, defined with one, used as a member of another struct
 * (reuse), and a member can itself be a braced set (nesting).
 *
 *     #0x1;                              declaration
 *     #0x2 = { #0xA, *0x0 };             definition
 *     #0x3 = { #0x2, { #0xB, *0x1 } };   reuse and nesting
 *
 * The box never interprets a struct; it is a surface shape over the
 * symbols, and the host owns the meaning.  A struct reference prints
 * its name, never its expansion, so a cycle is impossible in the text.
 */
typedef enum {
    VANILLA_MEMBER_SYMBOL = 0,   /* one symbol: #0xN / #0xN_i_j / *0xN */
    VANILLA_MEMBER_STRUCT = 1,   /* #0xN: another struct, reused */
    VANILLA_MEMBER_SET = 2       /* { ... }: an anonymous nested set */
} vanilla_member_kind;

typedef struct vanilla_member {
    uint32_t kind;
    vanilla_symbol sym;               /* SYMBOL */
    uint64_t id;                      /* STRUCT: the other struct's name */
    const struct vanilla_member *set; /* SET: inline members */
    uint32_t nset;
} vanilla_member;

typedef struct {
    uint64_t id;                      /* the name: #0xN */
    int defined;                      /* 0 = declaration only */
    const vanilla_member *members;
    uint32_t nmembers;
} vanilla_struct;

typedef struct {
    const vanilla_array *arrays;
    uint32_t narrays;
    const vanilla_struct *structs;
    uint32_t nstructs;
    /* Struct view over terms: an application spine headed by the star
       `ctor` with `carity` arguments prints as { m0, m1, ... }, and a
       member that is itself such a spine nests.  0 = no struct view. */
    uint64_t ctor;
    uint32_t carity;
} vanilla_surface;

/* Print the declared and defined structs, in host order, so a
 * definition can name a struct declared later.  Returns 0, or -1. */
int vanilla_term_write_structs(const vanilla_surface *s, FILE *f);

/* The cell (sub[0..ndim-1]) of `a` that flattens to `v`.  Returns 0
 * and fills sub, or -1 when v is not a cell of the array. */
int vanilla_array_cell(const vanilla_array *a, uint64_t v, uint32_t *sub);

/* The free-symbol set, as a braced struct: #S = { #0xA, *0x0 } */
int vanilla_term_write_set(const vanilla_terms *t, uint32_t root,
                           const vanilla_surface *s, FILE *f);

/* The whole surface: the set line, then the term with named shared
 * subterms and subscripted array registers.  `s` may be NULL. */
int vanilla_term_write_surface(const vanilla_terms *t, uint32_t root,
                               const vanilla_surface *s, FILE *f);

/* A contiguous row-major register index: base + sum(sub[k]*stride[k]).
 * Any ndim; 0 is a scalar register.  Returns 0 and writes the flat
 * natural, or -1 on overflow.  This is the underscore subscript:
 * #0xN_i_j is just a braced symbol with the flat id. */
int vanilla_index(uint64_t base, uint32_t ndim,
                  const uint64_t *sub, const uint64_t *stride,
                  uint64_t *flat);

/* The braced form of #0xN_i_j: build the symbol in one call.  `kind`
 * is VANILLA_HASH or VANILLA_STAR.  Returns 0, or -1 on overflow. */
int vanilla_symbol_at(uint32_t kind, uint64_t base, uint32_t ndim,
                      const uint64_t *sub, const uint64_t *stride,
                      vanilla_symbol *out);

/* Intern one node.  Identical nodes share an index: the DAG, not a
 * copy.  Returns UINT32_MAX on OOM. */
uint32_t vanilla_term_add(vanilla_terms *t, uint32_t kind, uint64_t id,
                          uint32_t a, uint32_t b);
uint64_t vanilla_term_fresh(vanilla_terms *t);

/* Constructors: the shapes every Church term needs.  A symbol is one
 * braced struct; a leaf is that struct interned as one node. */
uint32_t vanilla_symbol_term(vanilla_terms *t, vanilla_symbol s);
uint32_t vanilla_var(vanilla_terms *t, uint64_t slot);
uint32_t vanilla_op(vanilla_terms *t, uint64_t id);
uint32_t vanilla_app(vanilla_terms *t, uint32_t f, uint32_t x);
uint32_t vanilla_abs(vanilla_terms *t, uint64_t slot, uint32_t body);
uint32_t vanilla_let(vanilla_terms *t, uint64_t slot, uint32_t val,
                     uint32_t body);
uint32_t vanilla_fix(vanilla_terms *t, uint64_t slot, uint32_t body);

/* The number of edges that read `slot` in the term rooted at root. */
uint32_t vanilla_slot_uses(const vanilla_terms *t, uint32_t root,
                           uint64_t slot);

/* t[root][slot := arg], DAG sharing preserved. */
uint32_t vanilla_subst(vanilla_terms *t, uint32_t root, uint64_t slot,
                       uint32_t arg);

/* Beta: (\#0xN. body) arg inlines; a let with <=1 use inlines, a let
 * with >=2 uses stays.  fix is not unfolded here.  Returns the normal
 * form. */
uint32_t vanilla_beta(vanilla_terms *t, uint32_t root);

/* ---------------------------------------------------------------- */
/* Church arithmetic.  Every function returns a closed term.         */
/* ---------------------------------------------------------------- */

/* \f.\x. f^n x */
uint32_t vanilla_church(vanilla_terms *t, uint32_t n);

uint32_t vanilla_true(vanilla_terms *t);    /* \a.\b. a */
uint32_t vanilla_false(vanilla_terms *t);   /* \a.\b. b */
uint32_t vanilla_succ(vanilla_terms *t);    /* \n.\f.\x. f (n f x) */
uint32_t vanilla_add(vanilla_terms *t);     /* \m.\n.\f.\x. m f (n f x) */
uint32_t vanilla_mul(vanilla_terms *t);     /* \m.\n.\f. m (n f) */
uint32_t vanilla_pow(vanilla_terms *t);     /* \m.\n. n m */
uint32_t vanilla_pred(vanilla_terms *t);    /* \n. n (λg h. h (g f)) ... */
uint32_t vanilla_sub(vanilla_terms *t);     /* \m.\n. n pred m */
uint32_t vanilla_iszero(vanilla_terms *t);  /* \n. n (λx. false) true */
uint32_t vanilla_leq(vanilla_terms *t);     /* \m.\n. iszero (sub m n) */

/* ---------------------------------------------------------------- */
/* Normalization and readout.                                        */
/*                                                                   */
/* The normalizer is call-by-need: thunks memoize, so a fix that is  */
/* used twice does not redo the work.  Fuel 0 means the default       */
/* bound; every evaluation and readback step spends one unit, and    */
/* running out is a normal return, not a crash.  The result is a      */
/* normal form in the same arena; LET and FIX are gone, and the      */
/* binders are fresh.                                                */
/*                                                                   */
/* A number is read structurally: the normal form must be            */
/* \f.\x. f (f ... x); the count is the number.  A boolean is         */
/* \a.\b. a (true) or \a.\b. b (false).                              */
/* ---------------------------------------------------------------- */

#define VANILLA_FUEL_DEFAULT ((uint64_t)1 << 20)

enum {
    VANILLA_OK = 0,
    VANILLA_ERR_TERM = -1,   /* not a valid term/normal form */
    VANILLA_ERR_FUEL = -2    /* out of fuel (a death loop, or too big) */
};

int vanilla_normal_form(vanilla_terms *t, uint32_t root, uint64_t fuel,
                        uint32_t *out);
int vanilla_run(vanilla_terms *t, uint32_t root, uint64_t fuel,
                uint32_t *num);
int vanilla_run_bool(vanilla_terms *t, uint32_t root, uint64_t fuel,
                     int *truth);
int vanilla_church_value(const vanilla_terms *t, uint32_t root,
                         uint32_t *num);
int vanilla_bool_value(const vanilla_terms *t, uint32_t root, int *truth);

/* ---------------------------------------------------------------- */
/* The DreamCoder abstraction step: the library and the mining walk. */
/* ---------------------------------------------------------------- */

typedef struct {
    uint32_t body;      /* the abstraction body */
    uint32_t arity;     /* unbounded */
    uint64_t *params;   /* owned: the body's free registers, in order */
    uint64_t shape;     /* the canonical shape hash, 0 for a program */
} vanilla_abst;

typedef struct {
    vanilla_abst *v;
    uint32_t n, cap;
} vanilla_library;

void vanilla_library_init(vanilla_library *l);
void vanilla_library_free(vanilla_library *l);
uint32_t vanilla_library_add(vanilla_library *l, uint32_t body,
                             uint32_t arity, const uint64_t *params);

/* Mine the frequent subterms of the corpus.  A free register >=
 * param_base becomes a parameter; a free register below it stays a
 * concrete constant.  Returns the number added. */
uint32_t vanilla_mine(vanilla_terms *t, const uint32_t *roots,
                      uint32_t nroots, vanilla_library *l,
                      uint32_t min_size);

/* The same walk with a frequency gate: only a subterm seen at least
 * min_count times is abstracted.  This is DreamCoder's "frequent
 * subterms" criterion, not a cap on the library. */
uint32_t vanilla_mine_n(vanilla_terms *t, const uint32_t *roots,
                        uint32_t nroots, vanilla_library *l,
                        uint32_t min_size, uint32_t min_count);

/* The incremental miner: the candidate table lives across calls, so
 * each new dream costs O(its size), not O(the corpus).  Add the dream,
 * then harvest the frequent subterms that just crossed the gate. */
typedef struct vanilla_miner vanilla_miner;
vanilla_miner *vanilla_miner_new(vanilla_terms *t, uint32_t min_size,
                                 uint32_t min_count);
int vanilla_miner_add(vanilla_miner *m, uint32_t root);
uint32_t vanilla_miner_harvest(vanilla_miner *m, vanilla_library *l);
void vanilla_miner_free(vanilla_miner *m);

/* The canonical shape hash of a term: free registers numbered by first
 * occurrence.  Derivable from the term; never stored. */
uint64_t vanilla_shape(const vanilla_terms *t, uint32_t body);

/* The register readout: the free registers of the normal form, left to
 * right.  Bound registers are parameters, not values. */
uint32_t vanilla_readout(const vanilla_terms *t, uint32_t root,
                         uint64_t *out, uint32_t max);

#ifdef __cplusplus
}
#endif
#endif /* VANILLA_LAMBDA_H */
