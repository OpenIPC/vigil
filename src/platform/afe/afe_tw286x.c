/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe_tw286x.c — Techwell (Intersil, now Renesas) CVBS decoders of the
 * pre-HD DVRs: TW2864, TW2865, TW2866 and TW2868 (4 and 8 inputs, D1),
 * TW2960 (4 inputs, 960H) and TW2964, TW2968 (4 and 8 inputs, D1 or 960H).
 *
 * Sources. Every chip's datasheet is public (Renesas: TW2864 FN7745,
 * TW2865 FN7746, TW2866 FN7747, TW2868 FN7796, TW2960 FN7942, TW2964
 * FN8288, TW2968): identification, status, the picture registers and the
 * output ports (cited below as "<chip> p<page>"). The format set-ups are
 * the SoC vendors' drivers', generated into afe_tw286x_seq.c by
 * scripts/afe/tw_vendor.py:
 * - TW2864: HiSilicon's Hi3515 SDK extdrv/tw2864 (bluhbluh/Hi3515-SDK
 *   60532d3);
 * - TW2865, TW2868, TW2960: HiSilicon's Hi3520DV200 MPP extdrv (OpenIPC/
 *   openhisilicon kernel/tw2865, tw2868, tw2960, f8b6d46);
 * - TW2866: no SoC SDK driver was found; it takes the TW2865's set-up
 *   (TW2866's register map is TW2865's with 0x4C-0x5F added, both pp. 55-62), so its
 *   formats are partial. JUAN's DVR application (dulton/hidvr-git 964b614
 *   app/bsp/ad_tw2866.c) and Allwinner's driver (radxa/allwinner-bsp
 *   2045a3c drivers/vin/modules/sensor/tw2866.c) write the same standard
 *   and cropping values;
 * - TW2964, TW2968: Grain Media's GM8136 SDK (wafgo/gm8136_sdk 34d0399)
 *   front_end/decoder/intersil, the 4-channel modes.
 * Linux's solo6x10 driver (drivers/media/pci/solo6x10/solo6x10-tw28.c)
 * cross-checks the TW2864/TW2865 IDs and picture registers.
 *
 * Model. Every source sets the chip up whole for one standard and width
 * (a module parameter): one format for all inputs (caps.one_format). The
 * vendors' output modes (HiSilicon's 1D1/2D1/4D1, GM's 1/2/4CH) differ
 * only in the port registers, which are written here from the datasheets
 * per port. Audio (every chip has it) is out of scope. Not run on
 * hardware, and no emulator models these chips. */
#include <stddef.h>

#include "afe_nvp.h"

#define PAGE_REG 0x40

typedef struct {
    afe_chip_t chip;
    const afe_caps_t *caps;
    uint8_t ids[5];             /* DEV_ID (0xFF [7:3]) values, 0-terminated */
    /* Port registers: 0, CHMD/MAINCH/SELCH at 0xCA/0xCD/0xCC; or the VDMD
     * register (its slot selects follow it) and its page. */
    uint8_t vdmd, vdmd_page;
    uint8_t clk_per_port;       /* CLKPOn/CLKNOn per port: 0xFA, 0x6A-0x6C */
    /* The set-ups: [PAL][960H], NULL where the chip has none. */
    const afe_seq_t *seq[2][2];
    const unsigned *len[2][2];
} tw_var_t;

#define SEQ(n) extern const afe_seq_t n[]; extern const unsigned n##_len
SEQ(tw2864_seq_ntsc_d1); SEQ(tw2864_seq_pal_d1);
SEQ(tw2865_seq_ntsc_d1); SEQ(tw2865_seq_pal_d1);
SEQ(tw2868_seq_ntsc_d1); SEQ(tw2868_seq_pal_d1);
SEQ(tw2960_seq_ntsc_960h); SEQ(tw2960_seq_pal_960h);
SEQ(tw2964_seq_ntsc_d1); SEQ(tw2964_seq_pal_d1); SEQ(tw2964_seq_ntsc_960h); SEQ(tw2964_seq_pal_960h);
SEQ(tw2968_seq_ntsc_d1); SEQ(tw2968_seq_pal_d1); SEQ(tw2968_seq_ntsc_960h); SEQ(tw2968_seq_pal_960h);
#undef SEQ

