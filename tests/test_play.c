/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_play.c — playing recordings into decoders (playback.h): a pool
 * filled with the test clips (rec_fill.h) for four cameras, with a gap and
 * chunk boundaries, played into fake decoders on a clock of the test's
 * own. Seeks land on the keyframe at or before the time and give the
 * decoder every picture up to it; the clock jumps over a gap; the pace
 * follows the speed; 8x..64x send every picture while the decoder keeps
 * up and fall back to keyframes when a slow one does not; the fastest and
 * the reverse speeds send keyframes only, as many as PLAY_KEYS_PER_S
 * allows; four cameras stay on one clock; frame steps forward and back.
 *
 *   test_play DATA_DIR [WORK_DIR]
 */
#define _DEFAULT_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "mp4.h"
#include "playback.h"
#include "rec_read.h"
#include "rec_fill.h"
#include "sps.h"

static int g_fail, g_checks;
#define CHECK(cond, ...) do { ++g_checks; if (!(cond)) { ++g_fail; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

#define S 1000000ull

/* ---- the pool: four cameras ------------------------------------------------------------------ */

static rec_pool_t g_pool;
static rec_pool_t *pool_get(void) { return &g_pool; }

/* CAM1 main H.264: T0..+60 s, a gap, +90..+150 s (two chunks or more),
 *                  and three days later 10 s more
 * CAM2 main H.265: +5..+125 s
 * CAM3 main H.264: T0..+150 s (left open: read from the writer's RAM)
 * CAM4 main H.265 and sub H.264: T0..+150 s */
static void fill(const char *dir)
{
    rm_rf(dir);
    rec_pool_init(&g_pool);
    rec_pool_cfg_t cfg = pool_cfg(dir, 4, 96);
    if (mount_full(&g_pool, &cfg) < 0) {
        fprintf(stderr, "cannot make a pool in %s\n", dir);
        exit(1);
    }
    record(&g_pool, &g_h264, 0, T0, 60);
    rec_pool_break(&g_pool, 0, 0);
    record(&g_pool, &g_h264, 0, T0 + 90 * S, 60);
    rec_pool_break(&g_pool, 0, 0);
    record(&g_pool, &g_h264, 0, T0 + 3 * 86400 * S, 10);
    record(&g_pool, &g_h265, 1, T0 + 5 * S, 120);
    record(&g_pool, &g_h264, 2, T0, 150);
    record(&g_pool, &g_h265, 3, T0, 150);
    record_s(&g_pool, &g_h264, 3, 1, T0, 150);
    /* CAM5 with its sound: G.711 A-law, 8 kHz mono, 20 ms frames, each
     * frame's bytes its number, interleaved with the pictures. */
    static const vg_audio_info_t alaw = { .codec = VG_AUDIO_PCMA, .rate = 8000, .channels = 1 };
    uint8_t af[160];
    uint64_t tv = T0, ta = T0, end = T0 + 40 * S;
    for (int vi = 0, k = 0; tv < end || ta < end;) {
        if (tv <= ta && tv < end) {
            feed(&g_pool, &g_h264, vi++, 4, tv);
            if (vi % 25 == 0) rec_pool_tick(&g_pool, (time_t)(tv / S), tv);
            tv += FRAME;
        } else {
            memset(af, k++ & 0xFF, sizeof af);
            rec_aframe_t a = { .cam = 4, .stream = 0, .info = alaw, .pts_us = ta, .samples = 160, .data = af,
                               .len = sizeof af };
            rec_pool_put_audio(&g_pool, &a);
            ta += 20000;
        }
    }
    rec_pool_tick(&g_pool, (time_t)((T0 + 151 * S) / S), T0 + 151 * S);
    rec_pool_close_stream(&g_pool, 0, 0);
    rec_pool_close_stream(&g_pool, 1, 0);
    rec_pool_close_stream(&g_pool, 3, 0);
    rec_pool_close_stream(&g_pool, 3, 1);
    rec_pool_close_stream(&g_pool, 4, 0);
    rec_pool_flush(&g_pool);
}

/* ---- fake decoders and a clock ------------------------------------------------------------- */

#define MAXAU 20000
typedef struct {
    uint64_t pts;
    int      key, ok;
    int      sub;                       /* its decoder opened for a sub-stream */
} sent_t;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static struct {
    int        opens, closes;
    vg_codec_t codec;
    vg_stream_info_t si;
    int        sub;
    int        n;
    sent_t     au[MAXAU];
} g_dec[PLAY_TRACKS];
static volatile uint64_t g_clock = 1000 * S;
static int g_refuse;                    /* slots whose decoder cannot be had: bits */
/* A slow decoder: at most this many pictures a second of the test's clock
 * (0: any), its send waiting for the clock as a full bitstream buffer
 * makes a real one wait (at most 200 ms of real time). */
static int      g_rate;
static uint64_t g_rate_next[PLAY_TRACKS];

static uint64_t f_now(void *u);
static void nap(int ms);

static int f_open(void *u, int slot, vg_codec_t c, const vg_stream_info_t *si, int sub)
{
    (void)u;
    pthread_mutex_lock(&g_mu);
    int no = g_refuse >> slot & 1;
    if (!no) {
        ++g_dec[slot].opens;
        g_dec[slot].codec = c;
        g_dec[slot].si = *si;
        g_dec[slot].sub = sub;
    }
    pthread_mutex_unlock(&g_mu);
    return no ? -1 : 0;
}

/* An AU as a decoder would take it: Annex-B, a keyframe with its
 * parameter sets (an SPS that parses). */
static int au_ok(const vg_au_t *au)
{
    if (au->len < 5 || memcmp(au->data, "\0\0\0\1", 4)) return 0;
    if (!au->key) return 1;
    size_t pos = 0, nl;
    const uint8_t *nal;
    int sps = 0;
    while ((nal = au_next_nal(au->data, au->len, &pos, &nl))) {
        int t = au->codec == VG_CODEC_H265 ? (nal[0] >> 1) & 0x3F : nal[0] & 0x1F;
        vg_stream_info_t si;
        if ((au->codec == VG_CODEC_H265 ? t == 33 : t == 7) && sps_parse(au->codec, nal, nl, &si) == 0) sps = 1;
    }
    return sps;
}

static int f_send(void *u, int slot, const vg_au_t *au)
{
    int rate = __atomic_load_n(&g_rate, __ATOMIC_SEQ_CST);
    if (rate) {
        uint64_t now = f_now(u);
        for (int i = 0; i < 200 && now < g_rate_next[slot]; ++i, now = f_now(u)) nap(1);
        /* The clock moves in steps: what a step brings is taken at once. */
        g_rate_next[slot] = (now > g_rate_next[slot] + 20000 ? now : g_rate_next[slot]) + S / (uint64_t)rate;
    }
    (void)u;
    pthread_mutex_lock(&g_mu);
    if (g_dec[slot].n < MAXAU)
        g_dec[slot].au[g_dec[slot].n++] = (sent_t){ au->pts_us, au->key, au_ok(au), g_dec[slot].sub };
    pthread_mutex_unlock(&g_mu);
    return 0;
}

