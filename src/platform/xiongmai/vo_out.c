/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vo_out.c — the Xiongmai NVRs' display, through openxiongmai's open_vo
 * (/dev/vo): the output's modes, the tiles (hal_display.h) and the UI's
 * layer (hal_ui_vo.c).
 *
 *   tile ch -> VO channel ch on the video layer; the UI -> the image layer
 *
 * The video layer is the screen's size (1280x720) and its scaler stretches
 * it to the output mode, so a tile's coordinates are its channel's. A
 * channel is a window anywhere on the layer with three NV12 buffers of the
 * window's size: it has no scaler of its own, so a decoder is to put its
 * pictures out at the window's size. There is no decoder yet: the channels
 * are placed and stay hidden, the background showing through.
 *
 * The driver moves a channel that has buffers only when no other has any.
 * So a tile that changes has the layer set up again and all of them placed
 * (place_tiles), once for all the tiles of a new layout (tiles_thread).
 *
 * The UI is ARGB8888 in two MMZ blocks, scaled to the output like the
 * video layer: vigil's screen is 1280x720 on every platform. The XM8536E's
 * image layer reads at most 4096 bytes of a line (VO_IMG_LINE_MAX): there
 * the UI is ARGB1555 instead, the same 1280x720, its one bit of alpha
 * opaque through the layer's alpha1.
 *
 * The ioctls take 21 words, {dev, chn, -, -, values from word 4}. They are
 * read from openxiongmai's sources, at commit ec3b6f3, and go with them:
 *   https://github.com/OpenIPC/openxiongmai
 *   /dev/vo   drivers/xm_dvr_vo/xm8520d_vo.c (built with VO_CHIP=xm8536d)
 *   /dev/mmz  drivers/xm_mmz */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "aspect.h"
#include "hal_display.h"
#include "sp420.h"
#include "vdec_xm.h"
#include "vo_out.h"
#include "vg_thread.h"

#define VO_RESET     0x4f00u
#define VO_SET_DEV   0x40504f01u
#define VO_SET_CHN   0x40504f02u
#define VO_SET_LAYER 0x40504f05u
#define VO_SET_IMG   0x40504f06u
#define VO_IMG_ON    0x40504f07u
#define VO_IMG_OFF   0x40504f08u
#define VO_CUR_ATTR  0x40504f09u
#define VO_CUR_ON    0x40504f0au
#define VO_CUR_OFF   0x40504f0bu
#define VO_CUR_PIC   0x40504f0cu
#define VO_CSC_HDMI  0x40504f19u
#define VO_CSC_VGA   0x40504f1au
#define VO_EDID      0x824c4f1eu
#define VO_CHN_ON    0x40504f03u
#define VO_CHN_OFF   0x40504f04u
#define VO_CHN_SHOW  0x40504f0du
#define VO_CHN_HIDE  0x40504f0eu
#define VO_BUF_GET   0x40504f1bu
#define VO_BUF_PUT   0x40504f1cu

/* open_vo's struct vo_edid, 0x24c bytes (the ioctl's size): the EDID as
 * read on the last hot-plug, all zero without a monitor. */
struct vo_edid {
    uint8_t  raw[256];
    uint32_t w64[64];
    uint32_t max_clk, vsdb, uhd[4];
    uint32_t vact[4], hact[4], pclk[4];
    uint32_t plug;
};
_Static_assert(sizeof(struct vo_edid) == 0x24c, "open_vo's EDID record is the ioctl's size");

/* The cursor plane: up to 32 x 32 ARGB1555 held in the VO's registers,
 * placed in the output's pixels (it is not scaled with the layers), its
 * rows as long as its window is wide. A 0 pixel is transparent: open_vo
 * sets bit 15, which hides it. */
#define CUR_SIDE 32

#define INTF_VGA  0x04u
#define INTF_HDMI 0x20u
/* Where no channel is: 0x00YYUUVV (0 is green). */
#define BACKGROUND 0x00108080u
#define TILES_RETRY_S 5

/* /dev/mmz's 44-byte record (open_mmz, the list allocator on these NVRs:
 * a block frees, and names may repeat). */
struct mmz_rec {
    char     name[32];
    uint32_t size, phys, vaddr;
};
#define MMZ_FREE   0x402c4d02u
#define MMZ_GET    0x802c4d03u
#define MMZ_ALLOC_CACHED 0xc02c4d04u
#define MMZ_FLUSH  0x402c4d05u
#define MMZ_CACHED 0x402c4d06u

/* The longest line the XM8536E's image layer reads: a longer one wraps
 * (its tail shown at the left), with no register to lift it. Seen on an
 * NBD88X16S-KL-V3 with 1152- and 1280-pixel ARGB8888 lines; 1024 (4096
 * bytes) is whole. */
#define VO_IMG_LINE_MAX 4096

typedef struct {
    vo_ui_buf_t buf;
    uint32_t  phys;
    void     *base;
    size_t    len;
    uint32_t  cap;                          /* bytes the block holds */
} ui_buf_t;

/* The output modes, with the driver's sync indices (open_vo, xm8520d_vo.c's
 * timings). 1440x900 and 1280x1024 need the open_vo that sets HDMI up for
 * the VESA modes too. 1024x768 and 800x600, narrower than the 1280x720
 * screen, are not displayed correctly. */
static const struct { unsigned w, h, hz, sync; } k_modes[] = {
    { 1920, 1080, 60, 0x0c }, { 1920, 1080, 30, 0x06 }, { 1440, 900, 60, 0x14 },
    { 1280, 1024, 60, 0x12 }, { 1280, 720, 60, 0x08 },
};

/* A tile, as the core placed it; w 0: none. */
typedef struct {
    vg_rect_t   at;
    vg_ratio_t  asp;                        /* 0:0: the whole tile */
    vg_aspect_t how;
} tile_t;

/* The output's state: the main thread's (a mode switch, the UI) and
 * tiles_thread's. */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int       g_fd = -1;
static int       g_mode = -1;               /* k_modes index; -1 no output */
static unsigned  g_w, g_h;                  /* the screen (the UI's coordinates) */
/* The video layer: the output's own size where the decoder scales every
 * picture to its tile itself (vo_out_native_video), so the VO does not
 * scale it again; else the screen's, scaled to the output. g_lock. */
static int       g_native;
static unsigned  g_lw, g_lh;
/* open_vo takes the layer's block at the first layer set after a reset,
 * sized for that layer, and never grows it: the XM8536E's first set is
 * the largest mode's, so a native layer fits at any output. */
static int       g_sized;
static unsigned  g_out_w, g_out_h, g_out_hz;

/* The tiles, set by the core's threads. Taken after g_lock. */
static pthread_mutex_t g_tlock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_tcond;             /* while g_tup */
static pthread_t g_tthread;
static int       g_tup;                     /* tiles_thread runs */
static int       g_tstop, g_tdirty;
static tile_t    g_tile[VO_TILES];
/* What the driver refused, for another try (g_lock). */
static int       g_no_layer;
static unsigned  g_missing;                 /* bit ch: that channel */
static tile_t    g_on[VO_TILES];            /* the tiles the layer is set up for */
static uint32_t  g_room;                    /* bytes left in its block */

static int       g_ui_front = -1;           /* the UI buffer on the image layer */
/* The UI: two ARGB8888 buffers in MMZ for the VO's image layer, which is
 * blended over the video layer and scaled to the output as it is. */
static ui_buf_t  g_ui[2];
static int       g_mmz = -1;
static int       g_ui_on;
static uint64_t  g_ui_at;                   /* when the image layer's buffer last changed, ns */

/* The pointer: the arrow as given, and where. Its own lock, so a move
 * never waits for a mode switch (g_lock); taken after g_lock. */
