/* SPDX-License-Identifier: GPL-3.0-or-later */
/* dahua_proto.c — Dahua's private protocol, the pure parts (dahua_proto.h
 * has the formats and the sources). */
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cJSON.h"
#include "cam_events.h"
#include "channel.h"
#include "audio_fmt.h"
#include "dahua_proto.h"
#include "md5.h"
#include "mbedtls/base64.h"

uint32_t dh_get32(const uint8_t *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

void dh_put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

void dh_header(uint8_t h[DH_HDR_LEN], int cmd, size_t len)
{
    memset(h, 0, DH_HDR_LEN);
    h[0] = (uint8_t)cmd;
    dh_put32(h + 4, (uint32_t)len);
}

/* The tail both login packets carry at 24, as [B] captured it. */
static void login_tail(uint8_t h[DH_HDR_LEN], uint8_t b26, uint8_t b27)
{
    static const uint8_t t[8] = { 0x05, 0x02, 0, 0, 0x00, 0x00, 0xa1, 0xaa };
    memcpy(h + 24, t, 8);
    h[26] = b26;
    h[27] = b27;
}

void dh_realm_request(uint8_t h[DH_HDR_LEN])
{
    dh_header(h, DH_CMD_LOGIN, 0);
    h[1] = 0x01;
    login_tail(h, 0x01, 0x01);
}

void dh_login_header(uint8_t h[DH_HDR_LEN], size_t len)
{
    dh_header(h, DH_CMD_LOGIN, len);
    h[1] = 0x05;
    login_tail(h, 0x00, 0x08);
}

void dh_rpc_header(uint8_t h[DH_HDR_LEN], uint32_t id, uint32_t session, size_t len)
{
    dh_header(h, DH_CMD_RPC, len);
    dh_put32(h + 8, id);
    dh_put32(h + 16, (uint32_t)len);
    dh_put32(h + 24, session);
}

void dh_subconn_header(uint8_t h[DH_HDR_LEN], uint32_t session, int channel)
{
    dh_header(h, DH_CMD_SUBCONN, 0);
    h[2] = (uint8_t)((channel + 1) >> 8);
    dh_put32(h + 8, session);
    h[12] = 1;                              /* live (2 would be playback) */
    h[13] = (uint8_t)(channel + 1);
}

size_t dh_monitor(uint8_t *out, size_t cap, int channel, int stream, int channels)
{
    size_t n = channels > 16 ? (size_t)channels : 16;
    if (n > 256 || cap < DH_HDR_LEN + n) return 0;
    memset(out, 0, DH_HDR_LEN + n);
    out[0] = DH_CMD_MONITOR;
    out[3] = 1;
    dh_put32(out + 4, (uint32_t)n);
    /* The header has room for 24 channels' flags. */
    if (channel >= 0 && channel < 24 && (size_t)channel < n) {
        out[8 + channel] = 1;
        out[DH_HDR_LEN + channel] = (uint8_t)stream;
    }
    return DH_HDR_LEN + n;
}

/* gen1 is the same pairing of MD5 bytes into 62 characters as XM's
 * "sofia" hash ([B] Dvrip.gen1Hash, [C] dahua_gen1_hash). */
void dh_gen1_hash(const char *pass, char out[9])
{
    md5_sofia(pass, out);
}

void dh_md5_upper(const char *s, char out[33])
{
    md5_hex(s, strlen(s), out);
    for (int i = 0; i < 32; ++i) out[i] = (char)toupper((unsigned char)out[i]);
}

int dh_login_body(char *out, size_t cap, const char *user, const char *pass, const char *realm,
                  const char *random)
{
    size_t need = strlen(user) + strlen(realm) + strlen(pass) + strlen(random) + 80;
    char *tmp = malloc(need);
    if (!tmp) return -1;
    char ha1[33], h2[33], g1[9], h1[33];
    snprintf(tmp, need, "%s:%s:%s", user, realm, pass);
    dh_md5_upper(tmp, ha1);
    snprintf(tmp, need, "%s:%s:%s", user, random, ha1);
    dh_md5_upper(tmp, h2);
    dh_gen1_hash(pass, g1);
    dh_md5_upper(g1, h1);
    memset(tmp, 0, need);
    free(tmp);
    int n = snprintf(out, cap, "%s&&%s%s", user, h2, h1);
    memset(ha1, 0, sizeof ha1);
    memset(g1, 0, sizeof g1);
    return n > 0 && (size_t)n < cap ? n : -1;
}

int dh_kv(const char *text, size_t len, const char *key, char *out, size_t cap)
{
    size_t kl = strlen(key);
    const char *p = text, *end = text + len;
    if (cap) out[0] = 0;
    while (p < end) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        const char *le = eol ? eol : end;
        const char *colon = memchr(p, ':', (size_t)(le - p));
        if (colon) {
            const char *k = p, *ke = colon;
            while (k < ke && (*k == ' ' || *k == '\r')) ++k;
            while (ke > k && ke[-1] == ' ') --ke;
            if ((size_t)(ke - k) == kl && !strncasecmp(k, key, kl)) {
                const char *v = colon + 1, *ve = le;
                while (v < ve && *v == ' ') ++v;
                while (ve > v && (ve[-1] == '\r' || ve[-1] == ' ' || ve[-1] == 0)) --ve;
                size_t n = (size_t)(ve - v);
                if (n >= cap) n = cap ? cap - 1 : 0;
                if (cap) {
                    memcpy(out, v, n);
                    out[n] = 0;
                }
                return 1;
            }
        }
        if (!eol) break;
        p = eol + 1;
    }
    return 0;
}

