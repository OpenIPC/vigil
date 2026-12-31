/* SPDX-License-Identifier: GPL-3.0-or-later */
/* mp4.c — ISO BMFF boxes for the recording store (mp4.h).
 * ISO/IEC 14496-12 (boxes), 14496-15 (avcC 5.3.3.1, hvcC 8.3.3.1). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mp4.h"
#include "sps.h"

void mp4_buf_free(mp4_buf_t *b)
{
    free(b->p);
    memset(b, 0, sizeof *b);
}

void mp4_put(mp4_buf_t *b, const void *data, size_t len)
{
    if (b->err) return;
    if (b->len + len > b->cap) {
        size_t cap = b->cap ? b->cap : 512;
        while (cap < b->len + len) cap *= 2;
        uint8_t *p = realloc(b->p, cap);
        if (!p) {
            b->err = 1;
            return;
        }
        b->p = p;
        b->cap = cap;
    }
    memcpy(b->p + b->len, data, len);
    b->len += len;
}

void mp4_u8(mp4_buf_t *b, uint8_t v) { mp4_put(b, &v, 1); }
void mp4_u16(mp4_buf_t *b, uint16_t v)
{
    uint8_t x[2] = { (uint8_t)(v >> 8), (uint8_t)v };
    mp4_put(b, x, 2);
}
void mp4_u32(mp4_buf_t *b, uint32_t v)
{
    uint8_t x[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };
    mp4_put(b, x, 4);
}
void mp4_u64(mp4_buf_t *b, uint64_t v)
{
    mp4_u32(b, (uint32_t)(v >> 32));
    mp4_u32(b, (uint32_t)v);
}

size_t mp4_box_open(mp4_buf_t *b, const char type[4])
{
    size_t at = b->len;
    mp4_u32(b, 0);
    mp4_put(b, type, 4);
    return at;
}

size_t mp4_full_box_open(mp4_buf_t *b, const char type[4], uint8_t version, uint32_t flags)
{
    size_t at = mp4_box_open(b, type);
    mp4_u32(b, (uint32_t)version << 24 | (flags & 0xFFFFFF));
    return at;
}

void mp4_box_close(mp4_buf_t *b, size_t at)
{
    if (b->err) return;
    uint32_t size = (uint32_t)(b->len - at);
    b->p[at] = (uint8_t)(size >> 24);
    b->p[at + 1] = (uint8_t)(size >> 16);
    b->p[at + 2] = (uint8_t)(size >> 8);
    b->p[at + 3] = (uint8_t)size;
}

static void zeros(mp4_buf_t *b, size_t n)
{
    static const uint8_t z[32];
    while (n) {
        size_t k = n < sizeof z ? n : sizeof z;
        mp4_put(b, z, k);
        n -= k;
    }
}

static void matrix(mp4_buf_t *b)
{
    static const uint32_t m[9] = { 0x00010000, 0, 0, 0, 0x00010000, 0, 0, 0, 0x40000000 };
    for (int i = 0; i < 9; ++i) mp4_u32(b, m[i]);
}

/* ---- sample entries ---- */

static int avcc(mp4_buf_t *b, const mp4_track_t *t)
{
    if (t->n_ps < 2 || t->ps_len[0] < 4 || !t->ps_len[1] || t->ps_len[0] > 0xFFFF || t->ps_len[1] > 0xFFFF)
        return -1;
    const uint8_t *sps = t->ps[0];
    size_t at = mp4_box_open(b, "avcC");
    mp4_u8(b, 1);                                       /* configurationVersion */
    mp4_u8(b, sps[1]);                                  /* AVCProfileIndication */
    mp4_u8(b, sps[2]);                                  /* profile_compatibility */
    mp4_u8(b, sps[3]);                                  /* AVCLevelIndication */
    mp4_u8(b, 0xFC | 3);                                /* lengthSizeMinusOne: 4-byte lengths */
    mp4_u8(b, 0xE0 | 1);                                /* one SPS */
    mp4_u16(b, (uint16_t)t->ps_len[0]);
    mp4_put(b, t->ps[0], t->ps_len[0]);
    mp4_u8(b, 1);                                       /* one PPS */
    mp4_u16(b, (uint16_t)t->ps_len[1]);
    mp4_put(b, t->ps[1], t->ps_len[1]);
    mp4_box_close(b, at);
    return 0;
}

static int hvcc(mp4_buf_t *b, const mp4_track_t *t)
{
    sps_hevc_t h;
    if (t->n_ps < 3 || sps_hevc_parse(t->ps[1], t->ps_len[1], &h) < 0) return -1;
    for (int i = 0; i < 3; ++i)
        if (!t->ps_len[i] || t->ps_len[i] > 0xFFFF) return -1;
    size_t at = mp4_box_open(b, "hvcC");
    mp4_u8(b, 1);                                       /* configurationVersion */
    mp4_put(b, h.ptl, 12);                              /* profile ... level, as in the SPS */
    mp4_u16(b, 0xF000);                                 /* min_spatial_segmentation_idc 0 */
    mp4_u8(b, 0xFC);                                    /* parallelismType 0 */
    mp4_u8(b, (uint8_t)(0xFC | h.chroma));
    mp4_u8(b, (uint8_t)(0xF8 | h.depth_luma));
    mp4_u8(b, (uint8_t)(0xF8 | h.depth_chroma));
    mp4_u16(b, 0);                                      /* avgFrameRate */
    mp4_u8(b, (uint8_t)((h.sub_layers & 7) << 3 | (h.nesting & 1) << 2 | 3));
    mp4_u8(b, 3);                                       /* arrays: VPS, SPS, PPS */
    static const uint8_t types[3] = { 32, 33, 34 };
    for (int i = 0; i < 3; ++i) {
        mp4_u8(b, 0x80 | types[i]);                     /* array_completeness: all in here */
        mp4_u16(b, 1);
        mp4_u16(b, (uint16_t)t->ps_len[i]);
        mp4_put(b, t->ps[i], t->ps_len[i]);
    }
    mp4_box_close(b, at);
    return 0;
}

int mp4_config_box(mp4_buf_t *b, const mp4_track_t *t)
{
    if (t->codec != VG_CODEC_H264 && t->codec != VG_CODEC_H265) return -1;
    return (t->codec == VG_CODEC_H265 ? hvcc(b, t) : avcc(b, t)) < 0 || b->err ? -1 : 0;
}

