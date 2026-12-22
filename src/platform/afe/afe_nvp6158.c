/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe_nvp6158.c — Nextchip NVP6158C, 4-channel "Universal RX" (CVBS; AHD,
 * TVI and CVI up to 8M), 2 output ports.
 *
 * Two sources. The NVP6158C datasheet (2017.08.22, rev 0.0; pN below is
 * its PDF page) gives identification, status and the output ports, in
 * the NVP6134C's layout at the same addresses (the shared nvp_uni_*
 * code). It leaves out format set-up and detection: banks 5-13 are "not
 * for users" (p47) and the Guide Note it points to (p82) is not in it.
 * Those come from Nextchip's NVP6158 driver as Rockchip ships it,
 * rockchip-linux/kernel develop-5.10 (95a3ad8),
 * drivers/media/i2c/nvp6158_drv ("the driver" below), cross-checked with
 * Nextchip's raptor3 SDK copy (github.com/LanceJch/nvp6158, b2eef74). Its
 * register facts are written here as data (afe_nvp6158_seq.c, generated
 * by scripts/afe/nvp_vendor.py from the driver's EQ table and the steps
 * of nvp6158_set_chnmode), not its code.
 *
 * Not run on hardware. */
#include <stddef.h>

#include "afe_nvp.h"

typedef struct {
    afe_fmt_t fmt;
    const nvp_chop_t *seq;
    const unsigned *len;
} fmt_row_t;

#define ROW(f, n) { f, nvp6158_seq_##n, &nvp6158_seq_##n##_len }
/* The driver's formats (nvp6158_common.h): AHD20_SD_SH720 and _H960 for
 * D1 and 960H (the plain modes, not the 2EX ones its detection names),
 * AHD20_720P/1080P, AHD30_3M_18P, _4M_15P, _5M_12_5P, _8M_7_5P, TVI_HD
 * (the "A" 720P timing) and TVI_FHD, CVI_HD and CVI_FHD. */
static const fmt_row_t rows[] = {
    ROW(AFE_FMT_CVBS_NTSC_D1, cvbs_ntsc_d1), ROW(AFE_FMT_CVBS_PAL_D1, cvbs_pal_d1),
    ROW(AFE_FMT_CVBS_NTSC_960H, cvbs_ntsc_960h), ROW(AFE_FMT_CVBS_PAL_960H, cvbs_pal_960h),
    ROW(AFE_FMT_AHD_720P25, ahd_720p25), ROW(AFE_FMT_AHD_720P30, ahd_720p30),
    ROW(AFE_FMT_AHD_720P50, ahd_720p50), ROW(AFE_FMT_AHD_720P60, ahd_720p60),
    ROW(AFE_FMT_AHD_1080P25, ahd_1080p25), ROW(AFE_FMT_AHD_1080P30, ahd_1080p30),
    ROW(AFE_FMT_AHD_3M18, ahd_3m18), ROW(AFE_FMT_AHD_4M15, ahd_4m15), ROW(AFE_FMT_AHD_5M12, ahd_5m12),
    ROW(AFE_FMT_AHD_8M7, ahd_8m7),
    ROW(AFE_FMT_TVI_720P25, tvi_720p25), ROW(AFE_FMT_TVI_720P30, tvi_720p30),
    ROW(AFE_FMT_TVI_1080P25, tvi_1080p25), ROW(AFE_FMT_TVI_1080P30, tvi_1080p30),
    ROW(AFE_FMT_CVI_720P25, cvi_720p25), ROW(AFE_FMT_CVI_720P30, cvi_720p30),
    ROW(AFE_FMT_CVI_1080P25, cvi_1080p25), ROW(AFE_FMT_CVI_1080P30, cvi_1080p30),
};
#undef ROW

/* DATA_OUT_MODE, bank 0 0x7A+ch/2, the channel's nibble (p53 of the
 * NVP6158C map; the driver's show_ch/hide_ch): 1 the picture, 0xF the
 * background colour. */
