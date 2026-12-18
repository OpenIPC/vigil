/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rec_sched.c — the recording and snapshot schedule (see rec_sched.h). */
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>

#include "cam_events.h"
#include "channel.h"
#include "rec_sched.h"

/* The camera events each event row records on. */
#define EV_MOTION_BITS CH_EV_MOTION
#define EV_AI_BITS     (CH_EV_HUMAN | CH_EV_FACE | CH_EV_VEHICLE | CH_EV_LINE | CH_EV_INTRUSION | CH_EV_ANIMAL | CH_EV_LOITER)
#define EV_ALARM_BITS  (CH_EV_ALARM_IN | CH_EV_OTHER)
#define EV_ALL_BITS    (EV_MOTION_BITS | EV_AI_BITS | EV_ALARM_BITS)

static const struct { unsigned kind, bits; } k_kinds[] = {
    { SCHED_EV_MOTION, EV_MOTION_BITS }, { SCHED_EV_AI, EV_AI_BITS }, { SCHED_EV_ALARM, EV_ALARM_BITS },
};
#define N_KINDS (int)(sizeof k_kinds / sizeof k_kinds[0])

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static rec_week_t      g_weeks[REC_SCHED_WEEKS][CHANNEL_MAX];
static rec_mode_t      g_modes[CHANNEL_MAX] = { [0 ... CHANNEL_MAX - 1] = { REC_MODE_AUTO, REC_MODE_STOP, 1 } };
static time_t          g_alarm_until[CHANNEL_MAX];
/* Until when each kind's post goes on (k_kinds' order). */
static time_t          g_ev_until[CHANNEL_MAX][N_KINDS];
static unsigned        g_post = 10;
static int             g_sub = -1;
static atomic_uint     g_gen[CHANNEL_MAX];

static void bump_all(void)
{
    for (int i = 0; i < CHANNEL_MAX; ++i) atomic_fetch_add(&g_gen[i], 1);
}

unsigned rec_sched_gen(int idx) { return idx >= 0 && idx < CHANNEL_MAX ? atomic_load(&g_gen[idx]) : 0; }

void rec_sched_set(int which, const rec_week_t *weeks, int n)
{
    if (which < 0 || which >= REC_SCHED_WEEKS) return;
    pthread_mutex_lock(&g_lock);
    memset(g_weeks[which], 0, sizeof g_weeks[which]);
    for (int i = 0; i < n && i < CHANNEL_MAX; ++i) g_weeks[which][i] = weeks[i];
    pthread_mutex_unlock(&g_lock);
    bump_all();
}

void rec_sched_set_modes(const rec_mode_t *modes, int n)
{
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < CHANNEL_MAX; ++i)
        g_modes[i] = i < n ? modes[i] : (rec_mode_t){ REC_MODE_AUTO, REC_MODE_STOP, 1 };
    pthread_mutex_unlock(&g_lock);
    bump_all();
}

rec_mode_t rec_sched_modes(int idx)
{
    rec_mode_t m = { REC_MODE_AUTO, REC_MODE_STOP, 1 };
    if (idx < 0 || idx >= CHANNEL_MAX) return m;
    pthread_mutex_lock(&g_lock);
    m = g_modes[idx];
    pthread_mutex_unlock(&g_lock);
    return m;
}

unsigned rec_week_at(const rec_week_t *w, int which, const struct tm *tm)
{
    if (!w->set) return which == REC_SCHED_RECORD ? SCHED_EV_CONT : 0;
    int day = (tm->tm_wday + 6) % 7;                    /* Monday first */
    int slot = tm->tm_hour * 2 + (tm->tm_min >= 30);
    if (day < 0 || day > 6 || slot < 0 || slot >= REC_SCHED_SLOTS) return 0;
    return w->slot[day][slot];
}

unsigned rec_sched_slot(int which, int idx, time_t now)
{
    if (which < 0 || which >= REC_SCHED_WEEKS) return 0;
    if (idx < 0 || idx >= CHANNEL_MAX) return which == REC_SCHED_RECORD ? SCHED_EV_CONT : 0;
    struct tm tm;
    localtime_r(&now, &tm);
    pthread_mutex_lock(&g_lock);
    unsigned b = rec_week_at(&g_weeks[which][idx], which, &tm);
    pthread_mutex_unlock(&g_lock);
    return b;
}

