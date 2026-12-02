/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rec_replay.c — a recorded stream read back as access units (rec_replay.h).
 *
 * The plan (rec_q_plan) is read a window at a time: forward, up to WINDOW
 * fragments from where the last one ended; back, the REV_WINDOW_US of
 * recording before the earliest fragment sent, widened while it holds
 * nothing. Each fragment read becomes the units it holds, the sound's
 * merged in by time, queued; rr_next hands them out one by one. */
#define _DEFAULT_SOURCE
#include <stdlib.h>
#include <string.h>

#include "mp4.h"
#include "rec_read.h"
#include "rec_replay.h"
#include "sps.h"

#define WINDOW          32                              /* fragments planned at a time, forward */
#define KEY_WINDOW      64                              /* ... keyframes only */
#define PLAN_SPAN_US    (366ull * 86400 * 1000000)
#define REV_WINDOW_US   (120ull * 1000000)
#define REV_SPAN_MAX_US (31ull * 86400 * 1000000)       /* nothing for this long before: the start */
#define PROBE_BACK_US   10000ull        /* back from a span's end: past its fragments' ms truncation */

struct rr {
    rec_pool_t *(*pool)(void);
    int         cam, stream, audio;
    rr_mode_t   mode;
    uint64_t    step;
    /* the plan's window */
    rec_plan_t  pl;
    int         pi, started;
    uint64_t    cursor, win, want;
    uint64_t    prev_end;                               /* forward: where the last fragment seen ends */
    int         have_prev, gap_pending, need_key, first;
    /* the format */
    uint8_t    *init;
    uint32_t    init_len;
    rr_format_t f;
    unsigned    fmt;
    int         fmt_ok;
    uint8_t     ps_ab[3 * (REC_PS_BYTES + 4)];
    size_t      ps_ab_len;
    /* the units of the fragment (or GOP) read last */
    rr_unit_t  *q;
    int         qn, qi, qcap;
    uint8_t    *held;                                   /* the unit handed out last: freed at the next */
    uint64_t    bytes;
};

static uint64_t piece_us(const rec_piece_t *x) { return x->chunk_start_us + (uint64_t)x->t_ms * 1000; }
static uint64_t piece_end(const rec_piece_t *x) { return piece_us(x) + (uint64_t)x->dur_ms * 1000; }
static uint64_t tick_us(int64_t tick) { return tick > 0 ? (uint64_t)tick * 100 / 9 : 0; }

int rr_format_of(const uint8_t *init, size_t len, rr_format_t *f)
{
    mp4_track_t t;
    memset(f, 0, sizeof *f);
    if (mp4_init_track(init, len, &t) < 0 || t.n_ps < 2 || t.n_ps > 3) return -1;
    int sps = t.codec == VG_CODEC_H265 ? 1 : 0;
    if (sps_parse(t.codec, t.ps[sps], t.ps_len[sps], &f->si) < 0) return -1;
    f->codec = t.codec;
    for (int i = 0; i < t.n_ps; ++i) {
        if (t.ps_len[i] > REC_PS_BYTES) return -1;
        memcpy(f->ps[i], t.ps[i], t.ps_len[i]);
        f->ps_len[i] = (uint16_t)t.ps_len[i];
    }
    f->n_ps = t.n_ps;
    if (mp4_init_audio_info(init, len, &f->ai) < 0) memset(&f->ai, 0, sizeof f->ai);
    return 0;
}

/* The plan's init segment as the format the next units are in: 0, or -1
 * when it does not parse (its video is skipped). */
static int take_format(rr_t *r, const uint8_t *init, uint32_t len)
{
    if (r->init && r->init_len == len && !memcmp(r->init, init, len)) return r->fmt_ok ? 0 : -1;
    uint8_t *copy = malloc(len);
    if (!copy) return -1;
    memcpy(copy, init, len);
    free(r->init);
    r->init = copy;
    r->init_len = len;
    rr_format_t f;
    r->fmt_ok = rr_format_of(init, len, &f) == 0;
    if (!r->fmt_ok) return -1;
    size_t at = 0;
    for (int i = 0; i < f.n_ps; ++i) {
        memcpy(r->ps_ab + at, "\0\0\0\1", 4);
        memcpy(r->ps_ab + at + 4, f.ps[i], f.ps_len[i]);
        at += 4 + f.ps_len[i];
    }
    r->ps_ab_len = at;
    r->f = f;
    ++r->fmt;
    r->need_key = 1;
    return 0;
}

static void q_clear(rr_t *r)
{
    for (int i = r->qi; i < r->qn; ++i) free(r->q[i].data);
    r->qn = r->qi = 0;
}

