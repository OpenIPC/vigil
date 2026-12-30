/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hal_hi_mpp.c — the HAL of the HiSilicon recorder SoCs whose MPP has VO
 * layers, private decoder pools and VPSS group crops: Hi3536DV100 (an NVR:
 * Hi3536DV100_SDK_V2.0.2.0), Hi3521A / Hi3520DV300 (an NVR and a DVR:
 * Hi3521A_SDK_V1.0.5.0) and Hi3521DV100 / Hi3520DV400 (the same:
 * Hi3521DV100_SDK_V2.0.4.0). Their APIs are the same for everything here; what
 * differs (the name, the channels, the decoder's codecs and limits, the VO
 * interfaces, the cursor layer, analog capture) is each SoC's hi_soc.h,
 * found on the platform's include path.
 *
 * Per channel i:   VDEC chn i -> VPSS grp i -> VO chn i (tile i)
 * On a SoC with analog capture (HI_CAPTURE, hi_cap.h), input n shown in
 * channel i:       VI -> VPSS grp hi_cap_grp(n) -> VO chn i
 *
 * The decoder is created for the stream's own size and reference count
 * (hal_dec_open, from the SPS), with its pictures in a private pool:
 * vdec.ko must be loaded with VBSource=1 (scripts/hisilicon/
 * load_mpp_hi3536dv100.sh), and HI_MPI_VDEC_SetChnVBCnt sizes the pool
 * before the channel exists. One shared pool sized for the largest camera
 * does not fit three cameras in the board's 128 MiB MMZ when two are 5 MP;
 * sized per camera, 1080p + 2 x 5 MP + 2 x H.264 took 87 MiB on the lab NVR.
 *
 * VPSS runs one channel in auto mode, which scales to the size of the VO
 * channel it is bound to; the VO channel places the picture inside its
 * rectangle at the display aspect ratio the core gives
 * (hal_display_set_aspect: ASPECT_RATIO_MANUAL with aspect_fit's
 * rectangle, black around it; NONE to stretch), or, before the core says,
 * at the picture's own (ASPECT_RATIO_AUTO). In fill the VPSS group crops
 * the decoded picture to its middle at the tile's shape (aspect_crop) and
 * the VO channel stretches that over the tile. A digital zoom
 * (hal_display_set_zoom) is the same pair: the VPSS crop the zoomed part
 * of that (aspect_zoom), the VO channel's rectangle for it the tile, or
 * in fit the part of the tile it takes (MANUAL).
 *
 * The output mode (k_modes) is the one display.output asks for, or with
 * "auto" the monitor's native mode from its EDID (the HDMI transmitter
 * reads it once opened, before VO starts), and it changes while running:
 * the VO device stops and starts again at the new timing with the video
 * layer at the output's own size, each tile placed again. The screen (the
 * UI's coordinates, what hal_init was given) stays: hifb scales the UI
 * layer into the output (hi_ui_place), and each tile is mapped from the
 * screen into the output's inner rectangle (the margins', overscan.h), so
 * the video is shown at the output's resolution, not the UI's.
 *
 * Picture presets are VO's CSC (luma, contrast, hue, saturation, 50 their
 * unity) on the video layer and on the UI's graphics layer, the matrix
 * each reports kept. HDMI sound: AO device HDMI_AO_DEV at 48 kHz stereo,
 * which the HDMI transmitter takes over I2S; HI_MPI_AO_SetVolume is the
 * volume. Talk from the recorder: AI device 0 through a TLV320AIC31 codec,
 * on boards that have one.
 *
 * The zero channel and snapshots read each tile's picture from its VO
 * channel (HI_MPI_VO_GetChnFrame: the picture VPSS scaled for it), only
 * when asked: nothing is kept aside while no viewer is connected.
 *
 * Revision-2 Hi3536DV100 chips (SC_SYSID0 0x12050EE0 bits 31:24 = 2) need a
 * vdec.ko whose chip-revision check is bypassed: the stock SDK module reads
 * 0x12060024 and silently refuses frames when the value is above 1.
 *
 * Hi3521A / Hi3520DV300 (hi3521a/hi_soc.h): H.264 only (no H.265 decoder),
 * HDMI and VGA from the same source, the pointer on the cursor layer
 * (/dev/fb2, bound to the device before it starts). Analog inputs through
 * the board's decoder chip (hi_cap.h, hi3521a/hi3521a_pipe.c) show in their
 * channel's tile from their VPSS group's display channel; that group also
 * feeds the encoders, so its crop is not used for them: fill and the
 * digital zoom are fit and none on an analog input's tile.
 */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "hi_type.h"
#include "hi_common.h"
#include "hi_comm_sys.h"
#include "hi_comm_vb.h"
#include "hi_comm_vdec.h"
#include "hi_comm_vpss.h"
#include "hi_comm_vo.h"
#include "hi_comm_aio.h"
#include "hi_comm_hdmi.h"
#include "mpi_ai.h"
#include "mpi_ao.h"
#include "mpi_sys.h"
#include "mpi_vb.h"
#include "mpi_vdec.h"
#include "mpi_vpss.h"
#include "mpi_vo.h"

#include "aspect.h"
#include "hi_catch.h"
#include "hal.h"
#include "overscan.h"
#include "hal_capture.h"
#include "hal_analog.h"
#include "hal_decoder.h"
#include "hal_display.h"
#include "hal_audio.h"
#include "hi_display.h"
#include "hi_pic.h"
#include "hi_tlv320aic31.h"
#include "hi_soc.h"
#include "hi_zero.h"
#include "hi_mmz.h"
#ifdef HI_CAPTURE
#include "hi_cap.h"
#endif

#define MAX_CH             HI_MAX_CH
/* Pictures per decoder beyond its reference frames: the one being decoded
 * plus the one VPSS holds. */
#define PIC_BLKS_EXTRA     2
#define SEND_TIMEOUT_MS    20

#ifndef HI_TILE_BLKS
#define HI_TILE_BLKS       24
#endif

#ifndef HI_CAPTURE
/* The Mode (hal_mode.h): an NVR of up to MAX_CH channels, as many as the
 * board's RAM can hold. The RAM is split by the NVR's table
 * (hal_mem_budget below: the channels and the largest picture chosen),
 * Linux getting what the decoders do not need: a fixed share was wrong
 * both ways, too much for 16 channels at 8MP on 256 MB (138 MB of media
 * memory, 128 left), too little of a 512 MB board's. The decoders' pools
 * are sized from each stream's SPS (VBSource=1), so the figures are
 * estimates, their base with room to spare. No decoder rate is counted: no
 * rating for the chip was found, and the grid decodes sub-streams. */
/* What has run on a board (hi_soc.h's HI_MODE_VERIFIED); a SoC's RAM when
 * the environment has no totalmem and its fixed media memory (HI_MODE_*). */
#ifdef HI_MODE_VERIFIED
static const char *const k_verified[] = { HI_MODE_VERIFIED, NULL };
#else
static const char *const k_verified[] = { NULL };
#endif
#ifndef HI_MODE_MEM_MB
#define HI_MODE_MEM_MB 256
#endif
/* /proc/media-mem of a Hi3536DV100 at 1080p (2026-12-26): 31.7 MB beside
 * the decoders: hifb 8228 KiB, the common pool 14400, VO 5400, the
 * decoder's own 1264, JPEG 2264, the rest TDE, VGS and SYS. */
#ifndef HI_MODE_BASE_MB
#define HI_MODE_BASE_MB 32
#endif
static const hal_mode_budget_t g_mode_budget = {
    .ip_max = MAX_CH,
    .channels_max = MAX_CH,
    .mem_mb = HI_MODE_MEM_MB,
    .mmz_base_mb = HI_MODE_BASE_MB, /* VO at 1080p, the UI layer, the common pool, the Console's encoders */
    .mmz_ip_bpp = 9,                /* a decoder's pictures and buffers with two references (mem_read) */
    .mmz_step_mb = 8,               /* a split less than this away is left as it is */
    .split = HAL_SPLIT_NVR,
    /* vigild with two cameras ran out of memory at osmem=32M and ran at
     * 96M (hi3521a, hi3520dv200); a user's 16-channel hi3536dv100 runs at
     * 90M. The least is an estimate. */
    .os_min_mb = 80,
    .os_mb = 96,
    .verified = k_verified,
};
#else
/* The Mode's budgets with the formats the board's decoder chips take
 * (hi_cap_budget): filled at the first hal_caps(). */
static hal_mode_budget_t g_mode_budget;
#endif

/* Not const: audio_in is set by hal_init, when the board has the codec
 * (hi_tlv_present); on a SoC with capture the inputs and channels at the
 * first hal_caps(). */
static hal_caps_t g_caps = {
    .name = HI_SOC, .mode = &g_mode_budget, .display = 1, .decoder = 1,
    .dec_max_w = HI_DEC_MAX_W, .dec_max_h = HI_DEC_MAX_H,
    .max_channels = MAX_CH,
    /* A main stream's decoder takes 60 to 120 MB at 8 and 12 MP: hidden
     * cameras decoding theirs behind a full-screen one is what a 256 MB
     * board has no memory for. */
    .dec_shown_only = 1,
    .dec_still = VDEC_MAX_CHN_NUM > MAX_CH,         /* a VDEC channel past the tiles' for one keyframe */
    .video_grab = 1,                                /* each VO channel's picture (HI_MPI_VO_GetChnFrame) */
    .zoom = 1,                                      /* the VPSS crop and the VO rectangle */
    .margins = 1, .picture = 1,                     /* the output's inner rectangle, VO's CSC */
    .audio_out = 1,                                 /* AO HDMI_AO_DEV into the HDMI transmitter */
    .audio_in = 0,                                  /* AI device 0 through a TLV320AIC31, where there is one */
};

