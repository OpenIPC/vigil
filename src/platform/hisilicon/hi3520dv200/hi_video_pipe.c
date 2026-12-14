/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hi_video_pipe.c — analog inputs on hi3520dv200 (hi_video_pipe.h).
 *
 * The board's decoder chips are vigil's own (src/platform/afe, over
 * /dev/gpioi2c): found by their IDs, each input set to the mode's format
 * and each output port to the plan's multiplexing (afe_plan.h). VI takes
 * the ports on its two BT.656 devices as the plan says (hi_dvr_plan.c:
 * devices, channels, ways), the bus's bit order found by trying (Xiongmai
 * wires it reversed). Per input: a VPSS group for its tile (bound to VO
 * by the HAL), the main stream's encoder bound straight to the VI channel,
 * and, when the mode records sub-streams, the group's PRE0 channel scaled
 * to a quarter of the picture into a second encoder. Snapshots: one JPEG
 * channel, bound to the input asked for, one picture at a time.
 *
 * Not VI's minor output for the sub-stream: on Hi3520D it is the SDK's
 * "MixCap" (SAMPLE_COMM_VI_MixCap_Start), frames shared between the two
 * outputs by frame rate, and VIU_DRV_CheckChnAttr refuses a minor size
 * that is not the capture's height ("invalid stDestSize.u32Height :360 ...
 * it must be same as stCapRect.u32Height:720 when enCapSel:2", 0xa0108003).
 * The SDK's 720p encoding sample takes its sub-stream from VPSS_PRE0_CHN.
 *
 * Written against the MPP V2.0.5.1 API, after the SDK's
 * SAMPLE_VI_MODE_4_720P (VI), sample_venc's 1x720p (main and sub
 * encoders) and SAMPLE_COMM_VENC_SnapStart/SnapProcess (JPEG). Run on the
 * Xiongmai NVP6134 board at 4x AHD 720P25, 2-mux, with the AFE: capture,
 * display, both encoders and the JPEG channel; the other formats have
 * not run.
 */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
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
#include "hi_dvr_plan.h"
#include "hi_video_pipe.h"
#include "vg_thread.h"

#define VENC_EXIST     0xA0078004   /* HI_ERR_VENC_EXIST: a group or channel left by an earlier start */
#define VPSS_CHN_OUT   0            /* VPSS_BSTR_CHN: the tile's picture, bound to VO */
#define VPSS_CHN_SUB   2            /* VPSS_PRE0_CHN: the sub-stream's, scaled to its encoder (auto mode) */
#define ENCODE_GOP_S   2

/* ---- the decoder chips ------------------------------------------------------ */

static struct {
    pthread_mutex_t lock;           /* the bus and everything below */
    int             probed;
    afe_bus_t       bus;
    int             bus_open;
    afe_dev_t       devs[AFE_MAX_CHIPS];
    int             n;
    /* Per input, read by the signal thread (hi_video_pipe_status). */
    hal_cap_status_t st[HI_DVR_IN_MAX];
    int             used;           /* inputs the plan set up */
    /* Per input: the coax protocol asked for (AFE_COAX_*), and the
     * commands it has at the format set up, kept for hal_coax_cmds,
     * which must not wait for the lock (a command holds it 0.25 s). */
    uint8_t         coax_want[HI_DVR_IN_MAX];
    volatile unsigned coax_cmds[HI_DVR_IN_MAX];
} g_afe = { .lock = PTHREAD_MUTEX_INITIALIZER };

/* Input `in` (counted over the chips in address order) as a chip and
 * its own input; NULL when there is none. Under g_afe.lock or after the
 * probe (the chips never change). */
static afe_dev_t *afe_input(int in, int *local)
{
    for (int c = 0, base = 0; c < g_afe.n && in >= 0; base += g_afe.devs[c].caps->inputs, ++c)
        if (in < base + g_afe.devs[c].caps->inputs) {
            *local = in - base;
            return &g_afe.devs[c];
        }
    return NULL;
}

/* Under g_afe.lock: every input's coax commands as set up now. */
static void coax_cache(void)
{
    for (int in = 0; in < HI_DVR_IN_MAX; ++in) {
        int i;
        afe_dev_t *d = afe_input(in, &i);
        g_afe.coax_cmds[in] = d ? afe_coax_cmds(d, i, g_afe.coax_want[in]) : 0;
    }
}

int hi_video_pipe_probe(void)
{
    pthread_mutex_lock(&g_afe.lock);
    if (!g_afe.probed) {
        g_afe.probed = 1;
        if (afe_i2c_open_gpioi2c(&g_afe.bus, NULL) == 0) {
            g_afe.bus_open = 1;
            g_afe.n = afe_probe(&g_afe.bus, g_afe.devs, AFE_MAX_CHIPS);
            afe_unknown_t u[AFE_MAX_CHIPS * 2];
            int nu = afe_probe_unknown(u, (int)(sizeof u / sizeof u[0]));
            for (int i = 0; i < nu; ++i)
                fprintf(stderr, "hi3520dv200: analog decoder %s at 0x%02x: found, not driven by vigil\n", u[i].name,
                        u[i].addr << 1);
        }
        for (int c = 0; c < g_afe.n; ++c)
            fprintf(stderr, "hi3520dv200: analog decoder %s at 0x%02x: %d inputs, %d ports\n", afe_name(&g_afe.devs[c]),
                    g_afe.devs[c].addr << 1, g_afe.devs[c].caps->inputs, g_afe.devs[c].caps->ports);
        /* The vendor's driver owns the chip where it is loaded: both
         * would select banks on it. */
        if (g_afe.n && access("/dev/nc_vdec", F_OK) == 0)
            fprintf(stderr, "hi3520dv200: the vendor's nvp6134_ex is loaded too: it and vigil both set the chip; "
                            "the firmware should not load it with vigil\n");
    }
    int n = g_afe.n;
    pthread_mutex_unlock(&g_afe.lock);
    return n;
}

