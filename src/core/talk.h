/* SPDX-License-Identifier: GPL-3.0-or-later */
/* talk.h — talking to a camera's speaker (two-way audio): someone's voice
 * (a browser's microphone, the recorder's own audio input) as 16-bit PCM,
 * sent to the camera over its own protocol (a backend):
 *
 *   netip   XM's talk (OPTalk Claim and Start, 1434 and 1430, then 1432
 *           messages carrying 0x1FA audio frames; talk_netip.c)
 *   onvif   the RTSP audio back channel (ONVIF Streaming spec: a DESCRIBE
 *           with "Require: www.onvif.org/ver20/backchannel", the SDP's
 *           sendonly audio track set up, RTP sent on its interleaved
 *           channel; talk_rtsp.c)
 *
 * chosen like PTZ's: `talk: auto` takes NETIP for a netip camera and
 * the back channel for an rtsp one; netip / onvif force one (an RTSP
 * camera's NETIP on port 34567 of its host); off, none.
 *
 * What goes to the camera is G.711 at 8 kHz, A-law or µ-law as the camera
 * says it takes (the back channel's SDP, XM's TalkAudioFormat); the voice
 * comes at any rate from 8 to 48 kHz and is resampled.
 *
 * One talker per channel at a time: talk_open takes the channel and says
 * who has it when it is taken. A session ends when its owner closes it
 * (what was queued is sent first), when no sound has come from the owner
 * for TALK_IDLE_MS (a browser that went away without closing), when the
 * camera fails or hangs up, and when the channel's camera changes. The
 * camera's own sound (listening) goes on meanwhile: talking opens a
 * connection of its own, beside the channel's stream.
 *
 * Every call returns at once: the connection, its stop and the sound's
 * pacing (a frame every frame's time, however the voice arrives) are a
 * worker thread's per session.
 */
#ifndef TALK_H
#define TALK_H

#include <stddef.h>
#include <stdint.h>

#include "channel.h"
#include "vg_types.h"

#define TALK_CH_MAX      CHANNEL_MAX
#define TALK_RATE        8000       /* G.711 to the cameras */
#define TALK_IDLE_MS     5000       /* no sound from the owner this long ends the session */
#define TALK_QUEUE_MS    600        /* the most queued for the camera; older sound is dropped */
#define TALK_OWNER_LEN   112

typedef enum { TALK_BACKEND_NONE = 0, TALK_BACKEND_NETIP, TALK_BACKEND_ONVIF } talk_backend_t;
const char *talk_backend_name(talk_backend_t b);        /* "", "netip", "onvif" */

typedef enum {
    TALK_OFF = 0,                   /* no camera, disabled, talk: off, or a source without talk */
    TALK_UNKNOWN,                   /* not asked yet */
    TALK_PROBING,                   /* asking the camera */
    TALK_READY,                     /* the camera takes talk (in `codec`) */
    TALK_NONE,                      /* the camera has no talk: `error` says why */
    TALK_ERROR,                     /* it could not be reached or refused us: `error` */
} talk_state_t;
/* "off", "unknown", "probing", "ready", "none", "error". */
const char *talk_state_name(talk_state_t s);

/* One channel's camera as the configuration has it. */
typedef struct {
    cam_addr_t addr;                /* protocol "": no camera */
    char mode[8];                   /* "auto", "netip", "onvif", "off" */
    int  enabled;
} talk_camera_t;

typedef struct {
    talk_state_t   state;
    talk_backend_t backend;
    vg_acodec_t    codec;           /* what the camera takes, once known */
    char           error[96];
    int            busy;            /* someone is talking */
    char           owner[TALK_OWNER_LEN];   /* ... who */
    long long      since_ms;        /* ... for how long (ms) */
    int            talking;         /* ... and the camera is getting it */
} talk_info_t;

/* The cameras, channel by channel (n <= TALK_CH_MAX), from the main
 * thread when the configuration changes: a channel whose camera changed
 * ends its session and is asked again when next used. */
void talk_apply(const talk_camera_t *cams, int n);
/* End every session and wait for the workers (each gives up within its
 * network time limits, a few seconds at most). */
void talk_shutdown(void);

/* The channel's talk (0-based `ch`); with `probe`, asking starts the
 * camera's probe when it has not run (or failed more than 10 s ago).
 * 0, or -1 for a channel that does not exist. */
int talk_info(int ch, talk_info_t *out, int probe);

enum { TALK_OK = 0, TALK_EINVAL = -1, TALK_ENOTALK = -2, TALK_EBUSY = -3, TALK_EDOWN = -4 };
const char *talk_rc_text(int rc);

typedef struct talk_sess talk_sess_t;

