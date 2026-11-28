/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hal_audio.h — the sound of the HDMI output.
 *
 * The core plays one camera's sound at a time (audio_out.h): decoded to
 * 16-bit PCM, resampled to the rate the output was opened at, and written
 * here from its own thread. The volume is set at start and when it
 * changes, so it is in force for whatever plays. */
#ifndef HAL_AUDIO_H
#define HAL_AUDIO_H

#include <stdint.h>

/* The HDMI output's volume, 0..100 (0 silent, 100 the most the platform
 * gives without distortion), and mute. 0, or -1 where the platform has no
 * such control (hal_caps()->audio_out 0). Any thread, before any sound
 * plays too. */
int hal_audio_set_volume(unsigned volume, int mute);

/* Open the output for 16-bit PCM at `rate` Hz, `channels` interleaved
 * (the core asks for 48000 and 2): the HDMI output, and the board's line
 * out where it has one. 0, or -1 where the platform plays no sound or the
 * output will not start (logged by the platform). From the audio thread. */
int  hal_audio_open(unsigned rate, unsigned channels);
/* Queue `frames` frames; blocks while the output's buffer is full (about
 * a frame's time). The frames taken, or -1 when the output failed (the
 * core closes it and tries again later). */
int  hal_audio_write(const int16_t *pcm, unsigned frames);
void hal_audio_close(void);

/* The board's own audio input (a microphone or line input wired to the
 * SoC's codec), for talking to a camera from the recorder itself
 * (talk.h, src/app/talk_local.c). Mono 16-bit PCM at `rate` (the core
 * asks for 16000; 8000 where that is what the input takes): 0, or -1
 * where the platform has none (hal_caps()->audio_in 0) or it will not
 * start (logged by the platform). One reader thread. */
int  hal_audio_in_open(unsigned rate);
/* Up to `frames` samples, waiting at most `timeout_ms`: the samples read,
 * 0 when none came in time, -1 when the input failed. */
int  hal_audio_in_read(int16_t *pcm, unsigned frames, int timeout_ms);
void hal_audio_in_close(void);

#endif /* HAL_AUDIO_H */
