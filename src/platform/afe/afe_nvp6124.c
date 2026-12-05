/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe_nvp6124.c — Nextchip NVP6124, NVP6124B and NVP6114A, 4-channel
 * CVBS and AHD 2.0 (720P25-60, 1080P25/30) decoders: 4 output ports on
 * the NVP6124, 2 on the NVP6124B and the NVP6114A.
 *
 * No datasheet of either was found; everything here is the vendors'
 * drivers' (register facts generated into afe_nvp6124_seq.c by
 * scripts/afe/nvp_vendor.py, the rest cited where it is written):
 *  - NVP6124 (DEV_ID 0x84): HiSilicon's Hi3521A SDK V1.0.5.0, mpp/extdrv/
 *    nvp6124 (Nextchip's driver 0.4.5; OpenIPC/openhisilicon
 *    kernel/nvp6124/hi3521a, 30bfcf7), "sdk" below;
 *  - NVP6124B (DEV_ID 0x86): Rockchip's port of Nextchip's driver,
 *    rk3288-dev/android_kernel_firefly_rk3288 9446799, drivers/media/
 *    platform/rk-cif/nvp6124/nvp6124b.c, "rk" below. The DEV_IDs are both
 *    drivers' (sdk common.h NVP6124_R0_ID, rk video.h NVP6124B_R0_ID;
 *    NexellCorp's nvp6124.h has the same three, with the NVP6114A's
 *    0x85);
 *  - NVP6114A (DEV_ID 0x85): the NVP6124's tables, its own ports. Both
 *    its drivers say so: the SDK's (nvp6124_drv.c, "NVP6124&NVP6114A Test
 *    Driver": one chip_id test, nvp6114a_set_portmode() in video.c for
 *    the ports, the NVP6124's code for the rest) and Xiongmai's, in the
 *    stock firmware of the AHB7004T-MH-V2 (Hi3520DV300; Sofia V4.03.R11,
 *    "xm" below), which reads DEV_ID 0x85 in bank 0 as chip type 9
 *    (0x32ab3c), gives it the NVP6124's driver table (fvideo_register,
 *    0x315a94) and calls its own nvp6114a_set_portmode (0x324774) where
 *    the NVP6124 takes nvp6124_set_portmode (the chips' init, 0x32a5cc).
 * The SDK's driver sets one standard (NTSC/PAL, its nvp6124_mode) for
 * the chip, its common tables differing between the two: one frame-rate
 * family a chip here too. Rockchip's has one common table for both.
 * Not run on hardware. */
#include <string.h>

#include "afe_nvp.h"

#define B6124  0
#define B6124B 1

/* drv_state: the SDK's common tables written for NTSC (1) or PAL (2);
 * bit 2: its PLL in the 297 MHz mode (nvp6124_set_clockmode). */
#define ST_FAMILY 0x03
#define ST_PLL297 0x04

typedef struct {
    afe_fmt_t fmt;
    const nvp_chop_t *seq[2];
    const unsigned *len[2];
    uint8_t nib;            /* bank 2 0x16+ch/2's nibble: 0 SD, 5 HD (both drivers) */
} row_t;

#define ROW(f, n, nb) { f, { nvp6124_seq_##n, nvp6124b_seq_##n }, \
                        { &nvp6124_seq_##n##_len, &nvp6124b_seq_##n##_len }, nb }
static const row_t rows[] = {
    ROW(AFE_FMT_CVBS_NTSC_D1, cvbs_ntsc_d1, 0), ROW(AFE_FMT_CVBS_PAL_D1, cvbs_pal_d1, 0),
    ROW(AFE_FMT_CVBS_NTSC_960H, cvbs_ntsc_960h, 0), ROW(AFE_FMT_CVBS_PAL_960H, cvbs_pal_960h, 0),
    ROW(AFE_FMT_AHD_720P25, ahd_720p25, 5), ROW(AFE_FMT_AHD_720P30, ahd_720p30, 5),
    ROW(AFE_FMT_AHD_720P50, ahd_720p50, 5), ROW(AFE_FMT_AHD_720P60, ahd_720p60, 5),
    ROW(AFE_FMT_AHD_1080P25, ahd_1080p25, 5), ROW(AFE_FMT_AHD_1080P30, ahd_1080p30, 5),
};
#undef ROW

/* The tables' variant: the NVP6114A runs the NVP6124's (above). */
static int variant(const afe_dev_t *d) { return d->drv->chip == AFE_CHIP_NVP6124B ? B6124B : B6124; }
static int is_6114a(const afe_dev_t *d) { return d->drv->chip == AFE_CHIP_NVP6114A; }

static const row_t *row_of(afe_fmt_t f)
{
    for (unsigned i = 0; i < sizeof rows / sizeof rows[0]; ++i)
        if (rows[i].fmt == f) return &rows[i];
    return NULL;
}

/* NTSC family 1, PAL 2: the drivers' vformat (CVBS standard; AHD 30/60
 * or 25/50 frames). */
static int family(afe_fmt_t f)
{
    const afe_fmt_info_t *i = afe_fmt_info(f);
    if (f == AFE_FMT_NONE) return 0;
    return i->fps_num % 25 == 0 && i->fps_den == 1 ? 2 : 1;
}

static int set_chn(afe_dev_t *d, int ch, const row_t *r)
{
    int v = variant(d), rc;
    if ((rc = nvp_run_chops(d, ch, r->seq[v], *r->len[v]))) return rc;
    /* Both drivers: tmp = rd(2, 0x16 + ch/2); wr(..., (tmp & (ch even ?
     * 0xF0 : 0x0F)) | (nib << 4 * (ch & 1))): 0 for the SD modes, 5 for
     * 720P and 1080P (sdk video.c and rk nvp6124b.c,
     * nvp6124_each_mode_setting). */
    uint8_t sh = (uint8_t)(4 * (ch & 1));
    return nvp_rmw(d, 2, (uint8_t)(0x16 + ch / 2), (uint8_t)(0x0F << sh), (uint8_t)(r->nib << sh));
}

static int common(afe_dev_t *d, int fam)
{
    int rc;
    if (variant(d) == B6124B) {
        /* rk nvp6124b_common_init(): one table set for both standards. */
        rc = NVP_RUN(d, 0, nvp6124b_seq_common);
    } else {
        /* sdk nvp6124_{ntsc,pal}_common_init(): banks 0-4 and 9-B for the
         * standard, then nvp6124_system_init() (PLL 0x82 0x14: 148.5 MHz). */
        rc = fam == 1 ? NVP_RUN(d, 0, nvp6124_seq_common_ntsc) : NVP_RUN(d, 0, nvp6124_seq_common_pal);
    }
    if (rc) return rc;
    d->drv_state = (uint8_t)fam;    /* PLL as the tables leave it (rk: 0x82 0x12, sdk 0x14) */
    return 0;
}

static int set_inputs(afe_dev_t *d, const afe_fmt_t *fmts)
{
    int fam = 0, rc;
    for (int ch = 0; ch < 4; ++ch) {
        if (fmts[ch] == AFE_FMT_NONE) continue;
        if (!row_of(fmts[ch])) return AFE_EUNSUP;
        int f = family(fmts[ch]);
        if (variant(d) == B6124 && fam && f != fam) return AFE_ECOMBO;
        fam = f;
    }
    if (!fam) return 0;
    if (variant(d) == B6124 && (d->drv_state & ST_FAMILY) != fam) {
        /* The standard's common tables, as the SDK's ioctls write them
         * when nvp6124_mode changes; they rewrite every channel. */
        if ((rc = common(d, fam))) return rc;
    }
    if (variant(d) == B6124) {
        /* sdk nvp6124_each_mode_setting(), before the channels:
         * EACH_REG_SET 0:0x80 = 0x0F and 1:0x93 = 0x80. */
        if ((rc = nvp_wr(d, 0, 0x80, 0x0F)) || (rc = nvp_wr(d, 1, 0x93, 0x80))) return rc;
    }
    for (int ch = 0; ch < 4; ++ch) {
        if (fmts[ch] == AFE_FMT_NONE) continue;
        if ((rc = set_chn(d, ch, row_of(fmts[ch])))) return rc;
    }
    return 0;
}

static int init(afe_dev_t *d)
{
    /* The modules' load: the common tables (the SDK's for PAL, its
     * nvp6124_mode default; Rockchip's one set). Channels are set by
     * set_inputs. */
    return common(d, 2);
}

/* ---- ports ------------------------------------------------------------- */

/* One input's byte rate on a port: the drivers' port modes run SD at
 * 37.125 MHz (1MUX_SD), 720P25/30 at 74.25 (1MUX_HD), 720P50/60 and
 * 1080P at 148.5 (1MUX_HD5060, 1MUX_FHD); two 1080P (2MUX_FHD) and four
 * 720P (4MUX_HD) at 297 with the PLL in its 297 MHz mode. */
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
    /* X-format (half width) exists as 2MUX_HD_X, 2MUX_FHD_X and
     * 4MUX_HD_X only (sdk nvp6124_set_portmode). */
    if (cfg->half && (cfg->mux == 1 || (cfg->mux == 4 && rate(d->fmt[cfg->in[0]]) > 74250))) return AFE_EUNSUP;
    return nvp_port_rate(d, cfg, rate);
}

/* sdk nvp6124_set_clockmode(): 1:0x80 0x40, 0x82 0x12 (297 MHz) or 0x14,
 * 0x83 0x2C, 0x80 0x61, 0x80 0x60. Its set_portmode switches the PLL
 * to 297 MHz for 2MUX_FHD and 4MUX_HD and back for every other mode. */
static int clockmode(afe_dev_t *d, int is297)
{
    int rc;
    if ((rc = nvp_wr(d, 1, 0x80, 0x40)) || (rc = nvp_wr(d, 1, 0x82, is297 ? 0x12 : 0x14)) ||
        (rc = nvp_wr(d, 1, 0x83, 0x2C)) || (rc = nvp_wr(d, 1, 0x80, 0x61)) || (rc = nvp_wr(d, 1, 0x80, 0x60)))
        return rc;
    d->drv_state = (uint8_t)((d->drv_state & ~ST_PLL297) | (is297 ? ST_PLL297 : 0));
    return 0;
}

/* The NVP6124 (sdk nvp6124_set_portmode), port p (its portsel 0-3):
 *   0:0x56 = 0x32 for 4-mux, 0x10 otherwise (the channel IDs);
 *   1:0xC0+2p, 0xC1+2p: the channels in slot order (0x10/0x10 for two,
 *     0x10/0x32 for four, (ch << 4 | ch) for one);
 *   1:0xC8+p/2, nibble p&1: 0 one channel, 2 two (1 two X), 8 four (3
 *     four X);
 *   1:0xCA |= bits p and p+4 (port and clock on);
 *   1:0xCC+p, the clock: 0x36 1MUX_SD, 0x46 1MUX_HD, 2MUX_SD, 2MUX_HD_X
 *     and 2MUX_FHD (297 MHz PLL, both edges), 0x66 the rest. 2MUX_FHD also
 *     sets its channels' 1:0x88+ch 0x88 and 0x8C+ch 0x42. */
static int set_port_6124(afe_dev_t *d, int port, const afe_port_cfg_t *cfg, int dry)
{
    int r = port_rate(d, cfg);
    if (r < 0) return r;
    if (r == 0) r = 148500;
    int fhd2 = r == 297000 && cfg->mux == 2 && !cfg->half;   /* 2MUX_FHD */
    if (r == 297000 && cfg->dual_edge != fhd2) return AFE_EUNSUP;   /* 2MUX_FHD both edges, 4MUX_HD one */
    if (r > 297000 || (cfg->dual_edge && r != 297000)) return AFE_EUNSUP;
    /* The clock byte: selector [7:4], delay [3:0]. The drivers use 3
     * (37.125 MHz), 4 (74.25; 148.5 under the 297 MHz PLL) and 6 (148.5;
     * 297), delay 6; a phase asks for the selector's neighbour. */
    int sel = fhd2 ? 4 : r == 37125 ? 3 : r == 74250 ? 4 : 6;
    if (cfg->phase > 2) return AFE_EINVAL;
    if (dry) return 0;
    if (cfg->phase) sel = (sel & ~1) + cfg->phase - 1;
    int dly = cfg->delay >= 0 ? cfg->delay : 6;
    int rc, want297 = r == 297000;
    if (want297 != !!(d->drv_state & ST_PLL297) && (rc = clockmode(d, want297))) return rc;
    if ((rc = nvp_wr(d, 0, 0x56, cfg->mux == 4 ? 0x32 : 0x10))) return rc;
    if (fhd2)
        for (int s = 0; s < 2; ++s)
            if ((rc = nvp_wr(d, 1, (uint8_t)(0x88 + cfg->in[s]), 0x88)) ||
                (rc = nvp_wr(d, 1, (uint8_t)(0x8C + cfg->in[s]), 0x42)))
                return rc;
    uint8_t seq[4];
    for (int s = 0; s < 4; ++s) seq[s] = (uint8_t)cfg->in[s % cfg->mux];
    uint8_t base = (uint8_t)(0xC0 + 2 * port);
    if ((rc = nvp_wr(d, 1, base, (uint8_t)(seq[1] << 4 | seq[0]))) ||
        (rc = nvp_wr(d, 1, base + 1, (uint8_t)(seq[3] << 4 | seq[2]))))
        return rc;
    uint8_t outsel = cfg->mux == 1 ? 0 : cfg->mux == 2 ? (cfg->half ? 1 : 2) : (cfg->half ? 3 : 8);
    uint8_t sh = (uint8_t)(port & 1 ? 4 : 0);
    if ((rc = nvp_rmw(d, 1, (uint8_t)(0xC8 + port / 2), (uint8_t)(0x0F << sh), (uint8_t)(outsel << sh)))) return rc;
    uint8_t en = (uint8_t)((0x10 << port) | (0x01 << port));
    if ((rc = nvp_rmw(d, 1, 0xCA, en, en))) return rc;
    return nvp_wr(d, 1, (uint8_t)(0xCC + port), (uint8_t)(sel << 4 | dly));
}

/* The NVP6124B (rk nvp6124b_set_portmode), port p (its portsel 0-1; 0 is
 * the chip's VDO1, "VPORT_2" in Nextchip's naming):
 *   0:0x56 = 0x32 for 4-mux, 0x10 otherwise;
 *   1:0x90+p and 0x92+p, and 1:0xA0+ch for the port's channels: 3 for
 *     1MUX_SD, 2MUX_HD and 4MUX_SD; 1 for 1MUX_HD (0xA0+ch 0), 1MUX_FHD,
 *     2MUX_FHD_X and 2MUX_FHD; 2 for 2MUX_SD (0xA0+ch 0); 0 for the
 *     720N and four-720P modes;
 *   1:0xC0+2p, 0xC1+2p: the slots, +8 for a 720N picture (0x98/0xBA);
 *   1:0xC8 nibble p: 0, 2 (1 for 2MUX_FHD_X), 8;
 *   1:0xCF-2p, the clock: 0x86 SD, 0x16 74.25 MHz (0x1A on port 0 for
 *     2MUX_SD), 0x43 every 148.5 MHz mode and the 297 MHz ones on both
 *     edges. 1:0xCA = 0xAE, its common init's (ports and clocks on).
 * Its 1MUX_SD also writes 1:0xC8+p = 0, clearing the other port's
 * nibble with port 0's: not copied. */
static int set_port_6124b(afe_dev_t *d, int port, const afe_port_cfg_t *cfg, int dry)
{
    int r = port_rate(d, cfg);
    if (r < 0) return r;
    if (r == 0) r = 148500;
    const afe_fmt_info_t *fi = afe_fmt_info(d->fmt[cfg->in[0]]);
    int sd = fi->signal == AFE_SIG_CVBS, hd720 = rate(d->fmt[cfg->in[0]]) == 74250;
    if (r == 297000 && !cfg->dual_edge) return AFE_EUNSUP;
    if (r > 297000 || (cfg->dual_edge && r != 297000)) return AFE_EUNSUP;
    if (cfg->half && cfg->mux == 4 && !hd720) return AFE_EUNSUP;
    if (cfg->phase) return AFE_EUNSUP;      /* no source for the selector's other steps */
    if (dry) return 0;
    uint8_t mode, clk, a0;
    if (r == 37125) mode = 3, clk = 0x86, a0 = 0;                         /* 1MUX_SD */
    else if (r == 74250 && cfg->mux == 1) mode = 1, clk = 0x16, a0 = 0;   /* 1MUX_HD */
    else if (r == 74250 && sd) mode = 2, clk = port ? 0x16 : 0x1A, a0 = 0; /* 2MUX_SD */
    else if (r == 74250) mode = 0, clk = 0x16, a0 = 0;                    /* 2MUX_HD_X */
    else if (cfg->half && cfg->mux == 4) mode = 0, clk = 0x43, a0 = 0;    /* 4MUX_HD_X */
    else if (r == 297000 && cfg->mux == 4) mode = 0, clk = 0x43, a0 = 0;  /* 4MUX_HD */
    else if (sd || (hd720 && cfg->mux == 2)) mode = 3, clk = 0x43, a0 = 3; /* 4MUX_SD, 2MUX_HD */
    else mode = 1, clk = 0x43, a0 = 1;          /* 1MUX_FHD/HD5060, 2MUX_FHD_X, 2MUX_FHD */
    if (cfg->delay >= 0) clk = (uint8_t)((clk & 0xF0) | cfg->delay);
    int rc;
    if ((rc = nvp_wr(d, 0, 0x56, cfg->mux == 4 ? 0x32 : 0x10)) ||
        (rc = nvp_wr(d, 1, (uint8_t)(0x90 + port), mode)) || (rc = nvp_wr(d, 1, (uint8_t)(0x92 + port), mode)))
        return rc;
    for (int s = 0; s < cfg->mux; ++s)
        if ((rc = nvp_wr(d, 1, (uint8_t)(0xA0 + cfg->in[s]), a0))) return rc;
    uint8_t x = (uint8_t)(cfg->half && hd720 ? 8 : 0), seq[4];
    for (int s = 0; s < 4; ++s) seq[s] = (uint8_t)(cfg->in[s % cfg->mux] + x);
    uint8_t base = (uint8_t)(0xC0 + 2 * port);
    if ((rc = nvp_wr(d, 1, base, (uint8_t)(seq[1] << 4 | seq[0]))) ||
        (rc = nvp_wr(d, 1, base + 1, (uint8_t)(seq[3] << 4 | seq[2]))))
        return rc;
    uint8_t outsel = cfg->mux == 1 ? 0 : cfg->mux == 4 ? 8 : (cfg->half && !hd720) ? 1 : 2;
    uint8_t sh = (uint8_t)(port & 1 ? 4 : 0);
    if ((rc = nvp_rmw(d, 1, 0xC8, (uint8_t)(0x0F << sh), (uint8_t)(outsel << sh)))) return rc;
    if ((rc = nvp_wr(d, 1, 0xCA, 0xAE))) return rc;
    return nvp_wr(d, 1, (uint8_t)(0xCF - 2 * port), clk);
}

/* The NVP6114A, port p (portsel 0-1), as xm nvp6114a_set_portmode
 * (0x324774) writes it, which is the SDK's (video.c) but for two things
 * noted below:
 *   0:0x56 = 0x10 (the 2-mux and 1-mux modes; 4-mux is not used here);
 *   1:0xC2+2p, 0xC3+2p: the port's channels, (ch << 4 | ch) for one,
 *     the pair (0x10 or 0x32) for two; 1:0xC6/0xC7 = 1:0xC4/0xC5 read
 *     back (both drivers);
 *   1:0xC8+p: 0x00 one channel, 0x22 two, 0x11 two half-width (HD_X,
 *     FHD_X);
 *   1:0xCD+2p, the clock: 0x36 37.125 MHz (1MUX_SD), 0x46 74.25 (1MUX_HD,
 *     2MUX_SD and, in xm, 2MUX_HD_X: two 720P halves), 0x66 148.5 (the
 *     720P50/60 and 1080P ones, 2MUX_HD, 2MUX_FHD_X).
 * The two differences: the SDK clocks 2MUX_HD_X at 0x66 where xm (case
 * 5) has 0x46, the rate the port carries; and which pair a port carries
 * is the caller's (SDK: chid 0 the 0x10 pair; xm swaps it for 2MUX_SD,
 * 2MUX_HD and 2MUX_FHD_X), so here the plan's. 1:0xCA, ports and
 * clocks, is xm's per-channel set-up's 0xFF (sub_3265BC, 0x32a158; the
 * SDK's common init's). xm runs only the 2-mux modes on that board (its
 * init, 0x32ab64: SD 2MUX_SD, 720P 2MUX_HD, 720P-X 2MUX_HD_X, 1080N
 * 2MUX_FHD_X); its 4-mux and 297 MHz cases disagree with the SDK's
 * registers and are not offered. */
static int set_port_6114a(afe_dev_t *d, int port, const afe_port_cfg_t *cfg, int dry)
{
    int r = port_rate(d, cfg);
    if (r < 0) return r;
    if (r == 0) r = 148500;
    if (cfg->mux > 2 || r > 148500 || cfg->dual_edge || cfg->phase) return AFE_EUNSUP;
    if (cfg->mux == 1 && cfg->half) return AFE_EUNSUP;
    if (dry) return 0;
    uint8_t clk = (uint8_t)(r == 37125 ? 0x36 : r == 74250 ? 0x46 : 0x66);
    if (cfg->delay >= 0) clk = (uint8_t)((clk & 0xF0) | cfg->delay);
    uint8_t slots = (uint8_t)(cfg->mux == 1 ? (cfg->in[0] << 4 | cfg->in[0]) : (cfg->in[1] << 4 | cfg->in[0]));
    uint8_t outsel = (uint8_t)(cfg->mux == 1 ? 0x00 : cfg->half ? 0x11 : 0x22);
    uint8_t c4, c5;
    int rc;
    /* both drivers: a mode other than 2MUX_FHD takes the PLL back from
     * 297 MHz (nvp6124_set_clockmode(chip, 0); xm sub_323C48) */
    if ((d->drv_state & ST_PLL297) && (rc = clockmode(d, 0))) return rc;
    if ((rc = nvp_wr(d, 0, 0x56, 0x10)) || (rc = nvp_wr(d, 1, (uint8_t)(0xC2 + 2 * port), slots)) ||
        (rc = nvp_wr(d, 1, (uint8_t)(0xC3 + 2 * port), slots)) || (rc = nvp_rd(d, 1, 0xC4, &c4)) ||
        (rc = nvp_wr(d, 1, 0xC6, c4)) || (rc = nvp_rd(d, 1, 0xC5, &c5)) || (rc = nvp_wr(d, 1, 0xC7, c5)) ||
        (rc = nvp_wr(d, 1, (uint8_t)(0xC8 + port), outsel)) || (rc = nvp_wr(d, 1, (uint8_t)(0xCD + 2 * port), clk)))
        return rc;
    return nvp_wr(d, 1, 0xCA, 0xFF);
}

static int set_port(afe_dev_t *d, int port, const afe_port_cfg_t *cfg, int dry)
{
    if (is_6114a(d)) return set_port_6114a(d, port, cfg, dry);
    return variant(d) == B6124B ? set_port_6124b(d, port, cfg, dry) : set_port_6124(d, port, cfg, dry);
}

/* ---- status ------------------------------------------------------------ */

/* sdk nvp6124_getvideoloss(): bank 0 0xB8 [3:0], 1 = no video. */
static int video_loss(afe_dev_t *d, uint32_t *mask)
{
    uint8_t v;
    int rc = nvp_rd(d, 0, 0xB8, &v);
    if (!rc) *mask = v & 0x0F;
    return rc;
}

/* sdk video_fmt_det() reads bank 0 0xD0+ch; its ioctl's (disabled) mode
 * choice gives the codes: 0x01 NTSC SD, 0x02 PAL SD, 0x04/0x08 720P30/25,
 * 0x10/0x20 720P60/50, 0x40/0x80 1080P30/25. The driver's own detection
 * also rewrites 0x21/0x23+4ch and 5+ch 0x47 as it goes; vigil does not.
 * No lock register is in either driver: locked is "a format seen". */
static int detect(afe_dev_t *d, int in, afe_status_t *st)
{
    uint8_t loss, code;
    int rc;
    if ((rc = nvp_rd(d, 0, 0xB8, &loss)) || (rc = nvp_rd(d, 0, (uint8_t)(0xD0 + in), &code))) return rc;
    st->novideo = (loss >> in) & 1;
    if (st->novideo) return 0;
    int d1 = d->fmt[in] == AFE_FMT_CVBS_NTSC_D1 || d->fmt[in] == AFE_FMT_CVBS_PAL_D1;
    switch (code) {
    case 0x01: st->fmt = d1 ? AFE_FMT_CVBS_NTSC_D1 : AFE_FMT_CVBS_NTSC_960H; break;
    case 0x02: st->fmt = d1 ? AFE_FMT_CVBS_PAL_D1 : AFE_FMT_CVBS_PAL_960H; break;
    case 0x04: st->fmt = AFE_FMT_AHD_720P30; break;
    case 0x08: st->fmt = AFE_FMT_AHD_720P25; break;
    case 0x10: st->fmt = AFE_FMT_AHD_720P60; break;
    case 0x20: st->fmt = AFE_FMT_AHD_720P50; break;
    case 0x40: st->fmt = AFE_FMT_AHD_1080P30; break;
    case 0x80: st->fmt = AFE_FMT_AHD_1080P25; break;
    default: break;
    }
    st->locked = st->fmt != AFE_FMT_NONE;
    /* The NVP6124B's codes are the SDK's: Rockchip's driver reads no
     * format, Nexell's (NexellCorp linux_kernel-4.4.x drivers/media/i2c/
     * nvp, video.c video_fmt_det) the same 0xD0+ch for all three. */
    return 0;
}

#define B AFE_FMT_BIT
#define FMTS (B(AFE_FMT_CVBS_NTSC_D1) | B(AFE_FMT_CVBS_PAL_D1) | B(AFE_FMT_CVBS_NTSC_960H) | \
              B(AFE_FMT_CVBS_PAL_960H) | B(AFE_FMT_AHD_720P25) | B(AFE_FMT_AHD_720P30) | \
              B(AFE_FMT_AHD_720P50) | B(AFE_FMT_AHD_720P60) | B(AFE_FMT_AHD_1080P25) | B(AFE_FMT_AHD_1080P30))
