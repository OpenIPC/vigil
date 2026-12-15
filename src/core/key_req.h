/* SPDX-License-Identifier: GPL-3.0-or-later */
/* key_req.h — asking a camera for a keyframe (an IDR picture) at once,
 * rather than waiting up to a GOP for its next one.
 *
 * A decoder, a server's client or the recorder can only start at a
 * keyframe, which cameras send every 1 to 10 s. Where the stream's GOP so
 * far is kept (gop_cache.h) nothing waits; where it is not (just
 * connected, a loss, a GOP too big to keep, a client of a stream nobody
 * kept), the channel asks the camera for a keyframe, in the camera's
 * protocol (source_ops_t.keyframe):
 *
 *   netip     XM's force-I-frame message, msgid 1562 (answered 1563 with
 *             Ret 100, or 101 when it failed): the channel in byte 12 of
 *             the header and the stream (0 main, 1 extra) in byte 13, as
 *             XM's firmware reads them (the OPForceIframe of its CGI
 *             gateway maps to the same message); a JSON body naming it
 *   rtsp      RTCP feedback where the SDP offers it for the video track
 *             (a=rtcp-fb: "nack pli", RFC 4585 Picture Loss Indication;
 *             "ccm fir", RFC 5104 Full Intra Request), on the RTCP
 *             channel of the interleaved connection after an empty
 *             receiver report; otherwise ONVIF's SetSynchronizationPoint
 *             (Media, else Media2) of the stream's profile, where the
 *             camera has ONVIF
 *   dahua     JSON-RPC devVideoEncode.factory.instance {channel, stream},
 *             then devVideoEncode.setIFrame on that object
 *   hikvision ISAPI PUT /ISAPI/Streaming/channels/<id>/requestKeyFrame
 *   capture   the platform's encoder itself (hal_cap_force_idr)
 *
 * The calls that go over HTTP (ONVIF, ISAPI) run on a thread of their own
 * (key_job_t), never on the stream's.
 *
 * What a camera is asked for is bounded per stream, whoever wants it:
 * at most one request a second and KEY_PER_MIN a minute; one waits
 * KEY_ANSWER_MS for its keyframe before the next; a camera that lets
 * KEY_IGNORED_N of them in a row go unanswered (or, NETIP, refused), or
 * says it cannot, is not asked again on this connection (the stream then goes on as before:
 * the next keyframe comes when the camera sends it).
 */
#ifndef KEY_REQ_H
#define KEY_REQ_H

#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#include "cam_addr.h"

#define KEY_MIN_MS     1000         /* between two requests */
#define KEY_ANSWER_MS  1500         /* a keyframe this soon after a request answered it */
#define KEY_PER_MIN    12
#define KEY_IGNORED_N  3            /* unanswered in a row: not asked again on this connection */

/* key_req_t.off */
enum { KEY_ON = 0, KEY_UNSUPPORTED, KEY_IGNORED };

/* One stream's requests. `want` may be set by any thread (key_req_want);
 * the rest is the stream's session thread's own. */
typedef struct {
    atomic_int want;
    int        off;                 /* KEY_ON, or why it is not asked (this connection) */
    int        pending;             /* a request is out, its keyframe not seen yet */
    int64_t    sent_ms;             /* when the last one went */
    int64_t    win_ms;              /* the minute KEY_PER_MIN counts in */
    int        win_n;
    int        unanswered;          /* in a row */
    int        ignored_new;         /* just turned KEY_IGNORED: key_req_due says so once */
    /* A request still on its way (a key_job_t's HTTP calls): its answer's
     * time starts when it has gone, so a slow camera's ONVIF lookup is not
     * counted as a keyframe that did not come. Set by key_job_t. */
    atomic_int busy;
} key_req_t;

/* A new connection: asked again, from scratch (a pending wish stays). */
void key_req_reset(key_req_t *k);
/* Something waits for a keyframe of this stream. Any thread. */
void key_req_want(key_req_t *k);
/* Whether to send a request now (`now_ms` a monotonic clock): 1, and it
 * counts as sent; 0 not now; KEY_DUE_IGNORED once, when the camera has
 * just let KEY_IGNORED_N go unanswered (off from then on). Called after
 * every poll, wanted or not: it also times the request out. */
#define KEY_DUE_IGNORED 2
int  key_req_due(key_req_t *k, int64_t now_ms);
/* A keyframe came: whatever waited has it. The milliseconds since the
 * request it answered, or -1 (none pending, or too late to be its
 * answer). */
long key_req_seen(key_req_t *k, int64_t now_ms);
/* The camera cannot (no way in its protocol): not asked again on this
 * connection. */
