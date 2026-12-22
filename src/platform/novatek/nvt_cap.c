/* SPDX-License-Identifier: GPL-3.0-or-later */
/* nvt_cap.c — analog inputs on NA51068 DVRs (nvt_cap.h).
 *
 * The decoder chips are vigil's own front end (src/platform/afe, through
 * afe_host.c: probe, init, the Mode's plan, signal and format, coax and
 * picture), on the I2C bus the board's chip family puts them on. Which
 * chip port reaches which of the SoC's BT.656 pads (XCAP0..3) is the
 * board's wiring: a table below, one row per board, its values taken from
 * the board's own firmware (what its application writes to the decoders'
 * port registers and the capture block), never guessed. A board not in
 * the table, or one whose chips do not answer, is an NVR here.
 *
 * The capture host is set up as a board's module_init does it (the open
 * libhdal's tools/hdal-cap.c, init_capture()): INIT_HOST with one VI per
 * pad used (VI v on its own pad XCAP v), REGISTER_VI with the time
 * division the plan's port multiplexing needs, then per time slot the
 * channel's VCH id (= vigil's input: videocap device n is input n) and
 * its norm (the plan's picture and rate).
 *
 * Each input's main stream: videocap OUT(in, 1) -> videoenc, bound, H.264
 * at the input's picture; a thread per input polls it (poll_list) and
 * copies its access units out (recv_list) to hal_cap_cb. Path 1, because
 * the live view takes path 0 and the capture's paths alternate its two
 * DMAs (path & 1). */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "hdal.h"

#include "afe_host.h"
#include "afe_plan.h"
#include "nvt_cap.h"
#include "nvt_hal.h"
#include "vg_thread.h"

/* ---- the boards ---------------------------------------------------------------------- */

/* The decoders' bus per chip family, from /nvt_info/BIN_NAME of the
 * board's device tree: what Xiongmai's per-chip fvideo builds open (I2C 1
 * on NT98321 boards, I2C 0 on NT98323 ones; OpenIPC/opennovatek's
 * open_fvideo, which also gives the chips their 27 MHz clock and takes
 * them out of reset, and must be loaded first). */
static const struct {
    const char *bin, *bus;
} k_family[] = {
    { "FW98321", "/dev/i2c-1" },
    { "FW98323", "/dev/i2c-0" },
};

typedef struct {
    uint8_t chip, port, xcap;           /* afe port (0-based, afe_dev_t.wired) -> pad */
} nvt_wire_t;

typedef struct {
    const char *name;
    const char *bin;                    /* BIN_NAME's start */
    int         chips;                  /* decoders answering on the family's bus */
    int         clk_inv;                /* VI_VPORT CLK_INV on every VI, -1: the driver's */
    /* A 4-mux port on both clock edges taken by two VIs on its pad, as
     * 2-channel TDM each: VI v on the rising edge (the port's inputs 0
     * and 2), VI v + 2 inverted (1 and 3); 0: one VI on both edges. */
    int         split_edges;
    /* measured on the board (0: unset): the decoders' port clock delay
     * step + 1 (afe_host_port_delay), each VI's capture clock delay + 1
     * (VI_VPORT clk_dly, VCAP 0x6478) */
    int         port_delay1;
    uint8_t     vi_dly1[4];
    int         nwire;
    nvt_wire_t  wire[NVT_CAP_IN_MAX / 2];
    /* The BNC connectors' order on each chip (afe_dev_t.inmap): BNC k of
     * a chip is its input inmap[k]; ninmap 0: the chip's own order. */
    int         ninmap;
    uint8_t     inmap[4];
} nvt_board_t;

/*
 * AHB80N04R-MH (NT98321, one NVP6158C at 0x30, 4 inputs): its stock
 * application enables the chip's ports 1 and 2 (bank 1 0xCA = 0x66; the
 * afe's ports 0 and 1 of the 2-port NVP6158C), each 2-mux, and captures
 * them on VI 0 and VI 1 from their own pads (TOP 0xC0 = 0) with the clock
 * inverted (VCAP 0x647C = 0xE3E3): port 1 on XCAP 0, port 2 on XCAP 1.
 * Read from the board's application running under qemu-bench (its
 * docs/novatek.md, "AHD capture"), not on a board.
 *
 * AHB80N16T-LM-V2 (NT98323, four NVP6158Cs at 0x30..0x33, 16 inputs): its
 * application drives only port 1 of each chip (0xCA = 0x22), 4-mux, chip k
 * on XCAP k; the same source.
 *
 * Not here: the AHB88N04R-LM (one NVP6158C, port 1 4-mux on XCAP 0) is the
 * MH's family and chip count, and nothing read at run time tells the two
 * apart yet; boards whose firmware has not been read (two decoders on an
 * NT98321) are left out until it is.
 */
static const nvt_board_t k_boards[] = {
    { "AHB80N04R-MH", "FW98321", 1, 1, 0, 0, { 0 }, 2, { { 0, 0, 0 }, { 0, 1, 1 } }, 0, { 0 } },
    { "AHB80N16T-LM-V2", "FW98323", 4, -1, 0, 0, { 0 }, 4, { { 0, 0, 0 }, { 1, 0, 1 }, { 2, 0, 2 }, { 3, 0, 3 } },
      0, { 0 } },
    /* the stock application's, read under qemu-bench: each NVP6168C's port
     * B (afe port 0) 4-mux on its own pad, split over two VIs per pad.
     * BNC 1-4 are chip 0's channels 2, 3, 0, 1 (0-based), BNC 5-8 chip
     * 1's the same: the stock firmware's CAM order, as seen on the board
     * (a camera on BNC 3 is chip 0's channel 0). */
    { "AHB8008R-LME-NVT", "FW98321", 2, 0, 1, 8, { 12, 12, 2, 2 }, 2, { { 0, 0, 0 }, { 1, 0, 1 } },
      4, { 2, 3, 0, 1 } },
};

