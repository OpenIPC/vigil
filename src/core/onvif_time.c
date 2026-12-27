/* SPDX-License-Identifier: GPL-3.0-or-later */
/* onvif_time.c — see onvif_time.h. */
#define _DEFAULT_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "channel.h"
#include "clock_sync.h"
#include "disc_ops.h"
#include "log.h"
#include "onvif_events.h"
#include "onvif_time.h"
#include "vg_thread.h"

#define CHECK_S 5                   /* how often the turns are looked at */

typedef struct {
    char         host[128], user[CAM_USER_MAX], pass[CAM_PASS_MAX], url[160];
    clock_sync_t sync;
    long long    retry;             /* clock_sync_mono() of the next try after no answer; 0 none */
    int          wait;              /* s until that, twice as long each time */
    int          told;              /* 1 done said, 2 a failure said */
} cam_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cond = PTHREAD_COND_INITIALIZER;
static cam_t          *g_cam[CHANNEL_MAX];
static unsigned        g_gen[CHANNEL_MAX];     /* another camera there: another number */
static char            g_online[CHANNEL_MAX];  /* its stream connected at least once */
static int             g_up;
static pthread_t       g_thread;
static volatile int    g_quit;

static void cam_free(cam_t *c)
{
    if (!c) return;
    volatile char *p = (volatile char *)c;
    for (size_t i = 0; i < sizeof *c; ++i) p[i] = 0;
    free(c);
}

/* The recorder's own zone, a POSIX TZ string. */
static void own_tz(char *tz, size_t cap)
{
    tz[0] = 0;
    FILE *f = fopen("/etc/TZ", "r");
    if (f) {
        if (fgets(tz, (int)cap, f)) tz[strcspn(tz, "\r\n")] = 0;
        fclose(f);
    }
    const char *e = getenv("TZ");
    if (!tz[0] && e && e[0] != ':') snprintf(tz, cap, "%s", e);
}

/* 1 set, 0 right already, else -1 with `err` (*again: worth asking soon). */
static int sync_one(const cam_t *c, int *again, char *err, size_t cap)
{
    char at[ONVIF_EV_ADDRS][192], tz[64], mine[64];
    int n = onvif_ev_addresses(c->host, c->url, at);
    long local;
    disc_onvif_t dev;
    disc_rc_t rc = DISC_EUNREACHABLE;
    *again = 0;
    snprintf(err, cap, "no address to try");
    for (int i = 0; i < n && !g_quit; ++i) {
        if (disc_onvif_init(&dev, at[i], c->url[0] ? NULL : c->host, c->user, c->pass) < 0) continue;
        dev.stop = &g_quit;
        rc = disc_onvif_time(&dev, &local, tz, sizeof tz, err, cap);
        if (rc == DISC_OK || rc == DISC_EAUTH) break;
    }
    if (rc != DISC_OK) {
        *again = rc == DISC_ETIMEOUT || rc == DISC_EUNREACHABLE;
        return -1;
    }
    time_t now = time(NULL);
    struct tm l;
    localtime_r(&now, &l);
    int dst = l.tm_isdst > 0;
    long here = (long)(timegm(&l) - now);
    /* Its zone is changed only when its local time says it is another. */
    int zone_ok = local == 0x7fffffff || labs(local - here) <= 1;
    if (zone_ok && labs(dev.clock_offset) <= 1) return 0;
    own_tz(mine, sizeof mine);
    const char *send = zone_ok || !mine[0] ? tz : mine;
    rc = disc_onvif_set_time(&dev, time(NULL), send, dst, err, cap);
    /* A camera that does not take the recorder's zone keeps its own. */
    if (rc != DISC_OK && rc != DISC_EAUTH && send == mine && !g_quit)
        rc = disc_onvif_set_time(&dev, time(NULL), tz, dst, err, cap);
    *again = rc == DISC_ETIMEOUT || rc == DISC_EUNREACHABLE;
    return rc == DISC_OK ? 1 : -1;
}

/* A camera whose turn it is, or -1. */
static int next_due(void)
{
    for (int i = 0; i < CHANNEL_MAX; ++i) {
        cam_t *c = g_cam[i];
        if (!c || !g_online[i]) continue;
        if (c->retry ? clock_sync_mono() >= c->retry : clock_sync_due(&c->sync, 1)) return i;
    }
    return -1;
}

