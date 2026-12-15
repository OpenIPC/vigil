/* SPDX-License-Identifier: GPL-3.0-or-later */
/* detgate.c — the gate before a recorder look (detgate.h). */
#include "detgate.h"

#include <string.h>

#include "channel.h"

void detgate_defaults(detgate_params_t *p)
{
    memset(p, 0, sizeof *p);
    /* a forced cycle sees what stands still or what an alarm missed; on an
     * NT98321's two cameras (211 cycles of five pictures) the 2nd to 5th
     * found something where the 1st had found nothing in 9 (4 %), each
     * picture finding about as often as the 1st: they repeat one still view.
     * Two a cycle (the 2nd covers a miss on one picture) every 3 s took the
     * engine from 4.7 % to 3.5 % against five, 15.7 % with no gate */
    p->force_ms = 3000;
    p->force_frames = 2;
    /* an XM camera's VideoMotion came as pulses, its stop 0.1-0.4 s after
     * its start (an NT98332's cameras over an hour and a half): the alarm
     * says something happened, not how long; 3 s covers what is still in
     * view */
    p->alarm_tail_ms = 3000;
    /* a camera quiet this long is checked by the platform's own measure
     * again until its next report: its alarms may have been switched off */
    p->alarm_trust_ms = 10 * 60 * 1000;
    p->act_iou = 0.5f;
    /* its motion alarms say when nothing moves; a camera that sends only
     * what it recognised (a person, a line crossed, a plate) says nothing
     * of a car it does not look for: on an NT98332 two XM plate cameras
     * sent CarPlate pushes, and would have kept their pictures from the
     * recorder's looks between them */
    p->prove_bits = CH_EV_MOTION;
}

void detgate_init(detgate_t *g, const detgate_params_t *p)
{
    memset(g, 0, sizeof *g);
    if (p) g->p = *p;
    else detgate_defaults(&g->p);
    if (g->p.force_frames < 1) g->p.force_frames = 1;
    g->measure = -1;
}

void detgate_alarm(detgate_t *g, unsigned bits, int64_t now)
{
    const unsigned prove = g->p.prove_bits, was = g->alarm_bits;
    if (was && !bits) g->alarm_end_ms = now;
    g->alarm_bits = bits;
    /* only a motion alarm's start proves the camera sends them (the end a
     * lost origin reports for it does not); once proven, its ends count
     * as reports too */
    if ((bits & prove & ~was) || (g->alarm_last_ms && ((bits ^ was) & prove))) g->alarm_last_ms = now;
}

void detgate_alarm_lost(detgate_t *g)
{
    g->alarm_bits = 0;
    g->alarm_last_ms = 0;
    g->alarm_end_ms = 0;
}

static int trusted(const detgate_t *g, int64_t now)
{
    return g->alarm_last_ms && ((g->alarm_bits & g->p.prove_bits) || now - g->alarm_last_ms < g->p.alarm_trust_ms);
}

int detgate_by(const detgate_t *g, int64_t now)
{
    if (trusted(g, now)) return DETGATE_BY_ALARMS;
    return g->measure ? DETGATE_BY_MOTION : DETGATE_BY_NONE;
}

int detgate_want(detgate_t *g, int64_t now, int *measure)
{
    *measure = 0;
    if (!g->measure && g->measure_retry_ms && now >= g->measure_retry_ms) g->measure = -1;
    if (!g->force_left && (!g->last_look_ms || now - g->last_look_ms >= g->p.force_ms))
        g->force_left = g->p.force_frames;
    const int alarm = g->alarm_bits || (g->alarm_end_ms && now - g->alarm_end_ms < g->p.alarm_tail_ms);
    if (trusted(g, now)) {
        if (alarm) {
            g->why = DETGATE_WHY_ALARM;
            return DETGATE_LOOK;
        }
        if (g->force_left > 0) {
            g->why = DETGATE_WHY_FORCED;
            return DETGATE_LOOK;
        }
        return DETGATE_SKIP;
    }
    if (!g->measure) {
        g->why = DETGATE_WHY_UNGATED;
        return DETGATE_LOOK;
    }
    /* measured even when looked at anyway: the platform's reference is
     * then this camera's latest picture, not one from seconds ago */
    *measure = 1;
    if (alarm) {
        /* something it recognised, from a camera not trusted to say when
         * nothing moves */
        g->why = DETGATE_WHY_ALARM;
        return DETGATE_LOOK;
    }
    if (g->force_left > 0) {
        g->why = DETGATE_WHY_FORCED;
        return DETGATE_LOOK;
    }
    g->why = DETGATE_WHY_MOVING;
    return DETGATE_IF_MOVING;
}

void detgate_measured(detgate_t *g, int moving, int64_t now)
{
    if (moving < 0) {
        /* the platform has no measure, or it failed: looked at ungated,
         * and asked again a minute later (a module loaded since, a
         * passing failure) */
        g->measure = 0;
        g->measure_retry_ms = now + 60000;
        if (g->why == DETGATE_WHY_MOVING) g->why = DETGATE_WHY_UNGATED;
        return;
    }
    g->measure = 1;
}

void detgate_skipped(detgate_t *g)
{
    ++g->pictures;
    ++g->skipped;
}

static float iou(const float *a, const float *b)
{
    float x0 = a[0] > b[0] ? a[0] : b[0], y0 = a[1] > b[1] ? a[1] : b[1];
    float x1 = a[0] + a[2] < b[0] + b[2] ? a[0] + a[2] : b[0] + b[2];
    float y1 = a[1] + a[3] < b[1] + b[3] ? a[1] + a[3] : b[1] + b[3];
    if (x1 <= x0 || y1 <= y0) return 0;
    float in = (x1 - x0) * (y1 - y0), un = a[2] * a[3] + b[2] * b[3] - in;
    return un > 0 ? in / un : 0;
}

void detgate_looked(detgate_t *g, const float (*boxes)[4], int n, int64_t now)
{
    ++g->pictures;
    if (g->why >= 0 && g->why < DETGATE_WHY_N) ++g->looked[g->why];
    g->last_look_ms = now;
    /* a cycle is its pictures, whatever let each through: it never runs past them */
    if (g->force_left > 0) g->force_left--;
    if (n > DETGATE_BOXES) n = DETGATE_BOXES;
    if (n < 0) n = 0;
    int active = 0;
    for (int i = 0; i < n && !active; ++i) {
        float best = 0;
        for (int j = 0; j < g->nbox; ++j) {
            float o = iou(boxes[i], g->box[j]);
            if (o > best) best = o;
        }
        if (best < g->p.act_iou) active = 1;
    }
    if (active) {
        /* something new, or moved: keep looking while it lasts */
        ++g->active;
        if (g->force_left < g->p.force_frames) g->force_left = g->p.force_frames;
    }
    memcpy(g->box, boxes, sizeof g->box[0] * (size_t)n);
    g->nbox = n;
}

void detgate_keep(detgate_t *g)
{
    if (g->force_left < g->p.force_frames) g->force_left = g->p.force_frames;
}
