/* SPDX-License-Identifier: GPL-3.0-or-later */
/* chmode.c — the recorder's Mode: the rows a platform's budgets allow, the
 * channels moved by a new one, what each kind of channel can do
 * (chmode.h). */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "chmode.h"

static const struct {
    const char *key, *name;
    unsigned    w, h;
} k_fmt[HAL_FMT_N] = {
    [HAL_FMT_NONE] = { "", "", 0, 0 },
    [HAL_FMT_D1] = { "d1", "D1", 720, 576 },
    [HAL_FMT_720N] = { "720n", "720N", 640, 720 },
    [HAL_FMT_960H] = { "960h", "960H", 960, 576 },
    [HAL_FMT_720P] = { "720p", "720P", 1280, 720 },
    [HAL_FMT_1080N] = { "1080n", "1080N", 960, 1080 },
    [HAL_FMT_3MN] = { "3mn", "3M-N", 1024, 1536 },
    [HAL_FMT_4MN] = { "4mn", "4M-N", 1280, 1440 },
    [HAL_FMT_1080P] = { "1080p", "1080P", 1920, 1080 },
    [HAL_FMT_5MN] = { "5mn", "5M-N", 1296, 1944 },
    [HAL_FMT_3M] = { "3mp", "3MP", 2048, 1536 },
    [HAL_FMT_4M] = { "4mp", "4MP", 2560, 1440 },
    [HAL_FMT_5M] = { "5mp", "5MP", 2592, 1944 },
};

/* The counts a row's IP cameras come in; an NVR's channel counts. */
static const int k_ip_counts[] = { 1, 2, 4, 8, 16, 32, 36, 64 };
static const int k_nvr_counts[] = { 1, 4, 8, 9, 10, 16, 25, 32, 36, 64 };
#define N_OF(a) ((int)(sizeof(a) / sizeof(a)[0]))

const char *chmode_fmt_key(hal_fmt_t f) { return f >= 0 && f < HAL_FMT_N ? k_fmt[f].key : NULL; }
const char *chmode_fmt_name(hal_fmt_t f) { return f >= 0 && f < HAL_FMT_N ? k_fmt[f].name : ""; }
unsigned    chmode_fmt_w(hal_fmt_t f) { return f >= 0 && f < HAL_FMT_N ? k_fmt[f].w : 0; }
unsigned    chmode_fmt_h(hal_fmt_t f) { return f >= 0 && f < HAL_FMT_N ? k_fmt[f].h : 0; }

hal_fmt_t chmode_fmt_parse(const char *key)
{
    if (!key || !*key) return HAL_FMT_NONE;
    for (int f = 1; f < HAL_FMT_N; ++f)
        if (!strcasecmp(key, k_fmt[f].key)) return (hal_fmt_t)f;
    return HAL_FMT_NONE;
}

hal_fmt_t chmode_fmt_by_name(const char *name)
{
    if (!name || !*name) return HAL_FMT_NONE;
    for (int f = 1; f < HAL_FMT_N; ++f)
        if (!strcasecmp(name, k_fmt[f].name)) return (hal_fmt_t)f;
    return HAL_FMT_NONE;
}

hal_fmt_t chmode_fmt_by_size(unsigned w, unsigned h)
{
    /* NTSC's standard-definition frames: costed as PAL's. */
    if (h == 480) h = 576;
    for (int f = 1; f < HAL_FMT_N; ++f)
        if (k_fmt[f].w == w && k_fmt[f].h == h) return (hal_fmt_t)f;
    hal_fmt_t best = HAL_FMT_NONE;
    for (int f = 1; f < HAL_FMT_N; ++f)
        if (w >= k_fmt[f].w && h >= k_fmt[f].h &&
            (best == HAL_FMT_NONE || (uint64_t)k_fmt[f].w * k_fmt[f].h > (uint64_t)k_fmt[best].w * k_fmt[best].h))
            best = (hal_fmt_t)f;
    return best;
}

