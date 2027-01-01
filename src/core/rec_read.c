/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rec_read.c — queries and video out of a recording pool (rec_read.h). */
#define _DEFAULT_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "plate.h"
#include "rec_ids.h"
#include "rec_read.h"
#include "sps.h"

#define SPAN_JOIN_US 500000             /* fragments this close are one span */
#define MOOF_MAX     (64u << 10)
#define COPY_BLOCK   (256u << 10)

static int pread_all(int fd, void *buf, size_t n, off_t off)
{
    uint8_t *b = buf;
    while (n) {
        ssize_t r = pread(fd, b, n, off);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        b += r;
        n -= (size_t)r;
        off += r;
    }
    return 0;
}

static int has_video(const rec_chunk_t *c) { return (c->state == RC_OPEN || c->state == RC_CLOSED) && c->nfrag; }

#define MEMBERS_MAX 16

int rec_pool_members(rec_pool_t *p, rec_pool_t **out, int max)
{
    if (!p->members) {
        out[0] = p;
        return 1;
    }
    int n = 0;
    for (int i = 0; i < p->n_members && n < max; ++i) out[n++] = p->members[i];
    return n;
}

rec_pool_t *rec_piece_pool(rec_pool_t *p, const rec_piece_t *x)
{
    return p->members && x->src < p->n_members ? p->members[x->src] : p;
}

/* ---- days ------------------------------------------------------------------- */

static int q_days(rec_pool_t *p, int cam, int stream, int year, int month, uint32_t *mask)
{
    *mask = 0;
    if (month < 1 || month > 12) return -1;
    /* Local midnights of the month's days and the next month's first. */
    uint64_t mid[33];
    int days = 0;
    for (int d = 1; d <= 32; ++d) {
        struct tm tm = { .tm_year = year - 1900, .tm_mon = month - 1, .tm_mday = d, .tm_isdst = -1 };
        time_t t = mktime(&tm);
        if (t == (time_t)-1) return -1;
        mid[d - 1] = (uint64_t)t * 1000000;
        if (tm.tm_mon != month - 1) {
            days = d - 1;
            break;
        }
    }
    if (!days) return -1;
    rec_pool_t *ms[MEMBERS_MAX];
    int nm = rec_pool_members(p, ms, MEMBERS_MAX);
    for (int k = 0; k < nm; ++k) {
    p = ms[k];
    pthread_mutex_lock(&p->mu);
    for (uint32_t i = 0; i < p->n; ++i) {
        const rec_chunk_t *c = &p->tab[i];
        if (!p->known[i] || !has_video(c) || c->cam != cam || c->stream != stream) continue;
        if (c->end_us <= mid[0] || c->start_us >= mid[days]) continue;
        /* the first day whose end is after the start, the last whose start is before the end */
        int lo = 0, hi = days - 1;
        while (lo < hi) {
            int m = (lo + hi) / 2;
            if (mid[m + 1] > c->start_us) hi = m; else lo = m + 1;
        }
        int a = lo;
        lo = a;
        hi = days - 1;
        while (lo < hi) {
            int m = (lo + hi + 1) / 2;
            if (mid[m] < c->end_us) lo = m; else hi = m - 1;
        }
        for (int d = a; d <= lo; ++d) *mask |= 1u << d;
    }
    pthread_mutex_unlock(&p->mu);
    }
    return 0;
}

/* ---- the chunks of a stream ---------------------------------------------------- */

typedef struct {
    uint32_t    idx;
    uint8_t     src;
    rec_pool_t *p;
    uint64_t    start;
} cref_t;

static int cmp_cref(const void *a, const void *b)
{
    const cref_t *x = a, *y = b;
    return x->start < y->start ? -1 : x->start > y->start ? 1 : x->src < y->src ? -1 : x->src > y->src;
}

/* The chunks of (cam, stream) with video overlapping [from, to), by time,
 * from every member of a view (`online`: only those mounted, which can
 * be read). */
static int chunks_of(rec_pool_t *p, int cam, int stream, uint64_t from, uint64_t to, int online, cref_t **out)
{
    *out = NULL;
    int n = 0, cap = 0;
    rec_pool_t *ms[MEMBERS_MAX];
    int nm = rec_pool_members(p, ms, MEMBERS_MAX);
    for (int k = 0; k < nm; ++k) {
        rec_pool_t *m = ms[k];
        pthread_mutex_lock(&m->mu);
        for (uint32_t i = 0; i < m->n && (!online || m->mounted); ++i) {
            const rec_chunk_t *c = &m->tab[i];
            if (!m->known[i] || !has_video(c) || c->cam != cam || c->stream != stream) continue;
            if (c->start_us >= to || c->end_us <= from) continue;
            if (n == cap) {
                cap = cap ? cap * 2 : 32;
                cref_t *r = realloc(*out, (size_t)cap * sizeof *r);
                if (!r) break;
                *out = r;
            }
            (*out)[n++] = (cref_t){ i, (uint8_t)k, m, c->start_us };
        }
        pthread_mutex_unlock(&m->mu);
    }
    if (n > 1) qsort(*out, (size_t)n, sizeof **out, cmp_cref);
    return n;
}

/* The chunk a reference was taken of, read again under its pool's lock:
 * -1 when it is gone since (the target unmounted or remounted, the entry
 * reused for a newer chunk), the table read then being freed or another
 * recording's. */
static int cref_chunk(const cref_t *r, rec_chunk_t *c, int *mounted)
{
    rec_pool_t *m = r->p;
    pthread_mutex_lock(&m->mu);
    int ok = m->tab && r->idx < m->n && m->known[r->idx] && m->tab[r->idx].start_us == r->start;
    if (ok) *c = m->tab[r->idx];
    if (mounted) *mounted = m->mounted;
    pthread_mutex_unlock(&m->mu);
    return ok ? 0 : -1;
}

static int cmp_span(const void *a, const void *b)
{
    const rec_span_t *x = a, *y = b;
    return x->from_us < y->from_us ? -1 : x->from_us > y->from_us;
}

static void span_add(rec_span_t **sp, int *n, int *cap, uint64_t a, uint64_t b)
{
    if (b <= a) return;
    if (*n && a <= (*sp)[*n - 1].to_us + SPAN_JOIN_US) {
        if (b > (*sp)[*n - 1].to_us) (*sp)[*n - 1].to_us = b;
        return;
    }
    if (*n == *cap) {
        *cap = *cap ? *cap * 2 : 16;
        rec_span_t *r = realloc(*sp, (size_t)*cap * sizeof *r);
        if (!r) return;
        *sp = r;
    }
    (*sp)[(*n)++] = (rec_span_t){ a, b };
}

static int q_spans(rec_pool_t *p, int cam, int stream, uint64_t from, uint64_t to, int online, rec_span_t **out)
{
    *out = NULL;
    cref_t *cs;
    int nc = chunks_of(p, cam, stream, from, to, online, &cs);
    int n = 0, cap = 0;
    for (int k = 0; k < nc; ++k) {
        rec_pool_t *m = cs[k].p;
        rec_chunk_t c;
        int mounted;
        if (cref_chunk(&cs[k], &c, &mounted) < 0) continue;
        rec_frag_t *fr = NULL;
        int nf = (c.flags & RCF_GAPS) && mounted ? rec_pool_frags(m, cs[k].idx, &c, &fr) : -1;
        if (nf < 0) {
            free(fr);
            if ((c.flags & RCF_GAPS) && mounted) continue;          /* unreadable */
            /* No gaps, or its target is offline: the chunk as a whole. */
            uint64_t a = c.start_us < from ? from : c.start_us, b = c.end_us > to ? to : c.end_us;
            span_add(out, &n, &cap, a, b);
            continue;
        }
        uint64_t a = 0, b = 0;
        for (int i = 0; i < nf; ++i) {
            uint64_t fs = c.start_us + (uint64_t)fr[i].t_ms * 1000, fe = fs + (uint64_t)fr[i].dur_ms * 1000;
            if (i && (fr[i].size & REC_FRAG_GAP)) {
                span_add(out, &n, &cap, a < from ? from : a, b > to ? to : b);
                a = fs;
            } else if (!i) {
                a = fs;
            }
            b = fe;
        }
        if (nf > 0) span_add(out, &n, &cap, a < from ? from : a, b > to ? to : b);
        free(fr);
    }
    free(cs);
    if (p->members && n > 1) {
        /* Chunks of several targets overlap (a copy, a hand-over): the
         * spans in order, joined. */
        if (n > 1) qsort(*out, (size_t)n, sizeof **out, cmp_span);
        int k = 0;
        for (int i = 1; i < n; ++i) {
            if ((*out)[i].from_us <= (*out)[k].to_us + SPAN_JOIN_US) {
                if ((*out)[i].to_us > (*out)[k].to_us) (*out)[k].to_us = (*out)[i].to_us;
            } else {
                (*out)[++k] = (*out)[i];
            }
        }
        n = k + 1;
    }
    return n;
}

