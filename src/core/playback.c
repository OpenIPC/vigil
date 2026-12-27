/* SPDX-License-Identifier: GPL-3.0-or-later */
/* playback.c — recordings played into decoders on one clock (playback.h). */
#define _DEFAULT_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "log.h"
#include "playback.h"
#include "rec_read.h"
#include "sps.h"
#include "vg_thread.h"

#define NONE            UINT64_MAX
#define AHEAD_US        3000000ull      /* read this far ahead of the clock, in real time */
#define TRACK_BYTES     (4u << 20)      /* ... with at most this much queued per track */
/* ... and all of them together: many tracks share it (a 36-camera
 * playback on an 80 MB SSR621Q), each at least TRACK_MIN */
#define QUEUE_BYTES     (8u << 20)
#define TRACK_MIN       (160u << 10)
#define KEYS_QUEUED     6               /* keyframes queued per track at the fast speeds */
#define WINDOW          32              /* fragments planned at a time, forward */
#define KEY_WINDOW      64              /* ... at the fast speeds */
/* Reverse plans a window of time before the clock; with nothing in it,
 * a window four times as long, up to a month (the start of the recordings). */
#define REV_WINDOW_US   (120ull * 1000000)
#define REV_SPAN_MAX_US (31ull * 86400 * 1000000)
#define REPLAN_US       1000000ull      /* past the newest video: look again (recording goes on) */
/* How far on a window looks for the next video: a camera off for days
 * still plays on into what it recorded next (the plan stops at WINDOW
 * fragments, so a long span costs only the chunk table's scan). */
#define PLAN_SPAN_US    (366ull * 86400 * 1000000)
#define NODEC_RETRY_US  2000000ull
#define WAIT_MAX_US     20000ull        /* the feeder looks at least this often while playing */
#define WAIT_IDLE_US    200000ull
#define STEP_DUR_US     40000ull        /* a picture, when no track has said */

enum { M_NORMAL, M_KEY_FWD, M_KEY_REV };

const int play_speeds[] = { -512, -256, -128, -64, -32, -16, -8, -4, 1, 2, 4, 8, 16, 32, 64, 128, 256, 512 };
const int play_n_speeds = (int)(sizeof play_speeds / sizeof play_speeds[0]);

int play_speed_keys(int speed) { return speed < 0 || speed > PLAY_FULL_MAX; }

int play_speed_step(int speed, int dir)
{
    int i = 0;
    while (i < play_n_speeds - 1 && play_speeds[i] < speed) ++i;
    if (play_speeds[i] != speed) return play_speeds[i];             /* not one of them: the nearest above */
    i += dir > 0 ? 1 : dir < 0 ? -1 : 0;
    if (i < 0) i = 0;
    if (i >= play_n_speeds) i = play_n_speeds - 1;
    return play_speeds[i];
}

void play_speed_text(int speed, char *out, size_t cap)
{
    int a = speed < 0 ? -speed : speed;
    const char *sign = speed < 0 ? "-" : "";
    if (a % PLAY_Q == 0) snprintf(out, cap, "%s%dx", sign, a / PLAY_Q);
    else if (a == 2) snprintf(out, cap, "%s1/2x", sign);
    else snprintf(out, cap, "%s%d/%dx", sign, a, PLAY_Q);
}

/* An access unit queued for a decoder. */
typedef struct pau {
    struct pau      *next;
    uint64_t         dts, pts;          /* UTC microseconds */
    uint32_t         dur;
    int              key;
    int              audio;             /* a frame of the sound (track 2): data as recorded */
    unsigned         samples;           /* audio: per channel */
    vg_audio_info_t  ai;                /* audio: what it is */
    unsigned         fmt;               /* the track's format it is in */
    vg_codec_t       codec;
    vg_stream_info_t si;
    int              sub;               /* read from the sub-stream (Auto: either) */
    size_t           len;
    uint8_t          data[];
} pau_t;

typedef struct {
    play_track_t tr;
    /* The queue, under mu: in the order the clock meets them. */
    pau_t   *head, *tail;
    unsigned n;
    size_t   bytes;
    uint64_t last_dts;                  /* the newest queued: how far ahead the reader is */
    int      have_last;
    uint64_t next_us;                   /* where the reader goes on (NONE: not known yet) */
    int      eos;                       /* nothing more that way, for now */
    uint64_t replan_at;
    uint64_t read_bytes;
    int      offline;                   /* the clock is in video of a target that is offline */
    pau_t   *ahead, *atail;              /* its sound, in time order */
    /* The reader's own. */
    rec_plan_t pl;
    int      pi, planned, started;
    int      rs;                        /* the stream read now: tr.stream, or Auto's at the cursor (-1 not yet) */
    int      plan_offline;              /* the last window began in an offline target's video */
    uint64_t cursor, want, win;
    uint64_t until;                     /* Auto: the window's stream ends where the other's starts (0: no end) */
    uint8_t *init;
    uint32_t init_len;
    unsigned fmt;
    vg_codec_t codec;
    vg_stream_info_t si;
    vg_audio_info_t ainfo;              /* the sound (codec NONE: none) */
    uint8_t  ps_ab[3 * (REC_PS_BYTES + 4)];
    size_t   ps_ab_len;
    int      bad_init_told;
    /* The feeder's own. */
    int      dec_on, need_key, nodec_told;
    unsigned dec_fmt;
    uint64_t nodec_until;
    /* Status, under mu (written by the feeder). */
    unsigned gop_idx;                   /* the last picture sent: its place after its keyframe */
    int      step_pending;              /* a step's pictures being sent (logged when done) */
    unsigned step_sent, step_prev_idx;
    uint64_t step_prev, step_first;
    int      nodec, sent_any;
    uint64_t frames, shown, last_dur;
    uint64_t gop_us;                    /* the recording's time between keyframes, as read (0 not yet) */
    uint64_t last_key_us;               /* the reader's own: the last keyframe it read, every picture */
    uint64_t gop_cand;                  /* ... and the time from the one before it to it */
    vg_codec_t shown_codec;
    unsigned shown_w, shown_h;
    int      shown_sub;                 /* the last picture sent was the sub-stream's */
    /* its main stream is over the Mode's largest picture (play_set_cap):
     * the sub-stream read instead, as Auto would */
    int      capped;
} track_t;

/* The Mode's largest picture decoded (an NVR's, nvr_budget.h): pixels, 0 none. */
static uint64_t g_cap_px;
/* The decoder engine's measured time a picture and the share of its
 * second it keeps up at (play_set_rate; 0: not known). */
static unsigned g_rate_pic_us, g_rate_mpx_us, g_rate_busy_pct;

void play_set_rate(unsigned pic_us, unsigned mpx_us, unsigned busy_pct)
{
    g_rate_pic_us = pic_us;
    g_rate_mpx_us = mpx_us;
    g_rate_busy_pct = busy_pct;
}

