/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_afe_techpoint.c — the Techpoint decoders (src/platform/afe) on the
 * fake I2C bus of test_afe.c (copied: Nextchip chips at 0x30-0x33 banked
 * by 0xFF, Techpoint ones at 0x44-0x47 paged by 0x40, page 4 writing all
 * four channels, 0x40 and up global, 0xFD-0xFF the read-only ID).
 * Sources, cited per check:
 *  "tp2823": HiSilicon's Hi3521A SDK V1.0.5.0 mpp/extdrv/tp2823, Techpoint's
 *    "TP2802 Linux Module" 0.3.4 (OpenIPC/openhisilicon kernel/tp2823/
 *    hi3521a, 30bfcf7): TP2802C/D, TP2822, TP2823;
 *  "tp2825b": Techpoint's TP2825B driver 0.0.8, artinchip/luban 13fa021
 *    source/linux-5.10/drivers/media/i2c/tp2825b: TP2825B, TP2850, TP2860;
 *  "rk": rockchip-linux/kernel develop-5.10 95a3ad8,
 *    drivers/media/i2c/techpoint: TP2855, TP2815, TP9930. */
#include <stdio.h>
#include <string.h>

#include "afe.h"

static int g_fail, g_checks;
#define CHECK(cond, ...) do { ++g_checks; if (!(cond)) { ++g_fail; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

/* ---- the fake bus ----------------------------------------------------------- */

typedef struct {
    int present;
    int tp;                 /* Techpoint: page register 0x40, global from 0x40 up (kept in page 31) */
    uint8_t bank;
    uint8_t regs[32][256];
} fake_chip_t;

typedef struct {
    uint8_t addr, bank, reg, val;   /* a pause: addr 0, reg 0xFF, val its ms */
} wlog_t;

typedef struct {
    fake_chip_t chip[8];
    int nack_absent;        /* i2c-dev: an absent device fails; gpioi2c: reads 0xFF */
    wlog_t log[32768];
    int nlog;
    int bank_writes, reads, sleeps;
} fake_bus_t;

static fake_bus_t fb;

static int chip_idx(uint8_t addr)
{
    if (addr >= 0x30 && addr <= 0x33) return addr - 0x30;
    if (addr >= 0x44 && addr <= 0x47) return 4 + addr - 0x44;
    return -1;
}

static fake_chip_t *chip_at(uint8_t addr)
{
    int i = chip_idx(addr);
    return i >= 0 && fb.chip[i].present ? &fb.chip[i] : NULL;
}

/* Where (page, reg) of a chip lives in the fake. */
static uint8_t *cell(fake_chip_t *c, uint8_t bank, uint8_t reg)
{
    if (c->tp && reg >= 0x40) return &c->regs[31][reg];
    return &c->regs[bank & 31][reg];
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
    if (c->tp) *val = reg == 0x40 ? c->bank : *cell(c, c->bank == 4 ? 0 : c->bank, reg);
    else *val = reg == 0xFF ? c->bank : c->regs[c->bank & 31][reg];
    return 0;
}

static int f_write(void *ctx, uint8_t addr, uint8_t reg, uint8_t val)
{
    (void)ctx;
    fake_chip_t *c = chip_at(addr);
    if (!c) return fb.nack_absent ? -1 : 0;
    if (fb.nlog < (int)(sizeof fb.log / sizeof fb.log[0]))
        fb.log[fb.nlog++] = (wlog_t){ addr, c->bank, reg, val };
    if (reg == (c->tp ? 0x40 : 0xFF)) {
        c->bank = val;
        ++fb.bank_writes;
    } else if (c->tp && reg >= 0xFD) {
        /* the ID: read-only */
    } else if (c->tp && reg < 0x40 && c->bank == 4) {
        for (int pg = 0; pg <= 4; ++pg) c->regs[pg][reg] = val;     /* page 4: all four channels */
    } else {
        *cell(c, c->bank, reg) = val;
    }
    return 0;
}

static void f_sleep(void *ctx, unsigned ms)
{
    (void)ctx;
    if (fb.nlog < (int)(sizeof fb.log / sizeof fb.log[0]))
        fb.log[fb.nlog++] = (wlog_t){ 0, 0, 0xFF, (uint8_t)ms };
    ++fb.sleeps;
}