/* Both streams' spans of [from, to), joined: what Auto plays. */
static int q_spans_any(rec_pool_t *p, int cam, uint64_t from, uint64_t to, rec_span_t **out)
{
    *out = NULL;
    rec_span_t *s[REC_STREAMS];
    int n[REC_STREAMS], all = 0;
    for (int k = 0; k < REC_STREAMS; ++k) {
        n[k] = q_spans(p, cam, k, from, to, 0, &s[k]);
        if (n[k] < 0) n[k] = 0;
        all += n[k];
    }
    rec_span_t *v = all ? malloc((size_t)all * sizeof *v) : NULL;
    int m = 0;
    if (v) {
        for (int k = 0; k < REC_STREAMS; ++k) {
            if (!n[k]) continue;                /* nothing: s[k] is NULL */
            memcpy(v + m, s[k], (size_t)n[k] * sizeof *v);
            m += n[k];
        }
        qsort(v, (size_t)m, sizeof *v, cmp_span);
        int j = 0;
        for (int i = 1; i < m; ++i) {
            if (v[i].from_us <= v[j].to_us + SPAN_JOIN_US) {
                if (v[i].to_us > v[j].to_us) v[j].to_us = v[i].to_us;
            } else {
                v[++j] = v[i];
            }
        }
        m = m ? j + 1 : 0;
    }
    for (int k = 0; k < REC_STREAMS; ++k) free(s[k]);
    *out = v;
    return all && !v ? -1 : m;
}

/* ---- Auto: the sub-stream where it has video, else the main -------------------------- */
/* Only video that can be read counts here: a stream on a target gone
 * offline (its streams may be on targets of their own) is not chosen
 * over the other one that plays; the timeline still draws it. */

#define AUTO_LOOK_US  (3600ull * 1000000)         /* the fragment tables read around the time */
#define AUTO_FAR_US   (366ull * 86400 * 1000000)  /* the chunk table, beyond that */

/* A stream's video nearest `at` that way: forward the earliest time at or
 * after it with video (`at` itself inside a span), back the latest end of
 * video at or before it (`at` itself when a span ends there or holds it);
 * NONE_T forward / 0 back: none. The fragment tables of the hour that
 * way, then the chunk table (the chunks there, those holding gaps read). */
#define NONE_T UINT64_MAX
static uint64_t auto_near(rec_pool_t *p, int cam, int stream, uint64_t at, int dir)
{
    rec_span_t *sp;
    uint64_t lim = dir > 0 ? at + AUTO_LOOK_US : (at > AUTO_LOOK_US ? at - AUTO_LOOK_US : 0);
    int n = dir > 0 ? q_spans(p, cam, stream, at, lim, 1, &sp) : q_spans(p, cam, stream, lim, at, 1, &sp);
    uint64_t r = dir > 0 ? NONE_T : 0;
    if (n > 0) r = dir > 0 ? sp[0].from_us : sp[n - 1].to_us;
    free(sp);
    if (n > 0 || (dir < 0 && !lim)) return r;
    /* Nothing in the hour: the chunks beyond it, nearest first. */
    cref_t *cs;
    int nc = dir > 0 ? chunks_of(p, cam, stream, lim, lim + AUTO_FAR_US, 1, &cs)
                     : chunks_of(p, cam, stream, lim > AUTO_FAR_US ? lim - AUTO_FAR_US : 0, lim, 1, &cs);
    for (int i = 0; i < nc; ++i) {
        const cref_t *c = &cs[dir > 0 ? i : nc - 1 - i];
        rec_chunk_t ch;
        if (cref_chunk(c, &ch, NULL) < 0) continue;
        uint64_t a = ch.start_us, b = ch.end_us;
        if (dir > 0 ? a >= lim : b <= lim) {
            r = dir > 0 ? a : b;
            break;
        }
        /* across the hour's edge: its own spans past it */
        n = dir > 0 ? q_spans(p, cam, stream, lim, b, 1, &sp) : q_spans(p, cam, stream, a, lim, 1, &sp);
        if (n > 0) r = dir > 0 ? sp[0].from_us : sp[n - 1].to_us;
        free(sp);
        if (n > 0) break;
    }
    free(cs);
    return r;
}

/* The far end of the span of `stream` that starts (forward) or ends
 * (back) at `t`, at most an hour on (then the hour's end: asked again
 * there). */
static uint64_t auto_span_end(rec_pool_t *p, int cam, int stream, uint64_t t, int dir)
{
    rec_span_t *sp;
    uint64_t lim = dir > 0 ? t + AUTO_LOOK_US : (t > AUTO_LOOK_US ? t - AUTO_LOOK_US : 0);
    int n = dir > 0 ? q_spans(p, cam, stream, t, lim, 1, &sp) : q_spans(p, cam, stream, lim, t, 1, &sp);
    uint64_t r = lim;
    if (n > 0) r = dir > 0 ? sp[0].to_us : sp[n - 1].from_us;
    free(sp);
    return r;
}

static int q_auto(rec_pool_t *p, int cam, uint64_t at, int dir, uint64_t *bound)
{
    uint64_t s = auto_near(p, cam, 1, at, dir), m = auto_near(p, cam, 0, at, dir);
    if (dir > 0) {
        /* the sub-stream when its video comes first (or holds `at`) */
        if (s != NONE_T && (m == NONE_T || s <= m)) {
            *bound = auto_span_end(p, cam, 1, s, 1);
            return 1;
        }
        if (m == NONE_T) return -1;
        *bound = s;                     /* the main stream until the sub-stream's video */
        return 0;
    }
    if (s && (!m || s >= m)) {
        *bound = auto_span_end(p, cam, 1, s, -1);
        return 1;
    }
    if (!m) return -1;
    *bound = s;
    return 0;
}

/* ---- segments ------------------------------------------------------------------------ */

/* A segment is listed whole when it began at most this long before the
 * range (or ends at most this long after it): record.block_min is at
 * most 120 minutes; a slow stream's segments by size may be longer, and
 * are then listed from here. */
#define SEG_LOOK_US (6ull * 3600 * 1000000)
/* Two copies of the same segment's start (a redundant group, a mark
 * moved to the next keyframe by a drop): one start. */
#define SEG_DUP_US  2000000

/* A run of fragments of one chunk: a segment's start, a gap's, a chunk's. */
typedef struct {
    uint64_t from, to, bytes;
    uint8_t  seg, event;
} spiece_t;

static int cmp_spiece(const void *a, const void *b)
{
    const spiece_t *x = a, *y = b;
    return x->from < y->from ? -1 : x->from > y->from;
}

static int spiece_add(spiece_t **v, int *n, int *cap, const spiece_t *x)
{
    if (x->to <= x->from) return 0;
    if (*n == *cap) {
        *cap = *cap ? *cap * 2 : 32;
        spiece_t *r = realloc(*v, (size_t)*cap * sizeof *r);
        if (!r) return -1;
        *v = r;
    }
    (*v)[(*n)++] = *x;
    return 0;
}

