/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe_nvp19xx.c — what the Nextchip 960H CVBS decoders share: NVP1914
 * (4 inputs, 4 ports), NVP1918 (8 inputs, 4 ports), NVP1918C (8 inputs,
 * 2 ports). Their datasheets have one register layout for format, output
 * and status (the variant files cite their own pages), and give the
 * chip's setting as whole-chip tables: one standard and one width for
 * every input.
 *
 * The set-up is the vendor drivers': Grain Media's GM8136 SDK
 * (github.com/wafgo/gm8136_sdk 34d0399, front_end/decoder/nextchip/
 * nvp19*_lib.c), whose mode functions the HiSilicon Hi3521 SDK's nvp1918
 * driver (nvp1918_ver0.6.0) and JUAN's DVR code (dulton/hidvr-git,
 * ad_nvp1108.c) match register for register outside the ports. They
 * differ from the datasheets' recommended tables where those are wrong or
 * old: the NVP1918's PLL is set to 144 MHz there (0x4A/0x4B 0x03/0x10,
 * then latched), where its datasheet tables leave 108 MHz, with which no
 * 36 MHz-per-channel port can run; its 960H mode sets bank 3 0x80-0x8F,
 * 0x62, 0x68/0x69 and bank 2 0x12 the tables leave out; the NVP1914 R2's
 * H_DELAY must be odd ("VALUE NEEDS TO BE ODD", 0x6D/0x7F for 720H); the
 * delays are tuned. */
#include "afe_nvp19xx.h"

int nvp19_set_inputs(afe_dev_t *d, const nvp19_variant_t *v, const afe_fmt_t *fmts)
{
    int one = nvp_one_format(d, fmts);
    if (one < 0) return one;
    if (one == AFE_FMT_NONE) return 0;
    int pal = one == AFE_FMT_CVBS_PAL_D1 || one == AFE_FMT_CVBS_PAL_960H;
    int d1 = one == AFE_FMT_CVBS_NTSC_D1 || one == AFE_FMT_CVBS_PAL_D1;
    const nvp19_seq_t *std = pal ? &v->pal : &v->ntsc;
    const nvp19_seq_t *w = d1 ? (pal ? &v->pal_720h : &v->ntsc_720h)
                              : (pal ? &v->pal_960h : &v->ntsc_960h);
    int rc = nvp_run_chops(d, 0, std->t, *std->n);
    return rc ? rc : nvp_run_chops(d, 0, w->t, *w->n);
}

/* 36 MHz per channel in both widths (2.10.1 "36MHz 720H/960H 1-CH D1"). */
static int rate(afe_fmt_t f)
{
    return f == AFE_FMT_NONE ? 0 : 36000;
}

int nvp19_port_rate(const afe_dev_t *d, const afe_port_cfg_t *cfg)
{
    return nvp_port_rate(d, cfg, rate);
}

int nvp19_set_port(afe_dev_t *d, int port, const afe_port_cfg_t *cfg, int dry)
{
    int r = nvp19_port_rate(d, cfg);
    if (r < 0) return r;
    if (r == 0) r = 36000 * cfg->mux;
    int clk = cfg->dual_edge ? r / 2 : r;
    /* VCLKx_SEL: 0-3 36 MHz (four phases), 4-5 72 MHz, 6-7 144 MHz. */
    int sel, phases;
    switch (clk) {
    case 36000: sel = 0; phases = 4; break;
    case 72000: sel = 4; phases = 2; break;
    case 144000: sel = 6; phases = 2; break;
    default: return AFE_EUNSUP;
    }
    /* Every driver clocks its 4-channel ports 0x70: the 144 MHz step's
     * second phase, no delay. No source shows a 1- or 2-channel port. */
    int step = cfg->phase ? cfg->phase - 1 : sel == 6;
    if (step >= phases) return AFE_EINVAL;
    int dly = cfg->delay >= 0 ? cfg->delay : 0;
    if (dry) return 0;

    /* VPORTx_SEQy: the channel number in slot order (0-7 on the 8-input
     * chips); a port with fewer slots repeats them. */
    uint8_t seq[4];
    for (int s = 0; s < 4; ++s) seq[s] = (uint8_t)cfg->in[s % cfg->mux];
    uint8_t base = (uint8_t)(0xC0 + 2 * port);
    int rc;
    if ((rc = nvp_wr(d, 1, base, (uint8_t)(seq[1] << 4 | seq[0]))) ||
        (rc = nvp_wr(d, 1, base + 1, (uint8_t)(seq[3] << 4 | seq[2]))))
        return rc;
    /* CH_OUT_SELx: ports 1/2 in 0xC8 [3:0]/[7:4], 3/4 in 0xC9. 0: one D1
     * channel at 36 MHz, 2: two at 72 MHz, 8: four at 144 MHz. (The CIF
     * and Y/C-only codes are not offered.) */
    uint8_t outsel = cfg->mux == 1 ? 0 : cfg->mux == 2 ? 2 : 8;
    uint8_t reg = (uint8_t)(0xC8 + port / 2);
    if ((rc = port % 2 ? nvp_rmw(d, 1, reg, 0xF0, (uint8_t)(outsel << 4))
                       : nvp_rmw(d, 1, reg, 0x0F, outsel)))
        return rc;
    if ((rc = nvp_wr(d, 1, (uint8_t)(0xCC + port), (uint8_t)((sel + step) << 4 | dly)))) return rc;
    return nvp_rmw(d, 1, 0xCA, (uint8_t)(1u << port), (uint8_t)(1u << port));   /* VDO_x_EN */
}

int nvp19_detect(afe_dev_t *d, int in, afe_status_t *st)
{
    uint8_t novid, lock, nt;
    int rc;
    /* Bank 1: NOVID_0x 0xD8, H_LOCK_0x 0xEE, Auto_NT_01-04 0xEF and
     * 05-08 0xF0 (two bits each: [1] standard found, [0] 1 NTSC). */
    if ((rc = nvp_rd(d, 1, 0xD8, &novid)) || (rc = nvp_rd(d, 1, 0xEE, &lock)) ||
        (rc = nvp_rd(d, 1, (uint8_t)(in < 4 ? 0xEF : 0xF0), &nt)))
        return rc;
    st->novideo = (novid >> in) & 1;
    st->locked = (lock >> in) & 1;
    if (st->novideo) return 0;
    uint8_t a = (uint8_t)(nt >> (2 * (in % 4)));
    if (!(a & 2)) return 0;
    /* The standard only: the width is the one the chip runs. */
    int d1 = d->fmt[in] == AFE_FMT_CVBS_NTSC_D1 || d->fmt[in] == AFE_FMT_CVBS_PAL_D1;
    st->fmt = a & 1 ? (d1 ? AFE_FMT_CVBS_NTSC_D1 : AFE_FMT_CVBS_NTSC_960H)
                    : (d1 ? AFE_FMT_CVBS_PAL_D1 : AFE_FMT_CVBS_PAL_960H);
    return 0;
}

int nvp19_video_loss(afe_dev_t *d, uint32_t *mask)
{
    uint8_t v;
    int rc = nvp_rd(d, 1, 0xD8, &v);
    if (!rc) *mask = v & ((1u << d->caps->inputs) - 1);
    return rc;
}

int nvp19_init(afe_dev_t *d)
{
    (void)d;    /* the recommended tables written by set_inputs are the setup */
    return 0;
}