#define B AFE_FMT_BIT
#define D1 (B(AFE_FMT_CVBS_NTSC_D1) | B(AFE_FMT_CVBS_PAL_D1))
#define WD1 (B(AFE_FMT_CVBS_NTSC_960H) | B(AFE_FMT_CVBS_PAL_960H))
/* Output clocks: 27/54/108 MHz for D1, 36/72/144 MHz for 960H (CLKPO_MD,
 * TW2865 p120; TW2964 p1, 36/72/144 MHz for WD1). */
#define CLK_D1 27000, 54000, 108000
#define CLK_WD1 36000, 72000, 144000
#define CLK_BOTH 27000, 36000, 54000, 72000, 108000, 144000
#define CAPS(c, nm, in, f, part, ai, mi, ...) \
    static const afe_caps_t caps_##c = { \
        .chip = AFE_CHIP_##c, .name = nm, .inputs = in, .ports = 4, \
        .in_fmts = f, .partial_fmts = part, .detect_fmts = f, \
        .mux_mask = 1 | 2 | 4, .half_width = 0, .one_format = 1, \
        .clocks_khz = { __VA_ARGS__ }, .audio_in = ai, .mic_in = mi, .audio_out = 1 }
/* Audio ADCs and DAC from each datasheet's first page. */
CAPS(TW2864, "TW2864", 4, D1, 0, 4, 0, CLK_D1);
CAPS(TW2865, "TW2865", 4, D1, 0, 4, 1, CLK_D1);
CAPS(TW2866, "TW2866", 4, D1, D1, 4, 1, CLK_D1);
CAPS(TW2868, "TW2868", 8, D1, 0, 8, 2, CLK_D1);
CAPS(TW2960, "TW2960", 4, WD1, 0, 4, 1, CLK_WD1);
CAPS(TW2964, "TW2964", 4, D1 | WD1, 0, 4, 1, CLK_BOTH);
CAPS(TW2968, "TW2968", 8, D1 | WD1, 0, 8, 2, CLK_BOTH);
#undef CAPS

