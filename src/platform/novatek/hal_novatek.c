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
 * Not yet: the display's picture read back (zero channel, stills), audio,
 * the output's margins and colour, digital zoom, analog capture (the
 * NA51068 DVRs' VCAP); each reports so through hal_caps. Nothing here has
 * run on hardware: the open libhdal's qemu-bench model only. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

typedef struct {
    int           open;             /* the three paths opened and bound */
    vg_codec_t    codec;
    unsigned      w, h;             /* the stream's size */
    HD_PATH_ID    dec, proc, out;
    vg_rect_t     tile;             /* screen coordinates; w 0: none */
    unsigned      ar_w, ar_h;       /* the picture's aspect (hal_display_set_aspect) */
    vg_aspect_t   how;
    HD_URECT      shown;            /* the window shown now; w 0: none */
} chan_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static chan_t          g_ch[NVT_CH_MAX];
static int             g_up;
static unsigned        g_pw, g_ph;  /* the planes' size: the UI's and the tiles' coordinates */
static vg_mode_t       g_mode;
static HD_VIDEO_PXLFMT g_plane_fmt = HD_VIDEO_PXLFMT_YUV420;
/* The video plane mapped, to paint black where no picture is: under the
 * UI's transparent holes it would show what was there (all zero: green). */
static uint8_t        *g_plane;
static size_t          g_plane_len;
static unsigned        g_stride, g_luma_h;     /* Y rows, the CbCr rows after them */

static const hal_caps_t g_caps = {
    .name = "novatek",
    .display = 1,
    .decoder = 1,
    .dec_max_w = DEC_MAX_W,
    .dec_max_h = DEC_MAX_H,
    .max_channels = NVT_CH_MAX,
    .dec_shown_only = 1,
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

/* Black (Y 16, Cb Cr 128) over a rectangle of the video plane (4:2:0, Y
 * then CbCr interleaved, as the display's YUV plane is laid out). */
static void plane_black(unsigned x, unsigned y, unsigned w, unsigned h)
{
    if (!g_plane || g_plane_fmt != HD_VIDEO_PXLFMT_YUV420) return;
    if (x >= g_pw || y >= g_ph) return;
    if (x + w > g_pw) w = g_pw - x;
    if (y + h > g_ph) h = g_ph - y;
    x &= ~1u;
    y &= ~1u;
    w = (w + 1) & ~1u;
    for (unsigned r = 0; r < h; ++r) {
        size_t o = (size_t)(y + r) * g_stride + x;
        if (o + w <= g_plane_len) memset(g_plane + o, 16, w);
    }
    size_t uv0 = (size_t)g_stride * g_luma_h;
    for (unsigned r = 0; r < h / 2; ++r) {
        size_t o = uv0 + (size_t)(y / 2 + r) * g_stride + x;
        if (o + w <= g_plane_len) memset(g_plane + o, 128, w);
    }
    hd_common_mem_flush_cache(g_plane, (UINT32)g_plane_len);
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
     * multiple of 16: the controller fetches 128 bits at a time), its CbCr
     * right after the plane's rows, at 1080 too (not rounded to 1088). */
    g_stride = ALIGN_CEIL(g_pw, 16);
    g_luma_h = g_ph;
    g_plane_len = (size_t)g_stride * g_luma_h * 3 / 2;
    if (g_plane_len > in_pool.blk_size) g_plane_len = in_pool.blk_size;
    g_plane = hd_common_mem_mmap(HD_COMMON_MEM_MEM_TYPE_CACHE, in_pool.start_addr, (UINT32)g_plane_len);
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
    pthread_mutex_unlock(&g_lock);
    fprintf(stderr, "novatek: HDMI %ux%u@%u\n", g_mode.w, g_mode.h, g_mode.hz);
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

/* Where channel ch's picture goes: its tile, or the picture's shape fitted
 * in it; even, the width a multiple of 16 (the scaler's and the window's
 * alignment), inside the plane. */
static HD_URECT placed(const chan_t *c)
{
    vg_rect_t r = c->tile;
    if (c->how != VG_ASPECT_STRETCH && c->ar_w && c->ar_h) {
        vg_ratio_t a = { c->ar_w, c->ar_h };
        r = aspect_fit(&c->tile, a, 16);
    }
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
        HD_URECT u = placed(c);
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
    if (c->shown.w) {                   /* the picture left where it was: black */
        HD_URECT o = c->shown;
        if (!win.visible || o.x != win.rect.x || o.y != win.rect.y || o.w != win.rect.w || o.h != win.rect.h)
            plane_black(o.x, o.y, o.w, o.h);
    }
    c->shown = win.visible ? win.rect : (HD_URECT){ 0 };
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
    /* Fill (cover, cut) is not done yet: fitted instead. */
    int changed = c->ar_w != w || c->ar_h != h || c->how != how;
    c->ar_w = w;
    c->ar_h = h;
    c->how = how;
    if (changed && c->tile.w) place(ch);
    pthread_mutex_unlock(&g_lock);
}

void hal_display_set_zoom(int ch, const vg_rect_t *z) { (void)ch, (void)z; }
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

void hal_display_grab_keep(int on) { (void)on; }
int  hal_display_grab(const hal_pic_t *pic) { (void)pic; return -1; }
int  hal_display_still(int ch, hal_pic_t *pic, int timeout_ms) { (void)ch, (void)pic, (void)timeout_ms; return -1; }
int  hal_display_set_margins(const vg_margins_t *m) { (void)m; return -1; }
int  hal_display_set_picture(const vg_picture_t *p) { (void)p; return -1; }

/* ---- decoders ----------------------------------------------------------------------- */

static void dec_teardown(int ch)
{
    chan_t *c = &g_ch[ch];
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
    c->why = "the display's read-back is not written for this platform yet";
}

int hal_zero_start(const hal_zero_cfg_t *cfg, hal_cap_cb cb, void *user, char *why, size_t cap)
{
    (void)cfg, (void)cb, (void)user;
    snprintf(why, cap, "the display's read-back is not written for this platform yet");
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