/* The audio track's sample entry and its codec's box. */
static void audio_entry(mp4_buf_t *b, const mp4_audio_t *a)
{
    static const char *const type[] = { "", "mp4a", "Opus", "alaw", "ulaw" };
    size_t entry = mp4_box_open(b, type[a->codec]);
    zeros(b, 6);
    mp4_u16(b, 1);                                      /* data_reference_index */
    zeros(b, 8);
    mp4_u16(b, (uint16_t)a->channels);
    mp4_u16(b, 16);                                     /* samplesize */
    zeros(b, 4);
    mp4_u32(b, a->rate <= 0xFFFF ? a->rate << 16 : 0);  /* 16.16 */
    if (a->codec == MP4_AUDIO_AAC) {
        /* esds: ES_Descriptor > DecoderConfigDescriptor (MPEG-4 audio,
         * an audio stream) > DecoderSpecificInfo (the ASC); SLConfig 2. */
        size_t box = mp4_full_box_open(b, "esds", 0, 0);
        size_t cl = a->config_len > 64 ? 64 : a->config_len;
        mp4_u8(b, 0x03);
        mp4_u8(b, (uint8_t)(3 + 2 + 13 + 2 + cl + 3));
        mp4_u16(b, 2);                                  /* ES_ID */
        mp4_u8(b, 0);
        mp4_u8(b, 0x04);
        mp4_u8(b, (uint8_t)(13 + 2 + cl));
        mp4_u8(b, 0x40);                                /* objectTypeIndication: MPEG-4 audio */
        mp4_u8(b, 0x15);                                /* streamType 5 (audio), upStream 0, 1 */
        mp4_u8(b, 0);                                   /* bufferSizeDB, 24 bits */
        mp4_u16(b, 0);
        mp4_u32(b, 0);                                  /* maxBitrate, avgBitrate: not known */
        mp4_u32(b, 0);
        mp4_u8(b, 0x05);
        mp4_u8(b, (uint8_t)cl);
        mp4_put(b, a->config, cl);
        mp4_u8(b, 0x06);
        mp4_u8(b, 1);
        mp4_u8(b, 0x02);
        mp4_box_close(b, box);
    } else if (a->codec == MP4_AUDIO_OPUS) {
        /* dOps (Opus in ISOBMFF 4.3.2): big-endian, unlike OpusHead.
         * InputSampleRate 48000 as the entry's samplerate: Chrome's MSE
         * refuses the two disagreeing. */
        size_t box = mp4_box_open(b, "dOps");
        mp4_u8(b, 0);                                   /* Version */
        mp4_u8(b, (uint8_t)a->channels);
        mp4_u16(b, (uint16_t)a->preskip);
        mp4_u32(b, 48000);
        mp4_u16(b, 0);                                  /* OutputGain */
        mp4_u8(b, 0);                                   /* ChannelMappingFamily: mono or stereo */
        mp4_box_close(b, box);
    }
    mp4_box_close(b, entry);
}

/* Track 2: the camera's sound. */
static void audio_trak(mp4_buf_t *b, const mp4_audio_t *a, int64_t elst_media, uint64_t dur_ms)
{
    size_t trak = mp4_box_open(b, "trak");
    size_t box = mp4_full_box_open(b, "tkhd", 0, 3);
    mp4_u32(b, 0);
    mp4_u32(b, 0);
    mp4_u32(b, 2);                                      /* track_ID */
    mp4_u32(b, 0);
    mp4_u32(b, 0);                                      /* duration */
    zeros(b, 8);
    mp4_u16(b, 0);                                      /* layer */
    mp4_u16(b, 1);                                      /* alternate_group */
    mp4_u16(b, 0x0100);                                 /* volume 1.0 */
    mp4_u16(b, 0);
    matrix(b);
    mp4_u32(b, 0);
    mp4_u32(b, 0);
    mp4_box_close(b, box);
    if (elst_media >= 0) {
        size_t edts = mp4_box_open(b, "edts");
        box = mp4_full_box_open(b, "elst", 1, 0);
        mp4_u32(b, 1);
        mp4_u64(b, dur_ms);
        mp4_u64(b, (uint64_t)elst_media * a->rate / MP4_TIMESCALE);
        mp4_u16(b, 1);
        mp4_u16(b, 0);
        mp4_box_close(b, box);
        mp4_box_close(b, edts);
    }
    size_t mdia = mp4_box_open(b, "mdia");
    box = mp4_full_box_open(b, "mdhd", 0, 0);
    mp4_u32(b, 0);
    mp4_u32(b, 0);
    mp4_u32(b, a->rate);                                /* its timescale: a tick a sample */
    mp4_u32(b, 0);
    mp4_u16(b, 0x55C4);
    mp4_u16(b, 0);
    mp4_box_close(b, box);
    box = mp4_full_box_open(b, "hdlr", 0, 0);
    mp4_u32(b, 0);
    mp4_put(b, "soun", 4);
    zeros(b, 12);
    mp4_put(b, "SoundHandler", 13);
    mp4_box_close(b, box);
    size_t minf = mp4_box_open(b, "minf");
    box = mp4_full_box_open(b, "smhd", 0, 0);
    zeros(b, 4);                                        /* balance, reserved */
    mp4_box_close(b, box);
    size_t dinf = mp4_box_open(b, "dinf");
    size_t dref = mp4_full_box_open(b, "dref", 0, 0);
    mp4_u32(b, 1);
    box = mp4_full_box_open(b, "url ", 0, 1);
    mp4_box_close(b, box);
    mp4_box_close(b, dref);
    mp4_box_close(b, dinf);
    size_t stbl = mp4_box_open(b, "stbl");
    size_t stsd = mp4_full_box_open(b, "stsd", 0, 0);
    mp4_u32(b, 1);
    audio_entry(b, a);
    mp4_box_close(b, stsd);
    static const char *const empty[4] = { "stts", "stsc", "stsz", "stco" };
    for (int i = 0; i < 4; ++i) {
        box = mp4_full_box_open(b, empty[i], 0, 0);
        if (i == 2) mp4_u32(b, 0);
        mp4_u32(b, 0);
        mp4_box_close(b, box);
    }
    mp4_box_close(b, stbl);
    mp4_box_close(b, minf);
    mp4_box_close(b, mdia);
    mp4_box_close(b, trak);
}

int mp4_audio_codec_string(const mp4_audio_t *a, char *out, size_t cap)
{
    if (a->codec == MP4_AUDIO_AAC && a->config_len >= 1) {
        unsigned aot = a->config[0] >> 3;
        snprintf(out, cap, "mp4a.40.%u", aot ? aot : 2);
        return 0;
    }
    if (a->codec == MP4_AUDIO_OPUS) {
        snprintf(out, cap, "opus");
        return 0;
    }
    return -1;
}

int mp4_init(mp4_buf_t *b, const mp4_track_t *t, int64_t elst_media, uint64_t dur_ms)
{
    return mp4_init_av(b, t, NULL, elst_media, dur_ms);
}

