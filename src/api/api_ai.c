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
 *   GET /api/v1/ai/images              the pictures the cameras sent with
 *                                      their detections (ai_img.h), by day
 *   GET /api/v1/ai/images/ID           one detection's: what it says
 *   GET /api/v1/ai/images/ID/image     ... its picture, ?kind=target|full
 *   GET /api/v1/ai/summary             a camera's day as tiles (day_sum.h):
 *                                      a tile per person, vehicle, face,
 *                                      plate, loitering, repeats folded
 *   GET /api/v1/ai/frame               a recording's whole picture at a
 *                                      size (Lost things: the moment to
 *                                      draw on)
 *   GET /api/v1/ai/thumb               a recording's picture around a
 *                                      detection (rec_thumb.h), cached
 *   POST /api/v1/ai/faces/search       faces found again by likeness
 *                                      (face_emb.h): of a kept face, or a
 *                                      picture sent (image/jpeg)
 *   GET /api/v1/ai/recorder            the recorder's own detection (recdet.h,
 *                                      Events > Recorder events): what it can
 *                                      look for, its engine's load, per
 *                                      channel how often it looks
 *                                      (target, else the frame, if not said)
 *
 * Reading and writing the camera's settings block this request's thread
 * for seconds (detect.h); the camera is changed only by a PUT.
 * Permissions: cameras for detection and posting a plate, playback for
 * events, stats and plates. */
#define _DEFAULT_SOURCE
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hal_detect.h"
#include "hal_mode.h"
#include "nvr_budget.h"
#include "recdet.h"
#include "yolo.h"

#include "activity.h"
#include "config.h"
#include "day_sum.h"
#include "face_emb.h"
#include "ai_events.h"
#include "ai_img.h"
#include "samples_relay.h"
#include "api_int.h"
#include "cJSON.h"
#include "civetweb.h"
#include "detect.h"
#include "logs.h"
#include "mgmt_models.h"
#include "plate.h"
#include "snap_where.h"

#define EVENTS_MAX 5000
#define FACE_PIC_MAX 1280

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
        *status = send_error(conn, 400, "camera: 1..36", NULL);
        return -1;
    }
    q->cams = cam ? 1ull << (cam - 1) : 0;
    char t[160];
    qvar(conn, "type", t, sizeof t);
    for (char *save = NULL, *tok = strtok_r(t, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        int ty = rec_event_type(tok);
        if ((ty < REC_EV_MOTION || ty > REC_EV_OTHER) && ty != REC_EV_PLATE && ty != REC_EV_ANIMAL && ty != REC_EV_LOITER) {
            *status = send_error(conn, 400, "type: camera event kinds (motion, human, ..., plate)", NULL);
            return -1;
        }
        q->types |= 1u << ty;
    }
    if (qtime(conn, "from", &q->from) < 0 || qtime(conn, "to", &q->to) < 0 || q->to <= q->from) {
        *status = send_error(conn, 400, "from, to: Unix times, from before to", NULL);
        return -1;
    }
    char a[96];
    if (qvar(conn, "area", a, sizeof a) == 0 && a[0]) {
        float x, y, w, h;
        char end;
        /* 0.002 over: the web rounds each figure to 3 decimals, so an area
         * at the right or bottom edge can add up to 1.001; cut to the picture */
        if (sscanf(a, "%f,%f,%f,%f%c", &x, &y, &w, &h, &end) != 4 || !(x >= 0) || !(y >= 0) || !(w > 0) || !(h > 0) ||
            x >= 1 || y >= 1 || x + w > 1.002f || y + h > 1.002f) {
            *status = send_error(conn, 400, "area: x,y,w,h, fractions of the picture", NULL);
            return -1;
        }
        if (x + w > 1) w = 1 - x;
        if (y + h > 1) h = 1 - y;
        q->has_area = 1;
        q->area = (det_box_t){ x, y, w, h };
    }
    return 0;
}

static cJSON *kinds_obj(const unsigned *counts)
{
    cJSON *o = cJSON_CreateObject();
    for (int t = REC_EV_MOTION; t <= REC_EV_OTHER; ++t)
        if (counts[t]) cJSON_AddNumberToObject(o, rec_event_name(t), counts[t]);
    if (counts[REC_EV_PLATE]) cJSON_AddNumberToObject(o, rec_event_name(REC_EV_PLATE), counts[REC_EV_PLATE]);
    if (counts[REC_EV_ANIMAL]) cJSON_AddNumberToObject(o, rec_event_name(REC_EV_ANIMAL), counts[REC_EV_ANIMAL]);
    if (counts[REC_EV_LOITER]) cJSON_AddNumberToObject(o, rec_event_name(REC_EV_LOITER), counts[REC_EV_LOITER]);
    return o;
}

/* An event's pictures in the images share: "image" (the id) and
 * "pictures" (["full", "target", "plate"], those kept). */
