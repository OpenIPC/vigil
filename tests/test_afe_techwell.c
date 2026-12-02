/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_afe_techwell.c — the Techwell (Intersil, now Renesas) decoders of
 * src/platform/afe/afe_tw286x.c on a fake I2C bus: up to four chips at
 * 0x28-0x2B (8-bit 0x50-0x56, HiSilicon's tw2865.c TW2865A-D_I2C_ADDR),
 * each a register file with its ID read-only at 0xFE/0xFF, the 8-input
 * ones paged by 0x40 (two pages). Every expected value is cited: "pN" a
 * page of the chip's datasheet (Renesas FN7745 TW2864, FN7746 TW2865,
 * FN7796 TW2868, FN7942 TW2960, FN8288 TW2964, TW2968), or the SoC
 * vendor's driver the value comes from (HiSilicon's Hi3520DV200 extdrv,
 * OpenIPC/openhisilicon kernel/tw2865, tw2868, tw2960; Hi3515 SDK
 * extdrv/tw2864; Grain Media's GM8136 SDK front_end/decoder/intersil). */
#include <stdio.h>
#include <string.h>

#include "afe.h"
#include "afe_plan.h"

static int g_fail, g_checks;
#define CHECK(cond, ...) do { ++g_checks; if (!(cond)) { ++g_fail; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

/* ---- the fake bus ------------------------------------------------------------ */

typedef struct {
    int present, paged, id_page1;   /* the TW2868 repeats 0xFF in page 1 (p65), the TW2968 not */
    uint8_t page, fe, ff;
    uint8_t regs[2][256];
} fake_chip_t;

typedef struct {
    uint8_t addr, page, reg, val;
} wlog_t;

static struct {
    fake_chip_t chip[4];
    int nack_absent;
    wlog_t log[8192];
    int nlog, reads, page_writes;
} fb;

static fake_chip_t *chip_at(uint8_t addr)
{
    if (addr < 0x28 || addr > 0x2B) return NULL;
    fake_chip_t *c = &fb.chip[addr - 0x28];
    return c->present ? c : NULL;
}

static int f_read(void *ctx, uint8_t addr, uint8_t reg, uint8_t *val)
{
    (void)ctx;
    fake_chip_t *c = chip_at(addr);
    ++fb.reads;
    if (!c) {
        if (fb.nack_absent) return -1;
        *val = 0xFF;
        return 0;
    }
    if (c->paged && reg == 0x40) *val = c->page;
    else if ((reg == 0xFE || reg == 0xFF) && (c->page == 0 || c->id_page1)) *val = reg == 0xFE ? c->fe : c->ff;
    else *val = c->regs[c->page & 1][reg];
    return 0;
}

static int f_write(void *ctx, uint8_t addr, uint8_t reg, uint8_t val)
{
    (void)ctx;
    fake_chip_t *c = chip_at(addr);
    if (!c) return fb.nack_absent ? -1 : 0;
    if (fb.nlog < (int)(sizeof fb.log / sizeof fb.log[0])) fb.log[fb.nlog++] = (wlog_t){ addr, c->page, reg, val };
    if (c->paged && reg == 0x40) {
        c->page = val;
        ++fb.page_writes;
    } else if (reg != 0xFE && reg != 0xFF) {
        c->regs[c->page & 1][reg] = val;
    }
    return 0;
}

static void f_sleep(void *ctx, unsigned ms)
{
    (void)ctx;
    (void)ms;
}

static const afe_i2c_ops_t fake_ops = { f_read, f_write, NULL, f_sleep };
static afe_bus_t bus = { &fake_ops, NULL };

static void fake_reset(void)
{
    memset(&fb, 0, sizeof fb);
}

static void log_clear(void)
{
    fb.nlog = fb.reads = fb.page_writes = 0;
}

/* A chip answering with 0xFE/0xFF: DEV_ID[6:5] = 0, DEV_ID[4:0] and REV_ID. */
static fake_chip_t *fake_tw(uint8_t addr, uint8_t dev_id, uint8_t rev, int paged)
{
    fake_chip_t *c = &fb.chip[addr - 0x28];
    c->present = 1;
    c->paged = paged;
    c->ff = (uint8_t)(dev_id << 3 | rev);
    return c;
}

