/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hi_soc.h — Hi3536DV100 for the shared HAL (common/hal_hi_mpp.c): an NVR,
 * H.264 and H.265 decoded into tiles on HDMI and VGA; no analog capture,
 * no cursor layer. */
#ifndef HI_SOC_H
#define HI_SOC_H

#define HI_SOC           "hi3536dv100"
/* The video layer's channels (VHD_MAX_CHN_NUM 16); the decoders (32) and
 * VPSS groups (32) have room for them. How many run at once is the Mode's
 * (the media memory the RAM leaves). */
#define HI_MAX_CH        16
/* VPSS's tile pictures in the common pool: three a channel. */
#define HI_TILE_BLKS     (3 * HI_MAX_CH)
/* The vdec module's own MaxPicWidth/Height (/proc/umap/vdec on a board
 * decoding an 8 MP camera with its stock firmware); the SDK header's
 * VDH_H26xD_MAX_* say 3072. */
#define HI_DEC_MAX_W     4096
#define HI_DEC_MAX_H     4096
#define HI_DEC_H265      1
/* DHD0 drives HDMI and the VGA DAC at one timing, as on Hi3521A. */
#define HI_VO_INTF       (VO_INTF_HDMI | VO_INTF_VGA)
#define HI_VB_MAX_POOLS  16
/* The Mode's rows that have run on a board (256 MiB, split 128/128). */
#define HI_MODE_VERIFIED "4xip"

/* The zero channel's VENC channels (hi_zero_mpp.c): the stream's and,
 * one after it, its JPEG encoder's; VENC_MAX_CHN_NUM is 16 here: the last two. Its codecs: those the
 * SDK's hi_defines.h has an encoder for (not run on a board). */
#define HI_ZERO_VENC     14
/* VENC_ATTR_S's JPEG member: its name differs between the SDKs. */
#define HI_VENC_JPEG_ATTR stAttrJpege
#define HI_ZERO_CODECS   ((1u << VG_CODEC_H264) | (1u << VG_CODEC_H265))

/* Degrees C from the sensor's measurement (hal_soc_temp): ipctool's line
 * for this chip. */
#define HI_TEMP_C(v)     ((v) * 180 / 256 - 40)

#endif /* HI_SOC_H */
