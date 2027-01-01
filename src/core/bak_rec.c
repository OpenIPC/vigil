/* SPDX-License-Identifier: GPL-3.0-or-later */
/* bak_rec.c — the backup jobs' source on the recording store (bak_rec.h):
 * its queries (rec_read.h) and its fMP4 export, the way
 * GET /api/v1/record/export.mp4 makes one (api_rec.c). */
#define _DEFAULT_SOURCE
#include "bak_rec.h"

#include <pthread.h>
#include <stdio.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "config.h"
#include "lapse.h"
#include "rec_read.h"
#include "rec_store.h"

#define PLAN_MAX   400000               /* fragments in one export: days of a camera */
#define EVENTS_MAX 20000
#define PACE_MS    200

_Static_assert(BAK_EV_TYPES == REC_EV_TYPES, "bak_jobs.h's event types are the store's");
_Static_assert(BAK_CAMS == REC_CAMS, "the same cameras");

/* The pool, while one is mounted (ours, or another recorder's to read). */
static rec_pool_t *pool(void)
{
    rec_store_status_t *st = malloc(sizeof *st);
    if (!st) return NULL;
    rec_store_status(st);
    int ok = st->state == RP_READY || st->state == RP_READONLY;
    free(st);
    return ok ? rec_store_pool() : NULL;
}

static int days(void *user, int cam, int stream, int year, int month, uint32_t *mask)
{
    (void)user;
    rec_pool_t *p = pool();
    *mask = 0;
    return p ? rec_q_days(p, cam, stream, year, month, mask) : -1;
}

/* The recordings' segments (record.block): each one a file of its own
 * at least, with its kind; their bytes the fragment tables'. */
static int spans(void *user, int cam, int stream, uint64_t from, uint64_t to, bak_span_t **out)
{
    (void)user;
    *out = NULL;
    rec_pool_t *p = pool();
    if (!p) return -1;
    rec_seg_t *sg;
    int n = rec_q_segments(p, cam, stream, from, to, &sg);
    if (n <= 0) {
        free(sg);
        return n;
    }
    *out = calloc((size_t)n, sizeof **out);
    if (!*out) {
        free(sg);
        return -1;
    }
    for (int i = 0; i < n; ++i)
        (*out)[i] = (bak_span_t){ sg[i].from_us, sg[i].to_us, sg[i].bytes, sg[i].from_us, sg[i].event, sg[i].events };
    free(sg);
    return n;
}

static int events(void *user, int cam, unsigned types, uint64_t from, uint64_t to, bak_event_t **out)
{
    (void)user;
    *out = NULL;
    rec_pool_t *p = pool();
    if (!p) return -1;
    rec_event_t *ev;
    int n = rec_q_events(p, cam, 0, from, to, 0, EVENTS_MAX, &ev);
    if (n <= 0) {
        free(ev);
        return n;
    }
    *out = calloc((size_t)n, sizeof **out);
    int k = 0;
    for (int i = 0; *out && i < n; ++i)
        if (!types || (ev[i].type < 32 && types & (1u << ev[i].type)))
            (*out)[k++] = (bak_event_t){ ev[i].time_us, ev[i].dur_ms, ev[i].type };
    free(ev);
    return *out ? k : -1;
}

/* A piece's start on the store's clock (rec_q_plan's, in ms). */
static uint64_t piece_us(const rec_piece_t *x) { return x->chunk_start_us + (uint64_t)x->t_ms * 1000; }

static int cut(void *user, int cam, int stream, uint64_t from, uint64_t to, uint64_t max, uint64_t *cut_us)
{
    (void)user;
    *cut_us = to;
    rec_pool_t *p = pool();
    if (!p) return -1;
    rec_plan_t pl;
    if (rec_q_plan(p, cam, stream, from, to, PLAN_MAX, 0, &pl) < 0) return -1;
    /* Room for the init segment with its edit list, and the segment
     * index's entry of each fragment (12 bytes). */
    uint64_t sum = (uint64_t)pl.init_len + 4096;
    for (int i = 0; i < pl.n; ++i) {
        sum += pl.p[i].size + 12;
        if (sum > max && i > 0 && piece_us(&pl.p[i]) > from) {
            *cut_us = piece_us(&pl.p[i]);
            break;
        }
    }
    rec_plan_free(&pl);
    return 0;
}