static pthread_mutex_t g_clock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    uint32_t argb[CUR_SIDE * CUR_SIDE];
    int      w, h;                          /* 0: no cursor */
    int      x, y, on;                      /* the screen's coordinates (atomic) */
    int      pend;                          /* a move or show not on the plane yet (atomic) */
    unsigned sx, sy;                        /* the output (0 x 0: none) */
    int      cw, ch;                        /* the arrow's size there */
    uint16_t pic[CUR_SIDE * CUR_SIDE];      /* that arrow, ARGB1555, 32 pixels a row */
    int      packed;                        /* the row length on the plane; 0: none */
} g_cur;

/* The channels' buffers, for the decoder (vdec_xm.c): a layer set up
 * again frees them, so the decoder holds this while it has one. Taken
 * after g_lock; the decoder takes it alone. */
static pthread_mutex_t g_vlock = PTHREAD_MUTEX_INITIALIZER;
static unsigned  g_dec_on;                  /* bit ch: a decoder puts pictures there */
static unsigned  g_chn_up;                  /* bit ch: enabled and shown in open_vo */
static vg_rect_t g_win[VO_TILES];           /* each channel's window, as placed */
static uint32_t  g_round = 16;              /* open_vo rounds a buffer's stride up to this, as learnt (g_vlock) */

/* Each channel's newest picture, for the Console and the stills to read:
 * the buffer last given to open_vo, on the screen from the next frame. It
 * is not given out again before another picture has taken its place there,
 * so it is read without g_vlock, which the decoder holds for a whole
 * picture. g_slock is taken last, and held only to look; a channel goes
 * down only once nobody reads its picture any more. */
static pthread_mutex_t g_slock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_scond;             /* a picture, a channel down, a reader done; set up once */
static int             g_scond_ok;
static struct {
    int          up;
    int          readers;                   /* of a mapped picture (shown_map, shown_unmap) */
    unsigned     n;                         /* whole pictures so far, over every layout */
    vo_chn_buf_t b;                         /* y 0: none since the channel came up */
    vg_rect_t    at;                        /* its window, on a video layer */
    unsigned     lw, lh;                    /* of this size */
} g_shown[VO_TILES];

/* The colour controls (Display -> Picture), kept across output modes:
 * left as open_vo set them until a setting other than standard. g_lock. */
static vg_picture_t g_pic;
static int       g_pic_set;

static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

/* Whether a failure on a path that runs every frame is to be logged: one
 * in ten seconds, or a lasting one fills the log. g_lock held. */
static int may_log(void)
{
    static uint64_t last;
    uint64_t now = now_ns();
    if (last && now - last < 10000000000u) return 0;
    last = now;
    return 1;
}

/* An ioctl that runs every frame, and one that does not. */
static int vo_frame_cmd(uint32_t cmd, uint32_t *r)
{
    if (ioctl(g_fd, cmd, r) == 0) return 0;
    int e = errno;
    if (may_log()) fprintf(stderr, "xiongmai: vo ioctl 0x%08x: %s\n", cmd, strerror(e));
    return -1;
}

static int vo_cmd(uint32_t cmd, uint32_t *r)
{
    if (ioctl(g_fd, cmd, r) == 0) return 0;
    fprintf(stderr, "xiongmai: vo ioctl 0x%08x: %s\n", cmd, strerror(errno));
    return -1;
}

/* A block of `size` in MMZ named `name`, mapped write-back through
 * /dev/mmz (the CPU writes it pixel by pixel: uncached, the UI crawled)
 * and flushed before it is shown. A block of that name left by an
 * earlier vigild that was killed (open_mmz keeps it) is taken again
 * rather than leaked. */
static int ui_alloc(ui_buf_t *u, const char *name, unsigned w, unsigned h, unsigned bpp)
{
    struct mmz_rec r;
    uint32_t size = w * h * bpp;
    /* ARGB1555: room for the largest mode, drawn at the output's size */
    if (bpp == 2 && k_modes[0].w * k_modes[0].h * 2 > size) size = k_modes[0].w * k_modes[0].h * 2;
    memset(&r, 0, sizeof r);
    snprintf(r.name, sizeof r.name, "%s", name);
    if (ioctl(g_mmz, MMZ_GET, &r) != 0 || !r.phys || r.size < size) {
        memset(&r, 0, sizeof r);
        snprintf(r.name, sizeof r.name, "%s", name);
        r.size = size;
        if (ioctl(g_mmz, MMZ_ALLOC_CACHED, &r) != 0 || !r.phys) {
            fprintf(stderr, "xiongmai: no MMZ block of %u bytes for the UI\n", size);
            return -1;
        }
    }
    u->phys = r.phys;
    ioctl(g_mmz, MMZ_CACHED, &r);              /* a reused block may not be */
    u->len = (size + 0xfff) & ~0xfffu;
    u->base = mmap(NULL, u->len, PROT_READ | PROT_WRITE, MAP_SHARED, g_mmz, (off_t)r.phys);
    if (u->base == MAP_FAILED) {
        perror("xiongmai: mmap the UI");
        u->base = NULL;
        return -1;
    }
    u->cap = size;
    u->buf = (vo_ui_buf_t){ .map = u->base, .pitch = w * bpp, .width = w, .height = h, .bpp = bpp, .gen = 1 };
    memset(u->base, 0, size);                   /* transparent */
    return 0;
}

/* Whether open_vo is the XM8536E's (its /proc/umap/vo names the driver). */
static int vo_is_xm8536e(void)
{
    char line[128] = "";
    FILE *f = fopen("/proc/umap/vo", "r");
    if (!f) return 0;
    int yes = fgets(line, sizeof line, f) && strstr(line, "xm8536e_vo");
    fclose(f);
    return yes;
}

/* The UI's bytes a pixel: ARGB8888 unless its line is longer than the
 * XM8536E's image layer reads; an open_vo that refuses such a layer
 * (ui_set_img's EINVAL) is answered in ARGB1555 too. */
static unsigned ui_bpp(unsigned w)
{
    if (w * 4 <= VO_IMG_LINE_MAX || !vo_is_xm8536e()) return 4;
    fprintf(stderr, "xiongmai: the UI in ARGB1555: the image layer reads %u bytes of a line, not %u\n",
            VO_IMG_LINE_MAX, w * 4);
    return 2;
}

/* The UI's buffers at mode m: ARGB1555 ones at the output's size where
 * they hold it (vo_ui_buf_t), else the screen's; blank, with a new gen,
 * when that changes. g_lock held. */
static void ui_fit(unsigned m)
{
    for (int i = 0; i < 2; ++i) {
        ui_buf_t *u = &g_ui[i];
        if (!u->base) continue;
        unsigned w = g_w, h = g_h;
        if (u->buf.bpp == 2 && k_modes[m].w * k_modes[m].h * 2 <= u->cap) {
            w = k_modes[m].w;
            h = k_modes[m].h;
        }
        if (w == u->buf.width && h == u->buf.height && w * u->buf.bpp == u->buf.pitch) continue;
        u->buf.width = w;
        u->buf.height = h;
        u->buf.pitch = w * u->buf.bpp;
        u->buf.gen++;
        memset(u->base, 0, u->cap);
    }
}

static void ui_free(void)
{
    for (int i = 0; i < 2; ++i) {
        ui_buf_t *u = &g_ui[i];
        if (u->base) munmap(u->base, u->len);
        if (u->phys && g_mmz >= 0) {
            struct mmz_rec r;
            memset(&r, 0, sizeof r);
            r.phys = u->phys;
            ioctl(g_mmz, MMZ_FREE, &r);
        }
        memset(u, 0, sizeof *u);
    }
    if (g_mmz >= 0) close(g_mmz);
    g_mmz = -1;
}

