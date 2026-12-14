/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * A multi-object tracker over detection boxes. See track.h for what it
 * does; this is how.
 */

#include "track.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* How far a box may move between frames and still be the same object, as
 * the overlap its predicted box must keep with it, per round (see track.h). */
#define IOU_ESTABLISHED 0.2f
#define IOU_WEAK 0.5f
#define IOU_TENTATIVE 0.3f
/* Kalman noise, relative to the box's height as ByteTrack scales it: how
 * well a box measures a position, and how fast a walking person's speed may
 * change, per second. */
#define MEAS_STD 0.05f
#define ACCEL_STD 1.0f
#define BIG 1e6

/* One coordinate: its value and rate, and their covariance. */
typedef struct {
    float p, v;
    float pp, pv, vv;
} Axis;

typedef struct {
    Axis a[4]; /* centre x, centre y, width, height */
    uint16_t id; /* 0 while tentative */
    uint8_t cls;
    float score;
    int64_t first_ms, last_ms, pred_ms;
    int hits;
    bool seen;
    float ax, ay; /* the foot point where it last stood */
    bool moved;
    int64_t moved_ms;
} Track;

#define MAX_BOXES (ANALYTICS_MAX_RECTS * 2)

struct DetectTracker {
    DetectTrackerParams p;
    Track t[DETECT_TRACK_MAX];
    int n;
    uint16_t next_id;
    double cost[DETECT_TRACK_MAX * MAX_BOXES]; /* one round's, rows x cols */
};

static void axis_init(Axis *a, float p, float scale) {
    const float m = MEAS_STD * scale;
    *a = (Axis){p, 0, m * m, 0, (10 * m) * (10 * m)};
}

/* Constant velocity over dt seconds, the rate a random walk (white
 * acceleration) of strength `q`. */
static void axis_predict(Axis *a, float dt, float q) {
    const float dt2 = dt * dt, dt3 = dt2 * dt;
    a->p += a->v * dt;
    const float pp = a->pp + 2 * dt * a->pv + dt2 * a->vv + q * dt3 / 3;
    const float pv = a->pv + dt * a->vv + q * dt2 / 2;
    const float vv = a->vv + q * dt;
    a->pp = pp, a->pv = pv, a->vv = vv;
}

static void axis_update(Axis *a, float z, float r) {
    const float s = a->pp + r;
    const float kp = a->pp / s, kv = a->pv / s;
    const float y = z - a->p;
    a->p += kp * y;
    a->v += kv * y;
    const float pp = (1 - kp) * a->pp, pv = (1 - kp) * a->pv, vv = a->vv - kv * a->pv;
    a->pp = pp, a->pv = pv, a->vv = vv;
}

static float track_h(const Track *t) { return t->a[3].p > 1 ? t->a[3].p : 1; }

static void track_predict(Track *t, int64_t now_ms) {
    const float dt = (now_ms - t->pred_ms) / 1000.0f;
    if (dt <= 0)
        return;
    const float h = track_h(t), q = (ACCEL_STD * h) * (ACCEL_STD * h);
    for (int k = 0; k < 4; k++)
        axis_predict(&t->a[k], dt, q);
    if (t->a[2].p < 1)
        t->a[2].p = 1;
    if (t->a[3].p < 1)
        t->a[3].p = 1;
    t->pred_ms = now_ms;
}

static void track_take(Track *t, const DetectBox *b, int64_t now_ms) {
    const float z[4] = {b->x + b->w / 2.0f, b->y + b->h / 2.0f, (float)b->w, (float)b->h};
    const float m = MEAS_STD * (b->h > 1 ? b->h : 1), r = m * m;
    for (int k = 0; k < 4; k++)
        axis_update(&t->a[k], z[k], r);
    t->score = b->score;
    t->last_ms = now_ms;
    t->hits++;
    t->seen = true;
    /* The filtered box's foot point, not the box's: one frame's jitter is
     * not a step. */
    const float fx = t->a[0].p, fy = t->a[1].p + t->a[3].p / 2;
    const float side = fminf(t->a[2].p, t->a[3].p);
    if (hypotf(fx - t->ax, fy - t->ay) > DETECT_TRACK_MOVED * side) {
        t->ax = fx;
        t->ay = fy;
        t->moved = true;
        t->moved_ms = now_ms;
    }
}

static float iou(const Track *t, const DetectBox *b) {
    const float tw = t->a[2].p, th = t->a[3].p;
    const float tx = t->a[0].p - tw / 2, ty = t->a[1].p - th / 2;
    const float x1 = fmaxf(tx, b->x), y1 = fmaxf(ty, b->y);
    const float x2 = fminf(tx + tw, b->x + b->w), y2 = fminf(ty + th, b->y + b->h);
    if (x2 <= x1 || y2 <= y1)
        return 0;
    const float inter = (x2 - x1) * (y2 - y1);
    return inter / (tw * th + (float)b->w * b->h - inter);
}

