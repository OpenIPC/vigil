/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hik_proto.h — Hikvision's wire formats, as pure functions: no sockets
 * here (discovery.c, hik_isapi.c and source_hik.c do the talking). Every
 * parser takes untrusted bytes with their length and never reads past it.
 *
 * SADP (Search Active Devices Protocol, UDP 37020, multicast
 * 239.255.255.250). The search is an XML Probe,
 *   <?xml version="1.0" encoding="utf-8"?><Probe><Uuid>U</Uuid><Types>inquiry</Types></Probe>
 * and every device answers with a ProbeMatch (Uuid, Types inquiry,
 * DeviceType, DeviceDescription (the model), DeviceSN, CommandPort (the
 * SDK port, 8000), HttpPort, MAC (aa-bb-...), IPv4Address, IPv4SubnetMask,
 * IPv4Gateway, DHCP, AnalogChannelNum, DigitalChannelNum,
 * SoftwareVersion, DSPVersion, BootTime; newer firmware adds Activated,
 * DeviceName, SDKOverTLSPort, ...). Sources: sergei.nz "Reverse
 * engineering Hikvision SADP Tool" (captures of SADP Tool and a
 * DS-2CD2432F-IW), MatrixEditor/hiktools (sadp.py: the inquiry and the
 * newer fields).
 *
 * ISAPI (HTTP, Digest login; Hikvision's "ISAPI" documentation for IP
 * cameras and NVRs, as open clients use it: Home Assistant's hikvision
 * integration and pyhik (alertStream), hikvision-isapi clients on GitHub):
 *   GET  /ISAPI/System/deviceInfo                     DeviceInfo: deviceName,
 *        model, serialNumber, macAddress, firmwareVersion, deviceType
 *   GET  /ISAPI/ContentMgmt/InputProxy/channels       an NVR's IP channels
 *        (InputProxyChannel: id, name)
 *   GET  /ISAPI/System/Video/inputs/channels          a camera's or DVR's own
 *        (VideoInputChannel: id, name)
 *   GET  /ISAPI/Streaming/channels/<N0S>/picture      a JPEG (N the channel,
 *        S 1 main, 2 sub)
 *   GET  /ISAPI/Event/notification/alertStream        multipart, one
 *        EventNotificationAlert (eventType, eventState active/inactive,
 *        channelID or dynChannelID, inputIOPortID, eventDescription,
 *        activePostCount) per part, "videoloss" inactive as a heartbeat
 *   PUT  /ISAPI/PTZCtrl/channels/<N>/continuous       PTZData: pan, tilt,
 *        zoom, each -100..100 (all 0: stop)
 *   GET  /ISAPI/PTZCtrl/channels/<N>/presets          PTZPresetList
 *   PUT  /ISAPI/PTZCtrl/channels/<N>/presets/<P>/goto
 *   PUT  /ISAPI/PTZCtrl/channels/<N>/presets/<P>      PTZPreset: id, presetName
 *   DELETE /ISAPI/PTZCtrl/channels/<N>/presets/<P>
 *   PUT  /ISAPI/PTZCtrl/channels/<N>/patrols/<T>/start (stop)
 *   GET/PUT /ISAPI/System/time                        Time: timeMode,
 *        localTime, timeZone ("CST-8:00:00": POSIX sign, UTC+8)
 * A refused login answers 401; firmware that locks the account says so in
 * the body (userCheck: statusValue 401, lockStatus lock, unlockTime s,
 * retryLoginTime). Errors otherwise come as ResponseStatus (statusCode,
 * subStatusCode). Video is the device's own RTSP: /Streaming/Channels/<N0S>
 * on port 554, the same login.
 *
 * The SDK protocol on TCP 8000 (what HCNetSDK, iVMS-4200 and Hikvision's
 * NVRs speak) is not implemented: no open description of it exists, and
 * its login is RSA-protected on current firmware (Hikvision's NVR
 * communication matrix: "SDK service port, RSA"); see docs/hikvision.md.
 */
#ifndef HIK_PROTO_H
#define HIK_PROTO_H

#include "det_box.h"

#include <stddef.h>
#include <time.h>

#include "disc_proto.h"

#define HIK_SADP_UDP   37020
#define HIK_SADP_GROUP "239.255.255.250"
#define HIK_SDK_PORT   8000
#define HIK_HTTP_PORT  80
#define HIK_RTSP_PORT  554

/* ---- SADP ---------------------------------------------------------------- */

/* The inquiry with `uuid` (36 characters). Its length, 0 if it does not fit. */
size_t hik_sadp_probe(char *buf, size_t cap, const char *uuid);

/* A ProbeMatch into `d` (cleared first; protos DISC_SADP, vendor
 * "Hikvision", sdk_port its CommandPort, inactive when it says Activated
 * false). 0, or -1 if it is not one (a Probe echoed, not SADP). */
int hik_sadp_parse(const char *xml, size_t len, disc_device_t *d);

/* ---- names and paths -------------------------------------------------------- */