int mp4_init_av(mp4_buf_t *b, const mp4_track_t *t, const mp4_audio_t *a, int64_t elst_media, uint64_t dur_ms)
{
    if (a && (a->codec == MP4_AUDIO_NONE || !a->rate || !a->channels)) a = NULL;
    int h265 = t->codec == VG_CODEC_H265;
    size_t box = mp4_box_open(b, "ftyp");
    mp4_put(b, "iso6", 4);
    mp4_u32(b, 0);
    mp4_put(b, "iso6iso5isommp41", 16);
    mp4_put(b, h265 ? "hvc1" : "avc1", 4);
    mp4_box_close(b, box);

    size_t moov = mp4_box_open(b, "moov");
    box = mp4_full_box_open(b, "mvhd", 0, 0);
    mp4_u32(b, 0);                                      /* creation, modification */
    mp4_u32(b, 0);
    mp4_u32(b, 1000);                                   /* movie timescale: ms */
    mp4_u32(b, 0);                                      /* duration: in the fragments */
    mp4_u32(b, 0x00010000);                             /* rate 1.0 */
    mp4_u16(b, 0x0100);                                 /* volume */
    zeros(b, 10);
    matrix(b);
    zeros(b, 24);
    mp4_u32(b, a ? 3 : 2);                              /* next_track_ID */
    mp4_box_close(b, box);

    size_t trak = mp4_box_open(b, "trak");
    box = mp4_full_box_open(b, "tkhd", 0, 3);           /* enabled, in the movie */
    mp4_u32(b, 0);
    mp4_u32(b, 0);
    mp4_u32(b, 1);                                      /* track_ID */
    mp4_u32(b, 0);
    mp4_u32(b, 0);                                      /* duration */
    zeros(b, 8);
    mp4_u16(b, 0);                                      /* layer */
    mp4_u16(b, 0);                                      /* alternate_group */
    mp4_u16(b, 0);                                      /* volume */
    mp4_u16(b, 0);
    matrix(b);
    mp4_u32(b, t->width << 16);
    mp4_u32(b, t->height << 16);
    mp4_box_close(b, box);

    if (elst_media >= 0) {
        size_t edts = mp4_box_open(b, "edts");
        box = mp4_full_box_open(b, "elst", 1, 0);
        mp4_u32(b, 1);
        mp4_u64(b, dur_ms);                             /* segment_duration, movie timescale */
        mp4_u64(b, (uint64_t)elst_media);               /* media_time */
        mp4_u16(b, 1);                                  /* media_rate 1.0 */
        mp4_u16(b, 0);
        mp4_box_close(b, box);
        mp4_box_close(b, edts);
    }

    size_t mdia = mp4_box_open(b, "mdia");
    box = mp4_full_box_open(b, "mdhd", 0, 0);
    mp4_u32(b, 0);
    mp4_u32(b, 0);
    mp4_u32(b, MP4_TIMESCALE);
    mp4_u32(b, 0);
    mp4_u16(b, 0x55C4);                                 /* "und" */
    mp4_u16(b, 0);
    mp4_box_close(b, box);
    box = mp4_full_box_open(b, "hdlr", 0, 0);
    mp4_u32(b, 0);
    mp4_put(b, "vide", 4);
    zeros(b, 12);
    mp4_put(b, "VideoHandler", 13);
    mp4_box_close(b, box);

    size_t minf = mp4_box_open(b, "minf");
    box = mp4_full_box_open(b, "vmhd", 0, 1);
    zeros(b, 8);
    mp4_box_close(b, box);
    size_t dinf = mp4_box_open(b, "dinf");
    size_t dref = mp4_full_box_open(b, "dref", 0, 0);
    mp4_u32(b, 1);
    box = mp4_full_box_open(b, "url ", 0, 1);           /* the data is in this file */
    mp4_box_close(b, box);
    mp4_box_close(b, dref);
    mp4_box_close(b, dinf);

    size_t stbl = mp4_box_open(b, "stbl");
    size_t stsd = mp4_full_box_open(b, "stsd", 0, 0);
    mp4_u32(b, 1);
    size_t entry = mp4_box_open(b, h265 ? "hvc1" : "avc1");
    zeros(b, 6);
    mp4_u16(b, 1);                                      /* data_reference_index */
    zeros(b, 16);
    mp4_u16(b, (uint16_t)t->width);
    mp4_u16(b, (uint16_t)t->height);
    mp4_u32(b, 0x00480000);                             /* 72 dpi */
    mp4_u32(b, 0x00480000);
    mp4_u32(b, 0);
    mp4_u16(b, 1);                                      /* frame_count */
    uint8_t name[32] = { 5, 'v', 'i', 'g', 'i', 'l' };
    mp4_put(b, name, sizeof name);
    mp4_u16(b, 0x0018);                                 /* depth */
    mp4_u16(b, 0xFFFF);                                 /* pre_defined -1 */
    if ((h265 ? hvcc(b, t) : avcc(b, t)) < 0) return -1;
    mp4_box_close(b, entry);
    mp4_box_close(b, stsd);
    static const char *const empty[4] = { "stts", "stsc", "stsz", "stco" };
    for (int i = 0; i < 4; ++i) {
        box = mp4_full_box_open(b, empty[i], 0, 0);
        if (i == 2) mp4_u32(b, 0);                      /* stsz: sample_size */
        mp4_u32(b, 0);
        mp4_box_close(b, box);
    }
    mp4_box_close(b, stbl);
    mp4_box_close(b, minf);
    mp4_box_close(b, mdia);
    mp4_box_close(b, trak);
    if (a) audio_trak(b, a, elst_media, dur_ms);

    size_t mvex = mp4_box_open(b, "mvex");
    if (elst_media >= 0 && dur_ms) {
        box = mp4_full_box_open(b, "mehd", 1, 0);
        mp4_u64(b, dur_ms);
        mp4_box_close(b, box);
    }
    box = mp4_full_box_open(b, "trex", 0, 0);
    mp4_u32(b, 1);                                      /* track_ID */
    mp4_u32(b, 1);                                      /* default_sample_description_index */
    mp4_u32(b, 0);
    mp4_u32(b, 0);
    mp4_u32(b, 0);
    mp4_box_close(b, box);
    if (a) {
        box = mp4_full_box_open(b, "trex", 0, 0);
        mp4_u32(b, 2);
        mp4_u32(b, 1);
        mp4_u32(b, 0);
        mp4_u32(b, 0);
        mp4_u32(b, 0);                                  /* default flags: every frame a sync sample */
        mp4_box_close(b, box);
    }
    mp4_box_close(b, mvex);
    mp4_box_close(b, moov);
    return b->err ? -1 : 0;
}