void play_set_cap(unsigned w, unsigned h) { g_cap_px = (uint64_t)w * h; }

struct play {
    rec_pool_t     *(*pool)(void);
    play_ops_t      ops;
    pthread_mutex_t mu;
    pthread_cond_t  rd_cv, fd_cv;
    pthread_t       rd_th, fd_th;
    int             running, stop;
    int             n;
    track_t         t[PLAY_TRACKS];
    unsigned        epoch;              /* +1 at every seek or change of reading */
    int             mode;               /* how this epoch reads */
    uint64_t        seek_us;            /* where it began */
    int             paused, speed, steps, step_dir;
    uint64_t        pos, last_now;
    int             at_end;
    unsigned        gap_seq;
    uint64_t        gap_from, gap_to;
    /* Every picture at a speed past 4x: measured from the first picture
     * sent (full_t0 0: not yet), against the clock the speed would give. */
    uint64_t        full_t0, full_pos0, behind;
    int             refused;            /* sends the decoders refused meanwhile */
    int             full_fail;          /* the slowest speed every picture fell behind at; 0 none */
};

/* Keyframes alone come at PLAY_KEYS_SMOOTH a second or more at `speed`
 * on every track (their GOPs read): a timelapse, not a slideshow, for a
 * fraction of the decoding and the reading (locked). */
static int keys_smooth(const play_t *p, int speed)
{
    if (speed <= 4 * PLAY_Q || !p->n) return 0;
    uint64_t gop = 0;
    for (int i = 0; i < p->n; ++i) {
        if (!p->t[i].gop_us) return 0;
        if (p->t[i].gop_us > gop) gop = p->t[i].gop_us;
    }
    return (uint64_t)speed * 1000000 / PLAY_Q >= (uint64_t)PLAY_KEYS_SMOOTH * gop;
}

/* The engine's share every picture of the tracks would take at `speed`
 * (%, their pictures' sizes and rates as read; 0: not known yet, or no
 * rate measured). Locked. */
static unsigned rate_pct(const play_t *p, int speed)
{
    if (!g_rate_busy_pct || (!g_rate_pic_us && !g_rate_mpx_us) || speed <= 0) return 0;
    double us = 0;
    for (int i = 0; i < p->n; ++i) {
        const track_t *t = &p->t[i];
        if (!t->si.width || !t->si.height) continue;
        /* its pictures a second as recorded (25 until a duration is known) */
        double fps = t->last_dur ? 1e6 / (double)t->last_dur : 25.0;
        if (fps > 60) fps = 60;
        us += fps * speed / PLAY_Q * (g_rate_pic_us + g_rate_mpx_us * ((double)t->si.width * t->si.height / 1e6));
    }
    return (unsigned)(us / 10000 + 0.5);
}

/* Every picture of the tracks would take more of the engine than it keeps
 * up at: keyframes only, said, rather than the decoders falling behind
 * and the pictures stuttering. */
static int rate_over(const play_t *p, int speed) { return rate_pct(p, speed) > g_rate_busy_pct; }

/* How an epoch at `speed` reads (locked). */
static int mode_of(const play_t *p, int speed)
{
    if (speed < 0) return M_KEY_REV;
    if (play_speed_keys(speed) || keys_smooth(p, speed) || (speed > 4 * PLAY_Q && p->full_fail && speed >= p->full_fail) ||
        rate_over(p, speed))
        return M_KEY_FWD;
    return M_NORMAL;
}

/* ---- the clock ----------------------------------------------------------------------------- */

static uint64_t mono_us(void *u)
{
    (void)u;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000 + (uint64_t)ts.tv_nsec / 1000;
}

static uint64_t now_us(const play_t *p) { return p->ops.now_us(p->ops.user); }

static void cv_wait(pthread_cond_t *cv, pthread_mutex_t *mu, uint64_t us)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t ns = (uint64_t)ts.tv_nsec + us * 1000;
    ts.tv_sec += (time_t)(ns / 1000000000);
    ts.tv_nsec = (long)(ns % 1000000000);
    pthread_cond_timedwait(cv, mu, &ts);
}

/* ---- the queues (under mu) ------------------------------------------------------------- */

static void q_free(pau_t *a)
{
    while (a) {
        pau_t *n = a->next;
        free(a);
        a = n;
    }
}

static void q_clear(track_t *t)
{
    q_free(t->head);
    q_free(t->ahead);
    t->ahead = t->atail = NULL;
    t->head = t->tail = NULL;
    t->n = 0;
    t->bytes = 0;
    t->have_last = 0;
}

static pau_t *q_pop(track_t *t)
{
    pau_t *a = t->head;
    if (!a) return NULL;
    t->head = a->next;
    if (!t->head) t->tail = NULL;
    --t->n;
    t->bytes -= a->len;
    a->next = NULL;
    return a;
}

/* `a` comes before `b` in direction `dir`, or is `b`. */
static int upto(int dir, uint64_t a, uint64_t b) { return dir > 0 ? a <= b : a >= b; }
static uint64_t dist(uint64_t a, uint64_t b) { return a > b ? a - b : b - a; }

static uint64_t key_step(int speed)
{
    int a = speed < 0 ? -speed : speed;
    return (uint64_t)a * 1000000 / PLAY_Q / PLAY_KEYS_PER_S;
}

/* A new reading from `at` (locked): what was queued goes. */
static void new_epoch(play_t *p, uint64_t at, int mode)
{
    ++p->epoch;
    p->mode = mode;
    p->seek_us = at;
    p->pos = at;
    p->at_end = 0;
    p->last_now = now_us(p);
    p->full_t0 = 0;
    p->behind = 0;
    for (int i = 0; i < p->n; ++i) {
        track_t *t = &p->t[i];
        q_clear(t);
        t->next_us = NONE;
        t->eos = 0;
        t->replan_at = 0;
        t->sent_any = 0;
        t->shown = 0;
        t->offline = 0;
    }
    pthread_cond_broadcast(&p->rd_cv);
    pthread_cond_broadcast(&p->fd_cv);
}

/* ---- reading --------------------------------------------------------------------------- */

/* The track's format from an init segment (its parameter sets before
 * every keyframe, its SPS for the decoder): 0, or -1. */
