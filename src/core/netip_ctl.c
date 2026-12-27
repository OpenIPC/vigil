/* SPDX-License-Identifier: GPL-3.0-or-later */
/* netip_ctl.c — a NETIP control connection (netip_ctl.h). */
#define _DEFAULT_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>

#include "cJSON.h"
#include "md5.h"
#include "net.h"
#include "netip_ctl.h"
#include "netip_proto.h"
#include "source.h"
#include "vg_wait.h"

#define CALL_SECS  4
#define ANSWER_MAX (256u << 10)
/* Of questions asked together: how long a camera that answered some may
 * take to the next, and one before the last answered still be late. */
#define ASK_QUIET_MS 1000
#define ASK_LATE_MS  100

static void wipe(void *p, size_t n)
{
    volatile unsigned char *q = p;
    while (n--) *q++ = 0;
}

int netip_ctl_init(netip_ctl_t *c, const cam_addr_t *a, const volatile int *quit, char *err, size_t cap)
{
    memset(c, 0, sizeof *c);
    c->fd = -1;
    c->quit = quit;
    if (!a->host[0] || strlen(a->host) >= sizeof c->host || strlen(a->user) >= sizeof c->user ||
        strlen(a->password) >= sizeof c->pass) {
        snprintf(err, cap, "no camera address NETIP can use");
        return -1;
    }
    snprintf(c->host, sizeof c->host, "%s", a->host);
    snprintf(c->user, sizeof c->user, "%s", a->user[0] ? a->user : "admin");
    snprintf(c->pass, sizeof c->pass, "%s", a->password);
    /* Another protocol (RTSP of an XM camera): the same host, NETIP's port. */
    int is_netip = cam_is(a, "netip");
    c->port = is_netip ? cam_port(a) : NETIP_CTL_PORT;
    c->channel = is_netip && a->channel > 0 ? a->channel : 0;
    return 0;
}

static int64_t mono_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void hangup(netip_ctl_t *c)
{
    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
    c->part_n = 0;
    c->skip = 0;
}

void netip_ctl_hangup(netip_ctl_t *c) { hangup(c); }

void netip_ctl_close(netip_ctl_t *c)
{
    hangup(c);
    wipe(c->pass, sizeof c->pass);
}

/* `buf`, whole messages, sent and freed. */
static int send_buf(netip_ctl_t *c, uint8_t *buf, size_t total)
{
    ssize_t w = send(c->fd, buf, total, MSG_NOSIGNAL);
    wipe(buf, total);
    free(buf);
    if (w != (ssize_t)total) {
        hangup(c);
        return -1;
    }
    c->last_sent = vg_mono_s();
    return 0;
}

/* A message put at `buf`; its length. */
static size_t msg_put(netip_ctl_t *c, uint8_t *buf, int msgid, const void *body, size_t len, int json)
{
    size_t bl = len + (json ? 2 : 0);
    netip_hdr_t h = { .version = 0, .session = c->session, .seq = c->seq++, .msgid = (uint16_t)msgid,
                      .len = (uint32_t)bl };
    netip_hdr_put(buf, &h);
    memcpy(buf + NETIP_HDR_LEN, body, len);
    if (json) {
        buf[NETIP_HDR_LEN + len] = '\n';
        buf[NETIP_HDR_LEN + len + 1] = 0;
    }
    return NETIP_HDR_LEN + bl;
}

int netip_ctl_send(netip_ctl_t *c, int msgid, const void *body, size_t len, int json)
{
    if (c->fd < 0) return -1;
    uint8_t *buf = malloc(NETIP_HDR_LEN + len + 2);
    if (!buf) return -1;
    return send_buf(c, buf, msg_put(c, buf, msgid, body, len, json));
}

static int send_msg(netip_ctl_t *c, int msgid, const char *json)
{
    return netip_ctl_send(c, msgid, json, strlen(json), 1);
}

