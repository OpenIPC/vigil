/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hal_a1.c — Ingenic A1 NVR SoCs, on OpenIPC's kernel and openingenic's
 * media library (lib/a1): a VC8000D decoder per channel, the scaler, and a
 * hardware window of the display per tile.
 *
 *   channel thread:  hal_dec_send -> decode -> the newest picture scaled to
 *                    its tile's size on the output (or as it is, where it
 *                    already has it)
 *   presenter:       every channel's newest picture, the UI and the pointer
 *                    in one commit a vertical blank (vde_out.c); a tile that
 *                    moved has its last picture scaled again here
 *
 * The windows are read in place, so a tile costs one pass of the scaler
 * and no composition. Windows cannot overlap: while the UI moves the tiles
 * one by one, the one placed last hides those it covers. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "a1media.h"
#include "alsa_out.h"
#include "aspect.h"
#include "catch_up.h"
#include "hal.h"
#include "hal_analog.h"
#include "hal_audio.h"
#include "hal_capture.h"
#include "hal_decoder.h"
#include "hal_display.h"
#include "hal_ui_a1.h"
#include "hal_zero.h"
#include "sp420.h"
#include "vde_out.h"
#include "vg_thread.h"
#include "vg_wait.h"

#define MAX_CH        VDE_WINDOWS
#define DEC_FRAMES    2             /* a decoder's pictures: the newest and the one being made */
#define SCALED_FRAMES 3             /* on screen, going there, being made */
#define RETRY_MIN_MS  5
#define RETRY_MAX_MS  160
#define SCALE_MIN     16            /* the scaler's smallest side */
#define NO_MEM_MAX    10            /* pictures in a row without memory: a decoder just closed gives its own back in less */
#define BAD_MAX_MS    2000          /* damaged pictures kept off the screen at most this long */

/* The Mode (hal_mode.h): an NVR of as many channels as the display has
 * windows; which of them fit is the memory table's (g_mem). */
static const hal_mode_budget_t g_mode_budget = { .ip_max = MAX_CH, .channels_max = MAX_CH };

static hal_caps_t g_caps = {        /* .audio_out: hal_init, alsa_out_init's */
    .name = "a1", .mode = &g_mode_budget, .display = 1, .decoder = 1,
    .dec_max_w = 4096, .dec_max_h = 2304,
    .max_channels = MAX_CH,
    .dec_shown_only = 1,
    .dec_still = 1,
    .video_grab = 1,
    .zoom = 1,
};

typedef struct {
    pthread_mutex_t  dlock;         /* the decoder: its channel's thread, and whoever closes it */
    struct a1_dec   *dec;
    unsigned         need_kb;       /* what it was counted at (g_dec_kb) */
    int              no_mem;        /* pictures in a row lost to it */

    pthread_mutex_t  lock;          /* what follows */
    struct a1_frame *frame;         /* the newest picture */
    struct a1_frame *aside;         /* ... while catching up */
    catch_up_t       cu;
    unsigned long long good_ms;     /* the last one shown undamaged */
    int              tile_set, asp_set;
    vg_rect_t        tile;          /* screen pixels */
    vg_ratio_t       asp;
    vg_aspect_t      how;
    vg_rect_t        zoom;
    unsigned         seq;           /* when the tile was placed: the later one wins an overlap */
    struct a1_scaler *scaler;
    unsigned         sc_w, sc_h;
    int              sc_err;        /* it could not be opened: said once */
    vde_win_t        out;           /* `frame` as it goes on screen; .f NULL: nothing to show */
    unsigned         out_gen;       /* the output's size (vde_size) it is for */
    int              stale;         /* `out` is not `frame` where the tile is now */
} chan_t;

static chan_t          g_ch[MAX_CH];
static unsigned        g_sw, g_sh;                  /* the screen (hal_init) */
static int             g_up, g_stop, g_wake;
static unsigned        g_seq;
static pthread_t       g_thr;
static pthread_mutex_t g_wlock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_wcond = PTHREAD_COND_INITIALIZER;

const hal_caps_t *hal_caps(void) { return &g_caps; }

static void wake(void)
{
    pthread_mutex_lock(&g_wlock);
    g_wake = 1;
    pthread_cond_signal(&g_wcond);
    pthread_mutex_unlock(&g_wlock);
}

static chan_t *chan(int ch) { return ch >= 0 && ch < MAX_CH ? &g_ch[ch] : NULL; }

/* ---- the video memory --------------------------------------------------------------- */

