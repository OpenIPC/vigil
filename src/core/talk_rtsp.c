/* SPDX-License-Identifier: GPL-3.0-or-later */
/* talk_rtsp.c — talk over the ONVIF audio back channel: an RTSP session
 * of its own to the camera's main stream URL (rtsp_client.h, "the ONVIF
 * audio back channel"), only the back channel set up, G.711 RTP sent on
 * its interleaved channel, 20 ms (160 samples) a packet as RTP audio
 * usually is. The camera's RTCP and replies are read and dropped; an
 * OPTIONS keeps the session alive at half its timeout; TEARDOWN ends it.
 *
 * The session is a second one beside the channel's stream, not the
 * stream's own: the channel's connection is set up before anyone talks
 * and would have to be torn down to add the track. Cameras that accept
 * one RTSP client only cannot talk while they are watched this way.
 */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "rtsp_client.h"
#include "talk.h"
#include "vg_random.h"
#include "vg_wait.h"

#define CONNECT_MS 3000
#define FRAME      160              /* samples a packet: 20 ms at 8 kHz */

size_t talk_rtp_packet(uint8_t *out, int pt, int marker, uint16_t seq, uint32_t ts, uint32_t ssrc,
                       const uint8_t *payload, size_t n)
{
    out[0] = 0x80;
    out[1] = (uint8_t)((marker ? 0x80 : 0) | (pt & 0x7F));
    out[2] = (uint8_t)(seq >> 8);
    out[3] = (uint8_t)seq;
    out[4] = (uint8_t)(ts >> 24);
    out[5] = (uint8_t)(ts >> 16);
    out[6] = (uint8_t)(ts >> 8);
    out[7] = (uint8_t)ts;
    out[8] = (uint8_t)(ssrc >> 24);
    out[9] = (uint8_t)(ssrc >> 16);
    out[10] = (uint8_t)(ssrc >> 8);
    out[11] = (uint8_t)ssrc;
    memcpy(out + 12, payload, n);
    return n + 12;
}

typedef struct {
    rtsp_t   r;
    rtsp_backchannel_t bc;
    int      open;
    uint16_t seq;
    uint32_t ts, ssrc;
    int      first;
    time_t   alive_at;
} rtsp_talk_t;

static void wipe(void *p, size_t n)
{
    volatile unsigned char *q = p;
    while (n--) *q++ = 0;
}

static void *create(const cam_addr_t *cam, const volatile int *quit, char *err, size_t cap)
{
    rtsp_talk_t *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    if (!cam_is(cam, "rtsp") ||
        rtsp_init(&t->r, cam->host, cam_port(cam), cam->user, cam->password, cam->path) < 0) {
        snprintf(err, cap, "not an RTSP camera");
        rtsp_free(&t->r);
        free(t);
        return NULL;
    }
    t->r.stop = quit;
    return t;
}

static void destroy(void *v)
{
    rtsp_talk_t *t = v;
    rtsp_free(&t->r);
    wipe(t->r.pass, sizeof t->r.pass);
    wipe(t->r.url, sizeof t->r.url);
    free(t);
}

static int probe(void *v, vg_acodec_t *codec, char *err, size_t cap)
{
    rtsp_talk_t *t = v;
    int rc = rtsp_open_backchannel(&t->r, CONNECT_MS, 0, &t->bc);
    if (rc != 0) snprintf(err, cap, "%s", t->r.err[0] ? t->r.err : "no answer");
    else *codec = t->bc.codec;
    return rc;
}

static int open_(void *v, vg_acodec_t *codec, unsigned *frame, char *err, size_t cap)
{
    rtsp_talk_t *t = v;
    int rc = rtsp_open_backchannel(&t->r, CONNECT_MS, 1, &t->bc);
    if (rc != 0) {
        snprintf(err, cap, "%s", t->r.err[0] ? t->r.err : "no answer");
        return rc;
    }
    uint8_t rnd[10];
    vg_random(rnd, sizeof rnd, VG_RAND_WEAK);       /* RTP's random starts only have to differ */
    t->seq = (uint16_t)(rnd[0] << 8 | rnd[1]);
    t->ts = (uint32_t)rnd[2] << 24 | (uint32_t)rnd[3] << 16 | (uint32_t)rnd[4] << 8 | rnd[5];
    t->ssrc = (uint32_t)rnd[6] << 24 | (uint32_t)rnd[7] << 16 | (uint32_t)rnd[8] << 8 | rnd[9];
    t->first = 1;
    t->open = 1;
    t->alive_at = vg_mono_s();
    *codec = t->bc.codec;
    *frame = FRAME;
    return 0;
}

static int send_(void *v, const uint8_t *g711, size_t n, char *err, size_t cap)
{
    rtsp_talk_t *t = v;
    uint8_t pkt[12 + 1024];
    if (n > 1024) n = 1024;
    size_t len = talk_rtp_packet(pkt, t->bc.pt, t->first, t->seq++, t->ts, t->ssrc, g711, n);
    t->first = 0;
    t->ts += (uint32_t)n;
    if (rtsp_send_interleaved(&t->r, t->r.rtp_channel, pkt, len) < 0) {
        snprintf(err, cap, "the camera closed the back channel: %s", t->r.err);
        return -1;
    }
    return 0;
}

static int poll_(void *v, char *err, size_t cap)
{
    rtsp_talk_t *t = v;
    if (rtsp_drain(&t->r) < 0) {
        snprintf(err, cap, "the camera closed the back channel");
        return -1;
    }
    int half = t->r.session_timeout > 4 ? t->r.session_timeout / 2 : 2;
    if (vg_mono_s() - t->alive_at >= half) {
        t->alive_at = vg_mono_s();
        if (rtsp_keepalive(&t->r) < 0) {
            snprintf(err, cap, "the camera closed the back channel");
            return -1;
        }
    }
    return 0;
}

static void close_(void *v)
{
    rtsp_talk_t *t = v;
    if (t->open) rtsp_close(&t->r);
    t->open = 0;
}

const talk_drv_t talk_drv_onvif = {
    .name = "onvif",
    .create = create,
    .destroy = destroy,
    .probe = probe,
    .open = open_,
    .send = send_,
    .poll = poll_,
    .close = close_,
};
