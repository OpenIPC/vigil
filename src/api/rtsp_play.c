/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rtsp_play.c — a recording played to one RTSP client (docs/rtsp.md,
 * "Recordings"; ONVIF Streaming Specification, 6 "Playback").
 *
 * A thread per client: it reads the store (rec_replay.h), paces the units
 * by the clock and the speed asked for (Rate-Control yes, the default) or
 * sends them as fast as the client takes them (Rate-Control no), and
 * packetizes them into the session's own ring with the server's
 * packetizer (rtsp_int.h). The server thread sends the ring to the client
 * as it does a camera's; nothing in the ring is overwritten before the
 * client took it: when it is full, this thread waits. Disk reads happen
 * here only, never on the server thread.
 *
 * Every access unit's first packet carries ONVIF's replay header
 * extension (0xABAC): the recording's own time as NTP, C (a keyframe), E
 * (the last before a gap or the end), D (not after the one before it:
 * a new PLAY, each reverse GOP), T (nothing more), and the PLAY's CSeq.
 * A unit is held back until the next of its own track is read, so that
 * its E and T can be said; the units read meanwhile wait behind it in
 * one queue, in time order, so each still goes out when it is due.
 *
 * RTP times: with Rate-Control no, the recording's times (6.6.3); with
 * it, when the client is to show each picture (RFC 2326 Appendix B): the
 * recording's time divided by the speed, going on over gaps.
 */
#define _DEFAULT_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "audio_fmt.h"
#include "log.h"
#include "rec_read.h"
#include "rec_replay.h"
#include "rec_store.h"
#include "rtsp_int.h"
#include "vg_thread.h"

#define PLAY_RING_MAIN  (1u << 20)
#define PLAY_RING_SUB   (512u << 10)
#define PLAY_RING_MAX   (4u << 20)
#define KEYS_PER_S      8                   /* fast forward and back: keyframes a second, at most */
#define FULL_MAX_Q      (4 * 4)             /* every picture up to 4x; faster, keyframes */
#define POLL_US         250000ull           /* at the end of what is recorded: look again */
#define STEP_MIN_US     10000
#define STEP_MAX_US     200000
#define Q_MAX           1024                /* units read and not sent yet, at most: more than either
                                               track has in RR_GAP_US, after which the other one's
                                               last unit goes (front_ready) */

static atomic_int g_players;

typedef struct {
    rr_unit_t u;                            /* data malloc'ed */
    int       e, t;                         /* the E and T bits to send */
    int       other;                        /* recorded in another codec (video) or sound (audio) than the SDP's */
} unit_t;

struct rs_play {
    pthread_t       th;
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    int             stop;
    int             ch, sub;
    uint64_t        start_us, end_us;
    /* the format, found by the thread first */
    int             probe;                  /* RSP_* */
    rr_format_t     fmt;
    uint64_t        first_us;
    rs_stream_t    *st;
    /* the PLAY asked for, and answered */
    rs_play_req_t   req;
    unsigned        req_gen, ack_gen;
    rs_play_ack_t   ack;
    int             paused;
    /* the thread's own */
    rr_t           *rr;
    rs_play_req_t   cur;                    /* the PLAY being played */
    int             dir;
    unit_t          next;                   /* the next read, not queued yet */
    int             have_next;
    unit_t          q[Q_MAX];               /* read and not sent yet, in time order */
    int             nq;
    int             gop_after_gap;          /* back: the GOP being sent follows a gap */
    int             ended;                  /* T sent */
    int             fmt_end;                /* the recording changes codec here: nothing more on this SDP */
    int             disc;                   /* the next unit sent gets D */
    uint64_t        m_ref;                  /* Rate-Control no: the recording's time at the RTP base */
    uint32_t        vbase, abase;
    /* Rate-Control yes: the playback clock (us) against the recording's */
    int64_t         seg_m, seg_p, last_p, last_step;
    int             have_seg, rev_gap;
    uint64_t        wall0;                  /* monotonic us when the clock was at p_anchor */
    int64_t         p_anchor;
    uint64_t        units;
    /* VIGIL_DEBUG: how this play keeps up (dbg_report) */
    uint64_t        dbg_at, dbg_units, dbg_read_us, dbg_late_us;
};

static uint64_t mono_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

