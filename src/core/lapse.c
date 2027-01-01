/* SPDX-License-Identifier: GPL-3.0-or-later */
/* lapse.c — a time-lapse of a camera's recording (lapse.h). */
#define _DEFAULT_SOURCE
#include "lapse.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define DAY_MIN 1440

static uint64_t piece_us(const rec_piece_t *x) { return x->chunk_start_us + (uint64_t)x->t_ms * 1000; }

int lapse_hours_parse(const char *s, int *a, int *b)
{
    *a = *b = 0;
    if (!s || !s[0]) return 0;
    int h1, m1, h2, m2, used = 0;
    if (sscanf(s, "%2d:%2d-%2d:%2d%n", &h1, &m1, &h2, &m2, &used) != 4 || s[used] || h1 < 0 || h1 > 23 || m1 < 0 ||
        m1 > 59 || h2 < 0 || h2 > 24 || m2 < 0 || m2 > 59 || (h2 == 24 && m2))
        return -1;
    *a = h1 * 60 + m1;
    *b = (h2 * 60 + m2) % DAY_MIN;
    return 0;
}

int lapse_in_hours(uint64_t us, int a, int b)
{
    if (a == b) return 1;
    time_t t = (time_t)(us / 1000000);
    struct tm tm;
    localtime_r(&t, &tm);
    int m = tm.tm_hour * 60 + tm.tm_min;
    return a < b ? m >= a && m < b : m >= a || m < b;
}

/* How much of [from, to) is in the hours: a minute at a time over the
 * few boundaries of a day would do, but a clock change moves them; so
 * from one boundary to the next, each found on the clock. */
static uint64_t in_hours_us(uint64_t from, uint64_t to, int a, int b)
{
    if (a == b) return to > from ? to - from : 0;
    uint64_t sum = 0, t = from;
    while (t < to) {
        time_t s = (time_t)(t / 1000000);
        struct tm tm;
        localtime_r(&s, &tm);
        int m = tm.tm_hour * 60 + tm.tm_min, in = lapse_in_hours(t, a, b);
        int left = ((in ? b : a) - m + DAY_MIN) % DAY_MIN;
        if (!left) left = DAY_MIN;
        /* an hour at most: the clock may change on the way */
        if (left > 60) left = 60;
        uint64_t e = (t / 60000000 + (uint64_t)left) * 60000000;
        if (e > to) e = to;
        if (in) sum += e - t;
        t = e;
    }
    return sum;
}

/* How far apart the stream's keyframes are around `at`, s; 0 not known. */
static double key_every(rec_pool_t *p, const lapse_req_t *r, uint64_t at)
{
    rec_plan_t pl;
    if (rec_q_plan(p, r->cam, r->stream, at, at + 180000000ull, 64, 0, &pl) < 0) return 0;
    uint64_t first = 0, last = 0;
    int n = 0;
    for (int i = 0; i < pl.n; ++i) {
        if (!pl.p[i].key || (n && pl.p[i].gap)) {
            if (n > 1 && pl.p[i].gap) break;
            if (!pl.p[i].key) continue;
            n = 0;                                      /* a gap after the first: from here */
        }
        last = piece_us(&pl.p[i]);
        if (!n++) first = last;
    }
    rec_plan_free(&pl);
    return n > 1 ? (double)(last - first) / (n - 1) / 1e6 : 0;
}

int lapse_resolve(rec_pool_t *p, const lapse_req_t *r, lapse_info_t *in, char *err, size_t cap)
{
    memset(in, 0, sizeof *in);
    if (r->to_us <= r->from_us) {
        snprintf(err, cap, "the range ends before it starts");
        return -1;
    }
    if (r->speed > 0 ? !(r->speed >= 1 && r->speed <= LAPSE_SPEED_MAX) || (r->fps && (r->fps < LAPSE_FPS_MIN || r->fps > LAPSE_FPS))
                     : !(r->length_s >= 1 && r->length_s <= 86400) || r->fps) {
        snprintf(err, cap, "a speed (1 to %d) or a length (1 s and more) is needed", LAPSE_SPEED_MAX);
        return -1;
    }
    rec_span_t *sp;
    int n = rec_q_spans_online(p, r->cam, r->stream, r->from_us, r->to_us, &sp);
    int long_at = 0;
    for (int i = 0; i < n; ++i) {
        in->recorded_us += in_hours_us(sp[i].from_us, sp[i].to_us, r->day_a, r->day_b);
        if (sp[i].to_us - sp[i].from_us > sp[long_at].to_us - sp[long_at].from_us) long_at = i;
    }
    if (n > 0) in->key_s = key_every(p, r, sp[long_at].from_us);
    free(sp);
    if (n <= 0 || !in->recorded_us) {
        snprintf(err, cap, "nothing recorded then");
        return -1;
    }
    if (!(in->key_s > 0)) in->key_s = 1;
    double rec_s = (double)in->recorded_us / 1e6;
    in->speed = r->speed > 0 ? r->speed : rec_s / r->length_s;
    if (in->speed < 1) in->speed = 1;
    /* A picture is there every key_s only: slower than that at 25 a second
     * takes fewer a second, down to LAPSE_FPS_MIN. */
    double fps = floor(in->speed / in->key_s + 0.001);
    in->fps = fps >= LAPSE_FPS ? LAPSE_FPS : fps < LAPSE_FPS_MIN ? LAPSE_FPS_MIN : (unsigned)fps;
    if (r->fps) in->fps = r->fps;
    else if (in->speed / in->fps < in->key_s) in->speed = in->key_s * in->fps;
    in->step_us = (uint64_t)ceil(in->speed / in->fps * 1e6);
    /* a few more: the speed may have been rounded on its way here */
    if (rec_s * 1e6 / (double)in->step_us > LAPSE_S_MAX * in->fps + 50) {
        snprintf(err, cap, "too long: %d minutes at most", LAPSE_S_MAX / 60);
        return -1;
    }
    return 0;
}

