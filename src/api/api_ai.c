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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hal_detect.h"
#include "recdet.h"
#include "yolo.h"

#include "activity.h"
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
        if ((ty < REC_EV_MOTION || ty > REC_EV_OTHER) && ty != REC_EV_PLATE && ty != REC_EV_ANIMAL) {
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
    return o;
}

/* An event's pictures in the images share: "image" (the id) and
 * "pictures" (["full", "target"]). */
static void add_image(cJSON *e, uint64_t id, int pics)
{
    if (!id || !pics) return;
    cJSON_AddNumberToObject(e, "image", (double)id);
    cJSON *p = cJSON_AddArrayToObject(e, "pictures");
    if (pics & AI_PIC_FULL) cJSON_AddItemToArray(p, cJSON_CreateString("full"));
    if (pics & AI_PIC_TARGET) cJSON_AddItemToArray(p, cJSON_CreateString("target"));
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
    snap_dirs_t dirs;
    char img[256];
    ai_sources_now(&src, &dirs);
    ai_sources_img(&src, img, sizeof img);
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
    char k[16] = "all";
    qvar(conn, "kind", k, sizeof k);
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
    int pic = !k[0] ? (r.pics & AI_PIC_TARGET ? AI_PIC_TARGET : AI_PIC_FULL)
            : !strcmp(k, "full") ? AI_PIC_FULL : !strcmp(k, "target") ? AI_PIC_TARGET : 0;
    if (!pic) return send_error(conn, 400, "kind: full or target", NULL);
    if (!(r.pics & pic)) return send_error(conn, 404, pic == AI_PIC_FULL ? "no frame kept" : "no target kept", NULL);
    char path[400];
    if (ai_img_path(root, id, pic, path, sizeof path) < 0) return send_error(conn, 404, "no such picture", NULL);
    FILE *f = fopen(path, "rb");
    if (!f) return send_error(conn, 404, "the picture is gone", NULL);
    uint32_t want = pic == AI_PIC_FULL ? r.full_len : r.target_len;
    unsigned char *b = want && want <= AI_PUSH_IMG_MAX ? malloc(want) : NULL;
    size_t got = b ? fread(b, 1, want, f) : 0;
    fclose(f);
    if (!b || got != want) {
        free(b);
        return send_error(conn, 500, "cannot read the picture", NULL);
    }
    char cl[24], disp[96];
    snprintf(cl, sizeof cl, "%zu", got);
    snprintf(disp, sizeof disp, "inline; filename=\"%llu-%s.jpg\"", (unsigned long long)id,
             pic == AI_PIC_FULL ? "full" : "target");
    mg_response_header_start(conn, 200);
    mg_response_header_add(conn, "Content-Type", "image/jpeg", -1);
    mg_response_header_add(conn, "Content-Length", cl, -1);
    /* A kept picture never changes (its id is not reused before its day goes). */
    mg_response_header_add(conn, "Cache-Control", "private, max-age=3600", -1);
    mg_response_header_add(conn, "Content-Disposition", disp, -1);
    mg_response_header_send(conn);
    if (strcmp(mg_get_request_info(conn)->request_method, "HEAD") != 0) mg_write(conn, b, got);
    free(b);
    return 200;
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
        if (!(st->kinds & HAL_DET_PLATE)) cJSON_AddStringToObject(un, "plate", st->why_plate);
    }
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
