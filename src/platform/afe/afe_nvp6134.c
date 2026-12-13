/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe_nvp6134.c — Nextchip NVP6134C, 4-channel "Universal RX": CVBS and
 * AHD up to 5M, TVI and CVI up to 1080P per channel, 2 output ports.
 *
 * Two sources. The NVP6134C datasheet (2016.10.12, rev 1.0; pN below is
 * its PDF page) gives identification, status and the output ports. Format
 * set-up comes from Nextchip's own driver, the one that ran the Xiongmai
 * Hi3520DV200 board's NVP6134 (ID 0x90 at 0x30) in AHD 720P25 2-mux
 * (vigil#29): OpenIPC/openhisilicon kernel/nvp6134c, nvp6134_ex_170306,
 * commit 396a491 ("vendor" below). The datasheet's format tables are
 * incomplete (p88 sends 3M/4M/5M to Nextchip) and disagree with each
 * other (720P25/30 is AHD_MD 7/6 in Table 2.1, p12, and B/A in Table 7.1,
 * p87); the vendor writes 7/6 (video.c nvp6134_setchn_ahd_720p), as
 * Table 2.1 does, with the clocks and the many registers in banks 5-8, 9,
 * 0x0A/0x0B and 0x11 that the datasheet calls not for users (p50). Its
 * register facts are written here as data (afe_nvp6134_seq.c, generated
 * by scripts/afe/nvp_vendor.py), not its code.
 *
 * A third, for what the vendor driver has no mode for: Xiongmai's Sofia,
 * the AHB7004T-MH-V2's stock firmware, its register writes read while it
 * ran under emulation: four 1080N inputs a port at 297 MHz on one edge
 * (oclk 0x66, select 6) and the output enables of the ports a plan leaves
 * unused (bank 1 0xCA). Kept by hand here (docs/afe.md says why).
 *
 * The register layout (status in bank 0, output ports in bank 1) is the
 * NVP6158C's too, so those parts are shared (nvp_uni_*). */
#include <string.h>

#include "afe_nvp.h"

/* ---- shared with the NVP6158C ------------------------------------------- */

/* Byte rate of one input on a port: the vendor's port modes (video.c
 * nvp6134_set_portmode, its comments) run one SD input at 37.125 MHz
 * (1MUX_SD), 720P25/30 at 74.25 (1MUX_HD), and 720P50/60, 1080P and the
 * 3M/4M/5M/8M NRT formats at 148.5 (1MUX_HD5060, 1MUX_FHD, 1MUX_4M_NRT;
 * two of them, 2MUX_FHD, at 297 on both edges). The datasheet agrees for
 * SD, 720P and 1080P (figures 2.9 and 2.11, p18-p19); the NVP6158C's
 * driver has the same rates (nvp6158_set_portmode). TVI and CVI run at
 * the AHD format's rate. */
static int uni_rate(afe_fmt_t f)
{
    const afe_fmt_info_t *i = afe_fmt_info(f);
    switch (f) {
    case AFE_FMT_NONE: return 0;
    /* The NVP6168's real-time formats over 2M: 1MUX_FHD on both edges of
     * 148.5, 297 MB/s (Rockchip's NVP6158 driver, nvp6158_drv.c:866-873). */
    case AFE_FMT_AHD_1080P50: case AFE_FMT_AHD_1080P60: case AFE_FMT_AHD_3M25: case AFE_FMT_AHD_3M30:
    case AFE_FMT_AHD_4M25: case AFE_FMT_AHD_4M30: case AFE_FMT_AHD_5M20: case AFE_FMT_AHD_8M12:
    case AFE_FMT_AHD_8M15:
        return 297000;
    /* AHD 1080P at half rate (the NVP6168's AHD20_1080P_12_5P_EX and
     * _15P_EX): half the lines a second of 1080P25/30, 74.25 MB/s, what
     * a 720P25/30 one sends: a whole 1080P picture in a 74.25 MHz slot.
     * Xiongmai's AHB80N DVR application switches AHD 2M cameras to it
     * over the coax ("2M RT to NRT" in its log strings). */
    case AFE_FMT_AHD_1080P12: case AFE_FMT_AHD_1080P15:
        return 74250;
    default: break;
    }
    /* an oversampled CVBS (the 6168's 2EX_Btype) at its samples' rate */
    if (i->signal == AFE_SIG_CVBS) return 37125 * (i->ovs > 1 ? i->ovs : 1);
    if (i->h == 720 && i->fps_den == 1 && i->fps_num <= 30) return 74250;
    return 148500;
}

int nvp_uni_port_rate(const afe_dev_t *d, const afe_port_cfg_t *cfg)
{
    return nvp_port_rate(d, cfg, uni_rate);
}

/* The NVP6134C's port modes (vendor nvp6134_set_portmode). Clock bytes:
 * 1MUX_SD 0x86, 1MUX_HD / 2MUX_SD / 2MUX_HD_X 0x16 (74.25 MHz, its second
 * phase), 2MUX_FHD 0x56 (two full-width inputs at 297 on both edges),
 * every other 148.5 MHz mode 0x46. TM clock manual (0x20) for 2MUX_SD,
 * 4MUX_SD and 4MUX_HD_X (four 720N); 2mix cif (0x10) for two SD or two
 * half-width inputs (2MUX_SD, 2MUX_HD_X, 2MUX_FHD_X, 2MUX_MIX). */
static nvp_uni_mode_t prof_6134(const afe_dev_t *d, const afe_port_cfg_t *cfg, int rate, int clk)
{
    const afe_fmt_info_t *i = afe_fmt_info(d->fmt[cfg->in[0]]);
    /* A port of slots (slot_khz): its kind is the slot's, whatever its
     * first input sends (four 720N: 37.125 a slot). */
    int sd = i->signal == AFE_SIG_CVBS,
        hd720 = cfg->slot_khz ? cfg->slot_khz == 37125 : uni_rate(d->fmt[cfg->in[0]]) == 74250;
    nvp_uni_mode_t m = { 0x46, 0x00, 0x00 };
    if (clk == 37125) m.oclk = 0x86;
    else if (clk == 74250) m.oclk = 0x16;
    else if (rate == 297000 && cfg->mux == 2 && !cfg->half) m.oclk = 0x56;
    /* 297 MHz on one edge ("single up", the vendor's commented 0x66 for
     * 4MUX_HD and 4MUX_FHD_X): what Xiongmai's Sofia runs on the
     * AHB7004T-MH-V2's Hi3520DV300 (bank 1 0xCD = 0x66). */
    if (clk == 297000 && cfg->mux == 4) m.oclk = 0x66;
    if ((sd && cfg->mux > 1) || (cfg->mux == 4 && cfg->half && hd720)) m.tm = 0x20;
    if (cfg->mux == 2 && (sd || cfg->half)) m.cif = 0x10;
    return m;
}

/* Whether input `in` goes halved on port `cfg`: every one on a plain
 * half-width port; on one of slots, those faster than the slot (the
 * vendor's 4MUX_MIX: H_half for a 1080P channel, not for a 720P one). */
static int half_slot(const afe_dev_t *d, const afe_port_cfg_t *cfg, int in)
{
    if (!cfg->half) return 0;
    return !cfg->slot_khz || (unsigned)uni_rate(d->fmt[in]) > cfg->slot_khz;
}

/* A port as the vendors' set_portmode() sets it; their ports 1 and 2
 * (the 6134B/C and 6158C have two) are ours 0 and 1. */
/* `psel`: the chip's own number for the port, the vendors' `portsel`
 * (the 2-port parts send on their ports 1 and 2, the 4-port ones on 0-3). */
int nvp_uni_port_sel(afe_dev_t *d, int psel, const afe_port_cfg_t *cfg, int dry, nvp_uni_prof_fn prof)
{
    int rate = nvp_uni_port_rate(d, cfg);
    if (rate < 0) return rate;
    if (rate == 0) rate = 148500;         /* nothing set: the reset default, 0x46 (p45) */
    int clk = cfg->dual_edge ? rate / 2 : rate;
    /* VPORT_x_OCLK_SEL (p79): 0-3 74.25 MHz, 4-5 148.5 MHz, 8-B 37.125 MHz,
     * each with a phase. 297 MHz is 148.5 on both edges (p23, 0xCD[6:4] =
     * 4 with the dual-edge clock), or select 6 on one edge (below). */
    int base, phases;
    switch (clk) {
    case 37125: base = 0x8; phases = 4; break;
    case 74250: base = 0x0; phases = 4; break;
    case 148500: base = 0x4; phases = 2; break;
    /* 297 MHz on one edge: select 6 (the vendor's 0x66, "single up"); not
     * in the datasheet's table, which stops at 148.5 (p79). */
    case 297000: base = 0x6; phases = 2; break;
    default: return AFE_EUNSUP;
    }
    if (cfg->phase > phases) return AFE_EINVAL;
    nvp_uni_mode_t m = prof(d, cfg, rate, clk);
    /* One edge at 297 only where the chip's profile has it (the NVP6134's
     * four-input ports, as Sofia runs them). */
    if (clk == 297000 && m.oclk >> 4 != 0x6) return AFE_EUNSUP;
    if (dry) return 0;
    int sel = cfg->phase ? base + cfg->phase - 1 : m.oclk >> 4;
    int dly = cfg->delay >= 0 ? cfg->delay : m.oclk & 0x0F;

    int rc;
    /* CHID_VINx (bank 0 0x55/0x56 nibbles, p44): the channel ID in a
     * multiplexed stream's EAV/SAV, its slot in the port. The vendors
     * write 0x56 = 0x10 for 1- and 2-mux, 0x32 for 4-mux; with one input
     * a port leaves the reset pattern 0x10 (ID = channel & 1). */
    for (int s = 0; s < cfg->mux; ++s) {
        int in = cfg->in[s];
        uint8_t id = (uint8_t)(cfg->mux == 1 ? (in & 1) : s);
        if (cfg->split_edges && cfg->dual_edge && cfg->mux == 4) id = (uint8_t)((s & 1) << 1 | s >> 1);
        uint8_t sh = (uint8_t)(in & 1 ? 4 : 0);
        if ((rc = nvp_rmw(d, 0, (uint8_t)(0x55 + in / 2), (uint8_t)(0x0F << sh), (uint8_t)(id << sh))))
            return rc;
    }
    /* VPORTx_SEQy (p78): the channel in slot y, +8 for its H_half picture
     * (Tables 2.4-2.6, p20-p22). A 1- or 2-input port repeats its order
     * over the four slots, as the vendors' 0x10/0x10 and 0x32/0x32. */
    uint8_t seq[4];
    for (int s = 0; s < 4; ++s)
        seq[s] = (uint8_t)(cfg->in[s % cfg->mux] + (half_slot(d, cfg, cfg->in[s % cfg->mux]) ? 8 : 0));
    uint8_t reg = (uint8_t)(0xC0 + 2 * psel);
    if ((rc = nvp_wr(d, 1, reg, (uint8_t)(seq[1] << 4 | seq[0]))) ||
        (rc = nvp_wr(d, 1, reg + 1, (uint8_t)(seq[3] << 4 | seq[2]))))
        return rc;
    /* VPORT_x_CH_OUT_SEL: 0 one channel, 2 two, 8 four. Port 1's is
     * 0xC8[7:4] and port 2's 0xC9[3:0] in the register map (p45), the
     * detail (p78) and the vendors; Table 2.6 (p22) has them the other way. */
    uint8_t outsel = cfg->mux == 1 ? 0 : cfg->mux == 2 ? 2 : 8;
    rc = psel & 1 ? nvp_rmw(d, 1, (uint8_t)(0xC8 + psel / 2), 0xF0, (uint8_t)(outsel << 4))
                  : nvp_rmw(d, 1, (uint8_t)(0xC8 + psel / 2), 0x0F, outsel);
    if (rc) return rc;
    if ((rc = nvp_wr(d, 1, (uint8_t)(0xCC + psel), (uint8_t)(sel << 4 | dly)))) return rc;
    if (m.cif >= 0 && ((rc = nvp_wr(d, 1, 0xE4, (uint8_t)m.cif)) || (rc = nvp_wr(d, 1, 0xE5, (uint8_t)m.cif))))
        return rc;
    if ((rc = nvp_wr(d, 1, (uint8_t)(0xA0 + psel), m.tm))) return rc;
    /* VCLK_x_EN [6:5], VDO_x_EN [2:1] (p78): a port left off is Hi-Z. */
    uint8_t en = (uint8_t)((0x10 << psel) | (0x01 << psel));
    return nvp_rmw(d, 1, 0xCA, en, en);
}

int nvp_uni_port(afe_dev_t *d, int port, const afe_port_cfg_t *cfg, int dry, nvp_uni_prof_fn prof)
{
    return nvp_uni_port_sel(d, port + 1, cfg, dry, prof);
}

int nvp_uni_set_port(afe_dev_t *d, int port, const afe_port_cfg_t *cfg, int dry)
{
    return nvp_uni_port(d, port, cfg, dry, prof_6134);
}

/* VCLK_x_EN / VDO_x_EN (bank 1 0xCA, p78) of the ports set up alone.
 * The vendor's common init turns both on (0x66) and nothing turns one
 * off; Xiongmai's Sofia leaves the AHB7004T-MH-V2's unused second port
 * off (0xCA = 0x22 with four inputs on the first): a port driving lines
 * the board shares fights whatever else drives them. */
int nvp_uni_ports_only(afe_dev_t *d)
{
    uint8_t en = 0;
    for (int p = 0; p < d->caps->ports; ++p)
        if (d->ports_set & (1u << p)) en |= (uint8_t)((0x10 << (p + 1)) | (0x01 << (p + 1)));
    return nvp_wr(d, 1, 0xCA, en);     /* 0: a chip the plan does not use, all off */
}

int nvp_uni_restart(afe_dev_t *d, int ch, int sd)
{
    int rc;
    if ((rc = nvp_wr(d, 9, (uint8_t)(0x40 + ch), 0x61))) return rc;
    nvp_sleep(d, 35);
    return nvp_wr(d, 9, (uint8_t)(0x40 + ch), sd ? 0x60 : 0x00);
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
    /* 7.3 "When Auto Detection, Video Format Classifier" (p88), and the
     * vendor's nvp6134_vfmt_convert() (video.c) for the rest: 0x03/0x04
     * AHD 3M NRT (18p), 0x4F QHD (4M) NRT 15p, 0xA0 5M 12.5p, TVI and
     * CVI. SD is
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
    case 0x03: case 0x04: return AFE_FMT_AHD_3M18;
    case 0x4F: return AFE_FMT_AHD_4M15;
    case 0xA0: return AFE_FMT_AHD_5M12;
    /* the driver's TVI ("EXT", A timing) and CVI ("EXC") codes */
    case 0x25: return AFE_FMT_TVI_720P30;
    case 0x26: return AFE_FMT_TVI_720P25;
    case 0x33: return AFE_FMT_TVI_1080P30;
    case 0x34: return AFE_FMT_TVI_1080P25;
    case 0x2B: return AFE_FMT_CVI_720P30;
    case 0x2C: return AFE_FMT_CVI_720P25;
    case 0x35: return AFE_FMT_CVI_1080P30;
    case 0x36: return AFE_FMT_CVI_1080P25;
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
    /* The classifier of channel n is in bank 5+n (p88; the vendor's
     * video_fmt_det() reads it there). */
    if ((rc = nvp_rd(d, (uint8_t)(5 + in), 0xF0, &code))) return rc;
    st->fmt = nvp_uni_classify(code);
    /* SD in the width the input is set to, 960H when it is not. */
    afe_fmt_t cur = d->fmt[in];
    if (st->fmt == AFE_FMT_CVBS_NTSC_960H && cur == AFE_FMT_CVBS_NTSC_D1) st->fmt = cur;
    if (st->fmt == AFE_FMT_CVBS_PAL_960H && cur == AFE_FMT_CVBS_PAL_D1) st->fmt = cur;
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

/* Each format is the vendor driver's channel set-up (afe_nvp6134_seq.c,
 * from nvp6134_set_chnmode(), OpenIPC/openhisilicon kernel/nvp6134c
 * video.c): nvp6134_set_common_value(), the format's nvp6134_setchn_*()
 * with eq_init_each_format(), then a decoder restart in bank 9 and the
 * channel's video AFE on. The vendor's NTSC/PAL argument picks 30 or 25
 * frames for AHD; 3M/4M/5M take PAL, the driver's default (its
 * nvp6134_mode module parameter). */
typedef struct {
    afe_fmt_t fmt;
    const nvp_chop_t *seq;
    const unsigned *len;
} fmt_row_t;

#define ROW(f, n) { f, nvp6134_seq_##n, &nvp6134_seq_##n##_len }
static const fmt_row_t rows[] = {
    ROW(AFE_FMT_CVBS_NTSC_D1, cvbs_ntsc_d1), ROW(AFE_FMT_CVBS_PAL_D1, cvbs_pal_d1),
    ROW(AFE_FMT_CVBS_NTSC_960H, cvbs_ntsc_960h), ROW(AFE_FMT_CVBS_PAL_960H, cvbs_pal_960h),
    ROW(AFE_FMT_AHD_720P25, ahd_720p25), ROW(AFE_FMT_AHD_720P30, ahd_720p30),
    ROW(AFE_FMT_AHD_720P50, ahd_720p50), ROW(AFE_FMT_AHD_720P60, ahd_720p60),
    ROW(AFE_FMT_AHD_1080P25, ahd_1080p25), ROW(AFE_FMT_AHD_1080P30, ahd_1080p30),
    ROW(AFE_FMT_AHD_3M18, ahd_3m18), ROW(AFE_FMT_AHD_4M15, ahd_4m15), ROW(AFE_FMT_AHD_5M12, ahd_5m12),
    /* its EXT (TVI, the 720P "A" timing) and EXC (CVI) modes */
    ROW(AFE_FMT_TVI_720P25, tvi_720p25), ROW(AFE_FMT_TVI_720P30, tvi_720p30),
    ROW(AFE_FMT_TVI_1080P25, tvi_1080p25), ROW(AFE_FMT_TVI_1080P30, tvi_1080p30),
    ROW(AFE_FMT_CVI_720P25, cvi_720p25), ROW(AFE_FMT_CVI_720P30, cvi_720p30),
    ROW(AFE_FMT_CVI_1080P25, cvi_1080p25), ROW(AFE_FMT_CVI_1080P30, cvi_1080p30),
};
#undef ROW

/* The tail of nvp6134_set_chnmode(): bank 9 0x40+ch to 0x61, 35 ms, then
 * 0x60 for SD ("for comet setting") or 0x00; then PD_VCHx = 0, the
 * channel's video AFE on (bank 0 0x00+ch; p51). */
static int chn_restart(afe_dev_t *d, int ch, int sd)
{
    int rc = nvp_uni_restart(d, ch, sd);
    return rc ? rc : nvp_wr(d, 0, (uint8_t)ch, 0x00);
}

static int set_chn(afe_dev_t *d, int ch, const nvp_chop_t *seq, unsigned len, int sd)
{
    int rc;
    if ((rc = NVP_RUN(d, ch, nvp6134_seq_common)) || (rc = nvp_run_chops(d, ch, seq, len))) return rc;
    return chn_restart(d, ch, sd);
}

static int set_inputs(afe_dev_t *d, const afe_fmt_t *fmts)
{
    for (int ch = 0; ch < 4; ++ch) {
        if (fmts[ch] == AFE_FMT_NONE) continue;
        const fmt_row_t *r = NULL;
        for (unsigned i = 0; i < sizeof rows / sizeof rows[0]; ++i)
            if (rows[i].fmt == fmts[ch]) r = &rows[i];
        if (!r) return AFE_EUNSUP;
        int rc = set_chn(d, ch, r->seq, *r->len, afe_fmt_info(r->fmt)->signal == AFE_SIG_CVBS);
        if (rc) return rc;
    }
    return 0;
}

/* nvp6134_module_init(): nvp6134_common_init() — EACH_REG_SET 0xF (p60),
 * both ports' clock and data on (bank 1 0xCA = 0x66, "NVP6134C/6134B ONLY
 * HAS 2 PORTS"), bank 3/4 0x6B/0xEB (the A-CP's) cleared — then every
 * channel in "1080P no video", the driver's idle mode, which it keeps
 * until a format is set. That leaves bank 5+ch 0x5C, 0x77-0x79 and 0xD4
 * set the way the board ran its 720P25 (vigil#29), which the 720P25
 * set-up itself does not write. */
static int init(afe_dev_t *d)
{
    static const nvp_chop_t acp_6b[] = { { NVP_BCH2 | NVP_R80, 0x03, 0x6B, 0x00 } };
    int rc;
    if ((rc = nvp_wr(d, 0, 0x80, 0x0F)) || (rc = nvp_wr(d, 1, 0xCA, 0x66))) return rc;
    for (int ch = 0; ch < 4; ++ch)
        if ((rc = nvp_run_chops(d, ch, acp_6b, 1))) return rc;
    for (int ch = 0; ch < 4; ++ch)
        if ((rc = set_chn(d, ch, nvp6134_seq_novideo, nvp6134_seq_novideo_len, 0))) return rc;
    return 0;
}

#define B AFE_FMT_BIT
/* The vendor's 720H (SD_MD 7/6) and 960H (SD_MD 1/0) modes give D1 and
 * 960H; its 3M/4M/5M NRT modes 3M18, 4M15 (2560x1440) and 5M12.5; its
 * EXT/EXC modes TVI and CVI 720P/1080P. */
#define FMTS (B(AFE_FMT_CVBS_NTSC_D1) | B(AFE_FMT_CVBS_PAL_D1) | B(AFE_FMT_CVBS_NTSC_960H) | \
              B(AFE_FMT_CVBS_PAL_960H) | B(AFE_FMT_AHD_720P25) | B(AFE_FMT_AHD_720P30) | \
              B(AFE_FMT_AHD_720P50) | B(AFE_FMT_AHD_720P60) | B(AFE_FMT_AHD_1080P25) | \
              B(AFE_FMT_AHD_1080P30) | B(AFE_FMT_AHD_3M18) | B(AFE_FMT_AHD_4M15) | B(AFE_FMT_AHD_5M12) | \
              B(AFE_FMT_TVI_720P25) | B(AFE_FMT_TVI_720P30) | B(AFE_FMT_TVI_1080P25) | \
              B(AFE_FMT_TVI_1080P30) | B(AFE_FMT_CVI_720P25) | B(AFE_FMT_CVI_720P30) | \
              B(AFE_FMT_CVI_1080P25) | B(AFE_FMT_CVI_1080P30))
static const afe_caps_t caps = {
    .chip = AFE_CHIP_NVP6134, .name = "NVP6134C",
    .inputs = 4, .ports = 2,
    .in_fmts = FMTS,
    /* Every format has the vendor's complete set-up; none is partial. */
    .partial_fmts = 0,
    .detect_fmts = FMTS,
    .mux_mask = 1 | 2 | 4,
    .half_width = 1,
    .clocks_khz = { 37125, 74250, 148500, 297000 },
    .audio_in = 4, .mic_in = 1, .audio_out = 1,
    .mixed_slots = 1,
};
#undef FMTS
#undef B

/* DEV_ID 0x90 with REV_ID 0x01 is the NVP6134C (p66). The vendor's driver
 * (common.h: NVP6134B_R0_ID) has the NVP6134B at the same ID, REV_ID 0,
 * and the NVP6134 at 0x91 (NVP6134_R0_ID); Xiongmai's Sofia names them
 * alike (SampleChipType_V1: 0x91 "6134", 0x90 REV 0 "6134B", REV 1
 * "6134C"). The vendor's video set-up is one for the three (video.c has no
 * test of the ID; audio.c alone writes the NVP6134C's audio cascade
 * otherwise, which vigil does not set), so the NVP6134 is driven as these
 * are; Sofia too gives the 6134 and the 6134B one set of operations
 * (fvideo_register). */
static const char *rev_name(uint8_t rev)
{
    return rev == 0x01 ? "NVP6134C" : rev == 0x00 ? "NVP6134B" : "NVP6134";
}

static const char *rev_name_6134(uint8_t rev)
{
    (void)rev;
    return "NVP6134";
}

const afe_driver_t afe_nvp6134 = {
    .chip = AFE_CHIP_NVP6134, .id_bank = 0, .dev_id = 0x90, .caps = &caps,
    .rev_name = rev_name,
    .init = init, .set_inputs = set_inputs,
    .set_port = nvp_uni_set_port, .port_rate = nvp_uni_port_rate, .ports_only = nvp_uni_ports_only,
    .detect = nvp_uni_detect, .video_loss = nvp_uni_video_loss,
    .coax_auto = nvp6134_coax_auto, .coax_cmds = nvp6134_coax_cmds,
    .coax_init = nvp6134_coax_init, .coax_send = nvp6134_coax_send,
};

const afe_driver_t afe_nvp6134_91 = {
    .chip = AFE_CHIP_NVP6134, .id_bank = 0, .dev_id = 0x91, .caps = &caps,
    .rev_name = rev_name_6134,
    .init = init, .set_inputs = set_inputs,
    .set_port = nvp_uni_set_port, .port_rate = nvp_uni_port_rate, .ports_only = nvp_uni_ports_only,
    .detect = nvp_uni_detect, .video_loss = nvp_uni_video_loss,
    .coax_auto = nvp6134_coax_auto, .coax_cmds = nvp6134_coax_cmds,
    .coax_init = nvp6134_coax_init, .coax_send = nvp6134_coax_send,
};