static int data_out(afe_dev_t *d, int ch, uint8_t mode)
{
    uint8_t sh = (uint8_t)(ch & 1 ? 4 : 0);
    return nvp_rmw(d, 0, (uint8_t)(0x7A + ch / 2), (uint8_t)(0x0F << sh), (uint8_t)(mode << sh));
}

static int set_inputs(afe_dev_t *d, const afe_fmt_t *fmts)
{
    for (int ch = 0; ch < 4; ++ch) {
        if (fmts[ch] == AFE_FMT_NONE) continue;
        const fmt_row_t *r = NULL;
        for (unsigned i = 0; i < sizeof rows / sizeof rows[0]; ++i)
            if (rows[i].fmt == fmts[ch]) r = &rows[i];
        if (!r) return AFE_EUNSUP;
        int rc;
        /* onvideo_set: an AFE power-down pulse (bank 0 0x00+ch bit 0, 10
         * ms) for AHD and CVI 720P30, which the driver does the first
         * time a channel takes one (nvp6158_video_auto_detect.c:1071-1178). */
        if (r->fmt == AFE_FMT_AHD_720P30 || r->fmt == AFE_FMT_CVI_720P30) {
            if ((rc = nvp_rmw(d, 0, (uint8_t)ch, 0x01, 0x01))) return rc;
            nvp_sleep(d, 10);
            if ((rc = nvp_rmw(d, 0, (uint8_t)ch, 0x01, 0x00))) return rc;
        }
        if ((rc = nvp_run_chops(d, ch, r->seq, *r->len)) ||
            (rc = nvp_uni_restart(d, ch, afe_fmt_info(r->fmt)->signal == AFE_SIG_CVBS)) ||
            (rc = data_out(d, ch, 0x1)))
            return rc;
        /* nvp6158_start() then sets the colour pattern (nvp6158_video.c
         * :255-275), which also writes bank 5+ch 0x2C and 0x6A: 0x6A 0x10,
         * not its 0x90: bit 7 draws a white box moving over an empty
         * input's background (seen on the NVP6168C, the same driver). */
        if ((rc = nvp_wr(d, (uint8_t)(5 + ch), 0x2C, 0x08)) || (rc = nvp_wr(d, (uint8_t)(5 + ch), 0x6A, 0x10)))
            return rc;
    }
    return 0;
}

/* The driver's decoder init (nvp6158_drv.c nvp6158_video_decoder_init):
 * nvp6158_system_init — EACH_REG_SET 0xF (p38), a PLL reset in bank 1
 * 0x80 (0x40, 0x61, 0x60, 30 ms apart), both ports on (1xCA 0x66, "ONLY
 * HAS 2 PORTS") — then per channel the common values, the "3M RT and up"
 * picture set in banks 0x0A/0x0B, the auto-detect set-up (bank 0x13) and
 * the no-video mode, with the channel showing the background colour; and
 * nvp6158_set_colorpattern's 0:0x78/0x79, 0x88 (black: the other
 * Nextchip inits' value) rather than its 0xAA colour bars, which showed
 * through an empty input's "No video" tile. */
static int init(afe_dev_t *d)
{
    int rc;
    if ((rc = nvp_wr(d, 0, 0x80, 0x0F)) || (rc = nvp_wr(d, 1, 0x80, 0x40))) return rc;
    nvp_sleep(d, 30);
    if ((rc = nvp_wr(d, 1, 0x80, 0x61))) return rc;
    nvp_sleep(d, 30);
    /* "NVP6158C/6158B ONLY HAS 2 PORTS" (0x66), "NVP6158 HAS 4 PORTS" (0xFF) */
    if ((rc = nvp_wr(d, 1, 0x80, 0x60)) || (rc = nvp_wr(d, 1, 0xCA, d->caps->ports == 4 ? 0xFF : 0x66))) return rc;
    for (int ch = 0; ch < 4; ++ch)
        if ((rc = data_out(d, ch, 0xF)) || (rc = NVP_RUN(d, ch, nvp6158_seq_init))) return rc;
    if ((rc = nvp_wr(d, 0, 0x78, 0x88)) || (rc = nvp_wr(d, 0, 0x79, 0x88))) return rc;
    return 0;
}

