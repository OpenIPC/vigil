/* SPDX-License-Identifier: GPL-3.0-or-later */
/* source_netip.c — Xiongmai NETIP / DVRIP live source (TCP, default port
 * 34567), as spoken by XM cameras and DVRs and by OpenIPC majestic with
 * netip enabled. Protocol as implemented by python-dvr (dvrip.py,
 * asyncio_dvrip.py):
 *
 *   message   = 20-byte header + body
 *   header    = u8 0xFF, u8 version, u16 0, u32 session, u32 sequence,
 *               u8 total, u8 current, u16 msgid, u32 body length (LE)
 *   requests  : JSON body + "\n\0"
 *   login     : msgid 1000 {EncryptType MD5, LoginType DVRIP-Web,
 *               PassWord <sofia hash>, UserName} -> {Ret, SessionID,
 *               AliveInterval}
 *   keepalive : msgid 1006 every AliveInterval seconds
 *   title     : msgid 1048 {Name ChannelTitle} -> 1049 {Ret, ChannelTitle:
 *               ["CAM01", ...]}, one name per channel (the names the camera
 *               draws on the picture, AVEnc.VideoWidget[].ChannelTitle.Name);
 *               some firmwares list objects with a "Name" instead
 *   live      : msgid 1413 OPMonitor Claim, then 1410 OPMonitor Start;
 *               media then arrives as msgid 1412 messages
 *   alarms    : msgid 1500 AlarmSet on the same connection (when the
 *               channel wants its events: source_t.events), answered 1501;
 *               then AlarmInfo (1504) pushed among the media, Start and
 *               Stop of each event (netip_proto.h). Asked again on every
 *               connection; a camera that refuses is said once.
 *   AI push   : msgid 2060 OPIntelAnalysePushImg Start per kind the channel
 *               wants (source_t.ai: CarPlate, HumanDetection, Face, else
 *               FDR), one at a time, each answered 2061; then records of
 *               a JPEG and JSON pushed (ai_push.h), recognised by what
 *               they hold whatever their msgid (said once when seen), a
 *               record that does not fit one message taken on from the
 *               next ones of the same msgid. A kind refused (Ret != 100)
 *               is asked again an hour later. OpenIPC majestic answers
 *               2060 on the media connection and pushes there. Stock XM
 *               cameras (NT98566 IPCs, V5.00.R02 firmwares) never answer
 *               it on a connection that streams; their way, as XM's
 *               clients do it (OpenIPC/vigil#60's captures, #136): 2060
 *               on a logged-in connection that does not stream, and a
 *               third connection, not logged in, that sends 2062 Claim
 *               naming that session (answered 2063); the records come on
 *               the claimed one (msgid 3016 measured), with an empty 2066
 *               every 30 s; without it, or the KeepAlives' answers, for
 *               three times as long as usual, both are opened again. A
 *               first 2060 unanswered within AI_WAIT_S on the media
 *               connection moves the camera to that way for as long as the
 *               source lives (side_open).
 *   keyframe  : msgid 1562 (key_req.h), the channel in header byte 12 and
 *               the stream (0 Main, 1 Extra) in byte 13, answered 1563
 *               {"Ret": 100}; another Ret (101: it failed, or an unknown
 *               message) and the camera is not asked again on this
 *               connection. Asked on the media connection itself. Not in
 *               python-dvr: XM's OPForceIframe, the layout as observed on
 *               XM cameras (the next frame an I-frame, about 100 ms
 *               after the request).
 *   media     : a frame starts with a big-endian tag and a header, and its
 *               payload may continue over the following messages:
 *                 0x000001FC  I-frame: u8 codec (2 = H.264, 3 = H.265,
 *                             in the low nibble; see media_chunk),
 *                             u8 fps, u8 width/8, u8 height/8,
 *                             u32 datetime, u32 length       (16 bytes)
 *                 0x000001FD  P-frame: u32 length            (8 bytes)
 *                 0x000001FA  audio:   u8 codec, u8 rate, u16 length
 *                             (audio_fmt.h has the codes: 14 G.711A,
 *                             10 G.711U, 26 AAC in ADTS frames, 2 = 8 kHz)
 *                 0x000001F9  info:    u8 type, u8 n, u16 length
 *                 0x000001FE  JPEG:    as 0x1FC
 *               Video payloads are Annex-B. Audio frames go to the channel
 *               (source_t.audio) when it asks, stamped on arrival like the
 *               video and counted on by their samples (av_sync.h).
 */
#define _DEFAULT_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>

#include "clock_sync.h"
#include "ai_img.h"
#include "ai_push.h"
#include "audio_fmt.h"
#include "av_sync.h"
#include "cJSON.h"
#include "cam_events.h"
#include "channel.h"
#include "log.h"
#include "md5.h"
#include "net.h"
#include "netip_ctl.h"
#include "netip_proto.h"
#include "source.h"
#include "vg_thread.h"
#include "vg_wait.h"

#define MSG_LOGIN        1000
#define MSG_KEEPALIVE    1006
#define MSG_TITLE        1048       /* config get "ChannelTitle" (python-dvr: ChannelTitle) */
#define MSG_MONITOR      1410
#define MSG_MONITOR_DATA 1412
#define MSG_MONITOR_CLAIM 1413
#define MSG_ALARM_SET    1500       /* python-dvr: AlarmSet (alarmStart) */
#define MSG_TIME_SET     1450       /* OPTimeSetting: the clock */
#define MSG_ALARM_INFO   1504       /* pushed by the device: AlarmInfo */
#define MSG_AI_SUB       2060       /* OPIntelAnalysePushImg (ai_push.h) */
#define AI_WAIT_S        5          /* for a subscription's answer */
#define AI_RETRY_S       3600       /* a kind refused or unanswered: asked again after */
#define PUSH_PART_S      5          /* a record split over messages: its rest within */
#define MSG_AI_CLAIM     2062       /* OPIntelAnalysePushImg Claim: a connection takes a session's pushes */
#define MSG_AI_BEAT      2066       /* the empty one on a claimed connection, again and again */
#define SIDE_WAIT_S      4          /* for the claim's answer (2063) */
enum { SIDE_NONE, SIDE_OPENING, SIDE_CLAIMING, SIDE_UP };
#define SIDE_RETRY_S     60         /* the AI push connections lost or refused: tried again after */
#define SIDE_FIRST_S     300        /* ... and when even the first login failed */
#define SIDE_QUICK_S     5          /* ... or this soon, lost after SIDE_RETRY_S up at least */
#define SIDE_MISSED      3          /* signs of life missing in a row: the connection is dead ... */
#define SIDE_SILENT_S    10         /* ... after this long at least */
#define AI_ENTRIES       4
#define FRAME_MAX        (4u << 20)

