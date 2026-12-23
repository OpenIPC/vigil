/* SPDX-License-Identifier: GPL-3.0-or-later */
/* source_hls.c — a stream played over HTTP Live Streaming: hls (http://),
 * hlss (https://). Experimental.
 *
 * The address is the playlist's (.m3u8), kept as the camera's host, port
 * and `path`. A master playlist's sizes are the camera's streams: the main
 * one the largest up to 1920x1080, the sub-stream the largest up to
 * 640x480. Where there is one size only the sub-stream does not exist
 * (source_t.absent) and tiles of every size show the main one. An address
 * that answers with a transport stream itself, without an end, plays too.
 *
 * Segments come in bursts, a few seconds at once: a thread of the
 * connection's own fetches them into a queue, a few seconds deep, and
 * poll() hands each picture out when its time has come, as a camera would
 * send it. A full queue holds the fetching back, and with it the server.
 * When the queue runs dry the pictures wait until it holds a little again.
 *
 * Timestamps start again where the playlist says so (a discontinuity) or
 * where they jump by themselves; they are joined on to what went before,
 * so that recordings go on. Addresses are not logged: their path or query
 * may be somebody's login.
 */
#define _GNU_SOURCE        /* strcasestr */
#include <mbedtls/aes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "audio_fmt.h"
#include "hls.h"
#include "log.h"
#include "source.h"
#include "vg_conn.h"
#include "vg_thread.h"

#define MAIN_W        1920
#define MAIN_H        1080
#define TEXT_MAX      (1u << 20)        /* a playlist */
#define CONNECT_MS    8000
#define SILENT_MS     10000             /* a server that says nothing for this long */
#define OPEN_MS       25000             /* from the address to the first pictures */
#define CUSHION_US    3000000           /* queued before the pictures start */
#define DRY_US        1500000           /* ... and start again, after running dry */
#define QUEUE_US      10000000          /* at most, queued */
#define QUEUE_MAIN    (3u << 20)        /* bytes; one picture over it at most */
#define QUEUE_SUB     (1u << 20)
#define ONE_SIZE_MS   600000            /* the playlist's one size remembered */

static int64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

/* ---- HTTP ---------------------------------------------------------------- */

typedef struct {
    vg_conn_t *c;
    char       host[128];
    int        port, tls;
    uint8_t    buf[4096];
    size_t     at, n;
    /* the answer's body: bytes left (-1: until the server closes), chunked
     * with `left` that of the chunk */
    int64_t    left;
    int        chunked, body, keep;
    int        status;
    char       url[HLS_URL_MAX];        /* where it was found, redirects followed */
    char       type[48];
    const volatile int *quit;
} http_t;

static void http_close(http_t *h)
{
    vg_conn_close(h->c);
    h->c = NULL;
    h->at = h->n = 0;
    h->body = 0;
}

/* More of what the server sends: 1, 0 it closed, -1 `err`. */
static int http_fill(http_t *h, char *err, size_t cap)
{
    if (h->at < h->n) return 1;
    int64_t t0 = now_us();
    while (!*h->quit) {
        char why[128] = "";
        if (vg_conn_readable(h->c, 200)) {
            ssize_t k = vg_conn_read(h->c, h->buf, sizeof h->buf, why, sizeof why);
            if (k > 0) {
                h->at = 0;
                h->n = (size_t)k;
                return 1;
            }
            if (k < 0) {
                snprintf(err, cap, "%s", why);
                return strstr(why, "closed") ? 0 : -1;
            }
        }
        if (now_us() - t0 > (int64_t)SILENT_MS * 1000) {
            snprintf(err, cap, "the server says nothing");
            return -1;
        }
    }
    snprintf(err, cap, "stopped");
    return -1;
}

/* A line of the answer's head without its end, cut to fit: 0, or -1. */
static int http_line(http_t *h, char *out, size_t cap, char *err, size_t errcap)
{
    size_t l = 0, all = 0;
    for (;;) {
        if (http_fill(h, err, errcap) <= 0) return -1;
        char c = (char)h->buf[h->at++];
        if (c == '\n') break;
        if (++all > 16384) {
            snprintf(err, errcap, "not an HTTP answer");
            return -1;
        }
        if (l + 1 < cap) out[l++] = c;
    }
    if (l && out[l - 1] == '\r') --l;
    out[l] = 0;
    return 0;
}

static const char *header(const char *line, const char *name)
{
    size_t n = strlen(name);
    if (strncasecmp(line, name, n) || line[n] != ':') return NULL;
    line += n + 1;
    return line + strspn(line, " \t");
}