/* Wait on p->cv until `until_us` (monotonic; 0: until signalled), p->mu held. */
static void wait_until(rs_play_t *p, uint64_t until_us)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    uint64_t now = mono_us(), d = until_us > now ? until_us - now : 0;
    if (!until_us) d = 1000000;
    if (!d) return;
    ts.tv_sec += (time_t)(d / 1000000);
    ts.tv_nsec += (long)(d % 1000000) * 1000;
    if (ts.tv_nsec >= 1000000000) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000;
    }
    pthread_cond_timedwait(&p->cv, &p->mu, &ts);
}

/* Something for the thread to do besides what it does: a new PLAY, a
 * PAUSE, the end. Locked. */
static int interrupted(const rs_play_t *p) { return p->stop || p->paused || p->req_gen != p->ack_gen; }

static void unit_free(unit_t *u)
{
    free(u->u.data);
    memset(u, 0, sizeof *u);
}

static void drop_units(rs_play_t *p)
{
    for (int i = 0; i < p->nq; i++) unit_free(&p->q[i]);
    p->nq = 0;
    if (p->have_next) unit_free(&p->next);
    p->have_next = 0;
}

/* Where a play goes on from: the first picture not sent yet (queued, or
 * read and not queued), else the first unit (p->mu held); 0: nothing. */
static uint64_t unsent_at(const rs_play_t *p)
{
    for (int i = 0; i < p->nq; i++)
        if (!p->q[i].u.audio) return p->q[i].u.t_us;
    if (p->have_next && !p->next.u.audio) return p->next.u.t_us;
    return p->nq ? p->q[0].u.t_us : p->have_next ? p->next.u.t_us : 0;
}

/* ---- reading -------------------------------------------------------------------------- */

static int store_ready(void)
{
    rec_store_status_t *s = malloc(sizeof *s);
    if (!s) return 0;
    rec_store_status(s);
    int ok = s->state == RP_READY || s->state == RP_READONLY || s->state == RP_OFFLINE;
    free(s);
    return ok;
}

static void do_probe(rs_play_t *p)
{
    int rc = RSP_NOTREADY;
    rr_format_t f;
    uint64_t first = 0;
    uint64_t t0 = mono_us();
    int ready = store_ready();
    uint64_t t1 = mono_us();
    if (ready) {
        rec_pool_t *pool = rec_store_pool();
        rc = RSP_NONE;
        /* the URL's start, or the oldest video; a start after everything
         * recorded: the newest before it (more may come) */
        if (rr_probe(pool, p->ch + 1, p->sub, p->start_us, 1, &f, &first) == 0 ||
            (p->start_us && rr_probe(pool, p->ch + 1, p->sub, p->start_us, -1, &f, &first) == 0))
            rc = RSP_OK;
    }
    pthread_mutex_lock(&p->mu);
    if (rc == RSP_OK) {
        p->fmt = f;
        p->first_us = p->start_us ? p->start_us : first;
    }
    p->probe = rc;
    pthread_mutex_unlock(&p->mu);
    if (vg_debug())
        vg_log("rtsp: debug: CAM%d%s playback probe: %d in %llu ms (store status %llu ms)", p->ch + 1,
               p->sub ? " sub" : "", rc, (unsigned long long)((mono_us() - t0) / 1000),
               (unsigned long long)((t1 - t0) / 1000));
    rs_wake();
}

/* How a PLAY reads: the mode, and how far apart keyframes are kept. */
static rr_mode_t mode_of(const rs_play_req_t *r, uint64_t *step)
{
    int q = r->scale_q < 0 ? -r->scale_q : r->scale_q;
    uint64_t intra = r->intra_ms ? (uint64_t)r->intra_ms * 1000 : 0;
    *step = intra;
    if (r->scale_q < 0) {
        if (!r->ratectl && !r->intra_ms) return RR_REV_GOPS;
        if (r->ratectl) {
            uint64_t s = (uint64_t)q * 1000000 / 4 / KEYS_PER_S;
            if (s > *step) *step = s;
        }
        return RR_REV_KEYS;
    }
    if (r->intra_ms) return RR_FWD_KEYS;
    if (r->ratectl && q > FULL_MAX_Q) {
        *step = (uint64_t)q * 1000000 / 4 / KEYS_PER_S;
        return RR_FWD_KEYS;
    }
    return RR_FWD;
}