static struct {
    int        vo_up, vpss_up;
    vg_codec_t codec;                               /* VG_CODEC_NONE: no VDEC */
    vg_rect_t  scr;                                 /* the tile on the screen (w 0: none) */
    vg_rect_t  out;                                 /* ... on the output: the VO channel's rectangle */
    vg_rect_t  tile;                                /* the VO channel's size (0,0,w,h) */
    int        asp_set;                             /* hal_display_set_aspect said: */
    vg_ratio_t asp;                                 /* 0:0 the picture's own size */
    vg_aspect_t how;
    unsigned   pic_w, pic_h;                        /* the decoder's picture (0: none yet) */
    vg_rect_t  zoom;                                /* hal_display_set_zoom's; w == 0: none */
    catch_up_t cu;                                  /* hal_dec_catch_up: its VO channel hidden while on */
#ifdef HI_CAPTURE
    int        analog;                              /* 1 + the analog input shown here; 0: none */
    int        parked;                              /* 1 + the analog input a decoder (playback) displaced */
    int        agrp, achn;                          /* the input's VPSS group and channel bound to VO */
#endif
} g_ch[MAX_CH];

#ifdef HI_CAPTURE
/* An analog input's VPSS group feeds its encoders too: its crop would cut
 * the recording, so its tile is never cropped (fill is fit, no zoom). */
#define CH_ANALOG(ch) (g_ch[ch].analog != 0)
#else
#define CH_ANALOG(ch) 0
#endif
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

#ifdef HI_CAPTURE
/* The mode in force (hal_mode_set); analog 0 before one is told. */
static hal_run_mode_t g_run;
/* The analog pipeline was started (hal_cap_start). Under g_lock. */
static int g_vi_up;
#endif

#ifndef HI_CAPTURE
const hal_caps_t *hal_caps(void) { return &g_caps; }
#else
static pthread_once_t g_caps_once = PTHREAD_ONCE_INIT;

static void caps_init(void)
{
    hi_cap_budget(&g_mode_budget);
    g_caps.capture = g_mode_budget.analog_inputs;
    g_caps.max_channels = g_mode_budget.channels_max;
}

const hal_caps_t *hal_caps(void)
{
    pthread_once(&g_caps_once, caps_init);
    return &g_caps;
}
#endif

/*
 * The modes VO and the HDMI transmitter both have. None smaller than the
 * screen: hifb scales the UI layer up into the output, it is not known to
 * shrink it.
 */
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

static unsigned g_sw, g_sh;                         /* the screen: the UI's and the tiles' coordinates */
static int g_mode = -1;                             /* k_modes[] in force */
static vg_margins_t g_margins;                      /* hal_display_set_margins */
static vg_rect_t g_inner;                           /* what they leave of the output: the screen goes there */
static void picture_apply(void);
static void tile_place(int ch);

static int mode_index(const vg_mode_t *m)
{
    for (int i = 0; i < N_MODES; ++i)
        if (k_modes[i].m.w == m->w && k_modes[i].m.h == m->h && k_modes[i].m.hz == m->hz) return i;
    return -1;
}

/* The monitor's native mode, when the transmitter has its EDID and the
 * mode is one of k_modes: its index, or -1. */
static int sink_mode(int log)
{
    HI_HDMI_SINK_CAPABILITY_S cap;
    if (hi_display_hdmi_sink(&cap) < 0 || !cap.bConnected || !cap.bIsRealEDID) return -1;
    for (int i = 0; i < N_MODES; ++i)
        if (k_modes[i].fmt == cap.enNativeVideoFormat) return i;
    if (log) fprintf(stderr, HI_SOC ": the monitor's own mode (HDMI format %d) is not one this board drives\n",
                     (int)cap.enNativeVideoFormat);
    return -1;
}

/* VO at mode `mode` with every tile in its place, the picture, HDMI and
 * the UI layer: 0, or -1 (VO would not start). */
