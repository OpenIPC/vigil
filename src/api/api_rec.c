/* SPDX-License-Identifier: GPL-3.0-or-later */
/* api_rec.c — the recordings (docs/api.md "Recordings", docs/recording.md):
 *
 *   GET    /api/v1/record/status        the pools: state, sizes, oldest video, rebuild; per
 *                                        target and per group; the event images' share
 *   GET    /api/v1/record/depth         the days the disks keep at today's rates (rec_depth.h)
 *   GET    /api/v1/record/days          days of a month with video
 *   GET    /api/v1/record/spans         recorded spans of a range, with their events
 *   GET    /api/v1/record/segments      the segments (record.block: vendors' files) of a range
 *   GET    /api/v1/record/events        events of a range
 *   GET    /api/v1/record/init          the MSE init segment at a time
 *   GET    /api/v1/record/fragments     MSE fragments from a time, re-based
 *   GET    /api/v1/record/export.mp4    a range as one fragmented MP4
 *   GET    /api/v1/record/export.zip    several ranges, an MP4 each, in one archive
 *   GET    /api/v1/record/timelapse     what a time-lapse of a range would be
 *   GET    /api/v1/record/timelapse.mp4 ... and it (lapse.h)
 *   DELETE /api/v1/record/recordings    free the chunks inside a range (storage)
 *   POST   /api/v1/record/takeover      record into another recorder's pool (storage;
 *                                        ?target= one target)
 *   POST   /api/v1/record/lost          when did a thing go: a search over a camera's
 *                                        recording for a box drawn on it (lost_job.h)
 *   GET    /api/v1/record/lost          the search: how far, the changes found
 *   DELETE /api/v1/record/lost          stop it
 *
 * Times are Unix seconds (decimals allowed), cameras 1-based, stream
 * main (default) or sub. Reads only: the writer thread is told what to
 * free or take over and does it (rec_store.h).
 */
#define _DEFAULT_SOURCE
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "civetweb.h"
#include "cJSON.h"

#include "ai_img.h"
#include "api_int.h"
#include "aspect.h"
#include "bak_jobs.h"
#include "bak_rec.h"
#include "channel.h"
#include "hal.h"
#include "lapse.h"
#include "logs.h"
#include "lost_job.h"
#include "mp4.h"
#include "nvr_budget.h"
#include "rec_depth.h"
#include "rec_read.h"
#include "rec_store.h"
#include "sps.h"
#include "zip_out.h"

#define PLAN_MAX   400000               /* fragments in one export: days of a camera */
#define RANGES_MAX 256                  /* ranges joined in one export */
#define FRAGS_MAX  64                   /* fragments in one MSE request */

static int qvar(const struct mg_connection *conn, const char *name, char *out, size_t cap)
{
    const char *q = mg_get_request_info(conn)->query_string;
    out[0] = 0;
    return q && mg_get_var(q, strlen(q), name, out, cap) >= 0 ? 0 : -1;
}

/* A time: Unix seconds, decimals allowed. */
static int qtime(const struct mg_connection *conn, const char *name, uint64_t *us)
{
    char v[40], *end;
    if (qvar(conn, name, v, sizeof v) < 0 || !v[0]) return -1;
    double d = strtod(v, &end);
    if (*end || !(d >= 0) || d > 4e12) return -1;
    *us = (uint64_t)llround(d * 1e6);
    return 0;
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

/* camera (required) and stream: 0 or a 400 answered. auto (REC_AUTO,
 * where `auto_ok`): what a player of several cameras plays, the
 * sub-stream where it has video, else the main one (rec_q_auto). */
static int cam_stream_x(struct mg_connection *conn, int *cam, int *stream, int *status, int auto_ok)
{
    long c;
    if (qint(conn, "camera", 0, 1, REC_CAMS, &c) < 0 || !c) {
        *status = send_error(conn, 400, "camera: 1..36 required", NULL);
        return -1;
    }
    char s[8];
    qvar(conn, "stream", s, sizeof s);
    if (!s[0] || !strcmp(s, "main") || !strcmp(s, "0")) *stream = 0;
    else if (!strcmp(s, "sub") || !strcmp(s, "1")) *stream = 1;
    else if (auto_ok && !strcmp(s, "auto")) *stream = REC_AUTO;
    else {
        *status = send_error(conn, 400, auto_ok ? "stream: main, sub or auto" : "stream: main or sub", NULL);
        return -1;
    }
    *cam = (int)c;
    return 0;
}

static int cam_stream(struct mg_connection *conn, int *cam, int *stream, int *status)
{
    return cam_stream_x(conn, cam, stream, status, 0);
}

static const char *stream_name(int s) { return s == REC_AUTO ? "auto" : s ? "sub" : "main"; }

static double secs(uint64_t us) { return (double)(us / 1000) / 1000.0; }

static rec_pool_t *pool_or_503(struct mg_connection *conn, int *status)
{
    rec_store_status_t st;
    rec_store_status(&st);
    if (st.state == RP_READY || st.state == RP_READONLY || st.state == RP_OFFLINE) return rec_store_pool();
    *status = send_error(conn, 503, st.state == RP_OFF ? "not recording: record.path is empty"
                                    : st.why[0] ? st.why : "the recording pool is not mounted", NULL);
    return NULL;
}

static const char *state_name(rec_pstate_t s)
{
    switch (s) {
    case RP_READY: return "ready";
    case RP_WAITING: return "waiting";
    case RP_READONLY: return "read-only";
    case RP_ERROR: return "error";
    case RP_OFFLINE: return "offline";
    default: return "off";
    }
}

/* A camera's stream in the pool: its video's span, the days that span
 * covers, its chunks and bytes. */
static void cam_json(cJSON *o, const rec_store_cam_t *c)
{
    if (c->chunks) {
        cJSON_AddNumberToObject(o, "oldest", secs(c->oldest_us));
        cJSON_AddNumberToObject(o, "newest", secs(c->newest_us));
        cJSON_AddNumberToObject(o, "days", round((double)(c->newest_us - c->oldest_us) / 864e6) / 100);
    }
    cJSON_AddNumberToObject(o, "chunks", c->chunks);
    cJSON_AddNumberToObject(o, "bytes", (double)c->bytes);
    cJSON_AddNumberToObject(o, "dropped", (double)c->dropped);
}

/* A stream kind, every camera's: its chunks, bytes, write rate, the span
 * of its video, and how many days the pool would keep at that rate (its
 * share of the pool when it is split; else the whole pool at the total
 * rate, as days_kept). */
static void kind_json(cJSON *o, const rec_store_status_t *st, int s)
{
    const rec_store_kind_t *k = &st->kind[s];
    cJSON_AddNumberToObject(o, "chunks", k->chunks);
    cJSON_AddNumberToObject(o, "bytes", (double)k->bytes);
    cJSON_AddNumberToObject(o, "write_kbps", (double)k->rate * 8 / 1000);
    cJSON_AddNumberToObject(o, "dropped", (double)k->dropped);
    if (k->chunks) {
        cJSON_AddNumberToObject(o, "oldest", secs(k->oldest_us));
        cJSON_AddNumberToObject(o, "newest", secs(k->newest_us));
    }
    double room = (double)st->size_bytes;
    if (st->sub_share && st->kind[!s].rate) room = room * (s ? st->sub_share : 100 - st->sub_share) / 100;
    unsigned rate = st->sub_share ? k->rate : st->rate;
    if (k->rate && rate) cJSON_AddNumberToObject(o, "days_kept", round(room / rate / 864.0) / 100);
}

static const char *role_name(int r)
{
    return r == REC_ROLE_REDUNDANT ? "redundant" : r == REC_ROLE_READONLY ? "read-only" : "record";
}

static cJSON *cam_list(uint64_t bits)
{
    cJSON *a = cJSON_CreateArray();
    for (int c = 0; c < REC_CAMS; ++c)
        if (bits >> c & 1) cJSON_AddItemToArray(a, cJSON_CreateNumber(c + 1));
    return a;
}

/* Each target and each group (docs/api.md, "Several targets"). */
static void targets_json(cJSON *d)
{
    rec_target_status_t *ts = calloc(REC_TARGETS, sizeof *ts);
    rec_group_status_t gs[REC_GROUPS];
    if (!ts) return;
    int nt = rec_store_targets(ts, REC_TARGETS), ng = rec_store_groups(gs, REC_GROUPS);
    cJSON *ta = cJSON_AddArrayToObject(d, "targets");
    for (int i = 0; i < nt; ++i) {
        const rec_target_status_t *t = &ts[i];
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "id", t->id);
        cJSON_AddStringToObject(o, "role", role_name(t->role));
        cJSON_AddStringToObject(o, "group", t->group);
        if (t->disk[0]) cJSON_AddStringToObject(o, "disk", t->disk);
        cJSON_AddStringToObject(o, "path", t->path);
        cJSON_AddStringToObject(o, "state", state_name(t->state));
        if (t->place[0]) cJSON_AddStringToObject(o, "place", t->place);
        if (t->why[0]) cJSON_AddStringToObject(o, "why", t->why);
        if (t->foreign) {
            /* another recorder's pool: played back, not recorded into until taken over */
            cJSON_AddBoolToObject(o, "foreign", 1);
            cJSON_AddStringToObject(o, "owner", t->owner);
            cJSON_AddStringToObject(o, "owner_host", t->owner_host);
        }
        if (t->fault) cJSON_AddStringToObject(o, "alarm", t->fault == 1 ? "no_disk" : "disk_error");
        if (t->since) cJSON_AddNumberToObject(o, "since", (double)t->since);
        if (t->limit_bytes) cJSON_AddNumberToObject(o, "limit_bytes", (double)t->limit_bytes);
        if (t->pool_id) {
            char id[20];
            snprintf(id, sizeof id, "%016llx", (unsigned long long)t->pool_id);
            cJSON_AddStringToObject(o, "pool_id", id);
            cJSON_AddNumberToObject(o, "chunk_mb", t->chunk_mb);
            cJSON_AddNumberToObject(o, "chunks", t->chunks);
            cJSON_AddNumberToObject(o, "wanted", t->want);
            cJSON_AddNumberToObject(o, "free", t->free);
            cJSON_AddNumberToObject(o, "open", t->open);
            cJSON_AddNumberToObject(o, "closed", t->closed);
            cJSON_AddNumberToObject(o, "bad", t->bad);
            cJSON_AddNumberToObject(o, "size_bytes", (double)t->size_bytes);
            cJSON_AddNumberToObject(o, "used_bytes", (double)t->used_bytes);
            cJSON_AddStringToObject(o, "media", t->media);
            if (t->rebuilding) cJSON_AddNumberToObject(o, "rebuild_done", t->rebuild_done);
        }
        cJSON_AddNumberToObject(o, "write_kbps", (double)t->rate * 8 / 1000);
        cJSON_AddNumberToObject(o, "queue_bytes", t->queue_bytes);
        cJSON_AddNumberToObject(o, "dropped", (double)t->dropped);
        cJSON_AddNumberToObject(o, "io_errors", t->io_errors);
        if (t->oldest_us) cJSON_AddNumberToObject(o, "oldest", secs(t->oldest_us));
        if (t->newest_us) cJSON_AddNumberToObject(o, "newest", secs(t->newest_us));
        cJSON_AddItemToObject(o, "writing", cam_list(t->writing));
        if (t->sub_share) cJSON_AddNumberToObject(o, "sub_share", t->sub_share);
        cJSON *ks = cJSON_AddObjectToObject(o, "streams");
        for (int s = 0; s < REC_STREAMS; ++s) {
            const rec_store_kind_t *kd = &t->kind[s];
            cJSON *ko = cJSON_AddObjectToObject(ks, s ? "sub" : "main");
            cJSON_AddNumberToObject(ko, "chunks", kd->chunks);
            cJSON_AddNumberToObject(ko, "bytes", (double)kd->bytes);
            cJSON_AddNumberToObject(ko, "write_kbps", (double)kd->rate * 8 / 1000);
            if (kd->chunks) {
                cJSON_AddNumberToObject(ko, "oldest", secs(kd->oldest_us));
                cJSON_AddNumberToObject(ko, "newest", secs(kd->newest_us));
            }
        }
        cJSON_AddItemToArray(ta, o);
    }
    cJSON *ga = cJSON_AddArrayToObject(d, "groups");
    for (int i = 0; i < ng; ++i) {
        const rec_group_status_t *g = &gs[i];
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "name", g->name);
        cJSON_AddBoolToObject(o, "redundant", g->redundant);
        cJSON_AddItemToObject(o, "cameras", cam_list(g->cams));
        cJSON_AddItemToObject(o, "sub", cam_list(g->sub));
        cJSON *tl = cJSON_AddArrayToObject(o, "targets");
        for (int k = 0; k < nt; ++k)
            if (g->targets >> k & 1) cJSON_AddItemToArray(tl, cJSON_CreateString(ts[k].id));
        cJSON_AddNumberToObject(o, "ready", g->ready);
        cJSON_AddNumberToObject(o, "size_bytes", (double)g->size_bytes);
        cJSON_AddNumberToObject(o, "used_bytes", (double)g->used_bytes);
        if (g->oldest_us) cJSON_AddNumberToObject(o, "oldest", secs(g->oldest_us));
        if (g->newest_us) cJSON_AddNumberToObject(o, "newest", secs(g->newest_us));
        cJSON_AddItemToArray(ga, o);
    }
    free(ts);
}

