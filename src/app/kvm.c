/* SPDX-License-Identifier: GPL-3.0-or-later */
/* kvm.c — the zero channel on the UI's display (kvm.h): the screen as the
 * monitor shows it, and a mouse and keyboard plugged into the UI.
 *
 * The picture is put together here, in software, because the SoCs have
 * nothing that reads the output back (SigmaStar's i2m display has no
 * writeback: hal_sigmastar.c). Two layers, as the hardware mixes them:
 *
 *   - the UI: LVGL's own pixels, taken as it flushes each area it drew
 *     (LV_EVENT_FLUSH_START, on the LVGL thread), so nothing is read from
 *     the framebuffer (uncached on these boards) and an unchanged UI costs
 *     nothing;
 *   - the video below it, where the UI has its holes (the platform's
 *     colour key, or transparency: hal_ui_hole), drawn by the platform
 *     from its decoders' pictures (hal_display_grab).
 *
 * The UI is kept only as YUV with each pixel's coverage, converted as it
 * is flushed (no RGB copy of the screen: 3.5 MiB at 1280x720); each
 * picture is the video (BT.601 video range, expanded to the full range
 * JPEG has) under it. A viewer then gets only the blocks that changed
 * since its last picture (kvm_enc.c).
 *
 * Nothing runs while no viewer is connected: the flush hook returns at
 * once, the buffers (about 3.5 MiB at 1280x720) are freed, and the platform
 * stops keeping pictures aside. The zero channel's video stream on a
 * platform without writeback (hal_zero.h, push) is one more user: a
 * thread composing at the stream's rate, scaled to its size, for the
 * encoder (kvm_feed_start), while someone watches that stream. A viewer's mouse and keyboard are pipes
 * the evdev reader takes as one more pointer (absolute) and keyboard, so
 * its input goes through the same code as a USB mouse's and keyboard's,
 * and the monitor shows its pointer.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <linux/input.h>

#include "hal_display.h"
#include "hal_ui.h"
#include "hal_zero.h"
#include "hw_jpeg.h"
#include "input_evdev.h"
#include "jpeg_enc.h"
#include "kvm.h"
#include "kvm_app.h"
#include "kvm_enc.h"
#include "kvm_input.h"
#include "log.h"
#include "vg_thread.h"

#define TICK_MS        30
#define PRIME_WAIT_MS  1000         /* a first picture waits this long for the whole UI */

struct kvm_client {
    int            used;
    char           who[64];
    int            ptr_fd, kbd_fd;  /* the write ends */
    int            scale, quality;
    int            reinit;          /* options changed: a new encoder, a whole picture */
    kvm_enc_t      enc;
    unsigned char *half;            /* the picture at half size (scale 2) */
    int            hw_held;         /* holds the platform JPEG encoder (hw_jpeg_hold) */
    unsigned       ui_seen;         /* the UI generation of its last picture */
    struct timespec next;           /* not before */
    unsigned       last_ms;
    size_t         last_bytes;
    int            wake;
};

static struct {
    lv_display_t   *disp;
    unsigned        w, h;
    int             key_mode;       /* holes: the colour key (else alpha) */
    uint32_t        key;            /* 0xRRGGBB */
    lv_timer_t     *timer;
    pthread_mutex_t lock;           /* below, up to comp */
    pthread_cond_t  cond;           /* the UI changed, a client woken */
    kvm_client_t    c[KVM_CLIENTS];
    int             n;
    int             feed;           /* the stream's feed is a user too (g_feed) */
    volatile int    active;         /* buffers allocated: the flush hook copies */
    int             pend[2 * KVM_CLIENTS], pend_kbd[2 * KVM_CLIENTS], n_pend;
    int             want_full, full_pending, primed;
    unsigned char  *uy, *ua, *uu, *uv;      /* UI: luma x coverage, coverage, chroma x coverage */
    uint32_t       *line;           /* two rows of the UI on their way there, 0xAARRGGBB */
    unsigned        ui_gen;
    int             video;          /* the last picture had video (so each is new) */
    int             even;           /* LVGL thread only: areas are widened to even ones (even_ev) */

    pthread_mutex_t comp;           /* the picture */
    unsigned char  *cy, *cu, *cv;
    unsigned char   lut_y[256], lut_c[256];
} g = { .lock = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER,
        .comp = PTHREAD_MUTEX_INITIALIZER };

static long ms_until(const struct timespec *t)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (t->tv_sec - now.tv_sec) * 1000L + (t->tv_nsec - now.tv_nsec) / 1000000L;
}

static struct timespec ms_from_now(long ms)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    t.tv_sec += ms / 1000;
    t.tv_nsec += (ms % 1000) * 1000000L;
    if (t.tv_nsec >= 1000000000L) {
        ++t.tv_sec;
        t.tv_nsec -= 1000000000L;
    }
    return t;
}

/* The condition variable runs on CLOCK_MONOTONIC (kvm_attach). */
static int wait_until(const struct timespec *t)
{
    return pthread_cond_timedwait(&g.cond, &g.lock, t);
}

/* ---- the UI, as LVGL draws it (LVGL thread) ---------------------------------------------- */

