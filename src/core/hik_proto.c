/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hik_proto.c — Hikvision's SADP and ISAPI formats (see hik_proto.h). */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cam_events.h"
#include "channel.h"
#include "hik_proto.h"

/* ---- helpers ------------------------------------------------------------------- */

static int text(const char *xml, size_t len, const char *tag, char *out, size_t cap)
{
    if (cap) out[0] = 0;
    return disc_xml_text(xml, len, tag, out, cap, NULL);
}

static int num(const char *xml, size_t len, const char *tag, int *out)
{
    char v[24];
    if (text(xml, len, tag, v, sizeof v) < 0 || !v[0]) return -1;
    char *e;
    long n = strtol(v, &e, 10);
    if (*e || n < -1000000 || n > 1000000) return -1;
    *out = (int)n;
    return 0;
}

static int is_true(const char *v) { return !strcasecmp(v, "true") || !strcmp(v, "1"); }

/* `xml` holds an element named `local` (any prefix): its start tag is there. */
static int has_element(const char *xml, size_t len, const char *local)
{
    size_t ll = strlen(local);
    for (const char *p = xml; p && (size_t)(p - xml) + ll + 2 <= len; ++p) {
        p = memchr(p, '<', len - (size_t)(p - xml));
        if (!p) return 0;
        const char *n = p + 1;
        const char *end = xml + len;
        const char *colon = n;
        while (colon < end && (isalnum((unsigned char)*colon) || *colon == '_' || *colon == '-')) ++colon;
        if (colon < end && *colon == ':') n = colon + 1;
        if ((size_t)(end - n) > ll && !memcmp(n, local, ll) &&
            (n[ll] == '>' || n[ll] == ' ' || n[ll] == '/' || n[ll] == '\t' || n[ll] == '\r' || n[ll] == '\n'))
            return 1;
    }
    return 0;
}

size_t hik_xml_escape(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    for (; *in; ++in) {
        const char *r = *in == '&' ? "&amp;" : *in == '<' ? "&lt;" : *in == '>' ? "&gt;"
                      : *in == '"' ? "&quot;" : *in == '\'' ? "&apos;" : NULL;
        size_t n = r ? strlen(r) : 1;
        if (o + n >= cap) return 0;
        if (r) memcpy(out + o, r, n);
        else out[o] = *in;
        o += n;
    }
    if (o >= cap) return 0;
    out[o] = 0;
    return o;
}

/* ---- SADP ----------------------------------------------------------------------- */

size_t hik_sadp_probe(char *buf, size_t cap, const char *uuid)
{
    int n = snprintf(buf, cap, "<?xml version=\"1.0\" encoding=\"utf-8\"?><Probe><Uuid>%s</Uuid>"
                               "<Types>inquiry</Types></Probe>", uuid);
    return n > 0 && (size_t)n < cap ? (size_t)n : 0;
}