static int mode_index(const vg_mode_t *m)
{
    for (unsigned i = 0; i < sizeof k_modes / sizeof k_modes[0]; ++i)
        if (k_modes[i].w == m->w && k_modes[i].h == m->h && (!m->hz || k_modes[i].hz == m->hz)) return (int)i;
    return -1;
}

static int ui_set_img(int i, unsigned m);
static int picture_apply(void);
static void cur_output(unsigned w, unsigned h);

/* The part of its tile a channel covers, on the video layer (the tile's
 * screen rectangle scaled to the layer). The VO cannot crop: fill fits. */
static vg_rect_t tile_window(const tile_t *t)
{
    vg_rect_t at = t->at;
    if (g_lw != g_w || g_lh != g_h) {
        int x1 = (int)((int64_t)(at.x + at.w) * g_lw / g_w), y1 = (int)((int64_t)(at.y + at.h) * g_lh / g_h);
        at.x = (int)((int64_t)at.x * g_lw / g_w);
        at.y = (int)((int64_t)at.y * g_lh / g_h);
        at.w = x1 - at.x;
        at.h = y1 - at.y;
    }
    vg_rect_t w = aspect_fit(&at, t->how == VG_ASPECT_STRETCH ? (vg_ratio_t){ 0, 0 } : t->asp, 2);
    /* The decoder's post-processor writes the window's size: on an
     * NBD88X09S-KL it broke off pictures 426 wide (3x3) or 180 and 540 high
     * (1+7), and ran into timeouts, where 640x360 and 320x180 came out
     * whole. The window is cut to a multiple of 16 across and 8 down,
     * centred in what it would have been. */
    int aw = w.w & ~15, ah = w.h & ~7;
    if (aw >= 16 && ah >= 8) {
        w.x += (w.w - aw) / 2 & ~1;
        w.y += (w.h - ah) / 2 & ~1;
        w.w = aw;
        w.h = ah;
    }
    return w;
}

/* Channel ch up or down: no picture of it yet, or any more. Waits for who
 * still reads the last one: open_vo frees the layer's block when the layer
 * is set up again. */
static void shown_reset(unsigned ch, int up)
{
    pthread_mutex_lock(&g_slock);
    g_shown[ch].up = up;
    g_shown[ch].b.y = 0;
    if (g_scond_ok) pthread_cond_broadcast(&g_scond);
    while (g_shown[ch].readers) pthread_cond_wait(&g_scond, &g_slock);
    pthread_mutex_unlock(&g_slock);
}

/* Channel ch enabled and shown, so a decoder can take its buffers; a
 * channel's buffers are black until the first picture. g_vlock held. */
static void chn_up(unsigned ch)
{
    uint32_t r[21];
    memset(r, 0, sizeof r);
    r[1] = ch;
    if (ioctl(g_fd, VO_CHN_ON, r) == 0 && ioctl(g_fd, VO_CHN_SHOW, r) == 0) {
        g_chn_up |= 1u << ch;
        shown_reset(ch, 1);
    }
}

/* Channel ch hidden and disabled: open_vo sets a layer up again only with
 * none enabled. g_vlock held. */
static void chn_down(unsigned ch)
{
    uint32_t r[21];
    if (!(g_chn_up & 1u << ch)) return;
    shown_reset(ch, 0);
    memset(r, 0, sizeof r);
    r[1] = ch;
    ioctl(g_fd, VO_CHN_HIDE, r);
    ioctl(g_fd, VO_CHN_OFF, r);
    g_chn_up &= ~(1u << ch);
}

/* A channel in the window of each tile in `which` (bit ch). g_lock and
 * g_vlock held. */
static void place_channels(unsigned which)
{
    for (unsigned ch = 0; ch < VO_TILES; ++ch) {
        if (!(which & 1u << ch)) continue;
        g_missing &= ~(1u << ch);
        if (g_on[ch].at.w <= 0) continue;
        vg_rect_t w = tile_window(&g_on[ch]);
        if (w.w <= 0 || w.h <= 0) continue;
        uint32_t need = (((uint32_t)w.w + 31) & ~31u) * (uint32_t)w.h * 3 / 2 * 3;
        if (need > g_room) {
            fprintf(stderr, "xiongmai: no buffers for tile %u (%dx%d)\n", ch + 1, w.w, w.h);
            continue;
        }
        uint32_t r[21];
        memset(r, 0, sizeof r);
        r[1] = ch;
        r[5] = (uint32_t)w.x;
        r[6] = (uint32_t)w.y;
        r[7] = (uint32_t)w.w;
        r[8] = (uint32_t)w.h;
        if (vo_frame_cmd(VO_SET_CHN, r) == 0) {
            g_room -= need;
            g_win[ch] = w;
            if (g_dec_on & 1u << ch) chn_up(ch);
        } else {
            g_missing |= 1u << ch;
        }
    }
}

/* The video layer set up, which frees every channel, and a channel for
 * each tile. 0, or -1 without a layer. g_lock held. */
static int place_tiles(void)
{
    uint32_t r[21];
    pthread_mutex_lock(&g_tlock);
    memcpy(g_on, g_tile, sizeof g_on);
    g_tdirty = 0;
    pthread_mutex_unlock(&g_tlock);
    g_missing = 0;
    pthread_mutex_lock(&g_vlock);
    for (unsigned ch = 0; ch < VO_TILES; ++ch) chn_down(ch);
    if (!g_sized && vo_is_xm8536e()) {
        memset(r, 0, sizeof r);
        r[4] = r[8] = k_modes[0].w;
        r[5] = r[9] = k_modes[0].h;
        g_sized = vo_frame_cmd(VO_SET_LAYER, r) == 0;
    }
    for (int native = g_native;; native = 0) {
        g_lw = native ? k_modes[g_mode].w : g_w;
        g_lh = native ? k_modes[g_mode].h : g_h;
        memset(r, 0, sizeof r);
        r[4] = g_lw;
        r[5] = g_lh;
        r[8] = k_modes[g_mode].w;
        r[9] = k_modes[g_mode].h;
        g_no_layer = vo_frame_cmd(VO_SET_LAYER, r) != 0;
        if (!g_no_layer || !native || (g_lw == g_w && g_lh == g_h)) break;
        /* said once: a layer that fails both ways is tried again on
         * every pass of tiles_thread */
        static int told;
        if (!told) fprintf(stderr, "xiongmai: no %ux%u video layer; the screen's, scaled\n", g_lw, g_lh);
        told = 1;
    }
    if (!g_no_layer) {
        /* The layer's block, as the driver sizes it: three screens, the
         * width rounded up. Tiles that overlap may not all fit. */
        g_room = ((g_lw + 383) & 0xfffffe80u) * g_lh * 3 / 2 * 3;
        place_channels((1u << VO_TILES) - 1);
    }
    pthread_mutex_unlock(&g_vlock);
    return g_no_layer ? -1 : 0;
}

/* The device at mode m, the video layer (the screen) scaled to it with the
 * tiles on it, and the UI's buffer shown again at the new size. 0, or -1
 * and no output is up: output_down clears what was. g_lock held. */
static int output_up(unsigned m)
{
    uint32_t r[21];
    memset(r, 0, sizeof r);
    r[4] = BACKGROUND;
    r[5] = INTF_HDMI | INTF_VGA;
    r[6] = k_modes[m].sync;
    if (vo_cmd(VO_SET_DEV, r)) return -1;
    memset(r, 0, sizeof r);
    vo_cmd(VO_IMG_OFF, r);
    g_ui_on = 0;
    g_mode = (int)m;
    if (place_tiles()) return -1;
    ui_fit(m);
    if (g_ui_front >= 0 && ui_set_img(g_ui_front, m)) return -1;
    g_out_w = k_modes[m].w;
    g_out_h = k_modes[m].h;
    g_out_hz = k_modes[m].hz;
    /* a new timing may set the colour and the cursor plane back */
    picture_apply();
    cur_output(g_out_w, g_out_h);
    fprintf(stderr, "xiongmai: output %ux%u@%u on HDMI+VGA, the video layer %ux%u%s\n", g_out_w, g_out_h,
            g_out_hz, g_lw, g_lh, g_native ? "" : ", scaled to it");
    return 0;
}

