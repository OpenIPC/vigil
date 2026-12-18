/* SPDX-License-Identifier: GPL-3.0-or-later */
/* loiter.c — loitering (loiter.h): the tracker, pure, and its hub. */
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cam_events.h"
#include "channel.h"
#include "loiter.h"
#include "rec_fmt.h"

/* ---- the tracker ---------------------------------------------------------------------- */

void loiter_foot(const det_box_t *b, unsigned cls, float *x, float *y)
{
    *x = b->x + b->w / 2;
    /* a person's feet: where they stand, not where their head is (a tall
     * box reaching into the area from outside is not in it) */
    *y = cls == LOITER_PERSON ? b->y + b->h : b->y + b->h / 2;
}

static int inside(const loiter_cfg_t *c, const det_box_t *b, unsigned cls)
{
    if (!c->has_area) return 1;
    float x, y;
    loiter_foot(b, cls, &x, &y);
    return x >= c->area.x && x <= c->area.x + c->area.w && y >= c->area.y && y <= c->area.y + c->area.h;
}

/* How well box `b` fits track `k`: its overlap, or a little below the
 * least overlap that counts for a box whose centre is near (a person
 * walking at one look a second moves past their own width), scaled by
 * how near; 0 not at all. Sizes more than twice apart are not the same
 * object. */
static float fit(const loiter_track_t *k, const det_box_t *b)
{
    float iou = det_box_iou(&k->b, b);
    if (iou >= LOITER_MIN_IOU) return iou;
    float ka = k->b.w * k->b.h, ba = b->w * b->h;
    if (!(ka > 0) || !(ba > 0) || ka > 4 * ba || ba > 4 * ka) return 0;
    float dx = (k->b.x + k->b.w / 2) - (b->x + b->w / 2), dy = (k->b.y + k->b.h / 2) - (b->y + b->h / 2);
    float side = fmaxf(k->b.w, k->b.h), d = sqrtf(dx * dx + dy * dy);
    if (!(side > 0) || d > LOITER_NEAR * side) return 0;
    return LOITER_MIN_IOU * (1.0f - d / (LOITER_NEAR * side)) * 0.99f;
}

static uint16_t new_id(loiter_trk_t *t)
{
    for (;;) {
        uint16_t id = ++t->next_id;
        if (!id) continue;
        int held = 0;
        for (int i = 0; i < t->n && !held; ++i) held = t->t[i].id == id;
        if (!held) return id;
    }
}

int loiter_update(loiter_trk_t *t, const loiter_cfg_t *c, const loiter_obj_t *o, int n, int whole, int64_t now_ms,
                  loiter_hit_t *hits, int max)
{
    enum { OBJ_MAX = 64 };
    if (n > OBJ_MAX) n = OBJ_MAX;
    if (n < 0) n = 0;
    int used[OBJ_MAX] = { 0 }, took[LOITER_TRACKS] = { 0 };
    for (int j = 0; j < n; ++j)
        if (!(o[j].cls & c->kinds) || !(o[j].b.w > 0) || !(o[j].b.h > 0)) used[j] = 1;
    /* The best pairs first, greedily: a few objects a picture, and the
     * best overlap is almost always the right one. */
    for (;;) {
        float best = 0;
        int bi = -1, bj = -1;
        for (int i = 0; i < t->n; ++i) {
            if (took[i]) continue;
            for (int j = 0; j < n; ++j) {
                if (used[j] || o[j].cls != t->t[i].cls) continue;
                float f = fit(&t->t[i], &o[j].b);
                if (f > best) {
                    best = f;
                    bi = i;
                    bj = j;
                }
            }
        }
        if (bi < 0) break;
        loiter_track_t *k = &t->t[bi];
        took[bi] = used[bj] = 1;
        k->b = o[bj].b;
        k->seen_ms = now_ms;
        k->misses = 0;
        if (++k->hits == 2) k->id = new_id(t);
    }
    /* Missed by a whole look, gone after a while; anything unseen for
     * long, gone. */
    int keep = 0;
    for (int i = 0; i < t->n; ++i) {
        loiter_track_t *k = &t->t[i];
        if (!took[i] && whole) ++k->misses;
        int64_t gone = now_ms - k->seen_ms;
        if (!took[i] && ((k->misses >= LOITER_MISSES && gone >= LOITER_LOST_MS) || gone >= LOITER_GAP_MS ||
                         (k->hits < 2 && whole))) {
            continue;                   /* a one-look find not seen again: a false one */
        }
        t->t[keep] = *k;
        took[keep] = took[i];
        ++keep;
    }
    t->n = keep;
    for (int j = 0; j < n && t->n < LOITER_TRACKS; ++j) {
        if (used[j]) continue;
        loiter_track_t *k = &t->t[t->n];
        memset(k, 0, sizeof *k);
        k->cls = (uint8_t)o[j].cls;
        k->b = o[j].b;
        k->seen_ms = now_ms;
        k->hits = 1;
        took[t->n++] = 1;
    }
    /* The clocks. */
    int nh = 0;
    for (int i = 0; i < t->n; ++i) {
        loiter_track_t *k = &t->t[i];
        if (!took[i]) continue;         /* not seen now: its clock goes on where it was */
        if (inside(c, &k->b, k->cls)) {
            if (!k->in_ms) k->in_ms = now_ms;
            k->out_ms = 0;
        } else if (k->in_ms) {
            if (!k->out_ms) k->out_ms = now_ms;
            if (now_ms - k->out_ms >= LOITER_OUT_MS) {
                k->in_ms = k->out_ms = 0;
                k->fired = 0;
            }
        }
    }
    for (int i = 0; i < t->n; ++i) {
        loiter_track_t *k = &t->t[i];
        if (!k->id || !k->in_ms || k->out_ms || now_ms - k->in_ms < (int64_t)c->secs * 1000) continue;
        if (nh < max && hits) {
            hits[nh] = (loiter_hit_t){ k->id, k->cls, k->b, (int)((now_ms - k->in_ms) / 1000), !k->fired };
            ++nh;
        }
        k->fired = 1;
    }
    return nh;
}