void netip_ctl_keepalive(netip_ctl_t *c)
{
    if (c->fd < 0 || vg_mono_s() - c->last_sent < (c->alive > 0 ? c->alive : 20)) return;
    char req[96];
    int n = snprintf(req, sizeof req, "{\"Name\":\"KeepAlive\",\"SessionID\":\"0x%08X\"}", c->session);
    netip_ctl_send(c, NETIP_KEEPALIVE, req, (size_t)n, 1);
}

int netip_ctl_drain(netip_ctl_t *c, char *err, size_t cap)
{
    if (c->fd < 0) {
        snprintf(err, cap, "not connected");
        return -1;
    }
    uint8_t buf[4096];
    for (int i = 0; i < 128; ++i) {
        /* A header first, then exactly its body: what is dropped ends at
         * a message's end, whatever TCP delivered. */
        uint8_t *to = c->skip ? buf : c->part + c->part_n;
        size_t want = c->skip ? (c->skip < sizeof buf ? c->skip : sizeof buf) : NETIP_HDR_LEN - c->part_n;
        ssize_t r = recv(c->fd, to, want, MSG_DONTWAIT);
        if (r > 0) {
            if (c->skip) {
                c->skip -= (uint32_t)r;
            } else if ((c->part_n += (size_t)r) == NETIP_HDR_LEN) {
                netip_hdr_t h;
                if (netip_hdr_get(c->part, &h) < 0) {
                    snprintf(err, cap, "the camera sent what is not NETIP");
                    hangup(c);
                    return -1;
                }
                c->part_n = 0;
                c->skip = h.len;
            }
            continue;
        }
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
        snprintf(err, cap, "the camera closed the connection");
        hangup(c);
        return -1;
    }
    return 0;
}

static int recv_all(netip_ctl_t *c, uint8_t *b, size_t len, time_t deadline)
{
    size_t got = 0;
    while (got < len) {
        if ((c->quit && *c->quit) || vg_mono_s() >= deadline) return -2;
        ssize_t r = recv(c->fd, b + got, len - got, 0);
        if (r > 0) {
            got += (size_t)r;
            continue;
        }
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;
        return -1;
    }
    return 0;
}

/* The rest of the message a drain began to drop. 0, -1 or -2 as recv_all. */
static int finish_part(netip_ctl_t *c, time_t deadline)
{
    if (c->part_n) {
        int rc = recv_all(c, c->part + c->part_n, NETIP_HDR_LEN - c->part_n, deadline);
        netip_hdr_t h;
        if (rc == 0 && netip_hdr_get(c->part, &h) < 0) rc = -1;
        if (rc < 0) return rc;
        c->part_n = 0;
        c->skip = h.len;
    }
    uint8_t buf[4096];
    while (c->skip) {
        size_t n = c->skip < sizeof buf ? c->skip : sizeof buf;
        int rc = recv_all(c, buf, n, deadline);
        if (rc < 0) return rc;
        c->skip -= (uint32_t)n;
    }
    return 0;
}

/* The next answer to one of the messages `ids` (n of them), parsed, its
 * message's id in *id (0: none came whole). NULL with *rc 0 when it is not JSON, -1 the
 * connection is of no use, -2 no answer by `deadline`. */