static void f_close(void *u, int slot)
{
    (void)u;
    pthread_mutex_lock(&g_mu);
    ++g_dec[slot].closes;
    pthread_mutex_unlock(&g_mu);
}

static uint64_t f_now(void *u)
{
    (void)u;
    return __atomic_load_n(&g_clock, __ATOMIC_SEQ_CST);
}

/* The sound handed out: per slot, frames and breaks. */
static struct {
    int      n, breaks, bad;
    uint64_t first, last;
    unsigned codec, rate;
    int      byte0, order;
} g_aud[PLAY_TRACKS];

static void f_audio(void *u, int slot, const vg_audio_t *a)
{
    (void)u;
    pthread_mutex_lock(&g_mu);
    if (!a) {
        ++g_aud[slot].breaks;
    } else {
        if (!g_aud[slot].n) {
            g_aud[slot].first = a->pts_us;
            g_aud[slot].byte0 = a->data[0];
            g_aud[slot].order = 1;
        } else if (a->pts_us != g_aud[slot].last + 20000 || a->data[0] != (uint8_t)(g_aud[slot].byte0 + g_aud[slot].n)) {
            g_aud[slot].order = 0;
        }
        if (a->len != 160 || a->samples != 160) ++g_aud[slot].bad;
        g_aud[slot].last = a->pts_us;
        g_aud[slot].codec = a->info->codec;
        g_aud[slot].rate = a->info->rate;
        ++g_aud[slot].n;
    }
    pthread_mutex_unlock(&g_mu);
}

static const play_ops_t k_ops = { f_open, f_send, f_close, f_now, NULL, f_audio, NULL };

static void forget(void)
{
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < PLAY_TRACKS; ++i) g_dec[i].n = 0;
    pthread_mutex_unlock(&g_mu);
}

static int count(int slot)
{
    pthread_mutex_lock(&g_mu);
    int n = g_dec[slot].n;
    pthread_mutex_unlock(&g_mu);
    return n;
}

static sent_t last(int slot)
{
    pthread_mutex_lock(&g_mu);
    sent_t s = g_dec[slot].n ? g_dec[slot].au[g_dec[slot].n - 1] : (sent_t){ 0, 0, 0, 0 };
    pthread_mutex_unlock(&g_mu);
    return s;
}

static void nap(int ms) { usleep((useconds_t)ms * 1000); }

static play_status_t status(play_t *p)
{
    play_status_t st;
    play_status(p, &st);
    return st;
}

/* While the player's clock waits for its reader the test's stands too, up
 * to 5 s (real time) a call: a player holds its clock through a slow read,
 * and the test's went on, so one read of 0.4 s on a busy machine left the
 * player short of where the checks have it. */
static void let_read(play_t *p, int *left)
{
    while (*left > 0 && status(p).held) {
        nap(2);
        *left -= 2;
    }
}

/* Real time for the threads to catch up, the clock standing. */
static void settle(play_t *p)
{
    int left = 5000;
    nap(150);
    if (!status(p).held) return;
    let_read(p, &left);
    nap(150);
}

/* The test's clock forward `ms`, `real` ms of real time for each 10. */
static void advance_at(play_t *p, int ms, int real)
{
    int left = 5000;
    for (int k = 0; k < ms / 10; ++k) {
        let_read(p, &left);
        __atomic_add_fetch(&g_clock, 10000, __ATOMIC_SEQ_CST);
        nap(real);
    }
    settle(p);
}

/* ... a little at a time, three times faster than real time. */
static void advance(play_t *p, int ms) { advance_at(p, ms, 3); }

/* Wait (real time) until `cond` holds for the player, up to 3 s. */
#define WAIT_FOR(p, cond) do { for (int w_ = 0; w_ < 300 && !(cond); ++w_) nap(10); } while (0)

/* ---- the init segment ------------------------------------------------------------------------- */

static void test_init_track(void)
{
    for (int cam = 1; cam <= 2; ++cam) {
        rec_plan_t pl;
        CHECK(rec_q_plan(&g_pool, cam, 0, T0 + 10 * S, T0 + 11 * S, 1, 0, &pl) == 0 && pl.n == 1 && pl.init,
              "a plan of CAM%d", cam);
        mp4_track_t t;
        int rc = pl.init ? mp4_init_track(pl.init, pl.init_len, &t) : -1;
        vg_codec_t want = cam == 1 ? VG_CODEC_H264 : VG_CODEC_H265;
        CHECK(rc == 0 && t.codec == want && t.width == 640 && t.height == 360 && t.n_ps == (cam == 1 ? 2 : 3),
              "CAM%d's init: codec %d %ux%u, %d parameter sets", cam, rc == 0 ? t.codec : -1, rc == 0 ? t.width : 0,
              rc == 0 ? t.height : 0, rc == 0 ? t.n_ps : 0);
        vg_stream_info_t si;
        CHECK(rc == 0 && sps_parse(t.codec, t.ps[cam == 1 ? 0 : 1], t.ps_len[cam == 1 ? 0 : 1], &si) == 0 &&
                  si.width == 640 && si.height == 360,
              "CAM%d's SPS from the init", cam);
        rec_frag_data_t fd;
        CHECK(pl.n == 1 && rec_q_read(&g_pool, &pl.p[0], 1, &fd) == 0 && fd.n == 1 &&
                  fd.tick == (int64_t)((T0 + 10 * S) * 9 / 100),
              "CAM%d: a fragment's keyframe alone, at its time", cam);
        rec_frag_data_free(&fd);
        rec_plan_free(&pl);
    }
}

/* ---- seeking ----------------------------------------------------------------------------------- */