static uint64_t px(hal_fmt_t f) { return (uint64_t)chmode_fmt_w(f) * chmode_fmt_h(f); }

/* The pixels `ip` cameras put through the decoder, a picture each: their
 * sub-streams and one main stream of `main_px` (hal_mode.h HAL_SUB_W). */
static uint64_t ip_px(int ip, uint64_t main_px)
{
    return ip > 0 ? (uint64_t)(ip - 1) * HAL_SUB_W * HAL_SUB_H + main_px : 0;
}

const hal_mode_budget_t *chmode_budget(const hal_caps_t *caps, int max_total, hal_mode_budget_t *tmp)
{
    if (caps && caps->mode) return caps->mode;
    memset(tmp, 0, sizeof *tmp);
    tmp->ip_max = caps && caps->max_channels > 0 ? caps->max_channels : max_total;
    tmp->channels_max = tmp->ip_max;
    return tmp;
}

/* ---- rows ---------------------------------------------------------------------------- */

static void lower(char *s)
{
    for (; *s; ++s) *s = (char)tolower((unsigned char)*s);
}

void chmode_row_id(const chmode_row_t *r, char *out, size_t cap)
{
    char a[16] = "", b[16] = "";
    if (r->analog > 0) snprintf(a, sizeof a, "%dx%s", r->analog, chmode_fmt_key(r->afmt));
    if (r->ip > 0) snprintf(b, sizeof b, "%dxip%s", r->ip, chmode_fmt_key(r->ipfmt));
    snprintf(out, cap, "%s%s%s", a, a[0] && b[0] ? "+" : "", b);
    lower(out);
}

void chmode_row_name(const chmode_row_t *r, char *out, size_t cap)
{
    if (!r->analog && r->ipfmt == HAL_FMT_NONE) {
        snprintf(out, cap, "%d channel%s", r->ip, r->ip == 1 ? "" : "s");
        return;
    }
    char a[24] = "", b[24] = "";
    if (r->analog > 0) snprintf(a, sizeof a, "%dx%s", r->analog, chmode_fmt_name(r->afmt));
    if (r->ip > 0)
        snprintf(b, sizeof b, "%dxIP%s%s", r->ip, r->ipfmt ? " " : "", chmode_fmt_name(r->ipfmt));
    snprintf(out, cap, "%s%s%s", a, a[0] && b[0] ? " + " : "", b);
}

static int parse_part(const char *s, size_t len, chmode_row_t *r)
{
    char buf[24];
    if (!len || len >= sizeof buf) return -1;
    memcpy(buf, s, len);
    buf[len] = 0;
    char *x = strchr(buf, 'x');
    if (!x || x == buf) return -1;
    *x = 0;
    for (char *d = buf; *d; ++d)
        if (!isdigit((unsigned char)*d)) return -1;
    int n = atoi(buf);
    const char *key = x + 1;
    if (n <= 0 || n > CHMODE_SLOTS_MAX) return -1;
    if (!strncasecmp(key, "ip", 2)) {
        if (r->ip) return -1;
        r->ip = n;
        r->ipfmt = chmode_fmt_parse(key + 2);
        return key[2] && r->ipfmt == HAL_FMT_NONE ? -1 : 0;
    }
    if (r->analog) return -1;
    r->analog = n;
    r->afmt = chmode_fmt_parse(key);
    return r->afmt == HAL_FMT_NONE ? -1 : 0;
}

int chmode_row_parse(const char *id, chmode_row_t *r)
{
    memset(r, 0, sizeof *r);
    if (!id || !*id) return -1;
    const char *plus = strchr(id, '+');
    if (!plus) return parse_part(id, strlen(id), r);
    if (strchr(plus + 1, '+')) return -1;
    if (parse_part(id, (size_t)(plus - id), r) < 0 || parse_part(plus + 1, strlen(plus + 1), r) < 0) return -1;
    return r->analog && r->ip ? 0 : -1;
}

