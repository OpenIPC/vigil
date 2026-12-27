/* SPDX-License-Identifier: GPL-3.0-or-later */
/* cam_addr.c — a camera's address as fields (see cam_addr.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cam_addr.h"

static const struct {
    const char *name;
    int port;
} k_protos[] = {
    { "rtsp", 554 },
    { "netip", 34567 },
    { "dahua", 37777 },
    { "hikvision", 554 },
    { "rtmp", 1935 },
    { "rtmps", 443 },
    { "hls", 80 },
    { "hlss", 443 },
    { "capture", 0 },
};

int cam_protocol_known(const char *protocol)
{
    for (size_t i = 0; i < sizeof k_protos / sizeof k_protos[0]; ++i)
        if (protocol && !strcmp(protocol, k_protos[i].name)) return 1;
    return 0;
}

int cam_default_port(const char *protocol)
{
    for (size_t i = 0; i < sizeof k_protos / sizeof k_protos[0]; ++i)
        if (protocol && !strcmp(protocol, k_protos[i].name)) return k_protos[i].port;
    return 0;
}

int cam_port(const cam_addr_t *a)
{
    return a->port > 0 && a->port < 65536 ? a->port : cam_default_port(a->protocol);
}

int cam_is(const cam_addr_t *a, const char *protocol) { return !strcmp(a->protocol, protocol); }

static int is_hls(const cam_addr_t *a) { return cam_is(a, "hls") || cam_is(a, "hlss"); }

int cam_addr_set(const cam_addr_t *a)
{
    if (cam_is(a, "capture")) return a->channel >= 0;
    return cam_protocol_known(a->protocol) && a->host[0];
}

int cam_stream_sub(const cam_addr_t *a)
{
    char c = a->stream[0];
    return c == 's' || c == 'S' || c == 'e' || c == 'E';
}

int cam_addr_sub(const cam_addr_t *a, cam_addr_t *sub)
{
    if (!cam_addr_set(a)) return -1;
    if (cam_is(a, "rtsp") || cam_is(a, "rtmp") || cam_is(a, "rtmps")) {
        if (!a->sub_path[0]) return -1;
        *sub = *a;
        snprintf(sub->path, sizeof sub->path, "%s", a->sub_path);
        sub->sub_path[0] = 0;
        return 0;
    }
    /* A local input's sub-stream is the platform's second encoder
     * (hal_cap_sub_start). */
    /* HLS: the same playlist, its small size (source_hls.c finds out
     * whether it has one). */
    if (!cam_is(a, "netip") && !cam_is(a, "dahua") && !cam_is(a, "hikvision") && !cam_is(a, "capture") && !is_hls(a))
        return -1;
    if (cam_stream_sub(a)) return -1;
    *sub = *a;
    snprintf(sub->stream, sizeof sub->stream, "sub");
    return 0;
}

int cam_addr_same_stream(const cam_addr_t *a, const cam_addr_t *b)
{
    return !strcmp(a->protocol, b->protocol) && !strcmp(a->host, b->host) && cam_port(a) == cam_port(b) &&
           !strcmp(a->user, b->user) && !strcmp(a->password, b->password) && a->channel == b->channel &&
           cam_stream_sub(a) == cam_stream_sub(b) && !strcmp(a->path, b->path) &&
           !strcmp(a->transport[0] ? a->transport : "auto", b->transport[0] ? b->transport : "auto");
}

int cam_addr_same(const cam_addr_t *a, const cam_addr_t *b)
{
    return cam_addr_same_stream(a, b) && !strcmp(a->sub_path, b->sub_path) &&
           !strcmp(a->snapshot_path, b->snapshot_path) && a->snapshot_port == b->snapshot_port &&
           !strcmp(a->onvif_path, b->onvif_path) && a->onvif_port == b->onvif_port;
}

/* An IPv6 literal goes in brackets. */
static const char *bracket(const char *host, char *buf, size_t cap)
{
    if (!strchr(host, ':') || host[0] == '[') return host;
    snprintf(buf, cap, "[%s]", host);
    return buf;
}

void cam_addr_str(const cam_addr_t *a, char *out, size_t cap)
{
    if (!cap) return;
    out[0] = 0;
    char hb[136];
    const char *h = bracket(a->host, hb, sizeof hb);
    if (cam_is(a, "capture")) {
        snprintf(out, cap, "capture:%d", a->channel);
    } else if (cam_is(a, "rtsp") || cam_is(a, "rtmp") || cam_is(a, "rtmps")) {
        snprintf(out, cap, "%s://%s:%d%s%s", a->protocol, h, cam_port(a), a->path[0] == '/' ? "" : "/", a->path);
    } else if (is_hls(a)) {
        /* its path or query may be a login: not shown */
        snprintf(out, cap, "%s://%s:%d/...", a->protocol, h, cam_port(a));
    } else if (cam_is(a, "netip") || cam_is(a, "dahua") || cam_is(a, "hikvision")) {
        int tr = cam_is(a, "dahua") && a->transport[0] && strcmp(a->transport, "auto");
        snprintf(out, cap, "%s://%s:%d/?ch=%d&stream=%s%s%s", a->protocol, h, cam_port(a), a->channel,
                 cam_stream_sub(a) ? (cam_is(a, "netip") ? "extra" : "sub") : "main", tr ? "&transport=" : "",
                 tr ? a->transport : "");
    }
}

