/* SPDX-License-Identifier: GPL-3.0-or-later */
/* source.c — source registry and URL helpers (see source.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "schema.h"
#include "source.h"

extern const source_ops_t source_rtsp_ops;
extern const source_ops_t source_netip_ops;
extern const source_ops_t source_dahua_ops;
extern const source_ops_t source_hik_ops;
extern const source_ops_t source_capture_ops;
extern const source_ops_t source_rtmp_ops;
extern const source_ops_t source_rtmps_ops;
extern const source_ops_t source_hls_ops;
extern const source_ops_t source_hlss_ops;

static const source_ops_t *const g_sources[] = {
    &source_rtsp_ops,
    &source_netip_ops,
    &source_dahua_ops,
    &source_hik_ops,
    &source_rtmp_ops,
    &source_rtmps_ops,
    &source_hls_ops,
    &source_hlss_ops,
    &source_capture_ops,
};

const char *source_schemes(void)
{
    return "rtsp, netip, dahua, hikvision, rtmp, rtmps, hls, hlss, capture";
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

int source_keyframe_tick(source_t *s, int64_t now_ms)
{
    int due = key_req_due(&s->key, now_ms);
    if (due != 1) return due;
    int rc = s->ops->keyframe ? s->ops->keyframe(s) : -1;
    if (rc < 0) key_req_refused(&s->key);
    else if (rc > 0) key_req_unsent(&s->key);
    return due;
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
    schema_clean_text(in, out, cap);
}
