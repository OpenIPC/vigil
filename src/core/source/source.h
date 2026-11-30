/* SPDX-License-Identifier: GPL-3.0-or-later */
/* source.h — where a channel's video comes from.
 *
 * A source is a protocol driver picked by the URL scheme:
 *
 *   rtsp://[user:pass@]host[:554]/path         RTSP, RTP over TCP (source_rtsp.c)
 *   netip://[user:pass@]host[:34567]/[?ch=N&stream=main|extra]
 *                                              Xiongmai NETIP / DVRIP (source_netip.c)
 *   dahua://[user:pass@]host[:37777]/[?ch=N&stream=main|sub]
 *                                              Dahua's private protocol (source_dahua.c)
 *   capture:N                                  local video input N (source_capture.c,
 *                                              through hal_capture.h)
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
    const char *scheme;
    /* Parse s->url and set up s->priv. Returns 0, or -1 (bad URL). */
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
     * records it but does not decode it. */
    int  self_displayed;
    /* Optional: the camera's sub-stream for a main-stream URL. Returns 0
     * with `out` set, or -1 (none, or the URL is the sub-stream already). */
    int  (*sub_url)(const char *url, char *out, size_t cap);
    /* Optional: connect, ask the camera what it calls this channel, hang
     * up (s->title set, "" when it does not say). Returns 0, or -1 with
     * s->err set. */
    int  (*title)(source_t *s);
} source_ops_t;

#define SOURCE_PS_MAX  3

struct source {
    const source_ops_t *ops;
    char        url[512];
    char        host[128];          /* for status lines */
    char        err[160];           /* last error */
    src_fail_t  fail;               /* ... and what kind it is */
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
     * recorder's (cameras[].time_sync), where the protocol can (Dahua):
     * at each connection and twice a day while connected. */
    volatile int time_sync;
    void       *priv;
};

/* NULL if the scheme is unknown or the URL is malformed. */
source_t *source_create(const char *url, int index);
void      source_destroy(source_t *s);

/* The sub-stream of a camera given by its main-stream URL, where the
 * protocol has a fixed way to name it (NETIP: stream=extra); RTSP paths
 * are the vendor's own, so none there. 0 with `out` set, or -1. */
int source_sub_url(const char *url, char *out, size_t cap);

/* The camera's own name for the channel of `url` (ops->title): 0 with
 * `out` set (maybe ""), or -1 (the protocol has none, or the camera could
 * not be asked). `stop` (may be NULL) abandons the attempt. */
int source_title(const char *url, char *out, size_t cap, const volatile int *stop);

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

/* "rtsp, netip, dahua, capture" — for usage text. */
const char *source_schemes(void);

/* Small URL helpers shared by the drivers. */
int url_split(const char *url, const char *scheme, char *user, size_t ul,
              char *pass, size_t pl, char *host, size_t hl, int *port,
              const char **path);
int url_query(const char *path, const char *key, char *out, size_t cap);

#endif /* SOURCE_H */