/* The next unit within the PLAY's range: 1, 0 nothing now, -1 the range's end. */
static int fetch(rs_play_t *p, unit_t *out)
{
    rr_unit_t u;
    if (!p->rr || rr_next(p->rr, &u) != 1) return 0;
    if (p->cur.to_us && (p->dir > 0 ? u.t_us >= p->cur.to_us : u.t_us < p->cur.to_us)) return -1;
    memset(out, 0, sizeof *out);
    out->u = u;
    /* What the client was told (st, fixed at SETUP) against what this unit
     * was recorded in: a camera set to another codec or sound between
     * recordings. */
    const rr_format_t *f = rr_format(p->rr);
    if (f && p->st) out->other = u.audio ? !audio_info_same(&f->ai, &p->st->ai) : f->codec != p->st->codec;
    out->u.data = malloc(u.len ? u.len : 1);
    if (!out->u.data) return 0;
    memcpy(out->u.data, u.data, u.len);
    return 1;
}

/* ---- the clock and the packets ---------------------------------------------------------- */

/* VIGIL_DEBUG: since the last report, how many units went, the time spent
 * reading them, and the latest send against when it was due. Every 2 s
 * while playing, and when a new PLAY replaces this one. */
static void dbg_report(rs_play_t *p, const char *why)
{
    if (!vg_debug() || !p->dbg_at) return;
    vg_log("rtsp: debug: CAM%d%s playback (%s, scale %d/4, %s): %llu units in %llu ms, reading %llu ms, "
           "latest send %llu ms late", p->ch + 1, p->sub ? " sub" : "", why, p->cur.scale_q,
           p->cur.ratectl ? "paced" : "as fast as taken", (unsigned long long)p->dbg_units,
           (unsigned long long)((mono_us() - p->dbg_at) / 1000), (unsigned long long)(p->dbg_read_us / 1000),
           (unsigned long long)(p->dbg_late_us / 1000));
    p->dbg_at = mono_us();
    p->dbg_units = p->dbg_read_us = p->dbg_late_us = 0;
}

/* The pacing clock as the sender reports read it (rs_stream_t.clk_*):
 * it read p_anchor at wall0. Called with p->mu held, st->lock not. */
static void clock_publish(rs_play_t *p)
{
    rs_stream_t *st = p->st;
    pthread_mutex_lock(&st->lock);
    st->clk_at = p->cur.ratectl ? p->wall0 : 0;
    st->clk_us = p->p_anchor;
    st->clk_vbase = p->vbase;
    st->clk_abase = p->abase;
    pthread_mutex_unlock(&st->lock);
}

/* Rate-Control yes: the playback clock at unit u (us), moving on over a gap. */
static int64_t play_clock(rs_play_t *p, const rr_unit_t *u, int gap)
{
    int q = p->cur.scale_q < 0 ? -p->cur.scale_q : p->cur.scale_q;
    if (!q) q = 4;
    int64_t m = (int64_t)u->t_us;
    if (!p->have_seg || gap) {
        int64_t step = p->last_step ? p->last_step : 40000;
        if (step < STEP_MIN_US) step = STEP_MIN_US;
        if (step > STEP_MAX_US) step = STEP_MAX_US;
        p->seg_p = p->have_seg ? p->last_p + step : 0;
        p->seg_m = m;
        p->have_seg = 1;
    }
    int64_t d = p->dir > 0 ? m - p->seg_m : p->seg_m - m;
    int64_t at = p->seg_p + d * 4 / q;
    if (!u->audio) {
        if (at > p->last_p) p->last_step = at - p->last_p;
        if (at > p->last_p || !p->units) p->last_p = at;
    }
    return at;
}

/* The replay header extension (Streaming Specification 6.3). */
static void make_ext(uint8_t ext[RS_EXT_LEN], uint64_t utc_us, int c, int e, int d, int t, uint8_t cseq)
{
    ext[0] = 0xAB;
    ext[1] = 0xAC;
    ext[2] = 0;
    ext[3] = 3;
    put32(ext + 4, (uint32_t)(utc_us / 1000000 + 2208988800u));
    put32(ext + 8, (uint32_t)(((utc_us % 1000000) << 32) / 1000000));
    ext[12] = (uint8_t)((c ? 0x80 : 0) | (e ? 0x40 : 0) | (d ? 0x20 : 0) | (t ? 0x10 : 0));
    ext[13] = cseq;
    ext[14] = ext[15] = 0;
}

