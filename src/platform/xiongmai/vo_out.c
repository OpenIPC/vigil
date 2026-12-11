/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vo_out.c — the mosaic's output on the Xiongmai NVRs' display, through
 * openxiongmai's open_vo (/dev/vo): kms.h's back buffer and flip, the
 * parts mosaic.c uses, without DRM.
 *
 * The VO's video layer is the screen's size (1280x720) and its scaler
 * stretches it to the output mode. One channel covers the layer; it has
 * three NV12 buffers in the layer's MMZ block that the driver hands out
 * and takes back (0x1b / 0x1c), showing the older of the next two filled
 * ones at the frame interrupt. They rotate in the driver's order, so the
 * mosaic is composed in two buffers of our own (cached memory: the CPU
 * draws and reads them) and each flip copies the whole picture into the
 * channel buffer the driver gives.
 *
 * The UI (ui_plane.c) is on the image layer above, ARGB8888 in two MMZ
 * blocks, scaled to the output like the video layer.
 *
 * The ioctls take 21 words, {dev, chn, -, -, values from word 4}. */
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

#include "kms.h"
#include "mosaic.h"
#include "vo_out.h"

#define VO_RESET     0x4f00u
#define VO_SET_DEV   0x40504f01u
#define VO_SET_CHN   0x40504f02u
#define VO_CHN_ON    0x40504f03u
#define VO_CHN_OFF   0x40504f04u
#define VO_SET_LAYER 0x40504f05u
#define VO_SET_IMG   0x40504f06u
#define VO_IMG_ON    0x40504f07u
#define VO_IMG_OFF   0x40504f08u
#define VO_CHN_SHOW  0x40504f0du
#define VO_CHN_HIDE  0x40504f0eu
#define VO_GET_BUF   0x40504f1bu
#define VO_PUT_BUF   0x40504f1cu

#define INTF_VGA  0x04u
#define INTF_HDMI 0x20u
/* Where no channel is: 0x00YYUUVV (0 is green). */
#define BACKGROUND 0x00108080u
#define CHN 0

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
    kms_buf_t buf;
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
typedef struct {
    uint32_t phys, size;
    uint8_t *virt;
    void    *base;
    size_t   len;
} map_t;

/* The output's state, against a mode switch (the main thread) under the
 * compositor's and the UI's flips. */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int       g_fd = -1, g_mem = -1;
static int       g_mode = -1;               /* k_modes index; -1 no output */
static int       g_ui_front = -1;           /* the UI buffer on the image layer */
static kms_buf_t g_buf[2];
static int       g_back;
static int       g_shown;
static int       g_sent;                    /* a picture went to the channel since it is on */
static uint32_t  g_held[21];                /* a buffer the driver gave, not filled */
static int       g_holds;
static map_t     g_maps[3];
static unsigned  g_out_w, g_out_h, g_out_hz;
/* The last flipped mosaic, for a snapshot (kms_request_shot). */
static const char *volatile g_shot;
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

/* The channel's buffers stay where the channel put them: their mappings
 * are kept for the life of the output. */