/* "hvc1.1.6.L93.B0" from the 12 bytes of a general profile_tier_level. */
static void hvc1_string(const uint8_t ptl[12], char *out, size_t cap)
{
    static const char *const space[4] = { "", "A", "B", "C" };
    uint32_t compat = (uint32_t)ptl[1] << 24 | (uint32_t)ptl[2] << 16 | (uint32_t)ptl[3] << 8 | ptl[4];
    uint32_t rev = 0;
    for (int i = 0; i < 32; ++i) rev |= ((compat >> i) & 1u) << (31 - i);
    int n = snprintf(out, cap, "hvc1.%s%u.%X.%c%u", space[ptl[0] >> 6], ptl[0] & 0x1F, rev,
                     (ptl[0] & 0x20) ? 'H' : 'L', ptl[11]);
    int last = 6;
    while (last > 0 && !ptl[4 + last]) --last;          /* trailing zero bytes are left out */
    for (int i = 0; i < last && n > 0 && (size_t)n < cap; ++i)
        n += snprintf(out + n, cap - (size_t)n, ".%X", ptl[5 + i]);
}

int mp4_codec_string(const mp4_track_t *t, char *out, size_t cap)
{
    if (t->codec == VG_CODEC_H264) {
        if (t->n_ps < 1 || t->ps_len[0] < 4) return -1;
        snprintf(out, cap, "avc1.%02X%02X%02X", t->ps[0][1], t->ps[0][2], t->ps[0][3]);
        return 0;
    }
    sps_hevc_t h;
    if (t->n_ps < 2 || sps_hevc_parse(t->ps[1], t->ps_len[1], &h) < 0) return -1;
    hvc1_string(h.ptl, out, cap);
    return 0;
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/* The child of type `t` among the boxes in [p, p + len), or NULL. */
static const uint8_t *child(const uint8_t *p, size_t len, const char *t, size_t *clen)
{
    for (size_t at = 0; at + 8 <= len;) {
        uint32_t sz = rd32(p + at);
        if (sz < 8 || at + sz > len) return NULL;
        if (!memcmp(p + at + 4, t, 4)) {
            *clen = sz;
            return p + at;
        }
        at += sz;
    }
    return NULL;
}

/* The audio trak among moov's children (its handler 'soun'), or NULL. */
static const uint8_t *audio_trak_of(const uint8_t *init, size_t len, size_t *tl)
{
    size_t ml;
    const uint8_t *moov = child(init, len, "moov", &ml);
    for (size_t at = 8; moov && at + 8 <= ml;) {
        uint32_t sz = rd32(moov + at);
        if (sz < 8 || at + sz > ml) return NULL;
        const uint8_t *t = moov + at;
        size_t dl, hl;
        const uint8_t *mdia = !memcmp(t + 4, "trak", 4) ? child(t + 8, sz - 8, "mdia", &dl) : NULL;
        const uint8_t *hdlr = mdia ? child(mdia + 8, dl - 8, "hdlr", &hl) : NULL;
        if (hdlr && hl >= 20 && !memcmp(hdlr + 16, "soun", 4)) {
            *tl = sz;
            return t;
        }
        at += sz;
    }
    return NULL;
}

/* An mdhd's timescale: after 64-bit times in version 1 (at 28), 32-bit
 * ones in version 0 (at 20). The box must hold it: a damaged chunk's
 * short version-1 mdhd is not read past its end. 0, or -1. */
static int mdhd_rate(const uint8_t *mdhd, size_t l, unsigned *rate)
{
    if (!mdhd || l < 12) return -1;
    size_t at = mdhd[8] == 1 ? 28 : 20;
    if (l < at + 4) return -1;
    *rate = rd32(mdhd + at);
    return 0;
}

int mp4_init_audio(const uint8_t *init, size_t len, mp4_acodec_t *codec, unsigned *rate, char *mse, size_t cap)
{
    size_t tl, dl, l;
    const uint8_t *t = audio_trak_of(init, len, &tl);
    const uint8_t *mdia = t ? child(t + 8, tl - 8, "mdia", &dl) : NULL;
    if (!mdia) return -1;
    const uint8_t *mdhd = child(mdia + 8, dl - 8, "mdhd", &l);
    if (mdhd_rate(mdhd, l, rate) < 0) return -1;
    const uint8_t *b = mdia;
    size_t bl = dl;
    static const char *const path[] = { "minf", "stbl", "stsd" };
    for (size_t i = 0; i < 3 && b; ++i) b = child(b + 8, bl - 8, path[i], &bl);
    if (!b || bl < 16 + 36) return -1;
    const uint8_t *e = b + 16;
    size_t el = rd32(e);
    if (el > bl - 16 || el < 36) return -1;
    mp4_audio_t a = { .codec = MP4_AUDIO_NONE, .rate = *rate, .channels = rd32(e + 24) >> 16 };
    uint8_t asc[2] = { 0x10, 0 };
    if (!memcmp(e + 4, "mp4a", 4)) {
        a.codec = MP4_AUDIO_AAC;
        const uint8_t *es = child(e + 36, el - 36, "esds", &l);
        /* the DecoderSpecificInfo (tag 5, one-byte length as written here) */
        for (size_t i = 12; es && i + 2 < l; ++i)
            if (es[i] == 0x05 && es[i + 1] >= 1 && i + 2 + es[i + 1] <= l) {
                asc[0] = es[i + 2];
                break;
            }
        a.config = asc;
        a.config_len = 2;
    } else if (!memcmp(e + 4, "Opus", 4)) {
        a.codec = MP4_AUDIO_OPUS;
    } else if (!memcmp(e + 4, "alaw", 4)) {
        a.codec = MP4_AUDIO_ALAW;
    } else if (!memcmp(e + 4, "ulaw", 4)) {
        a.codec = MP4_AUDIO_ULAW;
    }
    *codec = a.codec;
    if (mse && cap && mp4_audio_codec_string(&a, mse, cap) < 0) mse[0] = 0;
    return a.codec == MP4_AUDIO_NONE ? -1 : 0;
}

int mp4_init_audio_info(const uint8_t *init, size_t len, vg_audio_info_t *ai)
{
    memset(ai, 0, sizeof *ai);
    size_t tl, dl, l;
    const uint8_t *t = audio_trak_of(init, len, &tl);
    const uint8_t *mdia = t ? child(t + 8, tl - 8, "mdia", &dl) : NULL;
    if (!mdia) return -1;
    const uint8_t *mdhd = child(mdia + 8, dl - 8, "mdhd", &l);
    if (mdhd_rate(mdhd, l, &ai->rate) < 0) return -1;
    const uint8_t *b = mdia;
    size_t bl = dl;
    static const char *const path[] = { "minf", "stbl", "stsd" };
    for (size_t i = 0; i < 3 && b; ++i) b = child(b + 8, bl - 8, path[i], &bl);
    if (!b || bl < 16 + 36) return -1;
    const uint8_t *e = b + 16;
    size_t el = rd32(e);
    if (el > bl - 16 || el < 36) return -1;
    ai->channels = rd32(e + 24) >> 16;
    if (!memcmp(e + 4, "mp4a", 4)) {
        ai->codec = VG_AUDIO_AAC;
        /* the DecoderSpecificInfo (tag 5, one-byte length as written here):
         * the whole AudioSpecificConfig, which the decoder needs */
        const uint8_t *es = child(e + 36, el - 36, "esds", &l);
        for (size_t i = 12; es && i + 2 < l; ++i)
            if (es[i] == 0x05 && es[i + 1] >= 1 && es[i + 1] <= VG_AUDIO_CONFIG_MAX && i + 2 + es[i + 1] <= l) {
                memcpy(ai->config, es + i + 2, es[i + 1]);
                ai->config_len = es[i + 1];
                break;
            }
        return ai->config_len ? 0 : -1;
    }
    if (!memcmp(e + 4, "Opus", 4)) ai->codec = VG_AUDIO_OPUS;
    else if (!memcmp(e + 4, "alaw", 4)) ai->codec = VG_AUDIO_PCMA;
    else if (!memcmp(e + 4, "ulaw", 4)) ai->codec = VG_AUDIO_PCMU;
    return ai->codec == VG_AUDIO_NONE ? -1 : 0;
}

int mp4_init_drop_audio(const uint8_t *init, size_t len, mp4_buf_t *out)
{
    size_t tl;
    const uint8_t *t = audio_trak_of(init, len, &tl);
    for (size_t at = 0; at + 8 <= len;) {
        uint32_t sz = rd32(init + at);
        if (sz < 8 || at + sz > len) return -1;
        if (memcmp(init + at + 4, "moov", 4)) {
            mp4_put(out, init + at, sz);
        } else {
            size_t box = mp4_box_open(out, "moov");
            for (size_t c = at + 8; c + 8 <= at + sz;) {
                uint32_t cs = rd32(init + c);
                if (cs < 8 || c + cs > at + sz) return -1;
                if (init + c == t) {
                    c += cs;
                    continue;
                }
                if (!memcmp(init + c + 4, "mvex", 4)) {
                    /* without track 2's trex */
                    size_t mv = mp4_box_open(out, "mvex");
                    for (size_t d = c + 8; d + 8 <= c + cs;) {
                        uint32_t ds = rd32(init + d);
                        if (ds < 8 || d + ds > c + cs) return -1;
                        if (!(!memcmp(init + d + 4, "trex", 4) && ds >= 16 && rd32(init + d + 12) == 2))
                            mp4_put(out, init + d, ds);
                        d += ds;
                    }
                    mp4_box_close(out, mv);
                } else {
                    mp4_put(out, init + c, cs);
                }
                c += cs;
            }
            mp4_box_close(out, box);
        }
        at += sz;
    }
    return out->err ? -1 : 0;
}

int mp4_init_codecs(const uint8_t *init, size_t len, char *out, size_t cap)
{
    int rc = mp4_init_video_codecs(init, len, out, cap);
    char a[24];
    mp4_acodec_t codec;
    unsigned rate;
    size_t n = strlen(out);
    if (rc == 0 && mp4_init_audio(init, len, &codec, &rate, a, sizeof a) == 0 && a[0] && n + 1 < cap)
        snprintf(out + n, cap - n, ",%s", a);
    return rc;
}

int mp4_init_video_codecs(const uint8_t *init, size_t len, char *out, size_t cap)
{
    static const char *const path[] = { "moov", "trak", "mdia", "minf", "stbl", "stsd" };
    const uint8_t *b = init;
    size_t bl = len;
    for (size_t i = 0; i < sizeof path / sizeof path[0]; ++i) {
        b = child(i ? b + 8 : b, i ? bl - 8 : bl, path[i], &bl);
        if (!b) return -1;
    }
    /* stsd: full box + entry_count, then the sample entry; its own
     * fields are 78 bytes before the codec's box. */
    if (bl < 16 + 86) return -1;
    const uint8_t *e = b + 16;
    size_t el = rd32(e);
    if (el > bl - 16 || el < 86) return -1;
    size_t cl;
    const uint8_t *c;
    if (!memcmp(e + 4, "avc1", 4) && (c = child(e + 86, el - 86, "avcC", &cl)) && cl >= 12) {
        snprintf(out, cap, "avc1.%02X%02X%02X", c[9], c[10], c[11]);
        return 0;
    }
    if (!memcmp(e + 4, "hvc1", 4) && (c = child(e + 86, el - 86, "hvcC", &cl)) && cl >= 8 + 13) {
        hvc1_string(c + 9, out, cap);
        return 0;
    }
    return -1;
}

/* The sample entry of a stored init segment (avc1 / hvc1), or NULL. */
static const uint8_t *sample_entry(const uint8_t *init, size_t len, size_t *elen)
{
    static const char *const path[] = { "moov", "trak", "mdia", "minf", "stbl", "stsd" };
    const uint8_t *b = init;
    size_t bl = len;
    for (size_t i = 0; i < sizeof path / sizeof path[0]; ++i) {
        b = child(i ? b + 8 : b, i ? bl - 8 : bl, path[i], &bl);
        if (!b) return NULL;
    }
    if (bl < 16 + 86) return NULL;
    const uint8_t *e = b + 16;
    size_t el = rd32(e);
    if (el > bl - 16 || el < 86) return NULL;
    *elen = el;
    return e;
}

int mp4_init_track(const uint8_t *init, size_t len, mp4_track_t *t)
{
    memset(t, 0, sizeof *t);
    size_t el, cl;
    const uint8_t *e = sample_entry(init, len, &el), *c;
    if (!e) return -1;
    t->width = (unsigned)(e[32] << 8 | e[33]);
    t->height = (unsigned)(e[34] << 8 | e[35]);
    if (!memcmp(e + 4, "avc1", 4) && (c = child(e + 86, el - 86, "avcC", &cl)) && cl >= 16) {
        /* version, profile, compatibility, level, length size; then the
         * SPSs and the PPSs, each a 16-bit length and the unit */
        size_t at = 13;
        for (int kind = 0; kind < 2; ++kind) {
            if (at >= cl) return -1;
            unsigned n = kind ? c[at] : c[at] & 0x1F;
            ++at;
            for (unsigned k = 0; k < n; ++k) {
                if (at + 2 > cl) return -1;
                size_t l = (size_t)(c[at] << 8 | c[at + 1]);
                if (at + 2 + l > cl) return -1;
                if (!k && t->n_ps == kind && l) {
                    t->ps[t->n_ps] = c + at + 2;
                    t->ps_len[t->n_ps++] = l;
                }
                at += 2 + l;
            }
        }
        t->codec = VG_CODEC_H264;
        return t->n_ps == 2 ? 0 : -1;
    }
    if (!memcmp(e + 4, "hvc1", 4) && (c = child(e + 86, el - 86, "hvcC", &cl)) && cl >= 8 + 23) {
        /* 22 bytes of configuration, then arrays of a type and its units */
        size_t at = 8 + 22;
        unsigned arrays = c[at++];
        static const uint8_t want[3] = { 32, 33, 34 };          /* VPS, SPS, PPS */
        for (unsigned a = 0; a < arrays; ++a) {
            if (at + 3 > cl) return -1;
            unsigned type = c[at] & 0x3F, n = (unsigned)(c[at + 1] << 8 | c[at + 2]);
            at += 3;
            for (unsigned k = 0; k < n; ++k) {
                if (at + 2 > cl) return -1;
                size_t l = (size_t)(c[at] << 8 | c[at + 1]);
                if (at + 2 + l > cl) return -1;
                for (int i = 0; i < 3; ++i)
                    if (type == want[i] && !k && !t->ps_len[i] && l) {
                        t->ps[i] = c + at + 2;
                        t->ps_len[i] = l;
                    }
                at += 2 + l;
            }
        }
        t->codec = VG_CODEC_H265;
        t->n_ps = 3;
        return t->ps_len[0] && t->ps_len[1] && t->ps_len[2] ? 0 : -1;
    }
    return -1;
}

/* Copy box `b` (`len` bytes) into `o`, adding the edit list to a trak and
 * the movie's duration to mvex. */
static void copy_edit(mp4_buf_t *o, const uint8_t *b, size_t len, int64_t media, uint64_t dur_ms)
{
    int trak = !memcmp(b + 4, "trak", 4), mvex = !memcmp(b + 4, "mvex", 4), moov = !memcmp(b + 4, "moov", 4);
    if (!trak && !mvex && !moov) {
        size_t at = o->len;
        mp4_put(o, b, len);
        /* The movie's and the track's duration too (version 0 boxes, as
         * mp4_init writes them): a browser playing the file takes it from
         * there, not from mehd or the edit list. */
        if (!o->err && dur_ms && dur_ms <= 0xFFFFFFFFu && b[8] == 0) {
            size_t f = !memcmp(b + 4, "mvhd", 4) && len >= 28 ? 24 : !memcmp(b + 4, "tkhd", 4) && len >= 32 ? 28 : 0;
            if (f) {
                o->p[at + f] = (uint8_t)(dur_ms >> 24);
                o->p[at + f + 1] = (uint8_t)(dur_ms >> 16);
                o->p[at + f + 2] = (uint8_t)(dur_ms >> 8);
                o->p[at + f + 3] = (uint8_t)dur_ms;
            }
        }
        return;
    }
    size_t at = o->len;
    mp4_put(o, b, 8);
    /* The edit's media time is in the track's own timescale: the video's
     * 90 kHz, the sound's its rate. */
    int64_t tmedia = media;
    size_t ml, hl;
    const uint8_t *mdia = trak ? child(b + 8, len - 8, "mdia", &ml) : NULL;
    const uint8_t *mdhd = mdia ? child(mdia + 8, ml - 8, "mdhd", &hl) : NULL;
    if (mdhd && hl >= 24) {
        uint32_t ts = rd32(mdhd + (mdhd[8] == 1 ? 28 : 20));
        if (ts && ts != MP4_TIMESCALE && media > 0) tmedia = media * (int64_t)ts / MP4_TIMESCALE;
    }
    if (mvex && dur_ms) {
        size_t box = mp4_full_box_open(o, "mehd", 1, 0);
        mp4_u64(o, dur_ms);
        mp4_box_close(o, box);
    }
    for (size_t c = 8; c + 8 <= len;) {
        uint32_t sz = rd32(b + c);
        if (sz < 8 || c + sz > len) break;
        if (mvex && !memcmp(b + c + 4, "mehd", 4)) {
            c += sz;
            continue;
        }
        if (trak && !memcmp(b + c + 4, "edts", 4)) {
            c += sz;
            continue;
        }
        copy_edit(o, b + c, sz, media, dur_ms);
        if (trak && !memcmp(b + c + 4, "tkhd", 4)) {
            size_t edts = mp4_box_open(o, "edts");
            size_t box = mp4_full_box_open(o, "elst", 1, 0);
            mp4_u32(o, 1);
            mp4_u64(o, dur_ms);
            mp4_u64(o, (uint64_t)tmedia);
            mp4_u16(o, 1);
            mp4_u16(o, 0);
            mp4_box_close(o, box);
            mp4_box_close(o, edts);
        }
        c += sz;
    }
    mp4_box_close(o, at);
}

int mp4_init_edit(const uint8_t *init, size_t len, int64_t elst_media, uint64_t dur_ms, mp4_buf_t *out)
{
    for (size_t at = 0; at + 8 <= len;) {
        uint32_t sz = rd32(init + at);
        if (sz < 8 || at + sz > len) return -1;
        copy_edit(out, init + at, sz, elst_media, dur_ms);
        at += sz;
    }
    return out->err ? -1 : 0;
}

/* ---- an ordinary file ---- */

void mp4_movie_ftyp(mp4_buf_t *b)
{
    size_t box = mp4_box_open(b, "ftyp");
    mp4_put(b, "isom", 4);
    mp4_u32(b, 0x200);
    mp4_put(b, "isomiso2mp41", 12);
    mp4_box_close(b, box);
}

int mp4_movie_index(const uint8_t *init, size_t len, uint32_t dur, const uint32_t *size, const uint64_t *off, uint32_t n,
                    mp4_buf_t *out)
{
    mp4_track_t t;
    mp4_buf_t one = { 0 };
    if (!n || mp4_init_track(init, len, &t) < 0 || mp4_init(&one, &t, -1, 0) < 0) {
        mp4_buf_free(&one);
        return -1;
    }
    /* mp4_init's moov, box by box: the containers entered, the durations
     * and the empty tables filled in, mvex (fragments follow) left out. */
    uint64_t ticks = (uint64_t)dur * n;
    size_t l, open[8], end[8];
    const uint8_t *moov = child(one.p, one.len, "moov", &l);
    int lv = 0, rc = moov ? 0 : -1;
    size_t at = moov ? (size_t)(moov - one.p) : 0;
    size_t stop = at + (moov ? l : 0);
    while (!rc && at < stop) {
        while (lv && at >= end[lv - 1]) mp4_box_close(out, open[--lv]);
        const uint8_t *b = one.p + at;
        uint32_t sz = at + 8 <= stop ? rd32(b) : 0;
        if (sz < 8 || at + sz > stop) {
            rc = -1;
            break;
        }
#define IS(x) (!memcmp(b + 4, (x), 4))
        if (IS("moov") || IS("trak") || IS("mdia") || IS("minf") || IS("stbl")) {
            if (lv == 8) {
                rc = -1;
                break;
            }
            open[lv] = mp4_box_open(out, (const char *)b + 4);
            end[lv++] = at + sz;
            at += 8;
            continue;
        }
        size_t from = out->len;
        if (IS("mvex")) {
            /* none */
        } else if (IS("stts")) {
            size_t box = mp4_full_box_open(out, "stts", 0, 0);
            mp4_u32(out, 1);
            mp4_u32(out, n);
            mp4_u32(out, dur);
            mp4_box_close(out, box);
        } else if (IS("stsc")) {
            size_t box = mp4_full_box_open(out, "stsc", 0, 0);  /* a chunk each */
            mp4_u32(out, 1);
            mp4_u32(out, 1);
            mp4_u32(out, 1);
            mp4_u32(out, 1);
            mp4_box_close(out, box);
        } else if (IS("stsz")) {
            size_t box = mp4_full_box_open(out, "stsz", 0, 0);
            mp4_u32(out, 0);
            mp4_u32(out, n);
            for (uint32_t i = 0; i < n; ++i) mp4_u32(out, size[i]);
            mp4_box_close(out, box);
        } else if (IS("stco")) {
            int wide = off[n - 1] > UINT32_MAX;
            size_t box = mp4_full_box_open(out, wide ? "co64" : "stco", 0, 0);
            mp4_u32(out, n);
            for (uint32_t i = 0; i < n; ++i) {
                if (wide) mp4_u64(out, off[i]);
                else mp4_u32(out, (uint32_t)off[i]);
            }
            mp4_box_close(out, box);
        } else {
            mp4_put(out, b, sz);
            size_t f = IS("mvhd") || IS("mdhd") ? 24 : IS("tkhd") ? 28 : 0;
            if (f && !out->err) {
                uint64_t d = IS("mdhd") ? ticks : ticks * 1000 / MP4_TIMESCALE;
                uint8_t *q = out->p + from + f;
                uint32_t v = d > UINT32_MAX ? UINT32_MAX : (uint32_t)d;
                q[0] = (uint8_t)(v >> 24);
                q[1] = (uint8_t)(v >> 16);
                q[2] = (uint8_t)(v >> 8);
                q[3] = (uint8_t)v;
            }
        }
#undef IS
        at += sz;
    }
    while (lv) mp4_box_close(out, open[--lv]);
    mp4_buf_free(&one);
    return rc || out->err ? -1 : 0;
}

/* ---- fragments ---- */

size_t mp4_moof_size(uint32_t n, int with_cts)
{
    return 88 + (size_t)n * (with_cts ? 16 : 12);
}

static uint8_t *w32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
    return p + 4;
}

