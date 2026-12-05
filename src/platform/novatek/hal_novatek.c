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
 * GUI plane above it (plane 1, /dev/fb1, ARGB8888; hal_ui_nvtfb.c).
 *
 * HDAL itself: the SDK's libhdal on NA51068, the open libhdal
 * (OpenIPC/opennovatek, libraries/hdal) on NA51103; the same API. What a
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
 * channel and snapshots read each tile's window back from the display's
 * frames (the video plane).
 *
 * Not yet: the output's colour (HDAL has no parameter for it), audio (the
 * open libhdal's audio units answer HD_ERR_NOT_SUPPORT), the zero
 * channel's encoded stream (no display writeback in the open libhdal),
 * analog capture (the NA51068 DVRs' VCAP); each reports so through
 * hal_caps. Nothing here has run on hardware: the open libhdal's
 * qemu-bench model only. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>

#include "hdal.h"

#include "aspect.h"
#include "hal.h"
#include "hal_analog.h"
#include "hal_audio.h"
#include "hal_capture.h"
#include "hal_decoder.h"
#include "hal_display.h"
#include "hal_zero.h"
#include "nvt_hal.h"

#define NVT_CH_MAX   32             /* decoders and windows vigil drives at once */
/* Each channel is one input of the display: the family's headers say how
 * many there are (32 on NA51068, 128 on NA51103). */
_Static_assert(NVT_CH_MAX <= HD_VIDEOOUT_MAX_IN, "more channels than the display has inputs");
#define DEC_MAX_W    1920
#define DEC_MAX_H    1088
#define SEND_MS      200            /* hd_videodec_send_list's wait for room */
#define STALE_MS     200            /* a window's old place painted black again after */

typedef struct {
    int           open;             /* the three paths opened and bound */
    vg_codec_t    codec;
    unsigned      w, h;             /* the stream's size */
    HD_PATH_ID    dec, proc, out;
    vg_rect_t     tile;             /* screen coordinates; w 0: none */
    unsigned      ar_w, ar_h;       /* the picture's aspect (hal_display_set_aspect) */
    vg_aspect_t   how;
    HD_URECT      shown;            /* the window shown now; w 0: none */
    vg_rect_t     zoom;             /* hal_display_set_zoom's; w 0: none */
    int           pulls;            /* display frames being read through its line */
    HD_URECT      stale;            /* the window it left, painted black again ... */
    long long     stale_ms;         /* ... STALE_MS after this */
} chan_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
/* A channel's paths stay open while a frame is read through its line:
 * dec_teardown waits for pulls to reach 0 (g_lock let go meanwhile). */
static pthread_cond_t  g_pulled = PTHREAD_COND_INITIALIZER;
/* One frame read at a time (the zero channel's and snapshots'); taken
 * before g_lock, never under it. */
static pthread_mutex_t g_pull_lock = PTHREAD_MUTEX_INITIALIZER;
static chan_t          g_ch[NVT_CH_MAX];
static int             g_up;
static unsigned        g_pw, g_ph;  /* the planes' size: the UI's and the tiles' coordinates */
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
static UINTPTR         g_disp_pa;
static size_t          g_disp_len;
static size_t          g_frame;                /* a frame's bytes: Y, then the chroma (CrCb) */
static unsigned        g_nframes;
static unsigned        g_stride, g_luma_h;     /* Y rows, the chroma rows after them */
static vg_margins_t    g_margins;              /* hal_display_set_margins */
static int             g_margins_set;          /* the GUI plane scaled for g_margins */
static vg_rect_t       g_inner;                /* the plane's part the screen shows in (w 0: all) */
static int             g_no_lend;              /* the display lends no frame: the plane read as it is */

static const hal_caps_t g_caps = {
    .name = "novatek",
    .display = 1,
    .decoder = 1,
    .dec_max_w = DEC_MAX_W,
    .dec_max_h = DEC_MAX_H,
    .max_channels = NVT_CH_MAX,
    .dec_shown_only = 1,
    .zoom = 1,                      /* the scaler's input crop */
    .margins = 1,                   /* the UI plane scaled, the windows placed, in the inner rectangle */
};

const hal_caps_t *hal_caps(void) { return &g_caps; }

/* ---- the output modes HDAL offers here --------------------------------------------- */

typedef struct {
    unsigned                w, h, hz;
    HD_VIDEOOUT_HDMI_ID     hdmi;
    HD_VIDEOOUT_INPUT_DIM   dim;
} nvt_mode_t;

static const nvt_mode_t k_modes[] = {
    { 1920, 1080, 60, HD_VIDEOOUT_HDMI_1920X1080P60, HD_VIDEOOUT_IN_1920x1080 },
    { 1280, 720, 60, HD_VIDEOOUT_HDMI_1280X720P60, HD_VIDEOOUT_IN_1280x720 },
    { 1024, 768, 60, HD_VIDEOOUT_HDMI_1024X768P60, HD_VIDEOOUT_IN_1024x768 },
};
#define N_MODES (int)(sizeof k_modes / sizeof k_modes[0])

static int mode_of(unsigned w, unsigned h)
{
    for (int i = 0; i < N_MODES; ++i)
        if (k_modes[i].w == w && k_modes[i].h == h) return i;
    return -1;
}

/* ---- "module_init": the pools and the display --------------------------------------- */

/* The HDAL memory of each DDR (the device tree's hdal-memory), as the
 * vendor's nvtmem driver reports it: ddr_id[8], base[8], size[8], the
 * fields pointer- and long-sized. */
struct nvtmem_hdal_base {
    uintptr_t     ddr_id[8];
    uintptr_t     base[8];
    unsigned long size[8];
};
#define NVTMEM_GET_DTS_HDAL_BASE _IOR('M', 8, struct nvtmem_hdal_base)

/* One block per pool, the units carving their buffers out of it: the
 * proportions of a 4-window 1080p playback (the open libhdal's
 * hdal-play), scaled to the HDAL memory there is. KiB. */
static const struct {
    HD_COMMON_MEM_POOL_TYPE type;
    unsigned                kb;
} k_pools[] = {
    { HD_COMMON_MEM_COMMON_POOL, 6120 },
    { HD_COMMON_MEM_DISP_DEC_IN_POOL, 8164 },
    { HD_COMMON_MEM_DISP_DEC_OUT_POOL, 51008 },
    { HD_COMMON_MEM_DISP_DEC_OUT_RATIO_POOL, 12240 },
    { HD_COMMON_MEM_DEC_TILE_POOL, 3312 },
    { HD_COMMON_MEM_DISP0_IN_POOL, 40960 },
    { HD_COMMON_MEM_DISP0_FB_POOL, 8160 },
    { HD_COMMON_MEM_OSG_POOL, 4096 },
    { HD_COMMON_MEM_USER_BLK, 32768 },
};
#define N_POOLS (int)(sizeof k_pools / sizeof k_pools[0])

static int pools_init(void)
{
    struct nvtmem_hdal_base hb;
    memset(&hb, 0, sizeof hb);
    int fd = open("/dev/nvtmem0", O_RDWR | O_CLOEXEC);
    if (fd < 0 || ioctl(fd, NVTMEM_GET_DTS_HDAL_BASE, &hb) < 0) {
        fprintf(stderr, "novatek: /dev/nvtmem0: no HDAL memory base: %s\n", strerror(errno));
        if (fd >= 0) close(fd);
        return -1;
    }
    close(fd);
    unsigned long long want = 0;
    for (int i = 0; i < N_POOLS; ++i) want += (unsigned long long)k_pools[i].kb << 10;
    /* The decoders' and the planes' pools grow with the memory there is
     * (more channels, larger pictures); the sample's sizes are the least. */
    unsigned long long have = hb.size[0];
    unsigned scale = have > want ? (unsigned)(have / want) : 1;
    HD_COMMON_MEM_INIT_CONFIG cfg;
    memset(&cfg, 0, sizeof cfg);
    UINTPTR next = hb.base[0];
    for (int i = 0; i < N_POOLS; ++i) {
        unsigned long long sz = (unsigned long long)k_pools[i].kb << 10;
        int grows = k_pools[i].type == HD_COMMON_MEM_DISP_DEC_IN_POOL ||
                    k_pools[i].type == HD_COMMON_MEM_DISP_DEC_OUT_POOL ||
                    k_pools[i].type == HD_COMMON_MEM_DISP_DEC_OUT_RATIO_POOL ||
                    k_pools[i].type == HD_COMMON_MEM_DEC_TILE_POOL;
        if (grows) sz *= scale;
        cfg.pool_info[i].type = k_pools[i].type;
        cfg.pool_info[i].blk_size = (UINT32)ALIGN_CEIL(sz, 4096);
        cfg.pool_info[i].blk_cnt = 1;
        cfg.pool_info[i].ddr_id = DDR_ID0;
        cfg.pool_info[i].start_addr = next;
        next += cfg.pool_info[i].blk_size;
    }
    if (next - hb.base[0] > have) {
        fprintf(stderr, "novatek: the pools need %#llx bytes, the HDAL memory is %#llx\n",
                (unsigned long long)(next - hb.base[0]), have);
        return -1;
    }
    HD_RESULT r = hd_common_mem_init(&cfg);
    if (r != HD_OK) {
        fprintf(stderr, "novatek: hd_common_mem_init: %d\n", (int)r);
        return -1;
    }
    fprintf(stderr, "novatek: HDAL memory %#lx + %#lx, decoder pools x%u\n", (unsigned long)hb.base[0],
            (unsigned long)hb.size[0], scale);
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

/* Black over what rectangle o has outside rectangle n (n w 0: all of o):
 * where a window was and is no more. */
static void black_outside(const HD_URECT *o, const HD_URECT *n)
{
    if (!o->w || !o->h) return;
    UINT32 ox1 = o->x + o->w, oy1 = o->y + o->h;
    UINT32 nx0 = n->x, ny0 = n->y, nx1 = n->x + n->w, ny1 = n->y + n->h;
    if (!n->w || !n->h || nx0 >= ox1 || nx1 <= o->x || ny0 >= oy1 || ny1 <= o->y) {
        plane_black(o->x, o->y, o->w, o->h);
        return;
    }
    UINT32 y0 = ny0 > o->y ? ny0 : o->y, y1 = ny1 < oy1 ? ny1 : oy1;
    if (ny0 > o->y) plane_black(o->x, o->y, o->w, ny0 - o->y);                 /* above */
    if (ny1 < oy1) plane_black(o->x, ny1, o->w, oy1 - ny1);                     /* below */
    if (nx0 > o->x) plane_black(o->x, y0, nx0 - o->x, y1 - y0);                 /* left */
    if (nx1 < ox1) plane_black(nx1, y0, ox1 - nx1, y1 - y0);                    /* right */
}

static long long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* The display at mode m: plane 0 the video (YUV 4:2:0), plane 1 the GUI
 * (ARGB8888, /dev/fb1), both the mode's size. Once a process: the planes'
 * memory can only be given before the frame buffers exist; where the
 * display driver made them at load, its set-up is kept (and its size
 * read back by the caller). */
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
    nvr->homology = HD_COMMON_VIDEO_OUT_VGA;
    nvr->chip_state = 1;
    nvr->plane[0].max_w = md->w;
    nvr->plane[0].max_h = md->h;
    nvr->plane[0].max_bpp = 12;
    nvr->plane[0].ddr_id = DDR_ID0;
    nvr->plane[0].buf_paddr = in_pool.start_addr;
    nvr->plane[0].buf_len = ALIGN_CEIL(ALIGN_CEIL(md->w, 16) * ALIGN_CEIL(md->h, 16) * 12 / 8, 4096);
    nvr->plane[1].max_w = md->w;
    nvr->plane[1].max_h = md->h;
    nvr->plane[1].max_bpp = 32;
    nvr->plane[1].ddr_id = DDR_ID0;
    nvr->plane[1].buf_paddr = fb_pool.start_addr;
    nvr->plane[1].buf_len = ALIGN_CEIL(ALIGN_CEIL(md->w, 16) * ALIGN_CEIL(md->h, 16) * 4, 4096);
    if (nvr->plane[1].buf_len > fb_pool.blk_size) {
        fprintf(stderr, "novatek: the GUI plane needs %u bytes, its pool has %u\n", (unsigned)nvr->plane[1].buf_len,
                (unsigned)fb_pool.blk_size);
        hd_videoout_close(ctrl);
        return -1;
    }
    r = hd_videoout_set(ctrl, HD_VIDEOOUT_PARAM_DEV_CONFIG, &dev);
    if (r != HD_OK) fprintf(stderr, "novatek: display already set up (%d): kept\n", (int)r);
    for (int i = 0; i < 2; ++i) {
        HD_FB_FMT f = { .fb_id = i, .fmt = i == 0 ? HD_VIDEO_PXLFMT_YUV420 : HD_VIDEO_PXLFMT_ARGB8888 };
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
    hd_videoout_close(ctrl);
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
    return 0;
}

int hal_init(unsigned w, unsigned h, const vg_mode_t *out)
{
    pthread_mutex_lock(&g_lock);
    if (g_up) {
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    /* The planes are the screen's size: the UI's w x h when it is one of
     * the modes, else the output asked for, else 1080p. */
    int m = mode_of(w, h);
    if (m < 0 && out && out->w) m = mode_of(out->w, out->h);
    if (m < 0) m = 0;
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
    if (pools_init() < 0 || display_init(m) < 0) {
        hd_videodec_uninit();
        hd_videoproc_uninit();
        hd_videoout_uninit();
        hd_common_uninit();
        pthread_mutex_unlock(&g_lock);
        return -1;
    }
    if (g_pw != w || g_ph != h)
        fprintf(stderr, "novatek: planes %ux%u (the UI asked for %ux%u)\n", g_pw, g_ph, w, h);
    g_up = 1;
    vg_margins_t mg = g_margins;
    pthread_mutex_unlock(&g_lock);
    fprintf(stderr, "novatek: HDMI %ux%u@%u\n", g_mode.w, g_mode.h, g_mode.hz);
    if (!overscan_none(&mg)) hal_display_set_margins(&mg);     /* asked for before hal_init */
    return 0;
}

unsigned nvt_plane_w(void) { return g_pw; }
unsigned nvt_plane_h(void) { return g_ph; }

static void dec_teardown(int ch);

void hal_keep_screen(void) {}

void hal_shutdown(void)
{
    pthread_mutex_lock(&g_lock);
    for (int ch = 0; ch < NVT_CH_MAX; ++ch) dec_teardown(ch);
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
 * on the scaler's 8 x 2 steps, the window even and its width a multiple
 * of 16 (the scaler's and the window's alignment), inside the plane; with
 * margins, the screen's rectangle mapped into the inner one. */
static HD_URECT placed(const chan_t *c, vg_rect_t *crop)
{
    vg_rect_t r = c->tile, src = { 0, 0, (int)c->w, (int)c->h };
    vg_ratio_t a = c->ar_w && c->ar_h ? (vg_ratio_t){ c->ar_w, c->ar_h } : (vg_ratio_t){ c->w, c->h };
    *crop = (vg_rect_t){ 0 };
    if (c->how == VG_ASPECT_FILL && c->w) {
        src = aspect_crop(c->w, c->h, a, (unsigned)c->tile.w, (unsigned)c->tile.h, 8);
    } else if (c->how != VG_ASPECT_STRETCH && a.w && a.h) {
        r = aspect_fit(&c->tile, a, 16);
    }
    if (aspect_zoomed(&c->zoom) && c->w) {
        vg_rect_t zw, zs;
        if (aspect_zoom(&c->tile, &r, &src, &c->zoom, 8, &zw, &zs)) {
            r = zw;
            src = zs;
        }
    }
    if (c->w && (src.x || src.y || src.w != (int)c->w || src.h != (int)c->h)) *crop = src;
    if (g_inner.w) r = overscan_map(&r, g_pw, g_ph, &g_inner, 2);
    if (r.x < 0) r.x = 0;
    if (r.y < 0) r.y = 0;
    if ((unsigned)(r.x + r.w) > g_pw) r.w = (int)g_pw - r.x;
    if ((unsigned)(r.y + r.h) > g_ph) r.h = (int)g_ph - r.y;
    HD_URECT u;
    u.x = (UINT32)ALIGN_FLOOR(r.x, 2);
    u.y = (UINT32)ALIGN_FLOOR(r.y, 2);
    u.w = (UINT32)ALIGN_FLOOR(r.w > 16 ? r.w : 16, 16);
    u.h = (UINT32)ALIGN_FLOOR(r.h > 2 ? r.h : 2, 2);
    return u;
}

/* The scaler's output and the window at the tile (visible), or the window
 * hidden. Under the lock, the paths open. */
static void place(int ch)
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
        win.visible = 1;
    } else {
        win.rect = (HD_URECT){ 0, 0, 16, 2 };
        win.visible = 0;
    }
    HD_URECT now = win.visible ? win.rect : (HD_URECT){ 0 };
    if (c->shown.w && memcmp(&c->shown, &now, sizeof now)) {
        /* The picture left where it was: black, now and once more a
         * little later (in qemu-bench a picture or two already on its way
         * still came out at the old rectangle). */
        black_outside(&c->shown, &now);
        c->stale = c->shown;
        c->stale_ms = now_ms();
    }
    c->shown = now;
    HD_RESULT r = hd_videoout_set(c->out, HD_VIDEOOUT_PARAM_IN_WIN_ATTR, &win);
    if (r != HD_OK) fprintf(stderr, "novatek: CH%d: window: %d\n", ch + 1, (int)r);
    /* A running path takes its new rectangles at the next start. */
    hd_videoproc_start(c->proc);
    hd_videoout_start(c->out);
}

int hal_display_set_tile(int ch, const vg_rect_t *r)
{
    if (ch < 0 || ch >= NVT_CH_MAX || !r) return -1;
    pthread_mutex_lock(&g_lock);
    g_ch[ch].tile = *r;
    place(ch);
    pthread_mutex_unlock(&g_lock);
    return 0;
}

void hal_display_clear_tile(int ch)
{
    if (ch < 0 || ch >= NVT_CH_MAX) return;
    pthread_mutex_lock(&g_lock);
    g_ch[ch].tile = (vg_rect_t){ 0 };
    place(ch);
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
    if (changed && c->tile.w) place(ch);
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
    if (changed && c->tile.w) place(ch);
    pthread_mutex_unlock(&g_lock);
}

int  hal_display_settling(int ch) { (void)ch; return 0; }

int hal_display_modes(vg_mode_t *out, int max)
{
    int n = 0;
    for (int i = 0; i < N_MODES && n < max; ++i) out[n++] = (vg_mode_t){ k_modes[i].w, k_modes[i].h, k_modes[i].hz };
    return n;
}

void hal_display_mode(vg_mode_t *cur) { *cur = g_mode; }

/* The display is set up once a process (HDAL's DEV_CONFIG): another mode
 * takes a restart, at which hal_init sets it. */
int hal_display_set_mode(const vg_mode_t *m)
{
    return m && m->w == g_mode.w && m->h == g_mode.h && m->hz == g_mode.hz ? 0 : -1;
}

int hal_display_preferred(vg_mode_t *m) { (void)m; return -1; }

/* ---- the video plane read back: the zero channel and snapshots ---------------------- */

/*
 * What the display shows of the video is a frame of the plane's size,
 * the scaler having written each channel's picture into its window: so a
 * tile's picture is read from a display frame. HDAL lends the one the
 * display reads now (hd_videoout_pull_out_buf through any running
 * channel's line, release_out_buf gives it back); where it lends none
 * (the open libhdal on open_vpd: vpd has no VPD_GET_VG_BUFFER, HD_ERR_SYS)
 * the first frame is read as it is, which the scaler writes like the
 * others, a few display frames behind at most. Nothing is kept aside and
 * nothing changes in the video path, so with no viewer it costs nothing.
 * The frames are 4:2:0 with the chroma interleaved right after the luma
 * rows, Cr first (HD_VIDEO_PXLFMT_YUV420 is NV21 on NA51068 and NA51103,
 * as the silicon writes it; qemu-bench's models follow it), read through the pool's uncached mapping a row at a time
 * (memcpy's bursts, not byte loads).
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

static int g_told_fmt;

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
    UINTPTR pa = g_disp_pa;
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
        pa = 0;
    } else if (!g_no_lend) {
        g_no_lend = 1;
        fprintf(stderr, "novatek: the display lends no frame (%d): the video plane is read as it is\n", (int)r);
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
    vg_rect_t in = g_inner.w ? g_inner : (vg_rect_t){ 0, 0, (int)g_pw, (int)g_ph };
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

/* The UI plane scaled from the screen into the output's inner rectangle
 * (the display's channel scaler, HD_VIDEOOUT_PARAM_FB_DIM), the tiles'
 * windows mapped into it on the video plane, black around them. The
 * video plane is not scaled the same way: in qemu-bench a FB_DIM on it
 * was taken (HD_OK) and showed no effect, the windows staying where the
 * scaler writes them. */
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
    HD_PATH_ID ctrl = 0;
    HD_RESULT r = hd_videoout_open(0, (HD_OUT_ID)HD_VIDEOOUT_0_CTRL, &ctrl);
    if (r == HD_OK) {
        HD_FB_DIM d = { .fb_id = HD_FB1, .input_dim = { g_pw, g_ph },
                        .output_rect = { (UINT32)in.x, (UINT32)in.y, (UINT32)in.w, (UINT32)in.h } };
        r = hd_videoout_set(ctrl, HD_VIDEOOUT_PARAM_FB_DIM, &d);
        hd_videoout_close(ctrl);
    }
    if (r != HD_OK) {
        fprintf(stderr, "novatek: the UI plane into %d,%d %dx%d: %d\n", in.x, in.y, in.w, in.h, (int)r);
        pthread_mutex_unlock(&g_lock);
        return -1;
    }
    g_margins = *m;
    g_margins_set = 1;
    g_inner = overscan_none(m) ? (vg_rect_t){ 0 } : in;
    for (int ch = 0; ch < NVT_CH_MAX; ++ch)
        if (g_ch[ch].tile.w) place(ch);
    pthread_mutex_unlock(&g_lock);
    fprintf(stderr, "novatek: margins %u/%u/%u/%u %%: the screen at %d,%d %dx%d\n", m->top, m->bottom, m->left,
            m->right, in.x, in.y, in.w, in.h);
    return 0;
}

/* HDAL has no colour parameter for the display (HD_VIDEOOUT_PARAM_*). */
int hal_display_set_picture(const vg_picture_t *p) { (void)p; return -1; }

/* ---- decoders ----------------------------------------------------------------------- */

static void dec_teardown(int ch)
{
    chan_t *c = &g_ch[ch];
    while (c->pulls) pthread_cond_wait(&g_pulled, &g_lock);
    if (!c->open) return;
    hd_videodec_stop(c->dec);
    hd_videoproc_stop(c->proc);
    hd_videoout_stop(c->out);
    hd_videodec_unbind(HD_VIDEODEC_OUT(0, ch));
    hd_videoproc_unbind(HD_VIDEOPROC_OUT(ch, 0));
    hd_videodec_close(c->dec);
    hd_videoproc_close(c->proc);
    hd_videoout_close(c->out);
    c->open = 0;
    if (c->shown.w) plane_black(c->shown.x, c->shown.y, c->shown.w, c->shown.h);
    c->shown = (HD_URECT){ 0 };
    c->stale.w = 0;
}

/* Open, configure and bind channel ch's three paths for `codec` at w x h,
 * and start them. Under the lock. 0, -1. */
static int dec_make(int ch, vg_codec_t codec, unsigned w, unsigned h, unsigned refs)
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
    dc.max_mem.max_ref_num = refs ? refs : 1;
    dc.max_mem.max_bitrate = 16 * 1024 * 1024;
    dc.data_pool[0].mode = HD_VIDEODEC_POOL_ENABLE;
    dc.data_pool[0].counts = HD_VIDEODEC_SET_COUNT(3, 0);
    dc.data_pool[0].max_counts = HD_VIDEODEC_SET_COUNT(3, 0);
    dc.data_pool[1].mode = HD_VIDEODEC_POOL_ENABLE;
    dc.data_pool[1].counts = HD_VIDEODEC_SET_COUNT(3, 0);
    dc.data_pool[1].max_counts = HD_VIDEODEC_SET_COUNT(3, 0);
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
    place(ch);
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
    if (si->width > DEC_MAX_W || si->height > DEC_MAX_H) {
        fprintf(stderr, "novatek: CH%d: %ux%u is over the decoder's %ux%u\n", ch + 1, si->width, si->height,
                DEC_MAX_W, DEC_MAX_H);
        return -1;
    }
    pthread_mutex_lock(&g_lock);
    if (!g_up) {
        pthread_mutex_unlock(&g_lock);
        return -1;
    }
    dec_teardown(ch);
    int rc = dec_make(ch, codec, si->width, si->height, si->refs);
    pthread_mutex_unlock(&g_lock);
    return rc;
}