void rec_sched_alarm(int idx, time_t until)
{
    if (idx < 0 || idx >= CHANNEL_MAX) return;
    pthread_mutex_lock(&g_lock);
    int later = until > g_alarm_until[idx];
    if (later) g_alarm_until[idx] = until;
    pthread_mutex_unlock(&g_lock);
    if (later) atomic_fetch_add(&g_gen[idx], 1);
}

int rec_sched_alarm_on(int idx, time_t now)
{
    if (idx < 0 || idx >= CHANNEL_MAX) return 0;
    pthread_mutex_lock(&g_lock);
    int on = now < g_alarm_until[idx];
    pthread_mutex_unlock(&g_lock);
    return on;
}

unsigned rec_sched_kind(unsigned types)
{
    unsigned k = 0;
    for (int i = 0; i < N_KINDS; ++i)
        if (types & k_kinds[i].bits) k |= k_kinds[i].kind;
    return k;
}

/* The camera events' edges: an event's end starts its post. Quick, as
 * cam_events.h asks. */
static void on_cam_event(void *user, const cam_event_t *ev)
{
    (void)user;
    if (!(ev->type & EV_ALL_BITS)) return;
    rec_sched_event(ev->channel, ev->type, cam_events_held(ev->channel, ev->time), ev->time);
}

void rec_sched_set_post(unsigned post_s)
{
    pthread_mutex_lock(&g_lock);
    g_post = post_s;
    int sub = g_sub < 0;
    if (sub) g_sub = -2;                    /* subscribing */
    pthread_mutex_unlock(&g_lock);
    if (!sub) return;
    int id = cam_events_subscribe(on_cam_event, NULL);
    pthread_mutex_lock(&g_lock);
    g_sub = id;
    pthread_mutex_unlock(&g_lock);
}

void rec_sched_event(int idx, unsigned types, unsigned held, time_t t)
{
    if (idx < 0 || idx >= CHANNEL_MAX) return;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < N_KINDS; ++i) {
        if (!(types & k_kinds[i].bits) || (held & k_kinds[i].bits)) continue;
        time_t until = t + (time_t)g_post;
        if (until > g_ev_until[idx][i]) g_ev_until[idx][i] = until;
    }
    pthread_mutex_unlock(&g_lock);
    atomic_fetch_add(&g_gen[idx], 1);
}

unsigned rec_sched_events(int idx, time_t now)
{
    if (idx < 0 || idx >= CHANNEL_MAX) return 0;
    unsigned on = rec_sched_kind(cam_events_held(idx, now));
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < N_KINDS; ++i)
        if (now < g_ev_until[idx][i]) on |= k_kinds[i].kind;
    if (now < g_alarm_until[idx]) on |= SCHED_EV_ALARM;
    pthread_mutex_unlock(&g_lock);
    return on;
}

int rec_sched_record(int idx, int sub, time_t now)
{
    rec_mode_t m = rec_sched_modes(idx);
    int mode = sub ? m.sub : m.main;
    if (mode == REC_MODE_STOP) return REC_STOPPED;
    if (mode == REC_MODE_MANUAL) return REC_ON;
    unsigned b = rec_sched_slot(REC_SCHED_RECORD, idx, now);
    if (b & SCHED_EV_CONT) return REC_ON;
    /* An alarm rule's Record records whatever the week says: the rule is
     * where it was asked for, and a week with no Alarm hours (continuous
     * by default, or Motion and AI only) would make it do nothing. */
    if (rec_sched_alarm_on(idx, now)) return REC_ON;
    if (!(b & SCHED_EV_EVENTS)) return REC_OFF;
    return rec_sched_events(idx, now) & b ? REC_ON : REC_WAIT;
}

int rec_sched_by_event(int idx, int sub, time_t now)
{
    rec_mode_t m = rec_sched_modes(idx);
    if ((sub ? m.sub : m.main) != REC_MODE_AUTO) return 0;
    unsigned b = rec_sched_slot(REC_SCHED_RECORD, idx, now);
    /* an alarm rule's recording in a half hour drawn for nothing is an
     * event's too (rec_sched_record), not one of all the time */
    return !(b & SCHED_EV_CONT) && ((b & SCHED_EV_EVENTS) != 0 || rec_sched_alarm_on(idx, now));
}

unsigned rec_sched_snap(int idx, time_t now)
{
    if (!rec_sched_modes(idx).snap) return 0;
    return rec_sched_slot(REC_SCHED_SNAP, idx, now);
}
