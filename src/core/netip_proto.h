/* SPDX-License-Identifier: GPL-3.0-or-later */
/* netip_proto.h — Xiongmai NETIP (DVRIP) as a device speaks it: the
 * message header and the media framing, as pure functions, for vigild's
 * NETIP server (src/api/netip_srv.c). The client side is
 * source/source_netip.c; the two must stay each other's inverse, which
 * test_core checks by playing what these write through that parser.
 *
 * Sources: Xiongmai's "DVR interface protocol" V1.0.0 and "stream frame
 * format" documents (in OpenIPC python-dvr, doc/), and what XM cameras
 * and recorders send.
 *
 *   header   20 bytes, little-endian: u8 0xFF, u8 version, u16 0,
 *            u32 session, u32 sequence, u8 total / u8 current packet (in
 *            a media message: u8 channel / u8 end flag), u16 msgid,
 *            u32 body length; bodies at most 16 KiB.
 *   control  JSON + "\n\0"; a reply's msgid is the request's + 1.
 *   media    msgid 1412 (live) messages carrying frames, a frame's header
 *            first and its payload continuing over the next messages:
 *              00 00 01 FC  I-frame: u8 codec (low nibble 2 H.264,
 *                           3 H.265; bits 4-5 bits 8-9 of width/8,
 *                           bits 6-7 those of height/8), u8 fps (bits
 *                           0-4), u8 width/8, u8 height/8, u32 time,
 *                           u32 length                      (16 bytes)
 *              00 00 01 FD  P-frame: u32 length             (8 bytes)
 *            the payload Annex-B; time = second | minute << 6 | hour << 12
 *            | day << 17 | month << 22 | (year - 2000) << 26.
 */
#ifndef NETIP_PROTO_H
#define NETIP_PROTO_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "vg_types.h"

#define NETIP_HDR_LEN     20
#define NETIP_BODY_MAX    (16u << 10)       /* the documents' limit per message */
#define NETIP_FRAME_HEAD  16                /* room for the longest frame header */

enum {
    NETIP_LOGIN = 1000, NETIP_LOGOUT = 1002, NETIP_KEEPALIVE = 1006,
    NETIP_SYSINFO = 1020,
    NETIP_CONFIG_SET = 1040, NETIP_CONFIG_GET = 1042, NETIP_DEFAULT_GET = 1044,
    NETIP_TITLE_SET = 1046, NETIP_TITLE_GET = 1048,
    NETIP_ABILITY_GET = 1360,
    NETIP_MONITOR = 1410, NETIP_MONITOR_DATA = 1412, NETIP_MONITOR_CLAIM = 1413,
    NETIP_LOG_QUERY = 1442,             /* OPLogQuery: the camera's own log */
    NETIP_MACHINE = 1450,               /* OPMachine: reboot */
    NETIP_TIME_QUERY = 1452,
    NETIP_ALARM_SET = 1500, NETIP_ALARM_INFO = 1504,
    NETIP_VERSION_QUERY = 2016,         /* OPVersionReq: a newer firmware on the camera's update server */
    NETIP_AI_SUB = 2060,                /* OPIntelAnalysePushImg (ai_push.h); answered 2061 */
};

typedef struct {
    uint8_t  version;
    uint32_t session, seq;
    uint8_t  total, cur;            /* media: channel, end flag */
    uint16_t msgid;
    uint32_t len;
} netip_hdr_t;

void netip_hdr_put(uint8_t out[NETIP_HDR_LEN], const netip_hdr_t *h);
/* 0, or -1 when it does not start with 0xFF. */
int  netip_hdr_get(const uint8_t in[NETIP_HDR_LEN], netip_hdr_t *h);
/* Whether a body of `len` bytes (the header's, the peer's word) still
 * fits after the `have` bytes already taken, `max` in all. Not have +
 * len <= max: with a 32-bit size_t a length near 4 GiB wraps that sum. */
int  netip_len_fits(size_t have, uint32_t len, size_t max);

/* The frame header for an access unit of `len` bytes: an I-frame (`key`)
 * says the codec, the picture's size and fps and the time `t` (local),
 * a P-frame only its length. Returns its length (16 or 8), 0 for a codec
 * NETIP cannot say. */
size_t netip_frame_head(uint8_t out[NETIP_FRAME_HEAD], int key, vg_codec_t codec, unsigned width,
                        unsigned height, unsigned fps, const struct tm *t, uint32_t len);

/* XM's packed date and time, and back (tm_year, tm_mon as struct tm). */
uint32_t netip_time_pack(const struct tm *t);
void     netip_time_unpack(uint32_t v, struct tm *t);

/* The login request's JSON (msgid 1000): EncryptType MD5, LoginType
 * DVRIP-Web, PassWord the Sofia hash of `pass`, UserName `user` (any
 * characters, JSON-escaped). 0, or -1 when it does not fit `cap`. */
int netip_login_body(const char *user, const char *pass, char *out, size_t cap);

/* "0x0000000B" (or decimal) -> 11. 0, or -1. */
int netip_session_parse(const char *s, uint32_t *v);

/* The channels a login's answer (JSON, `len` bytes) says the device has:
 * its ChannelNum, a number from 1 to 256 or the same as text; 0 when it
 * does not say, or says something else. */
int netip_login_channels(const char *body, size_t len);

/* OPMonitor's StreamType: "Main" 0, "Extra1"/"Extra"/"Sub" 1, -1 other. */
int netip_stream_type(const char *s);