static void test_seek(play_t *p)
{
    play_track_t tr[1] = { { 1, 0 } };
    forget();
    /* Paused at 12.37 s: from the keyframe at 12 s, every picture up to it. */
    uint64_t at = T0 + 12370000;
    CHECK(play_start(p, tr, 1, at, PLAY_Q, 1) == 0, "start paused");
    WAIT_FOR(p, last(0).pts >= at - 40000);
    pthread_mutex_lock(&g_mu);
    int n = g_dec[0].n, ok = 1, keys = 0;
    for (int i = 0; i < n; ++i) {
        ok &= g_dec[0].au[i].ok;
        keys += g_dec[0].au[i].key;
    }
    sent_t first = n ? g_dec[0].au[0] : (sent_t){ 0, 0, 0 }, lst = n ? g_dec[0].au[n - 1] : first;
    pthread_mutex_unlock(&g_mu);
    CHECK(g_dec[0].opens == 1 && g_dec[0].codec == VG_CODEC_H264 && g_dec[0].si.width == 640,
          "the decoder opened for H.264 640x360 (%d opens)", g_dec[0].opens);
    CHECK(first.key && first.pts == T0 + 12 * S, "from the keyframe at 12 s: %+lld us",
          (long long)(first.pts - (T0 + 12 * S)));
    CHECK(n == 10 && keys == 1 && ok && lst.pts <= at && lst.pts > at - 40000,
          "pictures up to 12.37 s: %d (%d keys), the last at %+lld us", n, keys, (long long)(lst.pts - at));
    play_status_t st = status(p);
    CHECK(st.paused && st.pos_us == at && st.t[0].state == PLAY_T_SHOWING, "paused there, showing (%d)",
          st.t[0].state);
    nap(100);
    CHECK(count(0) == n, "paused: nothing more");

    /* Across the chunk boundary: wherever a seek lands, a keyframe first. */
    uint64_t ats[] = { T0 + 59 * S + 500000, T0 + 33 * S, T0 + 91 * S + 999000, T0 + 140 * S + 1000 };
    for (size_t k = 0; k < sizeof ats / sizeof ats[0]; ++k) {
        forget();
        play_seek(p, ats[k]);
        WAIT_FOR(p, last(0).pts + 40000 > ats[k]);
        pthread_mutex_lock(&g_mu);
        sent_t f = g_dec[0].n ? g_dec[0].au[0] : (sent_t){ 0, 0, 0 };
        sent_t l = g_dec[0].n ? g_dec[0].au[g_dec[0].n - 1] : f;
        pthread_mutex_unlock(&g_mu);
        uint64_t key = ats[k] / S * S;
        CHECK(f.key && f.pts == key && l.pts <= ats[k] && l.pts + 40000 > ats[k],
              "seek to +%.3f s: keyframe %+lld us, last %+lld us", (double)(ats[k] - T0) / 1e6,
              (long long)(f.pts - key), (long long)(l.pts - ats[k]));
    }
    CHECK(g_dec[0].opens == 1, "one decoder through every seek (%d)", g_dec[0].opens);

    /* Into the gap: nothing there, "no recording"; played, the clock jumps
     * to the video after it. */
    forget();
    play_seek(p, T0 + 70 * S);
    settle(p);
    play_status_t g = status(p);
    CHECK(count(0) == 0 && g.t[0].state == PLAY_T_NONE, "in the gap: nothing sent, no recording (%d, %d sent)",
          g.t[0].state, count(0));
    unsigned gaps = g.gap_seq;
    play_pause(p, 0);
    advance(p, 200);
    g = status(p);
    CHECK(g.gap_seq == gaps + 1 && g.gap_to_us == T0 + 90 * S && g.pos_us >= T0 + 90 * S &&
              g.pos_us < T0 + 91 * S && count(0) > 0 && last(0).pts >= T0 + 90 * S,
          "the gap jumped: to +%.3f s, at +%.3f s", (double)(g.gap_to_us - T0) / 1e6, (double)(g.pos_us - T0) / 1e6);
    /* A seek before the first recording lands on the first video. */
    play_pause(p, 1);
    forget();
    play_seek(p, T0 - 3600 * S);
    play_pause(p, 0);
    advance(p, 100);
    g = status(p);
    CHECK(count(0) > 0 && last(0).pts >= T0 && g.pos_us >= T0, "an hour early: the first video");
    /* Three days without video: played on into what came next. */
    play_pause(p, 1);
    play_seek(p, T0 + 149 * S);
    play_pause(p, 0);
    advance(p, 1500);
    g = status(p);
    CHECK(g.pos_us >= T0 + 3 * 86400 * S && last(0).pts >= T0 + 3 * 86400 * S,
          "three days later: on into the next video (+%.0f s)", (double)(g.pos_us - T0) / 1e6);
    play_stop(p);
    CHECK(g_dec[0].closes == 1, "stopped: its decoder closed");
}

/* Within 10 % and a picture of what was wanted. */
static int dist_ok(uint64_t got, uint64_t want)
{
    uint64_t d = got > want ? got - want : want - got;
    return d <= want / 10 + 40000;
}

/* ---- pace ---------------------------------------------------------------------------------- */

static void test_pace(play_t *p)
{
    static const struct { int speed, ms, lo, hi; } k[] = {
        { PLAY_Q, 2000, 47, 53 },               /* 25 a second */
        { PLAY_Q / 4, 4000, 23, 27 },           /* 1/4x: 4 s, one second of video */
        { PLAY_Q / 2, 2000, 23, 27 },
        { 2 * PLAY_Q, 1000, 47, 53 },
        { 4 * PLAY_Q, 1000, 97, 103 },
    };
    play_track_t tr[1] = { { 3, 0 } };
    for (size_t i = 0; i < sizeof k / sizeof k[0]; ++i) {
        CHECK(play_start(p, tr, 1, T0 + 20 * S, k[i].speed, 1) == 0, "start");
        WAIT_FOR(p, count(0) >= 1);
        settle(p);
        forget();
        uint64_t pos0 = status(p).pos_us;
        play_pause(p, 0);
        advance(p, k[i].ms);
        play_status_t st = status(p);
        int n = count(0);
        uint64_t want = (uint64_t)k[i].ms * 1000 * (uint64_t)k[i].speed / PLAY_Q;
        char sp[16];
        play_speed_text(k[i].speed, sp, sizeof sp);
        CHECK(n >= k[i].lo && n <= k[i].hi && dist_ok(st.pos_us - pos0, want),
              "%s for %d ms: %d pictures, the clock %+lld us of %llu", sp, k[i].ms, n,
              (long long)(st.pos_us - pos0 - want), (unsigned long long)want);
        CHECK(!st.keyframes, "%s: every picture", sp);
    }
    play_stop(p);
}

/* ---- keyframes only ------------------------------------------------------------------------- */

