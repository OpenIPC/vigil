/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hi_video_pipe.h — hi3520dv200's analog inputs: the board's decoder
 * chips through the analog front end (src/platform/afe), VI as the mode's
 * plan says (hi_dvr_plan.h), a VPSS group per input for its tile, an
 * encoder per input (and per sub-stream), JPEG snapshots, the inputs'
 * signal. */
#ifndef HI_VIDEO_PIPE_H
#define HI_VIDEO_PIPE_H

#include <stddef.h>

#include "afe_plan.h"
#include "hal_analog.h"
#include "hal_capture.h"
#include "hal_mode.h"
#include "hi_dvr_plan.h"

/* The decoder chips on /dev/gpioi2c, found once: their number (0: none,
 * an NVR). */
int hi_video_pipe_probe(void);
const afe_dev_t *hi_video_pipe_chips(int *n);

/* The plan for mode `m`'s analog part at PAL / 25 fps (the largest of
 * the frame-rate variants: what the pools are sized for). 0, or -1. */
int hi_video_pipe_plan(const hal_run_mode_t *m, afe_plan_t *p, hi_dvr_vi_t *vi);

/* The chips set up for `m` (the inputs' cameras pick 25 or 30 fps and
 * the signal), the encoders, VI (the bus's bit order found), a VPSS group
 * per input, the inputs' signal read once a second. `sub`: each group's
 * sub-stream channel enabled too. 0, or -1 when VI or VPSS failed (an
 * encoder that failed leaves its input unrecorded); stop it anyway. */
int  hi_video_pipe_start(const hal_run_mode_t *m, int sub);
void hi_video_pipe_stop(void);

/* Input `in`'s VPSS group (bound to its VO tile by the HAL), its main
 * encoder's channel; -1 when it has none. */
int  hi_video_pipe_grp(int in);
int  hi_video_pipe_venc(int in);
/* The inputs' picture (0x0 before a start). */
void hi_video_pipe_size(unsigned *w, unsigned *h);

/* The sub-stream's encoder: its channel, or -1. */
int  hi_video_pipe_sub_start(int in);
void hi_video_pipe_sub_stop(int in);

/* One JPEG of the input's picture (hal_cap_jpeg). */
int  hi_video_pipe_jpeg(int in, unsigned char **out, size_t *len, int timeout_ms);

/* What the decoder chip says of the input (hal_cap_status). */
void hi_video_pipe_status(int in, hal_cap_status_t *st);

/* hal_analog.h through the chips, serialized with the signal thread. */
unsigned hi_video_pipe_analog_caps(int in);
unsigned hi_video_pipe_coax_cmds(int in);
int hi_video_pipe_coax_protocol(int in, const char *proto, char *now, unsigned cap);
int hi_video_pipe_coax_send(int in, int cmd);
int hi_video_pipe_pic_set(int in, int which, int value);

#endif /* HI_VIDEO_PIPE_H */
