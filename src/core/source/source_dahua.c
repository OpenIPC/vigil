/* SPDX-License-Identifier: GPL-3.0-or-later */
/* source_dahua.c — live video from a Dahua camera or recorder over Dahua's
 * private protocol (TCP 37777, "DVRIP"), as Dahua's own clients take it:
 *
 *   protocol dahua: host[:37777], channel N, stream main|sub
 *
 * N is the device's channel from 0 (a camera's is 0). Two connections per
 * stream, as the device's own clients make them (dahua_proto.h has the
 * packets and their sources):
 *
 *   control  the login (realm, random, the hashed login), the heartbeat
 *            every 20 s; on it, JSON-RPC: the channel's name
 *            (configManager.getConfig ChannelTitle), the clock
 *            (global.setCurrentTime, cameras[].time_sync), the events
 *            (eventManager.factory.instance + attach {"codes":["All"]},
 *            then client.notifyEventStream calls) when the channel wants
 *            them (source_t.events); and the start of the stream: the
 *            monitor packet (11) on a device whose dialect is 5 or lower,
 *            the text commands (f4: AddObject Passive, Monitor.General)
 *            above it
 *   stream   the second connection, bound to the login (f1 with the
 *            session, or AckSubChannel with the ConnectionID); then bc
 *            packets whose payloads are DHAV frames: H.264 / H.265
 *            pictures (Annex-B), and the camera's sound (G.711, AAC) for
 *            the channel (source_t.audio), stamped on arrival like the
 *            pictures and counted on by their samples (av_sync.h).
 *
 * A keyframe (key_req.h): devVideoEncode.factory.instance {channel,
 * stream} on the control connection (an object kept for the connection),
 * then devVideoEncode.setIFrame on it, as observed on Dahua cameras (the
 * next frame an I-frame, about 100 ms after the call); their answers are
 * read by the poll, never waited for. A device that refuses either is not
 * asked again on this connection.
 *
 * The events map onto vigil's kinds by their code (dahua_proto.c,
 * dh_event_type: VideoMotion, SmartMotionHuman/Vehicle, CrossLine- and
 * CrossRegionDetection, FaceDetection, VideoLoss, VideoBlind, AlarmLocal,
 * ...); those of another channel of a recorder are not this camera's.
 */
#define _DEFAULT_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "clock_sync.h"
#include "audio_fmt.h"
#include "av_sync.h"
#include "cJSON.h"
#include "cam_events.h"
#include "channel.h"
#include "dahua_ctl.h"
#include "dahua_proto.h"
#include "det_box.h"
#include "log.h"
#include "rec_fmt.h"
#include "source.h"
#include "vg_wait.h"

#define OPEN_SECS     10                    /* each step of starting the stream */
#define TITLE_SECS    3
#define UNKNOWN_SLOTS 6

enum { KF_NONE = 0, KF_INSTANCE, KF_SET };   /* the keyframe call out (dahua_src_t.kf_step) */

typedef struct {
    dahua_ctl_t ctl;                        /* the login, RPC, events */
    dahua_ctl_t media;                      /* ctl logged in over DHIP: DVRIP's login for the stream */
    dahua_ctl_t data;                       /* the stream */
    source_t   *s;
    int         text_mode;
    unsigned    conn_id;                    /* text mode: the stream connection's ConnectionID */
    int         title_asked;                /* once per source, not at every reconnect */
    clock_sync_t sync;
    int         sync_told;                  /* 1 done said, 2 a refusal said */
    /* events */
    int         ev_attached, ev_tried;
    long        ev_object;
    int         ev_reported;
    int         ev_refused_told;
    long        kf_object;                  /* devVideoEncode's instance, this connection's */
    int         kf_told;
    int         kf_step;                    /* the call out: KF_NONE, KF_INSTANCE, KF_SET */
    int64_t     kf_at;                      /* when it went (ms) */
    char        ev_unknown[UNKNOWN_SLOTS][DH_EV_CODE];
    /* media */
    dhav_t      dhav;
    int         key_told;
    unsigned    bad_told;
    au_emit_fn  emit;
    void       *emit_user;
    int         got;
    av_clock_t  aclock;
    char        audio_told[80];
} dahua_src_t;

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static int dahua_create(source_t *s)
{
    if (!cam_is(&s->addr, "dahua")) return -1;
    dahua_src_t *d = calloc(1, sizeof *d);
    if (!d) return -1;
    char err[64];
    if (dahua_ctl_init(&d->ctl, &s->addr, s->stop, err, sizeof err) < 0) {
        free(d);
        return -1;
    }
    if (dahua_ctl_init(&d->media, &s->addr, s->stop, err, sizeof err) < 0) {
        free(d);
        return -1;
    }
    d->media.transport = DH_TR_DVRIP;
    /* The video is DVRIP's: a port set to DHIP's own (5000, where DHIP
     * answers but DVRIP does not) leaves it on DVRIP's. */
    if (d->media.port == d->media.dhip_port) d->media.port = DH_PORT;
    d->data.fd = -1;
    d->s = s;
    snprintf(s->host, sizeof s->host, "%s", d->ctl.host);
    s->priv = d;
    return 0;
}