static void test_keyframes(play_t *p)
{
    play_track_t tr[1] = { { 3, 0 } };
    static const int speeds[] = { 128 * PLAY_Q, -8 * PLAY_Q, -64 * PLAY_Q };
    for (size_t i = 0; i < sizeof speeds / sizeof speeds[0]; ++i) {
        int sp = speeds[i], rev = sp < 0;
        char name[16];
        play_speed_text(sp, name, sizeof name);
        uint64_t at = rev ? T0 + 140 * S : T0 + 2 * S;
        CHECK(play_start(p, tr, 1, at, sp, 0) == 0, "start %s", name);
        settle(p);
        forget();
        uint64_t pos0 = status(p).pos_us;
        advance(p, 1000);
        play_status_t st = status(p);
        pthread_mutex_lock(&g_mu);
        int n = g_dec[0].n, keys = 1, order = 1, spaced = 1;
        uint64_t step = (uint64_t)(rev ? -sp : sp) * S / PLAY_Q / PLAY_KEYS_PER_S;
        for (int k = 0; k < n; ++k) {
            keys &= g_dec[0].au[k].key && g_dec[0].au[k].ok;
            if (k) {
                uint64_t a = g_dec[0].au[k - 1].pts, b = g_dec[0].au[k].pts;
                order &= rev ? b < a : b > a;
                /* keyframes are 1 s apart in the clips: the next one at least `step` on */
                spaced &= (rev ? a - b : b - a) + 1 >= (step > S ? step : S);
            }
        }
        pthread_mutex_unlock(&g_mu);
        uint64_t moved = rev ? pos0 - st.pos_us : st.pos_us - pos0;
        uint64_t want = (uint64_t)(rev ? -sp : sp) * S / PLAY_Q;
        /* a second at -8x: 8 s of video, a keyframe each; at 128x: 128 s, every 16th */
        int expect = (int)(want / (step > S ? step : S));
        CHECK(st.keyframes && n >= expect - 2 && n <= expect + 2 && keys && order && spaced,
              "%s: %d keyframes (about %d), in order %d, spaced %d", name, n, expect, order, spaced);
        CHECK(dist_ok(moved, want), "%s: the clock moved %.2f s of %.2f", name, moved / 1e6, want / 1e6);
    }
    /* Reverse to the start of the recordings: it stops there. */
    CHECK(play_start(p, tr, 1, T0 + 10 * S, -16 * PLAY_Q, 0) == 0, "start -16x near the start");
    advance(p, 1500);
    play_status_t st = status(p);
    CHECK(st.at_end && last(0).pts == T0, "reverse: stopped at the first keyframe (+%.3f s, end %d)",
          (double)(last(0).pts - T0) / 1e6, st.at_end);
    /* From 128x to 1x: every picture again, from the clock. */
    CHECK(play_start(p, tr, 1, T0 + 30 * S, 128 * PLAY_Q, 0) == 0, "start 128x");
    advance(p, 500);
    play_set_speed(p, PLAY_Q);
    settle(p);
    forget();
    advance(p, 1000);
    st = status(p);
    CHECK(!st.keyframes && count(0) >= 20 && count(0) <= 30, "back to 1x: %d pictures in a second", count(0));
    play_stop(p);
}

/* ---- every picture at the fast speeds, keyframes when the decoder lags ------------------------ */

/* The test's clock on `ms` at real time, the reader given the time a disk
 * would take (advance's three times faster is too much at 64x here). */
static void advance_real(play_t *p, int ms) { advance_at(p, ms, 10); }

/* Pictures sent since forget(), and how many were keyframes. */
static int sent_keys(int *keys)
{
    pthread_mutex_lock(&g_mu);
    int n = g_dec[0].n;
    *keys = 0;
    for (int i = 0; i < n; ++i) *keys += g_dec[0].au[i].key;
    pthread_mutex_unlock(&g_mu);
    return n;
}

static void test_full(play_t *p)
{
    play_track_t tr[1] = { { 3, 0 } };
    /* A decoder that keeps up, the recording a keyframe a second: 8x gets
     * every picture (200 a second of video: a timelapse, 8 keyframes alone
     * would be a slideshow); at 16x and 64x the keyframes alone come at
     * PLAY_KEYS_SMOOTH a second or more, and only they are decoded, once
     * the GOP has been read (PLAY_KEYS_PER_S at most). */
    static const struct { int speed, ms, keys; } k[] = {
        { 8 * PLAY_Q, 1000, 0 }, { 16 * PLAY_Q, 1000, 1 }, { 64 * PLAY_Q, 1000, 1 },
    };
    for (size_t i = 0; i < sizeof k / sizeof k[0]; ++i) {
        char name[16];
        play_speed_text(k[i].speed, name, sizeof name);
        CHECK(play_start(p, tr, 1, T0 + 2 * S, k[i].speed, 1) == 0, "start %s", name);
        WAIT_FOR(p, count(0) >= 1);
        settle(p);
        play_pause(p, 0);
        /* The GOP read: every picture first, keyframes from there when smooth. */
        advance_real(p, 300);
        forget();
        uint64_t pos0 = status(p).pos_us;
        advance_real(p, k[i].ms);
        play_status_t st = status(p);
        int keys, n = sent_keys(&keys);
        uint64_t want = (uint64_t)k[i].ms * 1000 * (uint64_t)k[i].speed / PLAY_Q;
        if (!k[i].keys) {
            int expect = (int)(want / 40000);
            CHECK(!st.keyframes && !st.fell_back && n >= expect * 9 / 10 && n <= expect * 11 / 10 && keys < n / 10,
                  "%s with a decoder that keeps up: every picture, %d (about %d, %d keyframes)", name, n, expect, keys);
        } else {
            int expect = (int)(want / 1000000);
            if (expect > PLAY_KEYS_PER_S * k[i].ms / 1000) expect = PLAY_KEYS_PER_S * k[i].ms / 1000;
            CHECK(st.keyframes && !st.fell_back && n == keys && n >= expect * 8 / 10 && n <= expect * 12 / 10 + 1,
                  "%s: keyframes alone are smooth: %d keyframes (about %d), not fallen back", name, n, expect);
        }
        CHECK(dist_ok(st.pos_us - pos0, want), "%s: the clock moved %.1f s of %.1f", name, (st.pos_us - pos0) / 1e6,
              want / 1e6);
        CHECK(st.behind_ms < PLAY_BEHIND_US / 1000, "%s: %u ms behind", name, st.behind_ms);
        if (k[i].keys) {
            /* A seek forgets the GOP read (play_seek): read again there
             * (within milliseconds here, so only the outcome is seen). */
            play_seek(p, T0 + 3 * S);
            advance_real(p, 300);
            CHECK(status(p).keyframes, "%s: after a seek, the GOP read again, keyframes again", name);
        }
    }
    play_stop(p);

    /* A decoder that takes 100 pictures a second: 4x (100) is paced every
     * picture; 8x (200) falls behind and goes to keyframes, said; then 8x
     * is keyframes at once, 4x every picture again. */
    __atomic_store_n(&g_rate, 100, __ATOMIC_SEQ_CST);
    memset(g_rate_next, 0, sizeof g_rate_next);
    CHECK(play_start(p, tr, 1, T0 + 2 * S, 4 * PLAY_Q, 0) == 0, "start 4x, the decoder slow");
    advance_real(p, 1000);
    play_status_t st = status(p);
    CHECK(!st.keyframes && !st.fell_back, "4x on a decoder of 100 a second: every picture");
    play_seek(p, T0 + 2 * S);
    play_set_speed(p, 8 * PLAY_Q);
    settle(p);
    CHECK(!status(p).keyframes, "8x: every picture tried");
    for (int i = 0; i < 30 && !status(p).fell_back; ++i) advance_real(p, 100);
    st = status(p);
    CHECK(st.keyframes && st.fell_back, "8x on it: fell back to keyframes (keyframes %d, fell back %d)",
          st.keyframes, st.fell_back);
    settle(p);
    forget();
    advance_real(p, 500);
    int keys, n = sent_keys(&keys);
    CHECK(n > 0 && keys == n, "... keyframes only now (%d of %d)", keys, n);
    play_set_speed(p, 4 * PLAY_Q);
    settle(p);
    CHECK(!status(p).keyframes, "4x again: every picture");
    play_seek(p, T0 + 2 * S);
    play_set_speed(p, 8 * PLAY_Q);
    settle(p);
    st = status(p);
    CHECK(st.keyframes && st.fell_back, "8x again: keyframes at once");
    /* Other tracks (or the same started again): every picture tried again. */
    CHECK(play_start(p, tr, 1, T0 + 2 * S, 8 * PLAY_Q, 0) == 0, "8x started again");
    settle(p);
    CHECK(!status(p).keyframes, "started again: every picture tried");
    play_stop(p);
    __atomic_store_n(&g_rate, 0, __ATOMIC_SEQ_CST);
}