/* A plan with nothing in it, or whose start is on a target that is
 * offline: 503 says so. */
static int empty_plan(struct mg_connection *conn, const rec_plan_t *pl, const char *msg)
{
    if (pl->offline) return send_error(conn, 503, "disk offline: the recordings there cannot be read now", NULL);
    return send_error(conn, 404, msg, NULL);
}

static int offline_start(const rec_plan_t *pl) { return (pl->offline & REC_PLAN_OFFLINE_FIRST) != 0; }

/* The event images' share (ai_img.h). */
static void images_json(cJSON *d)
{
    ai_img_status_t st;
    ai_img_status(&st);
    cJSON *o = cJSON_AddObjectToObject(d, "images");
    cJSON_AddNumberToObject(o, "percent", st.pct);
    cJSON_AddBoolToObject(o, "ready", st.ready);
    if (st.root[0]) cJSON_AddStringToObject(o, "path", st.root);
    if (st.why[0]) cJSON_AddStringToObject(o, "why", st.why);
    cJSON_AddNumberToObject(o, "share_bytes", (double)st.share);
    cJSON_AddNumberToObject(o, "limit_bytes", (double)st.limit);
    cJSON_AddNumberToObject(o, "used_bytes", (double)st.used);
    cJSON_AddNumberToObject(o, "days", st.days);
    cJSON_AddNumberToObject(o, "detections", st.records);
    if (st.oldest_day) cJSON_AddNumberToObject(o, "oldest_day", st.oldest_day);
    if (st.newest_day) cJSON_AddNumberToObject(o, "newest_day", st.newest_day);
    cJSON_AddNumberToObject(o, "kept", st.kept);
    cJSON_AddNumberToObject(o, "dropped", st.dropped);
}

