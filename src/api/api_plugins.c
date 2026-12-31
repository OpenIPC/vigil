/* SPDX-License-Identifier: GPL-3.0-or-later */
/* api_plugins.c — /api/v1/plugins: the plugins, their settings and what
 * they say; /api/v1/rights: the rights they bring and which accounts have
 * them (docs/api.md, "Plugins"; mgmt_plugin.h, users.h). A password of theirs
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
#include "qr.h"
#include "users.h"

#define BASE "/api/v1/plugins"
#define RIGHTS (CONFIG_PLUGINS * PLUGIN_RIGHTS)

static int get(const char *m) { return !strcmp(m, "GET") || !strcmp(m, "HEAD"); }

/* Texts in ?lang=, else English. */
static const char *lang_of(struct mg_connection *conn, char *buf, size_t cap)
{
    const char *q = mg_get_request_info(conn)->query_string;
    return q && mg_get_var(q, strlen(q), "lang", buf, cap) > 0 ? buf : NULL;
}

/* May whoever asks see and set `f`? One that names a right of the
 * plugin's own takes it. */
static int may(const char *plugin, const plugin_field_t *f)
{
    char r[USERS_RIGHT_MAX];
    const char *user = api_request_user();
    if (!f->right[0] || !user[0]) return 1;             /* api.auth is off: nobody is asked */
    snprintf(r, sizeof r, "%s.%s", plugin, f->right);
    return users_right(user, r, f->right_def) != RIGHT_OFF;
}

static void api_system_user(char *out, size_t cap)
{
    vigil_config_t *c = malloc(sizeof *c);
    if (c) config_get(c);
    snprintf(out, cap, "%s", c && c->api.user[0] ? c->api.user : "root");
    free(c);
}

/* The rows of `text`'s QR code, "1" dark. */
static cJSON *qr_json(const char *text)
{
    uint8_t *m = malloc(QR_MAX * QR_MAX);
    int n = m ? qr_encode(text, m) : 0;
    cJSON *a = cJSON_CreateArray();
    for (int y = 0; y < n; ++y) {
        char l[QR_MAX + 1];
        for (int x = 0; x < n; ++x) l[x] = m[y * n + x] ? '1' : '0';
        l[n] = 0;
        cJSON_AddItemToArray(a, cJSON_CreateString(l));
    }
    free(m);
    return a;
}

static cJSON *field_json(const plugin_field_t *f)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "key", f->key);
    cJSON_AddStringToObject(o, "type", plugin_ftype_name(f->type));
    cJSON_AddStringToObject(o, "label", f->label);
    cJSON_AddStringToObject(o, "hint", f->hint);
    if (f->empty[0]) cJSON_AddStringToObject(o, "placeholder", f->empty);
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
    else if (f->type == PLUGIN_F_NUMBER && (f->value[0] || !f->empty[0])) cJSON_AddNumberToObject(o, "value", atoi(f->value));
    else if (f->type != PLUGIN_F_BUTTON && f->type != PLUGIN_F_BLOCK) cJSON_AddStringToObject(o, "value", f->value);
    if (f->type == PLUGIN_F_QR) cJSON_AddItemToObject(o, "qr", qr_json(f->value));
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
    cJSON *a = cJSON_AddArrayToObject(o, "fields");
    for (int i = 0; i < p->n_fields; ++i)
        if (may(p->id, &p->field[i])) cJSON_AddItemToArray(a, field_json(&p->field[i]));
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

/* may(), by the field's key; one there is not is the setting's own error. */
static int may_key(const char *id, const char *key)
{
    mgmt_plugin_t *p = calloc(CONFIG_PLUGINS, sizeof *p);
    int n = p ? mgmt_plugins(p, CONFIG_PLUGINS, NULL) : 0, ok = p != NULL;
    for (int i = 0; i < n; ++i)
        for (int k = 0; !strcmp(p[i].id, id) && k < p[i].n_fields; ++k)
            if (!strcmp(p[i].field[k].key, key)) ok = may(id, &p[i].field[k]);
    free(p);
    return ok;
}

/* ---- rights ------------------------------------------------------------------------------ */

static cJSON *level_json(const mgmt_right_t *r, int level)
{
    if (!r->clients) return cJSON_CreateBool(level != RIGHT_OFF);
    return cJSON_CreateString(level == RIGHT_FULL ? "full" : level == RIGHT_VIEW ? "view" : "off");
}