void dh_login_parse(const uint8_t h[DH_HDR_LEN], dh_login_t *out)
{
    out->result = h[8] << 8 | h[9];
    out->session = dh_get32(h + 16);
    out->channels = h[10] | h[2] << 8;
    out->version = h[3] >> 4;
}

const char *dh_login_error(int result, int *auth)
{
    *auth = 0;
    switch (result) {
    case 0x0100: *auth = 1; return "wrong password";
    case 0x0101: *auth = 1; return "no such user";
    case 0x0104: *auth = 1; return "the account is locked";
    case 0x0105: *auth = 1; return "the account is blocked";
    case 0x0111: return "the device is not initialised (set its password first)";
    case 0x0113: return "the device does not take this login";
    case 0x0303: return "the user is logged in already";
    }
    return "refused";
}

/* ---- DHIP ---------------------------------------------------------------------------- */

void dh_dhip_header(uint8_t h[DH_HDR_LEN], uint32_t session, uint32_t id, size_t len)
{
    memset(h, 0, DH_HDR_LEN);
    dh_put32(h, 0x20);
    dh_put32(h + 4, DH_DHIP_MAGIC);
    dh_put32(h + 8, session);
    dh_put32(h + 12, id);
    dh_put32(h + 16, (uint32_t)len);
    dh_put32(h + 24, (uint32_t)len);
}

int dh_is_dhip(const uint8_t h[DH_HDR_LEN]) { return dh_get32(h + 4) == DH_DHIP_MAGIC && h[0] == 0x20; }

size_t dh_dhip_len(const uint8_t h[DH_HDR_LEN])
{
    uint32_t m = dh_get32(h + 24);
    return m ? m : dh_get32(h + 16);
}

