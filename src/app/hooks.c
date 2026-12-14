/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hooks.c — the alarms' webhooks (hooks.h). */
#include "hooks.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "channel.h"
#include "config.h"
#include "secret.h"
#include "hook_tmpl.h"
#include "log.h"
#include "mgmt.h"
#include "snapshot.h"
#include "sys.h"
#include "sys_curl.h"
#include "vg_thread.h"

#define QUEUE      32
#define PHOTO_WAIT 10               /* s a picture is waited for */
#define RETRY_S    5                /* s before the one more try */

typedef struct {
    int             used;
    char            hook[24];       /* a name, or "all" */
    alarm_hook_ev_t ev;
    int             snap;           /* the picture's request, 0 none */
    time_t          snap_until;
    int             retry;          /* this is the second try (one hook's) */
    time_t          due;            /* not before */
} item_t;

static pthread_mutex_t L = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_wake = PTHREAD_COND_INITIALIZER;
static pthread_t       g_thr;
static int             g_up, g_stop;
static item_t          g_q[QUEUE];

static int targets(const config_hook_t *h, const char *hook, int stop)
{
    return h->enabled && (!strcmp(hook, "all") || !strcmp(hook, h->name)) && (!stop || h->on_stop);
}

/* Queued (L held): 0, or -1 when full. */
static int enqueue(const char *hook, const alarm_hook_ev_t *ev, int snap, int retry, time_t due)
{
    for (int i = 0; i < QUEUE; ++i)
        if (!g_q[i].used) {
            item_t *it = &g_q[i];
            memset(it, 0, sizeof *it);
            it->used = 1;
            snprintf(it->hook, sizeof it->hook, "%s", hook);
            it->ev = *ev;
            it->snap = snap > 0 ? snap : 0;
            it->snap_until = time(NULL) + PHOTO_WAIT;
            it->retry = retry;
            it->due = due;
            pthread_cond_broadcast(&g_wake);
            return 0;
        }
    return -1;
}

void hooks_alarm(const char *hook, const alarm_hook_ev_t *ev)
{
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) return;
    config_get(c);
    int any = 0, photo = 0;
    for (int i = 0; i < c->n_hooks; ++i) {
        const config_hook_t *h = &c->hooks[i];
        if (!targets(h, hook, ev->stop)) continue;
        any = 1;
        photo |= h->snapshot && strcmp(h->method, "get");
    }
    secret_wipe(c, sizeof *c);                  /* it held the secrets */
    free(c);
    const char *src = alarm_src_name(ev->src);
    if (!any) {
        if (!ev->stop)
            vg_log("webhook %s: %s: not sent (no such hook, or it is off)", hook, src ? src : "?");
        return;
    }
    /* Asked for now, not when the worker gets to it: the picture of the
     * moment the alarm started. */
    int snap = photo && !ev->stop && ev->ch >= 0 ? snapshot_request_as(ev->ch, "hook") : 0;
    pthread_mutex_lock(&L);
    int rc = g_up ? enqueue(hook, ev, snap, 0, 0) : -1;
    pthread_mutex_unlock(&L);
    if (rc < 0) vg_log("webhook %s: %s: not sent, the queue is full", hook, src ? src : "?");
}

/* ---- the worker ------------------------------------------------------------------------------ */

static void vars_of(const alarm_hook_ev_t *ev, hook_vars_t *v, char *name, size_t ncap, char *host, size_t hcap)
{
    name[0] = 0;
    if (ev->ch >= 0) {
        channel_status_t st;
        channels_status(ev->ch, &st);
        snprintf(name, ncap, "%s", st.name);
    }
    if (gethostname(host, hcap) < 0) host[0] = 0;
    host[hcap - 1] = 0;
    *v = (hook_vars_t){ .id = ev->id, .camera = ev->ch + 1, .name = name, .event = alarm_src_name(ev->src),
                        .label = alarm_src_label(ev->src), .state = ev->stop ? "stop" : "start", .time = ev->time,
                        .detail = ev->detail, .device = host };
}

