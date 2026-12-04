/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe_tvp5150.c — Texas Instruments TVP5150A, TVP5150AM1 and TVP5151: one
 * CVBS (or S-Video) input to 8-bit ITU-R BT.656, NTSC and PAL at 720
 * wide (D1), 27 MHz.
 *
 * Source: Linux's tvp5150 driver (drivers/media/i2c/tvp5150.c and
 * tvp5150_reg.h, GPL-2.0; the copy in rockchip-linux/kernel develop-5.10
 * 95a3ad8 read here, "drv" below with its line numbers), whose tables are
 * TI's datasheet defaults ("as sugested at TVP5150AM1 datasheet"). Its
 * register facts are written here as data, not its code. No TI datasheet
 * was at hand; nothing here has run on hardware or in an emulator.
 *
 * Identification (drv tvp5150_detect_version, :1836): 0x80/0x81 the
 * device ID, 0x5150 or 0x5151; 0x82/0x83 the ROM version, 3.21 the
 * TVP5150A, 4.00 the TVP5150AM1, 1.00 the TVP5151. The chip answers at
 * 8-bit 0xB8 or 0xBA (I2CSEL), 7-bit 0x5C/0x5D (afe.c identify_ti). It
 * has no pages: the driver is flat.
 *
 * Set-up as the driver's reset and stream-on (tvp5150_reset :918,
 * tvp5150_enable :950, tvp5150_s_stream :1443) for a board with no
 * interrupt line and a BT.656 bus: the default table, shared pins FID,
 * VSYNC, GPCL/VBLK and SCLK (0x0F = 0x02), interrupt active low (0xC2 =
 * VDPOE), the AM1's BT.656.4 timing (REV_SELECT 0x30 = 0), the enable
 * table, composite input AIP1A (0x00 = 0, OP_MODE 0x02 = 0, GPCL high as
 * tvp5150_selmux does for composite), and the outputs: YCbCr and clock
 * on, discrete syncs off (embedded in BT.656), MISC_CTL 0x6B. The
 * standard is forced per format (VIDEO_STD 0x28: 0x02 NTSC M, 0x04 PAL
 * B/D/G/H/I/N; tvp5150_set_std) and left on autoswitch (0) until then. */
#include "afe_nvp.h"

#define W(r, v) { AFE_SEQ_W, 0, (r), 0xFF, (v) }

/* drv tvp5150_init_default, :336-470. */
static const afe_seq_t seq_default[] = {
    W(0x00, 0x00), W(0x01, 0x15), W(0x02, 0x00), W(0x03, 0x01), W(0x06, 0x10), W(0x07, 0x60), W(0x08, 0x00),
    W(0x09, 0x80), W(0x0A, 0x80), W(0x0B, 0x00), W(0x0C, 0x80), W(0x0D, 0x47), W(0x0E, 0x00), W(0x0F, 0x08),
    W(0x11, 0x00), W(0x12, 0x00), W(0x13, 0x00), W(0x14, 0x00), W(0x15, 0x01), W(0x16, 0x80), W(0x18, 0x00),
    W(0x19, 0x00), W(0x1A, 0x0C), W(0x1B, 0x14), W(0x1C, 0x00), W(0x1D, 0x00), W(0x1E, 0x00), W(0x28, 0x00),
    W(0x2E, 0x0F), W(0x2F, 0x01), W(0xBB, 0x00), W(0xC0, 0x00), W(0xC1, 0x00), W(0xC2, 0x04), W(0xC8, 0x80),
    W(0xC9, 0x00), W(0xCA, 0x00), W(0xCB, 0x4E), W(0xCC, 0x00), W(0xCD, 0x01), W(0xCF, 0x00), W(0xD0, 0x00),
    W(0xFC, 0x7F),
};

/* tvp5150_reset without an IRQ (:925-932): FID, VSYNC, GPCL/VBLK, SCLK;
 * interrupt polarity active low (VDPOE alone). */
static const afe_seq_t seq_pins[] = { W(0x0F, 0x02), W(0xC2, 0x04), W(0x1E, 0x00) };

/* drv tvp5150_init_enable, :472-510, then tvp5150_selmux for composite
 * AIP1A (OP_MODE 0, input 0, MISC_CTL GPCL set and HVLK clear: 0x6F
 * already) and tvp5150_s_stream's outputs for BT.656 (YCBCR_OE and
 * CLOCK_OE, SYNC_OE cleared: 0x6F -> 0x6B). 0x27 = 0x20 is the driver's
 * "non documented" WinTV value. */
static const afe_seq_t seq_enable[] = {
    W(0x01, 0x15), W(0x03, 0x6F), W(0x04, 0x00), W(0x0D, 0x47), W(0x1A, 0x0C), W(0x1B, 0x54), W(0x27, 0x20),
    W(0x02, 0x00), W(0x00, 0x00), W(0x03, 0x6B),
};
#undef W

#define LEN(t) (unsigned)(sizeof t / sizeof t[0])

/* rev_id: the ROM's major version (0x82). */
static int is_am1(const afe_dev_t *d) { return d->dev_id == 0x50 && d->rev_id == 0x04; }

static int init(afe_dev_t *d)
{
    int rc;
    if ((rc = afe_run_seq(d, seq_default, LEN(seq_default))) || (rc = afe_run_seq(d, seq_pins, LEN(seq_pins))))
        return rc;
    /* drv :1866: ITU-T BT.656.4 timing on the AM1 (REV_SELECT, AM1 only). */
    if (is_am1(d) && (rc = nvp_wr(d, 0, 0x30, 0x00))) return rc;
    return afe_run_seq(d, seq_enable, LEN(seq_enable));
}

