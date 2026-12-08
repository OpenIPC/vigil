/* SPDX-License-Identifier: GPL-3.0-or-later */
/* api_analog.c — an analog input's camera controls up the coax and its
 * picture in the decoder chip (docs/api.md, "UTC control" and "Picture"):
 *
 *   GET  /api/v1/channels/N/coax       the commands it takes now, the
 *                                      protocol, what came of the last one
 *   POST /api/v1/channels/N/coax       {"cmd": "menu"}: one command, queued
 *   GET  /api/v1/channels/N/picture    its adjustments, 0..100 (50: the format's)
 *   PUT  /api/v1/channels/N/picture    {"brightness": 60, ...}: saved and applied
 *   GET  /api/v1/channels/N/signal     the signal kind asked for, the one in force,
 *                                      the ones the Mode offers
 *   PUT  /api/v1/channels/N/signal     {"signal": "cvi"}: saved and applied
 *
 * The commands go through analog.c's worker (a quarter of a second each on
 * the chip): a POST answers at once, 202, and the GET shows how it went.
 * A picture is configuration (cameras[].brightness ...): the main thread
 * applies it, as any change. Permissions: ptz (coax), cameras (picture). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "analog.h"
#include "api_int.h"
#include "chmode.h"
#include "cJSON.h"
#include "civetweb.h"
#include "config.h"
#include "config_mode.h"
#include "hal.h"

/* Channel `ch` (1-based)'s input, its capabilities; -1 when it is no
 * analog input with the capability. */
static int input_of(int ch, unsigned need, vigil_config_t *c)
{
    config_get(c);
    hal_mode_budget_t tmp;
    chmode_row_t row;
    config_mode_row(c, chmode_budget(hal_caps(), CHANNEL_MAX, &tmp), 0, &row, NULL, 0);
    if (ch < 1 || ch > CHANNEL_MAX || !(config_chan_caps(c, &row, ch - 1) & need)) return -1;
    return config_chan_input(c, &row, ch - 1);
}

static cJSON *coax_json(int ch, int in, const vigil_config_t *c)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "channel", ch);
    cJSON_AddNumberToObject(o, "input", in + 1);
    cJSON *cmds = cJSON_AddArrayToObject(o, "commands");
    unsigned m = analog_cmds(in);
    for (int k = 0; k < HAL_COAX_CMDS; ++k)
        if (m >> k & 1) cJSON_AddItemToArray(cmds, cJSON_CreateString(analog_cmd_name(k)));
    const char *p = ch - 1 < c->n_cameras ? c->cameras[ch - 1].coax_protocol : "";
    cJSON_AddStringToObject(o, "protocol", p[0] ? p : "auto");
    analog_last_t l;
    analog_last(ch - 1, &l);
    cJSON *last = cJSON_AddObjectToObject(o, "last");
    cJSON_AddStringToObject(last, "cmd", l.cmd >= 0 ? analog_cmd_name(l.cmd) : "");
    cJSON_AddStringToObject(last, "state", analog_last_state(l.state));
    cJSON_AddNumberToObject(last, "seq", l.seq);
    cJSON_AddNumberToObject(last, "time_ms", (double)l.when_ms);
    cJSON_AddStringToObject(last, "protocol", l.protocol);
    return o;
}

static cJSON *body_json(struct mg_connection *conn, int *status)
{
    size_t len = 0;
    char *body = read_body(conn, &len, status);
    if (!body) return NULL;
    cJSON *b = len ? cJSON_ParseWithLength(body, len) : NULL;
    free(body);
    if (!cJSON_IsObject(b)) {
        cJSON_Delete(b);
        *status = 400;
        return NULL;
    }
    return b;
}

