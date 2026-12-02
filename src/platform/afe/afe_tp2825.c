/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe_tp2825.c — Techpoint's one-channel HD decoders: TP2825B, TP2850
 * (TP9950 answers with the same ID, 0xFF 0x50) and TP2860 (TP9951, 0x60).
 * HD-TVI, AHD, HD-CVI and CVBS, 720P up to 8MP, one BT.656 port.
 *
 * No datasheet was found. The source is Techpoint's own driver for the
 * three, "TP2825B" 0.0.8 as ArtInChip ships it (artinchip/luban 13fa021,
 * source/linux-5.10/drivers/media/i2c/tp2825b, include/uapi/video/
 * tp2825B.h): its set-ups are generated into afe_tp2825_seq.c by
 * scripts/afe/tp_vendor.py; the rest is cited where it is written.
 *
 * The driver's output modes: MUX656_8BIT and SEP656_8BIT on all three,
 * 16-bit BT.1120 on the TP2825B, MIPI CSI-2 on the TP2850/TP2860. vigil
 * sets MUX656_8BIT (BT.656, embedded sync), the one a HiSilicon DVR SoC's
 * capture takes. Page 0 is the decoder, page 8 the output block.
 * Not run on hardware. */
#include <stddef.h>

#include "afe_nvp.h"

enum { C2825, C2850, C2860, NCHIPS };

/* The driver's tp2802_set_video_mode(mode, VIDEO_PAGE, std) per format;
 * rate: the BT.656 byte rate its SYSCLK step gives (SYSCLK_V1/V2 74.25 or
 * 148.5 MHz by the mode's raster, SYSCLK_V3 297 MHz; CVBS as the TP2823). */
typedef struct {
    afe_fmt_t fmt;
    int rate;
    const afe_seq_t *seq[NCHIPS];
    const unsigned *len[NCHIPS];
} row_t;