static const afe_i2c_ops_t fake_ops = { f_read, f_write, NULL, f_sleep };
static afe_bus_t bus = { &fake_ops, NULL };

static void fake_reset(void)
{
    memset(&fb, 0, sizeof fb);
}

static void fake_log_clear(void)
{
    fb.nlog = 0;
    fb.bank_writes = 0;
    fb.reads = 0;
    fb.sleeps = 0;
}

/* Index in the log of the first write of `val` to (bank, reg) at addr at
 * or after `from`, -1 when none. */
static int find_w(int from, uint8_t addr, uint8_t bank, uint8_t reg, uint8_t val)
{
    for (int i = from < 0 ? 0 : from; i < fb.nlog; ++i)
        if (fb.log[i].addr == addr && fb.log[i].bank == bank && fb.log[i].reg == reg && fb.log[i].val == val)
            return i;
    return -1;
}

/* A Nextchip chip answering with its ID (bank 0 0xF4). */
static void fake_nvp(uint8_t addr, uint8_t id)
{
    fake_chip_t *c = &fb.chip[addr - 0x30];
    c->present = 1;
    c->regs[0][0xF4] = id;
}

/* A Techpoint chip: 0xFE 0x28 and its part at 0xFF, revision at 0xFD. */
static void fake_tp(uint8_t addr, uint8_t part, uint8_t rev)
{
    fake_chip_t *c = &fb.chip[chip_idx(addr)];
    c->present = 1;
    c->tp = 1;
    c->regs[31][0xFE] = 0x28;
    c->regs[31][0xFF] = part;
    c->regs[31][0xFD] = rev;
}

static uint8_t reg_now(uint8_t addr, uint8_t bank, uint8_t reg)
{
    return *cell(&fb.chip[chip_idx(addr)], bank, reg);
}

/* A Techpoint chip identified and initialised, its log cleared. */
static afe_dev_t tp_chip(uint8_t addr, uint8_t part, uint8_t rev)
{
    afe_dev_t d;
    memset(&d, 0, sizeof d);
    fake_reset();
    fake_tp(addr, part, rev);
    int rc = afe_identify(&bus, addr, &d);
    CHECK(rc == 0, "identify part %#x: %s", part, afe_strerror(rc));
    if (!rc) CHECK(afe_init(&d) == 0, "init %s", afe_name(&d));
    return d;
}

static int no_write_at_tp(void)
{
    for (int i = 0; i < fb.nlog; ++i)
        if (fb.log[i].addr >= 0x44) return 0;
    return 1;
}

/* The register of the last write at addr. */
static int last_pic(uint8_t addr)
{
    for (int i = fb.nlog - 1; i >= 0; --i)
        if (fb.log[i].addr == addr && fb.log[i].reg != 0x40) return fb.log[i].reg;
    return -1;
}

static void all(afe_fmt_t *fmts, afe_fmt_t f)
{
    for (int i = 0; i < AFE_MAX_INPUTS; ++i) fmts[i] = f;
}


/* ---- formats and identification ---------------------------------------- */

static void test_formats(void)
{
    for (int f = 0; f < AFE_FMT_COUNT; ++f)
        CHECK(afe_fmt_by_id(afe_fmt_info((afe_fmt_t)f)->id) == (afe_fmt_t)f, "id round trip %d", f);
    /* tp2825B.h: TP2802_4M15 2688x1520@15, TP2802_3M18 2048x1536@18.75,
     * TP2802_QHD30 2560x1440, TP2802_8M12 3840x2160@12.5. */
    const afe_fmt_info_t *i = afe_fmt_info(AFE_FMT_TVI_4M15);
    CHECK(i->w == 2688 && i->h == 1520 && i->fps_num == 15 && i->signal == AFE_SIG_TVI, "TVI 4M15");
    i = afe_fmt_info(AFE_FMT_TVI_3M18);
    CHECK(i->w == 2048 && i->fps_num == 75 && i->fps_den == 4, "TVI 3M18.75");
    i = afe_fmt_info(AFE_FMT_CVI_4M30);
    CHECK(i->w == 2560 && i->h == 1440 && i->signal == AFE_SIG_CVI && !strcmp(i->name, "4MP"), "CVI 4M30");
    i = afe_fmt_info(AFE_FMT_CVI_8M12);
    CHECK(i->fps_num == 25 && i->fps_den == 2 && !strcmp(i->name, "8MP"), "CVI 8M12.5");
    CHECK(AFE_FMT_COUNT > 32 && AFE_FMT_BIT(AFE_FMT_CVI_8M15) != 0 &&
              (AFE_FMT_BIT(AFE_FMT_CVI_8M15) >> 32) != 0, "the masks hold formats past 31");
}