static int q_segments(rec_pool_t *p, int cam, int stream, uint64_t from, uint64_t to, rec_seg_t **out)
{
    *out = NULL;
    uint64_t lo = from > SEG_LOOK_US ? from - SEG_LOOK_US : 0, hi = to + SEG_LOOK_US;
    cref_t *cs;
    int nc = chunks_of(p, cam, stream, lo, hi, 0, &cs);
    spiece_t *pc = NULL;
    int np = 0, cap = 0;
    for (int k = 0; k < nc; ++k) {
        rec_pool_t *m = cs[k].p;
        rec_chunk_t c;
        int mounted;
        if (cref_chunk(&cs[k], &c, &mounted) < 0) continue;
        /* Only a chunk a segment starts in, or with a gap, needs its
         * fragment table: the others continue the segment before them. */
        int need = (c.flags & (RCF_GAPS | RCF_SEGS)) && mounted;
        rec_frag_t *fr = NULL;
        int nf = need ? rec_pool_frags(m, cs[k].idx, &c, &fr) : -1;
        if (nf < 0) {
            free(fr);
            if (need) continue;                                     /* unreadable */
            uint32_t head = REC_VGCH_SIZE + c.init_len;
            spiece_t x = { c.start_us, c.end_us, c.bytes > head ? c.bytes - head : 0, 0, !!(c.flags & RCF_EVENT) };
            spiece_add(&pc, &np, &cap, &x);
            continue;
        }
        spiece_t x = { 0 };
        for (int i = 0; i < nf; ++i) {
            uint64_t fs = c.start_us + (uint64_t)fr[i].t_ms * 1000, fe = fs + (uint64_t)fr[i].dur_ms * 1000;
            if (!i || (fr[i].size & (REC_FRAG_GAP | REC_FRAG_SEG))) {
                if (i) spiece_add(&pc, &np, &cap, &x);
                x = (spiece_t){ fs, fs, 0, !!(fr[i].size & REC_FRAG_SEG), !!(fr[i].size & REC_FRAG_EVENT) };
            }
            x.to = fe;
            x.bytes += fr[i].size & REC_FRAG_SIZE_MASK;
        }
        if (nf > 0) spiece_add(&pc, &np, &cap, &x);
        free(fr);
    }
    free(cs);
    if (np > 1) qsort(pc, (size_t)np, sizeof *pc, cmp_spiece);
    int n = 0, scap = 0;
    rec_seg_t cur = { 0 };
    int have = 0;
    for (int i = 0; i <= np; ++i) {
        const spiece_t *x = i < np ? &pc[i] : NULL;
        if (have && x && x->from <= cur.to_us + SPAN_JOIN_US && !(x->seg && x->from > cur.from_us + SEG_DUP_US)) {
            /* the same segment: what it adds (a copy's overlap counted once) */
            if (x->to > cur.to_us) {
                uint64_t a = x->from > cur.to_us ? x->from : cur.to_us;
                cur.bytes += (uint64_t)((double)x->bytes * (double)(x->to - a) / (double)(x->to - x->from));
                cur.to_us = x->to;
            }
            continue;
        }
        if (have) {
            if (x && x->from < cur.to_us) cur.to_us = x->from;     /* a copy without the mark ran on */
            if (cur.to_us > from && cur.from_us < to) {
                if (n == scap) {
                    scap = scap ? scap * 2 : 32;
                    rec_seg_t *r = realloc(*out, (size_t)scap * sizeof *r);
                    if (!r) break;
                    *out = r;
                }
                (*out)[n++] = cur;
            }
            have = 0;
        }
        if (x) {
            cur = (rec_seg_t){ .from_us = x->from, .to_us = x->to, .bytes = x->bytes, .event = x->event };
            have = 1;
        }
    }
    free(pc);
    return n;
}

/* ---- events -------------------------------------------------------------------------- */

typedef struct {
    rec_pool_t  *p;
    rec_event_t *pend;
    uint32_t     npend;
} evsrc_t;

static int ev_get(evsrc_t *s, uint32_t seq, rec_event_t *e)
{
    for (uint32_t i = s->npend; i-- > 0;)
        if (s->pend[i].seq == seq) {
            *e = s->pend[i];
            return 0;
        }
    uint8_t b[REC_EVREC];
    off_t off = REC_EVLOG_HDR + (off_t)(seq % s->p->ev_cap) * REC_EVREC;
    if (s->p->events_fd < 0 || pread_all(s->p->events_fd, b, sizeof b, off) < 0 ||
        rec_event_decode(e, s->p->pool_id, b) < 0 || e->seq != seq)
        return -1;
    return 0;
}

static int events_one(rec_pool_t *p, int cam, int type, uint64_t from, uint64_t to, int newest_first, int limit,
                      rec_event_t **out)
{
    *out = NULL;
    evsrc_t s = { .p = p };
    pthread_mutex_lock(&p->mu);
    if (!p->mounted || !p->ev_cap) {
        pthread_mutex_unlock(&p->mu);
        return 0;
    }
    uint32_t head = p->ev_head, lo = head > p->ev_cap ? head - p->ev_cap : 0;
    s.npend = p->n_ev_pend;
    s.pend = s.npend ? malloc(s.npend * sizeof *s.pend) : NULL;
    if (s.pend) memcpy(s.pend, p->ev_pend, s.npend * sizeof *s.pend);
    else s.npend = 0;
    /* Events going on have their duration so far. */
    rec_active_t act[REC_CAMS][REC_EV_TYPES];
    memcpy(act, p->active, sizeof act);
    pthread_mutex_unlock(&p->mu);
    if (limit <= 0 || limit > 100000) limit = 100000;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    uint64_t now = (uint64_t)ts.tv_sec * 1000000 + (uint64_t)ts.tv_nsec / 1000;
    /* The log is in time order: the first at or after `from`, the first at or after `to`. */
    uint32_t a = lo, b = head;
    while (a < b) {
        uint32_t m = a + (b - a) / 2;
        rec_event_t e;
        if (ev_get(&s, m, &e) < 0 || e.time_us < from) a = m + 1; else b = m;
    }
    uint32_t first = a;
    a = first;
    b = head;
    while (a < b) {
        uint32_t m = a + (b - a) / 2;
        rec_event_t e;
        if (ev_get(&s, m, &e) == 0 && e.time_us >= to) b = m; else a = m + 1;
    }
    uint32_t end = a;
    int n = 0, cap = 0;
    for (uint32_t k = 0; k < end - first && n < limit; ++k) {
        uint32_t seq = newest_first ? end - 1 - k : first + k;
        rec_event_t e;
        if (ev_get(&s, seq, &e) < 0) continue;
        if ((cam && e.cam != cam) || (type && e.type != type)) continue;
        if (e.cam >= 1 && e.cam <= REC_CAMS && e.type < REC_EV_TYPES) {
            const rec_active_t *ac = &act[e.cam - 1][e.type];
            if (ac->on && ac->seq == e.seq && now > ac->start) e.dur_ms = (uint32_t)((now - ac->start) / 1000);
        }
        if (n == cap) {
            cap = cap ? cap * 2 : 64;
            rec_event_t *r = realloc(*out, (size_t)cap * sizeof *r);
            if (!r) break;
            *out = r;
        }
        (*out)[n++] = e;
    }
    free(s.pend);
    return n;
}

static int cmp_ev_asc(const void *a, const void *b)
{
    const rec_event_t *x = a, *y = b;
    if (x->time_us != y->time_us) return x->time_us < y->time_us ? -1 : 1;
    if (x->cam != y->cam) return x->cam < y->cam ? -1 : 1;
    return x->type < y->type ? -1 : x->type > y->type;
}

static int cmp_ev_desc(const void *a, const void *b) { return cmp_ev_asc(b, a); }

static int q_events(rec_pool_t *p, int cam, int type, uint64_t from, uint64_t to, int newest_first, int limit,
                 rec_event_t **out)
{
    if (!p->members) return events_one(p, cam, type, from, to, newest_first, limit, out);
    /* Each target logs the events of the cameras it records for: the
     * same event may be in several logs (its time, camera and type). */
    *out = NULL;
    rec_pool_t *ms[MEMBERS_MAX];
    int nm = rec_pool_members(p, ms, MEMBERS_MAX), n = 0;
    if (limit <= 0 || limit > 100000) limit = 100000;
    for (int k = 0; k < nm; ++k) {
        rec_event_t *e = NULL;
        int ne = events_one(ms[k], cam, type, from, to, newest_first, limit, &e);
        if (ne > 0) {
            rec_event_t *r = realloc(*out, (size_t)(n + ne) * sizeof *r);
            if (r) {
                memcpy(r + n, e, (size_t)ne * sizeof *e);
                *out = r;
                n += ne;
            }
        }
        free(e);
    }
    if (n < 2) return n;
    if (n > 1) qsort(*out, (size_t)n, sizeof **out, newest_first ? cmp_ev_desc : cmp_ev_asc);
    int k = 0;
    for (int i = 1; i < n; ++i) {
        rec_event_t *a = &(*out)[k], *b = &(*out)[i];
        if (a->time_us == b->time_us && a->cam == b->cam && a->type == b->type) {
            if (b->dur_ms > a->dur_ms) a->dur_ms = b->dur_ms;
            /* Recorded when any target recorded it (the one the stream
             * went to; a pre-record flush goes to one of the group's). */
            if (a->chunk == REC_NONE && b->chunk != REC_NONE) {
                a->chunk = b->chunk;
                a->frag = b->frag;
            }
        } else {
            (*out)[++k] = *b;
        }
    }
    n = k + 1;
    return n < limit ? n : limit;
}

/* ---- plates --------------------------------------------------------------------------- */

typedef struct {
    rec_pool_t  *p;
    rec_plate_t *pend;
    uint32_t     npend;
} plsrc_t;

static int pl_get(plsrc_t *s, uint32_t seq, rec_plate_t *e)
{
    for (uint32_t i = s->npend; i-- > 0;)
        if (s->pend[i].seq == seq) {
            *e = s->pend[i];
            return 0;
        }
    uint8_t b[REC_PLREC];
    off_t off = REC_PLLOG_HDR + (off_t)(seq % s->p->pl_cap) * REC_PLREC;
    if (s->p->plates_fd < 0 || pread_all(s->p->plates_fd, b, sizeof b, off) < 0 ||
        rec_plate_decode(e, s->p->pool_id, b) < 0 || e->seq != seq)
        return -1;
    return 0;
}

