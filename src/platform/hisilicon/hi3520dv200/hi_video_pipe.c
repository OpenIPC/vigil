/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hi_video_pipe.c — analog inputs: VI (BT656 2MUX 720p25) → VPSS for the
 * screen, and VI → VENC for the recorder.
 *
 * Each input's VPSS group (hi_video_pipe_grp) is bound to its VO tile by
 * the HAL, which places it like a network camera's (hal_cap_start).
 *
 * Written for vigil against the MPP V2.0.5.1 API. It handles 4 cameras x
 * 720p25 from a Nextchip NVP6114 or NVP6134 in BT656 2-mux mode, channels
 * 0/2/4/6 across VI devices 0 and 1, set up as the SDK's
 * SAMPLE_VI_MODE_4_720P does.
 *
 * Status: capture, display and encoding verified on a Xiongmai DVR
 * (NVP6134, a 720p AHD camera); recording to a disk not yet.
 */
#define _POSIX_C_SOURCE 200809L
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "hi_type.h"
#include "hi_common.h"
#include "hi_comm_sys.h"
#include "hi_comm_vb.h"
#include "hi_comm_vi.h"
#include "hi_comm_vpss.h"
#include "hi_comm_venc.h"
#include "hi_comm_rc.h"
#include "mpi_sys.h"
#include "mpi_vi.h"
#include "mpi_vpss.h"
#include "mpi_venc.h"

#include "hi_video_pipe.h"

/* PAYLOAD_TYPE_E is referenced by VENC_ATTR_S.enType in the V2.0.5.1
 * headers but the enum definition itself isn't shipped. We only need the
 * H.264 constant; values match Hisilicon's standard (== RTP payload types
 * per RFC 3551, with PT_H264=96). */
#ifndef PT_H264
#define PT_H264  96
#endif


/* Channels selected by the BT656 2MUX layout: dev 0 -> ch 0,2; dev 1 -> ch 4,6 */
/* Input n's VI channel and device: inputs 1-2 on device 0 (way 0, way 1:
 * channels 0, 2), 3-4 on device 1 (channels 4, 6), with the decoder's
 * port 1 carrying chid 0 (ad_setup). */
static const int g_vi_chn[HI_VIDEO_PIPE_CHANNELS] = { 0, 2, 4, 6 };
static const int g_vi_dev[HI_VIDEO_PIPE_CHANNELS] = { 0, 0, 1, 1 };
static const int g_vpss_grp[HI_VIDEO_PIPE_CHANNELS] = { 0, 1, 2, 3 };
#define VPSS_CHN_OUT    0      /* one output channel per group */

/* BT656 2-mux 720p device attributes as SAMPLE_VI_MODE_4_720P sets them:
 * these five fields only, and each device on its own byte of the VI bus
 * (dev 0 bits 31:24, dev 1 bits 23:16). bDataRev is the board's wiring:
 * vi_bringup finds it. */
static VI_DEV_ATTR_S dev_attr_720p_2mux(int dev, int rev)
{
    VI_DEV_ATTR_S a;
    memset(&a, 0, sizeof a);
    a.enIntfMode = VI_MODE_BT656;
    a.enWorkMode = VI_WORK_MODE_2Multiplex;
    a.au32CompMask[0] = dev ? 0x00FF0000 : 0xFF000000;
    a.enScanMode = VI_SCAN_PROGRESSIVE;
    a.s32AdChnId[0] = a.s32AdChnId[1] = a.s32AdChnId[2] = a.s32AdChnId[3] = -1;
    a.bDataRev = rev ? HI_TRUE : HI_FALSE;
    return a;
}

/* Track what we successfully brought up so teardown can be selective. */
static struct {
    int vi_devs_up;        /* bitmask of VI devs enabled (bit i for dev i) */
    int vi_chns_up;        /* bitmask of VI chns enabled (4 bits, idx into g_vi_chn) */
    int vpss_grps_up;      /* bitmask of VPSS grps created+started */
    int vpss_chns_up;      /* bitmask of VPSS display chns (chn 0) enabled */
    int venc_chns_up;      /* bitmask of VENC chns created+receiving */
    int bound_vi_vpss;     /* bitmask of VI->VPSS binds done */
    int bound_vi_venc;     /* bitmask of VI->VENC binds done */
} g_state;

