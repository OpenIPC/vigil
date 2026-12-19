/* SPDX-License-Identifier: GPL-3.0-or-later */
/* nvr_fixtures.h — the boards' decoder constants (hal_dec_cost_t) as the
 * platforms give them, for the tests of the Mode's table: an NT98332's
 * (hal_novatek.c, measured with tools/nvt_decmem) and an SSR621Q's
 * (hal_sigmastar.c, measured with tools/sstar_decmem). */
#ifndef NVR_FIXTURES_H
#define NVR_FIXTURES_H

#include "hal_mode.h"

#define NVR_FX_NT_DEC                                                                                                 \
    { .align = 64, .pics = 3, .pic_num = 25, .pic_den = 16, .copy_num = 3, .copy_den = 8, .bs_num = 9, .bs_den = 10,  \
      .bs_kb = 410 }

static const hal_mem_point_t nvr_fx_ss_bs[] = { { 720, 576, 512 }, { 1920, 1088, 1024 }, { 2592, 1944, 2048 },
                                                { 8192, 8192, 4096 } };
#define NVR_FX_SS_DEC                                                                                                 \
    { .align = 32, .pics = 2, .pic_num = 19, .pic_den = 10, .pic_kb = 32, .bs_steps = nvr_fx_ss_bs, .n_bs_steps = 4, \
      .work_kb = 172, .outs = 4, .out_w = 1920, .out_h = 1080, .once_num = 17, .once_den = 25, .once_less_kb = 512 }

#endif /* NVR_FIXTURES_H */
