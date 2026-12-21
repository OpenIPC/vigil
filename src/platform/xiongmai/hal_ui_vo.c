/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hal_ui_vo.c — the UI layer on the Xiongmai VO's image layer (vo_out.c):
 * ARGB8888, blended over the video with per-pixel alpha; ARGB1555 on the
 * XM8536E, whose image layer cannot read a 1280-pixel ARGB8888 line: a
 * pixel there is opaque from half its alpha up, its colour dithered to 5
 * bits a channel (px_scale.h). Tiles are fully transparent holes.
 *
 * ARGB1555 buffers are the output's size (vo_out.h): the UI's 1280x720 is
 * scaled to them here with the shared bilinear scale (px_scale.h, as on
 * Novatek), on its 8-bit alpha before that is cut to one bit, so a
 * letter's edge falls where its anti-aliasing puts it. The VO scaling the
 * 1-bit picture instead repeats pixels: at 1080p every other column and
 * row twice, strokes of uneven width and letters losing a stroke. The
 * rows are split between this thread and a helper (the XM8536E has two
 * Cortex-A5 cores): a full 1920x1080 in about 65 ms, a quarter of
 * the screen in 15.
 *
 * Double-buffered so a frame is never shown half drawn: LVGL renders
 * (partial mode) into a full-screen shadow copy in normal RAM; at the end
 * of each refresh the changed area is copied into the buffer not on
 * screen, which is then shown. That buffer is two refreshes old, so it
 * gets this refresh's and the previous refresh's changes; scaled, the
 * previous refresh's are copied from the buffer on the screen rather than
 * scaled again. */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lvgl.h"

#include "hal_ui.h"
#include "px_scale.h"
#include "vo_out.h"

#define DRAW_LINES 60

static struct {
    uint8_t  *shadow;               /* w*h*4, what the UI looks like */
    unsigned  w, h;
    int       front;                /* UI buffer on screen */
    lv_area_t dirty, prev_dirty;    /* changed this / last refresh */
    int       have_dirty, have_prev;
    unsigned  gen;                  /* the buffers' vo_ui_buf_t.gen when last drawn into */
    px_scale_t sc;                  /* this thread's tables */
} u;

/* The helper that scales the lower part of an area: its job (the buffer
 * and the destination rows) and its end. */
static struct {
    pthread_t       th;
    int             up;
    pthread_mutex_t lk;
    pthread_cond_t  cv;
    px_scale_t      sc;
    vo_ui_buf_t    *dst;
    int             x0, y0, x1, y1;
    unsigned        job, done;
} hp = { .lk = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };

static void scale_rect(px_scale_t *sc, vo_ui_buf_t *dst, int x0, int y0, int x1, int y1)
{
    px_scale_rect(sc, (const uint32_t *)(const void *)u.shadow, u.w, u.h, dst->map, dst->pitch, PX_ARGB1555,
                  (int)dst->width, (int)dst->height, x0, y0, x1, y1);
}

static void *helper(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&hp.lk);
    for (;;) {
        while (hp.job == hp.done) pthread_cond_wait(&hp.cv, &hp.lk);
        vo_ui_buf_t *dst = hp.dst;
        int x0 = hp.x0, y0 = hp.y0, x1 = hp.x1, y1 = hp.y1;
        pthread_mutex_unlock(&hp.lk);
        scale_rect(&hp.sc, dst, x0, y0, x1, y1);
        pthread_mutex_lock(&hp.lk);
        hp.done = hp.job;
        pthread_cond_broadcast(&hp.cv);
    }
    return NULL;
}

/* The source area `a` (the UI's coordinates) as the part of a buffer of
 * another size it is scaled into. */
static void area_out(const lv_area_t *a, const vo_ui_buf_t *b, lv_area_t *o)
{
    int x0, y0, x1, y1;
    px_scale_area(u.w, u.h, (int)b->width, (int)b->height, a->x1, a->y1, a->x2, a->y2, &x0, &y0, &x1, &y1);
    lv_area_set(o, x0, y0, x1, y1);
}

/* Source area `a` into an ARGB1555 buffer of another size than the UI's:
 * the lower half of the rows by the helper, where there is one and the
 * area is worth it. */
static void copy_scaled(vo_ui_buf_t *dst, const lv_area_t *a)
{
    lv_area_t o;
    area_out(a, dst, &o);
    int32_t h = lv_area_get_height(&o);
    if (!hp.up || h < 64 || (int64_t)h * lv_area_get_width(&o) < 131072) {
        scale_rect(&u.sc, dst, o.x1, o.y1, o.x2, o.y2);
        return;
    }
    int32_t mid = o.y1 + h / 2;
    pthread_mutex_lock(&hp.lk);
    hp.dst = dst;
    hp.x0 = o.x1, hp.y0 = mid, hp.x1 = o.x2, hp.y1 = o.y2;
    unsigned job = ++hp.job;
    pthread_cond_broadcast(&hp.cv);
    pthread_mutex_unlock(&hp.lk);
    scale_rect(&u.sc, dst, o.x1, o.y1, o.x2, mid - 1);
    pthread_mutex_lock(&hp.lk);
    while (hp.done != job) pthread_cond_wait(&hp.cv, &hp.lk);
    pthread_mutex_unlock(&hp.lk);
}

/* Destination area `o` copied from buffer `src`, which has it as it is
 * still to be. */
static void copy_rows(vo_ui_buf_t *dst, const vo_ui_buf_t *src, const lv_area_t *o)
{
    size_t n = (size_t)lv_area_get_width(o) * dst->bpp;
    for (int32_t y = o->y1; y <= o->y2; ++y)
        memcpy(dst->map + (size_t)y * dst->pitch + (size_t)o->x1 * dst->bpp,
               src->map + (size_t)y * src->pitch + (size_t)o->x1 * src->bpp, n);
}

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