/* VPSS on V2 has one output channel per group, which scales to the VO
 * tile; the encoder (no scaler of its own) takes VI's full picture
 * instead, bound straight to the VI channel. */
#define ENCODE_W        1280
#define ENCODE_H        720
#define ENCODE_FPS      25
#define ENCODE_BITRATE  2048   /* kbps per channel */
#define ENCODE_GOP      50

/* The NVP6134's own driver (open_nvp6134_ex, /dev/nc_vdec) starts every
 * channel as 1080p "no video" and both ports in 2-mux 1080p: the channels
 * are set to AHD 720p25 and the ports to 2-mux 720p here. (The NVP6114's
 * driver takes its mode as module parameters, set when it is loaded.)
 * The ioctl numbers, argument layouts (nvp6134_chn_mode, nvp6134_opt_mode)
 * and mode values are the GPL driver's own: OpenIPC/openhisilicon,
 * kernel/nvp6134c/common.h, built as open_nvp6134_ex.ko by OpenIPC's
 * hisilicon-opensdk package; the mode numbering matches its set_chnmode
 * and set_portmode switches. */
#define NC_VDEC_DEV            "/dev/nc_vdec"
#define NC_SET_CHNMODE         0x13
#define NC_SET_OUTPORTMODE     0x14
#define NC_VFMT_PAL            1
#define NC_CHMODE_AHD_720P     0x10
#define NC_PORTMODE_2MUX_HD    6

static void ad_setup(void)
{
    int fd = open(NC_VDEC_DEV, O_RDWR);
    if (fd < 0) return;
    int failed = 0;
    struct { unsigned char ch, vformat, chmode; } m;
    for (int c = 0; c < HI_VIDEO_PIPE_CHANNELS; ++c) {
        m.ch = (unsigned char)c;
        m.vformat = NC_VFMT_PAL;
        m.chmode = NC_CHMODE_AHD_720P;
        if (ioctl(fd, NC_SET_CHNMODE, &m) < 0) {
            fprintf(stderr, "nvp6134: channel %d mode failed\n", c);
            ++failed;
        }
    }
    /* The ports the driver itself uses for this chip (ID 0x90), as the
     * vendor's application does: 1 and 2, chid 0 and 1. */
    struct { unsigned char chip, port, mode, chid; } o[2] = {
        { 0, 1, NC_PORTMODE_2MUX_HD, 0 }, { 0, 2, NC_PORTMODE_2MUX_HD, 1 },
    };
    for (int i = 0; i < 2; ++i)
        if (ioctl(fd, NC_SET_OUTPORTMODE, &o[i]) < 0) {
            fprintf(stderr, "nvp6134: port %d mode failed\n", o[i].port);
            ++failed;
        }
    close(fd);
    if (failed) fprintf(stderr, "nvp6134: %d of 6 settings refused\n", failed);
    else fprintf(stderr, "nvp6134: inputs AHD 720p25, ports 2-mux 720p\n");
}

/* gpioi2c's byte access (OpenIPC/openhisilicon kernel/gpio_i2c, gpio_i2c.h):
 * the device address, register and value packed into one int. */
#define GPIO_I2C_DEV          "/dev/gpioi2c"
#define GPIO_I2C_READ_BYTE    _IOR('I', 0x01, int)
#define GPIO_I2C_WRITE_BYTE   _IOW('I', 0x02, int)

int hi_video_pipe_ad_present(void)
{
    int fd = open(GPIO_I2C_DEV, O_RDWR);
    if (fd < 0) return 0;
    int found = 0;
    /* Nextchip's decoders sit at 0x60-0x66 and keep their ID in bank 0,
     * register 0xF4; nothing there reads 0xff (or 0 from a held reset). */
    for (unsigned addr = 0x60; addr <= 0x66 && !found; addr += 2) {
        unsigned v = addr << 24 | 0xFFu << 16;          /* bank 0 */
        if (ioctl(fd, GPIO_I2C_WRITE_BYTE, &v) < 0) break;
        v = addr << 24 | 0xF4u << 16;
        if (ioctl(fd, GPIO_I2C_READ_BYTE, &v) < 0) break;
        found = (v & 0xff) != 0xff && (v & 0xff) != 0;
    }
    close(fd);
    return found;
}

