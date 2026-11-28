/* SPDX-License-Identifier: GPL-3.0-or-later */
/* audio_dec.h — a camera's sound to 16-bit PCM, for the HDMI output.
 *
 *   G.711 A-law, µ-law   tables (ITU-T G.711), always
 *   AAC                  faad2 (GPL-2.0-or-later), when vigild is built
 *                        with it (VIGIL_HAVE_FAAD2)
 *   Opus                 libopus (BSD), when built with it
 *                        (VIGIL_HAVE_OPUS)
 *
 * A codec the build has no decoder for is still received, recorded and
 * passed on by the servers; only the HDMI output cannot play it.
 */
#ifndef AUDIO_DEC_H
#define AUDIO_DEC_H

#include <stddef.h>
#include <stdint.h>

#include "vg_types.h"

/* The most samples (all channels) one frame decodes to: 120 ms of Opus at
 * 48 kHz in stereo; an AAC frame of 2048 samples in up to 8 channels. */
#define AUDIO_DEC_MAX_SAMPLES 16384

typedef struct audio_dec audio_dec_t;

/* Whether this build decodes `c`. */
int audio_dec_available(vg_acodec_t c);
/* "G.711 (tables), AAC (faad2 2.11.1), Opus (libopus 1.4)": what this
 * build decodes, for the log. */
void audio_dec_describe(char *out, size_t cap);

/* A decoder for the stream `ai`; NULL with `err` when the build has none
 * for it or it will not start. */
audio_dec_t *audio_dec_open(const vg_audio_info_t *ai, char *err, size_t cap);
void         audio_dec_close(audio_dec_t *d);

/* One frame into `pcm` (interleaved): the samples per channel, with *rate
 * and *channels; 0 when it gave none (a decoder's first frames), -1 when
 * the frame is broken. `cap` is pcm's size in samples (all channels). */
int audio_dec_frame(audio_dec_t *d, const uint8_t *frame, size_t len, int16_t *pcm, size_t cap, unsigned *rate,
                    unsigned *channels);

/* G.711 tables, exposed for tests. */
int16_t g711_alaw(uint8_t v);
int16_t g711_ulaw(uint8_t v);

#endif /* AUDIO_DEC_H */
