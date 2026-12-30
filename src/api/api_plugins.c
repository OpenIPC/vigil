/* SPDX-License-Identifier: GPL-3.0-or-later */
/* api_plugins.c — /api/v1/plugins: the plugins, their settings and what
 * they say (docs/api.md, "Plugins"; mgmt_plugin.h). A password of theirs
 * is "***" in every answer, and kept when sent back so. */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "civetweb.h"
#include "cJSON.h"

#include "api_int.h"
#include "mgmt_plugin.h"
#include "netip_srv.h"
#include "users.h"

#define BASE "/api/v1/plugins"

static int get(const char *m) { return !strcmp(m, "GET") || !strcmp(m, "HEAD"); }

/* Texts in ?lang=, else English. */
static const char *lang_of(struct mg_connection *conn, char *buf, size_t cap)
{
    const char *q = mg_get_request_info(conn)->query_string;
    return q && mg_get_var(q, strlen(q), "lang", buf, cap) > 0 ? buf : NULL;
}

static cJSON *field_json(const plugin_field_t *f)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "key", f->key);
    cJSON_AddStringToObject(o, "type", plugin_ftype_name(f->type));
    cJSON_AddStringToObject(o, "label", f->label);
    cJSON_AddStringToObject(o, "hint", f->hint);
    cJSON_AddStringToObject(o, "show_if", f->show_if);
    if (f->type == PLUGIN_F_NUMBER) cJSON_AddNumberToObject(o, "min", f->min);
    if (f->type == PLUGIN_F_NUMBER || f->type == PLUGIN_F_TEXT || f->type == PLUGIN_F_PASSWORD)
        cJSON_AddNumberToObject(o, "max", f->max);
    if (f->type == PLUGIN_F_LIST) {
        cJSON *a = cJSON_AddArrayToObject(o, "options");
        for (int i = 0; i < f->n_opt; ++i) {
            cJSON *x = cJSON_CreateObject();
            cJSON_AddStringToObject(x, "value", f->opt[i].value);
            cJSON_AddStringToObject(x, "label", f->opt[i].label);
            cJSON_AddItemToArray(a, x);
        }
    }
    if (f->type == PLUGIN_F_BOOL) cJSON_AddBoolToObject(o, "value", !strcmp(f->value, "1"));
    else if (f->type == PLUGIN_F_NUMBER) cJSON_AddNumberToObject(o, "value", atoi(f->value));
    else if (f->type != PLUGIN_F_BUTTON) cJSON_AddStringToObject(o, "value", f->value);
    return o;
}

static cJSON *plugin_json(const mgmt_plugin_t *p)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "id", p->id);
    cJSON_AddStringToObject(o, "name", p->name);
    cJSON_AddStringToObject(o, "version", p->version);
    cJSON_AddStringToObject(o, "about", p->about);
    cJSON_AddBoolToObject(o, "enabled", p->enabled);
    cJSON_AddStringToObject(o, "state", plugin_state_name(p->state));
    cJSON_AddStringToObject(o, "message", p->message);
    cJSON_AddNumberToObject(o, "pid", p->pid);
    cJSON_AddNumberToObject(o, "restarts", p->restarts);
    cJSON_AddNumberToObject(o, "retry_in", p->retry_in);
    cJSON_AddBoolToObject(o, "clients", p->remote);
    cJSON_AddStringToObject(o, "users", p->users);
    cJSON_AddBoolToObject(o, "changes", p->changes);
    cJSON *a = cJSON_AddArrayToObject(o, "fields");
    for (int i = 0; i < p->n_fields; ++i) cJSON_AddItemToArray(a, field_json(&p->field[i]));
    return o;
}

static int list(struct mg_connection *conn, const char *id)
{
    char lb[16];
    const char *lang = lang_of(conn, lb, sizeof lb);
    mgmt_plugin_t *p = calloc(CONFIG_PLUGINS, sizeof *p);
    if (!p) return send_error(conn, 500, "out of memory", NULL);
    int n = mgmt_plugins(p, CONFIG_PLUGINS, lang);
    cJSON *d = NULL;
    if (id) {
        for (int i = 0; i < n; ++i)
            if (!strcmp(p[i].id, id)) d = plugin_json(&p[i]);
        free(p);
        return d ? send_json(conn, 200, d) : send_error(conn, 404, "no such plugin", NULL);
    }
    d = cJSON_CreateObject();
    cJSON *a = cJSON_AddArrayToObject(d, "plugins");
    for (int i = 0; i < n; ++i) cJSON_AddItemToArray(a, plugin_json(&p[i]));
    free(p);
    cJSON *cl = cJSON_AddArrayToObject(d, "clients");
    netip_remote_t *r = calloc(64, sizeof *r);
    int nr = r ? netip_server_remotes(r, 64) : 0;
    for (int i = 0; i < nr; ++i) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "from", r[i].from);
        cJSON_AddStringToObject(o, "user", r[i].user);
        cJSON_AddNumberToObject(o, "seconds", (double)r[i].secs);
        cJSON_AddNumberToObject(o, "streams", r[i].streams);
        cJSON_AddItemToArray(cl, o);
    }
    free(r);
    /* Who may be allowed in: vigil's users, the system account last. */
    cJSON *ac = cJSON_AddArrayToObject(d, "accounts");
    users_user_t *u = calloc(USERS_MAX, sizeof *u);
    int nu = u ? users_list(u, USERS_MAX) : 0;
    for (int i = 0; i < nu; ++i) cJSON_AddItemToArray(ac, cJSON_CreateString(u[i].name));
    free(u);
    vigil_config_t *c = malloc(sizeof *c);
    if (c) {
        config_get(c);
        cJSON_AddItemToArray(ac, cJSON_CreateString(c->api.user[0] ? c->api.user : "root"));
        free(c);
    }
    cJSON_AddBoolToObject(d, "netip", netip_server_port() != 0);
    return send_json(conn, 200, d);
}