static int do_coax(struct mg_connection *conn, int ch, const char *m)
{
    /* Big for a CivetWeb stack, and a DVR board's Linux has a few MB:
     * on the heap while the request needs it. */
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) return send_error(conn, 500, "out of memory", NULL);
    int in = input_of(ch, CHMODE_CAP_COAX, c);
    cJSON *doc = in >= 0 ? coax_json(ch, in, c) : NULL;
    if (in < 0) {
        free(c);
        return send_error(conn, 404, "no UTC control on this channel (not an analog input, or no chip for it)", NULL);
    }
    if (!strcmp(m, "GET") || !strcmp(m, "HEAD")) {
        free(c);
        return send_json(conn, 200, doc);
    }
    cJSON_Delete(doc);
    if (strcmp(m, "POST")) {
        free(c);
        return method_not_allowed(conn, "GET, HEAD, POST");
    }
    int status = 0;
    cJSON *b = body_json(conn, &status);
    const cJSON *cmd = b ? cJSON_GetObjectItemCaseSensitive(b, "cmd") : NULL;
    int k = cJSON_IsString(cmd) ? analog_cmd_by_name(cmd->valuestring) : -1;
    const char *bad = !b ? (status == 413 ? "body too large" : "the body must be a JSON object")
                    : k < 0 ? "cmd: one of stop, menu, menu_close, up, down, left, right, enter, zoom_tele, "
                              "zoom_wide, focus_near, focus_far, iris_open, iris_close, preset1..preset3"
                    : NULL;
    for (const cJSON *e = b ? b->child : NULL; e && !bad; e = e->next)
        if (strcmp(e->string, "cmd")) bad = "unknown member (cmd)";
    cJSON_Delete(b);
    if (bad) {
        free(c);
        return send_error(conn, status == 413 ? 413 : 400, bad, NULL);
    }
    int rc = analog_coax_send(ch - 1, in, k);
    if (rc != ANALOG_OK) {
        free(c);
        char msg[128];
        snprintf(msg, sizeof msg, "%s: %s", analog_cmd_name(k), analog_rc_text(rc));
        return send_error(conn, rc == ANALOG_EBUSY ? 503 : 409, msg, NULL);
    }
    doc = coax_json(ch, in, c);
    free(c);
    return send_json(conn, 202, doc);
}

static cJSON *pic_json(int ch, int in, const vigil_config_t *c)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "channel", ch);
    cJSON_AddNumberToObject(o, "input", in + 1);
    cJSON_AddNumberToObject(o, "default", HAL_PIC_DEFAULT);
    for (int w = 0; w < HAL_PICS; ++w)
        cJSON_AddNumberToObject(o, analog_pic_name(w), ch - 1 < c->n_cameras ? c->cameras[ch - 1].pic[w] : 50);
    return o;
}

static int do_picture(struct mg_connection *conn, int ch, const char *m)
{
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) return send_error(conn, 500, "out of memory", NULL);
    int in = input_of(ch, CHMODE_CAP_PICTURE, c);
    int has_cam = ch >= 1 && ch - 1 < c->n_cameras;
    int pic[HAL_PICS];
    for (int w = 0; w < HAL_PICS; ++w) pic[w] = has_cam ? c->cameras[ch - 1].pic[w] : HAL_PIC_DEFAULT;
    cJSON *doc = in >= 0 ? pic_json(ch, in, c) : NULL;
    free(c);
    if (in < 0) return send_error(conn, 404, "no picture adjustments on this channel (not an analog input)", NULL);
    if (!strcmp(m, "GET") || !strcmp(m, "HEAD")) return send_json(conn, 200, doc);
    cJSON_Delete(doc);
    if (strcmp(m, "PUT")) return method_not_allowed(conn, "GET, HEAD, PUT");
    if (!has_cam) return send_error(conn, 409, "no camera on this channel", NULL);
    int status = 0;
    cJSON *b = body_json(conn, &status);
    if (!b) return send_error(conn, status == 413 ? 413 : 400, "the body must be a JSON object", NULL);
    const char *bad = NULL;
    for (const cJSON *e = b->child; e && !bad; e = e->next) {
        int w = analog_pic_by_name(e->string);
        if (w < 0) bad = "unknown member (brightness, contrast, saturation, hue, sharpness, u_gain, v_gain)";
        else if (!cJSON_IsNumber(e) || e->valuedouble != (double)e->valueint || e->valueint < 0 || e->valueint > 100)
            bad = "each value: a whole number 0..100 (50: the format's own)";
        else pic[w] = e->valueint;
    }
    cJSON_Delete(b);
    if (bad) return send_error(conn, 400, bad, NULL);
    schema_errors_t errs = { 0 };
    config_rc_t rc = config_camera_analog(ch - 1, pic, NULL, &errs);
    if (rc != CONFIG_OK && rc != CONFIG_EUNSYNCED)
        return send_error(conn, rc == CONFIG_EIO ? 500 : 400, "not saved", &errs);
    if (!(c = malloc(sizeof *c))) return send_error(conn, 500, "out of memory", NULL);
    config_get(c);
    doc = pic_json(ch, in, c);
    free(c);
    return send_json(conn, 200, doc);
}

