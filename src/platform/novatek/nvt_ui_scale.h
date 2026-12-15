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

/* The GUI plane's pixel format. ARGB1555 (display.ui_format, hal_novatek.c)
 * halves what the display reads from the DDR for this plane, ~500 MB/s
 * at 1080p60 in ARGB8888; LCD310 has no 16-bit format with more alpha
 * (RGB565, ARGB1555, RGB888, ARGB8888 and palettes). The value is the
 * bytes a pixel. */
typedef enum { NVT_PX_ARGB1555 = 2, NVT_PX_ARGB8888 = 4 } nvt_px_t;

/* One ARGB8888 pixel (not premultiplied) as ARGB1555 at plane x, y:
 * opaque from half alpha up, else 0 (the video shows). What is
 * translucent over a tile is 60 to 90 % (the signal badge, the reorder
 * view's labels) and comes out opaque; a 20 to 40 % fill is drawn on the
 * UI's own opaque panels, blended by LVGL before this; edges between the
 * UI and a hole, which the scale mixes, are cut straight. The colour is
 * dithered to 5 bits a channel with a 4x4 ordered pattern: rounded, the
 * menus' dark vertical gradient was eight bands, tinted where one channel
 * stepped before another. On average the pattern is the 8-bit colour;
 * black, white and any colour 5 bits hold exactly come out plain. */
static inline uint16_t nvt_px_1555(uint32_t v, unsigned x, unsigned y)
{
    /* the 4x4 Bayer matrix, as thresholds 8..248 of 255 */
    static const uint8_t k_bayer[4][4] = { { 8, 136, 40, 168 }, { 200, 72, 232, 104 }, { 56, 184, 24, 152 },
                                           { 248, 120, 216, 88 } };
    if (v >> 24 < 128) return 0;
    unsigned t = k_bayer[y & 3][x & 3];
    /* floor((c * 31 + t) / 255), exact for these sums (below 65535) */
#define NVT_Q5(c) ((((c) * 31 + t) + 1 + (((c) * 31 + t) >> 8)) >> 8)
    unsigned r = NVT_Q5(v >> 16 & 255), g = NVT_Q5(v >> 8 & 255), b = NVT_Q5(v & 255);
#undef NVT_Q5
    return (uint16_t)(0x8000u | r << 10 | g << 5 | b);
}

/* The source's x0..x1, y0..y1 (inclusive) of `src` (sw x sh, ARGB8888,
 * not premultiplied) into `dst` (dw x dh, `line` bytes a row, pixels of
 * `fmt`; ARGB1555 as nvt_px_1555 makes them), scaled
 * bilinearly, or copied when the sizes are equal. A destination pixel
 * reads the source pixels around its centre, so the part redone is the
 * one around the source's, a pixel wider on each side. Where the four
 * alphas differ (a tile's hole next to the UI), each colour is weighted
 * by its alpha too. Without memory for the tables each tap is worked
 * out in place (slower, the same pixels). Returns -1 only for a source
 * wider or taller than 65535 (nothing written). */
int  nvt_scale_put(nvt_scale_t *s, const uint32_t *src, unsigned sw, unsigned sh, uint8_t *dst, size_t line,
                   nvt_px_t fmt, int dw, int dh, int x0, int y0, int x1, int y1);
void nvt_scale_free(nvt_scale_t *s);
/* The tests: the tables' allocator (NULL: malloc), to make it fail. */
void nvt_scale_set_alloc_for_tests(void *(*alloc)(size_t));

#endif /* NVT_UI_SCALE_H */
