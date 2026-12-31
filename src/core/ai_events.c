/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ai_events.c — the cameras' detections found again (ai_events.h). */
#define _DEFAULT_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ai_events.h"
#include "ev_ram.h"
#include "channel.h"
#include "config.h"
#include "logs.h"
#include "plate.h"
#include "rec_read.h"
#include "det_box.h"
#include "rec_store.h"
#include "snap_where.h"

#define SNAPS_MAX 4096                  /* pictures looked at, newest first */

void ai_sources_now(ai_sources_t *src, snap_dirs_t *dirs)
{
    memset(src, 0, sizeof *src);
    rec_store_status_t *st = malloc(sizeof *st);
    if (st) {
        rec_store_status(st);
        if (st->state == RP_READY || st->state == RP_READONLY) src->pool = rec_store_pool();
        free(st);
    }
    src->alarms = logs_alarms();
    vigil_config_t *c = dirs ? malloc(sizeof *c) : NULL;
    if (c) {
        config_get(c);
        if (snap_where_all(c, dirs) > 0) src->snap_dirs = dirs;
    }
    free(c);
}

void ai_sources_img(ai_sources_t *src, char *img, size_t cap)
{
    src->img_root = img && cap && ai_img_root(img, cap) == 0 ? img : NULL;
}

static int wanted(const ai_query_t *q, int cam, int type, time_t t)
{
    if ((type < REC_EV_MOTION || type > REC_EV_OTHER) && type != REC_EV_PLATE && type != REC_EV_ANIMAL &&
        type != REC_EV_LOITER)
        return 0;
    if (cam < 1 || cam > AI_CAMS) return 0;
    if (q->cams && !(q->cams & (1ull << (cam - 1)))) return 0;
    if (q->types && !(q->types & (1u << type))) return 0;
    return t >= q->from && t < q->to;
}

typedef struct {
    ai_event_t *ev;
    int         n, cap;
    int         store_n;                /* the first store_n are the store's */
    const ai_query_t *q;
} acc_t;

static int push(acc_t *a, const ai_event_t *e)
{
    if (a->n >= AI_EV_MAX) return -1;
    if (a->n == a->cap) {
        int nc = a->cap ? a->cap * 2 : 256;
        ai_event_t *p = realloc(a->ev, (size_t)nc * sizeof *p);
        if (!p) return -1;
        a->ev = p;
        a->cap = nc;
    }
    a->ev[a->n++] = *e;
    return 0;
}

static int by_time(const void *x, const void *y)
{
    const ai_event_t *a = x, *b = y;
    if (a->time != b->time) return a->time < b->time ? -1 : 1;
    if (a->cam != b->cam) return a->cam - b->cam;
    return a->type - b->type;
}

/* Is it one the store has already? (sorted store events: a binary search) */
static int in_store(const acc_t *a, int cam, int type, time_t t)
{
    int lo = 0, hi = a->store_n;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (a->ev[mid].time < t - 2) lo = mid + 1;
        else hi = mid;
    }
    for (int i = lo; i < a->store_n && a->ev[i].time <= t + 2; ++i)
        if (a->ev[i].cam == cam && a->ev[i].type == type) return 1;
    return 0;
}

/* An event of the alarm log, read once for the whole question. */
typedef struct {
    uint32_t t;
    uint8_t  cam, type;
} log_ev_t;

typedef struct {
    log_ev_t *ev;
    int       n, cap;
    const ai_query_t *q;
} logs_t;

static int log_rec(void *user, const logrec_t *r)
{
    logs_t *l = user;
    if (r->active == 0) return 0;                   /* an end */
    int type = rec_event_type(r->type);
    if (!wanted(l->q, r->ch, type, r->time)) return 0;
    if (l->n == l->cap) {
        int nc = l->cap ? l->cap * 2 : 256;
        log_ev_t *p = realloc(l->ev, (size_t)nc * sizeof *p);
        if (!p) return -1;
        l->ev = p;
        l->cap = nc;
    }
    l->ev[l->n++] = (log_ev_t){ (uint32_t)r->time, (uint8_t)r->ch, (uint8_t)type };
    return 0;
}

static int log_by_time(const void *x, const void *y)
{
    const log_ev_t *a = x, *b = y;
    return a->t != b->t ? (a->t < b->t ? -1 : 1) : 0;
}