static void *worker(void *arg)
{
    (void)arg;
    vg_thread_name("onvif-time");
    pthread_mutex_lock(&g_lock);
    while (!g_quit) {
        int any = 0, ch = next_due();
        if (ch < 0) {
            for (int i = 0; i < CHANNEL_MAX; ++i) any |= g_cam[i] != NULL;
            if (any) {
                struct timespec t;
                clock_gettime(CLOCK_REALTIME, &t);
                t.tv_sec += CHECK_S;
                pthread_cond_timedwait(&g_cond, &g_lock, &t);
            } else {
                pthread_cond_wait(&g_cond, &g_lock);
            }
            continue;
        }
        cam_t *live = g_cam[ch], c = *live;
        unsigned gen = g_gen[ch];
        clock_sync_tried(&live->sync);
        live->retry = 0;
        pthread_mutex_unlock(&g_lock);
        char err[160];
        int again, rc = sync_one(&c, &again, err, sizeof err);
        pthread_mutex_lock(&g_lock);
        /* The channel may have another camera by now: not its outcome. */
        if (g_gen[ch] == gen && !g_quit) {
            /* A camera that starts may stream before its ONVIF answers. */
            if (rc < 0 && again) {
                live->wait = !live->wait ? ONVIF_TIME_RETRY_MIN_S
                           : live->wait * 2 > ONVIF_TIME_RETRY_S ? ONVIF_TIME_RETRY_S : live->wait * 2;
                live->retry = clock_sync_mono() + live->wait;
            } else {
                live->wait = 0;
            }
            if (rc > 0 && live->told != 1) {
                vg_log("CAM%d %s: its clock set to the recorder's", ch + 1, c.host);
                live->told = 1;
            } else if (rc < 0 && live->told != 2) {
                vg_log("CAM%d %s: its clock could not be set (%s)", ch + 1, c.host, err);
                live->told = 2;
            }
        }
        volatile char *p = (volatile char *)&c;
        for (size_t i = 0; i < sizeof c; ++i) p[i] = 0;
    }
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

void onvif_time_set(int ch, const cam_addr_t *cam, const char *onvif_url)
{
    if (ch < 0 || ch >= CHANNEL_MAX) return;
    cam_t *c = NULL;
    if (cam && (c = calloc(1, sizeof *c)) != NULL) {
        if (cam_addr_login(cam, "admin", c->host, sizeof c->host, c->user, sizeof c->user, c->pass,
                           sizeof c->pass) < 0) {
            cam_free(c);
            c = NULL;
        } else {
            snprintf(c->url, sizeof c->url, "%s", onvif_url ? onvif_url : "");
        }
    }
    pthread_mutex_lock(&g_lock);
    cam_t *was = g_cam[ch];
    if (was && c && !strcmp(was->host, c->host) && !strcmp(was->user, c->user) && !strcmp(was->pass, c->pass) &&
        !strcmp(was->url, c->url)) {
        pthread_mutex_unlock(&g_lock);
        cam_free(c);
        return;
    }
    g_cam[ch] = c;
    ++g_gen[ch];
    if (c && !g_up) {
        g_quit = 0;
        g_up = pthread_create(&g_thread, NULL, worker, NULL) == 0;
        if (!g_up) vg_log("no thread for the ONVIF cameras' clocks");
    }
    pthread_cond_signal(&g_cond);
    pthread_mutex_unlock(&g_lock);
    cam_free(was);
}

void onvif_time_online(int ch)
{
    if (ch < 0 || ch >= CHANNEL_MAX) return;
    pthread_mutex_lock(&g_lock);
    g_online[ch] = 1;               /* kept: the switch may come later */
    if (g_cam[ch]) {
        clock_sync_connected(&g_cam[ch]->sync);
        if (!g_cam[ch]->sync.set) g_cam[ch]->retry = 0;
        pthread_cond_signal(&g_cond);
    }
    pthread_mutex_unlock(&g_lock);
}

void onvif_time_gone(int ch)
{
    if (ch < 0 || ch >= CHANNEL_MAX) return;
    onvif_time_set(ch, NULL, NULL);
    pthread_mutex_lock(&g_lock);
    g_online[ch] = 0;
    pthread_mutex_unlock(&g_lock);
}

void onvif_time_stop(void)
{
    for (int i = 0; i < CHANNEL_MAX; ++i) onvif_time_gone(i);
    pthread_mutex_lock(&g_lock);
    int up = g_up;
    g_up = 0;
    g_quit = 1;
    pthread_cond_signal(&g_cond);
    pthread_mutex_unlock(&g_lock);
    if (up) pthread_join(g_thread, NULL);
}