static const char *const k_class[HAL_FMT_N] = {
    [HAL_FMT_D1] = "D1",       [HAL_FMT_720N] = "720N",   [HAL_FMT_960H] = "960H",
    [HAL_FMT_720P] = "720P",   [HAL_FMT_1080N] = "1080N", [HAL_FMT_1080P] = "1080P",
    [HAL_FMT_3M] = "3MP",      [HAL_FMT_4M] = "4MP",      [HAL_FMT_5M] = "5MP",
    [HAL_FMT_3MN] = "3M-N",    [HAL_FMT_4MN] = "4M-N",    [HAL_FMT_5MN] = "5M-N",
};

static struct {
    pthread_once_t     once;
    char               bin[32];
    const nvt_board_t *board;
    int                inputs;      /* the chips' inputs, counted over them */
    /* nvt_cap_up's, under the HAL's lock (one caller at a time) */
    int                up, vcap_init, host;
    afe_plan_t         plan;
    unsigned           w, h, fps;
    uint8_t            vis[4];      /* the VIs registered */
    int                nvi;
    /* Per input (the board's: videocap device n), its VI channel and the
     * picture it captures, under `lock` (afe_host's signal thread writes
     * them, from nvt_on_input, under afe_host's lock: `lock` is never held
     * around an afe_host call) */
    pthread_mutex_t    lock;
    struct {
        int8_t   vi, ch;            /* -1: none */
        uint8_t  dual;
        unsigned w, h, fps;
    } in[NVT_CAP_IN_MAX];
    void             (*resized)(int in);
} g = { .once = PTHREAD_ONCE_INIT, .lock = PTHREAD_MUTEX_INITIALIZER };

static void read_bin(void)
{
    FILE *f = fopen("/proc/device-tree/nvt_info/BIN_NAME", "r");
    if (!f) return;
    size_t n = fread(g.bin, 1, sizeof g.bin - 1, f);
    fclose(f);
    g.bin[n] = 0;
}

/* afe_host_probe's: the board whose family and chip count are these,
 * its wiring onto the chips. */
static void wire(afe_dev_t *devs, int n)
{
    for (size_t b = 0; b < sizeof k_boards / sizeof k_boards[0]; ++b) {
        const nvt_board_t *bd = &k_boards[b];
        if (strncmp(g.bin, bd->bin, strlen(bd->bin)) || bd->chips != n) continue;
        g.board = bd;
        for (int c = 0; c < n; ++c) {
            devs[c].ninmap = (uint8_t)bd->ninmap;
            memcpy(devs[c].inmap, bd->inmap, sizeof bd->inmap);
            devs[c].nwired = 0;
            for (int k = 0; k < bd->nwire; ++k)
                if (bd->wire[k].chip == c && devs[c].nwired < AFE_MAX_PORTS) devs[c].wired[devs[c].nwired++] = bd->wire[k].port;
        }
        return;
    }
}

static void probe(void)
{
    read_bin();
    const char *bus = NULL;
    for (size_t i = 0; i < sizeof k_family / sizeof k_family[0] && !bus; ++i)
        if (!strncmp(g.bin, k_family[i].bin, strlen(k_family[i].bin))) bus = k_family[i].bus;
    if (!bus) return;                   /* an NVR's chip, or not NA51068 */
    int n = afe_host_probe("novatek", bus, NULL, 0, wire);
    if (!n) return;
    if (!g.board) {
        fprintf(stderr, "novatek: %d analog decoder%s on %s (%s): this board's wiring to the capture is not "
                "known to vigil, its inputs are not used\n", n, n == 1 ? "" : "s", bus, g.bin);
        return;
    }
    const afe_dev_t *devs = afe_host_chips(&n);
    for (int c = 0; c < n; ++c) g.inputs += devs[c].caps->inputs;
    /* A class whose real-time format fits no slot of the board's ports
     * runs at its cameras' reduced rate, every input kept (AHD 1080P12.5
     * whole in the AHB8008R-LME-NVT's 74.25 MHz slots, 5M12.5 halved):
     * the stock firmware's 1080P and N classes on such a board. */
    afe_host_reduced(1);
    if (g.inputs > NVT_CAP_IN_MAX) g.inputs = NVT_CAP_IN_MAX;
    fprintf(stderr, "novatek: board %s: %d analog inputs\n", g.board->name, g.inputs);
}

static void probe_once(void) { pthread_once(&g.once, probe); }

int nvt_cap_audio_out(void)
{
    probe_once();
    return g.board ? afe_host_audio_out() : 0;
}

/* The board's pad for the plan's port k; -1 none. */
static int xcap_of(const afe_plan_t *p, int k)
{
    for (int i = 0; i < g.board->nwire; ++i)
        if (g.board->wire[i].chip == p->port[k].chip && g.board->wire[i].port == p->port[k].port)
            return g.board->wire[i].xcap;
    return -1;
}

/* The plan for `inputs` at class `cls` on the board's ports, from the
 * chips' capabilities alone (what the pools and the Mode are sized for). */
static int plan_for(const char *cls, int inputs, afe_plan_t *p)
{
    if (!g.board || !cls || afe_host_plan(cls, inputs, 0, 0, g.board->nwire, p) < 0) return -1;
    for (int k = 0; k < p->nport; ++k)
        if (xcap_of(p, k) < 0) return -1;
    return 0;
}

