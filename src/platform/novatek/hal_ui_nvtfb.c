/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hal_ui_nvtfb.c — the UI layer on Novatek: LVGL drawing into the display's
 * GUI plane, /dev/fb1 (plane 1, ARGB8888, hal_novatek.c's display_init),
 * above the video plane. A tile is a hole: pixels of alpha 0, through
 * which the video plane shows. The plane is the screen's size and shown as
 * it is; the UI, drawn at its own size into a copy, is scaled into its
 * place here (the screen, or the margins' inner rectangle): the display's
 * own scaler does not heighten this plane (hal_novatek.c, fb_dim). The pointer is the display controller's
 * hardware cursor (LCD300_IOC_SET_IOCURSOR on the same device): it is in
 * neither plane, so the zero channel's picture does not carry it (the web
 * console's viewer has its own) and it moves without LVGL redrawing.
 * Sources for the cursor's ioctl: the command and its 64x64 4-bit image
 * from OpenIPC/opennovatek's drivers/na51103/include/videoout/lcd300.h and
 * flcd300-pip/flcd300_fb.c (the vendor's flcd300 alike); the argument is
 * the kernel's struct fb_cursor and its FB_CUR_SET* flags, as in
 * include/uapi/linux/fb.h, laid out at the kernel's word size. */
#define _POSIX_C_SOURCE 200809L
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
#include <sys/mman.h>
#include <linux/fb.h>

#include "lvgl.h"

#include "hal_ui.h"
#include "nvt_hal.h"
#include "vg_thread.h"

#define FB_DEV "/dev/fb1"

static struct {
    int       fd;
    uint8_t  *p;                /* the plane: pw x ph */
    size_t    len;
    unsigned  w, h, line;       /* the UI's size; the plane's line */
    unsigned  pw, ph;
    uint32_t *ui;               /* the UI as drawn, w x h */
    pthread_mutex_t lock;       /* the plane and ui: the flushes, nvt_ui_redraw */
} F = { .fd = -1, .lock = PTHREAD_MUTEX_INITIALIZER };

/* One channel of the bilinear mix, weights in 1/256 */
static inline uint32_t mix(uint32_t a, uint32_t b, uint32_t c, uint32_t d, unsigned fx, unsigned fy, int sh)
{
    uint32_t t = ((a >> sh) & 255) * (256 - fx) + ((b >> sh) & 255) * fx;
    uint32_t u = ((c >> sh) & 255) * (256 - fx) + ((d >> sh) & 255) * fx;
    return ((t * (256 - fy) + u * fy + 32768) >> 16) << sh;
}

/* The bilinear mix of four ARGB8888 pixels. The plane's alpha is not
 * premultiplied: where the alphas differ (a tile's hole, alpha 0 and
 * black, next to the UI), each colour is weighted by its pixel's alpha too,
 * else the hole's black would darken the UI's edge over the video. */
static inline uint32_t mix_px(uint32_t a, uint32_t b, uint32_t c, uint32_t d, unsigned fx, unsigned fy)
{
    unsigned aa = a >> 24, ab = b >> 24, ac = c >> 24, ad = d >> 24;
    if (aa == ab && aa == ac && aa == ad)
        return mix(a, b, c, d, fx, fy, 24) | mix(a, b, c, d, fx, fy, 16) | mix(a, b, c, d, fx, fy, 8) |
               mix(a, b, c, d, fx, fy, 0);
    uint64_t wa = (uint64_t)aa * (256 - fx) * (256 - fy), wb = (uint64_t)ab * fx * (256 - fy),
             wc = (uint64_t)ac * (256 - fx) * fy, wd = (uint64_t)ad * fx * fy, w = wa + wb + wc + wd;
    if (!w) return 0;
    uint32_t o = (uint32_t)((w + 32768) >> 16) << 24;
    for (int sh = 0; sh < 24; sh += 8)
        o |= (uint32_t)((((a >> sh) & 255) * wa + ((b >> sh) & 255) * wb + ((c >> sh) & 255) * wc +
                         ((d >> sh) & 255) * wd + w / 2) / w) << sh;
    return o;
}

/* Under F.lock: the UI's x0..x1, y0..y1 (inclusive) into the plane at
 * `to`, scaled bilinearly; copied when to is the UI's size. A plane pixel
 * reads the UI pixels around its centre, so the plane's part redone is
 * the one around the UI's, a pixel wider on each side. */
static void put(const vg_rect_t *to, int x0, int y0, int x1, int y1)
{
    if (to->w <= 0 || to->h <= 0) return;
    if ((unsigned)to->w == F.w && (unsigned)to->h == F.h) {
        for (int y = y0; y <= y1; ++y)
            memcpy(F.p + (size_t)(to->y + y) * F.line + (size_t)(to->x + x0) * 4, F.ui + (size_t)y * F.w + x0,
                   (size_t)(x1 - x0 + 1) * 4);
        return;
    }
    int dx0 = (int)((int64_t)(x0 - 1) * to->w / (int)F.w) - 1, dx1 = (int)((int64_t)(x1 + 2) * to->w / (int)F.w) + 1;
    int dy0 = (int)((int64_t)(y0 - 1) * to->h / (int)F.h) - 1, dy1 = (int)((int64_t)(y1 + 2) * to->h / (int)F.h) + 1;
    if (dx0 < 0) dx0 = 0;
    if (dy0 < 0) dy0 = 0;
    if (dx1 > to->w - 1) dx1 = to->w - 1;
    if (dy1 > to->h - 1) dy1 = to->h - 1;
    /* the UI's coordinate of a plane pixel's centre, in 1/256: multiplied
     * before divided, so the samples and the part redone above agree to
     * the plane's edges */
    for (int dy = dy0; dy <= dy1; ++dy) {
        int64_t fy = ((int64_t)(2 * dy + 1) * F.h << 8) / (2 * to->h) - 128;
        if (fy < 0) fy = 0;
        unsigned yi = (unsigned)(fy >> 8), wy = (unsigned)(fy & 255);
        if (yi >= F.h - 1) yi = F.h - 1, wy = 0;
        const uint32_t *r0 = F.ui + (size_t)yi * F.w, *r1 = yi + 1 < F.h ? r0 + F.w : r0;
        uint32_t *o = (uint32_t *)(F.p + (size_t)(to->y + dy) * F.line) + to->x;
        for (int dx = dx0; dx <= dx1; ++dx) {
            int64_t fx = ((int64_t)(2 * dx + 1) * F.w << 8) / (2 * to->w) - 128;
            if (fx < 0) fx = 0;
            unsigned xi = (unsigned)(fx >> 8), wx = (unsigned)(fx & 255);
            if (xi >= F.w - 1) xi = F.w - 1, wx = 0;
            unsigned xj = xi + 1 < F.w ? xi + 1 : xi;
            uint32_t a = r0[xi], b = r0[xj], c = r1[xi], d = r1[xj];
            o[dx] = a == b && a == c && a == d ? a : mix_px(a, b, c, d, wx, wy);
        }
    }
}

static vg_rect_t g_to;          /* under F.lock: where the plane has the UI now */

static void flush_cb(lv_display_t *disp, const lv_area_t *a, uint8_t *px)
{
    if (F.p && a->x1 >= 0 && a->y1 >= 0 && a->x2 >= a->x1 && a->y2 >= a->y1 && (unsigned)a->x2 < F.w &&
        (unsigned)a->y2 < F.h) {
        int32_t w = lv_area_get_width(a);
        uint32_t stride = lv_draw_buf_width_to_stride((uint32_t)w, lv_display_get_color_format(disp));
        pthread_mutex_lock(&F.lock);
        for (int32_t y = a->y1; y <= a->y2; ++y, px += stride)
            memcpy(F.ui + (size_t)y * F.w + a->x1, px, (size_t)w * 4);
        put(&g_to, a->x1, a->y1, a->x2, a->y2);
        pthread_mutex_unlock(&F.lock);
    }
    if (lv_display_flush_is_last(disp)) nvt_stale_sweep();
    lv_display_flush_ready(disp);
}

void nvt_ui_redraw(void)
{
    vg_rect_t to;
    unsigned uw, uh;
    nvt_ui_place(&to, &uw, &uh);
    pthread_mutex_lock(&F.lock);
    if (F.p && F.ui && uw == F.w && uh == F.h && to.x >= 0 && to.y >= 0 && (unsigned)(to.x + to.w) <= F.pw &&
        (unsigned)(to.y + to.h) <= F.ph) {
        memset(F.p, 0, (size_t)F.line * F.ph);      /* outside the place: the video plane's black */
        g_to = to;
        put(&g_to, 0, 0, (int)F.w - 1, (int)F.h - 1);
    }
    pthread_mutex_unlock(&F.lock);
}

lv_display_t *hal_ui_create(unsigned w, unsigned h)
{
    F.fd = open(FB_DEV, O_RDWR | O_CLOEXEC);
    if (F.fd < 0) {
        fprintf(stderr, "open %s: %s\n", FB_DEV, strerror(errno));
        return NULL;
    }
    struct fb_var_screeninfo var;
    struct fb_fix_screeninfo fix;
    if (ioctl(F.fd, FBIOGET_VSCREENINFO, &var) < 0 || ioctl(F.fd, FBIOGET_FSCREENINFO, &fix) < 0) {
        fprintf(stderr, "%s: screen info: %s\n", FB_DEV, strerror(errno));
        return NULL;
    }
    /* The plane is set up at the display's mode (hal_init); the UI draws
     * at its size, scaled into the plane. */
    if (var.bits_per_pixel != 32 || !var.xres || !var.yres || (size_t)var.yres * fix.line_length > fix.smem_len ||
        var.xres * 4 > fix.line_length) {
        fprintf(stderr, "%s is %ux%u at %u bpp; the UI needs %ux%u at 32\n", FB_DEV, var.xres, var.yres,
                var.bits_per_pixel, w, h);
        return NULL;
    }
    F.len = fix.smem_len;
    F.line = fix.line_length;
    F.w = w;
    F.h = h;
    F.pw = var.xres;
    F.ph = var.yres;
    vg_rect_t to;
    unsigned uw, uh;
    nvt_ui_place(&to, &uw, &uh);
    if (uw != w || uh != h || to.x < 0 || to.y < 0 || (unsigned)(to.x + to.w) > F.pw || (unsigned)(to.y + to.h) > F.ph)
        to = (vg_rect_t){ 0, 0, (int)F.pw, (int)F.ph };
    g_to = to;
    if (!(F.ui = calloc((size_t)w * h, 4))) return NULL;
    if ((unsigned)to.w != w || (unsigned)to.h != h)
        fprintf(stderr, "%s: the UI %ux%u scaled to %dx%d at %d,%d of %ux%u\n", FB_DEV, w, h, to.w, to.h, to.x, to.y,
                F.pw, F.ph);
    void *p = mmap(NULL, F.len, PROT_READ | PROT_WRITE, MAP_SHARED, F.fd, 0);
    if (p == MAP_FAILED) {
        fprintf(stderr, "mmap %s: %s\n", FB_DEV, strerror(errno));
        return NULL;
    }
    F.p = p;
    memset(F.p, 0, F.len);              /* clear: the video plane shows until the UI draws */
    lv_display_t *disp = lv_display_create((int32_t)w, (int32_t)h);
    if (!disp) return NULL;
    lv_display_set_color_format(disp, LV_COLOR_FORMAT_ARGB8888);
    /* LVGL draws into its own buffer, copied to the plane line by line. */
    static uint8_t *buf;
    size_t bl = (size_t)w * h / 8 * 4;
    if (!buf) buf = lv_malloc(bl);
    if (!buf) return NULL;
    lv_display_set_buffers(disp, buf, NULL, (uint32_t)bl, LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(disp, flush_cb);
    return disp;
}

/* A tile: transparent, the video plane under it. */
void hal_ui_hole(lv_color_t *color, lv_opa_t *opa)
{
    *color = lv_color_black();
    *opa = LV_OPA_TRANSP;
}

/* The display driver's cursor ioctl (opennovatek's and the vendor's
 * flcd300: LCD300_IOC_SET_IOCURSOR). Its argument, despite the int in the
 * command, is the kernel's struct fb_cursor as the kernel lays it out (72
 * bytes on 32-bit ARM, 104 on AArch64), so userland of the kernel's width.
 * The image: 64 x 64 at 4 bits a pixel, the first pixel in a byte's high
 * nibble; value 0 transparent, k the colour map's entry k - 1 (15 at most).
 * No hot spot: the place is the image's top left, as vigil's arrow's tip. */
#define NVT_IOC_SET_IOCURSOR _IOW('g', 7, unsigned int)
#define CUR_SETIMAGE 0x01
#define CUR_SETPOS   0x02
#define CUR_SETCMAP  0x08
#define CUR_SIZE     64
#define CUR_COLOURS  15

typedef struct {
    unsigned short set, enable, rop, pad;
    unsigned long  mask;
    unsigned short hot_x, hot_y;
    struct {
        unsigned int  dx, dy, width, height, fg_color, bg_color;
        unsigned char depth;
        unsigned long data;
        struct {
            unsigned int  start, len;
            unsigned long red, green, blue, transp;
        } cmap;
    } image;
} nvt_cursor_t;
_Static_assert(sizeof(nvt_cursor_t) == (sizeof(long) == 8 ? 104 : 72), "struct fb_cursor's layout");

/*
 * The cursor's state, written by the callers (the mouse reader, the UI) and
 * sent to the driver by a thread of its own: move and show only record the
 * newest state and wake it, so they never wait on the driver while the
 * input lock is held (hal_ui.h). The thread maps the UI point to the screen
 * when it writes, so a margin change (nvt_cursor_remap) moves it too, and
 * it tries a failed write again until the driver takes the newest state,
 * at most once a retry period however often the mouse moves meanwhile.
 * The condition variable runs on the monotonic clock: a clock set by the
 * recorder must not stretch a retry's wait.
 */
static struct {
    pthread_mutex_t lock;
    pthread_cond_t  cond;
    pthread_t       thread;
    int             running, stop;
    int             done;           /* the thread has returned (or is about to) */
    int             abandoned;      /* left in a stuck write at delete */
    int             ux, uy;         /* in UI coordinates */
    int             show;
    int             dirty;          /* a state not yet written */
} C = { .lock = PTHREAD_MUTEX_INITIALIZER };

#define CUR_RETRY_MS 200            /* after a failed write */
#define CUR_STOP_MS  1000           /* delete's wait for the final hide */

/* now + ms on the monotonic clock, for pthread_cond_timedwait on C.cond */
static struct timespec cur_deadline(long ms)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    t.tv_sec += ms / 1000;
    t.tv_nsec += ms % 1000 * 1000000L;
    if (t.tv_nsec >= 1000000000L) t.tv_sec++, t.tv_nsec -= 1000000000L;
    return t;
}

/* The place and the shown state, which every write sets (the driver turns
 * the cursor on or off with each). */
static int cursor_write(int ux, int uy, int show)
{
    int sx, sy;
    nvt_ui_point(ux, uy, &sx, &sy);
    nvt_cursor_t c;
    memset(&c, 0, sizeof c);
    c.set = CUR_SETPOS;
    c.enable = (unsigned short)show;
    c.image.dx = (unsigned)(sx < 0 ? 0 : sx);
    c.image.dy = (unsigned)(sy < 0 ? 0 : sy);
    return ioctl(F.fd, NVT_IOC_SET_IOCURSOR, &c);
}

static void *cursor_thread(void *arg)
{
    vg_thread_name("cursor");
    (void)arg;
    int failed = 0, retry = 0;
    pthread_mutex_lock(&C.lock);
    for (;;) {
        if (retry) {
            /* after a failure only the period or the stop ends the wait:
             * moves meanwhile coalesce into the one retry */
            struct timespec t = cur_deadline(CUR_RETRY_MS);
            while (!C.stop && pthread_cond_timedwait(&C.cond, &C.lock, &t) == 0) {}
            C.dirty = 1;
        }
        while (!C.dirty && !C.stop) pthread_cond_wait(&C.cond, &C.lock);
        if (C.abandoned) break;     /* woke after delete gave up: write nothing */
        if (C.stop && !C.dirty) break;
        int ux = C.ux, uy = C.uy, show = C.show, last = C.stop;
        C.dirty = 0;
        pthread_mutex_unlock(&C.lock);
        int rc = cursor_write(ux, uy, show);
        if (rc < 0 && last) /* reported whatever came before: the pointer may stay on screen */
            fprintf(stderr, "%s: cursor: the final hide: %s\n", FB_DEV, strerror(errno));
        else if (rc < 0 && !failed++)
            fprintf(stderr, "%s: cursor: %s\n", FB_DEV, strerror(errno));
        pthread_mutex_lock(&C.lock);
        if (C.abandoned) break;     /* delete gave up on this write: no more */
        if (rc == 0) failed = 0;
        retry = rc < 0 && !last;
        if (last) break;            /* the final hide went out (or is reported) */
    }
    C.done = 1;
    pthread_cond_broadcast(&C.cond);
    pthread_mutex_unlock(&C.lock);
    return NULL;
}

int hal_ui_cursor_create(const uint32_t *argb, int w, int h)
{
    if (F.fd < 0 || !argb || w <= 0 || h <= 0 || w > CUR_SIZE || h > CUR_SIZE || C.running || C.abandoned)
        return -1;
    if (!nvt_hw_cursor()) {
        fprintf(stderr, "%s: the display's cursor does not show on this chip: the pointer is drawn with the UI\n",
                FB_DEV);
        return -1;
    }
    /* the arrow's colours into the map, the first 15 kept and any further
     * one drawn in its nearest (vigil's arrow has two) */
    static uint8_t img[CUR_SIZE * CUR_SIZE / 2];
    uint16_t red[CUR_COLOURS], green[CUR_COLOURS], blue[CUR_COLOURS];
    uint32_t pal[CUR_COLOURS];
    unsigned n = 0;
    memset(img, 0, sizeof img);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            uint32_t p = argb[y * w + x];
            if (p >> 24 < 0x80) continue;
            p &= 0xffffff;
            unsigned k = 0, best = 0;
            long dbest = -1;
            for (k = 0; k < n && pal[k] != p; ++k) {
                long dr = (long)(p >> 16) - (long)(pal[k] >> 16), dg = (long)(p >> 8 & 0xff) - (long)(pal[k] >> 8 & 0xff),
                     db = (long)(p & 0xff) - (long)(pal[k] & 0xff), d = dr * dr + dg * dg + db * db;
                if (dbest < 0 || d < dbest) dbest = d, best = k;
            }
            if (k == n && n < CUR_COLOURS) pal[n++] = p;
            else if (k == n) k = best;
            uint8_t v = (uint8_t)(k + 1);
            img[y * (CUR_SIZE / 2) + x / 2] |= x & 1 ? v : (uint8_t)(v << 4);
        }
    for (unsigned k = 0; k < n; ++k) {
        red[k] = (uint16_t)(pal[k] >> 16);
        green[k] = (uint16_t)(pal[k] >> 8 & 0xff);
        blue[k] = (uint16_t)(pal[k] & 0xff);
    }
    nvt_cursor_t c;
    memset(&c, 0, sizeof c);
    c.set = CUR_SETIMAGE | CUR_SETCMAP;
    c.image.width = c.image.height = CUR_SIZE;
    c.image.depth = 4;
    c.image.data = (unsigned long)(uintptr_t)img;
    c.image.cmap.len = n;
    c.image.cmap.red = (unsigned long)(uintptr_t)red;
    c.image.cmap.green = (unsigned long)(uintptr_t)green;
    c.image.cmap.blue = (unsigned long)(uintptr_t)blue;
    /* Synchronous, before the thread: a driver without the cursor leaves the
     * pointer to LVGL. */
    int rc = n ? ioctl(F.fd, NVT_IOC_SET_IOCURSOR, &c) : -1;
    if (rc == 0) rc = cursor_write((int)F.w / 2, (int)F.h / 2, 0);
    if (rc) {
        fprintf(stderr, "%s: no hardware cursor (%s): the pointer is drawn with the UI\n", FB_DEV, strerror(errno));
        return -1;
    }
    /* the waits' deadlines are monotonic: without such a condition variable
     * no thread, and the pointer stays LVGL's */
    pthread_condattr_t ca;
    int e = pthread_condattr_init(&ca);
    if (!e) {
        e = pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
        if (!e) e = pthread_cond_init(&C.cond, &ca);
        pthread_condattr_destroy(&ca);
    }
    if (e) {
        fprintf(stderr, "%s: cursor: no monotonic condition variable (%s): the pointer is drawn with the UI\n",
                FB_DEV, strerror(e));
        return -1;
    }
    pthread_mutex_lock(&C.lock);
    C.ux = (int)F.w / 2;
    C.uy = (int)F.h / 2;
    C.show = 0;
    C.dirty = 0;
    C.stop = 0;
    C.done = 0;
    C.running = pthread_create(&C.thread, NULL, cursor_thread, NULL) == 0;
    pthread_mutex_unlock(&C.lock);
    if (!C.running) pthread_cond_destroy(&C.cond);
    return C.running ? 0 : -1;
}

void hal_ui_cursor_move(int x, int y)
{
    pthread_mutex_lock(&C.lock);
    if (C.running && (x != C.ux || y != C.uy)) {
        C.ux = x;
        C.uy = y;
        C.dirty = 1;
        pthread_cond_broadcast(&C.cond);
    }
    pthread_mutex_unlock(&C.lock);
}

void hal_ui_cursor_show(int on)
{
    pthread_mutex_lock(&C.lock);
    if (C.running && !on != !C.show) {
        C.show = on != 0;
        C.dirty = 1;
        pthread_cond_broadcast(&C.cond);
    }
    pthread_mutex_unlock(&C.lock);
}

/* The margins moved the UI plane (hal_novatek.c): the same UI point is
 * somewhere else on the screen now. */
void nvt_cursor_remap(void)
{
    pthread_mutex_lock(&C.lock);
    if (C.running) {
        C.dirty = 1;
        pthread_cond_broadcast(&C.cond);
    }
    pthread_mutex_unlock(&C.lock);
}

/* Hidden: vigild gone, no pointer is left standing over the picture (the
 * thread writes the hide last, and reports it if the driver refuses). The
 * wait is bounded: a write stuck in the driver must not keep shutdown from
 * closing the recordings. Such a thread is left detached; it touches only
 * the cursor's state and the framebuffer, both kept, and writes no more. */
void hal_ui_cursor_delete(void)
{
    pthread_mutex_lock(&C.lock);
    if (!C.running) {
        pthread_mutex_unlock(&C.lock);
        return;
    }
    C.show = 0;
    C.dirty = 1;
    C.stop = 1;
    pthread_cond_broadcast(&C.cond);
    struct timespec t = cur_deadline(CUR_STOP_MS);
    while (!C.done && pthread_cond_timedwait(&C.cond, &C.lock, &t) == 0) {}
    int done = C.done;
    if (!done) C.abandoned = 1;
    C.running = 0;
    pthread_mutex_unlock(&C.lock);
    if (done) {
        pthread_join(C.thread, NULL);
        pthread_cond_destroy(&C.cond);
    } else {
        pthread_detach(C.thread);
        fprintf(stderr, "%s: cursor: the driver didn't return in %d ms, not waiting\n", FB_DEV, CUR_STOP_MS);
    }
}
