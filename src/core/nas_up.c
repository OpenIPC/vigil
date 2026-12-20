/* SPDX-License-Identifier: GPL-3.0-or-later */
/* nas_up.c — uploads to the FTP shares (nas_up.h). */
#define _GNU_SOURCE
#include "nas_up.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cam_events.h"
#include "channel.h"
#include "ftp.h"
#include "log.h"
#include "rec_sched.h"
#include "vg_random.h"
#include "vg_thread.h"

#define RETRY_MAX_S 300
#define FTP_WAIT_MS 15000

enum { IT_FILE = 1, IT_CLIP };

typedef struct {
    int      kind;                  /* 0: free */
    int      busy;                  /* being sent */
    unsigned seq;                   /* the order queued */
    char     share[CONFIG_NAS_NAME_MAX + 1];
    char     local[256];
    char     remote[192];
    int      del_after;
    int      cam, stream;
    uint64_t from_us, to_us;
    int      tries;
    time_t   next_at;
} item_t;

/* A camera's events run together: from the first start to the last
 * end, then the post; a new start within the post goes on with it. An
 * alarm rule's record action holds it until its own end. */
typedef struct {
    int         open, held, cont;   /* cont: cut from the one before (no pre) */
    time_t      t0, t_end, until;   /* until: an alarm rule's */
    unsigned    kinds;              /* SCHED_EV_* of the events in it */
    unsigned    first;              /* the SCHED_EV_* bit of the event that began it */
    const char *name[SCHED_EV_KINDS];   /* each kind's first event's name */
    char        force[CONFIG_NAS_NAME_MAX + 1]; /* an alarm rule's FTP upload: this share takes it too */
} episode_t;

/* What a share takes of each channel (nas[].video_*, snapshot_*). */
enum { W_VIDEO, W_SNAP };
typedef struct {
    uint64_t cams[2];
    unsigned ev[2];                 /* SCHED_EV_* */
} want_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cond = PTHREAD_COND_INITIALIZER;
static pthread_t       g_thr;
static int             g_running, g_sub = -1;
static volatile int    g_stop;
static const bak_src_t *g_src;
static item_t          g_q[NAS_UP_QUEUE];
static unsigned        g_seq;
static config_nas_t    g_shares[CONFIG_NAS_MAX];
static want_t          g_want[CONFIG_NAS_MAX];
static int             g_n_shares;
static uint64_t        g_cams;          /* channels with a camera: the continuous clips' */
static int             g_seg_min = NAS_UP_SEG_MIN;
static time_t          g_seg_next;      /* the next continuous cut; 0 not yet known */
static int             g_manual_clock;
static nas_up_state_t  g_st[CONFIG_NAS_MAX];
static int             g_pre = 10, g_post = 10;
static int             g_retry_s = 5, g_settle_s = 5;
static episode_t       g_ep[CHANNEL_MAX];

/* ---- names --------------------------------------------------------------------------------- */

/* `kind` with anything but letters, digits, - and _ as _. */
static void clean_kind(char *out, size_t cap, const char *kind)
{
    snprintf(out, cap, "%s", kind && *kind ? kind : "event");
    for (char *p = out; *p; ++p)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '-'))
            *p = '_';
}

int nas_up_snap_name(char *out, size_t cap, int ch, time_t t, int ms, const char *kind)
{
    struct tm tm;
    char k[24];
    if (ch < 1 || ch > 99 || !localtime_r(&t, &tm)) return -1;
    clean_kind(k, sizeof k, kind);
    int n = snprintf(out, cap, "ch%02d/%04d-%02d-%02d/%02d%02d%02d-%03d_%s.jpg", ch, tm.tm_year + 1900, tm.tm_mon + 1,
                     tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, ms < 0 ? 0 : ms % 1000, k);
    return n > 0 && (size_t)n < cap ? 0 : -1;
}

int nas_up_clip_name(char *out, size_t cap, int ch, time_t from, time_t to, const char *kind)
{
    struct tm a, b;
    char k[24];
    if (ch < 1 || ch > 99 || !localtime_r(&from, &a) || !localtime_r(&to, &b)) return -1;
    clean_kind(k, sizeof k, kind);
    int n = snprintf(out, cap, "ch%02d/%04d-%02d-%02d/%02d%02d%02d-%02d%02d%02d_%s.mp4", ch, a.tm_year + 1900,
                     a.tm_mon + 1, a.tm_mday, a.tm_hour, a.tm_min, a.tm_sec, b.tm_hour, b.tm_min, b.tm_sec, k);
    return n > 0 && (size_t)n < cap ? 0 : -1;
}

