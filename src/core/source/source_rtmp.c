/* SPDX-License-Identifier: GPL-3.0-or-later */
/* source_rtmp.c — a stream played from an RTMP server: rtmp://, rtmps://
 * (docs/rtmp.md, Pull).
 *
 * The server is the camera's address (host, port; 1935, RTMPS 443) and
 * `path` its application and stream, /live/cam1 (sub_path the
 * sub-stream's). A camera that can only push (a 4G one, one behind a
 * NAT) pushes to a media server; vigil plays it from there.
 *
 * Video: H.264, or H.265 as Enhanced RTMP ('hvc1') or as the older codec
 * id 12; the sequence header's parameter sets go in front of each
 * keyframe, as au_norm wants them. Sound, when the channel asks for it:
 * AAC (its AudioSpecificConfig from its sequence header) and G.711
 * (8 kHz, as FLV carries it); FLV's others (MP3, Speex, Nellymoser)
 * are not codecs vigil takes and are left out, the video going on.
 * RTMP's timestamps (ms, 32 bits, unwrapped here) are the stream's clock
 * for both. No keyframe can be asked of a server.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio_fmt.h"
#include "log.h"
#include "rtmp_client.h"
#include "source.h"

typedef struct {
    rtmp_url_t  url;
    rtmp_conn_t c;
    int         open;
    /* the stream's parameter sets, from its last sequence header */
    uint8_t     ps_buf[3][1024];
    rtmp_ps_t   ps;
    int         nal_len;
    uint8_t    *au;                     /* an access unit as Annex-B */
    size_t      au_cap;
    /* RTMP's 32-bit milliseconds, unwrapped */
    uint32_t    last_ts;
    uint64_t    wraps;
    int         ts_seen;
    char        audio_told[128];
} rtmp_src_t;

static void audio_tell(source_t *s, rtmp_src_t *r, const char *what)
{
    if (!strcmp(r->audio_told, what)) return;
    snprintf(r->audio_told, sizeof r->audio_told, "%s", what);
    vg_log("rtmp %s: audio: %s", s->host, what);
}

static int rtmp_src_create(source_t *s)
{
    rtmp_src_t *r = calloc(1, sizeof *r);
    if (!r) return -1;
    char url[512], err[160];
    const cam_addr_t *a = &s->addr;
    int tls = cam_is(a, "rtmps");
    snprintf(url, sizeof url, "%s://%s:%d%s%s", tls ? "rtmps" : "rtmp", a->host, cam_port(a),
             a->path[0] == '/' ? "" : "/", a->path);
    if (rtmp_url_parse(url, NULL, &r->url, err, sizeof err) < 0) {
        vg_log("rtmp %s: %s", a->host, err);
        free(r);
        return -1;
    }
    snprintf(s->host, sizeof s->host, "%s", a->host);
    s->priv = r;
    return 0;
}

static int rtmp_src_open(source_t *s)
{
    rtmp_src_t *r = s->priv;
    memset(&s->audio_info, 0, sizeof s->audio_info);
    memset(&r->ps, 0, sizeof r->ps);
    /* the server may send the other codec now: its sequence header says */
    s->codec = VG_CODEC_NONE;
    r->ts_seen = 0;
    r->wraps = 0;
    if (rtmp_open(&r->c, &r->url, 0, 8000, s->stop) < 0) {
        snprintf(s->err, sizeof s->err, "%s", r->c.err);
        s->fail = strstr(r->c.err, "NetStream") || strstr(r->c.err, "createStream") || strstr(r->c.err, "connect:")
                      ? SRC_FAIL_OTHER
                      : SRC_FAIL_UNREACHABLE;
        rtmp_close(&r->c);
        return -1;
    }
    r->open = 1;
    s->key_how = NULL;
    return 0;
}

/* The stream's time of an RTMP timestamp, in µs (never 0: "unknown"). */
static uint64_t pts_of(rtmp_src_t *r, uint32_t ts, int32_t cts)
{
    if (r->ts_seen && ts < r->last_ts && r->last_ts - ts > 0x80000000u) r->wraps += 1ull << 32;
    r->last_ts = ts;
    r->ts_seen = 1;
    int64_t ms = (int64_t)(r->wraps + ts) + cts;
    return (uint64_t)(ms > 0 ? ms : 0) * 1000u + 1000u;
}

