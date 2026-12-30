/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hi_pic.h — the pictures VPSS and VO hand out, read for the zero channel
 * and for snapshots (hal_display_grab, hal_display_still on hi3536dv100
 * and hi3520dv200). Plain C, no SDK header: test_core checks it. */
#ifndef HI_PIC_H
#define HI_PIC_H

#include "hal_display.h"
#include "vg_types.h"

/* The chroma's order in the MPP's PIXEL_FORMAT_YUV_SEMIPLANAR_420: 1, V
 * before U (NV21), HiSilicon's; FY01's is 0, U first (fy01.cmake). */
#ifndef HI_SP420_VU
#define HI_SP420_VU 1
#endif

/* PIXEL_FORMAT_YUV_SEMIPLANAR_420 as the MPP lays it out: a plane of Y,
 * then one of the chroma interleaved (HI_SP420_VU). */
typedef struct {
    const unsigned char *y, *c;
    unsigned w, h;              /* even */
    unsigned ys, cs;            /* bytes per row */
} hi_sp420_t;

/* Where the zero channel draws a tile's picture: the picture's rectangle
 * on the output (`video`, output pixels) mapped back into a sw x sh
 * screen through the inner rectangle the margins leave (overscan_unmap),
 * every edge even and inside the screen; w or h 0 when nothing shows. */
vg_rect_t hi_pic_screen_rect(const vg_rect_t *video, const vg_rect_t *inner, unsigned sw, unsigned sh);

/* `src` scaled into rectangle `r` of `dst` (nearest pixel; r even and
 * inside dst: hi_pic_screen_rect's). Each source row is read once, whole,
 * into `row` (at least ys and cs bytes): the source is the media memory,
 * read as little and as linearly as can be. */
void hi_pic_draw(const hal_pic_t *dst, const vg_rect_t *r, const hi_sp420_t *src, unsigned char *row);

/* `src` at its own size (`shrink` 1), or 2 or 4 times smaller each way
 * (sp420_shrink), into a new planar picture: y, u and v in one malloc'd
 * block at out->y (hal_display_still's). 0, or -1 (no memory). */
int hi_pic_copy(const hi_sp420_t *src, unsigned shrink, hal_pic_t *out);

#endif /* HI_PIC_H */
