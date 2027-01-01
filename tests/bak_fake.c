/* SPDX-License-Identifier: GPL-3.0-or-later */
/* bak_fake.c — the made-up store of bak_fake.h. */
#define _DEFAULT_SOURCE
#include "bak_fake.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define FRAG_US 4000000ull

uint64_t bak_fake_bytes(const bak_fake_t *f, int cam, int stream, uint64_t from, uint64_t to)
{
    uint64_t b = 0;
    for (int i = 0; i < f->cam[cam][stream].n; ++i) {
        const bak_span_t *s = &f->cam[cam][stream].s[i];
        uint64_t a = s->from_us > from ? s->from_us : from, z = s->to_us < to ? s->to_us : to;
        if (z > a) b += (z - a) * f->cam[cam][stream].rate / 1000000;
    }
    return b;
}

static int days(void *user, int cam, int stream, int year, int month, uint32_t *mask)
{
    bak_fake_t *f = user;
    *mask = 0;
    for (int i = 0; i < f->cam[cam][stream].n; ++i)
        for (uint64_t t = f->cam[cam][stream].s[i].from_us; t < f->cam[cam][stream].s[i].to_us;
             t += 3600ull * 1000000) {
            time_t tt = (time_t)(t / 1000000);
            struct tm tm;
            localtime_r(&tt, &tm);
            if (tm.tm_year + 1900 == year && tm.tm_mon + 1 == month) *mask |= 1u << (tm.tm_mday - 1);
        }
    return 0;
}

static int spans(void *user, int cam, int stream, uint64_t from, uint64_t to, bak_span_t **out)
{
    bak_fake_t *f = user;
    *out = calloc(FAKE_SPANS, sizeof **out);
    if (!*out) return -1;
    int n = 0;
    for (int i = 0; i < f->cam[cam][stream].n; ++i) {
        bak_span_t s = f->cam[cam][stream].s[i];
        if (s.to_us <= from || s.from_us >= to) continue;
        if (s.from_us < from) s.from_us = from;
        if (s.to_us > to) s.to_us = to;
        s.bytes = bak_fake_bytes(f, cam, stream, s.from_us, s.to_us);
        (*out)[n++] = s;
    }
    return n;
}

static int events(void *user, int cam, unsigned types, uint64_t from, uint64_t to, bak_event_t **out)
{
    bak_fake_t *f = user;
    *out = calloc(FAKE_EVENTS, sizeof **out);
    if (!*out) return -1;
    int n = 0;
    for (int i = 0; i < f->n_ev; ++i) {
        const bak_event_t *e = &f->ev[i].e;
        if (f->ev[i].cam == cam && (!types || types & (1u << e->type)) && e->at_us >= from && e->at_us < to)
            (*out)[n++] = *e;
    }
    return n;
}

/* Fragments start every 4 s from the span's start. */
static int cut(void *user, int cam, int stream, uint64_t from, uint64_t to, uint64_t max, uint64_t *cut_us)
{
    bak_fake_t *f = user;
    *cut_us = to;
    for (uint64_t t = from + FRAG_US; t < to; t += FRAG_US)
        if (bak_fake_bytes(f, cam, stream, from, t + FRAG_US < to ? t + FRAG_US : to) > max) {
            *cut_us = t;
            break;
        }
    return 0;
}

static int export_mp4(void *user, const bak_export_t *x, bak_sink_fn fn, void *sink_user, uint64_t *end_us, char *err,
                      size_t cap)
{
    bak_fake_t *f = user;
    f->exports++;
    f->last = *x;
    if (x->layout == BAK_LAYOUT_FASTSTART && f->no_faststart) {
        snprintf(err, cap, "layout faststart: not yet");
        return BAK_ENOTSUP;
    }
    if (x->cam == f->fail_cam) {
        snprintf(err, cap, "a chunk was reused meanwhile");
        return BAK_EFAIL;
    }
    uint64_t to = x->to_us, fa = f->cam[x->cam][x->stream].format_at;
    if (fa > x->from_us && fa < to) to = fa;
    uint64_t left = bak_fake_bytes(f, x->cam, x->stream, x->from_us, to);
    char head[96];
    int hl = snprintf(head, sizeof head, "FAKE cam=%d stream=%d from=%llu to=%llu\n", x->cam, x->stream,
                      (unsigned long long)x->from_us, (unsigned long long)to);
    uint8_t buf[65536];
    for (size_t i = 0; i < sizeof buf; ++i) buf[i] = (uint8_t)(i * 7 + x->cam);
    if (left) {
        memcpy(buf, head, (size_t)hl < left ? (size_t)hl : left);
    }
    while (left) {
        size_t n = left < sizeof buf ? (size_t)left : sizeof buf;
        if (fn(sink_user, buf, n) < 0) return BAK_ESTOP;
        left -= n;
        for (size_t i = 0; i < (size_t)hl && i < sizeof buf; ++i) buf[i] = (uint8_t)(i * 7 + x->cam);
        if (f->piece_ms) {
            struct timespec ts = { 0, (long)f->piece_ms * 1000000 };
            nanosleep(&ts, NULL);
        }
    }
    *end_us = to;
    return 0;
}

/* A time-lapse: 1000 bytes for each picture there would be at 25 a second. */
static int lapse(void *user, const bak_export_t *x, double length_s, bak_lapse_t *out, char *err, size_t cap)
{
    bak_fake_t *f = user;
    double rec = (double)bak_fake_bytes(f, x->cam, x->stream, x->from_us, x->to_us) / f->cam[x->cam][x->stream].rate;
    if (!(rec > 0)) {
        snprintf(err, cap, "nothing recorded then");
        return -1;
    }
    if (x->cam == f->lapse_bad) {
        snprintf(err, cap, "too long: 24 minutes at most");
        return -1;
    }
    double speed = x->lapse > 0 ? x->lapse : rec / length_s;
    *out = (bak_lapse_t){ rec, speed, 5, rec / speed, (uint64_t)(rec / speed * 25) * 1000, 1, 25 };
    return 0;
}

bak_src_t bak_fake_src(bak_fake_t *f)
{
    return (bak_src_t){ .user = f, .days = days, .spans = spans, .events = events, .cut = cut,
                        .export_mp4 = export_mp4, .lapse = lapse };
}