/* One pixel's luma and chroma (full range), and its coverage. */
static inline unsigned px_yuv(uint32_t p, int *y, int *u, int *v)
{
    int r = (int)(p >> 16 & 255), gg = (int)(p >> 8 & 255), b = (int)(p & 255);
    int U = ((-43 * r - 85 * gg + 128 * b + 128) >> 8) + 128;
    int V = ((128 * r - 107 * gg - 21 * b + 128) >> 8) + 128;
    *y = (77 * r + 150 * gg + 29 * b + 128) >> 8;
    *u = U < 0 ? 0 : U > 255 ? 255 : U;
    *v = V < 0 ? 0 : V > 255 ? 255 : V;
    return g.key_mode ? ((p & 0xffffffu) == g.key ? 0 : 255) : p >> 24;
}

/* Two rows of the UI (y even; g.line, columns x0..x1) into the planes
 * (lock held). `have`: bit 0 the upper row is there, bit 1 the lower. A
 * 2x2 the area has only a part of gets its chroma from that part: only
 * until even_ev is on, before the whole UI a first user asks for. */
static void ui_rows(int y, int x0, int x1, int have)
{
    const uint32_t *l0 = g.line, *l1 = g.line + g.w;
    unsigned char *uy = g.uy + (size_t)y * g.w, *ua = g.ua + (size_t)y * g.w;
    unsigned char *uu = g.uu + (size_t)(y / 2) * (g.w / 2), *uv = g.uv + (size_t)(y / 2) * (g.w / 2);
    /* most of a UI is flat: the last colour's result again */
    uint32_t c = 0;
    unsigned char cy = 0, ca = 0, cu = 0, cv = 0;
    int cached = 0;
    for (int x = x0 & ~1; x < x1; x += 2) {
        int whole = have == 3 && x >= x0 && x + 1 < x1;
        if (whole && l0[x] == l0[x + 1] && l0[x] == l1[x] && l0[x] == l1[x + 1]) {
            if (!cached || l0[x] != c) {
                int Y, U, V, a = (int)px_yuv(l0[x], &Y, &U, &V);
                c = l0[x];
                cy = (unsigned char)((Y * a + 127) / 255);
                ca = (unsigned char)a;
                cu = (unsigned char)((4 * U * a + 510) / 1020);
                cv = (unsigned char)((4 * V * a + 510) / 1020);
                cached = 1;
            }
            uy[x] = uy[x + 1] = uy[x + g.w] = uy[x + 1 + g.w] = cy;
            ua[x] = ua[x + 1] = ua[x + g.w] = ua[x + 1 + g.w] = ca;
            uu[x / 2] = cu;
            uv[x / 2] = cv;
            continue;
        }
        int su = 0, sv = 0, n = 0;
        for (int k = 0; k < 4; ++k) {
            int px = x + (k & 1), row = k >> 1, Y, U, V;
            if (!(have >> row & 1) || px < x0 || px >= x1) continue;
            int a = (int)px_yuv((row ? l1 : l0)[px], &Y, &U, &V);
            size_t i = (size_t)row * g.w + (unsigned)px;
            uy[i] = (unsigned char)((Y * a + 127) / 255);
            ua[i] = (unsigned char)a;
            su += U * a;
            sv += V * a;
            ++n;
        }
        if (!n) continue;
        uu[x / 2] = (unsigned char)((su + 255 * n / 2) / (255 * n));
        uv[x / 2] = (unsigned char)((sv + 255 * n / 2) / (255 * n));
    }
}

static void flush_ev(lv_event_t *e)
{
    if (!g.active) return;
    const lv_area_t *a = lv_event_get_param(e);
    lv_draw_buf_t *db = lv_display_get_buf_active(g.disp);
    if (!a || !db || !db->data) return;
    lv_color_format_t cf = db->header.cf;
    int bpp = cf == LV_COLOR_FORMAT_RGB565 ? 2
              : cf == LV_COLOR_FORMAT_ARGB8888 || cf == LV_COLOR_FORMAT_XRGB8888 ? 4 : 0;
    if (!bpp) return;
    /* PARTIAL: the buffer is the area; DIRECT and FULL: the screen. */
    int whole = db->header.w >= g.w && db->header.h >= g.h;
    int x0 = a->x1 < 0 ? 0 : a->x1, y0 = a->y1 < 0 ? 0 : a->y1;
    int x1 = a->x2 + 1 > (int)g.w ? (int)g.w : a->x2 + 1, y1 = a->y2 + 1 > (int)g.h ? (int)g.h : a->y2 + 1;
    if (x0 >= x1 || y0 >= y1) return;
    int ox = whole ? 0 : a->x1, oy = whole ? 0 : a->y1;
    pthread_mutex_lock(&g.lock);
    if (g.line) {
        for (int y = y0 & ~1; y < y1; y += 2) {
            int have = 0;
            for (int r = 0; r < 2; ++r) {
                if (y + r < y0 || y + r >= y1) continue;
                have |= 1 << r;
                const uint8_t *src = db->data + (size_t)(y + r - oy) * db->header.stride + (size_t)(x0 - ox) * bpp;
                uint32_t *dst = g.line + (size_t)r * g.w + x0;
                if (cf == LV_COLOR_FORMAT_ARGB8888) {
                    memcpy(dst, src, (size_t)(x1 - x0) * 4);
                } else if (bpp == 4) {
                    const uint32_t *s = (const uint32_t *)src;
                    for (int x = 0; x < x1 - x0; ++x) dst[x] = s[x] | 0xff000000u;
                } else {
                    const uint16_t *s = (const uint16_t *)src;
                    for (int x = 0; x < x1 - x0; ++x) {
                        unsigned p = s[x], rr = p >> 11, gg = (p >> 5) & 63, b = p & 31;
                        dst[x] = 0xff000000u | ((rr << 3 | rr >> 2) << 16) | ((gg << 2 | gg >> 4) << 8) | (b << 3 | b >> 2);
                    }
                }
            }
            ui_rows(y, x0, x1, have);
        }
        ++g.ui_gen;
        pthread_cond_broadcast(&g.cond);
    }
    pthread_mutex_unlock(&g.lock);
}