static int on_video(source_t *s, rtmp_src_t *r, const rtmp_msg_t *m, au_emit_fn emit, void *user)
{
    flv_video_t v;
    if (flv_video_parse(m->data, m->len, &v) < 0) return 0;     /* a broken tag: the next */
    if (v.codec == VG_CODEC_NONE) {
        if (!s->codec) {
            snprintf(s->err, sizeof s->err, "the stream's video is not H.264 or H.265");
            s->fail = SRC_FAIL_CODEC;
            return -1;
        }
        return 0;
    }
    if (s->codec && v.codec != s->codec) {
        snprintf(s->err, sizeof s->err, "the stream changed from %s to %s", vg_codec_name(s->codec),
                 vg_codec_name(v.codec));
        return -1;
    }
    if (v.eos) return 0;
    if (v.seq) {
        rtmp_ps_t ps;
        int nl;
        if (flv_record_ps(v.codec, v.data, v.len, &ps, &nl) < 0) {
            snprintf(s->err, sizeof s->err, "a sequence header that does not parse");
            return -1;
        }
        for (int i = 0; i < ps.n; ++i) {
            if (ps.len[i] > sizeof r->ps_buf[i]) {
                snprintf(s->err, sizeof s->err, "a parameter set of %zu bytes", ps.len[i]);
                return -1;
            }
            memcpy(r->ps_buf[i], ps.ps[i], ps.len[i]);
            r->ps.ps[i] = r->ps_buf[i];
            r->ps.len[i] = ps.len[i];
        }
        r->ps.n = ps.n;
        r->ps.codec = v.codec;
        r->nal_len = nl;
        s->codec = v.codec;
        return 0;
    }
    if (!r->ps.n) return 0;                 /* nothing decodes before the sequence header */
    /* A start code of 4 bytes for each length of nal_len: a unit that
     * gives any output is at least nal_len + 1 bytes long. */
    size_t need = v.len + (v.len / ((size_t)r->nal_len + 1) + 1) * 4 + 3 * (sizeof r->ps_buf[0] + 4);
    if (need > r->au_cap) {
        uint8_t *nb = realloc(r->au, need);
        if (!nb) {
            snprintf(s->err, sizeof s->err, "out of memory");
            return -1;
        }
        r->au = nb;
        r->au_cap = need;
    }
    long n = flv_nals_annexb(r->au, r->au_cap, v.data, v.len, r->nal_len, v.key ? &r->ps : NULL);
    if (n <= 0) return 0;
    vg_au_t au = { .codec = v.codec, .data = r->au, .len = (size_t)n, .pts_us = pts_of(r, m->ts, v.cts),
                   .key = v.key };
    emit(user, &au);
    return 0;
}

static void on_audio(source_t *s, rtmp_src_t *r, const rtmp_msg_t *m)
{
    flv_audio_t a;
    if (!s->audio || flv_audio_parse(m->data, m->len, &a) < 0) return;
    if (a.codec == VG_AUDIO_NONE) {
        char t[64];
        snprintf(t, sizeof t, "FLV sound format %u is not a codec vigil plays; video alone", m->len ? m->data[0] >> 4 : 0);
        audio_tell(s, r, t);
        return;
    }
    vg_audio_info_t *ai = &s->audio_info;
    if (a.codec == VG_AUDIO_AAC) {
        if (a.seq) {
            aac_asc_t asc;
            if (a.len > VG_AUDIO_CONFIG_MAX || aac_asc_parse(a.data, a.len, &asc) < 0) {
                audio_tell(s, r, "AAC with a configuration that does not parse; video alone");
                memset(ai, 0, sizeof *ai);
                return;
            }
            ai->codec = VG_AUDIO_AAC;
            ai->rate = asc.rate;
            ai->channels = asc.channels ? asc.channels : 2;
            memcpy(ai->config, a.data, a.len);
            ai->config_len = a.len;
            char t[48];
            audio_info_text(ai, t, sizeof t);
            audio_tell(s, r, t);
            return;
        }
        if (ai->codec != VG_AUDIO_AAC || !a.len) return;    /* no configuration yet */
    } else if (ai->codec != a.codec || ai->rate != a.rate || ai->channels != a.channels) {
        memset(ai, 0, sizeof *ai);
        ai->codec = a.codec;
        ai->rate = a.rate;
        ai->channels = a.channels;
        char t[48];
        audio_info_text(ai, t, sizeof t);
        audio_tell(s, r, t);
    }
    if (!r->ts_seen) return;                /* stamped on the video's clock: after its first frame */
    vg_audio_t f = {
        .info = ai,
        .data = a.data,
        .len = a.len,
        .pts_us = pts_of(r, m->ts, 0),
        .samples = ai->codec == VG_AUDIO_AAC ? aac_au_samples(ai) : (unsigned)(a.len / ai->channels),
    };
    s->audio(s->audio_user, &f);
}

static int rtmp_src_poll(source_t *s, au_emit_fn emit, void *user)
{
    rtmp_src_t *r = s->priv;
    rtmp_msg_t m;
    int rc = rtmp_poll(&r->c, &m, 1000);
    if (rc < 0) {
        snprintf(s->err, sizeof s->err, "%s", r->c.err);
        s->fail = SRC_FAIL_UNREACHABLE;
        return -1;
    }
    if (rc == 0) return 0;
    if (m.type == RTMP_MSG_VIDEO) return on_video(s, r, &m, emit, user) < 0 ? -1 : 1;
    if (m.type == RTMP_MSG_AUDIO) on_audio(s, r, &m);
    return 1;
}

static void rtmp_src_close(source_t *s)
{
    rtmp_src_t *r = s->priv;
    if (!r || !r->open) return;
    rtmp_close(&r->c);
    r->open = 0;
    memset(&s->audio_info, 0, sizeof s->audio_info);
}

static void rtmp_src_destroy(source_t *s)
{
    rtmp_src_t *r = s->priv;
    if (!r) return;
    rtmp_src_close(s);
    free(r->au);
    free(r);
    s->priv = NULL;
}

const source_ops_t source_rtmp_ops = {
    .scheme  = "rtmp",
    .create  = rtmp_src_create,
    .open    = rtmp_src_open,
    .poll    = rtmp_src_poll,
    .close   = rtmp_src_close,
    .destroy = rtmp_src_destroy,
};

const source_ops_t source_rtmps_ops = {
    .scheme  = "rtmps",
    .create  = rtmp_src_create,
    .open    = rtmp_src_open,
    .poll    = rtmp_src_poll,
    .close   = rtmp_src_close,
    .destroy = rtmp_src_destroy,
};