const afe_dev_t *hi_video_pipe_chips(int *n)
{
    *n = hi_video_pipe_probe();
    return g_afe.devs;
}

int hi_video_pipe_plan(const hal_run_mode_t *m, afe_plan_t *p, hi_dvr_vi_t *vi)
{
    int n;
    const afe_dev_t *devs = hi_video_pipe_chips(&n);
    const char *cls = hi_dvr_class(m->afmt);
    if (!n || !cls || m->analog < 1) return -1;
    if (afe_plan(devs, n, cls, m->analog, 0, AFE_SIG_NONE, HI_DVR_PORT_KHZ, HI_DVR_VI_DEVS, p)) return -1;
    return hi_dvr_vi(p, vi);
}

/* Every chip initialised, the inputs' formats as they come in read
 * (rate and signal of the mode's class: a camera at 30 fps, or TVI, picks
 * that variant), then the plan's formats and ports. Under g_afe.lock. */
static int afe_bringup(const hal_run_mode_t *m, afe_plan_t *p, hi_dvr_vi_t *vi)
{
    const char *cls = hi_dvr_class(m->afmt);
    afe_fmt_t seen[AFE_MAX_CHIPS * AFE_MAX_INPUTS];
    for (int c = 0; c < g_afe.n; ++c) {
        afe_dev_t *d = &g_afe.devs[c];
        int rc = afe_init(d);
        if (rc) {
            fprintf(stderr, "hi3520dv200: %s init: %s\n", afe_name(d), afe_strerror(rc));
            return -1;
        }
    }
    int ns = afe_plan_seen(g_afe.devs, g_afe.n, m->analog, seen);
    int rate30 = 0, signal = AFE_SIG_NONE;
    int votes = afe_plan_vote(seen, ns, cls, &rate30, &signal);
    if (afe_plan(g_afe.devs, g_afe.n, cls, m->analog, rate30, signal, HI_DVR_PORT_KHZ, HI_DVR_VI_DEVS, p) ||
        hi_dvr_vi(p, vi)) {
        fprintf(stderr, "hi3520dv200: %d inputs at %s: no plan the chips and VI take\n", m->analog, cls);
        return -1;
    }
    int failed = -1, rc = afe_plan_apply(g_afe.devs, g_afe.n, p, &failed);
    if (rc) {
        fprintf(stderr, "hi3520dv200: %s set-up: %s\n", failed >= 0 ? afe_name(&g_afe.devs[failed]) : "chip",
                afe_strerror(rc));
        return -1;
    }
    fprintf(stderr, "hi3520dv200: inputs 1-%d %s (%d camera%s seen of it), %d-mux on %d port%s at %u kHz\n",
            p->inputs, afe_fmt_info(p->pic)->label, votes, votes == 1 ? "" : "s", p->mux, p->nport,
            p->nport == 1 ? "" : "s", p->rate_khz);
    g_afe.used = p->inputs;
    coax_cache();
    return 0;
}

/* ---- the cameras' controls and the picture (hal_analog.h) -------------------- */

/* hal_analog.h's numbers are afe.h's. */
_Static_assert((int)HAL_COAX_CMDS == (int)AFE_COAX_CMDS && (int)HAL_COAX_MENU_CLOSE == (int)AFE_COAX_MENU_CLOSE &&
               (int)HAL_COAX_PRESET3 == (int)AFE_COAX_PRESET3 && (int)HAL_PICS == (int)AFE_PICS &&
               (int)HAL_PIC_V_GAIN == (int)AFE_PIC_V_GAIN &&
               (int)HAL_PIC_DEFAULT == (int)AFE_PIC_DEFAULT, "hal_analog.h and afe.h number alike");

unsigned hi_video_pipe_analog_caps(int in)
{
    int i;
    hi_video_pipe_probe();
    afe_dev_t *d = afe_input(in, &i);
    if (!d) return 0;
    return (afe_coax_has(d) ? HAL_ANALOG_COAX : 0) | (afe_pic_caps(d) ? HAL_ANALOG_PICTURE : 0);
}

unsigned hi_video_pipe_coax_cmds(int in)
{
    return in >= 0 && in < HI_DVR_IN_MAX ? g_afe.coax_cmds[in] : 0;
}

