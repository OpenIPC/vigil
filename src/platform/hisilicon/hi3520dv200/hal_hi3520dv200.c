/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hal_hi3520dv200.c — Hi3520DV200 (MPP V2.0.5.1): an NVR, network cameras
 * decoded into the HDMI tiles, and a DVR, analog cameras through a
 * Nextchip NVP6114 or NVP6134 (VI) shown and encoded for recording.
 *
 * Per channel i, network camera:   VDEC chn i -> VPSS grp i -> VO chn i
 * Per analog input n, in channel i: VI -> VPSS grp HI_DVR_VPSS_ANALOG+n -> VO chn i
 *                                   VI -> VENC n (and VPSS grp's PRE0 chn -> VENC HI_DVR_VENC_SUB+n)
 *
 * The decoder takes H.264 only (this SoC has no H.265 decoder) up to
 * 1920x2048; VDEC makes its own picture pool per channel. VPSS runs its channel in auto mode, scaling to the
 * VO channel it is bound to. VO here has no per-channel aspect control, so
 * the VO channel's rectangle is the picture's own place in the tile
 * (aspect_fit), the video layer's black around it; fill and the digital
 * zoom crop the decoded picture in VPSS (HI_MPI_VPSS_SetCropCfg).
 *
 * The output modes, "auto" from the monitor's EDID, the margins, the
 * channels VO refuses to overlap and the UI scaled into the output are as
 * on hi3536dv100 (hal_hi3536dv100.c, docs/platforms/hisilicon.md). The
 * picture presets are the device's CSC (HI_MPI_VO_SetDevCSC), which comes
 * after the video and UI layers are mixed. HDMI sound: AO device 1, which
 * feeds the transmitter (hal_audio_open, below). Talk from the recorder:
 * AI device 0 through a TLV320AIC31 codec, on boards that have one.
 *
 * The zero channel and snapshots read the tiles back from VO
 * (HI_MPI_VO_GetChnFrame), each at its place on the screen
 * (hal_display_grab, below).
 *
 * Analog capture (hi_video_pipe.c, venc_reader.c) starts only when a
 * capture:N camera does (hal_cap_start), each input in its channel's tile
 * like a network camera: an NVR without a decoder chip never runs it. The
 * mode vigild runs (hal_mode_set: analog inputs and their format, IP
 * cameras) decides the capture's plan and the common pools; analog
 * inputs and decoded cameras run together, their VPSS groups numbered
 * apart. 4x AHD 720P25 capture, display and encoding ran on a Xiongmai
 * DVR (NVP6134) through the vendor's chip driver; the rest has not run.
 */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/select.h>

#include "hi_type.h"
#include "hi_common.h"
#include "hi_comm_sys.h"
#include "hi_comm_vb.h"
#include "hi_comm_vdec.h"
#include "hi_comm_vpss.h"
#include "hi_comm_vo.h"
#include "hi_comm_hdmi.h"
#include "hi_comm_aio.h"
#include "mpi_sys.h"
#include "mpi_vb.h"
#include "mpi_vdec.h"
#include "mpi_vpss.h"
#include "mpi_vo.h"
#include "mpi_ai.h"
#include "mpi_ao.h"

#include "aspect.h"
#include "hi_catch.h"
#include "hal.h"
#include "hal_capture.h"
#include "hal_decoder.h"
#include "hal_display.h"
#include "hal_audio.h"
#include "overscan.h"
#include "hi_display.h"
#include "hi_pic.h"
#include "hi_tlv320aic31.h"
#include "hi_dvr_plan.h"
#include "hi_video_pipe.h"
#include "venc_reader.h"
#include "hi_zero.h"
#include "hi_mmz.h"

#define MAX_CH          HI_DVR_MAX_CH       /* tiles: the decoded cameras and the analog inputs */
#define DEC_MAX_W       1920                /* VEDU_H264D_MAX_WIDTH/HEIGHT */
#define DEC_MAX_H       2048
#define SEND_TIMEOUT_MS 20

/* The Mode's budgets (hal_mode.h, hi_dvr_plan.c), with the formats the
 * board's decoder chips take: filled at the first hal_caps(). */
static hal_mode_budget_t g_mode_budget;

/* Not const: audio_in is set by hal_init, when the board has the codec
 * (hi_tlv_present); the mode and the inputs at the first hal_caps(). */
static hal_caps_t g_caps = {
    .name = "hi3520dv200", .mode = &g_mode_budget, .display = 1, .decoder = 1,
    .dec_max_w = DEC_MAX_W, .dec_max_h = DEC_MAX_H,
    .max_channels = MAX_CH,
    .dec_shown_only = 1,                        /* four 1080p decoders at most (hi_dvr_plan.c) */
    .dec_still = 1,                             /* VDEC channel MAX_CH for one keyframe (hal_dec_still) */
    .video_grab = 1,                            /* each VO channel's picture (hal_display_grab) */
    .zoom = 1,                                  /* the VPSS crop and the VO rectangle */
    .margins = 1, .picture = 1,                 /* the output's inner rectangle, VO's device CSC */
    .audio_out = 1,                             /* AO HDMI_AO_DEV into the HDMI transmitter */
    .audio_in = 0,                              /* AI device 0 through a TLV320AIC31, where there is one */
};
static pthread_once_t g_caps_once = PTHREAD_ONCE_INIT;

_Static_assert(HI_DVR_VO_BUFS == HI_DISPLAY_VO_BUFS, "hi_dvr_plan.c counts VO's pictures");

/* What the modules took of the MMZ when they were loaded, KiB: the
 * allocations /proc/media-mem names after them (hifb's frame buffers
 * "hifb_layerN", TDE's "TDE_*", "higo_log"), not the total in use: VB's
 * pools of a vigild that has just exited stay listed for a while. 0 when
 * it cannot be read. */
static unsigned mmz_load_kb(void)
{
    FILE *f = fopen("/proc/media-mem", "r");
    if (!f) return 0;
    char line[256];
    unsigned kb = 0;
    while (fgets(line, sizeof line, f)) {
        const char *len = strstr(line, "length="), *name = strstr(line, "name=\"");
        if (!len || !name) continue;
        name += 6;
        if (!strncmp(name, "hifb", 4) || !strncmp(name, "TDE_", 4) || !strncmp(name, "higo", 4))
            kb += (unsigned)strtoul(len + 7, NULL, 10);
    }
    fclose(f);
    return kb;
}

static void caps_init(void)
{
    unsigned load = mmz_load_kb();
    hi_dvr_mmz_load_set(load);
    fprintf(stderr, "hi3520dv200: the modules hold %u KB of the MMZ%s\n", hi_dvr_mmz_load_kb(),
            load ? "" : " (assumed: /proc/media-mem not read)");
    int n;
    const afe_dev_t *devs = hi_video_pipe_chips(&n);
    hi_dvr_budget(&g_mode_budget, devs, n);
    g_caps.capture = g_mode_budget.analog_inputs;
    g_caps.max_channels = g_mode_budget.channels_max;
}

const hal_caps_t *hal_caps(void)
{
    pthread_once(&g_caps_once, caps_init);
    return &g_caps;
}

/* The mode in force (hal_mode_set); analog 0 before one is told. */
static hal_run_mode_t g_run;

void hal_mode_set(const hal_run_mode_t *m)
{
    g_run = *m;
    if (g_run.analog > HI_DVR_IN_MAX) g_run.analog = HI_DVR_IN_MAX;
}


static struct {
    int        vo_up, vpss_up;
    vg_codec_t codec;                           /* VG_CODEC_NONE: no VDEC */
    vg_rect_t  scr;                             /* the tile on the screen (w 0: none) */
    vg_rect_t  tile;                            /* ... on the output */
    vg_rect_t  out;                             /* the VO channel's rectangle: the picture's place in it */
    int        asp_set;                         /* hal_display_set_aspect said: */
    vg_ratio_t asp;                             /* 0:0 the picture's own size */
    vg_aspect_t how;
    unsigned   pic_w, pic_h;                    /* the decoder's picture (0: none yet) */
    vg_rect_t  zoom;                            /* hal_display_set_zoom's; w == 0: none */
    catch_up_t cu;                              /* hal_dec_catch_up: its VO channel hidden while on */
    int        grp;                             /* the VPSS group shown (the channel's own for a decoder) */
    int        analog;                          /* 1 + the analog input shown here; 0: none */
    int        parked;                          /* 1 + the analog input a decoder (playback) displaced */
} g_ch[MAX_CH];
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
/* The VO channels' lifetime against the borrowers of their pictures (the
 * zero channel, snapshots: HI_MPI_VO_GetChnFrame to ReleaseChnFrame):
 * whatever disables, moves or unbinds a VO channel, or stops the device,
 * takes g_grab_lock before g_lock (vo_lock), so it waits for a borrow in
 * flight, and a borrower holds g_grab_lock until the picture is back,
 * taking g_lock only for a moment inside it. Borrows do not wait for a
 * picture (no timeout), so the wait is one grab's copy at most; g_lock is
 * never held across one. */
static pthread_mutex_t g_grab_lock = PTHREAD_MUTEX_INITIALIZER;

static void vo_lock(void)
{
    pthread_mutex_lock(&g_grab_lock);
    pthread_mutex_lock(&g_lock);
}

static void vo_unlock(void)
{
    pthread_mutex_unlock(&g_lock);
    pthread_mutex_unlock(&g_grab_lock);
}
/* The analog pipeline was started (hal_cap_start). Under g_lock. */
static int g_vi_up;

/* ---- output modes ------------------------------------------------------------ */

static const struct {
    vg_mode_t           m;
    VO_INTF_SYNC_E      sync;
    HI_HDMI_VIDEO_FMT_E fmt;
} k_modes[] = {
    { { 1280, 720, 60 }, VO_OUTPUT_720P60, HI_HDMI_VIDEO_FMT_720P_60 },
    { { 1280, 720, 50 }, VO_OUTPUT_720P50, HI_HDMI_VIDEO_FMT_720P_50 },
    { { 1920, 1080, 60 }, VO_OUTPUT_1080P60, HI_HDMI_VIDEO_FMT_1080P_60 },
    { { 1920, 1080, 50 }, VO_OUTPUT_1080P50, HI_HDMI_VIDEO_FMT_1080P_50 },
    { { 1280, 1024, 60 }, VO_OUTPUT_1280x1024_60, HI_HDMI_VIDEO_FMT_VESA_1280X1024_60 },
    { { 1440, 900, 60 }, VO_OUTPUT_1440x900_60, HI_HDMI_VIDEO_FMT_VESA_1440X900_60 },
};
#define N_MODES (int)(sizeof k_modes / sizeof k_modes[0])

static unsigned g_sw, g_sh;                     /* the screen: the UI's and the tiles' coordinates */
static int g_mode = -1;                         /* k_modes[] in force */
static vg_margins_t g_margins;
static vg_rect_t g_inner;                       /* what they leave of the output: the screen goes there */
static void picture_apply(void);
static void tile_place(int ch);

static int mode_index(const vg_mode_t *m)
{
    for (int i = 0; i < N_MODES; ++i)
        if (k_modes[i].m.w == m->w && k_modes[i].m.h == m->h && k_modes[i].m.hz == m->hz) return i;
    return -1;
}

static int sink_mode(int log)
{
    HI_HDMI_SINK_CAPABILITY_S cap;
    if (hi_display_hdmi_sink(&cap) < 0 || !cap.bConnected || !cap.bIsRealEDID) return -1;
    for (int i = 0; i < N_MODES; ++i)
        if (k_modes[i].fmt == cap.enNativeVideoFormat) return i;
    if (log) fprintf(stderr, "hi3520dv200: the monitor's own mode (HDMI format %d) is not one this board drives\n",
                     (int)cap.enNativeVideoFormat);
    return -1;
}

static int output_up(int mode)
{
    const vg_mode_t *m = &k_modes[mode].m;
    if (hi_display_vo_start(VO_INTF_HDMI, k_modes[mode].sync, m->w, m->h) < 0) return -1;
    g_mode = mode;
    g_inner = overscan_inner(m->w, m->h, &g_margins, 2);
    for (int ch = 0; ch < MAX_CH; ++ch)
        if (g_ch[ch].scr.w) tile_place(ch);
    picture_apply();
    hi_display_hdmi_start(k_modes[mode].fmt, 1);
    hi_ui_place(m->w, m->h, g_inner.x, g_inner.y, (unsigned)g_inner.w, (unsigned)g_inner.h);
    return 0;
}

int hal_init(unsigned w, unsigned h, const vg_mode_t *out)
{
    /* u32MaxPoolCnt MUST be the vendor's 128: libmpi indexes pool storage
     * past the configured astCommPool[] entries. The common pools follow
     * the mode (hi_dvr_pools): VPSS's histogram buffers, the analog
     * inputs' pictures (VI's, held by VPSS and the encoder at once) and
     * their sub-streams' quarter pictures, the decoders' VPSS pictures.
     * The decoders make their own picture pools (VDEC creates and
     * destroys them with the channel, hi_common.h). */
    (void)hal_caps();
    afe_plan_t plan;
    hi_dvr_vi_t vi;
    int analog = g_run.analog > 0 && hi_video_pipe_plan(&g_run, &plan, &vi) == 0;
    hi_dvr_pool_t pools[HI_DVR_POOLS];
    int np = hi_dvr_pools(analog ? &vi : NULL, g_run.ip, pools);
    VB_CONF_S vb;
    memset(&vb, 0, sizeof vb);
    vb.u32MaxPoolCnt = 128;
    uint64_t total = 0;
    for (int i = 0; i < np; ++i) {
        vb.astCommPool[i].u32BlkSize = pools[i].size;
        vb.astCommPool[i].u32BlkCnt = pools[i].count;
        total += (uint64_t)pools[i].size * pools[i].count;
    }
    fprintf(stderr, "hi3520dv200: mode %d analog%s%s + %d IP: %d common pools, %llu KB; the mode's MMZ %llu KB\n",
            g_run.analog, analog ? " at " : "", analog ? hi_dvr_class(g_run.afmt) : "", g_run.ip, np,
            (unsigned long long)(total >> 10), (unsigned long long)hi_dvr_mode_mmz_kb(&g_run));
    if (hi_display_sys_start(&vb) < 0) return -1;
    g_caps.audio_in = hi_tlv_present();
    g_sw = w;
    g_sh = h;
    vg_mode_t screen = { w, h, 60 }, want = out ? *out : screen;
    int mode = -1;
    hi_display_hdmi_open();
    if (!want.w) {
        for (int i = 0; i < 15 && (mode = sink_mode(i == 14)) < 0; ++i)
            nanosleep(&(struct timespec){ 0, 100 * 1000 * 1000 }, NULL);
        if (mode < 0) fprintf(stderr, "hi3520dv200: no mode from the monitor, %ux%u@60\n", w, h);
    } else if ((mode = mode_index(&want)) < 0) {
        fprintf(stderr, "hi3520dv200: no output mode %ux%u@%u, %ux%u@60\n", want.w, want.h, want.hz, w, h);
    }
    if (mode < 0 && (mode = mode_index(&screen)) < 0) {
        fprintf(stderr, "hi3520dv200: no output mode for a %ux%u screen\n", w, h);
        hi_display_stop();
        return -1;
    }
    if (output_up(mode) < 0) {
        hi_display_stop();
        return -1;
    }
    fprintf(stderr, "hi3520dv200: display %ux%u@%u on HDMI, screen %ux%u\n", k_modes[mode].m.w,
            k_modes[mode].m.h, k_modes[mode].m.hz, w, h);
    return 0;
}

static int g_keep_screen;

/* hifb keeps its picture while VO runs: VO is left running. */
void hal_keep_screen(void) { g_keep_screen = 1; }

void hal_shutdown(void)
{
    for (int i = 0; i < MAX_CH; ++i) {
        hal_dec_close(i);
        hal_display_clear_tile(i);
    }
    if (g_vi_up) {
        for (int i = 0; i < HI_DVR_IN_MAX; ++i) {
            hal_cap_sub_stop(i);
            hal_cap_stop(i);
        }
        hi_video_pipe_stop();
    }
    if (!g_keep_screen) hi_display_stop();
}

/* ---- display ------------------------------------------------------------- */

static int overlap(const vg_rect_t *a, const vg_rect_t *b)
{
    return a->x < b->x + b->w && b->x < a->x + a->w && a->y < b->y + b->h && b->y < a->y + a->h;
}

/* The picture's ratio (the core's, else the decoder's), 0:0 not known. */
static vg_ratio_t pic_ratio(int ch)
{
    return g_ch[ch].asp.w ? g_ch[ch].asp : (vg_ratio_t){ g_ch[ch].pic_w, g_ch[ch].pic_h };
}

/* Where the picture goes on the output and which part of the decoded
 * picture it shows (crop.w 0: all of it): fit's rectangle inside the tile,
 * or the whole tile for stretch and fill (fill's crop the middle at the
 * tile's shape), each narrowed by a digital zoom. VO's rectangles are
 * multiples of 2, VPSS's crop of 4. */
static void geom(int ch, vg_rect_t *out, vg_rect_t *crop)
{
    const vg_rect_t *t = &g_ch[ch].tile;
    vg_aspect_t how = g_ch[ch].asp_set ? g_ch[ch].how : VG_ASPECT_FIT;
    vg_ratio_t a = pic_ratio(ch);
    vg_rect_t rel = { 0, 0, t->w, t->h }, w = rel, c = { 0, 0, 0, 0 };
    if (how == VG_ASPECT_FIT && a.w) w = aspect_fit(&rel, a, 2);
    if (g_ch[ch].pic_w && how == VG_ASPECT_FILL)
        c = aspect_crop(g_ch[ch].pic_w, g_ch[ch].pic_h, g_ch[ch].asp, (unsigned)t->w, (unsigned)t->h, 4);
    if (g_ch[ch].pic_w && aspect_zoomed(&g_ch[ch].zoom)) {
        vg_rect_t full = c.w ? c : (vg_rect_t){ 0, 0, (int)g_ch[ch].pic_w, (int)g_ch[ch].pic_h };
        vg_rect_t zw, zc;
        if (aspect_zoom(&rel, &w, &full, &g_ch[ch].zoom, 4, &zw, &zc)) {
            w = zw;
            c = zc;
        }
    }
    *out = (vg_rect_t){ t->x + w.x, t->y + w.y, w.w & ~1, w.h & ~1 };
    *crop = c;
}

/* VPSS's crop for the picture (the middle in fill, a zoom's part). g_lock held. */
static void grp_crop(int ch, const vg_rect_t *c)
{
    if (!g_ch[ch].vpss_up) return;
    VPSS_CROP_INFO_S ci;
    memset(&ci, 0, sizeof ci);
    ci.enCropCoordinate = VPSS_CROP_ABS_COOR;
    ci.enCapSel = VPSS_CAPSEL_BOTH;
    if (c->w && (c->w != (int)g_ch[ch].pic_w || c->h != (int)g_ch[ch].pic_h)) {
        ci.bEnable = HI_TRUE;
        ci.stCropRect = (RECT_S){ c->x, c->y, (HI_U32)c->w, (HI_U32)c->h };
    }
    HI_S32 rc = HI_MPI_VPSS_SetCropCfg(g_ch[ch].grp, &ci);
    if (rc != HI_SUCCESS) fprintf(stderr, "hi3520dv200: VPSS_SetCropCfg(%d) 0x%x\n", g_ch[ch].grp, rc);
}

/* VO channel ch at g_ch[ch].out, enabled. VO refuses a channel whose
 * rectangle overlaps an enabled one, and the core moves a layout's tiles
 * one by one: one in the way is switched off, still wanted (scr set), and
 * on again once its place is free (tiles_settle). g_lock held. */
static int chn_put(int ch)
{
    for (int j = 0; j < MAX_CH; ++j) {
        if (j == ch || !g_ch[j].vo_up || !overlap(&g_ch[ch].out, &g_ch[j].out)) continue;
        HI_MPI_VO_DisableChn(HI_DISPLAY_VO_LAYER, j);
        g_ch[j].vo_up = 0;
    }
    VO_CHN_ATTR_S va;
    memset(&va, 0, sizeof va);
    va.stRect = (RECT_S){ g_ch[ch].out.x, g_ch[ch].out.y, (HI_U32)g_ch[ch].out.w, (HI_U32)g_ch[ch].out.h };
    HI_S32 rc = HI_MPI_VO_SetChnAttr(HI_DISPLAY_VO_LAYER, ch, &va);
    if (rc != HI_SUCCESS) {
        fprintf(stderr, "hi3520dv200: VO_SetChnAttr(%d) 0x%x\n", ch, rc);
        return -1;
    }
    if (!g_ch[ch].vo_up && (rc = HI_MPI_VO_EnableChn(HI_DISPLAY_VO_LAYER, ch)) != HI_SUCCESS) {
        fprintf(stderr, "hi3520dv200: VO_EnableChn(%d) 0x%x\n", ch, rc);
        return -1;
    }
    g_ch[ch].vo_up = 1;
    if (g_ch[ch].cu.on) HI_MPI_VO_ChnHide(HI_DISPLAY_VO_LAYER, ch);
    return 0;
}

/* The tile's rectangles from its place on the screen and the output. */
static void tile_geom(int ch)
{
    vg_rect_t t = overscan_map(&g_ch[ch].scr, g_sw, g_sh, &g_inner, 2);
    t.w &= ~1;
    t.h &= ~1;
    g_ch[ch].tile = t;
    vg_rect_t c;
    geom(ch, &g_ch[ch].out, &c);
    grp_crop(ch, &c);
}

static void tiles_settle(void)
{
    for (int k = 0; k < MAX_CH; ++k) {
        if (!g_ch[k].scr.w || g_ch[k].vo_up) continue;
        tile_geom(k);
        int free_ = 1;
        for (int j = 0; j < MAX_CH && free_; ++j)
            if (j != k && g_ch[j].vo_up && overlap(&g_ch[k].out, &g_ch[j].out)) free_ = 0;
        if (free_) chn_put(k);
    }
}

/* The tile placed again: its rectangles, the VO channel. g_lock held. */
static void tile_place(int ch)
{
    tile_geom(ch);
    chn_put(ch);
    tiles_settle();
}

int hal_display_set_tile(int ch, const vg_rect_t *r)
{
    if (ch < 0 || ch >= MAX_CH || r->w <= 0 || r->h <= 0) return -1;
    vo_lock();
    g_ch[ch].scr = *r;
    tile_place(ch);
    int rc = g_ch[ch].vo_up ? 0 : -1;
    vo_unlock();
    return rc;
}

void hal_display_clear_tile(int ch)
{
    if (ch < 0 || ch >= MAX_CH) return;
    vo_lock();
    g_ch[ch].scr = (vg_rect_t){ 0, 0, 0, 0 };
    if (g_ch[ch].vo_up) HI_MPI_VO_DisableChn(HI_DISPLAY_VO_LAYER, ch);
    g_ch[ch].vo_up = 0;
    tiles_settle();
    vo_unlock();
}

void hal_display_set_aspect(int ch, unsigned w, unsigned h, vg_aspect_t how)
{
    if (ch < 0 || ch >= MAX_CH) return;
    vo_lock();
    g_ch[ch].asp_set = 1;
    g_ch[ch].asp = w && h ? (vg_ratio_t){ w, h } : (vg_ratio_t){ 0, 0 };
    g_ch[ch].how = how;
    if (g_ch[ch].scr.w) tile_place(ch);
    vo_unlock();
}

void hal_display_set_zoom(int ch, const vg_rect_t *z)
{
    if (ch < 0 || ch >= MAX_CH) return;
    vo_lock();
    g_ch[ch].zoom = aspect_zoomed(z) ? *z : (vg_rect_t){ 0, 0, 0, 0 };
    if (g_ch[ch].scr.w) tile_place(ch);
    vo_unlock();
}

/* ---- decoder --------------------------------------------------------------- */

/* Channel ch's pictures on screen again. g_lock held. */
static void catch_show(int ch)
{
    g_ch[ch].cu.on = 0;
    if (g_ch[ch].vo_up) HI_MPI_VO_ChnShow(HI_DISPLAY_VO_LAYER, ch);
}

static void catch_check(int ch)
{
    if (!g_ch[ch].cu.on) return;
    pthread_mutex_lock(&g_lock);
    if (hi_catch_done(ch, &g_ch[ch].cu)) catch_show(ch);
    pthread_mutex_unlock(&g_lock);
}

int hal_display_settling(int ch)
{
    if (ch < 0 || ch >= MAX_CH) return 0;
    catch_check(ch);
    return g_ch[ch].cu.on != 0;
}

static void dec_teardown(int ch)
{
    if (g_ch[ch].cu.on) catch_show(ch);
    if (g_ch[ch].codec != VG_CODEC_NONE) {
        MPP_CHN_S vdec = { .enModId = HI_ID_VDEC, .s32DevId = 0, .s32ChnId = ch };
        MPP_CHN_S vpss = { .enModId = HI_ID_VPSS, .s32DevId = ch, .s32ChnId = 0 };
        HI_MPI_SYS_UnBind(&vdec, &vpss);
        HI_MPI_VDEC_StopRecvStream(ch);
        HI_MPI_VDEC_DestroyChn(ch);
        g_ch[ch].codec = VG_CODEC_NONE;
    }
    if (g_ch[ch].vpss_up && !g_ch[ch].analog) {  /* an analog input's group is the pipeline's */
        MPP_CHN_S vpss = { .enModId = HI_ID_VPSS, .s32DevId = ch, .s32ChnId = 0 };
        MPP_CHN_S vo   = { .enModId = HI_ID_VOU, .s32DevId = HI_DISPLAY_VO_LAYER, .s32ChnId = ch };
        HI_MPI_SYS_UnBind(&vpss, &vo);
        HI_MPI_VPSS_StopGrp(ch);
        HI_MPI_VPSS_DisableChn(ch, 0);
        HI_MPI_VPSS_DestroyGrp(ch);
        g_ch[ch].vpss_up = 0;
    }
}

static int analog_show(int in, int ch);
static void analog_park(int ch);
static void analog_unpark(int ch);

void hal_dec_close(int ch)
{
    if (ch < 0 || ch >= MAX_CH) return;
    vo_lock();
    dec_teardown(ch);
    analog_unpark(ch);
    vo_unlock();
}

/* The decoders draw from the common pools: no heap of their own to count. */


void hal_dec_stats(hal_dec_stats_t *out)
{
    *out = (hal_dec_stats_t){ 0, HI_DVR_IP_MAX, -1, -1 };
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_CH; ++i) out->open += g_ch[i].codec != VG_CODEC_NONE;
    pthread_mutex_unlock(&g_lock);
}