static uint8_t *map_buf(uint32_t phys, uint32_t size)
{
    map_t *free_slot = NULL;
    for (unsigned i = 0; i < sizeof g_maps / sizeof g_maps[0]; ++i) {
        if (g_maps[i].base && g_maps[i].phys == phys && g_maps[i].size >= size) return g_maps[i].virt;
        if (!g_maps[i].base && !free_slot) free_slot = &g_maps[i];
    }
    if (!free_slot) return NULL;
    uint32_t off = phys & 0xfff;
    free_slot->len = (size + off + 0xfff) & ~0xfffu;
    free_slot->base = mmap(NULL, free_slot->len, PROT_READ | PROT_WRITE, MAP_SHARED, g_mem, (off_t)(phys - off));
    if (free_slot->base == MAP_FAILED) {
        if (may_log()) perror("xiongmai: mmap /dev/mem");
        memset(free_slot, 0, sizeof *free_slot);
        return NULL;
    }
    free_slot->phys = phys;
    free_slot->size = size;
    free_slot->virt = (uint8_t *)free_slot->base + off;
    return free_slot->virt;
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
    u->buf = (kms_buf_t){ .fd = -1, .map = u->base, .pitch = w * 4, .width = w, .height = h };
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
static int show_locked(const kms_buf_t *b);

/* The device at mode m, the video layer (the screen) scaled to it, the
 * channel on, and the UI's buffer shown again at the new size. The
 * channel is shown at the next flip. 0, or -1 and no output is up:
 * output_down clears what was. g_lock held. */
static int output_up(unsigned m)
{
    uint32_t r[21];
    unsigned w = g_buf[0].width, h = g_buf[0].height;
    memset(r, 0, sizeof r);
    r[4] = BACKGROUND;
    r[5] = INTF_HDMI | INTF_VGA;
    r[6] = k_modes[m].sync;
    if (vo_cmd(VO_SET_DEV, r)) return -1;
    memset(r, 0, sizeof r);
    vo_cmd(VO_IMG_OFF, r);
    g_ui_on = 0;
    memset(r, 0, sizeof r);
    r[4] = w;
    r[5] = h;
    r[8] = k_modes[m].w;
    r[9] = k_modes[m].h;
    if (vo_cmd(VO_SET_LAYER, r)) return -1;
    memset(r, 0, sizeof r);
    r[1] = CHN;
    r[7] = w;
    r[8] = h;
    if (vo_cmd(VO_SET_CHN, r)) return -1;
    memset(r, 0, sizeof r);
    r[1] = CHN;
    if (vo_cmd(VO_CHN_ON, r)) return -1;
    if (g_ui_front >= 0 && ui_set_img(g_ui_front, m)) return -1;
    g_mode = (int)m;
    g_out_w = k_modes[m].w;
    g_out_h = k_modes[m].h;
    g_out_hz = k_modes[m].hz;
    fprintf(stderr, "xiongmai: output %ux%u@%u on HDMI+VGA, a %ux%u layer scaled to it\n", g_out_w, g_out_h,
            g_out_hz, w, h);
    return 0;
}

/* The channel and the UI off, and no mode: the driver changes no layer
 * under a channel that is on. The channel's buffers may move: their
 * mappings go. g_lock held. */
static void output_down(void)
{
    uint32_t r[21];
    memset(r, 0, sizeof r);
    r[1] = CHN;
    /* Whatever g_shown says: the driver counts a channel as shown even
     * when its VO_CHN_SHOW timed out, and then changes no layer. */
    ioctl(g_fd, VO_CHN_HIDE, r);
    /* Nor does it while a buffer is out: back, now that it is not seen. */
    if (g_holds) ioctl(g_fd, VO_PUT_BUF, g_held);
    g_holds = 0;
    memset(r, 0, sizeof r);
    r[1] = CHN;
    ioctl(g_fd, VO_CHN_OFF, r);
    memset(r, 0, sizeof r);
    ioctl(g_fd, VO_IMG_OFF, r);
    g_shown = 0;
    g_sent = 0;
    g_ui_on = 0;
    g_mode = -1;
    g_out_w = g_out_h = g_out_hz = 0;
    for (unsigned i = 0; i < sizeof g_maps / sizeof g_maps[0]; ++i)
        if (g_maps[i].base) munmap(g_maps[i].base, g_maps[i].len);
    memset(g_maps, 0, sizeof g_maps);
}

int vo_out_modes(vg_mode_t *out, int max)
{
    int n = 0;
    for (unsigned i = 0; i < sizeof k_modes / sizeof k_modes[0] && n < max; ++i)
        out[n++] = (vg_mode_t){ k_modes[i].w, k_modes[i].h, k_modes[i].hz };
    return n;
}

int vo_out_set_mode(const vg_mode_t *m)
{
    int i = mode_index(m), rc = 0, unseen = 0;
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
        /* The channel's buffers are new and the compositor flips only what
         * changes: the mosaic on screen is put there again. */
        unseen = g_mode >= 0 && show_locked(&g_buf[!g_back]);
    }
    pthread_mutex_unlock(&g_lock);
    /* Not there: the compositor, which would sleep on a still screen,
     * flips until it is. */
    if (unseen) mosaic_repaint();
    return rc;
}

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
    for (int i = 0; i < 2; ++i) {
        g_buf[i] = (kms_buf_t){ .fd = -1, .pitch = w, .width = w, .height = h };
        g_buf[i].map = malloc((size_t)w * h * 3 / 2);
        if (!g_buf[i].map) goto fail;
        memset(g_buf[i].map, 16, (size_t)w * h);
        memset(g_buf[i].map + (size_t)w * h, 128, (size_t)w * h / 2);
    }
    g_fd = open("/dev/vo", O_RDWR | O_CLOEXEC);
    if (g_fd < 0) { perror("xiongmai: /dev/vo"); goto fail; }
    g_mem = open("/dev/mem", O_RDWR | O_SYNC | O_CLOEXEC);
    if (g_mem < 0) { perror("xiongmai: /dev/mem"); goto fail; }

    memset(r, 0, sizeof r);
    if (vo_cmd(VO_RESET, r)) goto fail;
    g_mmz = open("/dev/mmz", O_RDWR | O_CLOEXEC);
    if (g_mmz < 0) { perror("xiongmai: /dev/mmz"); goto fail; }
    if (ui_alloc(&g_ui[0], "vigil_ui0", w, h) || ui_alloc(&g_ui[1], "vigil_ui1", w, h)) goto fail;
    if (output_up(m)) goto fail;
    return 0;
fail:
    vo_out_close();
    return -1;
}

void vo_out_mode(vg_mode_t *m)
{
    pthread_mutex_lock(&g_lock);
    *m = (vg_mode_t){ g_out_w, g_out_h, g_out_hz };
    pthread_mutex_unlock(&g_lock);
}

void vo_out_close(void)
{
    if (g_fd >= 0) {
        output_down();
        close(g_fd);
        g_fd = -1;
    }
    g_ui_front = -1;
    ui_free();
    if (g_mem >= 0) close(g_mem);
    g_mem = -1;
    for (int i = 0; i < 2; ++i) {
        free(g_buf[i].map);
        g_buf[i].map = NULL;
    }
}

