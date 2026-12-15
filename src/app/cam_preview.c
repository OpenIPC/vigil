/* SPDX-License-Identifier: GPL-3.0-or-later */
/* cam_preview.c — Channels -> Preview: a found device's snapshots
 * (cam_preview.h).
 *
 * A session per preview: the worker owns it and frees it when it ends;
 * stop only tells it to (the snapshot calls give up on the flag) and
 * forgets it, so the UI never waits for a camera.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include "cam_preview.h"
#include "disc_proto.h"
#include "discovery.h"
#include "hik_proto.h"
#include "log.h"
#include "snap_cam.h"
#include "vg_thread.h"

enum { WAY_NETIP, WAY_ONVIF, WAY_DAHUA, WAY_HIK, WAYS };
static const char *const k_way[WAYS] = { "NETIP snapshot", "ONVIF snapshot", "Dahua snapshot",
                                         "Hikvision snapshot" };

typedef struct {
    volatile int  stop;
    disc_device_t d;
    char          user[CAM_USER_MAX], pass[CAM_PASS_MAX];
    int           max_w, max_h;
    /* under g_mu */
    int           state;
    char          how[40], msg[96];
    unsigned      frames, gen;
    uint32_t     *px;
    int           w, h;
    unsigned char *jpg;                 /* the newest picture as the device sent it (the web's) */
    size_t        jlen;
} pv_t;

/* The screen's decoder (jpeg_dec.c, LVGL's), set by its front end: a
 * build without a screen previews for the web only, the JPEG as it came. */
static int (*g_dec)(const unsigned char *, size_t, int, int, uint32_t **, int *, int *);
void cam_preview_set_decoder(int (*dec)(const unsigned char *, size_t, int, int, uint32_t **, int *, int *)) { g_dec = dec; }

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pv_t           *g_cur;
static unsigned        g_seq;           /* +1 a start */
/* A preview that gave up (a refused password, no picture): its state and
 * why, kept until the next start or stop, so a reader that comes after
 * the worker ended still learns why. */
static ui_preview_t    g_last;

static long long mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

static void say(pv_t *s, int state, const char *how, const char *msg)
{
    pthread_mutex_lock(&g_mu);
    if (state >= 0) s->state = state;
    if (how) snprintf(s->how, sizeof s->how, "%s", how);
    snprintf(s->msg, sizeof s->msg, "%s", msg);
    pthread_mutex_unlock(&g_mu);
}

/* One JPEG the way `way` goes. `uri`: ONVIF's snapshot address, found the
 * first time and kept. */
static snap_rc_t fetch(pv_t *s, int way, char *uri, size_t ucap, snap_jpeg_t *j, char *err, size_t cap)
{
    const disc_device_t *d = &s->d;
    char url[512];
    cam_addr_t a;
    if (way == WAY_NETIP) {
        if (disc_addr(d, DISC_NETIP, s->user, s->pass, &a) < 0) {
            snprintf(err, cap, "the user or the password is too long");
            return SNAP_EFAIL;
        }
        snap_rc_t rc = snap_netip(&a, PREVIEW_CAMERA_MS, &s->stop, j, err, cap);
        cam_addr_wipe(&a);
        return rc;
    }
    if (way == WAY_ONVIF) {
        if (!uri[0]) {
            /* The device service discovery heard (on its host), else the
             * host's usual ones (snap_cam.h). */
            memset(&a, 0, sizeof a);
            snprintf(a.protocol, sizeof a.protocol, "rtsp");
            snprintf(a.host, sizeof a.host, "%s", d->ip);
            snprintf(a.user, sizeof a.user, "%s", s->user);
            snprintf(a.password, sizeof a.password, "%s", s->pass);
            char u[CAM_USER_MAX], pw[CAM_PASS_MAX], h[128];
            int port = 0;
            if (!strncmp(d->xaddr, "http://", 7) &&
                cam_http_split(d->xaddr, u, sizeof u, pw, sizeof pw, h, sizeof h, &port, a.onvif_path,
                               sizeof a.onvif_path) == 0 && !strcasecmp(h, d->ip))
                a.onvif_port = port;
            else
                a.onvif_path[0] = 0;
            memset(pw, 0, sizeof pw);
            snap_rc_t rc = snap_onvif_uri(&a, 0, &s->stop, uri, ucap, err, cap);
            cam_addr_wipe(&a);
            if (rc != SNAP_OK) return rc;
        }
        return snap_http_get(uri, s->user, s->pass, PREVIEW_CAMERA_MS, &s->stop, j, err, cap);
    }
    int port = d->http_port > 0 ? d->http_port : 80;
    if (way == WAY_HIK) hik_snapshot_url(d->ip, port, 0, 0, url, sizeof url);
    else snprintf(url, sizeof url, "http://%s:%d/cgi-bin/snapshot.cgi?channel=1", d->ip, port);
    return snap_http_get(url, s->user, s->pass, PREVIEW_CAMERA_MS, &s->stop, j, err, cap);
}