static int h_status(struct mg_connection *conn)
{
    rec_store_status_t st;
    rec_store_status(&st);
    cJSON *d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "state", state_name(st.state));
    if (st.state == RP_WAITING && st.place[0]) cJSON_AddStringToObject(d, "place", st.place);
    if (st.why[0]) cJSON_AddStringToObject(d, "why", st.why);
    cJSON_AddStringToObject(d, "path", st.path);
    targets_json(d);
    images_json(d);
    /* what Playback plays at once, the screen's and the web's alike: the
     * Mode's budget (nvr_boot_play_limits), the live view's channels at most */
    {
        int pm, ps, slots = hal_caps()->max_channels ? hal_caps()->max_channels : 4;
        nvr_boot_play_limits(hal_mem_budget(), slots < CHANNEL_MAX ? slots : CHANNEL_MAX, &pm, &ps);
        cJSON *pb = cJSON_AddObjectToObject(d, "playback");
        cJSON_AddNumberToObject(pb, "main", pm);
        cJSON_AddNumberToObject(pb, "sub", ps);
    }
    if (st.state == RP_READY || st.state == RP_READONLY || st.state == RP_OFFLINE) {
        char id[20];
        snprintf(id, sizeof id, "%016llx", (unsigned long long)st.pool_id);
        cJSON *p = cJSON_AddObjectToObject(d, "pool");
        cJSON_AddStringToObject(p, "id", id);
        cJSON_AddNumberToObject(p, "chunk_mb", st.chunk_mb);
        cJSON_AddNumberToObject(p, "chunks", st.chunks);
        cJSON_AddNumberToObject(p, "wanted", st.want);
        cJSON_AddNumberToObject(p, "free", st.free);
        cJSON_AddNumberToObject(p, "open", st.open);
        cJSON_AddNumberToObject(p, "closed", st.closed);
        cJSON_AddNumberToObject(p, "bad", st.bad);
        cJSON_AddNumberToObject(p, "size_bytes", (double)st.size_bytes);
        cJSON_AddNumberToObject(p, "used_bytes", (double)st.used_bytes);
        cJSON *r = cJSON_AddObjectToObject(d, "rebuild");
        cJSON_AddBoolToObject(r, "running", st.rebuilding);
        cJSON_AddNumberToObject(r, "done", st.rebuild_done);
        cJSON_AddNumberToObject(r, "total", st.chunks);
        cJSON_AddStringToObject(d, "media", st.media);
        cJSON_AddNumberToObject(d, "flush_s", st.flush_s);
        cJSON_AddNumberToObject(d, "write_kbps", (double)st.rate * 8 / 1000);
        cJSON *q = cJSON_AddObjectToObject(d, "queue");
        cJSON_AddNumberToObject(q, "bytes", st.queue_bytes);
        cJSON_AddNumberToObject(q, "max", st.queue_max);
        cJSON_AddNumberToObject(d, "dropped", (double)st.dropped);
        cJSON *pre = cJSON_AddObjectToObject(d, "pre");
        cJSON_AddNumberToObject(pre, "seconds", st.pre_s);
        cJSON_AddNumberToObject(pre, "bytes", (double)st.pre_bytes);
        cJSON_AddNumberToObject(pre, "peak", (double)st.pre_peak);
        cJSON_AddNumberToObject(pre, "max", (double)st.pre_budget);
        cJSON_AddNumberToObject(pre, "trimmed", (double)st.pre_trimmed);
        if (st.oldest_us) cJSON_AddNumberToObject(d, "oldest", secs(st.oldest_us));
        if (st.newest_us) cJSON_AddNumberToObject(d, "newest", secs(st.newest_us));
        if (st.rate) cJSON_AddNumberToObject(d, "days_kept", round((double)st.size_bytes / st.rate / 864.0) / 100);
        cJSON_AddNumberToObject(d, "sub_share", st.sub_share);
        cJSON *k = cJSON_AddObjectToObject(d, "streams");
        for (int s = 0; s < REC_STREAMS; ++s) kind_json(cJSON_AddObjectToObject(k, s ? "sub" : "main"), &st, s);
        cJSON *cams = cJSON_AddArrayToObject(d, "cameras");
        for (int i = 0; i < REC_CAMS; ++i) {
            if (!st.cam[i].chunks && !st.sub[i].chunks && !st.cam[i].dropped && !st.sub[i].dropped) continue;
            cJSON *c = cJSON_CreateObject();
            cJSON_AddNumberToObject(c, "camera", i + 1);
            /* The main stream's at the top, as before the sub-streams were recorded. */
            cam_json(c, &st.cam[i]);
            if (st.sub[i].chunks || st.sub[i].dropped) cam_json(cJSON_AddObjectToObject(c, "sub"), &st.sub[i]);
            cJSON_AddItemToArray(cams, c);
        }
    }
    /* The store's own last lines: on a board whose syslog the kernel
     * floods, the only place left to read them. */
    rec_note_t *notes = malloc(REC_NOTES * sizeof *notes);
    int nn = notes ? rec_notes(notes, REC_NOTES) : 0;
    cJSON *lg = cJSON_AddArrayToObject(d, "log");
    for (int i = 0; i < nn; ++i) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "time", secs(notes[i].time_us));
        cJSON_AddStringToObject(o, "text", notes[i].text);
        cJSON_AddItemToArray(lg, o);
    }
    free(notes);
    return send_json(conn, 200, d);
}

/* The estimated depth: each recorded channel's rate, each group's days. */
static int h_depth(struct mg_connection *conn)
{
    rec_depth_t *dp = malloc(sizeof *dp);
    if (!dp) return send_error(conn, 500, "out of memory", NULL);
    rec_depth_now(dp);
    cJSON *d = cJSON_CreateObject();
    cJSON *ca = cJSON_AddArrayToObject(d, "cameras");
    for (int i = 0; i < dp->n_ch; ++i) {
        const rec_depth_ch_t *c = &dp->ch[i];
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "camera", c->ch);
        if (c->name[0]) cJSON_AddStringToObject(o, "name", c->name);
        for (int s = 0; s < REC_STREAMS; ++s) {
            if (!c->rec[s]) continue;
            cJSON_AddNumberToObject(o, s ? "sub_kbps" : "main_kbps", c->kbps[s]);
        }
        cJSON_AddNumberToObject(o, "mb_per_hour", round((double)c->bytes_day / 24 / 1e5) / 10);
        cJSON_AddNumberToObject(o, "gb_per_day", round((double)c->bytes_day / 1e7) / 100);
        cJSON_AddItemToArray(ca, o);
    }
    cJSON_AddNumberToObject(d, "mb_per_hour", round((double)dp->bytes_day / 24 / 1e5) / 10);
    cJSON_AddNumberToObject(d, "gb_per_day", round((double)dp->bytes_day / 1e7) / 100);
    cJSON *ga = cJSON_AddArrayToObject(d, "groups");
    for (int k = 0; k < dp->n_groups; ++k) {
        const rec_depth_grp_t *g = &dp->g[k];
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "name", g->name);
        cJSON_AddBoolToObject(o, "redundant", g->redundant);
        cJSON_AddItemToObject(o, "cameras", cam_list(g->cams));
        cJSON_AddNumberToObject(o, "size_bytes", (double)g->size);
        cJSON_AddNumberToObject(o, "gb_per_day", round((double)g->bytes_day / 1e7) / 100);
        if (g->days > 0) cJSON_AddNumberToObject(o, "days", round(g->days * 10) / 10);
        cJSON_AddItemToArray(ga, o);
    }
    free(dp);
    return send_json(conn, 200, d);
}

static int h_days(struct mg_connection *conn)
{
    int cam, stream, rc;
    if (cam_stream(conn, &cam, &stream, &rc) < 0) return rc;
    char m[16];
    int y, mo;
    if (qvar(conn, "month", m, sizeof m) < 0 || sscanf(m, "%4d-%2d", &y, &mo) != 2 || mo < 1 || mo > 12 ||
        y < 1970 || y > 2200)
        return send_error(conn, 400, "month: YYYY-MM required", NULL);
    rec_pool_t *p = pool_or_503(conn, &rc);
    if (!p) return rc;
    uint32_t mask;
    if (rec_q_days(p, cam, stream, y, mo, &mask) < 0) return send_error(conn, 400, "month: not a month", NULL);
    cJSON *d = cJSON_CreateObject();
    cJSON_AddNumberToObject(d, "camera", cam);
    cJSON_AddStringToObject(d, "stream", stream ? "sub" : "main");
    cJSON_AddStringToObject(d, "month", m);
    cJSON *a = cJSON_AddArrayToObject(d, "days");
    for (int i = 0; i < 31; ++i)
        if (mask & (1u << i)) cJSON_AddItemToArray(a, cJSON_CreateNumber(i + 1));
    return send_json(conn, 200, d);
}

/* An event as the spans have it: its time, kind and duration. */
static cJSON *span_event(const rec_event_t *e)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "time", secs(e->time_us));
    const char *t = rec_event_name(e->type);
    cJSON_AddStringToObject(o, "type", t ? t : "other");
    cJSON_AddNumberToObject(o, "duration", e->dur_ms / 1000.0);
    return o;
}

static cJSON *event_json(rec_pool_t *p, const rec_event_t *e)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "time", secs(e->time_us));
    cJSON_AddNumberToObject(o, "duration", e->dur_ms / 1000.0);
    cJSON_AddNumberToObject(o, "camera", e->cam);
    const char *t = rec_event_name(e->type);
    cJSON_AddStringToObject(o, "type", t ? t : "other");
    if (e->detail) cJSON_AddNumberToObject(o, "detail", e->detail);
    cJSON_AddBoolToObject(o, "recorded", e->chunk != REC_NONE);
    rec_plate_t pl;
    if (e->type == REC_EV_PLATE && rec_q_plate_of(p, e, &pl) == 0) cJSON_AddStringToObject(o, "plate", pl.text);
    return o;
}

static int range(struct mg_connection *conn, uint64_t *from, uint64_t *to, int *rc)
{
    if (qtime(conn, "from", from) < 0 || qtime(conn, "to", to) < 0 || *to <= *from) {
        *rc = send_error(conn, 400, "from, to: Unix times, from before to", NULL);
        return -1;
    }
    return 0;
}