int hik_sadp_parse(const char *xml, size_t len, disc_device_t *d)
{
    memset(d, 0, sizeof *d);
    d->dhcp = -1;
    if (!has_element(xml, len, "ProbeMatch")) return -1;
    char v[64];
    if (text(xml, len, "IPv4Address", v, sizeof v) < 0 || !v[0] || strlen(v) >= sizeof d->ip) return -1;
    snprintf(d->ip, sizeof d->ip, "%s", v);
    text(xml, len, "IPv4SubnetMask", d->mask, sizeof d->mask);
    text(xml, len, "IPv4Gateway", d->gateway, sizeof d->gateway);
    /* "c0-56-e3-fe-42-92" as the other protocols give it. */
    if (text(xml, len, "MAC", v, sizeof v) == 0 && strlen(v) == 17) {
        for (int i = 0; i < 17; ++i) d->mac[i] = v[i] == '-' ? ':' : (char)tolower((unsigned char)v[i]);
        d->mac[17] = 0;
    }
    if (text(xml, len, "DHCP", v, sizeof v) == 0 && v[0]) d->dhcp = is_true(v);
    int n;
    if (num(xml, len, "HttpPort", &n) == 0 && n > 0 && n < 65536) d->http_port = n;
    if (num(xml, len, "CommandPort", &n) == 0 && n > 0 && n < 65536) d->sdk_port = n;
    int analog = 0, digital = 0;
    num(xml, len, "AnalogChannelNum", &analog);
    num(xml, len, "DigitalChannelNum", &digital);
    if (analog < 0) analog = 0;
    if (digital < 0) digital = 0;
    d->channels = analog + digital > 0 ? analog + digital : 1;
    if (text(xml, len, "Activated", v, sizeof v) == 0 && v[0] && !is_true(v)) d->inactive = 1;
    snprintf(d->vendor, sizeof d->vendor, "Hikvision");
    text(xml, len, "DeviceDescription", d->model, sizeof d->model);
    /* Only the name it was given: the Channels page shows it as the host
     * name beside the model, and a channel's name falls back to the model
     * by itself (device_name, discovery.c). */
    if (text(xml, len, "DeviceName", d->name, sizeof d->name) < 0) d->name[0] = 0;
    text(xml, len, "DeviceSN", d->serial, sizeof d->serial);
    text(xml, len, "SoftwareVersion", d->version, sizeof d->version);
    text(xml, len, "Uuid", d->uuid, sizeof d->uuid);
    d->protos = DISC_SADP;
    return 0;
}

/* ---- names and paths ----------------------------------------------------------------- */

int hik_stream_id(int ch0, int sub) { return (ch0 + 1) * 100 + (sub ? 2 : 1); }

void hik_rtsp_path(int ch0, int sub, char *out, size_t cap)
{
    snprintf(out, cap, "/Streaming/Channels/%d", hik_stream_id(ch0, sub));
}

void hik_keyframe_path(int ch0, int sub, char *out, size_t cap)
{
    snprintf(out, cap, "/ISAPI/Streaming/channels/%d/requestKeyFrame", hik_stream_id(ch0, sub));
}

void hik_snapshot_url(const char *host, int port, int ch0, int sub, char *out, size_t cap)
{
    int v6 = strchr(host, ':') != NULL;
    char p[16] = "";
    if (port > 0 && port != HIK_HTTP_PORT) snprintf(p, sizeof p, ":%d", port);
    snprintf(out, cap, "http://%s%s%s%s/ISAPI/Streaming/channels/%d/picture", v6 ? "[" : "", host, v6 ? "]" : "", p,
             hik_stream_id(ch0, sub));
}

/* ---- ISAPI answers -------------------------------------------------------------------- */

int hik_devinfo_parse(const char *xml, size_t len, hik_devinfo_t *out)
{
    memset(out, 0, sizeof *out);
    if (!has_element(xml, len, "DeviceInfo")) return -1;
    text(xml, len, "deviceName", out->name, sizeof out->name);
    text(xml, len, "model", out->model, sizeof out->model);
    text(xml, len, "serialNumber", out->serial, sizeof out->serial);
    char mac[24];
    if (text(xml, len, "macAddress", mac, sizeof mac) == 0 && strlen(mac) == 17) {
        for (int i = 0; i < 17; ++i) out->mac[i] = mac[i] == '-' ? ':' : (char)tolower((unsigned char)mac[i]);
        out->mac[17] = 0;
    }
    char fw[32], date[24];
    text(xml, len, "firmwareVersion", fw, sizeof fw);
    text(xml, len, "firmwareReleasedDate", date, sizeof date);
    snprintf(out->firmware, sizeof out->firmware, "%s%s%s", fw, fw[0] && date[0] ? " " : "", date);
    text(xml, len, "deviceType", out->type, sizeof out->type);
    return 0;
}

