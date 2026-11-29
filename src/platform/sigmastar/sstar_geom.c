/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sstar_geom.c — an i2m input port's window, decoder output and zoom-in
 * window (sstar_geom.h). Why each is as it is: hal_sigmastar.c, out_size
 * and port_zoom. */
#include "sstar_geom.h"

vg_rect_t sstar_win(const vg_rect_t *tile, vg_ratio_t shape, vg_aspect_t how)
{
    return aspect_fit(tile, how == VG_ASPECT_FIT ? shape : (vg_ratio_t){ 0, 0 }, 2);
}

/* How many times larger than the window the decoder's picture may be
 * under zoom z: the zoom itself, rounded down to 1, 2, 4 or 8 times. The
 * display only enlarges, so the part it shows must not be larger than
 * the window; and each larger output is a new decoder at a keyframe, so
 * the wheel's small steps do not each make one. */
static unsigned zoom_scale(const vg_rect_t *z)
{
    if (!aspect_zoomed(z)) return 1;
    int side = z->w > z->h ? z->w : z->h;
    unsigned f = 1;
    while (f < SSTAR_SCALE_MAX && (long long)side * f * 2 <= VG_ZOOM_ONE) f *= 2;
    return f;
}

void sstar_out_size(const vg_rect_t *tile, vg_ratio_t shape, vg_aspect_t how, const vg_rect_t *z, unsigned pic_w,
                    unsigned pic_h, unsigned *ow, unsigned *oh)
{
    vg_rect_t w = sstar_win(tile, shape, how);
    if (how == VG_ASPECT_FILL) w = aspect_cover(&w, shape);
    unsigned f = zoom_scale(z);
    aspect_scaled_size(pic_w, pic_h, (unsigned)w.w * f, (unsigned)w.h * f, SSTAR_SCALE_ALIGN, SSTAR_SCALE_MAX, ow,
                       oh);
}

/* Part `c` cut to at most `win` (the display does not shrink), keeping
 * its middle, even. */
static void no_larger(vg_rect_t *c, const vg_rect_t *win)
{
    if (c->w > win->w) {
        c->x += (c->w - win->w) / 2 & ~1;
        c->w = win->w;
    }
    if (c->h > win->h) {
        c->y += (c->h - win->h) / 2 & ~1;
        c->h = win->h;
    }
}

void sstar_port(const vg_rect_t *tile, vg_ratio_t shape, vg_aspect_t how, const vg_rect_t *z, unsigned sw,
                unsigned sh, vg_rect_t *win, vg_rect_t *crop)
{
    vg_rect_t w = sstar_win(tile, shape, how);
    vg_rect_t c = { 0, 0, (int)sw, (int)sh };
    if (how == VG_ASPECT_FILL) {
        c = aspect_crop(sw, sh, shape, (unsigned)w.w, (unsigned)w.h, 2);
        no_larger(&c, &w);
    }
    if (aspect_zoom(tile, &w, &c, z, 2, win, crop)) {
        no_larger(crop, win);
    } else {
        *win = w;
        *crop = c;
    }
}