static int h_spans(struct mg_connection *conn)
{
    int cam, stream, rc;
    uint64_t from, to;
    if (cam_stream_x(conn, &cam, &stream, &rc, 1) < 0 || range(conn, &from, &to, &rc) < 0) return rc;
    rec_pool_t *p = pool_or_503(conn, &rc);
    if (!p) return rc;
    rec_span_t *sp;
    int n = rec_q_spans(p, cam, stream, from, to, &sp);
    rec_event_t *ev = NULL;
    int ne = rec_q_events(p, cam, 0, from, to, 0, 100000, &ev), k = 0;
    unsigned char *in = ne > 0 ? calloc((size_t)ne, 1) : NULL;     /* in a span; without the memory `outside` stays empty */
    cJSON *d = cJSON_CreateObject();
    cJSON_AddNumberToObject(d, "camera", cam);
    cJSON_AddStringToObject(d, "stream", stream_name(stream));
    cJSON_AddNumberToObject(d, "from", secs(from));
    cJSON_AddNumberToObject(d, "to", secs(to));
    cJSON *a = cJSON_AddArrayToObject(d, "spans");
    for (int i = 0; i < n; ++i) {
        cJSON *s = cJSON_CreateObject();
        cJSON_AddNumberToObject(s, "from", secs(sp[i].from_us));
        cJSON_AddNumberToObject(s, "to", secs(sp[i].to_us));
        cJSON *e = cJSON_AddArrayToObject(s, "events");
        while (k < ne && ev[k].time_us < sp[i].from_us) ++k;
        for (int j = k; j < ne && ev[j].time_us < sp[i].to_us; ++j) {
            cJSON_AddItemToArray(e, span_event(&ev[j]));
            if (in) in[j] = 1;
        }
        cJSON_AddItemToArray(a, s);
    }
    /* The events while nothing was recorded: Playback's timeline shows them too. */
    a = cJSON_AddArrayToObject(d, "outside");
    for (int i = 0; in && i < ne; ++i)
        if (!in[i]) cJSON_AddItemToArray(a, span_event(&ev[i]));
    free(in);
    free(sp);
    free(ev);
    return send_json(conn, 200, d);
}

/* The segments: what a recording is listed as (record.block), each with
 * its start, end, size, kind and the event types in it. */
static int h_segments(struct mg_connection *conn)
{
    int cam, stream, rc;
    uint64_t from, to;
    if (cam_stream(conn, &cam, &stream, &rc) < 0 || range(conn, &from, &to, &rc) < 0) return rc;
    rec_pool_t *p = pool_or_503(conn, &rc);
    if (!p) return rc;
    rec_seg_t *sg;
    int n = rec_q_segments(p, cam, stream, from, to, &sg);
    cJSON *d = cJSON_CreateObject();
    cJSON_AddNumberToObject(d, "camera", cam);
    cJSON_AddStringToObject(d, "stream", stream ? "sub" : "main");
    cJSON_AddNumberToObject(d, "from", secs(from));
    cJSON_AddNumberToObject(d, "to", secs(to));
    cJSON *a = cJSON_AddArrayToObject(d, "segments");
    for (int i = 0; i < n; ++i) {
        cJSON *s = cJSON_CreateObject();
        cJSON_AddNumberToObject(s, "from", secs(sg[i].from_us));
        cJSON_AddNumberToObject(s, "to", secs(sg[i].to_us));
        cJSON_AddNumberToObject(s, "bytes", (double)sg[i].bytes);
        cJSON_AddStringToObject(s, "kind", sg[i].event ? "event" : "continuous");
        cJSON *e = cJSON_AddArrayToObject(s, "events");
        for (int t = 1; t < REC_EV_TYPES && t < 32; ++t)
            if (sg[i].events >> t & 1 && rec_event_name(t)) cJSON_AddItemToArray(e, cJSON_CreateString(rec_event_name(t)));
        cJSON_AddItemToArray(a, s);
    }
    free(sg);
    return send_json(conn, 200, d);
}

static int h_events(struct mg_connection *conn)
{
    long cam, limit;
    int rc, type = 0;
    uint64_t from, to;
    if (qint(conn, "camera", 0, 0, REC_CAMS, &cam) < 0) return send_error(conn, 400, "camera: 1..36", NULL);
    if (qint(conn, "limit", 1000, 1, 100000, &limit) < 0) return send_error(conn, 400, "limit: 1..100000", NULL);
    char t[24], o[8];
    qvar(conn, "type", t, sizeof t);
    if (t[0] && !(type = rec_event_type(t))) return send_error(conn, 400, "type: not an event type", NULL);
    qvar(conn, "order", o, sizeof o);
    if (o[0] && strcmp(o, "asc") && strcmp(o, "desc")) return send_error(conn, 400, "order: asc or desc", NULL);
    if (range(conn, &from, &to, &rc) < 0) return rc;
    rec_pool_t *p = pool_or_503(conn, &rc);
    if (!p) return rc;
    rec_event_t *ev;
    int n = rec_q_events(p, (int)cam, type, from, to, !strcmp(o, "desc"), (int)limit, &ev);
    cJSON *d = cJSON_CreateObject();
    cJSON *a = cJSON_AddArrayToObject(d, "events");
    for (int i = 0; i < n; ++i) cJSON_AddItemToArray(a, event_json(p, &ev[i]));
    free(ev);
    return send_json(conn, 200, d);
}

/* ---- video ------------------------------------------------------------------------- */

typedef struct {
    struct mg_connection *conn;
} sink_t;

static int sink(void *user, const void *data, size_t len)
{
    sink_t *s = user;
    return mg_write(s->conn, data, len) == (int)len ? 0 : -1;
}

static void hdr_time(struct mg_connection *conn, const char *name, uint64_t us)
{
    char v[32];
    snprintf(v, sizeof v, "%.3f", secs(us));
    mg_response_header_add(conn, name, v, -1);
}

/* `len` UINT64_MAX: not known ahead, sent chunked (and the connection
 * closed after it, so a body cut short is seen as such). */
static int video_head(struct mg_connection *conn, uint64_t len, const char *codecs)
{
    char cl[24];
    snprintf(cl, sizeof cl, "%llu", (unsigned long long)len);
    mg_response_header_start(conn, 200);
    mg_response_header_add(conn, "Content-Type", "video/mp4", -1);
    mg_response_header_add(conn, "Cache-Control", "no-store", -1);
    if (len == UINT64_MAX) {
        mg_response_header_add(conn, "Transfer-Encoding", "chunked", -1);
        mg_response_header_add(conn, "Connection", "close", -1);
    } else {
        mg_response_header_add(conn, "Content-Length", cl, -1);
    }
    if (codecs && codecs[0]) mg_response_header_add(conn, "X-Vigil-Codecs", codecs, -1);
    return 0;
}

static int is_head(const struct mg_connection *conn)
{
    return !strcmp(mg_get_request_info(conn)->request_method, "HEAD");
}

/* A recording's video format, from its init segment's parameter sets. */
static int init_info(const uint8_t *init, size_t len, vg_stream_info_t *si)
{
    mp4_track_t t;
    if (!init || mp4_init_track(init, len, &t) < 0) return -1;
    int sps = t.codec == VG_CODEC_H265 ? 1 : 0;     /* H.265's VPS comes first */
    return sps_parse(t.codec, t.ps[sps], t.ps_len[sps], si);
}

/* The camera's shape, for the web's player to fit or fill as the
 * recorder's own does (ui_play_bridge.c): a sub-stream's is its main
 * stream's, from the main recording holding the footage played (the later
 * of the time asked and the sub-stream's first piece, so its keyframe
 * does not move it back), else, as the recorder's player, the next main
 * recording within a day (the sub-stream is often kept longer), else the
 * sub-stream's own. 0:0 not known. */
static vg_ratio_t rec_shape(rec_pool_t *p, int cam, int stream, uint64_t at, const rec_plan_t *pl)
{
    vg_stream_info_t si, m;
    if (init_info(pl->init, pl->init_len, &si) < 0) return (vg_ratio_t){ 0, 0 };
    int have_main = 0;
    if (stream == 1) {
        uint64_t t = pl->p[0].chunk_start_us + (uint64_t)pl->p[0].t_ms * 1000;
        if (t < at) t = at;
        rec_plan_t mp;
        memset(&mp, 0, sizeof mp);
        if (rec_q_plan(p, cam, 0, t, t + 1000000, 1, 0, &mp) == 0 && mp.n)
            have_main = init_info(mp.init, mp.init_len, &m) == 0;
        rec_plan_free(&mp);
        if (!have_main && rec_q_plan(p, cam, 0, t, t + 86400ull * 1000000, 1, 1, &mp) == 0 && mp.n)
            have_main = init_info(mp.init, mp.init_len, &m) == 0;
        rec_plan_free(&mp);
    }
    return aspect_of_camera(&si, stream == 1, have_main ? &m : NULL);
}

