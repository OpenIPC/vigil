/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hls.c — HTTP Live Streaming's formats (see hls.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "audio_fmt.h"
#include "hls.h"

/* ---- addresses ----------------------------------------------------------- */

int hls_url_parse(const char *url, hls_url_t *u)
{
    memset(u, 0, sizeof *u);
    for (const unsigned char *p = (const unsigned char *)url; *p; ++p)
        if (*p <= 0x20 || *p == 0x7f) return -1;
    const char *p;
    if (!strncasecmp(url, "http://", 7)) p = url + 7, u->port = 80;
    else if (!strncasecmp(url, "https://", 8)) p = url + 8, u->port = 443, u->tls = 1;
    else return -1;
    size_t n = strcspn(p, "/?#");
    if (memchr(p, '@', n)) return -1;
    const char *colon = memchr(p, ':', n);
    size_t hl = colon ? (size_t)(colon - p) : n;
    if (!hl || hl >= sizeof u->host || *p == '[') return -1;
    memcpy(u->host, p, hl);
    if (colon && colon + 1 < p + n) {
        char *e;
        long v = strtol(colon + 1, &e, 10);
        if (e != p + n || v < 1 || v > 65535) return -1;
        u->port = (int)v;
    }
    u->path = p + n;
    return 0;
}

/* "/a/b/../c" as "/a/c", in place; the query left alone. */
static void dots(char *path)
{
    size_t end = strcspn(path, "?#");
    char *r = path, *w = path, *e = path + end;
    while (r < e) {                             /* at a '/' */
        char *n = memchr(r + 1, '/', (size_t)(e - r - 1));
        if (!n) n = e;
        size_t l = (size_t)(n - r);
        if (l == 3 && r[1] == '.' && r[2] == '.') {
            while (w > path && *--w != '/') {}
            if (n == e) *w++ = '/';
        } else if (l == 2 && r[1] == '.') {
            if (n == e) *w++ = '/';
        } else {
            memmove(w, r, l);
            w += l;
        }
        r = n;
    }
    memmove(w, e, strlen(e) + 1);
}

int hls_url_join(const char *base, const char *ref, size_t n, char *out, size_t cap)
{
    hls_url_t u;
    if (!n || hls_url_parse(base, &u) < 0) return -1;
    size_t scheme = u.tls ? 8 : 7, auth = (size_t)(u.path - base), keep;
    if (n >= 7 && (!strncasecmp(ref, "http://", 7) || (n >= 8 && !strncasecmp(ref, "https://", 8)))) {
        keep = 0;
    } else if (n >= 2 && ref[0] == '/' && ref[1] == '/') {
        keep = scheme - 2;                      /* the scheme's own */
    } else if (ref[0] == '/') {
        keep = auth;
    } else {
        keep = auth + strcspn(u.path, "?#");
        if (ref[0] != '?')
            while (keep > auth && base[keep - 1] != '/') --keep;
    }
    int slash = keep == auth && keep && ref[0] != '/';  /* http://host + seg.ts */
    if (keep + (size_t)slash + n >= cap) return -1;
    memmove(out, base, keep);
    if (slash) out[keep] = '/';
    memcpy(out + keep + slash, ref, n);
    out[keep + (size_t)slash + n] = 0;
    if (hls_url_parse(out, &u) < 0) return -1;
    if (u.path[0] == '/') dots(out + (u.path - out));
    out[strcspn(out, "#")] = 0;
    return 0;
}

/* ---- playlists ----------------------------------------------------------- */

/* The next line of *p without its end and the blanks around it: its
 * length, *line its start; -1 at the end of the text. */
static long line_next(const char **p, const char **line)
{
    if (!**p) return -1;
    const char *s = *p;
    size_t n = strcspn(s, "\r\n");
    *p = s + n + strspn(s + n, "\r\n");
    while (n && (*s == ' ' || *s == '\t')) ++s, --n;
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t')) --n;
    *line = s;
    return (long)n;
}

static const char *tag(const char *line, size_t n, const char *name)
{
    size_t l = strlen(name);
    return n >= l && !strncmp(line, name, l) ? line + l : NULL;
}

