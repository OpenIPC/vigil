/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hi_zero_mpp.c — the zero channel in hardware (hal_zero.h) on the MPP
 * generation of hi3536dv100, hi3521a and hi3521dv100 (HiMPP V3).
 *
 * The stream: VO's writeback (WBC 0) with the device as its source
 * (HI_MPI_VO_SetWbcSource, VO_WBC_SOURCE_DEV: the SDK's reference has it
 * as "the output after the video layer is overlaid with the graphics
 * layer", the UI and the pointer included), scaled down to the stream's
 * size at its rate, bound to a VENC channel (HI_MPI_SYS_Bind from VOU,
 * the source device, channel 0, as the reference says), its access units
 * drained by a thread here. As hi3520dv200's hi_zero.c, which ran; this
 * one has NOT run on a board: no hi3536dv100, hi3521a or hi3521dv100 was
 * at hand, and qemu-bench's models of them have no VO writeback or VENC.
 * WBC only scales down: the stream is at most the output's size.
 *
 * The JPEG encoder: a JPEG channel set up for the size asked, fed the
 * zero channel's picture copied into a private pool's block as
 * semi-planar 4:2:0, the chroma in the MPP's order (HI_MPI_VENC_SendFrame).
 *
 * VENC channels: HI_ZERO_VENC and HI_ZERO_VENC + 1 (hi_soc.h), apart
 * from the analog inputs'.
 */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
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
#include "hi_mmz.h"
#include "hi_pic.h"
#include "hi_soc.h"
#include "hi_zero.h"
#include "vg_thread.h"

#define ZV          HI_ZERO_VENC            /* the stream's channel */
#ifdef HI_ZERO_JPEG
#define ZJ          HI_ZERO_JPEG            /* the JPEG channel, where JPEG has numbers of its own */
#else
#define ZJ          (HI_ZERO_VENC + 1)      /* the JPEG channel */
#endif
#define WBC         0                       /* the one WBC */
#define ALIGN       16
#define MAX_W       1920                    /* WBC scales down only: the output's size at most */
#define MAX_H       1080
#define GOP_S       2
#define SELECT_MS   200
#define AU_MAX      (2u << 20)
#define JPEG_MMZ_MARGIN_KB 2048             /* free MMZ the JPEG channel leaves, as hi3520dv200's plan */

static struct {
    pthread_mutex_t lock;
    int             on, wbc;
    hal_zero_cfg_t  cfg;
    pthread_t       thr;
    volatile int    stop;
    hal_cap_cb      cb;
    void           *user;
    uint8_t        *buf;
    size_t          cap;
    int             discont;                /* a picture was dropped since the last one sent */
} g_s = { .lock = PTHREAD_MUTEX_INITIALIZER };

void hal_zero_caps(hal_zero_caps_t *c)
{
    memset(c, 0, sizeof *c);
    c->stream = 1;
    c->max_w = MAX_W;
    c->max_h = MAX_H;
    c->align = ALIGN;
    c->codecs = HI_ZERO_CODECS;
    c->jpeg = 1;
    c->why = "";
}

static void venc_down(int ve)
{
    HI_MPI_VENC_StopRecvPic(ve);
    HI_MPI_VENC_DestroyChn(ve);
}

static int venc_up(const hal_zero_cfg_t *c, char *why, size_t cap)
{
    VENC_CHN_ATTR_S a;
    memset(&a, 0, sizeof a);
    if (c->codec == VG_CODEC_H265) {
        a.stVeAttr.enType = PT_H265;
        a.stVeAttr.stAttrH265e.u32MaxPicWidth = a.stVeAttr.stAttrH265e.u32PicWidth = c->w;
        a.stVeAttr.stAttrH265e.u32MaxPicHeight = a.stVeAttr.stAttrH265e.u32PicHeight = c->h;
        a.stVeAttr.stAttrH265e.u32BufSize = c->w * c->h * 3 / 4;
        a.stVeAttr.stAttrH265e.bByFrame = HI_TRUE;
        a.stRcAttr.enRcMode = VENC_RC_MODE_H265CBR;
        a.stRcAttr.stAttrH265Cbr.u32Gop = c->fps * GOP_S;
        a.stRcAttr.stAttrH265Cbr.u32StatTime = 1;
        a.stRcAttr.stAttrH265Cbr.u32SrcFrmRate = c->fps;
        a.stRcAttr.stAttrH265Cbr.fr32DstFrmRate = c->fps;
        a.stRcAttr.stAttrH265Cbr.u32BitRate = c->kbps;
    } else {
        a.stVeAttr.enType = PT_H264;
        a.stVeAttr.stAttrH264e.u32MaxPicWidth = a.stVeAttr.stAttrH264e.u32PicWidth = c->w;
        a.stVeAttr.stAttrH264e.u32MaxPicHeight = a.stVeAttr.stAttrH264e.u32PicHeight = c->h;
        a.stVeAttr.stAttrH264e.u32BufSize = c->w * c->h * 3 / 4;
        a.stVeAttr.stAttrH264e.u32Profile = 0;
        a.stVeAttr.stAttrH264e.bByFrame = HI_TRUE;
        a.stRcAttr.enRcMode = VENC_RC_MODE_H264CBR;
        a.stRcAttr.stAttrH264Cbr.u32Gop = c->fps * GOP_S;
        a.stRcAttr.stAttrH264Cbr.u32StatTime = 1;
        a.stRcAttr.stAttrH264Cbr.u32SrcFrmRate = c->fps;
        a.stRcAttr.stAttrH264Cbr.fr32DstFrmRate = c->fps;
        a.stRcAttr.stAttrH264Cbr.u32BitRate = c->kbps;
    }
    HI_S32 rc = HI_MPI_VENC_CreateChn(ZV, &a);
    if (rc != HI_SUCCESS) {
        snprintf(why, cap, "the encoder (%s %ux%u): CreateChn 0x%x", c->codec == VG_CODEC_H265 ? "H.265" : "H.264",
                 c->w, c->h, (unsigned)rc);
        return -1;
    }
    return 0;
}

/* g_s.lock held. */
static int wbc_up(char *why, size_t cap)
{
    VO_WBC_SOURCE_S src = { .enSourceType = VO_WBC_SOURCE_DEV, .u32SourceId = HI_DISPLAY_VO_DEV };
    VO_WBC_ATTR_S a;
    memset(&a, 0, sizeof a);
    a.stTargetSize.u32Width = g_s.cfg.w;
    a.stTargetSize.u32Height = g_s.cfg.h;
    a.enPixelFormat = PIXEL_FORMAT_YUV_SEMIPLANAR_420;
    a.u32FrameRate = g_s.cfg.fps;
    const char *step = "SetWbcSource";
    HI_S32 rc = HI_MPI_VO_SetWbcSource(WBC, &src);
    if (rc == HI_SUCCESS) step = "SetWbcAttr", rc = HI_MPI_VO_SetWbcAttr(WBC, &a);
    if (rc == HI_SUCCESS) step = "EnableWbc", rc = HI_MPI_VO_EnableWbc(WBC);
    if (rc != HI_SUCCESS) {
        if (why) snprintf(why, cap, "VO writeback %ux%u: %s 0x%x", g_s.cfg.w, g_s.cfg.h, step, (unsigned)rc);
        return -1;
    }
    g_s.wbc = 1;
    return 0;
}

static void wbc_down(void)
{
    if (!g_s.wbc) return;
    HI_MPI_VO_DisableWbc(WBC);
    g_s.wbc = 0;
}

static MPP_CHN_S wbc_src(void) { return (MPP_CHN_S){ .enModId = HI_ID_VOU, .s32DevId = HI_DISPLAY_VO_DEV, .s32ChnId = 0 }; }
static MPP_CHN_S venc_dst(void) { return (MPP_CHN_S){ .enModId = HI_ID_VENC, .s32DevId = 0, .s32ChnId = ZV }; }

/* A pack with no data (no address, or its offset at or past its end) is
 * passed over, as the inputs' readers (hi*_venc.c) do, rather than read. */
static int pack_ok(const VENC_PACK_S *p) { return p->pu8Addr && p->u32Len > p->u32Offset; }

/* One encoded picture, its packs (pu8Addr + u32Offset .. u32Len) as one
 * Annex-B access unit. */
static void drain(void)
{
    VENC_CHN_STAT_S st;
    if (HI_MPI_VENC_Query(ZV, &st) != HI_SUCCESS || !st.u32CurPacks) return;
    VENC_STREAM_S s;
    memset(&s, 0, sizeof s);
    s.pstPack = calloc(st.u32CurPacks, sizeof *s.pstPack);
    if (!s.pstPack) return;
    s.u32PackCount = st.u32CurPacks;
    if (HI_MPI_VENC_GetStream(ZV, &s, HI_FALSE) != HI_SUCCESS) {
        free(s.pstPack);
        return;
    }
    size_t len = 0;
    uint64_t pts = 0;
    int whole = 1;
    for (HI_U32 i = 0; i < s.u32PackCount && whole; ++i) {
        const VENC_PACK_S *p = &s.pstPack[i];
        if (!pack_ok(p)) continue;
        size_t n = p->u32Len - p->u32Offset;
        if (len + n > AU_MAX) {
            whole = 0;
            break;
        }
        if (len + n > g_s.cap) {
            size_t c = g_s.cap ? g_s.cap : 256 * 1024;
            while (c < len + n) c *= 2;
            uint8_t *b = realloc(g_s.buf, c);
            if (!b) {
                whole = 0;
                break;
            }
            g_s.buf = b;
            g_s.cap = c;
        }
        memcpy(g_s.buf + len, p->pu8Addr + p->u32Offset, n);
        len += n;
        pts = p->u64PTS;
    }
    HI_MPI_VENC_ReleaseStream(ZV, &s);
    free(s.pstPack);
    /* A picture too large or without memory is dropped, and the next one
     * flagged, so that nothing depending on it is used before a keyframe
     * (as the inputs' readers do). */
    if (!whole) {
        g_s.discont = 1;
        return;
    }
    if (len) {
        vg_au_t au = { .codec = g_s.cfg.codec, .data = g_s.buf, .len = len, .pts_us = pts, .discont = g_s.discont };
        g_s.discont = 0;
        g_s.cb(g_s.user, &au);
    }
}

static void *reader_main(void *arg)
{
    vg_thread_name("zero-venc");
    int fd = (int)(intptr_t)arg;
    while (!g_s.stop) {
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(fd, &rd);
        struct timeval tv = { 0, SELECT_MS * 1000 };
        int rs = select(fd + 1, &rd, NULL, NULL, &tv);
        if (rs < 0 && errno != EINTR) break;
        if (rs > 0) drain();
    }
    return NULL;
}

int hal_zero_start(const hal_zero_cfg_t *cfg, hal_cap_cb cb, void *user, char *why, size_t cap)
{
    if (!(HI_ZERO_CODECS & (1u << cfg->codec))) {
        snprintf(why, cap, "the encoder does not have that codec");
        return -1;
    }
    if (cfg->w < 64 || cfg->h < 64 || cfg->w > MAX_W || cfg->h > MAX_H || cfg->w % ALIGN || cfg->h % ALIGN || !cfg->fps) {
        snprintf(why, cap, "at most %ux%u, each a multiple of %d", MAX_W, MAX_H, ALIGN);
        return -1;
    }
    pthread_mutex_lock(&g_s.lock);
    if (g_s.on) {
        pthread_mutex_unlock(&g_s.lock);
        snprintf(why, cap, "running already");
        return -1;
    }
    g_s.cfg = *cfg;
    g_s.cb = cb;
    g_s.user = user;
    MPP_CHN_S src = wbc_src(), dst = venc_dst();
    HI_S32 rc, fd;
    if (venc_up(cfg, why, cap) < 0) goto fail;
    if (wbc_up(why, cap) < 0) goto fail_venc;
    if ((rc = HI_MPI_SYS_Bind(&src, &dst)) != HI_SUCCESS) {
        snprintf(why, cap, "VO writeback to the encoder: Bind 0x%x", (unsigned)rc);
        goto fail_wbc;
    }
    if ((rc = HI_MPI_VENC_StartRecvPic(ZV)) != HI_SUCCESS || (fd = HI_MPI_VENC_GetFd(ZV)) < 0) {
        snprintf(why, cap, "the encoder: StartRecvPic or GetFd 0x%x", (unsigned)rc);
        goto fail_bind;
    }
    g_s.stop = 0;
    g_s.discont = 0;
    if (pthread_create(&g_s.thr, NULL, reader_main, (void *)(intptr_t)fd) != 0) {
        snprintf(why, cap, "no thread");
        goto fail_bind;
    }
    g_s.on = 1;
    pthread_mutex_unlock(&g_s.lock);
    fprintf(stderr, HI_SOC ": zero channel: VO writeback %ux%u (video and UI) -> VENC %d %s %u fps %u kbit/s\n", cfg->w,
            cfg->h, ZV, cfg->codec == VG_CODEC_H265 ? "H.265" : "H.264", cfg->fps, cfg->kbps);
    return 0;
fail_bind:
    HI_MPI_SYS_UnBind(&src, &dst);
fail_wbc:
    wbc_down();
fail_venc:
    venc_down(ZV);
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
    g_s.stop = 1;
    pthread_join(g_s.thr, NULL);
    MPP_CHN_S src = wbc_src(), dst = venc_dst();
    HI_MPI_VENC_StopRecvPic(ZV);
    HI_MPI_SYS_UnBind(&src, &dst);
    wbc_down();
    venc_down(ZV);
    free(g_s.buf);
    g_s.buf = NULL;
    g_s.cap = 0;
    g_s.on = 0;
    pthread_mutex_unlock(&g_s.lock);
    fprintf(stderr, HI_SOC ": zero channel: stream stopped\n");
}

int hal_zero_push(const hal_pic_t *pic)
{
    (void)pic;
    return -1;                          /* the stream reads the output back itself, or there is none */
}

void hi_zero_vo(int up)
{
    pthread_mutex_lock(&g_s.lock);
    if (!up) wbc_down();
    else if (g_s.on && !g_s.wbc && wbc_up(NULL, 0) < 0)
        fprintf(stderr, HI_SOC ": zero channel: VO writeback does not come back after the mode change\n");
    pthread_mutex_unlock(&g_s.lock);
}

/* ---- the JPEG encoder ---------------------------------------------------------- */

static struct {
    int      up;
    unsigned w, h;
    int      quality;
    VB_POOL  pool;
    VB_BLK   blk;
    HI_U32   phys, size;
    unsigned char *map, *row;
    unsigned sent;
} g_j = { .pool = VB_INVALID_POOLID, .blk = VB_INVALID_HANDLE };

void hal_zero_jpeg_release(void)
{
    if (g_j.up) venc_down(ZJ);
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
     * in the mode's memory plan: taken only where JPEG_MMZ_MARGIN_KB stays
     * free, else the Console encodes in software. */
    uint64_t need = (uint64_t)w * h * 3 / 2 + ((w * h + 63) & ~63u);
    if (!hi_mmz_room("/proc/media-mem", need, JPEG_MMZ_MARGIN_KB)) {
        fprintf(stderr, HI_SOC ": zero channel: a %ux%u JPEG channel (%llu KB) would leave the MMZ less than %u KB\n",
                w, h, (unsigned long long)(need + 1023) / 1024, JPEG_MMZ_MARGIN_KB);
        return -1;
    }
    g_j.size = w * h * 3 / 2;
    g_j.pool = HI_MPI_VB_CreatePool(g_j.size, 1, NULL);
    if (g_j.pool == VB_INVALID_POOLID) return -1;
    g_j.blk = HI_MPI_VB_GetBlock(g_j.pool, g_j.size, NULL);
    if (g_j.blk == VB_INVALID_HANDLE) return -1;
    g_j.phys = HI_MPI_VB_Handle2PhysAddr(g_j.blk);
    g_j.map = HI_MPI_SYS_Mmap(g_j.phys, g_j.size);
    g_j.row = malloc(w);
    if (!g_j.phys || !g_j.map || !g_j.row) return -1;
    VENC_CHN_ATTR_S a;
    memset(&a, 0, sizeof a);
    a.stVeAttr.enType = PT_JPEG;
    a.stVeAttr.HI_VENC_JPEG_ATTR.u32MaxPicWidth = a.stVeAttr.HI_VENC_JPEG_ATTR.u32PicWidth = w;
    a.stVeAttr.HI_VENC_JPEG_ATTR.u32MaxPicHeight = a.stVeAttr.HI_VENC_JPEG_ATTR.u32PicHeight = h;
    a.stVeAttr.HI_VENC_JPEG_ATTR.u32BufSize = (w * h + 63) & ~63u;
    a.stVeAttr.HI_VENC_JPEG_ATTR.bByFrame = HI_TRUE;
    HI_S32 rc = HI_MPI_VENC_CreateChn(ZJ, &a);
    if (rc == HI_SUCCESS) {
        g_j.up = 1;
        rc = HI_MPI_VENC_StartRecvPic(ZJ);
    }
    if (rc != HI_SUCCESS) {
        fprintf(stderr, HI_SOC ": zero channel: JPEG channel %ux%u 0x%x\n", w, h, (unsigned)rc);
        return -1;
    }
    g_j.w = w;
    g_j.h = h;
    g_j.quality = -1;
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
        if (HI_MPI_VENC_GetJpegParam(ZJ, &p) == HI_SUCCESS) {
            p.u32Qfactor = (HI_U32)(quality < 1 ? 1 : quality > 99 ? 99 : quality);
            HI_MPI_VENC_SetJpegParam(ZJ, &p);
        }
        g_j.quality = quality;
    }
    /* The block is uncached: whole rows, written once each. */
    for (unsigned r = 0; r < h; ++r) memcpy(g_j.map + (size_t)r * w, y + (size_t)r * ys, w);
    unsigned char *c = g_j.map + (size_t)w * h;
    for (unsigned r = 0; r < h / 2; ++r) {
        const unsigned char *ur = u + (size_t)r * cs, *vr = v + (size_t)r * cs;
        for (unsigned x = 0; x < w / 2; ++x) {
            g_j.row[2 * x + !HI_SP420_VU] = vr[x];
            g_j.row[2 * x + HI_SP420_VU] = ur[x];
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
    /* hi3520dv200's VENC refused a picture whose TimeRef did not move on
     * (HI_ERR_VENC_ILLEGAL_PARAM): counted up by two, as VI's are. */
    f.stVFrame.u32TimeRef = (g_j.sent += 2);
    if (HI_MPI_VENC_SendFrame(ZJ, &f, 500) != HI_SUCCESS) return -1;
    HI_S32 fd = HI_MPI_VENC_GetFd(ZJ);
    int rc = -1;
    if (fd >= 0) {
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(fd, &rd);
        struct timeval tv = { 0, 500 * 1000 };
        VENC_CHN_STAT_S st;
        if (select(fd + 1, &rd, NULL, NULL, &tv) > 0 && HI_MPI_VENC_Query(ZJ, &st) == HI_SUCCESS && st.u32CurPacks) {
            VENC_STREAM_S s;
            memset(&s, 0, sizeof s);
            s.pstPack = calloc(st.u32CurPacks, sizeof *s.pstPack);
            s.u32PackCount = st.u32CurPacks;
            if (s.pstPack && HI_MPI_VENC_GetStream(ZJ, &s, HI_FALSE) == HI_SUCCESS) {
                size_t n = 0;
                for (HI_U32 i = 0; i < s.u32PackCount; ++i)
                    if (pack_ok(&s.pstPack[i])) n += s.pstPack[i].u32Len - s.pstPack[i].u32Offset;
                unsigned char *b = n ? malloc(n) : NULL;
                if (b) {
                    size_t at = 0;
                    for (HI_U32 i = 0; i < s.u32PackCount; ++i) {
                        const VENC_PACK_S *p = &s.pstPack[i];
                        if (!pack_ok(p)) continue;
                        memcpy(b + at, p->pu8Addr + p->u32Offset, p->u32Len - p->u32Offset);
                        at += p->u32Len - p->u32Offset;
                    }
                    *out = b;
                    *len = at;
                    rc = 0;
                }
                HI_MPI_VENC_ReleaseStream(ZJ, &s);
            }
            free(s.pstPack);
        }
    }
    return rc;
}