static cJSON *sig_json(int ch, int in, const vigil_config_t *c)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "channel", ch);
    cJSON_AddNumberToObject(o, "input", in + 1);
    const char *s = ch - 1 < c->n_cameras ? c->cameras[ch - 1].signal : "";
    cJSON_AddStringToObject(o, "signal", s[0] ? s : "auto");
    int now = analog_signal_now(in);
    cJSON_AddStringToObject(o, "now", now ? analog_signal_name(now) : "");
    cJSON *off = cJSON_AddArrayToObject(o, "offered");
    unsigned m = analog_signal_caps(in);
    for (int k = HAL_SIG_AHD; k < HAL_SIGS; ++k)       /* AHD, TVI, CVI, then CVBS */
        if (m >> k & 1) cJSON_AddItemToArray(off, cJSON_CreateString(analog_signal_name(k)));
    if (m >> HAL_SIG_CVBS & 1) cJSON_AddItemToArray(off, cJSON_CreateString(analog_signal_name(HAL_SIG_CVBS)));
    return o;
}

static int do_signal(struct mg_connection *conn, int ch, const char *m)
{
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) return send_error(conn, 500, "out of memory", NULL);
    int in = input_of(ch, CHMODE_CAP_SIGNAL, c);
    int has_cam = ch >= 1 && ch - 1 < c->n_cameras;
    cJSON *doc = in >= 0 ? sig_json(ch, in, c) : NULL;
    free(c);
    if (in < 0)
        return send_error(conn, 404, "no signal kind to choose on this channel (not an analog input, or no chip for it)",
                          NULL);
    if (!strcmp(m, "GET") || !strcmp(m, "HEAD")) return send_json(conn, 200, doc);
    cJSON_Delete(doc);
    if (strcmp(m, "PUT")) return method_not_allowed(conn, "GET, HEAD, PUT");
    if (!has_cam) return send_error(conn, 409, "no camera on this channel", NULL);
    int status = 0;
    cJSON *b = body_json(conn, &status);
    const cJSON *v = b ? cJSON_GetObjectItemCaseSensitive(b, "signal") : NULL;
    int k = cJSON_IsString(v) ? analog_signal_by_name(v->valuestring) : -1;
    const char *bad = !b ? (status == 413 ? "body too large" : "the body must be a JSON object")
                    : k < 0 ? "signal: one of auto, ahd, cvi, tvi, cvbs"
                    : k != HAL_SIG_AUTO && !(analog_signal_caps(in) & (1u << k)) ? "signal: not one the Mode offers here"
                    : NULL;
    for (const cJSON *e = b ? b->child : NULL; e && !bad; e = e->next)
        if (strcmp(e->string, "signal")) bad = "unknown member (signal)";
    cJSON_Delete(b);
    if (bad) return send_error(conn, status == 413 ? 413 : 400, bad, NULL);
    schema_errors_t errs = { 0 };
    config_rc_t rc = config_camera_signal(ch - 1, analog_signal_name(k), &errs);
    if (rc != CONFIG_OK && rc != CONFIG_EUNSYNCED)
        return send_error(conn, rc == CONFIG_EIO ? 500 : 400, "not saved", &errs);
    if (!(c = malloc(sizeof *c))) return send_error(conn, 500, "out of memory", NULL);
    config_get(c);
    doc = sig_json(ch, in, c);
    free(c);
    return send_json(conn, 200, doc);
}

int api_analog_request(struct mg_connection *conn, const char *uri, const char *method)
{
    int ch, used = 0, which = 0;
    static const char *const k[] = { "/api/v1/channels/%d/coax%n", "/api/v1/channels/%d/picture%n",
                                     "/api/v1/channels/%d/signal%n" };
    for (which = 0; which < 3; ++which) {
        used = 0;
        if (sscanf(uri, k[which], &ch, &used) == 1 && used && !uri[used]) break;
    }
    if (which == 3) return 0;
    /* The handlers index cameras[ch - 1]: a channel 0 or below (%d takes
     * a sign) would read before the array. */
    if (ch < 1 || ch > CHANNEL_MAX) return send_error(conn, 404, "no such channel", NULL);
    return which == 0 ? do_coax(conn, ch, method) : which == 1 ? do_picture(conn, ch, method)
                                                               : do_signal(conn, ch, method);
}