static const char *stream_name(const dahua_src_t *d) { return d->ctl.stream ? "sub" : "main"; }

/* The connection the live view is asked on: DVRIP's (DHIP carries no
 * media, dahua_proto.h), the control connection itself unless that logged
 * in over DHIP. */
static dahua_ctl_t *media_ctl(dahua_src_t *d) { return d->ctl.dhip ? &d->media : &d->ctl; }

/* ---- events -------------------------------------------------------------------------------- */

static void events_clear(source_t *s)
{
    dahua_src_t *d = s->priv;
    if (d->ev_reported) cam_events_clear(s->index, CAM_EV_SRC_DAHUA);
    d->ev_reported = 0;
}

static void unknown_tell(source_t *s, const char *code)
{
    dahua_src_t *d = s->priv;
    int free_slot = -1;
    for (int i = 0; i < UNKNOWN_SLOTS; ++i) {
        if (!strcmp(d->ev_unknown[i], code)) return;
        if (!d->ev_unknown[i][0] && free_slot < 0) free_slot = i;
    }
    vg_log("CAM%d %s: Dahua event \"%s\" is not an alarm vigil shows; left out", s->index + 1, d->ctl.host, code);
    if (free_slot >= 0) snprintf(d->ev_unknown[free_slot], sizeof d->ev_unknown[0], "%s", code);
}

/* The device's own calls on the control connection. */
static void on_notify(void *user, const char *json, size_t len)
{
    source_t *s = user;
    dahua_src_t *d = s->priv;
    dh_event_t ev[16];
    int n = dh_events_parse(json, len, ev, 16);
    if (n <= 0 || !s->events) return;
    for (int i = 0; i < n; ++i) {
        if (!ev[i].type) {
            unknown_tell(s, ev[i].code);
            continue;
        }
        if (ev[i].action < 0) continue;
        /* A recorder says every channel's events on each connection; its
         * alarm inputs are numbered on their own, so a camera's (one
         * channel) are its own whatever their number. */
        int alarm_in = ev[i].type == CH_EV_ALARM_IN && d->ctl.channels <= 1;
        if (ev[i].index >= 0 && ev[i].index != d->ctl.channel && !alarm_in) continue;
        d->ev_reported = 1;
        cam_event_report(s->index, ev[i].type, ev[i].action, CAM_EV_SRC_DAHUA, ev[i].code);
        if (ev[i].has_box && ev[i].action != CAM_EV_STOP)
            det_box_report(s->index, rec_event_of_bit(__builtin_ctz(ev[i].type)), &ev[i].box, ev[i].box_as);
    }
}

/* eventManager: an instance, then attach to every code [C]; a device
 * without the factory takes the attach alone [D]. 0, or -1 when the
 * connection failed. */