int dh_rpc_password(char *out, size_t cap, const char *encryption, const char *user, const char *pass,
                    const char *realm, const char *random)
{
    const char *e = encryption && encryption[0] ? encryption : "Default";
    int n = -1;
    if (!strcmp(e, "Default")) {
        size_t need = strlen(user) + strlen(realm) + strlen(pass) + strlen(random) + 48;
        char *tmp = malloc(need), ha1[33], h2[33];
        if (!tmp) return -1;
        snprintf(tmp, need, "%s:%s:%s", user, realm, pass);
        dh_md5_upper(tmp, ha1);
        snprintf(tmp, need, "%s:%s:%s", user, random, ha1);
        dh_md5_upper(tmp, h2);
        memset(tmp, 0, need);
        free(tmp);
        n = snprintf(out, cap, "%s", h2);
        memset(ha1, 0, sizeof ha1);
    } else if (!strcmp(e, "OldDigest")) {
        char g1[9];
        dh_gen1_hash(pass, g1);
        n = snprintf(out, cap, "%s", g1);
        memset(g1, 0, sizeof g1);
    } else if (!strcmp(e, "Plain")) {
        n = snprintf(out, cap, "%s", pass);
    } else if (!strcmp(e, "Basic")) {
        size_t need = strlen(user) + strlen(pass) + 2, olen = 0;
        char *tmp = malloc(need);
        if (!tmp) return -1;
        snprintf(tmp, need, "%s:%s", user, pass);
        int r = mbedtls_base64_encode((unsigned char *)out, cap, &olen, (const unsigned char *)tmp, need - 1);
        memset(tmp, 0, need);
        free(tmp);
        n = r == 0 ? (int)olen : -1;
    }
    return n >= 0 && (size_t)n < cap ? n : -1;
}

const char *dh_rpc_login_error(int code, int *auth)
{
    *auth = 0;
    switch (code) {
    case DH_RPC_LOCKED: *auth = 1; return "the account is locked (it unlocks after a while)";
    case DH_RPC_UNINIT: return "the device is not initialised (set its password first)";
    }
    /* After the challenge the device has nothing else to refuse: the
     * user or the password (devices differ in the code). */
    *auth = 1;
    return "wrong user or password";
}

/* ---- DHAV ---------------------------------------------------------------------------- */

/* A new connection: the camera may have been set to another codec or
 * size since the last one, and frames without the extensions take what is
 * held here, so nothing of the old stream may carry over. */
void dhav_reset(dhav_t *d)
{
    d->len = 0;
    d->codec = VG_CODEC_NONE;
    d->width = d->height = d->fps = 0;
}

void dhav_free(dhav_t *d)
{
    free(d->buf);
    memset(d, 0, sizeof *d);
}

static vg_codec_t dhav_codec(uint8_t c)
{
    return c == 0x02 || c == 0x04 || c == 0x08 ? VG_CODEC_H264 : c == 0x0c ? VG_CODEC_H265 : VG_CODEC_NONE;
}

/* A frame without the codec extension, before any said it: its first NAL
 * unit's header (an H.265 VPS/SPS/PPS, an H.264 SPS/PPS or IDR). */
static vg_codec_t sniff(const uint8_t *p, size_t len)
{
    for (size_t i = 0; i + 4 < len; ++i) {
        if (p[i] || p[i + 1] || p[i + 2] != 1) continue;
        uint8_t b = p[i + 3];
        int t5 = (b >> 1) & 0x3f;
        if (t5 >= 32 && t5 <= 34 && !(b & 0x81)) return VG_CODEC_H265;
        int t4 = b & 0x1f;
        if (t4 == 5 || t4 == 7 || t4 == 8) return VG_CODEC_H264;
        return VG_CODEC_NONE;
    }
    return VG_CODEC_NONE;
}

