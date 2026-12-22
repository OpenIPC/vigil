/* SPDX-License-Identifier: GPL-3.0-or-later */
/* mosaic.c — tiles and the compositor of the KMS platforms (see mosaic.h).
 *
 *   decoder thread:  mosaic_put -> newest picture into the channel's slot
 *                    (an older one is released)
 *   compositor:      woken by a new picture or a moved tile, at most hz
 *                    times a second: the platform's engine scales each new
 *                    picture into its tile of the back NV12 mosaic (at the
 *                    display aspect ratio hal_display_set_aspect gave,
 *                    black bars, aspect_fit; stretched; or the middle of
 *                    the frame over the whole tile, aspect_crop; under a
 *                    digital zoom a part of that, aspect_zoom), then flips
 *                    the mosaic onto the video plane
 *
 * Headless check: SIGUSR1 makes the next round also capture the output
 * (the platform's ops->shot, or the KMS writeback) into $VIGIL_SNAPSHOT
 * (default /tmp/vigil-snapshot.argb).
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "aspect.h"
#include "catch_up.h"
#include "hal.h"
#include "hal_display.h"
#include "kms.h"
#include "mosaic.h"
#include "vg_thread.h"

#define MAX_CH 36                        /* = CHANNEL_MAX */

typedef struct {
    pthread_mutex_t  lock;
    void            *frame;             /* newest decoded picture, or NULL */
    int              fresh;             /* mosaic buffers it is not in yet */
    catch_up_t       cu;                /* mosaic_catch_up */
    void            *aside;             /* ... the newest picture meanwhile, or NULL */
    vg_rect_t        tile;              /* screen rectangle */
    int              tile_set;
    int              clear;             /* mosaic buffers whose tile needs repainting */
    unsigned         last_w, last_h;
    int              asp_set;           /* hal_display_set_aspect said: */
    vg_ratio_t       asp;               /* the picture's shape; 0:0 the frame's own */
    vg_aspect_t      how;               /* ... and how it fills the tile */
    vg_rect_t        zoom;              /* hal_display_set_zoom's; w == 0: none */
} chan_t;

static const mosaic_ops_t *g_ops;
static int             g_nch;
static chan_t          g_ch[MAX_CH];
static pthread_t       g_comp;
static int             g_comp_up;
static int             g_stop;
static long            g_period_ns;
static vg_mode_t       g_mode;          /* the screen's size; the connector's mode is KMS's */
static volatile sig_atomic_t g_shot;
/* Tiles moved (another layout, a channel full screen): both mosaic buffers
 * are cleared and every shown channel is composed again, or a part no tile
 * covers any more would keep its old picture. */
static int             g_repaint;

/* A round's composition and flip against a reader of the mosaic on screen
 * (hal_display_grab, hal_display_still): the front buffer stays the front
 * one, and is not composed into, while it is read. */
static pthread_mutex_t g_flock = PTHREAD_MUTEX_INITIALIZER;

/* The compositor's wake-up: set with the lock held, under the condition. */
static pthread_mutex_t g_wlock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_wcond;
static int             g_wake;

static void on_usr1(int s) { (void)s; g_shot = 1; }

static void wake(void)
{
    pthread_mutex_lock(&g_wlock);
    g_wake = 1;
    pthread_cond_signal(&g_wcond);
    pthread_mutex_unlock(&g_wlock);
}

static chan_t *chan(int ch) { return ch >= 0 && ch < g_nch ? &g_ch[ch] : NULL; }

/* ---- compositor ---------------------------------------------------------- */

typedef struct {
    int buf, begun, failed;
} round_t;

static int round_begin(round_t *r)
{
    if (!r->begun) {
        r->begun = 1;
        if (g_ops->begin && g_ops->begin(r->buf) < 0) r->failed = 1;
    }
    return r->failed ? -1 : 0;
}

