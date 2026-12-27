/* SPDX-License-Identifier: GPL-3.0-or-later */
/* dahua_ctl.c — a client connection to Dahua's private protocol (see
 * dahua_ctl.h, and dahua_proto.h for the formats and their sources). */
#define _DEFAULT_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>

#include "cJSON.h"
#include "dahua_ctl.h"
#include "net.h"
#include "source.h"
#include "vg_wait.h"

#define LOGIN_SECS 10
#define RPC_MAX    (1u << 20)               /* an answer longer than this is not one we asked for */

/* How each device was logged in to last: DH_TR_AUTO starts with that. A
 * device without DHIP keeps silent until the call for it times out, four
 * seconds before each connection. */
#define KNOWN_MAX 64
static pthread_mutex_t g_known_mu = PTHREAD_MUTEX_INITIALIZER;
static struct known {
    char host[128];
    int  port, dhip_port;                   /* dhip_port 0: DVRIP's login */
} g_known[KNOWN_MAX];
static unsigned g_known_at;

/* The DHIP port, 0 for DVRIP's login, -1 not known. */
static int known_get(const dahua_ctl_t *c)
{
    int got = -1;
    pthread_mutex_lock(&g_known_mu);
    for (int i = 0; got < 0 && i < KNOWN_MAX; ++i)
        if (g_known[i].host[0] && g_known[i].port == c->port && !strcmp(g_known[i].host, c->host)) got = g_known[i].dhip_port;
    pthread_mutex_unlock(&g_known_mu);
    return got;
}

/* `dhip_port` as known_get returns it; -1 forgets. */
static void known_set(const dahua_ctl_t *c, int dhip_port)
{
    pthread_mutex_lock(&g_known_mu);
    struct known *k = NULL;
    for (int i = 0; !k && i < KNOWN_MAX; ++i)
        if (g_known[i].host[0] && g_known[i].port == c->port && !strcmp(g_known[i].host, c->host)) k = &g_known[i];
    if (dhip_port < 0) {
        if (k) k->host[0] = 0;
    } else {
        if (!k) k = &g_known[g_known_at++ % KNOWN_MAX];
        snprintf(k->host, sizeof k->host, "%s", c->host);
        k->port = c->port;
        k->dhip_port = dhip_port;
    }
    pthread_mutex_unlock(&g_known_mu);
}

int dahua_ctl_init(dahua_ctl_t *c, const cam_addr_t *a, const volatile int *quit, char *err, size_t cap)
{
    memset(c, 0, sizeof *c);
    c->fd = -1;
    c->quit = quit;
    c->port = DH_PORT;
    c->dhip_port = DH_DHIP_PORT;
    if (!a->host[0] || strlen(a->host) >= sizeof c->host || strlen(a->user) >= sizeof c->user ||
        strlen(a->password) >= sizeof c->pass) {
        snprintf(err, cap, "no camera address Dahua's protocol can use");
        return -1;
    }
    snprintf(c->host, sizeof c->host, "%s", a->host);
    snprintf(c->user, sizeof c->user, "%s", a->user[0] ? a->user : "admin");
    snprintf(c->pass, sizeof c->pass, "%s", a->password);
    if (cam_is(a, "dahua")) {
        c->port = cam_port(a);
        c->channel = a->channel >= 0 && a->channel <= 255 ? a->channel : 0;
        c->stream = cam_stream_sub(a);
        c->transport = !strcmp(a->transport, "dvrip") ? DH_TR_DVRIP : !strcmp(a->transport, "dhip") ? DH_TR_DHIP
                                                                                                 : DH_TR_AUTO;
    }
    return 0;
}

void dahua_ctl_hangup(dahua_ctl_t *c)
{
    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
    c->session = 0;
    c->dhip = 0;
    net_rx_reset(&c->rx);
    c->body = NULL;
    c->body_len = c->pending = 0;
    c->frag_len = c->frag_want = 0;
    cJSON_Delete(c->got_rpc);
    c->got_rpc = NULL;
    free(c->got_text);
    c->got_text = NULL;
    c->want_id = c->want_tid = 0;
    dahua_ctl_post_drop(c);
}

void dahua_ctl_close(dahua_ctl_t *c)
{
    dahua_ctl_hangup(c);
    net_rx_free(&c->rx);
    free(c->frag);
    c->frag = NULL;
    memset(c->pass, 0, sizeof c->pass);
}