/* The plate's REC_EV_PLATE event: by its number, else (a refilled event
 * log numbers them again) by its time and camera. 0 with `e`, or -1. */
static int plate_event(evsrc_t *s, uint32_t head, const rec_plate_t *pl, rec_event_t *e)
{
    if (ev_get(s, pl->ev_seq, e) == 0 && e->type == REC_EV_PLATE && e->cam == pl->cam && e->time_us == pl->time_us)
        return 0;
    uint32_t lo = head > s->p->ev_cap ? head - s->p->ev_cap : 0, a = lo, b = head;
    while (a < b) {
        uint32_t m = a + (b - a) / 2;
        rec_event_t x;
        if (ev_get(s, m, &x) < 0 || x.time_us < pl->time_us) a = m + 1; else b = m;
    }
    for (uint32_t k = a; k < head; ++k) {
        if (ev_get(s, k, e) < 0 || e->time_us > pl->time_us) break;
        if (e->type == REC_EV_PLATE && e->cam == pl->cam) return 0;
    }
    return -1;
}

static int plates_one(rec_pool_t *p, int cam, uint64_t from, uint64_t to, const char *match, int newest_first,
                      int limit, rec_plate_q_t **out)
{
    *out = NULL;
    plsrc_t s = { .p = p };
    evsrc_t es = { .p = p };
    pthread_mutex_lock(&p->mu);
    if (!p->mounted || !p->pl_cap || !p->ev_cap) {
        pthread_mutex_unlock(&p->mu);
        return 0;
    }
    uint32_t head = p->pl_head, lo = head > p->pl_cap ? head - p->pl_cap : 0, ev_head = p->ev_head;
    s.npend = p->n_pl_pend;
    s.pend = s.npend ? malloc(s.npend * sizeof *s.pend) : NULL;
    if (s.pend) memcpy(s.pend, p->pl_pend, s.npend * sizeof *s.pend);
    else s.npend = 0;
    es.npend = p->n_ev_pend;
    es.pend = es.npend ? malloc(es.npend * sizeof *es.pend) : NULL;
    if (es.pend) memcpy(es.pend, p->ev_pend, es.npend * sizeof *es.pend);
    else es.npend = 0;
    pthread_mutex_unlock(&p->mu);
    if (limit <= 0 || limit > 100000) limit = 100000;
    /* In time order, as the event log. */
    uint32_t a = lo, b = head;
    while (a < b) {
        uint32_t m = a + (b - a) / 2;
        rec_plate_t e;
        if (pl_get(&s, m, &e) < 0 || e.time_us < from) a = m + 1; else b = m;
    }
    uint32_t first = a;
    b = head;
    while (a < b) {
        uint32_t m = a + (b - a) / 2;
        rec_plate_t e;
        if (pl_get(&s, m, &e) == 0 && e.time_us >= to) b = m; else a = m + 1;
    }
    uint32_t end = a;
    int n = 0, cap = 0;
    for (uint32_t k = 0; k < end - first && n < limit; ++k) {
        uint32_t seq = newest_first ? end - 1 - k : first + k;
        rec_plate_q_t q;
        memset(&q, 0, sizeof q);
        if (pl_get(&s, seq, &q.pl) < 0) continue;
        if ((cam && q.pl.cam != cam) || q.pl.time_us < from || q.pl.time_us >= to) continue;
        if (match && *match && !plate_match(q.pl.text, match)) continue;
        rec_event_t e;
        q.chunk = plate_event(&es, ev_head, &q.pl, &e) == 0 ? e.chunk : REC_NONE;
        if (n == cap) {
            cap = cap ? cap * 2 : 64;
            rec_plate_q_t *r = realloc(*out, (size_t)cap * sizeof *r);
            if (!r) break;
            *out = r;
        }
        (*out)[n++] = q;
    }
    free(s.pend);
    free(es.pend);
    return n;
}

static int cmp_pl_asc(const void *a, const void *b)
{
    const rec_plate_q_t *x = a, *y = b;
    if (x->pl.time_us != y->pl.time_us) return x->pl.time_us < y->pl.time_us ? -1 : 1;
    if (x->pl.cam != y->pl.cam) return x->pl.cam < y->pl.cam ? -1 : 1;
    return strcmp(x->pl.text, y->pl.text);
}

static int cmp_pl_desc(const void *a, const void *b) { return cmp_pl_asc(b, a); }

static int q_plates(rec_pool_t *p, int cam, uint64_t from, uint64_t to, const char *match, int newest_first, int limit,
                 rec_plate_q_t **out)
{
    if (!p->members) return plates_one(p, cam, from, to, match, newest_first, limit, out);
    *out = NULL;
    rec_pool_t *ms[MEMBERS_MAX];
    int nm = rec_pool_members(p, ms, MEMBERS_MAX), n = 0;
    if (limit <= 0 || limit > 100000) limit = 100000;
    for (int k = 0; k < nm; ++k) {
        rec_plate_q_t *e = NULL;
        int ne = plates_one(ms[k], cam, from, to, match, newest_first, limit, &e);
        if (ne > 0) {
            rec_plate_q_t *r = realloc(*out, (size_t)(n + ne) * sizeof *r);
            if (r) {
                memcpy(r + n, e, (size_t)ne * sizeof *e);
                *out = r;
                n += ne;
            }
        }
        free(e);
    }
    if (n < 2) return n;
    if (n > 1) qsort(*out, (size_t)n, sizeof **out, newest_first ? cmp_pl_desc : cmp_pl_asc);
    /* A plate logged on several targets: once, recorded when any recorded it. */
    int k = 0;
    for (int i = 1; i < n; ++i) {
        rec_plate_q_t *a = &(*out)[k], *b = &(*out)[i];
        if (a->pl.time_us == b->pl.time_us && a->pl.cam == b->pl.cam && !strcmp(a->pl.text, b->pl.text)) {
            if (a->chunk == REC_NONE) a->chunk = b->chunk;
        } else {
            (*out)[++k] = *b;
        }
    }
    n = k + 1;
    return n < limit ? n : limit;
}

int rec_q_plate_of(rec_pool_t *p, const rec_event_t *e, rec_plate_t *out)
{
    if (e->type != REC_EV_PLATE) return -1;
    rec_plate_q_t *q = NULL;
    int n = rec_q_plates(p, e->cam, e->time_us, e->time_us + 1, NULL, 0, 4, &q);
    int rc = n > 0 ? 0 : -1;
    if (n > 0) *out = q[0].pl;
    free(q);
    return rc;
}

/* ---- boxes ---------------------------------------------------------------------------- */

typedef struct {
    rec_pool_t *p;
    rec_box_t  *pend;
    uint32_t    npend;
    uint32_t    cap;    /* p->bx_cap when the search began: the pool going offline zeroes it */
} bxsrc_t;

static int bx_get(bxsrc_t *s, uint32_t seq, rec_box_t *e)
{
    for (uint32_t i = s->npend; i-- > 0;)
        if (s->pend[i].seq == seq) {
            *e = s->pend[i];
            return 0;
        }
    uint8_t b[REC_BXREC];
    off_t off = REC_BXLOG_HDR + (off_t)(seq % s->cap) * REC_BXREC;
    if (s->p->boxes_fd < 0 || pread_all(s->p->boxes_fd, b, sizeof b, off) < 0 ||
        rec_box_decode(e, s->p->pool_id, b) < 0 || e->seq != seq)
        return -1;
    return 0;
}

static int boxes_one(rec_pool_t *p, int cam, uint32_t from, uint32_t to, int limit, rec_box_t **out)
{
    *out = NULL;
    bxsrc_t s = { .p = p };
    pthread_mutex_lock(&p->mu);
    if (!p->mounted || !p->bx_cap) {
        pthread_mutex_unlock(&p->mu);
        return 0;
    }
    uint32_t head = p->bx_head, lo = head > p->bx_cap ? head - p->bx_cap : 0;
    s.cap = p->bx_cap;
    s.npend = p->n_bx_pend;
    s.pend = s.npend ? malloc(s.npend * sizeof *s.pend) : NULL;
    if (s.pend) memcpy(s.pend, p->bx_pend, s.npend * sizeof *s.pend);
    else s.npend = 0;
    pthread_mutex_unlock(&p->mu);
    /* In time order (the clock set back now and then: those boxes are
     * found where the search lands, or not). */
    uint32_t a = lo, b = head;
    while (a < b) {
        uint32_t m = a + (b - a) / 2;
        rec_box_t e;
        if (bx_get(&s, m, &e) < 0 || e.time < from) a = m + 1; else b = m;
    }
    int n = 0, cap = 0;
    for (uint32_t seq = a; seq < head && n < limit; ++seq) {
        rec_box_t e;
        if (bx_get(&s, seq, &e) < 0) continue;
        if (e.time >= to) break;
        if ((cam && e.cam != cam) || e.time < from) continue;
        if (n == cap) {
            cap = cap ? cap * 2 : 256;
            rec_box_t *r = realloc(*out, (size_t)cap * sizeof *r);
            if (!r) break;
            *out = r;
        }
        (*out)[n++] = e;
    }
    free(s.pend);
    return n;
}

