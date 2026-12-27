/* SPDX-License-Identifier: GPL-3.0-or-later */
/* source_rtsp.c — RTSP source: rtsp_client (RTP interleaved over TCP) +
 * rtp_depay. The SDP's sprop parameter sets go out of band to au_norm.
 * With the channel asking for sound, the SDP's audio track too
 * (rtp_audio.h), its frames stamped on the video's clock from both
 * tracks' RTCP sender reports (av_sync.h). With the channel asking for
 * the camera's metadata, the SDP's ONVIF metadata track: the licence
 * plates in it to plate.h (plate_onvif.h).
 *
 * A keyframe is asked for (key_req.h) with RTCP feedback where the SDP
 * offers it for the video (a FIR, else a PLI, on the interleaved RTCP
 * channel), else with ONVIF's SetSynchronizationPoint on a thread of its
 * own, where the camera has ONVIF. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "audio_fmt.h"
#include "av_sync.h"
#include "det_box.h"
#include "log.h"
#include "plate_onvif.h"
#include "rtp_audio.h"
#include "rtp_depay.h"
#include "key_req.h"
#include "rtsp_client.h"
#include "source.h"
#include "vg_random.h"
#include "vg_wait.h"

/* Malformed audio packets that drop the track for the connection (when
 * they outnumber the good ones): a camera that sends something else than
 * its SDP says. */
#define AUDIO_BAD_MAX 50

typedef struct {
    rtsp_t  rtsp;
    depay_t depay;
    int     depay_up;
    time_t  last_ka;
    au_emit_fn emit;
    void   *user;
    /* audio, while this connection has it */
    audio_depay_t adepay;
    int     audio_up;
    av_sync_t sync;
    uint64_t audio_good;
    char    audio_told[128];         /* what was said about its audio, said once */
    /* the metadata track, while this connection has it */
    plate_depay_t mdepay;
    int     meta_up;
    char    meta_told[128];
    source_t *s;
    /* keyframe requests: the video's SSRC (its last packet's), ours, the
     * FIR's sequence number; ONVIF's way, found once, and its thread */
    uint32_t media_ssrc, ssrc;
    uint8_t  fir_seq;
    key_onvif_t onvif;
    key_job_t   job;
    int      onvif_told;
    int      onvif_off;             /* its ONVIF cannot: not asked again */
} rtsp_src_t;

static uint64_t mono_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

/* Say what happened to the camera's audio, when it is news. */
static void audio_tell(rtsp_src_t *r, const char *what)
{
    if (!strcmp(r->audio_told, what)) return;
    snprintf(r->audio_told, sizeof r->audio_told, "%s", what);
    vg_log("rtsp %s: audio: %s", r->rtsp.host, what);
}

static int rtsp_src_create(source_t *s)
{
    rtsp_src_t *r = calloc(1, sizeof *r);
    if (!r) return -1;
    const cam_addr_t *c = &s->addr;
    if (rtsp_init(&r->rtsp, c->host, cam_port(c), c->user, c->password, c->path) < 0) {
        free(r);
        return -1;
    }
    snprintf(s->host, sizeof s->host, "%s", r->rtsp.host);
    vg_random(&r->ssrc, sizeof r->ssrc, VG_RAND_WEAK);
    r->s = s;
    s->priv = r;
    return 0;
}

static void audio_down(rtsp_src_t *r)
{
    if (r->audio_up) audio_depay_free(&r->adepay);
    r->audio_up = 0;
    memset(&r->s->audio_info, 0, sizeof r->s->audio_info);
}

/* Say what happened to the camera's metadata, when it is news. */
static void meta_tell(rtsp_src_t *r, const char *what)
{
    if (!strcmp(r->meta_told, what)) return;
    snprintf(r->meta_told, sizeof r->meta_told, "%s", what);
    vg_log("rtsp %s: metadata: %s", r->rtsp.host, what);
}

static void meta_down(rtsp_src_t *r)
{
    if (r->meta_up) plate_depay_free(&r->mdepay);
    r->meta_up = 0;
}

static void on_meta(rtsp_src_t *r, const uint8_t *p, size_t n)
{
    const char *doc;
    size_t len;
    if (plate_depay_push(&r->mdepay, p, n, &doc, &len) != 1) return;
    plate_t pl[PLATE_DOC_MAXP];
    int k = plate_onvif_parse(doc, len, pl, PLATE_DOC_MAXP);
    for (int i = 0; i < k; ++i) {
        pl[i].ch = r->s->index;
        pl[i].src = PLATE_SRC_ONVIF;
        pl[i].time_us = 0;
        plate_report(&pl[i]);
    }
    onvif_obj_t ob[PLATE_DOC_MAXP];
    k = onvif_objects_parse(doc, len, ob, PLATE_DOC_MAXP);
    for (int i = 0; i < k; ++i) det_box_report(r->s->index, ob[i].type, &ob[i].box, 0);
}