/* ---- kms.h, the parts mosaic.c uses ------------------------------------------ */

kms_buf_t *kms_mosaic_buf(int i) { return i == 0 || i == 1 ? &g_buf[i] : NULL; }

int kms_back(void) { return g_back; }

void kms_request_shot(const char *path) { g_shot = path; }

/* The raw NV12 mosaic (w x h, Y then UV), for checking without a monitor. */
static void save_shot(const kms_buf_t *b, const char *path)
{
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); return; }
    size_t len = (size_t)b->pitch * b->height * 3 / 2;
    int ok = fwrite(b->map, 1, len, f) == len;
    if (fclose(f) != 0) ok = 0;
    if (!ok) {
        fprintf(stderr, "xiongmai: snapshot in %s: not all written\n", path);
        return;
    }
    fprintf(stderr, "xiongmai: snapshot %ux%u NV12 in %s\n", b->width, b->height, path);
}

/* The channel shown, once it has a picture. g_lock held. */
static int show_chn(void)
{
    uint32_t r[21];
    if (g_shown) return 0;
    memset(r, 0, sizeof r);
    r[1] = CHN;
    if (vo_frame_cmd(VO_CHN_SHOW, r)) return -1;
    g_shown = 1;
    return 0;
}

/* Mosaic b into a channel buffer and on the screen; -1 when it is not
 * there, and the caller tries again. g_lock held. */
static int show_locked(const kms_buf_t *b)
{
    if (g_mode < 0) return -1;
    /* Showing the channel failed at the last picture: that first, it takes
     * no other buffer. */
    if (g_sent && show_chn()) return -1;
    /* A free buffer: all three are taken while one is shown and two wait,
     * for at most a frame or two at 60 Hz. */
    for (uint64_t until = now_ns() + 500000000u; !g_holds;) {
        memset(g_held, 0, sizeof g_held);
        g_held[1] = CHN;
        if (ioctl(g_fd, VO_GET_BUF, g_held) == 0) {
            g_holds = 1;
        } else if (now_ns() >= until) {
            if (may_log()) fprintf(stderr, "xiongmai: no free channel buffer for 0.5 s\n");
            return -1;
        } else {
            nanosleep(&(struct timespec){ 0, 2000000 }, NULL);
        }
    }
    /* From here to VO_PUT_BUF a failure keeps the buffer for the next try:
     * the driver shows every buffer it gets back, written or not. */
    uint32_t stride = g_held[8], rows = g_held[10], luma = g_held[5] - g_held[4];
    if (stride < b->width || rows < b->height) {
        if (may_log())
            fprintf(stderr, "xiongmai: channel buffer %ux%u for a %ux%u mosaic\n", stride, rows, b->width, b->height);
        return -1;
    }
    uint8_t *dst = map_buf(g_held[4], luma + stride * rows / 2);
    if (!dst) return -1;
    uint8_t *dc = dst + luma;
    const uint8_t *uv = b->map + (size_t)b->pitch * b->height;
    for (uint32_t y = 0; y < b->height; ++y)
        memcpy(dst + (size_t)y * stride, b->map + (size_t)y * b->pitch, b->width);
    for (uint32_t y = 0; y < b->height / 2; ++y)
        memcpy(dc + (size_t)y * stride, uv + (size_t)y * b->pitch, b->width);
    /* word 14 is the buffer's handle: back to the driver, filled. */
    if (vo_frame_cmd(VO_PUT_BUF, g_held)) return -1;
    g_holds = 0;
    g_sent = 1;
    return show_chn();
}

static int flip_locked(void)
{
    const kms_buf_t *b = &g_buf[g_back];
    if (show_locked(b)) return -1;
    const char *shot = g_shot;
    if (shot) {
        g_shot = NULL;
        save_shot(b, shot);
    }
    g_back ^= 1;
    return 0;
}

int kms_flip(void)
{
    pthread_mutex_lock(&g_lock);
    int rc = flip_locked();
    pthread_mutex_unlock(&g_lock);
    return rc;
}

/* ---- kms.h, the parts ui_plane.c uses ---------------------------------------------- */

/* A buffer to draw into. The driver takes a new image address at once and
 * says nothing of the frame start it is shown from, so the buffer just
 * left may be on the screen for another frame: it is given after that.
 * Waited here and not in kms_ui_show, the time the UI spends drawing
 * counts. */
kms_buf_t *kms_ui_buf(int i)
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

/* The whole buffer: 7 ms for 1280x720 on an XM8536D. ui_plane.c does not
 * say which rows it wrote. */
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

int kms_ui_show(int i)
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

/* No hardware cursor: LVGL draws the pointer into the UI. */
void kms_cursor_enable(int on) { (void)on; }
int  kms_cursor_create(const uint32_t *argb, int w, int h) { (void)argb; (void)w; (void)h; return -1; }
void kms_cursor_move(int x, int y) { (void)x; (void)y; }
void kms_cursor_show(int on) { (void)on; }
void kms_cursor_delete(void) {}
