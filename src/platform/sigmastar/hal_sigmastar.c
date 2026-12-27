/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hal_sigmastar.c — SigmaStar infinity2m NVRs (SSR621Q), on the i2m NVR
 * SDK's MI libraries (2020-03).
 *
 * Per channel i:   MI_VDEC chn k -> MI_DISP layer 0, input port i (tile i)
 *
 * with k the lowest MI_VDEC channel free when the decoder opens. The core
 * decodes only the channels on screen (dec_shown_only): 16 tiles, but the
 * media heap does not hold 16 decoders of every size, and mi_vdec may take
 * only 4 (below).
 *
 * The display drives HDMI and VGA from the same timing. The SDK has no
 * mi_hdmi: the HDMI transmitter is opensigmastar's open_hdmitx.ko, switched
 * on through open_hdmi.ko's sysfs file once the display runs.
 *
 * The output mode (k_modes) can change while running. The screen (the
 * UI's coordinates, what hal_init was given) stays: the GOP stretches the
 * UI layer to the output (sstar_fb.h), and the video layer runs at the
 * output's own size, each tile scaled to it, so the video is not scaled
 * twice.
 *
 * Margins (hal_display_set_margins, overscan.h) put everything inside the
 * output's inner rectangle: the tiles are mapped into it (to_output), the
 * UI layer and the pointer follow (sstar_fb_screen), the video layer's
 * black background shows around it.
 *
 * The picture goes into a window fitted inside the tile at the display
 * aspect ratio the core gives (hal_display_set_aspect, aspect_fit; the rest
 * of the tile shows the layer's black background), or the whole tile
 * (stretch, fill). The decoder outputs it at about the window's size and
 * follows the tile when it changes: the display enlarges pictures but does
 * not shrink them (out_size). In fill the decoder outputs the picture at
 * about the size that covers the tile, and the display's zoom-in window
 * shows the middle of it (port_zoom).
 *
 * Digital zoom (hal_display_set_zoom) is the same zoom-in window: the
 * part of what the tile shows at 1x that is zoomed (aspect_zoom, combined
 * with fill's own crop), the window shrinking only where that part
 * reaches into fit's bars. The decoder outputs the picture up to as many
 * times larger as the zoom (1, 2, 4 or 8: sstar_out_size), so the part
 * shown is the decoder's own pixels and not the window's enlarged.
 *
 * mi_disp needs the panel timings, PQ tables and memory map from /config,
 * and mi_vdec its firmware from /config/vdec_fw (paths built into the
 * modules); OpenIPC's sigmastar-osdrv-infinity2m installs them.
 */
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "sp420.h"
#include "catch_up.h"
#include "pic_order.h"
#include "mi_common_datatype.h"
#include "mi_sys.h"
#include "mi_vdec.h"
#include "mi_disp.h"

#include "aspect.h"
#include "hal.h"
#include "hal_audio.h"
#include "hal_capture.h"
#include "hal_analog.h"
#include "hal_decoder.h"
#include "hal_zero.h"
#include "hal_display.h"
#include "sstar_fb.h"
#include "sstar_geom.h"
#include "vg_thread.h"
#include "vg_wait.h"

/*
 * Channels: video layer 0 has 16 input ports (MI_DISP_INPUTPORT_MAX; the
 * SDK's display test binds layer 0's port n as DISP channel n, 0..15).
 * MI_VDEC channel numbers are handed out separately, as decoders open: the
 * SDK's mi_vdec takes 32 when the chip's efuse UUID reads zero and only 4
 * when it does not (_MI_VDEC_CreateDevice; its /proc file's MaxChnNum), so
 * with 16 cameras some may have to wait for a number (docs/platforms).
 */
#define MAX_CH          16
#define VDEC_IDS        32          /* the most mi_vdec ever takes */
_Static_assert(MAX_CH <= MI_DISP_INPUTPORT_MAX, "one input port per channel");
#define DISP_DEV        0
#define DISP_LAYER      0
/*
 * The bitstream buffer holds one access unit, which MI_VDEC takes whole.
 * Sized as the SDK's decoder samples do it, by the picture: 512 KiB up to
 * D1, 1 MiB up to 1080p, 2 MiB up to 5 MP, 4 MiB above (a 4K or 12 MP
 * camera's keyframes pass 2 MiB). A keyframe that does not fit makes
 * the decoder again with a buffer that does, up to the 4 MiB the RTSP and
 * NETIP sources pass.
 */
#define VDEC_BUF_MIN    (512u << 10)
#define VDEC_BUF_MAX    (4u << 20)
/*
 * Decoders take their buffers from the media heap (mma_heap= in the
 * bootargs, 160 MiB on 256 MiB boards), and MI_VDEC allocates the frame
 * buffers only when the first picture decodes, after MI_VDEC_CreateChn
 * has succeeded. So vigild keeps its own account: what was free with no
 * decoder open, less a reserve (the VPU's common buffer, 1.7 MiB, comes
 * with the first decoder), and an estimate per decoder (dec_footprint).
 */
#define MMA_PROC        "/proc/mi_modules/mi_sys_mma/mma_heap_name0"
#define VDEC_PROC       "/proc/mi_modules/mi_vdec/mi_vdec0"
#define MMA_RESERVE     (4ull << 20)
#define SEND_TIMEOUT_MS 20
#define SEND_TRIES      5           /* ~100 ms while the decoder catches up */
#define HDMI_SYSFS      "/sys/kernel/open_hdmi/output"
#define REOPEN_SECS     10          /* retry a decoder lost in a reset */
/* A decoder taking over from another goes on screen after this many
 * pictures, or after this long: in emulation an MI_VDEC channel bound to
 * nothing decodes nothing, so it waits for the display; the old decoder's
 * last picture stays on the port until the new one's first. */
#define TAKEOVER_PICS   2
#define TAKEOVER_MS     500
#define PORT_WAIT_MS    10000       /* the old picture at most this long */
#define PORT_CHECK_MS   20
/* A tile that changes size, and a decoder that replaces the one on screen
 * at another size, are settling (hal_display_settling) until the port
 * shows a picture at its new size: on the board the steps between showed
 * (the old picture enlarged, first across, then down; the new decoder's
 * first pictures read at the old size, a broken half-size frame), and the
 * UI covers the tile meanwhile. Not the port hidden: mi_disp takes no
 * pictures for a hidden port, and its decoder stalls. At least
 * VEIL_MIN_MS, so the display has a picture of the new size to show;
 * never more than VEIL_MAX_MS. */
#define VEIL_MIN_MS     60
#define VEIL_MAX_MS     1000
#define DISP_PROC       "/proc/mi_modules/mi_disp/mi_disp0"
#define ORDER_SLOTS     (PIC_ORDER_DEPTH + 2)

/* The Mode (hal_mode.h): an NVR of up to 16 channels, decoded only while
 * on screen (dec_shown_only); none has run on a board yet. */
static const hal_mode_budget_t g_mode_budget = { .ip_max = MAX_CH, .channels_max = MAX_CH };

/* Not const: an NVR's Mode without the live view (hal_mode_set) takes the
 * decoder, or the display too, away at hal_init. */
static hal_caps_t g_caps = {
    .name = "sigmastar", .mode = &g_mode_budget, .display = 1, .decoder = 1,
    /* H.264 and H.265 up to 4096 in either direction: XM's own firmware
     * on these boards shows 4K and 12 MP (4000x3000) cameras. Past that
     * MI_VDEC_CreateChn, and the heap's account (dec_footprint), say. */
    .dec_max_w = 4096, .dec_max_h = 4096,
    .max_channels = MAX_CH,
    /* the heap holds 16 decoders of 720p, fewer of larger pictures, and
     * mi_vdec may take only 4 (above) */
    .dec_shown_only = 1,
    .margins = 1, .picture = 1,
    .zoom = 1,                      /* the zoom-in window (port_zoom) */
    .dec_still = 1,                 /* a spare MI_VDEC channel for one keyframe */
    .video_grab = 1,                /* each tile's decoder output read (hal_display_grab) */
    /* HDMI sound: MI_AO device 3 (HDMI and line out) or 2 (hal_audio_open) */
    .audio_out = 1,
    /* the codec's microphone or line input (MI_AI, hal_audio_in_open):
     * offered, the open says whether it starts */
    .audio_in = 1,
    /* 64 Mbit/s of camera streams coming in. SigmaStar publishes no
     * SSR621Q datasheet or product brief; this is the figure every
     * SSR621Q recorder's spec sheet gives (and so, most likely, the
     * vendor's reference design): "Mstar SSR621Q platform ... Network
     * video Input/Output Bandwidth: 64Mbps/32Mbps" (Uvision NVR6116),
     * "64Mbps input" (DVC DRN-0861RN), "Incoming bandwidth 64M"
     * (Secureye ST-NVR-011). The HAL does not tell infinity2m chips
     * apart; the SSR621Q is the NVR one. */
    .max_in_kbps = 64000,
};

static struct {
    vg_codec_t       codec;         /* VG_CODEC_NONE: no decoder */
    int              vdec;          /* its MI_VDEC channel */
    unsigned long long mem;         /* its share of the heap (dec_footprint) */
    vg_stream_info_t si;            /* the stream it was opened for */
    unsigned         buf_size;      /* its bitstream buffer */
    vg_rect_t        scr;           /* the tile as given, on the screen; w == 0: not placed */
    vg_rect_t        tile;          /* ... on the output (the video layer); w == 0: not placed */
    int              asp_set;       /* hal_display_set_aspect was called: */
    vg_ratio_t       asp;           /* the picture's shape (0:0 the decoded size's) */
    vg_aspect_t      how;           /* ... and how it fills the tile */
    vg_rect_t        zoom;          /* hal_display_set_zoom's (VG_ZOOM_ONE units); w == 0: none */
    /* The part of the port's picture shown (port_zoom), in the pixels of a
     * crop_bw x crop_bh picture; w == 0: all of it. */
    vg_rect_t        crop;
    unsigned         crop_bw, crop_bh;
    unsigned         src_w, src_h;  /* what the decoder outputs */
    vg_rect_t        win;           /* the port's window on the output (port_place) */
    int              out_small;     /* the tile wants more: a new decoder at a keyframe */
    /* After a takeover the port keeps the old decoder's picture, and its
     * size (port_w x port_h), until it has a picture of the new one's. */
    int              port_wait;
    unsigned         port_w, port_h;
    struct timespec  port_checked, switched;
    int              veil;          /* settling: until its picture has its size */
    unsigned         veil_gen;      /* counts veils started: a check settles only its own */
    struct timespec  veil_at, veil_checked;
    struct {                        /* a decoder taking over, not on screen yet */
        int              on;
        int              vdec;
        vg_codec_t       codec;
        vg_stream_info_t si;
        unsigned         buf, src_w, src_h;
        unsigned long long mem;
        struct timespec  since;
    } nx;
    /* Catching up (hal_dec_catch_up): `id` is bound to nothing and its
     * pictures are taken and thrown away by catch_main until it has given
     * nearly all of those sent (catch_up.h). */
    struct {
        int              id;
        atomic_uint      sent;          /* cu.sent, counted without the lock */
        catch_up_t       cu;
    } catch;
    /* A stream with B-frames: `vdec` is not bound to the display, its
     * pictures are put in order by order_main (pic_order.h) and handed to
     * the port. Under g_lock. */
    struct {
        int                on;
        int                vdec;
        pic_order_t        o;
        unsigned           used;            /* the slots with a picture, a bit each */
        MI_SYS_BUF_HANDLE  hb[ORDER_SLOTS];
        MI_SYS_BufInfo_t   bi[ORDER_SLOTS];
        int                want;            /* a copy of the next one shown, for out_get */
        unsigned char     *copy;            /* ... here, or NULL */
        MI_SYS_BufInfo_t   copy_bi;
    } ord;
    int              too_big;       /* an AU over buf_size was reported */
    int              refused;       /* a refusal was reported (until one opens) */
    int              lost;          /* gone in a reset; reopened at a keyframe */
    vg_codec_t       lost_codec;
    unsigned         lost_buf;
    time_t           lost_at;
} g_ch[MAX_CH];
static unsigned g_sw, g_sh;         /* the screen: the UI's and the tiles' coordinates */
static unsigned g_w, g_h;           /* the output: the video layer */
static int g_mode = -1;             /* k_modes[], in force */
static vg_margins_t g_margins;      /* hal_display_set_margins */
static vg_rect_t g_inner;           /* what they leave of the output: the screen goes there */
static unsigned char g_vdec_busy[VDEC_IDS];
static unsigned g_vdec_freed[VDEC_IDS], g_vdec_frees;   /* when each was last freed */
static int g_vdec_ids = VDEC_IDS;   /* lowered to what mi_vdec takes */
static int g_open;                  /* decoders open */
static int g_mem_known;             /* MMA_PROC could be read */
static unsigned long long g_mem_budget, g_mem_used;
static unsigned long long g_mem_boot;   /* the heap free at the first hal_init (hal_mem_budget), bytes */
static hal_run_mode_t g_run;        /* the Mode in force (hal_mode_set) */
/* MI object create/destroy and port changes, across channel threads */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

const hal_caps_t *hal_caps(void) { return &g_caps; }
static void mem_init(void);
static int vdec_max_proc(void);
static void picture_apply(void);

static unsigned align_up(unsigned v, unsigned a) { return (v + a - 1) / a * a; }

/* The transmitter at the timing the display scans out. Without open_hdmi
 * only VGA has a picture, so this warns but does not fail. */
static void hdmi_output(const char *timing)
{
    FILE *f = fopen(HDMI_SYSFS, "w");
    if (!f) {
        fprintf(stderr, "sigmastar: %s missing: no HDMI output (VGA only)\n", HDMI_SYSFS);
        return;
    }
    if (fputs(timing, f) < 0 || fclose(f) != 0)
        fprintf(stderr, "sigmastar: HDMI %s failed\n", timing);
}

/*
 * The modes both the display (MI_DISP) and open_hdmi have; VGA follows
 * the same timing. The display's own list goes further (1366x768,
 * 1680x1050, 2560x1440, 4K), open_hdmi's does not. None narrower or lower
 * than the screen: the GOP enlarges the UI layer but does not shrink it
 * (fbdev.ko refuses a stretch destination smaller than its buffer, seen
 * in qemu for 1024x768: EINVAL).
 */
static const struct {
    vg_mode_t              m;
    MI_DISP_OutputTiming_e sync;
    const char            *hdmi;        /* open_hdmi's name */
} k_modes[] = {
    { { 1280, 720, 60 }, E_MI_DISP_OUTPUT_720P60, "720p60" },
    { { 1280, 720, 50 }, E_MI_DISP_OUTPUT_720P50, "720p50" },
    { { 1920, 1080, 60 }, E_MI_DISP_OUTPUT_1080P60, "1080p60" },
    { { 1920, 1080, 50 }, E_MI_DISP_OUTPUT_1080P50, "1080p50" },
    { { 1280, 1024, 60 }, E_MI_DISP_OUTPUT_1280x1024_60, "1280x1024p60" },
    { { 1440, 900, 60 }, E_MI_DISP_OUTPUT_1440x900_60, "1440x900p60" },
};
#define N_MODES (int)(sizeof k_modes / sizeof k_modes[0])

static int mode_index(const vg_mode_t *m)
{
    for (int i = 0; i < N_MODES; ++i)
        if (k_modes[i].m.w == m->w && k_modes[i].m.h == m->h && k_modes[i].m.hz == m->hz) return i;
    return -1;
}

/* The device's timing on both interfaces. HDMI first: without its panel
 * ini files in /config it fails, and nothing is shown. */
static MI_S32 disp_timing(int mode)
{
    MI_DISP_PubAttr_t pub;
    memset(&pub, 0, sizeof pub);
    pub.u32BgColor = 0x800080;                  /* YUYV black */
    pub.eIntfSync = k_modes[mode].sync;
    pub.eIntfType = E_MI_DISP_INTF_HDMI;
    MI_S32 rc = MI_DISP_SetPubAttr(DISP_DEV, &pub);
    if (rc != MI_SUCCESS) {
        fprintf(stderr, "sigmastar: MI_DISP_SetPubAttr(HDMI, %s) 0x%x\n", k_modes[mode].hdmi, rc);
        return rc;
    }
    pub.eIntfType = E_MI_DISP_INTF_VGA;
    if ((rc = MI_DISP_SetPubAttr(DISP_DEV, &pub)) != MI_SUCCESS)
        fprintf(stderr, "sigmastar: MI_DISP_SetPubAttr(VGA, %s) 0x%x\n", k_modes[mode].hdmi, rc);
    return MI_SUCCESS;
}

/* The video layer over the whole output. */
static MI_S32 layer_size(int mode)
{
    MI_DISP_VideoLayerAttr_t lay;
    memset(&lay, 0, sizeof lay);
    lay.stVidLayerSize.u16Width = k_modes[mode].m.w;
    lay.stVidLayerSize.u16Height = k_modes[mode].m.h;
    lay.stVidLayerDispWin.u16Width = k_modes[mode].m.w;
    lay.stVidLayerDispWin.u16Height = k_modes[mode].m.h;
    lay.ePixFormat = E_MI_SYS_PIXEL_FRAME_YUV_SEMIPLANAR_420;
    return MI_DISP_SetVideoLayerAttr(DISP_LAYER, &lay);
}

int hal_init(unsigned w, unsigned h, const vg_mode_t *out)
{
    vg_mode_t want = out ? *out : (vg_mode_t){ w, h, 60 };
    int mode = mode_index(&want);
    if (mode < 0) {
        vg_mode_t screen = { w, h, 60 };
        mode = mode_index(&screen);
        if (mode < 0) {
            fprintf(stderr, "sigmastar: no output mode for a %ux%u screen\n", w, h);
            return -1;
        }
        if (want.w)                     /* all zero: "auto", which is the screen's here */
            fprintf(stderr, "sigmastar: no output mode %ux%u@%u, using %s\n", want.w, want.h, want.hz,
                    k_modes[mode].hdmi);
    }
    MI_S32 rc;
    if ((rc = MI_SYS_Init()) != MI_SUCCESS) {
        fprintf(stderr, "sigmastar: MI_SYS_Init 0x%x (media modules loaded?)\n", rc);
        return -1;
    }
    /* An NVR's Mode (hal_mode_set): the menus only decode no tile; with no
     * local display, nothing is shown either (the stills' decoder and the
     * heap stay). */
    int nvr = g_run.max_w && !g_run.analog;
    if (nvr && g_run.display != HAL_DISP_LIVE) g_caps.decoder = 0;
    if (nvr && g_run.display == HAL_DISP_NONE) {
        g_caps.display = 0;
        g_sw = w;
        g_sh = h;
        mem_init();
        fprintf(stderr, "sigmastar: no local display (Operation > Mode)\n");
        return 0;
    }

    if (disp_timing(mode) != MI_SUCCESS) goto fail_sys;      /* the panel ini files, typically */
    if ((rc = MI_DISP_Enable(DISP_DEV)) != MI_SUCCESS) {
        fprintf(stderr, "sigmastar: MI_DISP_Enable 0x%x\n", rc);
        goto fail_sys;
    }
    /* A vigild that ended without its hal_shutdown (killed, or keeping the
     * screen for an upgrade) leaves the layer bound, and mi_disp refuses
     * to bind it again ("VideoLayer:0 is binded"): unbound first. */
    if ((rc = MI_DISP_BindVideoLayer(DISP_LAYER, DISP_DEV)) != MI_SUCCESS) {
        MI_DISP_DisableVideoLayer(DISP_LAYER);
        MI_DISP_UnBindVideoLayer(DISP_LAYER, DISP_DEV);
        if ((rc = MI_DISP_BindVideoLayer(DISP_LAYER, DISP_DEV)) == MI_SUCCESS)
            fprintf(stderr, "sigmastar: the video layer was left bound; bound again\n");
    }
    if (rc != MI_SUCCESS ||
        (rc = layer_size(mode)) != MI_SUCCESS ||
        (rc = MI_DISP_EnableVideoLayer(DISP_LAYER)) != MI_SUCCESS) {
        fprintf(stderr, "sigmastar: video layer 0x%x\n", rc);
        goto fail_disp;
    }
    g_sw = w;
    g_sh = h;
    g_w = k_modes[mode].m.w;
    g_h = k_modes[mode].m.h;
    g_mode = mode;
    g_inner = overscan_inner(g_w, g_h, &g_margins, 2);
    /* The UI layer to the output, also when that is the screen's size: a
     * stretch set by a vigild that ran before stays in fbdev.ko. */
    if (sstar_fb_screen(g_w, g_h, &g_inner) < 0 && (g_w != w || g_h != h))
        fprintf(stderr, "sigmastar: the UI layer is not scaled to %s\n", k_modes[mode].hdmi);
    hdmi_output(k_modes[mode].hdmi);
    fprintf(stderr, "sigmastar: display %ux%u (%s) on HDMI and VGA, screen %ux%u\n", g_w, g_h,
            k_modes[mode].hdmi, w, h);
    mem_init();
    return 0;

fail_disp:
    MI_DISP_UnBindVideoLayer(DISP_LAYER, DISP_DEV);
    MI_DISP_Disable(DISP_DEV);
fail_sys:
    MI_SYS_Exit();
    return -1;
}

static int g_keep_screen;

void hal_keep_screen(void) { g_keep_screen = 1; }

void hal_shutdown(void)
{
    for (int i = 0; i < MAX_CH; ++i) {
        hal_dec_close(i);
        hal_display_clear_tile(i);
    }
    if (g_mode < 0) {                   /* no local display (Operation > Mode) */
        MI_SYS_Exit();
        return;
    }
    MI_DISP_DisableVideoLayer(DISP_LAYER);
    MI_DISP_UnBindVideoLayer(DISP_LAYER, DISP_DEV);
    /* The UI's GOP layer is fbdev.ko's and stays on with its picture as
     * long as the display device does: the device is left enabled (the
     * video layer under the opaque UI is not needed for that). */
    if (g_keep_screen) return;
    MI_DISP_Disable(DISP_DEV);
    MI_SYS_Exit();
}

/* ---- display ------------------------------------------------------------- */

/* The tile a channel is shown in, or, while it is not placed, a quarter of
 * the screen to size the decoder for. */
static vg_rect_t tile_or_default(int ch)
{
    if (g_ch[ch].tile.w) return g_ch[ch].tile;
    return (vg_rect_t){ 0, 0, (int)g_w / 2, (int)g_h / 2 };
}

/* The shape the picture is shown at: the core's, or before the core says
 * (or when it does not know), the decoded picture's own. */
static vg_ratio_t shape_of(int ch, const vg_stream_info_t *si)
{
    if (g_ch[ch].asp_set && g_ch[ch].asp.w) return g_ch[ch].asp;
    return (vg_ratio_t){ si->width, si->height };
}

static vg_aspect_t how_of(int ch) { return g_ch[ch].asp_set ? g_ch[ch].how : VG_ASPECT_FIT; }

/*
 * The window for a picture on the output: fitted inside the tile at its
 * shape, centred (aspect_fit), or the whole tile (stretch, fill). Sizes
 * and offsets even, as the SDK's display sample has them (sstar_win).
 *
 * The size the decoder outputs: about the window's. mi_disp does not shrink
 * a picture: where the window is smaller than the picture, it shows the
 * picture's top left part (open_mhal's _HalDispIfSetInputPortAttr sets the
 * MOP ratio to 1:1 unless the window is larger), so the decoder shrinks it,
 * as the SDK's decoder sample does on every layout change, and the display
 * enlarges what is left to the window. The decoder's scaler shrinks at most
 * 8 times (the sample puts DIVP behind it beyond that), and mi_vdec rounds
 * a shrunk size up to a multiple of 8 (CalcScaleDown, which sizes the
 * scaler's frames): a multiple of 8 is asked for, rounded down, so it
 * never comes out larger than the window, and the display enlarges it by
 * the few pixels left. mi_vdec itself only checks that the size is even,
 * 8..8192 and no larger than the picture (_MI_VDEC_ChkOutputPortAttr).
 * In fill the size wanted is the whole picture's covering the window
 * (aspect_cover), of which the display shows the window's part; zoomed,
 * that times the zoom, rounded down to 2, 4 or 8 (sstar_out_size).
 */
static void out_size(int ch, const vg_stream_info_t *si, unsigned *ow, unsigned *oh)
{
    vg_rect_t t = tile_or_default(ch);
    sstar_out_size(&t, shape_of(ch, si), how_of(ch), &g_ch[ch].zoom, si->width, si->height, ow, oh);
}

/*
 * The part of the port's sw x sh picture that shows in its window
 * (sstar_port), `c`; in fill the middle of it at the window's shape
 * (aspect_crop). It goes to the display as the port's zoom-in window, in the port's source pixels (the
 * SDK's NVR demo zooms that way, against MI_DISP_GetInputPortAttr's
 * u16SrcWidth). mi_disp keeps it and crops every picture to it on its way
 * to the MOP (MHAL_DISP_InputPortSetCropAttr: the plane's address moved to
 * the corner, the source size and the scaling ratios to the part), which
 * wants every edge even (open_mhal's _HalDispIfGetInfoInputPortCrop). The
 * display enlarges only, so the part is never larger than the window: the
 * decoder's 8x limit can leave more picture than that, and then a little
 * more is cut.
 *
 * A zoom-in window, once given, stays on the port: mi_disp crops every
 * later picture to it, whatever its size, so the top left of a larger
 * picture showed, enlarged, after fill went back to fit and the tile went
 * full screen (emulation). No call takes it away, so every placement of
 * the port sets it, outside fill to all of the picture (as the SDK's NVR
 * demo ends a zoom).
 *
 * Under a digital zoom the part is the zoomed one's (sstar_port: the
 * normalised rectangle kept, the pixels worked out again for every
 * placement, so it follows a new decoder, a new picture size and fill),
 * x even as for fill: the MOP takes x's low four bits from the ADDR16
 * field (an emulator that ignores it shows the part shifted by up to 15
 * source pixels, docs/platforms/sigmastar.md). Locked.
 */
static void port_zoom(int ch, unsigned sw, unsigned sh, vg_rect_t c)
{
    int all = c.x == 0 && c.y == 0 && c.w == (int)sw && c.h == (int)sh;
    g_ch[ch].crop = all ? (vg_rect_t){ 0, 0, 0, 0 } : c;
    g_ch[ch].crop_bw = sw;
    g_ch[ch].crop_bh = sh;
    MI_DISP_VidWinRect_t z = { (MI_U16)c.x, (MI_U16)c.y, (MI_U16)c.w, (MI_U16)c.h };
    MI_S32 rc = MI_DISP_SetZoomInWindow(DISP_LAYER, ch, &z);
    if (rc != MI_SUCCESS) {
        fprintf(stderr, "sigmastar: MI_DISP_SetZoomInWindow(%d) %d,%d %dx%d of %ux%u 0x%x\n", ch, c.x, c.y, c.w,
                c.h, sw, sh, rc);
        g_ch[ch].crop = (vg_rect_t){ 0, 0, 0, 0 };
    }
}

/* Channel ch's input port: the decoder's output in its window
 * (sstar_port), which the display enlarges it (in fill or zoomed, a part
 * of it: port_zoom) to. Locked. */
static int port_place(int ch)
{
    /* the picture on the port: the old decoder's, until the new one's */
    unsigned sw = g_ch[ch].port_wait ? g_ch[ch].port_w : g_ch[ch].src_w;
    unsigned sh = g_ch[ch].port_wait ? g_ch[ch].port_h : g_ch[ch].src_h;
    vg_rect_t t = tile_or_default(ch), w, c;
    sstar_port(&t, shape_of(ch, &g_ch[ch].si), how_of(ch), &g_ch[ch].zoom, sw, sh, &w, &c);

    MI_DISP_InputPortAttr_t pa;
    memset(&pa, 0, sizeof pa);
    pa.u16SrcWidth = sw;
    pa.u16SrcHeight = sh;
    pa.stDispWin.u16X = w.x;
    pa.stDispWin.u16Y = w.y;
    pa.stDispWin.u16Width = w.w;
    pa.stDispWin.u16Height = w.h;
    MI_S32 rc = MI_DISP_SetInputPortAttr(DISP_LAYER, ch, &pa);
    if (rc != MI_SUCCESS) {
        fprintf(stderr, "sigmastar: MI_DISP_SetInputPortAttr(%d) 0x%x\n", ch, rc);
        return -1;
    }
    g_ch[ch].win = (vg_rect_t){ pa.stDispWin.u16X, pa.stDispWin.u16Y, pa.stDispWin.u16Width,
                                pa.stDispWin.u16Height };
    port_zoom(ch, sw, sh, c);
    return 0;
}

static unsigned long long dec_footprint(const vg_stream_info_t *si, unsigned buf, unsigned ow, unsigned oh);
static void grab_depth(int vdec);

/* Channel ch's picture settling until it has its new size (VEIL_*);
 * settled by veil_check. One already settling keeps its start. Locked. */
static void veil(int ch)
{
    if (g_ch[ch].codec == VG_CODEC_NONE || !g_ch[ch].tile.w) return;
    if (!g_ch[ch].veil) {
        g_ch[ch].veil = 1;
        ++g_ch[ch].veil_gen;
        clock_gettime(CLOCK_MONOTONIC, &g_ch[ch].veil_at);
    }
}

/*
 * A running decoder's output to the size its tile now wants. Smaller, at
 * once. Larger, the pictures came out scrambled (in emulation: mi_vdec
 * output buffers of the new size, the picture laid out wrong in them),
 * even back up to the size the decoder started with; so the output stays
 * as it is, the display enlarges it, and a new decoder opens at the next
 * keyframe (hal_dec_send). Locked.
 */
static void out_follow(int ch)
{
    unsigned ow, oh;
    out_size(ch, &g_ch[ch].si, &ow, &oh);
    g_ch[ch].out_small = ow > g_ch[ch].src_w || oh > g_ch[ch].src_h;
    if (g_ch[ch].out_small || (ow == g_ch[ch].src_w && oh == g_ch[ch].src_h)) return;
    MI_VDEC_OutputPortAttr_t oa;
    memset(&oa, 0, sizeof oa);
    oa.u16Width = ow;
    oa.u16Height = oh;
    MI_S32 rc = MI_VDEC_SetOutputPortAttr(g_ch[ch].vdec, &oa);
    if (rc != MI_SUCCESS) {
        fprintf(stderr, "sigmastar: decoder %d: output %ux%u 0x%x\n", ch, ow, oh, rc);
        return;
    }
    unsigned long long need = dec_footprint(&g_ch[ch].si, g_ch[ch].buf_size, ow, oh);
    g_mem_used = g_mem_used - g_ch[ch].mem + need;     /* less */
    g_ch[ch].mem = need;
    g_ch[ch].src_w = ow;
    g_ch[ch].src_h = oh;
}

/* A tile on the screen (the UI's coordinates) as a tile on the output,
 * the video layer: each edge scaled, even. On a 5:4 or 16:10 output the
 * UI is stretched, the tile with it; the picture is fitted inside the
 * stretched tile at its own shape (sstar_win), so it is not. */
static vg_rect_t to_output(const vg_rect_t *r)
{
    return overscan_map(r, g_sw, g_sh, &g_inner, 2);       /* the margins' inner rectangle */
}

int hal_display_set_tile(int ch, const vg_rect_t *r)
{
    if (ch < 0 || ch >= MAX_CH || r->w <= 0 || r->h <= 0) return -1;
    pthread_mutex_lock(&g_lock);
    vg_rect_t old = g_ch[ch].tile, old_scr = g_ch[ch].scr;
    g_ch[ch].scr = *r;
    g_ch[ch].tile = to_output(r);
    int rc = 0;
    if (g_ch[ch].codec != VG_CODEC_NONE) {      /* a decoder feeds the port */
        /* A new size: settling through the steps (VEIL_*). A tile only
         * moved, or one coming back, is not. */
        if (old.w && (old.w != g_ch[ch].tile.w || old.h != g_ch[ch].tile.h)) veil(ch);
        out_follow(ch);
        rc = port_place(ch);
        if (rc == 0) {
            MI_DISP_ShowInputPort(DISP_LAYER, ch);
        } else {
            g_ch[ch].tile = old;                /* back to the old window */
            g_ch[ch].scr = old_scr;
            out_follow(ch);
            port_place(ch);
        }
    }
    pthread_mutex_unlock(&g_lock);
    return rc;
}

void hal_display_set_aspect(int ch, unsigned w, unsigned h, vg_aspect_t how)
{
    if (ch < 0 || ch >= MAX_CH) return;
    pthread_mutex_lock(&g_lock);
    vg_ratio_t a = w && h ? (vg_ratio_t){ w, h } : (vg_ratio_t){ 0, 0 };
    if (!g_ch[ch].asp_set || a.w != g_ch[ch].asp.w || a.h != g_ch[ch].asp.h || how != g_ch[ch].how) {
        g_ch[ch].asp_set = 1;
        g_ch[ch].asp = a;
        g_ch[ch].how = how;
        /* a decoder feeding the port: its output and window follow (a
         * larger output from its next keyframe, as for a larger tile) */
        if (g_ch[ch].codec != VG_CODEC_NONE && g_ch[ch].tile.w) {
            out_follow(ch);
            port_place(ch);
        }
    }
    pthread_mutex_unlock(&g_lock);
}

void hal_display_set_zoom(int ch, const vg_rect_t *z)
{
    if (ch < 0 || ch >= MAX_CH) return;
    vg_rect_t n = aspect_zoomed(z) ? *z : (vg_rect_t){ 0, 0, 0, 0 };
    pthread_mutex_lock(&g_lock);
    vg_rect_t *o = &g_ch[ch].zoom;
    if (n.x != o->x || n.y != o->y || n.w != o->w || n.h != o->h) {
        *o = n;
        /* as for a new tile: a smaller output at once, a larger one from
         * the next keyframe (the display enlarging the old one until then) */
        if (g_ch[ch].codec != VG_CODEC_NONE && g_ch[ch].tile.w) {
            out_follow(ch);
            port_place(ch);
        }
    }
    pthread_mutex_unlock(&g_lock);
}

void hal_display_clear_tile(int ch)
{
    if (ch < 0 || ch >= MAX_CH) return;
    pthread_mutex_lock(&g_lock);
    if (g_ch[ch].codec != VG_CODEC_NONE)
        MI_DISP_HideInputPort(DISP_LAYER, ch);
    g_ch[ch].tile.w = 0;
    g_ch[ch].scr.w = 0;
    g_ch[ch].veil = 0;
    pthread_mutex_unlock(&g_lock);
}

/* ---- output mode ------------------------------------------------------------ */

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

/*
 * The device off, its timing changed, on again, as the SDK's NVR demo
 * changes the timing (st_main_vdec.c, HDMI and VGA): the video layer is
 * resized, not rebuilt, and the input ports and their bindings stay, each
 * window moved to its tile on the new output. Locked.
 */
static int switch_to(int mode)
{
    MI_S32 rc;
    hdmi_output("off");
    MI_DISP_DisableVideoLayer(DISP_LAYER);
    if ((rc = MI_DISP_Disable(DISP_DEV)) != MI_SUCCESS)
        fprintf(stderr, "sigmastar: MI_DISP_Disable 0x%x\n", rc);
    int ok = disp_timing(mode) == MI_SUCCESS;
    if ((rc = MI_DISP_Enable(DISP_DEV)) != MI_SUCCESS) {
        fprintf(stderr, "sigmastar: MI_DISP_Enable 0x%x\n", rc);
        ok = 0;
    }
    if (ok && (rc = layer_size(mode)) != MI_SUCCESS) {
        fprintf(stderr, "sigmastar: video layer %ux%u 0x%x\n", k_modes[mode].m.w, k_modes[mode].m.h, rc);
        ok = 0;
    }
    if ((rc = MI_DISP_EnableVideoLayer(DISP_LAYER)) != MI_SUCCESS) {
        fprintf(stderr, "sigmastar: MI_DISP_EnableVideoLayer 0x%x\n", rc);
        ok = 0;
    }
    if (!ok) return -1;
    g_w = k_modes[mode].m.w;
    g_h = k_modes[mode].m.h;
    g_mode = mode;
    g_inner = overscan_inner(g_w, g_h, &g_margins, 2);
    for (int ch = 0; ch < MAX_CH; ++ch) {
        if (!g_ch[ch].scr.w) continue;
        g_ch[ch].tile = to_output(&g_ch[ch].scr);
        if (g_ch[ch].codec == VG_CODEC_NONE) continue;
        out_follow(ch);                         /* larger: a new decoder at a keyframe */
        if (port_place(ch) == 0) MI_DISP_ShowInputPort(DISP_LAYER, ch);
    }
    /* Without the UI scaled to it the mode is no use: the old one again. */
    if (sstar_fb_screen(g_w, g_h, &g_inner) < 0) {
        fprintf(stderr, "sigmastar: the UI layer is not scaled to %s\n", k_modes[mode].hdmi);
        return -1;
    }
    picture_apply();                            /* the device was off: its picture again */
    hdmi_output(k_modes[mode].hdmi);
    return 0;
}

int hal_display_set_mode(const vg_mode_t *m)
{
    int mode = mode_index(m);
    if (mode < 0 || g_mode < 0) return -1;
    if (mode == g_mode) return 0;
    pthread_mutex_lock(&g_lock);
    int old = g_mode, rc = switch_to(mode);
    if (rc < 0 && switch_to(old) < 0)
        fprintf(stderr, "sigmastar: could not go back to %s either\n", k_modes[old].hdmi);
    pthread_mutex_unlock(&g_lock);
    fprintf(stderr, "sigmastar: display %s%s\n", k_modes[rc < 0 ? old : mode].hdmi,
            rc < 0 ? " (the new mode failed)" : "");
    return rc;
}

/* open_hdmi reads the sink's EDID inside the kernel and does not pass it
 * on: the monitor's own mode is not known here ("auto" is 720p60). */
int hal_display_preferred(vg_mode_t *m) { (void)m; return -1; }

/* ---- decoder --------------------------------------------------------------- */

static MI_SYS_ChnPort_t vdec_port(int vdec)
{
    MI_SYS_ChnPort_t p;
    memset(&p, 0, sizeof p);
    p.eModId = E_MI_MODULE_ID_VDEC;
    p.u32ChnId = vdec;
    return p;
}

/* MI_SYS addresses layer 0's input port n as DISP channel n, port 0: the
 * SDK's NVR samples bind that way, and so do all the tiles here. */
static MI_SYS_ChnPort_t disp_port(int ch)
{
    MI_SYS_ChnPort_t p;
    memset(&p, 0, sizeof p);
    p.eModId = E_MI_MODULE_ID_DISP;
    p.u32DevId = DISP_DEV;
    p.u32ChnId = ch;
    return p;
}

/* What is free in the media heap, or -1. The line after the header:
 * "mma_heap_name0  <base> <length> <chunk_mgr_avail>", in hex. */
static long long mma_avail(void)
{
    FILE *f = fopen(MMA_PROC, "r");
    if (!f) return -1;
    char line[256], name[64];
    unsigned long long base, len, avail;
    long long r = -1;
    while (r < 0 && fgets(line, sizeof line, f))
        if (sscanf(line, " %63s %llx %llx %llx", name, &base, &len, &avail) == 4 &&
            !strncmp(name, "mma_heap", 8))
            r = (long long)avail;
    fclose(f);
    return r;
}

/* The heap's length, or -1 (the same line as mma_avail's). */
static long long mma_total(void)
{
    FILE *f = fopen(MMA_PROC, "r");
    if (!f) return -1;
    char line[256], name[64];
    unsigned long long base, len, avail;
    long long r = -1;
    while (r < 0 && fgets(line, sizeof line, f))
        if (sscanf(line, " %63s %llx %llx %llx", name, &base, &len, &avail) == 4 &&
            !strncmp(name, "mma_heap", 8))
            r = (long long)len;
    fclose(f);
    return r;
}

/* The column of MaxChnNum among a line's headings (OpenIPC's open_mi_vdec
 * says ChnNum, beside EnChnNum), or -1. */
static int chn_heading(const char *line)
{
    char t[512], *sp;
    snprintf(t, sizeof t, "%s", line);
    int col = 0, want = -1;
    for (char *w = strtok_r(t, " \t\r\n", &sp); w; w = strtok_r(NULL, " \t\r\n", &sp), ++col)
        if (!strcmp(w, "MaxChnNum") || (want < 0 && !strcmp(w, "ChnNum"))) want = col;
    return want;
}

/* mi_vdec's MaxChnNum as its /proc file shows it, or 0: "MaxChnNum 4" (or
 * ":", "=") on a line, or a line of headings with it among them and the
 * values on the next. Read until found: the module may load late. */
static int vdec_max_proc(void)
{
    static int found;
    if (found) return found;
    FILE *f = fopen(VDEC_PROC, "r");
    if (!f) return 0;
    char line[512];
    int want = -1;
    while (!found && fgets(line, sizeof line, f)) {
        if (want >= 0) {
            /* the headings' values */
            char *sp;
            int col = 0;
            for (char *t = strtok_r(line, " \t\r\n", &sp); t; t = strtok_r(NULL, " \t\r\n", &sp), ++col)
                if (col == want && *t >= '0' && *t <= '9') found = atoi(t);
            want = -1;
            continue;
        }
        char *k = strstr(line, "MaxChnNum");
        if (k) {
            char *v = k + 9;
            while (*v == ' ' || *v == ':' || *v == '=' || *v == '\t') ++v;
            if (*v >= '0' && *v <= '9') {
                found = atoi(v);
                break;
            }
        }
        want = chn_heading(line);
    }
    fclose(f);
    return found;
}

void hal_dec_stats(hal_dec_stats_t *out)
{
    int learned = vdec_max_proc();
    pthread_mutex_lock(&g_lock);
    out->open = g_open;
    /* What a refusal taught (vdec_make), else the module's word, else the
     * most it ever takes. */
    out->max = g_vdec_ids < VDEC_IDS ? g_vdec_ids : learned > 0 && learned < VDEC_IDS ? learned : g_vdec_ids;
    pthread_mutex_unlock(&g_lock);
    out->heap_free = mma_avail();
    out->heap_total = mma_total();
}

/* With no decoder open: what the decoders may have between them. */
static void mem_baseline(void)
{
    long long avail = mma_avail();
    g_mem_known = avail >= 0;
    g_mem_budget = avail > (long long)MMA_RESERVE ? (unsigned long long)avail - MMA_RESERVE : 0;
    /* the Mode's: with no decoder open, as hal_init found it */
    if (g_mem_known && !g_mem_boot) g_mem_boot = (unsigned long long)avail;
}

static hal_mem_budget_t g_mem;

/* hal_init's account of the heap, and the Mode's figures from it. */
static void mem_init(void)
{
    mem_baseline();
    if (!g_mem_known) {
        fprintf(stderr, "sigmastar: %s unreadable: decoders not counted against the heap\n", MMA_PROC);
        return;
    }
    fprintf(stderr, "sigmastar: %llu MB of the media heap for decoders\n", g_mem_budget >> 20);
    int learned = vdec_max_proc();
    pthread_mutex_lock(&g_lock);
    g_mem.video_kb = (unsigned)(g_mem_boot >> 10);
    g_mem.max_decoders = g_vdec_ids < VDEC_IDS ? g_vdec_ids : learned > 0 && learned < VDEC_IDS ? learned : g_vdec_ids;
    pthread_mutex_unlock(&g_lock);
    fprintf(stderr, "sigmastar: the Mode's figures: %u KB of the heap, %d decoders at once\n", g_mem.video_kb,
            g_mem.max_decoders);
}

/* Output pictures more than a bound decoder's four: those held for their
 * turn, and the last one shown. */
static unsigned order_extra(const vg_stream_info_t *si)
{
    return !si->reorder ? 0 : 1 + (si->reorder < PIC_ORDER_DEPTH ? si->reorder : PIC_ORDER_DEPTH);
}

/*
 * What a decoder takes from the heap, rounded up from what
 * /proc/mi_modules/mi_sys_mma lists for 720p and 640x360, H.264 and H.265
 * (in emulation, the SDK's modules): per reference picture plus one, the
 * picture at 1.5 bytes a pixel (rounded to 32 lines), its motion vectors
 * (80 bytes a macroblock or less) and compression tables (w x h / 15 or
 * less); the bitstream buffer; a work buffer (104 KiB, 172 for H.265); and
 * output pictures, one to two in use per channel, here four.
 */
static unsigned long long dec_footprint(const vg_stream_info_t *si, unsigned buf, unsigned ow, unsigned oh)
{
    unsigned long long w = align_up(si->width, 32), h = align_up(si->height, 32);
    unsigned long long mbs = (w / 16) * (h / 16);
    unsigned long long pic = w * h * 3 / 2 + mbs * 96 + w * h / 12 + (32u << 10);
    unsigned long long out = (unsigned long long)ow * align_up(oh, 16) * 3 / 2 + (8u << 10);
    unsigned refs = si->refs ? si->refs : 1;
    return (refs + 1) * pic + buf + (192u << 10) + (4 + order_extra(si)) * out;
}

static unsigned buf_for(const vg_stream_info_t *si)
{
    unsigned long long px = (unsigned long long)si->width * si->height;
    return px > 2592 * 1944 ? VDEC_BUF_MAX : px > 1920 * 1088 ? 2u << 20 : px > 720 * 576 ? 1u << 20 : VDEC_BUF_MIN;
}

/* A refusal, said once until the channel gets a decoder again: the core
 * asks again and again while the heap or the channel numbers are taken. */
static void refuse(int ch, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void refuse(int ch, const char *fmt, ...)
{
    if (ch >= 0 && g_ch[ch].refused) return;
    if (ch >= 0) g_ch[ch].refused = 1;
    va_list ap;
    va_start(ap, fmt);
    if (ch >= 0) fprintf(stderr, "sigmastar: decoder %d: ", ch);
    else fprintf(stderr, "sigmastar: still decoder: ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

/* An MI_VDEC channel for `si`, outputting ow x oh (or the picture's own
 * size if the decoder refuses that): its number, or -1 (said through
 * refuse). Not bound to anything. Locked. */
static int vdec_make(int ch, vg_codec_t codec, const vg_stream_info_t *si, unsigned buf,
                     unsigned *ow, unsigned *oh)
{
    MI_S32 rc;
    MI_VDEC_ChnAttr_t ca;
    memset(&ca, 0, sizeof ca);
    ca.eCodecType = codec == VG_CODEC_H265 ? E_MI_VDEC_CODEC_TYPE_H265 : E_MI_VDEC_CODEC_TYPE_H264;
    ca.u32BufSize = buf;
    ca.u32PicWidth = si->width;
    ca.u32PicHeight = si->height;
    ca.eVideoMode = E_MI_VDEC_VIDEO_MODE_FRAME;
    ca.eDpbBufMode = E_MI_VDEC_DPB_MODE_NORMAL;
    ca.stVdecVideoAttr.u32RefFrameNum = si->refs ? si->refs : 1;
    int id;
    for (;;) {
        /* The free number freed longest ago (never used ones first, the
         * lowest first): a decoder made again in place on the number it
         * had just given up showed nothing for 20-40 s in emulation, the
         * emulated VPU still busy with the old one's pictures. */
        id = -1;
        for (int i = 0; i < g_vdec_ids; ++i)
            if (!g_vdec_busy[i] && (id < 0 || g_vdec_freed[i] < g_vdec_freed[id])) id = i;
        if (id < 0) {
            refuse(ch, "mi_vdec's %d channels are all in use", g_vdec_ids);
            return -1;
        }
        if ((rc = MI_VDEC_CreateChn(id, &ca)) == MI_SUCCESS) break;
        if (rc != MI_ERR_VDEC_INVALID_CHNID || id == 0 || id >= g_vdec_ids) {
            refuse(ch, "MI_VDEC_CreateChn(%d) %ux%u 0x%x", id, si->width, si->height, rc);
            return -1;
        }
        /* The device's MaxChnNum: every lower number has worked (never
         * used numbers are tried lowest first), none from here up will. */
        fprintf(stderr, "sigmastar: mi_vdec takes %d channels (MaxChnNum)\n", id);
        g_vdec_ids = id;
        g_mem.max_decoders = id;            /* the Mode's table from now */
    }
    /* A channel number used before keeps a display mode past the enum
     * (/proc's DisplayMode 2) and its pictures never show: set it. */
    if ((rc = MI_VDEC_SetDisplayMode(id, E_MI_VDEC_DISPLAY_MODE_PREVIEW)) != MI_SUCCESS)
        fprintf(stderr, "sigmastar: MI_VDEC_SetDisplayMode(%d) 0x%x\n", id, rc);
    if ((rc = MI_VDEC_StartChn(id)) != MI_SUCCESS) {
        refuse(ch, "MI_VDEC_StartChn(%d) 0x%x", id, rc);
        MI_VDEC_DestroyChn(id);
        return -1;
    }
    MI_VDEC_OutputPortAttr_t oa;
    memset(&oa, 0, sizeof oa);
    oa.u16Width = *ow;
    oa.u16Height = *oh;
    if (MI_VDEC_SetOutputPortAttr(id, &oa) != MI_SUCCESS) {
        *ow = si->width;                    /* the picture as decoded */
        *oh = si->height;
    }
    /* Live view: a short queue, the newest picture wins (and one for the
     * zero channel while it reads them: grab_depth). */
    grab_depth(id);
    g_vdec_busy[id] = 1;
    ++g_open;
    return id;
}

/* Locked. */
static void vdec_free(int id)
{
    for (int ch = 0; ch < MAX_CH; ++ch)
        if (g_ch[ch].catch.cu.on && g_ch[ch].catch.id == id) g_ch[ch].catch.cu.on = 0;
    MI_VDEC_StopChn(id);
    MI_VDEC_DestroyChn(id);
    g_vdec_busy[id] = 0;
    g_vdec_freed[id] = ++g_vdec_frees;
    if (--g_open == 0) mem_baseline();      /* the account starts afresh */
}

/* ---- B-frames: the pictures put in order on their way to the display --------------------------
 *
 * mi_vdec gives pictures out as it decodes them, whatever a channel's
 * display mode, with the firmware it loads (chagall-latency.bin); with the
 * other one, chagall-normal.bin (MI_VDEC_InitDev's bDisableLowLatency),
 * mi_sys stopped for good within seconds of eight decoders bound to the
 * display (an SSR621Q: "infer timeout", /proc's readers hung). So a
 * decoder of a stream that says it reorders (vg_stream_info_t.reorder) is
 * not bound: its pictures are taken here, put in order and injected into
 * the display's port, by reference, nothing copied. Cameras send no
 * B-frames and stay bound.
 */

static pthread_cond_t g_order_cv = PTHREAD_COND_INITIALIZER;
static int            g_order_up;       /* its thread runs; under g_lock */

/* The picture's planes as the CPU sees them: the VPU writes behind its
 * cache. Not a copy's (order_copy), which has no physical address. */
static void pic_flush(const MI_SYS_FrameData_t *f, unsigned h)
{
    if (!f->phyAddr[0]) return;
    MI_SYS_FlushInvCache(f->pVirAddr[0], f->u32Stride[0] * h);
    MI_SYS_FlushInvCache(f->pVirAddr[1], f->u32Stride[1] * (h / 2));
}

/* A picture about to be shown, copied for the zero channel or a snapshot
 * waiting for one (out_get). Locked. */
static void order_copy(int ch, const MI_SYS_BufInfo_t *bi)
{
    const MI_SYS_FrameData_t *f = &bi->stFrameData;
    unsigned h = f->u16Height & ~1u;
    size_t y = (size_t)f->u32Stride[0] * h, c = (size_t)f->u32Stride[1] * (h / 2);
    if (bi->eBufType != E_MI_SYS_BUFDATA_FRAME || !f->phyAddr[0] || !f->pVirAddr[0] || !f->pVirAddr[1]) return;
    unsigned char *m = malloc(y + c);
    if (!m) return;
    pic_flush(f, h);
    memcpy(m, f->pVirAddr[0], y);
    memcpy(m + y, f->pVirAddr[1], c);
    free(g_ch[ch].ord.copy);
    g_ch[ch].ord.copy = m;
    g_ch[ch].ord.copy_bi = *bi;
    MI_SYS_FrameData_t *o = &g_ch[ch].ord.copy_bi.stFrameData;
    o->pVirAddr[0] = m;
    o->pVirAddr[1] = m + y;
    o->phyAddr[0] = o->phyAddr[1] = 0;
    g_ch[ch].ord.want = 0;
}

/* What decoder ch has given, ordered and shown. Locked. */
static void order_turn(int ch)
{
    MI_SYS_ChnPort_t src = vdec_port(g_ch[ch].ord.vdec), dst = disp_port(ch);
    for (int k = 0; k < ORDER_SLOTS; ++k) {
        int s = 0;
        while (s < ORDER_SLOTS && g_ch[ch].ord.used >> s & 1) ++s;
        if (s == ORDER_SLOTS) return;           /* never: each put leaves a free one */
        MI_SYS_BufInfo_t *bi = &g_ch[ch].ord.bi[s];
        memset(bi, 0, sizeof *bi);
        if (MI_SYS_ChnOutputPortGetBuf(&src, bi, &g_ch[ch].ord.hb[s]) != MI_SUCCESS) return;
        if (pic_order_put(&g_ch[ch].ord.o, (long long)bi->u64Pts, s) < 0) {
            MI_SYS_ChnOutputPortPutBuf(g_ch[ch].ord.hb[s]);
            continue;
        }
        g_ch[ch].ord.used |= 1u << s;
        while (pic_order_get(&g_ch[ch].ord.o, &s)) {
            if (g_ch[ch].ord.want) order_copy(ch, &g_ch[ch].ord.bi[s]);
            /* Gone from here once injected, its mapping too. */
            if (MI_SYS_ChnPortInjectBuf(g_ch[ch].ord.hb[s], &dst) != MI_SUCCESS)
                MI_SYS_ChnOutputPortPutBuf(g_ch[ch].ord.hb[s]);
            g_ch[ch].ord.used &= ~(1u << s);
        }
    }
}

static void *order_main(void *arg)
{
    vg_thread_name("vdec-order");
    (void)arg;
    pthread_mutex_lock(&g_lock);
    for (;;) {
        int any = 0;
        for (int ch = 0; ch < MAX_CH; ++ch)
            if (g_ch[ch].ord.on) order_turn(ch), any = 1;
        if (!any) {
            pthread_cond_wait(&g_order_cv, &g_lock);
            continue;
        }
        pthread_mutex_unlock(&g_lock);
        struct timespec nap = { 0, 4 * 1000000 };
        nanosleep(&nap, NULL);
        pthread_mutex_lock(&g_lock);
    }
    return NULL;
}

/* Channel ch's decoder to its port on the display. Locked. */
static MI_S32 port_bind(int ch)
{
    MI_SYS_ChnPort_t src = vdec_port(g_ch[ch].vdec), dst = disp_port(ch);
    if (g_ch[ch].si.reorder && !g_order_up) {
        pthread_t th;
        if (pthread_create(&th, NULL, order_main, NULL) == 0) {
            pthread_detach(th);
            g_order_up = 1;
        }
    }
    if (!g_ch[ch].si.reorder || !g_order_up) return MI_SYS_BindChnPort(&src, &dst, 30, 30);
    pic_order_init(&g_ch[ch].ord.o, g_ch[ch].si.reorder);
    g_ch[ch].ord.used = 0;
    g_ch[ch].ord.vdec = g_ch[ch].vdec;
    g_ch[ch].ord.on = 1;
    MI_SYS_SetChnOutputPortDepth(&src, (MI_U32)g_ch[ch].ord.o.depth + 3, 4 + order_extra(&g_ch[ch].si));
    fprintf(stderr, "sigmastar: decoder %d: B-frames, %d pictures held for their turn\n", ch, g_ch[ch].ord.o.depth);
    pthread_cond_signal(&g_order_cv);
    return MI_SUCCESS;
}

/* ... and off it; the port keeps its last picture. Locked. */
static void port_unbind(int ch)
{
    MI_SYS_ChnPort_t src = vdec_port(g_ch[ch].vdec), dst = disp_port(ch);
    if (!g_ch[ch].ord.on) {
        MI_SYS_UnBindChnPort(&src, &dst);
        return;
    }
    for (int s = 0; s < ORDER_SLOTS; ++s)
        if (g_ch[ch].ord.used >> s & 1) MI_SYS_ChnOutputPortPutBuf(g_ch[ch].ord.hb[s]);
    free(g_ch[ch].ord.copy);
    g_ch[ch].ord.copy = NULL;
    g_ch[ch].ord.used = 0;
    g_ch[ch].ord.want = g_ch[ch].ord.on = 0;
    grab_depth(g_ch[ch].vdec);
}

/* A picture of channel ch's out of decoder `vdec`, given back with
 * out_put: the decoder's own queue, or a copy of one put in order (asked
 * for here, there at a later call). */
static MI_S32 out_get(int ch, int vdec, MI_SYS_BufInfo_t *bi, MI_SYS_BUF_HANDLE *hb)
{
    pthread_mutex_lock(&g_lock);
    if (g_ch[ch].ord.on && g_ch[ch].ord.vdec == vdec) {
        int have = g_ch[ch].ord.copy != NULL;
        if (have) *bi = g_ch[ch].ord.copy_bi;
        *hb = 0;
        g_ch[ch].ord.copy = NULL;               /* the caller's now */
        g_ch[ch].ord.want = 1;
        pthread_mutex_unlock(&g_lock);
        return have ? MI_SUCCESS : -1;
    }
    pthread_mutex_unlock(&g_lock);
    MI_SYS_ChnPort_t port = vdec_port(vdec);
    return MI_SYS_ChnOutputPortGetBuf(&port, bi, hb);
}

static void out_put(const MI_SYS_BufInfo_t *bi, MI_SYS_BUF_HANDLE hb)
{
    if (!bi->stFrameData.phyAddr[0]) free(bi->stFrameData.pVirAddr[0]);
    else MI_SYS_ChnOutputPortPutBuf(hb);
}

/* Drop a decoder that was taking over. Locked. */
static void nx_drop(int ch)
{
    if (!g_ch[ch].nx.on) return;
    g_ch[ch].nx.on = 0;
    g_mem_used -= g_ch[ch].nx.mem;
    vdec_free(g_ch[ch].nx.vdec);
}

/* The decoder goes; the port stays as it is, showing its last picture.
 * Locked. */
static void dec_release(int ch)
{
    nx_drop(ch);
    if (g_ch[ch].codec == VG_CODEC_NONE) return;
    int id = g_ch[ch].vdec;
    port_unbind(ch);
    g_mem_used -= g_ch[ch].mem;
    g_ch[ch].mem = 0;
    g_ch[ch].codec = VG_CODEC_NONE;
    g_ch[ch].port_wait = 0;
    vdec_free(id);
}

/* Locked. */
static void dec_teardown(int ch)
{
    int had = g_ch[ch].codec != VG_CODEC_NONE;
    dec_release(ch);
    if (had) MI_DISP_DisableInputPort(DISP_LAYER, ch);
}

void hal_dec_close(int ch)
{
    if (ch < 0 || ch >= MAX_CH) return;
    pthread_mutex_lock(&g_lock);
    dec_teardown(ch);
    g_ch[ch].lost = 0;
    pthread_mutex_unlock(&g_lock);
}

static long long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

static long ms_since(const struct timespec *t)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - t->tv_sec) * 1000L + (now.tv_nsec - t->tv_nsec) / 1000000L;
}

/* The size of the last picture input port ch received, from mi_disp's
 * /proc file (the table with RecvBufCnt: port, count, width, height).
 * 0, or -1 if it cannot be read. */
static int disp_recv_size(int ch, unsigned *w, unsigned *h)
{
    FILE *f = fopen(DISP_PROC, "r");
    if (!f) return -1;
    char line[256];
    int in = 0, rc = -1;
    while (rc < 0 && fgets(line, sizeof line, f)) {
        if (strstr(line, "RecvBufCnt")) { in = 1; continue; }
        if (!in) continue;
        int port;
        unsigned cnt, bw, bh;
        if (sscanf(line, "%d %u %u %u", &port, &cnt, &bw, &bh) != 4) break;
        if (port == ch) {
            *w = bw;
            *h = bh;
            rc = 0;
        }
    }
    fclose(f);
    return rc;
}

/* The decoder taking over goes on screen: the port, which kept showing the
 * old decoder's last picture, is bound to it, and the old one goes. Locked. */
static void nx_swap(int ch)
{
    port_unbind(ch);
    g_ch[ch].port_w = g_ch[ch].port_wait ? g_ch[ch].port_w : g_ch[ch].src_w;
    g_ch[ch].port_h = g_ch[ch].port_wait ? g_ch[ch].port_h : g_ch[ch].src_h;
    vdec_free(g_ch[ch].vdec);
    g_mem_used -= g_ch[ch].mem;
    g_ch[ch].vdec = g_ch[ch].nx.vdec;
    g_ch[ch].codec = g_ch[ch].nx.codec;
    g_ch[ch].si = g_ch[ch].nx.si;
    g_ch[ch].buf_size = g_ch[ch].nx.buf;
    g_ch[ch].src_w = g_ch[ch].nx.src_w;
    g_ch[ch].src_h = g_ch[ch].nx.src_h;
    g_ch[ch].mem = g_ch[ch].nx.mem;
    g_ch[ch].too_big = 0;
    g_ch[ch].nx.on = 0;
    out_follow(ch);                         /* the tile may have changed meanwhile */
    /* The port keeps the old picture until the new decoder's first one
     * reaches it: with the new size set at once, the display read the old
     * picture at the wrong size (garbled for seconds in emulation, where
     * the first picture comes late). hal_dec_send sets it then. */
    g_ch[ch].port_wait = g_ch[ch].port_w != g_ch[ch].src_w || g_ch[ch].port_h != g_ch[ch].src_h;
    if (g_ch[ch].port_wait) veil(ch);           /* not the old picture at the new size, nor this */
    MI_S32 rc = port_bind(ch);
    if (rc != MI_SUCCESS) {
        fprintf(stderr, "sigmastar: decoder %d to the display 0x%x\n", ch, rc);
        dec_teardown(ch);
        return;
    }
    clock_gettime(CLOCK_MONOTONIC, &g_ch[ch].port_checked);
    fprintf(stderr, "sigmastar: decoder %d: vdec %d bound %ld ms after the switch\n", ch, g_ch[ch].vdec,
            ms_since(&g_ch[ch].nx.since));
}

/* ---- catching up with the present, off the screen ------------------------------------------ */

static pthread_cond_t g_catch_cv = PTHREAD_COND_INITIALIZER;
static int            g_catch_up;       /* its thread runs; under g_lock */

/* What the decoder has given, thrown away. Locked. */
static void catch_drain(int ch)
{
    MI_SYS_ChnPort_t port = vdec_port(g_ch[ch].catch.id);
    MI_SYS_BufInfo_t bi;
    MI_SYS_BUF_HANDLE hb;
    for (int i = 0; i < 4; ++i) {
        memset(&bi, 0, sizeof bi);
        if (MI_SYS_ChnOutputPortGetBuf(&port, &bi, &hb) != MI_SUCCESS) return;
        MI_SYS_ChnOutputPortPutBuf(hb);
        catch_up_got(&g_ch[ch].catch.cu, now_ms());
    }
}

/* On screen from here: at the present, or too long about it. Locked. */
static void catch_done(int ch)
{
    int id = g_ch[ch].catch.id;
    g_ch[ch].catch.cu.on = 0;
    grab_depth(id);
    /* Fewer taken than decoded: this thread was late for them. */
    MI_VDEC_ChnStat_t st;
    memset(&st, 0, sizeof st);
    MI_VDEC_GetChnStat(id, &st);
    fprintf(stderr, "sigmastar: decoder %d: caught up off the screen: %u of %u pictures in %ld ms, %u decoded\n", ch,
            g_ch[ch].catch.cu.got, g_ch[ch].catch.cu.sent, (long)(now_ms() - g_ch[ch].catch.cu.at),
            (unsigned)st.u32DecodeStreamFrames);
    if (g_ch[ch].nx.on && g_ch[ch].nx.vdec == id) {
        nx_swap(ch);
        return;
    }
    if (g_ch[ch].codec == VG_CODEC_NONE || g_ch[ch].vdec != id) return;
    MI_S32 rc = port_bind(ch);
    if (rc != MI_SUCCESS) {
        fprintf(stderr, "sigmastar: decoder %d to the display 0x%x\n", ch, rc);
        dec_teardown(ch);
    }
}

static void *catch_main(void *arg)
{
    vg_thread_name("vdec-catch-up");
    (void)arg;
    pthread_mutex_lock(&g_lock);
    for (;;) {
        int any = 0;
        for (int ch = 0; ch < MAX_CH; ++ch) {
            if (!g_ch[ch].catch.cu.on) continue;
            g_ch[ch].catch.cu.sent = atomic_load(&g_ch[ch].catch.sent);
            catch_drain(ch);
            if (catch_up_done(&g_ch[ch].catch.cu, now_ms()))
                catch_done(ch);
            else
                any = 1;
        }
        if (!any) {
            pthread_cond_wait(&g_catch_cv, &g_lock);
            continue;
        }
        pthread_mutex_unlock(&g_lock);
        struct timespec nap = { 0, 2 * 1000000 };
        nanosleep(&nap, NULL);
        pthread_mutex_lock(&g_lock);
    }
    return NULL;
}

void hal_dec_catch_up(int ch, int on)
{
    if (ch < 0 || ch >= MAX_CH) return;
    pthread_mutex_lock(&g_lock);
    if (!on) {
        g_ch[ch].catch.cu.sent = atomic_load(&g_ch[ch].catch.sent);
        catch_up_end(&g_ch[ch].catch.cu);
        pthread_mutex_unlock(&g_lock);
        return;
    }
    if (!g_catch_up) {
        pthread_t th;
        if (pthread_create(&th, NULL, catch_main, NULL) == 0) {
            pthread_detach(th);
            g_catch_up = 1;
        }
    }
    int id = g_ch[ch].nx.on ? g_ch[ch].nx.vdec : g_ch[ch].vdec;
    if (g_catch_up && g_ch[ch].codec != VG_CODEC_NONE && !(g_ch[ch].catch.cu.on && g_ch[ch].catch.id == id)) {
        MI_SYS_ChnPort_t src = vdec_port(id);
        if (!g_ch[ch].nx.on) port_unbind(ch);
        MI_SYS_SetChnOutputPortDepth(&src, 3, 4);
        g_ch[ch].catch.id = id;
        atomic_store(&g_ch[ch].catch.sent, 0);
        catch_up_begin(&g_ch[ch].catch.cu, now_ms());
        pthread_cond_signal(&g_catch_cv);
    }
    pthread_mutex_unlock(&g_lock);
}

/* (Re)create channel ch's decoder with a `buf`-byte bitstream buffer.
 * With a decoder already there, the new one is made beside it and fed
 * while the port keeps the old one's last picture, the display enlarging
 * it if the tile grew; it goes on screen once it has pictures (nx_swap).
 * Without room for both, the old one goes first, and stays if the new one
 * would not fit. Locked. */
static int dec_open(int ch, vg_codec_t codec, const vg_stream_info_t *si, unsigned buf)
{
    MI_S32 rc;
    int own = g_ch[ch].codec != VG_CODEC_NONE;
    nx_drop(ch);
    int ids = own;
    for (int i = 0; i < g_vdec_ids && !ids; ++i) ids = !g_vdec_busy[i];
    /* Another channel's takeover holds two numbers until its new decoder
     * has pictures: with 4 of them, a 2x2 page coming back from full
     * screen ran out, and the last channel waited for the core's retry
     * (10 s). Finish that takeover now; its port keeps the old picture
     * until the new decoder's first. */
    for (int o = 0; o < MAX_CH && !ids; ++o) {
        if (o == ch || !g_ch[o].nx.on) continue;
        nx_swap(o);
        for (int i = 0; i < g_vdec_ids && !ids; ++i) ids = !g_vdec_busy[i];
    }
    if (!ids) {
        refuse(ch, "mi_vdec's %d channels are all in use", g_vdec_ids);
        return -1;
    }
    unsigned ow, oh;
    out_size(ch, si, &ow, &oh);
    unsigned long long need = dec_footprint(si, buf, ow, oh);

    int spare = 0;
    for (int i = 0; i < g_vdec_ids && !spare; ++i) spare = !g_vdec_busy[i];
    if (own && spare && (!g_mem_known || g_mem_used + need <= g_mem_budget)) {
        int id = vdec_make(ch, codec, si, buf, &ow, &oh);
        if (id >= 0) {
            g_ch[ch].nx.on = 1;
            g_ch[ch].nx.vdec = id;
            g_ch[ch].nx.codec = codec;
            g_ch[ch].nx.si = *si;
            g_ch[ch].nx.buf = buf;
            g_ch[ch].nx.src_w = ow;
            g_ch[ch].nx.src_h = oh;
            g_ch[ch].nx.mem = need;
            clock_gettime(CLOCK_MONOTONIC, &g_ch[ch].nx.since);
            g_ch[ch].switched = g_ch[ch].nx.since;
            g_mem_used += need;
            g_ch[ch].out_small = 0;
            g_ch[ch].lost = 0;
            g_ch[ch].refused = 0;
            fprintf(stderr, "sigmastar: decoder %d (vdec %d): %s %ux%u -> %ux%u, %u KB buffer, "
                    "~%llu KB of the heap, taking over from vdec %d\n", ch, id, vg_codec_name(codec),
                    si->width, si->height, ow, oh, buf >> 10, need >> 10, g_ch[ch].vdec);
            return 0;
        }
    }

    unsigned long long others = g_mem_used - (own ? g_ch[ch].mem : 0);
    if (g_mem_known && others + need > g_mem_budget) {
        refuse(ch, "%s %ux%u needs ~%llu MB of the media heap, %llu MB left of %llu",
               vg_codec_name(codec), si->width, si->height, need >> 20,
               g_mem_budget > others ? (g_mem_budget - others) >> 20 : 0, g_mem_budget >> 20);
        return -1;
    }
    /* Replacing a decoder on screen without room for both: the port keeps
     * the old one's last picture (and its size) until the new one's. */
    int keep = own && g_ch[ch].tile.w;
    unsigned pw = g_ch[ch].port_wait ? g_ch[ch].port_w : g_ch[ch].src_w;
    unsigned ph = g_ch[ch].port_wait ? g_ch[ch].port_h : g_ch[ch].src_h;
    if (keep) dec_release(ch);
    else dec_teardown(ch);
    int id = vdec_make(ch, codec, si, buf, &ow, &oh);
    if (id < 0) {
        if (keep) MI_DISP_DisableInputPort(DISP_LAYER, ch);
        return -1;
    }
    /* from here dec_teardown undoes it */
    g_ch[ch].codec = codec;
    g_ch[ch].vdec = id;
    g_ch[ch].mem = need;
    g_mem_used += need;
    g_ch[ch].si = *si;
    g_ch[ch].buf_size = buf;
    g_ch[ch].too_big = 0;
    g_ch[ch].lost = 0;
    g_ch[ch].src_w = ow;
    g_ch[ch].src_h = oh;
    g_ch[ch].out_small = 0;
    if (keep) {
        g_ch[ch].port_w = pw;
        g_ch[ch].port_h = ph;
        g_ch[ch].port_wait = pw != ow || ph != oh;
        clock_gettime(CLOCK_MONOTONIC, &g_ch[ch].switched);
        g_ch[ch].port_checked = g_ch[ch].switched;
        if (g_ch[ch].port_wait) veil(ch);
    } else {
        g_ch[ch].veil = 0;                      /* a new port: empty until a picture anyway */
    }

    if (port_place(ch) < 0) {
        dec_teardown(ch);
        return -1;
    }
    if ((!keep && ((rc = MI_DISP_EnableInputPort(DISP_LAYER, ch)) != MI_SUCCESS ||
                   (rc = MI_DISP_SetInputPortSyncMode(DISP_LAYER, ch, E_MI_DISP_SYNC_MODE_FREE_RUN)) != MI_SUCCESS)) ||
        (rc = port_bind(ch)) != MI_SUCCESS) {
        refuse(ch, "to the display 0x%x", rc);
        dec_teardown(ch);
        return -1;
    }
    /* nothing of an earlier decoder on this port until this one has a
     * picture, unless it is a replacement */
    if (!keep) MI_DISP_ClearInputPortBuffer(DISP_LAYER, ch, 1);
    if (!g_ch[ch].tile.w)
        MI_DISP_HideInputPort(DISP_LAYER, ch);
    g_ch[ch].refused = 0;
    fprintf(stderr, "sigmastar: decoder %d (vdec %d): %s %ux%u -> %ux%u, %u KB buffer, ~%llu KB of the heap\n",
            ch, id, vg_codec_name(codec), si->width, si->height, g_ch[ch].src_w, g_ch[ch].src_h,
            buf >> 10, need >> 10);
    return 0;
}

/* Make channel ch's decoder again (reset, a larger buffer); if that tore
 * down the old one and failed, reopen it at keyframes later. Locked. */
static int dec_recreate(int ch, unsigned buf)
{
    /* the newest decoder's stream: a decoder taking over is for it */
    vg_codec_t codec = g_ch[ch].nx.on ? g_ch[ch].nx.codec : g_ch[ch].codec;
    vg_stream_info_t si = g_ch[ch].nx.on ? g_ch[ch].nx.si : g_ch[ch].si;
    if (dec_open(ch, codec, &si, buf) == 0) return 0;
    if (g_ch[ch].codec == VG_CODEC_NONE) {
        fprintf(stderr, "sigmastar: decoder %d lost, retried at keyframes\n", ch);
        g_ch[ch].lost = 1;
        g_ch[ch].lost_codec = codec;
        g_ch[ch].lost_buf = buf;
        g_ch[ch].lost_at = vg_mono_s();
    }
    return -1;
}

int hal_dec_open(int ch, vg_codec_t codec, const vg_stream_info_t *si)
{
    if (ch < 0 || ch >= MAX_CH || codec == VG_CODEC_NONE) return -1;
    if (si->width > g_caps.dec_max_w || si->height > g_caps.dec_max_h) return -1;
    pthread_mutex_lock(&g_lock);
    int rc = dec_open(ch, codec, si, buf_for(si));
    pthread_mutex_unlock(&g_lock);
    return rc;
}

/* A decoder that a reset could not bring back: the core still counts it as
 * open, so make it again here, at a keyframe, now and then. */
static void dec_reopen_lost(int ch)
{
    pthread_mutex_lock(&g_lock);
    if (g_ch[ch].lost && g_ch[ch].codec == VG_CODEC_NONE &&
        vg_mono_s() - g_ch[ch].lost_at >= REOPEN_SECS) {
        vg_stream_info_t si = g_ch[ch].si;
        if (dec_open(ch, g_ch[ch].lost_codec, &si, g_ch[ch].lost_buf) == 0)
            fprintf(stderr, "sigmastar: decoder %d back\n", ch);
        else
            g_ch[ch].lost_at = vg_mono_s();
    }
    pthread_mutex_unlock(&g_lock);
}

/* A keyframe larger than the bitstream buffer: a buffer that holds it. */
static int dec_regrow(int ch, size_t len)
{
    unsigned buf = VDEC_BUF_MIN;
    while (buf < len) buf *= 2;
    pthread_mutex_lock(&g_lock);
    int rc = -1;
    if (g_ch[ch].codec != VG_CODEC_NONE && (rc = dec_recreate(ch, buf)) == 0)
        fprintf(stderr, "sigmastar: decoder %d: %zu-byte keyframe, buffer now %u KB\n", ch, len, buf >> 10);
    pthread_mutex_unlock(&g_lock);
    return rc;
}

/* The tile outgrew the decoder (out_follow): a new one at its size, from
 * this keyframe on. If the heap has no room, the old one stays. */
static void dec_reopen_larger(int ch)
{
    pthread_mutex_lock(&g_lock);
    if (g_ch[ch].codec != VG_CODEC_NONE && g_ch[ch].out_small) {
        g_ch[ch].out_small = 0;             /* once per tile change */
        dec_recreate(ch, g_ch[ch].buf_size);
    }
    pthread_mutex_unlock(&g_lock);
}

/* A settling picture (veil) settled once the port has a picture at its
 * size: no decoder taking over, none waiting for its first picture, the
 * display's last one at the decoder's size. */
static void veil_check(int ch)
{
    clock_gettime(CLOCK_MONOTONIC, &g_ch[ch].veil_checked);
    /* The veil this check is about: the display is read unlocked, and
     * meanwhile that veil may end and another start (a new port, then a
     * tile of another size), which this sample says nothing about. */
    pthread_mutex_lock(&g_lock);
    int on = g_ch[ch].veil;
    unsigned gen = g_ch[ch].veil_gen;
    long t = ms_since(&g_ch[ch].veil_at);
    pthread_mutex_unlock(&g_lock);
    if (!on || t < VEIL_MIN_MS) return;
    unsigned w = 0, h = 0;
    int got = disp_recv_size(ch, &w, &h) == 0;
    pthread_mutex_lock(&g_lock);
    int ready = !g_ch[ch].nx.on && !g_ch[ch].port_wait && got && w == g_ch[ch].src_w && h == g_ch[ch].src_h;
    if (g_ch[ch].veil && g_ch[ch].veil_gen == gen && (ready || t >= VEIL_MAX_MS)) {
        g_ch[ch].veil = 0;
        fprintf(stderr, "sigmastar: decoder %d: settled %ld ms after the change%s\n", ch, t,
                ready ? "" : ", without a picture of its size");
    }
    pthread_mutex_unlock(&g_lock);
}

int hal_display_settling(int ch)
{
    if (ch < 0 || ch >= MAX_CH) return 0;
    pthread_mutex_lock(&g_lock);
    int r = (g_ch[ch].veil && ms_since(&g_ch[ch].veil_at) < VEIL_MAX_MS) || g_ch[ch].catch.cu.on;
    pthread_mutex_unlock(&g_lock);
    return r;
}

int hal_dec_send(int ch, const vg_au_t *au)
{
    if (ch < 0 || ch >= MAX_CH) return -1;
    if (g_ch[ch].lost && au->key) dec_reopen_lost(ch);
    if (g_ch[ch].out_small && au->key) dec_reopen_larger(ch);
    if (g_ch[ch].codec == VG_CODEC_NONE) return -1;
    /* MI_VDEC takes an AU whole: one larger than its buffer never goes in.
     * At a keyframe the decoder can start over with a larger one. The
     * stream goes to a decoder taking over, if there is one: the old one
     * keeps its last picture on screen. */
    unsigned buf = g_ch[ch].nx.on ? g_ch[ch].nx.buf : g_ch[ch].buf_size;
    if (au->len > buf &&
        !(au->key && au->len <= VDEC_BUF_MAX && dec_regrow(ch, au->len) == 0)) {
        if (!g_ch[ch].too_big)
            fprintf(stderr, "sigmastar: decoder %d: %zu-byte AU over its %u-byte buffer, dropped\n",
                    ch, au->len, buf);
        g_ch[ch].too_big = 1;
        return -1;
    }
    int nx = g_ch[ch].nx.on, id = nx ? g_ch[ch].nx.vdec : g_ch[ch].vdec;
    MI_VDEC_VideoStream_t s;
    memset(&s, 0, sizeof s);
    s.pu8Addr = (MI_U8 *)au->data;
    s.u32Len = (MI_U32)au->len;
    s.u64PTS = au->pts_us;
    s.bEndOfFrame = 1;
    /* The bitstream buffer fills while the decoder lags: wait a little. */
    MI_S32 rc = MI_ERR_VDEC_BUF_FULL;
    for (int i = 0; i < SEND_TRIES && rc == MI_ERR_VDEC_BUF_FULL; ++i)
        rc = MI_VDEC_SendStream(id, &s, SEND_TIMEOUT_MS);
    if (rc == MI_SUCCESS) atomic_fetch_add(&g_ch[ch].catch.sent, 1);
    /* Looked at with every picture sent while it waits: the new picture
     * shows at the old size until then. */
    if (g_ch[ch].port_wait && !nx && ms_since(&g_ch[ch].port_checked) >= PORT_CHECK_MS) {
        clock_gettime(CLOCK_MONOTONIC, &g_ch[ch].port_checked);
        unsigned w = 0, h = 0;
        int arrived = disp_recv_size(ch, &w, &h) == 0 && w == g_ch[ch].src_w && h == g_ch[ch].src_h;
        if (arrived || ms_since(&g_ch[ch].switched) >= PORT_WAIT_MS) {
            pthread_mutex_lock(&g_lock);
            if (g_ch[ch].port_wait && g_ch[ch].vdec == id) {
                g_ch[ch].port_wait = 0;
                port_place(ch);
                fprintf(stderr, "sigmastar: decoder %d: its picture on screen %ld ms after the switch\n",
                        ch, ms_since(&g_ch[ch].switched));
            }
            pthread_mutex_unlock(&g_lock);
        }
    }
    /* not while a decoder takes over: it is not settled before the swap */
    if (g_ch[ch].veil && !nx && ms_since(&g_ch[ch].veil_checked) >= PORT_CHECK_MS) veil_check(ch);
    if (nx && !g_ch[ch].catch.cu.on) {
        MI_VDEC_ChnStat_t st;
        memset(&st, 0, sizeof st);
        if ((MI_VDEC_GetChnStat(id, &st) == MI_SUCCESS && st.u32DecodeStreamFrames >= TAKEOVER_PICS) ||
            ms_since(&g_ch[ch].nx.since) >= TAKEOVER_MS) {
            pthread_mutex_lock(&g_lock);
            if (g_ch[ch].nx.on && g_ch[ch].nx.vdec == id) nx_swap(ch);
            pthread_mutex_unlock(&g_lock);
        }
    }
    return rc == MI_SUCCESS ? 0 : -1;
}

void hal_dec_reset(int ch)
{
    if (ch < 0 || ch >= MAX_CH) return;
    pthread_mutex_lock(&g_lock);
    /* A new decoder for the same stream, not MI_VDEC_StopChn/ResetChn/
     * StartChn: in emulation MI_VDEC_ResetChn never returned after a camera
     * dropped mid-stream (D state, msleep), and every other decoder stopped
     * with it. Destroying and creating a channel is what changing pages
     * does all the time. */
    if (g_ch[ch].codec != VG_CODEC_NONE) dec_recreate(ch, g_ch[ch].buf_size);
    pthread_mutex_unlock(&g_lock);
}

/* ---- capture: none on this SoC --------------------------------------------- */

int  hal_cap_start(int in, int ch, hal_cap_cb cb, void *user) { (void)in; (void)ch; (void)cb; (void)user; return -1; }
void hal_cap_stop(int in) { (void)in; }
int  hal_cap_signal(int in) { (void)in; return 0; }
int  hal_cap_sub_start(int in, hal_cap_cb cb, void *user) { (void)in; (void)cb; (void)user; return -1; }
void hal_cap_sub_stop(int in) { (void)in; }
/* No encoder of its own here. */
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
/* ---- the Mode's media heap (hal_mode_set, hal_mem_budget) ----------------------------
 *
 * No analytics engine here: the NVR's table (Operation > Mode) is which
 * channels fit the heap at the largest picture decoded and the local
 * display, from what tools/sstar_decmem measured on an SSR621Q (the
 * user's cameras' streams and synthetic ones at the sizes they lack,
 * one decoder at a time, vigild stopped; docs/platforms/sigmastar.md,
 * "Video memory"). Per decoder, of the heap's chunks: its bitstream
 * buffer (vdec-esBuf, buf_for), a work buffer (work-buf: 104 KiB H.264,
 * 172 H.265), two decoded pictures for a stream of one reference
 * (comprs-frm-buf, 1.5 bytes a pixel, not compressed despite the name;
 * mv-buf, 80 bytes a macroblock for H.264, a fifth of that for H.265;
 * fbc-*tbl-buf), and its output pictures (vdecN-outM: the port's queue
 * holds four, here at most 1920x1080, the full-screen tile's). H.264
 * takes more than H.265 (its motion vectors): its figures are the ones
 * kept, so a camera of either codec fits. Once for every decoder: the
 * VPU's common buffer (1716 KiB) and a VLC buffer sized by the largest
 * picture open (512 KiB up to D1, 6656 at 12MP); both within
 * MMA_RESERVE up to D1, the VLC's growth beyond it counted with the main
 * streams (once). The display's planes take nothing from the heap (the
 * video layer shows the decoders' own output pictures; the UI's GOP
 * layer is fbdev's memory); the zero channel's MJPEG encoder its ring,
 * venc-ring-mem0, 1368 KiB. */
void hal_mode_set(const hal_run_mode_t *m)
{
    if (m) g_run = *m;
}

/* As the Mode's constants (nvr_dec_cost_kb), fitted to those chunks: a
 * picture 1.9 bytes a 32-aligned pixel and 32 KiB (1.5 the picture, the
 * rest H.264's motion vectors and the tables: 15180 KiB measured at 4K
 * for 15537 counted, 3860 for 3908 at 1080p, 776 for 784 at D1), two for
 * a stream of one reference; the bitstream buffer buf_for's steps; the
 * work buffer H.265's; four output pictures at most 1920x1080. A decoder
 * counted so: 4628 KiB at D1 (4544 measured), 21252 at 1080p (21088),
 * 47580 at 4K (46800), 61220 at 12MP (60376). The VLC buffer 0.68 bytes a
 * pixel (a 4K camera's 5504 KiB) less the 512 KiB MMA_RESERVE keeps. */
static const hal_mem_point_t k_ss_bs[] = {
    { 720, 576, 512 }, { 1920, 1088, 1024 }, { 2592, 1944, 2048 }, { 8192, 8192, 4096 },
};
static hal_mem_budget_t g_mem = {
    /* video_kb, max_decoders: mem_init's */
    .base_kb = MMA_RESERVE >> 10,
    .zero_kb = 1368,
    .dec = { .align = 32, .pics = 2, .pic_num = 19, .pic_den = 10, .pic_kb = 32,
             .bs_steps = k_ss_bs, .n_bs_steps = (int)(sizeof k_ss_bs / sizeof k_ss_bs[0]),
             .work_kb = 172, .outs = 4, .out_w = 1920, .out_h = 1080,
             .once_num = 17, .once_den = 25, .once_less_kb = 512 },
    /* a full-screen tile and another main stream (a playback, a still) */
    .main_decoders = 2,
    .shown_only = 1,
    .measured = 1,
    .max_w = 4096, .max_h = 4096,
};

const hal_mem_budget_t *hal_mem_budget(void)
{
    /* the heap as hal_init found it; its decoder channels as mi_vdec says
     * (4 on the SDK's module with a real chip UUID, 32 on OpenIPC's) or a
     * refusal taught (vdec_make) */
    return g_mem.video_kb ? &g_mem : NULL;
}

/* ---- the zero channel: the video layer read back -------------------------------- */

/*
 * The i2m display has no writeback: MI_DISP_GetScreenFrame is in the API
 * but the SDK's mi_disp.ko answers it with an error without looking (its
 * MI_DISP_IMPL_GetScreenFrame is "return 31"), and the display HAL the
 * boot release has the source of reads nothing back. So each tile is read
 * from its decoder's output, the picture the display shows, through a
 * user queue of one on the decoder's output port (MI_SYS keeps the newest
 * picture there while hal_display_grab_keep is on), and drawn where the
 * port's window is (in fill, the part of it the display's zoom-in window
 * shows). A copy of each tile's last picture stays here, at the
 * window's size on the screen, for a decoder with nothing new (a still
 * camera) and as the place the scaling happens in cached memory: the
 * decoder's buffers are read a whole row at a time.
 */
static int g_grab;                  /* grab_keep: on */
static struct {
    unsigned char *pix;             /* y (w x h), then u and v ((w/2) x (h/2)) */
    unsigned       w, h;            /* 0: no picture yet */
    int            vdec;
    vg_rect_t      crop;            /* the part of the decoder's picture it is */
} g_gc[MAX_CH];
static pthread_mutex_t g_grab_lock = PTHREAD_MUTEX_INITIALIZER;     /* g_gc, the grab itself */

/* Locked (g_lock). */
static void grab_depth(int vdec)
{
    for (int ch = 0; ch < MAX_CH; ++ch)
        if (g_ch[ch].ord.on && g_ch[ch].ord.vdec == vdec) return;   /* order_main's queue */
    MI_SYS_ChnPort_t p = vdec_port(vdec);
    MI_SYS_SetChnOutputPortDepth(&p, g_grab ? 1 : 0, 4);
}

void hal_display_grab_keep(int on)
{
    pthread_mutex_lock(&g_grab_lock);
    pthread_mutex_lock(&g_lock);
    g_grab = on != 0;
    for (int ch = 0; ch < MAX_CH; ++ch) {
        if (g_ch[ch].codec != VG_CODEC_NONE) grab_depth(g_ch[ch].vdec);
        if (g_ch[ch].nx.on) grab_depth(g_ch[ch].nx.vdec);
    }
    pthread_mutex_unlock(&g_lock);
    if (!on)
        for (int ch = 0; ch < MAX_CH; ++ch) {
            free(g_gc[ch].pix);
            memset(&g_gc[ch], 0, sizeof g_gc[ch]);
        }
    pthread_mutex_unlock(&g_grab_lock);
}

/* The decoder's newest picture into the channel's copy, scaled to w x h
 * (nearest pixel): the part `crop` of it (port_zoom's, in the pixels of a
 * bw x bh picture; w == 0: all of it). 1 copied, 0 nothing new. */
static int grab_read(int ch, int vdec, unsigned w, unsigned h, const vg_rect_t *crop, unsigned bw, unsigned bh)
{
    MI_SYS_BufInfo_t bi, last;
    MI_SYS_BUF_HANDLE hb, held = 0;
    int have = 0;
    /* The queue is one deep; whatever else came, the newest. */
    for (int i = 0; i < 4; ++i) {
        memset(&bi, 0, sizeof bi);
        if (out_get(ch, vdec, &bi, &hb) != MI_SUCCESS) break;
        if (have) out_put(&last, held);
        held = hb;
        last = bi;
        have = 1;
    }
    if (!have) return 0;
    const MI_SYS_FrameData_t *f = &last.stFrameData;
    int rc = 0;
    static int told;
    if (last.eBufType != E_MI_SYS_BUFDATA_FRAME || f->ePixelFormat != E_MI_SYS_PIXEL_FRAME_YUV_SEMIPLANAR_420 ||
        f->eTileMode != E_MI_SYS_FRAME_TILE_MODE_NONE || f->eCompressMode != E_MI_SYS_COMPRESS_MODE_NONE ||
        !f->pVirAddr[0] || !f->pVirAddr[1] || f->u16Width < 2 || f->u16Height < 2) {
        if (!told++)
            fprintf(stderr, "sigmastar: zero channel: decoder %d gives format %d tile %d compress %d, "
                    "not linear NV12: its tile stays black\n", ch, f->ePixelFormat, f->eTileMode, f->eCompressMode);
        out_put(&last, held);
        return 0;
    }
    if (g_gc[ch].w != w || g_gc[ch].h != h || !g_gc[ch].pix) {
        free(g_gc[ch].pix);
        g_gc[ch].pix = malloc((size_t)w * h * 3 / 2);
        g_gc[ch].w = g_gc[ch].pix ? w : 0;
        g_gc[ch].h = g_gc[ch].pix ? h : 0;
    }
    unsigned sw = f->u16Width & ~1u, sh = f->u16Height & ~1u;
    /* the part shown, even, in this picture's pixels (the size it was
     * worked out for, unless a picture of another size is still on its
     * way) */
    unsigned cx = 0, cy = 0, cw = sw, chh = sh;
    if (crop->w > 0 && crop->h > 0 && bw && bh) {
        cx = (unsigned)((unsigned long long)crop->x * sw / bw) & ~1u;
        cy = (unsigned)((unsigned long long)crop->y * sh / bh) & ~1u;
        cw = (unsigned)((unsigned long long)crop->w * sw / bw) & ~1u;
        chh = (unsigned)((unsigned long long)crop->h * sh / bh) & ~1u;
        if (cw < 2 || chh < 2 || cx + cw > sw || cy + chh > sh) cx = cy = 0, cw = sw, chh = sh;
    }
    unsigned char *row = g_gc[ch].pix ? malloc(f->u32Stride[0] > f->u32Stride[1] ? f->u32Stride[0] : f->u32Stride[1]) : NULL;
    unsigned *xm = row ? malloc(sizeof *xm * w) : NULL;
    if (xm) {
        pic_flush(f, sh);
        for (unsigned x = 0; x < w; ++x) xm[x] = cx + (unsigned)((unsigned long long)x * cw / w);
        unsigned char *dy = g_gc[ch].pix, *du = dy + (size_t)w * h, *dv = du + (size_t)(w / 2) * (h / 2);
        unsigned last_sy = ~0u;
        for (unsigned y = 0; y < h; ++y) {
            unsigned sy = cy + (unsigned)((unsigned long long)y * chh / h);
            if (sy != last_sy) memcpy(row, (unsigned char *)f->pVirAddr[0] + (size_t)sy * f->u32Stride[0], sw);
            last_sy = sy;
            for (unsigned x = 0; x < w; ++x) dy[(size_t)y * w + x] = row[xm[x]];
        }
        last_sy = ~0u;
        for (unsigned y = 0; y < h / 2; ++y) {
            unsigned sy = cy / 2 + (unsigned)((unsigned long long)y * (chh / 2) / (h / 2));
            if (sy != last_sy) memcpy(row, (unsigned char *)f->pVirAddr[1] + (size_t)sy * f->u32Stride[1], sw);
            last_sy = sy;
            for (unsigned x = 0; x < w / 2; ++x) {
                unsigned sx = xm[2 * x] & ~1u;
                du[(size_t)y * (w / 2) + x] = row[sx];
                dv[(size_t)y * (w / 2) + x] = row[sx + 1];
            }
        }
        g_gc[ch].vdec = vdec;
        g_gc[ch].crop = *crop;
        rc = 1;
    }
    free(xm);
    free(row);
    out_put(&last, held);
    return rc;
}

int hal_display_grab(const hal_pic_t *pic)
{
    struct { int on, vdec; vg_rect_t r, crop; unsigned bw, bh; } t[MAX_CH];
    pthread_mutex_lock(&g_lock);
    int grab = g_grab;
    for (int ch = 0; ch < MAX_CH; ++ch) {
        vg_rect_t w = g_ch[ch].win;
        t[ch].on = g_ch[ch].codec != VG_CODEC_NONE && g_ch[ch].scr.w && w.w > 0 && w.h > 0 && g_w && g_h;
        t[ch].vdec = g_ch[ch].vdec;
        t[ch].crop = g_ch[ch].crop;
        t[ch].bw = g_ch[ch].crop_bw;
        t[ch].bh = g_ch[ch].crop_bh;
        if (!t[ch].on) continue;
        /* the window on the output, as screen pixels of pic (the margins
         * taken off: the zero channel shows the screen), even */
        vg_rect_t u = overscan_unmap(&w, &g_inner, pic->w, pic->h);
        int x0 = u.x, x1 = u.x + u.w, y0 = u.y, y1 = u.y + u.h;
        x0 &= ~1;
        y0 &= ~1;
        x1 = x1 > (int)pic->w ? (int)pic->w : x1 & ~1;
        y1 = y1 > (int)pic->h ? (int)pic->h : y1 & ~1;
        t[ch].r = (vg_rect_t){ x0, y0, x1 - x0, y1 - y0 };
        t[ch].on = t[ch].r.w >= 2 && t[ch].r.h >= 2;
    }
    pthread_mutex_unlock(&g_lock);
    if (!grab) return -1;

    pthread_mutex_lock(&g_grab_lock);
    for (int ch = 0; ch < MAX_CH; ++ch) {
        if (!t[ch].on) continue;
        unsigned w = (unsigned)t[ch].r.w, h = (unsigned)t[ch].r.h;
        grab_read(ch, t[ch].vdec, w, h, &t[ch].crop, t[ch].bw, t[ch].bh);
        /* A picture of another decoder, of another size or another part of
         * it: not this one's. */
        const vg_rect_t *gc = &g_gc[ch].crop, *tc = &t[ch].crop;
        if (!g_gc[ch].pix || g_gc[ch].w != w || g_gc[ch].h != h || g_gc[ch].vdec != t[ch].vdec ||
            gc->x != tc->x || gc->y != tc->y || gc->w != tc->w || gc->h != tc->h)
            continue;
        const unsigned char *sy = g_gc[ch].pix, *su = sy + (size_t)w * h, *sv = su + (size_t)(w / 2) * (h / 2);
        unsigned x = (unsigned)t[ch].r.x, y = (unsigned)t[ch].r.y;
        for (unsigned r = 0; r < h; ++r) memcpy(pic->y + (size_t)(y + r) * pic->ys + x, sy + (size_t)r * w, w);
        for (unsigned r = 0; r < h / 2; ++r) {
            memcpy(pic->u + (size_t)(y / 2 + r) * pic->cs + x / 2, su + (size_t)r * (w / 2), w / 2);
            memcpy(pic->v + (size_t)(y / 2 + r) * pic->cs + x / 2, sv + (size_t)r * (w / 2), w / 2);
        }
    }
    pthread_mutex_unlock(&g_grab_lock);
    return 0;
}

/* A snapshot's picture: the decoder's output port, held a moment with a
 * user queue of one as the zero channel holds it (left as the zero
 * channel wants it afterwards), copied whole at the size the decoder
 * scales to (the tile's on the output: decoders are scarce here, four on
 * the SSR621Q, and a channel off the screen has none to read). */
/* A decoder's output picture (linear NV12) as hal_pic_t's 4:2:0 planes,
 * copied, `shrink` (1, 2, 4) times smaller each way: 0, or -1 (another
 * layout, or out of memory). */
static int nv12_pic(const MI_SYS_BufInfo_t *bi, unsigned shrink, hal_pic_t *pic)
{
    const MI_SYS_FrameData_t *f = &bi->stFrameData;
    unsigned w = f->u16Width & ~1u, h = f->u16Height & ~1u;
    if (bi->eBufType != E_MI_SYS_BUFDATA_FRAME || f->ePixelFormat != E_MI_SYS_PIXEL_FRAME_YUV_SEMIPLANAR_420 ||
        f->eTileMode != E_MI_SYS_FRAME_TILE_MODE_NONE || f->eCompressMode != E_MI_SYS_COMPRESS_MODE_NONE ||
        !f->pVirAddr[0] || !f->pVirAddr[1] || w < 2 || h < 2)
        return -1;
    pic_flush(f, h);
    sp420_t sp = { f->pVirAddr[0], f->pVirAddr[1], w, h, f->u32Stride[0], f->u32Stride[1], 0 };
    return sp420_shrink(&sp, shrink, pic);
}

/* ---- a picture decoded on the side (hal_dec_still) ----------------------------------
 *
 * A decoder number and its share of the media heap taken for one
 * keyframe, sent with the end of the stream so the decoder gives the
 * picture at once, and given back: the main stream's picture at its own
 * size while the tile decodes the sub-stream. */

static pthread_mutex_t g_still_lock = PTHREAD_MUTEX_INITIALIZER;

int hal_dec_still(vg_codec_t codec, const vg_stream_info_t *si, const vg_au_t *key, unsigned shrink, int timeout_ms,
                  hal_pic_t *pic, char *why, size_t cap)
{
    if (codec != VG_CODEC_H264 && codec != VG_CODEC_H265) {
        snprintf(why, cap, "not H.264 or H.265");
        return -1;
    }
    if (!si->width || !si->height || !key || !key->len) {
        snprintf(why, cap, "no picture size or keyframe");
        return -1;
    }
    unsigned buf = key->len * 2 < VDEC_BUF_MIN ? VDEC_BUF_MIN : key->len * 2 > VDEC_BUF_MAX ? VDEC_BUF_MAX
                                                                                          : (unsigned)key->len * 2;
    if (key->len > buf) {
        snprintf(why, cap, "a %zu-byte keyframe", key->len);
        return -1;
    }
    pthread_mutex_lock(&g_still_lock);
    pthread_mutex_lock(&g_lock);
    unsigned ow = si->width, oh = si->height;
    unsigned long long need = dec_footprint(si, buf, ow, oh);
    if (g_mem_known && g_mem_used + need > g_mem_budget) {
        unsigned long long left = g_mem_budget > g_mem_used ? g_mem_budget - g_mem_used : 0;
        pthread_mutex_unlock(&g_lock);
        pthread_mutex_unlock(&g_still_lock);
        snprintf(why, cap, "%ux%u needs ~%llu MB of the media heap, %llu MB free now", si->width, si->height,
                 need >> 20, left >> 20);
        return -1;
    }
    int id = vdec_make(-1, codec, si, buf, &ow, &oh);
    if (id < 0) {
        pthread_mutex_unlock(&g_lock);
        pthread_mutex_unlock(&g_still_lock);
        snprintf(why, cap, "no decoder free now");
        return -1;
    }
    g_mem_used += need;
    MI_SYS_ChnPort_t port = vdec_port(id);
    MI_SYS_SetChnOutputPortDepth(&port, 1, 2);
    pthread_mutex_unlock(&g_lock);

    MI_VDEC_VideoStream_t st;
    memset(&st, 0, sizeof st);
    st.pu8Addr = (MI_U8 *)key->data;
    st.u32Len = (MI_U32)key->len;
    st.u64PTS = key->pts_us;
    st.bEndOfFrame = 1;
    st.bEndOfStream = 1;                    /* the picture out now, not held for the next */
    MI_S32 rc = MI_VDEC_SendStream(id, &st, SEND_TIMEOUT_MS);
    int out = -1;
    if (rc != MI_SUCCESS) {
        snprintf(why, cap, "MI_VDEC_SendStream 0x%x", (unsigned)rc);
    } else {
        struct timespec t0;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        MI_SYS_BufInfo_t bi;
        MI_SYS_BUF_HANDLE hb;
        for (;;) {
            memset(&bi, 0, sizeof bi);
            if (MI_SYS_ChnOutputPortGetBuf(&port, &bi, &hb) == MI_SUCCESS) {
                out = nv12_pic(&bi, shrink, pic);
                MI_SYS_ChnOutputPortPutBuf(hb);
                if (out < 0) snprintf(why, cap, "the decoder's picture is not linear NV12");
                break;
            }
            if (ms_since(&t0) >= timeout_ms) {
                snprintf(why, cap, "no picture in %d ms", timeout_ms);
                break;
            }
            struct timespec nap = { 0, 10 * 1000000 };
            nanosleep(&nap, NULL);
        }
    }
    pthread_mutex_lock(&g_lock);
    vdec_free(id);
    g_mem_used -= need;
    pthread_mutex_unlock(&g_lock);
    pthread_mutex_unlock(&g_still_lock);
    if (out == 0)
        fprintf(stderr, "sigmastar: still: %s %ux%u decoded on vdec %d\n", vg_codec_name(codec), pic->w, pic->h, id);
    return out;
}

int hal_display_still(int ch, hal_pic_t *pic, int timeout_ms)
{
    if (ch < 0 || ch >= MAX_CH) return -1;
    pthread_mutex_lock(&g_grab_lock);
    pthread_mutex_lock(&g_lock);
    /* not while it catches up: its pictures are of the past */
    int vdec = g_ch[ch].vdec, on = g_ch[ch].codec != VG_CODEC_NONE && !g_ch[ch].catch.cu.on;
    MI_SYS_ChnPort_t port = vdec_port(vdec);
    int own = g_ch[ch].ord.on;              /* order_main's queue: left as it is */
    if (on && !g_grab && !own) MI_SYS_SetChnOutputPortDepth(&port, 1, 4);
    pthread_mutex_unlock(&g_lock);
    if (!on) {
        pthread_mutex_unlock(&g_grab_lock);
        return -1;
    }
    MI_SYS_BufInfo_t bi;
    MI_SYS_BUF_HANDLE hb;
    int have = 0, rc = -1;
    struct timespec t0, t;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    /* A picture already queued is older than the asking (the zero channel
     * leaves one there): the next one. */
    if (g_grab || own) {
        memset(&bi, 0, sizeof bi);
        if (out_get(ch, vdec, &bi, &hb) == MI_SUCCESS) out_put(&bi, hb);
    }
    for (;;) {
        memset(&bi, 0, sizeof bi);
        if (out_get(ch, vdec, &bi, &hb) == MI_SUCCESS) {
            have = 1;
            break;
        }
        clock_gettime(CLOCK_MONOTONIC, &t);
        if ((t.tv_sec - t0.tv_sec) * 1000 + (t.tv_nsec - t0.tv_nsec) / 1000000 >= timeout_ms) break;
        /* let go of while it waits: the zero channel's pictures (and the
         * Heatmap's measure, tile_motion.c, a channel a second) go on */
        pthread_mutex_unlock(&g_grab_lock);
        struct timespec nap = { 0, 10 * 1000000 };
        nanosleep(&nap, NULL);
        pthread_mutex_lock(&g_grab_lock);
    }
    if (have) {
        rc = nv12_pic(&bi, 1, pic);
        if (rc < 0)
            fprintf(stderr, "sigmastar: snapshot: decoder %d gives format %d tile %d compress %d, not linear NV12\n",
                    ch, bi.stFrameData.ePixelFormat, bi.stFrameData.eTileMode, bi.stFrameData.eCompressMode);
        out_put(&bi, hb);
    }
    pthread_mutex_lock(&g_lock);
    /* Back as it was, unless the decoder went meanwhile (a new one starts
     * with the zero channel's depth: grab_depth). */
    if (!g_grab && g_ch[ch].codec != VG_CODEC_NONE && g_ch[ch].vdec == vdec && !g_ch[ch].ord.on)
        MI_SYS_SetChnOutputPortDepth(&port, 0, 4);
    pthread_mutex_unlock(&g_lock);
    pthread_mutex_unlock(&g_grab_lock);
    return rc;
}

/* ---- the output's adjustments: margins, picture, HDMI sound ---------------------------- */

int hal_display_set_margins(const vg_margins_t *m)
{
    if (g_mode < 0) {                   /* before hal_init: kept for it */
        g_margins = *m;
        return 0;
    }
    pthread_mutex_lock(&g_lock);
    if (m->top == g_margins.top && m->bottom == g_margins.bottom && m->left == g_margins.left &&
        m->right == g_margins.right) {
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    g_margins = *m;
    g_inner = overscan_inner(g_w, g_h, &g_margins, 2);
    /* each tile's window to its place in the inner rectangle, as for a
     * new mode (a larger one: a new decoder at a keyframe) */
    for (int ch = 0; ch < MAX_CH; ++ch) {
        if (!g_ch[ch].scr.w) continue;
        g_ch[ch].tile = to_output(&g_ch[ch].scr);
        if (g_ch[ch].codec == VG_CODEC_NONE) continue;
        out_follow(ch);
        if (port_place(ch) == 0) MI_DISP_ShowInputPort(DISP_LAYER, ch);
    }
    vg_rect_t in = g_inner;
    pthread_mutex_unlock(&g_lock);
    int rc = sstar_fb_screen(g_w, g_h, &in);
    fprintf(stderr, "sigmastar: margins %u/%u/%u/%u %%: the screen at %d,%d %dx%d of %ux%u%s\n", m->top,
            m->bottom, m->left, m->right, in.x, in.y, in.w, in.h, g_w, g_h, rc < 0 ? " (the UI layer did not follow)" : "");
    return rc;
}

/*
 * The picture: MI_DISP's HDMI and VGA parameters (open_mhal's
 * _HalDispIfSetDeviceHdmiParam/VgaParam: luma, contrast, hue and
 * saturation through its non-linear curves, 50 their unity, into the
 * colour engine's matrix; sharpness to the peaking filter, which needs the
 * PQ tables: "Peaking is not set" without them; for VGA also the gain, the
 * DAC's per-channel trim). The colour controls are the preset's own; the
 * sharpness is an offset from the display's own, read back once (0 here).
 *
 * What the display does, from open_mhal's source and the boards:
 * - One colour engine for HDMI and VGA (HAL_DISP_COLOR_CSC_ID): a YUV->RGB
 *   matrix that takes the video and the UI layer already mixed (the GOP
 *   outputs YUV, hal_gop.c; the UI's colours changed with the presets on
 *   the boards), and both outputs get its RGB.
 * - The matrix: each output keeps the one MI_DISP_GetHdmiParam/GetVgaParam
 *   answers, BT601_TO_RGB_PC (mi_disp's default, _MI_DISP_CreateDevice),
 *   which is also what XM's own firmware sends: its application sets the
 *   parameters at start and passes the matrix read back through. Until a
 *   Set the engine runs open_mhal's device init, BT.709 (HDTV): Standard,
 *   never left, is that; any other read back than the two RGB_PC ones
 *   gives BT.709.
 * - The VGA gain: 50 keeps the chip's own DAC trim (the curve is centred
 *   on it); the 0 read back put all three channels at the curve's bottom,
 *   a colour cast on VGA in every preset but Standard.
 * - The gamma table (MI_DISP_DeviceSetGammaParam) is not in RGB: the same
 *   curve on its three channels turned the whole screen purple at 0.8 and
 *   green at 1.1, as a curve on Y, Cb and Cr does. Which table is Y is not
 *   known, so vigild leaves it off, as the display starts (pq.ini's
 *   gamma_en 0), and switches it off once in case an earlier vigild left
 *   it on.
 * Locked, or before any other thread runs.
 */
static struct {
    int                 read;           /* 1 the display's own were read, -1 could not be */
    MI_DISP_HdmiParam_t hdmi0;
    MI_DISP_VgaParam_t  vga0;
    int                 set, changed;   /* hal_display_set_picture was called; not standard once */
    int                 gamma_off;      /* the gamma table was switched off */
    vg_picture_t        p;
} g_pic;

static MI_U32 pic_adj(MI_U32 base, unsigned v)
{
    long r = (long)base + (long)v - 50;
    return (MI_U32)(r < 0 ? 0 : r > 100 ? 100 : r);
}

static void csc_adj(MI_DISP_Csc_t *c, const vg_picture_t *p)
{
    /* the matrix read back (above), unless it is not YUV to RGB */
    if (c->eCscMatrix != E_MI_DISP_CSC_MATRIX_BT601_TO_RGB_PC && c->eCscMatrix != E_MI_DISP_CSC_MATRIX_BT709_TO_RGB_PC)
        c->eCscMatrix = E_MI_DISP_CSC_MATRIX_BT709_TO_RGB_PC;
    c->u32Luma = p->luma;
    c->u32Contrast = p->contrast;
    c->u32Hue = p->hue;
    c->u32Saturation = p->saturation;
}

static void picture_apply(void)
{
    if (!g_pic.set || g_mode < 0) return;
    if (!g_pic.read) {
        MI_S32 rh = MI_DISP_GetHdmiParam(DISP_DEV, &g_pic.hdmi0), rv = MI_DISP_GetVgaParam(DISP_DEV, &g_pic.vga0);
        const MI_DISP_Csc_t *c = &g_pic.hdmi0.stCsc;
        g_pic.read = rh == MI_SUCCESS && rv == MI_SUCCESS ? 1 : -1;
        fprintf(stderr, "sigmastar: picture as read: HDMI matrix %d luma %u contrast %u hue %u saturation %u "
                "sharpness %u gain %u, VGA matrix %d luma %u contrast %u saturation %u sharpness %u gain %u "
                "(0x%x 0x%x)\n",
                c->eCscMatrix, c->u32Luma, c->u32Contrast, c->u32Hue, c->u32Saturation, g_pic.hdmi0.u32Sharpness,
                g_pic.hdmi0.u32Gain, g_pic.vga0.stCsc.eCscMatrix, g_pic.vga0.stCsc.u32Luma,
                g_pic.vga0.stCsc.u32Contrast, g_pic.vga0.stCsc.u32Saturation, g_pic.vga0.u32Sharpness,
                g_pic.vga0.u32Gain, rh, rv);
    }
    if (g_pic.read < 0) return;
    if (!g_pic.changed) return;         /* standard, never left: the display as it is */
    MI_DISP_HdmiParam_t h = g_pic.hdmi0;
    MI_DISP_VgaParam_t v = g_pic.vga0;
    csc_adj(&h.stCsc, &g_pic.p);
    csc_adj(&v.stCsc, &g_pic.p);
    h.u32Sharpness = pic_adj(h.u32Sharpness, g_pic.p.sharpness);
    v.u32Sharpness = pic_adj(v.u32Sharpness, g_pic.p.sharpness);
    h.u32Gain = 50;                     /* unused for HDMI */
    v.u32Gain = 50;                     /* the chip's DAC trim (above) */
    MI_S32 rh = MI_DISP_SetHdmiParam(DISP_DEV, &h), rv = MI_DISP_SetVgaParam(DISP_DEV, &v), rg = MI_SUCCESS;
    if (!g_pic.gamma_off) {
        /* the table goes in even when off (open_mhal copies 33 points) */
        MI_U8 lin[33];
        for (int i = 0; i < 33; ++i) lin[i] = (MI_U8)(i < 32 ? i * 8 : 255);
        MI_DISP_GammaParam_t gp = { .bEn = 0, .u16EntryNum = 33, .pu8ColorR = lin, .pu8ColorG = lin,
                                    .pu8ColorB = lin };
        rg = MI_DISP_DeviceSetGammaParam(DISP_DEV, &gp);
        g_pic.gamma_off = rg == MI_SUCCESS;
    }
    fprintf(stderr, "sigmastar: picture: matrix %d/%d, luma %u contrast %u hue %u saturation %u sharpness %u/%u, "
            "VGA gain 50 (HDMI 0x%x VGA 0x%x gamma off 0x%x)\n", h.stCsc.eCscMatrix, v.stCsc.eCscMatrix,
            g_pic.p.luma, g_pic.p.contrast, g_pic.p.hue, g_pic.p.saturation, h.u32Sharpness, v.u32Sharpness, rh, rv,
            rg);
}

int hal_display_set_picture(const vg_picture_t *p)
{
    pthread_mutex_lock(&g_lock);
    int standard = p->luma == 50 && p->contrast == 50 && p->hue == 50 && p->saturation == 50 &&
                   p->sharpness == 50;
    g_pic.p = *p;
    g_pic.set = 1;
    g_pic.changed |= !standard;
    picture_apply();
    int rc = g_pic.read < 0 ? -1 : 0;
    pthread_mutex_unlock(&g_lock);
    return rc;
}

/*
 * HDMI sound. The i2m's audio block feeds the HDMI transmitter itself
 * (open_mhal's HalAud2Hdmi routes its DMA there when an output device with
 * the HDMI flag opens): MI_AO device 3 is HDMI and the line out, 2 HDMI
 * alone (device 3 tried first, 2 when it is refused). HDMI takes 32, 44.1
 * or 48 kHz; the core resamples to 48 kHz stereo. MI_AO_SetVolume (whole
 * dB, -60..+30, the shared digital gain) is the volume, 0 muted, 1..100 as
 * (v - 100) / 2 dB (100: 0 dB, never above: camera sound would clip); it
 * answers only once the device is enabled, so it is kept and set at open.
 * The transmitter sends no audio packets unless open_hdmi says so
 * (/sys/kernel/open_hdmi/audio: the rate, or off); open_hdmi keeps it
 * through a mode switch (hal_display_set_mode writes `output` again) and
 * the transmitter's own hot-plug handling sets the audio up again with
 * the rest (docs/platforms/sigmastar.md, "HDMI sound").
 */
#include "mi_ao.h"

#define HDMI_AUDIO_SYSFS "/sys/kernel/open_hdmi/audio"
#define AO_PT_PER_FRM    1024       /* samples a frame of the device's buffer: 21 ms */
#define AO_FRM_NUM       8          /* ... and frames: 170 ms */
#define AO_SEND_MS       100

static struct {
    pthread_mutex_t lock;
    unsigned volume;
    int      mute;
    int      dev;                   /* the device opened, -1 none */
    unsigned rate, channels;
    int      told;                  /* a failure was said */
} g_audio = { PTHREAD_MUTEX_INITIALIZER, 80, 0, -1, 0, 0, 0 };

static int ao_db(void)
{
    return g_audio.volume ? ((int)g_audio.volume - 100) / 2 : -60;
}

/* Under g_audio.lock, with a device open. */
static void ao_volume(void)
{
    MI_S32 r = MI_AO_SetVolume(g_audio.dev, ao_db());
    MI_S32 m = MI_AO_SetMute(g_audio.dev, g_audio.mute || !g_audio.volume);
    if (r != MI_SUCCESS || m != MI_SUCCESS)
        fprintf(stderr, "sigmastar: MI_AO_SetVolume %d dB: 0x%x, SetMute: 0x%x\n", ao_db(), (unsigned)r, (unsigned)m);
}

int hal_audio_set_volume(unsigned volume, int mute)
{
    pthread_mutex_lock(&g_audio.lock);
    g_audio.volume = volume > 100 ? 100 : volume;
    g_audio.mute = mute;
    if (g_audio.dev >= 0) ao_volume();
    else
        fprintf(stderr, "sigmastar: HDMI volume %u (%d dB)%s, set when sound plays\n", g_audio.volume, ao_db(),
                mute || !g_audio.volume ? ", muted" : "");
    pthread_mutex_unlock(&g_audio.lock);
    return 0;
}

/* open_hdmi's audio attribute: the rate, or "off". */
static void hdmi_audio(const char *what)
{
    FILE *f = fopen(HDMI_AUDIO_SYSFS, "w");
    if (!f) {
        fprintf(stderr, "sigmastar: %s missing: an open_hdmi without audio, the TV gets none\n", HDMI_AUDIO_SYSFS);
        return;
    }
    if (fprintf(f, "%s\n", what) < 0 || fclose(f) != 0)
        fprintf(stderr, "sigmastar: %s %s refused\n", HDMI_AUDIO_SYSFS, what);
    else
        fprintf(stderr, "sigmastar: HDMI audio %s\n", what);
}

static int ao_open_dev(int dev, unsigned rate)
{
    MI_AUDIO_Attr_t a;
    memset(&a, 0, sizeof a);
    a.eSamplerate = (MI_AUDIO_SampleRate_e)rate;
    a.eBitwidth = E_MI_AUDIO_BIT_WIDTH_16;
    a.eWorkmode = E_MI_AUDIO_MODE_I2S_MASTER;
    a.eSoundmode = E_MI_AUDIO_SOUND_MODE_STEREO;
    a.u32FrmNum = AO_FRM_NUM;
    a.u32PtNumPerFrm = AO_PT_PER_FRM;
    /* 2 with stereo: with 1 libmi_ao takes the interleaved samples for mono and
     * doubles each, so the output takes them at half their rate */
    a.u32ChnCnt = 2;
    MI_S32 r = MI_AO_SetPubAttr(dev, &a);
    if (r == MI_SUCCESS) r = MI_AO_Enable(dev);
    if (r == MI_SUCCESS) {
        r = MI_AO_EnableChn(dev, 0);
        if (r != MI_SUCCESS) MI_AO_Disable(dev);
    }
    if (r != MI_SUCCESS && !g_audio.told)
        fprintf(stderr, "sigmastar: MI_AO device %d at %u Hz: 0x%x\n", dev, rate, (unsigned)r);
    return r == MI_SUCCESS ? 0 : -1;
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
    if ((rate != 32000 && rate != 44100 && rate != 48000) || channels != 2) return -1;
    pthread_mutex_lock(&g_audio.lock);
    if (g_audio.dev >= 0) {
        pthread_mutex_unlock(&g_audio.lock);
        return 0;
    }
    char r[16];
    snprintf(r, sizeof r, "%u", rate);
    hdmi_audio(r);
    int dev = ao_open_dev(3, rate) == 0 ? 3 : ao_open_dev(2, rate) == 0 ? 2 : -1;
    if (dev < 0) {
        if (!g_audio.told) fprintf(stderr, "sigmastar: no sound output (MI_AO would not start)\n");
        g_audio.told = 1;
        hdmi_audio("off");
        pthread_mutex_unlock(&g_audio.lock);
        return -1;
    }
    g_audio.told = 0;
    g_audio.dev = dev;
    g_audio.rate = rate;
    g_audio.channels = channels;
    ao_volume();
    fprintf(stderr, "sigmastar: sound on MI_AO device %d (%s), %u Hz stereo, %d dB%s\n", dev,
            dev == 3 ? "HDMI and line out" : "HDMI", rate, ao_db(), g_audio.mute ? ", muted" : "");
    pthread_mutex_unlock(&g_audio.lock);
    return 0;
}

int hal_audio_write(const int16_t *pcm, unsigned frames)
{
    pthread_mutex_lock(&g_audio.lock);
    int dev = g_audio.dev;
    pthread_mutex_unlock(&g_audio.lock);
    if (dev < 0) return -1;
    /* Called from the audio thread only, which also closes: dev stays. */
    MI_AUDIO_Frame_t f;
    memset(&f, 0, sizeof f);
    f.eBitwidth = E_MI_AUDIO_BIT_WIDTH_16;
    f.eSoundmode = E_MI_AUDIO_SOUND_MODE_STEREO;
    f.apVirAddr[0] = (void *)pcm;
    f.u32Len = frames * 4;              /* interleaved, as the SDK's demo sends it */
    for (int tries = 0; tries < 10; ++tries) {
        MI_S32 r = MI_AO_SendFrame(dev, 0, &f, AO_SEND_MS);
        if (r == MI_SUCCESS) return (int)frames;
        /* Full: the output plays on, try again (the call waited already). */
        if (r != MI_AO_ERR_NOBUF && r != MI_AO_ERR_BUSY) {
            fprintf(stderr, "sigmastar: MI_AO_SendFrame: 0x%x\n", (unsigned)r);
            return -1;
        }
    }
    return 0;
}

void hal_audio_close(void)
{
    pthread_mutex_lock(&g_audio.lock);
    if (g_audio.dev >= 0) {
        MI_AO_DisableChn(g_audio.dev, 0);
        MI_AO_Disable(g_audio.dev);
        g_audio.dev = -1;
        hdmi_audio("off");
    }
    pthread_mutex_unlock(&g_audio.lock);
}

/*
 * The board's audio input, for talking to a camera from the recorder. The
 * i2m's codec has an analog microphone input and a line input (the
 * stock XM firmware's device tree sets micin-gain-level and
 * linein-gain-level for it, and its App opens MI_AI for its own talk:
 * "MIC Open"); whether a board wires either to a connector is the
 * board's. MI_AI device 0 is the analog microphone and 3 the line input
 * (libmi_ai's gain checks: "Amic Front Gain only support 0~21", "Linein
 * Front Gain only support 0~7"); 0 is tried first, 3 when it is refused.
 * Mono, 16-bit, 20 ms frames (the rate / 50 samples). Written from the
 * SDK's headers; not run on a board, and in emulation the device gives no
 * sound (docs/platforms/sigmastar.md, "Talk").
 */
#include "mi_ai.h"

#define AI_FRM_NUM 8

static struct {
    pthread_mutex_t lock;
    int      dev;                   /* opened, -1 none */
    unsigned rate;
    int16_t  left[2048];            /* a frame's samples not yet read */
    unsigned left_n, left_off;
    int      told;
} g_ai = { PTHREAD_MUTEX_INITIALIZER, -1, 0, { 0 }, 0, 0, 0 };

static int ai_open_dev(int dev, unsigned rate)
{
    MI_AUDIO_Attr_t a;
    memset(&a, 0, sizeof a);
    a.eSamplerate = (MI_AUDIO_SampleRate_e)rate;
    a.eBitwidth = E_MI_AUDIO_BIT_WIDTH_16;
    a.eWorkmode = E_MI_AUDIO_MODE_I2S_MASTER;
    a.eSoundmode = E_MI_AUDIO_SOUND_MODE_MONO;
    a.u32FrmNum = AI_FRM_NUM;
    a.u32PtNumPerFrm = rate / 50;
    a.u32ChnCnt = 1;
    MI_S32 r = MI_AI_SetPubAttr(dev, &a);
    if (r == MI_SUCCESS) r = MI_AI_Enable(dev);
    if (r == MI_SUCCESS) {
        r = MI_AI_EnableChn(dev, 0);
        if (r != MI_SUCCESS) MI_AI_Disable(dev);
    }
    if (r != MI_SUCCESS && !g_ai.told)
        fprintf(stderr, "sigmastar: MI_AI device %d at %u Hz: 0x%x\n", dev, rate, (unsigned)r);
    return r == MI_SUCCESS ? 0 : -1;
}

int hal_audio_in_open(unsigned rate)
{
    if (rate != 8000 && rate != 16000 && rate != 48000) return -1;
    pthread_mutex_lock(&g_ai.lock);
    if (g_ai.dev < 0) {
        int dev = ai_open_dev(0, rate) == 0 ? 0 : ai_open_dev(3, rate) == 0 ? 3 : -1;
        if (dev < 0) {
            if (!g_ai.told) fprintf(stderr, "sigmastar: no audio input (MI_AI would not start)\n");
            g_ai.told = 1;
            pthread_mutex_unlock(&g_ai.lock);
            return -1;
        }
        g_ai.told = 0;
        g_ai.dev = dev;
        g_ai.rate = rate;
        g_ai.left_n = g_ai.left_off = 0;
        fprintf(stderr, "sigmastar: audio input on MI_AI device %d (%s), %u Hz mono\n", dev,
                dev == 0 ? "microphone" : "line in", rate);
    }
    int ok = g_ai.rate == rate;
    pthread_mutex_unlock(&g_ai.lock);
    return ok ? 0 : -1;
}

int hal_audio_in_read(int16_t *pcm, unsigned frames, int timeout_ms)
{
    /* One reader, which also closes: dev stays while it reads. */
    pthread_mutex_lock(&g_ai.lock);
    int dev = g_ai.dev;
    pthread_mutex_unlock(&g_ai.lock);
    if (dev < 0) return -1;
    if (!g_ai.left_n) {
        MI_AUDIO_Frame_t f;
        MI_AUDIO_AecFrame_t aec;
        memset(&f, 0, sizeof f);
        memset(&aec, 0, sizeof aec);
        MI_S32 r = MI_AI_GetFrame(dev, 0, &f, &aec, timeout_ms);
        if (r != MI_SUCCESS) return 0;          /* nothing in time (or a hiccup: the reader tries again) */
        unsigned n = f.u32Len / 2;
        if (n > sizeof g_ai.left / sizeof g_ai.left[0]) n = sizeof g_ai.left / sizeof g_ai.left[0];
        if (f.apVirAddr[0]) memcpy(g_ai.left, f.apVirAddr[0], n * 2);
        else n = 0;
        MI_AI_ReleaseFrame(dev, 0, &f, &aec);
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
    if (g_ai.dev >= 0) {
        MI_AI_DisableChn(g_ai.dev, 0);
        MI_AI_Disable(g_ai.dev);
        fprintf(stderr, "sigmastar: audio input closed\n");
        g_ai.dev = -1;
    }
    pthread_mutex_unlock(&g_ai.lock);
}

/* ---- the buzzer ------------------------------------------------------------------------
 *
 * Xiongmai's SSR621Q NVR (NBD80S16S-KL) has its buzzer on GPIO 34
 * (PAD_TTL15), active high: the stock firmware's board file
 * (usr/jsons/LIBXMDVR.json, "BuzzerParams": {"BuzzerGpio": [0, 34]})
 * names group 0 pin 34, XmGpio.ko numbers group 0 from 0, and its
 * SystemBeep drives the pin high, waits, drives it low. The stock device
 * tree muxes that pad to EJTAG; a sysfs export asks the kernel's GPIO
 * driver for the pad, which puts it into GPIO mode. Other boards of this
 * chip set alarm_actions.buzzer_gpio instead.
 */
#define BUZZER_GPIO 34

static int gpio_put(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    if (!f) return -1;
    int ok = fputs(text, f) >= 0;
    return fclose(f) == 0 && ok ? 0 : -1;
}

/* the kernel shows it (sys_temp_read) */
int hal_soc_temp(void) { return HAL_TEMP_NONE; }

int hal_buzzer(int on)
{
    static int ready;
    char p[64];
    if (!ready) {
        snprintf(p, sizeof p, "/sys/class/gpio/gpio%d/direction", BUZZER_GPIO);
        FILE *f = fopen(p, "r");
        char n[8];
        snprintf(n, sizeof n, "%d", BUZZER_GPIO);
        if (f) fclose(f);
        else gpio_put("/sys/class/gpio/export", n);
        if (gpio_put(p, "out") < 0) {
            fprintf(stderr, "sigmastar: buzzer: GPIO %d cannot be an output\n", BUZZER_GPIO);
            return -1;
        }
        ready = 1;
    }
    snprintf(p, sizeof p, "/sys/class/gpio/gpio%d/value", BUZZER_GPIO);
    return gpio_put(p, on ? "1" : "0");
}

/* No alarm outputs vigil knows on this chip's boards: alarm_actions.out_gpios. */
int hal_alarm_outs(void) { return 0; }
int hal_alarm_out(int n, int on) { (void)n; (void)on; return -1; }

/* ---- the zero channel in hardware (hal_zero.h) --------------------------------------
 *
 * The i2m display reads nothing back (MI_DISP_GetScreenFrame answers an
 * error without looking: hal_display_grab, above), so the stream is the
 * zero channel's own picture (kvm.c: the decoders' pictures and the UI,
 * composed on the CPU) handed over through hal_zero_push and encoded by
 * MI_VENC's JPEG engine: each picture copied into an encoder input
 * buffer, as NV12 in full range (JFIF's), and the pictures read back by a
 * thread of its own.
 *
 * libmi_venc.so is opened when first wanted, not linked: an image without
 * it (or without open_mi_venc loaded) has the stream say why, and the rest
 * of vigild runs as before. The same engine makes single JPEGs on a
 * channel of its own (hal_zero_jpeg, below): the Console's pictures and
 * the snapshots, scaled first by vigild. */
#include <dlfcn.h>
#include <unistd.h>

#include "mi_venc.h"

#define ZV          0               /* the encoder channel: vigild has no other */
/* The pictures are the zero channel's composition of the UI's screen
 * (frontend.h's 1280x720): nothing larger to encode. */
#define ZV_MAX_W    1280
#define ZV_MAX_H    720
/* i2m's MI_VENC has the JPEG engine only: open_mi_venc's table of the
 * chips' encoders gives infinity2m no H.264 or H.265 device, and asked
 * for one on an SSR621Q it says "DevID not found" (H.265) or fails every
 * size (H.264). So the stream is MJPEG (RTSP's RTP/JPEG). The engine
 * takes widths in 8s and heights in 2s, from 16x16; 16 for both keeps
 * the NV12 input's planes aligned. */
#define ZV_ALIGN    16

static struct {
    void *lib;
    const char *why;                /* why it cannot open: "" it can */
    MI_S32 (*create)(MI_VENC_CHN, MI_VENC_ChnAttr_t *);
    MI_S32 (*destroy)(MI_VENC_CHN);
    MI_S32 (*start)(MI_VENC_CHN);
    MI_S32 (*stop)(MI_VENC_CHN);
    MI_S32 (*devid)(MI_VENC_CHN, MI_U32 *);
    MI_S32 (*query)(MI_VENC_CHN, MI_VENC_ChnStat_t *);
    MI_S32 (*get)(MI_VENC_CHN, MI_VENC_Stream_t *, MI_S32);
    MI_S32 (*release)(MI_VENC_CHN, MI_VENC_Stream_t *);
    MI_S32 (*getfd)(MI_VENC_CHN);
    MI_S32 (*closefd)(MI_VENC_CHN);
} g_vl;

static struct {
    int            on;
    atomic_int     quit;
    hal_zero_cfg_t cfg;
    hal_cap_cb     cb;
    void          *user;
    MI_SYS_ChnPort_t in;            /* the encoder's input port */
    pthread_t      th;
    uint8_t       *buf;
    size_t         cap;
    int            discont;
} g_zs;

static pthread_mutex_t g_zs_lock = PTHREAD_MUTEX_INITIALIZER;   /* push against stop */

static pthread_mutex_t g_vl_lock = PTHREAD_MUTEX_INITIALIZER;   /* the main thread and the Console's */

static int venc_open_(void);

/* An encoder's output room for one JPEG of w x h: the picture at a high
 * Q factor (noise) can pass w * h, and a small one needs its headers and
 * tables (about 600 bytes) whatever its size. */
static unsigned zj_buf(unsigned w, unsigned h)
{
    unsigned n = w * h * 3 / 2 + 16384;
    return n < 65536 ? 65536 : n;
}

static int venc_open(void)
{
    pthread_mutex_lock(&g_vl_lock);
    int rc = venc_open_();
    pthread_mutex_unlock(&g_vl_lock);
    return rc;
}

static int venc_open_(void)
{
    if (g_vl.lib) return 0;
    if (g_vl.why) return -1;
    void *h = dlopen("libmi_venc.so", RTLD_NOW | RTLD_GLOBAL);
    if (!h) {
        g_vl.why = "libmi_venc.so is not on this image (the SDK's video encoder library)";
        fprintf(stderr, "sigmastar: zero channel: %s: %s\n", g_vl.why, dlerror());
        return -1;
    }
#define SYM(f, n) (*(void **)&g_vl.f = dlsym(h, n))
    if (!SYM(create, "MI_VENC_CreateChn") || !SYM(destroy, "MI_VENC_DestroyChn") ||
        !SYM(start, "MI_VENC_StartRecvPic") || !SYM(stop, "MI_VENC_StopRecvPic") ||
        !SYM(devid, "MI_VENC_GetChnDevid") || !SYM(query, "MI_VENC_Query") || !SYM(get, "MI_VENC_GetStream") ||
        !SYM(release, "MI_VENC_ReleaseStream") || !SYM(getfd, "MI_VENC_GetFd") || !SYM(closefd, "MI_VENC_CloseFd")) {
#undef SYM
        dlclose(h);
        memset(&g_vl, 0, sizeof g_vl);
        g_vl.why = "libmi_venc.so lacks the calls the stream needs";
        return -1;
    }
    g_vl.lib = h;
    g_vl.why = "";
    return 0;
}

void hal_zero_caps(hal_zero_caps_t *c)
{
    memset(c, 0, sizeof *c);
    if (venc_open() < 0) {
        c->why = g_vl.why;
        return;
    }
    c->stream = 1;
    c->push = 1;
    c->max_w = ZV_MAX_W;
    c->max_h = ZV_MAX_H;
    c->align = ZV_ALIGN;
    c->codecs = 1u << VG_CODEC_MJPEG;
    c->jpeg = 1;                    /* single pictures on a channel of their own (ZJ) */
    c->why = "";
}

/* One picture: every pack of it, the JPEG file as the encoder writes it. */
static void zs_read_one(void)
{
    MI_VENC_ChnStat_t st;
    memset(&st, 0, sizeof st);
    if (g_vl.query(ZV, &st) != MI_SUCCESS || !st.u32CurPacks) return;
    MI_VENC_Stream_t s;
    memset(&s, 0, sizeof s);
    s.pstPack = calloc(st.u32CurPacks, sizeof *s.pstPack);
    if (!s.pstPack) return;
    s.u32PackCount = st.u32CurPacks;
    if (g_vl.get(ZV, &s, 0) != MI_SUCCESS) {
        free(s.pstPack);
        return;
    }
    size_t len = 0;
    int whole = 1;
    uint64_t pts = s.u32PackCount ? s.pstPack[0].u64PTS : 0;   /* the picture's, set at the push */
    for (MI_U32 i = 0; i < s.u32PackCount; ++i) {
        const MI_VENC_Pack_t *p = &s.pstPack[i];
        if (p->u32Len <= p->u32Offset) continue;
        size_t n = p->u32Len - p->u32Offset;
        if (len + n > g_zs.cap) {
            size_t c = g_zs.cap ? g_zs.cap : 256 << 10;
            while (c < len + n) c *= 2;
            uint8_t *b = c <= (8u << 20) ? realloc(g_zs.buf, c) : NULL;
            if (!b) {
                whole = 0;
                break;
            }
            g_zs.buf = b;
            g_zs.cap = c;
        }
        memcpy(g_zs.buf + len, p->pu8Addr + p->u32Offset, n);
        len += n;
    }
    g_vl.release(ZV, &s);
    free(s.pstPack);
    if (!whole) {
        g_zs.discont = 1;
        return;
    }
    if (len) {
        if (!pts) {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            pts = (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
        }
        vg_au_t au = { .codec = VG_CODEC_MJPEG, .data = g_zs.buf, .len = len, .pts_us = pts,
                       .key = 1, .discont = g_zs.discont };
        g_zs.discont = 0;
        g_zs.cb(g_zs.user, &au);
    }
}

static void *zs_reader(void *arg)
{
    vg_thread_name("zero-stream");
    (void)arg;
    int fd = g_vl.getfd(ZV);
    while (!atomic_load(&g_zs.quit)) {
        if (fd >= 0) {
            struct pollfd pf = { .fd = fd, .events = POLLIN };
            if (poll(&pf, 1, 100) <= 0) continue;
        } else {
            usleep(10000);
        }
        zs_read_one();
    }
    if (fd >= 0) g_vl.closefd(ZV);
    return NULL;
}

int hal_zero_start(const hal_zero_cfg_t *cfg, hal_cap_cb cb, void *user, char *why, size_t cap)
{
    if (venc_open() < 0) {
        snprintf(why, cap, "%s", g_vl.why);
        return -1;
    }
    if (g_zs.on) hal_zero_stop();
    if (!cfg->w || !cfg->h || cfg->w > ZV_MAX_W || cfg->h > ZV_MAX_H || cfg->w % ZV_ALIGN || cfg->h % ZV_ALIGN) {
        snprintf(why, cap, "%ux%u: at most %ux%u, each a multiple of %u", cfg->w, cfg->h, ZV_MAX_W, ZV_MAX_H,
                 ZV_ALIGN);
        return -1;
    }
    if (cfg->codec != VG_CODEC_MJPEG) {
        snprintf(why, cap, "this chip's encoder makes JPEG only (no H.264 or H.265)");
        return -1;
    }
    unsigned fps = cfg->fps ? cfg->fps : 10, kbps = cfg->kbps ? cfg->kbps : 1024;
    MI_VENC_ChnAttr_t a;
    memset(&a, 0, sizeof a);
    a.stVeAttr.eType = E_MI_VENC_MODTYPE_JPEGE;
    a.stVeAttr.stAttrJpeg = (MI_VENC_AttrJpeg_t){ .u32MaxPicWidth = cfg->w, .u32MaxPicHeight = cfg->h,
                                                  .u32BufSize = zj_buf(cfg->w, cfg->h), .bByFrame = TRUE,
                                                  .u32PicWidth = cfg->w, .u32PicHeight = cfg->h,
                                                  .bSupportDCF = FALSE, .u32RestartMakerPerRowCnt = 0 };
    a.stRcAttr.eRcMode = E_MI_VENC_RC_MODE_MJPEGCBR;
    a.stRcAttr.stAttrMjpegCbr = (MI_VENC_AttrMjpegCbr_t){ .u32BitRate = kbps * 1024, .u32SrcFrmRateNum = fps,
                                                          .u32SrcFrmRateDen = 1 };
    MI_S32 rc = g_vl.create(ZV, &a);
    if (rc != MI_SUCCESS) {
        snprintf(why, cap, "MI_VENC_CreateChn %ux%u: 0x%x (the kernel's log says why)", cfg->w, cfg->h, (unsigned)rc);
        return -1;
    }
    MI_U32 dev = 0;
    if ((rc = g_vl.devid(ZV, &dev)) != MI_SUCCESS || (rc = g_vl.start(ZV)) != MI_SUCCESS) {
        snprintf(why, cap, "MI_VENC: 0x%x", (unsigned)rc);
        g_vl.destroy(ZV);
        return -1;
    }
    g_zs.cfg = *cfg;
    g_zs.cfg.fps = fps;
    g_zs.cfg.kbps = kbps;
    g_zs.cb = cb;
    g_zs.user = user;
    g_zs.in = (MI_SYS_ChnPort_t){ E_MI_MODULE_ID_VENC, dev, ZV, 0 };
    atomic_store(&g_zs.quit, 0);
    g_zs.discont = 0;
    if (pthread_create(&g_zs.th, NULL, zs_reader, NULL) != 0) {
        g_vl.stop(ZV);
        g_vl.destroy(ZV);
        snprintf(why, cap, "no thread");
        return -1;
    }
    pthread_mutex_lock(&g_zs_lock);
    g_zs.on = 1;
    pthread_mutex_unlock(&g_zs_lock);
    fprintf(stderr, "sigmastar: zero channel: MI_VENC MJPEG %ux%u %u fps %u kbit/s (device %u)\n",
            cfg->w, cfg->h, fps, kbps, (unsigned)dev);
    return 0;
}

void hal_zero_stop(void)
{
    pthread_mutex_lock(&g_zs_lock);
    int on = g_zs.on;
    g_zs.on = 0;
    pthread_mutex_unlock(&g_zs_lock);
    if (!on) return;
    atomic_store(&g_zs.quit, 1);
    pthread_join(g_zs.th, NULL);
    g_vl.stop(ZV);
    g_vl.destroy(ZV);
    free(g_zs.buf);
    g_zs.buf = NULL;
    g_zs.cap = 0;
}

int hal_zero_push(const hal_pic_t *pic)
{
    pthread_mutex_lock(&g_zs_lock);
    if (!g_zs.on || pic->w != g_zs.cfg.w || pic->h != g_zs.cfg.h) {
        pthread_mutex_unlock(&g_zs_lock);
        return -1;
    }
    MI_SYS_BufConf_t bc;
    memset(&bc, 0, sizeof bc);
    bc.eBufType = E_MI_SYS_BUFDATA_FRAME;
    MI_SYS_GetCurPts(&bc.u64TargetPts);
    bc.stFrameCfg.u16Width = (MI_U16)pic->w;
    bc.stFrameCfg.u16Height = (MI_U16)pic->h;
    bc.stFrameCfg.eFrameScanMode = E_MI_SYS_FRAME_SCAN_MODE_PROGRESSIVE;
    bc.stFrameCfg.eFormat = E_MI_SYS_PIXEL_FRAME_YUV_SEMIPLANAR_420;
    MI_SYS_BufInfo_t bi;
    MI_SYS_BUF_HANDLE hb;
    memset(&bi, 0, sizeof bi);
    /* Not waiting: a busy encoder loses this picture, never holds the
     * composing up. */
    if (MI_SYS_ChnInputPortGetBuf(&g_zs.in, &bc, &bi, &hb, 0) != MI_SUCCESS) {
        pthread_mutex_unlock(&g_zs_lock);
        return -1;
    }
    MI_SYS_FrameData_t *f = &bi.stFrameData;
    unsigned char *dy = f->pVirAddr[0], *duv = f->pVirAddr[1];
    MI_U32 sy = f->u32Stride[0], suv = f->u32Stride[1] ? f->u32Stride[1] : sy;
    for (unsigned r = 0; r < pic->h; ++r) {
        const unsigned char *s = pic->y + (size_t)r * pic->ys;
        unsigned char *d = dy + (size_t)r * sy;
        memcpy(d, s, pic->w);           /* full range, as JPEG (JFIF) has it */
    }
    for (unsigned r = 0; r < pic->h / 2; ++r) {
        const unsigned char *su = pic->u + (size_t)r * pic->cs, *sv = pic->v + (size_t)r * pic->cs;
        unsigned char *d = duv + (size_t)r * suv;
        for (unsigned x = 0; x < pic->w / 2; ++x) {
            d[2 * x] = su[x];
            d[2 * x + 1] = sv[x];
        }
    }
    MI_SYS_FlushInvCache(dy, sy * pic->h);
    MI_SYS_FlushInvCache(duv, suv * (pic->h / 2));
    MI_S32 rc = MI_SYS_ChnInputPortPutBuf(hb, &bi, FALSE);
    pthread_mutex_unlock(&g_zs_lock);
    return rc == MI_SUCCESS ? 0 : -1;
}

/* ---- single JPEGs (hal_zero_jpeg): the Console's pictures, the snapshots ----
 *
 * A second VENC channel on the same JPEG engine as the stream, set up for
 * one size and quality (fixed Q factor) and kept until another is asked
 * for or hw_jpeg.c gives it back: a picture in, its JPEG read at once. */

#define ZJ          1               /* the stills' channel; the stream's is ZV */
/* What the JPEG engine takes (open_mhal's JPE: widths in 8s, heights in
 * 2s, 16x16 up to 2688 wide and 7225344 pixels). */
#define ZJ_MAX_W    2688
#define ZJ_MAX_PIX  7225344u

static struct {
    int              on;
    unsigned         w, h;
    int              q;
    MI_SYS_ChnPort_t in;
    int              fd;
} g_zj = { .fd = -1 };

static void zj_close(void)
{
    if (!g_zj.on) return;
    if (g_zj.fd >= 0) g_vl.closefd(ZJ);
    g_vl.stop(ZJ);
    g_vl.destroy(ZJ);
    g_zj.on = 0;
    g_zj.fd = -1;
}

static int zj_open(unsigned w, unsigned h, int q)
{
    zj_close();
    MI_VENC_ChnAttr_t a;
    memset(&a, 0, sizeof a);
    a.stVeAttr.eType = E_MI_VENC_MODTYPE_JPEGE;
    a.stVeAttr.stAttrJpeg = (MI_VENC_AttrJpeg_t){ .u32MaxPicWidth = w, .u32MaxPicHeight = h, .u32BufSize = zj_buf(w, h),
                                                  .bByFrame = TRUE, .u32PicWidth = w, .u32PicHeight = h };
    a.stRcAttr.eRcMode = E_MI_VENC_RC_MODE_MJPEGFIXQP;
    a.stRcAttr.stAttrMjpegFixQp = (MI_VENC_AttrMjpegFixQp_t){ .u32SrcFrmRateNum = 30, .u32SrcFrmRateDen = 1,
                                                              .u32Qfactor = (MI_U32)q };
    MI_S32 rc = g_vl.create(ZJ, &a);
    MI_U32 dev = 0;
    if (rc == MI_SUCCESS && ((rc = g_vl.devid(ZJ, &dev)) != MI_SUCCESS || (rc = g_vl.start(ZJ)) != MI_SUCCESS))
        g_vl.destroy(ZJ);
    if (rc != MI_SUCCESS) {
        fprintf(stderr, "sigmastar: JPEG %ux%u: MI_VENC 0x%x\n", w, h, (unsigned)rc);
        return -1;
    }
    g_zj = (typeof(g_zj)){ 1, w, h, q, { E_MI_MODULE_ID_VENC, dev, ZJ, 0 }, g_vl.getfd(ZJ) };
    return 0;
}

int hal_zero_jpeg(const unsigned char *y, const unsigned char *u, const unsigned char *v, unsigned w, unsigned h,
                  unsigned ys, unsigned cs, int quality, unsigned char **out, size_t *len)
{
    *out = NULL;
    *len = 0;
    if (venc_open() < 0) return -1;
    if (w < 16 || h < 16 || (w & 7) || (h & 1) || w > ZJ_MAX_W || w * h > ZJ_MAX_PIX) return -2;
    int q = quality < 1 ? 1 : quality > 99 ? 99 : quality;
    if ((!g_zj.on || g_zj.w != w || g_zj.h != h || g_zj.q != q) && zj_open(w, h, q) < 0) return -1;
    MI_SYS_BufConf_t bc;
    memset(&bc, 0, sizeof bc);
    bc.eBufType = E_MI_SYS_BUFDATA_FRAME;
    MI_SYS_GetCurPts(&bc.u64TargetPts);
    bc.stFrameCfg.u16Width = (MI_U16)w;
    bc.stFrameCfg.u16Height = (MI_U16)h;
    bc.stFrameCfg.eFrameScanMode = E_MI_SYS_FRAME_SCAN_MODE_PROGRESSIVE;
    bc.stFrameCfg.eFormat = E_MI_SYS_PIXEL_FRAME_YUV_SEMIPLANAR_420;
    MI_SYS_BufInfo_t bi;
    MI_SYS_BUF_HANDLE hb;
    memset(&bi, 0, sizeof bi);
    if (MI_SYS_ChnInputPortGetBuf(&g_zj.in, &bc, &bi, &hb, 1000) != MI_SUCCESS) return -2;
    MI_SYS_FrameData_t *f = &bi.stFrameData;
    unsigned char *dy = f->pVirAddr[0], *duv = f->pVirAddr[1];
    MI_U32 sy = f->u32Stride[0], suv = f->u32Stride[1] ? f->u32Stride[1] : sy;
    for (unsigned r = 0; r < h; ++r) memcpy(dy + (size_t)r * sy, y + (size_t)r * ys, w);
    for (unsigned r = 0; r < h / 2; ++r) {
        const unsigned char *su = u + (size_t)r * cs, *sv = v + (size_t)r * cs;
        unsigned char *d = duv + (size_t)r * suv;
        for (unsigned x = 0; x < w / 2; ++x) {
            d[2 * x] = su[x];
            d[2 * x + 1] = sv[x];
        }
    }
    MI_SYS_FlushInvCache(dy, sy * h);
    MI_SYS_FlushInvCache(duv, suv * (h / 2));
    if (MI_SYS_ChnInputPortPutBuf(hb, &bi, FALSE) != MI_SUCCESS) return -2;
    /* The picture back: one second is many times what the engine takes.
     * Not back, or not readable: the channel goes, so a late picture is
     * never the next request's. */
    if (g_zj.fd >= 0) {
        struct pollfd pf = { .fd = g_zj.fd, .events = POLLIN };
        if (poll(&pf, 1, 1000) <= 0) {
            zj_close();
            return -2;
        }
    }
    MI_VENC_ChnStat_t st;
    memset(&st, 0, sizeof st);
    if (g_vl.query(ZJ, &st) != MI_SUCCESS || !st.u32CurPacks) {
        zj_close();
        return -2;
    }
    MI_VENC_Stream_t sm;
    memset(&sm, 0, sizeof sm);
    sm.pstPack = calloc(st.u32CurPacks, sizeof *sm.pstPack);
    if (!sm.pstPack) {
        zj_close();
        return -2;
    }
    sm.u32PackCount = st.u32CurPacks;
    if (g_vl.get(ZJ, &sm, 1000) != MI_SUCCESS) {
        free(sm.pstPack);
        zj_close();
        return -2;
    }
    size_t n = 0;
    for (MI_U32 i = 0; i < sm.u32PackCount; ++i)
        if (sm.pstPack[i].u32Len > sm.pstPack[i].u32Offset) n += sm.pstPack[i].u32Len - sm.pstPack[i].u32Offset;
    unsigned char *b = n ? malloc(n) : NULL;
    if (b) {
        size_t o = 0;
        for (MI_U32 i = 0; i < sm.u32PackCount; ++i) {
            const MI_VENC_Pack_t *pk = &sm.pstPack[i];
            if (pk->u32Len <= pk->u32Offset) continue;
            memcpy(b + o, pk->pu8Addr + pk->u32Offset, pk->u32Len - pk->u32Offset);
            o += pk->u32Len - pk->u32Offset;
        }
    }
    g_vl.release(ZJ, &sm);
    free(sm.pstPack);
    if (!b) return -2;
    *out = b;
    *len = n;
    return 0;
}

void hal_zero_jpeg_release(void) { zj_close(); }

/* No TV (CVBS) output driven here (hal_caps()->tv_out 0). */
int hal_display_set_tv(int standard, unsigned margin_pct)
{
    (void)standard, (void)margin_pct;
    return -1;
}

void hal_display_set_ui_depth(int bits) { (void)bits; }