#define DECL1(c, f) extern const afe_seq_t c##_seq_##f[]; extern const unsigned c##_seq_##f##_len;
#define DECL(f) DECL1(tp2825b, f) DECL1(tp2850, f) DECL1(tp2860, f)
#define ROW(fm, r, f) { fm, r, { tp2825b_seq_##f, tp2850_seq_##f, tp2860_seq_##f }, \
                        { &tp2825b_seq_##f##_len, &tp2850_seq_##f##_len, &tp2860_seq_##f##_len } }
DECL(cvbs_ntsc_960h) DECL(cvbs_pal_960h)
DECL(tvi_720p25) DECL(tvi_720p30) DECL(tvi_720p50) DECL(tvi_720p60) DECL(tvi_1080p25) DECL(tvi_1080p30)
DECL(ahd_720p25) DECL(ahd_720p30) DECL(ahd_1080p25) DECL(ahd_1080p30)
DECL(cvi_720p25) DECL(cvi_720p30) DECL(cvi_1080p25) DECL(cvi_1080p30)
DECL(ahd_3m18) DECL(ahd_3m25) DECL(ahd_3m30) DECL(ahd_4m15) DECL(ahd_4m25) DECL(ahd_4m30)
DECL(tvi_4m25) DECL(tvi_4m30) DECL(cvi_4m25) DECL(cvi_4m30)
DECL(ahd_5m12) DECL(tvi_5m12) DECL(ahd_5m20) DECL(tvi_5m20) DECL(cvi_5m20)
DECL(tvi_3m18) DECL(tvi_4m15) DECL(tvi_8m15) DECL(ahd_8m15) DECL(cvi_8m15) DECL(cvi_8m12)
DECL1(tp2825b, init) DECL1(tp2850, init) DECL1(tp2860, init)

static const row_t rows[] = {
    ROW(AFE_FMT_CVBS_NTSC_960H, 37125, cvbs_ntsc_960h), ROW(AFE_FMT_CVBS_PAL_960H, 37125, cvbs_pal_960h),
    ROW(AFE_FMT_TVI_720P25, 74250, tvi_720p25), ROW(AFE_FMT_TVI_720P30, 74250, tvi_720p30),
    ROW(AFE_FMT_TVI_720P50, 148500, tvi_720p50), ROW(AFE_FMT_TVI_720P60, 148500, tvi_720p60),
    ROW(AFE_FMT_TVI_1080P25, 148500, tvi_1080p25), ROW(AFE_FMT_TVI_1080P30, 148500, tvi_1080p30),
    ROW(AFE_FMT_AHD_720P25, 74250, ahd_720p25), ROW(AFE_FMT_AHD_720P30, 74250, ahd_720p30),
    ROW(AFE_FMT_AHD_1080P25, 148500, ahd_1080p25), ROW(AFE_FMT_AHD_1080P30, 148500, ahd_1080p30),
    ROW(AFE_FMT_CVI_720P25, 74250, cvi_720p25), ROW(AFE_FMT_CVI_720P30, 74250, cvi_720p30),
    ROW(AFE_FMT_CVI_1080P25, 148500, cvi_1080p25), ROW(AFE_FMT_CVI_1080P30, 148500, cvi_1080p30),
    ROW(AFE_FMT_AHD_3M18, 148500, ahd_3m18), ROW(AFE_FMT_AHD_3M25, 297000, ahd_3m25),
    ROW(AFE_FMT_AHD_3M30, 297000, ahd_3m30), ROW(AFE_FMT_AHD_4M15, 148500, ahd_4m15),
    ROW(AFE_FMT_AHD_4M25, 297000, ahd_4m25), ROW(AFE_FMT_AHD_4M30, 297000, ahd_4m30),
    ROW(AFE_FMT_TVI_4M25, 297000, tvi_4m25), ROW(AFE_FMT_TVI_4M30, 297000, tvi_4m30),
    ROW(AFE_FMT_CVI_4M25, 297000, cvi_4m25), ROW(AFE_FMT_CVI_4M30, 297000, cvi_4m30),
    ROW(AFE_FMT_AHD_5M12, 148500, ahd_5m12), ROW(AFE_FMT_TVI_5M12, 148500, tvi_5m12),
    ROW(AFE_FMT_AHD_5M20, 297000, ahd_5m20), ROW(AFE_FMT_TVI_5M20, 297000, tvi_5m20),
    ROW(AFE_FMT_CVI_5M20, 297000, cvi_5m20),
    ROW(AFE_FMT_TVI_3M18, 148500, tvi_3m18), ROW(AFE_FMT_TVI_4M15, 148500, tvi_4m15),
    ROW(AFE_FMT_TVI_8M15, 297000, tvi_8m15), ROW(AFE_FMT_AHD_8M15, 297000, ahd_8m15),
    ROW(AFE_FMT_CVI_8M15, 297000, cvi_8m15), ROW(AFE_FMT_CVI_8M12, 297000, cvi_8m12),
};
#undef ROW
#undef DECL
#undef DECL1

static int chip_of(const afe_dev_t *d)
{
    return d->drv->chip == AFE_CHIP_TP2850 ? C2850 : d->drv->chip == AFE_CHIP_TP2860 ? C2860 : C2825;
}

static const row_t *row_of(afe_fmt_t f)
{
    for (unsigned i = 0; i < sizeof rows / sizeof rows[0]; ++i)
        if (rows[i].fmt == f) return &rows[i];
    return NULL;
}

/* tp2802_comm_init(): the chip's set-up, the module's default mode
 * (TP2802_PAL in this source) and the output block for MUX656_8BIT. The
 * PTZ receiver's set-up (TP2825B_RX_init) is left out: vigil has no coax
 * on these chips yet. */
static int init(afe_dev_t *d)
{
    static const afe_seq_t *const seq[NCHIPS] = { tp2825b_seq_init, tp2850_seq_init, tp2860_seq_init };
    static const unsigned *const len[NCHIPS] = { &tp2825b_seq_init_len, &tp2850_seq_init_len, &tp2860_seq_init_len };
    int c = chip_of(d);
    return afe_run_seq(d, seq[c], *len[c]);
}

static int set_inputs(afe_dev_t *d, const afe_fmt_t *fmts)
{
    const row_t *r = row_of(fmts[0]);
    if (!r) return AFE_EUNSUP;
    int c = chip_of(d);
    return afe_run_seq(d, r->seq[c], *r->len[c]);
}

static int rate(afe_fmt_t f)
{
    const row_t *r = row_of(f);
    return r ? r->rate : 0;
}

static int port_rate(const afe_dev_t *d, const afe_port_cfg_t *cfg)
{
    return nvp_port_rate(d, cfg, rate);
}

/* One port, one channel: the output select (0xF6/0xF7) and the clock
 * follow the format's set-up, so a port is only checked here. */
static int set_port(afe_dev_t *d, int port, const afe_port_cfg_t *cfg, int dry)
{
    (void)dry;
    if (port != 0 || cfg->mux != 1 || cfg->in[0] != 0 || cfg->half || cfg->phase || cfg->delay >= 0 ||
        cfg->dual_edge)
        return AFE_EUNSUP;
    return 0;
}

/* ---- status ------------------------------------------------------------ */

/* The watchdog's flags in 0x01: FLAG_LOSS 0x80, FLAG_HV_LOCKED 0x60. */
static int video_loss(afe_dev_t *d, uint32_t *mask)
{
    uint8_t st;
    int rc = nvp_rd(d, 0, 0x01, &st);
    if (rc) return rc;
    *mask = st & 0x80 ? 1u : 0u;
    return 0;
}

/* TP2802_watchdog_deamon's detection: 0x2F 0x09 selects the line count
 * into 0x04, whose code names the raster (0x7B 720P25, 0x67 720P30, ...).
 * Some codes are two rasters the watchdog tries in turn (0x67 720P30 or
 * QHD15, 0x44 1080P30 or 8M15, 0x52 1080P25 or 8M12, 0x33 720P60 or
 * QHD30, 0x3D 720P50 or QHD25, 0x5D 5M12/4M15): the first is given,
 * marked guessed. The signal once locked: 0x01 & 0x64 == 0x60 is not
 * TVI; for 720P/1080P 0x94 (line 7) 0xFF is CVI, anything else AHD (the
 * driver's 0x00, "HDC default", decides later: guessed); for 3MP and up
 * 0x2F 0x0F, 0x04 above 0x30 is AHD, else CVI. */
typedef struct {
    uint8_t code;
    afe_fmt_t tvi, ahd, cvi;
    uint8_t twice;
} code_t;

static const code_t codes[] = {
    { 0x7B, AFE_FMT_TVI_720P25, AFE_FMT_AHD_720P25, AFE_FMT_CVI_720P25, 0 },
    { 0x67, AFE_FMT_TVI_720P30, AFE_FMT_AHD_720P30, AFE_FMT_CVI_720P30, 1 },
    { 0x33, AFE_FMT_TVI_720P60, AFE_FMT_NONE, AFE_FMT_NONE, 1 },
    { 0x3D, AFE_FMT_TVI_720P50, AFE_FMT_NONE, AFE_FMT_NONE, 1 },
    { 0x52, AFE_FMT_TVI_1080P25, AFE_FMT_AHD_1080P25, AFE_FMT_CVI_1080P25, 1 },
    { 0x44, AFE_FMT_TVI_1080P30, AFE_FMT_AHD_1080P30, AFE_FMT_CVI_1080P30, 1 },
    { 0x4E, AFE_FMT_TVI_3M18, AFE_FMT_AHD_3M18, AFE_FMT_NONE, 0 },
    { 0x5D, AFE_FMT_TVI_4M15, AFE_FMT_AHD_5M12, AFE_FMT_NONE, 1 },
    { 0x5C, AFE_FMT_TVI_5M12, AFE_FMT_AHD_5M12, AFE_FMT_NONE, 0 },
    { 0x38, AFE_FMT_AHD_3M25, AFE_FMT_AHD_3M25, AFE_FMT_NONE, 0 },
    { 0x2E, AFE_FMT_AHD_3M30, AFE_FMT_AHD_3M30, AFE_FMT_NONE, 0 },
    { 0x3A, AFE_FMT_TVI_5M20, AFE_FMT_AHD_5M20, AFE_FMT_CVI_5M20, 0 },
    { 0x93, AFE_FMT_CVBS_NTSC_960H, AFE_FMT_NONE, AFE_FMT_NONE, 0 },
    { 0x94, AFE_FMT_CVBS_PAL_960H, AFE_FMT_NONE, AFE_FMT_NONE, 0 },
};

static int detect(afe_dev_t *d, int in, afe_status_t *st)
{
    uint8_t s, code, v;
    int rc;
    (void)in;
    if ((rc = nvp_rd(d, 0, 0x01, &s))) return rc;
    st->novideo = (s >> 7) & 1;
    st->locked = (s & 0x60) == 0x60;
    if (st->novideo) return 0;
    if ((rc = nvp_wr(d, 0, 0x2F, 0x09)) || (rc = nvp_rd(d, 0, 0x04, &code))) return rc;
    const code_t *c = NULL;
    for (unsigned i = 0; i < sizeof codes / sizeof codes[0]; ++i)
        if (codes[i].code == code) c = &codes[i];
    if (!c) return 0;
    st->guessed = c->twice;
    if (afe_fmt_info(c->tvi)->signal == AFE_SIG_CVBS || !st->locked || (s & 0x64) != 0x60) {
        st->fmt = c->tvi;
        return 0;
    }
    if (afe_fmt_info(c->tvi)->h <= 1080) {
        if ((rc = nvp_rd(d, 0, 0x94, &v))) return rc;
        st->fmt = v == 0xFF ? c->cvi : c->ahd;
        if (v == 0x00) st->guessed = 1;
    } else {
        if ((rc = nvp_wr(d, 0, 0x2F, 0x0F)) || (rc = nvp_rd(d, 0, 0x04, &v))) return rc;
        st->fmt = v > 0x30 ? c->ahd : c->cvi;
    }
    return 0;
}

/* TP2802_SET_IMAGE_ADJUST: tp2825B.h's BRIGHTNESS 0x10, CONTRAST 0x11,
 * SATURATION 0x12, HUE 0x13, SHARPNESS 0x14 [4:0], the TP2823's layout;
 * the same steps as afe_tp2823.c. */
static const afe_pic_reg_t pic[AFE_PICS] = {
    [AFE_PIC_BRIGHTNESS] = { 0x10, 0, 8, 1, 0, 2 },
    [AFE_PIC_CONTRAST] = { 0x11, 0, 8, 0, 0, 2 },
    [AFE_PIC_SATURATION] = { 0x12, 0, 8, 0, 0, 2 },
    [AFE_PIC_HUE] = { 0x13, 0, 8, 0, 1, 1 },
    [AFE_PIC_SHARPNESS] = { 0x14, 0, 5, 0, 0, -3 },
};

#define B AFE_FMT_BIT
#define STD (B(AFE_FMT_CVBS_NTSC_960H) | B(AFE_FMT_CVBS_PAL_960H) | \
             B(AFE_FMT_TVI_720P25) | B(AFE_FMT_TVI_720P30) | B(AFE_FMT_TVI_720P50) | B(AFE_FMT_TVI_720P60) | \
             B(AFE_FMT_TVI_1080P25) | B(AFE_FMT_TVI_1080P30) | \
             B(AFE_FMT_AHD_720P25) | B(AFE_FMT_AHD_720P30) | B(AFE_FMT_AHD_1080P25) | B(AFE_FMT_AHD_1080P30) | \
             B(AFE_FMT_CVI_720P25) | B(AFE_FMT_CVI_720P30) | B(AFE_FMT_CVI_1080P25) | B(AFE_FMT_CVI_1080P30))
