/* SPDX-License-Identifier: GPL-3.0-or-later */
/* talk_netip.c — talk over Xiongmai NETIP (DVRIP): the camera's speaker
 * gets G.711 in the media framing of its own sound.
 *
 *   1434 TALK_CLAIM  {"Name":"OPTalk","OPTalk":{"Action":"Claim",
 *                     "AudioFormat":{"EncodeType":"G711_ALAW"}},"SessionID":"0x..."}  -> 1435
 *   1430 TALK_REQ    the same with "Start"                                         -> 1431
 *   1432 TALK_CU_PU_DATA, one per 40 ms: 00 00 01 FA, u8 codec (14 G.711A,
 *                    10 G.711U), u8 rate (2: 8000), u16 LE length (320), then
 *                    the 320 G.711 bytes
 *   1430 with "Stop"                                                          -> 1431
 *
 * all on one connection of its own, logged in with the camera URL's user
 * and password, as go2rtc's dvrip client does. XM's "DVR interface
 * protocol" V1.0.0 (python-dvr doc/, 4.11 and 6.2.9) has the claim on a
 * second connection with the first one's session id and the start on the
 * first; the cameras take both, the one-connection form being what the
 * open clients use. Ret 100 is yes; 503 "talk is already open" (another
 * client talks), 504 "not open"; 607 or another refusal: the camera has
 * no talk (majestic before its talk support answers 607). The camera
 * may send its own microphone back (1433), which is read and dropped.
 *
 * The probe asks SystemFunction (1360) whether PreviewFunction.Talk is
 * on and TalkAudioFormat which codecs it takes, A-law unless it lists only
 * µ-law; a camera that answers neither is taken to talk in A-law, as XM's
 * always do.
 */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "audio_fmt.h"
#include "cJSON.h"
#include "netip_cli.h"
#include "netip_proto.h"
#include "talk.h"

#define MSG_TALK_REQ    1430
#define MSG_TALK_DATA   1432
#define MSG_TALK_CLAIM  1434
#define CALL_SECS       3
#define FRAME_BYTES     320          /* 40 ms at 8 kHz, what XM clients send */

/* ---- the encoding (pure, tested) --------------------------------------------------------- */

int talk_netip_body(char *out, size_t cap, uint32_t session, const char *action, vg_acodec_t codec)
{
    int n = snprintf(out, cap,
                     "{\"Name\":\"OPTalk\",\"OPTalk\":{\"Action\":\"%s\",\"AudioFormat\":{\"EncodeType\":\"%s\"}},"
                     "\"SessionID\":\"0x%08X\"}",
                     action, codec == VG_AUDIO_PCMU ? "G711_ULAW" : "G711_ALAW", session);
    return n > 0 && (size_t)n < cap ? n : -1;
}

size_t talk_netip_frame(uint8_t *out, vg_acodec_t codec, const uint8_t *g711, size_t n)
{
    out[0] = out[1] = 0;
    out[2] = 1;
    out[3] = 0xFA;
    out[4] = netip_audio_code(codec);
    out[5] = netip_audio_rate_code(TALK_RATE);
    out[6] = (uint8_t)(n & 0xFF);
    out[7] = (uint8_t)(n >> 8);
    memcpy(out + 8, g711, n);
    return n + 8;
}

/* "G711_ALAW", "G711A", "PCMA"... */
static vg_acodec_t codec_of(const char *s)
{
    char u[32];
    size_t i = 0;
    for (; s[i] && i + 1 < sizeof u; ++i) u[i] = (char)(s[i] >= 'a' && s[i] <= 'z' ? s[i] - 32 : s[i]);
    u[i] = 0;
    if (strstr(u, "711") || strstr(u, "PCM")) {
        if (strstr(u, "ALAW") || strstr(u, "711A") || strstr(u, "PCMA")) return VG_AUDIO_PCMA;
        if (strstr(u, "ULAW") || strstr(u, "711U") || strstr(u, "MULAW") || strstr(u, "PCMU")) return VG_AUDIO_PCMU;
    }
    return VG_AUDIO_NONE;
}

