/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_afe.c — the analog front end (src/platform/afe) on a fake I2C bus:
 * up to four chips at 0x30-0x33, each a 16-bank register file that
 * follows writes to 0xFF, serves reads and logs every write. Per chip:
 * the probe by ID, the register writes a format and a port need checked
 * against the datasheet (pN: its PDF page), detection and video loss from
 * the status registers, bank selection, and two chips on one bus. */
#include <stdio.h>
#include <string.h>

#include "afe.h"

static int g_fail, g_checks;
#define CHECK(cond, ...) do { ++g_checks; if (!(cond)) { ++g_fail; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

/* ---- the fake bus ----------------------------------------------------------- */

typedef struct {
    int present;
    uint8_t bank;
    uint8_t regs[16][256];
} fake_chip_t;

typedef struct {
    uint8_t addr, bank, reg, val;
} wlog_t;

typedef struct {
    fake_chip_t chip[4];
    int nack_absent;        /* i2c-dev: an absent device fails; gpioi2c: reads 0xFF */
    wlog_t log[16384];
    int nlog;
    int bank_writes, reads;
} fake_bus_t;

static fake_bus_t fb;

static fake_chip_t *chip_at(uint8_t addr)
{
    if (addr < 0x30 || addr > 0x33 || !fb.chip[addr - 0x30].present) return NULL;
    return &fb.chip[addr - 0x30];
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
    *val = reg == 0xFF ? c->bank : c->regs[c->bank & 15][reg];
    return 0;
}

static int f_write(void *ctx, uint8_t addr, uint8_t reg, uint8_t val)
{
    (void)ctx;
    fake_chip_t *c = chip_at(addr);
    if (!c) return fb.nack_absent ? -1 : 0;
    if (fb.nlog < (int)(sizeof fb.log / sizeof fb.log[0]))
        fb.log[fb.nlog++] = (wlog_t){ addr, c->bank, reg, val };
    if (reg == 0xFF) {
        c->bank = val;
        ++fb.bank_writes;
    } else {
        c->regs[c->bank & 15][reg] = val;
    }
    return 0;
}

static const afe_i2c_ops_t fake_ops = { f_read, f_write, NULL };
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
}

/* A chip that answers with its ID where its datasheet keeps it. */
static void fake_chip(uint8_t addr, int id_bank, uint8_t id, uint8_t rev)
{
    fake_chip_t *c = &fb.chip[addr - 0x30];
    c->present = 1;
    c->regs[id_bank][0xF4] = id;
    c->regs[id_bank][0xF5] = rev;
}

/* The last value written to (bank, reg) at addr, -1 when none was. */
static int last(uint8_t addr, uint8_t bank, uint8_t reg)
{
    for (int i = fb.nlog - 1; i >= 0; --i)
        if (fb.log[i].addr == addr && fb.log[i].bank == bank && fb.log[i].reg == reg) return fb.log[i].val;
    return -1;
}

static int writes_to_bank(uint8_t addr, uint8_t bank)
{
    int n = 0;
    for (int i = 0; i < fb.nlog; ++i)
        n += fb.log[i].addr == addr && fb.log[i].bank == bank && fb.log[i].reg != 0xFF;
    return n;
}

static uint8_t reg_now(uint8_t addr, uint8_t bank, uint8_t reg)
{
    return fb.chip[addr - 0x30].regs[bank][reg];
}

static afe_dev_t one_chip(uint8_t addr, int id_bank, uint8_t id, uint8_t rev)
{
    afe_dev_t d;
    memset(&d, 0, sizeof d);
    fake_chip(addr, id_bank, id, rev);
    int rc = afe_identify(&bus, addr, &d);
    CHECK(rc == 0, "identify %#x at %#x: %s", id, addr, afe_strerror(rc));
    if (!rc) CHECK(afe_init(&d) == 0, "init %s", afe_name(&d));
    fake_log_clear();
    return d;
}

static void all(afe_fmt_t *fmts, afe_fmt_t f)
{
    for (int i = 0; i < AFE_MAX_INPUTS; ++i) fmts[i] = f;
}

/* ---- formats ------------------------------------------------------------------ */

static void test_formats(void)
{
    const afe_fmt_info_t *i = afe_fmt_info(AFE_FMT_AHD_1080N25);
    CHECK(i->w == 960 && i->h == 1080 && !strcmp(i->name, "1080N") && i->full == AFE_FMT_AHD_1080P25,
          "1080N25: %ux%u %s", i->w, i->h, i->name);
    i = afe_fmt_info(AFE_FMT_CVBS_PAL_960H);
    CHECK(i->w == 960 && i->h == 576 && i->interlaced && !strcmp(i->name, "960H") && i->fps_num == 25,
          "PAL 960H: %ux%u", i->w, i->h);
    i = afe_fmt_info(AFE_FMT_CVBS_NTSC_D1);
    CHECK(!strcmp(i->name, "D1") && i->fps_num == 30000 && i->fps_den == 1001, "NTSC D1 at 29.97");
    i = afe_fmt_info(AFE_FMT_AHD_5M12);
    CHECK(i->fps_num == 25 && i->fps_den == 2, "5M at 12.5");
    CHECK(afe_fmt_info((afe_fmt_t)99) == afe_fmt_info(AFE_FMT_NONE), "out of range -> NONE");
    for (int f = 0; f < AFE_FMT_COUNT; ++f)
        CHECK(afe_fmt_by_id(afe_fmt_info((afe_fmt_t)f)->id) == (afe_fmt_t)f, "id round trip %d", f);
    CHECK(afe_fmt_by_id("bogus") == AFE_FMT_NONE, "unknown id");
    CHECK(afe_fmt_half(AFE_FMT_AHD_720P25) == AFE_FMT_AHD_720N25, "720P25 half");
    CHECK(afe_fmt_half(AFE_FMT_AHD_720P60) == AFE_FMT_NONE, "720P60 has no half picture");
    CHECK(afe_fmt_half(AFE_FMT_CVBS_PAL_960H) == AFE_FMT_NONE, "CVBS has no half picture");
}

