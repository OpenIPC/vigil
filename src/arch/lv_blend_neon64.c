/* SPDX-License-Identifier: GPL-3.0-or-later */
/* lv_blend_neon64.c — LVGL's ARGB8888 fills and blends, eight pixels at a
 * time with AArch64 NEON (lv_blend_neon64.h).
 *
 * Each pixel is what LVGL's C (lv_color_32_32_mix) gives, bit for bit:
 *   - the source covers it (alpha >= LV_OPA_MAX) or the destination is
 *     clear there (alpha <= LV_OPA_MIN): the source, with its alpha;
 *   - the source is clear (alpha <= LV_OPA_MIN): the destination;
 *   - an opaque destination: (src * a + dst * (255 - a)) >> 8, opaque;
 *   - both partly transparent: a division per pixel, done a pixel at a
 *     time (rare on a UI: anti-aliased edges over a see-through hole).
 * The effective alpha is LVGL's too: LV_OPA_MIX2 is (a * b) >> 8,
 * LV_OPA_MIX3 (a * b * c) >> 16, never two shifts. */
#include <arm_neon.h>
#include <stdint.h>

#include "lv_blend_neon64.h"
#include "src/draw/sw/blend/lv_draw_sw_blend_private.h"

volatile int vg_blend_neon64_off;

#define OPA_MAX 253     /* LV_OPA_MAX */
#define OPA_MIN 2       /* LV_OPA_MIN */

/* One pixel as LVGL's C mixes it: fg (its alpha the effective one) over bg. */
static inline uint32_t mix1(uint32_t fg, uint32_t bg)
{
    unsigned fa = fg >> 24, ba = bg >> 24;
    if (fa >= OPA_MAX || ba <= OPA_MIN) return fg;
    if (fa <= OPA_MIN) return bg;
    unsigned ra = 255, r = fa;
    if (ba != 255) {
        ra = 255 - (((255 - fa) * (255 - ba)) >> 8);
        r = fa * 255 / ra;
    }
    uint32_t out;
    if (r >= OPA_MAX) out = fg & 0xffffffu;
    else if (r <= OPA_MIN) out = bg & 0xffffffu;
    else
        out = (((fg >> 16 & 255) * r + (bg >> 16 & 255) * (255 - r)) >> 8) << 16 |
              (((fg >> 8 & 255) * r + (bg >> 8 & 255) * (255 - r)) >> 8) << 8 |
              (((fg & 255) * r + (bg & 255) * (255 - r)) >> 8);
    return out | (uint32_t)ra << 24;
}

/* Eight pixels: fg's b, g, r and effective alpha `fa` over the eight at
 * `d`. 0 when a lane needs the division (nothing stored then). */
static inline int mix8(uint8_t *d, uint8x8_t fb, uint8x8_t fgr, uint8x8_t fr, uint8x8_t fa)
{
    uint8x8x4_t bg = vld4_u8(d);
    uint8x8_t ba = bg.val[3];
    uint8x8_t take_fg = vorr_u8(vcge_u8(fa, vdup_n_u8(OPA_MAX)), vcle_u8(ba, vdup_n_u8(OPA_MIN)));
    uint8x8_t take_bg = vbic_u8(vcle_u8(fa, vdup_n_u8(OPA_MIN)), take_fg);
    uint8x8_t opaque = vceq_u8(ba, vdup_n_u8(255));
    /* a lane that is none of these: both partly transparent */
    if (vget_lane_u64(vreinterpret_u64_u8(vbic_u8(vmvn_u8(vorr_u8(take_fg, take_bg)), opaque)), 0)) return 0;
    uint8x8_t inv = vmvn_u8(fa);                    /* 255 - fa */
    uint8x8x4_t o;
    o.val[0] = vshrn_n_u16(vmlal_u8(vmull_u8(fb, fa), bg.val[0], inv), 8);
    o.val[1] = vshrn_n_u16(vmlal_u8(vmull_u8(fgr, fa), bg.val[1], inv), 8);
    o.val[2] = vshrn_n_u16(vmlal_u8(vmull_u8(fr, fa), bg.val[2], inv), 8);
    o.val[3] = vdup_n_u8(255);
    /* the mixed lanes, then where the background stays, then the source */
    o.val[0] = vbsl_u8(take_bg, bg.val[0], o.val[0]);
    o.val[1] = vbsl_u8(take_bg, bg.val[1], o.val[1]);
    o.val[2] = vbsl_u8(take_bg, bg.val[2], o.val[2]);
    o.val[3] = vbsl_u8(take_bg, ba, o.val[3]);
    o.val[0] = vbsl_u8(take_fg, fb, o.val[0]);
    o.val[1] = vbsl_u8(take_fg, fgr, o.val[1]);
    o.val[2] = vbsl_u8(take_fg, fr, o.val[2]);
    o.val[3] = vbsl_u8(take_fg, fa, o.val[3]);
    vst4_u8(d, o);
    return 1;
}