static int h_init(struct mg_connection *conn)
{
    int cam, stream, rc;
    uint64_t at;
    if (cam_stream_x(conn, &cam, &stream, &rc, 1) < 0) return rc;
    if (qtime(conn, "at", &at) < 0) return send_error(conn, 400, "at: a Unix time required", NULL);
    /* audio=0: without the sound whatever it is, for keyframes-only
     * fragments (fragments keys=1), which carry none. */
    long audio;
    if (qint(conn, "audio", 1, 0, 1, &audio) < 0) return send_error(conn, 400, "audio: 0 or 1", NULL);
    rec_pool_t *p = pool_or_503(conn, &rc);
    if (!p) return rc;
    uint64_t bound;
    if (stream == REC_AUTO && (stream = rec_q_auto(p, cam, at, 1, &bound)) < 0)
        return send_error(conn, 404, "no video at or after that time", NULL);
    rec_plan_t pl;
    rec_q_plan(p, cam, stream, at, UINT64_MAX, 1, 0, &pl);
    if (!pl.n || !pl.init || offline_start(&pl)) {
        rc = empty_plan(conn, &pl, "no video at or after that time");
        rec_plan_free(&pl);
        return rc;
    }
    /* For MSE: the camera's sound when a browser plays it (AAC, Opus);
     * G.711 left out, the picture plays without it (the fragments too). */
    mp4_buf_t v = { 0 };
    const uint8_t *init = pl.init;
    size_t len = pl.init_len;
    int drop = pl.arate && (!pl.amse || !audio);
    if (drop && mp4_init_drop_audio(pl.init, pl.init_len, &v) == 0) {
        init = v.p;
        len = v.len;
    }
    video_head(conn, len, pl.codecs);
    hdr_time(conn, "X-Vigil-Start", pl.p[0].chunk_start_us + (uint64_t)pl.p[0].t_ms * 1000);
    mg_response_header_add(conn, "X-Vigil-Stream", stream ? "sub" : "main", -1);
    mg_response_header_add(conn, "X-Vigil-Audio", !pl.arate ? "none" : !drop ? "included" : "left out", -1);
    /* display.video_aspect and the camera's shape, for the web's player:
     * Playback's own, without the live status (a Playback-only user) */
    vg_aspect_t how = channels_aspect();
    mg_response_header_add(conn, "X-Vigil-Aspect",
                           how == VG_ASPECT_FIT ? "fit" : how == VG_ASPECT_FILL ? "fill" : "stretch", -1);
    vg_ratio_t shape = how == VG_ASPECT_STRETCH ? (vg_ratio_t){ 0, 0 } : rec_shape(p, cam, stream, at, &pl);
    if (shape.w && shape.h) {
        char v[24];
        snprintf(v, sizeof v, "%u:%u", shape.w, shape.h);
        mg_response_header_add(conn, "X-Vigil-Shape", v, -1);
    }
    mg_response_header_send(conn);
    if (!is_head(conn)) mg_write(conn, init, len);
    mp4_buf_free(&v);
    rec_plan_free(&pl);
    return 200;
}

/* Local midnight of the day holding `us`. */
static uint64_t midnight(uint64_t us)
{
    time_t t = (time_t)(us / 1000000);
    struct tm tm;
    localtime_r(&t, &tm);
    tm.tm_hour = tm.tm_min = tm.tm_sec = 0;
    tm.tm_isdst = -1;
    time_t m = mktime(&tm);
    return m == (time_t)-1 ? 0 : (uint64_t)m * 1000000;
}

static int chunk_sink(void *user, const void *data, size_t len)
{
    sink_t *s = user;
    return mg_send_chunk(s->conn, data, (unsigned)len) > 0 ? 0 : -1;
}

static int h_fragments(struct mg_connection *conn)
{
    int cam, stream, rc;
    uint64_t from, base;
    long count, cont;
    if (cam_stream_x(conn, &cam, &stream, &rc, 1) < 0) return rc;
    if (qtime(conn, "from", &from) < 0) return send_error(conn, 400, "from: a Unix time required", NULL);
    if (qint(conn, "count", 4, 1, FRAGS_MAX, &count) < 0) return send_error(conn, 400, "count: 1..64", NULL);
    if (qint(conn, "cont", 0, 0, 1, &cont) < 0) return send_error(conn, 400, "cont: 0 or 1", NULL);
    long keys, audio;
    if (qint(conn, "keys", 0, 0, 1, &keys) < 0) return send_error(conn, 400, "keys: 0 or 1", NULL);
    /* audio=0: the sound hidden, for an init asked for with audio=0 (a
     * player re-timing the pictures for fast playback). */
    if (qint(conn, "audio", 1, 0, 1, &audio) < 0) return send_error(conn, 400, "audio: 0 or 1", NULL);
    if (qtime(conn, "base", &base) < 0) base = midnight(from);
    rec_pool_t *p = pool_or_503(conn, &rc);
    if (!p) return rc;
    /* Auto: the stream it plays from `from`, up to where the other takes
     * over (then X-Vigil-Next there, with X-Vigil-Format-Change when it is
     * the other stream's: a new init segment from there). */
    uint64_t to = UINT64_MAX, bound = UINT64_MAX;
    int is_auto = stream == REC_AUTO;
    if (is_auto) {
        if ((stream = rec_q_auto(p, cam, from, 1, &bound)) < 0)
            return send_error(conn, 404, "no video at or after that time", NULL);
        to = bound;
    }
    rec_plan_t pl;
    rec_q_plan(p, cam, stream, from, to, (int)count, (int)cont, &pl);
    if (is_auto && pl.n && bound != UINT64_MAX && !pl.format_change && !pl.next_us) {
        /* to the ms up (the header's): asked from there, Auto is not
         * still before it, the same fragments again */
        uint64_t b2, at = (bound + 999) / 1000 * 1000;
        int s2 = rec_q_auto(p, cam, at, 1, &b2);
        pl.next_us = at;
        pl.format_change = s2 >= 0 && s2 != stream;
    }
    /* Asked for video on a target that is offline: said so, not the video
     * after it (a player going on, cont=1, goes on past it). */
    if (!pl.n || (!cont && offline_start(&pl))) {
        rc = empty_plan(conn, &pl, "no video at or after that time");
        rec_plan_free(&pl);
        return rc;
    }
    /* Keyframes only (fast playback): a picture a fragment, a fraction of
     * the bytes. Their size is known only as they are read, and a chunk
     * the ring takes meanwhile would cut them short: sent chunked, ended
     * only when all came, so a cut body is never a complete answer. */
    int how = REC_GAPS_KEEP | (pl.arate && (!pl.amse || !audio) ? REC_SEND_NO_AUDIO : 0) | (keys ? REC_SEND_KEYS : 0);
    video_head(conn, keys ? UINT64_MAX : pl.bytes, pl.codecs);
    hdr_time(conn, "X-Vigil-Base", base);
    hdr_time(conn, "X-Vigil-Start", pl.p[0].chunk_start_us + (uint64_t)pl.p[0].t_ms * 1000);
    mg_response_header_add(conn, "X-Vigil-Stream", stream ? "sub" : "main", -1);
    if (pl.next_us) hdr_time(conn, "X-Vigil-Next", pl.next_us);
    if (pl.format_change) mg_response_header_add(conn, "X-Vigil-Format-Change", "1", -1);
    mg_response_header_send(conn);
    if (!is_head(conn)) {
        sink_t s = { conn };
        if (!keys) rec_q_send(p, &pl, (int64_t)(base * 9 / 100), how, 1, sink, &s);
        else if (rec_q_send(p, &pl, (int64_t)(base * 9 / 100), how, 1, chunk_sink, &s) == 0)
            mg_send_chunk(conn, "", 0);                 /* the end: only when it all came */
    } else if (keys) {
        mg_send_chunk(conn, "", 0);
    }
    rec_plan_free(&pl);
    return 200;
}

/* "ranges=<from>-<to>,...": Unix times in order, joined into one file. How
 * many (*out malloc'ed), 0 when not asked for, -1 with the answer sent. */
static int ranges(struct mg_connection *conn, rec_span_t **out, int *rc)
{
    const char *q = mg_get_request_info(conn)->query_string;
    size_t cap = q ? strlen(q) + 1 : 1;
    char *v = malloc(cap);
    rec_span_t *r = malloc(RANGES_MAX * sizeof *r);
    int n = -1;
    if (!v || !r) {
        *rc = send_error(conn, 500, "out of memory", NULL);
        goto bad;
    }
    qvar(conn, "ranges", v, cap);
    n = 0;
    for (const char *s = v; *s;) {
        double a, b;
        int used = 0;
        if (n == RANGES_MAX || sscanf(s, "%lf-%lf%n", &a, &b, &used) != 2 || (s[used] && s[used] != ',') ||
            !(a >= 0) || !(b > a) || b > 4e12) {
            n = -1;
            break;
        }
        r[n].from_us = (uint64_t)llround(a * 1e6);
        r[n].to_us = (uint64_t)llround(b * 1e6);
        if (n && r[n].from_us < r[n - 1].to_us) {
            n = -1;
            break;
        }
        ++n;
        s += used;
        if (*s) ++s;
    }
    if (n < 0) *rc = send_error(conn, 400, "ranges: <from>-<to>, Unix times in order, a comma between, 256 at most", NULL);
    if (n > 0) {
        *out = r;
        r = NULL;
    }
bad:
    free(v);
    free(r);
    return n;
}