/* ---- probe -------------------------------------------------------------------- */

static void test_probe(void)
{
    afe_dev_t devs[AFE_MAX_CHIPS];

    /* Nothing on the bus, either way a transport sees it. */
    fake_reset();
    CHECK(afe_probe(&bus, devs, AFE_MAX_CHIPS) == 0, "empty gpioi2c-like bus");
    fb.nack_absent = 1;
    CHECK(afe_probe(&bus, devs, AFE_MAX_CHIPS) == 0, "empty i2c-dev-like bus");

    /* Every ID where its datasheet keeps it: bank 0 for the universal
     * chips (NVP6134C p66, NVP6158C p61), bank 1 for the rest (NVP6114
     * p87, NVP1914 p95, NVP1918 p106, NVP1918C p96). */
    static const struct { int bank; uint8_t id, rev; afe_chip_t chip; const char *name; int in, ports; } ids[] = {
        { 0, 0x90, 0x01, AFE_CHIP_NVP6134, "NVP6134C", 4, 2 },
        { 0, 0x90, 0x00, AFE_CHIP_NVP6134, "NVP6134B", 4, 2 },
        { 0, 0xA0, 0x00, AFE_CHIP_NVP6158, "NVP6158C", 4, 2 },
        { 1, 0x83, 0x00, AFE_CHIP_NVP6114, "NVP6114", 4, 2 },
        { 1, 0x81, 0x00, AFE_CHIP_NVP1914, "NVP1914", 4, 4 },
        { 1, 0x80, 0x00, AFE_CHIP_NVP1918, "NVP1918", 8, 4 },
        { 1, 0x82, 0x00, AFE_CHIP_NVP1918C, "NVP1918C", 8, 2 },
    };
    for (unsigned k = 0; k < sizeof ids / sizeof ids[0]; ++k) {
        fake_reset();
        fake_chip(0x32, ids[k].bank, ids[k].id, ids[k].rev);
        int n = afe_probe(&bus, devs, AFE_MAX_CHIPS);
        CHECK(n == 1 && devs[0].addr == 0x32 && devs[0].caps->chip == ids[k].chip &&
              !strcmp(afe_name(&devs[0]), ids[k].name) && devs[0].caps->inputs == ids[k].in &&
              devs[0].caps->ports == ids[k].ports,
              "ID %#x rev %u: %d found, %s", ids[k].id, ids[k].rev, n, n ? afe_name(&devs[0]) : "-");
    }

    /* An ID in the wrong bank is no chip: a 1914's 0x81 read in bank 0. */
    fake_reset();
    fake_chip(0x30, 0, 0x81, 0);
    CHECK(afe_probe(&bus, devs, AFE_MAX_CHIPS) == 0, "0x81 in bank 0 is not an NVP1914");
    fake_reset();
    fake_chip(0x30, 0, 0x55, 0);
    CHECK(afe_identify(&bus, 0x30, &devs[0]) == AFE_EUNSUP, "unknown ID");

    /* Two NVP6134C (an 8-channel board) and an NVP1918C, in address
     * order; `max` bounds what is filled. */
    fake_reset();
    fake_chip(0x31, 0, 0x90, 0x01);
    fake_chip(0x30, 0, 0x90, 0x01);
    fake_chip(0x33, 1, 0x82, 0x00);
    int n = afe_probe(&bus, devs, AFE_MAX_CHIPS);
    CHECK(n == 3 && devs[0].addr == 0x30 && devs[1].addr == 0x31 && devs[2].addr == 0x33 &&
          devs[2].caps->chip == AFE_CHIP_NVP1918C, "three chips: %d", n);
    CHECK(afe_probe(&bus, devs, 1) == 1 && devs[0].addr == 0x30, "max 1");
}

/* ---- NVP6134C ----------------------------------------------------------------- */