static uint8_t *hdr(uint8_t *p, uint32_t size, const char *type)
{
    p = w32(p, size);
    memcpy(p, type, 4);
    return p + 4;
}

/* A traf at p: track `id`, its trun's data offset `doff`. */
static uint8_t *traf(uint8_t *p, uint32_t id, uint64_t tfdt, const mp4_sample_t *s, uint32_t n, int with_cts,
                     int audio, uint32_t doff)
{
    size_t stride = audio ? 8 : with_cts ? 16 : 12;
    p = hdr(p, (uint32_t)(8 + 16 + 20 + 20 + (size_t)n * stride), "traf");
    p = hdr(p, 16, "tfhd");
    p = w32(p, 0x020000);                               /* default-base-is-moof */
    p = w32(p, id);                                     /* track_ID */
    p = hdr(p, 20, "tfdt");
    p = w32(p, 1u << 24);                               /* version 1: 64-bit time */
    p = w32(p, (uint32_t)(tfdt >> 32));
    p = w32(p, (uint32_t)tfdt);
    /* Audio: durations and sizes, every frame a sync sample (trex). */
    uint32_t flags = audio ? 0x000001 | 0x000100 | 0x000200
                           : 0x000001 | 0x000100 | 0x000200 | 0x000400 | (with_cts ? 0x000800 : 0);
    p = hdr(p, (uint32_t)(20 + (size_t)n * stride), "trun");
    /* Version 1: signed composition offsets (a B-frame may show before
     * its decode time once the decode times are packed). */
    p = w32(p, (with_cts && !audio ? 1u << 24 : 0) | flags);
    p = w32(p, n);
    p = w32(p, doff);
    for (uint32_t i = 0; i < n; ++i) {
        p = w32(p, s[i].dur);
        p = w32(p, s[i].size);
        if (audio) continue;
        p = w32(p, s[i].flags);
        if (with_cts) p = w32(p, (uint32_t)s[i].cts);
    }
    return p;
}