int dahua_ctl_send(dahua_ctl_t *c, const uint8_t h[DH_HDR_LEN], const void *body, size_t len)
{
    if (c->fd < 0) return -1;
    struct iovec iov[2] = { { (void *)h, DH_HDR_LEN }, { (void *)body, len } };
    struct msghdr m = { .msg_iov = iov, .msg_iovlen = body && len ? 2 : 1 };
    /* A blocking socket still writes short: a signal, or the send timeout
     * (net.h) running out with the camera's window full after part of it
     * went. The rest follows; a send that moves nothing in its timeout is
     * a stalled connection, hung up as before (half a packet on it cannot
     * be taken back). */
    for (;;) {
        ssize_t n = sendmsg(c->fd, &m, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR && !(c->quit && *c->quit)) continue;
        if (n <= 0) {
            dahua_ctl_hangup(c);
            return -1;
        }
        size_t k = (size_t)n;
        while (m.msg_iovlen && k >= m.msg_iov[0].iov_len) {
            k -= m.msg_iov[0].iov_len;
            ++m.msg_iov;
            --m.msg_iovlen;
        }
        if (!m.msg_iovlen) break;
        m.msg_iov[0].iov_base = (uint8_t *)m.msg_iov[0].iov_base + k;
        m.msg_iov[0].iov_len -= k;
    }
    c->last_sent = vg_mono_s();
    return 0;
}

void dahua_ctl_heartbeat(dahua_ctl_t *c)
{
    int every = c->dhip && c->keepalive_s > 0 ? c->keepalive_s * 2 / 3 : DAHUA_HEARTBEAT_S;
    if (every < 5) every = 5;
    if (c->fd < 0 || vg_mono_s() - c->last_sent < every) return;
    uint8_t h[DH_HDR_LEN];
    if (!c->dhip) {
        dh_header(h, DH_CMD_HEARTBEAT, 0);
        dahua_ctl_send(c, h, NULL, 0);
        return;
    }
    /* DHIP has no heartbeat packet: global.keepAlive, its answer ignored [C][D]. */
    char j[160];
    uint32_t id = ++c->id;
    int n = snprintf(j, sizeof j, "{\"method\":\"global.keepAlive\",\"params\":{\"timeout\":%d,\"active\":true},"
                     "\"id\":%u,\"session\":%u}", c->keepalive_s > 0 ? c->keepalive_s : 60, id, c->session);
    dh_dhip_header(h, c->session, id, (size_t)n);
    dahua_ctl_send(c, h, j, (size_t)n);
}

/* One step of reading a packet: 1 when a whole one is in hdr/body, 0
 * when nothing more is there (or the 1 s socket timeout ran out), -1
 * with `err` when the connection is gone. Reads take all the socket
 * holds (net_rx_t); the body stays in that buffer until the next call. */
static int rx(dahua_ctl_t *c, int flags, char *err, size_t cap)
{
    if (c->pending) net_rx_take(&c->rx, c->pending);
    c->pending = 0;
    c->body = NULL;
    c->body_len = 0;
    for (;;) {
        size_t need = DH_HDR_LEN;
        if (net_rx_have(&c->rx) >= DH_HDR_LEN) {
            const uint8_t *h = net_rx_data(&c->rx);
            size_t len = dh_is_dhip(h) ? dh_get32(h + 16) : dh_get32(h + 4);
            if (len > DH_PAYLOAD_MAX) {
                snprintf(err, cap, "protocol error (a packet of %zu bytes)", len);
                return -1;
            }
            need = DH_HDR_LEN + len;
            if (net_rx_have(&c->rx) >= need) {
                memcpy(c->hdr, h, DH_HDR_LEN);
                c->body = h + DH_HDR_LEN;
                c->body_len = len;
                c->pending = need;
                return 1;
            }
        }
        ssize_t r = net_rx_fill(&c->rx, c->fd, need, flags);
        if (r == 0) return 0;
        if (r == -1) { snprintf(err, cap, "connection closed"); return -1; }
        if (r == -3) { snprintf(err, cap, "out of memory"); return -1; }
        if (r < 0) {
            snprintf(err, cap, "recv: %s", strerror(errno));
            return -1;
        }
    }
}

