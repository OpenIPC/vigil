/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rec_sched.h — when each camera records and takes pictures.
 *
 * Each channel has two weeks (record.schedule in the configuration): the
 * Record week, when its streams are recorded, and the Snapshot week, when
 * pictures are taken. A week is 7 days (Monday first) of 48 half hours
 * from 00:00 local time; each half hour holds a set of SCHED_EV_* bits, one
 * per kind of event the user drew there:
 *
 *   SCHED_EV_CONT    continuous: record (a picture every snapshot.interval)
 *   SCHED_EV_MOTION  while the camera reports motion
 *   SCHED_EV_ALARM   while it reports an alarm (its alarm input, another
 *                  alarm it raises: CH_EV_ALARM_IN, CH_EV_OTHER)
 *   SCHED_EV_AI      while it reports what it recognised (a person, a
 *                  face, a vehicle, an animal, a line crossed, a field
 *                  entered)
 *   SCHED_EV_POS     while a POS terminal reports a sale: no source yet,
 *                  never on
 *
 * An event's recording goes on record.post_s after it ends
 * (rec_sched_set_post); the record.pre_s before are the store's
 * (rec_store_pre). An alarm rule's record action (rec_sched_alarm)
 * records in any half hour, drawn or not: the rule asked for it. A
 * channel without a Record week records all the time;
 * without a Snapshot week it takes no pictures by the schedule.
 *
 * Each channel's Record Mode (cameras[].record_main, record_sub,
 * snapshots) says whether a week applies at all: auto follows the Record
 * week, manual records all the time, stop never; snapshots off take no
 * pictures by the schedule.
 *
 * The tables are replaced as a whole when the configuration changes and
 * read by the channel threads and the snapshot worker; changing them
 * restarts nothing.
 */
#ifndef REC_SCHED_H
#define REC_SCHED_H

#include <time.h>

#define REC_SCHED_SLOTS 48

enum {
    SCHED_EV_CONT   = 1u << 0,
    SCHED_EV_MOTION = 1u << 1,
    SCHED_EV_ALARM  = 1u << 2,
    SCHED_EV_AI     = 1u << 3,
    SCHED_EV_POS    = 1u << 4,
    SCHED_EV_KINDS  = 5,
    SCHED_EV_EVENTS = SCHED_EV_MOTION | SCHED_EV_ALARM | SCHED_EV_AI | SCHED_EV_POS,
};

/* The two weeks of a channel. */
enum { REC_SCHED_RECORD = 0, REC_SCHED_SNAP = 1, REC_SCHED_WEEKS = 2 };

/* A stream's Record Mode. */
enum { REC_MODE_AUTO = 0, REC_MODE_MANUAL = 1, REC_MODE_STOP = 2 };

typedef struct {
    int           set;                      /* 0: the default (Record: continuous; Snapshot: none) */
    unsigned char slot[7][REC_SCHED_SLOTS]; /* mon .. sun: SCHED_EV_* bits */
} rec_week_t;

typedef struct {
    unsigned char main, sub;                /* REC_MODE_* */
    unsigned char snap;                     /* pictures by the Snapshot week: 1 on, 0 off */
} rec_mode_t;

/* Replace week `which` (REC_SCHED_*) of every channel: weeks[i] for
 * channel i, `n` of them (the rest: the default). Any thread. */
void rec_sched_set(int which, const rec_week_t *weeks, int n);

/* Replace the channels' Record Modes: modes[i] for channel i, `n` of them
 * (the rest: main auto, sub stop, snapshots on). Any thread. */
void rec_sched_set_modes(const rec_mode_t *modes, int n);
rec_mode_t rec_sched_modes(int idx);

/* The bits of week `which` of `w` for a broken-down local time (tm_wday
 * 0 = Sunday); an unset week its default. */
unsigned rec_week_at(const rec_week_t *w, int which, const struct tm *tm);

/* The bits of channel `idx`'s (0-based) week `which` at `now`. */
unsigned rec_sched_slot(int which, int idx, time_t now);

/* The SCHED_EV_MOTION, SCHED_EV_ALARM and SCHED_EV_AI of `idx` going on at
 * `now`, or ended less than post_s before. */
unsigned rec_sched_events(int idx, time_t now);

/* Whether stream `sub` (0 main, 1 sub) of `idx` is recorded at `now`, by
 * its Record Mode and the Record week: REC_ON, REC_OFF (the week says no
 * now), REC_WAIT (an event half hour between events: the pre-record
 * buffer), REC_STOPPED (Record Mode stop). */
enum { REC_ON = 1, REC_OFF = 0, REC_WAIT = -1, REC_STOPPED = -2 };
int rec_sched_record(int idx, int sub, time_t now);
/* Whether it is so for an event: REC_ON in an event half hour of Record
 * Mode auto (not continuous, not manual). Its segments' kind
 * (rec_store_kind). */
int rec_sched_by_event(int idx, int sub, time_t now);

/* Whether `idx` takes pictures by the Snapshot week at `now`: the bits
 * of its half hour (0 when its snapshots are off). */
unsigned rec_sched_snap(int idx, time_t now);

/* An alarm (alarm.h, its record action) wants channel `idx` recorded
 * until `until`, whatever its Record week says (not with its Record Mode
 * stop); a later `until` extends it, an earlier one is ignored. Any
 * thread. */
void rec_sched_alarm(int idx, time_t until);
/* Whether such an alarm still wants `idx` recorded at `now`. */
int  rec_sched_alarm_on(int idx, time_t now);

/* Event recording's post (record.post_s): an event half hour goes on
 * recording this long after the camera's last event of that kind ends.
 * The first call subscribes to the camera events (cam_events.h). */
void rec_sched_set_post(unsigned post_s);
/* An edge of channel `idx`'s camera events `types` (CH_EV_* bits) at
 * `t`; `held`: the CH_EV_* bits it holds after it (the subscriber's;
 * tests). */
void rec_sched_event(int idx, unsigned types, unsigned held, time_t t);
/* The SCHED_EV_* kind of camera events `types` (CH_EV_* bits): what an
 * event half hour of that kind records on. */
unsigned rec_sched_kind(unsigned types);

/* Changes whenever what rec_sched_record or rec_sched_events say of `idx`
 * may have changed other than by the clock (an event began or ended, an
 * alarm, a new table): a reader that looks at them once a second looks
 * again at once. */
unsigned rec_sched_gen(int idx);

#endif /* REC_SCHED_H */
