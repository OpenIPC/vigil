/* SPDX-License-Identifier: GPL-3.0-or-later */
/* nvt_audio_pcm.h — the pure parts of the Novatek sound (nvt_audio.c):
 * the volume as a gain, the core's stereo as the outputs' mono, and the
 * playback devices as the kernel lists them. No HDAL here: the host
 * tests build it. */
#ifndef NVT_AUDIO_PCM_H
#define NVT_AUDIO_PCM_H

#include <stdint.h>

/* hal_audio_set_volume's 0..100 as a gain, 1.0 = 32768: 0 (or mute)
 * silent, 100 unchanged, (v - 100) / 2 dB between (the SigmaStar HAL's
 * MI_AO_SetVolume mapping: 50 is -25 dB). Never above 1: camera sound
 * near full scale would clip. */
unsigned nvt_ao_gain(unsigned volume, int mute);

/* n interleaved stereo frames as n mono samples, (l + r) / 2 x gain. */
void nvt_ao_mono(const int16_t *stereo, unsigned n, unsigned gain, int16_t *mono);
/* n mono samples x gain. */
void nvt_ao_gain_mono(const int16_t *in, unsigned n, unsigned gain, int16_t *out);

/* A playback device: its number (NA51068: the engine's playback device,
 * the order of the playing SSP slots; NA51103: kflow_audioio's TX
 * device, the HDAL audioout device), the rate it takes PCM at (NA51068's
 * HDMI device takes the record rate and the engine multiplies it), and
 * whether it is the HDMI transmitter's. */
typedef struct {
    int      dev;
    unsigned rate;
    int      hdmi;
} nvt_ao_dev_t;

/* NA51103: /proc/videograph/kflow_audioio/vg_info's "TX" lines (chip 0)
 * into `out`; their number, at most `max`. */
int nvt_ao_vg_info(const char *text, nvt_ao_dev_t *out, int max);

/* NA51068: the engine's playback devices from its four SSP slots
 * (AU_DEV_GET_DRV_CONFIG: SSP id, playback enabled, the slot's rate):
 * device k is the k-th playing slot; SSP 6 is the HDMI transmitter's. */
int nvt_ao_slots(const int ssp[4], const int pb_en[4], const int rate[4], nvt_ao_dev_t *out, int max);

/* hal_audio_pick over the board's devices (n of them): mono always (every
 * device plays mono); the camera's own rate where a device plays at it
 * (that device gets it as it comes, the others are converted from it),
 * else the fastest device's rate (the core converts once, the slower
 * devices are decimated from it, nothing is lost on the best one). No
 * device: 48000 stereo, the core's default. */
void nvt_ao_pick(const nvt_ao_dev_t *d, int n, unsigned src_rate, unsigned *rate, unsigned *channels);

/* ---- each output's health --------------------------------------------------------------------
 *
 * The outputs fail on their own: a television's port that takes nothing
 * must not silence the line out, nor the other way round. One that fails,
 * or takes nothing for NVT_AO_STUCK_MS, is left out; after
 * NVT_AO_RETRY_MS it is opened again and is on trial: written to without
 * waiting for it, until it took NVT_AO_TRIAL_NEED_MS of sound (more than
 * any device's ring holds: it plays, it does not only fill up). */
#define NVT_AO_STUCK_MS      950        /* two pushes of 500 ms that waited in vain */
#define NVT_AO_RETRY_MS      10000
#define NVT_AO_TRIAL_NEED_MS 1200       /* NA51068's rings hold 640 ms */
#define NVT_AO_TRIAL_MS      3000       /* ... taken within this */
enum { NVT_AO_UP, NVT_AO_TRIAL, NVT_AO_DOWN };
typedef struct {
    int       state;                    /* NVT_AO_* */
    long long at;                       /* DOWN: since; TRIAL: since */
    long long refused;                  /* nothing taken since (0: the last write was taken) */
    unsigned long long taken;           /* TRIAL: samples taken in it */
} nvt_ao_health_t;

/* What a write came to at `now` (ms, any clock from 1 up), after waiting
 * `waited` ms for room: `taken` samples, `refused` ones dropped, at `rate`. */
enum { NVT_AO_SAME, NVT_AO_FAILED, NVT_AO_BACK };
int  nvt_ao_wrote(nvt_ao_health_t *h, long long now, long long waited, unsigned taken, unsigned refused, unsigned rate);
/* It failed outright (a write or its opening). 1 when that is news: it
 * was playing. */
int  nvt_ao_fail(nvt_ao_health_t *h, long long now);
/* DOWN, and time to open it again. */
int  nvt_ao_due(const nvt_ao_health_t *h, long long now);
/* Opened again. */
void nvt_ao_trial(nvt_ao_health_t *h, long long now);
/* The output whose room paces the writer: HDMI's (its port is the clock's
 * master, it always plays) when up, else the first that is, else one on
 * trial; -1 when every one is down. */
int  nvt_ao_pacer(const nvt_ao_dev_t *const *d, const nvt_ao_health_t *const *h, int n);

#endif /* NVT_AUDIO_PCM_H */
