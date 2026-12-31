/* SPDX-License-Identifier: GPL-3.0-or-later */
/* mp4.h — the few ISO BMFF (MP4) boxes the recording store writes and reads.
 *
 * Fragmented MP4 with one video track and at most one audio track
 * (docs/recording.md): an init
 * segment (ftyp + moov: H.264 'avc1' with 'avcC', H.265 'hvc1' with
 * 'hvcC', timescale 90 kHz, an empty sample table and 'mvex'), then
 * fragments, each a 'moof' (mfhd, traf: tfhd with default-base-is-moof,
 * tfdt version 1, trun with every sample's duration, size and flags, and
 * composition offsets when there are B-frames) and an 'mdat' of samples
 * whose NAL units carry 4-byte lengths instead of start codes. The
 * camera's sound, when recorded, is track 2 (AAC 'mp4a' with 'esds',
 * Opus 'Opus' with 'dOps', G.711 'alaw'/'ulaw'), its timescale its
 * sample rate, its frames in the same fragments: a second traf in the
 * moof, its samples after the video's in the mdat.
 * Hand-written: no muxer library, nothing allocated but the output.
 */
#ifndef MP4_H
#define MP4_H

#include <stddef.h>
#include <stdint.h>

#include "vg_types.h"

#define MP4_TIMESCALE 90000
#define MP4_SYNC      0x02000000u       /* sample flags: a sync sample (depends on nothing) */
#define MP4_NON_SYNC  0x01010000u       /* depends on others, not a sync sample */

/* A growing output buffer; `err` set once it could not grow. */
typedef struct {
    uint8_t *p;
    size_t   len, cap;
    int      err;
} mp4_buf_t;

void   mp4_buf_free(mp4_buf_t *b);
void   mp4_put(mp4_buf_t *b, const void *data, size_t len);
void   mp4_u8(mp4_buf_t *b, uint8_t v);
void   mp4_u16(mp4_buf_t *b, uint16_t v);
void   mp4_u32(mp4_buf_t *b, uint32_t v);
void   mp4_u64(mp4_buf_t *b, uint64_t v);
size_t mp4_box_open(mp4_buf_t *b, const char type[4]);
size_t mp4_full_box_open(mp4_buf_t *b, const char type[4], uint8_t version, uint32_t flags);
void   mp4_box_close(mp4_buf_t *b, size_t at);

/* The stream an init segment describes. Parameter sets without start
 * codes: H.264 SPS, PPS; H.265 VPS, SPS, PPS. */
typedef struct {
    vg_codec_t     codec;
    unsigned       width, height;
    int            n_ps;
    const uint8_t *ps[3];
    size_t         ps_len[3];
} mp4_track_t;

/* The decoder configuration box of `t` appended to `b`: 'avcC' (H.264)
 * or 'hvcC' (H.265), its record after its 8-byte header (what FLV's
 * sequence header carries). 0, or -1 when the parameter sets do not
 * parse. */
int mp4_config_box(mp4_buf_t *b, const mp4_track_t *t);

/* The camera's sound, as track 2. */
typedef enum { MP4_AUDIO_NONE = 0, MP4_AUDIO_AAC, MP4_AUDIO_OPUS, MP4_AUDIO_ALAW, MP4_AUDIO_ULAW } mp4_acodec_t;

typedef struct {
    mp4_acodec_t   codec;
    unsigned       rate;                /* samples a second: the track's timescale (Opus: 48000) */
    unsigned       channels;
    const uint8_t *config;              /* AAC: AudioSpecificConfig */
    size_t         config_len;
    unsigned       preskip;             /* Opus: samples to drop at the start (dOps PreSkip) */
} mp4_audio_t;

/* As mp4_init, with the audio track `a` (NULL or MP4_AUDIO_NONE: none).
 * The edit list, when there is one, is per track: `elst_media` is in
 * video ticks and goes into the audio track scaled to its timescale. */
int mp4_init_av(mp4_buf_t *b, const mp4_track_t *t, const mp4_audio_t *a, int64_t elst_media, uint64_t dur_ms);

/* The RFC 6381 codecs string of the audio track for MSE: "mp4a.40.2",
 * "opus"; -1 for G.711, which MSE does not take (a browser needs it
 * transcoded). */
int mp4_audio_codec_string(const mp4_audio_t *a, char *out, size_t cap);

/* ftyp + moov into `b`. With `elst_media` >= 0, an edit list starting the
 * presentation `elst_media` ticks into the media, `dur_ms` long (0: to
 * the end), and the movie's duration (mehd) said to be `dur_ms`.
 * Returns 0, or -1 when the parameter sets do not parse. */
int mp4_init(mp4_buf_t *b, const mp4_track_t *t, int64_t elst_media, uint64_t dur_ms);

/* The RFC 6381 codecs string for MSE: "avc1.640028", "hvc1.1.6.L93.B0". */
int mp4_codec_string(const mp4_track_t *t, char *out, size_t cap);

/* A stored init segment (ftyp + moov as mp4_init wrote it) with an edit
 * list added: the presentation starts `elst_media` ticks into the media
 * and lasts `dur_ms` (also the movie's duration: mehd, mvhd, tkhd). 0 or -1. */
int mp4_init_edit(const uint8_t *init, size_t len, int64_t elst_media, uint64_t dur_ms, mp4_buf_t *out);

