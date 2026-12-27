/* SPDX-License-Identifier: GPL-3.0-or-later */
/* cam_maint_dahua.c — a Dahua camera's information, its log, a reboot and
 * its default settings (cam_maint.h) over its private protocol
 * (dahua_ctl.h). It is not asked to look for a newer firmware: of the
 * cameras seen, those that have a call for it do not say what it takes. */
#define _DEFAULT_SOURCE
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "cam_maint.h"
#include "dahua_ctl.h"
#include "schema.h"

#define LOG_PAGE 100

static cJSON *item(const cJSON *o, const char *k) { return cJSON_GetObjectItemCaseSensitive(o, k); }
static const char *str(const cJSON *o, const char *k)
{
    const cJSON *v = item(o, k);
    return cJSON_IsString(v) ? v->valuestring : "";
}

/* 0, -1. */
static int login(dahua_ctl_t *c, const cs_camera_t *cam, const volatile int *quit, char *err, size_t cap)
{
    if (dahua_ctl_init(c, &cam->addr, quit, err, cap) < 0) return -1;
    return dahua_ctl_login(c, NULL, NULL, err, cap);
}

/* ---- what it is ---- */

/* `params` of a call without any; NULL. */
static cJSON *ask(dahua_ctl_t *c, const char *method, char *err, size_t cap)
{
    cJSON *r = dahua_ctl_rpc(c, method, NULL, 0, 5, NULL, err, cap);
    cJSON *p = cJSON_DetachItemFromObjectCaseSensitive(r, "params");
    if (r && !cJSON_IsObject(p)) {              /* the time as the result itself */
        cJSON *v = cJSON_DetachItemFromObjectCaseSensitive(r, "result");
        cJSON_Delete(p);
        p = cJSON_CreateObject();
        cJSON_AddItemToObject(p, "result", v);
    }
    cJSON_Delete(r);
    return p;
}

void cm_dahua_info(const cJSON *type, const cJSON *sw, const cJSON *hw, const cJSON *sn, const cJSON *net,
                   const cJSON *up, const cJSON *now, cm_info_t *o)
{
    schema_clean_text(str(type, "type"), o->model, sizeof o->model);
    schema_clean_text(str(hw, "version"), o->hardware, sizeof o->hardware);
    schema_clean_text(str(item(sw, "version"), "Version"), o->firmware, sizeof o->firmware);
    schema_clean_text(str(item(sw, "version"), "BuildDate"), o->built, sizeof o->built);
    schema_clean_text(str(sn, "sn"), o->serial, sizeof o->serial);
    const cJSON *e;
    cJSON_ArrayForEach(e, item(net, "netInterface"))
        if (!o->mac[0]) schema_clean_text(str(e, "PhysicalAddress"), o->mac, sizeof o->mac);
    const cJSON *last = item(item(up, "info"), "Last");
    if (cJSON_IsNumber(last) && last->valuedouble >= 0) o->run_min = (long long)(last->valuedouble / 60);
    schema_clean_text(str(now, str(now, "time")[0] ? "time" : "result"), o->time, sizeof o->time);
}

static int d_info(const cs_camera_t *cam, const volatile int *quit, cm_info_t *out, char *err, size_t cap)
{
    static const char *const Q[] = { "magicBox.getDeviceType", "magicBox.getSoftwareVersion", "magicBox.getHardwareVersion",
                                     "magicBox.getSerialNo", "netApp.getNetInterfaces", "magicBox.getUpTime",
                                     "global.getCurrentTime" };
    dahua_ctl_t c;
    cJSON *a[7] = { NULL };
    int rc = login(&c, cam, quit, err, cap), n = 0;
    for (int i = 0; rc == 0 && i < 7 && c.fd >= 0; ++i) n += (a[i] = ask(&c, Q[i], err, cap)) != NULL;
    if (rc == 0 && !n) rc = -1;
    if (rc == 0) {
        cm_dahua_info(a[0], a[1], a[2], a[3], a[4], a[5], a[6], out);
        struct in_addr v4;
        if (inet_pton(AF_INET, c.host, &v4) == 1) snprintf(out->ip, sizeof out->ip, "%.47s", c.host);
    }
    for (int i = 0; i < 7; ++i) cJSON_Delete(a[i]);
    dahua_ctl_close(&c);
    return rc;
}