/* The kernel's contiguous memory (CMA) has everything: the console, the
 * UI's buffers, the tiles' scaled pictures and the decoders. A decoder's
 * share by lib/a1's own sizing (vc8000d.c's surfaces, frame.c's frames):
 * for each reference and the picture being decoded a surface of 1.5 bytes
 * a pixel and 80 a macroblock of motion vectors (H.264's; H.265's are
 * smaller); DEC_FRAMES NV12 pictures out, and those a stream with B-frames
 * waits with; a stream buffer in steps of 256 KiB. The decoder waits while
 * all are held, a tile's unscaled one until the vertical blank.
 * CmaFree cannot be asked: the kernel lends the memory to the page cache
 * and takes it back when it is needed. So the decoders are counted. */
static hal_mem_budget_t g_mem = {
    .dec = { .align = 64, .pics = 3, .pic_num = 58, .pic_den = 32, .bs_kb = 516, .outs = DEC_FRAMES },
    .dec_refs = 2,
    .main_decoders = 1, .shown_only = 1, .side_subs = 4, .rate_shown_only = 1,
    .max_w = 4096, .max_h = 2304,
    .def_w = 1920, .def_h = 1080,
};
static pthread_once_t  g_mem_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t g_mem_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned        g_dec_kb;                    /* the open decoders' */

static void mem_once(void)
{
    char line[128];
    unsigned long kb;
    FILE *f = fopen("/proc/meminfo", "r");
    while (f && fgets(line, sizeof line, f))
        if (sscanf(line, "CmaTotal: %lu kB", &kb) == 1) g_mem.video_kb = (unsigned)kb;
    if (f) fclose(f);
    /* at the largest mode, whichever runs: the UI's buffers are always of
     * that size, and the tiles' must fit when it is chosen */
    const unsigned w = 1920, h = 1080;
    g_mem.base_kb = 1920 * 1080 * 4 / 1024;                                     /* the console's */
    g_mem.gui_kb = 2 * w * h * 4 / 1024 + 16;                                   /* the UI's and the pointer */
    g_mem.plane_kb = SCALED_FRAMES * (w * h * 3 / 2) / 1024;                    /* the tiles on the output */
}

const hal_mem_budget_t *hal_mem_budget(void)
{
    pthread_once(&g_mem_once, mem_once);
    return g_mem.video_kb ? &g_mem : NULL;
}

static unsigned long long al64(unsigned v) { return (v + 63) & ~63u; }

static unsigned dec_need_kb(const vg_stream_info_t *si)
{
    unsigned refs = si->refs < 1 ? 1 : si->refs > 16 ? 16 : si->refs;
    unsigned long long p = al64(si->width) * al64(si->height);
    return (unsigned)(((refs + 1) * (p * 58 / 32) + (DEC_FRAMES + si->reorder) * (p * 3 / 2)) / 1024) + 516;
}

/* `kb` for a decoder, where the others leave it. */
static int mem_take(unsigned kb)
{
    const hal_mem_budget_t *b = hal_mem_budget();
    pthread_mutex_lock(&g_mem_lock);
    unsigned fixed = b ? b->base_kb + b->gui_kb + b->plane_kb : 0;
    int ok = !b || fixed + g_dec_kb + kb <= b->video_kb;
    if (ok) g_dec_kb += kb;
    pthread_mutex_unlock(&g_mem_lock);
    return ok ? 0 : -1;
}

static void mem_give(unsigned kb)
{
    pthread_mutex_lock(&g_mem_lock);
    g_dec_kb -= kb;
    pthread_mutex_unlock(&g_mem_lock);
}

/* ---- a tile's picture ----------------------------------------------------------------- */

/* Under c->lock: c->out from c->frame, where the tile is. Leaves c->stale
 * set when it has to be tried again (no scaler to be had, or every scaled
 * picture is on its way to the screen): the presenter does, as a paused
 * playback has no next picture to do it. */
