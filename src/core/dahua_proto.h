/* SPDX-License-Identifier: GPL-3.0-or-later */
/* dahua_proto.h — Dahua's private protocol ("DVRIP", TCP 37777) as a
 * client speaks it, as pure functions: the packets, the login, the DHAV
 * media container, the events and the PTZ codes. The connection is
 * dahua_ctl.c, the live source source/source_dahua.c, PTZ ptz_dahua.c.
 *
 * Dahua publishes no description of it. What is here comes from open
 * clients and published documents only:
 *   [B] BetterNVR (github.com/techkrzysiek/BetterNVR, GPL-3.0;
 *       app/.../proto/Dvrip.kt, DahuaClient.kt, Dhav.kt): the packets
 *       of the login, the sub-connections, live view in both of the
 *       recorders' dialects, checked by its author against libnetsdk and
 *       NVR4216-EI / NVR5216-EI recorders and a DH-C4K-P camera;
 *   [C] mcw0/DahuaConsole (MIT; net.py, dahua_logon_modes.py): the
 *       realm/random login, JSON over DVRIP (0xf6), the login's error
 *       codes, eventManager and client.notifyEventStream;
 *   [D] OpenIPC python-dhip (MIT; dahua/const.py, client.py, events.py):
 *       the JSON-RPC methods (global.*, configManager, ptz.*,
 *       eventManager) as a live camera answers them over DHIP;
 *   [F] FFmpeg's DHAV demuxer (libavformat/dhav.c, LGPL-2.1+): the frame
 *       header, its extensions and the codec numbers;
 *   [H] Dahua's "HTTP API for IP cameras" (ptz.cgi codes and arguments,
 *       eventManager.cgi event codes), which the JSON-RPC names follow.
 * No code is taken from any of them.
 *
 * Packets: a 32-byte header, then u32 LE at offset 4 bytes of payload.
 *
 *   a0 01 ..  realm request: 20 zero bytes, then 05 02 01 01 00 00 a1 aa
 *             at 24 [B]; answered b0 with "Realm:Login to <id>\r\n
 *             Random:<n>\r\n\r\n" [B][C]
 *   a0 05 ..  login: payload "<user>&&" H2 H1, 05 02 00 08 00 00 a1 aa at
 *             24 [B]; H2 = MD5(user:random:MD5(user:realm:pass)) and
 *             H1 = MD5(gen1(pass)), upper-case hex [B] (DahuaConsole's
 *             H1 differs and is marked unconfirmed there [C])
 *   b0        login answer: bytes 8-9 big-endian 0x0008 done, 0x0100
 *             wrong password, 0x0101 no such user, 0x0104 locked, 0x0111
 *             not initialised, 0x0303 logged in already; u32 session at
 *             16; channels byte 10 (byte 2 the high byte); the dialect's
 *             version in the high nibble of byte 3 [B][C]
 *   a1        heartbeat, every 20 s [B]
 *   f6        JSON-RPC: u32 request id at 8, u32 whole message's length
 *             at 16 (a longer answer comes in parts of the same id), u32
 *             session at 24; {"method","params","id","session"[,"object"]}
 *             answered {"result","params"|"error","id"}; the device's own
 *             calls (client.notifyEventStream) come the same way [B][C]
 *   f4        text commands, "Key:Value\r\n" lines ending "\r\n\r\n",
 *             answered f4 with the same TransactionID and FaultCode:OK [B]
 *   live      a dialect version 5 or lower: a second connection says f1
 *             (u32 session at 8, type 1 at 12, channel + 1 at 13 and its
 *             high byte at 2), answered f1; then 11 on the first: bytes
 *             8.. one per channel (1: wanted), byte 3 = 1, payload one byte
 *             per channel (16 at least): 0 main stream, 1 sub [B].
 *             Above 5: f4 AddObject ...ControlConnection.Passive gives a
 *             ConnectionID; the second connection says AckSubChannel with
 *             it, and Monitor.General state:1 (channel 0-based, stream 0/1)
 *             starts the stream [B]. Either way the second connection then
 *             carries bc packets whose payloads are a DHAV byte stream.
 *   DHAV      "DHAV", u8 type (fd I, fc P, fb B, f0 audio, f1 other),
 *             u8 subtype, u8 channel, u8 subtype, u32 sequence at 8, u32
 *             whole frame's length at 12, u32 time at 16 (as NETIP's),
 *             u16 ms at 20, u8 extensions' length at 22, u8 checksum; the
 *             extensions (80: width/8, height/8; 81: codec 2/4/8 H.264,
 *             0c H.265, fps; 82: u16 width, height; 83: channels, codec,
 *             rate index; others skipped by their size), the payload
 *             (Annex-B, or audio), then "dhav" and the length again [B][F].
 *             Audio codecs and rates as XM's (audio_fmt.h): 0e G.711A,
 *             0a / 16 G.711U, 1a AAC.
 */
