/* SPDX-License-Identifier: GPL-3.0-or-later */
/* lost_job.h — a search for when a thing went (lost.h), on a thread of
 * its own, one at a time (POST /api/v1/record/lost; docs/recording.md
 * "Lost things").
 *
 * The box's sample at a time comes through a sampler the app sets
 * (src/app/lost_src.c: the recording's keyframe at or after it, decoded
 * on the side and read at the box), so this runs and is tested anywhere.
 *
 * The reference: the picture drawn on, on the sub-stream where the box
 * is big enough there (LOST_SUB_MIN_W x LOST_SUB_MIN_H of its pixels:
 * a quarter of a main stream's decoding), else the main stream. Then a
 * keyframe every `step` from `from` to `to`, each fed to the scan (a
 * keyframe seen already, a GOP longer than the step, is not decoded
 * twice; nothing recorded is a gap). Last, closer steps and then every
 * keyframe round each change found, the surest LOST_REFINE_MAX of them,
 * so it is placed to the keyframe, not the step.
 */
#ifndef LOST_JOB_H
#define LOST_JOB_H

#include <stddef.h>
#include <stdint.h>

#include "lost.h"

#define LOST_SUB_MIN_W 40
#define LOST_SUB_MIN_H 30
#define LOST_REFINE_MAX 6
#define LOST_REFINE_KEYS 400            /* keyframes looked at round one change in one pass, at most */
#define LOST_CLOSE_US (120ull * 1000000ull)     /* wider than this: closer steps before every keyframe */
#define LOST_STEP_MIN_US (2ull * 1000000ull)
#define LOST_RANGE_MAX_US (31ull * 86400ull * 1000000ull)

/* The box's sample of camera `cam1`'s stream (0 main, 1 sub) from the
 * first keyframe in [at, at + within) (the one holding `at` when none
 * starts there): 0 with *out, its time (*key_us) and the picture's size;
 * 1: nothing recorded there; -1 with `err`: it could not be read or
 * decoded. *shrink: how many times smaller each way the picture is than the
 * recorded one, for want of memory: 0, chosen and set; else to be that, or
 * it is -1: samples of pictures of two sizes do not compare. */
typedef int (*lost_sampler_fn)(int cam1, int stream, uint64_t at_us, uint64_t within_us, const lost_box_t *box,
                               lost_sample_t *out, uint64_t *key_us, unsigned *pic_w, unsigned *pic_h, unsigned *shrink,
                               char *err, size_t cap);
void lost_job_set_sampler(lost_sampler_fn fn);

typedef struct {
    int        cam1;                    /* 1-based */
    int        stream;                  /* 0 main, 1 sub, -1 chosen by the box's size */
    uint64_t   at_us;                   /* the picture the box is drawn on */
    lost_box_t box;
    uint64_t   from_us, to_us;          /* the stretch searched */
    uint64_t   step_us;                 /* one keyframe a step (0: 60 s) */
} lost_req_t;

/* 0 started; -1 with `err`: one runs already, no sampler, or the request
 * is not one (no box, to before from, a step under 2 s, past 31 days). */
int  lost_job_start(const lost_req_t *r, char *err, size_t cap);
/* Stop the one running (its changes so far kept). */
void lost_job_cancel(void);
/* At vigild's end: stop it and wait for its thread. */
void lost_job_stop(void);

typedef enum {
    LOST_IDLE,
    LOST_RUNNING,
    LOST_DONE,
    LOST_FAILED,
    LOST_CANCELLED,
} lost_state_t;
const char *lost_state_name(lost_state_t s);

typedef struct {
    lost_state_t state;
    const char  *phase;                 /* "reference", "scan", "refine" (static) */
    lost_req_t   req;
    int          stream;                /* the one searched */
    unsigned     pic_w, pic_h;
    int          done, total;           /* the scan's steps */
    int          decoded;               /* keyframes decoded, all phases */
    int          samples, gaps, switches;
    long long    elapsed_ms;
    char         err[160];
    int          n_cand;
    lost_cand_t  cand[LOST_CAND_MAX];
} lost_status_t;
void lost_job_status(lost_status_t *st);

/* The scan's samples, for tuning and for a look at why (GET ...?trace=1):
 * each step's time, score and what it was taken for (LOST_CLS_*), the
 * first LOST_TRACE_MAX of the last search. */
#define LOST_TRACE_MAX 4096
typedef struct {
    uint32_t t_s;                       /* Unix seconds */
    uint16_t score_m;                   /* score x 1000 */
    uint8_t  cls;                       /* LOST_CLS_* */
    uint8_t  mono;
} lost_trace_t;
/* Copies up to `max` into `out`; how many. */
int lost_job_trace(lost_trace_t *out, int max);
const char *lost_kind_name(int kind);

#endif /* LOST_JOB_H */
