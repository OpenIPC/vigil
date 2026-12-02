/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe_tp2823.c — Techpoint TP2823, 4-channel HD-TVI (720P, 1080P) and
 * CVBS (960H) decoder; two of its output ports are set by its driver.
 *
 * No datasheet was found. The source is the chip vendor's own driver as
 * HiSilicon ships it in the Hi3521A SDK V1.0.5.0, mpp/extdrv/tp2823
 * (Techpoint's "TP2802 Linux Module" 0.3.4, which also drives the
 * TP2802C/D and TP2822; OpenIPC/openhisilicon kernel/tp2823/hi3521a,
 * 30bfcf7): its register facts are generated into afe_tp2823_seq.c by
 * scripts/afe/nvp_vendor.py; the rest is cited where it is written.
 * JUAN's DVR application (dulton/FNF_Project1 hidvr-git/app/hdtvi_drv.c,
 * 661d005) has the same TP2823 set-up and calls its SD 960H.
 *
 * What the driver has: TVI 720P25/30/50/60 and 1080P25/30 (its "V1"
 * timings), TVI 2.0 720P ("V2", not offered here: vigil's TVI 720P is the
 * first timing) and CVBS NTSC/PAL. No AHD and no CVI: those came with the
 * TP2824/TP2825.
 *
 * The same driver drives the TP2822 (0xFF 0x22: TVI only, the TP2823's
 * output modes) and the TP2802C/D (0xFF 0x02, 0xFD 0/1: TVI only, its own
 * module load, no `output`); their tables are in afe_tp2802_seq.c
 * (scripts/afe/tp_vendor.py).
 *
 * Registers below 0x40 are per channel, behind the page register 0x40
 * (0-3 one channel, 4 all of them); 0x40 and up are the chip's.
 * Not run on hardware. */
#include <stddef.h>

#include "afe_nvp.h"

/* drv_state: the driver's `output` module parameter in force. */
enum { OUT_1CH, OUT_2CH, OUT_DDR, OUT_N };

typedef struct {
    afe_fmt_t fmt;
    const afe_seq_t *seq[OUT_N][4];
    const unsigned *len[OUT_N][4];
} row_t;

#define S(f, o) { tp2823_seq_##f##_##o##_0, tp2823_seq_##f##_##o##_1, tp2823_seq_##f##_##o##_2, \
                  tp2823_seq_##f##_##o##_3 }
#define L(f, o) { &tp2823_seq_##f##_##o##_0_len, &tp2823_seq_##f##_##o##_1_len, \
                  &tp2823_seq_##f##_##o##_2_len, &tp2823_seq_##f##_##o##_3_len }
#define DECL1(f, o, c) extern const afe_seq_t tp2823_seq_##f##_##o##_##c[]; \
                       extern const unsigned tp2823_seq_##f##_##o##_##c##_len;
#define DECLO(f, o) DECL1(f, o, 0) DECL1(f, o, 1) DECL1(f, o, 2) DECL1(f, o, 3)
#define DECL(f) DECLO(f, 1ch) DECLO(f, 2ch) DECLO(f, ddr)
DECL(tvi_720p25) DECL(tvi_720p30) DECL(tvi_1080p25) DECL(tvi_1080p30) DECL(cvbs_ntsc_960h) DECL(cvbs_pal_960h)
DECL(tvi_720p50) DECL(tvi_720p60)
extern const afe_seq_t tp2823_seq_init_1ch[], tp2823_seq_init_2ch[], tp2823_seq_init_ddr[];
extern const unsigned tp2823_seq_init_1ch_len, tp2823_seq_init_2ch_len, tp2823_seq_init_ddr_len;
#define ROW(f, n) { f, { S(n, 1ch), S(n, 2ch), S(n, ddr) }, { L(n, 1ch), L(n, 2ch), L(n, ddr) } }
static const row_t rows[] = {
    ROW(AFE_FMT_TVI_720P25, tvi_720p25), ROW(AFE_FMT_TVI_720P30, tvi_720p30),
    ROW(AFE_FMT_TVI_1080P25, tvi_1080p25), ROW(AFE_FMT_TVI_1080P30, tvi_1080p30),
    ROW(AFE_FMT_CVBS_NTSC_960H, cvbs_ntsc_960h), ROW(AFE_FMT_CVBS_PAL_960H, cvbs_pal_960h),
    ROW(AFE_FMT_TVI_720P50, tvi_720p50), ROW(AFE_FMT_TVI_720P60, tvi_720p60),
};
#undef ROW
#undef S
#undef L
#undef DECL1

