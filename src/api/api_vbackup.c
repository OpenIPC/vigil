/* SPDX-License-Identifier: GPL-3.0-or-later */
/* api_vbackup.c — video backups onto the recorder's disks and shares (docs/api.md,
 * "Backup"; permission `backup`):
 *
 *   GET    /api/v1/backup/destinations          where backups can go
 *   POST   /api/v1/backup/destinations/<id>/eject   unmount its disk (a job)
 *   GET    /api/v1/backup/search                what a backup of a range would hold
 *   GET    /api/v1/backup/jobs                  the jobs, newest first
 *   POST   /api/v1/backup/jobs                  queue one (202)
 *   GET    /api/v1/backup/jobs/<id>             one, with its files
 *   DELETE /api/v1/backup/jobs/<id>             cancel it, or forget it once ended
 *
 * A download to the browser is GET /api/v1/record/export.mp4 or .zip (playback).
 * Times are Unix seconds (decimals allowed); cameras 1-based. Jobs run in
 * vigild (bak_jobs.h): a client that goes away changes nothing. */
#define _DEFAULT_SOURCE
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "civetweb.h"
#include "cJSON.h"

#include "api_int.h"
#include "bak_jobs.h"
#include "lapse.h"
#include "mgmt.h"
#include "mgmt_backup.h"

#define FILES_SHOWN 1000

static int is(const char *m, const char *want) { return !strcmp(m, want); }
static int get(const char *m) { return is(m, "GET") || is(m, "HEAD"); }

static double secs(uint64_t us) { return (double)us / 1e6; }

static int bad_request(struct mg_connection *conn, const char *path, const char *msg)
{
    schema_errors_t e = { 0 };
    schema_error(&e, path, "%s", msg);
    return send_error(conn, 400, "invalid request", &e);
}

static void add_time(cJSON *o, const char *k, time_t t)
{
    if (t) cJSON_AddNumberToObject(o, k, (double)t);
    else cJSON_AddNullToObject(o, k);
}

static cJSON *events_json(unsigned mask)
{
    cJSON *a = cJSON_CreateArray();
    for (int i = 1; i < BAK_EV_TYPES; ++i)
        if (mask & (1u << i)) cJSON_AddItemToArray(a, cJSON_CreateString(bak_event_names[i]));
    return a;
}

static cJSON *cams_json(uint64_t mask)
{
    cJSON *a = cJSON_CreateArray();
    for (int i = 0; i < BAK_CAMS; ++i)
        if (mask & (1ull << i)) cJSON_AddItemToArray(a, cJSON_CreateNumber(i + 1));
    return a;
}