static void dhav_frame(dhav_t *d, const uint8_t *p, size_t total, dhav_fn fn, void *user)
{
    dhav_frame_t f;
    memset(&f, 0, sizeof f);
    f.type = p[4];
    f.seq = dh_get32(p + 8);
    f.ms = (uint16_t)(p[20] | p[21] << 8);
    f.acode = -1;
    f.achannels = 1;
    size_t ext = p[22], e = 24, ee = 24 + ext;
    if (ee > total - 8 || f.type == DHAV_AUX) return;
    vg_codec_t codec = VG_CODEC_NONE;
    int w = 0, h = 0, fps = 0, rate_idx = -1;
    while (e < ee) {
        const uint8_t *x = p + e;
        size_t left = ee - e;
        switch (x[0]) {
        case 0x80:
            if (left >= 4) w = 8 * x[2], h = 8 * x[3];
            e += 4;
            break;
        case 0x81:
            if (left >= 4) codec = dhav_codec(x[2]), fps = x[3];
            e += 4;
            break;
        case 0x82:
            if (left >= 8) w = x[4] | x[5] << 8, h = x[6] | x[7] << 8;
            e += 8;
            break;
        case 0x83:
            if (left >= 4) f.achannels = x[1], f.acode = x[2], rate_idx = x[3];
            e += 4;
            break;
        case 0x8c:
            if (left >= 8) f.achannels = x[2], f.acode = x[3], rate_idx = x[4];
            e += 8;
            break;
        case 0x88: case 0x91: case 0x92: case 0x93: case 0x95: case 0x9a: case 0x9b: case 0xb3:
            e += 8;
            break;
        case 0x84: case 0x85: case 0x8b: case 0x94: case 0x96: case 0xa0: case 0xb2: case 0xb4:
            e += 4;
            break;
        default:
            e = ee;                         /* one nobody knows: its size neither */
            break;
        }
    }
    f.data = p + ee;
    f.len = total - 8 - ee;
    if (f.type == DHAV_I || f.type == DHAV_P || f.type == DHAV_B) {
        if (codec == VG_CODEC_NONE && d->codec == VG_CODEC_NONE) codec = sniff(f.data, f.len);
        if (codec != VG_CODEC_NONE) d->codec = codec;
        if (w > 0 && h > 0) d->width = w, d->height = h;
        if (fps > 0) d->fps = fps;
        f.codec = d->codec;
        f.width = d->width;
        f.height = d->height;
        f.fps = d->fps;
    } else if (f.type == DHAV_AUDIO) {
        if (f.acode >= 0) {
            f.acodec = netip_audio_codec((uint8_t)f.acode);
            f.arate = rate_idx >= 0 ? netip_audio_rate((uint8_t)rate_idx) : 8000;
        }
        if (f.achannels < 1) f.achannels = 1;
    }
    fn(user, &f);
}

static int is_magic(const uint8_t *p) { return p[0] == 'D' && p[1] == 'H' && p[2] == 'A' && p[3] == 'V'; }

int dhav_feed(dhav_t *d, const uint8_t *p, size_t len, dhav_fn fn, void *user)
{
    int rc = 0;
    if (!len) return 0;
    if (len > DH_PAYLOAD_MAX) return -1;
    if (d->len + len > DH_PAYLOAD_MAX) {
        /* More than any frame may be: what is held cannot become one. */
        d->len = 0;
        ++d->bad;
        rc = -1;
    }
    if (d->len + len > d->cap) {
        size_t c = d->cap ? d->cap : 256 * 1024;
        while (c < d->len + len) c *= 2;
        uint8_t *b = realloc(d->buf, c);
        if (!b) {
            d->len = 0;
            return -1;
        }
        d->buf = b;
        d->cap = c;
    }
    memcpy(d->buf + d->len, p, len);
    d->len += len;
    size_t s = 0;
    while (d->len - s >= 24) {
        uint8_t *f = d->buf + s;
        if (!is_magic(f)) {
            size_t k = s + 1;
            while (k + 4 <= d->len && !is_magic(d->buf + k)) ++k;
            s = k + 4 <= d->len ? k : d->len - 3;
            continue;
        }
        uint32_t total = dh_get32(f + 12);
        if (total < 32 || total > DH_PAYLOAD_MAX) {
            ++d->bad;
            s += 4;
            continue;
        }
        if (d->len - s < total) break;
        const uint8_t *t = f + total - 8;
        if (t[0] != 'd' || t[1] != 'h' || t[2] != 'a' || t[3] != 'v' || dh_get32(t + 4) != total) {
            ++d->bad;
            s += 4;
            continue;
        }
        dhav_frame(d, f, total, fn, user);
        s += total;
    }
    if (s) {
        memmove(d->buf, d->buf + s, d->len - s);
        d->len -= s;
    }
    return rc;
}