int chmode_row_eq(const chmode_row_t *a, const chmode_row_t *b)
{
    return a->analog == b->analog && a->ip == b->ip && (!a->analog || a->afmt == b->afmt) &&
           (!a->ip || a->ipfmt == b->ipfmt);
}

static int in_list(const int *l, int n, int v)
{
    for (int i = 0; i < n; ++i)
        if (l[i] == v) return 1;
    return 0;
}

#define WHY(...) (why ? snprintf(why, cap, __VA_ARGS__) : 0, -1)

static int zero_on(const chmode_zero_t *z) { return z && z->w && z->h && z->fps; }

int chmode_split(const hal_mode_budget_t *b, const chmode_row_t *r, unsigned mem_mb, unsigned *mmz_mb,
                 unsigned *os_mb)
{
    return chmode_split_zero(b, r, mem_mb, NULL, mmz_mb, os_mb);
}

int chmode_split_zero(const hal_mode_budget_t *b, const chmode_row_t *r, unsigned mem_mb, const chmode_zero_t *z,
                      unsigned *mmz_mb, unsigned *os_mb)
{
    /* Sub-streams and one main stream (ip_px); an unclassed IP camera (an
     * NVR's) is costed as a 1080P one. */
    uint64_t main_px = px(r->ipfmt != HAL_FMT_NONE ? r->ipfmt : HAL_FMT_1080P);
    uint64_t bytes = (uint64_t)r->analog * px(r->afmt) * b->mmz_analog_bpp + ip_px(r->ip, main_px) * b->mmz_ip_bpp;
    /* Without the platform's own figure the stream's encoder is costed
     * as an analog channel of its size. */
    if (zero_on(z)) bytes += (uint64_t)z->w * z->h * b->mmz_analog_bpp;
    uint64_t mmz = b->mmz_base_mb + (bytes + (1u << 20) - 1) / (1u << 20);
    if (b->mmz_kb) {
        hal_run_mode_t m = { r->analog, r->afmt, r->ip, r->ipfmt, 1, 0, 0, 0 };
        if (zero_on(z)) m.zero_w = z->w, m.zero_h = z->h, m.zero_fps = z->fps;
        mmz = (b->mmz_kb(&m) + 1023) / 1024;
    }
    unsigned step = b->mmz_step_mb ? b->mmz_step_mb : 1;
    mmz = (mmz + step - 1) / step * step;
    if (mmz_mb) *mmz_mb = (unsigned)mmz;
    unsigned mem = mem_mb ? mem_mb : b->mem_mb;
    if (os_mb) *os_mb = 0;
    if (!mem || mmz >= mem) return -1;
    if (os_mb) *os_mb = mem - (unsigned)mmz;
    return mem - mmz >= b->os_min_mb ? 0 : -1;
}

unsigned chmode_analog_fps(const hal_mode_budget_t *b, const chmode_row_t *r)
{
    if (!r->analog) return 0;
    /* the class's own rate where the decoder's ports carry it only slower */
    unsigned top = r->afmt > HAL_FMT_NONE && r->afmt < HAL_FMT_N && b->analog_fps[r->afmt] &&
                           b->analog_fps[r->afmt] < CHMODE_FPS
                       ? b->analog_fps[r->afmt]
                       : CHMODE_FPS;
    uint64_t load = (uint64_t)r->analog * px(r->afmt) * 5 / 4;   /* a frame a second, sub-streams with it */
    if (!load || !b->enc_px_s) return top;
    uint64_t fps = b->enc_px_s / load;
    if (fps >= top) return top;
    return fps >= CHMODE_FPS_MIN ? (unsigned)fps : 0;
}

void chmode_row_label(const hal_mode_budget_t *b, const chmode_row_t *r, char *out, size_t cap)
{
    chmode_row_name(r, out, cap);
    unsigned fps = b ? chmode_analog_fps(b, r) : 0;
    size_t len = strlen(out);
    if (fps && fps < CHMODE_FPS && len < cap) snprintf(out + len, cap - len, " at %u fps", fps);
}

