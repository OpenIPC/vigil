/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe_nvp6134.c — Nextchip NVP6134C, 4-channel "Universal RX": CVBS and
 * AHD up to 1080P per channel, 2 output ports.
 *
 * Written from the NVP6134C datasheet (2016.10.12, rev 1.0); pN below is
 * its PDF page. Its register layout (status in bank 0, output ports in
 * bank 1) is the NVP6158C's too, so those parts are shared (nvp_uni_*).
 *
 * The datasheet gives two settings for a format and they disagree:
 * Table 2.1 (p12, the mode codes alone) and the Guide Note's Table 7.1
 * (p87: codes, sampling and decoder clocks, output clock) with 7.2's
 * subcarrier values. 7.1 is the only complete recipe, so it is the one
 * written; its 720P25/30 rows use the _EX modes (AHD_MD B/A) at
 * 37.125 MHz sampling where Table 2.1 says AHD_MD 7/6. 3M/4M/5M get
 * Table 2.1's codes only: p88 sends their setup to Nextchip.
 *
 * Not run on hardware yet. The Xiongmai Hi3520DV200 board's NVP6134
 * (ID 0x90 at 0x30) ran AHD 720P25 through the vendor's module, which
 * also writes registers in banks 5-8, 9 and 0x11 that the datasheet
 * calls not for users (p50); this driver does not. */
#include <string.h>

#include "afe_nvp.h"

/* ---- shared with the NVP6158C ------------------------------------------- */

/* Byte rate of one input on a port. The clocks are 37.125/74.25/148.5 MHz
 * steps (VPORT_x_OCLK_SEL, p79). 720P25/30 runs at 74.25 MHz and
 * 720P50/60 and 1080P at 148.5 (timing figures 2.9 and 2.11, p18-p19);
 * SD at the 37.125 step. The 3M/4M/5M rate is not given: p25 pairs a
 * 3M_NRT input with a 1080P one on a 297 MHz 2-channel port, so they are
 * taken as 1080P's. */
static int uni_rate(afe_fmt_t f)
{
    switch (afe_fmt_info(f)->full) {
    case AFE_FMT_NONE: return 0;
    case AFE_FMT_CVBS_NTSC_D1: case AFE_FMT_CVBS_PAL_D1:
    case AFE_FMT_CVBS_NTSC_960H: case AFE_FMT_CVBS_PAL_960H: return 37125;
    case AFE_FMT_AHD_720P25: case AFE_FMT_AHD_720P30: return 74250;
    default: return 148500;
    }
}

int nvp_uni_port_rate(const afe_dev_t *d, const afe_port_cfg_t *cfg)
{
    return nvp_port_rate(d, cfg, uni_rate);
}

