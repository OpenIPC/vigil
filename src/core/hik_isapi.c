/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hik_isapi.c — ISAPI over HTTP (see hik_isapi.h). */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>

#include "hik_isapi.h"
#include "hik_proto.h"
#include "net.h"
#include "sha1.h"
#include "vg_random.h"

#define CONNECT_MS 4000
#define HEAD_MAX   8192

static void wipe(void *p, size_t n)
{
    volatile unsigned char *v = p;
    while (n--) *v++ = 0;
}

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int hik_conn_init(hik_conn_t *c, const cam_addr_t *a, const volatile int *stop)
{
    memset(c, 0, sizeof *c);
    c->stop = stop;
    c->port = a->snapshot_port > 0 && a->snapshot_port < 65536 ? a->snapshot_port : HIK_HTTP_PORT;
    if (cam_addr_login(a, "admin", c->host, sizeof c->host, c->user, sizeof c->user, c->pass, sizeof c->pass) < 0)
        return -1;
    return 0;
}

void hik_conn_wipe(hik_conn_t *c) { wipe(c, sizeof *c); }

/* The header `name` (with its colon, after a newline) in head[0..n). */
static const char *header(const char *head, size_t n, const char *name)
{
    size_t nl = strlen(name);
    for (const char *p = head; p + nl < head + n; ++p)
        if (*p == '\n' && !strncasecmp(p + 1, name, nl)) {
            p += 1 + nl;
            while (*p == ' ') ++p;
            return p;
        }
    return NULL;
}

static void copy_line(const char *p, char *out, size_t cap)
{
    size_t n = p ? strcspn(p, "\r\n") : 0;
    if (n >= cap) n = cap - 1;
    if (n) memcpy(out, p, n);
    out[n] = 0;
}

/* The Authorization for `method` `path`: the Digest answer to the last
 * challenge, its nonce counted on; none before any. Never Basic: ISAPI is
 * plain HTTP, and a Basic challenge (which anyone on the path can forge)
 * would send the camera's password readable. */
static int authz(hik_conn_t *c, const char *method, const char *path, char *out, size_t cap)
{
    out[0] = 0;
    if (!c->www[0] || strncasecmp(c->www, "Digest", 6)) return 0;
    unsigned char r[8];
    char cnonce[17];
    vg_random(r, sizeof r, VG_RAND_WEAK);
    for (int i = 0; i < 8; ++i) snprintf(cnonce + 2 * i, 3, "%02x", r[i]);
    return snap_digest_nc(c->www, c->user, c->pass, method, path, cnonce, ++c->nc, out, cap);
}

typedef struct {
    int    fd;
    int    status;
    char   www[384];
    int    chunked;
    long long length;               /* -1: to the close */
    char   head[HEAD_MAX + 1];
    size_t head_len;                /* the header's bytes */
    size_t got;                     /* bytes read into head (header and body's start) */
} resp_t;