/* Every "EncodeType" under `o`: a seen, u seen, others seen. */
static void scan_types(const cJSON *o, int *a, int *u, int *other)
{
    for (const cJSON *e = o ? o->child : NULL; e; e = e->next) {
        if (e->string && !strcmp(e->string, "EncodeType") && cJSON_IsString(e)) {
            vg_acodec_t c = codec_of(e->valuestring);
            if (c == VG_AUDIO_PCMA) *a = 1;
            else if (c == VG_AUDIO_PCMU) *u = 1;
            else *other = 1;
        }
        if (cJSON_IsObject(e) || cJSON_IsArray(e)) scan_types(e, a, u, other);
    }
}

int talk_netip_formats(const char *json, vg_acodec_t *codec)
{
    cJSON *doc = cJSON_Parse(json);
    const cJSON *f = cJSON_GetObjectItemCaseSensitive(doc, "TalkAudioFormat");
    int a = 0, u = 0, other = 0;
    if (f) scan_types(f, &a, &u, &other);
    cJSON_Delete(doc);
    if (a || u) {
        *codec = a ? VG_AUDIO_PCMA : VG_AUDIO_PCMU;
        return 0;
    }
    return other ? 1 : -1;
}

int talk_netip_has_talk(const char *json)
{
    cJSON *doc = cJSON_Parse(json);
    const cJSON *sf = cJSON_GetObjectItemCaseSensitive(doc, "SystemFunction");
    const cJSON *pf = cJSON_GetObjectItemCaseSensitive(sf, "PreviewFunction");
    const cJSON *t = cJSON_GetObjectItemCaseSensitive(pf, "Talk");
    int r = cJSON_IsBool(t) ? cJSON_IsTrue(t) : -1;
    cJSON_Delete(doc);
    return r;
}

/* ---- the backend ------------------------------------------------------------------------- */

typedef struct {
    netip_cli_t c;
    vg_acodec_t codec;
    int         started;
    uint8_t     pend[FRAME_BYTES];  /* G.711 waiting to fill a message */
    size_t      pend_n;
} netip_talk_t;

static void *create(const char *url, const volatile int *quit, char *err, size_t cap)
{
    netip_talk_t *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    if (netip_cli_init(&t->c, url, quit, err, cap) < 0) {
        free(t);
        return NULL;
    }
    return t;
}

static void destroy(void *v)
{
    netip_talk_t *t = v;
    netip_cli_free(&t->c);
    free(t);
}

/* An ability (1360) by name: its answer as text, NULL when none came. */
static char *ability(netip_talk_t *t, const char *name, char *err, size_t cap)
{
    char req[128];
    snprintf(req, sizeof req, "{\"Name\":\"%s\",\"SessionID\":\"0x%08X\"}", name, t->c.session);
    cJSON *r = netip_cli_call(&t->c, NETIP_ABILITY_GET, req, CALL_SECS, err, cap);
    if (!r) return NULL;
    char *text = netip_cli_ret(r) == 100 ? cJSON_PrintUnformatted(r) : NULL;
    cJSON_Delete(r);
    return text;
}

/* What the camera says it takes: 0 with *codec, 1 none (`err`), -1 when
 * the connection failed. */
static int ask(netip_talk_t *t, vg_acodec_t *codec, char *err, size_t cap)
{
    *codec = VG_AUDIO_PCMA;
    char *sf = ability(t, "SystemFunction", err, cap);
    if (!sf && t->c.fd < 0) return -1;
    int has = sf ? talk_netip_has_talk(sf) : -1;
    free(sf);
    if (has == 0) {
        snprintf(err, cap, "the camera says it has no talk (SystemFunction)");
        return 1;
    }
    char *f = ability(t, "TalkAudioFormat", err, cap);
    if (!f && t->c.fd < 0) return -1;
    vg_acodec_t c;
    int rc = f ? talk_netip_formats(f, &c) : -1;
    free(f);
    if (rc == 1) {
        snprintf(err, cap, "the camera's talk takes no G.711");
        return 1;
    }
    if (rc == 0) *codec = c;
    err[0] = 0;
    return 0;
}