/* Where a w x h picture of channel c goes in the mosaic (d) and which
 * part of it (s): the aspect, the fill's crop and the zoom. Under c->lock. */
static void place(const chan_t *c, unsigned w, unsigned h, vg_rect_t *s, vg_rect_t *d)
{
    /* even for NV12; before the core says, the picture's own shape, fitted */
    vg_ratio_t a = c->asp_set && c->asp.w ? c->asp : (vg_ratio_t){ w, h };
    vg_aspect_t how = c->asp_set ? c->how : VG_ASPECT_FIT;
    *d = aspect_fit(&c->tile, how == VG_ASPECT_FIT ? a : (vg_ratio_t){ 0, 0 }, 2);
    *s = (vg_rect_t){ 0, 0, (int)w, (int)h };
    if (how == VG_ASPECT_FILL) *s = aspect_crop(w, h, a, (unsigned)d->w, (unsigned)d->h, 2);
    vg_rect_t zd, zs;
    if (aspect_zoom(&c->tile, d, s, &c->zoom, 2, &zd, &zs)) {
        *d = zd;
        *s = zs;
    }
}

static void compose_one(chan_t *c, round_t *r)
{
    void *f = c->frame;
    unsigned w = 0, h = 0;
    g_ops->frame_size(f, &w, &h);
    if (!w || !h) return;
    if (w != c->last_w || h != c->last_h) {         /* new aspect: repaint bars */
        c->last_w = w;
        c->last_h = h;
        c->clear = 2;                               /* both mosaic buffers */
    }
    if (round_begin(r) < 0) return;
    if (g_ops->whole) c->clear = 0;                 /* the engine paints the bars */
    if (c->clear) {
        g_ops->clear(r->buf, &c->tile);
        --c->clear;
    }
    vg_rect_t s, d;
    place(c, w, h, &s, &d);
    g_ops->compose(f, &s, &d, r->buf);
}

/* The whole mosaic, where anything changed: every shown picture. A round
 * rewrites all of the back buffer from the pictures held now, so one round
 * a change is enough: the other buffer gets all of it at its next round. */
static int compose_whole(round_t *r, int *more)
{
    (void)more;
    int changed = __atomic_load_n(&g_repaint, __ATOMIC_ACQUIRE) != 0;
    if (changed) __atomic_store_n(&g_repaint, 0, __ATOMIC_RELEASE);
    for (int i = 0; i < g_nch && !changed; ++i) {
        pthread_mutex_lock(&g_ch[i].lock);
        changed = g_ch[i].tile_set && ((g_ch[i].frame && g_ch[i].fresh) || g_ch[i].clear);
        pthread_mutex_unlock(&g_ch[i].lock);
    }
    if (!changed || round_begin(r) < 0) return 0;
    for (int i = 0; i < g_nch; ++i) {
        chan_t *c = &g_ch[i];
        pthread_mutex_lock(&c->lock);
        if (c->tile_set && c->frame)
            compose_one(c, r);
        /* A dropped channel's tile is black in this round already: its
         * clear count would otherwise ask for a round forever. */
        c->fresh = 0;
        c->clear = 0;
        pthread_mutex_unlock(&c->lock);
    }
    return 1;
}

/* One round into the back mosaic. Returns 1 when it changed (flip it),
 * and sets *more when a buffer still lacks something (another round). */