/* A still decoded on the side (hal_dec_still) and a tile's decoder made:
 * one after the other, so the still's count of the decoders open holds
 * while it takes pictures from the common pools. */
static pthread_mutex_t g_still_lock = PTHREAD_MUTEX_INITIALIZER;

int hal_dec_open(int ch, vg_codec_t codec, const vg_stream_info_t *si)
{
    if (ch < 0 || ch >= MAX_CH || codec != VG_CODEC_H264) return -1;     /* no H.265 decoder on this SoC */
    if (si->width > DEC_MAX_W || si->height > DEC_MAX_H) return -1;
    HI_S32 rc;
    pthread_mutex_lock(&g_still_lock);
    vo_lock();
    dec_teardown(ch);
    analog_park(ch);

    VPSS_GRP_ATTR_S ga;
    memset(&ga, 0, sizeof ga);
    ga.u32MaxW = (si->width + 15) & ~15u;
    ga.u32MaxH = (si->height + 15) & ~15u;
    ga.enPixFmt = PIXEL_FORMAT_YUV_SEMIPLANAR_420;
    ga.enDieMode = VPSS_DIE_MODE_NODIE;
    if ((rc = HI_MPI_VPSS_CreateGrp(ch, &ga)) != HI_SUCCESS) {
        fprintf(stderr, "hi3520dv200: VPSS_CreateGrp(%d) 0x%x\n", ch, rc);
        goto fail;
    }
    g_ch[ch].vpss_up = 1;
    g_ch[ch].grp = ch;
    g_ch[ch].pic_w = si->width;
    g_ch[ch].pic_h = si->height;
    VPSS_CHN_ATTR_S ca;
    memset(&ca, 0, sizeof ca);
    MPP_CHN_S vpss = { .enModId = HI_ID_VPSS, .s32DevId = ch, .s32ChnId = 0 };
    MPP_CHN_S vo   = { .enModId = HI_ID_VOU, .s32DevId = HI_DISPLAY_VO_LAYER, .s32ChnId = ch };
    if ((rc = HI_MPI_VPSS_SetChnAttr(ch, 0, &ca)) != HI_SUCCESS ||
        (rc = HI_MPI_VPSS_EnableChn(ch, 0)) != HI_SUCCESS ||
        (rc = HI_MPI_VPSS_StartGrp(ch)) != HI_SUCCESS ||
        (rc = HI_MPI_SYS_Bind(&vpss, &vo)) != HI_SUCCESS) {
        fprintf(stderr, "hi3520dv200: VPSS %d start 0x%x\n", ch, rc);
        goto fail;
    }
    if (g_ch[ch].scr.w) tile_place(ch);         /* the new picture's shape */

    VDEC_CHN_ATTR_S a;
    memset(&a, 0, sizeof a);
    a.enType = PT_H264;
    /* Half a raw picture: the stream buffer the decoder takes at least. */
    a.u32BufSize = hi_dvr_dec_stream_buf(si->width, si->height);
    a.u32Priority = 5;
    a.u32PicWidth = si->width;
    a.u32PicHeight = si->height;
    a.stVdecVideoAttr.enMode = VIDEO_MODE_FRAME;
    a.stVdecVideoAttr.u32RefFrameNum = si->refs ? si->refs : 1;
    a.stVdecVideoAttr.s32SupportBFrame = 0;
    if ((rc = HI_MPI_VDEC_CreateChn(ch, &a)) != HI_SUCCESS) {
        fprintf(stderr, "hi3520dv200: VDEC_CreateChn(%d) %ux%u: 0x%x\n", ch, si->width, si->height, rc);
        goto fail;
    }
    g_ch[ch].codec = codec;
    /* Before the stream starts: one picture kept shown (the driver's
     * default is 2, a 1080p picture each, "VdecN_Vdh"), as
     * hi_dvr_mmz_bytes counts it. Its stream splitter's buffer stays the
     * driver's raw picture: anything smaller is refused (0xa0058003). */
    VDEC_PRTCL_PARAM_S pp;
    if ((rc = HI_MPI_VDEC_GetPrtclParam(ch, &pp)) == HI_SUCCESS) {
        pp.s32DisplayFrameNum = HI_DVR_DEC_SHOWN;
        rc = HI_MPI_VDEC_SetPrtclParam(ch, &pp);
    }
    if (rc != HI_SUCCESS) fprintf(stderr, "hi3520dv200: VDEC_SetPrtclParam(%d): 0x%x\n", ch, rc);
    /* Live view: the newest picture, late ones dropped. */
    HI_MPI_VDEC_SetChnPrevMode(ch, HI_TRUE);
    MPP_CHN_S vdec = { .enModId = HI_ID_VDEC, .s32DevId = 0, .s32ChnId = ch };
    if ((rc = HI_MPI_SYS_Bind(&vdec, &vpss)) != HI_SUCCESS ||
        (rc = HI_MPI_VDEC_StartRecvStream(ch)) != HI_SUCCESS) {
        fprintf(stderr, "hi3520dv200: VDEC %d start 0x%x\n", ch, rc);
        goto fail;
    }
    vo_unlock();
    pthread_mutex_unlock(&g_still_lock);
    fprintf(stderr, "hi3520dv200: decoder %d: H.264 %ux%u, %u refs\n", ch, si->width, si->height, a.stVdecVideoAttr.u32RefFrameNum);
    return 0;
fail:
    dec_teardown(ch);
    analog_unpark(ch);
    vo_unlock();
    pthread_mutex_unlock(&g_still_lock);
    return -1;
}

