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