int hi_video_pipe_coax_protocol(int in, const char *proto, char *now, unsigned cap)
{
    int i, rc = 0;
    pthread_mutex_lock(&g_afe.lock);
    afe_dev_t *d = afe_input(in, &i);
    if (!d || in >= HI_DVR_IN_MAX) rc = -1;
    else if (proto) {
        int p = afe_coax_proto_by_name(proto);
        /* A protocol the input's format has not (with a format set), or
         * an unknown name: refused. Before a format: kept for it. */
        if (p < 0 || (d->fmt[i] != AFE_FMT_NONE && !afe_coax_cmds(d, i, p))) rc = -1;
        else if (p != g_afe.coax_want[in]) {
            g_afe.coax_want[in] = (uint8_t)p;
            d->coax[i] = 0;             /* set up again on the next command */
            coax_cache();
        }
    }
    if (now && cap) {
        int p = d ? afe_coax_proto(d, i) : 0;
        snprintf(now, cap, "%s", p ? afe_coax_proto_name(p) : "");
    }
    pthread_mutex_unlock(&g_afe.lock);
    return rc;
}

/* Under the chips' lock with the signal thread's reads: one thread at a
 * time selects banks (a dump under a running vigild showed what two do). */
int hi_video_pipe_coax_send(int in, int cmd)
{
    int i, rc;
    pthread_mutex_lock(&g_afe.lock);
    afe_dev_t *d = afe_input(in, &i);
    if (!d || in >= HI_DVR_IN_MAX || cmd < 0 || cmd >= AFE_COAX_CMDS || !(afe_coax_cmds(d, i, g_afe.coax_want[in]) & (1u << cmd))) {
        pthread_mutex_unlock(&g_afe.lock);
        return -1;
    }
    rc = afe_coax_proto(d, i) ? 0 : afe_coax_init(d, i, g_afe.coax_want[in]);
    if (!rc) rc = afe_coax_send(d, i, cmd);
    coax_cache();
    pthread_mutex_unlock(&g_afe.lock);
    if (rc) fprintf(stderr, "hi3520dv200: input %d: coax %s: %s\n", in + 1, afe_coax_cmd_name(cmd), afe_strerror(rc));
    return rc == AFE_EUNSUP ? -1 : rc ? -2 : 0;
}

int hi_video_pipe_pic_set(int in, int which, int value)
{
    int i;
    pthread_mutex_lock(&g_afe.lock);
    afe_dev_t *d = afe_input(in, &i);
    int rc = d ? afe_pic_set(d, i, which, value) : AFE_EINVAL;
    pthread_mutex_unlock(&g_afe.lock);
    return rc ? -1 : 0;
}

/* ---- signal ---------------------------------------------------------------- */

static struct {
    pthread_t thr;
    int       running;
    volatile int stop;
} g_sig;

/* Once a second: video loss of every chip (one register each); the
 * format of an input with a signal every few seconds, and at once when
 * one comes. */
static void *sig_main(void *arg)
{
    vg_thread_name("vi-signal");
    (void)arg;
    unsigned tick = 0;
    while (!g_sig.stop) {
        pthread_mutex_lock(&g_afe.lock);
        int base = 0;
        for (int c = 0; c < g_afe.n; ++c) {
            afe_dev_t *d = &g_afe.devs[c];
            uint32_t loss = 0;
            int ok = afe_video_loss(d, &loss) == 0;
            for (int i = 0; i < d->caps->inputs && base + i < HI_DVR_IN_MAX; ++i) {
                hal_cap_status_t *s = &g_afe.st[base + i];
                if (!ok) {
                    s->known = 0;
                    continue;
                }
                int sig = !(loss & (1u << i)), was = s->known && s->signal;
                s->known = 1;
                s->signal = sig;
                if (!sig) {
                    s->format[0] = 0;
                    s->w = s->h = 0;
                } else if (!was || tick % 5 == 0) {
                    afe_status_t st;
                    if (afe_detect(d, i, &st) == 0 && st.fmt != AFE_FMT_NONE) {
                        const afe_fmt_info_t *fi = afe_fmt_info(st.fmt);
                        snprintf(s->format, sizeof s->format, "%s", fi->label);
                        s->w = fi->w;
                        s->h = fi->h;
                    }
                }
            }
            base += d->caps->inputs;
        }
        pthread_mutex_unlock(&g_afe.lock);
        ++tick;
        for (int k = 0; k < 10 && !g_sig.stop; ++k) nanosleep(&(struct timespec){ 0, 100 * 1000000L }, NULL);
    }
    return NULL;
}

void hi_video_pipe_status(int in, hal_cap_status_t *st)
{
    memset(st, 0, sizeof *st);
    if (in < 0 || in >= HI_DVR_IN_MAX) return;
    pthread_mutex_lock(&g_afe.lock);
    if (in < g_afe.used) *st = g_afe.st[in];
    pthread_mutex_unlock(&g_afe.lock);
}

/* ---- VI ---------------------------------------------------------------------- */

static hi_dvr_vi_t g_vi;            /* the plan in force (n 0: not up) */
static int g_sub;                   /* the groups' sub-stream channels enabled */

static struct {
    unsigned vi_devs;               /* VI devices enabled */
    unsigned vi_chns;               /* bit per input: its VI channel enabled */
    unsigned vpss;                  /* ... its VPSS group created */
    unsigned vpss_up;               /* ... and started */
    unsigned vpss_sub;              /* ... its sub-stream's VPSS channel enabled */
    unsigned venc;                  /* ... its main encoder created and registered */
    unsigned venc_sub;              /* ... its sub-stream's encoder, bound */
    unsigned bound_vpss, bound_venc;
} g_up;

