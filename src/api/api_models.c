/* SPDX-License-Identifier: GPL-3.0-or-later */
/* api_models.c — the models directory and the plate model sets
 * (docs/api.md, "Models"; models.h, mgmt_models.h):
 *
 *   GET    /api/v1/ai/models                  where the models are looked for, the sets
 *                                             and face networks installed, the set in
 *                                             use, the catalogue from GitHub (releases,
 *                                             then master), the download under way
 *   POST   /api/v1/ai/models/check            fetch the catalogue again
 *   POST   /api/v1/ai/models/download         {"id": "v3/lpr-world-v2", "use": true}
 *   POST   /api/v1/ai/models/cancel           stop the download (what was fetched is kept)
 *   DELETE /api/v1/ai/models/sets/NAME        remove an installed set or face network
 *                                             ("yunet-160x160"; ?dir=: only from that
 *                                             directory, the one the question showed)
 *
 * The settings themselves (models.path, models.plates) are the models
 * section of /api/v1/config. Reading needs live (the Recorder events
 * page's), the rest system. */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "api_int.h"
#include "cJSON.h"
#include "civetweb.h"
#include "hal_detect.h"
#include "logs.h"
#include "mgmt_models.h"
#include "models.h"

#define SETS_MAX 16

static cJSON *codes_json(const char *codes)
{
    cJSON *a = cJSON_CreateArray();
    char buf[64];
    snprintf(buf, sizeof buf, "%s", codes);
    /* strtok_r: the API's workers and the RTSP server's threads parse at once */
    char *save = NULL;
    for (char *t = strtok_r(buf, ",", &save); t; t = strtok_r(NULL, ",", &save))
        cJSON_AddItemToArray(a, cJSON_CreateString(t));
    return a;
}

static cJSON *files_json(const models_set_t *s, int with_sha)
{
    cJSON *a = cJSON_CreateArray();
    for (int i = 0; i < s->n_files; ++i) {
        cJSON *f = cJSON_CreateObject();
        cJSON_AddStringToObject(f, "name", s->file[i].name);
        cJSON_AddNumberToObject(f, "size", (double)s->file[i].size);
        if (with_sha && s->file[i].sha256[0]) cJSON_AddStringToObject(f, "sha256", s->file[i].sha256);
        cJSON_AddItemToArray(a, f);
    }
    return a;
}