static void add_image(cJSON *e, uint64_t id, int pics)
{
    if (!id || !pics) return;
    cJSON_AddNumberToObject(e, "image", (double)id);
    cJSON *p = cJSON_AddArrayToObject(e, "pictures");
    if (pics & AI_PIC_FULL) cJSON_AddItemToArray(p, cJSON_CreateString("full"));
    if (pics & AI_PIC_TARGET) cJSON_AddItemToArray(p, cJSON_CreateString("target"));
    if (pics & AI_PIC_PLATE) cJSON_AddItemToArray(p, cJSON_CreateString("plate"));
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
    /* `feed`: only what the AI Events bar may show (ai_feed), which a user
     * of the live view need not be let read. */
    qvar(conn, "feed", o, sizeof o);
    config_ai_feed_t feed;
    int is_feed = !strcmp(o, "1"), none = 0;
    if (is_feed) {
        vigil_config_t *c = malloc(sizeof *c);
        if (!c) return send_error(conn, 500, "out of memory", NULL);
        config_get(c);
        feed = c->ai_feed;
        free(c);
        none = ai_feed_limit(&feed, &q) < 0;
    }
    ai_sources_t src;
    snap_dirs_t dirs;
    char img[256];
    ai_sources_now(&src, &dirs);
    ai_sources_img(&src, img, sizeof img);
    ai_event_t *ev = malloc((size_t)limit * sizeof *ev);
    if (!ev) return send_error(conn, 500, "out of memory", NULL);
    int n = none ? 0 : ai_events_search(&src, &q, ev, (int)limit);
    cJSON *d = cJSON_CreateObject();
    if (is_feed) {
        cJSON *f = cJSON_AddObjectToObject(d, "feed");
        cJSON_AddStringToObject(f, "cameras", feed.cameras);
        cJSON_AddStringToObject(f, "kinds", feed.kinds);
        cJSON_AddNumberToObject(f, "repeat_s", feed.repeat_s);
    }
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
        if (ev[i].plate[0] && ev[i].plate_unconfirmed) cJSON_AddTrueToObject(e, "unconfirmed");
        add_image(e, ev[i].img, ev[i].img_pics);
        if (ev[i].n_boxes) {
            cJSON_AddNumberToObject(e, "box_count", ev[i].n_boxes);
            cJSON *bs = cJSON_AddArrayToObject(e, "boxes");
            for (int k = 0; k < ev[i].n_boxes && k < AI_EV_BOXES; ++k) {
                det_box_t b;
                det_box_dq(ev[i].box[k], &b);
                cJSON *one = cJSON_CreateArray();
                const float v[4] = { b.x, b.y, b.w, b.h };
                for (int j = 0; j < 4; ++j) cJSON_AddItemToArray(one, cJSON_CreateNumber(round(v[j] * 1000) / 1000));
                cJSON_AddItemToArray(bs, one);
            }
        }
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
    ai_sources_now(&src, NULL);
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
    cJSON *hod = cJSON_AddArrayToObject(d, "hours");
    for (int i = 0; i < 24; ++i) cJSON_AddItemToArray(hod, kinds_obj(st->by_hod[i]));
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

/* The activity grid of a camera over a range (activity.h): kind motion,
 * people, vehicles or all (their sum). */
static int h_heatmap(struct mg_connection *conn)
{
    long cam;
    time_t from, to;
    if (qint(conn, "camera", 0, 1, AI_CAMS, &cam) < 0 || cam < 1) return send_error(conn, 400, "camera: 1..36", NULL);
    if (qtime(conn, "from", &from) < 0 || qtime(conn, "to", &to) < 0 || to <= from)
        return send_error(conn, 400, "from, to: Unix times, from before to", NULL);
    if (to - from > 400 * 86400) return send_error(conn, 400, "from, to: at most 400 days", NULL);
    char k[16];
    /* qvar() clears its buffer, so a missing or empty kind is the documented default here */
    if (qvar(conn, "kind", k, sizeof k) < 0 || !k[0]) snprintf(k, sizeof k, "all");
    int kind = !strcmp(k, "motion") ? DET_GRID_MOTION : !strcmp(k, "people") ? DET_GRID_PEOPLE
             : !strcmp(k, "vehicles") ? DET_GRID_VEHICLES : !strcmp(k, "all") ? -1 : -2;
    if (kind == -2) return send_error(conn, 400, "kind: motion, people, vehicles or all", NULL);
    uint32_t (*g)[ACT_CELLS] = malloc(sizeof(uint32_t) * ACT_KINDS * ACT_CELLS);
    if (!g) return send_error(conn, 500, "out of memory", NULL);
    int kept = activity_sum((int)cam, from, to, g) == 0;
    cJSON *d = cJSON_CreateObject();
    cJSON_AddNumberToObject(d, "camera", cam);
    cJSON_AddNumberToObject(d, "from", (double)from);
    cJSON_AddNumberToObject(d, "to", (double)to);
    cJSON_AddStringToObject(d, "kind", k);
    cJSON_AddNumberToObject(d, "w", ACT_W);
    cJSON_AddNumberToObject(d, "h", ACT_H);
    cJSON_AddBoolToObject(d, "kept", kept);
    double mx = 0;
    cJSON *cells = cJSON_AddArrayToObject(d, "cells");
    for (int i = 0; i < ACT_CELLS; ++i) {
        double v = 0;
        for (int j = 0; j < ACT_KINDS; ++j)
            if (kind < 0 || kind == j) v += g[j][i];
        if (v > mx) mx = v;
        cJSON_AddItemToArray(cells, cJSON_CreateNumber(v));
    }
    cJSON_AddNumberToObject(d, "max", mx);
    free(g);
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
    snap_dirs_t dirs;
    char img[256];
    ai_sources_now(&src, &dirs);
    ai_sources_img(&src, img, sizeof img);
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
        if (pl[i].unconfirmed) cJSON_AddTrueToObject(e, "unconfirmed");
        cJSON_AddBoolToObject(e, "recorded", pl[i].recorded);
        if (pl[i].snapshot[0]) cJSON_AddStringToObject(e, "snapshot", pl[i].snapshot);
        add_image(e, pl[i].img, pl[i].img_pics);
        cJSON_AddItemToArray(a, e);
    }
    free(pl);
    return send_json(conn, 200, d);
}

/* ---- event images --------------------------------------------------------------------------- */