int lapse_plan(rec_pool_t *p, const lapse_req_t *r, const lapse_info_t *in, uint64_t from_us, rec_plan_t *pl)
{
    return rec_q_plan_step(p, r->cam, r->stream, from_us > r->from_us ? from_us : r->from_us, r->to_us, in->step_us,
                           LAPSE_FRAMES_MAX, r->day_a == r->day_b ? NULL : lapse_in_hours, r->day_a, r->day_b, pl);
}

uint64_t lapse_bytes(rec_pool_t *p, const rec_plan_t *pl)
{
    enum { LOOK = 16 };
    uint64_t sum = 0;
    int n = 0;
    for (int k = 0; k < LOOK && k < pl->n; ++k) {
        const rec_piece_t *x = &pl->p[pl->n <= LOOK ? k : (int)((long long)k * pl->n / LOOK)];
        uint32_t sz;
        if (rec_q_key_size(p, x, &sz) == 0) sum += sz, ++n;
    }
    return n ? sum / (unsigned)n * (unsigned)pl->n + (unsigned)pl->n * 16u + 2048 : 0;
}

int lapse_look(rec_pool_t *p, const lapse_req_t *r, lapse_info_t *in, lapse_part_t *out, int max, char *err, size_t cap)
{
    if (lapse_resolve(p, r, in, err, cap) < 0) return -1;
    int n = 0;
    for (uint64_t from = r->from_us; from;) {
        rec_plan_t pl;
        if (lapse_plan(p, r, in, from, &pl) < 0) {
            snprintf(err, cap, "cannot read the recording");
            return -1;
        }
        if (pl.n && n == max) {                 /* not the whole of it, so none */
            rec_plan_free(&pl);
            snprintf(err, cap, "more than %d files: choose fewer days", max);
            return -1;
        }
        if (pl.n)
            out[n++] = (lapse_part_t){ from, pl.next_us ? pl.next_us : r->to_us, lapse_bytes(p, &pl), pl.n, pl.width, pl.height };
        from = pl.next_us > from ? pl.next_us : 0;
        rec_plan_free(&pl);
    }
    if (!n) snprintf(err, cap, "nothing recorded then");
    return n ? n : -1;
}

/* The parameter sets of pl's number `ps`, each after its length, as they
 * go before a picture in the file. */
static int sets_of(const rec_plan_t *pl, int ps, mp4_buf_t *b)
{
    mp4_track_t t;
    b->len = 0;
    if (mp4_init_track(ps ? pl->alt[ps - 1].init : pl->init, ps ? pl->alt[ps - 1].len : pl->init_len, &t) < 0) return -1;
    for (int i = 0; i < t.n_ps; ++i) {
        mp4_u32(b, (uint32_t)t.ps_len[i]);
        mp4_put(b, t.ps[i], t.ps_len[i]);
    }
    return b->err ? -1 : 0;
}

int lapse_send(rec_pool_t *p, const rec_plan_t *pl, unsigned fps, uint64_t max_bytes, uint64_t *next_us, rec_sink_fn fn,
               void *user)
{
    *next_us = 0;
    if (!pl->n || !pl->init) return -1;
    uint32_t *size = malloc((size_t)pl->n * sizeof *size);
    uint64_t *off = malloc((size_t)pl->n * sizeof *off);
    mp4_buf_t b = { 0 }, sets = { 0 };
    int rc = -1, n = 0, ps = -1;
    if (!size || !off) goto out;
    mp4_movie_ftyp(&b);
    if (b.err || fn(user, b.p, b.len) < 0) goto out;
    uint64_t at = b.len;
    for (int i = 0; i < pl->n; ++i) {
        rec_frag_data_t d;
        if (rec_q_read(p, &pl->p[i], 1, &d) < 0) continue;      /* overwritten meanwhile */
        mp4_sample_t s;
        mp4_moof_sample(d.buf, &d.m, 0, &s);
        if (s.flags & 0x10000 || !s.size) {                     /* no keyframe */
            rec_frag_data_free(&d);
            continue;
        }
        /* Parameter sets that change on the way go with every picture, so
         * each decodes with its own; else the index has them. */
        if (pl->n_alt && pl->p[i].ps != ps && sets_of(pl, ps = pl->p[i].ps, &sets) < 0) {
            rec_frag_data_free(&d);
            goto out;
        }
        uint32_t sz = s.size + (uint32_t)sets.len;
        if (max_bytes && n && at + sz + (uint64_t)n * 16 + 4096 + pl->init_len > max_bytes) {
            *next_us = piece_us(&pl->p[i]);
            rec_frag_data_free(&d);
            break;
        }
        uint32_t l = sz + 8;
        uint8_t h[8] = { (uint8_t)(l >> 24), (uint8_t)(l >> 16), (uint8_t)(l >> 8), (uint8_t)l, 'm', 'd', 'a', 't' };
        int bad = fn(user, h, 8) < 0 || (sets.len && fn(user, sets.p, sets.len) < 0) || fn(user, d.buf + d.data_at, s.size) < 0;
        rec_frag_data_free(&d);
        if (bad) goto out;
        size[n] = sz;
        off[n++] = at + 8;
        at += l;
    }
    b.len = 0;
    if (n && mp4_movie_index(pl->init, pl->init_len, MP4_TIMESCALE / fps, size, off, (uint32_t)n, &b) == 0)
        rc = fn(user, b.p, b.len);
out:
    mp4_buf_free(&b);
    mp4_buf_free(&sets);
    free(size);
    free(off);
    return rc;
}
