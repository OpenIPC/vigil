/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hal_decoder.h — hardware decoder per channel; its pictures go to the
 * channel's tile (hal_display_set_tile). */
#ifndef HAL_DECODER_H
#define HAL_DECODER_H

#include "vg_types.h"

/* (Re)create channel `ch`'s decoder for `codec` at the stream's size and
 * reference count. A decoder the channel has is replaced (the core does
 * not close it first): the platform may keep its last picture on screen
 * until the new one has one. Returns 0, or -1 (e.g. not enough media
 * memory; the core then closes the channel's decoder). */
int  hal_dec_open(int ch, vg_codec_t codec, const vg_stream_info_t *si);
/* One normalized access unit (au_norm.h). Returns 0, -1 (dropped), or -2:
 * the decoder can never take this stream, which only decoding showed (a
 * profile the hardware lacks); the core closes it and treats it as one that
 * did not open. */
int  hal_dec_send(int ch, const vg_au_t *au);
/* Drop queued data after a reconnect; keep the decoder. */
void hal_dec_reset(int ch);
void hal_dec_close(int ch);

/* What the decoders take now (Operation -> Status): decoders open and the
 * most the platform runs at once (0: not known), and the media memory they
 * come from, where the platform has a heap of its own for them (bytes;
 * -1: none, or not known). Any thread; cheap (a /proc read at most). */
typedef struct {
    int       open, max;
    long long heap_free, heap_total;
} hal_dec_stats_t;
void hal_dec_stats(hal_dec_stats_t *out);

#endif /* HAL_DECODER_H */
