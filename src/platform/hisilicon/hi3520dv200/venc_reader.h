/* SPDX-License-Identifier: GPL-3.0-or-later */
/* venc_reader.h — hi3520dv200: drain a VENC channel (an input's main
 * stream, or its sub-stream) and hand each encoded access unit to a
 * callback (hal_capture.h). Channels are VENC's numbers (hi_dvr_plan.h:
 * the inputs' main streams from 0, their sub-streams from
 * HI_DVR_VENC_SUB). */
#ifndef VENC_READER_H
#define VENC_READER_H

#include "hal_capture.h"

#define VENC_READER_CHANNELS 18          /* up to HI_DVR_VENC_ZERO */

int  venc_reader_start(int chn, hal_cap_cb cb, void *user);
void venc_reader_stop(int chn);
/* 1 if the channel produced data within the last 2 s. */
int  venc_reader_active(int chn);
/* The channel's next picture an IDR (hal_cap_force_idr). 0, or -1. */
int  venc_reader_force_idr(int chn);

#endif /* VENC_READER_H */
