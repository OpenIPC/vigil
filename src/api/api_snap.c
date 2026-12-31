/* SPDX-License-Identifier: GPL-3.0-or-later */
/* api_snap.c — snapshots over the API (docs/api.md, Snapshots):
 *
 *   GET  /api/v1/channels/N/snapshot.jpg[?source=auto|camera|nvr]   a picture now (live)
 *        [&width=W&height=H&qfactor=Q]                              at a size, a quality
 *   GET  /image.jpg?ch=N[&width=W&height=H&qfactor=Q]   majestic's, on the web port (api_image_jpg)
 *   POST /api/v1/channels/N/snapshot[?source=...]                   one kept (live)
 *   GET  /api/v1/snapshots[?channel=N&limit=M]                      the kept ones (playback)
 *   GET  /api/v1/snapshots/<file>                                   one of them (playback)
 *   DELETE /api/v1/snapshots/<file>                                 (storage)
 *
 * Taking one is the app's (api_set_snapshots); the kept ones are files in
 * the snapshot directories (snap_store.h; a channel's in its disk group's,
 * snap_where.h), read here. */
#define _DEFAULT_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "civetweb.h"
#include "cJSON.h"

#include "api.h"
#include "api_int.h"
#include "channel.h"
#include "config.h"
#include "hal.h"
#include "ev_ram.h"
#include "snap_store.h"
#include "snap_where.h"
#include "rec_store.h"

#define LIST_MAX 2000
#define SIZED_MAX 2                 /* pictures at a size being made at once */

static const api_snapshot_ops_t *g_ops;

void api_set_snapshots(const api_snapshot_ops_t *ops) { g_ops = ops; }
const api_snapshot_ops_t *api_snapshot_ops(void) { return g_ops; }

/* The query's `key` in `out`: 0 (empty when not given), or -1 when its
 * value does not fit `out` (a value too long for any of ours: refused,
 * not taken as absent). */
static int query(struct mg_connection *conn, const char *key, char *out, size_t cap)
{
    const char *q = mg_get_request_info(conn)->query_string;
    out[0] = 0;
    int n = q ? mg_get_var(q, strlen(q), key, out, cap) : -1;
    if (n >= 0) return 0;
    out[0] = 0;
    return n == -2 ? -1 : 0;
}

static int send_jpeg_sized(struct mg_connection *conn, const unsigned char *p, size_t len, const char *source,
                           const char *filename, unsigned w, unsigned h)
{
    char cl[24], disp[96], wh[24];
    snprintf(cl, sizeof cl, "%zu", len);
    mg_response_header_start(conn, 200);
    mg_response_header_add(conn, "Content-Type", "image/jpeg", -1);
    mg_response_header_add(conn, "Content-Length", cl, -1);
    mg_response_header_add(conn, "Cache-Control", "no-store", -1);
    if (source) mg_response_header_add(conn, "X-Vigil-Source", source, -1);
    if (w && h) {
        snprintf(wh, sizeof wh, "%ux%u", w, h);
        mg_response_header_add(conn, "X-Vigil-Size", wh, -1);
    }
    if (filename) {
        snprintf(disp, sizeof disp, "inline; filename=\"%s\"", filename);
        mg_response_header_add(conn, "Content-Disposition", disp, -1);
    }
    mg_response_header_send(conn);
    if (strcmp(mg_get_request_info(conn)->request_method, "HEAD") != 0) mg_write(conn, p, len);
    return 200;
}

static int send_jpeg(struct mg_connection *conn, const unsigned char *p, size_t len, const char *source,
                     const char *filename)
{
    return send_jpeg_sized(conn, p, len, source, filename, 0, 0);
}

/* majestic's image.jpg parameters: width, height (pixels, 0 or absent as
 * it is), qfactor (1..99). 1 when any was given, 0 none, -1 a bad one
 * (`err` says which). */