cJSON *api_models_json(void)
{
    cJSON *o = cJSON_CreateObject();
    mgmt_models_status_t *st = calloc(1, sizeof *st);
    models_set_t *inst = calloc(SETS_MAX, sizeof *inst);
    if (!o || !st || !inst) {
        cJSON_Delete(o);
        free(st);
        free(inst);
        return NULL;
    }
    models_dir_t d[MODELS_DIRS];
    int nd = models_dirs(d);
    cJSON *dirs = cJSON_AddArrayToObject(o, "dirs");
    for (int i = 0; i < nd; ++i) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "kind", models_dir_kind_name(d[i].kind));
        cJSON_AddStringToObject(e, "path", d[i].path);
        cJSON_AddBoolToObject(e, "exists", d[i].exists);
        cJSON_AddItemToArray(dirs, e);
    }
    char idir[MODELS_PATH] = "", why[200] = "";
    models_dir_kind_t kind = MODELS_DIR_DISK;
    if (models_install_dir(idir, sizeof idir, &kind, why, sizeof why) == 0) {
        cJSON_AddStringToObject(o, "install_dir", idir);
        cJSON_AddStringToObject(o, "install_kind", models_dir_kind_name(kind));
        unsigned long long fb;
        if (models_free_bytes(idir, &fb) == 0) cJSON_AddNumberToObject(o, "free_bytes", (double)fb);
    } else {
        cJSON_AddNullToObject(o, "install_dir");
        cJSON_AddStringToObject(o, "install_error", why);
    }
    char plates[48];
    models_plates(plates, sizeof plates);
    cJSON_AddStringToObject(o, "plates", plates);
    hal_det_caps_t caps;
    hal_det_caps(&caps);
    cJSON_AddBoolToObject(o, "engine", caps.kinds != 0);
    cJSON_AddBoolToObject(o, "engine_plates", (caps.kinds & HAL_DET_PLATE) != 0);
    /* an engine that does not read plates: why (memory, no whole set, refused) */
    if (caps.kinds && !(caps.kinds & HAL_DET_PLATE)) cJSON_AddStringToObject(o, "plates_why", caps.why_plate);
    int n = models_sets_all(inst, SETS_MAX), sel = 0;
    cJSON *ia = cJSON_AddArrayToObject(o, "installed");
    for (int i = 0; i < n; ++i) {
        const models_set_t *s = &inst[i];
        cJSON *e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "name", s->name);
        cJSON_AddBoolToObject(e, "fixed_names", s->fixed);
        cJSON_AddItemToObject(e, "countries", codes_json(s->codes));
        cJSON_AddStringToObject(e, "dir", s->dir);
        for (int k = 0; k < nd; ++k)
            if (!strcmp(d[k].path, s->dir)) cJSON_AddStringToObject(e, "dir_kind", models_dir_kind_name(d[k].kind));
        cJSON_AddBoolToObject(e, "complete", s->complete);
        if (!s->complete) cJSON_AddStringToObject(e, "missing", s->missing);
        cJSON_AddNumberToObject(e, "bytes", (double)s->bytes);
        cJSON_AddStringToObject(e, "release", s->tag);
        cJSON_AddBoolToObject(e, "selected", !strcmp(s->name, plates));
        cJSON_AddBoolToObject(e, "removable", idir[0] && !strcmp(s->dir, idir));
        cJSON_AddItemToObject(e, "files", files_json(s, 0));
        if (!strcmp(s->name, plates) && s->complete) sel = 1;
        cJSON_AddItemToArray(ia, e);
    }
    cJSON_AddBoolToObject(o, "plates_installed", sel);
    models_set_t faces[2];
    int nf = models_faces_all(faces, 2);
    cJSON *fa = cJSON_AddArrayToObject(o, "faces");
    for (int i = 0; i < nf; ++i) {
        const models_set_t *s = &faces[i];
        cJSON *e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "name", s->name);
        cJSON_AddStringToObject(e, "kind", models_kind_name(s->kind));
        cJSON_AddStringToObject(e, "dir", s->dir);
        for (int k = 0; k < nd; ++k)
            if (!strcmp(d[k].path, s->dir)) cJSON_AddStringToObject(e, "dir_kind", models_dir_kind_name(d[k].kind));
        cJSON_AddBoolToObject(e, "complete", s->complete);
        cJSON_AddNumberToObject(e, "bytes", (double)s->bytes);
        cJSON_AddStringToObject(e, "release", s->tag);
        cJSON_AddBoolToObject(e, "removable", idir[0] && !strcmp(s->dir, idir));
        cJSON_AddItemToObject(e, "files", files_json(s, 0));
        cJSON_AddItemToArray(fa, e);
    }
    mgmt_models_status(st);
    cJSON *cat = cJSON_AddObjectToObject(o, "catalog");
    cJSON_AddStringToObject(cat, "repo", MODELS_REPO);
    cJSON_AddBoolToObject(cat, "checking", st->checking);
    cJSON_AddNumberToObject(cat, "checked", (double)st->checked);
    if (st->check_error[0]) cJSON_AddStringToObject(cat, "error", st->check_error);
    /* the plate sets in "sets", the face networks in "faces" */
    cJSON *sa = cJSON_AddArrayToObject(cat, "sets"), *fo = cJSON_AddArrayToObject(cat, "faces");
    for (int i = 0; i < st->n_offers; ++i) {
        const models_set_t *s = &st->offers[i];
        int face = s->kind != MODELS_KIND_PLATES;
        cJSON *e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "id", s->id);
        cJSON_AddStringToObject(e, "name", s->name);
        cJSON_AddStringToObject(e, "release", s->tag);
        cJSON_AddStringToObject(e, "published", s->published);
        cJSON_AddBoolToObject(e, "fixed_names", s->fixed);
        cJSON_AddItemToObject(e, "countries", codes_json(s->codes));
        cJSON_AddNumberToObject(e, "bytes", (double)s->bytes);
        cJSON_AddStringToObject(e, "kind", models_kind_name(s->kind));
        /* master's files, in no release yet */
        cJSON_AddBoolToObject(e, "unreleased", s->unreleased);
        cJSON_AddStringToObject(e, "installed", models_offer_state(s, face ? faces : inst, face ? nf : n));
        cJSON_AddItemToObject(e, "files", files_json(s, 1));
        cJSON_AddItemToArray(face ? fo : sa, e);
    }
    cJSON *dl = cJSON_AddObjectToObject(o, "download");
    cJSON_AddStringToObject(dl, "state", mgmt_models_state_name(st->state));
    if (st->state != MM_IDLE) {
        cJSON_AddStringToObject(dl, "id", st->id);
        cJSON_AddStringToObject(dl, "dir", st->dir);
        cJSON_AddStringToObject(dl, "file", st->file);
        cJSON_AddNumberToObject(dl, "file_no", st->file_no);
        cJSON_AddNumberToObject(dl, "files", st->n_files);
        cJSON_AddNumberToObject(dl, "done", (double)st->done);
        cJSON_AddNumberToObject(dl, "total", (double)st->total);
        cJSON_AddNumberToObject(dl, "percent", st->percent);
        cJSON_AddStringToObject(dl, "message", st->msg);
        cJSON_AddNumberToObject(dl, "started", (double)st->started);
        cJSON_AddNumberToObject(dl, "finished", (double)st->finished);
    }
    free(st);
    free(inst);
    return o;
}