/* ---- events -------------------------------------------------------------------------- */

static const struct {
    const char *code;
    unsigned    type;
} k_events[] = {
    { "VideoMotion", CH_EV_MOTION },
    { "SmartMotionHuman", CH_EV_HUMAN },
    { "SmartMotionVehicle", CH_EV_VEHICLE },
    { "HumanTrait", CH_EV_HUMAN },
    { "CrossLineDetection", CH_EV_LINE },
    { "CrossRegionDetection", CH_EV_INTRUSION },
    { "FaceDetection", CH_EV_FACE },
    { "FaceRecognition", CH_EV_FACE },
    { "TrafficJunction", CH_EV_VEHICLE },
    { "VehicleDetection", CH_EV_VEHICLE },
    { "VideoLoss", CH_EV_VIDEO_LOSS },
    { "VideoBlind", CH_EV_TAMPER },
    { "VideoAbnormalDetection", CH_EV_TAMPER },
    { "VideoUnFocus", CH_EV_TAMPER },
    { "SceneChange", CH_EV_TAMPER },
    { "AlarmLocal", CH_EV_ALARM_IN },
    { "LeftDetection", CH_EV_OTHER },
    { "TakenAwayDetection", CH_EV_OTHER },
    { "WanderDetection", CH_EV_OTHER },
    { "RioterDetection", CH_EV_OTHER },
    { "ParkingDetection", CH_EV_OTHER },
    { "MoveDetection", CH_EV_OTHER },
    { "AudioMutation", CH_EV_OTHER },
    { "AudioAnomaly", CH_EV_OTHER },
};

unsigned dh_event_type(const char *code)
{
    for (size_t i = 0; i < sizeof k_events / sizeof k_events[0]; ++i)
        if (!strcmp(code, k_events[i].code)) return k_events[i].type;
    return 0;
}

static int one_event(const cJSON *e, dh_event_t *out)
{
    const cJSON *code = cJSON_GetObjectItem(e, "Code");
    const cJSON *action = cJSON_GetObjectItem(e, "Action");
    const cJSON *index = cJSON_GetObjectItem(e, "Index");
    if (!cJSON_IsString(code) || !code->valuestring[0]) return -1;
    memset(out, 0, sizeof *out);
    snprintf(out->code, sizeof out->code, "%s", code->valuestring);
    const char *a = cJSON_IsString(action) ? action->valuestring : "";
    out->action = !strcasecmp(a, "Start") ? CAM_EV_START : !strcasecmp(a, "Stop") ? CAM_EV_STOP
                : !strcasecmp(a, "Pulse") ? CAM_EV_PULSE : -1;
    out->index = cJSON_IsNumber(index) ? index->valueint : -1;
    out->type = dh_event_type(out->code);
    const cJSON *data = cJSON_GetObjectItem(e, "Data");
    const cJSON *obj = cJSON_GetObjectItem(data, "Object");
    if (!cJSON_IsObject(obj)) {
        const cJSON *objs = cJSON_GetObjectItem(data, "Objects");
        obj = cJSON_IsArray(objs) ? cJSON_GetArrayItem(objs, 0) : NULL;
    }
    const cJSON *bb = cJSON_GetObjectItem(obj, "BoundingBox");
    if (cJSON_IsArray(bb) && cJSON_GetArraySize(bb) == 4) {
        double v[4];
        int ok = 1;
        for (int i = 0; i < 4; ++i) {
            const cJSON *n = cJSON_GetArrayItem(bb, i);
            ok &= cJSON_IsNumber(n);
            v[i] = ok ? n->valuedouble : 0;
        }
        out->has_box = ok && det_box_corners(&out->box, v[0], v[1], v[2], v[3], 8192, 8192) == 0;
        const cJSON *ot = cJSON_GetObjectItem(obj, "ObjectType");
        const char *t = cJSON_IsString(ot) ? ot->valuestring : "";
        out->box_as = !strcasecmp(t, "Human") || !strcasecmp(t, "HumanFace")         ? DET_BOX_PEOPLE
                      : !strcasecmp(t, "Vehicle") || !strcasecmp(t, "MotorVehicle") ||
                                !strcasecmp(t, "NonMotor") || !strcasecmp(t, "Plate") ? DET_BOX_VEHICLE
                                                                                       : 0;
    }
    return 0;
}