/* Room for `need` bytes in the ring (st->lock held): 0; -1 when a new
 * PLAY came or the player ends meanwhile; -2 when it can never fit. A
 * unit larger than half the ring gets a larger ring once the client has
 * taken everything in this one. */
static int wait_room(rs_play_t *p, rs_stream_t *st, size_t need)
{
    for (;;) {
        int grow = need > st->size / 2 && st->size < PLAY_RING_MAX;
        if (grow && st->head == st->rpos) {
            size_t size = st->size;
            while (size < PLAY_RING_MAX && need > size / 2) size *= 2;
            uint8_t *ring = malloc(size);
            if (ring) {
                free(st->ring);
                st->ring = ring;
                st->size = size;
                st->head = st->tail = st->rpos = (st->head + size - 1) / size * size;
                grow = 0;
            }
        }
        if (need > st->size && !grow) return -2;
        if (!grow && st->head + need - st->rpos <= st->size) return 0;
        pthread_mutex_unlock(&st->lock);
        pthread_mutex_lock(&p->mu);
        int quit = p->stop || p->req_gen != p->ack_gen;
        pthread_mutex_unlock(&p->mu);
        pthread_mutex_lock(&st->lock);
        if (quit) return -1;
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 100000000;
        if (ts.tv_nsec >= 1000000000) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000;
        }
        pthread_cond_timedwait(&st->room, &st->lock, &ts);
    }
}

/* Send unit x: paced (Rate-Control yes), then into the ring when there
 * is room. 0, or -1 interrupted (p->mu held on return either way). */
static int send_unit(rs_play_t *p, unit_t *x)
{
    rr_unit_t *u = &x->u;
    rs_stream_t *st = p->st;
    int audio = u->audio;
    if (audio && (x->other || !p->cur.audio || st->ai.codec == VG_AUDIO_NONE)) return 0;
    if (!audio && !p->cur.video) return 0;
    int64_t rtp_us;
    if (p->cur.ratectl) {
        /* a new stretch of the clock after a gap: forward, at the unit
         * after it; back, at the GOP after the one that follows it */
        int gap = 0;
        if (!audio && p->dir > 0) {
            gap = u->gap_before;
        } else if (!audio && u->disc) {
            gap = p->rev_gap;
            p->rev_gap = u->gap_before;
        }
        int64_t at = play_clock(p, u, gap);
        int q = p->cur.scale_q < 0 ? -p->cur.scale_q : p->cur.scale_q;
        rtp_us = at + (p->dir > 0 ? ((int64_t)u->pts_us - (int64_t)u->t_us) * 4 / (q ? q : 4) : 0);
        if (!p->wall0) {
            p->wall0 = mono_us();
            p->p_anchor = at;
            clock_publish(p);
        }
        uint64_t due = p->wall0 + (uint64_t)(at > p->p_anchor ? at - p->p_anchor : 0);
        while (!interrupted(p) && mono_us() < due) wait_until(p, due);
        if (interrupted(p)) return -1;
        uint64_t now = mono_us();
        if (now > due && now - due > p->dbg_late_us) p->dbg_late_us = now - due;
    } else {
        rtp_us = (int64_t)u->pts_us - (int64_t)p->m_ref;
    }
    uint8_t ext[RS_EXT_LEN];
    make_ext(ext, u->pts_us, audio || u->key, x->e, !audio && (u->disc || p->disc), x->t, p->cur.cseq);
    pthread_mutex_unlock(&p->mu);

    size_t need = rs_room(u->len);
    pthread_mutex_lock(&st->lock);
    int room = wait_room(p, st, need);
    if (room == -1) {
        pthread_mutex_unlock(&st->lock);
        pthread_mutex_lock(&p->mu);
        return -1;
    }
    int fits = room == 0;
    if (fits) {
        uint64_t now = mono_us();
        if (audio) {
            uint32_t ts = p->abase + (uint32_t)(rtp_us * (int64_t)st->ai.rate / 1000000);
            rs_put_audio(st, ts, u->data, u->len, ext);
            st->a_last_ts = ts;
            st->a_last_at = now;
        } else {
            uint32_t ts = p->vbase + (uint32_t)(rtp_us * 9 / 100);
            rs_put_video(st, ts, u->key, u->data, u->len, ext);
            st->last_ts = ts;
            st->last_at = now;
        }
        if (x->t && !p->cur.onvif) st->bye = 1;
    } else {
        vg_log("rtsp: CAM%d %s playback: a picture of %zu bytes is too large to send", p->ch + 1,
               p->sub ? "sub" : "main", u->len);
    }
    pthread_mutex_unlock(&st->lock);
    rs_wake();
    pthread_mutex_lock(&p->mu);
    if (!audio) p->disc = 0;
    ++p->units;
    ++p->dbg_units;
    if (p->dbg_at && mono_us() - p->dbg_at >= 2000000) dbg_report(p, "going");
    return 0;
}