void nvt_cap_budget(hal_mode_budget_t *b)
{
    probe_once();
    if (!g.board || !g.inputs) return;
    int n;
    const afe_dev_t *devs = afe_host_chips(&n);
    for (int f = 1; f < HAL_FMT_N; ++f) {
        afe_plan_t p;
        if (!k_class[f] || plan_for(k_class[f], g.inputs, &p) < 0) continue;
        b->analog_fmts |= HAL_FMT_BIT(f);
        /* the plan's PAL rate, whole frames (the Mode shows "at 12 fps") */
        const afe_fmt_info_t *fi = afe_fmt_info(p.in);
        unsigned fps = fi->fps_num / (fi->fps_den ? fi->fps_den : 1);
        b->analog_fps[f] = (uint8_t)(fps < 25 ? fps : 0);
        for (int c = 0; c < n; ++c)
            if (devs[c].caps->partial_fmts & AFE_FMT_BIT(p.in)) b->analog_partial |= HAL_FMT_BIT(f);
    }
    if (!b->analog_fmts) return;
    b->analog_inputs = g.inputs;
    b->one_format = devs[0].caps->one_format;
    b->analog_fmt = b->analog_fmts & HAL_FMT_BIT(HAL_FMT_720P) ? HAL_FMT_720P : HAL_FMT_NONE;
    b->mixed = 1;
}

/* ---- memory ------------------------------------------------------------------------- */

#define LV_BUFS   4         /* a live view's capture pool keeps one of its count for the display (hdal-cap) */
#define ENC_BUFS  3
#define VPE_BUFS  3         /* the live view's scaler (hal_novatek.c cap_make) */
#define ENC_BUF_MS 3000
#define ENC_GOP_S 2

static unsigned frame_kb(unsigned w, unsigned h)
{
    return (unsigned)(((uint64_t)ALIGN_CEIL(w, 16) * ALIGN_CEIL(h, 16) * 3 / 2 + 1023) / 1024);
}

static int big_pic(const afe_fmt_info_t *fi) { return (uint64_t)fi->w * fi->h > 960u * 1080u; }

int nvt_cap_big(void) { return g.up && big_pic(afe_fmt_info(g.plan.pic)); }

static unsigned kbps_for(unsigned w, unsigned h)
{
    unsigned k = (unsigned)((uint64_t)w * h * 2048 / (1280 * 720));
    return k < 256 ? 256 : k;
}

int nvt_cap_pools(const hal_run_mode_t *m, nvt_cap_pool_t *out, int max)
{
    probe_once();
    afe_plan_t p;
    if (!m || m->analog < 1 || max < NVT_CAP_POOLS || m->afmt <= HAL_FMT_NONE || m->afmt >= HAL_FMT_N ||
        plan_for(k_class[m->afmt], m->analog, &p) < 0)
        return 0;
    const afe_fmt_info_t *fi = afe_fmt_info(p.pic);
    unsigned n = (unsigned)m->analog, fr = frame_kb(fi->w, fi->h);
    /* Pictures over 1080N's (1080P, the N classes over 2M), which run
     * at a reduced rate: the live view takes them at half their width
     * (hal_novatek.c cap_make: what a tile shows), the encoder whole with
     * a frame less, and its references a frame (the SDK's 8-channel DVR
     * layout, samples/hdal_product/DVR_8CH_max, has ENC_REF blocks of
     * 3244 KiB for 1080P: a frame and 3.5 %), so that eight inputs fit
     * the board's HDAL memory beside the decoders' pools. The live view's
     * scaler output pool (DISP0_IN, the display's) is grown by what its
     * pictures take over 1080N's. */
    int big = big_pic(fi);
    unsigned lv_fr = big ? frame_kb(ALIGN_CEIL(fi->w / 2, 8), fi->h) : fr, enc = big ? ENC_BUFS - 1 : ENC_BUFS;
    out[0] = (nvt_cap_pool_t){ HD_COMMON_MEM_DISP0_CAP_OUT_POOL, n * LV_BUFS * lv_fr };
    out[1] = (nvt_cap_pool_t){ HD_COMMON_MEM_ENC_CAP_OUT_POOL, n * enc * fr };
    /* The encoder's bitstream buffer: its rate over ENC_BUF_MS, and room. */
    out[2] = (nvt_cap_pool_t){ HD_COMMON_MEM_ENC_OUT_POOL,
                               n * (kbps_for(fi->w, fi->h) * (ENC_BUF_MS / 1000) / 8 + 512) };
    /* Reference frames: hdal-cap's block for one 1280x720 H.264 encoder
     * is 6 MiB, about 7 bytes a pixel (what 1080N runs with). */
    unsigned ref = big ? fr * 1035 / 1000
                       : (unsigned)((uint64_t)ALIGN_CEIL(fi->w, 16) * ALIGN_CEIL(fi->h, 16) * 7 / 1024);
    out[3] = (nvt_cap_pool_t){ HD_COMMON_MEM_ENC_REF_POOL, n * ref };
    unsigned vpe = n * VPE_BUFS * lv_fr, vpe_1080n = n * VPE_BUFS * frame_kb(960, 1080);
    out[4] = (nvt_cap_pool_t){ HD_COMMON_MEM_DISP0_IN_POOL, vpe > vpe_1080n ? vpe - vpe_1080n : 0 };
    return NVT_CAP_POOLS;
}

/* ---- the capture host --------------------------------------------------------------- */

#define DRV(id, arg, what)                                                                          \
    do {                                                                                            \
        HD_RESULT r_ = hd_videocap_drv_set(id, arg);                                                \
        if (r_ != HD_OK) {                                                                          \
            fprintf(stderr, "novatek: capture: %s: %d\n", what, (int)r_);                            \
            return -1;                                                                              \
        }                                                                                           \
    } while (0)

/* The time division of a port of `mux` inputs. A 2-mux port at 297 MB/s
 * is clocked at 148.5 MHz on both edges: the NVP6158 driver's 2MUX_FHD,
 * and the AHB80N04R-MH's application captures it in 2CH_DUALEDGE. With
 * more than one input the channel id rides in the EAV/SAV codes (that
 * application's VI_CTRL [7:6] = 1). */