static int events_attach(source_t *s)
{
    dahua_src_t *d = s->priv;
    char err[128], p[80];
    int code = 0;
    d->ev_tried = 1;
    d->ev_object = 0;
    cJSON *r = dahua_ctl_rpc(&d->ctl, "eventManager.factory.instance", NULL, 0, 5, &code, err, sizeof err);
    if (!r && d->ctl.fd < 0) return -1;
    const cJSON *res = cJSON_GetObjectItemCaseSensitive(r, "result");
    if (cJSON_IsNumber(res)) d->ev_object = (long)res->valuedouble;
    cJSON_Delete(r);
    if (d->ev_object) snprintf(p, sizeof p, "{\"codes\":[\"All\"],\"proc\":%ld}", d->ev_object);
    else snprintf(p, sizeof p, "{\"codes\":[\"All\"]}");
    r = dahua_ctl_rpc(&d->ctl, "eventManager.attach", p, d->ev_object, 5, &code, err, sizeof err);
    if (!r) {
        if (d->ctl.fd < 0) return -1;
        if (!d->ev_refused_told) {
            d->ev_refused_told = 1;
            vg_log("CAM%d %s: the camera does not send its events over Dahua's protocol (%s)", s->index + 1,
                   d->ctl.host, err);
        }
        return 0;
    }
    cJSON_Delete(r);
    d->ev_attached = 1;
    return 0;
}

static void events_detach(source_t *s)
{
    dahua_src_t *d = s->priv;
    char err[96], p[48];
    snprintf(p, sizeof p, "{\"codes\":[\"All\"]}");
    cJSON_Delete(dahua_ctl_rpc(&d->ctl, "eventManager.detach", p, d->ev_object, 3, NULL, err, sizeof err));
    d->ev_attached = d->ev_tried = 0;
    events_clear(s);
}

/* ---- the clock and the title ------------------------------------------------------------- */

static void time_sync(source_t *s)
{
    dahua_src_t *d = s->priv;
    char err[128];
    clock_sync_tried(&d->sync);
    if (dahua_ctl_set_time(&d->ctl, time(NULL), err, sizeof err) == 0) {
        if (d->sync_told != 1) vg_log("CAM%d %s: its clock set to the recorder's", s->index + 1, d->ctl.host);
        d->sync_told = 1;
    } else if (d->sync_told != 2 && d->ctl.fd >= 0) {
        vg_log("CAM%d %s: its clock could not be set (%s)", s->index + 1, d->ctl.host, err);
        d->sync_told = 2;
    }
}

static void take_title(source_t *s, int secs)
{
    dahua_src_t *d = s->priv;
    char err[128], name[sizeof s->title];
    d->title_asked = 1;
    cJSON *t = dahua_ctl_get_config(&d->ctl, "ChannelTitle", err, sizeof err);
    (void)secs;
    if (t && dahua_title_parse(t, d->ctl.channel, name, sizeof name) == 0 && name[0])
        snprintf(s->title, sizeof s->title, "%s", name);
    cJSON_Delete(t);
    /* What the device is, once, for the log: magicBox's type and serial
     * [D], and how it was logged in. A device without them says nothing. */
    char type[48] = "", sn[48] = "";
    const char *what[2] = { "magicBox.getDeviceType", "magicBox.getSerialNo" };
    char *out[2] = { type, sn };
    const char *key[2] = { "type", "sn" };
    for (int i = 0; i < 2; ++i) {
        cJSON *r = dahua_ctl_rpc(&d->ctl, what[i], NULL, 0, 3, NULL, err, sizeof err);
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(r, "params"), key[i]);
        if (cJSON_IsString(v)) source_clean_name(v->valuestring, out[i], 48);
        cJSON_Delete(r);
    }
    vg_log("dahua %s: %s%s%s%s, logged in over %s, %d channel%s", d->ctl.host, type[0] ? type : "a device",
           sn[0] ? " (serial " : "", sn, sn[0] ? ")" : "", d->ctl.dhip ? "DHIP" : "DVRIP", d->ctl.channels,
           d->ctl.channels == 1 ? "" : "s");
}

/* ---- starting and stopping the stream ----------------------------------------------------- */

/* A text command not waited for (the stops). */
static void text_send(dahua_src_t *d, const char *body)
{
    char t[512];
    int n = snprintf(t, sizeof t, "TransactionID:%u\r\n%s", ++d->ctl.tid + 1000, body);
    if (n <= 0 || (size_t)n >= sizeof t) return;
    uint8_t h[DH_HDR_LEN];
    dh_header(h, DH_CMD_TEXT, (size_t)n);
    dahua_ctl_send(media_ctl(d), h, t, (size_t)n);
}