static inline void *row(void *p, int32_t stride) { return (uint8_t *)p + stride; }

/* ---- fills ---------------------------------------------------------------------------- */

lv_result_t vg_neon64_fill(lv_draw_sw_blend_fill_dsc_t *dsc)
{
    if (vg_blend_neon64_off) return LV_RESULT_INVALID;
    uint32_t c = 0xff000000u | (uint32_t)dsc->color.red << 16 | (uint32_t)dsc->color.green << 8 | dsc->color.blue;
    uint32x4_t v = vdupq_n_u32(c);
    uint8_t *d = dsc->dest_buf;
    for (int32_t y = 0; y < dsc->dest_h; ++y, d = row(d, dsc->dest_stride)) {
        uint32_t *p = (uint32_t *)d;
        int32_t x = 0;
        for (; x + 16 <= dsc->dest_w; x += 16) {
            vst1q_u32(p + x, v);
            vst1q_u32(p + x + 4, v);
            vst1q_u32(p + x + 8, v);
            vst1q_u32(p + x + 12, v);
        }
        for (; x + 4 <= dsc->dest_w; x += 4) vst1q_u32(p + x, v);
        for (; x < dsc->dest_w; ++x) p[x] = c;
    }
    return LV_RESULT_OK;
}

/* A colour over the destination, alpha per pixel from `opa` and the mask. */
static lv_result_t fill_mix(lv_draw_sw_blend_fill_dsc_t *dsc, int use_mask, int use_opa)
{
    if (vg_blend_neon64_off) return LV_RESULT_INVALID;
    const uint8_t cb = dsc->color.blue, cg = dsc->color.green, cr = dsc->color.red, opa = dsc->opa;
    const uint32_t c = (uint32_t)cr << 16 | (uint32_t)cg << 8 | cb;
    uint8x8_t vb = vdup_n_u8(cb), vg = vdup_n_u8(cg), vr = vdup_n_u8(cr), vo = vdup_n_u8(opa);
    uint8_t *d = dsc->dest_buf;
    const uint8_t *m = dsc->mask_buf;
    for (int32_t y = 0; y < dsc->dest_h; ++y, d = row(d, dsc->dest_stride)) {
        uint32_t *p = (uint32_t *)d;
        int32_t x = 0;
        for (; x + 8 <= dsc->dest_w; x += 8) {
            uint8x8_t fa = vo;
            if (use_mask) {
                fa = vld1_u8(m + x);
                if (use_opa) fa = vshrn_n_u16(vmull_u8(fa, vo), 8);
            }
            if (!mix8((uint8_t *)(p + x), vb, vg, vr, fa))
                for (int k = 0; k < 8; ++k) {
                    unsigned a = use_mask ? (use_opa ? (unsigned)m[x + k] * opa >> 8 : m[x + k]) : opa;
                    p[x + k] = mix1(c | (uint32_t)a << 24, p[x + k]);
                }
        }
        for (; x < dsc->dest_w; ++x) {
            unsigned a = use_mask ? (use_opa ? (unsigned)m[x] * opa >> 8 : m[x]) : opa;
            p[x] = mix1(c | (uint32_t)a << 24, p[x]);
        }
        if (use_mask) m += dsc->mask_stride;
    }
    return LV_RESULT_OK;
}