static cJSON *job_json(const bak_job_t *j)
{
    cJSON *d = cJSON_CreateObject();
    cJSON_AddNumberToObject(d, "id", j->id);
    cJSON_AddStringToObject(d, "state", bak_state_name(j->state));
    cJSON_AddStringToObject(d, "dest", j->dest);
    cJSON_AddStringToObject(d, "label", j->label);
    cJSON_AddStringToObject(d, "dir", j->dir);
    cJSON_AddStringToObject(d, "user", j->user);
    cJSON_AddItemToObject(d, "cameras", cams_json(j->cams));
    cJSON_AddNumberToObject(d, "from", secs(j->from_us));
    cJSON_AddNumberToObject(d, "to", secs(j->to_us));
    cJSON_AddItemToObject(d, "events", events_json(j->events));
    cJSON_AddStringToObject(d, "layout", bak_layout_name(j->layout));
    cJSON_AddStringToObject(d, "gaps", bak_gaps_name(j->gaps));
    cJSON_AddBoolToObject(d, "eject", j->eject);
    cJSON_AddBoolToObject(d, "ejected", j->ejected);
    /* mgmt_backup.c puts why an unmount asked for did not come off after the summary */
    const char *left = j->ejected ? NULL : strstr(j->msg, "not unmounted: ");
    if (left) cJSON_AddStringToObject(d, "eject_note", left);
    cJSON_AddBoolToObject(d, "planned", j->planned);
    cJSON_AddNumberToObject(d, "files_total", j->n_files);
    cJSON_AddNumberToObject(d, "files_done", j->files_done);
    cJSON_AddNumberToObject(d, "files_failed", j->files_failed);
    if (j->cur >= 0) cJSON_AddNumberToObject(d, "current", j->cur);
    else cJSON_AddNullToObject(d, "current");
    cJSON_AddNumberToObject(d, "bytes_total", (double)j->total_bytes);
    cJSON_AddNumberToObject(d, "bytes_done", (double)j->done_bytes);
    cJSON_AddNumberToObject(d, "current_bytes", (double)j->cur_bytes);
    cJSON_AddNumberToObject(d, "current_estimate", (double)j->cur_est);
    cJSON_AddNumberToObject(d, "progress",
                            j->state == BAK_DONE ? 100.0
                            : j->total_bytes ? fmin(99.9, (double)j->done_bytes * 100.0 / (double)j->total_bytes)
                                             : 0);
    cJSON_AddNumberToObject(d, "speed", j->bps);
    if (j->eta >= 0 && j->state == BAK_RUNNING) cJSON_AddNumberToObject(d, "eta", (double)j->eta);
    else cJSON_AddNullToObject(d, "eta");
    cJSON_AddBoolToObject(d, "held", j->held);
    add_time(d, "created", j->created);
    add_time(d, "started", j->started);
    add_time(d, "finished", j->finished);
    cJSON_AddStringToObject(d, "message", j->msg);
    return d;
}

static const char *file_state(int s)
{
    static const char *const n[] = { "waiting", "writing", "done", "failed", "empty" };
    return s >= 0 && s <= BAK_F_EMPTY ? n[s] : "?";
}

static cJSON *dest_json(const bak_dest_t *x)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "id", x->id);
    cJSON_AddStringToObject(o, "label", x->label);
    cJSON_AddStringToObject(o, "mount", x->mnt);
    cJSON_AddStringToObject(o, "fs", x->fs);
    cJSON_AddNumberToObject(o, "total", (double)x->total);
    cJSON_AddNumberToObject(o, "available", (double)x->avail);
    cJSON_AddBoolToObject(o, "removable", x->removable);
    cJSON_AddBoolToObject(o, "usable", x->usable);
    cJSON_AddBoolToObject(o, "split_4g", !strcmp(x->fs, "vfat"));
    cJSON_AddStringToObject(o, "why", x->why);
    return o;
}

/* ---- requests ---------------------------------------------------------------------------------- */

static int destinations(struct mg_connection *conn, const char *m, const char *rest)
{
    if (!*rest) {
        if (!get(m)) return method_not_allowed(conn, "GET, HEAD");
        bak_dest_t *d = calloc(MGMT_DESTS_MAX, sizeof *d);
        if (!d) return send_error(conn, 500, "out of memory", NULL);
        int n = mgmt_backup_dests(d, MGMT_DESTS_MAX);
        cJSON *doc = cJSON_CreateObject();
        cJSON *a = cJSON_AddArrayToObject(doc, "destinations");
        for (int i = 0; i < n; ++i) cJSON_AddItemToArray(a, dest_json(&d[i]));
        free(d);
        return send_json(conn, 200, doc);
    }
    /* /<id>/eject */
    const char *sl = strchr(rest + 1, '/');
    if (*rest != '/' || !sl || strcmp(sl, "/eject") || sl - rest - 1 <= 0 || sl - rest - 1 >= 32)
        return send_error(conn, 404, "not found", NULL);
    if (!is(m, "POST")) return method_not_allowed(conn, "POST");
    char id[32], err[256] = "";
    snprintf(id, sizeof id, "%.*s", (int)(sl - rest - 1), rest + 1);
    int rc = mgmt_backup_eject(id, err, sizeof err);
    if (rc > 0) {
        cJSON *d = cJSON_CreateObject();
        cJSON_AddNumberToObject(d, "job", rc);
        return send_json(conn, 202, d);
    }
    if (rc == MGMT_EUNMANAGED) return send_error(conn, 501, "not a system vigild manages", NULL);
    return send_error(conn, rc == MGMT_EBUSY ? 409 : 400, err, NULL);
}

