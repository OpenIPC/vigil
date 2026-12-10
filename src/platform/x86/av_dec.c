/* SPDX-License-Identifier: GPL-3.0-or-later */
/* av_dec.c — hal_decoder.h over libavcodec's hwaccel (av_dec.h).
 *
 *   channel thread:  hal_dec_send -> libavcodec (the CPU reads the headers,
 *                    the GPU decodes) -> each good picture, a frame of the
 *                    device's format, to the platform (cfg.put)
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "hal_decoder.h"
#include "av_dec.h"

typedef struct {
    AVCodecContext *cc;
    AVPacket       *pkt;
    AVFrame        *fr;
    vg_codec_t      codec;
    int             first;              /* the first picture is still to come */
    int             refused;            /* this decoder: not decodable on the device */
    int             refused_told;       /* said, until a picture decodes (the core retries) */
} chan_t;

static chan_t       g_ch[AV_DEC_MAX_CH];
static av_dec_cfg_t g_cfg;              /* .device NULL: not initialised */

/* libavcodec's own messages: errors only (a lossy network stream makes
 * plenty of warnings), with the decoder's name. */
static void av_log_cb(void *avcl, int level, const char *fmt, va_list vl)
{
    if (level > AV_LOG_ERROR) return;
    char line[512];
    int pfx = 1;
    av_log_format_line(avcl, level, fmt, vl, line, sizeof line, &pfx);
    fprintf(stderr, "%s: libavcodec: %s", g_cfg.tag ? g_cfg.tag : "av", line);
}

int av_dec_init(const av_dec_cfg_t *cfg)
{
    if (!cfg->device || !cfg->put || cfg->max_ch < 1 || cfg->max_ch > AV_DEC_MAX_CH) return -1;
    g_cfg = *cfg;
    g_cfg.device = av_buffer_ref(cfg->device);
    if (!g_cfg.device) return -1;
    av_log_set_callback(av_log_cb);
    return 0;
}

void av_dec_shutdown(void)
{
    for (int i = 0; i < AV_DEC_MAX_CH; ++i) hal_dec_close(i);
    av_buffer_unref(&g_cfg.device);
}

/* The GPU or nothing: libavcodec offers the software format when the
 * hwaccel cannot take the stream (a profile the GPU lacks), and asks again
 * without it when its set-up fails. */
static enum AVPixelFormat get_format(AVCodecContext *cc, const enum AVPixelFormat *fmts)
{
    for (const enum AVPixelFormat *f = fmts; *f != AV_PIX_FMT_NONE; ++f)
        if (*f == g_cfg.hw_format) return *f;
    chan_t *c = cc->opaque;
    if (c) c->refused = 1;
    if (c && !c->refused_told) {
        c->refused_told = 1;
        fprintf(stderr, "%s: decoder %d: %s profile %d is not decodable on this GPU; not decoding it in software\n",
                g_cfg.tag, (int)(c - g_ch), avcodec_get_name(cc->codec_id), cc->profile);
    }
    return AV_PIX_FMT_NONE;
}

void hal_dec_close(int ch)
{
    if (ch < 0 || ch >= AV_DEC_MAX_CH) return;
    chan_t *c = &g_ch[ch];
    if (g_cfg.device && g_cfg.drop && ch < g_cfg.max_ch) g_cfg.drop(ch);
    avcodec_free_context(&c->cc);
    av_packet_free(&c->pkt);
    av_frame_free(&c->fr);
    c->codec = VG_CODEC_NONE;
}


/* A picture decoded on the side (hal_decoder.h): not here yet; the
 * snapshot takes the tile's picture. */
int hal_dec_still(vg_codec_t codec, const vg_stream_info_t *si, const vg_au_t *key, int timeout_ms, hal_pic_t *pic,
                  char *why, size_t cap)
{
    (void)codec, (void)si, (void)key, (void)timeout_ms, (void)pic;
    snprintf(why, cap, "this platform decodes no picture on the side yet");
    return -1;
}
void hal_dec_stats(hal_dec_stats_t *out)
{
    *out = (hal_dec_stats_t){ 0, g_cfg.max_ch, -1, -1 };
    for (int i = 0; i < g_cfg.max_ch; ++i) out->open += g_ch[i].codec != VG_CODEC_NONE;
}