static void vi_down(void)
{
    for (int i = 0; i < HI_VIDEO_PIPE_CHANNELS; ++i)
        if (g_state.vi_chns_up & (1 << i)) HI_MPI_VI_DisableChn(g_vi_chn[i]);
    for (int dev = 0; dev < 2; ++dev)
        if (g_state.vi_devs_up & (1 << dev)) HI_MPI_VI_DisableDev(dev);
    g_state.vi_chns_up = g_state.vi_devs_up = 0;
}

/* A decoder sends frames (black ones without a camera), so a VI that has
 * counted no frame interrupt on any channel after this long is reading
 * the bus in the wrong bit order. */
#define VI_PROBE_MS 600

static int vi_frames_seen(void)
{
    for (int i = 0; i < HI_VIDEO_PIPE_CHANNELS; ++i) {
        VI_CHN_STAT_S st;
        if ((g_state.vi_chns_up & (1 << i)) && HI_MPI_VI_Query(g_vi_chn[i], &st) == HI_SUCCESS && st.u32IntCnt)
            return 1;
    }
    return 0;
}

static int vi_up(int rev)
{
    HI_S32 rc;
    for (int dev = 0; dev < 2; ++dev) {
        VI_DEV_ATTR_S a = dev_attr_720p_2mux(dev, rev);
        if ((rc = HI_MPI_VI_SetDevAttr(dev, &a)) != HI_SUCCESS ||
            (rc = HI_MPI_VI_SetPortMode(dev, VI_PORTMODE_720P)) != HI_SUCCESS ||
            (rc = HI_MPI_VI_EnableDev(dev)) != HI_SUCCESS) {
            fprintf(stderr, "VI: dev %d 0x%x — skipping dev\n", dev, rc);
            continue;
        }
        g_state.vi_devs_up |= (1 << dev);
    }
    if (!g_state.vi_devs_up) return -1;

    /* Each device's second channel (2, 6) is on its way 1, and converts its
     * 4:2:2 to 4:2:0 itself, as SAMPLE_VI_MODE_4_720P sets them. */
    for (int i = 0; i < HI_VIDEO_PIPE_CHANNELS; ++i) {
        int chn = g_vi_chn[i], dev = g_vi_dev[i];
        if (!(g_state.vi_devs_up & (1 << dev))) continue;
        if (chn % 4) {
            VI_CHN_BIND_ATTR_S bind = { .ViDev = dev, .ViWay = 1 };
            HI_MPI_VI_ChnUnBind(chn);
            if ((rc = HI_MPI_VI_ChnBind(chn, &bind)) != HI_SUCCESS)
                fprintf(stderr, "VI: ChnBind(%d -> dev%d/way1) 0x%x\n", chn, dev, rc);
        }
        VI_CHN_ATTR_S a;
        memset(&a, 0, sizeof a);
        a.stCapRect.u32Width = a.stDestSize.u32Width = 1280;
        a.stCapRect.u32Height = a.stDestSize.u32Height = 720;
        a.enCapSel = VI_CAPSEL_BOTH;
        a.enPixFormat = PIXEL_FORMAT_YUV_SEMIPLANAR_420;
        a.s32SrcFrameRate = a.s32FrameRate = -1;
        if ((rc = HI_MPI_VI_SetChnAttr(chn, &a)) != HI_SUCCESS) {
            fprintf(stderr, "VI: SetChnAttr(%d) 0x%x\n", chn, rc);
            continue;
        }
        if (chn % 4 && (rc = HI_MPI_VI_EnableChn422to420(chn)) != HI_SUCCESS)
            fprintf(stderr, "VI: EnableChn422to420(%d) 0x%x\n", chn, rc);
        if ((rc = HI_MPI_VI_EnableChn(chn)) != HI_SUCCESS) {
            fprintf(stderr, "VI: EnableChn(%d) 0x%x\n", chn, rc);
            continue;
        }
        g_state.vi_chns_up |= (1 << i);
    }
    return g_state.vi_chns_up ? 0 : -1;
}