int hik_channels_parse(const char *xml, size_t len, int *ids, char (*names)[32], int max)
{
    const char *item = has_element(xml, len, "InputProxyChannelList") ? "InputProxyChannel"
                     : has_element(xml, len, "VideoInputChannelList") ? "VideoInputChannel" : NULL;
    if (!item) return -1;
    char open[40], close[40];
    snprintf(open, sizeof open, "<%s", item);
    snprintf(close, sizeof close, "</%s>", item);
    size_t ol = strlen(open), cl = strlen(close);
    int n = 0;
    for (size_t at = 0; n < max && at < len;) {
        const char *s = NULL;
        /* "<InputProxyChannel>" or "<InputProxyChannel version=..>", not the List. */
        for (const char *p = xml + at; p && p + ol < xml + len; p = memchr(p + 1, '<', (size_t)(xml + len - p - 1))) {
            if (!memcmp(p, open, ol) && (p[ol] == '>' || p[ol] == ' ')) {
                s = p;
                break;
            }
        }
        if (!s) break;
        const char *e = NULL;
        for (const char *p = s; p + cl <= xml + len; ++p)
            if (!memcmp(p, close, cl)) {
                e = p;
                break;
            }
        if (!e) break;
        size_t el = (size_t)(e - s);
        int id;
        if (num(s, el, "id", &id) == 0 && id > 0) {
            ids[n] = id;
            text(s, el, "name", names[n], 32);
            ++n;
        }
        at = (size_t)(e + cl - xml);
    }
    return n;
}

int hik_status_parse(const char *xml, size_t len, int *code, char *sub, size_t cap)
{
    if (cap) sub[0] = 0;
    if (!has_element(xml, len, "ResponseStatus") || num(xml, len, "statusCode", code) < 0) return -1;
    text(xml, len, "subStatusCode", sub, cap);
    return 0;
}

int hik_lock_parse(const char *xml, size_t len, int *locked, int *unlock_s, int *retries)
{
    *locked = 0;
    *unlock_s = 0;
    *retries = -1;
    if (!has_element(xml, len, "userCheck")) return -1;
    char v[16];
    if (text(xml, len, "lockStatus", v, sizeof v) == 0) *locked = !strcasecmp(v, "lock");
    num(xml, len, "unlockTime", unlock_s);
    num(xml, len, "retryLoginTime", retries);
    return 0;
}

/* eventType -> CH_EV_*. The names are those ISAPI's EventNotificationAlert
 * gives (Hikvision ISAPI: "Event"; Home Assistant's hikvision binary
 * sensors and pyhik's SENSOR_MAP list the same). */
static const struct {
    const char *type;
    unsigned ev;
} k_events[] = {
    { "VMD", CH_EV_MOTION },
    { "motion", CH_EV_MOTION },
    { "videoloss", CH_EV_VIDEO_LOSS },
    { "tamperdetection", CH_EV_TAMPER },
    { "shelteralarm", CH_EV_TAMPER },
    { "defocus", CH_EV_TAMPER },
    { "scenechangedetection", CH_EV_TAMPER },
    { "linedetection", CH_EV_LINE },
    { "fielddetection", CH_EV_INTRUSION },
    { "regionEntrance", CH_EV_INTRUSION },
    { "regionExiting", CH_EV_INTRUSION },
    { "IO", CH_EV_ALARM_IN },
    { "facedetection", CH_EV_FACE },
    { "faceSnap", CH_EV_FACE },
    { "humanRecognition", CH_EV_HUMAN },
    { "vehicledetection", CH_EV_VEHICLE },
    { "ANPR", CH_EV_VEHICLE },
    { "PIR", CH_EV_MOTION },
    { "unattendedBaggage", CH_EV_OTHER },
    { "attendedBaggage", CH_EV_OTHER },
    { "audioexception", CH_EV_OTHER },
    { "loitering", CH_EV_OTHER },
    { "parking", CH_EV_OTHER },
    { "group", CH_EV_OTHER },
    { "rapidMove", CH_EV_OTHER },
};

unsigned hik_event_type(const char *type)
{
    for (size_t i = 0; i < sizeof k_events / sizeof k_events[0]; ++i)
        if (!strcasecmp(type, k_events[i].type)) return k_events[i].ev;
    return 0;
}