static void test_probe(void)
{
    static const struct {
        uint8_t part, rev;
        afe_chip_t chip;
        const char *name;
        int inputs, ports;
    } k[] = {
        /* tp2823 tp2802_module_init: id = 0xFF << 8 | 0xFD; TP2802C 0x0200,
         * TP2802D 0x0201, TP2822 0x2200. */
        { 0x02, 0x00, AFE_CHIP_TP2802, "TP2802C", 4, 2 },
        { 0x02, 0x01, AFE_CHIP_TP2802, "TP2802D", 4, 2 },
        { 0x22, 0x00, AFE_CHIP_TP2822, "TP2822", 4, 2 },
        { 0x23, 0x00, AFE_CHIP_TP2823, "TP2823", 4, 2 },
        /* tp2825b tp2802_module_init: 0xFE << 8 | 0xFF, TP2825B 0x2825,
         * TP2850 0x2850 ("TP2850/TP9950"), TP2860 0x2860. */
        { 0x25, 0x00, AFE_CHIP_TP2825, "TP2825B", 1, 1 },
        { 0x50, 0x00, AFE_CHIP_TP2850, "TP2850/TP9950", 1, 1 },
        { 0x60, 0x00, AFE_CHIP_TP2860, "TP2860/TP9951", 1, 1 },
        /* rk check_chip_id: TP2855 0x55, TP2815 0x15, TP9930 0x32. */
        { 0x55, 0x00, AFE_CHIP_TP2855, "TP2855", 4, 0 },
        { 0x15, 0x00, AFE_CHIP_TP2815, "TP2815", 4, 0 },
        { 0x32, 0x00, AFE_CHIP_TP9930, "TP9930", 4, 1 },
    };
    afe_dev_t devs[AFE_MAX_CHIPS];
    for (unsigned i = 0; i < sizeof k / sizeof k[0]; ++i) {
        fake_reset();
        fake_tp(0x46, k[i].part, k[i].rev);
        int n = afe_probe(&bus, devs, AFE_MAX_CHIPS);
        CHECK(n == 1 && devs[0].addr == 0x46 && devs[0].caps->chip == k[i].chip &&
                  !strcmp(afe_name(&devs[0]), k[i].name) && devs[0].caps->inputs == k[i].inputs &&
                  devs[0].caps->ports == k[i].ports,
              "part %#x rev %d: %s", k[i].part, k[i].rev, n == 1 ? afe_name(&devs[0]) : "none");
        CHECK(no_write_at_tp(), "part %#x: only reads at a Techpoint address", k[i].part);
    }
    /* No usable source: not driven (docs/afe.md, "Techpoint"). */
    static const uint8_t none[] = { 0x24, 0x27, 0x52, 0x54, 0x56 };
    for (unsigned i = 0; i < sizeof none; ++i) {
        fake_reset();
        fake_tp(0x44, none[i], 0);
        CHECK(afe_probe(&bus, devs, AFE_MAX_CHIPS) == 0, "part %#x not driven", none[i]);
    }
    /* A Techpoint ID never read at a Nextchip address, and the two
     * families side by side. */
    fake_reset();
    fake_nvp(0x30, 0x84);
    fake_tp(0x47, 0x25, 0);
    CHECK(afe_probe(&bus, devs, AFE_MAX_CHIPS) == 2 && devs[0].caps->chip == AFE_CHIP_NVP6124 &&
              devs[1].caps->chip == AFE_CHIP_TP2825, "NVP6124 at 0x30, TP2825B at 0x47");
    fake_reset();
    fake_nvp(0x31, 0x00);
    fb.chip[1].regs[0][0xFE] = 0x28;
    fb.chip[1].regs[0][0xFF] = 0x55;
    CHECK(afe_probe(&bus, devs, AFE_MAX_CHIPS) == 0, "Techpoint's ID at a Nextchip address: nothing");
}

