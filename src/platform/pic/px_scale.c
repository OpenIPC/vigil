/* SPDX-License-Identifier: GPL-3.0-or-later */
/* px_scale.c — see px_scale.h.
 *
 * It runs on every LVGL flush (1280x720 into 1920x1080 by default). It
 * used to work out each destination pixel's source position with a 64-bit
 * division and mix differing alphas with three more: on ARMv7 each is a
 * call to __aeabi_ldivmod, and an NT98321's main thread spent 16 to 25 %
 * of a core on the UI against 2.3 % on an NT98332. The positions now come
 * from tables made once per geometry, and the alpha mix is exact in 32
 * bits; the pixels are the same as before (tests/test_core.c compares
 * them with the old arithmetic). In ARGB1555 (display.ui_format,
 * px_scale.h) each pixel is made as it is written, two bytes instead
 * of four. */
#include <stdlib.h>
#include <string.h>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#include "px_scale.h"

/* One channel of the bilinear mix, weights in 1/256 */
static inline uint32_t mix(uint32_t a, uint32_t b, uint32_t c, uint32_t d, unsigned fx, unsigned fy, int sh)
{
    uint32_t t = ((a >> sh) & 255) * (256 - fx) + ((b >> sh) & 255) * fx;
    uint32_t u = ((c >> sh) & 255) * (256 - fx) + ((d >> sh) & 255) * fx;
    return ((t * (256 - fy) + u * fy + 32768) >> 16) << sh;
}

/* The bilinear mix of four ARGB8888 pixels. The plane's alpha is not
 * premultiplied: where the alphas differ (a tile's hole, alpha 0 and
 * black, next to the UI), each colour is weighted by its pixel's alpha too,
 * else the hole's black would darken the UI's edge over the video. The
 * weights' sum w is at most 255 x 65536 and each colour's at most
 * 255 x w + w / 2, below 2^32: 32 bits hold it exactly. */
static inline uint32_t mix_px(uint32_t a, uint32_t b, uint32_t c, uint32_t d, unsigned fx, unsigned fy)
{
    unsigned aa = a >> 24, ab = b >> 24, ac = c >> 24, ad = d >> 24;
    if (aa == ab && aa == ac && aa == ad)
        return mix(a, b, c, d, fx, fy, 24) | mix(a, b, c, d, fx, fy, 16) | mix(a, b, c, d, fx, fy, 8) |
               mix(a, b, c, d, fx, fy, 0);
    uint32_t gx = 256 - fx, gy = 256 - fy;
    uint32_t wa = aa * gx * gy, wb = ab * fx * gy, wc = ac * gx * fy, wd = ad * fx * fy, w = wa + wb + wc + wd;
    if (!w) return 0;
    uint32_t o = ((w + 32768) >> 16) << 24;
    for (int sh = 0; sh < 24; sh += 8)
        o |= ((((a >> sh) & 255) * wa + ((b >> sh) & 255) * wb + ((c >> sh) & 255) * wc +
               ((d >> sh) & 255) * wd + w / 2) / w) << sh;
    return o;
}

/* A destination pixel's centre in source pixels, in 1/256: multiplied
 * before divided, so the samples and the part redone agree to the edges. */
static struct px_tap tap_at(int d, int dn, unsigned sn)
{
    int64_t f = ((int64_t)(2 * d + 1) * sn << 8) / (2 * dn) - 128;
    if (f < 0) f = 0;
    unsigned i = (unsigned)(f >> 8), w = (unsigned)(f & 255);
    if (i >= sn - 1) i = sn - 1, w = 0;
    return (struct px_tap){ (uint16_t)i, (uint16_t)(i + 1 < sn ? i + 1 : i), (uint16_t)w };
}

static void taps(struct px_tap *t, int dn, unsigned sn)
{
    for (int d = 0; d < dn; ++d) t[d] = tap_at(d, dn, sn);
}

static void *(*g_alloc)(size_t) = malloc;

void px_scale_set_alloc_for_tests(void *(*alloc)(size_t))
{
    g_alloc = alloc ? alloc : malloc;
}

