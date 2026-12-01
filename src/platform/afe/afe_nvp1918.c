/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe_nvp1918.c — Nextchip NVP1918 and NVP1918C: 8 CVBS inputs (NTSC/PAL,
 * 720H/960H). The NVP1918 has 4 output ports and a video encoder, the
 * NVP1918C 2 ports and no encoder; the decoder registers they share with
 * the NVP1914 are driven by afe_nvp19xx.c.
 *
 * NVP1918: datasheet 04.23.2012 rev 0.0. Recommended NTSC/PAL settings
 * 9.1/9.2 (p116-p118), H960/SH720 differences 9.4/9.5 (p118-p119);
 * VIDEO_FORMAT_5-8 at bank 0 0x88-0x8B (p72); VPORTx_SEQy (values 0-7 for
 * the eight channels), CH_OUT_SELx, VDO_x_EN (bank 1 0xC0-0xCA, p99);
 * VCLKx_SEL (p100); NOVID_01-08 (0xD8, p101); H_LOCK (0xEE), Auto_NT
 * 01-04/05-08 (0xEF/0xF0, p105); DEV_ID 0x80 (bank 1 0xF4, p106).
 * Section 2.10.3 (p20) names the 4-channel D1 mode 108 MHz, but its
 * CH_OUT_SEL code 8 says 144 MHz (p99) and VCLKx_SEL has no 108 MHz step:
 * 144 it is.
 *
 * NVP1918C: datasheet 01.06.2014 rev 0.0. Recommended NTSC/PAL settings
 * 8.1/8.2 (p105-p108, banks 0-4), H960/SH720 differences 8.4 (p108, one
 * table for both standards); VPORT1-2_SEQ, CH_OUT_SEL1-2, VDO_1-2_EN
 * (p90), VCLK1/2_SEL [6:4] (p91), NOVID (0xD8, p91), H_LOCK (0xEE, p95),
 * AUTO_NT (0xEF/0xF0, p95), DEV_ID 0x82 (p96).
 *
 * Neither has run on hardware. */
#include "afe_nvp19xx.h"

/* The NVP1918's difference tables give bank 0 registers for channels 1-4
 * only (0x18/0x19, 0x30-0x33, 0x58-0x5B, p118). Its recommended tables
 * repeat bank 0 0x00-0x7F at 0x80-0xFF for channels 5-8 (p116), and the
 * NVP1918C's difference table writes the same rows as "0x10 / 0x90"
 * (p108): so channels 5-8 get the same values 0x80 higher. Inferred, so
 * D1 is marked partial. */
static const nvp19_variant_t v1918 = {
    NVP19_TABLE(nvp1918_ntsc), NVP19_TABLE(nvp1918_pal),
    NVP19_TABLE(nvp1918_ntsc_960h), NVP19_TABLE(nvp1918_ntsc_720h),
    NVP19_TABLE(nvp1918_pal_960h), NVP19_TABLE(nvp1918_pal_720h),
    1,
};

static const nvp19_variant_t v1918c = {
    NVP19_TABLE(nvp1918c_ntsc), NVP19_TABLE(nvp1918c_pal),
    NVP19_TABLE(nvp1918c_960h), NVP19_TABLE(nvp1918c_720h),
    NVP19_TABLE(nvp1918c_960h), NVP19_TABLE(nvp1918c_720h),
    0,
};

static int set_inputs_1918(afe_dev_t *d, const afe_fmt_t *f) { return nvp19_set_inputs(d, &v1918, f); }
static int set_inputs_1918c(afe_dev_t *d, const afe_fmt_t *f) { return nvp19_set_inputs(d, &v1918c, f); }

#define B AFE_FMT_BIT
#define D1 (B(AFE_FMT_CVBS_NTSC_D1) | B(AFE_FMT_CVBS_PAL_D1))
#define SD (D1 | B(AFE_FMT_CVBS_NTSC_960H) | B(AFE_FMT_CVBS_PAL_960H))
static const afe_caps_t caps_1918 = {
    .chip = AFE_CHIP_NVP1918, .name = "NVP1918",
    .inputs = 8, .ports = 4,
    .in_fmts = SD, .partial_fmts = D1, .detect_fmts = SD,
    .mux_mask = 1 | 2 | 4,
    .one_format = 1,
    .clocks_khz = { 36000, 72000, 144000 },
    .audio_in = 8, .mic_in = 2, .audio_out = 1,
};

static const afe_caps_t caps_1918c = {
    .chip = AFE_CHIP_NVP1918C, .name = "NVP1918C",
    .inputs = 8, .ports = 2,
    .in_fmts = SD, .detect_fmts = SD,
    .mux_mask = 1 | 2 | 4,
    .one_format = 1,
    .clocks_khz = { 36000, 72000, 144000 },
    .audio_in = 8, .mic_in = 1, .audio_out = 1,
};
#undef SD
#undef D1
#undef B

const afe_driver_t afe_nvp1918 = {
    .chip = AFE_CHIP_NVP1918, .id_bank = 1, .dev_id = 0x80, .caps = &caps_1918,
    .init = nvp19_init, .set_inputs = set_inputs_1918,
    .set_port = nvp19_set_port, .port_rate = nvp19_port_rate,
    .detect = nvp19_detect, .video_loss = nvp19_video_loss,
};

const afe_driver_t afe_nvp1918c = {
    .chip = AFE_CHIP_NVP1918C, .id_bank = 1, .dev_id = 0x82, .caps = &caps_1918c,
    .init = nvp19_init, .set_inputs = set_inputs_1918c,
    .set_port = nvp19_set_port, .port_rate = nvp19_port_rate,
    .detect = nvp19_detect, .video_loss = nvp19_video_loss,
};
