/* SPDX-License-Identifier: GPL-3.0-or-later */
/* lv_blend_neon64.h — LVGL's ARGB8888 fills and blends in NEON on AArch64
 * (lv_blend_neon64.c), plugged in as LVGL's custom assembly
 * (LV_DRAW_SW_ASM_CUSTOM, src/ui/lv_conf.h, cmake/lvgl.cmake).
 *
 * LVGL 9.2's NEON is AArch32 assembly only, and its C mixes a pixel at a
 * time through a call GCC does not vectorize: a full-screen blend took
 * 34 to 44 ms on the NT98332's Cortex-A53. These do eight pixels at a
 * time and give the C path's pixels exactly (the same integer rounding),
 * falling back to a pixel at a time only where both colours are partly
 * transparent (a division each). Each returns LV_RESULT_INVALID when it
 * leaves the work to LVGL's C (vg_blend_neon64_off, for the tests). */
#ifndef LV_BLEND_NEON64_H
#define LV_BLEND_NEON64_H

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

struct lv_draw_sw_blend_fill_dsc_t;
struct lv_draw_sw_blend_image_dsc_t;

/* Non-zero: every one of them declines (LVGL's C does the work). */
extern volatile int vg_blend_neon64_off;

lv_result_t vg_neon64_fill(struct lv_draw_sw_blend_fill_dsc_t *dsc);
lv_result_t vg_neon64_fill_opa(struct lv_draw_sw_blend_fill_dsc_t *dsc);
lv_result_t vg_neon64_fill_mask(struct lv_draw_sw_blend_fill_dsc_t *dsc);
lv_result_t vg_neon64_fill_mask_opa(struct lv_draw_sw_blend_fill_dsc_t *dsc);
lv_result_t vg_neon64_argb(struct lv_draw_sw_blend_image_dsc_t *dsc);
lv_result_t vg_neon64_argb_opa(struct lv_draw_sw_blend_image_dsc_t *dsc);
lv_result_t vg_neon64_argb_mask(struct lv_draw_sw_blend_image_dsc_t *dsc);
lv_result_t vg_neon64_argb_mask_opa(struct lv_draw_sw_blend_image_dsc_t *dsc);

#ifdef __cplusplus
}
#endif

#define LV_DRAW_SW_COLOR_BLEND_TO_ARGB8888(dsc)                   vg_neon64_fill(dsc)
#define LV_DRAW_SW_COLOR_BLEND_TO_ARGB8888_WITH_OPA(dsc)          vg_neon64_fill_opa(dsc)
#define LV_DRAW_SW_COLOR_BLEND_TO_ARGB8888_WITH_MASK(dsc)         vg_neon64_fill_mask(dsc)
#define LV_DRAW_SW_COLOR_BLEND_TO_ARGB8888_MIX_MASK_OPA(dsc)      vg_neon64_fill_mask_opa(dsc)
#define LV_DRAW_SW_ARGB8888_BLEND_NORMAL_TO_ARGB8888(dsc)         vg_neon64_argb(dsc)
#define LV_DRAW_SW_ARGB8888_BLEND_NORMAL_TO_ARGB8888_WITH_OPA(dsc)  vg_neon64_argb_opa(dsc)
#define LV_DRAW_SW_ARGB8888_BLEND_NORMAL_TO_ARGB8888_WITH_MASK(dsc) vg_neon64_argb_mask(dsc)
#define LV_DRAW_SW_ARGB8888_BLEND_NORMAL_TO_ARGB8888_MIX_MASK_OPA(dsc) vg_neon64_argb_mask_opa(dsc)

#endif /* LV_BLEND_NEON64_H */