size_t mp4_moof_size_av(uint32_t n, int with_cts, uint32_t na)
{
    return mp4_moof_size(n, with_cts) + (na ? 64 + (size_t)na * 8 : 0);
}

void mp4_moof_build_av(uint8_t *out, uint32_t seq, uint64_t tfdt, const mp4_sample_t *s, uint32_t n, int with_cts,
                       uint64_t atfdt, const mp4_sample_t *as, uint32_t na)
{
    uint32_t size = (uint32_t)mp4_moof_size_av(n, with_cts, na);
    uint8_t *p = hdr(out, size, "moof");
    p = hdr(p, 16, "mfhd");
    p = w32(p, 0);
    p = w32(p, seq);
    p = traf(p, 1, tfdt, s, n, with_cts, 0, size + 8);  /* data_offset: past the mdat header */
    if (na) {
        uint32_t vbytes = 0;
        for (uint32_t i = 0; i < n; ++i) vbytes += s[i].size;
        traf(p, 2, atfdt, as, na, 0, 1, size + 8 + vbytes);
    }
}

void mp4_moof_build(uint8_t *out, uint32_t seq, uint64_t tfdt, const mp4_sample_t *s, uint32_t n, int with_cts)
{
    mp4_moof_build_av(out, seq, tfdt, s, n, with_cts, 0, NULL, 0);
}