static void place(chan_t *c)
{
    unsigned ow, oh, gen = vde_size(&ow, &oh);
    a1_frame_put(c->out.f);
    c->out = (vde_win_t){ 0 };
    c->out_gen = gen;
    c->stale = 0;
    if (!c->frame || !c->tile_set) return;

    const struct a1_frame *f = c->frame;
    vg_rect_t t = aspect_map(&c->tile, g_sw, g_sh, ow, oh, 2), d, s;
    aspect_place(&t, f->width & ~1u, f->height & ~1u, c->asp_set ? c->asp : (vg_ratio_t){ 0, 0 },
                 c->asp_set ? c->how : VG_ASPECT_FIT, &c->zoom, 2, &d, &s);
    if (d.x < 0 || d.y < 0 || d.x + d.w > (int)ow || d.y + d.h > (int)oh || d.w < SCALE_MIN || d.h < SCALE_MIN) return;
    if (s.w < SCALE_MIN || s.h < SCALE_MIN) return;
    vg_rect_t src = { (int)f->x + s.x, (int)f->y + s.y, s.w, s.h };
    if (s.w == d.w && s.h == d.h && !(src.x & 7) && !(src.y & 1)) {
        c->out = (vde_win_t){ a1_frame_ref(c->frame), src, d.x, d.y };
        return;
    }
    if (!c->scaler || c->sc_w != (unsigned)d.w || c->sc_h != (unsigned)d.h) {
        a1_scaler_close(c->scaler);
        c->scaler = NULL;
        int rc = a1_scaler_open(&c->scaler, A1_NV12, (uint32_t)d.w, (uint32_t)d.h, SCALED_FRAMES);
        if (rc) {
            if (!c->sc_err) fprintf(stderr, "a1: channel %d: no scaler: %s\n", (int)(c - g_ch) + 1, strerror(-rc));
            c->sc_err = 1;
            c->scaler = NULL;
            c->stale = 1;
            return;
        }
        c->sc_err = 0;
        c->sc_w = (unsigned)d.w;
        c->sc_h = (unsigned)d.h;
    }
    struct a1_frame part = *f, *o = NULL;           /* the same memory, the part shown */
    part.x = (uint32_t)src.x;
    part.y = (uint32_t)src.y;
    part.width = (uint32_t)src.w;
    part.height = (uint32_t)src.h;
    int rc = a1_scaler_run(c->scaler, &part, &o);
    if (rc) {
        c->stale = 1;
        return;
    }
    c->out = (vde_win_t){ o, { (int)o->x, (int)o->y, d.w, d.h }, d.x, d.y };
}

/* Under c->lock: `f` (a reference given) is the channel's picture now. */
static void take(chan_t *c, struct a1_frame *f)
{
    a1_frame_put(c->frame);
    c->frame = f;
    /* what is on its way stays until the new one is made: place() lets go
     * of it only when this one can be scaled */
    vde_win_t was = c->out;
    unsigned gen = c->out_gen;
    if (was.f) a1_frame_ref(was.f);
    int moved = c->stale;
    place(c);
    if (c->stale && was.f && !moved) {
        c->out = was;
        c->out_gen = gen;
    } else {
        a1_frame_put(was.f);
    }
}

/* Under c->lock: caught up, the picture kept aside is the channel's. */
static int caught_up(chan_t *c)
{
    if (!catch_up_done(&c->cu, (long long)vg_mono_ms()) || !c->aside) return 0;
    struct a1_frame *f = c->aside;
    c->aside = NULL;
    take(c, f);
    return c->tile_set;
}

static void drop(chan_t *c)
{
    pthread_mutex_lock(&c->lock);
    a1_frame_put(c->frame);
    a1_frame_put(c->aside);
    a1_frame_put(c->out.f);
    c->frame = c->aside = NULL;
    c->out = (vde_win_t){ 0 };
    c->cu.on = 0;
    c->stale = 0;
    c->good_ms = 0;
    a1_scaler_close(c->scaler);
    c->scaler = NULL;
    pthread_mutex_unlock(&c->lock);
    wake();
}

/* ---- the presenter ---------------------------------------------------------------------- */

static int overlap(const vde_win_t *a, const vde_win_t *b)
{
    return a->x < b->x + b->src.w && b->x < a->x + a->src.w && a->y < b->y + b->src.h && b->y < a->y + a->src.h;
}

static void *presenter(void *arg)
{
    (void)arg;
    vg_thread_name("presenter");
    unsigned errs = 0, retry_ms = 0;
    for (;;) {
        /* a tile left to be tried again is, a little later each time: out
         * of video memory it may stay so for long. Others do not wait. */
        unsigned long long until = vg_mono_ms() + retry_ms;
        pthread_mutex_lock(&g_wlock);
        while (!g_stop && !g_wake && !(retry_ms && vg_mono_ms() >= until)) {
            if (retry_ms) vg_cond_wait_until(&g_wcond, &g_wlock, until);
            else pthread_cond_wait(&g_wcond, &g_wlock);
        }
        g_wake = 0;
        int stop = g_stop;
        pthread_mutex_unlock(&g_wlock);
        if (stop) break;

        unsigned w, h, gen = vde_size(&w, &h);
        vde_win_t win[MAX_CH] = { 0 };
        unsigned seq[MAX_CH] = { 0 };
        int again = 0;
        for (int i = 0; i < MAX_CH; ++i) {
            chan_t *c = &g_ch[i];
            pthread_mutex_lock(&c->lock);
            if (c->frame && (c->stale || c->out_gen != gen)) {
                place(c);
                again |= c->stale;
            }
            if (c->out.f) {
                win[i] = c->out;
                a1_frame_ref(win[i].f);
                seq[i] = c->seq;
            }
            pthread_mutex_unlock(&c->lock);
        }
        for (int i = 0; i < MAX_CH; ++i)
            for (int k = 0; k < i && win[i].f; ++k) {
                if (!win[k].f || !overlap(&win[i], &win[k])) continue;
                int off = (int)(seq[i] - seq[k]) > 0 ? k : i;
                a1_frame_put(win[off].f);
                win[off].f = NULL;
            }
        int rc = vde_commit(win, gen);
        if (rc < 0) {
            if (errs++ % 100 == 0) fprintf(stderr, "a1: display: a commit failed (%u): %s\n", errs, strerror(errno));
            usleep(100000);
        }
        if (rc) again = 1;
        retry_ms = !again ? 0 : !retry_ms ? RETRY_MIN_MS : retry_ms < RETRY_MAX_MS ? retry_ms * 2 : retry_ms;
    }
    return NULL;
}

