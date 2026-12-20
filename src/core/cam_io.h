/* SPDX-License-Identifier: GPL-3.0-or-later */
/* cam_io.h — what a camera says it reports, and its alarm outputs
 * (relays): asked of the camera in its own protocol, kept per channel
 * until the camera changes or somebody asks again (Events > Camera
 * events' Refresh, the API), and its outputs switched for the alarm
 * rules' camera_out action (alarm.h).
 *
 *   NETIP    SystemFunction (Ability 1360): AlarmFunction's MotionDetect,
 *            BlindDetect (tamper), LossDetect, HumanDection /
 *            HumanPedDetection, PEAInHumanPed (lines and fields),
 *            FaceDetection, CarShapeDetection; SystemInfo (1020):
 *            AlarmInChannel, AlarmOutChannel. An output: ConfigGet /
 *            ConfigSet of Alarm.AlarmOut, the output's AlarmOutType to
 *            manual and AlarmOutStatus "OPEN", and back (Xiongmai's
 *            "configuration exchange format" V2.0, 2.4 AlarmOut: types
 *            ConfigAlarm / ManualAlarm / ClosedAlarm; its "DVR interface
 *            protocol" V1.0 shows them as AUTO / MANUAL: whichever the
 *            camera answers with is written back).
 *   ONVIF    the events service's GetEventProperties: the topics it can
 *            send, each read as onvif_ev_topic_type reads a
 *            notification's; the device service's GetRelayOutputs and
 *            SetRelayOutputState (LogicalState active / inactive; ONVIF
 *            Core, Device IO in the device service).
 *   Dahua    configManager.getConfig of MotionDetect, BlindDetect,
 *            LossDetect, Alarm (its inputs), AlarmOut (its outputs),
 *            VideoAnalyseRule (lines and fields): a table the device has
 *            is a kind it has, one it refuses a kind it has not. An
 *            output: AlarmOut[n].Mode 1 (on), and back to what it was
 *            (0 the device's own rules, 2 off), as the HTTP API's
 *            configManager.cgi documents the table.
 *   Hikvision  ISAPI GET /ISAPI/Event/capabilities (its isSupport...
 *            flags), /ISAPI/System/IO/inputs and outputs; an output:
 *            PUT /ISAPI/System/IO/outputs/<id>/trigger, IOPortData's
 *            outputState high / low.
 * A kind the answer does not mention is not known ("said" has no bit
 * for it): the pages fall back to what the protocol can send. Which
 * protocol: the one the camera's events come from (cameras[].events;
 * auto: NETIP for netip, Dahua's for dahua, ISAPI for hikvision, ONVIF
 * for rtsp); events off or majestic: none asked.
 *
 * One worker thread does the calls, one at a time, an output's before any
 * question; each call on a fresh connection with its own time limits.
 * The cameras are detection's (det_camera, detect.h): nothing is copied
 * here but a fingerprint of each, so a camera changed is asked again.
 * Any thread may call these; none blocks on the network.
 */
#ifndef CAM_IO_H
#define CAM_IO_H

#include <stddef.h>
#include <time.h>

#include "channel.h"

typedef enum {
    CIO_UNKNOWN = 0,                /* not asked yet */
    CIO_BUSY,                       /* being asked */
    CIO_KNOWN,                      /* the camera answered */
    CIO_NONE,                       /* nothing to ask: no camera, events off or majestic, an analog input */
    CIO_ERROR,                      /* it could not be asked: `error` */
} cio_state_t;
const char *cio_state_name(int s);  /* "unknown", "busy", "known", "none", "error" */

typedef struct {
    int      state;                 /* cio_state_t */
    unsigned events;                /* CH_EV_* the camera says it reports */
    unsigned said;                  /* CH_EV_* its answer covered; the others are not known */
    int      inputs, outputs;       /* its alarm inputs and outputs; -1 not said */
    char     via[16];               /* "netip", "onvif", "dahua", "hikvision" */
    time_t   when;                  /* when it answered (or failed) */
    char     error[96];
    unsigned gen;                   /* moves with every change */
} cio_caps_t;

/* What is known of channel `ch` (0-based) now. A channel never asked, or
 * whose camera changed since, is asked now (queued) unless `ask` is 0. */
void cam_io_caps(int ch, int ask, cio_caps_t *out);
/* Ask channel `ch` again (-1: every channel with a camera). 0, or -1 (the
 * queue is full, no such channel). */
int  cam_io_refresh(int ch);

/* Channel `ch`'s camera's alarm output `n` (0-based) on or off. Queued;
 * the outcome is logged. 0, or -1. */
int  cam_io_output(int ch, int n, int on);

/* Tests: channel `ch`'s answer is `c` whatever its camera (NULL: asked
 * again as any other's). */
void cam_io_put(int ch, const cio_caps_t *c);

/* Stop the worker (a call in flight gives up). */
void cam_io_shutdown(void);

/* ---- the wire (pure, for tests) ---------------------------------------------------------- */

struct cJSON;
/* NETIP: SystemFunction's object (or its AlarmFunction; may be NULL) and
 * SystemInfo's (may be NULL) into `c`'s events, said, inputs, outputs. */
void cio_netip_parse(const struct cJSON *sysfn, const struct cJSON *sysinfo, cio_caps_t *c);
/* NETIP: Alarm.AlarmOut's array with output `n` switched on (manual,
 * OPEN; its type before into *saved: 0 the camera's own rules, 1 manual,
 * 2 closed) or off (back to *saved's type, CLOSE), in the words the
 * camera used. 0, or -1 (no such output). */
int  cio_netip_out(struct cJSON *arr, int n, int on, int *saved);

/* ONVIF: the topics of a GetEventPropertiesResponse into `c`'s events
 * (and said: every kind but those an object detector's classes may be,
 * and "other", unless a topic of their own named them). The number of
 * topics, -1 when it has no TopicSet. */
int  cio_onvif_topics(const char *xml, size_t len, cio_caps_t *c);
/* ONVIF: the RelayOutputs' tokens of a GetRelayOutputsResponse, up to
 * `max`. How many. */
int  cio_onvif_relays(const char *xml, size_t len, char tok[][64], int max);

/* Hikvision: /ISAPI/Event/capabilities into `c`'s events and said. */
void cio_hik_events(const char *xml, size_t len, cio_caps_t *c);
/* Hikvision: an IOInputPortList or IOOutputPortList: the ports' ids, up
 * to `max`. How many (-1: neither list). */
int  cio_hik_ports(const char *xml, size_t len, int *ids, int max);

/* Dahua: AlarmOut's table with output `n`'s Mode set to 1 (on; its Mode
 * before into *saved) or back to *saved (off). 0, or -1. */
int  cio_dahua_out(struct cJSON *table, int n, int on, int *saved);

/* The JSON of channel `ch`'s caps: {"channel", "state", "via", "when",
 * "error", "events": [...], "said": [...], "inputs", "outputs"}. */
struct cJSON *cio_caps_json(int ch, const cio_caps_t *c);

#endif /* CAM_IO_H */