static void test_nvp6134(void)
{
    fake_reset();
    afe_dev_t d;
    memset(&d, 0, sizeof d);
    fake_chip(0x30, 0, 0x90, 0x01);
    CHECK(afe_identify(&bus, 0x30, &d) == 0, "6134 identify");
    fake_log_clear();
    CHECK(afe_init(&d) == 0, "6134 init");
    /* EACH_REG_SET 0xF (p60), CH_RST on, PD_DEC off (p76). */
    CHECK(last(0x30, 0, 0x80) == 0x0F && last(0x30, 1, 0x97) == 0x0F && last(0x30, 1, 0x98) == 0x00,
          "6134 init: 0x80=%#x 1:0x97=%#x", last(0x30, 0, 0x80), last(0x30, 1, 0x97));
    fake_log_clear();

    afe_fmt_t f[AFE_MAX_INPUTS] = { AFE_FMT_AHD_720P25, AFE_FMT_CVBS_PAL_960H, AFE_FMT_AHD_1080P30,
                                    AFE_FMT_AHD_3M18 };
    int rc = afe_set_inputs(&d, f);
    CHECK(rc == 0, "6134 mixed inputs: %s", afe_strerror(rc));
    /* 720P25, Table 7.1 (p87): HD_MD B, ADC 8~B, PRE 8~B, DEC 4~5; FSC
     * from Table 7.2 (p87): 0x45 0x08 0x10 0x4F in bank 9 0x50-0x53. */
    CHECK(last(0x30, 0, 0x08) == 0x00, "ch1 VIDEO_FORMAT %#x", last(0x30, 0, 0x08));
    CHECK(last(0x30, 0, 0x81) == 0x0B, "ch1 SD/AHD_MD %#x", last(0x30, 0, 0x81));
    CHECK((reg_now(0x30, 1, 0x84) & 0x0F) == 0x8 && last(0x30, 1, 0x8C) == 0x48,
          "ch1 clocks %#x %#x", reg_now(0x30, 1, 0x84), last(0x30, 1, 0x8C));
    CHECK(last(0x30, 9, 0x50) == 0x45 && last(0x30, 9, 0x51) == 0x08 && last(0x30, 9, 0x52) == 0x10 &&
          last(0x30, 9, 0x53) == 0x4F, "ch1 FSC");
    /* PAL: AUTO/VIDEO_FORMAT 0xDD (p51), SD_MD D (p87), FSC CB 8A 09 2A. */
    CHECK(last(0x30, 0, 0x09) == 0xDD && last(0x30, 0, 0x82) == 0xD0, "ch2 PAL %#x %#x",
          last(0x30, 0, 0x09), last(0x30, 0, 0x82));
    CHECK(last(0x30, 1, 0x8D) == 0x46 && last(0x30, 9, 0x54) == 0xCB && last(0x30, 9, 0x57) == 0x2A,
          "ch2 PAL clocks/FSC");
    /* 1080P30: HD_MD 2, DEC 4 PRE 0 (p87), FSC 2C F0 CA 52 at 0x58. */
    CHECK(last(0x30, 0, 0x83) == 0x02 && last(0x30, 1, 0x8E) == 0x40 && last(0x30, 9, 0x58) == 0x2C &&
          last(0x30, 9, 0x5B) == 0x52, "ch3 1080P30");
    /* 3M18: Table 2.1 (p12) SPL_MD 4, AHD_MD 4, and nothing more. */
    CHECK(last(0x30, 0, 0x84) == 0x04 && (reg_now(0x30, 0, 0x88) & 0x0F) == 4, "ch4 3M codes");
    CHECK(last(0x30, 9, 0x5C) == -1 && last(0x30, 1, 0x8F) == -1, "ch4 3M: no clocks, no FSC");
    CHECK(d.caps->partial_fmts & AFE_FMT_BIT(AFE_FMT_AHD_3M18), "3M partial");
    CHECK(afe_set_input(&d, 0, AFE_FMT_CVBS_PAL_D1) == AFE_EUNSUP, "no D1 on the 6134C");

    /* Output ports: the Xiongmai board's 2-mux 720P. Port 1 carries
     * channels 1,2 and port 2 channels 3,4 (Table 2.5, p21: 0x10 / 0x32),
     * CH_OUT_SEL 2 in 0xC8[7:4] / 0xC9[3:0] (p45, p78), 148.5 MHz:
     * OCLK_SEL 4 with the default delay 6 (p79). */
    all(f, AFE_FMT_AHD_720P25);
    CHECK(afe_set_inputs(&d, f) == 0, "6134 all 720P25");
    fake_log_clear();
    afe_port_cfg_t p0 = { .mux = 2, .in = { 0, 1 }, .delay = -1 };
    afe_port_cfg_t p1 = { .mux = 2, .in = { 2, 3 }, .delay = -1 };
    CHECK(afe_port_rate_khz(&d, &p0) == 148500, "2 x 720P25 = 148.5 MHz");
    CHECK(afe_set_port(&d, 0, &p0) == 0 && afe_set_port(&d, 1, &p1) == 0, "6134 ports");
    CHECK(reg_now(0x30, 1, 0xC2) == 0x10 && reg_now(0x30, 1, 0xC3) == 0x10 &&
          reg_now(0x30, 1, 0xC4) == 0x32 && reg_now(0x30, 1, 0xC5) == 0x32, "SEQ %#x %#x",
          reg_now(0x30, 1, 0xC2), reg_now(0x30, 1, 0xC4));
    CHECK(reg_now(0x30, 1, 0xC8) == 0x20 && reg_now(0x30, 1, 0xC9) == 0x02, "CH_OUT_SEL %#x %#x",
          reg_now(0x30, 1, 0xC8), reg_now(0x30, 1, 0xC9));
    CHECK(reg_now(0x30, 1, 0xCD) == 0x46 && reg_now(0x30, 1, 0xCE) == 0x46, "OCLK %#x",
          reg_now(0x30, 1, 0xCD));
    /* VCLK_1/2_EN [6:5], VDO_1/2_EN [2:1] (p78). */
    CHECK(reg_now(0x30, 1, 0xCA) == 0x66, "port enables %#x", reg_now(0x30, 1, 0xCA));

    /* 4 x 1080P in X-format is 297 MHz (p25: "1080P_X 4CH"): only on
     * both edges of 148.5 (p23). X_MODE values 0x98 / 0xBA (Table 2.6). */
    /* 2 x 1080P would need 297 MHz on the 2-mux ports set above: refused
     * with nothing written, until the ports are forgotten. */
    all(f, AFE_FMT_AHD_1080P25);
    fake_log_clear();
    CHECK(afe_set_inputs(&d, f) == AFE_ECOMBO && fb.nlog == 0 && d.fmt[0] == AFE_FMT_AHD_720P25,
          "ports refuse 2 x 1080P");
    CHECK(afe_set_port(&d, 0, NULL) == 0 && afe_set_port(&d, 1, NULL) == 0, "ports forgotten");
    CHECK(afe_set_inputs(&d, f) == 0, "6134 all 1080P25");
    afe_port_cfg_t x4 = { .mux = 4, .in = { 0, 1, 2, 3 }, .half = 1, .delay = -1 };
    CHECK(afe_port_rate_khz(&d, &x4) == 297000, "4 x 1080N = 297 MHz");
    CHECK(afe_set_port(&d, 0, &x4) == AFE_EUNSUP, "297 MHz needs dual edge");
    x4.dual_edge = 1;
    CHECK(afe_set_port(&d, 0, &x4) == 0, "297 MHz dual edge");
    CHECK(reg_now(0x30, 1, 0xC2) == 0x98 && reg_now(0x30, 1, 0xC3) == 0xBA &&
          (reg_now(0x30, 1, 0xC8) >> 4) == 8 && (reg_now(0x30, 1, 0xCD) >> 4) == 4,
          "X 4-mux %#x %#x %#x", reg_now(0x30, 1, 0xC2), reg_now(0x30, 1, 0xC3), reg_now(0x30, 1, 0xC8));
    afe_fmt_t outs[4];
    CHECK(afe_outputs(&d, AFE_FMT_AHD_1080P25, outs, 4) == 2 && outs[1] == AFE_FMT_AHD_1080N25,
          "6134 1080P25 -> 1080P, 1080N");
    afe_port_cfg_t bad = { .mux = 3, .in = { 0, 1, 2 } };
    CHECK(afe_set_port(&d, 0, &bad) == AFE_EINVAL, "mux 3");
    CHECK(afe_set_port(&d, 2, &p0) == AFE_EINVAL, "port 3 of 2");

    /* Status: on the board, NOVID 0x0F became 0x0E with a camera on
     * input 1 (OpenIPC/vigil#29); 1 = no video (p62). The classifier of
     * channel n is bank 5+n, 0xF0 (p88): 0x21 is 720p25. */
    fb.chip[0].regs[0][0xA8] = 0x0E;
    fb.chip[0].regs[0][0xE2] = 0x01;
    fb.chip[0].regs[5][0xF0] = 0x21;
    fb.chip[0].regs[6][0xF0] = 0x31;     /* stale, under no video */
    uint32_t loss = 0;
    CHECK(afe_video_loss(&d, &loss) == 0 && loss == 0x0E, "video loss %#x", (unsigned)loss);
    afe_status_t st;
    CHECK(afe_detect(&d, 0, &st) == 0 && st.fmt == AFE_FMT_AHD_720P25 && !st.novideo && st.locked &&
          !st.guessed, "ch1 720P25: fmt %d", st.fmt);
    CHECK(afe_detect(&d, 1, &st) == 0 && st.novideo && st.fmt == AFE_FMT_NONE, "ch2 no video");
    static const struct { uint8_t code; afe_fmt_t f; } cls[] = {
        { 0x00, AFE_FMT_CVBS_NTSC_960H }, { 0x10, AFE_FMT_CVBS_PAL_960H }, { 0x20, AFE_FMT_AHD_720P30 },
        { 0x21, AFE_FMT_AHD_720P25 }, { 0x22, AFE_FMT_AHD_720P60 }, { 0x23, AFE_FMT_AHD_720P50 },
        { 0x30, AFE_FMT_AHD_1080P30 }, { 0x31, AFE_FMT_AHD_1080P25 }, { 0x7F, AFE_FMT_NONE },
    };
    for (unsigned k = 0; k < sizeof cls / sizeof cls[0]; ++k) {
        fb.chip[0].regs[5][0xF0] = cls[k].code;
        CHECK(afe_detect(&d, 0, &st) == 0 && st.fmt == cls[k].f, "classifier %#x -> %d", cls[k].code, st.fmt);
    }

    /* Bank selection: polling video loss once a second costs one read
     * after the first bank write, none again while the bank holds. */
    fake_log_clear();
    afe_video_loss(&d, &loss);
    int b1 = fb.bank_writes;
    afe_video_loss(&d, &loss);
    afe_video_loss(&d, &loss);
    CHECK(b1 <= 1 && fb.bank_writes == b1 && fb.reads == 3, "polling: %d bank writes, %d reads",
          fb.bank_writes, fb.reads);
    /* A raw bank write moves the cache with it. */
    CHECK(afe_reg_write(&d, 0, 0xFF, 5) == 0 && d.bank == 5, "raw bank select");
    fake_log_clear();
    afe_video_loss(&d, &loss);
    CHECK(fb.bank_writes == 1 && fb.chip[0].bank == 0, "bank 0 selected again");
}

