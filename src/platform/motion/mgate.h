/* SPDX-License-Identifier: GPL-3.0-or-later */
/* mgate.h — a picture's motion measured on the CPU from its luma, for the
 * gate before a detection look (src/core/detgate.h; docs/detection.md,
 * "The motion gate") on a platform with no hardware block for it. Plain
 * C, no platform: the arithmetic is tested on the host and a platform
 * feeds it the luma of the picture it has already scaled for the network.
 * Reading every pixel through an uncached mapping costs an NT98332's A53
 * 39-44 ms a 640x384 picture, more than the look it would save; every 4th
 * each way (`step`), 3.2-4.4 ms.
 *
 * Per picture:
 *   1. the luma, averaged down to w x h (the motion shape);
 *   2. blurred with a 9x9 Gaussian (sigma 1.7: OpenCV's for a 9x9
 *      kernel), so sensor noise and compression blocks are not motion;
 *   3. its mean absolute difference from a learned background (a running
 *      average of the blurred pictures), 0..255: the picture's motion;
 *   4. the motion's own running mean and mean deviation: what this
 *      camera's scene usually does (trees, rain, noise at night).
 * The picture moved when its motion stands out of that
 * (motion > mean + dev * motion_k + motion_floor). When it goes on doing
 * so for long (the scene changed for good: the night's noise), the mean
 * follows it slowly, so a scene that got noisier is not "moving" for ever. */
#ifndef MGATE_H
#define MGATE_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    int   w, h;                     /* the motion shape */
    float bg_alpha;                 /* the background's running average, a picture's weight */
    float mean_alpha;               /* the motion's running mean, a still picture's weight */
    float drift_alpha;              /* and a moving one's: the scene's new normal, slowly */
    float motion_k, motion_floor;   /* moved above mean_motion + dev_motion * motion_k + motion_floor */
} mgate_params_t;

/* The defaults: 80x48, a background of the last ~20 pictures. */
void mgate_defaults(mgate_params_t *p);

#define MGATE_MAX_PX (80 * 48)

typedef struct {
    mgate_params_t p;
    int      primed;                /* a background was learned */
    float    bg[MGATE_MAX_PX];
    uint8_t  cur[MGATE_MAX_PX];
    uint8_t  delta[MGATE_MAX_PX];   /* each cell's difference from the background, the last picture's */
    float    mean_motion, dev_motion;
    float    motion;                /* the last picture's */
    unsigned long long pictures, moving;
} mgate_t;

/* `g` with parameters `p` (NULL: the defaults), nothing learned. */
void mgate_init(mgate_t *g, const mgate_params_t *p);

/* A new picture's luma (w x h, rows `stride` bytes apart; `step` > 1 reads
 * only every step-th pixel of each row and row of a cell): 1 it moved (the
 * first picture: nothing learned yet), 0 still. The background learns from
 * every picture. */
int mgate_picture(mgate_t *g, const uint8_t *luma, int w, int h, int stride, int step);

/* The last picture's moved cells as a map of blocks (the activity grid's
 * motion, det_box.h): the motion shape cut into `bw` x `bh` cells a block
 * (80x48 by 4 x 4: 20 x 12 blocks), a block moved when its cells differ
 * from the background by more than `delta` luma levels on average (after
 * the blur). Bit c of map[r] is block (r, c); *rows, *cols the map's
 * size, at most max_rows x 32. 0, or -1 before a background is learned. */
#define MGATE_MAP_DELTA 10
int mgate_map(const mgate_t *g, int bw, int bh, int delta, uint32_t *map, int max_rows, int *rows, int *cols);

#endif /* MGATE_H */
