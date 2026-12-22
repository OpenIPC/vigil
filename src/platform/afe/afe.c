/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe.c — formats, chip identification, and the calls into the drivers. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "afe_nvp.h"

#define CVBS(id_, nm, lb, w_, h_, n, dn, self) \
    { id_, nm, lb, w_, h_, n, dn, AFE_SIG_CVBS, 1, self }
#define AHD(id_, nm, lb, w_, h_, n, dn, full_) \
    { id_, nm, lb, w_, h_, n, dn, AFE_SIG_AHD, 0, full_ }
#define HD(sig, id_, nm, lb, w_, h_, n, self) \
    { id_, nm, lb, w_, h_, n, 1, sig, 0, self }

/* NTSC runs at 30000/1001; the AHD rates are whole (NVP6134C Table 2.1,
 * p12, lists 30 Hz against NTSC's 59.94). */
static const afe_fmt_info_t fmt_info[AFE_FMT_COUNT] = {
    [AFE_FMT_NONE] = { "none", "-", "No video", 0, 0, 0, 1, AFE_SIG_NONE, 0, AFE_FMT_NONE },
    [AFE_FMT_CVBS_NTSC_D1] = CVBS("cvbs_ntsc_d1", "D1", "CVBS NTSC D1", 720, 480, 30000, 1001, AFE_FMT_CVBS_NTSC_D1),
    [AFE_FMT_CVBS_PAL_D1] = CVBS("cvbs_pal_d1", "D1", "CVBS PAL D1", 720, 576, 25, 1, AFE_FMT_CVBS_PAL_D1),
    [AFE_FMT_CVBS_NTSC_960H] = CVBS("cvbs_ntsc_960h", "960H", "CVBS NTSC 960H", 960, 480, 30000, 1001, AFE_FMT_CVBS_NTSC_960H),
    [AFE_FMT_CVBS_PAL_960H] = CVBS("cvbs_pal_960h", "960H", "CVBS PAL 960H", 960, 576, 25, 1, AFE_FMT_CVBS_PAL_960H),
    [AFE_FMT_AHD_720P25] = AHD("ahd_720p25", "720P", "AHD 720P25", 1280, 720, 25, 1, AFE_FMT_AHD_720P25),
    [AFE_FMT_AHD_720P30] = AHD("ahd_720p30", "720P", "AHD 720P30", 1280, 720, 30, 1, AFE_FMT_AHD_720P30),
    [AFE_FMT_AHD_720P50] = AHD("ahd_720p50", "720P", "AHD 720P50", 1280, 720, 50, 1, AFE_FMT_AHD_720P50),
    [AFE_FMT_AHD_720P60] = AHD("ahd_720p60", "720P", "AHD 720P60", 1280, 720, 60, 1, AFE_FMT_AHD_720P60),
    [AFE_FMT_AHD_1080P25] = AHD("ahd_1080p25", "1080P", "AHD 1080P25", 1920, 1080, 25, 1, AFE_FMT_AHD_1080P25),
    [AFE_FMT_AHD_1080P30] = AHD("ahd_1080p30", "1080P", "AHD 1080P30", 1920, 1080, 30, 1, AFE_FMT_AHD_1080P30),
    [AFE_FMT_AHD_3M18] = AHD("ahd_3m18", "3MP", "AHD 3M18", 2048, 1536, 18, 1, AFE_FMT_AHD_3M18),
    [AFE_FMT_AHD_4M15] = AHD("ahd_4m15", "4MP", "AHD 4M15", 2560, 1440, 15, 1, AFE_FMT_AHD_4M15),
    [AFE_FMT_AHD_5M12] = AHD("ahd_5m12", "5MP", "AHD 5M12.5", 2592, 1944, 25, 2, AFE_FMT_AHD_5M12),
    [AFE_FMT_AHD_720N25] = AHD("ahd_720n25", "720N", "AHD 720N25", 640, 720, 25, 1, AFE_FMT_AHD_720P25),
    [AFE_FMT_AHD_720N30] = AHD("ahd_720n30", "720N", "AHD 720N30", 640, 720, 30, 1, AFE_FMT_AHD_720P30),
    [AFE_FMT_AHD_1080N25] = AHD("ahd_1080n25", "1080N", "AHD 1080N25", 960, 1080, 25, 1, AFE_FMT_AHD_1080P25),
    [AFE_FMT_AHD_1080N30] = AHD("ahd_1080n30", "1080N", "AHD 1080N30", 960, 1080, 30, 1, AFE_FMT_AHD_1080P30),
    [AFE_FMT_AHD_8M7] = AHD("ahd_8m7", "8MP", "AHD 8M7.5", 3840, 2160, 15, 2, AFE_FMT_AHD_8M7),
    [AFE_FMT_TVI_720P25] = HD(AFE_SIG_TVI, "tvi_720p25", "720P", "TVI 720P25", 1280, 720, 25, AFE_FMT_TVI_720P25),
    [AFE_FMT_TVI_720P30] = HD(AFE_SIG_TVI, "tvi_720p30", "720P", "TVI 720P30", 1280, 720, 30, AFE_FMT_TVI_720P30),
    [AFE_FMT_TVI_1080P25] = HD(AFE_SIG_TVI, "tvi_1080p25", "1080P", "TVI 1080P25", 1920, 1080, 25, AFE_FMT_TVI_1080P25),
    [AFE_FMT_TVI_1080P30] = HD(AFE_SIG_TVI, "tvi_1080p30", "1080P", "TVI 1080P30", 1920, 1080, 30, AFE_FMT_TVI_1080P30),
    [AFE_FMT_CVI_720P25] = HD(AFE_SIG_CVI, "cvi_720p25", "720P", "CVI 720P25", 1280, 720, 25, AFE_FMT_CVI_720P25),
    [AFE_FMT_CVI_720P30] = HD(AFE_SIG_CVI, "cvi_720p30", "720P", "CVI 720P30", 1280, 720, 30, AFE_FMT_CVI_720P30),
    [AFE_FMT_CVI_1080P25] = HD(AFE_SIG_CVI, "cvi_1080p25", "1080P", "CVI 1080P25", 1920, 1080, 25, AFE_FMT_CVI_1080P25),
    [AFE_FMT_CVI_1080P30] = HD(AFE_SIG_CVI, "cvi_1080p30", "1080P", "CVI 1080P30", 1920, 1080, 30, AFE_FMT_CVI_1080P30),
    /* Techpoint: the TP2825B driver's tp2825B.h names their sizes and rates. */
#define TP(sig, id_, nm, lb, w_, h_, n, dn, self) { id_, nm, lb, w_, h_, n, dn, sig, 0, self }
    [AFE_FMT_TVI_720P50] = HD(AFE_SIG_TVI, "tvi_720p50", "720P", "TVI 720P50", 1280, 720, 50, AFE_FMT_TVI_720P50),
    [AFE_FMT_TVI_720P60] = HD(AFE_SIG_TVI, "tvi_720p60", "720P", "TVI 720P60", 1280, 720, 60, AFE_FMT_TVI_720P60),
    [AFE_FMT_TVI_3M18] = TP(AFE_SIG_TVI, "tvi_3m18", "3MP", "TVI 3M18.75", 2048, 1536, 75, 4, AFE_FMT_TVI_3M18),
    [AFE_FMT_TVI_4M15] = TP(AFE_SIG_TVI, "tvi_4m15", "4MP", "TVI 4M15", 2688, 1520, 15, 1, AFE_FMT_TVI_4M15),
    [AFE_FMT_TVI_5M12] = TP(AFE_SIG_TVI, "tvi_5m12", "5MP", "TVI 5M12.5", 2592, 1944, 25, 2, AFE_FMT_TVI_5M12),
    [AFE_FMT_TVI_4M25] = HD(AFE_SIG_TVI, "tvi_4m25", "4MP", "TVI 4M25", 2560, 1440, 25, AFE_FMT_TVI_4M25),
    [AFE_FMT_TVI_4M30] = HD(AFE_SIG_TVI, "tvi_4m30", "4MP", "TVI 4M30", 2560, 1440, 30, AFE_FMT_TVI_4M30),
    [AFE_FMT_TVI_5M20] = HD(AFE_SIG_TVI, "tvi_5m20", "5MP", "TVI 5M20", 2592, 1944, 20, AFE_FMT_TVI_5M20),
    [AFE_FMT_TVI_8M15] = HD(AFE_SIG_TVI, "tvi_8m15", "8MP", "TVI 8M15", 3840, 2160, 15, AFE_FMT_TVI_8M15),
    /* Nextchip (NVP6168, NVP6188, Jaguar1) */
    [AFE_FMT_AHD_1080P50] = AHD("ahd_1080p50", "1080P", "AHD 1080P50", 1920, 1080, 50, 1, AFE_FMT_AHD_1080P50),
    [AFE_FMT_AHD_1080P60] = AHD("ahd_1080p60", "1080P", "AHD 1080P60", 1920, 1080, 60, 1, AFE_FMT_AHD_1080P60),
    [AFE_FMT_AHD_960P25] = AHD("ahd_960p25", "960P", "AHD 960P25", 1280, 960, 25, 1, AFE_FMT_AHD_960P25),
    [AFE_FMT_AHD_960P30] = AHD("ahd_960p30", "960P", "AHD 960P30", 1280, 960, 30, 1, AFE_FMT_AHD_960P30),
    [AFE_FMT_AHD_3M25] = AHD("ahd_3m25", "3MP", "AHD 3M25", 2048, 1536, 25, 1, AFE_FMT_AHD_3M25),
    [AFE_FMT_AHD_3M30] = AHD("ahd_3m30", "3MP", "AHD 3M30", 2048, 1536, 30, 1, AFE_FMT_AHD_3M30),
    [AFE_FMT_AHD_4M25] = AHD("ahd_4m25", "4MP", "AHD 4M25", 2560, 1440, 25, 1, AFE_FMT_AHD_4M25),
    [AFE_FMT_AHD_4M30] = AHD("ahd_4m30", "4MP", "AHD 4M30", 2560, 1440, 30, 1, AFE_FMT_AHD_4M30),
    [AFE_FMT_AHD_5M20] = AHD("ahd_5m20", "5MP", "AHD 5M20", 2592, 1944, 20, 1, AFE_FMT_AHD_5M20),
    [AFE_FMT_AHD_8M12] = AHD("ahd_8m12", "8MP", "AHD 8M12.5", 3840, 2160, 25, 2, AFE_FMT_AHD_8M12),
    [AFE_FMT_AHD_8M15] = AHD("ahd_8m15", "8MP", "AHD 8M15", 3840, 2160, 15, 1, AFE_FMT_AHD_8M15),
    [AFE_FMT_CVI_4M25] = HD(AFE_SIG_CVI, "cvi_4m25", "4MP", "CVI 4M25", 2560, 1440, 25, AFE_FMT_CVI_4M25),
    [AFE_FMT_CVI_4M30] = HD(AFE_SIG_CVI, "cvi_4m30", "4MP", "CVI 4M30", 2560, 1440, 30, AFE_FMT_CVI_4M30),
    [AFE_FMT_CVI_5M20] = HD(AFE_SIG_CVI, "cvi_5m20", "5MP", "CVI 5M20", 2592, 1944, 20, AFE_FMT_CVI_5M20),
    [AFE_FMT_CVI_8M12] = TP(AFE_SIG_CVI, "cvi_8m12", "8MP", "CVI 8M12.5", 3840, 2160, 25, 2, AFE_FMT_CVI_8M12),
    [AFE_FMT_CVI_8M15] = HD(AFE_SIG_CVI, "cvi_8m15", "8MP", "CVI 8M15", 3840, 2160, 15, AFE_FMT_CVI_8M15),
#undef TP
    /* the NVP6158/6168 driver's SD_H960_2EX_Btype: its own label, its
     * picture the plain 960H's */
    [AFE_FMT_CVBS_NTSC_960H_4X] = { "cvbs_ntsc_960h_4x", "960H", "CVBS NTSC 960H", 960, 480, 30000, 1001,
                                    AFE_SIG_CVBS, 1, AFE_FMT_CVBS_NTSC_960H_4X, 4 },
    [AFE_FMT_CVBS_PAL_960H_4X] = { "cvbs_pal_960h_4x", "960H", "CVBS PAL 960H", 960, 576, 25, 1,
                                   AFE_SIG_CVBS, 1, AFE_FMT_CVBS_PAL_960H_4X, 4 },
    [AFE_FMT_AHD_1080P12] = AHD("ahd_1080p12", "1080P", "AHD 1080P12.5", 1920, 1080, 25, 2, AFE_FMT_AHD_1080P12),
    [AFE_FMT_AHD_1080P15] = AHD("ahd_1080p15", "1080P", "AHD 1080P15", 1920, 1080, 15, 1, AFE_FMT_AHD_1080P15),
    [AFE_FMT_AHD_3MN18] = AHD("ahd_3mn18", "3M-N", "AHD 3M-N18", 1024, 1536, 18, 1, AFE_FMT_AHD_3M18),
    [AFE_FMT_AHD_4MN15] = AHD("ahd_4mn15", "4M-N", "AHD 4M-N15", 1280, 1440, 15, 1, AFE_FMT_AHD_4M15),
    [AFE_FMT_AHD_5MN12] = AHD("ahd_5mn12", "5M-N", "AHD 5M-N12.5", 1296, 1944, 25, 2, AFE_FMT_AHD_5M12),
};
_Static_assert(AFE_FMT_COUNT <= 64, "afe_caps_t's format masks are 64 bits");

