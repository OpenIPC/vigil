/* SPDX-License-Identifier: GPL-3.0-or-later */
/* api_fw.c — the firmware upgrade over HTTP (docs/api.md, "Firmware"):
 * the build that runs and what is on offer, the online check, and an
 * upgrade from an upload, a build of the manifest or an archive on a
 * disk, through mgmt.h as the screen's Upgrade page does.
 *
 * An upload is streamed into the file mgmt_fw_upload_begin names, in
 * chunks, never held in memory: /tmp is RAM, and the archive is already
 * there once. */
#define _DEFAULT_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include "civetweb.h"
#include "cJSON.h"

#include "api_int.h"
#include "mgmt.h"
#include "sys.h"
#include "sys_fwup.h"

#ifndef VIGIL_VERSION
#define VIGIL_VERSION "dev"
#endif
#ifndef VIGIL_HASH
#define VIGIL_HASH ""
#endif

#define CHUNK (32u << 10)

static int is(const char *m, const char *want) { return !strcmp(m, want); }
static int get(const char *m) { return is(m, "GET") || is(m, "HEAD"); }

static void add_time(cJSON *o, const char *k, long long t)
{
    if (t) cJSON_AddNumberToObject(o, k, (double)t);
    else cJSON_AddNullToObject(o, k);
}

static void add_str_or_null(cJSON *o, const char *k, const char *v)
{
    if (v && *v) cJSON_AddStringToObject(o, k, v);
    else cJSON_AddNullToObject(o, k);
}

static cJSON *build_json(const fw_build_t *b)
{
    cJSON *o = cJSON_CreateObject();
    add_str_or_null(o, "build", b->id);
    add_str_or_null(o, "version", b->version);
    add_str_or_null(o, "platform", b->platform);
    add_str_or_null(o, "soc", b->soc);
    add_str_or_null(o, "openipc", b->openipc);
    add_time(o, "date", (long long)fw_id_date(b->id));
    return o;
}

static const char *source_name(int s)
{
    return s == FWU_SRC_UPLOAD ? "upload" : s == FWU_SRC_ONLINE ? "online" : s == FWU_SRC_FILE ? "file" : "none";
}

cJSON *api_fw_status_json(void)
{
    mgmt_fw_status_t st;
    mgmt_fw_status(&st);
    return api_fw_json(&st);
}

cJSON *api_fw_json(const mgmt_fw_status_t *s)
{
    const mgmt_fw_status_t st = *s;
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "state", mgmt_fw_state_name(st.state));
    cJSON_AddStringToObject(o, "source", source_name(st.source));
    cJSON_AddStringToObject(o, "what", st.what);
    cJSON_AddBoolToObject(o, "wipe", st.wipe);
    cJSON_AddNumberToObject(o, "percent", st.percent);
    cJSON_AddStringToObject(o, "stage", st.stage);
    cJSON_AddStringToObject(o, "message", st.msg);
    cJSON_AddNumberToObject(o, "bytes", (double)st.bytes);
    cJSON_AddNumberToObject(o, "total", (double)st.total);
    cJSON_AddItemToObject(o, "from", build_json(&st.from));
    cJSON *to = cJSON_AddObjectToObject(o, "to");
    add_str_or_null(to, "build", st.to_id);
    add_str_or_null(to, "text", st.to);
    add_str_or_null(to, "note", st.note);
    add_str_or_null(to, "kernel", st.kernel);
    add_time(to, "kernel_time", st.kernel_time);
    cJSON_AddNumberToObject(to, "size", (double)st.size);
    cJSON_AddStringToObject(o, "sysupgrade", st.su_stage ? fw_su_stage_name(st.su_stage) : "");
    cJSON_AddBoolToObject(o, "written", st.written);
    add_time(o, "started", (long long)st.started);
    add_time(o, "finished", (long long)st.finished);
    return o;
}

/* What makes an "upgrade" WebSocket message worth sending: anything the
 * page shows moved. */
void api_fw_signature(const mgmt_fw_status_t *s, char *out, size_t cap)
{
    const mgmt_fw_status_t st = *s;
    snprintf(out, cap, "%d|%d|%llu|%.60s|%.120s|%.40s", (int)st.state, st.percent, st.bytes >> 16, st.stage, st.msg,
             st.to_id);
}

void api_fw_feed_init(api_fw_feed_t *f, unsigned long long cursor, const mgmt_fw_status_t *now)
{
    f->cursor = cursor;
    f->state = now->state;
    api_fw_signature(now, f->last, sizeof f->last);
}

