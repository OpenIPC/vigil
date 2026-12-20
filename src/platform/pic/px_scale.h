/* SPDX-License-Identifier: GPL-3.0-or-later */
/* px_scale.h — the UI's bilinear scale into a display plane, for a HAL
 * whose display does not scale the plane itself (Novatek's GUI plane,
 * hal_ui_nvtfb.c) or scales it badly (the XM8536E's image layer in
 * ARGB1555 repeats pixels, hal_ui_vo.c): LVGL draws at the UI's size, the
 * plane is the screen's (or the margins' inner rectangle). Plain C, so
 * the host tests run it; shared by the platforms (src/platform/pic). */
#ifndef PX_SCALE_H
#define PX_SCALE_H

#include <stddef.h>
#include <stdint.h>

/* Per geometry: each destination column's and row's source pixels and
 * weight, so a flush divides nothing per pixel. */
typedef struct {
    unsigned sw, sh;                    /* the tables are for these sizes */
    int      dw, dh;
    struct px_tap { uint16_t i, j, w; } *x, *y;
} px_scale_t;

/* The GUI plane's pixel format. ARGB1555 (display.ui_format, hal_novatek.c)
 * halves what the display reads from the DDR for this plane, ~500 MB/s
 * at 1080p60 in ARGB8888; LCD310 has no 16-bit format with more alpha
 * (RGB565, ARGB1555, RGB888, ARGB8888 and palettes). The value is the
 * bytes a pixel. */
typedef enum { PX_ARGB1555 = 2, PX_ARGB8888 = 4 } px_fmt_t;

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
static inline uint16_t px_1555(uint32_t v, unsigned x, unsigned y)
{
    /* the 4x4 Bayer matrix, as thresholds 8..248 of 255 */
    static const uint8_t k_bayer[4][4] = { { 8, 136, 40, 168 }, { 200, 72, 232, 104 }, { 56, 184, 24, 152 },
                                           { 248, 120, 216, 88 } };
    if (v >> 24 < 128) return 0;
    unsigned t = k_bayer[y & 3][x & 3];
    /* floor((c * 31 + t) / 255), exact for these sums (below 65535) */
#define PX_Q5(c) ((((c) * 31 + t) + 1 + (((c) * 31 + t) >> 8)) >> 8)
    unsigned r = PX_Q5(v >> 16 & 255), g = PX_Q5(v >> 8 & 255), b = PX_Q5(v & 255);
#undef PX_Q5
    return (uint16_t)(0x8000u | r << 10 | g << 5 | b);
}

/* The source's x0..x1, y0..y1 (inclusive) of `src` (sw x sh, ARGB8888,
 * not premultiplied) into `dst` (dw x dh, `line` bytes a row, pixels of
 * `fmt`; ARGB1555 as px_1555 makes them), scaled
 * bilinearly, or copied when the sizes are equal. A destination pixel
 * reads the source pixels around its centre, so the part redone is the
 * one around the source's, a pixel wider on each side. Where the four
 * alphas differ (a tile's hole next to the UI), each colour is weighted
 * by its alpha too. Without memory for the tables each tap is worked
 * out in place (slower, the same pixels). Returns -1 only for a source
 * wider or taller than 65535 (nothing written). */
int  px_scale_put(px_scale_t *s, const uint32_t *src, unsigned sw, unsigned sh, uint8_t *dst, size_t line,
                   px_fmt_t fmt, int dw, int dh, int x0, int y0, int x1, int y1);
/* The part of a dw x dh destination px_scale_put redoes for the source's
 * x0..x1, y0..y1 (inclusive), and that part (or any) of the scaled
 * picture alone: a caller that splits it between threads (each with its
 * own px_scale_t) or copies it from another buffer. */
void px_scale_area(unsigned sw, unsigned sh, int dw, int dh, int x0, int y0, int x1, int y1, int *dx0, int *dy0,
                   int *dx1, int *dy1);
int  px_scale_rect(px_scale_t *s, const uint32_t *src, unsigned sw, unsigned sh, uint8_t *dst, size_t line,
                   px_fmt_t fmt, int dw, int dh, int dx0, int dy0, int dx1, int dy1);
void px_scale_free(px_scale_t *s);
/* The tests: the tables' allocator (NULL: malloc), to make it fail. */
void px_scale_set_alloc_for_tests(void *(*alloc)(size_t));

#endif /* PX_SCALE_H */
