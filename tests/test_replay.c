/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_replay.c — recordings read back for a sender (rec_replay.h), the
 * RTSP server's playback: a pool filled with the test clips (rec_fill.h),
 * with a gap and chunk boundaries, read forward and back. A start inside
 * video lands on the keyframe at or before it, inside a gap on the next
 * video (forward) or the last before it (back); every picture comes once
 * and in order, the gap is said where it is; keyframes only keep their
 * distance; reverse keyframes and reverse GOPs (each GOP in its own
 * order) cover what forward did; the sound comes merged in by time; the
 * end of what is recorded is "nothing now" until more is recorded.
 *
 *   test_replay DATA_DIR [WORK_DIR]
 */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "rec_read.h"
#include "rec_replay.h"
#include "rec_fill.h"

static int g_fail, g_checks;
#define CHECK(cond, ...) do { ++g_checks; if (!(cond)) { ++g_fail; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

#define S 1000000ull

static rec_pool_t g_pool;
static rec_pool_t *pool_get(void) { return &g_pool; }

/* CAM1 H.264: T0..+60 s, a gap, +90..+150 s
 * CAM2 H.264 with G.711 sound: T0..+40 s
 * CAM3 H.265: T0..+30 s
 * CAM4 H.264: T0..+10 s, left open (more recorded during the test) */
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
    static const vg_audio_info_t alaw = { .codec = VG_AUDIO_PCMA, .rate = 8000, .channels = 1 };
    uint8_t af[160];
    uint64_t tv = T0, ta = T0, end = T0 + 40 * S;
    for (int vi = 0, k = 0; tv < end || ta < end;) {
        if (tv <= ta && tv < end) {
            feed(&g_pool, &g_h264, vi++, 1, tv);
            if (vi % 25 == 0) rec_pool_tick(&g_pool, (time_t)(tv / S), tv);
            tv += FRAME;
        } else {
            memset(af, k++ & 0xFF, sizeof af);
            rec_aframe_t a = { .cam = 1, .stream = 0, .info = alaw, .pts_us = ta, .samples = 160, .data = af,
                               .len = sizeof af };
            rec_pool_put_audio(&g_pool, &a);
            ta += 20000;
        }
    }
    record(&g_pool, &g_h265, 2, T0, 30);
    record(&g_pool, &g_h264, 3, T0, 10);
    rec_pool_tick(&g_pool, (time_t)((T0 + 151 * S) / S), T0 + 151 * S);
    rec_pool_close_stream(&g_pool, 0, 0);
    rec_pool_close_stream(&g_pool, 1, 0);
    rec_pool_close_stream(&g_pool, 2, 0);
    rec_pool_flush(&g_pool);
}

typedef struct {
    int      n, keys, audio, gaps, discs, back, bad, fmt_changes;
    uint64_t first, last, gap_at, first_audio;
    int      first_key, first_disc;
    unsigned fmt;
} walk_t;

/* Read up to `max` units (0: all there are now). */
static walk_t walk(rr_t *r, int max, int dir)
{
    walk_t w;
    memset(&w, 0, sizeof w);
    rr_unit_t u;
    uint64_t prev = 0;
    while ((!max || w.n + w.audio < max) && rr_next(r, &u) == 1) {
        if (u.audio) {
            if (!w.audio) w.first_audio = u.t_us;
            ++w.audio;
            if (u.t_us + 40000 < prev) ++w.back;
            continue;
        }
        if (!w.n) {
            w.first = u.t_us;
            w.first_key = u.key;
            w.first_disc = u.disc;
            w.fmt = u.fmt;
        } else if (dir > 0 ? u.t_us <= prev : u.t_us >= prev) {
            ++w.back;
        }
        if (u.fmt != w.fmt) ++w.fmt_changes;
        w.fmt = u.fmt;
        /* Annex-B, with its parameter sets before a keyframe */
        if (u.len < 5 || memcmp(u.data, "\0\0\0\1", 4)) ++w.bad;
        if (u.key && (u.data[4] & 0x1F) != 7 && ((u.data[4] >> 1) & 0x3F) != 32) ++w.bad;
        if (u.gap_before) {
            ++w.gaps;
            w.gap_at = u.t_us;
        }
        w.discs += u.disc;
        w.keys += u.key;
        w.last = u.t_us;
        prev = u.t_us;
        ++w.n;
    }
    return w;
}