static int cmp_bx(const void *a, const void *b)
{
    const rec_box_t *x = a, *y = b;
    if (x->time != y->time) return x->time < y->time ? -1 : 1;
    if (x->cam != y->cam) return x->cam < y->cam ? -1 : 1;
    if (x->type != y->type) return x->type < y->type ? -1 : 1;
    return memcmp(&x->x, &y->x, 4);
}

static int q_boxes(rec_pool_t *p, int cam, uint64_t from_us, uint64_t to_us, int limit, rec_box_t **out)
{
    *out = NULL;
    uint32_t from = (uint32_t)(from_us / 1000000), to = (uint32_t)((to_us + 999999) / 1000000);
    if (limit <= 0 || limit > 1000000) limit = 1000000;
    if (!p->members) return boxes_one(p, cam, from, to, limit, out);
    rec_pool_t *ms[MEMBERS_MAX];
    int nm = rec_pool_members(p, ms, MEMBERS_MAX), n = 0;
    /* `limit` holds for the whole search, not for each member */
    for (int k = 0; k < nm && n < limit; ++k) {
        rec_box_t *e = NULL;
        int ne = boxes_one(ms[k], cam, from, to, limit - n, &e);
        if (ne > 0) {
            rec_box_t *r = realloc(*out, (size_t)(n + ne) * sizeof *r);
            if (r) {
                memcpy(r + n, e, (size_t)ne * sizeof *e);
                *out = r;
                n += ne;
            }
        }
        free(e);
    }
    if (n < 2) return n;
    qsort(*out, (size_t)n, sizeof **out, cmp_bx);
    int k = 0;
    for (int i = 1; i < n; ++i) {
        rec_box_t *a = &(*out)[k], *b = &(*out)[i];
        if (cmp_bx(a, b)) (*out)[++k] = *b;
    }
    n = k + 1;
    return n < limit ? n : limit;
}

/* ---- plans ------------------------------------------------------------------------------ */

void rec_plan_free(rec_plan_t *pl)
{
    free(pl->p);
    free(pl->init);
    for (int i = 0; i < pl->n_alt; ++i) free(pl->alt[i].init);
    free(pl->alt);
    memset(pl, 0, sizeof *pl);
}

static int piece_add(rec_plan_t *pl, int *cap, const rec_chunk_t *c, const rec_frag_t *f, uint8_t src)
{
    if (pl->n == *cap) {
        *cap = *cap ? *cap * 2 : 256;
        rec_piece_t *r = realloc(pl->p, (size_t)*cap * sizeof *r);
        if (!r) return -1;
        pl->p = r;
    }
    rec_piece_t *x = &pl->p[pl->n++];
    x->chunk = c->no;
    x->use = c->use;
    x->off = f->off;
    x->size = f->size & REC_FRAG_SIZE_MASK;
    x->chunk_start_us = c->start_us;
    x->t_ms = f->t_ms;
    x->dur_ms = f->dur_ms;
    x->key = !!(f->size & REC_FRAG_KEY);
    x->gap = !!(f->size & REC_FRAG_GAP);
    x->src = src;
    pl->bytes += x->size;
    return 0;
}

static uint8_t *read_init(rec_pool_t *p, const rec_chunk_t *c)
{
    if (!c->init_len || c->init_len > (1u << 16)) return NULL;
    char path[300];
    rec_pool_chunk_path(p, c->no, path, sizeof path);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    uint8_t *b = malloc(c->init_len);
    if (b && pread_all(fd, b, c->init_len, REC_VGCH_SIZE) < 0) {
        free(b);
        b = NULL;
    }
    close(fd);
    return b;
}

/* A fragment's moof (malloc'ed, *len its size), parsed. */
static uint8_t *read_moof(int fd, uint32_t off, mp4_moof_t *m, uint32_t *len)
{
    uint8_t h[8];
    if (pread_all(fd, h, 8, off) < 0 || memcmp(h + 4, "moof", 4)) return NULL;
    uint32_t sz = rec_be32(h);
    if (sz < 8 || sz > MOOF_MAX) return NULL;
    uint8_t *b = malloc(sz);
    if (!b) return NULL;
    if (pread_all(fd, b, sz, off) < 0 || mp4_moof_parse(b, sz, m) < 0) {
        free(b);
        return NULL;
    }
    *len = sz;
    return b;
}

static int q_plan(rec_pool_t *p, int cam, int stream, uint64_t from, uint64_t to, int max, int cont, rec_plan_t *pl)
{
    memset(pl, 0, sizeof *pl);
    cref_t *cs;
    int nc = chunks_of(p, cam, stream, from, to, 0, &cs), cap = 0, done = 0;
    uint64_t taken_end = 0;             /* where the pieces so far end */
    for (int k = 0; k < nc && !done; ++k) {
        rec_chunk_t c;
        rec_frag_t *fr;
        rec_pool_t *m = cs[k].p;
        uint8_t src = cs[k].src;
        pthread_mutex_lock(&m->mu);
        int there = m->mounted;
        pthread_mutex_unlock(&m->mu);
        if (!there) {
            /* its target is gone: what it holds is not read */
            pl->offline |= REC_PLAN_OFFLINE | (pl->n ? 0 : REC_PLAN_OFFLINE_FIRST);
            continue;
        }
        int nf = rec_pool_frags(m, cs[k].idx, &c, &fr);
        if (nf <= 0) {
            free(fr);
            continue;
        }
        uint8_t *init = read_init(m, &c);
        if (!init) {
            free(fr);
            continue;
        }
        if (pl->init && !pl->n) {
            /* Nothing taken from the chunks before: this one's format counts. */
            free(pl->init);
            pl->init = NULL;
        }
        if (!pl->init) {
            pl->init = init;
            pl->init_len = c.init_len;
            pl->width = c.width;
            pl->height = c.height;
            if (mp4_init_codecs(init, c.init_len, pl->codecs, sizeof pl->codecs) < 0) pl->codecs[0] = 0;
            mp4_acodec_t ac;
            char mse[24];
            if (mp4_init_audio(init, c.init_len, &ac, &pl->arate, mse, sizeof mse) < 0) pl->arate = 0;
            pl->amse = pl->arate && mse[0];
        } else {
            int same = c.init_len == pl->init_len && !memcmp(init, pl->init, c.init_len);
            free(init);
            if (!same) {
                pl->format_change = 1;
                pl->next_us = c.start_us + (uint64_t)fr[0].t_ms * 1000;
                free(fr);
                break;
            }
        }
        for (int i = 0; i < nf; ++i) {
            uint64_t fs = c.start_us + (uint64_t)fr[i].t_ms * 1000, fe = fs + (uint64_t)fr[i].dur_ms * 1000;
            if (cont ? fs < from : fe <= from) continue;
            if (fs >= to) {
                done = 1;
                break;
            }
            if (pl->n) {
                /* Held on another target too (a redundant copy, the
                 * stream handed over): what the pieces already cover is
                 * not taken twice. */
                uint64_t tol = (uint64_t)fr[i].dur_ms * 500 < 250000 ? (uint64_t)fr[i].dur_ms * 500 : 250000;
                if (fe <= taken_end + tol) continue;
            }
            if (max && pl->n >= max) {
                pl->next_us = fs;
                done = 1;
                break;
            }
            if (!pl->n && !cont && !(fr[i].size & REC_FRAG_KEY)) {
                /* Start at the keyframe before it. */
                int j = i;
                while (j > 0 && !(fr[j].size & REC_FRAG_KEY)) --j;
                for (; j < i; ++j) piece_add(pl, &cap, &c, &fr[j], src);
            }
            if (piece_add(pl, &cap, &c, &fr[i], src) < 0) {
                done = 1;
                break;
            }
            if (fe > taken_end) taken_end = fe;
        }
        free(fr);
    }
    free(cs);
    if (pl->n) {
        char path[300];
        rec_pool_chunk_path(rec_piece_pool(p, &pl->p[0]), pl->p[0].chunk, path, sizeof path);
        int fd = open(path, O_RDONLY);
        mp4_moof_t m;
        uint32_t len;
        uint8_t *mf = fd >= 0 ? read_moof(fd, pl->p[0].off, &m, &len) : NULL;
        pl->first_tick = (int64_t)(pl->p[0].chunk_start_us * 9 / 100) +
                         (mf ? (int64_t)m.tfdt : (int64_t)pl->p[0].t_ms * 90);
        free(mf);
        if (fd >= 0) close(fd);
    }
    return 0;
}

