/* SPDX-License-Identifier: GPL-3.0-or-later */
/* fy_vo.h — a VO channel's place on FY01 (fy_vo.c): its VO refuses to move
 * a channel that is on (HiSilicon's takes it), so it goes off for that.
 * A channel without a scaler bound is off too (fy_vo.c says why).
 * And the pictures the CPU borrows: both planes of FY01's have the line
 * length of the first, the second's field is whatever was there. */
#pragma once
#include "fy_comm_vdec.h"
#include "fy_comm_vo.h"

FY_S32 vg_vo_enable_chn(VO_LAYER layer, VO_CHN chn);
FY_S32 vg_vo_disable_chn(VO_LAYER layer, VO_CHN chn);
FY_S32 vg_vo_set_chn(VO_LAYER layer, VO_CHN chn, const VO_CHN_ATTR_S *a);
/* A scaler is bound to the channel, or gone: without one the channel is off
 * and holds no picture. */
FY_S32 vg_vo_feed(VO_LAYER layer, VO_CHN chn, int fed);
FY_S32 vg_vo_hide_chn(VO_LAYER layer, VO_CHN chn);
FY_S32 vg_vo_show_chn(VO_LAYER layer, VO_CHN chn);
FY_S32 vg_vo_get_frame(VO_LAYER layer, VO_CHN chn, VIDEO_FRAME_INFO_S *f, FY_S32 ms);
/* The decoder's picture as linear 4:2:0, a copy (fy_still.c). */
FY_S32 vg_vdec_get_image(VDEC_CHN chn, VIDEO_FRAME_INFO_S *f, FY_S32 ms);
FY_S32 vg_vdec_release_image(VDEC_CHN chn, const VIDEO_FRAME_INFO_S *f);

#define HI_MPI_VO_EnableChn  vg_vo_enable_chn
#define HI_MPI_VO_DisableChn vg_vo_disable_chn
#define HI_MPI_VO_HideChn    vg_vo_hide_chn
#define HI_MPI_VO_ShowChn    vg_vo_show_chn
#define HI_MPI_VO_SetChnAttr vg_vo_set_chn
#define HI_MPI_VO_GetChnFrame vg_vo_get_frame
#define HI_MPI_VDEC_GetImage  vg_vdec_get_image
#define HI_MPI_VDEC_ReleaseImage vg_vdec_release_image