#define MEGA (B(AFE_FMT_AHD_3M18) | B(AFE_FMT_AHD_3M25) | B(AFE_FMT_AHD_3M30) | B(AFE_FMT_AHD_4M15) | \
              B(AFE_FMT_AHD_4M25) | B(AFE_FMT_AHD_4M30) | B(AFE_FMT_TVI_4M25) | B(AFE_FMT_TVI_4M30) | \
              B(AFE_FMT_CVI_4M25) | B(AFE_FMT_CVI_4M30) | B(AFE_FMT_AHD_5M12) | B(AFE_FMT_TVI_5M12) | \
              B(AFE_FMT_AHD_5M20) | B(AFE_FMT_TVI_5M20) | B(AFE_FMT_CVI_5M20) | B(AFE_FMT_TVI_3M18) | \
              B(AFE_FMT_TVI_4M15) | B(AFE_FMT_TVI_8M15) | B(AFE_FMT_AHD_8M15) | B(AFE_FMT_CVI_8M15) | \
              B(AFE_FMT_CVI_8M12))
/* What detect() names: the codes above. */
#define DET (STD & ~(B(AFE_FMT_TVI_4M25) | B(AFE_FMT_TVI_4M30))) | \
            (B(AFE_FMT_TVI_3M18) | B(AFE_FMT_AHD_3M18) | B(AFE_FMT_TVI_4M15) | B(AFE_FMT_AHD_5M12) | \
             B(AFE_FMT_TVI_5M12) | B(AFE_FMT_AHD_3M25) | B(AFE_FMT_AHD_3M30) | B(AFE_FMT_TVI_5M20) | \
             B(AFE_FMT_AHD_5M20) | B(AFE_FMT_CVI_5M20))
