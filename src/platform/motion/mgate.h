/* SPDX-License-Identifier: GPL-3.0-or-later */
/* mgate.h — a motion gate before a detection look: whether a camera's new
 * picture is worth the engine, judged on the CPU from its luma
 * (docs/detection.md, "The motion gate"). Plain C, no platform: the
 * arithmetic is tested on the host and a platform feeds it the luma of the
 * picture it has already scaled for the network.
 *
 * Per picture:
 *   1. the luma, averaged down to w x h (the motion shape);
 *   2. blurred with a 9x9 Gaussian (sigma 1.7: OpenCV's for a 9x9
 *      kernel), so sensor noise and compression blocks are not motion;
 *   3. its mean absolute difference from a learned background (a running
 *      average of the blurred pictures), 0..255: the picture's motion;
 *   4. the motion's own running mean: what this camera's scene usually
 *      does (trees, rain, noise at night).
 * A picture is looked at when its motion stands above that mean
 * (motion > mean_motion * motion_k + motion_floor), or while a forced
 * cycle runs: when the last look is force_ms old, the next force_frames
 * pictures are looked at whatever their motion, so a still person or a
 * slow change is seen again. After a look, what it found sets the pace:
 * a find scoring above act_k of the usual finds' score (activity) keeps
 * the cycle going; a look with none decays both means toward their
 * baselines, so a scene that went quiet is gated as one again. */
#ifndef MGATE_H
#define MGATE_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    int   w, h;                     /* the motion shape */
    float bg_alpha;                 /* the background's running average, a picture's weight */
    float mean_alpha;               /* the motion's and the finds' running means, a look's weight */
    float motion_k, motion_floor;   /* looked at above mean_motion * motion_k + motion_floor */
    int   force_ms;                 /* the last look older than this: a forced cycle */
    int   force_frames;             /* the pictures a forced cycle looks at */
    float act_k;                    /* activity: a find above mean_dscore * act_k */
    float decay;                    /* an idle look moves the means this much toward the baselines */
    float base_motion, base_dscore; /* the baselines */
} mgate_params_t;

/* The defaults: 80x48, a background of the last ~20 pictures, 1.5 s and 5
 * pictures for a forced cycle, activity above half the usual find. */
void mgate_defaults(mgate_params_t *p);

/* "key=value,..." over *p (w, h, bg_alpha, mean_alpha, motion_k,
 * motion_floor, force_ms, force_frames, act_k, decay, base_motion,
 * base_dscore): for trying the gate on a board (VIGIL_MGATE). How many
 * were taken; an unknown key or a bad value is skipped. */
int mgate_params_parse(mgate_params_t *p, const char *s);

#define MGATE_MAX_PX (160 * 120)

typedef struct {
    mgate_params_t p;
    int      primed;                /* a background was learned */
    float    bg[MGATE_MAX_PX];
    uint8_t  cur[MGATE_MAX_PX];
    float    mean_motion, mean_dscore;
    float    motion;                /* the last picture's */
    int64_t  last_look_ms;          /* the last picture looked at; 0 none */
    int      force_left;
    /* what it decided, for the log and the page */
    unsigned long long pictures, looked, forced;
} mgate_t;

/* `g` with parameters `p` (NULL: the defaults), nothing learned. */
void mgate_init(mgate_t *g, const mgate_params_t *p);

/* A new picture's luma (w x h, rows `stride` bytes apart; `step` > 1 reads
 * only every step-th pixel of each row and row of a cell, for a luma read
 * through an uncached mapping) at `now_ms`: 1 to look at it, 0 to skip it.
 * The background learns from every picture. */
int mgate_picture(mgate_t *g, const uint8_t *luma, int w, int h, int stride, int step, int64_t now_ms);

/* What the look at the picture mgate_picture said 1 to found: its best
 * score, 0..1 (0: nothing). */
void mgate_looked(mgate_t *g, float dscore, int64_t now_ms);

#endif /* MGATE_H */