static uint8_t reg_now(uint8_t addr, uint8_t page, uint8_t reg)
{
    return fb.chip[addr - 0x28].regs[page & 1][reg];
}

static void set_reg(uint8_t addr, uint8_t page, uint8_t reg, uint8_t val)
{
    fb.chip[addr - 0x28].regs[page & 1][reg] = val;
}

static int writes_to(uint8_t reg)
{
    int n = 0;
    for (int i = 0; i < fb.nlog; ++i) n += fb.log[i].reg == reg;
    return n;
}

static afe_dev_t one(uint8_t dev_id, int paged)
{
    afe_dev_t d;
    memset(&d, 0, sizeof d);
    fake_reset();
    fake_tw(0x28, dev_id, 0, paged);
    int rc = afe_identify(&bus, 0x28, &d);
    CHECK(rc == 0, "identify %#x: %s", dev_id, afe_strerror(rc));
    if (!rc) CHECK(afe_init(&d) == 0, "init %s", afe_name(&d));
    log_clear();
    return d;
}

static void all(afe_fmt_t *f, afe_fmt_t v)
{
    for (int i = 0; i < AFE_MAX_INPUTS; ++i) f[i] = v;
}

/* ---- identification ---------------------------------------------------------- */

static void test_probe(void)
{
    afe_dev_t devs[AFE_MAX_CHIPS * 3];
    /* DEV_ID at 0xFF [7:3]: TW2864 p96 (0x06 for REV_ID 0, 0x0C-0x0F the
     * A-D parts after), TW2865 p128 0x18, TW2866 p124 0x19, TW2868 p123
     * 0x1B, TW2960 p114 0x1C, TW2964 p135 0x1D, TW2968 p139 0x1E; 0x16 is
     * the TW2868 JUAN's DVR code knows (0xFF = 0xB0, ad_tw2868.c). Linux's
     * solo6x10-tw28.c agrees: 0x18 a TW2865, 0x0C/0x0D a TW2864. */
    static const struct { uint8_t id; afe_chip_t chip; const char *name; int in; } ids[] = {
        { 0x06, AFE_CHIP_TW2864, "TW2864", 4 }, { 0x0C, AFE_CHIP_TW2864, "TW2864", 4 },
        { 0x0D, AFE_CHIP_TW2864, "TW2864", 4 }, { 0x0F, AFE_CHIP_TW2864, "TW2864", 4 },
        { 0x18, AFE_CHIP_TW2865, "TW2865", 4 }, { 0x19, AFE_CHIP_TW2866, "TW2866", 4 },
        { 0x1B, AFE_CHIP_TW2868, "TW2868", 8 }, { 0x16, AFE_CHIP_TW2868, "TW2868", 8 },
        { 0x1C, AFE_CHIP_TW2960, "TW2960", 4 }, { 0x1D, AFE_CHIP_TW2964, "TW2964", 4 },
        { 0x1E, AFE_CHIP_TW2968, "TW2968", 8 },
    };
    for (unsigned k = 0; k < sizeof ids / sizeof ids[0]; ++k) {
        fake_reset();
        fake_tw(0x2A, ids[k].id, 1, 0);
        int n = afe_probe(&bus, devs, (int)(sizeof devs / sizeof devs[0]));
        CHECK(n == 1 && devs[0].addr == 0x2A && devs[0].caps->chip == ids[k].chip &&
                  !strcmp(afe_name(&devs[0]), ids[k].name) && devs[0].caps->inputs == ids[k].in &&
                  devs[0].caps->ports == 4 && devs[0].rev_id == 1 && devs[0].dev_id == ids[k].id,
              "ID %#x: %d found, %s", ids[k].id, n, n ? afe_name(&devs[0]) : "-");
        /* Identification only reads at a Techwell address: nothing written. */
        CHECK(fb.nlog == 0, "ID %#x: %d writes during the probe", ids[k].id, fb.nlog);
    }

    /* Unknown parts, and what an absent device reads as on HiSilicon's
     * gpioi2c (0xFF: 0xFE [7:6] is not 0). */
    fake_reset();
    fake_tw(0x28, 0x1F, 0, 0);
    CHECK(afe_identify(&bus, 0x28, &devs[0]) == AFE_EUNSUP, "DEV_ID 0x1F: no chip of ours");
    fb.chip[0].fe = 0x40;
    fb.chip[0].ff = 0x18 << 3;
    CHECK(afe_identify(&bus, 0x28, &devs[0]) == AFE_EUNSUP, "DEV_ID[6:5] set: no chip of ours");
    fake_reset();
    CHECK(afe_probe(&bus, devs, 4) == 0, "empty gpioi2c-like bus");
    fb.nack_absent = 1;
    CHECK(afe_identify(&bus, 0x29, &devs[0]) == AFE_EIO && afe_probe(&bus, devs, 4) == 0, "empty i2c-dev bus");

    /* A 16-channel board: four TW2865 (HiSilicon's chips=4 with
     * TW2865A-D at 0x50, 0x54, 0x52, 0x56), found in address order. */
    fake_reset();
    for (uint8_t a = 0x28; a <= 0x2B; ++a) fake_tw(a, 0x18, 0, 0);
    int n = afe_probe(&bus, devs, (int)(sizeof devs / sizeof devs[0]));
    CHECK(n == 4 && devs[0].addr == 0x28 && devs[3].addr == 0x2B && devs[3].caps->chip == AFE_CHIP_TW2865,
          "four TW2865: %d", n);

    /* A TW2968 left on page 1 by another driver is not seen: its page 1
     * has no ID, and the probe selects no page (read-only). */
    fake_reset();
    fake_tw(0x28, 0x1E, 0, 1)->page = 1;
    CHECK(afe_identify(&bus, 0x28, &devs[0]) == AFE_EUNSUP && fb.nlog == 0, "TW2968 on page 1");
    fake_reset();
    fake_chip_t *c = fake_tw(0x28, 0x1B, 0, 1);
    c->page = 1;
    c->id_page1 = 1;
    CHECK(afe_identify(&bus, 0x28, &devs[0]) == 0 && devs[0].caps->chip == AFE_CHIP_TW2868, "TW2868 on page 1");
}

