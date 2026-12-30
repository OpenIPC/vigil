/* SPDX-License-Identifier: GPL-3.0-or-later */
/* fy_names.h — the shared HiSilicon HAL's names on Molchip's FY01:
 * the FY01 SDK's API is HiMPP V3's with FY_ for HI_ (the same calls,
 * structures and order of use), so the shared files are compiled as they
 * are against its headers. Only the names those files use. What differs
 * has a file of its own: the scaler (fy_vgs.h), moving a tile (fy_vo.h), the
 * sound (hi_comm_aio.h), HDMI (mpi_hdmi.h). */
#ifndef FY_NAMES_H
#define FY_NAMES_H

#include "fy_vgs.h"
#include "fy_vo.h"

#define FBIOGET_CAPABILITY_HIFB      FBIOGET_CAPABILITY_FYFB
#define FBIOPUT_ALPHA_HIFB           FBIOPUT_ALPHA_FYFB
#define FBIOPUT_COLORKEY_HIFB        FBIOPUT_COLORKEY_FYFB
#define FBIOPUT_SCREEN_ORIGIN_HIFB   FBIOPUT_SCREEN_ORIGIN_FYFB
#define FBIOPUT_SHOW_HIFB            FBIOPUT_SHOW_FYFB
#define HIFB_ALPHA_S                 FYFB_ALPHA_S
#define HIFB_CAPABILITY_S            FYFB_CAPABILITY_S
#define HIFB_COLORKEY_S              FYFB_COLORKEY_S
#define HIFB_FMT_ARGB8888            FYFB_FMT_ARGB8888
#define HIFB_POINT_S                 FYFB_POINT_S
#define HI_BOOL                      FY_BOOL
#define HI_FAILURE                   FY_FAILURE
#define HI_FALSE                     FY_FALSE
#define HI_ID_VDEC                   FY_ID_VDEC
#define HI_ID_VENC                   FY_ID_VENC
#define HI_ID_VOU                    FY_ID_VOU
#define HI_ID_VPSS                   FY_ID_VPSS
#define HI_MPI_SYS_Exit              FY_MPI_SYS_Exit
#define HI_MPI_SYS_Init              FY_MPI_SYS_Init
#define HI_MPI_SYS_MflushCache       FY_MPI_SYS_MflushCache
#define HI_MPI_SYS_Mmap              FY_MPI_SYS_Mmap
#define HI_MPI_SYS_MmapCache         FY_MPI_SYS_MmapCache
#define HI_MPI_SYS_Munmap            FY_MPI_SYS_Munmap
#define HI_MPI_SYS_SetConf           FY_MPI_SYS_SetConf
#define HI_MPI_VB_CreatePool         FY_MPI_VB_CreatePool
#define HI_MPI_VB_DestroyPool        FY_MPI_VB_DestroyPool
#define HI_MPI_VB_Exit               FY_MPI_VB_Exit
#define HI_MPI_VB_GetBlock           FY_MPI_VB_GetBlock
#define HI_MPI_VB_Handle2PhysAddr    FY_MPI_VB_Handle2PhysAddr
#define HI_MPI_VB_Handle2PoolId      FY_MPI_VB_Handle2PoolId
#define HI_MPI_VB_Init               FY_MPI_VB_Init
#define HI_MPI_VB_ReleaseBlock       FY_MPI_VB_ReleaseBlock
#define HI_MPI_VB_SetConf            FY_MPI_VB_SetConf
#define HI_MPI_VDEC_CreateChn        FY_MPI_VDEC_CreateChn
#define HI_MPI_VDEC_DestroyChn       FY_MPI_VDEC_DestroyChn
#define HI_MPI_VDEC_GetChnParam      FY_MPI_VDEC_GetChnParam
#define HI_MPI_VDEC_GetProtocolParam FY_MPI_VDEC_GetProtocolParam
#define HI_MPI_VDEC_Query            FY_MPI_VDEC_Query
#define HI_MPI_VDEC_ResetChn         FY_MPI_VDEC_ResetChn
#define HI_MPI_VDEC_SendStream       FY_MPI_VDEC_SendStream
#define HI_MPI_VDEC_SetChnParam      FY_MPI_VDEC_SetChnParam
#define HI_MPI_VDEC_SetChnVBCnt      FY_MPI_VDEC_SetChnVBCnt
#define HI_MPI_VDEC_SetDisplayMode   FY_MPI_VDEC_SetDisplayMode
#define HI_MPI_VDEC_SetProtocolParam FY_MPI_VDEC_SetProtocolParam
#define HI_MPI_VDEC_StartRecvStream  FY_MPI_VDEC_StartRecvStream
#define HI_MPI_VDEC_StopRecvStream   FY_MPI_VDEC_StopRecvStream
#define HI_MPI_VENC_CreateChn        FY_MPI_VENC_CreateChn
#define HI_MPI_VENC_DestroyChn       FY_MPI_VENC_DestroyChn
#define HI_MPI_VENC_GetFd            FY_MPI_VENC_GetFd
#define HI_MPI_VENC_GetJpegParam     FY_MPI_VENC_GetJpegParam
#define HI_MPI_VENC_GetStream        FY_MPI_VENC_GetStream
#define HI_MPI_VENC_Query            FY_MPI_VENC_Query
#define HI_MPI_VENC_ReleaseStream    FY_MPI_VENC_ReleaseStream
#define HI_MPI_VENC_SendFrame        FY_MPI_VENC_SendFrame
#define HI_MPI_VENC_SetJpegParam     FY_MPI_VENC_SetJpegParam
#define HI_MPI_VENC_StartRecvPic     FY_MPI_VENC_StartRecvPic
#define HI_MPI_VENC_StopRecvPic      FY_MPI_VENC_StopRecvPic
#define HI_MPI_VO_BindGraphicLayer   FY_MPI_VO_BindGraphicLayer
#define HI_MPI_VO_Disable            FY_MPI_VO_Disable
#define HI_MPI_VO_DisableVideoLayer  FY_MPI_VO_DisableVideoLayer
#define HI_MPI_VO_DisableWbc         FY_MPI_VO_DisableWbc
#define HI_MPI_VO_Enable             FY_MPI_VO_Enable
#define HI_MPI_VO_EnableVideoLayer   FY_MPI_VO_EnableVideoLayer
#define HI_MPI_VO_EnableWbc          FY_MPI_VO_EnableWbc
#define HI_MPI_VO_GetChnParam        FY_MPI_VO_GetChnParam
#define HI_MPI_VO_GetGraphicLayerCSC FY_MPI_VO_GetGraphicLayerCSC
#define HI_MPI_VO_GetVideoLayerCSC   FY_MPI_VO_GetVideoLayerCSC
#define HI_MPI_VO_ReleaseChnFrame    FY_MPI_VO_ReleaseChnFrame
#define HI_MPI_VO_SetChnParam        FY_MPI_VO_SetChnParam
#define HI_MPI_VO_SetDispBufLen      FY_MPI_VO_SetDispBufLen
#define HI_MPI_VO_SetGraphicLayerCSC FY_MPI_VO_SetGraphicLayerCSC
#define HI_MPI_VO_SetPubAttr         FY_MPI_VO_SetPubAttr
#define HI_MPI_VO_SetVideoLayerAttr  FY_MPI_VO_SetVideoLayerAttr
#define HI_MPI_VO_SetVideoLayerCSC   FY_MPI_VO_SetVideoLayerCSC
#define HI_MPI_VO_SetWbcAttr         FY_MPI_VO_SetWbcAttr
#define HI_MPI_VO_SetWbcSource       FY_MPI_VO_SetWbcSource
#define HI_MPI_VO_UnBindGraphicLayer FY_MPI_VO_UnBindGraphicLayer
#define HI_S32                       FY_S32
#define HI_SUCCESS                   FY_SUCCESS
#define HI_TRUE                      FY_TRUE
#define HI_U32                       FY_U32
#define HI_U8                        FY_U8

#endif /* FY_NAMES_H */