/* ---- NVP6158C ----------------------------------------------------------------- */

static void test_nvp6158(void)
{
    fake_reset();
    afe_dev_t d = one_chip(0x31, 0, 0xA0, 0x00);
    afe_fmt_t f[AFE_MAX_INPUTS] = { AFE_FMT_AHD_720P25, AFE_FMT_CVBS_NTSC_960H, AFE_FMT_AHD_1080P25,
                                    AFE_FMT_NONE };
    CHECK(afe_set_inputs(&d, f) == 0, "6158 inputs");
    /* VIDEO_FORMAT values from p48; SD_MD/AHD_MD the NVP6134C's codes. */
    CHECK(last(0x31, 0, 0x08) == 0x00 && last(0x31, 0, 0x81) == 0x0B, "ch1 720P25");
    CHECK(last(0x31, 0, 0x09) == 0xA0 && last(0x31, 0, 0x82) == 0xC0, "ch2 NTSC");
    CHECK(last(0x31, 0, 0x83) == 0x03, "ch3 1080P25");
    CHECK(last(0x31, 0, 0x0B) == -1 && last(0x31, 0, 0x84) == -1, "ch4 untouched");
    /* Nothing in the banks its datasheet leaves out. */
    CHECK(writes_to_bank(0x31, 9) == 0 && last(0x31, 1, 0x84) == -1 && last(0x31, 1, 0x8C) == -1 &&
          last(0x31, 0, 0x85) == -1, "no clocks, FSC or SPL_MD");
    CHECK(d.caps->partial_fmts == d.caps->in_fmts, "every 6158C format partial");
    CHECK(afe_set_input(&d, 0, AFE_FMT_AHD_720P50) == AFE_EUNSUP, "no 720P50 on the 6158C");
    CHECK(afe_set_input(&d, 0, AFE_FMT_AHD_3M18) == AFE_EUNSUP, "no 3M without SPL_MD");

    /* Same port layout as the NVP6134C (p74-p75, Tables 2.3-2.5). */
    afe_port_cfg_t p = { .mux = 1, .in = { 2 }, .delay = -1 };
    CHECK(afe_set_port(&d, 1, &p) == 0, "6158 port 2");
    CHECK(reg_now(0x31, 1, 0xC4) == 0x22 && (reg_now(0x31, 1, 0xC9) & 0x0F) == 0 &&
          reg_now(0x31, 1, 0xCE) == 0x46, "1-ch 1080P on port 2: %#x %#x", reg_now(0x31, 1, 0xC4),
          reg_now(0x31, 1, 0xCE));

    fb.chip[1].regs[0][0xA8] = 0x0E;
    fb.chip[1].regs[5][0xF0] = 0x21;
    afe_status_t st;
    CHECK(afe_detect(&d, 0, &st) == 0 && st.fmt == AFE_FMT_AHD_720P25 && st.guessed, "6158 detect guessed");
}

