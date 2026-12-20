/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ai_events.c — the cameras' detections found again (ai_events.h). */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ai_events.h"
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

static int log_rec(void *user, const logrec_t *r)
{
    acc_t *a = user;
    if (r->active == 0) return 0;                   /* an end */
    int type = rec_event_type(r->type);
    if (!wanted(a->q, r->ch, type, r->time) || in_store(a, r->ch, type, r->time)) return 0;
    ai_event_t e;
    memset(&e, 0, sizeof e);
    e.time = r->time;
    e.cam = r->ch;
    e.type = type;
    e.from_log = 1;
    return push(a, &e) < 0 ? -1 : 0;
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

/* Everything `q` asks for, oldest first, in a->ev. 0, or -1. */
static int gather(const ai_sources_t *src, const ai_query_t *q, acc_t *a)
{
    memset(a, 0, sizeof *a);
    a->q = q;
    if (q->to <= q->from) return 0;
    if (src->pool) {
        rec_event_t *ev = NULL;
        int n = rec_q_events(src->pool, 0, 0, (uint64_t)q->from * 1000000, (uint64_t)q->to * 1000000, 0, AI_EV_MAX,
                             &ev);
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
            if (e.type == REC_EV_PLATE && rec_q_plate_of(src->pool, &ev[i], &pl) == 0) {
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
        rec_box_t *bx = NULL;
        int nb = a->n && (q->has_area || one) ? rec_q_boxes(src->pool, one, (uint64_t)(q->from > 1 ? q->from - 1 : 0) * 1000000,
                                    (uint64_t)(q->to + AI_BOX_TAIL_S) * 1000000, AI_BOXES_MAX, &bx)
                      : 0;
        a->n = ai_events_boxes(a->ev, a->n, bx, nb > 0 ? nb : 0, q->has_area ? &q->area : NULL);
        free(bx);
        a->store_n = a->n;
    }
    /* an area asks where: the alarm log's events say nothing of it */
    if (src->alarms && !q->has_area) {
        char types[256] = "";
        size_t o = 0;
        for (int t = REC_EV_MOTION; t <= REC_EV_OTHER; ++t)
            if (!q->types || (q->types & (1u << t))) {
                int w = snprintf(types + o, sizeof types - o, "%s%s", o ? "," : "", rec_event_name(t));
                if (w > 0) o += (size_t)w;
            }
        logfilter_t f;
        memset(&f, 0, sizeof f);
        f.from = q->from;
        f.to = q->to - 1;
        f.ch = -1;
        f.type = types;
        logbook_each(src->alarms, &f, log_rec, a);
    }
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
    acc_t a;
    if (gather(src, q, &a) < 0) return -1;
    int take = out && max > 0 ? (a.n < max ? a.n : max) : 0;
    for (int i = 0; i < take; ++i) out[i] = a.ev[q->oldest_first ? i : a.n - 1 - i];
    pictures(src->snap_dirs, out, take);
    ai_events_images(src->img_root, out, take);
    free(a.ev);
    return a.n;
}

/* ---- licence plates ------------------------------------------------------------------------- */

int ai_plates_search(const ai_sources_t *src, const ai_query_t *q, const char *match, ai_plate_t *out, int max)
{
    if (!src->pool || q->to <= q->from) return 0;
    rec_plate_q_t *r = NULL;
    int n = rec_q_plates(src->pool, 0, (uint64_t)q->from * 1000000, (uint64_t)q->to * 1000000, match,
                         !q->oldest_first, AI_EV_MAX, &r);
    if (n < 0) return -1;
    int total = 0;
    ai_event_t *ev = out && max > 0 ? calloc((size_t)max, sizeof *ev) : NULL;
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

void ai_stats_add(ai_stats_t *st, const ai_event_t *e)
{
    if (e->type < 1 || e->type >= REC_EV_TYPES || e->cam < 1 || e->cam > AI_CAMS) return;
    int lo = 0, hi = st->n_buckets;
    if (!hi || e->time < st->start[0] || e->time >= st->start[hi]) return;
    while (hi - lo > 1) {
        int mid = (lo + hi) / 2;
        if (st->start[mid] <= e->time) lo = mid;
        else hi = mid;
    }
    struct tm tm;
    if (localtime_r(&e->time, &tm)) ++st->by_hod[tm.tm_hour][e->type];
    ++st->by_bucket[lo][e->type];
    ++st->by_cam[e->cam][e->type];
    ++st->total[e->type];
    ++st->events;
}

int ai_stats_collect(const ai_sources_t *src, const ai_query_t *q, ai_stats_t *st)
{
    ai_query_t q2 = *q;
    q2.from = st->start[0];
    q2.to = st->start[st->n_buckets];
    q2.oldest_first = 1;
    acc_t a;
    if (gather(src, &q2, &a) < 0) return -1;
    for (int i = 0; i < a.n; ++i) ai_stats_add(st, &a.ev[i]);
    free(a.ev);
    return 0;
}
