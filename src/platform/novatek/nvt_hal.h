/* SPDX-License-Identifier: GPL-3.0-or-later */
/* nvt_hal.h — what the Novatek HAL's parts share. */
#ifndef NVT_HAL_H
#define NVT_HAL_H

#include "vg_types.h"

/* The GUI plane's bits a pixel: 16, ARGB1555 (1-bit alpha), or 32,
 * ARGB8888. 16 halves what LCD310 reads for the plane (~500 MB/s at
 * 1080p60 in ARGB8888, the display's largest DDR user) and its memory;
 * LVGL draws ARGB8888 either way (hal_ui_nvtfb.c). 32 kept for a build
 * that needs smooth alpha over the video: -DNVT_UI_BPP=32. */
#ifndef NVT_UI_BPP
#define NVT_UI_BPP 16
#endif
#if NVT_UI_BPP != 16 && NVT_UI_BPP != 32
#error "NVT_UI_BPP is 16 or 32"
#endif

/* The display planes' size (hal_init): the screen's, the UI plane's too. */
unsigned nvt_plane_w(void);
unsigned nvt_plane_h(void);
/* LCD310's hardware cursor shows on this family (0: the pointer is drawn
 * with the UI, hal_ui_nvtfb.c) */
int nvt_hw_cursor(void);
/* UI point x,y on the screen: where the margins put the UI plane (the
 * hardware cursor's place, which the display does not scale). */
void nvt_ui_point(int x, int y, int *sx, int *sy);
/* The hardware cursor placed again after the margins moved the UI plane
 * (hal_ui_nvtfb.c; nothing when there is none). */
void nvt_cursor_remap(void);
/* Where the UI (uw x uh) goes in the UI plane: the margins' inner
 * rectangle, or the whole screen (hal_ui_nvtfb.c scales it there). */
void nvt_ui_place(vg_rect_t *r, unsigned *uw, unsigned *uh);
/* The UI drawn again into its place after the margins moved it
 * (hal_ui_nvtfb.c; nothing before the UI is up). */
void nvt_ui_redraw(void);
/* Old windows of moved tiles painted black when due (from the UI's flushes). */
/* HDAL user-pool room the recorder's detection needs (nvt_detect.c), KiB:
 * 0 without the engine's device or the model. Asked before HDAL is up. */
/* Decoder paths the display uses (0 .. nvt_display_paths() - 1): the
 * detection decoders take the ones after them. */
int nvt_display_paths(void);
unsigned nvt_det_reserve_kb(void);
/* The least of it detection is offered with (KiB, 0 as above): pools_init
 * sets aside what is left between the two when the whole does not fit. */
unsigned nvt_det_min_kb(void);
/* The TV output (nvt_tv.c): the HDAL user-pool memory it wants set aside
 * (0: no LCD210 here), whether pools_init could, and whether it is there
 * to use; its memory and LCD210 let go at the end. */
unsigned nvt_tv_reserve_kb(void);
void     nvt_tv_reserved(int ok);
int      nvt_tv_available(void);
void     nvt_tv_shutdown(void);
/* pools_init: the room set aside, KiB (detection is offered from
 * nvt_det_min_kb; its channels are opened while they fit in it). */
void nvt_det_reserved(unsigned kb);
/* hal_shutdown, before HDAL goes: detection's thread, decoders and memory. */
void nvt_det_shutdown(void);
void nvt_stale_sweep(void);
/* hd_videoenc_init / _uninit counted over its users (the zero channel's
 * stream and JPEG, the analog inputs' encoders): 0, or -1. */
int  nvt_venc_get(void);
void nvt_venc_put(void);

#endif /* NVT_HAL_H */