/* ---- a PLAY ------------------------------------------------------------------------------ */

static int recording_now(const rs_play_t *p)
{
    rec_stream_status_t s;
    rec_store_stream(p->ch, p->sub, &s);
    return s.writing || s.open;
}

/* Start what p->req asks (p->mu held; unlocked around the reads). */
static void start_play(rs_play_t *p)
{
    dbg_report(p, "replaced");
    p->dbg_at = mono_us();
    p->dbg_units = p->dbg_read_us = p->dbg_late_us = 0;
    rs_play_req_t r = p->req;
    unsigned gen = p->req_gen;
    int was = p->rr != NULL;
    int same = was && !r.has_range && r.scale_q == p->cur.scale_q && r.ratectl == p->cur.ratectl &&
               r.intra_ms == p->cur.intra_ms;
    rs_stream_t *st = p->st;
    if (same) {
        /* on from where it paused, the clock from now */
        p->cur.cseq = r.cseq;
        p->cur.video = r.video;
        p->cur.audio = r.audio;
        p->wall0 = 0;
        if (p->cur.ratectl && p->have_seg) {
            /* the clock on from where it stopped, from now: the PLAY's
             * sender report reads it already */
            p->p_anchor = p->last_p;
            p->wall0 = mono_us();
        }
        clock_publish(p);
        p->paused = 0;
        p->ack.from_us = unsent_at(p) ? unsent_at(p) : p->ack.from_us;
        p->ack.nothing = !p->nq && !p->have_next;
        pthread_mutex_lock(&st->lock);
        p->ack.seq = st->seq;
        p->ack.aseq = st->aseq;
        p->ack.ts = st->last_ts;
        p->ack.ats = st->a_last_ts;
        pthread_mutex_unlock(&st->lock);
        p->ack_gen = gen;
        rs_wake();
        return;
    }
    uint64_t from = r.has_range ? r.from_us : was ? (unsent_at(p) ? unsent_at(p) : p->ack.from_us) : p->first_us;
    if (!r.has_range && was) r.to_us = p->cur.to_us;
    drop_units(p);
    rr_close(p->rr);
    p->rr = NULL;
    p->cur = r;
    p->dir = r.scale_q < 0 ? -1 : 1;
    p->ended = p->fmt_end = 0;
    p->disc = 1;
    p->gop_after_gap = 0;
    p->have_seg = p->rev_gap = 0;
    p->last_p = p->last_step = 0;
    p->wall0 = 0;
    p->paused = 0;
    uint64_t step;
    rr_mode_t mode = mode_of(&r, &step);
    int audio = r.audio && mode == RR_FWD && (r.scale_q == 4 || !r.ratectl);
    pthread_mutex_unlock(&p->mu);

    /* What is in the ring is from before: gone. */
    pthread_mutex_lock(&st->lock);
    st->tail = st->rpos = st->head;
    st->bye = 0;
    st->ratectl = r.ratectl;
    uint32_t vb = st->last_ts + 3600, ab = st->a_last_ts + (st->ai.rate ? st->ai.rate / 25 : 320);
    uint16_t seq = st->seq, aseq = st->aseq;
    pthread_mutex_unlock(&st->lock);
    rr_t *rr = rr_open(rec_store_pool, p->ch + 1, p->sub, mode, from, step, audio);
    unit_t first;
    int got = rr ? 0 : -1;
    if (rr) {
        p->rr = rr;
        got = fetch(p, &first);
    }

    pthread_mutex_lock(&p->mu);
    p->vbase = vb;
    p->abase = ab;
    /* The clock starts now at 0, where the first unit is (play_clock): the
     * PLAY's sender report goes out before any packet and reads it. */
    p->p_anchor = 0;
    p->wall0 = p->cur.ratectl ? mono_us() : 0;
    clock_publish(p);
    if (got == 1) {
        p->next = first;
        p->have_next = 1;
        p->m_ref = first.u.t_us;
    } else {
        p->m_ref = from;
    }
    /* The RTP times go on from these (the next PLAY's bases follow them;
     * with Rate-Control the sender reports read the clock above). */
    pthread_mutex_lock(&st->lock);
    st->last_ts = vb;
    st->a_last_ts = ab;
    st->last_at = st->a_last_at = mono_us();
    pthread_mutex_unlock(&st->lock);
    p->ack.from_us = got == 1 ? first.u.t_us : from;
    p->ack.to_us = r.to_us;
    p->ack.seq = seq;
    p->ack.aseq = aseq;
    /* the RTP times at from_us: the bases (Rate-Control no: the first
     * unit's time is the reference; yes: the clock starts at it) */
    p->ack.ts = vb;
    p->ack.ats = ab;
    p->ack.nothing = got != 1 || (first.other && !first.u.audio);
    p->ack_gen = gen;
    rs_wake();
}

