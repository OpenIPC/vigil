/* SPDX-License-Identifier: GPL-3.0-or-later */
/* audio_fmt.c — the cameras' sound on the wire (see audio_fmt.h). */
#include <stdio.h>
#include <string.h>

#include "audio_fmt.h"

const char *audio_codec_name(vg_acodec_t c)
{
    switch (c) {
    case VG_AUDIO_PCMA: return "G.711A";
    case VG_AUDIO_PCMU: return "G.711U";
    case VG_AUDIO_AAC:  return "AAC";
    case VG_AUDIO_OPUS: return "Opus";
    default:            return "";
    }
}

void audio_info_text(const vg_audio_info_t *ai, char *out, size_t cap)
{
    if (!ai || ai->codec == VG_AUDIO_NONE) {
        snprintf(out, cap, "none");
        return;
    }
    snprintf(out, cap, "%s %u Hz %s", audio_codec_name(ai->codec), ai->rate,
             ai->channels == 1 ? "mono" : ai->channels == 2 ? "stereo" : "multichannel");
}

int audio_info_same(const vg_audio_info_t *a, const vg_audio_info_t *b)
{
    return a->codec == b->codec && a->rate == b->rate && a->channels == b->channels &&
           a->config_len == b->config_len && !memcmp(a->config, b->config, a->config_len);
}

/* ---- AAC ------------------------------------------------------------------ */

static const unsigned AAC_RATES[13] = { 96000, 88200, 64000, 48000, 44100, 32000, 24000,
                                        22050, 16000, 12000, 11025, 8000,  7350 };

int aac_rate_index(unsigned rate)
{
    for (int i = 0; i < 13; ++i)
        if (AAC_RATES[i] == rate) return i;
    return -1;
}

typedef struct {
    const uint8_t *p;
    size_t         bits, pos;
} bits_t;

static unsigned getbits(bits_t *b, unsigned n)
{
    unsigned v = 0;
    while (n--) {
        v <<= 1;
        if (b->pos < b->bits) v |= (b->p[b->pos >> 3] >> (7 - (b->pos & 7))) & 1u;
        ++b->pos;
    }
    return v;
}

static unsigned asc_aot(bits_t *b)
{
    unsigned aot = getbits(b, 5);
    return aot == 31 ? 32 + getbits(b, 6) : aot;
}

static unsigned asc_rate(bits_t *b)
{
    unsigned i = getbits(b, 4);
    return i == 15 ? getbits(b, 24) : i < 13 ? AAC_RATES[i] : 0;
}

int aac_asc_parse(const uint8_t *p, size_t len, aac_asc_t *out)
{
    if (!p || len < 2) return -1;
    bits_t b = { p, len * 8, 0 };
    memset(out, 0, sizeof *out);
    out->aot = asc_aot(&b);
    out->rate = asc_rate(&b);
    out->channels = getbits(&b, 4);
    unsigned aot = out->aot;
    if (aot == 5 || aot == 29) {           /* explicit SBR/PS: the core follows */
        asc_rate(&b);
        aot = asc_aot(&b);
    }
    out->frame_len = 1024;
    /* GASpecificConfig: frameLengthFlag first */
    if (aot == 1 || aot == 2 || aot == 3 || aot == 4 || aot == 6 || aot == 7 || (aot >= 17 && aot <= 23))
        out->frame_len = getbits(&b, 1) ? 960 : 1024;
    if (b.pos > b.bits || !out->rate || out->channels > 7 || out->aot == 0) return -1;
    if (out->channels == 7) out->channels = 8;  /* configuration 7 is 7.1 */
    return 0;
}

int aac_asc_make(unsigned aot, unsigned rate, unsigned channels, uint8_t out[2])
{
    int fi = aac_rate_index(rate);
    if (fi < 0 || aot == 0 || aot > 30 || channels < 1 || channels > 7) return -1;
    unsigned v = aot << 11 | (unsigned)fi << 7 | channels << 3;
    out[0] = (uint8_t)(v >> 8);
    out[1] = (uint8_t)v;
    return 2;
}

int adts_parse(const uint8_t *p, size_t len, size_t *hdr_len, size_t *frame_len, uint8_t asc[2])
{
    if (len < 7 || p[0] != 0xFF || (p[1] & 0xF6) != 0xF0) return -1;
    unsigned profile = p[2] >> 6, fi = (p[2] >> 2) & 15, ch = (p[2] & 1u) << 2 | p[3] >> 6;
    size_t fl = ((size_t)(p[3] & 3) << 11) | (size_t)p[4] << 3 | p[5] >> 5;
    unsigned blocks = p[6] & 3;
    size_t hl = (p[1] & 1) ? 7 : 9;
    if (fi >= 13 || ch == 0 || blocks != 0 || fl < hl) return -1;
    *hdr_len = hl;
    *frame_len = fl;
    return aac_asc_make(profile + 1, AAC_RATES[fi], ch, asc) < 0 ? -1 : 0;
}

