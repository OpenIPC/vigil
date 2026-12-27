/* SPDX-License-Identifier: GPL-3.0-or-later */
/* cam_maint_hik.c — a Hikvision camera's information, its log, a restart
 * and its default settings (cam_maint.h) over ISAPI (hik_isapi.h). Its
 * search for a newer firmware is its cloud's and is not used. */
#define _DEFAULT_SOURCE
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cam_maint.h"
#include "hik_isapi.h"
#include "schema.h"
#include "vg_random.h"

#define READ_MS  5000
#define LOG_MS   10000
#define LOG_PAGE 50
#define LOG_ASKS 60                     /* pages at most: more than such a camera keeps */

static int copen(hik_conn_t *c, const cs_camera_t *cam, const volatile int *quit, char *err, size_t cap)
{
    if (hik_conn_init(c, &cam->addr, quit) == 0) return 0;
    snprintf(err, cap, "no address to ask");
    return -1;
}

static void clean(hx_el_t e, const char *path, char *out, size_t cap)
{
    char t[256];
    hx_text(e, path, t, sizeof t);
    schema_clean_text(t, out, cap);
}

/* "2026-08-21T15:30:59+08:00" as "2026-08-21 15:30:59". */
static void clock_text(hx_el_t e, const char *path, char *out, size_t cap)
{
    char t[40];
    clean(e, path, t, sizeof t);
    if (strlen(t) < 19 || t[10] != 'T') t[0] = 0;
    else t[10] = ' ', t[19] = 0;
    snprintf(out, cap, "%.19s", t);
}

/* ---- what it is ---- */

void cm_hik_info(const hx_doc_t *dev, const hx_doc_t *status, const hx_doc_t *now, cm_info_t *o)
{
    hx_el_t v = hx_root(dev);
    clean(v, "model", o->model, sizeof o->model);
    clean(v, "hardwareVersion", o->hardware, sizeof o->hardware);
    clean(v, "firmwareVersion", o->firmware, sizeof o->firmware);
    clean(v, "firmwareReleasedDate", o->built, sizeof o->built);
    if (!strncmp(o->built, "build ", 6)) memmove(o->built, o->built + 6, strlen(o->built + 6) + 1);
    clean(v, "serialNumber", o->serial, sizeof o->serial);
    clean(v, "macAddress", o->mac, sizeof o->mac);
    int up = hx_num(hx_root(status), "deviceUpTime", -1);
    if (up >= 0) o->run_min = up / 60;
    clock_text(hx_root(now), "localTime", o->time, sizeof o->time);
    if (!o->time[0]) clock_text(hx_root(status), "currentDeviceTime", o->time, sizeof o->time);
}

static int h_info(const cs_camera_t *cam, const volatile int *quit, cm_info_t *out, char *err, size_t cap)
{
    static const char *const Q[] = { "/ISAPI/System/deviceInfo", "/ISAPI/System/status", "/ISAPI/System/time" };
    hik_conn_t c;
    hx_doc_t d[3] = { { NULL, 0 }, { NULL, 0 }, { NULL, 0 } };
    char e[128];
    int st, rc = copen(&c, cam, quit, err, cap);
    if (rc == 0 && hik_get_xml(&c, Q[0], READ_MS, &d[0], &st, err, cap) != HIK_OK) rc = -1;
    for (int i = 1; rc == 0 && i < 3; ++i) hik_get_xml(&c, Q[i], READ_MS, &d[i], &st, e, sizeof e);
    if (rc == 0) {
        struct in_addr v4;
        cm_hik_info(&d[0], &d[1], &d[2], out);
        if (inet_pton(AF_INET, c.host, &v4) == 1) snprintf(out->ip, sizeof out->ip, "%.47s", c.host);
    }
    for (int i = 0; i < 3; ++i) hx_doc_free(&d[i]);
    hik_conn_wipe(&c);
    return rc;
}

/* ---- its log ---- */

int cm_hik_log_line(hx_el_t e, cm_log_t *l)
{
    char id[96], ip[48], what[64];
    memset(l, 0, sizeof *l);
    e = hx_at(e, "logDescriptor");
    clock_text(e, "StartDateTime", l->time, sizeof l->time);
    if (!l->time[0]) return -1;
    /* "log.std-cgi.com/Operation/localLogin" */
    clean(e, "metaId", id, sizeof id);
    char *major = strchr(id, '/'), *minor = major ? strchr(major + 1, '/') : NULL;
    if (minor) *minor++ = 0;
    if (major) snprintf(l->type, sizeof l->type, "%.23s", major + 1);
    clean(e, "userName", l->user, sizeof l->user);
    clean(e, "ipAddress", ip, sizeof ip);
    if (!strcmp(ip, "0.0.0.0")) ip[0] = 0;
    snprintf(what, sizeof what, "%.63s", minor ? minor : "");
    snprintf(l->text, sizeof l->text, "%s%s%s", what, what[0] && ip[0] ? ", " : "", ip);
    return 0;
}

