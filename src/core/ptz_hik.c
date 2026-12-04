/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ptz_hik.c — PTZ over a Hikvision device's ISAPI (hik_isapi.h), each
 * command a request of its own on the device's HTTP port, logged in with
 * the camera's user and password:
 *
 *   GET    /ISAPI/PTZCtrl/channels/N/capabilities   PTZChanelCap (sic):
 *          ContinuousPanTiltSpace, ContinuousZoomSpace, maxPresetNum,
 *          maxPatrolNum
 *   PUT    /ISAPI/PTZCtrl/channels/N/continuous     PTZData pan, tilt,
 *          zoom (-100..100; all 0 stops)
 *   GET    /ISAPI/PTZCtrl/channels/N/presets        PTZPresetList
 *   PUT    /ISAPI/PTZCtrl/channels/N/presets/P/goto
 *   PUT    /ISAPI/PTZCtrl/channels/N/presets/P      PTZPreset id, presetName
 *   DELETE /ISAPI/PTZCtrl/channels/N/presets/P
 *   PUT    /ISAPI/PTZCtrl/channels/N/patrols/T/start (stop)
 *
 * N is the device's channel (a camera's 1; an NVR's IP channel, which the
 * NVR passes on to the camera behind it). A move runs until the stop:
 * nothing to repeat. Focus and iris are not driven (ISAPI has them under
 * the video input, not in PTZCtrl, and not on every model); a device
 * without the capabilities resource but with presets is taken as
 * pan/tilt/zoom with presets.
 *
 * Sources: Hikvision ISAPI ("PTZ Control"), the open clients that use it
 * (Home Assistant's hikvision integrations, hikvision-isapi clients on
 * GitHub). Not confirmed on a device yet.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hik_isapi.h"
#include "hik_proto.h"
#include "ptz.h"

#define CALL_MS 5000

typedef struct {
    hik_conn_t c;
    int        ch;                  /* 1-based device channel */
} hik_ptz_t;

static void *create(const ptz_camera_t *cam, const volatile int *quit, char *err, size_t cap)
{
    hik_ptz_t *h = calloc(1, sizeof *h);
    if (!h) return NULL;
    if (hik_conn_init(&h->c, &cam->addr, quit) < 0) {
        snprintf(err, cap, "not a usable camera address");
        free(h);
        return NULL;
    }
    h->ch = cam_is(&cam->addr, "hikvision") ? cam->addr.channel + 1 : 1;
    return h;
}

static void destroy(void *v)
{
    hik_ptz_t *h = v;
    hik_conn_wipe(&h->c);
    free(h);
}

/* A request without an answer to keep. */
static int call(hik_ptz_t *h, const char *method, const char *path, const char *body, char *err, size_t cap)
{
    snap_jpeg_t a;
    int st;
    hik_rc_t rc = hik_request(&h->c, method, path, body, CALL_MS, &a, &st, err, cap);
    snap_jpeg_free(&a);
    return rc == HIK_OK ? 0 : rc == HIK_ENOTSUP ? PTZ_ENOTSUP : -1;
}

static int list_presets(hik_ptz_t *h, ptz_preset_t *presets, int *n_presets, char *err, size_t cap)
{
    char path[96];
    snprintf(path, sizeof path, "/ISAPI/PTZCtrl/channels/%d/presets", h->ch);
    snap_jpeg_t a;
    int st;
    *n_presets = -1;
    hik_rc_t rc = hik_request(&h->c, "GET", path, NULL, CALL_MS, &a, &st, err, cap);
    if (rc != HIK_OK) {
        snap_jpeg_free(&a);
        return rc == HIK_ENOTSUP ? 0 : -1;
    }
    hik_preset_t p[PTZ_PRESETS_MAX];
    int n = hik_presets_parse((const char *)a.p, a.len, p, PTZ_PRESETS_MAX);
    snap_jpeg_free(&a);
    if (n < 0) return 0;
    for (int i = 0; i < n; ++i) {
        snprintf(presets[i].token, sizeof presets[i].token, "%d", p[i].id);
        snprintf(presets[i].name, sizeof presets[i].name, "%s", p[i].name);
    }
    *n_presets = n;
    return 0;
}

static int has(const char *xml, size_t len, const char *tag)
{
    char v[64];
    return disc_xml_text(xml, len, tag, v, sizeof v, NULL) == 0;
}

