/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rtmp_client.h — one RTMP connection to a server, publishing a stream
 * to it (the push, rtmp_push.h) or playing one from it (the pull,
 * source_rtmp.c), over vg_conn (rtmp:// or rtmps://).
 *
 * The client's side of Adobe's RTMP 1.0: the simple handshake (no
 * digest: every server vigil was tried against takes it, as OBS's
 * librtmp sends it), connect, then releaseStream / FCPublish /
 * createStream / publish ("live"), or createStream / play; Enhanced
 * RTMP's fourCcList in connect, so a server knows H.265 is understood.
 * Acknowledgements are sent as the server's window asks, pings
 * answered. Messages larger than RTMP_MSG_MAX are refused.
 *
 * One thread uses a connection at a time.
 */
#ifndef RTMP_CLIENT_H
#define RTMP_CLIENT_H

#include <stddef.h>
#include <stdint.h>

#include "rtmp_proto.h"
#include "vg_conn.h"

#define RTMP_CSID_CTRL  2
#define RTMP_CSID_CMD   3
#define RTMP_CSID_AUDIO 4
#define RTMP_CSID_DATA  5
#define RTMP_CSID_VIDEO 6

typedef struct {
    vg_conn_t *c;
    rtmp_rx_t  rx;
    uint8_t   *in;                      /* bytes read, not yet whole chunks */
    size_t     in_len, in_cap;
    uint8_t   *out;                     /* one message packed */
    size_t     out_cap;
    uint32_t   msid;                    /* the stream's (createStream's answer) */
    uint64_t   got;                     /* bytes read, for the acknowledgements */
    uint64_t   acked;
    uint32_t   win;                     /* the server's window */
    double     txn;
    const volatile int *stop;
    char       err[192];
} rtmp_conn_t;

/* Connect to `u`, and publish its stream (`publish`) or play it, within
 * `timeout_ms`. 0, or -1 with c->err (the server's own words when it
 * refused: "NetStream.Publish.BadName: ..."). `stop` may be NULL. */
int  rtmp_open(rtmp_conn_t *c, const rtmp_url_t *u, int publish, int timeout_ms, const volatile int *stop);
void rtmp_close(rtmp_conn_t *c);

/* One audio or video message (RTMP_MSG_AUDIO, _VIDEO) of the FLV tag
 * body `body`, at `ts` ms, after `head` (its tag header; may be NULL).
 * 0, or -1 with c->err (the connection is lost). `write_ms`: how long a
 * write may wait for the network before the connection counts as lost. */
int  rtmp_send_av(rtmp_conn_t *c, uint8_t type, uint32_t ts, const uint8_t *head, size_t hl, const uint8_t *body,
                  size_t bl, int write_ms);
/* onMetaData (@setDataFrame): the picture's size, the codecs. 0 or -1. */
int  rtmp_send_meta(rtmp_conn_t *c, vg_codec_t codec, unsigned w, unsigned h, int audio_aac, unsigned arate,
                    unsigned achannels);

/* A message from the server: 1 with *m (valid until the next call), 0
 * none within `wait_ms`, -1 the connection is lost (c->err). Control
 * messages are answered here and handed out too; a NetStream status
 * that ends the stream (NetStream.Play.Stop, .UnpublishNotify, an error)
 * is -1 with its code in c->err. */
int  rtmp_poll(rtmp_conn_t *c, rtmp_msg_t *m, int wait_ms);

#endif /* RTMP_CLIENT_H */
