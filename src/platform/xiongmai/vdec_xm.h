/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vdec_xm.h — the XM8536D's decoder (vdec_xm.c): hal_decoder.h, started
 * and stopped with the platform. */
#ifndef VDEC_XM_H
#define VDEC_XM_H

#include "hal.h"

/* The decoder offered in `caps` where it can run (decoder, dec_max_w/h,
 * dec_shown_only); left out otherwise. After vo_out_open. */
void vdec_xm_init(hal_caps_t *caps);
/* Every channel's decoder closed, the worker ended. Before vo_out_close. */
void vdec_xm_shutdown(void);
/* 1 while channel ch decodes pictures of the past, not shown
 * (hal_dec_catch_up). Any thread. */
int  vdec_xm_catching(int ch);

#endif /* VDEC_XM_H */