static void vi_mode(const afe_plan_t *p, UINT32 *mode, HD_VIDEOCAP_VI_TDM *tdm, int *dual)
{
    *dual = p->dual_edge || (p->mux == 2 && p->rate_khz > 148500);
    if (p->mux == 4) {
        *mode = HD_VIDEOCAP_VI_MODE_4CH;
        *tdm = HD_VIDEOCAP_VI_TDM_4CH_MUX;
    } else if (p->mux == 2) {
        *mode = HD_VIDEOCAP_VI_MODE_2CH;
        *tdm = *dual ? HD_VIDEOCAP_VI_TDM_2CH_DUALEDGE : HD_VIDEOCAP_VI_TDM_2CH_MUX;
    } else {
        *mode = HD_VIDEOCAP_VI_MODE_1CH;
        *tdm = HD_VIDEOCAP_VI_TDM_1CH_BYPASS;
    }
}

/* Every VI an application can register, and the host, taken down
 * (errors where there is none). */
static void host_down(void)
{
    for (int v = 0; v < 4; ++v) {
        HD_VIDEOCAP_VI_ID id = { .vi = (UINT8)v };
        hd_videocap_drv_set(HD_VIDEOCAP_DRV_PARAM_DEREGISTER_VI, &id);
    }
    HD_VIDEOCAP_HOST_ID hid = { 0 };
    hd_videocap_drv_set(HD_VIDEOCAP_DRV_PARAM_UNINIT_HOST, &hid);
}

/* One VI as host_up registers it: its pad, its edge and which input each
 * of its time slots carries (-1: none). */
typedef struct {
    uint8_t vi, pad;
    int     clk_inv;                /* -1: the driver's */
    int     in[4];
} vi_plan_t;

/* Input `in`'s picture as the capture takes it: its chip's now
 * (afe_host_input_pic), else the plan's. */
static void in_pic(int in, afe_host_pic_t *pic)
{
    if (afe_host_input_pic(in, pic) == 0 && pic->w && pic->h) return;
    const afe_fmt_info_t *fi = afe_fmt_info(g.plan.pic);
    memset(pic, 0, sizeof *pic);
    pic->w = pic->samples = fi->w;
    pic->h = fi->h;
    pic->dup = 1;
    pic->fps_num = fi->fps_num;
    pic->fps_den = fi->fps_den ? fi->fps_den : 1;
    pic->interlaced = fi->interlaced;
    snprintf(pic->label, sizeof pic->label, "%s", fi->label);
}

static unsigned pic_fps(const afe_host_pic_t *p) { return (p->fps_num + p->fps_den / 2) / (p->fps_den ? p->fps_den : 1); }

/* VI channel (vi, ch) set to take picture `pic` (VI_CH_NORM): its line
 * as the chip sends it (an oversampled CVBS's samples, of which the
 * capture keeps one in `dup`), its rate and scan. */
static int ch_norm(int vi, int ch, int dual, const afe_host_pic_t *pic)
{
    HD_VIDEOCAP_VI_CH_NORM norm;
    memset(&norm, 0, sizeof norm);
    norm.vi = (UINT8)vi;
    norm.ch = (UINT8)ch;
    norm.cap_width = norm.org_width = pic->samples ? pic->samples : pic->w;
    norm.cap_height = norm.org_height = pic->h;
    norm.fps = pic_fps(pic);
    norm.format = HD_VIDEOCAP_VI_CH_FMT_BT656;
    norm.prog = pic->interlaced ? HD_VIDEOCAP_VI_CH_PROG_INTERLACE : HD_VIDEOCAP_VI_CH_PROG_PROGRESSIVE;
    norm.data_rate = HD_VIDEOCAP_VI_CH_DATA_RATE_SINGLE;
    norm.data_latch = dual ? HD_VIDEOCAP_VI_CH_DATA_LATCH_DUAL : HD_VIDEOCAP_VI_CH_DATA_LATCH_SINGLE;
    /* the vendor's norms for its decoder's oversampled modes: 2X_OVS for
     * a line twice the picture (SD 2EX_Btype halved), 4X for four times */
    norm.horiz_dup = pic->dup == 4 ? HD_VIDEOCAP_VI_CH_HORIZ_DUP_4X
                     : pic->dup == 2 ? HD_VIDEOCAP_VI_CH_HORIZ_DUP_2X_OVS : HD_VIDEOCAP_VI_CH_HORIZ_DUP_OFF;
    DRV(HD_VIDEOCAP_DRV_PARAM_VI_CH_NORM, &norm, "VI_CH_NORM");
    return 0;
}

/* The board's input (videocap device) the plan's port k carries as its
 * index `idx` (chip by chip, the chip's own channel order): the chip's
 * channel in the board's BNC order (afe_dev_t.inmap). */
static int board_in(const afe_plan_t *p, int k, int idx)
{
    int n;
    const afe_dev_t *devs = afe_host_chips(&n);
    int c = p->port[k].chip, base = 0;
    for (int i = 0; i < c && i < n; ++i) base += devs[i].caps->inputs;
    if (c >= n || idx < base) return idx;
    for (int j = 0; j < devs[c].ninmap; ++j)
        if (devs[c].inmap[j] == idx - base) return base + j;
    return idx;
}