static int output_up(int mode)
{
    const vg_mode_t *m = &k_modes[mode].m;
    if (hi_display_vo_start(HI_VO_INTF, k_modes[mode].sync, m->w, m->h) < 0) return -1;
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
    /* The common pool only carries VPSS output at tile size (640x300
     * sp420); decoded pictures live in each decoder's private pool. */
    VB_CONF_S vb = {
        .u32MaxPoolCnt = HI_VB_MAX_POOLS,
        .astCommPool   = { { .u32BlkSize = 640 * 320 * 3 / 2, .u32BlkCnt = HI_TILE_BLKS, .acMmzName = "" } },
    };
#ifdef HI_CAPTURE
    /* The analog inputs' pictures, as the mode in force needs them
     * (hi_cap_pools), after the decoders' tile pool. */
    (void)hal_caps();
    hi_cap_pool_t pools[HI_CAP_POOLS];
    int np = hi_cap_pools(&g_run, pools, HI_CAP_POOLS);
    unsigned long long kib = 640ull * 320 * 3 / 2 * HI_TILE_BLKS;
    for (int i = 0; i < np; ++i) {
        vb.astCommPool[1 + i].u32BlkSize = pools[i].size;
        vb.astCommPool[1 + i].u32BlkCnt = pools[i].count;
        kib += (unsigned long long)pools[i].size * pools[i].count;
    }
    fprintf(stderr, HI_SOC ": mode %d analog%s%s + %d IP: %d common pools, %llu KB\n", g_run.analog,
            np ? " at " : "", np ? hi_cap_class(g_run.afmt) : "", g_run.ip, np + 1, kib >> 10);
#endif
    if (hi_display_sys_start(&vb) < 0) return -1;
#ifdef HI_CURSOR_LAYER
    /* The cursor layer is drawn on the HD device only once bound to it,
     * before the device starts (the SDK's sample_hifb). */
    HI_MPI_VO_UnBindGraphicLayer(HI_CURSOR_LAYER, HI_DISPLAY_VO_DEV);
    HI_S32 rb = HI_MPI_VO_BindGraphicLayer(HI_CURSOR_LAYER, HI_DISPLAY_VO_DEV);
    if (rb != HI_SUCCESS) fprintf(stderr, HI_SOC ": cursor layer %d to VO device %d: 0x%x\n", HI_CURSOR_LAYER,
                                  HI_DISPLAY_VO_DEV, rb);
#endif
    g_caps.audio_in = hi_tlv_present();
    g_sw = w;
    g_sh = h;
    vg_mode_t screen = { w, h, 60 }, want = out ? *out : screen;
    int mode = -1;
    hi_display_hdmi_open();
    if (!want.w) {
        /* auto: the transmitter reads the EDID once opened; a monitor
         * that is there answers within a few hundred ms */
        for (int i = 0; i < 15 && (mode = sink_mode(i == 14)) < 0; ++i)
            nanosleep(&(struct timespec){ 0, 100 * 1000 * 1000 }, NULL);
        if (mode < 0) fprintf(stderr, HI_SOC ": no mode from the monitor, %ux%u@60\n", w, h);
    } else if ((mode = mode_index(&want)) < 0) {
        fprintf(stderr, HI_SOC ": no output mode %ux%u@%u, %ux%u@60\n", want.w, want.h, want.hz, w, h);
    }
    if (mode < 0 && (mode = mode_index(&screen)) < 0) {
        fprintf(stderr, HI_SOC ": no output mode for a %ux%u screen\n", w, h);
        hi_display_stop();                          /* vigild exits without hal_shutdown */
        return -1;
    }
    if (output_up(mode) < 0) {
        hi_display_stop();
        return -1;
    }
    fprintf(stderr, HI_SOC ": display %ux%u@%u on HDMI, screen %ux%u\n", k_modes[mode].m.w,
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
#ifdef HI_CAPTURE
    if (g_vi_up) {
        for (int i = 0; i < HI_CAP_IN_MAX; ++i) {
            hal_cap_sub_stop(i);
            hal_cap_stop(i);
        }
        hi_cap_stop();
        g_vi_up = 0;
    }
#endif
    if (!g_keep_screen) hi_display_stop();
}

/* ---- display ------------------------------------------------------------- */

/* Under a digital zoom, with a picture: the part of the tile it takes
 * (relative to the channel's rectangle) and the part of the decoded
 * picture shown there, multiples of 4 (grp_crop's). 0: not zoomed. */
static int zoom_geom(int ch, vg_rect_t *win, vg_rect_t *crop)
{
    if (!aspect_zoomed(&g_ch[ch].zoom) || !g_ch[ch].pic_w || !g_ch[ch].tile.w || CH_ANALOG(ch)) return 0;
    vg_ratio_t a = g_ch[ch].asp.w ? g_ch[ch].asp : (vg_ratio_t){ g_ch[ch].pic_w, g_ch[ch].pic_h };
    vg_aspect_t how = g_ch[ch].asp_set ? g_ch[ch].how : VG_ASPECT_FIT;
    vg_rect_t w = aspect_fit(&g_ch[ch].tile, how == VG_ASPECT_FIT ? a : (vg_ratio_t){ 0, 0 }, 4);
    vg_rect_t c = { 0, 0, (int)g_ch[ch].pic_w, (int)g_ch[ch].pic_h };
    if (how == VG_ASPECT_FILL)
        c = aspect_crop(g_ch[ch].pic_w, g_ch[ch].pic_h, g_ch[ch].asp, (unsigned)g_ch[ch].tile.w,
                        (unsigned)g_ch[ch].tile.h, 4);
    return aspect_zoom(&g_ch[ch].tile, &w, &c, &g_ch[ch].zoom, 4, win, crop);
}

/* How VO channel ch places its picture, and where that puts it (relative
 * to the channel's rectangle; under ASPECT_RATIO_AUTO VO's own fit at the
 * picture's shape, which the zero channel follows). Locked. */
static ASPECT_RATIO_E chn_video(int ch, vg_rect_t *r)
{
    vg_ratio_t a = g_ch[ch].asp.w ? g_ch[ch].asp : (vg_ratio_t){ g_ch[ch].pic_w, g_ch[ch].pic_h };
    vg_rect_t zw, zc;
    *r = g_ch[ch].tile;
    if (zoom_geom(ch, &zw, &zc)) {
        *r = zw;
        return zw.w == g_ch[ch].tile.w && zw.h == g_ch[ch].tile.h ? ASPECT_RATIO_NONE : ASPECT_RATIO_MANUAL;
    }
    /* An analog input fills its tile, as the stock DVR firmwares show
     * them: its picture is the decoder's (1080N half its width, CVBS
     * 4:3 woven), whose shape says nothing a tile should keep. */
    if (CH_ANALOG(ch)) return ASPECT_RATIO_NONE;
    if (!g_ch[ch].asp_set || (g_ch[ch].how == VG_ASPECT_FIT && !a.w)) {
        if (g_ch[ch].pic_w) *r = aspect_fit(&g_ch[ch].tile, (vg_ratio_t){ g_ch[ch].pic_w, g_ch[ch].pic_h }, 2);
        return ASPECT_RATIO_AUTO;
    }
    /* stretched, or the crop over the tile (an analog input's fill: fit) */
    if (g_ch[ch].how != VG_ASPECT_FIT && !(CH_ANALOG(ch) && g_ch[ch].how == VG_ASPECT_FILL)) return ASPECT_RATIO_NONE;
    *r = aspect_fit(&g_ch[ch].tile, a, 2);
    return ASPECT_RATIO_MANUAL;
}

/* The picture's place in VO channel ch: stVideoRect is relative to the
 * channel's rectangle. */
static void chn_aspect(int ch)
{
    VO_CHN_PARAM_S vp;
    if (HI_MPI_VO_GetChnParam(HI_DISPLAY_VO_LAYER, ch, &vp) != HI_SUCCESS) return;
    vp.stAspectRatio.u32BgColor = 0x000000;
    vg_rect_t w;
    vp.stAspectRatio.enMode = chn_video(ch, &w);
    if (vp.stAspectRatio.enMode == ASPECT_RATIO_MANUAL) {
        vp.stAspectRatio.stVideoRect.s32X = w.x;
        vp.stAspectRatio.stVideoRect.s32Y = w.y;
        vp.stAspectRatio.stVideoRect.u32Width = (HI_U32)w.w;
        vp.stAspectRatio.stVideoRect.u32Height = (HI_U32)w.h;
    }
    HI_S32 rc = HI_MPI_VO_SetChnParam(HI_DISPLAY_VO_LAYER, ch, &vp);
    if (rc != HI_SUCCESS) fprintf(stderr, HI_SOC ": VO_SetChnParam(%d) aspect 0x%x\n", ch, rc);
}

/* In fill, the VPSS group's crop: the middle of the decoded picture at the
 * tile's shape, in the picture's pixels, multiples of 4 (the coarser of
 * what the SDK's VPSS takes for an offset); off otherwise. Locked. */
static void grp_crop(int ch)
{
    if (!g_ch[ch].vpss_up || !g_ch[ch].pic_w || CH_ANALOG(ch)) return;
    VPSS_CROP_INFO_S ci;
    memset(&ci, 0, sizeof ci);
    ci.enCropCoordinate = VPSS_CROP_ABS_COOR;
    vg_rect_t zw, zc;
    if (zoom_geom(ch, &zw, &zc)) {
        ci.bEnable = HI_TRUE;
        ci.stCropRect = (RECT_S){ zc.x, zc.y, (HI_U32)zc.w, (HI_U32)zc.h };
    } else if (g_ch[ch].asp_set && g_ch[ch].how == VG_ASPECT_FILL && g_ch[ch].tile.w) {
        vg_rect_t c = aspect_crop(g_ch[ch].pic_w, g_ch[ch].pic_h, g_ch[ch].asp, (unsigned)g_ch[ch].tile.w,
                                  (unsigned)g_ch[ch].tile.h, 4);
        ci.bEnable = c.w != (int)g_ch[ch].pic_w || c.h != (int)g_ch[ch].pic_h ? HI_TRUE : HI_FALSE;
        ci.stCropRect = (RECT_S){ c.x, c.y, (HI_U32)c.w, (HI_U32)c.h };
    }
#if HI_DEC_PADS
    if (!ci.bEnable && ((g_ch[ch].pic_w | g_ch[ch].pic_h) & 15)) {
        ci.bEnable = HI_TRUE;                       /* the picture without its padding */
        ci.stCropRect = (RECT_S){ 0, 0, g_ch[ch].pic_w & ~1u, g_ch[ch].pic_h & ~1u };
    }
#endif
    HI_S32 rc = HI_MPI_VPSS_SetGrpCrop(ch, &ci);
    if (rc != HI_SUCCESS) fprintf(stderr, HI_SOC ": VPSS_SetGrpCrop(%d) 0x%x\n", ch, rc);
}

void hal_display_set_aspect(int ch, unsigned w, unsigned h, vg_aspect_t how)
{
    if (ch < 0 || ch >= MAX_CH) return;
    vo_lock();                    /* a channel's thread, while tiles move */
    g_ch[ch].asp_set = 1;
    g_ch[ch].asp = w && h ? (vg_ratio_t){ w, h } : (vg_ratio_t){ 0, 0 };
    g_ch[ch].how = how;
    if (g_ch[ch].tile.w) chn_aspect(ch);
    grp_crop(ch);
    vo_unlock();
}

void hal_display_set_zoom(int ch, const vg_rect_t *z)
{
    if (ch < 0 || ch >= MAX_CH) return;
    vo_lock();
    g_ch[ch].zoom = aspect_zoomed(z) ? *z : (vg_rect_t){ 0, 0, 0, 0 };
    if (g_ch[ch].tile.w) chn_aspect(ch);
    grp_crop(ch);
    vo_unlock();
}

static int overlap(const vg_rect_t *a, const vg_rect_t *b)
{
    return a->x < b->x + b->w && b->x < a->x + a->w && a->y < b->y + b->h && b->y < a->y + a->h;
}

/* VO channel ch at g_ch[ch].out and enabled. VO refuses a channel whose
 * rectangle overlaps an enabled one (ERR_VO_CHN_AREA_OVERLAP), and the
 * core moves the tiles of a new layout one by one (back from full screen,
 * new margins), so on the way a tile may lie over one not moved yet: that
 * one is switched off first, still wanted (scr set), and on again once its
 * own place is free (tiles_settle). g_lock held. */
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
        fprintf(stderr, HI_SOC ": VO_SetChnAttr(%d) 0x%x\n", ch, rc);
        return -1;
    }
    chn_aspect(ch);
    grp_crop(ch);
    if (!g_ch[ch].vo_up && (rc = HI_MPI_VO_EnableChn(HI_DISPLAY_VO_LAYER, ch)) != HI_SUCCESS) {
        fprintf(stderr, HI_SOC ": VO_EnableChn(%d) 0x%x\n", ch, rc);
        return -1;
    }
    g_ch[ch].vo_up = 1;
    if (g_ch[ch].cu.on) HI_MPI_VO_HideChn(HI_DISPLAY_VO_LAYER, ch);
    return 0;
}

/* The tile's rectangle on the output, from its place on the screen and
 * the output in force. */
static void tile_geom(int ch)
{
    vg_rect_t o = overscan_map(&g_ch[ch].scr, g_sw, g_sh, &g_inner, 2);
    o.w &= ~1;
    o.h &= ~1;
    g_ch[ch].out = o;
    g_ch[ch].tile = (vg_rect_t){ 0, 0, o.w, o.h };
}

/* Every tile wanted but off, on again where its place is free. */
static void tiles_settle(void)
{
    for (int k = 0; k < MAX_CH; ++k) {
        if (!g_ch[k].scr.w || g_ch[k].vo_up) continue;
        tile_geom(k);                               /* the output may have changed since */
        int free_ = 1;
        for (int j = 0; j < MAX_CH && free_; ++j)
            if (j != k && g_ch[j].vo_up && overlap(&g_ch[k].out, &g_ch[j].out)) free_ = 0;
        if (free_) chn_put(k);
    }
}

/* The tile's VO channel at its place on the output (the screen's
 * rectangle mapped into the inner one), its picture placed in it, enabled.
 * g_lock held. */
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
    tiles_settle();                                 /* what it lay over */
    vo_unlock();
}

/* ---- decoder --------------------------------------------------------------- */

/* Channel ch's pictures on screen again. g_lock held. */
static void catch_show(int ch)
{
    g_ch[ch].cu.on = 0;
    if (g_ch[ch].vo_up) HI_MPI_VO_ShowChn(HI_DISPLAY_VO_LAYER, ch);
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
    if (g_ch[ch].vpss_up) {
        MPP_CHN_S vpss = { .enModId = HI_ID_VPSS, .s32DevId = ch, .s32ChnId = 0 };
        MPP_CHN_S vo   = { .enModId = HI_ID_VOU, .s32DevId = HI_DISPLAY_VO_LAYER, .s32ChnId = ch };
        HI_MPI_SYS_UnBind(&vpss, &vo);
        HI_MPI_VPSS_StopGrp(ch);
        HI_MPI_VPSS_DisableChn(ch, 0);
        HI_MPI_VPSS_DestroyGrp(ch);
        g_ch[ch].vpss_up = 0;
    }
}

#ifdef HI_CAPTURE
static void analog_park(int ch);
static void analog_unpark(int ch);
#endif

void hal_dec_close(int ch)
{
    if (ch < 0 || ch >= MAX_CH) return;
    vo_lock();
    dec_teardown(ch);
#ifdef HI_CAPTURE
    analog_unpark(ch);
#endif
    vo_unlock();
}

/* A VDEC per channel, each with its private picture pool in the MMZ
 * (sized by the SPS): no separate heap to count here. */

void hal_dec_stats(hal_dec_stats_t *out)
{
#ifdef HI_CAPTURE
    *out = (hal_dec_stats_t){ 0, hal_caps()->mode->ip_max, -1, -1 };
#else
    *out = (hal_dec_stats_t){ 0, MAX_CH, -1, -1 };
#endif
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_CH; ++i) out->open += g_ch[i].codec != VG_CODEC_NONE;
    pthread_mutex_unlock(&g_lock);
}