static void logs_read(logbook_t *lb, const ai_query_t *q, logs_t *l)
{
    memset(l, 0, sizeof *l);
    l->q = q;
    if (!lb) return;
    char types[256] = "";
    size_t o = 0;
    for (int t = REC_EV_MOTION; t < REC_EV_TYPES; ++t)
        if (t != REC_EV_DISK && t != REC_EV_PLATE && (!q->types || (q->types & (1u << t)))) {
            int w = snprintf(types + o, sizeof types - o, "%s%s", o ? "," : "", rec_event_name(t));
            if (w > 0) o += (size_t)w;
        }
    logfilter_t f;
    memset(&f, 0, sizeof f);
    f.from = q->from;
    f.to = q->to - 1;
    f.ch = -1;
    f.type = types;
    logbook_each(lb, &f, log_rec, l);
    if (l->n > 1) qsort(l->ev, (size_t)l->n, sizeof *l->ev, log_by_time);
}

static int box_after(const rec_box_t *bx, int nb, uint32_t t)
{
    int lo = 0, hi = nb;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (bx[mid].time < t) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

int ai_events_boxes(ai_event_t *ev, int n, const rec_box_t *bx, int nb, const det_box_t *area)
{
    int k = 0;
    for (int i = 0; i < n; ++i) {
        ai_event_t *e = &ev[i];
        e->n_boxes = 0;
        int hit = 0;
        uint32_t t0 = (uint32_t)e->time, end = t0 + (e->dur_ms + 999) / 1000 + 2;
        int first = box_after(bx, nb, t0 > 0 ? t0 - 1 : 0);
        for (int j = first; j < nb && bx[j].time <= end; ++j) {
            if (bx[j].cam != e->cam || bx[j].type != e->type) continue;
            const uint8_t q[4] = { bx[j].x, bx[j].y, bx[j].w, bx[j].h };
            if (e->n_boxes < AI_EV_BOXES) memcpy(e->box[e->n_boxes], q, 4);
            ++e->n_boxes;
            if (area && !hit) {
                det_box_t b;
                det_box_dq(q, &b);
                hit = det_box_overlap(&b, area);
            }
        }
        /* None in its own time: the thinning (det_box_thin) left out a box
         * that stayed where the last one kept was, up to DET_THIN_S before;
         * that last one is where it was. */
        for (int j = first; !e->n_boxes && j-- > 0 && bx[j].time + DET_THIN_S >= t0;) {
            if (bx[j].cam != e->cam || bx[j].type != e->type) continue;
            const uint8_t q[4] = { bx[j].x, bx[j].y, bx[j].w, bx[j].h };
            memcpy(e->box[0], q, 4);
            e->n_boxes = 1;
            if (area) {
                det_box_t b;
                det_box_dq(q, &b);
                hit = det_box_overlap(&b, area);
            }
        }
        if (!area || hit) {
            if (k != i) ev[k] = *e;
            ++k;
        }
    }
    return k;
}

/* ---- a period read a piece at a time ----------------------------------------------------
 *
 * A month of a busy recorder's motion is more events than a small one has
 * memory for (150 bytes each: tens of megabytes, and vigild was killed),
 * for a page of 200. So the period is read in windows, from the end the
 * answer starts at, each window's size following how much the last held. */

#define WIN_EVENTS 8000                 /* more in a window: a smaller one */
#define WIN_START  (6 * 3600)
#define WIN_LEAST  60

typedef struct {
    time_t from, to;                    /* what is left */
    int    oldest_first;
    time_t w, lo, hi;                   /* the window: [lo, hi) */
} win_t;

static win_t win_of(const ai_query_t *q) { return (win_t){ q->from, q->to, q->oldest_first, WIN_START, 0, 0 }; }

static int win_next(win_t *w)
{
    if (w->to <= w->from) return 0;
    if (w->w > w->to - w->from) w->w = w->to - w->from;
    w->lo = w->oldest_first ? w->from : w->to - w->w;
    w->hi = w->lo + w->w;
    return 1;
}

/* It held `n`: 1 too many, to be read again smaller; 0 done with. */
static int win_split(win_t *w, int n)
{
    if (n <= WIN_EVENTS || w->w <= WIN_LEAST) return 0;
    w->w = w->w / 2 > WIN_LEAST ? w->w / 2 : WIN_LEAST;
    return 1;
}
static void win_done(win_t *w, int n)
{
    if (w->oldest_first) w->from = w->hi;
    else w->to = w->lo;
    if (n < WIN_EVENTS / 8) w->w *= 2;
}

/* One question at a time: the web asks for each camera chosen at once. */
static pthread_mutex_t g_ask = PTHREAD_MUTEX_INITIALIZER;

/* The window's events, oldest first, in a->ev; `detail`: with their boxes
 * and plates. 0, or 1: too many in it (w made smaller). */
static int gather(const ai_sources_t *src, const ai_query_t *q, win_t *w, const logs_t *logs, int detail, acc_t *a)
{
    memset(a, 0, sizeof *a);
    a->q = q;
    if (src->pool) {
        /* a little around it: the alarm log's of one just over the edge are known as its */
        time_t lo = w->lo - 3 > q->from ? w->lo - 3 : q->from, hi = w->hi + 3 < q->to ? w->hi + 3 : q->to;
        rec_event_t *ev = NULL;
        int n = rec_q_events(src->pool, 0, 0, (uint64_t)lo * 1000000, (uint64_t)hi * 1000000, 0, AI_EV_MAX, &ev);
        if (win_split(w, n)) {
            free(ev);
            return 1;
        }
        for (int i = 0; i < n; ++i) {
            time_t t = (time_t)(ev[i].time_us / 1000000);
            if (!wanted(q, ev[i].cam, ev[i].type, t)) continue;
            ai_event_t e;
            memset(&e, 0, sizeof e);
            e.time = t;
            e.dur_ms = ev[i].dur_ms;
            e.cam = ev[i].cam;
            e.type = ev[i].type;
            e.recorded = ev[i].chunk != REC_NONE;
            rec_plate_t pl;
            if (detail && e.type == REC_EV_PLATE && rec_q_plate_of(src->pool, &ev[i], &pl) == 0) {
                snprintf(e.plate, sizeof e.plate, "%s", pl.text);
                e.plate_unconfirmed = pl.unconfirmed;
            }
            if (push(a, &e) < 0) break;
        }
        free(ev);
        if (a->n > 1) qsort(a->ev, (size_t)a->n, sizeof *a->ev, by_time);   /* none: a->ev is NULL */
        /* their boxes, for an area or one camera (shown with its events):
         * one camera's asked alone; not read for every camera's events
         * without an area (the log of a busy range is large) */
        int one = q->cams && !(q->cams & (q->cams - 1)) ? __builtin_ctzll(q->cams) + 1 : 0;
        if (q->has_area || (detail && one)) {
            rec_box_t *bx = NULL;
            time_t b0 = lo > DET_THIN_S + 1 ? lo - DET_THIN_S - 1 : 0;
            int nb = a->n ? rec_q_boxes(src->pool, one, (uint64_t)b0 * 1000000, (uint64_t)(hi + AI_BOX_TAIL_S) * 1000000,
                                        AI_BOXES_MAX, &bx)
                          : 0;
            a->n = ai_events_boxes(a->ev, a->n, bx, nb > 0 ? nb : 0, q->has_area ? &q->area : NULL);
            free(bx);
        }
        a->store_n = a->n;
    }
    /* an area asks where: the alarm log's events say nothing of it */
    for (int i = 0; i < logs->n && !q->has_area; ++i) {
        const log_ev_t *l = &logs->ev[i];
        if ((time_t)l->t < w->lo) continue;
        if ((time_t)l->t >= w->hi) break;
        if (in_store(a, l->cam, l->type, l->t)) continue;
        ai_event_t e;
        memset(&e, 0, sizeof e);
        e.time = l->t;
        e.cam = l->cam;
        e.type = l->type;
        e.from_log = 1;
        if (push(a, &e) < 0) break;
    }
    /* the plates' log is in the store: with none written to, the last ones
     * are in memory */
    if (src->alarms && !q->has_area) {
        ev_ram_plate_t *pl = malloc(EV_RAM_MAX * sizeof *pl);
        int n = pl ? ev_ram_plates(w->lo, w->hi, pl, EV_RAM_MAX) : 0;
        for (int i = 0; i < n; ++i) {
            if (!wanted(q, pl[i].cam, REC_EV_PLATE, pl[i].time) || in_store(a, pl[i].cam, REC_EV_PLATE, pl[i].time)) continue;
            ai_event_t e;
            memset(&e, 0, sizeof e);
            e.time = pl[i].time;
            e.cam = pl[i].cam;
            e.type = REC_EV_PLATE;
            e.from_log = 1;
            e.plate_unconfirmed = pl[i].unconfirmed;
            snprintf(e.plate, sizeof e.plate, "%s", pl[i].text);
            if (push(a, &e) < 0) break;
        }
        free(pl);
    }
    int k = 0;
    for (int i = 0; i < a->n; ++i) {
        if (a->ev[i].time < w->lo || a->ev[i].time >= w->hi) continue;
        if (k != i) a->ev[k] = a->ev[i];
        ++k;
    }
    a->n = k;
    if (a->n > 1) qsort(a->ev, (size_t)a->n, sizeof *a->ev, by_time);
    return 0;
}

/* Each event's picture: the nearest of its camera and kind at or after
 * its start, within AI_SNAP_WINDOW. */
static void pictures(const snap_dirs_t *dirs, ai_event_t *ev, int n)
{
    if (!dirs || !n) return;
    snap_file_t *f = malloc(SNAPS_MAX * sizeof *f);
    if (!f) return;
    /* Each directory's newest, together: a channel's pictures are in its group's. */
    int nf = 0;
    for (int d = 0; d < dirs->n && nf < SNAPS_MAX; ++d) {
        int k = snap_list(dirs->d[d], f + nf, SNAPS_MAX - nf, NULL);
        if (k > 0) nf += k < SNAPS_MAX - nf ? k : SNAPS_MAX - nf;
    }
    for (int i = 0; i < n; ++i) {
        const char *kind = rec_event_name(ev[i].type);
        long best = AI_SNAP_WINDOW + 1;
        for (int k = 0; k < nf; ++k) {
            long d = (long)(f[k].time - ev[i].time);
            if (f[k].ch != ev[i].cam || d < -1 || d > AI_SNAP_WINDOW || strcmp(f[k].kind, kind)) continue;
            if (labs(d) < best) {
                best = labs(d);
                snprintf(ev[i].snapshot, sizeof ev[i].snapshot, "%s", f[k].name);
            }
        }
    }
    free(f);
}

/* ---- the images share ------------------------------------------------------------------- */

#define IMG_DAYS 6                      /* days' indexes held while matching */

typedef struct {
    const char *root;
    struct {
        int           ymd, n;
        ai_img_rec_t *r;
        unsigned      used;
    } d[IMG_DAYS];
    unsigned tick;
} imgs_t;

static void imgs_free(imgs_t *m)
{
    for (int i = 0; i < IMG_DAYS; ++i) free(m->d[i].r);
}

static int imgs_day(imgs_t *m, int ymd, ai_img_rec_t **r)
{
    int lru = 0;
    for (int i = 0; i < IMG_DAYS; ++i) {
        if (m->d[i].ymd == ymd) {
            m->d[i].used = ++m->tick;
            *r = m->d[i].r;
            return m->d[i].n;
        }
        if (m->d[i].used < m->d[lru].used) lru = i;
    }
    free(m->d[lru].r);
    m->d[lru].r = NULL;
    int n = ai_img_day_read(m->root, ymd, &m->d[lru].r);
    m->d[lru].ymd = ymd;
    m->d[lru].n = n < 0 ? 0 : n;
    m->d[lru].used = ++m->tick;
    *r = m->d[lru].r;
    return m->d[lru].n;
}

/* The pictures of camera `cam`'s detection of kind `k` near `t` (s) for
 * `win_ms`, a plate's by its text: 0 with *id and *pics, or -1. */
static int img_find(imgs_t *m, int cam, ai_kind_t k, time_t t, int64_t win_ms, const char *plate, uint64_t *id,
                    int *pics)
{
    if (!m->root || k == AI_KIND_NONE) return -1;
    char norm[PLATE_TEXT * 2] = "";
    if (plate && plate[0]) plate_norm(plate, norm, sizeof norm);
    int64_t t_ms = (int64_t)t * 1000;
    int days[2] = { ai_img_day_of(t_ms - 2000), ai_img_day_of(t_ms + win_ms) };
    for (int i = 0; i < 2; ++i) {
        if (i && days[1] == days[0]) break;
        ai_img_rec_t *r;
        int n = imgs_day(m, days[i], &r);
        int at = ai_img_match(r, n, cam, k, t_ms, win_ms, norm[0] ? norm : NULL);
        if (at >= 0) {
            *id = r[at].id;
            *pics = r[at].pics;
            return 0;
        }
    }
    return -1;
}

void ai_events_images(const char *root, ai_event_t *ev, int n)
{
    if (!root || !n) return;
    imgs_t m;
    memset(&m, 0, sizeof m);
    m.root = root;
    for (int i = 0; i < n; ++i) {
        ai_event_t *e = &ev[i];
        int64_t win = e->type == REC_EV_PLATE ? PLATE_SAME_S * 1000 : (int64_t)e->dur_ms + 2000;
        if (win < 10000) win = 10000;
        ai_kind_t k = e->type == REC_EV_PLATE ? AI_KIND_PLATE : e->type == REC_EV_HUMAN ? AI_KIND_HUMAN
                    : e->type == REC_EV_FACE ? AI_KIND_FACE : e->type == REC_EV_VEHICLE ? AI_KIND_VEHICLE : AI_KIND_NONE;
        if (img_find(&m, e->cam, k, e->time, win, e->plate, &e->img, &e->img_pics) < 0 && k == AI_KIND_VEHICLE)
            img_find(&m, e->cam, AI_KIND_PLATE, e->time, win, NULL, &e->img, &e->img_pics);   /* a PlateDetect alarm */
    }
    imgs_free(&m);
}

int ai_events_search(const ai_sources_t *src, const ai_query_t *q, ai_event_t *out, int max)
{
    int total = 0, take = 0;
    if (!out || max < 0) max = 0;
    pthread_mutex_lock(&g_ask);
    logs_t logs;
    logs_read(q->has_area || q->to <= q->from ? NULL : src->alarms, q, &logs);
    for (win_t w = win_of(q); win_next(&w);) {
        acc_t a;
        if (gather(src, q, &w, &logs, take < max, &a)) continue;
        for (int i = 0; i < a.n && take < max; ++i) out[take++] = a.ev[q->oldest_first ? i : a.n - 1 - i];
        total += a.n;
        win_done(&w, a.n);
        free(a.ev);
    }
    free(logs.ev);
    pictures(src->snap_dirs, out, take);
    ai_events_images(src->img_root, out, take);
    for (int i = 0; i < take; ++i)
        if (!out[i].snapshot[0] && !out[i].img && !out[i].recorded)
            ev_ram_find(out[i].cam, out[i].type, out[i].time, out[i].plate, out[i].snapshot);
    pthread_mutex_unlock(&g_ask);
    return total;
}

/* ---- licence plates ------------------------------------------------------------------------- */

int ai_plates_search(const ai_sources_t *src, const ai_query_t *q, const char *match, ai_plate_t *out, int max)
{
    if (!src->pool || q->to <= q->from) return 0;
    int total = 0, read = 0;
    pthread_mutex_lock(&g_ask);
    ai_event_t *ev = out && max > 0 ? calloc((size_t)max, sizeof *ev) : NULL;
    for (win_t w = win_of(q); win_next(&w);) {
        rec_plate_q_t *r = NULL;
        int n = rec_q_plates(src->pool, 0, (uint64_t)w.lo * 1000000, (uint64_t)w.hi * 1000000, match, !q->oldest_first,
                             AI_EV_MAX, &r);
        if (n < 0 && !read) {
            free(ev);
            pthread_mutex_unlock(&g_ask);
            return -1;
        }
        read = 1;
        if (win_split(&w, n)) {
            free(r);
            continue;
        }
        for (int i = 0; i < n; ++i) {
            const rec_plate_t *p = &r[i].pl;
            if (p->cam < 1 || p->cam > AI_CAMS || (q->cams && !(q->cams & (1ull << (p->cam - 1))))) continue;
            if (ev && total < max) {
                ai_plate_t *o = &out[total];
                memset(o, 0, sizeof *o);
                o->time = (time_t)(p->time_us / 1000000);
                o->cam = p->cam;
                o->conf = p->conf <= 100 ? p->conf : -1;
                o->unconfirmed = p->unconfirmed;
                o->recorded = r[i].chunk != REC_NONE;
                snprintf(o->text, sizeof o->text, "%s", p->text);
                snprintf(o->country, sizeof o->country, "%s", p->country);
                snprintf(o->kind, sizeof o->kind, "%s", p->kind);
                ev[total].time = o->time;
                ev[total].cam = o->cam;
                ev[total].type = REC_EV_PLATE;
                snprintf(ev[total].plate, sizeof ev[total].plate, "%s", p->text);
                ev[total].plate_unconfirmed = p->unconfirmed;
            }
            ++total;
        }
        free(r);
        win_done(&w, n);
    }
    if (ev) {
        int k = total < max ? total : max;
        pictures(src->snap_dirs, ev, k);
        ai_events_images(src->img_root, ev, k);
        for (int i = 0; i < k; ++i) {
            snprintf(out[i].snapshot, sizeof out[i].snapshot, "%s", ev[i].snapshot);
            out[i].img = ev[i].img;
            out[i].img_pics = ev[i].img_pics;
        }
        free(ev);
    }
    pthread_mutex_unlock(&g_ask);
    return total;
}

/* ---- statistics ---------------------------------------------------------------------------- */

int ai_stats_init(ai_stats_t *st, time_t from, time_t to, int bucket_s)
{
    memset(st, 0, sizeof *st);
    if (to <= from || (bucket_s != 3600 && bucket_s != 86400)) return -1;
    st->bucket_s = bucket_s;
    struct tm tm;
    localtime_r(&from, &tm);
    tm.tm_sec = tm.tm_min = 0;
    if (bucket_s == 86400) tm.tm_hour = 0;
    tm.tm_isdst = -1;
    time_t t = mktime(&tm);
    int n = 0;
    while (t < to && n < AI_BUCKETS_MAX) {
        st->start[n++] = t;
        if (bucket_s == 86400) {
            ++tm.tm_mday;
            tm.tm_hour = 0;
            tm.tm_isdst = -1;
            t = mktime(&tm);
        } else {
            t += 3600;
        }
    }
    st->start[n] = t;
    st->n_buckets = n;
    return 0;
}

static void stats_add_n(ai_stats_t *st, time_t t, int cam, int type, unsigned n)
{
    if (type < 1 || type >= REC_EV_TYPES || cam < 1 || cam > AI_CAMS) return;
    int lo = 0, hi = st->n_buckets;
    if (!hi || t < st->start[0] || t >= st->start[hi]) return;
    while (hi - lo > 1) {
        int mid = (lo + hi) / 2;
        if (st->start[mid] <= t) lo = mid;
        else hi = mid;
    }
    struct tm tm;
    if (localtime_r(&t, &tm)) st->by_hod[tm.tm_hour][type] += n;
    st->by_bucket[lo][type] += n;
    st->by_cam[cam][type] += n;
    st->total[type] += n;
    st->events += n;
}

void ai_stats_add(ai_stats_t *st, const ai_event_t *e) { stats_add_n(st, e->time, e->cam, e->type, 1); }

/* ---- counting: the events' time, camera and kind alone ------------------------------------- */

/* What a count needs of an event: no picture, plate or boxes (gather's
 * ai_event_t is ~300 bytes; a busy week was 100 000 of them). */
typedef struct {
    uint32_t t;
    uint8_t  cam, type;
} cnt_ev_t;

typedef struct {
    cnt_ev_t *ev;
    int       n, cap, store_n;
    const ai_query_t *q;
} cnt_acc_t;

static int cnt_push(cnt_acc_t *a, uint32_t t, int cam, int type)
{
    if (a->n == a->cap) {
        int nc = a->cap ? a->cap * 2 : 1024;
        cnt_ev_t *p = realloc(a->ev, (size_t)nc * sizeof *p);
        if (!p) return -1;
        a->ev = p;
        a->cap = nc;
    }
    a->ev[a->n++] = (cnt_ev_t){ t, (uint8_t)cam, (uint8_t)type };
    return 0;
}

static int cnt_by_time(const void *x, const void *y)
{
    const cnt_ev_t *a = x, *b = y;
    return a->t != b->t ? (a->t < b->t ? -1 : 1) : a->cam != b->cam ? a->cam - b->cam : a->type - b->type;
}

/* As in_store: the store's sorted events within 2 s. */
static int cnt_in_store(const cnt_acc_t *a, int cam, int type, time_t t)
{
    int lo = 0, hi = a->store_n;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if ((time_t)a->ev[mid].t < t - 2) lo = mid + 1;
        else hi = mid;
    }
    for (int i = lo; i < a->store_n && (time_t)a->ev[i].t <= t + 2; ++i)
        if (a->ev[i].cam == cam && a->ev[i].type == type) return 1;
    return 0;
}