/* ---- NVP6114 ------------------------------------------------------------------ */

static void test_nvp6114(void)
{
    fake_reset();
    afe_dev_t d = one_chip(0x32, 1, 0x83, 0x00);
    afe_fmt_t f[AFE_MAX_INPUTS];
    all(f, AFE_FMT_AHD_720P25);
    CHECK(afe_set_inputs(&d, f) == 0, "6114 720P25");
    /* The register map's 25P column: AHD_MD 7 (bank 3 0x5C[6:4], p95),
     * AHD_DATA_EN all (bank 1 0xD3, p94), HAR_MODE AHD (bank 4 0x5C,
     * p95), VDO enables 0x03 (p46), and reserved values from the grids:
     * bank 3 0x06 = 0x40 (p52), bank 0 0x88 = 0x0C (p41). */
    CHECK(last(0x32, 3, 0x5C) == 0x70 && last(0x32, 1, 0xD3) == 0x0F && last(0x32, 4, 0x5C) == 0xFF,
          "25P: %#x %#x %#x", last(0x32, 3, 0x5C), last(0x32, 1, 0xD3), last(0x32, 4, 0x5C));
    CHECK(last(0x32, 1, 0xCA) == 0x03 && last(0x32, 3, 0x06) == 0x40 && last(0x32, 0, 0x88) == 0x0C,
          "25P table: %#x %#x %#x", last(0x32, 1, 0xCA), last(0x32, 3, 0x06), last(0x32, 0, 0x88));
    CHECK(last(0x32, 1, 0xF4) == -1 && last(0x32, 1, 0xD8) == -1, "read-only registers not written");
    fake_log_clear();
    all(f, AFE_FMT_AHD_720P30);
    CHECK(afe_set_inputs(&d, f) == 0 && last(0x32, 3, 0x5C) == 0x60 && last(0x32, 3, 0x06) == 0x60,
          "30P: %#x %#x", last(0x32, 3, 0x5C), last(0x32, 3, 0x06));
    /* AHD_MD is one register for the chip. */
    f[1] = AFE_FMT_AHD_720P25;
    CHECK(afe_set_inputs(&d, f) == AFE_ECOMBO, "25P and 30P together");
    CHECK(afe_set_input(&d, 0, AFE_FMT_AHD_1080P25) == AFE_EUNSUP, "no 1080P");

    /* 144 MHz AHD 2-channel (2.10.4, p20): VCLK_SEL 6 (p80), CH_OUT_SEL1
     * [3:0] = 2 (p79). Four AHD channels on a port have no code. */
    all(f, AFE_FMT_AHD_720P25);
    afe_set_inputs(&d, f);
    afe_port_cfg_t p0 = { .mux = 2, .in = { 0, 1 }, .delay = -1 };
    afe_port_cfg_t p1 = { .mux = 2, .in = { 2, 3 }, .delay = -1 };
    CHECK(afe_set_port(&d, 0, &p0) == 0 && afe_set_port(&d, 1, &p1) == 0, "6114 ports");
    CHECK(reg_now(0x32, 1, 0xC0) == 0x10 && reg_now(0x32, 1, 0xC2) == 0x32 && reg_now(0x32, 1, 0xC8) == 0x22 &&
          reg_now(0x32, 1, 0xCC) == 0x60 && reg_now(0x32, 1, 0xCD) == 0x60 && (reg_now(0x32, 1, 0xCA) & 3) == 3,
          "2-mux AHD: %#x %#x %#x", reg_now(0x32, 1, 0xC0), reg_now(0x32, 1, 0xC8), reg_now(0x32, 1, 0xCC));
    afe_port_cfg_t p4 = { .mux = 4, .in = { 0, 1, 2, 3 }, .delay = -1 };
    CHECK(afe_set_port(&d, 0, &p4) == AFE_EUNSUP, "4 x AHD");
    p0.mux = 1;
    CHECK(afe_set_port(&d, 0, &p0) == 0 && (reg_now(0x32, 1, 0xCC) >> 4) == 4 &&
          (reg_now(0x32, 1, 0xC8) & 0x0F) == 0, "1-ch AHD at 72 MHz (2.10.2, p18)");
    /* A mode change re-applies the ports over the table's own. */
    fake_log_clear();
    afe_set_inputs(&d, f);
    CHECK(reg_now(0x32, 1, 0xCC) == 0x40 && (reg_now(0x32, 1, 0xC8) & 0x0F) == 0, "port 1 kept: %#x",
          reg_now(0x32, 1, 0xCC));

    /* SD (partial): VIDEO_FORMAT, STD_MODE_SEL 1 for 960H (bank 3 0x62[0],
     * p95), AUD_ENABLE (bank 1 0x3E[7], p94); 4 x 960H at 144 MHz (p21). */
    all(f, AFE_FMT_CVBS_PAL_960H);
    CHECK(afe_set_inputs(&d, f) == 0, "6114 PAL 960H");
    CHECK(reg_now(0x32, 0, 0x08) == 0xDD && reg_now(0x32, 0, 0x0B) == 0xDD && (reg_now(0x32, 3, 0x62) & 1) &&
          (reg_now(0x32, 1, 0x3E) & 0x80) && reg_now(0x32, 3, 0x5C) == 0 && reg_now(0x32, 1, 0xD3) == 0,
          "SD PAL 960H");
    CHECK(afe_set_port(&d, 0, &p4) == 0 && (reg_now(0x32, 1, 0xC8) & 0x0F) == 8 && (reg_now(0x32, 1, 0xCC) >> 4) == 6,
          "4 x 960H");

    /* Detection (p85-p86): input 1 25P_DET, input 2 SD_DET with AUTO_NT
     * "found, PAL", inputs 3-4 no video. */
    fb.chip[2].regs[1][0xD8] = 0x0C;
    fb.chip[2].regs[1][0xEE] = 0x10 | 0x01;
    fb.chip[2].regs[1][0xEC] = 0x20;
    fb.chip[2].regs[1][0xEF] = 0x08;
    afe_status_t st;
    CHECK(afe_detect(&d, 0, &st) == 0 && st.fmt == AFE_FMT_AHD_720P25 && st.locked, "6114 25P");
    CHECK(afe_detect(&d, 1, &st) == 0 && st.fmt == AFE_FMT_CVBS_PAL_960H, "6114 PAL: %d", st.fmt);
    fb.chip[2].regs[1][0xEF] = 0x0C;
    CHECK(afe_detect(&d, 1, &st) == 0 && st.fmt == AFE_FMT_CVBS_NTSC_960H, "6114 NTSC");
    CHECK(afe_detect(&d, 2, &st) == 0 && st.novideo && st.fmt == AFE_FMT_NONE, "6114 no video");
    uint32_t loss;
    CHECK(afe_video_loss(&d, &loss) == 0 && loss == 0x0C, "6114 loss %#x", (unsigned)loss);
}

