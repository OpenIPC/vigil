/* SPDX-License-Identifier: GPL-3.0-or-later */
/* mpi_hdmi.h — the HiSilicon SDK's HDMI calls on FY01 (fy_hdmi.c). */
#pragma once
#include "hi_comm_hdmi.h"

FY_S32 HI_MPI_HDMI_Init(void);
FY_S32 HI_MPI_HDMI_DeInit(void);
FY_S32 HI_MPI_HDMI_Open(HI_HDMI_ID_E id);
FY_S32 HI_MPI_HDMI_Close(HI_HDMI_ID_E id);
FY_S32 HI_MPI_HDMI_Start(HI_HDMI_ID_E id);
FY_S32 HI_MPI_HDMI_Stop(HI_HDMI_ID_E id);
FY_S32 HI_MPI_HDMI_GetAttr(HI_HDMI_ID_E id, HI_HDMI_ATTR_S *a);
FY_S32 HI_MPI_HDMI_SetAttr(HI_HDMI_ID_E id, const HI_HDMI_ATTR_S *a);
FY_S32 HI_MPI_HDMI_GetSinkCapability(HI_HDMI_ID_E id, HI_HDMI_SINK_CAPABILITY_S *cap);
