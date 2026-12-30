/* SPDX-License-Identifier: GPL-3.0-or-later */
/* fy_audio.h — the shared HAL's AO calls on FY01 (fy_audio.c), under
 * their own names; hi_comm_aio.h gives them HiSilicon's. */
#pragma once
#include "fy_comm_aio.h"
#include "mpi_ai.h"
#include "mpi_ao.h"

typedef struct {
    AUDIO_SAMPLE_RATE_E enSamplerate;
    AUDIO_BIT_WIDTH_E   enBitwidth;
    AIO_MODE_E          enWorkmode;
    AUDIO_SOUND_MODE_E  enSoundmode;
    FY_U32              u32FrmNum, u32PtNumPerFrm, u32ChnCnt, u32ClkChnCnt;
} vg_aio_attr_t;

typedef struct {
    AUDIO_BIT_WIDTH_E  enBitwidth;
    AUDIO_SOUND_MODE_E enSoundmode;
    void              *pVirAddr[2];
    FY_U32             u32Len;                      /* bytes a channel */
} vg_audio_frame_t;

FY_S32 vg_ao_set_pub_attr(int dev, const vg_aio_attr_t *a);
FY_S32 vg_ao_enable(int dev);
FY_S32 vg_ao_disable(int dev);
FY_S32 vg_ao_enable_chn(int dev, int chn);
FY_S32 vg_ao_disable_chn(int dev, int chn);
FY_S32 vg_ao_send(int dev, int chn, const vg_audio_frame_t *f, int ms);
FY_S32 vg_ao_volume(int dev, int db);
FY_S32 vg_ao_mute(int dev, FY_BOOL on, const void *fade);