static int track_format(track_t *t, const uint8_t *init, uint32_t len)
{
    if (t->init && t->init_len == len && !memcmp(t->init, init, len)) return 0;
    uint8_t *copy = malloc(len);
    mp4_track_t trk;
    vg_stream_info_t si;
    if (!copy) return -1;
    memcpy(copy, init, len);
    int ok = mp4_init_track(copy, len, &trk) == 0;
    int sps = trk.codec == VG_CODEC_H265 ? 1 : 0;          /* H.265: VPS, SPS, PPS */
    if (!ok || sps_parse(trk.codec, trk.ps[sps], trk.ps_len[sps], &si) < 0) {
        if (!t->bad_init_told)
            vg_log("playback: CAM%d %s: an init segment that does not parse", t->tr.cam, t->rs == 1 ? "sub" : "main");
        t->bad_init_told = 1;
        free(copy);
        return -1;
    }
    size_t at = 0;
    for (int i = 0; i < trk.n_ps; ++i) {
        if (at + 4 + trk.ps_len[i] > sizeof t->ps_ab) break;
        memcpy(t->ps_ab + at, "\0\0\0\1", 4);
        memcpy(t->ps_ab + at + 4, trk.ps[i], trk.ps_len[i]);
        at += 4 + trk.ps_len[i];
    }
    free(t->init);
    t->init = copy;
    t->init_len = len;
    t->ps_ab_len = at;
    t->codec = trk.codec;
    t->si = si;
    if (mp4_init_audio_info(copy, len, &t->ainfo) < 0) memset(&t->ainfo, 0, sizeof t->ainfo);
    ++t->fmt;
    return 0;
}

/* A sample as an Annex-B access unit: the 4-byte lengths become start
 * codes, a keyframe gets the parameter sets first. NULL when its units do
 * not add up. */
static pau_t *make_au(const track_t *t, const uint8_t *s, uint32_t size, int key, uint64_t dts, uint64_t pts,
                      uint32_t dur)
{
    size_t pre = key ? t->ps_ab_len : 0;
    pau_t *a = malloc(sizeof *a + pre + size);
    if (!a) return NULL;
    memset(a, 0, sizeof *a);
    memcpy(a->data, t->ps_ab, pre);
    uint8_t *d = a->data + pre;
    memcpy(d, s, size);
    for (uint32_t at = 0; at < size;) {
        if (size - at < 4) goto bad;
        uint32_t l = rec_be32(d + at);
        if (!l || l > size - at - 4) goto bad;
        memcpy(d + at, "\0\0\0\1", 4);
        at += 4 + l;
    }
    a->dts = dts;
    a->pts = pts;
    a->dur = dur;
    a->key = key;
    a->fmt = t->fmt;
    a->codec = t->codec;
    a->si = t->si;
    a->sub = t->rs == 1;
    a->len = pre + size;
    return a;
bad:
    free(a);
    return NULL;
}

static uint64_t tick_us(int64_t tick) { return tick > 0 ? (uint64_t)tick * 100 / 9 : 0; }
static uint64_t piece_us(const rec_piece_t *x) { return x->chunk_start_us + (uint64_t)x->t_ms * 1000; }

typedef struct {
    pau_t   *head, *tail;
    pau_t   *ahead, *atail;             /* the sound */
    size_t   bytes;
    uint64_t next_us;
    uint64_t gop_us;                    /* two keyframes read one after the other this far apart; 0 not */
    int      eos;
    int      offline;                   /* the window read began in an offline target's video */
} rd_out_t;

static void out_add(rd_out_t *o, pau_t *a)
{
    if (o->tail) o->tail->next = a;
    else o->head = a;
    o->tail = a;
}

/* Fragment x of the track's plan as access units: all its samples, or
 * its first (the keyframe) only. */
static void read_piece(play_t *p, track_t *t, const rec_piece_t *x, int first_only, rd_out_t *o)
{
    rec_pool_t *pool = p->pool();
    rec_frag_data_t fd;
    if (!pool || rec_q_read(pool, x, first_only, &fd) < 0) return;     /* reused meanwhile: on to the next */
    o->bytes += fd.len;
    int64_t tick = fd.tick;
    uint32_t at = fd.data_at;
    for (uint32_t i = 0; i < fd.n; ++i) {
        mp4_sample_t s;
        mp4_moof_sample(fd.buf, &fd.m, i, &s);
        if ((uint64_t)at + s.size > fd.len) break;
        int key = !(s.flags & 0x00010000u);
        uint64_t dts = tick_us(tick), pts = tick_us(tick + s.cts);
        /* Auto: a fragment running past where the other stream takes over
         * stops there, or its later pictures went out before the other's
         * earlier ones and the clock stepped back. */
        if (t->until && dts >= t->until) break;
        /* Only from a keyframe: a fragment cut in a long GOP starts without one. */
        pau_t *a = t->init ? make_au(t, fd.buf + at, s.size, key, dts, pts, s.dur * 100 / 9) : NULL;
        if (a) out_add(o, a);
        at += s.size;
        tick += s.dur;
    }
    /* The sound (track 2), its time in samples from the chunk's start. */
    unsigned rate = t->ainfo.rate;
    if (!first_only && p->ops.audio && t->ainfo.codec != VG_AUDIO_NONE && rate && fd.m.a_n &&
        (uint64_t)fd.m.a_data_offset + fd.m.a_data_size <= fd.len) {
        uint64_t st = fd.m.a_tfdt;
        uint32_t aat = fd.m.a_data_offset;
        for (uint32_t i = 0; i < fd.m.a_n; ++i) {
            mp4_sample_t s;
            mp4_moof_audio_sample(fd.buf, &fd.m, i, &s);
            if ((uint64_t)aat + s.size > fd.len) break;
            if (t->until && x->chunk_start_us + st * 1000000 / rate >= t->until) break;
            pau_t *a = malloc(sizeof *a + s.size);
            if (a) {
                memset(a, 0, sizeof *a);
                memcpy(a->data, fd.buf + aat, s.size);
                a->len = s.size;
                a->audio = 1;
                a->pts = a->dts = x->chunk_start_us + st * 1000000 / rate;
                a->samples = s.dur;
                a->ai = t->ainfo;
                if (o->atail) o->atail->next = a;
                else o->ahead = a;
                o->atail = a;
            }
            aat += s.size;
            st += s.dur;
        }
    }
    rec_frag_data_free(&fd);
}

/* Auto (PLAY_AUTO): the stream to read at `at` that way, and where that
 * may change (rec_q_auto); another stream than before is read from the
 * fragment holding `at` (its keyframe), in its own format. Unlocked. */
static uint64_t auto_pick(rec_pool_t *pool, track_t *t, uint64_t at, int dir)
{
    uint64_t bound = dir > 0 ? NONE : 0;
    if (t->tr.stream != PLAY_AUTO) return bound;
    int s = pool ? rec_q_auto(pool, t->tr.cam, at, dir, &bound) : -1;
    if (s < 0) s = t->rs >= 0 ? t->rs : 0;
    if (t->capped) s = 1;
    if (s != t->rs) {
        t->rs = s;
        t->started = 0;
        t->last_key_us = 0;
        t->gop_cand = 0;
        free(t->init);                  /* its format, the decoder opened again for it */
        t->init = NULL;
        t->init_len = 0;
    }
    return bound;
}