/* One request on h's connection (kept where it is the same server's), its
 * answer's head read. 0; 1 the kept connection was closed meanwhile; -1. */
static int http_ask(http_t *h, const hls_url_t *u, uint64_t off, uint64_t len, char *loc, size_t loccap, char *err,
                    size_t cap)
{
    int kept = h->c && h->keep && !h->body && h->tls == u->tls && h->port == u->port && !strcasecmp(h->host, u->host);
    if (!kept) {
        http_close(h);
        h->c = vg_conn_open(u->host, u->port, u->tls, QOS_CAMERA, CONNECT_MS, h->quit, err, cap);
        if (!h->c) return -1;
        snprintf(h->host, sizeof h->host, "%s", u->host);
        h->port = u->port;
        h->tls = u->tls;
    }
    char req[HLS_URL_MAX + 512], range[80] = "", port[8] = "", line[HLS_URL_MAX + 64];
    if (len) snprintf(range, sizeof range, "Range: bytes=%llu-%llu\r\n", (unsigned long long)off,
                      (unsigned long long)(off + len - 1));
    if (u->port != (u->tls ? 443 : 80)) snprintf(port, sizeof port, ":%d", u->port);
    int n = snprintf(req, sizeof req,
                     "GET %s%.*s HTTP/1.1\r\nHost: %s%s\r\nUser-Agent: vigil\r\nAccept: */*\r\n%sConnection: keep-alive\r\n\r\n",
                     u->path[0] == '/' ? "" : "/", (int)strcspn(u->path, "#"), u->path, u->host, port, range);
    if (n < 0 || (size_t)n >= sizeof req) {
        snprintf(err, cap, "an address too long");
        return -1;
    }
    if (vg_conn_write(h->c, req, (size_t)n, CONNECT_MS, h->quit, err, cap) < 0) return kept ? 1 : -1;
    if (http_fill(h, err, cap) <= 0) return kept && !*h->quit ? 1 : -1;
    if (http_line(h, line, sizeof line, err, cap) < 0) return -1;
    int minor = 0;
    if (sscanf(line, "HTTP/1.%d %d", &minor, &h->status) != 2) {
        snprintf(err, cap, "not an HTTP answer");
        return -1;
    }
    h->left = -1;
    h->chunked = 0;
    h->keep = minor > 0;
    h->type[0] = loc[0] = 0;
    for (;;) {
        const char *v;
        if (http_line(h, line, sizeof line, err, cap) < 0) return -1;
        if (!line[0]) break;
        if ((v = header(line, "Content-Length"))) h->left = (int64_t)strtoull(v, NULL, 10);
        else if ((v = header(line, "Transfer-Encoding"))) h->chunked = strcasestr(v, "chunked") != NULL;
        else if ((v = header(line, "Connection"))) h->keep = strcasestr(v, "close") ? 0 : h->keep;
        else if ((v = header(line, "Location"))) snprintf(loc, loccap, "%s", v);
        else if ((v = header(line, "Content-Type"))) snprintf(h->type, sizeof h->type, "%.*s", (int)strcspn(v, "; "), v);
    }
    h->body = 1;
    if (h->chunked) h->left = 0;
    else if (h->left < 0) h->keep = 0;
    return 0;
}

/* The body's next bytes: how many, 0 its end, -1 `err`. */
static ssize_t http_read(http_t *h, const uint8_t **p, char *err, size_t cap)
{
    if (!h->body) return 0;
    if (h->chunked && !h->left) {
        char line[64];
        for (;;) {                              /* the end of the chunk before is an empty line */
            if (http_line(h, line, sizeof line, err, cap) < 0) return -1;
            if (line[0]) break;
        }
        char *e;
        h->left = (int64_t)(strtoull(line, &e, 16) & 0x7fffffff);
        if (e == line) {
            snprintf(err, cap, "a broken chunk");
            return -1;
        }
        if (!h->left) {
            do {
                if (http_line(h, line, sizeof line, err, cap) < 0) return -1;
            } while (line[0]);
            h->body = 0;
            return 0;
        }
    }
    if (!h->left) {
        h->body = 0;
        return 0;
    }
    int rc = http_fill(h, err, cap);
    if (rc < 0) return -1;
    if (!rc) {
        h->body = 0;
        if (h->left < 0) return 0;
        snprintf(err, cap, "cut short by the server");
        return -1;
    }
    size_t k = h->n - h->at;
    if (h->left >= 0 && (int64_t)k > h->left) k = (size_t)h->left;
    *p = h->buf + h->at;
    h->at += k;
    if (h->left > 0) h->left -= (int64_t)k;
    if (!h->left && !h->chunked) h->body = 0;
    return (ssize_t)k;
}