/* ---- platform ----------------------------------------------------------------------------- */

int hal_init(unsigned w, unsigned h, const vg_mode_t *out)
{
    g_sw = w;
    g_sh = h;
    for (int i = 0; i < MAX_CH; ++i) {
        memset(&g_ch[i], 0, sizeof g_ch[i]);
        pthread_mutex_init(&g_ch[i].lock, NULL);
        pthread_mutex_init(&g_ch[i].dlock, NULL);
    }
    vde_on_change(wake);
    if (vde_open(out) < 0) return -1;
    g_stop = 0;
    g_wake = 1;
    if (pthread_create(&g_thr, NULL, presenter, NULL) != 0) {
        vde_close();
        return -1;
    }
    g_up = 1;
    char conn[32];
    vde_connector(conn, sizeof conn);
    g_caps.audio_out = alsa_out_init("a1", conn, 0);
    return 0;
}

/* The planes go with the process (a DRM master's), whatever is done here. */
void hal_keep_screen(void) {}

void hal_shutdown(void)
{
    if (!g_up) return;
    for (int i = 0; i < MAX_CH; ++i) hal_dec_close(i);
    pthread_mutex_lock(&g_wlock);
    g_stop = 1;
    pthread_cond_signal(&g_wcond);
    pthread_mutex_unlock(&g_wlock);
    pthread_join(g_thr, NULL);
    vde_close();
    g_up = 0;
}

/* ---- decoder -------------------------------------------------------------------------------- */

static void dec_close(chan_t *c)
{
    if (!c->dec) return;
    a1_dec_close(c->dec);
    c->dec = NULL;
    mem_give(c->need_kb);
}

int hal_dec_open(int ch, vg_codec_t codec, const vg_stream_info_t *si)
{
    chan_t *c = chan(ch);
    if (!c || !g_up || (codec != VG_CODEC_H264 && codec != VG_CODEC_H265) || !si->width || !si->height) return -1;
    if (si->width > g_caps.dec_max_w || si->height > g_caps.dec_max_h) return -1;
    struct a1_dec_config cfg = {
        .codec = codec == VG_CODEC_H264 ? A1_H264 : A1_H265,
        /* without B-frames each picture is due as it comes, though an H.264
         * stream that does not say so would have the library hold some back */
        .flags = si->reorder ? 0 : A1_DEC_LOW_DELAY,
        .max_width = g_caps.dec_max_w, .max_height = g_caps.dec_max_h,
        .frames = DEC_FRAMES,
    };
    unsigned kb = dec_need_kb(si);
    int rc = -ENOMEM;
    pthread_mutex_lock(&c->dlock);
    dec_close(c);                                   /* its last picture stays up */
    if (mem_take(kb) == 0) {
        c->need_kb = kb;
        c->no_mem = 0;
        rc = a1_dec_open(&c->dec, &cfg);
        if (rc) {
            c->dec = NULL;
            mem_give(kb);
        }
    }
    pthread_mutex_unlock(&c->dlock);
    if (rc) {
        fprintf(stderr, "a1: decoder %d: %s %ux%u: %s (it takes %u MB)\n", ch + 1, vg_codec_name(codec), si->width,
                si->height, rc == -ENOMEM ? "not enough video memory" : strerror(-rc), (kb + 1023) / 1024);
        return -1;
    }
    fprintf(stderr, "a1: decoder %d: %s %ux%u, %u references, %u KB\n", ch + 1, vg_codec_name(codec), si->width,
            si->height, si->refs, kb);
    return 0;
}

/* With c->dlock held: the pictures that are out, the newest to the tile. */
static void drain(chan_t *c)
{
    struct a1_frame *f;
    while ((f = a1_dec_get_frame(c->dec))) {
        unsigned long long now = vg_mono_ms();
        pthread_mutex_lock(&c->lock);
        int bad = !!(f->flags & A1_FRAME_DAMAGED), show = 0;
        if (!bad || !c->good_ms) c->good_ms = now;
        /* something was lost: rather the last whole picture, until a
         * keyframe; not for long, some streams never have one */
        if (bad && now - c->good_ms < BAD_MAX_MS && c->frame) {
            catch_up_got(&c->cu, (long long)now);
            a1_frame_put(f);
            show = caught_up(c);
        } else if (c->cu.on) {
            a1_frame_put(c->aside);
            c->aside = f;
            catch_up_got(&c->cu, (long long)now);
            show = caught_up(c);
        } else {
            take(c, f);
            show = c->tile_set;
        }
        pthread_mutex_unlock(&c->lock);
        if (show) wake();
    }
}