const afe_fmt_info_t *afe_fmt_info(afe_fmt_t f)
{
    if ((unsigned)f >= AFE_FMT_COUNT) f = AFE_FMT_NONE;
    return &fmt_info[f];
}

afe_fmt_t afe_fmt_by_id(const char *id)
{
    for (int f = 0; id && f < AFE_FMT_COUNT; ++f)
        if (!strcmp(fmt_info[f].id, id)) return (afe_fmt_t)f;
    return AFE_FMT_NONE;
}

afe_fmt_t afe_fmt_half(afe_fmt_t in)
{
    switch (in) {
    case AFE_FMT_AHD_720P25: return AFE_FMT_AHD_720N25;
    case AFE_FMT_AHD_720P30: return AFE_FMT_AHD_720N30;
    case AFE_FMT_AHD_1080P25: return AFE_FMT_AHD_1080N25;
    case AFE_FMT_AHD_1080P30: return AFE_FMT_AHD_1080N30;
    case AFE_FMT_AHD_3M18: return AFE_FMT_AHD_3MN18;
    case AFE_FMT_AHD_4M15: return AFE_FMT_AHD_4MN15;
    case AFE_FMT_AHD_5M12: return AFE_FMT_AHD_5MN12;
    default: return AFE_FMT_NONE;
    }
}