void api_fw_feed(api_fw_feed_t *f, int (*next)(unsigned long long *, mgmt_fw_status_t *, unsigned *),
                 void (*now)(mgmt_fw_status_t *), void (*send)(cJSON *doc, void *ctx), void *ctx)
{
    mgmt_fw_status_t st;
    char sig[sizeof f->last];
    unsigned lost = 0, m = 0;
    while (next(&f->cursor, &st, &m)) {
        lost += m;
        api_fw_signature(&st, sig, sizeof sig);
        if (strcmp(sig, f->last) || lost) {
            if (send) {
                cJSON *doc = api_fw_json(&st);
                if (lost) cJSON_AddNumberToObject(doc, "missed", lost);
                send(doc, ctx);
            }
            lost = 0;
        }
        memcpy(f->last, sig, sizeof sig);
        f->state = st.state;
    }
    /* A state newer than the queue gave waits for the queue's next turn. */
    now(&st);
    api_fw_signature(&st, sig, sizeof sig);
    if ((int)st.state == f->state && strcmp(sig, f->last)) {
        if (send) send(api_fw_json(&st), ctx);
        memcpy(f->last, sig, sizeof sig);
    }
}

static cJSON *offer_json(const fw_offer_t *o, const fw_build_t *cur)
{
    cJSON *d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "build", o->id);
    add_time(d, "date", (long long)fw_id_date(o->id));
    cJSON_AddNumberToObject(d, "size", (double)o->size);
    cJSON_AddStringToObject(d, "flash", o->flash);
    cJSON_AddStringToObject(d, "url", o->url);
    cJSON_AddBoolToObject(d, "current", cur->id[0] && !strcmp(cur->id, o->id));
    return d;
}

static cJSON *online_json(const fw_build_t *cur)
{
    mgmt_fw_online_t *on = malloc(sizeof *on);
    if (!on) return cJSON_CreateNull();
    mgmt_fw_online(on);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "running", on->running);
    add_time(o, "checked", (long long)on->checked);
    if (on->checked) {
        cJSON_AddBoolToObject(o, "ok", on->ok);
        add_str_or_null(o, "error", on->error);
        cJSON_AddStringToObject(o, "manifest", on->url);
        cJSON_AddStringToObject(o, "platform", on->index.key);
        /* a lite build whose SoC is built ultimate only: its ultimate offered */
        cJSON_AddBoolToObject(o, "to_ultimate", on->index.to_ultimate);
        cJSON_AddBoolToObject(o, "listed", on->index.listed);
        static const char *const CH[] = { "nightly", "latest" };
        for (int i = 0; i < 2; ++i) {
            const fw_offer_t *x = fw_index_pick(&on->index, CH[i]);
            if (x) cJSON_AddItemToObject(o, CH[i], offer_json(x, cur));
            else cJSON_AddNullToObject(o, CH[i]);
        }
        cJSON *b = cJSON_AddArrayToObject(o, "builds");
        for (int i = 0; i < on->index.n; ++i) cJSON_AddItemToArray(b, offer_json(&on->index.b[i], cur));
        cJSON_AddNumberToObject(o, "more", on->index.more);
    }
    free(on);
    return o;
}

static int firmware(struct mg_connection *conn, const char *m)
{
    if (!get(m)) return method_not_allowed(conn, "GET, HEAD");
    fw_build_t cur;
    fw_current(&cur);
    cJSON *d = cJSON_CreateObject();
    cJSON_AddBoolToObject(d, "managed", sys_managed());
    cJSON_AddItemToObject(d, "current", build_json(&cur));
    cJSON_AddStringToObject(d, "vigil", VIGIL_VERSION);
    cJSON_AddStringToObject(d, "vigil_hash", VIGIL_HASH);
    cJSON_AddItemToObject(d, "online", online_json(&cur));
    fw_file_t *f = calloc(FW_FILES, sizeof *f);
    int others = 0, n = f && sys_managed() ? fw_find_archives(cur.soc, f, FW_FILES, &others) : 0;
    cJSON *a = cJSON_AddArrayToObject(d, "archives");
    for (int i = 0; i < n; ++i) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "path", f[i].path);
        cJSON_AddNumberToObject(o, "size", (double)f[i].size);
        add_time(o, "mtime", f[i].mtime);
        cJSON_AddStringToObject(o, "soc", f[i].soc);
        cJSON_AddBoolToObject(o, "ours", f[i].ours);
        cJSON_AddItemToArray(a, o);
    }
    free(f);
    cJSON_AddNumberToObject(d, "other_archives", others);
    cJSON_AddItemToObject(d, "upgrade", api_fw_status_json());
    fw_hist_t h[FW_HIST];
    int nh = fw_history(h, FW_HIST);
    cJSON *hist = cJSON_AddArrayToObject(d, "history");
    for (int i = 0; i < nh; ++i) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "time", h[i].when);
        cJSON_AddStringToObject(o, "from", h[i].from);
        cJSON_AddStringToObject(o, "to", h[i].to);
        cJSON_AddStringToObject(o, "door", h[i].door);
        cJSON_AddItemToArray(hist, o);
    }
    return send_json(conn, 200, d);
}

