/* SPDX-License-Identifier: GPL-3.0-or-later */
/* audio_enc.c — G.711 compression (see audio_enc.h), the segment search
 * of Sun's public g711.c, which every G.711 implementation follows. */
#include "audio_enc.h"

/* The top of each segment: A-law on 13-bit samples, µ-law on 14-bit. */
static const int16_t ALAW_END[8] = { 0x1F, 0x3F, 0x7F, 0xFF, 0x1FF, 0x3FF, 0x7FF, 0xFFF };
static const int16_t ULAW_END[8] = { 0x3F, 0x7F, 0xFF, 0x1FF, 0x3FF, 0x7FF, 0xFFF, 0x1FFF };

static int segment(int v, const int16_t end[8])
{
    for (int i = 0; i < 8; ++i)
        if (v <= end[i]) return i;
    return 8;
}

uint8_t g711_alaw_enc(int16_t pcm)
{
    int v = pcm >> 3, mask;
    if (v >= 0) {
        mask = 0xD5;
    } else {
        mask = 0x55;
        v = -v - 1;
    }
    int seg = segment(v, ALAW_END);
    if (seg >= 8) return (uint8_t)(0x7F ^ mask);
    int a = seg << 4 | ((seg < 2 ? v >> 1 : v >> seg) & 0x0F);
    return (uint8_t)(a ^ mask);
}

uint8_t g711_ulaw_enc(int16_t pcm)
{
    int v = pcm >> 2, mask;
    if (v < 0) {
        v = -v;
        mask = 0x7F;
    } else {
        mask = 0xFF;
    }
    if (v > 8159) v = 8159;             /* the clip of 14-bit µ-law */
    v += 0x21;                          /* the bias, 0x84 >> 2 */
    int seg = segment(v, ULAW_END);
    if (seg >= 8) return (uint8_t)(0x7F ^ mask);
    int u = seg << 4 | ((v >> (seg + 1)) & 0x0F);
    return (uint8_t)(u ^ mask);
}

int g711_encode(vg_acodec_t codec, const int16_t *pcm, size_t n, uint8_t *out)
{
    if (codec == VG_AUDIO_PCMA) {
        for (size_t i = 0; i < n; ++i) out[i] = g711_alaw_enc(pcm[i]);
        return 0;
    }
    if (codec == VG_AUDIO_PCMU) {
        for (size_t i = 0; i < n; ++i) out[i] = g711_ulaw_enc(pcm[i]);
        return 0;
    }
    return -1;
}