/* ---- the Mode's largest picture (play_set_cap): the sub-stream, either way ------------------ */

static void test_cap(play_t *p)
{
    play_set_cap(16, 16);                      /* smaller than any picture here */
    play_track_t tr[1] = { { 4, 0 } };
    forget();
    CHECK(play_start(p, tr, 1, T0 + 20 * S, PLAY_Q, 0) == 0, "CAM4's main stream, over the cap");
    advance(p, 1500);
    play_status_t st = status(p);
    CHECK(st.t[0].capped && st.t[0].sub && g_dec[0].sub && g_dec[0].codec == VG_CODEC_H264,
          "forward: its sub-stream decoded instead (capped %d, sub %d)", st.t[0].capped, g_dec[0].sub);
    /* a seek, then backwards: still the sub-stream */
    forget();
    play_set_speed(p, -PLAY_Q);
    play_seek(p, T0 + 60 * S);
    advance(p, 1500);
    st = status(p);
    CHECK(st.t[0].capped && g_dec[0].n && last(0).sub, "backwards after a seek: the sub-stream (%d)", g_dec[0].n);
    play_stop(p);
    play_set_cap(0, 0);
    forget();
    CHECK(play_start(p, tr, 1, T0 + 20 * S, PLAY_Q, 0) == 0, "no cap");
    advance(p, 1500);
    st = status(p);
    CHECK(!st.t[0].capped && !g_dec[0].sub && g_dec[0].codec == VG_CODEC_H265, "no cap: the main stream");
    play_stop(p);
}

/* ---- four cameras on one clock -------------------------------------------------------------- */

static void test_sync(play_t *p)
{
    play_track_t tr[4] = { { 1, 0 }, { 2, 0 }, { 3, 0 }, { 4, 1 } };
    forget();
    CHECK(play_start(p, tr, 4, T0 + 1 * S, PLAY_Q, 0) == 0, "four cameras");
    /* CAM2 starts at +5 s: no recording until then, the others play. */
    advance(p, 1000);
    play_status_t st = status(p);
    CHECK(st.t[0].state == PLAY_T_SHOWING && st.t[1].state == PLAY_T_NONE && st.t[2].state == PLAY_T_SHOWING &&
              st.t[3].state == PLAY_T_SHOWING,
          "at +2 s: CAM2 has nothing yet (%d %d %d %d)", st.t[0].state, st.t[1].state, st.t[2].state, st.t[3].state);
    CHECK(g_dec[3].sub && g_dec[3].codec == VG_CODEC_H264 && g_dec[1].opens == 0, "CAM4's sub-stream decoder");
    advance(p, 5000);
    int worst = 0;
    for (int k = 0; k < 20; ++k) {
        advance(p, 100);
        st = status(p);
        for (int i = 0; i < 4; ++i) {
            sent_t l = last(i);
            long long lag = (long long)st.pos_us - (long long)l.pts;
            if (lag < 0 || lag > 80000) ++worst;
        }
    }
    CHECK(worst == 0, "every camera's newest picture within two pictures behind the clock (%d times not)", worst);
    CHECK(st.t[1].state == PLAY_T_SHOWING && g_dec[1].codec == VG_CODEC_H265, "CAM2 from +5 s, H.265");
    /* The end of CAM2 (+125 s) and CAM1's gap at the same time: the
     * others go on, no jump. */
    play_seek(p, T0 + 59 * S);
    advance(p, 3500);
    st = status(p);
    CHECK(st.t[0].state == PLAY_T_NONE && st.t[2].state == PLAY_T_SHOWING && st.pos_us > T0 + 62 * S &&
              st.pos_us < T0 + 63 * S,
          "CAM1 in its gap, the clock goes on with the others (+%.2f s)", (double)(st.pos_us - T0) / 1e6);
    play_stop(p);
    for (int i = 0; i < 4; ++i) CHECK(g_dec[i].closes >= 1, "slot %d closed", i);
}

/* ---- steps, a decoder that cannot be had -------------------------------------------------- */

static void test_steps(play_t *p)
{
    play_track_t tr[1] = { { 3, 0 } };
    forget();
    uint64_t at = T0 + 40 * S + 500000;
    CHECK(play_start(p, tr, 1, at, PLAY_Q, 1) == 0, "start paused");
    WAIT_FOR(p, last(0).pts + 40000 > at);
    sent_t a = last(0);
    for (int k = 1; k <= 3; ++k) {
        play_step(p, 1);
        WAIT_FOR(p, last(0).pts > a.pts + (uint64_t)(k - 1) * 40000);
    }
    sent_t b = last(0);
    play_status_t st = status(p);
    CHECK(b.pts == a.pts + 3 * 40000 && st.paused && st.pos_us == b.pts, "three steps forward: +%lld us",
          (long long)(b.pts - a.pts));
    forget();
    play_step(p, -1);
    WAIT_FOR(p, last(0).pts + 40000 >= b.pts && count(0) > 0);
    settle(p);
    pthread_mutex_lock(&g_mu);
    sent_t f = g_dec[0].n ? g_dec[0].au[0] : (sent_t){ 0, 0, 0 };
    pthread_mutex_unlock(&g_mu);
    sent_t c = last(0);
    CHECK(f.key && f.pts == T0 + 40 * S && c.pts == b.pts - 40000, "a step back: from the keyframe, to %+lld us",
          (long long)(c.pts - b.pts));
    /* The picture again (a still while paused): the same GOP once more. */
    forget();
    play_redecode(p);
    WAIT_FOR(p, last(0).pts == c.pts);
    CHECK(last(0).pts == c.pts && count(0) > 1, "decoded again up to the same picture");
    play_stop(p);

    /* No decoder: said so, asked for again. */
    pthread_mutex_lock(&g_mu);
    g_refuse = 1;
    int opens = g_dec[0].opens;
    pthread_mutex_unlock(&g_mu);
    forget();
    CHECK(play_start(p, tr, 1, T0 + 50 * S, PLAY_Q, 0) == 0, "start");
    advance(p, 500);
    st = status(p);
    CHECK(st.t[0].state == PLAY_T_NODEC && count(0) == 0, "no decoder: said (%d)", st.t[0].state);
    pthread_mutex_lock(&g_mu);
    g_refuse = 0;
    pthread_mutex_unlock(&g_mu);
    advance(p, 3000);
    st = status(p);
    CHECK(st.t[0].state == PLAY_T_SHOWING && g_dec[0].opens == opens + 1 && count(0) > 0,
          "a decoder at the next keyframe after the retry (%d)", st.t[0].state);
    play_stop(p);
}

/* ---- the recorded sound ------------------------------------------------------------------ */