int hal_dec_open(int ch, vg_codec_t codec, const vg_stream_info_t *si)
{
    if (ch < 0 || ch >= MAX_CH || codec == VG_CODEC_NONE) return -1;
    if (!HI_DEC_H265 && codec != VG_CODEC_H264) return -1;     /* no H.265 decoder on this SoC */
    if (si->width > g_caps.dec_max_w || si->height > g_caps.dec_max_h) return -1;
    HI_S32 rc;
    /* Create/destroy of MPP objects is serialized across channel threads. */
    vo_lock();
    dec_teardown(ch);
#ifdef HI_CAPTURE
    analog_park(ch);
#endif

    VPSS_GRP_ATTR_S ga;
    memset(&ga, 0, sizeof ga);
    ga.u32MaxW   = (si->width + 15) & ~15u;
    ga.u32MaxH   = (si->height + 15) & ~15u;
    ga.enPixFmt  = PIXEL_FORMAT_YUV_SEMIPLANAR_420;
    ga.enDieMode = VPSS_DIE_MODE_NODIE;
    VPSS_CHN_ATTR_S ca;
    memset(&ca, 0, sizeof ca);
    if ((rc = HI_MPI_VPSS_CreateGrp(ch, &ga)) != HI_SUCCESS) {
        fprintf(stderr, HI_SOC ": VPSS_CreateGrp(%d) 0x%x\n", ch, rc);
        goto fail;
    }
    g_ch[ch].vpss_up = 1;
    g_ch[ch].pic_w = si->width;
    g_ch[ch].pic_h = si->height;
    grp_crop(ch);
    if (g_ch[ch].tile.w) chn_aspect(ch);            /* 0:0 is the new picture's own shape */
    MPP_CHN_S vpss = { .enModId = HI_ID_VPSS, .s32DevId = ch, .s32ChnId = 0 };
    MPP_CHN_S vo   = { .enModId = HI_ID_VOU, .s32DevId = HI_DISPLAY_VO_LAYER, .s32ChnId = ch };
    if ((rc = HI_MPI_VPSS_SetChnAttr(ch, 0, &ca)) != HI_SUCCESS ||
        (rc = HI_MPI_VPSS_EnableChn(ch, 0)) != HI_SUCCESS ||
        (rc = HI_MPI_VPSS_StartGrp(ch)) != HI_SUCCESS ||
        (rc = HI_MPI_SYS_Bind(&vpss, &vo)) != HI_SUCCESS) {
        fprintf(stderr, HI_SOC ": VPSS %d start 0x%x\n", ch, rc);
        goto fail;
    }

    PAYLOAD_TYPE_E pt = codec == VG_CODEC_H264 ? PT_H264 : PT_H265;
    VDEC_CHN_ATTR_S a;
    memset(&a, 0, sizeof a);
    a.enType       = pt;
    /* The smallest stream buffer vdec.ko takes is half a raw picture
     * ("Buffer size ... is not enough" below that), whatever the bitrate;
     * it also sizes the decoder's SCD buffer, so stay at the minimum. */
    a.u32BufSize   = si->width * si->height * 3 / 4;
    a.u32Priority  = 5;
    a.u32PicWidth  = si->width;
    a.u32PicHeight = si->height;
    a.stVdecVideoAttr.enMode             = VIDEO_MODE_FRAME;
    a.stVdecVideoAttr.u32RefFrameNum     = si->refs;
    a.stVdecVideoAttr.bTemporalMvpEnable = codec == VG_CODEC_H265;

    HI_U32 blk;
    VB_PIC_BLK_SIZE(si->width, si->height, pt, blk);
    unsigned n_blk = si->refs + PIC_BLKS_EXTRA;

    HI_MPI_VDEC_SetChnVBCnt(ch, n_blk);
    if ((rc = HI_MPI_VDEC_CreateChn(ch, &a)) != HI_SUCCESS) {
        fprintf(stderr, HI_SOC ": VDEC_CreateChn(%d) %ux%u: 0x%x (needs ~%u MB of MMZ)\n",
                ch, si->width, si->height, rc, (blk * n_blk + a.u32BufSize) >> 20);
        goto fail;
    }
    g_ch[ch].codec = codec;                         /* from here dec_teardown destroys it */
    VDEC_PRTCL_PARAM_S pp;
    if (HI_MPI_VDEC_GetProtocolParam(ch, &pp) == HI_SUCCESS) {
        pp.enType = pt;
        if (codec == VG_CODEC_H264) {
            pp.stH264PrtclParam.s32MaxSpsNum   = 32;
            pp.stH264PrtclParam.s32MaxPpsNum   = 256;
            pp.stH264PrtclParam.s32MaxSliceNum = 100;
        } else {
            pp.stH265PrtclParam.s32MaxVpsNum          = 16;
            pp.stH265PrtclParam.s32MaxSpsNum          = 16;
            pp.stH265PrtclParam.s32MaxPpsNum          = 64;
            pp.stH265PrtclParam.s32MaxSliceSegmentNum = 100;
        }
        HI_MPI_VDEC_SetProtocolParam(ch, &pp);
    }
    /* Live view: show the newest picture, drop late ones. */
    HI_MPI_VDEC_SetDisplayMode(ch, VIDEO_DISPLAY_MODE_PREVIEW);

    MPP_CHN_S vdec = { .enModId = HI_ID_VDEC, .s32DevId = 0, .s32ChnId = ch };
    if ((rc = HI_MPI_SYS_Bind(&vdec, &vpss)) != HI_SUCCESS ||
        (rc = HI_MPI_VDEC_StartRecvStream(ch)) != HI_SUCCESS) {
        fprintf(stderr, HI_SOC ": VDEC %d start 0x%x\n", ch, rc);
        goto fail;
    }
    vo_unlock();
    fprintf(stderr, HI_SOC ": decoder %d: %ux%u, %u pictures, ~%u MB\n",
            ch, si->width, si->height, n_blk, (blk * n_blk + a.u32BufSize) >> 20);
    return 0;
fail:
    dec_teardown(ch);
#ifdef HI_CAPTURE
    analog_unpark(ch);
#endif
    vo_unlock();
    return -1;
}

int hal_dec_send(int ch, const vg_au_t *au)
{
    if (ch < 0 || ch >= MAX_CH || g_ch[ch].codec == VG_CODEC_NONE) return -1;
    VDEC_STREAM_S s = {
        .pu8Addr      = (HI_U8 *)au->data,
        .u32Len       = (HI_U32)au->len,
        .u64PTS       = au->pts_us,
        .bEndOfFrame  = HI_TRUE,
        .bEndOfStream = HI_FALSE,
    };
    HI_S32 rc = HI_MPI_VDEC_SendStream(ch, &s, SEND_TIMEOUT_MS);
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
        HI_S32 rc = g_ch[ch].vo_up ? HI_MPI_VO_HideChn(HI_DISPLAY_VO_LAYER, ch) : HI_SUCCESS;
        if (rc == HI_SUCCESS) catch_up_begin(&g_ch[ch].cu, hi_catch_now());
        else fprintf(stderr, HI_SOC ": VO_HideChn(%d) 0x%x: the pictures of the past show\n", ch, rc);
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

#ifndef HI_CAPTURE
/* ---- capture: none on this SoC ------------------------------------------------ */

int  hal_cap_start(int in, int ch, hal_cap_cb cb, void *user) { (void)in; (void)ch; (void)cb; (void)user; return -1; }
void hal_cap_stop(int in) { (void)in; }
int  hal_cap_signal(int in) { (void)in; return 0; }
int  hal_cap_sub_start(int in, hal_cap_cb cb, void *user) { (void)in; (void)cb; (void)user; return -1; }
void hal_cap_sub_stop(int in) { (void)in; }
int  hal_cap_force_idr(int in, int sub) { (void)in; (void)sub; return -1; }
void hal_cap_status(int in, hal_cap_status_t *st) { (void)in; *st = (hal_cap_status_t){ 0 }; }
int  hal_cap_jpeg(int in, unsigned char **jpeg, size_t *len, int timeout_ms) { (void)in; (void)jpeg; (void)len; (void)timeout_ms; return -1; }
/* No decoder chip: no coax control, no picture adjustments (hal_analog.h). */
unsigned hal_analog_caps(int in) { (void)in; return 0; }
unsigned hal_coax_cmds(int in) { (void)in; return 0; }
int  hal_coax_protocol(int in, const char *proto, char *now, unsigned cap)
{
    (void)in; (void)proto;
    if (now && cap) now[0] = 0;
    return -1;
}
int  hal_coax_send(int in, int cmd) { (void)in; (void)cmd; return -1; }
int  hal_pic_set(int in, int which, int value) { (void)in; (void)which; (void)value; return -1; }
/* No decoder chip: no signal kinds to choose (hal_analog.h). */
unsigned hal_signal_caps(int in) { (void)in; return 0; }
int  hal_signal_now(int in) { (void)in; return HAL_SIG_AUTO; }
int  hal_signal_set(int in, int sig) { (void)in; (void)sig; return -1; }
/* No analog inputs: nothing follows the mode here. */
void hal_mode_set(const hal_run_mode_t *m) { (void)m; }
#else
/* ---- analog capture: started by the first capture:N camera ------------------- */

/* Input `in`'s VPSS group into channel `ch`'s VO tile, placed as a
 * decoder's picture is. Under g_lock. */
static int analog_show(int in, int ch)
{
    int achn, grp = hi_cap_grp(in, &achn);
    if (grp < 0 || ch < 0 || ch >= MAX_CH) return -1;
    if (g_ch[ch].analog) return g_ch[ch].analog == in + 1 ? 0 : -1;
    /* A decoder (playback) has the tile: the input goes back when it closes. */
    if (g_ch[ch].codec != VG_CODEC_NONE) {
        g_ch[ch].parked = in + 1;
        return 0;
    }
    MPP_CHN_S vpss = { .enModId = HI_ID_VPSS, .s32DevId = grp, .s32ChnId = achn };
    MPP_CHN_S vo = { .enModId = HI_ID_VOU, .s32DevId = HI_DISPLAY_VO_LAYER, .s32ChnId = ch };
    HI_S32 rc = HI_MPI_SYS_Bind(&vpss, &vo);
    if (rc != HI_SUCCESS) {
        fprintf(stderr, HI_SOC ": input %d to tile %d: 0x%x\n", in, ch, rc);
        return -1;
    }
    unsigned w, h;
    hi_cap_size(&w, &h);
    g_ch[ch].analog = in + 1;
    g_ch[ch].agrp = grp;
    g_ch[ch].achn = achn;
    g_ch[ch].pic_w = w;                             /* the pipeline's capture */
    g_ch[ch].pic_h = h;
    if (g_ch[ch].scr.w) tile_place(ch);
    return 0;
}

/* The input's group off VO channel `ch` (its tile stays wanted). Under g_lock. */
static void analog_unbind(int ch)
{
    MPP_CHN_S vpss = { .enModId = HI_ID_VPSS, .s32DevId = g_ch[ch].agrp, .s32ChnId = g_ch[ch].achn };
    MPP_CHN_S vo = { .enModId = HI_ID_VOU, .s32DevId = HI_DISPLAY_VO_LAYER, .s32ChnId = ch };
    HI_MPI_SYS_UnBind(&vpss, &vo);
    if (g_ch[ch].vo_up) HI_MPI_VO_DisableChn(HI_DISPLAY_VO_LAYER, ch);
    g_ch[ch].vo_up = g_ch[ch].analog = 0;
    g_ch[ch].pic_w = g_ch[ch].pic_h = 0;
}

/* A decoder opens on a channel that shows an analog input (playback
 * borrows the live view's channels): the input leaves the VO channel to
 * it until the decoder closes. Under g_lock. */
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
        fprintf(stderr, HI_SOC ": input %d back to tile %d failed\n", in, ch);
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
        /* No mode told: every input at the platform's format. */
        m.analog = g_mode_budget.analog_inputs;
        m.afmt = g_mode_budget.analog_fmt;
    }
    if (hi_cap_start(&m) < 0) {
        fprintf(stderr, HI_SOC ": video pipeline failed\n");
        hi_cap_stop();                              /* what it got as far as */
        return -1;
    }
    g_vi_up = 1;
    return 0;
}

