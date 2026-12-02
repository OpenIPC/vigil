/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe_tp_rk.c — the Techpoint chips whose only driver source is
 * Rockchip's: TP2855 and TP2815 (four channels, MIPI CSI-2 out only) and
 * TP9930 (four channels, BT.1120 out; its ID, 0xFF 0x32, is the TP2832's
 * too).
 *
 * Source: rockchip-linux/kernel develop-5.10 (95a3ad8),
 * drivers/media/i2c/techpoint: techpoint_dev.c check_chip_id() (the IDs,
 * the output each is driven with; the TP2815 runs the TP2855's code),
 * techpoint_tp2855.c tp2855_set_channel_reso() per channel and
 * techpoint_tp9930.c's whole-chip common_setting_148M_* tables, generated
 * into afe_tp_rk_seq.c by scripts/afe/tp_vendor.py. Both set AHD timings
 * ("def ahd config" after the TVI values), so the formats are AHD's.
 *
 * TP2855/TP2815: the chip has no parallel output in that driver; vigil
 * sets the decoders (formats, detection) and no port: there is nothing a
 * HiSilicon DVR SoC (BT.656/BT.1120 capture) can take, and vigil has no
 * MIPI capture. Not run on hardware. */
#include <stddef.h>

#include "afe_nvp.h"

#define SEQ(n) extern const afe_seq_t n[]; extern const unsigned n##_len
SEQ(tp2855_seq_ahd_720p25); SEQ(tp2855_seq_ahd_720p30); SEQ(tp2855_seq_ahd_1080p25); SEQ(tp2855_seq_ahd_1080p30);
SEQ(tp9930_seq_ahd_720p25); SEQ(tp9930_seq_ahd_720p30); SEQ(tp9930_seq_ahd_1080p25); SEQ(tp9930_seq_ahd_1080p30);
#undef SEQ

typedef struct {
    afe_fmt_t fmt;
    const afe_seq_t *seq;
    const unsigned *len;
    int rate;                   /* TP9930: the driver's link_freq_value, kHz */
} row_t;

#define R(c, f, F, r) { AFE_FMT_##F, c##_seq_##f, &c##_seq_##f##_len, r }
static const row_t rows2855[] = {
    R(tp2855, ahd_720p25, AHD_720P25, 0), R(tp2855, ahd_720p30, AHD_720P30, 0),
    R(tp2855, ahd_1080p25, AHD_1080P25, 0), R(tp2855, ahd_1080p30, AHD_1080P30, 0),
};
static const row_t rows9930[] = {
    R(tp9930, ahd_720p25, AHD_720P25, 148500), R(tp9930, ahd_720p30, AHD_720P30, 148500),
    R(tp9930, ahd_1080p25, AHD_1080P25, 297000), R(tp9930, ahd_1080p30, AHD_1080P30, 297000),
};
#undef R

static const row_t *row_of(const row_t *t, unsigned n, afe_fmt_t f)
{
    for (unsigned i = 0; i < n; ++i)
        if (t[i].fmt == f) return &t[i];
    return NULL;
}
#define ROW2855(f) row_of(rows2855, sizeof rows2855 / sizeof rows2855[0], f)
#define ROW9930(f) row_of(rows9930, sizeof rows9930 / sizeof rows9930[0], f)

/* ---- TP2855 / TP2815 ----------------------------------------------------- */

/* The driver's own load is its MIPI set-up (common_setting_*): nothing
 * vigil can use. Each channel is set when its format is. */
static int init2855(afe_dev_t *d)
{
    (void)d;
    return 0;
}

/* A channel's tp2855_set_channel_reso(), written for channel 0: the page
 * is the channel, and the 0xF5 bit SYS_MODE[ch] (1 << ch). */
static int run_chan(afe_dev_t *d, int ch, const row_t *r)
{
    for (unsigned i = 0; i < *r->len; ++i) {
        const afe_seq_t *s = &r->seq[i];
        int rc = s->reg == 0xF5 ? nvp_rmw(d, (uint8_t)ch, 0xF5, (uint8_t)(s->mask << ch), (uint8_t)(s->val << ch))
                                : nvp_wr(d, (uint8_t)ch, s->reg, s->val);
        if (rc) return rc;
    }
    return 0;
}

static int set_inputs2855(afe_dev_t *d, const afe_fmt_t *fmts)
{
    for (int ch = 0; ch < 4; ++ch)
        if (fmts[ch] != AFE_FMT_NONE && !ROW2855(fmts[ch])) return AFE_EUNSUP;
    for (int ch = 0; ch < 4; ++ch) {
        const row_t *r = ROW2855(fmts[ch]);
        int rc;
        if (r && (rc = run_chan(d, ch, r))) return rc;
    }
    return 0;
}

static int no_port(afe_dev_t *d, int port, const afe_port_cfg_t *cfg, int dry)
{
    (void)d, (void)port, (void)cfg, (void)dry;
    return AFE_EUNSUP;          /* MIPI CSI-2 only */
}

static int no_rate(const afe_dev_t *d, const afe_port_cfg_t *cfg)
{
    (void)d, (void)cfg;
    return AFE_EUNSUP;
}

/* ---- status: both ------------------------------------------------------ */

/* INPUT_STATUS_REG 0x01, INPUT_STATUS_MASK 0x80 (no signal); the lock
 * bits are the TP2825B driver's FLAG_HV_LOCKED (0x60), a sibling's. The
 * format: 0x03 [2:0] (tp2855.h/tp9930.h: 0 720P60, 1 720P50, 2 1080P30,
 * 3 1080P25, 4 720P30, 5 720P25, 6 SD), which says the raster, not TVI or
 * AHD: given as the AHD the driver sets, guessed. */
static int detect(afe_dev_t *d, int in, afe_status_t *st)
{
    uint8_t s, cv;
    int rc;
    if ((rc = nvp_rd(d, (uint8_t)in, 0x01, &s))) return rc;
    st->novideo = (s >> 7) & 1;
    st->locked = (s & 0x60) == 0x60;
    if (st->novideo) return 0;
    if ((rc = nvp_rd(d, (uint8_t)in, 0x03, &cv))) return rc;
    static const afe_fmt_t k[8] = { AFE_FMT_NONE, AFE_FMT_NONE, AFE_FMT_AHD_1080P30, AFE_FMT_AHD_1080P25,
                                    AFE_FMT_AHD_720P30, AFE_FMT_AHD_720P25, AFE_FMT_NONE, AFE_FMT_NONE };
    st->fmt = k[cv & 7];
    st->guessed = st->fmt != AFE_FMT_NONE;
    return 0;
}

static int video_loss(afe_dev_t *d, uint32_t *mask)
{
    *mask = 0;
    for (int ch = 0; ch < 4; ++ch) {
        uint8_t s;
        int rc = nvp_rd(d, (uint8_t)ch, 0x01, &s);
        if (rc) return rc;
        if (s & 0x80) *mask |= 1u << ch;
    }
    return 0;
}

/* ---- TP9930 ------------------------------------------------------------
 * The driver's tables set the whole chip, its four channels and its
 * output (0xF1-0xFB: four channels on one BT.1120 bus at the mode's
 * link_freq_value, 148.5 MHz for 720P, 297 MHz for 1080P): one format
 * for all, one port carrying the four in order. */
static int init9930(afe_dev_t *d)
{
    (void)d;
    return 0;                   /* the format's table is the whole set-up */
}

static int set_inputs9930(afe_dev_t *d, const afe_fmt_t *fmts)
{
    int one = nvp_one_format(d, fmts);
    if (one < 0) return one;
    const row_t *r = ROW9930((afe_fmt_t)one);
    if (!r) return AFE_EUNSUP;
    return afe_run_seq(d, r->seq, *r->len);
}

static int rate9930(afe_fmt_t f)
{
    const row_t *r = ROW9930(f);
    return r ? r->rate / 4 : 0;
}

static int port_rate9930(const afe_dev_t *d, const afe_port_cfg_t *cfg)
{
    return nvp_port_rate(d, cfg, rate9930);
}

static int set_port9930(afe_dev_t *d, int port, const afe_port_cfg_t *cfg, int dry)
{
    (void)dry;
    if (port != 0 || cfg->mux != 4 || cfg->half || cfg->phase || cfg->delay >= 0 || cfg->dual_edge) return AFE_EUNSUP;
    for (int s = 0; s < 4; ++s)
        if (cfg->in[s] != s) return AFE_EUNSUP;
    return 0;                   /* the table wrote it */
}

#define B AFE_FMT_BIT
#define AHD (B(AFE_FMT_AHD_720P25) | B(AFE_FMT_AHD_720P30) | B(AFE_FMT_AHD_1080P25) | B(AFE_FMT_AHD_1080P30))
#define CAPS(c, n) { .chip = c, .name = n, .inputs = 4, .ports = 0, .in_fmts = AHD, .detect_fmts = AHD, \
                     .mux_mask = 0 }