static int vi_bringup(void)
{
    ad_setup();
    for (int rev = 0; rev < 2; ++rev) {
        if (vi_up(rev) < 0) {
            vi_down();
            return -1;
        }
        struct timespec ts = { 0, 50 * 1000000L };
        for (int ms = 0; ms < VI_PROBE_MS && !vi_frames_seen(); ms += 50) nanosleep(&ts, NULL);
        if (vi_frames_seen()) {
            fprintf(stderr, "VI: frames on the bus%s\n", rev ? ", its bit order reversed" : "");
            return 0;
        }
        vi_down();
    }
    fprintf(stderr, "VI: no frame either bit order: no decoder output reaches VI\n");
    return -1;
}

static int vpss_bringup(void)
{
    HI_S32 rc;
    int got_any = 0;

    for (int i = 0; i < HI_VIDEO_PIPE_CHANNELS; ++i) {
        int grp = g_vpss_grp[i];

        VPSS_GRP_ATTR_S ga = {0};
        ga.u32MaxW   = 1280;
        ga.u32MaxH   = 720;
        ga.enPixFmt  = PIXEL_FORMAT_YUV_SEMIPLANAR_420;
        ga.bDrEn     = HI_FALSE;
        ga.bDbEn     = HI_FALSE;
        ga.bIeEn     = HI_FALSE;
        ga.bNrEn     = HI_TRUE;
        ga.bHistEn   = HI_FALSE;
        ga.enDieMode = VPSS_DIE_MODE_NODIE;

        rc = HI_MPI_VPSS_CreateGrp(grp, &ga);
        if (rc != HI_SUCCESS) {
            fprintf(stderr, "VPSS: CreateGrp(%d) 0x%x\n", grp, rc);
            continue;
        }
        g_state.vpss_grps_up |= (1 << i);

        /* SetChnAttr + EnableChn only: SetChnMode on V2 was seen to corrupt
         * libmpi state, and a later VENC_CreateGroup then segfaulted. */
        VPSS_CHN_ATTR_S ca = {0};
        ca.bSpEn      = HI_FALSE;
        ca.bFrameEn   = HI_FALSE;
        rc = HI_MPI_VPSS_SetChnAttr(grp, VPSS_CHN_OUT, &ca);
        if (rc != HI_SUCCESS) {
            fprintf(stderr, "VPSS: SetChnAttr(%d,%d) 0x%x\n", grp, VPSS_CHN_OUT, rc);
            continue;
        }

        rc = HI_MPI_VPSS_EnableChn(grp, VPSS_CHN_OUT);
        if (rc != HI_SUCCESS) {
            fprintf(stderr, "VPSS: EnableChn(%d,%d) 0x%x\n", grp, VPSS_CHN_OUT, rc);
            continue;
        }


        rc = HI_MPI_VPSS_StartGrp(grp);
        if (rc != HI_SUCCESS) {
            fprintf(stderr, "VPSS: StartGrp(%d) 0x%x\n", grp, rc);
            continue;
        }
        g_state.vpss_chns_up |= (1 << i);
        got_any = 1;
    }

    return got_any ? 0 : -1;
}