int nvp_uni_set_port(afe_dev_t *d, int port, const afe_port_cfg_t *cfg, int dry)
{
    int rate = nvp_uni_port_rate(d, cfg);
    if (rate < 0) return rate;
    if (rate == 0) rate = 148500;         /* nothing set: the reset default, 0x46 (p45) */
    int clk = cfg->dual_edge ? rate / 2 : rate;
    /* VPORT_x_OCLK_SEL (p79): 0-3 74.25 MHz, 4-5 148.5 MHz, 8-B 37.125 MHz,
     * each with a phase. 297 MHz exists only as 148.5 on both edges
     * (p23, 0xCD[6:4] = 4 with the dual-edge clock). */
    int sel, phases;
    switch (clk) {
    case 37125: sel = 0x8; phases = 4; break;
    case 74250: sel = 0x0; phases = 4; break;
    case 148500: sel = 0x4; phases = 2; break;
    default: return AFE_EUNSUP;
    }
    if (cfg->phase >= phases) return AFE_EINVAL;
    sel += cfg->phase;
    int dly = cfg->delay >= 0 ? cfg->delay : 6;   /* default 0x46 (p45) */
    if (dry) return 0;

    /* VPORTx_SEQy (p78): the channel in slot y, +8 for its H_half picture
     * (Tables 2.4-2.6, p20-p22). A 1- or 2-input port repeats its order
     * over the four slots. */
    uint8_t seq[4];
    for (int s = 0; s < 4; ++s)
        seq[s] = (uint8_t)(cfg->in[s % cfg->mux] + (cfg->half ? 8 : 0));
    uint8_t base = (uint8_t)(0xC2 + 2 * port);
    int rc;
    if ((rc = nvp_wr(d, 1, base, (uint8_t)(seq[1] << 4 | seq[0]))) ||
        (rc = nvp_wr(d, 1, base + 1, (uint8_t)(seq[3] << 4 | seq[2]))))
        return rc;
    /* VPORT_x_CH_OUT_SEL: 0 one channel, 2 two, 8 four. Port 1's is
     * 0xC8[7:4] and port 2's 0xC9[3:0] in the register map (p45) and the
     * detail (p78); Table 2.6 (p22) has the nibbles the other way round. */
    uint8_t outsel = cfg->mux == 1 ? 0 : cfg->mux == 2 ? 2 : 8;
    rc = port == 0 ? nvp_rmw(d, 1, 0xC8, 0xF0, (uint8_t)(outsel << 4))
                   : nvp_rmw(d, 1, 0xC9, 0x0F, outsel);
    if (rc) return rc;
    if ((rc = nvp_wr(d, 1, (uint8_t)(0xCD + port), (uint8_t)(sel << 4 | dly)))) return rc;
    /* VCLK_x_EN [6:5], VDO_x_EN [2:1] (p78): a port left off is Hi-Z. */
    uint8_t en = (uint8_t)((0x20 << port) | (0x02 << port));
    return nvp_rmw(d, 1, 0xCA, en, en);
}

int nvp_uni_video_loss(afe_dev_t *d, uint32_t *mask)
{
    uint8_t v;
    int rc = nvp_rd(d, 0, 0xA8, &v);   /* NOVID_0x, 1 = no video (p62) */
    if (rc) return rc;
    *mask = v & 0x0F;
    return 0;
}

afe_fmt_t nvp_uni_classify(uint8_t code)
{
    /* 7.3 "When Auto Detection, Video Format Classifier" (p88). SD is
     * reported at 960H: the classifier gives the standard, not a width. */
    switch (code) {
    case 0x00: return AFE_FMT_CVBS_NTSC_960H;
    case 0x10: return AFE_FMT_CVBS_PAL_960H;
    case 0x20: return AFE_FMT_AHD_720P30;
    case 0x21: return AFE_FMT_AHD_720P25;
    case 0x22: return AFE_FMT_AHD_720P60;
    case 0x23: return AFE_FMT_AHD_720P50;
    case 0x30: return AFE_FMT_AHD_1080P30;
    case 0x31: return AFE_FMT_AHD_1080P25;
    default: return AFE_FMT_NONE;
    }
}

int nvp_uni_detect(afe_dev_t *d, int in, afe_status_t *st)
{
    uint8_t novid, lock, code;
    int rc;
    if ((rc = nvp_rd(d, 0, 0xA8, &novid)) ||       /* NOVID_0x (p62) */
        (rc = nvp_rd(d, 0, 0xE2, &lock)))          /* H_LOCK_0x (p65) */
        return rc;
    st->novideo = (novid >> in) & 1;
    st->locked = (lock >> in) & 1;
    if (st->novideo) return 0;
    /* The classifier of channel n is in bank 5+n (p88). */
    if ((rc = nvp_rd(d, (uint8_t)(5 + in), 0xF0, &code))) return rc;
    st->fmt = nvp_uni_classify(code);
    return 0;
}