int hal_dec_send(int ch, const vg_au_t *au)
{
    if (ch < 0 || ch >= MAX_CH || g_ch[ch].codec == VG_CODEC_NONE) return -1;
    VDEC_STREAM_S s = { .pu8Addr = (HI_U8 *)au->data, .u32Len = (HI_U32)au->len, .u64PTS = au->pts_us };
    HI_S32 rc = HI_MPI_VDEC_SendStream_TimeOut(ch, &s, SEND_TIMEOUT_MS);
    catch_check(ch);
    return rc == HI_SUCCESS ? 0 : -1;
}

void hal_dec_catch_up(int ch, int on)
{
    if (ch < 0 || ch >= MAX_CH) return;
    pthread_mutex_lock(&g_lock);
    if (!on) {
        catch_up_end(&g_ch[ch].cu);
    } else if (g_ch[ch].codec != VG_CODEC_NONE) {
        HI_S32 rc = g_ch[ch].vo_up ? HI_MPI_VO_ChnHide(HI_DISPLAY_VO_LAYER, ch) : HI_SUCCESS;
        if (rc == HI_SUCCESS) catch_up_begin(&g_ch[ch].cu, hi_catch_now());
        else fprintf(stderr, "hi3520dv200: VO_ChnHide(%d) 0x%x: the pictures of the past show\n", ch, rc);
    }
    pthread_mutex_unlock(&g_lock);
    if (!on) catch_check(ch);
}

