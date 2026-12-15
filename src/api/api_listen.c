/* SPDX-License-Identifier: GPL-3.0-or-later */
/* api_listen.c — a camera's sound to a browser (docs/api.md, "Listen"):
 *
 *   WebSocket /api/v1/channels/N/audio   the main stream's sound as it
 *                                        comes from the camera
 *
 * Text messages say what comes:
 *   {"state":"audio","codec":"pcma"|"pcmu"|"aac"|"opus","rate":8000,
 *    "channels":1,"config":"<hex>"}   (AAC: its AudioSpecificConfig)
 *   {"state":"none"}                   no sound from it for NONE_MS (at the
 *                                      start, or since the last frame)
 *   {"state":"gap"}                    frames were dropped before the next
 * and each frame after it is one binary message: G.711 bytes, one AAC
 * access unit (no ADTS) or one Opus packet. It plays as it comes (live,
 * not lined up with the pictures of /live). A slow browser loses frames,
 * never holds the camera up: they go through a bounded queue to this
 * socket's own writer, and the next frame is told to follow a gap. The
 * socket closes when the web session that opened it ends. Permission:
 * live; with the API's authentication off, as every /api/v1 call. */
#define _DEFAULT_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "civetweb.h"
#include "cJSON.h"

#include "api_int.h"
#include "log.h"
#include "stream_tap.h"
#include "users.h"
#include "vg_thread.h"

/* Listening sockets at once, on both servers: each holds a CivetWeb
 * worker for as long as it is open (web.c and api.c count them in). */
#define LWS_MAX    4
#define QUEUE_MAX  (64u << 10)      /* bytes waiting for a browser; past it, frames are dropped */
#define NONE_MS    3000             /* no sound that long: said */

typedef struct item {
    struct item *next;
    int          text;
    size_t       len;
    uint8_t      data[];
} item_t;

typedef struct {
    int                    ch;      /* 0-based */
    struct mg_connection  *conn;
    stream_tap_t          *tap;
    pthread_t              th;
    int                    th_up;
    pthread_mutex_t        mu;
    pthread_cond_t         cv;
    item_t                *head, *tail;
    size_t                 queued;
    int                    stop, heard, gap;
    long long              last_ms;     /* the last frame's time */
    vg_audio_info_t        said;    /* the format said last */
    char                   sess[72];
} lws_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int             g_open;

static long long mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int channel_of(const char *uri)
{
    int ch = 0, used = 0;
    if (sscanf(uri, "/api/v1/channels/%d/audio%n", &ch, &used) != 1 || !used || uri[used]) return 0;
    return ch >= 1 && ch <= CHANNEL_MAX ? ch : 0;
}

/* Under w->mu: one message on the queue: 0, or -1 (full, out of memory:
 * not queued). */
static int enqueue(lws_t *w, int text, const void *data, size_t len)
{
    if (w->queued + len > QUEUE_MAX) return -1;
    item_t *it = malloc(sizeof *it + len);
    if (!it) return -1;
    it->next = NULL;
    it->text = text;
    it->len = len;
    memcpy(it->data, data, len);
    if (w->tail) w->tail->next = it;
    else w->head = it;
    w->tail = it;
    w->queued += len;
    pthread_cond_signal(&w->cv);
    return 0;
}

static const char *codec_word(vg_acodec_t c)
{
    return c == VG_AUDIO_PCMA ? "pcma" : c == VG_AUDIO_PCMU ? "pcmu" : c == VG_AUDIO_AAC ? "aac"
         : c == VG_AUDIO_OPUS ? "opus" : "none";
}

