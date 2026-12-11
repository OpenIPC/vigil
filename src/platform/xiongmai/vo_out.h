/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vo_out.h — the Xiongmai NVRs' display (vo_out.c, which is also
 * hal_display.h's tiles and output mode). */
#ifndef VO_OUT_H
#define VO_OUT_H

#include <stdint.h>

#include "vg_types.h"

#define VO_TILES 9                      /* up to 3x3 */

/* A w x h screen (the UI and the VO's video layer) shown at `out` (all
 * zero: w x h at 60 Hz) on HDMI and VGA. */
int  vo_out_open(unsigned w, unsigned h, const vg_mode_t *out);
void vo_out_close(void);

/* The UI's two ARGB8888 buffers, the screen's size: buffer i to draw into
 * (waits until it has left the screen), NULL without an output; buffer i
 * to the screen, 0 or -1. */
typedef struct {
    uint8_t *map;
    unsigned pitch, width, height;
} vo_ui_buf_t;
vo_ui_buf_t *vo_ui_buf(int i);
int          vo_ui_show(int i);

#endif /* VO_OUT_H */
