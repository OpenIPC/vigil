/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hal_display.h — the video layer: one window (tile) per channel, and
 * the output mode.
 *
 * Tiles are given on the screen hal_init was sized to (the UI's
 * coordinates). The output may run at another mode: the platform then
 * scales the screen, the UI layer and the tiles alike, to it. */
#ifndef HAL_DISPLAY_H
#define HAL_DISPLAY_H

#include "vg_types.h"
#include "overscan.h"
#include "picture.h"

/* Place channel `ch`'s video at `r` (screen pixels): the picture fitted
 * inside it, stretched over it or covering it, as hal_display_set_aspect
 * said, on the output. Returns 0 or -1. */
int  hal_display_set_tile(int ch, const vg_rect_t *r);
void hal_display_clear_tile(int ch);
/* How channel `ch`'s picture fills its tile. w:h is the display aspect
 * ratio to show it at (the core's choice, aspect_of_camera: a sub-stream
 * at its main stream's; 0:0 the decoded picture's own size):
 *   VG_ASPECT_FIT      the largest rectangle of that ratio inside the tile,
 *                      the rest black (aspect_fit)
 *   VG_ASPECT_STRETCH  the whole tile, whatever the ratio
 *   VG_ASPECT_FILL     the whole tile at that ratio, the part of the
 *                      picture that overflows it cut off, centred
 *                      (aspect_crop); a platform that cannot crop fits
 * Until it is first called, fitted at the decoded picture's own size.
 * Applies at once, to the picture on screen and the decoders that follow.
 * From any thread (a channel's, before hal_dec_open; the main thread). */
void hal_display_set_aspect(int ch, unsigned w, unsigned h, vg_aspect_t how);

/* Digital zoom: tile `ch` shows part `z` of what it shows at 1x, enlarged
 * over the tile; `z` in VG_ZOOM_ONE (aspect.h: 65536) units of the tile's
 * width and height from its top left corner, w == h for the picture's
 * own shape (the UI's ui_zoom.c keeps it so). NULL or the whole tile: no
 * zoom. The platform combines it with the aspect's own crop (fill) and
 * the window (in fit, where the part reaches into the bars the window
 * shrinks: aspect_zoom), and keeps it, in these units, across
 * hal_display_set_tile, hal_display_set_aspect and decoders that change
 * (another stream, another picture size), working out the pixels again
 * each time; only another call changes it. The display alone: what is
 * decoded, recorded or served is not touched. A no-op where
 * hal_caps()->zoom is 0. The main thread. */
void hal_display_set_zoom(int ch, const vg_rect_t *z);

/* 1 while channel ch's picture is between two shapes -- its tile has
 * changed size, or a decoder of another size is taking over -- and what
 * shows in the tile is not yet the picture at its new size (the old one
 * enlarged, a picture read at the wrong size): the UI covers the tile
 * until then. 0 where pictures change shape at once. Any thread. */
int  hal_display_settling(int ch);

/* The modes the output can run at, at most `max` (none: no display);
 * a platform that cannot change its output lists the one it runs. */
int  hal_display_modes(vg_mode_t *out, int max);
/* The mode the output runs at now. */
void hal_display_mode(vg_mode_t *cur);
/* Switch the output to `m` (one of hal_display_modes) now; the same mode
 * again changes nothing. 0, or -1 with the output as it was (as far as
 * the platform can tell), or 1: a mode the platform takes only when the
 * board starts again (display.output then), the output as it was. */
int  hal_display_set_mode(const vg_mode_t *m);
/* The mode the monitor asks for (its EDID's native mode), when that is
 * one of hal_display_modes: 0, or -1 when it is not known (no monitor, no
 * EDID read, a mode the board does not drive, or a platform that cannot
 * tell). display.output "auto" follows it. The main thread. */
int  hal_display_preferred(vg_mode_t *m);

/* ---- the picture, for the zero channel (the web server's view of the screen) ---- */

/* Three planes of 4:2:0 YUV: y is w x h, u and v (w/2) x (h/2). */
typedef struct {
    unsigned char *y, *u, *v;
    unsigned       w, h;            /* the screen's size (hal_init) */
    unsigned       ys, cs;          /* bytes per row of y, and of u and v */
} hal_pic_t;

/* From on to off: the platform keeps each decoder's newest picture where
 * hal_display_grab can read it (which may hold a buffer per channel), or
 * stops. Off costs the video nothing. */
void hal_display_grab_keep(int on);
/* Draw what the video layer shows now, each tile's picture where the
 * output has it, into `pic` (screen coordinates; the rest left as it
 * is), as the decoders put it out: BT.601 video range (Y 16..235).
 * 0, or -1 where the platform cannot (nothing drawn). Any thread. */
int  hal_display_grab(const hal_pic_t *pic);

/* ---- a still of one channel (snapshots, when the camera cannot give one) ---- */

/* Channel `ch`'s next decoded picture, at the size its decoder puts it out
 * (where the decoder scales to the tile, the tile's), as the decoders put
 * it out (BT.601 video range): pic->w, h, ys, cs set and y, u, v in one
 * malloc'd block at pic->y (free(pic->y)). Waits up to `timeout_ms` for a
 * picture. 0, or -1: the channel has no decoder running (off screen, or no
 * decoder to be had), none came in time, or the platform cannot (nothing
 * allocated). Any thread; costs the video nothing it does not cost the
 * zero channel. */
int  hal_display_still(int ch, hal_pic_t *pic, int timeout_ms);

/* ---- the output's adjustments (Display -> Output) ------------------------------------ */

/* Margins around everything the output shows (overscan.h): the tiles, the
 * UI layer and the pointer drawn inside the inner rectangle
 * (overscan_inner of the output, kept as the output mode changes), black
 * around it. The screen's coordinates do not change; the zero channel's
 * picture (hal_display_grab) stays the whole screen. 0, or -1 where the
 * platform cannot (hal_caps()->margins 0). The main thread (it may redraw
 * the UI). */
int  hal_display_set_margins(const vg_margins_t *m);

/* The colour controls of what goes out on HDMI and VGA
 * (picture.h); kept across output modes. 0, or -1 where the platform has
 * none (hal_caps()->picture 0). */
int  hal_display_set_picture(const vg_picture_t *p);

/* The TV output (CVBS), where the board has one beside HDMI and VGA: the
 * same picture as they show, scaled to the TV's, `margin_pct` % of its
 * width and height left black at each edge (a TV's overscan).
 * HAL_TV_OFF turns it off. 0, or -1 where the platform has none
 * (hal_caps()->tv_out 0) or it failed. The main thread. */
enum { HAL_TV_OFF = 0, HAL_TV_PAL, HAL_TV_NTSC };
int  hal_display_set_tv(int standard, unsigned margin_pct);

/* The UI plane's bits a pixel, 32 (ARGB8888) or 16 (ARGB1555), for the
 * next hal_init: where the board has the choice (hal_caps()->ui_depth
 * then says what is in force, which may stay 16 until a reboot); a no-op
 * elsewhere. Before hal_init. */
void hal_display_set_ui_depth(int bits);

#endif /* HAL_DISPLAY_H */