int hal_dec_send(int ch, const vg_au_t *au)
{
    chan_t *c = chan(ch);
    if (!c) return -1;
    pthread_mutex_lock(&c->dlock);
    if (!c->dec) {
        pthread_mutex_unlock(&c->dlock);
        return -1;
    }
    int rc;
    for (int tries = 0;; ++tries) {                 /* <= ~100 ms */
        rc = a1_dec_decode(c->dec, au->data, au->len, (int64_t)au->pts_us);
        if (rc != -EAGAIN || tries >= 50) break;
        drain(c);
        pthread_mutex_lock(&c->lock);
        /* catching up: the one kept aside gives way to a newer */
        a1_frame_put(c->aside);
        c->aside = NULL;
        pthread_mutex_unlock(&c->lock);
        usleep(2000);
    }
    if (rc == 0) {
        pthread_mutex_lock(&c->lock);
        catch_up_sent(&c->cu);
        pthread_mutex_unlock(&c->lock);
    }
    drain(c);
    c->no_mem = rc == -ENOMEM ? c->no_mem + 1 : 0;
    int never = rc == -EOPNOTSUPP || c->no_mem >= NO_MEM_MAX;
    pthread_mutex_unlock(&c->dlock);
    if (never)
        fprintf(stderr, "a1: decoder %d: %s\n", ch + 1,
                rc == -ENOMEM ? "out of video memory" : "the hardware does not decode this stream");
    return never ? -2 : rc ? -1 : 0;
}

void hal_dec_catch_up(int ch, int on)
{
    chan_t *c = chan(ch);
    if (!c) return;
    pthread_mutex_lock(&c->lock);
    if (on) catch_up_begin(&c->cu, (long long)vg_mono_ms());
    else catch_up_end(&c->cu);
    int show = caught_up(c);
    pthread_mutex_unlock(&c->lock);
    if (show) wake();
}

void hal_dec_reset(int ch)
{
    chan_t *c = chan(ch);
    if (!c) return;
    pthread_mutex_lock(&c->dlock);
    if (c->dec) {
        struct a1_frame *f;
        a1_dec_flush(c->dec);
        while ((f = a1_dec_get_frame(c->dec))) a1_frame_put(f);
    }
    pthread_mutex_unlock(&c->dlock);
    drop(c);
}

void hal_dec_close(int ch)
{
    chan_t *c = chan(ch);
    if (!c || !g_up) return;
    pthread_mutex_lock(&c->dlock);
    dec_close(c);
    pthread_mutex_unlock(&c->dlock);
    drop(c);
}

void hal_dec_stats(hal_dec_stats_t *out)
{
    const hal_mem_budget_t *b = hal_mem_budget();
    *out = (hal_dec_stats_t){ 0, MAX_CH, -1, -1 };
    for (int i = 0; i < MAX_CH; ++i) out->open += __atomic_load_n(&g_ch[i].dec, __ATOMIC_RELAXED) != NULL;
    if (!b) return;
    pthread_mutex_lock(&g_mem_lock);
    long long left = (long long)b->video_kb - b->base_kb - b->gui_kb - b->plane_kb - g_dec_kb;
    pthread_mutex_unlock(&g_mem_lock);
    out->heap_total = (long long)b->video_kb * 1024;
    out->heap_free = left > 0 ? left * 1024 : 0;
}

/* ---- pictures read by the CPU ----------------------------------------------------------------- */

static pthread_mutex_t g_map_lock = PTHREAD_MUTEX_INITIALIZER;    /* a frame is mapped by one reader at a time */

/* Part `r` (its picture's pixels, even) of `f` for the CPU, until view_done. */
static int view(struct a1_frame *f, const vg_rect_t *r, sp420_t *v)
{
    uint8_t *p[2];
    pthread_mutex_lock(&g_map_lock);
    if (a1_frame_map(f, false, p)) {
        pthread_mutex_unlock(&g_map_lock);
        return -1;
    }
    *v = (sp420_t){ p[0] + (size_t)r->y * f->stride + r->x, p[1] + (size_t)(r->y / 2) * f->stride + r->x,
                    (unsigned)r->w, (unsigned)r->h, f->stride, f->stride, 0 };
    return 0;
}

static void view_done(struct a1_frame *f)
{
    a1_frame_unmap(f);
    pthread_mutex_unlock(&g_map_lock);
}