int loiter_area_parse(const char *s, int *has, det_box_t *a)
{
    *has = 0;
    memset(a, 0, sizeof *a);
    if (!s || !*s) return 0;
    float x, y, w, h;
    char end;
    if (sscanf(s, "%f,%f,%f,%f%c", &x, &y, &w, &h, &end) != 4 || !(x >= 0) || !(y >= 0) || !(w > 0.01f) ||
        !(h > 0.01f) || x + w > 1.0001f || y + h > 1.0001f)
        return -1;
    *has = 1;
    *a = (det_box_t){ x, y, w, h };
    return 0;
}

int loiter_area_check(const char *value, char *msg, size_t cap)
{
    int has;
    det_box_t a;
    if (loiter_area_parse(value, &has, &a) == 0) return 0;
    snprintf(msg, cap, "x,y,w,h: fractions of the picture (0..1), inside it; empty for the whole picture");
    return -1;
}

int loiter_kinds_check(const char *value, char *msg, size_t cap)
{
    if (!value || !*value || !strcmp(value, "both") || !strcmp(value, "people") || !strcmp(value, "vehicles")) return 0;
    snprintf(msg, cap, "must be one of: both, people, vehicles");
    return -1;
}

unsigned loiter_kinds_of(const char *s)
{
    if (s && !strcmp(s, "people")) return LOITER_PERSON;
    if (s && !strcmp(s, "vehicles")) return LOITER_VEHICLE;
    return LOITER_PERSON | LOITER_VEHICLE;
}

/* ---- the hub ---------------------------------------------------------------------------- */

#define FED_MS 10000                    /* a camera the recorder looked at this recently ignores its own boxes */

typedef struct {
    loiter_cfg_t  cfg;
    int           on;
    loiter_trk_t *trk;                  /* while watched */
    int64_t       rec_ms;               /* the recorder's last look */
} lch_t;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static lch_t           g_ch[CHANNEL_MAX];

static int64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* The rule in force for rec_loiter on camera ch (0-based): its own, else every camera's. */
static int rule_on(const vigil_config_t *c, int ch)
{
    int all = -1;
    for (int i = 0; i < c->n_alarm_rules; ++i) {
        const config_alarm_rule_t *r = &c->alarm_rule[i];
        if (strcmp(r->source, "rec_loiter")) continue;
        if (r->camera == ch + 1) return r->enabled;
        if (r->camera == 0 && all < 0) all = i;
    }
    return all >= 0 && c->alarm_rule[all].enabled;
}