static int cnt_log_rec(void *user, const logrec_t *r)
{
    cnt_acc_t *a = user;
    if (r->active == 0) return 0;
    int type = rec_event_type(r->type);
    if (!wanted(a->q, r->ch, type, r->time) || cnt_in_store(a, r->ch, type, r->time)) return 0;
    return cnt_push(a, (uint32_t)r->time, r->ch, type) < 0 ? -1 : 0;
}

/* gather's events, as counts need them: the store's, then the alarm
 * log's it does not have. 0, or 1 when a read failed or was cut (what
 * was had is in `a`, not to be kept as the day's). */
static int count_events(const ai_sources_t *src, const ai_query_t *q, cnt_acc_t *a)
{
    memset(a, 0, sizeof *a);
    a->q = q;
    if (q->to <= q->from) return 0;
    int whole = 1;                      /* nothing failed or cut: fit to keep */
    if (src->pool) {
        rec_event_t *ev = NULL;
        int n = rec_q_events(src->pool, 0, 0, (uint64_t)q->from * 1000000, (uint64_t)q->to * 1000000, 0, AI_EV_MAX,
                             &ev);
        if (n < 0 || n >= AI_EV_MAX) whole = 0;
        for (int i = 0; i < n; ++i) {
            time_t t = (time_t)(ev[i].time_us / 1000000);
            if (wanted(q, ev[i].cam, ev[i].type, t) && cnt_push(a, (uint32_t)t, ev[i].cam, ev[i].type) < 0) {
                whole = 0;
                break;
            }
        }
        free(ev);
        if (a->n > 1) qsort(a->ev, (size_t)a->n, sizeof *a->ev, cnt_by_time);
        a->store_n = a->n;
    }
    if (src->alarms) {
        logfilter_t f;
        memset(&f, 0, sizeof f);
        f.from = q->from;
        f.to = q->to - 1;
        f.ch = -1;
        if (logbook_each(src->alarms, &f, cnt_log_rec, a) != 0) whole = 0;
    }
    return whole ? 0 : 1;
}

