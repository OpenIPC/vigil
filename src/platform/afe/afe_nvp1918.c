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
 * Section 2.10.3 (p20) names the 4-channel D1 mode 108 MHz: that is
 * true D1 (27 MHz per channel) on a 108 MHz PLL, which JUAN's DVR code
 * runs; the GM and HiSilicon drivers run SH720 at 144 MHz instead, as
 * here.
 *
 * NVP1918C: datasheet 01.06.2014 rev 0.0. Recommended NTSC/PAL settings
 * 8.1/8.2 (p105-p108, banks 0-4), H960/SH720 differences 8.4 (p108, one
 * table for both standards); VPORT1-2_SEQ, CH_OUT_SEL1-2, VDO_1-2_EN
 * (p90), VCLK1/2_SEL [6:4] (p91), NOVID (0xD8, p91), H_LOCK (0xEE, p95),
 * AUTO_NT (0xEF/0xF0, p95), DEV_ID 0x82 (p96).
 *
 * The mode set-ups are the GM8136 SDK driver's (afe_nvp19xx.c). Neither
 * chip has run on hardware with this driver. */
#include "afe_nvp19xx.h"

/* The vendor's modes (afe_nvp19xx.c): its 720H is SH720, 720 pixels at
 * 36 MHz per channel, on channels 5-8 as on 1-4 (bank 0 registers 0x80
 * higher, bank 3 0x89-0x8F like 0x81-0x87). */
static const nvp19_variant_t v1918 = NVP19_VARIANT(nvp1918);
static const nvp19_variant_t v1918c = NVP19_VARIANT(nvp1918c);

static int set_inputs_1918(afe_dev_t *d, const afe_fmt_t *f) { return nvp19_set_inputs(d, &v1918, f); }
static int set_inputs_1918c(afe_dev_t *d, const afe_fmt_t *f) { return nvp19_set_inputs(d, &v1918c, f); }

#define B AFE_FMT_BIT
#define D1 (B(AFE_FMT_CVBS_NTSC_D1) | B(AFE_FMT_CVBS_PAL_D1))
#define SD (D1 | B(AFE_FMT_CVBS_NTSC_960H) | B(AFE_FMT_CVBS_PAL_960H))
static const afe_caps_t caps_1918 = {
    .chip = AFE_CHIP_NVP1918, .name = "NVP1918",
    .inputs = 8, .ports = 4,
    .in_fmts = SD, .detect_fmts = SD,
    .mux_mask = 1 | 2 | 4,
    .one_format = 1,
    .clocks_khz = { 36000, 72000, 144000 },
    .audio_in = 8, .mic_in = 2, .audio_out = 1,
};

/* DEV_ID 0x80 as identified: an NVP1918 or an NVP1914 R0/R1, which
 * report the same DEV_ID and REV_ID (Hi3521 SDK nvp1918.h; its driver
 * drives both alike, so the NVP1918's tables are right for both). No
 * register either datasheet lists tells them apart, so only the four
 * inputs both have are counted: four that do not exist would be offered
 * by the Mode page and set up, scanned and shown as lost. */
static const afe_caps_t caps_1918_4 = {
    .chip = AFE_CHIP_NVP1918, .name = "NVP1918/NVP1914",
    .inputs = 4, .ports = 4,
    .in_fmts = SD, .detect_fmts = SD,
    .mux_mask = 1 | 2 | 4,
    .one_format = 1,
    .clocks_khz = { 36000, 72000, 144000 },
    .audio_in = 4, .mic_in = 1, .audio_out = 1,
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
/* The NVP1118B (REV_ID bit 6): 720H only. HiSilicon's Hi3521 SDK driver
 * (nvp1918_ver0.6.0, nvp1918_drv.c vdec_module_init) built for it
 * (-DNVP1118B) runs nvp1918_720h_nt() and no 960H mode. */
static const afe_caps_t caps_1118 = {
    .chip = AFE_CHIP_NVP1918, .name = "NVP1118",
    .inputs = 8, .ports = 4,
    .in_fmts = D1, .detect_fmts = D1,
    .mux_mask = 1 | 2 | 4,
    .one_format = 1,
    .clocks_khz = { 36000, 72000, 144000 },
    .audio_in = 8, .mic_in = 2, .audio_out = 1,
};

static const afe_caps_t caps_1118_4 = {
    .chip = AFE_CHIP_NVP1918, .name = "NVP1118",
    .inputs = 4, .ports = 4,
    .in_fmts = D1, .detect_fmts = D1,
    .mux_mask = 1 | 2 | 4,
    .one_format = 1,
    .clocks_khz = { 36000, 72000, 144000 },
    .audio_in = 4, .mic_in = 1, .audio_out = 1,
};

static const afe_caps_t *rev_caps_1918(uint8_t rev, const afe_caps_t *c)
{
    if (!(rev & 0x40)) return c;
    return c->inputs == 8 ? &caps_1118 : &caps_1118_4;
}
#undef SD
#undef D1
#undef B

/* Xiongmai's Sofia (AHB7008T-MH-V2, V4.03.R11, PrintFvideoType) names the
 * chips at DEV_ID 0x80 by REV_ID: 0x00 "NVP1918/4_R0", 0x40 "NVP1118/4_R0",
 * 0x80 "NVP1918/4_R1_R2", 0xC0 "NVP1118/4_R1_R2"; at 0x81, 0x00
 * "NVP1914_R2" and 0x40 "NVP1114_R2". REV bit 6 is the NVP1118B/NVP1114B,
 * which Nextchip sells as pin-compatible with the NVP1914 (asmag product
 * listing "NVP1914/NVP1118B/NVP1114B All device is pin compatible"); Sofia
 * drives them with the same code, the type only printed. Here too: the
 * name follows the revision, the set-up stays the NVP1918's/NVP1914's. */
const char *nvp11xx_rev_name(uint8_t rev, const char *v11)
{
    return rev & 0x40 ? v11 : (const char *)0;
}

static const char *rev_name_1918(uint8_t rev) { return nvp11xx_rev_name(rev, "NVP1118"); }

const afe_driver_t afe_nvp1918 = {
    .chip = AFE_CHIP_NVP1918, .id_bank = 1, .dev_id = 0x80, .caps = &caps_1918, .caps_probe = &caps_1918_4,
    .rev_name = rev_name_1918, .rev_caps = rev_caps_1918,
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
