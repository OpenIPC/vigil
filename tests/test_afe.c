/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_afe.c — the analog front end (src/platform/afe) on a fake I2C bus:
 * up to four Nextchip chips at 0x30-0x33, each a 32-bank register file
 * that follows writes to 0xFF, and four Techpoint ones at 0x44-0x47,
 * paged by 0x40 below it (0xFD-0xFF their read-only ID); each serves
 * reads and logs every write and pause.
 * Per chip: the probe by ID, the register writes a format and a port need
 * checked against their source (pN: the datasheet's PDF page; "vendor":
 * the Nextchip driver the chip's file names), detection and video loss
 * from the status registers, bank selection, and two chips on one bus. */
#include <stdio.h>
#include <string.h>

#include "afe.h"
#include "afe_plan.h"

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

static uint8_t reg_now(uint8_t addr, uint8_t bank, uint8_t reg)
{
    return *cell(&fb.chip[chip_idx(addr)], bank, reg);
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
    for (int f = 1; f < AFE_FMT_COUNT; ++f)
        if (afe_fmt_half((afe_fmt_t)f) != AFE_FMT_NONE || afe_fmt_info((afe_fmt_t)f)->signal == AFE_SIG_CVBS)
            CHECK(afe_fmt_info((afe_fmt_t)f)->full == (afe_fmt_t)f, "input %d is its own full picture", f);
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
        { 1, 0x80, 0x00, AFE_CHIP_NVP1918, "NVP1918/NVP1914", 4, 4 },  /* or an NVP1914 R0/R1 */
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
    /* The vendor's module load (nvp6134_module_init, nvp6134_drv.c):
     * EACH_REG_SET 0xF and both ports on (nvp6134_system_init), the A-CP's
     * bank 3/4 0x6B/0xEB cleared (nvp6134_common_init), then every
     * channel in 1080P no-video, PAL (nvp6134_setchn_ahd_1080p_novideo):
     * AHD_MD 3, and bank 5+ch 0x77 0x80 / 0x79 0x11, which the board's
     * 720P25 kept from it. */
    CHECK(last(0x30, 0, 0x80) == 0x0F && last(0x30, 1, 0xCA) == 0x66, "6134 init: 0x80=%#x 1:0xCA=%#x",
          last(0x30, 0, 0x80), last(0x30, 1, 0xCA));
    CHECK(last(0x30, 3, 0x6B) == 0 && last(0x30, 3, 0xEB) == 0 && last(0x30, 4, 0x6B) == 0 &&
          last(0x30, 4, 0xEB) == 0, "A-CP 0x6B cleared");
    for (int ch = 0; ch < 4; ++ch)
        CHECK(last(0x30, 0, (uint8_t)(0x81 + ch)) == 0x03 && last(0x30, (uint8_t)(5 + ch), 0x77) == 0x80 &&
              last(0x30, (uint8_t)(5 + ch), 0x79) == 0x11 && last(0x30, 0, (uint8_t)ch) == 0x00,
              "ch%d no-video", ch + 1);
    /* nvp6134_set_chnmode's restart, per channel: bank 9 0x40+ch 0x61,
     * 35 ms, 0x00 (AHD). */
    int i61 = find_w(0, 0x30, 9, 0x41, 0x61);
    CHECK(i61 >= 0 && fb.log[i61 + 1].reg == 0xFF && fb.log[i61 + 1].val == 35 &&
          find_w(i61, 0x30, 9, 0x41, 0x00) == i61 + 2 && fb.sleeps == 4, "restart: %d pauses", fb.sleeps);
    fake_log_clear();

    afe_fmt_t f[AFE_MAX_INPUTS] = { AFE_FMT_AHD_720P25, AFE_FMT_CVBS_PAL_960H, AFE_FMT_AHD_1080P30,
                                    AFE_FMT_AHD_3M18 };
    int rc = afe_set_inputs(&d, f);
    CHECK(rc == 0, "6134 mixed inputs: %s", afe_strerror(rc));
    /* 720P25, the board's format (vendor nvp6134_setchn_ahd_720p, PAL):
     * AHD_MD 7 as Table 2.1 (p12) has it, not Table 7.1's B; SPL_MD 0;
     * ADC_CLK 0x00 and 1x8C 0x0A; FSC 0x45 0x08 0x10 0x4F in bank 9
     * 0x50-0x53 (Table 7.2, p87, agrees). */
    CHECK(last(0x30, 0, 0x08) == 0x00, "ch1 VIDEO_FORMAT %#x", last(0x30, 0, 0x08));
    CHECK(last(0x30, 0, 0x81) == 0x07 && last(0x30, 0, 0x85) == 0x00, "ch1 AHD_MD %#x", last(0x30, 0, 0x81));
    CHECK(last(0x30, 1, 0x84) == 0x00 && last(0x30, 1, 0x8C) == 0x0A,
          "ch1 clocks %#x %#x", last(0x30, 1, 0x84), last(0x30, 1, 0x8C));
    CHECK(last(0x30, 9, 0x50) == 0x45 && last(0x30, 9, 0x51) == 0x08 && last(0x30, 9, 0x52) == 0x10 &&
          last(0x30, 9, 0x53) == 0x4F, "ch1 FSC");
    /* The banks the datasheet calls not for users (p50): the analog
     * front end (bank 5 0x58 0x02, 0x5B 0x03), eq_init_each_format's
     * filter bypass (0x59 0x11 after common_720p's 0x00) and EQ source
     * (bank 0x0A 0x74 0x02), H_EXT_MODE off (bank 0x11 0x00). */
    CHECK(last(0x30, 5, 0x58) == 0x02 && last(0x30, 5, 0x5B) == 0x03 && last(0x30, 5, 0x59) == 0x11 &&
          last(0x30, 0x0A, 0x74) == 0x02 && last(0x30, 0x11, 0x00) == 0x00, "ch1 hidden banks");
    /* PAL 960H (vendor nvp6134_setchn_960h): VIDEO_FORMAT 0xDD, SD_MD 1;
     * ADC 0x47, 1x8D 0xA6; FSC CB 8A 09 2A (Table 7.2 agrees); the
     * restart ends 0x60 for SD. */
    CHECK(last(0x30, 0, 0x09) == 0xDD && last(0x30, 0, 0x82) == 0x10, "ch2 PAL %#x %#x",
          last(0x30, 0, 0x09), last(0x30, 0, 0x82));
    CHECK(last(0x30, 1, 0x85) == 0x47 && last(0x30, 1, 0x8D) == 0xA6 && last(0x30, 9, 0x54) == 0xCB &&
          last(0x30, 9, 0x57) == 0x2A && last(0x30, 9, 0x41) == 0x60, "ch2 PAL clocks/FSC");
    /* 1080P30 (vendor nvp6134_setchn_ahd_1080p2530, NTSC): AHD_MD 2,
     * 1x8E 0x40, FSC 2C AF CA 52 at 0x58 (Table 7.2 has F0 for AF). */
    CHECK(last(0x30, 0, 0x83) == 0x02 && last(0x30, 1, 0x8E) == 0x40 && last(0x30, 9, 0x58) == 0x2C &&
          last(0x30, 9, 0x59) == 0xAF && last(0x30, 9, 0x5B) == 0x52, "ch3 1080P30");
    /* 3M18 (vendor nvp6134_setchn_ahd_3MNRT): AHD_MD 4 and SPL_MD 4 as
     * Table 2.1, ADC 0x43, 1x8F 0x40, FSC A7 57 CA 52 at 0x5C. */
    CHECK(last(0x30, 0, 0x84) == 0x04 && last(0x30, 0, 0x88) == 0x04 && last(0x30, 1, 0x87) == 0x43 &&
          last(0x30, 1, 0x8F) == 0x40 && last(0x30, 9, 0x5C) == 0xA7, "ch4 3M18");
    CHECK(d.caps->partial_fmts == 0, "6134 nothing partial");
    CHECK(fb.sleeps == 4, "a restart per channel");

    /* D1 (vendor nvp6134_setchn_720h): SD_MD 7 for PAL, 6 for NTSC. */
    CHECK(afe_set_input(&d, 0, AFE_FMT_CVBS_PAL_D1) == 0 && last(0x30, 0, 0x81) == 0x70, "PAL D1");
    CHECK(afe_set_input(&d, 1, AFE_FMT_CVBS_NTSC_D1) == 0 && last(0x30, 0, 0x82) == 0x60 &&
          last(0x30, 0, 0x09) == 0xA0, "NTSC D1");
    /* 5M12.5 (vendor nvp6134_setchn_ahd_5MNRT): SPL_MD 5; it leaves
     * AHD_MD as the no-video mode had it (3), written here. */
    fake_log_clear();
    CHECK(afe_set_input(&d, 0, AFE_FMT_AHD_5M12) == 0 && last(0x30, 0, 0x81) == 0x03 &&
          last(0x30, 0, 0x85) == 0x05 && last(0x30, 9, 0x50) == 0x5F, "5M12.5");
    /* 4M15 (vendor nvp6134_setchn_ahd_QHD_NRT over _QHD): ADC 0xE5 on an
     * even channel, 0x05 on an odd one, both rewritten 0x00; AHD_MD and
     * SPL_MD end at 4. */
    fake_log_clear();
    CHECK(afe_set_input(&d, 1, AFE_FMT_AHD_4M15) == 0 && find_w(0, 0x30, 1, 0x85, 0x05) >= 0 &&
          find_w(0, 0x30, 1, 0x85, 0xE5) < 0 && last(0x30, 1, 0x85) == 0x00 && last(0x30, 0, 0x82) == 0x04 &&
          last(0x30, 0, 0x86) == 0x04, "4M15 on an odd channel");

    /* TVI and CVI (vendor nvp6134_setchn_exta_720p, _exc_720p,
     * _ext_1080p2530): AHD_MD 7/2/3 with SPL_MD 1 (TVI) or 2 (CVI). */
    CHECK(afe_set_input(&d, 2, AFE_FMT_CVI_720P25) == 0 && last(0x30, 0, 0x83) == 0x07 &&
          last(0x30, 0, 0x87) == 0x02 && last(0x30, 1, 0x8E) == 0x20, "CVI 720P25");
    CHECK(afe_set_input(&d, 2, AFE_FMT_TVI_720P30) == 0 && last(0x30, 0, 0x83) == 0x06 &&
          last(0x30, 0, 0x87) == 0x01 && last(0x30, 1, 0x86) == 0x55 && last(0x30, 0, 0x0A) == 0x60, "TVI 720P30");
    CHECK(afe_set_input(&d, 2, AFE_FMT_TVI_1080P25) == 0 && last(0x30, 0, 0x83) == 0x03 &&
          last(0x30, 0, 0x87) == 0x01 && last(0x30, 1, 0x86) == 0xF5, "TVI 1080P25");

    /* Output ports: the Xiongmai board's 2-mux 720P, as the vendor's
     * nvp6134_set_portmode(chip, 1|2, NVP6134_OUTMODE_2MUX_HD, 0|1) set
     * it. Port 1 carries channels 1,2 and port 2 channels 3,4 (0x10 /
     * 0x32 in VPORT_x_SEQ, Table 2.5 p21), CH_OUT_SEL 2 in 0xC8[7:4] /
     * 0xC9[3:0] (p45, p78), 148.5 MHz: OCLK 0x46 (p79); channel IDs 0,1
     * per port (bank 0 0x55/0x56 0x10), 2mix cif off (1xE4/E5 0x00), TM
     * clock auto (1xA1/A2 0x00). */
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
    CHECK(reg_now(0x30, 0, 0x55) == 0x10 && reg_now(0x30, 0, 0x56) == 0x10 && last(0x30, 1, 0xE4) == 0 &&
          last(0x30, 1, 0xE5) == 0 && last(0x30, 1, 0xA1) == 0 && last(0x30, 1, 0xA2) == 0,
          "CHID %#x %#x", reg_now(0x30, 0, 0x55), reg_now(0x30, 0, 0x56));
    /* VCLK_1/2_EN [6:5], VDO_1/2_EN [2:1] (p78). */
    CHECK(reg_now(0x30, 1, 0xCA) == 0x66, "port enables %#x", reg_now(0x30, 1, 0xCA));
    /* The vendor's other port modes: 1MUX_HD (one 720P) 74.25 MHz on its
     * second phase, 0x16. */
    afe_port_cfg_t one = { .mux = 1, .in = { 1 }, .delay = -1 };
    CHECK(afe_set_port(&d, 0, &one) == 0 && reg_now(0x30, 1, 0xCD) == 0x16 && reg_now(0x30, 1, 0xC2) == 0x11,
          "1MUX_HD %#x", reg_now(0x30, 1, 0xCD));
    one.phase = 1;      /* the selector's first step, asked for */
    CHECK(afe_set_port(&d, 0, &one) == 0 && reg_now(0x30, 1, 0xCD) == 0x06, "phase step 0");
    one.phase = 5;
    CHECK(afe_set_port(&d, 0, &one) == AFE_EINVAL, "74.25 MHz has four phases");
    CHECK(afe_set_port(&d, 0, &p0) == 0, "port 1 back to 2-mux");

    /* SD: 2MUX_SD is 74.25 MHz (0x16), 2mix cif on, TM clock manual;
     * 4MUX_SD 148.5 (0x46), channel IDs 0-3 (0x56 = 0x32). */
    CHECK(afe_set_port(&d, 0, NULL) == 0 && afe_set_port(&d, 1, NULL) == 0, "ports forgotten");
    all(f, AFE_FMT_CVBS_PAL_960H);
    CHECK(afe_set_inputs(&d, f) == 0, "6134 all PAL 960H");
    CHECK(afe_set_port(&d, 1, &p1) == 0 && reg_now(0x30, 1, 0xCE) == 0x16 && last(0x30, 1, 0xE4) == 0x10 &&
          last(0x30, 1, 0xE5) == 0x10 && last(0x30, 1, 0xA2) == 0x20, "2MUX_SD %#x", reg_now(0x30, 1, 0xCE));
    afe_port_cfg_t q4 = { .mux = 4, .in = { 0, 1, 2, 3 }, .delay = -1 };
    CHECK(afe_set_port(&d, 0, &q4) == 0 && reg_now(0x30, 1, 0xCD) == 0x46 && reg_now(0x30, 1, 0xC2) == 0x10 &&
          reg_now(0x30, 1, 0xC3) == 0x32 && reg_now(0x30, 0, 0x55) == 0x10 && reg_now(0x30, 0, 0x56) == 0x32 &&
          last(0x30, 1, 0xE4) == 0x00 && last(0x30, 1, 0xA1) == 0x20 && (reg_now(0x30, 1, 0xC8) >> 4) == 8,
          "4MUX_SD %#x %#x", reg_now(0x30, 1, 0xCD), reg_now(0x30, 0, 0x56));
    CHECK(afe_set_port(&d, 0, NULL) == 0 && afe_set_port(&d, 1, NULL) == 0, "ports forgotten");
    all(f, AFE_FMT_AHD_720P25);
    CHECK(afe_set_inputs(&d, f) == 0 && afe_set_port(&d, 0, &p0) == 0 && afe_set_port(&d, 1, &p1) == 0,
          "board ports again");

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
    CHECK(afe_set_port(&d, 0, &x4) == 0 && reg_now(0x30, 1, 0xCD) == 0x66,
          "297 MHz on one edge: select 6 (\"single up\", Sofia's 0x66 on the AHB7004T)");
    x4.dual_edge = 1;
    CHECK(afe_set_port(&d, 0, &x4) == 0, "297 MHz dual edge");
    /* The vendor's 4MUX_FHD_X: 0x46, the first phase. */
    CHECK(reg_now(0x30, 1, 0xC2) == 0x98 && reg_now(0x30, 1, 0xC3) == 0xBA &&
          (reg_now(0x30, 1, 0xC8) >> 4) == 8 && reg_now(0x30, 1, 0xCD) == 0x46,
          "X 4-mux %#x %#x %#x", reg_now(0x30, 1, 0xC2), reg_now(0x30, 1, 0xC3), reg_now(0x30, 1, 0xC8));
    /* 2MUX_FHD: two 1080P at 297 MHz on both edges, 0x56. */
    afe_port_cfg_t f2 = { .mux = 2, .in = { 2, 3 }, .dual_edge = 1, .delay = -1 };
    CHECK(afe_set_port(&d, 1, &f2) == 0 && reg_now(0x30, 1, 0xCE) == 0x56, "2MUX_FHD %#x", reg_now(0x30, 1, 0xCE));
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
        /* the vendor's nvp6134_vfmt_convert() */
        { 0x03, AFE_FMT_AHD_3M18 }, { 0x04, AFE_FMT_AHD_3M18 }, { 0x4F, AFE_FMT_AHD_4M15 },
        { 0xA0, AFE_FMT_AHD_5M12 }, { 0x26, AFE_FMT_TVI_720P25 }, { 0x2B, AFE_FMT_CVI_720P30 },
        { 0x34, AFE_FMT_TVI_1080P25 }, { 0x35, AFE_FMT_CVI_1080P30 },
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
    /* The values below are Rockchip's NVP6158 driver's (rockchip-linux/
     * kernel develop-5.10, drivers/media/i2c/nvp6158_drv; "vendor"):
     * nvp6158_video_decoder_init, nvp6158_set_chnmode with its EQ table at
     * distance 0, nvp6158_set_portmode, nvp6158_video_fmt_det. */
    fake_reset();
    afe_dev_t d;
    memset(&d, 0, sizeof d);
    fake_chip(0x31, 0, 0xA0, 0x00);
    CHECK(afe_identify(&bus, 0x31, &d) == 0, "6158 identify");
    fake_log_clear();
    CHECK(afe_init(&d) == 0, "6158 init");
    /* nvp6158_system_init: EACH_REG_SET, the bank 1 0x80 reset 0x40,
     * 0x61, 0x60 with 30 ms between, both ports on. */
    int i40 = find_w(0, 0x31, 1, 0x80, 0x40);
    CHECK(last(0x31, 0, 0x80) == 0x0F && i40 >= 0 && fb.log[i40 + 1].reg == 0xFF && fb.log[i40 + 1].val == 30 &&
          find_w(i40, 0x31, 1, 0x80, 0x61) >= 0 && last(0x31, 1, 0x80) == 0x60 && last(0x31, 1, 0xCA) == 0x66,
          "6158 system init");
    /* Every channel in auto detection (0x13:0x30/0x31 bits ch and 4+ch,
     * 0x32 bit ch; 0x13:0x40-0x4F), parked in the no-video mode (0x81
     * 0x0A, 0x85 0x02, 1x8C 0x55) behind the background colour (0:0x7A/
     * 0x7B nibbles 0xF); the "3M RT" set in banks 0x0A/0x0B. */
    CHECK(reg_now(0x31, 0x13, 0x30) == 0xFF && reg_now(0x31, 0x13, 0x31) == 0xFF &&
          reg_now(0x31, 0x13, 0x32) == 0x0F && last(0x31, 0x13, 0x40) == 0x07 && last(0x31, 0x13, 0x4F) == 0x62,
          "auto detection %#x", reg_now(0x31, 0x13, 0x30));
    for (int ch = 0; ch < 4; ++ch)
        CHECK(last(0x31, 0, (uint8_t)(0x81 + ch)) == 0x0A && last(0x31, 0, (uint8_t)(0x85 + ch)) == 0x02 &&
              last(0x31, 1, (uint8_t)(0x8C + ch)) == 0x55 && last(0x31, (uint8_t)(5 + ch), 0x58) == 0x47,
              "ch%d no-video", ch + 1);
    CHECK(reg_now(0x31, 0, 0x7A) == 0xFF && reg_now(0x31, 0, 0x7B) == 0xFF && last(0x31, 0, 0x78) == 0xAA,
          "hidden %#x", reg_now(0x31, 0, 0x7A));
    CHECK(last(0x31, 0x0A, 0x00) == 0x80 && last(0x31, 0x0A, 0x9F) == 0xCC && last(0x31, 0x0B, 0x1F) == 0xCC,
          "3M RT set");
    CHECK(fb.sleeps == 2, "init pauses %d", fb.sleeps);

    /* Auto detection: the format code in bank 0x13 0xF0+ch (the driver's
     * VFC; nvp6158_arrVfcType). */
    afe_status_t st;
    fb.chip[1].regs[0][0xA8] = 0x00;
    fb.chip[1].regs[0x13][0xF0] = 0x26;
    fb.chip[1].regs[0x13][0xF1] = 0x52;
    fb.chip[1].regs[0x13][0xF2] = 0x7F;
    CHECK(afe_detect(&d, 0, &st) == 0 && st.fmt == AFE_FMT_TVI_720P25 && !st.guessed, "VFC 0x26 TVI 720P25");
    CHECK(afe_detect(&d, 1, &st) == 0 && st.fmt == AFE_FMT_AHD_4M15, "VFC 0x52 AHD 4M15");
    CHECK(afe_detect(&d, 2, &st) == 0 && st.fmt == AFE_FMT_NONE, "VFC 0x7F nothing");
    /* 0x36 is CVI 1080P25 or AHD 1080P25: 0x13:0xAB after 0x13:0x2B = ch
     * (cvi_ahd_1080p_distinguish), AHD at 0x09 or less. */
    fb.chip[1].regs[0x13][0xF3] = 0x36;
    fb.chip[1].regs[0x13][0xAB] = 0x05;
    CHECK(afe_detect(&d, 3, &st) == 0 && st.fmt == AFE_FMT_AHD_1080P25 && last(0x31, 0x13, 0x2B) == 3,
          "0x36, 0xAB 0x05: AHD");
    fb.chip[1].regs[0x13][0xAB] = 0x20;
    CHECK(afe_detect(&d, 3, &st) == 0 && st.fmt == AFE_FMT_CVI_1080P25, "0x36, 0xAB 0x20: CVI");

    fake_log_clear();
    afe_fmt_t f[AFE_MAX_INPUTS] = { AFE_FMT_AHD_720P25, AFE_FMT_CVBS_NTSC_960H, AFE_FMT_AHD_1080P25,
                                    AFE_FMT_TVI_1080P30 };
    CHECK(afe_set_inputs(&d, f) == 0, "6158 inputs");
    /* AHD20_720P_25P: format_set1 (AHD_MD) 7, format_set2 0, ADC 0x02,
     * DEC 0x40, v_delay 0x21, EQ band 0x77; auto detection off for the
     * channel; the restart; the picture shown (0x7A nibble 1). */
    CHECK(last(0x31, 0, 0x81) == 0x07 && last(0x31, 0, 0x85) == 0x00 && last(0x31, 1, 0x84) == 0x02 &&
          last(0x31, 1, 0x8C) == 0x40 && last(0x31, 0, 0x64) == 0x21 && last(0x31, 5, 0x58) == 0x77,
          "ch1 720P25 %#x", last(0x31, 0, 0x81));
    CHECK((reg_now(0x31, 0x13, 0x30) & 0x11) == 0 && (reg_now(0x31, 0x13, 0x32) & 1) == 0 &&
          last(0x31, 9, 0x40) == 0x00 && (reg_now(0x31, 0, 0x7A) & 0x0F) == 0x1 && last(0x31, 5, 0x2C) == 0x08,
          "ch1 auto off, shown");
    /* AHD20_SD_H960_NT: SD_MD 0, VIDEO_FORMAT 0xA0, FLD_INV (0x54 bit
     * 5) on, ADC 0x06, DEC 0xA6, V_DELAY 0xD0; restart ends 0x60. */
    CHECK(last(0x31, 0, 0x82) == 0x00 && last(0x31, 0, 0x09) == 0xA0 && (reg_now(0x31, 0, 0x54) & 0x20) &&
          last(0x31, 1, 0x85) == 0x06 && last(0x31, 1, 0x8D) == 0xA6 && last(0x31, 0, 0x5D) == 0xD0 &&
          last(0x31, 9, 0x41) == 0x60, "ch2 NTSC 960H");
    CHECK(last(0x31, 0, 0x83) == 0x03 && (reg_now(0x31, 0, 0x54) & 0x40) == 0, "ch3 1080P25");
    /* TVI_FHD_30P: AHD_MD 2 with SPL 1, ADC 0x05, DEC 0x44. */
    CHECK(last(0x31, 0, 0x84) == 0x02 && last(0x31, 0, 0x88) == 0x01 && last(0x31, 1, 0x87) == 0x05 &&
          last(0x31, 1, 0x8F) == 0x44, "ch4 TVI 1080P30");
    CHECK(fb.sleeps == 4, "a restart per channel: %d", fb.sleeps);
    /* AHD30_8M_7_5P: format_set1 0, format_set2 8. */
    CHECK(afe_set_input(&d, 0, AFE_FMT_AHD_8M7) == 0 && last(0x31, 0, 0x81) == 0x00 && last(0x31, 0, 0x85) == 0x08,
          "8M7.5");
    /* AHD 720P30: the AFE power-down pulse first (bank 0 0x00 bit 0). */
    fake_log_clear();
    CHECK(afe_set_input(&d, 1, AFE_FMT_AHD_720P30) == 0 && find_w(0, 0x31, 0, 0x01, 0x11) >= 0 &&
          last(0x31, 0, 0x01) == 0x10 && last(0x31, 0, 0x82) == 0x06, "720P30 with its AFE pulse");
    CHECK(d.caps->partial_fmts == 0, "6158 nothing partial");

    /* Once set, the code is read from bank 5+ch 0xF0 (the driver's
     * debounce). */
    fb.chip[1].regs[5][0xF0] = 0x21;
    fb.chip[1].regs[0x13][0xF0] = 0x7F;
    CHECK(afe_detect(&d, 0, &st) == 0 && st.fmt == AFE_FMT_AHD_720P25, "set channel: bank 5 code");

    /* Ports (nvp6158_set_portmode): the NVP6134C's layout with this
     * driver's clocks. 1MUX_FHD on port 2: 0x56, TM auto. */
    all(f, AFE_FMT_AHD_1080P25);
    CHECK(afe_set_inputs(&d, f) == 0, "6158 all 1080P25");
    afe_port_cfg_t p = { .mux = 1, .in = { 2 }, .delay = -1 };
    CHECK(afe_set_port(&d, 1, &p) == 0, "6158 port 2");
    CHECK(reg_now(0x31, 1, 0xC4) == 0x22 && (reg_now(0x31, 1, 0xC9) & 0x0F) == 0 &&
          reg_now(0x31, 1, 0xCE) == 0x56 && last(0x31, 1, 0xA2) == 0x00 && last(0x31, 1, 0xE4) == -1,
          "1MUX_FHD on port 2: %#x %#x", reg_now(0x31, 1, 0xC4), reg_now(0x31, 1, 0xCE));
    /* 2MUX_FHD: two 1080P at 297 on both edges, 0x56. */
    afe_port_cfg_t p2 = { .mux = 2, .in = { 0, 1 }, .dual_edge = 1, .delay = -1 };
    CHECK(afe_set_port(&d, 0, &p2) == 0 && reg_now(0x31, 1, 0xCD) == 0x56 && last(0x31, 1, 0xA1) == 0x00,
          "2MUX_FHD %#x", reg_now(0x31, 1, 0xCD));
    /* 2MUX_HD: two 720P, 148.5 MHz 0x58, TM manual. */
    CHECK(afe_set_port(&d, 0, NULL) == 0 && afe_set_port(&d, 1, NULL) == 0, "ports forgotten");
    all(f, AFE_FMT_AHD_720P25);
    CHECK(afe_set_inputs(&d, f) == 0, "6158 all 720P25");
    p2.dual_edge = 0;
    CHECK(afe_set_port(&d, 0, &p2) == 0 && reg_now(0x31, 1, 0xCD) == 0x58 && last(0x31, 1, 0xA1) == 0x20,
          "2MUX_HD %#x", reg_now(0x31, 1, 0xCD));
    /* 4MUX_SD: 148.5 MHz 0x58, TM manual, channel IDs 0-3. */
    CHECK(afe_set_port(&d, 0, NULL) == 0, "port forgotten");
    all(f, AFE_FMT_CVBS_PAL_D1);
    CHECK(afe_set_inputs(&d, f) == 0 && last(0x31, 0, 0x81) == 0x70, "6158 all PAL D1");
    afe_port_cfg_t q4 = { .mux = 4, .in = { 0, 1, 2, 3 }, .delay = -1 };
    CHECK(afe_set_port(&d, 0, &q4) == 0 && reg_now(0x31, 1, 0xCD) == 0x58 && last(0x31, 1, 0xA1) == 0x20 &&
          reg_now(0x31, 0, 0x56) == 0x32, "4MUX_SD %#x", reg_now(0x31, 1, 0xCD));
}

/* ---- NVP6114 ------------------------------------------------------------------ */

static void test_nvp6114(void)
{
    fake_reset();
    afe_dev_t d = one_chip(0x32, 1, 0x83, 0x00);
    afe_fmt_t f[AFE_MAX_INPUTS];
    all(f, AFE_FMT_AHD_720P25);
    CHECK(afe_set_inputs(&d, f) == 0, "6114 720P25");
    /* HiSilicon's SDK driver ("vendor": Hi3520DV200 MPP 1.0.5.0 nvp6114,
     * nvp6114_720p_25fps then nvp6114_960H_setting(PAL, 0)): AHD_MD 7
     * (bank 3 0x5C[6:4], p95), AHD_DATA_EN all (bank 1 0xD3, p94),
     * HAR_MODE AHD (bank 4 0x5C, p95); its tables' bank 3 0x06 0x60 where
     * the datasheet's 25P column has 0x40 (p52); H_DELAY 0x64; the PLL
     * at 0x03/0x10 with its pauses. The ports are left to set_port. */
    CHECK(last(0x32, 3, 0x5C) == 0x70 && last(0x32, 1, 0xD3) == 0x0F && last(0x32, 4, 0x5C) == 0xFF,
          "25P: %#x %#x %#x", last(0x32, 3, 0x5C), last(0x32, 1, 0xD3), last(0x32, 4, 0x5C));
    CHECK(last(0x32, 3, 0x06) == 0x60 && last(0x32, 0, 0x88) == 0x0C && last(0x32, 0, 0x58) == 0x64 &&
          last(0x32, 1, 0x4A) == 0x03 && last(0x32, 1, 0x4B) == 0x10 && fb.sleeps == 4 && last(0x32, 1, 0xCA) == -1,
          "25P table: %#x %#x %d", last(0x32, 3, 0x06), last(0x32, 0, 0x58), fb.sleeps);
    fake_log_clear();
    all(f, AFE_FMT_AHD_720P30);
    CHECK(afe_set_inputs(&d, f) == 0 && last(0x32, 3, 0x5C) == 0x60 && last(0x32, 0, 0x58) == 0xA0 &&
          last(0x32, 0, 0x40) == 0xFD, "30P: %#x %#x", last(0x32, 3, 0x5C), last(0x32, 0, 0x58));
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
    /* The vendor's 2-mux AHD clock: 0x66 (144 MHz, delay 6). */
    CHECK(reg_now(0x32, 1, 0xC0) == 0x10 && reg_now(0x32, 1, 0xC2) == 0x32 && reg_now(0x32, 1, 0xC8) == 0x22 &&
          reg_now(0x32, 1, 0xCC) == 0x66 && reg_now(0x32, 1, 0xCD) == 0x66 && (reg_now(0x32, 1, 0xCA) & 3) == 3,
          "2-mux AHD: %#x %#x %#x", reg_now(0x32, 1, 0xC0), reg_now(0x32, 1, 0xC8), reg_now(0x32, 1, 0xCC));
    afe_port_cfg_t p4 = { .mux = 4, .in = { 0, 1, 2, 3 }, .delay = -1 };
    CHECK(afe_set_port(&d, 0, &p4) == AFE_EUNSUP, "4 x AHD");
    p0.mux = 1;
    CHECK(afe_set_port(&d, 0, &p0) == 0 && (reg_now(0x32, 1, 0xCC) >> 4) == 4 &&
          (reg_now(0x32, 1, 0xC8) & 0x0F) == 0, "1-ch AHD at 72 MHz (2.10.2, p18)");
    /* A mode change re-applies the ports over the table's own. */
    fake_log_clear();
    afe_set_inputs(&d, f);
    CHECK(reg_now(0x32, 1, 0xCC) == 0x46 && (reg_now(0x32, 1, 0xC8) & 0x0F) == 0, "port 1 kept: %#x",
          reg_now(0x32, 1, 0xCC));

    /* 960H (vendor nvp6114_960H_setting(PAL, 0x0F) over the 25P tables):
     * VIDEO_FORMAT 0xDD, STD_MODE_SEL 1 (bank 3 0x62 0x21, p95), AUD_ENABLE
     * (bank 1 0x3E[7], p94), AHD off, H_DELAY 0x40, pair modes 1x50 0x77;
     * 4 x 960H at 144 MHz (p21). */
    all(f, AFE_FMT_CVBS_PAL_960H);
    CHECK(afe_set_inputs(&d, f) == 0, "6114 PAL 960H");
    CHECK(reg_now(0x32, 0, 0x08) == 0xDD && reg_now(0x32, 0, 0x0B) == 0xDD && reg_now(0x32, 3, 0x62) == 0x21 &&
          (reg_now(0x32, 1, 0x3E) & 0x80) && reg_now(0x32, 3, 0x5C) == 0 && reg_now(0x32, 1, 0xD3) == 0 &&
          reg_now(0x32, 0, 0x58) == 0x40 && reg_now(0x32, 1, 0x50) == 0x77, "SD PAL 960H");
    CHECK(!(d.caps->partial_fmts & AFE_FMT_BIT(AFE_FMT_CVBS_PAL_960H)) &&
          (d.caps->partial_fmts & AFE_FMT_BIT(AFE_FMT_CVBS_PAL_D1)), "6114: only D1 partial");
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
    /* Grain Media's GM8136 SDK ("vendor", nvp1914_pal_960h_4ch): 0x08-0x0B
     * 0xDD, contrast 0x6B as 9.2 (p105); brightness 0x08 and 1xA0 0x4D
     * where 9.2 has 0x05 and 0x0D; SEL960H 0 (9.5, p106); the R2 fix's
     * Y/H delay 0x13/0x07; PLL 144 MHz. */
    CHECK(last(0x33, 0, 0x08) == 0xDD && last(0x33, 0, 0x0B) == 0xDD && last(0x33, 0, 0x0C) == 0x08 &&
          last(0x33, 0, 0x10) == 0x6B && last(0x33, 1, 0xA0) == 0x4D && last(0x33, 3, 0x63) == 0x00 &&
          last(0x33, 0, 0x30) == 0x13 && last(0x33, 0, 0x58) == 0x07 && last(0x33, 1, 0x4A) == 0x03,
          "PAL table");
    fake_log_clear();
    all(f, AFE_FMT_CVBS_NTSC_D1);
    CHECK(afe_set_inputs(&d, f) == 0, "1914 NTSC D1");
    /* Vendor nvp1914_ntsc_720h_4ch: 0x18 0x22, bank 3 0x54 0x8B, 0x63 0xFF,
     * 0x81-0x87 0x48 as 9.4 SH720 (p106); the R2 fix's Y_DELAY 0x12 and
     * H_DELAY 0x6D ("VALUE NEEDS TO BE ODD") where 9.4 has 0x11 and 0x6E. */
    CHECK(last(0x33, 0, 0x08) == 0xA0 && last(0x33, 0, 0x18) == 0x22 && last(0x33, 0, 0x30) == 0x12 &&
          last(0x33, 0, 0x5B) == 0x6D && last(0x33, 3, 0x54) == 0x8B && last(0x33, 3, 0x63) == 0xFF &&
          last(0x33, 3, 0x81) == 0x48 && last(0x33, 3, 0x87) == 0x48,
          "NTSC SH720: 0x30=%#x 0x5B=%#x", last(0x33, 0, 0x30), last(0x33, 0, 0x5B));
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
    afe_port_cfg_t ph = { .mux = 1, .in = { 0 }, .phase = 4, .delay = 5 };
    CHECK(afe_set_port(&d, 0, &ph) == 0 && reg_now(0x33, 1, 0xCC) == 0x35, "phase 4 delay 5: %#x",
          reg_now(0x33, 1, 0xCC));
    ph.phase = 5;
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
    /* DEV_ID 0x80 is an NVP1914 R0/R1's too: four inputs, until the
     * board says it is an NVP1918. */
    CHECK(d.caps->inputs == 4 && afe_full_inputs(&d) == 0 && d.caps->inputs == 8 && !strcmp(afe_name(&d), "NVP1918") &&
              afe_full_inputs(&d) == AFE_EINVAL,
          "0x80: 4 inputs; 8 when the board says NVP1918");
    afe_fmt_t f[AFE_MAX_INPUTS];
    all(f, AFE_FMT_CVBS_NTSC_D1);
    CHECK(afe_set_inputs(&d, f) == 0, "1918 NTSC D1");
    /* Vendor nvp1918_ntsc_720h_4ch: VIDEO_FORMAT 1-4 and 5-8 (0x88, p72)
     * 0xA0; Y/H delay 0x12/0x96 (9.4 SH720, p118: 0x06/0xA2) on channels
     * 1-4 and 5-8 (0xB0 / 0xD8); bank 3 0x63 0xFF, 0x81-0x8F 0x40 for all
     * eight; the PLL at 144 MHz (0x4A/0x4B 0x03/0x10, 9.1's 0x22/0x20 is
     * 108) and latched (0x48, 0x38, soft reset). */
    CHECK(last(0x30, 0, 0x08) == 0xA0 && last(0x30, 0, 0x8B) == 0xA0, "1918 VIDEO_FORMAT");
    CHECK(last(0x30, 0, 0x30) == 0x12 && last(0x30, 0, 0xB3) == 0x12 && last(0x30, 0, 0x58) == 0x96 &&
          last(0x30, 0, 0xDB) == 0x96 && last(0x30, 3, 0x63) == 0xFF && last(0x30, 3, 0x8F) == 0x40,
          "1918 SH720 incl. ch5-8");
    int pll = find_w(0, 0x30, 1, 0x4A, 0x03);
    CHECK(pll >= 0 && last(0x30, 1, 0x4B) == 0x10 && find_w(pll, 0x30, 1, 0x48, 0x61) > pll &&
          find_w(pll, 0x30, 1, 0x48, 0x40) > pll && last(0x30, 1, 0x48) == 0x60 && fb.sleeps == 2, "1918 PLL");
    CHECK(d.caps->partial_fmts == 0, "1918 nothing partial");
    fake_log_clear();
    all(f, AFE_FMT_CVBS_PAL_960H);
    CHECK(afe_set_inputs(&d, f) == 0 && last(0x30, 3, 0x80) == 0x40 && last(0x30, 3, 0x89) == 0x08 &&
          last(0x30, 3, 0x62) == 0x01 && last(0x30, 3, 0x68) == 0x55 && last(0x30, 2, 0x12) == 0xFF,
          "1918 960H block");
    /* Port 4 with channels 7, 8 (VPORT values 0-7, p99): 0xC6 0x76,
     * CH_OUT_SELD [7:4] in 0xC9 (p99). */
    afe_port_cfg_t c = { .mux = 2, .in = { 6, 7 }, .delay = -1 };
    CHECK(afe_set_port(&d, 3, &c) == 0 && reg_now(0x30, 1, 0xC6) == 0x76 && reg_now(0x30, 1, 0xC7) == 0x76 &&
          (reg_now(0x30, 1, 0xC9) >> 4) == 2 && (reg_now(0x30, 1, 0xCF) >> 4) == 4 &&
          (reg_now(0x30, 1, 0xCA) & 0x08), "1918 port 4");
    /* 4 x D1 is 144 MHz (CH_OUT_SEL 8, p99). */
    afe_port_cfg_t c4 = { .mux = 4, .in = { 0, 1, 2, 3 }, .delay = -1 };
    /* The vendors' 4-channel port clock: 0x70. */
    CHECK(afe_port_rate_khz(&d, &c4) == 144000 && afe_set_port(&d, 0, &c4) == 0 &&
          (reg_now(0x30, 1, 0xC8) & 0x0F) == 8 && reg_now(0x30, 1, 0xCC) == 0x70, "1918 4 x D1");
    /* Channels 5-8: NOVID bits 4-7 (p101), Auto_NT_05-08 in 0xF0 (p105). */
    fb.chip[0].regs[1][0xD8] = 0x0F;
    fb.chip[0].regs[1][0xF0] = 0x02;      /* channel 5: found, PAL */
    uint32_t loss;
    CHECK(afe_video_loss(&d, &loss) == 0 && loss == 0x0F, "1918 loss %#x", (unsigned)loss);
    afe_status_t st;
    CHECK(afe_detect(&d, 4, &st) == 0 && st.fmt == AFE_FMT_CVBS_PAL_960H, "1918 ch5 PAL (960H set): %d", st.fmt);
}

static void test_nvp1918c(void)
{
    fake_reset();
    afe_dev_t d = one_chip(0x31, 1, 0x82, 0x00);
    afe_fmt_t f[AFE_MAX_INPUTS];
    all(f, AFE_FMT_CVBS_PAL_D1);
    CHECK(afe_set_inputs(&d, f) == 0, "1918C PAL D1");
    /* Vendor nvp1918c_pal_720h_4ch: 0x08 and 0x88 0xDD (8.2, p107); 0x18/
     * 0x99 kept at 0x88 where 8.4 SH720 (p108) has 0x44; bank 3 0x53 0x00,
     * 0x62 0x01, 0x63 0xFF; the PLL (bank 1 0x4A/0x4B 0x03/0x10, the grid
     * row the Markdown spaced out) latched. */
    CHECK(last(0x31, 0, 0x08) == 0xDD && last(0x31, 0, 0x88) == 0xDD, "1918C VIDEO_FORMAT");
    CHECK(last(0x31, 0, 0x18) == 0x88 && last(0x31, 0, 0x99) == 0x88 && last(0x31, 3, 0x53) == 0x00 &&
          last(0x31, 3, 0x62) == 0x01 && last(0x31, 3, 0x63) == 0xFF && last(0x31, 1, 0x4A) == 0x03 &&
          last(0x31, 1, 0x38) == 0x08, "1918C SH720: %#x %#x", last(0x31, 0, 0x18), last(0x31, 0, 0x99));
    CHECK(d.caps->partial_fmts == 0, "1918C fully documented");
    /* The recommended setting's ports (8.1, p105: 0x10 0x32 0x54 0x76,
     * CH_OUT_SEL 0x88): channels 1-4 on port 1, 5-8 on port 2, 144 MHz. */
    afe_port_cfg_t a = { .mux = 4, .in = { 0, 1, 2, 3 }, .delay = -1 };
    afe_port_cfg_t b = { .mux = 4, .in = { 4, 5, 6, 7 }, .delay = -1 };
    CHECK(afe_set_port(&d, 0, &a) == 0 && afe_set_port(&d, 1, &b) == 0, "1918C ports");
    CHECK(reg_now(0x31, 1, 0xC0) == 0x10 && reg_now(0x31, 1, 0xC1) == 0x32 && reg_now(0x31, 1, 0xC2) == 0x54 &&
          reg_now(0x31, 1, 0xC3) == 0x76 && reg_now(0x31, 1, 0xC8) == 0x88 && reg_now(0x31, 1, 0xCC) == 0x70 &&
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
        CHECK(reg_now(a, 0, 0x81) == 0x07 && reg_now(a, 0, 0x84) == 0x07 && reg_now(a, 1, 0xC2) == 0x10 &&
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

    /* afe_setup stops at a chip that cannot: 1080N is no input format. */
    failed = -1;
    CHECK(afe_setup(devs, 2, AFE_FMT_AHD_1080N25, 1, 0, &failed) == AFE_EUNSUP && failed == 0, "setup refused");
}

/* A plan of two inputs on a four-input chip: the cameras on inputs 3
 * and 4 (AHD 720P30) have no say in the frame rate of inputs 1 and 2,
 * where the one camera is 720P25. */
static void test_plan_seen(void)
{
    fake_reset();
    afe_dev_t d = one_chip(0x30, 0, 0x90, 0x01);
    fb.chip[0].regs[0][0xA8] = 0x02;            /* input 2: no video */
    fb.chip[0].regs[0][0xE2] = 0x0F;
    fb.chip[0].regs[5][0xF0] = 0x21;            /* 720P25 */
    fb.chip[0].regs[7][0xF0] = 0x20;            /* 720P30 */
    fb.chip[0].regs[8][0xF0] = 0x20;
    afe_fmt_t seen[AFE_MAX_INPUTS];
    int n = afe_plan_seen(&d, 1, 2, seen);
    CHECK(n == 2 && seen[0] == AFE_FMT_AHD_720P25 && seen[1] == AFE_FMT_NONE, "the plan's two inputs only (%d)", n);
    int rate30 = -1, signal = -1;
    CHECK(afe_plan_vote(seen, n, "720P", &rate30, &signal) == 1 && rate30 == 0, "25 fps, as input 1's camera");
    CHECK(afe_plan_seen(&d, 1, 4, seen) == 4 && seen[2] == AFE_FMT_AHD_720P30, "all four when the plan has them");
    CHECK(afe_plan_vote(seen, 4, "720P", &rate30, &signal) == 3 && rate30 == 1,
          "counting the unused inputs (as hi_video_pipe did) would pick 30 fps");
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


/* ---- coax: the cameras' own controls ------------------------------------------ */

typedef struct {
    uint8_t bank, reg, val;         /* bank 0xFF: a pause of val ms */
} wexp_t;
#define PAUSE(ms) { 0xFF, 0, ms }

/* The log from `from` on, bank selections left out, against `e`. */
static int log_is(int from, const wexp_t *e, int n, const char *what)
{
    int k = 0, ok = 1;
    for (int i = from; i < fb.nlog && ok; ++i) {
        const wlog_t *w = &fb.log[i];
        if (w->addr && w->reg == 0xFF) continue;        /* bank select */
        wexp_t got = w->addr ? (wexp_t){ w->bank, w->reg, w->val } : (wexp_t)PAUSE(w->val);
        if (k >= n || got.bank != e[k].bank || got.reg != e[k].reg || got.val != e[k].val) {
            CHECK(0, "%s: write %d is %x:%02x=%02x, expected %x:%02x=%02x", what, k, got.bank, got.reg, got.val,
                  k < n ? e[k].bank : 0, k < n ? e[k].reg : 0, k < n ? e[k].val : 0);
            ok = 0;
        }
        ++k;
    }
    if (ok) CHECK(k == n, "%s: %d writes, expected %d", what, k, n);
    return ok;
}

static void test_coax(void)
{
    fake_reset();
    afe_dev_t d = one_chip(0x30, 0, 0x90, 0x01);
    CHECK(afe_coax_cmds(&d, 0, AFE_COAX_AUTO) == 0, "no coax before a format");
    CHECK(afe_coax_send(&d, 0, AFE_COAX_MENU) == AFE_EUNSUP, "no coax on an input without a format");
    afe_fmt_t f[AFE_MAX_INPUTS] = { AFE_FMT_AHD_720P25, AFE_FMT_AHD_1080P30, AFE_FMT_CVBS_PAL_960H,
                                    AFE_FMT_CVI_720P25 };
    CHECK(afe_set_inputs(&d, f) == 0, "mixed formats");

    /* What each protocol has (the vendor's coax.c tables): no "menu close"
     * but in CVI's (EXC_CMD_OSD_CLOSE); presets in the Pelco tables only. */
    uint32_t all_cmds = (1u << AFE_COAX_CMDS) - 1, close = 1u << AFE_COAX_MENU_CLOSE;
    uint32_t presets = (1u << AFE_COAX_PRESET1) | (1u << AFE_COAX_PRESET2) | (1u << AFE_COAX_PRESET3);
    CHECK(afe_coax_cmds(&d, 0, AFE_COAX_AUTO) == (all_cmds & ~close), "720P: acp16, no close");
    CHECK(afe_coax_cmds(&d, 0, AFE_COAX_ACP8) == (all_cmds & ~close & ~presets), "720P acp8: no presets");
    CHECK(afe_coax_cmds(&d, 0, AFE_COAX_CVI) == 0, "720P AHD is no CVI");
    CHECK(afe_coax_cmds(&d, 1, AFE_COAX_ACP16) == 0, "1080P has no 16-bit Pelco");
    CHECK(afe_coax_cmds(&d, 3, AFE_COAX_AUTO) == (all_cmds & ~presets), "CVI: close, no presets");
    CHECK(afe_coax_proto(&d, 0) == AFE_COAX_AUTO, "nothing set up yet");

    /* AHD 720P25 on channel 1, the vendor's AHD_PELCO_16BIT build:
     * acp_each_setting() with acp_set_baudrate()'s 720P_2530 branch (PAL),
     * then nvp6134_coax_command(PELCO_CMD_OSD). */
    static const wexp_t init16[] = {
        { 1, 0xA8, 0x01 }, { 1, 0xBC, 0x07 },
        { 5, 0x2F, 0x00 }, { 5, 0x30, 0x00 }, { 5, 0x31, 0x43 }, { 5, 0x32, 0xA2 }, { 5, 0x7C, 0x11 },
        { 5, 0x7D, 0x80 },
        { 5, 0x7C, 0x01 }, { 3, 0x02, 0x12 }, { 3, 0x07, 0x0D }, { 3, 0x0D, 0x50 }, { 3, 0x0E, 0x00 },
        { 3, 0x0B, 0x06 }, { 3, 0x2F, 0x00 },
        { 3, 0x60, 0x55 }, { 3, 0x0B, 0x10 }, { 3, 0x66, 0x80 }, { 3, 0x62, 0x05 }, { 3, 0x68, 0x70 },
        { 3, 0x63, 0x01 }, { 3, 0x64, 0x00 }, { 3, 0x67, 0x01 }, { 3, 0x3A, 0x01 }, PAUSE(10), { 3, 0x3A, 0x00 },
        PAUSE(200),
    };
    static const wexp_t menu16[] = {
        { 3, 0x0B, 0x06 }, PAUSE(20),
        { 3, 0x20, 0x00 }, { 3, 0x21, 0x00 }, { 3, 0x22, 0x00 }, { 3, 0x23, 0x00 },
        { 3, 0x0C, 0x01 }, PAUSE(30), { 3, 0x0C, 0x00 },
        { 3, 0x20, 0x00 }, { 3, 0x21, 0xC0 }, { 3, 0x22, 0xC0 }, { 3, 0x23, 0xFA },
        { 3, 0x0C, 0x01 }, PAUSE(70), { 3, 0x0C, 0x10 }, { 3, 0x0C, 0x00 }, PAUSE(30),
        { 3, 0x0B, 0x10 },
    };
    fake_log_clear();
    CHECK(afe_coax_send(&d, 0, AFE_COAX_MENU) == 0, "720P menu");
    CHECK(afe_coax_proto(&d, 0) == AFE_COAX_ACP16, "set up with acp16");
    int n_init = (int)(sizeof init16 / sizeof init16[0]);
    /* the set-up's writes, then the command's */
    int split = 0;
    for (int i = 0, k = 0; i < fb.nlog; ++i) {
        if (fb.log[i].addr && fb.log[i].reg == 0xFF) continue;
        if (++k == n_init) { split = i + 1; break; }
    }
    int keep = fb.nlog;
    fb.nlog = split;
    log_is(0, init16, n_init, "acp16 set-up");
    fb.nlog = keep;
    log_is(split, menu16, (int)(sizeof menu16 / sizeof menu16[0]), "acp16 menu");

    /* Down (PELCO_CMD_DOWN, 16-bit: 00 08 08 4C), once set up: no set-up again. */
    fake_log_clear();
    CHECK(afe_coax_send(&d, 0, AFE_COAX_DOWN) == 0, "720P down");
    CHECK(find_w(0, 0x30, 1, 0xA8, 0x01) < 0, "no second set-up");
    CHECK(reg_now(0x30, 3, 0x21) == 0x08 && reg_now(0x30, 3, 0x22) == 0x08 && reg_now(0x30, 3, 0x23) == 0x4C,
          "down's bytes");
    CHECK(afe_coax_send(&d, 0, AFE_COAX_MENU_CLOSE) == AFE_EUNSUP, "no close in acp16");

    /* The 8-bit variant (the vendor's #else branch; Table 7.4, p88): BAUD
     * 0x15, BL_TXST 0x0D (25p), BL_HSP 0x35, ACT_LEN 3, TX_BYTE_LENGTH 3. */
    fake_log_clear();
    CHECK(afe_coax_init(&d, 0, AFE_COAX_ACP8) == 0 && afe_coax_proto(&d, 0) == AFE_COAX_ACP8, "acp8 on 720P");
    CHECK(last(0x30, 5, 0x7C) == 0x11 && last(0x30, 3, 0x00) == 0x15 && last(0x30, 3, 0x03) == 0x0D &&
          last(0x30, 3, 0x0D) == 0x35 && last(0x30, 3, 0x05) == 0x03 && last(0x30, 3, 0x0A) == 0x03,
          "acp8 720P25 set-up");
    static const wexp_t menu8[] = {
        { 3, 0x0B, 0x10 }, PAUSE(20),
        { 3, 0x10, 0x00 }, { 3, 0x11, 0x00 }, { 3, 0x12, 0x00 }, { 3, 0x13, 0x00 },
        { 3, 0x09, 0x08 }, PAUSE(25), { 3, 0x09, 0x10 }, { 3, 0x09, 0x00 },
        { 3, 0x10, 0x00 }, { 3, 0x11, 0x03 }, { 3, 0x12, 0x00 }, { 3, 0x13, 0x5F },
        { 3, 0x09, 0x08 }, PAUSE(25), { 3, 0x09, 0x10 }, { 3, 0x09, 0x00 }, PAUSE(25),
        { 3, 0x0B, 0x10 },
    };
    fake_log_clear();
    CHECK(afe_coax_send(&d, 0, AFE_COAX_MENU) == 0, "acp8 menu");
    log_is(0, menu8, (int)(sizeof menu8 / sizeof menu8[0]), "acp8 menu");

    /* Channel 2, AHD 1080P30: bank 3 +0x80, bank 6; BL_HSP 0xBB (NTSC) where
     * Table 7.4 has 0x248; the MPP's second-channel values. */
    fake_log_clear();
    CHECK(afe_coax_send(&d, 1, AFE_COAX_UP) == 0, "1080P up");
    CHECK(last(0x30, 1, 0xA9) == 0x01 && last(0x30, 1, 0xBD) == 0x0F && last(0x30, 6, 0x7C) == 0x11 &&
          last(0x30, 3, 0x80) == 0x27 && last(0x30, 3, 0x8D) == 0xBB && last(0x30, 3, 0xE2) == 0x06,
          "1080P30 set-up on channel 2");
    CHECK(reg_now(0x30, 3, 0x91) == 0x08 && reg_now(0x30, 3, 0x93) == 0x32 && last(0x30, 3, 0x89) == 0x00 &&
          find_w(0, 0x30, 3, 0x89, 0x08) >= 0, "Pelco-D up into TX_DATA, shot");

    /* Channel 3, CVBS PAL: Coaxitron (PELCO_BAUD 0x1B, PELCO_TXST 0x0E,
     * BL_HSP 0x620, EVEN_SUM 1), bank 4; its 30 ms shot. */
    fake_log_clear();
    CHECK(afe_coax_send(&d, 2, AFE_COAX_PRESET2) == 0 && afe_coax_proto(&d, 2) == AFE_COAX_PELCO, "CVBS preset 2");
    CHECK(last(0x30, 1, 0xAA) == 0x02 && last(0x30, 4, 0x02) == 0x1B && last(0x30, 4, 0x0D) == 0x20 &&
          last(0x30, 4, 0x0E) == 0x06 && last(0x30, 4, 0x2F) == 0x01 && last(0x30, 7, 0x7C) == 0x11,
          "Coaxitron set-up");
    CHECK(reg_now(0x30, 4, 0x21) == 0xE0 && reg_now(0x30, 4, 0x23) == 0x40, "preset 2: 00 E0 00 40");

    /* Channel 4, CVI 720P25 (EXC_CMD_OSD_CLOSE): twelve bytes, the pre-shot,
     * bytes 13-14 at 0x10/0x11, 0xC1 0xFF pairs to 0x1B; PACKET_MODE 0x40. */
    fake_log_clear();
    CHECK(afe_coax_send(&d, 3, AFE_COAX_MENU_CLOSE) == 0 && afe_coax_proto(&d, 3) == AFE_COAX_CVI, "CVI close");
    CHECK(last(0x30, 4, 0x80) == 0x0B && last(0x30, 4, 0xE9) == 0x2B && find_w(0, 0x30, 4, 0x8B, 0x40) >= 0,
          "CVI 720P25 set-up: BAUD 0x0B, M_DUTY 0x2B (PAL), mode 0x40");
    int a = find_w(0, 0x30, 4, 0x91, 0xA5), b = find_w(0, 0x30, 4, 0x90, 0x81), c = find_w(0, 0x30, 4, 0x91, 0xF4);
    CHECK(a >= 0 && b > a && c > b && reg_now(0x30, 4, 0x92) == 0xC1 && reg_now(0x30, 4, 0x9B) == 0xFF &&
          reg_now(0x30, 4, 0x97) == 0xFF, "CVI bytes in order (%d %d %d)", a, b, c);
    CHECK(last(0x30, 4, 0x8B) == 0x10, "back to A-CP mode after");

    /* A format set on an input forgets its coax set-up. */
    CHECK(afe_set_input(&d, 0, AFE_FMT_AHD_720P30) == 0 && afe_coax_proto(&d, 0) == AFE_COAX_AUTO,
          "720P30: coax set up again");
    fake_log_clear();
    CHECK(afe_coax_init(&d, 0, AFE_COAX_AUTO) == 0 && last(0x30, 3, 0x07) == 0x0E, "PELCO_TXST 0x0E at 30p");
    CHECK(afe_coax_init(&d, 0, AFE_COAX_TVI) == AFE_EUNSUP, "AHD is no TVI");
    CHECK(afe_coax_send(&d, 9, AFE_COAX_MENU) == AFE_EINVAL && afe_coax_send(&d, 0, 99) == AFE_EINVAL, "bad args");
    CHECK(afe_coax_proto_by_name("acp16") == AFE_COAX_ACP16 && afe_coax_cmd_by_name("menu_close") ==
          AFE_COAX_MENU_CLOSE && afe_coax_cmd_by_name("x") < 0 && !strcmp(afe_coax_cmd_name(AFE_COAX_ENTER), "enter"),
          "names");

    /* No coax on the other chips yet (their drivers have none). */
    fake_reset();
    afe_dev_t o = one_chip(0x31, 1, 0x83, 0x00);
    all(f, AFE_FMT_AHD_720P25);
    CHECK(afe_set_inputs(&o, f) == 0 && afe_coax_cmds(&o, 0, AFE_COAX_AUTO) == 0 &&
          afe_coax_send(&o, 0, AFE_COAX_MENU) == AFE_EUNSUP, "NVP6114: no coax");
}

/* ---- picture adjustments -------------------------------------------------------- */

static void test_picture(void)
{
    fake_reset();
    afe_dev_t d = one_chip(0x30, 0, 0x90, 0x01);
    CHECK(afe_pic_caps(&d) == (1u << AFE_PICS) - 1, "every adjustment");
    /* A value set before the format: kept, written with its set-up. */
    CHECK(afe_pic_set(&d, 1, AFE_PIC_BRIGHTNESS, 60) == 0 && afe_pic_get(&d, 1, AFE_PIC_BRIGHTNESS) == 60, "kept");
    fake_log_clear();
    afe_fmt_t f[AFE_MAX_INPUTS];
    all(f, AFE_FMT_AHD_720P25);
    CHECK(afe_set_inputs(&d, f) == 0, "720P25");
    /* The vendor's 720P set-up writes BRIGHTNESS 0x08, CONTRAST 0x8D,
     * H/V_SHARPNESS 0x90, SATURATION 0x84, HUE 0x00 (after 0x01), U/V gains
     * 0x20/0x11 (afe_nvp6134_seq.c); input 2 then +10 steps of 2. */
    CHECK(last(0x30, 0, 0x0D) == 0x08 + 20 && last(0x30, 0, 0x0C) == 0x08, "input 2's brightness written after");
    fake_log_clear();
    CHECK(afe_pic_set(&d, 0, AFE_PIC_BRIGHTNESS, 0) == 0 && last(0x30, 0, 0x0C) == 0xA4, "brightness 0: 8-100");
    CHECK(afe_pic_set(&d, 0, AFE_PIC_BRIGHTNESS, 100) == 0 && last(0x30, 0, 0x0C) == 0x6C, "brightness 100: 8+100");
    CHECK(afe_pic_set(&d, 0, AFE_PIC_CONTRAST, 100) == 0 && last(0x30, 0, 0x10) == 0xF1, "contrast 100");
    CHECK(afe_pic_set(&d, 0, AFE_PIC_CONTRAST, 0) == 0 && last(0x30, 0, 0x10) == 0x29, "contrast 0");
    CHECK(afe_pic_set(&d, 0, AFE_PIC_SATURATION, 0) == 0 && last(0x30, 0, 0x3C) == 0x20, "saturation 0");
    CHECK(afe_pic_set(&d, 0, AFE_PIC_SATURATION, 100) == 0 && last(0x30, 0, 0x3C) == 0xE8, "saturation 100");
    CHECK(afe_pic_set(&d, 0, AFE_PIC_HUE, 40) == 0 && last(0x30, 0, 0x40) == 0xF6, "hue wraps: 0-10");
    CHECK(afe_pic_set(&d, 0, AFE_PIC_SHARPNESS, 100) == 0 && last(0x30, 0, 0x14) == 0xF0, "sharpness at 15");
    CHECK(afe_pic_set(&d, 0, AFE_PIC_SHARPNESS, 0) == 0 && last(0x30, 0, 0x14) == 0x10, "sharpness 9-8");
    CHECK(afe_pic_set(&d, 3, AFE_PIC_V_GAIN, 45) == 0 && last(0x30, 0, 0x4B) == 0x07, "input 4's V gain");
    CHECK(afe_pic_set(&d, 0, AFE_PIC_BRIGHTNESS, 50) == 0 && last(0x30, 0, 0x0C) == 0x08, "back to the format's");
    CHECK(afe_pic_set(&d, 0, AFE_PIC_HUE, 101) == AFE_EINVAL && afe_pic_set(&d, 0, AFE_PICS, 50) == AFE_EINVAL,
          "out of range");
    /* A format's set-up rewrites them: written again over its values. */
    fake_log_clear();
    CHECK(afe_set_input(&d, 0, AFE_FMT_AHD_720P30) == 0, "720P30");
    int sat = find_w(0, 0x30, 0, 0x3C, 0xE8), base = find_w(0, 0x30, 0, 0x3C, 0x84);
    CHECK(base >= 0 && sat > base, "re-applied after the set-up (%d %d)", base, sat);
    CHECK(afe_pic_by_name("u_gain") == AFE_PIC_U_GAIN && !strcmp(afe_pic_name(AFE_PIC_HUE), "hue"), "names");

    /* NVP1914: hue and U/V gains in [7:2] (its p40): 4 a step. */
    fake_reset();
    afe_dev_t o = one_chip(0x33, 1, 0x81, 0x00);
    all(f, AFE_FMT_CVBS_PAL_960H);
    CHECK(afe_set_inputs(&o, f) == 0, "1914 PAL");
    uint8_t h0 = reg_now(0x33, 0, 0x41);
    CHECK(afe_pic_set(&o, 1, AFE_PIC_HUE, 52) == 0 && reg_now(0x33, 0, 0x41) == (uint8_t)(h0 + 8), "1914 hue x4");
}

/* ---- NVP6124 / NVP6124B ------------------------------------------------------- */

/* "sdk": the Hi3521A SDK V1.0.5.0's NVP6124 driver (mpp/extdrv/nvp6124,
 * video.c); "rk": Rockchip's NVP6124B one (rk-cif/nvp6124/nvp6124b.c). */
static void test_nvp6124(void)
{
    afe_dev_t devs[AFE_MAX_CHIPS];
    fake_reset();
    fake_chip(0x31, 0, 0x84, 0x00);
    CHECK(afe_probe(&bus, devs, AFE_MAX_CHIPS) == 1 && devs[0].caps->chip == AFE_CHIP_NVP6124 &&
              !strcmp(afe_name(&devs[0]), "NVP6124") && devs[0].caps->ports == 4,
          "0x84 in bank 0: NVP6124 (sdk common.h NVP6124_R0_ID), 4 ports");
    fake_reset();
    fake_chip(0x30, 0, 0x85, 0x00);
    CHECK(afe_probe(&bus, devs, AFE_MAX_CHIPS) == 1 && devs[0].caps->chip == AFE_CHIP_NVP6114A,
          "0x85: the NVP6114A (test_nvp6114a)");

    /* The module's load: the PAL common tables (nvp6124_pal_common_init,
     * its nvp6124_mode default), then nvp6124_system_init's PLL. */
    fake_reset();
    afe_dev_t d;
    memset(&d, 0, sizeof d);
    fake_chip(0x30, 0, 0x84, 0x00);
    CHECK(afe_identify(&bus, 0x30, &d) == 0, "identify");
    CHECK(afe_init(&d) == 0, "init");
    /* NVP6124_B9_25P_Buf 0x50 is 0x46 (the 30P table's 0xEE); B0 0x81 0x66. */
    int t9 = find_w(0, 0x30, 9, 0x50, 0x46), pll = find_w(t9, 0x30, 1, 0x82, 0x14);
    int rst = find_w(pll, 0x30, 1, 0x80, 0x61);
    CHECK(t9 >= 0 && pll > t9 && rst > pll && fb.log[rst + 1].reg == 0xFF && fb.log[rst + 1].val == 100,
          "PAL tables, PLL 148.5 MHz, 100 ms after its reset");
    CHECK(find_w(0, 0x30, 1, 0xCA, 0xFF) < 0, "ports left to set_port (system_init's 0xCA 0xFF not written)");

    /* 720P25 (NVP6124_VI_720P_2530, PAL) on every input. */
    afe_fmt_t f[AFE_MAX_INPUTS];
    all(f, AFE_FMT_AHD_720P25);
    fake_log_clear();
    CHECK(afe_set_inputs(&d, f) == 0, "720P25");
    CHECK(find_w(0, 0x30, 9, 0x50, 0x46) < 0 || find_w(0, 0x30, 0, 0x80, 0x0F) < find_w(0, 0x30, 0, 0x81, 0x07),
          "no common tables again: same family");
    CHECK(last(0x30, 0, 0x80) == 0x0F && last(0x30, 1, 0x93) == 0x80, "each_mode_setting's 0:0x80 0x0F, 1:0x93 0x80");
    for (int ch = 0; ch < 4; ++ch)
        CHECK(last(0x30, 0, (uint8_t)(0x81 + ch)) == 0x07 && last(0x30, 0, (uint8_t)(0x0C + ch)) == 0x08 &&
                  last(0x30, 1, (uint8_t)(0x88 + ch)) == 0x5C && last(0x30, 1, (uint8_t)(0x8C + ch)) == 0x40 &&
                  last(0x30, (uint8_t)(5 + ch), 0x01) == 0x0D && last(0x30, 9, (uint8_t)(0x50 + 4 * ch)) == 0x46 &&
                  last(0x30, 9, (uint8_t)(0x40 + ch)) == 0x00,
              "720P25 ch%d: AHD_MD 7, brightness 0x08, 1:0x88/0x8C 0x5C/0x40, 5+ch 0x01 0x0D, PN 0x46 (sdk)", ch);
    CHECK(reg_now(0x30, 2, 0x16) == 0x55 && reg_now(0x30, 2, 0x17) == 0x55, "bank 2 0x16/0x17 nibbles 5 (HD)");
    CHECK((reg_now(0x30, 1, 0xD7) & 0x0F) == 0x0F && (reg_now(0x30, 9, 0x44) & 0x0F) == 0x0F, "1:0xD7, 9:0x44 bits");
    for (int i = 0; i < fb.nlog; ++i)
        if (fb.log[i].bank == 1 && fb.log[i].reg >= 0xC0 && fb.log[i].reg <= 0xCF) {
            CHECK(0, "a port register written by a format: 1:%02X", fb.log[i].reg);
            break;
        }
    /* 1080P30: the NTSC family, whose common tables are written first. */
    all(f, AFE_FMT_AHD_1080P30);
    fake_log_clear();
    CHECK(afe_set_inputs(&d, f) == 0, "1080P30");
    int nt = find_w(0, 0x30, 9, 0x50, 0xEE), md = find_w(0, 0x30, 0, 0x81, 0x02);
    CHECK(nt >= 0 && md > nt && last(0x30, 1, 0x88) == 0x4C && last(0x30, 9, 0x50) == 0x2C &&
              last(0x30, (uint8_t)5, 0x2A) == 0x72,
          "NTSC tables, then 1080P30: AHD_MD 2, 1:0x88 0x4C, PN 0x2C, 5:0x2A 0x72 (sdk)");
    f[0] = AFE_FMT_AHD_720P25;
    CHECK(afe_set_inputs(&d, f) == AFE_ECOMBO, "PAL and NTSC on one chip: the SDK sets one standard");
    all(f, AFE_FMT_CVBS_PAL_960H);
    fake_log_clear();
    CHECK(afe_set_inputs(&d, f) == 0 && last(0x30, 0, 0x81) == 0x00 && last(0x30, 0, 0x58) == 0x80 &&
              last(0x30, 0, 0x08) == 0xDD && reg_now(0x30, 2, 0x16) == 0x00 && last(0x30, 9, 0x40) == 0x60,
          "960H PAL: SD_MD 0, H_DELAY 0x80, VIDEO_FORMAT 0xDD, nibble 0, 9:0x40 0x60 (sdk NVP6124_VI_SD)");
    all(f, AFE_FMT_CVBS_PAL_D1);
    CHECK(afe_set_inputs(&d, f) == 0 && last(0x30, 0, 0x58) == 0xB0 && last(0x30, 0, 0x89) == 0x11 &&
              last(0x30, 0, 0x8E) == 0x20, "D1 PAL: NVP6124_VI_720H's 0x58 0xB0, 0x89 0x11, 0x8E 0x20");

    /* Ports as SAMPLE_VI_MODE_8_720P sets them: 2MUX_HD on ports 3 and 4
     * (portsel 2, 3; chid 0 and 1). */
    all(f, AFE_FMT_AHD_720P25);
    CHECK(afe_set_inputs(&d, f) == 0, "720P25 again");
    afe_port_cfg_t p2 = { .mux = 2, .in = { 0, 1 }, .delay = -1 }, p3 = { .mux = 2, .in = { 2, 3 }, .delay = -1 };
    CHECK(afe_port_rate_khz(&d, &p2) == 148500, "2x720P: 148.5 MHz");
    fake_log_clear();
    CHECK(afe_set_port(&d, 2, &p2) == 0 && afe_set_port(&d, 3, &p3) == 0, "ports 3 and 4");
    CHECK(last(0x30, 0, 0x56) == 0x10 && reg_now(0x30, 1, 0xC4) == 0x10 && reg_now(0x30, 1, 0xC5) == 0x10 &&
              reg_now(0x30, 1, 0xC6) == 0x32 && reg_now(0x30, 1, 0xC7) == 0x32 && reg_now(0x30, 1, 0xC9) == 0x22 &&
              reg_now(0x30, 1, 0xCE) == 0x66 && reg_now(0x30, 1, 0xCF) == 0x66 && (reg_now(0x30, 1, 0xCA) & 0xCC) == 0xCC,
          "2MUX_HD: 0x56 0x10, VPORT 0x10/0x32, CH_OUT_SEL 2, clocks 0x66, 0xCA bits (sdk nvp6124_set_portmode)");
    /* SAMPLE_VI_MODE_8_1080P: 2MUX_FHD, 297 MHz PLL, VI on both edges. */
    all(f, AFE_FMT_AHD_1080P25);
    afe_set_port(&d, 2, NULL);
    afe_set_port(&d, 3, NULL);
    CHECK(afe_set_inputs(&d, f) == 0, "1080P25");
    CHECK(afe_port_rate_khz(&d, &p2) == 297000 && afe_set_port(&d, 2, &p2) == AFE_EUNSUP, "2x1080P on one edge: no");
    p2.dual_edge = p3.dual_edge = 1;
    fake_log_clear();
    CHECK(afe_set_port(&d, 2, &p2) == 0 && afe_set_port(&d, 3, &p3) == 0, "2MUX_FHD both edges");
    CHECK(find_w(0, 0x30, 1, 0x82, 0x12) >= 0 && reg_now(0x30, 1, 0xCE) == 0x46 && reg_now(0x30, 1, 0x88) == 0x88 &&
              reg_now(0x30, 1, 0x8B) == 0x88 && reg_now(0x30, 1, 0x8C) == 0x42,
          "PLL 297 (0x82 0x12), clock 0x46, 1:0x88+ch 0x88, 0x8C+ch 0x42 (sdk 2MUX_FHD)");
    /* 4MUX_SD and back to the 148.5 MHz PLL; X-format codes. */
    all(f, AFE_FMT_CVBS_PAL_960H);
    afe_set_port(&d, 2, NULL);
    afe_set_port(&d, 3, NULL);
    CHECK(afe_set_inputs(&d, f) == 0, "960H");
    afe_port_cfg_t q4 = { .mux = 4, .in = { 0, 1, 2, 3 }, .delay = -1 };
    fake_log_clear();
    CHECK(afe_set_port(&d, 2, &q4) == 0 && find_w(0, 0x30, 1, 0x82, 0x14) >= 0 && last(0x30, 0, 0x56) == 0x32 &&
              reg_now(0x30, 1, 0xC4) == 0x10 && reg_now(0x30, 1, 0xC5) == 0x32 && (reg_now(0x30, 1, 0xC9) & 0x0F) == 8 &&
              reg_now(0x30, 1, 0xCE) == 0x66,
          "4MUX_SD: PLL back, 0x56 0x32, 0x10/0x32, CH_OUT_SEL 8, 0x66");
    afe_set_port(&d, 2, NULL);
    all(f, AFE_FMT_AHD_720P25);
    CHECK(afe_set_inputs(&d, f) == 0, "720P25");
    q4.half = 1;
    CHECK(afe_set_port(&d, 2, &q4) == 0 && (reg_now(0x30, 1, 0xC9) & 0x0F) == 3 && reg_now(0x30, 1, 0xCE) == 0x66,
          "4MUX_HD_X: CH_OUT_SEL 3, 0x66");
    afe_port_cfg_t h1 = { .mux = 1, .in = { 0 }, .half = 1, .delay = -1 };
    CHECK(afe_set_port(&d, 0, &h1) == AFE_EUNSUP, "no 1-mux X-format in the driver");

    /* Status: 0:0xB8 loss, 0:0xD0+ch the format code (sdk video_fmt_det). */
    fb.chip[0].regs[0][0xB8] = 0x0D;
    fb.chip[0].regs[0][0xD1] = 0x08;
    fb.chip[0].regs[0][0xD0] = 0x08;
    uint32_t loss;
    afe_status_t st;
    CHECK(afe_video_loss(&d, &loss) == 0 && loss == 0x0D, "loss 0x0D");
    CHECK(afe_detect(&d, 1, &st) == 0 && !st.novideo && st.fmt == AFE_FMT_AHD_720P25 && st.locked, "ch2 720P25");
    CHECK(afe_detect(&d, 0, &st) == 0 && st.novideo && st.fmt == AFE_FMT_NONE, "ch1 no video");
    fb.chip[0].regs[0][0xD1] = 0x40;
    CHECK(afe_detect(&d, 1, &st) == 0 && st.fmt == AFE_FMT_AHD_1080P30, "0x40: 1080P30");
    fb.chip[0].regs[0][0xD1] = 0x02;
    CHECK(afe_detect(&d, 1, &st) == 0 && st.fmt == AFE_FMT_CVBS_PAL_960H, "0x02: PAL SD, 960H");
    /* Picture: the NVP layout (sdk nvp6124_video_set_*: bank 0 0x0C+ch...). */
    CHECK(afe_pic_set(&d, 1, AFE_PIC_BRIGHTNESS, 60) == 0 && reg_now(0x30, 0, 0x0D) == 0x08 + 20,
          "brightness: the format's 0x08 + 10 steps");
    CHECK(afe_pic_caps(&d) == (1u << AFE_PICS) - 1 && !afe_coax_has(&d), "picture yes, coax no");
}

/* The NVP6114A: the NVP6124's tables, two ports as the stock firmware of
 * Xiongmai's AHB7004T-MH-V2 sets them ("xm": Sofia nvp6114a_set_portmode,
 * 0x324774) and the SDK's video.c nvp6114a_set_portmode. */
static void test_nvp6114a(void)
{
    fake_reset();
    afe_dev_t d;
    memset(&d, 0, sizeof d);
    fake_chip(0x30, 0, 0x85, 0x00);
    CHECK(afe_identify(&bus, 0x30, &d) == 0 && d.caps->chip == AFE_CHIP_NVP6114A && d.caps->ports == 2 &&
              !strcmp(afe_name(&d), "NVP6114A"), "0x85 in bank 0: NVP6114A (xm 0x32ab54), 2 ports");
    CHECK(afe_init(&d) == 0, "init");
    CHECK(find_w(0, 0x30, 9, 0x50, 0x46) >= 0 && find_w(0, 0x30, 1, 0x82, 0x14) >= 0,
          "the NVP6124's PAL tables and PLL (xm: the NVP6124's driver table)");
    afe_fmt_t f[AFE_MAX_INPUTS];
    all(f, AFE_FMT_AHD_720P25);
    CHECK(afe_set_inputs(&d, f) == 0, "720P25");
    for (int ch = 0; ch < 4; ++ch)
        CHECK(last(0x30, 0, (uint8_t)(0x81 + ch)) == 0x07 && last(0x30, 9, (uint8_t)(0x50 + 4 * ch)) == 0x46,
              "720P25 ch%d as on the NVP6124", ch);

    /* xm's 720P mode: 2MUX_HD on both ports, two inputs each. */
    afe_port_cfg_t p0 = { .mux = 2, .in = { 0, 1 }, .delay = -1 }, p1 = { .mux = 2, .in = { 2, 3 }, .delay = -1 };
    CHECK(afe_port_rate_khz(&d, &p0) == 148500, "2x720P: 148.5 MHz");
    fake_log_clear();
    CHECK(afe_set_port(&d, 0, &p0) == 0 && afe_set_port(&d, 1, &p1) == 0, "ports 1 and 2");
    CHECK(last(0x30, 0, 0x56) == 0x10 && reg_now(0x30, 1, 0xC2) == 0x10 && reg_now(0x30, 1, 0xC3) == 0x10 &&
              reg_now(0x30, 1, 0xC4) == 0x32 && reg_now(0x30, 1, 0xC5) == 0x32 && reg_now(0x30, 1, 0xC6) == 0x32 &&
              reg_now(0x30, 1, 0xC7) == 0x32 && reg_now(0x30, 1, 0xC8) == 0x22 && reg_now(0x30, 1, 0xC9) == 0x22 &&
              reg_now(0x30, 1, 0xCD) == 0x66 && reg_now(0x30, 1, 0xCF) == 0x66 && reg_now(0x30, 1, 0xCA) == 0xFF,
          "2MUX_HD: 0x56 0x10, 0xC2+2p pairs, 0xC6/7 = 0xC4/5, 0xC8+p 0x22, 0xCD+2p 0x66, 0xCA 0xFF (xm case 6)");
    for (int i = 0; i < fb.nlog; ++i)
        if (fb.log[i].bank == 1 && (fb.log[i].reg == 0xC0 || fb.log[i].reg == 0xC1 || fb.log[i].reg == 0xCC ||
                                    fb.log[i].reg == 0xCE)) {
            CHECK(0, "an NVP6124-only port register written: 1:%02X", fb.log[i].reg);
            break;
        }

    /* SD: 2MUX_SD, 74.25 MHz (xm case 4). */
    all(f, AFE_FMT_CVBS_PAL_960H);
    CHECK(afe_set_inputs(&d, f) == 0, "960H PAL");
    CHECK(afe_set_port(&d, 0, &p0) == 0 && reg_now(0x30, 1, 0xC8) == 0x22 && reg_now(0x30, 1, 0xCD) == 0x46,
          "2MUX_SD: 0xC8 0x22, clock 0x46");
    /* 720P halves: 2MUX_HD_X at 74.25 MHz, 0x46 as xm (case 5; the SDK's 0x66). */
    all(f, AFE_FMT_AHD_720P25);
    CHECK(afe_set_inputs(&d, f) == 0, "720P25");
    p0.half = 1;
    CHECK(afe_port_rate_khz(&d, &p0) == 74250 && afe_set_port(&d, 0, &p0) == 0 && reg_now(0x30, 1, 0xC8) == 0x11 &&
              reg_now(0x30, 1, 0xCD) == 0x46, "2MUX_HD_X: 0xC8 0x11, clock 0x46 (xm)");
    /* 1080N: 2MUX_FHD_X (xm case 7). */
    afe_set_port(&d, 0, NULL);
    afe_set_port(&d, 1, NULL);
    all(f, AFE_FMT_AHD_1080P25);
    CHECK(afe_set_inputs(&d, f) == 0, "1080P25");
    p1.half = 1;
    CHECK(afe_port_rate_khz(&d, &p1) == 148500 && afe_set_port(&d, 1, &p1) == 0 && reg_now(0x30, 1, 0xC9) == 0x11 &&
              reg_now(0x30, 1, 0xCF) == 0x66, "2MUX_FHD_X: 0xC9 0x11, clock 0x66");
    /* One input: 1MUX_FHD (xm case 3), the channel in both slots. */
    afe_port_cfg_t one = { .mux = 1, .in = { 2 }, .delay = -1 };
    CHECK(afe_set_port(&d, 0, &one) == 0 && reg_now(0x30, 1, 0xC2) == 0x22 && reg_now(0x30, 1, 0xC3) == 0x22 &&
              reg_now(0x30, 1, 0xC8) == 0x00 && reg_now(0x30, 1, 0xCD) == 0x66, "1MUX_FHD: 0x22 0x22, 0x00, 0x66");
    /* Not offered: two full 1080P (297 MHz), four on a port. */
    p1.half = 0;
    CHECK(afe_set_port(&d, 1, &p1) == AFE_EUNSUP, "2MUX_FHD (297 MHz): no");
    afe_port_cfg_t four = { .mux = 4, .in = { 0, 1, 2, 3 }, .delay = -1 };
    CHECK(afe_set_port(&d, 0, &four) != 0, "4-mux: no");
}

static void test_nvp6124b(void)
{
    fake_reset();
    afe_dev_t d;
    memset(&d, 0, sizeof d);
    fake_chip(0x30, 0, 0x86, 0x00);
    CHECK(afe_identify(&bus, 0x30, &d) == 0 && d.caps->chip == AFE_CHIP_NVP6124B && d.caps->ports == 2 &&
              !strcmp(afe_name(&d), "NVP6124B"), "0x86: NVP6124B (rk video.h NVP6124B_R0_ID), 2 ports");
    CHECK(afe_init(&d) == 0, "init");
    /* rk nvp6124b_common_init: PLL 0x82 0x12, then 1 s after its reset. */
    int pll = find_w(0, 0x30, 1, 0x82, 0x12), rst = find_w(pll, 0x30, 1, 0x80, 0x61), ms = 0;
    for (int i = rst + 1; i > 0 && i < fb.nlog && fb.log[i].addr == 0 && fb.log[i].reg == 0xFF; ++i) ms += fb.log[i].val;
    CHECK(pll >= 0 && rst > pll && ms == 1000, "B: PLL 0x12, 1000 ms (%d)", ms);
    afe_fmt_t f[AFE_MAX_INPUTS];
    all(f, AFE_FMT_AHD_720P25);
    fake_log_clear();
    CHECK(afe_set_inputs(&d, f) == 0, "720P25");
    CHECK(last(0x30, 0, 0x30) == 0x15 && last(0x30, 0, 0xA0) == 0x15 && last(0x30, 1, 0x88) == 0x0A &&
              last(0x30, 9, 0x44) == 0x00 && last(0x30, 9, 0x64) == 0x18 && (reg_now(0x30, 0, 0x54) & 0xF0) == 0 &&
              find_w(0, 0x30, 1, 0x93, 0x80) < 0,
          "B's own: 0x30 0x15, 0xA0 0x15, 1:0x88 0x0A, 9:0x44 0, 9:0x64 0x18, FLD (0x54) PAL (rk)");
    f[0] = AFE_FMT_AHD_720P30;
    CHECK(afe_set_inputs(&d, f) == 0 && (reg_now(0x30, 0, 0x54) & 0xF0) == 0x10,
          "B mixes standards: rk sets FLD per channel (set_fpc)");
    all(f, AFE_FMT_AHD_720P25);
    CHECK(afe_set_inputs(&d, f) == 0, "720P25");
    afe_port_cfg_t p0 = { .mux = 2, .in = { 0, 1 }, .delay = -1 }, p1 = { .mux = 2, .in = { 2, 3 }, .delay = -1 };
    fake_log_clear();
    CHECK(afe_set_port(&d, 0, &p0) == 0 && afe_set_port(&d, 1, &p1) == 0, "2MUX_HD on both");
    CHECK(reg_now(0x30, 1, 0x90) == 3 && reg_now(0x30, 1, 0x93) == 3 && reg_now(0x30, 1, 0xA0) == 3 &&
              reg_now(0x30, 1, 0xA3) == 3 && reg_now(0x30, 1, 0xC0) == 0x10 && reg_now(0x30, 1, 0xC2) == 0x32 &&
              reg_now(0x30, 1, 0xC8) == 0x22 && reg_now(0x30, 1, 0xCF) == 0x43 && reg_now(0x30, 1, 0xCD) == 0x43 &&
              reg_now(0x30, 1, 0xCA) == 0xAE,
          "rk 2MUX_HD: 0x90/0x92 3, 0xA0+ch 3, VPORT 0x10/0x32, 0xC8 2/2, clocks 0xCF/0xCD 0x43, 0xCA 0xAE");
    afe_port_cfg_t x = { .mux = 2, .in = { 0, 1 }, .half = 1, .delay = -1 };
    CHECK(afe_set_port(&d, 0, &x) == 0 && reg_now(0x30, 1, 0xC0) == 0x98 && reg_now(0x30, 1, 0xCF) == 0x16 &&
              reg_now(0x30, 1, 0x90) == 0,
          "rk 2MUX_HD_X: 0x98, 74.25 MHz 0x16, mode 0");
    all(f, AFE_FMT_AHD_1080P25);
    afe_set_port(&d, 0, NULL);
    afe_set_port(&d, 1, NULL);
    CHECK(afe_set_inputs(&d, f) == 0, "1080P25");
    p0.dual_edge = 1;
    CHECK(afe_set_port(&d, 0, &p0) == 0 && reg_now(0x30, 1, 0x90) == 1 && reg_now(0x30, 1, 0xA0) == 1 &&
              reg_now(0x30, 1, 0xCF) == 0x43, "rk 2MUX_FHD (297, both edges): mode 1, 0x43");
}

/* ---- TP2823 ------------------------------------------------------------------ */

/* "tp": the Hi3521A SDK V1.0.5.0's TP2823 driver (mpp/extdrv/tp2823,
 * tp2823.c, Techpoint's 0.3.4). */
static void test_tp2823(void)
{
    afe_dev_t devs[AFE_MAX_CHIPS];
    /* Its own addresses (8-bit 0x88-0x8E), only read; an NVP beside it. */
    fake_reset();
    fake_tp(0x45, 0x23, 0x00);
    fake_chip(0x30, 0, 0x84, 0x00);
    int n = afe_probe(&bus, devs, AFE_MAX_CHIPS);
    CHECK(n == 2 && devs[0].addr == 0x30 && devs[1].addr == 0x45 && devs[1].caps->chip == AFE_CHIP_TP2823 &&
              !strcmp(afe_name(&devs[1]), "TP2823") && devs[1].caps->ports == 2,
          "NVP6124 at 0x30 and TP2823 at 0x45: %d", n);
    for (int i = 0; i < fb.nlog; ++i)
        if (fb.log[i].addr >= 0x44) {
            CHECK(0, "a write to a Techpoint address in the probe");
            break;
        }
    fake_reset();
    fake_tp(0x44, 0x24, 0x00);
    CHECK(afe_probe(&bus, devs, AFE_MAX_CHIPS) == 0, "TP2824: not driven");
    fake_reset();
    fake_chip(0x30, 0, 0x90, 0x01);
    fb.chip[0].regs[0][0xFE] = 0x28;
    fb.chip[0].regs[0][0xF4] = 0x00;
    CHECK(afe_probe(&bus, devs, AFE_MAX_CHIPS) == 0, "no Techpoint read at a Nextchip address");

    fake_reset();
    afe_dev_t d;
    memset(&d, 0, sizeof d);
    fake_tp(0x44, 0x23, 0x01);
    CHECK(afe_identify(&bus, 0x44, &d) == 0 && d.rev_id == 1, "identify, rev 0xFD");
    CHECK(afe_init(&d) == 0, "init");
    /* tp2802_comm_init(), MUX_1CH: 0x02 0xC2, TP282x_output 0xF6 0x00,
     * 0xF7 0x11, 0x35 0x05; channel IDs; module init's PLL reset with
     * 10 ms and soft reset. */
    CHECK(find_w(0, 0x44, 4, 0x02, 0xC2) >= 0 && find_w(0, 0x44, 4, 0xF6, 0x00) >= 0 &&
              find_w(0, 0x44, 4, 0xF7, 0x11) >= 0 && find_w(0, 0x44, 4, 0x35, 0x05) >= 0 &&
              find_w(0, 0x44, 1, 0x34, 0x11) >= 0 && find_w(0, 0x44, 4, 0x3B, 0x33) >= 0,
          "comm_init for MUX_1CH");
    int p44 = find_w(0, 0x44, 4, 0x44, 0x40);
    CHECK(p44 >= 0 && fb.log[p44 + 1].reg == 0xFF && fb.log[p44 + 1].val == 10 && reg_now(0x44, 4, 0x44) == 0 &&
              (reg_now(0x44, 4, 0x06) & 0x80), "PLL reset 10 ms, soft reset");
    afe_fmt_t f[AFE_MAX_INPUTS];
    all(f, AFE_FMT_TVI_1080P25);
    fake_log_clear();
    CHECK(afe_set_inputs(&d, f) == 0, "TVI 1080P25");
    /* tbl_tp2802_1080p25_raster at 0x15, 0x02 [2:0] 0, V1 data set, SYSCLK_V1. */
    for (int ch = 0; ch < 4; ++ch)
        CHECK(reg_now(0x44, (uint8_t)ch, 0x15) == 0x03 && reg_now(0x44, (uint8_t)ch, 0x16) == 0xD3 &&
                  reg_now(0x44, (uint8_t)ch, 0x1C) == 0x0A && reg_now(0x44, (uint8_t)ch, 0x1D) == 0x50 &&
                  (reg_now(0x44, (uint8_t)ch, 0x02) & 7) == 0 && reg_now(0x44, (uint8_t)ch, 0x0C) == 0x43 &&
                  reg_now(0x44, (uint8_t)ch, 0x39) == 0x30 && reg_now(0x44, (uint8_t)ch, 0x35) == 0x05,
              "1080P25 ch%d: raster, mode bits, V1 set, 0x35 0x05", ch);
    CHECK((reg_now(0x44, 4, 0xF5) & 0x0F) == 0, "SYSCLK_V1: 0xF5 bits clear");
    all(f, AFE_FMT_CVBS_PAL_960H);
    CHECK(afe_set_inputs(&d, f) == 0 && reg_now(0x44, 0, 0x02) == 0xC6 && reg_now(0x44, 1, 0x0D) == 0x11 &&
              reg_now(0x44, 2, 0x0D) == 0x01 && reg_now(0x44, 0, 0x35) == 0x25 &&
              (reg_now(0x44, 4, 0xF5) & 0x0F) == 0x0F && reg_now(0x44, 4, 0xFA) == 0x11,
          "PAL: TP2823_PAL_DataSet (0x02 0xC6, 0x0D 0x11; channel 3 0x01), SYSCLK_V2 (0xF5, 0xFA)");
    all(f, AFE_FMT_AHD_720P25);
    CHECK(afe_set_inputs(&d, f) == AFE_EUNSUP, "no AHD on the TP2823's driver");

    /* Ports: MUX_2CH for two 720P, DDR_2CH for two 1080P on both edges. */
    all(f, AFE_FMT_TVI_720P25);
    CHECK(afe_set_inputs(&d, f) == 0, "TVI 720P25");
    afe_port_cfg_t p0 = { .mux = 2, .in = { 0, 1 }, .delay = -1 }, p1 = { .mux = 2, .in = { 2, 3 }, .delay = -1 };
    fake_log_clear();
    CHECK(afe_set_port(&d, 0, &p0) == 0 && afe_set_port(&d, 1, &p1) == 0, "2-mux");
    CHECK(reg_now(0x44, 4, 0xF6) == 0x10 && reg_now(0x44, 4, 0xF7) == 0x32 && reg_now(0x44, 0, 0x35) == 0x45 &&
              reg_now(0x44, 3, 0x02) == 0xCA && reg_now(0x44, 3, 0x17) == 0x00 && reg_now(0x44, 3, 0x1C) == 0x0F,
          " 0x10/0x32, 0x35 0x45 (SYSCLK_V1), header 0xCA, 720P25 again");
    afe_port_cfg_t one = { .mux = 1, .in = { 0 }, .delay = -1 };
    CHECK(afe_set_port(&d, 0, &one) == AFE_ECOMBO, "one port MUX_1CH, the other MUX_2CH: no");
    afe_set_port(&d, 0, NULL);
    afe_set_port(&d, 1, NULL);
    all(f, AFE_FMT_TVI_1080P30);
    CHECK(afe_set_inputs(&d, f) == 0, "TVI 1080P30");
    CHECK(afe_set_port(&d, 0, &p0) == AFE_EUNSUP, "2x1080P on one edge: no");
    p0.dual_edge = 1;
    CHECK(afe_set_port(&d, 0, &p0) == 0 && reg_now(0x44, 4, 0x45) == 0x54 && reg_now(0x44, 4, 0xF4) == 0x60 &&
              reg_now(0x44, 4, 0xF6) == 0x18 && reg_now(0x44, 1, 0x1D) == 0x98,
          "DDR_2CH: PLL 0x45 0x54, 0xF4 0x60, 0xF6 0x18, 1080P30 again");
    afe_port_cfg_t q4 = { .mux = 4, .in = { 0, 1, 2, 3 }, .delay = -1 };
    CHECK(afe_set_port(&d, 0, &q4) == AFE_EUNSUP, "no 4-mux in the driver");

    /* Status: page ch, 0x01 (bit 7 loss, 0x68 locked), 0x03 the format. */
    fb.chip[4].regs[0][0x01] = 0x80;
    fb.chip[4].regs[1][0x01] = 0x68;
    fb.chip[4].regs[1][0x03] = 0x03;
    fb.chip[4].regs[2][0x01] = 0x68;
    fb.chip[4].regs[2][0x03] = 0x06;
    fb.chip[4].regs[3][0x01] = 0x08;
    fb.chip[4].regs[3][0x2F] = 0x08;
    fb.chip[4].regs[3][0x04] = 0x30;
    uint32_t loss;
    afe_status_t st;
    CHECK(afe_video_loss(&d, &loss) == 0 && loss == 0x09, "loss: ch1 VDLOSS, ch4 by its AGC (%#x)", loss);
    CHECK(afe_detect(&d, 1, &st) == 0 && st.locked && st.fmt == AFE_FMT_TVI_1080P25, "ch2: TVI 1080P25");
    CHECK(afe_detect(&d, 2, &st) == 0 && st.fmt == AFE_FMT_CVBS_PAL_960H && st.guessed, "ch3 SD, not set: PAL?");
    CHECK(afe_detect(&d, 0, &st) == 0 && st.novideo, "ch1: no video");
    /* Picture: 0x10-0x14 in the channel's page (TP2802_SET_IMAGE_ADJUST). */
    CHECK(afe_pic_caps(&d) == 0x1F && afe_pic_set(&d, 1, AFE_PIC_U_GAIN, 60) == AFE_EUNSUP, "five, no U/V gain");
    fb.chip[4].regs[1][0x10] = 0x00;
    fb.chip[4].regs[1][0x14] = 0xE2;
    CHECK(afe_pic_set(&d, 1, AFE_PIC_BRIGHTNESS, 40) == 0 && reg_now(0x44, 1, 0x10) == 0xEC, "brightness -20");
    CHECK(afe_pic_set(&d, 1, AFE_PIC_SHARPNESS, 100) == 0 && reg_now(0x44, 1, 0x14) == 0xF3, "sharpness [4:0]: 2 + 17");
    CHECK(!afe_coax_has(&d), "no coax");
}

/* An NVP6124 on the Hi3521A reference board: ports 3 and 4 wired; two
 * chips, eight inputs, VI's 148.5 MHz a port, both edges up to 297. */
static void test_plan_wired(void)
{
    fake_reset();
    afe_dev_t d[2];
    memset(d, 0, sizeof d);
    fake_chip(0x30, 0, 0x84, 0);
    fake_chip(0x31, 0, 0x84, 0);
    CHECK(afe_identify(&bus, 0x30, &d[0]) == 0 && afe_identify(&bus, 0x31, &d[1]) == 0, "two NVP6124");
    for (int c = 0; c < 2; ++c) {
        d[c].wired[0] = 2;
        d[c].wired[1] = 3;
        d[c].nwired = 2;
        CHECK(afe_init(&d[c]) == 0, "init");
    }
    afe_plan_t p;
    CHECK(afe_plan_ex(d, 2, "720P", 8, 0, AFE_SIG_NONE, 148500, 297000, 4, &p) == 0 && p.mux == 2 && p.nport == 4 &&
              !p.dual_edge && p.port[0].port == 2 && p.port[1].port == 3 && p.port[2].chip == 1 &&
              p.port[3].in[1] == 7, "8x720P: 2-mux on ports 3, 4 of each (SAMPLE_VI_MODE_8_720P)");
    CHECK(afe_plan_ex(d, 2, "1080P", 8, 0, AFE_SIG_NONE, 148500, 297000, 4, &p) == 0 && p.mux == 2 && p.dual_edge &&
              p.rate_khz == 297000, "8x1080P: 2MUX_FHD on both edges (SAMPLE_VI_MODE_8_1080P)");
    afe_plan_t no;
    CHECK(afe_plan_ex(d, 2, "1080P", 8, 0, AFE_SIG_NONE, 148500, 0, 4, &no) == AFE_ECOMBO, "... not without");
    fake_log_clear();
    CHECK(afe_plan_apply(d, 2, &p, NULL) == 0 && reg_now(0x30, 1, 0xCE) == 0x46 && reg_now(0x31, 1, 0xCF) == 0x46 &&
              reg_now(0x31, 1, 0xC6) == 0x32 && reg_now(0x30, 1, 0x82) == 0x12, "applied on ports 3, 4");
    CHECK(afe_plan_ex(d, 2, "960H", 8, 0, AFE_SIG_NONE, 148500, 297000, 2, &p) == 0 && p.mux == 4 && p.nport == 2 &&
              p.port[1].chip == 1 && p.port[1].port == 2, "8x960H on two VI ports: 4-mux, a port of each");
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
    test_plan_seen();
    test_transport();
    test_coax();
    test_picture();
    test_nvp6124();
    test_nvp6124b();
    test_nvp6114a();
    test_tp2823();
    test_plan_wired();
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