/* One or more JSON documents (a device may put several in one message,
 * one a line [C]): its own calls to the callback, the answer waited for
 * kept. */
static void take_json(dahua_ctl_t *c, const char *p, size_t len, uint32_t hdr_id)
{
    const char *end = p + len;
    while (p < end) {
        while (p < end && (*p == ' ' || *p == '\r' || *p == '\n' || *p == '\t' || *p == 0)) ++p;
        if (p >= end) break;
        const char *stop = NULL;
        cJSON *doc = cJSON_ParseWithLengthOpts(p, (size_t)(end - p), &stop, 0);
        if (!doc || !stop || stop <= p) {
            cJSON_Delete(doc);
            break;
        }
        const cJSON *method = cJSON_GetObjectItemCaseSensitive(doc, "method");
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(doc, "id");
        uint32_t rid = cJSON_IsNumber(id) ? (uint32_t)id->valuedouble : hdr_id;
        if (cJSON_IsString(method)) {
            if (c->notify) c->notify(c->notify_user, p, (size_t)(stop - p));
            cJSON_Delete(doc);
        } else if (c->want_id && rid == c->want_id && !c->got_rpc) {
            c->got_rpc = doc;
        } else if (c->post_id && rid == c->post_id && !c->got_post) {
            c->got_post = doc;
        } else {
            cJSON_Delete(doc);
        }
        p = stop;
    }
}

static void handle(dahua_ctl_t *c)
{
    int cmd = c->hdr[0];
    if (dh_is_dhip(c->hdr)) {
        size_t n = dh_dhip_len(c->hdr);
        take_json(c, (const char *)c->body, n < c->body_len ? n : c->body_len, dh_get32(c->hdr + 12));
        return;
    }
    if (cmd == DH_CMD_RPC) {
        uint32_t id = dh_get32(c->hdr + 8), total = dh_get32(c->hdr + 16);
        if (total > c->body_len || (c->frag_len && c->frag_id == id)) {
            if (!c->frag_len || c->frag_id != id) {
                c->frag_len = 0;
                c->frag_id = id;
                c->frag_want = total;
            }
            if (c->frag_want > RPC_MAX || c->frag_len + c->body_len > c->frag_want) {
                c->frag_len = 0;                /* not what it said: dropped */
                return;
            }
            uint8_t *f = realloc(c->frag, c->frag_want + 1);
            if (!f) {
                c->frag_len = 0;
                return;
            }
            c->frag = f;
            memcpy(c->frag + c->frag_len, c->body, c->body_len);
            c->frag_len += c->body_len;
            if (c->frag_len < c->frag_want) return;
            c->frag[c->frag_len] = 0;
            size_t n = c->frag_len;
            c->frag_len = 0;
            take_json(c, (const char *)c->frag, n, id);
            return;
        }
        take_json(c, (const char *)c->body, c->body_len, id);
    } else if (cmd == DH_CMD_TEXT && c->want_tid) {
        char v[16];
        if (dh_kv((const char *)c->body, c->body_len, "TransactionID", v, sizeof v) &&
            (uint32_t)strtoul(v, NULL, 10) == c->want_tid && !c->got_text)
            c->got_text = strndup((const char *)c->body, c->body_len);
    }
    /* Heartbeat answers and the rest: nothing to do. */
}

/* Read until `done` says the awaited thing came, `secs` pass, or quit.
 * 0, -1 (connection gone: hung up), -2 (no answer in time). */
static int wait_for(dahua_ctl_t *c, int (*done)(const dahua_ctl_t *), int secs, char *err, size_t cap)
{
    time_t deadline = vg_mono_s() + secs;
    while (!done(c)) {
        if ((c->quit && *c->quit) || vg_mono_s() >= deadline) {
            snprintf(err, cap, "no answer within %d s", secs);
            return -2;
        }
        int r = rx(c, 0, err, cap);
        if (r < 0) {
            dahua_ctl_hangup(c);
            return -1;
        }
        if (r == 1) handle(c);
    }
    return 0;
}

/* The next whole packet, whatever it is (the login's steps). */
static int next_packet(dahua_ctl_t *c, time_t deadline, char *err, size_t cap)
{
    for (;;) {
        if ((c->quit && *c->quit) || vg_mono_s() >= deadline) {
            snprintf(err, cap, "no answer to the login");
            return -2;
        }
        int r = rx(c, 0, err, cap);
        if (r != 0) return r;
    }
}