/* The share's path and `rel` as one path on the server ("" path: `rel`
 * from the login's folder). */
static void full_path(char *out, size_t cap, const char *path, const char *rel)
{
    size_t l = strlen(path);
    while (l > 1 && path[l - 1] == '/') --l;
    if (!l) snprintf(out, cap, "%s", rel);
    else if (l == 1 && path[0] == '/') snprintf(out, cap, "/%s", rel);
    else snprintf(out, cap, "%.*s/%s", (int)l, path, rel);
}

/* ---- the queue (g_lock held) ------------------------------------------------------------- */

static int share_at(const char *name)
{
    for (int i = 0; i < g_n_shares; ++i)
        if (!strcmp(g_shares[i].name, name)) return i;
    return -1;
}

static void item_drop(item_t *it)
{
    if (it->kind == IT_FILE && it->del_after) unlink(it->local);
    memset(it, 0, sizeof *it);
}

static item_t *slot_new(void)
{
    item_t *old = NULL;
    for (int i = 0; i < NAS_UP_QUEUE; ++i) {
        if (!g_q[i].kind) return &g_q[i];
        if (!g_q[i].busy && (!old || g_q[i].seq < old->seq)) old = &g_q[i];
    }
    if (!old) return NULL;
    int s = share_at(old->share);
    if (s >= 0) g_st[s].dropped++;
    vg_log("ftp %s: the upload queue is full; %s left out", old->share, old->remote);
    item_drop(old);
    return old;
}

static item_t *push(const char *share, int kind, const char *remote)
{
    int s = share_at(share);
    if (s < 0 || !remote || !*remote) return NULL;
    item_t *it = slot_new();
    if (!it) return NULL;
    it->kind = kind;
    it->seq = ++g_seq;
    snprintf(it->share, sizeof it->share, "%s", share);
    snprintf(it->remote, sizeof it->remote, "%s", remote);
    it->next_at = 0;
    return it;
}

static int queued_of(const char *share)
{
    int n = 0;
    for (int i = 0; i < NAS_UP_QUEUE; ++i) n += g_q[i].kind && !strcmp(g_q[i].share, share);
    return n;
}

int nas_up_file(const char *share, const char *local, const char *remote, int del_after)
{
    pthread_mutex_lock(&g_lock);
    item_t *it = push(share, IT_FILE, remote);
    if (it) {
        snprintf(it->local, sizeof it->local, "%s", local);
        it->del_after = del_after;
        pthread_cond_signal(&g_cond);
    }
    pthread_mutex_unlock(&g_lock);
    if (!it && del_after) unlink(local);
    return it ? 0 : -1;
}

int nas_up_clip(const char *share, int cam, int stream, uint64_t from_us, uint64_t to_us, const char *remote)
{
    if (cam < 1 || to_us <= from_us) return -1;
    pthread_mutex_lock(&g_lock);
    item_t *it = push(share, IT_CLIP, remote);
    if (it) {
        it->cam = cam;
        it->stream = stream;
        it->from_us = from_us;
        it->to_us = to_us;
        pthread_cond_signal(&g_cond);
    }
    pthread_mutex_unlock(&g_lock);
    return it ? 0 : -1;
}

unsigned nas_up_snap_kind(const char *kind)
{
    if (!kind || !*kind || !strcmp(kind, "manual") || !strcmp(kind, "playback")) return 0;
    if (!strcmp(kind, "schedule")) return SCHED_EV_CONT;
    if (!strcmp(kind, "plate")) return SCHED_EV_AI;
    int bit = ch_event_bit(kind);
    unsigned k = bit >= 0 ? rec_sched_kind(1u << bit) : 0;
    /* Video loss, tamper, the recorder's own alarms: an alarm rule's. */
    return k ? k : SCHED_EV_ALARM;
}

/* The shares that take `ch`'s (1-based) `what` (W_*) of kinds `kinds`
 * (0: a snapshot by hand, any), their names into `names`. g_lock held. */
static int shares_for(int what, int ch, unsigned kinds, char names[][CONFIG_NAS_NAME_MAX + 1])
{
    int n = 0;
    for (int i = 0; i < g_n_shares; ++i)
        if (g_want[i].cams[what] >> (ch - 1) & 1 && (!kinds || g_want[i].ev[what] & kinds))
            snprintf(names[n++], sizeof names[0], "%s", g_shares[i].name);
    return n;
}