int hal_cap_start(int in, int ch, hal_cap_cb cb, void *user)
{
    vo_lock();
    if (g_run.analog > 0 && in >= g_run.analog) {
        fprintf(stderr, HI_SOC ": capture:%d refused: the mode has %d analog inputs\n", in, g_run.analog);
        vo_unlock();
        return -1;
    }
    if (pipe_up() < 0 || analog_show(in, ch) < 0) {
        vo_unlock();
        return -1;
    }
    int ve = hi_cap_venc(in);
    vo_unlock();
    if (ve < 0 || hi_cap_reader_start(ve, cb, user) < 0) {
        vo_lock();
        analog_hide(in);
        vo_unlock();
        return -1;
    }
    return 0;
}

void hal_cap_stop(int in)
{
    if (in < 0 || in >= HI_CAP_IN_MAX) return;
    int ve = hi_cap_venc(in);
    if (ve >= 0) hi_cap_reader_stop(ve);
    vo_lock();
    analog_hide(in);
    vo_unlock();
}

int hal_cap_sub_start(int in, hal_cap_cb cb, void *user)
{
    if (in < 0 || in >= HI_CAP_IN_MAX) return -1;
    vo_lock();
    int ve = pipe_up() == 0 ? hi_cap_sub_start(in) : -1;
    vo_unlock();
    if (ve < 0) return -1;
    if (hi_cap_reader_start(ve, cb, user) < 0) {
        vo_lock();
        hi_cap_sub_stop(in);
        vo_unlock();
        return -1;
    }
    return 0;
}

void hal_cap_sub_stop(int in)
{
    if (in < 0 || in >= HI_CAP_IN_MAX) return;
    hi_cap_reader_stop(hi_cap_sub_venc(in));
    vo_lock();
    if (g_vi_up) hi_cap_sub_stop(in);
    vo_unlock();
}

int hal_cap_force_idr(int in, int sub)
{
    if (in < 0 || in >= HI_CAP_IN_MAX) return -1;
    return hi_cap_force_idr(sub ? hi_cap_sub_venc(in) : hi_cap_venc(in));
}

void hal_cap_status(int in, hal_cap_status_t *st) { afe_host_status(in, st); }

int hal_cap_signal(int in)
{
    hal_cap_status_t st;
    afe_host_status(in, &st);
    if (st.known) return st.signal;
    int ve = g_vi_up ? hi_cap_venc(in) : -1;
    return ve >= 0 && hi_cap_reader_active(ve);
}

int hal_cap_jpeg(int in, unsigned char **jpeg, size_t *len, int timeout_ms)
{
    *jpeg = NULL;
    *len = 0;
    return g_vi_up ? hi_cap_jpeg(in, jpeg, len, timeout_ms) : -1;
}

unsigned hal_analog_caps(int in) { return afe_host_analog_caps(in); }
unsigned hal_coax_cmds(int in) { return afe_host_coax_cmds(in); }
int hal_coax_protocol(int in, const char *proto, char *now, unsigned cap)
{
    return afe_host_coax_protocol(in, proto, now, cap);
}
int hal_coax_send(int in, int cmd) { return afe_host_coax_send(in, cmd); }
int hal_pic_set(int in, int which, int value) { return afe_host_pic_set(in, which, value); }
unsigned hal_signal_caps(int in) { return afe_host_signal_caps(in); }
int hal_signal_now(int in) { return afe_host_signal_now(in); }
int hal_signal_set(int in, int sig) { return afe_host_signal_set(in, sig); }

void hal_mode_set(const hal_run_mode_t *m)
{
    g_run = *m;
    if (g_run.analog > HI_CAP_IN_MAX) g_run.analog = HI_CAP_IN_MAX;
}
#endif

/* ---- output mode ------------------------------------------------------------------- */

int hal_display_modes(vg_mode_t *out, int max)
{
    int n = 0;
    for (int i = 0; i < N_MODES && n < max; ++i) out[n++] = k_modes[i].m;
    return n;
}

void hal_display_mode(vg_mode_t *cur)
{
    *cur = g_mode >= 0 ? k_modes[g_mode].m : (vg_mode_t){ 0, 0, 0 };
}

int hal_display_preferred(vg_mode_t *m)
{
    int i = sink_mode(0);
    if (i < 0) return -1;
    *m = k_modes[i].m;
    return 0;
}

/* The channels off (VO refuses to disable a layer that has them on), HDMI
 * and VO stopped, then up again at `mode`. g_lock held. */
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
    if (mode < 0 || !g_sw) return -1;               /* no such mode, or before hal_init */
    vo_lock();
    if (mode == g_mode) {
        vo_unlock();
        return 0;
    }
    int old = g_mode, rc;
    if (old < 0) {
        /* down since a switch failed both ways: start it, VO being off */
        rc = output_up(mode);
    } else if ((rc = switch_to(mode)) < 0 && switch_to(old) < 0) {
        fprintf(stderr, HI_SOC ": could not go back to %ux%u@%u either: no output until a mode starts\n",
                k_modes[old].m.w, k_modes[old].m.h, k_modes[old].m.hz);
        hi_display_hdmi_stop();
        hi_display_vo_stop();
        g_mode = -1;                                /* the next set_mode starts it, whatever the mode */
    }
    int now = g_mode;
    vo_unlock();
    if (now >= 0)
        fprintf(stderr, HI_SOC ": display %ux%u@%u%s\n", k_modes[now].m.w, k_modes[now].m.h,
                k_modes[now].m.hz, rc < 0 ? " (the new mode failed)" : "");
    return rc;
}

/*
 * The zero channel's video and snapshots. VO composes its channels into
 * the output as it scans it out (one region per channel, read straight
 * from VPSS's pictures): there is no composed picture to read, and VO's
 * write-back (WBC, behind HI_MPI_VO_GetScreenFrame) would cost a
 * picture's worth of memory traffic every frame. What VO shows in a
 * channel can be had at any time, though: HI_MPI_VO_GetChnFrame lends the
 * picture on screen, which VPSS has already scaled (and cropped, in fill
 * or under a zoom) for the channel's rectangle. So each tile's picture is
 * borrowed, mapped, scaled into the screen where VO shows it (chn_video,
 * mapped back through the margins) and handed back at once; nothing is
 * kept and nothing changes in the video path, so with no viewer it costs
 * nothing. The pictures are linear semi-planar 4:2:0 (VO takes nothing
 * compressed unless its layer is told to, hi_display.c never does); any
 * other is logged once and the tile left black.
 */
static int g_grab;                                  /* hal_display_grab_keep: on */

void hal_display_grab_keep(int on)
{
    pthread_mutex_lock(&g_grab_lock);
    g_grab = on != 0;
    pthread_mutex_unlock(&g_grab_lock);
}

/* VO channel ch's picture on screen, borrowed for at most timeout_ms
 * (0: what is there now): 0 with *f set (hand it back: chn_unborrow), or
 * -1 (no picture, or one this code cannot read: logged once). */
static int chn_borrow(int ch, VIDEO_FRAME_INFO_S *f, int timeout_ms)
{
    memset(f, 0, sizeof *f);
    if (HI_MPI_VO_GetChnFrame(HI_DISPLAY_VO_LAYER, ch, f, timeout_ms) != HI_SUCCESS) return -1;
    const VIDEO_FRAME_S *v = &f->stVFrame;
    static int told;
    if (v->enPixelFormat != PIXEL_FORMAT_YUV_SEMIPLANAR_420 || v->enVideoFormat != VIDEO_FORMAT_LINEAR ||
        v->enCompressMode != COMPRESS_MODE_NONE || !v->u32PhyAddr[0] || !v->u32PhyAddr[1] || v->u32Width < 2 ||
        v->u32Height < 2 || v->u32Stride[0] < v->u32Width || v->u32Stride[1] < v->u32Width) {
        if (!told++)
            fprintf(stderr, HI_SOC ": VO channel %d shows a picture of format %d, layout %d, compression %d "
                    "(%ux%u): not linear semi-planar 4:2:0, its tile stays black in the zero channel\n", ch,
                    v->enPixelFormat, v->enVideoFormat, v->enCompressMode, v->u32Width, v->u32Height);
        HI_MPI_VO_ReleaseChnFrame(HI_DISPLAY_VO_LAYER, ch, f);
        return -1;
    }
    return 0;
}