/* A plan as a file to save; frees it. */
static int export_send(struct mg_connection *conn, rec_pool_t *p, rec_plan_t *pl, int cam, int stream, uint64_t from,
                       uint64_t to, int mode)
{
    int rc;
    mp4_buf_t init = { 0 };
    if (!pl->n || rec_q_export_init(pl, from, to, mode, &init) < 0 || rec_q_export_sidx(pl, mode, &init) < 0) {
        rc = empty_plan(conn, pl, "no video in that range");
        rec_plan_free(pl);
        mp4_buf_free(&init);
        return rc;
    }
    video_head(conn, init.len + pl->bytes, pl->codecs);
    /* Part of the range is on a target that is offline: left out. */
    if (pl->offline) mg_response_header_add(conn, "X-Vigil-Offline", "1", -1);
    uint64_t first = (uint64_t)pl->first_tick * 100 / 9;
    hdr_time(conn, "X-Vigil-Start", first);
    if (pl->format_change) hdr_time(conn, "X-Vigil-Format-Change", pl->next_us);
    else if (pl->next_us) hdr_time(conn, "X-Vigil-Truncated", pl->next_us);
    char disp[96];
    time_t t = (time_t)(from / 1000000);
    struct tm tm;
    localtime_r(&t, &tm);
    snprintf(disp, sizeof disp, "attachment; filename=\"CAM%d%s_%04d%02d%02d_%02d%02d%02d.mp4\"", cam,
             stream ? "_sub" : "", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    mg_response_header_add(conn, "Content-Disposition", disp, -1);
    mg_response_header_send(conn);
    if (!is_head(conn)) {
        sink_t s = { conn };
        if (sink(&s, init.p, init.len) == 0) rec_q_send(p, pl, pl->first_tick, mode, 1, sink, &s);
    }
    mp4_buf_free(&init);
    rec_plan_free(pl);
    return 200;
}

static int h_export(struct mg_connection *conn)
{
    int cam, stream, rc, nr = 0;
    uint64_t from, to;
    rec_span_t *rs = NULL;
    if (cam_stream(conn, &cam, &stream, &rc) < 0 || (nr = ranges(conn, &rs, &rc)) < 0) return rc;
    if (nr) {
        rec_plan_t pl;
        rec_pool_t *p = pool_or_503(conn, &rc);
        from = rs[0].from_us;
        to = rs[nr - 1].to_us;
        long cont;
        if (qint(conn, "cont", 0, 0, 1, &cont) < 0) {
            free(rs);
            return send_error(conn, 400, "cont: 0 or 1", NULL);
        }
        if (p) rec_q_plan_ranges(p, cam, stream, rs, nr, PLAN_MAX, (int)cont, &pl);
        free(rs);
        return p ? export_send(conn, p, &pl, cam, stream, from, to, REC_GAPS_REMOVE) : rc;
    }
    if (range(conn, &from, &to, &rc) < 0) return rc;
    char gaps[12], layout[12];
    qvar(conn, "gaps", gaps, sizeof gaps);
    qvar(conn, "layout", layout, sizeof layout);
    if (gaps[0] && strcmp(gaps, "keep") && strcmp(gaps, "remove") && strcmp(gaps, "split"))
        return send_error(conn, 400, "gaps: keep, remove or split", NULL);
    if (layout[0] && strcmp(layout, "frag") && strcmp(layout, "faststart"))
        return send_error(conn, 400, "layout: frag or faststart", NULL);
    if (!strcmp(layout, "faststart")) return send_error(conn, 501, "layout faststart: not yet (frag only)", NULL);
    rec_pool_t *p = pool_or_503(conn, &rc);
    if (!p) return rc;
    if (!strcmp(gaps, "split")) {
        /* One file per recorded span: their URLs. */
        rec_span_t *sp;
        int n = rec_q_spans(p, cam, stream, from, to, &sp);
        cJSON *d = cJSON_CreateObject();
        cJSON *a = cJSON_AddArrayToObject(d, "files");
        for (int i = 0; i < n; ++i) {
            char url[200];
            snprintf(url, sizeof url, "/api/v1/record/export.mp4?camera=%d&stream=%s&from=%.3f&to=%.3f&gaps=keep",
                     cam, stream ? "sub" : "main", secs(sp[i].from_us), secs(sp[i].to_us));
            cJSON *f = cJSON_CreateObject();
            cJSON_AddNumberToObject(f, "from", secs(sp[i].from_us));
            cJSON_AddNumberToObject(f, "to", secs(sp[i].to_us));
            cJSON_AddStringToObject(f, "url", url);
            cJSON_AddItemToArray(a, f);
        }
        free(sp);
        return send_json(conn, 200, d);
    }
    int mode = !strcmp(gaps, "remove") ? REC_GAPS_REMOVE : REC_GAPS_KEEP;
    rec_plan_t pl;
    rec_q_plan(p, cam, stream, from, to, PLAN_MAX, 0, &pl);
    return export_send(conn, p, &pl, cam, stream, from, to, mode);
}

/* ---- several ranges in one download (Backup's, in the browser) ---- */

typedef struct {
    struct mg_connection *conn;
    zip_out_t   z;
    int         headed;                 /* the answer begun: with the first file's first bytes */
    const char *name;                   /* the file to open with its first bytes; NULL: open */
    time_t      at;
} zip_dl_t;

static int zip_sink(void *user, const void *data, size_t len)
{
    return mg_send_chunk(((zip_dl_t *)user)->conn, data, (unsigned)len) > 0 ? 0 : -1;
}

static void zip_head(struct mg_connection *conn)
{
    char disp[80];
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(disp, sizeof disp, "attachment; filename=\"recordings_%Y%m%d_%H%M%S.zip\"", &tm);
    mg_response_header_start(conn, 200);
    mg_response_header_add(conn, "Content-Type", "application/zip", -1);
    mg_response_header_add(conn, "Cache-Control", "no-store", -1);
    mg_response_header_add(conn, "Transfer-Encoding", "chunked", -1);
    mg_response_header_add(conn, "Connection", "close", -1);
    mg_response_header_add(conn, "Content-Disposition", disp, -1);
    mg_response_header_send(conn);
}

static int zip_mp4(void *user, const void *data, size_t len)
{
    zip_dl_t *d = user;
    /* The recording first: a download waits while the writer is behind. */
    unsigned ms = bak_rec_pace();
    if (ms) usleep(ms * 1000);
    if (!d->headed) {
        zip_head(d->conn);
        d->headed = 1;
    }
    if (d->name) {
        if (zip_file(&d->z, d->name, d->at) < 0) return -1;
        d->name = NULL;
    }
    return zip_data(&d->z, data, len);
}

/* "<camera>:<main|sub>:<from>:<to>", a comma between. How many, or -1. */
static int zip_spans(const char *q, bak_item_t *it, int max)
{
    int n = 0;
    while (*q) {
        char st[5];
        double a, b;
        int used = 0;
        if (n == max || sscanf(q, "%d:%4[a-z]:%lf:%lf%n", &it[n].cam, st, &a, &b, &used) != 4 ||
            (q[used] && q[used] != ',') || it[n].cam < 1 || it[n].cam > REC_CAMS ||
            (strcmp(st, "main") && strcmp(st, "sub")) || !(a >= 0) || !(b > a) || b > 4e12)
            return -1;
        it[n].stream = !strcmp(st, "sub");
        it[n].from_us = (uint64_t)llround(a * 1e6);
        it[n].to_us = (uint64_t)llround(b * 1e6);
        ++n;
        q += used;
        if (*q) ++q;
    }
    return n ? n : -1;
}

/* One range as files: cut under 4 GB (ZIP's and vfat's), and where the
 * stream changed format, as a backup job does. 0, 1 when part of it could
 * not be read (`missing` told), -1 when the client went. */
static int zip_range(zip_dl_t *d, const bak_src_t *src, const bak_item_t *it, const char *cam_name, mp4_buf_t *missing)
{
    int bad = 0, cont = 0;
    for (uint64_t from = it->from_us; from < it->to_us; cont = 1) {
        uint64_t to = it->to_us, end;
        if (src->cut(src->user, it->cam, it->stream, from, to, BAK_FAT_SPLIT, &to) < 0 || to <= from) to = it->to_us;
        char name[96], err[160] = "";
        bak_file_name(it->cam, cam_name, it->stream, from, to, name, sizeof name);
        d->name = name;
        d->at = (time_t)(from / 1000000);
        bak_export_t x = { it->cam, it->stream, from, to, BAK_LAYOUT_FRAG, BAK_GAPS_KEEP, cont };
        end = to;
        int rc = src->export_mp4(src->user, &x, zip_mp4, d, &end, err, sizeof err);
        if (rc == BAK_ESTOP) return -1;
        if (rc < 0) {
            char line[300];
            mp4_put(missing, line, (size_t)snprintf(line, sizeof line, "%s: %s\r\n", name, err));
            bad = 1;
            end = to;
        }
        from = end > from ? end : to;
    }
    return bad;
}

static int h_export_zip(struct mg_connection *conn)
{
    int rc;
    const char *q = mg_get_request_info(conn)->query_string;
    size_t cap = q ? strlen(q) + 1 : 1;
    char *v = malloc(cap);
    bak_item_t *it = calloc(BAK_ITEMS_MAX, sizeof *it);
    vigil_config_t *c = calloc(1, sizeof *c);
    if (!v || !it || !c) {
        rc = send_error(conn, 500, "out of memory", NULL);
        goto out;
    }
    qvar(conn, "spans", v, cap);
    int n = zip_spans(v, it, BAK_ITEMS_MAX);
    if (n < 0) {
        rc = send_error(conn, 400, "spans: <camera>:<main|sub>:<from>:<to>, a comma between, 256 at most", NULL);
        goto out;
    }
    rec_pool_t *p = pool_or_503(conn, &rc);
    if (!p) goto out;
    if (is_head(conn)) {
        int any = 0;
        for (int i = 0; i < n && !any; ++i) {
            rec_plan_t pl;
            rec_q_plan(p, it[i].cam, it[i].stream, it[i].from_us, it[i].to_us, 1, 0, &pl);
            any = pl.n;
            rec_plan_free(&pl);
        }
        rc = any ? 200 : send_error(conn, 404, "no video in those ranges", NULL);
        if (any) zip_head(conn);
        goto out;
    }
    config_get(c);
    zip_dl_t d = { .conn = conn };
    zip_init(&d.z, zip_sink, &d);
    mp4_buf_t missing = { 0 };
    int gone = 0;
    for (int i = 0; i < n && !gone; ++i)
        gone = zip_range(&d, bak_rec_source(), &it[i],
                         it[i].cam <= c->n_cameras ? c->cameras[it[i].cam - 1].name : "", &missing) < 0;
    if (!gone && !d.headed) {
        rc = missing.len ? send_error(conn, 503, "the recordings cannot be read", NULL)
                         : send_error(conn, 404, "no video in those ranges", NULL);
    } else {
        /* What could not be read is said inside, not left to be noticed. */
        if (!gone && missing.len && !missing.err)
            gone = zip_file(&d.z, "missing.txt", time(NULL)) < 0 || zip_data(&d.z, missing.p, missing.len) < 0;
        /* The last chunk only after the directory: a cut download fails in the browser. */
        if (!gone && zip_end(&d.z) == 0) mg_send_chunk(conn, "", 0);
        rc = 200;
    }
    mp4_buf_free(&missing);
    zip_free(&d.z);
out:
    free(v);
    free(it);
    free(c);
    return rc;
}

/* ---- time-lapses (lapse.h) ---- */

/* A whole number or fraction, 0 when not given; -1: something else. */
static int lapse_num(struct mg_connection *conn, const char *name, double *v)
{
    char s[24], *end;
    *v = 0;
    if (qvar(conn, name, s, sizeof s) < 0 || !s[0]) return 0;
    *v = strtod(s, &end);
    return *end || !isfinite(*v) ? -1 : 0;
}

static int lapse_refused(struct mg_connection *conn, const char *err)
{
    return send_error(conn, strstr(err, "nothing recorded") ? 404 : 400, err, NULL);
}

/* camera, stream, from, to, hours=08:00-18:00, speed= (and fps=) or
 * length=. The pool, or NULL with the answer sent. */
static rec_pool_t *lapse_asked(struct mg_connection *conn, lapse_req_t *r, int *rc)
{
    memset(r, 0, sizeof *r);
    char h[16];
    double fps;
    if (cam_stream(conn, &r->cam, &r->stream, rc) < 0 || range(conn, &r->from_us, &r->to_us, rc) < 0) return NULL;
    qvar(conn, "hours", h, sizeof h);
    if (lapse_hours_parse(h, &r->day_a, &r->day_b) < 0) {
        *rc = send_error(conn, 400, "hours: 08:00-18:00", NULL);
        return NULL;
    }
    if (lapse_num(conn, "speed", &r->speed) < 0 || lapse_num(conn, "length", &r->length_s) < 0 ||
        lapse_num(conn, "fps", &fps) < 0 || fps < 0 || fps > LAPSE_FPS || fps != floor(fps)) {
        *rc = send_error(conn, 400, "speed, length and fps are numbers", NULL);
        return NULL;
    }
    r->fps = (unsigned)fps;
    return pool_or_503(conn, rc);
}

int api_rec_lapse(struct mg_connection *conn)
{
    lapse_req_t r;
    lapse_info_t in;
    lapse_part_t part[LAPSE_PARTS];
    char err[128];
    int rc;
    rec_pool_t *p = lapse_asked(conn, &r, &rc);
    if (!p) return rc;
    int n = lapse_look(p, &r, &in, part, LAPSE_PARTS, err, sizeof err), frames = 0;
    if (n <= 0) return lapse_refused(conn, err);
    cJSON *d = cJSON_CreateObject();
    cJSON_AddNumberToObject(d, "recorded", secs(in.recorded_us));
    cJSON_AddNumberToObject(d, "speed", round(in.speed * 1000) / 1000);
    cJSON_AddNumberToObject(d, "slowest", round(in.key_s * LAPSE_FPS_MIN * 1000) / 1000);
    cJSON_AddNumberToObject(d, "fps", in.fps);
    cJSON *a = cJSON_AddArrayToObject(d, "files");
    double bytes = 0;
    for (int i = 0; i < n; ++i) {
        cJSON *f = cJSON_CreateObject();
        cJSON_AddNumberToObject(f, "from", secs(part[i].from_us));
        cJSON_AddNumberToObject(f, "to", secs(part[i].to_us));
        cJSON_AddNumberToObject(f, "frames", part[i].frames);
        cJSON_AddNumberToObject(f, "width", part[i].width);
        cJSON_AddNumberToObject(f, "height", part[i].height);
        cJSON_AddNumberToObject(f, "bytes", (double)part[i].bytes);
        cJSON_AddItemToArray(a, f);
        bytes += (double)part[i].bytes;
        frames += part[i].frames;
    }
    cJSON_AddNumberToObject(d, "frames", frames);
    cJSON_AddNumberToObject(d, "length", round((double)frames / in.fps * 10) / 10);
    cJSON_AddNumberToObject(d, "bytes", bytes);
    return send_json(conn, 200, d);
}

static int lapse_sink(void *user, const void *data, size_t len)
{
    /* The recording first: a download waits while the writer is behind. */
    unsigned ms = bak_rec_pace();
    if (ms) usleep(ms * 1000);
    for (const char *p = data; len;) {
        unsigned n = len < 65536 ? (unsigned)len : 65536;
        if (mg_send_chunk(user, p, n) <= 0) return -1;
        p += n;
        len -= n;
    }
    return 0;
}

static int h_lapse_mp4(struct mg_connection *conn)
{
    lapse_req_t r;
    lapse_info_t in;
    int rc;
    rec_pool_t *p = lapse_asked(conn, &r, &rc);
    if (!p) return rc;
    char err[128];
    if (lapse_resolve(p, &r, &in, err, sizeof err) < 0) return lapse_refused(conn, err);
    rec_plan_t pl;
    if (lapse_plan(p, &r, &in, r.from_us, &pl) < 0) return send_error(conn, 500, "out of memory", NULL);
    if (!pl.n) {
        rec_plan_free(&pl);
        return send_error(conn, 404, "no video in that range", NULL);
    }
    char disp[120], t0[24], t1[24];
    time_t a = (time_t)(r.from_us / 1000000), b = (time_t)((pl.next_us ? pl.next_us : r.to_us) / 1000000);
    struct tm tm;
    strftime(t0, sizeof t0, "%Y%m%d-%H%M%S", localtime_r(&a, &tm));
    strftime(t1, sizeof t1, "%Y%m%d-%H%M%S", localtime_r(&b, &tm));
    snprintf(disp, sizeof disp, "attachment; filename=\"CAM%d_%s-%s%s_timelapse.mp4\"", r.cam, t0, t1, r.stream ? "_sub" : "");
    mg_response_header_start(conn, 200);
    mg_response_header_add(conn, "Content-Type", "video/mp4", -1);
    mg_response_header_add(conn, "Cache-Control", "no-store", -1);
    mg_response_header_add(conn, "Transfer-Encoding", "chunked", -1);
    mg_response_header_add(conn, "Connection", "close", -1);
    mg_response_header_add(conn, "Content-Disposition", disp, -1);
    if (pl.format_change) hdr_time(conn, "X-Vigil-Format-Change", pl.next_us);
    mg_response_header_send(conn);
    uint64_t next;
    /* the last chunk only after the index: a cut download fails in the browser */
    if (!is_head(conn) && lapse_send(p, &pl, in.fps, 0, &next, lapse_sink, conn) == 0) mg_send_chunk(conn, "", 0);
    rec_plan_free(&pl);
    return 200;
}

/* ---- lost things (lost_job.h) ---- */

static int h_lost_start(struct mg_connection *conn)
{
    lost_req_t r;
    memset(&r, 0, sizeof r);
    long cam, step;
    char box[16], sv[8];
    if (qint(conn, "camera", 0, 1, REC_CAMS, &cam) < 0 || !cam) return send_error(conn, 400, "camera: 1..36 required", NULL);
    if (qtime(conn, "at", &r.at_us) < 0) return send_error(conn, 400, "at: the time of the picture the box is drawn on", NULL);
    if (qvar(conn, "box", box, sizeof box) < 0 || lost_box_parse(box, &r.box) < 0)
        return send_error(conn, 400, "box: x, y, w, h as 8 hex digits (0..ff each, inside the picture)", NULL);
    if (qtime(conn, "from", &r.from_us) < 0 || qtime(conn, "to", &r.to_us) < 0)
        return send_error(conn, 400, "from and to: Unix seconds", NULL);
    if (qint(conn, "step", 60, 2, 3600, &step) < 0) return send_error(conn, 400, "step: 2..3600 s", NULL);
    qvar(conn, "stream", sv, sizeof sv);
    if (!sv[0] || !strcmp(sv, "auto")) r.stream = -1;
    else if (!strcmp(sv, "main") || !strcmp(sv, "0")) r.stream = 0;
    else if (!strcmp(sv, "sub") || !strcmp(sv, "1")) r.stream = 1;
    else return send_error(conn, 400, "stream: main, sub or auto", NULL);
    r.cam1 = (int)cam;
    r.step_us = (uint64_t)step * 1000000ull;
    int rc;
    if (!pool_or_503(conn, &rc)) return rc;
    char err[160];
    if (lost_job_start(&r, err, sizeof err) < 0)
        return send_error(conn, strstr(err, "already") ? 409 : strstr(err, "cannot decode") ? 501 : 400, err, NULL);
    oplog_pushf(NULL, NULL, "lost_search", "camera %d, box %s", r.cam1, box);
    return 0;
}

static int h_lost(struct mg_connection *conn)
{
    lost_status_t *st = malloc(sizeof *st);
    if (!st) return send_error(conn, 500, "out of memory", NULL);
    lost_job_status(st);
    cJSON *d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "state", lost_state_name(st->state));
    if (st->state != LOST_IDLE) {
        uint8_t b[4];
        char box[12];
        lost_box_bytes(&st->req.box, b);
        snprintf(box, sizeof box, "%02x%02x%02x%02x", b[0], b[1], b[2], b[3]);
        cJSON_AddNumberToObject(d, "camera", st->req.cam1);
        cJSON_AddStringToObject(d, "box", box);
        cJSON_AddNumberToObject(d, "at", secs(st->req.at_us));
        cJSON_AddNumberToObject(d, "from", secs(st->req.from_us));
        cJSON_AddNumberToObject(d, "to", secs(st->req.to_us));
        cJSON_AddNumberToObject(d, "step", (double)(st->req.step_us / 1000000ull));
        if (st->stream >= 0) {
            cJSON_AddStringToObject(d, "stream", st->stream ? "sub" : "main");
            cJSON_AddNumberToObject(d, "width", st->pic_w);
            cJSON_AddNumberToObject(d, "height", st->pic_h);
        }
        if (st->phase[0]) cJSON_AddStringToObject(d, "phase", st->phase);
        cJSON_AddNumberToObject(d, "done", st->done);
        cJSON_AddNumberToObject(d, "total", st->total);
        cJSON_AddNumberToObject(d, "decoded", st->decoded);
        cJSON_AddNumberToObject(d, "samples", st->samples);
        cJSON_AddNumberToObject(d, "gaps", st->gaps);
        cJSON_AddNumberToObject(d, "day_night_switches", st->switches);
        cJSON_AddNumberToObject(d, "elapsed_ms", (double)st->elapsed_ms);
        if (st->err[0]) cJSON_AddStringToObject(d, "error", st->err);
        cJSON *a = cJSON_AddArrayToObject(d, "changes");
        for (int i = 0; i < st->n_cand; ++i) {
            const lost_cand_t *c = &st->cand[i];
            cJSON *o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "kind", lost_kind_name(c->kind));
            cJSON_AddNumberToObject(o, "before", secs(c->before_us));
            cJSON_AddNumberToObject(o, "after", secs(c->after_us));
            cJSON_AddNumberToObject(o, "score", round(c->score * 1000) / 1000);
            cJSON_AddBoolToObject(o, "gap", c->gap);
            cJSON_AddBoolToObject(o, "night", c->mono);
            cJSON_AddItemToArray(a, o);
        }
    }
    free(st);
    char tv[4];
    if (qvar(conn, "trace", tv, sizeof tv) == 0 && !strcmp(tv, "1")) {
        lost_trace_t *t = malloc(sizeof *t * LOST_TRACE_MAX);
        int n = t ? lost_job_trace(t, LOST_TRACE_MAX) : 0;
        static const char *const CLS[] = { "like", "unlike", "unsure", "skip", "gap" };
        cJSON *a = cJSON_AddArrayToObject(d, "trace");
        for (int i = 0; i < n; ++i) {
            cJSON *o = cJSON_CreateArray();
            cJSON_AddItemToArray(o, cJSON_CreateNumber(t[i].t_s));
            cJSON_AddItemToArray(o, cJSON_CreateNumber(t[i].score_m / 1000.0));
            cJSON_AddItemToArray(o, cJSON_CreateString(t[i].cls < 5 ? CLS[t[i].cls] : "?"));
            cJSON_AddItemToArray(o, cJSON_CreateBool(t[i].mono));
            cJSON_AddItemToArray(a, o);
        }
        free(t);
    }
    return send_json(conn, 200, d);
}