int nas_up_snapshot(int ch, const char *local, time_t t, int ms, const char *kind)
{
    char rel[160];
    if (ch < 1 || ch > CHANNEL_MAX || nas_up_snap_name(rel, sizeof rel, ch, t, ms, kind) < 0) return 0;
    char names[CONFIG_NAS_MAX][CONFIG_NAS_NAME_MAX + 1];
    pthread_mutex_lock(&g_lock);
    int n = shares_for(W_SNAP, ch, nas_up_snap_kind(kind), names), done = 0;
    pthread_mutex_unlock(&g_lock);
    for (int i = 0; i < n; ++i) done += nas_up_file(names[i], local, rel, 0) == 0;
    return done;
}

int nas_up_event(int ch, time_t from, time_t to, unsigned kinds, const char *kind)
{
    char rel[160];
    if (ch < 1 || ch > CHANNEL_MAX || !kinds || to <= from || nas_up_clip_name(rel, sizeof rel, ch, from, to, kind) < 0)
        return 0;
    char names[CONFIG_NAS_MAX][CONFIG_NAS_NAME_MAX + 1];
    pthread_mutex_lock(&g_lock);
    int n = shares_for(W_VIDEO, ch, kinds, names), done = 0;
    pthread_mutex_unlock(&g_lock);
    for (int i = 0; i < n; ++i)
        done += nas_up_clip(names[i], ch, 0, (uint64_t)from * 1000000u, (uint64_t)to * 1000000u, rel) == 0;
    return done;
}

/* The continuous clips' length: the recording's blocks by time
 * (record.block = time: record.block_min), else NAS_UP_SEG_MIN. */
static int seg_min(const vigil_config_t *c)
{
    return !strcmp(c->record.block, "time") && c->record.block_min > 0 ? c->record.block_min : NAS_UP_SEG_MIN;
}

void nas_up_apply(const vigil_config_t *c)
{
    pthread_mutex_lock(&g_lock);
    g_n_shares = 0;
    for (int i = 0; i < c->n_nas && i < CONFIG_NAS_MAX; ++i)
        if (!strcmp(c->nas[i].type, "ftp") && share_at(c->nas[i].name) < 0) {
            const config_nas_t *n = &c->nas[i];
            g_want[g_n_shares] = (want_t){ .cams = { config_channels_bits(n->video_cams), config_channels_bits(n->snap_cams) },
                                           .ev = { config_events_bits(n->video_events), config_events_bits(n->snap_events) } };
            g_shares[g_n_shares++] = *n;
        }
    g_cams = 0;
    for (int i = 0; i < c->n_cameras && i < CHANNEL_MAX; ++i)
        if (c->cameras[i].addr.protocol[0] && c->cameras[i].enabled) g_cams |= 1ull << i;
    int seg = seg_min(c);
    if (seg != g_seg_min) {
        g_seg_min = seg;
        g_seg_next = 0;                 /* cut on the new length's clock from now */
    }
    /* The states follow their shares by name. */
    nas_up_state_t st[CONFIG_NAS_MAX];
    memset(st, 0, sizeof st);
    for (int i = 0; i < g_n_shares; ++i) {
        snprintf(st[i].name, sizeof st[i].name, "%s", g_shares[i].name);
        for (int k = 0; k < CONFIG_NAS_MAX; ++k)
            if (!strcmp(g_st[k].name, g_shares[i].name)) st[i] = g_st[k];
    }
    memcpy(g_st, st, sizeof st);
    for (int i = 0; i < NAS_UP_QUEUE; ++i)
        if (g_q[i].kind && !g_q[i].busy && share_at(g_q[i].share) < 0) item_drop(&g_q[i]);
    g_pre = c->record.pre_s > 0 ? c->record.pre_s : 0;
    g_post = c->record.post_s > 0 ? c->record.post_s : 0;
    /* New settings: try at once what waited on the old ones. */
    for (int i = 0; i < NAS_UP_QUEUE; ++i) g_q[i].next_at = 0;
    pthread_cond_signal(&g_cond);
    pthread_mutex_unlock(&g_lock);
    memset(st, 0, sizeof st);
}

int nas_up_status(const char *name, nas_up_state_t *out)
{
    pthread_mutex_lock(&g_lock);
    int s = share_at(name);
    if (s >= 0) {
        *out = g_st[s];
        out->queued = queued_of(name);
    }
    pthread_mutex_unlock(&g_lock);
    return s >= 0 ? 0 : -1;
}