static cJSON *body_json(struct mg_connection *conn)
{
    size_t len = 0;
    int status = 0;
    char *b = read_body(conn, &len, &status);
    if (!b) {
        send_error(conn, status, status == 413 ? "body too large" : "out of memory", NULL);
        return NULL;
    }
    cJSON *o = cJSON_ParseWithLength(b, len);
    memset(b, 0, len);                      /* it may hold a password */
    free(b);
    if (cJSON_IsObject(o)) return o;
    cJSON_Delete(o);
    send_error(conn, 400, "the body must be a JSON object", NULL);
    return NULL;
}

static int put(struct mg_connection *conn, const char *id, const cJSON *b)
{
    mgmt_plugin_set_t s = { .enabled = -1, .changes = -1 };
    schema_errors_t e = { 0 };
    char text[PLUGIN_FIELDS][24];
    const cJSON *v;
    cJSON_ArrayForEach(v, b) {
        if (!strcmp(v->string, "enabled") && cJSON_IsBool(v)) s.enabled = cJSON_IsTrue(v);
        else if (!strcmp(v->string, "changes") && cJSON_IsBool(v)) s.changes = cJSON_IsTrue(v);
        else if (!strcmp(v->string, "users") && cJSON_IsString(v)) s.users = v->valuestring;
        else if (strcmp(v->string, "settings") || !cJSON_IsObject(v))
            schema_error(&e, v->string, "not understood");
    }
    cJSON_ArrayForEach(v, cJSON_GetObjectItemCaseSensitive(b, "settings")) {
        if (s.n == PLUGIN_FIELDS || cJSON_IsNull(v) || cJSON_IsObject(v) || cJSON_IsArray(v)) {
            schema_error(&e, v->string, "not understood");
            continue;
        }
        s.key[s.n] = v->string;
        s.value[s.n] = cJSON_IsString(v) ? v->valuestring : text[s.n];
        if (cJSON_IsNumber(v)) snprintf(text[s.n], sizeof text[0], "%.15g", v->valuedouble);
        else if (cJSON_IsBool(v)) snprintf(text[s.n], sizeof text[0], "%d", cJSON_IsTrue(v));
        ++s.n;
    }
    if (e.n) return send_error(conn, 400, "invalid request", &e);
    switch (mgmt_plugin_save(id, &s, &e)) {
    case CONFIG_OK: case CONFIG_EUNSYNCED: return list(conn, id);
    case CONFIG_ENOENT: return send_error(conn, 404, "no such plugin", NULL);
    case CONFIG_EINVAL: return send_error(conn, 400, "invalid settings", &e);
    case CONFIG_ESTALE: return send_error(conn, 409, "the configuration keeps changing; try again", NULL);
    default: return send_error(conn, 500, "cannot save the configuration", &e);
    }
}

int api_plugins_request(struct mg_connection *conn, const char *uri, const char *m)
{
    size_t l = strlen(BASE);
    if (strncmp(uri, BASE, l) != 0 || (uri[l] && (uri[l] != '/' || !uri[l + 1]))) return 0;
    if (!uri[l]) return get(m) ? list(conn, NULL) : method_not_allowed(conn, "GET, HEAD");
    char id[32];
    snprintf(id, sizeof id, "%.31s", uri + l + 1);
    char *sl = strchr(id, '/');
    int button = sl && !strcmp(sl, "/button");
    if (sl) *sl = 0;
    if (sl && !button) return send_error(conn, 404, "not found", NULL);
    if (!button && get(m)) return list(conn, id);
    if (strcmp(m, button ? "POST" : "PUT")) return method_not_allowed(conn, button ? "POST" : "GET, HEAD, PUT");
    cJSON *b = body_json(conn);
    if (!b) return 400;
    int rc;
    if (button) {
        const cJSON *k = cJSON_GetObjectItemCaseSensitive(b, "key");
        rc = cJSON_IsString(k) && mgmt_plugin_press(id, k->valuestring) == 0
                 ? send_json(conn, 200, cJSON_CreateObject())
                 : send_error(conn, 409, "it does not run, or has no such button", NULL);
    } else {
        rc = put(conn, id, b);
    }
    cJSON_Delete(b);
    return rc;
}
