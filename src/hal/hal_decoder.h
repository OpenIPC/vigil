/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hal_decoder.h — hardware decoder per channel; its pictures go to the
 * channel's tile (hal_display_set_tile). */
#ifndef HAL_DECODER_H
#define HAL_DECODER_H

#include <stddef.h>

#include "hal_display.h"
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
/* The pictures sent from `on` 1 to `on` 0 are past: a stream's GOP so far,
 * sent at once to start in its middle. They are decoded and not shown (as
 * fast as they decode, people would run); the tile shows from the last of
 * them, or soon after, and is settling until then (hal_display_settling).
 * Right after hal_dec_open or later, on the thread that sends; it does not
 * wait. A platform that cannot hide them does nothing. */
void hal_dec_catch_up(int ch, int on);
/* Drop queued data after a reconnect; keep the decoder. */
void hal_dec_reset(int ch);
void hal_dec_close(int ch);

/* One picture decoded on the side, for a snapshot at the stream's own
 * size (the tile's decoder puts out what the tile shows: the sub-stream
 * in a grid): `key`, a keyframe with its parameter sets in front
 * (au_norm.h), decoded on a decoder of its own, made and given back here,
 * the channels' decoders left alone. `shrink` 1: its own size; 2 or 4: that
 * many times smaller each way (pic_room.h: a board short of memory), made
 * as it is copied out of the media memory, so the whole picture is never in
 * the process (sp420_shrink). On success 0 with *pic as
 * hal_display_still's (4:2:0, video range, one malloc'd block at pic->y);
 * -1 with `why` (no room in the media memory or no decoder number free
 * now, nothing in time, or the platform cannot: then the caller takes the
 * tile's picture). Any thread; one at a time is enough (the caller
 * serialises). */
int  hal_dec_still(vg_codec_t codec, const vg_stream_info_t *si, const vg_au_t *key, unsigned shrink, int timeout_ms,
                   hal_pic_t *pic, char *why, size_t cap);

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