/* A query variable. */
static int qvar(struct mg_connection *conn, const char *name, char *out, size_t cap)
{
    const char *q = mg_get_request_info(conn)->query_string;
    out[0] = 0;
    return q && mg_get_var(q, strlen(q), name, out, cap) >= 0 ? 0 : -1;
}

static int parse_time(const char *s, uint64_t *us)
{
    char *end;
    double d = strtod(s, &end);
    if (!*s || *end || !(d >= 0) || d > 4e12) return -1;
    *us = (uint64_t)llround(d * 1e6);
    return 0;
}

/* "1,2,5" or "all" -> bits. 0 when bad. */
static uint64_t parse_cams(const char *s)
{
    if (!strcmp(s, "all")) return (1ull << BAK_CAMS) - 1;
    uint64_t m = 0;
    while (*s) {
        char *end;
        long c = strtol(s, &end, 10);
        if (end == s || c < 1 || c > BAK_CAMS) return 0;
        m |= 1ull << (c - 1);
        s = *end == ',' ? end + 1 : end;
        if (*end && *end != ',') return 0;
    }
    return m;
}

/* "motion,human" or "any" -> bits; -1 when a name is unknown. */
static long parse_events(const char *s)
{
    if (!*s) return 0;
    if (!strcmp(s, "any") || !strcmp(s, "all")) return (long)((1u << BAK_EV_TYPES) - 2);
    unsigned m = 0;
    char buf[256];
    snprintf(buf, sizeof buf, "%s", s);
    for (char *save, *t = strtok_r(buf, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
        unsigned b = bak_event_bit(t);
        if (!b) return -1;
        m |= b;
    }
    return (long)m;
}

static int search(struct mg_connection *conn, const char *m)
{
    if (!get(m)) return method_not_allowed(conn, "GET, HEAD");
    char v[256];
    bak_query_t q = { 0 };
    qvar(conn, "cameras", v, sizeof v);
    if (!(q.cams = parse_cams(v[0] ? v : "all"))) return bad_request(conn, "cameras", "1..36, a list, or all");
    qvar(conn, "stream", v, sizeof v);
    if (!v[0] || !strcmp(v, "main")) q.stream = 0;
    else if (!strcmp(v, "sub")) q.stream = 1;
    else return bad_request(conn, "stream", "main or sub");
    if (qvar(conn, "from", v, sizeof v) < 0 || parse_time(v, &q.from_us) < 0)
        return bad_request(conn, "from", "a Unix time required");
    if (qvar(conn, "to", v, sizeof v) < 0 || parse_time(v, &q.to_us) < 0 || q.to_us <= q.from_us)
        return bad_request(conn, "to", "a Unix time after from required");
    qvar(conn, "events", v, sizeof v);
    long ev = parse_events(v);
    if (ev < 0) return bad_request(conn, "events", "event types (motion, human, ...) or any");
    q.events = (unsigned)ev;
    q.pre_s = 5;
    q.post_s = 10;
    if (!bak_have_source()) return send_error(conn, 503, "no recordings here", NULL);
    bak_row_t *r;
    int n = bak_search(&q, &r);
    if (n < 0) return send_error(conn, 503, "no recordings here", NULL);
    cJSON *doc = cJSON_CreateObject();
    cJSON *a = cJSON_AddArrayToObject(doc, "spans");
    uint64_t total = 0;
    for (int i = 0; i < n; ++i) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "camera", r[i].cam);
        cJSON_AddStringToObject(o, "stream", r[i].stream ? "sub" : "main");
        cJSON_AddNumberToObject(o, "from", secs(r[i].from_us));
        cJSON_AddNumberToObject(o, "to", secs(r[i].to_us));
        cJSON_AddNumberToObject(o, "bytes", (double)r[i].bytes);
        cJSON_AddStringToObject(o, "kind", r[i].event ? "event" : "continuous");
        cJSON_AddItemToObject(o, "events", events_json(r[i].events));
        cJSON_AddItemToArray(a, o);
        total += r[i].bytes;
    }
    free(r);
    cJSON_AddNumberToObject(doc, "bytes", (double)total);
    return send_json(conn, 200, doc);
}