/* ---- set-ups ----------------------------------------------------------------- */

static void test_tw2865(void)
{
    afe_dev_t d = one(0x18, 0);
    afe_fmt_t f[AFE_MAX_INPUTS];
    CHECK(d.caps->one_format && d.caps->in_fmts == (AFE_FMT_BIT(AFE_FMT_CVBS_NTSC_D1) |
                                                     AFE_FMT_BIT(AFE_FMT_CVBS_PAL_D1)),
          "TW2865: D1 NTSC/PAL, one format");
    all(f, AFE_FMT_CVBS_PAL_D1);
    CHECK(afe_set_inputs(&d, f) == 0, "PAL D1");
    /* tw2865_comm_init(): soft reset 0x80 = 0x3F, PLL 0x60 = 0x05 (54 MHz
     * XTI), 0x61 = 0x03; tw2865_set_video_norm(PAL) per channel: SDT 0x01,
     * CROP_HI 0x12, VDELAY 0x17, VACTIVE 0x20, HDELAY 0x0C, HACTIVE 0xD0
     * (720), then 0x41 = 0xD4. */
    CHECK(reg_now(0x28, 0, 0x80) == 0x3F && reg_now(0x28, 0, 0x60) == 0x05 && reg_now(0x28, 0, 0x61) == 0x03,
          "comm_init");
    for (int ch = 0; ch < 4; ++ch) {
        uint8_t b = (uint8_t)(0x10 * ch);
        CHECK(reg_now(0x28, 0, b + 0x0E) == 0x01 && reg_now(0x28, 0, b + 0x07) == 0x12 &&
                  reg_now(0x28, 0, b + 0x08) == 0x17 && reg_now(0x28, 0, b + 0x09) == 0x20 &&
                  reg_now(0x28, 0, b + 0x0A) == 0x0C && reg_now(0x28, 0, b + 0x0B) == 0xD0,
              "PAL channel %d", ch);
    }
    CHECK(reg_now(0x28, 0, 0x41) == 0xD4, "PAL encoder");
    /* A one-page chip: 0x40 is never written (no page to select), nor
     * any audio register (0xD0-0xE3, 0xF0-0xF8: audio is left out). */
    CHECK(writes_to(0x40) == 0 && writes_to(0xD0) == 0 && writes_to(0xF0) == 0 && writes_to(0xDB) == 0,
          "no page select, no audio");
    all(f, AFE_FMT_CVBS_NTSC_D1);
    CHECK(afe_set_inputs(&d, f) == 0 && reg_now(0x28, 0, 0x0E) == 0x00 && reg_now(0x28, 0, 0x37) == 0x02 &&
              reg_now(0x28, 0, 0x38) == 0x15 && reg_now(0x28, 0, 0x39) == 0xF0,
          "NTSC: SDT 0, CROP_HI 0x02, VDELAY 0x15, VACTIVE 0xF0");
    f[2] = AFE_FMT_CVBS_PAL_D1;
    CHECK(afe_set_inputs(&d, f) == AFE_ECOMBO, "one format for the chip");
    all(f, AFE_FMT_CVBS_PAL_960H);
    CHECK(afe_set_inputs(&d, f) == AFE_EUNSUP, "no 960H on a TW2865");
    all(f, AFE_FMT_CVBS_PAL_D1);
    CHECK(afe_set_inputs(&d, f) == 0, "back to PAL");

    /* Ports (CHMD 0xCA, MAINCH 0xCD, SELCH 0xCC: p101-p104; clocks 0xFA,
     * 0x6A-0x6C: p120-p123). Four on VD1 at 108 MHz: CHMD1 = 2 and
     * 0xFA = 0x4A, HiSilicon's tw2865_set_work_mode_4d1(). */
    afe_port_cfg_t p4 = { .mux = 4, .in = { 0, 1, 2, 3 }, .delay = -1 };
    CHECK(afe_port_rate_khz(&d, &p4) == 108000, "4-mux D1: 108 MHz");
    CHECK(afe_set_port(&d, 0, &p4) == 0 && (reg_now(0x28, 0, 0xCA) & 3) == 2 && reg_now(0x28, 0, 0xFA) == 0x4A,
          "4D1 on VD1: CHMD1 2, 0xFA %#x", reg_now(0x28, 0, 0xFA));
    afe_port_cfg_t bad = { .mux = 4, .in = { 1, 0, 2, 3 }, .delay = -1 };
    CHECK(afe_set_port(&d, 1, &bad) == AFE_EUNSUP, "4-channel output is CH1-CH4 in order (p32)");
    /* Two on VD1, VD2: CHMD 1, 0xFA = 0x45 and 0x6A = 0x05 at 54 MHz, as
     * tw2865_set_work_mode_2d1(); VD2 carries inputs 3 and 4. */
    afe_port_cfg_t p2a = { .mux = 2, .in = { 0, 1 }, .delay = -1 }, p2b = { .mux = 2, .in = { 2, 3 }, .delay = -1 };
    CHECK(afe_set_port(&d, 0, &p2a) == 0 && afe_set_port(&d, 1, &p2b) == 0, "2D1 on VD1, VD2");
    CHECK((reg_now(0x28, 0, 0xCA) & 0x0F) == 0x05 && reg_now(0x28, 0, 0xFA) == 0x45 && reg_now(0x28, 0, 0x6A) == 0x05,
          "2D1: CHMD %#x 0xFA %#x 0x6A %#x", reg_now(0x28, 0, 0xCA), reg_now(0x28, 0, 0xFA), reg_now(0x28, 0, 0x6A));
    CHECK((reg_now(0x28, 0, 0xCD) & 0x0F) == (0 | 2 << 2) && (reg_now(0x28, 0, 0xCC) & 0x0F) == (1 | 3 << 2),
          "MAINCH %#x SELCH %#x", reg_now(0x28, 0, 0xCD), reg_now(0x28, 0, 0xCC));
    /* The same on both edges at 27 MHz: GM's tw2865_720h_2ch() (0xFA =
     * 0x40), CLKNO inverted (0xFB [7], p124; GM's 2-channel 0xFB 0x8F). */
    afe_port_cfg_t de = p2a;
    de.dual_edge = 1;
    CHECK(afe_set_port(&d, 0, &de) == 0 && reg_now(0x28, 0, 0xFA) == 0x40 && (reg_now(0x28, 0, 0xFB) & 0x80),
          "2D1 dual edge: 0xFA %#x", reg_now(0x28, 0, 0xFA));
    afe_port_cfg_t de4 = p4;
    de4.dual_edge = 1;
    CHECK(afe_port_check(&d, 0, &de4) == AFE_EUNSUP, "dual edge only for two channels");
    /* One on VD4: CHMD4 0, MAINCH4 = input 4, its own 27 MHz clock 0x6C;
     * a clock delay of its own at 0x69 (p86). */
    afe_port_cfg_t p1 = { .mux = 1, .in = { 3 }, .delay = 5 };
    CHECK(afe_set_port(&d, 3, &p1) == 0 && (reg_now(0x28, 0, 0xCA) >> 6) == 0 && (reg_now(0x28, 0, 0xCD) >> 6) == 3 &&
              reg_now(0x28, 0, 0x6C) == 0x00 && reg_now(0x28, 0, 0x69) == 0x55,
          "1D1 on VD4");
    afe_port_cfg_t half = p1;
    half.half = 1;
    CHECK(afe_port_check(&d, 0, &half) == AFE_EUNSUP, "no half-width pictures");
    /* Ports set before are written again after a new format. */
    fb.chip[0].regs[0][0xCA] = 0;
    CHECK(afe_set_input(&d, 0, AFE_FMT_CVBS_PAL_D1) == 0 && (reg_now(0x28, 0, 0xCA) & 3) == 1, "ports re-applied");
}