/* The UI off, and no mode. g_lock held. */
static void output_down(void)
{
    uint32_t r[21];
    memset(r, 0, sizeof r);
    ioctl(g_fd, VO_IMG_OFF, r);
    g_ui_on = 0;
    cur_output(0, 0);
    pthread_mutex_lock(&g_vlock);
    for (unsigned ch = 0; ch < VO_TILES; ++ch) chn_down(ch);
    pthread_mutex_unlock(&g_vlock);
    g_mode = -1;
    g_no_layer = 0;
    g_missing = 0;
    g_out_w = g_out_h = g_out_hz = 0;
}

/* The tiles' changes, put on the display: a new layout is one call after
 * another, so a moment after the first. What the driver refuses is tried
 * again every TILES_RETRY_S; a channel without the others, which then
 * stay as they are. */
static void *tiles_thread(void *arg)
{
    vg_thread_name("tiles");
    (void)arg;
    pthread_mutex_lock(&g_tlock);
    while (!g_tstop) {
        struct timespec t;
        clock_gettime(CLOCK_MONOTONIC, &t);
        t.tv_sec += TILES_RETRY_S;
        while (!g_tdirty && !g_tstop && pthread_cond_timedwait(&g_tcond, &g_tlock, &t) != ETIMEDOUT) {}
        if (g_tstop) break;
        int dirty = g_tdirty;
        pthread_mutex_unlock(&g_tlock);
        if (dirty) nanosleep(&(struct timespec){ 0, 20000000 }, NULL);
        pthread_mutex_lock(&g_lock);
        int up = g_mode >= 0;
        if (up && (dirty || g_no_layer)) {
            place_tiles();
        } else if (up && g_missing) {
            pthread_mutex_lock(&g_vlock);
            place_channels(g_missing);
            pthread_mutex_unlock(&g_vlock);
        }
        pthread_mutex_lock(&g_tlock);
        /* output_up places them: not after g_lock, or a change since then
         * would be forgotten */
        if (!up) g_tdirty = 0;
        pthread_mutex_unlock(&g_lock);
    }
    pthread_mutex_unlock(&g_tlock);
    return NULL;
}

/* ---- hal_display.h: the output mode ---------------------------------------------- */

int hal_display_modes(vg_mode_t *out, int max)
{
    int n = 0;
    if (g_fd < 0) return 0;
    for (unsigned i = 0; i < sizeof k_modes / sizeof k_modes[0] && n < max; ++i)
        out[n++] = (vg_mode_t){ k_modes[i].w, k_modes[i].h, k_modes[i].hz };
    return n;
}

void hal_display_mode(vg_mode_t *cur)
{
    pthread_mutex_lock(&g_lock);
    *cur = (vg_mode_t){ g_out_w, g_out_h, g_out_hz };
    pthread_mutex_unlock(&g_lock);
}

int hal_display_set_mode(const vg_mode_t *m)
{
    int i = mode_index(m), rc = 0;
    if (i < 0 || g_fd < 0) return -1;
    pthread_mutex_lock(&g_lock);
    if (i != g_mode) {
        int old = g_mode;
        output_down();
        rc = output_up((unsigned)i);
        if (rc) {
            fprintf(stderr, "xiongmai: output %ux%u@%u failed\n", m->w, m->h, m->hz);
            output_down();
            if (old >= 0 && output_up((unsigned)old)) {
                fprintf(stderr, "xiongmai: the last output failed too: no output\n");
                output_down();
            }
        }
    }
    pthread_mutex_unlock(&g_lock);
    return rc;
}

/* A detailed timing descriptor's mode, 18 bytes at d: 0, or -1 for a
 * monitor descriptor or an interlaced one. */
static int dtd_mode(const uint8_t *d, vg_mode_t *m)
{
    unsigned pclk = d[0] | d[1] << 8;                       /* 10 kHz */
    if (!pclk || d[17] & 0x80) return -1;
    unsigned hact = d[2] | (d[4] & 0xf0u) << 4, hbl = d[3] | (d[4] & 0x0fu) << 8;
    unsigned vact = d[5] | (d[7] & 0xf0u) << 4, vbl = d[6] | (d[7] & 0x0fu) << 8;
    unsigned long tot = (unsigned long)(hact + hbl) * (vact + vbl);
    if (!hact || !vact || !tot) return -1;
    /* 59.94 Hz counts as 60 */
    *m = (vg_mode_t){ hact, vact, (unsigned)((pclk * 10000ul + tot / 2) / tot) };
    return 0;
}

/* The offered mode for w x h at hz, give or take one: a k_modes index or -1. */
static int offered(unsigned w, unsigned h, unsigned hz)
{
    for (unsigned i = 0; i < sizeof k_modes / sizeof k_modes[0]; ++i)
        if (k_modes[i].w == w && k_modes[i].h == h && k_modes[i].hz + 1 >= hz && k_modes[i].hz <= hz + 1)
            return (int)i;
    return -1;
}

/* A CTA-861 short video descriptor's VIC, and whether the monitor marks it
 * native (an SVD of 129..192 is VIC 1..64 so marked; CTA-861-F 7.5.1). */
static unsigned svd_vic(unsigned svd, int *native)
{
    *native = svd >= 129 && svd <= 192;
    return *native ? svd - 128 : svd;
}

/* The offered mode of CTA-861 VIC `vic` (720p60, 1080p60, 1080p30): a
 * k_modes index or -1. */
static int vic_mode(unsigned vic)
{
    switch (vic) {
    case 4:  return offered(1280, 720, 60);
    case 16: return offered(1920, 1080, 60);
    case 34: return offered(1920, 1080, 30);
    }
    return -1;
}

/* A standard timing's mode (EDID 3.9), 2 bytes at t: 0, or -1 unused. */
static int std_mode(const uint8_t *t, int v13, vg_mode_t *m)
{
    if ((t[0] == 1 && t[1] == 1) || !t[0]) return -1;
    unsigned w = (t[0] + 31u) * 8, h;
    switch (t[1] >> 6) {
    case 0:  h = v13 ? w : w * 10 / 16; break;          /* 1:1 before EDID 1.3, then 16:10 */
    case 1:  h = w * 3 / 4; break;
    case 2:  h = w * 4 / 5; break;
    default: h = w * 9 / 16; break;
    }
    *m = (vg_mode_t){ w, h, (t[1] & 63u) + 60 };
    return 0;
}

static int sum_ok(const uint8_t *b)
{
    uint8_t s = 0;
    for (int i = 0; i < 128; ++i) s = (uint8_t)(s + b[i]);
    return s == 0;
}

/* Mode i better than mode best: more pixels, then a higher rate. */
static int better(int i, int best)
{
    if (i < 0) return 0;
    if (best < 0) return 1;
    unsigned a = k_modes[i].w * k_modes[i].h, b = k_modes[best].w * k_modes[best].h;
    return a != b ? a > b : k_modes[i].hz > k_modes[best].hz;
}

static int mode_of(int i, vg_mode_t *m)
{
    if (i < 0) return -1;
    *m = (vg_mode_t){ k_modes[i].w, k_modes[i].h, k_modes[i].hz };
    return 0;
}

/* The monitor's own mode, from the EDID open_vo read on its last hot-plug,
 * when it is an offered one: the preferred detailed timing (the first one,
 * marked so in EDID 1.3, always in 1.4), else a CTA video mode marked
 * native, else the first detailed timing. A monitor whose native mode is not
 * offered (a 4K or 1366x768 one) gets the largest offered mode it lists, in
 * its timings, standard timings or CTA video modes, as what it says it
 * takes. Blocks whose checksum is wrong are not read. */
