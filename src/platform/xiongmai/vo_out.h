/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vo_out.h — the Xiongmai NVRs' video output for mosaic.c (vo_out.c). */
#ifndef VO_OUT_H
#define VO_OUT_H

#include "vg_types.h"

/* A w x h screen (the mosaic and the VO's video layer) shown at `out`
 * (all zero: w x h at 60 Hz) on HDMI and VGA. */
int  vo_out_open(unsigned w, unsigned h, const vg_mode_t *out);
/* The output's mode; the modes it can be switched to (hal_display.h);
 * a switch, 0 or -1 with the last mode back. */
void vo_out_mode(vg_mode_t *m);
int  vo_out_modes(vg_mode_t *out, int max);
int  vo_out_set_mode(const vg_mode_t *m);
void vo_out_close(void);

#endif /* VO_OUT_H */
