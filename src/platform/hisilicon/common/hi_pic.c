/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hi_pic.c — the MPP's semi-planar pictures into hal_pic_t (hi_pic.h). */
#include "hi_pic.h"

#include <stdlib.h>
#include <string.h>

#include "overscan.h"

vg_rect_t hi_pic_screen_rect(const vg_rect_t *video, const vg_rect_t *inner, unsigned sw, unsigned sh)
{
    if (video->w <= 0 || video->h <= 0 || inner->w <= 0 || inner->h <= 0) return (vg_rect_t){ 0, 0, 0, 0 };
    vg_rect_t u = overscan_unmap(video, inner, sw, sh);
    int x0 = u.x < 0 ? 0 : u.x & ~1, y0 = u.y < 0 ? 0 : u.y & ~1;
    int x1 = u.x + u.w, y1 = u.y + u.h;
    x1 = x1 > (int)sw ? (int)sw & ~1 : x1 & ~1;
    y1 = y1 > (int)sh ? (int)sh & ~1 : y1 & ~1;
    if (x1 - x0 < 2 || y1 - y0 < 2) return (vg_rect_t){ 0, 0, 0, 0 };
    return (vg_rect_t){ x0, y0, x1 - x0, y1 - y0 };
}

void hi_pic_draw(const hal_pic_t *dst, const vg_rect_t *r, const hi_sp420_t *src, unsigned char *row)
{
    unsigned w = (unsigned)r->w, h = (unsigned)r->h, sw = src->w & ~1u, sh = src->h & ~1u;
    if (w < 2 || h < 2 || sw < 2 || sh < 2) return;
    unsigned x0 = (unsigned)r->x, y0 = (unsigned)r->y;
    /* the source column of each destination column, and of each chroma
     * pair (the even one: the pair's V, U after it) */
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
            dv[x] = row[sx];
            du[x] = row[sx + 1];
        }
    }
    if (xm != stack) free(xm);
}

int hi_pic_copy(const hi_sp420_t *src, hal_pic_t *out)
{
    unsigned w = src->w & ~1u, h = src->h & ~1u;
    if (w < 2 || h < 2) return -1;
    unsigned char *y = malloc((size_t)w * h * 3 / 2);
    if (!y) return -1;
    unsigned char *u = y + (size_t)w * h, *v = u + (size_t)(w / 2) * (h / 2);
    for (unsigned r = 0; r < h; ++r) memcpy(y + (size_t)r * w, src->y + (size_t)r * src->ys, w);
    for (unsigned r = 0; r < h / 2; ++r) {
        const unsigned char *s = src->c + (size_t)r * src->cs;
        unsigned char *du = u + (size_t)r * (w / 2), *dv = v + (size_t)r * (w / 2);
        for (unsigned x = 0; x < w / 2; ++x) {
            dv[x] = s[2 * x];
            du[x] = s[2 * x + 1];
        }
    }
    *out = (hal_pic_t){ y, u, v, w, h, w, w / 2 };
    return 0;
}