/* The TP2822's: the same layout, tp2822_seq_*. */
#define S(f, o) { tp2822_seq_##f##_##o##_0, tp2822_seq_##f##_##o##_1, tp2822_seq_##f##_##o##_2, \
                  tp2822_seq_##f##_##o##_3 }
#define L(f, o) { &tp2822_seq_##f##_##o##_0_len, &tp2822_seq_##f##_##o##_1_len, \
                  &tp2822_seq_##f##_##o##_2_len, &tp2822_seq_##f##_##o##_3_len }
#define DECL1(f, o, c) extern const afe_seq_t tp2822_seq_##f##_##o##_##c[]; \
                       extern const unsigned tp2822_seq_##f##_##o##_##c##_len;
DECL(tvi_720p25) DECL(tvi_720p30) DECL(tvi_720p50) DECL(tvi_720p60) DECL(tvi_1080p25) DECL(tvi_1080p30)
extern const afe_seq_t tp2822_seq_init_1ch[], tp2822_seq_init_2ch[], tp2822_seq_init_ddr[];
extern const unsigned tp2822_seq_init_1ch_len, tp2822_seq_init_2ch_len, tp2822_seq_init_ddr_len;
#define ROW(f, n) { f, { S(n, 1ch), S(n, 2ch), S(n, ddr) }, { L(n, 1ch), L(n, 2ch), L(n, ddr) } }
static const row_t rows2822[] = {
    ROW(AFE_FMT_TVI_720P25, tvi_720p25), ROW(AFE_FMT_TVI_720P30, tvi_720p30),
    ROW(AFE_FMT_TVI_720P50, tvi_720p50), ROW(AFE_FMT_TVI_720P60, tvi_720p60),
    ROW(AFE_FMT_TVI_1080P25, tvi_1080p25), ROW(AFE_FMT_TVI_1080P30, tvi_1080p30),
};
#undef ROW

static const row_t *row_of(const afe_dev_t *d, afe_fmt_t f)
{
    const row_t *t = d->drv->chip == AFE_CHIP_TP2822 ? rows2822 : rows;
    unsigned n = d->drv->chip == AFE_CHIP_TP2822 ? sizeof rows2822 / sizeof rows2822[0] : sizeof rows / sizeof rows[0];
    for (unsigned i = 0; i < n; ++i)
        if (t[i].fmt == f) return &t[i];
    return NULL;
}

static int set_chn(afe_dev_t *d, int ch)
{
    const row_t *r = row_of(d, d->fmt[ch]);
    if (!r) return AFE_EUNSUP;
    return afe_run_seq(d, r->seq[d->drv_state][ch], *r->len[d->drv_state][ch]);
}

/* The module's load for `output` (tp2802_comm_init(), the 720P25 mode on
 * every channel, PLL, ADC and soft resets), then every set channel's
 * format again as the watchdog would find it. */
static int load(afe_dev_t *d, int out)
{
    static const afe_seq_t *const init[2][OUT_N] = {
        { tp2823_seq_init_1ch, tp2823_seq_init_2ch, tp2823_seq_init_ddr },
        { tp2822_seq_init_1ch, tp2822_seq_init_2ch, tp2822_seq_init_ddr } };
    static const unsigned *const ilen[2][OUT_N] = {
        { &tp2823_seq_init_1ch_len, &tp2823_seq_init_2ch_len, &tp2823_seq_init_ddr_len },
        { &tp2822_seq_init_1ch_len, &tp2822_seq_init_2ch_len, &tp2822_seq_init_ddr_len } };
    int c = d->drv->chip == AFE_CHIP_TP2822;
    int rc = afe_run_seq(d, init[c][out], *ilen[c][out]);
    if (rc) return rc;
    d->drv_state = (uint8_t)out;
    for (int ch = 0; ch < 4; ++ch)
        if (d->fmt[ch] != AFE_FMT_NONE && (rc = set_chn(d, ch))) return rc;
    return 0;
}

static int init(afe_dev_t *d)
{
    return load(d, OUT_1CH);        /* the module's default `output` */
}

static int set_inputs(afe_dev_t *d, const afe_fmt_t *fmts)
{
    for (int ch = 0; ch < 4; ++ch)
        if (fmts[ch] != AFE_FMT_NONE && !row_of(d, fmts[ch])) return AFE_EUNSUP;
    for (int ch = 0; ch < 4; ++ch) {
        if (fmts[ch] == AFE_FMT_NONE) continue;
        int rc = set_chn(d, ch);        /* d->fmt holds fmts already (afe.c) */
        if (rc) return rc;
    }
    return 0;
}

/* ---- ports ------------------------------------------------------------- */

