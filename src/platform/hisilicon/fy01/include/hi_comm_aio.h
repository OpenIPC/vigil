/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hi_comm_aio.h — the HiSilicon SDK's sound output on FY01, whose AI and
 * AO are another design (an I2S driver's commands and mixed frames, not
 * AIO_ATTR_S and a buffer per channel): the shared HAL's structures and
 * AO calls are vigil's own here, on FY_MPI_AO_* (fy_audio.c). The SDK's
 * headers come first: their types have the same names. Sound input is not
 * driven yet: its calls fail, and hal_caps()->audio_in stays 0. */
#pragma once
#include "fy_audio.h"
#include "fy_names.h"

static inline FY_S32 vg_ai_none(void) { return FY_FAILURE; }

#define AIO_ATTR_S               vg_aio_attr_t
#define AUDIO_FRAME_S            vg_audio_frame_t
#define HI_MPI_AO_SetPubAttr     vg_ao_set_pub_attr
#define HI_MPI_AO_Enable         vg_ao_enable
#define HI_MPI_AO_Disable        vg_ao_disable
#define HI_MPI_AO_EnableChn      vg_ao_enable_chn
#define HI_MPI_AO_DisableChn     vg_ao_disable_chn
#define HI_MPI_AO_SendFrame      vg_ao_send
#define HI_MPI_AO_SetVolume      vg_ao_volume
#define HI_MPI_AO_SetMute        vg_ao_mute

#define HI_MPI_AI_SetPubAttr(d, a)          ((void)(a), vg_ai_none())
#define HI_MPI_AI_Enable(d)                 vg_ai_none()
#define HI_MPI_AI_Disable(d)                ((void)vg_ai_none())
#define HI_MPI_AI_EnableChn(d, c)           vg_ai_none()
#define HI_MPI_AI_DisableChn(d, c)          ((void)vg_ai_none())
#define HI_MPI_AI_GetChnParam(d, c, p)      ((void)(p), (void)vg_ai_none())
#define HI_MPI_AI_SetChnParam(d, c, p)      ((void)(p), vg_ai_none())
#define HI_MPI_AI_GetFrame(d, c, f, e, ms)  ((void)(f), (void)(e), (void)(ms), vg_ai_none())
#define HI_MPI_AI_ReleaseFrame(d, c, f, e)  ((void)(f), (void)(e), (void)vg_ai_none())