void hal_dec_reset(int ch)
{
    if (ch < 0 || ch >= MAX_CH || g_ch[ch].codec == VG_CODEC_NONE) return;
    HI_MPI_VDEC_StopRecvStream(ch);
    HI_MPI_VDEC_ResetChn(ch);
    HI_MPI_VDEC_StartRecvStream(ch);
}

/* ---- analog capture: started by the first capture:N camera ------------------- */

/* Input `in`'s VPSS group into channel `ch`'s VO tile, placed as a
 * decoder's picture is. Under g_lock. */
static int analog_show(int in, int ch)
{
    int grp = hi_video_pipe_grp(in);
    if (grp < 0 || ch < 0 || ch >= MAX_CH) return -1;
    if (g_ch[ch].analog) return g_ch[ch].analog == in + 1 ? 0 : -1;
    /* A decoder (playback) has the tile: the input goes back when it closes. */
    if (g_ch[ch].codec != VG_CODEC_NONE) {
        g_ch[ch].parked = in + 1;
        return 0;
    }
    MPP_CHN_S vpss = { .enModId = HI_ID_VPSS, .s32DevId = grp, .s32ChnId = 0 };
    MPP_CHN_S vo = { .enModId = HI_ID_VOU, .s32DevId = HI_DISPLAY_VO_LAYER, .s32ChnId = ch };
    HI_S32 rc = HI_MPI_SYS_Bind(&vpss, &vo);
    if (rc != HI_SUCCESS) {
        fprintf(stderr, "hi3520dv200: input %d to tile %d: 0x%x\n", in, ch, rc);
        return -1;
    }
    unsigned w, h;
    hi_video_pipe_size(&w, &h);
    g_ch[ch].analog = in + 1;
    g_ch[ch].grp = grp;
    g_ch[ch].vpss_up = 1;
    g_ch[ch].pic_w = w;                         /* the pipeline's capture */
    g_ch[ch].pic_h = h;
    if (g_ch[ch].scr.w) tile_place(ch);
    return 0;
}

/* The input's group off VO channel `ch` (its tile stays wanted). Under g_lock. */
static void analog_unbind(int ch)
{
    MPP_CHN_S vpss = { .enModId = HI_ID_VPSS, .s32DevId = g_ch[ch].grp, .s32ChnId = 0 };
    MPP_CHN_S vo = { .enModId = HI_ID_VOU, .s32DevId = HI_DISPLAY_VO_LAYER, .s32ChnId = ch };
    HI_MPI_SYS_UnBind(&vpss, &vo);
    if (g_ch[ch].vo_up) HI_MPI_VO_DisableChn(HI_DISPLAY_VO_LAYER, ch);
    g_ch[ch].vo_up = g_ch[ch].vpss_up = g_ch[ch].analog = 0;
    g_ch[ch].pic_w = g_ch[ch].pic_h = 0;
}

/* A decoder opens on a channel that shows an analog input (playback
 * borrows the live view's channels, channels_lend): the input leaves the
 * VO channel to it until the decoder closes. Under g_lock. */
static void analog_park(int ch)
{
    if (!g_ch[ch].analog) return;
    int in = g_ch[ch].analog;
    analog_unbind(ch);
    g_ch[ch].parked = in;
}

static void analog_unpark(int ch)
{
    int in = g_ch[ch].parked;
    g_ch[ch].parked = 0;
    if (in && g_vi_up && analog_show(in - 1, ch) < 0)
        fprintf(stderr, "hi3520dv200: input %d back to tile %d failed\n", in, ch);
}

/* Input `in`'s picture off its tile. Under g_lock. */
static void analog_hide(int in)
{
    for (int ch = 0; ch < MAX_CH; ++ch) {
        if (g_ch[ch].parked == in + 1) g_ch[ch].parked = 0;
        if (g_ch[ch].analog != in + 1) continue;
        analog_unbind(ch);
        tiles_settle();
    }
}

/* The pipeline up for the mode in force, once. Under g_lock. */
static int pipe_up(void)
{
    if (g_vi_up) return 0;
    hal_run_mode_t m = g_run;
    if (m.analog < 1) {
        /* No mode told (a build that predates hal_mode_set's caller):
         * every input at the platform's format. */
        m.analog = g_mode_budget.analog_inputs;
        m.afmt = g_mode_budget.analog_fmt;
    }
    /* A private pool before any VENC call, as the vendor's sample_venc
     * does; registering it with libmpi is what matters: no block of it
     * was ever taken (/proc/umap/vb, the vendor's 768 KiB x 10 free for
     * hours), so the smallest (HI_DVR_VENC_REG_*). Once: a pool stays
     * registered after a failed start. */
    static int pool;
    if (!pool && HI_MPI_VB_CreatePool(HI_DVR_VENC_REG_BLK, HI_DVR_VENC_REG_CNT, NULL) == VB_INVALID_POOLID)
        fprintf(stderr, "hi3520dv200: VB_CreatePool failed (VENC may fail)\n");
    pool = 1;
    if (hi_video_pipe_start(&m, m.sub) < 0) {
        fprintf(stderr, "hi3520dv200: video pipeline failed\n");
        hi_video_pipe_stop();                   /* what it got as far as */
        return -1;
    }
    g_vi_up = 1;
    return 0;
}

