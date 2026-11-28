/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rtp_audio.h — a camera's audio track over RTP: what its SDP says, and
 * its packets into frames.
 *
 *   PCMA / PCMU (RFC 3551; payload types 8 and 0 without an rtpmap)
 *                   the payload is the samples
 *   MPEG4-GENERIC   AAC, RFC 3640 mode AAC-hbr (or AAC-lbr): AU headers,
 *                   several access units a packet or one over several
 *   opus            RFC 7587: one packet a payload, clock 48 kHz
 *
 * Anything else (G.726, L16, MP4A-LATM, ...) is named for the log and not
 * taken: the channel goes on with its video.
 */
#ifndef RTP_AUDIO_H
#define RTP_AUDIO_H

#include <stddef.h>
#include <stdint.h>

#include "vg_types.h"

typedef struct {
    vg_audio_info_t info;
    int      pt;                            /* RTP payload type */
    unsigned sizelength, indexlength, indexdeltalength;  /* AAC's AU headers, bits */
} rtp_audio_fmt_t;

/* The format of audio payload type `pt` from its a=rtpmap value after the
 * type ("PCMA/8000", "MPEG4-GENERIC/16000/1", "opus/48000/2"; NULL when the
 * SDP has none: the static types) and a=fmtp value after the type (NULL:
 * none). 1 with `f` set when vigil takes it; 0 with its encoding's name in
 * `other` ("G726-32/8000") when it does not. */
int rtp_audio_fmt(rtp_audio_fmt_t *f, int pt, const char *rtpmap, const char *fmtp, char *other, size_t ocap);

/* One frame: G.711 samples, an AAC access unit, an Opus packet, with its
 * RTP timestamp. */
typedef void (*audio_depay_cb)(void *user, const uint8_t *frame, size_t len, uint32_t rtp_ts, unsigned samples,
                               int discont);

typedef struct {
    rtp_audio_fmt_t f;
    uint8_t  *buf;                          /* an AAC access unit over several packets */
    size_t    len, cap, want;
    uint32_t  frag_ts;
    int       frag;
    uint16_t  seq;
    int       have_seq;
    int       discont;
    uint64_t  lost, bad;                    /* packets lost, malformed */
} audio_depay_t;

int  audio_depay_init(audio_depay_t *d, const rtp_audio_fmt_t *f);
void audio_depay_free(audio_depay_t *d);

/* One RTP packet (header included). 0, or -1 if it is malformed (or not
 * this track's payload type). */
int audio_depay_push(audio_depay_t *d, const uint8_t *pkt, size_t len, audio_depay_cb cb, void *user);

#endif /* RTP_AUDIO_H */
