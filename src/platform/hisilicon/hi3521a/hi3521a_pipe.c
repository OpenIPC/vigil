/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hi3521a_pipe.c — analog inputs on Hi3521A / Hi3520DV300 (hi_cap.h).
 *
 * The board's decoder chips are vigil's own (src/platform/afe, common/
 * afe_host.c), on the SoC's I2C controller through Linux i2c-dev
 * (/dev/i2c-0: the SDK's decoder drivers sit on that bus too, and the
 * kernel has I2C_CHARDEV), in the transfers its i2c-hisilicon driver
 * takes (afe_i2c_open_hisi) -- or, where the firmware found the decoder
 * only on two GPIOs it bit-banges and loaded the gpioi2c driver for them
 * (/dev/gpioi2c: Xiongmai's AHB7004T-MH-V2 crosses SCL and SDA on the I2C0
 * pads, which the controller then cannot drive), through that driver
 * (afe_i2c_open_gpioi2c). VI takes the chips' ports on its BT.656 devices
 * as the plan says (hi3521a_plan.c), the bus's bit order found by trying.
 * Per input, as the SDK's sample_venc and sample_vio wire it:
 *
 *   VI chn -> VPSS grp HI3521A_VPSS_ANALOG + in
 *               chn 0 (user mode, the picture's size) -> VENC in (main), and the JPEG channel on demand
 *               chn 1 (user mode, a quarter)          -> VENC HI3521A_VENC_SUB + in (record_sub)
 *               chn 2 (auto: VO's tile size)          -> VO chn (bound by the HAL)
 *
 * Written against Hi3521A_SDK_V1.0.5.0's headers and samples
 * (sample_comm_vi.c's VI device attributes and channel numbering,
 * sample_venc.c's main and sub-streams, SAMPLE_COMM_VENC_SnapStart /
 * SnapProcess for the JPEG). Not run: there is no Hi3521A board here, and
 * qemu-bench's hi3521a machine has no VI, VPSS or encoder.
 */
#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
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

#include "afe_plan.h"
#include "hi_cap.h"
#include "hi3521a_plan.h"

#define SOC            "hi3521a"
#define I2C_BUS        "/dev/i2c-0"
#define GPIO_I2C_DEV   "/dev/gpioi2c"
#define VPSS_CHN_ENC   0            /* the main encoder's and the snapshots' (user mode, full size) */
#define VPSS_CHN_SUB   1            /* the sub-stream's (user mode, a quarter) */
#define VPSS_CHN_TILE  2            /* the tile's (auto: VO's size); VO HD in sample_vio */
#define ENCODE_GOP_S   2

#ifdef HI3521A_MODEL_DV300
static const hi3521a_model_t k_model = HI3521A_MODEL_HI3520DV300;
#else
static const hi3521a_model_t k_model = HI3521A_MODEL_HI3521A;
#endif

_Static_assert(HI_CAP_IN_MAX >= HI3521A_IN_MAX && HI_CAP_POOLS >= HI3521A_POOLS, "hi_cap.h's room");

/* The decoders' bus: the firmware's bit-banged one when it loaded it, the
 * I2C0 controller otherwise (NULL is afe_host_probe's gpioi2c). */
static const char *afe_bus(void) { return access(GPIO_I2C_DEV, F_OK) == 0 ? NULL : I2C_BUS; }

void hi_cap_budget(hal_mode_budget_t *b)
{
    afe_host_probe(SOC, afe_bus(), I2C_BUS, 1, k_model == HI3521A_MODEL_HI3520DV300 ? hi3520dv300_wire : hi3521a_wire);
    int n;
    const afe_dev_t *devs = afe_host_chips(&n);
    hi3521a_budget(b, k_model, devs, n);
}

const char *hi_cap_class(hal_fmt_t f) { return hi3521a_class(f); }

/* The plan for `inputs` at class `cls` from the chips' capabilities, at
 * the model's first clocking they take (hi3521a_port_limits), its limits
 * in *mk, *md. 0, or -1. */
static int plan_clocked(const char *cls, int inputs, afe_plan_t *p, unsigned *mk, unsigned *md)
{
    /* VIGIL_VI_CLOCK=dual: 148.5 MHz on both edges first, to try it on a
     * board without another build. */
    const char *e = getenv("VIGIL_VI_CLOCK");
    int dual = e && !strcmp(e, "dual");
    for (int k = 0; cls && hi3521a_port_limits(k_model, k, dual, mk, md) == 0; ++k)
        if (afe_host_plan(cls, inputs, *mk, *md, hi3521a_ports(k_model), p) == 0) return 0;
    return -1;
}

/* The plan for mode `m`'s analog part from the chips' capabilities. */
static int plan_for(const hal_run_mode_t *m, hi3521a_vi_t *vi)
{
    afe_plan_t p;
    unsigned mk, md;
    const char *cls = hi3521a_class(m->afmt);
    if (m->analog < 1 || !cls) return -1;
    if (plan_clocked(cls, m->analog, &p, &mk, &md) < 0) return -1;
    return hi3521a_vi(&p, k_model, vi);
}

int hi_cap_pools(const hal_run_mode_t *m, hi_cap_pool_t *out, int max)
{
    hi3521a_vi_t vi;
    if (plan_for(m, &vi) < 0) return 0;
    hi3521a_pool_t pools[HI3521A_POOLS];
    int n = hi3521a_pools(&vi, m->sub, pools);
    if (n > max) n = max;
    for (int i = 0; i < n; ++i) out[i] = (hi_cap_pool_t){ pools[i].size, pools[i].count };
    return n;
}

/* ---- VI ---------------------------------------------------------------------- */

static hi3521a_vi_t g_vi;           /* the plan in force (n 0: not up) */
static int g_sub;                   /* the groups' sub-stream channels enabled */

static struct {
    unsigned vi_devs;               /* VI devices enabled */
    unsigned vi_chns;               /* bit per input: its VI channel enabled */
    unsigned vpss;                  /* ... its VPSS group created */
    unsigned vpss_up;               /* ... and started */
    unsigned vpss_sub;              /* ... its sub-stream's VPSS channel enabled */
    unsigned bound_vpss;            /* ... VI bound to the group */
    unsigned venc;                  /* ... its main encoder created */
    unsigned bound_venc;            /* ... and bound to the group */
    unsigned venc_sub;              /* ... its sub-stream's encoder, bound */
} g_up;

static void vi_down(void)
{
    for (int i = 0; i < g_vi.n; ++i)
        if (g_up.vi_chns & (1u << i)) HI_MPI_VI_DisableChn(g_vi.in[i].chn);
    for (int dev = 0; dev < HI3521A_VI_DEVS; ++dev)
        if (g_up.vi_devs & (1u << dev)) HI_MPI_VI_DisableDev(dev);
    g_up.vi_chns = g_up.vi_devs = 0;
}

/* A device's attributes as the SDK's DEV_ATTR_6114_720P_2MUX_BASE and
 * DEV_ATTR_BT656D1_4MUX set them, the work mode the plan's, each device on
 * its own byte of the VI bus (SAMPLE_COMM_VI_SetMask: device k bits
 * 8k+7:8k). bDataRev is the board's wiring. */
static VI_DEV_ATTR_S dev_attr(int dev, int rev)
{
    VI_DEV_ATTR_S a;
    memset(&a, 0, sizeof a);
    a.enIntfMode = VI_MODE_BT656;
    a.enWorkMode = g_vi.mux == 4 ? VI_WORK_MODE_4Multiplex : g_vi.mux == 2 ? VI_WORK_MODE_2Multiplex
                                                                         : VI_WORK_MODE_1Multiplex;
    a.au32CompMask[0] = 0xFFu << (8 * (dev % 4));
    /* Two 1080P a port: 297 MHz of data on both edges of 148.5 (the
     * SDK's SAMPLE_VI_MODE_8_1080P, VI_CLK_EDGE_DOUBLE). */
    /* VIGIL_VI_EDGE=down: one edge, the falling one (for finding the edge a
     * board's wiring needs: VI's code errors, /proc/umap/vi ccErrN). */
    const char *edge = getenv("VIGIL_VI_EDGE");
    a.enClkEdge = g_vi.dual_edge ? VI_CLK_EDGE_DOUBLE
                : edge && !strcmp(edge, "down") ? VI_CLK_EDGE_SINGLE_DOWN : VI_CLK_EDGE_SINGLE_UP;
    a.s32AdChnId[0] = a.s32AdChnId[1] = a.s32AdChnId[2] = a.s32AdChnId[3] = -1;
    a.enDataSeq = VI_INPUT_DATA_YVYU;
    a.stSynCfg.enVsync = VI_VSYNC_FIELD;
    a.stSynCfg.enVsyncNeg = VI_VSYNC_NEG_HIGH;
    a.stSynCfg.enHsync = VI_HSYNC_VALID_SINGNAL;
    a.stSynCfg.enHsyncNeg = VI_HSYNC_NEG_HIGH;
    a.stSynCfg.enVsyncValid = VI_VSYNC_VALID_SINGAL;
    a.stSynCfg.enVsyncValidNeg = VI_VSYNC_VALID_NEG_HIGH;
    a.enDataPath = VI_PATH_BYPASS;
    a.enInputDataType = VI_DATA_TYPE_YUV;
    a.bDataRev = rev ? HI_TRUE : HI_FALSE;
    return a;
}

/* The largest picture an input may send: the plan's. VPSS's groups are
 * sized for it (a 1280-wide allowance for 720P cameras in a 1080N Mode
 * left the AHB7004T-MH-V2's eighth encoder short of media memory), and
 * afe_host sends a smaller camera whole only within it (afe_host_max). */
static unsigned vpss_max_w(void) { return g_vi.w; }
static unsigned vpss_max_h(void) { return g_vi.h; }

/* Input i's VI channel at its own capture. */
static VI_CHN_ATTR_S chn_attr(int i)
{
    VI_CHN_ATTR_S a;
    memset(&a, 0, sizeof a);
    a.stCapRect.u32Width = a.stDestSize.u32Width = g_vi.in[i].w;
    a.stCapRect.u32Height = a.stDestSize.u32Height = g_vi.in[i].h;
    /* Sofia's 1080N: 944 wide from x 16 (the decoder's first pixels are
     * not picture); VPSS scales it to the encoder's 960. */
    if (g_vi.crop_n && g_vi.in[i].w == 960 && g_vi.in[i].h == 1080) {
        a.stCapRect.s32X = 16;
        a.stCapRect.u32Width = a.stDestSize.u32Width = 944;
    }
    a.enCapSel = VI_CAPSEL_BOTH;
    a.enScanMode = g_vi.interlaced ? VI_SCAN_INTERLACED : VI_SCAN_PROGRESSIVE;
    a.enPixFormat = PIXEL_FORMAT_YUV_SEMIPLANAR_420;
    a.s32SrcFrameRate = a.s32DstFrameRate = -1;
    return a;
}

/* afe_host: input `in`'s camera's picture changed (its own format in its
 * slot): its VI channel captures that, VPSS scales it to the encoder's
 * and the tile's as before. From the signal thread, under afe_host's lock.
 * -1 when VI refused it: the channel back at its last size, enabled, and
 * that size kept, for afe_host to put the chip back. */
static int vi_resize(int in, const afe_host_pic_t *pic)
{
    unsigned w = pic->w, h = pic->h;
    if (in < 0 || in >= g_vi.n || !(g_up.vi_chns & (1u << in))) return 0;
    if (g_vi.in[in].w == w && g_vi.in[in].h == h) return 0;
    if (w > vpss_max_w() || h > vpss_max_h()) return -1;
    unsigned ow = g_vi.in[in].w, oh = g_vi.in[in].h;
    int chn = g_vi.in[in].chn;
    VI_CHN_ATTR_S old = chn_attr(in);
    g_vi.in[in].w = w;
    g_vi.in[in].h = h;
    VI_CHN_ATTR_S a = chn_attr(in);
    HI_S32 rc;
    HI_MPI_VI_DisableChn(chn);
    if ((rc = HI_MPI_VI_SetChnAttr(chn, &a)) == HI_SUCCESS && (rc = HI_MPI_VI_EnableChn(chn)) == HI_SUCCESS) {
        fprintf(stderr, SOC ": input %d: VI channel %d at %ux%u\n", in + 1, chn, w, h);
        return 0;
    }
    fprintf(stderr, SOC ": input %d: VI channel %d at %ux%u: 0x%x, back at %ux%u\n", in + 1, chn, w, h, rc, ow, oh);
    g_vi.in[in].w = ow;
    g_vi.in[in].h = oh;
    HI_MPI_VI_DisableChn(chn);
    HI_MPI_VI_SetChnAttr(chn, &old);
    HI_MPI_VI_EnableChn(chn);
    return -1;
}

static int vi_up(int rev)
{
    HI_S32 rc;
    for (int dev = 0; dev < HI3521A_VI_DEVS; ++dev) {
        if (!(g_vi.devs & (1u << dev))) continue;
        VI_DEV_ATTR_S a = dev_attr(dev, rev);
        if ((rc = HI_MPI_VI_SetDevAttr(dev, &a)) != HI_SUCCESS || (rc = HI_MPI_VI_EnableDev(dev)) != HI_SUCCESS) {
            fprintf(stderr, SOC ": VI device %d 0x%x, skipped\n", dev, rc);
            continue;
        }
        g_up.vi_devs |= 1u << dev;
    }
    if (!g_up.vi_devs) return -1;
    for (int i = 0; i < g_vi.n; ++i) {
        int chn = g_vi.in[i].chn, dev = g_vi.in[i].dev;
        if (!(g_up.vi_devs & (1u << dev))) continue;
        /* In 2-mux a device's second way is channel 4k+2, bound to it
         * (SAMPLE_COMM_VI_Start for SAMPLE_VI_MODE_8_720P). */
        if (g_vi.in[i].way) {
            VI_CHN_BIND_ATTR_S bind = { .ViDev = dev, .ViWay = g_vi.in[i].way };
            HI_MPI_VI_UnBindChn(chn);
            if ((rc = HI_MPI_VI_BindChn(chn, &bind)) != HI_SUCCESS)
                fprintf(stderr, SOC ": VI BindChn(%d -> dev %d way %d) 0x%x\n", chn, dev, g_vi.in[i].way, rc);
        }
        unsigned w, h;
        if (afe_host_input_size(i, &w, &h) == 0 && w && h && w <= vpss_max_w() && h <= vpss_max_h()) {
            g_vi.in[i].w = w;
            g_vi.in[i].h = h;
        }
        VI_CHN_ATTR_S a = chn_attr(i);
        if ((rc = HI_MPI_VI_SetChnAttr(chn, &a)) != HI_SUCCESS || (rc = HI_MPI_VI_EnableChn(chn)) != HI_SUCCESS) {
            fprintf(stderr, SOC ": VI channel %d %ux%u 0x%x\n", chn, g_vi.in[i].w, g_vi.in[i].h, rc);
            continue;
        }
        g_up.vi_chns |= 1u << i;
    }
    return g_up.vi_chns ? 0 : -1;
}

/* A decoder chip sends frames (black ones without a camera), so a VI that
 * has counted no frame interrupt on any channel after this long reads the
 * bus in the wrong bit order (Xiongmai wires it reversed on Hi3520D
 * boards; on these it is not known). */
#define VI_PROBE_MS 600

static int vi_frames_seen(void)
{
    for (int i = 0; i < g_vi.n; ++i) {
        VI_CHN_STAT_S st;
        if ((g_up.vi_chns & (1u << i)) && HI_MPI_VI_Query(g_vi.in[i].chn, &st) == HI_SUCCESS && st.u32IntCnt)
            return 1;
    }
    return 0;
}

static int vi_bringup(void)
{
    for (int rev = 0; rev < 2; ++rev) {
        if (vi_up(rev) < 0) {
            vi_down();
            return -1;
        }
        struct timespec ts = { 0, 50 * 1000000L };
        for (int ms = 0; ms < VI_PROBE_MS && !vi_frames_seen(); ms += 50) nanosleep(&ts, NULL);
        if (vi_frames_seen()) {
            fprintf(stderr, SOC ": VI frames on the bus%s\n", rev ? ", its bit order reversed" : "");
            return 0;
        }
        vi_down();
    }
    fprintf(stderr, SOC ": VI: no frame either bit order: no decoder output reaches VI\n");
    return -1;
}

/* ---- VPSS: a group an input -------------------------------------------------- */

static HI_S32 chn_user(int grp, int chn, unsigned w, unsigned h)
{
    VPSS_CHN_ATTR_S ca;
    memset(&ca, 0, sizeof ca);
    VPSS_CHN_MODE_S cm;
    memset(&cm, 0, sizeof cm);
    cm.enChnMode = VPSS_CHN_MODE_USER;
    cm.u32Width = w;
    cm.u32Height = h;
    cm.stFrameRate.s32SrcFrmRate = cm.stFrameRate.s32DstFrmRate = -1;
    cm.enPixelFormat = PIXEL_FORMAT_YUV_SEMIPLANAR_420;
    cm.enCompressMode = COMPRESS_MODE_NONE;
    HI_S32 rc = HI_MPI_VPSS_SetChnAttr(grp, chn, &ca);
    if (rc == HI_SUCCESS) rc = HI_MPI_VPSS_SetChnMode(grp, chn, &cm);
    if (rc == HI_SUCCESS) rc = HI_MPI_VPSS_EnableChn(grp, chn);
    return rc;
}

static int vpss_bringup(void)
{
    HI_S32 rc;
    for (int i = 0; i < g_vi.n; ++i) {
        int grp = HI3521A_VPSS_ANALOG + i;
        VPSS_GRP_ATTR_S ga;
        memset(&ga, 0, sizeof ga);
        ga.u32MaxW = (vpss_max_w() + 15) & ~15u;
        ga.u32MaxH = (vpss_max_h() + 15) & ~15u;
        ga.enPixFmt = PIXEL_FORMAT_YUV_SEMIPLANAR_420;
        ga.bNrEn = HI_TRUE;
        /* CVBS fields woven by VI: VPSS de-interlaces them (VPSS_MAX_DEI_WIDTH
         * 1280 takes 960H). */
        ga.enDieMode = g_vi.interlaced ? VPSS_DIE_MODE_AUTO : VPSS_DIE_MODE_NODIE;
        if ((rc = HI_MPI_VPSS_CreateGrp(grp, &ga)) != HI_SUCCESS) {
            fprintf(stderr, SOC ": VPSS CreateGrp(%d) 0x%x\n", grp, rc);
            continue;
        }
        g_up.vpss |= 1u << i;
        VPSS_CHN_ATTR_S ca;
        memset(&ca, 0, sizeof ca);
        if ((rc = chn_user(grp, VPSS_CHN_ENC, g_vi.w, g_vi.h)) != HI_SUCCESS ||
            (rc = HI_MPI_VPSS_SetChnAttr(grp, VPSS_CHN_TILE, &ca)) != HI_SUCCESS ||
            (rc = HI_MPI_VPSS_EnableChn(grp, VPSS_CHN_TILE)) != HI_SUCCESS) {
            fprintf(stderr, SOC ": VPSS group %d channels 0x%x\n", grp, rc);
            continue;
        }
        /* The sub-stream's channel, enabled with the others before the
         * group starts (SAMPLE_COMM_VPSS_Start). */
        if (g_sub) {
            if ((rc = chn_user(grp, VPSS_CHN_SUB, g_vi.sub_w, g_vi.sub_h)) == HI_SUCCESS)
                g_up.vpss_sub |= 1u << i;
            else
                fprintf(stderr, SOC ": VPSS group %d sub-stream channel 0x%x\n", grp, rc);
        }
        if ((rc = HI_MPI_VPSS_StartGrp(grp)) != HI_SUCCESS) {
            fprintf(stderr, SOC ": VPSS StartGrp(%d) 0x%x\n", grp, rc);
            continue;
        }
        g_up.vpss_up |= 1u << i;
    }
    return g_up.vpss_up ? 0 : -1;
}

/* ---- VENC --------------------------------------------------------------------- */

/* The bit rate for a picture: 2 Mbit/s at 720P (as hi3520dv200 runs it), in
 * proportion to the pixels, not below 256 kbit/s. */
static unsigned kbps_for(unsigned w, unsigned h)
{
    unsigned k = (unsigned)((uint64_t)w * h * 2048 / (1280 * 720));
    return k < 256 ? 256 : k;
}

static void venc_destroy(int ve)
{
    HI_MPI_VENC_StopRecvPic(ve);
    HI_MPI_VENC_DestroyChn(ve);
}

/* Channel `ve` for H.264 at w x h (this SDK's VENC has no groups). */
static int venc_h264(int ve, unsigned w, unsigned h)
{
    VENC_CHN_ATTR_S a;
    memset(&a, 0, sizeof a);
    a.stVeAttr.enType = PT_H264;
    a.stVeAttr.stAttrH264e.u32MaxPicWidth = a.stVeAttr.stAttrH264e.u32PicWidth = w;
    a.stVeAttr.stAttrH264e.u32MaxPicHeight = a.stVeAttr.stAttrH264e.u32PicHeight = h;
    a.stVeAttr.stAttrH264e.u32BufSize = hi3521a_stream_buf(w, h);
    a.stVeAttr.stAttrH264e.u32Profile = 0;      /* baseline, as hi3520dv200 records */
    a.stVeAttr.stAttrH264e.bByFrame = HI_TRUE;
    a.stRcAttr.enRcMode = VENC_RC_MODE_H264CBR;
    /* Within the encoder budget the mode was offered on (hi3521a_enc_fps). */
    unsigned fps = hi3521a_enc_fps(&g_vi, k_model);
    a.stRcAttr.stAttrH264Cbr.u32Gop = fps * ENCODE_GOP_S;
    a.stRcAttr.stAttrH264Cbr.u32StatTime = 1;
    a.stRcAttr.stAttrH264Cbr.u32SrcFrmRate = g_vi.fps;
    a.stRcAttr.stAttrH264Cbr.fr32DstFrmRate = fps;
    a.stRcAttr.stAttrH264Cbr.u32BitRate = kbps_for(w, h);
    HI_S32 rc = HI_MPI_VENC_CreateChn(ve, &a);
    if (rc != HI_SUCCESS && rc != (HI_S32)HI_ERR_VENC_EXIST) {
        fprintf(stderr, SOC ": VENC %d (H.264 %ux%u) 0x%x\n", ve, w, h, rc);
        return -1;
    }
    /* A half-width picture (1080N: 960x1080) is a 16:9 one at half its
     * width: its pixels 2:1 in the stream's VUI (aspect_ratio_idc 16,
     * Table E-1), which the screen's tiles (aspect_of_stream), the web's
     * player, RTSP clients and the recordings all honour, as the stock
     * firmware's picture fills its tiles. */
    if (g_vi.half) {
        VENC_PARAM_H264_VUI_S vui;
        memset(&vui, 0, sizeof vui);
        if (HI_MPI_VENC_GetH264Vui(ve, &vui) == HI_SUCCESS) {
            vui.stVuiAspectRatio.aspect_ratio_info_present_flag = 1;
            vui.stVuiAspectRatio.aspect_ratio_idc = 16;
            vui.stVuiAspectRatio.sar_width = 2;
            vui.stVuiAspectRatio.sar_height = 1;
            if ((rc = HI_MPI_VENC_SetH264Vui(ve, &vui)) != HI_SUCCESS)
                fprintf(stderr, SOC ": VENC %d: the 2:1 pixel shape in the VUI: 0x%x\n", ve, rc);
        }
    }
    return 0;
}

static HI_S32 bind_vpss(int grp, int chn, int ve, int on)
{
    MPP_CHN_S src = { .enModId = HI_ID_VPSS, .s32DevId = grp, .s32ChnId = chn };
    MPP_CHN_S dst = { .enModId = HI_ID_VENC, .s32DevId = 0, .s32ChnId = ve };
    return on ? HI_MPI_SYS_Bind(&src, &dst) : HI_MPI_SYS_UnBind(&src, &dst);
}

static HI_S32 bind_vi(int in, int on)
{
    MPP_CHN_S src = { .enModId = HI_ID_VIU, .s32DevId = 0, .s32ChnId = g_vi.in[in].chn };
    MPP_CHN_S dst = { .enModId = HI_ID_VPSS, .s32DevId = HI3521A_VPSS_ANALOG + in, .s32ChnId = 0 };
    return on ? HI_MPI_SYS_Bind(&src, &dst) : HI_MPI_SYS_UnBind(&src, &dst);
}

/* ---- start / stop ------------------------------------------------------------- */

int hi_cap_start(const hal_run_mode_t *m)
{
    const char *cls = hi3521a_class(m->afmt);
    afe_plan_t p;
    afe_host_probe(SOC, afe_bus(), I2C_BUS, 1, k_model == HI3521A_MODEL_HI3520DV300 ? hi3520dv300_wire : hi3521a_wire);
    unsigned mk = HI3521A_PORT_KHZ, md = HI3521A_PORT_KHZ_DUAL;
    if (cls && plan_clocked(cls, m->analog, &p, &mk, &md) < 0) {
        mk = HI3521A_PORT_KHZ;
        md = HI3521A_PORT_KHZ_DUAL;
    }
    if (!cls || afe_host_bringup(cls, m->analog, mk, md, hi3521a_ports(k_model), &p) < 0 ||
        hi3521a_vi(&p, k_model, &g_vi) < 0) {
        memset(&g_vi, 0, sizeof g_vi);
        return -1;
    }
    g_sub = m->sub;
    fprintf(stderr, SOC ": %d inputs %ux%u@%u, VI %d-mux on %d port%s%s, H.264 %u kbit/s at %u fps%s\n", g_vi.n,
            g_vi.w, g_vi.h, g_vi.fps, g_vi.mux, p.nport, p.nport == 1 ? "" : "s",
            g_vi.interlaced ? " interlaced" : "", kbps_for(g_vi.w, g_vi.h), hi3521a_enc_fps(&g_vi, k_model),
            g_sub ? ", sub-streams possible" : "");
    if (vi_bringup() < 0 || vpss_bringup() < 0) return -1;
    HI_S32 rc;
    for (int i = 0; i < g_vi.n; ++i) {
        if (!(g_up.vi_chns & g_up.vpss & (1u << i))) continue;
        if ((rc = bind_vi(i, 1)) != HI_SUCCESS) {
            fprintf(stderr, SOC ": bind VI %d -> VPSS %d: 0x%x\n", g_vi.in[i].chn, HI3521A_VPSS_ANALOG + i, rc);
            continue;
        }
        g_up.bound_vpss |= 1u << i;
        if (venc_h264(i, g_vi.w, g_vi.h) < 0) continue;
        g_up.venc |= 1u << i;
        if ((rc = bind_vpss(HI3521A_VPSS_ANALOG + i, VPSS_CHN_ENC, i, 1)) != HI_SUCCESS ||
            (rc = HI_MPI_VENC_StartRecvPic(i)) != HI_SUCCESS) {
            fprintf(stderr, SOC ": input %d's encoder 0x%x\n", i + 1, rc);
            bind_vpss(HI3521A_VPSS_ANALOG + i, VPSS_CHN_ENC, i, 0);
            venc_destroy(i);
            g_up.venc &= ~(1u << i);
            continue;
        }
        g_up.bound_venc |= 1u << i;
    }
    if (!g_up.bound_venc) fprintf(stderr, SOC ": no encoder: the inputs are not recorded\n");
    afe_host_max(vpss_max_w(), vpss_max_h());
    afe_host_on_input(vi_resize);
    afe_host_signal_start();
    return 0;
}

int hi_cap_grp(int in, int *chn)
{
    *chn = VPSS_CHN_TILE;
    return in >= 0 && in < g_vi.n && (g_up.vpss_up & (1u << in)) ? HI3521A_VPSS_ANALOG + in : -1;
}

int hi_cap_venc(int in) { return in >= 0 && in < g_vi.n && (g_up.bound_venc & (1u << in)) ? in : -1; }

int hi_cap_sub_venc(int in) { return in >= 0 && in < HI3521A_IN_MAX ? HI3521A_VENC_SUB + in : -1; }

void hi_cap_size(unsigned *w, unsigned *h)
{
    *w = g_vi.w;
    *h = g_vi.h;
}

int hi_cap_sub_start(int in)
{
    if (in < 0 || in >= g_vi.n || !(g_up.vi_chns & (1u << in))) return -1;
    int ve = HI3521A_VENC_SUB + in;
    if (g_up.venc_sub & (1u << in)) return ve;
    if (!(g_up.vpss_up & g_up.vpss_sub & (1u << in))) {
        fprintf(stderr, SOC ": input %d has no sub-stream (%s)\n", in + 1,
                !g_sub ? "none was asked for when the inputs started: restart vigild" : "its VPSS channel is not up");
        return -1;
    }
    if (venc_h264(ve, g_vi.sub_w, g_vi.sub_h) < 0) return -1;
    HI_S32 rc = bind_vpss(HI3521A_VPSS_ANALOG + in, VPSS_CHN_SUB, ve, 1);
    if (rc == HI_SUCCESS && (rc = HI_MPI_VENC_StartRecvPic(ve)) != HI_SUCCESS)
        bind_vpss(HI3521A_VPSS_ANALOG + in, VPSS_CHN_SUB, ve, 0);
    if (rc != HI_SUCCESS) {
        fprintf(stderr, SOC ": input %d's sub-stream: 0x%x\n", in + 1, rc);
        venc_destroy(ve);
        return -1;
    }
    g_up.venc_sub |= 1u << in;
    return ve;
}

void hi_cap_sub_stop(int in)
{
    if (in < 0 || in >= HI3521A_IN_MAX || !(g_up.venc_sub & (1u << in))) return;
    bind_vpss(HI3521A_VPSS_ANALOG + in, VPSS_CHN_SUB, HI3521A_VENC_SUB + in, 0);
    venc_destroy(HI3521A_VENC_SUB + in);
    g_up.venc_sub &= ~(1u << in);
}

/* ---- snapshots: one JPEG channel ----------------------------------------------- */

static pthread_mutex_t g_jpeg_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_jpeg;                  /* the channel created */

static int jpeg_create(void)
{
    if (g_jpeg) return 0;
    VENC_CHN_ATTR_S a;
    memset(&a, 0, sizeof a);
    a.stVeAttr.enType = PT_JPEG;
    a.stVeAttr.stAttrJpeg.u32MaxPicWidth = a.stVeAttr.stAttrJpeg.u32PicWidth = g_vi.w;
    a.stVeAttr.stAttrJpeg.u32MaxPicHeight = a.stVeAttr.stAttrJpeg.u32PicHeight = g_vi.h;
    a.stVeAttr.stAttrJpeg.u32BufSize = hi3521a_stream_buf(g_vi.w, g_vi.h);
    a.stVeAttr.stAttrJpeg.bByFrame = HI_TRUE;
    a.stVeAttr.stAttrJpeg.bSupportDCF = HI_FALSE;
    HI_S32 rc = HI_MPI_VENC_CreateChn(HI3521A_VENC_JPEG, &a);
    if (rc != HI_SUCCESS && rc != (HI_S32)HI_ERR_VENC_EXIST) {
        fprintf(stderr, SOC ": JPEG channel %ux%u: 0x%x\n", g_vi.w, g_vi.h, rc);
        return -1;
    }
    g_jpeg = 1;
    return 0;
}

/* The packs of one picture into one buffer (pu8Addr + u32Offset ..
 * u32Len, as the SDK's SAMPLE_COMM_VENC_SaveJPEG writes them). */
static int jpeg_take(const VENC_STREAM_S *s, unsigned char **out, size_t *len)
{
    size_t n = 0;
    for (HI_U32 i = 0; i < s->u32PackCount; ++i) n += s->pstPack[i].u32Len - s->pstPack[i].u32Offset;
    unsigned char *b = n ? malloc(n) : NULL;
    if (!b) return -1;
    size_t at = 0;
    for (HI_U32 i = 0; i < s->u32PackCount; ++i) {
        const VENC_PACK_S *p = &s->pstPack[i];
        memcpy(b + at, p->pu8Addr + p->u32Offset, p->u32Len - p->u32Offset);
        at += p->u32Len - p->u32Offset;
    }
    *out = b;
    *len = at;
    return 0;
}

int hi_cap_jpeg(int in, unsigned char **out, size_t *len, int timeout_ms)
{
    *out = NULL;
    *len = 0;
    if (in < 0 || in >= g_vi.n || !(g_up.vpss_up & (1u << in))) return -1;
    pthread_mutex_lock(&g_jpeg_lock);
    int ok = -1, grp = HI3521A_VPSS_ANALOG + in;
    HI_S32 rc;
    if (jpeg_create() < 0) goto out;
    if ((rc = bind_vpss(grp, VPSS_CHN_ENC, HI3521A_VENC_JPEG, 1)) != HI_SUCCESS) {
        fprintf(stderr, SOC ": JPEG bind to VPSS %d: 0x%x\n", grp, rc);
        goto out;
    }
    VENC_RECV_PIC_PARAM_S rp = { .s32RecvPicNum = 1 };
    if ((rc = HI_MPI_VENC_StartRecvPicEx(HI3521A_VENC_JPEG, &rp)) != HI_SUCCESS) {
        fprintf(stderr, SOC ": JPEG StartRecvPicEx 0x%x\n", rc);
        goto unbind;
    }
    HI_S32 fd = HI_MPI_VENC_GetFd(HI3521A_VENC_JPEG);
    if (fd >= 0) {
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(fd, &rd);
        struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
        VENC_CHN_STAT_S st;
        if (select(fd + 1, &rd, NULL, NULL, &tv) > 0 && HI_MPI_VENC_Query(HI3521A_VENC_JPEG, &st) == HI_SUCCESS &&
            st.u32CurPacks) {
            VENC_STREAM_S s;
            memset(&s, 0, sizeof s);
            s.pstPack = calloc(st.u32CurPacks, sizeof *s.pstPack);
            s.u32PackCount = st.u32CurPacks;
            if (s.pstPack && HI_MPI_VENC_GetStream(HI3521A_VENC_JPEG, &s, 0) == HI_SUCCESS) {
                ok = jpeg_take(&s, out, len);
                HI_MPI_VENC_ReleaseStream(HI3521A_VENC_JPEG, &s);
            }
            free(s.pstPack);
        }
    }
    HI_MPI_VENC_StopRecvPic(HI3521A_VENC_JPEG);
unbind:
    bind_vpss(grp, VPSS_CHN_ENC, HI3521A_VENC_JPEG, 0);
out:
    pthread_mutex_unlock(&g_jpeg_lock);
    return ok;
}

void hi_cap_stop(void)
{
    afe_host_on_input(NULL);
    afe_host_signal_stop();
    for (int i = 0; i < g_vi.n; ++i) hi_cap_sub_stop(i);
    pthread_mutex_lock(&g_jpeg_lock);
    if (g_jpeg) venc_destroy(HI3521A_VENC_JPEG);
    g_jpeg = 0;
    pthread_mutex_unlock(&g_jpeg_lock);
    for (int i = 0; i < g_vi.n; ++i) {
        int grp = HI3521A_VPSS_ANALOG + i;
        if (g_up.bound_venc & (1u << i)) bind_vpss(grp, VPSS_CHN_ENC, i, 0);
        if (g_up.venc & (1u << i)) venc_destroy(i);
        if (g_up.bound_vpss & (1u << i)) bind_vi(i, 0);
        if (g_up.vpss_up & (1u << i)) HI_MPI_VPSS_StopGrp(grp);
        if (g_up.vpss & (1u << i)) {
            HI_MPI_VPSS_DisableChn(grp, VPSS_CHN_TILE);
            HI_MPI_VPSS_DisableChn(grp, VPSS_CHN_ENC);
            if (g_up.vpss_sub & (1u << i)) HI_MPI_VPSS_DisableChn(grp, VPSS_CHN_SUB);
            HI_MPI_VPSS_DestroyGrp(grp);
        }
    }
    vi_down();
    memset(&g_up, 0, sizeof g_up);
    memset(&g_vi, 0, sizeof g_vi);
}
