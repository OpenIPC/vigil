/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ptz_dahua.c — PTZ over Dahua's private protocol (TCP 37777), on a
 * connection of its own logged in with the camera URL's user and password
 * (the stream's are the channel threads'), JSON-RPC over it (dahua_ctl.h):
 *
 *   ptz.factory.instance {"channel":N}       an instance for the channel, on
 *                                            the devices that have them [B];
 *                                            the calls below then carry it
 *                                            as "object" (else none)
 *   ptz.getCurrentProtocolCaps {"channel":N} -> params.caps: Pan, Tile (sic;
 *                                            or Tilt), Zoom, Focus, Iris,
 *                                            Preset, Tour [B][D]
 *   ptz.getPresets {"channel":N}             -> params.presets [{Index, Name}] [D]
 *   ptz.start / ptz.stop {"channel":N, "code":C, "arg1", "arg2", "arg3"}
 *       C: Up, Down, Left, Right, LeftUp, RightUp, LeftDown, RightDown
 *          (arg2 the speed 1..8, a diagonal's arg1 too), ZoomTele/ZoomWide,
 *          FocusNear/FocusFar, IrisLarge/IrisSmall (arg2 the speed); a move
 *          runs from start until stop with the same code. GotoPreset,
 *          SetPreset, ClearPreset (arg2 the number), StartTour, StopTour
 *          (arg1 the number) are a start alone [D][H].
 *
 * Sources ([B], [D], [H]) as in dahua_proto.h: BetterNVR's ptzCaps,
 * python-dhip's ptz_* (checked on a live camera over DHIP, which carries
 * the same JSON-RPC), Dahua's HTTP API ptz.cgi codes and arguments.
 * Not confirmed on a camera yet: the tours' argument. A preset's name is
 * the camera's where it gives one; a rename is kept by vigild (ptz.c).
 */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cJSON.h"
#include "dahua_ctl.h"
#include "dahua_proto.h"
#include "ptz.h"

#define IDLE_CLOSE_MS 60000
#define CALL_SECS     5

typedef struct {
    dahua_ctl_t c;
    long        object;                     /* the ptz instance; 0 none */
    int         instanced;                  /* asked on this connection */
} dahua_ptz_t;

static void hangup(void *v)
{
    dahua_ptz_t *d = v;
    dahua_ctl_hangup(&d->c);
    d->instanced = 0;
    d->object = 0;
}

/* Logged in, with the channel's instance asked for once per connection. */
static int ready(dahua_ptz_t *d, char *err, size_t cap)
{
    if (d->c.fd < 0) d->instanced = 0;
    if (dahua_ctl_login(&d->c, NULL, NULL, err, cap) < 0) return -1;
    if (d->instanced) return 0;
    d->instanced = 1;
    char p[48], e[96];
    snprintf(p, sizeof p, "{\"channel\":%d}", d->c.channel);
    cJSON *r = dahua_ctl_rpc(&d->c, "ptz.factory.instance", p, 0, CALL_SECS, NULL, e, sizeof e);
    const cJSON *res = cJSON_GetObjectItemCaseSensitive(r, "result");
    d->object = cJSON_IsNumber(res) ? (long)res->valuedouble : 0;
    cJSON_Delete(r);
    if (d->c.fd < 0) {
        snprintf(err, cap, "%s", e);
        return -1;
    }
    return 0;
}

/* A call, tried once more on a new connection when the old one had gone.
 * The answer, or NULL with `err` (*code the device's refusal, 0 none). */
static cJSON *call(dahua_ptz_t *d, const char *method, const char *params, int *code, char *err, size_t cap)
{
    for (int attempt = 0; attempt < 2; ++attempt) {
        int fresh = d->c.fd < 0;
        if (ready(d, err, cap) < 0) return NULL;
        cJSON *r = dahua_ctl_rpc(&d->c, method, params, d->object, CALL_SECS, code, err, cap);
        if (r || d->c.fd >= 0 || fresh) return r;
    }
    return NULL;
}

static int code_call(dahua_ptz_t *d, int start, const char *code, int arg1, int arg2, char *err, size_t cap)
{
    char p[160];
    snprintf(p, sizeof p, "{\"channel\":%d,\"code\":\"%s\",\"arg1\":%d,\"arg2\":%d,\"arg3\":0}", d->c.channel, code,
             arg1, arg2);
    cJSON *r = call(d, start ? "ptz.start" : "ptz.stop", p, NULL, err, cap);
    cJSON_Delete(r);
    return r ? 0 : -1;
}

static void *create(const ptz_camera_t *cam, const volatile int *quit, char *err, size_t cap)
{
    dahua_ptz_t *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    if (dahua_ctl_init(&d->c, &cam->addr, quit, err, cap) < 0) {
        free(d);
        return NULL;
    }
    return d;
}

static void destroy(void *v)
{
    dahua_ptz_t *d = v;
    dahua_ctl_close(&d->c);
    free(d);
}

static int flag(const cJSON *caps, const char *a, const char *b)
{
    const cJSON *x = cJSON_GetObjectItemCaseSensitive(caps, a);
    if (!x && b) x = cJSON_GetObjectItemCaseSensitive(caps, b);
    return cJSON_IsTrue(x) || (cJSON_IsNumber(x) && x->valuedouble != 0);
}