/* The track's format is a main stream over the Mode's largest picture:
 * the track turned to its sub-stream (capped), its format dropped, 1;
 * else 0. */
static int cap_over(track_t *t)
{
    if (t->rs != 0 || t->tr.stream == 1 || !g_cap_px || (uint64_t)t->si.width * t->si.height <= g_cap_px) return 0;
    if (!t->capped)
        vg_log("playback: CAM%d: its main stream (%ux%u) is over the mode's largest picture: its sub-stream",
               t->tr.cam, t->si.width, t->si.height);
    t->capped = 1;
    t->rs = 1;
    t->started = 0;
    free(t->init);
    t->init = NULL;
    t->init_len = 0;
    return 1;
}

/* A window of the track's fragments from t->cursor; 0, or -1 with none
 * there (the end of what is recorded, for now). */
static int plan_fwd(play_t *p, track_t *t, int max)
{
    rec_plan_free(&t->pl);
    t->pi = 0;
    rec_pool_t *pool = p->pool();
    const uint64_t from = t->cursor;
    /* Auto: this stream's fragments up to where the other takes over. */
    uint64_t to = t->cursor + PLAN_SPAN_US, bound = auto_pick(pool, t, t->cursor, 1);
    if (bound < to) to = bound;
    t->until = bound != NONE ? bound : 0;
    int ok = pool && rec_q_plan(pool, t->tr.cam, t->rs, t->cursor, to, max, t->started, &t->pl) == 0;
    /* `from` in video of a target gone offline: said, and on to what can
     * be read (the clock jumps there as over a gap). */
    t->plan_offline = ok && (t->pl.offline & REC_PLAN_OFFLINE_FIRST);
    if (!ok || !t->pl.n) {
        rec_plan_free(&t->pl);
        if (bound == NONE || bound <= t->cursor) return -1;
        t->cursor = bound;              /* Auto: nothing of this one before the other's */
        return 0;
    }
    if (track_format(t, t->pl.init, t->pl.init_len) < 0) {
        /* Not playable: skip what it covers. */
        t->cursor = piece_us(&t->pl.p[t->pl.n - 1]) + 1000;
        t->started = 1;
        rec_plan_free(&t->pl);
        return 0;
    }
    /* A main stream over the Mode's largest picture: no decoder memory was
     * laid out for it; its sub-stream from here, where it was recorded. */
    if (cap_over(t)) {
        t->cursor = from;
        rec_plan_free(&t->pl);
        return 0;
    }
    t->started = 1;
    /* Where the next window starts: the fragment after these (or the
     * first of another format), else just past the last one's start. */
    t->cursor = t->pl.next_us ? t->pl.next_us : piece_us(&t->pl.p[t->pl.n - 1]) + 1000;
    /* Auto: on from where the other stream takes over, not past it. */
    if (bound != NONE && t->cursor > bound) t->cursor = bound;
    return 0;
}

/* One step of a track's reading at `mode`, unlocked: into `o`. */
static void rd_step(play_t *p, track_t *t, int mode, int speed, rd_out_t *o)
{
    o->next_us = NONE;
    if (mode == M_NORMAL || mode == M_KEY_FWD) {
        int key = mode == M_KEY_FWD;
        for (int tries = 0; tries < 4; ++tries) {
            if (t->pi >= t->pl.n && plan_fwd(p, t, key ? KEY_WINDOW : WINDOW) < 0) {
                o->eos = 1;
                return;
            }
            while (t->pi < t->pl.n) {
                const rec_piece_t *x = &t->pl.p[t->pi++];
                uint64_t fs = piece_us(x);
                if (key && (!x->key || fs < t->want)) continue;
                if (!key && x->key) {
                    /* The GOP: two times between keyframes in a row that
                     * agree (within a third). One alone may span a gap in
                     * the recording, cut short or long, and keyframes
                     * would be taken as smooth on it. */
                    if (t->last_key_us && fs > t->last_key_us && fs - t->last_key_us < 30000000) {
                        uint64_t g = fs - t->last_key_us;
                        if (t->gop_cand && g * 4 >= t->gop_cand * 3 && g * 3 <= t->gop_cand * 4) o->gop_us = g;
                        t->gop_cand = g;
                    }
                    t->last_key_us = fs;
                }
                read_piece(p, t, x, key, o);
                if (key) {
                    t->want = fs + key_step(speed);
                    o->next_us = t->want;
                } else {
                    o->next_us = t->pi < t->pl.n ? piece_us(&t->pl.p[t->pi]) : NONE;
                }
                return;
            }
        }
        return;                         /* windows of nothing playable: again at the next step */
    }
    /* Reverse: windows of time before the cursor, read back to front. */
    for (int tries = 0; tries < 8; ++tries) {
        if (t->pi < 0 || !t->pl.n) {
            rec_plan_free(&t->pl);
            if (!t->cursor) {
                o->eos = 1;
                return;
            }
            uint64_t from = t->cursor > t->win ? t->cursor - t->win : 0;
            rec_pool_t *pool = p->pool();
            /* Auto: this stream's video back to where the other's is. */
            uint64_t bound = auto_pick(pool, t, t->cursor, -1);
            if (bound > from) from = bound;
            t->until = 0;
            if (!pool || rec_q_plan(pool, t->tr.cam, t->rs, from, t->cursor, 0, 1, &t->pl) < 0 || !t->pl.n) {
                rec_plan_free(&t->pl);
                /* A month of nothing before: the start of the recordings. */
                if (t->win >= REV_SPAN_MAX_US) {
                    o->eos = 1;
                    return;
                }
                t->cursor = from;
                t->win *= 4;
                continue;
            }
            t->win = REV_WINDOW_US;
            uint64_t back_from = t->cursor;
            t->cursor = from;
            t->pi = t->pl.n - 1;
            if (track_format(t, t->pl.init, t->pl.init_len) < 0) {
                t->pi = -1;
                continue;
            }
            /* over the Mode's largest picture, backwards too: the sub-stream */
            if (cap_over(t)) {
                t->cursor = back_from;
                t->pi = -1;
                rec_plan_free(&t->pl);
                continue;
            }
        }
        while (t->pi >= 0) {
            const rec_piece_t *x = &t->pl.p[t->pi--];
            uint64_t fs = piece_us(x);
            if (!x->key || fs > t->want) continue;
            read_piece(p, t, x, 1, o);
            uint64_t step = key_step(speed);
            t->want = fs > step ? fs - step : 0;
            o->next_us = t->want;
            return;
        }
    }
}

/* The track's reading starts again at the epoch's start (its format kept:
 * the decoder stays open across a seek). */