static void vi_down(void)
{
    for (int i = 0; i < g_vi.n; ++i)
        if (g_up.vi_chns & (1u << i)) HI_MPI_VI_DisableChn(g_vi.in[i].chn);
    for (int dev = 0; dev < HI_DVR_VI_DEVS; ++dev)
        if (g_up.vi_devs & (1u << dev)) HI_MPI_VI_DisableDev(dev);
    g_up.vi_chns = g_up.vi_devs = 0;
}

/* A device's attributes as the SDK's samples set them (these five fields
 * only), each device on its own byte of the VI bus: device 0 bits 31:24,
 * device 1 bits 23:16. bDataRev is the board's wiring. */
static VI_DEV_ATTR_S dev_attr(int dev, int rev)
{
    VI_DEV_ATTR_S a;
    memset(&a, 0, sizeof a);
    a.enIntfMode = VI_MODE_BT656;
    a.enWorkMode = g_vi.mux == 4 ? VI_WORK_MODE_4Multiplex : g_vi.mux == 2 ? VI_WORK_MODE_2Multiplex
                                                                         : VI_WORK_MODE_1Multiplex;
    a.au32CompMask[0] = dev ? 0x00FF0000 : 0xFF000000;
    a.enScanMode = g_vi.interlaced ? VI_SCAN_INTERLACED : VI_SCAN_PROGRESSIVE;
    a.s32AdChnId[0] = a.s32AdChnId[1] = a.s32AdChnId[2] = a.s32AdChnId[3] = -1;
    a.bDataRev = rev ? HI_TRUE : HI_FALSE;
    return a;
}

static int vi_up(int rev)
{
    HI_S32 rc;
    for (int dev = 0; dev < HI_DVR_VI_DEVS; ++dev) {
        if (!(g_vi.devs & (1u << dev))) continue;
        VI_DEV_ATTR_S a = dev_attr(dev, rev);
        if ((rc = HI_MPI_VI_SetDevAttr(dev, &a)) != HI_SUCCESS ||
            (rc = HI_MPI_VI_SetPortMode(dev, g_vi.hd ? VI_PORTMODE_720P : VI_PORTMODE_D1)) != HI_SUCCESS ||
            (rc = HI_MPI_VI_EnableDev(dev)) != HI_SUCCESS) {
            fprintf(stderr, "VI: dev %d 0x%x — skipping dev\n", dev, rc);
            continue;
        }
        g_up.vi_devs |= 1u << dev;
    }
    if (!g_up.vi_devs) return -1;

    for (int i = 0; i < g_vi.n; ++i) {
        int chn = g_vi.in[i].chn, dev = g_vi.in[i].dev;
        if (!(g_up.vi_devs & (1u << dev))) continue;
        /* A device's second way in 2-mux is channel 4k+2, bound to it, and
         * converts its 4:2:2 to 4:2:0 itself (SAMPLE_VI_MODE_4_720P). */
        int rebound = g_vi.mux == 2 && chn % 4 == 2;
        if (rebound) {
            VI_CHN_BIND_ATTR_S bind = { .ViDev = dev, .ViWay = g_vi.in[i].way };
            HI_MPI_VI_ChnUnBind(chn);
            if ((rc = HI_MPI_VI_ChnBind(chn, &bind)) != HI_SUCCESS)
                fprintf(stderr, "VI: ChnBind(%d -> dev%d/way%d) 0x%x\n", chn, dev, g_vi.in[i].way, rc);
        }
        VI_CHN_ATTR_S a;
        memset(&a, 0, sizeof a);
        a.stCapRect.u32Width = a.stDestSize.u32Width = g_vi.w;
        a.stCapRect.u32Height = a.stDestSize.u32Height = g_vi.h;
        a.enCapSel = VI_CAPSEL_BOTH;
        a.enPixFormat = PIXEL_FORMAT_YUV_SEMIPLANAR_420;
        a.s32SrcFrameRate = a.s32FrameRate = -1;
        if ((rc = HI_MPI_VI_SetChnAttr(chn, &a)) != HI_SUCCESS) {
            fprintf(stderr, "VI: SetChnAttr(%d) %ux%u 0x%x\n", chn, g_vi.w, g_vi.h, rc);
            continue;
        }
        if (rebound && (rc = HI_MPI_VI_EnableChn422to420(chn)) != HI_SUCCESS)
            fprintf(stderr, "VI: EnableChn422to420(%d) 0x%x\n", chn, rc);
        if ((rc = HI_MPI_VI_EnableChn(chn)) != HI_SUCCESS) {
            fprintf(stderr, "VI: EnableChn(%d) 0x%x\n", chn, rc);
            continue;
        }
        g_up.vi_chns |= 1u << i;
    }
    return g_up.vi_chns ? 0 : -1;
}

/* A decoder sends frames (black ones without a camera), so a VI that has
 * counted no frame interrupt on any channel after this long is reading
 * the bus in the wrong bit order. */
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
            fprintf(stderr, "VI: frames on the bus%s\n", rev ? ", its bit order reversed" : "");
            return 0;
        }
        vi_down();
    }
    fprintf(stderr, "VI: no frame either bit order: no decoder output reaches VI\n");
    return -1;
}