static void on_audio(void *user, const vg_audio_t *a)
{
    lws_t *w = user;
    if (!a || !a->info || !a->len) return;
    pthread_mutex_lock(&w->mu);
    if (w->stop) {                      /* the writer has gone: nothing drains the queue */
        pthread_mutex_unlock(&w->mu);
        return;
    }
    w->last_ms = mono_ms();
    const vg_audio_info_t *i = a->info;
    if (!w->heard || i->codec != w->said.codec || i->rate != w->said.rate || i->channels != w->said.channels ||
        i->config_len != w->said.config_len || memcmp(i->config, w->said.config, i->config_len)) {
        char hex[2 * VG_AUDIO_CONFIG_MAX + 1] = "", msg[256];
        for (size_t k = 0; k < i->config_len && k < VG_AUDIO_CONFIG_MAX; ++k) snprintf(hex + 2 * k, 3, "%02x", i->config[k]);
        int n = snprintf(msg, sizeof msg, "{\"state\":\"audio\",\"codec\":\"%s\",\"rate\":%u,\"channels\":%u,\"config\":\"%s\"}",
                         codec_word(i->codec), i->rate, i->channels ? i->channels : 1, hex);
        /* Not queued: neither is the frame, and the format is said with
         * the next one (no frame goes out in a format not said). */
        if (enqueue(w, 1, msg, (size_t)n) < 0) {
            w->gap = 1;
            pthread_mutex_unlock(&w->mu);
            return;
        }
        w->said = *i;
        w->heard = 1;
    }
    if (w->gap) {
        if (enqueue(w, 1, "{\"state\":\"gap\"}", 15) < 0) {
            pthread_mutex_unlock(&w->mu);
            return;
        }
        w->gap = 0;
    }
    if (enqueue(w, 0, a->data, a->len) < 0) {
        /* A slow browser: what is queued is the oldest sound, and the
         * newest is what it should hear. All of it goes, the format is
         * said again, then a gap, then this frame. */
        for (item_t *it = w->head, *n; it; it = n) {
            n = it->next;
            free(it);
        }
        w->head = w->tail = NULL;
        w->queued = 0;
        w->heard = 0;
        w->gap = 1;
    }
    pthread_mutex_unlock(&w->mu);
}

/* The socket's writer: the queue to the browser; "none" when no sound
 * came for NONE_MS. It ends when the socket fails or the session that
 * opened it ends, and then closes the socket itself: the browser sends
 * nothing that would make CivetWeb notice. */
static void *writer(void *arg)
{
    vg_thread_name("api-listen");
    lws_t *w = arg;
    long long checked = mono_ms();
    int told_none = 0, closing = 0;
    pthread_mutex_lock(&w->mu);
    w->last_ms = checked;
    while (!w->stop) {
        long long now = mono_ms();
        /* The web session that let it in ended: so does this, queued
         * sound or not. */
        if (w->sess[0] && now - checked >= 1000) {
            checked = now;
            pthread_mutex_unlock(&w->mu);
            int alive = api_session_alive(w->sess);
            pthread_mutex_lock(&w->mu);
            if (!alive) {
                closing = 1;
                break;
            }
        }
        if (!w->head) {
            if (now - w->last_ms >= NONE_MS) {
                if (!told_none) {
                    told_none = 1;
                    enqueue(w, 1, "{\"state\":\"none\"}", 16);
                    continue;
                }
            } else {
                told_none = 0;
            }
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            ts.tv_nsec += 250 * 1000000L;
            if (ts.tv_nsec >= 1000000000L) {
                ++ts.tv_sec;
                ts.tv_nsec -= 1000000000L;
            }
            pthread_cond_timedwait(&w->cv, &w->mu, &ts);
            continue;
        }
        item_t *it = w->head;
        w->head = it->next;
        if (!w->head) w->tail = NULL;
        w->queued -= it->len;
        pthread_mutex_unlock(&w->mu);
        int rc = mg_websocket_write(w->conn, it->text ? MG_WEBSOCKET_OPCODE_TEXT : MG_WEBSOCKET_OPCODE_BINARY,
                                    (const char *)it->data, it->len);
        free(it);
        pthread_mutex_lock(&w->mu);
        if (rc <= 0) {
            closing = 1;
            break;
        }
    }
    w->stop = 1;                        /* on_audio queues nothing more */
    pthread_mutex_unlock(&w->mu);
    if (closing) mg_websocket_write(w->conn, MG_WEBSOCKET_OPCODE_CONNECTION_CLOSE, "", 0);
    return NULL;
}

/* Checked only: nothing is claimed here. CivetWeb calls no close handler
 * when the handshake after this fails, so the slot and the state are
 * taken in ws_ready, once the socket is one. */