void key_req_refused(key_req_t *k);
/* The camera answered a request with a refusal that may only mean "not
 * now": XM cameras (NETIP) say Ret -1 now and then, to the first request
 * of a connection as to the eleventh, and take the next: counted as a request that went unanswered, wanted again,
 * and only KEY_IGNORED_N in a row turn it off (KEY_UNSUPPORTED). 1 when
 * it is not asked again on this connection. */
int  key_req_said_no(key_req_t *k);
/* What key_req_due counted as sent did not go (a job still busy, nothing
 * to name yet, a send that failed): not counted, and wanted still. */
void key_req_unsent(key_req_t *k);

/* ---- RTCP feedback (RFC 4585, RFC 5104) ----------------------------------- */

enum { KEY_FB_PLI = 1, KEY_FB_FIR = 2 };
/* One SDP line: the KEY_FB_* an "a=rtcp-fb:" line offers for payload type
 * `pt` ("*" is every type), 0 for any other line. */
unsigned key_sdp_fb(const char *line, int pt);
/* A compound RTCP packet asking `media_ssrc` for a keyframe: an empty
 * receiver report from `ssrc`, then a PLI (KEY_FB_PLI) or a FIR with
 * sequence number `seq` (KEY_FB_FIR; FIR wins when both are offered).
 * Its length (at most 32), or 0 when `cap` is too small. */
size_t key_rtcp(uint8_t *buf, size_t cap, unsigned fb, uint32_t ssrc, uint32_t media_ssrc, uint8_t seq);

/* ---- NETIP --------------------------------------------------------------- */

#define KEY_NETIP_REQ 1562
#define KEY_NETIP_RSP 1563
/* The request's JSON body for the session. */
int key_netip_body(char *out, size_t cap, uint32_t session, int channel, int sub);

/* ---- ONVIF --------------------------------------------------------------- */

/* The SetSynchronizationPoint body for profile `token` (Media; Media2 with
 * `media2`). 0, or -1 when it does not fit. */
int key_onvif_body(char *out, size_t cap, int media2, const char *token);

/* An ONVIF camera's way to its stream's SetSynchronizationPoint, found
 * once a connection (the device service, the Media and Media2 services,
 * the stream's profile in each) and kept for the next requests. A service
 * that answers the call is not supported gives way to the other. */
typedef struct {
    int  found;                     /* 1 found, -1 the camera has none (0: not looked yet) */
    int  n, cur;                    /* ways found, the one used */
    struct {
        int  media2;
        char xaddr[192];            /* the media service's */
        char token[64];
    } way[2];
    char reach[64];                 /* the host it is reached at (where the device service was) */
    long clock_offset;
} key_onvif_t;

/* Ask camera `a`'s ONVIF for a keyframe of its stream `sub` (0 main, 1
 * sub), finding the way first when `o` has none: the profile of device
 * channel a->channel whose GetStreamUri is the path played (a->path),
 * else its first or second profile. Blocking (a few calls of up to 2 s
 * each), giving up at *stop. 0 asked; 1 the camera cannot (no ONVIF, no
 * such profile, the call not supported by any service); -1 failed
 * (`err`; a lookup that did not get an answer is tried again). */
int key_onvif_request(key_onvif_t *o, const cam_addr_t *a, int sub, const volatile int *stop, char *err,
                      size_t cap);

/* ---- a request on a thread of its own ------------------------------------ */

/* One blocking request at a time: started when none runs (the last one's
 * result taken first), joined at stop. */
typedef struct {
    pthread_t   th;
    key_req_t  *k;                  /* its stream's requests (busy while it runs), or NULL */
    int         up;                 /* a thread to join */
    atomic_int  done;               /* it has finished: rc is set */
    int         rc;                 /* what fn returned */
    volatile int quit;              /* set by key_job_stop: fn gives up */
    int       (*fn)(void *arg, const volatile int *quit);
    void       *arg;
} key_job_t;

/* Start fn(arg, &j->quit) unless one is still running (j->k busy until it
 * ends). 0 started, 1 one runs still, -1 no thread. *last (may be NULL) is the result of the one
 * before, when it finished since the last call (else unchanged). */
int  key_job_start(key_job_t *j, int (*fn)(void *, const volatile int *), void *arg, int *last);
/* The result of a finished one not taken yet: 1 with *rc, else 0. */
int  key_job_result(key_job_t *j, int *rc);
/* Make it give up and wait for it. */
void key_job_stop(key_job_t *j);

#endif /* KEY_REQ_H */