static int probe(void *v, vg_acodec_t *codec, char *err, size_t cap)
{
    netip_talk_t *t = v;
    if (netip_cli_login(&t->c, err, cap) < 0) return -1;
    int rc = ask(t, codec, err, cap);
    netip_cli_hangup(&t->c);
    return rc;
}

/* One OPTalk request: 0, 1 (refused: no talk or busy, `err`), -1. */
static int optalk(netip_talk_t *t, int msgid, const char *action, char *err, size_t cap)
{
    char body[256];
    if (talk_netip_body(body, sizeof body, t->c.session, action, t->codec) < 0) return -1;
    cJSON *r = netip_cli_call(&t->c, msgid, body, CALL_SECS, err, cap);
    if (!r) return -1;
    int ret = netip_cli_ret(r);
    cJSON_Delete(r);
    if (ret == 100 || ret == 515) return 0;
    if (ret == 503) snprintf(err, cap, "the camera is talking with another client (Ret 503)");
    else snprintf(err, cap, "the camera refused talk %s (Ret %d)", action, ret);
    return ret == 503 ? -1 : 1;
}

static int open_(void *v, vg_acodec_t *codec, unsigned *frame, char *err, size_t cap)
{
    netip_talk_t *t = v;
    if (netip_cli_login(&t->c, err, cap) < 0) return -1;
    int rc = ask(t, &t->codec, err, cap);
    if (rc) {
        netip_cli_hangup(&t->c);
        return rc;
    }
    if ((rc = optalk(t, MSG_TALK_CLAIM, "Claim", err, cap)) != 0 ||
        (rc = optalk(t, MSG_TALK_REQ, "Start", err, cap)) != 0) {
        netip_cli_hangup(&t->c);
        return rc;
    }
    t->started = 1;
    t->pend_n = 0;
    *codec = t->codec;
    /* 20 ms a frame from the core; two make one of XM's 320-byte messages. */
    *frame = FRAME_BYTES / 2;
    return 0;
}

static int send_(void *v, const uint8_t *g711, size_t n, char *err, size_t cap)
{
    netip_talk_t *t = v;
    while (n) {
        size_t k = FRAME_BYTES - t->pend_n < n ? FRAME_BYTES - t->pend_n : n;
        memcpy(t->pend + t->pend_n, g711, k);
        t->pend_n += k;
        g711 += k;
        n -= k;
        if (t->pend_n < FRAME_BYTES) break;
        uint8_t msg[8 + FRAME_BYTES];
        size_t len = talk_netip_frame(msg, t->codec, t->pend, FRAME_BYTES);
        t->pend_n = 0;
        if (netip_cli_send(&t->c, MSG_TALK_DATA, msg, len, 0) < 0) {
            snprintf(err, cap, "the camera closed the talk connection");
            return -1;
        }
    }
    return 0;
}

static int poll_(void *v, char *err, size_t cap)
{
    netip_talk_t *t = v;
    if (netip_cli_drain(&t->c, err, cap) < 0) return -1;
    netip_cli_keepalive(&t->c);
    return t->c.fd < 0 ? -1 : 0;
}

static void close_(void *v)
{
    netip_talk_t *t = v;
    if (t->c.fd >= 0 && t->started) {
        char err[96];
        if (t->pend_n) {                    /* the last words, padded with silence */
            uint8_t pad[FRAME_BYTES];
            memset(pad, t->codec == VG_AUDIO_PCMU ? 0xFF : 0xD5, sizeof pad);
            send_(t, pad, FRAME_BYTES - t->pend_n, err, sizeof err);
        }
        optalk(t, MSG_TALK_REQ, "Stop", err, sizeof err);
    }
    t->started = 0;
    netip_cli_hangup(&t->c);
}

const talk_drv_t talk_drv_netip = {
    .name = "netip",
    .create = create,
    .destroy = destroy,
    .probe = probe,
    .open = open_,
    .send = send_,
    .poll = poll_,
    .close = close_,
};