static int jtime(const cJSON *o, const char *k, uint64_t *us)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    if (!cJSON_IsNumber(v) || !(v->valuedouble >= 0) || v->valuedouble > 4e12) return -1;
    *us = (uint64_t)llround(v->valuedouble * 1e6);
    return 0;
}

static int jstream(const cJSON *o, int dflt)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, "stream");
    if (!v) return dflt;
    if (!cJSON_IsString(v)) return -1;
    return !strcmp(v->valuestring, "main") ? 0 : !strcmp(v->valuestring, "sub") ? 1 : -1;
}

static const char *jstr(const cJSON *o, const char *k, const char *dflt)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsString(v) ? v->valuestring : dflt;
}

static int create(struct mg_connection *conn)
{
    size_t len = 0;
    int status = 0;
    char *body = read_body(conn, &len, &status);
    if (!body) return send_error(conn, status, status == 413 ? "body too large" : "out of memory", NULL);
    cJSON *b = len ? cJSON_ParseWithLength(body, len) : NULL;
    free(body);
    if (!cJSON_IsObject(b)) {
        cJSON_Delete(b);
        return send_error(conn, 400, "the body must be a JSON object", NULL);
    }
    bak_req_t *r = calloc(1, sizeof *r);
    if (!r) {
        cJSON_Delete(b);
        return send_error(conn, 500, "out of memory", NULL);
    }
    const char *bad = NULL, *why = NULL;
    int stream = jstream(b, 0);
    if (stream < 0) bad = "stream", why = "main or sub";
    const cJSON *spans = cJSON_GetObjectItemCaseSensitive(b, "spans");
    if (!bad && spans) {
        /* The ranges as chosen (the search's spans). */
        if (!cJSON_IsArray(spans) || cJSON_GetArraySize(spans) > BAK_ITEMS_MAX)
            bad = "spans", why = "a list of {camera, from, to}, 256 at most";
        const cJSON *s;
        cJSON_ArrayForEach(s, spans)
        {
            if (bad) break;
            const cJSON *c = cJSON_GetObjectItemCaseSensitive(s, "camera");
            bak_item_t *it = &r->items[r->n++];
            it->stream = jstream(s, stream);
            if (!cJSON_IsNumber(c) || c->valueint < 1 || c->valueint > BAK_CAMS || it->stream < 0 ||
                jtime(s, "from", &it->from_us) < 0 || jtime(s, "to", &it->to_us) < 0 || it->to_us <= it->from_us)
                bad = "spans", why = "each {camera: 1..36, from, to (after from), stream}";
            else it->cam = c->valueint;
        }
    } else if (!bad) {
        /* Cameras over one range. */
        const cJSON *cams = cJSON_GetObjectItemCaseSensitive(b, "cameras"), *c;
        uint64_t from, to;
        uint64_t mask = 0;
        if (cJSON_IsString(cams) && !strcmp(cams->valuestring, "all")) mask = (1ull << BAK_CAMS) - 1;
        else if (cJSON_IsArray(cams)) {
            cJSON_ArrayForEach(c, cams)
            {
                if (!cJSON_IsNumber(c) || c->valueint < 1 || c->valueint > BAK_CAMS) {
                    mask = 0;
                    break;
                }
                mask |= 1ull << (c->valueint - 1);
            }
        }
        if (!mask) bad = "cameras", why = "a list of cameras (1..36), or \"all\"";
        else if (jtime(b, "from", &from) < 0) bad = "from", why = "a Unix time required";
        else if (jtime(b, "to", &to) < 0 || to <= from) bad = "to", why = "a Unix time after from required";
        else
            for (int i = 0; i < BAK_CAMS; ++i)
                if (mask & (1ull << i)) r->items[r->n++] = (bak_item_t){ i + 1, stream, from, to };
    }
    const cJSON *ev = cJSON_GetObjectItemCaseSensitive(b, "events");
    if (!bad && cJSON_IsTrue(ev)) r->events = (1u << BAK_EV_TYPES) - 2;
    else if (!bad && cJSON_IsArray(ev)) {
        const cJSON *e;
        cJSON_ArrayForEach(e, ev)
        {
            unsigned bit = cJSON_IsString(e) ? bak_event_bit(e->valuestring) : 0;
            if (!bit) bad = "events", why = "event types (motion, human, ...), or true for any";
            r->events |= bit;
        }
    } else if (!bad && ev && !cJSON_IsFalse(ev) && !cJSON_IsNull(ev))
        bad = "events", why = "event types (motion, human, ...), or true for any";
    if (!bad && (r->layout = bak_layout_parse(jstr(b, "layout", ""))) < 0) bad = "layout", why = "frag or faststart";
    if (!bad && (r->gaps = bak_gaps_parse(jstr(b, "gaps", ""))) < 0) bad = "gaps", why = "keep, remove or split";
    const cJSON *pre = cJSON_GetObjectItemCaseSensitive(b, "pre"), *post = cJSON_GetObjectItemCaseSensitive(b, "post");
    if (cJSON_IsNumber(pre) && pre->valueint >= 0 && pre->valueint <= 600) r->pre_s = (unsigned)pre->valueint;
    if (cJSON_IsNumber(post) && post->valueint >= 0 && post->valueint <= 600) r->post_s = (unsigned)post->valueint;
    const cJSON *split = cJSON_GetObjectItemCaseSensitive(b, "split_mb");
    if (!bad && split && !cJSON_IsNull(split)) {
        if (!cJSON_IsNumber(split) || split->valuedouble < 0 || split->valuedouble > 1048576)
            bad = "split_mb", why = "files at most this many MB (0: auto, under 4 GB on vfat)";
        else r->split_bytes = (uint64_t)split->valuedouble << 20;
    }
    const cJSON *tl = cJSON_GetObjectItemCaseSensitive(b, "timelapse");
    if (!bad && tl && !cJSON_IsNull(tl) && !cJSON_IsObject(tl)) bad = "timelapse", why = "a speed (times faster) or a length (s)";
    if (!bad && cJSON_IsObject(tl)) {
        const cJSON *sp = cJSON_GetObjectItemCaseSensitive(tl, "speed"), *ln = cJSON_GetObjectItemCaseSensitive(tl, "length");
        if (cJSON_IsNumber(sp)) r->lapse = sp->valuedouble;
        else if (cJSON_IsNumber(ln)) r->lapse_s = ln->valuedouble;
        if (!(r->lapse >= 1 && r->lapse <= LAPSE_SPEED_MAX) && !(r->lapse_s >= 1 && r->lapse_s <= 86400))
            bad = "timelapse", why = "a speed (times faster) or a length (s)";
        else if (lapse_hours_parse(jstr(tl, "hours", ""), &r->day_a, &r->day_b) < 0)
            bad = "timelapse", why = "hours: 08:00-18:00";
    }
    r->eject = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(b, "eject"));
    char dest[160];
    snprintf(dest, sizeof dest, "%s", jstr(b, "dest", ""));
    cJSON_Delete(b);
    if (!bad && !dest[0]) bad = "dest", why = "a destination (GET /api/v1/backup/destinations)";
    if (bad) {
        free(r);
        return bad_request(conn, bad, why);
    }
    snprintf(r->user, sizeof r->user, "%s", api_request_user());
    char err[256] = "";
    int id = mgmt_backup_start(r, dest, err, sizeof err);
    free(r);
    if (id <= 0) {
        if (strstr(err, "no recordings")) return send_error(conn, 503, err, NULL);
        return send_error(conn, id == MGMT_EBUSY ? 409 : 400, err, NULL);
    }
    bak_job_t j;
    bak_job((unsigned)id, &j, NULL, 0, 0, NULL);
    return send_json(conn, 202, job_json(&j));
}