/* VIDEO_STD (0x28): VIDEO_STD_NTSC_MJ_BIT 0x02, VIDEO_STD_PAL_BDGHIN_BIT
 * 0x04 (tvp5150_reg.h :61-62); a chip with nothing set stays on
 * autoswitch. */
static int set_inputs(afe_dev_t *d, const afe_fmt_t *fmts)
{
    switch (fmts[0]) {
    case AFE_FMT_NONE: return 0;
    case AFE_FMT_CVBS_NTSC_D1: return nvp_wr(d, 0, 0x28, 0x02);
    case AFE_FMT_CVBS_PAL_D1: return nvp_wr(d, 0, 0x28, 0x04);
    default: return AFE_EUNSUP;
    }
}

/* 27 MHz: the driver's V4L2_CID_PIXEL_RATE (:2205), one 8-bit BT.656
 * byte a clock. */
static int rate(afe_fmt_t f)
{
    return f == AFE_FMT_CVBS_NTSC_D1 || f == AFE_FMT_CVBS_PAL_D1 ? 27000 : 0;
}

static int port_rate(const afe_dev_t *d, const afe_port_cfg_t *cfg) { return nvp_port_rate(d, cfg, rate); }

/* One input, one port, no multiplexing, no clock delay or phase. */
static int set_port(afe_dev_t *d, int port, const afe_port_cfg_t *cfg, int dry)
{
    (void)d;
    (void)dry;
    if (port != 0 || cfg->mux != 1 || cfg->in[0] != 0 || cfg->half || cfg->phase || cfg->delay >= 0 ||
        cfg->dual_edge)
        return AFE_EUNSUP;
    return 0;
}

/* STATUS_REG_1 (0x88): the driver's query_lock (:858) wants bits 1-3
 * (horizontal, vertical and colour subcarrier lock) for a standard; bit 1
 * alone is a signal. */
static int video_loss(afe_dev_t *d, uint32_t *mask)
{
    uint8_t s;
    int rc = nvp_rd(d, 0, 0x88, &s);
    if (rc) return rc;
    *mask = s & 0x02 ? 0u : 1u;
    return 0;
}

/* STATUS_REG_5 (0x8C) [3:0] once all three lock (tvp5150_read_std :830):
 * 0x01 NTSC (M, J), 0x03 PAL (B, D, G, H, I, N); PAL-M 0x05, PAL-Nc
 * 0x07, NTSC 4.43 0x09 and SECAM 0x0B have no format here. */
static int detect(afe_dev_t *d, int in, afe_status_t *st)
{
    uint8_t s, std;
    int rc;
    (void)in;
    if ((rc = nvp_rd(d, 0, 0x88, &s))) return rc;
    st->novideo = !(s & 0x02);
    st->locked = (s & 0x02) != 0;
    if ((s & 0x0E) != 0x0E) return 0;
    if ((rc = nvp_rd(d, 0, 0x8C, &std))) return rc;
    if ((std & 0x0F) == 0x01) st->fmt = AFE_FMT_CVBS_NTSC_D1;
    else if ((std & 0x0F) == 0x03) st->fmt = AFE_FMT_CVBS_PAL_D1;
    return 0;
}

/* BRIGHT_CTL 0x09, CONTRAST_CTL 0x0C, SATURATION_CTL 0x0A: 0-255, 128 the
 * default (drv :2196-2202); HUE_CTL 0x0B: -128..127, 0 the default. No
 * sharpness register in the driver. The steps are afe_tp2825.c's for the
 * same ranges. */
static const afe_pic_reg_t pic[AFE_PICS] = {
    [AFE_PIC_BRIGHTNESS] = { 0x09, 0, 8, 0, 0, 2 },
    [AFE_PIC_CONTRAST] = { 0x0C, 0, 8, 0, 0, 2 },
    [AFE_PIC_SATURATION] = { 0x0A, 0, 8, 0, 0, 2 },
    [AFE_PIC_HUE] = { 0x0B, 0, 8, 0, 1, 1 },
};

#define D1 (AFE_FMT_BIT(AFE_FMT_CVBS_NTSC_D1) | AFE_FMT_BIT(AFE_FMT_CVBS_PAL_D1))
static const afe_caps_t caps = {
    .chip = AFE_CHIP_TVP5150, .name = "TVP5150",
    .inputs = 1, .ports = 1,
    .in_fmts = D1, .detect_fmts = D1,
    .mux_mask = 1,
    .one_format = 1,
    .clocks_khz = { 27000 },
};
#undef D1

/* drv :1860-1868 by device ID and ROM version. */
static const char *rev_name_5150(uint8_t rev)
{
    return rev == 0x04 ? "TVP5150AM1" : rev == 0x03 ? "TVP5150A" : "TVP5150";
}

static const char *rev_name_5151(uint8_t rev)
{
    (void)rev;
    return "TVP5151";
}

#define DRV(id, rn) { .chip = AFE_CHIP_TVP5150, .ti = 1, .flat = 1, .dev_id = id, .caps = &caps, .rev_name = rn, \
                      .init = init, .set_inputs = set_inputs, .set_port = set_port, .port_rate = port_rate, \
                      .detect = detect, .video_loss = video_loss, .pic = pic }
const afe_driver_t afe_tvp5150 = DRV(0x50, rev_name_5150);
const afe_driver_t afe_tvp5151 = DRV(0x51, rev_name_5151);
#undef DRV