static int size_of(struct mg_connection *conn, unsigned *w, unsigned *h, int *q, char *err, size_t cap)
{
    static const struct { const char *name; unsigned max; } p[] = { { "width", 8192 }, { "height", 8192 },
                                                                    { "qfactor", 99 } };
    unsigned v[3] = { 0, 0, 0 };
    int any = 0;
    for (int i = 0; i < 3; ++i) {
        char b[16];
        if (query(conn, p[i].name, b, sizeof b) < 0) {
            snprintf(err, cap, "%s: too long", p[i].name);
            return -1;
        }
        if (!b[0]) continue;
        char *end;
        unsigned long n = strtoul(b, &end, 10);
        if (b[0] < '0' || b[0] > '9' || *end || n > p[i].max || (i == 2 && n < 1)) {    /* "-1" wraps */
            snprintf(err, cap, "%s: %s..%u", p[i].name, i == 2 ? "1" : "0", p[i].max);
            return -1;
        }
        v[i] = (unsigned)n;
        any = 1;
    }
    *w = v[0];
    *h = v[1];
    *q = (int)v[2];
    return any;
}

/* A picture now, at a size if one was asked for. */
static int send_now(struct mg_connection *conn, int ch, const char *src)
{
    char used[32] = "", err[300];
    unsigned w, h, ow = 0, oh = 0;
    int q, status = 500;
    int sized = size_of(conn, &w, &h, &q, err, sizeof err);
    if (sized < 0) return send_error(conn, 400, err, NULL);
    if (!g_ops) return send_error(conn, 503, "snapshots are not available in this vigild", NULL);
    /* Each one holds a whole decoded picture for a while: a few at once,
     * the rest told to come back (both ports, any channel). */
    static atomic_int busy;
    if (sized && atomic_fetch_add(&busy, 1) >= SIZED_MAX) {
        atomic_fetch_sub(&busy, 1);
        return send_text(conn, 503, "{\"error\":\"busy: other pictures at a size are being made\"}\n", "Retry-After",
                         "1");
    }
    unsigned char *jpeg;
    size_t len;
    int rc = sized && g_ops->take_sized
                 ? g_ops->take_sized(ch - 1, src, w, h, q, &jpeg, &len, &ow, &oh, used, sizeof used, &status, err,
                                     sizeof err)
                 : g_ops->take(ch - 1, src, &jpeg, &len, used, sizeof used, &status, err, sizeof err);
    if (sized) atomic_fetch_sub(&busy, 1);
    if (rc < 0) return send_error(conn, status, err, NULL);
    rc = send_jpeg_sized(conn, jpeg, len, used, NULL, ow, oh);
    free(jpeg);
    return rc;
}

int api_image_jpg(struct mg_connection *conn)
{
    char b[16];
    int bad = query(conn, "ch", b, sizeof b) < 0;
    if (!bad && !b[0]) bad = query(conn, "channel", b, sizeof b) < 0;
    char *end = b;
    long ch = b[0] ? strtol(b, &end, 10) : 1;
    int max = hal_caps()->max_channels > 0 && hal_caps()->max_channels < CHANNEL_MAX ? hal_caps()->max_channels
                                                                                      : CHANNEL_MAX;
    if (bad || (b[0] && *end) || ch < 1 || ch > max) {
        char e[64];
        snprintf(e, sizeof e, "ch: 1..%d (this recorder's channels)", max);
        return send_error(conn, 400, e, NULL);
    }
    return send_now(conn, (int)ch, "auto");
}

static int source_of(struct mg_connection *conn, char *src, size_t cap)
{
    query(conn, "source", src, cap);
    if (!src[0]) snprintf(src, cap, "auto");
    return !strcmp(src, "auto") || !strcmp(src, "camera") || !strcmp(src, "nvr") ? 0 : -1;
}

static int take(struct mg_connection *conn, int ch, int keep)
{
    char src[16], used[32] = "", err[300], name[SNAP_NAME_MAX];
    if (source_of(conn, src, sizeof src) < 0) return send_error(conn, 400, "source: auto, camera or nvr", NULL);
    if (!g_ops) return send_error(conn, 503, "snapshots are not available in this vigild", NULL);
    int status = 500;
    if (keep) {
        if (g_ops->save(ch - 1, src, name, sizeof name, used, sizeof used, &status, err, sizeof err) < 0)
            return send_error(conn, status, err, NULL);
        cJSON *doc = cJSON_CreateObject();
        cJSON_AddStringToObject(doc, "file", name);
        cJSON_AddNumberToObject(doc, "channel", ch);
        cJSON_AddStringToObject(doc, "source", used);
        return send_json(conn, 201, doc);
    }
    return send_now(conn, ch, src);
}

/* The snapshot directories as the settings say (snap_where.h): 0, or -1
 * with the answer sent. */
