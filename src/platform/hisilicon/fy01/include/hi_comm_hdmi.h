/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hi_comm_hdmi.h — the HiSilicon SDK's HDMI types, as far as the shared
 * files use them, for FY01, whose SDK has no HDMI module: VO drives the
 * transmitter (fy_hdmi.c has the calls). The attributes FY01 has no
 * control for are taken and not used. */
#pragma once
#include "fy_comm_vo.h"
#include "fy_names.h"

typedef enum { HI_HDMI_ID_0 } HI_HDMI_ID_E;
typedef enum {
    HI_HDMI_VIDEO_FMT_NONE,
    HI_HDMI_VIDEO_FMT_720P_60, HI_HDMI_VIDEO_FMT_720P_50,
    HI_HDMI_VIDEO_FMT_1080P_60, HI_HDMI_VIDEO_FMT_1080P_50,
    HI_HDMI_VIDEO_FMT_VESA_1280X1024_60, HI_HDMI_VIDEO_FMT_VESA_1440X900_60,
} HI_HDMI_VIDEO_FMT_E;
enum { HI_HDMI_VIDEO_MODE_YCBCR444, HI_HDMI_DEEP_COLOR_OFF, HI_HDMI_BIT_DEPTH_16, HI_HDMI_SND_INTERFACE_I2S,
       HI_HDMI_FORCE_HDMI, HI_HDMI_SAMPLE_RATE_48K = 48000 };

typedef struct {
    FY_BOOL bEnableHdmi, bEnableVideo, bxvYCCMode, bEnableAudio, bIsMultiChannel, bEnableAviInfoFrame,
            bEnableAudInfoFrame, bEnableSpdInfoFrame, bEnableMpegInfoFrame, bDebugFlag, bHDCPEnable, b3DEnable;
    HI_HDMI_VIDEO_FMT_E enVideoFmt;
    int enVidOutMode, enDeepColorMode, enBitDepth, enSoundIntf, enSampleRate, enDefaultMode;
    FY_U8 u8DownSampleParm, u8I2SCtlVbit;
} HI_HDMI_ATTR_S;

typedef struct {
    FY_BOOL bConnected, bIsRealEDID;
    HI_HDMI_VIDEO_FMT_E enNativeVideoFormat;    /* HI_HDMI_VIDEO_FMT_NONE: none of the above */
} HI_HDMI_SINK_CAPABILITY_S;