static cJSON *img_json(const ai_img_rec_t *r)
{
    cJSON *e = cJSON_CreateObject();
    cJSON_AddNumberToObject(e, "id", (double)r->id);
    cJSON_AddNumberToObject(e, "time", r->time_ms / 1000.0);
    cJSON_AddNumberToObject(e, "camera", r->cam);
    cJSON_AddStringToObject(e, "kind", ai_kind_name(r->kind));
    cJSON_AddStringToObject(e, "type", rec_event_name(ai_img_rec_type(r->kind)));
    if (r->plate[0]) cJSON_AddStringToObject(e, "plate", r->plate);
    if (r->plate[0] && r->unconfirmed) cJSON_AddTrueToObject(e, "unconfirmed");
    if (r->color >= 0) cJSON_AddStringToObject(e, "plate_color", ai_plate_color(r->color));
    if (r->conf >= 0) cJSON_AddNumberToObject(e, "confidence", r->conf);
    if (r->object[0]) cJSON_AddStringToObject(e, "object", r->object);
    if (r->detect[0]) cJSON_AddStringToObject(e, "detect", r->detect);
    if (r->box.w > 0) {
        cJSON *b = cJSON_AddObjectToObject(e, "box");
        cJSON_AddNumberToObject(b, "x", r->box.x);
        cJSON_AddNumberToObject(b, "y", r->box.y);
        cJSON_AddNumberToObject(b, "w", r->box.w);
        cJSON_AddNumberToObject(b, "h", r->box.h);
    }
    cJSON *p = cJSON_AddObjectToObject(e, "pictures");
    if (r->pics & AI_PIC_FULL) {
        cJSON *f = cJSON_AddObjectToObject(p, "full");
        cJSON_AddNumberToObject(f, "bytes", r->full_len);
        cJSON_AddNumberToObject(f, "width", r->full_w);
        cJSON_AddNumberToObject(f, "height", r->full_h);
    }
    if (r->pics & AI_PIC_TARGET) {
        cJSON *t = cJSON_AddObjectToObject(p, "target");
        cJSON_AddNumberToObject(t, "bytes", r->target_len);
        cJSON_AddNumberToObject(t, "width", r->target_w);
        cJSON_AddNumberToObject(t, "height", r->target_h);
    }
    if (r->pics & AI_PIC_PLATE) {
        cJSON *t = cJSON_AddObjectToObject(p, "plate");
        cJSON_AddNumberToObject(t, "bytes", r->plate_len);
        cJSON_AddNumberToObject(t, "width", r->plate_w);
        cJSON_AddNumberToObject(t, "height", r->plate_h);
    }
    return e;
}

/* The share's root, or an answer saying there is none (-1, *status). */
static int img_root(struct mg_connection *conn, char *root, size_t cap, int *status)
{
    if (ai_img_root(root, cap) == 0) return 0;
    ai_img_status_t st;
    ai_img_status(&st);
    *status = send_error(conn, 503, st.why[0] ? st.why : "no images share", NULL);
    return -1;
}

static int h_images(struct mg_connection *conn)
{
    ai_query_t q;
    int status;
    long limit;
    if (query(conn, &q, &status) < 0) return status;
    if (qint(conn, "limit", 500, 1, EVENTS_MAX, &limit) < 0) return send_error(conn, 400, "limit: 1..5000", NULL);
    char root[256], k[16];
    qvar(conn, "kind", k, sizeof k);
    ai_kind_t kind = k[0] ? ai_kind_of(k) : AI_KIND_NONE;
    if (k[0] && kind == AI_KIND_NONE) return send_error(conn, 400, "kind: plate, human, face or vehicle", NULL);
    if (q.to - q.from > 400 * 86400) return send_error(conn, 400, "from, to: at most 400 days", NULL);
    if (img_root(conn, root, sizeof root, &status) < 0) return status;
    cJSON *d = cJSON_CreateObject();
    cJSON *a = cJSON_AddArrayToObject(d, "images");
    int total = 0;
    /* Day by day from `from`'s, each day's index once. */
    int last = 0;
    for (time_t t = q.from; t < q.to + 86400; t += 3600) {
        int ymd = ai_img_day_of((int64_t)t * 1000);
        if (ymd == last) continue;
        last = ymd;
        ai_img_rec_t *r;
        int n = ai_img_day_read(root, ymd, &r);
        for (int i = 0; i < n; ++i) {
            time_t rt = (time_t)(r[i].time_ms / 1000);
            if (rt < q.from || rt >= q.to) continue;
            if (q.cams && !(q.cams & 1ull << (r[i].cam - 1))) continue;
            if (q.types && !(q.types & 1u << ai_img_rec_type(r[i].kind))) continue;
            if (kind != AI_KIND_NONE && r[i].kind != kind) continue;
            if (total++ < limit) cJSON_AddItemToArray(a, img_json(&r[i]));
        }
        free(r);
    }
    cJSON_AddNumberToObject(d, "total", total);
    return send_json(conn, 200, d);
}

static int (*g_small)(const char *, const uint8_t *, size_t, uint8_t **, size_t *);

void api_set_small(int (*fn)(const char *name, const uint8_t *jpg, size_t len, uint8_t **out, size_t *out_len))
{
    g_small = fn;
}

int api_small(struct mg_connection *conn, const char *name, const uint8_t *jpg, size_t len, uint8_t **out, size_t *out_len)
{
    char v[8];
    qvar(conn, "small", v, sizeof v);
    return g_small && !strcmp(v, "1") ? g_small(name, jpg, len, out, out_len) : -1;
}

int api_send_kept_jpeg(struct mg_connection *conn, const uint8_t *b, size_t len, const char *filename)
{
    char cl[24], disp[96];
    snprintf(cl, sizeof cl, "%zu", len);
    snprintf(disp, sizeof disp, "inline; filename=\"%s\"", filename);
    mg_response_header_start(conn, 200);
    mg_response_header_add(conn, "Content-Type", "image/jpeg", -1);
    mg_response_header_add(conn, "Content-Length", cl, -1);
    mg_response_header_add(conn, "Cache-Control", "private, max-age=3600", -1);
    mg_response_header_add(conn, "Content-Disposition", disp, -1);
    mg_response_header_send(conn);
    if (strcmp(mg_get_request_info(conn)->request_method, "HEAD") != 0) mg_write(conn, b, len);
    return 200;
}