int hal_dec_open(int ch, vg_codec_t codec, const vg_stream_info_t *si)
{
    if (ch < 0 || ch >= g_cfg.max_ch || codec == VG_CODEC_NONE || !g_cfg.device) return -1;
    if (si->width > g_cfg.max_w || si->height > g_cfg.max_h) return -1;
    hal_dec_close(ch);
    chan_t *c = &g_ch[ch];
    const AVCodec *dec = avcodec_find_decoder(codec == VG_CODEC_H264 ? AV_CODEC_ID_H264 : AV_CODEC_ID_HEVC);
    if (!dec) return -1;
    c->cc = avcodec_alloc_context3(dec);
    c->pkt = av_packet_alloc();
    c->fr = av_frame_alloc();
    if (!c->cc || !c->pkt || !c->fr) goto fail;
    c->cc->opaque = c;
    c->cc->get_format = get_format;
    c->cc->hw_device_ctx = av_buffer_ref(g_cfg.device);
    if (!c->cc->hw_device_ctx) goto fail;
    /* One thread: the CPU only parses, frame threads would only add
     * latency and pictures held. */
    c->cc->thread_count = 1;
    c->cc->extra_hw_frames = g_cfg.extra_frames;
    /* Cameras often state a level below what they send. */
    c->cc->hwaccel_flags |= AV_HWACCEL_FLAG_IGNORE_LEVEL;
    c->refused = 0;
    if (avcodec_open2(c->cc, dec, NULL) < 0) goto fail;
    c->codec = codec;
    c->first = 1;
    fprintf(stderr, "%s: decoder %d: %s %ux%u (%s)\n", g_cfg.tag, ch,
            codec == VG_CODEC_H264 ? "H.264" : "H.265", si->width, si->height, g_cfg.api);
    return 0;
fail:
    hal_dec_close(ch);
    return -1;
}

static void drain(int ch)
{
    chan_t *c = &g_ch[ch];
    while (avcodec_receive_frame(c->cc, c->fr) == 0) {
        if (c->fr->format != g_cfg.hw_format || c->fr->decode_error_flags ||
            (c->fr->flags & AV_FRAME_FLAG_CORRUPT)) {
            av_frame_unref(c->fr);
            continue;
        }
        if (c->first) {
            c->first = 0;
            c->refused_told = 0;
            fprintf(stderr, "%s: decoder %d: first picture %dx%d, decoded on the GPU\n", g_cfg.tag, ch,
                    c->fr->width, c->fr->height);
        }
        AVFrame *f = av_frame_alloc();
        if (!f) {
            av_frame_unref(c->fr);
            continue;
        }
        av_frame_move_ref(f, c->fr);
        g_cfg.put(ch, f);
    }
}

int hal_dec_send(int ch, const vg_au_t *au)
{
    if (ch < 0 || ch >= g_cfg.max_ch || !g_ch[ch].cc || au->len > INT32_MAX - AV_INPUT_BUFFER_PADDING_SIZE)
        return -1;
    chan_t *c = &g_ch[ch];
    if (c->refused) return -2;
    if (av_new_packet(c->pkt, (int)au->len) < 0) return -1;
    memcpy(c->pkt->data, au->data, au->len);
    c->pkt->pts = au->pts_us ? (int64_t)au->pts_us : AV_NOPTS_VALUE;
    if (au->key) c->pkt->flags |= AV_PKT_FLAG_KEY;
    int rc = avcodec_send_packet(c->cc, c->pkt);
    if (rc == AVERROR(EAGAIN)) {                /* output first, then it takes the packet */
        drain(ch);
        rc = avcodec_send_packet(c->cc, c->pkt);
    }
    av_packet_unref(c->pkt);
    drain(ch);
    /* get_format turned the device down: no packet will ever decode here. */
    if (c->refused) return -2;
    return rc < 0 ? -1 : 0;
}

void hal_dec_reset(int ch)
{
    if (ch < 0 || ch >= g_cfg.max_ch || !g_ch[ch].cc) return;
    avcodec_flush_buffers(g_ch[ch].cc);
    /* Do not keep showing the picture from before the reconnect. */
    if (g_cfg.drop) g_cfg.drop(ch);
}