int hik_alert_parse(const char *xml, size_t len, hik_alert_t *out)
{
    memset(out, 0, sizeof *out);
    if (!has_element(xml, len, "EventNotificationAlert")) return -1;
    if (text(xml, len, "eventType", out->type, sizeof out->type) < 0 || !out->type[0]) return -1;
    char st[16];
    text(xml, len, "eventState", st, sizeof st);
    out->what = !strcasecmp(st, "inactive") ? CAM_EV_STOP : CAM_EV_START;
    int ch = 0;
    if (num(xml, len, "channelID", &ch) < 0 || ch < 1) {
        ch = 0;
        if (num(xml, len, "dynChannelID", &ch) < 0 || ch < 1) ch = 0;
    }
    int io = 0;
    if (!ch && num(xml, len, "inputIOPortID", &io) == 0 && io > 0) ch = 1;
    out->channel = ch;
    out->types = hik_event_type(out->type);
    out->heartbeat = !strcasecmp(out->type, "videoloss") && out->what == CAM_EV_STOP && !ch;
    size_t r0, r1;
    if (disc_xml_elem(xml, len, "DetectionRegionEntry", 0, NULL, &r0, &r1, NULL) == 0) {
        const char *r = xml + r0;
        size_t rl = r1 - r0, from = 0, c0, c1, after;
        int n = 0, x0 = 1000, y0 = 1000, x1 = 0, y1 = 0;
        while (disc_xml_elem(r, rl, "RegionCoordinates", from, NULL, &c0, &c1, &after) == 0) {
            from = after;
            int x, y;
            if (num(r + c0, c1 - c0, "positionX", &x) < 0 || num(r + c0, c1 - c0, "positionY", &y) < 0) continue;
            if (x < 0 || x > 1000 || y < 0 || y > 1000) continue;
            if (x < x0) x0 = x;
            if (x > x1) x1 = x;
            if (y < y0) y0 = y;
            if (y > y1) y1 = y;
            ++n;
        }
        /* a line's two points: a box a hundredth across */
        if (n >= 2) {
            if (x1 - x0 < 10) {
                x1 = x0 + 10 > 1000 ? 1000 : x0 + 10;
                x0 = x1 - 10;
            }
            if (y1 - y0 < 10) {
                y1 = y0 + 10 > 1000 ? 1000 : y0 + 10;
                y0 = y1 - 10;
            }
            out->has_region = det_box_corners(&out->region, x0, 1000 - y1, x1, 1000 - y0, 1000, 1000) == 0;
        }
    }
    return 0;
}

int hik_alert_next(const char *buf, size_t len, size_t *pos, size_t *start, size_t *end)
{
    static const char open[] = "<EventNotificationAlert", close[] = "</EventNotificationAlert>";
    const size_t ol = sizeof open - 1, cl = sizeof close - 1;
    size_t at = *pos;
    for (;;) {
        const char *s = NULL;
        for (const char *p = buf + at; p + ol <= buf + len; ++p)
            if (*p == '<' && !memcmp(p, open, ol) && (p + ol == buf + len || p[ol] == '>' || p[ol] == ' ')) {
                s = p;
                break;
            }
        if (!s) {
            /* Nothing begins here: keep only a tail that may be the start
             * of one. */
            *pos = len > ol ? len - ol : 0;
            if (*pos < at) *pos = at;
            return 0;
        }
        const char *e = NULL;
        for (const char *p = s; p + cl <= buf + len; ++p)
            if (*p == '<' && !memcmp(p, close, cl)) {
                e = p;
                break;
            }
        if (!e) {
            *pos = (size_t)(s - buf);
            return 0;
        }
        *start = (size_t)(s - buf);
        *end = (size_t)(e + cl - buf);
        *pos = *end;
        return 1;
    }
}

/* ---- PTZ ------------------------------------------------------------------------------- */

static int clamp100(int v) { return v < -100 ? -100 : v > 100 ? 100 : v; }

size_t hik_ptz_data(char *out, size_t cap, int pan, int tilt, int zoom)
{
    int n = snprintf(out, cap, "<?xml version=\"1.0\" encoding=\"UTF-8\"?><PTZData><pan>%d</pan><tilt>%d</tilt>"
                               "<zoom>%d</zoom></PTZData>", clamp100(pan), clamp100(tilt), clamp100(zoom));
    return n > 0 && (size_t)n < cap ? (size_t)n : 0;
}

