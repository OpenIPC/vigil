/* SPDX-License-Identifier: GPL-3.0-or-later */
/* alsa_out.h — the cameras' sound through ALSA, for the platforms whose
 * HDMI or DisplayPort sound is an ALSA card (rockchip, intel; generic when
 * built with it): hal_audio.h's output, each platform's hal_audio_* calling
 * these.
 *
 * The device: $VIGIL_ALSA_DEVICE when set (any ALSA name: "plughw:1,3",
 * "default", "none" for no sound), else the HDMI/DP playback device with a
 * monitor on it (its ELD filled), the monitor's connector's own card first
 * (the RK3588's hdmi0 for HDMI-A-1), else ALSA's "default". Chosen again at
 * each open, so a monitor plugged in later is found. */
#ifndef ALSA_OUT_H
#define ALSA_OUT_H

#include <stdint.h>

/* Once, from hal_init: `tag` prefixes the log ("rockchip"); `conn` is the
 * monitor's connector ("HDMI-A-1"; NULL or "" headless); `env_only`: no
 * device of its own choosing, only $VIGIL_ALSA_DEVICE's (generic, which
 * has no screen). 1 when there is one to play on (hal_caps()->audio_out):
 * it opens, or it is an HDMI/DP port or the variable's and may open later
 * (a monitor plugged in after the start); else 0. */
int  alsa_out_init(const char *tag, const char *conn, int env_only);

int  alsa_out_set_volume(unsigned volume, int mute);
int  alsa_out_open(unsigned rate, unsigned channels);
int  alsa_out_write(const int16_t *pcm, unsigned frames);
void alsa_out_close(void);

#endif /* ALSA_OUT_H */