static void http_url(const cam_addr_t *a, int port, const char *path, char *out, size_t cap)
{
    char hb[136];
    const char *h = bracket(a->host, hb, sizeof hb);
    if (port && port != 80) snprintf(out, cap, "http://%s:%d%s%s", h, port, path[0] == '/' ? "" : "/", path);
    else snprintf(out, cap, "http://%s%s%s", h, path[0] == '/' ? "" : "/", path);
}

int cam_by_onvif(const cam_addr_t *a)
{
    static const char *const own[] = { "", "capture", "netip", "dahua", "hikvision" };
    for (size_t i = 0; i < sizeof own / sizeof *own; ++i)
        if (cam_is(a, own[i])) return 0;
    return cam_is(a, "rtsp") || a->onvif_path[0] || a->onvif_port;
}

void cam_addr_onvif_url(const cam_addr_t *a, char *out, size_t cap)
{
    if (!cap) return;
    out[0] = 0;
    if (!a->host[0] || (!a->onvif_path[0] && !a->onvif_port)) return;
    http_url(a, a->onvif_port, a->onvif_path[0] ? a->onvif_path : "/onvif/device_service", out, cap);
}

void cam_addr_snapshot_url(const cam_addr_t *a, char *out, size_t cap)
{
    if (!cap) return;
    out[0] = 0;
    if (!a->host[0] || !a->snapshot_path[0]) return;
    http_url(a, a->snapshot_port, a->snapshot_path, out, cap);
}

static int put(char *dst, size_t cap, const char *src, size_t n)
{
    if (n >= cap) return -1;
    memcpy(dst, src, n);
    dst[n] = 0;
    return 0;
}

/* scheme://[user[:pass]@]host[:port][path]: the parts, the credentials up
 * to the last '@' before the path (vigil refused '@' in a password, but a
 * hand-made URL may have one, and redaction took the last one too).
 * `rest` gets the path and query. */
static int split(const char *p, char *user, size_t ul, char *pass, size_t pl, char *host, size_t hl, int *port,
                 const char **rest, const char **why)
{
    user[0] = pass[0] = host[0] = 0;
    *port = 0;
    size_t auth = strcspn(p, "/?#");
    const char *at = NULL;
    for (const char *q = p; q < p + auth; ++q)
        if (*q == '@') at = q;
    if (at) {
        const char *c = memchr(p, ':', (size_t)(at - p));
        if (put(user, ul, p, (size_t)((c ? c : at) - p)) < 0) return *why = "the user is too long", -1;
        if (c && put(pass, pl, c + 1, (size_t)(at - c - 1)) < 0) return *why = "the password is too long", -1;
        p = at + 1;
    }
    const char *end = p + strcspn(p, "/?#");
    const char *h = p, *he;
    if (*p == '[') {
        const char *rb = memchr(p, ']', (size_t)(end - p));
        if (!rb) return *why = "no host", -1;
        h = p + 1;
        he = rb;
        p = rb + 1;
    } else {
        he = memchr(p, ':', (size_t)(end - p));
        if (!he) he = end;
        p = he;
    }
    if (he == h || put(host, hl, h, (size_t)(he - h)) < 0) return *why = "no host", -1;
    if (*p == ':' && p + 1 < end) {
        char *e;
        long v = strtol(p + 1, &e, 10);
        if (e != end || v <= 0 || v > 65535) return *why = "not a port", -1;
        *port = (int)v;
    } else if (p != end && !(*p == ':' && p + 1 == end)) {
        return *why = "not a port", -1;
    }
    *rest = end;
    return 0;
}

static int query(const char *rest, const char *key, char *out, size_t cap)
{
    const char *q = strchr(rest, '?');
    size_t kl = strlen(key);
    for (q = q ? q + 1 : NULL; q && *q;) {
        size_t n = strcspn(q, "&#");
        if (n > kl && !strncmp(q, key, kl) && q[kl] == '=') {
            size_t vl = n - kl - 1;
            if (vl >= cap) vl = cap - 1;
            memcpy(out, q + kl + 1, vl);
            out[vl] = 0;
            return 1;
        }
        q += n;
        if (*q != '&') break;
        ++q;
    }
    return 0;
}

