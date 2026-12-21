/* SPDX-License-Identifier: GPL-3.0-or-later */
/* lost_pic.c — a lost thing's box read from a decoded picture (lost_pic.h). */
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

int lost_pic_sample(const uint8_t *y, unsigned ys, const uint8_t *u, const uint8_t *v, unsigned cs, unsigned w,
                    unsigned h, const lost_box_t *box, lost_sample_t *out)
{
    memset(out, 0, sizeof *out);
    if (!y || w < 2 || h < 2 || !box || box->w <= 0 || box->h <= 0) return -1;
    /* the box grown by a quarter of its size each side: LOST_G cells, the
     * box LOST_IN of them in the middle */
    double cell_w = box->w * w / LOST_IN, cell_h = box->h * h / LOST_IN;
    double x0 = box->x * w - LOST_OFF * cell_w, y0 = box->y * h - LOST_OFF * cell_h;
    int taps_x = cell_w >= CELL_TAPS ? CELL_TAPS : cell_w >= 1 ? (int)cell_w : 1;
    int taps_y = cell_h >= CELL_TAPS ? CELL_TAPS : cell_h >= 1 ? (int)cell_h : 1;
    int inside = 0;
    for (int cy = 0; cy < LOST_G; ++cy)
        for (int cx = 0; cx < LOST_G; ++cx) {
            double px = x0 + cx * cell_w, py = y0 + cy * cell_h;
            int i = cy * LOST_G + cx;
            if (px < 0 || py < 0 || px + cell_w > w + 0.5 || py + cell_h > h + 0.5) continue;
            unsigned sum = 0, n = 0;
            for (int ty = 0; ty < taps_y; ++ty) {
                unsigned yy = (unsigned)(py + (ty + 0.5) * cell_h / taps_y);
                if (yy >= h) yy = h - 1;
                const uint8_t *row = y + (size_t)yy * ys;
                for (int tx = 0; tx < taps_x; ++tx) {
                    unsigned xx = (unsigned)(px + (tx + 0.5) * cell_w / taps_x);
                    if (xx >= w) xx = w - 1;
                    sum += row[xx];
                    ++n;
                }
            }
            out->l[i] = (uint8_t)((sum + n / 2) / n);
            out->in[i] = 1;
            ++inside;
        }
    if (!inside) return -1;
    if (u && v && cs) {
        unsigned grey = 0, n = 0;
        for (int gy = 0; gy < MONO_GRID; ++gy)
            for (int gx = 0; gx < MONO_GRID; ++gx) {
                unsigned xx = (unsigned)((gx + 0.5) * (w / 2) / MONO_GRID), yy = (unsigned)((gy + 0.5) * (h / 2) / MONO_GRID);
                int du = u[(size_t)yy * cs + xx] - 128, dv = v[(size_t)yy * cs + xx] - 128;
                grey += (du < 0 ? -du : du) + (dv < 0 ? -dv : dv) <= MONO_DEV;
                ++n;
            }
        out->mono = grey * 100 >= (unsigned)MONO_PCT * n;
    }
    lost_sample_finish(out);
    return 0;
}
