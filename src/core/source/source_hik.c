/* SPDX-License-Identifier: GPL-3.0-or-later */
/* source_hik.c — a Hikvision camera or recorder channel: hikvision://.
 *
 * The video and the sound are the device's own RTSP, the path derived
 * from the channel and the stream (/Streaming/Channels/101 is channel 1's
 * main stream, 102 its sub-stream; hik_proto.h), through the RTSP driver
 * (source_rtsp.c), the camera's port (554) and login. The rest goes over
 * ISAPI on its HTTP port (cameras[].snapshot_port, 80), on a thread of the
 * source's own while it is open:
 *   - the events, when this source carries its channel's (source_t.events:
 *     its main session, events auto): the alert stream, each
 *     EventNotificationAlert of this channel (channelID, dynChannelID, or
 *     none on a camera) reported to cam_events.h; an active one is a
 *     momentary report, refreshed while the device repeats it (Hikvision
 *     sends motion as active again and again and an inactive only on some
 *     firmware), an inactive one a stop;
 *   - the clock, when cameras[].time_sync asks: at each connection and
 *     twice a day, PUT /ISAPI/System/time in the time zone the device has
 *     (read first, never changed).
 *   - a keyframe of the stream when the channel asks (key_req.h): PUT
 *     /ISAPI/Streaming/channels/<id>/requestKeyFrame, on a thread of its
 *     own (key_job_t); a device that answers it is not supported (404,
 *     notSupport) is not asked again.
 * None ever costs the video: a refusal is logged once and the stream
 * goes on.
 *
 * Hikvision's SDK protocol (TCP 8000) is not used: see hik_proto.h and
 * docs/hikvision.md.
 */
#define _DEFAULT_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "cam_events.h"
#include "det_box.h"
#include "hik_isapi.h"
#include "hik_proto.h"
#include "key_req.h"
#include "log.h"
#include "rec_fmt.h"
#include "source.h"
#include "vg_thread.h"

extern const source_ops_t source_rtsp_ops;

#define SYNC_EVERY_S  (12 * 3600)
#define IDLE_MS       90000         /* devices send a keep-alive (videoloss inactive) about every 10 s */
#define RETRY_MIN_S   5
#define RETRY_MAX_S   60

typedef struct {
    void         *rtsp;             /* the RTSP driver's priv */
    source_t     *s;                /* the source (its thread's) */
    cam_addr_t    hik;              /* the camera as configured */
    cam_addr_t    rtsp_addr;        /* the same as RTSP */
    pthread_t     th;
    int           th_up;
    volatile int  quit;
    int           ev_reported;      /* events of this source reported (to clear) */
    int           ev_told;          /* the alert stream's failure logged */
    time_t        synced_at;
    int           sync_told;
    key_job_t     kjob;             /* the keyframe request */
    int           k_off, k_told;
} hik_src_t;

/* The RTSP driver's call with its priv in place. */
#define WITH_RTSP(s, h, expr)                                                                              \
    ({                                                                                                     \
        (s)->priv = (h)->rtsp;                                                                             \
        __typeof__(expr) r_ = (expr);                                                                      \
        (h)->rtsp = (s)->priv;                                                                             \
        (s)->priv = (h);                                                                                   \
        r_;                                                                                                \
    })

static int stopping(source_t *s, hik_src_t *h) { return h->quit || (s->stop && *s->stop); }

/* ---- events and the clock ----------------------------------------------------------------- */

typedef struct {
    source_t  *s;
    hik_src_t *h;
} ctx_t;

static int on_alert(void *u, const char *xml, size_t len)
{
    ctx_t *c = u;
    source_t *s = c->s;
    hik_src_t *h = c->h;
    if (stopping(s, h) || !s->events) return 1;
    hik_alert_t a;
    if (hik_alert_parse(xml, len, &a) < 0 || a.heartbeat || !a.types) return 0;
    /* A recorder says every channel's: this one's only. A camera says none
     * (or 1). */
    if (a.channel && a.channel != h->hik.channel + 1) return 0;
    cam_event_report(s->index, a.types, a.what == CAM_EV_STOP ? CAM_EV_STOP : CAM_EV_PULSE, CAM_EV_SRC_HIK, a.type);
    if (a.has_region && a.what != CAM_EV_STOP)
        det_box_report(s->index, rec_event_of_bit(__builtin_ctz(a.types)), &a.region, DET_BOX_REGION);
    h->ev_reported = 1;
    /* The clock's turn comes back through the stream's end. */
    return s->time_sync && time(NULL) - h->synced_at >= SYNC_EVERY_S;
}