int nvp_uni_init(afe_dev_t *d)
{
    int rc;
    /* EACH_REG_SET = 0xF (p60): each channel's registers its own, so
     * channels can run different formats. */
    if ((rc = nvp_wr(d, 0, 0x80, 0x0F))) return rc;
    for (int ch = 0; ch < 4; ++ch)         /* PD_VCHx: AFE on (p51) */
        if ((rc = nvp_wr(d, 0, (uint8_t)ch, 0x00))) return rc;
    /* CH_RST_x = 1 is "channel on", PD_DEC_x = 0 "decoder clock on" (p76). */
    if ((rc = nvp_wr(d, 1, 0x97, 0x0F))) return rc;
    return nvp_wr(d, 1, 0x98, 0x00);
}

/* ---- NVP6134C formats ----------------------------------------------------- */

typedef struct {
    afe_fmt_t fmt;
    uint8_t vfmt;       /* bank 0 0x08+ch: AUTO/BSF_MODE/VIDEO_FORMAT (p51) */
    uint8_t md;         /* bank 0 0x81+ch: SD_MD [7:4] / AHD_MD [3:0] */
    uint8_t spl;        /* bank 0 0x85+ch: SPL_MD (Table 2.1, p12) */
    uint8_t clocks;     /* the ADC/PRE/DEC clocks and FSC below are given */
    uint8_t adc;        /* bank 1 0x84+ch [3:0]: ADC_CLK */
    uint8_t dec_pre;    /* bank 1 0x8C+ch: DEC_CLK [7:4] / PRE_CLK [3:0] */
    uint8_t fsc[4];     /* bank 9 0x50+4ch.. (Table 7.2, p87) */
} fmt_row_t;

/* Table 7.1 (p87) gives each clock as a range, a frequency with its
 * phases (0~3, 4~5, 6~7, 8~B); the first phase of each is used. SD_NT
 * and SD_PAL are its SD_2EX modes (SD_MD C/D). */
static const fmt_row_t rows[] = {
    { AFE_FMT_AHD_1080P30, 0x00, 0x02, 0, 1, 0x0, 0x40, { 0x2C, 0xF0, 0xCA, 0x52 } },
    { AFE_FMT_AHD_1080P25, 0x00, 0x03, 0, 1, 0x0, 0x40, { 0xAB, 0x7D, 0xC3, 0x52 } },
    { AFE_FMT_AHD_720P60,  0x00, 0x04, 0, 1, 0x0, 0x40, { 0x2C, 0xF9, 0xC5, 0x52 } },
    { AFE_FMT_AHD_720P50,  0x00, 0x05, 0, 1, 0x0, 0x40, { 0x2C, 0xE7, 0xCF, 0x52 } },
    { AFE_FMT_AHD_720P30,  0x00, 0x0A, 0, 1, 0x8, 0x48, { 0xED, 0x00, 0xE5, 0x4E } },
    { AFE_FMT_AHD_720P25,  0x00, 0x0B, 0, 1, 0x8, 0x48, { 0x45, 0x08, 0x10, 0x4F } },
    { AFE_FMT_CVBS_NTSC_960H, 0xA0, 0xC0, 0, 1, 0x6, 0x46, { 0x1E, 0x7C, 0xF0, 0x21 } },
    { AFE_FMT_CVBS_PAL_960H,  0xDD, 0xD0, 0, 1, 0x6, 0x46, { 0xCB, 0x8A, 0x09, 0x2A } },
    /* Table 2.1: SPL_MD 4 and AHD_MD 4 for all three; nothing else. */
    { AFE_FMT_AHD_3M18, 0x00, 0x04, 0x4, 0, 0, 0, { 0 } },
    { AFE_FMT_AHD_4M15, 0x00, 0x04, 0x4, 0, 0, 0, { 0 } },
    { AFE_FMT_AHD_5M12, 0x00, 0x04, 0x4, 0, 0, 0, { 0 } },
};

static const fmt_row_t *row_of(afe_fmt_t f)
{
    for (unsigned i = 0; i < sizeof rows / sizeof rows[0]; ++i)
        if (rows[i].fmt == f) return &rows[i];
    return NULL;
}

