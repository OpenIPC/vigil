/* SPDX-License-Identifier: GPL-3.0-or-later */
/* detgate.h — whether a camera's next picture is worth the recorder's
 * look (recdet.h; docs/detection.md, "The motion gate"): a look costs the
 * shared engine, and most of the time nothing moves in front of a camera.
 *
 * What says something moves, per camera, in this order:
 *   1. the camera's own alarms, once it has proven it sends its motion
 *      alarms (prove_bits): a motion report from it within
 *      alarm_trust_ms, its event origin not lost since. While any of its
 *      alarms is held (motion, or a person, vehicle, ... it recognised:
 *      cam_events.h), and alarm_tail_ms after (an alarm may be a pulse,
 *      its end right after its start), its pictures are looked at; else
 *      skipped. A camera that sends only its recognitions (people, a
 *      line crossed, plates) is not trusted to say when nothing moves:
 *      the measure decides, and its recognitions are looked at too;
 *   2. otherwise the platform's motion measure on the picture itself
 *      (hal_det_look's HAL_DET_MOTION_GATE: a hardware block, or the CPU
 *      where that costs less than the look): a still picture is skipped;
 *   3. a platform without a measure: every picture is looked at.
 * Whatever says so:
 *   - a forced cycle: when the last look is force_ms old, the next
 *     force_frames pictures are looked at, so a person standing still or
 *     a camera whose alarm was missed is seen again;
 *   - activity: a look that finds something new or moved (a box that
 *     overlaps none of the last look's by act_iou) keeps the cycle going.
 *     A parked car, found in the same place each time, is not activity.
 *
 * Plain C, no locking: recdet keeps one per camera under its lock. Time
 * in milliseconds of a monotonic clock, never 0. */
#ifndef DETGATE_H
#define DETGATE_H

#include <stdint.h>

typedef struct {
    int   force_ms;                 /* a look at least this often (3000) */
    int   force_frames;             /* the pictures a forced cycle looks at (2) */
    int   alarm_tail_ms;            /* looks go on this long after the camera's alarm ends (3000) */
    int   alarm_trust_ms;           /* its alarms count while its last report is this recent (600000) */
    float act_iou;                  /* a find overlapping none of the last look's finds this much is activity (0.5) */
    unsigned prove_bits;            /* the alarms (CH_EV_*) that prove the camera reports what moves (CH_EV_MOTION) */
} detgate_params_t;

void detgate_defaults(detgate_params_t *p);

/* What to do with the camera's next picture. */
enum { DETGATE_SKIP = 0,            /* not worth a look: nothing asked of the platform */
       DETGATE_LOOK,                /* look */
       DETGATE_IF_MOVING };         /* the platform measures its motion, and looks only if it moved */

/* What decides now (the status). */
enum { DETGATE_BY_NONE = 0,         /* nothing: every picture looked at */
       DETGATE_BY_ALARMS,           /* the camera's alarms */
       DETGATE_BY_MOTION };         /* the platform's motion measure */

/* Why a picture was looked at. */
enum { DETGATE_WHY_UNGATED = 0, DETGATE_WHY_ALARM, DETGATE_WHY_MOVING, DETGATE_WHY_FORCED, DETGATE_WHY_N };

#define DETGATE_BOXES 16

typedef struct {
    detgate_params_t p;
    /* the camera's alarms */
    unsigned alarm_bits;            /* CH_EV_* it holds now */
    int64_t  alarm_last_ms;         /* its last report (a start or an end); 0: none since it was proven lost */
    int64_t  alarm_end_ms;          /* its alarm last ended; 0 never */
    /* the platform's measure: -1 not known yet, 0 none here, 1 there is one */
    int      measure;
    int64_t  measure_retry_ms;      /* none here: asked again from then */
    /* the cycle */
    int64_t  last_look_ms;          /* 0 none */
    int      force_left;
    int      why;                   /* DETGATE_WHY_* of the picture detgate_want let through */
    /* the last look's finds, for activity: x, y, w, h fractions */
    int      nbox;
    float    box[DETGATE_BOXES][4];
    /* what it decided, since it was made: pictures skipped or looked at,
     * looks by why, and those whose finds were activity */
    unsigned long long pictures, skipped, looked[DETGATE_WHY_N], active;
} detgate_t;

void detgate_init(detgate_t *g, const detgate_params_t *p);

/* The camera's alarms held now changed to `bits` (0: they ended) at `now`. */
void detgate_alarm(detgate_t *g, unsigned bits, int64_t now);
/* The camera's event origin was lost (its connection, its subscription):
 * its alarms count again only once it sends one. */
void detgate_alarm_lost(detgate_t *g);
/* DETGATE_BY_* in force at `now`. */
int  detgate_by(const detgate_t *g, int64_t now);

/* The camera's next picture at `now`: DETGATE_SKIP, DETGATE_LOOK or
 * DETGATE_IF_MOVING; *measure 1: ask the platform to measure its motion
 * whatever the answer (its reference stays the camera's latest). */
int  detgate_want(detgate_t *g, int64_t now, int *measure);

/* What came of it: the platform's measure (-1: it has none, or did not
 * measure; 0 still; 1 moving), then one of skipped or looked. A picture
 * the platform did not have (no new one yet) is neither. */
void detgate_measured(detgate_t *g, int moving, int64_t now);
void detgate_skipped(detgate_t *g);
/* A look at `now` found `n` objects at boxes[i] (x, y, w, h fractions). */
void detgate_looked(detgate_t *g, const float (*boxes)[4], int n, int64_t now);
/* The next force_frames pictures are wanted whatever their motion (as a
 * forced cycle): a vehicle only just seen, whose plate is due from the
 * look that sees it again, though it may have stopped (a barrier). */
void detgate_keep(detgate_t *g);

#endif /* DETGATE_H */
