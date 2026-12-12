/* SPDX-License-Identifier: GPL-3.0-or-later */
/* netip_proto.c — NETIP's header and media framing (see netip_proto.h). */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cJSON.h"
#include "cam_events.h"
#include "channel.h"
#include "md5.h"
#include "netip_proto.h"

static void put32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static uint32_t get32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

void netip_hdr_put(uint8_t out[NETIP_HDR_LEN], const netip_hdr_t *h)
{
    out[0] = 0xff;
    out[1] = h->version;
    out[2] = out[3] = 0;
    put32(out + 4, h->session);
    put32(out + 8, h->seq);
    out[12] = h->total;
    out[13] = h->cur;
    out[14] = h->msgid & 0xff;
    out[15] = h->msgid >> 8;
    put32(out + 16, h->len);
}

int netip_hdr_get(const uint8_t in[NETIP_HDR_LEN], netip_hdr_t *h)
{
    if (in[0] != 0xff) return -1;
    h->version = in[1];
    h->session = get32(in + 4);
    h->seq = get32(in + 8);
    h->total = in[12];
    h->cur = in[13];
    h->msgid = (uint16_t)(in[14] | in[15] << 8);
    h->len = get32(in + 16);
    return 0;
}

int netip_len_fits(size_t have, uint32_t len, size_t max)
{
    return have <= max && len <= max - have;
}

uint32_t netip_time_pack(const struct tm *t)
{
    unsigned year = t->tm_year >= 100 ? (unsigned)t->tm_year - 100 : 0;    /* from 2000 */
    if (year > 63) year = 63;
    return (uint32_t)(t->tm_sec & 63) | (uint32_t)(t->tm_min & 63) << 6 | (uint32_t)(t->tm_hour & 31) << 12 |
           (uint32_t)(t->tm_mday & 31) << 17 | (uint32_t)((t->tm_mon + 1) & 15) << 22 | year << 26;
}

void netip_time_unpack(uint32_t v, struct tm *t)
{
    memset(t, 0, sizeof *t);
    t->tm_sec = v & 63;
    t->tm_min = v >> 6 & 63;
    t->tm_hour = v >> 12 & 31;
    t->tm_mday = v >> 17 & 31;
    t->tm_mon = (int)(v >> 22 & 15) - 1;
    t->tm_year = (int)(v >> 26) + 100;
}

size_t netip_frame_head(uint8_t out[NETIP_FRAME_HEAD], int key, vg_codec_t codec, unsigned width,
                        unsigned height, unsigned fps, const struct tm *t, uint32_t len)
{
    if (codec != VG_CODEC_H264 && codec != VG_CODEC_H265) return 0;
    out[0] = out[1] = 0;
    out[2] = 1;
    if (!key) {
        out[3] = 0xfd;
        put32(out + 4, len);
        return 8;
    }
    /* The size in units of 8 pixels, its bits 8-9 in the codec byte: a
     * 2560x1440 H.265 picture says 0x13 (source_netip.c, xm_codec). */
    unsigned w = width / 8, h = height / 8;
    if (w > 1023) w = 1023;
    if (h > 1023) h = 1023;
    out[3] = 0xfc;
    out[4] = (uint8_t)((codec == VG_CODEC_H265 ? 3 : 2) | (w >> 8 & 3) << 4 | (h >> 8 & 3) << 6);
    out[5] = (uint8_t)(fps > 31 ? 31 : fps);
    out[6] = (uint8_t)(w & 255);
    out[7] = (uint8_t)(h & 255);
    put32(out + 8, t ? netip_time_pack(t) : 0);
    put32(out + 12, len);
    return 16;
}

size_t netip_pic_name(char *out, size_t cap, int ch, time_t t, char kind, uint64_t id, int pic)
{
    struct tm a;
    if (!localtime_r(&t, &a)) return 0;
    int n = snprintf(out, cap, "/idea0/%04d-%02d-%02d/%03d/%02d.%02d.%02d-%02d.%02d.%02d[%c][@%llx][%d].jpg",
                     a.tm_year + 1900, a.tm_mon + 1, a.tm_mday, ch + 1, a.tm_hour, a.tm_min, a.tm_sec, a.tm_hour,
                     a.tm_min, a.tm_sec, kind, (unsigned long long)id, pic);
    return n > 0 && (size_t)n < cap ? (size_t)n : 0;
}

int netip_pic_parse(const char *name, int *ch, uint64_t *id, int *pic)
{
    int y, mo, d, c, h1, m1, s1, h2, m2, s2, p, used = 0;
    char k;
    unsigned long long v;
    if (!name || sscanf(name, "/idea0/%d-%d-%d/%d/%d.%d.%d-%d.%d.%d[%c][@%llx][%d].jpg%n", &y, &mo, &d, &c, &h1, &m1,
                        &s1, &h2, &m2, &s2, &k, &v, &p, &used) != 13 ||
        name[used] || c < 1 || (p != 1 && p != 2))
        return -1;
    *ch = c - 1;
    *id = v;
    *pic = p;
    return 0;
}