/* GET url, redirects followed: 0 with the body to read, or -1 (`err`). */
static int http_get(http_t *h, const char *url, uint64_t off, uint64_t len, char *err, size_t cap)
{
    char loc[HLS_URL_MAX], next[HLS_URL_MAX];
    snprintf(h->url, sizeof h->url, "%s", url);
    for (int hop = 0; hop < 6; ++hop) {
        hls_url_t u;
        if (hls_url_parse(h->url, &u) < 0) {
            snprintf(err, cap, "an address that does not read");
            return -1;
        }
        int rc = http_ask(h, &u, off, len, loc, sizeof loc, err, cap);
        if (rc == 1) {
            http_close(h);
            rc = http_ask(h, &u, off, len, loc, sizeof loc, err, cap);
        }
        if (rc) {
            http_close(h);
            return -1;
        }
        if (h->status == 200 || h->status == 206) return 0;
        if (h->status < 301 || h->status > 308 || h->status == 304 || !loc[0]) {
            snprintf(err, cap, h->status == 401 || h->status == 403 ? "the server refuses it (HTTP %d)"
                               : h->status == 404 || h->status == 410 ? "not there (HTTP %d)" : "HTTP %d", h->status);
            http_close(h);
            return -1;
        }
        if (hls_url_join(h->url, loc, strlen(loc), next, sizeof next) < 0) break;
        snprintf(h->url, sizeof h->url, "%s", next);
        http_close(h);
    }
    http_close(h);
    snprintf(err, cap, "a redirection that leads nowhere");
    return -1;
}

/* ---- the source ---------------------------------------------------------- */

typedef struct unit {
    struct unit *next;
    int64_t  t;                         /* when to hand it out, µs on the joined clock */
    int64_t  pts;                       /* µs */
    size_t   len;
    int      audio, discont;
    vg_codec_t codec;
    uint8_t  asc[2];
    uint8_t  data[];
} unit_t;

enum { FETCH_RUN = 0, FETCH_END, FETCH_FAIL };

typedef struct {
    pthread_t       th;
    int             up;
    pthread_mutex_t mu;                 /* the queue and what is below it */
    pthread_cond_t  cv;
    unit_t         *head, *tail;
    size_t          bytes;
    int             state;              /* FETCH_* */
    src_fail_t      fail;
    char            err[160];
    volatile int    quit;
    /* the session thread's */
    int             playing, dry;
    int64_t         base_t, base_wall, slow_at;
    int             video_out;
    /* the fetching thread's */
    source_t       *s;
    http_t          list, seg;          /* the playlist's connection, the segments' */
    hls_ts_t       *ts;
    int             joined, rebase, discont;
    int64_t         off, last;          /* 90 kHz: added to the stream's stamps; the last one given */
    char            key_url[HLS_URL_MAX];
    uint8_t         key[16];
    int             key_ok;
    char            told[96];
    int             one_size;           /* kept over connections */
    int64_t         one_size_at;
} hls_src_t;

static void fail(hls_src_t *r, src_fail_t kind, const char *what)
{
    pthread_mutex_lock(&r->mu);
    if (r->state == FETCH_RUN) {
        r->state = FETCH_FAIL;
        r->fail = kind;
        snprintf(r->err, sizeof r->err, "%s", what);
    }
    pthread_cond_broadcast(&r->cv);
    pthread_mutex_unlock(&r->mu);
}

/* How far apart the queue's first and last are; mu held. */
static int64_t queued_us(const hls_src_t *r) { return r->head ? r->tail->t - r->head->t : 0; }

/* A picture or a sound's frame from the demuxer: stamped on the joined
 * clock, into the queue at its time; waits while the queue is full. */
