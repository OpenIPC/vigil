/* SPDX-License-Identifier: GPL-3.0-or-later */
/* api_rtmp.c — GET /api/v1/network/rtmp: the RTMP pushes' states
 * (docs/api.md, "RTMP"; rtmp_push.h). The entries themselves are the
 * rtmp_push section of /api/v1/config, the stream key "***" there. */
#include <stdio.h>
#include <string.h>

#include "civetweb.h"
#include "cJSON.h"

#include "aac_enc.h"
#include "api_int.h"
#include "rtmp_push.h"
#include "vg_conn.h"

static const char *const k_states[] = { "off", "waiting", "connecting", "live", "error" };

int api_rtmp_request(struct mg_connection *conn, const char *uri, const char *method)
{
    if (strcmp(uri, "/api/v1/network/rtmp")) return 0;
    if (strcmp(method, "GET") && strcmp(method, "HEAD")) return send_error(conn, 405, "GET", NULL);
    rtmp_push_status_t st[CONFIG_RTMP_MAX];
    int n = rtmp_push_status(st, CONFIG_RTMP_MAX);
    cJSON *doc = cJSON_CreateObject();
    cJSON_AddBoolToObject(doc, "tls", vg_conn_tls_available());
    cJSON_AddBoolToObject(doc, "aac_encoder", aac_enc_available());
    cJSON *arr = cJSON_AddArrayToObject(doc, "push");
    for (int i = 0; arr && i < n; ++i) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "name", st[i].name);
        cJSON_AddStringToObject(o, "state", k_states[st[i].state]);
        cJSON_AddStringToObject(o, "message", st[i].message);
        if (st[i].state == RTMP_PUSH_ERROR) cJSON_AddNumberToObject(o, "retry_in", st[i].retry_in);
        cJSON_AddStringToObject(o, "server", st[i].server);
        cJSON_AddStringToObject(o, "video", st[i].video);
        cJSON_AddStringToObject(o, "audio", st[i].audio);
        cJSON_AddNumberToObject(o, "kbps", st[i].kbps);
        cJSON_AddNumberToObject(o, "bytes", (double)st[i].bytes);
        cJSON_AddNumberToObject(o, "live_s", (double)st[i].live_s);
        cJSON_AddNumberToObject(o, "dropped", st[i].dropped);
        cJSON_AddNumberToObject(o, "reconnects", st[i].reconnects);
        cJSON_AddItemToArray(arr, o);
    }
    return send_json(conn, 200, doc);
}