static int venc_bringup(void)
{
    HI_S32 rc;
    int got_any = 0;

    for (int i = 0; i < HI_VIDEO_PIPE_CHANNELS; ++i) {
        VENC_CHN_ATTR_S a = {0};
        a.stVeAttr.enType = (PAYLOAD_TYPE_E)PT_H264;
        a.stVeAttr.stAttrH264e = (VENC_ATTR_H264_S){
            /* MaxPic must match PicWidth/Height for this kmod or CreateChn
             * returns EN_ERR_ILLEGAL_PARAM.
             * KNOWN BLOCKER on the lab DVR: CreateChn fails 0xa007800c
             * (NOMEM) for every u32BufSize tried (86 KB .. 1 MiB) — libmpi
             * mmaps a buffer the h264e module allocated without the
             * user-mappable flag. Buffer size is not the cause. */
            .u32MaxPicWidth  = ENCODE_W,
            .u32MaxPicHeight = ENCODE_H,
            .u32BufSize      = ENCODE_W * ENCODE_H * 2,
            .u32Profile      = 0,                         /* baseline */
            .bByFrame        = HI_TRUE,
            .bField          = HI_FALSE,
            .bMainStream     = HI_TRUE,
            .u32Priority     = 0,
            .bVIField        = HI_FALSE,
            .u32PicWidth     = ENCODE_W,
            .u32PicHeight    = ENCODE_H,
        };
        a.stRcAttr.enRcMode = VENC_RC_MODE_H264CBR;
        a.stRcAttr.stAttrH264Cbr = (VENC_ATTR_H264_CBR_S){
            .u32Gop            = ENCODE_GOP,
            .u32StatTime       = 1,
            .u32ViFrmRate      = ENCODE_FPS,
            .fr32TargetFrmRate = ENCODE_FPS,
            .u32BitRate        = ENCODE_BITRATE,
            .u32FluctuateLevel = 0,
        };

        /* V2 hi3520dv200 gates VENC behind an intermediate HI_ID_GROUP
         * dispatcher; the SYS_Bind destination is HI_ID_GROUP[grp], not
         * HI_ID_VENC[chn]. The order the MPP API requires is:
         *   VENC_CreateGroup → CreateChn → RegisterChn(grp,chn) →
         *   SYS_Bind(VPSS, HI_ID_GROUP[grp]) → StartRecvPic
         * VENC_CreateGroup requires VB_CONF.u32MaxPoolCnt to be high
         * (vendor uses 128) — small caps OOB-segfault inside libmpi. */
        #define DVR_VENC_EXIST 0xA0078004
        rc = HI_MPI_VENC_CreateGroup(i);
        if (rc != HI_SUCCESS && rc != DVR_VENC_EXIST) fprintf(stderr, "VENC_CreateGroup(%d) 0x%x\n", i, rc);
        if (rc != HI_SUCCESS && rc != DVR_VENC_EXIST) continue;
        rc = HI_MPI_VENC_CreateChn(i, &a);
        if (rc != HI_SUCCESS && rc != DVR_VENC_EXIST) fprintf(stderr, "VENC_CreateChn(%d) 0x%x\n", i, rc);
        if (rc != HI_SUCCESS && rc != DVR_VENC_EXIST) continue;
        rc = HI_MPI_VENC_RegisterChn(i, i);
        if (rc != HI_SUCCESS && rc != DVR_VENC_EXIST) fprintf(stderr, "VENC_RegisterChn(%d) 0x%x\n", i, rc);
        if (rc != HI_SUCCESS && rc != DVR_VENC_EXIST) continue;
        /* StartRecvPic is deferred to venc_start_recv() after VPSS->VENC bind. */
        g_state.venc_chns_up |= (1 << i);
        got_any = 1;
    }
    return got_any ? 0 : -1;
}

static void venc_start_recv(void)
{
    HI_S32 rc;
    for (int i = 0; i < HI_VIDEO_PIPE_CHANNELS; ++i) {
        if (!(g_state.venc_chns_up & (1 << i))) continue;
        rc = HI_MPI_VENC_StartRecvPic(i);
        if (rc != HI_SUCCESS) {
            fprintf(stderr, "VENC: StartRecvPic(%d) 0x%x\n", i, rc);
            HI_MPI_VENC_DestroyChn(i);
            g_state.venc_chns_up &= ~(1 << i);
        }
    }
}

static void bind_vi_vpss(void)
{
    for (int i = 0; i < HI_VIDEO_PIPE_CHANNELS; ++i) {
        if (!(g_state.vi_chns_up & (1 << i))) continue;
        if (!(g_state.vpss_grps_up & (1 << i))) continue;

        MPP_CHN_S src = { .enModId = HI_ID_VIU, .s32DevId = g_vi_dev[i], .s32ChnId = g_vi_chn[i] };
        MPP_CHN_S dst = { .enModId = HI_ID_VPSS, .s32DevId = g_vpss_grp[i], .s32ChnId = 0 };
        HI_S32 rc = HI_MPI_SYS_Bind(&src, &dst);
        if (rc != HI_SUCCESS) {
            fprintf(stderr, "Bind VI(%d/%d) -> VPSS(%d): 0x%x\n",
                    g_vi_dev[i], g_vi_chn[i], g_vpss_grp[i], rc);
            continue;
        }
        g_state.bound_vi_vpss |= (1 << i);
    }
}

