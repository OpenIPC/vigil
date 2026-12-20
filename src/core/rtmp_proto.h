/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rtmp_proto.h — RTMP's wire formats, pure (docs/rtmp.md): the
 * addresses, the handshake, the chunk stream both ways, AMF0 for the
 * commands, and FLV's audio and video tag bodies that carry the media.
 *
 * Adobe's RTMP specification 1.0 (2012) for the chunks and the messages,
 * AMF0 (2007) for the commands, FLV 10.1 for the tags; H.265 as Enhanced
 * RTMP v1 (Veovera, 2023: an extended video tag header with FourCC
 * 'hvc1'), and on reading also as the older codec id 12 Chinese servers
 * and cameras use (the same layout as H.264's with an hvcC record).
 * No I/O here (rtmp_client.h does it), so the tests drive every byte.
 */
#ifndef RTMP_PROTO_H
#define RTMP_PROTO_H

#include <stddef.h>
#include <stdint.h>

#include "vg_types.h"

#define RTMP_PORT       1935
#define RTMPS_PORT      443
#define RTMP_HS_SIZE    1536            /* C1, S1, C2, S2 */
#define RTMP_CHUNK_OUT  4096            /* the chunk size vigil sends with */

/* Message types (5.4, 7.1). */
enum {
    RTMP_MSG_CHUNK_SIZE = 1,
    RTMP_MSG_ABORT      = 2,
    RTMP_MSG_ACK        = 3,
    RTMP_MSG_USER       = 4,
    RTMP_MSG_WIN_ACK    = 5,
    RTMP_MSG_PEER_BW    = 6,
    RTMP_MSG_AUDIO      = 8,
    RTMP_MSG_VIDEO      = 9,
    RTMP_MSG_DATA_AMF3  = 15,
    RTMP_MSG_CMD_AMF3   = 17,
    RTMP_MSG_DATA       = 18,
    RTMP_MSG_CMD        = 20,
    RTMP_MSG_AGGREGATE  = 22,
};

/* ---- addresses ------------------------------------------------------------ */

typedef struct {
    int  tls;                           /* rtmps:// */
    char host[128];
    int  port;
    char app[256];                      /* what connect's "app" says */
    char tc_url[512];                   /* scheme://host[:port]/app */
    char stream[512];                   /* the stream's name (with its query) */
} rtmp_url_t;

/* A server's address and a stream on it, as players and services give
 * them: `url` "rtmp[s]://host[:port]/app..." and the stream's name
 * (the "stream key") apart. Without a key, the URL's last path element
 * is the stream (rtmp://host/live/cam1: app "live", stream "cam1").
 * With one, the whole path is the app (YouTube's "live2", Twitch's
 * "app", a service's "live/<id>?token"). 0, or -1 with `err`. */
int rtmp_url_parse(const char *url, const char *key, rtmp_url_t *out, char *err, size_t cap);

/* ---- the handshake (5.2) --------------------------------------------------- */

/* C0 and C1 into out (1 + 1536 bytes): version 3, time 0, zeros, then
 * `rnd` (1528 bytes, any). */
void rtmp_hs_c0c1(uint8_t out[1 + RTMP_HS_SIZE], const uint8_t rnd[RTMP_HS_SIZE - 8]);
/* Whether S0 is a version vigil speaks (3). */
int  rtmp_hs_s0_ok(uint8_t s0);

/* ---- AMF0 -------------------------------------------------------------- */

typedef struct {
    uint8_t *p;
    size_t   len, cap;
    int      err;                       /* ran out of room */
} amf_w_t;

void amf_num(amf_w_t *w, double v);
void amf_bool(amf_w_t *w, int v);
void amf_str(amf_w_t *w, const char *s);
void amf_null(amf_w_t *w);
void amf_obj_begin(amf_w_t *w);
void amf_key(amf_w_t *w, const char *k);  /* then a value */
void amf_obj_end(amf_w_t *w);
/* A strict array of `n` values (they follow). */
void amf_array_begin(amf_w_t *w, uint32_t n);
/* An ECMA array's start (onMetaData's): `n` its keys, ended as an object. */
void amf_ecma_begin(amf_w_t *w, uint32_t n);

/* A command message (20) read: its name, transaction id, and from its
 * values the strings and numbers the client needs. */
typedef struct {
    char   name[32];                    /* "_result", "_error", "onStatus", ... */
    double txn;
    double num;                         /* the first number after the command object (createStream's id) */
    int    has_num;
    char   code[64];                    /* an info object's "code": "NetStream.Publish.Start" */
    char   desc[128];                   /* ... and its "description" */
} amf_cmd_t;

/* 0, or -1 when it is not AMF0 the parser follows. Values it does not
 * keep are skipped (nested objects, arrays, dates). */
int amf_cmd_parse(const uint8_t *p, size_t len, amf_cmd_t *out);

/* ---- chunks ------------------------------------------------------------ */

/* One message as chunks of `chunk` bytes on chunk stream `csid` (2..63):
 * a type 0 header, then type 3 ones; the extended timestamp where it
 * needs one. Returns the bytes written, or 0 when `cap` is short. */
size_t rtmp_chunk_pack(uint8_t *out, size_t cap, unsigned csid, uint32_t ts, uint8_t type, uint32_t msid,
                       const uint8_t *payload, size_t len, size_t chunk);
/* The most bytes rtmp_chunk_pack writes for `len` payload bytes. */
size_t rtmp_chunk_room(size_t len, size_t chunk);

#define RTMP_RX_CSIDS 8                 /* chunk streams followed at once */
#define RTMP_MSG_MAX  (8u << 20)        /* a message larger is refused (a 4K keyframe is ~1 MB) */

typedef struct {
    uint8_t  type;
    uint32_t msid, ts;                  /* ts: absolute, ms */
    const uint8_t *data;
    size_t   len;
} rtmp_msg_t;

typedef struct {
    uint32_t csid;
    uint32_t ts, delta, len, msid;
    uint8_t  type, ext;                 /* ext: its timestamps came extended */
    uint8_t *buf;
    size_t   have, cap;
    int      used;
} rtmp_cs_t;

typedef struct {
    size_t     chunk;                   /* the peer's chunk size (128 until it says) */
    rtmp_cs_t  cs[RTMP_RX_CSIDS];
    char       err[96];
} rtmp_rx_t;

void rtmp_rx_init(rtmp_rx_t *r);
void rtmp_rx_free(rtmp_rx_t *r);
/* The chunks at `p`: how many bytes it took (0: not a whole chunk yet),
 * -1 broken (r->err). A whole message is put in *m (pointers into r,
 * good until the next call) and *done set; Set Chunk Size and Abort are
 * acted on here and handed out too. */
long rtmp_rx_feed(rtmp_rx_t *r, const uint8_t *p, size_t len, rtmp_msg_t *m, int *done);

/* ---- FLV tag bodies ------------------------------------------------------ */

/* The parameter sets of a stream: H.264 SPS, PPS; H.265 VPS, SPS, PPS. */
typedef struct {
    vg_codec_t     codec;
    int            n;
    const uint8_t *ps[3];
    size_t         len[3];
} rtmp_ps_t;

/* The parameter sets an Annex-B access unit carries (au_norm puts them
 * before each keyframe): 0 with ps (pointing into `au`) when all of the
 * codec's are there, -1 else. */
int rtmp_ps_from_au(vg_codec_t codec, const uint8_t *au, size_t len, rtmp_ps_t *ps);
/* Same parameter sets. */
int rtmp_ps_same(const rtmp_ps_t *a, const rtmp_ps_t *b);

/* A video sequence header (the decoder configuration record): H.264 as
 * FLV's AVC (codec 7), H.265 as Enhanced RTMP's 'hvc1'. The body's bytes
 * into `out` (cap), its length, or -1. */
long flv_video_seq(uint8_t *out, size_t cap, const rtmp_ps_t *ps);
/* The tag header of one access unit (the NAL units follow, each after
 * its 4-byte length): H.264 5 bytes, H.265 5 (CodedFramesX, no
 * composition time). Its length. */
size_t flv_video_head(uint8_t out[8], vg_codec_t codec, int key);
/* An access unit's NAL units as FLV wants them, each after its length,
 * without the ones a sequence header carries (parameter sets), AUDs or
 * filler: its length (0: nothing left to send), at most `cap`
 * (-1 short). */
long flv_video_nals(uint8_t *out, size_t cap, vg_codec_t codec, const uint8_t *annexb, size_t len);

/* An AAC sequence header (AudioSpecificConfig) and an AAC frame's tag
 * header: 2 bytes each, the bytes following. */
void flv_aac_head(uint8_t out[2], int seq);

/* A video tag body read: the codec, a sequence header (its parameter
 * sets, up to 3, pointing into `p`) or an access unit (its NAL units, a
 * length each, `nal_len` the size of the lengths). */
typedef struct {
    vg_codec_t codec;                   /* NONE: a codec vigil does not take */
    int        seq;                     /* a sequence header */
    int        key;
    int        eos;                     /* end of sequence: nothing */
    int32_t    cts;                     /* composition time offset, ms */
    const uint8_t *data;                /* seq: the record; else the NAL units */
    size_t     len;
} flv_video_t;
int flv_video_parse(const uint8_t *p, size_t len, flv_video_t *out);

/* A decoder configuration record (avcC / hvcC) into its parameter sets
 * (pointing into `rec`) and the NAL units' length size. 0, or -1. */
int flv_record_ps(vg_codec_t codec, const uint8_t *rec, size_t len, rtmp_ps_t *ps, int *nal_len);

/* An audio tag body read: AAC (seq: its AudioSpecificConfig), G.711 A-law
 * or µ-law (8 kHz mono, as FLV allows only); NONE otherwise. */
typedef struct {
    vg_acodec_t codec;
    int         seq;
    unsigned    rate, channels;         /* G.711's, from the header */
    const uint8_t *data;
    size_t      len;
} flv_audio_t;
int flv_audio_parse(const uint8_t *p, size_t len, flv_audio_t *out);

/* NAL units each after a `nal_len`-byte length, as Annex-B (start codes)
 * into `out`, the parameter sets `ps` (n may be 0) first. Its length, or
 * -1 (malformed, or `cap` short). */
long flv_nals_annexb(uint8_t *out, size_t cap, const uint8_t *p, size_t len, int nal_len, const rtmp_ps_t *ps);

#endif /* RTMP_PROTO_H */