static int vi_register(const vi_plan_t *q, HD_VIDEOCAP_VI_TDM tdm, int dual, int nslot, int split)
{
    HD_VIDEOCAP_VI vi;
    memset(&vi, 0, sizeof vi);
    vi.vi = q->vi;
    vi.global.src = (HD_VIDEOCAP_VI_SRC)(HD_VIDEOCAP_VI_SRC_XCAP0 + q->pad);
    vi.global.format = HD_VIDEOCAP_VI_FMT_BT656;
    vi.global.tdm = tdm;
    vi.global.id_extract = nslot > 1 ? HD_VIDEOCAP_VI_CHID_EAV_SAV : HD_VIDEOCAP_VI_CHID_NONE;
    vi.global.latch_edge = dual ? HD_VIDEOCAP_VI_LATCH_EDGE_DUAL : HD_VIDEOCAP_VI_LATCH_EDGE_SINGLE;
    vi.vport[0].clk_pin = q->pad;
    /* the board's measured capture delay, else the stock application's on
     * split pads (VCAP 0x6478 = 0x1111) */
    if (g.board->vi_dly1[q->vi & 3]) vi.vport[0].clk_dly = g.board->vi_dly1[q->vi & 3] - 1u;
    else if (split) vi.vport[0].clk_dly = 1;
    DRV(HD_VIDEOCAP_DRV_PARAM_REGISTER_VI, &vi, "REGISTER_VI");
    if (q->clk_inv >= 0) {
        HD_VIDEOCAP_VI_VPORT vp;
        memset(&vp, 0, sizeof vp);
        vp.vi = q->vi;
        vp.pid = HD_VIDEOCAP_VI_VPORT_PARAM_CLK_INV;
        vp.value = (UINT32)q->clk_inv;
        DRV(HD_VIDEOCAP_DRV_PARAM_VI_VPORT, &vp, "VI_VPORT CLK_INV");
    }
    for (int s = 0; s < nslot; ++s) {
        int in = q->in[s];
        if (in < 0) continue;
        /* In the 2-channel TDM modes a VI's channels are 0 and 2. */
        UINT8 ch = (UINT8)(nslot == 2 ? 2 * s : s);
        HD_VIDEOCAP_VI_CH_PARAM cp;
        memset(&cp, 0, sizeof cp);
        cp.vi = q->vi;
        cp.ch = ch;
        cp.pid = HD_VIDEOCAP_VI_CH_PARAM_VCH_ID;
        cp.value = (UINT32)in;
        DRV(HD_VIDEOCAP_DRV_PARAM_VI_CH_PARAM, &cp, "VI_CH_PARAM VCH_ID");
        afe_host_pic_t pic;
        in_pic(in, &pic);
        if (ch_norm(q->vi, ch, dual, &pic) < 0) return -1;
        if (in < NVT_CAP_IN_MAX) {
            pthread_mutex_lock(&g.lock);
            g.in[in].vi = (int8_t)q->vi;
            g.in[in].ch = (int8_t)ch;
            g.in[in].dual = (uint8_t)dual;
            g.in[in].w = pic.w;
            g.in[in].h = pic.h;
            g.in[in].fps = pic_fps(&pic);
            pthread_mutex_unlock(&g.lock);
        }
        fprintf(stderr, "novatek: input %d: VI %u channel %u, %s %ux%u%s\n", in + 1, q->vi, ch, pic.label, pic.w,
                pic.h, pic.dup > 1 ? " (oversampled line)" : "");
    }
    return 0;
}

static int host_up(const afe_plan_t *p)
{
    UINT32 mode;
    HD_VIDEOCAP_VI_TDM tdm;
    int dual;
    vi_mode(p, &mode, &tdm, &dual);
    /* split: the port's 4 inputs over two 2-channel VIs, one per edge */
    int split = g.board->split_edges && p->mux == 4 && dual;
    int nslot = split ? 2 : p->mux;
    if (split) {
        mode = HD_VIDEOCAP_VI_MODE_2CH;
        tdm = HD_VIDEOCAP_VI_TDM_2CH_MUX;
    }
    vi_plan_t q[4];
    int nq = 0;
    for (int k = 0; k < p->nport; ++k) {
        int v = xcap_of(p, k);
        for (int e = 0; e < (split ? 2 : 1) && nq < 4; ++e) {
            vi_plan_t *x = &q[nq++];
            x->vi = (uint8_t)(v + 2 * e);
            x->pad = (uint8_t)v;
            x->clk_inv = split ? e : g.board->clk_inv;
            for (int s = 0; s < 4; ++s) x->in[s] = -1;
            for (int s = 0; s < nslot; ++s) {
                int idx = split ? p->port[k].in[2 * s + e] : p->port[k].in[s];
                x->in[s] = idx < 0 ? -1 : board_in(p, k, idx);
            }
        }
    }
    HD_VIDEOCAP_HOST host;
    memset(&host, 0, sizeof host);
    g.nvi = 0;
    for (int i = 0; i < nq; ++i) {
        host.vi[g.nvi].vi = q[i].vi;
        host.vi[g.nvi].mode = mode;
        g.vis[g.nvi++] = q[i].vi;
    }
    host.nr_of_vi = (UINT32)g.nvi;
    /* What an earlier run left (vigild restarted, or killed) is taken
     * down first: the driver keeps its VIs registered and refuses them
     * again ("kdrv vi#0 already registered"), and takes INIT_HOST once. */
    host_down();
    DRV(HD_VIDEOCAP_DRV_PARAM_INIT_HOST, &host, "INIT_HOST");
    g.host = 1;
    const afe_fmt_info_t *fi = afe_fmt_info(p->pic);
    for (int i = 0; i < nq; ++i)
        if (vi_register(&q[i], tdm, split ? 0 : dual, nslot, split) < 0) return -1;
    char vis[24] = "";
    for (int i = 0, o = 0; i < g.nvi; ++i) o += snprintf(vis + o, sizeof vis - (size_t)o, "%s%u", i ? "," : "", g.vis[i]);
    fprintf(stderr, "novatek: capture: VI %s (%s), %d-mux%s, the Mode's %ux%u@%u%s\n", vis,
            split ? "two per pad, one per edge" : "XCAP pads alike", p->mux, dual ? " on both edges" : "", fi->w, fi->h, (fi->fps_num + fi->fps_den / 2) / (fi->fps_den ? fi->fps_den : 1),
            fi->interlaced ? " interlaced" : "");
    return 0;
}

