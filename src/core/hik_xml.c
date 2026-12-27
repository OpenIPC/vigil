/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hik_xml.c — an ISAPI document read by path and changed in place (hik_xml.h). */
#define _DEFAULT_SOURCE
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "hik_proto.h"
#include "hik_xml.h"

#define DEPTH 32                        /* deeper than any document of theirs */

/* ---- tags ---- */

typedef struct {
    const char *p, *name, *end;         /* '<', its local name, past the '>' */
    size_t      nl;
    int         close, empty;           /* </a>, <a/> */
} tag_t;

/* The next tag from `at`; comments, declarations and CDATA passed over.
 * 1, 0 none (or one cut short). */
static int next_tag(const char *at, const char *end, tag_t *t)
{
    while (at < end && (at = memchr(at, '<', (size_t)(end - at))) != NULL) {
        size_t left = (size_t)(end - at);
        const char *stop = NULL;
        size_t sl = 0;
        if (left >= 4 && !memcmp(at, "<!--", 4)) stop = "-->", sl = 3;
        else if (left >= 9 && !memcmp(at, "<![CDATA[", 9)) stop = "]]>", sl = 3;
        else if (left >= 2 && (at[1] == '?' || at[1] == '!')) stop = ">", sl = 1;
        if (stop) {
            const char *e = memmem(at + 2, left - 2, stop, sl);
            if (!e) return 0;
            at = e + sl;
            continue;
        }
        const char *p = at + 1;
        t->p = at;
        t->close = p < end && *p == '/';
        if (t->close) ++p;
        t->name = p;
        for (; p < end && (isalnum((unsigned char)*p) || strchr("_-.:", *p)) && *p; ++p)
            if (*p == ':') t->name = p + 1;
        t->nl = (size_t)(p - t->name);
        char q = 0;
        for (; p < end && (q || *p != '>'); ++p)
            if (q ? *p == q : *p == '"' || *p == '\'') q = q ? 0 : *p;
        if (p >= end || !t->nl) return 0;
        t->empty = !t->close && p[-1] == '/';
        t->end = p + 1;
        return 1;
    }
    return 0;
}

static int same(const tag_t *t, const char *name, size_t nl) { return t->nl == nl && !memcmp(t->name, name, nl); }

/* The element whose start tag is `t`, before `end`. */
static hx_el_t whole(const tag_t *t, const char *end)
{
    hx_el_t e = { NULL, NULL, 0, 0 };
    if (t->empty) return (hx_el_t){ t->p, t->end, (size_t)(t->end - t->p), 0 };
    tag_t open[DEPTH], k;
    int n = 0;
    open[n++] = *t;
    for (const char *at = t->end; next_tag(at, end, &k); at = k.end) {
        if (k.empty) continue;
        if (!k.close) {
            if (n == DEPTH) return e;
            open[n++] = k;
            continue;
        }
        if (!same(&k, open[n - 1].name, open[n - 1].nl)) return e;
        if (--n) continue;
        return (hx_el_t){ t->p, t->end, (size_t)(k.end - t->p), (size_t)(k.p - t->end) };
    }
    return e;
}

/* Child number `nth` of those named so (NULL: any); *count how many before
 * it were found. */
static hx_el_t child(hx_el_t e, const char *name, size_t nl, int nth, int *count)
{
    hx_el_t none = { NULL, NULL, 0, 0 };
    if (count) *count = 0;
    if (!e.p) return none;
    const char *end = e.in + e.in_n;
    tag_t t;
    for (const char *at = e.in; next_tag(at, end, &t);) {
        if (t.close) return none;
        hx_el_t c = whole(&t, end);
        if (!c.p) return none;
        if (!name || same(&t, name, nl)) {
            if (!nth--) return c;
            if (count) ++*count;
        }
        at = c.p + c.n;
    }
    return none;
}

/* ---- reading ---- */

int hx_doc_set(hx_doc_t *d, const char *xml, size_t len)
{
    char *s = len > HX_DOC_MAX ? NULL : malloc(len + 1);
    if (!s) return -1;
    memcpy(s, xml, len);
    s[len] = 0;
    hx_doc_t n = { s, len };
    if (memchr(s, 0, len) || !hx_root(&n).p) {
        free(s);
        return -1;
    }
    free(d->s);
    *d = n;
    return 0;
}

void hx_doc_free(hx_doc_t *d)
{
    free(d->s);
    *d = (hx_doc_t){ NULL, 0 };
}

hx_el_t hx_root(const hx_doc_t *d)
{
    tag_t t;
    if (!d->s || !next_tag(d->s, d->s + d->n, &t) || t.close) return (hx_el_t){ NULL, NULL, 0, 0 };
    return whole(&t, d->s + d->n);
}

