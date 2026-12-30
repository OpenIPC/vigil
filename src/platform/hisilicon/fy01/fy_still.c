/* SPDX-License-Identifier: GPL-3.0-or-later */
/* fy_still.c — a decoder's picture for the CPU on FY01 (fy_vo.h). VDEC's
 * H.264 and H.265 pictures are always in its compressed layout (CF10: the
 * SDK's VDEC_CHN_PARAM_S names no other), so VGS makes a linear copy of the
 * one asked for, in a pool of one block that lives until it is given back.
 * One at a time: the shared HAL's lock for stills. */
#include "fy_vo.h"

#include <string.h>

#include "mpi_vb.h"
#include "mpi_vdec.h"
#include "mpi_vgs.h"

static struct {
    VB_POOL pool;
    VB_BLK  blk;
    int     up;
} g;

static void copy_free(void)
{
    if (!g.up) return;
    FY_MPI_VB_ReleaseBlock(g.blk);
    FY_MPI_VB_DestroyPool(g.pool);
    g.up = 0;
}

static FY_S32 linear(VIDEO_FRAME_INFO_S *in, VIDEO_FRAME_INFO_S *out)
{
    /* What is shown of the picture: the rest is an H.264 one's padding. VGS
     * wants to copy all of it. */
    VIDEO_FRAME_S *i = &in->stVFrame;
    int left = i->s16OffsetLeft & ~1, top = i->s16OffsetTop & ~1;
    int sw = (int)i->u32Width - left - i->s16OffsetRight, sh = (int)i->u32Height - top - i->s16OffsetBottom;
    if (left < 0 || top < 0 || sw < 2 || sh < 2 || left + sw > (int)i->u32Width || top + sh > (int)i->u32Height) {
        left = top = 0;
        sw = (int)i->u32Width;
        sh = (int)i->u32Height;
    }
    i->s16OffsetTop = i->s16OffsetBottom = i->s16OffsetLeft = i->s16OffsetRight = 0;
    unsigned w = in->stVFrame.u32Width, h = in->stVFrame.u32Height, stride = (w + 15) & ~15u;
    unsigned luma = stride * ((h + 1) & ~1u);
    copy_free();
    g.pool = FY_MPI_VB_CreatePool(luma * 3 / 2, 1, NULL);
    if (g.pool == (VB_POOL)VB_INVALID_POOLID) return FY_FAILURE;
    g.blk = FY_MPI_VB_GetBlock(g.pool, luma * 3 / 2, NULL);
    if (g.blk == (VB_BLK)VB_INVALID_HANDLE) {
        FY_MPI_VB_DestroyPool(g.pool);
        return FY_FAILURE;
    }
    g.up = 1;
    *out = *in;
    out->u32PoolId = g.pool;
    VIDEO_FRAME_S *v = &out->stVFrame;
    v->enCompressMode = COMPRESS_MODE_NONE;
    v->enPixelFormat = PIXEL_FORMAT_YUV_SEMIPLANAR_420;
    v->u32PhyAddr[0] = FY_MPI_VB_Handle2PhysAddr(g.blk);
    v->u32PhyAddr[1] = v->u32PhyAddr[0] + luma;
    v->u32Stride[0] = v->u32Stride[1] = stride;
    memset(v->pVirAddr, 0, sizeof v->pVirAddr);

    VGS_HANDLE job;
    FY_S32 rc = FY_MPI_VGS_BeginJob(&job);
    if (rc == FY_SUCCESS) {
        rc = FY_MPI_VGS_AddDeCompressTask(job, &in->stVFrame, v);
        if (rc != FY_SUCCESS) FY_MPI_VGS_CancelJob(job);
        else rc = FY_MPI_VGS_EndJob(job);           /* returns with the copy made */
    }
    if (rc != FY_SUCCESS) {
        copy_free();
        return rc;
    }
    v->u32Width = (FY_U32)sw & ~1u;
    v->u32Height = (FY_U32)sh & ~1u;
    v->u32PhyAddr[0] += (FY_U32)top * stride + (FY_U32)left;
    v->u32PhyAddr[1] += (FY_U32)top / 2 * stride + (FY_U32)left;
    return FY_SUCCESS;
}

FY_S32 vg_vdec_get_image(VDEC_CHN chn, VIDEO_FRAME_INFO_S *f, FY_S32 ms)
{
    VIDEO_FRAME_INFO_S in;
    FY_S32 rc = FY_MPI_VDEC_GetImage(chn, &in, ms);
    if (rc != FY_SUCCESS) return rc;
    rc = linear(&in, f);
    FY_MPI_VDEC_ReleaseImage(chn, &in);
    return rc;
}

FY_S32 vg_vdec_release_image(VDEC_CHN chn, const VIDEO_FRAME_INFO_S *f)
{
    (void)chn;
    (void)f;
    copy_free();
    return FY_SUCCESS;
}