static void test_audio(play_t *p)
{
    rec_plan_t pl;
    vg_audio_info_t ai;
    CHECK(rec_q_plan(&g_pool, 5, 0, T0 + 5 * S, T0 + 6 * S, 1, 0, &pl) == 0 && pl.init &&
              mp4_init_audio_info(pl.init, pl.init_len, &ai) == 0 && ai.codec == VG_AUDIO_PCMA && ai.rate == 8000 &&
              ai.channels == 1,
          "CAM5's init has its sound: G.711 A-law 8 kHz mono");
    rec_plan_free(&pl);
    play_track_t tr[2] = { { 1, 0 }, { 5, 0 } };
    memset(g_aud, 0, sizeof g_aud);
    CHECK(play_start(p, tr, 2, T0 + 10 * S, PLAY_Q, 1) == 0, "CAM1 and CAM5, paused");
    WAIT_FOR(p, count(1) > 0);
    settle(p);
    CHECK(g_aud[1].n == 0, "paused: nothing heard");
    play_pause(p, 0);
    advance(p, 2000);
    play_status_t st = status(p);
    pthread_mutex_lock(&g_mu);
    int n = g_aud[1].n, order = g_aud[1].order, bad = g_aud[1].bad, n0 = g_aud[0].n;
    uint64_t first = g_aud[1].first, last = g_aud[1].last;
    unsigned codec = g_aud[1].codec;
    pthread_mutex_unlock(&g_mu);
    CHECK(st.t[1].acodec == VG_AUDIO_PCMA && st.t[0].acodec == VG_AUDIO_NONE, "the status says which track has sound");
    CHECK(n >= 90 && n <= 110 && order && !bad && codec == VG_AUDIO_PCMA && n0 == 0,
          "1x for 2 s: %d frames of 20 ms, in order %d, from CAM5 only", n, order);
    CHECK(first >= T0 + 10 * S - 20000 && first <= T0 + 10 * S + 40000 && last <= st.pos_us && last + 100000 > st.pos_us,
          "the sound on the clock: from %+lld us, the last %lld us behind", (long long)(first - (T0 + 10 * S)),
          (long long)(st.pos_us - last));
    play_set_speed(p, 2 * PLAY_Q);
    settle(p);
    pthread_mutex_lock(&g_mu);
    int breaks = g_aud[1].breaks;
    n = g_aud[1].n;
    pthread_mutex_unlock(&g_mu);
    advance(p, 1000);
    CHECK(breaks >= 1 && g_aud[1].n == n, "2x: the sound broke off, nothing more heard (%d breaks)", breaks);
    play_set_speed(p, PLAY_Q);
    advance(p, 1000);
    CHECK(g_aud[1].n > n + 30, "1x again: heard again");
    play_stop(p);
}

/* ---- several targets: a view, one gone offline -------------------------------------------- */

static rec_pool_t g_ta, g_tb, g_view;
static rec_pool_t *const g_members[2] = { &g_ta, &g_tb };
static rec_pool_t *view_get(void) { return &g_view; }

static void test_offline(const char *work)
{
    char da[500], db[500];
    snprintf(da, sizeof da, "%s/ta", work);
    snprintf(db, sizeof db, "%s/tb", work);
    rm_rf(da);
    rm_rf(db);
    rec_pool_init(&g_ta);
    rec_pool_init(&g_tb);
    rec_pool_cfg_t ca = pool_cfg(da, 4, 32), cb = pool_cfg(db, 4, 32);
    CHECK(mount_full(&g_ta, &ca) == 0 && mount_full(&g_tb, &cb) == 0, "two targets");
    /* CAM6: its first half on target A, the rest on B. */
    record(&g_ta, &g_h264, 5, T0, 30);
    rec_pool_close_stream(&g_ta, 5, 0);
    record(&g_tb, &g_h264, 5, T0 + 30 * S, 30);
    rec_pool_close_stream(&g_tb, 5, 0);
    rec_pool_init(&g_view);
    g_view.members = g_members;
    g_view.n_members = 2;

    play_t *p = play_new(view_get, &k_ops);
    play_track_t tr[1] = { { 6, 0 } };
    forget();
    CHECK(play_start(p, tr, 1, T0 + 40 * S, PLAY_Q, 1) == 0, "CAM6 at +40 s, on B");
    WAIT_FOR(p, last(0).pts + 40000 > T0 + 40 * S);
    CHECK(last(0).pts <= T0 + 40 * S && last(0).pts + 40000 > T0 + 40 * S, "read from target B through the view");
    play_seek(p, T0 + 10 * S);
    WAIT_FOR(p, last(0).pts >= T0 + 10 * S - 40000 && last(0).pts <= T0 + 10 * S);
    CHECK(last(0).pts <= T0 + 10 * S && last(0).pts + 40000 > T0 + 10 * S, "+10 s: from target A");
    /* A unplugged: its video is not read, the tile says so, and played the
     * clock goes on to B's. */
    rec_pool_offline(&g_ta, "unplugged");
    forget();
    play_seek(p, T0 + 10 * S);
    settle(p);
    play_status_t st = status(p);
    CHECK(st.t[0].state == PLAY_T_OFFLINE && count(0) == 0, "A offline: the tile says disk offline (%d)",
          st.t[0].state);
    play_pause(p, 0);
    advance(p, 300);
    st = status(p);
    CHECK(st.pos_us >= T0 + 30 * S && last(0).pts >= T0 + 30 * S && st.gap_to_us >= T0 + 30 * S,
          "played: on to B's video at +30 s (+%.1f s)", (double)(st.pos_us - T0) / 1e6);
    play_free(p);
    rec_pool_free(&g_view);
    rec_pool_unmount(&g_tb);
    rec_pool_free(&g_ta);
    rec_pool_free(&g_tb);
    rm_rf(da);
    rm_rf(db);
}

/* ---- Auto: the sub-stream where it has video, else the main one ---------------------------- */

static rec_pool_t g_ap;
static rec_pool_t *auto_get(void) { return &g_ap; }

/* CAM7 main H.265 T0..+60 s; its sub-stream H.264 +10..+20 s, one
 * keyframe at +40 s (a 40 ms span: Record Mode on and off at once), and
 * +70..+80 s, after the main stream ended. */