static void on_unit(void *user, const hls_unit_t *u)
{
    hls_src_t *r = user;
    if (u->audio && !r->s->audio) return;
    int64_t dts = (int64_t)u->dts, cts = (int64_t)((u->pts - u->dts) & 0x1ffffffffull);
    if (cts > 90000 * 10) cts = 0;
    int64_t jump = dts + r->off - r->last;
    if (!r->joined || r->rebase || jump > 90000 * 10 || jump < -90000 * 10) {
        /* a new stretch: a frame after the last one given */
        if (r->joined) r->discont = 1;
        r->off = (r->joined ? r->last + 3600 : 90000) - dts;
        r->joined = 1;
        r->rebase = 0;
    }
    dts += r->off;
    if (dts > r->last) r->last = dts;
    unit_t *x = malloc(sizeof *x + u->len);
    if (!x) return;
    memset(x, 0, sizeof *x);
    x->t = dts * 100 / 9;
    x->pts = (dts + cts) * 100 / 9;
    x->len = u->len;
    x->audio = u->audio;
    x->codec = u->codec;
    if (u->audio) memcpy(x->asc, u->asc, 2);
    else x->discont = r->discont, r->discont = 0;
    memcpy(x->data, u->data, u->len);

    size_t max = r->s->sub ? QUEUE_SUB : QUEUE_MAIN;
    pthread_mutex_lock(&r->mu);
    while (!r->quit && r->head && (r->bytes > max || queued_us(r) > QUEUE_US)) pthread_cond_wait(&r->cv, &r->mu);
    if (r->quit) {
        pthread_mutex_unlock(&r->mu);
        free(x);
        return;
    }
    if (!r->head || r->tail->t <= x->t) {
        if (r->tail) r->tail->next = x;
        else r->head = x;
        r->tail = x;
    } else {
        unit_t **at = &r->head;
        while (*at && (*at)->t <= x->t) at = &(*at)->next;
        x->next = *at;
        *at = x;
    }
    r->bytes += sizeof *x + x->len;
    pthread_cond_broadcast(&r->cv);
    pthread_mutex_unlock(&r->mu);
}

/* Waits `ms`, less when told to quit. */
static void rest(hls_src_t *r, int64_t ms)
{
    int64_t end = now_us() + ms * 1000;
    while (!r->quit && now_us() < end) {
        struct timespec ts = { 0, 50 * 1000000 };
        nanosleep(&ts, NULL);
    }
}

/* A playlist as text (malloc'd), its address in r->list.url; NULL: `err`.
 * *raw: it is a transport stream, its body to be read from r->list, the
 * first bytes of it in the text (*n of them). */
static char *load(hls_src_t *r, const char *url, int *raw, size_t *n, char *err, size_t cap)
{
    http_t *h = &r->list;
    *n = 0;
    *raw = 0;
    if (http_get(h, url, 0, 0, err, cap) < 0) return NULL;
    size_t room = 8192;
    char *t = malloc(room);
    const uint8_t *p;
    ssize_t k = 0;
    while (t && (k = http_read(h, &p, err, cap)) > 0) {
        if (*n + (size_t)k + 1 > room) {
            while (room < *n + (size_t)k + 1) room *= 2;
            char *b = room > TEXT_MAX ? NULL : realloc(t, room);
            if (!b) {
                snprintf(err, cap, "a playlist too long");
                http_close(h);
                free(t);
                return NULL;
            }
            t = b;
        }
        memcpy(t + *n, p, (size_t)k);
        *n += (size_t)k;
        if ((uint8_t)t[0] == 0x47) {
            *raw = 1;
            return t;
        }
    }
    if (!t || k < 0) {
        if (!t) snprintf(err, cap, "out of memory");
        http_close(h);
        free(t);
        return NULL;
    }
    t[*n] = 0;
    return t;
}

/* The segment's key into r->key, fetched once while it stays the same. */
static int key_get(hls_src_t *r, const char *base, const hls_seg_t *g, char *err, size_t cap)
{
    char url[HLS_URL_MAX];
    if (hls_url_join(base, g->key_uri, g->key_uri_len, url, sizeof url) < 0) {
        snprintf(err, cap, "the key's address does not read");
        return -1;
    }
    if (r->key_ok && !strcmp(url, r->key_url)) return 0;
    r->key_ok = 0;
    if (http_get(&r->seg, url, 0, 0, err, cap) < 0) return -1;
    size_t n = 0;
    const uint8_t *p;
    ssize_t k = 0;
    while ((k = http_read(&r->seg, &p, err, cap)) > 0) {
        for (ssize_t i = 0; i < k; ++i, ++n)
            if (n < 16) r->key[n] = p[i];
        if (n > 16) break;
    }
    if (k < 0 || n != 16) {
        if (k >= 0) snprintf(err, cap, "the key is not one of 16 bytes");
        http_close(&r->seg);
        return -1;
    }
    snprintf(r->key_url, sizeof r->key_url, "%s", url);
    r->key_ok = 1;
    return 0;
}

/* AES-128-CBC, whole blocks. Over the block cipher: the firmware's mbedTLS
 * may be built without its CBC. */