hx_el_t hx_at(hx_el_t e, const char *path)
{
    while (e.p && *path) {
        size_t nl = strcspn(path, "/["), all = strcspn(path, "/");
        e = child(e, path, nl, path[nl] == '[' ? atoi(path + nl + 1) : 0, NULL);
        path += all + (path[all] == '/');
    }
    return e;
}

int hx_count(hx_el_t e, const char *name)
{
    int n;
    child(e, name, strlen(name), HX_MANY, &n);
    return n;
}

int hx_is(hx_el_t e, const char *name)
{
    tag_t t;
    return e.p && next_tag(e.p, e.p + e.n, &t) && same(&t, name, strlen(name));
}

/* `n` bytes, entities decoded, trimmed: 0, -1 too long. */
static int decode(const char *p, size_t n, char *out, size_t cap)
{
    static const struct { const char *e; char c; } ENT[] = {
        { "&amp;", '&' }, { "&lt;", '<' }, { "&gt;", '>' }, { "&quot;", '"' }, { "&apos;", '\'' } };
    size_t o = 0;
    while (n && isspace((unsigned char)*p)) ++p, --n;
    while (n && isspace((unsigned char)p[n - 1])) --n;
    while (n) {
        char c = *p;
        size_t used = 1;
        for (size_t i = 0; c == '&' && i < sizeof ENT / sizeof ENT[0]; ++i) {
            size_t l = strlen(ENT[i].e);
            if (n >= l && !memcmp(p, ENT[i].e, l)) c = ENT[i].c, used = l, i = sizeof ENT;
        }
        if (o + 1 >= cap) {
            out[0] = 0;
            return -1;
        }
        out[o++] = c;
        p += used;
        n -= used;
    }
    out[o] = 0;
    return 0;
}

int hx_text(hx_el_t e, const char *path, char *out, size_t cap)
{
    out[0] = 0;
    e = hx_at(e, path);
    if (!e.p || memchr(e.in, '<', e.in_n)) return -1;
    return decode(e.in, e.in_n, out, cap);
}

int hx_num(hx_el_t e, const char *path, int none)
{
    char t[16], *end;
    if (hx_text(e, path, t, sizeof t) < 0 || !t[0]) return none;
    long v = strtol(t, &end, 10);
    return *end || v < -100000000 || v > 100000000 ? none : (int)v;
}

int hx_bool(hx_el_t e, const char *path)
{
    char t[16];
    if (hx_text(e, path, t, sizeof t) < 0) return -1;
    return !strcasecmp(t, "true") || !strcmp(t, "1") ? 1 : !strcasecmp(t, "false") || !strcmp(t, "0") ? 0 : -1;
}

int hx_attr(hx_el_t e, const char *path, const char *name, char *out, size_t cap)
{
    tag_t t;
    out[0] = 0;
    e = hx_at(e, path);
    if (!e.p || !next_tag(e.p, e.p + e.n, &t)) return -1;
    size_t nl = strlen(name);
    for (const char *p = t.name + t.nl; p < t.end;) {
        while (p < t.end && (isspace((unsigned char)*p) || *p == '/')) ++p;
        const char *k = p;
        while (p < t.end && *p != '=' && *p != '>' && !isspace((unsigned char)*p)) ++p;
        size_t kl = (size_t)(p - k);
        while (p < t.end && isspace((unsigned char)*p)) ++p;
        if (p >= t.end || *p != '=') {
            if (!kl) return -1;
            continue;
        }
        ++p;
        while (p < t.end && isspace((unsigned char)*p)) ++p;
        if (p >= t.end || (*p != '"' && *p != '\'')) return -1;
        const char *v = p + 1, *z = memchr(v, *p, (size_t)(t.end - v));
        if (!z) return -1;
        if (kl == nl && !memcmp(k, name, nl)) return decode(v, (size_t)(z - v), out, cap);
        p = z + 1;
    }
    return -1;
}

/* ---- changing ---- */

/* The `n` bytes at `at` replaced by a, b, c. */
static int splice(hx_doc_t *d, const char *at, size_t n, const char *a, const char *b, const char *c)
{
    size_t off = (size_t)(at - d->s), la = strlen(a), lb = strlen(b), lc = strlen(c);
    char *s = malloc(d->n - n + la + lb + lc + 1);
    if (!s) return -1;
    memcpy(s, d->s, off);
    memcpy(s + off, a, la);
    memcpy(s + off + la, b, lb);
    memcpy(s + off + la + lb, c, lc);
    memcpy(s + off + la + lb + lc, at + n, d->n - off - n + 1);
    free(d->s);
    d->s = s;
    d->n += la + lb + lc - n;
    return 1;
}