/* The minimum-cost assignment of `rows` to `cols` (rows <= cols), cost[r][c]
 * row-major with `cols` columns: the Hungarian method with potentials.
 * match[r] is the column row r gets. */
static void assign(const double *cost, int rows, int cols, int *match) {
    double u[DETECT_TRACK_MAX + 1] = {0}, v[MAX_BOXES + DETECT_TRACK_MAX + 1] = {0};
    int p[MAX_BOXES + DETECT_TRACK_MAX + 1] = {0};
    int way[MAX_BOXES + DETECT_TRACK_MAX + 1] = {0};
    for (int i = 1; i <= rows; i++) {
        p[0] = i;
        int j0 = 0;
        double minv[MAX_BOXES + DETECT_TRACK_MAX + 1];
        bool used[MAX_BOXES + DETECT_TRACK_MAX + 1];
        for (int j = 0; j <= cols; j++) {
            minv[j] = INFINITY;
            used[j] = false;
        }
        do {
            used[j0] = true;
            const int i0 = p[j0];
            double delta = INFINITY;
            int j1 = 0;
            for (int j = 1; j <= cols; j++) {
                if (used[j])
                    continue;
                const double cur = cost[(i0 - 1) * cols + (j - 1)] - u[i0] - v[j];
                if (cur < minv[j]) {
                    minv[j] = cur;
                    way[j] = j0;
                }
                if (minv[j] < delta) {
                    delta = minv[j];
                    j1 = j;
                }
            }
            for (int j = 0; j <= cols; j++) {
                if (used[j]) {
                    u[p[j]] += delta;
                    v[j] -= delta;
                } else {
                    minv[j] -= delta;
                }
            }
            j0 = j1;
        } while (p[j0] != 0);
        do {
            const int j1 = way[j0];
            p[j0] = p[j1];
            j0 = j1;
        } while (j0);
    }
    for (int j = 1; j <= cols; j++)
        if (p[j])
            match[p[j] - 1] = j - 1;
}

/* The next id no live track holds: after 65535 objects the counter wraps,
 * and a person standing in the shop since then must not share theirs. */
static uint16_t new_id(DetectTracker *t) {
    for (;;) {
        const uint16_t id = t->next_id++;
        if (!t->next_id)
            t->next_id = 1;
        bool held = false;
        for (int i = 0; i < t->n && !held; i++)
            held = t->t[i].id == id;
        if (!held)
            return id;
    }
}

/* One round: the tracks in `tr` (indices) against the boxes in `bx`, pairs
 * below `min_iou` or of different classes never matched. Matched tracks take
 * their box; *tr_n and *bx_n are cut down to what is left unmatched. */
static void round_(DetectTracker *t, int *tr, int *tr_n, int *bx, int *bx_n,
    const DetectBox *boxes, float min_iou, int64_t now_ms, uint16_t *ids) {
    if (!*tr_n || !*bx_n)
        return;
    /* Rows are the smaller side; a box side is padded so it is never short. */
    const bool by_track = *tr_n <= *bx_n;
    const int rows = by_track ? *tr_n : *bx_n, cols = by_track ? *bx_n : *tr_n;
    double *cost = t->cost;
    for (int r = 0; r < rows; r++)
        for (int c = 0; c < cols; c++) {
            const int ti = by_track ? tr[r] : tr[c], bi = by_track ? bx[c] : bx[r];
            const Track *k = &t->t[ti];
            const DetectBox *b = &boxes[bi];
            const float o = k->cls == b->cls ? iou(k, b) : 0;
            cost[r * cols + c] = o >= min_iou ? 1.0 - o : BIG;
        }
    int match[DETECT_TRACK_MAX > MAX_BOXES ? DETECT_TRACK_MAX : MAX_BOXES];
    for (int r = 0; r < rows; r++)
        match[r] = -1;
    assign(cost, rows, cols, match);
    bool tr_used[DETECT_TRACK_MAX] = {false}, bx_used[MAX_BOXES] = {false};
    for (int r = 0; r < rows; r++) {
        const int c = match[r];
        if (c < 0 || cost[r * cols + c] >= BIG)
            continue;
        const int tj = by_track ? r : c, bj = by_track ? c : r;
        Track *k = &t->t[tr[tj]];
        track_take(k, &boxes[bx[bj]], now_ms);
        if (!k->id && k->hits >= t->p.confirm)
            k->id = new_id(t);
        ids[bx[bj]] = k->id;
        tr_used[tj] = bx_used[bj] = true;
    }
    int n = 0;
    for (int i = 0; i < *tr_n; i++)
        if (!tr_used[i])
            tr[n++] = tr[i];
    *tr_n = n;
    n = 0;
    for (int i = 0; i < *bx_n; i++)
        if (!bx_used[i])
            bx[n++] = bx[i];
    *bx_n = n;
}