static int h_image(struct mg_connection *conn, uint64_t id, int pic_only)
{
    char root[256];
    int status;
    if (img_root(conn, root, sizeof root, &status) < 0) return status;
    ai_img_rec_t r;
    if (ai_img_get(root, id, &r) < 0) return send_error(conn, 404, "no such detection", NULL);
    if (!pic_only) return send_json(conn, 200, img_json(&r));
    char k[16];
    qvar(conn, "kind", k, sizeof k);
    int pic = !k[0] ? (r.pics & AI_PIC_TARGET ? AI_PIC_TARGET : r.pics & AI_PIC_FULL ? AI_PIC_FULL : AI_PIC_PLATE)
            : !strcmp(k, "full") ? AI_PIC_FULL : !strcmp(k, "target") ? AI_PIC_TARGET
            : !strcmp(k, "plate") ? AI_PIC_PLATE : 0;
    if (!pic) return send_error(conn, 400, "kind: full, target or plate", NULL);
    if (!(r.pics & pic)) return send_error(conn, 404, pic == AI_PIC_FULL ? "no frame kept"
                                                       : pic == AI_PIC_TARGET ? "no target kept" : "no plate kept", NULL);
    const char *what = pic == AI_PIC_FULL ? "full" : pic == AI_PIC_TARGET ? "target" : "plate";
    uint8_t *b, *s;
    size_t got, sn;
    char file[48], name[60];
    snprintf(file, sizeof file, "%llu-%s.jpg", (unsigned long long)id, what);
    /* its length with it: numbers may start again once the pictures were cleared */
    snprintf(name, sizeof name, "%llu-%c-%u", (unsigned long long)id, what[0],
             (unsigned)(pic == AI_PIC_FULL ? r.full_len : pic == AI_PIC_TARGET ? r.target_len : r.plate_len));
    if (api_small(conn, name, NULL, 0, &s, &sn) < 0) {
        if (ai_img_read(root, &r, pic, &b, &got) < 0) return send_error(conn, 404, "the picture is gone", NULL);
        if (api_small(conn, name, b, got, &s, &sn) < 0) s = b, sn = got;
        else free(b);
    }
    /* A kept picture never changes (its id is not reused before its day goes). */
    int rc = api_send_kept_jpeg(conn, s, sn, file);
    free(s);
    return rc;
}

/* ---- the day's summary ------------------------------------------------------------------- */

/* The last summary made, kept a while: paging through a busy day reads
 * its events once, not once a page. */
#define SUM_KEEP_S 20
static struct {
    pthread_mutex_t mu;
    int        cam, gap, n, events, partial;
    time_t     from, to, made;
    day_tile_t *t;
} g_sum = { .mu = PTHREAD_MUTEX_INITIALIZER };

static int (*g_thumb)(int, time_t, const uint8_t *, unsigned char **, size_t *, char *, size_t);
static int (*g_jpeg_dec)(const uint8_t *, size_t, int, int, uint32_t **, int *, int *);
static int (*g_frame)(int, time_t, int, unsigned, unsigned, unsigned char **, size_t *, unsigned *, unsigned *, char *,
                      size_t);

void api_set_frame(int (*fn)(int cam1, time_t t, int within_s, unsigned max_w, unsigned max_h, unsigned char **jpeg,
                             size_t *len, unsigned *w, unsigned *h, char *err, size_t cap))
{
    g_frame = fn;
}

void api_set_jpeg_dec(int (*fn)(const uint8_t *jpg, size_t len, int max_w, int max_h, uint32_t **px, int *w, int *h))
{
    g_jpeg_dec = fn;
}

void api_set_thumb(int (*fn)(int cam1, time_t t, const uint8_t *box, unsigned char **jpeg, size_t *len, char *err,
                             size_t cap))
{
    g_thumb = fn;
}

int api_rec_picture(int cam1, time_t t, unsigned char **jpeg, size_t *len)
{
    char err[128];
    *jpeg = NULL;
    *len = 0;
    return g_thumb ? g_thumb(cam1, t, NULL, jpeg, len, err, sizeof err) : -1;
}

static void box_hex(const uint8_t b[4], char *out, size_t cap)
{
    snprintf(out, cap, "%02x%02x%02x%02x", b[0], b[1], b[2], b[3]);
}