/* DVRIP's login on c->port: the realm/random challenge [B][C]. */
/* *linked: it could be connected to. */
static int login_dvrip(dahua_ctl_t *c, int *linked, int *auth, int *unreach, char *err, size_t cap)
{
    net_rx_reset(&c->rx);
    c->pending = 0;
    c->dhip = 0;
    c->fd = net_connect(c->host, c->port, 3000, c->quit, err, cap);
    if (c->fd < 0) {
        if (unreach) *unreach = 1;
        return -1;
    }
    *linked = 1;
    time_t deadline = vg_mono_s() + LOGIN_SECS;
    uint8_t h[DH_HDR_LEN];
    dh_realm_request(h);
    char realm[128] = "", rnd[64] = "", body[CAM_USER_MAX + 80];
    if (dahua_ctl_send(c, h, NULL, 0) < 0) {
        snprintf(err, cap, "send failed");
        return -1;
    }
    int r;
    while ((r = next_packet(c, deadline, err, cap)) == 1 && c->hdr[0] != DH_CMD_LOGIN_REP) ;
    if (r != 1) goto fail;
    if (!dh_kv((const char *)c->body, c->body_len, "Realm", realm, sizeof realm) ||
        !dh_kv((const char *)c->body, c->body_len, "Random", rnd, sizeof rnd)) {
        snprintf(err, cap, "no login challenge (not a Dahua device, or an older login)");
        goto fail;
    }
    int n = dh_login_body(body, sizeof body, c->user, c->pass, realm, rnd);
    if (n < 0) {
        snprintf(err, cap, "user name too long");
        goto fail;
    }
    /* The realm answer's Realm is "Login to <id>" [B][C]: the whole line. */
    dh_login_header(h, (size_t)n);
    r = dahua_ctl_send(c, h, body, (size_t)n);
    memset(body, 0, sizeof body);
    if (r < 0) {
        snprintf(err, cap, "send failed");
        return -1;
    }
    while ((r = next_packet(c, deadline, err, cap)) == 1 && c->hdr[0] != DH_CMD_LOGIN_REP) ;
    if (r != 1) goto fail;
    dh_login_t l;
    dh_login_parse(c->hdr, &l);
    if (l.result != 0x0008) {
        int a;
        const char *why = dh_login_error(l.result, &a);
        snprintf(err, cap, "login refused (0x%04x): %s", l.result, why);
        if (auth) *auth = a;
        goto fail;
    }
    c->session = l.session;
    c->channels = l.channels;
    c->version = l.version;
    c->last_sent = vg_mono_s();
    return 0;
fail:
    if (r == -1 && unreach) *unreach = 1;
    dahua_ctl_hangup(c);
    return -1;
}

int dahua_ctl_connect(dahua_ctl_t *c, char *err, size_t cap)
{
    if (c->fd >= 0) return 0;
    net_rx_reset(&c->rx);
    c->pending = 0;
    c->fd = net_connect(c->host, c->port, 3000, c->quit, err, cap);
    return c->fd < 0 ? -1 : 0;
}

int dahua_ctl_ready(dahua_ctl_t *c)
{
    if (c->fd < 0) return 0;
    size_t have = net_rx_have(&c->rx) - c->pending, need = DH_HDR_LEN;
    if (have >= DH_HDR_LEN) {
        const uint8_t *h = net_rx_data(&c->rx) + c->pending;
        need += dh_is_dhip(h) ? dh_get32(h + 16) : dh_get32(h + 4);
        if (have >= need) return 1;
    }
    return 0;
}

int dahua_ctl_wait(dahua_ctl_t *const *cs, int n, int wait_ms, int *due)
{
    struct pollfd p[DAHUA_WAIT_MAX];
    int any = 0;
    if (n > DAHUA_WAIT_MAX) n = DAHUA_WAIT_MAX;
    for (int i = 0; i < n; ++i) {
        const int live = cs[i] && cs[i]->fd >= 0;
        p[i].fd = live ? cs[i]->fd : -1;
        p[i].events = POLLIN;
        p[i].revents = 0;
        due[i] = live && dahua_ctl_ready(cs[i]);
        any += due[i];
    }
    /* A packet already read (a call's wait read past its answer, or a
     * pump stopped at its limit) makes no socket readable again: the
     * poll must not sleep on it. */
    if (poll(p, (nfds_t)n, any ? 0 : wait_ms) > 0)
        for (int i = 0; i < n; ++i)
            if (p[i].fd >= 0 && p[i].revents) due[i] = 1;
    int k = 0;
    for (int i = 0; i < n; ++i) k += due[i];
    return k;
}