int chmode_check(const hal_mode_budget_t *b, const chmode_row_t *r, unsigned mem_mb, int max_total, char *why,
                 size_t cap)
{
    return chmode_check_zero(b, r, mem_mb, max_total, NULL, why, cap);
}

int chmode_check_zero(const hal_mode_budget_t *b, const chmode_row_t *r, unsigned mem_mb, int max_total,
                      const chmode_zero_t *z, char *why, size_t cap)
{
    int total = r->analog + r->ip;
    if (r->analog < 0 || r->ip < 0 || total < 1) return WHY("no channel");
    if (r->analog) {
        int n = b->analog_inputs;
        if (!n) return WHY("this recorder has no analog inputs");
        /* Every input, never part of them: a DVR offers its channels. */
        if (r->analog != n) return WHY("all %d analog inputs, not %d", n, r->analog);
        if (r->afmt <= HAL_FMT_NONE || r->afmt >= HAL_FMT_N || !(b->analog_fmts & HAL_FMT_BIT(r->afmt)))
            return WHY("the inputs do not take %s", r->afmt > 0 && r->afmt < HAL_FMT_N ? chmode_fmt_name(r->afmt) : "that");
    } else if (r->afmt != HAL_FMT_NONE) {
        return WHY("a format without analog inputs");
    } else if (b->analog_inputs && r->ip < b->analog_inputs) {
        return WHY("at least %d channels, the analog inputs' count", b->analog_inputs);
    }
    if (r->ip) {
        int nvr = !b->analog_inputs;
        /* an NVR's own count too: its table's last row (nvr_counts) */
        if (nvr ? !in_list(k_nvr_counts, N_OF(k_nvr_counts), r->ip) && r->ip != b->channels_max
                : !in_list(k_ip_counts, N_OF(k_ip_counts), r->ip))
            return WHY("%s, not %d", nvr ? "1, 4, 8, 9, 16, 25, 32, 36 or 64 channels" : "1, 2, 4, 8, 16, 32, 36 or 64 IP cameras",
                       r->ip);
        if (r->ip > b->ip_max) return WHY("at most %d IP cameras", b->ip_max);
        if (b->ip_fmts && !nvr) {
            if (r->ipfmt <= HAL_FMT_NONE || r->ipfmt >= HAL_FMT_N || !(b->ip_fmts & HAL_FMT_BIT(r->ipfmt)))
                return WHY("IP cameras of a class this recorder offers");
        } else if (r->ipfmt != HAL_FMT_NONE) {
            return WHY("IP cameras without a class here");
        }
    } else if (r->ipfmt != HAL_FMT_NONE) {
        return WHY("a class without IP cameras");
    }
    if (r->analog && r->ip && !b->mixed) return WHY("analog inputs and IP cameras do not run together here");
    if (b->channels_max && total > b->channels_max) return WHY("at most %d channels", b->channels_max);
    if (max_total > 0 && total > max_total) return WHY("at most %d channels", max_total);
    unsigned fps = chmode_analog_fps(b, r);
    if (r->analog && !fps)
        return WHY("more than the encoder takes even at %d fps", CHMODE_FPS_MIN);
    uint64_t enc = (uint64_t)r->analog * px(r->afmt) * fps * 5 / 4;
    /* An NVR's encoder has nothing else to do (enc_px_s 0: not counted). */
    if (zero_on(z) && b->enc_px_s && enc + (uint64_t)z->w * z->h * z->fps > b->enc_px_s)
        return WHY("more than the encoder takes with the zero channel's stream");
    if (b->dec_px_s && r->ipfmt != HAL_FMT_NONE && ip_px(r->ip, px(r->ipfmt)) * CHMODE_FPS > b->dec_px_s)
        return WHY("more than the decoder takes");
    /* a hybrid row: its IP tiles' decoder sessions, and the scaler with the
     * analog inputs' live views beside them (every tile at the tick) */
    if (r->analog && r->ip && b->hy_slots > 0 && r->ip > b->hy_slots)
        return WHY("%d IP cameras need a decoder each, the decoder driver takes %d", r->ip, b->hy_slots);
    if (r->analog && r->ip && b->hy_scl_px_s) {
        uint64_t scl = (uint64_t)r->analog * px(r->afmt) * HAL_ANALOG_LIVE_HZ +
                       (uint64_t)r->ip * HAL_SUB_W * HAL_SUB_H * HAL_TICK_HZ;
        if (scl > b->hy_scl_px_s)
            return WHY("the scaler would take %u Mpx/s with the analog inputs' live views, it keeps up with about %u",
                       (unsigned)(scl / 1000000), (unsigned)(b->hy_scl_px_s / 1000000));
    }
    unsigned mmz = 0, os = 0, mem = mem_mb ? mem_mb : b->mem_mb;
    if (mem && chmode_split_zero(b, r, mem_mb, z, &mmz, &os) < 0)
        return WHY("needs %u MB of media memory%s, leaving Linux %u MB of %u", mmz,
                   zero_on(z) ? " with the zero channel's stream" : "", os, mem);
    return 0;
}