#define S2(c, n, p) { { c##_seq_ntsc_##n, c##_seq_ntsc_##p }, { c##_seq_pal_##n, c##_seq_pal_##p } }
#define L2(c, n, p) { { &c##_seq_ntsc_##n##_len, &c##_seq_ntsc_##p##_len }, \
                      { &c##_seq_pal_##n##_len, &c##_seq_pal_##p##_len } }
#define SD1(c) { { c##_seq_ntsc_d1, NULL }, { c##_seq_pal_d1, NULL } }
#define LD1(c) { { &c##_seq_ntsc_d1_len, NULL }, { &c##_seq_pal_d1_len, NULL } }
/* IDs: each datasheet's 0xFE/0xFF (TW2864 p96: 0x06 at REV_ID 0, 0x0C-0x0F
 * for its A-D variants after; TW2865 p128 0x18; TW2866 p124 0x19; TW2868
 * p123 0x1B; TW2960 p114 0x1C; TW2964 p135 0x1D; TW2968 p139 0x1E). The
 * TW2868 also as 0x16: JUAN's application identifies it by 0xFF = 0xB0
 * (dulton/hidvr-git app/bsp/ad_tw2868.c, TW2868_DEV_ID), a part the
 * datasheet does not list. */
static const tw_var_t vars[] = {
    { AFE_CHIP_TW2864, &caps_TW2864, { 0x06, 0x0C, 0x0D, 0x0E, 0x0F }, 0, 0, 0,
      SD1(tw2864), LD1(tw2864) },
    { AFE_CHIP_TW2865, &caps_TW2865, { 0x18 }, 0, 0, 1, SD1(tw2865), LD1(tw2865) },
    { AFE_CHIP_TW2866, &caps_TW2866, { 0x19 }, 0, 0, 1, SD1(tw2865), LD1(tw2865) },
    /* VDMD and its slot selects: TW2868 page 1 0x60-0x68 (p63, p182-p183). */
    { AFE_CHIP_TW2868, &caps_TW2868, { 0x1B, 0x16 }, 0x60, 1, 0, SD1(tw2868), LD1(tw2868) },
    { AFE_CHIP_TW2960, &caps_TW2960, { 0x1C }, 0, 0, 0,
      { { NULL, tw2960_seq_ntsc_960h }, { NULL, tw2960_seq_pal_960h } },
      { { NULL, &tw2960_seq_ntsc_960h_len }, { NULL, &tw2960_seq_pal_960h_len } } },
    { AFE_CHIP_TW2964, &caps_TW2964, { 0x1D }, 0, 0, 0, S2(tw2964, d1, 960h), L2(tw2964, d1, 960h) },
    /* TW2968: page 0 0xE7-0xEF (p50). */
    { AFE_CHIP_TW2968, &caps_TW2968, { 0x1E }, 0xE7, 0, 0, S2(tw2968, d1, 960h), L2(tw2968, d1, 960h) },
};
#define NVARS (sizeof vars / sizeof vars[0])

static const tw_var_t *var_of(const afe_dev_t *d)
{
    for (unsigned i = 0; i < NVARS; ++i)
        if (vars[i].chip == d->drv->chip) return &vars[i];
    return &vars[0];
}

static int paged(const afe_dev_t *d)
{
    return d->caps->inputs > 4;
}

/* ---- set-up ------------------------------------------------------------ */

/* The chip's default: the HiSilicon modules' `norm` (PAL), at the width
 * the chip has (960H only on the TW2960). */
static int init(afe_dev_t *d)
{
    const tw_var_t *v = var_of(d);
    int w = v->seq[1][0] ? 0 : 1;
    return afe_run_seq(d, v->seq[1][w], *v->len[1][w]);
}

static int set_inputs(afe_dev_t *d, const afe_fmt_t *fmts)
{
    int f = nvp_one_format(d, fmts);
    if (f < 0) return f;
    if (f == AFE_FMT_NONE) return 0;
    const tw_var_t *v = var_of(d);
    int pal = f == AFE_FMT_CVBS_PAL_D1 || f == AFE_FMT_CVBS_PAL_960H;
    int w = f == AFE_FMT_CVBS_NTSC_960H || f == AFE_FMT_CVBS_PAL_960H;
    if (!v->seq[pal][w]) return AFE_EUNSUP;
    return afe_run_seq(d, v->seq[pal][w], *v->len[pal][w]);
}

/* ---- ports ------------------------------------------------------------- */

/* A slot's byte rate: ITU-R BT.656 at 27 MHz (D1) or 36 MHz (960H). */
static int rate(afe_fmt_t f)
{
    if (f == AFE_FMT_NONE) return 0;
    return afe_fmt_info(f)->w == 960 ? 36000 : 27000;
}

static int port_rate(const afe_dev_t *d, const afe_port_cfg_t *cfg)
{
    int r = nvp_port_rate(d, cfg, rate);
    if (r) return r;
    /* No input of the port set yet: the chip's width (one format). */
    for (int i = 0; i < d->caps->inputs; ++i)
        if (d->fmt[i] != AFE_FMT_NONE) return rate(d->fmt[i]) * cfg->mux;
    return (d->caps->in_fmts & D1 ? 27000 : 36000) * cfg->mux;
}

/* The port's clock code (CLKPO_MD: 0 = x1, 1 = x2, 2 = x4 of the base
 * rate), -1 when the chip cannot. Dual edge only with two inputs, as GM's
 * 2-channel modes run it (27 or 36 MHz, CLKNO inverted: 0xFB = 0x8F in
 * tw2964_ntsc_720h_2ch()). */
static int clk_code(const afe_dev_t *d, const afe_port_cfg_t *cfg)
{
    int r = port_rate(d, cfg), base = r / cfg->mux;
    if (cfg->dual_edge) {
        if (cfg->mux != 2) return -1;
        r /= 2;
    }
    for (int c = 0; c < 3; ++c)
        if (r == base << c) return c;
    return -1;
}

static int check(const afe_dev_t *d, int port, const afe_port_cfg_t *cfg)
{
    const tw_var_t *v = var_of(d);
    if (cfg->half || cfg->phase) return AFE_EUNSUP;
    if (clk_code(d, cfg) < 0) return AFE_EUNSUP;
    /* CHMD's four-channel output carries CH1-CH4 in their order, nothing
     * else (TW2865 p32, "Video Output Channel Selection"); VDMD's slots
     * take any input (TW2868 p182). */
    if (!v->vdmd && cfg->mux == 4)
        for (int s = 0; s < 4; ++s)
            if (cfg->in[s] != s) return AFE_EUNSUP;
    /* One clock pin pair for every port: the ports run at one clock. */
    if (!v->clk_per_port)
        for (int p = 0; p < d->caps->ports; ++p) {
            if (p == port || !(d->ports_set & (1u << p))) continue;
            const afe_port_cfg_t *o = &d->port[p];
            if (clk_code(d, o) != clk_code(d, cfg) || o->dual_edge != cfg->dual_edge || o->delay != cfg->delay)
                return AFE_ECOMBO;
        }
    return 0;
}

static int set_port(afe_dev_t *d, int port, const afe_port_cfg_t *cfg, int dry)
{
    const tw_var_t *v = var_of(d);
    int rc = check(d, port, cfg);
    if (rc || dry) return rc;
    uint8_t mode = cfg->mux == 4 ? 2 : cfg->mux == 2 ? 1 : 0, sh = (uint8_t)(2 * port);
    int code = clk_code(d, cfg);
    uint8_t ck = (uint8_t)(code << 2 | code);
    if (v->vdmd) {
        /* VDnMD, then the slots: VDnO1SEL/VDnO2SEL at vdmd+1+2n, O3/O4
         * at vdmd+2+2n, a nibble each (TW2868 p182-p183). */
        uint8_t pg = v->vdmd_page, base = (uint8_t)(v->vdmd + 1 + 2 * port);
        if ((rc = nvp_rmw(d, pg, v->vdmd, (uint8_t)(3u << sh), (uint8_t)(mode << sh)))) return rc;
        int8_t s[4] = { cfg->in[0], cfg->mux > 1 ? cfg->in[1] : cfg->in[0], cfg->mux > 2 ? cfg->in[2] : 2,
                        cfg->mux > 2 ? cfg->in[3] : 3 };
        if ((rc = nvp_wr(d, pg, base, (uint8_t)(s[1] << 4 | s[0])))) return rc;
        if (cfg->mux == 4 && (rc = nvp_wr(d, pg, (uint8_t)(base + 1), (uint8_t)(s[3] << 4 | s[2])))) return rc;
    } else {
        /* CHMDn [2n+1:2n], MAINCHn and SELCHn the same fields of 0xCD and
         * 0xCC (TW2865 p101, p103, p104). */
        if ((rc = nvp_rmw(d, 0, 0xCA, (uint8_t)(3u << sh), (uint8_t)(mode << sh)))) return rc;
        if (cfg->mux < 4 && (rc = nvp_rmw(d, 0, 0xCD, (uint8_t)(3u << sh), (uint8_t)(cfg->in[0] << sh)))) return rc;
        if (cfg->mux == 2 && (rc = nvp_rmw(d, 0, 0xCC, (uint8_t)(3u << sh), (uint8_t)(cfg->in[1] << sh))))
            return rc;
    }
    /* The clock: 0xFA's CLKNO/CLKPO_MD with OE (outputs enabled, [6]),
     * or 0x6A-0x6C for ports 2-4 with their output enables cleared
     * (TW2865 p120-p123); HiSilicon's 4D1 writes 0xFA = 0x4A, 2D1 0x45. */
    if (port == 0 || !v->clk_per_port)
        rc = nvp_rmw(d, 0, 0xFA, 0x4F, (uint8_t)(0x40 | ck));
    else
        rc = nvp_rmw(d, 0, (uint8_t)(0x6A + port - 1), 0x3F, ck);
    if (rc) return rc;
    /* CLKNO's polarity, [7] of 0xFB (TW2865 p124): inverted for the
     * second edge, as GM's 2-channel modes have it. */
    if (port == 0 || !v->clk_per_port)
        if ((rc = nvp_rmw(d, 0, 0xFB, 0x80, cfg->dual_edge ? 0x80 : 0))) return rc;
    /* The clock delay, CLKNO/CLKPO_DEL [7:4]/[3:0]: 0x9F, and 0x67-0x69
     * for ports 2-4 where each has its clock (TW2865 p86). */
    if (cfg->delay >= 0)
        rc = nvp_wr(d, 0, (uint8_t)(port && v->clk_per_port ? 0x67 + port - 1 : 0x9F),
                    (uint8_t)(cfg->delay << 4 | cfg->delay));
    return rc;
}

/* ---- status ------------------------------------------------------------ */

/* An input's registers: page in/4 (the 8-input chips' page 1 repeats page
 * 0's per-input map for VIN5-8, TW2868 p63), 0x10 apart. */
static uint8_t page_of(const afe_dev_t *d, int in)
{
    return paged(d) ? (uint8_t)(in / 4) : 0;
}

static uint8_t reg_of(int in, uint8_t r)
{
    return (uint8_t)(r + 0x10 * (in % 4));
}

/* VIDSTAT, 0x00 + 0x10n: [7] VDLOSS (TW2865 p63; HiSilicon's
 * TW2865_GET_VIDEO_LOSS and GM's tw2865_status_get_novid() read it so). */
static int video_loss(afe_dev_t *d, uint32_t *mask)
{
    *mask = 0;
    for (int in = 0; in < d->caps->inputs; ++in) {
        uint8_t st;
        int rc = nvp_rd(d, page_of(d, in), reg_of(in, 0x00), &st);
        if (rc) return rc;
        if (st & 0x80) *mask |= 1u << in;
    }
    return 0;
}

/* Locked: HLOCK [6] and VLOCK [3]. The standard: SDT (0x0E + 0x10n,
 * TW2865 p68) STD [2:0] 7 is auto detection (the TW2960's and TW2864's
 * set-ups leave it there), then STDNOW [6:4] is what the chip found:
 * 0 and 3 NTSC, 1 and 4-6 PAL (HiSilicon's TW2865_GET_VIDEO_NORM), 7 or
 * DETSTUS [7] not yet. With a forced standard (the others' set-ups),
 * STDNOW only repeats it: a locked input is at the set standard, an
 * unlocked one is guessed from DET50 [0] of VIDSTAT. CVBS carries no
 * width: the chip's own (one format). */
static int detect(afe_dev_t *d, int in, afe_status_t *st)
{
    uint8_t vs, sdt;
    int rc;
    uint8_t pg = page_of(d, in);
    if ((rc = nvp_rd(d, pg, reg_of(in, 0x00), &vs)) || (rc = nvp_rd(d, pg, reg_of(in, 0x0E), &sdt))) return rc;
    st->novideo = (vs >> 7) & 1;
    st->locked = (vs & 0x48) == 0x48;
    if (st->novideo) return 0;
    int w960 = afe_fmt_info(d->fmt[in])->w == 960 || !(d->caps->in_fmts & D1);
    int pal;
    if ((sdt & 7) == 7) {
        int now = (sdt >> 4) & 7;
        if ((sdt & 0x80) || now == 2 || now == 7) return 0;      /* busy, SECAM, not valid */
        pal = now != 0 && now != 3;
    } else if (st->locked && d->fmt[in] != AFE_FMT_NONE) {
        st->fmt = d->fmt[in];
        return 0;
    } else {
        pal = vs & 1;
        st->guessed = 1;
    }
    st->fmt = w960 ? (pal ? AFE_FMT_CVBS_PAL_960H : AFE_FMT_CVBS_NTSC_960H)
                   : (pal ? AFE_FMT_CVBS_PAL_D1 : AFE_FMT_CVBS_NTSC_D1);
    return 0;
}

/* ---- picture ----------------------------------------------------------- */

/* Per input at 0x01-0x06 + 0x10n (TW2865 p64-p65; the same in every
 * datasheet): BRIGHTNESS signed (0x01 = +1, 0x80 = -128: GM's proc
 * help), CONTRAST a gain (0x64 = 100 %), SHARPNESS [3:0] (16 levels; GM's
 * set_sharpness keeps [7:4]), SAT_U and SAT_V (the SDKs' "saturation"
 * writes both, HiSilicon's TW2865_SET_IMAGE_ADJUST), HUE signed (0x7F
 * +90 degrees, 0x80 -90: an end, not a circle). Steps as the NVP chips':
 * two units, hue one, sharpness one per three. */
static const afe_pic_reg_t pic[AFE_PICS] = {
    [AFE_PIC_BRIGHTNESS] = { 0x01, 0, 8, 1, 0, 2, 0 },
    [AFE_PIC_CONTRAST] = { 0x02, 0, 8, 0, 0, 2, 0 },
    [AFE_PIC_SATURATION] = { 0x04, 0, 8, 0, 0, 2, .reg2 = 0x05 },
    [AFE_PIC_HUE] = { 0x06, 0, 8, 1, 0, 1, 0 },
    [AFE_PIC_SHARPNESS] = { 0x03, 0, 4, 0, 0, -3, 0 },
};

static void pic_loc(const afe_dev_t *d, int in, uint8_t *bank, uint8_t *off)
{
    *bank = page_of(d, in);
    *off = (uint8_t)(0x10 * (in % 4));
}

#define DRV(c, lc) \
    static const afe_driver_t afe_##lc = { \
        .chip = AFE_CHIP_##c, .bank_reg = PAGE_REG, .caps = &caps_##c, \
        .init = init, .set_inputs = set_inputs, .set_port = set_port, .port_rate = port_rate, \
        .detect = detect, .video_loss = video_loss, .pic = pic, .pic_loc = pic_loc, \
        .flat = AFE_CHIP_##c != AFE_CHIP_TW2868 && AFE_CHIP_##c != AFE_CHIP_TW2968 }
DRV(TW2864, tw2864);
DRV(TW2865, tw2865);
DRV(TW2866, tw2866);
DRV(TW2868, tw2868);
DRV(TW2960, tw2960);
DRV(TW2964, tw2964);
DRV(TW2968, tw2968);
#undef DRV

const afe_driver_t *tw286x_match(uint8_t dev_id)
{
    static const afe_driver_t *const drv[] = { &afe_tw2864, &afe_tw2865, &afe_tw2866, &afe_tw2868,
                                               &afe_tw2960, &afe_tw2964, &afe_tw2968 };
    for (unsigned i = 0; i < NVARS; ++i)
        for (int k = 0; k < 5 && vars[i].ids[k]; ++k)
            if (vars[i].ids[k] == dev_id) return drv[i];
    return NULL;
}