static void test_tw2864(void)
{
    afe_dev_t d = one(0x0C, 0);
    afe_fmt_t f[AFE_MAX_INPUTS];
    all(f, AFE_FMT_CVBS_NTSC_D1);
    /* Hi3515 tw2864_device_video_init(NTSC): tbl_ntsc_tw2864_common per
     * channel (SDT 0x07: auto detection; CROP_HI 0x02, VACTIVE 0xF0), then
     * the 0x80-0xCF tables (0xCA = 0xAA: 4-channel on every port) and
     * 0xFA = 0x4A (108 MHz). */
    CHECK(afe_set_inputs(&d, f) == 0 && reg_now(0x28, 0, 0x3E) == 0x07 && reg_now(0x28, 0, 0x37) == 0x02 &&
              reg_now(0x28, 0, 0x39) == 0xF0 && reg_now(0x28, 0, 0xCA) == 0xAA && reg_now(0x28, 0, 0xFA) == 0x4A,
          "TW2864 NTSC");
    /* One clock pair (CLKP/CLKN, p95): every port at one clock. */
    afe_port_cfg_t p4 = { .mux = 4, .in = { 0, 1, 2, 3 }, .delay = -1 }, p2 = { .mux = 2, .in = { 0, 1 }, .delay = -1 };
    CHECK(afe_set_port(&d, 0, &p4) == 0 && afe_set_port(&d, 1, &p4) == 0, "4D1 on VD1 and VD2");
    CHECK(afe_set_port(&d, 2, &p2) == AFE_ECOMBO, "54 MHz beside 108 MHz on one clock");
    /* Detection with SDT on auto: STDNOW [6:4] (p68) 1 = PAL. */
    set_reg(0x28, 0, 0x10, 0x68);       /* HLOCK, SLOCK, VLOCK */
    set_reg(0x28, 0, 0x1E, 0x17);
    afe_status_t st;
    CHECK(afe_detect(&d, 1, &st) == 0 && st.fmt == AFE_FMT_CVBS_PAL_D1 && st.locked && !st.guessed && !st.novideo,
          "auto: PAL found");
    set_reg(0x28, 0, 0x1E, 0x87);       /* DETSTUS: detection in progress */
    CHECK(afe_detect(&d, 1, &st) == 0 && st.fmt == AFE_FMT_NONE, "still detecting");
    set_reg(0x28, 0, 0x1E, 0x37);       /* NTSC 4.43 */
    CHECK(afe_detect(&d, 1, &st) == 0 && st.fmt == AFE_FMT_CVBS_NTSC_D1, "NTSC 4.43 as NTSC");
}