size_t netip_pic_head(uint8_t out[16], unsigned width, unsigned height, const struct tm *t, uint32_t len)
{
    unsigned w = width / 8, h = height / 8;
    out[0] = out[1] = 0;
    out[2] = 1;
    out[3] = 0xfe;
    out[4] = (uint8_t)((w >> 8 & 3) << 4 | (h >> 8 & 3) << 6);
    out[5] = 1;
    out[6] = (uint8_t)(w & 255);
    out[7] = (uint8_t)(h & 255);
    put32(out + 8, t ? netip_time_pack(t) : 0);
    put32(out + 12, len);
    return 16;
}

int netip_login_channels(const char *body, size_t len)
{
    cJSON *doc = body ? cJSON_ParseWithLength(body, len) : NULL;
    const cJSON *n = cJSON_GetObjectItemCaseSensitive(doc, "ChannelNum");
    double v = cJSON_IsNumber(n) ? n->valuedouble : cJSON_IsString(n) && n->valuestring[0] ? atof(n->valuestring) : 0;
    cJSON_Delete(doc);
    return v >= 1 && v <= 256 && v == (int)v ? (int)v : 0;
}

int netip_session_parse(const char *s, uint32_t *v)
{
    if (!s || !*s) return -1;
    char *end;
    unsigned long n = strtoul(s, &end, 0);
    if (*end || n > 0xffffffffUL) return -1;
    *v = (uint32_t)n;
    return 0;
}

int netip_stream_type(const char *s)
{
    if (!s) return -1;
    if (!strcasecmp(s, "Main")) return 0;
    if (!strncasecmp(s, "Extra", 5) || !strcasecmp(s, "Sub")) return 1;
    return -1;
}

/* ---- alarms -------------------------------------------------------------- */

size_t netip_file_name(char *out, size_t cap, int ch, int stream, time_t from, time_t to, char kind)
{
    struct tm a, b;
    if (!localtime_r(&from, &a) || !localtime_r(&to, &b)) return 0;
    int n = snprintf(out, cap, "/idea0/%04d-%02d-%02d/%03d/%02d.%02d.%02d-%02d.%02d.%02d[%c][@%llx][%d].h264",
                     a.tm_year + 1900, a.tm_mon + 1, a.tm_mday, ch + 1, a.tm_hour, a.tm_min, a.tm_sec, b.tm_hour,
                     b.tm_min, b.tm_sec, kind, (unsigned long long)from, stream);
    return n > 0 && (size_t)n < cap ? (size_t)n : 0;
}

int netip_file_parse(const char *name, int *ch, int *stream, time_t *from, char *kind)
{
    int y, mo, d, c, h1, m1, s1, h2, m2, s2, st, used = 0;
    char k;
    unsigned long long at;
    if (!name || sscanf(name, "/idea0/%d-%d-%d/%d/%d.%d.%d-%d.%d.%d[%c][@%llx][%d].h264%n", &y, &mo, &d, &c, &h1, &m1,
                        &s1, &h2, &m2, &s2, &k, &at, &st, &used) != 13 ||
        name[used] || c < 1 || (st != 0 && st != 1))
        return -1;
    *ch = c - 1;
    *stream = st;
    *from = (time_t)at;
    *kind = k;
    return 0;
}

size_t netip_audio_frame(const uint8_t *buf, size_t len, uint8_t *code, uint8_t *rate, const uint8_t **data,
                         size_t *n)
{
    if (!buf || len < 8 || buf[0] || buf[1] || buf[2] != 1 || buf[3] != 0xFA) return 0;
    size_t m = (size_t)buf[6] | (size_t)buf[7] << 8;
    if (m > len - 8) m = len - 8;
    *code = buf[4];
    *rate = buf[5];
    *data = buf + 8;
    *n = m;
    return 8 + m;
}