void nas_up_manual_clock(int on)
{
    pthread_mutex_lock(&g_lock);
    g_manual_clock = on;
    g_seg_next = 0;
    pthread_mutex_unlock(&g_lock);
}

void nas_up_set_timing(int retry_s, int settle_s)
{
    pthread_mutex_lock(&g_lock);
    g_retry_s = retry_s > 0 ? retry_s : 1;
    g_settle_s = settle_s >= 0 ? settle_s : 0;
    pthread_mutex_unlock(&g_lock);
}

/* 5 s, 15 s, 45 s ... RETRY_MAX_S, after the n-th failure in a row. */
static int backoff(int n)
{
    long s = g_retry_s;
    for (int i = 1; i < n && s < RETRY_MAX_S; ++i) s *= 3;
    return (int)(s < RETRY_MAX_S ? s : RETRY_MAX_S);
}

/* ---- the event clips ------------------------------------------------------------------------- */

/* A kind of event `k` (one SCHED_EV_* bit) joined episode `e`, its event
 * named `name`. g_lock held. */
static void episode_join(episode_t *e, unsigned k, const char *name, time_t t)
{
    if (!e->open) {
        memset(e, 0, sizeof *e);
        e->open = 1;
        e->t0 = e->t_end = t;
        e->first = k;
    }
    int i = 0;
    while (i < SCHED_EV_KINDS - 1 && !(k >> i & 1)) ++i;
    if (!e->name[i]) e->name[i] = name;
    e->kinds |= k;
}

void nas_up_detection(int ch, unsigned type, unsigned held, time_t t)
{
    if (ch < 0 || ch >= CHANNEL_MAX) return;
    pthread_mutex_lock(&g_lock);
    episode_t *e = &g_ep[ch];
    if (held) {
        /* The event that began (or the first held, for an end's edge). */
        unsigned bit = type & held ? type & held & (0u - (type & held)) : held & (0u - held);
        int b = 0;
        while (b < CH_EV_TYPES - 1 && !(bit >> b & 1)) ++b;
        const char *nm = ch_event_name(b);
        unsigned k = rec_sched_kind(bit);
        if (k) episode_join(e, k, nm ? nm : "event", t);
        e->held = 1;
    } else if (e->open && e->held) {
        e->held = 0;
        e->t_end = t;
    }
    pthread_mutex_unlock(&g_lock);
}

void nas_up_alarm(int ch, time_t t, time_t until)
{
    if (ch < 0 || ch >= CHANNEL_MAX || until <= t) return;
    pthread_mutex_lock(&g_lock);
    episode_t *e = &g_ep[ch];
    episode_join(e, SCHED_EV_ALARM, "alarm", t);
    if (until > e->until) e->until = until;
    pthread_mutex_unlock(&g_lock);
}

void nas_up_alarm_share(int ch, time_t t, time_t until, const char *share)
{
    if (ch < 0 || ch >= CHANNEL_MAX || until <= t || !share || !*share) return;
    pthread_mutex_lock(&g_lock);
    episode_t *e = &g_ep[ch];
    episode_join(e, SCHED_EV_ALARM, "alarm", t);
    if (until > e->until) e->until = until;
    snprintf(e->force, sizeof e->force, "%s", share);
    pthread_mutex_unlock(&g_lock);
}

/* The camera events an event row of the schedule records on (rec_sched_kind). */
#define EV_BITS (CH_EV_DETECTIONS | CH_EV_ALARM_IN | CH_EV_OTHER)

static void on_cam_event(void *user, const cam_event_t *ev)
{
    (void)user;
    if (!(ev->type & EV_BITS)) return;
    nas_up_detection(ev->channel, ev->type, cam_events_held(ev->channel, ev->time) & EV_BITS, ev->time);
}

typedef struct {
    int      ch;
    time_t   a, b;
    episode_t e;
} clip_t;

/* Where a continuous clip is cut before or at `t`: a multiple of
 * `min` minutes from local midnight (on the hour for 60). */
static time_t seg_start(time_t t, int min)
{
    struct tm tm;
    if (!localtime_r(&t, &tm)) return t;
    long day_s = tm.tm_hour * 3600L + tm.tm_min * 60L + tm.tm_sec, len = min * 60L;
    return t - day_s % len;
}

/* Clip `c` to every share that takes its channel and one of its kinds,
 * named after the first of those that began (g_lock not held). */