/* ---- the days kept ------------------------------------------------------------------------ */

typedef struct {
    uint8_t  hour, cam, type, pad;      /* hour: from the day's local midnight, 0..24 */
    uint32_t n;
} day_cnt_t;

static struct {
    pthread_mutex_t mu;
    const void     *pool, *alarms;      /* what they were counted from */
    uint64_t        pool_id;
    struct {
        time_t     day;                 /* its local midnight; 0 a free slot */
        int        n;
        day_cnt_t *c;
        unsigned   used;
    } d[AI_DAYS_KEPT];
    unsigned tick;
} g_days = { .mu = PTHREAD_MUTEX_INITIALIZER };

static void days_drop(void)
{
    for (int i = 0; i < AI_DAYS_KEPT; ++i) {
        free(g_days.d[i].c);
        g_days.d[i].c = NULL;
        g_days.d[i].day = 0;
        g_days.d[i].n = 0;
    }
}

void ai_stats_forget(void)
{
    pthread_mutex_lock(&g_days.mu);
    days_drop();
    pthread_mutex_unlock(&g_days.mu);
}

int ai_stats_kept(void)
{
    int n = 0;
    pthread_mutex_lock(&g_days.mu);
    for (int i = 0; i < AI_DAYS_KEPT; ++i) n += g_days.d[i].day != 0;
    pthread_mutex_unlock(&g_days.mu);
    return n;
}