/* Source area `a` into buffer `dst`: ARGB8888 premultiplied (LVGL leaves
 * colour in pixels it made fully transparent); ARGB1555 as px_scale
 * makes it, scaled where the buffer is another size. */
static void copy_out(vo_ui_buf_t *dst, const lv_area_t *a)
{
    if (dst->bpp == 2) {
        if (dst->width != u.w || dst->height != u.h)
            copy_scaled(dst, a);
        else
            px_scale_put(&u.sc, (const uint32_t *)(const void *)u.shadow, u.w, u.h, dst->map, dst->pitch,
                         PX_ARGB1555, (int)u.w, (int)u.h, a->x1, a->y1, a->x2, a->y2);
        return;
    }
    if (dst->width != u.w || dst->height != u.h) return;
    int32_t w = lv_area_get_width(a);
    for (int32_t y = a->y1; y <= a->y2; ++y) {
        const uint8_t *s = u.shadow + ((size_t)y * u.w + (size_t)a->x1) * 4;
        uint8_t *d = dst->map + (size_t)y * dst->pitch + (size_t)a->x1 * 4;
        for (int32_t x = 0; x < w; ++x, s += 4, d += 4) {
            uint32_t al = s[3];
            if (al == 255) {
                memcpy(d, s, 4);
            } else if (al == 0) {
                memset(d, 0, 4);
            } else {
                d[0] = (uint8_t)((s[0] * al + 127) / 255);
                d[1] = (uint8_t)((s[1] * al + 127) / 255);
                d[2] = (uint8_t)((s[2] * al + 127) / 255);
                d[3] = (uint8_t)al;
            }
        }
    }
}

static void flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px)
{
    int32_t w = lv_area_get_width(area);
    size_t row = (size_t)w * 4;
    for (int32_t y = area->y1; y <= area->y2; ++y) {
        memcpy(u.shadow + ((size_t)y * u.w + (size_t)area->x1) * 4, px, row);
        px += row;
    }
    area_join(&u.dirty, &u.have_dirty, area);

    if (lv_display_flush_is_last(disp) && u.have_dirty) {
        int back = !u.front;
        vo_ui_buf_t *b = vo_ui_buf(back);
        lv_area_t all = u.dirty;
        int have = 1;
        if (u.have_prev) area_join(&all, &have, &u.prev_dirty);
        int full = b->gen != u.gen;
        if (full) {
            /* the buffers were blanked at another size or in another
             * format (vo_out.c): all of the screen into both, this one
             * now and the other next */
            u.gen = b->gen;
            lv_area_set(&all, 0, 0, (int32_t)u.w - 1, (int32_t)u.h - 1);
            u.dirty = all;
        }
        vo_ui_buf_t *f = u.have_prev && !full ? vo_ui_buf_now(u.front) : NULL;
        if (f && f->gen == b->gen && f->width == b->width && f->height == b->height &&
            (b->width != u.w || b->height != u.h)) {
            /* scaled: the last refresh's changes as the buffer on the
             * screen has them, then this one's scaled */
            lv_area_t o;
            area_out(&u.prev_dirty, b, &o);
            copy_rows(b, f, &o);
            copy_out(b, &u.dirty);
        } else {
            copy_out(b, &all);
        }
        if (vo_ui_show(back) == 0) {
            u.front = back;
            u.prev_dirty = u.dirty;
            u.have_prev = 1;
            u.have_dirty = 0;
        }
        /* Not shown: this refresh's changes stay pending, as once the next
         * one shows them, the other buffer lacks them too. */
    }
    lv_display_flush_ready(disp);
}

lv_display_t *hal_ui_create(unsigned w, unsigned h)
{
    for (int i = 0; i < 2; ++i) {
        vo_ui_buf_t *b = vo_ui_buf(i);
        if (!b || !b->map || ((b->width != w || b->height != h) && b->bpp != 2)) return NULL;
    }
    u.w = w;
    u.h = h;
    u.front = 0;
    u.gen = vo_ui_buf(0)->gen;
    u.shadow = calloc((size_t)w * h, 4);                    /* transparent */
    lv_display_t *disp = u.shadow ? lv_display_create((int32_t)w, (int32_t)h) : NULL;
    if (!disp) {
        free(u.shadow);
        u.shadow = NULL;
        return NULL;
    }
    lv_display_set_color_format(disp, LV_COLOR_FORMAT_ARGB8888);
    if (!hp.up && vo_ui_buf(0)->bpp == 2) hp.up = pthread_create(&hp.th, NULL, helper, NULL) == 0;
    size_t sz = (size_t)w * DRAW_LINES * 4;
    void *b1 = malloc(sz), *b2 = malloc(sz);
    if (!b1 || !b2) {
        free(b1);
        free(b2);
        lv_display_delete(disp);
        free(u.shadow);
        u.shadow = NULL;
        return NULL;
    }
    lv_display_set_buffers(disp, b1, b2, (uint32_t)sz, LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(disp, flush_cb);
    return disp;
}

void hal_ui_hole(lv_color_t *color, lv_opa_t *opa)
{
    *color = lv_color_black();
    *opa = LV_OPA_TRANSP;
}

/* The pointer on the VO's cursor plane (vo_out.c). */
int  hal_ui_cursor_create(const uint32_t *argb, int w, int h) { return vo_cursor_create(argb, w, h); }
void hal_ui_cursor_move(int x, int y) { vo_cursor_move(x, y); }
void hal_ui_cursor_show(int on) { vo_cursor_show(on); }
void hal_ui_cursor_delete(void) { vo_cursor_delete(); }