static const afe_caps_t caps2855 = CAPS(AFE_CHIP_TP2855, "TP2855");
static const afe_caps_t caps2815 = CAPS(AFE_CHIP_TP2815, "TP2815");
#undef CAPS
static const afe_caps_t caps9930 = {
    .chip = AFE_CHIP_TP9930, .name = "TP9930", .inputs = 4, .ports = 1,
    .in_fmts = AHD, .detect_fmts = AHD, .mux_mask = 4, .one_format = 1,
    .clocks_khz = { 148500, 297000 },
};
#undef AHD
#undef B

/* No picture registers in the source: none offered (an empty table). */
static const afe_pic_reg_t no_pic[AFE_PICS];

#define DRV(c, id, k) { .chip = c, .techpoint = 1, .bank_reg = 0x40, .dev_id = id, .caps = &k, \
                        .init = init2855, .set_inputs = set_inputs2855, .set_port = no_port, \
                        .port_rate = no_rate, .detect = detect, .video_loss = video_loss, .pic = no_pic }
const afe_driver_t afe_tp2855 = DRV(AFE_CHIP_TP2855, 0x55, caps2855);
const afe_driver_t afe_tp2815 = DRV(AFE_CHIP_TP2815, 0x15, caps2815);
#undef DRV
const afe_driver_t afe_tp9930 = {
    .chip = AFE_CHIP_TP9930, .techpoint = 1, .bank_reg = 0x40, .dev_id = 0x32, .caps = &caps9930,
    .init = init9930, .set_inputs = set_inputs9930, .set_port = set_port9930, .port_rate = port_rate9930,
    .detect = detect, .video_loss = video_loss, .pic = no_pic,
};