/* Attribute `name` of an attribute list ending at `end`: its value (the
 * quotes off) and length, or NULL. */
static const char *attr(const char *p, const char *end, const char *name, size_t *len)
{
    size_t nl = strlen(name);
    while (p < end) {
        const char *eq = memchr(p, '=', (size_t)(end - p));
        if (!eq) return NULL;
        const char *k = p, *v = eq + 1, *ve;
        while (k < eq && *k == ' ') ++k;
        if (v < end && *v == '"') {
            ++v;
            ve = memchr(v, '"', (size_t)(end - v));
            if (!ve) return NULL;
        } else {
            ve = memchr(v, ',', (size_t)(end - v));
            if (!ve) ve = end;
        }
        if ((size_t)(eq - k) == nl && !strncmp(k, name, nl)) {
            *len = (size_t)(ve - v);
            return v;
        }
        const char *c = memchr(ve, ',', (size_t)(end - ve));
        if (!c) return NULL;
        p = c + 1;
    }
    return NULL;
}

hls_kind_t hls_kind(const char *text)
{
    if (!strncmp(text, "\xef\xbb\xbf", 3)) text += 3;
    text += strspn(text, " \t\r\n");
    if (strncmp(text, "#EXTM3U", 7)) return HLS_NOT;
    if (strstr(text, "\n#EXT-X-STREAM-INF:")) return HLS_MASTER;
    if (strstr(text, "\n#EXT-X-TARGETDURATION:") || strstr(text, "\n#EXT-X-MEDIA-SEQUENCE:")) return HLS_MEDIA;
    return HLS_LIST;
}

static int codecs_ok(const char *v, size_t n)
{
    int video = 0;
    for (size_t i = 0; i + 4 <= n; ++i) {
        if (!strncmp(v + i, "avc1", 4) || !strncmp(v + i, "avc3", 4) || !strncmp(v + i, "hvc1", 4) ||
            !strncmp(v + i, "hev1", 4))
            return 1;
        if (!strncmp(v + i, "vp09", 4) || !strncmp(v + i, "av01", 4) || !strncmp(v + i, "dvh1", 4)) video = 1;
    }
    return !video && !(n >= 4 && !memchr(v, ',', n) && !strncmp(v, "mp4a", 4));     /* sound alone: no */
}

/* Is a better than b (b->uri NULL: anything is)? */
static int better(const hls_variant_t *a, const hls_variant_t *b, int small, unsigned mw, unsigned mh)
{
    if (!b->uri) return 1;
    uint64_t pa = (uint64_t)a->w * a->h, pb = (uint64_t)b->w * b->h;
    if (small) mw = 640, mh = 480;
    int fa = a->w <= mw && a->h <= mh, fb = b->w <= mw && b->h <= mh;
    if (fa != fb) return fa;
    if (pa != pb) return fa ? pa > pb : pa < pb;        /* none fits: the least over */
    return small ? a->kbps < b->kbps : a->kbps > b->kbps;
}

int hls_pick(const char *text, int small, unsigned max_w, unsigned max_h, hls_variant_t *out)
{
    memset(out, 0, sizeof *out);
    hls_variant_t v = { 0 }, first = { 0 };
    const char *line;
    long n;
    int pending = 0, sizes = 0;
    while ((n = line_next(&text, &line)) >= 0) {
        const char *a, *x, *end = line + n;
        size_t l;
        if ((a = tag(line, (size_t)n, "#EXT-X-STREAM-INF:"))) {
            memset(&v, 0, sizeof v);
            pending = !(x = attr(a, end, "CODECS", &l)) || codecs_ok(x, l);
            if ((x = attr(a, end, "BANDWIDTH", &l))) v.kbps = (unsigned)(strtoul(x, NULL, 10) / 1000);
            if ((x = attr(a, end, "RESOLUTION", &l)) && sscanf(x, "%5ux%5u", &v.w, &v.h) != 2) v.w = v.h = 0;
        } else if (n && line[0] != '#' && pending) {
            pending = 0;
            v.uri = line;
            v.uri_len = (size_t)n;
            /* sizes said, else the bit rates tell them apart */
            if (!first.uri) first = v, sizes = 1;
            else if (v.w != first.w || v.h != first.h || (!v.w && v.kbps != first.kbps)) sizes = 2;
            if (better(&v, out, small, max_w, max_h)) *out = v;
        }
    }
    out->sizes = sizes;
    return out->uri ? 0 : -1;
}

