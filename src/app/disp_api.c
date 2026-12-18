/* SPDX-License-Identifier: GPL-3.0-or-later */
/* disp_api.c — the output for the API's /api/v1/system/display
 * (api.h's api_display_ops_t, docs/api.md): the mode in use, what
 * "auto" stands for, and a new mode tried before it is saved, as the
 * screen's Display > Output does it.
 *
 * The display HAL is the main thread's: an API thread leaves its call
 * here and waits; disp_api_poll, from the main loop's tick, makes it and
 * answers. A mode being tried goes back by itself when its time is up,
 * on that same tick, so a browser that closes or loses the network
 * cannot leave a mode the monitor may not show in force; only Keep saves
 * it (the API writes display.output). */
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "api.h"
#include "config.h"
#include "disp_api.h"
#include "frontend.h"
#include "hal.h"
#include "hal_display.h"
#include "log.h"

enum { R_NONE, R_INFO, R_TRY, R_KEEP, R_UNDO };

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_done = PTHREAD_COND_INITIALIZER;
static struct {
    int           req, busy;            /* the call left for the main thread; one at a time */
    unsigned long seq, answered;
    /* in */
    char out[24];
    int  secs;
    /* back */
    int  rc, status;
    char err[160];
    api_display_t info;
} g_q;

/* The try under way: the main thread's alone. */
static struct {
    int       on;
    vg_mode_t old, now;
    char      out[24], old_key[24];
    time_t    until;
} g_try;

static time_t mono(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec;
}

static void key_of(const vg_mode_t *m, char *out, size_t cap)
{
    if (m->w) snprintf(out, cap, "%ux%u@%u", m->w, m->h, m->hz);
    else if (cap) out[0] = 0;
}

/* "auto": the monitor's own, else the board's default (main.c's apply_output). */
static int auto_mode(vg_mode_t *m)
{
    if (hal_display_preferred(m) == 0) return 1;
    *m = (vg_mode_t){ SCREEN_W, SCREEN_H, 60 };
    return 0;
}

static void back(const char *why)
{
    char k[24];
    key_of(&g_try.old, k, sizeof k);
    g_try.on = 0;
    if (hal_display_set_mode(&g_try.old) < 0) vg_log("display: could not go back to %s (%s)", k, why);
    else vg_log("display: back to %s (%s)", k, why);
}

static void do_info(api_display_t *d)
{
    memset(d, 0, sizeof *d);
    vg_mode_t cur = { 0, 0, 0 }, am;
    hal_display_mode(&cur);
    key_of(&cur, d->in_use, sizeof d->in_use);
    d->monitor = auto_mode(&am);
    key_of(&am, d->auto_mode, sizeof d->auto_mode);
    if (g_try.on) {
        snprintf(d->trying, sizeof d->trying, "%s", g_try.out);
        snprintf(d->old, sizeof d->old, "%s", g_try.old_key);
        long left = (long)(g_try.until - mono());
        d->left_s = left > 0 ? (int)left : 0;
    }
}

static int do_try(const char *out, int secs, int *status, char *err, size_t cap)
{
    *status = 400;
    vg_mode_t any[2];
    if (hal_display_modes(any, 2) < 2) {
        snprintf(err, cap, "this board's output has no resolution to choose");
        return -1;
    }
    if (g_try.on) {
        *status = 409;
        snprintf(err, cap, "%s is being tried: keep it or go back first", g_try.out);
        return -1;
    }
    vg_mode_t m, cur = { 0, 0, 0 };
    if (config_output_mode(out, &m.w, &m.h, &m.hz) < 0) {
        snprintf(err, cap, "\"auto\" or one of platform.display_modes");
        return -1;
    }
    if (!m.w) auto_mode(&m);
    hal_display_mode(&cur);
    if (cur.w == m.w && cur.h == m.h && cur.hz == m.hz) return 1;      /* nothing to look at */
    int rc = hal_display_set_mode(&m);
    if (rc < 0) {
        snprintf(err, cap, "the output did not take %ux%u@%u", m.w, m.h, m.hz);
        return -1;
    }
    if (rc > 0) return 1;               /* only when the board starts again: saved, the output as it is */
    g_try.on = 1;
    g_try.old = cur;
    g_try.now = m;
    key_of(&cur, g_try.old_key, sizeof g_try.old_key);
    snprintf(g_try.out, sizeof g_try.out, "%s", out);
    g_try.until = mono() + (secs > 0 ? secs : 15);
    vg_log("display: trying %s (%ux%u@%u) for %d s", out, m.w, m.h, m.hz, secs);
    return 0;
}

