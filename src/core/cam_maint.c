/* SPDX-License-Identifier: GPL-3.0-or-later */
/* cam_maint.c — the cameras' information, logs, update checks and
 * reboots (cam_maint.h): each channel's camera to its backend, the log's
 * newest lines kept, the screen's worker. */
#define _DEFAULT_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cam_maint.h"
#include "detect.h"
#include "log.h"
#include "vg_thread.h"

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cv = PTHREAD_COND_INITIALIZER;
static const cm_ops_t *g_test;
static volatile int    g_quit;

void cm_set_ops_for_tests(const cm_ops_t *ops)
{
    pthread_mutex_lock(&g_mu);
    g_test = ops;
    pthread_mutex_unlock(&g_mu);
}

static void wipe(void *p, size_t n)
{
    volatile unsigned char *q = p;
    while (n--) *q++ = 0;
}

/* The camera and who to ask; NULL with `err`. */
static const cm_ops_t *start(int ch, cs_camera_t *cam, char *err, size_t cap)
{
    if (cap) err[0] = 0;
    if (cs_camera(ch, cam) < 0) {
        snprintf(err, cap, "no camera on this channel, or it is disabled");
        return NULL;
    }
    pthread_mutex_lock(&g_mu);
    const cm_ops_t *t = g_test;
    pthread_mutex_unlock(&g_mu);
    /* Only the protocol it was added with is spoken to it. */
    const cm_ops_t *o = cam_is(&cam->addr, "netip") ? &cm_netip_ops : cam_is(&cam->addr, "dahua") ? &cm_dahua_ops
                      : cam_is(&cam->addr, "hikvision") ? &cm_hik_ops : NULL;
    if (o) return t ? t : o;
    snprintf(err, cap, "not over this camera's protocol, so far");
    wipe(cam, sizeof *cam);
    return NULL;
}

static int finish(cs_camera_t *cam, int rc)
{
    wipe(cam, sizeof *cam);
    return rc < 0 ? -1 : 0;
}

int cm_info(int ch, cm_info_t *out, char *err, size_t cap)
{
    cs_camera_t cam;
    memset(out, 0, sizeof *out);
    out->run_min = -1;
    const cm_ops_t *o = start(ch, &cam, err, cap);
    return o ? finish(&cam, o->info(&cam, &g_quit, out, err, cap)) : -1;
}

/* The newest `max` lines, a ring while they come. */
typedef struct {
    cm_log_t *l;
    int       max, n, at;
} ring_t;

static int ring_add(void *u, const cm_log_t *l)
{
    ring_t *r = u;
    r->l[r->at] = *l;
    r->at = (r->at + 1) % r->max;
    if (r->n < r->max) ++r->n;
    return 1;
}

static void swap_lines(cm_log_t *a, cm_log_t *b)
{
    cm_log_t t = *a;
    *a = *b;
    *b = t;
}

static void reverse(cm_log_t *l, int from, int to)
{
    for (; from < to; ++from, --to) swap_lines(&l[from], &l[to]);
}

int cm_log(int ch, int days, cm_log_t *out, int max, int *n, char *err, size_t cap)
{
    cs_camera_t cam;
    *n = 0;
    if (max < 1) return -1;
    const cm_ops_t *o = start(ch, &cam, err, cap);
    if (!o) return -1;
    if (days < 1) days = 1;
    if (days > CM_LOG_DAYS) days = CM_LOG_DAYS;
    /* Today from midnight, and past now: the camera's clock may be ahead. */
    time_t now = time(NULL);
    struct tm a, b;
    localtime_r(&now, &a);
    a.tm_mday -= days - 1;
    a.tm_hour = a.tm_min = a.tm_sec = 0;
    a.tm_isdst = -1;
    mktime(&a);
    time_t end = now + 24 * 3600;
    localtime_r(&end, &b);
    char from[24], to[24];
    strftime(from, sizeof from, "%Y-%m-%d %H:%M:%S", &a);
    strftime(to, sizeof to, "%Y-%m-%d %H:%M:%S", &b);
    ring_t r = { out, max, 0, 0 };
    int rc = finish(&cam, o->log(&cam, &g_quit, from, to, ring_add, &r, err, cap));
    if (rc < 0) return rc;
    /* Newest first: a full ring turned to begin at its oldest, then all of it over. */
    if (r.n == max && r.at) {
        reverse(out, 0, r.at - 1);
        reverse(out, r.at, max - 1);
    } else {
        reverse(out, 0, r.n - 1);
    }
    *n = r.n;
    return 0;
}

int cm_update(int ch, cm_update_t *out, char *err, size_t cap)
{
    cs_camera_t cam;
    memset(out, 0, sizeof *out);
    const cm_ops_t *o = start(ch, &cam, err, cap);
    if (o && !o->update) snprintf(err, cap, "the camera cannot look for updates");
    return o ? finish(&cam, o->update ? o->update(&cam, &g_quit, out, err, cap) : -1) : -1;
}

int cm_reboot(int ch, char *err, size_t cap)
{
    cs_camera_t cam;
    const cm_ops_t *o = start(ch, &cam, err, cap);
    if (!o) return -1;
    int rc = finish(&cam, o->reboot(&cam, &g_quit, err, cap));
    vg_log("camera: CAM%d: reboot asked for by a user%s%s", ch + 1, rc < 0 ? ": failed: " : ": taken", rc < 0 ? err : "");
    return rc;
}