/* afe_host: input `in`'s camera changed its picture (another format on
 * its chip). Before the host is up nothing is set yet (host_up reads each
 * input's picture); after, its VI channel takes the new norm at once and
 * the HAL restarts the input's lines at the new size (`resized`). From
 * afe_host's signal thread under its lock: only g.lock is taken here. */
static int nvt_on_input(int in, const afe_host_pic_t *pic)
{
    if (in < 0 || in >= NVT_CAP_IN_MAX || !g.host) return 0;
    pthread_mutex_lock(&g.lock);
    int vi = g.in[in].vi, ch = g.in[in].ch, dual = g.in[in].dual;
    int same = g.in[in].w == pic->w && g.in[in].h == pic->h && g.in[in].fps == pic_fps(pic);
    pthread_mutex_unlock(&g.lock);
    if (vi < 0) return 0;
    if (ch_norm(vi, ch, dual, pic) < 0) return -1;
    fprintf(stderr, "novatek: input %d: VI %d channel %d now %s %ux%u%s\n", in + 1, vi, ch, pic->label, pic->w, pic->h,
            pic->dup > 1 ? " (oversampled line)" : "");
    if (same) return 0;
    pthread_mutex_lock(&g.lock);
    g.in[in].w = pic->w;
    g.in[in].h = pic->h;
    g.in[in].fps = pic_fps(pic);
    void (*cb)(int) = g.resized;
    pthread_mutex_unlock(&g.lock);
    if (cb) cb(in);
    return 0;
}

void nvt_cap_on_resize(void (*cb)(int in))
{
    pthread_mutex_lock(&g.lock);
    g.resized = cb;
    pthread_mutex_unlock(&g.lock);
}

int nvt_cap_input(int in, unsigned *w, unsigned *h, unsigned *fps)
{
    if (in < 0 || in >= NVT_CAP_IN_MAX) return -1;
    pthread_mutex_lock(&g.lock);
    int ok = g.up && g.in[in].vi >= 0 && g.in[in].w && g.in[in].h;
    if (ok) *w = g.in[in].w, *h = g.in[in].h, *fps = g.in[in].fps;
    pthread_mutex_unlock(&g.lock);
    if (!ok && g.up) *w = g.w, *h = g.h, *fps = g.fps;      /* not on a VI: the Mode's */
    return g.up ? 0 : -1;
}

int nvt_cap_up(const hal_run_mode_t *m, unsigned *w, unsigned *h, unsigned *fps)
{
    probe_once();
    if (g.up) {
        *w = g.w, *h = g.h, *fps = g.fps;
        return 0;
    }
    if (!g.board || !m || m->analog < 1 || m->afmt <= HAL_FMT_NONE || m->afmt >= HAL_FMT_N || !k_class[m->afmt]) {
        fprintf(stderr, "novatek: no analog inputs in this mode or on this board\n");
        return -1;
    }
    /* The capture unit first: without its modules nothing below is worth
     * the chips' set-up (hundreds of register writes). */
    HD_RESULT r = hd_videocap_init();
    if (r != HD_OK) {
        fprintf(stderr, "novatek: hd_videocap_init: %d (open_vcap316_common and _host0 loaded?)\n", (int)r);
        return -1;
    }
    g.vcap_init = 1;
    afe_host_port_delay(g.board->port_delay1 - 1);
    afe_host_split_edges(g.board->split_edges);
    /* each input at its own camera's picture, any kind, as the stock
     * firmware: the capture follows each one (nvt_on_input) */
    pthread_mutex_lock(&g.lock);
    for (int in = 0; in < NVT_CAP_IN_MAX; ++in) g.in[in].vi = g.in[in].ch = -1;
    pthread_mutex_unlock(&g.lock);
    afe_host_mixed(1);
    afe_host_on_input(nvt_on_input);
    if (afe_host_bringup(k_class[m->afmt], m->analog, 0, 0, g.board->nwire, &g.plan) < 0) return -1;
    for (int k = 0; k < g.plan.nport; ++k)
        if (xcap_of(&g.plan, k) < 0) {
            fprintf(stderr, "novatek: the plan's port %d is not wired on this board\n", k);
            return -1;
        }
    if (host_up(&g.plan) < 0) return -1;
    const afe_fmt_info_t *fi = afe_fmt_info(g.plan.pic);
    g.w = fi->w;
    g.h = fi->h;
    g.fps = (fi->fps_num + fi->fps_den / 2) / (fi->fps_den ? fi->fps_den : 1);
    g.up = 1;
    afe_host_signal_start();
    *w = g.w, *h = g.h, *fps = g.fps;
    return 0;
}

void nvt_cap_down(void)
{
    for (int in = 0; in < NVT_CAP_IN_MAX; ++in) nvt_cap_enc_stop(in);
    if (g.up) afe_host_signal_stop();
    afe_host_on_input(NULL);
    if (g.host) host_down();
    if (g.vcap_init) hd_videocap_uninit();
    pthread_mutex_lock(&g.lock);
    g.up = g.host = g.vcap_init = 0;
    for (int in = 0; in < NVT_CAP_IN_MAX; ++in) g.in[in].vi = g.in[in].ch = -1;
    pthread_mutex_unlock(&g.lock);
}

/* ---- the main encoders -------------------------------------------------------------- */

#define ENC_PATH0 8         /* videoenc paths 8.. (0 the zero channel's, 1 its JPEG) */
#define BS_MAX    (2u << 20)

typedef struct {
    int             on;
    volatile int    stop;
    pthread_t       th;
    HD_PATH_ID      cap, enc;
    hal_cap_cb      cb;
    void           *user;
    volatile long long last_ms;
} enc_t;

static enc_t g_enc[NVT_CAP_IN_MAX];
static pthread_mutex_t g_enc_lock = PTHREAD_MUTEX_INITIALIZER;

