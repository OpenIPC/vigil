/* SPDX-License-Identifier: GPL-3.0-or-later */
/* audio_enc.h — 16-bit PCM to what a camera's speaker takes: G.711
 * A-law and µ-law (ITU-T G.711), the one codec every camera with a
 * speaker accepts on its talk channel (XM's NETIP talk, ONVIF back
 * channels). The inverse of audio_dec.h's tables: a code decoded and
 * encoded again is the same code (µ-law's two zeros become one).
 */
#ifndef AUDIO_ENC_H
#define AUDIO_ENC_H

#include <stddef.h>
#include <stdint.h>

#include "vg_types.h"

uint8_t g711_alaw_enc(int16_t pcm);
uint8_t g711_ulaw_enc(int16_t pcm);

/* `n` samples into `n` bytes of `codec` (VG_AUDIO_PCMA or PCMU). 0, or -1
 * for another codec. */
int g711_encode(vg_acodec_t codec, const int16_t *pcm, size_t n, uint8_t *out);

#endif /* AUDIO_ENC_H */
