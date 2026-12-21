/* SPDX-License-Identifier: GPL-3.0-or-later */
/* resample.h — 16-bit PCM from a camera's rate to the output's (HDMI
 * takes 32, 44.1 or 48 kHz; cameras send 8 or 16 kHz, AAC and Opus more).
 *
 * A polyphase windowed-sinc filter for the ratio out/in reduced to L/M:
 * L phases of RESAMPLE_TAPS taps each, cut off a little below the lower
 * rate's Nyquist frequency (Kaiser window, about 70 dB stop band), in
 * float. 8 kHz to 48 kHz is L = 6, M = 1: 24 multiplies an output
 * sample; 48 kHz to 8 kHz, L = 1, M = 6, 144 (RESAMPLE_TAPS_MAX). Mono or stereo in; mono comes out on both channels when asked
 * for two.
 */
#ifndef RESAMPLE_H
#define RESAMPLE_H

#include <stddef.h>
#include <stdint.h>

#define RESAMPLE_TAPS 24
/* Down by a factor (M/L above 1) the taps grow with it, to this many:
 * 48 kHz to 8 kHz is 144 a sample out. */
#define RESAMPLE_TAPS_MAX 192

typedef struct resampler resampler_t;

/* in_ch 1 or 2, out_ch 1 or 2. NULL for a ratio it cannot reduce to L
 * below 1024 phases, or no memory. */
resampler_t *resample_new(unsigned in_rate, unsigned out_rate, unsigned in_ch, unsigned out_ch);
void         resample_free(resampler_t *r);

/* `n` frames in, the frames out written to `out` (out_ch interleaved),
 * at most `cap` frames; what does not fit is lost. */
size_t resample_run(resampler_t *r, const int16_t *in, size_t n, int16_t *out, size_t cap);

/* The frames `n` input frames make, at most (for the caller's buffer). */
size_t resample_out_max(const resampler_t *r, size_t n);

#endif /* RESAMPLE_H */
