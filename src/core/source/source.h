/* SPDX-License-Identifier: GPL-3.0-or-later */
/* source.h — where a channel's video comes from.
 *
 * A source is a protocol driver picked by the camera's protocol
 * (cam_addr.h: host, port, user, password and the protocol's own fields):
 *
 *   rtsp      RTSP, RTP over TCP, `path` (source_rtsp.c)
 *   netip     Xiongmai NETIP / DVRIP, `channel` and `stream` (source_netip.c)
 *   dahua     Dahua's private protocol, `channel` and `stream` (source_dahua.c)
 *   hikvision its RTSP by `channel` and `stream`, ISAPI (source_hik.c)
 *   rtmp      a stream played from an RTMP server, `path` /app/stream;
 *   rtmps     the same in TLS (source_rtmp.c)
 *   hls       HTTP Live Streaming, `path` the playlist (.m3u8);
 *   hlss      the same over https:// (source_hls.c)
 *   capture   local video input `channel` (source_capture.c, through
 *             hal_capture.h)
 *
 * The user and the password reach the camera only inside the protocol's
 * login, escaped as it needs: any character works.
 *
 * Every driver hands out the same thing: Annex-B access units (vg_au_t),
 * which the channel runs through au_norm before decoding and recording,
 * and, where the protocol carries the camera's sound and the channel asks
 * for it (`audio`), audio frames (vg_audio_t) stamped on the video's clock.
 * Adding a protocol = one source_<name>.c with a source_ops_t, listed in
 * source.c.
 */
#ifndef SOURCE_H
#define SOURCE_H

#include "au_norm.h"
#include "cam_addr.h"
#include "key_req.h"
#include "vg_types.h"

typedef struct source source_t;

/* One audio frame, on the session thread; must not block. */
typedef void (*audio_emit_fn)(void *user, const vg_audio_t *a);

/* Why a source failed, as far as the protocol tells: what the tile says. */
typedef enum {
    SRC_FAIL_OTHER = 0,
    SRC_FAIL_UNREACHABLE,           /* refused, timed out, no route, no such host, lost */
    SRC_FAIL_AUTH,                  /* the camera refused the user or the password */
    SRC_FAIL_CODEC,                 /* video, but not H.264 or H.265 */
} src_fail_t;

typedef struct {
    const char *scheme;             /* the protocol, cam_addr_t.protocol */
    /* Check s->addr and set up s->priv. Returns 0, or -1 (an address the
     * protocol cannot use). */
    int  (*create)(source_t *s);
    /* Connect and start the stream. Returns 0, or -1 with s->err set.
     * s->codec may stay VG_CODEC_NONE until the first frame says. */
    int  (*open)(source_t *s);
    /* Wait up to about a second; emit any complete access units. Returns
     * 1 if data arrived, 0 if not, -1 on error / disconnect (s->err). */
    int  (*poll)(source_t *s, au_emit_fn emit, void *user);
    void (*close)(source_t *s);
    void (*destroy)(source_t *s);
    /* The platform shows this source itself (local capture): the channel
     * records it but does not decode it, and gives the platform its tile
     * (hal_display_set_tile) as for a decoded camera. */
    int  self_displayed;
    /* Optional: connect, ask the camera what it calls this channel, hang
     * up (s->title set, "" when it does not say). Returns 0, or -1 with
     * s->err set. */
    int  (*title)(source_t *s);
    /* Optional: ask the camera for a keyframe of this stream now
     * (key_req.h), between two polls on the session's thread, when
     * key_req_due says so. Never blocks long (a call over HTTP goes to a
     * thread of its own, an answer is read by the poll). 0 asked (the
     * keyframe is the answer), 1 not sent this time (a request still out,
     * nothing to name yet, the send failed: neither counted nor
     * forgotten), -1 the camera cannot (not asked again on this
     * connection; the driver says why once). A driver that learns later that the camera cannot (its
     * refusal) calls key_req_refused on s->key itself. Without it a
     * stream is never asked. */
    int  (*keyframe)(source_t *s);
} source_ops_t;

#define SOURCE_PS_MAX  3

