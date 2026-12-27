/* SPDX-License-Identifier: GPL-3.0-or-later */
/* detect_dahua.c — what a Dahua camera detects (detect.h): motion's
 * switch, its sensitivity and its area over its own protocol (the
 * MotionDetect table), and that alone: a camera added over it may have no
 * ONVIF. */
#define _DEFAULT_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

/* Log in and get the table: NULL with `err`. */
static cJSON *open_table(dahua_ctl_t *c, const det_camera_t *cam, const volatile int *quit, char *err, size_t cap)
{
    if (dahua_ctl_init(c, &cam->addr, quit, err, cap) < 0 || dahua_ctl_login(c, NULL, NULL, err, cap) < 0) return NULL;
    return dahua_ctl_get_config(c, "MotionDetect", err, cap);
}

static int dread(const det_camera_t *cam, int ch, const volatile int *quit, det_caps_t *caps, det_set_t *set, char *err,
                 size_t cap)
{
    (void)ch;
    memset(caps, 0, sizeof *caps);
    memset(set, 0, sizeof *set);
    for (int k = 0; k < DET_KINDS; ++k) {
        set->sens[k] = -1;
        caps->sens_step[k] = 1;
    }
    dahua_ctl_t c;
    cJSON *t = open_table(&c, cam, quit, err, cap);
    int rc = t ? det_dahua_parse(of_ch(t, c.channel), caps, set) : -1;
    if (t && rc < 0) {
        snprintf(err, cap, "no motion detection");
        rc = 1;
    }
    cJSON_Delete(t);
    dahua_ctl_close(&c);
    return rc;
}

static int dwrite(const det_camera_t *cam, int ch, const volatile int *quit, const det_set_t *want, char *err, size_t cap)
{
    (void)ch;
    dahua_ctl_t c;
    cJSON *t = open_table(&c, cam, quit, err, cap);
    int rc = t ? 0 : -1;
    if (t && det_dahua_apply(of_ch(t, c.channel), want)) {
        char *s = cJSON_PrintUnformatted(t);
        rc = s ? dahua_ctl_set_config(&c, "MotionDetect", s, err, cap) : -1;
        free(s);
    }
    cJSON_Delete(t);
    dahua_ctl_close(&c);
    return rc;
}

const det_ops_t det_dahua_ops = { dread, dwrite };
