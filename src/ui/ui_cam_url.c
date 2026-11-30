/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_cam_url.c — a camera's URLs read back into the fields of the window
 * it is added and edited in (Channels -> Manual add, ui_channels.c).
 *
 * The window builds the URLs (discovery.c, disc_manual_urls):
 *
 *   NETIP    netip://user:pass@host:port/?ch=N-1&stream=main, the
 *            sub-stream derived (sub_url "", or the same with stream=extra)
 *   Dahua    rtsp://user:pass@host:port/cam/realmonitor?channel=N&subtype=0,
 *            and subtype=1 the sub-stream
 *   Dahua's own protocol
 *            dahua://user:pass@host:port/?ch=N-1&stream=main, the
 *            sub-stream derived (sub_url "", or the same with stream=sub)
 *   ONVIF    the stream URIs the device gives, with onvif_url
 *            http://host:port/onvif/device_service on the same host
 *   RTSP     rtsp://[user:pass@]host:port + a path, each stream
 *
 * Read back here from what the model shows (the password as "***"), they
 * are those fields again (UI_URL_EXACT). An rtsp:// URL the fields cannot
 * hold (an '@' past the host, characters a user or password field takes
 * nowhere) is Generic RTSP with the whole URL as the main stream's path
 * (UI_URL_WHOLE), which the window keeps as it is. What is none of these
 * (capture:N, a NETIP URL with other parameters or a sub-stream of its
 * own, an IPv6 host, another scheme) is UI_URL_NONE: the camera form
 * edits it. */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "ui_app.h"

typedef struct {
    char        user[64], pass[64], host[128];
    int         port;               /* 0: none in the URL */
    int         creds;              /* "user[:pass]@" there */
    const char *rest;               /* after host[:port]: the path and query */
} parts_t;

/* What a user or password field takes (discovery's disc_cred_ok). */
static int cred_ok(const char *s, size_t n, int is_user)
{
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)s[i];
        if (c <= 0x20 || c == 0x7f || strchr("@/?#\"\\", c) || (is_user && c == ':')) return 0;
    }
    return 1;
}

/* What the Address field takes (discovery's host_ok). */
static int host_ok(const char *h)
{
    if (!*h || *h == '-' || *h == '.') return 0;
    for (const char *p = h; *p; ++p)
        if (!(isalnum((unsigned char)*p) || *p == '-' || *p == '.' || *p == '_')) return 0;
    return 1;
}

static int copy(char *out, size_t cap, const char *s, size_t n)
{
    if (n >= cap) return -1;
    memcpy(out, s, n);
    out[n] = 0;
    return 0;
}

/* "scheme://[user[:pass]@]host[:port]rest"; `strict`: as the fields hold
 * it (no '@' past the host, a user and password they take). 0 or -1. */
static int split(const char *url, const char *scheme, int strict, parts_t *p)
{
    memset(p, 0, sizeof *p);
    size_t sl = strlen(scheme);
    if (!url || strncasecmp(url, scheme, sl) || strncmp(url + sl, "://", 3)) return -1;
    const char *a = url + sl + 3, *end = a + strcspn(a, "/?#"), *at = NULL;
    for (const char *q = a; q < end; ++q)
        if (*q == '@') at = q;
    if (strict && strchr(end, '@')) return -1;
    if (at) {
        const char *colon = memchr(a, ':', (size_t)(at - a));
        size_t un = colon ? (size_t)(colon - a) : (size_t)(at - a);
        if (strict && (!cred_ok(a, un, 1) || (colon && !cred_ok(colon + 1, (size_t)(at - colon - 1), 0))))
            return -1;
        if (copy(p->user, sizeof p->user, a, un) < 0 ||
            (colon && copy(p->pass, sizeof p->pass, colon + 1, (size_t)(at - colon - 1)) < 0))
            return -1;
        p->creds = 1;
        a = at + 1;
    }
    const char *colon = memchr(a, ':', (size_t)(end - a));
    if (copy(p->host, sizeof p->host, a, colon ? (size_t)(colon - a) : (size_t)(end - a)) < 0 ||
        !host_ok(p->host))
        return -1;
    if (colon) {
        const char *d = colon + 1;
        if (d == end || (size_t)(end - d) > 5) return -1;
        for (const char *q = d; q < end; ++q)
            if (!isdigit((unsigned char)*q)) return -1;
        p->port = atoi(d);
        if (p->port < 1 || p->port > 65535) return -1;
    }
    p->rest = end;
    return 0;
}

static int same_dev(const parts_t *a, const parts_t *b, int def_port)
{
    return !strcmp(a->user, b->user) && !strcmp(a->pass, b->pass) && !strcasecmp(a->host, b->host) &&
           (a->port ? a->port : def_port) == (b->port ? b->port : def_port);
}

/* NETIP's "/?ch=N&stream=main|extra" (either, or neither), Dahua's the
 * same with "sub" (`sub_word`); -1 for anything more. */
static int ch_query(const char *rest, const char *sub_word, int *ch, int *extra)
{
    size_t sw = strlen(sub_word);
    *ch = 0;
    *extra = 0;
    if (*rest == '/') ++rest;
    if (!*rest) return 0;
    if (*rest++ != '?' || strchr(rest, '#')) return -1;
    while (*rest) {
        size_t n = strcspn(rest, "&");
        if (n > 3 && !strncmp(rest, "ch=", 3)) {
            for (size_t i = 3; i < n; ++i)
                if (!isdigit((unsigned char)rest[i])) return -1;
            if (n > 6) return -1;
            *ch = atoi(rest + 3);
        } else if (n == 11 && !strncmp(rest, "stream=main", 11)) {
            *extra = 0;
        } else if (n == 7 + sw && !strncmp(rest, "stream=", 7) && !strncmp(rest + 7, sub_word, sw)) {
            *extra = 1;
        } else {
            return -1;
        }
        rest += n;
        if (*rest == '&') ++rest;
    }
    return 0;
}