static void cbc_decrypt(mbedtls_aes_context *ctx, uint8_t iv[16], const uint8_t *in, uint8_t *out, size_t n)
{
    for (; n >= 16; n -= 16, in += 16, out += 16) {
        mbedtls_aes_crypt_ecb(ctx, MBEDTLS_AES_DECRYPT, in, out);
        for (int i = 0; i < 16; ++i) out[i] ^= iv[i];
        memcpy(iv, in, 16);
    }
}

/* One segment through the demuxer: 0, or -1 (`err`), what broke off dropped. */
static int segment(hls_src_t *r, const char *base, const hls_seg_t *g, char *err, size_t cap)
{
    char url[HLS_URL_MAX];
    if (hls_url_join(base, g->uri, g->uri_len, url, sizeof url) < 0) {
        snprintf(err, cap, "a segment's address does not read");
        return -1;
    }
    int aes = g->key == HLS_KEY_AES128;
    if (aes && key_get(r, base, g, err, cap) < 0) return -1;
    if (http_get(&r->seg, url, g->off, g->len, err, cap) < 0) return -1;
    if (g->len && r->seg.status != 206 && (g->off || r->seg.left != (int64_t)g->len)) {
        snprintf(err, cap, "the server sends whole files, not the parts its playlist names");
        http_close(&r->seg);
        return -1;
    }
    mbedtls_aes_context ctx;
    uint8_t iv[16], part[16], clear[4096 + 16];
    size_t have = 0;
    if (aes) {
        mbedtls_aes_init(&ctx);
        mbedtls_aes_setkey_dec(&ctx, r->key, 128);
        memcpy(iv, g->iv, 16);
    }
    const uint8_t *p;
    ssize_t k = 0;
    while (!r->quit && (k = http_read(&r->seg, &p, err, cap)) > 0) {
        size_t n = (size_t)k;
        if (!aes) {
            hls_ts_feed(r->ts, p, n);
            continue;
        }
        while (n) {
            size_t take = 16 - have < n ? 16 - have : n;
            if (have || n < 16) {
                memcpy(part + have, p, take);
                have += take;
                if (have == 16) {
                    cbc_decrypt(&ctx, iv, part, clear, 16);
                    hls_ts_feed(r->ts, clear, 16);
                    have = 0;
                }
            } else {
                take = n & ~(size_t)15;
                cbc_decrypt(&ctx, iv, p, clear, take);
                hls_ts_feed(r->ts, clear, take);
            }
            p += take;
            n -= take;
        }
    }
    if (aes) mbedtls_aes_free(&ctx);
    hls_ts_end(r->ts, r->quit || k < 0);
    return r->quit ? 0 : k < 0 ? -1 : 0;
}

/* Whether the demuxer has found what vigil plays; else why not, once
 * there is enough to say it. */
static int playable(hls_src_t *r)
{
    char t[96];
    if (!hls_ts_synced(r->ts)) {
        fail(r, SRC_FAIL_CODEC, "its segments are not a transport stream");
        return 0;
    }
    if (hls_ts_codec(r->ts) != VG_CODEC_NONE) return 1;
    snprintf(t, sizeof t, hls_ts_untaken(r->ts) ? "its video is %s, not H.264 or H.265" : "no video in it",
             hls_ts_untaken(r->ts));
    fail(r, SRC_FAIL_CODEC, t);
    return 0;
}