static int compose_round(round_t *r, int *more)
{
    if (g_ops->whole) return compose_whole(r, more);
    int did = 0;
    int repaint = __atomic_load_n(&g_repaint, __ATOMIC_ACQUIRE);
    if (repaint) {
        __atomic_compare_exchange_n(&g_repaint, &repaint, repaint - 1, 0, __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE);
        if (round_begin(r) == 0) {
            vg_rect_t all = { 0, 0, (int)g_mode.w, (int)g_mode.h };
            g_ops->clear(r->buf, &all);
            did = 1;
        }
        if (repaint > 1) *more = 1;
    }
    for (int i = 0; i < g_nch; ++i) {
        chan_t *c = &g_ch[i];
        pthread_mutex_lock(&c->lock);
        if (repaint && c->tile_set && c->frame && !c->fresh) c->fresh = 1;
        /* Both mosaic buffers must get each new picture, so a frame is
         * composed twice (once per buffer) before it is stale. */
        if (c->tile_set && c->frame && c->fresh) {
            compose_one(c, r);
            --c->fresh;
            did = 1;
        } else if (c->tile_set && c->clear) {
            if (round_begin(r) == 0) g_ops->clear(r->buf, &c->tile);
            --c->clear;
            did = 1;
        }
        if (c->tile_set && ((c->frame && c->fresh) || c->clear)) *more = 1;
        pthread_mutex_unlock(&c->lock);
    }
    return did;
}

/* A round the engine did not finish (begin or end failed): what it took
 * is given back, every shown picture and both buffers' bars again, so the
 * next round redoes it rather than leaving the buffer behind. */
static void round_failed(void)
{
    for (int i = 0; i < g_nch; ++i) {
        chan_t *c = &g_ch[i];
        pthread_mutex_lock(&c->lock);
        if (c->tile_set && c->frame) c->fresh = 2;
        if (c->tile_set) c->clear = 2;
        pthread_mutex_unlock(&c->lock);
    }
    __atomic_store_n(&g_repaint, 2, __ATOMIC_RELEASE);
}

static void *compositor(void *arg)
{
    vg_thread_name("compositor");
    (void)arg;
    const char *shot_env = getenv("VIGIL_SNAPSHOT");
    const char *shot = shot_env ? shot_env : "/tmp/vigil-snapshot.argb";
    int flip_errs = 0, unflipped = 0;
    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);
    for (;;) {
        pthread_mutex_lock(&g_wlock);
        while (!g_stop && !g_wake && !g_shot) {
            /* A signal handler cannot wake the condition: look at the
             * snapshot request every half second. */
            struct timespec t;
            clock_gettime(CLOCK_REALTIME, &t);
            t.tv_nsec += 500000000L;
            if (t.tv_nsec >= 1000000000L) { t.tv_nsec -= 1000000000L; ++t.tv_sec; }
            pthread_cond_timedwait(&g_wcond, &g_wlock, &t);
        }
        int stop = g_stop;
        g_wake = 0;
        pthread_mutex_unlock(&g_wlock);
        if (stop) break;

        /* At most hz rounds a second: pictures that came meanwhile wait in
         * their slots (only the newest of each is composed). */
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
        clock_gettime(CLOCK_MONOTONIC, &next);
        next.tv_nsec += g_period_ns;
        while (next.tv_nsec >= 1000000000L) { next.tv_nsec -= 1000000000L; ++next.tv_sec; }

        pthread_mutex_lock(&g_flock);
        round_t r = { .buf = kms_back() };
        int more = 0;
        int did = compose_round(&r, &more);
        int ok = !r.failed;
        if (r.begun && ok && g_ops->end) ok = g_ops->end(r.buf) == 0;
        if (!ok) {
            round_failed();
            more = 1;
        }
        /* The back buffer composed in a round whose flip failed is still
         * the one to show: flip it again, whatever this round added. */
        did |= unflipped;
        if (g_shot) {
            g_shot = 0;
            if (g_ops->shot) {
                /* nothing composed: the picture on screen is the front one */
                if (ok) g_ops->shot(r.begun || did ? r.buf : !r.buf, shot);
            } else {
                kms_request_shot(shot);
                did = 1;                            /* the capture rides on a flip */
            }
        }
        if (did && ok) {
            if (kms_flip() == 0) {
                unflipped = 0;
            } else {
                /* Again next round, at the compositor's rate: say so at
                 * most every 10 s. */
                unflipped = 1;
                more = 1;
                if (++flip_errs == 1 || flip_errs % (int)(1000000000L / g_period_ns * 10) == 0)
                    fprintf(stderr, "%s: display flip failed (%d so far)\n", hal_caps()->name, flip_errs);
            }
        }
        pthread_mutex_unlock(&g_flock);
        if (more) wake();
    }
    return NULL;
}