static int day_cmp(const void *x, const void *y)
{
    const day_cnt_t *a = x, *b = y;
    return a->hour != b->hour ? a->hour - b->hour : a->cam != b->cam ? a->cam - b->cam : a->type - b->type;
}

/* A day's counts by hour, camera and kind, from [day, next). 0 with them
 * (*out malloc'ed, *n), or -1. */
static int day_count(const ai_sources_t *src, time_t day, time_t next, day_cnt_t **out, int *n)
{
    ai_query_t all = { day, next, 0, 0, 1, 0, { 0 } };
    cnt_acc_t a;
    *out = NULL;
    *n = 0;
    int part = count_events(src, &all, &a);
    for (int i = 0; i < a.n; ++i) a.ev[i].t = (uint32_t)((a.ev[i].t - day) / 3600);    /* the hour, for sorting */
    if (a.n > 1) qsort(a.ev, (size_t)a.n, sizeof *a.ev, cnt_by_time);
    int k = 0;
    day_cnt_t *c = a.n ? malloc((size_t)a.n * sizeof *c) : NULL;
    if (a.n && !c) {
        free(a.ev);
        return -1;
    }
    for (int i = 0; i < a.n; ++i) {
        if (k && c[k - 1].hour == a.ev[i].t && c[k - 1].cam == a.ev[i].cam && c[k - 1].type == a.ev[i].type) {
            ++c[k - 1].n;
            continue;
        }
        c[k++] = (day_cnt_t){ (uint8_t)a.ev[i].t, a.ev[i].cam, a.ev[i].type, 0, 1 };
    }
    free(a.ev);
    if (k && k < a.n) {
        day_cnt_t *r = realloc(c, (size_t)k * sizeof *c);
        if (r) c = r;
    }
    if (k > 1) qsort(c, (size_t)k, sizeof *c, day_cmp);    /* none: c is NULL */
    *out = c;
    *n = k;
    return part;
}