/* A page of its log from `pos`: its lines in `d`; 0, -1. */
static int log_page(hik_conn_t *c, const char *uuid, const char *from, const char *to, const char *zone, int pos, hx_doc_t *d,
                    char *err, size_t cap)
{
    char q[1024];
    snap_jpeg_t a;
    int st;
    hx_doc_free(d);
    /* "Postion" is how they spell it. */
    snprintf(q, sizeof q,
             "<?xml version=\"1.0\" encoding=\"UTF-8\"?><CMSearchDescription><searchID>%s</searchID><metaId>log.std-cgi.com</metaId>"
             "<timeSpanList><timeSpan><startTime>%.10sT%.8s%s</startTime><endTime>%.10sT%.8s%s</endTime></timeSpan></timeSpanList>"
             "<maxResults>%d</maxResults><searchResultPostion>%d</searchResultPostion></CMSearchDescription>",
             uuid, from, from + 11, zone, to, to + 11, zone, LOG_PAGE, pos);
    hik_rc_t rc = hik_request(c, "POST", "/ISAPI/ContentMgmt/logSearch", q, LOG_MS, &a, &st, err, cap);
    if (rc == HIK_OK && (!a.p || hx_doc_set(d, (const char *)a.p, a.len) < 0 || !hx_is(hx_root(d), "CMSearchResult"))) {
        snprintf(err, cap, "an answer that is not a log");
        rc = HIK_EFAIL;
    }
    snap_jpeg_free(&a);
    return rc == HIK_OK ? 0 : -1;
}

/* Its zone as in its own time, "+08:00"; "Z" when it says none. */
static void zone_of(hik_conn_t *c, char *out, size_t cap)
{
    hx_doc_t d = { NULL, 0 };
    char t[40] = "", e[96];
    int st;
    if (hik_get_xml(c, "/ISAPI/System/time", READ_MS, &d, &st, e, sizeof e) == HIK_OK)
        hx_text(hx_root(&d), "localTime", t, sizeof t);
    hx_doc_free(&d);
    snprintf(out, cap, "%s", strlen(t) == 25 && (t[19] == '+' || t[19] == '-') ? t + 19 : "Z");
}

static int h_log(const cs_camera_t *cam, const volatile int *quit, const char *from, const char *to,
                 int (*line)(void *u, const cm_log_t *l), void *u, char *err, size_t cap)
{
    hik_conn_t c;
    hx_doc_t d = { NULL, 0 };
    unsigned char r[16];
    char uuid[40], zone[16] = "Z", more[24];
    cm_log_t *l = NULL;
    int rc = copen(&c, cam, quit, err, cap), pos = 0, n = 0, newest_first = 0;
    if (rc < 0) goto done;
    rc = -1;
    if (strlen(from) < 19 || strlen(to) < 19 || !(l = malloc(CM_LOG_MAX * sizeof *l))) goto done;
    vg_random(r, sizeof r, VG_RAND_WEAK);
    snprintf(uuid, sizeof uuid, "%02X%02X%02X%02X-%02X%02X-4%01X%02X-A%01X%02X-%02X%02X%02X%02X%02X%02X", r[0], r[1], r[2], r[3], r[4],
             r[5], r[6] & 15, r[7], r[8] & 15, r[9], r[10], r[11], r[12], r[13], r[14], r[15]);
    /* Its own time, which most take as "Z"; some only with their zone. */
    rc = log_page(&c, uuid, from, to, zone, 0, &d, err, cap);
    if (rc < 0 && !*quit) {
        zone_of(&c, zone, sizeof zone);
        if (strcmp(zone, "Z")) rc = log_page(&c, uuid, from, to, zone, 0, &d, err, cap);
    }
    for (int ask = 1; rc == 0; ++ask) {
        hx_el_t list = hx_at(hx_root(&d), "matchList");
        int got = hx_count(list, "searchMatchItem");
        for (int i = 0; i < got; ++i) {
            char p[32];
            snprintf(p, sizeof p, "searchMatchItem[%d]", i);
            if (cm_hik_log_line(hx_at(list, p), &l[n]) < 0) continue;
            if (pos == 0 && n > 0 && !newest_first) newest_first = strcmp(l[n].time, l[0].time) < 0;
            if (++n == CM_LOG_MAX) break;
        }
        pos += got;
        hx_text(hx_root(&d), "responseStatusStrg", more, sizeof more);
        /* The oldest first: handed on as they come. */
        if (!newest_first) {
            for (int i = 0; i < n; ++i)
                if (!line(u, &l[i])) goto done;
            n = 0;
        }
        if (strcmp(more, "MORE") || !got || n + LOG_PAGE > CM_LOG_MAX || ask >= LOG_ASKS || *quit) break;
        rc = log_page(&c, uuid, from, to, zone, pos, &d, err, cap);
    }
    for (int i = n - 1; rc == 0 && i >= 0; --i)
        if (!line(u, &l[i])) break;
done:
    free(l);
    hx_doc_free(&d);
    hik_conn_wipe(&c);
    return rc;
}

/* ---- a restart, its maker's settings ---- */

#define REBOOT "/ISAPI/System/reboot"

static int h_reboot(const cs_camera_t *cam, const volatile int *quit, char *err, size_t cap)
{
    hik_conn_t c;
    int rc = copen(&c, cam, quit, err, cap);
    if (rc == 0 && hik_put_xml(&c, REBOOT, NULL, LOG_MS, NULL, err, cap) != HIK_OK) rc = -1;
    hik_conn_wipe(&c);
    return rc;
}

/* "basic": all but its address, its users and the like. */
static int h_defaults(const cs_camera_t *cam, const volatile int *quit, char *err, size_t cap)
{
    hik_conn_t c;
    int rc = copen(&c, cam, quit, err, cap), again = 0;
    if (rc == 0 && hik_is_recorder(&c)) {
        snprintf(err, cap, "it would reset the whole recorder");
        rc = -1;
    }
    if (rc == 0 && hik_put_xml(&c, "/ISAPI/System/factoryReset?mode=basic", NULL, LOG_MS, &again, err, cap) != HIK_OK) rc = -1;
    if (rc == 0 && again && hik_put_xml(&c, REBOOT, NULL, LOG_MS, NULL, err, cap) != HIK_OK) rc = -1;
    hik_conn_wipe(&c);
    return rc;
}

const cm_ops_t cm_hik_ops = { "isapi", h_info, h_log, NULL, h_reboot, h_defaults };