int hal_dec_send(int ch, const vg_au_t *au)
{
    if (ch < 0 || ch >= NVT_CH_MAX || !au || !au->len) return -1;
    pthread_mutex_lock(&g_lock);
    chan_t *c = &g_ch[ch];
    if (!c->open) {
        pthread_mutex_unlock(&g_lock);
        return -1;
    }
    HD_VIDEODEC_SEND_LIST l;
    memset(&l, 0, sizeof l);
    l.path_id = c->dec;
    l.user_bs.p_bs_buf = (CHAR *)au->data;
    l.user_bs.bs_buf_size = (UINT32)au->len;
    if (c->stale.w && now_ms() - c->stale_ms >= STALE_MS) {
        /* not where another window shows now: that one is its own */
        int mine = 1;
        for (int j = 0; j < NVT_CH_MAX && mine; ++j) {
            const HD_URECT *o = &g_ch[j].shown;
            mine = j == ch || !o->w || o->x >= c->stale.x + c->stale.w || o->x + o->w <= c->stale.x ||
                   o->y >= c->stale.y + c->stale.h || o->y + o->h <= c->stale.y;
        }
        if (mine) black_outside(&c->stale, &c->shown);
        c->stale.w = 0;
    }
    HD_RESULT r = hd_videodec_send_list(&l, 1, SEND_MS);
    pthread_mutex_unlock(&g_lock);
    return r < 0 ? -1 : 0;
}

