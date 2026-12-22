/* SPDX-License-Identifier: GPL-3.0-or-later */
/* mosaic.h — the video layer of the KMS platforms (rockchip, intel): each
 * channel's newest decoded picture scaled into its tile of the back NV12
 * mosaic (kms.h) by the platform's 2D engine, then flipped onto the video
 * plane. This file keeps the tiles, the aspect and zoom of each, and the
 * compositor thread, and implements hal_display.h's tile and mode calls;
 * the platform brings the decoder and the engine (mosaic_ops_t).
 *
 * The compositor sleeps until something changes (a new picture, a tile
 * moved) and composes at most `hz` times a second: an idle screen costs no
 * composition and no flips. */
#ifndef MOSAIC_H
#define MOSAIC_H

#include "sp420.h"
#include "vg_types.h"

typedef struct {
    /* A decoded picture's size in pixels. */
    void (*frame_size)(void *frame, unsigned *w, unsigned *h);
    /* Optional: before and after the work on mosaic `buf` this round. end
     * waits until the engine has finished writing it; -1 skips the flip. */
    int  (*begin)(int buf);
    int  (*end)(int buf);
    /* Scale `src` of the picture to `dst` of mosaic `buf`. */
    void (*compose)(void *frame, const vg_rect_t *src, const vg_rect_t *dst, int buf);
    /* Paint `r` of mosaic `buf` black. */
    void (*clear)(int buf, const vg_rect_t *r);
    /* A picture the mosaic is done with (replaced, dropped). */
    void (*release)(void *frame);
    /* 1: the engine draws the whole mosaic in each round, the parts no
     * picture covers black (one job of several layers); every shown
     * picture is composed in a round that has anything new, and clear is
     * not called. 0: only what changed is drawn, bars cleared. */
    int  whole;
    /* Optional: SIGUSR1's snapshot of mosaic `buf` (just composed) into
     * `path`; NULL: the KMS writeback capture of the next flip. */
    void (*shot)(int buf, const char *path);
    /* Optional: the part `r` (even, inside the mosaic) of mosaic `buf`
     * read by the CPU (the zero channel's picture, snapshots, the
     * Heatmap's measure: hal_display_grab, hal_display_still), its NV12
     * planes in *v (vu 0, r->w x r->h) until read_done; 0, or -1. NULL:
     * the dumb buffer's own mapping (kms_mosaic_buf), where it has one. */
    int  (*read)(int buf, const vg_rect_t *r, sp420_t *v, void **priv);
    void (*read_done)(int buf, void *priv);
} mosaic_ops_t;

/* Channels 0 .. max_ch-1 on a w x h screen, composed at most hz times a
 * second, once kms_start has the output up. Starts the compositor. */
int  mosaic_start(const mosaic_ops_t *ops, int max_ch, unsigned w, unsigned h, unsigned hz);
void mosaic_stop(void);

/* Channel ch's newest picture (the mosaic now owns it; an older one not yet
 * composed is released). Any thread. */
void mosaic_put(int ch, void *frame);
/* hal_dec_catch_up, for both platforms: the pictures put meanwhile are kept
 * aside, the newest alone, the tile staying as it is, until as many have
 * come as mosaic_sent said were sent (catch_up.h). */
void mosaic_catch_up(int ch, int on);
void mosaic_sent(int ch);
/* Channel ch has no picture any more (decoder reset or closed): release the
 * one held, paint its tile black. */
void mosaic_drop(int ch);

#endif /* MOSAIC_H */