/* ---- TP2822, TP2823's additions, TP2802C/D (tp2823) ----------------------- */

static void test_tp2822(void)
{
    afe_dev_t d = tp_chip(0x44, 0x22, 0);
    /* tp2802_comm_init(), TP2822, MUX_1CH: 0x02 0xC2 (BT.656 header), 0x22
     * 0x38, 0x39 0x00, 0x3D 0x08 then 0x00 (all-channel reset), 0xF6/0xF7
     * TP282x_output 0x00/0x11; module init: PLL reset 10 ms. */
    CHECK(find_w(0, 0x44, 4, 0x02, 0xC2) >= 0 && find_w(0, 0x44, 4, 0x22, 0x38) >= 0 &&
              find_w(0, 0x44, 4, 0x3D, 0x08) >= 0 && reg_now(0x44, 4, 0x3D) == 0x00 &&
              reg_now(0x44, 4, 0xF7) == 0x11 && fb.sleeps == 1,
          "TP2822 comm_init MUX_1CH");
    CHECK(find_w(0, 0x44, 4, 0x23, 0x44) < 0, "not the TP2823's 0x23 0x44");
    afe_fmt_t f[AFE_MAX_INPUTS];
    all(f, AFE_FMT_TVI_1080P25);
    fake_log_clear();
    CHECK(afe_set_inputs(&d, f) == 0, "TVI 1080P25");
    /* tbl_tp2802_1080p25_raster at 0x15; tp282x_SYSCLK_V1 0x35 0x05 and
     * 0xF5 bits cleared; no TP2823_V1_DataSet (its 0x0C 0x43). */
    for (int ch = 0; ch < 4; ++ch)
        CHECK(reg_now(0x44, (uint8_t)ch, 0x15) == 0x03 && reg_now(0x44, (uint8_t)ch, 0x1D) == 0x50 &&
                  reg_now(0x44, (uint8_t)ch, 0x35) == 0x05, "TP2822 1080P25 ch%d", ch);
    CHECK((reg_now(0x44, 4, 0xF5) & 0x0F) == 0, "SYSCLK_V1");
    for (int i = 0; i < fb.nlog; ++i)
        if (fb.log[i].reg == 0x0C) {
            CHECK(0, "a TP2823 data set write on the TP2822");
            break;
        }
    /* tbl_tp2802_720p60_raster: 0x1C 0x06, 0x1D 0x72. */
    all(f, AFE_FMT_TVI_720P60);
    CHECK(afe_set_inputs(&d, f) == 0 && reg_now(0x44, 2, 0x1C) == 0x06 && reg_now(0x44, 2, 0x1D) == 0x72,
          "TVI 720P60 raster");
    all(f, AFE_FMT_CVBS_PAL_960H);
    CHECK(afe_set_inputs(&d, f) == AFE_EUNSUP, "no SD on the TP2822 (the watchdog's SD branch is the TP2823's)");
    /* Ports as the TP2823's: 720P60 is 148.5 MHz, so one a port. */
    all(f, AFE_FMT_TVI_720P60);
    afe_set_inputs(&d, f);
    afe_port_cfg_t one = { .mux = 1, .in = { 2 }, .delay = -1 }, two = { .mux = 2, .in = { 0, 1 }, .delay = -1, .dual_edge = 1 };
    CHECK(afe_set_port(&d, 1, &one) == 0 && reg_now(0x44, 4, 0xF7) == 0x22, "720P60 MUX_1CH: 0xF7 channel 3 (0x22, as the TP2823)");
    CHECK(afe_port_check(&d, 0, &two) == AFE_ECOMBO, "2x720P60 needs DDR_2CH: not with the other port's MUX_1CH");
    /* The watchdog's loss and format: 0x01 bit 7; 0x03 [3:0] 1 720P50. */
    fb.chip[4].regs[1][0x01] = 0x68;
    fb.chip[4].regs[1][0x03] = 0x01;
    fb.chip[4].regs[2][0x01] = 0x80;
    afe_status_t st;
    uint32_t loss;
    CHECK(afe_detect(&d, 1, &st) == 0 && st.fmt == AFE_FMT_TVI_720P50 && st.locked && !st.novideo, "720P50 found");
    fb.chip[4].regs[1][0x03] = 0x06;
    CHECK(afe_detect(&d, 1, &st) == 0 && st.fmt == AFE_FMT_NONE, "SD: none on the TP2822");
    CHECK(afe_video_loss(&d, &loss) == 0 && (loss & 4) && !(loss & 2), "loss mask %#x", loss);
}