/* While someone watches, LVGL draws areas of whole 2x2s: chroma is one
 * for each. Turned on (tick) in the step that invalidates the whole
 * screen, which takes in every area that waits: one of a single row,
 * left from before, would find no number of rows that fits it here
 * (get_max_row in lv_refr.c). */
static void even_ev(lv_event_t *e)
{
    if (!g.even) return;
    lv_area_t *a = lv_event_get_param(e);
    a->x1 &= ~1;
    a->y1 &= ~1;
    a->x2 |= 1;
    a->y2 |= 1;
}

static void refr_ev(lv_event_t *e)
{
    (void)e;
    pthread_mutex_lock(&g.lock);
    if (g.full_pending) {
        g.full_pending = 0;
        g.primed = 1;
        pthread_cond_broadcast(&g.cond);
    }
    pthread_mutex_unlock(&g.lock);
}

/* New viewers' mouse and keyboard into the evdev reader, and a whole new
 * UI for a first viewer. */
static void tick(lv_timer_t *t)
{
    (void)t;
    int fds[2 * KVM_CLIENTS], kbd[2 * KVM_CLIENTS], n, full;
    pthread_mutex_lock(&g.lock);
    n = g.n_pend;
    memcpy(fds, g.pend, sizeof fds);
    memcpy(kbd, g.pend_kbd, sizeof kbd);
    g.n_pend = 0;
    full = g.want_full;
    g.want_full = 0;
    if (full) g.full_pending = 1;
    if (full) g.even = !((lv_display_get_horizontal_resolution(g.disp) | lv_display_get_vertical_resolution(g.disp)) & 1);
    else if (!g.active) g.even = 0;
    pthread_mutex_unlock(&g.lock);
    for (int i = 0; i < n; ++i) {
        int rc = kbd[i] ? input_evdev_attach_keyboard(fds[i], "zero channel keyboard")
                        : input_evdev_attach(fds[i], "zero channel pointer", 1, 0, (int)g.w - 1, 0, (int)g.h - 1);
        if (rc < 0) {
            vg_log("kvm: no room for the zero channel's %s among the input devices", kbd[i] ? "keyboard" : "pointer");
            close(fds[i]);
        }
    }
    if (full) lv_obj_invalidate(lv_screen_active());
}

void kvm_attach(lv_display_t *disp)
{
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_destroy(&g.cond);
    pthread_cond_init(&g.cond, &ca);
    pthread_condattr_destroy(&ca);
    lv_color_t c;
    lv_opa_t o;
    hal_ui_hole(&c, &o);
    pthread_mutex_lock(&g.lock);
    g.disp = disp;
    g.w = (unsigned)lv_display_get_horizontal_resolution(disp) & ~1u;
    g.h = (unsigned)lv_display_get_vertical_resolution(disp) & ~1u;
    g.key_mode = o == LV_OPA_COVER;
    g.key = (uint32_t)c.red << 16 | (uint32_t)c.green << 8 | c.blue;
    pthread_mutex_unlock(&g.lock);
    vg_log("web: the Console shows this screen, %ux%u", g.w, g.h);
    for (int i = 0; i < 256; ++i) {
        int y = (i - 16) * 255 / 219, u = (i - 128) * 255 / 224 + 128;
        g.lut_y[i] = (unsigned char)(y < 0 ? 0 : y > 255 ? 255 : y);
        g.lut_c[i] = (unsigned char)(u < 0 ? 0 : u > 255 ? 255 : u);
    }
    lv_display_add_event_cb(disp, flush_ev, LV_EVENT_FLUSH_START, NULL);
    lv_display_add_event_cb(disp, refr_ev, LV_EVENT_REFR_READY, NULL);
    lv_display_add_event_cb(disp, even_ev, LV_EVENT_INVALIDATE_AREA, NULL);
    g.timer = lv_timer_create(tick, TICK_MS, NULL);
}

void kvm_detach(void)
{
    if (!g.disp) return;
    kvm_feed_stop();
    lv_display_remove_event_cb_with_user_data(g.disp, flush_ev, NULL);
    lv_display_remove_event_cb_with_user_data(g.disp, refr_ev, NULL);
    lv_display_remove_event_cb_with_user_data(g.disp, even_ev, NULL);
    g.even = 0;
    lv_timer_delete(g.timer);
    pthread_mutex_lock(&g.lock);
    g.disp = NULL;
    g.active = 0;
    for (int i = 0; i < g.n_pend; ++i) close(g.pend[i]);
    g.n_pend = 0;
    pthread_cond_broadcast(&g.cond);
    pthread_mutex_unlock(&g.lock);
}

/* ---- the picture ------------------------------------------------------------------------- */