static rr_unit_t *q_add(rr_t *r)
{
    if (r->qn == r->qcap) {
        int cap = r->qcap ? r->qcap * 2 : 128;
        rr_unit_t *q = realloc(r->q, (size_t)cap * sizeof *q);
        if (!q) return NULL;
        r->q = q;
        r->qcap = cap;
    }
    rr_unit_t *u = &r->q[r->qn++];
    memset(u, 0, sizeof *u);
    u->fmt = r->fmt;
    return u;
}

/* A stored sample (NAL units with 4-byte lengths) as Annex-B, a keyframe
 * with the parameter sets first. 0, or -1 when its lengths do not add up. */
static int annexb(const rr_t *r, rr_unit_t *u, const uint8_t *s, uint32_t size, int key)
{
    size_t pre = key ? r->ps_ab_len : 0;
    uint8_t *d = malloc(pre + size);
    if (!d) return -1;
    memcpy(d, r->ps_ab, pre);
    memcpy(d + pre, s, size);
    for (uint32_t at = 0; at < size;) {
        uint32_t l = size - at >= 4 ? rec_be32(d + pre + at) : 0;
        if (!l || l > size - at - 4) {
            free(d);
            return -1;
        }
        memcpy(d + pre + at, "\0\0\0\1", 4);
        at += 4 + l;
    }
    u->data = d;
    u->len = pre + size;
    return 0;
}

/* Fragment x as units at the queue's end: every picture (or the first
 * only) and, with the sound asked for, its frames, in time order. The
 * first picture queued gets `disc` and `gap`. Returns the units added. */
static int read_piece(rr_t *r, const rec_piece_t *x, int first_only, int disc, int gap)
{
    rec_pool_t *pool = r->pool();
    rec_frag_data_t fd;
    if (!pool || rec_q_read(pool, x, first_only, &fd) < 0) return 0;      /* reused meanwhile: on to the next */
    r->bytes += fd.len;
    int start = r->qn, vfirst = 1;
    /* The sound first, into its own run of units; merged below. */
    int with_audio = r->audio && !first_only && r->f.ai.codec != VG_AUDIO_NONE && r->f.ai.rate && fd.m.a_n &&
                     (uint64_t)fd.m.a_data_offset + fd.m.a_data_size <= fd.len;
    int64_t tick = fd.tick;
    uint32_t at = fd.data_at;
    for (uint32_t i = 0; i < fd.n; ++i) {
        mp4_sample_t s;
        mp4_moof_sample(fd.buf, &fd.m, i, &s);
        if ((uint64_t)at + s.size > fd.len) break;
        int key = !(s.flags & 0x00010000u);
        if (key) r->need_key = 0;
        if (!r->need_key) {
            rr_unit_t *u = q_add(r);
            if (u && annexb(r, u, fd.buf + at, s.size, key) == 0) {
                u->key = key;
                u->t_us = tick_us(tick);
                u->pts_us = tick_us(tick + s.cts);
                u->dur_us = s.dur * 100 / 9;
                if (vfirst) {
                    u->disc = disc;
                    u->gap_before = gap;
                    vfirst = 0;
                }
            } else if (u) {
                --r->qn;
            }
        }
        at += s.size;
        tick += s.dur;
    }
    int nv = r->qn - start;
    if (with_audio && nv) {
        unsigned rate = r->f.ai.rate;
        uint64_t st = fd.m.a_tfdt;
        uint32_t aat = fd.m.a_data_offset;
        int a0 = r->qn;
        for (uint32_t i = 0; i < fd.m.a_n; ++i) {
            mp4_sample_t s;
            mp4_moof_audio_sample(fd.buf, &fd.m, i, &s);
            if ((uint64_t)aat + s.size > fd.len) break;
            rr_unit_t *u = q_add(r);
            uint8_t *d = u ? malloc(s.size ? s.size : 1) : NULL;
            if (!d) {
                if (u) --r->qn;
                break;
            }
            memcpy(d, fd.buf + aat, s.size);
            u->audio = 1;
            u->data = d;
            u->len = s.size;
            u->t_us = u->pts_us = x->chunk_start_us + st * 1000000 / rate;
            u->samples = s.dur;
            u->dur_us = (uint32_t)((uint64_t)s.dur * 1000000 / rate);
            aat += s.size;
            st += s.dur;
        }
        /* Merge the two runs by time, pictures first at a tie. */
        int na = r->qn - a0, n = nv + na;
        rr_unit_t *m = malloc((size_t)n * sizeof *m);
        if (m) {
            int i = start, j = a0, k = 0;
            while (i < a0 || j < r->qn)
                m[k++] = j >= r->qn || (i < a0 && r->q[i].t_us <= r->q[j].t_us) ? r->q[i++] : r->q[j++];
            memcpy(r->q + start, m, (size_t)n * sizeof *m);
            free(m);
        } else {
            for (int k = a0; k < r->qn; ++k) free(r->q[k].data);
            r->qn = a0;
        }
    }
    rec_frag_data_free(&fd);
    return r->qn - start;
}

