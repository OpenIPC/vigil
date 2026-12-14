/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rtsp_client.h — minimal RTSP client for IP cameras.
 *
 * RTP over the RTSP TCP connection (interleaved, RFC 2326 §10.12), so no
 * UDP ports, no loss on I-frame bursts and no NAT trouble. Basic and Digest
 * (RFC 2617, no qop) authentication. The first video stream of the SDP is
 * set up, H.264 or H.265, and when asked for (want_audio) its first audio
 * stream vigil takes (rtp_audio.h) on interleaved channels 2-3; a camera
 * that refuses that SETUP plays its video alone. When asked for
 * (want_meta), its ONVIF analytics metadata track too (plate_onvif.h) on
 * channels 4-5, on the same terms.
 */
#ifndef RTSP_CLIENT_H
#define RTSP_CLIENT_H

#include <stddef.h>
#include <stdint.h>

#include "cam_addr.h"
#include "rtp_audio.h"
#include "vg_types.h"

#define RTSP_SPROP_MAX    3
#define RTSP_SPROP_BYTES  256

typedef struct {
    /* Where, and the login (only ever in the Authorization header). */
    char host[128];
    int  port;
    char user[CAM_USER_MAX], pass[CAM_PASS_MAX];
    char url[512];                  /* request URL: rtsp://host:port/path, no credentials */

    /* Connection state. */
    int  fd;
    int  cseq;
    char session[128];
    int  session_timeout;           /* seconds, from the Session header */
    int  auth;                      /* 0 none, 1 Basic, 2 Digest */
    char realm[128], nonce[128], opaque[128];
    int  qop_auth;                  /* Digest challenge asked for qop=auth */
    unsigned nc;                    /* Digest nonce count */
    int  rtp_channel;               /* interleaved channel of RTP (SETUP reply) */
    const volatile int *stop;       /* optional: abandon waits when *stop is set */

    /* From the SDP. */
    vg_codec_t codec;
    int     pt;                     /* RTP payload type of the video stream */
    char    control[800];           /* absolute URL to SETUP */
    uint8_t sprop[RTSP_SPROP_MAX][RTSP_SPROP_BYTES];
    size_t  sprop_len[RTSP_SPROP_MAX];
    int     sprop_n;
    /* The keyframe requests its RTCP feedback takes for the video track
     * (a=rtcp-fb: key_req.h's KEY_FB_PLI, KEY_FB_FIR); 0 none. */
    unsigned fb;

    /* The audio track: asked for (set before rtsp_open); what the SDP has
     * (audio_found: one vigil takes, in afmt; else audio_other names the
     * first it does not, "" for none); set up on interleaved channel
     * audio_channel (-1: not), or why not in audio_err. */
    int     want_audio;
    int     audio_found;
    rtp_audio_fmt_t afmt;
    char    acontrol[800];
    char    audio_other[48];
    char    audio_err[64];
    int     audio_channel;

    /* The ONVIF metadata track (m=application, vnd.onvif.metadata): asked
     * for (set before rtsp_open); whether the SDP has one (meta_found,
     * meta_control); set up on interleaved channel meta_channel (-1: not),
     * or why not in meta_err. */
    int     want_meta;
    int     meta_found;
    char    mcontrol[800];
    char    meta_err[64];
    int     meta_channel;

    /* Receive buffer. */
    uint8_t *buf;
    size_t   buf_off, buf_len, buf_cap;   /* unread data is [buf_off, buf_len) */
    size_t   handed_out;            /* bytes of the packet rtsp_read returned */
    char     err[160];              /* last error, for the UI/log */
    int      fail;                  /* its kind: src_fail_t (source.h) */
} rtsp_t;

/* Set `r` up for rtsp://host:port/path (port 0: 554; path "": "/"),
 * logging in as `user` with `pass` (NULL or "": none; any characters).
 * Returns 0 or -1 (a field too long, no host). */
int rtsp_init(rtsp_t *r, const char *host, int port, const char *user, const char *pass, const char *path);

