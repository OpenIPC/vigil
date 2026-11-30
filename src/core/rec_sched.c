/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rec_sched.c — the recording schedule (see rec_sched.h). */
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>

#include "cam_events.h"
#include "channel.h"
#include "rec_sched.h"

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static rec_week_t      g_weeks[CHANNEL_MAX];
static time_t          g_alarm_until[CHANNEL_MAX];
/* Until when a detection's post goes on. */
static time_t          g_ev_until[CHANNEL_MAX];
static unsigned        g_post = 10;
static int             g_sub = -1;
static atomic_uint     g_gen[CHANNEL_MAX];

unsigned rec_sched_gen(int idx) { return idx >= 0 && idx < CHANNEL_MAX ? atomic_load(&g_gen[idx]) : 0; }

void rec_sched_set(const rec_week_t *weeks, int n)
{
    pthread_mutex_lock(&g_lock);
    memset(g_weeks, 0, sizeof g_weeks);
    for (int i = 0; i < n && i < CHANNEL_MAX; ++i) g_weeks[i] = weeks[i];
    pthread_mutex_unlock(&g_lock);
    for (int i = 0; i < CHANNEL_MAX; ++i) atomic_fetch_add(&g_gen[i], 1);
}

char rec_week_at(const rec_week_t *w, const struct tm *tm)
{
    if (!w->set) return REC_SCHED_CONT;
    int day = (tm->tm_wday + 6) % 7;                    /* Monday first */
    int slot = tm->tm_hour * 2 + (tm->tm_min >= 30);
    char c = w->day[day][slot];
    return c == REC_SCHED_OFF || c == REC_SCHED_MOTION ? c : REC_SCHED_CONT;
}

char rec_sched_mode(int idx, time_t now)
{
    if (idx < 0 || idx >= CHANNEL_MAX) return REC_SCHED_CONT;
    struct tm tm;
    localtime_r(&now, &tm);
    pthread_mutex_lock(&g_lock);
    char c = rec_week_at(&g_weeks[idx], &tm);
    pthread_mutex_unlock(&g_lock);
    return c;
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

/* The camera events' edges: a detection's end starts its post. Quick,
 * as cam_events.h asks. */
static void on_cam_event(void *user, const cam_event_t *ev)
{
    (void)user;
    if (!(ev->type & CH_EV_DETECTIONS)) return;
    rec_sched_event(ev->channel, cam_events_held(ev->channel, ev->time) & CH_EV_DETECTIONS, ev->time);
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

void rec_sched_event(int idx, unsigned held, time_t t)
{
    if (idx < 0 || idx >= CHANNEL_MAX) return;
    pthread_mutex_lock(&g_lock);
    if (!held) {
        time_t until = t + (time_t)g_post;
        if (until > g_ev_until[idx]) g_ev_until[idx] = until;
    }
    pthread_mutex_unlock(&g_lock);
    atomic_fetch_add(&g_gen[idx], 1);
}

int rec_sched_event_on(int idx, time_t now)
{
    if (idx < 0 || idx >= CHANNEL_MAX) return 0;
    if (cam_events_held(idx, now) & CH_EV_DETECTIONS) return 1;
    pthread_mutex_lock(&g_lock);
    int on = now < g_ev_until[idx];
    pthread_mutex_unlock(&g_lock);
    return on;
}
