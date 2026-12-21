/* SPDX-License-Identifier: GPL-3.0-or-later */
/* aac_enc.h — 16-bit PCM to AAC-LC, for a stream pushed to a service
 * that takes only AAC (YouTube, Twitch, Facebook: rtmp_push.h) when the
 * camera's sound is G.711 or Opus.
 *
 * The encoder is VisualOn's (vo-aacenc 0.1.3, Apache-2.0: the license
 * vigil's GPL-3.0-or-later takes), when vigild is built with it
 * (VIGIL_HAVE_VOAAC); NEON on 32-bit ARM. Without it a push sends
 * silence in place of the camera's sound (aac_silent).
 *
 * Raw access units out (no ADTS), 1024 samples each, with their
 * AudioSpecificConfig.
 */
#ifndef AAC_ENC_H
#define AAC_ENC_H

#include <stddef.h>
#include <stdint.h>

#define AAC_FRAME 1024                  /* samples per channel an access unit */

typedef struct aac_enc aac_enc_t;

/* Whether this build encodes AAC. */
int aac_enc_available(void);

/* An encoder of `channels` (1, 2) at `rate` (8000..48000) and `bitrate`
 * bits a second. NULL with `err`. */
aac_enc_t *aac_enc_open(unsigned rate, unsigned channels, unsigned bitrate, char *err, size_t cap);
void       aac_enc_close(aac_enc_t *e);

/* The stream's AudioSpecificConfig (2 bytes). */
void aac_enc_asc(const aac_enc_t *e, uint8_t asc[2]);

/* `frames` samples per channel (interleaved) in; `fn` called for each
 * access unit they complete, with the index of the first sample it
 * holds counted from the encoder's start (its time). 0, or -1 (the
 * encoder failed). */
typedef void (*aac_out_fn)(void *user, const uint8_t *au, size_t len, uint64_t first_sample);
int aac_enc_push(aac_enc_t *e, const int16_t *pcm, size_t frames, aac_out_fn fn, void *user);

/* One AAC-LC access unit of silence for `channels` (1 or 2): a single
 * (or a pair of) channel element with no spectral data, then END. Its
 * length, the bytes in *out (static); 0 for more channels. Any rate:
 * nothing in it depends on the rate. */
size_t aac_silent(unsigned channels, const uint8_t **out);

#endif /* AAC_ENC_H */
