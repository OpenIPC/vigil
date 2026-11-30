/* SPDX-License-Identifier: GPL-3.0-or-later */
/* source.c — source registry and URL helpers (see source.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "source.h"

extern const source_ops_t source_rtsp_ops;
extern const source_ops_t source_netip_ops;
extern const source_ops_t source_dahua_ops;
extern const source_ops_t source_capture_ops;

static const source_ops_t *const g_sources[] = {
    &source_rtsp_ops,
    &source_netip_ops,
    &source_dahua_ops,
    &source_capture_ops,
};

const char *source_schemes(void)
{
    return "rtsp, netip, dahua, capture";
}

source_t *source_create(const char *url, int index)
{
    const char *colon = strchr(url, ':');
    if (!colon) return NULL;
    size_t sl = (size_t)(colon - url);
    for (size_t i = 0; i < sizeof g_sources / sizeof g_sources[0]; ++i) {
        const source_ops_t *ops = g_sources[i];
        if (strlen(ops->scheme) != sl || strncmp(url, ops->scheme, sl) != 0) continue;
        source_t *s = calloc(1, sizeof *s);
        if (!s) return NULL;
        s->ops = ops;
        s->index = index;
        snprintf(s->url, sizeof s->url, "%s", url);
        if (ops->create(s) < 0) {
            free(s);
            return NULL;
        }
        return s;
    }
    return NULL;
}

int source_sub_url(const char *url, char *out, size_t cap)
{
    const char *colon = strchr(url, ':');
    if (!colon) return -1;
    size_t sl = (size_t)(colon - url);
    for (size_t i = 0; i < sizeof g_sources / sizeof g_sources[0]; ++i) {
        const source_ops_t *ops = g_sources[i];
        if (strlen(ops->scheme) == sl && strncmp(url, ops->scheme, sl) == 0)
            return ops->sub_url ? ops->sub_url(url, out, cap) : -1;
    }
    return -1;
}

int source_title(const char *url, char *out, size_t cap, const volatile int *stop)
{
    if (cap) out[0] = 0;
    source_t *s = source_create(url, 0);
    if (!s) return -1;
    int rc = -1;
    if (s->ops->title) {
        s->stop = stop;
        rc = s->ops->title(s);
        if (rc == 0) snprintf(out, cap, "%s", s->title);
    }
    source_destroy(s);
    return rc;
}

void source_destroy(source_t *s)
{
    if (!s) return;
    s->ops->close(s);
    s->ops->destroy(s);
    free(s);
}

/* Keep a name to printable text that fits: control characters go, and
 * bytes that are not UTF-8 (GB2312 from old firmwares) become '?', so the
 * name can be drawn and saved into the YAML file. Cut on a character. */
void source_clean_name(const char *in, char *out, size_t cap)
{
    size_t k = 0;
    while (*in == ' ') ++in;
    for (const unsigned char *p = (const unsigned char *)in; *p && k + 1 < cap;) {
        size_t len = *p < 0x80 ? 1 : (*p & 0xE0) == 0xC0 ? 2 : (*p & 0xF0) == 0xE0 ? 3 : (*p & 0xF8) == 0xF0 ? 4 : 0;
        for (size_t i = 1; i < len; ++i)
            if ((p[i] & 0xC0) != 0x80) len = 0;
        if (len == 0) {
            out[k++] = '?';
            ++p;
            continue;
        }
        if (k + len >= cap) break;
        if (len > 1 || *p >= 0x20) {
            memcpy(out + k, p, len);
            k += len;
        }
        p += len;
    }
    while (k && out[k - 1] == ' ') --k;
    out[k] = 0;
}

int url_split(const char *url, const char *scheme, char *user, size_t ul,
              char *pass, size_t pl, char *host, size_t hl, int *port,
              const char **path)
{
    size_t sl = strlen(scheme);
    if (strncmp(url, scheme, sl) != 0 || strncmp(url + sl, "://", 3) != 0) return -1;
    const char *p = url + sl + 3;
    const char *slash = p + strcspn(p, "/?");
    const char *at = memchr(p, '@', (size_t)(slash - p));
    user[0] = pass[0] = 0;
    if (at) {
        const char *c = memchr(p, ':', (size_t)(at - p));
        size_t n = (size_t)((c ? c : at) - p);
        if (n >= ul) return -1;
        memcpy(user, p, n);
        user[n] = 0;
        if (c) {
            n = (size_t)(at - c - 1);
            if (n >= pl) return -1;
            memcpy(pass, c + 1, n);
            pass[n] = 0;
        }
        p = at + 1;
    }
    const char *c = memchr(p, ':', (size_t)(slash - p));
    size_t n = (size_t)((c ? c : slash) - p);
    if (n == 0 || n >= hl) return -1;
    memcpy(host, p, n);
    host[n] = 0;
    if (c) *port = atoi(c + 1);
    *path = slash;
    return 0;
}

int url_query(const char *path, const char *key, char *out, size_t cap)
{
    const char *q = strchr(path, '?');
    size_t kl = strlen(key);
    for (q = q ? q + 1 : NULL; q && *q; ) {
        const char *amp = q + strcspn(q, "&");
        if ((size_t)(amp - q) > kl && strncmp(q, key, kl) == 0 && q[kl] == '=') {
            size_t n = (size_t)(amp - q - kl - 1);
            if (n >= cap) n = cap - 1;
            memcpy(out, q + kl + 1, n);
            out[n] = 0;
            return 1;
        }
        q = *amp ? amp + 1 : amp;
    }
    return 0;
}