/* ---- alarms -------------------------------------------------------------
 *
 * A client that sends AlarmSet (msgid 1500, {"Name": "", "SessionID": ...};
 * python-dvr's alarmStart) on a logged-in connection is answered 1501
 * {"Ret": 100} and from then on pushed AlarmInfo messages (msgid 1504) on
 * that connection, one per change:
 *   {"Name": "AlarmInfo", "SessionID": "0x...", "AlarmInfo": {"Channel": 0,
 *    "Event": "VideoMotion", "StartTime": "2026-11-28 10:00:00",
 *    "Status": "Start"}}
 * "Stop" when it ends. Events seen from XM firmwares and OpenIPC majestic:
 * VideoMotion, VideoLoss, VideoBlind, LocalAlarm, NetAlarm, VideoAnalyze,
 * HumanDetect, appEventHumanDetectAlarm, FaceDetect, CarShapeDetect,
 * PlateDetect (a licence plate read: a vehicle; its text and pictures
 * come with the AI push, ai_push.h), and
 * the device's own (StorageNotExist, StorageFailure, StorageLowSpace,
 * NetAbort, NetIPConflict). Some firmwares push only to an alarm server
 * set in their configuration; they answer AlarmSet and send nothing. */

typedef struct {
    int      channel;               /* the device's channel, 0-based; -1 not said */
    char     event[32];             /* its name, cut to fit */
    unsigned type;                  /* CH_EV_* (CH_EV_OTHER for one vigil does not know) */
    int      what;                  /* CAM_EV_START, CAM_EV_STOP, CAM_EV_PULSE (no Status) */
    int      known;                 /* the name was recognised */
    int      plate_stop;            /* a plate read's Stop: nothing to report (a pulse was) */
} netip_alarm_t;

/* An AlarmInfo message's body (JSON, with or without the trailing
 * "\n\0"). 0, or -1 when it holds no AlarmInfo with an Event. */
int netip_alarm_parse(const char *body, size_t len, netip_alarm_t *a);

/* The CH_EV_* type of an AlarmInfo Event; 0 if the name says nothing vigil
 * knows (it is then CH_EV_OTHER). */
unsigned netip_alarm_type(const char *event);

/* The other way, for a device's own AlarmInfo: XM's Event name for CH_EV_*
 * type `type` (one bit), the one XM's clients show: VideoMotion,
 * appEventHumanDetectAlarm, FaceDetect, CarShapeDetect, VideoLoss,
 * VideoBlind, LocalIO (the names in XM clients' table), and VideoAnalyze for the rules and the rest. An animal is
 * VideoMotion for a stock client, told apart by its ObjectType. */
const char *netip_alarm_name(unsigned type);
/* The AlarmInfo's optional ObjectType for `type` ("animal"), NULL none:
 * a key stock clients ignore and a custom one reads. */
const char *netip_alarm_object(unsigned type);

/* A recording as an XM device lists it (OPFileQuery's FileName), in XM's
 * shape: "/idea0/2026-12-05/001/10.08.41-10.23.30[R][@6932a8f9][0].h264"
 * -- the day and the times local, the directory the channel (1-based),
 * the letter the kind (R all the time, M motion, A alarm, H by hand), @
 * the start as Unix seconds in hex (the times alone are ambiguous across
 * a DST change), the last brackets the stream (0 main, 1 sub). XM's
 * clients hand the name back to play the file. The name's length, 0 when
 * it did not fit. */
size_t netip_file_name(char *out, size_t cap, int ch, int stream, time_t from, time_t to, char kind);
/* The other way: 0 with the channel (0-based), stream, start (Unix
 * seconds) and kind; -1 for a name not made by netip_file_name. */
int netip_file_parse(const char *name, int *ch, int *stream, time_t *from, char *kind);

/* An event picture (ai_img.h) as an XM picture file: channel `ch`
 * (0-based), its time, kind letter (N, U, F), the detection's `id` and
 * picture (1 whole, 2 target): "/idea0/2026-12-11/001/06.16.45-06.16.45
 * [N][@<id hex>][1].jpg". Its length, 0 when it does not fit. */
size_t netip_pic_name(char *out, size_t cap, int ch, time_t t, char kind, uint64_t id, int pic);
/* ... and back: 0 with the channel, id and picture; -1 another name. */
int netip_pic_parse(const char *name, int *ch, uint64_t *id, int *pic);

/* The 16-byte header of a picture as an XM media frame (0x1FE, as an
 * I-frame's: its size in 8-pixel units, the time `t`, local, packed, its
 * length), the frame a JPEG is sent in (OPBreviaryPic's pictures). */
size_t netip_pic_head(uint8_t out[16], unsigned width, unsigned height, const struct tm *t, uint32_t len);
/* One of XM's audio frames at the start of `buf` (talk's 1432 bodies,
 * a camera's 0x1FA frames): 00 00 01 FA, the codec byte, the rate byte,
 * the payload's 16-bit length (little-endian), the payload. *code,
 * *rate, *data and *n are the frame's, a payload longer than what is
 * left cut to it. The bytes taken, header and payload; 0 when `buf`
 * does not start with a frame (nothing taken). */
size_t netip_audio_frame(const uint8_t *buf, size_t len, uint8_t *code, uint8_t *rate, const uint8_t **data,
                         size_t *n);
/* XM's "YYYY-MM-DD hh:mm:ss" (local time) as Unix seconds; -1 if not
 * exactly that, or not a time that exists (a 13th month, the 30th of
 * February, an hour summer time skips). */
time_t netip_time_parse(const char *s);

#endif /* NETIP_PROTO_H */
