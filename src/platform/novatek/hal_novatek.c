/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hal_novatek.c — Novatek NVR/DVR SoCs (NA51068: NT98321/NT98323; NA51103:
 * NT98331/NT98332) through HDAL: network cameras decoded into HDMI tiles.
 *
 * Per channel ch, bound in the kernel once set up:
 *
 *   videodec IN(0,ch) -> videoproc IN(ch,0) OUT(ch,0) -> videoout IN(0,ch)
 *
 * the decoder fed the camera's access units (hd_videodec_send_list), the
 * scaler writing the picture into the tile's rectangle of the video plane
 * (plane 0, YUV 4:2:0), the display showing that window. The UI is the
 * GUI plane above it (plane 1, /dev/fb1, ARGB8888 or ARGB1555 by
 * display.ui_format, hal_display_set_ui_depth; hal_ui_nvtfb.c).
 *
 * HDAL itself: the open libhdal (OpenIPC/opennovatek, libraries/hdal),
 * built for the board's family, or the NT9832x SDK's on NA51068; the same
 * API. What it does not hide differs by NVT_NA51068. What a
 * board's "module_init" does first is done here (hdal_setup): the memory
 * pools laid out in the HDAL memory the kernel was given (the nvtmem
 * driver's NVTMEM_GET_DTS_HDAL_BASE; the kernel refuses a pool at 0), then
 * the display's planes, which can be set up once only, before the first
 * window exists.
 *
 * The scaler also crops (HD_VIDEOPROC_PARAM_IN_CROP): the middle of the
 * picture in fill, the zoomed part under a digital zoom (aspect_crop,
 * aspect_zoom, as on HiSilicon). Margins put the UI and the tiles in the
 * output's inner rectangle: the UI plane by the display's own scaler
 * (HD_VIDEOOUT_PARAM_FB_DIM), the windows by placing them there. The zero
 * channel's pictures and snapshots read each tile's window back from the
 * display's frames (the video plane); its stream is the display written
 * back and encoded (hd_videoenc); the output's colour is the display
 * driver's own files (HDAL has no parameter for it).
 *
 * An analog input of a DVR (NA51068's VCAP, nvt_cap.c) shown in channel
 * ch is the same line with the capture in the decoder's place:
 *
 *   videocap OUT(in,0) -> videoproc IN(ch,0) OUT(ch,0) -> videoout IN(0,ch)
 *
 * placed, cropped and blacked out as a decoded channel is.
 *
 * A camera's sound plays on the board's playback devices: HDMI and the
 * line out (nvt_audio.c). */
#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/fb.h>

#include "hdal.h"

#include "aspect.h"
#include "channel.h"
#include "nvr_budget.h"
#include "overscan.h"
#include "hal.h"
#include "hal_analog.h"
#include "hal_audio.h"
#include "hal_capture.h"
#include "hal_decoder.h"
#include "hal_display.h"
#include "hal_zero.h"
#include "afe_host.h"
#include "nvt_cap.h"
#include "nvt_gs.h"
#include "nvt_hal.h"
#include "vg_thread.h"

/* The channels vigil shows at once, each with a decoder path and a display
 * input: as many as the recorder has (CHANNEL_MAX), or fewer where the
 * family's display inputs (32 on NA51068, 128 on NA51103) or decoder
 * paths (64) end first. NA51103: all of them; NA51068: 32. The decoder
 * paths past these are the recorder's own detection's (nvt_detect.c). */
#define NVT_MIN(a, b) ((a) < (b) ? (a) : (b))
#define NVT_CH_MAX   NVT_MIN(CHANNEL_MAX, NVT_MIN(HD_VIDEOOUT_MAX_IN, HD_VIDEODEC_MAX_IN))
_Static_assert(NVT_CH_MAX <= HD_VIDEOOUT_MAX_IN, "more channels than the display has inputs");
_Static_assert(NVT_CH_MAX <= HD_VIDEODEC_MAX_IN, "more channels than the decoder has paths");
/* Built for NA51068: its headers (the open libhdal's for CHIPARCH na51068,
 * and the NT9832x SDK's) have 32 display inputs, NA51103's 128. What
 * differs underneath that HDAL does not hide is chosen by it: the nvtmem
 * driver's layout, the JPEG encoder's input. */
#define NVT_NA51068 (HD_VIDEOOUT_MAX_IN == 32)
/* The decoder's own limit, not 1080p: NA51103 decodes 12 MP cameras
 * (4000x3000) and 4K ones. What a stream takes is sized from its own
 * SPS (dec_make's max_mem); one the media memory cannot hold is refused
 * there, with the HDAL's error logged. */
#define DEC_MAX_W    4096
#define DEC_MAX_H    4096
/* ... and the decoder driver's, which the board's loader sets: h26xdec's
 * h26xd_max_width / h26xd_max_height (the open module's and the vendor's
 * of NA51068), 2560x1440 on an AHB8008R-LME-NVT. A larger picture is
 * refused by the driver picture by picture ("does not fit", in the
 * kernel's log) after the decoder was made without an error: the tile
 * stayed black. */
static const char *const k_dec_params[] = { "/sys/module/open_h26xdec/parameters/",
                                            "/sys/module/h26xdec/parameters/" };
#define SEND_MS      200            /* hd_videodec_send_list's wait for room */
/* A window's old place painted black again this long after it left it,
 * pass after pass: a picture already on its way came out at the old
 * rectangle in qemu-bench a picture or two later, and on an NT98332 a
 * camera back from full screen (a 2592x1944 main stream draining) put one
 * more full-screen picture into one of the display's 13 frames after
 * 200 ms; that frame then flashed through the empty tiles' holes once a
 * round of the 13 until the next layout change. */
static const unsigned k_stale_ms[] = { 200, 500, 1000, 2000 };
#define STALE_PASSES (sizeof k_stale_ms / sizeof k_stale_ms[0])
#define STALE_NONE   LLONG_MAX
static long long g_stale_next = STALE_NONE;     /* g_lock: the first channel's pass due, ms */

typedef struct {
    int           open;             /* the three paths opened and bound */
    vg_codec_t    codec;
    unsigned      w, h;             /* the stream's size, or the input's picture */
    /* 1 + the analog input whose live view the line is (dec is then its
     * videocap path: videocap -> videoproc -> videoout); 0: a decoder's */
    int           cap;
    /* 1 + the analog input a decoder (playback) displaced from this
     * channel: its live view comes back when the decoder closes */
    int           parked;
    HD_PATH_ID    dec, proc, out;
    vg_rect_t     tile;             /* screen coordinates; w 0: none */
    unsigned      ar_w, ar_h;       /* the picture's aspect (hal_display_set_aspect) */
    vg_aspect_t   how;
    HD_URECT      shown;            /* the window shown now; w 0: none */
    vg_rect_t     zoom;             /* hal_display_set_zoom's; w 0: none */
    int           pulls;            /* display frames being read through its line */
    HD_URECT      left;             /* the window it left since its paths last started; w 0: none */
    int           restart;          /* its new window waits for tiles_flush (place's later) */
    HD_URECT      stale;            /* the window it left, painted black again ... */
    long long     stale_ms;         /* ... k_stale_ms after this */
    unsigned      stale_n;          /* the passes done */
    /* hal_dec_catch_up: the window not shown. A decoder is opened so, its
     * window shown with its first live picture or, given the past first,
     * once that is through: shown at once and hidden again would let some
     * of it be seen, and each change is an apply of the display's graph. */
    int           hide;
    int           past;             /* the pictures of the past are being sent */
    unsigned      past_n;           /* ... so many of them */
    long long     past_ms;          /* ... since */
    long long     show_ms;          /* the window shown then; 0: not waiting for that */
} chan_t;

int nvt_display_paths(void) { return NVT_CH_MAX; }

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
/* A channel's own: held while its access unit waits for room in its
 * decoder (up to SEND_MS) without g_lock, so a full queue holds back no
 * other camera and no display work; its open, reset and close take it
 * first (then g_lock), so its paths do not go while it sends. */
static pthread_mutex_t g_send[NVT_CH_MAX];
static pthread_once_t  g_send_once = PTHREAD_ONCE_INIT;

static void send_locks_init(void)
{
    for (int i = 0; i < NVT_CH_MAX; ++i) pthread_mutex_init(&g_send[i], NULL);
}

static void send_lock(int ch)
{
    pthread_once(&g_send_once, send_locks_init);
    pthread_mutex_lock(&g_send[ch]);
}

static void send_unlock(int ch) { pthread_mutex_unlock(&g_send[ch]); }
/* A channel's paths stay open while a frame is read through its line:
 * dec_teardown waits for pulls to reach 0 (g_lock let go meanwhile). */
static pthread_cond_t  g_pulled = PTHREAD_COND_INITIALIZER;
/* One frame read at a time (the zero channel's and snapshots'); taken
 * before g_lock, never under it. */
static pthread_mutex_t g_pull_lock = PTHREAD_MUTEX_INITIALIZER;
/* The UI plane's place on the screen for the cursor (nvt_ui_point), under
 * a lock of its own: g_lock is held through a decoder's set-up, and a
 * pointer move must not wait for one. */
static pthread_mutex_t g_map_lock = PTHREAD_MUTEX_INITIALIZER;
static vg_rect_t       g_map_inner;
static unsigned        g_map_w, g_map_h;
static chan_t          g_ch[NVT_CH_MAX];
static int             g_up;
static unsigned        g_pw, g_ph;  /* the planes' size: the desktop the screen shows */
static unsigned        g_uw, g_uh;  /* the UI's size: the tiles' and the pointer's coordinates */
static vg_mode_t       g_mode;
static HD_VIDEO_PXLFMT g_plane_fmt = HD_VIDEO_PXLFMT_YUV420;
/* The display's frames: every frame-sized slot of the DISP0_IN pool, the
 * first at its start (the plane hal_init gives the display). vpd turns
 * through several of them (six in qemu-bench at 720p), the scaler writing
 * each window into each; the open libhdal paints them all black before
 * the first window. The pool is mapped uncached once, for painting black
 * where a window was (under the UI's transparent holes it would show what
 * was there) and for reading the windows back (the zero channel,
 * snapshots). */
static uint8_t        *g_disp;
static uintptr_t         g_disp_pa;
static size_t          g_disp_len;
static size_t          g_frame;                /* a frame's bytes: Y, then the chroma (CrCb) */
static unsigned        g_nframes;
static unsigned        g_stride, g_luma_h;     /* Y rows, the chroma rows after them */
static vg_margins_t    g_margins;              /* hal_display_set_margins */
static int             g_margins_set;          /* the GUI plane scaled for g_margins */
static vg_rect_t       g_inner;                /* the plane's part the screen shows in (w 0: all) */
static int             g_no_lend;              /* the display lends no frame: the plane read as it is */

static hal_caps_t g_caps = {     /* .picture: the colour files, once looked for */
    .name = "novatek",
    .display = 1,
    .decoder = 1,
    .dec_max_w = DEC_MAX_W,
    .dec_max_h = DEC_MAX_H,
    .max_channels = NVT_CH_MAX,
    .dec_shown_only = 1,
    .dec_still = 1,                 /* a decoder path and user blocks for one keyframe (nvt_still) */
    .video_grab = 1,                /* the display's video frames read (hal_display_grab) */
    .zoom = 1,                      /* the scaler's input crop */
    .margins = 1,                   /* the UI plane scaled, the windows placed, in the inner rectangle */
};

/* The Mode's budgets where the board has analog inputs (nvt_cap.c finds
 * its decoder chips from the board table); none on an NVR, whose Mode is
 * then chmode's NVR of max_channels. The memory is not counted yet: the
 * HDAL memory is the device tree's, not a split vigil sets, and its pools
 * are laid out from it (pools_init). */
static hal_mode_budget_t g_budget;
static pthread_once_t    g_caps_once = PTHREAD_ONCE_INIT;
/* The mode in force (hal_mode_set); analog 0 before one is told. */
static hal_run_mode_t    g_run;
/* Per analog input, under g_lock: started (hal_cap_start) and its channel. */
static struct {
    int on;
    int ch;
    long long failed_ms;    /* its live view's last failure (cap_make), 0: none */
} g_in[NVT_CAP_IN_MAX];
/* Input in's camera changed (cap_resized, from afe_host's signal thread,
 * which g_lock must not be taken under): its next start is tried at once. */
static int g_in_changed[NVT_CAP_IN_MAX];
static int      g_cap_up;   /* nvt_cap_up done, under g_lock */
static unsigned g_cap_w, g_cap_h, g_cap_fps;

static uint64_t mode_kb(const hal_run_mode_t *m);
static int mem_sizes(unsigned *dram_mb, unsigned *hdal_mb);
static unsigned param_read(const char *dir, const char *name);
static int gs_keep_frame(void);

static void caps_init(void)
{
    /* the camera's sound: where the audio driver's device is there */
    g_caps.audio_out = nvt_audio_available();
    nvt_cap_budget(&g_budget);
    if (!g_budget.analog_inputs) return;
    /* A Mode whose pools do not fit the HDAL memory beside the decoders'
     * is not offered (nor started from a file: the default instead of a
     * vigild that cannot lay its pools out): what is not HDAL's is
     * Linux's, the least it keeps. */
    unsigned dram, hdal;
    if (mem_sizes(&dram, &hdal) == 0) {
        g_budget.mmz_kb = mode_kb;
        g_budget.mem_mb = dram;
        g_budget.os_min_mb = dram - hdal;
    }
    g_budget.ip_max = NVT_CH_MAX;
    g_budget.channels_max = NVT_CH_MAX;
    /* A hybrid row's measured limits (an NT98321: the decoder driver's 20
     * sessions, detection's among them; the scaler's ~450 Mpx/s of input,
     * every tile at the display's tick); analog-only and IP-only rows keep
     * their channels whatever these say. */
    if (NVT_NA51068) {
        g_budget.hy_slots = 20;
        for (size_t i = 0; i < sizeof k_dec_params / sizeof k_dec_params[0]; ++i) {
            unsigned s = param_read(k_dec_params[i], "max_total_cam_ch");
            if (s) {
                g_budget.hy_slots = (int)s;
                break;
            }
        }
        g_budget.hy_scl_px_s = 450000000ull;
    }
    g_caps.mode = &g_budget;
    g_caps.capture = g_budget.analog_inputs;
}

const hal_caps_t *hal_caps(void)
{
    pthread_once(&g_caps_once, caps_init);
    return &g_caps;
}

/* ---- the output modes HDAL offers here --------------------------------------------- */

typedef struct {
    unsigned                w, h, hz;
    HD_VIDEOOUT_HDMI_ID     hdmi;
    HD_VIDEOOUT_INPUT_DIM   dim;
} nvt_mode_t;

/* HDAL's HDMI modes of LCD310 that DVR monitors take, as the vendor's HDAL
 * lists them (HD_VIDEOOUT_HDMI_ID: CEA-861 VICs 16, 31, 34, 33, 4, 19; the
 * VESA ones 256 up) and the open libhdal and flcd300 drive them on NA51068
 * and NA51103 (lcd310_logic.h's timings: 1080p50 is VIC 31 at 148.5 MHz).
 * The first of a size is the one hal_init takes for it without a refresh. */
static const nvt_mode_t k_modes[] = {
    { 1920, 1080, 60, HD_VIDEOOUT_HDMI_1920X1080P60, HD_VIDEOOUT_IN_1920x1080 },
    { 1920, 1080, 50, HD_VIDEOOUT_HDMI_1920X1080P50, HD_VIDEOOUT_IN_1920x1080 },
    { 1920, 1080, 30, HD_VIDEOOUT_HDMI_1920X1080P30, HD_VIDEOOUT_IN_1920x1080 },
    { 1920, 1080, 25, HD_VIDEOOUT_HDMI_1920X1080P25, HD_VIDEOOUT_IN_1920x1080 },
    { 1280, 720, 60, HD_VIDEOOUT_HDMI_1280X720P60, HD_VIDEOOUT_IN_1280x720 },
    { 1280, 720, 50, HD_VIDEOOUT_HDMI_1280X720P50, HD_VIDEOOUT_IN_1280x720 },
    { 1024, 768, 60, HD_VIDEOOUT_HDMI_1024X768P60, HD_VIDEOOUT_IN_1024x768 },
    { 1280, 1024, 60, HD_VIDEOOUT_HDMI_1280X1024P60, HD_VIDEOOUT_IN_1280x1024 },
    { 1440, 900, 60, HD_VIDEOOUT_HDMI_1440X900P60, HD_VIDEOOUT_IN_1440x900 },
};
#define N_MODES (int)(sizeof k_modes / sizeof k_modes[0])

/* The mode of that size and refresh (hz 0: the size's first), or -1 */
static int mode_of(unsigned w, unsigned h, unsigned hz)
{
    for (int i = 0; i < N_MODES; ++i)
        if (k_modes[i].w == w && k_modes[i].h == h && (!hz || k_modes[i].hz == hz)) return i;
    return -1;
}

/* The mode of HDAL's HDMI id, or -1 */
static int mode_of_hdmi(unsigned hdmi)
{
    for (int i = 0; i < N_MODES; ++i)
        if ((unsigned)k_modes[i].hdmi == hdmi) return i;
    return -1;
}

/* ---- "module_init": the pools and the display --------------------------------------- */

/* The HDAL memory of each DDR (the device tree's hdal-memory), as the
 * nvtmem driver reports it. NA51103's answer: ddr_id[8], base[8], size[8],
 * the fields pointer- and long-sized (96 bytes on AArch32, 192 on
 * AArch64). NA51068's: base[8], size[8] of 32 bits each (64 bytes;
 * opennovatek's drivers/na51068/include/comm/nvtmem_if.h). The size is in
 * the command, so each kernel refuses the other's with ENOTTY (an
 * NT98321 board: "nvtmem: unknown cmd 0x80604d08"). */
struct nvtmem_hdal_base {
    uintptr_t     ddr_id[8];
    uintptr_t     base[8];
    unsigned long size[8];
};
#define NVTMEM_GET_DTS_HDAL_BASE _IOR('M', 8, struct nvtmem_hdal_base)

struct nvtmem_hdal_base68 {
    uint32_t base[8];
    uint32_t size[8];
};
#define NVTMEM_GET_DTS_HDAL_BASE68 _IOR('M', 8, struct nvtmem_hdal_base68)
_Static_assert(sizeof(struct nvtmem_hdal_base68) == 64, "NA51068's nvtmem_hdal_base");

static int hdal_base103(int fd, uintptr_t *base, unsigned long long *size)
{
    struct nvtmem_hdal_base hb;
    memset(&hb, 0, sizeof hb);
    if (ioctl(fd, NVTMEM_GET_DTS_HDAL_BASE, &hb) < 0) return -1;
    *base = hb.base[0];
    *size = hb.size[0];
    return 0;
}

static int hdal_base68(int fd, uintptr_t *base, unsigned long long *size)
{
    struct nvtmem_hdal_base68 hb;
    memset(&hb, 0, sizeof hb);
    if (ioctl(fd, NVTMEM_GET_DTS_HDAL_BASE68, &hb) < 0) return -1;
    *base = hb.base[0];
    *size = hb.size[0];
    return 0;
}

/* DDR 0's HDAL memory: the layout of the chip built for first, the other
 * one after it (a library and kernel of different families). The kernel
 * logs every command it does not know, so the first guess is the one that
 * should answer. */
static int hdal_base(int fd, uintptr_t *base, unsigned long long *size)
{
    typedef int (*hdal_base_fn)(int, uintptr_t *, unsigned long long *);
#if NVT_NA51068
    hdal_base_fn first = hdal_base68, second = hdal_base103;
#else
    hdal_base_fn first = hdal_base103, second = hdal_base68;
#endif
    if (first(fd, base, size) == 0) return 0;
    int err = errno;
    if (second(fd, base, size) == 0) return 0;
    /* The first layout's error is the one to report, unless the kernel did
     * not know that command at all (then the second's says more). */
    if (err != ENOTTY) errno = err;
    return -1;
}

/* One block per pool, the units carving their buffers out of it: the
 * proportions of a 4-window 1080p playback (the open libhdal's
 * hdal-play), scaled to the HDAL memory there is. KiB. */
#define ENC_REF_720P_KB 12800u
static const struct {
    HD_COMMON_MEM_POOL_TYPE type;
    unsigned                kb;
} k_pools[] = {
    { HD_COMMON_MEM_COMMON_POOL, 6120 },
    { HD_COMMON_MEM_DISP_DEC_IN_POOL, 8164 },
    { HD_COMMON_MEM_DISP_DEC_OUT_POOL, 51008 },
#if !NVT_NA51068                            /* the decoders' reduced copies: none there (dec_make) */
    { HD_COMMON_MEM_DISP_DEC_OUT_RATIO_POOL, 12240 },
#endif
    { HD_COMMON_MEM_DEC_TILE_POOL, 3312 },
    { HD_COMMON_MEM_DISP0_IN_POOL, 40960 },
    { HD_COMMON_MEM_DISP0_FB_POOL, 8160 },     /* the GUI plane: 1920x1088 at 32 bits (pool_bytes: g_ui_bpp) */
    { HD_COMMON_MEM_OSG_POOL, 4096 },
    { HD_COMMON_MEM_ENC_REF_POOL, ENC_REF_720P_KB },  /* the zero channel's encoder: 1280x720 (ENC_REF_1080P_KB when it fits) */
    { HD_COMMON_MEM_USER_BLK, 32768 },
};
#define N_POOLS (int)(sizeof k_pools / sizeof k_pools[0])

/* The zero channel's encoder at up to 1920x1080 needs 16000 KiB more
 * reference pool than at 1280x720. Taken only from HDAL memory left over:
 * a board whose memory held the 720p layout still starts, and its decoder
 * pools are not made smaller for a stream that may never run. */
#define ENC_REF_1080P_KB 28800u
static unsigned g_user_kb = 32768;   /* the user pool: k_pools' and the detection's (pools_init) */
/* The GUI plane's bits a pixel asked for (hal_display_set_ui_depth, before
 * hal_init): 32, ARGB8888, or 16, ARGB1555. In force: g_caps.ui_depth. */
static unsigned g_ui_bpp = 32;
static unsigned g_zs_pool_w = 1280, g_zs_pool_h = 720;     /* under g_lock: what ENC_REF_POOL was laid out for */

/* Pool i's block at the decoders' multiplier `scale` and the encoder's
 * reference pool `enc_kb`, as hd_common_mem_init is given it. */
/* The Mode's NVR layout (nvr_layout): each pool's KiB in place of the
 * sample's proportions, the user pool's aside; g_nvr 0: not laid out so. */
static int      g_nvr;
static unsigned g_nvr_kb[16];

/* The HDAL memory no one else takes, given to the decoders' pools (KiB
 * each; pools_init, where there is no detection to set it aside for). */
static unsigned g_dec_extra_kb[16];

static int dec_pool(HD_COMMON_MEM_POOL_TYPE t)
{
    return t == HD_COMMON_MEM_DISP_DEC_IN_POOL || t == HD_COMMON_MEM_DISP_DEC_OUT_POOL ||
           t == HD_COMMON_MEM_DISP_DEC_OUT_RATIO_POOL;
}

static unsigned long long pool_bytes_of(int i, unsigned scale, unsigned enc_kb, int nvr, int with_extra)
{
    HD_COMMON_MEM_POOL_TYPE t = k_pools[i].type;
    unsigned long long extra =
        with_extra && i < 16 && dec_pool(t) ? (unsigned long long)g_dec_extra_kb[i] << 10 : 0;
    if (nvr && t != HD_COMMON_MEM_USER_BLK) return ALIGN_CEIL(((unsigned long long)g_nvr_kb[i] << 10) + extra, 4096);
    unsigned long long sz = (unsigned long long)(t == HD_COMMON_MEM_ENC_REF_POOL    ? enc_kb
                                                 : t == HD_COMMON_MEM_USER_BLK    ? g_user_kb
                                                 : t == HD_COMMON_MEM_DISP0_FB_POOL ? k_pools[i].kb * g_ui_bpp / 32
                                                                                  : k_pools[i].kb) << 10;
    if (t == HD_COMMON_MEM_DISP_DEC_IN_POOL || t == HD_COMMON_MEM_DISP_DEC_OUT_POOL ||
        t == HD_COMMON_MEM_DISP_DEC_OUT_RATIO_POOL || t == HD_COMMON_MEM_DEC_TILE_POOL)
        sz *= scale;
    return ALIGN_CEIL(sz + extra, 4096);
}

/* As pools_init lays pool i out now (the Mode's NVR layout where it has one). */
static unsigned long long pool_bytes(int i, unsigned scale, unsigned enc_kb)
{
    return pool_bytes_of(i, scale, enc_kb, g_nvr, 1);
}

/* The HDAL memory mode `m` needs (hal_mode_budget_t.mmz_kb): the pools
 * pools_init lays out at their least (the decoders' multiplier 1, the
 * zero channel's encoder at 1280x720, the user pool without detection and
 * TV output, which take only what is left), and the analog inputs'. The
 * GUI pool at 32 bits: a mode is for the next boot, whose
 * display.ui_format may not be this one's. */
static uint64_t mode_kb(const hal_run_mode_t *m)
{
    uint64_t kb = 0;
    for (int i = 0; i < N_POOLS; ++i)
        kb += k_pools[i].type == HD_COMMON_MEM_USER_BLK || k_pools[i].type == HD_COMMON_MEM_DISP0_FB_POOL
                  ? k_pools[i].kb
                  : pool_bytes_of(i, 1, ENC_REF_720P_KB, 0, 0) >> 10;
    nvt_cap_pool_t cp[NVT_CAP_POOLS];
    int ncp = m && m->analog > 0 ? nvt_cap_pools(m, cp, NVT_CAP_POOLS) : 0;
    for (int k = 0; k < ncp; ++k) kb += ALIGN_CEIL((uint64_t)cp[k].kb << 10, 4096) >> 10;
    return kb;
}

/* The DRAM (the device tree's nvt_memory_cfg/dram) and the HDAL memory in
 * it, MiB: 0, or -1. */
static int mem_sizes(unsigned *dram_mb, unsigned *hdal_mb)
{
    uint8_t reg[8];
    FILE *f = fopen("/proc/device-tree/nvt_memory_cfg/dram/reg", "rb");
    size_t got = f ? fread(reg, 1, sizeof reg, f) : 0;
    if (f) fclose(f);
    int fd = open("/dev/nvtmem0", O_RDWR | O_CLOEXEC);
    uintptr_t base = 0;
    unsigned long long have = 0;
    int ok = got == sizeof reg && fd >= 0 && hdal_base(fd, &base, &have) == 0;
    if (fd >= 0) close(fd);
    if (!ok) return -1;
    *dram_mb = (unsigned)(((uint32_t)reg[4] << 24 | (uint32_t)reg[5] << 16 | (uint32_t)reg[6] << 8 | reg[7]) >> 20);
    *hdal_mb = (unsigned)(have >> 20);
    return *dram_mb > *hdal_mb ? 0 : -1;
}

/* ---- the Mode's video memory: decoders against analytics (hal_mem_budget) ------------- */

/* Pictures a decoder holds: three (its data pool's counts), and one more
 * than its references where a stream has more than two: libhdal refuses
 * fewer ("pool 0 counts 30 too small for 3 references", start -10 at 3
 * references with three pictures on an NT98332), and the tile stayed
 * black. */
/* The decoders' pools get an eighth more than the mode's decoders take
 * (nvr_layout): a camera's sub-stream may be larger than D1, as costed. */
#define DEC_SPARE_8THS 1

static unsigned dec_pics(unsigned refs) { return refs + 1 > 3 ? refs + 1 : 3; }

/* What one decoder of a w x h picture takes of each pool, measured on an
 * NT98332 (tools/nvt_decmem: the pools' layouts with each decoder open,
 * H.264 and H.265 alike, 1 or 2 references alike): per picture 25/16 of
 * its 64-aligned pixels (4:2:0 and a sixteenth of motion information:
 * 633600 bytes at 704x576, 13056000 at 3840x2160); on NA51103 a reduced
 * copy of each, a quarter of the picture in 4:2:0 (3/8: 152064, 3133440);
 * the bitstream's slot 9/10 of the pixels and 0.4 MiB (784382, 7939686).
 * NA51068 has no reduced copies (an NT98321's running layout: the same
 * picture and slot sizes, 633600 and 784382 at 704x576). */
static void dec_parts(unsigned w, unsigned h, unsigned refs, uint64_t *out, uint64_t *ratio, uint64_t *bs)
{
    uint64_t p = (uint64_t)ALIGN_CEIL(w, 64) * ALIGN_CEIL(h, 64);
    unsigned n = dec_pics(refs);
    *out = n * (p * 25 / 16);
    *ratio = NVT_NA51068 ? 0 : n * (p * 3 / 8);
    *bs = p * 9 / 10 + 419430;
}


/* The sizes the tables are measured at: D1 (the sub-streams' as costed,
 * HAL_SUB_W), 720p, 1080p, 4MP, 5MP, 4K, 12MP. */
static const unsigned k_mem_sizes[][2] = { { 704, 576 },   { 1280, 720 },  { 1920, 1080 }, { 2560, 1440 },
                                          { 2592, 1944 }, { 3840, 2160 }, { 4000, 3000 } };
#define N_MEM_SIZES (int)(sizeof k_mem_sizes / sizeof k_mem_sizes[0])
static hal_mem_point_t g_mem_det[N_MEM_SIZES], g_mem_key[N_MEM_SIZES];
static hal_mem_budget_t g_mem;
static pthread_once_t   g_mem_once = PTHREAD_ONCE_INIT;
static int              g_mem_ok;

/* Pool i's KiB in every layout: the common pool, OSD, the decoders' tile
 * scratch. */
static int pool_is(int i, HD_COMMON_MEM_POOL_TYPE t) { return k_pools[i].type == t; }

static void mem_init(void)
{
    unsigned dram, hdal;
    uintptr_t base = 0;
    unsigned long long have = 0;
    int fd = open("/dev/nvtmem0", O_RDWR | O_CLOEXEC);
    int ok = fd >= 0 && hdal_base(fd, &base, &have) == 0;
    if (fd >= 0) close(fd);
    if (!ok || mem_sizes(&dram, &hdal) < 0) return;
    hal_mem_budget_t *b = &g_mem;
    b->video_kb = (unsigned)(have >> 10);
    for (int i = 0; i < N_POOLS; ++i) {
        if (pool_is(i, HD_COMMON_MEM_COMMON_POOL) || pool_is(i, HD_COMMON_MEM_OSG_POOL) ||
            pool_is(i, HD_COMMON_MEM_DEC_TILE_POOL) || pool_is(i, HD_COMMON_MEM_USER_BLK))
            b->base_kb += k_pools[i].kb;
        else if (pool_is(i, HD_COMMON_MEM_DISP0_IN_POOL)) b->plane_kb = k_pools[i].kb;
        else if (pool_is(i, HD_COMMON_MEM_DISP0_FB_POOL)) b->gui_kb = k_pools[i].kb;
        else if (pool_is(i, HD_COMMON_MEM_ENC_REF_POOL)) b->zero_kb = k_pools[i].kb;
    }
    /* the TV output's ring and planes (an NT98321's LCD210) go with the display */
    b->gui_kb += nvt_tv_reserve_kb();
    unsigned mw = g_caps.dec_max_w, mh = g_caps.dec_max_h;
    int n = 0;
    for (int i = 0; i < N_MEM_SIZES; ++i) {
        unsigned w = k_mem_sizes[i][0], h = k_mem_sizes[i][1];
        if (n && (w > mw || h > mh) && (w > mh || h > mw)) break;
        g_mem_det[n] = (hal_mem_point_t){ w, h, nvt_det_chan_kb(w, h) };
        g_mem_key[n] = (hal_mem_point_t){ w, h, nvt_det_key_kb(w, h) };
        ++n;
    }
    /* dec_parts' measured rules as the Mode's constants (nvr_dec_cost_kb):
     * pictures of 25/16 of their 64-aligned pixels, on NA51103 a reduced
     * copy of 3/8 each, a bitstream slot of 9/10 of the pixels and 0.4 MiB */
    b->dec = (hal_dec_cost_t){ .align = 64, .pics = dec_pics(2), .pic_num = 25, .pic_den = 16,
                               .copy_num = NVT_NA51068 ? 0 : 3, .copy_den = NVT_NA51068 ? 0 : 8,
                               .bs_num = 9, .bs_den = 10, .bs_kb = 410 };
    b->measured = 1;
    b->det_chan = g_mem_det;
    b->key = g_mem_key;
    b->n_det_chan = b->n_key = n;
    b->main_decoders = 2;
    b->dec_spare_8ths = DEC_SPARE_8THS;
    b->max_w = mw;
    b->max_h = mh;
    /* The rates measured with nvt_decbench (HDAL decoder -> videoproc ->
     * videoout a channel, as dec_make; docs/platforms/novatek.md,
     * "Decoder throughput"). A picture's engine time, H.264's (the slower
     * codec): NA51103 ~0.1 ms + 1.8 ms a megapixel (H.265 1.55), 90 %
     * the most it ran at; NA51068 ~2.17 ms a megapixel (H.265 1.72).
     * Every tile is scaled at the display's 30 Hz tick whatever its camera
     * sends (the scheduler repeats the last picture): NA51103 kept up
     * with 32 D1 tiles at 25 fps (1760 pictures and scaler jobs a second)
     * and not 36 (1980), the engine then 62 % busy; NA51068's scaler takes
     * about 450 Mpx/s of input, and its memory bus is near 95 % busy at the
     * decoder's peak, so it is warned of earlier. The decoder sessions are
     * the driver's max_total_cam_ch (tiles, main streams and detection's
     * together: 64 on the NT98332's open module, 20 on the NT98321's).
     * With the open gs's keep-frame on (gs_keep_frame) a tile is scaled
     * only when its camera sends a picture: at the cameras' rate. */
    b->rate_shown_only = 1;
    b->tile_hz = gs_keep_frame() ? 0 : HAL_TICK_HZ;
    b->dec_busy_pct = 90;
    if (NVT_NA51068) {
        b->dec_pic_us = 30;
        b->dec_mpx_us = 2170;
        b->scl_mpx_s = 450;
        b->warn_pct = 70;
        b->dec_slots = 20;
    } else {
        b->dec_pic_us = 100;
        b->dec_mpx_us = 1800;
        b->pipe_jobs_s = 1900;
        b->dec_slots = 64;
    }
    for (size_t i = 0; i < sizeof k_dec_params / sizeof k_dec_params[0]; ++i) {
        unsigned s = param_read(k_dec_params[i], "max_total_cam_ch");
        if (s) {
            b->dec_slots = (int)s;
            break;
        }
    }
    nvt_det_budget(b);
    g_mem_ok = 1;
    /* a line each: syslog cuts a long one */
    fprintf(stderr, "novatek: the Mode's figures: %u KB of video memory, base %u, planes %u + %u, zero channel %u\n",
            b->video_kb, b->base_kb, b->plane_kb, b->gui_kb, b->zero_kb);
    for (int i = 0; i < n; ++i)
        fprintf(stderr, "novatek: the Mode's figures at %ux%u: a decoder %u KB, a channel analysed %u, the plates' "
                        "keyframe decoder %u\n", g_mem_det[i].w, g_mem_det[i].h,
                nvr_dec_cost_kb(&b->dec, g_mem_det[i].w, g_mem_det[i].h), g_mem_det[i].kb, g_mem_key[i].kb);
}

const hal_mem_budget_t *hal_mem_budget(void)
{
    /* the decoder's limit is its driver's, read at hal_init */
    if (!g_up) return NULL;
    pthread_once(&g_mem_once, mem_init);
    /* a DVR board's modes keep every analog input: nothing traded there */
    return g_mem_ok && !g_run.analog && !g_budget.analog_inputs ? &g_mem : NULL;
}

/* The pools of the Mode's NVR layout (g_run: its channels, largest
 * picture and display), sized for what runs, with an eighth more for the
 * decoders: a camera's sub-stream may be larger than D1, as costed. The
 * user pool takes all the rest (pools_init): the analytics'. */
static void nvr_layout(void)
{
    g_nvr = 0;
    if (!g_run.max_w || !g_run.max_h || g_run.analog > 0 || hal_caps()->capture) return;
    int live = g_run.display == HAL_DISP_LIVE, shown = g_run.display != HAL_DISP_NONE;
    int mains = live ? 2 : 0, subs = live ? g_run.ip : 0;
    uint64_t so, sr, sb, mo, mr, mbs;
    dec_parts(HAL_SUB_W, HAL_SUB_H, 2, &so, &sr, &sb);
    dec_parts(g_run.max_w, g_run.max_h, 2, &mo, &mr, &mbs);
    /* a playback of play_n at once in the main streams' place, the larger */
    uint64_t po = 0, pr = 0, pbs = 0;
    if (live && g_run.play_n > 0 && g_run.play_w && g_run.play_h) {
        dec_parts(g_run.play_w, g_run.play_h, 2, &po, &pr, &pbs);
        po *= (unsigned)g_run.play_n, pr *= (unsigned)g_run.play_n, pbs *= (unsigned)g_run.play_n;
    }
    mo *= (unsigned)mains, mr *= (unsigned)mains, mbs *= (unsigned)mains;
    if (po > mo) mo = po;
    if (pr > mr) mr = pr;
    if (pbs > mbs) mbs = pbs;
    uint64_t out = (uint64_t)subs * so + mo, ratio = (uint64_t)subs * sr + mr, bs = (uint64_t)subs * sb + mbs;
    for (int i = 0; i < N_POOLS && i < (int)(sizeof g_nvr_kb / sizeof g_nvr_kb[0]); ++i) {
        HD_COMMON_MEM_POOL_TYPE t = k_pools[i].type;
        uint64_t kb = k_pools[i].kb;
        if (t == HD_COMMON_MEM_DISP_DEC_OUT_POOL) kb = (out + out / 8 * DEC_SPARE_8THS + 1023) >> 10;
        else if (t == HD_COMMON_MEM_DISP_DEC_OUT_RATIO_POOL) kb = (ratio + ratio / 8 * DEC_SPARE_8THS + 1023) >> 10;
        else if (t == HD_COMMON_MEM_DISP_DEC_IN_POOL) kb = (bs + bs / 8 * DEC_SPARE_8THS + 1023) >> 10;
        else if (t == HD_COMMON_MEM_DEC_TILE_POOL) kb = live ? kb : 0;
        /* the menus over black: the plane's one frame (1080p 4:2:0) */
        else if (t == HD_COMMON_MEM_DISP0_IN_POOL) kb = live ? kb : shown ? (ALIGN_CEIL(1920 * 1088 * 3 / 2, 4096) >> 10) : 0;
        else if (t == HD_COMMON_MEM_DISP0_FB_POOL) kb = shown ? kb * g_ui_bpp / 32 : 0;
        else if (t == HD_COMMON_MEM_ENC_REF_POOL) kb = shown ? kb : 0;
        g_nvr_kb[i] = (unsigned)kb;
    }
    g_nvr = 1;
    nvt_det_set_max(g_run.max_w, g_run.max_h);
}

static int pool_of(HD_COMMON_MEM_POOL_TYPE t, HD_COMMON_MEM_POOL_INFO *p);

static int pools_init(void)
{
    uintptr_t base = 0;
    unsigned long long have = 0;
    int fd = open("/dev/nvtmem0", O_RDWR | O_CLOEXEC);
    if (fd < 0 || hdal_base(fd, &base, &have) < 0) {
        fprintf(stderr, "novatek: /dev/nvtmem0: no HDAL memory base: %s\n", strerror(errno));
        if (fd >= 0) close(fd);
        return -1;
    }
    close(fd);
    /* The analog inputs' pools (the mode's: capture pictures for the
     * display and the encoders, bitstreams, reference frames) are sized
     * for what runs and come first off the memory; the decoders' and the
     * planes' grow into what is left. */
    nvt_cap_pool_t cp[NVT_CAP_POOLS];
    int ncp = g_run.analog > 0 ? nvt_cap_pools(&g_run, cp, NVT_CAP_POOLS) : 0;
    unsigned long long fixed = 0;
    for (int k = 0; k < ncp; ++k) fixed += ALIGN_CEIL((unsigned long long)cp[k].kb << 10, 4096);
    unsigned long long want = 0;
    unsigned enc_kb = 0;
    for (int i = 0; i < N_POOLS; ++i) {
        want += (unsigned long long)k_pools[i].kb << 10;
        if (k_pools[i].type == HD_COMMON_MEM_ENC_REF_POOL) enc_kb = k_pools[i].kb;
    }
    unsigned long long room = have > fixed ? have - fixed : 0;
    /* The decoders' and the planes' pools grow with the memory there is
     * (more channels, larger pictures); the sample's sizes are the least.
     * Under an NVR's Mode they are its own (nvr_layout), and the rest is
     * the analytics'. */
    nvr_layout();
    unsigned scale = g_nvr ? 1 : room > want ? (unsigned)(room / want) : 1;
    /* the 1080p encoder pool where the layout at that multiplier still
     * fits, the GUI pool counted at 32 bits: the pools stay the first
     * vigild's of a boot and the zero channel's size is told from this, so
     * it must not turn on display.ui_format, which a later start may change */
    unsigned long long big = 0;
    for (int i = 0; i < N_POOLS; ++i)
        big += k_pools[i].type == HD_COMMON_MEM_DISP0_FB_POOL ? (unsigned long long)k_pools[i].kb << 10
                                                              : pool_bytes(i, scale, ENC_REF_1080P_KB);
    if (big <= room && !g_nvr) {
        enc_kb = ENC_REF_1080P_KB;
        g_zs_pool_w = 1920;
        g_zs_pool_h = 1080;
    }
    /* The recorder's detection (nvt_detect.c): its model and pictures come
     * from the user pool, made larger out of what is left over once the
     * decoders' multiplier is set, never at their expense. */
    unsigned det_kb = nvt_det_reserve_kb(), det_min = nvt_det_min_kb();
    unsigned det_room = 0;
    if (det_kb) {
        unsigned long long all = 0;
        for (int i = 0; i < N_POOLS; ++i) all += pool_bytes(i, scale, enc_kb);
        /* what is left, less the TV output's (it is asked for after) */
        unsigned long long left = have > all + fixed ? have - all - fixed : 0;
        unsigned long long tv = (unsigned long long)nvt_tv_reserve_kb() << 10;
        left = left > tv ? left - tv : 0;
        /* all it asks for, else what is left where that is worth it (an
         * NT98321's analog inputs' pools leave less): fewer channels looked
         * at (nvt_detect.c counts them against it) */
        det_room = (unsigned long long)det_kb << 10 <= left && !g_nvr ? det_kb
                   : left >= (unsigned long long)det_min << 10 ? (unsigned)(left >> 10) & ~3u : 0;
        if (det_room) {
            g_user_kb += det_room;
            if (g_nvr)
                fprintf(stderr, "novatek: the mode's layout (%d channels, up to %ux%u, display %d): %u KB for "
                                "the decoders, %u KB for the analytics\n", g_run.ip, g_run.max_w, g_run.max_h,
                        g_run.display, (unsigned)((have - left) >> 10), det_room);
            else if (det_room < det_kb)
                fprintf(stderr, "novatek: %u of the %u KB the recorder's detection asks for: fewer channels looked at\n",
                        det_room, det_kb);
        } else {
            fprintf(stderr, "novatek: no HDAL memory left for the recorder's detection (%u KB): none\n", det_kb);
        }
    }
    /* without its own room detection would take the previews' and JPEG's blocks: none then */
    nvt_det_reserved(det_room);
    /* The TV output's ring and planes (nvt_tv.c), the same way: from what
     * is left, or no TV output. */
    /* none without a display: its write-back reads the LCD310 never set up */
    unsigned tv_kb = g_nvr && g_run.display == HAL_DISP_NONE ? 0 : nvt_tv_reserve_kb();
    int tv_room = 0;
    if (tv_kb) {
        unsigned long long all = 0;
        g_user_kb += tv_kb;
        for (int i = 0; i < N_POOLS; ++i) all += pool_bytes(i, scale, enc_kb);
        if (all + fixed > have) {
            g_user_kb -= tv_kb;
            fprintf(stderr, "novatek: no HDAL memory left for the TV output (%u KB): none\n", tv_kb);
        } else {
            tv_room = 1;
        }
    }
    nvt_tv_reserved(tv_room);
    g_caps.tv_out = nvt_tv_available();
    /* No detection here (no engine or no model: nothing set aside for it):
     * what is left goes to the decoders' pools, in their proportions, so
     * larger sub-streams and main streams decode instead of the memory
     * lying idle (on an NT98332 the analytics' share is 183 MB). */
    memset(g_dec_extra_kb, 0, sizeof g_dec_extra_kb);
    if (!det_room) {
        unsigned long long all = 0, dec = 0;
        for (int i = 0; i < N_POOLS; ++i) {
            unsigned long long b = pool_bytes(i, scale, enc_kb);
            all += b;
            if (dec_pool(k_pools[i].type)) dec += b;
        }
        unsigned long long left = have > all + fixed ? have - all - fixed : 0;
        /* 1 MiB short of all of it: each pool's rounding to 4 KiB */
        left = left > (1u << 20) ? left - (1u << 20) : 0;
        if (left >= (8ull << 20) && dec) {
            for (int i = 0; i < N_POOLS && i < 16; ++i)
                if (dec_pool(k_pools[i].type))
                    g_dec_extra_kb[i] = (unsigned)((left * pool_bytes(i, scale, enc_kb) / dec) >> 10) & ~3u;
            fprintf(stderr, "novatek: no detection here: the %llu MB it would have had go to the decoders' pools\n",
                    left >> 20);
        }
    }
    HD_COMMON_MEM_INIT_CONFIG cfg;
    memset(&cfg, 0, sizeof cfg);
    uintptr_t next = base;
    int np = 0;
    for (int i = 0; i < N_POOLS; ++i, ++np) {
        unsigned long long sz = pool_bytes(i, scale, enc_kb);
        for (int k = 0; k < ncp; ++k)      /* a pool both need (the encoders' references): one block */
            if (cp[k].type == (int)k_pools[i].type) sz += ALIGN_CEIL((unsigned long long)cp[k].kb << 10, 4096);
        cfg.pool_info[np].type = k_pools[i].type;
        cfg.pool_info[np].blk_size = (UINT32)sz;
        cfg.pool_info[np].blk_cnt = 1;
        cfg.pool_info[np].ddr_id = DDR_ID0;
        cfg.pool_info[np].start_addr = next;
        next += cfg.pool_info[np].blk_size;
    }
    for (int k = 0; k < ncp; ++k) {
        int known = 0;
        for (int i = 0; i < N_POOLS; ++i) known |= cp[k].type == (int)k_pools[i].type;
        if (known || np >= HD_COMMON_MEM_MAX_POOL_NUM) continue;
        cfg.pool_info[np].type = (HD_COMMON_MEM_POOL_TYPE)cp[k].type;
        cfg.pool_info[np].blk_size = (UINT32)ALIGN_CEIL((unsigned long long)cp[k].kb << 10, 4096);
        cfg.pool_info[np].blk_cnt = 1;
        cfg.pool_info[np].ddr_id = DDR_ID0;
        cfg.pool_info[np].start_addr = next;
        next += cfg.pool_info[np].blk_size;
        ++np;
    }
    if (next - base > have) {
        fprintf(stderr, "novatek: the pools need %#llx bytes, the HDAL memory is %#llx\n",
                (unsigned long long)(next - base), have);
        return -1;
    }
    HD_RESULT r = hd_common_mem_init(&cfg);
    if (r != HD_OK) {
        fprintf(stderr, "novatek: hd_common_mem_init: %d\n", (int)r);
        return -1;
    }
    fprintf(stderr, "novatek: HDAL memory %#lx + %#lx, decoder pools x%u, zero channel up to %ux%u\n",
            (unsigned long)base, (unsigned long)have, scale, g_zs_pool_w, g_zs_pool_h);
    /* what a vigild before this one left taken (killed, crashed) */
    nvt_mem_reclaim();
    /* The pools stay laid out after the process that laid them ends, and
     * the next one's layout is not applied (the open libhdal's
     * hd_chip_mem_init): a vigild started after another since boot has the
     * user pool that one asked for. Seen on an NT98332: its user pool was
     * 128 MiB, the first vigild's, while the next one asked for 178 MiB and
     * counted on 146 MiB of it for detection (hd_mem_alloc_blk failing).
     * So the room is what the pool is. */
    HD_COMMON_MEM_POOL_INFO up;
    if (pool_of(HD_COMMON_MEM_USER_BLK, &up) == 0 && up.blk_size) {
        unsigned real_kb = (unsigned)(((unsigned long long)up.blk_size * (up.blk_cnt ? up.blk_cnt : 1)) >> 10);
        if (real_kb != g_user_kb) {
            unsigned base_kb = 0;
            for (int i = 0; i < N_POOLS; ++i)
                if (k_pools[i].type == HD_COMMON_MEM_USER_BLK) base_kb = k_pools[i].kb;
            unsigned left = real_kb > base_kb ? real_kb - base_kb : 0;
            /* the TV output first (a setting of its own), then detection, which
             * has fewer channels with less */
            if (tv_room && left < tv_kb) {
                tv_room = 0;
                nvt_tv_reserved(0);
                g_caps.tv_out = nvt_tv_available();
                fprintf(stderr, "novatek: no room left in the user pool for the TV output (%u KB): none\n", tv_kb);
            }
            if (tv_room) left -= tv_kb;
            unsigned det = det_kb ? (left >= det_min ? left & ~3u : 0) : 0;
            fprintf(stderr, "novatek: the user pool is %u KB, laid out before this vigild (%u KB asked): "
                            "detection has %u KB\n", real_kb, g_user_kb, det);
            g_user_kb = real_kb;
            nvt_det_reserved(det);
        }
    }
    if (ncp)
        fprintf(stderr, "novatek: %d analog inputs: %llu KB of capture and encoder pools\n", g_run.analog,
                fixed >> 10);
    return 0;
}

static int pool_of(HD_COMMON_MEM_POOL_TYPE t, HD_COMMON_MEM_POOL_INFO *p)
{
    memset(p, 0, sizeof *p);
    p->type = t;
    p->ddr_id = DDR_ID0;
    return hd_common_mem_get(HD_COMMON_MEM_PARAM_POOL_CONFIG, p) == HD_OK ? 0 : -1;
}

/* Black (Y 16, Cr Cb 128) over a rectangle of the video plane, in every
 * frame (4:2:0, Y then CrCb interleaved, as the display's YUV plane is
 * laid out). */
static void plane_black(unsigned x, unsigned y, unsigned w, unsigned h)
{
    if (!g_disp || g_plane_fmt != HD_VIDEO_PXLFMT_YUV420) return;
    if (x >= g_pw || y >= g_ph) return;
    if (x + w > g_pw) w = g_pw - x;
    if (y + h > g_ph) h = g_ph - y;
    x &= ~1u;
    y &= ~1u;
    w = (w + 1) & ~1u;
    h = (h + 1) & ~1u;
    for (unsigned k = 0; k < g_nframes; ++k) {
        uint8_t *f = g_disp + (size_t)k * g_frame, *c = f + (size_t)g_stride * g_luma_h;
        for (unsigned r = 0; r < h && y + r < g_ph; ++r) memset(f + (size_t)(y + r) * g_stride + x, 16, w);
        for (unsigned r = 0; r < h / 2; ++r) memset(c + (size_t)(y / 2 + r) * g_stride + x, 128, w);
    }
}

static void black_free(HD_URECT r, int j);

static void black_free(HD_URECT r, int j);

static long long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* The display at mode m: plane 0 the video (YUV 4:2:0), plane 1 the GUI
 * (ARGB8888 or ARGB1555, g_ui_bpp; /dev/fb1), both the mode's size. Once a
 * process: the planes' memory can only be given before the frame buffers
 * exist; where the display driver made them at load, its set-up is kept
 * (and its size read back by the caller). */
/* Under g_lock, or before any thread: the plane's size and the margins'
 * rectangle copied for nvt_ui_point. */
/* Under the lock: where on the desktop the UI shows, the margins' inner
 * rectangle or all of it. */
static vg_rect_t ui_rect(void)
{
    /* On a screen of another shape (1024x768 for the 1280x720 UI) the UI
     * fills it too, stretched as the pictures are by default: no bars. The
     * Console's picture is the display's write-back of the whole screen and
     * maps a click over all of it (kvm.c), so bars around the UI put every
     * click off by them. */
    return g_inner.w ? g_inner : (vg_rect_t){ 0, 0, (int)g_pw, (int)g_ph };
}

/* Under the lock: is a UI point somewhere else on the desktop (margins, or
 * a screen larger than the UI)? */
static int ui_mapped(void) { return g_inner.w || g_uw != g_pw || g_uh != g_ph; }

static void map_publish(void)
{
    pthread_mutex_lock(&g_map_lock);
    g_map_inner = ui_mapped() ? ui_rect() : (vg_rect_t){ 0 };
    g_map_w = g_uw;
    g_map_h = g_uh;
    pthread_mutex_unlock(&g_map_lock);
}

/* Under the lock: the UI plane (fb1) the desktop's size, shown as it is.
 * The UI is scaled into it by vigil (hal_ui_nvtfb.c, at nvt_ui_place),
 * not by the display: LCD310's input scaler widened the (then ARGB8888) UI
 * plane but did not heighten it (an NT98332 board, 1280x720 UI on a
 * 1920x1080 screen: the UI across the screen's width, in its top 720
 * lines, with step, divisor and averaging as the vendor's for 720 to
 * 1080). */
static HD_RESULT fb_dim(void)
{
    HD_PATH_ID ctrl = 0;
    HD_RESULT r = hd_videoout_open(0, (HD_OUT_ID)HD_VIDEOOUT_0_CTRL, &ctrl);
    if (r == HD_OK) {
        HD_FB_DIM d = { .fb_id = HD_FB1, .input_dim = { g_pw, g_ph }, .output_rect = { 0, 0, g_pw, g_ph } };
        r = hd_videoout_set(ctrl, HD_VIDEOOUT_PARAM_FB_DIM, &d);
        hd_videoout_close(ctrl);
    }
    return r;
}

/* LCD310's outputs, HDMI and VGA, as DEV_CONFIG sets them (its homology),
 * straight to the driver: LCD300_IOC_SET_DISPDEV on its video plane's frame
 * buffer, which re-applies the mode to both encoders. HDAL has no
 * parameter for it outside the set-up. */
#define LCD300_IOC_SET_DISPDEV _IOW('g', 32, int)
#define LCD300_HDMI 0x1
#define LCD300_VGA  0x10
static void lcd310_outputs(void)
{
    int fd = open("/dev/fb0", O_RDWR | O_CLOEXEC);
    int d = LCD300_HDMI | LCD300_VGA;
    if (fd < 0 || ioctl(fd, LCD300_IOC_SET_DISPDEV, &d) < 0)
        fprintf(stderr, "novatek: HDMI and VGA outputs: %s\n", strerror(errno));
    if (fd >= 0) close(fd);
}

void hal_display_set_ui_depth(int bits) { g_ui_bpp = bits == 16 ? 16 : 32; }

/* Does the GUI plane the display driver kept (/dev/fb1: its buffer and
 * its size, an earlier vigild's mode) hold it at 32 bits? 1 when not
 * known. */
static int fb1_holds_32(void)
{
    struct fb_fix_screeninfo fix;
    struct fb_var_screeninfo var;
    int fd = open("/dev/fb1", O_RDWR | O_CLOEXEC);
    int ok = fd >= 0 && ioctl(fd, FBIOGET_FSCREENINFO, &fix) == 0 && ioctl(fd, FBIOGET_VSCREENINFO, &var) == 0 &&
             var.xres && var.yres;
    if (fd >= 0) close(fd);
    return !ok || (size_t)fix.smem_len >= (size_t)ALIGN_CEIL(var.xres, 16) * ALIGN_CEIL(var.yres, 16) * 4;
}

static int display_init(int m)
{
    HD_PATH_ID ctrl;
    HD_RESULT r = hd_videoout_open(0, (HD_OUT_ID)HD_VIDEOOUT_0_CTRL, &ctrl);
    if (r != HD_OK) {
        fprintf(stderr, "novatek: hd_videoout_open(ctrl): %d\n", (int)r);
        return -1;
    }
    HD_COMMON_MEM_POOL_INFO in_pool, fb_pool;
    if (pool_of(HD_COMMON_MEM_DISP0_IN_POOL, &in_pool) < 0 || pool_of(HD_COMMON_MEM_DISP0_FB_POOL, &fb_pool) < 0) {
        fprintf(stderr, "novatek: no display pools\n");
        hd_videoout_close(ctrl);
        return -1;
    }
    const nvt_mode_t *md = &k_modes[m];
    HD_VIDEOOUT_DEV_CONFIG dev;
    memset(&dev, 0, sizeof dev);
    HD_VIDEOOUT_DEVNVR_CONFIG *nvr = &dev.devnvr_cfg;
    nvr->mode.output_type = HD_COMMON_VIDEO_OUT_HDMI;
    nvr->mode.input_dim = md->dim;
    nvr->mode.output_mode.hdmi = md->hdmi;
    /* A mask of outputs that show the same picture: bit 4 (1 << VGA), not
     * VGA's number, whose bit (2) is MIPI DSI. With the number LCD310 drove
     * HDMI alone and the VGA DAC stayed off, on LCD210 (an NT98321 board:
     * no picture on VGA). */
    nvr->homology = 1 << HD_COMMON_VIDEO_OUT_VGA;
    nvr->chip_state = 1;
    nvr->plane[0].max_w = md->w;
    nvr->plane[0].max_h = md->h;
    nvr->plane[0].max_bpp = 12;
    nvr->plane[0].ddr_id = DDR_ID0;
    nvr->plane[0].buf_paddr = in_pool.start_addr;
    nvr->plane[0].buf_len = ALIGN_CEIL(ALIGN_CEIL(md->w, 16) * ALIGN_CEIL(md->h, 16) * 12 / 8, 4096);
    nvr->plane[1].max_w = md->w;
    nvr->plane[1].max_h = md->h;
    /* The pools are the first vigild's of a boot (pools_init): a 16-bit
     * one's GUI pool holds no ARGB8888 plane, so the plane stays ARGB1555
     * until a reboot rather than no UI. */
    unsigned bpp = g_ui_bpp;
    size_t px = (size_t)ALIGN_CEIL(md->w, 16) * ALIGN_CEIL(md->h, 16);
    if (bpp == 32 && ALIGN_CEIL(px * 4, 4096) > fb_pool.blk_size && ALIGN_CEIL(px * 2, 4096) <= fb_pool.blk_size) {
        fprintf(stderr, "novatek: the GUI pool was laid out for 16 bits (%u bytes): ARGB1555 until a reboot\n",
                (unsigned)fb_pool.blk_size);
        bpp = 16;
    }
    nvr->plane[1].max_bpp = bpp;
    nvr->plane[1].ddr_id = DDR_ID0;
    nvr->plane[1].buf_paddr = fb_pool.start_addr;
    nvr->plane[1].buf_len = ALIGN_CEIL(px * (bpp / 8), 4096);
    if (nvr->plane[1].buf_len > fb_pool.blk_size) {
        fprintf(stderr, "novatek: the GUI plane needs %u bytes, its pool has %u\n", (unsigned)nvr->plane[1].buf_len,
                (unsigned)fb_pool.blk_size);
        hd_videoout_close(ctrl);
        return -1;
    }
    r = hd_videoout_set(ctrl, HD_VIDEOOUT_PARAM_DEV_CONFIG, &dev);
    if (r != HD_OK) {
        fprintf(stderr, "novatek: display already set up (%d): kept\n", (int)r);
        /* the set-up is not redone, so its outputs are not either: a
         * previous vigild's may have left VGA off (see homology above) */
        lcd310_outputs();
        /* Nor is the GUI plane's buffer, at the earlier vigild's mode: one
         * given for 16 bits holds no ARGB8888 plane, which the driver would
         * turn off (no UI). It stays ARGB1555 until a reboot. */
        if (bpp == 32 && !fb1_holds_32()) {
            fprintf(stderr, "novatek: the GUI plane was set up for 16 bits: ARGB1555 until a reboot\n");
            bpp = 16;
        }
    }
    g_caps.ui_depth = (int)bpp;
    for (int i = 0; i < 2; ++i) {
        HD_FB_FMT f = { .fb_id = i, .fmt = i == 0     ? HD_VIDEO_PXLFMT_YUV420
                                       : bpp == 16 ? HD_VIDEO_PXLFMT_ARGB1555
                                                   : HD_VIDEO_PXLFMT_ARGB8888 };
        HD_FB_ENABLE e = { .fb_id = i, .enable = 1 };
        if ((r = hd_videoout_set(ctrl, HD_VIDEOOUT_PARAM_FB_FMT, &f)) != HD_OK ||
            (r = hd_videoout_set(ctrl, HD_VIDEOOUT_PARAM_FB_ENABLE, &e)) != HD_OK) {
            fprintf(stderr, "novatek: plane %d: %d\n", i, (int)r);
            hd_videoout_close(ctrl);
            return -1;
        }
    }
    HD_VIDEOOUT_SYSCAPS caps;
    HD_FB_FMT pf = { .fb_id = HD_FB0 };
    if (hd_videoout_get(ctrl, HD_VIDEOOUT_PARAM_SYSCAPS, &caps) == HD_OK && caps.input_dim.w && caps.input_dim.h) {
        g_pw = caps.input_dim.w;
        g_ph = caps.input_dim.h;
    } else {
        g_pw = md->w;
        g_ph = md->h;
    }
    if (hd_videoout_get(ctrl, HD_VIDEOOUT_PARAM_FB_FMT, &pf) == HD_OK) g_plane_fmt = pf.fmt;
    /* set up by an earlier run at another mode: the mode is the one it
     * kept, its refresh the output's (read back), else the size's first */
    int km = g_pw == md->w && g_ph == md->h ? m : mode_of(g_pw, g_ph, 0);
    HD_VIDEOOUT_MODE om;
    memset(&om, 0, sizeof om);
    if (hd_videoout_get(ctrl, HD_VIDEOOUT_PARAM_MODE, &om) == HD_OK) {
        int rm = mode_of_hdmi((unsigned)om.output_mode.hdmi);
        if (rm >= 0 && k_modes[rm].w == g_pw && k_modes[rm].h == g_ph) km = rm;
    }
    hd_videoout_close(ctrl);
    map_publish();
    /* The LCD310's 4:2:0 plane: Y at a stride of the plane's width (a
     * multiple of 16: the controller fetches 128 bits at a time), its chroma
     * right after the plane's rows, at 1080 too (not rounded to 1088). */
    g_stride = ALIGN_CEIL(g_pw, 16);
    g_luma_h = g_ph;
    g_frame = (size_t)g_stride * g_luma_h * 3 / 2;
    g_disp_pa = in_pool.start_addr;
    g_disp_len = in_pool.blk_size;
    g_nframes = (unsigned)(g_disp_len / g_frame);
    g_disp = g_nframes ? hd_common_mem_mmap(HD_COMMON_MEM_MEM_TYPE_NONCACHE, g_disp_pa, (UINT32)g_disp_len) : NULL;
    if (!g_disp) fprintf(stderr, "novatek: the display's frames cannot be mapped: no black, no read-back\n");
    plane_black(0, 0, g_pw, g_ph);
    g_mode = (vg_mode_t){ md->w, md->h, md->hz };
    if (km >= 0) g_mode = (vg_mode_t){ k_modes[km].w, k_modes[km].h, k_modes[km].hz };
    return 0;
}

static int picture_apply(void);
static int mode_switch(int m);
static void tiles_start(void);

/* The open gs scales only the tiles with a new picture (nvt_gs.h): read
 * once the modules are in, as they are before vigild starts. */
static int gs_keep_frame(void)
{
    char buf[512];
    int fd = open(NVT_GS_SCH, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = 0;
    return nvt_gs_keep_frame(buf);
}

static unsigned param_read(const char *dir, const char *name)
{
    char path[96], buf[16];
    snprintf(path, sizeof path, "%s%s", dir, name);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = 0;
    return (unsigned)strtoul(buf, NULL, 10);
}

/* g_caps' decoder limit: the driver's where it says, within DEC_MAX. */
static void dec_limits(void)
{
    for (size_t i = 0; i < sizeof k_dec_params / sizeof k_dec_params[0]; ++i) {
        unsigned w = param_read(k_dec_params[i], "h26xd_max_width");
        unsigned h = param_read(k_dec_params[i], "h26xd_max_height");
        if (!w || !h) continue;
        g_caps.dec_max_w = w < DEC_MAX_W ? w : DEC_MAX_W;
        g_caps.dec_max_h = h < DEC_MAX_H ? h : DEC_MAX_H;
        fprintf(stderr, "novatek: the decoder takes up to %ux%u (its driver's)\n", g_caps.dec_max_w,
                g_caps.dec_max_h);
        return;
    }
}

int hal_init(unsigned w, unsigned h, const vg_mode_t *out)
{
    pthread_mutex_lock(&g_lock);
    if (g_up) {
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    /* The planes are the screen's size: the output asked for (display.output)
     * when it is one of the modes, else (auto) the UI's w x h when it is one,
     * else 1080p. The UI keeps its own size: the display scales its plane
     * and vigil maps the tiles and the pointer, as for margins. */
    int m = out && out->w ? mode_of(out->w, out->h, out->hz) : -1;
    if (out && out->w && m < 0)
        fprintf(stderr, "novatek: display.output %ux%u@%u is not a mode here: the UI's size\n", out->w, out->h,
                out->hz);
    if (m < 0) m = mode_of(w, h, 0);
    if (m < 0) m = 0;
    g_uw = w;
    g_uh = h;
    dec_limits();
    HD_RESULT r = hd_common_init(1);
    if (r != HD_OK) {
        fprintf(stderr, "novatek: hd_common_init: %d\n", (int)r);
        pthread_mutex_unlock(&g_lock);
        return -1;
    }
    if ((r = hd_videodec_init()) != HD_OK || (r = hd_videoproc_init()) != HD_OK || (r = hd_videoout_init()) != HD_OK) {
        fprintf(stderr, "novatek: unit init: %d\n", (int)r);
        hd_common_uninit();
        pthread_mutex_unlock(&g_lock);
        return -1;
    }
    /* An NVR's Mode with no local display (HAL_DISP_NONE): HDAL for the
     * analytics' decoders only, no planes, no output; with the menus
     * only, the planes but no tile decoded. */
    int nodisp = g_run.max_w && !g_run.analog && g_run.display == HAL_DISP_NONE;
    if (g_run.max_w && !g_run.analog && g_run.display != HAL_DISP_LIVE) g_caps.decoder = 0;
    int pools = pools_init();
    /* The pools are the boot's first vigild's: one that had no display left
     * no plane's pool for this one (a mode applied without a reboot), which
     * then runs without one until the reboot. */
    HD_COMMON_MEM_POOL_INFO fb;
    if (pools == 0 && !nodisp && (pool_of(HD_COMMON_MEM_DISP0_FB_POOL, &fb) < 0 || !fb.blk_size)) {
        fprintf(stderr, "novatek: the boot's layout has no display planes: none until a reboot\n");
        nodisp = 1;
        g_caps.decoder = 0;
    }
    if (nodisp) g_caps.display = 0;
    if (pools < 0 || (!nodisp && display_init(m) < 0)) {
        hd_videodec_uninit();
        hd_videoproc_uninit();
        hd_videoout_uninit();
        hd_common_uninit();
        pthread_mutex_unlock(&g_lock);
        return -1;
    }
    if (nodisp) {
        g_up = 1;
        pthread_mutex_unlock(&g_lock);
        fprintf(stderr, "novatek: no local display (Operation > Mode): HDAL for the analytics only\n");
        return 0;
    }
    if (g_pw != w || g_ph != h)
        fprintf(stderr, "novatek: planes %ux%u (the UI asked for %ux%u)\n", g_pw, g_ph, w, h);
    /* kept from an earlier set-up at the size's other refresh: the one asked for */
    if (k_modes[m].w == g_pw && k_modes[m].h == g_ph && k_modes[m].hz != g_mode.hz) mode_switch(m);
    g_up = 1;
    tiles_start();
    if (fb_dim() != HD_OK) fprintf(stderr, "novatek: the UI plane not set to the screen's %ux%u\n", g_pw, g_ph);
    map_publish();
    picture_apply();                /* neutral, or what was asked for before */
    vg_margins_t mg = g_margins;
    pthread_mutex_unlock(&g_lock);
    fprintf(stderr, "novatek: HDMI %ux%u@%u\n", g_mode.w, g_mode.h, g_mode.hz);
    if (!overscan_none(&mg)) hal_display_set_margins(&mg);     /* asked for before hal_init */
    return 0;
}

unsigned nvt_plane_w(void) { return g_pw; }

void nvt_ui_place(vg_rect_t *r, unsigned *uw, unsigned *uh)
{
    pthread_mutex_lock(&g_map_lock);
    *r = g_map_inner.w ? g_map_inner : (vg_rect_t){ 0, 0, (int)g_map_w, (int)g_map_h };
    *uw = g_map_w;
    *uh = g_map_h;
    pthread_mutex_unlock(&g_map_lock);
}

void nvt_ui_point(int x, int y, int *sx, int *sy)
{
    pthread_mutex_lock(&g_map_lock);
    if (g_map_inner.w && g_map_w && g_map_h)
        overscan_point(x, y, g_map_w, g_map_h, &g_map_inner, sx, sy);
    else
        *sx = x, *sy = y;
    pthread_mutex_unlock(&g_map_lock);
}
unsigned nvt_plane_h(void) { return g_ph; }

/* On an NT98321 (NA51068) LCD310's hardware cursor stayed off the VGA
 * monitor, set up as the vendor's NA51068 flcd300-pip sets it (on, at its
 * place, its image and colours read back from the registers); it is not in
 * the write-back the TV out shows either. NA51103 (NT98332) shows it. */
int nvt_hw_cursor(void) { return !NVT_NA51068; }

static void dec_teardown(int ch);
static void cap_unpark(int ch);

void hal_keep_screen(void) {}

static void zs_shutdown(void);
static void cap_resize_stop(void);

static void tiles_stop(void);

void hal_shutdown(void)
{
    tiles_stop();
    cap_resize_stop();
    for (int in = 0; in < NVT_CAP_IN_MAX; ++in) hal_cap_stop(in);
    zs_shutdown();
    nvt_det_shutdown();                 /* its decoders and memory, before HDAL goes */
    nvt_tv_shutdown();
    pthread_mutex_lock(&g_lock);
    for (int ch = 0; ch < NVT_CH_MAX; ++ch) {
        g_ch[ch].parked = 0;
        dec_teardown(ch);
    }
    if (g_cap_up) nvt_cap_down();
    g_cap_up = 0;
    if (g_up) {
        hd_videodec_uninit();
        hd_videoproc_uninit();
        hd_videoout_uninit();
        hd_common_mem_uninit();
        hd_common_uninit();
        g_up = 0;
    }
    pthread_mutex_unlock(&g_lock);
}

/* ---- tiles -------------------------------------------------------------------------- */

/* Where channel ch's picture goes on the plane, and the part of the
 * decoded picture shown there (*crop, w 0: all of it). The window: the
 * tile in stretch and fill, the picture's shape fitted in it in fit (the
 * decoded picture's own before the core says); fill shows the middle of
 * the picture at the tile's shape (aspect_crop); a digital zoom the
 * zoomed part of either (aspect_zoom), its window the tile or, where the
 * part reaches into fit's bars, the part of the tile it takes. The crop
 * on the scaler's 8 x 2 steps; the window's left and right edges each on
 * 4-pixel steps and its top and bottom even (libhdal places the scaler's
 * output so), 16 wide at least, inside the plane: a tile's window ends
 * where its neighbour's begins. With the UI scaled to the screen (and with
 * margins) the UI's rectangle is mapped first: at 1920x1080 a tile edge
 * 208 lands on 312, and a width rounded down to 16 on its own (304) left
 * an 8-pixel black strip by every divider on an NT98332. */
static HD_URECT placed(const chan_t *c, vg_rect_t *crop)
{
    /* The tile on the screen first, then the picture's shape in it: the
     * UI's mapping can scale x and y differently (1280x720 stretched over
     * 1024x768), and a window fitted or cropped before it would come out
     * squashed (a 4:3 picture square). */
    vg_rect_t t = c->tile;
    if (ui_mapped()) {
        vg_rect_t in = ui_rect();
        t = overscan_map(&t, g_uw, g_uh, &in, 2);
    }
    vg_rect_t r = t, src = { 0, 0, (int)c->w, (int)c->h };
    vg_ratio_t a = c->ar_w && c->ar_h ? (vg_ratio_t){ c->ar_w, c->ar_h } : (vg_ratio_t){ c->w, c->h };
    /* An analog input fills its tile, as the stock DVR firmwares show it
     * (and as on HiSilicon): its picture is the decoder chip's (1080N half
     * its width), whose shape says nothing a tile should keep. A digital
     * zoom still crops it: the live view has its own capture path. */
    vg_aspect_t how = c->cap ? VG_ASPECT_STRETCH : c->how;
    *crop = (vg_rect_t){ 0 };
    if (how == VG_ASPECT_FILL && c->w) {
        src = aspect_crop(c->w, c->h, a, (unsigned)t.w, (unsigned)t.h, 8);
    } else if (how != VG_ASPECT_STRETCH && a.w && a.h) {
        r = aspect_fit(&t, a, 4);
    }
    if (aspect_zoomed(&c->zoom) && c->w) {
        vg_rect_t zw, zs;
        if (aspect_zoom(&t, &r, &src, &c->zoom, 8, &zw, &zs)) {
            r = zw;
            src = zs;
        }
    }
    if (c->w && (src.x || src.y || src.w != (int)c->w || src.h != (int)c->h)) *crop = src;
    if (r.x < 0) r.x = 0;
    if (r.y < 0) r.y = 0;
    if ((unsigned)(r.x + r.w) > g_pw) r.w = (int)g_pw - r.x;
    if ((unsigned)(r.y + r.h) > g_ph) r.h = (int)g_ph - r.y;
    HD_URECT u;
    int x1 = ALIGN_FLOOR(r.x + r.w, 4), y1 = ALIGN_FLOOR(r.y + r.h, 2);
    u.x = (UINT32)ALIGN_FLOOR(r.x, 4);
    u.y = (UINT32)ALIGN_FLOOR(r.y, 2);
    u.w = x1 - (int)u.x >= 16 ? (UINT32)(x1 - (int)u.x) : 16;
    u.h = y1 - (int)u.y >= 2 ? (UINT32)(y1 - (int)u.y) : 2;
    /* The minimum width can reach past the plane's edge, which the scaler
     * refuses (HD_ERR_PARAM): move such a window back inside. */
    if (u.x + u.w > g_pw) u.x = g_pw > u.w ? ALIGN_FLOOR(g_pw - u.w, 4) : 0;
    if (u.y + u.h > g_ph) u.y = g_ph > u.h ? ALIGN_FLOOR(g_ph - u.h, 2) : 0;
#if NVT_NA51068
    /* NA51068's scaler shrinks 8 times at most (open_kflow_vpe refuses a
     * job past it, "scaling 2592x1944 to 432x240 is over 8x", where the
     * vendor's takes two passes through a working buffer nobody sets up
     * here): a picture over 8 times the window's size, a recording's main
     * stream in a 3x3 tile of a 1280x720 screen, stayed black. Its middle
     * is shown instead, cropped to 8 times the window on the scaler's
     * steps: of a 3840x2160 picture in a 426x240 tile, 3408x1920. */
    if (c->w && c->h) {
        vg_rect_t s = crop->w ? *crop : (vg_rect_t){ 0, 0, (int)c->w, (int)c->h };
        int mw = (int)ALIGN_FLOOR(8 * u.w, 8), mh = (int)ALIGN_FLOOR(8 * u.h, 2);
        int cut = 0;
        if (s.w > mw) s.x += ALIGN_FLOOR((s.w - mw) / 2, 8), s.w = mw, cut = 1;
        if (s.h > mh) s.y += ALIGN_FLOOR((s.h - mh) / 2, 2), s.h = mh, cut = 1;
        if (cut) *crop = s;
    }
#endif
    return u;
}

/* The box around rectangles a and b (either w 0: the other). */
static HD_URECT box_of(const HD_URECT *a, const HD_URECT *b)
{
    if (!a->w) return *b;
    if (!b->w) return *a;
    UINT32 x0 = a->x < b->x ? a->x : b->x, y0 = a->y < b->y ? a->y : b->y;
    UINT32 x1 = a->x + a->w > b->x + b->w ? a->x + a->w : b->x + b->w;
    UINT32 y1 = a->y + a->h > b->y + b->h ? a->y + a->h : b->y + b->h;
    return (HD_URECT){ x0, y0, x1 - x0, y1 - y0 };
}

/*
 * The windows of every channel placed since, moved together: each running
 * path takes new rectangles only when started again, and each start makes
 * libhdal build and apply the whole display graph anew ("vpd: apply
 * Video_1" in the kernel's log, 10-20 ms each on an NT98321). One start of
 * each kind per channel, as a layout change from the live view's split to
 * full screen did for every tile, made 2 x 16 applies one after the other:
 * the tiles went or came one by one, top to bottom, for a few hundred ms
 * on the monitor. As lists, every channel's paths start together: one
 * apply for the scalers, one for the windows. Then black where a window
 * was and none is now (black_free: not over another channel's window,
 * which would show black until its next picture). Under the lock.
 */
static void tiles_flush(void)
{
    HD_PATH_ID p[NVT_CH_MAX], o[NVT_CH_MAX];
    UINT n = 0;
    for (int ch = 0; ch < NVT_CH_MAX; ++ch) {
        chan_t *c = &g_ch[ch];
        if (!c->restart) continue;
        c->restart = 0;
        if (!c->open) continue;
        p[n] = c->proc;
        o[n++] = c->out;
    }
    if (n) {
        HD_RESULT r = hd_videoproc_start_list(p, n), r2 = hd_videoout_start_list(o, n);
        if (r != HD_OK || r2 != HD_OK)
            fprintf(stderr, "novatek: %u windows moved: scalers %d, windows %d\n", (unsigned)n, (int)r, (int)r2);
    }
    for (int ch = 0; ch < NVT_CH_MAX; ++ch) {
        chan_t *c = &g_ch[ch];
        if (!c->left.w) continue;
        black_free(c->left, 0);
        c->left = (HD_URECT){ 0 };
    }
}

/* A layout change places the tiles one call at a time (the core's
 * channels_set_tiles, a call per channel): their paths start together
 * (tiles_flush) once no tile has come for TILES_QUIET_MS, on a thread of
 * their own; without it, at each tile. */
#define TILES_QUIET_MS 4
static struct {
    pthread_t      thr;
    int            running, quit;
    long long      due;             /* now_ms() to flush at; 0: nothing waits */
    pthread_cond_t cond;            /* on g_lock, CLOCK_MONOTONIC */
} g_tq;

static void place(int ch, int later);

/* Under the lock: the windows whose decoders have caught up by now shown,
 * with `later` (tiles_flush follows); when the next one is due, 0: none. */
static long long past_show(long long now)
{
    long long next = 0;
    for (int ch = 0; ch < NVT_CH_MAX; ++ch) {
        chan_t *c = &g_ch[ch];
        if (!c->show_ms) continue;
        if (c->show_ms <= now) {
            c->show_ms = 0;
            c->hide = 0;
            place(ch, 1);
            if (!g_tq.due) g_tq.due = now + TILES_QUIET_MS;
        } else if (!next || c->show_ms < next) {
            next = c->show_ms;
        }
    }
    return next;
}

static void *tiles_main(void *arg)
{
    vg_thread_name("tiles");
    (void)arg;
    pthread_mutex_lock(&g_lock);
    while (!g_tq.quit) {
        long long now = now_ms(), show = past_show(now);
        long long next = g_tq.due && (!show || g_tq.due < show) ? g_tq.due : show;
        long long wait = next - now;
        if (g_tq.due && g_tq.due <= now) {
            g_tq.due = 0;
            tiles_flush();
        } else if (!next) {
            pthread_cond_wait(&g_tq.cond, &g_lock);
        } else {
            struct timespec t;
            clock_gettime(CLOCK_MONOTONIC, &t);
            t.tv_nsec += wait * 1000000;
            t.tv_sec += t.tv_nsec / 1000000000;
            t.tv_nsec %= 1000000000;
            pthread_cond_timedwait(&g_tq.cond, &g_lock, &t);
        }
    }
    tiles_flush();
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

/* Under the lock, g_up. */
static void tiles_start(void)
{
    pthread_condattr_t a;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(&g_tq.cond, &a);
    pthread_condattr_destroy(&a);
    g_tq.quit = 0;
    g_tq.due = 0;
    g_tq.running = pthread_create(&g_tq.thr, NULL, tiles_main, NULL) == 0;
    if (!g_tq.running) fprintf(stderr, "novatek: no thread for the windows: each moves on its own\n");
}

/* Not under the lock: what waits is done, the thread gone. */
static void tiles_stop(void)
{
    pthread_mutex_lock(&g_lock);
    int run = g_tq.running;
    g_tq.running = 0;
    g_tq.quit = 1;
    if (run) pthread_cond_signal(&g_tq.cond);
    pthread_mutex_unlock(&g_lock);
    if (run) {
        pthread_join(g_tq.thr, NULL);
        pthread_cond_destroy(&g_tq.cond);
    }
}

/* A tile placed with `later` (under the lock): flushed with the ones that
 * follow it. */
static void tiles_kick(void)
{
    if (!g_tq.running) {
        tiles_flush();
        return;
    }
    g_tq.due = now_ms() + TILES_QUIET_MS;
    pthread_cond_signal(&g_tq.cond);
}

/* The scaler's output and the window at the tile (visible), or the window
 * hidden. Under the lock, the paths open. `later`: the paths are started
 * again by tiles_flush with the other channels placed meanwhile (a layout
 * change); else at once. */
static void place(int ch, int later)
{
    chan_t *c = &g_ch[ch];
    if (!c->open) return;
    HD_VIDEOOUT_WIN_ATTR win;
    memset(&win, 0, sizeof win);
    if (c->tile.w > 0 && c->tile.h > 0) {
        vg_rect_t cr;
        HD_URECT u = placed(c, &cr);
        HD_VIDEOPROC_CROP pc;
        memset(&pc, 0, sizeof pc);
        if (cr.w) {
            pc.mode = HD_CROP_ON;
            pc.win.coord = (HD_DIM){ c->w, c->h };
            pc.win.rect = (HD_IRECT){ cr.x, cr.y, cr.w, cr.h };
        }
        HD_RESULT rc = hd_videoproc_set(c->proc, HD_VIDEOPROC_PARAM_IN_CROP, &pc);
        if (rc != HD_OK) fprintf(stderr, "novatek: CH%d: scaler crop: %d\n", ch + 1, (int)rc);
        HD_VIDEOPROC_OUT po;
        memset(&po, 0, sizeof po);
        po.rect = u;
        po.bg.w = g_pw;
        po.bg.h = g_ph;
        po.pxlfmt = g_plane_fmt;
        po.dir = HD_VIDEO_DIR_NONE;
        HD_RESULT r = hd_videoproc_set(c->proc, HD_VIDEOPROC_PARAM_OUT, &po);
        if (r != HD_OK) fprintf(stderr, "novatek: CH%d: scaler out: %d\n", ch + 1, (int)r);
        win.rect = u;
        win.visible = !c->hide;
    } else {
        win.rect = (HD_URECT){ 0, 0, 16, 2 };
        win.visible = 0;
        /* An input's line is built and started without a tile too (a
         * camera not on the screen, or a channel without a picture yet,
         * which the core hides until it has one): its scaler needs an
         * output for that (libhdal refuses the line without one: start
         * -10). A hidden window's capture calls its pictures back instead
         * of passing them on (VPD_FLAG_DIR_CB): nothing reaches the plane;
         * a quarter of it is a size the scaler takes from any input. */
        if (c->cap) {
            HD_VIDEOPROC_OUT po;
            memset(&po, 0, sizeof po);
            po.rect = (HD_URECT){ 0, 0, ALIGN_CEIL(g_pw / 4, 16), ALIGN_CEIL(g_ph / 4, 2) };
            po.bg.w = g_pw;
            po.bg.h = g_ph;
            po.pxlfmt = g_plane_fmt;
            po.dir = HD_VIDEO_DIR_NONE;
            HD_RESULT r = hd_videoproc_set(c->proc, HD_VIDEOPROC_PARAM_OUT, &po);
            if (r != HD_OK) fprintf(stderr, "novatek: CH%d: scaler out (hidden): %d\n", ch + 1, (int)r);
        }
    }
    HD_URECT now = win.visible ? win.rect : (HD_URECT){ 0 };
    if (c->shown.w && memcmp(&c->shown, &now, sizeof now)) {
        /* The picture left where it was: black once the window has moved
         * (tiles_flush), and again a few times later (k_stale_ms). A place
         * left before and not yet done stays in: the box around both. */
        c->left = box_of(&c->left, &c->shown);
        c->stale = box_of(&c->stale, &c->shown);
        c->stale_ms = now_ms();
        c->stale_n = 0;
        if (c->stale_ms + k_stale_ms[0] < g_stale_next) g_stale_next = c->stale_ms + k_stale_ms[0];
    }
    c->shown = now;
    HD_RESULT r = hd_videoout_set(c->out, HD_VIDEOOUT_PARAM_IN_WIN_ATTR, &win);
    if (r != HD_OK) fprintf(stderr, "novatek: CH%d: window: %d\n", ch + 1, (int)r);
    /* A running path takes its new rectangles at the next start. */
    c->restart = 1;
    if (!later) tiles_flush();
}

int hal_display_set_tile(int ch, const vg_rect_t *r)
{
    if (ch < 0 || ch >= NVT_CH_MAX || !r) return -1;
    pthread_mutex_lock(&g_lock);
    g_ch[ch].tile = *r;
    place(ch, 1);
    tiles_kick();
    pthread_mutex_unlock(&g_lock);
    return 0;
}

void hal_display_clear_tile(int ch)
{
    if (ch < 0 || ch >= NVT_CH_MAX) return;
    pthread_mutex_lock(&g_lock);
    g_ch[ch].tile = (vg_rect_t){ 0 };
    place(ch, 1);
    tiles_kick();
    pthread_mutex_unlock(&g_lock);
}

void hal_display_set_aspect(int ch, unsigned w, unsigned h, vg_aspect_t how)
{
    if (ch < 0 || ch >= NVT_CH_MAX) return;
    pthread_mutex_lock(&g_lock);
    chan_t *c = &g_ch[ch];
    int changed = c->ar_w != w || c->ar_h != h || c->how != how;
    c->ar_w = w;
    c->ar_h = h;
    c->how = how;
    if (changed && c->tile.w) place(ch, 0);
    pthread_mutex_unlock(&g_lock);
}

void hal_display_set_zoom(int ch, const vg_rect_t *z)
{
    if (ch < 0 || ch >= NVT_CH_MAX) return;
    pthread_mutex_lock(&g_lock);
    chan_t *c = &g_ch[ch];
    vg_rect_t n = aspect_zoomed(z) ? *z : (vg_rect_t){ 0 };
    int changed = memcmp(&n, &c->zoom, sizeof n) != 0;
    c->zoom = n;
    if (changed && c->tile.w) place(ch, 0);
    pthread_mutex_unlock(&g_lock);
}

/* Pictures change shape at once here; settling only while a decoder
 * catches up. */
int hal_display_settling(int ch)
{
    if (ch < 0 || ch >= NVT_CH_MAX) return 0;
    pthread_mutex_lock(&g_lock);
    int on = g_ch[ch].past || g_ch[ch].show_ms;
    pthread_mutex_unlock(&g_lock);
    return on;
}

/* Every mode of the table. The display's planes are laid out once a boot
 * (HDAL's DEV_CONFIG, at the first hal_init; a later vigild finds them set
 * up and keeps them): a mode of their size is a new output timing over the
 * same planes, switched now (HD_VIDEOOUT_PARAM_MODE: LCD310 and its HDMI
 * and VGA encoders); one of another size takes the planes laid out again,
 * at the next boot (hal_display_set_mode's 1). */
int hal_display_modes(vg_mode_t *out, int max)
{
    if (!g_mode.w) return 0;
    int n = 0;
    for (int i = 0; i < N_MODES && n < max; ++i) out[n++] = (vg_mode_t){ k_modes[i].w, k_modes[i].h, k_modes[i].hz };
    return n;
}

void hal_display_mode(vg_mode_t *cur)
{
    pthread_mutex_lock(&g_map_lock);
    *cur = g_mode;
    pthread_mutex_unlock(&g_map_lock);
}

/* Under g_lock: the output to k_modes[m], of the planes' size. 0, -1. */
static int mode_switch(int m)
{
    HD_PATH_ID ctrl;
    if (hd_videoout_open(0, (HD_OUT_ID)HD_VIDEOOUT_0_CTRL, &ctrl) != HD_OK) return -1;
    HD_VIDEOOUT_MODE om;
    memset(&om, 0, sizeof om);
    om.output_type = HD_COMMON_VIDEO_OUT_HDMI;
    om.input_dim = k_modes[m].dim;
    om.output_mode.hdmi = k_modes[m].hdmi;
    HD_RESULT r = hd_videoout_set(ctrl, HD_VIDEOOUT_PARAM_MODE, &om);
    /* what the output runs now, whatever the answer */
    HD_VIDEOOUT_MODE now;
    memset(&now, 0, sizeof now);
    int km = -1;
    if (hd_videoout_get(ctrl, HD_VIDEOOUT_PARAM_MODE, &now) == HD_OK) km = mode_of_hdmi((unsigned)now.output_mode.hdmi);
    hd_videoout_close(ctrl);
    if (km >= 0 && k_modes[km].w == g_pw && k_modes[km].h == g_ph) {
        pthread_mutex_lock(&g_map_lock);
        g_mode = (vg_mode_t){ k_modes[km].w, k_modes[km].h, k_modes[km].hz };
        pthread_mutex_unlock(&g_map_lock);
    }
    if (r != HD_OK || km != m) {
        fprintf(stderr, "novatek: HDMI %ux%u@%u: %d, %s\n", k_modes[m].w, k_modes[m].h, k_modes[m].hz, (int)r,
                km >= 0 ? "the output runs as it did" : "the output's mode not read back");
        return -1;
    }
    fprintf(stderr, "novatek: HDMI %ux%u@%u\n", k_modes[m].w, k_modes[m].h, k_modes[m].hz);
    return 0;
}

int hal_display_set_mode(const vg_mode_t *m)
{
    int k = m ? mode_of(m->w, m->h, m->hz) : -1;
    if (k < 0) return -1;
    pthread_mutex_lock(&g_lock);
    int rc;
    if (!g_up) rc = -1;
    else if (k_modes[k].w != g_pw || k_modes[k].h != g_ph) rc = 1;      /* at the next boot */
    else if (g_mode.w == k_modes[k].w && g_mode.h == k_modes[k].h && g_mode.hz == k_modes[k].hz) rc = 0;
    else rc = mode_switch(k);
    pthread_mutex_unlock(&g_lock);
    return rc;
}

int hal_display_preferred(vg_mode_t *m) { (void)m; return -1; }

/* ---- the video plane read back: the zero channel and snapshots ---------------------- */

/*
 * What the display shows of the video is a frame of the plane's size,
 * the scaler having written each channel's picture into its window: so a
 * tile's picture is read from a display frame. HDAL lends the one the
 * display reads now (hd_videoout_pull_out_buf through any running
 * channel's line, release_out_buf gives it back; the open libhdal on
 * open_vpd since its VPD_GET_VG_BUFFER). Where it lends none (an open_vpd
 * without that ioctl: HD_ERR_SYS), or none comes in time (open_vpd lends
 * a frame only as a new picture arrives: a pull waits while no stream
 * moves), the first frame is read as it is, which the scaler writes like
 * the others, a few display frames behind at most. Nothing is kept aside
 * and nothing changes in the video path, so with no viewer it costs
 * nothing. The frames are 4:2:0 with the chroma interleaved right after
 * the luma rows, Cr first (HD_VIDEO_PXLFMT_YUV420 is NV21 on NA51068 and
 * NA51103, as the silicon writes it; qemu-bench's models follow it), read
 * through the pool's uncached mapping a row at a time (memcpy's bursts,
 * not byte loads).
 */
typedef struct {
    const uint8_t *y, *c;
    unsigned       w, h, stride;
} nvt_frame_t;

typedef struct {
    HD_PATH_ID     out;
    int            ch, pulled;
    HD_VIDEO_FRAME f;
} nvt_lend_t;

static int g_told_fmt, g_told_lend, g_told_wait;

/* A display frame: the one the display reads, lent through channel ch's
 * line (open, its window shown), waiting up to wait_ms for it, or the
 * first; *shown the channel's window then. Under g_pull_lock. 0 (give it
 * back: frame_put), -1. */
static int frame_get(int ch, int wait_ms, nvt_lend_t *l, nvt_frame_t *fr, HD_URECT *shown)
{
    pthread_mutex_lock(&g_lock);
    chan_t *c = &g_ch[ch];
    if (!g_disp || !c->open || !c->shown.w) {
        pthread_mutex_unlock(&g_lock);
        return -1;
    }
    c->pulls++;
    l->out = c->out;
    l->ch = ch;
    if (shown) *shown = c->shown;
    pthread_mutex_unlock(&g_lock);
    memset(&l->f, 0, sizeof l->f);
    HD_RESULT r = g_no_lend ? HD_ERR_NOT_SUPPORT : hd_videoout_pull_out_buf(l->out, &l->f, wait_ms);
    l->pulled = r == HD_OK;
    if (l->pulled && !g_told_lend++)
        fprintf(stderr, "novatek: the display lends its frames (hd_videoout_pull_out_buf)\n");
    uintptr_t pa = g_disp_pa;
    unsigned stride = g_stride, rows = g_luma_h;
    if (l->pulled) {
        pa = l->f.phy_addr[0];
        stride = l->f.dim.w;
        rows = l->f.dim.h;
        if ((UINT32)l->f.pxlfmt != HD_VIDEO_PXLFMT_YUV420 || stride < g_pw || rows < g_ph) {
            if (!g_told_fmt++)
                fprintf(stderr, "novatek: the display's frame is %ux%u format %#x: not the plane's 4:2:0, "
                        "the zero channel and snapshots get no video\n", (unsigned)l->f.dim.w,
                        (unsigned)l->f.dim.h, (unsigned)l->f.pxlfmt);
            pa = 0;
        }
    } else if (r == HD_ERR_TIMEDOUT) {
        /* Lent, but none came in time: on the open modules the display
         * gets a new frame only with a new picture, so a pull waits while
         * no stream moves (a camera stalled): the plane as it is then. */
        if (!g_told_wait++)
            fprintf(stderr, "novatek: no display frame lent within %d ms: the video plane read as it is\n", wait_ms);
    } else if (!g_no_lend) {
        g_no_lend = 1;
        fprintf(stderr, "novatek: the display lends no frame (%d): the video plane is read as it is\n", (int)r);
    }
    /* The tiles moved while it waited: the frame's window is another
     * camera's now; none rather than the wrong picture. */
    if (pa && shown) {
        pthread_mutex_lock(&g_lock);
        if (memcmp(&c->shown, shown, sizeof *shown)) pa = 0;
        pthread_mutex_unlock(&g_lock);
    }
    size_t len = (size_t)stride * rows * 3 / 2;
    if (pa && (pa < g_disp_pa || pa - g_disp_pa + len > g_disp_len)) {
        if (!g_told_fmt++)
            fprintf(stderr, "novatek: the display's frame at %#lx is outside its pool\n", (unsigned long)pa);
        pa = 0;
    }
    if (!pa) {
        if (l->pulled) hd_videoout_release_out_buf(l->out, &l->f);
        pthread_mutex_lock(&g_lock);
        c->pulls--;
        pthread_cond_broadcast(&g_pulled);
        pthread_mutex_unlock(&g_lock);
        return -1;
    }
    fr->y = g_disp + (pa - g_disp_pa);
    fr->c = fr->y + (size_t)stride * rows;
    fr->w = g_pw;
    fr->h = g_ph;
    fr->stride = stride;
    return 0;
}

static void frame_put(nvt_lend_t *l)
{
    if (l->pulled) hd_videoout_release_out_buf(l->out, &l->f);
    pthread_mutex_lock(&g_lock);
    g_ch[l->ch].pulls--;
    pthread_cond_broadcast(&g_pulled);
    pthread_mutex_unlock(&g_lock);
}

/* Rectangle s of the frame (plane pixels, even) into rectangle d of the
 * planar picture (even), nearest pixel; `row` holds a frame row. */
static void frame_draw(const nvt_frame_t *fr, const HD_URECT *s, const hal_pic_t *pic, const vg_rect_t *d,
                       uint8_t *row)
{
    unsigned dw = (unsigned)d->w, dh = (unsigned)d->h;
    for (unsigned r = 0; r < dh; ++r) {
        unsigned sy = s->y + (unsigned)((unsigned long long)r * s->h / dh);
        memcpy(row, fr->y + (size_t)sy * fr->stride + s->x, s->w);
        uint8_t *o = pic->y + (size_t)(d->y + (int)r) * pic->ys + d->x;
        if (dw == s->w) memcpy(o, row, dw);
        else
            for (unsigned x = 0; x < dw; ++x) o[x] = row[(unsigned long long)x * s->w / dw];
    }
    for (unsigned r = 0; r < dh / 2; ++r) {
        unsigned sy = (s->y + (unsigned)((unsigned long long)2 * r * s->h / dh)) / 2;
        memcpy(row, fr->c + (size_t)sy * fr->stride + s->x, s->w);
        uint8_t *u = pic->u + (size_t)(d->y / 2 + (int)r) * pic->cs + d->x / 2;
        uint8_t *v = pic->v + (size_t)(d->y / 2 + (int)r) * pic->cs + d->x / 2;
        for (unsigned x = 0; x < dw / 2; ++x) {
            unsigned sx = (unsigned)((unsigned long long)2 * x * s->w / dw) & ~1u;
            /* HD_VIDEO_PXLFMT_YUV420 on these chips is NV21: Cr first. */
            v[x] = row[sx];
            u[x] = row[sx + 1];
        }
    }
}

/* Nothing is kept aside: the frame is read when asked. */
void hal_display_grab_keep(int on) { (void)on; }

int hal_display_grab(const hal_pic_t *pic)
{
    HD_URECT win[NVT_CH_MAX];
    int any = -1;
    pthread_mutex_lock(&g_pull_lock);
    pthread_mutex_lock(&g_lock);
    for (int ch = 0; ch < NVT_CH_MAX; ++ch) {
        win[ch] = g_ch[ch].open ? g_ch[ch].shown : (HD_URECT){ 0 };
        if (win[ch].w && any < 0) any = ch;
    }
    unsigned pw = g_pw, ph = g_ph;
    vg_rect_t in = ui_rect();
    pthread_mutex_unlock(&g_lock);
    nvt_lend_t l;
    nvt_frame_t fr;
    uint8_t *row = NULL;
    /* no window: the video plane is black, as the caller's picture is */
    if (any < 0 || !pw || !ph) {
        pthread_mutex_unlock(&g_pull_lock);
        return 0;
    }
    if (frame_get(any, 100, &l, &fr, NULL) < 0) {
        pthread_mutex_unlock(&g_pull_lock);
        return -1;
    }
    if (!(row = malloc(fr.stride))) {
        frame_put(&l);
        pthread_mutex_unlock(&g_pull_lock);
        return -1;
    }
    for (int ch = 0; ch < NVT_CH_MAX; ++ch) {
        if (!win[ch].w) continue;
        /* the plane's pixels to the screen's: back through the margins */
        vg_rect_t w = { (int)win[ch].x, (int)win[ch].y, (int)win[ch].w, (int)win[ch].h };
        vg_rect_t d = overscan_unmap(&w, &in, pic->w, pic->h);
        d.x &= ~1;
        d.y &= ~1;
        d.w &= ~1;
        d.h &= ~1;
        if (d.w > 0 && d.h > 0) frame_draw(&fr, &win[ch], pic, &d, row);
    }
    frame_put(&l);
    pthread_mutex_unlock(&g_pull_lock);
    free(row);
    return 0;
}

/* A snapshot's picture: the channel's window as the display shows it, at
 * the size the scaler made it for the tile (as HiSilicon's VO channel
 * picture). A channel off the screen has none. Without a lent frame there
 * is nothing to wait for: the window as it is now. */
int hal_display_still(int ch, hal_pic_t *pic, int timeout_ms)
{
    if (ch < 0 || ch >= NVT_CH_MAX || !pic) return -1;
    nvt_lend_t l;
    nvt_frame_t fr;
    HD_URECT s;
    pthread_mutex_lock(&g_pull_lock);
    if (frame_get(ch, timeout_ms > 0 ? timeout_ms : 1, &l, &fr, &s) < 0) {
        pthread_mutex_unlock(&g_pull_lock);
        return -1;
    }
    unsigned w = s.w & ~1u, h = s.h & ~1u;
    uint8_t *y = w >= 2 && h >= 2 ? malloc((size_t)w * h * 3 / 2) : NULL;
    uint8_t *row = y ? malloc(fr.stride) : NULL;
    if (row) {
        *pic = (hal_pic_t){ y, y + (size_t)w * h, y + (size_t)w * h + (size_t)(w / 2) * (h / 2), w, h, w, w / 2 };
        frame_draw(&fr, &s, pic, &(vg_rect_t){ 0, 0, (int)w, (int)h }, row);
    }
    frame_put(&l);
    pthread_mutex_unlock(&g_pull_lock);
    free(row);
    if (!row) {
        free(y);
        return -1;
    }
    return 0;
}

/* ---- the output's margins ----------------------------------------------------------- */

/* The UI drawn again by vigil into the output's inner rectangle
 * (nvt_ui_redraw: the GUI plane stays the screen's size, the display's
 * channel scaler unused) and the tiles' windows mapped into it on the
 * video plane, black around them. */
int hal_display_set_margins(const vg_margins_t *m)
{
    if (!m) return -1;
    pthread_mutex_lock(&g_lock);
    if (!g_up) {                    /* before hal_init: kept for it */
        g_margins = *m;
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    if (!memcmp(m, &g_margins, sizeof *m) && g_margins_set) {
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    vg_rect_t in = overscan_inner(g_pw, g_ph, m, 16);
    g_margins = *m;
    g_margins_set = 1;
    g_inner = overscan_none(m) ? (vg_rect_t){ 0 } : in;
    map_publish();
    for (int ch = 0; ch < NVT_CH_MAX; ++ch)
        if (g_ch[ch].tile.w) place(ch, 1);
    tiles_flush();
    pthread_mutex_unlock(&g_lock);
    fprintf(stderr, "novatek: margins %u/%u/%u/%u %%: the screen at %d,%d %dx%d\n", m->top, m->bottom, m->left,
            m->right, in.x, in.y, in.w, in.h);
    nvt_ui_redraw();
    nvt_cursor_remap();
    return 0;
}

/* ---- the output's colour ------------------------------------------------------------ */

/*
 * HDAL has no colour parameter for the display, in the vendor's library
 * either: a board's own application writes LCD310's colour blocks through
 * the display driver's files, /proc/flcd300/{brightness, contrast, hue,
 * hue_sat, sharpness, ce, ygamma}, "<plane> <values>" each (the vendor's
 * flcd300 and the open one, open_flcd300, take the same). Planes 0 (the
 * video) and 1 (the UI) each have them, and both get the same values, so
 * the presets look alike on the tiles and the UI, as HiSilicon's CSC on its
 * video and graphics layers.
 *
 * The driver's own start is not the picture unchanged: its contrast
 * enhancement is on (strength 20) and a gamma curve is loaded. Neutral is
 * brightness 0, contrast 128 (mode 0), hue 0 and saturation 128 in all six
 * sectors (their block off), sharpness off (gains 8 and 16, the driver's),
 * contrast enhancement off, gamma off; vigild writes that once the display
 * is up (the driver writes its own again at each output mode, which vigild
 * sets once). vigil's 0..100, 50 unchanged, maps linearly each side of 50:
 * luma onto brightness -127..127, contrast and saturation onto 0..255
 * (128 unity), hue onto -45..45 degrees, every sector alike. Sharpness is
 * not used, as on HiSilicon: the preset's 50 is "the display's own", which
 * here is off, and what the filter's gains do above it is not known.
 */
#define FLCD_PROC   "/proc/flcd300/"
#define IQ_PLANES   2

static struct {
    int          probed, have;      /* the driver's colour files were looked for; are there */
    int          up;                /* written since the display came up */
    vg_picture_t p;
} g_pic = { .p = { 50, 50, 50, 50, 50 } };

static int around(unsigned v, int lo, int mid, int hi)
{
    if (v > 100) v = 100;
    return v <= 50 ? lo + (mid - lo) * (int)v / 50 : mid + (hi - mid) * ((int)v - 50) / 50;
}

/* One file, one write: the driver parses each write on its own. */
static int iq_write(const char *name, const char *val)
{
    char path[64];
    snprintf(path, sizeof path, FLCD_PROC "%s", name);
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    size_t n = strlen(val);
    ssize_t w = write(fd, val, n);
    close(fd);
    if (w != (ssize_t)n) {
        fprintf(stderr, "novatek: %s \"%.*s\": %s\n", path, (int)(n && val[n - 1] == '\n' ? n - 1 : n), val,
                w < 0 ? strerror(errno) : "short write");
        return -1;
    }
    return 0;
}

/* g_pic.p onto both planes. g_lock held, the display up. 0, -1. */
static int picture_apply(void)
{
    if (!g_pic.probed) {
        g_pic.probed = 1;
        g_pic.have = access(FLCD_PROC "contrast", W_OK) == 0;
        g_caps.picture = g_pic.have;
        if (!g_pic.have) fprintf(stderr, "novatek: no " FLCD_PROC "contrast: the display's colour stays as it is\n");
    }
    if (!g_pic.have) return -1;
    const vg_picture_t *p = &g_pic.p;
    int b = around(p->luma, -127, 0, 127), c = around(p->contrast, 0, 128, 255);
    int h = around(p->hue, -45, 0, 45), s = around(p->saturation, 0, 128, 255);
    int hs = h != 0 || s != 128;
    int bad = 0;
    char v[96];
    for (int pl = 0; pl < IQ_PLANES; ++pl) {
        snprintf(v, sizeof v, "%d %d\n", pl, b);
        bad |= iq_write("brightness", v);
        snprintf(v, sizeof v, "%d %d 0\n", pl, c);
        bad |= iq_write("contrast", v);
        snprintf(v, sizeof v, "%d %d %d %d %d %d %d %d\n", pl, hs, h, h, h, h, h, h);
        bad |= iq_write("hue", v);
        snprintf(v, sizeof v, "%d %d %d %d %d %d %d %d\n", pl, hs, s, s, s, s, s, s);
        bad |= iq_write("hue_sat", v);
        snprintf(v, sizeof v, "%d 0 8 16\n", pl);
        bad |= iq_write("sharpness", v);
        snprintf(v, sizeof v, "%d 0 20\n", pl);
        bad |= iq_write("ce", v);
        snprintf(v, sizeof v, "%d 0 0\n", pl);
        bad |= iq_write("ygamma", v);
    }
    g_pic.up = !bad;                    /* a write that failed: the same values again are tried again */
    fprintf(stderr, "novatek: picture: brightness %d contrast %d hue %d saturation %d (planes 0, 1; contrast "
            "enhancement, sharpness, gamma off)%s\n", b, c, h, s, bad ? ": a write failed" : "");
    return bad ? -1 : 0;
}

int hal_display_set_picture(const vg_picture_t *p)
{
    if (!p) return -1;
    pthread_mutex_lock(&g_lock);
    int same = g_pic.up && !memcmp(p, &g_pic.p, sizeof *p);
    g_pic.p = *p;
    int rc = !g_up ? 0 : same ? (g_pic.have ? 0 : -1) : picture_apply();  /* before hal_init: kept for it */
    pthread_mutex_unlock(&g_lock);
    return rc;
}

/* ---- decoders ----------------------------------------------------------------------- */

static void dec_teardown(int ch)
{
    chan_t *c = &g_ch[ch];
    while (c->pulls) pthread_cond_wait(&g_pulled, &g_lock);
    if (!c->open) return;
    if (c->cap) {
        hd_videocap_stop(c->dec);
        hd_videoproc_stop(c->proc);
        hd_videoout_stop(c->out);
        hd_videocap_unbind(HD_VIDEOCAP_OUT(c->cap - 1, 0));
        hd_videoproc_unbind(HD_VIDEOPROC_OUT(ch, 0));
        hd_videocap_close(c->dec);
    } else {
        hd_videodec_stop(c->dec);
        hd_videoproc_stop(c->proc);
        hd_videoout_stop(c->out);
        hd_videodec_unbind(HD_VIDEODEC_OUT(0, ch));
        hd_videoproc_unbind(HD_VIDEOPROC_OUT(ch, 0));
        hd_videodec_close(c->dec);
    }
    hd_videoproc_close(c->proc);
    hd_videoout_close(c->out);
    c->open = 0;
    c->cap = 0;
    c->restart = 0;
    c->hide = c->past = 0;
    c->show_ms = 0;
    c->left = (HD_URECT){ 0 };          /* in stale too, painted below */
    if (c->shown.w) plane_black(c->shown.x, c->shown.y, c->shown.w, c->shown.h);
    c->shown = (HD_URECT){ 0 };
    /* A place left just before keeps its passes (k_stale_ms): back from
     * full screen the main stream's decoder is torn down for the sub
     * stream's, often before the first pass, and a picture it had already
     * put there stayed in one of the display's frames. */
    if (c->stale.w) black_free(c->stale, 0);
}

/* Open, configure and bind channel ch's three paths for `codec` at w x h,
 * and start them. Under the lock. 0, -1. */
static int dec_make(int ch, vg_codec_t codec, unsigned w, unsigned h, unsigned refs, unsigned reorder)
{
    chan_t *c = &g_ch[ch];
    HD_RESULT r;
    const char *what = "";
    if ((r = hd_videodec_open(HD_VIDEODEC_IN(0, ch), HD_VIDEODEC_OUT(0, ch), &c->dec)) != HD_OK) {
        what = "videodec open";
        goto bad;
    }
    if ((r = hd_videoproc_open(HD_VIDEOPROC_IN(ch, 0), HD_VIDEOPROC_OUT(ch, 0), &c->proc)) != HD_OK) {
        hd_videodec_close(c->dec);
        what = "videoproc open";
        goto bad;
    }
    if ((r = hd_videoout_open(HD_VIDEOOUT_IN(0, ch), HD_VIDEOOUT_OUT(0, 0), &c->out)) != HD_OK) {
        hd_videodec_close(c->dec);
        hd_videoproc_close(c->proc);
        what = "videoout open";
        goto bad;
    }
    c->open = 1;
    HD_VIDEODEC_PATH_CONFIG dc;
    memset(&dc, 0, sizeof dc);
    dc.max_mem.codec_type = codec == VG_CODEC_H265 ? HD_CODEC_TYPE_H265 : HD_CODEC_TYPE_H264;
    /* the H.264/H.265 decoder wants its frame size 64-aligned */
    dc.max_mem.dim.w = ALIGN_CEIL(w, 64);
    dc.max_mem.dim.h = ALIGN_CEIL(h, 64);
    dc.max_mem.frame_rate = 30;
    dc.max_mem.bs_counts = 8;
    /* The SPS's count, bounded as the standards bound it (16): a malformed
     * one asks no more of the decoder's memory than a real stream can. */
    dc.max_mem.max_ref_num = refs < 1 ? 1 : refs > 16 ? 16 : refs;
    dc.max_mem.max_bitrate = 16 * 1024 * 1024;
    unsigned pics = dec_pics(dc.max_mem.max_ref_num);
    /* A stream with B-frames: the pictures waiting for their turn (the
     * decoder gives them out in the order they are shown) and the one on
     * its way to the scaler besides, or it stops after `pics` of them. */
    if (reorder) pics += (reorder < 16 ? reorder : 16) + 1;
    dc.data_pool[0].mode = HD_VIDEODEC_POOL_ENABLE;
    dc.data_pool[0].counts = HD_VIDEODEC_SET_COUNT(pics, 0);
    dc.data_pool[0].max_counts = HD_VIDEODEC_SET_COUNT(pics, 0);
#if NVT_NA51068
    /* No reduced copy of each picture (the decoder's "ratio" output): on
     * NA51068 the scaler never reads it (libhdal's sub_ratio_thld 0, as the
     * SDK's), and open_kflow_vpe refuses a job whose source names one (a
     * stream 720 or more wide, "property 0x1 = 0x1010"), so the tile
     * stayed black and the display stalled. */
    dc.data_pool[1].mode = HD_VIDEODEC_POOL_DISABLE;
#else
    dc.data_pool[1].mode = HD_VIDEODEC_POOL_ENABLE;
    dc.data_pool[1].counts = HD_VIDEODEC_SET_COUNT(pics, 0);
    dc.data_pool[1].max_counts = HD_VIDEODEC_SET_COUNT(pics, 0);
#endif
    dc.data_pool[2].mode = HD_VIDEODEC_POOL_DISABLE;
    dc.data_pool[3].mode = HD_VIDEODEC_POOL_DISABLE;
    if ((r = hd_videodec_set(c->dec, HD_VIDEODEC_PARAM_PATH_CONFIG, &dc)) != HD_OK) {
        what = "decoder memory (PATH_CONFIG)";
        goto undo;
    }
    HD_VIDEODEC_IN din = { .codec_type = dc.max_mem.codec_type };
    if ((r = hd_videodec_set(c->dec, HD_VIDEODEC_PARAM_IN, &din)) != HD_OK) {
        what = "decoder in";
        goto undo;
    }
    HD_VIDEOPROC_DEV_CONFIG pc;
    memset(&pc, 0, sizeof pc);
    pc.data_pool[0].mode = HD_VIDEOPROC_POOL_ENABLE;
    pc.data_pool[0].counts = HD_VIDEOPROC_SET_COUNT(3, 0);
    pc.data_pool[1].mode = HD_VIDEOPROC_POOL_DISABLE;
    pc.data_pool[2].mode = HD_VIDEOPROC_POOL_DISABLE;
    pc.data_pool[3].mode = HD_VIDEOPROC_POOL_DISABLE;
    if ((r = hd_videoproc_set(c->proc, HD_VIDEOPROC_PARAM_DEV_CONFIG, &pc)) != HD_OK) {
        what = "scaler config";
        goto undo;
    }
    if ((r = hd_videodec_bind(HD_VIDEODEC_OUT(0, ch), HD_VIDEOPROC_IN(ch, 0))) != HD_OK ||
        (r = hd_videoproc_bind(HD_VIDEOPROC_OUT(ch, 0), HD_VIDEOOUT_IN(0, ch))) != HD_OK) {
        what = "bind";
        goto undo;
    }
    c->codec = codec;
    c->w = w;
    c->h = h;
    c->hide = 1;
    place(ch, 0);
    if ((r = hd_videodec_start(c->dec)) != HD_OK) {
        what = "decoder start";
        goto undo;
    }
    return 0;
undo:
    dec_teardown(ch);
bad:
    fprintf(stderr, "novatek: CH%d %s %ux%u: %s: %d\n", ch + 1, vg_codec_name(codec), w, h, what, (int)r);
    return -1;
}

int hal_dec_open(int ch, vg_codec_t codec, const vg_stream_info_t *si)
{
    if (ch < 0 || ch >= NVT_CH_MAX || !si) return -1;
    /* the Mode's menus only or no display: no decoder pools were laid out */
    if (!g_caps.decoder) {
        fprintf(stderr, "novatek: CH%d: no decoder in this Mode (menus only or no display)\n", ch + 1);
        return -1;
    }
    if (si->width > g_caps.dec_max_w || si->height > g_caps.dec_max_h) {
        fprintf(stderr, "novatek: CH%d: %ux%u is over the decoder's %ux%u\n", ch + 1, si->width, si->height,
                g_caps.dec_max_w, g_caps.dec_max_h);
        return -1;
    }
    send_lock(ch);
    pthread_mutex_lock(&g_lock);
    if (!g_up) {
        pthread_mutex_unlock(&g_lock);
        send_unlock(ch);
        return -1;
    }
    /* Playback borrows a channel that shows an analog input: the input
     * comes back when the decoder closes (cap_unpark). */
    if (g_ch[ch].cap) g_ch[ch].parked = g_ch[ch].cap;
    dec_teardown(ch);
    int rc = dec_make(ch, codec, si->width, si->height, si->refs, si->reorder);
    if (rc < 0) cap_unpark(ch);
    pthread_mutex_unlock(&g_lock);
    send_unlock(ch);
    return rc;
}

/* Black over rectangle r except where a window from channel j on shows
 * now: each window met cuts r into what lies outside it. */
static void black_free(HD_URECT r, int j)
{
    if (!r.w || !r.h) return;
    for (; j < NVT_CH_MAX; ++j) {
        const HD_URECT *o = &g_ch[j].shown;
        if (!o->w || o->x >= r.x + r.w || o->x + o->w <= r.x || o->y >= r.y + r.h || o->y + o->h <= r.y)
            continue;
        UINT32 x0 = o->x > r.x ? o->x : r.x, x1 = o->x + o->w < r.x + r.w ? o->x + o->w : r.x + r.w;
        UINT32 y0 = o->y > r.y ? o->y : r.y, y1 = o->y + o->h < r.y + r.h ? o->y + o->h : r.y + r.h;
        black_free((HD_URECT){ r.x, r.y, r.w, y0 - r.y }, j + 1);                 /* above */
        black_free((HD_URECT){ r.x, y1, r.w, r.y + r.h - y1 }, j + 1);           /* below */
        black_free((HD_URECT){ r.x, y0, x0 - r.x, y1 - y0 }, j + 1);             /* left */
        black_free((HD_URECT){ x1, y0, r.x + r.w - x1, y1 - y0 }, j + 1);        /* right */
        return;
    }
    plane_black(r.x, r.y, r.w, r.h);
}

/* Under the lock: channel ch's old window painted black again at each of
 * k_stale_ms after it left it (a picture queued before the move may have
 * drawn there), but not where a window shows now: that part is its own. Only
 * the free parts, not all or nothing: a camera back from full screen
 * left a rectangle every tile overlaps, its late pictures stayed in the
 * display's frames and blinked through the empty tiles' holes. */
static void stale_one(int ch, long long now)
{
    chan_t *c = &g_ch[ch];
    if (!c->stale.w || now - c->stale_ms < k_stale_ms[c->stale_n]) return;
    black_free(c->stale, 0);
    if (++c->stale_n == STALE_PASSES) c->stale.w = 0;
}

/* Under the lock: every channel's pass that is due, and when the next one
 * is. Most of the time none is waiting, and the decoders' sends (every
 * picture of every camera) skip the scan of all the channels. */
static void stale_all(void)
{
    if (g_stale_next == STALE_NONE) return;
    long long now = now_ms(), next = STALE_NONE;
    if (now < g_stale_next) return;
    for (int ch = 0; ch < NVT_CH_MAX; ++ch) {
        stale_one(ch, now);
        const chan_t *c = &g_ch[ch];
        if (c->stale.w && c->stale_ms + k_stale_ms[c->stale_n] < next) next = c->stale_ms + k_stale_ms[c->stale_n];
    }
    g_stale_next = next;
}

/* Every channel's old window due (nvt_hal.h): from the UI's flushes too,
 * so a camera that stopped sending after its tile moved leaves no picture
 * behind. */
void nvt_stale_sweep(void)
{
    if (pthread_mutex_trylock(&g_lock) != 0) return;     /* busy: the next flush */
    stale_all();
    pthread_mutex_unlock(&g_lock);
}

int hal_dec_send(int ch, const vg_au_t *au)
{
    if (ch < 0 || ch >= NVT_CH_MAX || !au || !au->len) return -1;
    send_lock(ch);
    pthread_mutex_lock(&g_lock);
    chan_t *c = &g_ch[ch];
    if (!c->open || c->cap) {
        pthread_mutex_unlock(&g_lock);
        send_unlock(ch);
        return -1;
    }
    HD_VIDEODEC_SEND_LIST l;
    memset(&l, 0, sizeof l);
    l.path_id = c->dec;
    l.user_bs.p_bs_buf = (CHAR *)au->data;
    l.user_bs.bs_buf_size = (UINT32)au->len;
    /* every channel's places due, not only this one's: a camera that
     * stopped sending after its window moved (gone offline) has its later
     * passes run by the others' pictures, even with the UI idle */
    stale_all();
    if (c->past) {
        ++c->past_n;
    } else if (c->hide && !c->show_ms) {        /* its first picture, a live one */
        c->hide = 0;
        place(ch, 1);
        tiles_kick();
    }
    pthread_mutex_unlock(&g_lock);
    HD_RESULT r = hd_videodec_send_list(&l, 1, SEND_MS);
    send_unlock(ch);
    return r < 0 ? -1 : 0;
}

/* The window hidden while the decoder is given the past. It takes a
 * picture only when one of its DEC_JOBS jobs is free, so when the last has
 * been sent at most that many are left; libhdal does not count them for a
 * decoder bound to the display, so their time is worked out: at the pace
 * of those before them, and no less than the decoder's own (measured on
 * an NT98332: 17 ms for 2592x1944, 1.2 ms for 704x576). */
#define DEC_JOBS     8
#define DEC_PX_MS    300000
#define PAST_MAX_MS  500

void hal_dec_catch_up(int ch, int on)
{
    if (ch < 0 || ch >= NVT_CH_MAX) return;
    pthread_mutex_lock(&g_lock);
    chan_t *c = &g_ch[ch];
    long long now = now_ms();
    if (on && c->open && !c->cap) {
        c->past = 1;
        c->past_n = 0;
        c->past_ms = now;
        c->show_ms = 0;
        if (!c->hide) {
            c->hide = 1;
            place(ch, 0);
        }
    } else if (!on && c->past) {
        long long left = c->past_n < DEC_JOBS ? c->past_n : DEC_JOBS;
        long long own = left * c->w * c->h / DEC_PX_MS + 1;
        long long pace = c->past_n ? (now - c->past_ms) * left / c->past_n : 0;
        long long ms = own > pace ? own : pace;
        if (ms > PAST_MAX_MS) ms = PAST_MAX_MS;
        c->past = 0;
        c->show_ms = now + ms;
        fprintf(stderr, "novatek: CH%d: %u pictures of the past off the screen, shown in %lld ms\n", ch + 1, c->past_n,
                now - c->past_ms + ms);
        if (g_tq.running) {
            pthread_cond_signal(&g_tq.cond);
        } else {
            c->show_ms = 0;
            c->hide = 0;
            place(ch, 0);
        }
    }
    pthread_mutex_unlock(&g_lock);
}

/* After a reconnect: what the decoder holds of the last connection goes
 * (stopped and started again; the paths stay bound), so no old picture
 * comes after the new stream's first. */
void hal_dec_reset(int ch)
{
    if (ch < 0 || ch >= NVT_CH_MAX) return;
    send_lock(ch);
    pthread_mutex_lock(&g_lock);
    chan_t *c = &g_ch[ch];
    if (c->open && !c->cap) {
        hd_videodec_stop(c->dec);
        hd_videodec_start(c->dec);
    }
    pthread_mutex_unlock(&g_lock);
    send_unlock(ch);
}

void hal_dec_close(int ch)
{
    if (ch < 0 || ch >= NVT_CH_MAX) return;
    send_lock(ch);
    pthread_mutex_lock(&g_lock);
    if (!g_ch[ch].cap) dec_teardown(ch);    /* an analog input's live view is not a decoder */
    cap_unpark(ch);
    pthread_mutex_unlock(&g_lock);
    send_unlock(ch);
}


/* A picture decoded on the side (hal_decoder.h): a decoder path of
 * detection's range and user blocks, for the one keyframe (nvt_detect.c). */
int hal_dec_still(vg_codec_t codec, const vg_stream_info_t *si, const vg_au_t *key, unsigned shrink, int timeout_ms,
                  hal_pic_t *pic, char *why, size_t cap)
{
    return nvt_still(codec, si, key, shrink, timeout_ms, pic, why, cap);
}
void hal_dec_stats(hal_dec_stats_t *out)
{
    memset(out, 0, sizeof *out);
    pthread_mutex_lock(&g_lock);
    for (int ch = 0; ch < NVT_CH_MAX; ++ch) out->open += g_ch[ch].open && !g_ch[ch].cap;
    pthread_mutex_unlock(&g_lock);
    out->max = NVT_CH_MAX;
    out->heap_free = out->heap_total = -1;
}

/* ---- what this platform does not do yet --------------------------------------------- */

int hal_buzzer(int on) { (void)on; return -1; }
int hal_soc_temp(void) { return HAL_TEMP_NONE; }
/* No alarm outputs vigil knows on these boards: alarm_actions.out_gpios. */
int hal_alarm_outs(void) { return 0; }
int hal_alarm_out(int n, int on) { (void)n; (void)on; return -1; }

/* The sound (hal_audio.h): nvt_audio.c. */

/* ---- analog inputs (nvt_cap.c): live view lines and the HAL's capture calls ---------- */

#define CAP_LV_BUFS 4       /* a live view's capture pool keeps one of its count for the display */
#define CAP_RETRY_MS 30000
/* An input whose live view failed is tried again this long after, or as
 * soon as its camera changes or the mode does: each try opens, binds and
 * closes a display input, which re-lays the display, and every window
 * went dark for half a second at the core's retries (every 18 s, chip 1's
 * four inputs of an AHB8008R-LME-NVT failing to start). */
#define CAP_REFUSE_MS 600000


/* Input `in`'s live view into channel ch: videocap OUT(in, 0) -> videoproc
 * IN(ch, 0) -> videoout IN(0, ch), the capture at the input's picture,
 * the scaler placing it (place(): window, crop, black) as a decoder's.
 * Under the lock, the channel without a line. 0, -1. */
static int cap_make(int ch, int in)
{
    chan_t *c = &g_ch[ch];
    HD_RESULT r;
    const char *what = "videocap open";
    if ((r = hd_videocap_open(HD_VIDEOCAP_IN(in, 0), HD_VIDEOCAP_OUT(in, 0), &c->dec)) != HD_OK) goto bad;
    what = "videoproc open";
    if ((r = hd_videoproc_open(HD_VIDEOPROC_IN(ch, 0), HD_VIDEOPROC_OUT(ch, 0), &c->proc)) != HD_OK) {
        hd_videocap_close(c->dec);
        goto bad;
    }
    what = "videoout open";
    if ((r = hd_videoout_open(HD_VIDEOOUT_IN(0, ch), HD_VIDEOOUT_OUT(0, 0), &c->out)) != HD_OK) {
        hd_videocap_close(c->dec);
        hd_videoproc_close(c->proc);
        goto bad;
    }
    c->open = 1;
    c->cap = in + 1;
    HD_VIDEOCAP_PATH_CONFIG cc;
    memset(&cc, 0, sizeof cc);
    cc.data_pool[0].mode = HD_VIDEOCAP_POOL_ENABLE;
    cc.data_pool[0].ddr_id = DDR_ID0;
    cc.data_pool[0].counts = HD_VIDEOCAP_SET_COUNT(CAP_LV_BUFS, 0);
    for (int i = 1; i < HD_VIDEOCAP_MAX_DATA_TYPE; ++i) cc.data_pool[i].mode = HD_VIDEOCAP_POOL_DISABLE;
    what = "videocap PATH_CONFIG";
    if ((r = hd_videocap_set(c->dec, HD_VIDEOCAP_PARAM_PATH_CONFIG, &cc)) != HD_OK) goto undo;
    /* the input's own picture (its camera's: CVBS 960x576, 1080P halved
     * 960x1080, 720P whole 1280x720 in one 1080N Mode) */
    unsigned w = g_cap_w, h = g_cap_h, fps;
    nvt_cap_input(in, &w, &h, &fps);
    /* A picture over 1080N's (a whole 1080P12.5, 5M-N) shown at half its
     * width, scaled by the capture: what a tile shows of it, in the
     * live view's pools sized as 1080N's (nvt_cap_pools); the encoder
     * takes it whole. */
    if (nvt_cap_big() && (uint64_t)w * h > 960u * 1080u) w = ALIGN_CEIL(w / 2, 8);
    HD_VIDEOCAP_OUT co = { .dim = { w, h }, .pxlfmt = HD_VIDEO_PXLFMT_YUV420, .dir = HD_VIDEO_DIR_NONE,
                           .frc = HD_VIDEO_FRC_RATIO(1, 1) };
    what = "videocap OUT";
    if ((r = hd_videocap_set(c->dec, HD_VIDEOCAP_PARAM_OUT, &co)) != HD_OK) goto undo;
    HD_VIDEOPROC_DEV_CONFIG pc;
    memset(&pc, 0, sizeof pc);
    pc.data_pool[0].mode = HD_VIDEOPROC_POOL_ENABLE;
    pc.data_pool[0].counts = HD_VIDEOPROC_SET_COUNT(3, 0);
    pc.data_pool[1].mode = HD_VIDEOPROC_POOL_DISABLE;
    pc.data_pool[2].mode = HD_VIDEOPROC_POOL_DISABLE;
    pc.data_pool[3].mode = HD_VIDEOPROC_POOL_DISABLE;
    what = "scaler config";
    if ((r = hd_videoproc_set(c->proc, HD_VIDEOPROC_PARAM_DEV_CONFIG, &pc)) != HD_OK) goto undo;
    what = "bind";
    if ((r = hd_videocap_bind(HD_VIDEOCAP_OUT(in, 0), HD_VIDEOPROC_IN(ch, 0))) != HD_OK ||
        (r = hd_videoproc_bind(HD_VIDEOPROC_OUT(ch, 0), HD_VIDEOOUT_IN(0, ch))) != HD_OK)
        goto undo;
    c->codec = VG_CODEC_NONE;
    c->w = w;
    c->h = h;
    place(ch, 0);
    what = "capture start";
    if ((r = hd_videocap_start(c->dec)) != HD_OK) goto undo;
    return 0;
undo:
    dec_teardown(ch);
    goto said;
bad:
    c->dec = c->proc = c->out = 0;
said:
    fprintf(stderr, "novatek: input %d to CH%d: %s: %d\n", in + 1, ch + 1, what, (int)r);
    return -1;
}

/* A decoder (playback) closed on channel ch: the input it displaced back.
 * Under the lock. */
static void cap_unpark(int ch)
{
    chan_t *c = &g_ch[ch];
    int in = c->parked - 1;
    c->parked = 0;
    if (in < 0 || c->open || !g_in[in].on || g_in[in].ch != ch) return;
    if (cap_make(ch, in) < 0) fprintf(stderr, "novatek: input %d back to CH%d failed\n", in + 1, ch + 1);
}

/* An input's start, stop and remake at a new size, one at a time: a
 * remake pauses the encoder and starts it again with the session's
 * callback, which a stop in between would have left pointing at a
 * source already gone. Taken before send_lock and g_lock. */
static pthread_mutex_t g_cap_mu = PTHREAD_MUTEX_INITIALIZER;

/* ---- an input's camera changing its picture --------------------------------------------
 * afe_host's signal thread sets the input's chip and its VI channel to
 * the new camera's format (nvt_cap.c nvt_on_input) and tells cap_resized,
 * under its lock; this thread then makes the input's live view and
 * encoder again at the new size, outside it (g_lock is taken around
 * afe_host's calls, never the other way). */
static struct {
    pthread_mutex_t lock;
    pthread_cond_t  cond;
    pthread_t       thr;
    int             running, stop;
    unsigned        pending;        /* bit in */
} g_rs = { .lock = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER };

static void cap_resized(int in)
{
    __atomic_store_n(&g_in_changed[in], 1, __ATOMIC_RELAXED);
    pthread_mutex_lock(&g_rs.lock);
    g_rs.pending |= 1u << in;
    pthread_cond_signal(&g_rs.cond);
    pthread_mutex_unlock(&g_rs.lock);
}

/* Input `in`'s lines again at its picture now: the encoder stopped, the
 * live view made again in its channel (where it is shown, not parked
 * under playback), then the encoder again, whose new stream size the
 * channel follows. Both paths of the input's capture are down together:
 * one remade beside the other running stalled the running one. */
static void cap_remake(int in)
{
    pthread_mutex_lock(&g_cap_mu);
    hal_cap_cb cb;
    void *user;
    int enc = nvt_cap_enc_pause(in, &cb, &user);
    pthread_mutex_lock(&g_lock);
    int ch = g_in[in].on ? g_in[in].ch : -1;
    pthread_mutex_unlock(&g_lock);
    if (ch >= 0) {
        send_lock(ch);
        pthread_mutex_lock(&g_lock);
        /* Shown there, or meant to be and not yet made (a remake before
         * that failed): made again at the new size; parked under
         * playback it comes back when the decoder closes. */
        chan_t *c = &g_ch[ch];
        if (g_in[in].on && g_in[in].ch == ch && c->parked != in + 1 && (c->cap == in + 1 || !c->open)) {
            dec_teardown(ch);
            if (cap_make(ch, in) < 0)
                fprintf(stderr, "novatek: input %d: live view at its new size failed: tried again when its camera changes\n",
                        in + 1);
        }
        pthread_mutex_unlock(&g_lock);
        send_unlock(ch);
    }
    /* g_cap_mu held from the pause: a stop in between waited, so the
     * callback and its user are still the session's */
    if (enc && nvt_cap_enc_start(in, cb, user) < 0)
        fprintf(stderr, "novatek: input %d: encoder at its new size failed\n", in + 1);
    pthread_mutex_unlock(&g_cap_mu);
}

static void *cap_resize_main(void *arg)
{
    vg_thread_name("cap-resize");
    (void)arg;
    pthread_mutex_lock(&g_rs.lock);
    while (!g_rs.stop) {
        if (!g_rs.pending) {
            pthread_cond_wait(&g_rs.cond, &g_rs.lock);
            continue;
        }
        unsigned todo = g_rs.pending;
        g_rs.pending = 0;
        pthread_mutex_unlock(&g_rs.lock);
        for (int in = 0; in < NVT_CAP_IN_MAX; ++in)
            if (todo & (1u << in)) cap_remake(in);
        pthread_mutex_lock(&g_rs.lock);
    }
    pthread_mutex_unlock(&g_rs.lock);
    return NULL;
}

static void cap_resize_start(void)
{
    nvt_cap_on_resize(cap_resized);
    pthread_mutex_lock(&g_rs.lock);
    if (!g_rs.running) {
        g_rs.stop = 0;
        g_rs.pending = 0;
        g_rs.running = pthread_create(&g_rs.thr, NULL, cap_resize_main, NULL) == 0;
    }
    pthread_mutex_unlock(&g_rs.lock);
}

static void cap_resize_stop(void)
{
    nvt_cap_on_resize(NULL);
    pthread_mutex_lock(&g_rs.lock);
    int run = g_rs.running;
    g_rs.stop = 1;
    pthread_cond_signal(&g_rs.cond);
    pthread_mutex_unlock(&g_rs.lock);
    if (run) pthread_join(g_rs.thr, NULL);
    g_rs.running = 0;
}

/* The chips and the capture host up for the mode in force, once. Under
 * the lock. */
static int cap_pipe_up(void)
{
    if (g_cap_up) return 0;
    /* Each input's channel asks again a second after a refusal: one try
     * for all of them a while, not a set-up of the chips per channel per
     * second. */
    static long long failed_ms;
    if (failed_ms && now_ms() - failed_ms < CAP_RETRY_MS) return -1;
    hal_run_mode_t m = g_run;
    if (m.analog < 1) {                 /* no mode told: every input at the platform's format */
        m.analog = g_budget.analog_inputs;
        m.afmt = g_budget.analog_fmt;
    }
    if (nvt_cap_up(&m, &g_cap_w, &g_cap_h, &g_cap_fps) < 0) {
        fprintf(stderr, "novatek: the analog inputs did not come up: tried again in %d s\n", CAP_RETRY_MS / 1000);
        nvt_cap_down();
        failed_ms = now_ms();
        return -1;
    }
    failed_ms = 0;
    g_cap_up = 1;
    cap_resize_start();
    return 0;
}

static void cap_stop(int in);

int hal_cap_start(int in, int ch, hal_cap_cb cb, void *user)
{
    if (in < 0 || in >= NVT_CAP_IN_MAX || ch < 0 || ch >= NVT_CH_MAX || !cb) return -1;
    pthread_mutex_lock(&g_cap_mu);
    send_lock(ch);
    pthread_mutex_lock(&g_lock);
    int rc = -1;
    if (!g_up || !g_caps.capture || in >= g_caps.capture) {
        fprintf(stderr, "novatek: capture:%d refused: %d analog inputs here\n", in, g_caps.capture);
    } else if (g_run.analog > 0 && in >= g_run.analog) {
        fprintf(stderr, "novatek: capture:%d refused: the mode has %d analog inputs\n", in, g_run.analog);
    } else if (g_in[in].on) {
        fprintf(stderr, "novatek: capture:%d is shown in CH%d already\n", in, g_in[in].ch + 1);
    } else if (g_in[in].failed_ms && !__atomic_exchange_n(&g_in_changed[in], 0, __ATOMIC_RELAXED) &&
               now_ms() - g_in[in].failed_ms < CAP_REFUSE_MS) {
        /* failed before, nothing changed since: not again yet (CAP_REFUSE_MS) */
    } else if (cap_pipe_up() == 0) {
        chan_t *c = &g_ch[ch];
        if (c->open && !c->cap) {       /* a decoder (playback) has it: back when it closes */
            c->parked = in + 1;
            rc = 0;
        } else {
            dec_teardown(ch);
            rc = cap_make(ch, in);
            if (rc < 0) fprintf(stderr, "novatek: input %d: tried again in %d min, or when its camera changes\n",
                                in + 1, CAP_REFUSE_MS / 60000);
        }
        g_in[in].failed_ms = rc == 0 ? 0 : now_ms();
        if (rc == 0) {
            g_in[in].on = 1;
            g_in[in].ch = ch;
        }
    }
    pthread_mutex_unlock(&g_lock);
    send_unlock(ch);
    if (rc == 0 && nvt_cap_enc_start(in, cb, user) < 0) {
        cap_stop(in);
        /* refused for CAP_REFUSE_MS as a live view that failed is: each
         * try made the live view and took it down, and every window blinked */
        pthread_mutex_lock(&g_lock);
        g_in[in].failed_ms = now_ms();
        pthread_mutex_unlock(&g_lock);
        fprintf(stderr, "novatek: input %d: tried again in %d min, or when its camera changes\n", in + 1,
                CAP_REFUSE_MS / 60000);
        rc = -1;
    }
    pthread_mutex_unlock(&g_cap_mu);
    return rc < 0 ? -1 : 0;
}

/* Under g_cap_mu. */
static void cap_stop(int in)
{
    nvt_cap_enc_stop(in);
    pthread_mutex_lock(&g_lock);
    int ch = g_in[in].on ? g_in[in].ch : -1;
    g_in[in].on = 0;
    pthread_mutex_unlock(&g_lock);
    if (ch < 0) return;
    send_lock(ch);
    pthread_mutex_lock(&g_lock);
    if (g_ch[ch].cap == in + 1) dec_teardown(ch);
    if (g_ch[ch].parked == in + 1) g_ch[ch].parked = 0;
    pthread_mutex_unlock(&g_lock);
    send_unlock(ch);
}

void hal_cap_stop(int in)
{
    if (in < 0 || in >= NVT_CAP_IN_MAX) return;
    pthread_mutex_lock(&g_cap_mu);
    cap_stop(in);
    pthread_mutex_unlock(&g_cap_mu);
}

int hal_cap_signal(int in)
{
    hal_cap_status_t st;
    afe_host_status(in, &st);
    return st.known ? st.signal : nvt_cap_enc_active(in);
}

void hal_cap_status(int in, hal_cap_status_t *st) { afe_host_status(in, st); }
/* Not yet (docs/platforms/novatek.md, "Plan"): the sub-stream and the
 * input's JPEG. */
int  hal_cap_sub_start(int in, hal_cap_cb cb, void *user) { (void)in, (void)cb, (void)user; return -1; }
void hal_cap_sub_stop(int in) { (void)in; }
/* No sub-stream encoder here: the main one only. */
int  hal_cap_force_idr(int in, int sub) { return sub ? -1 : nvt_cap_enc_idr(in); }
int  hal_cap_jpeg(int in, unsigned char **jpeg, size_t *len, int timeout_ms)
{
    (void)in, (void)timeout_ms;
    *jpeg = NULL;
    *len = 0;
    return -1;
}
/* The decoder chips' (afe_host.c); nothing where there are none. */
unsigned hal_analog_caps(int in) { return afe_host_analog_caps(in); }
unsigned hal_coax_cmds(int in) { return afe_host_coax_cmds(in); }
int hal_coax_protocol(int in, const char *proto, char *now, unsigned cap)
{
    return afe_host_coax_protocol(in, proto, now, cap);
}
int  hal_coax_send(int in, int cmd) { return afe_host_coax_send(in, cmd); }
int  hal_pic_set(int in, int which, int value) { return afe_host_pic_set(in, which, value); }
unsigned hal_signal_caps(int in) { return afe_host_signal_caps(in); }
int  hal_signal_now(int in) { return afe_host_signal_now(in); }
int  hal_signal_set(int in, int sig) { return afe_host_signal_set(in, sig); }

void hal_mode_set(const hal_run_mode_t *m)
{
    if (!m) return;
    pthread_mutex_lock(&g_lock);
    g_run = *m;
    if (g_run.analog > NVT_CAP_IN_MAX) g_run.analog = NVT_CAP_IN_MAX;
    for (int in = 0; in < NVT_CAP_IN_MAX; ++in) g_in[in].failed_ms = 0;     /* a new mode: all tried */
    pthread_mutex_unlock(&g_lock);
}

/* ---- the video encoder unit, shared ------------------------------------------------- */

static pthread_mutex_t g_venc_lock = PTHREAD_MUTEX_INITIALIZER;
static int             g_venc_users;

int nvt_venc_get(void)
{
    pthread_mutex_lock(&g_venc_lock);
    HD_RESULT r = g_venc_users ? HD_OK : hd_videoenc_init();
    if (r == HD_OK) ++g_venc_users;
    else fprintf(stderr, "novatek: hd_videoenc_init: %d\n", (int)r);
    pthread_mutex_unlock(&g_venc_lock);
    return r == HD_OK ? 0 : -1;
}

void nvt_venc_put(void)
{
    pthread_mutex_lock(&g_venc_lock);
    if (g_venc_users > 0 && --g_venc_users == 0) hd_videoenc_uninit();
    pthread_mutex_unlock(&g_venc_lock);
}

/* ---- the zero channel's stream (hal_zero.h) ------------------------------------------- */

/*
 * The screen as the monitor shows it, the video plane and the UI mixed:
 * LCD310's write-back of the desktop, scaled to the stream's size, into a
 * frame of ours (HD_VIDEOOUT_PARAM_WRITEBACK_BUF, a get on the display's
 * control path: the open libhdal since its write-back, through the
 * driver's write-back jobs), that frame pushed into an H.264 / H.265
 * encoder path of its own (hd_videoenc_push_in_buf, nothing bound) and its
 * bitstream pulled, at the stream's rate, from a thread. The CPU copies
 * nothing but the access unit. Each write-back waits for the display's
 * next frame end (at most two frames).
 *
 * A library or driver without the write-back refuses the first one: the
 * stream does not start, and the caps say so from then on (the Console
 * stays on its pictures). The encoder's reference frames come from
 * ENC_REF_POOL, sized for 1920x1080 where the HDAL memory has room for
 * it, else for 1280x720 (pools_init).
 */
/* The display's write-back is at most 1920x1080 (LCD310's WB_SIZE) and
 * scales down only: asked for more than the screen, the stream's picture
 * came out garbled (NT98332 board, 1920x1080 from a 1280x720 screen), so
 * the screen's size bounds it too (zs_max). 8-aligned so 1080 lines are
 * a size. The encoder itself takes more. */
#define ZS_ALIGN    8
#define ZS_GOP_S    2

typedef struct {
    HD_COMMON_MEM_VB_BLK blk;
    uintptr_t              pa;
    uint8_t             *va;            /* uncached */
    UINT32               size;
} nvt_blk_t;

static struct {
    pthread_mutex_t lock;           /* below; taken before g_lock, never under it */
    int             on, venc_init;
    int             stop;           /* written and read with __atomic: the worker reads it unlocked */
    pthread_t       th;
    hal_zero_cfg_t  cfg;
    hal_cap_cb      cb;
    void           *user;
    HD_PATH_ID      enc, ctrl;
    nvt_blk_t       fr, bs;
    uint8_t        *au;             /* the access unit put together */
    size_t          au_cap;
    char            refused[160];   /* the write-back refused: why, for the caps */
} g_z = { .lock = PTHREAD_MUTEX_INITIALIZER };

/* The largest stream: the write-back's, no larger than the encoder's
 * reference pool, and no larger than the desktop the display shows (the
 * planes' size read back from it: a display set up by an earlier run keeps
 * its own mode, whatever was asked for). */
static void zs_max(unsigned *w, unsigned *h)
{
    pthread_mutex_lock(&g_lock);
    unsigned mw = g_pw ? g_pw : g_mode.w, mh = g_ph ? g_ph : g_mode.h;
    unsigned pw = g_zs_pool_w, ph = g_zs_pool_h;    /* 1920x1080 at most: the write-back's */
    pthread_mutex_unlock(&g_lock);
    *w = mw && mw < pw ? mw : pw;
    *h = mh && mh < ph ? mh : ph;
}

void hal_zero_caps(hal_zero_caps_t *c)
{
    memset(c, 0, sizeof *c);
    pthread_mutex_lock(&g_z.lock);
    c->stream = !g_z.refused[0];
    c->why = g_z.refused[0] ? g_z.refused : "";
    c->jpeg = 1;                    /* refused at the first picture: kvm.c encodes in software from then on */
    pthread_mutex_unlock(&g_z.lock);
    zs_max(&c->max_w, &c->max_h);
    c->align = ZS_ALIGN;
    c->codecs = 1u << VG_CODEC_H264 | 1u << VG_CODEC_H265;
}

static int blk_get(nvt_blk_t *b, UINT32 size)
{
    b->size = (UINT32)ALIGN_CEIL(size, 4096);
    b->blk = hd_common_mem_get_block(HD_COMMON_MEM_USER_BLK, b->size, DDR_ID0);
    if (b->blk == HD_COMMON_MEM_VB_INVALID_BLK) return -1;
    b->pa = hd_common_mem_blk2pa(b->blk);
    b->va = b->pa ? hd_common_mem_mmap(HD_COMMON_MEM_MEM_TYPE_NONCACHE, b->pa, b->size) : NULL;
    if (!b->va) {
        hd_common_mem_release_block(b->blk);
        b->blk = HD_COMMON_MEM_VB_INVALID_BLK;
        return -1;
    }
    return 0;
}

static void blk_put(nvt_blk_t *b)
{
    if (b->va) hd_common_mem_munmap(b->va, b->size);
    if (b->blk != HD_COMMON_MEM_VB_INVALID_BLK && b->size) hd_common_mem_release_block(b->blk);
    *b = (nvt_blk_t){ .blk = HD_COMMON_MEM_VB_INVALID_BLK };
}

/* The display written back into g_z.fr: 0, or the HDAL result. */
static HD_RESULT zs_writeback(HD_VIDEO_FRAME *f)
{
    memset(f, 0, sizeof *f);
    f->sign = MAKEFOURCC('V', 'F', 'R', 'M');
    f->ddr_id = DDR_ID0;
    f->pxlfmt = HD_VIDEO_PXLFMT_YUV420;
    f->dim.w = g_z.cfg.w;
    f->dim.h = g_z.cfg.h;
    f->phy_addr[0] = g_z.fr.pa;
    f->blk = g_z.fr.blk;
    return hd_videoout_get(g_z.ctrl, HD_VIDEOOUT_PARAM_WRITEBACK_BUF, f);
}

/* A keyframe: an IDR (H.264 5) or IRAP (H.265 16..23) slice in the AU. */
static int au_key(const uint8_t *p, size_t n, vg_codec_t codec)
{
    for (size_t i = 0; i + 3 < n; ++i) {
        if (p[i] || p[i + 1] || p[i + 2] != 1) continue;
        unsigned t = codec == VG_CODEC_H265 ? (p[i + 3] >> 1) & 0x3f : p[i + 3] & 0x1f;
        if (codec == VG_CODEC_H265 ? t >= 16 && t <= 23 : t == 5) return 1;
        i += 2;
    }
    return 0;
}

/* One picture: written back, encoded, handed over. 0, -1 (the HDAL step logged once each). */
static int zs_one(unsigned *told)
{
    HD_VIDEO_FRAME f;
    HD_RESULT r = zs_writeback(&f);
    if (r != HD_OK) {
        if (!(*told & 1)) fprintf(stderr, "novatek: zero channel: write-back: %d\n", (int)r);
        *told |= 1;
        return -1;
    }
    HD_VIDEOENC_BS b;
    memset(&b, 0, sizeof b);
    b.ddr_id = DDR_ID0;
    b.video_pack[0].phy_addr = g_z.bs.pa;
    b.video_pack[0].size = g_z.bs.size;
    b.blk = g_z.bs.blk;
    f.timestamp = hd_gettime_us();
    r = hd_videoenc_push_in_buf(g_z.enc, &f, &b, 1000);
    if (r == HD_OK) {
        memset(&b, 0, sizeof b);
        r = hd_videoenc_pull_out_buf(g_z.enc, &b, 1000);
    }
    if (r != HD_OK) {
        if (!(*told & 2)) fprintf(stderr, "novatek: zero channel: encode: %d\n", (int)r);
        *told |= 2;
        return -1;
    }
    size_t n = 0;
    for (UINT32 i = 0; i < b.pack_num && i < VENC_BS_PACK_MAX; ++i) {
        uintptr_t pa = b.video_pack[i].phy_addr;
        UINT32 len = b.video_pack[i].size;
        if (pa < g_z.bs.pa || pa - g_z.bs.pa + len > g_z.bs.size || n + len > g_z.au_cap) {
            if (!(*told & 4))
                fprintf(stderr, "novatek: zero channel: a bitstream pack at %#lx + %u, outside its buffer\n",
                        (unsigned long)pa, (unsigned)len);
            *told |= 4;
            n = 0;
            break;
        }
        memcpy(g_z.au + n, g_z.bs.va + (pa - g_z.bs.pa), len);
        n += len;
    }
    hd_videoenc_release_out_buf(g_z.enc, &b);
    if (!n) return -1;
    vg_au_t au = { g_z.cfg.codec, g_z.au, n, (uint64_t)f.timestamp, au_key(g_z.au, n, g_z.cfg.codec), 0 };
    g_z.cb(g_z.user, &au);
    return 0;
}

static void *zs_thread(void *arg)
{
    vg_thread_name("zero-stream");
    (void)arg;
    unsigned told = 0;
    long long step = 1000 / (long long)g_z.cfg.fps, next = now_ms();
    unsigned fails = 0;
    long long t0 = now_ms();
    int asked_key = 0;
    while (!__atomic_load_n(&g_z.stop, __ATOMIC_ACQUIRE)) {
        long long t = now_ms();
        if (t < next) {
            struct timespec ts = { 0, (long)(next - t) * 1000000L };
            nanosleep(&ts, NULL);
            continue;
        }
        next = next + step > t ? next + step : t + step;     /* late: no catching up */
        /* A keyframe asked half a second in: the first one may have gone
         * before the stream's taker was listening (hal_zero_start returns
         * after the worker starts), and the next would be a GOP away. */
        if (!asked_key && t - t0 >= 500) {
            HD_H26XENC_REQUEST_IFRAME rq = { .enable = TRUE };
            hd_videoenc_set(g_z.enc, HD_VIDEOENC_PARAM_OUT_REQUEST_IFRAME, &rq);
            asked_key = 1;
        }
        if (zs_one(&told) == 0) {
            /* Back after a silence: a keyframe at once, for whoever waits. */
            if (fails >= 3 * g_z.cfg.fps) {
                HD_H26XENC_REQUEST_IFRAME rq = { .enable = TRUE };
                hd_videoenc_set(g_z.enc, HD_VIDEOENC_PARAM_OUT_REQUEST_IFRAME, &rq);
                fprintf(stderr, "novatek: zero channel: pictures again\n");
            }
            fails = 0;
            continue;
        }
        /* Three seconds of nothing: said once (with the failing step, each
         * logged once since), and said again when pictures come back. The
         * encoder is not torn down here: how HDAL takes a restart of a
         * pushed encoder has not run anywhere yet. */
        if (++fails == 3 * g_z.cfg.fps) {
            fprintf(stderr, "novatek: zero channel: no picture for 3 s\n");
            told = 0;
        }
    }
    return NULL;
}

static void zs_down(void)
{
    if (g_z.enc) hd_videoenc_close(g_z.enc);
    if (g_z.ctrl) hd_videoout_close(g_z.ctrl);
    g_z.enc = g_z.ctrl = 0;
    blk_put(&g_z.fr);
    blk_put(&g_z.bs);
    free(g_z.au);
    g_z.au = NULL;
    g_z.au_cap = 0;
}

/* The encoder path at cfg: 0, or -1 with why. */
static int zs_enc_up(const hal_zero_cfg_t *cfg, char *why, size_t cap)
{
    HD_VIDEO_CODEC codec = cfg->codec == VG_CODEC_H265 ? HD_CODEC_TYPE_H265 : HD_CODEC_TYPE_H264;
    const char *step = "init";
    HD_RESULT r = HD_OK;
    if (!g_z.venc_init && (r = nvt_venc_get() == 0 ? HD_OK : HD_ERR_NG) == HD_OK) g_z.venc_init = 1;
    if (r == HD_OK) step = "open", r = hd_videoenc_open(HD_VIDEOENC_IN(0, 0), HD_VIDEOENC_OUT(0, 0), &g_z.enc);
    if (r != HD_OK) g_z.enc = 0;
    HD_VIDEOENC_PATH_CONFIG pc;
    memset(&pc, 0, sizeof pc);
    pc.max_mem.codec_type = codec;
    pc.max_mem.max_dim.w = cfg->w;
    pc.max_mem.max_dim.h = cfg->h;
    pc.max_mem.bitrate = cfg->kbps * 1024;
    pc.max_mem.enc_buf_ms = 3000;
    pc.data_pool[0].mode = HD_VIDEOENC_POOL_ENABLE;
    pc.data_pool[0].ddr_id = DDR_ID0;
    pc.data_pool[0].counts = HD_VIDEOENC_SET_COUNT(3, 0);
    pc.data_pool[0].max_counts = HD_VIDEOENC_SET_COUNT(3, 0);
    for (int i = 1; i < HD_VIDEOENC_MAX_DATA_TYPE; ++i) pc.data_pool[i].mode = HD_VIDEOENC_POOL_DISABLE;
    if (r == HD_OK) step = "PATH_CONFIG", r = hd_videoenc_set(g_z.enc, HD_VIDEOENC_PARAM_PATH_CONFIG, &pc);
    HD_VIDEOENC_IN in = { .dim = { cfg->w, cfg->h }, .pxl_fmt = HD_VIDEO_PXLFMT_YUV420 };
    if (r == HD_OK) step = "IN", r = hd_videoenc_set(g_z.enc, HD_VIDEOENC_PARAM_IN, &in);
    HD_VIDEOENC_OUT out;
    memset(&out, 0, sizeof out);
    out.codec_type = codec;
    out.h26x.gop_num = cfg->fps * ZS_GOP_S;
    out.h26x.profile = codec == HD_CODEC_TYPE_H265 ? HD_H265E_MAIN_PROFILE : HD_H264E_HIGH_PROFILE;
    out.h26x.level_idc = codec == HD_CODEC_TYPE_H265 ? HD_H265E_LEVEL_4_1 : HD_H264E_LEVEL_4_1;
    out.h26x.entropy_mode = codec == HD_CODEC_TYPE_H265 ? HD_H265E_CABAC_CODING : HD_H264E_CABAC_CODING;
    if (r == HD_OK) step = "OUT_ENC_PARAM", r = hd_videoenc_set(g_z.enc, HD_VIDEOENC_PARAM_OUT_ENC_PARAM, &out);
    HD_H26XENC_RATE_CONTROL rc;
    memset(&rc, 0, sizeof rc);
    rc.rc_mode = HD_RC_MODE_CBR;
    rc.cbr.bitrate = cfg->kbps * 1024;
    rc.cbr.frame_rate_base = cfg->fps;
    rc.cbr.frame_rate_incr = 1;
    rc.cbr.init_i_qp = rc.cbr.init_p_qp = 26;
    rc.cbr.min_i_qp = rc.cbr.min_p_qp = 10;
    rc.cbr.max_i_qp = rc.cbr.max_p_qp = 45;
    rc.cbr.static_time = 4;
    if (r == HD_OK) step = "OUT_RATE_CONTROL", r = hd_videoenc_set(g_z.enc, HD_VIDEOENC_PARAM_OUT_RATE_CONTROL, &rc);
    if (r != HD_OK) {
        snprintf(why, cap, "the encoder (%s %ux%u): %s %d", codec == HD_CODEC_TYPE_H265 ? "H.265" : "H.264", cfg->w,
                 cfg->h, step, (int)r);
        return -1;
    }
    return 0;
}

int hal_zero_start(const hal_zero_cfg_t *cfg, hal_cap_cb cb, void *user, char *why, size_t cap)
{
    unsigned mw, mh;
    zs_max(&mw, &mh);
    if (!cfg || !cb || cfg->w < 64 || cfg->h < 64 || cfg->w > mw || cfg->h > mh || cfg->w % ZS_ALIGN ||
        cfg->h % ZS_ALIGN || !cfg->fps || cfg->fps > 60 || !cfg->kbps) {
        snprintf(why, cap, "at most %ux%u (the screen's size and the encoder's memory), each a multiple of %d, "
                 "1..60 fps, here", mw, mh, ZS_ALIGN);
        return -1;
    }
    pthread_mutex_lock(&g_lock);
    int up = g_up;
    pthread_mutex_unlock(&g_lock);
    pthread_mutex_lock(&g_z.lock);
    if (g_z.on || !up || g_z.refused[0]) {
        snprintf(why, cap, "%s", g_z.on ? "running already" : !up ? "the display is not up" : g_z.refused);
        pthread_mutex_unlock(&g_z.lock);
        return -1;
    }
    g_z.cfg = *cfg;
    g_z.cb = cb;
    g_z.user = user;
    g_z.fr = g_z.bs = (nvt_blk_t){ .blk = HD_COMMON_MEM_VB_INVALID_BLK };
    g_z.au_cap = ALIGN_CEIL((size_t)cfg->w * cfg->h, 4096) > 1024 * 1024 ? ALIGN_CEIL((size_t)cfg->w * cfg->h, 4096)
                                                                           : 1024 * 1024;
    HD_RESULT r = hd_videoout_open(0, (HD_OUT_ID)HD_VIDEOOUT_0_CTRL, &g_z.ctrl);
    if (r != HD_OK) {
        g_z.ctrl = 0;
        snprintf(why, cap, "the display's control path: %d", (int)r);
        goto fail;
    }
    if (blk_get(&g_z.fr, cfg->w * cfg->h * 3 / 2) < 0 || blk_get(&g_z.bs, (UINT32)g_z.au_cap) < 0 ||
        !(g_z.au = malloc(g_z.au_cap))) {
        snprintf(why, cap, "no memory for the written-back picture and the bitstream (user blocks)");
        goto fail;
    }
    /* The runtime check: a library or driver without the write-back refuses it now, once for all. */
    HD_VIDEO_FRAME f;
    if ((r = zs_writeback(&f)) != HD_OK) {
        /* Not there at all (a library or driver without it): said in the
         * caps for good. Any other failure is this start's: tried again
         * at the next. */
        if (r == HD_ERR_NOT_SUPPORT || r == HD_ERR_SYS) {
            snprintf(g_z.refused, sizeof g_z.refused,
                     "the display is not written back here (HD_VIDEOOUT_PARAM_WRITEBACK_BUF: %d)", (int)r);
            snprintf(why, cap, "%s", g_z.refused);
            fprintf(stderr, "novatek: zero channel: %s: the Console keeps its pictures\n", g_z.refused);
        } else {
            snprintf(why, cap, "the display's write-back failed (%d): tried again at the next start", (int)r);
        }
        goto fail;
    }
    if (zs_enc_up(cfg, why, cap) < 0) goto fail;
    __atomic_store_n(&g_z.stop, 0, __ATOMIC_RELEASE);
    if (pthread_create(&g_z.th, NULL, zs_thread, NULL) != 0) {
        snprintf(why, cap, "no thread");
        goto fail;
    }
    g_z.on = 1;
    pthread_mutex_unlock(&g_z.lock);
    fprintf(stderr, "novatek: zero channel: display write-back %ux%u (video and UI) -> videoenc %s %u fps %u kbit/s\n",
            cfg->w, cfg->h, cfg->codec == VG_CODEC_H265 ? "H.265" : "H.264", cfg->fps, cfg->kbps);
    return 0;
fail:
    zs_down();
    pthread_mutex_unlock(&g_z.lock);
    return -1;
}

/* The stream stopped and the encoder unit let go: before HDAL itself. */
static void zs_shutdown(void)
{
    hal_zero_stop();
    pthread_mutex_lock(&g_z.lock);
    if (g_z.venc_init) nvt_venc_put();
    g_z.venc_init = 0;
    pthread_mutex_unlock(&g_z.lock);
}

void hal_zero_stop(void)
{
    pthread_mutex_lock(&g_z.lock);
    if (!g_z.on) {
        pthread_mutex_unlock(&g_z.lock);
        return;
    }
    __atomic_store_n(&g_z.stop, 1, __ATOMIC_RELEASE);
    pthread_join(g_z.th, NULL);
    zs_down();
    g_z.on = 0;
    pthread_mutex_unlock(&g_z.lock);
    fprintf(stderr, "novatek: zero channel: stream stopped\n");
}

int hal_zero_push(const hal_pic_t *pic)
{
    (void)pic;
    return -1;                          /* the stream reads the output back itself, or there is none */
}

/* ---- the zero channel's JPEG encoder (hal_zero.h) ------------------------------------ */

/*
 * The Console's whole pictures (kvm.c) through videoenc's JPEG: a path of
 * its own (videoenc 0, path 1), set up for the size asked, each picture
 * copied into a user block as the encoder takes 4:2:0 (Y, then the chroma
 * interleaved Cr first, as everywhere on these chips), pushed, its JPEG
 * pulled. The samples are encoded as given (full range from kvm.c).
 */
#define ZJ_PATH     1
#define ZJ_ALIGN    16              /* the encoder's (as the stream's); a macroblock */
/* NA51068's JPEG encoder (FTMCP100) reads its picture only in 16x16
 * macroblock tiles (HD_VIDEO_PXLFMT_YUV420_MB; its kflow_videoenc refuses
 * a raster YUV420 job, which the pull then reports as HD_ERR_NG): a
 * macroblock is 256 bytes of luma, its 16 rows in order, and at w x h on
 * its 128 bytes of chroma pairs, 8 rows of 16, both in raster order of
 * the macroblocks. */
#if NVT_NA51068
#define ZJ_FMT      HD_VIDEO_PXLFMT_YUV420_MB
#else
#define ZJ_FMT      HD_VIDEO_PXLFMT_YUV420
#endif

static struct {
    int        up;
    unsigned   w, h;
    int        quality;
    HD_PATH_ID enc;
    nvt_blk_t  fr, bs;              /* fr mapped cached (written, then flushed); bs uncached */
} g_j = { .fr = { .blk = HD_COMMON_MEM_VB_INVALID_BLK }, .bs = { .blk = HD_COMMON_MEM_VB_INVALID_BLK } };

void hal_zero_jpeg_release(void)
{
    if (g_j.enc) hd_videoenc_close(g_j.enc);
    g_j.enc = 0;
    if (g_j.fr.va) {                /* blk_put unmaps what it mapped: the same size either way */
        hd_common_mem_munmap(g_j.fr.va, g_j.fr.size);
        g_j.fr.va = NULL;
    }
    blk_put(&g_j.fr);
    blk_put(&g_j.bs);
    g_j.up = 0;
}

static int zj_up(unsigned w, unsigned h, int quality)
{
    hal_zero_jpeg_release();
    pthread_mutex_lock(&g_z.lock);
    HD_RESULT r = HD_OK;
    if (!g_z.venc_init && (r = nvt_venc_get() == 0 ? HD_OK : HD_ERR_NG) == HD_OK) g_z.venc_init = 1;
    pthread_mutex_unlock(&g_z.lock);
    if (r == HD_OK) r = hd_videoenc_open(HD_VIDEOENC_IN(0, ZJ_PATH), HD_VIDEOENC_OUT(0, ZJ_PATH), &g_j.enc);
    if (r != HD_OK) {
        g_j.enc = 0;
        fprintf(stderr, "novatek: JPEG encoder: open %d\n", (int)r);
        return -1;
    }
    HD_VIDEOENC_PATH_CONFIG pc;
    memset(&pc, 0, sizeof pc);
    pc.max_mem.codec_type = HD_CODEC_TYPE_JPEG;
    pc.max_mem.max_dim.w = w;
    pc.max_mem.max_dim.h = h;
    pc.max_mem.bitrate = 8 * 1024 * 1024;
    pc.max_mem.enc_buf_ms = 1000;
    pc.data_pool[0].mode = HD_VIDEOENC_POOL_ENABLE;
    pc.data_pool[0].ddr_id = DDR_ID0;
    pc.data_pool[0].counts = HD_VIDEOENC_SET_COUNT(3, 0);
    pc.data_pool[0].max_counts = HD_VIDEOENC_SET_COUNT(3, 0);
    for (int i = 1; i < HD_VIDEOENC_MAX_DATA_TYPE; ++i) pc.data_pool[i].mode = HD_VIDEOENC_POOL_DISABLE;
    HD_VIDEOENC_IN in = { .dim = { w, h }, .pxl_fmt = ZJ_FMT };
    HD_VIDEOENC_OUT out;
    memset(&out, 0, sizeof out);
    out.codec_type = HD_CODEC_TYPE_JPEG;
    out.jpeg.image_quality = (UINT32)quality;
    const char *step = "PATH_CONFIG";
    r = hd_videoenc_set(g_j.enc, HD_VIDEOENC_PARAM_PATH_CONFIG, &pc);
    if (r == HD_OK) step = "IN", r = hd_videoenc_set(g_j.enc, HD_VIDEOENC_PARAM_IN, &in);
    if (r == HD_OK) step = "OUT_ENC_PARAM", r = hd_videoenc_set(g_j.enc, HD_VIDEOENC_PARAM_OUT_ENC_PARAM, &out);
    if (r != HD_OK) {
        fprintf(stderr, "novatek: JPEG encoder %ux%u: %s %d\n", w, h, step, (int)r);
        hal_zero_jpeg_release();
        return -1;
    }
    /* the picture: a cached mapping, flushed before each push */
    g_j.fr.size = (UINT32)ALIGN_CEIL((size_t)w * h * 3 / 2, 4096);
    g_j.fr.blk = hd_common_mem_get_block(HD_COMMON_MEM_USER_BLK, g_j.fr.size, DDR_ID0);
    if (g_j.fr.blk != HD_COMMON_MEM_VB_INVALID_BLK) g_j.fr.pa = hd_common_mem_blk2pa(g_j.fr.blk);
    if (g_j.fr.pa) g_j.fr.va = hd_common_mem_mmap(HD_COMMON_MEM_MEM_TYPE_CACHE, g_j.fr.pa, g_j.fr.size);
    if (!g_j.fr.va || blk_get(&g_j.bs, (UINT32)w * h) < 0) {
        fprintf(stderr, "novatek: JPEG encoder %ux%u: no user blocks\n", w, h);
        hal_zero_jpeg_release();
        return -1;
    }
    g_j.w = w;
    g_j.h = h;
    g_j.quality = quality;
    g_j.up = 1;
    return 0;
}

int hal_zero_jpeg(const unsigned char *y, const unsigned char *u, const unsigned char *v, unsigned w, unsigned h,
                  unsigned ys, unsigned cs, int quality, unsigned char **out, size_t *len)
{
    *out = NULL;
    *len = 0;
    if (quality < 1) quality = 1;
    if (quality > 100) quality = 100;
    if (w < 64 || h < 64 || w % ZJ_ALIGN || h % ZJ_ALIGN) return -2;     /* not this size; another may do */
    if (!g_j.up || g_j.w != w || g_j.h != h || g_j.quality != quality) {
        if (zj_up(w, h, quality) < 0) return -1;
    }
    uint8_t *d = g_j.fr.va;
    uint8_t *c = d + (size_t)w * h;
#if NVT_NA51068
    for (unsigned r = 0; r < h; ++r) {
        uint8_t *o = d + (size_t)(r / 16) * w * 16 + (r % 16) * 16;
        for (unsigned x = 0; x < w; x += 16) memcpy(o + (size_t)x * 16, y + (size_t)r * ys + x, 16);
    }
    for (unsigned r = 0; r < h / 2; ++r) {
        const unsigned char *ur = u + (size_t)r * cs, *vr = v + (size_t)r * cs;
        uint8_t *o = c + (size_t)(r / 8) * w * 8 + (r % 8) * 16;
        for (unsigned x = 0; x < w / 2; ++x) {
            uint8_t *p = o + (size_t)(2 * x / 16) * 128 + 2 * x % 16;
            p[0] = vr[x];
            p[1] = ur[x];
        }
    }
#else
    for (unsigned r = 0; r < h; ++r) memcpy(d + (size_t)r * w, y + (size_t)r * ys, w);
    for (unsigned r = 0; r < h / 2; ++r) {
        const unsigned char *ur = u + (size_t)r * cs, *vr = v + (size_t)r * cs;
        uint8_t *o = c + (size_t)r * w;
        for (unsigned x = 0; x < w / 2; ++x) {
            o[2 * x] = vr[x];
            o[2 * x + 1] = ur[x];
        }
    }
#endif
    hd_common_mem_flush_cache(g_j.fr.va, g_j.fr.size);
    HD_VIDEO_FRAME f;
    memset(&f, 0, sizeof f);
    f.sign = MAKEFOURCC('V', 'F', 'R', 'M');
    f.ddr_id = DDR_ID0;
    f.pxlfmt = ZJ_FMT;
    f.dim.w = w;
    f.dim.h = h;
    f.loff[0] = f.loff[1] = w;
    f.phy_addr[0] = g_j.fr.pa;
    f.phy_addr[1] = g_j.fr.pa + (uintptr_t)w * h;
    f.blk = g_j.fr.blk;
    f.timestamp = hd_gettime_us();
    HD_VIDEOENC_BS b;
    memset(&b, 0, sizeof b);
    b.ddr_id = DDR_ID0;
    b.video_pack[0].phy_addr = g_j.bs.pa;
    b.video_pack[0].size = g_j.bs.size;
    b.blk = g_j.bs.blk;
    HD_RESULT r = hd_videoenc_push_in_buf(g_j.enc, &f, &b, 1000);
    if (r == HD_OK) {
        memset(&b, 0, sizeof b);
        r = hd_videoenc_pull_out_buf(g_j.enc, &b, 1000);
    }
    if (r != HD_OK) {
        fprintf(stderr, "novatek: JPEG encoder %ux%u: %d\n", w, h, (int)r);
        return -1;
    }
    size_t n = 0;
    for (UINT32 i = 0; i < b.pack_num && i < VENC_BS_PACK_MAX; ++i) n += b.video_pack[i].size;
    unsigned char *o = n ? malloc(n) : NULL;
    size_t at = 0;
    for (UINT32 i = 0; o && i < b.pack_num && i < VENC_BS_PACK_MAX; ++i) {
        uintptr_t pa = b.video_pack[i].phy_addr;
        UINT32 l = b.video_pack[i].size;
        if (pa < g_j.bs.pa || pa - g_j.bs.pa + l > g_j.bs.size) {
            free(o);
            o = NULL;
            break;
        }
        memcpy(o + at, g_j.bs.va + (pa - g_j.bs.pa), l);
        at += l;
    }
    hd_videoenc_release_out_buf(g_j.enc, &b);
    if (!o || at < 4 || o[0] != 0xFF || o[1] != 0xD8) {
        free(o);
        return -1;
    }
    *out = o;
    *len = at;
    return 0;
}