/* Buffers for the first viewer (lock held). */
static int buffers_alloc(void)
{
    size_t px = (size_t)g.w * g.h, cpx = px / 4;
    g.line = malloc((size_t)g.w * 2 * sizeof *g.line);
    g.uy = malloc(px);
    g.ua = malloc(px);
    g.uu = malloc(cpx);
    g.uv = malloc(cpx);
    g.cy = malloc(px);
    g.cu = malloc(cpx);
    g.cv = malloc(cpx);
    if (!g.line || !g.uy || !g.ua || !g.uu || !g.uv || !g.cy || !g.cu || !g.cv) return -1;
    /* Until the UI is in: black, as nothing has been drawn. */
    memset(g.uy, 0, px);
    memset(g.ua, 255, px);
    memset(g.uu, 128, cpx);
    memset(g.uv, 128, cpx);
    return 0;
}

static void buffers_free(void)
{
    free(g.line);
    free(g.uy);
    free(g.ua);
    free(g.uu);
    free(g.uv);
    free(g.cy);
    free(g.cu);
    free(g.cv);
    g.line = NULL;
    g.uy = g.ua = g.uu = g.uv = g.cy = g.cu = g.cv = NULL;
}

/* The UI over the video, in 8 pixels of two rows at a time: nearly all
 * are all UI or all video. y even (comp and lock held). Returns 1 when
 * some of the video shows. */
static int blend_rows(unsigned y)
{
    unsigned w = g.w;
    const unsigned char *uy = g.uy + (size_t)y * w, *ua = g.ua + (size_t)y * w;
    const unsigned char *uu = g.uu + (size_t)(y / 2) * (w / 2), *uv = g.uv + (size_t)(y / 2) * (w / 2);
    unsigned char *cy = g.cy + (size_t)y * w, *cu = g.cu + (size_t)(y / 2) * (w / 2), *cv = g.cv + (size_t)(y / 2) * (w / 2);
    int hole = 0;
    for (unsigned x = 0; x < w;) {
        if (x + 8 <= w) {
            uint64_t a0, a1;
            memcpy(&a0, ua + x, 8);
            memcpy(&a1, ua + x + w, 8);
            if ((a0 & a1) == ~0ull) {
                memcpy(cy + x, uy + x, 8);
                memcpy(cy + x + w, uy + x + w, 8);
                memcpy(cu + x / 2, uu + x / 2, 4);
                memcpy(cv + x / 2, uv + x / 2, 4);
                x += 8;
                continue;
            }
            if (!(a0 | a1)) {
                hole = 1;
                for (unsigned i = x; i < x + 8; ++i) {
                    cy[i] = g.lut_y[cy[i]];
                    cy[i + w] = g.lut_y[cy[i + w]];
                }
                for (unsigned i = x / 2; i < x / 2 + 4; ++i) {
                    cu[i] = g.lut_c[cu[i]];
                    cv[i] = g.lut_c[cv[i]];
                }
                x += 8;
                continue;
            }
        }
        unsigned end = x + 8 <= w ? x + 8 : w;
        for (; x < end; x += 2) {
            unsigned wt = 0, i = x / 2;
            for (unsigned k = 0; k < 4; ++k) {
                size_t j = x + (k & 1) + (k >> 1) * (size_t)w;
                unsigned a = ua[j];
                wt += a;
                cy[j] = a == 255 ? uy[j] : (unsigned char)(uy[j] + (g.lut_y[cy[j]] * (255 - a) + 127) / 255);
            }
            if (wt == 1020) {
                cu[i] = uu[i];
                cv[i] = uv[i];
                continue;
            }
            hole = 1;
            unsigned u = uu[i] + (g.lut_c[cu[i]] * (1020 - wt) + 510) / 1020;
            unsigned v = uv[i] + (g.lut_c[cv[i]] * (1020 - wt) + 510) / 1020;
            cu[i] = (unsigned char)(u > 255 ? 255 : u);
            cv[i] = (unsigned char)(v > 255 ? 255 : v);
        }
    }
    return hole;
}

#define BLEND_ROWS 16               /* the UI may be flushed between these */

/* The picture now (comp held). Returns the UI generation it shows: what
 * is flushed meanwhile may be in it in part, and makes a newer one. */
static unsigned compose(void)
{
    size_t px = (size_t)g.w * g.h, cpx = px / 4;
    pthread_mutex_lock(&g.lock);
    unsigned gen = g.ui_gen;
    pthread_mutex_unlock(&g.lock);
    memset(g.cy, 16, px);
    memset(g.cu, 128, cpx);
    memset(g.cv, 128, cpx);
    hal_pic_t pic = { g.cy, g.cu, g.cv, g.w, g.h, g.w, g.w / 2 };
    int video = hal_display_grab(&pic) == 0, hole = 0;
    for (unsigned y = 0; y < g.h; y += BLEND_ROWS) {
        pthread_mutex_lock(&g.lock);
        for (unsigned r = y; r < y + BLEND_ROWS && r < g.h; r += 2) hole |= blend_rows(r);
        pthread_mutex_unlock(&g.lock);
    }
    /* With a tile on screen the picture changes with every camera picture;
     * with none it changes only with the UI. */
    pthread_mutex_lock(&g.lock);
    g.video = video && hole;
    pthread_mutex_unlock(&g.lock);
    return gen;
}