/* A mgmt_fw_* error as an answer. */
static int refused(struct mg_connection *conn, int rc, const char *err)
{
    switch (rc) {
    case MGMT_EUNMANAGED:
        return send_error(conn, 409, "vigild does not manage this system (it is not OpenIPC firmware)", NULL);
    case MGMT_EBUSY: return send_error(conn, 409, err && *err ? err : "busy", NULL);
    case MGMT_EINVAL: {
        schema_errors_t e = { 0 };
        schema_error(&e, "", "%s", err && *err ? err : "invalid");
        return send_error(conn, 400, "invalid request", &e);
    }
    default:
        /* Short of RAM or room in /tmp: the request was fine, the box is full. */
        return send_error(conn, err && (strstr(err, "memory") || strstr(err, "room")) ? 507 : 500,
                          err && *err ? err : "failed", NULL);
    }
}

static int accepted(struct mg_connection *conn)
{
    return send_json(conn, 202, api_fw_status_json());
}

/* A yes/no from a query string or a form field: "1", "true", "yes". */
static int truthy(const char *v) { return v && (!strcmp(v, "1") || !strcasecmp(v, "true") || !strcasecmp(v, "yes")); }

static int query_flag(struct mg_connection *conn, const char *name, int dflt)
{
    const char *q = mg_get_request_info(conn)->query_string;
    char v[16];
    if (!q || mg_get_var(q, strlen(q), name, v, sizeof v) < 0) return dflt;
    return truthy(v);
}

/* ---- uploads ---------------------------------------------------------------------------------- */

typedef struct {
    struct mg_connection *conn;
    int  wipe, confirm;
    int  fd;                        /* the file, once its part began */
    int  began, in_file, failed;
    unsigned long long got, size;
    char err[256];
    int  rc;                        /* mgmt_fw_upload_begin's, when it refused */
    char name[96];
} upload_t;

static int up_begin(upload_t *u, const char *name)
{
    char path[512];
    u->rc = mgmt_fw_upload_begin(u->size, name, u->wipe, u->confirm, path, sizeof path, u->err, sizeof u->err);
    if (u->rc != MGMT_OK) return -1;
    u->began = 1;
    u->fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (u->fd < 0) {
        snprintf(u->err, sizeof u->err, "cannot write the upload: %s", strerror(errno));
        u->failed = 1;
        return -1;
    }
    return 0;
}

static int up_write(upload_t *u, const char *data, size_t len)
{
    if (u->failed) return -1;
    if (u->got + len > FW_MAX_BYTES) {
        snprintf(u->err, sizeof u->err, "the file is larger than any firmware archive (%llu MB)", FW_MAX_BYTES >> 20);
        u->failed = 1;
        return -1;
    }
    for (size_t done = 0; done < len;) {
        ssize_t w = write(u->fd, data + done, len - done);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) {
            snprintf(u->err, sizeof u->err, "/tmp is full: %s", strerror(errno));
            u->failed = 1;
            return -1;
        }
        done += (size_t)w;
    }
    u->got += len;
    if (mgmt_fw_upload_progress(u->got) < 0) {
        snprintf(u->err, sizeof u->err, "cancelled");
        u->failed = 1;
        return -1;
    }
    return 0;
}

/* The file is in: the upgrade goes on from it, or the upload is
 * forgotten. */
static int up_finish(upload_t *u, int ok)
{
    if (u->fd >= 0) {
        if (close(u->fd) < 0) ok = 0;
        u->fd = -1;
    }
    if (!u->began) return -1;
    if (ok && !u->got) {
        snprintf(u->err, sizeof u->err, "the file is empty");
        ok = 0;
    }
    mgmt_fw_upload_end(ok && !u->failed, u->err[0] ? u->err : NULL);
    return ok && !u->failed ? 0 : -1;
}