static void rd_reset(play_t *p, track_t *t)
{
    rec_plan_free(&t->pl);
    t->pi = 0;
    t->started = 0;
    t->planned = 0;
    if (t->tr.stream != PLAY_AUTO) t->rs = t->capped ? 1 : t->tr.stream;
    t->cursor = p->mode == M_KEY_REV ? p->seek_us + 1 : p->seek_us;
    t->want = p->seek_us;
    t->win = REV_WINDOW_US;
    t->plan_offline = 0;
    t->last_key_us = 0;
    t->gop_cand = 0;
}

/* Should the reader read more of track t now (locked)? *ahead: how far
 * its queue reaches past the clock, the least first. */
static int wants_more(const play_t *p, const track_t *t, uint64_t now, uint64_t *ahead)
{
    if (t->eos) {
        *ahead = 0;
        return now >= t->replan_at;
    }
    int dir = p->mode == M_KEY_REV ? -1 : 1;
    *ahead = t->have_last && !upto(dir, t->last_dts, p->pos) ? dist(t->last_dts, p->pos) : 0;
    size_t cap = p->n > 0 ? QUEUE_BYTES / (unsigned)p->n : TRACK_BYTES;
    if (cap > TRACK_BYTES) cap = TRACK_BYTES;
    if (cap < TRACK_MIN) cap = TRACK_MIN;
    if (t->bytes >= cap) return 0;
    if (p->mode != M_NORMAL) return t->n < KEYS_QUEUED;
    int a = p->speed < 0 ? -p->speed : p->speed;
    uint64_t want = AHEAD_US * (uint64_t)(a > PLAY_Q ? a : PLAY_Q) / PLAY_Q;
    return *ahead < want;
}

static void *reader(void *arg)
{
    vg_thread_name("play-read");
    play_t *p = arg;
    if (p->ops.reader_start) p->ops.reader_start(p->ops.user);
    pthread_mutex_lock(&p->mu);
    unsigned epoch = p->epoch - 1;
    while (!p->stop) {
        if (epoch != p->epoch) {
            epoch = p->epoch;
            for (int i = 0; i < p->n; ++i) rd_reset(p, &p->t[i]);
        }
        uint64_t now = now_us(p), best = NONE;
        int pick = -1;
        for (int i = 0; i < p->n; ++i) {
            uint64_t ahead;
            if (wants_more(p, &p->t[i], now, &ahead) && (pick < 0 || ahead < best)) {
                pick = i;
                best = ahead;
            }
        }
        if (pick < 0) {
            cv_wait(&p->rd_cv, &p->mu, WAIT_IDLE_US);
            continue;
        }
        track_t *t = &p->t[pick];
        int mode = p->mode, speed = p->speed;
        if (t->eos) {
            /* Recording goes on past the end: look again from there. */
            t->eos = 0;
            t->replan_at = 0;
        }
        pthread_mutex_unlock(&p->mu);
        rd_out_t o = { 0 };
        rd_step(p, t, mode, speed, &o);
        pthread_mutex_lock(&p->mu);
        t->read_bytes += o.bytes;
        if (epoch != p->epoch) {
            q_free(o.head);
            q_free(o.ahead);
            continue;
        }
        if (o.ahead) {
            if (t->atail) t->atail->next = o.ahead;
            else t->ahead = o.ahead;
            t->atail = o.atail;
        }
        for (pau_t *a = o.head; a;) {
            pau_t *nx = a->next;
            a->next = NULL;
            if (t->tail) t->tail->next = a;
            else t->head = a;
            t->tail = a;
            ++t->n;
            t->bytes += a->len;
            t->last_dts = a->dts;
            t->have_last = 1;
            a = nx;
        }
        t->next_us = o.next_us;
        if (o.gop_us) t->gop_us = o.gop_us;
        if (o.eos) {
            t->eos = 1;
            t->replan_at = now_us(p) + REPLAN_US;
        }
        t->offline = t->plan_offline;
        pthread_cond_broadcast(&p->fd_cv);
    }
    pthread_mutex_unlock(&p->mu);
    return NULL;
}

/* ---- feeding --------------------------------------------------------------------------- */

enum { FED_DROPPED, FED_SENT, FED_NODEC, FED_REFUSED };

/* One access unit to track i's decoder, unlocked (the feeder's fields
 * only); the decoder opened for its format at a keyframe. */
static int feed_one(play_t *p, int i, const pau_t *a)
{
    track_t *t = &p->t[i];
    if (!t->dec_on || t->dec_fmt != a->fmt) {
        uint64_t now = now_us(p);
        /* Waiting to ask for a decoder again: that is what the track does. */
        if (t->nodec_until && (!a->key || now < t->nodec_until)) return FED_NODEC;
        if (!a->key) return FED_DROPPED;
        if (p->ops.open(p->ops.user, i, a->codec, &a->si, a->sub) < 0) {
            t->dec_on = 0;
            t->nodec_until = now + NODEC_RETRY_US;
            if (!t->nodec_told)
                vg_log("playback: CAM%d %s: no decoder for %s %ux%u (asked for again)", t->tr.cam,
                       a->sub ? "sub" : "main", vg_codec_name(a->codec), a->si.width, a->si.height);
            t->nodec_told = 1;
            return FED_NODEC;
        }
        t->dec_on = 1;
        t->dec_fmt = a->fmt;
        t->nodec_until = 0;
        t->nodec_told = 0;
        t->need_key = 0;
    }
    if (t->need_key && !a->key) return FED_DROPPED;
    vg_au_t au = { .codec = a->codec, .data = a->data, .len = a->len, .pts_us = a->pts, .key = a->key };
    if (p->ops.send(p->ops.user, i, &au) < 0) {
        /* A picture lost breaks the references up to the next keyframe. */
        t->need_key = 1;
        return FED_REFUSED;
    }
    t->need_key = 0;
    return FED_SENT;
}

/* The earliest time past the clock any track has something for (NONE:
 * every track is at its end), locked. */
static uint64_t next_due(const play_t *p, int dir)
{
    uint64_t best = NONE;
    for (int i = 0; i < p->n; ++i) {
        const track_t *t = &p->t[i];
        uint64_t c = t->head ? t->head->dts : !t->eos ? t->next_us : NONE;
        if (c == NONE) continue;
        if (best == NONE || (dir > 0 ? c < best : c > best)) best = c;
    }
    return best;
}

static uint64_t gap_us(const play_t *p)
{
    return p->mode == M_NORMAL ? PLAY_GAP_US : 2 * key_step(p->speed) + PLAY_GAP_US;
}

static void hms(uint64_t us, char *out, size_t cap)
{
    time_t t = (time_t)(us / 1000000);
    struct tm tm;
    localtime_r(&t, &tm);
    snprintf(out, cap, "%02d:%02d:%02d.%03u", tm.tm_hour, tm.tm_min, tm.tm_sec, (unsigned)(us / 1000 % 1000));
}