int dh_events_parse(const char *json, size_t len, dh_event_t *out, int max)
{
    cJSON *doc = cJSON_ParseWithLength(json, len);
    if (!doc) return -1;
    int n = -1;
    const cJSON *method = cJSON_GetObjectItemCaseSensitive(doc, "method");
    const cJSON *params = cJSON_GetObjectItemCaseSensitive(doc, "params");
    if (cJSON_IsString(method) && !strcmp(method->valuestring, "client.notifyEventStream") && cJSON_IsObject(params)) {
        n = 0;
        const cJSON *list = cJSON_GetObjectItemCaseSensitive(params, "eventList");
        if (cJSON_IsArray(list)) {
            const cJSON *e;
            cJSON_ArrayForEach(e, list)
                if (n < max && one_event(e, &out[n]) == 0) ++n;
        } else if (max > 0 && one_event(params, &out[0]) == 0) {
            n = 1;
        }
    }
    cJSON_Delete(doc);
    return n;
}

/* ---- PTZ ----------------------------------------------------------------------------- */

#define DEAD_ZONE 0.15

static int speed_of(double mag)
{
    int s = (int)lround(fabs(mag) * 8.0);
    return s < 1 ? 1 : s > 8 ? 8 : s;
}

const char *dh_ptz_code(const double v[5], int *arg1, int *arg2)
{
    double p = v[0], t = v[1];
    *arg1 = 0;
    *arg2 = 1;
    if (fabs(p) >= DEAD_ZONE || fabs(t) >= DEAD_ZONE) {
        static const char *const dir[8] = { "Right", "RightUp", "Up", "LeftUp", "Left", "LeftDown", "Down",
                                            "RightDown" };
        int k = (int)lround(atan2(t, p) * 180.0 / M_PI / 45.0);
        k = (k % 8 + 8) % 8;
        int s = speed_of(fmax(fabs(p), fabs(t)));
        *arg2 = s;
        /* A diagonal takes a speed per axis; the same for both. */
        if (k & 1) *arg1 = s;
        return dir[k];
    }
    static const char *const other[3][2] = { { "ZoomWide", "ZoomTele" }, { "FocusNear", "FocusFar" },
                                             { "IrisSmall", "IrisLarge" } };
    for (int a = 0; a < 3; ++a)
        if (fabs(v[2 + a]) >= DEAD_ZONE) {
            *arg2 = speed_of(v[2 + a]);
            return other[a][v[2 + a] > 0];
        }
    return NULL;
}

/* ---- a still picture --------------------------------------------------------------------- */

void dh_snapshot_url(const char *host, int port, int ch0, char *out, size_t cap)
{
    int v6 = strchr(host, ':') != NULL;
    char p[16] = "";
    if (port > 0 && port != 80) snprintf(p, sizeof p, ":%d", port);
    snprintf(out, cap, "http://%s%s%s%s/cgi-bin/snapshot.cgi?channel=%d", v6 ? "[" : "", host, v6 ? "]" : "", p,
             (ch0 > 0 ? ch0 : 0) + 1);
}