typedef struct {
    bak_sink_fn fn;
    void       *user;
    int         stopped;
} relay_t;

static int relay(void *user, const void *data, size_t len)
{
    relay_t *r = user;
    if (r->fn(r->user, data, len) < 0) {
        r->stopped = 1;
        return -1;
    }
    return 0;
}

static lapse_req_t lapse_req(const bak_export_t *x, double length_s)
{
    return (lapse_req_t){ .cam = x->cam, .stream = x->stream, .from_us = x->from_us, .to_us = x->to_us,
                          .day_a = x->day_a, .day_b = x->day_b, .speed = x->lapse, .length_s = length_s, .fps = x->fps };
}

static int lapse(void *user, const bak_export_t *x, double length_s, bak_lapse_t *out, char *err, size_t cap)
{
    (void)user;
    rec_pool_t *p = pool();
    lapse_req_t r = lapse_req(x, length_s);
    lapse_info_t in;
    lapse_part_t part[LAPSE_PARTS];
    if (!p) snprintf(err, cap, "the recordings are not there now (the pool is not mounted)");
    int n = p ? lapse_look(p, &r, &in, part, LAPSE_PARTS, err, cap) : -1;
    if (n <= 0) return -1;
    *out = (bak_lapse_t){ .recorded_s = (double)in.recorded_us / 1e6, .speed = in.speed, .slowest = in.key_s * LAPSE_FPS_MIN,
                          .files = n, .fps = in.fps };
    for (int i = 0; i < n; ++i) {
        out->bytes += part[i].bytes;
        out->length_s += (double)part[i].frames / in.fps;
    }
    return 0;
}

static int export_lapse(rec_pool_t *p, const bak_export_t *x, bak_sink_fn fn, void *sink_user, uint64_t *end_us,
                        char *err, size_t cap)
{
    lapse_req_t r = lapse_req(x, 0);
    lapse_info_t in;
    rec_plan_t pl;
    *end_us = x->to_us;
    if (lapse_resolve(p, &r, &in, err, cap) < 0) return strstr(err, "nothing recorded") ? 0 : BAK_EFAIL;
    if (lapse_plan(p, &r, &in, x->from_us, &pl) < 0) {
        snprintf(err, cap, "cannot read the recording");
        return BAK_EFAIL;
    }
    relay_t rl = { fn, sink_user, 0 };
    uint64_t next = 0;
    int rc = pl.n ? lapse_send(p, &pl, in.fps, x->max_bytes, &next, relay, &rl) : 0;
    if (rc < 0) snprintf(err, cap, "cannot read the recording");
    if (!next && pl.next_us) next = pl.next_us;
    if (next > x->from_us && next < x->to_us) *end_us = next;
    rec_plan_free(&pl);
    return !rc ? 0 : rl.stopped ? BAK_ESTOP : BAK_EFAIL;
}

static int export_mp4(void *user, const bak_export_t *x, bak_sink_fn fn, void *sink_user, uint64_t *end_us, char *err,
                      size_t cap)
{
    (void)user;
    if (x->layout != BAK_LAYOUT_FRAG) {
        snprintf(err, cap, "classic MP4 (index first) cannot be made yet: choose fragmented MP4");
        return BAK_ENOTSUP;
    }
    rec_pool_t *p = pool();
    if (!p) {
        snprintf(err, cap, "the recordings are not there now (the pool is not mounted)");
        return BAK_EFAIL;
    }
    if (x->lapse > 0) return export_lapse(p, x, fn, sink_user, end_us, err, cap);
    int gaps = x->gaps == BAK_GAPS_REMOVE ? REC_GAPS_REMOVE : REC_GAPS_KEEP;
    rec_plan_t pl;
    if (rec_q_plan(p, x->cam, x->stream, x->from_us, x->to_us, PLAN_MAX, x->cont, &pl) < 0) {
        snprintf(err, cap, "cannot read the recording");
        return BAK_EFAIL;
    }
    *end_us = x->to_us;
    if (!pl.n) {
        /* Nothing there now (the ring took it): an empty file, left out. */
        rec_plan_free(&pl);
        return 0;
    }
    /* Stopped short of `to`: a change of format, or a plan too long; the
     * rest is another file. */
    if (pl.next_us > x->from_us && pl.next_us < x->to_us && (pl.format_change || pl.n >= PLAN_MAX))
        *end_us = pl.next_us;
    mp4_buf_t init = { 0 };
    int rc = 0;
    /* The init segment, then a segment index: players learn the length and
     * where to seek without reading the whole file (Chrome reads neither
     * mehd nor the edit list). */
    if (rec_q_export_init(&pl, x->from_us, *end_us, gaps, &init) < 0 || rec_q_export_sidx(&pl, gaps, &init) < 0 ||
        init.err) {
        snprintf(err, cap, "cannot make the file's header");
        rc = BAK_EFAIL;
    } else {
        relay_t r = { fn, sink_user, 0 };
        if (relay(&r, init.p, init.len) < 0 || rec_q_send(p, &pl, pl.first_tick, gaps, 1, relay, &r) < 0) {
            rc = r.stopped ? BAK_ESTOP : BAK_EFAIL;
            if (!r.stopped) snprintf(err, cap, "a chunk could not be read, or was reused meanwhile");
        }
    }
    mp4_buf_free(&init);
    rec_plan_free(&pl);
    return rc;
}