int chmode_zero_room(const hal_mode_budget_t *b, const chmode_row_t *r, unsigned mem_mb, unsigned mmz_now,
                     const chmode_zero_t *z, unsigned *mmz_mb, unsigned *os_mb, char *why, size_t cap)
{
    if (chmode_check_zero(b, r, mem_mb, 0, z, why, cap) < 0) return -1;
    unsigned mmz = 0, os = 0;
    /* an NVR's table has the encoder in every layout */
    if (b->split != HAL_SPLIT_MODE || !mmz_now || chmode_split_zero(b, r, mem_mb, z, &mmz, &os) < 0 || mmz <= mmz_now) return 0;
    if (mmz_mb) *mmz_mb = mmz;
    if (os_mb) *os_mb = os;
    if (why)
        snprintf(why, cap, "the memory split in force (%u MB of video memory) has no room for it: applying the mode "
                           "again (Operation -> Mode) sets %u MB of video memory and %u MB for Linux",
                 mmz_now, mmz, os);
    return 1;
}

unsigned long long chmode_cmdline_mem_kb(const char *cmdline)
{
    unsigned long long kb = 0;
    for (const char *p = cmdline; p && (p = strstr(p, "mem=")) != NULL; p += 4) {
        if (p != cmdline && p[-1] != ' ' && p[-1] != '\t') continue;      /* osmem=, a mmz=...mem= */
        char *e;
        unsigned long long v = strtoull(p + 4, &e, 0);
        if (e == p + 4) continue;
        switch (*e) {
        case 'G': case 'g': v <<= 20; break;
        case 'M': case 'm': v <<= 10; break;
        case 'K': case 'k': break;
        default: v >>= 10; break;           /* bytes */
        }
        kb = v;                             /* the kernel takes the last one */
    }
    return kb;
}

int chmode_auto_marker_parse(const char *s, unsigned *os_mb, unsigned *total_mb)
{
    unsigned o = 0, t = 0;
    char m1 = 0, m2 = 0, tail = 0;
    if (!s || sscanf(s, "%u%c/%u%c%c", &o, &m1, &t, &m2, &tail) != 4 || m1 != 'M' || m2 != 'M' || !o || o >= t)
        return -1;
    *os_mb = o;
    *total_mb = t;
    return 0;
}

