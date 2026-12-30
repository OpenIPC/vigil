/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hi_soc.h — Molchip's FY01 (MC6830 NVR, MC6630 DVR) for the shared HAL
 * (common/hal_hi_mpp.c), whose API its SDK follows (include/fy_names.h):
 * network cameras decoded into tiles on HDMI and VGA. The MC6630's analog
 * inputs are not driven. */
#ifndef HI_SOC_H
#define HI_SOC_H

#define HI_SOC           "fy01"
/* The decoders (VDEC_MAX_CHN_NUM 32) and the video layer (36) have room
 * for them. */
#define HI_MAX_CH        16
/* The common pool stays empty: VGS draws the tiles into VO's own pictures
 * (/proc/umap/vb: 48 of 48 free with tiles running). VB wants one. */
#define HI_TILE_BLKS     1
/* Beside the decoders, with 16 tiles at 1080p: 43 MB (the UI's layer 17,
 * VO's pictures 9, the decoder's firmware 9, VIU 6, VPPU 2), and 10 for
 * the Console's encoders (/proc/media-mem, in an emulated MC6830). */
#define HI_MODE_BASE_MB  53
#define HI_MODE_MEM_MB   512                /* where the boot environment has no totalmem */
#define HI_DEC_MAX_W     4096
#define HI_DEC_MAX_H     2304
#define HI_DEC_H265      1
/* VDEC gives an H.264 picture with its padding, 640x368 for a 640x360 one,
 * and VGS scales all of it. */
#define HI_DEC_PADS      1
#define HI_VO_INTF       (VO_INTF_HDMI | VO_INTF_VGA)
#define HI_VB_MAX_POOLS  VB_MAX_COMM_POOLS

/* The zero channel's VENC channels: the last two of 32. */
#define HI_ZERO_VENC     30
#define HI_ZERO_JPEG     VENC_MAX_CHN_NUM   /* JPEG channels come after the video ones (32 to 63) */
#define HI_VENC_JPEG_ATTR stAttrJpeg
#define HI_ZERO_CODECS   ((1u << VG_CODEC_H264) | (1u << VG_CODEC_H265))

#endif /* HI_SOC_H */