int dahua_ctl_recv(dahua_ctl_t *c, int dontwait, char *err, size_t cap)
{
    if (c->fd < 0) {
        snprintf(err, cap, "not connected");
        return -1;
    }
    return rx(c, dontwait ? MSG_DONTWAIT : 0, err, cap);
}

static int rpc_done(const dahua_ctl_t *c) { return c->got_rpc != NULL; }
static int text_done(const dahua_ctl_t *c) { return c->got_text != NULL; }

/* A call sent: its id, 0 with `err` (the connection is closed when the
 * send failed). */
static uint32_t call_send(dahua_ctl_t *c, const char *method, const char *params, long object, char *err,
                          size_t cap)
{
    if (c->fd < 0) {
        snprintf(err, cap, "not connected");
        return 0;
    }
    uint32_t id = ++c->id;
    if (!id) id = ++c->id;
    char obj[40] = "";
    if (object) snprintf(obj, sizeof obj, ",\"object\":%ld", object);
    size_t need = strlen(method) + (params ? strlen(params) : 4) + 128;
    char *req = malloc(need);
    if (!req) {
        snprintf(err, cap, "out of memory");
        return 0;
    }
    int n = snprintf(req, need, "{\"method\":\"%s\",\"params\":%s,\"id\":%u,\"session\":%u%s}", method,
                     params ? params : "null", id, c->session, obj);
    uint8_t h[DH_HDR_LEN];
    if (c->dhip)
        dh_dhip_header(h, c->session, id, (size_t)n);
    else
        dh_rpc_header(h, id, c->session, (size_t)n);
    int rc = dahua_ctl_send(c, h, req, (size_t)n);
    free(req);
    if (rc < 0) {
        snprintf(err, cap, "send failed");
        return 0;
    }
    return id;
}

/* A call and its answer, whatever it says: the answer (the caller's to
 * free), NULL with `err` when there was none (-1 *gone: the connection
 * was lost). */
static cJSON *call_raw(dahua_ctl_t *c, const char *method, const char *params, long object, int secs, char *err,
                       size_t cap)
{
    cJSON_Delete(c->got_rpc);
    c->got_rpc = NULL;
    uint32_t id = call_send(c, method, params, object, err, cap);
    if (!id) return NULL;
    c->want_id = id;
    int rc = wait_for(c, rpc_done, secs, err, cap);
    c->want_id = 0;
    cJSON *doc = c->got_rpc;
    c->got_rpc = NULL;
    if (rc < 0) {
        cJSON_Delete(doc);
        if (rc == -2) snprintf(err, cap, "%s: no answer within %d s", method, secs);
        return NULL;
    }
    return doc;
}

int dahua_ctl_post(dahua_ctl_t *c, const char *method, const char *params, long object, char *err, size_t cap)
{
    cJSON_Delete(c->got_post);
    c->got_post = NULL;
    c->post_id = call_send(c, method, params, object, err, cap);
    return c->post_id ? 0 : -1;
}

cJSON *dahua_ctl_posted(dahua_ctl_t *c)
{
    cJSON *doc = c->got_post;
    if (doc) c->post_id = 0;
    c->got_post = NULL;
    return doc;
}

void dahua_ctl_post_drop(dahua_ctl_t *c)
{
    c->post_id = 0;
    cJSON_Delete(c->got_post);
    c->got_post = NULL;
}

static int answer_ok(const cJSON *doc)
{
    /* A result that is not false is an answer: true, an instance number,
     * or the value itself (global.getCurrentTime gives its time as the
     * result, params null [D]). */
    const cJSON *result = cJSON_GetObjectItemCaseSensitive(doc, "result");
    return cJSON_IsTrue(result) || (cJSON_IsNumber(result) && result->valuedouble != 0) || cJSON_IsString(result) ||
           cJSON_IsObject(result) || cJSON_IsArray(result);
}

