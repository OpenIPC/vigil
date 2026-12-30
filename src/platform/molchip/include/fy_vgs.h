/* SPDX-License-Identifier: GPL-3.0-or-later */
/* fy_vgs.h — the shared HAL's VPSS calls on FY01 (fy_vgs.c). A decoder's
 * picture is not VPSS's here (that is the analog inputs' alone; binding a
 * decoder to it is refused), but VGS's, whose channel scales and crops it
 * for VO: group g with its channel 0 is VGS channel g. A bind of VO's
 * write-back to an encoder is fy_wbc.c's. */
#pragma once
#include "fy_comm_sys.h"
#include "fy_comm_vpss.h"

FY_S32 vg_vgs_create(int grp, const VPSS_GRP_ATTR_S *a);
FY_S32 vg_vgs_destroy(int grp);
FY_S32 vg_vgs_crop(int grp, const VPSS_CROP_INFO_S *c);
FY_S32 vg_vgs_bind(const MPP_CHN_S *src, const MPP_CHN_S *dst);
FY_S32 vg_vgs_unbind(const MPP_CHN_S *src, const MPP_CHN_S *dst);
FY_S32 vg_wbc_pump_start(int venc);
FY_S32 vg_wbc_pump_stop(void);
FY_S32 vg_wbc_disable(int wbc);
static inline FY_S32 vg_vgs_nothing(void) { return FY_SUCCESS; }

#define HI_MPI_VPSS_CreateGrp           vg_vgs_create
#define HI_MPI_VPSS_DestroyGrp          vg_vgs_destroy
#define HI_MPI_VPSS_SetGrpCrop          vg_vgs_crop
#define HI_MPI_VPSS_SetChnAttr(g, c, a) ((void)(a), vg_vgs_nothing())
#define HI_MPI_VPSS_EnableChn(g, c)     vg_vgs_nothing()
#define HI_MPI_VPSS_DisableChn(g, c)    ((void)vg_vgs_nothing())
#define HI_MPI_VPSS_StartGrp(g)         vg_vgs_nothing()
#define HI_MPI_VPSS_StopGrp(g)          ((void)vg_vgs_nothing())
#define HI_MPI_SYS_Bind                 vg_vgs_bind
#define HI_MPI_SYS_UnBind               vg_vgs_unbind
#define HI_MPI_VO_DisableWbc            vg_wbc_disable