static int rtsp_src_open(source_t *s)
{
    rtsp_src_t *r = s->priv;
    r->rtsp.stop = s->stop;
    r->rtsp.want_audio = s->audio != NULL;
    r->rtsp.want_meta = s->metadata;
    memset(&s->audio_info, 0, sizeof s->audio_info);
    if (rtsp_open(&r->rtsp, 3000) < 0) {
        snprintf(s->err, sizeof s->err, "%s", r->rtsp.err);
        s->fail = (src_fail_t)r->rtsp.fail;
        return -1;
    }
    s->codec = r->rtsp.codec;
    s->ps_n = r->rtsp.sprop_n;
    for (int i = 0; i < r->rtsp.sprop_n && i < SOURCE_PS_MAX; ++i) {
        s->ps[i] = r->rtsp.sprop[i];
        s->ps_len[i] = r->rtsp.sprop_len[i];
    }
    if (depay_init(&r->depay, s->codec) < 0) {
        rtsp_close(&r->rtsp);
        snprintf(s->err, sizeof s->err, "out of memory");
        return -1;
    }
    r->depay_up = 1;
    r->last_ka = vg_mono_s();
    r->media_ssrc = 0;
    /* Asked again on each connection: a refusal, or no ONVIF found, may
     * have been a camera still starting (the way found is kept). */
    r->onvif_off = 0;
    if (r->onvif.found < 0) r->onvif.found = 0;
    r->job.k = &s->key;
    s->key_how = r->rtsp.fb & KEY_FB_FIR ? "RTCP FIR" : r->rtsp.fb ? "RTCP PLI" : "ONVIF SetSynchronizationPoint";

    if (s->audio) {
        char what[128], ai[48];
        if (r->rtsp.audio_found && r->rtsp.audio_channel >= 0 && audio_depay_init(&r->adepay, &r->rtsp.afmt) == 0) {
            r->audio_up = 1;
            r->audio_good = 0;
            av_sync_init(&r->sync, r->rtsp.afmt.info.rate);
            s->audio_info = r->rtsp.afmt.info;
            audio_info_text(&s->audio_info, ai, sizeof ai);
            snprintf(what, sizeof what, "%s", ai);
        } else if (r->rtsp.audio_found) {
            audio_info_text(&r->rtsp.afmt.info, ai, sizeof ai);
            snprintf(what, sizeof what, "%.40s not set up (%.40s); video alone", ai,
                     r->rtsp.audio_err[0] ? r->rtsp.audio_err : "out of memory");
        } else if (r->rtsp.audio_other[0]) {
            snprintf(what, sizeof what, "%.40s is not a codec vigil plays; video alone", r->rtsp.audio_other);
        } else {
            snprintf(what, sizeof what, "none in the SDP");
        }
        audio_tell(r, what);
    }
    if (s->metadata) {
        if (r->rtsp.meta_found && r->rtsp.meta_channel >= 0) {
            plate_depay_init(&r->mdepay);
            r->meta_up = 1;
            meta_tell(r, "ONVIF analytics track set up: licence plates and detection boxes taken from it");
        } else if (r->rtsp.meta_found) {
            char what[128];
            snprintf(what, sizeof what, "ONVIF analytics track not set up (%.60s)", r->rtsp.meta_err);
            meta_tell(r, what);
        } else {
            meta_tell(r, "none in the SDP");
        }
    }
    return 0;
}

/* A video AU from the depacketizer: the audio is aligned to it. */
static void on_video(void *user, const vg_au_t *au)
{
    rtsp_src_t *r = user;
    if (r->audio_up) av_sync_video(&r->sync, r->depay.last_ts, au->pts_us, mono_us());
    r->emit(r->user, au);
}

static void on_audio(void *user, const uint8_t *frame, size_t len, uint32_t ts, unsigned samples, int discont)
{
    rtsp_src_t *r = user;
    uint64_t pts;
    ++r->audio_good;
    if (av_sync_audio(&r->sync, ts, mono_us(), &pts) < 0) return;      /* no video yet */
    vg_audio_t a = {
        .info = &r->s->audio_info,
        .data = frame,
        .len = len,
        .pts_us = pts,
        .samples = samples,
        .discont = discont,
    };
    r->s->audio(r->s->audio_user, &a);
}