/* One input's byte rate (the NVP chips' figures for the same pictures:
 * the driver states only its modes' clocks, 148.5 MHz for MUX_1CH and
 * MUX_2CH and 297 MHz data on a 148.5 MHz clock for DDR_2CH). */
static int rate(afe_fmt_t f)
{
    const afe_fmt_info_t *i = afe_fmt_info(f);
    if (f == AFE_FMT_NONE) return 0;
    if (i->signal == AFE_SIG_CVBS) return 37125;
    if (i->h == 720 && i->fps_num <= 30) return 74250;
    return 148500;
}

static int port_rate(const afe_dev_t *d, const afe_port_cfg_t *cfg)
{
    return nvp_port_rate(d, cfg, rate);
}

/* The driver's `output` a port configuration means: one channel a port
 * (MUX_1CH), two at up to 148.5 MHz (MUX_2CH), two at 297 MHz on both
 * edges (DDR_2CH). -1: none. */
static int out_of(const afe_dev_t *d, const afe_port_cfg_t *cfg)
{
    int r = port_rate(d, cfg);
    if (r < 0 || cfg->half || cfg->phase || cfg->delay >= 0) return -1;
    if (cfg->mux == 1) return r <= 148500 && !cfg->dual_edge ? OUT_1CH : -1;
    if (cfg->mux != 2) return -1;
    if (r <= 148500) return cfg->dual_edge ? -1 : OUT_2CH;
    return r == 297000 && cfg->dual_edge ? OUT_DDR : -1;
}

/* TP282x_output(): the output selects are 0xF6 (port 1) and 0xF7 (port
 * 2), a nibble a slot: MUX_1CH 0x00/0x11 (channel 1 on port 1, 2 on 2),
 * MUX_2CH 0x10/0x32, DDR_2CH 0x18/0x32 (0x08 on port 1's first slot: the
 * mode). All of it, and the BT.656 header (0x02) and 0x35 of every
 * channel, follow `output`: a change loads the driver's set-up for the
 * new one, as a module reload with the parameter would. */
static int set_port(afe_dev_t *d, int port, const afe_port_cfg_t *cfg, int dry)
{
    int out = out_of(d, cfg);
    if (out < 0) return AFE_EUNSUP;
    for (int p = 0; p < d->caps->ports; ++p)
        if (p != port && (d->ports_set & (1u << p)) && out_of(d, &d->port[p]) != out) return AFE_ECOMBO;
    if (dry) return 0;
    int rc;
    if (out != d->drv_state && (rc = load(d, out))) return rc;
    uint8_t v = (uint8_t)(cfg->in[cfg->mux == 2 ? 1 : 0] << 4 | cfg->in[0]);
    if (out == OUT_DDR && port == 0) v |= 0x08;
    return nvp_wr(d, d->bank >= 0 ? (uint8_t)d->bank : 4, (uint8_t)(0xF6 + port), v);
}

/* ---- status ------------------------------------------------------------ */

/* The watchdog's loss test (TP2802_watchdog_deamon): page ch, 0x01 bit 7
 * (VDLOSS), or with 0x2F = 0x08 an 0x04 of 0x30 or more. */
static int loss_of(afe_dev_t *d, int ch, uint8_t *status, int *lost)
{
    uint8_t mode, agc;
    int rc;
    if ((rc = nvp_rd(d, (uint8_t)ch, 0x01, status)) || (rc = nvp_rd(d, (uint8_t)ch, 0x2F, &mode))) return rc;
    *lost = (*status >> 7) & 1;
    if (!*lost && mode == 0x08) {
        if ((rc = nvp_rd(d, (uint8_t)ch, 0x04, &agc))) return rc;
        *lost = agc >= 0x30;
    }
    return 0;
}

static int video_loss(afe_dev_t *d, uint32_t *mask)
{
    *mask = 0;
    for (int ch = 0; ch < 4; ++ch) {
        uint8_t st;
        int lost, rc = loss_of(d, ch, &st, &lost);
        if (rc) return rc;
        if (lost) *mask |= 1u << ch;
    }
    return 0;
}

/* Locked: 0x01 & 0x68 == 0x68 (FLAG_LOCKED); the format: 0x03 [3:0]
 * (tp2823.h: 0 720P60, 1 720P50, 2 1080P30, 3 1080P25, 4 720P30,
 * 5 720P25, 6 SD, 0x0C/0x0D 720P30/25 V2). SD carries no standard: the
 * watchdog tries PAL and NTSC in turn until the channel locks, so it is
 * the input's own standard when locked at it, PAL guessed otherwise. */