static void clip_queue(const clip_t *c)
{
    char names[CONFIG_NAS_MAX][CONFIG_NAS_NAME_MAX + 1];
    unsigned ev[CONFIG_NAS_MAX];
    pthread_mutex_lock(&g_lock);
    int n = 0;
    for (int i = 0; i < g_n_shares; ++i)
        if (g_want[i].cams[W_VIDEO] >> c->ch & 1 && g_want[i].ev[W_VIDEO] & c->e.kinds) {
            ev[n] = g_want[i].ev[W_VIDEO] & c->e.kinds;
            snprintf(names[n++], sizeof names[0], "%s", g_shares[i].name);
        }
    if (c->e.force[0]) {
        int had = 0;
        for (int i = 0; i < n; ++i) had |= !strcmp(names[i], c->e.force);
        if (!had && n < CONFIG_NAS_MAX) {
            ev[n] = SCHED_EV_ALARM;
            snprintf(names[n++], sizeof names[0], "%s", c->e.force);
        }
    }
    pthread_mutex_unlock(&g_lock);
    for (int i = 0; i < n; ++i) {
        int k = 0;
        if (!(ev[i] & c->e.first))
            while (k < SCHED_EV_KINDS - 1 && !(ev[i] >> k & 1)) ++k;
        else
            while (k < SCHED_EV_KINDS - 1 && !(c->e.first >> k & 1)) ++k;
        char rel[160];
        if (nas_up_clip_name(rel, sizeof rel, c->ch + 1, c->a, c->b, c->e.name[k] ? c->e.name[k] : "event") == 0 &&
            nas_up_clip(names[i], c->ch + 1, 0, (uint64_t)c->a * 1000000u, (uint64_t)c->b * 1000000u, rel) < 0 &&
            !strcmp(names[i], c->e.force))
            /* an alarm rule's FTP upload names a share that is not an FTP share in force */
            vg_log("CAM%d: alarm clip not sent to %s: no such FTP share", c->ch + 1, names[i]);
    }
}

void nas_up_tick(time_t now)
{
    clip_t out[CHANNEL_MAX];
    int n = 0;
    pthread_mutex_lock(&g_lock);
    for (int ch = 0; ch < CHANNEL_MAX; ++ch) {
        episode_t *e = &g_ep[ch];
        if (!e->open) continue;
        time_t a = e->t0 - (e->cont ? 0 : g_pre);
        time_t end = e->t_end + g_post > e->until ? e->t_end + g_post : e->until;
        if (!e->held && now >= end + g_settle_s) {
            out[n++] = (clip_t){ ch, a, end, *e };
            memset(e, 0, sizeof *e);
        } else if ((e->held || now < end) && now - e->t0 >= NAS_UP_CLIP_MAX) {
            out[n++] = (clip_t){ ch, a, now, *e };
            e->t0 = now;
            e->cont = 1;
        }
    }
    /* The continuous recording: a clip of every channel whose recordings
     * a share takes continuously, cut on the clock, sent once the writer
     * has reached the store. */
    time_t ca = 0, cb = 0;
    uint64_t cont = 0;
    for (int i = 0; i < g_n_shares; ++i)
        if (g_want[i].ev[W_VIDEO] & SCHED_EV_CONT) cont |= g_want[i].cams[W_VIDEO] & g_cams;
    time_t len = (time_t)g_seg_min * 60;
    if (g_seg_next > now + len) g_seg_next = 0;          /* the clock went back */
    if (!g_seg_next) {
        /* Started (or the length changed) just after a cut: that clip is
         * still to come; later, the next. */
        time_t s0 = seg_start(now, g_seg_min);
        g_seg_next = now - s0 < g_settle_s ? s0 : seg_start(s0 + len, g_seg_min);
        if (g_seg_next < s0) g_seg_next = s0 + len;
    } else if (now >= g_seg_next + g_settle_s) {
        cb = g_seg_next;
        ca = seg_start(cb - 1, g_seg_min);
        /* The next cut: a length on, or midnight when that comes first. */
        g_seg_next = seg_start(cb + len, g_seg_min);
        if (g_seg_next <= cb) g_seg_next = cb + len;
        if (now >= g_seg_next + len) {
            /* The clock jumped on (set at last, a board without a
             * clock): no piece of a time long gone; on from now. */
            g_seg_next = 0;
            cb = 0;
        }
    }
    pthread_mutex_unlock(&g_lock);
    for (int i = 0; i < n; ++i) clip_queue(&out[i]);
    for (int ch = 0; cb && ch < CHANNEL_MAX; ++ch) {
        if (!(cont >> ch & 1)) continue;
        clip_t c = { .ch = ch, .a = ca, .b = cb, .e = { .kinds = SCHED_EV_CONT, .first = SCHED_EV_CONT } };
        c.e.name[0] = "continuous";
        clip_queue(&c);
    }
}