static int h_delete(struct mg_connection *conn)
{
    long cam;
    int rc;
    uint64_t from, to;
    if (qint(conn, "camera", 0, 0, REC_CAMS, &cam) < 0) return send_error(conn, 400, "camera: 1..36", NULL);
    char sv[8];
    qvar(conn, "stream", sv, sizeof sv);
    int stream = !sv[0] ? -1 : !strcmp(sv, "main") || !strcmp(sv, "0") ? 0 : !strcmp(sv, "sub") || !strcmp(sv, "1") ? 1 : -2;
    if (stream == -2) return send_error(conn, 400, "stream: main or sub", NULL);
    if (range(conn, &from, &to, &rc) < 0) return rc;
    if (!pool_or_503(conn, &rc)) return rc;
    int n = rec_store_delete((int)cam, stream, from, to);
    if (n < 0) return send_error(conn, 409, "the pool is not writable here", NULL);
    cJSON *d = cJSON_CreateObject();
    cJSON_AddNumberToObject(d, "freed", n);
    return send_json(conn, 200, d);
}

int api_rec_request(struct mg_connection *conn, const char *uri, const char *method)
{
    if (strncmp(uri, "/api/v1/record/", 15)) return 0;
    const char *r = uri + 15;
    int get = !strcmp(method, "GET") || !strcmp(method, "HEAD");
    if (!strcmp(r, "recordings")) {
        if (strcmp(method, "DELETE")) return method_not_allowed(conn, "DELETE");
        return h_delete(conn);
    }
    if (!strcmp(r, "lost")) {
        if (!strcmp(method, "POST")) {
            int rc = h_lost_start(conn);
            return rc ? rc : h_lost(conn);
        }
        if (!strcmp(method, "DELETE")) {
            lost_job_cancel();
            return h_lost(conn);
        }
        return get ? h_lost(conn) : method_not_allowed(conn, "GET, POST, DELETE");
    }
    if (!strcmp(r, "takeover")) {
        if (strcmp(method, "POST")) return method_not_allowed(conn, "POST");
        char tid[24];
        qvar(conn, "target", tid, sizeof tid);
        int r = tid[0] ? rec_store_takeover_target(tid) : rec_store_takeover();
        if (r < 0) return send_error(conn, 409, "no pool of another recorder to take over", NULL);
        oplog_pushf(NULL, NULL, "rec_takeover", "%.23s", tid[0] ? tid : "every target");
        return h_status(conn);
    }
    static const struct { const char *name; int (*fn)(struct mg_connection *); } GETS[] = {
        { "status", h_status }, { "depth", h_depth }, { "days", h_days }, { "spans", h_spans },
        { "segments", h_segments }, { "events", h_events },
        { "init", h_init }, { "fragments", h_fragments }, { "export.mp4", h_export },
        { "export.zip", h_export_zip }, { "timelapse", api_rec_lapse }, { "timelapse.mp4", h_lapse_mp4 },
    };
    for (size_t i = 0; i < sizeof GETS / sizeof GETS[0]; ++i)
        if (!strcmp(r, GETS[i].name)) return get ? GETS[i].fn(conn) : method_not_allowed(conn, "GET, HEAD");
    return send_error(conn, 404, "not found", NULL);
}