typedef struct {
    char     user[CAM_USER_MAX], pass[CAM_PASS_MAX], host[128];
    int      port, channel;
    char     stream[8];             /* "Main" / "Extra" */
    int      fd;
    uint32_t session, seq;
    int      alive;                 /* keepalive interval, s */
    time_t   last_ka;
    int      title_asked;           /* once per source, not at every reconnect */
    net_rx_t rx;                    /* receive state: whole messages parsed in place */
    /* frame reassembly */
    uint8_t *frame;
    size_t   frame_len, frame_want, frame_cap;
    int      frame_kind;            /* 0 none, 1 video I, 2 video P, 3 skip, 4 audio */
    vg_codec_t codec;
    int      keyed;                 /* an I-frame header has said the codec */
    int      key_told;              /* this connection's first I-frame was logged */
    int      mixed_told;            /* a frame header inside a picture was logged */
    int      vdiscont;              /* a picture was dropped: the next one says so */
    int      kf_told;               /* a refused keyframe request was logged (per source) */
    /* audio (source_t.audio): the frame being read, its codec and rate */
    vg_acodec_t acodec;
    unsigned arate;
    av_clock_t aclock;
    char     audio_told[80];        /* the last thing said about its audio, once */
    /* alarms (source_t.events) */
    int      alarm_asked;           /* AlarmSet sent on this connection */
    clock_sync_t sync;              /* the camera's clock (source_t.time_sync) */
    int      sync_told;             /* 1 done said, 2 a refusal said */
    int      alarm_reported;        /* something went to cam_events since (to clear) */
    int      alarm_refused_told;    /* once per source: the camera said no */
    char     alarm_unknown[4][32];  /* event names said once as unknown */
    /* AI pictures (source_t.ai, ai_push.h) */
    unsigned ai_on;                 /* AI_SUB_* the camera pushes on this connection */
    unsigned ai_asked;              /* bit e: k_ai[e] asked on this connection */
    int      ai_two;                /* it refused ImgTypeMsk 7: 3 on this connection */
    int      ai_wait;               /* k_ai entry waiting for its answer; -1 */
    time_t   ai_wait_until;
    time_t   ai_retry[AI_ENTRIES];  /* not asked again before (refused, unanswered); per source */
    unsigned ai_told;               /* bit e: k_ai[e]'s refusal logged; bit e + 8 its acceptance */
    int      ai_msgid_told;
    char     ai_unknown[4][32];     /* detection types said once as unknown */
    uint8_t *push;                  /* a record split over messages, so far */
    size_t   push_len, push_cap;
    int      push_msgid;
    time_t   push_at;
    ai_pair_t pair;
    /* A stock XM camera's AI push (side_open): the subscriptions on a
     * connection of their own (ctl), the records on a claimed one. */
    int      side_pref;             /* the media connection did not answer 2060; per source */
    int      side;                  /* SIDE_NONE, SIDE_OPENING (its thread runs), SIDE_CLAIMING (2062
                                     * sent), SIDE_UP */
    pthread_t side_thr;             /* SIDE_OPENING: ctl, claim_fd and side_what are the thread's until
                                     * side_done; then this one's again */
    atomic_int side_done;           /* 1 opened and the claim sent, -1 not (side_what) */
    volatile int side_quit;
    char     side_what[160];
    time_t   side_claim_until;      /* SIDE_CLAIMING: its answer by then */
    time_t   side_up_at;            /* when the claim was answered */
    time_t   side_retry;            /* not opened again before */
    int      side_told;             /* a failure to open them logged; per source */
    int      side_was_up;           /* they have worked: a failure is a hiccup, not a camera without them */
    /* Signs of life, counted on only once the camera has given them on
     * this pair: a KeepAlive's answer on ctl, 2066 on the claimed one. */
    int      side_ka_ok;            /* it answers KeepAlives */
    time_t   side_ka_at;            /* the first KeepAlive since anything came on ctl; 0 none */
    time_t   side_beat_at;          /* the last 2066; 0 none */
    time_t   side_beat_s;           /* the longest time between two; 0 not known */
    time_t   side_claim_rx;         /* anything on the claimed connection */
    netip_ctl_t ctl;
    int      claim_fd;
    net_rx_t side_rx[2];            /* ctl, claim */
    unsigned ai_seen;               /* AI_SUB_* a picture has come of */
} netip_t;

/* The kinds asked for, in this order; FDR (detection and recognition)
 * only where Face is refused. */
static const struct {
    const char *intel;
    unsigned    bit;
} k_ai[AI_ENTRIES] = {
    { "CarPlate", AI_SUB_PLATE }, { "HumanDetection", AI_SUB_HUMAN }, { "Face", AI_SUB_FACE }, { "FDR", AI_SUB_FACE },
};