static int h_summary(struct mg_connection *conn)
{
    long cam, gap, offset, limit;
    time_t from, to;
    if (qint(conn, "camera", 0, 1, AI_CAMS, &cam) < 0 || !cam)
        return send_error(conn, 400, "camera: 1..36, one camera", NULL);
    if (qtime(conn, "from", &from) < 0 || qtime(conn, "to", &to) < 0 || to <= from || to - from > 2 * 86400)
        return send_error(conn, 400, "from, to: Unix times, from before to, two days at most", NULL);
    if (qint(conn, "gap", DAY_SUM_GAP_S, 0, 3600, &gap) < 0) return send_error(conn, 400, "gap: 0..3600 s", NULL);
    if (qint(conn, "offset", 0, 0, DAY_SUM_TILES, &offset) < 0 || qint(conn, "limit", 48, 1, 200, &limit) < 0)
        return send_error(conn, 400, "offset: 0..1000, limit: 1..200", NULL);
    pthread_mutex_lock(&g_sum.mu);
    time_t now = time(NULL);
    if (!g_sum.t || g_sum.cam != cam || g_sum.gap != gap || g_sum.from != from || g_sum.to != to ||
        now - g_sum.made >= SUM_KEEP_S || now < g_sum.made) {
        ai_sources_t src;
        snap_dirs_t dirs;
        char img[256];
        ai_sources_now(&src, &dirs);
        ai_sources_img(&src, img, sizeof img);
        ai_query_t q = { from, to, 1ull << (cam - 1), 0, 1, 0, { 0 } };
        for (int t = 1; t < REC_EV_TYPES; ++t)
            if (day_sum_kind(t)) q.types |= 1u << t;
        ai_event_t *ev = malloc(DAY_SUM_EV_MAX * sizeof *ev);
        if (!g_sum.t) g_sum.t = malloc(DAY_SUM_TILES * sizeof *g_sum.t);
        if (!ev || !g_sum.t) {
            free(ev);
            pthread_mutex_unlock(&g_sum.mu);
            return send_error(conn, 500, "out of memory", NULL);
        }
        int n = ai_events_search(&src, &q, ev, DAY_SUM_EV_MAX);
        g_sum.events = n < 0 ? 0 : n;
        g_sum.n = n > 0 ? day_sum_tiles(ev, n < DAY_SUM_EV_MAX ? n : DAY_SUM_EV_MAX, (int)gap, g_sum.t, DAY_SUM_TILES) : 0;
        g_sum.partial = n > DAY_SUM_EV_MAX || g_sum.n == DAY_SUM_TILES;
        free(ev);
        g_sum.cam = (int)cam;
        g_sum.gap = (int)gap;
        g_sum.from = from;
        g_sum.to = to;
        g_sum.made = now;
    }
    cJSON *d = cJSON_CreateObject();
    cJSON_AddNumberToObject(d, "total", g_sum.n);
    cJSON_AddNumberToObject(d, "events", g_sum.events);
    if (g_sum.partial) cJSON_AddTrueToObject(d, "partial");
    cJSON *a = cJSON_AddArrayToObject(d, "tiles");
    for (long i = offset; i < g_sum.n && i < offset + limit; ++i) {
        const day_tile_t *t = &g_sum.t[i];
        cJSON *e = cJSON_CreateObject();
        cJSON_AddNumberToObject(e, "time", (double)t->time);
        cJSON_AddNumberToObject(e, "last", (double)t->last);
        cJSON_AddNumberToObject(e, "camera", t->cam);
        cJSON_AddStringToObject(e, "type", rec_event_name(t->type));
        cJSON_AddNumberToObject(e, "count", t->events);
        cJSON_AddBoolToObject(e, "recorded", t->recorded);
        if (t->plate[0]) cJSON_AddStringToObject(e, "plate", t->plate);
        if (t->has_box) {
            char hx[12];
            box_hex(t->box, hx, sizeof hx);
            cJSON *one = cJSON_AddArrayToObject(e, "box");
            for (int j = 0; j < 4; ++j) cJSON_AddItemToArray(one, cJSON_CreateNumber(round(t->box[j] / 255.0 * 1000) / 1000));
            cJSON_AddStringToObject(e, "box_key", hx);
        }
        /* the picture: the camera's, the snapshot taken, or the recording's */
        add_image(e, t->img, t->img_pics);
        if (t->snapshot[0]) cJSON_AddStringToObject(e, "snapshot", t->snapshot);
        cJSON_AddNumberToObject(e, "picture_time", (double)t->pic_time);
        cJSON_AddItemToArray(a, e);
    }
    pthread_mutex_unlock(&g_sum.mu);
    return send_json(conn, 200, d);
}

static int h_thumb(struct mg_connection *conn)
{
    long cam;
    time_t t;
    if (qint(conn, "camera", 0, 1, AI_CAMS, &cam) < 0 || !cam) return send_error(conn, 400, "camera: 1..36", NULL);
    if (qtime(conn, "time", &t) < 0) return send_error(conn, 400, "time: a Unix time", NULL);
    char bx[16];
    uint8_t box[4];
    unsigned v[4];
    int has = qvar(conn, "box", bx, sizeof bx) == 0 && bx[0];
    if (has) {
        if (strlen(bx) != 8 || sscanf(bx, "%2x%2x%2x%2x", &v[0], &v[1], &v[2], &v[3]) != 4 || !v[2] || !v[3])
            return send_error(conn, 400, "box: 8 hex digits, x y w h of 255", NULL);
        for (int i = 0; i < 4; ++i) box[i] = (uint8_t)v[i];
    }
    if (!g_thumb) return send_error(conn, 503, "no pictures of recordings in this build", NULL);
    unsigned char *j = NULL;
    size_t len = 0;
    char err[160];
    /* -2: recorded, no decoder for it now: worth asking again */
    int rc = g_thumb((int)cam, t, has ? box : NULL, &j, &len, err, sizeof err);
    if (rc < 0) return send_error(conn, rc == -2 ? 503 : 404, err, NULL);
    char cl[24];
    snprintf(cl, sizeof cl, "%zu", len);
    mg_response_header_start(conn, 200);
    mg_response_header_add(conn, "Content-Type", "image/jpeg", -1);
    mg_response_header_add(conn, "Content-Length", cl, -1);
    /* a recorded moment's picture does not change */
    mg_response_header_add(conn, "Cache-Control", "private, max-age=86400", -1);
    mg_response_header_send(conn);
    if (strcmp(mg_get_request_info(conn)->request_method, "HEAD") != 0) mg_write(conn, j, len);
    free(j);
    return 200;
}

/* A recording's whole picture: the first keyframe of the camera's
 * sub-stream (else its main stream) within 10 s of `time`, at most w x h
 * (never larger than it is). */
static int h_frame(struct mg_connection *conn)
{
    long cam, w, hh;
    time_t t;
    if (qint(conn, "camera", 0, 1, AI_CAMS, &cam) < 0 || !cam) return send_error(conn, 400, "camera: 1..36", NULL);
    if (qtime(conn, "time", &t) < 0) return send_error(conn, 400, "time: a Unix time", NULL);
    if (qint(conn, "w", 960, 64, 1920, &w) < 0 || qint(conn, "h", 540, 36, 1080, &hh) < 0)
        return send_error(conn, 400, "w: 64..1920, h: 36..1080", NULL);
    if (!g_frame) return send_error(conn, 503, "no pictures of recordings in this build", NULL);
    unsigned char *j = NULL;
    size_t len = 0;
    unsigned ow = 0, oh = 0;
    char err[160];
    if (g_frame((int)cam, t, 10, (unsigned)w, (unsigned)hh, &j, &len, &ow, &oh, err, sizeof err) < 0)
        return send_error(conn, 404, err, NULL);
    char cl[24];
    snprintf(cl, sizeof cl, "%zu", len);
    mg_response_header_start(conn, 200);
    mg_response_header_add(conn, "Content-Type", "image/jpeg", -1);
    mg_response_header_add(conn, "Content-Length", cl, -1);
    mg_response_header_add(conn, "Cache-Control", "private, max-age=86400", -1);
    mg_response_header_send(conn);
    if (strcmp(mg_get_request_info(conn)->request_method, "HEAD") != 0) mg_write(conn, j, len);
    free(j);
    return 200;
}