/* ---- start, stop ----------------------------------------------------------- */

int mosaic_start(const mosaic_ops_t *ops, int max_ch, unsigned w, unsigned h, unsigned hz)
{
    if (!ops || max_ch < 1 || max_ch > MAX_CH || !hz) return -1;
    g_ops = ops;
    g_nch = max_ch;
    for (int i = 0; i < MAX_CH; ++i) {
        memset(&g_ch[i], 0, sizeof g_ch[i]);
        pthread_mutex_init(&g_ch[i].lock, NULL);
    }
    g_mode = (vg_mode_t){ w, h, 60 };
    g_period_ns = 1000000000L / (long)hz;
    pthread_cond_init(&g_wcond, NULL);
    signal(SIGUSR1, on_usr1);
    g_stop = 0;
    g_wake = 1;                                     /* the first round paints the mosaics */
    __atomic_store_n(&g_repaint, 2, __ATOMIC_RELEASE);
    if (pthread_create(&g_comp, NULL, compositor, NULL) != 0) return -1;
    g_comp_up = 1;
    return 0;
}

void mosaic_stop(void)
{
    if (g_comp_up) {
        pthread_mutex_lock(&g_wlock);
        g_stop = 1;
        pthread_cond_signal(&g_wcond);
        pthread_mutex_unlock(&g_wlock);
        pthread_join(g_comp, NULL);
        g_comp_up = 0;
    }
    for (int i = 0; i < g_nch; ++i) mosaic_drop(i);
}

/* ---- pictures --------------------------------------------------------------- */

static long long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

/* Under c->lock: caught up, the picture kept aside is the channel's from
 * here. 1 when it is to be composed; the one it replaces in *old. */
static int caught_up(chan_t *c, void **old)
{
    if (!catch_up_done(&c->cu, now_ms())) return 0;
    if (!c->aside) return 0;
    *old = c->frame;
    c->frame = c->aside;
    c->aside = NULL;
    c->fresh = 2;
    return c->tile_set;
}

void mosaic_put(int ch, void *frame)
{
    chan_t *c = chan(ch);
    if (!c) {
        if (frame && g_ops) g_ops->release(frame);
        return;
    }
    pthread_mutex_lock(&c->lock);
    if (c->cu.on) {
        void *aside = c->aside, *was = NULL;
        c->aside = frame;
        catch_up_got(&c->cu, now_ms());
        int show = caught_up(c, &was);
        pthread_mutex_unlock(&c->lock);
        if (aside) g_ops->release(aside);
        if (was) g_ops->release(was);
        if (show) wake();
        return;
    }
    void *old = c->frame;
    c->frame = frame;
    c->fresh = 2;
    int shown = c->tile_set;
    pthread_mutex_unlock(&c->lock);
    if (old) g_ops->release(old);
    if (shown) wake();
}

void mosaic_drop(int ch)
{
    chan_t *c = chan(ch);
    if (!c) return;
    pthread_mutex_lock(&c->lock);
    void *old = c->frame, *aside = c->aside;
    c->frame = c->aside = NULL;
    c->cu.on = 0;
    c->fresh = 0;
    c->clear = 2;                                   /* both mosaic buffers */
    pthread_mutex_unlock(&c->lock);
    if (old) g_ops->release(old);
    if (aside) g_ops->release(aside);
    wake();
}

void mosaic_catch_up(int ch, int on)
{
    chan_t *c = chan(ch);
    if (!c) return;
    void *old = NULL;
    pthread_mutex_lock(&c->lock);
    if (on) catch_up_begin(&c->cu, now_ms());
    else catch_up_end(&c->cu);
    int show = caught_up(c, &old);
    pthread_mutex_unlock(&c->lock);
    if (old) g_ops->release(old);
    if (show) wake();
}