/* The queue's first unit sent and dropped (p->mu held): 0, or -1
 * interrupted (still queued). */
static int send_front(rs_play_t *p, int e, int t)
{
    unit_t *x = &p->q[0];
    x->e = e;
    x->t = t;
    if (send_unit(p, x) < 0) {
        x->e = x->t = 0;
        return -1;
    }
    /* back: whether the GOP this starts was recorded after a gap */
    if (!x->u.audio && p->dir < 0 && x->u.disc) p->gop_after_gap = x->u.gap_before;
    unit_free(x);
    memmove(p->q, p->q + 1, (size_t)(p->nq - 1) * sizeof *x);
    memset(&p->q[--p->nq], 0, sizeof *x);
    return 0;
}

/* The queue's first unit when its E is known: 1 with it, else 0. E is
 * on the last unit of a track before a gap: forward, a picture recorded
 * after one (gap_before) between it and the next of its track; back,
 * its GOP (the one it starts, or the one being sent) was recorded after
 * one and the next GOP begins. Known when the next of its track is
 * queued, or when the other track has gone on RR_GAP_US past it without
 * one: its own track has a gap there (sound that stops while the
 * pictures go on), and it is the last before it. */
static int front_ready(const rs_play_t *p, int *e)
{
    const unit_t *x = &p->q[0];
    int gap = 0;
    for (int i = 1; i < p->nq; i++) {
        const unit_t *y = &p->q[i];
        if (y->u.audio == x->u.audio) {
            if (!x->u.audio && p->dir < 0) gap = (x->u.disc ? x->u.gap_before : p->gop_after_gap) && y->u.disc;
            else if (!x->u.audio) gap = y->u.gap_before;
            *e = gap;
            return 1;
        }
        if (!y->u.audio && p->dir > 0 && y->u.gap_before) gap = 1;
        if (p->dir > 0 && y->u.t_us >= x->u.t_us + RR_GAP_US) {
            *e = 1;
            return 1;
        }
    }
    return 0;
}

/* Everything queued sent, the last of each track with E and T (p->mu
 * held): 0, or -1 interrupted. */
static int send_last(rs_play_t *p)
{
    while (p->nq) {
        int last = 1;
        for (int i = 1; i < p->nq && last; i++)
            if (p->q[i].u.audio == p->q[0].u.audio) last = 0;
        int e = 0;
        if (!last) front_ready(p, &e);
        if (send_front(p, last || e, last) < 0) return -1;
    }
    p->ended = 1;
    return 0;
}

/* Nothing at all that way: said to a plain client too (p->mu held). */
static void say_end(rs_play_t *p)
{
    p->ended = 1;
    if (!p->cur.onvif) {
        pthread_mutex_lock(&p->st->lock);
        p->st->bye = 1;
        pthread_mutex_unlock(&p->st->lock);
        rs_wake();
    }
}

