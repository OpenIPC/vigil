/* SPDX-License-Identifier: GPL-3.0-or-later */
/* cam_tools.c — Channels' Preview and Diag for the API (api.h's
 * api_cam_tools_t), as the screen has them (ui_bridge.c): a device found,
 * its picture with the credentials Add would use (cam_preview.c, the JPEG
 * as it came: the browser shows it), and a channel's link to its camera
 * probed (link_ping.c). One of each at a time, shared with the screen: a
 * start replaces what runs. */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "cJSON.h"
#include "cam_addr.h"
#include "cam_preview.h"
#include "cam_tools.h"
#include "config.h"
#include "link_ping.h"
#include "vg_thread.h"

/* The API's sessions are leased: a page polls while its window is open,
 * and one it left (a closed tab, a lost connection) ends LEASE_S after the
 * last read; one the screen started since is not the API's to end (the
 * sequence numbers). */
#define LEASE_S 15

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static unsigned g_pv_seq, g_dg_seq;     /* the API's own, 0 none */
static time_t   g_pv_at, g_dg_at;       /* their last read */
static int      g_reaper;

static time_t mono(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec;
}

static void *reaper(void *arg)
{
    vg_thread_name("cam-tools");
    (void)arg;
    for (;;) {
        sleep(2);
        pthread_mutex_lock(&g_mu);
        time_t now = mono();
        unsigned pv = g_pv_seq && now - g_pv_at > LEASE_S ? g_pv_seq : 0;
        unsigned dg = g_dg_seq && now - g_dg_at > LEASE_S ? g_dg_seq : 0;
        if (pv) g_pv_seq = 0;
        if (dg) g_dg_seq = 0;
        pthread_mutex_unlock(&g_mu);
        if (pv) cam_preview_stop_seq(pv);
        if (dg) link_ping_stop_seq(dg);
    }
    return NULL;
}

/* Under g_mu. */
static void reaper_up(void)
{
    if (g_reaper) return;
    pthread_t t;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&at, 64 * 1024);
    if (pthread_create(&t, &at, reaper, NULL) == 0) g_reaper = 1;
    pthread_attr_destroy(&at);
}

static void touch(int diag)
{
    pthread_mutex_lock(&g_mu);
    if (diag) g_dg_at = mono();
    else g_pv_at = mono();
    pthread_mutex_unlock(&g_mu);
}

static int pv_start(const char *key, const char *user, const char *pass, char *err, size_t cap)
{
    int rc = cam_preview_start(key, user, pass, 0, 0, err, cap);
    pthread_mutex_lock(&g_mu);
    g_pv_seq = rc == 0 ? cam_preview_seq() : 0;
    g_pv_at = mono();
    if (rc == 0) reaper_up();
    pthread_mutex_unlock(&g_mu);
    return rc;
}

static void pv_state(cJSON *o)
{
    touch(0);
    static const char *const st[] = { "off", "waiting", "live", "failed" };
    ui_preview_t p;
    cam_preview_get(&p, 0, NULL, 0);
    cJSON_AddStringToObject(o, "state", p.state >= 0 && p.state <= UI_PREVIEW_FAILED ? st[p.state] : "off");
    cJSON_AddStringToObject(o, "how", p.how);
    cJSON_AddStringToObject(o, "message", p.msg);
    cJSON_AddNumberToObject(o, "pictures", p.frames);
    cJSON_AddNumberToObject(o, "generation", p.gen);
}

static int pv_jpeg(unsigned char **out, size_t *len)
{
    touch(0);
    return cam_preview_jpeg(out, len, NULL);
}

/* Channel `ch`'s camera (0-based), at its address and port, as the
 * screen's Diag. */
static int dg_start(int ch, char *err, size_t cap)
{
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) {
        snprintf(err, cap, "out of memory");
        return -1;
    }
    config_get(c);
    int rc = -1;
    if (ch < 0 || ch >= c->n_cameras || !c->cameras[ch].addr.protocol[0]) snprintf(err, cap, "no camera on this channel");
    else if (!c->cameras[ch].addr.host[0] || cam_is(&c->cameras[ch].addr, "capture"))
        snprintf(err, cap, "not a network camera");
    else rc = link_ping_start(c->cameras[ch].addr.host, cam_port(&c->cameras[ch].addr), err, cap);
    memset(c, 0, sizeof *c);                    /* the cameras' passwords */
    free(c);
    pthread_mutex_lock(&g_mu);
    g_dg_seq = rc == 0 ? link_ping_seq() : 0;
    g_dg_at = mono();
    if (rc == 0) reaper_up();
    pthread_mutex_unlock(&g_mu);
    return rc;
}

static void ms_or_null(cJSON *o, const char *k, int us)
{
    if (us >= 0) cJSON_AddNumberToObject(o, k, us / 1000.0);
    else cJSON_AddNullToObject(o, k);
}

static void dg_state(cJSON *o)
{
    touch(1);
    ui_diag_t *d = malloc(sizeof *d);
    if (!d) return;
    link_ping_get(d);
    cJSON_AddBoolToObject(o, "running", d->running);
    cJSON_AddStringToObject(o, "method", d->method);
    cJSON_AddStringToObject(o, "note", d->note);
    cJSON_AddStringToObject(o, "target", d->target);
    cJSON_AddStringToObject(o, "error", d->error);
    cJSON_AddNumberToObject(o, "sent", d->sent);
    cJSON_AddNumberToObject(o, "lost", d->lost);
    cJSON_AddNumberToObject(o, "loss_percent", d->loss_permille / 10.0);
    ms_or_null(o, "min_ms", d->min_us);
    ms_or_null(o, "avg_ms", d->avg_us);
    ms_or_null(o, "max_ms", d->max_us);
    ms_or_null(o, "jitter_ms", d->jitter_us);
    cJSON *a = cJSON_AddArrayToObject(o, "rtt_ms");          /* oldest first, null: lost */
    for (int i = 0; a && i < d->n && i < UI_DIAG_HIST; ++i)
        cJSON_AddItemToArray(a, d->rtt_us[i] < 0 ? cJSON_CreateNull() : cJSON_CreateNumber(d->rtt_us[i] / 1000.0));
    cJSON_AddNumberToObject(o, "generation", d->gen);
    free(d);
}

const api_cam_tools_t cam_tools = {
    .preview_start = pv_start, .preview_state = pv_state, .preview_jpeg = pv_jpeg, .preview_stop = cam_preview_stop,
    .diag_start = dg_start, .diag_state = dg_state, .diag_stop = link_ping_stop,
};