time_t netip_time_parse(const char *s)
{
    struct tm tm;
    int used = 0;
    memset(&tm, 0, sizeof tm);
    /* The whole string, every field: a shorter one or one with more after
     * it is not a time. */
    if (!s || sscanf(s, "%4d-%2d-%2d %2d:%2d:%2d%n", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour, &tm.tm_min,
                     &tm.tm_sec, &used) != 6 || s[used])
        return -1;
    if (tm.tm_year < 1970 || tm.tm_mon < 1 || tm.tm_mon > 12 || tm.tm_mday < 1 || tm.tm_mday > 31 || tm.tm_hour < 0 ||
        tm.tm_hour > 23 || tm.tm_min < 0 || tm.tm_min > 59 || tm.tm_sec < 0 || tm.tm_sec > 59)
        return -1;
    struct tm want = tm;
    tm.tm_year -= 1900;
    tm.tm_mon -= 1;
    tm.tm_isdst = -1;
    time_t t = mktime(&tm);
    /* mktime moves a day that does not exist (the 30th of February) or an
     * hour skipped by summer time to another: not the time asked for. */
    if (t == (time_t)-1 || tm.tm_year + 1900 != want.tm_year || tm.tm_mon + 1 != want.tm_mon ||
        tm.tm_mday != want.tm_mday || tm.tm_hour != want.tm_hour || tm.tm_min != want.tm_min)
        return -1;
    return t;
}

const char *netip_alarm_name(unsigned type)
{
    switch (type) {
    case CH_EV_MOTION: return "VideoMotion";
    case CH_EV_HUMAN: return "appEventHumanDetectAlarm"; /* the name in XM clients' table (no HumanDetect) */
    case CH_EV_FACE: return "FaceDetect";
    case CH_EV_VEHICLE: return "CarShapeDetect";
    case CH_EV_VIDEO_LOSS: return "VideoLoss";
    case CH_EV_TAMPER: return "VideoBlind";
    case CH_EV_ALARM_IN: return "LocalIO";  /* XM clients' name for the alarm input (not LocalAlarm) */
    case CH_EV_ANIMAL: return "VideoMotion"; /* XM has no animal alarm: motion, its ObjectType says */
    default: return "VideoAnalyze";     /* lines, fields, the rest: XM's IVA alarm */
    }
}

const char *netip_alarm_object(unsigned type) { return type == CH_EV_ANIMAL ? "animal" : NULL; }

unsigned netip_alarm_type(const char *event)
{
    static const struct { const char *name; unsigned type; } exact[] = {
        { "VideoMotion", CH_EV_MOTION },
        { "HumanDetect", CH_EV_HUMAN }, { "appEventHumanDetectAlarm", CH_EV_HUMAN },
        { "HumanDetection", CH_EV_HUMAN }, { "PersonDetect", CH_EV_HUMAN },
        { "FaceDetect", CH_EV_FACE }, { "FaceDetection", CH_EV_FACE }, { "FaceRecognition", CH_EV_FACE },
        { "CarShapeDetect", CH_EV_VEHICLE }, { "VehicleDetect", CH_EV_VEHICLE }, { "CarDetect", CH_EV_VEHICLE },
        { "PlateDetect", CH_EV_VEHICLE }, { "CarPlateDetect", CH_EV_VEHICLE }, { "VehicleDetection", CH_EV_VEHICLE },
        { "VideoLoss", CH_EV_VIDEO_LOSS },
        { "VideoBlind", CH_EV_TAMPER },
        { "LocalAlarm", CH_EV_ALARM_IN }, { "LocalIO", CH_EV_ALARM_IN }, { "AlarmIn", CH_EV_ALARM_IN },
        /* XM's IVA rules (tripwire and perimeter alike), a client's
         * OPNetAlarm, the device's own trouble. */
        { "VideoAnalyze", CH_EV_OTHER }, { "NetAlarm", CH_EV_OTHER },
        { "StorageNotExist", CH_EV_OTHER }, { "StorageFailure", CH_EV_OTHER },
        { "StorageLowSpace", CH_EV_OTHER }, { "NetAbort", CH_EV_OTHER }, { "NetIPConflict", CH_EV_OTHER },
    };
    /* Other firmwares' names, by what they contain. */
    static const struct { const char *part; unsigned type; } parts[] = {
        { "human", CH_EV_HUMAN }, { "person", CH_EV_HUMAN }, { "people", CH_EV_HUMAN },
        { "pedestrian", CH_EV_HUMAN }, { "face", CH_EV_FACE }, { "vehicle", CH_EV_VEHICLE },
        { "carshape", CH_EV_VEHICLE }, { "motor", CH_EV_VEHICLE },
        { "plate", CH_EV_VEHICLE }, { "motion", CH_EV_MOTION },
        { "videoloss", CH_EV_VIDEO_LOSS }, { "blind", CH_EV_TAMPER }, { "tamper", CH_EV_TAMPER },
        { "shelter", CH_EV_TAMPER }, { "cover", CH_EV_TAMPER }, { "tripwire", CH_EV_LINE },
        { "linecross", CH_EV_LINE }, { "crossline", CH_EV_LINE }, { "intrusion", CH_EV_INTRUSION },
        { "perimeter", CH_EV_INTRUSION }, { "localalarm", CH_EV_ALARM_IN }, { "alarmin", CH_EV_ALARM_IN },
        { "animal", CH_EV_ANIMAL }, { "petdetect", CH_EV_ANIMAL },
    };
    if (!event || !*event) return 0;
    for (size_t i = 0; i < sizeof exact / sizeof exact[0]; ++i)
        if (!strcasecmp(event, exact[i].name)) return exact[i].type;
    char low[64];
    size_t n = 0;
    for (; event[n] && n + 1 < sizeof low; ++n)
        low[n] = (char)(event[n] >= 'A' && event[n] <= 'Z' ? event[n] - 'A' + 'a' : event[n]);
    low[n] = 0;
    for (size_t i = 0; i < sizeof parts / sizeof parts[0]; ++i)
        if (strstr(low, parts[i].part)) return parts[i].type;
    return 0;
}