static void test_tw2868(void)
{
    afe_dev_t d = one(0x1B, 1);
    afe_fmt_t f[AFE_MAX_INPUTS];
    all(f, AFE_FMT_CVBS_NTSC_D1);
    CHECK(d.caps->inputs == 8 && afe_set_inputs(&d, f) == 0, "TW2868 NTSC");
    /* HiSilicon's tw2868.c: each standard's channel registers in page 0
     * (VIN1-4) and page 1 (VIN5-8); page 1 0x65/0x66 = 0x54/0x76 (VD3:
     * VIN5-8), 0x67/0x68 = 0x10/0x32 (VD4: VIN1-4). */
    CHECK(reg_now(0x28, 0, 0x2E) == 0x00 && reg_now(0x28, 1, 0x2E) == 0x00 && reg_now(0x28, 1, 0x29) == 0xF0 &&
              reg_now(0x28, 1, 0x65) == 0x54 && reg_now(0x28, 1, 0x68) == 0x32 && fb.page_writes > 0,
          "two pages");
    /* VDMD (page 1 0x60) and its slots (0x61-0x68, p182): VD2 four of
     * VIN5-8 at 108 MHz, any input in any slot. */
    afe_port_cfg_t p = { .mux = 4, .in = { 4, 5, 6, 7 }, .delay = -1 };
    CHECK(afe_set_port(&d, 1, &p) == 0 && ((reg_now(0x28, 1, 0x60) >> 2) & 3) == 2 && reg_now(0x28, 1, 0x63) == 0x54 &&
              reg_now(0x28, 1, 0x64) == 0x76 && reg_now(0x28, 0, 0xFA) == 0x4A,
          "4D1 VIN5-8 on VD2");
    afe_port_cfg_t q = { .mux = 4, .in = { 7, 0, 5, 2 }, .delay = -1 };
    CHECK(afe_set_port(&d, 0, &q) == 0 && reg_now(0x28, 1, 0x61) == 0x07 && reg_now(0x28, 1, 0x62) == 0x25,
          "VDMD's slots take any input");
    /* Inputs 5-8: status and picture in page 1 (p62-p63). */
    set_reg(0x28, 1, 0x20, 0x80);      /* VIN7: VDLOSS */
    uint32_t m;
    CHECK(afe_video_loss(&d, &m) == 0 && m == 1u << 6, "VIN7 lost: %#x", m);
    CHECK(afe_pic_set(&d, 5, AFE_PIC_HUE, 60) == 0 && reg_now(0x28, 1, 0x16) == 10, "VIN6 hue in page 1: %#x",
          reg_now(0x28, 1, 0x16));
}