/* The borrowed picture's planes mapped (cached, then invalidated: VPSS
 * wrote them behind the CPU): 0, or -1 with nothing mapped. */
typedef struct {
    hi_sp420_t p;
    void      *my, *mc;
    HI_U32     ly, lc;
} chn_map_t;

static int chn_map(const VIDEO_FRAME_INFO_S *f, chn_map_t *m)
{
    const VIDEO_FRAME_S *v = &f->stVFrame;
    unsigned w = v->u32Width & ~1u, h = v->u32Height & ~1u;
    memset(m, 0, sizeof *m);
    m->ly = v->u32Stride[0] * h;
    m->lc = v->u32Stride[1] * (h / 2);
    m->my = HI_MPI_SYS_MmapCache(v->u32PhyAddr[0], m->ly);
    m->mc = m->my ? HI_MPI_SYS_MmapCache(v->u32PhyAddr[1], m->lc) : NULL;
    if (!m->my || !m->mc) {
        if (m->my) HI_MPI_SYS_Munmap(m->my, m->ly);
        static int told;
        if (!told++) fprintf(stderr, HI_SOC ": zero channel: HI_MPI_SYS_MmapCache failed\n");
        return -1;
    }
    HI_MPI_SYS_MflushCache(v->u32PhyAddr[0], m->my, m->ly);
    HI_MPI_SYS_MflushCache(v->u32PhyAddr[1], m->mc, m->lc);
    m->p = (hi_sp420_t){ m->my, m->mc, w, h, v->u32Stride[0], v->u32Stride[1] };
    return 0;
}

static void chn_unmap(chn_map_t *m)
{
    HI_MPI_SYS_Munmap(m->my, m->ly);
    HI_MPI_SYS_Munmap(m->mc, m->lc);
}

/* A picture decoded on the side (hal_decoder.h): the last VDEC channel,
 * past the tiles' (VDEC_MAX_CHN_NUM is 32 or 64, the tiles 16), created
 * for the keyframe's codec and size with its own private pool, bound to
 * nothing, its pictures linear and uncompressed (VDEC_CHN_PARAM_S) so the
 * CPU reads them as rows; the keyframe sent with the end of the stream so
 * the picture comes out at once (HI_MPI_VDEC_GetImage), copied, and the
 * channel destroyed: its MMZ given back before this returns. Not run on
 * a board yet. */
#define STILL_CHN (VDEC_MAX_CHN_NUM - 1)
static pthread_mutex_t g_still_lock = PTHREAD_MUTEX_INITIALIZER;

int hal_dec_still(vg_codec_t codec, const vg_stream_info_t *si, const vg_au_t *key, unsigned shrink, int timeout_ms,
                  hal_pic_t *pic, char *why, size_t cap)
{
#if VDEC_MAX_CHN_NUM > MAX_CH
    if (codec != VG_CODEC_H264 && (codec != VG_CODEC_H265 || !HI_DEC_H265)) {
        snprintf(why, cap, "%s is not decoded here", vg_codec_name(codec));
        return -1;
    }
    if (!si || !si->width || !si->height || !key || !key->len) {
        snprintf(why, cap, "no picture size or keyframe");
        return -1;
    }
    if (si->width > g_caps.dec_max_w || si->height > g_caps.dec_max_h) {
        snprintf(why, cap, "%ux%u is past the decoder's %ux%u", si->width, si->height, g_caps.dec_max_w,
                 g_caps.dec_max_h);
        return -1;
    }
    PAYLOAD_TYPE_E pt = codec == VG_CODEC_H264 ? PT_H264 : PT_H265;
    VDEC_CHN_ATTR_S a;
    memset(&a, 0, sizeof a);
    a.enType = pt;
    /* the least stream buffer vdec.ko takes (hal_dec_open), or the
     * keyframe's own size where that is larger */
    a.u32BufSize = si->width * si->height * 3 / 4;
    if (a.u32BufSize < key->len + 4096) a.u32BufSize = (HI_U32)key->len + 4096;
    a.u32Priority = 1;
    a.u32PicWidth = si->width;
    a.u32PicHeight = si->height;
    a.stVdecVideoAttr.enMode = VIDEO_MODE_FRAME;
    a.stVdecVideoAttr.u32RefFrameNum = si->refs;
    a.stVdecVideoAttr.bTemporalMvpEnable = codec == VG_CODEC_H265;
    HI_U32 blk;
    VB_PIC_BLK_SIZE(si->width, si->height, pt, blk);
    unsigned n_blk = si->refs + PIC_BLKS_EXTRA;     /* as a tile's: the decoder waits for no block */
    pthread_mutex_lock(&g_still_lock);
    HI_S32 rc;
    int made = 0, got = 0, out = -1;
    VIDEO_FRAME_INFO_S f;
    memset(&f, 0, sizeof f);
    HI_MPI_VDEC_SetChnVBCnt(STILL_CHN, n_blk);
    if ((rc = HI_MPI_VDEC_CreateChn(STILL_CHN, &a)) != HI_SUCCESS) {
        snprintf(why, cap, "no decoder for %ux%u now (0x%x: needs ~%u MB of MMZ)", si->width, si->height, rc,
                 (blk * n_blk + a.u32BufSize) >> 20);
        goto done;
    }
    made = 1;
    VDEC_CHN_PARAM_S cp;
    if (HI_MPI_VDEC_GetChnParam(STILL_CHN, &cp) == HI_SUCCESS) {
        cp.enVideoFormat = VIDEO_FORMAT_LINEAR;
        cp.enCompressMode = COMPRESS_MODE_NONE;
        cp.s32DecMode = 2;                      /* I pictures only: there is nothing else */
        HI_MPI_VDEC_SetChnParam(STILL_CHN, &cp);
    }
    HI_MPI_VDEC_SetDisplayMode(STILL_CHN, VIDEO_DISPLAY_MODE_PLAYBACK);
    if ((rc = HI_MPI_VDEC_StartRecvStream(STILL_CHN)) != HI_SUCCESS) {
        snprintf(why, cap, "the decoder did not start (0x%x)", rc);
        goto done;
    }
    VDEC_STREAM_S st = {
        .pu8Addr = (HI_U8 *)key->data,
        .u32Len = (HI_U32)key->len,
        .u64PTS = key->pts_us,
        .bEndOfFrame = HI_TRUE,
        .bEndOfStream = HI_TRUE,                /* the picture out now, not held for the next */
    };
    if ((rc = HI_MPI_VDEC_SendStream(STILL_CHN, &st, timeout_ms > 0 ? timeout_ms : 500)) != HI_SUCCESS) {
        snprintf(why, cap, "HI_MPI_VDEC_SendStream 0x%x", rc);
        goto done;
    }
    if ((rc = HI_MPI_VDEC_GetImage(STILL_CHN, &f, timeout_ms > 0 ? timeout_ms : 500)) != HI_SUCCESS) {
        snprintf(why, cap, "no picture in %d ms (0x%x)", timeout_ms, rc);
        goto done;
    }
    got = 1;
    const VIDEO_FRAME_S *v = &f.stVFrame;
    if (v->enPixelFormat != PIXEL_FORMAT_YUV_SEMIPLANAR_420 || v->enVideoFormat != VIDEO_FORMAT_LINEAR ||
        v->enCompressMode != COMPRESS_MODE_NONE || !v->u32PhyAddr[0] || !v->u32PhyAddr[1] || v->u32Width < 2 ||
        v->u32Height < 2 || v->u32Stride[0] < v->u32Width || v->u32Stride[1] < v->u32Width) {
        snprintf(why, cap, "the decoder's picture is format %d, layout %d, compression %d: not linear 4:2:0",
                 v->enPixelFormat, v->enVideoFormat, v->enCompressMode);
        goto done;
    }
    chn_map_t m;
    if (chn_map(&f, &m) < 0) {
        snprintf(why, cap, "the picture could not be mapped");
        goto done;
    }
    out = hi_pic_copy(&m.p, shrink, pic);
    chn_unmap(&m);
    if (out < 0) snprintf(why, cap, "out of memory");
done:
    if (got) HI_MPI_VDEC_ReleaseImage(STILL_CHN, &f);
    if (made) {
        HI_MPI_VDEC_StopRecvStream(STILL_CHN);
        HI_MPI_VDEC_DestroyChn(STILL_CHN);
    }
    pthread_mutex_unlock(&g_still_lock);
    if (out == 0)
        fprintf(stderr, HI_SOC ": still: %s %ux%u decoded on VDEC %d\n", vg_codec_name(codec), pic->w, pic->h,
                STILL_CHN);
    return out;
#else
    (void)codec, (void)si, (void)key, (void)timeout_ms, (void)pic;
    snprintf(why, cap, "no VDEC channel past the tiles' on this SoC");
    return -1;
#endif
}