static int form_found(const char *key, const char *filename, char *path, size_t pathlen, void *user)
{
    (void)path;
    (void)pathlen;
    upload_t *u = user;
    u->in_file = 0;
    if (filename && *filename) {
        if (u->began) return MG_FORM_FIELD_STORAGE_SKIP;      /* one file */
        snprintf(u->name, sizeof u->name, "%s", filename);
        if (up_begin(u, filename) < 0) return MG_FORM_FIELD_STORAGE_ABORT;
        u->in_file = 1;
        return MG_FORM_FIELD_STORAGE_GET;
    }
    return !strcmp(key, "wipe") || !strcmp(key, "confirm") ? MG_FORM_FIELD_STORAGE_GET : MG_FORM_FIELD_STORAGE_SKIP;
}

static int form_get(const char *key, const char *value, size_t len, void *user)
{
    upload_t *u = user;
    if (u->in_file) return up_write(u, value, len) < 0 ? MG_FORM_FIELD_HANDLE_ABORT : MG_FORM_FIELD_HANDLE_GET;
    char v[16];
    snprintf(v, sizeof v, "%.*s", (int)(len < 15 ? len : 15), value ? value : "");
    if (key && !strcmp(key, "wipe")) u->wipe = truthy(v);
    else if (key && !strcmp(key, "confirm")) u->confirm = truthy(v);
    return MG_FORM_FIELD_HANDLE_NEXT;
}

static int upload(struct mg_connection *conn, int multipart)
{
    const struct mg_request_info *ri = mg_get_request_info(conn);
    upload_t u;
    memset(&u, 0, sizeof u);
    u.conn = conn;
    u.fd = -1;
    u.wipe = query_flag(conn, "wipe", 0);
    u.confirm = query_flag(conn, "confirm", 1);
    u.size = ri->content_length > 0 ? (unsigned long long)ri->content_length : 0;
    int ok = 0;
    if (multipart) {
        /* The request is a little larger than the file: the size is
         * checked as it comes. */
        u.size = 0;
        struct mg_form_data_handler fdh = { form_found, form_get, NULL, &u };
        int fields = mg_handle_form_request(conn, &fdh);
        if (!u.began && u.rc != MGMT_OK) return refused(conn, u.rc, u.err);
        if (!u.began) {
            schema_errors_t e = { 0 };
            schema_error(&e, "firmware", "no file in the form");
            return send_error(conn, 400, "invalid request", &e);
        }
        ok = fields > 0 && !u.failed;
        if (fields <= 0 && !u.err[0]) snprintf(u.err, sizeof u.err, "the upload was cut short");
    } else {
        if (up_begin(&u, "upload.tgz") < 0) {
            if (!u.began) return refused(conn, u.rc, u.err);
            up_finish(&u, 0);
            return send_error(conn, 500, u.err, NULL);
        }
        char *buf = malloc(CHUNK);
        if (!buf) {
            snprintf(u.err, sizeof u.err, "out of memory");
            up_finish(&u, 0);
            return send_error(conn, 500, u.err, NULL);
        }
        for (;;) {
            int r = mg_read(conn, buf, CHUNK);
            if (r <= 0) break;
            if (up_write(&u, buf, (size_t)r) < 0) break;
        }
        free(buf);
        ok = !u.failed && (!u.size || u.got == u.size);
        if (!ok && !u.err[0]) snprintf(u.err, sizeof u.err, "the upload was cut short (%llu of %llu bytes)", u.got,
                                       u.size);
    }
    if (up_finish(&u, ok) < 0) {
        schema_errors_t e = { 0 };
        schema_error(&e, "firmware", "%s", u.err[0] ? u.err : "the upload failed");
        return send_error(conn, !strncmp(u.err, "the file is larger", 18) ? 413 : 400, "upload failed", &e);
    }
    return accepted(conn);
}