chmode_auto_t chmode_auto_split(unsigned want_os_mb, unsigned total_mb, unsigned long long now_os_kb,
                                unsigned marker_os_mb, unsigned marker_total_mb, unsigned margin_mb)
{
    unsigned long long want = (unsigned long long)want_os_mb << 10, margin = (unsigned long long)(margin_mb ? margin_mb : 1) << 10;
    unsigned long long d = now_os_kb > want ? now_os_kb - want : want - now_os_kb;
    if (now_os_kb && d < margin) return CHMODE_AUTO_FITS;
    if (marker_os_mb == want_os_mb && marker_total_mb == total_mb) return CHMODE_AUTO_STUCK;
    return CHMODE_AUTO_SET;
}

int chmode_verified(const hal_mode_budget_t *b, const chmode_row_t *r)
{
    if (r->analog && (b->analog_partial & HAL_FMT_BIT(r->afmt))) return 0;
    char id[CHMODE_ID_MAX];
    chmode_row_id(r, id, sizeof id);
    for (const char *const *v = b->verified; v && *v; ++v)
        if (!strcasecmp(*v, id)) return 1;
    return 0;
}

typedef struct {
    const hal_mode_budget_t *b;
    unsigned mem;
    int      max_total;
    chmode_row_t *rows;
    int      n, max;
} cat_t;

static int fits(cat_t *c, const chmode_row_t *r) { return chmode_check(c->b, r, c->mem, c->max_total, NULL, 0) == 0; }

static void add(cat_t *c, const chmode_row_t *r)
{
    if (c->n >= c->max || !fits(c, r)) return;
    for (int i = 0; i < c->n; ++i)
        if (chmode_row_eq(&c->rows[i], r)) return;
    c->rows[c->n++] = *r;
}

/* The row with analog part `r` and the most IP cameras of class `cls` that fit. */
static void add_most_ip(cat_t *c, chmode_row_t r, hal_fmt_t cls)
{
    r.ipfmt = cls;
    for (int i = N_OF(k_ip_counts) - 1; i >= 0; --i) {
        r.ip = k_ip_counts[i];
        if (fits(c, &r)) {
            add(c, &r);
            return;
        }
    }
}

int chmode_catalogue(const hal_mode_budget_t *b, unsigned mem_mb, int max_total, chmode_row_t *rows, int max)
{
    cat_t c = { b, mem_mb, max_total, rows, 0, max };
    if (!b->analog_inputs) {
        for (int i = 0; i < N_OF(k_nvr_counts); ++i) add(&c, &(chmode_row_t){ 0, HAL_FMT_NONE, k_nvr_counts[i], HAL_FMT_NONE });
        return c.n;
    }
    hal_fmt_t cls[HAL_FMT_N];
    int ncls = 0;
    for (int f = 1; f < HAL_FMT_N; ++f)
        if (b->ip_fmts & HAL_FMT_BIT(f)) cls[ncls++] = (hal_fmt_t)f;
    if (!ncls) cls[ncls++] = HAL_FMT_NONE;
    for (int f = HAL_FMT_N - 1; f > HAL_FMT_NONE; --f) {
        if (!(b->analog_fmts & HAL_FMT_BIT(f))) continue;
        chmode_row_t r = { b->analog_inputs, (hal_fmt_t)f, 0, HAL_FMT_NONE };
        add(&c, &r);
        for (int i = 0; i < ncls; ++i) add_most_ip(&c, r, cls[i]);
    }
    for (int i = 0; i < ncls; ++i) add_most_ip(&c, (chmode_row_t){ 0, HAL_FMT_NONE, 0, HAL_FMT_NONE }, cls[i]);
    /* A row another beats on both counts, with the same formats, is no choice. */
    int n = 0;
    for (int i = 0; i < c.n; ++i) {
        const chmode_row_t *r = &rows[i];
        int beaten = 0;
        for (int j = 0; j < c.n && !beaten; ++j) {
            const chmode_row_t *s = &rows[j];
            beaten = j != i && s->afmt == r->afmt && s->ipfmt == r->ipfmt && s->analog >= r->analog && s->ip >= r->ip;
        }
        if (!beaten) rows[n++] = *r;
    }
    return n;
}

