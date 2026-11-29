/* SPDX-License-Identifier: GPL-3.0-or-later */
/* api_ai.c — the AI page's endpoints (docs/api.md, Detection and AI):
 *
 *   GET /api/v1/channels/N/detection   what the camera detects and how it
 *                                      is set, read from it now
 *                                      (?cached=1: what was read last)
 *   PUT /api/v1/channels/N/detection   {"settings": {...}} written to the
 *                                      camera, then read back
 *   GET /api/v1/ai/events              detections found again: the store's
 *                                      event log, the alarm log, pictures
 *   GET /api/v1/ai/stats               counts per hour or day, camera, kind
 *   GET /api/v1/ai/plates              licence plates found again by their
 *                                      text (look-alikes, case, spaces)
 *   POST /api/v1/channels/N/plates     a plate read by the camera, from
 *                                      another reader (plate.h, origin api)
 *
 * Reading and writing the camera's settings block this request's thread
 * for seconds (detect.h); the camera is changed only by a PUT.
 * Permissions: cameras for detection and posting a plate, playback for
 * events, stats and plates. */
#define _DEFAULT_SOURCE
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ai_events.h"
#include "api_int.h"
#include "cJSON.h"
#include "civetweb.h"
#include "detect.h"
#include "logs.h"
#include "plate.h"

#define EVENTS_MAX 5000

static int qvar(const struct mg_connection *conn, const char *name, char *out, size_t cap)
{
    const char *q = mg_get_request_info(conn)->query_string;
    out[0] = 0;
    return q && mg_get_var(q, strlen(q), name, out, cap) >= 0 ? 0 : -1;
}

static int qint(const struct mg_connection *conn, const char *name, long def, long lo, long hi, long *out)
{
    char v[24], *end;
    *out = def;
    if (qvar(conn, name, v, sizeof v) < 0 || !v[0]) return 0;
    long n = strtol(v, &end, 10);
    if (*end || n < lo || n > hi) return -1;
    *out = n;
    return 0;
}

static int qtime(const struct mg_connection *conn, const char *name, time_t *t)
{
    char v[40], *end;
    if (qvar(conn, name, v, sizeof v) < 0 || !v[0]) return -1;
    double d = strtod(v, &end);
    if (*end || !(d >= 0) || d > 4e12) return -1;
    *t = (time_t)d;
    return 0;
}

/* ---- detection ------------------------------------------------------------------------------ */

static int det_get(struct mg_connection *conn, int ch)
{
    char c[8];
    qvar(conn, "cached", c, sizeof c);
    det_info_t i;
    if (c[0] == '1' || !strcmp(c, "true")) det_poll(ch - 1, &i);
    else det_read(ch - 1, &i);
    return send_json(conn, 200, det_info_json(ch, &i));
}

static int det_put(struct mg_connection *conn, int ch)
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
    const cJSON *set = cJSON_GetObjectItemCaseSensitive(doc, "settings");
    if (!set) set = doc;
    /* What is not said stays as the camera has it now. */
    det_info_t cur;
    det_read(ch - 1, &cur);
    if (cur.state != DET_READY) {
        cJSON_Delete(doc);
        int st = cur.state == DET_OFF ? 404 : cur.state == DET_NONE ? 409 : 502;
        return send_error(conn, st, cur.error[0] ? cur.error : "the camera cannot be read", NULL);
    }
    det_set_t want = cur.set;
    char why[160];
    if (det_set_from_json(set, &cur.caps, &want, why, sizeof why) < 0) {
        cJSON_Delete(doc);
        return send_error(conn, 400, why, NULL);
    }
    cJSON_Delete(doc);
    det_set_t chk = want;
    if (det_check(&cur.caps, &cur.set, &chk, why, sizeof why) < 0) return send_error(conn, 400, why, NULL);
    det_info_t out;
    int rc = det_write(ch - 1, &want, &out);
    if (rc == -2) return send_error(conn, 404, "no such channel", NULL);
    if (rc < 0) return send_error(conn, 502, out.error[0] ? out.error : "the camera refused the settings", NULL);
    return send_json(conn, 200, det_info_json(ch, &out));
}