static int answer_code(const cJSON *doc)
{
    const cJSON *ec = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(doc, "error"), "code");
    return cJSON_IsNumber(ec) ? (int)ec->valuedouble : -1;
}

cJSON *dahua_ctl_rpc(dahua_ctl_t *c, const char *method, const char *params, long object, int secs, int *code,
                     char *err, size_t cap)
{
    if (code) *code = 0;
    cJSON *doc = call_raw(c, method, params, object, secs, err, cap);
    if (!doc) return NULL;
    if (answer_ok(doc)) return doc;
    const cJSON *em = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(doc, "error"), "message");
    int ec = answer_code(doc);
    if (code) *code = ec;
    snprintf(err, cap, "%s refused (%d%s%.60s)", method, ec, cJSON_IsString(em) && em->valuestring[0] ? ": " : "",
             cJSON_IsString(em) ? em->valuestring : "");
    cJSON_Delete(doc);
    return NULL;
}

/* DHIP's two global.login calls on `port` [C][D]. 0 logged in; -1 a
 * refusal or a broken connection (with *auth / *unreach); -3 nothing that
 * speaks DHIP there (no connection, or an answer that is not DHIP). */
static int login_dhip(dahua_ctl_t *c, int port, int *auth, int *unreach, char *err, size_t cap)
{
    char e2[96];
    net_rx_reset(&c->rx);
    c->pending = 0;
    c->fd = net_connect(c->host, port, 2000, c->quit, e2, sizeof e2);
    if (c->fd < 0) return -3;
    c->dhip = 1;
    c->session = 0;
    cJSON *un = cJSON_CreateString(c->user);
    char *u = un ? cJSON_PrintUnformatted(un) : NULL;    /* the name, quoted for JSON */
    cJSON_Delete(un);
    char p1[CAM_USER_MAX * 6 + 128];
    snprintf(p1, sizeof p1, "{\"userName\":%s,\"password\":\"\",\"clientType\":\"Dahua3.0-Web3.0\","
             "\"loginType\":\"Direct\"}", u ? u : "\"admin\"");
    cJSON *a = call_raw(c, "global.login", p1, 0, 4, e2, sizeof e2);
    if (!a) {
        /* No DHIP answer (an old DVRIP-only port closes or stays silent):
         * not a refusal. */
        free(u);
        dahua_ctl_hangup(c);
        return -3;
    }
    const cJSON *sid = cJSON_GetObjectItemCaseSensitive(a, "session");
    if (cJSON_IsNumber(sid)) c->session = (uint32_t)sid->valuedouble;
    else if (cJSON_IsString(sid)) c->session = (uint32_t)strtoul(sid->valuestring, NULL, 10);
    int rc = -1, ec = answer_code(a);
    if (answer_ok(a)) {
        rc = 0;                             /* a device that asks no password */
    } else if (ec == DH_RPC_CHALLENGE || ec == 401) {
        const cJSON *pr = cJSON_GetObjectItemCaseSensitive(a, "params");
        const cJSON *re = cJSON_GetObjectItemCaseSensitive(pr, "realm");
        const cJSON *ra = cJSON_GetObjectItemCaseSensitive(pr, "random");
        const cJSON *en = cJSON_GetObjectItemCaseSensitive(pr, "encryption");
        const char *enc = cJSON_IsString(en) && en->valuestring[0] ? en->valuestring : "Default";
        char pw[CAM_PASS_MAX * 2 + 64];
        if (!cJSON_IsString(re) || !cJSON_IsString(ra)) {
            snprintf(err, cap, "DHIP: no login challenge");
        } else if (dh_rpc_password(pw, sizeof pw, enc, c->user, c->pass, re->valuestring, ra->valuestring) < 0) {
            snprintf(err, cap, "DHIP: the device asks for a login this client does not make (%.24s)", enc);
        } else {
            cJSON *p = cJSON_CreateObject();
            cJSON_AddStringToObject(p, "userName", c->user);
            cJSON_AddStringToObject(p, "password", pw);
            cJSON_AddStringToObject(p, "clientType", "Dahua3.0-Web3.0");
            cJSON_AddStringToObject(p, "loginType", "Direct");
            cJSON_AddStringToObject(p, "authorityType", enc);
            cJSON_AddStringToObject(p, "passwordType", enc);
            cJSON_AddStringToObject(p, "realm", re->valuestring);
            cJSON_AddStringToObject(p, "random", ra->valuestring);
            char *ps = cJSON_PrintUnformatted(p);
            cJSON_Delete(p);
            memset(pw, 0, sizeof pw);
            cJSON *b = ps ? call_raw(c, "global.login", ps, 0, 5, err, cap) : NULL;
            if (ps) {
                memset(ps, 0, strlen(ps));
                free(ps);
            }
            if (!b) {
                if (unreach) *unreach = c->fd < 0;
            } else if (answer_ok(b)) {
                sid = cJSON_GetObjectItemCaseSensitive(b, "session");
                if (cJSON_IsNumber(sid)) c->session = (uint32_t)sid->valuedouble;
                else if (cJSON_IsString(sid)) c->session = (uint32_t)strtoul(sid->valuestring, NULL, 10);
                const cJSON *ka = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(b, "params"),
                                                                   "keepAliveInterval");
                c->keepalive_s = cJSON_IsNumber(ka) ? (int)ka->valuedouble : 60;
                rc = 0;
            } else {
                int au = 0, code = answer_code(b);
                snprintf(err, cap, "%s (%d)", dh_rpc_login_error(code, &au), code);
                if (auth) *auth = au;
            }
            cJSON_Delete(b);
        }
    } else if (ec == DH_RPC_LOCKED || ec == DH_RPC_UNINIT) {
        int au = 0;
        snprintf(err, cap, "%s (%d)", dh_rpc_login_error(ec, &au), ec);
        if (auth) *auth = au;
    } else {
        /* Not the challenge: no DHIP login here (an RPC without
         * global.login before it), try the next. */
        rc = -3;
    }
    cJSON_Delete(a);
    free(u);
    if (rc < 0) dahua_ctl_hangup(c);
    else c->last_sent = vg_mono_s();
    return rc;
}