static cJSON *recv_answer(netip_ctl_t *c, const int *ids, int n, time_t deadline, int *id, int *rc)
{
    char *acc = NULL;
    size_t alen = 0;
    int first = finish_part(c, deadline), part = 0;
    *id = 0;
    for (;;) {
        uint8_t hb[NETIP_HDR_LEN];
        netip_hdr_t h = { 0 };
        *rc = first;
        first = 0;
        if (*rc == 0) *rc = recv_all(c, hb, sizeof hb, deadline);
        if (*rc == 0 && netip_hdr_get(hb, &h) < 0) *rc = -1;
        if (*rc == 0 && !netip_len_fits(alen, h.len, ANSWER_MAX)) *rc = -1;
        char *b = *rc == 0 ? malloc(h.len + 1) : NULL;
        if (*rc == 0 && !b) *rc = -1;
        if (*rc == 0) *rc = recv_all(c, (uint8_t *)b, h.len, deadline);
        int ours = 0;                   /* a keepalive, an alarm: not the answer */
        for (int i = 0; i < n && !part; ++i) ours |= h.msgid == ids[i] + 1;
        if (part) ours = h.msgid == part;
        if (*rc == 0 && ours) {
            char *m = realloc(acc, alen + h.len + 1);
            if (m) {
                acc = m;
                memcpy(acc + alen, b, h.len);
            } else {
                *rc = -1;
            }
        }
        free(b);
        if (*rc < 0) {
            free(acc);
            return NULL;
        }
        if (!ours) continue;
        part = h.msgid;
        alen += h.len;
        /* Split answers say how many parts (total) and which this is. */
        if (h.total > 1 && h.cur + 1 < h.total) continue;
        acc[alen] = 0;
        if (h.session) c->session = h.session;
        /* The body ends "\n\0"; some firmwares put control bytes in strings. */
        for (size_t i = 0; i < alen; ++i)
            if ((unsigned char)acc[i] < 32 && acc[i] != '\t' && acc[i] != '\n' && acc[i] != '\r') acc[i] = i + 1 < alen ? ' ' : 0;
        *id = part - 1;
        cJSON *doc = cJSON_Parse(acc);
        free(acc);
        return doc;
    }
}

cJSON *netip_ctl_call(netip_ctl_t *c, int msgid, const char *json, char *err, size_t cap)
{
    if (c->fd < 0 || send_msg(c, msgid, json) < 0) {
        snprintf(err, cap, "cannot send to the camera");
        hangup(c);
        return NULL;
    }
    int secs = c->wait > 0 ? c->wait : CALL_SECS, id, rc;
    cJSON *doc = recv_answer(c, &msgid, 1, vg_mono_s() + secs, &id, &rc);
    if (rc < 0) {
        snprintf(err, cap, rc == -2 ? "no answer from the camera within %d s" : "the camera closed the connection", secs);
        hangup(c);
    } else if (!doc) {
        snprintf(err, cap, "the camera's answer is not JSON");
    }
    return doc;
}

int netip_ctl_ret(const cJSON *doc)
{
    const cJSON *r = cJSON_GetObjectItemCaseSensitive(doc, "Ret");
    return cJSON_IsNumber(r) ? r->valueint : -1;
}

int netip_ctl_login(netip_ctl_t *c, char *err, size_t cap)
{
    if (c->fd >= 0) return 0;
    c->session = c->seq = 0;
    c->fd = net_connect(c->host, c->port, 3000, c->quit, err, cap);
    if (c->fd < 0) return -1;
    char req[512];
    if (netip_login_body(c->user, c->pass, req, sizeof req) < 0) {
        snprintf(err, cap, "the user name is too long");
        hangup(c);
        return -1;
    }
    cJSON *r = netip_ctl_call(c, NETIP_LOGIN, req, err, cap);
    wipe(req, sizeof req);
    if (!r) return -1;
    int ret = netip_ctl_ret(r);
    const cJSON *a = cJSON_GetObjectItemCaseSensitive(r, "AliveInterval");
    c->alive = cJSON_IsNumber(a) && a->valueint > 0 ? a->valueint : 20;
    char *txt = cJSON_PrintUnformatted(r);
    c->channels = txt ? netip_login_channels(txt, strlen(txt)) : 0;
    free(txt);
    const cJSON *sid = cJSON_GetObjectItemCaseSensitive(r, "SessionID");
    uint32_t sv;
    if (cJSON_IsString(sid) && netip_session_parse(sid->valuestring, &sv) == 0) c->session = sv;
    cJSON_Delete(r);
    if (ret != 100 && ret != 515) {
        snprintf(err, cap, "login refused (Ret %d)%s", ret,
                 ret == 203 || ret == 205 || ret == 206 ? ": user or password" : "");
        hangup(c);
        return -1;
    }
    return 0;
}