/* ---- events and statistics ------------------------------------------------------------------ */

/* camera (0 every), type ("motion,human": REC_EV_* bits), from, to. 0, or a 400 sent. */
static int query(struct mg_connection *conn, ai_query_t *q, int *status)
{
    memset(q, 0, sizeof *q);
    long cam;
    if (qint(conn, "camera", 0, 0, AI_CAMS, &cam) < 0) {
        *status = send_error(conn, 400, "camera: 1..16", NULL);
        return -1;
    }
    q->cams = cam ? 1u << (cam - 1) : 0;
    char t[160];
    qvar(conn, "type", t, sizeof t);
    for (char *save = NULL, *tok = strtok_r(t, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        int ty = rec_event_type(tok);
        if ((ty < REC_EV_MOTION || ty > REC_EV_OTHER) && ty != REC_EV_PLATE) {
            *status = send_error(conn, 400, "type: camera event kinds (motion, human, ..., plate)", NULL);
            return -1;
        }
        q->types |= 1u << ty;
    }
    if (qtime(conn, "from", &q->from) < 0 || qtime(conn, "to", &q->to) < 0 || q->to <= q->from) {
        *status = send_error(conn, 400, "from, to: Unix times, from before to", NULL);
        return -1;
    }
    return 0;
}

static cJSON *kinds_obj(const unsigned *counts)
{
    cJSON *o = cJSON_CreateObject();
    for (int t = REC_EV_MOTION; t <= REC_EV_OTHER; ++t)
        if (counts[t]) cJSON_AddNumberToObject(o, rec_event_name(t), counts[t]);
    if (counts[REC_EV_PLATE]) cJSON_AddNumberToObject(o, rec_event_name(REC_EV_PLATE), counts[REC_EV_PLATE]);
    return o;
}

static int h_events(struct mg_connection *conn)
{
    ai_query_t q;
    int status;
    long limit;
    if (query(conn, &q, &status) < 0) return status;
    if (qint(conn, "limit", 500, 1, EVENTS_MAX, &limit) < 0)
        return send_error(conn, 400, "limit: 1..5000", NULL);
    char o[8];
    qvar(conn, "order", o, sizeof o);
    q.oldest_first = !strcmp(o, "asc");
    ai_sources_t src;
    char dir[256];
    ai_sources_now(&src, dir, sizeof dir);
    ai_event_t *ev = malloc((size_t)limit * sizeof *ev);
    if (!ev) return send_error(conn, 500, "out of memory", NULL);
    int n = ai_events_search(&src, &q, ev, (int)limit);
    cJSON *d = cJSON_CreateObject();
    cJSON_AddNumberToObject(d, "total", n < 0 ? 0 : n);
    cJSON *a = cJSON_AddArrayToObject(d, "events");
    for (int i = 0; i < n && i < limit; ++i) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddNumberToObject(e, "time", (double)ev[i].time);
        cJSON_AddNumberToObject(e, "duration", ev[i].dur_ms / 1000.0);
        cJSON_AddNumberToObject(e, "camera", ev[i].cam);
        cJSON_AddStringToObject(e, "type", rec_event_name(ev[i].type));
        cJSON_AddBoolToObject(e, "recorded", ev[i].recorded);
        cJSON_AddStringToObject(e, "source", ev[i].from_log ? "alarm_log" : "store");
        if (ev[i].snapshot[0]) cJSON_AddStringToObject(e, "snapshot", ev[i].snapshot);
        if (ev[i].plate[0]) cJSON_AddStringToObject(e, "plate", ev[i].plate);
        cJSON_AddItemToArray(a, e);
    }
    free(ev);
    return send_json(conn, 200, d);
}