static int snap_dirs_of(struct mg_connection *conn, snap_dirs_t *dirs, uint64_t *max_bytes, int *rc)
{
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) {
        *rc = send_error(conn, 500, "out of memory", NULL);
        return -1;
    }
    config_get(c);
    char dir[256], why[200];
    int n = snap_where_all(c, dirs);
    if (!n) snap_where(c, -1, dir, sizeof dir, why, sizeof why);
    if (max_bytes) *max_bytes = (uint64_t)c->snapshot.max_mb << 20;
    free(c);
    if (!n) {
        *rc = send_error(conn, 507, why, NULL);
        return -1;
    }
    return 0;
}

static int newest_first(const void *a, const void *b)
{
    const snap_file_t *x = a, *y = b;
    if (x->time != y->time) return x->time < y->time ? 1 : -1;
    return x->ms < y->ms ? 1 : x->ms > y->ms ? -1 : strcmp(x->name, y->name);
}

static int list(struct mg_connection *conn)
{
    char v[16];
    snap_dirs_t *dirs = malloc(sizeof *dirs);
    uint64_t max_bytes, total = 0;
    int rc;
    if (!dirs) return send_error(conn, 500, "out of memory", NULL);
    if (snap_dirs_of(conn, dirs, &max_bytes, &rc) < 0) {
        free(dirs);
        return rc;
    }
    query(conn, "channel", v, sizeof v);
    int only = v[0] ? atoi(v) : 0;
    query(conn, "limit", v, sizeof v);
    int limit = v[0] ? atoi(v) : 500;
    if (limit <= 0 || limit > LIST_MAX) limit = LIST_MAX;
    /* f holds the newest LIST_MAX so far and, after them, a directory's
     * newest LIST_MAX: merged, the newest LIST_MAX of all stay, so a full
     * directory listed first does not hide a later one's newer pictures. */
    snap_file_t *f = malloc(sizeof *f * LIST_MAX * 2);
    if (!f) {
        free(dirs);
        return send_error(conn, 500, "out of memory", NULL);
    }
    /* Every directory's (a channel's go to its disk group's), newest first together. */
    int n = 0, count = 0, read = 0;
    for (int d = 0; d < dirs->n; ++d) {
        uint64_t bytes = 0;
        int k = snap_list(dirs->d[d], f + n, LIST_MAX, &bytes);
        if (k < 0) continue;
        ++read;
        count += k;
        total += bytes;
        n += k < LIST_MAX ? k : LIST_MAX;
        if (n > LIST_MAX) {
            if (n > 1) qsort(f, (size_t)n, sizeof *f, newest_first);
            n = LIST_MAX;
        }
    }
    if (!read) {
        free(f);
        free(dirs);
        return send_error(conn, 500, "cannot read the snapshot directory", NULL);
    }
    if (n > 1) qsort(f, (size_t)n, sizeof *f, newest_first);
    cJSON *doc = cJSON_CreateObject(), *arr = cJSON_CreateArray(), *da = cJSON_CreateArray();
    cJSON_AddStringToObject(doc, "dir", dirs->d[0]);
    for (int d = 0; d < dirs->n; ++d) cJSON_AddItemToArray(da, cJSON_CreateString(dirs->d[d]));
    cJSON_AddItemToObject(doc, "dirs", da);
    cJSON_AddNumberToObject(doc, "count", count);
    cJSON_AddNumberToObject(doc, "bytes", (double)total);
    cJSON_AddNumberToObject(doc, "max_bytes", (double)max_bytes);
    int shown = 0;
    for (int i = 0; i < n && shown < limit; ++i) {
        if (only && f[i].ch != only) continue;
        cJSON *e = cJSON_CreateObject();
        char t[32];
        struct tm tm;
        localtime_r(&f[i].time, &tm);
        strftime(t, sizeof t, "%Y-%m-%dT%H:%M:%S", &tm);
        cJSON_AddStringToObject(e, "file", f[i].name);
        cJSON_AddNumberToObject(e, "channel", f[i].ch);
        cJSON_AddStringToObject(e, "time", t);
        cJSON_AddNumberToObject(e, "unix", (double)f[i].time + f[i].ms / 1000.0);
        cJSON_AddStringToObject(e, "kind", f[i].kind);
        cJSON_AddNumberToObject(e, "size", (double)f[i].size);
        cJSON_AddItemToArray(arr, e);
        ++shown;
    }
    cJSON_AddItemToObject(doc, "snapshots", arr);
    free(f);
    free(dirs);
    return send_json(conn, 200, doc);
}