static int rights_get(struct mg_connection *conn)
{
    char lb[16], sys[64];
    mgmt_right_t r[RIGHTS];
    users_group_t *g = calloc(GROUPS_MAX, sizeof *g);
    if (!g) return send_error(conn, 500, "out of memory", NULL);
    int nr = mgmt_plugin_rights(r, RIGHTS, lang_of(conn, lb, sizeof lb)), ng = users_groups(g, GROUPS_MAX);
    cJSON *d = cJSON_CreateObject(), *a = cJSON_AddArrayToObject(d, "rights");
    for (int i = 0; i < nr; ++i) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "id", r[i].id);
        cJSON_AddStringToObject(o, "plugin", r[i].plugin);
        cJSON_AddStringToObject(o, "label", r[i].label);
        cJSON_AddStringToObject(o, "type", r[i].clients ? "clients" : "switch");
        cJSON_AddItemToArray(a, o);
    }
    a = cJSON_AddObjectToObject(d, "groups");
    for (int k = 0; k < ng; ++k) {
        cJSON *o = cJSON_AddObjectToObject(a, g[k].name);
        for (int i = 0; i < nr; ++i) cJSON_AddItemToObject(o, r[i].id, level_json(&r[i], users_right_of(g[k].name, r[i].id, r[i].def)));
    }
    free(g);
    a = cJSON_AddObjectToObject(d, "system");
    for (int i = 0; i < nr; ++i) cJSON_AddItemToObject(a, r[i].id, level_json(&r[i], users_right_of(NULL, r[i].id, r[i].def)));
    api_system_user(sys, sizeof sys);
    cJSON_AddStringToObject(d, "system_user", sys);
    cJSON_AddBoolToObject(d, "system_editable", !api_request_user()[0] || users_is_system(api_request_user()));
    return send_json(conn, 200, d);
}

/* {"<right>": level, ...} of one group, or of the system account (NULL). */
static int rights_of(const cJSON *o, const char *group, const mgmt_right_t *r, int nr, users_right_set_t *s, int n,
                     schema_errors_t *e)
{
    const cJSON *v;
    cJSON_ArrayForEach(v, o) {
        int k = 0, lv = cJSON_IsBool(v) ? (cJSON_IsTrue(v) ? RIGHT_FULL : RIGHT_OFF) : -1;
        while (k < nr && strcmp(r[k].id, v->string)) ++k;
        if (k < nr && r[k].clients) {
            const char *t = cJSON_IsString(v) ? v->valuestring : "";
            lv = !strcmp(t, "off") ? RIGHT_OFF : !strcmp(t, "view") ? RIGHT_VIEW : !strcmp(t, "full") ? RIGHT_FULL : -1;
        }
        if (k == nr) schema_error(e, v->string, "no such right");
        else if (lv < 0) schema_error(e, v->string, r[k].clients ? "off, view or full" : "must be true or false");
        else if (n < RIGHTS * (GROUPS_MAX + 1)) s[n++] = (users_right_set_t){ group, r[k].id, lv };
    }
    return n;
}

static int rights_put(struct mg_connection *conn, const cJSON *b)
{
    schema_errors_t e = { 0 };
    users_err_t ue;
    mgmt_right_t r[RIGHTS];
    int nr = mgmt_plugin_rights(r, RIGHTS, NULL), n = 0;
    users_right_set_t *s = calloc(RIGHTS * (GROUPS_MAX + 1), sizeof *s);
    if (!s) return send_error(conn, 500, "out of memory", NULL);
    const cJSON *v, *g, *sys = NULL;
    cJSON_ArrayForEach(v, b) {
        if (!strcmp(v->string, "groups") && cJSON_IsObject(v)) {
            cJSON_ArrayForEach(g, v) n = rights_of(g, g->string, r, nr, s, n, &e);
        } else if (!strcmp(v->string, "system") && cJSON_IsObject(v)) {
            sys = v;
            n = rights_of(v, NULL, r, nr, s, n, &e);
        } else {
            schema_error(&e, v->string, "not understood");
        }
    }
    int rc;
    /* As its password: nobody else opens root to the outside. */
    if (sys && api_request_user()[0] && !users_is_system(api_request_user()))
        rc = send_error(conn, 403, "only the system account can change its own rights", NULL);
    else if (e.n) rc = send_error(conn, 400, "invalid rights", &e);
    else {
        users_rc_t u = users_rights_set(s, n, &ue);
        rc = !u ? rights_get(conn) : send_error(conn, u == USERS_ENOENT ? 404 : u == USERS_EINVAL ? 400 : 500, ue.msg, NULL);
    }
    free(s);
    return rc;
}

static int put(struct mg_connection *conn, const char *id, const cJSON *b)
{
    mgmt_plugin_set_t s = { .enabled = -1 };
    schema_errors_t e = { 0 };
    char text[PLUGIN_FIELDS][24];
    const cJSON *v;
    cJSON_ArrayForEach(v, b) {
        if (!strcmp(v->string, "enabled") && cJSON_IsBool(v)) s.enabled = cJSON_IsTrue(v);
        else if (strcmp(v->string, "settings") || !cJSON_IsObject(v))
            schema_error(&e, v->string, "not understood");
    }
    cJSON_ArrayForEach(v, cJSON_GetObjectItemCaseSensitive(b, "settings")) {
        if (!may_key(id, v->string)) {
            schema_error(&e, v->string, "not allowed");
            continue;
        }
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
    if (!strcmp(uri, "/api/v1/rights")) {
        if (get(m)) return rights_get(conn);
        if (strcmp(m, "PUT")) return method_not_allowed(conn, "GET, HEAD, PUT");
        cJSON *o = body_json(conn);
        if (!o) return 400;
        int r = rights_put(conn, o);
        cJSON_Delete(o);
        return r;
    }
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
        rc = cJSON_IsString(k) && may_key(id, k->valuestring) && mgmt_plugin_press(id, k->valuestring) == 0
                 ? send_json(conn, 200, cJSON_CreateObject())
                 : send_error(conn, 409, "it does not run, or has no such button", NULL);
    } else {
        rc = put(conn, id, b);
    }
    cJSON_Delete(b);
    return rc;
}