/* Dahua's "/cam/realmonitor?channel=N&subtype=S": N, or -1. */
static int dahua_channel(const char *rest, int subtype)
{
    static const char head[] = "/cam/realmonitor?channel=";
    if (strncmp(rest, head, sizeof head - 1)) return -1;
    const char *d = rest + sizeof head - 1;
    char *end;
    long n = strtol(d, &end, 10);
    char tail[16];
    snprintf(tail, sizeof tail, "&subtype=%d", subtype);
    if (end == d || !isdigit((unsigned char)*d) || n < 1 || n > 256 || strcmp(end, tail)) return -1;
    return (int)n;
}

static void fill(ui_manual_t *m, ui_manual_kind_t kind, const parts_t *p, int def_port)
{
    m->kind = kind;
    snprintf(m->host, sizeof m->host, "%s", p->host);
    m->port = p->port ? p->port : def_port;
    snprintf(m->user, sizeof m->user, "%s", p->user);
    snprintf(m->pass, sizeof m->pass, "%s", p->pass);
    m->dev_channel = 1;
}

ui_url_fit_t ui_manual_from_url(const char *url, const char *sub_url, const char *onvif_url, ui_manual_t *m)
{
    memset(m, 0, sizeof *m);
    if (!sub_url) sub_url = "";
    parts_t p, s;
    if (!url || !*url) return UI_URL_NONE;

    if (!strncasecmp(url, "netip://", 8)) {
        int ch, extra, sch, sextra;
        if (split(url, "netip", 1, &p) < 0 || ch_query(p.rest, "extra", &ch, &extra) < 0 || extra) return UI_URL_NONE;
        /* Its sub-stream is derived; one of its own the window cannot show. */
        if (*sub_url && (split(sub_url, "netip", 1, &s) < 0 || ch_query(s.rest, "extra", &sch, &sextra) < 0 ||
                         !sextra || sch != ch || !same_dev(&p, &s, 34567)))
            return UI_URL_NONE;
        fill(m, UI_MANUAL_NETIP, &p, 34567);
        m->dev_channel = ch + 1;
        return UI_URL_EXACT;
    }
    if (!strncasecmp(url, "dahua://", 8)) {
        int ch, sub, sch, ssub;
        if (split(url, "dahua", 1, &p) < 0 || ch_query(p.rest, "sub", &ch, &sub) < 0 || sub) return UI_URL_NONE;
        if (*sub_url && (split(sub_url, "dahua", 1, &s) < 0 || ch_query(s.rest, "sub", &sch, &ssub) < 0 ||
                         !ssub || sch != ch || !same_dev(&p, &s, 37777)))
            return UI_URL_NONE;
        fill(m, UI_MANUAL_DAHUA_TCP, &p, 37777);
        m->dev_channel = ch + 1;
        return UI_URL_EXACT;
    }
    if (strncasecmp(url, "rtsp://", 7)) return UI_URL_NONE;       /* capture:N, ... */

    if (split(url, "rtsp", 1, &p) == 0 && !strpbrk(p.rest, " \"\t\r\n")) {
        int dch = dahua_channel(p.rest, 0);
        if (dch > 0 && split(sub_url, "rtsp", 1, &s) == 0 && same_dev(&p, &s, 554) &&
            dahua_channel(s.rest, 1) == dch) {
            fill(m, UI_MANUAL_DAHUA, &p, 554);
            m->dev_channel = dch;
            return UI_URL_EXACT;
        }
        /* The paths in any case: Generic RTSP shows them. */
        ui_url_fit_t fit = UI_URL_EXACT;
        snprintf(m->main_path, sizeof m->main_path, "%s", *p.rest ? p.rest : "/");
        if (!*sub_url) {
            m->sub_path[0] = 0;
        } else if (split(sub_url, "rtsp", 1, &s) == 0 && same_dev(&p, &s, 554) && !strpbrk(s.rest, " \"\t\r\n")) {
            snprintf(m->sub_path, sizeof m->sub_path, "%s", *s.rest ? s.rest : "/");
        } else if (strlen(sub_url) < sizeof m->sub_path) {
            snprintf(m->sub_path, sizeof m->sub_path, "%s", sub_url);
            fit = UI_URL_WHOLE;
        } else {
            return UI_URL_NONE;
        }
        /* An ONVIF device service on its host: added over ONVIF (or found
         * so), its streams asked from the device again on a change. */
        parts_t o;
        if (onvif_url && split(onvif_url, "http", 0, &o) == 0 && !o.creds && !strcasecmp(o.host, p.host)) {
            fill(m, UI_MANUAL_ONVIF, &p, 80);
            m->port = o.port ? o.port : 80;
        } else {
            fill(m, UI_MANUAL_RTSP, &p, 554);
        }
        return fit;
    }

    /* Kept whole: the fields have its host and port only. */
    if (split(url, "rtsp", 0, &p) < 0 || strlen(url) >= sizeof m->main_path || strlen(sub_url) >= sizeof m->sub_path)
        return UI_URL_NONE;
    m->kind = UI_MANUAL_RTSP;
    snprintf(m->host, sizeof m->host, "%s", p.host);
    m->port = p.port ? p.port : 554;
    m->dev_channel = 1;
    snprintf(m->main_path, sizeof m->main_path, "%s", url);
    snprintf(m->sub_path, sizeof m->sub_path, "%s", sub_url);
    return UI_URL_WHOLE;
}