static void *worker(void *arg)
{
    vg_thread_name("cam-preview");
    pv_t *s = arg;
    int ways[WAYS], n = 0;
    if (s->d.protos & DISC_NETIP) ways[n++] = WAY_NETIP;
    if (s->d.protos & DISC_SADP) ways[n++] = WAY_HIK;
    if (s->d.protos & (DISC_ONVIF | DISC_DHIP)) ways[n++] = WAY_ONVIF;
    if (s->d.protos & DISC_DHIP) ways[n++] = WAY_DAHUA;
    char uri[512] = "", err[160] = "";
    int k = 0, found = 0, fails = 0;
    if (!n) say(s, UI_PREVIEW_FAILED, NULL, "no protocol to ask this device for a picture");
    while (!s->stop && k < n) {
        long long t0 = mono_ms();
        int way = ways[k];
        if (!found) {
            char m[96];
            snprintf(m, sizeof m, "asking for its %s", k_way[way]);
            say(s, -1, NULL, m);
        }
        snap_jpeg_t j = { 0 };
        err[0] = 0;
        snap_rc_t rc = fetch(s, way, uri, sizeof uri, &j, err, sizeof err);
        uint32_t *px = NULL;
        int w = 0, h = 0;
        /* Pixels for the screen (max_w: its popup), the JPEG for a browser. */
        if (rc == SNAP_OK && s->max_w && (!g_dec || g_dec((const unsigned char *)j.p, j.len, s->max_w, s->max_h, &px, &w, &h) < 0)) {
            rc = SNAP_EUNSUPPORTED;
            snprintf(err, sizeof err, "its JPEG is one the screen cannot decode");
        }
        unsigned char *jpg = NULL;
        size_t jlen = 0;
        if (rc == SNAP_OK && !s->max_w) {
            jpg = malloc(j.len ? j.len : 1);
            if (jpg) {
                memcpy(jpg, j.p, j.len);
                jlen = j.len;
            } else {
                rc = SNAP_EUNSUPPORTED;
                snprintf(err, sizeof err, "out of memory");
            }
        }
        snap_jpeg_free(&j);
        if (s->stop) {
            free(px);
            free(jpg);
            break;
        }
        if (rc == SNAP_OK) {
            pthread_mutex_lock(&g_mu);
            free(s->px);
            s->px = px;
            free(s->jpg);
            s->jpg = jpg;
            s->jlen = jlen;
            s->w = w;
            s->h = h;
            ++s->frames;
            ++s->gen;
            s->state = UI_PREVIEW_LIVE;
            snprintf(s->how, sizeof s->how, "%s", k_way[way]);
            s->msg[0] = 0;
            pthread_mutex_unlock(&g_mu);
            if (!found) vg_log("preview: %s by %s", s->d.ip, k_way[way]);
            found = 1;
            fails = 0;
        } else if (rc == SNAP_EAUTH) {
            say(s, UI_PREVIEW_FAILED, k_way[way], "the user or password was refused");
            break;
        } else if (!found) {
            ++k;                            /* the next way, if any */
            if (k == n) say(s, UI_PREVIEW_FAILED, k_way[way], err[0] ? err : "no picture");
            continue;
        } else {
            /* It worked before: the last picture stays, and why the next
             * does not come shows under it. */
            char m[96];
            snprintf(m, sizeof m, "no new picture: %.78s", err[0] ? err : "no answer");
            if (++fails >= 2) say(s, -1, NULL, m);
        }
        long long next = t0 + (rc == SNAP_OK ? PREVIEW_EVERY_MS : 2000);
        while (!s->stop && mono_ms() < next) usleep(20000);
    }
    pthread_mutex_lock(&g_mu);
    if (g_cur == s) {
        g_cur = NULL;
        memset(&g_last, 0, sizeof g_last);
        g_last.state = s->state == UI_PREVIEW_FAILED ? UI_PREVIEW_FAILED : UI_PREVIEW_OFF;
        snprintf(g_last.how, sizeof g_last.how, "%s", s->how);
        snprintf(g_last.msg, sizeof g_last.msg, "%s", s->msg);
        g_last.frames = s->frames;
        g_last.gen = s->gen;
    }
    pthread_mutex_unlock(&g_mu);
    free(s->px);
    free(s->jpg);
    memset(s->pass, 0, sizeof s->pass);
    memset(uri, 0, sizeof uri);
    free(s);
    return NULL;
}

