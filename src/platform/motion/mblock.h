/* SPDX-License-Identifier: GPL-3.0-or-later */
/* mblock.h — what a hardware motion map says about a picture, for the gate
 * before a detection look (src/core/detgate.h): a block that moves much of
 * the time is part of the scene, not something to look at. On an NT98321
 * one block of a camera's 36, always the same, moved alone in about a
 * quarter of its pictures (57-64 a minute at four a second), as a clock
 * in the picture, a blinking light or a flag would: 50-81 more looks a
 * minute, where the CPU's measure (mgate.h), which learns such motion as
 * the scene's usual, let none through. This is the same learning for a
 * map of blocks.
 *
 * Per block, how often it moved: a running average over about a minute of
 * pictures. A block that moved in more than `habit` of them is habitual
 * and does not count; the picture moved when at least `min_blocks` others
 * did. Something that comes into view moves the blocks around it, and
 * one that stays in a habitual block is seen by the gate's forced looks.
 * Plain C, no platform, tested on the host (tests/test_mgate.c). */
#ifndef MBLOCK_H
#define MBLOCK_H

#include <stdint.h>

#define MBLOCK_ROWS 34
#define MBLOCK_COLS 32

typedef struct {
    float alpha;                    /* a picture's weight in a block's rate (1/256: about a minute at 4 a second) */
    float habit;                    /* a block moving more often than this is habitual (0.15) */
    int   min_blocks;               /* the picture moved when this many others did (1) */
} mblock_params_t;

void mblock_defaults(mblock_params_t *p);

typedef struct {
    mblock_params_t p;
    int      rows, cols;            /* the map's shape; 0 none yet */
    float    rate[MBLOCK_ROWS][MBLOCK_COLS];
    int      habitual;              /* blocks habitual after the last picture */
} mblock_t;

/* `b` with parameters `p` (NULL: the defaults), nothing learned. */
void mblock_init(mblock_t *b, const mblock_params_t *p);

/* A picture's map: rows x cols blocks, bit c of map[r] block (r, c) moved.
 * Returns how many blocks that are not habitual moved; whether the picture
 * moved is that against min_blocks. Another shape starts afresh. */
int  mblock_picture(mblock_t *b, const uint32_t *map, int rows, int cols);
/* The same, and the moved blocks that are not habitual into out[0, rows)
 * (rows and cols cut to MBLOCK_ROWS, MBLOCK_COLS; out may be NULL). */
int  mblock_picture_out(mblock_t *b, const uint32_t *map, int rows, int cols, uint32_t *out);

/* The picture behind mblock_picture's count `n` moved. */
static inline int mblock_moved(const mblock_t *b, int n) { return n >= b->p.min_blocks; }

#endif /* MBLOCK_H */