static int still_there(rec_pool_t *p, const rec_piece_t *x)
{
    pthread_mutex_lock(&p->mu);
    int ok = p->mounted && x->chunk < p->n && p->tab[x->chunk].use == x->use && p->tab[x->chunk].state != RC_FREE;
    pthread_mutex_unlock(&p->mu);
    return ok;
}

int rec_q_send(rec_pool_t *p, const rec_plan_t *pl, int64_t base_tick, int gaps, uint32_t seq0, rec_sink_fn fn,
               void *user)
{
    int fd = -1, rc = 0, fd_src = -1;
    uint32_t fd_chunk = REC_NONE;
    uint64_t run = 0;
    uint8_t *buf = malloc(COPY_BLOCK);
    if (!buf) return -1;
    rec_pool_t *view = p;
    for (int i = 0; i < pl->n && !rc; ++i) {
        const rec_piece_t *x = &pl->p[i];
        p = rec_piece_pool(view, x);
        if (!still_there(p, x)) {
            rc = -1;
            break;
        }
        if (fd_chunk != x->chunk || fd_src != x->src) {
            if (fd >= 0) close(fd);
            char path[300];
            rec_pool_chunk_path(p, x->chunk, path, sizeof path);
            fd = open(path, O_RDONLY);
            fd_chunk = x->chunk;
            fd_src = x->src;
            if (fd < 0) {
                rc = -1;
                break;
            }
        }
        mp4_moof_t m;
        uint32_t msz;
        uint8_t *mf = read_moof(fd, x->off, &m, &msz);
        if (!mf || msz >= x->size) {
            free(mf);
            rc = -1;
            break;
        }
        int64_t abs = (int64_t)(x->chunk_start_us * 9 / 100) + (int64_t)m.tfdt;
        uint64_t t;
        if ((gaps & 0xF) == REC_GAPS_REMOVE) {
            t = run;
            run += m.dur;
        } else {
            t = abs > base_tick ? (uint64_t)(abs - base_tick) : 0;
        }
        /* The sound moves with the pictures: as far from them as in the
         * chunk, in its own timescale. */
        uint64_t ta = 0;
        if (m.a_n && pl->arate) {
            int64_t r = pl->arate, v = (int64_t)t * r / 90000 + ((int64_t)m.a_tfdt - (int64_t)m.tfdt * r / 90000);
            ta = v > 0 ? (uint64_t)v : 0;
        }
        if (gaps & REC_SEND_KEYS) {
            mp4_sample_t k;
            mp4_moof_sample(mf, &m, 0, &k);
            uint64_t at = x->off + m.data_offset;
            free(mf);
            if (!m.n || (k.flags & 0x10000) || m.data_offset + (uint64_t)k.size > x->size)
                continue;                               /* not a keyframe first */
            /* The keyframe lasts its whole GOP: a GOP longer than a
             * fragment (record.fragment_s, a full fragment) goes on in
             * fragments that do not start with a keyframe, which are left
             * out, so it lasts over them too, else the timeline has holes
             * and a player stops at each. */
            uint64_t dur = m.dur;
            int j = i + 1;
            while (j < pl->n && !pl->p[j].key) ++j;
            if (j > i + 1) {
                const rec_piece_t *y = &pl->p[j - 1];
                rec_frag_data_t yd;
                uint64_t xs = x->chunk_start_us + (uint64_t)x->t_ms * 1000;
                uint64_t ys = y->chunk_start_us + (uint64_t)y->t_ms * 1000;
                if (ys > xs && rec_q_read(view, y, 1, &yd) == 0) {
                    dur = (ys - xs) * 9 / 100 + yd.m.dur;
                    rec_frag_data_free(&yd);
                }
            }
            k.dur = dur > UINT32_MAX ? UINT32_MAX : (uint32_t)dur;
            k.cts = 0;
            k.flags = 0x02000000;                       /* depends on no other */
            uint8_t head[512];
            size_t hl = mp4_moof_size(1, 0);
            if (hl + 8 > sizeof head) {
                rc = -1;
                break;
            }
            mp4_moof_build(head, seq0 + (uint32_t)i, t, &k, 1, 0);
            uint32_t ml = 8 + k.size;
            head[hl] = (uint8_t)(ml >> 24);
            head[hl + 1] = (uint8_t)(ml >> 16);
            head[hl + 2] = (uint8_t)(ml >> 8);
            head[hl + 3] = (uint8_t)ml;
            memcpy(head + hl + 4, "mdat", 4);
            if (gaps & REC_SEND_SIZE) {
                rc = fn(user, NULL, hl + 8 + k.size);
                continue;
            }
            rc = fn(user, head, hl + 8);
            for (uint32_t done = 0; !rc && done < k.size;) {
                uint32_t n = k.size - done < COPY_BLOCK ? k.size - done : COPY_BLOCK;
                if (pread_all(fd, buf, n, (off_t)(at + done)) < 0) {
                    rc = -1;
                    break;
                }
                rc = fn(user, buf, n);
                done += n;
            }
            if (!rc && !still_there(p, x)) rc = -1;
            continue;
        }
        mp4_moof_patch_av(mf, &m, seq0 + (uint32_t)i, t, ta);
        if (gaps & REC_SEND_NO_AUDIO) mp4_moof_hide_audio(mf, &m);
        rc = fn(user, mf, msz);
        free(mf);
        for (uint32_t done = msz; !rc && done < x->size;) {
            uint32_t k = x->size - done < COPY_BLOCK ? x->size - done : COPY_BLOCK;
            if (pread_all(fd, buf, k, (off_t)x->off + done) < 0) {
                rc = -1;
                break;
            }
            rc = fn(user, buf, k);
            done += k;
        }
        /* The chunk may have been reused while it was read. */
        if (!rc && !still_there(p, x)) rc = -1;
    }
    if (fd >= 0) close(fd);
    free(buf);
    return rc;
}

void rec_frag_data_free(rec_frag_data_t *d)
{
    free(d->buf);
    memset(d, 0, sizeof *d);
}

int rec_q_read(rec_pool_t *v, const rec_piece_t *x, int first_only, rec_frag_data_t *out)
{
    memset(out, 0, sizeof *out);
    /* A view's piece is read from the target that holds it. */
    rec_pool_t *p = rec_piece_pool(v, x);
    if (!p || !still_there(p, x)) return -1;
    char path[300];
    rec_pool_chunk_path(p, x->chunk, path, sizeof path);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    uint32_t msz;
    uint8_t *mf = read_moof(fd, x->off, &out->m, &msz);
    int rc = -1;
    if (mf && msz < x->size && out->m.n && out->m.data_offset >= msz &&
        (uint64_t)out->m.data_offset + out->m.data_size <= x->size) {
        uint32_t want = x->size;
        if (first_only) {
            mp4_sample_t s0;
            mp4_moof_sample(mf, &out->m, 0, &s0);
            want = out->m.data_offset + s0.size;
        }
        uint8_t *b = want <= x->size ? realloc(mf, want) : NULL;
        if (b) {
            mf = b;
            if (pread_all(fd, b + msz, want - msz, (off_t)x->off + msz) == 0 && still_there(p, x)) {
                out->buf = b;
                out->len = want;
                out->data_at = out->m.data_offset;
                out->n = first_only ? 1 : out->m.n;
                out->tick = (int64_t)(x->chunk_start_us * 9 / 100) + (int64_t)out->m.tfdt;
                mf = NULL;
                rc = 0;
            }
        }
    }
    free(mf);
    close(fd);
    if (rc < 0) memset(out, 0, sizeof *out);
    return rc;
}

int rec_q_export_init(const rec_plan_t *pl, uint64_t from, uint64_t to, int gaps, mp4_buf_t *out)
{
    if (!pl->n || !pl->init) return -1;
    uint64_t first_us = (uint64_t)pl->first_tick * 100 / 9;
    int64_t media = (int64_t)(from * 9 / 100) - pl->first_tick;
    if (media < 0) media = 0;
    const rec_piece_t *l = &pl->p[pl->n - 1];
    uint64_t last_end = l->chunk_start_us + ((uint64_t)l->t_ms + l->dur_ms) * 1000;
    uint64_t start = from > first_us ? from : first_us, end = to < last_end ? to : last_end, dur_us = 0;
    if ((gaps & 0xF) == REC_GAPS_REMOVE) {
        uint64_t all = 0;
        for (int i = 0; i < pl->n; ++i) all += (uint64_t)pl->p[i].dur_ms * 1000;
        uint64_t cut = (start - first_us) + (last_end > end ? last_end - end : 0);
        dur_us = all > cut ? all - cut : 0;
    } else if (end > start) {
        dur_us = end - start;
    }
    return mp4_init_edit(pl->init, pl->init_len, media, dur_us / 1000, out);
}