/* A settled day's counts into st, kept or counted now. Unlocked: a
 * count may take seconds, and the API and the screen ask at once. */
static int day_settled(const ai_sources_t *src, const ai_query_t *q, ai_stats_t *st, time_t day, time_t next)
{
    uint64_t pid = src->pool ? src->pool->pool_id : 0;
    day_cnt_t *c = NULL;
    int n = -1;
    pthread_mutex_lock(&g_days.mu);
    if (g_days.pool != src->pool || g_days.alarms != src->alarms || g_days.pool_id != pid) {
        days_drop();
        g_days.pool = src->pool;
        g_days.alarms = src->alarms;
        g_days.pool_id = pid;
    }
    for (int i = 0; i < AI_DAYS_KEPT; ++i)
        if (g_days.d[i].day == day) {
            g_days.d[i].used = ++g_days.tick;
            n = g_days.d[i].n;
            c = n ? malloc((size_t)n * sizeof *c) : NULL;
            if (n && !c) n = -1;
            else if (n) memcpy(c, g_days.d[i].c, (size_t)n * sizeof *c);
            break;
        }
    pthread_mutex_unlock(&g_days.mu);
    if (n < 0) {
        int part = day_count(src, day, next, &c, &n);
        if (part < 0) return -1;
        /* a read that failed or was cut: counted now, not kept as the day's */
        day_cnt_t *keep = n && !part ? malloc((size_t)n * sizeof *keep) : NULL;
        if (!part && (!n || keep)) {
            if (n) memcpy(keep, c, (size_t)n * sizeof *keep);
            pthread_mutex_lock(&g_days.mu);
            int slot = -1, lru = 0;
            for (int i = 0; i < AI_DAYS_KEPT && slot < 0; ++i) {
                if (g_days.d[i].day == day || !g_days.d[i].day) slot = i;
                else if (g_days.d[i].used < g_days.d[lru].used) lru = i;
            }
            if (slot < 0) slot = lru;
            /* the store may have changed while it was counted: kept only for the same one */
            if (g_days.pool == src->pool && g_days.alarms == src->alarms && g_days.pool_id == pid) {
                free(g_days.d[slot].c);
                g_days.d[slot].day = day;
                g_days.d[slot].c = keep;
                g_days.d[slot].n = n;
                g_days.d[slot].used = ++g_days.tick;
                keep = NULL;
            }
            pthread_mutex_unlock(&g_days.mu);
            free(keep);
        }
    }
    for (int i = 0; i < n; ++i) {
        time_t t = day + (time_t)c[i].hour * 3600;
        if (wanted(q, c[i].cam, c[i].type, t)) stats_add_n(st, t, c[i].cam, c[i].type, c[i].n);
    }
    free(c);
    return 0;
}