/* ---- its log ---- */

int cm_dahua_log_line(const cJSON *e, cm_log_t *l)
{
    char t[sizeof l->text] = "";
    size_t at = 0;
    memset(l, 0, sizeof *l);
    schema_clean_text(str(e, "Time"), l->time, sizeof l->time);
    if (!l->time[0]) return -1;
    schema_clean_text(str(e, "Type"), l->type, sizeof l->type);
    schema_clean_text(str(e, "User"), l->user, sizeof l->user);
    /* Its details, as "Address 192.168.1.2, Type DVRIP". */
    const cJSON *d = item(e, "Detail"), *v;
    if (cJSON_IsString(d)) snprintf(t, sizeof t, "%s", d->valuestring);
    if (cJSON_IsObject(d))
        cJSON_ArrayForEach(v, d) {
            char s[64];
            if (cJSON_IsString(v)) snprintf(s, sizeof s, "%s", v->valuestring);
            else if (cJSON_IsNumber(v)) snprintf(s, sizeof s, "%.10g", v->valuedouble);
            else if (cJSON_IsBool(v)) snprintf(s, sizeof s, "%s", cJSON_IsTrue(v) ? "yes" : "no");
            else continue;
            if (!s[0] || at >= sizeof t - 1) continue;
            at += (size_t)snprintf(t + at, sizeof t - at, "%s%.40s %s", at ? ", " : "", v->string ? v->string : "", s);
        }
    schema_clean_text(t, l->text, sizeof l->text);
    return 0;
}

static int d_log(const cs_camera_t *cam, const volatile int *quit, const char *from, const char *to,
                 int (*line)(void *u, const cm_log_t *l), void *u, char *err, size_t cap)
{
    dahua_ctl_t c;
    cm_log_t *l = NULL;
    int rc = login(&c, cam, quit, err, cap), n = 0, code = 0;
    char q[256];
    long token = -1;
    if (rc < 0) goto done;
    rc = -1;
    snprintf(q, sizeof q, "{\"condition\":{\"StartTime\":\"%s\",\"EndTime\":\"%s\",\"Types\":[],\"Translate\":false,"
             "\"Order\":\"Descent\"}}", from, to);
    cJSON *r = dahua_ctl_rpc(&c, "log.startFind", q, 0, 10, &code, err, cap);
    const cJSON *t = item(item(r, "params"), "token");
    if (cJSON_IsNumber(t)) token = (long)t->valuedouble;
    cJSON_Delete(r);
    if (token < 0) {
        if (r || code) snprintf(err, cap, "the camera keeps no log it can show");
        goto done;
    }
    /* The newest first, page by page, until there are as many as are kept. */
    l = malloc(CM_LOG_MAX * sizeof *l);
    if (!l) {
        snprintf(err, cap, "out of memory");
        goto done;
    }
    rc = 0;
    snprintf(q, sizeof q, "{\"token\":%ld,\"count\":%d}", token, LOG_PAGE);
    while (n < CM_LOG_MAX && !(quit && *quit)) {
        r = dahua_ctl_rpc(&c, "log.doFind", q, 0, 10, &code, err, cap);
        if (!r) {
            if (!n && !code) rc = -1;
            break;
        }
        const cJSON *e, *items = item(item(r, "params"), "items");
        int got = cJSON_GetArraySize(items);
        cJSON_ArrayForEach(e, items)
            if (n < CM_LOG_MAX && cm_dahua_log_line(e, &l[n]) == 0) ++n;
        cJSON_Delete(r);
        if (got < 1) break;
    }
    char e2[160];
    snprintf(q, sizeof q, "{\"token\":%ld}", token);
    if (c.fd >= 0) cJSON_Delete(dahua_ctl_rpc(&c, "log.stopFind", q, 0, 5, NULL, e2, sizeof e2));
    for (int i = n - 1; rc == 0 && i >= 0; --i)
        if (strcmp(l[i].time, from) >= 0 && !line(u, &l[i])) break;
done:
    free(l);
    dahua_ctl_close(&c);
    return rc;
}