void mosaic_sent(int ch)
{
    chan_t *c = chan(ch);
    if (!c) return;
    pthread_mutex_lock(&c->lock);
    catch_up_sent(&c->cu);
    pthread_mutex_unlock(&c->lock);
}

/* ---- hal_display.h: tiles ------------------------------------------------------ */

int hal_display_set_tile(int ch, const vg_rect_t *r)
{
    chan_t *c = chan(ch);
    if (!c) return -1;
    pthread_mutex_lock(&c->lock);
    c->tile = *r;
    c->tile.x &= ~1;
    c->tile.y &= ~1;
    c->tile.w &= ~1;
    c->tile.h &= ~1;
    c->tile_set = 1;
    c->clear = 2;
    pthread_mutex_unlock(&c->lock);
    __atomic_store_n(&g_repaint, 2, __ATOMIC_RELEASE);
    wake();
    return 0;
}

void hal_display_set_aspect(int ch, unsigned w, unsigned h, vg_aspect_t how)
{
    chan_t *c = chan(ch);
    if (!c) return;
    pthread_mutex_lock(&c->lock);
    c->asp_set = 1;
    c->asp = w && h ? (vg_ratio_t){ w, h } : (vg_ratio_t){ 0, 0 };
    c->how = how;
    c->clear = 2;                       /* other bars: both mosaic buffers */
    pthread_mutex_unlock(&c->lock);
    __atomic_store_n(&g_repaint, 2, __ATOMIC_RELEASE);
    wake();
}

/* Pictures change shape at once here; settling only while a stream catches
 * up. Looked at from here too: a camera that stops just then sends no more
 * pictures to end it. */
int hal_display_settling(int ch)
{
    chan_t *c = chan(ch);
    if (!c) return 0;
    void *old = NULL;
    pthread_mutex_lock(&c->lock);
    int show = caught_up(c, &old), on = c->cu.on != 0;
    pthread_mutex_unlock(&c->lock);
    if (old) g_ops->release(old);
    if (show) wake();
    return on;
}

void hal_display_set_zoom(int ch, const vg_rect_t *z)
{
    chan_t *c = chan(ch);
    if (!c) return;
    pthread_mutex_lock(&c->lock);
    c->zoom = aspect_zoomed(z) ? *z : (vg_rect_t){ 0, 0, 0, 0 };
    c->clear = 2;                       /* the window may leave bars: both mosaic buffers */
    pthread_mutex_unlock(&c->lock);
    __atomic_store_n(&g_repaint, 2, __ATOMIC_RELEASE);
    wake();
}

void hal_display_clear_tile(int ch)
{
    chan_t *c = chan(ch);
    if (!c) return;
    pthread_mutex_lock(&c->lock);
    c->tile_set = 0;                    /* not composed until placed again */
    c->clear = 0;
    pthread_mutex_unlock(&c->lock);
    __atomic_store_n(&g_repaint, 2, __ATOMIC_RELEASE);
    wake();
}

/* ---- hal_display.h: the output mode, the one hal_init started ------------------ */

int hal_display_modes(vg_mode_t *out, int max)
{
    if (max < 1 || !g_mode.w) return 0;
    *out = g_mode;
    return 1;
}

void hal_display_mode(vg_mode_t *cur) { *cur = g_mode; }

int hal_display_set_mode(const vg_mode_t *m)
{
    return m->w == g_mode.w && m->h == g_mode.h && m->hz == g_mode.hz ? 0 : -1;
}

/* The output keeps the screen's mode: the monitor's own is not asked. */
int hal_display_preferred(vg_mode_t *m) { (void)m; return -1; }

