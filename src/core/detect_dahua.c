/* SPDX-License-Identifier: GPL-3.0-or-later */
/* detect_dahua.c — what a Dahua camera detects (detect.h): motion's
 * switch, its sensitivity and its area over its own protocol (the
 * MotionDetect table). Lines and fields come over ONVIF where a camera
 * offers them there: most offer none, and asking takes a second or more,
 * so one that did not is not asked again. */
#define _DEFAULT_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cJSON.h"
#include "channel.h"
#include "dahua_ctl.h"
#include "detect.h"

static cJSON *item(const cJSON *o, const char *k) { return cJSON_GetObjectItemCaseSensitive(o, k); }

static cJSON *of_ch(const cJSON *t, int ch)
{
    return cJSON_IsArray(t) ? cJSON_GetArrayItem(t, ch) : cJSON_IsObject(t) && ch == 0 ? (cJSON *)t : NULL;
}

/* The sensitivity's window: the first that covers anything, else the first. */
static cJSON *window_of(const cJSON *m)
{
    cJSON *l = item(m, "MotionDetectWindow"), *e;
    const cJSON *r;
    cJSON_ArrayForEach(e, l)
        cJSON_ArrayForEach(r, item(e, "Region"))
            if (cJSON_IsNumber(r) && r->valuedouble != 0) return e;
    return cJSON_GetArrayItem(l, 0);
}

/* The table's grid: 18 rows, each a mask of 22 columns, bit 0 the
 * rightmost (as a camera's ONVIF read back what was written here); ours
 * has the leftmost there. */
#define ROWS 18
#define COLS 22
static uint32_t turned(uint32_t v)
{
    uint32_t o = 0;
    for (int i = 0; i < COLS; ++i)
        if (v & 1u << i) o |= 1u << (COLS - 1 - i);
    return o;
}
static uint32_t row_of(const cJSON *w, int r)
{
    const cJSON *v = cJSON_GetArrayItem(item(w, "Region"), r);
    return cJSON_IsNumber(v) && v->valuedouble >= 0 && v->valuedouble < 4294967296.0
               ? turned((uint32_t)v->valuedouble) : 0;
}

int det_dahua_parse(const cJSON *m, det_caps_t *caps, det_set_t *s)
{
    const cJSON *on = item(m, "Enable"), *v = item(window_of(m), "Sensitive");
    if (!cJSON_IsBool(on)) return -1;
    caps->supported |= CH_EV_MOTION;
    caps->switchable |= CH_EV_MOTION;
    s->enabled = (s->enabled & ~(unsigned)CH_EV_MOTION) | (cJSON_IsTrue(on) ? (unsigned)CH_EV_MOTION : 0u);
    if (cJSON_IsNumber(v) && v->valueint >= 0 && v->valueint <= 100) {
        caps->sensitive |= CH_EV_MOTION;
        caps->sens_step[0] = 1;
        s->sens[0] = v->valueint;
    }
    if (cJSON_GetArraySize(item(window_of(m), "Region")) == ROWS) {
        /* Its areas (each with a sensitivity of its own) as one. */
        const cJSON *w;
        caps->cols = COLS;
        caps->rows = ROWS;
        memset(s->grid, 0, sizeof s->grid);
        cJSON_ArrayForEach(w, item(m, "MotionDetectWindow"))
            for (int i = 0; i < ROWS; ++i) s->grid[i] |= row_of(w, i);
    }
    return 0;
}