static int h_stats(struct mg_connection *conn)
{
    ai_query_t q;
    int status;
    if (query(conn, &q, &status) < 0) return status;
    char b[8];
    qvar(conn, "bucket", b, sizeof b);
    int bucket = !b[0] || !strcmp(b, "day") ? 86400 : !strcmp(b, "hour") ? 3600 : 0;
    if (!bucket) return send_error(conn, 400, "bucket: hour or day", NULL);
    ai_stats_t *st = malloc(sizeof *st);
    if (!st) return send_error(conn, 500, "out of memory", NULL);
    if (ai_stats_init(st, q.from, q.to, bucket) < 0) {
        free(st);
        return send_error(conn, 400, "from, to: a range", NULL);
    }
    ai_sources_t src;
    ai_sources_now(&src, NULL, 0);
    ai_stats_collect(&src, &q, st);
    cJSON *d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "bucket", bucket == 3600 ? "hour" : "day");
    cJSON_AddNumberToObject(d, "from", (double)st->start[0]);
    cJSON_AddNumberToObject(d, "to", (double)st->start[st->n_buckets]);
    cJSON_AddNumberToObject(d, "events", st->events);
    cJSON_AddItemToObject(d, "totals", kinds_obj(st->total));
    cJSON_AddNumberToObject(d, "people", st->total[REC_EV_HUMAN] + st->total[REC_EV_FACE]);
    cJSON_AddNumberToObject(d, "vehicles", st->total[REC_EV_VEHICLE]);
    cJSON_AddNumberToObject(d, "plates", st->total[REC_EV_PLATE]);
    cJSON *bs = cJSON_AddArrayToObject(d, "buckets");
    for (int i = 0; i < st->n_buckets; ++i) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "start", (double)st->start[i]);
        cJSON_AddItemToObject(o, "counts", kinds_obj(st->by_bucket[i]));
        cJSON_AddItemToArray(bs, o);
    }
    cJSON *cs = cJSON_AddArrayToObject(d, "cameras");
    for (int c = 1; c <= AI_CAMS; ++c) {
        unsigned sum = 0;
        for (int t = 0; t < REC_EV_TYPES; ++t) sum += st->by_cam[c][t];
        if (!sum) continue;
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "camera", c);
        cJSON_AddItemToObject(o, "counts", kinds_obj(st->by_cam[c]));
        cJSON_AddItemToArray(cs, o);
    }
    free(st);
    return send_json(conn, 200, d);
}

/* ---- licence plates ------------------------------------------------------------------------- */

static int h_plates(struct mg_connection *conn)
{
    ai_query_t q;
    int status;
    long limit;
    if (query(conn, &q, &status) < 0) return status;
    if (qint(conn, "limit", 500, 1, EVENTS_MAX, &limit) < 0) return send_error(conn, 400, "limit: 1..5000", NULL);
    char o[8], match[96];
    qvar(conn, "order", o, sizeof o);
    q.oldest_first = !strcmp(o, "asc");
    if (qvar(conn, "plate", match, sizeof match) == 0 && strlen(match) >= sizeof match - 1)
        return send_error(conn, 400, "plate: at most 94 bytes", NULL);
    ai_sources_t src;
    char dir[256];
    ai_sources_now(&src, dir, sizeof dir);
    ai_plate_t *pl = malloc((size_t)limit * sizeof *pl);
    if (!pl) return send_error(conn, 500, "out of memory", NULL);
    int n = ai_plates_search(&src, &q, match, pl, (int)limit);
    cJSON *d = cJSON_CreateObject();
    cJSON_AddNumberToObject(d, "total", n < 0 ? 0 : n);
    cJSON *a = cJSON_AddArrayToObject(d, "plates");
    for (int i = 0; i < n && i < limit; ++i) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddNumberToObject(e, "time", (double)pl[i].time);
        cJSON_AddNumberToObject(e, "camera", pl[i].cam);
        cJSON_AddStringToObject(e, "plate", pl[i].text);
        if (pl[i].country[0]) cJSON_AddStringToObject(e, "country", pl[i].country);
        if (pl[i].kind[0]) cJSON_AddStringToObject(e, "kind", pl[i].kind);
        if (pl[i].conf >= 0) cJSON_AddNumberToObject(e, "confidence", pl[i].conf);
        cJSON_AddBoolToObject(e, "recorded", pl[i].recorded);
        if (pl[i].snapshot[0]) cJSON_AddStringToObject(e, "snapshot", pl[i].snapshot);
        cJSON_AddItemToArray(a, e);
    }
    free(pl);
    return send_json(conn, 200, d);
}