int dahua_ctl_login(dahua_ctl_t *c, int *auth, int *unreach, char *err, size_t cap)
{
    if (auth) *auth = 0;
    if (unreach) *unreach = 0;
    if (c->fd >= 0) return 0;
    int linked = 0, known = c->transport == DH_TR_AUTO ? known_get(c) : -1;
    if (known == 0) {
        int a = 0, u = 0;
        if (login_dvrip(c, &linked, &a, &u, err, cap) == 0) return 0;
        /* Not there now: the same next time. Anything else: from the start. */
        if (linked) known_set(c, -1);
        if (auth) *auth = a;
        if (unreach) *unreach = u;
        if (a || u) return -1;
    }
    if (c->transport != DH_TR_DVRIP) {
        /* DHIP's own port, then the DVRIP port (newer firmware serves both
         * framings there); the one that answered last time first. */
        int ports[2] = { c->dhip_port, c->port }, np = c->dhip_port == c->port ? 1 : 2;
        if (np == 2 && known == c->port) {
            ports[0] = c->port;
            ports[1] = c->dhip_port;
        }
        for (int i = 0; i < np; ++i) {
            int r = login_dhip(c, ports[i], auth, unreach, err, cap);
            if (r == 0) {
                known_set(c, ports[i]);
                return 0;
            }
            if (r == -1) return -1;         /* refused: no other login on top of it */
        }
        if (c->transport == DH_TR_DHIP) {
            snprintf(err, cap, "no DHIP on ports %d and %d", c->dhip_port, c->port);
            if (unreach) *unreach = 1;
            return -1;
        }
    }
    int rc = login_dvrip(c, &linked, auth, unreach, err, cap);
    if (rc == 0 && c->transport == DH_TR_AUTO) known_set(c, 0);
    return rc;
}

