/* SPDX-License-Identifier: GPL-3.0-or-later */
/* nvt_ui_scale.h — the Novatek UI's bilinear scale into the GUI plane
 * (hal_ui_nvtfb.c): LVGL draws at the UI's size, the plane is the screen's
 * (or the margins' inner rectangle), and the display does not heighten
 * this plane itself. Plain C, so the host tests run it. */
#ifndef NVT_UI_SCALE_H
#define NVT_UI_SCALE_H

#include <stddef.h>
#include <stdint.h>

/* Per geometry: each destination column's and row's source pixels and
 * weight, so a flush divides nothing per pixel. */
typedef struct {
    unsigned sw, sh;                    /* the tables are for these sizes */
    int      dw, dh;
    struct nvt_tap { uint16_t i, j, w; } *x, *y;
} nvt_scale_t;

/* The source's x0..x1, y0..y1 (inclusive) of `src` (sw x sh, ARGB8888,
 * not premultiplied) into `dst` (dw x dh, `line` bytes a row), scaled
 * bilinearly, or copied when the sizes are equal. A destination pixel
 * reads the source pixels around its centre, so the part redone is the
 * one around the source's, a pixel wider on each side. Where the four
 * alphas differ (a tile's hole next to the UI), each colour is weighted
 * by its alpha too. Without memory for the tables each tap is worked
 * out in place (slower, the same pixels). Returns -1 only for a source
 * wider or taller than 65535 (nothing written). */
int  nvt_scale_put(nvt_scale_t *s, const uint32_t *src, unsigned sw, unsigned sh, uint8_t *dst, size_t line,
                   int dw, int dh, int x0, int y0, int x1, int y1);
void nvt_scale_free(nvt_scale_t *s);
/* The tests: the tables' allocator (NULL: malloc), to make it fail. */
void nvt_scale_set_alloc_for_tests(void *(*alloc)(size_t));

#endif /* NVT_UI_SCALE_H */
