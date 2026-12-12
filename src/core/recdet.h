/* SPDX-License-Identifier: GPL-3.0-or-later */
/* recdet.h — the recorder's own detection (Alarm > Recorder events;
 * docs/detection.md): on a board with a neural-network engine
 * (hal_detect.h), the recorder looks at the cameras itself and reports
 * people, vehicles and animals as the cameras' own events would be.
 *
 * Per camera (cameras[].rec_detect, rec_sensitivity) how often it looks:
 * low once a second, normal 4 times, high 8 times, motion 4 times while
 * the camera reports motion. The stream it looks at is the camera's
 * sub-stream (its main stream when it has none), taken through a stream
 * tap (stream_tap.h) and decoded by the platform on a decoder of its own,
 * so what the screen shows does not matter.
 *
 * One thread shares the engine: each camera earns looks at its rate and
 * the one owed most goes next, so when the cameras ask for more than the
 * engine has, each gets its share. What it finds is reported through
 * cam_event_report (origin CAM_EV_SRC_RECORDER) as the camera's human,
 * vehicle and animal events: recorded, searched, counted and shown as a
 * camera's; a report holds the event CHANNEL_EVENT_HOLD s, so a person
 * standing there is one event, not four a second. The alarm engine gives
 * these their own rules (ALARM_SRC_REC_*).
 */
#ifndef RECDET_H
#define RECDET_H

#include "channel.h"
#include "config.h"

/* Looks a second at each rate; motion's while the camera reports motion. */
enum { RECDET_OFF = 0, RECDET_LOW, RECDET_NORMAL, RECDET_HIGH, RECDET_MOTION, RECDET_RATES };
/* "off", "low", ...: cameras[].rec_detect; RECDET_OFF for anything else. */
int recdet_rate_of(const char *s);
/* Looks a second at rate `r` (RECDET_MOTION: while there is motion). */
int recdet_rate_looks(int r);
/* The score a find needs at sensitivity "low" | "normal" | "high" (0..100). */
int recdet_min_score(const char *sensitivity);

/* The configuration's new generation (main thread). */
void recdet_apply(const vigil_config_t *c);

/* The thread: 0, or -1. A platform without detection starts nothing and
 * returns 0. */
int  recdet_start(void);
void recdet_stop(void);

typedef struct {
    int      rate;                  /* RECDET_* asked for */
    int      looking;               /* its stream is being decoded for detection */
    float    want_ps, got_ps;       /* looks a second asked for now and had (over the last seconds) */
    unsigned found;                 /* CH_EV_* it found in the last look */
    char     why[48];               /* not looking: why ("no camera", "no stream yet", "no decoder") */
} recdet_ch_t;

typedef struct {
    unsigned    kinds;              /* HAL_DET_* the platform has; 0: no detection here */
    unsigned    look_us;            /* engine time of a look (person, vehicle, animal) */
    unsigned    budget_us;          /* engine time a second */
    /* The engine's load, percent of budget_us: asked for by the settings
     * (motion cameras at their most) and had over the last seconds. */
    int         planned_pct, planned_min_pct, actual_pct;
    int         room_normal;        /* more cameras at "normal" that fit what is left */
    unsigned long long looks, behind; /* looks run; looks owed that could not be had */
    recdet_ch_t ch[CHANNEL_MAX];
} recdet_status_t;

/* A snapshot of it; any thread. */
void recdet_status(recdet_status_t *out);

#endif /* RECDET_H */
