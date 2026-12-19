/* SPDX-License-Identifier: GPL-3.0-or-later */
/* api_alarm.c — the alarms over the API (docs/api.md, Alarms):
 *
 *   GET  /api/v1/alarms[?recent=N]   the alarms listed now, the latest
 *                                    N of the history (newest first), the buzzer
 *   POST /api/v1/alarms/ack          {"id": N} one, {} every one
 *   POST /api/v1/alarms/buzzer_test  the buzzer for a second (system)
 *   GET  /api/v1/alarms/caps[?channel=N]  what the cameras say they report
 *                                    (cam_io.h): one channel (asked when not
 *                                    known yet), or every one as known
 *   POST /api/v1/alarms/caps         {"channel": N} ask it again, {} every one
 *
 * The rules are the configuration's alarm_rules and alarm_actions (GET and
 * PUT /api/v1/config/<section>); the WebSocket sends each start, stop and
 * acknowledgement as an "alarm" message (api_alarm_rec_json). Permission:
 * live, for both: whoever watches the screen may silence it. */
#define _DEFAULT_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "alarm.h"
#include "cam_io.h"
#include "api_int.h"
#include "cJSON.h"
#include "civetweb.h"
#include "logs.h"

static int (*g_outputs)(void);
void api_set_outputs(int (*fn)(void)) { g_outputs = fn; }

static cJSON *actions_json(unsigned acts)
{
    cJSON *a = cJSON_CreateArray();
    for (int b = 0; a && b < ALARM_N_ACTS; ++b)
        if (acts & (1u << b)) cJSON_AddItemToArray(a, cJSON_CreateString(alarm_act_name(b)));
    return a;
}

static void common(cJSON *o, unsigned id, int src, int ch, const char *detail)
{
    cJSON_AddNumberToObject(o, "id", id);
    cJSON_AddStringToObject(o, "source", alarm_src_name(src));
    cJSON_AddStringToObject(o, "label", alarm_src_label(src));
    cJSON_AddNumberToObject(o, "camera", ch + 1);
    cJSON_AddStringToObject(o, "detail", detail);
}

static cJSON *entry_json(const alarm_entry_t *e)
{
    cJSON *o = cJSON_CreateObject();
    if (!o) return NULL;
    common(o, e->id, e->src, e->ch, e->detail);
    cJSON_AddBoolToObject(o, "active", e->active);
    cJSON_AddBoolToObject(o, "armed", e->armed);
    cJSON_AddBoolToObject(o, "latched", e->latched);
    cJSON_AddBoolToObject(o, "acknowledged", e->acked);
    cJSON_AddBoolToObject(o, "cooldown", e->cooled);
    cJSON_AddItemToObject(o, "actions", actions_json(e->actions));
    cJSON_AddNumberToObject(o, "rule", e->rule);
    cJSON_AddNumberToObject(o, "start", (double)e->start);
    if (e->end) cJSON_AddNumberToObject(o, "end", (double)e->end);
    else cJSON_AddNullToObject(o, "end");
    return o;
}

cJSON *api_alarm_rec_json(const alarm_rec_t *r)
{
    cJSON *o = cJSON_CreateObject();
    if (!o) return NULL;
    cJSON_AddNumberToObject(o, "seq", (double)r->seq);
    cJSON_AddStringToObject(o, "state", alarm_what_name(r->what));
    common(o, r->id, r->src, r->ch, r->what == ALARM_REC_ACK ? "" : r->detail);
    cJSON_AddNumberToObject(o, "time", (double)r->time);
    if (r->what == ALARM_REC_ACK) {
        cJSON_AddStringToObject(o, "by", r->detail);
    } else {
        cJSON_AddBoolToObject(o, "armed", r->armed);
        cJSON_AddBoolToObject(o, "cooldown", r->cooled);
    }
    if (r->what == ALARM_REC_START) cJSON_AddItemToObject(o, "actions", actions_json(r->actions));
    return o;
}