/* Between the tags of `e`, from `from` on; <a/> opened. */
static int fill(hx_doc_t *d, hx_el_t e, size_t from, const char *xml)
{
    tag_t t;
    if (!e.p || !next_tag(e.p, e.p + e.n, &t)) return -1;
    if (!t.empty) return splice(d, e.in + from, e.in_n - from, xml, "", "");
    char end[96];
    const char *q = t.p + 1;                    /* with its prefix */
    int nl = (int)(t.name + t.nl - q);
    if (nl > 90) return -1;
    snprintf(end, sizeof end, "</%.*s>", nl, q);
    return splice(d, t.end - 2, 2, ">", xml, end);
}

int hx_set(hx_doc_t *d, const char *path, const char *text)
{
    hx_el_t e = hx_at(hx_root(d), path);
    char now[512], esc[1024];
    if (!e.p) return -1;
    if (hx_text(e, "", now, sizeof now) == 0 && !strcmp(now, text)) return 0;
    if (!hik_xml_escape(text, esc, sizeof esc) && text[0]) return -1;
    return fill(d, e, 0, text[0] ? esc : "");
}

int hx_set_num(hx_doc_t *d, const char *path, int v)
{
    char t[16];
    if (hx_num(hx_root(d), path, v ^ 1) == v) return 0;
    snprintf(t, sizeof t, "%d", v);
    return hx_set(d, path, t);
}

int hx_set_bool(hx_doc_t *d, const char *path, int v)
{
    if (hx_bool(hx_root(d), path) == !!v) return 0;
    return hx_set(d, path, v ? "true" : "false");
}

int hx_set_xml(hx_doc_t *d, const char *path, const char *xml)
{
    hx_el_t e = hx_at(hx_root(d), path);
    if (!e.p) return -1;
    if (e.in_n == strlen(xml) && !memcmp(e.in, xml, e.in_n)) return 0;
    return fill(d, e, 0, xml);
}

int hx_append(hx_doc_t *d, const char *path, const char *xml)
{
    hx_el_t e = hx_at(hx_root(d), path);
    return e.p ? fill(d, e, e.in_n, xml) : -1;
}

int hx_after(hx_doc_t *d, const char *path, const char *xml)
{
    hx_el_t e = hx_at(hx_root(d), path);
    return e.p ? splice(d, e.p + e.n, 0, xml, "", "") : -1;
}

int hx_remove(hx_doc_t *d, const char *path)
{
    hx_el_t e = hx_at(hx_root(d), path);
    return e.p && *path ? splice(d, e.p, e.n, "", "", "") : -1;
}

/* ---- places ---- */

void hx_screen(hx_el_t v, int w0, int h0, int *w, int *h)
{
    *w = hx_num(v, "normalizedScreenSize/normalizedScreenWidth", w0);
    *h = hx_num(v, "normalizedScreenSize/normalizedScreenHeight", h0);
    if (*w < 100 || *w > 100000) *w = w0;
    if (*h < 100 || *h > 100000) *h = h0;
}

int hx_from_x(int v, int w) { return (int)lround((double)v * HX_COORD / w); }
int hx_from_y(int v, int h) { return HX_COORD - hx_from_x(v, h); }
int hx_to_x(int v, int w) { return (int)lround((double)v * w / HX_COORD); }
int hx_to_y(int v, int h) { return hx_to_x(HX_COORD - v, h); }

int hx_points(hx_el_t list, const char *item, int w, int h, int (*xy)[2], int max)
{
    int n = hx_count(list, item);
    if (n > max) n = max;
    for (int i = 0; i < n; ++i) {
        char p[48];
        snprintf(p, sizeof p, "%s[%d]", item, i);
        hx_el_t e = hx_at(list, p);
        int x = hx_num(e, "positionX", -1), y = hx_num(e, "positionY", -1);
        if (x < 0 || y < 0) return 0;
        xy[i][0] = hx_from_x(x < w ? x : w, w);
        xy[i][1] = hx_from_y(y < h ? y : h, h);
    }
    return n;
}

int hx_points_xml(const char *item, int w, int h, const int (*xy)[2], int n, char *out, size_t cap)
{
    size_t o = 0;
    out[0] = 0;
    for (int i = 0; i < n; ++i) {
        o += (size_t)snprintf(out + o, cap - o, "<%s><positionX>%d</positionX><positionY>%d</positionY></%s>", item,
                              hx_to_x(xy[i][0], w), hx_to_y(xy[i][1], h), item);
        if (o >= cap) return -1;
    }
    return 0;
}
