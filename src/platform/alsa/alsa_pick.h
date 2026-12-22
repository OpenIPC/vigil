/* SPDX-License-Identifier: GPL-3.0-or-later */
/* alsa_pick.h — alsa_out.c's choices that need no sound card, so the unit
 * tests run them: which playback device is the monitor's, and the volume
 * as a gain on the PCM. */
#ifndef ALSA_PICK_H
#define ALSA_PICK_H

#include <stddef.h>
#include <stdint.h>

/* A playback device as ALSA lists it. */
typedef struct {
    int  card, dev;
    char card_id[32];           /* "PCH", "rockchiphdmi0", "HDMI0" */
    char card_name[80];         /* "HDA Intel PCH", "rockchip-hdmi0" */
    char pcm_name[80];          /* "HDMI 0", "i2s-hifi ..." */
    int  eld;                   /* its ELD filled: a monitor that takes sound is on it */
} alsa_cand_t;

/* The device that plays on the monitor's connector `conn` ("HDMI-A-2",
 * "DP-1", NULL or "" when not known): the index in `c`, or -1 when none is
 * an HDMI or DisplayPort output. */
int alsa_pick(const alsa_cand_t *c, int n, const char *conn);

/* The volume (0..100, squared: half way is a quarter of the power, about
 * half as loud) and mute as a gain in 1/256ths; 256 is the PCM as it is. */
unsigned alsa_gain_q8(unsigned volume, int mute);
/* dst = src * gain / 256, `n` samples; never louder, so never clipped. */
void alsa_scale(int16_t *dst, const int16_t *src, size_t n, unsigned gain);

#endif /* ALSA_PICK_H */