#ifndef DAHUA_PROTO_H
#define DAHUA_PROTO_H

#include <stddef.h>
#include <stdint.h>

#include "vg_types.h"

#define DH_PORT         37777
#define DH_HDR_LEN      32
#define DH_PAYLOAD_MAX  (8u << 20)

enum {
    DH_CMD_MONITOR   = 0x11,
    DH_CMD_LOGIN     = 0xa0,
    DH_CMD_HEARTBEAT = 0xa1,
    DH_CMD_LOGIN_REP = 0xb0,
    DH_CMD_LIVE      = 0xbc,
    DH_CMD_SUBCONN   = 0xf1,
    DH_CMD_TEXT      = 0xf4,
    DH_CMD_RPC       = 0xf6,
};

/* Above this version the device takes the text commands (f4) for live
 * view; up to it, the binary ones (f1, 11) [B]. */
#define DH_TEXT_VERSION 5

uint32_t dh_get32(const uint8_t *p);
void     dh_put32(uint8_t *p, uint32_t v);

/* A header for `cmd` with `len` bytes of payload, the rest zero. */
void dh_header(uint8_t h[DH_HDR_LEN], int cmd, size_t len);
void dh_realm_request(uint8_t h[DH_HDR_LEN]);
void dh_login_header(uint8_t h[DH_HDR_LEN], size_t len);
void dh_rpc_header(uint8_t h[DH_HDR_LEN], uint32_t id, uint32_t session, size_t len);
/* The second connection of live view (dialects up to 5), `channel` 0-based. */
void dh_subconn_header(uint8_t h[DH_HDR_LEN], uint32_t session, int channel);
/* The monitor request (dialects up to 5): `channel` (0-based, < 24) wanted
 * on `stream` (0 main, 1 sub), or none when `channel` < 0. Header and
 * payload into `out`; its length, 0 when it does not fit. */
size_t dh_monitor(uint8_t *out, size_t cap, int channel, int stream, int channels);

/* Dahua's 8-character password hash ("gen1") [B][C]. */
void dh_gen1_hash(const char *pass, char out[9]);
/* Upper-case hex MD5 of `s`. */
void dh_md5_upper(const char *s, char out[33]);
/* The login's payload: "<user>&&" H2 H1. Its length, or -1. */
int  dh_login_body(char *out, size_t cap, const char *user, const char *pass, const char *realm,
                   const char *random);

/* The value of `key` in "Key:Value\r\n" lines (the realm answer, the text
 * commands): 1 with `out` set, 0 none. */
int  dh_kv(const char *text, size_t len, const char *key, char *out, size_t cap);

typedef struct {
    int      result;                /* bytes 8-9: 0x0008 done */
    uint32_t session;
    int      channels;
    int      version;               /* the dialect */
} dh_login_t;
void dh_login_parse(const uint8_t h[DH_HDR_LEN], dh_login_t *out);
/* Why a login was refused, and whether it is the user or the password
 * (*auth 1). */
const char *dh_login_error(int result, int *auth);

/* ---- DHIP ---------------------------------------------------------------------------- *
 *
 * The newer framing of the same JSON-RPC (RPC2): a 32-byte little-endian
 * header, u32 0x20 (the head flag), "DHIP", u32 session, u32 request id,
 * u32 package length (message + data), u32 package index, u32 message
 * length, u32 data length; then the JSON [C] (net.py proto_header,
 * _p2p_len) [D] (dahua/transport.py; checked on a live SD-2N-4G, firmware
 * 30.13, on TCP 5000). Devices serve it on its own port (5000 on that
 * camera) and newer firmware on 37777 beside DVRIP, the first bytes
 * telling the two apart. Its login is two global.login calls [C]
 * (dahua_dhip_login) [D]: the first with an empty password, answered by an
 * error (268632079, or 401) whose params give realm, random and the
 * encryption wanted; the second with the password as that encryption says:
 *   Default    MD5(user:random:MD5(user:realm:pass)), upper-case hex
 *   OldDigest  the 8-character gen1 hash
 *   Plain      the password itself;  Basic  base64(user:pass)
 * and authorityType / passwordType set to the encryption's name. Its
 * other answers: 268632081 the account locked, 268632086 the device not
 * initialised [C]. Live media is not part of it (a device answers
 * streamReader.* and media.* with 400 [D]): video stays on DVRIP's second
 * connection, or the device's RTSP. */
#define DH_DHIP_PORT    5000
#define DH_DHIP_MAGIC   0x50494844u     /* "DHIP" */
#define DH_RPC_CHALLENGE  268632079     /* also 401 */
#define DH_RPC_LOCKED     268632081
#define DH_RPC_UNINIT     268632086