/* The next packet of the stream connection that is `cmd` (f1, f4),
 * within OPEN_SECS. 0, or -1 with s->err. */
static int data_wait(source_t *s, int cmd)
{
    dahua_src_t *d = s->priv;
    time_t deadline = vg_mono_s() + OPEN_SECS;
    for (;;) {
        if ((s->stop && *s->stop) || vg_mono_s() >= deadline) {
            snprintf(s->err, sizeof s->err, "the stream connection was not answered");
            return -1;
        }
        int r = dahua_ctl_recv(&d->data, 0, s->err, sizeof s->err);
        if (r < 0) return -1;
        if (r == 1 && d->data.hdr[0] == cmd) return 0;
    }
}

static int stream_start(source_t *s)
{
    dahua_src_t *d = s->priv;
    char err[128], reply[512], body[320];
    if (d->ctl.dhip && d->media.fd < 0) {
        int auth = 0, unreach = 0;
        d->media.quit = s->stop;
        if (dahua_ctl_login(&d->media, &auth, &unreach, err, sizeof err) < 0) {
            /* DHIP answered but DVRIP did not let the stream in: say which. */
            snprintf(s->err, sizeof s->err, "video over DVRIP (port %d): %s", d->media.port, err);
            s->fail = auth ? SRC_FAIL_AUTH : unreach ? SRC_FAIL_UNREACHABLE : SRC_FAIL_OTHER;
            return -1;
        }
    }
    dahua_ctl_t *c = media_ctl(d);
    d->data.host[0] = 0;
    snprintf(d->data.host, sizeof d->data.host, "%s", c->host);
    d->data.port = c->port;
    d->data.quit = s->stop;
    if (c->channels > 0 && c->channel >= c->channels) {
        snprintf(s->err, sizeof s->err, "the device has %d channel%s (ch=%d)", c->channels, c->channels == 1 ? "" : "s",
                 c->channel);
        return -1;
    }
    d->text_mode = c->version > DH_TEXT_VERSION;
    if (!d->text_mode) {
        if (c->channel >= 24) {
            snprintf(s->err, sizeof s->err, "channel %d: this device's live view takes 24 channels", c->channel);
            return -1;
        }
        if (dahua_ctl_connect(&d->data, s->err, sizeof s->err) < 0) {
            s->fail = SRC_FAIL_UNREACHABLE;
            return -1;
        }
        uint8_t h[DH_HDR_LEN];
        dh_subconn_header(h, c->session, c->channel);
        if (dahua_ctl_send(&d->data, h, NULL, 0) < 0) {
            snprintf(s->err, sizeof s->err, "send failed");
            return -1;
        }
        if (data_wait(s, DH_CMD_SUBCONN) < 0) return -1;
        uint8_t m[DH_HDR_LEN + 256];
        size_t n = dh_monitor(m, sizeof m, c->channel, c->stream, c->channels);
        if (!n || dahua_ctl_send(c, m, m + DH_HDR_LEN, n - DH_HDR_LEN) < 0) {
            snprintf(s->err, sizeof s->err, "send failed");
            return -1;
        }
        return 0;
    }
    if (dahua_ctl_text(c, "Method:AddObject\r\nParameterName:Dahua.Device.Network.ControlConnection.Passive\r\n"
                          "ConnectProtocol:0\r\n\r\n", reply, sizeof reply, OPEN_SECS, err, sizeof err) < 0) {
        snprintf(s->err, sizeof s->err, "%s", err);
        return -1;
    }
    char v[24];
    if (!dh_kv(reply, strlen(reply), "ConnectionID", v, sizeof v)) {
        snprintf(s->err, sizeof s->err, "the device gave no stream connection");
        return -1;
    }
    d->conn_id = (unsigned)strtoul(v, NULL, 10);
    if (dahua_ctl_connect(&d->data, s->err, sizeof s->err) < 0) {
        s->fail = SRC_FAIL_UNREACHABLE;
        return -1;
    }
    int n = snprintf(body, sizeof body,
                     "TransactionID:0\r\nMethod:GetParameterNames\r\n"
                     "ParameterName:Dahua.Device.Network.ControlConnection.AckSubChannel\r\nSessionID:%u\r\n"
                     "ConnectionID:%u\r\nEncrypt:0\r\n\r\n", c->session, d->conn_id);
    uint8_t h[DH_HDR_LEN];
    dh_header(h, DH_CMD_TEXT, (size_t)n);
    if (dahua_ctl_send(&d->data, h, body, (size_t)n) < 0) {
        snprintf(s->err, sizeof s->err, "send failed");
        return -1;
    }
    for (;;) {
        if (data_wait(s, DH_CMD_TEXT) < 0) return -1;
        char pn[96], fault[48];
        const char *b = (const char *)d->data.body;
        dh_kv(b, d->data.body_len, "ParameterName", pn, sizeof pn);
        size_t pl = strlen(pn);
        if (pl < 13 || strcmp(pn + pl - 13, "AckSubChannel")) continue;
        if (!dh_kv(b, d->data.body_len, "FaultCode", fault, sizeof fault) || strcmp(fault, "OK")) {
            snprintf(s->err, sizeof s->err, "AckSubChannel: %s", fault[0] ? fault : "refused");
            return -1;
        }
        break;
    }
    snprintf(body, sizeof body,
             "Method:GetParameterNames\r\nParameterName:Dahua.Device.Network.Monitor.General\r\nchannel:%d\r\n"
             "state:1\r\nConnectionID:%u\r\nstream:%d\r\n\r\n", c->channel, d->conn_id, c->stream);
    if (dahua_ctl_text(c, body, reply, sizeof reply, OPEN_SECS, err, sizeof err) < 0) {
        snprintf(s->err, sizeof s->err, "%s", err);
        return -1;
    }
    return 0;
}