/* Take channel `ch` for `owner` ("admin (web 10.0.0.5)"): TALK_OK with
 * *out, TALK_EBUSY with the one who has it in `who`, TALK_ENOTALK for a
 * camera without talk (`who`: why), TALK_EINVAL, TALK_EDOWN. Connecting
 * starts at once; sound written meanwhile is queued. */
int talk_open(int ch, const char *owner, talk_sess_t **out, char *who, size_t cap);
/* `n` mono samples at `rate` (8000..48000). 0, or -1 when the session
 * has ended (talk_status says why) or the rate is not one. */
int talk_write(talk_sess_t *s, const int16_t *pcm, size_t n, unsigned rate);

typedef enum { TALK_S_CONNECTING = 0, TALK_S_TALKING, TALK_S_ENDED } talk_sstate_t;
/* "connecting", "talking", "ended". */
const char *talk_sstate_name(talk_sstate_t s);
typedef struct {
    talk_sstate_t  state;
    talk_backend_t backend;
    vg_acodec_t    codec;           /* TALKING: what goes to the camera */
    char           error[96];       /* ENDED: why, "" when its owner closed it */
    unsigned long long sent;        /* samples sent to the camera */
    unsigned long long dropped;     /* samples dropped (the queue was full) */
} talk_status_t;
void talk_status(talk_sess_t *s, talk_status_t *out);
/* Release the channel: what is queued still goes, then the camera is told
 * to stop. `s` is gone after. */
void talk_close(talk_sess_t *s);

/* ---- for the backends and the tests ------------------------------------------------- */

/* A backend: a link to one camera. Every call blocks (on the session's
 * worker or a probe's thread), with its own time limits, and gives up
 * early once *quit is set. */
typedef struct talk_drv {
    const char *name;
    /* Parse only (no connection): NULL with `err` when the camera cannot
     * be reached this way. */
    void *(*create)(const cam_addr_t *cam, const volatile int *quit, char *err, size_t cap);
    void  (*destroy)(void *l);
    /* Ask whether the camera takes talk and in which codec, and hang up.
     * 0 with *codec; 1: it has none (`err` why); -1 with `err`. */
    int   (*probe)(void *l, vg_acodec_t *codec, char *err, size_t cap);
    /* Connect and start talking: 0 with *codec (PCMA or PCMU) and *frame,
     * the samples (at TALK_RATE) a message carries; 1: no talk; -1. */
    int   (*open)(void *l, vg_acodec_t *codec, unsigned *frame, char *err, size_t cap);
    /* One frame: `n` G.711 bytes. 0, or -1 with `err` (the session ends). */
    int   (*send)(void *l, const uint8_t *g711, size_t n, char *err, size_t cap);
    /* Between frames, at least every 100 ms: read what the camera sends,
     * keep the connection alive. 0, or -1 with `err` when it has gone. */
    int   (*poll)(void *l, char *err, size_t cap);
    /* Tell the camera to stop and hang up. */
    void  (*close)(void *l);
} talk_drv_t;

extern const talk_drv_t talk_drv_netip;
extern const talk_drv_t talk_drv_onvif;

/* Replace the backends (tests); NULL: the real one. */
void talk_set_drivers(const talk_drv_t *netip, const talk_drv_t *onvif);

/* The backend a camera gets: auto picks NETIP for netip and the back
 * channel for rtsp (capture and the rest, none). */
talk_backend_t talk_backend_for(const talk_camera_t *cam);

/* NETIP: an OPTalk request, `action` "Claim", "Start" or "Stop", for
 * `codec` (PCMA or PCMU); length, or -1 when it does not fit. */
int talk_netip_body(char *out, size_t cap, uint32_t session, const char *action, vg_acodec_t codec);
/* A 0x1FA audio frame of `n` G.711 bytes at 8 kHz: 8 bytes of header
 * written to `out`, the bytes after them. Its whole length. */
size_t talk_netip_frame(uint8_t *out, vg_acodec_t codec, const uint8_t *g711, size_t n);
/* What a TalkAudioFormat (or SystemFunction) answer says: 0 with *codec
 * (A-law first when both are offered), 1 when it lists talk formats but no
 * G.711, -1 when it says nothing. */
int talk_netip_formats(const char *json, vg_acodec_t *codec);
/* SystemFunction's PreviewFunction.Talk: 1 true, 0 false, -1 not said. */
int talk_netip_has_talk(const char *json);

/* RTP: a packet of `n` payload bytes (12 bytes of header first). Its
 * length. */
size_t talk_rtp_packet(uint8_t *out, int pt, int marker, uint16_t seq, uint32_t ts, uint32_t ssrc,
                       const uint8_t *payload, size_t n);

#endif /* TALK_H */