/* The picture halved (box filter) into c->half. */
static void halve(kvm_client_t *c)
{
    unsigned w = g.w / 2, h = g.h / 2, cw = w / 2, ch = h / 2;
    unsigned char *y = c->half, *u = y + (size_t)w * h, *v = u + (size_t)cw * ch;
    for (unsigned r = 0; r < h; ++r) {
        const unsigned char *a = g.cy + (size_t)(2 * r) * g.w, *b = a + g.w;
        for (unsigned x = 0; x < w; ++x)
            y[(size_t)r * w + x] = (unsigned char)((a[2 * x] + a[2 * x + 1] + b[2 * x] + b[2 * x + 1] + 2) >> 2);
    }
    for (unsigned r = 0; r < ch; ++r) {
        size_t s0 = (size_t)(2 * r) * (g.w / 2), s1 = s0 + g.w / 2;
        for (unsigned x = 0; x < cw; ++x) {
            u[(size_t)r * cw + x] =
                (unsigned char)((g.cu[s0 + 2 * x] + g.cu[s0 + 2 * x + 1] + g.cu[s1 + 2 * x] + g.cu[s1 + 2 * x + 1] + 2) >> 2);
            v[(size_t)r * cw + x] =
                (unsigned char)((g.cv[s0 + 2 * x] + g.cv[s0 + 2 * x + 1] + g.cv[s1 + 2 * x] + g.cv[s1 + 2 * x + 1] + 2) >> 2);
        }
    }
}

/* ---- the platform's JPEG encoder (hw_jpeg.h) ------------------------------------------- */

static kvm_jpeg_hw_fn hw_jpeg_fn(void) { return hw_jpeg_available() ? hw_jpeg : NULL; }

/* ---- kvm.h -------------------------------------------------------------------------------- */

int kvm_available(void)
{
    pthread_mutex_lock(&g.lock);
    int ok = g.disp != NULL;
    pthread_mutex_unlock(&g.lock);
    return ok;
}

void kvm_screen(unsigned *w, unsigned *h)
{
    pthread_mutex_lock(&g.lock);
    *w = g.w;
    *h = g.h;
    pthread_mutex_unlock(&g.lock);
}

static int pipe_pair(int fd[2])
{
    if (pipe2(fd, O_CLOEXEC | O_NONBLOCK) < 0) return -1;
    return 0;
}

static kvm_client_t *kvm_open_(const char *who, char *why, size_t cap)
{
    int p[2], k[2];
    if (pipe_pair(p) < 0) {
        snprintf(why, cap, "pipe: %s", strerror(errno));
        return NULL;
    }
    if (pipe_pair(k) < 0) {
        snprintf(why, cap, "pipe: %s", strerror(errno));
        close(p[0]);
        close(p[1]);
        return NULL;
    }
    kvm_client_t *c = NULL;
    int first = 0;
    pthread_mutex_lock(&g.lock);
    if (!g.disp) {
        snprintf(why, cap, "no screen");
    } else {
        for (int i = 0; i < KVM_CLIENTS && !c; ++i)
            if (!g.c[i].used) c = &g.c[i];
        if (!c) snprintf(why, cap, "%d viewers are connected already", KVM_CLIENTS);
    }
    if (c && !g.n && !g.feed) {
        if (buffers_alloc() < 0) {
            buffers_free();
            snprintf(why, cap, "out of memory");
            c = NULL;
        } else {
            first = 1;
            g.active = 1;
            g.want_full = 1;
            g.primed = 0;
            g.video = 1;
        }
    }
    if (c) {
        memset(c, 0, sizeof *c);
        c->used = 1;
        snprintf(c->who, sizeof c->who, "%s", who);
        c->ptr_fd = p[1];
        c->kbd_fd = k[1];
        c->scale = 1;
        c->quality = 75;
        c->reinit = 1;
        g.pend[g.n_pend] = p[0];
        g.pend_kbd[g.n_pend++] = 0;
        g.pend[g.n_pend] = k[0];
        g.pend_kbd[g.n_pend++] = 1;
        ++g.n;
    }
    pthread_mutex_unlock(&g.lock);
    if (!c) {
        close(p[0]);
        close(p[1]);
        close(k[0]);
        close(k[1]);
        return NULL;
    }
    if (first) hal_display_grab_keep(1);
    vg_log("kvm: %s connected", c->who);
    return c;
}

/* The last user gone (g.active already 0): the buffers and the
 * platform's pictures given back. */
static void users_gone(void)
{
    pthread_mutex_lock(&g.comp);
    pthread_mutex_lock(&g.lock);
    if (!g.n && !g.feed) buffers_free();
    pthread_mutex_unlock(&g.lock);
    pthread_mutex_unlock(&g.comp);
    hal_display_grab_keep(0);
}

static void kvm_close_(kvm_client_t *c)
{
    if (!c) return;
    vg_log("kvm: %s disconnected", c->who);
    pthread_mutex_lock(&g.lock);
    /* The evdev reader sees the end of the pipes and lets go of the
     * buttons and keys they held. */
    close(c->ptr_fd);
    close(c->kbd_fd);
    int held = c->hw_held;
    kvm_enc_free(&c->enc);
    free(c->half);
    memset(c, 0, sizeof *c);
    int last = --g.n == 0 && !g.feed;
    if (last) g.active = 0;
    pthread_mutex_unlock(&g.lock);
    /* after g.lock: the encoder's lock may be held for a whole picture
     * (seconds on a slow one), and the other viewers need g.lock */
    if (held) hw_jpeg_drop();
    if (!last) return;
    users_gone();
}