struct source {
    const source_ops_t *ops;
    cam_addr_t  addr;               /* the camera, this stream's (cam_addr_sub for the sub) */
    char        host[128];          /* for status lines */
    char        err[160];           /* last error */
    src_fail_t  fail;               /* ... and what kind it is */
    int         absent;             /* ... open: there is no such stream (a sub-stream the
                                     * address turned out not to have): the other is shown */
    vg_codec_t  codec;
    /* Out-of-band parameter sets (e.g. from the SDP), valid after open. */
    const uint8_t *ps[SOURCE_PS_MAX];
    size_t      ps_len[SOURCE_PS_MAX];
    int         ps_n;
    /* The camera's own name for the channel, where the protocol has one
     * (NETIP ChannelTitle): set by open (or title) when the camera says;
     * "" until then. */
    char        title[32];
    int         index;              /* channel index (capture sources use it) */
    int         sub;                /* the camera's sub-stream (set by the channel before open) */
    /* Its keyframe requests (key_req.h): `key.want` set by any thread,
     * the rest the session thread's; key_how what the driver asks with
     * ("NETIP OPForceIframe", "RTCP PLI", ...), for the log, set by
     * open. */
    key_req_t   key;
    const char *key_how;
    /* Set by the channel: drivers abandon connects and waits when *stop is
     * set, so a stop never waits for a slow camera. */
    const volatile int *stop;
    /* Set by the channel, at any time: this source is where channel
     * `index`'s camera events come from (its main session, events auto or
     * netip). A driver whose protocol carries them (NETIP alarms) asks for
     * them and reports them to cam_events.h as they come, and clears what
     * it reported when the connection ends or this is unset. */
    volatile int events;
    /* Set by the channel, at any time: the AI detections' pictures this
     * source asks its camera for (ai_push.h's AI_SUB_* bits; the main
     * session of a NETIP camera), handed to ai_img.h as they come. */
    volatile unsigned ai;
    /* Set by the channel before open: hand the camera's sound to `audio`
     * (when the protocol has it and the codec is one vigil takes: G.711,
     * AAC, Opus). Audio never costs the video: a track that cannot be set
     * up or turns out broken is dropped, logged once, and the video goes
     * on. `audio_info` is the track of this connection once known
     * (codec VG_AUDIO_NONE: none). */
    audio_emit_fn audio;
    void       *audio_user;
    /* Set by the channel before open: take the camera's ONVIF analytics
     * metadata (RTSP: its metadata track, when the SDP has one) and report
     * the licence plates in it to plate.h as channel `index`'s. Like the
     * sound, it never costs the video. */
    int         metadata;
    vg_audio_info_t audio_info;
    /* Set by the channel, at any time: set the camera's clock to the
     * recorder's (cameras[].time_sync), over the connection a NETIP, Dahua
     * or Hikvision camera has (clock_sync.h says when; the others' over
     * ONVIF, onvif_time.h). */
    volatile int time_sync;
    /* Set by a local input's poll (capture): the platform says no camera's
     * signal is on the input (its decoder chip's video loss), though its
     * encoder still sends pictures; `signal` is what it detected there
     * ("AHD 720P25"), "" not known; signal_known, the platform can tell
     * (the rest says nothing when it cannot). 0 and "" for every other
     * source. */
    int         no_signal, signal_known;
    char        signal[24];
    void       *priv;
};

/* Between two polls, on the thread that polls: a keyframe asked of the
 * camera when one is wanted and due (key_req_due's answer, 1 when asked;
 * a driver without the call, or that says the camera cannot, is not
 * asked again on this connection). */
int source_keyframe_tick(source_t *s, int64_t now_ms);

/* NULL if the protocol is unknown or the address is not one it can use. */
source_t *source_create(const cam_addr_t *a, int index);
void      source_destroy(source_t *s);

/* The camera's own name for the channel of `a` (ops->title): 0 with
 * `out` set (maybe ""), or -1 (the protocol has none, or the camera could
 * not be asked). `stop` (may be NULL) abandons the attempt. */
int source_title(const cam_addr_t *a, char *out, size_t cap, const volatile int *stop);

/* NETIP: channel `ch`'s name from a ChannelTitle reply (a list of names,
 * or of objects with a "Name"). 0 with `out` set, or -1. */
int netip_title_parse(const char *reply, int ch, char *out, size_t cap);

/* The body of one NETIP media message (msgid 1412) into the frames it
 * completes, as the source reads them; `s` made by the netip ops' create.
 * For tests: what vigild's NETIP server sends must play here. */
void netip_media_feed(source_t *s, const uint8_t *body, size_t len, au_emit_fn emit, void *user);

/* A camera's name for a channel as vigil keeps it: printable text that
 * fits `cap`, control characters dropped, bytes that are not UTF-8
 * (GB2312 from old firmwares) as '?', cut on a character. */
void source_clean_name(const char *in, char *out, size_t cap);

/* "rtsp, netip, dahua, hikvision, rtmp, rtmps, hls, hlss, capture" — for usage text. */
const char *source_schemes(void);

#endif /* SOURCE_H */