int det_dahua_apply(cJSON *m, const det_set_t *want)
{
    int did = 0, on = (want->enabled & CH_EV_MOTION) != 0;
    if (cJSON_IsBool(item(m, "Enable")) && cJSON_IsTrue(item(m, "Enable")) != on) {
        cJSON_ReplaceItemInObjectCaseSensitive(m, "Enable", cJSON_CreateBool(on));
        did = 1;
    }
    cJSON *w = window_of(m), *v = item(w, "Sensitive");
    if (cJSON_IsNumber(v) && want->sens[0] >= 0 && v->valueint != want->sens[0]) {
        cJSON_ReplaceItemInObjectCaseSensitive(w, "Sensitive", cJSON_CreateNumber(want->sens[0]));
        did = 1;
    }
    if (cJSON_GetArraySize(item(w, "Region")) != ROWS) return did;
    /* A cell taken away is no area's; a new one is the first's. */
    for (int i = 0; i < ROWS; ++i) {
        uint32_t all = 0, now = want->grid[i] & ((1u << COLS) - 1);
        cJSON *e;
        cJSON_ArrayForEach(e, item(m, "MotionDetectWindow")) all |= row_of(e, i);
        if (all == now) continue;
        cJSON_ArrayForEach(e, item(m, "MotionDetectWindow")) {
            uint32_t was = row_of(e, i), to = (was & now) | (e == w ? now & ~all : 0);
            if (to != was) cJSON_ReplaceItemInArray(item(e, "Region"), i, cJSON_CreateNumber(turned(to)));
        }
        did = 1;
    }
    return did;
}

/* The cameras ONVIF has nothing more of, by channel: not asked again. One
 * whose ONVIF did not answer is asked again after a while. */
#define AGAIN_S 600
static struct {
    uint32_t host;                          /* its address, hashed */
    time_t   until;                         /* 0: for good */
} g_plain[DET_CH_MAX];

/* What ONVIF said last, of a camera that has more: a Save reads three
 * times (before, in the write, after); the write takes the read just
 * before it, and the read after it that one again where nothing of
 * ONVIF's was changed. */
#define LAST_S 15
static pthread_mutex_t g_last_mu = PTHREAD_MUTEX_INITIALIZER;
static struct {
    int  ch, rc, again;                     /* ch 0: nothing; again: the next read may take it */
    char host[sizeof ((cam_addr_t *)0)->host];
    time_t at;
    det_caps_t caps;
    det_set_t  set;
} g_last;

static time_t mono(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec;
}

/* 1 it is there: *rc, *caps and *set as the read gave them. `again`: only
 * where a write left it for the read after it. */
static int last_get(const det_camera_t *cam, int ch, int again, int *rc, det_caps_t *caps, det_set_t *set)
{
    pthread_mutex_lock(&g_last_mu);
    int ok = g_last.ch == ch + 1 && !strcmp(g_last.host, cam->addr.host) && mono() - g_last.at < LAST_S &&
             (!again || g_last.again);
    if (ok) {
        *rc = g_last.rc;
        *caps = g_last.caps;
        *set = g_last.set;
    }
    if (again && g_last.ch == ch + 1) g_last.again = 0;
    pthread_mutex_unlock(&g_last_mu);
    return ok;
}

static void last_put(const det_camera_t *cam, int ch, int rc, const det_caps_t *caps, const det_set_t *set)
{
    pthread_mutex_lock(&g_last_mu);
    g_last.ch = ch + 1;
    g_last.rc = rc;
    g_last.again = 0;
    g_last.at = mono();
    snprintf(g_last.host, sizeof g_last.host, "%s", cam->addr.host);
    g_last.caps = *caps;
    g_last.set = *set;
    pthread_mutex_unlock(&g_last_mu);
}

/* After a write: `kept`, nothing of ONVIF's was changed. */
static void last_mark(int ch, int kept)
{
    pthread_mutex_lock(&g_last_mu);
    if (g_last.ch == ch + 1) {
        if (kept) g_last.again = 1;
        else g_last.ch = 0;
    }
    pthread_mutex_unlock(&g_last_mu);
}

static uint32_t hash(const char *t)
{
    uint32_t h = 2166136261u;
    while (*t) h = (h ^ (uint8_t)*t++) * 16777619u;
    return h ? h : 1;
}
static int plain(const det_camera_t *cam, int ch)
{
    pthread_mutex_lock(&g_last_mu);
    int yes = g_plain[ch].host == hash(cam->addr.host) && (!g_plain[ch].until || mono() < g_plain[ch].until);
    pthread_mutex_unlock(&g_last_mu);
    return yes;
}
static void plain_set(const det_camera_t *cam, int ch, int secs)
{
    pthread_mutex_lock(&g_last_mu);
    g_plain[ch].host = hash(cam->addr.host);
    g_plain[ch].until = secs ? mono() + secs : 0;
    pthread_mutex_unlock(&g_last_mu);
}

