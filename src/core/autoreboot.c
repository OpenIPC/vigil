/* SPDX-License-Identifier: GPL-3.0-or-later */
/* autoreboot.c — the scheduled reboot's clock (autoreboot.h). */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "autoreboot.h"

/* A clock before this has not been set yet (no RTC, no NTP so far). */
#define CLOCK_SANE   1577836800     /* 2020-01-01 */
/* A board up for less than this does not reboot on the schedule: it has
 * just done so, or its clock may still be a guess. */
#define MIN_UPTIME   300

int ar_parse_hhmm(const char *s, int *hour, int *min)
{
    if (!s || strlen(s) != 5 || s[2] != ':') return -1;
    for (int i = 0; i < 5; ++i)
        if (i != 2 && (s[i] < '0' || s[i] > '9')) return -1;
    int h = (s[0] - '0') * 10 + (s[1] - '0'), m = (s[3] - '0') * 10 + (s[4] - '0');
    if (h > 23 || m > 59) return -1;
    *hour = h;
    *min = m;
    return 0;
}

int ar_plan_parse(const char *schedule, const char *day, const char *hhmm, ar_plan_t *out)
{
    static const char *const days[7] = { "sun", "mon", "tue", "wed", "thu", "fri", "sat" };
    memset(out, 0, sizeof *out);
    if (!schedule || !strcmp(schedule, "off")) return 0;
    ar_mode_t mode = !strcmp(schedule, "daily") ? AR_DAILY : !strcmp(schedule, "weekly") ? AR_WEEKLY : AR_OFF;
    if (mode == AR_OFF || ar_parse_hhmm(hhmm, &out->hour, &out->min) < 0) return -1;
    out->wday = -1;
    for (int i = 0; i < 7 && day; ++i)
        if (!strcmp(day, days[i])) out->wday = i;
    if (mode == AR_WEEKLY && out->wday < 0) return -1;
    out->mode = mode;
    return 0;
}

/* Local (date, hh:mm) of `t` against the wanted one: <0, 0, >0. */
static int wall_cmp(time_t t, int y, int mon, int mday, int h, int m)
{
    struct tm b;
    localtime_r(&t, &b);
    long a = (((long)(b.tm_year + 1900) * 13 + b.tm_mon + 1) * 32 + b.tm_mday) * 1440L + b.tm_hour * 60 + b.tm_min;
    long w = (((long)y * 13 + mon) * 32 + mday) * 1440L + h * 60 + m;
    return a < w ? -1 : a > w;
}

time_t ar_instant(const ar_plan_t *p, int y, int mon, int mday)
{
    if (!p || p->mode == AR_OFF) return 0;
    struct tm d = { .tm_year = y - 1900, .tm_mon = mon - 1, .tm_mday = mday, .tm_hour = 12, .tm_isdst = -1 };
    if (mktime(&d) == (time_t)-1 || d.tm_year != y - 1900 || d.tm_mon != mon - 1 || d.tm_mday != mday) return 0;
    if (p->mode == AR_WEEKLY && d.tm_wday != p->wday) return 0;
    /* The wall time read as standard time and as summer time: each that
     * reads back as itself is a real instant, and in the repeated hour
     * both do (the first pass is the earlier). */
    time_t best = 0;
    for (int dst = 0; dst <= 1; ++dst) {
        struct tm t = { .tm_year = y - 1900, .tm_mon = mon - 1, .tm_mday = mday, .tm_hour = p->hour,
                        .tm_min = p->min, .tm_isdst = dst };
        time_t x = mktime(&t);
        if (x == (time_t)-1 || wall_cmp(x, y, mon, mday, p->hour, p->min) != 0) continue;
        if (!best || x < best) best = x;
    }
    if (best) return best;
    /* Neither: the clocks skip hh:mm that day. The first minute past it
     * (offsets are whole minutes; the gaps are at most two hours). */
    struct tm t = { .tm_year = y - 1900, .tm_mon = mon - 1, .tm_mday = mday, .tm_hour = p->hour,
                    .tm_min = p->min, .tm_isdst = -1 };
    time_t x = mktime(&t);
    if (x == (time_t)-1) return 0;
    x -= x % 60;
    for (time_t s = x - 3 * 3600; s <= x + 3 * 3600; s += 60)
        if (wall_cmp(s, y, mon, mday, p->hour, p->min) >= 0) return s;
    return 0;
}

/* The local date `days` after that of `t`. */
static void date_of(time_t t, int days, int *y, int *mon, int *mday)
{
    struct tm b;
    localtime_r(&t, &b);
    struct tm d = { .tm_year = b.tm_year, .tm_mon = b.tm_mon, .tm_mday = b.tm_mday + days, .tm_hour = 12,
                    .tm_isdst = -1 };
    mktime(&d);
    *y = d.tm_year + 1900;
    *mon = d.tm_mon + 1;
    *mday = d.tm_mday;
}

time_t ar_next(const ar_plan_t *p, time_t t)
{
    if (!p || p->mode == AR_OFF) return 0;
    for (int i = 0; i <= 8; ++i) {
        int y, mon, mday;
        date_of(t, i, &y, &mon, &mday);
        time_t x = ar_instant(p, y, mon, mday);
        if (x > t) return x;
    }
    return 0;
}

ar_verdict_t ar_check(const ar_plan_t *p, ar_state_t *st, time_t now, time_t booted, const char *busy,
                      time_t *at)
{
    if (at) *at = 0;
    if (!p || p->mode == AR_OFF) {
        st->held = 0;
        return AR_WAIT;
    }
    if (now < CLOCK_SANE) return AR_WAIT;
    /* The latest instant not after now: today's, or yesterday's while it
     * is held (past midnight). */
    time_t T = 0;
    for (int back = 0; back <= 1 && !T; ++back) {
        int y, mon, mday;
        date_of(now, -back, &y, &mon, &mday);
        time_t x = ar_instant(p, y, mon, mday);
        if (x && x <= now && (!back || x == st->held)) T = x;
    }
    if (st->held && st->held != T) st->held = 0;    /* the plan changed under it */
    if (!T || T <= st->done) return AR_WAIT;
    if (at) *at = T;
    if (booted > T || now - booted < MIN_UPTIME) {
        st->done = T;
        st->held = 0;
        return AR_WAIT;
    }
    time_t late = now - T;
    if (st->held == T) {
        if (!busy) {
            st->done = T;
            st->held = 0;
            return AR_GO;
        }
        if (late >= AR_HOLD_MAX) {
            st->done = T;
            st->held = 0;
            return AR_GIVE_UP;
        }
        return AR_WAIT;
    }
    if (late >= AR_LATE_MAX) {
        /* Missed: vigild was not running then, or the clock jumped over
         * it. Said only when it was a little while ago (vigild started
         * again around it); an older one is simply past. */
        st->done = T;
        return late < AR_MISSED_SAID ? AR_MISSED : AR_WAIT;
    }
    if (busy) {
        st->held = T;
        return AR_HOLD;
    }
    st->done = T;
    return AR_GO;
}