/* One step of playing (p->mu held): a unit sent, one read, or a wait. */
static void play_step(rs_play_t *p)
{
    /* The first unit queued goes when the next of its track is read (its
     * E is known then): the units of the other track read meanwhile wait
     * behind it, and it goes out when it is due, not after them. */
    int e = 0;
    if (p->nq && (front_ready(p, &e) || p->nq == Q_MAX)) {
        /* Q_MAX: units of one track closer than RR_GAP_US/Q_MAX, never
         * recorded; a bound on the memory, not a way the play goes */
        send_front(p, e, 0);
        return;
    }
    if (!p->have_next) {
        unit_t u;
        pthread_mutex_unlock(&p->mu);
        uint64_t r0 = mono_us();
        int rc = fetch(p, &u);
        pthread_mutex_lock(&p->mu);
        p->dbg_read_us += mono_us() - r0;
        if (rc == 1) {
            /* kept through a PAUSE; a new PLAY drops it with the rest */
            p->next = u;
            p->have_next = 1;
        }
        if (interrupted(p)) return;
        if (rc != 1) {
            /* Nothing more now. The end when the range ends there, when
             * going back (the start of the recordings), or when the stream
             * is not being recorded; else more is coming. */
            int end = rc < 0 || p->dir < 0 || !recording_now(p);
            if (end && p->nq) {
                if (send_last(p) < 0) return;
                vg_log("rtsp: CAM%d %s playback: %s", p->ch + 1, p->sub ? "sub" : "main",
                       rc < 0 ? "the end of the range asked for" : p->dir < 0 ? "back at the start of the recordings"
                                                                          : "the end of the recording");
                return;
            }
            if (end && !p->ended) say_end(p);
            /* Forward more may be recorded (6.9: delivery goes on with
             * it); past the range's end or back past the start, not. */
            if (end && (rc < 0 || p->dir < 0)) wait_until(p, 0);
            else wait_until(p, mono_us() + POLL_US);
            return;
        }
    }
    unit_t *n = &p->next;
    if (n->other && !n->u.audio) {
        /* Recorded in another codec from here: packetized as the SDP's it
         * would be garbage. This stream ends here, as live ends when the
         * camera changes codec; the client describes it again. */
        if (p->nq) {
            if (send_last(p) < 0) return;
        } else if (!p->ended) {
            say_end(p);
        }
        p->fmt_end = 1;
        vg_log("rtsp: CAM%d %s playback: the recording changes codec here, the stream ends", p->ch + 1,
               p->sub ? "sub" : "main");
        return;
    }
    if (!n->u.audio && p->ended && p->dir > 0) {
        p->disc = 1;                    /* recorded again after the end: on, as a new section */
        p->ended = 0;
    }
    /* Into the queue in time order. The store gives a fragment's units
     * merged, but all of its sound before the next fragment's first
     * picture, and its last sound frames are recorded after that
     * picture: it goes before them. A track's own order stays as read
     * (pictures in decode order); back, there is no sound. */
    int at = p->nq;
    while (p->dir > 0 && at > 0 && p->q[at - 1].u.audio != n->u.audio && p->q[at - 1].u.t_us > n->u.t_us) --at;
    memmove(p->q + at + 1, p->q + at, (size_t)(p->nq - at) * sizeof *n);
    p->q[at] = *n;
    ++p->nq;
    p->have_next = 0;
}

static void *player(void *arg)
{
    vg_thread_name("rtsp-play");
    rs_play_t *p = arg;
    do_probe(p);
    pthread_mutex_lock(&p->mu);
    while (!p->stop) {
        if (p->req_gen != p->ack_gen) {
            start_play(p);
            continue;
        }
        if (!p->rr || p->paused || !p->st || p->fmt_end) {
            wait_until(p, 0);
            continue;
        }
        play_step(p);
    }
    pthread_mutex_unlock(&p->mu);
    drop_units(p);
    rr_close(p->rr);
    if (p->st) {
        free(p->st->ring);
        pthread_cond_destroy(&p->st->room);
        pthread_mutex_destroy(&p->st->lock);
        free(p->st);
    }
    pthread_cond_destroy(&p->cv);
    pthread_mutex_destroy(&p->mu);
    free(p);
    atomic_fetch_sub(&g_players, 1);
    return NULL;
}

/* ---- the server thread's side ------------------------------------------------------------- */

rs_play_t *rsp_new(int ch, int sub, uint64_t start_us, uint64_t end_us)
{
    rs_play_t *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->ch = ch;
    p->sub = sub;
    p->start_us = start_us;
    p->end_us = end_us;
    pthread_mutex_init(&p->mu, NULL);
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_cond_init(&p->cv, &ca);
    pthread_condattr_destroy(&ca);
    atomic_fetch_add(&g_players, 1);
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&a, 128 << 10);
    int rc = pthread_create(&p->th, &a, player, p);
    pthread_attr_destroy(&a);
    if (rc != 0) {
        atomic_fetch_sub(&g_players, 1);
        pthread_cond_destroy(&p->cv);
        pthread_mutex_destroy(&p->mu);
        free(p);
        return NULL;
    }
    return p;
}

