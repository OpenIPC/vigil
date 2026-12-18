/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_lv_blend.c — LVGL's software blends, as vigil builds them (src/ui/lv_conf.h;
 * on 32-bit ARM with NEON, LVGL's assembly: cmake/lvgl.cmake), keep the UI
 * plane's colour key exact.
 *
 * The HiSilicon and SigmaStar UI planes make a tile see-through with a colour
 * key (hal_ui_hole): a pixel shows the video only while it is exactly the
 * key. LVGL's C blends leave a pixel alone where the mask, the image's
 * alpha or the two together give it no weight, so whatever is drawn over a
 * tile keeps the key around it (its anti-aliased edges are the theme's
 * business: ui_theme.c's hard edges and outlines). 9.2's NEON blends into
 * XRGB8888 (those planes' format) mix a weight of 0 too, and round 255 to
 * 254: the whole box of an icon, a glyph or a disc came out 254,0,254, an
 * opaque magenta square on the monitor and in the zero channel.
 *
 * Every blend that can reach the key is run here over a key-filled buffer,
 * through LVGL's own dispatch, for both 32-bit destinations: at weight 0
 * every pixel must still be the key, at full weight exactly what was drawn.
 * Widths 1 to 19 reach every tail of the vector loops. On x86 this checks
 * the C blends; built for 32-bit ARM, the ones vigild runs. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "lvgl.h"
#include "src/draw/sw/blend/lv_draw_sw_blend_private.h"
#include "src/draw/sw/blend/lv_draw_sw_blend_to_argb8888.h"
#include "src/draw/sw/blend/lv_draw_sw_blend_to_rgb888.h"

#define KEY   0xFFFF00FFu               /* the boards' key, opaque (hal_ui_hifb.c, hal_ui_fbdev.c) */
#define ROWS  3
#define WMAX  19
#define PITCH 24                        /* pixels: the rows are not the width apart */

static int fails, checks;

static uint32_t dst[ROWS * PITCH];
static uint8_t  mask[ROWS * PITCH];
static uint32_t src32[ROWS * PITCH];
static uint16_t src16[ROWS * PITCH];
static uint8_t  src24[ROWS * PITCH * 3];

enum { DEST_XRGB, DEST_ARGB };
static const char *const k_dest[] = { "XRGB8888", "ARGB8888" };

static void key_fill(void)
{
    for (int i = 0; i < ROWS * PITCH; ++i) dst[i] = KEY;
}

/* Every pixel of the w-wide area: the key (want_key) or `want`. */
static void expect(const char *what, int dest, int w, int weight, int want_key, uint32_t want)
{
    ++checks;
    for (int y = 0; y < ROWS; ++y)
        for (int x = 0; x < w; ++x) {
            uint32_t p = dst[y * PITCH + x];
            uint32_t e = want_key ? KEY : want;
            /* XRGB8888: the X byte is not a colour; ARGB8888: opaque over opaque */
            uint32_t m = dest == DEST_XRGB ? 0x00FFFFFFu : 0xFFFFFFFFu;
            if ((p & m) != (e & m)) {
                printf("FAIL %s into %s, width %d, weight %d: pixel %d,%d is %08x, not %08x\n", what, k_dest[dest], w,
                       weight, x, y, (unsigned)p, (unsigned)e);
                ++fails;
                return;
            }
        }
    /* past the area: untouched */
    for (int y = 0; y < ROWS; ++y)
        for (int x = w; x < PITCH; ++x)
            if (dst[y * PITCH + x] != KEY) {
                printf("FAIL %s into %s, width %d: wrote past the area at %d,%d\n", what, k_dest[dest], w, x, y);
                ++fails;
                return;
            }
}

static void blend_fill(int dest, lv_draw_sw_blend_fill_dsc_t *d)
{
    if (dest == DEST_XRGB) lv_draw_sw_blend_color_to_rgb888(d, 4);
    else lv_draw_sw_blend_color_to_argb8888(d);
}

static void blend_image(int dest, lv_draw_sw_blend_image_dsc_t *d)
{
    if (dest == DEST_XRGB) lv_draw_sw_blend_image_to_rgb888(d, 4);
    else lv_draw_sw_blend_image_to_argb8888(d);
}

/* A colour through a mask (a glyph, an A8 icon, a disc, an anti-aliased
 * edge), at full opacity and at half. */
static void test_fill(int dest, int w)
{
    const lv_color_t c = lv_color_make(0x11, 0x0d, 0x0b);
    const uint32_t c32 = 0xFF110d0bu;
    static const lv_opa_t opas[] = { LV_OPA_COVER, LV_OPA_50 };
    for (size_t o = 0; o < sizeof opas / sizeof opas[0]; ++o)
        {
            key_fill();
            memset(mask, 0, sizeof mask);
            lv_draw_sw_blend_fill_dsc_t d = { .dest_buf = dst, .dest_w = w, .dest_h = ROWS,
                                              .dest_stride = PITCH * 4, .mask_buf = mask, .mask_stride = PITCH,
                                              .color = c, .opa = opas[o] };
            blend_fill(dest, &d);
            expect(o ? "a colour through a mask, half opacity" : "a colour through a mask", dest, w, 0, 1, 0);
        }
    key_fill();
    memset(mask, LV_OPA_COVER, sizeof mask);
    lv_draw_sw_blend_fill_dsc_t d = { .dest_buf = dst, .dest_w = w, .dest_h = ROWS, .dest_stride = PITCH * 4,
                                      .mask_buf = mask, .mask_stride = PITCH, .color = c, .opa = LV_OPA_COVER };
    blend_fill(dest, &d);
    expect("a colour through a full mask", dest, w, 255, 0, c32);
}

/* An ARGB8888 picture (a layer, an icon with alpha): its own alpha, then
 * with a mask, at full opacity and at half. */
static void test_argb(int dest, int w)
{
    static const lv_opa_t opas[] = { LV_OPA_COVER, LV_OPA_50 };
    for (size_t o = 0; o < sizeof opas / sizeof opas[0]; ++o)
        for (int masked = 0; masked <= 1; ++masked)
            {
                key_fill();
                for (int i = 0; i < ROWS * PITCH; ++i)
                    src32[i] = (uint32_t)(masked ? 0xFF : 0) << 24 | 0x00203040u;
                memset(mask, 0, sizeof mask);
                lv_draw_sw_blend_image_dsc_t d = { .dest_buf = dst, .dest_w = w, .dest_h = ROWS,
                                                   .dest_stride = PITCH * 4, .mask_buf = masked ? mask : NULL,
                                                   .mask_stride = PITCH, .src_buf = src32, .src_stride = PITCH * 4,
                                                   .src_color_format = LV_COLOR_FORMAT_ARGB8888, .opa = opas[o],
                                                   .blend_mode = LV_BLEND_MODE_NORMAL };
                blend_image(dest, &d);
                char what[64];
                snprintf(what, sizeof what, "an ARGB8888 picture%s%s", masked ? " through a mask" : "",
                         o ? ", half opacity" : "");
                expect(what, dest, w, 0, 1, 0);
            }
    key_fill();
    for (int i = 0; i < ROWS * PITCH; ++i) src32[i] = 0xFF203040u;
    lv_draw_sw_blend_image_dsc_t d = { .dest_buf = dst, .dest_w = w, .dest_h = ROWS, .dest_stride = PITCH * 4,
                                       .src_buf = src32, .src_stride = PITCH * 4,
                                       .src_color_format = LV_COLOR_FORMAT_ARGB8888, .opa = LV_OPA_COVER,
                                       .blend_mode = LV_BLEND_MODE_NORMAL };
    blend_image(dest, &d);
    expect("an opaque ARGB8888 picture", dest, w, 255, 0, 0xFF203040u);
}

/* The opaque formats through a mask, at full opacity and at half. */
static void test_opaque(int dest, int w)
{
    static const struct {
        lv_color_format_t cf;
        const void       *buf;
        int               bpp;
        const char       *name;
    } k_src[] = { { LV_COLOR_FORMAT_RGB565, src16, 2, "an RGB565 picture through a mask" },
                  { LV_COLOR_FORMAT_RGB888, src24, 3, "an RGB888 picture through a mask" },
                  { LV_COLOR_FORMAT_XRGB8888, src32, 4, "an XRGB8888 picture through a mask" } };
    static const lv_opa_t opas[] = { LV_OPA_COVER, LV_OPA_50 };
    for (int i = 0; i < ROWS * PITCH; ++i) {
        src16[i] = 0x0861;
        src24[3 * i] = 0x40, src24[3 * i + 1] = 0x30, src24[3 * i + 2] = 0x20;
        src32[i] = 0x00203040u;
    }
    for (size_t s = 0; s < sizeof k_src / sizeof k_src[0]; ++s)
        for (size_t o = 0; o < sizeof opas / sizeof opas[0]; ++o)
            {
                key_fill();
                memset(mask, 0, sizeof mask);
                lv_draw_sw_blend_image_dsc_t d = { .dest_buf = dst, .dest_w = w, .dest_h = ROWS,
                                                   .dest_stride = PITCH * 4, .mask_buf = mask, .mask_stride = PITCH,
                                                   .src_buf = k_src[s].buf, .src_stride = PITCH * k_src[s].bpp,
                                                   .src_color_format = k_src[s].cf, .opa = opas[o],
                                                   .blend_mode = LV_BLEND_MODE_NORMAL };
                blend_image(dest, &d);
                expect(k_src[s].name, dest, w, 0, 1, 0);
            }
}

int main(void)
{
    lv_init();
    for (int dest = DEST_XRGB; dest <= DEST_ARGB; ++dest)
        for (int w = 1; w <= WMAX && fails < 20; ++w) {
            test_fill(dest, w);
            test_argb(dest, w);
            test_opaque(dest, w);
        }
    lv_deinit();
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