void kvm_options(kvm_client_t *c, int scale, int quality)
{
    scale = scale == 2 ? 2 : 1;
    quality = quality < 10 ? 10 : quality > 95 ? 95 : quality;
    pthread_mutex_lock(&g.lock);
    if (scale != c->scale || quality != c->quality) {
        c->scale = scale;
        c->quality = quality;
        c->reinit = 1;
        pthread_cond_broadcast(&g.cond);
    }
    pthread_mutex_unlock(&g.lock);
}

void kvm_wake(kvm_client_t *c)
{
    pthread_mutex_lock(&g.lock);
    c->wake = 1;
    pthread_cond_broadcast(&g.cond);
    pthread_mutex_unlock(&g.lock);
}

void kvm_last(kvm_client_t *c, unsigned *ms, size_t *bytes)
{
    pthread_mutex_lock(&g.lock);
    *ms = c->last_ms;
    *bytes = c->last_bytes;
    pthread_mutex_unlock(&g.lock);
}

int kvm_next(kvm_client_t *c, int max_fps, unsigned char **msg, size_t *len, int timeout_ms)
{
    *msg = NULL;
    *len = 0;
    struct timespec deadline = ms_from_now(timeout_ms), prime_by = ms_from_now(PRIME_WAIT_MS);
    if (max_fps < 1) max_fps = 1;
    for (;;) {
        pthread_mutex_lock(&g.lock);
        for (;;) {
            if (!g.disp) {
                pthread_mutex_unlock(&g.lock);
                return -1;
            }
            if (c->wake) {
                c->wake = 0;
                pthread_mutex_unlock(&g.lock);
                return 0;
            }
            if (ms_until(&deadline) <= 0) {
                pthread_mutex_unlock(&g.lock);
                return 0;
            }
            if (!g.primed && ms_until(&prime_by) > 0) {
                wait_until(ms_until(&prime_by) < ms_until(&deadline) ? &prime_by : &deadline);
                continue;
            }
            if (ms_until(&c->next) > 0) {
                wait_until(ms_until(&c->next) < ms_until(&deadline) ? &c->next : &deadline);
                continue;
            }
            if (!c->reinit && !g.video && g.ui_gen == c->ui_seen) {
                wait_until(&deadline);
                continue;
            }
            break;
        }
        int scale = c->scale, quality = c->quality, reinit = c->reinit;
        c->reinit = 0;
        pthread_mutex_unlock(&g.lock);

        struct timespec t0;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        pthread_mutex_lock(&g.comp);
        int rc = -1;
        unsigned sw = g.w / (unsigned)scale, sh = g.h / (unsigned)scale;
        if (reinit || !c->enc.sent) {
            kvm_enc_free(&c->enc);
            free(c->half);
            c->half = scale == 2 ? malloc((size_t)sw * sh * 3 / 2) : NULL;
            if ((scale == 2 && !c->half) || kvm_enc_init(&c->enc, sw, sh) < 0) goto out;
            c->enc.hw = hw_jpeg_fn();
            if (c->enc.hw && !c->hw_held) {     /* the encoder kept set up while this viewer is here */
                hw_jpeg_hold();
                c->hw_held = 1;
            }
        }
        if (!g.cy) goto out;            /* the last viewer went meanwhile */
        unsigned gen = compose();
        jpeg_planes_t p = { g.cy, g.cu, g.cv, g.w, g.h, g.w, g.w / 2 };
        if (scale == 2) {
            halve(c);
            p = (jpeg_planes_t){ c->half, c->half + (size_t)sw * sh, c->half + (size_t)sw * sh * 5 / 4,
                                 sw, sh, sw, sw / 2 };
        }
        rc = kvm_enc_frame(&c->enc, &p, quality, msg, len);
        c->ui_seen = gen;
out:
        pthread_mutex_unlock(&g.comp);
        long cost = -ms_until(&t0);
        /* At most max_fps, and encoding at most half the time: on a
         * two-core NVR the zero channel never takes more than half a core
         * per viewer from the decoders' feeders and the recordings. */
        long gap = 1000 / max_fps;
        if (gap < 2 * cost) gap = 2 * cost;
        pthread_mutex_lock(&g.lock);
        c->next = ms_from_now(gap - cost > 0 ? gap - cost : 0);
        if (rc == 1) {
            c->last_ms = (unsigned)cost;
            c->last_bytes = *len;
        }
        pthread_mutex_unlock(&g.lock);
        if (rc != 0) return rc < 0 ? (g.disp ? 0 : -1) : 1;
        /* nothing changed after all (a still camera): wait for more */
    }
}

int kvm_input(kvm_client_t *c, const char *msg, size_t len)
{
    unsigned w, h;
    kvm_screen(&w, &h);
    kvm_ev_t ev[8];
    int n = kvm_input_events(msg, len, w, h, ev, 8);
    if (n < 0) return -1;
    int np = 0, nk = 0;
    vg_input_event_t pe[8], ke[8];
    for (int i = 0; i < n; ++i) {
        vg_input_event_t e;
        memset(&e, 0, sizeof e);
        e.type = ev[i].type;
        e.code = ev[i].code;
        e.value = ev[i].value;
        if (ev[i].dev == KVM_DEV_KEYBOARD) ke[nk++] = e;
        else pe[np++] = e;
    }
    pthread_mutex_lock(&g.lock);
    /* At most a few events at once, under PIPE_BUF: written whole or not
     * at all. A full pipe (the UI stuck) drops them. */
    if (np && write(c->ptr_fd, pe, sizeof pe[0] * (size_t)np) < 0) { /* dropped */ }
    if (nk && write(c->kbd_fd, ke, sizeof ke[0] * (size_t)nk) < 0) { /* dropped */ }
    pthread_mutex_unlock(&g.lock);
    return 0;
}