/* Connect, send, read the status and the header. 0, or -1 with `err`. */
static int start(hik_conn_t *c, const char *method, const char *path, const char *body, int keep, long long deadline,
                 resp_t *r, char *err, size_t cap)
{
    memset(r, 0, sizeof *r);
    r->length = -1;
    r->fd = net_connect(c->host, c->port, CONNECT_MS, c->stop, err, cap);
    if (r->fd < 0) return -1;
    char az[640];
    if (authz(c, method, path, az, sizeof az) < 0) az[0] = 0;
    size_t bl = body ? strlen(body) : 0;
    char req[1536];
    int n = snprintf(req, sizeof req,
                     "%s %s HTTP/1.1\r\nHost: %s:%d\r\nUser-Agent: vigil\r\nAccept: */*\r\nConnection: %s\r\n"
                     "%s%s%s%s",
                     method, path, c->host, c->port, keep ? "keep-alive" : "close", az[0] ? "Authorization: " : "",
                     az, az[0] ? "\r\n" : "",
                     body ? "Content-Type: application/xml; charset=\"UTF-8\"\r\n" : "");
    if (n > 0 && (size_t)n < sizeof req)
        n += snprintf(req + n, sizeof req - (size_t)n, "Content-Length: %zu\r\n\r\n", bl);
    wipe(az, sizeof az);
    int bad = n <= 0 || (size_t)n >= sizeof req || send(r->fd, req, (size_t)n, MSG_NOSIGNAL) != n ||
              (bl && send(r->fd, body, bl, MSG_NOSIGNAL) != (ssize_t)bl);
    wipe(req, sizeof req);
    if (bad) {
        snprintf(err, cap, "send failed");
        close(r->fd);
        return -1;
    }
    for (;;) {
        if ((c->stop && *c->stop) || now_ms() >= deadline) {
            snprintf(err, cap, "no answer in time");
            break;
        }
        ssize_t k = recv(r->fd, r->head + r->got, HEAD_MAX - r->got, 0);
        if (k < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;
        if (k <= 0) {
            snprintf(err, cap, r->got ? "the answer ended early" : "connection closed without an answer");
            break;
        }
        r->got += (size_t)k;
        r->head[r->got] = 0;
        const char *e = memmem(r->head, r->got, "\r\n\r\n", 4);
        if (!e) {
            if (r->got >= HEAD_MAX) {
                snprintf(err, cap, "an answer's header too long");
                break;
            }
            continue;
        }
        r->head_len = (size_t)(e + 4 - r->head);
        if (sscanf(r->head, "HTTP/%*d.%*d %d", &r->status) != 1) {
            snprintf(err, cap, "not an HTTP answer");
            break;
        }
        /* The Digest challenge before a Basic one. */
        for (const char *p = r->head; (p = header(p, r->head_len - (size_t)(p - r->head), "WWW-Authenticate:"));) {
            if (!strncasecmp(p, "Digest", 6) || !r->www[0]) copy_line(p, r->www, sizeof r->www);
            if (!strncasecmp(p, "Digest", 6)) break;
        }
        const char *te = header(r->head, r->head_len, "Transfer-Encoding:");
        r->chunked = te && !strncasecmp(te, "chunked", 7);
        const char *cl = header(r->head, r->head_len, "Content-Length:");
        if (cl && !r->chunked) r->length = atoll(cl);
        return 0;
    }
    close(r->fd);
    r->fd = -1;
    return -1;
}

/* Undo chunked transfer coding in place: 0, or -1. */
static int dechunk(unsigned char *b, size_t *len)
{
    size_t in = 0, o = 0, n = *len;
    for (;;) {
        if (in >= n) return -1;
        char *end;
        unsigned long sz = strtoul((const char *)b + in, &end, 16);
        if ((unsigned char *)end == b + in) return -1;
        unsigned char *nl = memchr(b + in, '\n', n - in);
        if (!nl) return -1;
        in = (size_t)(nl + 1 - b);
        if (!sz) break;
        if (sz > n - in) return -1;
        memmove(b + o, b + in, sz);
        o += sz;
        in += sz;
        if (in < n && b[in] == '\r') ++in;
        if (in < n && b[in] == '\n') ++in;
    }
    *len = o;
    return 0;
}

/* The rest of an answer's body into `out`. 0, or -1. */
static int body_read(hik_conn_t *c, resp_t *r, long long deadline, snap_jpeg_t *out, char *err, size_t cap)
{
    memset(out, 0, sizeof *out);
    if (snap_jpeg_put(out, r->head + r->head_len, r->got - r->head_len) < 0) return -1;
    unsigned char buf[8192];
    while (r->length < 0 || (long long)out->len < r->length) {
        if (r->chunked && out->len >= 5 && !memcmp(out->p + out->len - 5, "0\r\n\r\n", 5)) break;
        if ((c->stop && *c->stop) || now_ms() >= deadline) {
            snprintf(err, cap, "no answer in time");
            return -1;
        }
        ssize_t k = recv(r->fd, buf, sizeof buf, 0);
        if (k < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;
        if (k <= 0) break;
        if (snap_jpeg_put(out, buf, (size_t)k) < 0) {
            snprintf(err, cap, "the answer is too large");
            return -1;
        }
    }
    if (r->chunked && dechunk(out->p, &out->len) < 0) {
        snprintf(err, cap, "a broken chunked answer");
        return -1;
    }
    /* NUL past the end: the parsers take lengths, a caller may print it. */
    if (snap_jpeg_put(out, "", 1) < 0) return -1;
    --out->len;
    return 0;
}

/* What a refusal means: the body of a 401 says a lock; a ResponseStatus
 * says notSupport. */
static hik_rc_t refusal(int status, const snap_jpeg_t *b, char *err, size_t cap)
{
    const char *x = b && b->p ? (const char *)b->p : "";
    size_t xl = b ? b->len : 0;
    if (status == 401) {
        int locked, unlock_s, retries;
        if (hik_lock_parse(x, xl, &locked, &unlock_s, &retries) == 0 && locked) {
            if (unlock_s > 0) snprintf(err, cap, "the account is locked for %d s (too many wrong passwords)", unlock_s);
            else snprintf(err, cap, "the account is locked (too many wrong passwords)");
            return HIK_ELOCKED;
        }
        if (retries >= 0) snprintf(err, cap, "wrong user or password (%d tries left before it locks)", retries);
        else snprintf(err, cap, "wrong user or password");
        return HIK_EAUTH;
    }
    int code = 0;
    char sub[48];
    if (hik_status_parse(x, xl, &code, sub, sizeof sub) == 0 && (!strcasecmp(sub, "notSupport") || code == 4)) {
        snprintf(err, cap, "the device does not support it (%s)", sub[0] ? sub : "Invalid Operation");
        return HIK_ENOTSUP;
    }
    if (status == 404 || status == 501) {
        snprintf(err, cap, "the device does not support it (HTTP %d)", status);
        return HIK_ENOTSUP;
    }
    if (hik_status_parse(x, xl, &code, sub, sizeof sub) == 0)
        snprintf(err, cap, "refused: HTTP %d, %s", status, sub[0] ? sub : "error");
    else snprintf(err, cap, "refused: HTTP %d", status);
    return HIK_EFAIL;
}

hik_rc_t hik_request(hik_conn_t *c, const char *method, const char *path, const char *body, int timeout_ms,
                     snap_jpeg_t *out, int *status, char *err, size_t cap)
{
    memset(out, 0, sizeof *out);
    *status = 0;
    err[0] = 0;
    long long deadline = now_ms() + (timeout_ms > 0 ? timeout_ms : 5000);
    for (int attempt = 0; attempt < 2; ++attempt) {
        resp_t r;
        if (start(c, method, path, body, 0, deadline, &r, err, cap) < 0) return HIK_EFAIL;
        *status = r.status;
        snap_jpeg_t b;
        int ok = body_read(c, &r, deadline, &b, err, cap);
        close(r.fd);
        if (ok < 0) {
            snap_jpeg_free(&b);
            return HIK_EFAIL;
        }
        if (r.status / 100 == 2) {
            *out = b;
            return HIK_OK;
        }
        /* Only Basic offered: not over plain HTTP (authz). */
        if (r.status == 401 && r.www[0] && strncasecmp(r.www, "Digest", 6)) {
            snap_jpeg_free(&b);
            snprintf(err, cap, "the device offers only Basic authentication over plain HTTP: refused "
                               "(set its web authentication to Digest)");
            return HIK_EAUTH;
        }
        /* A new challenge (or the first): answer it once. */
        if (r.status == 401 && r.www[0] && (attempt == 0) && strcmp(r.www, c->www)) {
            snprintf(c->www, sizeof c->www, "%s", r.www);
            c->nc = 0;
            snap_jpeg_free(&b);
            continue;
        }
        hik_rc_t rc = refusal(r.status, &b, err, cap);
        snap_jpeg_free(&b);
        if (r.status == 401) c->www[0] = 0;
        return rc;
    }
    snprintf(err, cap, "wrong user or password");
    return HIK_EAUTH;
}

hik_rc_t hik_get_xml(hik_conn_t *c, const char *path, int timeout_ms, hx_doc_t *d, int *status, char *err, size_t cap)
{
    snap_jpeg_t a;
    hx_doc_free(d);
    hik_rc_t rc = hik_request(c, "GET", path, NULL, timeout_ms, &a, status, err, cap);
    if (rc == HIK_OK && (!a.p || hx_doc_set(d, (const char *)a.p, a.len) < 0)) {
        snprintf(err, cap, "an answer that is not XML");
        rc = HIK_EFAIL;
    }
    snap_jpeg_free(&a);
    return rc;
}

/* A ResponseStatus: 1 done, 7 done once it restarts, any other a refusal
 * whatever the HTTP status over it says. */
#define ST_OK      1
#define ST_RESTART 7
hik_rc_t hik_put_xml(hik_conn_t *c, const char *path, const char *xml, int timeout_ms, int *restart, char *err, size_t cap)
{
    snap_jpeg_t a;
    int status, code = ST_OK;
    char sub[48] = "";
    if (restart) *restart = 0;
    hik_rc_t rc = hik_request(c, "PUT", path, xml, timeout_ms, &a, &status, err, cap);
    if (rc == HIK_OK && a.p && hik_status_parse((const char *)a.p, a.len, &code, sub, sizeof sub) == 0 && code != ST_OK &&
        code != ST_RESTART) {
        snprintf(err, cap, "refused: %s", sub[0] ? sub : "error");
        rc = HIK_EFAIL;
    }
    snap_jpeg_free(&a);
    if (rc == HIK_EFAIL && strcasestr(err, "rebootRequired")) {
        rc = HIK_OK;
        code = ST_RESTART;
    }
    if (rc == HIK_OK && restart) *restart = code == ST_RESTART;
    return rc;
}

int hik_is_recorder(hik_conn_t *c)
{
    hx_doc_t d = { NULL, 0 };
    char t[32] = "", err[96];
    int status;
    if (hik_get_xml(c, "/ISAPI/System/deviceInfo", 5000, &d, &status, err, sizeof err) == HIK_OK)
        hx_text(hx_root(&d), "deviceType", t, sizeof t);
    hx_doc_free(&d);
    return strcasestr(t, "NVR") || strcasestr(t, "DVR") || strcasestr(t, "HVR");
}

/* ---- the alert stream ------------------------------------------------------------------- */

/* An incremental chunked decoder: fed the raw body, it hands on the data. */
typedef struct {
    int      in_size;               /* reading a size line */
    unsigned long left;             /* data bytes left in this chunk */
    char     line[24];
    size_t   ll;
    int      crlf;                  /* bytes of the CRLF after a chunk to skip */
    int      done;
} chunker_t;

static size_t chunk_feed(chunker_t *k, const unsigned char *in, size_t n, unsigned char *out)
{
    size_t o = 0;
    for (size_t i = 0; i < n && !k->done;) {
        if (k->crlf) {
            --k->crlf;
            ++i;
            continue;
        }
        if (k->in_size) {
            char ch = (char)in[i++];
            if (ch == '\n') {
                k->line[k->ll] = 0;
                k->left = strtoul(k->line, NULL, 16);
                k->ll = 0;
                k->in_size = 0;
                if (!k->left) k->done = 1;
            } else if (ch != '\r' && k->ll + 1 < sizeof k->line) {
                k->line[k->ll++] = ch;
            }
            continue;
        }
        size_t take = n - i < k->left ? n - i : k->left;
        memcpy(out + o, in + i, take);
        o += take;
        i += take;
        k->left -= take;
        if (!k->left) {
            k->in_size = 1;
            k->crlf = 2;
        }
    }
    return o;
}

#define ALERT_BUF (64u << 10)

hik_rc_t hik_alert_stream(hik_conn_t *c, int idle_ms, int (*on_alert)(void *, const char *, size_t), void *user,
                          char *err, size_t cap)
{
    static const char path[] = "/ISAPI/Event/notification/alertStream";
    err[0] = 0;
    resp_t r;
    for (int attempt = 0;; ++attempt) {
        if (start(c, "GET", path, NULL, 1, now_ms() + 8000, &r, err, cap) < 0) return HIK_EFAIL;
        if (r.status / 100 == 2) break;
        snap_jpeg_t b;
        int ok = body_read(c, &r, now_ms() + 3000, &b, err, cap);
        close(r.fd);
        if (r.status == 401 && r.www[0] && strncasecmp(r.www, "Digest", 6)) {
            snap_jpeg_free(&b);
            snprintf(err, cap, "the device offers only Basic authentication over plain HTTP: refused "
                               "(set its web authentication to Digest)");
            return HIK_EAUTH;
        }
        if (r.status == 401 && r.www[0] && attempt == 0 && strcmp(r.www, c->www)) {
            snap_jpeg_free(&b);
            snprintf(c->www, sizeof c->www, "%s", r.www);
            c->nc = 0;
            continue;
        }
        hik_rc_t rc = refusal(r.status, ok == 0 ? &b : NULL, err, cap);
        snap_jpeg_free(&b);
        if (r.status == 401) c->www[0] = 0;
        return rc;
    }
    char *buf = malloc(ALERT_BUF);
    unsigned char raw[8192];
    if (!buf) {
        close(r.fd);
        snprintf(err, cap, "out of memory");
        return HIK_EFAIL;
    }
    chunker_t ck = { .in_size = 1 };
    size_t len = 0, pos = 0;
    hik_rc_t rc = HIK_OK;
    long long last = now_ms();
    /* What came with the header first, then the rest. */
    const unsigned char *in = (const unsigned char *)r.head + r.head_len;
    size_t n = r.got - r.head_len;
    for (;;) {
        if (n) {
            last = now_ms();
            if (len + n > ALERT_BUF) {
                /* No alert this long: drop what is kept. */
                len = pos = 0;
            }
            len += r.chunked ? chunk_feed(&ck, in, n, (unsigned char *)buf + len)
                             : (memcpy(buf + len, in, n < ALERT_BUF - len ? n : ALERT_BUF - len),
                                n < ALERT_BUF - len ? n : ALERT_BUF - len);
            size_t s, e;
            int stop_now = 0;
            while (hik_alert_next(buf, len, &pos, &s, &e) == 1)
                if (on_alert(user, buf + s, e - s)) {
                    stop_now = 1;
                    break;
                }
            if (stop_now || ck.done) break;
            /* Keep from where the next one may begin. */
            if (pos) {
                memmove(buf, buf + pos, len - pos);
                len -= pos;
                pos = 0;
            }
        }
        if (c->stop && *c->stop) break;
        if (idle_ms > 0 && now_ms() - last > idle_ms) {
            snprintf(err, cap, "the device sent nothing for %d s", idle_ms / 1000);
            rc = HIK_EFAIL;
            break;
        }
        ssize_t k = recv(r.fd, raw, sizeof raw, 0);
        if (k < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            n = 0;
            continue;
        }
        if (k <= 0) break;
        in = raw;
        n = (size_t)k;
    }
    free(buf);
    close(r.fd);
    return rc;
}