static int probe(void *v, unsigned *caps, int *tours, ptz_preset_t *presets, int *n_presets, char *err, size_t cap)
{
    hik_ptz_t *h = v;
    char path[96];
    snprintf(path, sizeof path, "/ISAPI/PTZCtrl/channels/%d/capabilities", h->ch);
    snap_jpeg_t a;
    int st;
    *n_presets = -1;
    *tours = 0;
    hik_rc_t rc = hik_request(&h->c, "GET", path, NULL, CALL_MS, &a, &st, err, cap);
    if (rc == HIK_OK) {
        const char *x = (const char *)a.p;
        size_t n = a.len;
        unsigned k = 0;
        if (has(x, n, "ContinuousPanTiltSpace") || has(x, n, "AbsolutePanTiltPositionSpace")) k |= PTZ_CAP_PAN_TILT;
        if (has(x, n, "ContinuousZoomSpace") || has(x, n, "AbsoluteZoomPositionSpace")) k |= PTZ_CAP_ZOOM;
        int np = 0, nt = 0;
        char t[16];
        if (disc_xml_text(x, n, "maxPresetNum", t, sizeof t, NULL) == 0) np = atoi(t);
        if (disc_xml_text(x, n, "maxPatrolNum", t, sizeof t, NULL) == 0) nt = atoi(t);
        snap_jpeg_free(&a);
        if (np > 0) k |= PTZ_CAP_PRESETS;
        if (nt > 0) {
            k |= PTZ_CAP_TOURS;
            *tours = nt < PTZ_TOURS_MAX ? nt : PTZ_TOURS_MAX;
        }
        if (!(k & (PTZ_CAP_PAN_TILT | PTZ_CAP_ZOOM))) {
            snprintf(err, cap, "the camera has no PTZ (it moves on no axis)");
            return 1;
        }
        *caps = k;
        return k & PTZ_CAP_PRESETS ? list_presets(h, presets, n_presets, err, cap) : 0;
    }
    snap_jpeg_free(&a);
    if (rc != HIK_ENOTSUP) return -1;
    /* No capabilities resource: a preset list means a PTZ. */
    if (list_presets(h, presets, n_presets, err, cap) < 0) return -1;
    if (*n_presets < 0) {
        snprintf(err, cap, "the camera has no PTZ (no PTZCtrl on channel %d)", h->ch);
        return 1;
    }
    *caps = PTZ_CAP_PAN_TILT | PTZ_CAP_ZOOM | PTZ_CAP_PRESETS;
    return 0;
}

static int pct(double v)
{
    int p = (int)(v * 100.0 + (v < 0 ? -0.5 : 0.5));
    return p < -100 ? -100 : p > 100 ? 100 : p;
}

static int motion(void *v, const double from[PTZ_AXES], const double to[PTZ_AXES], char *err, size_t cap)
{
    hik_ptz_t *h = v;
    (void)from;
    char path[96], body[256];
    snprintf(path, sizeof path, "/ISAPI/PTZCtrl/channels/%d/continuous", h->ch);
    if (!hik_ptz_data(body, sizeof body, pct(to[PTZ_AX_PAN]), pct(to[PTZ_AX_TILT]), pct(to[PTZ_AX_ZOOM]))) return -1;
    if ((to[PTZ_AX_FOCUS] != 0 || to[PTZ_AX_IRIS] != 0) && !to[PTZ_AX_PAN] && !to[PTZ_AX_TILT] && !to[PTZ_AX_ZOOM]) {
        snprintf(err, cap, "focus and iris are not driven over ISAPI here");
        return PTZ_ENOTSUP;
    }
    return call(h, "PUT", path, body, err, cap);
}

static int preset(void *v, int op, const char *token, const char *name, char *out, size_t ocap, char *err,
                  size_t cap)
{
    hik_ptz_t *h = v;
    char *end;
    long num = strtol(token, &end, 10);
    if (!token[0] || *end || num < 1 || num > 255) {
        snprintf(err, cap, "a Hikvision preset is a number 1..255");
        return -1;
    }
    snprintf(out, ocap, "%ld", num);
    char path[112], body[512];
    if (op == PTZ_PRESET_GOTO) {
        snprintf(path, sizeof path, "/ISAPI/PTZCtrl/channels/%d/presets/%ld/goto", h->ch, num);
        return call(h, "PUT", path, NULL, err, cap);
    }
    snprintf(path, sizeof path, "/ISAPI/PTZCtrl/channels/%d/presets/%ld", h->ch, num);
    if (op == PTZ_PRESET_REMOVE) return call(h, "DELETE", path, NULL, err, cap);
    char nm[PTZ_NAME_LEN];
    snprintf(nm, sizeof nm, "%s", name && *name ? name : "");
    if (!nm[0]) snprintf(nm, sizeof nm, "Preset %ld", num);
    if (!hik_ptz_preset_xml(body, sizeof body, (int)num, nm)) return -1;
    return call(h, "PUT", path, body, err, cap);
}

static int presets(void *v, ptz_preset_t *list, int *n, char *err, size_t cap)
{
    return list_presets(v, list, n, err, cap);
}

static int tour(void *v, int t, int start, char *err, size_t cap)
{
    hik_ptz_t *h = v;
    char path[112];
    snprintf(path, sizeof path, "/ISAPI/PTZCtrl/channels/%d/patrols/%d/%s", h->ch, t, start ? "start" : "stop");
    return call(h, "PUT", path, NULL, err, cap);
}

const ptz_drv_t ptz_drv_hik = {
    .name = "hikvision",
    .create = create,
    .destroy = destroy,
    .probe = probe,
    .motion = motion,
    .preset = preset,
    .presets = presets,
    .tour = tour,
};
