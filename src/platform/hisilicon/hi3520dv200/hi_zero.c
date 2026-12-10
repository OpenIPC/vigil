/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hi_zero.c — hi3520dv200: the zero channel in hardware (hal_zero.h).
 *
 * The stream: VO's writeback (WBC) of the device, its data source the
 * mixer (VO_WBC_DATASOURCE_MIXER: the video layer with the hifb layers
 * over it, the UI and the pointer, as the monitor shows them), scaled
 * down by WBC to the stream's size at the stream's rate, bound to an
 * H.264 encoder's group (HI_MPI_SYS_Bind from VOU device 0, channel 0),
 * its access units drained by venc_reader.c. Bound, nothing of it runs
 * on the CPU. A loop of HI_MPI_VO_WbcGetScreenFrame and
 * HI_MPI_VENC_SendFrame was tried first: the get blocks (it has no
 * timeout on this MPP) and stayed blocked after a few seconds, so it is
 * not used. Measured on MPP V2.0.5.1: HI_MPI_VO_SetWbcAttr refuses any
 * size above 720x576 (HI_ERR_VO_ILLEGAL_PARAM, 0xa00f8003, for
 * 1280x720), and the encoder a width or height that is not a multiple of
 * 16 (CreateChn 0xa0078003 for 720x404, 712x400; 720x400, 704x400,
 * 640x352 run), so the stream is at most 720x576: 720x400 for a 16:9
 * screen. WBC's pictures come from the common pools (a 720P block
 * each), two at a time (SetWbcDepth). The encoder has H.264 only.
 *
 * The JPEG encoder: one JPEG channel (its own group, apart from the
 * snapshots' HI_DVR_VENC_JPEG), set up for the size it is asked for, fed
 * the zero channel's picture (kvm.c, full range as given) copied into a
 * block of a private pool as semi-planar 4:2:0, V before U.
 */
#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/select.h>

#include "hi_type.h"
#include "hi_common.h"
#include "hi_comm_sys.h"
#include "hi_comm_vb.h"
#include "hi_comm_vo.h"
#include "hi_comm_venc.h"
#include "mpi_sys.h"
#include "mpi_vb.h"
#include "mpi_vo.h"
#include "mpi_venc.h"

#include "hal_zero.h"
#include "hi_display.h"
#include "hi_dvr_plan.h"
#include "hi_mmz.h"
#include "hi_zero.h"
#include "venc_reader.h"

#define WBC_MAX_W   720             /* HI_MPI_VO_SetWbcAttr's limit on this MPP */
#define WBC_MAX_H   576
#define WBC_DEPTH   2
#define VENC_EXIST  0xA0078004      /* HI_ERR_VENC_EXIST */
#define GOP_S       2
#define ALIGN       16              /* the encoder's (above) */

/* ---- the stream ---------------------------------------------------------------- */

static struct {
    pthread_mutex_t lock;           /* below; taken before VO's (hi_zero_vo) */
    int             on;             /* encoder up, bound, read */
    int             wbc;            /* WBC enabled */
    hal_zero_cfg_t  cfg;
} g_s = { .lock = PTHREAD_MUTEX_INITIALIZER };

void hal_zero_caps(hal_zero_caps_t *c)
{
    memset(c, 0, sizeof *c);
    c->stream = 1;
    c->max_w = WBC_MAX_W;
    c->max_h = WBC_MAX_H;
    c->align = ALIGN;
    c->codecs = 1u << VG_CODEC_H264;
    c->jpeg = 1;
    c->why = "";
}

static void venc_down(int ve)
{
    HI_MPI_VENC_StopRecvPic(ve);
    HI_MPI_VENC_UnRegisterChn(ve);
    HI_MPI_VENC_DestroyChn(ve);
    HI_MPI_VENC_DestroyGroup(ve);
}

static int venc_up(const hal_zero_cfg_t *c, char *why, size_t cap)
{
    VENC_CHN_ATTR_S a;
    memset(&a, 0, sizeof a);
    a.stVeAttr.enType = PT_H264;
    a.stVeAttr.stAttrH264e.u32MaxPicWidth = a.stVeAttr.stAttrH264e.u32PicWidth = c->w;
    a.stVeAttr.stAttrH264e.u32MaxPicHeight = a.stVeAttr.stAttrH264e.u32PicHeight = c->h;
    a.stVeAttr.stAttrH264e.u32BufSize = hi_dvr_stream_buf(c->w, c->h);
    a.stVeAttr.stAttrH264e.u32Profile = 0;
    a.stVeAttr.stAttrH264e.bByFrame = HI_TRUE;
    a.stVeAttr.stAttrH264e.bMainStream = HI_TRUE;
    a.stRcAttr.enRcMode = VENC_RC_MODE_H264CBR;
    a.stRcAttr.stAttrH264Cbr.u32Gop = c->fps * GOP_S;
    a.stRcAttr.stAttrH264Cbr.u32StatTime = 1;
    a.stRcAttr.stAttrH264Cbr.u32ViFrmRate = c->fps;
    a.stRcAttr.stAttrH264Cbr.fr32TargetFrmRate = c->fps;
    a.stRcAttr.stAttrH264Cbr.u32BitRate = c->kbps;
    const char *step = "CreateGroup";
    HI_S32 rc = HI_MPI_VENC_CreateGroup(HI_DVR_VENC_ZERO);
    if (rc == HI_SUCCESS || rc == (HI_S32)VENC_EXIST) step = "CreateChn", rc = HI_MPI_VENC_CreateChn(HI_DVR_VENC_ZERO, &a);
    if (rc == HI_SUCCESS || rc == (HI_S32)VENC_EXIST)
        step = "RegisterChn", rc = HI_MPI_VENC_RegisterChn(HI_DVR_VENC_ZERO, HI_DVR_VENC_ZERO);
    if (rc != HI_SUCCESS && rc != (HI_S32)VENC_EXIST) {
        snprintf(why, cap, "the encoder (H.264 %ux%u): %s 0x%x", c->w, c->h, step, (unsigned)rc);
        venc_down(HI_DVR_VENC_ZERO);
        return -1;
    }
    return 0;
}

/* WBC of the device at the stream's size (g_s.lock held). */
static int wbc_up(char *why, size_t cap)
{
    VO_WBC_ATTR_S a;
    memset(&a, 0, sizeof a);
    a.stTargetSize.u32Width = g_s.cfg.w;
    a.stTargetSize.u32Height = g_s.cfg.h;
    a.enPixelFormat = PIXEL_FORMAT_YUV_SEMIPLANAR_420;
    a.u32FrameRate = g_s.cfg.fps;
    a.enDataSource = VO_WBC_DATASOURCE_MIXER;
    HI_S32 rc = HI_MPI_VO_SetWbcAttr(HI_DISPLAY_VO_DEV, &a);
    if (rc == HI_SUCCESS) HI_MPI_VO_SetWbcDepth(HI_DISPLAY_VO_DEV, WBC_DEPTH);
    if (rc == HI_SUCCESS) rc = HI_MPI_VO_EnableWbc(HI_DISPLAY_VO_DEV);
    if (rc != HI_SUCCESS) {
        if (why) snprintf(why, cap, "VO writeback %ux%u: 0x%x", g_s.cfg.w, g_s.cfg.h, (unsigned)rc);
        return -1;
    }
    g_s.wbc = 1;
    return 0;
}

static void wbc_down(void)
{
    if (!g_s.wbc) return;
    HI_MPI_VO_DisableWbc(HI_DISPLAY_VO_DEV);
    g_s.wbc = 0;
}

static uint64_t now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

static MPP_CHN_S wbc_src(void) { return (MPP_CHN_S){ .enModId = HI_ID_VOU, .s32DevId = HI_DISPLAY_VO_DEV, .s32ChnId = 0 }; }
static MPP_CHN_S venc_dst(void) { return (MPP_CHN_S){ .enModId = HI_ID_GROUP, .s32DevId = HI_DVR_VENC_ZERO, .s32ChnId = 0 }; }

int hal_zero_start(const hal_zero_cfg_t *cfg, hal_cap_cb cb, void *user, char *why, size_t cap)
{
    if (cfg->codec != VG_CODEC_H264) {
        snprintf(why, cap, "this encoder has H.264 only");
        return -1;
    }
    if (cfg->w < 64 || cfg->h < 64 || cfg->w > WBC_MAX_W || cfg->h > WBC_MAX_H || cfg->w % ALIGN || cfg->h % ALIGN ||
        !cfg->fps) {
        snprintf(why, cap, "at most %ux%u, each a multiple of %d, here", WBC_MAX_W, WBC_MAX_H, ALIGN);
        return -1;
    }
    pthread_mutex_lock(&g_s.lock);
    if (g_s.on) {
        pthread_mutex_unlock(&g_s.lock);
        snprintf(why, cap, "running already");
        return -1;
    }
    g_s.cfg = *cfg;
    MPP_CHN_S src = wbc_src(), dst = venc_dst();
    HI_S32 rc;
    if (venc_up(cfg, why, cap) < 0) goto fail;
    if (venc_reader_start(HI_DVR_VENC_ZERO, cb, user) < 0) {
        snprintf(why, cap, "the encoder's reader");
        goto fail_venc;
    }
    if (wbc_up(why, cap) < 0) goto fail_reader;
    if ((rc = HI_MPI_SYS_Bind(&src, &dst)) != HI_SUCCESS) {
        snprintf(why, cap, "VO writeback to the encoder: Bind 0x%x", (unsigned)rc);
        goto fail_wbc;
    }
    if ((rc = HI_MPI_VENC_StartRecvPic(HI_DVR_VENC_ZERO)) != HI_SUCCESS) {
        snprintf(why, cap, "the encoder: StartRecvPic 0x%x", (unsigned)rc);
        HI_MPI_SYS_UnBind(&src, &dst);
        goto fail_wbc;
    }
    g_s.on = 1;
    pthread_mutex_unlock(&g_s.lock);
    fprintf(stderr, "hi3520dv200: zero channel: VO writeback %ux%u (video and UI) -> VENC %d H.264 %u fps %u kbit/s\n",
            cfg->w, cfg->h, HI_DVR_VENC_ZERO, cfg->fps, cfg->kbps);
    return 0;
fail_wbc:
    wbc_down();
fail_reader:
    venc_reader_stop(HI_DVR_VENC_ZERO);
fail_venc:
    venc_down(HI_DVR_VENC_ZERO);
fail:
    pthread_mutex_unlock(&g_s.lock);
    return -1;
}

void hal_zero_stop(void)
{
    pthread_mutex_lock(&g_s.lock);
    if (!g_s.on) {
        pthread_mutex_unlock(&g_s.lock);
        return;
    }
    MPP_CHN_S src = wbc_src(), dst = venc_dst();
    HI_MPI_VENC_StopRecvPic(HI_DVR_VENC_ZERO);
    HI_MPI_SYS_UnBind(&src, &dst);
    wbc_down();
    venc_reader_stop(HI_DVR_VENC_ZERO);
    venc_down(HI_DVR_VENC_ZERO);
    g_s.on = 0;
    pthread_mutex_unlock(&g_s.lock);
    fprintf(stderr, "hi3520dv200: zero channel: stream stopped\n");
}

int hal_zero_push(const hal_pic_t *pic)
{
    (void)pic;
    return -1;                          /* the stream reads the output back itself, or there is none */
}

/* VO's device goes down for a new output mode, and up again: WBC must be
 * off while it is (the SDK: disable WBC before the device). */
void hi_zero_vo(int up)
{
    pthread_mutex_lock(&g_s.lock);
    if (!up) {
        wbc_down();
    } else if (g_s.on && !g_s.wbc && wbc_up(NULL, 0) < 0) {
        fprintf(stderr, "hi3520dv200: zero channel: VO writeback does not come back after the mode change\n");
    }
    pthread_mutex_unlock(&g_s.lock);
}

/* ---- the JPEG encoder ---------------------------------------------------------- */

static struct {
    int      up;                    /* the channel, at w x h */
    unsigned w, h;
    int      quality;
    VB_POOL  pool;
    VB_BLK   blk;
    HI_U32   phys;
    unsigned char *map;             /* the block, mapped (uncached) */
    HI_U32   size;
    unsigned char *row;             /* a chroma row put together in cached memory */
    unsigned sent;
} g_j = { .pool = VB_INVALID_POOLID, .blk = VB_INVALID_HANDLE };

void hal_zero_jpeg_release(void)
{
    if (g_j.up) venc_down(HI_DVR_VENC_ZJPEG);
    if (g_j.map) HI_MPI_SYS_Munmap(g_j.map, g_j.size);
    if (g_j.blk != VB_INVALID_HANDLE) HI_MPI_VB_ReleaseBlock(g_j.blk);
    if (g_j.pool != VB_INVALID_POOLID) HI_MPI_VB_DestroyPool(g_j.pool);
    free(g_j.row);
    memset(&g_j, 0, sizeof g_j);
    g_j.pool = VB_INVALID_POOLID;
    g_j.blk = VB_INVALID_HANDLE;
}

static int jpeg_setup(unsigned w, unsigned h)
{
    hal_zero_jpeg_release();
    /* Its picture and stream buffer (2.2 MiB at 720p, 5 at 1080p) are not
     * in the mode's memory plan (hi_dvr_mode_mmz_kb), which keeps only
     * HI_DVR_MMZ_MARGIN_KB over what it counts: taken only where that
     * margin stays free, else the Console encodes in software. */
    uint64_t need = (uint64_t)w * h * 3 / 2 + hi_dvr_jpeg_buf(w, h);
    if (!hi_mmz_room("/proc/media-mem", need, HI_DVR_MMZ_MARGIN_KB)) {
        fprintf(stderr, "hi3520dv200: zero channel: a %ux%u JPEG channel (%llu KiB) would leave the MMZ less than "
                "its %u KiB margin\n", w, h, (unsigned long long)(need + 1023) / 1024, HI_DVR_MMZ_MARGIN_KB);
        return -1;
    }
    g_j.size = w * h * 3 / 2;
    g_j.pool = HI_MPI_VB_CreatePool(g_j.size, 1, NULL);
    if (g_j.pool != VB_INVALID_POOLID) g_j.blk = HI_MPI_VB_GetBlock(g_j.pool, g_j.size, NULL);
    if (g_j.blk != VB_INVALID_HANDLE) g_j.phys = HI_MPI_VB_Handle2PhysAddr(g_j.blk);
    if (g_j.phys) g_j.map = HI_MPI_SYS_Mmap(g_j.phys, g_j.size);
    g_j.row = malloc(w);
    if (!g_j.map || !g_j.row) {
        fprintf(stderr, "hi3520dv200: zero channel: no %u-byte picture for the JPEG encoder (pool %d, block %d)\n",
                g_j.size, (int)g_j.pool, (int)g_j.blk);
        return -1;
    }
    VENC_CHN_ATTR_S a;
    memset(&a, 0, sizeof a);
    a.stVeAttr.enType = PT_JPEG;
    a.stVeAttr.stAttrJpeg.u32MaxPicWidth = a.stVeAttr.stAttrJpeg.u32PicWidth = w;
    a.stVeAttr.stAttrJpeg.u32MaxPicHeight = a.stVeAttr.stAttrJpeg.u32PicHeight = h;
    a.stVeAttr.stAttrJpeg.u32BufSize = hi_dvr_jpeg_buf(w, h);
    a.stVeAttr.stAttrJpeg.bByFrame = HI_TRUE;
    HI_S32 rc = HI_MPI_VENC_CreateGroup(HI_DVR_VENC_ZJPEG);
    if (rc == HI_SUCCESS || rc == (HI_S32)VENC_EXIST) rc = HI_MPI_VENC_CreateChn(HI_DVR_VENC_ZJPEG, &a);
    if (rc == HI_SUCCESS || rc == (HI_S32)VENC_EXIST) rc = HI_MPI_VENC_RegisterChn(HI_DVR_VENC_ZJPEG, HI_DVR_VENC_ZJPEG);
    if (rc == HI_SUCCESS || rc == (HI_S32)VENC_EXIST) rc = HI_MPI_VENC_StartRecvPic(HI_DVR_VENC_ZJPEG);
    g_j.up = 1;                     /* whatever came up goes in hal_zero_jpeg_release */
    if (rc != HI_SUCCESS && rc != (HI_S32)VENC_EXIST) {
        fprintf(stderr, "hi3520dv200: zero channel: JPEG channel %ux%u 0x%x\n", w, h, (unsigned)rc);
        return -1;
    }
    g_j.w = w;
    g_j.h = h;
    g_j.quality = -1;
    return 0;
}

/* Its packs into one malloc'd buffer. */
static int take(const VENC_STREAM_S *s, unsigned char **out, size_t *len)
{
    size_t n = 0;
    for (HI_U32 i = 0; i < s->u32PackCount; ++i)
        n += s->pstPack[i].u32Len[0] - s->pstPack[i].u32Offset + (s->pstPack[i].pu8Addr[1] ? s->pstPack[i].u32Len[1] : 0);
    unsigned char *b = n ? malloc(n) : NULL;
    if (!b) return -1;
    size_t at = 0;
    for (HI_U32 i = 0; i < s->u32PackCount; ++i) {
        const VENC_PACK_S *p = &s->pstPack[i];
        memcpy(b + at, p->pu8Addr[0] + p->u32Offset, p->u32Len[0] - p->u32Offset);
        at += p->u32Len[0] - p->u32Offset;
        if (p->pu8Addr[1] && p->u32Len[1]) {
            memcpy(b + at, p->pu8Addr[1], p->u32Len[1]);
            at += p->u32Len[1];
        }
    }
    *out = b;
    *len = at;
    return 0;
}

int hal_zero_jpeg(const unsigned char *y, const unsigned char *u, const unsigned char *v, unsigned w, unsigned h,
                  unsigned ys, unsigned cs, int quality, unsigned char **out, size_t *len)
{
    *out = NULL;
    *len = 0;
    if (w < 64 || h < 64 || (w | h) & 1) return -2;    /* not this size; another may do */
    if ((!g_j.up || g_j.w != w || g_j.h != h) && jpeg_setup(w, h) < 0) {
        hal_zero_jpeg_release();
        return -1;
    }
    if (quality != g_j.quality) {
        VENC_PARAM_JPEG_S p;
        if (HI_MPI_VENC_GetJpegParam(HI_DVR_VENC_ZJPEG, &p) == HI_SUCCESS) {
            p.u32Qfactor = (HI_U32)(quality < 1 ? 1 : quality > 99 ? 99 : quality);
            HI_MPI_VENC_SetJpegParam(HI_DVR_VENC_ZJPEG, &p);
        }
        g_j.quality = quality;
    }
    /* The block is uncached: whole rows, written once each. */
    for (unsigned r = 0; r < h; ++r) memcpy(g_j.map + (size_t)r * w, y + (size_t)r * ys, w);
    unsigned char *c = g_j.map + (size_t)w * h;
    for (unsigned r = 0; r < h / 2; ++r) {
        const unsigned char *ur = u + (size_t)r * cs, *vr = v + (size_t)r * cs;
        for (unsigned x = 0; x < w / 2; ++x) {
            g_j.row[2 * x] = vr[x];
            g_j.row[2 * x + 1] = ur[x];
        }
        memcpy(c + (size_t)r * w, g_j.row, w);
    }
    VIDEO_FRAME_INFO_S f;
    memset(&f, 0, sizeof f);
    f.u32PoolId = (HI_U32)HI_MPI_VB_Handle2PoolId(g_j.blk);
    f.stVFrame.u32Width = w;
    f.stVFrame.u32Height = h;
    f.stVFrame.u32Field = VIDEO_FIELD_FRAME;
    f.stVFrame.enPixelFormat = PIXEL_FORMAT_YUV_SEMIPLANAR_420;
    f.stVFrame.u32PhyAddr[0] = g_j.phys;
    f.stVFrame.u32PhyAddr[1] = g_j.phys + w * h;
    f.stVFrame.pVirAddr[0] = g_j.map;
    f.stVFrame.pVirAddr[1] = g_j.map + (size_t)w * h;
    f.stVFrame.u32Stride[0] = f.stVFrame.u32Stride[1] = w;
    f.stVFrame.u64pts = now_us();
    f.stVFrame.u32TimeRef = (g_j.sent += 2);    /* VENC refuses a picture whose TimeRef does not move on */
    HI_S32 sr = HI_MPI_VENC_SendFrame(HI_DVR_VENC_ZJPEG, &f);
    if (sr != HI_SUCCESS) {
        fprintf(stderr, "hi3520dv200: zero channel: JPEG SendFrame %ux%u 0x%x\n", w, h, (unsigned)sr);
        return -1;
    }
    HI_S32 fd = HI_MPI_VENC_GetFd(HI_DVR_VENC_ZJPEG);
    int rc = -1;
    if (fd >= 0) {
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(fd, &rd);
        struct timeval tv = { 0, 500 * 1000 };
        VENC_CHN_STAT_S st;
        if (select(fd + 1, &rd, NULL, NULL, &tv) > 0 && HI_MPI_VENC_Query(HI_DVR_VENC_ZJPEG, &st) == HI_SUCCESS &&
            st.u32CurPacks) {
            VENC_STREAM_S s;
            memset(&s, 0, sizeof s);
            s.pstPack = calloc(st.u32CurPacks, sizeof *s.pstPack);
            s.u32PackCount = st.u32CurPacks;
            if (s.pstPack && HI_MPI_VENC_GetStream(HI_DVR_VENC_ZJPEG, &s, HI_FALSE) == HI_SUCCESS) {
                rc = take(&s, out, len);
                HI_MPI_VENC_ReleaseStream(HI_DVR_VENC_ZJPEG, &s);
            }
            free(s.pstPack);
        }
    }
    if (rc < 0) fprintf(stderr, "hi3520dv200: zero channel: no JPEG from the encoder within 500 ms\n");
    return rc;
}