/* The tiles' pictures are all held anyway: nothing more to keep. */
void hal_display_grab_keep(int on) { (void)on; }

int hal_display_grab(const hal_pic_t *pic)
{
    if (!g_up || !pic || pic->w < 2 || pic->h < 2) return -1;
    unsigned ow, oh;
    vde_size(&ow, &oh);
    for (int i = 0; i < MAX_CH; ++i) {
        chan_t *c = &g_ch[i];
        pthread_mutex_lock(&c->lock);
        vde_win_t w = c->out;
        if (w.f) a1_frame_ref(w.f);
        pthread_mutex_unlock(&c->lock);
        if (!w.f) continue;
        vg_rect_t at = { w.x, w.y, w.src.w, w.src.h };
        vg_rect_t to = aspect_map(&at, ow, oh, pic->w & ~1u, pic->h & ~1u, 2);
        vg_rect_t in = { w.src.x - (int)w.f->x, w.src.y - (int)w.f->y, w.src.w, w.src.h };
        sp420_t v;
        unsigned char *row = malloc(w.f->stride);
        if (row && to.w >= 2 && to.h >= 2 && to.x + to.w <= (int)pic->w && to.y + to.h <= (int)pic->h &&
            view(w.f, &in, &v) == 0) {
            sp420_draw(pic, &to, &v, row);
            view_done(w.f);
        }
        free(row);
        a1_frame_put(w.f);
    }
    return 0;
}

int hal_display_still(int ch, hal_pic_t *pic, int timeout_ms)
{
    chan_t *c = chan(ch);
    if (!c || !g_up) return -1;
    unsigned long long until = vg_mono_ms() + (unsigned)(timeout_ms > 0 ? timeout_ms : 0);
    struct a1_frame *f = NULL;
    for (;;) {
        pthread_mutex_lock(&c->lock);
        if (c->frame) f = a1_frame_ref(c->frame);
        pthread_mutex_unlock(&c->lock);
        if (f || !__atomic_load_n(&c->dec, __ATOMIC_RELAXED) || vg_mono_ms() >= until) break;
        usleep(20000);
    }
    if (!f) return -1;
    vg_rect_t all = { 0, 0, (int)(f->width & ~1u), (int)(f->height & ~1u) };
    sp420_t v;
    int rc = view(f, &all, &v);
    if (rc == 0) {
        rc = sp420_copy(&v, NULL, pic);
        view_done(f);
    }
    a1_frame_put(f);
    return rc;
}

int hal_dec_still(vg_codec_t codec, const vg_stream_info_t *si, const vg_au_t *key, unsigned shrink, int timeout_ms,
                  hal_pic_t *pic, char *why, size_t cap)
{
    (void)timeout_ms;                               /* the library waits for the hardware itself */
    if ((codec != VG_CODEC_H264 && codec != VG_CODEC_H265) || !si || !si->width || !si->height || !key || !key->len) {
        snprintf(why, cap, "no H.264 or H.265 keyframe");
        return -1;
    }
    struct a1_dec_config cfg = { .codec = codec == VG_CODEC_H264 ? A1_H264 : A1_H265, .flags = A1_DEC_LOW_DELAY,
                                 .max_width = g_caps.dec_max_w, .max_height = g_caps.dec_max_h, .frames = 1 };
    /* a surface, a picture and the stream: no references */
    unsigned long long p = al64(si->width) * al64(si->height);
    unsigned kb = (unsigned)((p * 58 / 32 + p * 3 / 2) / 1024) + 516 + (unsigned)(key->len / 1024);
    if (mem_take(kb) < 0) {
        snprintf(why, cap, "not enough video memory");
        return -1;
    }
    struct a1_dec *dec = NULL;
    struct a1_frame *f = NULL;
    int out = -1, rc = a1_dec_open(&dec, &cfg);
    if (rc == 0) {
        rc = a1_dec_decode(dec, key->data, key->len, 0);
        a1_dec_flush(dec);
        f = a1_dec_get_frame(dec);
    }
    if (!f || (f->flags & A1_FRAME_DAMAGED)) {
        snprintf(why, cap, "the keyframe did not decode%s%s", rc ? ": " : "", rc ? strerror(-rc) : "");
    } else {
        vg_rect_t all = { 0, 0, (int)(f->width & ~1u), (int)(f->height & ~1u) };
        sp420_t v;
        if (view(f, &all, &v) == 0) {
            out = sp420_shrink(&v, shrink, pic);
            view_done(f);
        }
        if (out < 0) snprintf(why, cap, "out of memory");
    }
    a1_frame_put(f);
    if (dec) a1_dec_close(dec);
    mem_give(kb);
    return out;
}

/* ---- tiles ------------------------------------------------------------------------------------- */