static void test_auto(const char *work)
{
    char d[500];
    snprintf(d, sizeof d, "%s/auto", work);
    rm_rf(d);
    rec_pool_init(&g_ap);
    rec_pool_cfg_t cfg = pool_cfg(d, 4, 48);
    CHECK(mount_full(&g_ap, &cfg) == 0, "a pool for Auto");
    record(&g_ap, &g_h265, 6, T0, 60);
    record_s(&g_ap, &g_h264, 6, 1, T0 + 10 * S, 10);
    rec_pool_break(&g_ap, 6, 1);
    feed_s(&g_ap, &g_h264, 0, 6, 1, T0 + 40 * S);
    rec_pool_break(&g_ap, 6, 1);
    record_s(&g_ap, &g_h264, 6, 1, T0 + 70 * S, 10);
    rec_pool_tick(&g_ap, (time_t)((T0 + 81 * S) / S), T0 + 81 * S);
    rec_pool_close_stream(&g_ap, 6, 0);
    rec_pool_close_stream(&g_ap, 6, 1);
    rec_pool_flush(&g_ap);

    /* The choice, forward and back, and where it changes. */
    static const struct { uint64_t at; int dir, want; uint64_t bound; const char *what; } k[] = {
        { T0 + 5 * S, 1, 0, T0 + 10 * S, "+5 s: main until the sub-stream's +10 s" },
        { T0 + 10 * S, 1, 1, 0, "+10 s: the sub-stream from its start" },
        { T0 + 15 * S, 1, 1, 0, "+15 s: the sub-stream, to its end" },
        { T0 + 25 * S, 1, 0, T0 + 40 * S, "+25 s: main until the 40 ms span" },
        { T0 + 40 * S, 1, 1, T0 + 40 * S + 40000, "+40 s: the 40 ms span, 40 ms of it" },
        { T0 + 41 * S, 1, 0, T0 + 70 * S, "+41 s: main again, until +70 s" },
        { T0 + 65 * S, 1, 1, T0 + 80 * S, "+65 s, nothing: the sub-stream's +70 s comes first" },
        { T0 + 90 * S, 1, -1, 0, "+90 s: nothing on" },
        { T0 + 15 * S, -1, 1, T0 + 10 * S, "back from +15 s: the sub-stream to +10 s" },
        { T0 + 25 * S, -1, 0, T0 + 20 * S, "back from +25 s: main to the sub-stream's end" },
        { T0 + 65 * S, -1, 0, T0 + 40 * S + 40000, "back from +65 s: main (it ended last) to the 40 ms span" },
        { T0 + 90 * S, -1, 1, T0 + 70 * S, "back from +90 s: the sub-stream, recorded last" },
    };
    for (size_t i = 0; i < sizeof k / sizeof k[0]; ++i) {
        uint64_t b = 0;
        int got = rec_q_auto(&g_ap, 7, k[i].at, k[i].dir, &b);
        int bok = k[i].want < 0 || !k[i].bound || (b + 1000 >= k[i].bound && b <= k[i].bound + 1000);
        if (k[i].want == 1 && !k[i].bound) bok = b >= T0 + 20 * S - 1000 && b <= T0 + 20 * S + 1000;
        CHECK(got == k[i].want && bok, "Auto %s (%d, to +%.3f s)", k[i].what, got, b > T0 ? (double)(b - T0) / 1e6 : 0);
    }
    rec_span_t *sp;
    int n = rec_q_spans(&g_ap, 7, REC_AUTO, T0 - 10 * S, T0 + 100 * S, &sp);
    CHECK(n == 2 && sp[0].from_us == T0 && sp[0].to_us >= T0 + 60 * S - 1000 && sp[1].from_us == T0 + 70 * S &&
              sp[1].to_us >= T0 + 80 * S - 1000,
          "the spans Auto plays: both streams' joined (%d)", n);
    free(sp);

    /* Played: main, over to the sub-stream at +10 s and back at +20 s. */
    play_t *p = play_new(auto_get, &k_ops);
    play_track_t tr[1] = { { 7, PLAY_AUTO } };
    forget();
    int opens = g_dec[0].opens;
    CHECK(play_start(p, tr, 1, T0 + 8 * S, PLAY_Q, 0) == 0, "Auto from +8 s");
    advance(p, 1000);
    play_status_t st = status(p);
    CHECK(st.t[0].state == PLAY_T_SHOWING && !st.t[0].sub && !last(0).sub && g_dec[0].codec == VG_CODEC_H265 &&
              st.t[0].tr.stream == PLAY_AUTO,
          "+9 s: the main stream (sub %d, codec %d)", st.t[0].sub, g_dec[0].codec);
    advance(p, 2500);
    st = status(p);
    sent_t l = last(0);
    CHECK(st.t[0].sub && l.sub && l.pts >= T0 + 10 * S && g_dec[0].codec == VG_CODEC_H264 && g_dec[0].opens > opens + 1,
          "played on past +10 s: the sub-stream, its decoder opened for it (+%.2f s, %d opens)",
          (double)(l.pts - T0) / 1e6, g_dec[0].opens - opens);
    pthread_mutex_lock(&g_mu);
    int order = 1, wrong = 0;
    for (int i = 0; i < g_dec[0].n; ++i) {
        const sent_t *a = &g_dec[0].au[i];
        if (a->sub != (a->pts >= T0 + 10 * S && a->pts < T0 + 20 * S)) ++wrong;
        if (i && a->pts <= g_dec[0].au[i - 1].pts) order = 0;
    }
    pthread_mutex_unlock(&g_mu);
    CHECK(!wrong && order, "each picture of the stream recorded at its time (%d not), in order %d", wrong, order);
    play_seek(p, T0 + 19 * S);
    advance(p, 2000);
    st = status(p);
    l = last(0);
    CHECK(!st.t[0].sub && !l.sub && l.pts >= T0 + 20 * S && g_dec[0].codec == VG_CODEC_H265,
          "past the sub-stream's end at +20 s: the main stream again (+%.2f s)", (double)(l.pts - T0) / 1e6);
    /* The 40 ms span: its picture, then the main stream on. */
    play_seek(p, T0 + 39 * S);
    advance(p, 2500);
    st = status(p);
    l = last(0);
    CHECK(st.t[0].state == PLAY_T_SHOWING && !l.sub && l.pts >= T0 + 41 * S,
          "over the 40 ms span: the main stream on after it (+%.2f s)", (double)(l.pts - T0) / 1e6);
    /* The main stream's end at +60 s: on to the sub-stream's +70 s. */
    play_seek(p, T0 + 59 * S);
    advance(p, 3000);
    st = status(p);
    l = last(0);
    CHECK(st.pos_us >= T0 + 70 * S && l.sub && l.pts >= T0 + 70 * S && st.t[0].sub,
          "the main stream's end: on to the sub-stream's video at +70 s (+%.2f s)", (double)(st.pos_us - T0) / 1e6);
    /* Seeking into the main stream only / the sub-stream: each at once. */
    forget();
    play_seek(p, T0 + 30 * S);
    WAIT_FOR(p, count(0) && last(0).pts + 40000 > T0 + 30 * S);
    CHECK(!last(0).sub && status(p).t[0].state != PLAY_T_NONE, "a seek to +30 s: the main stream at once");
    forget();
    play_seek(p, T0 + 15 * S);
    WAIT_FOR(p, count(0) && last(0).pts + 40000 > T0 + 15 * S);
    CHECK(last(0).sub, "a seek to +15 s: the sub-stream at once");
    /* Backwards (keyframes) from +25 s: main, then the sub-stream's below +20 s. */
    CHECK(play_start(p, tr, 1, T0 + 25 * S, -8 * PLAY_Q, 0) == 0, "Auto at -8x from +25 s");
    settle(p);
    forget();
    advance(p, 1000);
    pthread_mutex_lock(&g_mu);
    wrong = 0;
    int subs = 0;
    for (int i = 0; i < g_dec[0].n; ++i) {
        const sent_t *a = &g_dec[0].au[i];
        if (a->sub != (a->pts >= T0 + 10 * S && a->pts < T0 + 20 * S)) ++wrong;
        subs += a->sub;
    }
    n = g_dec[0].n;
    pthread_mutex_unlock(&g_mu);
    CHECK(n >= 4 && subs >= 2 && !wrong, "backwards: into the sub-stream below +20 s (%d keyframes, %d sub, %d wrong)",
          n, subs, wrong);
    play_free(p);
    rec_pool_unmount(&g_ap);
    rec_pool_free(&g_ap);
    rm_rf(d);
}