/* The driver's port modes (nvp6158_set_portmode, nvp6158_video.c:1128-
 * 1561) differ from the NVP6134C's in their clock bytes: 1MUX_SD 0x86,
 * 1MUX_HD and 2MUX_SD 0x16, 1MUX_FHD and 2MUX_FHD (297 on both edges)
 * 0x56, 2MUX_HD, 2MUX_MIX, 4MUX_SD, 4MUX_HD and 4MUX_MIX 0x58. TM clock
 * manual (0x20) for 2MUX_SD, 2MUX_HD, 2MUX_MIX and 4MUX_SD; no 2mix cif
 * register. */
static nvp_uni_mode_t prof_6158(const afe_dev_t *d, const afe_port_cfg_t *cfg, int rate, int clk)
{
    int sd = afe_fmt_info(d->fmt[cfg->in[0]])->signal == AFE_SIG_CVBS;
    nvp_uni_mode_t m = { 0x58, 0x00, -1 };
    if (clk == 37125) m.oclk = 0x86;
    else if (clk == 74250) m.oclk = 0x16;
    else if (cfg->mux == 1 || (cfg->mux == 2 && rate == 297000)) m.oclk = 0x56;
    if (cfg->mux > 1 && (sd || (cfg->mux == 2 && rate <= 148500))) m.tm = 0x20;
    return m;
}

/* The 2-port NVP6158C sends on its ports 1 and 2, the 4-port NVP6158 on
 * 0-3 (nvp6158_drv.c:307-318, "portsel=[1,2]" / "0~3 port"). */
static int set_port(afe_dev_t *d, int port, const afe_port_cfg_t *cfg, int dry)
{
    return nvp_uni_port_sel(d, d->caps->ports == 4 ? port : port + 1, cfg, dry, prof_6158);
}

/* The driver's VFC table for the 6158/6158C (nvp6158_arrVfcType,
 * nvp6158_video_auto_detect.c:28-42), for the formats set here. Its
 * detection names the wide sampling modes (CVBS 2EX, 720P EX); they are
 * the same signals as the plain ones. */
static afe_fmt_t classify(uint8_t code)
{
    switch (code) {
    case 0x00: return AFE_FMT_CVBS_NTSC_960H;
    case 0x10: return AFE_FMT_CVBS_PAL_960H;
    case 0x20: return AFE_FMT_AHD_720P30;
    case 0x21: return AFE_FMT_AHD_720P25;
    case 0x22: return AFE_FMT_AHD_720P60;
    case 0x23: return AFE_FMT_AHD_720P50;
    case 0x25: return AFE_FMT_TVI_720P30;
    case 0x26: return AFE_FMT_TVI_720P25;
    case 0x2B: return AFE_FMT_CVI_720P30;
    case 0x2C: return AFE_FMT_CVI_720P25;
    case 0x30: return AFE_FMT_AHD_1080P30;
    case 0x31: return AFE_FMT_AHD_1080P25;
    case 0x33: return AFE_FMT_TVI_1080P30;
    case 0x34: return AFE_FMT_TVI_1080P25;
    case 0x35: return AFE_FMT_CVI_1080P30;
    case 0x36: return AFE_FMT_CVI_1080P25;
    case 0x42: return AFE_FMT_AHD_3M18;
    case 0x52: return AFE_FMT_AHD_4M15;
    case 0x71: return AFE_FMT_AHD_5M12;
    case 0x81: return AFE_FMT_AHD_8M7;
    default: return AFE_FMT_NONE;
    }
}