static uint32_t r32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

/* Per-sample field count and the offset of the first sample in a trun. */
static void trun_layout(uint32_t flags, size_t *first, size_t *stride)
{
    size_t off = 16;                                    /* header, version/flags, sample_count */
    if (flags & 0x000001) off += 4;
    if (flags & 0x000004) off += 4;
    *first = off;
    *stride = 4 * (size_t)(!!(flags & 0x100) + !!(flags & 0x200) + !!(flags & 0x400) + !!(flags & 0x800));
}

/* One traf: its track, tfdt (and where), trun. 0, or -1. */
static int traf_parse(const uint8_t *moof, size_t at, size_t bs, uint32_t *id, uint64_t *tfdt, size_t *tfdt_at,
                      int *v1, uint32_t *n, uint32_t *doff, size_t *trun_at)
{
    int have_tfhd = 0, have_tfdt = 0, have_trun = 0;
    for (size_t t = at + 8; t + 8 <= at + bs;) {
        uint32_t ts = r32(moof + t);
        if (ts < 8 || t + ts > at + bs) return -1;
        const uint8_t *b = moof + t;
        if (!memcmp(b + 4, "tfhd", 4)) {
            if (ts < 16 || !(r32(b + 8) & 0x020000)) return -1;
            *id = r32(b + 12);
            have_tfhd = 1;
        } else if (!memcmp(b + 4, "tfdt", 4) && ts >= 16) {
            *v1 = b[8] == 1;
            if (*v1 && ts < 20) return -1;
            *tfdt = *v1 ? (uint64_t)r32(b + 12) << 32 | r32(b + 16) : r32(b + 12);
            *tfdt_at = t + 12;
            have_tfdt = 1;
        } else if (!memcmp(b + 4, "trun", 4) && ts >= 16) {
            if (have_trun) return -1;
            uint32_t fl = r32(b + 8) & 0xFFFFFF;
            size_t first, stride;
            trun_layout(fl, &first, &stride);
            *n = r32(b + 12);
            if (!(fl & 0x000001) || !(fl & 0x100) || !(fl & 0x200) || first + (size_t)*n * stride > ts) return -1;
            *doff = r32(b + 16);
            *trun_at = t;
            have_trun = 1;
        }
        t += ts;
    }
    return have_tfhd && have_tfdt && have_trun ? 0 : -1;
}