static void test_tp2823_more(void)
{
    afe_dev_t d = tp_chip(0x45, 0x23, 0);
    afe_fmt_t f[AFE_MAX_INPUTS];
    all(f, AFE_FMT_TVI_720P50);
    fake_log_clear();
    /* tp2802_set_video_mode(720P50): tbl_tp2802_720p50_raster 0x1C 0x07
     * 0x1D 0xBC; TP2823_V1_DataSet 0x0C 0x43. */
    CHECK(afe_set_inputs(&d, f) == 0 && reg_now(0x45, 3, 0x1C) == 0x07 && reg_now(0x45, 3, 0x1D) == 0xBC &&
              reg_now(0x45, 3, 0x0C) == 0x43, "TP2823 TVI 720P50");
    afe_port_cfg_t p = { .mux = 2, .in = { 0, 1 }, .delay = -1, .dual_edge = 1 };
    CHECK(afe_port_rate_khz(&d, &p) == 297000 && afe_port_check(&d, 0, &p) == 0, "2x720P50: DDR_2CH");
}

static void test_tp2802(void)
{
    afe_dev_t d = tp_chip(0x44, 0x02, 0);
    /* TP2802C comm_init: 0x06 0xC0 ("8bit BT1120 mode only"),
     * tbl_tp2802_common_pll at 0x42, tbl_tp2802_common_oe's first 4 at
     * 0x4B (0x10 0x32 0x0F 0xFF). */
    CHECK(find_w(0, 0x44, 4, 0x06, 0xC0) >= 0 && reg_now(0x44, 4, 0x43) == 0x12 && reg_now(0x44, 4, 0x4B) == 0x10 &&
              reg_now(0x44, 4, 0x4C) == 0x32 && find_w(0, 0x44, 4, 0x23, 0x50) < 0, "TP2802C comm_init");
    afe_fmt_t f[AFE_MAX_INPUTS];
    all(f, AFE_FMT_TVI_720P30);
    fake_log_clear();
    /* tp2802_set_video_mode(720P30) alone: raster 0x1C 0x0C 0x1D 0xE4,
     * 0x02 [2:0] 2; no SYSCLK (0xF5, 0x35 untouched). */
    CHECK(afe_set_inputs(&d, f) == 0 && reg_now(0x44, 1, 0x1C) == 0x0C && reg_now(0x44, 1, 0x1D) == 0xE4 &&
              (reg_now(0x44, 1, 0x02) & 7) == 2, "TP2802 720P30");
    for (int i = 0; i < fb.nlog; ++i)
        if (fb.log[i].reg == 0xF5 || fb.log[i].reg == 0x35) {
            CHECK(0, "a SYSCLK write on the TP2802");
            break;
        }
    afe_port_cfg_t p = { .mux = 2, .in = { 2, 3 }, .delay = -1 };
    CHECK(afe_set_port(&d, 1, &p) == 0, "channels 3/4 on the second port");
    p.in[0] = 3, p.in[1] = 2;
    CHECK(afe_port_check(&d, 1, &p) == AFE_EUNSUP, "only the load's slot order");
    all(f, AFE_FMT_TVI_1080P25);
    CHECK(afe_set_inputs(&d, f) == AFE_ECOMBO, "2x1080P at 148.5 MHz: no");
    CHECK(afe_set_inputs(&d, (afe_fmt_t[AFE_MAX_INPUTS]){ AFE_FMT_CVBS_PAL_960H }) == AFE_EUNSUP, "TVI only");
    /* TP2802D: its own comm_init (0x23 0x50, 0x4D 0x0F, 0x4E 0xFF). */
    d = tp_chip(0x44, 0x02, 1);
    CHECK(!strcmp(afe_name(&d), "TP2802D") && find_w(0, 0x44, 4, 0x23, 0x50) >= 0 && reg_now(0x44, 4, 0x4E) == 0xFF,
          "TP2802D comm_init");
}

/* ---- TP2825B, TP2850, TP2860 (tp2825b) ------------------------------------- */