size_t hik_ptz_preset_xml(char *out, size_t cap, int id, const char *name)
{
    char esc[3 * 32 * 6];
    if (!hik_xml_escape(name ? name : "", esc, sizeof esc) && name && *name) return 0;
    if (!name || !*name) esc[0] = 0;
    int n = snprintf(out, cap, "<?xml version=\"1.0\" encoding=\"UTF-8\"?><PTZPreset><id>%d</id>"
                               "<presetName>%s</presetName></PTZPreset>", id, esc[0] ? esc : "");
    return n > 0 && (size_t)n < cap ? (size_t)n : 0;
}

int hik_presets_parse(const char *xml, size_t len, hik_preset_t *out, int max)
{
    if (!has_element(xml, len, "PTZPresetList")) return -1;
    static const char open[] = "<PTZPreset", close[] = "</PTZPreset>";
    const size_t ol = sizeof open - 1, cl = sizeof close - 1;
    int n = 0;
    const char *p = xml, *end = xml + len;
    while (n < max) {
        const char *s = NULL;
        for (; p + ol < end; ++p)
            if (*p == '<' && !memcmp(p, open, ol) && (p[ol] == '>' || p[ol] == ' ')) {
                s = p;
                break;
            }
        if (!s) break;
        const char *e = NULL;
        for (const char *q = s; q + cl <= end; ++q)
            if (*q == '<' && !memcmp(q, close, cl)) {
                e = q;
                break;
            }
        if (!e) break;
        size_t el = (size_t)(e - s);
        int id;
        char en[8];
        int enabled = text(s, el, "enabled", en, sizeof en) < 0 || !en[0] || is_true(en);
        if (enabled && num(s, el, "id", &id) == 0 && id > 0) {
            out[n].id = id;
            text(s, el, "presetName", out[n].name, sizeof out[n].name);
            ++n;
        }
        p = e + cl;
    }
    return n;
}

/* ---- time -------------------------------------------------------------------------------- */

int hik_tz_offset(const char *tz, long *east_s)
{
    /* A name of letters, then the POSIX offset: west positive. */
    const char *p = tz;
    while (*p && isalpha((unsigned char)*p)) ++p;
    if (p == tz) return -1;
    if (!*p) {
        *east_s = 0;
        return 0;
    }
    int sign = 1;
    if (*p == '+' || *p == '-') sign = *p++ == '-' ? -1 : 1;
    if (!isdigit((unsigned char)*p)) return -1;
    long h = strtol(p, (char **)&p, 10), m = 0, s = 0;
    if (*p == ':') m = strtol(p + 1, (char **)&p, 10);
    if (*p == ':') s = strtol(p + 1, (char **)&p, 10);
    if (h > 14 || m > 59 || s > 59) return -1;
    /* POSIX: "CST-8" is 8 hours east of UTC. */
    *east_s = -sign * (h * 3600 + m * 60 + s);
    return 0;
}

size_t hik_time_xml(char *out, size_t cap, time_t t, const char *tz)
{
    long east = 0;
    if (!tz || !*tz || hik_tz_offset(tz, &east) < 0) {
        tz = "UTC+00:00:00";
        east = 0;
    }
    time_t lt = t + east;
    struct tm g;
    gmtime_r(&lt, &g);
    char esc[64];
    if (!hik_xml_escape(tz, esc, sizeof esc)) return 0;
    int n = snprintf(out, cap,
                     "<?xml version=\"1.0\" encoding=\"UTF-8\"?><Time><timeMode>manual</timeMode>"
                     "<localTime>%04d-%02d-%02dT%02d:%02d:%02d</localTime><timeZone>%s</timeZone></Time>",
                     g.tm_year + 1900, g.tm_mon + 1, g.tm_mday, g.tm_hour, g.tm_min, g.tm_sec, esc);
    return n > 0 && (size_t)n < cap ? (size_t)n : 0;
}