/* What ONVIF has of lines and fields: 0, else nothing (`caps` and `set` as
 * of a camera that detects nothing). */
static int more_read(const det_camera_t *cam, int ch, int again, const volatile int *quit, det_caps_t *caps, det_set_t *set,
                     char *err, size_t cap)
{
    int o = 1;
    if (!plain(cam, ch) && !last_get(cam, ch, again, &o, caps, set)) {
        o = det_onvif_ops.read(cam, ch, quit, caps, set, err, cap);
        if (o < 0) plain_set(cam, ch, AGAIN_S);
        else if (o > 0 || (!caps->max_lines && !caps->max_fields)) plain_set(cam, ch, 0);
        else last_put(cam, ch, o, caps, set);
    }
    if (o != 0) {
        memset(caps, 0, sizeof *caps);
        memset(set, 0, sizeof *set);
        for (int k = 0; k < DET_KINDS; ++k) {
            set->sens[k] = -1;
            caps->sens_step[k] = 1;
        }
    }
    return o;
}

static int dread(const det_camera_t *cam, int ch, const volatile int *quit, det_caps_t *caps, det_set_t *set, char *err,
                 size_t cap)
{
    char e[160] = "", oe[160] = "";
    int o = more_read(cam, ch, 1, quit, caps, set, oe, sizeof oe);
    dahua_ctl_t c;
    int rc = -1;
    if (dahua_ctl_init(&c, &cam->addr, quit, e, sizeof e) == 0) {
        if (dahua_ctl_login(&c, NULL, NULL, e, sizeof e) == 0) {
            cJSON *t = dahua_ctl_get_config(&c, "MotionDetect", e, sizeof e);
            if (t && (rc = det_dahua_parse(of_ch(t, c.channel), caps, set)) < 0) snprintf(e, sizeof e, "no motion detection");
            cJSON_Delete(t);
        }
        dahua_ctl_close(&c);
    }
    if (rc == 0 || o == 0) return 0;
    snprintf(err, cap, "%.70s%s%.80s", e, oe[0] ? "; " : "", oe);
    return -1;
}

/* What ONVIF sets of it differs. */
static int onvif_differs(const det_caps_t *caps, const det_set_t *a, const det_set_t *b)
{
    det_caps_t c = *caps;
    c.switchable = c.sensitive = 0;
    c.cols = c.rows = 0;
    char why[160];
    return det_diff(&c, a, b, why, sizeof why) != 0;
}

static int dwrite(const det_camera_t *cam, int ch, const volatile int *quit, const det_set_t *want, char *err, size_t cap)
{
    det_caps_t caps;
    det_set_t cur;
    char e[160];
    int rc = 0;
    int more = more_read(cam, ch, 0, quit, &caps, &cur, e, sizeof e) == 0 && onvif_differs(&caps, want, &cur);
    last_mark(ch, !more);
    if (more) {
        det_set_t o = *want;
        o.sens[0] = cur.sens[0];                /* below, with the switch */
        memcpy(o.grid, cur.grid, sizeof o.grid);
        if ((rc = det_onvif_ops.write(cam, ch, quit, &o, err, cap)) != 0) return rc;
    }
    dahua_ctl_t c;
    rc = -1;
    if (dahua_ctl_init(&c, &cam->addr, quit, err, cap) < 0) return rc;
    cJSON *t = NULL;
    if (dahua_ctl_login(&c, NULL, NULL, err, cap) == 0 && (t = dahua_ctl_get_config(&c, "MotionDetect", err, cap)) != NULL) {
        rc = 0;
        if (det_dahua_apply(of_ch(t, c.channel), want)) {
            char *s = cJSON_PrintUnformatted(t);
            rc = s ? dahua_ctl_set_config(&c, "MotionDetect", s, err, cap) : -1;
            free(s);
        }
    }
    cJSON_Delete(t);
    dahua_ctl_close(&c);
    if (rc != 0) last_mark(ch, 0);
    return rc;
}

const det_ops_t det_dahua_ops = { dread, dwrite };
