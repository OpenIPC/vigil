/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ptz_netip.c — PTZ over Xiongmai NETIP (DVRIP): OPPTZControl, message
 * 1400 (answered 1401), on a connection of its own logged in with the
 * camera URL's user and password (the stream's session is the channel
 * thread's, and a control connection that hangs never holds up the
 * picture).
 *
 *   {"Name":"OPPTZControl","SessionID":"0x...","OPPTZControl":{
 *     "Command":"DirectionUp","Parameter":{"AUX":{"Number":0,"Status":"On"},
 *     "Channel":0,"MenuOpts":"Enter","POINT":{"bottom":0,"left":0,"right":0,
 *     "top":0},"Pattern":"SetBegin","Preset":65535,"Step":5,"Tour":0}}}
 *
 * Commands: DirectionUp/Down/Left/Right, DirectionLeftUp/LeftDown/
 * RightUp/RightDown, ZoomTile (in) / ZoomWide (out), FocusNear/FocusFar,
 * IrisLarge/IrisSmall, GotoPreset/SetPreset/ClearPreset (Preset: its
 * number), StartTour/StopTour (Tour: its number). A move starts with
 * Preset 65535 and runs until the same command comes with Preset -1;
 * Step 1..8 is its speed (stock XM firmware turns it into the Pelco speed
 * byte round(Step * 63 / 8); its zoom has one speed). Every request is
 * answered Ret 100; 118 ("PTZ protocol not set") and majestic's 607 say
 * the camera has no PTZ. Sources: OpenIPC python-dvr (dvrip.py: ptz(),
 * ptz_step(): "Preset 65535 starts, -1 stops"), Xiongmai's "DVR interface
 * protocol" V1.0.0 (PTZ_REQ 1400, PTZ_RSP 1401), and stock XM and
 * majestic firmware as measured: 0 and 65535 start, -1 stops; majestic
 * also ends a move when the client hangs up.
 *
 * XM cameras keep no preset names and list none: vigild keeps the list
 * (ptz.c). There is no home position (a camera's preset can be one).
 */
#define _DEFAULT_SOURCE
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>

#include "cJSON.h"
#include "netip_cli.h"
#include "netip_proto.h"
#include "ptz.h"
#include "source.h"

#define MSG_PTZ        1400
#define CALL_SECS      3
#define IDLE_CLOSE_MS  60000        /* the connection goes after a minute without a command */
#define PRESET_START   65535
#define PRESET_STOP    (-1)
#define DEAD_ZONE      0.15

typedef struct {
    netip_cli_t c;
} netip_ptz_t;

/* ---- the encoding (pure, tested) --------------------------------------------------------- */

static int step_of(double mag)
{
    int s = (int)lround(fabs(mag) * 8.0);
    return s < 1 ? 1 : s > 8 ? 8 : s;
}

const char *ptz_netip_command(const double v[PTZ_AXES], int *step)
{
    double p = v[PTZ_AX_PAN], t = v[PTZ_AX_TILT];
    *step = 1;
    if (fabs(p) >= DEAD_ZONE || fabs(t) >= DEAD_ZONE) {
        *step = step_of(fmax(fabs(p), fabs(t)));
        /* Eight directions: a diagonal within 22.5 degrees either side. */
        double a = atan2(t, p) * 180.0 / M_PI;     /* 0 right, 90 up */
        static const char *const dir[8] = { "DirectionRight", "DirectionRightUp", "DirectionUp", "DirectionLeftUp",
                                            "DirectionLeft", "DirectionLeftDown", "DirectionDown",
                                            "DirectionRightDown" };
        int k = (int)lround(a / 45.0);
        return dir[(k % 8 + 8) % 8];
    }
    if (fabs(v[PTZ_AX_ZOOM]) >= DEAD_ZONE) {
        *step = step_of(v[PTZ_AX_ZOOM]);
        return v[PTZ_AX_ZOOM] > 0 ? "ZoomTile" : "ZoomWide";
    }
    if (fabs(v[PTZ_AX_FOCUS]) >= DEAD_ZONE) {
        *step = step_of(v[PTZ_AX_FOCUS]);
        return v[PTZ_AX_FOCUS] > 0 ? "FocusFar" : "FocusNear";
    }
    if (fabs(v[PTZ_AX_IRIS]) >= DEAD_ZONE) {
        *step = step_of(v[PTZ_AX_IRIS]);
        return v[PTZ_AX_IRIS] > 0 ? "IrisLarge" : "IrisSmall";
    }
    return NULL;
}

int ptz_netip_body(char *out, size_t cap, unsigned session, const char *cmd, int ch, int preset, int step,
                   int tour)
{
    int n = snprintf(out, cap,
                     "{\"Name\":\"OPPTZControl\",\"SessionID\":\"0x%08X\",\"OPPTZControl\":{\"Command\":\"%s\","
                     "\"Parameter\":{\"AUX\":{\"Number\":0,\"Status\":\"On\"},\"Channel\":%d,\"MenuOpts\":\"Enter\","
                     "\"POINT\":{\"bottom\":0,\"left\":0,\"right\":0,\"top\":0},\"Pattern\":\"SetBegin\","
                     "\"Preset\":%d,\"Step\":%d,\"Tour\":%d}}}",
                     session, cmd, ch, preset, step, tour);
    return n > 0 && (size_t)n < cap ? n : -1;
}

/* ---- the connection ----------------------------------------------------------------------- */

static void hangup(void *v)
{
    netip_ptz_t *n = v;
    netip_cli_hangup(&n->c);
}

/* One OPPTZControl, logged in first; tried once more on a new connection
 * when the old one has gone. The camera's Ret, or -1 with `err`. */
static int ptz_cmd(netip_ptz_t *n, const char *cmd, int preset, int step, int tour, char *err, size_t cap)
{
    for (int attempt = 0; attempt < 2; ++attempt) {
        int fresh = n->c.fd < 0;
        if (netip_cli_login(&n->c, err, cap) < 0) return -1;
        char body[512];
        if (ptz_netip_body(body, sizeof body, n->c.session, cmd, n->c.channel, preset, step, tour) < 0) {
            snprintf(err, cap, "request too long");
            return -1;
        }
        cJSON *r = netip_cli_call(&n->c, MSG_PTZ, body, CALL_SECS, err, cap);
        if (!r) {
            if (fresh) return -1;
            continue;                           /* a connection that had gone stale */
        }
        int ret = netip_cli_ret(r);
        cJSON_Delete(r);
        return ret;
    }
    return -1;
}

static int ptz_ok(netip_ptz_t *n, const char *cmd, int preset, int step, int tour, char *err, size_t cap)
{
    int ret = ptz_cmd(n, cmd, preset, step, tour, err, cap);
    if (ret < 0) return -1;
    if (ret == 100) return 0;
    if (ret == 118 || ret == 607) {
        snprintf(err, cap, "the camera has no PTZ (Ret %d)", ret);
        return PTZ_ENOTSUP;
    }
    snprintf(err, cap, "%s refused (Ret %d)", cmd, ret);
    return -1;
}

/* ---- the backend ------------------------------------------------------------------------- */

static void *create(const ptz_camera_t *cam, const volatile int *quit, char *err, size_t cap)
{
    netip_ptz_t *n = calloc(1, sizeof *n);
    if (!n) return NULL;
    if (netip_cli_init(&n->c, cam->url, quit, err, cap) < 0) {
        free(n);
        return NULL;
    }
    return n;
}

static void destroy(void *v)
{
    netip_ptz_t *n = v;
    netip_cli_free(&n->c);
    free(n);
}

static int probe(void *v, unsigned *caps, int *tours, ptz_preset_t *presets, int *n_presets, char *err, size_t cap)
{
    netip_ptz_t *n = v;
    (void)presets;
    *n_presets = -1;
    /* A stop of nothing: harmless, and a camera without PTZ says so. */
    int rc = ptz_ok(n, "DirectionUp", PRESET_STOP, 1, 0, err, cap);
    if (rc == PTZ_ENOTSUP) return 1;
    if (rc < 0) return -1;
    *caps = PTZ_CAP_PAN_TILT | PTZ_CAP_ZOOM | PTZ_CAP_FOCUS | PTZ_CAP_IRIS | PTZ_CAP_PRESETS | PTZ_CAP_TOURS;
    *tours = PTZ_TOURS_MAX;
    return 0;
}

static int motion(void *v, const double from[PTZ_AXES], const double to[PTZ_AXES], char *err, size_t cap)
{
    netip_ptz_t *n = v;
    int fs, ts;
    const char *fc = ptz_netip_command(from, &fs), *tc = ptz_netip_command(to, &ts);
    /* Another command (or none): the one in force stops first; the same
     * at another speed is only sent again. */
    if (fc && (!tc || strcmp(fc, tc))) {
        int rc = ptz_ok(n, fc, PRESET_STOP, fs, 0, err, cap);
        if (rc && !tc) return rc;
    }
    if (tc) return ptz_ok(n, tc, PRESET_START, ts, 0, err, cap);
    return 0;
}

static int preset(void *v, int op, const char *token, const char *name, char *out, size_t ocap, char *err,
                  size_t cap)
{
    netip_ptz_t *n = v;
    (void)name;
    char *end;
    long num = strtol(token, &end, 10);
    if (!token[0] || *end || num < 1 || num > 255) {
        snprintf(err, cap, "a NETIP preset is a number 1..255");
        return -1;
    }
    const char *cmd = op == PTZ_PRESET_GOTO ? "GotoPreset" : op == PTZ_PRESET_SET ? "SetPreset" : "ClearPreset";
    snprintf(out, ocap, "%ld", num);
    return ptz_ok(n, cmd, (int)num, 5, 0, err, cap);
}

static int tour(void *v, int t, int start, char *err, size_t cap)
{
    return ptz_ok(v, start ? "StartTour" : "StopTour", PRESET_START, 5, t, err, cap);
}

static void idle(void *v, long long idle_ms)
{
    netip_ptz_t *n = v;
    if (n->c.fd < 0) return;
    if (idle_ms >= IDLE_CLOSE_MS) {
        netip_cli_hangup(&n->c);
        return;
    }
    if (time(NULL) - n->c.last_sent >= n->c.alive) {
        char req[96], err[64];
        snprintf(req, sizeof req, "{\"Name\":\"KeepAlive\",\"SessionID\":\"0x%08X\"}", n->c.session);
        cJSON *r = netip_cli_call(&n->c, NETIP_KEEPALIVE, req, CALL_SECS, err, sizeof err);
        cJSON_Delete(r);
    }
}

const ptz_drv_t ptz_drv_netip = {
    .name = "netip",
    .create = create,
    .destroy = destroy,
    .probe = probe,
    .motion = motion,
    .preset = preset,
    .tour = tour,
    .idle = idle,
    .hangup = hangup,
};
