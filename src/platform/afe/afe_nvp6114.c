/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe_nvp6114.c — Nextchip NVP6114, 4-channel CVBS/AHD1.0 (720P25/30)
 * decoder, 2 output ports.
 *
 * Registers from the NVP6114 datasheet (04.03.2014, rev 0.0; pN below is
 * its PDF page): ports, status, IDs. The modes are HiSilicon's driver's,
 * the Hi3520DV200 SDK's nvp6114_ex (MPP 1.0.5.0, mpp/extdrv/nvp6114,
 * video.c; afe_nvp6114_seq.c): its bank 0-5 tables ("140621 ver 0.1", two
 * months newer than the datasheet's 30P/25P columns, which they differ
 * from in about 120 registers), the PLL and soft resets, then
 * nvp6114_960H_setting(), which sets every channel pair to AHD 720P or to
 * 960H. The AHD mode is one register for the whole chip (AHD_MD, bank 3
 * 0x5C[6:4], p95), so all four inputs run one format.
 *
 * D1 (720H) has no recipe in any source (the driver's 108 MHz 720H code is
 * dead): the chip is put back to its register-map defaults and the SD
 * registers are set from their descriptions, with the VIDEO_FORMAT
 * values the driver uses (0xA0 NTSC, 0xDD PAL). That is marked partial.
 * Not run on hardware. */
#include "afe_nvp.h"

static int is_sd(afe_fmt_t f)
{
    return afe_fmt_info(f)->signal == AFE_SIG_CVBS;
}

static int set_inputs(afe_dev_t *d, const afe_fmt_t *fmts)
{
    int one = nvp_one_format(d, fmts);
    if (one < 0) return one;
    int rc;
    switch ((afe_fmt_t)one) {
    case AFE_FMT_NONE:
        return 0;
    case AFE_FMT_AHD_720P30:
        if ((rc = NVP_RUN(d, 0, nvp6114_seq_30p))) return rc;
        return NVP_RUN(d, 0, nvp6114_seq_ahd_ntsc);
    case AFE_FMT_AHD_720P25:
        if ((rc = NVP_RUN(d, 0, nvp6114_seq_25p))) return rc;
        return NVP_RUN(d, 0, nvp6114_seq_ahd_pal);
    case AFE_FMT_CVBS_NTSC_960H:
        if ((rc = NVP_RUN(d, 0, nvp6114_seq_30p))) return rc;
        return NVP_RUN(d, 0, nvp6114_seq_960h_ntsc);
    case AFE_FMT_CVBS_PAL_960H:
        if ((rc = NVP_RUN(d, 0, nvp6114_seq_25p))) return rc;
        return NVP_RUN(d, 0, nvp6114_seq_960h_pal);
    default:
        break;
    }
    if (!is_sd((afe_fmt_t)one)) return AFE_EUNSUP;
    /* D1, from the datasheet alone. */
    if ((rc = nvp_wr_table(d, nvp6114_def, nvp6114_def_len))) return rc;
    int pal = one == AFE_FMT_CVBS_PAL_D1;
    for (int ch = 0; ch < 4; ++ch)
        if ((rc = nvp_wr(d, 0, (uint8_t)(0x08 + ch), pal ? 0xDD : 0xA0))) return rc;
    /* AHD_DATA_EN_x = 0: SD data (p94); AHD_MD = 0: SD mode (p95);
     * HAR_MODE_x = 0: SD active region (p95). */
    if ((rc = nvp_wr(d, 1, 0xD3, 0x00)) || (rc = nvp_rmw(d, 3, 0x5C, 0x70, 0x00)) ||
        (rc = nvp_wr(d, 4, 0x5C, 0x00)))
        return rc;
    /* STD_MODE_SEL (bank 3 0x62[0], p95) 0: 720H; AUD_ENABLE (bank 1
     * 0x3E[7], p94) 0: H720. */
    if ((rc = nvp_rmw(d, 3, 0x62, 0x01, 0x00))) return rc;
    return nvp_rmw(d, 1, 0x3E, 0x80, 0x00);
}

/* 27 MHz 720H, 36 MHz 960H, 72 MHz AHD per channel (2.10.1-2.10.5, p17-p21). */
static int rate(afe_fmt_t f)
{
    switch (f) {
    case AFE_FMT_NONE: return 0;
    case AFE_FMT_CVBS_NTSC_D1: case AFE_FMT_CVBS_PAL_D1: return 27000;
    case AFE_FMT_CVBS_NTSC_960H: case AFE_FMT_CVBS_PAL_960H: return 36000;
    default: return 72000;
    }
}

static int port_rate(const afe_dev_t *d, const afe_port_cfg_t *cfg)
{
    int r = nvp_port_rate(d, cfg, rate);
    /* CH_OUT_SEL has no 4-channel AHD code (p79): 0 and 2 only. */
    if (r > 0 && cfg->mux == 4 && !is_sd(d->fmt[cfg->in[0]])) return AFE_EUNSUP;
    return r;
}