/* ---- NVP1914 / NVP1918 / NVP1918C ------------------------------------------- */

static void test_nvp1914(void)
{
    fake_reset();
    afe_dev_t d = one_chip(0x33, 1, 0x81, 0x00);
    afe_fmt_t f[AFE_MAX_INPUTS];
    all(f, AFE_FMT_CVBS_PAL_960H);
    CHECK(afe_set_inputs(&d, f) == 0, "1914 PAL 960H");
    /* 9.2 PAL (p105): 0x08-0x0B 0xDD, brightness 0x05, contrast 0x6B,
     * bank 1 0xA0 0x0D; 9.5 H960 (p106): SEL960H 0. */
    CHECK(last(0x33, 0, 0x08) == 0xDD && last(0x33, 0, 0x0B) == 0xDD && last(0x33, 0, 0x0C) == 0x05 &&
          last(0x33, 0, 0x10) == 0x6B && last(0x33, 1, 0xA0) == 0x0D && last(0x33, 3, 0x63) == 0x00,
          "PAL table");
    fake_log_clear();
    all(f, AFE_FMT_CVBS_NTSC_D1);
    CHECK(afe_set_inputs(&d, f) == 0, "1914 NTSC D1");
    /* 9.1 NTSC (p104) then 9.4 SH720 (p106): 0x18 0x22, 0x30 0x11,
     * 0x58 0x6E, bank 3 0x53 0x00, 0x54 0x8B, 0x63 0xFF, 0x81 0x48. */
    CHECK(last(0x33, 0, 0x08) == 0xA0 && last(0x33, 0, 0x18) == 0x22 && last(0x33, 0, 0x30) == 0x11 &&
          last(0x33, 0, 0x5B) == 0x6E && last(0x33, 3, 0x54) == 0x8B && last(0x33, 3, 0x63) == 0xFF &&
          last(0x33, 3, 0x81) == 0x48, "NTSC SH720: 0x18=%#x 0x30=%#x", last(0x33, 0, 0x18), last(0x33, 0, 0x30));
    f[2] = AFE_FMT_CVBS_PAL_D1;
    CHECK(afe_set_inputs(&d, f) == AFE_ECOMBO, "NTSC and PAL together");
    f[2] = AFE_FMT_CVBS_NTSC_960H;
    CHECK(afe_set_inputs(&d, f) == AFE_ECOMBO, "D1 and 960H together");
    CHECK(afe_set_input(&d, 0, AFE_FMT_AHD_720P25) == AFE_EUNSUP, "no AHD");

    /* Four ports, one channel each at 36 MHz (2.10.1, p18): CH_OUT_SEL 0
     * in all four nibbles (p89), VCLK_SEL 0 (p90), VDO_1-4_EN. */
    for (int p = 0; p < 4; ++p) {
        afe_port_cfg_t c = { .mux = 1, .in = { (int8_t)p }, .delay = -1 };
        CHECK(afe_set_port(&d, p, &c) == 0, "1914 port %d", p);
    }
    CHECK(reg_now(0x33, 1, 0xC0) == 0x00 && reg_now(0x33, 1, 0xC6) == 0x33 && reg_now(0x33, 1, 0xC8) == 0 &&
          reg_now(0x33, 1, 0xC9) == 0 && reg_now(0x33, 1, 0xCF) == 0x00 && (reg_now(0x33, 1, 0xCA) & 0x0F) == 0x0F,
          "four 1-ch ports: %#x %#x", reg_now(0x33, 1, 0xC6), reg_now(0x33, 1, 0xCA));
    /* 2 x D1 at 72 MHz (2.10.2, p19) on port 2: CH_OUT_SEL2 [7:4] = 2. */
    afe_port_cfg_t c2 = { .mux = 2, .in = { 2, 3 }, .delay = -1 };
    CHECK(afe_set_port(&d, 1, &c2) == 0 && reg_now(0x33, 1, 0xC2) == 0x32 && reg_now(0x33, 1, 0xC8) == 0x20 &&
          (reg_now(0x33, 1, 0xCD) >> 4) == 4, "2-ch port 2: %#x", reg_now(0x33, 1, 0xC8));
    afe_port_cfg_t ph = { .mux = 1, .in = { 0 }, .phase = 3, .delay = 5 };
    CHECK(afe_set_port(&d, 0, &ph) == 0 && reg_now(0x33, 1, 0xCC) == 0x35, "phase 4 delay 5: %#x",
          reg_now(0x33, 1, 0xCC));
    ph.phase = 4;
    CHECK(afe_set_port(&d, 0, &ph) == AFE_EINVAL, "no fifth phase");
    afe_port_cfg_t half = { .mux = 1, .in = { 0 }, .half = 1 };
    CHECK(afe_set_port(&d, 0, &half) == AFE_EUNSUP, "no X-format on the 1914");

    /* Status (p91, p94, p95): input 1 NTSC found, 2 PAL found, 3 no
     * standard yet, 4 no video. */
    fb.chip[3].regs[1][0xD8] = 0x08;
    fb.chip[3].regs[1][0xEE] = 0x07;
    fb.chip[3].regs[1][0xEF] = 0x03 | 0x08;
    afe_status_t st;
    CHECK(afe_detect(&d, 0, &st) == 0 && st.fmt == AFE_FMT_CVBS_NTSC_D1 && st.locked, "1914 NTSC (D1 set)");
    CHECK(afe_detect(&d, 1, &st) == 0 && st.fmt == AFE_FMT_CVBS_PAL_D1, "1914 PAL");
    CHECK(afe_detect(&d, 2, &st) == 0 && st.fmt == AFE_FMT_NONE && !st.novideo, "1914 not found yet");
    CHECK(afe_detect(&d, 3, &st) == 0 && st.novideo, "1914 no video");
    uint32_t loss;
    CHECK(afe_video_loss(&d, &loss) == 0 && loss == 0x08, "1914 loss");
}