int hal_cap_start(int in, int ch, hal_cap_cb cb, void *user)
{
    vo_lock();
    if (g_run.analog > 0 && in >= g_run.analog) {
        fprintf(stderr, "hi3520dv200: capture:%d refused: the mode has %d analog inputs\n", in, g_run.analog);
        vo_unlock();
        return -1;
    }
    if (pipe_up() < 0 || analog_show(in, ch) < 0) {
        vo_unlock();
        return -1;
    }
    int ve = hi_video_pipe_venc(in);
    vo_unlock();
    if (ve < 0 || venc_reader_start(ve, cb, user) < 0) {
        vo_lock();
        analog_hide(in);
        vo_unlock();
        return -1;
    }
    return 0;
}

void hal_cap_stop(int in)
{
    if (in < 0 || in >= HI_DVR_IN_MAX) return;
    venc_reader_stop(in);
    vo_lock();
    analog_hide(in);
    vo_unlock();
}

int hal_cap_sub_start(int in, hal_cap_cb cb, void *user)
{
    if (in < 0 || in >= HI_DVR_IN_MAX) return -1;
    vo_lock();
    int ve = pipe_up() == 0 ? hi_video_pipe_sub_start(in) : -1;
    vo_unlock();
    if (ve < 0) return -1;
    if (venc_reader_start(ve, cb, user) < 0) {
        vo_lock();
        hi_video_pipe_sub_stop(in);
        vo_unlock();
        return -1;
    }
    return 0;
}

void hal_cap_sub_stop(int in)
{
    if (in < 0 || in >= HI_DVR_IN_MAX) return;
    venc_reader_stop(HI_DVR_VENC_SUB + in);
    vo_lock();
    if (g_vi_up) hi_video_pipe_sub_stop(in);
    vo_unlock();
}

int hal_cap_force_idr(int in, int sub)
{
    if (in < 0 || in >= HI_DVR_IN_MAX) return -1;
    return venc_reader_force_idr(sub ? HI_DVR_VENC_SUB + in : hi_video_pipe_venc(in));
}

void hal_cap_status(int in, hal_cap_status_t *st) { hi_video_pipe_status(in, st); }

unsigned hal_analog_caps(int in) { return hi_video_pipe_analog_caps(in); }
unsigned hal_coax_cmds(int in) { return hi_video_pipe_coax_cmds(in); }
int hal_coax_protocol(int in, const char *proto, char *now, unsigned cap)
{
    return hi_video_pipe_coax_protocol(in, proto, now, cap);
}
int hal_coax_send(int in, int cmd) { return hi_video_pipe_coax_send(in, cmd); }
int hal_pic_set(int in, int which, int value) { return hi_video_pipe_pic_set(in, which, value); }
/* The signal kind stays the one its set-up voted for (hi_video_pipe.c):
 * not chosen per input here yet. */
unsigned hal_signal_caps(int in) { (void)in; return 0; }
int hal_signal_now(int in) { (void)in; return HAL_SIG_AUTO; }
int hal_signal_set(int in, int sig) { (void)in; (void)sig; return -1; }

int hal_cap_signal(int in)
{
    hal_cap_status_t st;
    hi_video_pipe_status(in, &st);
    if (st.known) return st.signal;
    int ve = g_vi_up ? hi_video_pipe_venc(in) : -1;
    return ve >= 0 && venc_reader_active(ve);
}

int hal_cap_jpeg(int in, unsigned char **jpeg, size_t *len, int timeout_ms)
{
    *jpeg = NULL;
    *len = 0;
    return g_vi_up ? hi_video_pipe_jpeg(in, jpeg, len, timeout_ms) : -1;
}

/* ---- output mode ------------------------------------------------------------------- */

int hal_display_modes(vg_mode_t *out, int max)
{
    int n = 0;
    for (int i = 0; i < N_MODES && n < max; ++i) out[n++] = k_modes[i].m;
    return n;
}

void hal_display_mode(vg_mode_t *cur) { *cur = g_mode >= 0 ? k_modes[g_mode].m : (vg_mode_t){ 0, 0, 0 }; }

int hal_display_preferred(vg_mode_t *m)
{
    int i = sink_mode(0);
    if (i < 0) return -1;
    *m = k_modes[i].m;
    return 0;
}

static int switch_to(int mode)
{
    hi_zero_vo(0);                  /* WBC off before the device (the SDK's order) */
    hi_display_hdmi_stop();
    for (int ch = 0; ch < MAX_CH; ++ch) {
        if (!g_ch[ch].vo_up) continue;
        HI_MPI_VO_DisableChn(HI_DISPLAY_VO_LAYER, ch);
        g_ch[ch].vo_up = 0;
    }
    hi_display_vo_stop();
    int rc = output_up(mode);
    if (rc == 0) hi_zero_vo(1);
    return rc;
}

int hal_display_set_mode(const vg_mode_t *m)
{
    int mode = mode_index(m);
    if (mode < 0 || !g_sw) return -1;
    vo_lock();
    if (mode == g_mode) {
        vo_unlock();
        return 0;
    }
    int old = g_mode, rc;
    if (old < 0) {
        rc = output_up(mode);
    } else if ((rc = switch_to(mode)) < 0 && switch_to(old) < 0) {
        fprintf(stderr, "hi3520dv200: could not go back to %ux%u@%u either: no output until a mode starts\n",
                k_modes[old].m.w, k_modes[old].m.h, k_modes[old].m.hz);
        hi_display_hdmi_stop();
        hi_display_vo_stop();
        g_mode = -1;
    }
    int now = g_mode;
    vo_unlock();
    if (now >= 0)
        fprintf(stderr, "hi3520dv200: display %ux%u@%u%s\n", k_modes[now].m.w, k_modes[now].m.h,
                k_modes[now].m.hz, rc < 0 ? " (the new mode failed)" : "");
    return rc;
}

/* ---- the zero channel: the video layer read back -------------------------------- */

/*
 * Each tile is read from its VO channel (HI_MPI_VO_GetChnFrame: the
 * picture VO shows there, which VPSS has scaled to the channel's
 * rectangle and cropped for fill or a zoom) and drawn where that
 * rectangle is on the screen. It is asked for only while the zero
 * channel has a viewer; otherwise nothing is read, and nothing is set up
 * for it either (hal_display_grab_keep is a no-op).
 *
 * VO's writeback (WBC), the whole video layer in one frame, is not used:
 * on MPP V2.0.5.1 HI_MPI_VO_SetWbcAttr refuses any size above 720x576
 * (HI_ERR_VO_ILLEGAL_PARAM for 1280x720 and 1920x1080), which would show a
 * 1280x720 screen's tiles at half their resolution or less.
 *
 * The frames are SP420 with V before U (NV21), drawn by hi_pic.c, as on
 * hi3536dv100.
 */
#define STILL_NAP_MS 20


void hal_display_grab_keep(int on) { (void)on; }

/* A frame VO lent, mapped for reading: SP420 only. HI_MPI_SYS_Mmap is the
 * one mapping this SDK's libmpi exports (no cached one): uncached, so
 * hi_pic reads each row once, whole. */
typedef struct {
    unsigned char *my, *mc;
    HI_U32 ly, lc;
    hi_sp420_t p;
} vo_map_t;

static int vo_map(const VIDEO_FRAME_S *v, vo_map_t *m)
{
    memset(m, 0, sizeof *m);
    unsigned w = v->u32Width & ~1u, h = v->u32Height & ~1u;
    if (v->enPixelFormat != PIXEL_FORMAT_YUV_SEMIPLANAR_420 || w < 2 || h < 2 || !v->u32PhyAddr[0] ||
        !v->u32PhyAddr[1] || v->u32Stride[0] < w || v->u32Stride[1] < w) {
        static int told;
        if (!told++)
            fprintf(stderr, "hi3520dv200: zero channel: VO gives format %d %ux%u, not SP420\n", v->enPixelFormat,
                    v->u32Width, v->u32Height);
        return -1;
    }
    m->ly = v->u32Stride[0] * h;
    m->lc = v->u32Stride[1] * (h / 2);
    m->my = HI_MPI_SYS_Mmap(v->u32PhyAddr[0], m->ly);
    m->mc = m->my ? HI_MPI_SYS_Mmap(v->u32PhyAddr[1], m->lc) : NULL;
    if (!m->mc) {
        if (m->my) HI_MPI_SYS_Munmap(m->my, m->ly);
        static int told;
        if (!told++) fprintf(stderr, "hi3520dv200: zero channel: HI_MPI_SYS_Mmap failed\n");
        return -1;
    }
    m->p = (hi_sp420_t){ m->my, m->mc, w, h, v->u32Stride[0], v->u32Stride[1] };
    return 0;
}

static void vo_unmap(vo_map_t *m)
{
    HI_MPI_SYS_Munmap(m->my, m->ly);
    HI_MPI_SYS_Munmap(m->mc, m->lc);
}

/* A picture decoded on the side (hal_decoder.h): VDEC channel MAX_CH,
 * past the tiles', created for the keyframe, bound to nothing, its picture
 * taken with HI_MPI_VDEC_GetImage_TimeOut, copied and the channel
 * destroyed before this returns. Its pictures come from the MMZ as a
 * tile's decoder's do (VDEC's own, no common pool): only while fewer than
 * HI_DVR_IP_MAX decoders are open, and where the mode left no room for
 * them VDEC_CreateChn refuses it and this returns its error. This SDK's
 * VDEC_STREAM_S has no end-of-stream flag; in frame mode the picture comes
 * out without the next one. Not run on a board yet. */