static int rtsp_src_poll(source_t *s, au_emit_fn emit, void *user)
{
    rtsp_src_t *r = s->priv;
    const uint8_t *p;
    size_t n;
    int chan;
    int rc = rtsp_read(&r->rtsp, &p, &n, &chan);
    if (rc < 0) {
        snprintf(s->err, sizeof s->err, "%s", r->rtsp.err);
        s->fail = SRC_FAIL_UNREACHABLE;             /* the camera went away */
        return -1;
    }
    r->emit = emit;
    r->user = user;
    /* RTP arrives on the channel SETUP assigned; RTCP on the next one. */
    if (rc == 1 && chan == r->rtsp.rtp_channel) {
        if (n >= 12) r->media_ssrc = (uint32_t)p[8] << 24 | p[9] << 16 | p[10] << 8 | p[11];
        depay_push(&r->depay, p, n, on_video, r);
    } else if (rc == 1 && r->audio_up && chan == r->rtsp.audio_channel) {
        if (audio_depay_push(&r->adepay, p, n, on_audio, r) < 0 && r->adepay.bad >= AUDIO_BAD_MAX &&
            r->adepay.bad > r->audio_good) {
            audio_tell(r, "malformed packets; dropped for this connection, video alone");
            audio_down(r);
        }
    } else if (rc == 1 && r->meta_up && chan == r->rtsp.meta_channel) {
        on_meta(r, p, n);
    } else if (rc == 1 && r->audio_up && (chan == r->rtsp.rtp_channel + 1 || chan == r->rtsp.audio_channel + 1)) {
        uint64_t ntp;
        uint32_t ts;
        if (rtcp_sender_report(p, n, &ntp, &ts)) av_sync_sr(&r->sync, chan == r->rtsp.audio_channel + 1, ntp, ts);
    }

    time_t now = vg_mono_s();
    if (now - r->last_ka >= r->rtsp.session_timeout / 2) {
        rtsp_keepalive(&r->rtsp);
        r->last_ka = now;
    }
    return rc == 1;
}

/* ONVIF's SetSynchronizationPoint, on the job's thread. */
static int onvif_job(void *arg, const volatile int *quit)
{
    rtsp_src_t *r = arg;
    char err[128];
    int rc = key_onvif_request(&r->onvif, &r->s->addr, r->s->sub, quit, err, sizeof err);
    if (rc != 0 && !r->onvif_told) {
        vg_log("rtsp %s: keyframe request (ONVIF): %s%s", r->rtsp.host, err,
               rc > 0 ? "; not asked again" : "");
        r->onvif_told = 1;
    }
    return rc;
}

static int rtsp_src_keyframe(source_t *s)
{
    rtsp_src_t *r = s->priv;
    if (r->rtsp.fb) {
        uint8_t pkt[32];
        size_t n = key_rtcp(pkt, sizeof pkt, r->rtsp.fb, r->ssrc, r->media_ssrc, r->fir_seq++);
        if (!n || !r->media_ssrc) return 1;     /* no packet yet to name: next time */
        return rtsp_send_interleaved(&r->rtsp, r->rtsp.rtp_channel + 1, pkt, n) < 0 ? 1 : 0;
    }
    /* The last one's answer first: a camera without the call is not
     * asked again (r->onvif is the job's while one runs). */
    int last;
    if (key_job_result(&r->job, &last) && last > 0) r->onvif_off = 1;
    if (r->onvif_off) return -1;
    return key_job_start(&r->job, onvif_job, r, NULL);
}

static void rtsp_src_close(source_t *s)
{
    rtsp_src_t *r = s->priv;
    if (!r) return;
    key_job_stop(&r->job);
    rtsp_close(&r->rtsp);
    if (r->depay_up) depay_free(&r->depay);
    r->depay_up = 0;
    audio_down(r);
    meta_down(r);
}

static void rtsp_src_destroy(source_t *s)
{
    rtsp_src_t *r = s->priv;
    if (!r) return;
    key_job_stop(&r->job);
    rtsp_free(&r->rtsp);
    free(r);
    s->priv = NULL;
}

const source_ops_t source_rtsp_ops = {
    .scheme  = "rtsp",
    .create  = rtsp_src_create,
    .open    = rtsp_src_open,
    .poll    = rtsp_src_poll,
    .close   = rtsp_src_close,
    .destroy = rtsp_src_destroy,
    .keyframe = rtsp_src_keyframe,
};