static char *request(const netip_ctl_t *c, const char *name, const cJSON *value)
{
    char sid[16];
    snprintf(sid, sizeof sid, "0x%08X", (unsigned)c->session);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "Name", name);
    cJSON_AddStringToObject(o, "SessionID", sid);
    if (value) cJSON_AddItemToObject(o, name, cJSON_Duplicate(value, 1));
    char *s = o ? cJSON_PrintUnformatted(o) : NULL;
    cJSON_Delete(o);
    return s;
}

cJSON *netip_ctl_get(netip_ctl_t *c, int msgid, const char *name, int *ret, char *err, size_t cap)
{
    *ret = -1;
    if (netip_ctl_login(c, err, cap) < 0) return NULL;
    char *req = request(c, name, NULL);
    if (!req) {
        snprintf(err, cap, "out of memory");
        return NULL;
    }
    cJSON *r = netip_ctl_call(c, msgid, req, err, cap);
    free(req);
    if (!r) return NULL;
    *ret = netip_ctl_ret(r);
    cJSON *v = *ret == 100 ? cJSON_DetachItemFromObjectCaseSensitive(r, name) : NULL;
    if (*ret == 100 && !v) snprintf(err, cap, "%s: the answer holds no %s", name, name);
    else if (!v) snprintf(err, cap, "%s: Ret %d", name, *ret);
    cJSON_Delete(r);
    return v;
}

/* Something to read within `ms`: 1, 0 none, -1 told to quit. */
static int readable(netip_ctl_t *c, int64_t ms)
{
    if (c->part_n || c->skip) return 1;
    for (int64_t end = mono_ms() + ms;;) {
        int64_t left = end - mono_ms();
        if (c->quit && *c->quit) return -1;
        if (left <= 0) return 0;
        struct pollfd p = { .fd = c->fd, .events = POLLIN };
        if (poll(&p, 1, left > 200 ? 200 : (int)left) > 0) return 1;
    }
}

/* Whose answer `doc` (to message `id`) is: by the name it holds or says,
 * else, a refusal without one, the first still waited for. */
static int whose(const netip_ask_t *q, const int *out, int n, int id, const cJSON *doc)
{
    const cJSON *nm = cJSON_GetObjectItemCaseSensitive(doc, "Name");
    int first = -1, same = -1;
    for (int i = 0; i < n; ++i) {
        const netip_ask_t *k = &q[out[i]];
        if (k->id != id) continue;
        if (cJSON_GetObjectItemCaseSensitive(doc, k->name) || (cJSON_IsString(nm) && !strcmp(nm->valuestring, k->name))) {
            same = out[i];              /* asked twice: the one still waited for, else the last */
            if (k->got == NETIP_ASK_NOT) return same;
        }
        if (first < 0 && k->got == NETIP_ASK_NOT) first = out[i];
    }
    return same >= 0 ? same : netip_ctl_ret(doc) == 100 ? -1 : first;
}

/* The questions `out` sent as one, so that a camera that takes only the
 * first of what it reads loses the last too, and their answers read, till all
 * have come or no more seem to: 2 the last of them was answered, 1 some were,
 * 0 none, -1 the connection went. */