static long long mono_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int au_key(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i + 3 < n; ++i) {
        if (p[i] || p[i + 1] || p[i + 2] != 1) continue;
        if ((p[i + 3] & 0x1f) == 5) return 1;
        i += 2;
    }
    return 0;
}

static void *enc_thread(void *arg)
{
    enc_t *e = arg;
    vg_thread_name("cap-enc%d", (int)(e - g_enc));
    char *buf = malloc(BS_MAX);
    uint8_t *au = malloc(BS_MAX);
    unsigned errs = 0;
    while (buf && au && !e->stop) {
        HD_VIDEOENC_POLL_LIST pl;
        memset(&pl, 0, sizeof pl);
        pl.path_id = e->enc;
        HD_RESULT r = hd_videoenc_poll_list(&pl, 1, 500);
        if (r != HD_OK || !pl.revent.event) {
            if (r != HD_OK && r != HD_ERR_TIMEDOUT && !errs++)
                fprintf(stderr, "novatek: capture encoder poll: %d\n", (int)r);
            continue;
        }
        HD_VIDEOENC_RECV_LIST rl;
        memset(&rl, 0, sizeof rl);
        rl.path_id = e->enc;
        rl.user_bs.p_user_buf = buf;
        rl.user_bs.user_buf_size = BS_MAX;
        r = hd_videoenc_recv_list(&rl, 1);
        if (r < 0 || rl.retval < 0) {
            if (!errs++) fprintf(stderr, "novatek: capture encoder recv: %d (%d)\n", (int)r, (int)rl.retval);
            continue;
        }
        size_t n = 0;
        for (UINT32 i = 0; i < rl.user_bs.pack_num && i < VENC_USER_BS_PACK_MAX; ++i) {
            char *pa = (char *)rl.user_bs.video_pack[i].user_buf_addr;
            UINT32 len = rl.user_bs.video_pack[i].size;
            if (pa < buf || pa + len > buf + BS_MAX || n + len > BS_MAX) {
                n = 0;
                break;
            }
            memcpy(au + n, pa, len);
            n += len;
        }
        if (!n) continue;
        e->last_ms = mono_ms();
        vg_au_t a = { VG_CODEC_H264, au, n, (uint64_t)rl.user_bs.timestamp, au_key(au, n), 0 };
        e->cb(e->user, &a);
    }
    free(buf);
    free(au);
    return NULL;
}

static void enc_close(int in)
{
    enc_t *e = &g_enc[in];
    if (e->enc) hd_videoenc_stop(e->enc);
    if (e->cap) hd_videocap_stop(e->cap);
    if (e->cap) hd_videocap_unbind(HD_VIDEOCAP_OUT(in, 1));
    if (e->enc) hd_videoenc_close(e->enc);
    if (e->cap) hd_videocap_close(e->cap);
    if (e->enc || e->cap) nvt_venc_put();
    e->enc = e->cap = 0;
}