afe_fmt_t afe_fmt_rate_twin(afe_fmt_t f, int *nrt)
{
    static const afe_fmt_t k[][2] = {
        { AFE_FMT_AHD_1080P25, AFE_FMT_AHD_1080P12 }, { AFE_FMT_AHD_1080P30, AFE_FMT_AHD_1080P15 },
        { AFE_FMT_AHD_3M25, AFE_FMT_AHD_3M18 },       { AFE_FMT_AHD_3M30, AFE_FMT_AHD_3M18 },
        { AFE_FMT_AHD_4M25, AFE_FMT_AHD_4M15 },       { AFE_FMT_AHD_4M30, AFE_FMT_AHD_4M15 },
        { AFE_FMT_AHD_5M20, AFE_FMT_AHD_5M12 },
    };
    for (size_t i = 0; i < sizeof k / sizeof k[0]; ++i)
        for (int j = 0; j < 2; ++j)
            if (k[i][j] == f) {
                if (nrt) *nrt = !j;
                return k[i][!j];
            }
    return AFE_FMT_NONE;
}

afe_fmt_t afe_fmt_wide(afe_fmt_t in)
{
    const afe_fmt_info_t *i = afe_fmt_info(in);
    for (int f = 1; in != AFE_FMT_NONE && f < AFE_FMT_COUNT; ++f) {
        const afe_fmt_info_t *o = &fmt_info[f];
        if (o->ovs > 1 && o->signal == i->signal && o->w == i->w && o->h == i->h && o->fps_num == i->fps_num &&
            o->fps_den == i->fps_den && o->interlaced == i->interlaced && i->ovs <= 1)
            return (afe_fmt_t)f;
    }
    return AFE_FMT_NONE;
}

const char *afe_strerror(int err)
{
    switch (err) {
    case 0: return "ok";
    case AFE_EIO: return "I2C transfer failed";
    case AFE_EINVAL: return "invalid argument";
    case AFE_EUNSUP: return "not supported by the chip";
    case AFE_ECOMBO: return "combination not supported by the chip";
    default: return "unknown error";
    }
}

/* ---- register access ---------------------------------------------------- */

/* The bank (page) select register: 0xFF on Nextchip's chips, Techpoint's
 * 0x40. During identification there is no driver yet: Nextchip's. */
static uint8_t bank_reg(const afe_dev_t *d)
{
    return d->drv && d->drv->bank_reg ? d->drv->bank_reg : NVP_BANK_SEL;
}

int nvp_wr(afe_dev_t *d, uint8_t bank, uint8_t reg, uint8_t val)
{
    afe_bus_t *b = d->bus;
    if (d->drv && d->drv->flat) bank = 0, d->bank = 0;     /* nothing to select */
    if (d->bank != bank) {
        if (b->ops->write(b->ctx, d->addr, bank_reg(d), bank) < 0) {
            d->bank = -1;
            return AFE_EIO;
        }
        d->bank = bank;
    }
    return b->ops->write(b->ctx, d->addr, reg, val) < 0 ? AFE_EIO : 0;
}

int nvp_rd(afe_dev_t *d, uint8_t bank, uint8_t reg, uint8_t *val)
{
    afe_bus_t *b = d->bus;
    if (d->drv && d->drv->flat) bank = 0, d->bank = 0;     /* nothing to select */
    if (d->bank != bank) {
        if (b->ops->write(b->ctx, d->addr, bank_reg(d), bank) < 0) {
            d->bank = -1;
            return AFE_EIO;
        }
        d->bank = bank;
    }
    return b->ops->read(b->ctx, d->addr, reg, val) < 0 ? AFE_EIO : 0;
}

int nvp_rmw(afe_dev_t *d, uint8_t bank, uint8_t reg, uint8_t mask, uint8_t val)
{
    uint8_t v;
    int rc = nvp_rd(d, bank, reg, &v);
    if (rc) return rc;
    return nvp_wr(d, bank, reg, (uint8_t)((v & ~mask) | (val & mask)));
}

int nvp_wr_table(afe_dev_t *d, const afe_reg_t *t, unsigned n)
{
    for (unsigned i = 0; i < n; ++i) {
        int rc = nvp_wr(d, t[i].bank, t[i].reg, t[i].val);
        if (rc) return rc;
    }
    return 0;
}

int afe_run_seq(afe_dev_t *d, const afe_seq_t *t, unsigned n)
{
    for (unsigned i = 0; i < n; ++i) {
        int rc = 0;
        if (t[i].kind == AFE_SEQ_SLEEP_K) nvp_sleep(d, t[i].val);
        else if (t[i].kind == AFE_SEQ_RMW || t[i].mask != 0xFF) rc = nvp_rmw(d, t[i].bank, t[i].reg, t[i].mask, t[i].val);
        else rc = nvp_wr(d, t[i].bank, t[i].reg, t[i].val);
        if (rc) return rc;
    }
    return 0;
}

void nvp_sleep(afe_dev_t *d, unsigned ms)
{
    if (d->bus->ops->sleep_ms) d->bus->ops->sleep_ms(d->bus->ctx, ms);
    else afe_sleep_ms(ms);
}

int nvp_run_chops(afe_dev_t *d, int ch, const nvp_chop_t *t, unsigned n)
{
    static const uint8_t step[8] = { 0, 1, 4, 6, 7, 0x10, 0x20, 0 };
    for (unsigned i = 0; i < n; ++i) {
        uint8_t op = t[i].op, kind = op & 0xE0;
        if (kind == 0x60) {
            nvp_sleep(d, t[i].val);
            continue;
        }
        if ((kind == NVP_WEVEN && (ch & 1)) || (kind == NVP_WODD && !(ch & 1))) continue;
        uint8_t reg = (uint8_t)(t[i].reg + ((op & 7) == 7 ? 0x80 * (ch & 1) : step[op & 7] * ch));
        uint8_t bank = (uint8_t)(t[i].bank + ((op & NVP_BCH) ? ch : (op & NVP_BCH2) ? ch / 2 : 0));
        int rc = kind == NVP_CLR ? nvp_rmw(d, bank, reg, (uint8_t)(1u << ch), 0)
               : kind == NVP_SET ? nvp_rmw(d, bank, reg, (uint8_t)(1u << ch), 0xFF)
               : kind == NVP_CLR4 ? nvp_rmw(d, bank, reg, (uint8_t)(0x10u << ch), 0)
               : kind == NVP_SET4 ? nvp_rmw(d, bank, reg, (uint8_t)(0x10u << ch), 0xFF)
                                  : nvp_wr(d, bank, reg, t[i].val);
        if (rc) return rc;
    }
    return 0;
}

