/* SPDX-License-Identifier: GPL-3.0-or-later */
/* lost_pic.c — a lost thing's box read from a decoded picture (lost_pic.h). */
#include <stdlib.h>
#include <string.h>

#include "lost_pic.h"

/* Each cell's mean from at most this many pixels a side: a box of a 4K
 * picture is thousands of pixels a cell, and 4 x 4 of them, spread over
 * it, give the same mean to within the noise. */
#define CELL_TAPS 4
/* The picture's colour from a sparse grid of its chroma: an infrared
 * picture's is flat at 128 nearly everywhere (a little noise, the
 * camera's coloured OSD text where it draws it after the picture). A
 * snowy car park lit by street lamps at night, colour but little of it,
 * had at most 76% of its points within MONO_DEV of grey (an SSR621Q's
 * camera, a day's pictures every 3 h); one point an average over it
 * flipped. */
#define MONO_GRID 24
#define MONO_DEV  4
#define MONO_PCT  90
/* The grid's median this far from grey (both chroma planes' distances
 * summed): the whole picture is in one colour. A camera whose infrared
 * filter opens at night without going to black and white shows the
 * lamps' light as red. */
#define TINT_DEV  16

static int by_int(const void *a, const void *b) { return *(const int *)a - *(const int *)b; }

/* Where a side's cells are read, worked out once for the picture: a
 * double's multiply a pixel took 27 ms of it on a SoC without floating
 * point. */
typedef struct {
    int      taps;
    uint8_t  in[LOST_G];                    /* the cell is inside the picture */
    unsigned at[LOST_G][CELL_TAPS];         /* its pixels */
    unsigned half[LOST_G][2];               /* its chroma's: coarse as it is, two do */
} axis_t;

static void axis(axis_t *a, double pos, double size, unsigned len)
{
    double cell = size * len / LOST_IN, from = pos * len - LOST_OFF * cell;
    a->taps = cell >= CELL_TAPS ? CELL_TAPS : cell >= 1 ? (int)cell : 1;
    for (int c = 0; c < LOST_G; ++c) {
        double p = from + c * cell;
        a->in[c] = p >= 0 && p + cell <= len + 0.5;
        if (!a->in[c]) continue;
        for (int t = 0; t < a->taps; ++t) {
            unsigned q = (unsigned)(p + (t + 0.5) * cell / a->taps);
            a->at[c][t] = q < len ? q : len - 1;
        }
        for (int t = 0; t < 2; ++t) {
            unsigned q = (unsigned)((p + (0.25 + 0.5 * t) * cell) / 2);
            a->half[c][t] = q < len / 2 ? q : len / 2 - 1;
        }
    }
}

int lost_pic_sample(const uint8_t *y, unsigned ys, const uint8_t *u, const uint8_t *v, unsigned cs, unsigned w,
                    unsigned h, const lost_box_t *box, lost_sample_t *out)
{
    memset(out, 0, sizeof *out);
    if (!y || w < 2 || h < 2 || !box || box->w <= 0 || box->h <= 0) return -1;
    /* the box grown by a quarter of its size each side: LOST_G cells, the
     * box LOST_IN of them in the middle */
    axis_t ax, ay;
    axis(&ax, box->x, box->w, w);
    axis(&ay, box->y, box->h, h);
    int inside = 0, colour = u && v && cs;
    for (int cy = 0; cy < LOST_G; ++cy)
        for (int cx = 0; cx < LOST_G; ++cx) {
            int i = cy * LOST_G + cx;
            if (!ax.in[cx] || !ay.in[cy]) continue;
            unsigned sum = 0, n = (unsigned)(ax.taps * ay.taps);
            for (int ty = 0; ty < ay.taps; ++ty) {
                const uint8_t *row = y + (size_t)ay.at[cy][ty] * ys;
                for (int tx = 0; tx < ax.taps; ++tx) sum += row[ax.at[cx][tx]];
            }
            out->l[i] = (uint8_t)((sum + n / 2) / n);
            if (colour) {
                int su = 0, sv = 0;
                for (int k = 0; k < 4; ++k) {
                    size_t o = (size_t)ay.half[cy][k >> 1] * cs + ax.half[cx][k & 1];
                    su += u[o];
                    sv += v[o];
                }
                out->u[i] = (int8_t)(su / 4 - 128);
                out->v[i] = (int8_t)(sv / 4 - 128);
            }
            out->in[i] = LOST_CELL_IN;
            ++inside;
        }
    if (!inside) return -1;
    if (colour) {
        int du[MONO_GRID * MONO_GRID], dv[MONO_GRID * MONO_GRID], grey = 0, n = 0;
        for (int gy = 0; gy < MONO_GRID; ++gy)
            for (int gx = 0; gx < MONO_GRID; ++gx, ++n) {
                unsigned xx = (2 * (unsigned)gx + 1) * (w / 2) / (2 * MONO_GRID);
                unsigned yy = (2 * (unsigned)gy + 1) * (h / 2) / (2 * MONO_GRID);
                du[n] = u[(size_t)yy * cs + xx] - 128;
                dv[n] = v[(size_t)yy * cs + xx] - 128;
                grey += abs(du[n]) + abs(dv[n]) <= MONO_DEV;
            }
        qsort(du, (size_t)n, sizeof *du, by_int);
        qsort(dv, (size_t)n, sizeof *dv, by_int);
        out->mono = grey * 100 >= MONO_PCT * n;
        out->tint = !out->mono && abs(du[n / 2]) + abs(dv[n / 2]) >= TINT_DEV;
        out->colour = 1;
    }
    lost_sample_finish(out);
    return 0;
}
