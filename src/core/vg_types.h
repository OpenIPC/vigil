/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vg_types.h — types shared by the core, the sources and the HAL. */
#ifndef VG_TYPES_H
#define VG_TYPES_H

#include <stddef.h>
#include <stdint.h>

/* VG_CODEC_MJPEG: whole JPEG pictures, each one a keyframe; only the zero
 * channel's stream on a platform whose encoder makes nothing else. */
typedef enum { VG_CODEC_NONE = 0, VG_CODEC_H264, VG_CODEC_H265, VG_CODEC_MJPEG } vg_codec_t;

/* One access unit (a picture, with any parameter sets / SEI before it),
 * Annex-B with start codes; for MJPEG one JPEG file, SOI to EOI. */
typedef struct {
    vg_codec_t     codec;
    const uint8_t *data;
    size_t         len;
    uint64_t       pts_us;      /* presentation time, microseconds (0 = unknown) */
    int            key;         /* holds a keyframe (IDR / IRAP) */
    int            discont;     /* data was lost before this AU */
    /* The same AU kept once for all who keep it (au_blk.h), when the
     * session made it one: a reference instead of a copy. NULL: copy. */
    const struct au_blk *blk;
} vg_au_t;

/* What a decoder needs to know about a stream (from its SPS). */
typedef struct {
    unsigned width, height;     /* displayed size, cropping applied */
    unsigned refs;              /* reference frames the decoder must keep */
    unsigned reorder;           /* pictures that may come before one shown earlier (B-frames); 0: none, or
                                 * the stream does not say */
    /* The sample (pixel) aspect ratio from the SPS's VUI, sar_w:sar_h;
     * 0:0 when the stream does not say (square pixels, or unknown). */
    unsigned sar_w, sar_h;
} vg_stream_info_t;

/* A camera's sound. G.711 is a byte a sample; AAC comes as raw access
 * units (no ADTS) with its AudioSpecificConfig; Opus as one packet a frame
 * (RFC 7587), its clock 48 kHz whatever it was coded at. */
typedef enum { VG_AUDIO_NONE = 0, VG_AUDIO_PCMA, VG_AUDIO_PCMU, VG_AUDIO_AAC, VG_AUDIO_OPUS } vg_acodec_t;

#define VG_AUDIO_CONFIG_MAX 32

typedef struct {
    vg_acodec_t codec;
    unsigned    rate;           /* samples a second (the RTP clock; Opus 48000) */
    unsigned    channels;
    uint8_t     config[VG_AUDIO_CONFIG_MAX];  /* AAC: AudioSpecificConfig; none otherwise */
    size_t      config_len;
} vg_audio_info_t;

/* One audio frame: G.711 bytes (channels interleaved), one AAC access
 * unit, or one Opus packet. */
typedef struct {
    const vg_audio_info_t *info;
    const uint8_t *data;
    size_t         len;
    uint64_t       pts_us;      /* on its video's clock (vg_au_t.pts_us) */
    unsigned       samples;     /* per channel, at info->rate */
    int            discont;     /* audio was lost before this frame */
} vg_audio_t;

typedef struct { int x, y, w, h; } vg_rect_t;

/* How a picture fills its tile (display.video_aspect): fitted inside it at
 * its shape, black bars around; stretched over it; or covering it at its
 * shape, what overflows cut off (centred). */
typedef enum { VG_ASPECT_FIT = 0, VG_ASPECT_STRETCH, VG_ASPECT_FILL } vg_aspect_t;

/* An output mode: the picture the display sends to HDMI/VGA. */
typedef struct { unsigned w, h, hz; } vg_mode_t;

static inline const char *vg_codec_name(vg_codec_t c)
{
    return c == VG_CODEC_H264 ? "H.264" : c == VG_CODEC_H265 ? "H.265" : c == VG_CODEC_MJPEG ? "MJPEG" : "?";
}

#endif /* VG_TYPES_H */