int nvp_run_chopm(afe_dev_t *d, int ch, const nvp_chopm_t *t, unsigned n)
{
    static const uint8_t step[8] = { 0, 1, 4, 6, 7, 0x10, 0x20, 0 };
    for (unsigned i = 0; i < n; ++i) {
        uint8_t op = t[i].op, kind = op & 0xE0;
        if (kind == 0x60) {
            nvp_sleep(d, t[i].val);
            continue;
        }
        if ((kind == NVP_WEVEN && (ch & 1)) || (kind == NVP_WODD && !(ch & 1))) continue;
        uint8_t reg = (uint8_t)(t[i].reg + ((op & 7) == 7 ? 0x80 * (ch & 1) : step[op & 7] * ch));
        uint8_t bank = (uint8_t)(t[i].bank + ((op & NVP_BCH) ? ch : (op & NVP_BCH2) ? ch / 2 : 0));
        uint8_t m = t[i].mask;
        int rc = kind == NVP_CLR ? nvp_rmw(d, bank, reg, (uint8_t)(1u << ch), 0)
               : kind == NVP_SET ? nvp_rmw(d, bank, reg, (uint8_t)(1u << ch), 0xFF)
               : kind == NVP_CLR4 ? nvp_rmw(d, bank, reg, (uint8_t)(0x10u << ch), 0)
               : kind == NVP_SET4 ? nvp_rmw(d, bank, reg, (uint8_t)(0x10u << ch), 0xFF)
               : m == 0 ? nvp_wr(d, bank, reg, (uint8_t)(t[i].val + ch))
               : m == 0xFF ? nvp_wr(d, bank, reg, t[i].val)
                           : nvp_rmw(d, bank, reg, m, t[i].val);
        if (rc) return rc;
    }
    return 0;
}

int nvp_reapply_ports(afe_dev_t *d, int dry)
{
    for (int p = 0; p < d->caps->ports; ++p) {
        if (!(d->ports_set & (1u << p))) continue;
        int rc = d->drv->set_port(d, p, &d->port[p], dry);
        if (rc) return rc;
    }
    return 0;
}

int nvp_one_format(const afe_dev_t *d, const afe_fmt_t *fmts)
{
    afe_fmt_t one = AFE_FMT_NONE;
    for (int i = 0; i < d->caps->inputs; ++i) {
        if (fmts[i] == AFE_FMT_NONE) continue;
        if (one != AFE_FMT_NONE && fmts[i] != one) return AFE_ECOMBO;
        one = fmts[i];
    }
    return one;
}

int nvp_port_check(const afe_dev_t *d, int port, const afe_port_cfg_t *cfg)
{
    if (!cfg || port < 0 || port >= d->caps->ports) return AFE_EINVAL;
    if (cfg->mux != 1 && cfg->mux != 2 && cfg->mux != 4) return AFE_EINVAL;
    if (!(d->caps->mux_mask & cfg->mux)) return AFE_EUNSUP;
    if (cfg->half && !d->caps->half_width) return AFE_EUNSUP;
    if (cfg->delay > 15) return AFE_EINVAL;
    for (int s = 0; s < cfg->mux; ++s)
        if (cfg->in[s] < 0 || cfg->in[s] >= d->caps->inputs) return AFE_EINVAL;
    return 0;
}

int nvp_port_rate(const afe_dev_t *d, const afe_port_cfg_t *cfg, nvp_rate_fn rate)
{
    if (cfg->slot_khz) {
        /* Each slot its own: halved past the slot, whole within it. An
         * input fills its slot exactly, whole or halved, as the vendor's
         * 4MUX_MIX sends each (a 1080P halved, a 720P whole, CVBS
         * oversampled four times and halved): a slower one would leave
         * its slot short of bytes. */
        if (!d->caps->mixed_slots || !cfg->half) return AFE_EUNSUP;
        for (int s = 0; s < cfg->mux; ++s) {
            int r = rate(d->fmt[cfg->in[s]]);
            if (r < 0) return r;
            if (r && (unsigned)r != cfg->slot_khz && (unsigned)r / 2 != cfg->slot_khz) return AFE_ECOMBO;
        }
        return (int)(cfg->slot_khz * cfg->mux);
    }
    int max = 0;
    for (int s = 0; s < cfg->mux; ++s) {
        int r = rate(d->fmt[cfg->in[s]]);
        if (r < 0) return r;
        if (cfg->half) r /= 2;
        if (r > max) max = r;
    }
    return max * cfg->mux;      /* 0: no input of the port has a format yet */
}

/* ---- identification ----------------------------------------------------- */

static const afe_driver_t *const drivers[] = {
    &afe_nvp6134, &afe_nvp6158, &afe_nvp6124, &afe_nvp6124b,   /* DEV_ID in bank 0 */
    &afe_nvp6114a,
    &afe_nvp6114, &afe_nvp1914, &afe_nvp1918, &afe_nvp1918c,   /* in bank 1 */
    &afe_tp2823,                                                /* Techpoint: 0xFE/0xFF */
    &afe_tp2802, &afe_tp2822, &afe_tp2825, &afe_tp2850, &afe_tp2860,  /* Techpoint, by 0xFF */
    &afe_tp2855, &afe_tp2815, &afe_tp9930,
    /* Nextchip's newer parts, DEV_ID in bank 0 */
    &afe_nvp6168c, &afe_nvp6168, &afe_nvp6188, &afe_nvp6188_d3, &afe_jaguar1,
    &afe_nvp6158_4p,
    &afe_nvp6134_91,                                            /* NVP6134, bank 0 */
    &afe_tvp5150, &afe_tvp5151,                                 /* TI: 0x80-0x83 */
};
#define NDRIVERS (sizeof drivers / sizeof drivers[0])

/* Chips the last afe_probe() found answering with an ID that no driver
 * here takes (afe_probe_unknown): named where a source names them, so a
 * board whose decoder is not driven says which it carries rather than
 * showing no decoder at all. */
static afe_unknown_t g_unknown[AFE_MAX_CHIPS * 2];
static int g_nunknown;

static void note_unknown(uint8_t addr7, const char *name)
{
    if (g_nunknown >= (int)(sizeof g_unknown / sizeof g_unknown[0])) return;
    g_unknown[g_nunknown].addr = addr7;
    snprintf(g_unknown[g_nunknown].name, sizeof g_unknown[g_nunknown].name, "%s", name);
    ++g_nunknown;
}

int afe_probe_unknown(afe_unknown_t *out, int max)
{
    int n = g_nunknown < max ? g_nunknown : max;
    for (int i = 0; i < n; ++i) out[i] = g_unknown[i];
    return n;
}

/* Techpoint parts no driver here takes, by 0xFF/0xFD as Xiongmai's Sofia
 * reads them (AHB7004T-MH-V2, V4.03.R11, SampleChipType_V1: the ID is
 * 0xFF << 8 | 0xFD): 0x2601 "TP2826", which Sofia names "TP2827" only
 * on two of its boards, after reading 0xF1 bit 4 with board pins set up
 * first, so the ID alone does not tell the two; 0x270C "TP2827c"; 0x2600,
 * 0x2610 and 0x2618 driven by its Techpoint code without a name. */
static void tp_unknown_name(uint8_t part, uint8_t rev, char *buf, size_t n)
{
    if (part == 0x26 && rev == 0x01) snprintf(buf, n, "TP2826/TP2827");
    else if (part == 0x27 && rev == 0x0C) snprintf(buf, n, "TP2827C");
    else snprintf(buf, n, "Techpoint part 0x%02X rev 0x%02X", part, rev);
}

/* Techpoint keeps its family at 0xFE (0x28), the part at 0xFF (0x23: a
 * TP2823) and the revision at 0xFD (Hi3521A SDK tp2823.c,
 * tp2802_module_init; ipctool's decoders.c reads them the same way).
 * Only reads: 0xFF is the part number here, not a bank select. */