int hal_display_preferred(vg_mode_t *m)
{
    static const uint8_t head[8] = { 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0 };
    struct vo_edid e;
    int fd = g_fd, own = 0;
    if (fd < 0) {
        fd = open("/dev/vo", O_RDWR | O_CLOEXEC);
        own = fd >= 0;
    }
    memset(&e, 0, sizeof e);
    int rc = fd >= 0 ? ioctl(fd, VO_EDID, &e) : -1;
    if (own) close(fd);
    const uint8_t *b = e.raw;
    if (rc != 0 || memcmp(b, head, sizeof head) || !sum_ok(b)) return -1;
    int v14 = b[18] == 1 && b[19] >= 4, v13 = b[18] == 1 && b[19] >= 3;
    vg_mode_t d;
    int first = dtd_mode(b + 54, &d) == 0 ? offered(d.w, d.h, d.hz) : -1;
    if (first >= 0 && (v14 || b[24] & 0x02)) return mode_of(first, m);
    const uint8_t *x = b[126] >= 1 && b[128] == 2 && sum_ok(b + 128) ? b + 128 : NULL;
    unsigned dtds = x ? x[2] : 0;                           /* where the extension's timings start */
    if (x && (dtds < 4 || dtds > 127)) x = NULL;
    int best = -1, native = -1;
    if (x)
        for (unsigned at = 4; at < dtds; at += 1u + (x[at] & 31u)) {
            unsigned tag = x[at] >> 5, len = x[at] & 31u;
            for (unsigned k = 1; tag == 2 && k <= len && at + k < dtds; ++k) {
                int nat, i = vic_mode(svd_vic(x[at + k], &nat));
                if (nat && native < 0) native = i;
                if (better(i, best)) best = i;
            }
        }
    if (native >= 0) return mode_of(native, m);
    if (first >= 0) return mode_of(first, m);
    for (int k = 1; k < 4; ++k)
        if (dtd_mode(b + 54 + 18 * k, &d) == 0 && better(offered(d.w, d.h, d.hz), best))
            best = offered(d.w, d.h, d.hz);
    for (int k = 0; k < 8; ++k)
        if (std_mode(b + 38 + 2 * k, v13, &d) == 0 && better(offered(d.w, d.h, d.hz), best))
            best = offered(d.w, d.h, d.hz);
    for (unsigned at = dtds; x && at + 18 <= 127; at += 18)
        if (dtd_mode(x + at, &d) == 0 && better(offered(d.w, d.h, d.hz), best))
            best = offered(d.w, d.h, d.hz);
    return mode_of(best, m);
}

/* ---- the colour controls (Display -> Picture) ------------------------------------ */

/* HDMI's and VGA's, open_vo's order {luma, saturation, contrast, hue},
 * each 0..100 with 50 as it was. g_lock held. */
static int picture_apply(void)
{
    if (!g_pic_set || g_fd < 0) return 0;
    uint32_t r[21];
    int rc = 0;
    for (int k = 0; k < 2; ++k) {
        memset(r, 0, sizeof r);
        r[4] = g_pic.luma;
        r[5] = g_pic.saturation;
        r[6] = g_pic.contrast;
        r[7] = g_pic.hue;
        rc |= vo_cmd(k ? VO_CSC_VGA : VO_CSC_HDMI, r);
    }
    return rc ? -1 : 0;
}

static unsigned pct(unsigned v) { return v > 100 ? 100 : v; }

int hal_display_set_picture(const vg_picture_t *p)
{
    pthread_mutex_lock(&g_lock);
    g_pic = (vg_picture_t){ pct(p->luma), pct(p->contrast), pct(p->hue), pct(p->saturation), p->sharpness };
    g_pic_set |= g_pic.luma != 50 || g_pic.contrast != 50 || g_pic.hue != 50 || g_pic.saturation != 50;
    int rc = picture_apply();
    pthread_mutex_unlock(&g_lock);
    return rc;
}

/* ---- the pointer ----------------------------------------------------------------- */

/* The arrow at the output's scale (into g_cur.pic, 32 pixels a row), as
 * the plane will show it. g_clock held. */
static void cur_scale(void)
{
    unsigned cw = (unsigned)g_cur.w * g_cur.sx / g_w, ch = (unsigned)g_cur.h * g_cur.sy / g_h;
    cw = (cw + 1) & ~1u;                        /* rows of whole 32-bit words */
    if (cw > CUR_SIDE) cw = CUR_SIDE;
    if (ch > CUR_SIDE) ch = CUR_SIDE;
    if (cw < 2) cw = 2;
    if (!ch) ch = 1;
    memset(g_cur.pic, 0, sizeof g_cur.pic);
    for (unsigned y = 0; y < ch; ++y)
        for (unsigned x = 0; x < cw; ++x) {
            uint32_t s = g_cur.argb[(y * (unsigned)g_cur.h / ch) * CUR_SIDE + x * (unsigned)g_cur.w / cw];
            if (s >> 24 < 128) continue;
            uint16_t p = (uint16_t)((s >> 9 & 0x7c00) | (s >> 6 & 0x03e0) | (s >> 3 & 0x001f));
            g_cur.pic[y * CUR_SIDE + x] = p ? p : 1;   /* 0 would be transparent: black is 1 */
        }
    g_cur.cw = (int)cw;
    g_cur.ch = (int)ch;
    g_cur.packed = 0;                           /* to be put on the plane again */
}

/* The bitmap on the plane, its rows `w` pixels long: the plane reads them
 * as long as its window is wide (on the NBD88X09S-KL a 32-pixel row with an
 * 18-pixel window garbled the arrow). g_clock held. 0 or -1. */
static int cur_pack(unsigned w)
{
    uint16_t bmp[CUR_SIDE * CUR_SIDE];
    memset(bmp, 0, sizeof bmp);
    for (int y = 0; y < g_cur.ch; ++y) memcpy(bmp + y * w, g_cur.pic + y * CUR_SIDE, w * 2);
    uint32_t r[21];
    memset(r, 0, sizeof r);
    r[4] = (uint32_t)(uintptr_t)bmp;
    r[5] = (uint32_t)(w * (unsigned)g_cur.ch * 2 + 3) & ~3u;
    if (ioctl(g_fd, VO_CUR_PIC, r) != 0) {
        fprintf(stderr, "xiongmai: the pointer's picture: %s\n", strerror(errno));
        g_cur.packed = 0;
        return -1;
    }
    g_cur.packed = (int)w;
    return 0;
}

/* The pointer where it is now, on or off. Near the right or bottom edge the
 * window is cut down, and the bitmap packed at the narrower width: the
 * arrow is clipped there and its tip stays on the pointer (open_vo would
 * move a window that runs past the width back inside it). The effect
 * word's +0x902c byte is the plane's opacity: with 0 nothing shows.
 * g_clock held. 0 or -1. */
