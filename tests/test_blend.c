/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_blend.c — LVGL's ARGB8888 fills and blends with vigil's NEON ones
 * (src/arch/lv_blend_neon64.c, AArch64) against LVGL's own C: the same
 * pixels for every path (colour, opacity, mask, both; a picture over the
 * screen, the same four), on random pictures and on the corner cases (a
 * clear, an opaque, a partly clear destination). Where the NEON ones are
 * not built (any other target) the C is compared with itself.
 *
 *   test_blend          the checks
 *   test_blend bench    full-screen (1280x720) timings, C and NEON
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "lvgl.h"
#include "src/draw/sw/blend/lv_draw_sw_blend_private.h"
#include "src/draw/sw/blend/lv_draw_sw_blend_to_argb8888.h"
#ifdef VG_LV_BLEND_NEON64
#include "lv_blend_neon64.h"
#define SET_NEON(on) (vg_blend_neon64_off = !(on))
#define HAVE_NEON 1
#else
#define SET_NEON(on) ((void)(on))
#define HAVE_NEON 0
#endif

static int g_fail, g_checks;
#define CHECK(c, ...)                                     \
    do {                                                  \
        ++g_checks;                                       \
        if (!(c)) {                                       \
            ++g_fail;                                     \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);   \
            printf(__VA_ARGS__);                          \
            printf("\n");                                 \
        }                                                 \
    } while (0)

static uint32_t g_seed = 12345;
static uint32_t rnd(void)
{
    g_seed = g_seed * 1664525u + 1013904223u;
    return g_seed >> 8;
}

/* An alpha that hits LVGL's thresholds often: 0..3, 252..255, else any. */
static uint8_t alpha(void)
{
    static const uint8_t edge[] = { 0, 1, 2, 3, 252, 253, 254, 255 };
    uint32_t r = rnd();
    return r % 3 == 0 ? edge[(r >> 4) % 8] : (uint8_t)(r >> 12);
}

/* dst kind: 0 random alphas, 1 opaque, 2 clear, 3 a mix of all */
static void fill_px(uint32_t *p, size_t n, int kind)
{
    for (size_t i = 0; i < n; ++i) {
        uint32_t a = kind == 1 ? 255 : kind == 2 ? 0 : kind == 3 ? (rnd() % 3 ? (rnd() & 1) * 255u : alpha()) : alpha();
        p[i] = a << 24 | (rnd() & 0xffffffu);
    }
}

enum { W = 61, H = 7, STRIDE = 70 * 4 };    /* odd sizes: the 8-pixel loops' tails */

static int run_fill(int mask, uint8_t opa, int dkind)
{
    static uint32_t a[H * STRIDE / 4], b[H * STRIDE / 4];
    static uint8_t m[H * 64];
    fill_px(a, sizeof a / 4, dkind);
    memcpy(b, a, sizeof a);
    for (size_t i = 0; i < sizeof m; ++i) m[i] = alpha();
    lv_draw_sw_blend_fill_dsc_t d = { 0 };
    d.dest_w = W;
    d.dest_h = H;
    d.dest_stride = STRIDE;
    d.mask_buf = mask ? m : NULL;
    d.mask_stride = 64;
    d.color = lv_color_make((uint8_t)rnd(), (uint8_t)rnd(), (uint8_t)rnd());
    d.opa = opa;
    d.dest_buf = a;
    SET_NEON(0);
    lv_draw_sw_blend_color_to_argb8888(&d);
    d.dest_buf = b;
    SET_NEON(1);
    lv_draw_sw_blend_color_to_argb8888(&d);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < STRIDE / 4; ++x) {
            size_t i = (size_t)y * STRIDE / 4 + (size_t)x;
            if (a[i] != b[i]) {
                printf("fill mask %d opa %u dst %d: (%d,%d) C %08x NEON %08x\n", mask, opa, dkind, x, y, a[i], b[i]);
                return -1;
            }
        }
    return 0;
}

static int run_image(int mask, uint8_t opa, int dkind, int skind)
{
    static uint32_t a[H * STRIDE / 4], b[H * STRIDE / 4], s[H * STRIDE / 4];
    static uint8_t m[H * 64];
    fill_px(a, sizeof a / 4, dkind);
    memcpy(b, a, sizeof a);
    fill_px(s, sizeof s / 4, skind);
    for (size_t i = 0; i < sizeof m; ++i) m[i] = alpha();
    lv_draw_sw_blend_image_dsc_t d = { 0 };
    d.dest_w = W;
    d.dest_h = H;
    d.dest_stride = STRIDE;
    d.mask_buf = mask ? m : NULL;
    d.mask_stride = 64;
    d.src_buf = s;
    d.src_stride = STRIDE;
    d.src_color_format = LV_COLOR_FORMAT_ARGB8888;
    d.opa = opa;
    d.blend_mode = LV_BLEND_MODE_NORMAL;
    d.dest_buf = a;
    SET_NEON(0);
    lv_draw_sw_blend_image_to_argb8888(&d);
    d.dest_buf = b;
    SET_NEON(1);
    lv_draw_sw_blend_image_to_argb8888(&d);
    for (size_t i = 0; i < sizeof a / 4; ++i)
        if (a[i] != b[i]) {
            printf("image mask %d opa %u dst %d src %d: px %zu C %08x NEON %08x (src %08x)\n", mask, opa, dkind, skind,
                   i, a[i], b[i], s[i]);
            return -1;
        }
    return 0;
}

