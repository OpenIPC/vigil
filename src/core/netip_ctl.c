/* SPDX-License-Identifier: GPL-3.0-or-later */
/* netip_ctl.c — a NETIP control connection (netip_ctl.h). */
#define _DEFAULT_SOURCE
#include <errno.h>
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

#define CALL_SECS  4
#define ANSWER_MAX (256u << 10)

static void wipe(void *p, size_t n)
{
    volatile unsigned char *q = p;
    while (n--) *q++ = 0;
}

int netip_ctl_init(netip_ctl_t *c, const char *url, const volatile int *quit, char *err, size_t cap)
{
    memset(c, 0, sizeof *c);
    c->fd = -1;
    c->quit = quit;
    const char *sep = strstr(url, "://"), *path = "";
    char scheme[16];
    if (!sep || (size_t)(sep - url) >= sizeof scheme) {
        snprintf(err, cap, "not a camera URL");
        return -1;
    }
    memcpy(scheme, url, (size_t)(sep - url));
    scheme[sep - url] = 0;
    int is_netip = !strcmp(scheme, "netip");
    c->port = is_netip ? NETIP_CTL_PORT : 0;
    if (url_split(url, scheme, c->user, sizeof c->user, c->pass, sizeof c->pass, c->host, sizeof c->host, &c->port,
                  &path) < 0 || !c->host[0]) {
        snprintf(err, cap, "not a camera URL NETIP can use");
        return -1;
    }
    /* Another scheme (RTSP of an XM camera): the same host, NETIP's port. */
    if (!is_netip) c->port = NETIP_CTL_PORT;
    if (!c->user[0]) snprintf(c->user, sizeof c->user, "admin");
    char v[16];
    c->channel = is_netip && url_query(path, "ch", v, sizeof v) ? atoi(v) : 0;
    if (c->channel < 0) c->channel = 0;
    return 0;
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

int netip_ctl_send(netip_ctl_t *c, int msgid, const void *body, size_t len, int json)
{
    if (c->fd < 0) return -1;
    size_t bl = len + (json ? 2 : 0), total = NETIP_HDR_LEN + bl;
    uint8_t *buf = malloc(total);
    if (!buf) return -1;
    netip_hdr_t h = { .version = 0, .session = c->session, .seq = c->seq++, .msgid = (uint16_t)msgid,
                      .len = (uint32_t)bl };
    netip_hdr_put(buf, &h);
    memcpy(buf + NETIP_HDR_LEN, body, len);
    if (json) {
        buf[NETIP_HDR_LEN + len] = '\n';
        buf[NETIP_HDR_LEN + len + 1] = 0;
    }
    ssize_t w = send(c->fd, buf, total, MSG_NOSIGNAL);
    wipe(buf, total);
    free(buf);
    if (w != (ssize_t)total) {
        hangup(c);
        return -1;
    }
    c->last_sent = time(NULL);
    return 0;
}

static int send_msg(netip_ctl_t *c, int msgid, const char *json)
{
    return netip_ctl_send(c, msgid, json, strlen(json), 1);
}

void netip_ctl_keepalive(netip_ctl_t *c)
{
    if (c->fd < 0 || time(NULL) - c->last_sent < (c->alive > 0 ? c->alive : 20)) return;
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
        if ((c->quit && *c->quit) || time(NULL) >= deadline) return -2;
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

cJSON *netip_ctl_call(netip_ctl_t *c, int msgid, const char *json, char *err, size_t cap)
{
    if (c->fd < 0 || send_msg(c, msgid, json) < 0) {
        snprintf(err, cap, "cannot send to the camera");
        hangup(c);
        return NULL;
    }
    time_t deadline = time(NULL) + CALL_SECS;
    char *acc = NULL;
    size_t alen = 0;
    int first = finish_part(c, deadline);
    for (;;) {
        uint8_t hb[NETIP_HDR_LEN];
        netip_hdr_t h = { 0 };
        int rc = first;
        first = 0;
        if (rc == 0) rc = recv_all(c, hb, sizeof hb, deadline);
        if (rc == 0 && netip_hdr_get(hb, &h) < 0) rc = -1;
        if (rc == 0 && !netip_len_fits(alen, h.len, ANSWER_MAX)) rc = -1;
        char *b = rc == 0 ? malloc(h.len + 1) : NULL;
        if (rc == 0 && !b) rc = -1;
        if (rc == 0) rc = recv_all(c, (uint8_t *)b, h.len, deadline);
        if (rc == 0 && h.msgid == msgid + 1) {
            char *n = realloc(acc, alen + h.len + 1);
            if (n) {
                acc = n;
                memcpy(acc + alen, b, h.len);
            } else {
                rc = -1;
            }
        }
        free(b);
        if (rc < 0) {
            free(acc);
            snprintf(err, cap, rc == -2 ? "no answer from the camera within %d s" : "the camera closed the connection",
                     CALL_SECS);
            hangup(c);
            return NULL;
        }
        if (h.msgid != msgid + 1) continue;     /* a keepalive, an alarm: not the answer */
        alen += h.len;
        /* Split answers say how many parts (total) and which this is. */
        if (h.total > 1 && h.cur + 1 < h.total) continue;
        acc[alen] = 0;
        if (h.session) c->session = h.session;
        /* The body ends "\n\0"; some firmwares put control bytes in strings. */
        for (size_t i = 0; i < alen; ++i)
            if ((unsigned char)acc[i] < 32 && acc[i] != '\t' && acc[i] != '\n' && acc[i] != '\r') acc[i] = i + 1 < alen ? ' ' : 0;
        cJSON *doc = cJSON_Parse(acc);
        free(acc);
        if (!doc) snprintf(err, cap, "the camera's answer is not JSON");
        return doc;
    }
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
    char hash[9], req[256];
    md5_sofia(c->pass, hash);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "EncryptType", "MD5");
    cJSON_AddStringToObject(o, "LoginType", "DVRIP-Web");
    cJSON_AddStringToObject(o, "PassWord", hash);
    cJSON_AddStringToObject(o, "UserName", c->user);
    int ok = o && cJSON_PrintPreallocated(o, req, sizeof req, 0);
    cJSON_Delete(o);
    wipe(hash, sizeof hash);
    if (!ok) {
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