int mp4_moof_parse(const uint8_t *moof, size_t len, mp4_moof_t *m)
{
    memset(m, 0, sizeof *m);
    if (len < 8 || memcmp(moof + 4, "moof", 4)) return -1;
    uint32_t size = r32(moof);
    if (size < 8 || size > len) return -1;
    int have_mfhd = 0, have_video = 0, have_audio = 0;
    for (size_t at = 8; at + 8 <= size;) {
        uint32_t bs = r32(moof + at);
        if (bs < 8 || at + bs > size) return -1;
        if (!memcmp(moof + at + 4, "mfhd", 4) && bs >= 16) {
            m->seq = r32(moof + at + 12);
            m->seq_at = at + 12;
            have_mfhd = 1;
        } else if (!memcmp(moof + at + 4, "traf", 4)) {
            uint32_t id = 0, n = 0, doff = 0;
            uint64_t tfdt = 0;
            size_t tfdt_at = 0, trun_at = 0;
            int v1 = 0;
            if (traf_parse(moof, at, bs, &id, &tfdt, &tfdt_at, &v1, &n, &doff, &trun_at) < 0) return -1;
            if (id == 1 && !have_video) {
                have_video = 1;
                m->tfdt = tfdt;
                m->tfdt_at = tfdt_at;
                m->tfdt_v1 = v1;
                m->n = n;
                m->data_offset = doff;
                m->trun_at = trun_at;
            } else if (id == 2 && !have_audio) {
                have_audio = 1;
                m->a_tfdt = tfdt;
                m->a_tfdt_at = tfdt_at;
                m->a_tfdt_v1 = v1;
                m->a_n = n;
                m->a_data_offset = doff;
                m->a_trun_at = trun_at;
                m->a_traf_at = at;
            } else {
                return -1;                              /* a track this format has not */
            }
        }
        at += bs;
    }
    if (!have_mfhd || !have_video) return -1;
    for (uint32_t i = 0; i < m->n; ++i) {
        mp4_sample_t s;
        mp4_moof_sample(moof, m, i, &s);
        m->data_size += s.size;
        m->dur += s.dur;
        if (!i) m->first_flags = s.flags;
    }
    for (uint32_t i = 0; i < m->a_n; ++i) {
        mp4_sample_t s;
        mp4_moof_audio_sample(moof, m, i, &s);
        m->a_data_size += s.size;
        m->a_dur += s.dur;
    }
    return 0;
}

static void trun_sample(const uint8_t *b, uint32_t i, mp4_sample_t *s)
{
    uint32_t fl = r32(b + 8) & 0xFFFFFF;
    size_t first, stride;
    trun_layout(fl, &first, &stride);
    const uint8_t *p = b + first + (size_t)i * stride;
    memset(s, 0, sizeof *s);
    if (fl & 0x100) { s->dur = r32(p); p += 4; }
    if (fl & 0x200) { s->size = r32(p); p += 4; }
    if (fl & 0x400) { s->flags = r32(p); p += 4; }
    else s->flags = i == 0 && (fl & 0x004) ? r32(b + 20) : 0;
    if (fl & 0x800) s->cts = (int32_t)r32(p);
}

void mp4_moof_sample(const uint8_t *moof, const mp4_moof_t *m, uint32_t i, mp4_sample_t *s)
{
    trun_sample(moof + m->trun_at, i, s);
}

void mp4_moof_audio_sample(const uint8_t *moof, const mp4_moof_t *m, uint32_t i, mp4_sample_t *s)
{
    trun_sample(moof + m->a_trun_at, i, s);
}

static void put_tfdt(uint8_t *moof, size_t at, int v1, uint64_t tfdt)
{
    if (v1) {
        w32(moof + at, (uint32_t)(tfdt >> 32));
        w32(moof + at + 4, (uint32_t)tfdt);
    } else {
        w32(moof + at, (uint32_t)tfdt);
    }
}

void mp4_moof_patch_av(uint8_t *moof, const mp4_moof_t *m, uint32_t seq, uint64_t tfdt, uint64_t atfdt)
{
    w32(moof + m->seq_at, seq);
    put_tfdt(moof, m->tfdt_at, m->tfdt_v1, tfdt);
    if (m->a_n) put_tfdt(moof, m->a_tfdt_at, m->a_tfdt_v1, atfdt);
}

void mp4_moof_hide_audio(uint8_t *moof, const mp4_moof_t *m)
{
    if (m->a_traf_at) memcpy(moof + m->a_traf_at + 4, "free", 4);
}

void mp4_moof_patch(uint8_t *moof, const mp4_moof_t *m, uint32_t seq, uint64_t tfdt)
{
    w32(moof + m->seq_at, seq);
    put_tfdt(moof, m->tfdt_at, m->tfdt_v1, tfdt);
}
