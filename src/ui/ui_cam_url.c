/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_cam_url.c — a camera's settings read back into the fields of the
 * window it is added and edited in (Channels -> Manual add, ui_channels.c).
 *
 * The window makes a camera of them (discovery.c, disc_manual_addr):
 *
 *   NETIP    protocol netip, channel N-1, stream main (sub-stream derived)
 *   Dahua's own protocol
 *            protocol dahua, channel N-1, stream main (sub-stream derived)
 *   Hikvision
 *            protocol hikvision, channel N-1, stream main (sub-stream derived)
 *   ONVIF    the stream the device gives (protocol rtsp), its device
 *            service on the same host (onvif_path /onvif/device_service)
 *   RTSP     protocol rtsp, the paths as typed or a maker's (a template)
 *   HLS      protocol hls (http) or hlss (https), the address typed in
 *            its host, port and path
 *
 * Read back here from what the model shows (the password as "***", which
 * the window keeps as "the stored one"), they are those fields again:
 * 0. A connection the window has no fields for (a local input) is -1: it
 * shows the rest. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "ui_app.h"

/* The makers' RTSP paths, as their manuals give them: "{n}" the device's
 * channel from 1, "{nn}" the same in two digits. The web's are the same
 * (channels.js, TEMPLATES). */
static const ui_rtsp_tpl_t k_tpl[] = {
    { "Axis", "/axis-media/media.amp", "/axis-media/media.amp?resolution=640x360" },
    { "Dahua", "/cam/realmonitor?channel={n}&subtype=0", "/cam/realmonitor?channel={n}&subtype=1" },
    { "Foscam", "/videoMain", "/videoSub" },
    { "Hikvision", "/Streaming/Channels/{n}01", "/Streaming/Channels/{n}02" },
    { "Milesight", "/main", "/sub" },
    { "OpenIPC", "/stream=0", "/stream=1" },
    { "Reolink", "/Preview_{nn}_main", "/Preview_{nn}_sub" },
    { "TP-Link", "/stream1", "/stream2" },
    { "Uniview", "/media/video1", "/media/video2" },
    { "Uniview NVR", "/unicast/c{n}/s0/live", "/unicast/c{n}/s1/live" },
};
#define N_TPL ((int)(sizeof k_tpl / sizeof k_tpl[0]))
#define TPL_DAHUA 1

const ui_rtsp_tpl_t *ui_rtsp_tpl(int i) { return i >= 0 && i < N_TPL ? &k_tpl[i] : NULL; }

int ui_rtsp_tpl_channels(int i) { return i >= 0 && i < N_TPL && strchr(k_tpl[i].main, '{') != NULL; }

void ui_rtsp_tpl_path(const char *tpl, int ch, char *out, size_t cap)
{
    const char *b = strchr(tpl, '{'), *e = b ? strchr(b, '}') : NULL;
    if (!e) snprintf(out, cap, "%s", tpl);
    else snprintf(out, cap, "%.*s%0*d%s", (int)(b - tpl), tpl, (int)(e - b - 1), ch, e + 1);
}

int ui_rtsp_tpl_find(const char *main_path, const char *sub_path, int *ch)
{
    char p[256];
    for (int i = 0; i < N_TPL; ++i)
        for (int n = 1; n <= (ui_rtsp_tpl_channels(i) ? 256 : 1); ++n) {
            ui_rtsp_tpl_path(k_tpl[i].main, n, p, sizeof p);
            if (strcmp(p, main_path)) continue;
            ui_rtsp_tpl_path(k_tpl[i].sub, n, p, sizeof p);
            if (strcmp(p, sub_path)) continue;
            if (ch) *ch = n;
            return i;
        }
    return -1;
}

int ui_manual_from_fields(const ui_cam_fields_t *f, ui_manual_t *m)
{
    memset(m, 0, sizeof *m);
    snprintf(m->host, sizeof m->host, "%s", f->host);
    snprintf(m->user, sizeof m->user, "%s", f->user);
    snprintf(m->pass, sizeof m->pass, "%s", f->pass);
    m->dev_channel = 1;
    if (!strcmp(f->protocol, "netip") || !strcmp(f->protocol, "dahua") || !strcmp(f->protocol, "hikvision")) {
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
    /* The paths in any case: RTSP shows them. */
    snprintf(m->main_path, sizeof m->main_path, "%s", f->path[0] ? f->path : "/");
    snprintf(m->sub_path, sizeof m->sub_path, "%s", f->sub_path);
    /* Its ONVIF device service: added over ONVIF (or found so), its
     * streams asked from the device again on a change. */
    int dahua = ui_rtsp_tpl_find(m->main_path, m->sub_path, NULL) == TPL_DAHUA;   /* by its paths, whatever its ONVIF */
    if (!dahua && (f->onvif_path[0] || f->onvif_port)) {
        m->kind = UI_MANUAL_ONVIF;
        m->port = f->onvif_port > 0 ? f->onvif_port : 80;
        m->dev_channel = f->channel + 1;          /* the device's channel it was added as */
    } else {
        m->kind = UI_MANUAL_RTSP;
    }
    return 0;
}