static const bak_src_t g_src = {
    .user = NULL, .faststart = 0, .days = days, .spans = spans, .events = events, .cut = cut,
    .export_mp4 = export_mp4, .lapse = lapse,
};

const bak_src_t *bak_rec_source(void) { return &g_src; }

/* The writer's queue, looked at a few times a second at most: the status
 * walks the chunk table. */
unsigned bak_rec_pace(void)
{
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    static struct timespec at;
    static unsigned last;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    pthread_mutex_lock(&mu);
    long ms = (now.tv_sec - at.tv_sec) * 1000 + (now.tv_nsec - at.tv_nsec) / 1000000;
    if (ms >= 250 || ms < 0) {
        rec_store_status_t *st = malloc(sizeof *st);
        if (st) {
            rec_store_status(st);
            last = st->queue_max && st->queue_bytes > st->queue_max / 2 ? PACE_MS : 0;
            free(st);
        }
        at = now;
    }
    unsigned v = last;
    pthread_mutex_unlock(&mu);
    return v;
}

unsigned long long bak_rec_kept(const char *dir)
{
    rec_pool_t *p = pool(), *ms[16];
    struct stat a, b;
    if (!p || stat(dir, &a) < 0) return 0;
    int nm = rec_pool_members(p, ms, 16);
    for (int k = 0; k < nm; ++k)
        if (ms[k]->mounted && stat(ms[k]->dir, &b) == 0 && a.st_dev == b.st_dev) return rec_pool_kept(ms[k]);
    return 0;
}

/* Is `path` inside `dir` (or the same)? */
static int path_under(const char *path, const char *dir)
{
    size_t l = strlen(dir);
    while (l > 1 && dir[l - 1] == '/') --l;
    return l && !strncmp(path, dir, l) && (path[l] == '/' || !path[l]);
}

/* The filesystem `path` is on: its own, or its nearest ancestor's that
 * is there (a backup's directory made later). 0, or -1. */
static int dev_of(const char *path, dev_t *dev)
{
    char b[512];
    snprintf(b, sizeof b, "%s", path);
    struct stat st;
    while (stat(b, &st) < 0) {
        char *sl = strrchr(b, '/');
        if (!sl || sl == b) return -1;
        *sl = 0;
    }
    *dev = st.st_dev;
    return 0;
}

int bak_rec_holds(const char *dir)
{
    rec_target_status_t *t = calloc(CONFIG_REC_TARGETS, sizeof *t);
    if (!t) return 0;
    int n = rec_store_targets(t, CONFIG_REC_TARGETS), hit = 0;
    /* By the path (one inside the other), and by the filesystem: a
     * directory beside a pool, or reached through a link, takes the same
     * room. Not with record.allow_rootfs: recording then is on whatever
     * filesystem a development set-up or a test has, everything else too. */
    dev_t dd, td;
    int by_fs = !rec_store_allow_rootfs() && dev_of(dir, &dd) == 0;
    for (int i = 0; i < n && !hit; ++i) {
        if (!t[i].path[0]) continue;
        hit = path_under(t[i].path, dir) || path_under(dir, t[i].path) ||
              (by_fs && dev_of(t[i].path, &td) == 0 && td == dd);
    }
    free(t);
    return hit;
}