chmode_row_t chmode_default(const hal_mode_budget_t *b, int capture_cams, int max_total)
{
    chmode_row_t r = { 0, HAL_FMT_NONE, 0, HAL_FMT_NONE };
    if (b->analog_inputs > 0 && capture_cams > 0) {
        r.analog = b->analog_inputs;
        r.afmt = b->analog_fmt;
        for (int f = 1; r.afmt == HAL_FMT_NONE && f < HAL_FMT_N; ++f)
            if (b->analog_fmts & HAL_FMT_BIT(f)) r.afmt = (hal_fmt_t)f;
        return r;
    }
    r.ip = b->channels_max > 0 ? b->channels_max : max_total;
    if (b->ip_max > 0 && r.ip > b->ip_max) r.ip = b->ip_max;
    if (max_total > 0 && r.ip > max_total) r.ip = max_total;
    if (r.ip < 1) r.ip = 1;
    return r;
}

/* ---- renumbering ------------------------------------------------------------------- */

int chmode_renumber(const int *kind, const int *input, int n_old, int old_analog, const chmode_row_t *row,
                    chmode_plan_t *p)
{
    memset(p, 0, sizeof *p);
    if (n_old < 0 || n_old > CHMODE_SLOTS_MAX || row->analog > CHMODE_SLOTS_MAX ||
        row->analog + row->ip > CHMODE_SLOTS_MAX)
        return -1;
    p->n_old = n_old;
    for (int i = 0; i < CHMODE_SLOTS_MAX; ++i) {
        p->new_of_old[i] = CHMODE_GONE;
        p->from_analog[i] = -1;
    }
    /* Each analog input keeps its camera (its name, its recordings) while
     * the mode still has it. */
    for (int i = 0; i < n_old; ++i)
        if (kind[i] == CHMODE_SLOT_ANALOG && input[i] >= 0 && input[i] < row->analog && p->from_analog[input[i]] < 0) {
            p->from_analog[input[i]] = i;
            p->new_of_old[i] = input[i];
        }
    int ips[CHMODE_SLOTS_MAX], n = 0, shift = 1;
    for (int i = 0; i < n_old; ++i) {
        if (kind[i] != CHMODE_SLOT_IP) continue;
        ips[n++] = i;
        int rel = i - old_analog;
        if (rel < 0 || rel >= row->ip) shift = 0;
    }
    for (int j = 0; j < n; ++j) {
        int to = shift ? row->analog + ips[j] - old_analog : j < row->ip ? row->analog + j : CHMODE_GONE;
        p->new_of_old[ips[j]] = to;
        if (to == CHMODE_GONE) p->dropped[p->n_dropped++] = ips[j];
        else if (to != ips[j]) ++p->moved;
    }
    return 0;
}

/* ---- capabilities ------------------------------------------------------------------- */

unsigned chmode_caps(int analog) { return analog ? CHMODE_CAP_ANALOG : CHMODE_CAP_IP; }

const char *chmode_cap_key(int i)
{
    static const char *const k[CHMODE_CAPS] = { "analytics", "camset", "ptz", "talk", "camera_events",
                                                          "coax", "picture", "signal" };
    return i >= 0 && i < CHMODE_CAPS ? k[i] : NULL;
}

const char *chmode_cap_lack(unsigned cap)
{
    if (cap & CHMODE_CAP_ANALYTICS) return "no camera analytics";
    if (cap & CHMODE_CAP_CAMSET) return "no camera settings";
    if (cap & CHMODE_CAP_PTZ) return "no PTZ";
    if (cap & CHMODE_CAP_TALK) return "no talk";
    if (cap & CHMODE_CAP_CAM_EVENTS) return "no camera events";
    if (cap & CHMODE_CAP_COAX) return "no UTC control";
    if (cap & CHMODE_CAP_PICTURE) return "no picture adjustments";
    if (cap & CHMODE_CAP_SIGNAL) return "no signal kind to choose";
    return "";
}