int rec_q_export_sidx(const rec_plan_t *pl, int gaps, mp4_buf_t *out)
{
    if (!pl->n || pl->n > 0xFFFF) return pl->n ? 0 : -1;    /* more than one sidx holds: none */
    size_t box = mp4_full_box_open(out, "sidx", 1, 0);
    mp4_u32(out, 1);                                    /* reference_ID: the track */
    mp4_u32(out, MP4_TIMESCALE);                        /* the track's: players expect it */
    mp4_u64(out, 0);                                    /* earliest_presentation_time */
    mp4_u64(out, 0);                                    /* first_offset: the first moof follows */
    mp4_u16(out, 0);
    mp4_u16(out, (uint16_t)pl->n);
    for (int i = 0; i < pl->n; ++i) {
        const rec_piece_t *x = &pl->p[i];
        uint64_t d = x->dur_ms;
        if ((gaps & 0xF) != REC_GAPS_REMOVE && i + 1 < pl->n) {
            uint64_t a = x->chunk_start_us / 1000 + x->t_ms, b = pl->p[i + 1].chunk_start_us / 1000 + pl->p[i + 1].t_ms;
            d = b > a ? b - a : 0;
        }
        mp4_u32(out, x->size & 0x7FFFFFFF);             /* reference_type 0: media */
        mp4_u32(out, (uint32_t)(d * 90));
        mp4_u32(out, x->key ? 0x90000000u : 0);         /* starts_with_SAP, SAP_type 1 */
    }
    mp4_box_close(out, box);
    return out->err ? -1 : 0;
}

/* ---- channels in and out, the store's numbers inside (rec_ids.h) ---------------------- */

/* A channel no camera number of the store is mapped to: nothing recorded. */
#define STORE_CAM(cam, none) \
    int st_ = rec_ids_store1(cam);    \
    if (st_ < 0) return none

int rec_q_days(rec_pool_t *p, int cam, int stream, int year, int month, uint32_t *mask)
{
    *mask = 0;
    STORE_CAM(cam, 0);
    return q_days(p, st_, stream, year, month, mask);
}

int rec_q_spans(rec_pool_t *p, int cam, int stream, uint64_t from, uint64_t to, rec_span_t **out)
{
    *out = NULL;
    STORE_CAM(cam, 0);
    if (stream == REC_AUTO) return q_spans_any(p, st_, from, to, out);
    return q_spans(p, st_, stream, from, to, 0, out);
}

int rec_q_spans_online(rec_pool_t *p, int cam, int stream, uint64_t from, uint64_t to, rec_span_t **out)
{
    *out = NULL;
    STORE_CAM(cam, 0);
    return q_spans(p, st_, stream, from, to, 1, out);
}

int rec_q_auto(rec_pool_t *p, int cam, uint64_t at, int dir, uint64_t *bound)
{
    *bound = dir > 0 ? UINT64_MAX : 0;
    STORE_CAM(cam, -1);
    return q_auto(p, st_, at, dir, bound);
}

int rec_q_segments(rec_pool_t *p, int cam, int stream, uint64_t from, uint64_t to, rec_seg_t **out)
{
    *out = NULL;
    STORE_CAM(cam, 0);
    int n = q_segments(p, st_, stream, from, to, out);
    if (n <= 0) return n;
    /* The events in each: one look at the log for all of them. */
    rec_event_t *ev = NULL;
    uint64_t a = (*out)[0].from_us > SEG_LOOK_US ? (*out)[0].from_us - SEG_LOOK_US : 0;
    int ne = q_events(p, st_, 0, a, (*out)[n - 1].to_us, 0, 100000, &ev);
    for (int i = 0, j0 = 0; i < n; ++i) {
        rec_seg_t *s = &(*out)[i];
        while (j0 < ne && ev[j0].time_us + (uint64_t)ev[j0].dur_ms * 1000 + 24ull * 3600 * 1000000 < s->from_us) ++j0;
        for (int j = j0; j < ne && ev[j].time_us < s->to_us; ++j)
            if (ev[j].time_us + (uint64_t)ev[j].dur_ms * 1000 >= s->from_us && ev[j].type < 32)
                s->events |= 1u << ev[j].type;
    }
    free(ev);
    return n;
}

int rec_q_events(rec_pool_t *p, int cam, int type, uint64_t from, uint64_t to, int newest_first, int limit,
                 rec_event_t **out)
{
    *out = NULL;
    STORE_CAM(cam, 0);
    int n = q_events(p, st_, type, from, to, newest_first, limit, out), k = 0;
    /* A store number no channel has now (a camera a Mode took off): its
     * events are not any channel's. One map for all of them. */
    rec_ids_map_t m;
    rec_ids_get(&m);
    for (int i = 0; i < n; ++i) {
        int c = rec_ids_m_chan1(&m, (*out)[i].cam);
        if (c < 0) continue;
        (*out)[k] = (*out)[i];
        (*out)[k++].cam = (uint8_t)c;
    }
    return n < 0 ? n : k;
}

int rec_q_plates(rec_pool_t *p, int cam, uint64_t from, uint64_t to, const char *match, int newest_first, int limit,
                 rec_plate_q_t **out)
{
    *out = NULL;
    STORE_CAM(cam, 0);
    int n = q_plates(p, st_, from, to, match, newest_first, limit, out), k = 0;
    rec_ids_map_t m;
    rec_ids_get(&m);
    for (int i = 0; i < n; ++i) {
        int c = rec_ids_m_chan1(&m, (*out)[i].pl.cam);
        if (c < 0) continue;
        (*out)[k] = (*out)[i];
        (*out)[k++].pl.cam = (uint8_t)c;
    }
    return n < 0 ? n : k;
}

int rec_q_boxes(rec_pool_t *p, int cam, uint64_t from, uint64_t to, int limit, rec_box_t **out)
{
    *out = NULL;
    STORE_CAM(cam, 0);
    int n = q_boxes(p, st_, from, to, limit, out), k = 0;
    rec_ids_map_t m;
    rec_ids_get(&m);
    for (int i = 0; i < n; ++i) {
        int c = rec_ids_m_chan1(&m, (*out)[i].cam);
        if (c < 0) continue;
        (*out)[k] = (*out)[i];
        (*out)[k++].cam = (uint8_t)c;
    }
    return n < 0 ? n : k;
}

int rec_q_plan(rec_pool_t *p, int cam, int stream, uint64_t from, uint64_t to, int max, int cont, rec_plan_t *pl)
{
    STORE_CAM(cam, (memset(pl, 0, sizeof *pl), 0));
    return q_plan(p, st_, stream, from, to, max, cont, pl);
}

/* How two init segments' pictures compare, their sound (put on, taken off)
 * aside: 0 the same, 1 other parameter sets, -1 another format. */
static int picture_cmp(const uint8_t *a, size_t al, const uint8_t *b, size_t bl)
{
    if (al == bl && !memcmp(a, b, al)) return 0;
    mp4_track_t x, y;
    if (mp4_init_track(a, al, &x) < 0 || mp4_init_track(b, bl, &y) < 0 || x.codec != y.codec || x.width != y.width ||
        x.height != y.height)
        return -1;
    if (x.n_ps != y.n_ps) return 1;
    for (int i = 0; i < x.n_ps; ++i)
        if (x.ps_len[i] != y.ps_len[i] || memcmp(x.ps[i], y.ps[i], x.ps_len[i])) return 1;
    return 0;
}

/* The plan's number for `init` (taken over or freed): 0 its own, 1.. one
 * of `alt`; -1 another format, -2 no memory. */
static int plan_ps(rec_plan_t *pl, uint8_t *init, uint32_t len)
{
    int r = picture_cmp(init, len, pl->init, pl->init_len), at = r ? -1 : 0;
    for (int i = 0; r > 0 && at < 0 && i < pl->n_alt; ++i)
        if (!picture_cmp(init, len, pl->alt[i].init, pl->alt[i].len)) at = i + 1;
    if (r > 0 && at < 0 && pl->n_alt < UINT8_MAX) {
        void *v = realloc(pl->alt, (size_t)(pl->n_alt + 1) * sizeof *pl->alt);
        if (v) {
            pl->alt = v;
            pl->alt[pl->n_alt].init = init;
            pl->alt[pl->n_alt].len = len;
            return ++pl->n_alt;
        }
        at = -2;
    }
    free(init);
    return at;
}