int cam_addr_from_url(const char *url, cam_addr_t *a, char *why, size_t cap)
{
    const char *w = NULL;
    if (cap) why[0] = 0;
    if (!url) url = "";
    char user[CAM_USER_MAX], pass[CAM_PASS_MAX], host[128];
    int port = 0;
    const char *rest = "";
    if (!strncmp(url, "capture:", 8)) {
        char *e;
        long in = strtol(url + 8, &e, 10);
        if (e == url + 8 || *e || in < 0 || in > 255) {
            w = "capture:N, N an input";
            goto bad;
        }
        snprintf(a->protocol, sizeof a->protocol, "capture");
        a->host[0] = a->user[0] = a->password[0] = a->path[0] = a->stream[0] = 0;
        a->port = 0;
        a->channel = (int)in;
        return 0;
    }
    const char *sep = strstr(url, "://");
    char scheme[12];
    if (!sep || (size_t)(sep - url) >= sizeof scheme) {
        w = "not a camera URL (rtsp://, rtmp://, rtmps://, hls://, hlss://, netip://, dahua://, hikvision://, capture:N)";
        goto bad;
    }
    memcpy(scheme, url, (size_t)(sep - url));
    scheme[sep - url] = 0;
    if (!cam_protocol_known(scheme) || !strcmp(scheme, "capture")) {
        w = "not a camera URL (rtsp://, rtmp://, rtmps://, hls://, hlss://, netip://, dahua://, hikvision://, capture:N)";
        goto bad;
    }
    if (split(sep + 3, user, sizeof user, pass, sizeof pass, host, sizeof host, &port, &rest, &w) < 0) goto bad;
    char path[256] = "", stream[8] = "main", transport[8] = "auto";
    int ch = 0;
    if (!strcmp(scheme, "rtsp") || !strcmp(scheme, "rtmp") || !strcmp(scheme, "rtmps") || !strcmp(scheme, "hls") ||
        !strcmp(scheme, "hlss")) {
        const char *r = *rest ? rest : "/";
        if (put(path, sizeof path, r, strcspn(r, "#")) < 0) {
            w = "the path is too long";
            goto bad;
        }
        if (path[0] != '/') {
            size_t n = strlen(path);
            if (n + 1 >= sizeof path) {
                w = "the path is too long";
                goto bad;
            }
            memmove(path + 1, path, n + 1);
            path[0] = '/';
        }
    } else {
        char v[16];
        if (query(rest, "ch", v, sizeof v)) {
            char *e;
            long c = strtol(v, &e, 10);
            if (e == v || *e || c < 0 || c > 255) {
                w = "ch= is not a channel";
                goto bad;
            }
            ch = (int)c;
        }
        if (query(rest, "stream", v, sizeof v) && (v[0] == 's' || v[0] == 'S' || v[0] == 'e' || v[0] == 'E'))
            snprintf(stream, sizeof stream, "sub");
        if (!strcmp(scheme, "dahua") && query(rest, "transport", v, sizeof v)) {
            if (strcmp(v, "auto") && strcmp(v, "dvrip") && strcmp(v, "dhip")) {
                w = "transport= is auto, dvrip or dhip";
                goto bad;
            }
            snprintf(transport, sizeof transport, "%.7s", v);
        }
    }
    snprintf(a->protocol, sizeof a->protocol, "%s", scheme);
    snprintf(a->host, sizeof a->host, "%s", host);
    a->port = port;
    snprintf(a->user, sizeof a->user, "%s", user);
    snprintf(a->password, sizeof a->password, "%s", pass);
    a->channel = ch;
    snprintf(a->stream, sizeof a->stream, "%s", stream);
    snprintf(a->path, sizeof a->path, "%s", path);
    snprintf(a->transport, sizeof a->transport, "%s", transport);
    memset(pass, 0, sizeof pass);
    return 0;
bad:
    memset(pass, 0, sizeof pass);
    if (cap) snprintf(why, cap, "%s", w ? w : "not a camera URL");
    return -1;
}

int cam_http_split(const char *url, char *user, size_t ul, char *pass, size_t pl, char *host, size_t hl,
                   int *port, char *path, size_t pathcap)
{
    const char *p, *rest, *why;
    if (!strncmp(url, "http://", 7)) p = url + 7;
    else return -1;
    if (split(p, user, ul, pass, pl, host, hl, port, &rest, &why) < 0) return -1;
    const char *r = *rest ? rest : "/";
    size_t n = strcspn(r, "#");
    if (*r != '/') {
        if (n + 1 >= pathcap) return -1;
        path[0] = '/';
        memcpy(path + 1, r, n);
        path[n + 1] = 0;
        return 0;
    }
    return put(path, pathcap, r, n);
}

void cam_addr_wipe(cam_addr_t *a)
{
    volatile char *p = a->password;
    for (size_t i = 0; i < sizeof a->password; ++i) p[i] = 0;
}

int cam_addr_login(const cam_addr_t *a, const char *dflt_user, char *host, size_t hl, char *user, size_t ul,
                   char *pass, size_t pl)
{
    const char *u = a->user[0] || !dflt_user ? a->user : dflt_user;
    if (!a->host[0] || cam_is(a, "capture") || strlen(a->host) >= hl || strlen(u) >= ul ||
        strlen(a->password) >= pl)
        return -1;
    snprintf(host, hl, "%s", a->host);
    snprintf(user, ul, "%s", u);
    snprintf(pass, pl, "%s", a->password);
    return 0;
}