/* A window of the plan from r->cursor, forward: 0, or -1 with nothing
 * there (the end of what is recorded, for now). */
static int plan_fwd(rr_t *r)
{
    rec_plan_free(&r->pl);
    r->pi = 0;
    rec_pool_t *pool = r->pool();
    int max = r->mode == RR_FWD_KEYS ? KEY_WINDOW : WINDOW;
    if (!pool || rec_q_plan(pool, r->cam, r->stream, r->cursor, r->cursor + PLAN_SPAN_US, max, r->started, &r->pl) < 0 ||
        !r->pl.n) {
        rec_plan_free(&r->pl);
        return -1;
    }
    r->started = 1;
    uint64_t next = r->pl.next_us ? r->pl.next_us : piece_us(&r->pl.p[r->pl.n - 1]) + 1000;
    if (take_format(r, r->pl.init, r->pl.init_len) < 0) {
        r->pl.n = 0;                    /* not playable: what it covers is skipped */
        r->have_prev = 0;
    }
    r->cursor = next;
    return 0;
}

static int fill_fwd(rr_t *r)
{
    int keys = r->mode == RR_FWD_KEYS;
    for (int tries = 0; tries < 8; ++tries) {
        if (r->pi >= r->pl.n && plan_fwd(r) < 0) return 0;
        while (r->pi < r->pl.n) {
            const rec_piece_t *x = &r->pl.p[r->pi++];
            uint64_t fs = piece_us(x);
            int gap = r->have_prev && (x->gap || fs > r->prev_end + RR_GAP_US);
            if (!r->have_prev || piece_end(x) > r->prev_end) r->prev_end = piece_end(x);
            r->have_prev = 1;
            gap |= r->gap_pending;
            r->gap_pending = 0;
            if (keys && (!x->key || fs < r->want)) {
                r->gap_pending = gap;
                continue;
            }
            int n = read_piece(r, x, keys, r->first, gap);
            if (!n) {
                r->gap_pending = gap;
                continue;
            }
            r->first = 0;
            if (keys) r->want = fs + r->step;
            return 1;
        }
    }
    return 0;
}

/* The window of recording before r->cursor, back: 0 with pieces, -1 with
 * none before (the start of the recordings). */
static int plan_rev(rr_t *r)
{
    rec_plan_free(&r->pl);
    r->pi = -1;
    for (;;) {
        if (!r->cursor) return -1;
        uint64_t from = r->cursor > r->win ? r->cursor - r->win : 0;
        rec_pool_t *pool = r->pool();
        if (!pool) return -1;
        if (rec_q_plan(pool, r->cam, r->stream, from, r->cursor, 0, 1, &r->pl) == 0 && r->pl.n) {
            /* A change of format in the window: the plan stops there, so
             * the part after it is read first. */
            while (r->pl.format_change && r->pl.next_us > from && r->pl.next_us < r->cursor) {
                from = r->pl.next_us;
                rec_plan_free(&r->pl);
                if (rec_q_plan(pool, r->cam, r->stream, from, r->cursor, 0, 1, &r->pl) < 0 || !r->pl.n) break;
            }
        }
        if (!r->pl.n) {
            rec_plan_free(&r->pl);
            if (r->win >= REV_SPAN_MAX_US) return -1;
            r->cursor = from;
            r->win *= 4;
            continue;
        }
        r->pi = r->pl.n - 1;
        if (take_format(r, r->pl.init, r->pl.init_len) < 0) {
            r->cursor = piece_us(&r->pl.p[0]);
            rec_plan_free(&r->pl);
            r->pi = -1;
            continue;
        }
        return 0;
    }
}

/* Recorded right after a gap: piece k of the plan, against the one before it. */
static int gap_at(const rr_t *r, int k)
{
    const rec_piece_t *x = &r->pl.p[k];
    if (x->gap) return 1;
    return k > 0 && piece_us(x) > piece_end(&r->pl.p[k - 1]) + RR_GAP_US;
}