/* ---- VPSS: a group a input, for its tile ------------------------------------- */

static int vpss_bringup(void)
{
    HI_S32 rc;
    for (int i = 0; i < g_vi.n; ++i) {
        int grp = HI_DVR_VPSS_ANALOG + i;
        VPSS_GRP_ATTR_S ga;
        memset(&ga, 0, sizeof ga);
        ga.u32MaxW = (g_vi.w + 15) & ~15u;
        ga.u32MaxH = (g_vi.h + 15) & ~15u;
        ga.enPixFmt = PIXEL_FORMAT_YUV_SEMIPLANAR_420;
        ga.bNrEn = HI_TRUE;
        /* CVBS fields woven by VI: VPSS de-interlaces them for the tile. */
        ga.enDieMode = g_vi.interlaced ? VPSS_DIE_MODE_AUTO : VPSS_DIE_MODE_NODIE;
        if ((rc = HI_MPI_VPSS_CreateGrp(grp, &ga)) != HI_SUCCESS) {
            fprintf(stderr, "VPSS: CreateGrp(%d) 0x%x\n", grp, rc);
            continue;
        }
        g_up.vpss |= 1u << i;
        /* SetChnAttr + EnableChn only: SetChnMode on V2 was seen to corrupt
         * libmpi state, and a later VENC_CreateGroup then segfaulted. */
        VPSS_CHN_ATTR_S ca;
        memset(&ca, 0, sizeof ca);
        if ((rc = HI_MPI_VPSS_SetChnAttr(grp, VPSS_CHN_OUT, &ca)) != HI_SUCCESS ||
            (rc = HI_MPI_VPSS_EnableChn(grp, VPSS_CHN_OUT)) != HI_SUCCESS) {
            fprintf(stderr, "VPSS: group %d start 0x%x\n", grp, rc);
            continue;
        }
        /* The sub-stream's channel, enabled with the others before the
         * group starts (SAMPLE_COMM_VPSS_Start); it makes pictures only
         * once an encoder is bound to it. */
        if (g_sub) {
            if ((rc = HI_MPI_VPSS_SetChnAttr(grp, VPSS_CHN_SUB, &ca)) == HI_SUCCESS &&
                (rc = HI_MPI_VPSS_EnableChn(grp, VPSS_CHN_SUB)) == HI_SUCCESS)
                g_up.vpss_sub |= 1u << i;
            else
                fprintf(stderr, "VPSS: group %d sub-stream channel 0x%x\n", grp, rc);
        }
        if ((rc = HI_MPI_VPSS_StartGrp(grp)) != HI_SUCCESS) {
            fprintf(stderr, "VPSS: group %d start 0x%x\n", grp, rc);
            continue;
        }
        g_up.vpss_up |= 1u << i;
    }
    return g_up.vpss_up ? 0 : -1;
}

/* ---- VENC --------------------------------------------------------------------- */

/* The bit rate for a picture: 2 Mbit/s at 720P, as the board ran, in
 * proportion to the pixels, not below 256 kbit/s. */
static unsigned kbps_for(unsigned w, unsigned h)
{
    unsigned k = (unsigned)((uint64_t)w * h * 2048 / (1280 * 720));
    return k < 256 ? 256 : k;
}

static void venc_destroy(int ve)
{
    HI_MPI_VENC_StopRecvPic(ve);
    HI_MPI_VENC_UnRegisterChn(ve);
    HI_MPI_VENC_DestroyChn(ve);
    HI_MPI_VENC_DestroyGroup(ve);
}

/* Group and channel `ve` for H.264 at w x h, registered. V2 puts a group
 * (HI_ID_GROUP) between a source and its channels: CreateGroup,
 * CreateChn, RegisterChn, then SYS_Bind to the group, then StartRecvPic.
 * CreateGroup needs VB_CONF_S.u32MaxPoolCnt at the vendor's 128 (small
 * caps segfaulted inside libmpi). */
static int venc_h264(int ve, unsigned w, unsigned h)
{
    VENC_CHN_ATTR_S a;
    memset(&a, 0, sizeof a);
    a.stVeAttr.enType = PT_H264;
    /* MaxPic must match PicWidth/Height or CreateChn refuses it. */
    a.stVeAttr.stAttrH264e.u32MaxPicWidth = a.stVeAttr.stAttrH264e.u32PicWidth = w;
    a.stVeAttr.stAttrH264e.u32MaxPicHeight = a.stVeAttr.stAttrH264e.u32PicHeight = h;
    a.stVeAttr.stAttrH264e.u32BufSize = hi_dvr_stream_buf(w, h);
    a.stVeAttr.stAttrH264e.u32Profile = 0;      /* baseline */
    a.stVeAttr.stAttrH264e.bByFrame = HI_TRUE;
    a.stVeAttr.stAttrH264e.bMainStream = HI_TRUE;
    a.stRcAttr.enRcMode = VENC_RC_MODE_H264CBR;
    /* Within the encoder budget the mode was offered on (hi_dvr_enc_fps). */
    unsigned fps = hi_dvr_enc_fps(&g_vi);
    a.stRcAttr.stAttrH264Cbr.u32Gop = fps * ENCODE_GOP_S;
    a.stRcAttr.stAttrH264Cbr.u32StatTime = 1;
    a.stRcAttr.stAttrH264Cbr.u32ViFrmRate = g_vi.fps;
    a.stRcAttr.stAttrH264Cbr.fr32TargetFrmRate = fps;
    a.stRcAttr.stAttrH264Cbr.u32BitRate = kbps_for(w, h);
    HI_S32 rc = HI_MPI_VENC_CreateGroup(ve);
    if (rc != HI_SUCCESS && rc != (HI_S32)VENC_EXIST) goto fail;
    rc = HI_MPI_VENC_CreateChn(ve, &a);
    if (rc != HI_SUCCESS && rc != (HI_S32)VENC_EXIST) goto fail;
    rc = HI_MPI_VENC_RegisterChn(ve, ve);
    if (rc != HI_SUCCESS && rc != (HI_S32)VENC_EXIST) goto fail;
    return 0;
fail:
    fprintf(stderr, "VENC: %d (H.264 %ux%u) 0x%x\n", ve, w, h, rc);
    /* Whatever was made goes: the caller marks only an encoder that came
     * up, so a group left here would never be torn down, and the next
     * start would take it (VENC_EXIST) with this one's attributes. */
    venc_destroy(ve);
    return -1;
}