#define STILL_CHN MAX_CH

int hal_dec_still(vg_codec_t codec, const vg_stream_info_t *si, const vg_au_t *key, unsigned shrink, int timeout_ms,
                  hal_pic_t *pic, char *why, size_t cap)
{
    if (codec != VG_CODEC_H264) {
        snprintf(why, cap, "%s is not decoded here", vg_codec_name(codec));
        return -1;
    }
    if (!si || !si->width || !si->height || !key || !key->len) {
        snprintf(why, cap, "no picture size or keyframe");
        return -1;
    }
    if (si->width > DEC_MAX_W || si->height > DEC_MAX_H) {
        snprintf(why, cap, "%ux%u is past the decoder's %ux%u", si->width, si->height, DEC_MAX_W, DEC_MAX_H);
        return -1;
    }
    pthread_mutex_lock(&g_still_lock);
    pthread_mutex_lock(&g_lock);
    int open = 0;
    for (int i = 0; i < MAX_CH; ++i) open += g_ch[i].codec != VG_CODEC_NONE;
    pthread_mutex_unlock(&g_lock);
    if (open >= HI_DVR_IP_MAX) {
        pthread_mutex_unlock(&g_still_lock);
        snprintf(why, cap, "the %d decoders the mode has pictures for are all in use", HI_DVR_IP_MAX);
        return -1;
    }
    VDEC_CHN_ATTR_S a;
    memset(&a, 0, sizeof a);
    a.enType = PT_H264;
    a.u32BufSize = hi_dvr_dec_stream_buf(si->width, si->height);
    if (a.u32BufSize < key->len + 4096) a.u32BufSize = (HI_U32)key->len + 4096;
    a.u32Priority = 1;
    a.u32PicWidth = si->width;
    a.u32PicHeight = si->height;
    a.stVdecVideoAttr.enMode = VIDEO_MODE_FRAME;
    a.stVdecVideoAttr.u32RefFrameNum = si->refs ? si->refs : 1;
    a.stVdecVideoAttr.s32SupportBFrame = 0;
    HI_S32 rc;
    int made = 0, got = 0, out = -1;
    VIDEO_FRAME_INFO_S f;
    memset(&f, 0, sizeof f);
    HI_U32 wait = timeout_ms > 0 ? (HI_U32)timeout_ms : 500;
    if ((rc = HI_MPI_VDEC_CreateChn(STILL_CHN, &a)) != HI_SUCCESS) {
        snprintf(why, cap, "no decoder for %ux%u now (0x%x)", si->width, si->height, rc);
        goto done;
    }
    made = 1;
    VDEC_PRTCL_PARAM_S pp;
    if (HI_MPI_VDEC_GetPrtclParam(STILL_CHN, &pp) == HI_SUCCESS) {
        pp.s32DisplayFrameNum = 1;
        HI_MPI_VDEC_SetPrtclParam(STILL_CHN, &pp);
    }
    if ((rc = HI_MPI_VDEC_StartRecvStream(STILL_CHN)) != HI_SUCCESS) {
        snprintf(why, cap, "the decoder did not start (0x%x)", rc);
        goto done;
    }
    VDEC_STREAM_S st = { .pu8Addr = (HI_U8 *)key->data, .u32Len = (HI_U32)key->len, .u64PTS = key->pts_us };
    if ((rc = HI_MPI_VDEC_SendStream_TimeOut(STILL_CHN, &st, wait)) != HI_SUCCESS) {
        snprintf(why, cap, "HI_MPI_VDEC_SendStream 0x%x", rc);
        goto done;
    }
    if ((rc = HI_MPI_VDEC_GetImage_TimeOut(STILL_CHN, &f, wait)) != HI_SUCCESS) {
        snprintf(why, cap, "no picture in %u ms (0x%x)", wait, rc);
        goto done;
    }
    got = 1;
    vo_map_t m;
    if (vo_map(&f.stVFrame, &m) < 0) {
        snprintf(why, cap, "the decoder's picture is format %d: not SP420", f.stVFrame.enPixelFormat);
        goto done;
    }
    out = hi_pic_copy(&m.p, shrink, pic);
    vo_unmap(&m);
    if (out < 0) snprintf(why, cap, "out of memory");
done:
    if (got) HI_MPI_VDEC_ReleaseImage(STILL_CHN, &f);
    if (made) {
        HI_MPI_VDEC_StopRecvStream(STILL_CHN);
        HI_MPI_VDEC_DestroyChn(STILL_CHN);
    }
    pthread_mutex_unlock(&g_still_lock);
    if (out == 0) fprintf(stderr, "hi3520dv200: still: H.264 %ux%u decoded on VDEC %d\n", pic->w, pic->h, STILL_CHN);
    return out;
}

int hal_display_grab(const hal_pic_t *pic)
{
    /* The tiles' places: the VO channels' rectangles on the output (the
     * picture's place in the tile), as the screen's pixels. */
    vg_rect_t at[MAX_CH];
    pthread_mutex_lock(&g_grab_lock);           /* first: the channels stay as read (vo_lock) */
    pthread_mutex_lock(&g_lock);
    int up = g_mode >= 0;
    for (int ch = 0; ch < MAX_CH; ++ch)
        at[ch] = g_ch[ch].vo_up ? hi_pic_screen_rect(&g_ch[ch].out, &g_inner, pic->w, pic->h)
                                : (vg_rect_t){ 0, 0, 0, 0 };
    pthread_mutex_unlock(&g_lock);
    if (!up) {
        pthread_mutex_unlock(&g_grab_lock);
        return -1;
    }
    for (int ch = 0; ch < MAX_CH; ++ch) {
        VIDEO_FRAME_INFO_S fi;
        memset(&fi, 0, sizeof fi);
        /* A channel with no picture yet (or none: no decoder) has no frame. */
        if (!at[ch].w || HI_MPI_VO_GetChnFrame(HI_DISPLAY_VO_LAYER, ch, &fi) != HI_SUCCESS) continue;
        vo_map_t m;
        if (vo_map(&fi.stVFrame, &m) == 0) {
            unsigned char *row = malloc(m.p.ys > m.p.cs ? m.p.ys : m.p.cs);
                    if (row) hi_pic_draw(pic, &at[ch], &m.p, row);
            free(row);
            vo_unmap(&m);
        }
        HI_MPI_VO_ReleaseChnFrame(HI_DISPLAY_VO_LAYER, ch, &fi);
    }
    pthread_mutex_unlock(&g_grab_lock);
    return 0;
}

/* A snapshot's picture: what VO shows in the channel's tile now, at the
 * tile's size (VPSS scales to it), whole. */
int hal_display_still(int ch, hal_pic_t *pic, int timeout_ms)
{
    if (ch < 0 || ch >= MAX_CH) return -1;
    struct timespec t0, t;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        pthread_mutex_lock(&g_grab_lock);       /* first: the channel stays as read (vo_lock) */
        pthread_mutex_lock(&g_lock);
        int up = g_ch[ch].vo_up && (g_ch[ch].codec != VG_CODEC_NONE || g_ch[ch].analog);
        pthread_mutex_unlock(&g_lock);
        if (!up) {
            pthread_mutex_unlock(&g_grab_lock);
            return -1;
        }
        VIDEO_FRAME_INFO_S fi;
        memset(&fi, 0, sizeof fi);
        if (HI_MPI_VO_GetChnFrame(HI_DISPLAY_VO_LAYER, ch, &fi) == HI_SUCCESS) {
            vo_map_t m;
            int rc = -1;
            if (vo_map(&fi.stVFrame, &m) == 0) {
                rc = hi_pic_copy(&m.p, 1, pic);
                vo_unmap(&m);
            }
            HI_MPI_VO_ReleaseChnFrame(HI_DISPLAY_VO_LAYER, ch, &fi);
            pthread_mutex_unlock(&g_grab_lock);
            return rc;
        }
        pthread_mutex_unlock(&g_grab_lock);
        clock_gettime(CLOCK_MONOTONIC, &t);
        if ((t.tv_sec - t0.tv_sec) * 1000 + (t.tv_nsec - t0.tv_nsec) / 1000000 >= timeout_ms) return -1;
        nanosleep(&(struct timespec){ 0, STILL_NAP_MS * 1000000L }, NULL);
    }
}

/* ---- the output's adjustments: margins, picture ---------------------------------------- */

int hal_display_set_margins(const vg_margins_t *m)
{
    vo_lock();
    if (m->top == g_margins.top && m->bottom == g_margins.bottom && m->left == g_margins.left &&
        m->right == g_margins.right) {
        vo_unlock();
        return 0;
    }
    g_margins = *m;
    if (g_mode < 0) {
        vo_unlock();
        return 0;
    }
    g_inner = overscan_inner(k_modes[g_mode].m.w, k_modes[g_mode].m.h, &g_margins, 2);
    for (int ch = 0; ch < MAX_CH; ++ch)
        if (g_ch[ch].scr.w) tile_place(ch);
    vg_rect_t in = g_inner;
    const vg_mode_t *om = &k_modes[g_mode].m;
    vo_unlock();
    int rc = hi_ui_place(om->w, om->h, in.x, in.y, (unsigned)in.w, (unsigned)in.h);
    fprintf(stderr, "hi3520dv200: margins %u/%u/%u/%u %%: the screen at %d,%d %dx%d%s\n", m->top, m->bottom,
            m->left, m->right, in.x, in.y, in.w, in.h, rc < 0 ? " (the UI layer did not follow)" : "");
    return rc;
}