static int fill_rev(rr_t *r)
{
    int gops = r->mode == RR_REV_GOPS;
    for (int tries = 0; tries < 16; ++tries) {
        if (r->pi < 0 && plan_rev(r) < 0) return 0;
        if (!gops) {
            while (r->pi >= 0) {
                int k = r->pi--;
                const rec_piece_t *x = &r->pl.p[k];
                uint64_t fs = piece_us(x);
                if (!x->key || fs > r->want) continue;
                r->need_key = 0;
                if (!read_piece(r, x, 1, 1, gap_at(r, k))) continue;
                r->want = fs > r->step ? fs - r->step : 0;
                r->cursor = fs;
                r->win = REV_WINDOW_US;
                return 1;
            }
            r->cursor = piece_us(&r->pl.p[0]);
            continue;
        }
        /* A GOP: the last keyframe's fragment at or before r->pi and the
         * fragments after it up to r->pi. */
        int hi = r->pi, k = hi;
        while (k >= 0 && !r->pl.p[k].key) --k;
        if (k < 0) {
            if (hi + 1 < r->pl.n) {
                /* The tail of an earlier GOP: the next window ends at the
                 * GOP sent last, so that it holds these again. */
                r->cursor = piece_us(&r->pl.p[hi + 1]);
            } else {
                /* No keyframe in the whole window: a wider one. */
                r->win *= 4;
            }
            r->pi = -1;
            continue;
        }
        r->pi = k - 1;
        r->cursor = piece_us(&r->pl.p[k]);
        int n = 0;
        r->need_key = 1;
        for (int i = k; i <= hi; ++i) n += read_piece(r, &r->pl.p[i], 0, !n, !n && gap_at(r, k));
        if (n) {
            r->win = REV_WINDOW_US;
            return 1;
        }
        if (r->pi < 0) r->cursor = piece_us(&r->pl.p[0]);
    }
    return 0;
}

rr_t *rr_open(rec_pool_t *(*pool)(void), int cam, int stream, rr_mode_t mode, uint64_t at_us, uint64_t key_step_us,
              int audio)
{
    rr_t *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->pool = pool;
    r->cam = cam;
    r->stream = stream;
    r->mode = mode;
    r->step = key_step_us;
    r->audio = audio && mode == RR_FWD;
    r->first = 1;
    r->need_key = 1;
    r->win = REV_WINDOW_US;
    if (mode == RR_FWD || mode == RR_FWD_KEYS) {
        r->cursor = at_us;
        r->want = 0;
    } else {
        /* back: the window before at+1 holds the fragment at `at` */
        r->cursor = at_us + 1;
        r->want = at_us;
        r->pi = -1;
    }
    return r;
}

void rr_close(rr_t *r)
{
    if (!r) return;
    q_clear(r);
    free(r->q);
    free(r->held);
    rec_plan_free(&r->pl);
    free(r->init);
    free(r);
}

int rr_next(rr_t *r, rr_unit_t *u)
{
    free(r->held);
    r->held = NULL;
    if (r->qi >= r->qn) {
        r->qn = r->qi = 0;
        int got = r->mode == RR_FWD || r->mode == RR_FWD_KEYS ? fill_fwd(r) : fill_rev(r);
        if (!got || r->qi >= r->qn) return 0;
    }
    *u = r->q[r->qi++];
    r->held = u->data;
    return 1;
}

const rr_format_t *rr_format(const rr_t *r) { return r->fmt ? &r->f : NULL; }
uint64_t rr_bytes(const rr_t *r) { return r->bytes; }

int rr_probe(rec_pool_t *p, int cam, int stream, uint64_t at_us, int dir, rr_format_t *f, uint64_t *start_us)
{
    rec_plan_t pl;
    uint64_t at = at_us;
    if (dir < 0) {
        /* the last recorded before it: from its spans, a month back */
        rec_span_t *sp = NULL;
        uint64_t from = at_us > REV_SPAN_MAX_US ? at_us - REV_SPAN_MAX_US : 0;
        int n = rec_q_spans(p, cam, stream, from, at_us + 1, &sp);
        if (n <= 0) {
            free(sp);
            return -1;
        }
        uint64_t end = sp[n - 1].to_us, start = sp[n - 1].from_us;
        free(sp);
        /* The plan's fragments end in whole milliseconds, each time cut
         * short (up to 2 ms early against the span's end): asked at or
         * just before the end, a plan from there found nothing, and
         * GetRecordings lost a camera's sound now and then. */
        if (at + PROBE_BACK_US > end) at = end > start + PROBE_BACK_US ? end - PROBE_BACK_US : start;
    }
    /* from 0: the oldest there is, however old */
    uint64_t to = at ? at + PLAN_SPAN_US : UINT64_MAX;
    if (rec_q_plan(p, cam, stream, at, to, 1, 0, &pl) < 0 || !pl.n || !pl.init) {
        rec_plan_free(&pl);
        return -1;
    }
    int rc = rr_format_of(pl.init, pl.init_len, f);
    if (start_us) *start_us = pl.first_tick > 0 ? (uint64_t)pl.first_tick * 100 / 9 : piece_us(&pl.p[0]);
    rec_plan_free(&pl);
    return rc;
}
