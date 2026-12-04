/* SPDX-License-Identifier: GPL-3.0-or-later */
/* source.c — source registry and URL helpers (see source.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "source.h"

extern const source_ops_t source_rtsp_ops;
extern const source_ops_t source_netip_ops;
extern const source_ops_t source_dahua_ops;
extern const source_ops_t source_hik_ops;
extern const source_ops_t source_capture_ops;

static const source_ops_t *const g_sources[] = {
    &source_rtsp_ops,
    &source_netip_ops,
    &source_dahua_ops,
    &source_hik_ops,
    &source_capture_ops,
};

const char *source_schemes(void)
{
    return "rtsp, netip, dahua, hikvision, capture";
}

source_t *source_create(const cam_addr_t *a, int index)
{
    for (size_t i = 0; i < sizeof g_sources / sizeof g_sources[0]; ++i) {
        const source_ops_t *ops = g_sources[i];
        if (strcmp(a->protocol, ops->scheme) != 0) continue;
        source_t *s = calloc(1, sizeof *s);
        if (!s) return NULL;
        s->ops = ops;
        s->index = index;
        s->addr = *a;
        if (ops->create(s) < 0) {
            cam_addr_wipe(&s->addr);
            free(s);
            return NULL;
        }
        return s;
    }
    return NULL;
}

int source_title(const cam_addr_t *a, char *out, size_t cap, const volatile int *stop)
{
    if (cap) out[0] = 0;
    source_t *s = source_create(a, 0);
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
    cam_addr_wipe(&s->addr);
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