int cm_defaults(int ch, char *err, size_t cap)
{
    cs_camera_t cam;
    const cm_ops_t *o = start(ch, &cam, err, cap);
    if (!o) return -1;
    int rc = finish(&cam, o->defaults(&cam, &g_quit, err, cap));
    vg_log("camera: CAM%d: its default settings asked for by a user%s%s", ch + 1, rc < 0 ? ": failed: " : ": taken",
           rc < 0 ? err : "");
    if (rc == 0) {
        det_forget(ch);
        cs_forget(ch);
    }
    return rc;
}

/* ---- the screen's worker ------------------------------------------------------------------ */

static cm_result_t g_res;               /* g_mu: what was asked last */
static cm_log_t   *g_log;               /* g_mu: its lines */
static int         g_days, g_wait, g_worker;
/* A reboot, or the defaults, asked for and not begun: its id, 0 none.
 * Apart, so that a page opened after it does not take its place. */
static unsigned    g_rb_id;
static int         g_rb_ch, g_rb_what;
static pthread_t   g_thread;

static void *worker(void *arg)
{
    (void)arg;
    vg_thread_name("cam-maint");
    cm_result_t *r = malloc(sizeof *r);
    pthread_mutex_lock(&g_mu);
    while (r) {
        while (!g_wait && !g_rb_id && !g_quit) pthread_cond_wait(&g_cv, &g_mu);
        if (g_quit) break;
        if (g_rb_id) {
            memset(r, 0, sizeof *r);
            r->id = g_rb_id;
            r->ch = g_rb_ch;
            r->what = g_rb_what;
            g_rb_id = 0;
        } else {
            *r = g_res;
            g_wait = 0;
        }
        int days = g_days;
        pthread_mutex_unlock(&g_mu);
        cm_log_t *log = NULL;
        int rc = -1;
        if (r->what == CM_INFO) rc = cm_info(r->ch, &r->info, r->error, sizeof r->error);
        else if (r->what == CM_UPDATE) rc = cm_update(r->ch, &r->update, r->error, sizeof r->error);
        else if (r->what == CM_REBOOT) rc = cm_reboot(r->ch, r->error, sizeof r->error);
        else if (r->what == CM_DEFAULTS) rc = cm_defaults(r->ch, r->error, sizeof r->error);
        else if ((log = malloc(CM_LOG_MAX * sizeof *log)) != NULL)
            rc = cm_log(r->ch, days, log, CM_LOG_MAX, &r->n_log, r->error, sizeof r->error);
        else snprintf(r->error, sizeof r->error, "out of memory");
        r->state = rc < 0 ? CM_FAILED : CM_DONE;
        pthread_mutex_lock(&g_mu);
        if (g_res.id == r->id && g_res.state == CM_BUSY) {
            g_res = *r;
            free(g_log);
            g_log = log;
            log = NULL;
        }
        free(log);
    }
    pthread_mutex_unlock(&g_mu);
    free(r);
    return NULL;
}

unsigned cm_request(int ch, int what, int days)
{
    static unsigned id;
    pthread_mutex_lock(&g_mu);
    unsigned got = 0;
    if (!g_worker && !g_quit && pthread_create(&g_thread, NULL, worker, NULL) == 0) g_worker = 1;
    if (g_worker && !g_quit) {
        if (!++id) ++id;
        memset(&g_res, 0, sizeof g_res);
        g_res.id = got = id;
        g_res.ch = ch;
        g_res.what = what;
        g_res.state = CM_BUSY;
        g_days = days;
        int does = what == CM_REBOOT || what == CM_DEFAULTS;
        g_wait = !does;
        if (does) {
            g_rb_id = id;
            g_rb_what = what;
            g_rb_ch = ch;
        }
        free(g_log);
        g_log = NULL;
        pthread_cond_signal(&g_cv);
    }
    pthread_mutex_unlock(&g_mu);
    return got;
}

void cm_poll(cm_result_t *out)
{
    pthread_mutex_lock(&g_mu);
    *out = g_res;
    pthread_mutex_unlock(&g_mu);
}

int cm_poll_log(int from, cm_log_t *out, int max)
{
    int n = 0;
    pthread_mutex_lock(&g_mu);
    for (; g_log && from >= 0 && n < max && from + n < g_res.n_log; ++n) out[n] = g_log[from + n];
    pthread_mutex_unlock(&g_mu);
    return n;
}

void cm_forget(void)
{
    pthread_mutex_lock(&g_mu);
    g_wait = 0;                         /* a reboot asked for goes on, unseen */
    g_res.state = CM_IDLE;
    g_res.n_log = 0;
    free(g_log);
    g_log = NULL;
    pthread_mutex_unlock(&g_mu);
}

void cm_shutdown(void)
{
    pthread_mutex_lock(&g_mu);
    g_quit = 1;
    int had = g_worker;
    g_worker = 0;
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
    if (had) pthread_join(g_thread, NULL);
    pthread_mutex_lock(&g_mu);
    g_quit = 0;
    g_rb_id = 0;
    pthread_mutex_unlock(&g_mu);
    cm_forget();
}