/* Under c->lock: where its picture goes has changed; the presenter places it. */
static void moved(chan_t *c)
{
    a1_frame_put(c->out.f);
    c->out = (vde_win_t){ 0 };
    c->stale = 1;
}

int hal_display_set_tile(int ch, const vg_rect_t *r)
{
    chan_t *c = chan(ch);
    if (!c) return -1;
    pthread_mutex_lock(&c->lock);
    if (!c->tile_set || memcmp(&c->tile, r, sizeof *r)) {
        c->tile = *r;
        c->tile_set = 1;
        moved(c);
    }
    c->seq = __atomic_add_fetch(&g_seq, 1, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&c->lock);
    wake();
    return 0;
}

void hal_display_clear_tile(int ch)
{
    chan_t *c = chan(ch);
    if (!c) return;
    pthread_mutex_lock(&c->lock);
    c->tile_set = 0;
    moved(c);
    pthread_mutex_unlock(&c->lock);
    wake();
}

void hal_display_set_aspect(int ch, unsigned w, unsigned h, vg_aspect_t how)
{
    chan_t *c = chan(ch);
    if (!c) return;
    vg_ratio_t a = w && h ? (vg_ratio_t){ w, h } : (vg_ratio_t){ 0, 0 };
    pthread_mutex_lock(&c->lock);
    if (!c->asp_set || c->asp.w != a.w || c->asp.h != a.h || c->how != how) {
        c->asp_set = 1;
        c->asp = a;
        c->how = how;
        moved(c);
    }
    pthread_mutex_unlock(&c->lock);
    wake();
}

void hal_display_set_zoom(int ch, const vg_rect_t *z)
{
    chan_t *c = chan(ch);
    if (!c) return;
    pthread_mutex_lock(&c->lock);
    c->zoom = aspect_zoomed(z) ? *z : (vg_rect_t){ 0, 0, 0, 0 };
    moved(c);
    pthread_mutex_unlock(&c->lock);
    wake();
}

/* Pictures change shape at once here; settling only while a stream catches
 * up. Looked at from here too: a camera that stops just then sends no more
 * pictures to end it. */
int hal_display_settling(int ch)
{
    chan_t *c = chan(ch);
    if (!c) return 0;
    pthread_mutex_lock(&c->lock);
    int show = caught_up(c), on = c->cu.on != 0;
    pthread_mutex_unlock(&c->lock);
    if (show) wake();
    return on;
}

/* ---- the output ----------------------------------------------------------------------------------- */

int  hal_display_modes(vg_mode_t *out, int max) { return vde_modes(out, max); }
void hal_display_mode(vg_mode_t *cur) { vde_mode(cur); }
int  hal_display_preferred(vg_mode_t *m) { return vde_preferred(m); }

int hal_display_set_mode(const vg_mode_t *m)
{
    int rc = vde_set_mode(m);
    if (rc == 0) {
        ui_a1_mode_changed();
        wake();
    }
    return rc;
}

/* None of these here yet (hal_caps: 0). */
int  hal_display_set_margins(const vg_margins_t *m) { (void)m; return -1; }
int  hal_display_set_picture(const vg_picture_t *p) { (void)p; return -1; }
int  hal_display_set_tv(int standard, unsigned margin_pct) { (void)standard, (void)margin_pct; return -1; }
void hal_display_set_ui_depth(int bits) { (void)bits; }

/* ---- sound: the HDMI port's and the codec's ALSA cards ----------------------------------------------- */

int  hal_audio_set_volume(unsigned volume, int mute) { alsa_out_set_volume(volume, mute); return g_caps.audio_out ? 0 : -1; }
void hal_audio_pick(unsigned src_rate, unsigned src_channels, unsigned *rate, unsigned *channels)
{
    (void)src_rate, (void)src_channels;
    *rate = 48000;
    *channels = 2;
}
int  hal_audio_open(unsigned rate, unsigned channels) { return g_caps.audio_out ? alsa_out_open(rate, channels) : -1; }
int  hal_audio_write(const int16_t *pcm, unsigned frames) { return alsa_out_write(pcm, frames); }
void hal_audio_close(void) { alsa_out_close(); }
int  hal_audio_in_open(unsigned rate) { (void)rate; return -1; }
int  hal_audio_in_read(int16_t *pcm, unsigned frames, int timeout_ms) { (void)pcm, (void)frames, (void)timeout_ms; return -1; }
void hal_audio_in_close(void) {}

/* ---- the zero channel: no video encoder on this SoC, a JPEG one ---------------------------------------- */

void hal_zero_caps(hal_zero_caps_t *z)
{
    memset(z, 0, sizeof *z);
    z->jpeg = 1;
    z->why = "this SoC's kernel has no video encoder";
}