int hal_display_grab(const hal_pic_t *pic)
{
    vg_rect_t t[MAX_CH];
    pthread_mutex_lock(&g_grab_lock);           /* first: the channels stay as read (vo_lock) */
    pthread_mutex_lock(&g_lock);
    for (int ch = 0; ch < MAX_CH; ++ch) {
        t[ch] = (vg_rect_t){ 0, 0, 0, 0 };
        if (!g_ch[ch].vo_up || (g_ch[ch].codec == VG_CODEC_NONE && !CH_ANALOG(ch)) || g_mode < 0) continue;
        vg_rect_t v;
        chn_video(ch, &v);
        v.x += g_ch[ch].out.x;
        v.y += g_ch[ch].out.y;
        t[ch] = hi_pic_screen_rect(&v, &g_inner, pic->w, pic->h);
    }
    pthread_mutex_unlock(&g_lock);
    int on = g_grab;
    unsigned char *row = NULL;
    size_t row_len = 0;
    for (int ch = 0; ch < MAX_CH && on; ++ch) {
        VIDEO_FRAME_INFO_S f;
        chn_map_t m;
        if (!t[ch].w || chn_borrow(ch, &f, 0) < 0) continue;
        if (chn_map(&f, &m) == 0) {
            size_t need = m.p.ys > m.p.cs ? m.p.ys : m.p.cs;
            if (need > row_len) {
                free(row);
                row = malloc(need);
                row_len = row ? need : 0;
            }
            if (row) hi_pic_draw(pic, &t[ch], &m.p, row);
            chn_unmap(&m);
        }
        HI_MPI_VO_ReleaseChnFrame(HI_DISPLAY_VO_LAYER, ch, &f);
    }
    pthread_mutex_unlock(&g_grab_lock);
    free(row);
    return on ? 0 : -1;
}

/* A snapshot's picture: VO's, as the zero channel borrows it, at the size
 * VPSS scales it to for the tile. A channel off the screen has no VO
 * channel to read (and with dec_shown_only 0 still a decoder, whose
 * pictures VPSS only scales for VO). */
int hal_display_still(int ch, hal_pic_t *pic, int timeout_ms)
{
    if (ch < 0 || ch >= MAX_CH) return -1;
    VIDEO_FRAME_INFO_S f;
    chn_map_t m;
    struct timespec t0, t;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        /* As the zero channel borrows: g_grab_lock from the look at the
         * channel to the picture's return (vo_lock), let go of while it
         * waits for one. */
        pthread_mutex_lock(&g_grab_lock);
        pthread_mutex_lock(&g_lock);
        int on = g_ch[ch].vo_up && (g_ch[ch].codec != VG_CODEC_NONE || CH_ANALOG(ch));
        pthread_mutex_unlock(&g_lock);
        if (!on) {
            pthread_mutex_unlock(&g_grab_lock);
            return -1;
        }
        if (chn_borrow(ch, &f, 0) == 0) {
            int rc = -1;
            if (chn_map(&f, &m) == 0) {
                rc = hi_pic_copy(&m.p, 1, pic);
                chn_unmap(&m);
            }
            HI_MPI_VO_ReleaseChnFrame(HI_DISPLAY_VO_LAYER, ch, &f);
            pthread_mutex_unlock(&g_grab_lock);
            return rc;
        }
        pthread_mutex_unlock(&g_grab_lock);
        clock_gettime(CLOCK_MONOTONIC, &t);
        if ((t.tv_sec - t0.tv_sec) * 1000 + (t.tv_nsec - t0.tv_nsec) / 1000000 >= timeout_ms) return -1;
        nanosleep(&(struct timespec){ 0, 20 * 1000 * 1000 }, NULL);
    }
}

/* ---- the output's adjustments: margins, picture, HDMI sound ---------------------------- */

int hal_display_set_margins(const vg_margins_t *m)
{
    vo_lock();
    if (m->top == g_margins.top && m->bottom == g_margins.bottom && m->left == g_margins.left &&
        m->right == g_margins.right) {
        vo_unlock();
        return 0;
    }
    g_margins = *m;
    if (g_mode < 0) {                               /* before hal_init: kept for it */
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
    fprintf(stderr, HI_SOC ": margins %u/%u/%u/%u %%: the screen at %d,%d %dx%d%s\n", m->top, m->bottom,
            m->left, m->right, in.x, in.y, in.w, in.h, rc < 0 ? " (the UI layer did not follow)" : "");
    return rc;
}

/*
 * The picture: VO's CSC, on the video layer and on the UI's graphics
 * layer (G0), so the presets look the same on both, as one colour engine
 * after the mix does elsewhere. Luma, contrast, hue and saturation are
 * VO's own 0..100 with 50 their unity; the matrix is the one each layer
 * reports, read once and kept. VO has no sharpness: that value is not
 * used here. VO forgets its CSC when the device stops: a new mode sets
 * it again (output_up). g_lock held, or before any other thread runs.
 */
#define UI_GFX_LAYER 0                              /* G0, hifb's /dev/fb0 */
static struct {
    int          read;                              /* 1 the layers' own were read, -1 could not be */
    VO_CSC_S     video0, gfx0;
    int          set, changed;                      /* hal_display_set_picture was called; not standard once */
    vg_picture_t p;
} g_pic;

static void csc_adj(VO_CSC_S *c, const vg_picture_t *p)
{
    c->u32Luma = p->luma > 100 ? 100 : p->luma;
    c->u32Contrast = p->contrast > 100 ? 100 : p->contrast;
    c->u32Hue = p->hue > 100 ? 100 : p->hue;
    c->u32Saturation = p->saturation > 100 ? 100 : p->saturation;
}

static void picture_apply(void)
{
    if (!g_pic.set || g_mode < 0) return;
    if (!g_pic.read) {
        HI_S32 rv = HI_MPI_VO_GetVideoLayerCSC(HI_DISPLAY_VO_LAYER, &g_pic.video0);
        HI_S32 rg = HI_MPI_VO_GetGraphicLayerCSC(UI_GFX_LAYER, &g_pic.gfx0);
        g_pic.read = rv == HI_SUCCESS ? 1 : -1;
        if (rg != HI_SUCCESS) g_pic.gfx0.enCscMatrix = VO_CSC_MATRIX_BUTT;     /* not touched */
        fprintf(stderr, HI_SOC ": picture as read: video matrix %d luma %u contrast %u hue %u saturation %u, "
                "UI matrix %d (0x%x 0x%x)\n", g_pic.video0.enCscMatrix, g_pic.video0.u32Luma,
                g_pic.video0.u32Contrast, g_pic.video0.u32Hue, g_pic.video0.u32Saturation,
                g_pic.gfx0.enCscMatrix, rv, rg);
    }
    if (g_pic.read < 0 || !g_pic.changed) return;   /* standard, never left: VO as it is */
    VO_CSC_S v = g_pic.video0, g = g_pic.gfx0;
    csc_adj(&v, &g_pic.p);
    csc_adj(&g, &g_pic.p);
    HI_S32 rv = HI_MPI_VO_SetVideoLayerCSC(HI_DISPLAY_VO_LAYER, &v), rg = HI_SUCCESS;
    if (g.enCscMatrix != VO_CSC_MATRIX_BUTT) rg = HI_MPI_VO_SetGraphicLayerCSC(UI_GFX_LAYER, &g);
    fprintf(stderr, HI_SOC ": picture: luma %u contrast %u hue %u saturation %u (video 0x%x UI 0x%x)\n",
            v.u32Luma, v.u32Contrast, v.u32Hue, v.u32Saturation, rv, rg);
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
 * HDMI sound: AO device HDMI_AO_DEV, which the chip wires to the HDMI
 * transmitter's I2S input (the SDK's audio sample plays HDMI through it),
 * at 48 kHz, 16-bit stereo, the transmitter's attributes saying the same
 * (hi_display_hdmi_start with audio). AO takes stereo as two buffers, one
 * per channel, a frame of AO_PT_PER_FRM samples at a time: the core's
 * interleaved PCM is split and gathered here. HI_MPI_AO_SetVolume (whole
 * dB, -121..+6) is the volume, 0 muted, 1..100 as (v - 100) / 2 dB (100:
 * 0 dB, never above: camera sound would clip), as on SigmaStar.
 */
#define HDMI_AO_DEV     1
#define AO_PT_PER_FRM   1024                        /* samples a frame: 21 ms */
#define AO_FRM_NUM      8                           /* frames in AO's buffer: 170 ms */
#define AO_SEND_MS      100

static struct {
    pthread_mutex_t lock;
    unsigned volume;
    int      mute, up, told;
    int16_t  l[AO_PT_PER_FRM], r[AO_PT_PER_FRM];    /* the frame being gathered */
    unsigned fill;
} g_audio = { PTHREAD_MUTEX_INITIALIZER, 80, 0, 0, 0, { 0 }, { 0 }, 0 };

static int ao_db(void) { return g_audio.volume ? ((int)g_audio.volume - 100) / 2 : -121; }

/* Under g_audio.lock, with the device up. */
static void ao_volume(void)
{
    HI_S32 r = HI_MPI_AO_SetVolume(HDMI_AO_DEV, ao_db());
    HI_S32 m = HI_MPI_AO_SetMute(HDMI_AO_DEV, g_audio.mute || !g_audio.volume ? HI_TRUE : HI_FALSE, NULL);
    if (r != HI_SUCCESS || m != HI_SUCCESS)
        fprintf(stderr, HI_SOC ": AO_SetVolume %d dB: 0x%x, SetMute: 0x%x\n", ao_db(), r, m);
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
    a.u32ClkChnCnt = 2;
    HI_S32 r = HI_MPI_AO_SetPubAttr(HDMI_AO_DEV, &a);
    if (r == HI_SUCCESS) r = HI_MPI_AO_Enable(HDMI_AO_DEV);
    if (r == HI_SUCCESS && (r = HI_MPI_AO_EnableChn(HDMI_AO_DEV, 0)) != HI_SUCCESS) HI_MPI_AO_Disable(HDMI_AO_DEV);
    if (r != HI_SUCCESS) {
        if (!g_audio.told) fprintf(stderr, HI_SOC ": no HDMI sound: AO device %d: 0x%x\n", HDMI_AO_DEV, r);
        g_audio.told = 1;
        pthread_mutex_unlock(&g_audio.lock);
        return -1;
    }
    g_audio.told = 0;
    g_audio.up = 1;
    g_audio.fill = 0;
    ao_volume();
    fprintf(stderr, HI_SOC ": HDMI sound on AO device %d, 48000 Hz stereo, %d dB%s\n", HDMI_AO_DEV, ao_db(),
            g_audio.mute ? ", muted" : "");
    pthread_mutex_unlock(&g_audio.lock);
    return 0;
}

/* The gathered frame to AO: 0, or -1 when AO failed. From the audio
 * thread, which also closes: no lock needed for the buffers. */
static int ao_send(void)
{
    AUDIO_FRAME_S f;
    memset(&f, 0, sizeof f);
    f.enBitwidth = AUDIO_BIT_WIDTH_16;
    f.enSoundmode = AUDIO_SOUND_MODE_STEREO;
    f.pVirAddr[0] = g_audio.l;
    f.pVirAddr[1] = g_audio.r;
    f.u32Len = AO_PT_PER_FRM * 2;                   /* bytes, each channel */
    int rc = -1;
    for (int tries = 0; tries < 10 && rc < 0; ++tries)
        /* Full: the output plays on, try again (the call waited already). */
        if (HI_MPI_AO_SendFrame(HDMI_AO_DEV, 0, &f, AO_SEND_MS) == HI_SUCCESS) rc = 0;
    if (rc < 0) fprintf(stderr, HI_SOC ": AO_SendFrame: no room for a second, the frame dropped\n");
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
 * The Hi3536DV100 has one AI device (AI_DEV_MAX_NUM 1), an I2S port with
 * no converter behind it on the chip: its own codec (hi_acodec, acodec.h)
 * is a DAC only, for AO device 0's line out. A microphone or line input
 * needs a codec on the board, and the one the SDK has a driver for on this
 * chip is TI's TLV320AIC31 on I2C 0 (extdrv/tlv320aic31, openhisilicon's
 * open_tlv_320aic31.ko). That module refuses to load where the chip does
 * not answer, so its device, /dev/tlv320aic31, is the sign the board has
 * an input: hal_caps()->audio_in is set from it. The codec is told the rate
 * and taken as the I2S slave of AI, which drives the clocks
 * (AIO_MODE_I2S_MASTER, as the SDK's sample pairs them); its driver's
 * reset already routes IN1L and IN2L to the left ADC at 0 dB, which is the
 * channel read here (mono, AI channel 0). 20 ms frames. The codec's
 * setup is shared with hi3520dv200 (hi_tlv320aic31.c).
 */
#define AI_DEV          0
#define AI_FRM_NUM      8
static struct {
    pthread_mutex_t lock;
    int      up;
    unsigned rate;
    int16_t  left[2048];                            /* a frame's samples not yet read */
    unsigned left_n, left_off;
    int      told;
} g_ai = { PTHREAD_MUTEX_INITIALIZER, 0, 0, { 0 }, 0, 0, 0 };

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
    if (hi_tlv_setup(rate, HI_SOC) == 0) {
        AIO_ATTR_S a;
        memset(&a, 0, sizeof a);
        a.enSamplerate = (AUDIO_SAMPLE_RATE_E)rate;
        a.enBitwidth = AUDIO_BIT_WIDTH_16;
        a.enWorkmode = AIO_MODE_I2S_MASTER;
        a.enSoundmode = AUDIO_SOUND_MODE_MONO;
        a.u32FrmNum = AI_FRM_NUM;
        a.u32PtNumPerFrm = rate / 50;
        a.u32ChnCnt = 2;                            /* I2S's two slots, each a mono channel: 0 the left */
        a.u32ClkChnCnt = 2;
        r = HI_MPI_AI_SetPubAttr(AI_DEV, &a);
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
            if ((r = HI_MPI_AI_SetChnParam(AI_DEV, 0, &cp)) != HI_SUCCESS) {
                HI_MPI_AI_DisableChn(AI_DEV, 0);
                HI_MPI_AI_Disable(AI_DEV);
            }
        }
        if (r != HI_SUCCESS && !g_ai.told) fprintf(stderr, HI_SOC ": AI device %d at %u Hz: 0x%x\n", AI_DEV, rate, r);
    }
    if (r != HI_SUCCESS) {
        if (!g_ai.told) fprintf(stderr, HI_SOC ": no audio input (the codec or AI would not start)\n");
        g_ai.told = 1;
        pthread_mutex_unlock(&g_ai.lock);
        return -1;
    }
    g_ai.told = 0;
    g_ai.up = 1;
    g_ai.rate = rate;
    g_ai.left_n = g_ai.left_off = 0;
    fprintf(stderr, HI_SOC ": audio input on AI device %d (TLV320AIC31), %u Hz mono\n", AI_DEV, rate);
    pthread_mutex_unlock(&g_ai.lock);
    return 0;
}