static void test_tp2825(void)
{
    afe_dev_t d = tp_chip(0x44, 0x25, 0);
    /* tp2802_comm_init, TP2825B: 0x35 0x25, 0xFD 0x80, 0xFA 0x03, the
     * default mode (PAL: 0x02 0xCF), TP2825B_output MUX656_8BIT: page 8
     * 0x08 0xF0, 0x4C 0x40, 0x4E 0x05, 0xF6/0xF7 0x00. */
    CHECK(find_w(0, 0x44, 0, 0xFA, 0x03) >= 0 && find_w(0, 0x44, 0, 0x02, 0xCF) >= 0 &&
              reg_now(0x44, 8, 0x08) == 0xF0 && reg_now(0x44, 0, 0x4C) == 0x40 && reg_now(0x44, 0, 0x4E) == 0x05,
          "TP2825B comm_init, BT.656 8-bit");
    afe_fmt_t f[AFE_MAX_INPUTS] = { AFE_FMT_AHD_1080P25 };
    fake_log_clear();
    /* 1080P25 STD_HDA: TP2825B_V1_DataSet then TP2825B_A1080P25_DataSet
     * (0x0D 0x73, 0x20 0x3C, 0x30-0x32 0xA5 0x86 0xFB; the same values as
     * rk tp2855_set_channel_reso's "def ahd config"), 0x02 0xC8 with bit 2
     * (TP2825B_Set_REG0X02 then the data set), SYSCLK_V1 page 8 0x13 0x04,
     * soft reset 0x06 bit 7. */
    CHECK(afe_set_inputs(&d, f) == 0 && reg_now(0x44, 0, 0x0D) == 0x73 && reg_now(0x44, 0, 0x20) == 0x3C &&
              reg_now(0x44, 0, 0x30) == 0xA5 && reg_now(0x44, 0, 0x31) == 0x86 && reg_now(0x44, 0, 0x32) == 0xFB &&
              reg_now(0x44, 0, 0x02) == 0xCC && reg_now(0x44, 8, 0x13) == 0x04 && (reg_now(0x44, 0, 0x06) & 0x80),
          "AHD 1080P25");
    /* STD_HDC 1080P25: TP2826_C1080P25_DataSet, then the raster 0x15 0x13
     * 0x16 0x60 0x1C 0x09 0x1D 0x60. */
    f[0] = AFE_FMT_CVI_1080P25;
    CHECK(afe_set_inputs(&d, f) == 0 && reg_now(0x44, 0, 0x16) == 0x60 && reg_now(0x44, 0, 0x1C) == 0x09 &&
              reg_now(0x44, 0, 0x1D) == 0x60, "CVI 1080P25");
    /* PAL: 0x02 0xCF, 0x35 bit 6 (960 wide). */
    f[0] = AFE_FMT_CVBS_PAL_960H;
    CHECK(afe_set_inputs(&d, f) == 0 && reg_now(0x44, 0, 0x02) == 0xCF && (reg_now(0x44, 0, 0x35) & 0x40),
          "PAL 960H");
    /* 8M15 TVI: 0x02 0xD8, 0x35 0x18 | 0x40 (SYSCLK_V3 for BT.656), 0x36 0xCA. */
    f[0] = AFE_FMT_TVI_8M15;
    CHECK(afe_set_inputs(&d, f) == 0 && reg_now(0x44, 0, 0x02) == 0xD8 && reg_now(0x44, 0, 0x35) == 0x58 &&
              reg_now(0x44, 0, 0x36) == 0xCA, "TVI 8M15");
    afe_port_cfg_t p = { .mux = 1, .in = { 0 }, .delay = -1 };
    CHECK(afe_port_rate_khz(&d, &p) == 297000 && afe_set_port(&d, 0, &p) == 0, "8M15 at 297 MHz, one port");
    f[0] = AFE_FMT_AHD_720P25;
    CHECK(afe_set_inputs(&d, f) == 0 && afe_port_rate_khz(&d, &p) == 74250, "AHD 720P25 at 74.25 MHz");
    p.mux = 2;
    CHECK(afe_port_check(&d, 0, &p) != 0, "one channel: no multiplexing");
    CHECK(afe_set_inputs(&d, (afe_fmt_t[AFE_MAX_INPUTS]){ AFE_FMT_AHD_5M12 }) == 0, "AHD 5M12.5");
    CHECK(afe_set_inputs(&d, (afe_fmt_t[AFE_MAX_INPUTS]){ AFE_FMT_CVBS_PAL_D1 }) == AFE_EUNSUP, "no 720H");

    /* Detection: 0x2F 0x09, then 0x04's code; 0x01 bit 7 loss, 0x60 locked. */
    afe_status_t st;
    uint32_t loss;
    fake_chip_t *c = &fb.chip[4];
    c->regs[0][0x01] = 0x80;
    CHECK(afe_detect(&d, 0, &st) == 0 && st.novideo && afe_video_loss(&d, &loss) == 0 && loss == 1, "no video");
    c->regs[0][0x01] = 0x64;
    c->regs[0][0x04] = 0x7B;
    fake_log_clear();
    CHECK(afe_detect(&d, 0, &st) == 0 && st.fmt == AFE_FMT_TVI_720P25 && st.locked && !st.guessed &&
              find_w(0, 0x44, 0, 0x2F, 0x09) >= 0, "0x7B, TVI (0x01 bit 2): TVI 720P25");
    c->regs[0][0x01] = 0x60;
    c->regs[31][0x94] = 0xFF;
    CHECK(afe_detect(&d, 0, &st) == 0 && st.fmt == AFE_FMT_CVI_720P25, "0x94 0xFF: CVI");
    c->regs[31][0x94] = 0x5A;
    CHECK(afe_detect(&d, 0, &st) == 0 && st.fmt == AFE_FMT_AHD_720P25 && !st.guessed, "0x94 else: AHD");
    c->regs[0][0x04] = 0x52;
    c->regs[0][0x01] = 0x64;
    CHECK(afe_detect(&d, 0, &st) == 0 && st.fmt == AFE_FMT_TVI_1080P25 && st.guessed, "0x52: 1080P25 or 8M12");
    c->regs[0][0x04] = 0x3A;
    c->regs[0][0x01] = 0x60;
    CHECK(afe_detect(&d, 0, &st) == 0 && st.fmt == AFE_FMT_AHD_5M20, "0x3A, 0x04 > 0x30 under 0x2F 0x0F: AHD 5M20");
    c->regs[0][0x04] = 0x94;
    CHECK(afe_detect(&d, 0, &st) == 0 && st.fmt == AFE_FMT_CVBS_PAL_960H, "0x94: PAL");
    /* Picture: BRIGHTNESS 0x10 .. SHARPNESS 0x14 in page 0. */
    CHECK(afe_pic_set(&d, 0, AFE_PIC_HUE, 60) == 0 && last_pic(0x44) == 0x13, "hue at 0x13");
}