static int identify_tp(afe_dev_t *d, afe_dev_t *dev)
{
    afe_bus_t *b = d->bus;
    uint8_t fam, part, rev;
    if (b->ops->read(b->ctx, d->addr, 0xFE, &fam) < 0) return AFE_EIO;
    if (fam != 0x28) return AFE_EUNSUP;
    if (b->ops->read(b->ctx, d->addr, 0xFF, &part) < 0 || b->ops->read(b->ctx, d->addr, 0xFD, &rev) < 0)
        return AFE_EIO;
    for (unsigned i = 0; i < NDRIVERS; ++i) {
        const afe_driver_t *drv = drivers[i];
        if (!drv->techpoint || drv->dev_id != part) continue;
        d->dev_id = part;
        d->rev_id = rev;
        d->drv = drv;
        d->caps = drv->caps_probe ? drv->caps_probe : drv->caps;
        *dev = *d;
        return 0;
    }
    char name[sizeof g_unknown[0].name];
    tp_unknown_name(part, rev, name, sizeof name);
    note_unknown(d->addr, name);
    return AFE_EUNSUP;
}

/* Techwell keeps DEV_ID[6:5] at 0xFE [7:6] (0 on every chip here),
 * DEV_ID[4:0] at 0xFF [7:3] and REV_ID at 0xFF [2:0] (TW2865 datasheet
 * FN7746 p128, the other six alike). Only reads: no page is selected, so
 * a TW2868/TW2968 left on another page by an earlier driver is not seen
 * (the TW2868's page 1 repeats 0xFF, FN7796 p65; the TW2968's does not). */
static int identify_tw(afe_dev_t *d, afe_dev_t *dev)
{
    afe_bus_t *b = d->bus;
    uint8_t hi, id;
    if (b->ops->read(b->ctx, d->addr, 0xFE, &hi) < 0 || b->ops->read(b->ctx, d->addr, 0xFF, &id) < 0)
        return AFE_EIO;
    const afe_driver_t *drv = (hi & 0xC0) ? NULL : tw286x_match((uint8_t)(id >> 3));
    if (!drv) {
        /* The TW2815 keeps its ID at 0x59 instead: [7:3] = 0x04, read when
         * 0xFF is no TW286x ID, as Linux's solo6x10 does (solo6x10-tw28.c,
         * solo_tw28_init). No source sets it up for a BT.656 capture port
         * (solo6x10's tw2815_setup serves its own capture chip), so it is
         * reported, not driven. */
        uint8_t v;
        if (b->ops->read(b->ctx, d->addr, 0x59, &v) == 0 && (v >> 3) == 0x04) note_unknown(d->addr, "TW2815");
        return AFE_EUNSUP;
    }
    d->dev_id = (uint8_t)(id >> 3);
    d->rev_id = id & 7;
    d->drv = drv;
    d->caps = drv->caps_probe ? drv->caps_probe : drv->caps;
    *dev = *d;
    return 0;
}

/* TI's TVP5150 family: 0x80/0x81 the device ID (0x51 0x50, or 0x51 0x51
 * the TVP5151), 0x82/0x83 the ROM version (Linux's tvp5150.c,
 * tvp5150_detect_version). Only read; anything else at the address is
 * left alone. */
static int identify_ti(afe_dev_t *d, afe_dev_t *dev)
{
    afe_bus_t *b = d->bus;
    uint8_t msb, lsb, rom;
    if (b->ops->read(b->ctx, d->addr, 0x80, &msb) < 0 || b->ops->read(b->ctx, d->addr, 0x81, &lsb) < 0)
        return AFE_EIO;
    if (msb != 0x51) return AFE_EUNSUP;
    for (unsigned i = 0; i < NDRIVERS; ++i) {
        const afe_driver_t *drv = drivers[i];
        if (!drv->ti || drv->dev_id != lsb) continue;
        if (b->ops->read(b->ctx, d->addr, 0x82, &rom) < 0) return AFE_EIO;
        d->dev_id = lsb;
        d->rev_id = rom;
        d->drv = drv;
        d->caps = drv->caps;
        *dev = *d;
        return 0;
    }
    return AFE_EUNSUP;
}

/* A Nextchip address answering with no ID a driver takes. Every Nextchip
 * DEV_ID has bit 7 set (0x80-0xD3 in every source); with neither bank's
 * 0xF4 so, the address holds something else and is not reported; nor is
 * 0xFF in both, which is no chip on a bus that reads a missing one as 0xFF
 * (gpioi2c, afe_i2c_open_gpioi2c). Named
 * where Sofia names the ID (SampleChipType_V1: bank 0 0xD2 "6188c", which
 * it identifies and gives no set-up, as it does 0xD0 "6188"). */
static void nvp_unknown(uint8_t addr7, const uint8_t seen[2])
{
    char name[sizeof g_unknown[0].name];
    /* 0xFF in both banks is an empty address on a bus that cannot see a
     * missing device: HiSilicon's gpioi2c reads one as 0xFF (no NAK). */
    if (seen[0] == 0xFF && seen[1] == 0xFF) return;
    if (seen[0] == 0xD2) snprintf(name, sizeof name, "NVP6188C");
    else if (seen[0] & 0x80) snprintf(name, sizeof name, "Nextchip DEV_ID 0x%02X (bank 0)", seen[0]);
    else if (seen[1] & 0x80) snprintf(name, sizeof name, "Nextchip DEV_ID 0x%02X (bank 1)", seen[1]);
    else return;
    note_unknown(addr7, name);
}

int afe_identify(afe_bus_t *bus, uint8_t addr7, afe_dev_t *dev)
{
    afe_dev_t d;
    memset(&d, 0, sizeof d);
    d.bus = bus;
    d.addr = addr7;
    d.bank = -1;
    if (addr7 >= AFE_ADDR_TP_FIRST && addr7 < AFE_ADDR_TP_FIRST + AFE_MAX_CHIPS) return identify_tp(&d, dev);
    if (addr7 >= AFE_ADDR_TW_FIRST && addr7 < AFE_ADDR_TW_FIRST + AFE_MAX_CHIPS) return identify_tw(&d, dev);
    if (addr7 >= AFE_ADDR_TI_FIRST && addr7 < AFE_ADDR_TI_FIRST + AFE_ADDR_TI_COUNT) return identify_ti(&d, dev);
    /* Bank 0 first: the newer chips keep DEV_ID there (NVP6134C p42,
     * NVP6158C p39; NVP6124/6124B: the drivers' check_id). The older ones keep it in bank 1 (NVP1914 p95,
     * NVP1918 p106, NVP1918C p96, NVP6114 p87), where bank 0's 0xF4 is a
     * video register their recommended tables leave at 0x00. */
    int io_ok = 0;
    uint8_t seen[2] = { 0, 0 };
    for (int bank = 0; bank <= 1; ++bank) {
        uint8_t id, rev;
        if (nvp_rd(&d, (uint8_t)bank, 0xF4, &id)) continue;
        io_ok = 1;
        seen[bank] = id;
        for (unsigned i = 0; i < NDRIVERS; ++i) {
            const afe_driver_t *drv = drivers[i];
            if (drv->techpoint || drv->ti || drv->id_bank != bank || drv->dev_id != id) continue;
            if (nvp_rd(&d, (uint8_t)bank, 0xF5, &rev)) return AFE_EIO;
            d.dev_id = id;
            d.rev_id = rev;
            d.drv = drv;
            d.caps = drv->caps_probe ? drv->caps_probe : drv->caps;
            if (drv->rev_caps) d.caps = drv->rev_caps(rev, d.caps);
            *dev = d;
            return 0;
        }
    }
    if (io_ok) nvp_unknown(addr7, seen);
    return io_ok ? AFE_EUNSUP : AFE_EIO;
}