/* Connect (timeout `connect_ms`), DESCRIBE, SETUP, PLAY. Returns 0 on
 * success; on failure -1 with r->err set and the connection closed. */
int rtsp_open(rtsp_t *r, int connect_ms);

/* Wait up to about one second for the next interleaved packet. Returns 1
 * with the packet, its length and its interleaved channel set (the packet
 * stays valid until the next call), 0 on timeout, -1 on error or
 * disconnect. RTSP replies in between are consumed. */
int rtsp_read(rtsp_t *r, const uint8_t **pkt, size_t *len, int *channel);

/* Send an OPTIONS keepalive (reply is consumed by rtsp_read). */
int rtsp_keepalive(rtsp_t *r);

/* TEARDOWN (best effort) and close. */
void rtsp_close(rtsp_t *r);

void rtsp_free(rtsp_t *r);

/* `in` as the inside of an HTTP quoted-string ('"' and '\\' escaped), cut
 * to fit `cap`. */
void rtsp_quote(const char *in, char *out, size_t cap);

/* RFC 2617 Digest response (MD5). qop NULL/"" = legacy form without
 * nc/cnonce. Exposed for tests. */
void rtsp_digest_response(const char *user, const char *realm, const char *pass,
                          const char *method, const char *uri, const char *nonce,
                          const char *nc, const char *cnonce, const char *qop,
                          char out[33]);

/* The SDP of a DESCRIBE reply, against base URL `base`: the video track
 * (r->codec, pt, control, sprop), the audio track (audio_found, afmt,
 * acontrol, audio_other) and the metadata track (meta_found, mcontrol). 0, or -1 with r->err set when there is no
 * H.264/H.265 video. Exposed for tests. */
int rtsp_parse_sdp(rtsp_t *r, const char *sdp, const char *base);

/* ---- the ONVIF audio back channel (talking to the camera) ------------------
 *
 * ONVIF Streaming Specification 5.3: a DESCRIBE with "Require:
 * www.onvif.org/ver20/backchannel" is answered with an SDP that has the
 * back channel as an audio track marked a=sendonly (the client sends), or
 * 551 Option not supported. The track is set up and played like any
 * other, with the Require header on each request, and the client sends
 * RTP on its interleaved channel. vigil sends G.711 at 8 kHz, so it takes
 * the first PCMU or PCMA format of that track. */

#define RTSP_BACKCHANNEL "www.onvif.org/ver20/backchannel"

typedef struct {
    vg_acodec_t codec;              /* PCMA or PCMU */
    int         pt;
    unsigned    rate;               /* its RTP clock: 8000 */
    char        control[800];       /* absolute URL to SETUP */
    char        other[48];          /* no G.711 at 8 kHz: the first format it has */
} rtsp_backchannel_t;

/* The back channel of an SDP (against `base`): 0 with `bc`; 1 when it
 * has one but not in G.711 at 8 kHz (bc->other says what); -1 none.
 * Exposed for tests. */
int rtsp_parse_backchannel(const char *sdp, const char *base, rtsp_backchannel_t *bc);

/* Connect, DESCRIBE asking for the back channel, and (`setup`) SETUP it
 * on interleaved channels 0-1 and PLAY. 0 with `bc` (and, set up, its
 * channel in r->rtp_channel); 1 when the camera has none (r->err why);
 * -1 with r->err, the connection closed. Without `setup` the connection
 * is closed after the DESCRIBE either way. */
int rtsp_open_backchannel(rtsp_t *r, int connect_ms, int setup, rtsp_backchannel_t *bc);

/* One interleaved packet on `channel`. 0, or -1 with r->err. */
int rtsp_send_interleaved(rtsp_t *r, int channel, const uint8_t *pkt, size_t len);

/* Whether anything has come from the camera (an RTCP report, a reply):
 * read and drop it without waiting. 0, or -1 when the connection has
 * gone. */
int rtsp_drain(rtsp_t *r);

/* RTP channel from a Transport header's "interleaved=a-b" (a), or 0. */
int rtsp_transport_channel(const char *transport);

#endif /* RTSP_CLIENT_H */
