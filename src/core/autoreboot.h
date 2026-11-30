/* SPDX-License-Identifier: GPL-3.0-or-later */
/* autoreboot.h — the scheduled reboot's clock (reboot in vigil.yaml).
 *
 * A plan is off, daily at hh:mm, or weekly on a day at hh:mm, in local
 * time (the process's TZ, which mgmt_time_set keeps in step with
 * /etc/TZ). Each day the plan falls on has one instant:
 *
 *   - the first moment the wall clock reads hh:mm or later that day;
 *   - when hh:mm does not exist (the hour the clocks skip in spring),
 *     the end of the gap: 02:30 on such a day is 03:00;
 *   - when it exists twice (the hour repeated in autumn), its first pass.
 *
 * ar_check, called every second or so, says when to go. It never reboots
 * twice for one instant: an instant is done once acted on (or missed),
 * and one the board has booted since (`booted` later than it) is done
 * too, so a board that came back within the same minute, or within the
 * repeated hour, does not go again. While the recorder is busy (an
 * upgrade, a format, a disk test) the instant is held, for up to
 * AR_HOLD_MAX, and the reboot goes as soon as it is not; after that it is
 * given up until the next one. An instant vigild was not running for (or
 * the clock jumped over) is not caught up: missed by more than
 * AR_LATE_MAX, it is skipped.
 *
 * Pure: the caller gives the time, the boot time and what is busy.
 */
#ifndef AUTOREBOOT_H
#define AUTOREBOOT_H

#include <stddef.h>
#include <time.h>

typedef enum { AR_OFF, AR_DAILY, AR_WEEKLY } ar_mode_t;

typedef struct {
    ar_mode_t mode;
    int       wday;                 /* weekly: 0 Sunday .. 6 Saturday (struct tm's) */
    int       hour, min;
} ar_plan_t;

#define AR_LATE_MAX 60              /* s: an instant is acted on within its minute */
#define AR_HOLD_MAX (2 * 3600)      /* s: how long a busy recorder holds it off */
#define AR_MISSED_SAID 600          /* s: a miss more recent than this is AR_MISSED, an older one AR_WAIT */

/* "HH:MM", 00:00 .. 23:59: 0, else -1. */
int ar_parse_hhmm(const char *s, int *hour, int *min);
/* reboot.schedule ("off", "daily", "weekly"), reboot.day ("mon" ..
 * "sun") and reboot.time ("HH:MM"): 0, else -1 (the plan off). */
int ar_plan_parse(const char *schedule, const char *day, const char *hhmm, ar_plan_t *out);

/* The plan's instant on local date y-mon-mday (mon 1..12), or 0 when the
 * plan is off or that day is not its day. */
time_t ar_instant(const ar_plan_t *p, int y, int mon, int mday);
/* The plan's first instant after `t`; 0 when off. */
time_t ar_next(const ar_plan_t *p, time_t t);

typedef struct {
    time_t done;                    /* the last instant acted on, given up or missed */
    time_t held;                    /* the instant being held off (busy), 0 none */
} ar_state_t;

typedef enum {
    AR_WAIT,                        /* nothing to do now */
    AR_GO,                          /* reboot now (`*at`: the instant) */
    AR_HOLD,                        /* due, but busy: held from now on (`busy` says why) */
    AR_GIVE_UP,                     /* held for AR_HOLD_MAX: this one is skipped */
    AR_MISSED,                      /* was due AR_LATE_MAX .. AR_MISSED_SAID ago, not held: skipped */
} ar_verdict_t;

/* What to do at `now`. `booted`: when the system booted (wall clock),
 * `busy`: what keeps the recorder from rebooting now, NULL nothing.
 * `*at` (may be NULL) gets the instant concerned. A clock before 2020
 * (not set yet) is never acted on. */
ar_verdict_t ar_check(const ar_plan_t *p, ar_state_t *st, time_t now, time_t booted, const char *busy,
                      time_t *at);

#endif /* AUTOREBOOT_H */