int afe_probe(afe_bus_t *bus, afe_dev_t *devs, int max)
{
    static const uint8_t first[] = { AFE_ADDR_FIRST, AFE_ADDR_TP_FIRST, AFE_ADDR_TW_FIRST };
    int n = 0;
    g_nunknown = 0;
    for (unsigned f = 0; f < sizeof first; ++f)
        for (int a = 0; a < AFE_MAX_CHIPS && n < max; ++a)
            if (afe_identify(bus, (uint8_t)(first[f] + a), &devs[n]) == 0) ++n;
    /* TI's two addresses last, so the other families' order is as before. */
    for (int a = 0; a < AFE_ADDR_TI_COUNT && n < max; ++a)
        if (afe_identify(bus, (uint8_t)(AFE_ADDR_TI_FIRST + a), &devs[n]) == 0) ++n;
    return n;
}

int afe_full_inputs(afe_dev_t *d)
{
    if (!d || !d->drv) return AFE_EINVAL;
    const afe_caps_t *full = d->drv->rev_caps ? d->drv->rev_caps(d->rev_id, d->drv->caps) : d->drv->caps;
    if (d->caps == full) return AFE_EINVAL;
    d->caps = full;
    return 0;
}

const char *afe_name(const afe_dev_t *d)
{
    if (!d || !d->drv) return "none";
    const char *r = d->drv->rev_name ? d->drv->rev_name(d->rev_id) : NULL;
    return r ? r : d->caps->name;
}

/* ---- calls into the drivers -------------------------------------------- */

static int pic_reapply(afe_dev_t *d, int in);

int afe_init(afe_dev_t *d)
{
    if (!d || !d->drv) return AFE_EINVAL;
    d->bank = -1;
    d->drv_state = 0;
    memset(d->coax, 0, sizeof d->coax);         /* the chip's set-up starts again */
    memset(d->pic_known, 0, sizeof d->pic_known);
    return d->drv->init(d);
}

int afe_set_inputs(afe_dev_t *d, const afe_fmt_t *fmts)
{
    if (!d || !d->drv || !fmts) return AFE_EINVAL;
    afe_fmt_t want[AFE_MAX_INPUTS];
    for (int i = 0; i < d->caps->inputs; ++i) {
        afe_fmt_t f = fmts[i];
        if ((unsigned)f >= AFE_FMT_COUNT) return AFE_EINVAL;
        if (f != AFE_FMT_NONE && !(d->caps->in_fmts & AFE_FMT_BIT(f))) return AFE_EUNSUP;
        want[i] = f != AFE_FMT_NONE ? f : d->fmt[i];
    }
    /* The ports set before must still be possible with the new formats
     * (their clock follows them); refuse before writing anything. */
    afe_fmt_t old[AFE_MAX_INPUTS];
    memcpy(old, d->fmt, sizeof old);
    memcpy(d->fmt, want, sizeof want[0] * d->caps->inputs);
    int rc = nvp_reapply_ports(d, 1);
    if (rc) {
        memcpy(d->fmt, old, sizeof old);
        return AFE_ECOMBO;
    }
    /* A format's set-up rewrites the channel: its coax set-up goes too. */
    for (int i = 0; i < d->caps->inputs; ++i)
        if (fmts[i] != AFE_FMT_NONE) d->coax[i] = 0;
    if ((rc = d->drv->set_inputs(d, want))) {
        memcpy(d->fmt, old, sizeof old);
        return rc;
    }
    for (int i = 0; i < d->caps->inputs; ++i)
        if (fmts[i] != AFE_FMT_NONE && (rc = pic_reapply(d, i))) return rc;
    return nvp_reapply_ports(d, 0);
}

int afe_set_input(afe_dev_t *d, int in, afe_fmt_t f)
{
    if (!d || !d->caps || in < 0 || in >= d->caps->inputs) return AFE_EINVAL;
    afe_fmt_t fmts[AFE_MAX_INPUTS];
    memcpy(fmts, d->fmt, sizeof fmts);
    fmts[in] = f;
    return afe_set_inputs(d, fmts);
}

int afe_outputs(const afe_dev_t *d, afe_fmt_t in, afe_fmt_t *out, int max)
{
    if (!d || !d->caps || !(d->caps->in_fmts & AFE_FMT_BIT(in)) || in == AFE_FMT_NONE) return 0;
    int n = 0;
    if (n < max) out[n++] = in;
    afe_fmt_t h = afe_fmt_half(in);
    if (d->caps->half_width && h != AFE_FMT_NONE && n < max) out[n++] = h;
    return n;
}

int afe_port_rate_khz(const afe_dev_t *d, const afe_port_cfg_t *cfg)
{
    if (!d || !d->drv) return AFE_EINVAL;
    int rc = nvp_port_check(d, 0, cfg);
    if (rc) return rc;
    return d->drv->port_rate(d, cfg);
}

/* Whether input `in` goes halved to its port: 1, 0, or -1 on no port.
 * On a port of slots only one faster than the slot is. */
static int input_halved(const afe_dev_t *d, int in)
{
    for (int p = 0; p < d->caps->ports; ++p) {
        const afe_port_cfg_t *c = &d->port[p];
        if (!(d->ports_set & (1u << p))) continue;
        for (int s = 0; s < c->mux; ++s) {
            if (c->in[s] != in) continue;
            if (!c->half || !c->slot_khz) return c->half;
            afe_port_cfg_t one = { .mux = 1, .in = { (int8_t)in, -1, -1, -1 }, .delay = -1 };
            return d->drv->port_rate(d, &one) > (int)c->slot_khz;
        }
    }
    return -1;
}

int afe_input_size(const afe_dev_t *d, int in, unsigned *w, unsigned *h)
{
    if (!d || !d->drv || in < 0 || in >= d->caps->inputs || d->fmt[in] == AFE_FMT_NONE) return -1;
    const afe_fmt_info_t *fi = afe_fmt_info(d->fmt[in]);
    int half = input_halved(d, in);
    if (half < 0) return -1;
    /* An oversampled format's line, halved or not, is taken back to its
     * picture by the capture (afe_input_line). */
    *w = half && fi->ovs <= 1 ? fi->w / 2u : fi->w;
    *h = fi->h;
    return 0;
}

int afe_input_detect(afe_dev_t *d, int in)
{
    if (!d || !d->drv || in < 0 || in >= d->caps->inputs) return AFE_EINVAL;
    if (!d->drv->detect_mode) return AFE_EUNSUP;
    int rc = d->drv->detect_mode(d, in);
    if (rc) return rc;
    d->fmt[in] = AFE_FMT_NONE;
    d->coax[in] = 0;
    return 0;
}

int afe_input_line(const afe_dev_t *d, int in, unsigned *samples, unsigned *dup)
{
    unsigned w, h;
    if (afe_input_size(d, in, &w, &h) < 0) return -1;
    unsigned ovs = afe_fmt_info(d->fmt[in])->ovs, k = ovs > 1 && input_halved(d, in) ? 2 : 1;
    *samples = ovs > 1 ? w * ovs / k : w;
    *dup = ovs > 1 ? ovs / k : 1;
    return 0;
}

