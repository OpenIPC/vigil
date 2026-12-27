/* SPDX-License-Identifier: GPL-3.0-or-later */
/* api_camset.c — a camera's own settings (docs/api.md, Camera settings):
 *
 *   GET /api/v1/channels/N/camera   its image, encoding and OSD settings
 *                                   and what it offers, read from it now
 *                                   (?cached=1: what was read last)
 *   PUT /api/v1/channels/N/camera   {"image": {...}, "encoding": {"main":
 *                                   {...}, "sub": {...}}, "osd": {...},
 *                                   "light": {...}, "params": {...},
 *                                   "masks", "roi", "texts": {...}}: the
 *                                   parts named written to the camera,
 *                                   then read back
 *   GET  /api/v1/channels/N/camera/info    what it is: model, firmware, ...
 *   GET  /api/v1/channels/N/camera/log     its own log (?days=1)
 *   GET  /api/v1/channels/N/camera/update  whether its maker has a newer
 *                                          firmware for it (only asked)
 *   POST /api/v1/channels/N/camera/reboot  restart it
 *   POST /api/v1/channels/N/camera/defaults  its maker's settings again, but
 *                                          its address and its users
 *
 * Reading and writing block this request's thread for seconds (camset.h);
 * the camera is changed only by a PUT. Permission: cameras. */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "api_int.h"
#include "cam_maint.h"
#include "camset.h"
#include "cJSON.h"
#include "civetweb.h"

static int cs_get(struct mg_connection *conn, int ch)
{
    const char *q = mg_get_request_info(conn)->query_string;
    char c[8] = "";
    if (q) mg_get_var(q, strlen(q), "cached", c, sizeof c);
    cs_info_t *i = malloc(sizeof *i);
    if (!i) return send_error(conn, 500, "out of memory", NULL);
    if (c[0] == '1' || !strcmp(c, "true")) cs_poll(ch - 1, i);
    else cs_read(ch - 1, i);
    int rc = send_json(conn, 200, cs_info_json(ch, i));
    free(i);
    return rc;
}

static int status_of(const cs_info_t *i) { return i->state == CS_OFF ? 404 : i->state == CS_NONE ? 409 : 502; }

static int cs_put(struct mg_connection *conn, int ch)
{
    int status;
    size_t len;
    char *body = read_body(conn, &len, &status);
    if (!body) return status;
    cJSON *doc = cJSON_ParseWithLength(body, len);
    free(body);
    if (!cJSON_IsObject(doc)) {
        cJSON_Delete(doc);
        return send_error(conn, 400, "the body is not a JSON object", NULL);
    }
    cs_info_t *cur = malloc(sizeof *cur), *out = malloc(sizeof *out);
    cs_set_t *want = malloc(sizeof *want);
    int rc;
    if (!cur || !out || !want) {
        rc = send_error(conn, 500, "out of memory", NULL);
        goto end;
    }
    /* What is not said stays as the camera has it now. A page that shows
     * what was read, and says only what was changed there, need not wait
     * for that to be read again (?cached=1). */
    const char *q = mg_get_request_info(conn)->query_string;
    char k[8] = "";
    if (q) mg_get_var(q, strlen(q), "cached", k, sizeof k);
    int kept = k[0] == '1' || !strcmp(k, "true");
    if (kept) cs_poll(ch - 1, cur);
    kept = kept && cur->state == CS_READY;
    unsigned parts;
    char why[160];
again:
    if (!kept) cs_read(ch - 1, cur);
    if (cur->state != CS_READY) {
        rc = send_error(conn, status_of(cur), cur->error[0] ? cur->error : "the camera cannot be read", NULL);
        goto end;
    }
    *want = cur->set;
    if (cs_set_from_json(doc, &cur->caps, want, &parts, why, sizeof why) < 0) {
        rc = send_error(conn, 400, why, NULL);
        goto end;
    }
    unsigned missing = parts & ~cs_parts_offered(&cur->caps);
    if (missing) {
        snprintf(why, sizeof why, "the camera has no %s settings vigil can set", cs_part_name(__builtin_ctz(missing)));
        rc = send_error(conn, 409, why, NULL);
        goto end;
    }
    cs_set_t chk = *want;
    if (cs_check(&cur->caps, &cur->set, parts, &chk, why, sizeof why) < 0) {
        rc = send_error(conn, 400, why, NULL);
        goto end;
    }
    if (kept && !cs_differ(&cur->caps, parts, &cur->set, want)) {
        /* what is asked is what was read a while ago: not what the camera
         * has now, perhaps */
        kept = 0;
        goto again;
    }
    int w = cs_write(ch - 1, parts, &cur->set, want, out);
    if (w == -2) rc = send_error(conn, 404, "no such channel", NULL);
    else if (w < 0)
        rc = send_error(conn, out->state == CS_READY ? 502 : status_of(out),
                        out->error[0] ? out->error : "the camera refused the settings", NULL);
    else rc = send_json(conn, 200, cs_info_json(ch, out));
end:
    cJSON_Delete(doc);
    free(cur);
    free(out);
    free(want);
    return rc;
}

/* ---- what it is, its log, updates, a reboot (cam_maint.h) ---- */