void hal_dec_reset(int ch) { (void)ch; }

void hal_dec_close(int ch)
{
    if (ch < 0 || ch >= NVT_CH_MAX) return;
    pthread_mutex_lock(&g_lock);
    dec_teardown(ch);
    pthread_mutex_unlock(&g_lock);
}

void hal_dec_stats(hal_dec_stats_t *out)
{
    memset(out, 0, sizeof *out);
    pthread_mutex_lock(&g_lock);
    for (int ch = 0; ch < NVT_CH_MAX; ++ch) out->open += g_ch[ch].open;
    pthread_mutex_unlock(&g_lock);
    out->max = NVT_CH_MAX;
    out->heap_free = out->heap_total = -1;
}

/* ---- what this platform does not do yet --------------------------------------------- */

int hal_buzzer(int on) { (void)on; return -1; }

int  hal_audio_set_volume(unsigned volume, int mute) { (void)volume, (void)mute; return -1; }
int  hal_audio_open(unsigned rate, unsigned channels) { (void)rate, (void)channels; return -1; }
int  hal_audio_write(const int16_t *pcm, unsigned frames) { (void)pcm, (void)frames; return -1; }
void hal_audio_close(void) {}
int  hal_audio_in_open(unsigned rate) { (void)rate; return -1; }
int  hal_audio_in_read(int16_t *pcm, unsigned frames, int timeout_ms) { (void)pcm, (void)frames, (void)timeout_ms; return -1; }
void hal_audio_in_close(void) {}