#define CAPS(c, n) { .chip = c, .name = n, .inputs = 1, .ports = 1, .in_fmts = STD | MEGA, .partial_fmts = 0, \
                     .detect_fmts = DET, .mux_mask = 1, .half_width = 0, \
                     .clocks_khz = { 37125, 74250, 148500, 297000 } }
static const afe_caps_t caps2825 = CAPS(AFE_CHIP_TP2825, "TP2825B");
static const afe_caps_t caps2850 = CAPS(AFE_CHIP_TP2850, "TP2850/TP9950");
static const afe_caps_t caps2860 = CAPS(AFE_CHIP_TP2860, "TP2860/TP9951");
#undef CAPS
#undef DET
#undef MEGA
#undef STD
#undef B

#define DRV(c, id, k) { .chip = c, .techpoint = 1, .bank_reg = 0x40, .dev_id = id, .caps = &k, \
                        .init = init, .set_inputs = set_inputs, .set_port = set_port, .port_rate = port_rate, \
                        .detect = detect, .video_loss = video_loss, .pic = pic }
const afe_driver_t afe_tp2825 = DRV(AFE_CHIP_TP2825, 0x25, caps2825);
const afe_driver_t afe_tp2850 = DRV(AFE_CHIP_TP2850, 0x50, caps2850);
const afe_driver_t afe_tp2860 = DRV(AFE_CHIP_TP2860, 0x60, caps2860);
#undef DRV