static void bind_vi_venc(void)
{
    for (int i = 0; i < HI_VIDEO_PIPE_CHANNELS; ++i) {
        if (!(g_state.vi_chns_up & (1 << i))) continue;
        if (!(g_state.venc_chns_up & (1 << i))) continue;

        /* V2 binds a source to the VENC GROUP, not to the VENC chn: the
         * GROUP routes frames to the chns registered to it (venc_bringup). */
        MPP_CHN_S src = { .enModId = HI_ID_VIU,   .s32DevId = g_vi_dev[i], .s32ChnId = g_vi_chn[i] };
        MPP_CHN_S dst = { .enModId = HI_ID_GROUP, .s32DevId = i,     .s32ChnId = 0 };
        HI_S32 rc = HI_MPI_SYS_Bind(&src, &dst);
        if (rc != HI_SUCCESS) {
            fprintf(stderr, "Bind VI(%d) -> VENC(%d): 0x%x\n", g_vi_chn[i], i, rc);
            continue;
        }
        g_state.bound_vi_venc |= (1 << i);
    }
}

int hi_video_pipe_start(void)
{
    fprintf(stderr, "video_pipe: VENC bring-up (H.264 baseline %dx%d CBR %dkbps)\n",
            ENCODE_W, ENCODE_H, ENCODE_BITRATE);
    if (venc_bringup() < 0)
        fprintf(stderr, "video_pipe: VENC bring-up failed — recording disabled\n");
    if (vi_bringup() < 0)
        return -1;
    if (vpss_bringup() < 0)
        return -1;
    bind_vi_vpss();
    bind_vi_venc();
    venc_start_recv();
    return 0;
}

int hi_video_pipe_grp(int in)
{
    /* vpss_chns_up: the group's channel enabled and the group started */
    return in >= 0 && in < HI_VIDEO_PIPE_CHANNELS && (g_state.vpss_chns_up & (1 << in)) ? g_vpss_grp[in] : -1;
}

void hi_video_pipe_stop(void)
{
    /* Unbind VI -> VENC GROUP */
    for (int i = 0; i < HI_VIDEO_PIPE_CHANNELS; ++i) {
        if (!(g_state.bound_vi_venc & (1 << i))) continue;
        MPP_CHN_S src = { .enModId = HI_ID_VIU,   .s32DevId = g_vi_dev[i], .s32ChnId = g_vi_chn[i] };
        MPP_CHN_S dst = { .enModId = HI_ID_GROUP, .s32DevId = i,     .s32ChnId = 0 };
        HI_MPI_SYS_UnBind(&src, &dst);
    }
    /* Stop / unregister / destroy VENC chns + their groups */
    for (int i = 0; i < HI_VIDEO_PIPE_CHANNELS; ++i) {
        if (!(g_state.venc_chns_up & (1 << i))) continue;
        HI_MPI_VENC_StopRecvPic(i);
        HI_MPI_VENC_UnRegisterChn(i);
        HI_MPI_VENC_DestroyChn(i);
        HI_MPI_VENC_DestroyGroup(i);
    }
    /* Unbind VI -> VPSS */
    for (int i = 0; i < HI_VIDEO_PIPE_CHANNELS; ++i) {
        if (!(g_state.bound_vi_vpss & (1 << i))) continue;
        MPP_CHN_S src = { .enModId = HI_ID_VIU,  .s32DevId = g_vi_dev[i], .s32ChnId = g_vi_chn[i] };
        MPP_CHN_S dst = { .enModId = HI_ID_VPSS, .s32DevId = g_vpss_grp[i], .s32ChnId = 0 };
        HI_MPI_SYS_UnBind(&src, &dst);
    }
    /* Stop / destroy VPSS grps (chn 0 is the only one on V2). */
    for (int i = 0; i < HI_VIDEO_PIPE_CHANNELS; ++i) {
        if (g_state.vpss_chns_up & (1 << i)) HI_MPI_VPSS_DisableChn(g_vpss_grp[i], VPSS_CHN_OUT);
        if (g_state.vpss_grps_up & (1 << i)) {
            HI_MPI_VPSS_StopGrp(g_vpss_grp[i]);
            HI_MPI_VPSS_DestroyGrp(g_vpss_grp[i]);
        }
    }
    vi_down();

    memset(&g_state, 0, sizeof g_state);
}
