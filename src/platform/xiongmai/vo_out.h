/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vo_out.h — the Xiongmai NVRs' display (vo_out.c, which is also
 * hal_display.h's tiles and output mode). */
#ifndef VO_OUT_H
#define VO_OUT_H

#include <pthread.h>
#include <stdint.h>
#include <time.h>

#include "vg_types.h"

#define VO_TILES 9                      /* up to 3x3 */

/* A w x h screen (the UI and the VO's video layer) shown at `out` (all
 * zero: w x h at 60 Hz) on HDMI and VGA. */
int  vo_out_open(unsigned w, unsigned h, const vg_mode_t *out);
void vo_out_close(void);

/* The UI's two buffers: ARGB8888 (premultiplied) at the screen's size,
 * scaled to the output by the VO; or ARGB1555 (bit 15 opaque) where the
 * image layer cannot read an ARGB8888 line that long (`bpp` 4 or 2), at
 * the output's own size where they hold it, for the UI to scale itself
 * to: the VO scales a 1-bit alpha by repeating pixels, a 1.5 x 1.5 from
 * 1280x720 to 1080p doubling every other one. `gen` changes when the
 * size or format does (blank buffers: draw all of the UI again). Buffer
 * i to draw into (waits until it has left the screen), NULL without an
 * output; buffer i to the screen, 0 or -1. */
typedef struct {
    uint8_t *map;
    unsigned pitch, width, height;
    unsigned bpp;
    unsigned gen;
} vo_ui_buf_t;
vo_ui_buf_t *vo_ui_buf(int i);
vo_ui_buf_t *vo_ui_buf_now(int i);         /* without the wait: to read from */
int          vo_ui_show(int i);

/* The pointer on the VO's cursor plane (hal_ui.h's cursor calls): the
 * arrow, w x h ARGB8888 (alpha 0 or 255); a position in the screen's
 * coordinates; shown or not. */
int  vo_cursor_create(const uint32_t *argb, int w, int h);
void vo_cursor_move(int x, int y);
void vo_cursor_show(int on);
void vo_cursor_delete(void);

/* The channels' buffers, for the decoder: NV12 at y (luma) and c (chroma),
 * `stride` bytes a row, w x h, the size of the channel's window. */
typedef struct {
    uint32_t y, c, stride, w, h, cookie;
} vo_chn_buf_t;
void vo_chn_decoding(int ch, int on);
void vo_video_lock(void);
void vo_video_unlock(void);
int  vo_chn_buf_get(int ch, vo_chn_buf_t *b);
void vo_chn_buf_put(int ch, const vo_chn_buf_t *b, int whole);
/* The video layer at the output's own size (the tiles' windows scaled
 * from the screen's coordinates), for a decoder that scales every picture
 * to its window, up as well as down: no second scaling by the VO. Off:
 * the layer is the screen's size, scaled by the VO. */
void vo_out_native_video(int on);

/* Channel ch's window as it is now: its buffers' width, height and
 * stride. 0, or -1 when the channel is not up. */
int  vo_chn_geometry(int ch, unsigned *w, unsigned *h, unsigned *stride);

/* A condition whose timed waits are on CLOCK_MONOTONIC: the user sets the
 * other clock. 0, or an errno. */
static inline int cond_init_monotonic(pthread_cond_t *c)
{
    pthread_condattr_t a;
    int rc = pthread_condattr_init(&a);
    if (rc) return rc;
    rc = pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    if (!rc) rc = pthread_cond_init(c, &a);
    pthread_condattr_destroy(&a);
    return rc;
}

#endif /* VO_OUT_H */