static void put32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static uint32_t get32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint32_t get32be(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

/* Header layout "BB2xII2xHI": 0 head 0xFF, 1 version, 2..3 pad,
 * 4..7 session, 8..11 sequence, 12..13 total/current, 14..15 msgid,
 * 16..19 body length. Body = JSON + "\n\0". */
static int send_msg_cs(netip_t *n, int msgid, const char *json, int ch, int stream)
{
    size_t jl = strlen(json);
    uint8_t buf[2048];
    if (jl + 22 > sizeof buf) return -1;
    memset(buf, 0, 20);
    buf[0] = 0xff;
    put32(buf + 4, n->session);
    put32(buf + 8, n->seq++);
    buf[12] = (uint8_t)ch;
    buf[13] = (uint8_t)stream;
    buf[14] = msgid & 0xff;
    buf[15] = (msgid >> 8) & 0xff;
    put32(buf + 16, (uint32_t)(jl + 2));
    memcpy(buf + 20, json, jl);
    buf[20 + jl] = '\n';
    buf[21 + jl] = 0;
    size_t total = jl + 22;
    if (send(n->fd, buf, total, MSG_NOSIGNAL) == (ssize_t)total) return 0;
    /* A message cut short would run into the next one: the connection
     * ends here, and the poll says so. */
    shutdown(n->fd, SHUT_RDWR);
    return -1;
}

static int send_msg(netip_t *n, int msgid, const char *json) { return send_msg_cs(n, msgid, json, 0, 0); }

#define TRANSACT_SECS 10           /* a whole login/claim exchange */
#define TITLE_SECS     3           /* netip_title's wait: nice to have, not worth a long one */

/* Read exactly `len` bytes before `deadline` (1 s socket timeout per
 * read), giving up early when the channel is stopping. Login/claim only.
 * Returns 0, -1 on a broken connection, -2 on timeout or stop. */
static int recv_all(source_t *s, uint8_t *buf, size_t len, time_t deadline)
{
    netip_t *n = s->priv;
    size_t got = 0;
    while (got < len) {
        if ((s->stop && *s->stop) || vg_mono_s() >= deadline) return -2;
        ssize_t r = recv(n->fd, buf + got, len - got, 0);
        if (r > 0) { got += (size_t)r; continue; }
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;
        return -1;
    }
    return 0;
}

static void take_title(source_t *s, const uint8_t *body, size_t len);
static void ai_reset(source_t *s);
static void side_close(netip_t *n);

/* Request/response for the login, title and claim steps: the reply must
 * arrive within `secs`, however many unrelated messages come first. */
static int transact(source_t *s, int msgid, const char *json, char *reply, size_t cap, int secs)
{
    netip_t *n = s->priv;
    time_t deadline = vg_mono_s() + secs;
    if (send_msg(n, msgid, json) < 0) {
        snprintf(s->err, sizeof s->err, "send failed");
        return -1;
    }
    for (;;) {
        uint8_t h[20];
        int rc = recv_all(s, h, 20, deadline);
        if (rc == 0 && h[0] != 0xff) {
            snprintf(s->err, sizeof s->err, "protocol error (msg %d)", msgid);
            return -1;
        }
        uint32_t len = rc == 0 ? get32(h + 16) : 0;
        if (len > 64 * 1024) { snprintf(s->err, sizeof s->err, "bad reply"); return -1; }
        uint8_t *b = rc == 0 ? malloc(len + 1) : NULL;
        if (rc == 0 && !b) { snprintf(s->err, sizeof s->err, "out of memory"); return -1; }
        if (rc == 0) rc = recv_all(s, b, len, deadline);
        if (rc < 0) {
            free(b);
            snprintf(s->err, sizeof s->err, rc == -2 ? "no reply to msg %d within %d s" : "connection closed (msg %d)",
                     msgid, secs);
            return rc == -2 ? -2 : -1;
        }
        b[len] = 0;
        int rid = h[14] | h[15] << 8;
        /* Any reply ends a claim (python-dvr does not look either), except
         * the title's, asked just before it. */
        if (rid == msgid + 1 || (msgid == MSG_MONITOR_CLAIM && rid != MSG_TITLE + 1)) {
            n->session = get32(h + 4);
            snprintf(reply, cap, "%s", (char *)b);
            free(b);
            return 0;
        }
        if (rid == MSG_TITLE + 1) take_title(s, b, len);    /* asked without waiting */
        free(b);                                 /* something else; keep waiting */
    }
}

static int json_int(const char *j, const char *key, int dflt)
{
    char k[48];
    snprintf(k, sizeof k, "\"%s\"", key);
    const char *p = strstr(j, k);
    if (!p) return dflt;
    p = strchr(p + strlen(k), ':');
    if (!p) return dflt;
    while (*++p == ' ' || *p == '"') ;
    return (int)strtol(p, NULL, 0);
}

static int netip_create(source_t *s)
{
    netip_t *n = calloc(1, sizeof *n);
    if (!n) return -1;
    const cam_addr_t *a = &s->addr;
    if (!a->host[0] || strlen(a->host) >= sizeof n->host || strlen(a->user) >= sizeof n->user ||
        strlen(a->password) >= sizeof n->pass) {
        free(n);
        return -1;
    }
    snprintf(n->host, sizeof n->host, "%s", a->host);
    n->port = cam_port(a);
    snprintf(n->user, sizeof n->user, "%s", a->user[0] ? a->user : "admin");
    snprintf(n->pass, sizeof n->pass, "%s", a->password);
    n->channel = a->channel;
    snprintf(n->stream, sizeof n->stream, "%s", cam_stream_sub(a) ? "Extra" : "Main");
    n->fd = -1;
    n->ai_wait = -1;
    n->ctl.fd = -1;
    n->claim_fd = -1;
    ai_pair_init(&n->pair, AI_PIC_BOTH);
    snprintf(s->host, sizeof s->host, "%s", n->host);
    s->priv = n;
    return 0;
}

/* What this connection reported ends with it: a Stop that never comes
 * must not leave the camera's event on. */
static void alarms_clear(source_t *s)
{
    netip_t *n = s->priv;
    if (n->alarm_reported) cam_events_clear(s->index, CAM_EV_SRC_NETIP);
    n->alarm_reported = 0;
}

static void netip_close(source_t *s)
{
    netip_t *n = s->priv;
    if (n && n->fd >= 0) close(n->fd);
    if (n) {
        alarms_clear(s);
        ai_reset(s);
        /* the subscriptions were the session's: a new connection, new ones */
        side_close(n);
        n->side_retry = 0;
        n->alarm_asked = 0;
        n->fd = -1;
        net_rx_reset(&n->rx);
        n->frame_len = n->frame_want = 0;
        n->frame_kind = 0;
    }
}

int netip_title_parse(const char *reply, int ch, char *out, size_t cap)
{
    if (cap) out[0] = 0;
    cJSON *doc = cJSON_Parse(reply);
    if (!doc) return -1;
    int rc = -1;
    const cJSON *ret = cJSON_GetObjectItemCaseSensitive(doc, "Ret");
    const cJSON *list = cJSON_GetObjectItemCaseSensitive(doc, "ChannelTitle");
    /* A device with one channel may answer with the one entry alone. */
    const cJSON *it = cJSON_IsArray(list) ? cJSON_GetArrayItem(list, ch) : ch == 0 ? list : NULL;
    if (cJSON_IsObject(it)) {
        const cJSON *nm = cJSON_GetObjectItemCaseSensitive(it, "Name");
        if (!cJSON_IsString(nm)) nm = cJSON_GetObjectItemCaseSensitive(it, "ChannelTitle");
        it = nm;
    }
    if ((!ret || (cJSON_IsNumber(ret) && ret->valueint == 100)) && cJSON_IsString(it)) {
        source_clean_name(it->valuestring, out, cap);
        rc = 0;
    }
    cJSON_Delete(doc);
    return rc;
}

/* Connect and log in. */
static int netip_login(source_t *s)
{
    netip_t *n = s->priv;
    char req[512], reply[4096];
    n->session = 0;
    n->seq = 0;
    s->fail = SRC_FAIL_OTHER;
    n->fd = net_connect(n->host, n->port, 3000, s->stop, s->err, sizeof s->err);
    if (n->fd < 0) {
        s->fail = SRC_FAIL_UNREACHABLE;
        return -1;
    }
    if (netip_login_body(n->user, n->pass, req, sizeof req) < 0) {
        snprintf(s->err, sizeof s->err, "the user name is too long");
        return -1;
    }
    if (transact(s, MSG_LOGIN, req, reply, sizeof reply, TRANSACT_SECS) < 0) return -1;
    int ret = json_int(reply, "Ret", -1);
    if (ret != 100 && ret != 515) {
        /* 203 wrong password, 205 no such user, 206 locked out */
        int auth = ret == 203 || ret == 205 || ret == 206;
        snprintf(s->err, sizeof s->err, "login refused (Ret %d)%s", ret, auth ? ": user/password" : "");
        if (auth) s->fail = SRC_FAIL_AUTH;
        return -1;
    }
    n->alive = json_int(reply, "AliveInterval", 20);
    if (n->alive <= 0) n->alive = 20;
    return 0;
}

/* A ChannelTitle reply: this channel's name into s->title. */
static void take_title(source_t *s, const uint8_t *body, size_t len)
{
    netip_t *n = s->priv;
    char *j = malloc(len + 1), name[sizeof s->title];
    if (!j) return;
    memcpy(j, body, len);
    j[len] = 0;
    if (netip_title_parse(j, n->channel, name, sizeof name) == 0 && name[0])
        snprintf(s->title, sizeof s->title, "%s", name);
    free(j);
}

static void title_request(netip_t *n, char *req, size_t cap)
{
    n->title_asked = 1;
    snprintf(req, cap, "{\"Name\":\"ChannelTitle\",\"SessionID\":\"0x%08X\"}", n->session);
}

/* Log in, ask for the title and wait for it (TITLE_SECS), hang up. A
 * camera that does not answer leaves s->title "" and is not an error. */
static int netip_title(source_t *s)
{
    netip_t *n = s->priv;
    char reply[4096];
    int rc = netip_login(s);
    if (rc == 0) {
        char req[128], err[sizeof s->err];
        title_request(n, req, sizeof req);
        snprintf(err, sizeof err, "%s", s->err);
        rc = transact(s, MSG_TITLE, req, reply, sizeof reply, TITLE_SECS);
        if (rc == 0) take_title(s, (const uint8_t *)reply, strlen(reply));
        else if (rc == -2) snprintf(s->err, sizeof s->err, "%s", err);
        rc = rc == -1 ? -1 : 0;
    }
    if (n->fd >= 0) close(n->fd);
    n->fd = -1;
    return rc;
}

/* AlarmSet: from now on the camera pushes its alarms on this connection.
 * The answer comes among the media (alarm_answer). */
static int alarms_ask(source_t *s)
{
    netip_t *n = s->priv;
    char req[96];
    snprintf(req, sizeof req, "{\"Name\":\"\",\"SessionID\":\"0x%08X\"}", n->session);
    n->alarm_asked = 1;
    return send_msg(n, MSG_ALARM_SET, req);
}

static void alarm_answer(source_t *s, const uint8_t *body, size_t len)
{
    netip_t *n = s->priv;
    char j[256];
    size_t k = len < sizeof j - 1 ? len : sizeof j - 1;
    memcpy(j, body, k);
    j[k] = 0;
    int ret = json_int(j, "Ret", -1);
    if (ret == 100 || n->alarm_refused_told) return;
    /* Not every firmware pushes alarms to its clients (some only to an
     * alarm server of their own settings): said once, the video goes on. */
    n->alarm_refused_told = 1;
    vg_log("CAM%d %s: the camera refuses to send its alarms over NETIP (AlarmSet: Ret %d)", s->index + 1, n->host,
           ret);
}

static void alarm_info(source_t *s, const uint8_t *body, size_t len)
{
    netip_t *n = s->priv;
    netip_alarm_t a;
    if (!s->events || netip_alarm_parse((const char *)body, len, &a) < 0 || a.plate_stop) return;
    /* A DVR or NVR says every channel's alarms on each connection. */
    if (a.channel >= 0 && a.channel != n->channel) return;
    if (!a.known) {
        int told = 0, free_slot = -1;
        for (int i = 0; i < 4; ++i) {
            if (!strcmp(n->alarm_unknown[i], a.event)) told = 1;
            if (!n->alarm_unknown[i][0] && free_slot < 0) free_slot = i;
        }
        if (!told) {
            vg_log("CAM%d %s: NETIP alarm \"%s\": reported as \"other\"", s->index + 1, n->host, a.event);
            if (free_slot >= 0) snprintf(n->alarm_unknown[free_slot], sizeof n->alarm_unknown[0], "%s", a.event);
        }
    }
    n->alarm_reported = 1;
    cam_event_report(s->index, a.type, a.what, CAM_EV_SRC_NETIP, a.event);
}

/* ---- AI pictures ---------------------------------------------------------------------------- */

static void shot_cb(void *user, const ai_shot_t *shot)
{
    source_t *s = user;
    netip_t *n = s->priv;
    if (shot->meta.kind != AI_KIND_NONE) {
        ai_img_report(s->index, shot);
        return;
    }
    const char *what = shot->meta.detect[0] ? shot->meta.detect : "(none said)";
    int told = 0, free_slot = -1;
    for (int i = 0; i < 4; ++i) {
        if (!strcmp(n->ai_unknown[i], what)) told = 1;
        if (!n->ai_unknown[i][0] && free_slot < 0) free_slot = i;
    }
    if (told) return;
    vg_log("CAM%d %s: AI push of a kind vigil does not know (\"%s\"): dropped", s->index + 1, n->host, what);
    if (free_slot >= 0) snprintf(n->ai_unknown[free_slot], sizeof n->ai_unknown[0], "%s", what);
}

static void push_reset(netip_t *n)
{
    n->push_len = 0;
    n->push_msgid = 0;
}

/* The connection ends: what is held goes on as it is, the camera's
 * subscriptions with it. */
static void ai_reset(source_t *s)
{
    netip_t *n = s->priv;
    ai_pair_flush(&n->pair, shot_cb, s);
    push_reset(n);
    n->ai_on = n->ai_asked = 0;
    n->ai_two = 0;
    ai_push_set_accepted(s->index, 0);
    n->ai_wait = -1;
}

static int64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* What the camera is known to push. A stock XM camera says Ret 100 to any
 * kind, made-up ones too: there, those a picture has come of. */
static void ai_accepted_tell(source_t *s)
{
    netip_t *n = s->priv;
    ai_push_set_accepted(s->index, n->side_pref ? n->ai_on & n->ai_seen : n->ai_on);
}

static void push_got(source_t *s, const ai_push_t *p)
{
    netip_t *n = s->priv;
    unsigned bit = p->kind == AI_KIND_PLATE ? AI_SUB_PLATE : p->kind == AI_KIND_HUMAN ? AI_SUB_HUMAN
                 : p->kind == AI_KIND_FACE ? AI_SUB_FACE : 0;
    if (bit & ~n->ai_seen) {
        n->ai_seen |= bit;
        ai_accepted_tell(s);
        if (n->side_pref)
            vg_log("CAM%d %s: the camera sends %s pictures", s->index + 1, n->host,
                   bit == AI_SUB_PLATE ? "licence plates'" : bit == AI_SUB_HUMAN ? "people's" : "faces'");
    }
    ai_pair_add(&n->pair, p, mono_ms(), shot_cb, s);
}

static void push_msgid_tell(source_t *s, int msgid)
{
    netip_t *n = s->priv;
    if (n->ai_msgid_told == msgid) return;
    n->ai_msgid_told = msgid;
    vg_log("CAM%d %s: AI push (OPIntelAnalysePushImg) records arrive as msgid %d", s->index + 1, n->host, msgid);
}

static int push_append(netip_t *n, const uint8_t *b, size_t len)
{
    if (n->push_len + len > AI_PUSH_MAX) return -1;
    if (n->push_len + len > n->push_cap) {
        size_t c = n->push_cap ? n->push_cap : 64 * 1024;
        while (c < n->push_len + len) c *= 2;
        uint8_t *p = realloc(n->push, c);
        if (!p) return -1;
        n->push = p;
        n->push_cap = c;
    }
    memcpy(n->push + n->push_len, b, len);
    n->push_len += len;
    return 0;
}

/* A message that may be (part of) an AI push record: 1 taken, 0 not one. */
static int push_take(source_t *s, int msgid, const uint8_t *b, size_t len)
{
    netip_t *n = s->priv;
    ai_push_t p;
    size_t need = 0;
    if (n->push_len && msgid == n->push_msgid) {
        int rc = push_append(n, b, len) < 0 ? -1 : ai_push_parse(n->push, n->push_len, &p, &need);
        if (rc == 0) push_got(s, &p);
        if (rc != 1 || need > AI_PUSH_MAX) push_reset(n);
        return 1;
    }
    if (n->push_len && vg_mono_s() - n->push_at > PUSH_PART_S) {
        vg_log("CAM%d %s: an AI push record's rest did not come; dropped", s->index + 1, n->host);
        push_reset(n);
    }
    /* Mid-frame media is the frame's, whatever it looks like. */
    if ((msgid == MSG_MONITOR_DATA && n->frame_want) || !ai_push_looks(b, len)) return 0;
    int rc = ai_push_parse(b, len, &p, &need);
    if (rc < 0) return 0;
    push_msgid_tell(s, msgid);
    if (rc == 0) {
        push_got(s, &p);
        return 1;
    }
    push_reset(n);
    if (need <= AI_PUSH_MAX && push_append(n, b, len) == 0) {
        n->push_msgid = msgid;
        n->push_at = vg_mono_s();
    }
    return 1;
}

static void side_lost(source_t *s, const char *why);
static void side_failed(source_t *s, const char *what, int first);
static int side_start(source_t *s, char *what, size_t cap);
static int side_claim_poll(source_t *s, char *what, size_t cap);

/* 0 sent, 1 not (the side connection failed: the video goes on), -1 the
 * media connection failed. */
static int ai_send(source_t *s, int e, const char *opr)
{
    netip_t *n = s->priv;
    char req[320];
    /* A plate's own picture too, from a camera that answers here (OpenIPC
     * majestic). A stock XM one, on its side connections, is asked as XM's
     * recorders ask: what it makes of 7 is not known. */
    int own = k_ai[e].bit == AI_SUB_PLATE && !n->side_pref && !n->ai_two;
    if (k_ai[e].bit == AI_SUB_PLATE) ai_pair_plate(&n->pair, own);
    size_t len = ai_push_sub_json(req, sizeof req, n->side == SIDE_UP ? n->ctl.session : n->session, n->channel,
                                  k_ai[e].intel, opr, own ? AI_PIC_ALL : AI_PIC_BOTH);
    if (!len) return -1;
    if (n->side != SIDE_UP) return send_msg(n, MSG_AI_SUB, req);
    if (netip_ctl_send(&n->ctl, MSG_AI_SUB, req, len, 1) == 0) return 0;
    side_lost(s, "send failed");
    return 1;
}

/* The subscriptions the channel wants, one at a time; the ones it no
 * longer wants stopped. 0, or -1 when the connection failed. */
static int ai_tick(source_t *s)
{
    netip_t *n = s->priv;
    time_t now = vg_mono_s();
    unsigned want = s->ai;
    if (n->ai_wait >= 0) {
        if (now < n->ai_wait_until) return 0;
        int e = n->ai_wait;
        n->ai_wait = -1;
        if (!n->side_pref) {
            /* Silence among the media: a stock XM camera, whose way is
             * connections of their own. Nothing was taken here. */
            n->side_pref = 1;
            n->ai_asked = 0;
            vg_log("CAM%d %s: no answer to OPIntelAnalysePushImg %s among the video: asked on a connection of its "
                   "own, the pictures on a claimed one (2062)", s->index + 1, n->host, k_ai[e].intel);
        } else {
            n->ai_retry[e] = now + AI_RETRY_S;
            if (!(n->ai_told & 1u << e)) {
                n->ai_told |= 1u << e;
                vg_log("CAM%d %s: no answer to OPIntelAnalysePushImg %s; asked again in an hour", s->index + 1,
                       n->host, k_ai[e].intel);
            }
        }
    }
    if (n->side_pref && n->side != SIDE_UP) {
        /* the side connections, when there is something to ask for; the
         * claim's answer is side_poll's */
        if (n->side == SIDE_NONE && want && now >= n->side_retry) {
            char what[160];
            if (side_start(s, what, sizeof what) < 0) side_failed(s, what, SIDE_FIRST_S);
        }
        ai_pair_due(&n->pair, mono_ms(), shot_cb, s);
        return 0;
    }
    unsigned gone = n->ai_on & ~want;
    for (int e = 0; gone && e < AI_ENTRIES; ++e)
        if ((gone & k_ai[e].bit) && (n->ai_asked & 1u << e) && ai_send(s, e, "Stop") < 0) return -1;
    n->ai_on &= want;
    ai_accepted_tell(s);
    if (gone)
        for (int e = 0; e < AI_ENTRIES; ++e)
            if (gone & k_ai[e].bit) n->ai_asked &= ~(1u << e);
    for (int e = 0; e < AI_ENTRIES; ++e) {
        unsigned bit = k_ai[e].bit;
        if (!(want & bit) || (n->ai_on & bit) || (n->ai_asked & 1u << e) || n->ai_retry[e] > now) continue;
        if (e == 3 && n->ai_retry[2] <= now) continue;      /* FDR where Face was refused */
        int rc = ai_send(s, e, "Start");
        if (rc < 0) return -1;
        if (rc > 0) break;
        n->ai_asked |= 1u << e;
        n->ai_wait = e;
        n->ai_wait_until = now + AI_WAIT_S;
        break;
    }
    ai_pair_due(&n->pair, mono_ms(), shot_cb, s);
    return 0;
}

static void ai_answer(source_t *s, const uint8_t *body, size_t len)
{
    netip_t *n = s->priv;
    int e = n->ai_wait;
    if (e < 0) return;                      /* a Stop's */
    n->ai_wait = -1;
    int ret = ai_push_ret((const char *)body, len);
    if (ret != 100 && n->pair.plate != AI_PLATE_OFF && k_ai[e].bit == AI_SUB_PLATE) {
        /* the mask it does not know, or the plates: asked again with 3 */
        n->ai_two = 1;
        n->ai_asked &= ~(1u << e);
        return;
    }
    if (ret == 100) {
        n->ai_on |= k_ai[e].bit;
        ai_accepted_tell(s);
        n->ai_retry[e] = 0;
    } else {
        n->ai_retry[e] = vg_mono_s() + AI_RETRY_S;
    }
    /* Each outcome once per source, not at every reconnection. */
    unsigned bit = 1u << (e + (ret == 100 ? 8 : 0));
    if (n->ai_told & bit) return;
    n->ai_told |= bit;
    if (ret == 100 && n->side_pref)
        vg_log("CAM%d %s: %s pictures asked for (these cameras say yes to any kind)", s->index + 1, n->host,
               k_ai[e].intel);
    else if (ret == 100)
        vg_log("CAM%d %s: the camera pushes its %s detections with pictures", s->index + 1, n->host, k_ai[e].intel);
    else
        vg_log("CAM%d %s: the camera does not push %s pictures (OPIntelAnalysePushImg: Ret %d); asked again in an hour",
               s->index + 1, n->host, k_ai[e].intel, ret);
}

/* ---- a stock XM camera's AI push: connections of their own -------------------------------------
 * (What went wrong with them is for the log only, `what`: not translated.) */

static void side_close(netip_t *n)
{
    if (n->side == SIDE_OPENING) {          /* its waits look at side_quit every second or sooner */
        n->side_quit = 1;
        pthread_join(n->side_thr, NULL);
    }
    if (n->claim_fd >= 0) close(n->claim_fd);
    n->claim_fd = -1;
    netip_ctl_close(&n->ctl);
    net_rx_reset(&n->side_rx[0]);
    net_rx_reset(&n->side_rx[1]);
    n->side = SIDE_NONE;
}

/* They could not be opened, or the claim was refused or not answered. */
static void side_failed(source_t *s, const char *what, int first)
{
    netip_t *n = s->priv;
    /* `first`: when they have never been up. The claim unanswered then is
     * likely a camera without the pushes at all, which ignores 2060
     * everywhere: not a login a minute for it. */
    int after = n->side_was_up ? SIDE_RETRY_S : first;
    side_close(n);
    n->side_retry = vg_mono_s() + after;
    if (!n->side_told)
        vg_log("CAM%d %s: the AI push connections could not be opened (%s); tried again in %d s", s->index + 1,
               n->host, what, after);
    n->side_told = 1;
}

/* The side connections failed: what they had subscribed is gone with
 * them; opened again after SIDE_RETRY_S. */
static void side_lost(source_t *s, const char *why)
{
    netip_t *n = s->priv;
    /* Both NT98566 IPCs closed the subscriptions' connection now and then,
     * at the same moment, minutes apart (cause not found): soon again
     * after a connection that lasted, not a login every few seconds for
     * one that does not. */
    time_t now = vg_mono_s();
    int after = now - n->side_up_at >= SIDE_RETRY_S ? SIDE_QUICK_S : SIDE_RETRY_S;
    vg_log("CAM%d %s: the AI push connections ended (%s); opened again in %d s", s->index + 1, n->host, why, after);
    side_close(n);
    push_reset(n);
    n->ai_on = n->ai_asked = 0;
    ai_push_set_accepted(s->index, 0);
    n->ai_wait = -1;
    n->side_retry = now + after;
}

/* Whole messages in `rx`: subscriptions' answers, records; keepalive
 * answers and the claim's empty 2066 every 30 s say it is alive. */
static int side_take(source_t *s, net_rx_t *rx, size_t *need)
{
    netip_t *n = s->priv;
    *need = 20;
    while (net_rx_have(rx) >= 20) {
        const uint8_t *h = net_rx_data(rx);
        uint32_t len = get32(h + 16);
        if (h[0] != 0xff || len > FRAME_MAX) return -1;
        *need = 20 + (size_t)len;
        if (net_rx_have(rx) < *need) return 0;
        int msgid = h[14] | h[15] << 8;
        if (msgid == MSG_AI_SUB + 1) ai_answer(s, h + 20, len);
        else if (msgid == NETIP_KEEPALIVE + 1) n->side_ka_ok = 1;
        else if (msgid == MSG_AI_BEAT) {
            time_t now = vg_mono_s();
            if (n->side_beat_at && now - n->side_beat_at > n->side_beat_s) n->side_beat_s = now - n->side_beat_at;
            n->side_beat_at = now;
        } else push_take(s, msgid, h + 20, len);
        net_rx_take(rx, *need);
        *need = 20;
    }
    return 0;
}

/* What one side connection has, without waiting. 0, or -1 with why it
 * ended in `why`. */
static int side_read(source_t *s, int fd, net_rx_t *rx, const char *name, char *why, size_t cap)
{
    netip_t *n = s->priv;
    size_t need = 20;
    for (int reads = 0; reads < 16; ++reads) {
        if (side_take(s, rx, &need) < 0) goto garbled;
        ssize_t r = net_rx_fill(rx, fd, need, MSG_DONTWAIT);
        if (r == 0) return 0;
        if (r == -1) snprintf(why, cap, "the camera closed the %s connection", name);
        else if (r < 0) snprintf(why, cap, "the %s connection failed: %s", name, strerror(errno));
        if (r < 0) return -1;
        if (rx == &n->side_rx[1]) n->side_claim_rx = vg_mono_s();
        else n->side_ka_at = 0;
    }
    if (side_take(s, rx, &need) == 0) return 0;
garbled:;
    const uint8_t *h = net_rx_data(rx);
    snprintf(why, cap, "the %s connection sent what is not NETIP (%02x %02x %02x %02x, length %u)", name, h[0], h[1],
             h[2], h[3], (unsigned)get32(h + 16));
    return -1;
}

/* 1 with `what`: a connection still open on which nothing comes any more,
 * though the camera gave signs of life there. After side_read, so that
 * what waited while this thread was held up counts. */
static int side_silent(const netip_t *n, int every, char *what, size_t cap)
{
    time_t now = vg_mono_s(), most = SIDE_MISSED * every;
    if (most < SIDE_SILENT_S) most = SIDE_SILENT_S;
    if (n->side_ka_ok && n->side_ka_at && now - n->side_ka_at >= most) {
        snprintf(what, cap, "KeepAlives not answered for %d s", (int)(now - n->side_ka_at));
        return 1;
    }
    most = SIDE_MISSED * n->side_beat_s;
    if (most < SIDE_SILENT_S) most = SIDE_SILENT_S;
    if (n->side_beat_s && now - n->side_claim_rx >= most) {
        snprintf(what, cap, "nothing on the claimed connection for %d s", (int)(now - n->side_claim_rx));
        return 1;
    }
    return 0;
}

static void side_poll(source_t *s)
{
    netip_t *n = s->priv;
    if (n->side == SIDE_OPENING) {
        int done = atomic_load(&n->side_done);
        if (!done) return;
        pthread_join(n->side_thr, NULL);
        n->side = SIDE_CLAIMING;
        n->side_claim_until = vg_mono_s() + SIDE_WAIT_S;
        if (done < 0) side_failed(s, n->side_what, SIDE_FIRST_S);
        return;
    }
    if (n->side == SIDE_CLAIMING) {
        char what[160];
        if (side_claim_poll(s, what, sizeof what) < 0) side_failed(s, what, AI_RETRY_S);
        return;
    }
    if (n->side != SIDE_UP) return;
    /* Every half AliveInterval: at the interval itself (30 s), both
     * NT98566 IPCs closed the subscriptions' connection within minutes,
     * where every 10 s kept it for half an hour. */
    int every = n->ctl.alive > 1 ? n->ctl.alive / 2 : 10;
    if (vg_mono_s() - n->ctl.last_sent >= every) {
        char req[96];
        int len = snprintf(req, sizeof req, "{\"Name\":\"KeepAlive\",\"SessionID\":\"0x%08X\"}", n->ctl.session);
        netip_ctl_send(&n->ctl, NETIP_KEEPALIVE, req, (size_t)len, 1);
        if (!n->side_ka_at) n->side_ka_at = vg_mono_s();
    }
    if (n->ctl.fd < 0) side_lost(s, "send failed");
    else {
        char why[160];
        if (side_read(s, n->ctl.fd, &n->side_rx[0], "subscriptions'", why, sizeof why) < 0 ||
            side_read(s, n->claim_fd, &n->side_rx[1], "claimed", why, sizeof why) < 0 ||
            side_silent(n, every, why, sizeof why))
            side_lost(s, why);
    }
}

/* Log in on a connection of its own (the subscriptions go there), and
 * claim that session's pushes on another, as XM's clients do; the
 * claim's answer is side_claim_poll's. 0, or -1 with n->side_what
 * (side_failed closes what was opened). */
static int side_open(netip_t *n)
{
    char *what = n->side_what;
    size_t cap = sizeof n->side_what;
    if (netip_ctl_login(&n->ctl, what, cap) < 0) return -1;
    n->claim_fd = net_connect(n->host, n->port, 3000, &n->side_quit, what, cap);
    if (n->claim_fd < 0) return -1;
    char req[192];
    int jl = snprintf(req, sizeof req,
                      "{\"Name\":\"OPIntelAnalysePushImg\",\"SessionID\":\"0x%08X\",\"OPIntelAnalysePushImg\":"
                      "{\"Channel\":%d,\"Opr\":\"Claim\"}}",
                      n->ctl.session, n->channel);
    uint8_t buf[20 + sizeof req + 2];
    netip_hdr_t h = { .version = 1, .session = n->ctl.session, .msgid = MSG_AI_CLAIM, .len = (uint32_t)jl + 2 };
    netip_hdr_put(buf, &h);
    memcpy(buf + 20, req, (size_t)jl);
    buf[20 + jl] = '\n';
    buf[21 + jl] = 0;
    if (send(n->claim_fd, buf, 22 + (size_t)jl, MSG_NOSIGNAL) != 22 + jl) {
        snprintf(what, cap, "the claim could not be sent");
        return -1;
    }
    return 0;
}

static void *side_thread(void *arg)
{
    netip_t *n = arg;
    vg_thread_name("aipush");
    int rc = side_open(n);
    atomic_store(&n->side_done, rc < 0 ? -1 : 1);
    return NULL;
}

/* side_open on a thread of its own: connecting and logging in take a slow
 * camera seconds, which this one, reading the video, does not have. */
static int side_start(source_t *s, char *what, size_t cap)
{
    netip_t *n = s->priv;
    n->side_quit = 0;
    n->side_what[0] = 0;
    atomic_store(&n->side_done, 0);
    if (netip_ctl_init(&n->ctl, &s->addr, &n->side_quit, what, cap) < 0) return -1;
    if (pthread_create(&n->side_thr, NULL, side_thread, n) != 0) {
        snprintf(what, cap, "no thread for them");
        return -1;
    }
    n->side = SIDE_OPENING;
    return 0;
}

/* SIDE_CLAIMING: the claim's answer (2063), read without waiting, so the
 * video is not held up by a camera that never gives it. 0 claimed or
 * still waiting, -1 with `what`. */
static int side_claim_poll(source_t *s, char *what, size_t cap)
{
    netip_t *n = s->priv;
    net_rx_t *rx = &n->side_rx[1];
    for (int reads = 0; reads < 4; ++reads) {
        while (net_rx_have(rx) >= 20) {
            const uint8_t *m = net_rx_data(rx);
            uint32_t len = get32(m + 16);
            if (m[0] != 0xff || len > 64 * 1024) {
                snprintf(what, cap, "the claim's answer is not NETIP");
                return -1;
            }
            if (net_rx_have(rx) < 20 + (size_t)len) break;
            if ((m[14] | m[15] << 8) == MSG_AI_CLAIM + 1) {
                char j[256];
                size_t l = len < sizeof j - 1 ? len : sizeof j - 1;
                memcpy(j, m + 20, l);
                j[l] = 0;
                int ret = json_int(j, "Ret", -1);
                net_rx_take(rx, 20 + (size_t)len);
                if (ret != 100) {
                    snprintf(what, cap, "claim refused (Ret %d)", ret);
                    return -1;
                }
                n->side = SIDE_UP;
                n->side_was_up = 1;
                n->side_up_at = n->side_claim_rx = vg_mono_s();
                n->side_ka_ok = 0;
                n->side_ka_at = n->side_beat_at = n->side_beat_s = 0;
                vg_log("CAM%d %s: AI pushes claimed on a connection of their own (session 0x%08X)", s->index + 1,
                       n->host, (unsigned)n->ctl.session);
                return 0;
            }
            net_rx_take(rx, 20 + (size_t)len);
        }
        size_t need = net_rx_have(rx) >= 20 ? 20 + (size_t)get32(net_rx_data(rx) + 16) : 20;
        ssize_t r = net_rx_fill(rx, n->claim_fd, need, MSG_DONTWAIT);
        if (r < 0) {
            snprintf(what, cap, "the claimed connection closed");
            return -1;
        }
        if (r == 0) break;
    }
    if (vg_mono_s() >= n->side_claim_until) {
        snprintf(what, cap, "no answer to the claim within %d s", SIDE_WAIT_S);
        return -1;
    }
    return 0;
}

static int netip_open(source_t *s)
{
    netip_t *n = s->priv;
    char req[512], reply[4096];
    if (netip_login(s) < 0) goto fail;
    /* The channel's name, without waiting for it: the reply is taken
     * wherever it comes (transact, poll). */
    if (!n->title_asked) {
        title_request(n, req, sizeof req);
        if (send_msg(n, MSG_TITLE, req) < 0) {
            snprintf(s->err, sizeof s->err, "send failed");
            goto fail;
        }
    }
    n->key_told = 0;
    n->mixed_told = 0;
    n->vdiscont = 0;
    memset(&n->aclock, 0, sizeof n->aclock);
    memset(&s->audio_info, 0, sizeof s->audio_info);

    char params[192];
    snprintf(params, sizeof params,
             "{\"Channel\":%d,\"CombinMode\":\"NONE\",\"StreamType\":\"%s\",\"TransMode\":\"TCP\"}",
             n->channel, n->stream);
    snprintf(req, sizeof req,
             "{\"Name\":\"OPMonitor\",\"SessionID\":\"0x%08X\",\"OPMonitor\":{\"Action\":\"Claim\",\"Parameter\":%s}}",
             n->session, params);
    if (transact(s, MSG_MONITOR_CLAIM, req, reply, sizeof reply, TRANSACT_SECS) < 0) goto fail;
    int ret = json_int(reply, "Ret", -1);
    if (ret != 100) {
        snprintf(s->err, sizeof s->err, "monitor refused (Ret %d)", ret);
        goto fail;
    }
    snprintf(req, sizeof req,
             "{\"Name\":\"OPMonitor\",\"SessionID\":\"0x%08X\",\"OPMonitor\":{\"Action\":\"Start\",\"Parameter\":%s}}",
             n->session, params);
    if (send_msg(n, MSG_MONITOR, req) < 0) {
        snprintf(s->err, sizeof s->err, "send failed");
        goto fail;
    }
    n->alarm_asked = 0;
    if (s->events && alarms_ask(s) < 0) {
        snprintf(s->err, sizeof s->err, "send failed");
        goto fail;
    }
    n->last_ka = vg_mono_s();
    clock_sync_connected(&n->sync);
    s->key_how = "NETIP OPForceIframe";
    s->codec = VG_CODEC_NONE;               /* the first I-frame says */
    return 0;
fail:
    netip_close(s);
    return -1;
}

static int frame_reserve(netip_t *n, size_t need)
{
    if (need <= n->frame_cap) return 0;
    if (need > FRAME_MAX) return -1;
    size_t c = n->frame_cap ? n->frame_cap : 256 * 1024;
    while (c < need) c *= 2;
    uint8_t *p = realloc(n->frame, c);
    if (!p) return -1;
    n->frame = p;
    n->frame_cap = c;
    return 0;
}

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

/* XM's I-frame header keeps the codec in the low nibble of its byte: the
 * high bits are bits 8-9 of width/8 (4-5) and of height/8 (6-7), for
 * pictures 2048 or more wide or high (Sofia's own stream parser reads them
 * so). A 2560x1440 H.265 main stream says 0x13, a 3840x2160 one 0x53. */
static vg_codec_t xm_codec(uint8_t b)
{
    return (b & 0x0F) == 3 ? VG_CODEC_H265 : (b & 0x0F) == 2 ? VG_CODEC_H264 : VG_CODEC_NONE;
}

/* The codec of a picture with no header to say it (a P-frame before the
 * first I-frame), from its first NAL unit: an H.265 one has the layer and
 * temporal id 0/1 in its second byte, and the forbidden and layer bits of
 * the first clear; H.264 slices (types 1, 5) have bit 0 of the first set. */
static vg_codec_t sniff_codec(const uint8_t *p, size_t len)
{
    size_t pos = 0, nl = 0;
    const uint8_t *nal = au_next_nal(p, len, &pos, &nl);
    if (!nal || nl < 2) return VG_CODEC_NONE;
    return (nal[0] & 0x81) == 0 && nal[1] == 0x01 ? VG_CODEC_H265 : VG_CODEC_H264;
}

/* Say what happened to the camera's audio, when it is news. */
static void audio_tell(netip_t *n, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void audio_tell(netip_t *n, const char *fmt, ...)
{
    char what[sizeof n->audio_told];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(what, sizeof what, fmt, ap);
    va_end(ap);
    if (!strcmp(what, n->audio_told)) return;
    snprintf(n->audio_told, sizeof n->audio_told, "%s", what);
    vg_log("netip %s ch%d %s: audio: %s", n->host, n->channel, n->stream, what);
}

static void audio_emit(source_t *s, const vg_audio_info_t *ai, const uint8_t *p, size_t len, unsigned samples)
{
    netip_t *n = s->priv;
    if (!samples) return;
    if (!audio_info_same(ai, &s->audio_info)) {
        s->audio_info = *ai;
        char t[48];
        audio_info_text(ai, t, sizeof t);
        audio_tell(n, "%s", t);
    }
    vg_audio_t a = {
        .info = &s->audio_info,
        .data = p,
        .len = len,
        .pts_us = av_clock_stamp(&n->aclock, samples, ai->rate, now_us()),
        .samples = samples,
    };
    s->audio(s->audio_user, &a);
}

/* A whole audio frame: G.711 samples, ADTS frames (or one raw AAC access
 * unit), an Opus packet. */
static void audio_frame(source_t *s, const uint8_t *p, size_t len)
{
    netip_t *n = s->priv;
    vg_audio_info_t ai = { .codec = n->acodec, .rate = n->arate, .channels = 1 };
    switch (n->acodec) {
    case VG_AUDIO_PCMA:
    case VG_AUDIO_PCMU:
        audio_emit(s, &ai, p, len, (unsigned)len);
        break;
    case VG_AUDIO_OPUS:
        ai.channels = opus_packet_stereo(p, len) ? 2 : 1;
        audio_emit(s, &ai, p, len, opus_packet_samples(p, len));
        break;
    case VG_AUDIO_AAC: {
        size_t hl, fl;
        uint8_t asc[2];
        if (adts_parse(p, len, &hl, &fl, asc) < 0) {
            /* No ADTS: one raw access unit, LC mono at the frame's rate. */
            if (aac_asc_make(2, n->arate, 1, asc) < 0) return;
            memcpy(ai.config, asc, 2);
            ai.config_len = 2;
            audio_emit(s, &ai, p, len, aac_au_samples(&ai));
            break;
        }
        while (len >= 7 && adts_parse(p, len, &hl, &fl, asc) == 0 && fl <= len) {
            aac_asc_t a;
            memcpy(ai.config, asc, 2);
            ai.config_len = 2;
            if (aac_asc_parse(asc, 2, &a) == 0) {
                ai.rate = a.rate;               /* the ADTS header's rate is the one */
                ai.channels = a.channels;
            }
            audio_emit(s, &ai, p + hl, fl - hl, aac_au_samples(&ai));
            p += fl;
            len -= fl;
        }
        break;
    }
    default:
        break;
    }
}

/* An audio frame's header (0x1FA): its codec and rate taken; 4 when vigil
 * plays it, 3 when the frame is to be skipped. */
static int audio_head(source_t *s, const uint8_t *p)
{
    netip_t *n = s->priv;
    if (!s->audio) return 3;
    n->acodec = netip_audio_codec(p[4]);
    n->arate = n->acodec == VG_AUDIO_OPUS ? 48000 : netip_audio_rate(p[5]);
    if (n->acodec != VG_AUDIO_NONE && n->arate) return 4;
    audio_tell(n, "codec 0x%02X at rate code %u is not one vigil plays; video alone", p[4], p[5]);
    return 3;
}

/* A message that opens with a frame header. No H.264 or H.265 NAL unit
 * starts 00 00 01 F9..FE (the forbidden bit is set), so inside a picture
 * this is another frame's header, never the picture's own bytes. */
static int frame_tag(const uint8_t *p, size_t len)
{
    return len >= 8 && !p[0] && !p[1] && p[2] == 1 && p[3] >= 0xF9 && p[3] <= 0xFE;
}

/* One media message body: start or continue a frame. */
static void media_chunk(source_t *s, const uint8_t *p, size_t len, au_emit_fn emit, void *user)
{
    netip_t *n = s->priv;
    size_t off = 0;
    /* A frame header where a picture's bytes belong. OpenIPC majestic sent
     * its audio from another thread than its video, and until
     * OpenIPC/majestic#470 an audio frame could go out between two of a
     * picture's messages, the picture going on after it. Taken as the
     * picture's bytes, the audio frame put its header in the slice and the
     * picture's last bytes then read as a lost sync; taken as the picture's
     * end, the picture was k x 8192 - 16 bytes long and its bottom missing.
     * Either way a hardware decoder could stall on the slice until its
     * timeout. So the audio frame is played and the picture goes on; a
     * video frame's header means the picture was cut, and it is dropped
     * rather than decoded.
     *
     * An audio or info frame longer than its own message is a cut too: its
     * rest would come where the picture's bytes are looked for, and nothing
     * tells the two apart. The picture is given up and the frame read as
     * any other. A dropped picture is a discontinuity: the next one emitted
     * says so, and nothing is decoded or recorded until a keyframe. */
    if (n->frame_want && (n->frame_kind == 1 || n->frame_kind == 2) && frame_tag(p, len)) {
        uint32_t tag = get32be(p);
        size_t side = p[6] | p[7] << 8;
        int keep = (tag == 0x1FA || tag == 0x1F9) && side <= len - 8;
        if (!n->mixed_told) {
            n->mixed_told = 1;
            vg_log("netip %s ch%d %s: a frame header (0x%03X) inside a picture, after %zu of its %zu bytes; %s",
                   n->host, n->channel, n->stream, (unsigned)tag, n->frame_len, n->frame_want,
                   keep ? "taken out, the picture kept" : "the picture dropped");
        }
        if (keep) {
            if (tag == 0x1FA && side && audio_head(s, p) == 4) audio_frame(s, p + 8, side);
            return;
        }
        n->frame_want = n->frame_len = 0;
        n->frame_kind = 0;
        n->vdiscont = 1;
    }
    if (n->frame_want == 0) {
        if (len < 8) return;
        uint32_t tag = get32be(p);
        size_t want;
        switch (tag) {
        case 0x1FC:
            if (len < 16) return;
            n->codec = xm_codec(p[4]);
            n->keyed = 1;
            /* What a camera sends is the first thing to know when its
             * picture does not come: said once per connection. */
            if (!n->key_told) {
                n->key_told = 1;
                vg_log("netip %s ch%d %s: I-frame, codec byte 0x%02X (%s), %ux%u, %u fps", n->host, n->channel,
                       n->stream, p[4], n->codec != VG_CODEC_NONE ? vg_codec_name(n->codec) : "not H.264/H.265",
                       (p[6] | (p[4] >> 4 & 3u) << 8) * 8u, (p[7] | (unsigned)(p[4] >> 6) << 8) * 8u, p[5] & 0x1Fu);
            }
            want = get32(p + 12);
            off = 16;
            n->frame_kind = n->codec != VG_CODEC_NONE ? 1 : 3;
            break;
        case 0x1FD:
            want = get32(p + 4);
            off = 8;
            /* Before the first I-frame: still video, so it holds off the
             * no-data reconnect (au_norm drops it). A camera with a GOP
             * longer than that would otherwise be dropped before its first
             * I-frame, again and again. */
            if (!n->keyed) n->codec = sniff_codec(p + off, len - off);
            n->frame_kind = n->codec != VG_CODEC_NONE ? 2 : 3;
            break;
        case 0x1FE:
            if (len < 16) return;
            want = get32(p + 12);
            off = 16;
            n->frame_kind = 3;
            break;
        case 0x1FA:
            want = p[6] | p[7] << 8;
            off = 8;
            n->frame_kind = audio_head(s, p);
            break;
        case 0x1F9:
            want = p[6] | p[7] << 8;
            off = 8;
            n->frame_kind = 3;
            break;
        default:
            return;                         /* lost sync; wait for the next tag */
        }
        if (want == 0 || want > FRAME_MAX) { n->frame_kind = 0; return; }
        n->frame_want = want;
        n->frame_len = 0;
    }
    size_t take = len - off;
    if (take > n->frame_want - n->frame_len) take = n->frame_want - n->frame_len;
    if (n->frame_kind != 3) {
        if (frame_reserve(n, n->frame_len + take) < 0) { n->frame_kind = 3; }
        else memcpy(n->frame + n->frame_len, p + off, take);
    }
    n->frame_len += take;
    if (n->frame_len < n->frame_want) return;

    if (n->frame_kind == 4) audio_frame(s, n->frame, n->frame_len);
    if (n->frame_kind == 1 || n->frame_kind == 2) {
        s->codec = n->codec;
        vg_au_t au = {
            .codec  = n->codec,
            .data   = n->frame,
            .len    = n->frame_len,
            .pts_us = now_us(),
            .key    = n->frame_kind == 1,
            .discont = n->vdiscont,
        };
        n->vdiscont = 0;
        emit(user, &au);
    }
    n->frame_want = n->frame_len = 0;
    n->frame_kind = 0;
}

void netip_media_feed(source_t *s, const uint8_t *body, size_t len, au_emit_fn emit, void *user)
{
    media_chunk(s, body, len, emit, user);
}

/* Its answer to a keyframe request: Ret 100, or it cannot. */
static void key_answer(source_t *s, const uint8_t *body, size_t len)
{
    netip_t *n = s->priv;
    char j[256];
    size_t l = len < sizeof j - 1 ? len : sizeof j - 1;
    memcpy(j, body, l);
    j[l] = 0;
    int ret = json_int(j, "Ret", -1);
    if (ret == 100) return;
    /* busy, most likely: asked again, off after a few in a row (key_req.h) */
    if (!key_req_said_no(&s->key)) return;
    if (!n->kf_told)
        vg_log("CAM%d %s: it does not take keyframe requests (OPForceIframe Ret %d, %d in a row): not asked again on "
               "this connection", s->index + 1, n->host, ret, KEY_IGNORED_N);
    n->kf_told = 1;
}

/* The camera's clock to the recorder's local time, as XM's own clients set
 * it. The answer comes to the poll. */
static int time_sync(source_t *s)
{
    netip_t *n = s->priv;
    char req[160], t[32];
    time_t now = time(NULL);
    struct tm tm;
    clock_sync_tried(&n->sync);
    localtime_r(&now, &tm);
    strftime(t, sizeof t, "%Y-%m-%d %H:%M:%S", &tm);
    snprintf(req, sizeof req, "{\"Name\":\"OPTimeSetting\",\"OPTimeSetting\":\"%s\",\"SessionID\":\"0x%08X\"}", t,
             n->session);
    return send_msg(n, MSG_TIME_SET, req);
}

static void time_answer(source_t *s, const uint8_t *body, size_t len)
{
    netip_t *n = s->priv;
    char j[256];
    size_t l = len < sizeof j - 1 ? len : sizeof j - 1;
    memcpy(j, body, l);
    j[l] = 0;
    int ret = json_int(j, "Ret", -1), told = ret == 100 ? 1 : 2;
    if (n->sync_told == told) return;
    n->sync_told = told;
    if (ret == 100) vg_log("CAM%d %s: its clock set to the recorder's", s->index + 1, n->host);
    else vg_log("CAM%d %s: its clock could not be set (OPTimeSetting: Ret %d)", s->index + 1, n->host, ret);
}

static int netip_keyframe(source_t *s)
{
    netip_t *n = s->priv;
    char req[192];
    int sub = strcmp(n->stream, "Main") != 0;
    if (key_netip_body(req, sizeof req, n->session, n->channel, sub) < 0) return -1;
    /* A send that fails is the connection's end, which the poll says. */
    return send_msg_cs(n, KEY_NETIP_REQ, req, n->channel, sub) < 0 ? 1 : 0;
}

/* A message's length from its header (net_rx_t.msg_len). */
static size_t msg_len(const uint8_t *p, size_t have)
{
    return have < 20 ? 0 : 20 + (size_t)get32(p + 16);
}

static int netip_poll(source_t *s, au_emit_fn emit, void *user)
{
    netip_t *n = s->priv;
    int got = 0;
    time_t now = vg_mono_s();
    if (now - n->last_ka >= n->alive) {
        char req[128];
        snprintf(req, sizeof req, "{\"Name\":\"KeepAlive\",\"SessionID\":\"0x%08X\"}", n->session);
        send_msg(n, MSG_KEEPALIVE, req);
        n->last_ka = now;
    }
    /* The channel's events switched on or off since the connection began. */
    if (s->events && !n->alarm_asked && alarms_ask(s) < 0) {
        snprintf(s->err, sizeof s->err, "send failed");
        return -1;
    }
    if (!s->events && n->alarm_reported) alarms_clear(s);
    if (clock_sync_due(&n->sync, s->time_sync) && time_sync(s) < 0) {
        snprintf(s->err, sizeof s->err, "send failed");
        return -1;
    }
    if (ai_tick(s) < 0) {
        snprintf(s->err, sizeof s->err, "send failed");
        return -1;
    }
    side_poll(s);
    /* The first read of each call waits (1 s socket timeout), and lets a
     * burst arrive (net_rx_t.msg_len); later ones only drain what is already
     * there. Never a busy loop. Each read takes all the socket holds, and
     * every whole message in it is handled in place. */
    n->rx.msg_len = msg_len;
    for (int reads = 0; reads < 64; ++reads) {
        size_t need = 20;
        while (net_rx_have(&n->rx) >= 20) {
            const uint8_t *h = net_rx_data(&n->rx);
            if (h[0] != 0xff) { snprintf(s->err, sizeof s->err, "protocol error"); return -1; }
            uint32_t len = get32(h + 16);
            if (len > FRAME_MAX) { snprintf(s->err, sizeof s->err, "protocol error"); return -1; }
            need = 20 + (size_t)len;
            if (net_rx_have(&n->rx) < need) break;
            const uint8_t *body = h + 20;
            int msgid = h[14] | h[15] << 8;
            if (push_take(s, msgid, body, len)) {
                /* an AI push record (or a part of one) */
            } else if (msgid == MSG_MONITOR_DATA) {
                media_chunk(s, body, len, emit, user);
                got = 1;
            } else if (msgid == MSG_TITLE + 1) {
                take_title(s, body, len);
            } else if (msgid == MSG_ALARM_INFO) {
                alarm_info(s, body, len);
            } else if (msgid == MSG_ALARM_SET + 1) {
                alarm_answer(s, body, len);
            } else if (msgid == MSG_AI_SUB + 1) {
                ai_answer(s, body, len);
            } else if (msgid == MSG_TIME_SET + 1) {
                time_answer(s, body, len);
            } else if (msgid == KEY_NETIP_RSP) {
                key_answer(s, body, len);
            }
            /* Other messages (keepalive replies) are ignored. */
            net_rx_take(&n->rx, need);
            need = 20;
        }
        ssize_t r = net_rx_fill(&n->rx, n->fd, need, reads ? MSG_DONTWAIT : 0);
        if (r == 0) return got;
        if (r == -1) { snprintf(s->err, sizeof s->err, "connection closed"); return -1; }
        if (r == -3) { snprintf(s->err, sizeof s->err, "out of memory"); return -1; }
        if (r < 0) {
            snprintf(s->err, sizeof s->err, "recv: %s", strerror(errno));
            return -1;
        }
    }
    return got;
}

static void netip_destroy(source_t *s)
{
    netip_t *n = s->priv;
    if (!n) return;
    ai_pair_flush(&n->pair, NULL, NULL);
    side_close(n);
    net_rx_free(&n->side_rx[0]);
    net_rx_free(&n->side_rx[1]);
    free(n->push);
    net_rx_free(&n->rx);
    free(n->frame);
    free(n);
    s->priv = NULL;
}

const source_ops_t source_netip_ops = {
    .scheme  = "netip",
    .create  = netip_create,
    .open    = netip_open,
    .poll    = netip_poll,
    .close   = netip_close,
    .destroy = netip_destroy,
    .title   = netip_title,
    .keyframe = netip_keyframe,
};