static int cur_put(void)
{
    if (g_fd < 0 || !g_cur.w || !g_cur.sx || !g_cur.sy) return 0;
    uint32_t r[21], x, y, w, h;
    x = (uint32_t)__atomic_load_n(&g_cur.x, __ATOMIC_RELAXED) * g_cur.sx / g_w;
    y = (uint32_t)__atomic_load_n(&g_cur.y, __ATOMIC_RELAXED) * g_cur.sy / g_h;
    if (x >= g_cur.sx - 1) x = g_cur.sx - 2;
    if (y >= g_cur.sy) y = g_cur.sy - 1;
    w = (uint32_t)g_cur.cw < g_cur.sx - x ? (uint32_t)g_cur.cw : (g_cur.sx - x) & ~1u;
    h = (uint32_t)g_cur.ch < g_cur.sy - y ? (uint32_t)g_cur.ch : g_cur.sy - y;
    int rc = 0;
    if ((uint32_t)g_cur.packed != w) rc = cur_pack(w);
    memset(r, 0, sizeof r);
    r[4] = 0;                                   /* ARGB1555 */
    r[5] = x;
    r[6] = y;
    r[7] = w;
    r[8] = h;
    r[9] = 0xff00;                              /* opaque */
    rc |= ioctl(g_fd, VO_CUR_ATTR, r);
    memset(r, 0, sizeof r);
    rc |= ioctl(g_fd, __atomic_load_n(&g_cur.on, __ATOMIC_RELAXED) ? VO_CUR_ON : VO_CUR_OFF, r);
    return rc ? -1 : 0;
}

/* g_clock let go, after putting on the plane a move or a show that found it
 * taken (they never wait for it: hal_ui.h). */
static void cur_release(void)
{
    for (;;) {
        if (__atomic_exchange_n(&g_cur.pend, 0, __ATOMIC_ACQ_REL)) cur_put();
        pthread_mutex_unlock(&g_clock);
        if (!__atomic_load_n(&g_cur.pend, __ATOMIC_ACQUIRE) || pthread_mutex_trylock(&g_clock)) return;
    }
}

/* The output at w x h (0 x 0: none): the arrow scaled to it. g_lock held. */
static void cur_output(unsigned w, unsigned h)
{
    pthread_mutex_lock(&g_clock);
    g_cur.sx = w;
    g_cur.sy = h;
    if (w && g_cur.w) {
        cur_scale();
        cur_put();
    } else if (!w && g_cur.w && g_fd >= 0) {
        uint32_t r[21];
        memset(r, 0, sizeof r);
        ioctl(g_fd, VO_CUR_OFF, r);
    }
    cur_release();
}

/* -1 (LVGL draws the pointer then) when open_vo refuses the plane. */
int vo_cursor_create(const uint32_t *argb, int w, int h)
{
    if (!argb || w <= 0 || h <= 0 || w > CUR_SIDE || h > CUR_SIDE || g_fd < 0) return -1;
    pthread_mutex_lock(&g_clock);
    memset(g_cur.argb, 0, sizeof g_cur.argb);
    for (int y = 0; y < h; ++y) memcpy(g_cur.argb + y * CUR_SIDE, argb + y * w, (size_t)w * 4);
    g_cur.w = w;
    g_cur.h = h;
    __atomic_store_n(&g_cur.x, (int)g_w / 2, __ATOMIC_RELAXED);
    __atomic_store_n(&g_cur.y, (int)g_h / 2, __ATOMIC_RELAXED);
    __atomic_store_n(&g_cur.on, 0, __ATOMIC_RELAXED);
    int rc = 0;
    if (g_cur.sx) {
        cur_scale();
        rc = cur_put();
    }
    if (rc) {
        uint32_t r[21];
        memset(r, 0, sizeof r);
        ioctl(g_fd, VO_CUR_OFF, r);
        g_cur.w = 0;
    }
    cur_release();
    return rc;
}

/* The newest position or state, put on the plane now unless the plane is
 * being set up (a mode switch): then by whoever is doing that. */
static void cur_poke(void)
{
    __atomic_store_n(&g_cur.pend, 1, __ATOMIC_RELEASE);
    if (pthread_mutex_trylock(&g_clock) == 0) cur_release();
}

void vo_cursor_move(int x, int y)
{
    __atomic_store_n(&g_cur.x, x < 0 ? 0 : x >= (int)g_w ? (int)g_w - 1 : x, __ATOMIC_RELAXED);
    __atomic_store_n(&g_cur.y, y < 0 ? 0 : y >= (int)g_h ? (int)g_h - 1 : y, __ATOMIC_RELAXED);
    cur_poke();
}

void vo_cursor_show(int on)
{
    __atomic_store_n(&g_cur.on, on != 0, __ATOMIC_RELAXED);
    cur_poke();
}

void vo_cursor_delete(void)
{
    pthread_mutex_lock(&g_clock);
    __atomic_store_n(&g_cur.on, 0, __ATOMIC_RELAXED);
    cur_put();
    g_cur.w = 0;
    cur_release();
}

/* ---- hal_display.h: tiles -------------------------------------------------------- */

static void tile_lock(void) { pthread_mutex_lock(&g_tlock); }

static void tile_unlock(int changed)
{
    if (changed) {
        g_tdirty = 1;
        if (g_tup) pthread_cond_signal(&g_tcond);
    }
    pthread_mutex_unlock(&g_tlock);
}

int hal_display_set_tile(int ch, const vg_rect_t *r)
{
    if (ch < 0 || ch >= VO_TILES || r->w <= 0 || r->h <= 0) return -1;
    tile_lock();
    vg_rect_t *o = &g_tile[ch].at;
    int changed = o->x != r->x || o->y != r->y || o->w != r->w || o->h != r->h;
    *o = *r;
    tile_unlock(changed);
    return 0;
}

void hal_display_clear_tile(int ch)
{
    if (ch < 0 || ch >= VO_TILES) return;
    tile_lock();
    int changed = g_tile[ch].at.w > 0;
    g_tile[ch].at.w = 0;
    tile_unlock(changed);
}

void hal_display_set_aspect(int ch, unsigned w, unsigned h, vg_aspect_t how)
{
    if (ch < 0 || ch >= VO_TILES) return;
    vg_ratio_t a = w && h ? (vg_ratio_t){ w, h } : (vg_ratio_t){ 0, 0 };
    tile_lock();
    tile_t *t = &g_tile[ch];
    int changed = t->at.w > 0 && (t->asp.w != a.w || t->asp.h != a.h || t->how != how);
    t->asp = a;
    t->how = how;
    tile_unlock(changed);
}

/* The VO has no scaler per channel: hal_caps()->zoom is 0. */
void hal_display_set_zoom(int ch, const vg_rect_t *z) { (void)ch; (void)z; }

int hal_display_settling(int ch) { return vdec_xm_catching(ch); }

/* ---- start, stop ----------------------------------------------------------------- */

int vo_out_open(unsigned w, unsigned h, const vg_mode_t *out)
{
    unsigned m = 0;
    uint32_t r[21];
    /* NULL: the screen's; "auto" (all zero): the monitor's own, or the
     * screen's without one (hal.h) */
    const vg_mode_t screen = { w, h, 60 };
    vg_mode_t mon;
    if (out && !out->w) out = hal_display_preferred(&mon) == 0 ? &mon : &screen;
    if (!out) out = &screen;
    int found = mode_index(out);
    if (found < 0)
        fprintf(stderr, "xiongmai: output %ux%u@%u not offered; 1920x1080@60\n", out->w, out->h, out->hz);
    else
        m = (unsigned)found;
    g_w = w;
    g_h = h;
    if (!g_scond_ok) {
        int e = cond_init_monotonic(&g_scond);
        if (e) { fprintf(stderr, "xiongmai: no condition for the pictures: %s\n", strerror(e)); goto fail; }
        g_scond_ok = 1;
    }
    g_fd = open("/dev/vo", O_RDWR | O_CLOEXEC);
    if (g_fd < 0) { perror("xiongmai: /dev/vo"); goto fail; }
    memset(r, 0, sizeof r);
    if (vo_cmd(VO_RESET, r)) goto fail;
    g_sized = 0;
    g_mmz = open("/dev/mmz", O_RDWR | O_CLOEXEC);
    if (g_mmz < 0) { perror("xiongmai: /dev/mmz"); goto fail; }
    unsigned bpp = ui_bpp(w);
    if (ui_alloc(&g_ui[0], "vigil_ui0", w, h, bpp) || ui_alloc(&g_ui[1], "vigil_ui1", w, h, bpp)) goto fail;
    if (output_up(m)) {
        /* Without a display vigild does not start, and records nothing. */
        int safe = mode_index(&screen);
        fprintf(stderr, "xiongmai: output %ux%u@%u failed\n", k_modes[m].w, k_modes[m].h, k_modes[m].hz);
        output_down();
        if (safe < 0 || (unsigned)safe == m || output_up((unsigned)safe)) goto fail;
    }
    pthread_mutex_lock(&g_tlock);
    g_tstop = 0;
    int rc = cond_init_monotonic(&g_tcond);
    if (!rc) {
        rc = pthread_create(&g_tthread, NULL, tiles_thread, NULL);
        if (rc) pthread_cond_destroy(&g_tcond);
    }
    g_tup = !rc;
    pthread_mutex_unlock(&g_tlock);
    if (rc) { fprintf(stderr, "xiongmai: no thread for the tiles: %s\n", strerror(rc)); goto fail; }
    return 0;
fail:
    vo_out_close();
    return -1;
}

