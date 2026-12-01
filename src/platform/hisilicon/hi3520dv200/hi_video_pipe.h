/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hi_video_pipe.h — Phase 2: VI (NVP6114, BT656 2MUX, 720p25) → VPSS →
 * VO_CHN windows positioned at the 4 tile slots of the LVGL home screen.
 *
 * Hand-rolled minimal port — does NOT pull in the upstream vendor
 * sample_comm_vi.c (~1350 lines of multi-sensor conditionals); only the
 * code paths we actually need for this DVR (NVP6114 4-camera @ 720p25).
 *
 * The bring-up is best-effort: if NVP6114 reports zero cameras detected
 * (the chip is on the I2C bus but no analog signal is wired), VI returns
 * errors. We log them and continue with VPSS + VO_CHN setup so the
 * pipeline is fully configured for when cameras are eventually plugged
 * in — and so that the VO bg colour fills the tile windows in the
 * meantime.
 */
#ifndef HI_VIDEO_PIPE_H
#define HI_VIDEO_PIPE_H

#include "hi_type.h"

#ifdef __cplusplus
extern "C" {
#endif

#define HI_VIDEO_PIPE_CHANNELS  4

/* Bring up the encoders, VI (the decoder chip's modes, the bus's bit
 * order found) and a VPSS group per input. 0, or -1 when VI or VPSS
 * failed (an encoder that failed only leaves its input unrecorded). The
 * HAL binds each group to its VO tile (hi_video_pipe_grp). */
int hi_video_pipe_start(void);

/* 1 when a Nextchip analog decoder (NVP6114, NVP6134) answers on the
 * board's GPIO-I2C bus. */
int hi_video_pipe_ad_present(void);

/* The VPSS group input `in` is scaled in (bound to its VO tile by the
 * HAL), -1 when the pipeline has none for it. */
int hi_video_pipe_grp(int in);

/* Tear down in reverse order. */
void hi_video_pipe_stop(void);

#ifdef __cplusplus
}
#endif

#endif /* HI_VIDEO_PIPE_H */