static time_t local_midnight(time_t t, int add_days)
{
    struct tm tm;
    localtime_r(&t, &tm);
    tm.tm_hour = tm.tm_min = tm.tm_sec = 0;
    tm.tm_mday += add_days;
    tm.tm_isdst = -1;
    return mktime(&tm);
}

int ai_stats_collect_p(const ai_sources_t *src, const ai_query_t *q, ai_stats_t *st, const ai_prog_t *prog)
{
    ai_query_t q2 = *q;
    q2.from = st->start[0];
    q2.to = st->start[st->n_buckets];
    q2.oldest_first = 1;
    if (q2.to <= q2.from) return 0;
    if (q2.has_area) {
        /* an area asks where: the boxes' log, as a search reads it (no day kept) */
        const logs_t none = { 0 };
        pthread_mutex_lock(&g_ask);
        for (win_t w = win_of(&q2); win_next(&w);) {
            acc_t a;
            if (gather(src, &q2, &w, &none, 0, &a)) continue;
            for (int i = 0; i < a.n; ++i) ai_stats_add(st, &a.ev[i]);
            win_done(&w, a.n);
            free(a.ev);
        }
        pthread_mutex_unlock(&g_ask);
        if (prog && prog->fn) prog->fn(prog->user, 1, 1);
        return 0;
    }
    time_t now = time(NULL);
    int total = 0;
    for (time_t d = local_midnight(q2.from, 0); d < q2.to; d = local_midnight(d, 1)) ++total;
    int done = 0;
    for (time_t d = local_midnight(q2.from, 0); d < q2.to; d = local_midnight(d, 1)) {
        time_t next = local_midnight(d, 1);
        if (next <= d) break;           /* a broken clock or zone */
        if (next + AI_DAY_SETTLED_S <= now) {
            if (day_settled(src, &q2, st, d, next) < 0) return -1;
        } else {
            ai_query_t qd = q2;
            qd.from = d > q2.from ? d : q2.from;
            qd.to = next < q2.to ? next : q2.to;
            cnt_acc_t a;
            if (count_events(src, &qd, &a) < 0) return -1;
            for (int i = 0; i < a.n; ++i) stats_add_n(st, (time_t)a.ev[i].t, a.ev[i].cam, a.ev[i].type, 1);
            free(a.ev);
        }
        ++done;
        if (prog && prog->fn && prog->fn(prog->user, done, total)) return -2;
    }
    return 0;
}

int ai_stats_collect(const ai_sources_t *src, const ai_query_t *q, ai_stats_t *st)
{
    return ai_stats_collect_p(src, q, st, NULL);
}

int ai_feed_limit(const struct config_ai_feed *f, ai_query_t *q)
{
    uint64_t cams = config_channels_bits(f->cameras);
    unsigned types = 0;
    for (int k = 0; config_feed_kinds[k]; ++k) {
        size_t n = strlen(config_feed_kinds[k]);
        int on = !strcmp(f->kinds, "all");
        for (const char *p = f->kinds; !on && *p; p += strcspn(p, ","), p += *p == ',')
            on = strcspn(p, ",") == n && !memcmp(p, config_feed_kinds[k], n);
        if (on) types |= 1u << rec_event_type(config_feed_kinds[k]);
    }
    q->cams = q->cams ? q->cams & cams : cams;
    q->types = q->types ? q->types & types : types;
    return q->cams && q->types ? 0 : -1;
}