/*
 * The picture: the VO device's CSC, after the video and UI layers are
 * mixed (luma, contrast, hue, saturation, 50 their unity), the matrix the
 * device reports kept. No sharpness control. The device forgets it when it
 * stops: a new mode sets it again (output_up).
 */
static struct {
    int          read;
    VO_CSC_S     dev0;
    int          set, changed;
    vg_picture_t p;
} g_pic;

static HI_U32 pct(unsigned v) { return v > 100 ? 100 : v; }

static void picture_apply(void)
{
    if (!g_pic.set || g_mode < 0) return;
    if (!g_pic.read) {
        HI_S32 r = HI_MPI_VO_GetDevCSC(HI_DISPLAY_VO_DEV, &g_pic.dev0);
        g_pic.read = r == HI_SUCCESS ? 1 : -1;
        fprintf(stderr, "hi3520dv200: picture as read: matrix %d luma %u contrast %u hue %u saturation %u (0x%x)\n",
                g_pic.dev0.enCscMatrix, g_pic.dev0.u32Luma, g_pic.dev0.u32Contrast, g_pic.dev0.u32Hue,
                g_pic.dev0.u32Satuature, r);
    }
    if (g_pic.read < 0 || !g_pic.changed) return;
    VO_CSC_S c = g_pic.dev0;
    c.u32Luma = pct(g_pic.p.luma);
    c.u32Contrast = pct(g_pic.p.contrast);
    c.u32Hue = pct(g_pic.p.hue);
    c.u32Satuature = pct(g_pic.p.saturation);
    HI_S32 r = HI_MPI_VO_SetDevCSC(HI_DISPLAY_VO_DEV, &c);
    fprintf(stderr, "hi3520dv200: picture: luma %u contrast %u hue %u saturation %u (0x%x)\n", c.u32Luma,
            c.u32Contrast, c.u32Hue, c.u32Satuature, r);
}

int hal_display_set_picture(const vg_picture_t *p)
{
    pthread_mutex_lock(&g_lock);
    int standard = p->luma == 50 && p->contrast == 50 && p->hue == 50 && p->saturation == 50;
    g_pic.p = *p;
    g_pic.set = 1;
    g_pic.changed |= !standard;
    picture_apply();
    int rc = g_pic.read < 0 ? -1 : 0;
    pthread_mutex_unlock(&g_lock);
    return rc;
}

/*
 * HDMI sound: AO device HDMI_AO_DEV, the one the chip wires to the HDMI
 * transmitter's I2S input (AO device 0 is SIO 0, the board's codec; the
 * firmware's load script clocks AOP1 for this one), at 48 kHz, 16-bit
 * stereo, the transmitter's attributes saying the same
 * (hi_display_hdmi_start with audio). AO takes stereo as two buffers, one
 * per channel, a frame of AO_PT_PER_FRM samples at a time: the core's
 * interleaved PCM is split and gathered here.
 *
 * The volume is HI_MPI_AO_SetVolume, which this SDK's AO takes in whole dB
 * from -81 to +6 (AO_DRV_SetVolume's check; -82 and +7 are refused):
 * 1..100 as (v - 100) / 2 dB, as on hi3536dv100 and SigmaStar (100: 0 dB,
 * never above, camera sound would clip). This AO has no mute call: muted,
 * or at 0, the frames go out as silence, the device kept running so that
 * the TV does not resynchronise.
 *
 * HI_MPI_AO_SendFrame has no timeout here, only blocking or not: a full
 * buffer is tried again every AO_NAP_MS for up to a second, so that an AO
 * that stopped taking frames cannot hold the audio thread for ever.
 */
#define HDMI_AO_DEV     1
#define AO_PT_PER_FRM   1024                        /* samples a frame: 21 ms */
#define AO_FRM_NUM      8                           /* frames in AO's buffer: 170 ms */
#define AO_NAP_MS       10
#define AO_TRIES        100
#define AO_DB_MIN       (-81)

static struct {
    pthread_mutex_t lock;
    unsigned volume;
    int      mute, up, told;
    int16_t  l[AO_PT_PER_FRM], r[AO_PT_PER_FRM];    /* the frame being gathered */
    unsigned fill;
} g_audio = { PTHREAD_MUTEX_INITIALIZER, 80, 0, 0, 0, { 0 }, { 0 }, 0 };

/* Under g_audio.lock. */
static int ao_silent(void) { return g_audio.mute || !g_audio.volume; }
static int ao_db(void) { return ao_silent() ? AO_DB_MIN : ((int)g_audio.volume - 100) / 2; }

/* Under g_audio.lock, with the device up. */
static void ao_volume(void)
{
    HI_S32 r = HI_MPI_AO_SetVolume(HDMI_AO_DEV, 0, ao_db());
    if (r != HI_SUCCESS) fprintf(stderr, "hi3520dv200: AO_SetVolume %d dB: 0x%x\n", ao_db(), r);
}

int hal_audio_set_volume(unsigned volume, int mute)
{
    pthread_mutex_lock(&g_audio.lock);
    g_audio.volume = volume > 100 ? 100 : volume;
    g_audio.mute = mute;
    if (g_audio.up) ao_volume();
    pthread_mutex_unlock(&g_audio.lock);
    return 0;
}

/* A fixed output format whatever the camera's (hal_audio.h). */
void hal_audio_pick(unsigned src_rate, unsigned src_channels, unsigned *rate, unsigned *channels)
{
    (void)src_rate, (void)src_channels;
    *rate = 48000;
    *channels = 2;
}

int hal_audio_open(unsigned rate, unsigned channels)
{
    if (rate != 48000 || channels != 2) return -1;
    pthread_mutex_lock(&g_audio.lock);
    if (g_audio.up) {
        pthread_mutex_unlock(&g_audio.lock);
        return 0;
    }
    AIO_ATTR_S a;
    memset(&a, 0, sizeof a);
    a.enSamplerate = AUDIO_SAMPLE_RATE_48000;
    a.enBitwidth = AUDIO_BIT_WIDTH_16;
    a.enWorkmode = AIO_MODE_I2S_MASTER;
    a.enSoundmode = AUDIO_SOUND_MODE_STEREO;
    a.u32FrmNum = AO_FRM_NUM;
    a.u32PtNumPerFrm = AO_PT_PER_FRM;
    a.u32ChnCnt = 2;
    a.u32ClkSel = 0;
    HI_S32 r = HI_MPI_AO_SetPubAttr(HDMI_AO_DEV, &a);
    if (r == HI_SUCCESS) r = HI_MPI_AO_Enable(HDMI_AO_DEV);
    if (r == HI_SUCCESS && (r = HI_MPI_AO_EnableChn(HDMI_AO_DEV, 0)) != HI_SUCCESS) HI_MPI_AO_Disable(HDMI_AO_DEV);
    if (r != HI_SUCCESS) {
        if (!g_audio.told) fprintf(stderr, "hi3520dv200: no HDMI sound: AO device %d: 0x%x\n", HDMI_AO_DEV, r);
        g_audio.told = 1;
        pthread_mutex_unlock(&g_audio.lock);
        return -1;
    }
    g_audio.told = 0;
    g_audio.up = 1;
    g_audio.fill = 0;
    ao_volume();
    fprintf(stderr, "hi3520dv200: HDMI sound on AO device %d, 48000 Hz stereo, %d dB%s\n", HDMI_AO_DEV, ao_db(),
            g_audio.mute ? ", muted" : "");
    pthread_mutex_unlock(&g_audio.lock);
    return 0;
}

/* The gathered frame to AO: 0, or -1 when AO took none for a second. From
 * the audio thread, which also closes: no lock needed for the buffers. */
static int ao_send(void)
{
    /* the setting as hal_audio_set_volume left it (any thread), read once
     * a frame; not held through the sends */
    pthread_mutex_lock(&g_audio.lock);
    int silent = ao_silent();
    pthread_mutex_unlock(&g_audio.lock);
    if (silent) {
        memset(g_audio.l, 0, sizeof g_audio.l);
        memset(g_audio.r, 0, sizeof g_audio.r);
    }
    AUDIO_FRAME_S f;
    memset(&f, 0, sizeof f);
    f.enBitwidth = AUDIO_BIT_WIDTH_16;
    f.enSoundmode = AUDIO_SOUND_MODE_STEREO;
    f.pVirAddr[0] = g_audio.l;
    f.pVirAddr[1] = g_audio.r;
    f.u32Len = AO_PT_PER_FRM * 2;                   /* bytes, each channel */
    int rc = -1;
    for (int tries = 0; tries < AO_TRIES && rc < 0; ++tries) {
        if (HI_MPI_AO_SendFrame(HDMI_AO_DEV, 0, &f, HI_FALSE) == HI_SUCCESS) rc = 0;
        else nanosleep(&(struct timespec){ 0, AO_NAP_MS * 1000000L }, NULL);   /* full: it plays on */
    }
    if (rc < 0) fprintf(stderr, "hi3520dv200: AO_SendFrame: no room for a second, the output given up\n");
    g_audio.fill = 0;                               /* sent or dropped: the next frame starts empty */
    return rc;
}

int hal_audio_write(const int16_t *pcm, unsigned frames)
{
    if (!g_audio.up) return -1;
    for (unsigned i = 0; i < frames; ++i) {
        g_audio.l[g_audio.fill] = pcm[2 * i];
        g_audio.r[g_audio.fill] = pcm[2 * i + 1];
        if (++g_audio.fill == AO_PT_PER_FRM && ao_send() < 0) return -1;
    }
    return (int)frames;
}

void hal_audio_close(void)
{
    pthread_mutex_lock(&g_audio.lock);
    if (g_audio.up) {
        HI_MPI_AO_DisableChn(HDMI_AO_DEV, 0);
        HI_MPI_AO_Disable(HDMI_AO_DEV);
        g_audio.up = 0;
    }
    g_audio.fill = 0;
    pthread_mutex_unlock(&g_audio.lock);
}