/* A stream's id: channel `ch0` (0-based) and the sub-stream: 101, 102,
 * 201, ... The RTSP path "/Streaming/Channels/101" of it. */
int  hik_stream_id(int ch0, int sub);
void hik_rtsp_path(int ch0, int sub, char *out, size_t cap);

/* Its keyframe request over ISAPI: "/ISAPI/Streaming/channels/101/requestKeyFrame" (a PUT). */
void hik_keyframe_path(int ch0, int sub, char *out, size_t cap);

/* Its JPEG over ISAPI: "http://host[:port]/ISAPI/Streaming/channels/101/picture"
 * (host an address or name; port 0 or 80: left out). */
void hik_snapshot_url(const char *host, int port, int ch0, int sub, char *out, size_t cap);

/* ---- ISAPI answers ---------------------------------------------------------- */

typedef struct {
    char name[64];                  /* deviceName */
    char model[64];
    char serial[64];
    char mac[18];
    char firmware[48];              /* firmwareVersion and firmwareReleasedDate */
    char type[24];                  /* deviceType: IPCamera, NVR, DVR, ... */
} hik_devinfo_t;

/* DeviceInfo. 0, or -1 when it is not one. */
int hik_devinfo_parse(const char *xml, size_t len, hik_devinfo_t *out);

/* An InputProxyChannelList or VideoInputChannelList: the channels' ids
 * (1-based, as the device numbers them) and names, at most `max`. The
 * count, or -1 when it is neither. */
int hik_channels_parse(const char *xml, size_t len, int *ids, char (*names)[32], int max);

/* A ResponseStatus: its statusCode (1 OK, 4 Invalid Operation, ...) and
 * subStatusCode ("notSupport", "badParameters", ...). 0, or -1. */
int hik_status_parse(const char *xml, size_t len, int *code, char *sub, size_t cap);

/* A 401's userCheck: *locked 1 with the seconds until it unlocks (0 not
 * said) and the logins left (-1 not said). 0 when it is one, else -1. */
int hik_lock_parse(const char *xml, size_t len, int *locked, int *unlock_s, int *retries);

typedef struct {
    char     type[32];              /* eventType: VMD, videoloss, tamperdetection, ... */
    int      what;                  /* CAM_EV_START (active), CAM_EV_STOP (inactive) */
    int      channel;               /* 1-based channelID / dynChannelID / inputIOPortID; 0 none */
    unsigned types;                 /* CH_EV_* bits (hik_event_type) */
    int      heartbeat;             /* "videoloss" inactive with no channel: the stream's keep-alive */
    /* A smart event's rule region (DetectionRegionList's first entry's
     * RegionCoordinates, positionX / positionY in 0..1000 with the origin
     * at the bottom left, ISAPI's normalised coordinates; not checked
     * against a device here): the rectangle around its points, where the
     * event was set to be found, not the object (det_box.h's
     * DET_BOX_REGION). */
    int       has_region;
    det_box_t region;
} hik_alert_t;

/* The CH_EV_* types of an eventType (case ignored); 0 for one vigil
 * does not take. */
unsigned hik_event_type(const char *type);

/* One EventNotificationAlert. 0, or -1 when it is not one. */
int hik_alert_parse(const char *xml, size_t len, hik_alert_t *out);

/* The next whole EventNotificationAlert element in buf[0..len), from
 * *pos: 1 with its bounds [*start, *end) and *pos past it; 0 when there is
 * none (yet): *pos is where to keep what came, the rest may be dropped. */
int hik_alert_next(const char *buf, size_t len, size_t *pos, size_t *start, size_t *end);

/* ---- PTZ ------------------------------------------------------------------- */

typedef struct {
    int  id;                        /* 1.. */
    char name[32];
} hik_preset_t;

/* PTZData for a continuous move, pan/tilt/zoom each -100..100. Length, or
 * 0 if it does not fit. */
size_t hik_ptz_data(char *out, size_t cap, int pan, int tilt, int zoom);
/* A PTZPreset (id, presetName) to store. */
size_t hik_ptz_preset_xml(char *out, size_t cap, int id, const char *name);
/* A PTZPresetList: the presets that are set (enabled true or not said). */
int hik_presets_parse(const char *xml, size_t len, hik_preset_t *out, int max);

/* ---- time ------------------------------------------------------------------- */

/* A timeZone ("CST-8:00:00", "UTC+05:30:00", "GMT0") as seconds east of
 * UTC (CST-8 is UTC+8: POSIX sign). 0, or -1 when unreadable. */
int hik_tz_offset(const char *tz, long *east_s);
/* The Time to PUT: manual, `t` as the device's local time in zone `tz`
 * (the one it has: kept, never changed). Length, or 0. */
size_t hik_time_xml(char *out, size_t cap, time_t t, const char *tz);

/* Text escaped for an XML element (& < > " '). Length, or 0 if it does not fit. */
size_t hik_xml_escape(const char *in, char *out, size_t cap);

#endif /* HIK_PROTO_H */