static int tables(px_scale_t *s, unsigned sw, unsigned sh, int dw, int dh)
{
    if (s->x && s->sw == sw && s->sh == sh && s->dw == dw && s->dh == dh) return 0;
    px_scale_free(s);
    s->x = g_alloc((size_t)dw * sizeof *s->x);
    s->y = g_alloc((size_t)dh * sizeof *s->y);
    if (!s->x || !s->y) {
        px_scale_free(s);
        return -1;
    }
    taps(s->x, dw, sw);
    taps(s->y, dh, sh);
    s->sw = sw, s->sh = sh, s->dw = dw, s->dh = dh;
    return 0;
}

void px_scale_free(px_scale_t *s)
{
    free(s->x);
    free(s->y);
    memset(s, 0, sizeof *s);
}

/* Forced inline: GCC at -O2 kept put_rows a call on both targets, so
 * each pixel tested the format at run time. */
#define PX_HOT static inline __attribute__((always_inline))

/* One destination pixel: the four source pixels around its centre. */
PX_HOT void put_px(uint8_t *o, int dx, unsigned dy, px_fmt_t fmt, uint32_t a, uint32_t b, uint32_t c, uint32_t d,
             unsigned wx, unsigned wy)
{
    uint32_t v = a == b && a == c && a == d ? a : mix_px(a, b, c, d, wx, wy);
    if (fmt == PX_ARGB8888) ((uint32_t *)o)[dx] = v;
    else ((uint16_t *)o)[dx] = px_1555(v, (unsigned)dx, dy);
}

/* Rows dy0..dy1, columns dx0..dx1 of the scaled picture; `fmt` a constant
 * at each call, so each format gets a loop of its own. */
PX_HOT void put_rows(const px_scale_t *s, int tab, const uint32_t *src, unsigned sw, unsigned sh,
              uint8_t *dst, size_t line, px_fmt_t fmt, int dw, int dh, int dx0, int dy0, int dx1, int dy1)
{
    for (int dy = dy0; dy <= dy1; ++dy) {
        struct px_tap ty = tab ? s->y[dy] : tap_at(dy, dh, sh);
        const uint32_t *r0 = src + (size_t)ty.i * sw, *r1 = src + (size_t)ty.j * sw;
        unsigned wy = ty.w;
        uint8_t *o = dst + (size_t)dy * line;
        if (!tab) {
            for (int dx = dx0; dx <= dx1; ++dx) {
                struct px_tap t = tap_at(dx, dw, sw);
                put_px(o, dx, (unsigned)dy, fmt, r0[t.i], r0[t.j], r1[t.i], r1[t.j], t.w, wy);
            }
            continue;
        }
        const struct px_tap *tx = &s->x[dx0];
        for (int dx = dx0; dx <= dx1; ++dx, ++tx)
            put_px(o, dx, (unsigned)dy, fmt, r0[tx->i], r0[tx->j], r1[tx->i], r1[tx->j], tx->w, wy);
    }
}

/* Row y's x0..x1 (inclusive), 1:1, as ARGB1555: px_1555 for each.
 * With NEON eight pixels at a time (NA51068 with novatek.cmake's
 * -mfpu=neon, NA51103), the same arithmetic in 16-bit lanes: the C loop
 * was about ten times a memcpy of the row, on every flush of a 1:1 UI in
 * ARGB1555. */