static void test_tw2960(void)
{
    afe_dev_t d = one(0x1C, 0);
    afe_fmt_t f[AFE_MAX_INPUTS];
    all(f, AFE_FMT_CVBS_PAL_D1);
    CHECK(afe_set_inputs(&d, f) == AFE_EUNSUP, "TW2960: no D1 in its driver");
    all(f, AFE_FMT_CVBS_PAL_960H);
    /* HiSilicon's tw2960.c PAL: SDT 0x07 (auto), CROP_HI 0x13, HDELAY
     * 0x08, HACTIVE 0xC0 (0x3C0 = 960), PLL 0x60 = 0x15 (27 MHz XTI). */
    CHECK(afe_set_inputs(&d, f) == 0 && reg_now(0x28, 0, 0x0E) == 0x07 && reg_now(0x28, 0, 0x07) == 0x13 &&
              reg_now(0x28, 0, 0x0B) == 0xC0 && reg_now(0x28, 0, 0x60) == 0x15,
          "TW2960 PAL 960H");
    afe_port_cfg_t p4 = { .mux = 4, .in = { 0, 1, 2, 3 }, .delay = -1 };
    CHECK(afe_port_rate_khz(&d, &p4) == 144000 && afe_set_port(&d, 0, &p4) == 0 && reg_now(0x28, 0, 0xFA) == 0x4A,
          "4x960H at 144 MHz (the driver's 0xFA 0x4A)");
    set_reg(0x28, 0, 0x00, 0x48);
    set_reg(0x28, 0, 0x0E, 0x07);      /* STDNOW 0: NTSC */
    afe_status_t st;
    CHECK(afe_detect(&d, 0, &st) == 0 && st.fmt == AFE_FMT_CVBS_NTSC_960H && !st.guessed, "auto: NTSC 960H");
}