/*
 * The board's audio input, for talking to a camera from the recorder.
 * The Hi3520DV200 has one AI device (AI_DEV_MAX_NUM 1), SIO 0's I2S
 * receiver, and no audio codec of its own: an input needs one on the
 * board. The one its SDK has a driver for is TI's TLV320AIC31
 * (tlv_320aic31.ko, hi_tlv320aic31.c), whose device is there only where
 * the chip answers, so it decides hal_caps()->audio_in, as on
 * hi3536dv100. AI is the I2S master (the codec its slave, as the SDK's
 * driver sets it up), mono 16-bit, 20 ms frames, AI channel 0: the left
 * slot, where the driver's reset routes IN1L and IN2L.
 *
 * A DVR board's NVP6114 also puts its inputs' sound on SIO 0 (as the I2S
 * master, a channel a slot); that is the analog path's, not read here.
 *
 * HI_MPI_AI_GetFrame blocks or not, with no timeout, on this SDK: the
 * wait is a select on the channel's fd (HI_MPI_AI_GetFd).
 */
#define AI_DEV          0
#define AI_FRM_NUM      8

static struct {
    pthread_mutex_t lock;
    int      up, fd;
    unsigned rate;
    int16_t  left[2048];                            /* a frame's samples not yet read */
    unsigned left_n, left_off;
    int      told;
} g_ai = { PTHREAD_MUTEX_INITIALIZER, 0, -1, 0, { 0 }, 0, 0, 0 };

/* AI device 0 and its channel 0 off. Locked. */
static void ai_stop(void)
{
    HI_MPI_AI_DisableChn(AI_DEV, 0);
    HI_MPI_AI_Disable(AI_DEV);
}

int hal_audio_in_open(unsigned rate)
{
    if (!g_caps.audio_in || (rate != 8000 && rate != 16000 && rate != 48000)) return -1;
    pthread_mutex_lock(&g_ai.lock);
    if (g_ai.up) {
        int ok = g_ai.rate == rate;
        pthread_mutex_unlock(&g_ai.lock);
        return ok ? 0 : -1;
    }
    HI_S32 r = HI_FAILURE;
    int fd = -1;
    if (hi_tlv_setup(rate, "hi3520dv200") == 0) {
        AIO_ATTR_S a;
        memset(&a, 0, sizeof a);
        a.enSamplerate = (AUDIO_SAMPLE_RATE_E)rate;
        a.enBitwidth = AUDIO_BIT_WIDTH_16;
        a.enWorkmode = AIO_MODE_I2S_MASTER;
        a.enSoundmode = AUDIO_SOUND_MODE_MONO;
        a.u32FrmNum = AI_FRM_NUM;
        a.u32PtNumPerFrm = rate / 50;
        a.u32ChnCnt = 2;                            /* I2S's two slots, each a mono channel: 0 the left */
        a.u32ClkSel = 0;
        r = HI_MPI_AI_SetPubAttr(AI_DEV, &a);
        /* Left enabled (a vigild that did not close it): off, and again. */
        if (r != HI_SUCCESS) {
            ai_stop();
            r = HI_MPI_AI_SetPubAttr(AI_DEV, &a);
        }
        if (r == HI_SUCCESS) r = HI_MPI_AI_Enable(AI_DEV);
        if (r == HI_SUCCESS && (r = HI_MPI_AI_EnableChn(AI_DEV, 0)) != HI_SUCCESS) HI_MPI_AI_Disable(AI_DEV);
        /* AI keeps no frames for a reader until it is told how many:
         * without a user frame depth every HI_MPI_AI_GetFrame fails ("the
         * user frame depth is 0, please set it first", /dev/logmpp) and
         * the input gives no sound. */
        if (r == HI_SUCCESS) {
            AI_CHN_PARAM_S cp;
            memset(&cp, 0, sizeof cp);
            HI_MPI_AI_GetChnParam(AI_DEV, 0, &cp);
            cp.u32UsrFrmDepth = AI_FRM_NUM;
            if ((r = HI_MPI_AI_SetChnParam(AI_DEV, 0, &cp)) != HI_SUCCESS) ai_stop();
        }
        if (r == HI_SUCCESS && (fd = HI_MPI_AI_GetFd(AI_DEV, 0)) < 0) {
            r = fd;
            ai_stop();
        }
        if (r != HI_SUCCESS && !g_ai.told) fprintf(stderr, "hi3520dv200: AI device %d at %u Hz: 0x%x\n", AI_DEV, rate, r);
    }
    if (r != HI_SUCCESS) {
        if (!g_ai.told) fprintf(stderr, "hi3520dv200: no audio input (the codec or AI would not start)\n");
        g_ai.told = 1;
        pthread_mutex_unlock(&g_ai.lock);
        return -1;
    }
    g_ai.told = 0;
    g_ai.up = 1;
    g_ai.fd = fd;
    g_ai.rate = rate;
    g_ai.left_n = g_ai.left_off = 0;
    fprintf(stderr, "hi3520dv200: audio input on AI device %d (TLV320AIC31), %u Hz mono\n", AI_DEV, rate);
    pthread_mutex_unlock(&g_ai.lock);
    return 0;
}

int hal_audio_in_read(int16_t *pcm, unsigned frames, int timeout_ms)
{
    /* One reader, which also closes: up stays while it reads. */
    if (!g_ai.up) return -1;
    if (!g_ai.left_n) {
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(g_ai.fd, &rd);
        struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
        int n = select(g_ai.fd + 1, &rd, NULL, NULL, &tv);
        if (n < 0 && errno != EINTR) return -1;
        if (n <= 0) return 0;                       /* nothing in time */
        AUDIO_FRAME_S f;
        AEC_FRAME_S aec;
        memset(&f, 0, sizeof f);
        memset(&aec, 0, sizeof aec);
        if (HI_MPI_AI_GetFrame(AI_DEV, 0, &f, &aec, HI_FALSE) != HI_SUCCESS) return 0;
        unsigned k = f.u32Len / 2;
        if (k > sizeof g_ai.left / sizeof g_ai.left[0]) k = sizeof g_ai.left / sizeof g_ai.left[0];
        if (f.pVirAddr[0]) memcpy(g_ai.left, f.pVirAddr[0], k * 2);
        else k = 0;
        HI_MPI_AI_ReleaseFrame(AI_DEV, 0, &f, &aec);
        g_ai.left_n = k;
        g_ai.left_off = 0;
        if (!k) return 0;
    }
    unsigned k = frames < g_ai.left_n ? frames : g_ai.left_n;
    memcpy(pcm, g_ai.left + g_ai.left_off, k * 2);
    g_ai.left_off += k;
    g_ai.left_n -= k;
    return (int)k;
}

void hal_audio_in_close(void)
{
    pthread_mutex_lock(&g_ai.lock);
    if (g_ai.up) {
        ai_stop();
        fprintf(stderr, "hi3520dv200: audio input closed\n");
        g_ai.up = 0;
        g_ai.fd = -1;
    }
    pthread_mutex_unlock(&g_ai.lock);
}
/* No buzzer known on these boards (alarm_actions.buzzer_gpio names one). */
int hal_buzzer(int on) { (void)on; return -1; }
int hal_soc_temp(void) { return HAL_TEMP_NONE; }
/* No alarm outputs vigil knows on these boards: alarm_actions.out_gpios. */
int hal_alarm_outs(void) { return 0; }
int hal_alarm_out(int n, int on) { (void)n; (void)on; return -1; }

/* No TV (CVBS) output driven here (hal_caps()->tv_out 0). */
int hal_display_set_tv(int standard, unsigned margin_pct)
{
    (void)standard, (void)margin_pct;
    return -1;
}

void hal_display_set_ui_depth(int bits) { (void)bits; }

/* The Mode's NVR table (hal_mem_budget): no analytics engine here, and
 * on a DVR board (analog inputs) nothing is traded at all. For an NVR of
 * IP cameras: the MMZ as mmz.ko says it; every layout's part the load and
 * margin the memory plan keeps (hi_dvr_mmz_load_kb, HI_DVR_MMZ_MARGIN_KB);
 * a decoder as the plan costs one, measured on the Xiongmai board
 * (hi_dvr_mmz_bytes: its pictures, VPSS group and stream buffer), as
 * bytes a pixel at 1080p; HI_DVR_IP_MAX decoders at most. */
static hal_mem_budget_t g_mem;
static pthread_once_t   g_mem_once = PTHREAD_ONCE_INIT;

static void mem_once(void)
{
    long kb = hi_mmz_total_kb("/proc/media-mem");
    if (kb <= 0) return;
    uint64_t one = hi_dvr_mmz_bytes(NULL, 1, 1, 1920, 1080) - hi_dvr_mmz_bytes(NULL, 1, 0, 1920, 1080);
    g_mem.video_kb = (unsigned)kb;
    g_mem.base_kb = hi_dvr_mmz_load_kb() + HI_DVR_MMZ_MARGIN_KB;
    g_mem.dec = (hal_dec_cost_t){ .align = 16, .pics = 1, .pic_num = (unsigned)(one * 100 / (1920ull * 1088)),
                                  .pic_den = 100 };
    g_mem.main_decoders = 1;
    g_mem.shown_only = 1;
    g_mem.max_decoders = HI_DVR_IP_MAX;
    g_mem.measured = 1;
    g_mem.max_w = DEC_MAX_W;
    g_mem.max_h = DEC_MAX_H;
}

const hal_mem_budget_t *hal_mem_budget(void)
{
    pthread_once(&g_mem_once, mem_once);
    return g_mem.video_kb ? &g_mem : NULL;
}