int hal_zero_start(const hal_zero_cfg_t *cfg, hal_cap_cb cb, void *user, char *why, size_t cap)
{
    (void)cfg, (void)cb, (void)user;
    snprintf(why, cap, "this SoC's kernel has no video encoder");
    return -1;
}
void hal_zero_stop(void) {}
int  hal_zero_push(const hal_pic_t *pic) { (void)pic; return -1; }

static struct {
    struct a1_jpeg  *enc;
    struct a1_frame *in;
} J;

void hal_zero_jpeg_release(void)
{
    a1_jpeg_close(J.enc);
    a1_frame_put(J.in);
    J.enc = NULL;
    J.in = NULL;
}

int hal_zero_jpeg(const unsigned char *y, const unsigned char *u, const unsigned char *v, unsigned w, unsigned h,
                  unsigned ys, unsigned cs, int quality, unsigned char **out, size_t *len)
{
    *out = NULL;
    *len = 0;
    /* the engine reads whole macroblocks: others would need their edges padded */
    if (w < SCALE_MIN || h < SCALE_MIN || (w | h) & 15 || w > 4096 || h > 4096) return -2;
    if (!J.enc && a1_jpeg_open(&J.enc)) {
        J.enc = NULL;
        return -1;
    }
    if (!J.in || J.in->width != w || J.in->height != h) {
        a1_frame_put(J.in);
        J.in = NULL;
        if (a1_frame_alloc(&J.in, A1_NV12, w, h)) {
            J.in = NULL;
            return -1;
        }
        J.in->flags = A1_FRAME_FULL_RANGE | A1_FRAME_BT601;     /* as given: nothing is converted */
    }
    uint8_t *p[2];
    if (a1_frame_map(J.in, true, p)) return -1;
    for (unsigned r = 0; r < h; ++r) memcpy(p[0] + (size_t)r * J.in->stride, y + (size_t)r * ys, w);
    for (unsigned r = 0; r < h / 2; ++r) {
        uint8_t *d = p[1] + (size_t)r * J.in->stride;
        const unsigned char *su = u + (size_t)r * cs, *sv = v + (size_t)r * cs;
        for (unsigned x = 0; x < w / 2; ++x) d[2 * x] = su[x], d[2 * x + 1] = sv[x];
    }
    a1_frame_unmap(J.in);
    const void *data;
    size_t n;
    if (a1_jpeg_encode(J.enc, J.in, quality < 1 ? 1 : quality > 100 ? 100 : quality, &data, &n) || !n) return -1;
    if (!(*out = malloc(n))) return -1;
    memcpy(*out, data, n);
    *len = n;
    return 0;
}

/* ---- none of these on an NVR board --------------------------------------------------------------------- */

int  hal_cap_start(int in, int ch, hal_cap_cb cb, void *user) { (void)in, (void)ch, (void)cb, (void)user; return -1; }
void hal_cap_stop(int in) { (void)in; }
int  hal_cap_signal(int in) { (void)in; return 0; }
int  hal_cap_sub_start(int in, hal_cap_cb cb, void *user) { (void)in, (void)cb, (void)user; return -1; }
void hal_cap_sub_stop(int in) { (void)in; }
int  hal_cap_force_idr(int in, int sub) { (void)in, (void)sub; return -1; }
void hal_cap_status(int in, hal_cap_status_t *st) { (void)in; *st = (hal_cap_status_t){ 0 }; }
int  hal_cap_jpeg(int in, unsigned char **jpeg, size_t *len, int timeout_ms) { (void)in, (void)jpeg, (void)len, (void)timeout_ms; return -1; }
unsigned hal_analog_caps(int in) { (void)in; return 0; }
unsigned hal_coax_cmds(int in) { (void)in; return 0; }
int  hal_coax_protocol(int in, const char *proto, char *now, unsigned cap)
{
    (void)in, (void)proto;
    if (now && cap) now[0] = 0;
    return -1;
}
int  hal_coax_send(int in, int cmd) { (void)in, (void)cmd; return -1; }
int  hal_pic_set(int in, int which, int value) { (void)in, (void)which, (void)value; return -1; }
unsigned hal_signal_caps(int in) { (void)in; return 0; }
int  hal_signal_now(int in) { (void)in; return HAL_SIG_AUTO; }
int  hal_signal_set(int in, int sig) { (void)in, (void)sig; return -1; }
void hal_mode_set(const hal_run_mode_t *m) { (void)m; }
/* No buzzer or alarm outputs vigil knows of here (alarm_actions names GPIOs). */
int  hal_buzzer(int on) { (void)on; return -1; }
int  hal_alarm_outs(void) { return 0; }
int  hal_alarm_out(int n, int on) { (void)n, (void)on; return -1; }
int  hal_soc_temp(void) { return HAL_TEMP_NONE; }