/* ---- the worker -------------------------------------------------------------------------- */

typedef struct {
    ftp_t      *f;
    const char *path;
    int         begun, rc;
    uint64_t    bytes;
} sink_t;

/* The export's bytes into the data connection, STOR at the first: a
 * range with nothing recorded makes no file. */
static int clip_sink(void *user, const void *p, size_t len)
{
    sink_t *s = user;
    if (!s->begun) {
        s->rc = ftp_put_begin(s->f, s->path);
        if (s->rc) return -1;
        s->begun = 1;
    }
    s->rc = ftp_put_write(s->f, p, len);
    s->bytes += len;
    return s->rc ? -1 : 0;
}

/* Send `it` in session `f`: FTP_OK, FTP_EFILE (try again later or give
 * up), FTP_ECONN (the session broke), or 1 (left out: nothing to send). */
static int send_item(ftp_t *f, const config_nas_t *sh, const item_t *it, char *err, size_t cap)
{
    char path[400], dir[400];
    full_path(path, sizeof path, sh->path, it->remote);
    snprintf(dir, sizeof dir, "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash) *slash = 0;
    else dir[0] = 0;
    if (dir[0] && ftp_mkdirs(f, dir) == FTP_ECONN) {
        snprintf(err, cap, "%s", ftp_error(f));
        return FTP_ECONN;
    }
    int rc;
    if (it->kind == IT_FILE) {
        int fd = open(it->local, O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            snprintf(err, cap, "%s: %s", it->local, strerror(errno));
            return 1;
        }
        rc = ftp_put_begin(f, path);
        if (rc != FTP_OK) {
            close(fd);
            snprintf(err, cap, "%s", ftp_error(f));
            return rc;
        }
        char buf[16384];
        ssize_t r = 0;
        while (rc == FTP_OK && (r = read(fd, buf, sizeof buf)) > 0) rc = ftp_put_write(f, buf, (size_t)r);
        close(fd);
        int e = ftp_put_end(f);
        if (rc == FTP_OK && r < 0) {
            /* The file could not be read to the end: no half of it stays. */
            if (e != FTP_ECONN) ftp_delete(f, path);
            snprintf(err, cap, "%s: cannot read it", it->local);
            return e == FTP_ECONN ? FTP_ECONN : FTP_EFILE;
        }
        /* A write that failed: the session's fault if the end got no answer either. */
        rc = rc == FTP_OK ? e : e == FTP_ECONN ? FTP_ECONN : FTP_EFILE;
    } else {
        if (!g_src || !g_src->export_mp4) {
            snprintf(err, cap, "no recordings to read clips from");
            return 1;
        }
        sink_t s = { .f = f, .path = path };
        bak_export_t x = { .cam = it->cam, .stream = it->stream, .from_us = it->from_us, .to_us = it->to_us,
                           .layout = BAK_LAYOUT_FRAG, .gaps = BAK_GAPS_KEEP };
        uint64_t end = 0;
        char e2[160] = "";
        int xr = g_src->export_mp4(g_src->user, &x, clip_sink, &s, &end, e2, sizeof e2);
        if (!s.begun) {
            if (s.rc != FTP_OK) {               /* STOR refused, or no data connection */
                snprintf(err, cap, "%s", ftp_error(f));
                return s.rc;
            }
            snprintf(err, cap, xr == 0 ? "nothing recorded then" : "the recording: %s", e2);
            return xr == 0 ? 1 : FTP_EFILE;
        }
        int e = ftp_put_end(f);
        if (s.rc != FTP_OK) {
            rc = e == FTP_ECONN ? FTP_ECONN : FTP_EFILE;
        } else if (xr != 0) {
            /* The store could not give all of it: no half clip stays. */
            if (e != FTP_ECONN) ftp_delete(f, path);
            snprintf(err, cap, "the recording: %s", e2);
            return e == FTP_ECONN ? FTP_ECONN : FTP_EFILE;
        } else {
            rc = e;
        }
    }
    if (rc != FTP_OK) {
        snprintf(err, cap, "%s", ftp_error(f));
        if (rc == FTP_EFILE) ftp_delete(f, path);
    }
    return rc;
}

/* The next item ready to go (of `share`, NULL any), or NULL. g_lock held. */
static item_t *next_ready(const char *share, time_t now)
{
    item_t *best = NULL;
    for (int i = 0; i < NAS_UP_QUEUE; ++i) {
        item_t *it = &g_q[i];
        if (!it->kind || it->busy || it->next_at > now) continue;
        if (share && strcmp(it->share, share)) continue;
        if (!best || it->seq < best->seq) best = it;
    }
    return best;
}

/* A session that could not connect or log in, or broke: the share's
 * files wait. g_lock held. */
static void session_failed(int s, const char *share, const char *why, time_t now)
{
    if (s >= 0) {
        g_st[s].connected = 0;
        g_st[s].fails++;
        snprintf(g_st[s].error, sizeof g_st[s].error, "%s", why);
    }
    int wait = backoff(s >= 0 ? g_st[s].fails : 1);
    for (int i = 0; i < NAS_UP_QUEUE; ++i)
        if (g_q[i].kind && !g_q[i].busy && !strcmp(g_q[i].share, share)) g_q[i].next_at = now + wait;
}

static void session(const char *share)
{
    config_nas_t sh;
    pthread_mutex_lock(&g_lock);
    int s = share_at(share);
    if (s >= 0) {
        sh = g_shares[s];
        g_st[s].last_try = time(NULL);
    }
    pthread_mutex_unlock(&g_lock);
    if (s < 0) return;
    char err[200] = "";
    int rc;
    ftp_opts_t o = { .host = sh.server, .port = sh.port, .user = sh.anonymous ? NULL : sh.user,
                     .password = sh.password, .timeout_ms = FTP_WAIT_MS, .stop = &g_stop };
    ftp_t *f = ftp_open(&o, &rc, err, sizeof err);
    memset(&sh.password, 0, sizeof sh.password);
    if (!f) {
        pthread_mutex_lock(&g_lock);
        s = share_at(share);
        if (s >= 0 && g_st[s].connected)
            vg_log("ftp %s: %s", share, err);
        else if (s >= 0 && !g_st[s].fails)
            vg_log("ftp %s: %s; trying again", share, err);
        session_failed(s, share, err, time(NULL));
        pthread_mutex_unlock(&g_lock);
        return;
    }
    pthread_mutex_lock(&g_lock);
    s = share_at(share);
    if (s >= 0) {
        if (g_st[s].fails) vg_log("ftp %s: logged in again", share);
        g_st[s].connected = 1;
        g_st[s].fails = 0;
    }
    /* A turn for the other shares now and then. */
    for (int turn = 0; !g_stop && turn < 16; ++turn) {
        time_t now = time(NULL);
        item_t *it = next_ready(share, now);
        if (!it) break;
        it->busy = 1;
        item_t copy = *it;
        pthread_mutex_unlock(&g_lock);
        err[0] = 0;
        rc = send_item(f, &sh, &copy, err, sizeof err);
        pthread_mutex_lock(&g_lock);
        s = share_at(share);
        it->busy = 0;
        if (rc == FTP_OK) {
            if (s >= 0) {
                g_st[s].done++;
                g_st[s].last_ok = time(NULL);
                g_st[s].error[0] = 0;
                snprintf(g_st[s].last_file, sizeof g_st[s].last_file, "%.95s", copy.remote);
            }
            item_drop(it);
        } else if (rc == 1) {
            if (vg_debug()) vg_log("ftp %s: %s left out: %s", share, copy.remote, err);
            item_drop(it);
        } else if (rc == FTP_EFILE) {
            if (s >= 0) snprintf(g_st[s].error, sizeof g_st[s].error, "%.60s: %.95s", copy.remote, err);
            if (++it->tries >= NAS_UP_TRIES) {
                vg_log("ftp %s: %s given up after %d tries: %s", share, copy.remote, it->tries, err);
                if (s >= 0) g_st[s].dropped++;
                item_drop(it);
            } else {
                /* A refused file is often a full disk or a folder being made:
                 * 5 s, 10 s, 15 s ... rather than the session's long waits. */
                it->next_at = time(NULL) + (time_t)g_retry_s * it->tries;
            }
        } else {
            /* Counted for the file too: a file that breaks every session
             * it is sent in must not hold its share for ever. */
            vg_log("ftp %s: %s", share, err);
            if (++it->tries >= NAS_UP_TRIES * 2) {
                vg_log("ftp %s: %s given up: each try broke the session", share, copy.remote);
                if (s >= 0) g_st[s].dropped++;
                item_drop(it);
            }
            session_failed(s, share, err, time(NULL));
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
    ftp_close(f);
}

static void *worker(void *arg)
{
    vg_thread_name("nas-up");
    (void)arg;
    time_t ticked = 0;
    pthread_mutex_lock(&g_lock);
    while (!g_stop) {
        time_t now = time(NULL);
        if (now != ticked && !g_manual_clock) {
            ticked = now;
            pthread_mutex_unlock(&g_lock);
            nas_up_tick(now);
            pthread_mutex_lock(&g_lock);
        }
        item_t *it = next_ready(NULL, now);
        if (!it) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += 1;
            pthread_cond_timedwait(&g_cond, &g_lock, &ts);
            continue;
        }
        char share[CONFIG_NAS_NAME_MAX + 1];
        snprintf(share, sizeof share, "%s", it->share);
        pthread_mutex_unlock(&g_lock);
        session(share);
        pthread_mutex_lock(&g_lock);
    }
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

int nas_up_start(const bak_src_t *src)
{
    if (g_running) return 0;
    g_src = src;
    g_stop = 0;
    if (pthread_create(&g_thr, NULL, worker, NULL) != 0) return -1;
    g_running = 1;
    g_sub = cam_events_subscribe(on_cam_event, NULL);
    if (g_sub < 0) vg_log("ftp: no room to subscribe to the camera events; no event clips uploaded");
    return 0;
}

void nas_up_stop(void)
{
    if (!g_running) return;
    if (g_sub >= 0) cam_events_unsubscribe(g_sub);
    g_sub = -1;
    pthread_mutex_lock(&g_lock);
    g_stop = 1;
    pthread_cond_signal(&g_cond);
    pthread_mutex_unlock(&g_lock);
    pthread_join(g_thr, NULL);
    g_running = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < NAS_UP_QUEUE; ++i)
        if (g_q[i].kind) item_drop(&g_q[i]);
    memset(g_ep, 0, sizeof g_ep);
    g_seg_next = 0;
    pthread_mutex_unlock(&g_lock);
}

int nas_up_idle_wait(int ms)
{
    for (int t = 0; t <= ms; t += 20) {
        pthread_mutex_lock(&g_lock);
        int busy = 0;
        for (int i = 0; i < NAS_UP_QUEUE; ++i) busy |= g_q[i].kind != 0;
        pthread_mutex_unlock(&g_lock);
        if (!busy) return 0;
        usleep(20000);
    }
    return -1;
}

/* ---- the Test button ------------------------------------------------------------------------ */

int nas_up_test(const config_nas_t *n, char *msg, size_t cap)
{
    int rc;
    char err[200] = "";
    ftp_opts_t o = { .host = n->server, .port = n->port, .user = n->anonymous ? NULL : n->user,
                     .password = n->password, .timeout_ms = 10000 };
    char where[100];
    snprintf(where, sizeof where, "ftp://%.63s:%d", n->server, n->port > 0 ? n->port : FTP_PORT);
    ftp_t *f = ftp_open(&o, &rc, err, sizeof err);
    if (!f) {
        snprintf(msg, cap, "%s", err);
        return -1;
    }
    unsigned r = 0;
    vg_random(&r, sizeof r, VG_RAND_WEAK);
    char rel[48], path[400];
    snprintf(rel, sizeof rel, ".vigil-test-%08x.txt", r);
    full_path(path, sizeof path, n->path, rel);
    static const char body[] = "vigil: a test file, deleted at once\n";
    int ok = 0;
    if (n->path[0] && ftp_mkdirs(f, n->path) < 0) {
        snprintf(msg, cap, "logged in, but %s", ftp_error(f));
    } else if (ftp_put_begin(f, path) < 0) {
        snprintf(msg, cap, "logged in, but cannot write in %s: %s", n->path[0] ? n->path : "its folder",
                 ftp_error(f));
    } else if (ftp_put_write(f, body, sizeof body - 1) < 0 || ftp_put_end(f) < 0) {
        snprintf(msg, cap, "logged in, but the file was not written: %s", ftp_error(f));
    } else if (ftp_delete(f, path) < 0) {
        snprintf(msg, cap, "logged in and wrote a file, but cannot delete it (%s); uploads work", ftp_error(f));
        ok = 1;
    } else {
        snprintf(msg, cap, "%s: logged in as %s, wrote and deleted a file in %s", where,
                 n->anonymous || !n->user[0] ? "anonymous" : n->user, n->path[0] ? n->path : "its folder");
        ok = 1;
    }
    ftp_close(f);
    return ok ? 0 : -1;
}