static int d_update(const cs_camera_t *cam, const volatile int *quit, cm_update_t *out, char *err, size_t cap)
{
    (void)cam;
    (void)quit;
    memset(out, 0, sizeof *out);
    snprintf(err, cap, "the camera cannot look for updates");
    return -1;
}

/* ---- a reboot, its maker's settings ---- */

static int restart(dahua_ctl_t *c, char *err, size_t cap)
{
    int code = 0;
    cJSON *r = dahua_ctl_rpc(c, "magicBox.reboot", NULL, 0, 10, &code, err, cap);
    /* Gone before it answered: it is restarting. */
    int rc = r || (!code && c->fd < 0) ? 0 : -1;
    cJSON_Delete(r);
    return rc;
}

static int d_reboot(const cs_camera_t *cam, const volatile int *quit, char *err, size_t cap)
{
    dahua_ctl_t c;
    int rc = login(&c, cam, quit, err, cap);
    if (rc == 0) rc = restart(&c, err, cap);
    dahua_ctl_close(&c);
    return rc;
}

/* Table `now` with channel `ch`'s entry as in `def`: a recorder's other
 * cameras keep theirs. Takes both; NULL there is no such entry. */
static cJSON *own_default(cJSON *now, cJSON *def, int ch)
{
    if (!now || cJSON_IsArray(now)) {
        cJSON *e = cJSON_DetachItemFromArray(def, ch);
        if (!e || !cJSON_ReplaceItemInArray(now, ch, e)) {
            cJSON_Delete(e);
            cJSON_Delete(now);
            now = NULL;
        }
        cJSON_Delete(def);
        return now;
    }
    cJSON_Delete(now);
    return def;
}

/* Table by table, each one's own default: never the camera's call that puts
 * back everything but what it is told, which a word it does not know would
 * leave without its address. */
static int d_defaults(const cs_camera_t *cam, const volatile int *quit, char *err, size_t cap)
{
    static const char *const T[] = {
        "VideoColor", "VideoInSharpness", "VideoImageControl", "VideoInDayNight", "VideoInExposure", "VideoInBacklight",
        "VideoInWhiteBalance", "VideoInDenoise", "VideoInMode", "LightingScheme", "Lighting_V2", "SmartEncode", "Encode",
        "ChannelTitle", "VideoWidget", "VideoEncodeROI", "MotionDetect", "BlindDetect",
    };
    dahua_ctl_t c;
    int rc = login(&c, cam, quit, err, cap), again = 0, had = 0;
    char bad[160] = "", e[128];
    for (size_t i = 0; rc == 0 && i < sizeof T / sizeof T[0] && c.fd >= 0 && !(quit && *quit); ++i) {
        char q[64];
        snprintf(q, sizeof q, "{\"name\":\"%s\"}", T[i]);
        cJSON *r = dahua_ctl_rpc(&c, "configManager.getDefault", q, 0, 5, NULL, e, sizeof e);
        cJSON *t = cJSON_DetachItemFromObjectCaseSensitive(item(r, "params"), "table");
        cJSON_Delete(r);
        cJSON *now = t ? dahua_ctl_get_config(&c, T[i], e, sizeof e) : NULL;
        had += now != NULL;
        if (now && (t = own_default(cJSON_Duplicate(now, 1), t, c.channel)) != NULL && !cJSON_Compare(t, now, 1)) {
            int k = cs_dahua_set(&c, T[i], t, e, sizeof e);
            if (k < 0 && !bad[0]) snprintf(bad, sizeof bad, "%s: %.120s", T[i], e);
            again |= k > 0;
        }
        cJSON_Delete(now);
        cJSON_Delete(t);
    }
    if (rc == 0 && !had) {
        snprintf(err, cap, "the camera cannot restore its defaults");
        rc = -1;
    } else if (rc == 0 && bad[0]) {
        snprintf(err, cap, "%s", bad);
        rc = -1;
    } else if (rc == 0 && c.fd < 0) {
        snprintf(err, cap, "%s", e);
        rc = -1;
    }
    if (rc == 0 && again) rc = restart(&c, err, cap);
    dahua_ctl_close(&c);
    return rc;
}

const cm_ops_t cm_dahua_ops = { "dahua", d_info, d_log, d_update, d_reboot, d_defaults };
