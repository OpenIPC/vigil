/* SPDX-License-Identifier: GPL-3.0-or-later */
/* fy_hdmi.c — the HiSilicon SDK's HDMI calls (mpi_hdmi.h) on FY01, where
 * the transmitter belongs to VO: it follows the VO device's timing by
 * itself (VO_INTF_HDMI in its interfaces), so starting and stopping it has
 * nothing to do; its sound's rate and the monitor's EDID are VO calls. */
#include "mpi_hdmi.h"

#include <string.h>

#include "mpi_vo.h"

#define VO_DEV_HDMI 0

FY_S32 HI_MPI_HDMI_Init(void) { return FY_SUCCESS; }
FY_S32 HI_MPI_HDMI_DeInit(void) { return FY_SUCCESS; }
FY_S32 HI_MPI_HDMI_Open(HI_HDMI_ID_E id) { (void)id; return FY_SUCCESS; }
FY_S32 HI_MPI_HDMI_Close(HI_HDMI_ID_E id) { (void)id; return FY_SUCCESS; }
FY_S32 HI_MPI_HDMI_Start(HI_HDMI_ID_E id) { (void)id; return FY_SUCCESS; }
FY_S32 HI_MPI_HDMI_Stop(HI_HDMI_ID_E id) { (void)id; return FY_SUCCESS; }

FY_S32 HI_MPI_HDMI_GetAttr(HI_HDMI_ID_E id, HI_HDMI_ATTR_S *a)
{
    (void)id;
    memset(a, 0, sizeof *a);
    return FY_SUCCESS;
}

FY_S32 HI_MPI_HDMI_SetAttr(HI_HDMI_ID_E id, const HI_HDMI_ATTR_S *a)
{
    (void)id;
    if (!a->bEnableAudio) return FY_SUCCESS;
    VO_HDMI_AUDIO_S s = { .enSampleRate = (VO_SAMPLE_RATE_E)a->enSampleRate };
    return FY_MPI_VO_SetHdmiAudio(VO_DEV_HDMI, &s);
}

/* The EDID's first detailed timing, the monitor's preferred mode, as one
 * of the formats; NONE when it is another. */
static HI_HDMI_VIDEO_FMT_E edid_native(const FY_U8 *e)
{
    static const struct { unsigned w, h, hz; HI_HDMI_VIDEO_FMT_E f; } k[] = {
        { 1280, 720, 60, HI_HDMI_VIDEO_FMT_720P_60 },   { 1280, 720, 50, HI_HDMI_VIDEO_FMT_720P_50 },
        { 1920, 1080, 60, HI_HDMI_VIDEO_FMT_1080P_60 }, { 1920, 1080, 50, HI_HDMI_VIDEO_FMT_1080P_50 },
        { 1280, 1024, 60, HI_HDMI_VIDEO_FMT_VESA_1280X1024_60 },
        { 1440, 900, 60, HI_HDMI_VIDEO_FMT_VESA_1440X900_60 },
    };
    const FY_U8 *t = e + 54;
    unsigned clk = (t[0] | t[1] << 8) * 10000u;
    unsigned w = t[2] | (t[4] & 0xf0) << 4, hb = t[3] | (t[4] & 0x0f) << 8;
    unsigned h = t[5] | (t[7] & 0xf0) << 4, vb = t[6] | (t[7] & 0x0f) << 8;
    if (!clk || !w || !h || (t[17] & 0x80)) return HI_HDMI_VIDEO_FMT_NONE;     /* no timing, or interlaced */
    unsigned total = (w + hb) * (h + vb), hz = (clk + total / 2) / total;
    for (unsigned i = 0; i < sizeof k / sizeof k[0]; ++i)
        if (k[i].w == w && k[i].h == h && k[i].hz == hz) return k[i].f;
    /* A faster monitor (75, 144 Hz) takes its own size at 60 too. */
    for (unsigned i = 0; i < sizeof k / sizeof k[0]; ++i)
        if (k[i].w == w && k[i].h == h && k[i].hz == 60 && hz > 60) return k[i].f;
    return HI_HDMI_VIDEO_FMT_NONE;
}

FY_S32 HI_MPI_HDMI_GetSinkCapability(HI_HDMI_ID_E id, HI_HDMI_SINK_CAPABILITY_S *cap)
{
    (void)id;
    static const FY_U8 head[8] = { 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0 };
    memset(cap, 0, sizeof *cap);
    /* A monitor is there when its EDID is: FY_MPI_VO_QueryDevIntfStatus
     * does not support HDMI (0xa00f8008). */
    VO_HDMI_EDID_S e;
    memset(&e, 0, sizeof e);
    if (FY_MPI_VO_GetHdmiEDID(VO_DEV_HDMI, &e) != FY_SUCCESS || !e.bValid || e.u32Len < 128 ||
        memcmp(e.u8Data, head, sizeof head) != 0)
        return FY_SUCCESS;
    FY_U8 sum = 0;
    for (int i = 0; i < 128; ++i) sum = (FY_U8)(sum + e.u8Data[i]);
    if (sum) return FY_SUCCESS;                     /* read badly */
    cap->bConnected = cap->bIsRealEDID = FY_TRUE;
    cap->enNativeVideoFormat = edid_native(e.u8Data);
    return FY_SUCCESS;
}