/* ---- the stream's feed: the picture for the platform's encoder ---------------------------- */

/* Composing the screen is the costly part of the zero channel: on the
 * SSR621Q (two A7 cores) the feed alone took about 45 % of a core at
 * 1280x720, with no one watching. So it composes only while someone
 * watches the stream (g_feed.watched), and for FEED_LINGER_MS after the
 * last one left: a client's DESCRIBE and PLAY, or a web tile reopened,
 * come back to a running feed. It also runs that long from its start, so
 * the stream's size and parameter sets are known (stream_tap_info) before
 * the first client asks. In between it lets go of the picture as a last
 * viewer does: the buffers are freed and the platform keeps no pictures
 * aside. */
#define FEED_LINGER_MS 5000
#define FEED_POLL_MS   50

static struct {
    pthread_t      th;
    int            on;
    atomic_int     stop;
    unsigned       w, h, fps;
    int          (*watched)(void);  /* NULL: always */
    int            held;            /* a user of the picture now (g.feed); the feed's thread, or g_users */
    unsigned char *pic;             /* w x h, 4:2:0 planes, while held */
    unsigned      *xmap;            /* source column of each output column (luma) */
} g_feed;

/* The picture at the stream's size: nearest pixel (the stream is a view of
 * the screen, not a copy of it; a filter would cost the CPU each picture). */
static void feed_scale(void)
{
    unsigned w = g_feed.w, h = g_feed.h, cw = w / 2, ch = h / 2;
    unsigned char *y = g_feed.pic, *u = y + (size_t)w * h, *v = u + (size_t)cw * ch;
    if (w == g.w && h == g.h) {
        memcpy(y, g.cy, (size_t)w * h);
        memcpy(u, g.cu, (size_t)cw * ch);
        memcpy(v, g.cv, (size_t)cw * ch);
        return;
    }
    const unsigned *xm = g_feed.xmap;
    for (unsigned r = 0; r < h; ++r) {
        const unsigned char *s = g.cy + (size_t)(r * g.h / h) * g.w;
        unsigned char *d = y + (size_t)r * w;
        for (unsigned x = 0; x < w; ++x) d[x] = s[xm[x]];
    }
    for (unsigned r = 0; r < ch; ++r) {
        size_t so = (size_t)(r * (g.h / 2) / ch) * (g.w / 2);
        unsigned char *du = u + (size_t)r * cw, *dv = v + (size_t)r * cw;
        for (unsigned x = 0; x < cw; ++x) {
            unsigned sx = xm[2 * x] / 2;
            du[x] = g.cu[so + sx];
            dv[x] = g.cv[so + sx];
        }
    }
}

/* A viewer or the feed coming as the first user, or going as the last,
 * is one step: buffers, the platform's pictures kept or let go. Without
 * this, a viewer opening while the feed leaves could allocate over the
 * buffers being freed and then lose the pictures to the feed's release. */
static pthread_mutex_t g_users = PTHREAD_MUTEX_INITIALIZER;

/* The feed becomes a user of the picture (g_users held): the buffers for
 * a first user, a whole new UI, the platform's pictures kept. 0; -2 no
 * screen; -1 out of memory. */
static int feed_hold_(char *why, size_t cap)
{
    if (g_feed.held) return 0;
    pthread_mutex_lock(&g.lock);
    if (!g.disp) {
        pthread_mutex_unlock(&g.lock);
        snprintf(why, cap, "no screen yet");
        return -2;
    }
    int first = !g.n;
    g_feed.pic = malloc((size_t)g_feed.w * g_feed.h * 3 / 2);
    if (!g_feed.pic || (first && buffers_alloc() < 0)) {
        if (first) buffers_free();
        free(g_feed.pic);
        g_feed.pic = NULL;
        pthread_mutex_unlock(&g.lock);
        snprintf(why, cap, "out of memory");
        return -1;
    }
    g.feed = 1;
    if (first) {
        g.active = 1;
        g.want_full = 1;
        g.primed = 0;
        g.video = 1;
    }
    pthread_mutex_unlock(&g.lock);
    if (first) hal_display_grab_keep(1);
    g_feed.held = 1;
    return 0;
}

/* The feed no longer a user (g_users held; its thread, or after it ended). */
static void feed_let_go_(void)
{
    if (!g_feed.held) return;
    pthread_mutex_lock(&g.lock);
    g.feed = 0;
    int last = !g.n;
    if (last) g.active = 0;
    pthread_mutex_unlock(&g.lock);
    free(g_feed.pic);
    g_feed.pic = NULL;
    g_feed.held = 0;
    if (last) users_gone();
}