static int detect(afe_dev_t *d, int in, afe_status_t *st)
{
    uint8_t novid, lock, code;
    int rc;
    if ((rc = nvp_rd(d, 0, 0xA8, &novid)) ||       /* NOVID (p39) */
        (rc = nvp_rd(d, 0, 0xE2, &lock)))          /* H_LOCK (p39) */
        return rc;
    st->novideo = (novid >> in) & 1;
    st->locked = (lock >> in) & 1;
    if (st->novideo) return 0;
    /* The format code: bank 0x13 0xF0+ch while the channel is in the
     * no-video (auto) mode, bank 5+ch 0xF0 once a format is set, which
     * turns auto off (nvp6158_video.c:344-397, its debounce :190-239). */
    if (d->fmt[in] == AFE_FMT_NONE) rc = nvp_rd(d, 0x13, (uint8_t)(0xF0 + in), &code);
    else rc = nvp_rd(d, (uint8_t)(5 + in), 0xF0, &code);
    if (rc) return rc;
    if ((code & 0x0F) == 0x0F || (code & 0xF0) == 0xF0) return 0;
    st->fmt = classify(code);
    /* CVI 1080P25 and AHD 1080P25 share a code: the driver tells them by
     * bank 0x13 0xAB after 0x13:0x2B = ch, AHD at 0x09 or less (its
     * cvi_ahd_1080p_distinguish takes ten samples 100 ms apart; three
     * here, the majority). */
    if (code == 0x36) {
        int ahd = 0;
        if ((rc = nvp_wr(d, 0x13, 0x2B, (uint8_t)in))) return rc;
        for (int i = 0; i < 3; ++i) {
            uint8_t v;
            if (i) nvp_sleep(d, 100);
            if ((rc = nvp_rd(d, 0x13, 0xAB, &v))) return rc;
            ahd += v <= 0x09;
        }
        if (ahd >= 2) st->fmt = AFE_FMT_AHD_1080P25;
    }
    afe_fmt_t cur = d->fmt[in];
    if (st->fmt == AFE_FMT_CVBS_NTSC_960H && cur == AFE_FMT_CVBS_NTSC_D1) st->fmt = cur;
    if (st->fmt == AFE_FMT_CVBS_PAL_960H && cur == AFE_FMT_CVBS_PAL_D1) st->fmt = cur;
    return 0;
}

#define B AFE_FMT_BIT
#define FMTS (B(AFE_FMT_CVBS_NTSC_D1) | B(AFE_FMT_CVBS_PAL_D1) | B(AFE_FMT_CVBS_NTSC_960H) | \
              B(AFE_FMT_CVBS_PAL_960H) | B(AFE_FMT_AHD_720P25) | B(AFE_FMT_AHD_720P30) | \
              B(AFE_FMT_AHD_720P50) | B(AFE_FMT_AHD_720P60) | B(AFE_FMT_AHD_1080P25) | \
              B(AFE_FMT_AHD_1080P30) | B(AFE_FMT_AHD_3M18) | B(AFE_FMT_AHD_4M15) | B(AFE_FMT_AHD_5M12) | \
              B(AFE_FMT_AHD_8M7) | B(AFE_FMT_TVI_720P25) | B(AFE_FMT_TVI_720P30) | \
              B(AFE_FMT_TVI_1080P25) | B(AFE_FMT_TVI_1080P30) | B(AFE_FMT_CVI_720P25) | \
              B(AFE_FMT_CVI_720P30) | B(AFE_FMT_CVI_1080P25) | B(AFE_FMT_CVI_1080P30))
/* The features (p3) list 1M-2M at 25/30P, 3M18, 4M15, 5M12.5 and 8M7.5;
 * the driver also sets AHD 720P50/60. */
static const afe_caps_t caps = {
    .chip = AFE_CHIP_NVP6158, .name = "NVP6158C",
    .inputs = 4, .ports = 2,
    .in_fmts = FMTS,
    .partial_fmts = 0,
    .detect_fmts = FMTS,
    .mux_mask = 1 | 2 | 4,      /* Tables 2.3-2.5 (p18-p20) */
    .half_width = 1,
    .clocks_khz = { 37125, 74250, 148500, 297000 },   /* p75, p22 */
    .audio_in = 4, .mic_in = 1, .audio_out = 1,
};
/* The 4-port NVP6158 (DEV_ID 0xA1, NVP6158_R0_ID; the raptor3 SDK's
 * RAPTOR3_4PORT_R0_ID "6158"): the same driver paths, four ports. */