void vo_out_close(void)
{
    if (g_tup) {
        pthread_mutex_lock(&g_tlock);
        g_tstop = 1;
        pthread_cond_signal(&g_tcond);
        pthread_mutex_unlock(&g_tlock);
        pthread_join(g_tthread, NULL);
        pthread_mutex_lock(&g_tlock);
        g_tup = 0;                              /* no signal after this */
        pthread_mutex_unlock(&g_tlock);
        pthread_cond_destroy(&g_tcond);
    }
    if (g_fd >= 0) {
        output_down();
        close(g_fd);
        g_fd = -1;
    }
    g_ui_front = -1;
    ui_free();
}

/* ---- the UI's buffers (hal_ui_vo.c) ---------------------------------------------- */

/* A buffer to draw into. The driver takes a new image address at once and
 * says nothing of the frame start it is shown from, so the buffer just
 * left may be on the screen for another frame: it is given after that.
 * Waited here and not in vo_ui_show, the time the UI spends drawing
 * counts. */
vo_ui_buf_t *vo_ui_buf(int i)
{
    if ((i != 0 && i != 1) || !g_ui[i].base) return NULL;
    uint64_t free_at = 0;
    pthread_mutex_lock(&g_lock);
    if (g_ui_front >= 0 && i != g_ui_front && g_out_hz)
        free_at = g_ui_at + 1000000000u / g_out_hz + 2000000u;
    pthread_mutex_unlock(&g_lock);
    uint64_t now = now_ns();
    if (free_at > now) nanosleep(&(struct timespec){ 0, (long)(free_at - now) }, NULL);
    return &g_ui[i].buf;
}

/* Buffer i as it is, on the screen or not: to read from. */
vo_ui_buf_t *vo_ui_buf_now(int i)
{
    if ((i != 0 && i != 1) || !g_ui[i].base) return NULL;
    return &g_ui[i].buf;
}

/* The whole buffer: 7 ms for 1280x720 on an XM8536D. */
static int ui_flush(ui_buf_t *u)
{
    struct mmz_rec m;
    memset(&m, 0, sizeof m);
    m.size = u->buf.pitch * u->buf.height;
    m.phys = u->phys;
    m.vaddr = (uint32_t)(uintptr_t)u->base;
    return ioctl(g_mmz, MMZ_FLUSH, &m);
}

/* The image layer to buffer i, flushed out of the cache before, at mode
 * m's size. g_lock held. */
static int ui_set_img(int i, unsigned m)
{
    uint32_t r[21];
    int argb8888 = g_ui[i].buf.bpp == 4;
    memset(r, 0, sizeof r);
    r[4] = (uint32_t)argb8888;                  /* 1 ARGB8888, 0 ARGB1555 */
    r[5] = g_ui[i].phys;
    r[6] = g_ui[i].buf.width;
    r[7] = g_ui[i].buf.height;
    r[10] = k_modes[m].w;
    r[11] = k_modes[m].h;
    /* r[12], the effect word: ARGB8888 0, per-pixel alpha; ARGB1555 the
     * alpha of a pixel with bit 15 set (alpha1, bits 23:16) opaque and of
     * one without (alpha0, 15:8) clear. With alpha1 0 every pixel is
     * transparent. */
    if (!argb8888) r[12] = 0xffu << 16;
    if (ioctl(g_fd, VO_SET_IMG, r) != 0) {
        int e = errno;
        if (argb8888 && e == EINVAL && g_ui[i].buf.width * 4 > VO_IMG_LINE_MAX) {
            /* an open_vo that knows the limit and refuses the line: the
             * UI goes on in ARGB1555, from blank buffers (hal_ui_vo.c
             * draws all of it again when the format changes) */
            fprintf(stderr, "xiongmai: open_vo refuses a %u-byte ARGB8888 line; the UI in ARGB1555\n",
                    g_ui[i].buf.width * 4);
            for (int k = 0; k < 2; ++k) {
                vo_ui_buf_t *b = &g_ui[k].buf;
                b->bpp = 2;
                b->pitch = b->width * 2;
                b->gen++;
                memset(b->map, 0, g_ui[k].cap);
            }
            ui_fit(m);
            return ui_set_img(i, m);
        }
        if (may_log()) fprintf(stderr, "xiongmai: vo ioctl 0x%08x: %s\n", VO_SET_IMG, strerror(e));
        return -1;
    }
    g_ui_at = now_ns();
    if (!g_ui_on) {
        memset(r, 0, sizeof r);
        if (vo_frame_cmd(VO_IMG_ON, r)) return -1;
        g_ui_on = 1;
    }
    return 0;
}

int vo_ui_show(int i)
{
    if (g_fd < 0 || (i != 0 && i != 1) || !g_ui[i].base) return -1;
    int rc = ui_flush(&g_ui[i]);
    int e = errno;
    pthread_mutex_lock(&g_lock);
    if (rc) {
        if (may_log()) fprintf(stderr, "xiongmai: flushing the UI: %s\n", strerror(e));
    } else {
        rc = g_mode < 0 ? -1 : ui_set_img(i, (unsigned)g_mode);
    }
    if (rc == 0) g_ui_front = i;
    pthread_mutex_unlock(&g_lock);
    return rc;
}

/* No TV (CVBS) output driven here (hal_caps()->tv_out 0). */
int hal_display_set_tv(int standard, unsigned margin_pct)
{
    (void)standard, (void)margin_pct;
    return -1;
}

void hal_display_set_ui_depth(int bits) { (void)bits; }

/* ---- the channels' buffers, for the decoder (vdec_xm.c) -------------------------- */

void vo_video_lock(void) { pthread_mutex_lock(&g_vlock); }
void vo_video_unlock(void) { pthread_mutex_unlock(&g_vlock); }

/* A decoder on channel ch (or none): its channel enabled and shown where
 * its tile is placed, hidden (the background shows) without one. */
void vo_chn_decoding(int ch, int on)
{
    if (ch < 0 || ch >= VO_TILES || g_fd < 0) return;
    pthread_mutex_lock(&g_lock);
    pthread_mutex_lock(&g_vlock);
    if (on) {
        g_dec_on |= 1u << ch;
        if (g_mode >= 0 && !g_no_layer && g_on[ch].at.w > 0 && !(g_missing & 1u << ch) &&
            !(g_chn_up & 1u << ch))
            chn_up((unsigned)ch);
    } else {
        g_dec_on &= ~(1u << ch);
        chn_down((unsigned)ch);
    }
    pthread_mutex_unlock(&g_vlock);
    pthread_mutex_unlock(&g_lock);
}

/* A free buffer of channel ch's (vo_video_lock held): 0, or -1 when the
 * channel is not up or all three are taken or on screen. */
