/* SPDX-License-Identifier: GPL-3.0-or-later */
/* plate.c — licence plates: their text, one event each, the hub (plate.h). */
#define _DEFAULT_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>

#include "channel.h"
#include "events.h"
#include "log.h"
#include "plate.h"

const char *plate_src_name(plate_src_t s)
{
    static const char *const n[PLATE_SRC_N] = { "onvif", "majestic", "api", "netip", "recorder" };
    return (unsigned)s < PLATE_SRC_N ? n[s] : "?";
}

/* ---- UTF-8 ------------------------------------------------------------------ */

/* The code point at s[0, n): its length (1..4), or 0 for a byte that does
 * not start a valid sequence (overlong, a surrogate, past U+10FFFF, cut). */
static size_t utf8_at(const unsigned char *s, size_t n, uint32_t *cp)
{
    unsigned char c = s[0];
    if (c < 0x80) {
        *cp = c;
        return 1;
    }
    size_t len = c >= 0xC2 && c <= 0xDF ? 2 : c >= 0xE0 && c <= 0xEF ? 3 : c >= 0xF0 && c <= 0xF4 ? 4 : 0;
    if (!len || len > n) return 0;
    uint32_t v = c & (0xFF >> (len + 1));
    for (size_t i = 1; i < len; ++i) {
        if ((s[i] & 0xC0) != 0x80) return 0;
        v = v << 6 | (s[i] & 0x3F);
    }
    if ((len == 3 && v < 0x800) || (len == 4 && (v < 0x10000 || v > 0x10FFFF)) || (v >= 0xD800 && v <= 0xDFFF))
        return 0;
    *cp = v;
    return len;
}