static void events_clear(source_t *s, hik_src_t *h)
{
    if (h->ev_reported) cam_events_clear(s->index, CAM_EV_SRC_HIK);
    h->ev_reported = 0;
}

static void time_sync(source_t *s, hik_src_t *h, hik_conn_t *c)
{
    char err[128], tz[48] = "", body[384];
    snap_jpeg_t a;
    int st;
    h->synced_at = time(NULL);
    hik_rc_t rc = hik_request(c, "GET", "/ISAPI/System/time", NULL, 5000, &a, &st, err, sizeof err);
    if (rc == HIK_OK) {
        disc_xml_text((const char *)a.p, a.len, "timeZone", tz, sizeof tz, NULL);
        snap_jpeg_free(&a);
        if (!hik_time_xml(body, sizeof body, time(NULL), tz)) rc = HIK_EFAIL;
        else rc = hik_request(c, "PUT", "/ISAPI/System/time", body, 5000, &a, &st, err, sizeof err);
        snap_jpeg_free(&a);
    }
    if (rc == HIK_OK) {
        if (h->sync_told != 1) vg_log("CAM%d %s: its clock set to the recorder's", s->index + 1, c->host);
        h->sync_told = 1;
    } else if (h->sync_told != 2) {
        vg_log("CAM%d %s: its clock could not be set (%s)", s->index + 1, c->host, err);
        h->sync_told = 2;
    }
}

static void *ctl_main(void *arg)
{
    vg_thread_name("hik-ctl");
    hik_src_t *h = arg;
    source_t *s = h->s;
    hik_conn_t c;
    if (hik_conn_init(&c, &h->hik, &h->quit) < 0) return NULL;
    ctx_t ctx = { s, h };
    int wait_s = RETRY_MIN_S;
    while (!stopping(s, h)) {
        if (s->time_sync && time(NULL) - h->synced_at >= SYNC_EVERY_S) time_sync(s, h, &c);
        if (!s->events) {
            events_clear(s, h);
            sleep(1);
            continue;
        }
        char err[128];
        hik_rc_t rc = hik_alert_stream(&c, IDLE_MS, on_alert, &ctx, err, sizeof err);
        if (stopping(s, h)) break;
        if (rc != HIK_OK) {
            if (!h->ev_told)
                vg_log("CAM%d %s: its events (ISAPI alert stream): %s", s->index + 1, c.host, err);
            h->ev_told = 1;
            events_clear(s, h);
            /* A device without the alert stream is not asked again and again. */
            if (rc == HIK_ENOTSUP || rc == HIK_ELOCKED) wait_s = RETRY_MAX_S;
            for (int i = 0; i < wait_s && !stopping(s, h); ++i) sleep(1);
            wait_s = wait_s * 2 > RETRY_MAX_S ? RETRY_MAX_S : wait_s * 2;
        } else {
            h->ev_told = 0;
            wait_s = RETRY_MIN_S;
        }
    }
    events_clear(s, h);
    hik_conn_wipe(&c);
    return NULL;
}

static void ctl_stop(hik_src_t *h)
{
    if (!h->th_up) return;
    h->quit = 1;
    pthread_join(h->th, NULL);
    h->th_up = 0;
}

/* ---- the source --------------------------------------------------------------------------- */

static int hik_create(source_t *s)
{
    hik_src_t *h = calloc(1, sizeof *h);
    if (!h) return -1;
    h->hik = s->addr;
    h->rtsp_addr = s->addr;
    snprintf(h->rtsp_addr.protocol, sizeof h->rtsp_addr.protocol, "rtsp");
    h->rtsp_addr.port = cam_port(&s->addr);
    if (!h->rtsp_addr.user[0]) snprintf(h->rtsp_addr.user, sizeof h->rtsp_addr.user, "admin");
    hik_rtsp_path(s->addr.channel, cam_stream_sub(&s->addr), h->rtsp_addr.path, sizeof h->rtsp_addr.path);
    h->rtsp_addr.sub_path[0] = 0;
    /* The RTSP driver reads s->addr: the RTSP form while it is made. */
    s->addr = h->rtsp_addr;
    int rc = source_rtsp_ops.create(s);
    s->addr = h->hik;
    if (rc < 0) {
        cam_addr_wipe(&h->hik);
        cam_addr_wipe(&h->rtsp_addr);
        free(h);
        return -1;
    }
    h->rtsp = s->priv;
    s->priv = h;
    return 0;
}

