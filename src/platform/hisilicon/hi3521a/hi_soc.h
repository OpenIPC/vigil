/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hi_soc.h — Hi3521A and Hi3520DV300 (one die, Hi3521A_SDK_V1.0.5.0) for the
 * shared HAL (common/hal_hi_mpp.c): network cameras decoded (H.264 only),
 * and a DVR board's analog inputs captured, shown and encoded (hi_cap.h,
 * hi3521a_pipe.c). HDMI and VGA show the same picture. */
#ifndef HI_SOC_H
#define HI_SOC_H

#define HI_SOC           "hi3521a"
/* The HAL's tables: eight analog inputs (the Hi3521A's VI, 8x720P) and
 * eight network cameras beside them; CHANNEL_MAX is 16. The Mode decides
 * how many run (hal_caps()->max_channels, hi3521a_plan.c). */
#define HI_MAX_CH        16
/* VEDU_H264D_MAX_WIDTH/HEIGHT in the SDK's hi_defines.h; the data sheets
 * give the decoder's rate (5x1080p30 on the Hi3521A), not a largest
 * picture, and none has run here. */
#define HI_DEC_MAX_W     4096
#define HI_DEC_MAX_H     4096
#define HI_DEC_H265      0                  /* "H.264 baseline/main/high profile": no H.265 */
#define HI_VO_INTF       (VO_INTF_HDMI | VO_INTF_VGA)
/* The vendor's value (every sample): VB_CONF_S's pools are indexed past
 * the ones configured. */
#define HI_VB_MAX_POOLS  128
/* hifb's cursor layer: GRAPHICS_LAYER_HC0, /dev/fb2 (sample_hifb.c;
 * hal_ui_hifb.c is told the device by hi3521a.cmake, HI_CURSOR_FB). */
#define HI_CURSOR_LAYER  2
#define HI_CAPTURE       1

/* The zero channel's VENC channels (hi_zero_mpp.c): the stream's and,
 * one after it, its JPEG encoder's; after the inputs' (0..15) and the snapshots' JPEG (16). Its codecs: those the
 * SDK's hi_defines.h has an encoder for (not run on a board). */
#define HI_ZERO_VENC     17
/* VENC_ATTR_S's JPEG member: its name differs between the SDKs. */
#define HI_VENC_JPEG_ATTR stAttrJpeg
#define HI_ZERO_CODECS   ((1u << VG_CODEC_H264))

#endif /* HI_SOC_H */
