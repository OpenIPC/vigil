/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hi_soc.h — Hi3536CV100 for the shared HAL (common/hal_hi_mpp.c): an NVR
 * (the Hi3521DV100's die with no VI: VIU_MAX_DEV_NUM 0 in its SDK), H.264
 * and H.265 decoded into tiles on HDMI and VGA. Its MPP is
 * Hi3536C_MPP_V1.0.4.0, whose headers are Hi3521DV100_SDK_V2.0.4.0's but
 * for hi_defines.h; the SDK's libraries are uClibc-built static archives
 * (uclibc_abi.c). Built as the hi3521dv100 platform's third model
 * (HI3521DV100_MODEL=hi3536cv100, cmake/platforms/hi3521dv100.cmake). */
#ifndef HI_SOC_H
#define HI_SOC_H

#define HI_SOC           "hi3536cv100"
/* The video layer has 36 channels (VHD_MAX_CHN_NUM), the decoders 64 and
 * VPSS 256 groups: 32 channels, the board's class. How many run at once
 * is the Mode's (the media memory the RAM leaves). */
#define HI_MAX_CH        32
/* VPSS's tile pictures in the common pool: three a channel. */
#define HI_TILE_BLKS     (3 * HI_MAX_CH)
#define HI_DEC_MAX_W     4096               /* VDH_H26xD_MAX_* */
#define HI_DEC_MAX_H     4096
#define HI_DEC_H265      1
#define HI_VO_INTF       (VO_INTF_HDMI | VO_INTF_VGA)
/* The vendor's value (every sample of the family). */
#define HI_VB_MAX_POOLS  128
/* hifb's cursor layer: GRAPHICS_LAYER_HC0, /dev/fb3, as on Hi3521DV100
 * (the firmware's load_hisilicon gives it vram3 on a vigil image). */
#define HI_CURSOR_LAYER  3
/* The Mode's memory estimate (hal_hi_mpp.c): boards of this class carry
 * 512 MiB (load_hisilicon's totalmem); the common pool for 32 channels'
 * tiles is larger than Hi3536DV100's. Nothing has run on a board. */
#define HI_MODE_MEM_MB   512
#define HI_MODE_BASE_MB  64

/* The zero channel's VENC channels (hi_zero_mpp.c): the stream's and,
 * one after it, its JPEG encoder's (VENC_MAX_CHN_NUM 128). Its codecs:
 * those the SDK's hi_defines.h has an encoder for (not run on a board). */
#define HI_ZERO_VENC     32
/* VENC_ATTR_S's JPEG member: its name differs between the SDKs. */
#define HI_VENC_JPEG_ATTR stAttrJpege
#define HI_ZERO_CODECS   ((1u << VG_CODEC_H264) | (1u << VG_CODEC_H265))

/* Degrees C from the sensor's measurement (hal_soc_temp): ipctool's line
 * for this chip (not run on a board). */
#define HI_TEMP_C(v)     (((v) - 125) * 165 / 806 - 40)

#endif /* HI_SOC_H */