static int bind_vi(int vichn, int dev, int mod, int dst_dev)
{
    MPP_CHN_S src = { .enModId = HI_ID_VIU, .s32DevId = dev, .s32ChnId = vichn };
    MPP_CHN_S dst = { .enModId = mod, .s32DevId = dst_dev, .s32ChnId = 0 };
    return HI_MPI_SYS_Bind(&src, &dst);
}

static void unbind_vi(int vichn, int dev, int mod, int dst_dev)
{
    MPP_CHN_S src = { .enModId = HI_ID_VIU, .s32DevId = dev, .s32ChnId = vichn };
    MPP_CHN_S dst = { .enModId = mod, .s32DevId = dst_dev, .s32ChnId = 0 };
    HI_MPI_SYS_UnBind(&src, &dst);
}

/* Input `in`'s sub-stream channel of its VPSS group to encoder group `ve`
 * (`on`), or off it. */
static HI_S32 bind_sub(int in, int ve, int on)
{
    MPP_CHN_S src = { .enModId = HI_ID_VPSS, .s32DevId = HI_DVR_VPSS_ANALOG + in, .s32ChnId = VPSS_CHN_SUB };
    MPP_CHN_S dst = { .enModId = HI_ID_GROUP, .s32DevId = ve, .s32ChnId = 0 };
    return on ? HI_MPI_SYS_Bind(&src, &dst) : HI_MPI_SYS_UnBind(&src, &dst);
}

/* ---- start / stop ------------------------------------------------------------- */

int hi_video_pipe_start(const hal_run_mode_t *m, int sub)
{
    afe_plan_t p;
    pthread_mutex_lock(&g_afe.lock);
    int rc = g_afe.n ? afe_bringup(m, &p, &g_vi) : -1;
    pthread_mutex_unlock(&g_afe.lock);
    if (!g_afe.n) fprintf(stderr, "hi3520dv200: no analog decoder chip answers on /dev/gpioi2c\n");
    if (rc < 0) {
        memset(&g_vi, 0, sizeof g_vi);
        return -1;
    }
    g_sub = sub;
    fprintf(stderr, "video_pipe: %d inputs %ux%u@%u, VI %d-mux %s%s, H.264 %u kbit/s at %u fps%s\n", g_vi.n, g_vi.w,
            g_vi.h, g_vi.fps, g_vi.mux, g_vi.hd ? "720P" : "D1", g_vi.interlaced ? " interlaced" : "",
            kbps_for(g_vi.w, g_vi.h), hi_dvr_enc_fps(&g_vi), sub ? ", sub-streams possible" : "");
    for (int i = 0; i < g_vi.n; ++i)
        if (venc_h264(i, g_vi.w, g_vi.h) == 0) g_up.venc |= 1u << i;
    if (!g_up.venc) fprintf(stderr, "video_pipe: no encoder — recording disabled\n");
    if (vi_bringup() < 0 || vpss_bringup() < 0) return -1;
    for (int i = 0; i < g_vi.n; ++i) {
        if (!(g_up.vi_chns & (1u << i))) continue;
        int chn = g_vi.in[i].chn, dev = g_vi.in[i].dev;
        if ((g_up.vpss & (1u << i)) && (rc = bind_vi(chn, dev, HI_ID_VPSS, HI_DVR_VPSS_ANALOG + i)) == HI_SUCCESS)
            g_up.bound_vpss |= 1u << i;
        else if (g_up.vpss & (1u << i))
            fprintf(stderr, "Bind VI(%d) -> VPSS(%d): 0x%x\n", chn, HI_DVR_VPSS_ANALOG + i, rc);
        if (!(g_up.venc & (1u << i))) continue;
        if ((rc = bind_vi(chn, dev, HI_ID_GROUP, i)) != HI_SUCCESS) {
            fprintf(stderr, "Bind VI(%d) -> VENC(%d): 0x%x\n", chn, i, rc);
            continue;
        }
        g_up.bound_venc |= 1u << i;
        if ((rc = HI_MPI_VENC_StartRecvPic(i)) != HI_SUCCESS) {
            fprintf(stderr, "VENC: StartRecvPic(%d) 0x%x\n", i, rc);
            unbind_vi(chn, dev, HI_ID_GROUP, i);
            g_up.bound_venc &= ~(1u << i);
            venc_destroy(i);
            g_up.venc &= ~(1u << i);
        }
    }
    g_sig.stop = 0;
    g_sig.running = pthread_create(&g_sig.thr, NULL, sig_main, NULL) == 0;
    return 0;
}