static double rel(uint64_t t) { return ((double)t - (double)T0) / 1e6; }

static void test_forward(void)
{
    rr_t *r = rr_open(pool_get, 1, 0, RR_FWD, T0 + 30 * S + 500000, 0, 0);
    walk_t w = walk(r, 0, 1);
    CHECK(w.first_key && w.first <= T0 + 30 * S + 500000 && w.first + 5 * S > T0 + 30 * S,
          "from +30.5 s: the keyframe at or before it (+%.2f s)", rel(w.first));
    CHECK(w.first_disc && w.discs == 1, "the first is a discontinuity, nothing else (%d)", w.discs);
    CHECK(!w.back && !w.bad, "in order (%d back), Annex-B with parameter sets (%d bad)", w.back, w.bad);
    CHECK(w.gaps == 1 && w.gap_at >= T0 + 90 * S && w.gap_at < T0 + 90 * S + 40000,
          "one gap, said at +%.2f s", rel(w.gap_at));
    uint64_t want = (uint64_t)((T0 + 60 * S - w.first) / FRAME + 60 * 25);
    CHECK(w.n >= (int)want - 2 && w.n <= (int)want + 2 && w.last + 2 * FRAME > T0 + 150 * S,
          "every picture to the end: %d of %d, the last +%.2f s", w.n, (int)want, rel(w.last));
    rr_unit_t u;
    CHECK(rr_next(r, &u) == 0, "then nothing (for now)");
    const rr_format_t *f = rr_format(r);
    CHECK(f && f->codec == VG_CODEC_H264 && f->n_ps == 2 && f->si.width == 640 && f->si.height == 360 &&
              f->ai.codec == VG_AUDIO_NONE,
          "its format: H.264 640x360, two parameter sets, no sound");
    rr_close(r);

    r = rr_open(pool_get, 1, 0, RR_FWD, T0 + 70 * S, 0, 0);
    w = walk(r, 50, 1);
    CHECK(w.first_key && w.first >= T0 + 90 * S && w.first < T0 + 90 * S + FRAME,
          "from inside the gap: the video after it (+%.2f s)", rel(w.first));
    rr_close(r);

    r = rr_open(pool_get, 1, 0, RR_FWD, T0 + 200 * S, 0, 0);
    CHECK(rr_next(r, &u) == 0, "after everything: nothing");
    rr_close(r);

    r = rr_open(pool_get, 3, 0, RR_FWD, T0 + 10 * S, 0, 0);
    w = walk(r, 0, 1);
    f = rr_format(r);
    CHECK(w.n > 400 && !w.back && !w.bad && f && f->codec == VG_CODEC_H265 && f->n_ps == 3,
          "H.265: %d pictures, VPS, SPS and PPS before each keyframe (%d bad)", w.n, w.bad);
    rr_close(r);
}

static void test_keys(void)
{
    rr_t *r = rr_open(pool_get, 1, 0, RR_FWD_KEYS, T0, 8 * S, 0);
    rr_unit_t u;
    int n = 0, nonkey = 0, close = 0, gaps = 0;
    uint64_t prev = 0;
    while (rr_next(r, &u) == 1) {
        nonkey += !u.key;
        if (n && u.t_us < prev + 8 * S) ++close;
        gaps += u.gap_before;
        prev = u.t_us;
        ++n;
    }
    CHECK(n >= 12 && n <= 17 && !nonkey && !close && gaps == 1,
          "keyframes 8 s apart over 120 s of video: %d, %d not keyframes, %d too close, %d gap", n, nonkey, close,
          gaps);
    rr_close(r);

    r = rr_open(pool_get, 1, 0, RR_REV_KEYS, T0 + 120 * S, 0, 0);
    walk_t w = walk(r, 0, -1);
    CHECK(w.first <= T0 + 120 * S && w.first + 5 * S > T0 + 120 * S && w.keys == w.n && !w.back &&
              w.discs == w.n && w.last < T0 + 5 * S,
          "back from +120 s: keyframes from +%.2f s down to +%.2f s, %d of them", rel(w.first), rel(w.last), w.n);
    CHECK(w.gaps == 1 && w.gap_at >= T0 + 90 * S && w.gap_at < T0 + 91 * S,
          "back: the gap before +90 s said once (at +%.2f s)", rel(w.gap_at));
    rr_close(r);

    r = rr_open(pool_get, 1, 0, RR_REV_KEYS, T0 + 75 * S, 0, 0);
    w = walk(r, 3, -1);
    CHECK(w.first < T0 + 60 * S && w.first > T0 + 50 * S, "back from inside the gap: the last video before it (+%.2f s)",
          rel(w.first));
    rr_close(r);
}

