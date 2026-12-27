/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_i18n.c — the languages and the look-up (see ui_i18n.h). */
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "ui_i18n.h"

/* i18n/strings.tsv's rows for the screen, made by cmake/i18n.cmake: each
 * a byte 2, then the English text and its translations in k_langs' order,
 * a NUL after each (an empty one: not translated), sorted by the English
 * text. Constant, so it costs no memory of its own: its pages are the
 * file's, and only the ones read are in memory. */
extern const unsigned char ui_i18n_strings[];
extern const size_t        ui_i18n_strings_len;

static const struct {
    const char *code, *name;
} k_langs[] = {
    { "en", "English" },
    { "es", "Español" },
    { "pt", "Português" },
    { "ru", "Русский" },
#if VG_FONT_CJK
    { "zh", "简体中文" },
#endif
};

#define N_LANGS (int)(sizeof k_langs / sizeof k_langs[0])

static int g_lang;                      /* set by the main thread, read by any */
static const char *(*g_hook)(const char *en);

static const char *const k_en[S_COUNT] = {
#define UI_STR_EN(id, en) [id] = en,
    UI_STRINGS(UI_STR_EN)
#undef UI_STR_EN
};

const char *ui_t(const char *en)
{
    if (!en || !*en) return en;
    if (g_hook) return g_hook(en);
    int lang = __atomic_load_n(&g_lang, __ATOMIC_RELAXED);
    if (!lang) return en;
    const char *s = (const char *)ui_i18n_strings;
    size_t lo = 0, hi = ui_i18n_strings_len;        /* both at a row's start, or the end */
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        while (s[mid] != 2) --mid;                  /* `lo` is one */
        const char *row = s + mid + 1;
        int c = strcmp(en, row);
        if (!c) {
            for (int i = 0; i < lang; ++i) row += strlen(row) + 1;
            return *row ? row : en;
        }
        if (c < 0) {
            hi = mid;
        } else {
            const char *next = memchr(row, 2, hi - mid - 1);
            lo = next ? (size_t)(next - s) : hi;
        }
    }
    return en;
}

/* `msg`, or, where it is no text of its own, the row that has {0}, {1}... for
 * its numbers, made into `out`; `msg` itself when neither is known. */
static const char *tnum(const char *msg, char *out, size_t cap)
{
    const char *r = ui_t(msg), *arg[10];
    char   key[256];
    int    n = 0, len[10];
    size_t k = 0;
    if (r != msg || !msg) return r;
    for (const char *p = msg; *p;) {
        if (k + 4 > sizeof key) return msg;
        size_t d = strspn(p, "0123456789");
        if (!d) {
            key[k++] = *p++;
            continue;
        }
        if (n == 10) return msg;
        k += (size_t)snprintf(key + k, sizeof key - k, "{%d}", n);
        arg[n] = p;
        len[n++] = (int)d;
        p += d;
    }
    key[k] = 0;
    if (!n || (r = ui_t(key)) == key) return msg;
    for (k = 0; *r && k + 1 < cap;) {
        if (r[0] == '{' && r[1] >= '0' && r[1] < '0' + n && r[2] == '}') {
            k += (size_t)snprintf(out + k, cap - k, "%.*s", len[r[1] - '0'], arg[r[1] - '0']);
            r += 3;
        } else {
            out[k++] = *r++;
        }
    }
    if (*r || k >= cap) return msg;
    out[k] = 0;
    return out;
}

const char *ui_tm(const char *msg)
{
    static char ring[4][512];
    static int  at;
    if (!msg) return msg;
    char *out = ring[at++ & 3], head[sizeof ring[0]], part[sizeof ring[0]];
    const char *r = tnum(msg, out, sizeof ring[0]), *rest = msg;
    if (r != msg) return r;
    size_t n = 0;
    int    any = 0;
    /* a part at a time, each time what is left as a whole first */
    while ((r = tnum(rest, part, sizeof part)) == rest) {
        const char *c = strstr(rest, ": "), *s = strstr(rest, "; "), *t = head;
        if (!c && !s) break;
        if (c) {
            snprintf(head, sizeof head, "%.*s", (int)(c - rest), rest);
            t = tnum(head, part, sizeof part);
        }
        /* "this; that: why": the ';' ends the first, unless it is inside a known text */
        if (s && (!c || (s < c && t == head))) {
            c = s;
            snprintf(head, sizeof head, "%.*s", (int)(c - rest), rest);
            t = tnum(head, part, sizeof part);
        }
        any |= t != head;
        n += (size_t)snprintf(out + n, sizeof ring[0] - n, "%s%.2s", t, c);
        if (n >= sizeof ring[0]) return msg;
        rest = c + 2;
    }
    any |= r != rest;
    snprintf(out + n, sizeof ring[0] - n, "%s", r);
    return any ? out : msg;
}

void ui_upper(char *out, size_t cap, const char *s)
{
    size_t n = 0;
    while (*s) {
        unsigned char a = (unsigned char)s[0], b = (unsigned char)s[1];
        size_t len = a < 0x80 ? 1 : a < 0xe0 ? 2 : a < 0xf0 ? 3 : 4;
        for (size_t i = 1; i < len; ++i)
            if (!s[i]) len = i;
        if (n + len >= cap) break;
        memcpy(out + n, s, len);
        if (a >= 'a' && a <= 'z') out[n] = (char)(a - 32);
        else if (a == 0xc3 && b >= 0xa0 && b != 0xb7 && b != 0xbf) out[n + 1] = (char)(b - 32);  /* a-grave to thorn */
        else if (a == 0xd0 && b >= 0xb0) out[n + 1] = (char)(b - 32);                    /* Cyrillic a to pe */
        else if (a == 0xd1 && b < 0x90) out[n] = (char)0xd0, out[n + 1] = (char)(b + 32);    /* er to ya */
        else if (a == 0xd1 && b == 0x91) out[n] = (char)0xd0, out[n + 1] = (char)0x81;     /* yo */
        n += len, s += len;
    }
    if (cap) out[n] = 0;
}

const char *ui_t_choice(const char *value)
{
    char b[48];
    if (value[0] < 'a' || value[0] > 'z') return value;
    snprintf(b, sizeof b, "%c%s", value[0] - 'a' + 'A', value + 1);
    const char *t = ui_t(b);
    return t == b ? value : t;
}

const char *ui_tn(long n, const char *one, const char *many) { return ui_t(n == 1 ? one : many); }

const char *ui_tr(ui_str_t id) { return (int)id < 0 || id >= S_COUNT ? "" : ui_t(k_en[id]); }

const char *ui_i18n_code(int i) { return i >= 0 && i < N_LANGS ? k_langs[i].code : NULL; }
const char *ui_i18n_name(int i) { return i >= 0 && i < N_LANGS ? k_langs[i].name : NULL; }

static int lang_of(const char *code)
{
    for (int i = 0; code && i < N_LANGS; ++i)
        if (!strcmp(k_langs[i].code, code)) return i;
    return 0;
}

int ui_i18n_other(const char *code) { return lang_of(code) != g_lang; }

int ui_i18n_set(const char *code)
{
    int lang = lang_of(code), was = g_lang;
    __atomic_store_n(&g_lang, lang, __ATOMIC_RELAXED);
    return lang != was;
}

void ui_i18n_hook(const char *(*fn)(const char *en)) { g_hook = fn; }