DetectTracker *detect_tracker_new(const DetectTrackerParams *p) {
    DetectTracker *t = calloc(1, sizeof(*t));
    if (!t)
        return NULL;
    t->p = p ? *p : (DetectTrackerParams){0.5f, 0.1f, 2, 2000};
    if (t->p.confirm < 1)
        t->p.confirm = 1;
    t->next_id = 1;
    return t;
}

void detect_tracker_free(DetectTracker *t) { free(t); }

void detect_tracker_reset(DetectTracker *t) { t->n = 0; }

int detect_tracker_update(DetectTracker *t, const DetectBox *boxes, int n, int64_t now_ms,
    uint16_t *ids) {
    if (n > MAX_BOXES)
        n = MAX_BOXES;
    for (int i = 0; i < n; i++)
        ids[i] = 0;
    /* What was lost for longer than the lost time is gone before anything is
     * matched: a frame after a long gap (a detector paused, nobody moving to
     * wake it) must not give an old id to whoever is there now. */
    int keep = 0;
    for (int i = 0; i < t->n; i++)
        if (now_ms - t->t[i].last_ms <= t->p.lost_ms)
            t->t[keep++] = t->t[i];
    t->n = keep;
    for (int i = 0; i < t->n; i++) {
        track_predict(&t->t[i], now_ms);
        t->t[i].seen = false;
    }
    int high[MAX_BOXES], nh = 0, low[MAX_BOXES], nl = 0;
    for (int i = 0; i < n; i++) {
        if (boxes[i].w <= 0 || boxes[i].h <= 0 || boxes[i].score < t->p.low)
            continue;
        if (boxes[i].score >= t->p.high)
            high[nh++] = i;
        else
            low[nl++] = i;
    }
    int est[DETECT_TRACK_MAX], ne = 0, tent[DETECT_TRACK_MAX], nt = 0;
    for (int i = 0; i < t->n; i++) {
        if (t->t[i].id)
            est[ne++] = i;
        else
            tent[nt++] = i;
    }
    round_(t, est, &ne, high, &nh, boxes, IOU_ESTABLISHED, now_ms, ids);
    round_(t, est, &ne, low, &nl, boxes, IOU_WEAK, now_ms, ids);
    round_(t, tent, &nt, high, &nh, boxes, IOU_TENTATIVE, now_ms, ids);

    /* Drop what is gone: a tentative track not seen again at once, an
     * established one missed for longer than the lost time. */
    keep = 0;
    for (int i = 0; i < t->n; i++) {
        const Track *k = &t->t[i];
        if (!k->seen && (!k->id || now_ms - k->last_ms > t->p.lost_ms))
            continue;
        t->t[keep++] = *k;
    }
    t->n = keep;
    /* A confident box nothing claimed is a new object. */
    for (int i = 0; i < nh && t->n < DETECT_TRACK_MAX; i++) {
        const DetectBox *b = &boxes[high[i]];
        Track *k = &t->t[t->n++];
        memset(k, 0, sizeof(*k));
        const float scale = b->h > 1 ? b->h : 1;
        axis_init(&k->a[0], b->x + b->w / 2.0f, scale);
        axis_init(&k->a[1], b->y + b->h / 2.0f, scale);
        axis_init(&k->a[2], (float)b->w, scale);
        axis_init(&k->a[3], (float)b->h, scale);
        k->cls = b->cls;
        k->score = b->score;
        k->ax = b->x + b->w / 2.0f;
        k->ay = (float)(b->y + b->h);
        k->first_ms = k->last_ms = k->pred_ms = now_ms;
        k->hits = 1;
        k->seen = true;
        if (t->p.confirm <= 1) {
            k->id = new_id(t);
            ids[high[i]] = k->id;
        }
    }
    int alive = 0;
    for (int i = 0; i < t->n; i++)
        alive += t->t[i].id != 0;
    return alive;
}

int detect_tracker_tracks(const DetectTracker *t, DetectTrack *out, int max) {
    int n = 0;
    for (int i = 0; i < t->n && n < max; i++) {
        const Track *k = &t->t[i];
        if (!k->id)
            continue;
        out[n++] = (DetectTrack){
            .id = k->id,
            .cls = k->cls,
            .x = k->a[0].p - k->a[2].p / 2,
            .y = k->a[1].p - k->a[3].p / 2,
            .w = k->a[2].p,
            .h = k->a[3].p,
            .vx = k->a[0].v,
            .vy = k->a[1].v,
            .score = k->score,
            .first_ms = k->first_ms,
            .last_ms = k->last_ms,
            .hits = k->hits,
            .seen = k->seen,
            .moved = k->moved,
            .moved_ms = k->moved_ms,
        };
    }
    return n;
}