static void test_tp2850_2860(void)
{
    afe_dev_t d = tp_chip(0x45, 0x50, 0);
    /* TP2850 comm_init: 0x41 0x00 (DEFAULT_VIN_CH), 0xF0 0x10, 0xFA 0x83;
     * TP2850_output MUX656_8BIT (0x4C 0x40, 0x4E 0x05). */
    CHECK(find_w(0, 0x45, 0, 0x41, 0x00) >= 0 && find_w(0, 0x45, 0, 0xFA, 0x83) >= 0 &&
              reg_now(0x45, 0, 0x4C) == 0x40, "TP2850 comm_init");
    d = tp_chip(0x45, 0x60, 0);
    /* TP2860 comm_init: 0xD8 0x85; TP2860_output MUX656_8BIT: page 8
     * 0x00 0x44, 0x02-0x06 0xB0; 0x4E 0x1D, 0xFA 0x88. */
    CHECK(find_w(0, 0x45, 0, 0xD8, 0x85) >= 0 && reg_now(0x45, 8, 0x00) == 0x44 && reg_now(0x45, 8, 0x06) == 0xB0 &&
              reg_now(0x45, 0, 0x4E) == 0x1D, "TP2860 comm_init, BT.656");
    afe_fmt_t f[AFE_MAX_INPUTS] = { AFE_FMT_AHD_1080P30 };
    fake_log_clear();
    /* STD_HDA on the TP2860: TP2860_A1080P30_DataSet and
     * TP2860_SYSCLK_A1080P, not the TP2825B's (page 8 0x13 0x04). */
    CHECK(afe_set_inputs(&d, f) == 0 && find_w(0, 0x45, 8, 0x13, 0x04) < 0, "TP2860 AHD 1080P30: its own SYSCLK");
}

