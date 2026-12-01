/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe_nvp6158.c — Nextchip NVP6158C, 4-channel "Universal RX" (CVBS, AHD
 * up to 5M and 8M 7.5P), 2 output ports.
 *
 * Written from the NVP6158C datasheet (2017.08.22, rev 0.0); pN below is
 * its PDF page. That datasheet documents identification, status and the
 * output ports, in the NVP6134C's layout at the same addresses, so those
 * are the shared nvp_uni_* code. It does not document format setup: its
 * register map lists SD_MD/AHD_MD at bank 0 0x81-0x84 and EACH_REG_SET at
 * 0x80 (p38) without describing them, has no input-format table, and
 * calls banks 5-13 not for users (p47), pointing to a Guide Note it does
 * not include (p82). So:
 *
 * - VIDEO_FORMAT/AUTO (0x08-0x0B) is written with the values p48 gives;
 * - SD_MD/AHD_MD are written with the NVP6134C's codes (its p60/p87):
 *   same register, same fields in both maps, codes unverified here;
 * - nothing else: no SPL_MD (0x85-0x88 is not in this map), no clock or
 *   subcarrier setting (banks 1 0x84/0x8C and 9 are undocumented here);
 * - detection reads the NVP6134C's classifier (bank 5+ch 0xF0, its p88),
 *   in banks this datasheet does not describe: reported as guessed.
 *
 * Every format is therefore marked partial. Not run on hardware. */
#include <stddef.h>

#include "afe_nvp.h"

typedef struct {
    afe_fmt_t fmt;
    uint8_t vfmt;       /* 0x08+ch (p48): SD_NT 0xA0, SD_PAL 0xDD, others 0x00 */
    uint8_t md;         /* 0x81+ch: the NVP6134C's SD_MD/AHD_MD codes */
} fmt_row_t;

static const fmt_row_t rows[] = {
    { AFE_FMT_CVBS_NTSC_960H, 0xA0, 0xC0 },
    { AFE_FMT_CVBS_PAL_960H,  0xDD, 0xD0 },
    { AFE_FMT_AHD_720P30,     0x00, 0x0A },
    { AFE_FMT_AHD_720P25,     0x00, 0x0B },
    { AFE_FMT_AHD_1080P30,    0x00, 0x02 },
    { AFE_FMT_AHD_1080P25,    0x00, 0x03 },
};

static int set_inputs(afe_dev_t *d, const afe_fmt_t *fmts)
{
    for (int ch = 0; ch < 4; ++ch) {
        if (fmts[ch] == AFE_FMT_NONE) continue;
        const fmt_row_t *r = NULL;
        for (unsigned i = 0; i < sizeof rows / sizeof rows[0]; ++i)
            if (rows[i].fmt == fmts[ch]) r = &rows[i];
        if (!r) return AFE_EUNSUP;
        int rc;
        if ((rc = nvp_wr(d, 0, (uint8_t)(0x08 + ch), r->vfmt)) ||
            (rc = nvp_wr(d, 0, (uint8_t)(0x81 + ch), r->md)))
            return rc;
    }
    return 0;
}

static int detect(afe_dev_t *d, int in, afe_status_t *st)
{
    int rc = nvp_uni_detect(d, in, st);
    if (!rc && !st->novideo) st->guessed = 1;
    return rc;
}

#define B AFE_FMT_BIT
#define FMTS (B(AFE_FMT_CVBS_NTSC_960H) | B(AFE_FMT_CVBS_PAL_960H) | B(AFE_FMT_AHD_720P25) | \
              B(AFE_FMT_AHD_720P30) | B(AFE_FMT_AHD_1080P25) | B(AFE_FMT_AHD_1080P30))
/* The features (p3) list 1M-2M at 25/30P, 3M18, 4M15, 5M12.5 and 8M7.5,
 * no 720P50/60; 3M and up need SPL_MD, which this map does not have. */
static const afe_caps_t caps = {
    .chip = AFE_CHIP_NVP6158, .name = "NVP6158C",
    .inputs = 4, .ports = 2,
    .in_fmts = FMTS,
    .partial_fmts = FMTS,
    .detect_fmts = FMTS,
    .mux_mask = 1 | 2 | 4,      /* Tables 2.3-2.5 (p18-p20) */
    .half_width = 1,
    .clocks_khz = { 37125, 74250, 148500, 297000 },   /* p75, p22 */
    .audio_in = 4, .mic_in = 1, .audio_out = 1,
};
#undef FMTS
#undef B

/* DEV_ID 0xA0, REV_ID 0x00 (p61). */
const afe_driver_t afe_nvp6158 = {
    .chip = AFE_CHIP_NVP6158, .id_bank = 0, .dev_id = 0xA0, .caps = &caps,
    .init = nvp_uni_init, .set_inputs = set_inputs,
    .set_port = nvp_uni_set_port, .port_rate = nvp_uni_port_rate,
    .detect = detect, .video_loss = nvp_uni_video_loss,
};