int netip_alarm_parse(const char *body, size_t len, netip_alarm_t *a)
{
    memset(a, 0, sizeof *a);
    a->channel = -1;
    while (len && (body[len - 1] == 0 || body[len - 1] == '\n' || body[len - 1] == '\r')) --len;
    cJSON *doc = cJSON_ParseWithLength(body, len);
    if (!doc) return -1;
    /* The payload is under the message's Name (python-dvr reads it so),
     * which is "AlarmInfo"; a bare object is taken too. */
    const cJSON *name = cJSON_GetObjectItemCaseSensitive(doc, "Name"), *o = NULL;
    if (cJSON_IsString(name)) o = cJSON_GetObjectItemCaseSensitive(doc, name->valuestring);
    if (!cJSON_IsObject(o)) o = cJSON_GetObjectItemCaseSensitive(doc, "AlarmInfo");
    if (!cJSON_IsObject(o)) o = doc;
    const cJSON *ev = cJSON_GetObjectItemCaseSensitive(o, "Event");
    const cJSON *st = cJSON_GetObjectItemCaseSensitive(o, "Status");
    const cJSON *ch = cJSON_GetObjectItemCaseSensitive(o, "Channel");
    int rc = -1;
    if (cJSON_IsString(ev) && ev->valuestring[0]) {
        snprintf(a->event, sizeof a->event, "%s", ev->valuestring);
        a->type = netip_alarm_type(ev->valuestring);
        /* An animal is VideoMotion with ObjectType "animal" (XM has no animal
         * alarm); other labels on other events leave the event's type (a
         * person on a line crossed is still a line crossed). */
        const cJSON *ot = cJSON_GetObjectItemCaseSensitive(o, "ObjectType");
        if (a->type == CH_EV_MOTION && cJSON_IsString(ot) && netip_alarm_type(ot->valuestring) == CH_EV_ANIMAL)
            a->type = CH_EV_ANIMAL;
        a->known = a->type != 0;
        if (!a->type) a->type = CH_EV_OTHER;
        a->what = CAM_EV_PULSE;
        if (cJSON_IsString(st) && !strcasecmp(st->valuestring, "Start")) a->what = CAM_EV_START;
        else if (cJSON_IsString(st) && !strcasecmp(st->valuestring, "Stop")) a->what = CAM_EV_STOP;
        if (cJSON_IsNumber(ch)) a->channel = ch->valueint;
        /* A plate read (PlateDetect, a vigil's Start then Stop at once) is a
         * moment of a vehicle: its Stop must not end a vehicle alarm the
         * camera holds, so it is a pulse and its Stop is none. */
        if (!strcasecmp(ev->valuestring, "PlateDetect") || !strcasecmp(ev->valuestring, "CarPlateDetect")) {
            if (a->what == CAM_EV_STOP) a->plate_stop = 1;
            a->what = CAM_EV_PULSE;
        }
        else if (cJSON_IsString(ch)) a->channel = atoi(ch->valuestring);
        rc = 0;
    }
    cJSON_Delete(doc);
    return rc;
}

int netip_login_body(const char *user, const char *pass, char *out, size_t cap)
{
    char hash[9];
    md5_sofia(pass ? pass : "", hash);
    cJSON *o = cJSON_CreateObject();
    int rc = -1;
    /* Built with cJSON, so a user with '"' or '\' in it stays one string. */
    if (o && cJSON_AddStringToObject(o, "EncryptType", "MD5") && cJSON_AddStringToObject(o, "LoginType", "DVRIP-Web") &&
        cJSON_AddStringToObject(o, "PassWord", hash) && cJSON_AddStringToObject(o, "UserName", user ? user : "")) {
        char *t = cJSON_PrintUnformatted(o);
        if (t && strlen(t) < cap) {
            memcpy(out, t, strlen(t) + 1);
            rc = 0;
        }
        free(t);
    }
    cJSON_Delete(o);
    if (rc < 0 && cap) out[0] = 0;
    return rc;
}