static int do_get(struct mg_connection *conn)
{
    const struct mg_request_info *ri = mg_get_request_info(conn);
    char v[16] = "";
    int recent = 50;
    if (ri->query_string && mg_get_var(ri->query_string, strlen(ri->query_string), "recent", v, sizeof v) > 0) {
        char *end;
        long n = strtol(v, &end, 10);
        if (*end || n < 0 || n > ALARM_HISTORY) return send_error(conn, 400, "recent: 0..128", NULL);
        recent = (int)n;
    }
    alarm_entry_t *l = malloc(sizeof *l * ALARM_ACTIVE_MAX);
    alarm_rec_t *h = malloc(sizeof *h * ALARM_HISTORY);
    if (!l || !h) {
        free(l);
        free(h);
        return send_error(conn, 500, "out of memory", NULL);
    }
    int n = alarm_list(l, ALARM_ACTIVE_MAX);
    cJSON *doc = cJSON_CreateObject(), *act = cJSON_AddArrayToObject(doc, "active");
    for (int i = 0; i < n; ++i) cJSON_AddItemToArray(act, entry_json(&l[i]));
    /* The history, newest first. */
    cJSON *rec = cJSON_AddArrayToObject(doc, "recent");
    int k = 0;
    alarm_rec_t r;
    for (uint64_t cur = 0; alarm_next(&cur, &r);) h[k++ % ALARM_HISTORY] = r;
    for (int i = 0; i < recent && i < k && i < ALARM_HISTORY; ++i)
        cJSON_AddItemToArray(rec, api_alarm_rec_json(&h[(k - 1 - i) % ALARM_HISTORY]));
    cJSON_AddBoolToObject(doc, "buzzer", alarm_buzzing());
    /* the recorder's alarm outputs (a rule's alarm_out), 0 none */
    cJSON_AddNumberToObject(doc, "outputs", g_outputs ? g_outputs() : 0);
    /* Every source with its name, for the rules' pages (Alarm's). */
    cJSON *ss = cJSON_AddArrayToObject(doc, "sources");
    for (int s = 0; ss && s < ALARM_SRC_N; ++s) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "key", alarm_src_name(s));
        cJSON_AddStringToObject(o, "label", alarm_src_label(s));
        cJSON_AddItemToArray(ss, o);
    }
    free(l);
    free(h);
    return send_json(conn, 200, doc);
}

static int do_ack(struct mg_connection *conn)
{
    size_t len;
    int status;
    char *body = read_body(conn, &len, &status);
    if (!body) return send_error(conn, status, status == 413 ? "body too large" : "cannot read the body", NULL);
    cJSON *doc = len ? cJSON_Parse(body) : cJSON_CreateObject();
    free(body);
    if (!cJSON_IsObject(doc)) {
        cJSON_Delete(doc);
        return send_error(conn, 400, "a JSON object: {\"id\": N}, or {} for every alarm", NULL);
    }
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(doc, "id");
    double v = cJSON_IsNumber(id) ? id->valuedouble : 0;
    int bad = id && (!cJSON_IsNumber(id) || v < 1 || v > 4294967295.0 || v != (double)(unsigned)v);
    cJSON_Delete(doc);
    if (bad) return send_error(conn, 400, "id: an alarm's id", NULL);
    const char *who = api_request_user();
    int n = alarm_ack_by(id ? (unsigned)v : 0, who && who[0] ? who : "api");
    if (id && !n) return send_error(conn, 404, "no such alarm waiting to be acknowledged", NULL);
    if (n) {
        if (id) oplog_pushf(NULL, NULL, "alarm_ack", "alarm %u", (unsigned)v);
        else oplog_pushf(NULL, NULL, "alarm_ack", "all: %d", n);
    }
    cJSON *out = cJSON_CreateObject();
    cJSON_AddNumberToObject(out, "acknowledged", n);
    return send_json(conn, 200, out);
}

/* The buzzer for a second, as the screen's Actions page tests it: the
 * app drives it (buzzer.c), set before api_start (main.c). One test at a
 * time; the request holds its server thread for that second. */
static int (*g_buzzer)(int on, char *err, size_t cap);
static pthread_mutex_t g_buzz_lock = PTHREAD_MUTEX_INITIALIZER;

void api_set_buzzer(int (*fn)(int on, char *err, size_t cap)) { g_buzzer = fn; }