static void test_rev_gops(void)
{
    /* forward from the start up to +40 s: the pictures to find back */
    rr_t *r = rr_open(pool_get, 1, 0, RR_FWD, T0, 0, 0);
    rr_unit_t u;
    int fwd = 0;
    while (rr_next(r, &u) == 1 && u.t_us <= T0 + 40 * S) ++fwd;
    rr_close(r);

    r = rr_open(pool_get, 1, 0, RR_REV_GOPS, T0 + 40 * S, 0, 0);
    int n = 0, gops = 0, in_gop_back = 0, gop_order = 0, first_not_key = 0;
    uint64_t prev = 0, gop_start = UINT64_MAX, first = 0;
    while (rr_next(r, &u) == 1) {
        if (!n) first = u.t_us;
        if (u.disc) {
            if (u.t_us >= gop_start) ++gop_order;
            gop_start = u.t_us;
            ++gops;
            first_not_key += !u.key;
        } else if (u.t_us <= prev) {
            ++in_gop_back;
        }
        prev = u.t_us;
        ++n;
    }
    CHECK(first <= T0 + 40 * S && first + 5 * S > T0 + 40 * S, "reverse GOPs from +40 s: its GOP first (+%.2f s)",
          rel(first));
    CHECK(gops >= 10 && !gop_order && !in_gop_back && !first_not_key,
          "%d GOPs, later to earlier (%d out of order), each forward (%d back), each from a keyframe (%d not)", gops,
          gop_order, in_gop_back, first_not_key);
    /* the GOP at +40 s whole: up to a fragment more than forward to +40 s */
    CHECK(n >= fwd && n <= fwd + 4 * 25, "every picture once: %d back, %d forward to +40 s", n, fwd);
    rr_close(r);
}

static void test_audio(void)
{
    rr_t *r = rr_open(pool_get, 2, 0, RR_FWD, T0 + 10 * S, 0, 1);
    walk_t w = walk(r, 0, 1);
    const rr_format_t *f = rr_format(r);
    CHECK(f && f->ai.codec == VG_AUDIO_PCMA && f->ai.rate == 8000 && f->ai.channels == 1, "CAM2's sound: G.711 A-law");
    double secs = (double)(w.last - w.first) / 1e6;
    CHECK(w.audio >= (int)(secs * 50) - 5 && w.audio <= (int)(secs * 50) + 60 && !w.back,
          "its frames merged in time order: %d frames over %.1f s of pictures (%d out of order)", w.audio, secs,
          w.back);
    CHECK(w.first_audio + 40000 >= w.first, "the sound from the first picture on (+%.3f s against +%.3f s)",
          rel(w.first_audio), rel(w.first));
    rr_close(r);
    r = rr_open(pool_get, 2, 0, RR_FWD, T0 + 10 * S, 0, 0);
    w = walk(r, 0, 1);
    CHECK(!w.audio && w.n > 600, "the sound only when asked for");
    rr_close(r);
}