static void json_str(const cJSON *d, const char *key, char *out, size_t cap)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(d, key);
    out[0] = 0;
    if (cJSON_IsString(v) && v->valuestring) plate_clean(v->valuestring, strlen(v->valuestring), out, cap);
}

static int plate_post(struct mg_connection *conn, int ch)
{
    int status;
    size_t len;
    char *body = read_body(conn, &len, &status);
    if (!body) return status;
    cJSON *d = cJSON_ParseWithLength(body, len);
    free(body);
    if (!cJSON_IsObject(d)) {
        cJSON_Delete(d);
        return send_error(conn, 400, "the body is not a JSON object", NULL);
    }
    plate_t p;
    memset(&p, 0, sizeof p);
    p.ch = ch - 1;
    p.src = PLATE_SRC_API;
    p.conf = -1;
    json_str(d, "plate", p.text, sizeof p.text);
    json_str(d, "country", p.country, sizeof p.country);
    json_str(d, "kind", p.kind, sizeof p.kind);
    json_str(d, "object", p.object, sizeof p.object);
    const cJSON *c = cJSON_GetObjectItemCaseSensitive(d, "confidence");
    if (cJSON_IsNumber(c) && c->valuedouble >= 0 && c->valuedouble <= 100) p.conf = (int)(c->valuedouble + 0.5);
    cJSON_Delete(d);
    if (!p.text[0]) return send_error(conn, 400, "plate: the plate's text", NULL);
    int rc = plate_report(&p);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "plate", p.text);
    cJSON_AddBoolToObject(o, "new", rc == 1);
    return send_json(conn, 200, o);
}

int api_ai_request(struct mg_connection *conn, const char *uri, const char *method)
{
    int get = !strcmp(method, "GET") || !strcmp(method, "HEAD");
    int ch, used = 0;
    if (sscanf(uri, "/api/v1/channels/%d/detection%n", &ch, &used) == 1 && used && !uri[used]) {
        if (ch < 1 || ch > DET_CH_MAX) return send_error(conn, 404, "no such channel", NULL);
        if (get) return det_get(conn, ch);
        if (!strcmp(method, "PUT")) return det_put(conn, ch);
        return method_not_allowed(conn, "GET, HEAD, PUT");
    }
    if (!strcmp(uri, "/api/v1/ai/events")) return get ? h_events(conn) : method_not_allowed(conn, "GET, HEAD");
    if (!strcmp(uri, "/api/v1/ai/stats")) return get ? h_stats(conn) : method_not_allowed(conn, "GET, HEAD");
    if (!strcmp(uri, "/api/v1/ai/plates")) return get ? h_plates(conn) : method_not_allowed(conn, "GET, HEAD");
    if (sscanf(uri, "/api/v1/channels/%d/plates%n", &ch, &used) == 1 && used && !uri[used]) {
        if (strcmp(method, "POST")) return method_not_allowed(conn, "POST");
        if (ch < 1 || ch > CHANNEL_MAX) return send_error(conn, 404, "no such channel", NULL);
        return plate_post(conn, ch);
    }
    return 0;
}