/* Auto over a view whose sub-stream is on a target of its own, gone
 * offline: the main stream, which can be read, not the sub-stream's
 * video the timeline still shows. */
static rec_pool_t g_oa, g_ob, g_ov;
static rec_pool_t *const g_omembers[2] = { &g_oa, &g_ob };

static void test_auto_offline(const char *work)
{
    char da[500], db[500];
    snprintf(da, sizeof da, "%s/aoa", work);
    snprintf(db, sizeof db, "%s/aob", work);
    rm_rf(da);
    rm_rf(db);
    rec_pool_init(&g_oa);
    rec_pool_init(&g_ob);
    rec_pool_cfg_t ca = pool_cfg(da, 4, 32), cb = pool_cfg(db, 4, 32);
    CHECK(mount_full(&g_oa, &ca) == 0 && mount_full(&g_ob, &cb) == 0, "two targets for Auto");
    record(&g_oa, &g_h265, 7, T0, 30);                  /* CAM8 main on A */
    rec_pool_close_stream(&g_oa, 7, 0);
    record_s(&g_ob, &g_h264, 7, 1, T0, 30);             /* its sub-stream on B */
    rec_pool_close_stream(&g_ob, 7, 1);
    rec_pool_flush(&g_oa);
    rec_pool_flush(&g_ob);
    rec_pool_init(&g_ov);
    g_ov.members = g_omembers;
    g_ov.n_members = 2;
    uint64_t b = 0;
    int got = rec_q_auto(&g_ov, 8, T0 + 10 * S, 1, &b);
    CHECK(got == 1, "Auto at +10 s, both online: the sub-stream (%d)", got);
    got = rec_q_auto(&g_ov, 8, T0 + 10 * S, -1, &b);
    CHECK(got == 1, "Auto back from +10 s, both online: the sub-stream (%d)", got);
    rec_pool_offline(&g_ob, "unplugged");
    got = rec_q_auto(&g_ov, 8, T0 + 10 * S, 1, &b);
    CHECK(got == 0, "the sub-stream's target offline: Auto plays the main stream (%d)", got);
    got = rec_q_auto(&g_ov, 8, T0 + 10 * S, -1, &b);
    CHECK(got == 0, "the same, back (%d)", got);
    rec_span_t *sp;
    int n = rec_q_spans(&g_ov, 8, 1, T0 - S, T0 + 40 * S, &sp);
    CHECK(n == 1, "the timeline still shows the offline sub-stream (%d)", n);
    free(sp);
    rec_pool_offline(&g_oa, "unplugged");
    got = rec_q_auto(&g_ov, 8, T0 + 10 * S, 1, &b);
    CHECK(got < 0, "both offline: nothing Auto can play (%d)", got);
    rec_pool_free(&g_ov);
    rec_pool_free(&g_oa);
    rec_pool_free(&g_ob);
    rm_rf(da);
    rm_rf(db);
}

/* Auto with the sub-stream starting inside a main-stream fragment (its
 * first keyframe between two of the main stream's): the main stream's
 * pictures stop where the sub-stream's start, none after them. */
static rec_pool_t g_up;
static rec_pool_t *unal_get(void) { return &g_up; }

static void test_auto_unaligned(const char *work)
{
    char d[500];
    snprintf(d, sizeof d, "%s/aun", work);
    rm_rf(d);
    rec_pool_init(&g_up);
    rec_pool_cfg_t cfg = pool_cfg(d, 4, 32);
    CHECK(mount_full(&g_up, &cfg) == 0, "a pool for Auto, unaligned");
    const uint64_t sub0 = T0 + 10 * S + 520000;
    record(&g_up, &g_h265, 8, T0, 30);                  /* CAM9 main */
    record_s(&g_up, &g_h264, 8, 1, sub0, 5);            /* its sub-stream from +10.52 s */
    rec_pool_tick(&g_up, (time_t)((T0 + 31 * S) / S), T0 + 31 * S);
    rec_pool_close_stream(&g_up, 8, 0);
    rec_pool_close_stream(&g_up, 8, 1);
    rec_pool_flush(&g_up);
    play_t *p = play_new(unal_get, &k_ops);
    play_track_t tr[1] = { { 9, PLAY_AUTO } };
    forget();
    CHECK(play_start(p, tr, 1, T0 + 8 * S, PLAY_Q, 0) == 0, "Auto from +8 s, the sub-stream from +10.52 s");
    advance(p, 4500);
    pthread_mutex_lock(&g_mu);
    int back = 0, late = 0, subs = 0;
    for (int i = 0; i < g_dec[0].n; ++i) {
        const sent_t *a = &g_dec[0].au[i];
        if (i && a->pts < g_dec[0].au[i - 1].pts) ++back;
        if (!a->sub && a->pts >= sub0 && a->pts < sub0 + 5 * S) ++late;
        subs += a->sub;
    }
    int n = g_dec[0].n;
    pthread_mutex_unlock(&g_mu);
    CHECK(n > 50 && subs > 10 && !back && !late,
          "over to the sub-stream mid-fragment: in order (%d back), no main picture past +10.52 s (%d), %d of %d sub",
          back, late, subs, n);
    play_free(p);
    rec_pool_unmount(&g_up);
    rec_pool_free(&g_up);
    rm_rf(d);
}

int main(int argc, char **argv)
{
    g_data = argc > 1 ? argv[1] : "tests/data";
    char work[400];
    snprintf(work, sizeof work, "%s", argc > 2 ? argv[2] : "/tmp/vigil-test-play");
    mkdir(work, 0755);
    setenv("TZ", "UTC", 1);
    tzset();
    clip_load(&g_h264, "testsrc_640x360.h264", VG_CODEC_H264);
    clip_load(&g_h265, "testsrc_640x360.h265", VG_CODEC_H265);
    char dir[500];
    snprintf(dir, sizeof dir, "%s/pool", work);
    fill(dir);
    test_init_track();
    play_t *p = play_new(pool_get, &k_ops);
    test_seek(p);
    test_pace(p);
    test_keyframes(p);
    test_full(p);
    test_sync(p);
    test_cap(p);
    test_steps(p);
    test_audio(p);
    test_offline(work);
    test_auto(work);
    test_auto_offline(work);
    test_auto_unaligned(work);
    play_free(p);
    rec_pool_unmount(&g_pool);
    rec_pool_free(&g_pool);
    rm_rf(dir);
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
