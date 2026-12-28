/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hal_ui_a1.c — the UI layer on the A1's ARGB plane. LVGL renders at the
 * screen's size (1280x720) into a copy in normal memory; the display has
 * no scaler for the plane, so what changed is enlarged to the output's
 * size here, on the CPU, into the buffer not on screen, which is then
 * shown whole. The copy matters twice: that buffer is two refreshes old,
 * and it is mapped uncached, so it is only ever written. */
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "lvgl.h"

#include "hal_ui.h"
#include "hal_ui_a1.h"
#include "vde_out.h"

#define DRAW_LINES 60

typedef struct { uint16_t at, frac; } step_t;       /* a source pixel, and 0..256 of the way to the next */

static struct {
    uint32_t *shadow;               /* w x h, what the UI looks like */
    int       w, h;
    unsigned  gen;                  /* the output's (vde_size) the tables are for */
    int       ow, oh;
    step_t   *sx, *sy;
    uint32_t *line;                 /* an output line, before it goes out */
    lv_area_t dirty, prev;          /* changed this and the last refresh */
    int       have_dirty, have_prev;
} u;

static void area_join(lv_area_t *acc, int *have, const lv_area_t *a)
{
    if (!*have) {
        *acc = *a;
        *have = 1;
        return;
    }
    if (a->x1 < acc->x1) acc->x1 = a->x1;
    if (a->y1 < acc->y1) acc->y1 = a->y1;
    if (a->x2 > acc->x2) acc->x2 = a->x2;
    if (a->y2 > acc->y2) acc->y2 = a->y2;
}

static step_t *steps(int from, int to)
{
    step_t *s = malloc((size_t)to * sizeof *s);
    for (int i = 0; s && i < to; ++i) {
        /* pixel centres on pixel centres, 1/256 */
        long long p = ((2LL * i + 1) * from * 128) / to - 128;
        if (p < 0) p = 0;
        if (p > (from - 1) * 256LL) p = (from - 1) * 256LL;
        s[i] = (step_t){ (uint16_t)(p >> 8), (uint16_t)(p & 255) };
    }
    return s;
}

/* The output's size changed (or is first seen): new tables. */
static int fit_output(void)
{
    unsigned w, h, gen = vde_size(&w, &h);
    if (u.sx && gen == u.gen) return 0;
    free(u.sx);
    free(u.sy);
    free(u.line);
    u.sx = steps(u.w, (int)w);
    u.sy = steps(u.h, (int)h);
    u.line = malloc((size_t)w * 4);
    if (!u.sx || !u.sy || !u.line) {
        free(u.sx);
        u.sx = NULL;
        return -1;
    }
    u.gen = gen;
    u.ow = (int)w;
    u.oh = (int)h;
    /* both buffers are new: all of it into each */
    u.dirty = (lv_area_t){ 0, 0, u.w - 1, u.h - 1 };
    u.prev = u.dirty;
    u.have_dirty = u.have_prev = 1;
    return 0;
}

/* Between four pixels, straight alpha: a colour counts by its alpha, or
 * what LVGL leaves in the transparent ones would bleed into the edges. */
static uint32_t mix(uint32_t a, uint32_t b, uint32_t c, uint32_t d, unsigned fx, unsigned fy)
{
    if (a == b && a == c && a == d) return a;
    uint32_t p[4] = { a, b, c, d };
    unsigned k[4] = { (256 - fx) * (256 - fy), fx * (256 - fy), (256 - fx) * fy, fx * fy };
    if ((a & b & c & d) >> 24 == 255) {
        uint32_t o = 0xff000000u;
        for (int s = 0; s < 24; s += 8) {
            unsigned v = 0;
            for (int i = 0; i < 4; ++i) v += ((p[i] >> s) & 255) * k[i];
            o |= ((v + 32768) >> 16) << s;
        }
        return o;
    }
    unsigned al = 0, wa[4];
    for (int i = 0; i < 4; ++i) al += wa[i] = (p[i] >> 24) * (k[i] >> 4);           /* at most 255 << 12 */
    if (al < 2048) return 0;
    uint32_t o = ((al + 2048) >> 12) << 24;
    for (int s = 0; s < 24; s += 8) {
        uint32_t v = al / 2;
        for (int i = 0; i < 4; ++i) v += ((p[i] >> s) & 255) * wa[i];
        o |= (v / al) << s;
    }
    return o;
}

/* Screen area `a` into output buffer `b`. */
static void copy_out(vde_buf_t *b, const lv_area_t *a)
{
    if (u.ow == u.w && u.oh == u.h) {
        for (int y = a->y1; y <= a->y2; ++y)
            memcpy(b->map + (size_t)y * b->pitch + (size_t)a->x1 * 4, u.shadow + (size_t)y * (size_t)u.w + a->x1,
                   (size_t)(a->x2 - a->x1 + 1) * 4);
        return;
    }
    /* a pixel more on each side: those between it and its neighbours */
    int x1 = (a->x1 - 1) * u.ow / u.w, x2 = (a->x2 + 2) * u.ow / u.w + 1;
    int y1 = (a->y1 - 1) * u.oh / u.h, y2 = (a->y2 + 2) * u.oh / u.h + 1;
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if (x2 > u.ow) x2 = u.ow;
    if (y2 > u.oh) y2 = u.oh;
    for (int y = y1; y < y2; ++y) {
        step_t v = u.sy[y];
        const uint32_t *r0 = u.shadow + (size_t)v.at * (size_t)u.w;
        const uint32_t *r1 = v.at + 1 < u.h ? r0 + u.w : r0;
        for (int x = x1; x < x2; ++x) {
            step_t s = u.sx[x];
            int n = s.at + 1 < u.w ? s.at + 1 : s.at;
            u.line[x] = mix(r0[s.at], r0[n], r1[s.at], r1[n], s.frac, v.frac);
        }
        memcpy(b->map + (size_t)y * b->pitch + (size_t)x1 * 4, u.line + x1, (size_t)(x2 - x1) * 4);
    }
}