static int set_port(afe_dev_t *d, int port, const afe_port_cfg_t *cfg, int dry)
{
    int r = port_rate(d, cfg);
    if (r < 0) return r;
    if (r == 0) r = 144000;       /* nothing set: the tables' 0x60, 144 MHz */
    int clk = cfg->dual_edge ? r / 2 : r;
    /* VCLKx_SEL (p80): 0-3 the 27/36 MHz step with four phases, 4-5 the
     * 72 MHz one (54 in 720H), 6-7 144 MHz (108 in 720H), two phases. */
    int sel, phases;
    if (clk == 27000 || clk == 36000) sel = 0, phases = 4;
    else if (clk == 54000 || clk == 72000) sel = 4, phases = 2;
    else if (clk == 108000 || clk == 144000) sel = 6, phases = 2;
    else return AFE_EUNSUP;
    if (cfg->phase > phases) return AFE_EINVAL;
    int step = cfg->phase ? cfg->phase - 1 : 0;
    /* The driver's ports: 0x66 for two AHD inputs (144 MHz), 0x46 for two
     * 960H (72 MHz): the first phase, delay 6 (the datasheet's 0x60 has 0). */
    int dly = cfg->delay >= 0 ? cfg->delay : 6;
    if (dry) return 0;

    /* VPORTx_SEQy (p79): channel numbers 0-3, slot order. */
    uint8_t seq[4];
    for (int s = 0; s < 4; ++s) seq[s] = (uint8_t)cfg->in[s % cfg->mux];
    uint8_t base = (uint8_t)(0xC0 + 2 * port);
    int rc;
    if ((rc = nvp_wr(d, 1, base, (uint8_t)(seq[1] << 4 | seq[0]))) ||
        (rc = nvp_wr(d, 1, base + 1, (uint8_t)(seq[3] << 4 | seq[2]))))
        return rc;
    /* CH_OUT_SEL1 [3:0] for VDO1, CH_OUT_SEL2 [7:4] (p79): 0, 2, 8. */
    uint8_t outsel = cfg->mux == 1 ? 0 : cfg->mux == 2 ? 2 : 8;
    if ((rc = port == 0 ? nvp_rmw(d, 1, 0xC8, 0x0F, outsel)
                        : nvp_rmw(d, 1, 0xC8, 0xF0, (uint8_t)(outsel << 4))))
        return rc;
    if ((rc = nvp_wr(d, 1, (uint8_t)(0xCC + port), (uint8_t)((sel + step) << 4 | dly)))) return rc;
    return nvp_rmw(d, 1, 0xCA, (uint8_t)(1u << port), (uint8_t)(1u << port));   /* VDO_x_EN (p79) */
}

static int detect(afe_dev_t *d, int in, afe_status_t *st)
{
    uint8_t novid, sd, p30, p25, nt;
    int rc;
    /* Bank 1: NOVID (0xD8, p81); SD_DET/AGC (0xEC), 30P_DET/CMP (0xED),
     * 25P_DET/H_LOCK (0xEE), AUTO_NT (0xEF) (p85-p86). */
    if ((rc = nvp_rd(d, 1, 0xD8, &novid)) || (rc = nvp_rd(d, 1, 0xEC, &sd)) ||
        (rc = nvp_rd(d, 1, 0xED, &p30)) || (rc = nvp_rd(d, 1, 0xEE, &p25)) ||
        (rc = nvp_rd(d, 1, 0xEF, &nt)))
        return rc;
    st->novideo = (novid >> in) & 1;
    st->locked = (p25 >> in) & 1;
    if (st->novideo) return 0;
    if ((p30 >> (4 + in)) & 1) st->fmt = AFE_FMT_AHD_720P30;
    else if ((p25 >> (4 + in)) & 1) st->fmt = AFE_FMT_AHD_720P25;
    else if ((sd >> (4 + in)) & 1) {
        /* AUTO_NT_0x [1] standard found, [0] 1 NTSC / 0 PAL; it gives no
         * width, so the configured one (960H if none). */
        uint8_t a = (uint8_t)(nt >> (2 * in));
        if (a & 2) {
            int d1 = d->fmt[in] == AFE_FMT_CVBS_NTSC_D1 || d->fmt[in] == AFE_FMT_CVBS_PAL_D1;
            st->fmt = a & 1 ? (d1 ? AFE_FMT_CVBS_NTSC_D1 : AFE_FMT_CVBS_NTSC_960H)
                            : (d1 ? AFE_FMT_CVBS_PAL_D1 : AFE_FMT_CVBS_PAL_960H);
        }
    }
    return 0;
}

static int video_loss(afe_dev_t *d, uint32_t *mask)
{
    uint8_t v;
    int rc = nvp_rd(d, 1, 0xD8, &v);
    if (!rc) *mask = v & 0x0F;
    return rc;
}

static int init(afe_dev_t *d)
{
    /* PD_VCHx = 0: the four video AFEs on (bank 0 0x02[3:0], p59). */
    return nvp_rmw(d, 0, 0x02, 0x0F, 0x00);
}

#define B AFE_FMT_BIT
#define SD (B(AFE_FMT_CVBS_NTSC_D1) | B(AFE_FMT_CVBS_PAL_D1) | B(AFE_FMT_CVBS_NTSC_960H) | \
            B(AFE_FMT_CVBS_PAL_960H))
static const afe_caps_t caps = {
    .chip = AFE_CHIP_NVP6114, .name = "NVP6114",
    .inputs = 4, .ports = 2,
    .in_fmts = SD | B(AFE_FMT_AHD_720P25) | B(AFE_FMT_AHD_720P30),
    .partial_fmts = B(AFE_FMT_CVBS_NTSC_D1) | B(AFE_FMT_CVBS_PAL_D1),
    .detect_fmts = SD | B(AFE_FMT_AHD_720P25) | B(AFE_FMT_AHD_720P30),
    .mux_mask = 1 | 2 | 4,      /* 4 for SD only */
    .one_format = 1,
    .clocks_khz = { 27000, 36000, 54000, 72000, 108000, 144000 },
    .audio_in = 8, .mic_in = 1, .audio_out = 1,
};
#undef SD
#undef B

/* DEV_ID 0x83 in bank 1 (p87). */
const afe_driver_t afe_nvp6114 = {
    .chip = AFE_CHIP_NVP6114, .id_bank = 1, .dev_id = 0x83, .caps = &caps,
    .init = init, .set_inputs = set_inputs,
    .set_port = set_port, .port_rate = port_rate,
    .detect = detect, .video_loss = video_loss,
};
