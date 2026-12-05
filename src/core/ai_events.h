/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ai_events.h — the cameras' detections found again (docs/ui.md, AI:
 * Event search and Statistics; docs/api.md, GET /api/v1/ai/stats).
 *
 * Where they come from:
 *   the store's event log   every camera event as it began, with its
 *                           length and whether it fell inside a recording
 *                           (rec_read.h's rec_q_events, the API's
 *                           /record/events); while a pool is mounted
 *   the alarm log           the camera events' starts (logs.h), for what
 *                           the store has not: no disk then, the pool
 *                           unmounted or taken over. One that the store
 *                           has (same camera and kind within 2 s) is not
 *                           counted twice.
 *   the snapshot directory  the picture taken when it began
 *                           (snapshot_on_event; snap_store.h: named after
 *                           the camera and the kind), within 30 s of it
 *   the images share        the pictures the camera sent with it (ai_img.h:
 *                           the frame and the target, a plate's by its
 *                           text), from 2 s before it to its end (at
 *                           least 10 s; a plate PLATE_SAME_S)
 * Only the cameras' own kinds (motion .. other: REC_EV_MOTION ..
 * REC_EV_OTHER, and the licence plates read, REC_EV_PLATE), not the
 * recorder's (disk). A plate's text is the store's plates' log's.
 */
#ifndef AI_EVENTS_H
#define AI_EVENTS_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "ai_img.h"
#include "logbook.h"
#include "rec_fmt.h"
#include "rec_pool.h"
#include "snap_store.h"

#define AI_EV_MAX       200000          /* events read for one question, at most */
#define AI_SNAP_WINDOW  30              /* s after an event's start its picture may be */
#define AI_BUCKETS_MAX  96
#define AI_CAMS         36              /* = REC_CAMS */

typedef struct {
    time_t   time;                      /* began, wall clock */
    uint32_t dur_ms;                    /* 0: not known (the alarm log's) */
    int      cam;                       /* 1-based */
    int      type;                      /* REC_EV_MOTION .. REC_EV_OTHER */
    int      recorded;                  /* inside a recording */
    int      from_log;                  /* only in the alarm log */
    char     snapshot[SNAP_NAME_MAX];   /* its picture in the snapshot directory; "" none */
    char     plate[25];                 /* REC_EV_PLATE: the plate; "" not known */
    int      plate_unconfirmed;         /* the plate is the camera's unconfirmed guess */
    uint64_t img;                       /* its pictures in the images share (ai_img.h); 0 none */
    int      img_pics;                  /* AI_PIC_* there */
} ai_event_t;

typedef struct {
    time_t   from, to;                  /* began in [from, to) */
    uint64_t cams;                      /* bit cam-1; 0 every camera */
    unsigned types;                     /* bit REC_EV_*; 0 every camera kind */
    int      oldest_first;
} ai_query_t;

/* Where to look (any may be NULL: not there). */
typedef struct {
    rec_pool_t *pool;
    logbook_t  *alarms;
    const struct snap_dirs *snap_dirs;  /* where the snapshots are (snap_where.h) */
    const char *img_root;               /* the images share (ai_img_root) */
} ai_sources_t;

/* The sources of the running vigild: the store's pool when mounted, the
 * alarm log, the snapshot directories the settings say, the images share.
 * `dirs` holds the snapshot directories and `img` the share's name (their
 * storage; either may be NULL: not looked for). */
void ai_sources_now(ai_sources_t *src, struct snap_dirs *dirs);
void ai_sources_img(ai_sources_t *src, char *img, size_t cap);

/* The events `q` asks for, newest first (or oldest), the first `max` of
 * them into `out` (may be NULL to count). How many there are, or -1. */
int ai_events_search(const ai_sources_t *src, const ai_query_t *q, ai_event_t *out, int max);

/* Each of `ev` (time, cam, type, dur_ms and plate set) given the
 * pictures its camera sent with it from the images share `root` (img,
 * img_pics; NULL root: none). */
void ai_events_images(const char *root, ai_event_t *ev, int n);

/* A licence plate found again (the store's plates' log). */
typedef struct {
    time_t time;
    int    cam;                         /* 1-based */
    char   text[25], country[5], kind[13];
    int    conf;                        /* 0..100; -1 not said */
    int    unconfirmed;                 /* the camera's unconfirmed guess */
    int    recorded;
    char   snapshot[SNAP_NAME_MAX];     /* the picture taken as it was read ("plate"); "" none */
    uint64_t img;                       /* the camera's pictures of it (ai_img.h); 0 none */
    int      img_pics;
} ai_plate_t;

/* The plates of q's cameras and time (its types not looked at) whose
 * text holds `match` (plate_match; NULL or "": any), newest first (or
 * oldest), the first `max` into `out` (may be NULL to count). How many
 * there are, or -1. */
int ai_plates_search(const ai_sources_t *src, const ai_query_t *q, const char *match, ai_plate_t *out, int max);

/* Counts: per bucket (an hour, or a day from local midnight) and kind,
 * per camera and kind, and in all. */
typedef struct {
    int      n_buckets;
    int      bucket_s;                  /* 3600, or 86400 (days: from local midnights) */
    time_t   start[AI_BUCKETS_MAX + 1]; /* each bucket's start, and the end */
    unsigned by_bucket[AI_BUCKETS_MAX][REC_EV_TYPES];
    unsigned by_cam[AI_CAMS + 1][REC_EV_TYPES];     /* [cam][type], cam 1-based */
    unsigned total[REC_EV_TYPES];
    unsigned events;
} ai_stats_t;

/* Buckets of `bucket_s` (3600 or 86400) over [from, to): at most
 * AI_BUCKETS_MAX (the range is cut). 0, or -1 (bad arguments). */
int ai_stats_init(ai_stats_t *st, time_t from, time_t to, int bucket_s);
void ai_stats_add(ai_stats_t *st, const ai_event_t *e);
/* The events of `q` (its range taken from st) counted into `st`. */
int ai_stats_collect(const ai_sources_t *src, const ai_query_t *q, ai_stats_t *st);

#endif /* AI_EVENTS_H */