static void test_probe(void)
{
    rr_format_t f;
    uint64_t at = 0;
    CHECK(rr_probe(&g_pool, 1, 0, T0 + 70 * S, 1, &f, &at) == 0 && f.codec == VG_CODEC_H264 && at >= T0 + 90 * S &&
              at < T0 + 90 * S + FRAME,
          "probe forward from the gap: the video at +90 s (+%.2f s)", rel(at));
    CHECK(rr_probe(&g_pool, 1, 0, T0 + 70 * S, -1, &f, &at) == 0 && at < T0 + 60 * S && at > T0 + 50 * S,
          "probe back from the gap: the last keyframe before it (+%.2f s)", rel(at));
    CHECK(rr_probe(&g_pool, 1, 0, T0 + 200 * S, 1, &f, &at) < 0, "probe forward after everything: none");
    CHECK(rr_probe(&g_pool, 3, 0, T0 + 5 * S, 1, &f, &at) == 0 && f.codec == VG_CODEC_H265 && f.n_ps == 3,
          "probe H.265");
    CHECK(rr_probe(&g_pool, 2, 0, T0 + 5 * S, 1, &f, &at) == 0 && f.ai.codec == VG_AUDIO_PCMA, "probe: the sound");
    CHECK(rr_probe(&g_pool, 9, 0, T0, 1, &f, &at) < 0, "a camera without recordings: none");
    {
        /* Back from the newest instant recorded (GetRecordings' sound): the
         * fragments' times are whole milliseconds, cut short, so the last one
         * can end over a millisecond before the span says (30 fps, off a
         * millisecond). */
        uint64_t t = T0 + 300 * S + 777;
        for (int i = 0; i < 30 * 6; ++i, t += 33367) {
            feed(&g_pool, &g_h264, i, 4, t);              /* camera 5 */
            if (i % 30 == 29) rec_pool_tick(&g_pool, (time_t)(t / S), t);
        }
        rec_span_t *sp = NULL;
        int n = rec_q_spans(&g_pool, 5, 0, T0 + 300 * S, T0 + 310 * S, &sp);
        uint64_t end = n > 0 ? sp[n - 1].to_us : 0;
        free(sp);
        int bad = 0;
        for (uint64_t back = 0; back < 3000 && end; back += 100)
            bad += rr_probe(&g_pool, 5, 0, end - back, -1, &f, &at) < 0;
        CHECK(end && !bad, "probe back from the newest instant recorded: found (%d of 30 not; %d spans, end +%.3f s)", bad, n,
              end ? rel(end) : 0.0);
    }
    CHECK(rr_probe(&g_pool, 1, 0, 0, 1, &f, &at) == 0 && at == T0, "probe from 0: the oldest video (+%.2f s)",
          rel(at));
}

static void test_live_edge(void)
{
    rr_t *r = rr_open(pool_get, 4, 0, RR_FWD, T0 + 5 * S, 0, 0);
    walk_t w = walk(r, 0, 1);
    CHECK(w.n > 50 && w.last < T0 + 10 * S, "CAM4 to the end of what is written: up to +%.2f s", rel(w.last));
    rr_unit_t u;
    CHECK(rr_next(r, &u) == 0, "nothing more now");
    record(&g_pool, &g_h264, 3, T0 + 10 * S, 10);
    rec_pool_flush(&g_pool);
    walk_t w2 = walk(r, 0, 1);
    CHECK(w2.n > 100 && !w2.back && w2.first > w.last && w2.first <= w.last + FRAME && !w2.gaps && !w2.discs,
          "recorded on: on from where it was (+%.2f s .. +%.2f s), no gap", rel(w2.first), rel(w2.last));
    rr_close(r);
}

int main(int argc, char **argv)
{
    g_data = argc > 1 ? argv[1] : "tests/data";
    char work[400];
    snprintf(work, sizeof work, "%s", argc > 2 ? argv[2] : "/tmp/vigil-test-replay");
    mkdir(work, 0755);
    setenv("TZ", "UTC", 1);
    tzset();
    clip_load(&g_h264, "testsrc_640x360.h264", VG_CODEC_H264);
    clip_load(&g_h265, "testsrc_640x360.h265", VG_CODEC_H265);
    char dir[500];
    snprintf(dir, sizeof dir, "%s/pool", work);
    fill(dir);
    test_forward();
    test_keys();
    test_rev_gops();
    test_audio();
    test_probe();
    test_live_edge();
    rec_pool_unmount(&g_pool);
    rec_pool_free(&g_pool);
    rm_rf(dir);
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
