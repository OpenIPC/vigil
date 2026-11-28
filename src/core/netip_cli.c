/* SPDX-License-Identifier: GPL-3.0-or-later */
/* netip_cli.c — a NETIP control connection (see netip_cli.h). */
#define _DEFAULT_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>

#include "md5.h"
#include "net.h"
#include "netip_cli.h"
#include "netip_proto.h"
#include "source.h"

#define CONNECT_MS 3000

static void wipe(void *p, size_t n)
{
    volatile unsigned char *q = p;
    while (n--) *q++ = 0;
}

int netip_cli_init(netip_cli_t *c, const char *url, const volatile int *quit, char *err, size_t cap)
{
    memset(c, 0, sizeof *c);
    c->fd = -1;
    c->quit = quit;
    const char *path = "";
    int is_netip = !strncmp(url, "netip://", 8);
    c->port = is_netip ? NETIP_CLI_PORT : 0;
    if (url_split(url, is_netip ? "netip" : "rtsp", c->user, sizeof c->user, c->pass, sizeof c->pass, c->host,
                  sizeof c->host, &c->port, &path) < 0) {
        snprintf(err, cap, "not a camera URL NETIP can use");
        netip_cli_free(c);
        return -1;
    }
    /* An RTSP camera's NETIP: the same host, NETIP's port. */
    if (!is_netip) c->port = NETIP_CLI_PORT;
    if (!c->user[0]) snprintf(c->user, sizeof c->user, "admin");
    char v[16];
    c->channel = is_netip && url_query(path, "ch", v, sizeof v) ? atoi(v) : 0;
    return 0;
}

void netip_cli_hangup(netip_cli_t *c)
{
    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
}

void netip_cli_free(netip_cli_t *c)
{
    netip_cli_hangup(c);
    const volatile int *quit = c->quit;
    wipe(c, sizeof *c);
    c->fd = -1;
    c->quit = quit;
}

int netip_cli_send(netip_cli_t *c, int msgid, const void *body, size_t len, int json)
{
    if (c->fd < 0) return -1;
    size_t bl = len + (json ? 2 : 0);
    if (bl > NETIP_BODY_MAX) return -1;
    uint8_t buf[NETIP_HDR_LEN + NETIP_BODY_MAX];
    netip_hdr_t h = { .version = 0, .session = c->session, .seq = c->seq++, .msgid = (uint16_t)msgid,
                      .len = (uint32_t)bl };
    netip_hdr_put(buf, &h);
    memcpy(buf + NETIP_HDR_LEN, body, len);
    if (json) {
        buf[NETIP_HDR_LEN + len] = '\n';
        buf[NETIP_HDR_LEN + len + 1] = 0;
    }
    size_t total = NETIP_HDR_LEN + bl;
    ssize_t w = send(c->fd, buf, total, MSG_NOSIGNAL);
    wipe(buf, total);
    if (w != (ssize_t)total) {
        netip_cli_hangup(c);
        return -1;
    }
    c->last_sent = time(NULL);
    return 0;
}

static int recv_all(netip_cli_t *c, uint8_t *b, size_t len, time_t deadline)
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

cJSON *netip_cli_call(netip_cli_t *c, int msgid, const char *json, int secs, char *err, size_t cap)
{
    if (c->fd < 0 || netip_cli_send(c, msgid, json, strlen(json), 1) < 0) {
        snprintf(err, cap, "cannot send to the camera");
        netip_cli_hangup(c);
        return NULL;
    }
    time_t deadline = time(NULL) + secs;
    for (;;) {
        uint8_t hb[NETIP_HDR_LEN];
        netip_hdr_t h;
        int rc = recv_all(c, hb, sizeof hb, deadline);
        if (rc == 0 && netip_hdr_get(hb, &h) < 0) rc = -1;
        if (rc == 0 && h.len > 64 * 1024) rc = -1;
        char *b = rc == 0 ? malloc(h.len + 1) : NULL;
        if (rc == 0 && !b) rc = -1;
        if (rc == 0) rc = recv_all(c, (uint8_t *)b, h.len, deadline);
        if (rc < 0) {
            free(b);
            snprintf(err, cap, rc == -2 ? "no answer from the camera within %d s" : "the camera closed the connection",
                     secs);
            netip_cli_hangup(c);
            return NULL;
        }
        b[h.len] = 0;
        if (h.msgid == msgid + 1) {
            if (h.session) c->session = h.session;
            cJSON *doc = cJSON_Parse(b);
            free(b);
            if (!doc) snprintf(err, cap, "the camera's answer is not JSON");
            return doc;
        }
        free(b);
    }
}

int netip_cli_ret(const cJSON *doc)
{
    const cJSON *r = cJSON_GetObjectItemCaseSensitive(doc, "Ret");
    return cJSON_IsNumber(r) ? r->valueint : -1;
}

int netip_cli_login(netip_cli_t *c, char *err, size_t cap)
{
    if (c->fd >= 0) return 0;
    c->session = c->seq = 0;
    c->fd = net_connect(c->host, c->port, CONNECT_MS, c->quit, err, cap);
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
        netip_cli_hangup(c);
        return -1;
    }
    cJSON *r = netip_cli_call(c, NETIP_LOGIN, req, 3, err, cap);
    wipe(req, sizeof req);
    if (!r) return -1;
    int ret = netip_cli_ret(r);
    const cJSON *a = cJSON_GetObjectItemCaseSensitive(r, "AliveInterval");
    const cJSON *sid = cJSON_GetObjectItemCaseSensitive(r, "SessionID");
    uint32_t sv;
    if (cJSON_IsString(sid) && netip_session_parse(sid->valuestring, &sv) == 0) c->session = sv;
    c->alive = cJSON_IsNumber(a) && a->valueint > 0 ? a->valueint : 20;
    cJSON_Delete(r);
    if (ret != 100 && ret != 515) {
        snprintf(err, cap, "login refused (Ret %d)%s", ret,
                 ret == 203 || ret == 205 || ret == 206 ? ": user/password" : "");
        netip_cli_hangup(c);
        return -1;
    }
    return 0;
}

void netip_cli_keepalive(netip_cli_t *c)
{
    if (c->fd < 0 || time(NULL) - c->last_sent < c->alive) return;
    char req[96];
    int n = snprintf(req, sizeof req, "{\"Name\":\"KeepAlive\",\"SessionID\":\"0x%08X\"}", c->session);
    netip_cli_send(c, NETIP_KEEPALIVE, req, (size_t)n, 1);
}

int netip_cli_drain(netip_cli_t *c, char *err, size_t cap)
{
    if (c->fd < 0) {
        snprintf(err, cap, "not connected");
        return -1;
    }
    uint8_t buf[4096];
    for (int i = 0; i < 64; ++i) {
        ssize_t r = recv(c->fd, buf, sizeof buf, MSG_DONTWAIT);
        if (r > 0) continue;
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
        snprintf(err, cap, "the camera closed the connection");
        netip_cli_hangup(c);
        return -1;
    }
    return 0;
}
