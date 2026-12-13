/* SPDX-License-Identifier: GPL-3.0-or-later */
/* nvt_cap.h — analog inputs on NA51068 DVRs (nvt_cap.c): the board's
 * decoder chips (src/platform/afe through afe_host.c), the capture host
 * (hd_videocap's INIT_HOST, REGISTER_VI, VI_CH_PARAM, VI_CH_NORM) set up
 * for the Mode's plan, and each input's main encoder (videocap ->
 * videoenc, its access units pulled by a thread). The live view lines
 * (videocap -> videoproc -> videoout, into the channel's window) are
 * hal_novatek.c's, beside the decoders'. */
#ifndef NVT_CAP_H
#define NVT_CAP_H

#include <stdint.h>

#include "hal_capture.h"
#include "hal_mode.h"

#define NVT_CAP_IN_MAX 16                   /* the HAL's analog inputs (NA51068's 16 VIs) */
#define NVT_CAP_POOLS  4

/* The Mode's budgets with the board's decoder chips (found once, from
 * the board table): analog_inputs 0 where the board is not in the table
 * or no chip answers (an NVR). */
void nvt_cap_budget(hal_mode_budget_t *b);

/* The pools the analog inputs of mode `m` need (HD_COMMON_MEM_POOL_TYPE
 * and KiB each), beyond the decoders' and the display's: how many (0
 * without analog inputs). */
typedef struct {
    int      type;
    unsigned kb;
} nvt_cap_pool_t;
int nvt_cap_pools(const hal_run_mode_t *m, nvt_cap_pool_t *out, int max);

/* The chips set up for `m`'s analog part and the capture host for their
 * ports: 0 with the inputs' picture and rate in *w, *h, *fps, or -1 (what
 * it got as far as is taken down by nvt_cap_down). */
int  nvt_cap_up(const hal_run_mode_t *m, unsigned *w, unsigned *h, unsigned *fps);
void nvt_cap_down(void);

/* Input `in`'s main encoder (H.264 at the input's picture), its access
 * units into `cb` from a thread of its own: 0, or -1. */
int  nvt_cap_enc_start(int in, hal_cap_cb cb, void *user);
void nvt_cap_enc_stop(int in);
/* 1 if the encoder gave a picture within the last 2 s. */
int  nvt_cap_enc_active(int in);

#endif /* NVT_CAP_H */
