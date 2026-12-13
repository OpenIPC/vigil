/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

/*
 * The plate STN's head in float, where an NPU runs only its convolutions
 * (the GK7205V5x0's, the XM530V200's and the NT9856x's: their models
 * repositories split the STN, stn_xm.py, stn_split.py and stn_head.py). Quantized, the head's two small layers
 * misplaced the plate's grid by up to a few pixels; in float they do not.
 *
 * lpr_stn_head.bin, beside the STN's model: "LPRS", u32 version 1, in,
 * hidden, out, then float32 little-endian W1[hidden][in], b1[hidden],
 * W2[out][hidden], b2[out].
 */

#include "lpr.h"

#include <stdbool.h>

#define LPR_HEAD_MAX 64

typedef struct {
    int in, hidden;
    float w1[LPR_HEAD_MAX][LPR_HEAD_MAX], b1[LPR_HEAD_MAX];
    float w2[2 * LPR_K][LPR_HEAD_MAX], b2[2 * LPR_K];
} LprStnHead;

/* The head beside the STN's model, named after it: <stn>_head.bin for
 * <stn>.<ext> (lpr_stn_head.bin for lpr_stn.nvtm, lpr-world-v2-stn_head.bin
 * for lpr-world-v2-stn.nvtm). False, said in the log, when it is missing or
 * not a head of 2 * LPR_K outputs. */
bool lpr_stn_head_load(LprStnHead *h, const char *stn_path);
/* That head's path, into `out`; false when it does not fit. */
bool lpr_stn_head_path(char *out, size_t size, const char *stn_path);

/* `x`: the average of each of the STN's `in` maps; `raw`: 2 * LPR_K. */
void lpr_stn_head_run(const LprStnHead *h, const float *x, float *raw);