static void row_1555(uint16_t *o, const uint32_t *i, int x0, int x1, unsigned y)
{
    int x = x0;
#if defined(__ARM_NEON)
    /* the Bayer row's thresholds from any x: k_t[y & 3][(x & 3) + k] */
    static const uint8_t k_t[4][12] = {
        { 8, 136, 40, 168, 8, 136, 40, 168, 8, 136, 40, 168 },
        { 200, 72, 232, 104, 200, 72, 232, 104, 200, 72, 232, 104 },
        { 56, 184, 24, 152, 56, 184, 24, 152, 56, 184, 24, 152 },
        { 248, 120, 216, 88, 248, 120, 216, 88, 248, 120, 216, 88 },
    };
    /* x advances by 8, so (x & 3) stays: one threshold vector a row */
    uint16x8_t t = vmovl_u8(vld1_u8(&k_t[y & 3][x & 3]));
    uint8x8_t k31 = vdup_n_u8(31), half = vdup_n_u8(128);
    uint16x8_t one = vdupq_n_u16(1);
    for (; x + 8 <= x1 + 1; x += 8) {
        uint8x8x4_t p = vld4_u8((const uint8_t *)(i + x));      /* b, g, r, a */
#define PX_Q5V(c)                                                              \
    ({                                                                         \
        uint16x8_t s_ = vmlal_u8(t, (c), k31);                                 \
        vshrq_n_u16(vaddq_u16(vaddq_u16(s_, one), vshrq_n_u16(s_, 8)), 8);     \
    })
        uint16x8_t r = PX_Q5V(p.val[2]), g = PX_Q5V(p.val[1]), b = PX_Q5V(p.val[0]);
#undef PX_Q5V
        uint16x8_t v = vorrq_u16(vorrq_u16(vshlq_n_u16(r, 10), vshlq_n_u16(g, 5)), vorrq_u16(b, vdupq_n_u16(0x8000)));
        /* alpha below half: 0 (the video shows) */
        uint16x8_t keep = vreinterpretq_u16_s16(vmovl_s8(vreinterpret_s8_u8(vcge_u8(p.val[3], half))));
        vst1q_u16(o + x, vandq_u16(v, keep));
    }
#endif
    for (; x <= x1; ++x) o[x] = px_1555(i[x], (unsigned)x, y);
}

int px_scale_put(px_scale_t *s, const uint32_t *src, unsigned sw, unsigned sh, uint8_t *dst, size_t line,
                  px_fmt_t fmt, int dw, int dh, int x0, int y0, int x1, int y1)
{
    if (dw <= 0 || dh <= 0 || !sw || !sh) return 0;
    if ((unsigned)dw == sw && (unsigned)dh == sh) {
        for (int y = y0; y <= y1; ++y) {
            const uint32_t *i = src + (size_t)y * sw;
            if (fmt == PX_ARGB8888) {
                memcpy(dst + (size_t)y * line + (size_t)x0 * 4, i + x0, (size_t)(x1 - x0 + 1) * 4);
                continue;
            }
            row_1555((uint16_t *)(dst + (size_t)y * line), i, x0, x1, (unsigned)y);
        }
        return 0;
    }
    if (sw > 65535 || sh > 65535) return -1;
    int dx0, dy0, dx1, dy1;
    px_scale_area(sw, sh, dw, dh, x0, y0, x1, y1, &dx0, &dy0, &dx1, &dy1);
    return px_scale_rect(s, src, sw, sh, dst, line, fmt, dw, dh, dx0, dy0, dx1, dy1);
}

void px_scale_area(unsigned sw, unsigned sh, int dw, int dh, int x0, int y0, int x1, int y1, int *dx0, int *dy0,
                   int *dx1, int *dy1)
{
    *dx0 = (int)((int64_t)(x0 - 1) * dw / (int)sw) - 1, *dx1 = (int)((int64_t)(x1 + 2) * dw / (int)sw) + 1;
    *dy0 = (int)((int64_t)(y0 - 1) * dh / (int)sh) - 1, *dy1 = (int)((int64_t)(y1 + 2) * dh / (int)sh) + 1;
    if (*dx0 < 0) *dx0 = 0;
    if (*dy0 < 0) *dy0 = 0;
    if (*dx1 > dw - 1) *dx1 = dw - 1;
    if (*dy1 > dh - 1) *dy1 = dh - 1;
}

int px_scale_rect(px_scale_t *s, const uint32_t *src, unsigned sw, unsigned sh, uint8_t *dst, size_t line,
                  px_fmt_t fmt, int dw, int dh, int dx0, int dy0, int dx1, int dy1)
{
    if (dw <= 0 || dh <= 0 || !sw || !sh || dx0 > dx1 || dy0 > dy1) return 0;
    if (sw > 65535 || sh > 65535) return -1;
    /* No memory for the tables: each tap worked out where it is needed,
     * slower, but the plane gets its pixels (a full redraw has cleared it). */
    int tab = tables(s, sw, sh, dw, dh) == 0;
    if (fmt == PX_ARGB8888)
        put_rows(s, tab, src, sw, sh, dst, line, PX_ARGB8888, dw, dh, dx0, dy0, dx1, dy1);
    else
        put_rows(s, tab, src, sw, sh, dst, line, PX_ARGB1555, dw, dh, dx0, dy0, dx1, dy1);
    return 0;
}