/* Locked. */
static void step_log(play_t *p, track_t *t)
{
    char a[16], b[16], c[16];
    hms(t->step_first, a, sizeof a);
    hms(t->shown, b, sizeof b);
    hms(t->step_prev, c, sizeof c);
    vg_log("playback: step %s: CAM%d %s: %u picture%s sent, %s .. %s (picture %u after its keyframe, the one "
           "now on screen); before the step %s (picture %u)",
           p->step_dir > 0 ? "forward" : "back", t->tr.cam, t->shown_sub ? "sub" : "main", t->step_sent,
           t->step_sent == 1 ? "" : "s", a, b, t->gop_idx, t->step_prev ? c : "none", t->step_prev_idx);
    t->step_pending = 0;
}

/* Paused, a step forward: the first picture after the clock of any
 * track (NONE: none read yet). */
static uint64_t step_target(const play_t *p)
{
    uint64_t best = NONE;
    for (int i = 0; i < p->n; ++i)
        for (const pau_t *a = p->t[i].head; a; a = a->next)
            if (a->dts > p->pos) {
                if (a->dts < best) best = a->dts;
                break;
            }
    return best;
}

/* Every picture at a fast speed, `newest` the latest sent: how far the
 * pictures trail the clock the speed would give since the first one, in
 * real time. Past PLAY_BEHIND_US (the decoders' sends block while they
 * lag; a reader that cannot keep up holds the clock), or with
 * PLAY_REFUSED_MAX pictures refused, this speed and the faster ones go
 * to keyframes from the clock: 1 (a new epoch), else 0. Locked. */
static int full_behind(play_t *p, uint64_t newest, int a)
{
    uint64_t now = now_us(p);
    if (!p->full_t0) {
        p->full_t0 = now;
        p->full_pos0 = newest;
        p->refused = 0;
        p->behind = 0;
        return 0;
    }
    uint64_t ideal = p->full_pos0 + (now - p->full_t0) * (uint64_t)a / PLAY_Q;
    p->behind = ideal > newest ? (ideal - newest) * PLAY_Q / (uint64_t)a : 0;
    if (p->behind <= PLAY_BEHIND_US && p->refused < PLAY_REFUSED_MAX) return 0;
    char sp[16];
    play_speed_text(p->speed, sp, sizeof sp);
    double secs = (double)(now - p->full_t0) / 1e6;
    vg_log("playback: %s: every picture fell %.1f s behind in %.1f s (%d refused by a decoder): keyframes at %s and "
           "faster", sp, (double)p->behind / 1e6, secs, p->refused, sp);
    if (!p->full_fail || p->speed < p->full_fail) p->full_fail = p->speed;
    new_epoch(p, p->pos, M_KEY_FWD);
    return 1;
}

static void *feeder(void *arg)
{
    vg_thread_name("play-feed");
    play_t *p = arg;
    pthread_mutex_lock(&p->mu);
    unsigned epoch = p->epoch - 1, heard_epoch = epoch;
    int hearing = 0;
    while (!p->stop) {
        if (epoch != p->epoch) {
            epoch = p->epoch;
            for (int i = 0; i < p->n; ++i) p->t[i].need_key = 1;
        }
        /* Every picture at a speed where, now that the GOPs are known,
         * keyframes alone are smooth: keyframes from here. */
        if (!p->paused && p->mode == M_NORMAL && p->speed > 0 && mode_of(p, p->speed) == M_KEY_FWD) {
            new_epoch(p, p->pos, M_KEY_FWD);
            continue;
        }
        /* keyframes for the engine's rate alone (1x or slower), judged at
         * 25 fps before the pictures' durations were known: every picture
         * again once they say it fits */
        if (!p->paused && p->mode == M_KEY_FWD && p->speed > 0 && p->speed <= 4 * PLAY_Q &&
            mode_of(p, p->speed) == M_NORMAL) {
            new_epoch(p, p->pos, M_NORMAL);
            continue;
        }
        int dir = p->mode == M_KEY_REV ? -1 : 1;
        uint64_t now = now_us(p), target = p->pos;
        int a = p->speed < 0 ? -p->speed : p->speed;
        int moving = !p->paused && !p->at_end && (p->speed < 0) == (dir < 0);
        if (moving) {
            uint64_t adv = (now - p->last_now) * (uint64_t)a / PLAY_Q;
            target = dir > 0 ? p->pos + adv : p->pos > adv ? p->pos - adv : 0;
        }
        p->last_now = now;
        /* The sound is heard at 1x going forward; anything else (a seek
         * too) breaks it off. */
        int hear = p->ops.audio && moving && p->mode == M_NORMAL && p->speed == PLAY_Q;
        if (p->ops.audio && (hear != hearing || heard_epoch != epoch)) {
            if (hearing) {
                int n = p->n;
                pthread_mutex_unlock(&p->mu);
                for (int i = 0; i < n; ++i) p->ops.audio(p->ops.user, i, NULL);
                pthread_mutex_lock(&p->mu);
            }
            hearing = hear;
            heard_epoch = epoch;
        }
        int stepping = 0;
        if (p->paused && p->steps > 0 && dir > 0) {
            uint64_t s = step_target(p);
            if (s != NONE) {
                target = s;
                stepping = 1;
                --p->steps;
            }
        }
        /* What is due goes to the decoders; a track whose reader has not
         * reached the clock holds it there. */
        uint64_t bound = target;
        int gated = 0, again = 0;
        int fast = moving && p->mode == M_NORMAL && a > 4 * PLAY_Q;
        for (int i = 0; i < p->n && !again; ++i) {
            track_t *t = &p->t[i];
            pau_t *au;
            while (t->head && upto(dir, t->head->dts, target)) {
                au = q_pop(t);
                pthread_mutex_unlock(&p->mu);
                int r = feed_one(p, i, au);
                pthread_mutex_lock(&p->mu);
                if (epoch != p->epoch || p->stop) {
                    free(au);
                    again = 1;
                    break;
                }
                if (r == FED_SENT || r == FED_NODEC) t->nodec = r == FED_NODEC;
                if (r == FED_REFUSED) ++p->refused;
                if (r == FED_SENT) {
                    t->gop_idx = au->key ? 0 : t->gop_idx + 1;
                    if (t->step_pending && !t->step_sent++) t->step_first = au->dts;
                    ++t->frames;
                    t->sent_any = 1;
                    t->shown = au->dts;
                    if (au->dur) t->last_dur = au->dur;
                    t->shown_codec = au->codec;
                    t->shown_w = au->si.width;
                    t->shown_h = au->si.height;
                    t->shown_sub = au->sub;
                }
                /* Measured with every picture: a slow decoder keeps this
                 * loop going while the clock runs away. */
                if (fast && r == FED_SENT && full_behind(p, au->dts, a)) {
                    free(au);
                    again = 1;
                    break;
                }
                free(au);
                pthread_cond_broadcast(&p->rd_cv);      /* room in the queue */
            }
            /* A step's pictures all sent: said, so what the screen shows
             * can be held against it (a decoder may show one behind). */
            if (!again && t->step_pending && t->step_sent && p->paused && (!t->head || !upto(dir, t->head->dts, target)))
                step_log(p, t);
            /* Its sound: heard at 1x going forward, else let go by. */
            while (!again && t->ahead && t->ahead->pts <= target) {
                pau_t *a = t->ahead;
                t->ahead = a->next;
                if (!t->ahead) t->atail = NULL;
                if (hear) {
                    vg_audio_t va = { .info = &a->ai, .data = a->data, .len = a->len, .pts_us = a->pts,
                                      .samples = a->samples };
                    pthread_mutex_unlock(&p->mu);
                    p->ops.audio(p->ops.user, i, &va);
                    pthread_mutex_lock(&p->mu);
                    if (epoch != p->epoch || p->stop) again = 1;
                }
                free(a);
            }
            if (again || t->head || t->eos) continue;
            if (t->next_us == NONE || upto(dir, t->next_us, target)) {
                uint64_t lim = t->next_us == NONE ? p->pos
                               : dir > 0 ? (t->next_us > p->pos ? t->next_us : p->pos)
                                         : (t->next_us < p->pos ? t->next_us : p->pos);
                if (!upto(dir, bound, lim)) bound = lim;
                gated = 1;
            }
        }
        if (again) continue;
        if (moving || stepping) p->pos = bound;
        /* The end, or a gap in every track: on to the next video. */
        int ended = 1;
        for (int i = 0; i < p->n; ++i) ended &= !p->t[i].head && p->t[i].eos;
        p->at_end = ended && p->n;
        if (moving && !gated && !p->at_end) {
            uint64_t nd = next_due(p, dir);
            if (nd != NONE && !upto(dir, nd, p->pos) && dist(nd, p->pos) > gap_us(p)) {
                p->gap_from = p->pos;
                p->gap_to = nd;
                ++p->gap_seq;
                p->pos = nd;
                p->full_t0 = 0;             /* measured again from the video after it */
                continue;
            }
        }
        /* Sleep until the next picture is due (at this speed), a command
         * or the reader's news. */
        uint64_t wait = WAIT_IDLE_US;
        if (moving && !p->at_end) {
            wait = WAIT_MAX_US;
            uint64_t nd = next_due(p, dir);
            if (nd != NONE && a) {
                uint64_t w = dist(nd, p->pos) * PLAY_Q / (uint64_t)a;
                if (w < wait) wait = w ? w : 1;
            }
        } else if (p->paused && p->steps) {
            wait = WAIT_MAX_US;
        }
        cv_wait(&p->fd_cv, &p->mu, wait);
    }
    pthread_mutex_unlock(&p->mu);
    return NULL;
}