/* What changed, on screen. */
static void present(void)
{
    int i;
    if (fit_output() < 0 || !u.have_dirty) return;
    vde_buf_t *b = vde_ui_back(&i);
    /* not taken: it stays dirty for the next refresh */
    if (!b || (int)b->w != u.ow || (int)b->h != u.oh) return;
    lv_area_t all = u.dirty;
    int have = 1;
    if (u.have_prev) area_join(&all, &have, &u.prev);
    copy_out(b, &all);
    vde_ui_post(i);
    u.prev = u.dirty;
    u.have_prev = 1;
    u.have_dirty = 0;
}

static void flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px)
{
    size_t row = (size_t)lv_area_get_width(area) * 4;
    for (int y = area->y1; y <= area->y2; ++y, px += row)
        memcpy(u.shadow + (size_t)y * (size_t)u.w + area->x1, px, row);
    area_join(&u.dirty, &u.have_dirty, area);

    if (lv_display_flush_is_last(disp)) present();
    lv_display_flush_ready(disp);
}

lv_display_t *hal_ui_create(unsigned w, unsigned h)
{
    u.w = (int)w;
    u.h = (int)h;
    u.shadow = calloc((size_t)w * h, 4);
    size_t sz = (size_t)w * DRAW_LINES * 4;
    void *b1 = malloc(sz), *b2 = malloc(sz);
    lv_display_t *disp = u.shadow && b1 && b2 ? lv_display_create((int32_t)w, (int32_t)h) : NULL;
    if (!disp) {
        free(b1);
        free(b2);
        free(u.shadow);
        u.shadow = NULL;
        return NULL;
    }
    lv_display_set_color_format(disp, LV_COLOR_FORMAT_ARGB8888);
    lv_display_set_buffers(disp, b1, b2, (uint32_t)sz, LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(disp, flush_cb);
    return disp;
}

void hal_ui_hole(lv_color_t *color, lv_opa_t *opa)
{
    *color = lv_color_black();
    *opa = LV_OPA_TRANSP;
}

/* The arrow is enlarged as the UI is (nearest pixel: its alpha is 0 or
 * 255), and again when the output's size changes. */
static pthread_mutex_t c_lock = PTHREAD_MUTEX_INITIALIZER;      /* the mouse moves it from its own thread */
static struct {
    uint32_t *argb;
    int       w, h, x, y, show;
    unsigned  gen;
} c;

static int cursor_fit(void)
{
    unsigned ow, oh;
    c.gen = vde_size(&ow, &oh);
    int w = (int)(((unsigned)c.w * ow + (unsigned)u.w / 2) / (unsigned)u.w);
    int h = (int)(((unsigned)c.h * oh + (unsigned)u.h / 2) / (unsigned)u.h);
    uint32_t *p = w > 0 && h > 0 ? malloc((size_t)w * (size_t)h * 4) : NULL;
    if (!p) return -1;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) p[y * w + x] = c.argb[y * c.h / h * c.w + x * c.w / w];
    int rc = vde_cursor_create(p, w, h);
    free(p);
    return rc;
}

static void cursor_put(void)
{
    unsigned ow, oh;
    if (!c.argb) return;
    /* only at a mode change, the one time it may wait for the display */
    if (vde_size(&ow, &oh) != c.gen) cursor_fit();
    vde_cursor_set((int)((long long)c.x * ow / u.w), (int)((long long)c.y * oh / u.h), c.show);
}

int hal_ui_cursor_create(const uint32_t *argb, int w, int h)
{
    if (!u.w || w < 1 || h < 1) return -1;
    size_t n = (size_t)w * (size_t)h * 4;
    uint32_t *p = malloc(n);
    if (!p) return -1;
    memcpy(p, argb, n);
    pthread_mutex_lock(&c_lock);
    free(c.argb);
    c.argb = p;
    c.w = w;
    c.h = h;
    c.x = u.w / 2;
    c.y = u.h / 2;
    c.show = 0;
    int rc = cursor_fit();
    if (rc < 0) {
        free(c.argb);
        c.argb = NULL;
    }
    pthread_mutex_unlock(&c_lock);
    return rc;
}

void hal_ui_cursor_move(int x, int y)
{
    pthread_mutex_lock(&c_lock);
    c.x = x;
    c.y = y;
    cursor_put();
    pthread_mutex_unlock(&c_lock);
}

void hal_ui_cursor_show(int on)
{
    pthread_mutex_lock(&c_lock);
    c.show = on != 0;
    cursor_put();
    pthread_mutex_unlock(&c_lock);
}

void hal_ui_cursor_delete(void)
{
    vde_cursor_delete();
    pthread_mutex_lock(&c_lock);
    free(c.argb);
    c.argb = NULL;
    pthread_mutex_unlock(&c_lock);
}

void ui_a1_mode_changed(void)
{
    if (!u.shadow) return;
    present();
    pthread_mutex_lock(&c_lock);
    cursor_put();
    pthread_mutex_unlock(&c_lock);
}
