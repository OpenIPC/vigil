/* SPDX-License-Identifier: GPL-3.0-or-later */
/* zero_stream.c — the zero channel's picture as a stream (zero_stream.h). */
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "au_blk.h"
#include "au_norm.h"
#include "gop_cache.h"
#include "stream_tap.h"
#include "zero_stream.h"

#define GOP_LIMIT  (2u << 20)       /* a screen's GOP: a keyframe every 2 s at a few Mbit/s */
#define RATE_MS    2000

static struct {
    pthread_mutex_t lock;           /* the status */
    zs_status_t     st;
    chmode_zero_t   want;
    uint64_t        win_frames, win_bytes;
    struct timespec win_t0;
    /* The encoder thread's own (one encoder at a time). */
    au_norm_t       norm;
    int             norm_up;
    gop_cache_t     gop;
    vg_codec_t      codec;
} g = { .lock = PTHREAD_MUTEX_INITIALIZER };

const char *zs_state_name(zs_state_t s)
{
    switch (s) {
    case ZS_UNSUPPORTED: return "unsupported";
    case ZS_FAILED:      return "failed";
    case ZS_OVER_BUDGET: return "over budget";
    case ZS_RUNNING:     return "running";
    default:             return "off";
    }
}

static long ms_since(const struct timespec *t)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - t->tv_sec) * 1000L + (now.tv_nsec - t->tv_nsec) / 1000000L;
}

void zero_stream_started(unsigned w, unsigned h, unsigned fps, unsigned kbps, vg_codec_t codec)
{
    pthread_mutex_lock(&g.lock);
    memset(&g.st, 0, sizeof g.st);
    g.st.state = ZS_RUNNING;
    g.st.w = w, g.st.h = h, g.st.fps = fps, g.st.kbps = kbps, g.st.codec = codec;
    g.win_frames = g.win_bytes = 0;
    clock_gettime(CLOCK_MONOTONIC, &g.win_t0);
    pthread_mutex_unlock(&g.lock);
    stream_tap_present(STREAM_TAP_ZERO, 0, 1);
}

/* After the platform's encoder stopped: no AU comes any more. */
void zero_stream_stopped(zs_state_t state, const char *why)
{
    stream_tap_present(STREAM_TAP_ZERO, 0, 0);
    pthread_mutex_lock(&g.lock);
    memset(&g.st, 0, sizeof g.st);
    g.st.state = state;
    snprintf(g.st.why, sizeof g.st.why, "%s", why ? why : "");
    if (g.norm_up) au_norm_free(&g.norm);
    g.norm_up = 0;
    gop_cache_free(&g.gop);
    pthread_mutex_unlock(&g.lock);
}

static void emit(void *user, const vg_au_t *au)
{
    (void)user;
    au_blk_share_t sh;                  /* one block for the GOP and the viewers */
    au_blk_share_init(&sh, au);
    int keep = stream_tap_keep(STREAM_TAP_ZERO, 0);
    if (keep == TAP_KEEP_SPARE && au->key && gop_cache_used() > gop_cache_budget() / 2) keep = TAP_KEEP_NONE;
    int in_gop = 0;
    if (keep != TAP_KEEP_NONE) {
        if (!g.gop.limit) gop_cache_init(&g.gop, GOP_LIMIT);
        in_gop = gop_cache_add(&g.gop, au_blk_share(&sh), g.norm.info_gen) == GOP_KEPT;
    } else if (gop_cache_holds(&g.gop)) {
        gop_cache_free(&g.gop);
    }
    stream_tap_feed(STREAM_TAP_ZERO, 0, au_blk_shared(&sh), &g.norm.info, g.norm.info_gen, in_gop ? &g.gop : NULL);
    au_blk_share_done(&sh);
}

void zero_stream_au(void *user, const vg_au_t *au)
{
    (void)user;
    pthread_mutex_lock(&g.lock);
    int run = g.st.state == ZS_RUNNING;
    if (run) {
        ++g.st.frames;
        g.st.bytes += au->len;
        ++g.win_frames;
        g.win_bytes += au->len;
        long ms = ms_since(&g.win_t0);
        if (ms >= RATE_MS) {
            g.st.fps_now = g.win_frames * 1000.0 / ms;
            g.st.kbps_now = g.win_bytes * 8.0 / ms;
            g.win_frames = g.win_bytes = 0;
            clock_gettime(CLOCK_MONOTONIC, &g.win_t0);
        }
        if (au->codec == VG_CODEC_MJPEG) {
            /* whole pictures: nothing to normalise; the stream's size as
             * the encoder was set up (norm unused, its info ours) */
            if (g.norm_up) au_norm_free(&g.norm);
            g.norm_up = 0;
            g.codec = au->codec;
            if (g.norm.info.width != g.st.w || g.norm.info.height != g.st.h) {
                g.norm.info.width = g.st.w;
                g.norm.info.height = g.st.h;
                ++g.norm.info_gen;
            }
        } else if (!g.norm_up || g.codec != au->codec) {
            if (g.norm_up) au_norm_free(&g.norm);
            g.norm_up = au_norm_init(&g.norm, au->codec) == 0;
            g.codec = au->codec;
        }
    }
    pthread_mutex_unlock(&g.lock);
    /* The encoder's thread alone feeds the normaliser and the cache;
     * zero_stream_stopped frees them only after the platform has
     * stopped that thread. */
    if (run && au->codec == VG_CODEC_MJPEG) emit(NULL, au);
    else if (run && g.norm_up) au_norm_push(&g.norm, au, emit, NULL);
}

void zero_stream_status(zs_status_t *st)
{
    pthread_mutex_lock(&g.lock);
    *st = g.st;
    if (st->state == ZS_RUNNING && ms_since(&g.win_t0) > 2 * RATE_MS) st->fps_now = st->kbps_now = 0;
    pthread_mutex_unlock(&g.lock);
    st->clients = stream_tap_clients(STREAM_TAP_ZERO, 0);
    zero_stream_wanted(&st->want);
}

void zero_stream_want(const chmode_zero_t *z)
{
    pthread_mutex_lock(&g.lock);
    if (z) g.want = *z;
    else memset(&g.want, 0, sizeof g.want);
    pthread_mutex_unlock(&g.lock);
}

int zero_stream_wanted(chmode_zero_t *z)
{
    pthread_mutex_lock(&g.lock);
    *z = g.want;
    pthread_mutex_unlock(&g.lock);
    return z->w && z->h && z->fps;
}

void zero_stream_auto_size(unsigned sw, unsigned sh, unsigned max_w, unsigned max_h, unsigned align, unsigned *w,
                           unsigned *h)
{
    if (!sw || !sh) sw = 16, sh = 9;
    unsigned ow = max_w, oh = (unsigned)((uint64_t)max_w * sh / sw);
    if (oh > max_h) {
        oh = max_h;
        ow = (unsigned)((uint64_t)max_h * sw / sh);
    }
    if (ow > sw && oh > sh) ow = sw, oh = sh;   /* never larger than the screen */
    if (align > 1) {
        *w = ow / align * align;
        *h = oh / align * align;
    } else {
        *w = ow & ~3u;
        *h = oh & ~1u;
    }
}
