/* SPDX-License-Identifier: GPL-3.0-or-later */
/* api_p2p.c — /api/v1/network/p2p: the Camex networks joined (vigil.yaml's
 * p2p list), one at a time, each with its client's state (docs/api.md,
 * "P2P"; mgmt_p2p.h). The network's name, the key, is "***" in every
 * answer and kept when sent back so. */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "civetweb.h"
#include "cJSON.h"

#include "api_int.h"
#include "config.h"
#include "mgmt_p2p.h"
#include "sys.h"

#define BASE "/api/v1/network/p2p"

static int is(const char *m, const char *want) { return !strcmp(m, want); }
static int get(const char *m) { return is(m, "GET") || is(m, "HEAD"); }

static const schema_section_t *p2p_sec(void) { return schema_section(&config_schema, "p2p"); }

/* An entry (or a list of them) whose network names are wiped before it
 * is freed. */
static void wipe_one(cJSON *o)
{
    cJSON *v = cJSON_GetObjectItemCaseSensitive(o, "network");
    if (cJSON_IsString(v)) memset(v->valuestring, 0, strlen(v->valuestring));
}

static void wipe_delete(cJSON *o)
{
    cJSON *it;
    if (cJSON_IsArray(o)) cJSON_ArrayForEach(it, o) wipe_one(it);
    else if (cJSON_IsObject(o)) wipe_one(o);
    cJSON_Delete(o);
}

static void wipe_free(char *t)
{
    if (t) memset(t, 0, strlen(t));
    free(t);
}

/* The body as a JSON object; NULL after answering 400/413. */
static cJSON *body_json(struct mg_connection *conn)
{
    size_t len = 0;
    int status = 0;
    char *b = read_body(conn, &len, &status);
    if (!b) {
        send_error(conn, status, status == 413 ? "body too large" : "out of memory", NULL);
        return NULL;
    }
    cJSON *doc = len ? cJSON_ParseWithLength(b, len) : cJSON_CreateObject();
    memset(b, 0, len);                      /* it holds a network's name */
    free(b);
    if (!cJSON_IsObject(doc)) {
        wipe_delete(doc);
        send_error(conn, 400, "the body must be a JSON object", NULL);
        return NULL;
    }
    return doc;
}

static cJSON *status_json(const mgmt_p2p_status_t *s, const config_p2p_t *e, int avail, int managed)
{
    cJSON *o = cJSON_CreateObject();
    p2p_state_t state = s ? s->state : !e->enabled ? P2P_OFF : avail && managed ? P2P_CONNECTING : P2P_UNAVAILABLE;
    cJSON_AddStringToObject(o, "state", mgmt_p2p_state_name(state));
    if (s && s->since) cJSON_AddNumberToObject(o, "since", (double)s->since);
    else cJSON_AddNullToObject(o, "since");
    cJSON_AddStringToObject(o, "interface", s ? s->iface : "");
    cJSON_AddStringToObject(o, "address", s ? s->address : "");
    cJSON_AddStringToObject(o, "client_id", s ? s->client_id : "");
    const char *msg = s ? s->message : state == P2P_UNAVAILABLE ? (!avail ? "camex is not on this image"
                                                                          : "vigild does not manage this system")
                                     : "";
    cJSON_AddStringToObject(o, "message", msg);
    cJSON_AddNumberToObject(o, "pid", s ? s->pid : 0);
    cJSON_AddNumberToObject(o, "restarts", s ? s->restarts : 0);
    cJSON_AddNumberToObject(o, "retry_in", s ? s->retry_in : 0);
    cJSON *peers = cJSON_AddArrayToObject(o, "peers");
    for (int i = 0; s && i < s->n_peers; ++i) {
        cJSON *p = cJSON_CreateObject();
        cJSON_AddStringToObject(p, "id", s->peer[i].id);
        cJSON_AddStringToObject(p, "path", s->peer[i].direct ? "direct" : "relay");
        cJSON_AddStringToObject(p, "address", s->peer[i].addr);
        cJSON_AddItemToArray(peers, p);
    }
    return o;
}