static void stream_stop(dahua_src_t *d)
{
    dahua_ctl_t *c = media_ctl(d);
    if (c->fd < 0) return;
    if (!d->text_mode) {
        uint8_t m[DH_HDR_LEN + 256];
        size_t n = dh_monitor(m, sizeof m, -1, 0, c->channels);
        if (n) dahua_ctl_send(c, m, m + DH_HDR_LEN, n - DH_HDR_LEN);
        return;
    }
    if (!d->conn_id) return;
    char body[320];
    snprintf(body, sizeof body,
             "Method:GetParameterNames\r\nParameterName:Dahua.Device.Network.Monitor.General\r\nchannel:%d\r\n"
             "state:0\r\nConnectionID:%u\r\nstream:%d\r\nspecifictype:0\r\n\r\n", c->channel, d->conn_id, c->stream);
    text_send(d, body);
    snprintf(body, sizeof body,
             "Method:DeleteObject\r\nParameterName:Dahua.Device.Network.ControlConnection.Passive\r\n"
             "ConnectionID:%u\r\n\r\n", d->conn_id);
    text_send(d, body);
    d->conn_id = 0;
}

static void dahua_close(source_t *s)
{
    dahua_src_t *d = s->priv;
    if (!d) return;
    stream_stop(d);
    events_clear(s);
    d->ev_attached = d->ev_tried = 0;
    d->kf_object = 0;
    d->kf_step = KF_NONE;
    dahua_ctl_hangup(&d->data);
    dahua_ctl_hangup(&d->media);
    dahua_ctl_hangup(&d->ctl);
    dhav_reset(&d->dhav);
}

static int login(source_t *s)
{
    dahua_src_t *d = s->priv;
    int auth = 0, unreach = 0;
    s->fail = SRC_FAIL_OTHER;
    d->ctl.quit = s->stop;
    d->ctl.notify = on_notify;
    d->ctl.notify_user = s;
    if (dahua_ctl_login(&d->ctl, &auth, &unreach, s->err, sizeof s->err) < 0) {
        s->fail = auth ? SRC_FAIL_AUTH : unreach ? SRC_FAIL_UNREACHABLE : SRC_FAIL_OTHER;
        return -1;
    }
    return 0;
}