static int upgrade(struct mg_connection *conn, const char *m)
{
    if (get(m)) {
        cJSON *d = api_fw_status_json();
        char *log = malloc(4096);
        if (log) {
            mgmt_fw_log(log, 4096);
            cJSON_AddStringToObject(d, "log", log);
            free(log);
        }
        return send_json(conn, 200, d);
    }
    if (!is(m, "POST")) return method_not_allowed(conn, "GET, HEAD, POST");
    const char *ct = mg_get_header(conn, "Content-Type");
    if (ct && !strncasecmp(ct, "multipart/form-data", 19)) return upload(conn, 1);
    if (!ct || strncasecmp(ct, "application/json", 16)) return upload(conn, 0);
    size_t len = 0;
    int status = 0;
    char *b = read_body(conn, &len, &status);
    if (!b) return send_error(conn, status, status == 413 ? "body too large" : "out of memory", NULL);
    cJSON *doc = len ? cJSON_ParseWithLength(b, len) : NULL;
    free(b);
    if (!cJSON_IsObject(doc)) {
        cJSON_Delete(doc);
        return send_error(conn, 400, "the body must be a JSON object", NULL);
    }
    const cJSON *ch = cJSON_GetObjectItemCaseSensitive(doc, "channel");
    const cJSON *bu = cJSON_GetObjectItemCaseSensitive(doc, "build");
    const cJSON *pa = cJSON_GetObjectItemCaseSensitive(doc, "path");
    const cJSON *wi = cJSON_GetObjectItemCaseSensitive(doc, "wipe");
    const cJSON *co = cJSON_GetObjectItemCaseSensitive(doc, "confirm");
    int n = cJSON_IsString(ch) + cJSON_IsString(bu) + cJSON_IsString(pa);
    if (n != 1 || (wi && !cJSON_IsBool(wi)) || (co && !cJSON_IsBool(co))) {
        cJSON_Delete(doc);
        schema_errors_t e = { 0 };
        schema_error(&e, "", "one of channel, build or path (strings); wipe and confirm are booleans");
        return send_error(conn, 400, "invalid request", &e);
    }
    char err[256];
    int rc;
    if (cJSON_IsString(ch) && strcmp(ch->valuestring, "nightly") && strcmp(ch->valuestring, "latest")) {
        rc = MGMT_EINVAL;
        snprintf(err, sizeof err, "channel: nightly or latest");
    } else {
        int src = cJSON_IsString(pa) ? FWU_SRC_FILE : FWU_SRC_ONLINE;
        const char *what = cJSON_IsString(pa) ? pa->valuestring : cJSON_IsString(ch) ? ch->valuestring : bu->valuestring;
        rc = mgmt_fw_start(src, what, cJSON_IsTrue(wi), co ? cJSON_IsTrue(co) : 1, err, sizeof err);
    }
    cJSON_Delete(doc);
    if (rc != MGMT_OK) return refused(conn, rc, err);
    return accepted(conn);
}

int api_fw_request(struct mg_connection *conn, const char *uri, const char *m)
{
    if (!strcmp(uri, "/api/v1/system/firmware")) return firmware(conn, m);
    if (!strcmp(uri, "/api/v1/system/firmware/check")) {
        if (!is(m, "POST")) return method_not_allowed(conn, "POST");
        char err[256];
        int rc = mgmt_fw_check(err, sizeof err);
        if (rc != MGMT_OK) return refused(conn, rc, err);
        cJSON *d = cJSON_CreateObject();
        cJSON_AddBoolToObject(d, "running", 1);
        return send_json(conn, 202, d);
    }
    if (!strcmp(uri, "/api/v1/system/firmware/upgrade")) return upgrade(conn, m);
    if (!strncmp(uri, "/api/v1/system/firmware/upgrade/", 32)) {
        const char *a = uri + 32;
        if (!is(m, "POST")) return method_not_allowed(conn, "POST");
        char err[256] = "";
        int rc;
        /* {"started": t}: only the upgrade whose status says so (the one a
         * client asked about); no body or none: whichever waits. */
        long long started = 0;
        if (!strcmp(a, "confirm") || !strcmp(a, "cancel")) {
            size_t len;
            int status;
            char *b = read_body(conn, &len, &status);
            if (!b) return send_error(conn, status, status == 413 ? "body too large" : "cannot read the body", NULL);
            cJSON *doc = len ? cJSON_ParseWithLength(b, len) : NULL;
            free(b);
            const cJSON *s = doc ? cJSON_GetObjectItemCaseSensitive(doc, "started") : NULL;
            int bad = (len && !cJSON_IsObject(doc)) || (s && (!cJSON_IsNumber(s) || s->valuedouble < 0 || s->valuedouble > 4e12));
            if (s && !bad) started = (long long)s->valuedouble;
            cJSON_Delete(doc);
            if (bad) return send_error(conn, 400, "a JSON object: {\"started\": the upgrade's started}, or none", NULL);
        }
        if (!strcmp(a, "confirm")) rc = mgmt_fw_confirm_at(started, err, sizeof err);
        else if (!strcmp(a, "cancel")) {
            rc = mgmt_fw_cancel_at(started);
            if (rc != MGMT_OK) snprintf(err, sizeof err, started ? "nothing to cancel: that upgrade is past its question, or another waits"
                                                                 : "nothing to cancel (sysupgrade cannot be stopped)");
        } else if (!strcmp(a, "dismiss")) {
            mgmt_fw_dismiss();
            rc = MGMT_OK;
        } else {
            return send_error(conn, 404, "not found", NULL);
        }
        if (rc != MGMT_OK) return send_error(conn, 409, err, NULL);
        return accepted(conn);
    }
    return 0;
}