static void test_nvp1918(void)
{
    fake_reset();
    afe_dev_t d = one_chip(0x30, 1, 0x80, 0x00);
    afe_fmt_t f[AFE_MAX_INPUTS];
    all(f, AFE_FMT_CVBS_NTSC_D1);
    CHECK(afe_set_inputs(&d, f) == 0, "1918 NTSC D1");
    /* 9.1 NTSC (p116): VIDEO_FORMAT 1-4 and 5-8 (0x88, p72) 0xA0; 9.4
     * SH720 (p118): 0x30 0x06, 0x58 0xA2, bank 3 0x63 0xFF, and the same
     * for channels 5-8 at 0xB0 / 0xD8. */
    CHECK(last(0x30, 0, 0x08) == 0xA0 && last(0x30, 0, 0x8B) == 0xA0, "1918 VIDEO_FORMAT");
    CHECK(last(0x30, 0, 0x30) == 0x06 && last(0x30, 0, 0xB3) == 0x06 && last(0x30, 0, 0x58) == 0xA2 &&
          last(0x30, 0, 0xDB) == 0xA2 && last(0x30, 3, 0x63) == 0xFF, "1918 SH720 incl. ch5-8");
    CHECK(d.caps->partial_fmts & AFE_FMT_BIT(AFE_FMT_CVBS_NTSC_D1), "1918 D1 partial");
    /* Port 4 with channels 7, 8 (VPORT values 0-7, p99): 0xC6 0x76,
     * CH_OUT_SELD [7:4] in 0xC9 (p99). */
    afe_port_cfg_t c = { .mux = 2, .in = { 6, 7 }, .delay = -1 };
    CHECK(afe_set_port(&d, 3, &c) == 0 && reg_now(0x30, 1, 0xC6) == 0x76 && reg_now(0x30, 1, 0xC7) == 0x76 &&
          (reg_now(0x30, 1, 0xC9) >> 4) == 2 && (reg_now(0x30, 1, 0xCF) >> 4) == 4 &&
          (reg_now(0x30, 1, 0xCA) & 0x08), "1918 port 4");
    /* 4 x D1 is 144 MHz (CH_OUT_SEL 8, p99). */
    afe_port_cfg_t c4 = { .mux = 4, .in = { 0, 1, 2, 3 }, .delay = -1 };
    CHECK(afe_port_rate_khz(&d, &c4) == 144000 && afe_set_port(&d, 0, &c4) == 0 &&
          (reg_now(0x30, 1, 0xC8) & 0x0F) == 8 && (reg_now(0x30, 1, 0xCC) >> 4) == 6, "1918 4 x D1");
    /* Channels 5-8: NOVID bits 4-7 (p101), Auto_NT_05-08 in 0xF0 (p105). */
    fb.chip[0].regs[1][0xD8] = 0x0F;
    fb.chip[0].regs[1][0xF0] = 0x02;      /* channel 5: found, PAL */
    uint32_t loss;
    CHECK(afe_video_loss(&d, &loss) == 0 && loss == 0x0F, "1918 loss %#x", (unsigned)loss);
    afe_status_t st;
    CHECK(afe_detect(&d, 4, &st) == 0 && st.fmt == AFE_FMT_CVBS_PAL_D1, "1918 ch5 PAL: %d", st.fmt);
}