static void test_tw2964(void)
{
    afe_dev_t d = one(0x1D, 0);
    afe_fmt_t f[AFE_MAX_INPUTS];
    all(f, AFE_FMT_CVBS_NTSC_960H);
    /* GM's tw2964_ntsc_960h_4ch(): 0x50 = 0xFF (WD1 decoders), 0x62 =
     * 0xF0, 0xF9 = 0x03, PLL restart 0x61 0xFF then 0x1F. */
    CHECK(afe_set_inputs(&d, f) == 0 && reg_now(0x28, 0, 0x50) == 0xFF && reg_now(0x28, 0, 0x62) == 0xF0 &&
              reg_now(0x28, 0, 0xF9) == 0x03 && reg_now(0x28, 0, 0x61) == 0x1F,
          "TW2964 NTSC 960H");
    all(f, AFE_FMT_CVBS_PAL_D1);
    CHECK(afe_set_inputs(&d, f) == 0 && reg_now(0x28, 0, 0x50) == 0x00 && reg_now(0x28, 0, 0x0E) == 0x01 &&
              reg_now(0x28, 0, 0x08) == 0x18,
          "TW2964 PAL D1: SDT 1, VDELAY 0x18 (tw2964_pal_common_init)");
    /* Forced standard: a locked input is at it; an unlocked one guessed
     * from DET50 (VIDSTAT [0], p63). */
    afe_status_t st;
    set_reg(0x28, 0, 0x30, 0x48);
    CHECK(afe_detect(&d, 3, &st) == 0 && st.fmt == AFE_FMT_CVBS_PAL_D1 && st.locked && !st.guessed, "locked");
    set_reg(0x28, 0, 0x30, 0x00);
    CHECK(afe_detect(&d, 3, &st) == 0 && st.fmt == AFE_FMT_CVBS_NTSC_D1 && st.guessed && !st.locked, "60 Hz guess");
    set_reg(0x28, 0, 0x30, 0x80);
    CHECK(afe_detect(&d, 3, &st) == 0 && st.novideo && st.fmt == AFE_FMT_NONE, "no video");
}

