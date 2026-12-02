/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hi_soc.h — Hi3521DV100 and Hi3520DV400 (one die, Hi3521DV100_SDK_V2.0.4.0)
 * for the shared HAL (common/hal_hi_mpp.c): network cameras decoded (H.264
 * and H.265), and a DVR board's analog inputs captured, shown and encoded
 * (hi_cap.h, hi3521dv100_pipe.c). HDMI and VGA show the same picture. The
 * SDK's MPP headers are hi3536dv100's but for hi_defines.h. */
#ifndef HI_SOC_H
#define HI_SOC_H

#define HI_SOC           "hi3521dv100"
/* The HAL's tables: eight analog inputs and eight network cameras beside
 * them; CHANNEL_MAX is 16. The Mode decides how many run
 * (hal_caps()->max_channels, hi3521dv100_plan.c). */
#define HI_MAX_CH        16
/* VDH_H264D/H265D_MAX_WIDTH/HEIGHT in the SDK's hi_defines.h; none has run. */
#define HI_DEC_MAX_W     4096
#define HI_DEC_MAX_H     4096
#define HI_DEC_H265      1
#define HI_VO_INTF       (VO_INTF_HDMI | VO_INTF_VGA)
/* The vendor's value (every sample). */
#define HI_VB_MAX_POOLS  128
/* hifb's cursor layer: GRAPHICS_LAYER_HC0 is 3 on this SDK, /dev/fb3
 * (sample_hifb.c), bound to the HD device before it starts; hifb needs
 * video memory for it (vram3_size, the firmware's load_hisilicon on a
 * vigil image). */
#define HI_CURSOR_LAYER  3
#define HI_CAPTURE       1

/* The zero channel's VENC channels (hi_zero_mpp.c): the stream's and,
 * one after it, its JPEG encoder's; after the inputs' (0..15) and the snapshots' JPEG (16). Its codecs: those the
 * SDK's hi_defines.h has an encoder for (not run on a board). */
#define HI_ZERO_VENC     17
/* VENC_ATTR_S's JPEG member: its name differs between the SDKs. */
#define HI_VENC_JPEG_ATTR stAttrJpege
#define HI_ZERO_CODECS   ((1u << VG_CODEC_H264) | (1u << VG_CODEC_H265))

#endif /* HI_SOC_H */
