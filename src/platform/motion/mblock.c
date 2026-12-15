/* SPDX-License-Identifier: GPL-3.0-or-later */
/* mblock.c — habitual blocks of a motion map (mblock.h). */
#include "mblock.h"

#include <string.h>

void mblock_defaults(mblock_params_t *p)
{
    p->alpha = 1.0f / 256;
    p->habit = 0.15f;
    p->min_blocks = 1;
}

void mblock_init(mblock_t *b, const mblock_params_t *p)
{
    memset(b, 0, sizeof *b);
    if (p) b->p = *p;
    else mblock_defaults(&b->p);
    if (b->p.min_blocks < 1) b->p.min_blocks = 1;
}

int mblock_picture(mblock_t *b, const uint32_t *map, int rows, int cols)
{
    if (rows < 1 || cols < 1) return 0;
    if (rows > MBLOCK_ROWS) rows = MBLOCK_ROWS;
    if (cols > MBLOCK_COLS) cols = MBLOCK_COLS;
    if (rows != b->rows || cols != b->cols) {
        memset(b->rate, 0, sizeof b->rate);
        b->rows = rows;
        b->cols = cols;
    }
    int n = 0, habitual = 0;
    for (int r = 0; r < rows; ++r)
        for (int c = 0; c < cols; ++c) {
            int moved = (map[r] >> c) & 1;
            float *x = &b->rate[r][c];
            /* judged by what the block did before this picture */
            if (*x > b->p.habit) ++habitual;
            else n += moved;
            *x += ((float)moved - *x) * b->p.alpha;
        }
    b->habitual = habitual;
    return n;
}