static void media_head(const char *text, uint64_t *seq)
{
    const char *t = strstr(text, "\n#EXT-X-MEDIA-SEQUENCE:");
    *seq = t ? strtoull(t + 23, NULL, 10) : 0;
}

void hls_media_info(const char *text, hls_media_t *out)
{
    memset(out, 0, sizeof *out);
    media_head(text, &out->first);
    out->next = out->first;
    const char *line, *a;
    long n;
    while ((n = line_next(&text, &line)) >= 0) {
        if (!n) continue;
        if (line[0] != '#') ++out->next;
        else if ((a = tag(line, (size_t)n, "#EXT-X-TARGETDURATION:"))) {
            unsigned long s = strtoul(a, NULL, 10);
            out->target_ms = (unsigned)(s > 60 ? 60 : s) * 1000;
        } else if (tag(line, (size_t)n, "#EXT-X-ENDLIST")) out->ended = 1;
        else if (tag(line, (size_t)n, "#EXT-X-MAP:")) out->fmp4 = 1;
    }
    if (!out->target_ms) out->target_ms = 6000;
}

static int hex16(const char *v, size_t n, uint8_t iv[16])
{
    if (n < 3 || n > 34 || v[0] != '0' || (v[1] | 32) != 'x') return -1;
    memset(iv, 0, 16);
    int at = 31;
    for (const char *p = v + n - 1; p >= v + 2; --p, --at) {
        int c = *p | 32, d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (d < 0) return -1;
        iv[at / 2] |= (uint8_t)(at % 2 ? d : d << 4);
    }
    return 0;
}

int hls_media_find(const char *text, uint64_t want, hls_seg_t *out)
{
    uint64_t seq, end_off = 0;
    media_head(text, &seq);
    memset(out, 0, sizeof *out);
    int have_iv = 0;
    const char *line, *a, *x;
    long n;
    size_t l;
    while ((n = line_next(&text, &line)) >= 0) {
        if (!n) continue;
        const char *end = line + n;
        if ((a = tag(line, (size_t)n, "#EXTINF:"))) {
            double s = strtod(a, NULL);
            out->ms = s > 0 && s < 3600 ? (unsigned)(s * 1000) : 0;
        } else if (tag(line, (size_t)n, "#EXT-X-DISCONTINUITY") && n == 20) {
            out->discont = 1;
        } else if ((a = tag(line, (size_t)n, "#EXT-X-BYTERANGE:"))) {
            char *e;
            out->len = strtoull(a, &e, 10);
            out->off = *e == '@' ? strtoull(e + 1, NULL, 10) : end_off;
            end_off = out->off + out->len;
        } else if ((a = tag(line, (size_t)n, "#EXT-X-KEY:"))) {
            x = attr(a, end, "METHOD", &l);
            out->key = !x || (l == 4 && !strncmp(x, "NONE", 4)) ? HLS_KEY_NONE
                     : l == 7 && !strncmp(x, "AES-128", 7) ? HLS_KEY_AES128 : HLS_KEY_OTHER;
            out->key_uri = attr(a, end, "URI", &out->key_uri_len);
            if (out->key == HLS_KEY_AES128 && !out->key_uri) out->key = HLS_KEY_OTHER;
            have_iv = (x = attr(a, end, "IV", &l)) && hex16(x, l, out->iv) == 0;
        } else if (line[0] != '#') {
            if (seq >= want) {
                out->seq = seq;
                out->uri = line;
                out->uri_len = (size_t)n;
                if (!have_iv) {
                    memset(out->iv, 0, 16);
                    for (int i = 0; i < 8; ++i) out->iv[15 - i] = (uint8_t)(seq >> (8 * i));
                }
                return 0;
            }
            ++seq;
            out->discont = 0;
            out->off = out->len = 0;
        }
    }
    return -1;
}

/* ---- transport stream ---------------------------------------------------- */