static size_t utf8_put(uint32_t cp, char *out)
{
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | cp >> 6);
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | cp >> 12);
        out[1] = (char)(0x80 | (cp >> 6 & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | cp >> 18);
    out[1] = (char)(0x80 | (cp >> 12 & 0x3F));
    out[2] = (char)(0x80 | (cp >> 6 & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

static int is_space(uint32_t cp) { return cp == ' ' || cp == '\t' || cp == '\r' || cp == '\n' || cp == 0xA0; }

size_t plate_clean(const char *in, size_t n, char *out, size_t cap)
{
    size_t o = 0;
    int space = 0;
    if (!cap) return 0;
    for (size_t i = 0; in && i < n && in[i];) {
        uint32_t cp;
        size_t l = utf8_at((const unsigned char *)in + i, n - i, &cp);
        if (!l) {
            ++i;
            continue;
        }
        i += l;
        if (is_space(cp)) {
            space = o > 0;
            continue;
        }
        if (cp < 0x20 || cp == 0x7F || (cp >= 0x80 && cp < 0xA0)) continue;
        char b[4];
        size_t bl = utf8_put(cp, b);
        if (o + space + bl + 1 > cap) break;
        if (space) out[o++] = ' ';
        space = 0;
        memcpy(out + o, b, bl);
        o += bl;
    }
    out[o] = 0;
    return o;
}

/* The Cyrillic letters with a Latin look-alike: those a Russian plate
 * may have (ГОСТ Р 50577: А В Е К М Н О Р С Т У Х), Ё as Е. */
static uint32_t lookalike(uint32_t cp)
{
    static const struct { uint16_t cyr; char lat; } T[] = {
        { 0x410, 'A' }, { 0x412, 'B' }, { 0x415, 'E' }, { 0x401, 'E' }, { 0x41A, 'K' }, { 0x41C, 'M' },
        { 0x41D, 'H' }, { 0x41E, 'O' }, { 0x420, 'P' }, { 0x421, 'C' }, { 0x422, 'T' }, { 0x423, 'Y' },
        { 0x425, 'X' },
    };
    uint32_t up = cp >= 0x430 && cp <= 0x44F ? cp - 0x20 : cp >= 0x450 && cp <= 0x45F ? cp - 0x50 : cp;
    for (size_t i = 0; i < sizeof T / sizeof T[0]; ++i)
        if (T[i].cyr == up) return (uint32_t)T[i].lat;
    return 0;
}

static uint32_t norm_cp(uint32_t cp)
{
    if (cp >= 'a' && cp <= 'z') return cp - 32;
    uint32_t l = lookalike(cp);
    if (l) return l;
    if (cp >= 0x430 && cp <= 0x44F) return cp - 0x20;
    if (cp >= 0x450 && cp <= 0x45F) return cp - 0x50;
    return cp;
}

static int skipped(uint32_t cp) { return is_space(cp) || cp == '-' || cp == '.' || cp == '_' || cp == '|'; }

size_t plate_norm(const char *in, char *out, size_t cap)
{
    size_t o = 0, n = in ? strlen(in) : 0;
    if (!cap) return 0;
    for (size_t i = 0; i < n;) {
        uint32_t cp;
        size_t l = utf8_at((const unsigned char *)in + i, n - i, &cp);
        if (!l) {
            ++i;
            continue;
        }
        i += l;
        if (skipped(cp)) continue;
        char b[4];
        size_t bl = utf8_put(norm_cp(cp), b);
        if (o + bl + 1 > cap) break;
        memcpy(out + o, b, bl);
        o += bl;
    }
    out[o] = 0;
    return o;
}

/* The code points of a normalized string, at most `max`. */
static int cps(const char *s, uint32_t *out, int max)
{
    int k = 0;
    size_t n = strlen(s);
    for (size_t i = 0; i < n && k < max;) {
        size_t l = utf8_at((const unsigned char *)s + i, n - i, &out[k]);
        if (!l) {
            ++i;
            continue;
        }
        i += l;
        ++k;
    }
    return k;
}

/* The whole of p[0, np) against a pattern: '?' any one character, '*' any
 * number of them, none too. A '*' that took too little takes one more; only
 * the last one met need be tried again, so np * nq steps at most. */
static int glob(const uint32_t *p, int np, const uint32_t *q, int nq)
{
    int i = 0, k = 0, star = -1, from = 0;
    while (i < np) {
        if (k < nq && q[k] == '*') {
            star = k++;
            from = i;
        } else if (k < nq && (q[k] == '?' || q[k] == p[i])) {
            ++i;
            ++k;
        } else if (star >= 0) {
            k = star + 1;
            i = ++from;
        } else {
            return 0;
        }
    }
    while (k < nq && q[k] == '*') ++k;
    return k == nq;
}

int plate_match(const char *plate, const char *query)
{
    char a[PLATE_TEXT * 2 + 8], b[96];
    plate_norm(plate ? plate : "", a, sizeof a);
    plate_norm(query ? query : "", b, sizeof b);
    uint32_t p[64], q[64];
    int np = cps(a, p, 64), nq = cps(b, q, 64);
    if (!nq) return 1;
    if (strchr(b, '*')) return glob(p, np, q, nq);
    for (int at = 0; at + nq <= np; ++at) {
        int k = 0;
        while (k < nq && (q[k] == '?' || q[k] == p[at + k])) ++k;
        if (k == nq) return 1;
    }
    return 0;
}

int plate_listed(const char *plate, const char *list)
{
    char a[PLATE_TEXT * 2 + 8];
    plate_norm(plate ? plate : "", a, sizeof a);
    uint32_t p[64];
    int np = cps(a, p, 64);
    if (!np) return 0;
    for (const char *e = list ? list : ""; *e;) {
        size_t n = strcspn(e, ",");
        char one[96], b[96];
        snprintf(one, sizeof one, "%.*s", (int)(n < sizeof one ? n : sizeof one - 1), e);
        e += n;
        if (*e == ',') ++e;
        plate_norm(one, b, sizeof b);
        uint32_t q[64];
        if (glob(p, np, q, cps(b, q, 64))) return 1;
    }
    return 0;
}

/* ---- one event per plate ------------------------------------------------------- */

int plate_dedup(plate_dedup_t *d, const plate_t *p)
{
    char norm[sizeof d->seen[0].norm];
    plate_norm(p->text, norm, sizeof norm);
    const uint64_t win = (uint64_t)PLATE_SAME_S * 1000000;
    const int rec_sure = p->src == PLATE_SRC_RECORDER && !p->unconfirmed;
    int oldest = 0;
    for (int i = 0; i < d->n; ++i) {
        if (d->seen[i].ch == p->ch && !strcmp(d->seen[i].norm, norm)) {
            uint64_t last = d->seen[i].last_us;
            int same = p->time_us >= last ? p->time_us - last <= win : last - p->time_us <= win;
            if (p->time_us > last || !same) d->seen[i].last_us = p->time_us;
            /* the confirmation of a plate seen only as a guess is news */
            int upgrade = same && d->seen[i].unconfirmed && !p->unconfirmed;
            if (!same) d->seen[i].unconfirmed = p->unconfirmed;
            else if (!p->unconfirmed) d->seen[i].unconfirmed = 0;
            int rec_new = rec_sure && (!same || !d->seen[i].rec_told);
            if (!same) d->seen[i].rec_told = 0;
            if (rec_sure) d->seen[i].rec_told = 1;
            return !same || upgrade ? 1 : rec_new ? 2 : 0;
        }
        if (d->seen[i].last_us < d->seen[oldest].last_us) oldest = i;
    }
    /* A new one: in a free place, else over the one seen longest ago. */
    int at = d->n < PLATE_SEEN_MAX ? d->n++ : oldest;
    d->seen[at].ch = p->ch;
    snprintf(d->seen[at].norm, sizeof d->seen[at].norm, "%s", norm);
    d->seen[at].last_us = p->time_us;
    d->seen[at].unconfirmed = p->unconfirmed;
    d->seen[at].rec_told = rec_sure;
    return 1;
}

/* ---- the hub ------------------------------------------------------------------------ */

typedef struct {
    plate_fn fn;
    void    *user;
} sub_t;

/* g_lock guards the subscribers; g_tell_lock orders the plates and is held
 * while they are told (and the dedup table looked at). */
static sub_t           g_sub[PLATE_SUBS];
static plate_dedup_t   g_seen;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_tell_lock = PTHREAD_MUTEX_INITIALIZER;

static uint64_t wall_us(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000000 + (uint64_t)tv.tv_usec;
}

int plate_report(const plate_t *in)
{
    if (!in || in->ch < 0 || in->ch >= CHANNEL_MAX || (unsigned)in->src >= PLATE_SRC_N) return -1;
    plate_t p = *in;
    plate_clean(in->text, sizeof in->text, p.text, sizeof p.text);
    char norm[PLATE_TEXT * 2];
    if (!plate_norm(p.text, norm, sizeof norm)) return -1;
    plate_clean(in->country, sizeof in->country, p.country, sizeof p.country);
    plate_clean(in->kind, sizeof in->kind, p.kind, sizeof p.kind);
    plate_clean(in->object, sizeof in->object, p.object, sizeof p.object);
    if (p.conf > 100) p.conf = 100;
    if (p.conf < -1) p.conf = -1;
    if (!p.time_us) p.time_us = wall_us();
    p.again = 0;
    pthread_mutex_lock(&g_tell_lock);
    int news = plate_dedup(&g_seen, &p);
    if (!news) {
        pthread_mutex_unlock(&g_tell_lock);
        return 0;
    }
    p.again = news == 2;
    char conf[16] = "";
    if (p.conf >= 0) snprintf(conf, sizeof conf, ", %d %%", p.conf);
    vg_log("CAM%d: plate %s (%s%s%s%s%s)", p.ch + 1, p.text, plate_src_name(p.src), p.country[0] ? ", " : "",
           p.country, conf, p.unconfirmed ? ", unconfirmed" : "");
    if (!p.again) events_push_plate(p.ch + 1, p.text, p.unconfirmed);
    sub_t subs[PLATE_SUBS];
    pthread_mutex_lock(&g_lock);
    memcpy(subs, g_sub, sizeof subs);
    pthread_mutex_unlock(&g_lock);
    for (int k = 0; k < PLATE_SUBS; ++k)
        if (subs[k].fn) subs[k].fn(subs[k].user, &p);
    pthread_mutex_unlock(&g_tell_lock);
    return 1;
}

int plate_subscribe(plate_fn fn, void *user)
{
    int id = -1;
    pthread_mutex_lock(&g_lock);
    for (int k = 0; k < PLATE_SUBS && id < 0; ++k)
        if (!g_sub[k].fn) {
            g_sub[k].fn = fn;
            g_sub[k].user = user;
            id = k;
        }
    pthread_mutex_unlock(&g_lock);
    return id;
}

void plate_unsubscribe(int id)
{
    if (id < 0 || id >= PLATE_SUBS) return;
    pthread_mutex_lock(&g_tell_lock);
    pthread_mutex_lock(&g_lock);
    g_sub[id].fn = NULL;
    g_sub[id].user = NULL;
    pthread_mutex_unlock(&g_lock);
    pthread_mutex_unlock(&g_tell_lock);
}

void plate_reset(void)
{
    pthread_mutex_lock(&g_tell_lock);
    memset(&g_seen, 0, sizeof g_seen);
    pthread_mutex_unlock(&g_tell_lock);
}