int nvt_cap_enc_start(int in, hal_cap_cb cb, void *user)
{
    if (in < 0 || in >= NVT_CAP_IN_MAX || !g.up || in >= g.plan.inputs) return -1;
    pthread_mutex_lock(&g_enc_lock);
    enc_t *e = &g_enc[in];
    if (e->on) {
        pthread_mutex_unlock(&g_enc_lock);
        return -1;
    }
    const char *step = "videoenc init";
    HD_RESULT r = nvt_venc_get() == 0 ? HD_OK : HD_ERR_NG;
    if (r != HD_OK) goto bad;
    step = "videocap open";
    if ((r = hd_videocap_open(HD_VIDEOCAP_IN(in, 0), HD_VIDEOCAP_OUT(in, 1), &e->cap)) != HD_OK) {
        e->cap = 0;
        nvt_venc_put();
        goto bad;
    }
    step = "videoenc open";
    if ((r = hd_videoenc_open(HD_VIDEOENC_IN(0, ENC_PATH0 + in), HD_VIDEOENC_OUT(0, ENC_PATH0 + in), &e->enc)) != HD_OK) {
        e->enc = 0;
        goto undo;
    }
    HD_VIDEOCAP_PATH_CONFIG cc;
    memset(&cc, 0, sizeof cc);
    cc.data_pool[0].mode = HD_VIDEOCAP_POOL_ENABLE;
    cc.data_pool[0].ddr_id = DDR_ID0;
    cc.data_pool[0].counts = HD_VIDEOCAP_SET_COUNT(nvt_cap_big() ? ENC_BUFS - 1 : ENC_BUFS, 0);
    for (int i = 1; i < HD_VIDEOCAP_MAX_DATA_TYPE; ++i) cc.data_pool[i].mode = HD_VIDEOCAP_POOL_DISABLE;
    step = "videocap PATH_CONFIG";
    if ((r = hd_videocap_set(e->cap, HD_VIDEOCAP_PARAM_PATH_CONFIG, &cc)) != HD_OK) goto undo;
    unsigned w, h, fps;
    nvt_cap_input(in, &w, &h, &fps);
    HD_VIDEOCAP_OUT co = { .dim = { w, h }, .pxlfmt = HD_VIDEO_PXLFMT_YUV420, .dir = HD_VIDEO_DIR_NONE,
                           .frc = HD_VIDEO_FRC_RATIO(1, 1) };
    step = "videocap OUT";
    if ((r = hd_videocap_set(e->cap, HD_VIDEOCAP_PARAM_OUT, &co)) != HD_OK) goto undo;
    unsigned kbps = kbps_for(w, h);
    HD_VIDEOENC_PATH_CONFIG pc;
    memset(&pc, 0, sizeof pc);
    pc.max_mem.codec_type = HD_CODEC_TYPE_H264;
    pc.max_mem.max_dim.w = w;
    pc.max_mem.max_dim.h = h;
    pc.max_mem.bitrate = kbps * 1024;
    pc.max_mem.enc_buf_ms = ENC_BUF_MS;
    pc.data_pool[0].mode = HD_VIDEOENC_POOL_ENABLE;
    pc.data_pool[0].ddr_id = DDR_ID0;
    pc.data_pool[0].counts = HD_VIDEOENC_SET_COUNT(3, 0);
    pc.data_pool[0].max_counts = HD_VIDEOENC_SET_COUNT(3, 0);
    for (int i = 1; i < HD_VIDEOENC_MAX_DATA_TYPE; ++i) pc.data_pool[i].mode = HD_VIDEOENC_POOL_DISABLE;
    step = "videoenc PATH_CONFIG";
    if ((r = hd_videoenc_set(e->enc, HD_VIDEOENC_PARAM_PATH_CONFIG, &pc)) != HD_OK) goto undo;
    HD_VIDEOENC_IN ei = { .dim = { w, h }, .pxl_fmt = HD_VIDEO_PXLFMT_YUV420, .dir = HD_VIDEO_DIR_NONE };
    step = "videoenc IN";
    if ((r = hd_videoenc_set(e->enc, HD_VIDEOENC_PARAM_IN, &ei)) != HD_OK) goto undo;
    HD_VIDEOENC_OUT eo;
    memset(&eo, 0, sizeof eo);
    eo.codec_type = HD_CODEC_TYPE_H264;
    eo.h26x.gop_num = fps * ENC_GOP_S;
    eo.h26x.profile = HD_H264E_HIGH_PROFILE;
    eo.h26x.level_idc = HD_H264E_LEVEL_4_1;
    eo.h26x.entropy_mode = HD_H264E_CABAC_CODING;
    step = "videoenc OUT_ENC_PARAM";
    if ((r = hd_videoenc_set(e->enc, HD_VIDEOENC_PARAM_OUT_ENC_PARAM, &eo)) != HD_OK) goto undo;
    /* NA51068's HDAL has no OUT_RATE_CONTROL2 (the open libhdal's README). */
    HD_H26XENC_RATE_CONTROL rc;
    memset(&rc, 0, sizeof rc);
    rc.rc_mode = HD_RC_MODE_CBR;
    rc.cbr.bitrate = kbps * 1024;
    rc.cbr.frame_rate_base = fps;
    rc.cbr.frame_rate_incr = 1;
    rc.cbr.init_i_qp = rc.cbr.init_p_qp = 26;
    rc.cbr.min_i_qp = rc.cbr.min_p_qp = 10;
    rc.cbr.max_i_qp = rc.cbr.max_p_qp = 45;
    rc.cbr.static_time = 4;
    step = "videoenc OUT_RATE_CONTROL";
    if ((r = hd_videoenc_set(e->enc, HD_VIDEOENC_PARAM_OUT_RATE_CONTROL, &rc)) != HD_OK) goto undo;
    step = "bind";
    if ((r = hd_videocap_bind(HD_VIDEOCAP_OUT(in, 1), HD_VIDEOENC_IN(0, ENC_PATH0 + in))) != HD_OK) goto undo;
    step = "start";
    if ((r = hd_videocap_start(e->cap)) != HD_OK || (r = hd_videoenc_start(e->enc)) != HD_OK) goto undo;
    e->cb = cb;
    e->user = user;
    e->stop = 0;
    e->last_ms = 0;
    if (pthread_create(&e->th, NULL, enc_thread, e) != 0) {
        step = "thread";
        r = HD_ERR_NG;
        goto undo;
    }
    e->on = 1;
    pthread_mutex_unlock(&g_enc_lock);
    fprintf(stderr, "novatek: input %d: H.264 %ux%u@%u %u kbit/s\n", in + 1, w, h, fps, kbps);
    return 0;
undo:
    enc_close(in);
bad:
    pthread_mutex_unlock(&g_enc_lock);
    fprintf(stderr, "novatek: input %d encoder: %s: %d\n", in + 1, step, (int)r);
    return -1;
}

void nvt_cap_enc_stop(int in)
{
    if (in < 0 || in >= NVT_CAP_IN_MAX) return;
    pthread_mutex_lock(&g_enc_lock);
    enc_t *e = &g_enc[in];
    if (e->on) {
        e->stop = 1;
        pthread_join(e->th, NULL);
        enc_close(in);
        e->on = 0;
    }
    pthread_mutex_unlock(&g_enc_lock);
}

int nvt_cap_enc_pause(int in, hal_cap_cb *cb, void **user)
{
    if (in < 0 || in >= NVT_CAP_IN_MAX) return 0;
    pthread_mutex_lock(&g_enc_lock);
    enc_t *e = &g_enc[in];
    int on = e->on;
    *cb = e->cb;
    *user = e->user;
    pthread_mutex_unlock(&g_enc_lock);
    if (on) nvt_cap_enc_stop(in);
    return on;
}

int nvt_cap_enc_active(int in)
{
    if (in < 0 || in >= NVT_CAP_IN_MAX) return 0;
    long long t = g_enc[in].last_ms;
    return t && mono_ms() - t < 2000;
}

int nvt_cap_enc_idr(int in)
{
    if (in < 0 || in >= NVT_CAP_IN_MAX) return -1;
    pthread_mutex_lock(&g_enc_lock);
    enc_t *e = &g_enc[in];
    int rc = -1;
    if (e->on && e->enc) {
        HD_H26XENC_REQUEST_IFRAME req = { .enable = TRUE };
        /* The encoder takes it at its next frame (HDAL applies a set
         * parameter to a started path without a restart). */
        rc = hd_videoenc_set(e->enc, HD_VIDEOENC_PARAM_OUT_REQUEST_IFRAME, &req) == HD_OK ? 0 : -1;
    }
    pthread_mutex_unlock(&g_enc_lock);
    return rc;
}