static int hik_open(source_t *s)
{
    hik_src_t *h = s->priv;
    int rc = WITH_RTSP(s, h, source_rtsp_ops.open(s));
    s->key_how = "ISAPI requestKeyFrame";
    h->k_off = 0;                   /* asked again on each connection */
    h->kjob.k = &s->key;
    if (rc == 0 && !h->th_up) {
        h->quit = 0;
        h->synced_at = 0;
        h->s = s;
        h->th_up = pthread_create(&h->th, NULL, ctl_main, h) == 0;
        if (!h->th_up) vg_log("CAM%d: no thread for its ISAPI events and clock", s->index + 1);
    }
    return rc;
}

static int hik_poll(source_t *s, au_emit_fn emit, void *user)
{
    hik_src_t *h = s->priv;
    return WITH_RTSP(s, h, source_rtsp_ops.poll(s, emit, user));
}

static int key_job(void *arg, const volatile int *quit)
{
    hik_src_t *h = arg;
    source_t *s = h->s;
    hik_conn_t c;
    if (hik_conn_init(&c, &h->hik, quit) < 0) return 1;
    char path[96], err[128];
    hik_keyframe_path(h->hik.channel, cam_stream_sub(&h->hik), path, sizeof path);
    snap_jpeg_t a = { 0 };
    int st = 0;
    hik_rc_t rc = hik_request(&c, "PUT", path, NULL, 2000, &a, &st, err, sizeof err);
    snap_jpeg_free(&a);
    hik_conn_wipe(&c);
    /* A login refused or locked is not asked again on this connection:
     * each request would spend one of the account's attempts. */
    int stop = rc == HIK_ENOTSUP || rc == HIK_EAUTH || rc == HIK_ELOCKED;
    if (rc != HIK_OK && !h->k_told) {
        vg_log("CAM%d %s: keyframe request (ISAPI): %s%s", s->index + 1, h->hik.host, err,
               stop ? "; not asked again" : "");
        h->k_told = 1;
    }
    return rc == HIK_OK ? 0 : stop ? 1 : -1;
}

static int hik_keyframe(source_t *s)
{
    hik_src_t *h = s->priv;
    int last;
    if (key_job_result(&h->kjob, &last) && last > 0) h->k_off = 1;
    if (h->k_off) return -1;
    h->s = s;
    return key_job_start(&h->kjob, key_job, h, NULL);
}

static void hik_close(source_t *s)
{
    hik_src_t *h = s->priv;
    if (!h) return;
    key_job_stop(&h->kjob);
    ctl_stop(h);
    s->priv = h->rtsp;
    source_rtsp_ops.close(s);
    h->rtsp = s->priv;
    s->priv = h;
}

static void hik_destroy(source_t *s)
{
    hik_src_t *h = s->priv;
    if (!h) return;
    key_job_stop(&h->kjob);
    ctl_stop(h);
    s->priv = h->rtsp;
    source_rtsp_ops.destroy(s);
    cam_addr_wipe(&h->hik);
    cam_addr_wipe(&h->rtsp_addr);
    free(h);
    s->priv = NULL;
}

/* The channel's name as the device gives it (an NVR's InputProxy channel
 * or the camera's own input), over ISAPI. */
static int hik_title(source_t *s)
{
    hik_src_t *h = s->priv;
    hik_conn_t c;
    s->title[0] = 0;
    if (hik_conn_init(&c, &h->hik, s->stop) < 0) {
        snprintf(s->err, sizeof s->err, "not a usable address");
        return -1;
    }
    static const char *const paths[] = { "/ISAPI/ContentMgmt/InputProxy/channels",
                                         "/ISAPI/System/Video/inputs/channels" };
    int rc = -1;
    for (size_t i = 0; i < sizeof paths / sizeof paths[0] && rc < 0; ++i) {
        snap_jpeg_t a;
        int st, ids[64];
        char names[64][32], err[128];
        if (hik_request(&c, "GET", paths[i], NULL, 5000, &a, &st, err, sizeof err) != HIK_OK) {
            snprintf(s->err, sizeof s->err, "%.150s", err);
            continue;
        }
        int n = hik_channels_parse((const char *)a.p, a.len, ids, names, 64);
        snap_jpeg_free(&a);
        for (int k = 0; k < n; ++k)
            if (ids[k] == h->hik.channel + 1) {
                snprintf(s->title, sizeof s->title, "%.31s", names[k]);
                rc = 0;
            }
        if (n >= 0 && rc < 0) rc = 0;           /* answered, no name for this channel */
    }
    hik_conn_wipe(&c);
    return rc;
}

const source_ops_t source_hik_ops = {
    .scheme  = "hikvision",
    .create  = hik_create,
    .open    = hik_open,
    .poll    = hik_poll,
    .close   = hik_close,
    .destroy = hik_destroy,
    .title   = hik_title,
    .keyframe = hik_keyframe,
};