static int plan_step(rec_pool_t *p, int cam, int stream, uint64_t from, uint64_t to, uint64_t step, int max,
                     int (*pick)(uint64_t, int, int), int a, int b, rec_plan_t *pl)
{
    cref_t *cs;
    int nc = chunks_of(p, cam, stream, from, to, 1, &cs), cap = 0, done = 0, rc = 0, ps = 0;
    uint64_t next = from;
    for (int k = 0; k < nc && !done; ++k) {
        rec_chunk_t c;
        rec_frag_t *fr;
        int mounted;
        if (cref_chunk(&cs[k], &c, &mounted) < 0 || !mounted || c.end_us <= next) continue;
        int nf = rec_pool_frags(cs[k].p, cs[k].idx, &c, &fr), checked = 0;
        for (int i = 0; i < nf && !done; ++i) {
            uint64_t fs = c.start_us + (uint64_t)fr[i].t_ms * 1000;
            if (fs >= to) break;
            if (fs < next || !(fr[i].size & REC_FRAG_KEY) || (pick && !pick(fs, a, b))) continue;
            if (!checked) {
                uint8_t *init = read_init(cs[k].p, &c);
                if (!init) break;
                checked = 1;
                if (pl->init) {
                    ps = plan_ps(pl, init, c.init_len);
                    if (ps < 0) {
                        if (ps == -2) rc = -1;
                        pl->format_change = 1;
                        pl->next_us = fs;
                        done = 1;
                        break;
                    }
                } else {
                    pl->init = init;
                    pl->init_len = c.init_len;
                    pl->width = c.width;
                    pl->height = c.height;
                }
            }
            if (pl->n >= max) {
                pl->next_us = fs;
                done = 1;
            } else if (piece_add(pl, &cap, &c, &fr[i], cs[k].src) < 0) {
                rc = -1;
                done = 1;
            } else {
                pl->p[pl->n - 1].ps = (uint8_t)ps;
            }
            /* the steps stay even while the keyframes come unevenly; after
             * a gap they start again */
            next = fs >= next + step ? fs + step : next + step;
        }
        free(fr);
    }
    free(cs);
    return rc;
}

int rec_q_plan_step(rec_pool_t *p, int cam, int stream, uint64_t from, uint64_t to, uint64_t step, int max,
                    int (*pick)(uint64_t, int, int), int a, int b, rec_plan_t *pl)
{
    memset(pl, 0, sizeof *pl);
    STORE_CAM(cam, 0);
    int rc = plan_step(p, st_, stream, from, to, step, max, pick, a, b, pl);
    if (rc < 0) rec_plan_free(pl);
    return rc;
}

int rec_q_key_size(rec_pool_t *v, const rec_piece_t *x, uint32_t *size)
{
    rec_pool_t *p = rec_piece_pool(v, x);
    if (!p || !still_there(p, x)) return -1;
    char path[300];
    rec_pool_chunk_path(p, x->chunk, path, sizeof path);
    int fd = open(path, O_RDONLY), rc = -1;
    if (fd < 0) return -1;
    mp4_moof_t m;
    uint32_t len;
    uint8_t *mf = read_moof(fd, x->off, &m, &len);
    if (mf && m.n) {
        mp4_sample_t s;
        mp4_moof_sample(mf, &m, 0, &s);
        *size = s.size;
        rc = 0;
    }
    free(mf);
    close(fd);
    return rc;
}

static uint64_t piece_start(const rec_piece_t *x) { return x->chunk_start_us + (uint64_t)x->t_ms * 1000; }

int rec_q_plan_ranges(rec_pool_t *p, int cam, int stream, const rec_span_t *r, int n, int max, int cont,
                      rec_plan_t *pl)
{
    memset(pl, 0, sizeof *pl);
    for (int i = 0; i < n && !pl->next_us; ++i) {
        if (max && pl->n >= max) {
            pl->next_us = r[i].from_us;
            break;
        }
        rec_plan_t s;
        if (rec_q_plan(p, cam, stream, r[i].from_us, r[i].to_us, max ? max - pl->n : 0, cont && !i, &s) < 0) {
            rec_plan_free(pl);
            return -1;
        }
        if (!s.n) {
            if (s.offline) pl->offline |= REC_PLAN_OFFLINE | (pl->n ? 0 : REC_PLAN_OFFLINE_FIRST);
            rec_plan_free(&s);
            continue;
        }
        if (!pl->n) {
            s.offline |= pl->offline;
            rec_plan_free(pl);
            *pl = s;
            continue;
        }
        pl->offline |= s.offline ? REC_PLAN_OFFLINE : 0;
        if (s.init_len != pl->init_len || memcmp(s.init, pl->init, s.init_len)) {
            pl->format_change = 1;
            pl->next_us = piece_start(&s.p[0]);     /* a keyframe: the range may start inside its GOP */
            rec_plan_free(&s);
            break;
        }
        /* A range starting where the one before ended starts at that
         * one's last keyframe: what is there already is not taken twice. */
        const rec_piece_t *l = &pl->p[pl->n - 1];
        uint64_t last = piece_start(l);
        int k = 0;
        while (k < s.n && piece_start(&s.p[k]) <= last) ++k;
        rec_piece_t *np = realloc(pl->p, (size_t)(pl->n + s.n - k) * sizeof *np);
        if (!np) {
            rec_plan_free(&s);
            rec_plan_free(pl);
            return -1;
        }
        pl->p = np;
        for (; k < s.n; ++k) {
            pl->p[pl->n++] = s.p[k];
            pl->bytes += s.p[k].size;
        }
        pl->format_change = s.format_change;
        pl->next_us = s.next_us;
        rec_plan_free(&s);
    }
    return 0;
}

/* ---- a still -------------------------------------------------------------------------------- */

int rec_q_keyframe(rec_pool_t *p, int cam, int stream, uint64_t at_us, uint64_t within_us, uint8_t **au, size_t *len,
                   vg_codec_t *codec, vg_stream_info_t *si, uint64_t *key_us)
{
    *au = NULL;
    *len = 0;
    rec_plan_t pl;
    int k = -1;
    /* the first keyframe at or after `at`: the moment itself, not the
     * GOP's start seconds before it (a person walking in is not there yet) */
    if (rec_q_plan(p, cam, stream, at_us, at_us + (within_us ? within_us : 1), 64, 1, &pl) == 0) {
        for (int i = 0; i < pl.n && k < 0; ++i)
            if (pl.p[i].key) k = i;
        if (k < 0) rec_plan_free(&pl);
    }
    if (k < 0) {
        if (rec_q_plan(p, cam, stream, at_us, at_us + 1, 1, 0, &pl) < 0) return -1;
        for (int i = 0; i < pl.n && k < 0; ++i)
            if (pl.p[i].key) k = i;
    }
    int rc = -1;
    mp4_track_t trk;
    rec_frag_data_t fd;
    int ok = k >= 0 && pl.init && mp4_init_track(pl.init, pl.init_len, &trk) == 0;
    int sps = ok && trk.codec == VG_CODEC_H265 ? 1 : 0;        /* H.265: VPS, SPS, PPS */
    if (ok && trk.n_ps > sps && sps_parse(trk.codec, trk.ps[sps], trk.ps_len[sps], si) == 0 &&
        rec_q_read(p, &pl.p[k], 1, &fd) == 0) {
        mp4_sample_t sm;
        mp4_moof_sample(fd.buf, &fd.m, 0, &sm);
        size_t pre = 0;
        for (int i = 0; i < trk.n_ps; ++i) pre += 4 + trk.ps_len[i];
        if (fd.n && (uint64_t)fd.data_at + sm.size <= fd.len && (*au = malloc(pre + sm.size))) {
            uint8_t *d = *au;
            for (int i = 0; i < trk.n_ps; ++i) {
                memcpy(d, "\0\0\0\1", 4);
                memcpy(d + 4, trk.ps[i], trk.ps_len[i]);
                d += 4 + trk.ps_len[i];
            }
            memcpy(d, fd.buf + fd.data_at, sm.size);
            /* the stored 4-byte lengths become start codes */
            rc = 0;
            for (uint32_t at = 0; at < sm.size;) {
                if (sm.size - at < 4) { rc = -1; break; }
                uint32_t l = (uint32_t)d[at] << 24 | (uint32_t)d[at + 1] << 16 | (uint32_t)d[at + 2] << 8 | d[at + 3];
                if (!l || l > sm.size - at - 4) { rc = -1; break; }
                memcpy(d + at, "\0\0\0\1", 4);
                at += 4 + l;
            }
            if (rc == 0) {
                *len = pre + sm.size;
                *codec = trk.codec;
                if (key_us) *key_us = pl.p[k].chunk_start_us + (uint64_t)pl.p[k].t_ms * 1000;
            } else {
                free(*au);
                *au = NULL;
            }
        }
        rec_frag_data_free(&fd);
    }
    rec_plan_free(&pl);
    return rc;
}