static int dahua_open(source_t *s)
{
    dahua_src_t *d = s->priv;
    if (login(s) < 0) goto fail;
    if (!d->title_asked && !d->ctl.stream) take_title(s, TITLE_SECS);
    clock_sync_connected(&d->sync);
    if (!d->ctl.stream && clock_sync_due(&d->sync, s->time_sync)) time_sync(s);
    if (d->ctl.fd < 0) {
        snprintf(s->err, sizeof s->err, "connection lost");
        goto fail;
    }
    d->key_told = 0;
    d->bad_told = d->dhav.bad;
    memset(&d->aclock, 0, sizeof d->aclock);
    memset(&s->audio_info, 0, sizeof s->audio_info);
    dhav_reset(&d->dhav);
    if (stream_start(s) < 0) goto fail;
    if (s->events && events_attach(s) < 0) {
        snprintf(s->err, sizeof s->err, "connection lost");
        goto fail;
    }
    s->key_how = "Dahua devVideoEncode.setIFrame";
    s->codec = VG_CODEC_NONE;               /* the first picture says */
    return 0;
fail:
    dahua_close(s);
    return -1;
}

/* ---- keyframes ------------------------------------------------------------------------- */

/* The calls are not waited for: their answers are read by the poll
 * (kf_answer), so a camera slow to answer never holds up its video. */
#define KF_ANSWER_MS 2000

static int64_t kf_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int kf_send(dahua_src_t *d, int step)
{
    char err[128], p[64];
    int rc;
    if (step == KF_INSTANCE) {
        snprintf(p, sizeof p, "{\"channel\":%d,\"stream\":%d}", d->ctl.channel, d->ctl.stream);
        rc = dahua_ctl_post(&d->ctl, "devVideoEncode.factory.instance", p, 0, err, sizeof err);
    } else {
        rc = dahua_ctl_post(&d->ctl, "devVideoEncode.setIFrame", NULL, d->kf_object, err, sizeof err);
    }
    /* A send that failed closed the connection, which the poll says. */
    d->kf_step = rc == 0 ? step : KF_NONE;
    d->kf_at = kf_now();
    return rc;
}

static int dahua_keyframe(source_t *s)
{
    dahua_src_t *d = s->priv;
    if (d->kf_step != KF_NONE) return 1;    /* the last one's answer first */
    return kf_send(d, d->kf_object ? KF_SET : KF_INSTANCE) < 0 ? 1 : 0;
}

/* After a poll: the answer to the call out, if it has come. */
static void kf_answer(source_t *s)
{
    dahua_src_t *d = s->priv;
    if (d->kf_step == KF_NONE) return;
    cJSON *r = dahua_ctl_posted(&d->ctl);
    if (!r) {
        /* No answer in time is not a refusal: counted as unanswered. */
        if (kf_now() - d->kf_at >= KF_ANSWER_MS) {
            dahua_ctl_post_drop(&d->ctl);
            d->kf_step = KF_NONE;
        }
        return;
    }
    const cJSON *res = cJSON_GetObjectItemCaseSensitive(r, "result");
    const cJSON *ec = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(r, "error"), "code");
    int step = d->kf_step;
    d->kf_step = KF_NONE;
    int ok = step == KF_INSTANCE ? cJSON_IsNumber(res) && res->valuedouble != 0 : cJSON_IsTrue(res);
    if (ok && step == KF_INSTANCE) {
        d->kf_object = (long)res->valuedouble;
        kf_send(d, KF_SET);
    } else if (!ok) {
        key_req_refused(&s->key);
        if (!d->kf_told)
            vg_log("CAM%d %s: it does not take keyframe requests (%s refused, %d): not asked again on this "
                   "connection", s->index + 1, d->ctl.host,
                   step == KF_INSTANCE ? "devVideoEncode.factory.instance" : "devVideoEncode.setIFrame",
                   cJSON_IsNumber(ec) ? (int)ec->valuedouble : -1);
        d->kf_told = 1;
    }
    cJSON_Delete(r);
}

/* ---- the media -------------------------------------------------------------------------- */