/* The media playlist at `url`, from its text (freed here) on. */
static void play(hls_src_t *r, char *text, const char *first_url)
{
    char base[HLS_URL_MAX], url[HLS_URL_MAX], err[160] = "";
    snprintf(base, sizeof base, "%s", r->list.url);
    snprintf(url, sizeof url, "%s", first_url);
    uint64_t seq = 0;
    int bad = 0, started = 0;
    int64_t loaded = now_us(), moved = loaded;
    while (!r->quit) {
        hls_media_t m;
        hls_media_info(text, &m);
        if (m.fmp4) {
            fail(r, SRC_FAIL_CODEC, "MP4 segments, which vigil does not read");
            break;
        }
        if (!started) {
            /* live: three segments before its end, as a player does */
            seq = m.ended || m.next - m.first < 3 ? m.first : m.next - 3;
            started = 1;
        } else if (m.next < seq && !m.ended) {
            seq = m.next - m.first < 3 ? m.first : m.next - 3;          /* it counts from the beginning again */
            r->rebase = 1;
        }
        hls_seg_t g;
        while (!r->quit && hls_media_find(text, seq, &g) == 0) {
            if (g.key == HLS_KEY_OTHER) {
                fail(r, SRC_FAIL_OTHER, "it is encrypted in a way vigil does not read (DRM)");
                goto out;
            }
            if (g.discont || (g.seq != seq && r->joined)) r->rebase = 1;
            seq = g.seq + 1;
            moved = now_us();
            if (segment(r, base, &g, err, sizeof err) < 0) {
                r->rebase = 1;
                if (r->quit) break;
                vg_log("hls %s: a segment: %s", r->s->host, err);
                if (++bad >= 3) {
                    fail(r, SRC_FAIL_UNREACHABLE, err);
                    goto out;
                }
            } else {
                bad = 0;
                if (!playable(r)) goto out;
            }
            if (!m.ended && now_us() - loaded > (int64_t)m.target_ms * 1000) break;      /* it has grown meanwhile */
        }
        if (r->quit) break;
        if (m.ended && hls_media_find(text, seq, &g) < 0) {
            pthread_mutex_lock(&r->mu);
            r->state = FETCH_END;
            pthread_cond_broadcast(&r->cv);
            pthread_mutex_unlock(&r->mu);
            break;
        }
        if (now_us() - moved > (int64_t)m.target_ms * 5000) {
            fail(r, SRC_FAIL_OTHER, "the playlist does not go on");
            break;
        }
        /* half a target duration after the last look, no sooner */
        int64_t next = (int64_t)m.target_ms / 2 - (now_us() - loaded) / 1000;
        if (next > 0) rest(r, next);
        if (r->quit) break;
        int raw;
        size_t n;
        char *t = load(r, url, &raw, &n, err, sizeof err);
        loaded = now_us();
        if (!t || raw || hls_kind(t) != HLS_MEDIA) {
            if (t) snprintf(err, sizeof err, "the playlist turned into something else");
            free(t);
            if (raw) http_close(&r->list);
            if (++bad >= 3) {
                fail(r, SRC_FAIL_UNREACHABLE, err);
                break;
            }
            continue;                           /* what is left of the one before */
        }
        free(text);
        text = t;
        snprintf(base, sizeof base, "%s", r->list.url);
    }
out:
    free(text);
}

/* An address that is the stream itself: read until it ends. */
static void play_raw(hls_src_t *r, char *text, size_t n)
{
    char err[160] = "";
    hls_ts_feed(r->ts, (const uint8_t *)text, n);
    free(text);
    const uint8_t *p;
    ssize_t k = 0;
    size_t all = 0;
    while (!r->quit && (k = http_read(&r->list, &p, err, sizeof err)) > 0) {
        hls_ts_feed(r->ts, p, (size_t)k);
        if (all < (2u << 20) && (all += (size_t)k) >= (2u << 20) && !playable(r)) return;
    }
    if (r->quit) return;
    fail(r, SRC_FAIL_UNREACHABLE, k < 0 ? err : "the server ended the stream");
}

static void fetch_url(hls_src_t *r)
{
    const cam_addr_t *a = &r->s->addr;
    char url[HLS_URL_MAX], err[160] = "";
    snprintf(url, sizeof url, "%s://%s:%d%s%s", cam_is(a, "hlss") ? "https" : "http", a->host, cam_port(a),
             a->path[0] == '/' ? "" : "/", a->path);
    int raw, sizes = 1;
    size_t n;
    char *t = load(r, url, &raw, &n, err, sizeof err);
    if (t && !raw && hls_kind(t) == HLS_MASTER) {
        hls_variant_t v;
        char next[HLS_URL_MAX];
        if (hls_pick(t, r->s->sub, MAIN_W, MAIN_H, &v) < 0) {
            free(t);
            fail(r, SRC_FAIL_CODEC, "no H.264 or H.265 in its playlist");
            return;
        }
        sizes = v.sizes;
        int bad = hls_url_join(r->list.url, v.uri, v.uri_len, next, sizeof next) < 0;
        if (!r->s->sub || sizes > 1)
            vg_log("hls %s: %ux%u, %u kbit/s, of %s", r->s->host, v.w, v.h, v.kbps,
                   sizes > 1 ? "several sizes" : "one size");
        free(t);
        t = NULL;
        if (bad) snprintf(err, sizeof err, "a playlist's address that does not read");
        else if (!r->s->sub || sizes > 1) {
            snprintf(url, sizeof url, "%s", next);
            t = load(r, url, &raw, &n, err, sizeof err);
        }
    }
    if (r->s->sub && sizes < 2 && !err[0]) {
        free(t);
        r->one_size = 1;
        fail(r, SRC_FAIL_OTHER, "one size only: the main stream is shown");
        return;
    }
    if (!t) {
        fail(r, SRC_FAIL_UNREACHABLE, err);
        return;
    }
    if (raw) {
        play_raw(r, t, n);
        return;
    }
    hls_kind_t k = hls_kind(t);
    if (k == HLS_MEDIA) {
        play(r, t, url);
        return;
    }
    free(t);
    fail(r, SRC_FAIL_OTHER, k == HLS_LIST ? "a list of channels, not a stream: take one address out of it"
                          : !strcasecmp(r->list.type, "text/html") ? "a web page, not a stream (.m3u8)"
                                                                   : "not an HLS stream (.m3u8)");
}