static int detect(afe_dev_t *d, int in, afe_status_t *st)
{
    uint8_t status, cv;
    int lost, rc;
    if ((rc = loss_of(d, in, &status, &lost))) return rc;
    st->novideo = (uint8_t)lost;
    st->locked = (status & 0x68) == 0x68;
    if (lost) return 0;
    if ((rc = nvp_rd(d, (uint8_t)in, 0x03, &cv))) return rc;
    cv &= 0x0F;
    switch (cv) {
    case 0: st->fmt = AFE_FMT_TVI_720P60; break;
    case 1: st->fmt = AFE_FMT_TVI_720P50; break;
    case 2: st->fmt = AFE_FMT_TVI_1080P30; break;
    case 3: st->fmt = AFE_FMT_TVI_1080P25; break;
    case 4: st->fmt = AFE_FMT_TVI_720P30; break;
    case 5: st->fmt = AFE_FMT_TVI_720P25; break;
    case 6: case 0x0E:
        if (d->drv->chip != AFE_CHIP_TP2823) break;     /* SD only on the TP2823 (the watchdog) */
        if (afe_fmt_info(d->fmt[in])->signal == AFE_SIG_CVBS && st->locked) st->fmt = d->fmt[in];
        else st->fmt = AFE_FMT_CVBS_PAL_960H, st->guessed = 1;
        break;
    default: break;            /* the V2 timings: not offered */
    }
    return 0;
}

/* TP2802_SET_IMAGE_ADJUST writes 0x10 brightness, 0x11 contrast, 0x12
 * saturation, 0x13 hue and 0x14 sharpness [4:0] in the channel's page,
 * values from its caller; no scale is given. Steps as the NVP chips':
 * two units, hue one (a circle), sharpness one step per three units.
 * Brightness as a signed offset: an assumption (no datasheet). */
static const afe_pic_reg_t pic[AFE_PICS] = {
    [AFE_PIC_BRIGHTNESS] = { 0x10, 0, 8, 1, 0, 2 },
    [AFE_PIC_CONTRAST] = { 0x11, 0, 8, 0, 0, 2 },
    [AFE_PIC_SATURATION] = { 0x12, 0, 8, 0, 0, 2 },
    [AFE_PIC_HUE] = { 0x13, 0, 8, 0, 1, 1 },
    [AFE_PIC_SHARPNESS] = { 0x14, 0, 5, 0, 0, -3 },
};

#define B AFE_FMT_BIT
#define TVI (B(AFE_FMT_TVI_720P25) | B(AFE_FMT_TVI_720P30) | B(AFE_FMT_TVI_720P50) | B(AFE_FMT_TVI_720P60) | \
             B(AFE_FMT_TVI_1080P25) | B(AFE_FMT_TVI_1080P30))
#define FMTS (TVI | B(AFE_FMT_CVBS_NTSC_960H) | B(AFE_FMT_CVBS_PAL_960H))
static const afe_caps_t caps = {
    .chip = AFE_CHIP_TP2823, .name = "TP2823",
    .inputs = 4, .ports = 2,
    .in_fmts = FMTS, .partial_fmts = 0, .detect_fmts = FMTS,
    .mux_mask = 1 | 2, .half_width = 0,
    .clocks_khz = { 148500, 297000 },
};

static const afe_caps_t caps2822 = {
    .chip = AFE_CHIP_TP2822, .name = "TP2822",
    .inputs = 4, .ports = 2,
    .in_fmts = TVI, .partial_fmts = 0, .detect_fmts = TVI,
    .mux_mask = 1 | 2, .half_width = 0,
    .clocks_khz = { 148500, 297000 },
};

const afe_driver_t afe_tp2823 = {
    .chip = AFE_CHIP_TP2823, .techpoint = 1, .bank_reg = 0x40, .dev_id = 0x23, .caps = &caps,
    .init = init, .set_inputs = set_inputs,
    .set_port = set_port, .port_rate = port_rate,
    .detect = detect, .video_loss = video_loss,
    .pic = pic,
};

const afe_driver_t afe_tp2822 = {
    .chip = AFE_CHIP_TP2822, .techpoint = 1, .bank_reg = 0x40, .dev_id = 0x22, .caps = &caps2822,
    .init = init, .set_inputs = set_inputs,
    .set_port = set_port, .port_rate = port_rate,
    .detect = detect, .video_loss = video_loss,
    .pic = pic,
};