/* ---- TP2855, TP2815, TP9930 (rk) ------------------------------------------- */

static void test_tp2855(void)
{
    afe_dev_t d = tp_chip(0x44, 0x55, 0);
    CHECK(fb.nlog == 0, "init: nothing (the driver's load is its MIPI set-up)");
    afe_fmt_t f[AFE_MAX_INPUTS] = { AFE_FMT_AHD_1080P25, AFE_FMT_NONE, AFE_FMT_AHD_720P25, AFE_FMT_NONE };
    fb.chip[4].regs[31][0xF5] = 0x01;
    CHECK(afe_set_inputs(&d, f) == 0, "1080P25 on 1, 720P25 on 3");
    /* tp2855_set_channel_reso: 1080P25 clears SYS_MODE[0] in 0xF5, ends
     * with 0x0D 0x73; 720P25 sets SYS_MODE[2], 0x02 0x46, 0x30 0x9E. */
    CHECK(reg_now(0x44, 0, 0x0D) == 0x73 && reg_now(0x44, 0, 0x02) == 0x44 && reg_now(0x44, 2, 0x02) == 0x46 &&
              reg_now(0x44, 2, 0x30) == 0x9E && reg_now(0x44, 0, 0xF5) == 0x04, "per channel, 0xF5 %#x",
          reg_now(0x44, 0, 0xF5));
    afe_port_cfg_t p = { .mux = 1, .in = { 0 }, .delay = -1 };
    CHECK(afe_set_port(&d, 0, &p) == AFE_EINVAL, "no port: MIPI CSI-2 only");
    fb.chip[4].regs[3][0x01] = 0x60;
    fb.chip[4].regs[3][0x03] = 0x03;
    afe_status_t st;
    CHECK(afe_detect(&d, 3, &st) == 0 && st.fmt == AFE_FMT_AHD_1080P25 && st.guessed && st.locked, "0x03 3: 1080P25");
    CHECK(afe_pic_caps(&d) == 0, "no picture registers in the source");
    d = tp_chip(0x44, 0x15, 0);
    CHECK(d.caps->chip == AFE_CHIP_TP2815 && afe_set_inputs(&d, f) == 0, "TP2815: the TP2855's code");
}

static void test_tp9930(void)
{
    afe_dev_t d = tp_chip(0x46, 0x32, 0);
    afe_fmt_t f[AFE_MAX_INPUTS];
    all(f, AFE_FMT_AHD_1080P25);
    CHECK(afe_set_inputs(&d, f) == 0, "AHD 1080P25");
    /* common_setting_148M_1080p_25fps_regs: page 4 0x0D 0x73, channel IDs
     * 0x34 0x10-0x13, output 0xF6 0x10, 0xFA 0x88. */
    CHECK(reg_now(0x46, 2, 0x0D) == 0x73 && reg_now(0x46, 3, 0x34) == 0x13 && reg_now(0x46, 0, 0xF6) == 0x10 &&
              reg_now(0x46, 0, 0xFA) == 0x88, "1080P25 table");
    afe_port_cfg_t p = { .mux = 4, .in = { 0, 1, 2, 3 }, .delay = -1 };
    CHECK(afe_port_rate_khz(&d, &p) == 297000 && afe_set_port(&d, 0, &p) == 0, "four on one BT.1120 bus, 297 MHz");
    f[1] = AFE_FMT_AHD_720P25;
    CHECK(afe_set_inputs(&d, f) == AFE_ECOMBO, "one format for the chip");
    all(f, AFE_FMT_AHD_720P30);
    afe_set_port(&d, 0, NULL);
    CHECK(afe_set_inputs(&d, f) == 0 && reg_now(0x46, 0, 0xFA) != 0x88 && afe_port_rate_khz(&d, &p) == 148500,
          "720P30 at 148.5 MHz");
}

int main(void)
{
    test_formats();
    test_probe();
    test_tp2822();
    test_tp2823_more();
    test_tp2802();
    test_tp2825();
    test_tp2850_2860();
    test_tp2855();
    test_tp9930();
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
