/* SPDX-License-Identifier: GPL-3.0-or-later */
/* audio_dec.c — a camera's sound to 16-bit PCM (see audio_dec.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio_dec.h"

#ifdef VIGIL_HAVE_FAAD2
#include <neaacdec.h>
#endif
#ifdef VIGIL_HAVE_OPUS
#include <opus/opus.h>
#endif

struct audio_dec {
    vg_audio_info_t ai;
#ifdef VIGIL_HAVE_FAAD2
    NeAACDecHandle aac;
#endif
#ifdef VIGIL_HAVE_OPUS
    OpusDecoder *opus;
#endif
};

/* ITU-T G.711 expansions, as every implementation since Sun's g711.c. */
int16_t g711_alaw(uint8_t v)
{
    v ^= 0x55;
    int t = (v & 0x0F) << 4, seg = (v & 0x70) >> 4;
    if (seg == 0) t += 8;
    else if (seg == 1) t += 0x108;
    else t = (t + 0x108) << (seg - 1);
    return (int16_t)((v & 0x80) ? t : -t);
}

int16_t g711_ulaw(uint8_t v)
{
    v = (uint8_t)~v;
    int t = ((v & 0x0F) << 3) + 0x84;
    t <<= (v & 0x70) >> 4;
    return (int16_t)((v & 0x80) ? 0x84 - t : t - 0x84);
}

static int16_t g_alaw[256], g_ulaw[256];
static int     g_tables;

int audio_dec_available(vg_acodec_t c)
{
    switch (c) {
    case VG_AUDIO_PCMA:
    case VG_AUDIO_PCMU: return 1;
#ifdef VIGIL_HAVE_FAAD2
    case VG_AUDIO_AAC: return 1;
#endif
#ifdef VIGIL_HAVE_OPUS
    case VG_AUDIO_OPUS: return 1;
#endif
    default: return 0;
    }
}

void audio_dec_describe(char *out, size_t cap)
{
    int n = snprintf(out, cap, "G.711");
#ifdef VIGIL_HAVE_FAAD2
    char *id = NULL, *copy = NULL;
    NeAACDecGetVersion(&id, &copy);
    if (n > 0 && (size_t)n < cap) n += snprintf(out + n, cap - (size_t)n, ", AAC (faad2 %s)", id ? id : "?");
#endif
#ifdef VIGIL_HAVE_OPUS
    if (n > 0 && (size_t)n < cap) n += snprintf(out + n, cap - (size_t)n, ", Opus (%s)", opus_get_version_string());
#endif
    (void)n;
}

audio_dec_t *audio_dec_open(const vg_audio_info_t *ai, char *err, size_t cap)
{
    if (!audio_dec_available(ai->codec)) {
        snprintf(err, cap, "this build has no %s decoder", ai->codec == VG_AUDIO_AAC ? "AAC (faad2)"
                                                           : ai->codec == VG_AUDIO_OPUS ? "Opus (libopus)" : "such");
        return NULL;
    }
    audio_dec_t *d = calloc(1, sizeof *d);
    if (!d) {
        snprintf(err, cap, "out of memory");
        return NULL;
    }
    d->ai = *ai;
    if (!g_tables) {
        for (int i = 0; i < 256; ++i) {
            g_alaw[i] = g711_alaw((uint8_t)i);
            g_ulaw[i] = g711_ulaw((uint8_t)i);
        }
        g_tables = 1;
    }
#ifdef VIGIL_HAVE_FAAD2
    if (ai->codec == VG_AUDIO_AAC) {
        d->aac = NeAACDecOpen();
        NeAACDecConfigurationPtr c = d->aac ? NeAACDecGetCurrentConfiguration(d->aac) : NULL;
        if (c) {
            c->outputFormat = FAAD_FMT_16BIT;
            c->downMatrix = 1;              /* 5.1 to stereo */
            /* Plain AAC-LC at 16 kHz would otherwise come out at 32 kHz,
             * in case it hides SBR: twice the work for the resampler. */
            c->dontUpSampleImplicitSBR = 1;
            NeAACDecSetConfiguration(d->aac, c);
        }
        unsigned long rate = 0;
        unsigned char ch = 0;
        if (!c || NeAACDecInit2(d->aac, (unsigned char *)ai->config, (unsigned long)ai->config_len, &rate, &ch) < 0) {
            snprintf(err, cap, "faad2 refuses the AAC configuration");
            audio_dec_close(d);
            return NULL;
        }
    }
#endif
#ifdef VIGIL_HAVE_OPUS
    if (ai->codec == VG_AUDIO_OPUS) {
        int e = 0;
        d->opus = opus_decoder_create(48000, ai->channels > 1 ? 2 : 1, &e);
        if (!d->opus) {
            snprintf(err, cap, "libopus: %s", opus_strerror(e));
            audio_dec_close(d);
            return NULL;
        }
    }
#endif
    return d;
}

void audio_dec_close(audio_dec_t *d)
{
    if (!d) return;
#ifdef VIGIL_HAVE_FAAD2
    if (d->aac) NeAACDecClose(d->aac);
#endif
#ifdef VIGIL_HAVE_OPUS
    if (d->opus) opus_decoder_destroy(d->opus);
#endif
    free(d);
}

int audio_dec_frame(audio_dec_t *d, const uint8_t *frame, size_t len, int16_t *pcm, size_t cap, unsigned *rate,
                    unsigned *channels)
{
    switch (d->ai.codec) {
    case VG_AUDIO_PCMA:
    case VG_AUDIO_PCMU: {
        const int16_t *t = d->ai.codec == VG_AUDIO_PCMA ? g_alaw : g_ulaw;
        if (len > cap) len = cap;
        for (size_t i = 0; i < len; ++i) pcm[i] = t[frame[i]];
        *rate = d->ai.rate;
        *channels = d->ai.channels ? d->ai.channels : 1;
        return (int)(len / *channels);
    }
#ifdef VIGIL_HAVE_FAAD2
    case VG_AUDIO_AAC: {
        NeAACDecFrameInfo fi;
        void *out = NeAACDecDecode(d->aac, &fi, (unsigned char *)frame, (unsigned long)len);
        if (fi.error) return -1;
        if (!out || !fi.samples || !fi.channels) return 0;
        size_t n = fi.samples < cap ? fi.samples : cap;
        memcpy(pcm, out, n * sizeof *pcm);
        *rate = (unsigned)fi.samplerate;
        *channels = fi.channels;
        return (int)(n / fi.channels);
    }
#endif
#ifdef VIGIL_HAVE_OPUS
    case VG_AUDIO_OPUS: {
        int ch = d->ai.channels > 1 ? 2 : 1;
        int n = opus_decode(d->opus, frame, (opus_int32)len, pcm, (int)(cap / (size_t)ch), 0);
        if (n < 0) return -1;
        *rate = 48000;
        *channels = (unsigned)ch;
        return n;
    }
#endif
    default:
        (void)frame;
        (void)len;
        (void)pcm;
        (void)cap;
        (void)rate;
        (void)channels;
        return -1;
    }
}