static int ws_connect(const struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;
    const struct mg_request_info *ri = mg_get_request_info(conn);
    if (!(api_request_perms() & PERM_LIVE)) {
        send_error((struct mg_connection *)conn, 403, "permission denied: needs live", NULL);
        return 1;
    }
    if (!api_origin_ok(conn)) {
        send_error((struct mg_connection *)conn, 403, "not from this host's page", NULL);
        return 1;
    }
    if (!channel_of(ri->local_uri)) {
        send_error((struct mg_connection *)conn, 404, "no such channel", NULL);
        return 1;
    }
    pthread_mutex_lock(&g_lock);
    int full = g_open >= LWS_MAX;
    pthread_mutex_unlock(&g_lock);
    if (full) {
        send_error((struct mg_connection *)conn, 503, "too many listening connections", NULL);
        return 1;
    }
    return 0;
}

static void ws_ready(struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;
    const struct mg_request_info *ri = mg_get_request_info(conn);
    pthread_mutex_lock(&g_lock);
    int full = g_open >= LWS_MAX;           /* another came between */
    if (!full) ++g_open;
    pthread_mutex_unlock(&g_lock);
    lws_t *w = full ? NULL : calloc(1, sizeof *w);
    if (!w) {
        if (!full) {
            pthread_mutex_lock(&g_lock);
            --g_open;
            pthread_mutex_unlock(&g_lock);
        }
        mg_websocket_write(conn, MG_WEBSOCKET_OPCODE_TEXT, "{\"state\":\"busy\"}", 16);
        mg_websocket_write(conn, MG_WEBSOCKET_OPCODE_CONNECTION_CLOSE, "", 0);
        return;
    }
    w->ch = channel_of(ri->local_uri) - 1;
    pthread_mutex_init(&w->mu, NULL);
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);   /* the waits do not follow the wall clock */
    pthread_cond_init(&w->cv, &ca);
    pthread_condattr_destroy(&ca);
    snprintf(w->sess, sizeof w->sess, "%s", api_request_session());
    w->conn = conn;
    mg_set_user_connection_data(conn, w);
    w->th_up = pthread_create(&w->th, NULL, writer, w) == 0;
    if (!w->th_up) {
        /* Nothing would send: closed now, rather than a socket that only
         * fills its queue. */
        mg_websocket_write(conn, MG_WEBSOCKET_OPCODE_CONNECTION_CLOSE, "", 0);
        return;
    }
    /* Sound only (no video callback): no GOP kept for it, and it does not
     * wait for a keyframe. */
    w->tap = stream_tap_open_av(w->ch, 0, NULL, on_audio, w);
    if (!w->tap) {
        pthread_mutex_lock(&w->mu);
        enqueue(w, 1, "{\"state\":\"none\"}", 16);
        pthread_mutex_unlock(&w->mu);
    }
}

static int ws_data(struct mg_connection *conn, int bits, char *data, size_t len, void *cbdata)
{
    (void)conn, (void)data, (void)len, (void)cbdata;
    return (bits & 0x0f) != MG_WEBSOCKET_OPCODE_CONNECTION_CLOSE;   /* nothing to take from the browser */
}

static void ws_close(const struct mg_connection *conn, void *cbdata)
{
    (void)cbdata;
    lws_t *w = mg_get_user_connection_data(conn);
    if (!w) return;
    mg_set_user_connection_data(conn, NULL);
    stream_tap_close(w->tap);           /* after it, on_audio is not running for it */
    pthread_mutex_lock(&w->mu);
    w->stop = 1;
    pthread_cond_signal(&w->cv);
    pthread_mutex_unlock(&w->mu);
    if (w->th_up) pthread_join(w->th, NULL);
    for (item_t *it = w->head, *n; it; it = n) {
        n = it->next;
        free(it);
    }
    pthread_cond_destroy(&w->cv);
    pthread_mutex_destroy(&w->mu);
    free(w);
    pthread_mutex_lock(&g_lock);
    --g_open;
    pthread_mutex_unlock(&g_lock);
}

void api_listen_mount(struct mg_context *ctx)
{
    mg_set_websocket_handler(ctx, "/api/v1/channels/*/audio$", ws_connect, ws_ready, ws_data, ws_close, NULL);
}