#define DET (B(AFE_FMT_CVBS_NTSC_960H) | B(AFE_FMT_CVBS_PAL_960H) | B(AFE_FMT_AHD_720P25) | \
             B(AFE_FMT_AHD_720P30) | B(AFE_FMT_AHD_720P50) | B(AFE_FMT_AHD_720P60) | \
             B(AFE_FMT_AHD_1080P25) | B(AFE_FMT_AHD_1080P30))
/* The audio parts are not set up here; no counts are claimed. */
static const afe_caps_t caps_6124 = {
    .chip = AFE_CHIP_NVP6124, .name = "NVP6124",
    .inputs = 4, .ports = 4,
    .in_fmts = FMTS, .partial_fmts = 0, .detect_fmts = DET,
    .mux_mask = 1 | 2 | 4, .half_width = 1,
    .clocks_khz = { 37125, 74250, 148500, 297000 },
};
static const afe_caps_t caps_6124b = {
    .chip = AFE_CHIP_NVP6124B, .name = "NVP6124B",
    .inputs = 4, .ports = 2,
    .in_fmts = FMTS, .partial_fmts = 0, .detect_fmts = DET,
    .mux_mask = 1 | 2 | 4, .half_width = 1,
    .clocks_khz = { 37125, 74250, 148500, 297000 },
};
/* The NVP6114A: the NVP6124's formats, two ports, no 4-mux and no
 * 297 MHz mode (set_port_6114a). */
