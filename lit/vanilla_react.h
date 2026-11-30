/*
 * vanilla_react.h — the ReAct frontend: observe, dream, act, repeat.
 *
 * This is the game console.  The host only supplies a frame (a plain
 * vector of words) and a legal action list; everything behind the
 * glass is isolated.  One tick is:
 *
 *     observe -> dream -> execute the lambda term -> read out -> act
 *
 * The frame words are the glasses: the dream is applied to them as
 * Church numerals, the lambda arithmetic runs, and the result (or the
 * free register readout) is mapped to one legal action.  No lambda
 * type crosses this interface.
 *
 * The dreamer is persistent.  A host that wants the foreground /
 * background split can run observe and dream as separate calls; the
 * session has no internal lock, so the host serializes them.
 */
#ifndef VANILLA_REACT_H
#define VANILLA_REACT_H

#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VANILLA_REACT_CELLS 64
#define VANILLA_REACT_TOKENS 8

typedef struct vanilla_react vanilla_react;

typedef struct {
    const uint64_t *cell;   /* the host owns the frame */
    uint32_t n;
    uint64_t tick;
} vanilla_react_frame;

/* One legal action; plain words, never interpreted by the backend. */
typedef struct {
    uint64_t op;
    uint64_t a, b;
} vanilla_react_action;

typedef struct {
    void *ctx;
    /* Foreground: fill the frame.  Called once per tick. */
    int (*observe)(void *ctx, vanilla_react_frame *frame);
    /* The legal actions at this frame.  The host owns the array. */
    int (*legal)(void *ctx, const vanilla_react_frame *frame,
                 const vanilla_react_action **acts, uint32_t *n);
    /* Foreground: apply one action.  done != 0 ends the episode. */
    int (*act)(void *ctx, const vanilla_react_action *act, int *done);
} vanilla_react_host;

typedef struct {
    uint32_t dreams_per_tick;  /* 0 = 1 */
    uint64_t fuel;             /* execute fuel; 0 = the default */
    uint32_t max_size;         /* dream caps; 0 = unbounded */
    uint32_t max_depth;
    /* How the readout picks an action.  0 = the hash of every readout
       word (the old default).  1 = the first readout word modulo the
       legal-action count, so the lambda's number itself is the choice. */
    uint32_t act_mod;
} vanilla_react_opts;

typedef struct {
    uint64_t tick;
    uint32_t dreams;           /* dreams consumed this tick */
    uint32_t steps;            /* DO steps of the latest dream */
    uint64_t states;           /* total states executed so far */
    uint32_t size, depth;
    double key;                /* log(e^S + S): the exponential
                                  penalty on the total state count S */
    uint64_t shape;            /* the dream's canonical shape hash */
    uint32_t ntoken;
    uint64_t token[VANILLA_REACT_TOKENS];  /* the readout */
    int has_act;
    vanilla_react_action act;
    int done;
} vanilla_react_view;

vanilla_react *vanilla_react_new(const vanilla_react_host *host,
                                 const vanilla_react_opts *opts);

/* One full ReAct tick. */
int vanilla_react_tick(vanilla_react *r, vanilla_react_view *out);

/* The same loop split into its three pieces. */
int vanilla_react_observe(vanilla_react *r, const vanilla_react_frame *f);
int vanilla_react_dream(vanilla_react *r, uint32_t n);
int vanilla_react_act(vanilla_react *r, vanilla_react_view *out);

/* The latest dream, written in the box's own lambda syntax, for the
 * host to keep.  Read-only: it prints, it does not run or change the
 * term.  Returns 0, or -1 when there is no dream yet. */
int vanilla_react_write_dream(const vanilla_react *r, FILE *f);

/* The latest dream's metrics (size, depth) and the state key, for a
 * viewer.  Any pointer may be NULL. */
void vanilla_react_dream_info(const vanilla_react *r, uint32_t *size,
                              uint32_t *depth, double *key);

/* Run the latest dream on one token and return its readout, without
 * touching the host or the frame.  This is the model's forward pass:
 * used by a reader that fits a single program online.  Returns 0, or
 * -1 when there is no dream or no normal form. */
int vanilla_react_eval(vanilla_react *r, uint64_t token, uint64_t *out);

void vanilla_react_free(vanilla_react *r);

#ifdef __cplusplus
}
#endif
#endif /* VANILLA_REACT_H */