int afe_port_check(const afe_dev_t *d, int port, const afe_port_cfg_t *cfg)
{
    if (!d || !d->drv) return AFE_EINVAL;
    int rc = nvp_port_check(d, port, cfg);
    /* dry: the drivers read the device, never write it */
    return rc ? rc : d->drv->set_port((afe_dev_t *)d, port, cfg, 1);
}

int afe_set_port(afe_dev_t *d, int port, const afe_port_cfg_t *cfg)
{
    if (!d || !d->drv) return AFE_EINVAL;
    if (!cfg) {
        if (port < 0 || port >= d->caps->ports) return AFE_EINVAL;
        d->ports_set &= (uint8_t)~(1u << port);
        return 0;
    }
    int rc = nvp_port_check(d, port, cfg);
    if (rc) return rc;
    if ((rc = d->drv->set_port(d, port, cfg, 0))) return rc;
    d->port[port] = *cfg;
    d->ports_set |= (uint8_t)(1u << port);
    return 0;
}

int afe_detect(afe_dev_t *d, int in, afe_status_t *st)
{
    if (!d || !d->drv || !st || in < 0 || in >= d->caps->inputs) return AFE_EINVAL;
    memset(st, 0, sizeof *st);
    return d->drv->detect(d, in, st);
}

int afe_video_loss(afe_dev_t *d, uint32_t *mask)
{
    if (!d || !d->drv || !mask) return AFE_EINVAL;
    return d->drv->video_loss(d, mask);
}

int afe_audio_out(afe_dev_t *d, int idx, int n)
{
    if (!d || !d->drv || idx < 0 || n < 1 || idx >= n) return AFE_EINVAL;
    return d->drv->audio_out ? d->drv->audio_out(d, idx, n) : AFE_EUNSUP;
}

int afe_reg_read(afe_dev_t *d, uint8_t bank, uint8_t reg, uint8_t *val)
{
    return d && val ? nvp_rd(d, bank, reg, val) : AFE_EINVAL;
}

int afe_reg_write(afe_dev_t *d, uint8_t bank, uint8_t reg, uint8_t val)
{
    if (!d) return AFE_EINVAL;
    if (reg != bank_reg(d)) return nvp_wr(d, bank, reg, val);
    d->bank = -1;
    if (d->bus->ops->write(d->bus->ctx, d->addr, reg, val) < 0) return AFE_EIO;
    d->bank = val;
    return 0;
}

int afe_setup(afe_dev_t *devs, int n, afe_fmt_t fmt, int mux, int half, int *failed)
{
    for (int c = 0; c < n; ++c) {
        afe_dev_t *d = &devs[c];
        afe_fmt_t fmts[AFE_MAX_INPUTS];
        int rc = afe_init(d);
        for (int i = 0; i < AFE_MAX_INPUTS; ++i) fmts[i] = fmt;
        if (!rc) rc = afe_set_inputs(d, fmts);
        for (int p = 0; !rc && p < d->caps->ports && (p + 1) * mux <= d->caps->inputs; ++p) {
            afe_port_cfg_t cfg = { .mux = (uint8_t)mux, .half = (uint8_t)half, .delay = -1 };
            for (int s = 0; s < 4; ++s) cfg.in[s] = (int8_t)(p * mux + s % mux);
            rc = afe_set_port(d, p, &cfg);
        }
        if (rc) {
            if (failed) *failed = c;
            return rc;
        }
    }
    return 0;
}

/* ---- coax camera control ------------------------------------------------- */

static const char *const k_coax_proto[AFE_COAX_PROTOS] = { "auto", "pelco", "acp16", "acp8", "tvi", "cvi" };
static const char *const k_coax_cmd[AFE_COAX_CMDS] = {
    "stop", "menu", "menu_close", "up", "down", "left", "right", "enter", "zoom_tele", "zoom_wide",
    "focus_near", "focus_far", "iris_open", "iris_close", "preset1", "preset2", "preset3",
};

const char *afe_coax_proto_name(int p) { return p >= 0 && p < AFE_COAX_PROTOS ? k_coax_proto[p] : "?"; }
const char *afe_coax_cmd_name(int c) { return c >= 0 && c < AFE_COAX_CMDS ? k_coax_cmd[c] : "?"; }

int afe_coax_proto_by_name(const char *name)
{
    for (int i = 0; name && i < AFE_COAX_PROTOS; ++i)
        if (!strcmp(name, k_coax_proto[i])) return i;
    return -1;
}

int afe_coax_cmd_by_name(const char *name)
{
    for (int i = 0; name && i < AFE_COAX_CMDS; ++i)
        if (!strcmp(name, k_coax_cmd[i])) return i;
    return -1;
}

static int coax_input(const afe_dev_t *d, int in)
{
    return d && d->drv && d->caps && in >= 0 && in < d->caps->inputs && in < AFE_MAX_INPUTS;
}

/* AUTO to the format's protocol, 0 when the chip or format has none. */
static int coax_resolve(const afe_dev_t *d, int in, int p)
{
    if (!d->drv->coax_auto || p < 0 || p >= AFE_COAX_PROTOS) return 0;
    return p == AFE_COAX_AUTO ? d->drv->coax_auto(d, in) : p;
}

int afe_coax_has(const afe_dev_t *d) { return d && d->drv && d->drv->coax_auto; }

uint32_t afe_coax_cmds(const afe_dev_t *d, int in, int p)
{
    if (!coax_input(d, in)) return 0;
    if (p == AFE_COAX_AUTO && d->coax[in]) p = d->coax[in];
    p = coax_resolve(d, in, p);
    return p ? d->drv->coax_cmds(d, in, p) : 0;
}

int afe_coax_proto(const afe_dev_t *d, int in)
{
    return coax_input(d, in) ? d->coax[in] : AFE_COAX_AUTO;
}

int afe_coax_init(afe_dev_t *d, int in, int p)
{
    if (!coax_input(d, in) || p < 0 || p >= AFE_COAX_PROTOS) return AFE_EINVAL;
    p = coax_resolve(d, in, p);
    if (!p) return AFE_EUNSUP;
    d->coax[in] = 0;
    int rc = d->drv->coax_init(d, in, p);
    if (!rc) d->coax[in] = (uint8_t)p;
    return rc;
}

int afe_coax_send(afe_dev_t *d, int in, int cmd)
{
    if (!coax_input(d, in) || cmd < 0 || cmd >= AFE_COAX_CMDS) return AFE_EINVAL;
    if (!d->coax[in]) {
        int rc = afe_coax_init(d, in, AFE_COAX_AUTO);
        if (rc) return rc;
    }
    return d->drv->coax_send(d, in, d->coax[in], cmd);
}

int afe_coax_rate(afe_dev_t *d, int in, int nrt)
{
    if (!d || !d->drv || !d->caps || in < 0 || in >= d->caps->inputs) return AFE_EINVAL;
    if (!d->drv->coax_rate) return AFE_EUNSUP;
    return d->drv->coax_rate(d, in, !!nrt);
}

/* ---- picture adjustments ------------------------------------------------- */