void dh_dhip_header(uint8_t h[DH_HDR_LEN], uint32_t session, uint32_t id, size_t len);
/* 1 when `h` is a DHIP header. */
int  dh_is_dhip(const uint8_t h[DH_HDR_LEN]);
/* The JSON's length in a DHIP header (message, else package length). */
size_t dh_dhip_len(const uint8_t h[DH_HDR_LEN]);
/* The second global.login's password for `encryption` ("Default",
 * "OldDigest", "Plain", "Basic"; NULL or "": Default). Its length, or -1
 * (an encryption this client does not know, or no room). */
int  dh_rpc_password(char *out, size_t cap, const char *encryption, const char *user, const char *pass,
                     const char *realm, const char *random);
/* Why the second global.login failed (its error code): *auth 1 for the
 * user or password and a locked account, 0 for an uninitialised device. */
const char *dh_rpc_login_error(int code, int *auth);

/* ---- DHAV ---------------------------------------------------------------------------- */

enum { DHAV_P = 0xfc, DHAV_I = 0xfd, DHAV_B = 0xfb, DHAV_AUDIO = 0xf0, DHAV_AUX = 0xf1 };

typedef struct {
    int            type;            /* DHAV_* */
    uint32_t       seq;
    uint16_t       ms;
    /* video: the codec and size said by this frame or an earlier one */
    vg_codec_t     codec;
    int            width, height, fps;
    /* audio: as XM's codes say (VG_AUDIO_NONE: one vigil does not take) */
    vg_acodec_t    acodec;
    unsigned       arate;
    int            achannels;
    int            acode;           /* the codec byte as it came; -1 none */
    const uint8_t *data;            /* the payload */
    size_t         len;
} dhav_frame_t;

typedef void (*dhav_fn)(void *user, const dhav_frame_t *f);

/* A DHAV byte stream cut anywhere: bytes in, whole frames out (checked
 * by their trailer; one that fails it counts in `bad` and is skipped). */
typedef struct {
    uint8_t   *buf;
    size_t     len, cap;
    vg_codec_t codec;
    int        width, height, fps;
    unsigned   bad;
} dhav_t;

/* 0, or -1 when a frame would not fit DH_PAYLOAD_MAX (the buffer is then
 * dropped and parsing starts again at the next frame). */
int  dhav_feed(dhav_t *d, const uint8_t *p, size_t len, dhav_fn fn, void *user);
void dhav_reset(dhav_t *d);
void dhav_free(dhav_t *d);

/* ---- events -------------------------------------------------------------------------- */

#include "det_box.h"

#define DH_EV_CODE 40

typedef struct {
    char     code[DH_EV_CODE];      /* "VideoMotion", "CrossLineDetection", ... */
    int      action;                /* cam_events.h's CAM_EV_START, _STOP, _PULSE; -1 other */
    int      index;                 /* the channel (an alarm input's number for AlarmLocal); -1 none */
    unsigned type;                  /* CH_EV_* bit; 0: not an alarm vigil shows */
    /* An IVS event's object: Data.Object (or Data.Objects' first) with a
     * BoundingBox [x0, y0, x1, y1] in Dahua's 8192 x 8192 frame (top
     * left 0, 0: their HTTP API's relative coordinates; not checked
     * against a device here) and its ObjectType. */
    int       has_box;
    det_box_t box;
    unsigned  box_as;               /* DET_BOX_PEOPLE / _VEHICLE as ObjectType says; 0 */
} dh_event_t;

/* The CH_EV_* bit of an event code; 0 for the device's other news
 * (NewFile, TimeChange, ...). [H]: the event codes; the smart ones as
 * the IVS rules name them. */
unsigned dh_event_type(const char *code);
/* The events of a client.notifyEventStream call (its params.eventList,
 * or one bare event): how many went into `out` (at most `max`); -1 when
 * it is not one. */
int dh_events_parse(const char *json, size_t len, dh_event_t *out, int max);

/* ---- PTZ ----------------------------------------------------------------------------- */

/* The ptz.start code for a move (the PTZ_AXES values of ptz.h: pan +
 * right, tilt + up, zoom + in, focus + far, iris + open; NULL: none) and
 * its arguments: speeds 1..8, a diagonal's in arg1 (vertical) and arg2
 * (horizontal), the others' in arg2 [H]. Pan/tilt first, then zoom,
 * focus, iris: one at a time. */
const char *dh_ptz_code(const double v[5], int *arg1, int *arg2);

/* ---- a still picture --------------------------------------------------------------------- */

/* Dahua's HTTP picture of the device's channel `ch0` (from 0), its main
 * stream's; `port` 0: 80. */
void dh_snapshot_url(const char *host, int port, int ch0, char *out, size_t cap);

#endif /* DAHUA_PROTO_H */