static int list_presets(dahua_ptz_t *d, ptz_preset_t *presets, int *n_presets, char *err, size_t cap)
{
    char p[48];
    snprintf(p, sizeof p, "{\"channel\":%d}", d->c.channel);
    int code = 0;
    cJSON *r = call(d, "ptz.getPresets", p, &code, err, cap);
    if (!r) {
        *n_presets = -1;                    /* the device keeps none we can read: vigild keeps the list */
        return d->c.fd < 0 ? -1 : 0;
    }
    const cJSON *list = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(r, "params"), "presets");
    int n = 0;
    const cJSON *e;
    cJSON_ArrayForEach(e, list) {
        if (n >= PTZ_PRESETS_MAX) break;
        const cJSON *idx = cJSON_GetObjectItemCaseSensitive(e, "Index");
        const cJSON *name = cJSON_GetObjectItemCaseSensitive(e, "Name");
        if (!cJSON_IsNumber(idx) || idx->valueint < 1 || idx->valueint > 255) continue;
        snprintf(presets[n].token, sizeof presets[n].token, "%d", idx->valueint);
        snprintf(presets[n].name, sizeof presets[n].name, "%s", cJSON_IsString(name) ? name->valuestring : "");
        ++n;
    }
    *n_presets = n;
    cJSON_Delete(r);
    return 0;
}

static int probe(void *v, unsigned *caps, int *tours, ptz_preset_t *presets, int *n_presets, char *err, size_t cap)
{
    dahua_ptz_t *d = v;
    char p[48];
    int code = 0;
    *n_presets = -1;
    snprintf(p, sizeof p, "{\"channel\":%d}", d->c.channel);
    cJSON *r = call(d, "ptz.getCurrentProtocolCaps", p, &code, err, cap);
    if (!r) {
        if (d->c.fd < 0 && !code) return -1;
        snprintf(err, cap, "the camera has no PTZ (ptz.getCurrentProtocolCaps refused)");
        return 1;
    }
    const cJSON *c = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(r, "params"), "caps");
    unsigned k = 0;
    if (flag(c, "Pan", NULL) || flag(c, "Tile", "Tilt")) k |= PTZ_CAP_PAN_TILT;
    if (flag(c, "Zoom", NULL)) k |= PTZ_CAP_ZOOM;
    if (flag(c, "Focus", NULL)) k |= PTZ_CAP_FOCUS;
    if (flag(c, "Iris", NULL)) k |= PTZ_CAP_IRIS;
    if (flag(c, "Preset", NULL)) k |= PTZ_CAP_PRESETS;
    if (flag(c, "Tour", NULL)) k |= PTZ_CAP_TOURS;
    cJSON_Delete(r);
    if (!(k & (PTZ_CAP_PAN_TILT | PTZ_CAP_ZOOM))) {
        snprintf(err, cap, "the camera has no PTZ (it moves on no axis)");
        return 1;
    }
    *caps = k;
    *tours = k & PTZ_CAP_TOURS ? PTZ_TOURS_MAX : 0;
    if (k & PTZ_CAP_PRESETS) return list_presets(d, presets, n_presets, err, cap);
    return 0;
}

static int motion(void *v, const double from[PTZ_AXES], const double to[PTZ_AXES], char *err, size_t cap)
{
    dahua_ptz_t *d = v;
    int f1, f2, t1, t2;
    const char *fc = dh_ptz_code(from, &f1, &f2), *tc = dh_ptz_code(to, &t1, &t2);
    /* Another code (or none): the one in force stops first; the same at
     * another speed is only started again. */
    if (fc && (!tc || strcmp(fc, tc))) {
        int rc = code_call(d, 0, fc, f1, f2, err, cap);
        if (rc && !tc) return rc;
    }
    if (tc) return code_call(d, 1, tc, t1, t2, err, cap);
    return 0;
}

static int preset(void *v, int op, const char *token, const char *name, char *out, size_t ocap, char *err,
                  size_t cap)
{
    dahua_ptz_t *d = v;
    (void)name;
    char *end;
    long num = strtol(token, &end, 10);
    if (!token[0] || *end || num < 1 || num > 255) {
        snprintf(err, cap, "a Dahua preset is a number 1..255");
        return -1;
    }
    const char *code = op == PTZ_PRESET_GOTO ? "GotoPreset" : op == PTZ_PRESET_SET ? "SetPreset" : "ClearPreset";
    snprintf(out, ocap, "%ld", num);
    return code_call(d, 1, code, 0, (int)num, err, cap);
}

static int presets(void *v, ptz_preset_t *list, int *n, char *err, size_t cap)
{
    return list_presets(v, list, n, err, cap);
}

static int tour(void *v, int t, int start, char *err, size_t cap)
{
    return code_call(v, 1, start ? "StartTour" : "StopTour", t, 0, err, cap);
}

static void idle(void *v, long long idle_ms)
{
    dahua_ptz_t *d = v;
    if (d->c.fd < 0) return;
    if (idle_ms >= IDLE_CLOSE_MS) {
        hangup(d);
        return;
    }
    char err[64];
    dahua_ctl_heartbeat(&d->c);
    /* What the device says meanwhile is read and dropped. */
    if (dahua_ctl_pump(&d->c, 0, err, sizeof err) < 0) hangup(d);
}

const ptz_drv_t ptz_drv_dahua = {
    .name = "dahua",
    .create = create,
    .destroy = destroy,
    .probe = probe,
    .motion = motion,
    .preset = preset,
    .presets = presets,
    .tour = tour,
    .idle = idle,
    .hangup = hangup,
};