/* ---- Face search ------------------------------------------------------------------------- */

#define FACES_MAX 200

static int h_faces(struct mg_connection *conn)
{
    long cam, limit;
    time_t from, to;
    if (qint(conn, "camera", 0, 0, AI_CAMS, &cam) < 0) return send_error(conn, 400, "camera: 1..36", NULL);
    if (qint(conn, "limit", 100, 1, FACES_MAX, &limit) < 0) return send_error(conn, 400, "limit: 1..200", NULL);
    if (qtime(conn, "from", &from) < 0 || qtime(conn, "to", &to) < 0 || to <= from)
        return send_error(conn, 400, "from, to: Unix times, from before to", NULL);
    char mv[16];
    double min = FACE_EMB_MATCH / 1000.0;
    if (qvar(conn, "min", mv, sizeof mv) == 0 && mv[0]) {
        char *end;
        min = strtod(mv, &end);
        if (*end || !(min >= -1) || min > 1) return send_error(conn, 400, "min: a cosine, -1..1 (0.363)", NULL);
    }
    char root[300];
    int kept = face_emb_root(root, sizeof root) == 0;
    /* what to look for: a kept face (its camera and time, JSON), or a
     * picture (image/jpeg) the platform finds the largest face in */
    const char *ct = mg_get_header(conn, "Content-Type");
    int jpeg = ct && !strncmp(ct, "image/jpeg", 10);
    /* a kept face needs the disk it is kept on; a picture's likeness is
     * made all the same, and the search finds none where none is kept */
    if (!kept && !jpeg) return send_error(conn, 503, "no recording disk: no faces kept", NULL);
    int status;
    size_t len;
    char *body = jpeg ? read_body_max(conn, 8u << 20, &len, &status) : read_body(conn, &len, &status);
    if (!body) return status;
    int8_t q[FACE_EMB_DIM];
    if (jpeg) {
        float f[HAL_FACE_EMB];
        char why[96];
        /* no likeness to be made here: refused before the picture is decoded */
        recdet_status_t *rs = calloc(1, sizeof *rs);
        int can = 0;
        if (rs) {
            recdet_status(rs);
            can = rs->face_embed;
            snprintf(why, sizeof why, "%s", rs->kinds ? rs->why_embed : "no face embedding model");
        }
        free(rs);
        if (!can) {
            free(body);
            return send_error(conn, 501, why[0] ? why : "no face embedding model", NULL);
        }
        /* decoded here, by the CPU, at most FACE_PIC_MAX a side: a face in a
         * picture to search by fills much of it, and the platform scales it
         * into its networks' inputs by the pixel */
        uint32_t *px = NULL;
        int pw = 0, ph = 0, rc = -1;
        if (len < 4 || (uint8_t)body[0] != 0xFF || (uint8_t)body[1] != 0xD8 || !g_jpeg_dec ||
            g_jpeg_dec((const uint8_t *)body, len, FACE_PIC_MAX, FACE_PIC_MAX, &px, &pw, &ph) < 0)
            snprintf(why, sizeof why, "not a JPEG this decodes (a baseline JPEG)");
        else
            rc = hal_det_face_embed_pic(px, pw, ph, f, why, sizeof why);
        free(px);
        free(body);
        if (rc < 0) return send_error(conn, strstr(why, "model") ? 501 : 422, why, NULL);
        if (face_emb_quant(f, HAL_FACE_EMB, q) < 0) return send_error(conn, 422, "no likeness in that picture", NULL);
    } else {
        cJSON *d = cJSON_ParseWithLength(body, len);
        free(body);
        const cJSON *c = cJSON_GetObjectItemCaseSensitive(d, "camera"), *t = cJSON_GetObjectItemCaseSensitive(d, "time_ms");
        const cJSON *im = cJSON_GetObjectItemCaseSensitive(d, "image");
        int fc = cJSON_IsNumber(c) ? c->valueint : 0;
        int64_t ft = cJSON_IsNumber(t) ? (int64_t)t->valuedouble : 0;
        int bad = !fc || !ft;
        char ir[256];
        ai_img_rec_t r;
        /* a face event's picture (its id): its camera and time */
        if (cJSON_IsNumber(im) && ai_img_root(ir, sizeof ir) == 0 && ai_img_get(ir, (uint64_t)im->valuedouble, &r) == 0) {
            fc = r.cam;
            ft = r.time_ms;
            bad = 0;
        } else if (cJSON_IsNumber(im)) {
            cJSON_Delete(d);
            return send_error(conn, 404, "no such face picture", NULL);
        }
        cJSON_Delete(d);
        face_emb_t e;
        int ok = !bad && face_emb_find(root, fc, ft, &e) == 0;
        if (bad) return send_error(conn, 400, "{\"image\"} or {\"camera\", \"time_ms\"} of a face found, or an image/jpeg", NULL);
        if (!ok) return send_error(conn, 404, "no likeness kept of that face (no face embedding model then)", NULL);
        memcpy(q, e.v, sizeof q);
    }
    face_hit_t *hits = malloc((size_t)limit * sizeof *hits);
    if (!hits) return send_error(conn, 500, "out of memory", NULL);
    int n = kept ? face_emb_search(root, q, (int)lround(min * 1000), (int64_t)from * 1000, (int64_t)to * 1000,
                                   cam ? 1ull << (cam - 1) : 0, hits, (int)limit)
                 : 0;
    cJSON *d = cJSON_CreateObject();
    cJSON_AddNumberToObject(d, "total", n < 0 ? 0 : n);
    /* no recording disk: nothing kept to search (the likeness was made) */
    cJSON_AddBoolToObject(d, "kept", kept);
    cJSON *a = cJSON_AddArrayToObject(d, "faces");
    /* each face's pictures: the images share's face of that camera and time */
    char img[256];
    int shown = n < 0 ? 0 : n < limit ? n : (int)limit;
    uint64_t *ids = calloc((size_t)(shown ? shown : 1), sizeof *ids);
    int *pics = calloc((size_t)(shown ? shown : 1), sizeof *pics);
    if (ids && pics) face_emb_images(ai_img_root(img, sizeof img) == 0 ? img : NULL, hits, shown, ids, pics);
    for (int i = 0; i < shown; ++i) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddNumberToObject(e, "time", (double)(hits[i].time_ms / 1000));
        cJSON_AddNumberToObject(e, "time_ms", (double)hits[i].time_ms);
        cJSON_AddNumberToObject(e, "camera", hits[i].cam);
        cJSON_AddNumberToObject(e, "similarity", hits[i].cos / 1000.0);
        if (ids && pics) add_image(e, ids[i], pics[i]);
        cJSON_AddItemToArray(a, e);
    }
    free(ids);
    free(pics);
    free(hits);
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

