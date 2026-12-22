/* SPDX-License-Identifier: GPL-3.0-or-later */
/* audio_fmt.h — what the cameras' sound looks like on the wire: codec
 * names, AAC's AudioSpecificConfig and ADTS headers, an Opus packet's
 * length in samples, and the codec and rate codes of XM's NETIP audio
 * frames. Pure functions; no decoding here (audio_dec.h).
 */
#ifndef AUDIO_FMT_H
#define AUDIO_FMT_H

#include <stddef.h>
#include <stdint.h>

#include "vg_types.h"

/* "G.711A", "G.711U", "AAC", "Opus"; "" for none. */
const char *audio_codec_name(vg_acodec_t c);
/* "PCMA 8000 Hz mono" and the like, for the log and the status. */
void audio_info_text(const vg_audio_info_t *ai, char *out, size_t cap);
/* Same codec, rate, channels and configuration. */
int audio_info_same(const vg_audio_info_t *a, const vg_audio_info_t *b);

/* ---- AAC ------------------------------------------------------------------ */

typedef struct {
    unsigned aot;               /* audio object type: 2 LC, 5 SBR, 29 PS, ... */
    unsigned rate;              /* the core's sample rate */
    unsigned channels;          /* 0: given in the stream (a PCE) */
    unsigned frame_len;         /* samples an access unit at the core's rate: 1024 or 960 */
} aac_asc_t;

/* An AudioSpecificConfig (ISO 14496-3 1.6.2.1). 0, or -1 if it is not one. */
int aac_asc_parse(const uint8_t *p, size_t len, aac_asc_t *out);
/* The two-byte AudioSpecificConfig of AAC object `aot` at `rate`, `channels`
 * (1..7). Returns 2, or -1 for a rate the table has not. */
int aac_asc_make(unsigned aot, unsigned rate, unsigned channels, uint8_t out[2]);
/* The sampling-frequency index of `rate` (0..12), or -1. */
int aac_rate_index(unsigned rate);

/* An ADTS header at p: its length (7 or 9), the frame's whole length and
 * the AudioSpecificConfig it implies. 0, or -1 if p is no ADTS frame (or
 * one carrying several raw data blocks). */
int adts_parse(const uint8_t *p, size_t len, size_t *hdr_len, size_t *frame_len, uint8_t asc[2]);

/* An ADTS header (7 bytes, no CRC) for a raw access unit of `au_len`
 * bytes of the AAC stream `ai`. 7, or -1 when its configuration does not
 * fit ADTS (an object type above 4, a rate outside the table). */
int adts_make(const vg_audio_info_t *ai, size_t au_len, uint8_t out[7]);

/* The samples per channel of one AAC access unit at `ai`'s rate (1024 or
 * 960 at the core's; twice that where the rate given is the SBR's). */
unsigned aac_au_samples(const vg_audio_info_t *ai);

/* ---- Opus ------------------------------------------------------------------ */

/* The samples (at 48 kHz) of one Opus packet, from its TOC byte and frame
 * count (RFC 6716 3.1); 0 if it is malformed. */
unsigned opus_packet_samples(const uint8_t *p, size_t len);
/* Its TOC says stereo. */
int opus_packet_stereo(const uint8_t *p, size_t len);

/* ---- NETIP (XM) audio frames: 0x000001FA, u8 codec, u8 rate, u16 length ---- */

/* The codec of an XM audio frame's codec byte (VG_AUDIO_NONE: not one
 * vigil takes). XM and Dahua number them alike: 14 G.711A, 10 (and 22)
 * G.711U, 26 AAC (ADTS frames); 0x30 Opus is vigil's own. */
vg_acodec_t netip_audio_codec(uint8_t code);
/* The byte vigild's NETIP server sends for `c`; 0 if none. */
uint8_t netip_audio_code(vg_acodec_t c);
/* An XM audio frame's rate byte in Hz (2: 8000, 4: 16000, ...); 0 unknown. */
unsigned netip_audio_rate(uint8_t code);
/* ... and back; 0 if the table has not `rate`. */
uint8_t netip_audio_rate_code(unsigned rate);

/* hal_audio_pick's answer checked (audio_out.c): a rate of 8000..192000
 * and 1 or 2 channels, else 48 kHz stereo, the core's default. */
void audio_out_pick_check(unsigned *rate, unsigned *channels);

#endif /* AUDIO_FMT_H */