#define TS_LEN     188
#define PES_V_MAX  (4u << 20)           /* one picture */
#define PES_A_MAX  (64u << 10)
#define PID_NONE   0x1fff
#define PSI_MAX    1024                 /* a PAT's or a PMT's section, its three bytes of head included */

typedef struct {
    uint8_t *b;
    size_t   n, cap, max;
    uint64_t pts, dts;
    int      on, cc;                    /* a PES being gathered; the last continuity counter, -1 none */
} pes_t;

/* a table's section being gathered: it may go over several packets */
typedef struct {
    uint8_t b[PSI_MAX];
    size_t  n;
    int     on, cc;
} psi_t;

struct hls_ts {
    hls_unit_fn fn;
    void       *user;
    uint8_t     pkt[TS_LEN];
    size_t      have;
    unsigned    good, pmt, vpid, apid;
    int         in_step;
    vg_codec_t  codec;
    const char *untaken;
    pes_t       v, a;
    int         a_pts_ok;
    psi_t       pat, pmt_s;
};

hls_ts_t *hls_ts_new(hls_unit_fn fn, void *user)
{
    hls_ts_t *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    t->fn = fn;
    t->user = user;
    t->pmt = t->vpid = t->apid = PID_NONE;
    t->v.max = PES_V_MAX;
    t->a.max = PES_A_MAX;
    t->v.cc = t->a.cc = t->pat.cc = t->pmt_s.cc = -1;
    return t;
}

void hls_ts_free(hls_ts_t *t)
{
    if (!t) return;
    free(t->v.b);
    free(t->a.b);
    free(t);
}

vg_codec_t  hls_ts_codec(const hls_ts_t *t) { return t->codec; }
const char *hls_ts_untaken(const hls_ts_t *t) { return t->untaken; }
int         hls_ts_synced(const hls_ts_t *t) { return t->good >= 2; }

static void pes_add(pes_t *s, const uint8_t *p, size_t n)
{
    if (!s->on || !n) return;
    if (s->n + n > s->max) {
        s->on = 0;
        s->n = 0;
        return;
    }
    if (s->n + n > s->cap) {
        size_t c = s->cap ? s->cap : 16384;
        while (c < s->n + n) c *= 2;
        uint8_t *b = realloc(s->b, c);
        if (!b) {
            s->on = 0;
            s->n = 0;
            return;
        }
        s->b = b;
        s->cap = c;
    }
    memcpy(s->b + s->n, p, n);
    s->n += n;
}

static uint64_t stamp(const uint8_t *p)
{
    return (uint64_t)(p[0] >> 1 & 7) << 30 | (uint64_t)p[1] << 22 | (uint64_t)(p[2] >> 1) << 15 |
           (uint64_t)p[3] << 7 | p[4] >> 1;
}

/* A PES header's length with its timestamps, or 0: not one. `has`: it has a PTS. */
static size_t pes_header(const uint8_t *p, size_t n, uint64_t *pts, uint64_t *dts, int *has)
{
    *has = 0;
    if (n < 9 || p[0] || p[1] || p[2] != 1 || (p[6] & 0xc0) != 0x80) return 0;
    size_t h = 9u + p[8];
    if (h > n) return 0;
    if ((p[7] & 0x80) && p[8] >= 5) {
        *pts = *dts = stamp(p + 9);
        *has = 1;
        if ((p[7] & 0x40) && p[8] >= 10) *dts = stamp(p + 14);
    }
    return h;
}

/* The picture gathered goes out. */
static void video_out(hls_ts_t *t)
{
    pes_t *s = &t->v;
    if (s->on && s->n) {
        uint64_t pts = 0, dts = 0;
        int has;
        size_t h = pes_header(s->b, s->n, &pts, &dts, &has);
        if (h && has && s->n > h) {
            hls_unit_t u = { .codec = t->codec, .data = s->b + h, .len = s->n - h, .pts = pts, .dts = dts };
            t->fn(t->user, &u);
        }
    }
    s->on = 0;
    s->n = 0;
}

