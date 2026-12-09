/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hook_tmpl.c — a webhook's templates filled (hook_tmpl.h). */
#include "hook_tmpl.h"

#include <stdio.h>
#include <string.h>

#include "cJSON.h"

typedef struct {
    char  *p;
    size_t n, cap;
    int    over;
} out_t;

static void put(out_t *o, char c)
{
    if (o->n + 1 < o->cap) o->p[o->n++] = c;
    else o->over = 1;
}

static void put_str(out_t *o, const char *s)
{
    while (*s) put(o, *s++);
}

static void put_esc(out_t *o, const char *s, hook_esc_t esc)
{
    static const char hex[] = "0123456789ABCDEF";
    for (const unsigned char *u = (const unsigned char *)s; *u; ++u) {
        unsigned char c = *u;
        if (esc == HOOK_ESC_URL) {
            /* RFC 3986's unreserved characters as they are, the rest %XX. */
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                c == '.' || c == '~') {
                put(o, (char)c);
            } else {
                put(o, '%');
                put(o, hex[c >> 4]);
                put(o, hex[c & 15]);
            }
        } else if (c == '"' || c == '\\') {
            put(o, '\\');
            put(o, (char)c);
        } else if (c == '\n') {
            put_str(o, "\\n");
        } else if (c == '\r') {
            put_str(o, "\\r");
        } else if (c == '\t') {
            put_str(o, "\\t");
        } else if (c < 0x20) {
            char b[8];
            snprintf(b, sizeof b, "\\u%04x", c);
            put_str(o, b);
        } else {
            put(o, (char)c);
        }
    }
}

static void iso(time_t t, char *out, size_t cap)
{
    struct tm tm;
    localtime_r(&t, &tm);
    char z[8];
    strftime(out, cap, "%Y-%m-%dT%H:%M:%S", &tm);
    /* +hh:mm, as ISO 8601 wants it (strftime's %z has no colon). */
    strftime(z, sizeof z, "%z", &tm);
    size_t l = strlen(out);
    if (strlen(z) == 5) snprintf(out + l, cap - l, "%.3s:%.2s", z, z + 3);
}

/* The value of placeholder `name` (n bytes), or NULL when it is none. */
static const char *value(const hook_vars_t *v, const char *name, size_t n, char *buf, size_t cap)
{
#define IS(k) (n == sizeof(k) - 1 && !memcmp(name, k, n))
    if (IS("camera")) snprintf(buf, cap, "%d", v->camera);
    else if (IS("id")) snprintf(buf, cap, "%u", v->id);
    else if (IS("time")) snprintf(buf, cap, "%lld", (long long)v->time);
    else if (IS("iso_time")) iso(v->time, buf, cap);
    else if (IS("name")) return v->name ? v->name : "";
    else if (IS("event")) return v->event ? v->event : "";
    else if (IS("label")) return v->label ? v->label : "";
    else if (IS("state")) return v->state ? v->state : "";
    else if (IS("detail")) return v->detail ? v->detail : "";
    else if (IS("device")) return v->device ? v->device : "";
    else return NULL;
#undef IS
    return buf;
}

int hook_render(const char *tmpl, const hook_vars_t *v, hook_esc_t esc, char *out, size_t cap)
{
    out_t o = { out, 0, cap, 0 };
    if (!cap) return -1;
    for (const char *p = tmpl; *p;) {
        if (*p == '{') {
            const char *e = p + 1;
            while ((*e >= 'a' && *e <= 'z') || *e == '_') ++e;
            char buf[48];
            const char *val = *e == '}' ? value(v, p + 1, (size_t)(e - p - 1), buf, sizeof buf) : NULL;
            if (val) {
                put_esc(&o, val, esc);
                p = e + 1;
                continue;
            }
        }
        put(&o, *p++);
    }
    out[o.n] = 0;
    return o.over ? -1 : 0;
}

char *hook_default_body(const hook_vars_t *v)
{
    cJSON *d = cJSON_CreateObject();
    if (!d) return NULL;
    char t[40];
    iso(v->time, t, sizeof t);
    cJSON_AddStringToObject(d, "type", "alarm");
    cJSON_AddStringToObject(d, "state", v->state ? v->state : "");
    cJSON_AddNumberToObject(d, "id", v->id);
    cJSON_AddStringToObject(d, "event", v->event ? v->event : "");
    cJSON_AddStringToObject(d, "label", v->label ? v->label : "");
    cJSON_AddNumberToObject(d, "camera", v->camera);
    cJSON_AddStringToObject(d, "name", v->name ? v->name : "");
    cJSON_AddNumberToObject(d, "time", (double)v->time);
    cJSON_AddStringToObject(d, "iso_time", t);
    cJSON_AddStringToObject(d, "detail", v->detail ? v->detail : "");
    cJSON_AddStringToObject(d, "device", v->device ? v->device : "");
    char *s = cJSON_PrintUnformatted(d);
    cJSON_Delete(d);
    return s;
}

const char *hook_content_type(const char *body)
{
    while (*body == ' ' || *body == '\t' || *body == '\n' || *body == '\r') ++body;
    return *body == '{' || *body == '[' ? "application/json" : "text/plain";
}
