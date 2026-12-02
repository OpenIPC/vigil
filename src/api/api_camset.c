/* SPDX-License-Identifier: GPL-3.0-or-later */
/* api_camset.c — a camera's own settings (docs/api.md, Camera settings):
 *
 *   GET /api/v1/channels/N/camera   its image, encoding and OSD settings
 *                                   and what it offers, read from it now
 *                                   (?cached=1: what was read last)
 *   PUT /api/v1/channels/N/camera   {"image": {...}, "encoding": {"main":
 *                                   {...}, "sub": {...}}, "osd": {...}}:
 *                                   the parts named written to the camera,
 *                                   then read back
 *
 * Reading and writing block this request's thread for seconds (camset.h);
 * the camera is changed only by a PUT. Permission: cameras. */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "api_int.h"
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
    /* What is not said stays as the camera has it now. */
    cs_read(ch - 1, cur);
    if (cur->state != CS_READY) {
        rc = send_error(conn, status_of(cur), cur->error[0] ? cur->error : "the camera cannot be read", NULL);
        goto end;
    }
    *want = cur->set;
    unsigned parts;
    char why[160];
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
    int w = cs_write(ch - 1, parts, want, out);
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

int api_camset_request(struct mg_connection *conn, const char *uri, const char *method)
{
    int ch, used = 0;
    if (sscanf(uri, "/api/v1/channels/%d/camera%n", &ch, &used) != 1 || !used || uri[used]) return 0;
    if (ch < 1 || ch > CS_CH_MAX) return send_error(conn, 404, "no such channel", NULL);
    if (!strcmp(method, "GET") || !strcmp(method, "HEAD")) return cs_get(conn, ch);
    if (!strcmp(method, "PUT")) return cs_put(conn, ch);
    return method_not_allowed(conn, "GET, HEAD, PUT");
}
