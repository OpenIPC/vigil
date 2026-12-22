/* SPDX-License-Identifier: GPL-3.0-or-later */
/* av_dec.h — the GPU's video decoder through libavcodec's hwaccel, for the
 * x86 platforms: hal_decoder.h's calls, implemented once whatever the
 * hardware device (VA-API on Linux, D3D11VA on Windows). The platform opens
 * the device and says what to do with each decoded picture; this file keeps
 * a decoder per channel.
 *
 * The CPU reads the headers only: a stream the device cannot decode is
 * refused (hal_dec_send -2), never decoded in software. On these boxes
 * software decoding of a few cameras would take the whole CPU and most of
 * the power. */
#ifndef AV_DEC_H
#define AV_DEC_H

#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>

#define AV_DEC_MAX_CH 36                /* CHANNEL_MAX */

typedef struct {
    const char         *tag;            /* the log's prefix: "intel" */
    const char         *api;            /* the log's name of the device: "vaapi" */
    AVBufferRef        *device;         /* a reference is taken; every decoder shares it */
    enum AVPixelFormat  hw_format;      /* the device's pictures: AV_PIX_FMT_VAAPI */
    int                 max_ch;         /* at most AV_DEC_MAX_CH */
    unsigned            max_w, max_h;   /* hal_caps_t's dec_max_w, dec_max_h */
    /* Pictures a channel holds beyond what its decoder references (where
     * the platform keeps them while it shows them). */
    int                 extra_frames;
    /* optional: hal_dec_catch_up's, and an access unit taken (its picture
     * not put yet) */
    void              (*catch_up)(int ch, int on);
    void              (*sent)(int ch);
    /* Channel ch's newest picture, a frame of hw_format the callee now owns
     * (av_frame_free). Called from the channel's thread. */
    void (*put)(int ch, AVFrame *f);
    /* Channel ch has no picture any more (closed, reset). */
    void (*drop)(int ch);
} av_dec_cfg_t;

/* Before any hal_dec_* call. Also sends libavcodec's own messages, errors
 * only, to the log under cfg->tag. */
int  av_dec_init(const av_dec_cfg_t *cfg);
/* Every decoder closed and the device's reference dropped. */
void av_dec_shutdown(void);

#endif /* AV_DEC_H */
