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
 * video layer: vigil's screen is 1280x720 on every platform.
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
#include "vo_out.h"

#define VO_RESET     0x4f00u
#define VO_SET_DEV   0x40504f01u
#define VO_SET_CHN   0x40504f02u
#define VO_SET_LAYER 0x40504f05u
#define VO_SET_IMG   0x40504f06u
#define VO_IMG_ON    0x40504f07u
#define VO_IMG_OFF   0x40504f08u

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

typedef struct {
    vo_ui_buf_t buf;
    uint32_t  phys;
    void     *base;
    size_t    len;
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
static unsigned  g_w, g_h;                  /* the screen: the video layer */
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
static int ui_alloc(ui_buf_t *u, const char *name, unsigned w, unsigned h)
{
    struct mmz_rec r;
    uint32_t size = w * h * 4;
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
    u->buf = (vo_ui_buf_t){ .map = u->base, .pitch = w * 4, .width = w, .height = h };
    memset(u->base, 0, size);                   /* transparent */
    return 0;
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

/* The part of its tile a channel covers. The VO cannot crop: fill fits. */
static vg_rect_t tile_window(const tile_t *t)
{
    return aspect_fit(&t->at, t->how == VG_ASPECT_STRETCH ? (vg_ratio_t){ 0, 0 } : t->asp, 2);
}

/* A channel in the window of each tile in `which` (bit ch). g_lock held. */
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
        if (vo_frame_cmd(VO_SET_CHN, r) == 0) g_room -= need;
        else g_missing |= 1u << ch;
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
    memset(r, 0, sizeof r);
    r[4] = g_w;
    r[5] = g_h;
    r[8] = k_modes[g_mode].w;
    r[9] = k_modes[g_mode].h;
    g_missing = 0;
    g_no_layer = vo_frame_cmd(VO_SET_LAYER, r) != 0;
    if (g_no_layer) return -1;
    /* The layer's block, as the driver sizes it: three screens, the width
     * rounded up. Tiles that overlap may not all fit. */
    g_room = ((g_w + 383) & 0xfffffe80u) * g_h * 3 / 2 * 3;
    place_channels((1u << VO_TILES) - 1);
    return 0;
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
    if (g_ui_front >= 0 && ui_set_img(g_ui_front, m)) return -1;
    g_out_w = k_modes[m].w;
    g_out_h = k_modes[m].h;
    g_out_hz = k_modes[m].hz;
    fprintf(stderr, "xiongmai: output %ux%u@%u on HDMI+VGA, a %ux%u layer scaled to it\n", g_out_w, g_out_h,
            g_out_hz, g_w, g_h);
    return 0;
}

/* The UI off, and no mode. g_lock held. */
static void output_down(void)
{
    uint32_t r[21];
    memset(r, 0, sizeof r);
    ioctl(g_fd, VO_IMG_OFF, r);
    g_ui_on = 0;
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
        if (up && (dirty || g_no_layer)) place_tiles();
        else if (up && g_missing) place_channels(g_missing);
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

int hal_display_preferred(vg_mode_t *m) { (void)m; return -1; }   /* the EDID is not read */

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

int hal_display_settling(int ch) { (void)ch; return 0; }

/* ---- start, stop ----------------------------------------------------------------- */

int vo_out_open(unsigned w, unsigned h, const vg_mode_t *out)
{
    unsigned m = 0;
    uint32_t r[21];
    /* "auto": the monitor's own mode is not known, so the screen's (hal.h) */
    const vg_mode_t screen = { w, h, 60 };
    if (!out || !out->w) out = &screen;
    int found = mode_index(out);
    if (found < 0)
        fprintf(stderr, "xiongmai: output %ux%u@%u not offered; 1920x1080@60\n", out->w, out->h, out->hz);
    else
        m = (unsigned)found;
    g_w = w;
    g_h = h;
    g_fd = open("/dev/vo", O_RDWR | O_CLOEXEC);
    if (g_fd < 0) { perror("xiongmai: /dev/vo"); goto fail; }
    memset(r, 0, sizeof r);
    if (vo_cmd(VO_RESET, r)) goto fail;
    g_mmz = open("/dev/mmz", O_RDWR | O_CLOEXEC);
    if (g_mmz < 0) { perror("xiongmai: /dev/mmz"); goto fail; }
    if (ui_alloc(&g_ui[0], "vigil_ui0", w, h) || ui_alloc(&g_ui[1], "vigil_ui1", w, h)) goto fail;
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
    memset(r, 0, sizeof r);
    r[4] = 1;                                   /* ARGB8888 */
    r[5] = g_ui[i].phys;
    r[6] = g_ui[i].buf.width;
    r[7] = g_ui[i].buf.height;
    r[10] = k_modes[m].w;
    r[11] = k_modes[m].h;
    /* r[12], the effect word, 0: per-pixel alpha */
    if (vo_frame_cmd(VO_SET_IMG, r)) return -1;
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