/* Entry `i` of `c`, redacted, with its client's state. */
static cJSON *entry_json(const vigil_config_t *c, int i, const mgmt_p2p_status_t *st, int nst, int avail, int managed)
{
    cJSON *all = schema_section_to_json(p2p_sec(), c, 1);
    cJSON *o = cJSON_DetachItemFromArray(all, i);
    cJSON_Delete(all);
    if (!o) return NULL;
    const mgmt_p2p_status_t *s = NULL;
    for (int k = 0; k < nst && !s; ++k)
        if (!strcmp(st[k].name, c->p2p[i].name)) s = &st[k];
    cJSON_AddItemToObject(o, "status", status_json(s, &c->p2p[i], avail, managed));
    return o;
}

static int index_of(const vigil_config_t *c, const char *name)
{
    for (int i = 0; i < c->n_p2ps; ++i)
        if (!strcmp(c->p2p[i].name, name)) return i;
    return -1;
}

/* `base` (an entry as stored, not redacted; NULL: none) with the body's
 * fields over it; a network sent as "***" keeps base's. "status" (as a
 * GET gives it) is ignored. */
static cJSON *merge(const cJSON *base, const cJSON *body)
{
    cJSON *o = base ? cJSON_Duplicate(base, 1) : cJSON_CreateObject();
    for (const cJSON *b = body ? body->child : NULL; o && b; b = b->next) {
        if (!strcmp(b->string, "status")) continue;
        if (!strcmp(b->string, "network") && cJSON_IsString(b) && !strcmp(b->valuestring, SCHEMA_REDACTED) && base)
            continue;
        cJSON *v = cJSON_Duplicate(b, 1);
        if (cJSON_GetObjectItemCaseSensitive(o, b->string)) cJSON_ReplaceItemInObjectCaseSensitive(o, b->string, v);
        else cJSON_AddItemToObject(o, b->string, v);
    }
    return o;
}

/* Errors at "p2p[k].field" of the entry changed, as "field". */
static void errors_local(schema_errors_t *e, int k)
{
    char pre[24];
    snprintf(pre, sizeof pre, "p2p[%d].", k);
    size_t l = strlen(pre);
    for (int i = 0; i < e->n; ++i) {
        char *p = e->e[i].path;
        if (!strncmp(p, pre, l)) memmove(p, p + l, strlen(p + l) + 1);
    }
}

static int bad_request(struct mg_connection *conn, const char *path, const char *msg)
{
    schema_errors_t e = { 0 };
    schema_error(&e, path, "%s", msg);
    return send_error(conn, 400, "invalid request", &e);
}

/* `op` 'a' adds `body`, 'u' updates entry `name` with it, 'd' deletes
 * `name`. Answers. */
static int change(struct mg_connection *conn, char op, const char *name, const cJSON *body)
{
    for (int attempt = 0; attempt < 3; ++attempt) {
        vigil_config_t *c = malloc(sizeof *c);
        if (!c) return send_error(conn, 500, "out of memory", NULL);
        unsigned gen = config_get(c);
        int i = op == 'a' ? -1 : index_of(c, name);
        if (op != 'a' && i < 0) {
            free(c);
            return send_error(conn, 404, "no such network", NULL);
        }
        const cJSON *nm = cJSON_GetObjectItemCaseSensitive(body, "name");
        const char *new_name = cJSON_IsString(nm) ? nm->valuestring : op == 'u' ? name : "";
        int other = op == 'd' ? -1 : index_of(c, new_name);
        if (other >= 0 && other != i) {
            free(c);
            return send_error(conn, 409, "a network of that name exists", NULL);
        }
        if (op == 'a' && c->n_p2ps >= CONFIG_P2P_MAX) {
            free(c);
            return bad_request(conn, "", "at most 8 networks");
        }
        cJSON *list = schema_section_to_json(p2p_sec(), c, 0);
        int at = i;
        if (op == 'd') {
            cJSON_DeleteItemFromArray(list, i);
        } else {
            cJSON *it = merge(op == 'u' ? cJSON_GetArrayItem(list, i) : NULL, body);
            if (op == 'u') {
                cJSON_ReplaceItemInArray(list, i, it);
            } else {
                cJSON_AddItemToArray(list, it);
                at = cJSON_GetArraySize(list) - 1;
            }
        }
        char *text = cJSON_PrintUnformatted(list);
        wipe_delete(list);
        memset(c, 0, sizeof *c);
        schema_errors_t errs = { 0 };
        config_rc_t rc = text ? config_put_json_at("p2p", text, strlen(text), gen, &errs) : CONFIG_EIO;
        wipe_free(text);
        if (rc == CONFIG_ESTALE) {
            free(c);
            continue;
        }
        if (rc == CONFIG_EINVAL) {
            free(c);
            errors_local(&errs, at);
            return send_error(conn, 400, "invalid network", &errs);
        }
        if (rc == CONFIG_EIO) {
            free(c);
            return send_error(conn, 500, "cannot save the configuration", &errs);
        }
        if (op == 'd') {
            free(c);
            cJSON *d = cJSON_CreateObject();
            cJSON_AddBoolToObject(d, "ok", 1);
            return send_json(conn, 200, d);
        }
        config_get(c);
        mgmt_p2p_status_t st[CONFIG_P2P_MAX];
        int nst = mgmt_p2p_status(st, CONFIG_P2P_MAX);
        cJSON *d = entry_json(c, index_of(c, new_name), st, nst, mgmt_p2p_available(NULL, 0), sys_managed());
        memset(c, 0, sizeof *c);
        free(c);
        return d ? send_json(conn, op == 'a' ? 201 : 200, d) : send_error(conn, 500, "out of memory", NULL);
    }
    return send_error(conn, 409, "the configuration keeps changing; try again", NULL);
}