/* ---- TP2802C/D ----------------------------------------------------------
 * The driver's tp2802_comm_init() per revision (0xFD: 0 TP2802C, 1
 * TP2802D), then per channel tp2802_set_video_mode() alone (no SYSCLK, no
 * data set: those are the TP2822/23's). It has no `output`: the TP2802C's
 * load writes 0x4B 0x10 and 0x4C 0x32 (tbl_tp2802_common_oe), which read
 * as the TP2823's slot nibbles (0xF6/0xF7 in MUX_2CH): channels 1/2 on the
 * first port, 3/4 on the second, at the 148.5 MHz its PLL table sets. That
 * reading has no source of its own: docs/afe.md lists it as unverified. */
#define D1(f, c) extern const afe_seq_t tp2802_seq_##f##_##c[]; extern const unsigned tp2802_seq_##f##_##c##_len;
#define D(f) D1(f, 0) D1(f, 1) D1(f, 2) D1(f, 3)
D(tvi_720p25) D(tvi_720p30) D(tvi_720p50) D(tvi_720p60) D(tvi_1080p25) D(tvi_1080p30)
extern const afe_seq_t tp2802c_seq_init[], tp2802d_seq_init[];
extern const unsigned tp2802c_seq_init_len, tp2802d_seq_init_len;

typedef struct {
    afe_fmt_t fmt;
    const afe_seq_t *seq[4];
    const unsigned *len[4];
} row2802_t;
#define R(fm, f) { fm, { tp2802_seq_##f##_0, tp2802_seq_##f##_1, tp2802_seq_##f##_2, tp2802_seq_##f##_3 }, \
                   { &tp2802_seq_##f##_0_len, &tp2802_seq_##f##_1_len, &tp2802_seq_##f##_2_len, &tp2802_seq_##f##_3_len } }
static const row2802_t rows2802[] = {
    R(AFE_FMT_TVI_720P25, tvi_720p25), R(AFE_FMT_TVI_720P30, tvi_720p30),
    R(AFE_FMT_TVI_720P50, tvi_720p50), R(AFE_FMT_TVI_720P60, tvi_720p60),
    R(AFE_FMT_TVI_1080P25, tvi_1080p25), R(AFE_FMT_TVI_1080P30, tvi_1080p30),
};
#undef R

static const row2802_t *row2802(afe_fmt_t f)
{
    for (unsigned i = 0; i < sizeof rows2802 / sizeof rows2802[0]; ++i)
        if (rows2802[i].fmt == f) return &rows2802[i];
    return NULL;
}

static int init2802(afe_dev_t *d)
{
    return d->rev_id == 1 ? afe_run_seq(d, tp2802d_seq_init, tp2802d_seq_init_len)
                          : afe_run_seq(d, tp2802c_seq_init, tp2802c_seq_init_len);
}

static int set_inputs2802(afe_dev_t *d, const afe_fmt_t *fmts)
{
    for (int ch = 0; ch < 4; ++ch)
        if (fmts[ch] != AFE_FMT_NONE && !row2802(fmts[ch])) return AFE_EUNSUP;
    for (int ch = 0; ch < 4; ++ch) {
        const row2802_t *r = row2802(fmts[ch]);
        int rc;
        if (r && (rc = afe_run_seq(d, r->seq[ch], *r->len[ch]))) return rc;
    }
    return 0;
}

static int set_port2802(afe_dev_t *d, int port, const afe_port_cfg_t *cfg, int dry)
{
    if (cfg->mux != 2 || cfg->in[0] != 2 * port || cfg->in[1] != 2 * port + 1 || cfg->half || cfg->phase ||
        cfg->delay >= 0 || cfg->dual_edge || port_rate(d, cfg) > 148500)
        return AFE_EUNSUP;
    (void)dry;
    return 0;                   /* the load's 0x4B/0x4C carry it */
}

static const char *rev2802(uint8_t rev)
{
    return rev == 0 ? "TP2802C" : rev == 1 ? "TP2802D" : NULL;
}

static const afe_caps_t caps2802 = {
    .chip = AFE_CHIP_TP2802, .name = "TP2802",
    .inputs = 4, .ports = 2,
    .in_fmts = TVI, .partial_fmts = 0, .detect_fmts = TVI,
    .mux_mask = 2, .half_width = 0,
    .clocks_khz = { 148500 },
};
#undef TVI
#undef FMTS
#undef B

const afe_driver_t afe_tp2802 = {
    .chip = AFE_CHIP_TP2802, .techpoint = 1, .bank_reg = 0x40, .dev_id = 0x02, .caps = &caps2802,
    .rev_name = rev2802,
    .init = init2802, .set_inputs = set_inputs2802,
    .set_port = set_port2802, .port_rate = port_rate,
    .detect = detect, .video_loss = video_loss,
    .pic = pic,
};