int hi_video_pipe_grp(int in)
{
    return in >= 0 && in < g_vi.n && (g_up.vpss_up & (1u << in)) ? HI_DVR_VPSS_ANALOG + in : -1;
}

int hi_video_pipe_venc(int in) { return in >= 0 && in < g_vi.n && (g_up.venc & (1u << in)) ? in : -1; }

void hi_video_pipe_size(unsigned *w, unsigned *h)
{
    *w = g_vi.w;
    *h = g_vi.h;
}

int hi_video_pipe_sub_start(int in)
{
    if (in < 0 || in >= g_vi.n || !(g_up.vi_chns & (1u << in))) return -1;
    if (g_up.venc_sub & (1u << in)) return HI_DVR_VENC_SUB + in;
    if (!(g_up.vpss_up & g_up.vpss_sub & (1u << in))) {
        fprintf(stderr, "video_pipe: input %d has no sub-stream (%s)\n", in + 1,
                !g_sub ? "none was asked for when the inputs started: restart vigild" : "its VPSS channel is not up");
        return -1;
    }
    int ve = HI_DVR_VENC_SUB + in;
    if (venc_h264(ve, g_vi.sub_w, g_vi.sub_h) < 0) return -1;
    HI_S32 rc = bind_sub(in, ve, 1);
    if (rc == HI_SUCCESS && (rc = HI_MPI_VENC_StartRecvPic(ve)) != HI_SUCCESS) bind_sub(in, ve, 0);
    if (rc != HI_SUCCESS) {
        fprintf(stderr, "video_pipe: input %d's sub-stream: 0x%x\n", in + 1, rc);
        venc_destroy(ve);
        return -1;
    }
    g_up.venc_sub |= 1u << in;
    return ve;
}

void hi_video_pipe_sub_stop(int in)
{
    if (in < 0 || in >= HI_DVR_IN_MAX || !(g_up.venc_sub & (1u << in))) return;
    bind_sub(in, HI_DVR_VENC_SUB + in, 0);
    venc_destroy(HI_DVR_VENC_SUB + in);
    g_up.venc_sub &= ~(1u << in);
}

/* ---- snapshots: one JPEG channel ----------------------------------------------- */

static pthread_mutex_t g_jpeg_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_jpeg;                  /* the channel created and registered */

static int jpeg_create(void)
{
    if (g_jpeg) return 0;
    VENC_CHN_ATTR_S a;
    memset(&a, 0, sizeof a);
    a.stVeAttr.enType = PT_JPEG;
    a.stVeAttr.stAttrJpeg.u32MaxPicWidth = a.stVeAttr.stAttrJpeg.u32PicWidth = g_vi.w;
    a.stVeAttr.stAttrJpeg.u32MaxPicHeight = a.stVeAttr.stAttrJpeg.u32PicHeight = g_vi.h;
    a.stVeAttr.stAttrJpeg.u32BufSize = hi_dvr_jpeg_buf(g_vi.w, g_vi.h);
    a.stVeAttr.stAttrJpeg.bByFrame = HI_TRUE;
    const char *step = "CreateGroup";
    HI_S32 rc = HI_MPI_VENC_CreateGroup(HI_DVR_VENC_JPEG);
    if (rc == HI_SUCCESS || rc == (HI_S32)VENC_EXIST) step = "CreateChn", rc = HI_MPI_VENC_CreateChn(HI_DVR_VENC_JPEG, &a);
    if (rc == HI_SUCCESS || rc == (HI_S32)VENC_EXIST)
        step = "RegisterChn", rc = HI_MPI_VENC_RegisterChn(HI_DVR_VENC_JPEG, HI_DVR_VENC_JPEG);
    if (rc != HI_SUCCESS && rc != (HI_S32)VENC_EXIST) {
        fprintf(stderr, "VENC: JPEG channel %ux%u: %s 0x%x\n", g_vi.w, g_vi.h, step, rc);
        venc_destroy(HI_DVR_VENC_JPEG);
        return -1;
    }
    g_jpeg = 1;
    return 0;
}

/* The packs of one picture into one buffer (each may wrap: pu8Addr[0] +
 * u32Offset .. u32Len[0], then pu8Addr[1] .. u32Len[1]). */