int rsp_probe(rs_play_t *p, rr_format_t *f, uint64_t *first_us)
{
    pthread_mutex_lock(&p->mu);
    int rc = p->probe;
    if (rc == RSP_OK) {
        if (f) *f = p->fmt;
        if (first_us) *first_us = p->first_us;
    }
    pthread_mutex_unlock(&p->mu);
    return rc;
}

rs_stream_t *rsp_stream(rs_play_t *p)
{
    pthread_mutex_lock(&p->mu);
    rs_stream_t *st = p->st;
    pthread_mutex_unlock(&p->mu);
    if (st) return st;
    st = calloc(1, sizeof *st);
    size_t size = p->sub ? PLAY_RING_SUB : PLAY_RING_MAIN;
    uint8_t *ring = st ? malloc(size) : NULL;
    if (!ring) {
        free(st);
        return NULL;
    }
    pthread_mutex_init(&st->lock, NULL);
    pthread_cond_init(&st->room, NULL);
    st->used = 1;
    st->ch = p->ch;
    st->sub = p->sub;
    st->ring = ring;
    st->size = size;
    st->codec = p->fmt.codec;
    st->ai = p->fmt.ai;
    st->ssrc = rs_ssrc();
    st->seq = (uint16_t)(st->ssrc >> 7);
    st->assrc = rs_ssrc();
    if (st->assrc == st->ssrc) st->assrc ^= 1;
    st->aseq = (uint16_t)(st->assrc >> 9);
    st->last_ts = st->ssrc * 2654435761u;
    st->a_last_ts = st->assrc * 2654435761u;
    st->play = p;
    st->ratectl = 1;
    pthread_mutex_lock(&p->mu);
    p->st = st;
    pthread_cond_signal(&p->cv);
    pthread_mutex_unlock(&p->mu);
    return st;
}

static void poke(rs_play_t *p)
{
    pthread_cond_broadcast(&p->cv);
    rs_stream_t *st = p->st;
    if (st) {
        pthread_mutex_lock(&st->lock);
        pthread_cond_broadcast(&st->room);
        pthread_mutex_unlock(&st->lock);
    }
}

void rsp_play(rs_play_t *p, const rs_play_req_t *req)
{
    pthread_mutex_lock(&p->mu);
    p->req = *req;
    ++p->req_gen;
    pthread_mutex_unlock(&p->mu);
    poke(p);
}

int rsp_played(rs_play_t *p, rs_play_ack_t *ack)
{
    pthread_mutex_lock(&p->mu);
    int done = p->ack_gen == p->req_gen;
    if (done && ack) *ack = p->ack;
    pthread_mutex_unlock(&p->mu);
    return done ? RSP_OK : RSP_PENDING;
}

void rsp_pause(rs_play_t *p)
{
    pthread_mutex_lock(&p->mu);
    p->paused = 1;
    pthread_mutex_unlock(&p->mu);
    poke(p);
}

void rsp_free(rs_play_t *p)
{
    if (!p) return;
    /* All under p->mu: the thread frees p as soon as it sees `stop` and
     * can take p->mu, so nothing here may touch p after it is let go. */
    pthread_mutex_lock(&p->mu);
    p->stop = 1;
    pthread_cond_broadcast(&p->cv);
    if (p->st) {
        pthread_mutex_lock(&p->st->lock);
        pthread_cond_broadcast(&p->st->room);
        pthread_mutex_unlock(&p->st->lock);
    }
    pthread_mutex_unlock(&p->mu);
}

void rsp_wait_all(int ms)
{
    for (int i = 0; i < ms / 10 && atomic_load(&g_players) > 0; ++i) {
        struct timespec ts = { 0, 10000000 };
        nanosleep(&ts, NULL);
    }
}

int rsp_count(void) { return atomic_load(&g_players); }

uint64_t rsp_units(rs_play_t *p)
{
    pthread_mutex_lock(&p->mu);
    uint64_t n = p->units;
    pthread_mutex_unlock(&p->mu);
    return n;
}