int hal_audio_in_read(int16_t *pcm, unsigned frames, int timeout_ms)
{
    /* One reader, which also closes: up stays while it reads. */
    if (!g_ai.up) return -1;
    if (!g_ai.left_n) {
        AUDIO_FRAME_S f;
        AEC_FRAME_S aec;
        memset(&f, 0, sizeof f);
        memset(&aec, 0, sizeof aec);
        if (HI_MPI_AI_GetFrame(AI_DEV, 0, &f, &aec, timeout_ms) != HI_SUCCESS) return 0;  /* nothing in time */
        unsigned n = f.u32Len / 2;
        if (n > sizeof g_ai.left / sizeof g_ai.left[0]) n = sizeof g_ai.left / sizeof g_ai.left[0];
        if (f.pVirAddr[0]) memcpy(g_ai.left, f.pVirAddr[0], n * 2);
        else n = 0;
        HI_MPI_AI_ReleaseFrame(AI_DEV, 0, &f, &aec);
        g_ai.left_n = n;
        g_ai.left_off = 0;
        if (!n) return 0;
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
        HI_MPI_AI_DisableChn(AI_DEV, 0);
        HI_MPI_AI_Disable(AI_DEV);
        fprintf(stderr, HI_SOC ": audio input closed\n");
        g_ai.up = 0;
    }
    pthread_mutex_unlock(&g_ai.lock);
}
/* No buzzer known on these boards (alarm_actions.buzzer_gpio names one). */
int hal_buzzer(int on) { (void)on; return -1; }

/* The die's sensor: these kernels have no thermal driver, so its registers
 * are read as OpenIPC's ipctool reads them. PERI_PMC68 bit 30 starts it
 * (measuring over and over), PERI_PMC70 bits 9:0 are the last measurement;
 * HI_TEMP_C (hi_soc.h), the chip's own line through it. */
int hal_soc_temp(void)
{
#ifdef HI_TEMP_C
    enum { PMC = 0x120e0000, PMC68 = 0x110 / 4, PMC70 = 0x118 / 4, ON = 0x40000000 };
    static volatile uint32_t *r;
    static int tried;
    if (!tried) {
        tried = 1;
        int fd = open("/dev/mem", O_RDWR | O_SYNC | O_CLOEXEC);
        void *m = fd < 0 ? MAP_FAILED : mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, PMC);
        if (m == MAP_FAILED) fprintf(stderr, HI_SOC ": the temperature sensor's registers: %s\n", strerror(errno));
        else r = m;
        if (fd >= 0) close(fd);
    }
    if (!r) return HAL_TEMP_NONE;
    if (r[PMC68] != ON) {                           /* the first measurement: with the next sample */
        r[PMC68] = ON;
        return HAL_TEMP_NONE;
    }
    int v = r[PMC70] & 0x3ff, t = HI_TEMP_C(v);
    return v && t > -40 && t < 150 ? t : HAL_TEMP_NONE;
#else
    return HAL_TEMP_NONE;
#endif
}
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

/* The Mode's NVR table (hal_mem_budget): no analytics engine on these
 * SoCs. The video memory is the MMZ as mmz.ko says it (/proc/media-mem).
 * Estimated, from the Mode's own budget (hal_mode_budget_t): every
 * layout's part is mmz_base_mb (VO at 1080p, the UI layer, the common
 * pool, the Console's encoders). A decoder, as the same Hi3536DV100
 * listed three of them (H.265 with one reference, so three pictures:
 * 2304x1296 22728 KiB, 2560x1440 27656 each): a picture 1.6 bytes a pixel
 * with its motion vectors, the stream buffer 1.25 and _Scd 1.5 of one,
 * 608 KiB more; within 0.5 % of both. Only the tiles on screen are
 * decoded; a full-screen tile decodes that channel's main stream. */
#define DEC_REFS      2                 /* a sub-stream's references, as costed */
#define DEC_MAIN_REFS 4                 /* the main stream's on the screen */
static hal_mem_budget_t g_mem;
static pthread_mutex_t  g_mem_lock = PTHREAD_MUTEX_INITIALIZER;

/* Not once and for all where there was nothing to read: the split at
 * start asks before hal_init. Under g_mem_lock. */
static void mem_read(void)
{
    const hal_mode_budget_t *b = hal_caps()->mode;
    long kb = hi_mmz_total_kb("/proc/media-mem");
    if (kb <= 0) return;
    g_mem.base_kb = b->mmz_base_mb * 1024;
    /* hal_dec_open's private pool: the references and PIC_BLKS_EXTRA
     * pictures, and the buffers. A main stream is planned with four. */
    g_mem.dec = (hal_dec_cost_t){ .align = 16, .pics = DEC_REFS + PIC_BLKS_EXTRA, .pic_num = 8, .pic_den = 5,
                                  .bs_num = 11, .bs_den = 4, .work_kb = 608 };
    g_mem.dec_refs = DEC_REFS;
    g_mem.main_pics = DEC_MAIN_REFS + PIC_BLKS_EXTRA;
    g_mem.zero_bpp = 8;
    g_mem.shown_only = 1;
    g_mem.side_subs = 7;                /* the split of eight: one large tile */
    g_mem.main_decoders = 1;
    /* 12 MP is there to choose; what every channel count runs at on 256 MB
     * is 8 MP. */
    g_mem.def_w = 3840;
    g_mem.def_h = 2160;
    g_mem.max_w = HI_DEC_MAX_W;
    g_mem.max_h = HI_DEC_MAX_H;
    g_mem.video_kb = (unsigned)kb;
}

const hal_mem_budget_t *hal_mem_budget(void)
{
    pthread_mutex_lock(&g_mem_lock);
    if (!g_mem.video_kb) mem_read();
    int known = g_mem.video_kb != 0;
    pthread_mutex_unlock(&g_mem_lock);
    return known ? &g_mem : NULL;
}
