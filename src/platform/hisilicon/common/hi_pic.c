/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hi_pic.c — the MPP's semi-planar pictures into hal_pic_t (hi_pic.h). */
#include "hi_pic.h"

#include <stdlib.h>
#include <string.h>

#include "overscan.h"
#include "sp420.h"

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
    sp420_t s = { src->y, src->c, src->w, src->h, src->ys, src->cs, HI_SP420_VU };
    sp420_draw(dst, r, &s, row);
}

int hi_pic_copy(const hi_sp420_t *src, unsigned shrink, hal_pic_t *out)
{
    sp420_t s = { src->y, src->c, src->w, src->h, src->ys, src->cs, HI_SP420_VU };
    return sp420_shrink(&s, shrink, out);
}