/* The whole ADTS frames gathered go out; one cut by the PES stays. */
static void audio_out(hls_ts_t *t)
{
    pes_t *s = &t->a;
    size_t at = 0;
    while (at < s->n) {
        size_t hl, fl;
        uint8_t asc[2];
        if (s->n - at < 9) break;
        if (adts_parse(s->b + at, s->n - at, &hl, &fl, asc) < 0) {
            ++at;                               /* to the next one */
            continue;
        }
        if (fl > s->n - at) break;
        aac_asc_t c;
        if (fl > hl && aac_asc_parse(asc, 2, &c) == 0 && c.rate) {
            hls_unit_t u = { .audio = 1, .data = s->b + at + hl, .len = fl - hl, .pts = s->pts, .dts = s->pts,
                             .asc = asc };
            if (t->a_pts_ok) t->fn(t->user, &u);
            s->pts = (s->pts + 1024u * 90000u / c.rate) & 0x1ffffffffull;
        }
        at += fl;
    }
    if (at) memmove(s->b, s->b + at, s->n - at);
    s->n -= at;
}

static void pat(hls_ts_t *t, const uint8_t *p, size_t n)
{
    if (n < 12 || p[0] != 0) return;
    size_t end = n - 4;                         /* its CRC */
    for (size_t i = 8; i + 4 <= end; i += 4)
        if (p[i] << 8 | p[i + 1]) {             /* the first programme */
            unsigned pid = (unsigned)(p[i + 2] & 0x1f) << 8 | p[i + 3];
            if (pid != t->pmt) t->pmt_s.on = 0;
            t->pmt = pid;
            return;
        }
}

static void pmt(hls_ts_t *t, const uint8_t *p, size_t n)
{
    if (n < 16 || p[0] != 2) return;
    size_t end = n - 4;                         /* its CRC */
    unsigned v = PID_NONE, a = PID_NONE;
    vg_codec_t c = VG_CODEC_NONE;
    const char *no = NULL;
    for (size_t i = 12u + ((p[10] & 0x0f) << 8 | p[11]); i + 5 <= end;) {
        unsigned type = p[i], pid = (unsigned)(p[i + 1] & 0x1f) << 8 | p[i + 2];
        if ((type == 0x1b || type == 0x24) && v == PID_NONE) {
            v = pid;
            c = type == 0x1b ? VG_CODEC_H264 : VG_CODEC_H265;
        } else if (type == 0x0f && a == PID_NONE) {
            a = pid;
        } else if (type == 0x01 || type == 0x02) {
            no = "MPEG-2";
        } else if (type == 0x10) {
            no = "MPEG-4 Part 2";
        }
        i += 5u + ((p[i + 3] & 0x0f) << 8 | p[i + 4]);
    }
    t->untaken = v == PID_NONE ? no : NULL;
    if (v != t->vpid || c != t->codec) {
        t->v.on = 0;
        t->v.n = 0;
        t->v.cc = -1;
        t->vpid = v;
        t->codec = c;
    }
    if (a != t->apid) {
        t->a.n = 0;
        t->a.on = t->a_pts_ok = 0;
        t->a.cc = -1;
        t->apid = a;
    }
}

typedef void (*psi_fn)(hls_ts_t *t, const uint8_t *p, size_t n);

/* More of a table's section; whole, it is read. */
static void psi_add(hls_ts_t *t, psi_t *s, psi_fn table, const uint8_t *d, size_t n)
{
    if (!s->on) return;
    if (n > sizeof s->b - s->n) n = sizeof s->b - s->n;
    memcpy(s->b + s->n, d, n);
    s->n += n;
    if (s->n < 3) return;
    size_t all = 3u + ((s->b[1] & 0x0f) << 8 | s->b[2]);
    if (all > sizeof s->b) s->on = 0;
    if (!s->on || s->n < all) return;
    s->on = 0;
    table(t, s->b, all);
}

/* A packet of a table's. One a section starts in has the end of the
 * section before it first, as long as its first byte says. */