static const afe_caps_t caps_6114a = {
    .chip = AFE_CHIP_NVP6114A, .name = "NVP6114A",
    .inputs = 4, .ports = 2,
    .in_fmts = FMTS, .partial_fmts = 0, .detect_fmts = DET,
    .mux_mask = 1 | 2, .half_width = 1,
    .clocks_khz = { 37125, 74250, 148500 },
};
#undef DET
#undef FMTS
#undef B

const afe_driver_t afe_nvp6124 = {
    .chip = AFE_CHIP_NVP6124, .id_bank = 0, .dev_id = 0x84, .caps = &caps_6124,
    .init = init, .set_inputs = set_inputs,
    .set_port = set_port, .port_rate = port_rate,
    .detect = detect, .video_loss = video_loss,
};

const afe_driver_t afe_nvp6124b = {
    .chip = AFE_CHIP_NVP6124B, .id_bank = 0, .dev_id = 0x86, .caps = &caps_6124b,
    .init = init, .set_inputs = set_inputs,
    .set_port = set_port, .port_rate = port_rate,
    .detect = detect, .video_loss = video_loss,
};

/* DEV_ID 0x85 in bank 0 (xm 0x32ab30: page 0, 0xF4; its SampleChipType_V1
 * reads the same value in page 1). */
const afe_driver_t afe_nvp6114a = {
    .chip = AFE_CHIP_NVP6114A, .id_bank = 0, .dev_id = 0x85, .caps = &caps_6114a,
    .init = init, .set_inputs = set_inputs,
    .set_port = set_port, .port_rate = port_rate,
    .detect = detect, .video_loss = video_loss,
};