static void *feed_main(void *arg)
{
    vg_thread_name("kvm-feed");
    (void)arg;
    struct timespec prime_by = ms_from_now(PRIME_WAIT_MS), seen = ms_from_now(0);
    unsigned long n = 0, dropped = 0;
    int told_oom = 0;
    /* after a hold that failed (no memory): the next try, not every poll */
    struct timespec retry_at = ms_from_now(0);
    while (!atomic_load(&g_feed.stop)) {
        if (g_feed.watched) {
            if (g_feed.watched()) seen = ms_from_now(0);
            int want = ms_until(&seen) > -FEED_LINGER_MS;
            if (want != g_feed.held && (!want || ms_until(&retry_at) <= 0)) {
                char why[64] = "";
                int rc = 0;
                pthread_mutex_lock(&g_users);
                if (want) rc = feed_hold_(why, sizeof why);
                else feed_let_go_();
                pthread_mutex_unlock(&g_users);
                if (!want) {
                    vg_log("kvm: no one watches the zero channel's stream: not composed until someone does");
                } else if (rc == 0) {
                    prime_by = ms_from_now(PRIME_WAIT_MS);
                    told_oom = 0;
                    vg_log("kvm: the zero channel's stream watched: composed again");
                } else {
                    retry_at = ms_from_now(1000);
                    if (!told_oom++) vg_log("kvm: the zero channel's stream cannot be composed now: %s", why);
                }
            }
            if (!g_feed.held) {
                usleep(FEED_POLL_MS * 1000);
                continue;
            }
        }
        /* A first picture waits for the whole UI, as a viewer's does. */
        pthread_mutex_lock(&g.lock);
        int primed = g.primed;
        pthread_mutex_unlock(&g.lock);
        if (!primed && ms_until(&prime_by) > 0) {
            usleep(20000);
            continue;
        }
        struct timespec t0;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        pthread_mutex_lock(&g.comp);
        int have = g.cy != NULL;
        if (have) {
            compose();
            feed_scale();
        }
        pthread_mutex_unlock(&g.comp);
        if (have) {
            unsigned w = g_feed.w, h = g_feed.h;
            hal_pic_t pic = { g_feed.pic, g_feed.pic + (size_t)w * h, g_feed.pic + (size_t)w * h * 5 / 4, w, h, w, w / 2 };
            if (hal_zero_push(&pic) < 0 && !(dropped++ % 100))
                vg_log("kvm: the stream's encoder took no picture (%lu so far)", dropped);
            ++n;
        }
        /* At its rate, and composing at most half the time (as a viewer). */
        long cost = -ms_until(&t0), gap = 1000 / (long)g_feed.fps;
        if (gap < 2 * cost) gap = 2 * cost;
        long left = gap - cost;
        while (left > 0 && !atomic_load(&g_feed.stop)) {
            long step = left > 50 ? 50 : left;
            usleep((useconds_t)step * 1000);
            left -= step;
        }
    }
    vg_log("kvm: the stream's feed stopped after %lu pictures", n);
    return NULL;
}

/* ---- who uses the picture: one at a time through its first and last ---------------------- */

kvm_client_t *kvm_open(const char *who, char *why, size_t cap)
{
    pthread_mutex_lock(&g_users);
    kvm_client_t *c = kvm_open_(who, why, cap);
    pthread_mutex_unlock(&g_users);
    return c;
}

void kvm_close(kvm_client_t *c)
{
    pthread_mutex_lock(&g_users);
    kvm_close_(c);
    pthread_mutex_unlock(&g_users);
}

/* The feed's thread takes g_users itself (feed_main), so it is joined
 * without it. kvm_feed_start and kvm_feed_stop run on the main thread
 * alone (kvm_app.h). */
int kvm_feed_start(unsigned w, unsigned h, unsigned fps, int (*watched)(void), char *why, size_t cap)
{
    kvm_feed_stop();
    if (!w || !h || (w & 1) || (h & 1) || !fps) {
        snprintf(why, cap, "the stream's size %ux%u or rate %u", w, h, fps);
        return -1;
    }
    pthread_mutex_lock(&g_users);
    pthread_mutex_lock(&g.lock);
    unsigned sw = g.w, sh = g.h;
    int up = g.disp != NULL;
    pthread_mutex_unlock(&g.lock);
    if (!up || w > sw || h > sh) {
        pthread_mutex_unlock(&g_users);
        if (!up) snprintf(why, cap, "no screen yet");
        else snprintf(why, cap, "%ux%u is larger than the screen (%ux%u)", w, h, sw, sh);
        return up ? -1 : -2;
    }
    g_feed.w = w;
    g_feed.h = h;
    g_feed.fps = fps;
    g_feed.watched = watched;
    g_feed.xmap = malloc(w * sizeof *g_feed.xmap);
    int rc = g_feed.xmap ? feed_hold_(why, cap) : -1;
    if (!g_feed.xmap) snprintf(why, cap, "out of memory");
    if (rc == 0) {
        for (unsigned x = 0; x < w; ++x) g_feed.xmap[x] = x * sw / w;
        atomic_store(&g_feed.stop, 0);
        if (pthread_create(&g_feed.th, NULL, feed_main, NULL) != 0) {
            snprintf(why, cap, "no thread");
            feed_let_go_();
            rc = -1;
        }
    }
    if (rc != 0) {
        free(g_feed.xmap);
        memset(&g_feed, 0, sizeof g_feed);
        pthread_mutex_unlock(&g_users);
        return rc;
    }
    g_feed.on = 1;
    pthread_mutex_unlock(&g_users);
    vg_log("kvm: the zero channel's stream composed here, %ux%u at %u fps%s", w, h, fps,
           watched ? ", while someone watches it" : "");
    return 0;
}

void kvm_feed_stop(void)
{
    if (!g_feed.on) return;
    atomic_store(&g_feed.stop, 1);
    pthread_join(g_feed.th, NULL);
    pthread_mutex_lock(&g_users);
    feed_let_go_();
    free(g_feed.xmap);
    memset(&g_feed, 0, sizeof g_feed);
    pthread_mutex_unlock(&g_users);
}