static int h_download(struct mg_connection *conn)
{
    size_t len;
    int status;
    char *body = read_body(conn, &len, &status);
    if (!body) return send_error(conn, status, "no body", NULL);
    cJSON *j = cJSON_ParseWithLength(body, len);
    free(body);
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(j, "id");
    const cJSON *use = cJSON_GetObjectItemCaseSensitive(j, "use");
    if (!cJSON_IsString(id) || (use && !cJSON_IsBool(use))) {
        cJSON_Delete(j);
        return send_error(conn, 400, "want {\"id\": \"<release>/<set>\", \"use\": true|false}", NULL);
    }
    char err[240];
    int rc = mgmt_models_download(id->valuestring, cJSON_IsTrue(use), err, sizeof err);
    if (rc == 0) oplog_pushf(NULL, NULL, "models_download", "%.80s", id->valuestring);
    cJSON_Delete(j);
    if (rc < 0) return send_error(conn, 409, err, NULL);
    cJSON *o = api_models_json();
    return o ? send_json(conn, 202, o) : send_error(conn, 500, "out of memory", NULL);
}

int api_models_request(struct mg_connection *conn, const char *uri, const char *method)
{
    if (strncmp(uri, "/api/v1/ai/models", 17) || (uri[17] && uri[17] != '/')) return 0;
    int get = !strcmp(method, "GET") || !strcmp(method, "HEAD"), post = !strcmp(method, "POST");
    const char *rest = uri + 17;
    if (!*rest) {
        if (!get) return method_not_allowed(conn, "GET, HEAD");
        cJSON *o = api_models_json();
        return o ? send_json(conn, 200, o) : send_error(conn, 500, "out of memory", NULL);
    }
    char err[240];
    if (!strcmp(rest, "/check")) {
        if (!post) return method_not_allowed(conn, "POST");
        if (mgmt_models_check(err, sizeof err) < 0) return send_error(conn, 409, err, NULL);
        cJSON *o = api_models_json();
        return o ? send_json(conn, 202, o) : send_error(conn, 500, "out of memory", NULL);
    }
    if (!strcmp(rest, "/download")) return post ? h_download(conn) : method_not_allowed(conn, "POST");
    if (!strcmp(rest, "/cancel")) {
        if (!post) return method_not_allowed(conn, "POST");
        mgmt_models_cancel();
        cJSON *o = api_models_json();
        return o ? send_json(conn, 200, o) : send_error(conn, 500, "out of memory", NULL);
    }
    if (!strncmp(rest, "/sets/", 6) && rest[6]) {
        if (strcmp(method, "DELETE")) return method_not_allowed(conn, "DELETE");
        char name[64], dir[MODELS_PATH] = "";
        mg_url_decode(rest + 6, (int)strlen(rest + 6), name, sizeof name, 0);
        /* ?dir=: the directory the question named; refused if downloads go elsewhere now */
        const struct mg_request_info *ri = mg_get_request_info(conn);
        if (ri->query_string) mg_get_var(ri->query_string, strlen(ri->query_string), "dir", dir, sizeof dir);
        if (mgmt_models_delete(name, dir, err, sizeof err) < 0)
            return send_error(conn, strstr(err, "is not in") ? 404 : 409, err, NULL);
        oplog_pushf(NULL, NULL, "models_delete", "%.60s", name);
        cJSON *o = api_models_json();
        return o ? send_json(conn, 200, o) : send_error(conn, 500, "out of memory", NULL);
    }
    return send_error(conn, 404, "not found", NULL);
}