static int list(struct mg_connection *conn)
{
    char bin[256];
    int avail = mgmt_p2p_available(bin, sizeof bin), managed = sys_managed();
    cJSON *d = cJSON_CreateObject();
    cJSON_AddBoolToObject(d, "available", avail);
    cJSON_AddStringToObject(d, "client", bin);
    cJSON_AddBoolToObject(d, "managed", managed);
    cJSON_AddNumberToObject(d, "max", CONFIG_P2P_MAX);
    cJSON *arr = cJSON_AddArrayToObject(d, "networks");
    vigil_config_t *c = malloc(sizeof *c);
    if (c) {
        config_get(c);
        mgmt_p2p_status_t st[CONFIG_P2P_MAX];
        int nst = mgmt_p2p_status(st, CONFIG_P2P_MAX);
        for (int i = 0; i < c->n_p2ps; ++i) {
            cJSON *o = entry_json(c, i, st, nst, avail, managed);
            if (o) cJSON_AddItemToArray(arr, o);
        }
        memset(c, 0, sizeof *c);
        free(c);
    }
    return send_json(conn, 200, d);
}

int api_p2p_request(struct mg_connection *conn, const char *uri, const char *m)
{
    size_t l = strlen(BASE);
    if (strncmp(uri, BASE, l) != 0 || (uri[l] && (uri[l] != '/' || !uri[l + 1]))) return 0;
    if (!uri[l]) {
        if (is(m, "POST")) {
            cJSON *b = body_json(conn);
            if (!b) return 400;
            int rc = change(conn, 'a', NULL, b);
            wipe_delete(b);
            return rc;
        }
        if (!get(m)) return method_not_allowed(conn, "GET, HEAD, POST");
        return list(conn);
    }
    const char *name = uri + l + 1;
    if (is(m, "DELETE")) return change(conn, 'd', name, NULL);
    if (is(m, "PUT")) {
        cJSON *b = body_json(conn);
        if (!b) return 400;
        int rc = change(conn, 'u', name, b);
        wipe_delete(b);
        return rc;
    }
    if (!get(m)) return method_not_allowed(conn, "GET, HEAD, PUT, DELETE");
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) return send_error(conn, 500, "out of memory", NULL);
    config_get(c);
    int i = index_of(c, name);
    mgmt_p2p_status_t st[CONFIG_P2P_MAX];
    int nst = i >= 0 ? mgmt_p2p_status(st, CONFIG_P2P_MAX) : 0;
    cJSON *d = i >= 0 ? entry_json(c, i, st, nst, mgmt_p2p_available(NULL, 0), sys_managed()) : NULL;
    memset(c, 0, sizeof *c);
    free(c);
    return d ? send_json(conn, 200, d) : send_error(conn, 404, "no such network", NULL);
}