/* Its requests, each hook it names; 1 when it is still waiting for its picture. */
static int step(item_t *it, const vigil_config_t *c, time_t now)
{
    char path[320] = "";
    int got = it->snap ? snapshot_result_path(it->snap, path, sizeof path) : -1;
    if (got == 0 && now < it->snap_until) return 1;
    const char *photo = got == 1 && path[0] ? path : NULL;
    char name[64], host[64];
    hook_vars_t v;
    vars_of(&it->ev, &v, name, sizeof name, host, sizeof host);
    for (int i = 0; i < c->n_hooks; ++i) {
        const config_hook_t *h = &c->hooks[i];
        if (!targets(h, it->hook, it->ev.stop)) continue;
        char msg[200];
        int code = 0;
        int rc = hook_fire(h, &v, h->snapshot ? photo : NULL, &code, msg, sizeof msg);
        mgmt_hook_result(h->name, rc == 0, msg);
        if (rc == 0) continue;
        int again = !it->retry && (code == 0 || code >= 500);
        vg_log("webhook %s: %s %s: %s%s", h->name, v.event ? v.event : "?", v.state, msg,
               again ? "; tried again shortly" : "");
        if (again) {
            pthread_mutex_lock(&L);
            /* One hook's, without the picture (its file may be gone by then). */
            if (enqueue(h->name, &it->ev, 0, 1, now + RETRY_S) < 0)
                vg_log("webhook %s: not tried again, the queue is full", h->name);
            pthread_mutex_unlock(&L);
        }
    }
    return 0;
}

/* `arg`: its copy of the configuration, allocated before it starts. */
/* Under L: is the start of item i's alarm, for the same hooks, still
 * queued? */
static int start_queued(int i)
{
    for (int j = 0; j < QUEUE; ++j)
        if (j != i && g_q[j].used && !g_q[j].ev.stop && g_q[j].ev.id == g_q[i].ev.id &&
            g_q[j].ev.src == g_q[i].ev.src && !strcmp(g_q[j].hook, g_q[i].hook))
            return 1;
    return 0;
}

static void *worker(void *arg)
{
    vg_thread_name("hooks");
    vigil_config_t *c = arg;
    /* A stop kills a send under way (a peer that never answers), and
     * none starts after it: the stop does not wait out curl's limits. */
    sys_run_cancel_on(&g_stop);
    pthread_mutex_lock(&L);
    while (!g_stop) {
        int busy = 0;
        time_t now = time(NULL);
        for (int i = 0; i < QUEUE && !g_stop; ++i) {
            if (!g_q[i].used) continue;
            if (g_q[i].due > now) {
                busy = 1;
                continue;
            }
            /* An alarm's stop after its start, whose picture may hold it
             * back: the receiver's last word is the stop. */
            if (g_q[i].ev.stop && start_queued(i)) {
                busy = 1;
                continue;
            }
            item_t it = g_q[i];
            g_q[i].used = 0;                    /* a retry queued meanwhile may take the slot */
            pthread_mutex_unlock(&L);
            config_get(c);
            int wait = step(&it, c, time(NULL));
            memset(c->hooks, 0, sizeof c->hooks);
            pthread_mutex_lock(&L);
            if (wait) {
                /* Put back where there is room: its slot, or another. */
                int k = g_q[i].used ? -1 : i;
                for (int j = 0; j < QUEUE && k < 0; ++j)
                    if (!g_q[j].used) k = j;
                if (k >= 0) g_q[k] = it;
                busy = 1;
            }
        }
        if (g_stop) break;
        /* A retry queued during the pass (into a slot passed already) counts too. */
        for (int i = 0; i < QUEUE; ++i) busy |= g_q[i].used;
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        /* At most a second: the stop flag looked at as often, whatever
         * was missed. */
        ts.tv_sec += 1;
        pthread_cond_timedwait(&g_wake, &L, &ts);
    }
    pthread_mutex_unlock(&L);
    secret_wipe(c, sizeof *c);           /* its copy held every password and token */
    free(c);
    return NULL;
}

int hooks_start(void)
{
    pthread_mutex_lock(&L);
    if (g_up) {
        pthread_mutex_unlock(&L);
        return 0;
    }
    g_stop = 0;
    memset(g_q, 0, sizeof g_q);
    pthread_mutex_unlock(&L);
    /* What it needs before it runs: a failure is said here, not lost in it. */
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) return -1;
    if (pthread_create(&g_thr, NULL, worker, c) != 0) {
        free(c);
        return -1;
    }
    pthread_mutex_lock(&L);
    g_up = 1;
    pthread_mutex_unlock(&L);
    return 0;
}

void hooks_stop(void)
{
    pthread_mutex_lock(&L);
    if (!g_up) {
        pthread_mutex_unlock(&L);
        return;
    }
    __atomic_store_n(&g_stop, 1, __ATOMIC_RELAXED);
    g_up = 0;
    pthread_cond_broadcast(&g_wake);
    pthread_mutex_unlock(&L);
    pthread_join(g_thr, NULL);
    pthread_mutex_lock(&L);
    memset(g_q, 0, sizeof g_q);
    pthread_mutex_unlock(&L);
}