int adts_make(const vg_audio_info_t *ai, size_t au_len, uint8_t out[7])
{
    aac_asc_t a;
    if (aac_asc_parse(ai->config, ai->config_len, &a) < 0) return -1;
    int fi = aac_rate_index(a.rate);
    unsigned aot = a.aot == 5 || a.aot == 29 ? 2 : a.aot;     /* SBR/PS: signalled implicitly */
    size_t fl = au_len + 7;
    if (fi < 0 || aot < 1 || aot > 4 || a.channels < 1 || a.channels > 7 || fl > 0x1FFF) return -1;
    out[0] = 0xFF;
    out[1] = 0xF1;
    out[2] = (uint8_t)((aot - 1) << 6 | (unsigned)fi << 2 | a.channels >> 2);
    out[3] = (uint8_t)((a.channels & 3) << 6 | fl >> 11);
    out[4] = (uint8_t)(fl >> 3);
    out[5] = (uint8_t)((fl & 7) << 5 | 0x1F);
    out[6] = 0xFC;
    return 7;
}

unsigned aac_au_samples(const vg_audio_info_t *ai)
{
    aac_asc_t a;
    if (aac_asc_parse(ai->config, ai->config_len, &a) < 0) return 1024;
    unsigned n = a.frame_len;
    /* HE-AAC given at its output rate: an access unit is twice as long there. */
    if (ai->rate && a.rate && ai->rate == 2 * a.rate) n *= 2;
    return n;
}

/* ---- Opus ------------------------------------------------------------------ */

unsigned opus_packet_samples(const uint8_t *p, size_t len)
{
    if (!p || len < 1) return 0;
    unsigned config = p[0] >> 3, per;
    if (config < 12) per = (unsigned[]){ 480, 960, 1920, 2880 }[config & 3];       /* SILK */
    else if (config < 16) per = (config & 1) ? 960 : 480;                         /* hybrid */
    else per = (unsigned[]){ 120, 240, 480, 960 }[config & 3];                    /* CELT */
    unsigned frames;
    switch (p[0] & 3) {
    case 0: frames = 1; break;
    case 1:
    case 2: frames = 2; break;
    default:
        if (len < 2) return 0;
        frames = p[1] & 0x3F;
        break;
    }
    unsigned n = per * frames;
    return frames && n <= 5760 ? n : 0;     /* at most 120 ms a packet */
}

int opus_packet_stereo(const uint8_t *p, size_t len)
{
    return len >= 1 && (p[0] & 4) != 0;
}

/* ---- NETIP ------------------------------------------------------------------ */

/* The first row of a codec is what vigild sends. */
static const struct {
    uint8_t     code;
    vg_acodec_t codec;
} NETIP_CODECS[] = {
    { 0x0E, VG_AUDIO_PCMA },
    { 0x0A, VG_AUDIO_PCMU },
    { 0x16, VG_AUDIO_PCMU },
    { 0x1A, VG_AUDIO_AAC },
    { 0x30, VG_AUDIO_OPUS },               /* vigil's own: XM defines none */
};

/* Dahua's table, which XM's rate byte follows (2 = 8000 on every XM camera). */
static const unsigned NETIP_RATES[] = { 8000, 4000, 8000, 11025, 16000, 20000, 22050,
                                        32000, 44100, 48000, 96000, 192000, 64000 };

vg_acodec_t netip_audio_codec(uint8_t code)
{
    for (size_t i = 0; i < sizeof NETIP_CODECS / sizeof NETIP_CODECS[0]; ++i)
        if (NETIP_CODECS[i].code == code) return NETIP_CODECS[i].codec;
    return VG_AUDIO_NONE;
}

uint8_t netip_audio_code(vg_acodec_t c)
{
    for (size_t i = 0; i < sizeof NETIP_CODECS / sizeof NETIP_CODECS[0]; ++i)
        if (NETIP_CODECS[i].codec == c) return NETIP_CODECS[i].code;
    return 0;
}

unsigned netip_audio_rate(uint8_t code)
{
    return code < sizeof NETIP_RATES / sizeof NETIP_RATES[0] ? NETIP_RATES[code] : 0;
}

uint8_t netip_audio_rate_code(unsigned rate)
{
    for (uint8_t i = 1; i < sizeof NETIP_RATES / sizeof NETIP_RATES[0]; ++i)
        if (NETIP_RATES[i] == rate) return i;
    return 0;
}

void audio_out_pick_check(unsigned *rate, unsigned *channels)
{
    if (*rate < 8000 || *rate > 192000 || *channels < 1 || *channels > 2) {
        *rate = 48000;
        *channels = 2;
    }
}