static int set_inputs(afe_dev_t *d, const afe_fmt_t *fmts)
{
    for (int ch = 0; ch < 4; ++ch) {
        if (fmts[ch] == AFE_FMT_NONE) continue;
        const fmt_row_t *r = row_of(fmts[ch]);
        if (!r) return AFE_EUNSUP;
        int rc;
        if ((rc = nvp_wr(d, 0, (uint8_t)(0x08 + ch), r->vfmt)) ||
            (rc = nvp_wr(d, 0, (uint8_t)(0x81 + ch), r->md)) ||
            (rc = nvp_rmw(d, 0, (uint8_t)(0x85 + ch), 0x0F, r->spl)))
            return rc;
        if (!r->clocks) continue;
        /* Table 7.1's ADC_CLK is 1x84[3:0] (bank 1), PRE/DEC_CLK 1x8C. */
        if ((rc = nvp_rmw(d, 1, (uint8_t)(0x84 + ch), 0x0F, r->adc)) ||
            (rc = nvp_wr(d, 1, (uint8_t)(0x8C + ch), r->dec_pre)))
            return rc;
        for (int i = 0; i < 4; ++i)
            if ((rc = nvp_wr(d, 9, (uint8_t)(0x50 + 4 * ch + i), r->fsc[i]))) return rc;
    }
    return 0;
}

#define B AFE_FMT_BIT
static const afe_caps_t caps = {
    .chip = AFE_CHIP_NVP6134, .name = "NVP6134C",
    .inputs = 4, .ports = 2,
    .in_fmts = B(AFE_FMT_CVBS_NTSC_960H) | B(AFE_FMT_CVBS_PAL_960H) |
               B(AFE_FMT_AHD_720P25) | B(AFE_FMT_AHD_720P30) | B(AFE_FMT_AHD_720P50) |
               B(AFE_FMT_AHD_720P60) | B(AFE_FMT_AHD_1080P25) | B(AFE_FMT_AHD_1080P30) |
               B(AFE_FMT_AHD_3M18) | B(AFE_FMT_AHD_4M15) | B(AFE_FMT_AHD_5M12),
    /* SD: Table 7.1's SD_2EX setting; the output width it makes is not
     * stated (Table 2.1 lists both 720 and 960). */
    .partial_fmts = B(AFE_FMT_CVBS_NTSC_960H) | B(AFE_FMT_CVBS_PAL_960H) |
                    B(AFE_FMT_AHD_3M18) | B(AFE_FMT_AHD_4M15) | B(AFE_FMT_AHD_5M12),
    .detect_fmts = B(AFE_FMT_CVBS_NTSC_960H) | B(AFE_FMT_CVBS_PAL_960H) |
                   B(AFE_FMT_AHD_720P25) | B(AFE_FMT_AHD_720P30) | B(AFE_FMT_AHD_720P50) |
                   B(AFE_FMT_AHD_720P60) | B(AFE_FMT_AHD_1080P25) | B(AFE_FMT_AHD_1080P30),
    .mux_mask = 1 | 2 | 4,
    .half_width = 1,
    .clocks_khz = { 37125, 74250, 148500, 297000 },
    .audio_in = 4, .mic_in = 1, .audio_out = 1,
};
#undef B

/* DEV_ID 0x90 with REV_ID 0x01 is the NVP6134C (p66). The vendor's driver
 * (common.h: NVP6134B_R0_ID) has the NVP6134B at the same ID, REV_ID 0. */
static const char *rev_name(uint8_t rev)
{
    return rev == 0x01 ? "NVP6134C" : rev == 0x00 ? "NVP6134B" : "NVP6134";
}

const afe_driver_t afe_nvp6134 = {
    .chip = AFE_CHIP_NVP6134, .id_bank = 0, .dev_id = 0x90, .caps = &caps,
    .rev_name = rev_name,
    .init = nvp_uni_init, .set_inputs = set_inputs,
    .set_port = nvp_uni_set_port, .port_rate = nvp_uni_port_rate,
    .detect = nvp_uni_detect, .video_loss = nvp_uni_video_loss,
};