/* ---- hal_display.h: the video layer read back (the zero channel, snapshots) ----
 *
 * The mosaic on screen is the video layer as it is shown: the front
 * buffer, read by the CPU (the platform's read, or the dumb buffer's
 * mapping) under g_flock, so no round composes into it or flips meanwhile.
 * Nothing is kept aside: hal_display_grab_keep has nothing to do. */

static int front_read(const vg_rect_t *r, sp420_t *v, void **priv, int *buf)
{
    *priv = NULL;
    *buf = !kms_back();
    if (g_ops && g_ops->read) return g_ops->read(*buf, r, v, priv);
    kms_buf_t *b = kms_mosaic_buf(*buf);
    if (!b || !b->map || r->x < 0 || r->y < 0 || r->w < 2 || r->h < 2 || (uint32_t)(r->x + r->w) > b->width ||
        (uint32_t)(r->y + r->h) > b->height)
        return -1;
    const uint8_t *y = b->map + (size_t)r->y * b->pitch + r->x;
    const uint8_t *c = b->map + (size_t)b->pitch * b->height + (size_t)(r->y / 2) * b->pitch + r->x;
    *v = (sp420_t){ y, c, (unsigned)r->w, (unsigned)r->h, b->pitch, b->pitch, 0 };
    return 0;
}

static void front_done(int buf, void *priv)
{
    if (g_ops && g_ops->read && g_ops->read_done) g_ops->read_done(buf, priv);
}

void hal_display_grab_keep(int on) { (void)on; }

int hal_display_grab(const hal_pic_t *pic)
{
    if (!g_comp_up || !pic || pic->w < 2 || pic->h < 2 || g_mode.w < 2 || g_mode.h < 2) return -1;
    pthread_mutex_lock(&g_flock);
    sp420_t v;
    void *priv;
    int buf, rc = -1;
    vg_rect_t all = { 0, 0, (int)(g_mode.w & ~1u), (int)(g_mode.h & ~1u) };
    if (front_read(&all, &v, &priv, &buf) == 0) {
        unsigned char *row = malloc(v.ys > v.cs ? v.ys : v.cs);
        if (row) {
            vg_rect_t to = { 0, 0, (int)(pic->w & ~1u), (int)(pic->h & ~1u) };
            sp420_draw(pic, &to, &v, row);
            free(row);
            rc = 0;
        }
        front_done(buf, priv);
    }
    pthread_mutex_unlock(&g_flock);
    return rc;
}

int hal_display_still(int ch, hal_pic_t *pic, int timeout_ms)
{
    (void)timeout_ms;                   /* the picture on screen now: nothing to wait for */
    chan_t *c = chan(ch);
    if (!c || !g_comp_up) return -1;
    /* where the tile's picture is in the mosaic, as compose_one puts it */
    pthread_mutex_lock(&c->lock);
    int have = c->tile_set && c->frame && c->last_w && c->last_h;
    vg_rect_t s, d = { 0, 0, 0, 0 };
    if (have) place(c, c->last_w, c->last_h, &s, &d);
    pthread_mutex_unlock(&c->lock);
    /* within the mosaic, even */
    int x0 = d.x < 0 ? 0 : d.x & ~1, y0 = d.y < 0 ? 0 : d.y & ~1;
    int x1 = d.x + d.w, y1 = d.y + d.h;
    if (x1 > (int)g_mode.w) x1 = (int)g_mode.w;
    if (y1 > (int)g_mode.h) y1 = (int)g_mode.h;
    d = (vg_rect_t){ x0, y0, (x1 - x0) & ~1, (y1 - y0) & ~1 };
    if (!have || d.w < 2 || d.h < 2) return -1;
    pthread_mutex_lock(&g_flock);
    sp420_t v;
    void *priv;
    int buf, rc = -1;
    if (front_read(&d, &v, &priv, &buf) == 0) {
        rc = sp420_copy(&v, NULL, pic);
        front_done(buf, priv);
    }
    pthread_mutex_unlock(&g_flock);
    return rc;
}