static int jpeg_take(VENC_STREAM_S *s, unsigned char **out, size_t *len)
{
    size_t n = 0;
    for (HI_U32 i = 0; i < s->u32PackCount; ++i)
        n += s->pstPack[i].u32Len[0] - s->pstPack[i].u32Offset + (s->pstPack[i].pu8Addr[1] ? s->pstPack[i].u32Len[1] : 0);
    unsigned char *b = n ? malloc(n) : NULL;
    if (!b) return -1;
    size_t at = 0;
    for (HI_U32 i = 0; i < s->u32PackCount; ++i) {
        VENC_PACK_S *p = &s->pstPack[i];
        memcpy(b + at, p->pu8Addr[0] + p->u32Offset, p->u32Len[0] - p->u32Offset);
        at += p->u32Len[0] - p->u32Offset;
        if (p->pu8Addr[1] && p->u32Len[1]) {
            memcpy(b + at, p->pu8Addr[1], p->u32Len[1]);
            at += p->u32Len[1];
        }
    }
    *out = b;
    *len = at;
    return 0;
}

int hi_video_pipe_jpeg(int in, unsigned char **out, size_t *len, int timeout_ms)
{
    *out = NULL;
    *len = 0;
    if (in < 0 || in >= g_vi.n || !(g_up.vi_chns & (1u << in))) return -1;
    pthread_mutex_lock(&g_jpeg_lock);
    int ok = -1, chn = g_vi.in[in].chn, dev = g_vi.in[in].dev;
    HI_S32 rc;
    if (jpeg_create() < 0) goto out;
    if ((rc = bind_vi(chn, dev, HI_ID_GROUP, HI_DVR_VENC_JPEG)) != HI_SUCCESS) {
        fprintf(stderr, "VENC: JPEG bind to VI(%d) 0x%x\n", chn, rc);
        goto out;
    }
    VENC_RECV_PIC_PARAM_S rp = { .s32RecvPicNum = 1 };
    if ((rc = HI_MPI_VENC_StartRecvPicEx(HI_DVR_VENC_JPEG, &rp)) != HI_SUCCESS) {
        fprintf(stderr, "VENC: JPEG StartRecvPicEx 0x%x\n", rc);
        goto unbind;
    }
    HI_S32 fd = HI_MPI_VENC_GetFd(HI_DVR_VENC_JPEG);
    if (fd >= 0) {
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(fd, &rd);
        struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
        VENC_CHN_STAT_S st;
        if (select(fd + 1, &rd, NULL, NULL, &tv) > 0 && HI_MPI_VENC_Query(HI_DVR_VENC_JPEG, &st) == HI_SUCCESS &&
            st.u32CurPacks) {
            VENC_STREAM_S s;
            memset(&s, 0, sizeof s);
            s.pstPack = calloc(st.u32CurPacks, sizeof *s.pstPack);
            s.u32PackCount = st.u32CurPacks;
            if (s.pstPack && HI_MPI_VENC_GetStream(HI_DVR_VENC_JPEG, &s, HI_FALSE) == HI_SUCCESS) {
                ok = jpeg_take(&s, out, len);
                HI_MPI_VENC_ReleaseStream(HI_DVR_VENC_JPEG, &s);
            }
            free(s.pstPack);
        }
    }
    HI_MPI_VENC_StopRecvPic(HI_DVR_VENC_JPEG);
unbind:
    unbind_vi(chn, dev, HI_ID_GROUP, HI_DVR_VENC_JPEG);
out:
    pthread_mutex_unlock(&g_jpeg_lock);
    return ok;
}

void hi_video_pipe_stop(void)
{
    if (g_sig.running) {
        g_sig.stop = 1;
        pthread_join(g_sig.thr, NULL);
        g_sig.running = 0;
    }
    pthread_mutex_lock(&g_afe.lock);
    g_afe.used = 0;
    pthread_mutex_unlock(&g_afe.lock);
    for (int i = 0; i < g_vi.n; ++i) hi_video_pipe_sub_stop(i);
    pthread_mutex_lock(&g_jpeg_lock);
    if (g_jpeg) venc_destroy(HI_DVR_VENC_JPEG);
    g_jpeg = 0;
    pthread_mutex_unlock(&g_jpeg_lock);
    for (int i = 0; i < g_vi.n; ++i) {
        if (g_up.bound_venc & (1u << i)) unbind_vi(g_vi.in[i].chn, g_vi.in[i].dev, HI_ID_GROUP, i);
        if (g_up.venc & (1u << i)) venc_destroy(i);
        if (g_up.bound_vpss & (1u << i)) {
            MPP_CHN_S src = { .enModId = HI_ID_VIU, .s32DevId = g_vi.in[i].dev, .s32ChnId = g_vi.in[i].chn };
            MPP_CHN_S dst = { .enModId = HI_ID_VPSS, .s32DevId = HI_DVR_VPSS_ANALOG + i, .s32ChnId = 0 };
            HI_MPI_SYS_UnBind(&src, &dst);
        }
        if (g_up.vpss_up & (1u << i)) HI_MPI_VPSS_DisableChn(HI_DVR_VPSS_ANALOG + i, VPSS_CHN_OUT);
        if (g_up.vpss_sub & (1u << i)) HI_MPI_VPSS_DisableChn(HI_DVR_VPSS_ANALOG + i, VPSS_CHN_SUB);
        if (g_up.vpss & (1u << i)) {
            HI_MPI_VPSS_StopGrp(HI_DVR_VPSS_ANALOG + i);
            HI_MPI_VPSS_DestroyGrp(HI_DVR_VPSS_ANALOG + i);
        }
    }
    vi_down();
    memset(&g_up, 0, sizeof g_up);
    memset(&g_vi, 0, sizeof g_vi);
}