static void *fetch(void *arg)
{
    hls_src_t *r = arg;
    vg_thread_name("cam%d-hls%s", r->s->index + 1, r->s->sub ? "-sub" : "");
    fetch_url(r);
    http_close(&r->list);
    http_close(&r->seg);
    fail(r, SRC_FAIL_OTHER, "the stream ended");      /* nothing, when it said why itself */
    return NULL;
}

static int hls_src_create(source_t *s)
{
    if (!s->addr.path[0]) return -1;
    hls_src_t *r = calloc(1, sizeof *r);
    if (!r) return -1;
    r->s = s;
    pthread_mutex_init(&r->mu, NULL);
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&r->cv, &ca);
    pthread_condattr_destroy(&ca);
    r->list.quit = r->seg.quit = &r->quit;
    snprintf(s->host, sizeof s->host, "%s", s->addr.host);
    s->priv = r;
    return 0;
}

static void hls_src_close(source_t *s)
{
    hls_src_t *r = s->priv;
    if (!r) return;
    if (r->up) {
        pthread_mutex_lock(&r->mu);
        r->quit = 1;
        pthread_cond_broadcast(&r->cv);
        pthread_mutex_unlock(&r->mu);
        pthread_join(r->th, NULL);
        r->up = 0;
    }
    while (r->head) {
        unit_t *n = r->head->next;
        free(r->head);
        r->head = n;
    }
    r->tail = NULL;
    r->bytes = 0;
    hls_ts_free(r->ts);
    r->ts = NULL;
    memset(&s->audio_info, 0, sizeof s->audio_info);
}

/* mu held: until told, `ms` at most. */
static void wait_ms(hls_src_t *r, int64_t ms)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    int64_t ns = ts.tv_nsec + ms * 1000000;
    ts.tv_sec += ns / 1000000000;
    ts.tv_nsec = ns % 1000000000;
    pthread_cond_timedwait(&r->cv, &r->mu, &ts);
}

static int refused(source_t *s, hls_src_t *r)
{
    snprintf(s->err, sizeof s->err, "%s", r->state == FETCH_END ? "the stream ended" : r->err);
    s->fail = r->state == FETCH_END ? SRC_FAIL_OTHER : r->fail;
    return -1;
}

static int hls_src_open(source_t *s)
{
    hls_src_t *r = s->priv;
    hls_src_close(s);
    s->absent = 0;
    if (s->sub && r->one_size) {
        if (now_us() - r->one_size_at < (int64_t)ONE_SIZE_MS * 1000) {
            s->absent = 1;
            return refused(s, r);
        }
        r->one_size = 0;
    }
    s->codec = VG_CODEC_NONE;
    s->key_how = NULL;
    r->state = FETCH_RUN;
    r->err[0] = 0;
    r->quit = r->playing = r->dry = r->video_out = 0;
    r->joined = r->rebase = r->discont = r->key_ok = 0;
    r->off = r->last = 0;
    r->ts = hls_ts_new(on_unit, r);
    if (!r->ts || pthread_create(&r->th, NULL, fetch, r) != 0) {
        snprintf(s->err, sizeof s->err, "cannot start its thread");
        return -1;
    }
    r->up = 1;
    /* until there is enough to start with: the channel gives a stream that
     * is open five seconds for its first picture */
    int64_t end = now_us() + (int64_t)OPEN_MS * 1000;
    size_t max = s->sub ? QUEUE_SUB : QUEUE_MAIN;
    int rc = -1;
    pthread_mutex_lock(&r->mu);
    for (;;) {
        if (r->head && (queued_us(r) >= CUSHION_US || r->bytes > max || r->state == FETCH_END)) {
            rc = 0;
            break;
        }
        if (r->state == FETCH_FAIL || r->state == FETCH_END) {
            refused(s, r);
            break;
        }
        if ((s->stop && *s->stop) || now_us() > end) {
            snprintf(s->err, sizeof s->err, "no pictures came");
            s->fail = SRC_FAIL_UNREACHABLE;
            break;
        }
        wait_ms(r, 100);
    }
    pthread_mutex_unlock(&r->mu);
    if (rc < 0) {
        hls_src_close(s);
        if (r->one_size) {
            s->absent = 1;
            r->one_size_at = now_us();
        }
    }
    return rc;
}