static int maint_error(struct mg_connection *conn, int ch, const char *err)
{
    cs_camera_t cam;
    int none = cs_camera(ch - 1, &cam) < 0;
    volatile char *p = (volatile char *)&cam;       /* its password */
    for (size_t i = 0; !none && i < sizeof cam; ++i) p[i] = 0;
    return send_error(conn, none ? 404 : 502, err[0] ? err : "the camera did not answer", NULL);
}

static void add_text(cJSON *o, const char *key, const char *v)
{
    if (v[0]) cJSON_AddStringToObject(o, key, v);
}

static int maint_info(struct mg_connection *conn, int ch)
{
    cm_info_t i;
    char err[160];
    if (cm_info(ch - 1, &i, err, sizeof err) < 0) return maint_error(conn, ch, err);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "channel", ch);
    add_text(o, "model", i.model);
    add_text(o, "hardware", i.hardware);
    add_text(o, "firmware", i.firmware);
    add_text(o, "built", i.built);
    add_text(o, "serial", i.serial);
    add_text(o, "ip", i.ip);
    add_text(o, "mac", i.mac);
    add_text(o, "time", i.time);
    if (i.run_min >= 0) cJSON_AddNumberToObject(o, "run_minutes", (double)i.run_min);
    return send_json(conn, 200, o);
}

static int maint_log(struct mg_connection *conn, int ch)
{
    const char *q = mg_get_request_info(conn)->query_string;
    char d[8] = "", err[160];
    if (q) mg_get_var(q, strlen(q), "days", d, sizeof d);
    int days = d[0] ? atoi(d) : 1, n;
    if (days < 1 || days > CM_LOG_DAYS) return send_error(conn, 400, "days: 1 to 30", NULL);
    cm_log_t *l = malloc(CM_LOG_MAX * sizeof *l);
    if (!l) return send_error(conn, 500, "out of memory", NULL);
    int rc;
    if (cm_log(ch - 1, days, l, CM_LOG_MAX, &n, err, sizeof err) < 0) {
        rc = maint_error(conn, ch, err);
    } else {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "channel", ch);
        cJSON *a = cJSON_AddArrayToObject(o, "lines");
        for (int i = 0; i < n; ++i) {
            cJSON *e = cJSON_CreateObject();
            cJSON_AddStringToObject(e, "time", l[i].time);
            cJSON_AddStringToObject(e, "type", l[i].type);
            cJSON_AddStringToObject(e, "user", l[i].user);
            cJSON_AddStringToObject(e, "text", l[i].text);
            cJSON_AddItemToArray(a, e);
        }
        rc = send_json(conn, 200, o);
    }
    free(l);
    return rc;
}

static int maint_update(struct mg_connection *conn, int ch)
{
    cm_update_t u;
    char err[160];
    if (cm_update(ch - 1, &u, err, sizeof err) < 0) return maint_error(conn, ch, err);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "channel", ch);
    cJSON_AddBoolToObject(o, "newer", u.newer);
    add_text(o, "version", u.version);
    add_text(o, "date", u.date);
    add_text(o, "notes", u.notes);
    if (u.size > 0) cJSON_AddNumberToObject(o, "size", (double)u.size);
    return send_json(conn, 200, o);
}

static int maint_reboot(struct mg_connection *conn, int ch)
{
    char err[160];
    if (cm_reboot(ch - 1, err, sizeof err) < 0) return maint_error(conn, ch, err);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "channel", ch);
    cJSON_AddBoolToObject(o, "rebooting", 1);
    return send_json(conn, 200, o);
}

static int maint_defaults(struct mg_connection *conn, int ch)
{
    char err[160];
    if (cm_defaults(ch - 1, err, sizeof err) < 0) return maint_error(conn, ch, err);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "channel", ch);
    cJSON_AddBoolToObject(o, "restored", 1);
    return send_json(conn, 200, o);
}

int api_camset_request(struct mg_connection *conn, const char *uri, const char *method)
{
    int ch, used = 0;
    if (sscanf(uri, "/api/v1/channels/%d/camera%n", &ch, &used) != 1 || !used || (uri[used] && uri[used] != '/')) return 0;
    if (ch < 1 || ch > CS_CH_MAX) return send_error(conn, 404, "no such channel", NULL);
    int get = !strcmp(method, "GET") || !strcmp(method, "HEAD");
    if (uri[used]) {
        static const struct { const char *path; int post; int (*fn)(struct mg_connection *, int); } SUB[] = {
            { "/info", 0, maint_info }, { "/log", 0, maint_log }, { "/update", 0, maint_update },
            { "/reboot", 1, maint_reboot }, { "/defaults", 1, maint_defaults },
        };
        for (size_t i = 0; i < sizeof SUB / sizeof SUB[0]; ++i) {
            if (strcmp(uri + used, SUB[i].path)) continue;
            if (SUB[i].post ? strcmp(method, "POST") != 0 : !get)
                return method_not_allowed(conn, SUB[i].post ? "POST" : "GET, HEAD");
            return SUB[i].fn(conn, ch);
        }
        return 0;
    }
    if (get) return cs_get(conn, ch);
    if (!strcmp(method, "PUT")) return cs_put(conn, ch);
    return method_not_allowed(conn, "GET, HEAD, PUT");
}