void disp_api_poll(void)
{
    if (g_try.on && mono() >= g_try.until) back("not kept in time");
    pthread_mutex_lock(&g_lock);
    int req = g_q.req;
    if (req == R_NONE) {
        pthread_mutex_unlock(&g_lock);
        return;
    }
    char out[24];
    snprintf(out, sizeof out, "%s", g_q.out);
    int secs = g_q.secs;
    unsigned long seq = g_q.seq;
    pthread_mutex_unlock(&g_lock);

    int rc = 0, status = 0;
    char err[160] = "";
    if (req == R_TRY) rc = do_try(out, secs, &status, err, sizeof err);
    else if (req == R_KEEP) {
        rc = g_try.on ? 0 : -1;
        if (!rc) {
            snprintf(out, sizeof out, "%s", g_try.out);
            g_try.on = 0;
            vg_log("display: %s kept", out);
        }
    } else if (req == R_UNDO) {
        rc = g_try.on ? 0 : -1;
        if (!rc) back("asked");
    }
    api_display_t info;
    do_info(&info);

    pthread_mutex_lock(&g_lock);
    if (g_q.seq != seq) {               /* its caller gave up meanwhile: a newer call waits */
        pthread_mutex_unlock(&g_lock);
        return;
    }
    g_q.rc = rc;
    g_q.status = status;
    snprintf(g_q.err, sizeof g_q.err, "%s", err);
    snprintf(g_q.out, sizeof g_q.out, "%s", out);
    g_q.info = info;
    g_q.req = R_NONE;
    g_q.answered = seq;
    pthread_cond_broadcast(&g_done);
    pthread_mutex_unlock(&g_lock);
}

/* An API thread's call, made on the main thread: its rc, or -2 when the
 * main loop did not get to it in time (it is busy applying a new
 * configuration; the call is withdrawn if still waiting). */
static int call(int req, const char *out, int secs, char *back_out, size_t ocap, int *status, char *err, size_t ecap,
                api_display_t *info)
{
    pthread_mutex_lock(&g_lock);
    while (g_q.busy) pthread_cond_wait(&g_done, &g_lock);
    g_q.busy = 1;
    g_q.req = req;
    snprintf(g_q.out, sizeof g_q.out, "%s", out ? out : "");
    g_q.secs = secs;
    unsigned long me = ++g_q.seq;
    struct timespec dl;
    clock_gettime(CLOCK_REALTIME, &dl);
    dl.tv_sec += 10;
    int rc = -2;
    while (g_q.answered != me)
        if (pthread_cond_timedwait(&g_done, &g_lock, &dl) != 0) break;
    if (g_q.answered == me) {
        rc = g_q.rc;
        if (status) *status = g_q.status;
        if (err && ecap) snprintf(err, ecap, "%s", g_q.err);
        if (back_out && ocap) snprintf(back_out, ocap, "%s", g_q.out);
        if (info) *info = g_q.info;
    } else {
        g_q.req = R_NONE;
        if (status) *status = 503;
        if (err && ecap) snprintf(err, ecap, "the display did not answer");
    }
    g_q.busy = 0;
    pthread_cond_broadcast(&g_done);
    pthread_mutex_unlock(&g_lock);
    return rc;
}

static int op_info(api_display_t *out) { return call(R_INFO, NULL, 0, NULL, 0, NULL, NULL, 0, out) < 0 ? -1 : 0; }

static int op_try(const char *output, int secs, int *status, char *err, size_t cap)
{
    int rc = call(R_TRY, output, secs, NULL, 0, status, err, cap, NULL);
    return rc == -2 ? -1 : rc;
}

static int op_keep(char *out, size_t cap) { return call(R_KEEP, NULL, 0, out, cap, NULL, NULL, 0, NULL) == 0 ? 0 : -1; }

static int op_undo(void) { return call(R_UNDO, NULL, 0, NULL, 0, NULL, NULL, 0, NULL) == 0 ? 0 : -1; }

static const api_display_ops_t k_ops = { op_info, op_try, op_keep, op_undo };

const api_display_ops_t *disp_api_ops(void) { return &k_ops; }
