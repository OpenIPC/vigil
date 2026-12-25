/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sp420.c — semi-planar 4:2:0 into hal_pic_t (sp420.h). */
#include "sp420.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

void sp420_draw(const hal_pic_t *dst, const vg_rect_t *r, const sp420_t *src, unsigned char *row)
{
    unsigned w = (unsigned)r->w, h = (unsigned)r->h, sw = src->w & ~1u, sh = src->h & ~1u;
    if (w < 2 || h < 2 || sw < 2 || sh < 2) return;
    unsigned x0 = (unsigned)r->x, y0 = (unsigned)r->y;
    const int vi = src->vu ? 0 : 1, ui = src->vu ? 1 : 0;
    /* the source column of each destination column, and of each chroma
     * pair (the even one: the pair's first byte) */
    unsigned stack[1024], *xm = w <= 1024 ? stack : malloc(sizeof *xm * w);
    if (!xm) return;
    for (unsigned x = 0; x < w; ++x) xm[x] = (unsigned)((unsigned long long)x * sw / w);
    unsigned last = ~0u;
    for (unsigned y = 0; y < h; ++y) {
        unsigned sy = (unsigned)((unsigned long long)y * sh / h);
        if (sy != last) memcpy(row, src->y + (size_t)sy * src->ys, sw);
        last = sy;
        unsigned char *d = dst->y + (size_t)(y0 + y) * dst->ys + x0;
        for (unsigned x = 0; x < w; ++x) d[x] = row[xm[x]];
    }
    last = ~0u;
    for (unsigned y = 0; y < h / 2; ++y) {
        unsigned sy = (unsigned)((unsigned long long)y * (sh / 2) / (h / 2));
        if (sy != last) memcpy(row, src->c + (size_t)sy * src->cs, sw);
        last = sy;
        unsigned char *du = dst->u + (size_t)(y0 / 2 + y) * dst->cs + x0 / 2;
        unsigned char *dv = dst->v + (size_t)(y0 / 2 + y) * dst->cs + x0 / 2;
        for (unsigned x = 0; x < w / 2; ++x) {
            unsigned sx = xm[2 * x] & ~1u;
            dv[x] = row[sx + vi];
            du[x] = row[sx + ui];
        }
    }
    if (xm != stack) free(xm);
}

int sp420_copy(const sp420_t *src, const vg_rect_t *r, hal_pic_t *out)
{
    unsigned x0 = 0, y0 = 0, w = src->w & ~1u, h = src->h & ~1u;
    if (r) {
        if (r->x < 0 || r->y < 0 || r->w < 2 || r->h < 2) return -1;
        x0 = (unsigned)r->x & ~1u;
        y0 = (unsigned)r->y & ~1u;
        w = (unsigned)r->w & ~1u;
        h = (unsigned)r->h & ~1u;
        if ((uint64_t)x0 + w > (src->w & ~1u) || (uint64_t)y0 + h > (src->h & ~1u)) return -1;
    }
    if (w < 2 || h < 2) return -1;
    unsigned char *y = malloc((size_t)w * h * 3 / 2 + w);
    if (!y) return -1;
    unsigned char *u = y + (size_t)w * h, *v = u + (size_t)(w / 2) * (h / 2);
    unsigned char *row = v + (size_t)(w / 2) * (h / 2);     /* w bytes past the picture */
    const int vi = src->vu ? 0 : 1, ui = src->vu ? 1 : 0;
    for (unsigned k = 0; k < h; ++k) memcpy(y + (size_t)k * w, src->y + (size_t)(y0 + k) * src->ys + x0, w);
    for (unsigned k = 0; k < h / 2; ++k) {
        memcpy(row, src->c + (size_t)(y0 / 2 + k) * src->cs + x0, w);
        unsigned char *du = u + (size_t)k * (w / 2), *dv = v + (size_t)k * (w / 2);
        for (unsigned x = 0; x < w / 2; ++x) {
            dv[x] = row[2 * x + vi];
            du[x] = row[2 * x + ui];
        }
    }
    *out = (hal_pic_t){ y, u, v, w, h, w, w / 2 };
    return 0;
}

/* `n` groups of `by` samples, `step` bytes apart in the row, each group
 * added to its sum. */
static void sum_row(uint16_t *sum, const unsigned char *row, unsigned n, unsigned by, unsigned step)
{
    for (unsigned x = 0; x < n; ++x) {
        unsigned s = 0;
        for (unsigned k = 0; k < by; ++k) s += row[(x * by + k) * step];
        sum[x] = (uint16_t)(sum[x] + s);
    }
}

int sp420_shrink(const sp420_t *src, unsigned by, hal_pic_t *out)
{
    if (by == 1) return sp420_copy(src, NULL, out);
    if (by != 2 && by != 4) return -1;
    const unsigned w = src->w / by & ~1u, h = src->h / by & ~1u, sw = w * by, sq = by * by;
    if (w < 2 || h < 2) return -1;
    unsigned char *y = malloc((size_t)w * h * 3 / 2);
    /* a row's sums (16 x 255 at most), then a source row */
    uint16_t *sum = malloc(sizeof *sum * w + sw);
    if (!y || !sum) {
        free(y);
        free(sum);
        return -1;
    }
    unsigned char *row = (unsigned char *)(sum + w), *u = y + (size_t)w * h, *v = u + (size_t)(w / 2) * (h / 2);
    for (unsigned r = 0; r < h; ++r) {
        memset(sum, 0, sizeof *sum * w);
        for (unsigned k = 0; k < by; ++k) {
            memcpy(row, src->y + (size_t)(r * by + k) * src->ys, sw);
            sum_row(sum, row, w, by, 1);
        }
        for (unsigned x = 0; x < w; ++x) y[(size_t)r * w + x] = (unsigned char)((sum[x] + sq / 2) / sq);
    }
    uint16_t *su = sum, *sv = sum + w / 2;
    const int vi = src->vu ? 0 : 1, ui = src->vu ? 1 : 0;
    for (unsigned r = 0; r < h / 2; ++r) {
        memset(sum, 0, sizeof *sum * w);
        for (unsigned k = 0; k < by; ++k) {
            memcpy(row, src->c + (size_t)(r * by + k) * src->cs, sw);
            sum_row(su, row + ui, w / 2, by, 2);
            sum_row(sv, row + vi, w / 2, by, 2);
        }
        for (unsigned x = 0; x < w / 2; ++x) {
            u[(size_t)r * (w / 2) + x] = (unsigned char)((su[x] + sq / 2) / sq);
            v[(size_t)r * (w / 2) + x] = (unsigned char)((sv[x] + sq / 2) / sq);
        }
    }
    free(sum);
    *out = (hal_pic_t){ y, u, v, w, h, w, w / 2 };
    return 0;
}