lv_result_t vg_neon64_fill_opa(lv_draw_sw_blend_fill_dsc_t *dsc) { return fill_mix(dsc, 0, 1); }
lv_result_t vg_neon64_fill_mask(lv_draw_sw_blend_fill_dsc_t *dsc) { return fill_mix(dsc, 1, 0); }
lv_result_t vg_neon64_fill_mask_opa(lv_draw_sw_blend_fill_dsc_t *dsc) { return fill_mix(dsc, 1, 1); }

/* ---- an ARGB8888 picture over the destination -------------------------------------------- */

static inline unsigned eff1(unsigned a, unsigned opa, unsigned mk, int use_mask, int use_opa)
{
    if (use_mask && use_opa) return a * opa * mk >> 16;
    if (use_mask) return a * mk >> 8;
    if (use_opa) return a * opa >> 8;
    return a;
}

static lv_result_t argb_mix(lv_draw_sw_blend_image_dsc_t *dsc, int use_mask, int use_opa)
{
    if (vg_blend_neon64_off) return LV_RESULT_INVALID;
    const unsigned opa = dsc->opa;
    uint8x8_t vo = vdup_n_u8((uint8_t)opa);
    uint8_t *d = dsc->dest_buf;
    const uint8_t *s = dsc->src_buf, *m = dsc->mask_buf;
    for (int32_t y = 0; y < dsc->dest_h; ++y, d = row(d, dsc->dest_stride), s += dsc->src_stride) {
        uint32_t *p = (uint32_t *)d;
        const uint32_t *q = (const uint32_t *)s;
        int32_t x = 0;
        for (; x + 8 <= dsc->dest_w; x += 8) {
            uint8x8x4_t f = vld4_u8((const uint8_t *)(q + x));
            uint8x8_t fa = f.val[3];
            if (use_mask && use_opa) {
                uint16x8_t ao = vmull_u8(fa, vo);
                uint16x8_t mk = vmovl_u8(vld1_u8(m + x));
                uint32x4_t lo = vmull_u16(vget_low_u16(ao), vget_low_u16(mk));
                uint32x4_t hi = vmull_u16(vget_high_u16(ao), vget_high_u16(mk));
                fa = vmovn_u16(vcombine_u16(vshrn_n_u32(lo, 16), vshrn_n_u32(hi, 16)));
            } else if (use_mask) {
                fa = vshrn_n_u16(vmull_u8(fa, vld1_u8(m + x)), 8);
            } else if (use_opa) {
                fa = vshrn_n_u16(vmull_u8(fa, vo), 8);
            }
            if (!mix8((uint8_t *)(p + x), f.val[0], f.val[1], f.val[2], fa))
                for (int k = 0; k < 8; ++k) {
                    uint32_t c = q[x + k];
                    unsigned a = eff1(c >> 24, opa, use_mask ? m[x + k] : 0, use_mask, use_opa);
                    p[x + k] = mix1((c & 0xffffffu) | (uint32_t)a << 24, p[x + k]);
                }
        }
        for (; x < dsc->dest_w; ++x) {
            uint32_t c = q[x];
            unsigned a = eff1(c >> 24, opa, use_mask ? m[x] : 0, use_mask, use_opa);
            p[x] = mix1((c & 0xffffffu) | (uint32_t)a << 24, p[x]);
        }
        if (use_mask) m += dsc->mask_stride;
    }
    return LV_RESULT_OK;
}

lv_result_t vg_neon64_argb(lv_draw_sw_blend_image_dsc_t *dsc) { return argb_mix(dsc, 0, 0); }
lv_result_t vg_neon64_argb_opa(lv_draw_sw_blend_image_dsc_t *dsc) { return argb_mix(dsc, 0, 1); }
lv_result_t vg_neon64_argb_mask(lv_draw_sw_blend_image_dsc_t *dsc) { return argb_mix(dsc, 1, 0); }
lv_result_t vg_neon64_argb_mask_opa(lv_draw_sw_blend_image_dsc_t *dsc) { return argb_mix(dsc, 1, 1); }