int  hal_cap_start(int in, int ch, hal_cap_cb cb, void *user) { (void)in, (void)ch, (void)cb, (void)user; return -1; }
void hal_cap_stop(int in) { (void)in; }
int  hal_cap_signal(int in) { (void)in; return 0; }
int  hal_cap_sub_start(int in, hal_cap_cb cb, void *user) { (void)in, (void)cb, (void)user; return -1; }
void hal_cap_sub_stop(int in) { (void)in; }
void hal_cap_status(int in, hal_cap_status_t *st) { (void)in; *st = (hal_cap_status_t){ 0 }; }
int  hal_cap_jpeg(int in, unsigned char **jpeg, size_t *len, int timeout_ms) { (void)in, (void)jpeg, (void)len, (void)timeout_ms; return -1; }
unsigned hal_analog_caps(int in) { (void)in; return 0; }
unsigned hal_coax_cmds(int in) { (void)in; return 0; }
int hal_coax_protocol(int in, const char *proto, char *now, unsigned cap)
{
    (void)in, (void)proto;
    if (now && cap) now[0] = 0;
    return -1;
}
int  hal_coax_send(int in, int cmd) { (void)in, (void)cmd; return -1; }
int  hal_pic_set(int in, int which, int value) { (void)in, (void)which, (void)value; return -1; }
void hal_mode_set(const hal_run_mode_t *m) { (void)m; }

void hal_zero_caps(hal_zero_caps_t *c)
{
    memset(c, 0, sizeof *c);
    c->why = "no display writeback through HDAL here (HD_VIDEOOUT_PARAM_WRITEBACK_BUF: not in the open libhdal)";
}

int hal_zero_start(const hal_zero_cfg_t *cfg, hal_cap_cb cb, void *user, char *why, size_t cap)
{
    (void)cfg, (void)cb, (void)user;
    snprintf(why, cap, "no display writeback through HDAL here (HD_VIDEOOUT_PARAM_WRITEBACK_BUF: not in the open libhdal)");
    return -1;
}

void hal_zero_stop(void) {}

int hal_zero_jpeg(const unsigned char *y, const unsigned char *u, const unsigned char *v, unsigned w, unsigned h,
                  unsigned ys, unsigned cs, int quality, unsigned char **out, size_t *len)
{
    (void)y, (void)u, (void)v, (void)w, (void)h, (void)ys, (void)cs, (void)quality;
    *out = NULL;
    *len = 0;
    return -1;
}

void hal_zero_jpeg_release(void) {}