static int jobs(struct mg_connection *conn, const char *m, const char *rest)
{
    if (!*rest) {
        if (is(m, "POST")) return create(conn);
        if (!get(m)) return method_not_allowed(conn, "GET, HEAD, POST");
        bak_job_t list[BAK_JOBS];
        int n = bak_jobs(list, BAK_JOBS);
        cJSON *doc = cJSON_CreateObject();
        cJSON *a = cJSON_AddArrayToObject(doc, "jobs");
        for (int i = 0; i < n; ++i) cJSON_AddItemToArray(a, job_json(&list[i]));
        return send_json(conn, 200, doc);
    }
    char *end;
    long id = rest[0] == '/' ? strtol(rest + 1, &end, 10) : 0;
    bak_job_t j;
    if (id <= 0 || *end || bak_job((unsigned)id, &j, NULL, 0, 0, NULL) < 0)
        return send_error(conn, 404, "no such backup", NULL);
    if (is(m, "DELETE")) {
        /* Under way: cancelled (its file under way removed); ended: forgotten. */
        if (j.state <= BAK_RUNNING) bak_cancel((unsigned)id);
        else bak_forget((unsigned)id);
        if (bak_job((unsigned)id, &j, NULL, 0, 0, NULL) < 0) {
            cJSON *d = cJSON_CreateObject();
            cJSON_AddNumberToObject(d, "id", (double)id);
            cJSON_AddStringToObject(d, "state", "forgotten");
            return send_json(conn, 200, d);
        }
        return send_json(conn, 200, job_json(&j));
    }
    if (!get(m)) return method_not_allowed(conn, "GET, HEAD, DELETE");
    bak_file_t *f = calloc(FILES_SHOWN, sizeof *f);
    if (!f) return send_error(conn, 500, "out of memory", NULL);
    int nf = 0;
    bak_job((unsigned)id, &j, f, 0, FILES_SHOWN, &nf);
    cJSON *d = job_json(&j);
    cJSON *a = cJSON_AddArrayToObject(d, "files");
    for (int i = 0; i < nf; ++i) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "name", f[i].name);
        cJSON_AddNumberToObject(o, "camera", f[i].cam);
        cJSON_AddStringToObject(o, "stream", f[i].stream ? "sub" : "main");
        cJSON_AddNumberToObject(o, "from", secs(f[i].from_us));
        cJSON_AddNumberToObject(o, "to", secs(f[i].to_us));
        cJSON_AddNumberToObject(o, "bytes", (double)f[i].bytes);
        cJSON_AddNumberToObject(o, "estimate", (double)f[i].est);
        cJSON_AddStringToObject(o, "state", file_state(f[i].state));
        cJSON_AddItemToArray(a, o);
    }
    free(f);
    return send_json(conn, 200, d);
}

int api_vbackup_request(struct mg_connection *conn, const char *uri, const char *m)
{
    if (strncmp(uri, "/api/v1/backup/", 15)) return 0;
    const char *r = uri + 15;
    if (!strncmp(r, "jobs", 4) && (!r[4] || r[4] == '/')) return jobs(conn, m, r + 4);
    if (!strncmp(r, "destinations", 12) && (!r[12] || r[12] == '/')) return destinations(conn, m, r + 12);
    if (!strcmp(r, "search")) return search(conn, m);
    if (!strcmp(r, "timelapse"))
        return !strcmp(m, "GET") ? api_rec_lapse(conn) : send_error(conn, 405, "GET only", NULL);
    return send_error(conn, 404, "not found", NULL);
}
