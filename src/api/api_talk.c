/* SPDX-License-Identifier: GPL-3.0-or-later */
/* api_talk.c — talking to a camera over the API (docs/api.md, Talk):
 *
 *   GET /api/v1/channels/N/talk[?wait=MS]   whether the camera takes talk,
 *                                           in what, who talks now
 *   WebSocket /api/v1/channels/N/talk       the voice: binary messages of
 *                                           a 4-byte header (u16 LE rate,
 *                                           u16 0) and 16-bit LE mono PCM
 *
 * The WebSocket is one talk session (talk.h): opened, it takes the
 * channel (or is told who has it and closed); every message is sound;
 * closing it lets go, and what was said still reaches the camera. The
 * server says how it goes in text messages:
 *   {"state":"connecting","backend":"netip"}
 *   {"state":"talking","backend":"netip","codec":"G.711A"}
 *   {"state":"ended","error":"..."}          (then it closes)
 *   {"state":"refused","error":"...","owner":"..."}   busy, no talk (then it closes)
 * Permission: talk, on both servers (on port 80 as the session's user,
 * from this host's page only). */
#define _DEFAULT_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "civetweb.h"
#include "cJSON.h"

#include "api_int.h"
#include "audio_fmt.h"
#include "log.h"
#include "logs.h"
#include "talk.h"
#include "users.h"

#define TWS_MAX    4                /* talk WebSockets at once: each holds a server worker */
#define MSG_MAX    (4 + 48000 / 5 * 2)  /* 200 ms at 48 kHz */

typedef struct {
    int          ch;                /* 0-based */
    talk_sess_t *s;
    char         user[USERS_NAME_MAX];
    char         via[8];            /* "web", "api" */
    char         addr[48];
    char         sess[72];          /* the web server's session, when it let it in */
    talk_sstate_t told;
    long long    checked_ms;
    int          done;
} tws_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int             g_open;

static long long mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* "/api/v1/channels/3/talk" -> 3; 0 if not that. */
static int channel_of(const char *uri)
{
    int ch = 0, used = 0;
    if (sscanf(uri, "/api/v1/channels/%d/talk%n", &ch, &used) != 1 || !used || uri[used]) return 0;
    return ch;
}

static cJSON *info_json(int ch, const talk_info_t *i)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "channel", ch);
    cJSON_AddStringToObject(o, "state", talk_state_name(i->state));
    if (i->state == TALK_READY) cJSON_AddTrueToObject(o, "supported");
    else if (i->state == TALK_NONE || i->state == TALK_OFF) cJSON_AddFalseToObject(o, "supported");
    else cJSON_AddNullToObject(o, "supported");
    cJSON_AddStringToObject(o, "backend", talk_backend_name(i->backend));
    cJSON_AddStringToObject(o, "codec", audio_codec_name(i->codec));
    cJSON_AddBoolToObject(o, "busy", i->busy);
    cJSON_AddStringToObject(o, "owner", i->owner);
    cJSON_AddBoolToObject(o, "talking", i->talking);
    cJSON_AddNumberToObject(o, "since_ms", (double)i->since_ms);
    cJSON_AddStringToObject(o, "error", i->error);
    return o;
}

int api_talk_request(struct mg_connection *conn, const char *uri, const char *method)
{
    int ch = channel_of(uri);
    if (!ch) return 0;
    if (strcmp(method, "GET") && strcmp(method, "HEAD")) return method_not_allowed(conn, "GET, HEAD");
    talk_info_t i;
    if (talk_info(ch - 1, &i, 1) < 0) return send_error(conn, 404, "no such channel", NULL);
    const struct mg_request_info *ri = mg_get_request_info(conn);
    char v[16];
    int wait = 0;
    if (ri->query_string && mg_get_var(ri->query_string, strlen(ri->query_string), "wait", v, sizeof v) > 0)
        wait = atoi(v);
    wait = wait < 0 ? 0 : wait > 10000 ? 10000 : wait;
    /* ?wait: until the camera has said whether it takes talk (or that long). */
    for (int t = 0; i.state == TALK_PROBING && t < wait; t += 50) {
        usleep(50000);
        talk_info(ch - 1, &i, 0);
    }
    if (mg_get_header(conn, "Upgrade")) return send_error(conn, 400, "WebSocket upgrade refused", NULL);
    return send_json(conn, 200, info_json(ch, &i));
}

/* ---- the WebSocket ------------------------------------------------------------------------- */

static void say(struct mg_connection *conn, cJSON *o)
{
    char *t = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (t) mg_websocket_write(conn, MG_WEBSOCKET_OPCODE_TEXT, t, strlen(t));
    free(t);
}

static void say_end(struct mg_connection *conn, tws_t *w, const char *state, const char *err, const char *owner)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "state", state);
    cJSON_AddStringToObject(o, "error", err ? err : "");
    if (owner) cJSON_AddStringToObject(o, "owner", owner);
    say(conn, o);
    mg_websocket_write(conn, MG_WEBSOCKET_OPCODE_CONNECTION_CLOSE, "", 0);
    w->done = 1;
}