static int one(struct mg_connection *conn, const char *name, int del)
{
    snap_file_t f;
    if (snap_name_parse(name, &f) < 0) return send_error(conn, 404, "no such snapshot", NULL);
    char path[512];
    int rc;
    unsigned char *mem;
    size_t mem_len;
    uint8_t *sm;
    size_t sn;
    char key[60];
    snprintf(key, sizeof key, "%.*s", (int)strcspn(name, "."), name);
    if (!del && ev_ram_read(name, &mem, &mem_len) == 0) {   /* one kept in memory: not recorded */
        if (api_small(conn, key, mem, mem_len, &sm, &sn) == 0) {
            rc = api_send_kept_jpeg(conn, sm, sn, name);
            free(sm);
        } else rc = send_jpeg(conn, mem, mem_len, NULL, name);
        free(mem);
        return rc;
    }
    snap_dirs_t *dirs = malloc(sizeof *dirs);
    if (!dirs) return send_error(conn, 500, "out of memory", NULL);
    if (snap_dirs_of(conn, dirs, NULL, &rc) < 0) {
        free(dirs);
        return rc;
    }
    int found = snap_find(dirs, name, path, sizeof path);
    free(dirs);
    if (found < 0) return send_error(conn, 404, "no such snapshot", NULL);
    if (del) {
        char *slash = strrchr(path, '/');
        *slash = 0;
        if (snap_delete(path, name) < 0)
            return send_error(conn, errno == ENOENT ? 404 : 500, errno == ENOENT ? "no such snapshot" : strerror(errno),
                              NULL);
        return send_text(conn, 200, "{\"deleted\":true}\n", NULL, NULL);
    }
    if (api_small(conn, key, NULL, 0, &sm, &sn) == 0) {     /* made before; the snapshot is still there */
        rc = api_send_kept_jpeg(conn, sm, sn, name);
        free(sm);
        return rc;
    }
    FILE *fp = fopen(path, "rb");
    if (!fp) return send_error(conn, 404, "no such snapshot", NULL);
    unsigned char *b = NULL;
    size_t len = 0;
    if (fseek(fp, 0, SEEK_END) == 0) {
        long sz = ftell(fp);
        if (sz > 0 && sz <= (16L << 20) && fseek(fp, 0, SEEK_SET) == 0 && (b = malloc((size_t)sz)) != NULL)
            len = fread(b, 1, (size_t)sz, fp);
    }
    fclose(fp);
    if (!b || !len) {
        free(b);
        return send_error(conn, 500, "cannot read it", NULL);
    }
    if (api_small(conn, key, b, len, &sm, &sn) == 0) {
        rc = api_send_kept_jpeg(conn, sm, sn, name);
        free(sm);
    } else rc = send_jpeg(conn, b, len, NULL, name);
    free(b);
    return rc;
}

int api_snap_request(struct mg_connection *conn, const char *uri, const char *method)
{
    int get = !strcmp(method, "GET") || !strcmp(method, "HEAD");
    int ch, used = 0;
    if (sscanf(uri, "/api/v1/channels/%d/snapshot%n", &ch, &used) == 1 && used) {
        int jpg = !strcmp(uri + used, ".jpg");
        if (uri[used] && !jpg) return 0;
        if (ch < 1 || ch > CHANNEL_MAX) return send_error(conn, 404, "no such channel", NULL);
        if (jpg) return get ? take(conn, ch, 0) : method_not_allowed(conn, "GET, HEAD");
        return !strcmp(method, "POST") ? take(conn, ch, 1) : method_not_allowed(conn, "POST");
    }
    if (!strcmp(uri, "/api/v1/snapshots")) return get ? list(conn) : method_not_allowed(conn, "GET, HEAD");
    if (!strncmp(uri, "/api/v1/snapshots/", 18)) {
        if (get) return one(conn, uri + 18, 0);
        if (!strcmp(method, "DELETE")) return one(conn, uri + 18, 1);
        return method_not_allowed(conn, "GET, HEAD, DELETE");
    }
    return 0;
}
