/* SPDX-License-Identifier: GPL-3.0-or-later */
/* cam_url.h — tests: a camera written the short way, as an older file's
 * URL (cam_addr_from_url), into its fields. */
#ifndef CAM_URL_H
#define CAM_URL_H

#include <stdio.h>
#include <string.h>

#include "cam_addr.h"

static inline cam_addr_t cam_url(const char *url)
{
    cam_addr_t a;
    memset(&a, 0, sizeof a);
    cam_addr_from_url(url, &a, NULL, 0);
    return a;
}

/* Camera `a` written the short way, password and all, for the checks;
 * "" for none. */
static inline const char *cam_s(const cam_addr_t *a)
{
    static char buf[4][700];
    static int n;
    char *o = buf[n++ & 3], cred[200] = "", port[8] = "";
    o[0] = 0;
    if (cam_is(a, "capture")) snprintf(o, 700, "capture:%d", a->channel);
    if (!a->protocol[0] || cam_is(a, "capture")) return o;
    if (a->user[0] || a->password[0])
        snprintf(cred, sizeof cred, "%s%s%s@", a->user, a->password[0] ? ":" : "", a->password);
    if (a->port) snprintf(port, sizeof port, ":%d", a->port);
    if (cam_is(a, "rtsp")) snprintf(o, 700, "rtsp://%s%s%s%s", cred, a->host, port, a->path);
    else
        snprintf(o, 700, "%s://%s%s%s/?ch=%d&stream=%s", a->protocol, cred, a->host, port, a->channel,
                 cam_stream_sub(a) ? (cam_is(a, "netip") ? "extra" : "sub") : "main");
    return o;
}

#endif /* CAM_URL_H */