static int h_recorder(struct mg_connection *conn)
{
    recdet_status_t *st = calloc(1, sizeof *st);
    cJSON *o = st ? cJSON_CreateObject() : NULL;
    if (!o) {
        free(st);
        return send_error(conn, 500, "out of memory", NULL);
    }
    recdet_status(st);
    cJSON *k = cJSON_AddArrayToObject(o, "kinds");
    static const char *const names[HAL_DET_KINDS] = { "person", "vehicle", "animal", "plate", "face" };
    for (int i = 0; i < HAL_DET_KINDS; ++i)
        if (st->kinds & (1u << i)) cJSON_AddItemToArray(k, cJSON_CreateString(names[i]));
    /* the network's classes, each with its kind: what cameras[].rec_ignore names */
    cJSON *cl = cJSON_AddArrayToObject(o, "classes");
    for (int i = 0; st->kinds && i < YOLO_CLASSES; ++i) {
        cJSON *e = cJSON_CreateObject();
        int kb = __builtin_ctz(yolo_classes[i].kind | 0x80000000u);
        cJSON_AddStringToObject(e, "name", yolo_classes[i].name);
        cJSON_AddStringToObject(e, "kind", kb < HAL_DET_KINDS ? names[kb] : "");
        cJSON_AddItemToArray(cl, e);
    }
    /* the kinds there is code for and that are not offered now: why */
    if (st->kinds) {
        cJSON *un = cJSON_AddObjectToObject(o, "unavailable");
        char face[96];
        if (!(st->kinds & HAL_DET_FACE)) {
            mgmt_models_face_why(st->why_face, face, sizeof face);
            cJSON_AddStringToObject(un, "face", face);
        }
        /* a kind the Mode in force has no room for: which mode has (nvr_budget.h) */
        char why[NVR_KINDS][96];
        nvr_boot_whys(hal_mem_budget(), why, NVR_KINDS);
        char t[128];
        if (!(st->kinds & HAL_DET_FACE) && why[NVR_K_FACE][0]) {
            snprintf(t, sizeof t, "Faces %s", why[NVR_K_FACE]);
            cJSON_ReplaceItemInObjectCaseSensitive(un, "face", cJSON_CreateString(t));
        }
        if (!(st->kinds & HAL_DET_PLATE)) {
            if (why[NVR_K_PLATE][0]) snprintf(t, sizeof t, "Plates %s", why[NVR_K_PLATE]);
            cJSON_AddStringToObject(un, "plate", why[NVR_K_PLATE][0] ? t : st->why_plate);
        }
        if (!st->face_embed) {
            if (why[NVR_K_EMBED][0]) snprintf(t, sizeof t, "Face search %s", why[NVR_K_EMBED]);
            cJSON_AddStringToObject(un, "face_search", why[NVR_K_EMBED][0] ? t : st->why_embed);
        }
        if (st->mem_kb) {
            cJSON *mm = cJSON_AddObjectToObject(o, "memory");
            cJSON_AddNumberToObject(mm, "total_mb", st->mem_kb / 1024);
            static const char *const part[4] = { "detection", "plates", "faces", "face_search" };
            for (int k = 0; k < 4; ++k) cJSON_AddNumberToObject(mm, part[k], (st->mem_used_kb[k] + 1023) / 1024);
        }
    }
    cJSON_AddBoolToObject(o, "face_search", st->face_embed);
    cJSON_AddNumberToObject(o, "look_us", st->look_us);
    if (st->kinds & HAL_DET_FACE) cJSON_AddNumberToObject(o, "face_us", st->face_us);
    if (st->kinds & HAL_DET_PLATE) cJSON_AddNumberToObject(o, "plate_us", st->plate_us);
    cJSON_AddNumberToObject(o, "planned_pct", st->planned_pct);
    cJSON_AddNumberToObject(o, "planned_min_pct", st->planned_min_pct);
    cJSON_AddNumberToObject(o, "actual_pct", st->actual_pct);
    cJSON_AddNumberToObject(o, "room_normal", st->room_normal);
    cJSON_AddNumberToObject(o, "looks", (double)st->looks);
    cJSON_AddNumberToObject(o, "behind", (double)st->behind);
    if (st->kinds) {
        cJSON *g = cJSON_AddObjectToObject(o, "gate");
        cJSON_AddNumberToObject(g, "pictures", (double)st->gate_pictures);
        cJSON_AddNumberToObject(g, "skipped", (double)st->gate_skipped);
        cJSON_AddStringToObject(g, "measure", st->measure);
        cJSON_AddNumberToObject(g, "measured", (double)st->measured);
        cJSON_AddNumberToObject(g, "measure_us", st->measure_us);
    }
    cJSON *a = cJSON_AddArrayToObject(o, "channels");
    for (int ch = 0; st->kinds && ch < CHANNEL_MAX; ++ch) {
        const recdet_ch_t *c = &st->ch[ch];
        cJSON *e = cJSON_CreateObject();
        cJSON_AddNumberToObject(e, "channel", ch + 1);
        cJSON *ek = cJSON_AddArrayToObject(e, "kinds");
        for (int i = 0; i < HAL_DET_KINDS; ++i)
            if (c->kinds & (1u << i)) cJSON_AddItemToArray(ek, cJSON_CreateString(names[i]));
        static const char *const rates[RECDET_RATES] = { "off", "low", "normal", "high" };
        cJSON_AddStringToObject(e, "rate", rates[c->rate > 0 && c->rate < RECDET_RATES ? c->rate : 0]);
        cJSON_AddBoolToObject(e, "looking", c->looking);
        if (st->kinds & HAL_DET_PLATE) {
            cJSON_AddBoolToObject(e, "plates", c->plates);
            if (c->plates) {
                cJSON_AddNumberToObject(e, "plate_keys", c->keys_read);
                cJSON_AddNumberToObject(e, "plate_keys_missed", c->keys_missed);
                cJSON_AddNumberToObject(e, "plate_keys_unused", c->keys_unused);
                cJSON_AddNumberToObject(e, "plate_key_wait_ms", c->key_wait_ms);
            }
        }
        cJSON_AddNumberToObject(e, "want_per_s", c->want_ps);
        cJSON_AddNumberToObject(e, "got_per_s", round(c->got_ps * 10) / 10);
        if (c->kinds & HAL_DET_FACE) cJSON_AddNumberToObject(e, "faces", c->faces);
        if (c->why[0]) cJSON_AddStringToObject(e, "why", c->why);
        if (c->gate_pictures) {
            static const char *const by[] = { "none", "alarms", "motion" };
            cJSON *g = cJSON_AddObjectToObject(e, "gate");
            cJSON_AddStringToObject(g, "by", by[c->gate_by >= 0 && c->gate_by < 3 ? c->gate_by : 0]);
            cJSON_AddBoolToObject(g, "alarm", c->alarm);
            cJSON_AddNumberToObject(g, "pictures", (double)c->gate_pictures);
            cJSON_AddNumberToObject(g, "skipped", (double)c->gate_skipped);
            cJSON *l = cJSON_AddObjectToObject(g, "looked");
            static const char *const why[] = { "ungated", "alarm", "moving", "forced" };
            for (int i = 0; i < 4; ++i) cJSON_AddNumberToObject(l, why[i], (double)c->gate_looked[i]);
            cJSON_AddNumberToObject(g, "active", (double)c->gate_active);
        }
        cJSON_AddItemToArray(a, e);
    }
    free(st);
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
    if (!strcmp(uri, "/api/v1/samples")) {
        if (!get) return method_not_allowed(conn, "GET, HEAD");
        char *t = samples_relay_status_json();
        cJSON *o = t ? cJSON_Parse(t) : NULL;
        free(t);
        return o ? send_json(conn, 200, o) : send_error(conn, 500, "out of memory", NULL);
    }
    if (!strcmp(uri, "/api/v1/ai/events")) return get ? h_events(conn) : method_not_allowed(conn, "GET, HEAD");
    if (!strcmp(uri, "/api/v1/ai/stats")) return get ? h_stats(conn) : method_not_allowed(conn, "GET, HEAD");
    if (!strcmp(uri, "/api/v1/ai/heatmap")) return get ? h_heatmap(conn) : method_not_allowed(conn, "GET, HEAD");
    if (!strcmp(uri, "/api/v1/ai/faces/search"))
        return !strcmp(method, "POST") ? h_faces(conn) : method_not_allowed(conn, "POST");
    if (!strcmp(uri, "/api/v1/ai/summary")) return get ? h_summary(conn) : method_not_allowed(conn, "GET, HEAD");
    if (!strcmp(uri, "/api/v1/ai/thumb")) return get ? h_thumb(conn) : method_not_allowed(conn, "GET, HEAD");
    if (!strcmp(uri, "/api/v1/ai/frame")) return get ? h_frame(conn) : method_not_allowed(conn, "GET, HEAD");
    if (!strcmp(uri, "/api/v1/ai/recorder")) return get ? h_recorder(conn) : method_not_allowed(conn, "GET, HEAD");
    if (!strcmp(uri, "/api/v1/ai/plates")) return get ? h_plates(conn) : method_not_allowed(conn, "GET, HEAD");
    if (!strcmp(uri, "/api/v1/ai/images")) return get ? h_images(conn) : method_not_allowed(conn, "GET, HEAD");
    unsigned long long id;
    if (sscanf(uri, "/api/v1/ai/images/%llu%n", &id, &used) == 1 && used) {
        const char *rest = uri + used;
        if (*rest && strcmp(rest, "/image")) return 0;
        if (!get) return method_not_allowed(conn, "GET, HEAD");
        if (ai_img_id_day(id) < 19700101 || ai_img_id_day(id) > 99991231) return send_error(conn, 404, "no such detection", NULL);
        return h_image(conn, id, *rest != 0);
    }
    if (sscanf(uri, "/api/v1/channels/%d/plates%n", &ch, &used) == 1 && used && !uri[used]) {
        if (strcmp(method, "POST")) return method_not_allowed(conn, "POST");
        if (ch < 1 || ch > CHANNEL_MAX) return send_error(conn, 404, "no such channel", NULL);
        return plate_post(conn, ch);
    }
    return 0;
}