/* Every NVP datasheet's bank 0 map has the same per-input registers
 * (NVP6134C p37-p39, details p52-p55; NVP6158C, NVP6114, NVP1914,
 * NVP1918, NVP1918C alike, inputs 5-8 at +0x80). Steps per vigil unit
 * (0..100, 50 the format's value): brightness 2 (of -128..127, signed,
 * p52), contrast and saturation 2 (x0..x2 over 0..255, p52, p55), hue 1
 * (1.4 deg, a circle: it wraps, p55), sharpness H_SHARPNESS [7:4] one
 * step per 6 units (0..15, x0..x2, p52; V_SHARPNESS [3:0] is kept), U and
 * V gains 2 (0..255, p55). The NVP1914 keeps hue and the U/V gains in
 * [7:2] (its p40): four register units a step there. */
static const struct {
    const char *name;
    uint8_t reg, sign, wrap, step;
} k_pic[AFE_PICS] = {
    [AFE_PIC_BRIGHTNESS] = { "brightness", 0x0C, 1, 0, 2 },
    [AFE_PIC_CONTRAST] = { "contrast", 0x10, 0, 0, 2 },
    [AFE_PIC_SATURATION] = { "saturation", 0x3C, 0, 0, 2 },
    [AFE_PIC_HUE] = { "hue", 0x40, 0, 1, 1 },
    [AFE_PIC_SHARPNESS] = { "sharpness", 0x14, 0, 0, 0 },
    [AFE_PIC_U_GAIN] = { "u_gain", 0x44, 0, 0, 2 },
    [AFE_PIC_V_GAIN] = { "v_gain", 0x48, 0, 0, 2 },
};

const char *afe_pic_name(int which) { return which >= 0 && which < AFE_PICS ? k_pic[which].name : "?"; }

int afe_pic_by_name(const char *name)
{
    for (int i = 0; name && i < AFE_PICS; ++i)
        if (!strcmp(name, k_pic[i].name)) return i;
    return -1;
}

uint32_t afe_pic_caps(const afe_dev_t *d)
{
    if (!d || !d->drv) return 0;
    if (!d->drv->pic) return (1u << AFE_PICS) - 1;
    uint32_t m = 0;
    for (int w = 0; w < AFE_PICS; ++w)
        if (d->drv->pic[w].reg) m |= 1u << w;
    return m;
}

/* Where input `in`'s adjustment `which` is: bank 0, the NVP layout, or
 * the driver's (in the input's own page). */
static void pic_loc(const afe_dev_t *d, int in, int which, uint8_t *bank, uint8_t *reg)
{
    if (d->drv->pic) {
        const afe_pic_reg_t *p = &d->drv->pic[which];
        uint8_t off = p->per_ch ? (uint8_t)in : 0;
        *bank = p->per_ch ? 0 : (uint8_t)in;
        if (d->drv->pic_loc) d->drv->pic_loc(d, in, bank, &off);
        *reg = (uint8_t)(p->reg + off);
        return;
    }
    *bank = 0;
    *reg = (uint8_t)(k_pic[which].reg + (in & 3) + 0x80 * (in >> 2));
}

/* A driver's field: the base's bits moved by `off` vigil units. */
static uint8_t pic_field(const afe_pic_reg_t *r, uint8_t base, int off)
{
    unsigned fmask = ((1u << r->bits) - 1) << r->lo;
    int f = (int)((base & fmask) >> r->lo);
    if (r->sign && r->bits == 8) f = (int8_t)f;
    int d = r->step > 0 ? off * r->step : (off >= 0 ? (off - r->step / 2) / -r->step : -((-off - r->step / 2) / -r->step));
    int v = f + d, top = (1 << r->bits) - 1;
    if (r->wrap) v &= top;
    else if (r->sign) v = v < -(top + 1) / 2 ? -(top + 1) / 2 : v > top / 2 ? top / 2 : v;
    else v = v < 0 ? 0 : v > top ? top : v;
    return (uint8_t)((base & ~fmask) | (((unsigned)v << r->lo) & fmask));
}

/* The register's value for offset `off` from the format's `base`. */
static uint8_t pic_value(const afe_dev_t *d, int which, uint8_t base, int off)
{
    if (d->drv->pic) return pic_field(&d->drv->pic[which], base, off);
    if (which == AFE_PIC_SHARPNESS) {
        int h = (base >> 4) + (off >= 0 ? (off + 3) / 6 : -((-off + 3) / 6));
        h = h < 0 ? 0 : h > 15 ? 15 : h;
        return (uint8_t)(h << 4 | (base & 0x0F));
    }
    int step = k_pic[which].step;
    if (d->drv->chip == AFE_CHIP_NVP1914 &&
        (which == AFE_PIC_HUE || which == AFE_PIC_U_GAIN || which == AFE_PIC_V_GAIN))
        step *= 4;
    int v = (k_pic[which].sign ? (int)(int8_t)base : (int)base) + off * step;
    if (k_pic[which].wrap) return (uint8_t)(v & 0xFF);
    int lo = k_pic[which].sign ? -128 : 0, hi = k_pic[which].sign ? 127 : 255;
    return (uint8_t)(v < lo ? lo : v > hi ? hi : v);
}

static int pic_write(afe_dev_t *d, int in, int which)
{
    uint8_t bank, reg;
    int rc;
    if (!(afe_pic_caps(d) & (1u << which))) return AFE_EUNSUP;
    pic_loc(d, in, which, &bank, &reg);
    if (!(d->pic_known[in] & (1u << which))) {
        /* The format's own value, as its set-up left it. */
        if ((rc = nvp_rd(d, bank, reg, &d->pic_base[in][which]))) return rc;
        d->pic_known[in] |= (uint8_t)(1u << which);
    }
    uint8_t v = pic_value(d, which, d->pic_base[in][which], d->pic_off[in][which]);
    if ((rc = nvp_wr(d, bank, reg, v))) return rc;
    if (d->drv->pic && d->drv->pic[which].reg2)
        rc = nvp_wr(d, bank, (uint8_t)(reg - d->drv->pic[which].reg + d->drv->pic[which].reg2), v);
    return rc;
}

/* After a format's set-up on `in`: its values read again, the
 * adjustments written over them. */
static int pic_reapply(afe_dev_t *d, int in)
{
    d->pic_known[in] = 0;
    for (int w = 0; w < AFE_PICS; ++w) {
        if (!d->pic_off[in][w] || !(afe_pic_caps(d) & (1u << w))) continue;
        int rc = pic_write(d, in, w);
        if (rc) return rc;
    }
    return 0;
}

int afe_pic_set(afe_dev_t *d, int in, int which, int value)
{
    if (!coax_input(d, in) || which < 0 || which >= AFE_PICS || value < 0 || value > 100) return AFE_EINVAL;
    if (!(afe_pic_caps(d) & (1u << which))) return AFE_EUNSUP;
    d->pic_off[in][which] = (int8_t)(value - AFE_PIC_DEFAULT);
    if (d->fmt[in] == AFE_FMT_NONE) return 0;       /* written with the input's set-up */
    return pic_write(d, in, which);
}

int afe_pic_get(const afe_dev_t *d, int in, int which)
{
    if (!coax_input(d, in) || which < 0 || which >= AFE_PICS) return AFE_EINVAL;
    return AFE_PIC_DEFAULT + d->pic_off[in][which];
}

void afe_sleep_ms(unsigned ms)
{
    struct timespec ts = { (time_t)(ms / 1000), (long)(ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {
    }
}

void afe_i2c_close(afe_bus_t *bus)
{
    if (bus && bus->ops && bus->ops->close) bus->ops->close(bus->ctx);
    if (bus) bus->ops = NULL, bus->ctx = NULL;
}