void cam_preview_stop(void)
{
    pthread_mutex_lock(&g_mu);
    if (g_cur) g_cur->stop = 1;         /* the worker frees it */
    g_cur = NULL;
    memset(&g_last, 0, sizeof g_last);
    pthread_mutex_unlock(&g_mu);
}

unsigned cam_preview_seq(void)
{
    pthread_mutex_lock(&g_mu);
    unsigned v = g_cur ? g_seq : 0;
    pthread_mutex_unlock(&g_mu);
    return v;
}

void cam_preview_stop_seq(unsigned seq)
{
    pthread_mutex_lock(&g_mu);
    if (g_cur && g_seq == seq) {
        g_cur->stop = 1;
        g_cur = NULL;
    }
    pthread_mutex_unlock(&g_mu);
}

int cam_preview_start(const char *key, const char *user, const char *pass, int max_w, int max_h, char *err,
                      size_t cap)
{
    cam_preview_stop();
    if (!user || !*user) user = "admin";
    if (!pass) pass = "";
    if (!disc_cred_ok(user, 1) || !disc_cred_ok(pass, 0)) {
        snprintf(err, cap, "the user or the password is too long");
        return -1;
    }
    /* Refused passwords are counted by discovery (disc_auth_wait): the
     * preview takes no more guesses than Add would. */
    if (disc_auth_wait() > 0) {
        snprintf(err, cap, "Too many refused passwords: try again in %d s", disc_auth_wait());
        return -1;
    }
    if (max_w || max_h ? max_w < 16 || max_h < 16 : 0) {
        snprintf(err, cap, "no room for a picture");
        return -1;
    }
    disc_device_t *all = malloc(DISC_MAX * sizeof *all);
    pv_t *s = calloc(1, sizeof *s);
    int n = all ? disc_devices(all, DISC_MAX) : 0, i = -1;
    for (int k = 0; k < n && i < 0; ++k)
        if (!strcmp(all[k].mac[0] ? all[k].mac : all[k].ip, key)) i = k;
    if (!s || i < 0) {
        snprintf(err, cap, "%s", s ? "the device is no longer in the list" : "out of memory");
        free(all);
        free(s);
        return -1;
    }
    s->d = all[i];
    free(all);
    snprintf(s->user, sizeof s->user, "%s", user);
    snprintf(s->pass, sizeof s->pass, "%s", pass);
    s->max_w = max_w;
    s->max_h = max_h;
    s->state = UI_PREVIEW_WAIT;
    snprintf(s->msg, sizeof s->msg, "connecting");
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_t t;
    pthread_mutex_lock(&g_mu);
    g_cur = s;
    ++g_seq;
    memset(&g_last, 0, sizeof g_last);
    int rc = pthread_create(&t, &at, worker, s);
    if (rc != 0) g_cur = NULL;
    pthread_mutex_unlock(&g_mu);
    pthread_attr_destroy(&at);
    if (rc != 0) {
        memset(s->pass, 0, sizeof s->pass);
        free(s);
        snprintf(err, cap, "no thread: %s", strerror(rc));
        return -1;
    }
    return 0;
}

int cam_preview_get(ui_preview_t *st, unsigned have, uint32_t *px, size_t cap)
{
    memset(st, 0, sizeof *st);
    int copied = 0;
    pthread_mutex_lock(&g_mu);
    pv_t *s = g_cur;
    if (!s) *st = g_last;
    if (s) {
        st->state = s->state;
        snprintf(st->how, sizeof st->how, "%s", s->how);
        snprintf(st->msg, sizeof st->msg, "%s", s->msg);
        st->frames = s->frames;
        st->gen = s->gen;
        st->w = s->w;
        st->h = s->h;
        if (s->px && s->gen != have && px && (size_t)s->w * (size_t)s->h <= cap) {
            memcpy(px, s->px, (size_t)s->w * (size_t)s->h * sizeof *px);
            copied = 1;
        }
    }
    pthread_mutex_unlock(&g_mu);
    return copied;
}

int cam_preview_jpeg(unsigned char **out, size_t *len, unsigned *gen)
{
    *out = NULL;
    *len = 0;
    int rc = -1;
    pthread_mutex_lock(&g_mu);
    pv_t *s = g_cur;
    if (s && s->jpg && s->jlen) {
        *out = malloc(s->jlen);
        if (*out) {
            memcpy(*out, s->jpg, s->jlen);
            *len = s->jlen;
            if (gen) *gen = s->gen;
            rc = 0;
        }
    }
    pthread_mutex_unlock(&g_mu);
    return rc;
}