/* ---- the player --------------------------------------------------------------------- */

play_t *play_new(rec_pool_t *(*pool)(void), const play_ops_t *ops)
{
    play_t *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->pool = pool;
    if (!ops || !ops->open || !ops->send || !ops->close) {
        free(p);
        return NULL;
    }
    p->ops = *ops;
    if (!p->ops.now_us) p->ops.now_us = mono_us;
    pthread_mutex_init(&p->mu, NULL);
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&p->rd_cv, &ca);
    pthread_cond_init(&p->fd_cv, &ca);
    pthread_condattr_destroy(&ca);
    p->speed = PLAY_Q;
    return p;
}

void play_free(play_t *p)
{
    if (!p) return;
    play_stop(p);
    pthread_cond_destroy(&p->rd_cv);
    pthread_cond_destroy(&p->fd_cv);
    pthread_mutex_destroy(&p->mu);
    free(p);
}

/* What the threads left (they are joined, or never ran): decoders,
 * queues, plans, init segments; no tracks after. */
static void release_tracks(play_t *p)
{
    for (int i = 0; i < p->n; ++i) {
        track_t *t = &p->t[i];
        if (t->dec_on) p->ops.close(p->ops.user, i);
        q_clear(t);
        rec_plan_free(&t->pl);
        free(t->init);
    }
    pthread_mutex_lock(&p->mu);
    memset(p->t, 0, sizeof p->t);
    p->n = 0;
    p->running = 0;
    pthread_mutex_unlock(&p->mu);
}

void play_stop(play_t *p)
{
    pthread_mutex_lock(&p->mu);
    int was = p->running;
    p->stop = 1;
    pthread_cond_broadcast(&p->rd_cv);
    pthread_cond_broadcast(&p->fd_cv);
    pthread_mutex_unlock(&p->mu);
    if (!was) return;
    pthread_join(p->rd_th, NULL);
    pthread_join(p->fd_th, NULL);
    release_tracks(p);
}

int play_start(play_t *p, const play_track_t *tr, int n, uint64_t at_us, int speed, int paused)
{
    if (n < 1 || n > PLAY_TRACKS) return -1;
    for (int i = 0; i < n; ++i)
        if (tr[i].cam < 1 || tr[i].cam > REC_CAMS || tr[i].stream < 0 || tr[i].stream > PLAY_AUTO) return -1;
    play_stop(p);
    pthread_mutex_lock(&p->mu);
    p->stop = 0;
    p->n = n;
    for (int i = 0; i < n; ++i) {
        p->t[i].tr = tr[i];
        p->t[i].rs = tr[i].stream == PLAY_AUTO ? -1 : tr[i].stream;
        p->t[i].shown_sub = tr[i].stream == 1;
        p->t[i].gop_us = 0;             /* another stream's GOP: read again */
    }
    p->speed = speed ? speed : PLAY_Q;
    p->paused = paused;
    p->steps = 0;
    p->gap_seq = 0;
    p->full_fail = 0;                   /* other tracks: every picture tried again */
    new_epoch(p, at_us, paused ? M_NORMAL : mode_of(p, p->speed));
    pthread_mutex_unlock(&p->mu);
    /* A thread that does not start leaves nothing behind: play_stop
     * cleans up only after a start that ran, and a retry would take over
     * what the reader had made. */
    if (pthread_create(&p->rd_th, NULL, reader, p) != 0) {
        release_tracks(p);
        return -1;
    }
    if (pthread_create(&p->fd_th, NULL, feeder, p) != 0) {
        pthread_mutex_lock(&p->mu);
        p->stop = 1;
        pthread_cond_broadcast(&p->rd_cv);
        pthread_mutex_unlock(&p->mu);
        pthread_join(p->rd_th, NULL);
        release_tracks(p);
        return -1;
    }
    pthread_mutex_lock(&p->mu);
    p->running = 1;
    pthread_mutex_unlock(&p->mu);
    return 0;
}