static int ws_connect(const struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;
    const struct mg_request_info *ri = mg_get_request_info(conn);
    int ch = channel_of(ri->local_uri);
    if (!(api_request_perms() & PERM_TALK)) {
        vg_log("api: talk to %s refused to %s: needs talk", ri->local_uri,
               api_request_user()[0] ? api_request_user() : "?");
        send_error((struct mg_connection *)conn, 403, "permission denied: needs talk", NULL);
        return 1;
    }
    if (!api_origin_ok(conn)) {
        vg_log("api: talk WebSocket from %s refused: Origin %s is not this host", ri->remote_addr,
               mg_get_header(conn, "Origin"));
        send_error((struct mg_connection *)conn, 403, "not from this host's page", NULL);
        return 1;
    }
    talk_info_t i;
    if (!ch || talk_info(ch - 1, &i, 0) < 0) {
        send_error((struct mg_connection *)conn, 404, "no such channel", NULL);
        return 1;
    }
    pthread_mutex_lock(&g_lock);
    int full = g_open >= TWS_MAX;
    if (!full) ++g_open;
    pthread_mutex_unlock(&g_lock);
    if (full) {
        send_error((struct mg_connection *)conn, 503, "too many talk connections", NULL);
        return 1;
    }
    tws_t *w = calloc(1, sizeof *w);
    if (!w) {
        pthread_mutex_lock(&g_lock);
        --g_open;
        pthread_mutex_unlock(&g_lock);
        return 1;
    }
    w->ch = ch - 1;
    snprintf(w->user, sizeof w->user, "%s", api_request_user());
    snprintf(w->addr, sizeof w->addr, "%s", ri->remote_addr);
    snprintf(w->sess, sizeof w->sess, "%s", api_request_session());
    snprintf(w->via, sizeof w->via, "%s", w->sess[0] ? "web" : "api");
    w->told = (talk_sstate_t)-1;
    mg_set_user_connection_data(conn, w);
    return 0;
}

static void ws_ready(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;
    tws_t *w = mg_get_user_connection_data(conn);
    if (!w) return;
    api_qos_conn(conn, QOS_ALARM);
    char owner[TALK_OWNER_LEN], who[TALK_OWNER_LEN];
    snprintf(owner, sizeof owner, "%s (%s %s)", w->user[0] ? w->user : "anonymous", w->via, w->addr);
    int rc = talk_open(w->ch, owner, &w->s, who, sizeof who);
    if (rc != TALK_OK) {
        char err[160];
        snprintf(err, sizeof err, "%s%s%s", talk_rc_text(rc), rc == TALK_ENOTALK && who[0] ? ": " : "",
                 rc == TALK_ENOTALK ? who : "");
        say_end(conn, w, "refused", err, rc == TALK_EBUSY ? who : NULL);
        return;
    }
    oplog_pushf(w->user, w->via, "talk", "CAM%d from %s", w->ch + 1, w->addr);
    talk_info_t i;
    talk_info(w->ch, &i, 0);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "state", "connecting");
    cJSON_AddStringToObject(o, "backend", talk_backend_name(i.backend));
    say(conn, o);
    w->told = TALK_S_CONNECTING;
    w->checked_ms = mono_ms();
}

/* Say what changed; 0 when the session ended (the connection closes). */
static int report(struct mg_connection *conn, tws_t *w)
{
    talk_status_t st;
    talk_status(w->s, &st);
    if (st.state == w->told) return 1;
    w->told = st.state;
    if (st.state == TALK_S_ENDED) {
        say_end(conn, w, "ended", st.error[0] ? st.error : "stopped", NULL);
        return 0;
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "state", talk_sstate_name(st.state));
    cJSON_AddStringToObject(o, "backend", talk_backend_name(st.backend));
    cJSON_AddStringToObject(o, "codec", audio_codec_name(st.codec));
    say(conn, o);
    return 1;
}

static int ws_data(struct mg_connection *conn, int bits, char *data, size_t len, void *cbdata)
{
    (void)cbdata;
    tws_t *w = mg_get_user_connection_data(conn);
    int op = bits & 0x0f;
    if (op == MG_WEBSOCKET_OPCODE_CONNECTION_CLOSE) return 0;
    if (!w || w->done || !w->s) return 0;
    long long now = mono_ms();
    if (now - w->checked_ms >= 1000) {
        w->checked_ms = now;
        /* A browser's talk lasts as long as its login. */
        if (w->sess[0] && !api_session_alive(w->sess)) {
            say_end(conn, w, "ended", "logged out", NULL);
            return 0;
        }
    }
    if (op == MG_WEBSOCKET_OPCODE_BINARY) {
        const uint8_t *p = (const uint8_t *)data;
        unsigned rate = len >= 4 ? (unsigned)(p[0] | p[1] << 8) : 0;
        if (len < 4 || len > MSG_MAX || (len - 4) % 2 || rate < 8000 || rate > 48000) {
            say_end(conn, w, "ended", "not talk audio: a 4-byte header (rate, 0), then 16-bit mono PCM", NULL);
            return 0;
        }
        size_t n = (len - 4) / 2;
        int16_t pcm[MSG_MAX / 2];
        for (size_t k = 0; k < n; ++k) pcm[k] = (int16_t)(p[4 + 2 * k] | p[5 + 2 * k] << 8);
        talk_write(w->s, pcm, n, rate);
    }
    return report(conn, w);
}

static void ws_close(const struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;
    tws_t *w = mg_get_user_connection_data(conn);
    if (!w) return;
    mg_set_user_connection_data(conn, NULL);
    if (w->s) talk_close(w->s);
    free(w);
    pthread_mutex_lock(&g_lock);
    --g_open;
    pthread_mutex_unlock(&g_lock);
}

void api_talk_mount(struct mg_context *ctx)
{
    mg_set_websocket_handler(ctx, "/api/v1/channels/*/talk$", ws_connect, ws_ready, ws_data, ws_close, NULL);
}