static int ask_round(netip_ctl_t *c, netip_ask_t *q, const int *out, int n)
{
    int ids[NETIP_ASK_MAX + 1], last = 0, some = 0;
    uint8_t *buf = NULL;
    size_t len = 0;
    for (int i = 0; i < n; ++i) {
        char *req = request(c, q[out[i]].name, NULL);
        size_t rl = req ? strlen(req) : 0;
        uint8_t *b = req ? realloc(buf, len + NETIP_HDR_LEN + rl + 2) : NULL;
        if (b) len += msg_put(c, b + len, q[out[i]].id, req, rl, 1);
        else free(buf);
        free(req);
        if (!b) return -1;
        buf = b;
        ids[i] = q[out[i]].id;
    }
    if (send_buf(c, buf, len) < 0) return -1;
    int secs = c->wait > 0 ? c->wait : CALL_SECS;
    for (;;) {
        int left = 0, id, rc;
        for (int i = 0; i < n; ++i) left += q[out[i]].got == NETIP_ASK_NOT;
        if (!left && last) return 2;
        rc = readable(c, last ? ASK_LATE_MS : some ? ASK_QUIET_MS : secs * 1000);
        if (rc < 0) return -1;
        if (rc == 0) return last ? 2 : some;
        cJSON *doc = recv_answer(c, ids, n, vg_mono_s() + secs, &id, &rc);
        if (rc < 0) return -1;
        int k = -1;
        if (doc) k = whose(q, out, n, id, doc);
        else
            for (int i = 0; i < n && k < 0; ++i)
                if (q[out[i]].id == id && q[out[i]].got == NETIP_ASK_NOT) k = out[i];
        some = 1;
        if (k >= 0 && k == out[n - 1]) last = 1;
        if (k >= 0 && q[k].got == NETIP_ASK_NOT) {
            q[k].got = NETIP_ASK_GOT;
            q[k].ret = doc ? netip_ctl_ret(doc) : -1;
            q[k].v = q[k].ret == 100 ? cJSON_DetachItemFromObjectCaseSensitive(doc, q[k].name) : NULL;
        }
        cJSON_Delete(doc);
    }
}

int netip_ctl_ask(netip_ctl_t *c, netip_ask_t *ask, int n, char *err, size_t cap)
{
    netip_ask_t q[NETIP_ASK_MAX + 1];
    int out[NETIP_ASK_MAX + 1], m = n < NETIP_ASK_MAX ? n : NETIP_ASK_MAX;
    for (int i = 0; i < n; ++i) ask[i] = (netip_ask_t){ .id = ask[i].id, .name = ask[i].name, .ret = -1 };
    if (netip_ctl_login(c, err, cap) < 0) return -1;
    if (m <= 0) return 0;
    for (int i = 0; i < m; ++i) {
        q[i] = ask[i];
        out[i] = i;
    }
    /* Last, one it does answer: with that one answered, what is missing
     * is not waited for. */
    if (c->known) q[m] = (netip_ask_t){ .id = c->known_id, .name = c->known, .got = NETIP_ASK_GOT };
    int rc = ask_round(c, q, out, c->known ? (out[m] = m) + 1 : m), left = 0;
    for (int i = 0; i < m; ++i) {
        if (q[i].got != NETIP_ASK_GOT) {
            out[left++] = i;
        } else if (q[i].ret == 100) {
            c->known_id = q[i].id;
            c->known = q[i].name;
        }
    }
    /* Asked once more, that one after them: when it is answered and these
     * are not, the camera never answers these. */
    if (left && rc > 0 && c->known) {
        q[m] = (netip_ask_t){ .id = c->known_id, .name = c->known, .got = NETIP_ASK_GOT };
        out[left] = m;
        rc = ask_round(c, q, out, left + 1);
        for (int i = 0; i < left && rc == 2; ++i)
            if (q[out[i]].got == NETIP_ASK_NOT) q[out[i]].got = NETIP_ASK_SILENT;
    }
    int lost = rc < 0;
    for (int i = 0; i < m; ++i) {
        ask[i] = q[i];
        lost |= q[i].got == NETIP_ASK_NOT;
    }
    if (lost) hangup(c);                /* what may still come would be taken for another's */
    return 0;
}

int netip_ctl_set(netip_ctl_t *c, const char *name, const cJSON *value, char *err, size_t cap)
{
    if (netip_ctl_login(c, err, cap) < 0) return -1;
    char *req = request(c, name, value);
    if (!req) {
        snprintf(err, cap, "out of memory");
        return -1;
    }
    cJSON *r = netip_ctl_call(c, NETIP_CONFIG_SET, req, err, cap);
    free(req);
    if (!r) return -1;
    int ret = netip_ctl_ret(r);
    cJSON_Delete(r);
    if (ret != 100 && ret != 603) snprintf(err, cap, "%s refused (Ret %d)", name, ret);
    return ret;
}