int vo_chn_buf_get(int ch, vo_chn_buf_t *b)
{
    uint32_t r[21];
    if (ch < 0 || ch >= VO_TILES || !(g_chn_up & 1u << ch)) return -1;
    memset(r, 0, sizeof r);
    r[1] = (uint32_t)ch;
    if (ioctl(g_fd, VO_BUF_GET, r) != 0) return -1;
    /* open_vo gives the stride and the height, not the width (its buffers
     * never have one set): the window's, as placed */
    *b = (vo_chn_buf_t){ .y = r[4], .c = r[5], .stride = r[8], .w = (uint32_t)g_win[ch].w, .h = r[10],
                         .cookie = r[14] };
    if (!b->y || !b->h || !b->w || b->w > b->stride) {
        /* taken all the same: it has to go back, or open_vo never sets a
         * layer up again (it waits for buffers taken) */
        vo_chn_buf_put(ch, b, 0);
        return -1;
    }
    if (b->stride != ((b->w + 15) & ~15u) && b->stride == ((b->w + 31) & ~31u)) g_round = 32;
    return 0;
}

/* The buffer filled, shown from the next frame (vo_video_lock held, the
 * same hold as its vo_chn_buf_get). open_vo has no way to give a buffer
 * back unshown: with whole 0 (the picture failed) it is on the screen, and
 * in the Console, but is no still. */
void vo_chn_buf_put(int ch, const vo_chn_buf_t *b, int whole)
{
    uint32_t r[21];
    memset(r, 0, sizeof r);
    r[1] = (uint32_t)ch;
    r[14] = b->cookie;
    if (ioctl(g_fd, VO_BUF_PUT, r) != 0) return;
    if (!b->y || !b->c || !b->w || !b->h || b->w > b->stride) return;
    pthread_mutex_lock(&g_slock);
    g_shown[ch].b = *b;
    g_shown[ch].at = g_win[ch];
    g_shown[ch].lw = g_lw;
    g_shown[ch].lh = g_lh;
    if (whole) {
        g_shown[ch].n++;
        pthread_cond_broadcast(&g_scond);
    }
    pthread_mutex_unlock(&g_slock);
}

int vo_chn_geometry(int ch, unsigned *w, unsigned *h, unsigned *stride)
{
    if (ch < 0 || ch >= VO_TILES) return -1;
    pthread_mutex_lock(&g_vlock);
    int up = (g_chn_up & 1u << ch) != 0 && g_win[ch].w > 0;
    if (up) {
        *w = (unsigned)g_win[ch].w;
        *h = (unsigned)g_win[ch].h;
        /* open_vo's own: the XM8536E's rounds the window's width to 16, the
         * XM8536D's to 32. That is learnt from the first buffer where
         * the two differ: its picture and those waiting behind it are
         * dropped (vdec_out_show), once a run. */
        *stride = (*w + g_round - 1) & ~(g_round - 1);
    }
    pthread_mutex_unlock(&g_vlock);
    return up ? 0 : -1;
}

void vo_out_native_video(int on)
{
    pthread_mutex_lock(&g_lock);
    if (g_native != !!on) {
        g_native = !!on;
        if (g_mode >= 0 && place_tiles() == 0)
            fprintf(stderr, "xiongmai: the video layer %ux%u%s\n", g_lw, g_lh,
                    g_lw == k_modes[g_mode].w && g_lh == k_modes[g_mode].h ? ", the output's own" : ", scaled to it");
    }
    pthread_mutex_unlock(&g_lock);
}

/* ---- hal_display.h: the video read back (the Console, the stills) ---------------- */

/* Channel ch's newest picture, mapped to read (uncached: open_vo's block);
 * the mapping at *base, *len bytes, for shown_unmap. 0, or -1 without
 * one. g_slock held: the channels go down, and forget their pictures,
 * before /dev/mmz is closed. */
static int shown_map(int ch, sp420_t *p, void **base, size_t *len)
{
    const vo_chn_buf_t *b = &g_shown[ch].b;
    if (!b->y || b->c < b->y) return -1;
    uint32_t from = b->y & ~0xfffu;
    *len = (b->c - from + (size_t)b->stride * (b->h / 2) + 0xfff) & ~(size_t)0xfff;
    *base = mmap(NULL, *len, PROT_READ, MAP_SHARED, g_mmz, (off_t)from);
    if (*base == MAP_FAILED) {
        static int told;
        if (!told) perror("xiongmai: mmap a tile's picture");
        told = 1;
        return -1;
    }
    const unsigned char *m = *base;
    *p = (sp420_t){ m + (b->y - from), m + (b->c - from), b->w & ~1u, b->h & ~1u, b->stride, b->stride, 0 };
    g_shown[ch].readers++;
    return 0;
}

static void shown_unmap(int ch, void *base, size_t len)
{
    munmap(base, len);
    pthread_mutex_lock(&g_slock);
    if (--g_shown[ch].readers == 0) pthread_cond_broadcast(&g_scond);
    pthread_mutex_unlock(&g_slock);
}

/* Nothing to keep: the buffers are open_vo's, there anyway. */
void hal_display_grab_keep(int on) { (void)on; }

int hal_display_grab(const hal_pic_t *pic)
{
    int drawn = 0;
    for (int ch = 0; ch < VO_TILES; ++ch) {
        sp420_t p;
        void *base;
        size_t len;
        vg_rect_t r = { 0, 0, 0, 0 };
        pthread_mutex_lock(&g_slock);
        int have = shown_map(ch, &p, &base, &len) == 0;
        if (have) {
            /* the window, from the layer's pixels to the screen's, even */
            const vg_rect_t *a = &g_shown[ch].at;
            int64_t lw = g_shown[ch].lw, lh = g_shown[ch].lh;
            int x1 = (int)((int64_t)(a->x + a->w) * pic->w / lw), y1 = (int)((int64_t)(a->y + a->h) * pic->h / lh);
            r.x = (int)((int64_t)a->x * pic->w / lw) & ~1;
            r.y = (int)((int64_t)a->y * pic->h / lh) & ~1;
            r.w = ((x1 < (int)pic->w ? x1 : (int)pic->w) & ~1) - r.x;
            r.h = ((y1 < (int)pic->h ? y1 : (int)pic->h) & ~1) - r.y;
        }
        pthread_mutex_unlock(&g_slock);
        if (!have) continue;
        unsigned char *row = r.x >= 0 && r.y >= 0 && r.w >= 2 && r.h >= 2 ? malloc(p.ys) : NULL;
        if (row) {
            sp420_draw(pic, &r, &p, row);
            drawn = 1;
        }
        free(row);
        shown_unmap(ch, base, len);
    }
    return drawn ? 0 : -1;
}

int hal_display_still(int ch, hal_pic_t *pic, int timeout_ms)
{
    if (ch < 0 || ch >= VO_TILES) return -1;
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    t.tv_sec += timeout_ms / 1000;
    t.tv_nsec += (timeout_ms % 1000) * 1000000L;
    if (t.tv_nsec >= 1000000000L) t.tv_nsec -= 1000000000L, ++t.tv_sec;
    sp420_t p;
    void *base;
    size_t len;
    /* the next picture: the one there is older than the asking. None comes
     * while it catches up, as those are not shown. */
    pthread_mutex_lock(&g_slock);
    unsigned n = g_shown[ch].n;
    while (g_shown[ch].up && g_shown[ch].n == n && pthread_cond_timedwait(&g_scond, &g_slock, &t) != ETIMEDOUT) {}
    int have = g_shown[ch].up && g_shown[ch].n != n && shown_map(ch, &p, &base, &len) == 0;
    pthread_mutex_unlock(&g_slock);
    if (!have) return -1;
    int rc = sp420_copy(&p, NULL, pic);
    shown_unmap(ch, base, len);
    return rc;
}
