/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_cam_url.c — a camera's settings read back into the fields of the
 * window it is added and edited in (Channels -> Manual add, ui_channels.c).
 *
 * The window makes a camera of them (discovery.c, disc_manual_addr):
 *
 *   NETIP    protocol netip, channel N-1, stream main (sub-stream derived)
 *   Dahua    protocol rtsp, path /cam/realmonitor?channel=N&subtype=0,
 *            sub_path the same with subtype=1
 *   Dahua's own protocol
 *            protocol dahua, channel N-1, stream main (sub-stream derived)
 *   Hikvision
 *            protocol hikvision, channel N-1, stream main (sub-stream derived)
 *   ONVIF    the stream the device gives (protocol rtsp), its device
 *            service on the same host (onvif_path /onvif/device_service)
 *   RTSP     protocol rtsp, the paths as typed
 *   HLS      protocol hls (http) or hlss (https), the address typed in
 *            its host, port and path
 *
 * Read back here from what the model shows (the password as "***", which
 * the window keeps as "the stored one"), they are those fields again:
 * 0. What the window cannot show (capture, a NETIP or Dahua camera whose
 * main stream is its sub-stream) is -1: the camera form edits it. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "ui_app.h"

/* Dahua's "/cam/realmonitor?channel=N&subtype=S": N, or -1. */
static int dahua_channel(const char *path, int subtype)
{
    static const char head[] = "/cam/realmonitor?channel=";
    if (strncmp(path, head, sizeof head - 1)) return -1;
    const char *d = path + sizeof head - 1;
    char *end;
    long n = strtol(d, &end, 10);
    char tail[16];
    snprintf(tail, sizeof tail, "&subtype=%d", subtype);
    if (end == d || *d < '0' || *d > '9' || n < 1 || n > 256 || strcmp(end, tail)) return -1;
    return (int)n;
}

int ui_manual_from_fields(const ui_cam_fields_t *f, ui_manual_t *m)
{
    memset(m, 0, sizeof *m);
    if (!f->host[0]) return -1;
    snprintf(m->host, sizeof m->host, "%s", f->host);
    snprintf(m->user, sizeof m->user, "%s", f->user);
    snprintf(m->pass, sizeof m->pass, "%s", f->pass);
    m->dev_channel = 1;
    int sub_main = f->stream[0] == 's';
    if (!strcmp(f->protocol, "netip") || !strcmp(f->protocol, "dahua") || !strcmp(f->protocol, "hikvision")) {
        /* Its sub-stream as its main one: the window has no field for it. */
        if (sub_main) return -1;
        int netip = !strcmp(f->protocol, "netip"), hik = !strcmp(f->protocol, "hikvision");
        m->kind = netip ? UI_MANUAL_NETIP : hik ? UI_MANUAL_HIK : UI_MANUAL_DAHUA_TCP;
        m->port = f->port > 0 ? f->port : netip ? 34567 : hik ? 554 : 37777;
        m->dev_channel = f->channel + 1;
        if (!netip) snprintf(m->transport, sizeof m->transport, "%s", f->transport[0] ? f->transport : "auto");
        return 0;
    }
    if (!strcmp(f->protocol, "rtmp") || !strcmp(f->protocol, "rtmps")) {
        m->kind = !strcmp(f->protocol, "rtmp") ? UI_MANUAL_RTMP : UI_MANUAL_RTMPS;
        m->port = f->port > 0 ? f->port : m->kind == UI_MANUAL_RTMP ? 1935 : 443;
        snprintf(m->main_path, sizeof m->main_path, "%s", f->path[0] ? f->path : "/");
        snprintf(m->sub_path, sizeof m->sub_path, "%s", f->sub_path);
        return 0;
    }
    if (!strcmp(f->protocol, "hls") || !strcmp(f->protocol, "hlss")) {
        int tls = f->protocol[3] == 's', port = f->port > 0 ? f->port : tls ? 443 : 80;
        char at[8] = "";
        if (port != (tls ? 443 : 80)) snprintf(at, sizeof at, ":%d", port);
        m->kind = UI_MANUAL_HLS;
        m->port = port;
        int n = snprintf(m->main_path, sizeof m->main_path, "%s://%s%s%s%s", tls ? "https" : "http", f->host, at,
                         f->path[0] == '/' ? "" : "/", f->path);
        return n > 0 && (size_t)n < sizeof m->main_path ? 0 : -1;
    }
    if (strcmp(f->protocol, "rtsp")) return -1;                 /* capture, ... */
    m->port = f->port > 0 ? f->port : 554;
    int dch = dahua_channel(f->path, 0);
    if (dch > 0 && dahua_channel(f->sub_path, 1) == dch) {
        m->kind = UI_MANUAL_DAHUA;
        m->dev_channel = dch;
        return 0;
    }
    /* The paths in any case: Generic RTSP shows them. */
    snprintf(m->main_path, sizeof m->main_path, "%s", f->path[0] ? f->path : "/");
    snprintf(m->sub_path, sizeof m->sub_path, "%s", f->sub_path);
    /* Its ONVIF device service: added over ONVIF (or found so), its
     * streams asked from the device again on a change. */
    if (f->onvif_path[0] || f->onvif_port) {
        m->kind = UI_MANUAL_ONVIF;
        m->port = f->onvif_port > 0 ? f->onvif_port : 80;
        m->dev_channel = f->channel + 1;          /* the device's channel it was added as */
    } else {
        m->kind = UI_MANUAL_RTSP;
    }
    return 0;
}
