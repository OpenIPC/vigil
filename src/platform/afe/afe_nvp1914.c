/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe_nvp1914.c — Nextchip NVP1914: 4 CVBS inputs (NTSC/PAL, 720H/960H),
 * 4 output ports, video encoder (not used here).
 *
 * Written from the NVP1914 datasheet (11.27.2012, rev 0.0); pN is its PDF
 * page. The driver is the 960H family's (afe_nvp19xx.c), with the mode
 * set-ups of Grain Media's GM8136 SDK driver (nvp1914_lib.c); the
 * datasheet's recommended settings (9.1, 9.2, 9.4, 9.5, p104-p106) are
 * what they were checked against. Registers it relies on: VPORTx_SEQy, CH_OUT_SELx, VDO_x_EN (bank 1
 * 0xC0-0xCA, p89), VCLKx_SEL (0xCC-0xCF, p90), NOVID (0xD8, p91), H_LOCK
 * (0xEE, p94), Auto_NT (0xEF, p95), DEV_ID 0x81 (bank 1 0xF4, p95). Not
 * run on hardware. */
#include "afe_nvp19xx.h"

/* The GM8136 SDK's modes, with its "reversion2" fix: DEV_ID 0x81 is the
 * NVP1914 R2 (the R0/R1 report 0x80, the NVP1918's; Hi3521 SDK
 * nvp1918.h: identified as afe_nvp1918's four-input caps). */
static const nvp19_variant_t v = NVP19_VARIANT(nvp1914);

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
/* The NVP1114B (REV_ID bit 6): 720H only, as the NVP1118B
 * (afe_nvp1918.c, caps_1118). */
static const afe_caps_t caps_1114 = {
    .chip = AFE_CHIP_NVP1914, .name = "NVP1114",
    .inputs = 4, .ports = 4,
    .in_fmts = B(AFE_FMT_CVBS_NTSC_D1) | B(AFE_FMT_CVBS_PAL_D1),
    .detect_fmts = B(AFE_FMT_CVBS_NTSC_D1) | B(AFE_FMT_CVBS_PAL_D1),
    .mux_mask = 1 | 2 | 4,
    .one_format = 1,
    .clocks_khz = { 36000, 72000, 144000 },
    .audio_in = 4, .mic_in = 1, .audio_out = 1,
};

static const afe_caps_t *rev_caps_1914(uint8_t rev, const afe_caps_t *c) { return rev & 0x40 ? &caps_1114 : c; }
#undef SD
#undef B

/* REV_ID bit 6: the NVP1114B (afe_nvp1918.c, nvp11xx_rev_name). */
static const char *rev_name_1914(uint8_t rev) { return nvp11xx_rev_name(rev, "NVP1114"); }

const afe_driver_t afe_nvp1914 = {
    .chip = AFE_CHIP_NVP1914, .id_bank = 1, .dev_id = 0x81, .caps = &caps,
    .rev_name = rev_name_1914, .rev_caps = rev_caps_1914,
    .init = nvp19_init, .set_inputs = set_inputs,
    .set_port = nvp19_set_port, .port_rate = nvp19_port_rate,
    .detect = nvp19_detect, .video_loss = nvp19_video_loss,
};