static void psi(hls_ts_t *t, psi_t *s, psi_fn table, const uint8_t *d, size_t n, int start, int cc)
{
    if (!start && s->cc == cc) return;          /* sent twice */
    if (s->cc >= 0 && ((s->cc + 1) & 15) != cc) s->on = 0;      /* what was gathered has a hole */
    s->cc = cc;
    if (start) {
        size_t skip = 1u + d[0];
        if (skip >= n) return;
        psi_add(t, s, table, d + 1, skip - 1);
        d += skip;
        n -= skip;
        s->n = 0;
        s->on = 1;
    }
    psi_add(t, s, table, d, n);
}

static void packet(hls_ts_t *t, const uint8_t *p)
{
    unsigned pid = (unsigned)(p[1] & 0x1f) << 8 | p[2];
    int start = p[1] & 0x40, afc = p[3] >> 4 & 3, cc = p[3] & 15;
    if ((p[1] & 0x80) || !(afc & 1) || (p[3] & 0xc0)) return;   /* broken, no payload, scrambled */
    size_t at = 4;
    if (afc & 2) at += 1u + p[4];
    if (at >= TS_LEN) return;
    const uint8_t *d = p + at;
    size_t n = TS_LEN - at;
    if (pid == 0 || pid == t->pmt) {
        if (pid == 0) psi(t, &t->pat, pat, d, n, start, cc);
        else psi(t, &t->pmt_s, pmt, d, n, start, cc);
        return;
    }
    pes_t *s = pid == t->vpid ? &t->v : pid == t->apid ? &t->a : NULL;
    if (!s) return;
    if (s->cc == cc) return;                    /* sent twice */
    int lost = s->cc >= 0 && ((s->cc + 1) & 15) != cc;
    s->cc = cc;
    if (s == &t->v) {
        if (start) {
            video_out(t);
            s->on = 1;
        } else if (lost) {
            s->on = 0;                          /* a picture with a hole in it: not sent */
            s->n = 0;
        }
        pes_add(s, d, n);
        return;
    }
    if (lost) {
        /* what comes after the hole has no time of its own before the next stamp */
        s->n = 0;
        s->on = t->a_pts_ok = 0;
    }
    if (start) {
        uint64_t pts = 0, dts = 0;
        int has;
        size_t h = pes_header(d, n, &pts, &dts, &has);
        if (!h) {
            s->on = 0;
            s->n = 0;
            return;
        }
        if (has && !s->n) {                     /* else the rest of a frame of the PES before */
            s->pts = pts;
            t->a_pts_ok = 1;
        }
        s->on = 1;
        d += h;
        n -= h;
    }
    pes_add(s, d, n);
    if (s->on) audio_out(t);
}

void hls_ts_feed(hls_ts_t *t, const uint8_t *p, size_t n)
{
    while (n) {
        if (t->have == TS_LEN) {
            /* The next one begins with a 0x47 too, or the one before was
             * followed by this one: a packet (an encrypted segment has
             * its cipher's padding after the last). Else that was a 0x47
             * inside one taken for its start, and the search goes on. */
            int step = *p == 0x47;
            if (step || t->in_step) {
                t->in_step = step;
                t->have = 0;
                ++t->good;
                packet(t, t->pkt);
            } else {
                uint8_t *s = memchr(t->pkt + 1, 0x47, TS_LEN - 1);
                t->have = s ? (size_t)(t->pkt + TS_LEN - s) : 0;
                if (s) memmove(t->pkt, s, t->have);
            }
        }
        if (!t->have) {
            const uint8_t *s = memchr(p, 0x47, n);
            if (!s) return;
            n -= (size_t)(s - p);
            p = s;
        }
        size_t k = TS_LEN - t->have;
        if (k > n) k = n;
        memcpy(t->pkt + t->have, p, k);
        t->have += k;
        p += k;
        n -= k;
    }
}

void hls_ts_end(hls_ts_t *t, int drop)
{
    if (t->have == TS_LEN && !drop) {
        ++t->good;
        packet(t, t->pkt);
    }
    t->have = t->in_step = 0;
    if (drop) {
        t->v.on = 0;
        t->v.n = t->a.n = 0;
    } else {
        video_out(t);
    }
    t->v.cc = t->a.cc = t->pat.cc = t->pmt_s.cc = -1;   /* the next segment may count from anywhere */
    t->pat.on = t->pmt_s.on = 0;
}
