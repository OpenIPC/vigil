/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hls.h — HTTP Live Streaming's formats (RFC 8216), as a client reads
 * them: the playlists, the addresses in them, and the MPEG transport
 * stream its segments are. Pure: no I/O (source_hls.c has it).
 *
 * Taken: H.264 and H.265 with AAC (ADTS) in transport stream segments,
 * whole or a byte range, clear or AES-128. Not taken: fragmented MP4
 * segments (#EXT-X-MAP), SAMPLE-AES and DRM, sound in a playlist of its
 * own (the video plays without it), MPEG-2 video.
 */
#ifndef HLS_H
#define HLS_H

#include <stddef.h>
#include <stdint.h>

#include "vg_types.h"

#define HLS_URL_MAX 2048

/* ---- addresses ---- */

typedef struct {
    int  tls, port;
    char host[128];
    const char *path;           /* in the string parsed: path and query; "" for none */
} hls_url_t;

/* An http:// or https:// address. 0, or -1 (another scheme, a login in it,
 * a space or a control character: it goes on a request line). */
int hls_url_parse(const char *url, hls_url_t *u);
/* `ref` of `n` bytes, as written in the playlist at `base`: absolute in
 * `out`. 0, or -1 (too long, not an address). */
int hls_url_join(const char *base, const char *ref, size_t n, char *out, size_t cap);

/* ---- playlists ---- */

typedef enum {
    HLS_NOT = 0,                /* no playlist at all */
    HLS_MASTER,                 /* sizes to choose from */
    HLS_MEDIA,                  /* segments */
    HLS_LIST,                   /* an .m3u of channels, no HLS */
} hls_kind_t;

hls_kind_t hls_kind(const char *text);

typedef struct {
    const char *uri;            /* in the text */
    size_t      uri_len;
    unsigned    w, h, kbps;     /* 0: not said */
    int         sizes;          /* how many different sizes the playlist offers */
} hls_variant_t;

/* The variant to play: the largest picture of at most max_w x max_h, the
 * most bits among equals; `small`: the largest of at most 640x480, else
 * the smallest there is. One whose CODECS name neither H.264 nor H.265 is
 * passed over. 0, or -1: none. */
int hls_pick(const char *text, int small, unsigned max_w, unsigned max_h, hls_variant_t *out);

typedef struct {
    uint64_t first, next;       /* the sequence numbers listed: first .. next - 1 */
    unsigned target_ms;         /* EXT-X-TARGETDURATION */
    int      ended;             /* EXT-X-ENDLIST: nothing will be added */
    int      fmp4;              /* EXT-X-MAP */
} hls_media_t;

void hls_media_info(const char *text, hls_media_t *out);

typedef enum { HLS_KEY_NONE = 0, HLS_KEY_AES128, HLS_KEY_OTHER } hls_key_t;

typedef struct {
    uint64_t    seq;
    const char *uri;
    size_t      uri_len;
    unsigned    ms;
    int         discont;        /* EXT-X-DISCONTINUITY before it */
    uint64_t    off, len;       /* EXT-X-BYTERANGE; len 0: the whole resource */
    hls_key_t   key;
    const char *key_uri;
    size_t      key_uri_len;
    uint8_t     iv[16];         /* the one given, else the sequence number */
} hls_seg_t;

/* The first segment numbered `seq` or later: 0, or -1 when none is. */
int hls_media_find(const char *text, uint64_t seq, hls_seg_t *out);

/* ---- transport stream ---- */

/* An access unit. Video: Annex-B; audio: one AAC frame without its ADTS
 * header, `asc` its AudioSpecificConfig. pts, dts: 90 kHz, 33 bits. */
typedef struct {
    int            audio;
    vg_codec_t     codec;       /* video */
    const uint8_t *data;
    size_t         len;
    uint64_t       pts, dts;
    const uint8_t *asc;         /* audio, two bytes */
} hls_unit_t;

typedef struct hls_ts hls_ts_t;
typedef void (*hls_unit_fn)(void *user, const hls_unit_t *u);

hls_ts_t *hls_ts_new(hls_unit_fn fn, void *user);
void      hls_ts_free(hls_ts_t *t);
void      hls_ts_feed(hls_ts_t *t, const uint8_t *p, size_t n);
/* The segment ended: its last access unit goes out. `drop`: it broke off
 * instead, what is half there goes. */
void      hls_ts_end(hls_ts_t *t, int drop);
/* What the streams are: the video's codec (VG_CODEC_NONE: none seen that
 * is taken) and, when there is one it does not take, its name. */
vg_codec_t  hls_ts_codec(const hls_ts_t *t);
const char *hls_ts_untaken(const hls_ts_t *t);
int         hls_ts_synced(const hls_ts_t *t);       /* it is a transport stream */

#endif /* HLS_H */