/* An ordinary MP4 (not a fragmented one) of pictures that each stand
 * alone, its index last: mp4_movie_ftyp, then the pictures in mdat boxes
 * as they come, then mp4_movie_index: the stored init segment's video
 * track with the pictures' tables, `n` of them at `off` in the file, each
 * `dur` ticks. 0, or -1 (not an init of ours, no memory). */
void mp4_movie_ftyp(mp4_buf_t *b);
int  mp4_movie_index(const uint8_t *init, size_t len, uint32_t dur, const uint32_t *size, const uint64_t *off, uint32_t n,
                     mp4_buf_t *out);

/* The codecs string of a stored init segment (from its avcC / hvcC), and
 * its sound's after a comma when MSE takes it ("avc1.640028,mp4a.40.2");
 * the video's alone. */
int mp4_init_codecs(const uint8_t *init, size_t len, char *out, size_t cap);
int mp4_init_video_codecs(const uint8_t *init, size_t len, char *out, size_t cap);

/* The sound of a stored init segment: its codec, rate (the track's
 * timescale) and MSE codecs string ("" for G.711). 0, or -1: none. */
int mp4_init_audio(const uint8_t *init, size_t len, mp4_acodec_t *codec, unsigned *rate, char *mse, size_t cap);
/* ... as a decoder takes it (audio_dec.h): codec, rate, channels and,
 * for AAC, the whole AudioSpecificConfig. 0, or -1: none. */
int mp4_init_audio_info(const uint8_t *init, size_t len, vg_audio_info_t *ai);
/* The init segment without its audio track, for a player that cannot
 * take the sound (MSE and G.711): with mp4_moof_hide_audio on every
 * fragment. 0 or -1. */
int mp4_init_drop_audio(const uint8_t *init, size_t len, mp4_buf_t *out);

/* The stream a stored init segment describes: codec, the sample entry's
 * size, and its parameter sets (pointers into `init`, which must outlive
 * `t`), for a decoder fed from the recording. 0, or -1 when it is not one
 * mp4_init wrote. */
int mp4_init_track(const uint8_t *init, size_t len, mp4_track_t *t);

typedef struct {
    uint32_t size, dur, flags;
    int32_t  cts;                       /* composition offset, ticks */
} mp4_sample_t;

/* With audio: a moof of `n` video samples and `na` audio samples (a
 * second traf, track 2, its decode time `atfdt` in the audio timescale);
 * the mdat holds the video samples, then the audio ones. With na == 0 it
 * is the video-only moof. */
size_t mp4_moof_size_av(uint32_t n, int with_cts, uint32_t na);
void   mp4_moof_build_av(uint8_t *out, uint32_t seq, uint64_t tfdt, const mp4_sample_t *s, uint32_t n, int with_cts,
                         uint64_t atfdt, const mp4_sample_t *as, uint32_t na);

/* The size of a moof for n samples (with or without composition offsets). */
size_t mp4_moof_size(uint32_t n, int with_cts);
/* Write it to `out` (mp4_moof_size bytes); the samples follow in an mdat
 * right after it (its 8-byte header included in the data offset). */
void mp4_moof_build(uint8_t *out, uint32_t seq, uint64_t tfdt, const mp4_sample_t *s, uint32_t n, int with_cts);

typedef struct {
    uint32_t seq;
    uint64_t tfdt;
    uint32_t n;                         /* samples */
    uint64_t data_size, dur;            /* their sizes and durations, summed */
    uint32_t data_offset;               /* from the moof's start */
    uint32_t first_flags;
    size_t   seq_at, tfdt_at;           /* where the values are, for rewriting */
    int      tfdt_v1;
    size_t   trun_at;                   /* the trun box, for mp4_moof_sample */
    /* The audio traf (track 2), when the moof has one (a_n 0: none). */
    uint32_t a_n;
    uint64_t a_tfdt, a_data_size, a_dur;
    uint32_t a_data_offset;
    size_t   a_tfdt_at, a_trun_at, a_traf_at;
    int      a_tfdt_v1;
} mp4_moof_t;

/* Parse a moof box (`len` bytes from its start). 0, or -1 when it is not
 * one this file format writes (track 1, and maybe track 2's sound;
 * default-base-is-moof). The fields above are the video's. */
int mp4_moof_parse(const uint8_t *moof, size_t len, mp4_moof_t *m);
/* Sample i of a parsed moof; of its audio traf. */
void mp4_moof_sample(const uint8_t *moof, const mp4_moof_t *m, uint32_t i, mp4_sample_t *s);
void mp4_moof_audio_sample(const uint8_t *moof, const mp4_moof_t *m, uint32_t i, mp4_sample_t *s);
/* The audio traf of a parsed moof turned into a 'free' box of the same
 * size (players skip it; the sound's bytes stay in the mdat, unread), for
 * an init without the sound (mp4_init_drop_audio). */
void mp4_moof_hide_audio(uint8_t *moof, const mp4_moof_t *m);
/* Rewrite a parsed moof's sequence number and decode times in place: the
 * video's, and the audio traf's (`atfdt`, in its timescale) if it has one. */
void mp4_moof_patch_av(uint8_t *moof, const mp4_moof_t *m, uint32_t seq, uint64_t tfdt, uint64_t atfdt);
/* Rewrite a parsed moof's sequence number and decode time in place. */
void mp4_moof_patch(uint8_t *moof, const mp4_moof_t *m, uint32_t seq, uint64_t tfdt);

#endif /* MP4_H */
