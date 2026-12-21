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

#endif /* NVT_AUDIO_PCM_H */