int dahua_ctl_text(dahua_ctl_t *c, const char *body, char *reply, size_t rcap, int secs, char *err, size_t cap)
{
    if (rcap) reply[0] = 0;
    if (c->fd < 0) {
        snprintf(err, cap, "not connected");
        return -1;
    }
    uint32_t tid = ++c->tid + 1000;
    size_t need = strlen(body) + 40;
    char *t = malloc(need);
    if (!t) return -1;
    int n = snprintf(t, need, "TransactionID:%u\r\n%s", tid, body);
    uint8_t h[DH_HDR_LEN];
    dh_header(h, DH_CMD_TEXT, (size_t)n);
    free(c->got_text);
    c->got_text = NULL;
    c->want_tid = tid;
    int rc = dahua_ctl_send(c, h, t, (size_t)n);
    free(t);
    if (rc < 0) {
        snprintf(err, cap, "send failed");
        return -1;
    }
    rc = wait_for(c, text_done, secs, err, cap);
    c->want_tid = 0;
    char *got = c->got_text;
    c->got_text = NULL;
    if (rc < 0) {
        free(got);
        return -1;
    }
    char fault[48] = "", what[80] = "";
    dh_kv(got, strlen(got), "FaultCode", fault, sizeof fault);
    dh_kv(body, strlen(body), "ParameterName", what, sizeof what);
    if (rcap) snprintf(reply, rcap, "%s", got);
    free(got);
    if (strcmp(fault, "OK")) {
        const char *dot = strrchr(what, '.');
        snprintf(err, cap, "%s: %s", dot ? dot + 1 : what, fault[0] ? fault : "no result");
        return -1;
    }
    return 0;
}

int dahua_ctl_pump(dahua_ctl_t *c, int wait_ms, char *err, size_t cap)
{
    if (c->fd < 0) {
        snprintf(err, cap, "not connected");
        return -1;
    }
    /* Packets already read (net_rx_t) are not waited for. */
    if (wait_ms > 0 && net_rx_have(&c->rx) <= c->pending) {
        struct pollfd p = { .fd = c->fd, .events = POLLIN };
        if (poll(&p, 1, wait_ms) <= 0) return 0;
    }
    for (int i = 0; i < 64; ++i) {
        int r = rx(c, MSG_DONTWAIT, err, cap);
        if (r < 0) {
            dahua_ctl_hangup(c);
            return -1;
        }
        if (r == 0) break;
        handle(c);
    }
    return 0;
}

cJSON *dahua_ctl_get_config(dahua_ctl_t *c, const char *name, char *err, size_t cap)
{
    char p[96];
    snprintf(p, sizeof p, "{\"name\":\"%.60s\"}", name);
    cJSON *doc = dahua_ctl_rpc(c, "configManager.getConfig", p, 0, 5, NULL, err, cap);
    if (!doc) return NULL;
    cJSON *params = cJSON_GetObjectItemCaseSensitive(doc, "params");
    cJSON *table = cJSON_DetachItemFromObjectCaseSensitive(params, "table");
    cJSON_Delete(doc);
    if (!table) snprintf(err, cap, "getConfig %s: no table", name);
    return table;
}

int dahua_ctl_set_config(dahua_ctl_t *c, const char *name, const char *table, char *err, size_t cap)
{
    size_t need = strlen(table) + strlen(name) + 40;
    char *p = malloc(need);
    if (!p) return -1;
    snprintf(p, need, "{\"name\":\"%s\",\"table\":%s}", name, table);
    cJSON *doc = dahua_ctl_rpc(c, "configManager.setConfig", p, 0, 5, NULL, err, cap);
    free(p);
    cJSON_Delete(doc);
    return doc ? 0 : -1;
}

int dahua_ctl_set_time(dahua_ctl_t *c, time_t t, char *err, size_t cap)
{
    struct tm tm;
    char p[80];
    localtime_r(&t, &tm);
    snprintf(p, sizeof p, "{\"time\":\"%04d-%02d-%02d %02d:%02d:%02d\",\"tolerance\":5}", tm.tm_year + 1900,
             tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    cJSON *doc = dahua_ctl_rpc(c, "global.setCurrentTime", p, 0, 5, NULL, err, cap);
    cJSON_Delete(doc);
    return doc ? 0 : -1;
}

int dahua_title_parse(const cJSON *table, int ch, char *out, size_t cap)
{
    if (cap) out[0] = 0;
    const cJSON *it = cJSON_IsArray(table) ? cJSON_GetArrayItem(table, ch) : ch == 0 ? table : NULL;
    if (cJSON_IsObject(it)) it = cJSON_GetObjectItemCaseSensitive(it, "Name");
    if (!cJSON_IsString(it)) return -1;
    source_clean_name(it->valuestring, out, cap);
    return 0;
}