void loiter_apply(const vigil_config_t *c)
{
    pthread_mutex_lock(&g_mu);
    for (int ch = 0; ch < CHANNEL_MAX; ++ch) {
        lch_t *l = &g_ch[ch];
        const config_camera_t *k = ch < c->n_cameras ? &c->cameras[ch] : NULL;
        int on = k && k->addr.protocol[0] && k->enabled && rule_on(c, ch);
        loiter_cfg_t cfg = { 0 };
        if (on) {
            cfg.secs = !k->loiter_s ? LOITER_SECS_DEF : k->loiter_s < LOITER_SECS_MIN ? LOITER_SECS_MIN : k->loiter_s;
            cfg.kinds = loiter_kinds_of(k->loiter_kinds);
            if (loiter_area_parse(k->loiter_area, &cfg.has_area, &cfg.area) < 0) cfg.has_area = 0;
        }
        /* another area or kind: the clocks start again (a track's time
         * inside the old area is not time inside the new one) */
        if (!on || memcmp(&cfg, &l->cfg, sizeof cfg)) {
            free(l->trk);
            l->trk = NULL;
        }
        l->cfg = cfg;
        l->on = on;
    }
    pthread_mutex_unlock(&g_mu);
}

unsigned loiter_watching(int ch)
{
    if (ch < 0 || ch >= CHANNEL_MAX) return 0;
    pthread_mutex_lock(&g_mu);
    unsigned k = g_ch[ch].on ? g_ch[ch].cfg.kinds : 0;
    pthread_mutex_unlock(&g_mu);
    return k;
}

/* What the update found, reported outside the lock: the camera's event
 * (held while it is reported, so one stay is one event) and its box. */
static void report(int ch, const loiter_hit_t *h, int n)
{
    if (n <= 0) return;
    int best = 0;
    for (int i = 1; i < n; ++i)
        if (h[i].secs > h[best].secs) best = i;
    char detail[CAM_EV_DETAIL];
    snprintf(detail, sizeof detail, "%s %d s%s", h[best].cls == LOITER_PERSON ? "person" : "vehicle", h[best].secs,
             n > 1 ? " and more" : "");
    cam_event_report(ch, CH_EV_LOITER, CAM_EV_PULSE, CAM_EV_SRC_RECORDER, detail);
    /* the boxes' log only (Event search's area): the person's or vehicle's
     * own box of the same look is the heatmap's already */
    for (int i = 0; i < n; ++i) det_box_report(ch, REC_EV_LOITER, &h[i].b, DET_BOX_OWN);
}

static void feed(int ch, const loiter_obj_t *o, int n, int whole, int64_t now)
{
    loiter_hit_t hits[LOITER_TRACKS];
    int nh = 0;
    pthread_mutex_lock(&g_mu);
    lch_t *l = &g_ch[ch];
    if (whole) l->rec_ms = now;
    if (l->on && !l->trk) l->trk = calloc(1, sizeof *l->trk);
    if (l->on && l->trk) nh = loiter_update(l->trk, &l->cfg, o, n, whole, now, hits, LOITER_TRACKS);
    pthread_mutex_unlock(&g_mu);
    report(ch, hits, nh);
}

void loiter_look(int ch, const loiter_obj_t *o, int n, int64_t now_ms)
{
    if (ch < 0 || ch >= CHANNEL_MAX) return;
    feed(ch, o, n, 1, now_ms);
}

void loiter_cam_box(int ch, int type, const det_box_t *b)
{
    if (ch < 0 || ch >= CHANNEL_MAX || !b) return;
    unsigned cls = type == REC_EV_HUMAN ? LOITER_PERSON : type == REC_EV_VEHICLE ? LOITER_VEHICLE : 0;
    if (!cls) return;
    int64_t now = mono_ms();
    pthread_mutex_lock(&g_mu);
    lch_t *l = &g_ch[ch];
    int skip = !l->on || !(l->cfg.kinds & cls) || (l->rec_ms && now - l->rec_ms < FED_MS);
    pthread_mutex_unlock(&g_mu);
    if (skip) return;
    loiter_obj_t o = { *b, cls };
    feed(ch, &o, 1, 0, now);
}

void loiter_reset(void)
{
    pthread_mutex_lock(&g_mu);
    for (int ch = 0; ch < CHANNEL_MAX; ++ch) {
        free(g_ch[ch].trk);
        memset(&g_ch[ch], 0, sizeof g_ch[ch]);
    }
    pthread_mutex_unlock(&g_mu);
}
