/* SPDX-License-Identifier: GPL-3.0-or-later */
/* fy_vo.c — moving VO channels, borrowing pictures on FY01 (fy_vo.h). The callers hold the
 * shared HAL's lock, and it has one video layer. */
#include "fy_vo.h"

#include <stdio.h>

#include "mpi_vo.h"

/* A channel is on while the shared HAL wants it and a scaler feeds it: one
 * without pictures shows nothing anyway, but holds a part of the layer's
 * one block of memory, by its size, that the tiles of a new layout need. */
static unsigned char g_want[VO_MAX_CHN_NUM], g_fed[VO_MAX_CHN_NUM], g_hid[VO_MAX_CHN_NUM];
static unsigned char g_on[VO_MAX_CHN_NUM];          /* as VO does not tell */
static VO_CHN_ATTR_S g_attr[VO_MAX_CHN_NUM];        /* VO forgets its place as it goes off */

static int known(VO_CHN chn) { return chn >= 0 && chn < VO_MAX_CHN_NUM; }

/* VO cuts every channel's pictures out of one block of the layer's size,
 * first fit by the channel's own size, and a channel that finds no room
 * comes on all the same, black for good and without an error. The tiles of
 * a new layout come one by one, among those of the old one's sizes, so the
 * free room ends up in pieces: kept here as VO has it, to know when. */
static struct { unsigned at, len; } g_room[VO_MAX_CHN_NUM];     /* len 0: none */

static unsigned room_len(const RECT_S *r)
{
    unsigned w = (r->u32Width + 7) & ~7u, h = (r->u32Height + 1) & ~1u;
    return (w * h * 3 / 2 + 63) & ~63u;
}

static unsigned room_all(VO_LAYER layer)
{
    VO_VIDEO_LAYER_ATTR_S a;
    if (FY_MPI_VO_GetVideoLayerAttr(layer, &a) != FY_SUCCESS) return ~0u;
    return ((a.stImageSize.u32Width + 31) & ~7u) * ((a.stImageSize.u32Height + 7) & ~1u) * 3 / 2 + 0x4000;
}

static int room_take(VO_CHN chn, unsigned all)
{
    unsigned at = 0, len = room_len(&g_attr[chn].stRect);
    for (int moved = 1; moved;) {
        moved = 0;
        for (int i = 0; i < VO_MAX_CHN_NUM; ++i) {
            if (i == chn || !g_room[i].len || at >= g_room[i].at + g_room[i].len || g_room[i].at >= at + len) continue;
            at = g_room[i].at + g_room[i].len;
            moved = 1;
        }
    }
    if (at + len > all) return 0;
    g_room[chn].at = at;
    g_room[chn].len = len;
    return 1;
}

static FY_S32 chn_off(VO_LAYER layer, VO_CHN chn)
{
    g_on[chn] = 0;
    g_room[chn].len = 0;
    return FY_MPI_VO_DisableChn(layer, chn);
}

static FY_S32 chn_on(VO_LAYER layer, VO_CHN chn)
{
    FY_S32 rc = FY_MPI_VO_SetChnAttr(layer, chn, &g_attr[chn]);
    if (rc == FY_SUCCESS) rc = FY_MPI_VO_EnableChn(layer, chn);
    if (rc != FY_SUCCESS) {
        g_room[chn].len = 0;
        return rc;
    }
    g_on[chn] = 1;
    if (g_hid[chn]) FY_MPI_VO_HideChn(layer, chn);  /* it comes on shown */
    return FY_SUCCESS;
}

/* Room for chn: the others off and on again one after another, without the
 * holes between them. They are black until their next picture. */
static void room_pack(VO_LAYER layer, VO_CHN chn, unsigned all)
{
    unsigned char was[VO_MAX_CHN_NUM];
    for (int i = 0; i < VO_MAX_CHN_NUM; ++i)
        if ((was[i] = g_on[i])) chn_off(layer, i);
    for (int i = 0; i < VO_MAX_CHN_NUM; ++i) {
        if (!was[i]) continue;
        room_take(i, all);
        FY_S32 rc = chn_on(layer, i);
        if (rc != FY_SUCCESS) fprintf(stderr, "fy01: VO channel %d on again 0x%x\n", i, rc);
    }
    if (!room_take(chn, all)) fprintf(stderr, "fy01: VO channel %d: no room for its pictures\n", chn);
}

static FY_S32 sync_chn(VO_LAYER layer, VO_CHN chn)
{
    int on = g_want[chn] && g_fed[chn];
    if (on == g_on[chn]) return FY_SUCCESS;
    if (on) {
        unsigned all = room_all(layer);
        if (!room_take(chn, all)) room_pack(layer, chn, all);
    }
    FY_S32 rc = on ? chn_on(layer, chn) : chn_off(layer, chn);
    if (rc != FY_SUCCESS) fprintf(stderr, "fy01: VO channel %d %s 0x%x\n", chn, on ? "on" : "off", rc);
    return rc;
}

FY_S32 vg_vo_enable_chn(VO_LAYER layer, VO_CHN chn)
{
    if (!known(chn)) return FY_MPI_VO_EnableChn(layer, chn);
    g_want[chn] = 1;
    g_hid[chn] = 0;
    return sync_chn(layer, chn);
}

FY_S32 vg_vo_disable_chn(VO_LAYER layer, VO_CHN chn)
{
    if (!known(chn)) return FY_MPI_VO_DisableChn(layer, chn);
    g_want[chn] = 0;
    return sync_chn(layer, chn);
}

FY_S32 vg_vo_feed(VO_LAYER layer, VO_CHN chn, int fed)
{
    if (!known(chn)) return FY_SUCCESS;
    g_fed[chn] = fed != 0;
    return sync_chn(layer, chn);
}

FY_S32 vg_vo_hide_chn(VO_LAYER layer, VO_CHN chn)
{
    if (known(chn)) g_hid[chn] = 1;
    return known(chn) && !g_on[chn] ? FY_SUCCESS : FY_MPI_VO_HideChn(layer, chn);
}

FY_S32 vg_vo_show_chn(VO_LAYER layer, VO_CHN chn)
{
    if (known(chn)) g_hid[chn] = 0;
    return known(chn) && !g_on[chn] ? FY_SUCCESS : FY_MPI_VO_ShowChn(layer, chn);
}

FY_S32 vg_vo_set_chn(VO_LAYER layer, VO_CHN chn, const VO_CHN_ATTR_S *a)
{
    if (!known(chn)) return FY_MPI_VO_SetChnAttr(layer, chn, a);
    const RECT_S *was = &g_attr[chn].stRect, *r = &a->stRect;
    if (g_on[chn] && was->s32X == r->s32X && was->s32Y == r->s32Y && was->u32Width == r->u32Width &&
        was->u32Height == r->u32Height)
        return FY_SUCCESS;                          /* there already: not blanked for nothing */
    if (g_on[chn]) chn_off(layer, chn);
    g_attr[chn] = *a;
    return sync_chn(layer, chn);
}

FY_S32 vg_vo_get_frame(VO_LAYER layer, VO_CHN chn, VIDEO_FRAME_INFO_S *f, FY_S32 ms)
{
    FY_S32 rc = FY_MPI_VO_GetChnFrame(layer, chn, f, ms);
    f->stVFrame.u32Stride[1] = f->stVFrame.u32Stride[0];
    return rc;
}
