/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hi_cap.h — what the shared HAL (hal_hi_mpp.c) asks of a SoC's analog
 * capture, on a SoC whose hi_soc.h defines HI_CAPTURE: the Mode's budgets,
 * the common pools a mode needs, the pipeline (decoder chips, VI, a VPSS
 * group per input for its tile, the encoders, JPEG snapshots) and the
 * readers of the encoders. hi3521a: hi3521a_pipe.c, hi3521a_venc.c. The
 * chips' signal, coax and picture are afe_host.h. */
#ifndef HI_CAP_H
#define HI_CAP_H

#include <stddef.h>
#include <stdint.h>

#include "hal_capture.h"
#include "hal_mode.h"
#include "afe_host.h"

#define HI_CAP_IN_MAX 8                     /* the HAL's analog inputs */
#define HI_CAP_POOLS  4

typedef struct {
    uint32_t size, count;
} hi_cap_pool_t;

/* The Mode's budgets with the board's decoder chips (probed here). */
void hi_cap_budget(hal_mode_budget_t *b);
/* The common pools mode `m`'s analog inputs need, beyond the decoders'
 * (at most `max`): how many. */
int hi_cap_pools(const hal_run_mode_t *m, hi_cap_pool_t *out, int max);
/* The AFE class of a Mode format ("720P", "1080N"...); NULL none. */
const char *hi_cap_class(hal_fmt_t f);

/* The pipeline up for `m` (its analog part): 0, or -1 (stop it anyway). */
int  hi_cap_start(const hal_run_mode_t *m);
void hi_cap_stop(void);

/* Input `in`'s VPSS group, and in *chn the group's channel for its tile;
 * -1 when it has none. */
int  hi_cap_grp(int in, int *chn);
/* The inputs' picture (0x0 before a start). */
void hi_cap_size(unsigned *w, unsigned *h);
/* Input `in`'s main encoder channel, and its sub-stream's; -1 none. */
int  hi_cap_venc(int in);
int  hi_cap_sub_venc(int in);
/* The sub-stream's encoder started: its channel, or -1. */
int  hi_cap_sub_start(int in);
void hi_cap_sub_stop(int in);
/* One JPEG of the input's picture (hal_cap_jpeg). */
int  hi_cap_jpeg(int in, unsigned char **out, size_t *len, int timeout_ms);

/* An encoder channel drained by a thread into `cb` (hal_capture.h). */
int  hi_cap_reader_start(int chn, hal_cap_cb cb, void *user);
void hi_cap_reader_stop(int chn);
/* 1 if the channel gave data within the last 2 s. */
int  hi_cap_reader_active(int chn);
/* The channel's next picture an IDR (hal_cap_force_idr). 0, or -1. */
int  hi_cap_force_idr(int chn);

#endif /* HI_CAP_H */