static void audio_give(source_t *s, hls_src_t *r, const unit_t *x)
{
    vg_audio_info_t *ai = &s->audio_info;
    if (!s->audio || !r->video_out) return;     /* on the video's clock: after its first picture */
    if (ai->codec != VG_AUDIO_AAC || memcmp(ai->config, x->asc, 2)) {
        aac_asc_t asc;
        if (aac_asc_parse(x->asc, 2, &asc) < 0) return;
        memset(ai, 0, sizeof *ai);
        ai->codec = VG_AUDIO_AAC;
        ai->rate = asc.rate;
        ai->channels = asc.channels ? asc.channels : 2;
        memcpy(ai->config, x->asc, 2);
        ai->config_len = 2;
        char t[48];
        audio_info_text(ai, t, sizeof t);
        if (strcmp(t, r->told)) vg_log("hls %s: audio: %s", s->host, t);
        snprintf(r->told, sizeof r->told, "%s", t);
    }
    vg_audio_t f = { .info = ai, .data = x->data, .len = x->len, .pts_us = (uint64_t)x->pts,
                     .samples = aac_au_samples(ai) };
    s->audio(s->audio_user, &f);
}

static int hls_src_poll(source_t *s, au_emit_fn emit, void *user)
{
    hls_src_t *r = s->priv;
    int64_t end = now_us() + 500000;
    size_t max = s->sub ? QUEUE_SUB : QUEUE_MAIN;
    pthread_mutex_lock(&r->mu);
    for (;;) {
        int64_t now = now_us();
        if (!r->head) {
            if (r->state != FETCH_RUN) {
                pthread_mutex_unlock(&r->mu);
                return refused(s, r);
            }
            if (r->playing) {
                r->playing = 0;
                r->dry = 1;
                if (!r->slow_at || now - r->slow_at > 60000000) {
                    vg_log("hls %s%s: it comes too slowly, waiting for more", s->host, s->sub ? " (small)" : "");
                    r->slow_at = now;
                }
            }
        }
        if (r->head && !r->playing &&
            (queued_us(r) >= (r->dry ? DRY_US : CUSHION_US) || r->bytes > max || r->state != FETCH_RUN)) {
            r->playing = 1;
            r->base_t = r->head->t;
            r->base_wall = now;
        }
        int64_t due = r->playing && r->head ? r->base_wall + r->head->t - r->base_t : end;
        if (r->playing && r->head && due <= now) break;
        if (now >= end) {
            pthread_mutex_unlock(&r->mu);
            return 0;
        }
        int64_t ms = ((due < end ? due : end) - now + 999) / 1000;
        wait_ms(r, ms < 1 ? 1 : ms);
        if (s->stop && *s->stop) {
            pthread_mutex_unlock(&r->mu);
            return 0;
        }
    }
    unit_t *x = r->head;
    r->head = x->next;
    if (!r->head) r->tail = NULL;
    r->bytes -= sizeof *x + x->len;
    pthread_cond_broadcast(&r->cv);
    pthread_mutex_unlock(&r->mu);

    if (x->audio) {
        audio_give(s, r, x);
    } else if (s->codec && x->codec != s->codec) {
        snprintf(s->err, sizeof s->err, "the stream changed from %s to %s", vg_codec_name(s->codec),
                 vg_codec_name(x->codec));
        free(x);
        return -1;
    } else {
        s->codec = x->codec;
        r->video_out = 1;
        vg_au_t au = { .codec = x->codec, .data = x->data, .len = x->len, .pts_us = (uint64_t)x->pts,
                       .discont = x->discont };
        emit(user, &au);
    }
    free(x);
    return 1;
}

static void hls_src_destroy(source_t *s)
{
    hls_src_t *r = s->priv;
    if (!r) return;
    hls_src_close(s);
    pthread_cond_destroy(&r->cv);
    pthread_mutex_destroy(&r->mu);
    free(r);
    s->priv = NULL;
}

const source_ops_t source_hls_ops = {
    .scheme  = "hls",
    .create  = hls_src_create,
    .open    = hls_src_open,
    .poll    = hls_src_poll,
    .close   = hls_src_close,
    .destroy = hls_src_destroy,
};

const source_ops_t source_hlss_ops = {
    .scheme  = "hlss",
    .create  = hls_src_create,
    .open    = hls_src_open,
    .poll    = hls_src_poll,
    .close   = hls_src_close,
    .destroy = hls_src_destroy,
};