static void audio_tell(dahua_src_t *d, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void audio_tell(dahua_src_t *d, const char *fmt, ...)
{
    char what[sizeof d->audio_told];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(what, sizeof what, fmt, ap);
    va_end(ap);
    if (!strcmp(what, d->audio_told)) return;
    snprintf(d->audio_told, sizeof d->audio_told, "%s", what);
    vg_log("dahua %s ch%d %s: audio: %s", d->ctl.host, d->ctl.channel, stream_name(d), what);
}

static void audio_emit(source_t *s, const vg_audio_info_t *ai, const uint8_t *p, size_t len, unsigned samples)
{
    dahua_src_t *d = s->priv;
    if (!samples) return;
    if (!audio_info_same(ai, &s->audio_info)) {
        s->audio_info = *ai;
        char t[48];
        audio_info_text(ai, t, sizeof t);
        audio_tell(d, "%s", t);
    }
    vg_audio_t a = {
        .info = &s->audio_info,
        .data = p,
        .len = len,
        .pts_us = av_clock_stamp(&d->aclock, samples, ai->rate, now_us()),
        .samples = samples,
    };
    s->audio(s->audio_user, &a);
}

static void audio_frame(source_t *s, const dhav_frame_t *f)
{
    dahua_src_t *d = s->priv;
    if (f->acodec == VG_AUDIO_NONE || !f->arate) {
        audio_tell(d, "codec 0x%02X is not one vigil plays; video alone", f->acode < 0 ? 0 : f->acode);
        return;
    }
    vg_audio_info_t ai = { .codec = f->acodec, .rate = f->arate, .channels = (unsigned)f->achannels };
    const uint8_t *p = f->data;
    size_t len = f->len;
    if (f->acodec == VG_AUDIO_PCMA || f->acodec == VG_AUDIO_PCMU) {
        ai.channels = 1;
        audio_emit(s, &ai, p, len, (unsigned)len);
        return;
    }
    if (f->acodec != VG_AUDIO_AAC) return;
    size_t hl, fl;
    uint8_t asc[2];
    if (adts_parse(p, len, &hl, &fl, asc) < 0) {
        /* No ADTS: one raw access unit, LC at the frame's rate. */
        if (aac_asc_make(2, f->arate, ai.channels ? ai.channels : 1, asc) < 0) return;
        memcpy(ai.config, asc, 2);
        ai.config_len = 2;
        audio_emit(s, &ai, p, len, aac_au_samples(&ai));
        return;
    }
    while (len >= 7 && adts_parse(p, len, &hl, &fl, asc) == 0 && fl <= len) {
        aac_asc_t a;
        memcpy(ai.config, asc, 2);
        ai.config_len = 2;
        if (aac_asc_parse(asc, 2, &a) == 0) {
            ai.rate = a.rate;
            ai.channels = a.channels;
        }
        audio_emit(s, &ai, p + hl, fl - hl, aac_au_samples(&ai));
        p += fl;
        len -= fl;
    }
}

static void on_frame(void *user, const dhav_frame_t *f)
{
    source_t *s = user;
    dahua_src_t *d = s->priv;
    if (f->type == DHAV_AUDIO) {
        if (s->audio) audio_frame(s, f);
        return;
    }
    if (f->type != DHAV_I && f->type != DHAV_P && f->type != DHAV_B) return;
    if (f->type == DHAV_I && !d->key_told) {
        d->key_told = 1;
        vg_log("dahua %s ch%d %s: I-frame, %s, %dx%d, %d fps", d->ctl.host, d->ctl.channel, stream_name(d),
               f->codec != VG_CODEC_NONE ? vg_codec_name(f->codec) : "not H.264/H.265", f->width, f->height, f->fps);
    }
    d->got = 1;                             /* video, whatever it is: holds off the no-data reconnect */
    /* Pictures before the first I-frame (joined mid-GOP): their codec
     * is not known yet, nothing can use them; a keyframe is wanted. */
    if (f->codec == VG_CODEC_NONE && f->type != DHAV_I) key_req_want(&s->key);
    if (f->codec == VG_CODEC_NONE || !f->len) return;
    s->codec = f->codec;
    vg_au_t au = {
        .codec  = f->codec,
        .data   = f->data,
        .len    = f->len,
        .pts_us = now_us(),
        .key    = f->type == DHAV_I,
    };
    d->emit(d->emit_user, &au);
}

static int dahua_poll(source_t *s, au_emit_fn emit, void *user)
{
    dahua_src_t *d = s->priv;
    dahua_ctl_heartbeat(&d->ctl);
    if (d->ctl.dhip) dahua_ctl_heartbeat(&d->media);
    if (d->ctl.fd < 0) {
        snprintf(s->err, sizeof s->err, "control connection lost");
        return -1;
    }
    if (!d->ctl.stream && clock_sync_due(&d->sync, s->time_sync)) time_sync(s);
    /* The channel's events switched on or off since the connection began. */
    if (s->events && !d->ev_tried && events_attach(s) < 0) {
        snprintf(s->err, sizeof s->err, "control connection lost");
        return -1;
    }
    if (!s->events && d->ev_tried) events_detach(s);
    kf_answer(s);
    if (d->ctl.fd < 0) {
        snprintf(s->err, sizeof s->err, "control connection lost");
        return -1;
    }
    /* The control and media connections' packets read already count as
     * much as the stream's: an RPC's wait reads past its answer, and the
     * events behind it must not wait for the next bytes on that socket. */
    dahua_ctl_t *const cs[3] = { &d->data, &d->ctl, d->ctl.dhip ? &d->media : NULL };
    int due[3];
    if (!dahua_ctl_wait(cs, 3, 1000, due)) return 0;
    if (due[1] && dahua_ctl_pump(&d->ctl, 0, s->err, sizeof s->err) < 0) {
        snprintf(s->err, sizeof s->err, "control connection lost");
        return -1;
    }
    if (due[2] && dahua_ctl_pump(&d->media, 0, s->err, sizeof s->err) < 0) {
        snprintf(s->err, sizeof s->err, "the stream's DVRIP connection was lost");
        return -1;
    }
    d->emit = emit;
    d->emit_user = user;
    d->got = 0;
    if (due[0]) {
        for (int reads = 0, whole = 0, settled = 0; reads < 64; ++reads) {
            int r = dahua_ctl_recv(&d->data, 1, s->err, sizeof s->err);
            if (r < 0) return -1;
            if (r == 0 && !whole && !settled) {
                /* Woken by a burst's first segments, no packet whole yet:
                 * the rest gets a tick to come (net_rx_settle), and is
                 * read in one go, not a wake-up a segment. */
                net_rx_settle();
                settled = 1;
                continue;
            }
            if (r == 0) break;
            whole = 1;
            if (d->data.hdr[0] != DH_CMD_LIVE || !d->data.body_len) continue;
            if (dhav_feed(&d->dhav, d->data.body, d->data.body_len, on_frame, s) < 0)
                vg_log("dahua %s ch%d %s: a frame larger than %u MB; dropped", d->ctl.host, d->ctl.channel,
                       stream_name(d), DH_PAYLOAD_MAX >> 20);
        }
    }
    if (d->dhav.bad != d->bad_told) {
        vg_log("dahua %s ch%d %s: %u damaged DHAV frame%s skipped", d->ctl.host, d->ctl.channel, stream_name(d),
               d->dhav.bad - d->bad_told, d->dhav.bad - d->bad_told == 1 ? "" : "s");
        d->bad_told = d->dhav.bad;
    }
    return d->got;
}

static void dahua_destroy(source_t *s)
{
    dahua_src_t *d = s->priv;
    if (!d) return;
    dahua_ctl_close(&d->data);
    dahua_ctl_close(&d->media);
    dahua_ctl_close(&d->ctl);
    dhav_free(&d->dhav);
    free(d);
    s->priv = NULL;
}

/* Log in, ask for the title, hang up. A camera that does not say leaves
 * s->title "" and is not an error. */
static int dahua_title(source_t *s)
{
    dahua_src_t *d = s->priv;
    int rc = login(s);
    if (rc == 0) take_title(s, TITLE_SECS);
    dahua_ctl_hangup(&d->ctl);
    return rc;
}

const source_ops_t source_dahua_ops = {
    .scheme  = "dahua",
    .create  = dahua_create,
    .open    = dahua_open,
    .poll    = dahua_poll,
    .close   = dahua_close,
    .destroy = dahua_destroy,
    .title   = dahua_title,
    .keyframe = dahua_keyframe,
};
