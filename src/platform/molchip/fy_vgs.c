/* SPDX-License-Identifier: GPL-3.0-or-later */
/* fy_vgs.c — the scaler between a decoder and VO on FY01 (fy_vgs.h). */
#include "fy_vgs.h"
#include "fy_vo.h"
#include "hi_display.h"

#include <string.h>

#include "mpi_sys.h"
#include "mpi_vgs.h"

static unsigned char g_up[VGS_MAX_CHN_NUM];         /* under the shared HAL's lock, as fy_vo.c */

/* The whole way from the decoder to the display down, in the order FY01
 * needs: a picture VGS has not scaled down goes to VO as it is, in the
 * decoder's own memory, and VDEC gives that memory back when its channel is
 * destroyed, shown or not (other decoders' data then showed as stripes in
 * the tile). So VGS stops and VO lets go of the picture first. */
static void down(int grp)
{
    if (grp < 0 || grp >= VGS_MAX_CHN_NUM || !g_up[grp]) return;
    g_up[grp] = 0;
    MPP_CHN_S vgs = { .enModId = FY_ID_VGS, .s32DevId = 0, .s32ChnId = grp };
    MPP_CHN_S vo = { .enModId = FY_ID_VOU, .s32DevId = HI_DISPLAY_VO_LAYER, .s32ChnId = grp };
    FY_MPI_SYS_UnBind(&vgs, &vo);
    FY_MPI_VGS_DestroyChn(grp);
    vg_vo_feed(HI_DISPLAY_VO_LAYER, grp, 0);
}

FY_S32 vg_vgs_create(int grp, const VPSS_GRP_ATTR_S *a)
{
    (void)a;                                        /* it has no largest picture to be told */
    FY_S32 rc = FY_MPI_VGS_CreateChn(grp);
    if (rc != FY_SUCCESS) return rc;
    /* Auto: the picture comes out at the size VO's channel shows it. */
    VGS_CHN_PARA_S p;
    memset(&p, 0, sizeof p);
    p.enChnMode = VGS_CHN_MODE_AUTO;
    p.enPixelFormat = PIXEL_FORMAT_YUV_SEMIPLANAR_420;
    p.u32Width = 640;
    p.u32Height = 360;
    if ((rc = FY_MPI_VGS_SetChnMode(grp, 0, &p)) != FY_SUCCESS) FY_MPI_VGS_DestroyChn(grp);
    else g_up[grp] = 1;
    return rc;
}

FY_S32 vg_vgs_destroy(int grp)
{
    down(grp);
    return FY_SUCCESS;
}

FY_S32 vg_vgs_crop(int grp, const VPSS_CROP_INFO_S *c)
{
    VGS_CROP_PARA_S p;
    memset(&p, 0, sizeof p);
    p.bEnable = c->bEnable;
    p.enCropCoordinate = VGS_CROP_ABS_COOR;         /* the shared HAL's, always */
    p.stCropRect = c->stCropRect;
    return FY_MPI_VGS_SetChnCrop(grp, &p);
}

static MPP_CHN_S chn(const MPP_CHN_S *c)
{
    if (c->enModId != FY_ID_VPSS) return *c;
    return (MPP_CHN_S){ .enModId = FY_ID_VGS, .s32DevId = 0, .s32ChnId = c->s32DevId };
}

FY_S32 vg_vgs_bind(const MPP_CHN_S *src, const MPP_CHN_S *dst)
{
    if (src->enModId == FY_ID_VOU && dst->enModId == FY_ID_VENC) return vg_wbc_pump_start(dst->s32ChnId);
    MPP_CHN_S s = chn(src), d = chn(dst);
    FY_S32 rc = FY_MPI_SYS_Bind(&s, &d);
    if (rc == FY_SUCCESS && src->enModId == FY_ID_VPSS && dst->enModId == FY_ID_VOU)
        vg_vo_feed(dst->s32DevId, dst->s32ChnId, 1);    /* says itself what fails; tried again as the tile is placed */
    return rc;
}

FY_S32 vg_vgs_unbind(const MPP_CHN_S *src, const MPP_CHN_S *dst)
{
    if (src->enModId == FY_ID_VOU && dst->enModId == FY_ID_VENC) return vg_wbc_pump_stop();
    /* VGS to VO goes with the group, in down(); the decoder from VGS too,
     * the first thing the shared HAL does before it destroys the decoder. */
    if (src->enModId == FY_ID_VPSS) return FY_SUCCESS;
    if (src->enModId == FY_ID_VDEC && dst->enModId == FY_ID_VPSS) {
        MPP_CHN_S d = chn(dst);
        FY_S32 rc = FY_MPI_SYS_UnBind(src, &d);
        down(dst->s32DevId);
        return rc;
    }
    MPP_CHN_S s = chn(src), d = chn(dst);
    return FY_MPI_SYS_UnBind(&s, &d);
}