static void test_nvp1918c(void)
{
    fake_reset();
    afe_dev_t d = one_chip(0x31, 1, 0x82, 0x00);
    afe_fmt_t f[AFE_MAX_INPUTS];
    all(f, AFE_FMT_CVBS_PAL_D1);
    CHECK(afe_set_inputs(&d, f) == 0, "1918C PAL D1");
    /* 8.2 PAL (p107): 0x08 and 0x88 0xDD; 8.4 SH720 (p108): 0x18/0x19 and
     * 0x98/0x99 0x44, bank 3 0x53 0x00, 0x63 0xFF. */
    CHECK(last(0x31, 0, 0x08) == 0xDD && last(0x31, 0, 0x88) == 0xDD, "1918C VIDEO_FORMAT");
    CHECK(last(0x31, 0, 0x18) == 0x44 && last(0x31, 0, 0x99) == 0x44 && last(0x31, 3, 0x53) == 0x00 &&
          last(0x31, 3, 0x63) == 0xFF, "1918C SH720: %#x %#x", last(0x31, 0, 0x18), last(0x31, 0, 0x99));
    CHECK(d.caps->partial_fmts == 0, "1918C fully documented");
    /* The recommended setting's ports (8.1, p105: 0x10 0x32 0x54 0x76,
     * CH_OUT_SEL 0x88): channels 1-4 on port 1, 5-8 on port 2, 144 MHz. */
    afe_port_cfg_t a = { .mux = 4, .in = { 0, 1, 2, 3 }, .delay = -1 };
    afe_port_cfg_t b = { .mux = 4, .in = { 4, 5, 6, 7 }, .delay = -1 };
    CHECK(afe_set_port(&d, 0, &a) == 0 && afe_set_port(&d, 1, &b) == 0, "1918C ports");
    CHECK(reg_now(0x31, 1, 0xC0) == 0x10 && reg_now(0x31, 1, 0xC1) == 0x32 && reg_now(0x31, 1, 0xC2) == 0x54 &&
          reg_now(0x31, 1, 0xC3) == 0x76 && reg_now(0x31, 1, 0xC8) == 0x88 && reg_now(0x31, 1, 0xCC) == 0x60 &&
          reg_now(0x31, 1, 0xCA) == 0x03, "1918C 2 x 4-mux: %#x %#x", reg_now(0x31, 1, 0xC8), reg_now(0x31, 1, 0xCA));
    CHECK(afe_set_port(&d, 2, &a) == AFE_EINVAL, "1918C has two ports");
}

/* ---- two chips on one bus ----------------------------------------------------- */

static void test_two_chips(void)
{
    fake_reset();
    fake_chip(0x30, 0, 0x90, 0x01);
    fake_chip(0x31, 0, 0x90, 0x01);
    fb.chip[0].regs[0][0xA8] = 0x0E;
    fb.chip[1].regs[0][0xA8] = 0x07;
    afe_dev_t devs[AFE_MAX_CHIPS];
    CHECK(afe_probe(&bus, devs, AFE_MAX_CHIPS) == 2, "two 6134C");
    int failed = -1;
    int rc = afe_setup(devs, 2, AFE_FMT_AHD_720P25, 2, 0, &failed);
    CHECK(rc == 0, "afe_setup: %s (chip %d)", afe_strerror(rc), failed);
    for (int c = 0; c < 2; ++c) {
        uint8_t a = (uint8_t)(0x30 + c);
        CHECK(reg_now(a, 0, 0x81) == 0x0B && reg_now(a, 0, 0x84) == 0x0B && reg_now(a, 1, 0xC2) == 0x10 &&
              reg_now(a, 1, 0xC4) == 0x32 && reg_now(a, 1, 0xCD) == 0x46, "chip %d set up", c);
    }
    /* Each chip keeps its own bank. */
    afe_reg_write(&devs[0], 5, 0x10, 0xAA);
    afe_reg_write(&devs[1], 6, 0x10, 0xBB);
    CHECK(reg_now(0x30, 5, 0x10) == 0xAA && reg_now(0x31, 6, 0x10) == 0xBB && reg_now(0x30, 6, 0x10) == 0 &&
          fb.chip[0].bank == 5 && fb.chip[1].bank == 6, "banks per chip");
    uint32_t l0, l1;
    CHECK(afe_video_loss(&devs[0], &l0) == 0 && afe_video_loss(&devs[1], &l1) == 0 && l0 == 0x0E && l1 == 0x07,
          "loss per chip %#x %#x", (unsigned)l0, (unsigned)l1);

    /* afe_setup stops at a chip that cannot: CVBS D1 on a 6134C. */
    failed = -1;
    CHECK(afe_setup(devs, 2, AFE_FMT_CVBS_PAL_D1, 1, 0, &failed) == AFE_EUNSUP && failed == 0, "setup refused");
}

static void test_transport(void)
{
    /* The Linux transports against something that is no I2C bus: they
     * open, every transfer fails, the probe finds nothing. */
    afe_bus_t b;
    afe_dev_t devs[AFE_MAX_CHIPS];
    if (afe_i2c_open_dev(&b, "/dev/null") == 0) {
        CHECK(afe_probe(&b, devs, AFE_MAX_CHIPS) == 0, "i2c-dev on /dev/null");
        afe_i2c_close(&b);
        CHECK(b.ops == NULL, "closed");
    }
    if (afe_i2c_open_gpioi2c(&b, "/dev/null") == 0) {
        CHECK(afe_probe(&b, devs, AFE_MAX_CHIPS) == 0, "gpioi2c on /dev/null");
        afe_i2c_close(&b);
    }
    CHECK(afe_i2c_open_dev(&b, "/nonexistent/i2c-9") < 0, "missing device");
}

int main(void)
{
    test_formats();
    test_probe();
    test_nvp6134();
    test_nvp6158();
    test_nvp6114();
    test_nvp1914();
    test_nvp1918();
    test_nvp1918c();
    test_two_chips();
    test_transport();
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