static int do_buzzer_test(struct mg_connection *conn)
{
    if (!g_buzzer) return send_error(conn, 503, "this vigild has no buzzer", NULL);
    /* An alarm's buzzer is not the test's to start or stop. */
    if (alarm_buzzing()) return send_error(conn, 409, "an alarm sounds the buzzer now: acknowledge it first", NULL);
    if (pthread_mutex_trylock(&g_buzz_lock) != 0) return send_error(conn, 409, "the buzzer is being tested", NULL);
    char err[160] = "";
    int rc = g_buzzer(1, err, sizeof err);
    if (rc < 0) {
        pthread_mutex_unlock(&g_buzz_lock);
        return send_error(conn, 409, err[0] ? err : "no buzzer: set the GPIO it is on", NULL);
    }
    usleep(1000 * 1000);
    /* An alarm that began meanwhile keeps it sounding (the alarm worker
     * set it on and does not set it again). */
    int off = alarm_buzzing() ? 0 : g_buzzer(0, err, sizeof err);
    pthread_mutex_unlock(&g_buzz_lock);
    if (off < 0) return send_error(conn, 500, err[0] ? err : "the buzzer could not be turned off", NULL);
    cJSON *out = cJSON_CreateObject();
    cJSON_AddBoolToObject(out, "ok", 1);
    return send_json(conn, 200, out);
}

static int do_caps(struct mg_connection *conn)
{
    const struct mg_request_info *ri = mg_get_request_info(conn);
    char v[16] = "";
    int one = -1;
    if (ri->query_string && mg_get_var(ri->query_string, strlen(ri->query_string), "channel", v, sizeof v) > 0) {
        char *end;
        long n = strtol(v, &end, 10);
        if (*end || n < 1 || n > CHANNEL_MAX) return send_error(conn, 400, "channel: a channel's number", NULL);
        one = (int)n - 1;
    }
    cJSON *doc = cJSON_CreateObject(), *a = cJSON_AddArrayToObject(doc, "channels");
    for (int ch = one < 0 ? 0 : one; ch < (one < 0 ? CHANNEL_MAX : one + 1); ++ch) {
        cio_caps_t c;
        cam_io_caps(ch, one >= 0, &c);
        if (one < 0 && c.state == CIO_NONE) continue;
        cJSON_AddItemToArray(a, cio_caps_json(ch, &c));
    }
    return send_json(conn, 200, doc);
}

static int do_caps_refresh(struct mg_connection *conn)
{
    size_t len;
    int status;
    char *body = read_body(conn, &len, &status);
    if (!body) return send_error(conn, status, status == 413 ? "body too large" : "cannot read the body", NULL);
    cJSON *doc = len ? cJSON_Parse(body) : cJSON_CreateObject();
    free(body);
    const cJSON *c = cJSON_IsObject(doc) ? cJSON_GetObjectItemCaseSensitive(doc, "channel") : NULL;
    int bad = !cJSON_IsObject(doc) || (c && (!cJSON_IsNumber(c) || c->valueint < 1 || c->valueint > CHANNEL_MAX));
    int ch = c && !bad ? c->valueint - 1 : -1;
    cJSON_Delete(doc);
    if (bad) return send_error(conn, 400, "a JSON object: {\"channel\": N}, or {} for every camera", NULL);
    if (cam_io_refresh(ch) < 0) return send_error(conn, 503, "cannot ask now", NULL);
    cJSON *out = cJSON_CreateObject();
    cJSON_AddBoolToObject(out, "asked", 1);
    return send_json(conn, 202, out);
}

int api_alarm_request(struct mg_connection *conn, const char *uri, const char *method)
{
    int get = !strcmp(method, "GET") || !strcmp(method, "HEAD");
    if (!strcmp(uri, "/api/v1/alarms")) return get ? do_get(conn) : method_not_allowed(conn, "GET, HEAD");
    if (!strcmp(uri, "/api/v1/alarms/ack"))
        return !strcmp(method, "POST") ? do_ack(conn) : method_not_allowed(conn, "POST");
    if (!strcmp(uri, "/api/v1/alarms/buzzer_test"))
        return !strcmp(method, "POST") ? do_buzzer_test(conn) : method_not_allowed(conn, "POST");
    if (!strcmp(uri, "/api/v1/alarms/caps"))
        return get ? do_caps(conn) : !strcmp(method, "POST") ? do_caps_refresh(conn)
                                   : method_not_allowed(conn, "GET, HEAD, POST");
    return 0;
}