static void steps_forget(play_t *p)
{
    for (int i = 0; i < p->n; ++i) p->t[i].step_pending = 0;
}

void play_seek(play_t *p, uint64_t at_us)
{
    pthread_mutex_lock(&p->mu);
    steps_forget(p);
    /* Elsewhere in the recordings the GOPs may differ: read again before
     * keyframes alone are taken as smooth (every picture until then). */
    for (int i = 0; i < p->n; ++i) p->t[i].gop_us = 0;
    if (p->n) new_epoch(p, at_us, p->paused ? M_NORMAL : mode_of(p, p->speed));
    pthread_mutex_unlock(&p->mu);
}

void play_set_speed(play_t *p, int speed)
{
    if (!speed) return;
    pthread_mutex_lock(&p->mu);
    p->speed = speed;
    p->last_now = now_us(p);
    p->full_t0 = 0;
    if (p->n && !p->paused && mode_of(p, speed) != p->mode) new_epoch(p, p->pos, mode_of(p, speed));
    pthread_cond_broadcast(&p->fd_cv);
    pthread_cond_broadcast(&p->rd_cv);
    pthread_mutex_unlock(&p->mu);
}

void play_pause(play_t *p, int on)
{
    pthread_mutex_lock(&p->mu);
    on = !!on;
    if (!on) steps_forget(p);
    if (p->paused != on) {
        p->paused = on;
        p->steps = 0;
        p->last_now = now_us(p);
        p->full_t0 = 0;
        if (p->n && !on && mode_of(p, p->speed) != p->mode) new_epoch(p, p->pos, mode_of(p, p->speed));
        pthread_cond_broadcast(&p->fd_cv);
    }
    pthread_mutex_unlock(&p->mu);
}

void play_step(play_t *p, int dir)
{
    pthread_mutex_lock(&p->mu);
    if (!p->n) {
        pthread_mutex_unlock(&p->mu);
        return;
    }
    p->paused = 1;
    p->step_dir = dir;
    for (int i = 0; i < p->n; ++i) {
        track_t *t = &p->t[i];
        t->step_pending = 1;
        t->step_sent = 0;
        t->step_prev = t->sent_any ? t->shown : 0;
        t->step_prev_idx = t->gop_idx;
    }
    if (dir > 0) {
        /* Frame by frame needs every picture: from the keyframes only, the
         * picture at the clock again first. */
        if (p->mode != M_NORMAL) new_epoch(p, p->pos, M_NORMAL);
        ++p->steps;
    } else if (dir < 0) {
        /* Back: the picture before the newest one shown, decoded from its
         * GOP's keyframe. */
        uint64_t ref = 0, dur = 0;
        for (int i = 0; i < p->n; ++i) {
            if (p->t[i].sent_any && p->t[i].shown > ref) ref = p->t[i].shown;
            if (p->t[i].last_dur && (!dur || p->t[i].last_dur < dur)) dur = p->t[i].last_dur;
        }
        if (!ref) ref = p->pos;
        if (!dur) dur = STEP_DUR_US;
        uint64_t to = ref > dur / 2 ? ref - dur / 2 : 0;
        p->steps = 0;
        new_epoch(p, to, M_NORMAL);
    }
    pthread_cond_broadcast(&p->fd_cv);
    pthread_mutex_unlock(&p->mu);
}

void play_redecode(play_t *p)
{
    pthread_mutex_lock(&p->mu);
    if (p->n) new_epoch(p, p->pos, p->paused ? M_NORMAL : p->mode);
    pthread_mutex_unlock(&p->mu);
}

void play_status(play_t *p, play_status_t *st)
{
    memset(st, 0, sizeof *st);
    pthread_mutex_lock(&p->mu);
    st->running = p->running;
    st->paused = p->paused;
    st->speed = p->speed;
    st->keyframes = p->mode != M_NORMAL;
    st->fell_back = p->mode == M_KEY_FWD && !play_speed_keys(p->speed) && p->speed > 4 * PLAY_Q && p->full_fail &&
                    p->speed >= p->full_fail;
    st->behind_ms = p->mode == M_NORMAL && p->speed > 4 * PLAY_Q ? (unsigned)(p->behind / 1000) : 0;
    st->rate_pct = rate_pct(p, p->speed);
    st->rate_keys = p->mode == M_KEY_FWD && rate_over(p, p->speed) && !play_speed_keys(p->speed);
    st->pos_us = p->pos;
    st->at_end = p->at_end;
    st->gap_seq = p->gap_seq;
    st->gap_from_us = p->gap_from;
    st->gap_to_us = p->gap_to;
    st->n = p->n;
    int dir = p->mode == M_KEY_REV ? -1 : 1;
    for (int i = 0; i < p->n; ++i) {
        const track_t *t = &p->t[i];
        /* as the feeder has it: nothing read yet of what is due */
        st->held |= p->running && !t->head && !t->eos && (t->next_us == NONE || upto(dir, t->next_us, p->pos));
        /* At a fast speed every picture is that much video further on. */
        uint64_t fast = p->speed > PLAY_Q ? (uint64_t)p->speed / PLAY_Q : 1;
        uint64_t hold = p->mode == M_NORMAL ? (1500000 + 2 * t->last_dur) * fast : 3 * key_step(p->speed) + 1000000;
        st->t[i].tr = t->tr;
        st->t[i].sub = t->tr.stream == PLAY_AUTO || t->capped ? t->shown_sub : t->tr.stream == 1;
        st->t[i].capped = t->capped;
        st->t[i].codec = t->shown_codec;
        st->t[i].width = t->shown_w;
        st->t[i].height = t->shown_h;
        st->t[i].frames = t->frames;
        st->t[i].shown_us = t->sent_any ? t->shown : 0;
        st->t[i].bytes = t->read_bytes;
        st->t[i].acodec = t->ainfo.codec;
        play_tstate_t s;
        if (!p->running) s = PLAY_T_OFF;
        else if (t->nodec) s = PLAY_T_NODEC;
        else if (t->offline && (!t->sent_any || dist(p->pos, t->shown) > hold)) s = PLAY_T_OFFLINE;
        else if (t->sent_any) s = dist(p->pos, t->shown) > hold && (!t->head || dist(t->head->dts, p->pos) > hold)
                                    ? PLAY_T_NONE : PLAY_T_SHOWING;
        else if (t->head) s = upto(dir, t->head->dts, p->pos) || dist(t->head->dts, p->pos) <= hold
                                  ? PLAY_T_READING : PLAY_T_NONE;
        else if (t->eos) s = PLAY_T_NONE;
        else s = t->next_us != NONE && dist(t->next_us, p->pos) > hold ? PLAY_T_NONE : PLAY_T_READING;
        st->t[i].state = s;
    }
    pthread_mutex_unlock(&p->mu);
}