static const afe_caps_t caps_4 = {
    .chip = AFE_CHIP_NVP6158_4P, .name = "NVP6158",
    .inputs = 4, .ports = 4,
    .in_fmts = FMTS,
    .partial_fmts = 0,
    .detect_fmts = FMTS,
    .mux_mask = 1 | 2 | 4,
    .half_width = 1,
    .clocks_khz = { 37125, 74250, 148500, 297000 },
    .audio_in = 4, .mic_in = 1, .audio_out = 1,
};
#undef FMTS
#undef B

/* DEV_ID 0xA0, REV_ID 0x00 (p61); the driver takes 0xA0 with any REV_ID
 * as the 2-port 6158C (nvp6158_common.h). */
/* The audio for the board's sound (afe_audio_out): the driver's
 * nvp6158_audio_init(recmaster 1, pbmaster 0, 16 channels, 8 kHz,
 * 16-bit), nvp6158_audio.c:47-107, as its start-up calls it
 * (nvp6158_drv.c:770). Bank 1, as the NVP6168's (afe_nvp6168.c): 0x07
 * record master at 8 kHz, 0x13 playback slave, 0x08 16 TDM channels,
 * 0x06 the cascade stage, 0x23 = 0x10 the DAC playing the playback
 * input, 0x38 bit 4 pulsed. Not run on an NVP6158C. */
static int audio_out(afe_dev_t *d, int idx, int n)
{
    (void)n;
    static const uint8_t stage[4] = { 0x3A, 0x38, 0x38, 0x39 };
    static const afe_reg_t head[] = {
        { 1, 0x94, 0x00 }, { 1, 0x00, 0x02 }, { 1, 0x08, 0x03 },
    };
    static const afe_reg_t body[] = {
        { 1, 0x07, 0x80 }, { 1, 0x13, 0x00 },
        { 1, 0x01, 0x09 }, { 1, 0x02, 0x09 }, { 1, 0x03, 0x09 }, { 1, 0x04, 0x09 }, { 1, 0x05, 0x09 },
        { 1, 0x22, 0x08 }, { 1, 0x23, 0x10 }, { 1, 0x31, 0x09 }, { 1, 0x47, 0x07 }, { 1, 0x49, 0x00 },
        { 1, 0x44, 0x00 }, { 1, 0x32, 0xF0 }, { 1, 0x94, 0x40 }, { 1, 0x38, 0x18 },
    };
    int rc = nvp_wr_table(d, head, sizeof head / sizeof head[0]);
    if (!rc) rc = nvp_wr(d, 1, 0x06, stage[idx < 4 ? idx : 3]);
    if (!rc) rc = nvp_wr_table(d, body, sizeof body / sizeof body[0]);
    if (rc) return rc;
    nvp_sleep(d, 30);
    return nvp_wr(d, 1, 0x38, 0x08);
}

const afe_driver_t afe_nvp6158 = {
    .chip = AFE_CHIP_NVP6158, .id_bank = 0, .dev_id = 0xA0, .caps = &caps,
    .init = init, .set_inputs = set_inputs,
    .set_port = set_port, .port_rate = nvp_uni_port_rate,
    .detect = detect, .video_loss = nvp_uni_video_loss, .audio_out = audio_out,
};
const afe_driver_t afe_nvp6158_4p = {
    .chip = AFE_CHIP_NVP6158_4P, .id_bank = 0, .dev_id = 0xA1, .caps = &caps_4,
    .init = init, .set_inputs = set_inputs,
    .set_port = set_port, .port_rate = nvp_uni_port_rate,
    .detect = detect, .video_loss = nvp_uni_video_loss, .audio_out = audio_out,
};
