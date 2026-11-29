/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sstar_geom.h — where an i2m input port's picture goes: its window, the
 * decoder's output size and the display's zoom-in window
 * (hal_sigmastar.c). Plain C, no SDK header: test_core checks it. */
#ifndef SSTAR_GEOM_H
#define SSTAR_GEOM_H

#include "aspect.h"

/* The decoder's scaler shrinks at most 8 times, to multiples of 8
 * (hal_sigmastar.c, out_size). */
#define SSTAR_SCALE_ALIGN 8
#define SSTAR_SCALE_MAX   8

/* The window for a picture of shape `shape` in `tile` (on the output):
 * fitted inside it, centred (fit), or the whole tile (stretch, fill);
 * even. */
vg_rect_t sstar_win(const vg_rect_t *tile, vg_ratio_t shape, vg_aspect_t how);

/* The size the decoder of a pic_w x pic_h picture outputs for that tile,
 * under zoom `z` (NULL: none). */
void sstar_out_size(const vg_rect_t *tile, vg_ratio_t shape, vg_aspect_t how, const vg_rect_t *z, unsigned pic_w,
                    unsigned pic_h, unsigned *ow, unsigned *oh);

/* For an sw x sh picture on the port: its window on the output and the
 * part of it shown there (the zoom-in window), every edge even and the
 * part never larger than the window. */
void sstar_port(const vg_rect_t *tile, vg_ratio_t shape, vg_aspect_t how, const vg_rect_t *z, unsigned sw,
                unsigned sh, vg_rect_t *win, vg_rect_t *crop);

#endif /* SSTAR_GEOM_H */