static void test_tw2968(void)
{
    afe_dev_t d = one(0x1E, 1);
    afe_fmt_t f[AFE_MAX_INPUTS];
    all(f, AFE_FMT_CVBS_PAL_960H);
    /* GM's tw2968_pal_960h_4ch(): page 0 and page 1 SDT 0x01, 0xE7 =
     * 0xAA (4x960H on every port), 0xE8-0xEF its slots. */
    CHECK(afe_set_inputs(&d, f) == 0 && reg_now(0x28, 0, 0x3E) == 0x01 && reg_now(0x28, 1, 0x3E) == 0x01 &&
              reg_now(0x28, 0, 0xE7) == 0xAA && reg_now(0x28, 0, 0xEA) == 0x54,
          "TW2968 PAL 960H");
    afe_port_cfg_t a = { .mux = 4, .in = { 0, 1, 2, 3 }, .delay = -1 }, b = { .mux = 4, .in = { 4, 5, 6, 7 }, .delay = -1 };
    CHECK(afe_set_port(&d, 0, &a) == 0 && afe_set_port(&d, 1, &b) == 0 && reg_now(0x28, 0, 0xE8) == 0x10 &&
              reg_now(0x28, 0, 0xEB) == 0x76 && reg_now(0x28, 0, 0xFA) == 0x4A,
          "8x960H on VD1, VD2 (GM's 0xE8 0x10, 0xEB 0x76, 0xFA 0x4A)");
    afe_port_cfg_t c = { .mux = 2, .in = { 0, 1 }, .delay = -1 };
    CHECK(afe_set_port(&d, 2, &c) == AFE_ECOMBO, "one clock for every port");
    /* The plan for a 16-channel 960H board of two: two 4-mux ports each. */
    afe_dev_t two[2] = { d, d };
    two[1].addr = 0x29;
    afe_plan_t pl;
    CHECK(afe_plan_ex(two, 2, "960H", 16, 0, AFE_SIG_NONE, 148500, 0, 4, &pl) == 0 && pl.mux == 4 && pl.nport == 4,
          "16x960H: 4-mux, two ports a chip");
}

static void test_picture(void)
{
    afe_dev_t d = one(0x18, 0);
    afe_fmt_t f[AFE_MAX_INPUTS];
    all(f, AFE_FMT_CVBS_PAL_D1);
    CHECK(afe_set_inputs(&d, f) == 0, "TW2865 PAL");
    CHECK(afe_pic_caps(&d) == ((1u << AFE_PIC_BRIGHTNESS) | (1u << AFE_PIC_CONTRAST) | (1u << AFE_PIC_SATURATION) |
                               (1u << AFE_PIC_HUE) | (1u << AFE_PIC_SHARPNESS)),
          "caps %#x", afe_pic_caps(&d));
    /* Input 3's registers at 0x21-0x26 (p64-p65). HiSilicon's set-up
     * leaves brightness 0xF8 (-8), contrast 0x64, sharpness 0x11, U and V
     * 0x80. */
    CHECK(afe_pic_set(&d, 2, AFE_PIC_BRIGHTNESS, 60) == 0 && reg_now(0x28, 0, 0x21) == 0x0C, "brightness -8 + 20: %#x",
          reg_now(0x28, 0, 0x21));
    CHECK(afe_pic_set(&d, 2, AFE_PIC_CONTRAST, 40) == 0 && reg_now(0x28, 0, 0x22) == 0x64 - 20, "contrast");
    CHECK(afe_pic_set(&d, 2, AFE_PIC_SATURATION, 55) == 0 && reg_now(0x28, 0, 0x24) == 0x8A &&
              reg_now(0x28, 0, 0x25) == 0x8A,
          "saturation: U and V, as HiSilicon's TW2865_SET_IMAGE_ADJUST");
    CHECK(afe_pic_set(&d, 2, AFE_PIC_SHARPNESS, 80) == 0 && reg_now(0x28, 0, 0x23) == 0x1B,
          "sharpness [3:0] (p64), [7:4] kept: %#x", reg_now(0x28, 0, 0x23));
    CHECK(afe_pic_set(&d, 2, AFE_PIC_HUE, 0) == 0 && reg_now(0x28, 0, 0x26) == 0xCE, "hue -50: %#x",
          reg_now(0x28, 0, 0x26));
    CHECK(afe_pic_set(&d, 2, AFE_PIC_U_GAIN, 60) == AFE_EUNSUP, "no separate U gain");
    /* A format's set-up writes the registers again: the adjustments follow. */
    CHECK(afe_set_inputs(&d, f) == 0 && reg_now(0x28, 0, 0x21) == 0x0C && reg_now(0x28, 0, 0x25) == 0x8A,
          "kept through a set-up");
}

int main(void)
{
    test_probe();
    test_tw2865();
    test_tw2864();
    test_tw2868();
    test_tw2960();
    test_tw2964();
    test_tw2968();
    test_picture();
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