static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

/* Full screen, a few kinds of picture as the UI has them. */
static void bench(void)
{
    enum { BW = 1280, BH = 720, N = 10 };
    uint32_t *dst = malloc((size_t)BW * BH * 4), *src = malloc((size_t)BW * BH * 4);
    uint8_t *m = malloc((size_t)BW * BH);
    if (!dst || !src || !m) return;
    for (size_t i = 0; i < (size_t)BW * BH; ++i) {
        src[i] = (i % 7 ? 0xff000000u : 0x80000000u) | (rnd() & 0xffffffu);
        m[i] = (uint8_t)(i % 5 ? 255 : rnd());
    }
    static const char *const names[] = { "fill", "fill opa", "fill mask", "fill mask+opa",
                                          "image", "image opa", "image mask", "image mask+opa" };
    for (int dk = 0; dk < 2; ++dk) {
        printf("destination %s:\n", dk ? "opaque" : "clear (a see-through UI plane)");
        for (int t = 0; t < 8; ++t) {
            double ms[2];
            for (int neon = 0; neon < 1 + HAVE_NEON; ++neon) {
                SET_NEON(neon);
                double best = 1e9;
                for (int r = 0; r < N; ++r) {
                    for (size_t i = 0; i < (size_t)BW * BH; ++i) dst[i] = dk ? 0xff204060u : 0;
                    double t0 = now_ms();
                    if (t < 4) {
                        lv_draw_sw_blend_fill_dsc_t d = { 0 };
                        d.dest_buf = dst, d.dest_w = BW, d.dest_h = BH, d.dest_stride = BW * 4;
                        d.mask_buf = t & 2 ? m : NULL, d.mask_stride = BW;
                        d.color = lv_color_make(10, 200, 30);
                        d.opa = t & 1 ? 128 : 255;
                        lv_draw_sw_blend_color_to_argb8888(&d);
                    } else {
                        lv_draw_sw_blend_image_dsc_t d = { 0 };
                        d.dest_buf = dst, d.dest_w = BW, d.dest_h = BH, d.dest_stride = BW * 4;
                        d.mask_buf = t & 2 ? m : NULL, d.mask_stride = BW;
                        d.src_buf = src, d.src_stride = BW * 4, d.src_color_format = LV_COLOR_FORMAT_ARGB8888;
                        d.opa = t & 1 ? 128 : 255;
                        d.blend_mode = LV_BLEND_MODE_NORMAL;
                        lv_draw_sw_blend_image_to_argb8888(&d);
                    }
                    double e = now_ms() - t0;
                    if (e < best) best = e;
                }
                ms[neon] = best;
            }
            if (HAVE_NEON) printf("  %-15s C %6.2f ms  NEON %6.2f ms  x%.1f\n", names[t], ms[0], ms[1], ms[0] / ms[1]);
            else printf("  %-15s C %6.2f ms\n", names[t], ms[0]);
        }
    }
    free(dst);
    free(src);
    free(m);
}

int main(int argc, char **argv)
{
    lv_init();
    if (argc > 1 && !strcmp(argv[1], "bench")) {
        bench();
        return 0;
    }
    static const uint8_t opas[] = { 0, 1, 2, 3, 100, 128, 252 };
    for (int it = 0; it < 40; ++it)
        for (int dk = 0; dk < 4; ++dk) {
            CHECK(run_fill(0, 255, dk) == 0, "fill, dst %d", dk);
            CHECK(run_fill(1, 255, dk) == 0, "fill with a mask, dst %d", dk);
            for (size_t o = 0; o < sizeof opas; ++o) {
                CHECK(run_fill(0, opas[o], dk) == 0, "fill at opa %u, dst %d", opas[o], dk);
                CHECK(run_fill(1, opas[o], dk) == 0, "fill with a mask at opa %u, dst %d", opas[o], dk);
            }
            for (int sk = 0; sk < 4; ++sk) {
                CHECK(run_image(0, 255, dk, sk) == 0, "image, dst %d src %d", dk, sk);
                CHECK(run_image(1, 255, dk, sk) == 0, "image with a mask, dst %d src %d", dk, sk);
                for (size_t o = 0; o < sizeof opas; ++o) {
                    CHECK(run_image(0, opas[o], dk, sk) == 0, "image at opa %u", opas[o]);
                    CHECK(run_image(1, opas[o], dk, sk) == 0, "image with a mask at opa %u", opas[o]);
                }
            }
        }
    printf("%d checks, %d failed%s\n", g_checks, g_fail, HAVE_NEON ? " (NEON against C)" : " (C only here)");
    return g_fail ? 1 : 0;
}
