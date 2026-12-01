/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe_nvp1914.c — Nextchip NVP1914: 4 CVBS inputs (NTSC/PAL, 720H/960H),
 * 4 output ports, video encoder (not used here).
 *
 * Written from the NVP1914 datasheet (11.27.2012, rev 0.0); pN is its PDF
 * page. The driver is the 960H family's (afe_nvp19xx.c); here are the
 * chip's tables and limits: the recommended NTSC and PAL settings (9.1,
 * p104; 9.2, p105) and the H960/SH720 differences (9.4, 9.5, p106),
 * generated into afe_nvp_tables.c. Registers it relies on: VIDEO_FORMAT
 * and AUTO in the tables (p65), VPORTx_SEQy, CH_OUT_SELx, VDO_x_EN (bank 1
 * 0xC0-0xCA, p89), VCLKx_SEL (0xCC-0xCF, p90), NOVID (0xD8, p91), H_LOCK
 * (0xEE, p94), Auto_NT (0xEF, p95), DEV_ID 0x81 (bank 1 0xF4, p95). Not
 * run on hardware. */
#include "afe_nvp19xx.h"

static const nvp19_variant_t v = {
    NVP19_TABLE(nvp1914_ntsc), NVP19_TABLE(nvp1914_pal),
    NVP19_TABLE(nvp1914_ntsc_960h), NVP19_TABLE(nvp1914_ntsc_720h),
    NVP19_TABLE(nvp1914_pal_960h), NVP19_TABLE(nvp1914_pal_720h),
    0,
};

static int set_inputs(afe_dev_t *d, const afe_fmt_t *f) { return nvp19_set_inputs(d, &v, f); }

#define B AFE_FMT_BIT
#define SD (B(AFE_FMT_CVBS_NTSC_D1) | B(AFE_FMT_CVBS_PAL_D1) | B(AFE_FMT_CVBS_NTSC_960H) | \
            B(AFE_FMT_CVBS_PAL_960H))
static const afe_caps_t caps = {
    .chip = AFE_CHIP_NVP1914, .name = "NVP1914",
    .inputs = 4, .ports = 4,
    .in_fmts = SD, .detect_fmts = SD,
    .mux_mask = 1 | 2 | 4,      /* 36/72/144 MHz D1 (2.10.1-2.10.3, p18-p20) */
    .one_format = 1,
    .clocks_khz = { 36000, 72000, 144000 },
    .audio_in = 4, .mic_in = 1, .audio_out = 1,
};
#undef SD
#undef B

const afe_driver_t afe_nvp1914 = {
    .chip = AFE_CHIP_NVP1914, .id_bank = 1, .dev_id = 0x81, .caps = &caps,
    .init = nvp19_init, .set_inputs = set_inputs,
    .set_port = nvp19_set_port, .port_rate = nvp19_port_rate,
    .detect = nvp19_detect, .video_loss = nvp19_video_loss,
};
