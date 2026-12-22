/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_afe_nextchip2.c — Nextchip's newer decoders in the AFE layer
 * (NVP6168C/NVP6168, NVP6158 4-port, NVP6188, Jaguar1/NVP6324) on a fake
 * I2C bus: chips at 0x30-0x33 with 256 banks each behind 0xFF (the MIPI
 * parts use banks 0x20-0x23), every write and pause logged.
 *
 * Each expected value cites where it comes from: "6158drv" is Rockchip's
 * NVP6158 driver with its NVP6168 paths (rockchip-linux/kernel
 * develop-5.10 95a3ad8, drivers/media/i2c/nvp6158_drv), "6188drv" its
 * nvp6188.c, "j1drv" its jaguar1_drv; file:line in those trees. */
#include <stdio.h>
#include <string.h>

#include "afe.h"
#include "afe_plan.h"

static int g_fail, g_checks;
#define CHECK(cond, ...) do { ++g_checks; if (!(cond)) { ++g_fail; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

/* ---- the fake bus ------------------------------------------------------------ */

typedef struct {
    int present;
    uint8_t bank;
    uint8_t regs[256][256];
} fake_chip_t;

typedef struct {
    uint8_t addr, bank, reg, val;   /* a pause: addr 0, reg 0xFF, val its ms */
} wlog_t;

static struct {
    fake_chip_t chip[4];
    wlog_t log[65536];
    int nlog;
} fb;

static fake_chip_t *chip_at(uint8_t addr)
{
    return addr >= 0x30 && addr <= 0x33 && fb.chip[addr - 0x30].present ? &fb.chip[addr - 0x30] : NULL;
}

static int f_read(void *ctx, uint8_t addr, uint8_t reg, uint8_t *val)
{
    (void)ctx;
    fake_chip_t *c = chip_at(addr);
    if (!c) return -1;
    *val = reg == 0xFF ? c->bank : c->regs[c->bank][reg];
    return 0;
}

static int f_write(void *ctx, uint8_t addr, uint8_t reg, uint8_t val)
{
    (void)ctx;
    fake_chip_t *c = chip_at(addr);
    if (!c) return -1;
    if (fb.nlog < (int)(sizeof fb.log / sizeof fb.log[0])) fb.log[fb.nlog++] = (wlog_t){ addr, c->bank, reg, val };
    if (reg == 0xFF) c->bank = val;
    else c->regs[c->bank][reg] = val;
    return 0;
}

static void f_sleep(void *ctx, unsigned ms)
{
    (void)ctx;
    if (fb.nlog < (int)(sizeof fb.log / sizeof fb.log[0])) fb.log[fb.nlog++] = (wlog_t){ 0, 0, 0xFF, (uint8_t)ms };
}

static const afe_i2c_ops_t fake_ops = { f_read, f_write, NULL, f_sleep };
static afe_bus_t bus = { &fake_ops, NULL };

static void fake_reset(void) { memset(&fb, 0, sizeof fb); }

static void fake_chip(uint8_t addr, uint8_t id, uint8_t rev)
{
    fake_chip_t *c = &fb.chip[addr - 0x30];
    c->present = 1;
    c->regs[0][0xF4] = id;
    c->regs[0][0xF5] = rev;
}

static uint8_t now(uint8_t addr, uint8_t bank, uint8_t reg) { return fb.chip[addr - 0x30].regs[bank][reg]; }

static int find_w(int from, uint8_t bank, uint8_t reg, uint8_t val)
{
    for (int i = from < 0 ? 0 : from; i < fb.nlog; ++i)
        if (fb.log[i].addr && fb.log[i].bank == bank && fb.log[i].reg == reg && fb.log[i].val == val) return i;
    return -1;
}

static int writes_to(uint8_t bank, uint8_t reg)
{
    int n = 0;
    for (int i = 0; i < fb.nlog; ++i) n += fb.log[i].addr && fb.log[i].bank == bank && fb.log[i].reg == reg;
    return n;
}

static afe_dev_t one(uint8_t id, uint8_t rev)
{
    afe_dev_t d;
    memset(&d, 0, sizeof d);
    fake_reset();
    fake_chip(0x30, id, rev);
    int rc = afe_identify(&bus, 0x30, &d);
    CHECK(rc == 0, "identify 0x%02X: %s", id, afe_strerror(rc));
    return d;
}

static void all(afe_fmt_t *f, afe_fmt_t v)
{
    for (int i = 0; i < AFE_MAX_INPUTS; ++i) f[i] = v;
}

/* ---- formats -------------------------------------------------------------------- */

static void test_formats(void)
{
    static const struct { const char *id; unsigned w, h, num, den; } k[] = {
        { "ahd_1080p50", 1920, 1080, 50, 1 }, { "ahd_1080p60", 1920, 1080, 60, 1 },
        { "ahd_960p25", 1280, 960, 25, 1 }, { "ahd_960p30", 1280, 960, 30, 1 },
        { "ahd_3m25", 2048, 1536, 25, 1 }, { "ahd_3m30", 2048, 1536, 30, 1 },
        { "ahd_4m25", 2560, 1440, 25, 1 }, { "ahd_4m30", 2560, 1440, 30, 1 },
        { "ahd_5m20", 2592, 1944, 20, 1 }, { "ahd_8m12", 3840, 2160, 25, 2 }, { "ahd_8m15", 3840, 2160, 15, 1 },
    };
    for (unsigned i = 0; i < sizeof k / sizeof k[0]; ++i) {
        afe_fmt_t f = afe_fmt_by_id(k[i].id);
        const afe_fmt_info_t *n = afe_fmt_info(f);
        CHECK(f != AFE_FMT_NONE && n->w == k[i].w && n->h == k[i].h && n->fps_num == k[i].num &&
              n->fps_den == k[i].den && n->signal == AFE_SIG_AHD && n->full == f, "format %s", k[i].id);
    }
    CHECK(AFE_FMT_COUNT <= 64 && AFE_FMT_BIT(AFE_FMT_AHD_8M15) == (1ull << AFE_FMT_AHD_8M15), "64-bit masks");
}

/* ---- identification -------------------------------------------------------------- */

static void test_ids(void)
{
    /* 6158drv nvp6158_common.h:33-37: 0xA1 NVP6158, 0xA0 NVP6158C, 0xC1
     * NVP6168, 0xC0 NVP6168C; 6188drv check_chip_id :2855: 0xD0, 0xD3;
     * j1drv jaguar1_drv.c:71: 0xB0. */
    static const struct { uint8_t id; const char *name; int ports, lanes; } k[] = {
        { 0xA0, "NVP6158C", 2, 0 }, { 0xA1, "NVP6158", 4, 0 }, { 0xC0, "NVP6168C", 2, 0 },
        { 0xC1, "NVP6168", 4, 0 }, { 0xD0, "NVP6188", 1, 4 }, { 0xD3, "NVP6188", 1, 4 }, { 0xB0, "NVP6324", 1, 4 },
    };
    for (unsigned i = 0; i < sizeof k / sizeof k[0]; ++i) {
        afe_dev_t d = one(k[i].id, 0);
        CHECK(d.caps && !strcmp(afe_name(&d), k[i].name) && d.caps->ports == k[i].ports &&
              d.caps->mipi_lanes == k[i].lanes && d.caps->inputs == 4,
              "0x%02X: %s %d ports", k[i].id, d.caps ? afe_name(&d) : "-", d.caps ? d.caps->ports : -1);
    }
    /* 0xA2 is the raptor3 SDK's 1-port part (LanceJch/nvp6158 common.h:50),
     * which the Jaguar1 driver's list inherits: no source sets it up. */
    afe_dev_t d;
    fake_reset();
    fake_chip(0x31, 0xA2, 0);
    CHECK(afe_identify(&bus, 0x31, &d) == AFE_EUNSUP, "0xA2 not driven");
    /* Mixed on one bus, in address order. */
    fake_reset();
    fake_chip(0x30, 0xC0, 0);
    fake_chip(0x32, 0xB0, 0);
    afe_dev_t devs[4];
    int n = afe_probe(&bus, devs, 4);
    CHECK(n == 2 && devs[0].addr == 0x30 && devs[1].addr == 0x32 && !strcmp(afe_name(&devs[1]), "NVP6324"),
          "probe: %d", n);
}

/* ---- NVP6168 ----------------------------------------------------------------------- */

static void test_6168_init(void)
{
    afe_dev_t d = one(0xC0, 0);
    CHECK(afe_init(&d) == 0, "6168C init");
    /* nvp6158_system_init (6158drv nvp6158_video.c:140-148): the PLL
     * reset 0x40, 30 ms, 0x61, 30 ms, 0x60. */
    int a = find_w(0, 1, 0x80, 0x40), b = find_w(a, 1, 0x80, 0x61), c = find_w(b, 1, 0x80, 0x60);
    CHECK(a >= 0 && b > a && c > b && fb.log[a + 1].reg == 0xFF && fb.log[a + 1].val == 30, "PLL reset");
    /* The NVP6168 block (6158drv nvp6158_drv.c:194-198): channel reset
     * 1:0x97 0x00 then 0x0F, clock auto 1:0x7A 0x0F, VCLK/VDO 1:0xCA 0xFF. */
    a = find_w(0, 1, 0x97, 0x00);
    CHECK(a >= 0 && find_w(a, 1, 0x97, 0x0F) > a && now(0x30, 1, 0x7A) == 0x0F, "channel reset, clock auto");
    /* nvp6168_video_input_auto_detect_set (6158drv auto_detect.c:397-440)
     * leaves 13:0x30 0x7F, 0x70 0xF0, 0x7A 0x10 and 9:0x96+0x20n 0x03. */
    CHECK(now(0x30, 0x13, 0x30) == 0x7F && now(0x30, 0x13, 0x70) == 0xF0 && now(0x30, 0x13, 0x7A) == 0x10 &&
          now(0x30, 9, 0x96) == 0x03 && now(0x30, 9, 0xF6) == 0x03, "auto-detect set-up");
    /* No-video (nvp6168_video_input_no_video_set, :537-566): 5+ch 0x58
     * 0x47, 0xB8 0xB8, 0:0x21+4ch 0x82; hide_ch: 0:0x7A/0x7B 0xFF. */
    for (int ch = 0; ch < 4; ++ch)
        CHECK(now(0x30, (uint8_t)(5 + ch), 0x58) == 0x47 && now(0x30, (uint8_t)(5 + ch), 0xB8) == 0xB8 &&
              now(0x30, 0, (uint8_t)(0x21 + 4 * ch)) == 0x82, "no-video ch%d", ch);
    CHECK(now(0x30, 0, 0x7A) == 0xFF && now(0x30, 0, 0x7B) == 0xFF, "background colour shown");
    CHECK(now(0x30, 0, 0x78) == 0x88 && now(0x30, 0, 0x79) == 0x88, "background black, not the colour bars");
    /* 5+ch 0x6A bit 7 draws a white box moving over the background */
    for (int ch = 0; ch < 4; ++ch)
        CHECK(!(now(0x30, (uint8_t)(5 + ch), 0x6A) & 0x80), "no box on ch%d's background", ch);
}

/* The audio for the line out: 6158drv nvp6168_audio_init(1, 0, 16, 0, 0)
 * and nvp6158_audio_re_initialize (nvp6158_audio.c:109-168, :209-241). */
static void test_6168_audio(void)
{
    afe_dev_t d = one(0xC0, 0);
    CHECK(afe_audio_out(&d, 0, 2) == 0, "6168C audio");
    /* the first stage, then the vendor's 0x1B over it */
    int a = find_w(0, 1, 0x06, 0x1A), b = find_w(a, 1, 0x06, 0x1B);
    CHECK(a >= 0 && b > a && now(0x30, 1, 0x06) == 0x1B, "cascade stage, then one chip's");
    CHECK(now(0x30, 1, 0x07) == 0x80 && now(0x30, 1, 0x13) == 0x00 && now(0x30, 1, 0x08) == 0x03,
          "record master at 8 kHz, playback slave, 16 TDM channels");
    CHECK(now(0x30, 1, 0x23) == 0x10 && now(0x30, 1, 0x22) == 0x08, "the DAC plays the playback input");
    CHECK(now(0x30, 1, 0x94) == 0x40 && now(0x30, 1, 0x58) == 0x02 && now(0x30, 1, 0x62) == 0x00, "clock, input");
    a = find_w(0, 1, 0x38, 0x18);
    CHECK(a >= 0 && fb.log[a + 1].reg == 0xFF && fb.log[a + 1].val == 30 && find_w(a, 1, 0x38, 0x08) > a,
          "audio reset pulsed 30 ms");
    d = one(0xC0, 0);
    CHECK(afe_audio_out(&d, 1, 2) == 0 && find_w(0, 1, 0x06, 0x18) >= 0, "the second chip a middle stage first");
    CHECK(afe_audio_out(&d, 2, 2) == AFE_EINVAL, "idx past n");
}

static void test_6168_fmt(void)
{
    afe_dev_t d = one(0xC0, 0);
    afe_init(&d);
    afe_fmt_t f[AFE_MAX_INPUTS] = { 0 };
    f[1] = AFE_FMT_AHD_1080P25;
    fb.nlog = 0;
    CHECK(afe_set_inputs(&d, f) == 0, "6168C 1080P25 on input 2");
    /* nvp6168_eq_table.h AHD20_1080P_25P at distance 0: format_set1 0x03
     * (0:0x81+ch), format_set2 0x00 (0x85+ch); __nvp6168_set_eq_ext_val
     * (6158drv nvp6158_video_eq.c:1100-1115): 0:0x30+ch 0x17, 0x22+4ch
     * 0x02, 5+ch 0x05 0x24, 0x7B 0x11; the equaliser's end 5+ch 0xB8 0x39. */
    CHECK(now(0x30, 0, 0x82) == 0x03 && now(0x30, 0, 0x86) == 0x00, "1080P25 format codes 0x%02X/0x%02X",
          now(0x30, 0, 0x82), now(0x30, 0, 0x86));
    CHECK(now(0x30, 0, 0x31) == 0x17 && now(0x30, 0, 0x26) == 0x02 && now(0x30, 6, 0x05) == 0x24 &&
          now(0x30, 6, 0x7B) == 0x11 && now(0x30, 6, 0xB8) == 0x39, "ext values");
    /* onvideo_set (auto_detect.c:1107-1140): 13:0x70/0x71 bit ch on. */
    CHECK((now(0x30, 0x13, 0x70) & 0xF2) == 0xF2 && (now(0x30, 0x13, 0x71) & 0x02), "detection done bits");
    /* The restart (nvp6158_video.c:1084-1089): 9:0x41 0x61, 35 ms, 0x00. */
    int a = find_w(0, 9, 0x41, 0x61);
    CHECK(a >= 0 && fb.log[a + 1].val == 35 && find_w(a, 9, 0x41, 0x00) > a, "restart");
    /* show_ch: DATA_OUT nibble of input 2 (0:0x7A [7:4]) 1, input 1 still 0xF. */
    CHECK(now(0x30, 0, 0x7A) == 0x1F, "shown 0x%02X", now(0x30, 0, 0x7A));
    /* Only input 2's registers: input 1's format code untouched. */
    CHECK(writes_to(0, 0x81) == 0 && writes_to(5, 0x58) == 0, "other channels untouched");
    /* the driver's colour pattern 5+ch 0x6A without its box bit (0x90) */
    CHECK(now(0x30, 6, 0x6A) == 0x10, "colour pattern 0x%02X, no box", now(0x30, 6, 0x6A));

    /* 4M30 is "over 3M RT" (auto_detect.c:1041-1068): YC merge on (1:0xED
     * bit ch), which ext_val's 5+ch 0x69 = 0 follows. */
    all(f, AFE_FMT_NONE);
    f[0] = AFE_FMT_AHD_4M30;
    CHECK(afe_set_inputs(&d, f) == 0 && (now(0x30, 1, 0xED) & 1) && now(0x30, 5, 0x69) == 0x00, "4M30 YC merge");
    f[0] = AFE_FMT_AHD_1080P30;
    CHECK(afe_set_inputs(&d, f) == 0 && !(now(0x30, 1, 0xED) & 1), "1080P30 YC merge off");
    f[0] = AFE_FMT_CVBS_PAL_D1;
    CHECK(afe_set_inputs(&d, f) == AFE_EUNSUP, "no 720H entry in the 6168 EQ table");
    CHECK((d.caps->partial_fmts & AFE_FMT_BIT(AFE_FMT_AHD_720P25)) &&
          !(d.caps->partial_fmts & AFE_FMT_BIT(AFE_FMT_AHD_1080P25)), "plain 720P partial, 1080P not");
    /* SD restarts with 0x60 (nvp6158_video.c:1086: <= 2EX_Btype_PAL). */
    f[0] = AFE_FMT_CVBS_PAL_960H;
    fb.nlog = 0;
    CHECK(afe_set_inputs(&d, f) == 0 && find_w(find_w(0, 9, 0x40, 0x61), 9, 0x40, 0x60) > 0, "SD restart");
}

static void test_6168_ports(void)
{
    afe_dev_t d = one(0xC0, 0);
    afe_init(&d);
    afe_fmt_t f[AFE_MAX_INPUTS];
    all(f, AFE_FMT_AHD_720P25);
    afe_set_inputs(&d, f);
    /* 2MUX_HD on the 6168C's port 1 (vigil's 0) (6158drv nvp6158_video.c:
     * 1194-1205): 1:0xC2/0xC3 0x10, 0xC8 [7:4] 2, clock 0xCD 0x58, TM clock
     * 0xA1 0x20 (:1520-1530). */
    afe_port_cfg_t p = { .mux = 2, .in = { 0, 1 }, .delay = -1 };
    CHECK(afe_set_port(&d, 0, &p) == 0, "2-mux 720P");
    CHECK(now(0x30, 1, 0xC2) == 0x10 && now(0x30, 1, 0xC3) == 0x10 && (now(0x30, 1, 0xC8) >> 4) == 2 &&
          now(0x30, 1, 0xCD) == 0x58 && now(0x30, 1, 0xA1) == 0x20, "2MUX_HD registers");
    /* 1080P60: 297 MB/s, 1MUX_FHD with both edges (Rockchip's start code,
     * nvp6158_drv.c:866-873); one edge cannot. */
    all(f, AFE_FMT_AHD_1080P60);
    afe_set_port(&d, 0, NULL);
    CHECK(afe_set_inputs(&d, f) == 0, "1080P60 set");
    afe_port_cfg_t q = { .mux = 1, .in = { 2 }, .delay = -1 };
    CHECK(afe_port_rate_khz(&d, &q) == 297000 && afe_set_port(&d, 1, &q) == AFE_EUNSUP, "1080P60 one edge");
    q.dual_edge = 1;
    CHECK(afe_set_port(&d, 1, &q) == 0 && now(0x30, 1, 0xCE) == 0x56 && now(0x30, 1, 0xC4) == 0x22,
          "1080P60 1MUX_FHD dual edge: 0x%02X", now(0x30, 1, 0xCE));

    /* The 4-port NVP6168 sends on ports 0-3 (nvp6158_drv.c:307-313):
     * vigil's port 0 is the chip's 0: 1:0xC0, 0xC8 [3:0], 0xCC, 0xA0, 0xCA
     * bits 4 and 0. */
    d = one(0xC1, 0);
    afe_init(&d);
    all(f, AFE_FMT_AHD_1080P25);
    afe_set_inputs(&d, f);
    afe_port_cfg_t r = { .mux = 1, .in = { 3 }, .delay = -1 };
    CHECK(afe_set_port(&d, 0, &r) == 0 && now(0x30, 1, 0xC0) == 0x33 && (now(0x30, 1, 0xC8) & 0x0F) == 0 &&
          now(0x30, 1, 0xCC) == 0x56 && now(0x30, 1, 0xA0) == 0x00 && (now(0x30, 1, 0xCA) & 0x11) == 0x11,
          "4-port port 0: C0 0x%02X CC 0x%02X", now(0x30, 1, 0xC0), now(0x30, 1, 0xCC));
    r.in[0] = 1;
    CHECK(afe_set_port(&d, 3, &r) == 0 && now(0x30, 1, 0xC6) == 0x11 && now(0x30, 1, 0xCF) == 0x56, "port 3");
}

static void test_6168_detect(void)
{
    afe_dev_t d = one(0xC0, 0);
    afe_init(&d);
    afe_status_t st;
    fb.chip[0].regs[0][0xA8] = 0x0D;            /* NOVID: input 2 has video */
    fb.chip[0].regs[0][0xE2] = 0x02;
    /* raptor4 VFC (6158drv auto_detect.c:92-131), 5+ch 0xF0 (:442-446) */
    static const struct { uint8_t code; afe_fmt_t f; } k[] = {
        { 0x38, AFE_FMT_AHD_1080P60 }, { 0x39, AFE_FMT_AHD_1080P50 }, { 0x31, AFE_FMT_AHD_1080P25 },
        { 0x36, AFE_FMT_CVI_1080P25 }, { 0x51, AFE_FMT_AHD_4M25 }, { 0x70, AFE_FMT_AHD_5M20 },
        { 0x80, AFE_FMT_AHD_8M15 }, { 0x82, AFE_FMT_AHD_8M12 }, { 0xA1, AFE_FMT_AHD_960P25 },
        { 0x10, AFE_FMT_CVBS_PAL_960H }, { 0x3C, AFE_FMT_AHD_1080P15 }, { 0x3D, AFE_FMT_AHD_1080P12 },
        { 0xFF, AFE_FMT_NONE },
    };
    for (unsigned i = 0; i < sizeof k / sizeof k[0]; ++i) {
        fb.chip[0].regs[6][0xF0] = k[i].code;
        CHECK(afe_detect(&d, 1, &st) == 0 && !st.novideo && st.locked && st.fmt == k[i].f, "VFC 0x%02X -> %s",
              k[i].code, afe_fmt_info(st.fmt)->id);
    }
    CHECK(afe_detect(&d, 0, &st) == 0 && st.novideo && st.fmt == AFE_FMT_NONE, "input 1 no video");
    uint32_t m;
    CHECK(afe_video_loss(&d, &m) == 0 && m == 0x0D, "video loss");
    /* The mode's class: 4MP at 30 on the NVP6168 is AHD 4M30 now. */
    int half;
    CHECK(afe_fmt_for(d.caps, "4MP", 1, AFE_SIG_AHD, &half) == AFE_FMT_AHD_4M30 && !half, "4MP class");
    CHECK(afe_fmt_for(d.caps, "960P", 0, AFE_SIG_AHD, &half) == AFE_FMT_AHD_960P25, "960P class");
}

/* ---- NVP6158 4-port ---------------------------------------------------------------- */

static void test_6158_4p(void)
{
    afe_dev_t d = one(0xA1, 0);
    CHECK(afe_init(&d) == 0 && now(0x30, 1, 0xCA) == 0xFF, "NVP6158 init: 4 ports on (nvp6158_video.c:149-152)");
    afe_fmt_t f[AFE_MAX_INPUTS];
    all(f, AFE_FMT_AHD_720P30);
    afe_set_inputs(&d, f);
    afe_port_cfg_t p = { .mux = 1, .in = { 2 }, .delay = -1 };
    CHECK(afe_set_port(&d, 2, &p) == 0 && now(0x30, 1, 0xC4) == 0x22 && now(0x30, 1, 0xCE) == 0x16 &&
          (now(0x30, 1, 0xC9) & 0x0F) == 0, "port 2: 1MUX_HD");
}

/* ---- NVP6188 ------------------------------------------------------------------------- */

static void test_6188(void)
{
    afe_dev_t d = one(0xD0, 0);
    CHECK(afe_init(&d) == 0, "6188 init");
    /* common_setting_1458M_regs (6188drv :411-700): 1:0x80 0x40, MIPI
     * transmitter 0x23:0x04 0x6C, the link off (0x20:0x00 0x00). */
    CHECK(find_w(0, 1, 0x80, 0x40) >= 0 && now(0x30, 0x23, 0x04) == 0x6C && now(0x30, 0x20, 0x00) == 0x00,
          "common table");
    /* auto_det_set (:2106-2127): 13:0x30 0x7F, 0x70 0xF0, 0:0x00 0x18, 30 ms, 0x10. */
    int a = find_w(0, 0, 0x00, 0x18);
    CHECK(now(0x30, 0x13, 0x30) == 0x7F && a >= 0 && find_w(a, 0, 0x00, 0x10) > a, "auto-detection on");
    afe_fmt_t f[AFE_MAX_INPUTS] = { 0 };
    f[2] = AFE_FMT_AHD_720P25;
    CHECK(afe_set_inputs(&d, f) == 0, "720P25 on input 3");
    /* nv6188_set_chn_720p(ch 2, 25) (:1594-1666): 0:0x81+ch 0x0D, 1:0x8C+ch
     * 0x40, arbiter 0x20:0x01 [5:4] 1, 0x16/0x17 0x80/0x02; manual_mode
     * 13:0x70/0x71 bit 2. */
    CHECK(now(0x30, 0, 0x83) == 0x0D && now(0x30, 1, 0x8E) == 0x40 && ((now(0x30, 0x20, 0x01) >> 4) & 3) == 1 &&
          now(0x30, 0x20, 0x16) == 0x80 && now(0x30, 0x20, 0x17) == 0x02 && (now(0x30, 0x13, 0x71) & 4),
          "720P25 set-up");
    /* The link: port 0 only, VC n input n, enables 0x11 << ch. */
    afe_port_cfg_t p = { .mux = 4, .in = { 0, 1, 2, 3 }, .delay = -1 };
    CHECK(afe_set_port(&d, 0, &p) == 0 && now(0x30, 0x20, 0x00) == 0xFF, "link on, 4 VCs");
    CHECK(afe_port_rate_khz(&d, &p) == 1458000, "1458 Mbit/s a lane");
    afe_port_cfg_t q = { .mux = 1, .in = { 2 }, .delay = -1 };
    CHECK(afe_set_port(&d, 0, &q) == AFE_EUNSUP, "VC 0 carries input 1");
    q.in[0] = 0;
    CHECK(afe_set_port(&d, 0, &q) == 0 && now(0x30, 0x20, 0x00) == 0x11, "one VC");
    q.half = 1;
    CHECK(afe_set_port(&d, 0, &q) == AFE_EUNSUP, "no half width on MIPI");
    afe_status_t st;
    fb.chip[0].regs[0][0xA8] = 0x0B;
    fb.chip[0].regs[7][0xF0] = 0xA1;            /* NVP_RESO_960P_PAL_VALUE (:89) */
    CHECK(afe_detect(&d, 2, &st) == 0 && st.fmt == AFE_FMT_AHD_960P25 && st.locked, "960P25 detected");
    fb.chip[0].regs[7][0xF0] = 0xFF;            /* 1300P or nothing: none here */
    CHECK(afe_detect(&d, 2, &st) == 0 && st.fmt == AFE_FMT_NONE && !st.locked, "no code");
    /* A BT.656 plan cannot drive a MIPI link. */
    afe_plan_t plan;
    CHECK(afe_plan(&d, 1, "720P", 4, 0, AFE_SIG_AHD, 148500, 2, &plan) == AFE_EUNSUP, "no BT.656 plan");
}

/* ---- Jaguar1 --------------------------------------------------------------------------- */

static void test_jaguar1(void)
{
    afe_dev_t d = one(0xB0, 0);
    CHECK(afe_init(&d) == 0, "jaguar1 init");
    /* video_decoder_init (j1drv jaguar1_drv.c:334-375): pads 4:0xA0-0xC3
     * 0x24, clock delays 1:0xCC-0xCF 0x64, AGC off 0x0A:0x77 0x8F. */
    CHECK(now(0x30, 4, 0xA0) == 0x24 && now(0x30, 4, 0xC3) == 0x24 && now(0x30, 0x0A, 0x77) == 0x8F,
          "module load");
    /* mipi_tx_init, mclk 0 (jaguar1_mipi.c:165-300): 0x21:0x40 0xDC, 0x41
     * 0x10, 0x38 0x1E (YUV422), 0x07 0x0F (4 lanes); disable_parallel
     * 1:0xC8-0xCF 0; arb_init leaves 0x20:0x00 0. */
    CHECK(now(0x30, 0x21, 0x40) == 0xDC && now(0x30, 0x21, 0x41) == 0x10 && now(0x30, 0x21, 0x38) == 0x1E &&
          now(0x30, 0x21, 0x07) == 0x0F && now(0x30, 1, 0xCC) == 0x00 && now(0x30, 0x20, 0x00) == 0x00 &&
          now(0x30, 0x20, 0x0D) == 0x01, "MIPI set-up");
    afe_fmt_t f[AFE_MAX_INPUTS];
    all(f, AFE_FMT_AHD_1080P25);
    fb.nlog = 0;
    CHECK(afe_set_inputs(&d, f) == 0, "1080P25 everywhere");
    /* vd_vi_format_set_seq3 with vd_vi_init_list[AHD20_1080P_25P], then
     * EQ stage 0 (jaguar1_cableA_video_eq_table.h): 0:0x08+ch AHD_MD 0x03,
     * 0x10+ch VD_FMT 0x20; EACH_SET 0:0x00+ch 0x10; single-ended 5+ch 0x01
     * 0xA2 then the EQ's afe_ctr_clp. */
    for (int ch = 0; ch < 4; ++ch)
        CHECK(now(0x30, 0, (uint8_t)(0x08 + ch)) == 0x03 && now(0x30, 0, (uint8_t)(0x10 + ch)) == 0x20 &&
              now(0x30, 0, (uint8_t)ch) == 0x10, "ch%d 1080P25 modes 0x%02X/0x%02X", ch,
              now(0x30, 0, (uint8_t)(0x08 + ch)), now(0x30, 0, (uint8_t)(0x10 + ch)));
    /* REG_SET_0x14_0_8_FLD_INV_CHID writes val + ch only for SD; 0x14+ch
     * keeps bit 4 (FLD_INV) from the table, 0 for 1080P. */
    CHECK(now(0x30, 0, 0x16) == 0x00, "1080P 0x16");
    /* vd_register_set's own bank cache: REG_SET_1x7C after the direct
     * bank 0x13 select of vd_vo_manual_mode_set goes to 13:0x7C
     * (jaguar1_video.c:100-104, 646-666, 164-171). */
    CHECK(writes_to(0x13, 0x7C) == 4 && writes_to(1, 0x7C) == 0, "clk_auto write lands in bank 0x13");
    /* mipi_video_format_set: arbiter scale 0 for FHD (jaguar1_mipi_table.h). */
    CHECK(now(0x30, 0x20, 0x01) == 0x00, "scale bypass");
    /* Four 1080P: 4 x 148.5 MHz x 16 bits over 4 lanes > 756: the 1242
     * Mbit/s transmitter ("for FHD*4ch", jaguar1_mipi.c:170-177). */
    afe_port_cfg_t p = { .mux = 4, .in = { 0, 1, 2, 3 }, .delay = -1 };
    CHECK(afe_port_rate_khz(&d, &p) == 1242000, "4x1080P lane rate");
    CHECK(afe_set_port(&d, 0, &p) == 0 && now(0x30, 0x21, 0x40) == 0xB4 && now(0x30, 0x21, 0x42) == 0x03 &&
          now(0x30, 0x20, 0x00) == 0xFF, "1242 and all enabled");
    afe_port_cfg_t q = { .mux = 2, .in = { 0, 1 }, .delay = -1 };
    CHECK(afe_set_port(&d, 0, &q) == 0 && now(0x30, 0x21, 0x40) == 0xDC && now(0x30, 0x20, 0x00) == 0x33,
          "2x1080P at 756");
    all(f, AFE_FMT_AHD_720P25);
    CHECK(afe_set_inputs(&d, f) == 0 && now(0x30, 0x20, 0x01) == 0x55, "720P arbiter scale 1 (HD)");
    all(f, AFE_FMT_CVBS_PAL_D1);
    CHECK(afe_set_inputs(&d, f) == 0 && now(0x30, 0, 0x15) == 0x01 && now(0x30, 1, 0xA1) == 0x10,
          "SD: CHID val + ch, TM clock (jaguar1_video.c:888-902)");
    /* Video loss at 0:0xA0 (jaguar1_video.c:929-933). */
    uint32_t m;
    fb.chip[0].regs[0][0xA0] = 0x0E;
    afe_status_t st;
    CHECK(afe_video_loss(&d, &m) == 0 && m == 0x0E && afe_detect(&d, 0, &st) == 0 && !st.novideo &&
          st.fmt == AFE_FMT_NONE, "loss 0x%x", m);
    /* Picture: bank 0 at reg + input (BRIGHTNESS 0x20, CONTRAST 0x24). */
    fb.chip[0].bank = 0;
    uint8_t base = now(0x30, 0, 0x26);
    CHECK(afe_pic_set(&d, 2, AFE_PIC_CONTRAST, 60) == 0 && now(0x30, 0, 0x26) == (uint8_t)(base + 20),
          "contrast at 0x26: 0x%02X from 0x%02X", now(0x30, 0, 0x26), base);
    CHECK(!(afe_pic_caps(&d) & (1u << AFE_PIC_SHARPNESS)), "no sharpness");
}

/* ---- per-input formats on ports of mixed slots ---------------------------------------- */

/* The AHB8008R-LME-NVT's 8x1080N: two NVP6168C, each one's port 0 4-mux
 * on both edges at 297 MB/s, 74.25 MHz a slot. Each input takes its
 * camera's own format as the vendor's 4MUX_MIX does (the NA51068 SDK's
 * nvp6158_kdrv.c watchdog: 1080P halved, 720P whole, CVBS as
 * SD_H960_2EX_Btype halved), any kind on any input. */
static void test_6168_mixed(void)
{
    fake_reset();
    fake_chip(0x30, 0xC0, 0);
    fake_chip(0x31, 0xC0, 0);
    afe_dev_t d[AFE_MAX_CHIPS];
    int n = afe_probe(&bus, d, AFE_MAX_CHIPS);
    CHECK(n == 2 && d[0].caps->mixed_slots, "two NVP6168C, mixed slots (%d)", n);
    for (int c = 0; c < n; ++c) {
        d[c].wired[0] = 0;
        d[c].nwired = 1;
        afe_init(&d[c]);
    }
    afe_plan_t p;
    CHECK(afe_plan(d, n, "1080N", 8, 0, AFE_SIG_NONE, 0, 2, &p) == 0 && p.mux == 4 && p.dual_edge &&
              p.slot_khz == 74250 && p.rate_khz == 297000,
          "8x1080N: 4-mux on both edges, 74.25 MHz slots (%d-mux, %u, %u)", p.mux, p.slot_khz, p.rate_khz);
    int failed = -1;
    CHECK(afe_plan_apply(d, n, &p, &failed) == 0, "plan applied");
    /* Only the plan's port on: each chip's port 1 (vigil's 0), clock and
     * data, port 2 off (the stock firmware's 0xCA = 0x22: on this board a
     * chip's port 2 shares the pad of the other chip's port 1). */
    CHECK(now(0x30, 1, 0xCA) == 0x22 && now(0x31, 1, 0xCA) == 0x22, "ports used only: 0x%02X 0x%02X",
          now(0x30, 1, 0xCA), now(0x31, 1, 0xCA));
    unsigned px = 960 * 1088;           /* the plan's picture, 16-aligned */
    afe_dev_t *c0 = &d[0];
    CHECK(afe_fit(c0, 0, AFE_FMT_AHD_1080P25, AFE_SIG_NONE, "1080P", 0, px) == AFE_FMT_AHD_1080P25,
          "a 1080P camera: its own, halved");
    CHECK(afe_fit(c0, 1, AFE_FMT_AHD_720P25, AFE_SIG_NONE, "1080P", 0, px) == AFE_FMT_AHD_720P25 &&
              afe_fit(c0, 1, AFE_FMT_CVI_720P30, AFE_SIG_NONE, "1080P", 0, px) == AFE_FMT_CVI_720P30,
          "720P cameras: their own, whole");
    CHECK(afe_fit(c0, 2, AFE_FMT_CVBS_PAL_960H, AFE_SIG_NONE, "1080P", 0, px) == AFE_FMT_CVBS_PAL_960H_4X &&
              afe_fit(c0, 2, AFE_FMT_CVBS_NTSC_960H, AFE_SIG_NONE, "1080P", 0, px) == AFE_FMT_CVBS_NTSC_960H_4X,
          "a CVBS camera: sampled four times over (2EX_Btype)");
    CHECK(afe_fit(c0, 3, AFE_FMT_AHD_5M20, AFE_SIG_NONE, "1080P", 0, px) == AFE_FMT_AHD_1080P25,
          "5M20 (297 MB/s) fits no slot: the Mode's class in its kind");
    CHECK(afe_fit(c0, 3, AFE_FMT_AHD_5M12, AFE_SIG_NONE, "1080P", 0, 0) == AFE_FMT_AHD_5M12 &&
              afe_fit(c0, 3, AFE_FMT_AHD_5M12, AFE_SIG_NONE, "1080P", 0, px) == AFE_FMT_AHD_1080P25,
          "5M12.5 halved (5M-N) fits the slot, not the 1080N plan's pixels");
    CHECK(afe_fit(c0, 3, AFE_FMT_NONE, AFE_SIG_TVI, "1080P", 0, px) == AFE_FMT_TVI_1080P25 &&
              afe_fit(c0, 3, AFE_FMT_NONE, AFE_SIG_CVBS, "1080P", 0, px) == AFE_FMT_CVBS_PAL_960H_4X &&
              afe_fit(c0, 3, AFE_FMT_AHD_1080P25, AFE_SIG_CVBS, "1080P", 0, px) == AFE_FMT_CVBS_PAL_960H_4X,
          "a kind asked for with no camera of it: TVI 1080P, CVBS four times over");
    /* plain CVBS (37.125 MB/s) would leave its 74.25 MHz slot short */
    CHECK(afe_set_input(c0, 2, AFE_FMT_CVBS_PAL_960H) == AFE_ECOMBO, "plain CVBS refused on the slot");

    /* set up so: 1:0xC2/0xC3 (port 1's slots, +8 halved): CVBS halved,
     * 720P whole, 1080P halved; the port's clock and TM clock the slot's */
    CHECK(afe_set_input(c0, 0, AFE_FMT_CVBS_PAL_960H_4X) == 0 && afe_set_input(c0, 1, AFE_FMT_AHD_720P25) == 0,
          "CVBS and 720P set beside the 1080P ones");
    CHECK(now(0x30, 1, 0xC2) == 0x18 && now(0x30, 1, 0xC3) == 0xBA && now(0x30, 1, 0xA1) == 0x00,
          "slots: 0x%02X 0x%02X (CVBS halved, 720P whole), TM clock 0x%02X", now(0x30, 1, 0xC2),
          now(0x30, 1, 0xC3), now(0x30, 1, 0xA1));
    unsigned w, h, sm, dup;
    CHECK(afe_input_size(c0, 0, &w, &h) == 0 && w == 960 && h == 576 && afe_input_line(c0, 0, &sm, &dup) == 0 &&
              sm == 1920 && dup == 2,
          "CVBS: 960x576, a line of 1920 samples, 2 to 1 (%ux%u, %u, %u)", w, h, sm, dup);
    CHECK(afe_input_size(c0, 1, &w, &h) == 0 && w == 1280 && h == 720 && afe_input_line(c0, 1, &sm, &dup) == 0 &&
              sm == 1280 && dup == 1, "720P whole: 1280x720 (%ux%u)", w, h);
    CHECK(afe_input_size(c0, 2, &w, &h) == 0 && w == 960 && h == 1080, "1080P halved: 960x1080 (%ux%u)", w, h);
    /* the no-video mode, where any camera is told: its format none */
    CHECK(afe_input_detect(c0, 3) == 0 && c0->fmt[3] == AFE_FMT_NONE && afe_input_size(c0, 3, &w, &h) < 0 &&
              c0->caps->novideo_fmt == AFE_FMT_AHD_720P30,
          "input 4 in the no-video mode");
    CHECK(afe_set_input(c0, 3, AFE_FMT_TVI_1080P25) == 0 && afe_input_size(c0, 3, &w, &h) == 0 && w == 960,
          "and out of it to TVI 1080P");

    /* a plan without slots (960H, plain ports): no per-input choice */
    afe_plan_t q;
    CHECK(afe_plan(d, n, "960H", 8, 0, AFE_SIG_NONE, 0, 2, &q) == 0 && !q.slot_khz &&
              afe_plan_apply(d, n, &q, &failed) == 0 &&
              afe_fit(c0, 0, AFE_FMT_AHD_720P25, AFE_SIG_NONE, "960H", 0, 0) == AFE_FMT_NONE,
          "a 960H plan: no slots, no per-input format");
    CHECK(afe_fmt_wide(AFE_FMT_CVBS_PAL_960H) == AFE_FMT_CVBS_PAL_960H_4X &&
              afe_fmt_wide(AFE_FMT_AHD_720P25) == AFE_FMT_NONE &&
              afe_fmt_info(AFE_FMT_CVBS_PAL_960H_4X)->ovs == 4 &&
              !strcmp(afe_fmt_info(AFE_FMT_CVBS_PAL_960H_4X)->label, "CVBS PAL 960H"),
          "the oversampled CVBS formats");
}

/* ---- reduced-rate classes (1080P, 3M-N, 4M-N, 5M-N on 74.25 MHz slots) ------ */

/* Index of the last write of `val` to bank/reg at or after `from`, -1. */
static int last_w(int from, uint8_t bank, uint8_t reg)
{
    int at = -1;
    for (int i = from < 0 ? 0 : from; i < fb.nlog; ++i)
        if (fb.log[i].addr && fb.log[i].bank == bank && fb.log[i].reg == reg) at = i;
    return at;
}

static void test_6168_reduced(void)
{
    fake_reset();
    fake_chip(0x30, 0xC0, 0);
    fake_chip(0x31, 0xC0, 0);
    afe_dev_t d[AFE_MAX_CHIPS];
    int n = afe_probe(&bus, d, AFE_MAX_CHIPS);
    CHECK(n == 2, "two NVP6168C (%d)", n);
    for (int c = 0; c < n; ++c) {
        d[c].wired[0] = 0;
        d[c].nwired = 1;
        afe_init(&d[c]);
    }
    int half = -1;
    CHECK(afe_fmt_for_reduced(d[0].caps, "1080P", 0, AFE_SIG_NONE, &half) == AFE_FMT_AHD_1080P12 && !half &&
              afe_fmt_for_reduced(d[0].caps, "1080P", 1, AFE_SIG_NONE, NULL) == AFE_FMT_AHD_1080P15 &&
              afe_fmt_for_reduced(d[0].caps, "5M-N", 0, AFE_SIG_NONE, &half) == AFE_FMT_AHD_5M12 && half &&
              afe_fmt_for_reduced(d[0].caps, "4M-N", 1, AFE_SIG_NONE, NULL) == AFE_FMT_AHD_4M15 &&
              afe_fmt_for_reduced(d[0].caps, "3M-N", 0, AFE_SIG_NONE, NULL) == AFE_FMT_AHD_3M18 &&
              afe_fmt_for(d[0].caps, "5M-N", 0, AFE_SIG_NONE, NULL) == AFE_FMT_NONE,
          "the classes' reduced formats: 1080P12.5/15, 5M12.5, 4M15, 3M18; no real-time 5M-N");
    CHECK(afe_fmt_rate_twin(AFE_FMT_AHD_1080P25, &half) == AFE_FMT_AHD_1080P12 && half &&
              afe_fmt_rate_twin(AFE_FMT_AHD_1080P15, &half) == AFE_FMT_AHD_1080P30 && !half &&
              afe_fmt_rate_twin(AFE_FMT_AHD_4M15, NULL) == AFE_FMT_AHD_4M25 &&
              afe_fmt_rate_twin(AFE_FMT_AHD_5M20, NULL) == AFE_FMT_AHD_5M12 &&
              afe_fmt_rate_twin(AFE_FMT_TVI_1080P25, NULL) == AFE_FMT_NONE,
          "an AHD camera's two rates");

    /* 1080P: 1080P25 (148.5 MB/s) fits no 4-mux port of 297; at 12.5 fps
     * (74.25) every input does, a port of slots with the picture whole */
    afe_plan_t p;
    CHECK(afe_plan(d, n, "1080P", 8, 0, AFE_SIG_NONE, 0, 2, &p) == AFE_ECOMBO, "8x1080P25: no plan");
    CHECK(afe_plan_reduced(d, n, "1080P", 8, 0, AFE_SIG_NONE, 0, 0, 2, &p) == 0 && p.in == AFE_FMT_AHD_1080P12 &&
              p.pic == AFE_FMT_AHD_1080P12 && p.half && p.mux == 4 && p.nport == 2 && p.slot_khz == 74250 &&
              p.rate_khz == 297000 && p.dual_edge && p.inputs == 8,
          "8x1080P12.5: 4-mux on both edges, 74.25 MHz slots, whole (%s, %d-mux, %u)", afe_fmt_info(p.in)->id,
          p.mux, p.slot_khz);
    afe_plan_t rt;
    CHECK(afe_plan_reduced(d, n, "1080N", 8, 0, AFE_SIG_NONE, 0, 0, 2, &rt) == 0 && rt.in == AFE_FMT_AHD_1080P25,
          "a class that fits at its real-time rate keeps it (1080N)");
    int failed = -1;
    CHECK(afe_plan_apply(d, n, &p, &failed) == 0, "1080P plan applied");
    CHECK(now(0x30, 1, 0xC2) == 0x10 && now(0x30, 1, 0xC3) == 0x32, "slots whole: 0x%02X 0x%02X",
          now(0x30, 1, 0xC2), now(0x30, 1, 0xC3));
    unsigned w, h, px = 1920 * 1088;
    afe_dev_t *c0 = &d[0];
    CHECK(afe_input_size(c0, 0, &w, &h) == 0 && w == 1920 && h == 1080, "1080P12.5 whole: %ux%u", w, h);
    CHECK(afe_fit(c0, 0, AFE_FMT_AHD_1080P12, AFE_SIG_NONE, "1080P", 0, px) == AFE_FMT_AHD_1080P12 &&
              afe_fit(c0, 1, AFE_FMT_AHD_1080P25, AFE_SIG_NONE, "1080P", 0, px) == AFE_FMT_AHD_1080P25 &&
              afe_fit(c0, 2, AFE_FMT_AHD_720P25, AFE_SIG_NONE, "1080P", 0, px) == AFE_FMT_AHD_720P25 &&
              afe_fit(c0, 3, AFE_FMT_CVBS_PAL_960H, AFE_SIG_NONE, "1080P", 0, px) == AFE_FMT_CVBS_PAL_960H_4X,
          "each camera fitted: 1080P12.5 whole, 1080P25 halved, 720P whole, CVBS four times over");
    int nrt = -1;
    CHECK(afe_fit_rate(c0, 1, AFE_FMT_AHD_1080P25, AFE_FMT_AHD_1080P25, px, &nrt) == AFE_FMT_AHD_1080P12 && nrt == 1 &&
              afe_fit_rate(c0, 0, AFE_FMT_AHD_1080P12, AFE_FMT_AHD_1080P12, px, NULL) == AFE_FMT_NONE &&
              afe_fit_rate(c0, 2, AFE_FMT_AHD_720P25, AFE_FMT_AHD_720P25, px, NULL) == AFE_FMT_NONE,
          "a 1080P25 camera is asked for 12.5 fps (whole there); 1080P12.5 and 720P as they are");
    CHECK(afe_set_input(c0, 1, AFE_FMT_AHD_1080P25) == 0 && afe_input_size(c0, 1, &w, &h) == 0 && w == 960 &&
              (now(0x30, 1, 0xC2) >> 4) == 0x9,
          "a 1080P25 camera beside them halved in its slot (%u wide, 0x%02X)", w, now(0x30, 1, 0xC2));

    /* A-CP's RT/NRT command: the transmitter for the format, then
     * 0x60 0xB1 0x01 on bank 3 (+0x80 for an odd channel) with its trigger */
    int from = fb.nlog;
    CHECK(afe_coax_rate(c0, 1, 1) == 0, "NRT asked of input 2");
    CHECK(now(0x30, 3, 0x90) == 0x60 && now(0x30, 3, 0x91) == 0xB1 && now(0x30, 3, 0x92) == 0x01 &&
              now(0x30, 3, 0x80) == 0x26 && now(0x30, 3, 0x83) == 0x0D && now(0x30, 3, 0x89) == 0x00 &&
              now(0x30, 3, 0x85) == 0x03 && now(0x30, 3, 0x8A) == 0x04 && now(0x30, 1, 0xA9) == 0x09,
          "bank 3 +0x80: the command, 1080P25's baud and line, the trigger off, the line count back");
    int on = find_w(from, 3, 0x89, 0x08), off = last_w(from, 3, 0x89);
    CHECK(on >= 0 && off > on && !fb.log[on + 1].addr && fb.log[on + 1].val == (uint8_t)300,
          "the trigger held 300 ms, then off (%d %d)", on, off);
    CHECK(afe_set_input(c0, 2, AFE_FMT_AHD_720P25) == 0 && afe_coax_rate(c0, 2, 1) == AFE_EUNSUP,
          "no such command for a 720P camera");

    /* 5M-N, 4M-N, 3M-N: the reduced formats over 2M halved (148.5 MB/s
     * into 74.25 MHz) */
    static const struct { const char *cls; afe_fmt_t in, pic; unsigned w, h; } k[] = {
        { "5M-N", AFE_FMT_AHD_5M12, AFE_FMT_AHD_5MN12, 1296, 1944 },
        { "4M-N", AFE_FMT_AHD_4M15, AFE_FMT_AHD_4MN15, 1280, 1440 },
        { "3M-N", AFE_FMT_AHD_3M18, AFE_FMT_AHD_3MN18, 1024, 1536 },
    };
    for (unsigned i = 0; i < sizeof k / sizeof k[0]; ++i) {
        CHECK(afe_plan_reduced(d, n, k[i].cls, 8, 0, AFE_SIG_NONE, 0, 0, 2, &p) == 0 && p.in == k[i].in &&
                  p.pic == k[i].pic && p.half && p.slot_khz == 74250 && p.mux == 4 &&
                  afe_fmt_info(p.pic)->w == k[i].w && afe_fmt_info(p.pic)->h == k[i].h,
              "8x%s: %s halved in 74.25 MHz slots", k[i].cls, afe_fmt_info(k[i].in)->id);
    }
    CHECK(afe_plan_reduced(d, n, "5M-N", 8, 0, AFE_SIG_NONE, 0, 0, 2, &p) == 0 && afe_plan_apply(d, n, &p, &failed) == 0,
          "5M-N applied");
    px = 1296 * 1952;
    CHECK(afe_fit(c0, 0, AFE_FMT_AHD_5M12, AFE_SIG_NONE, "5MP", 0, px) == AFE_FMT_AHD_5M12 &&
              afe_input_size(c0, 0, &w, &h) == 0 && w == 1296 && h == 1944,
          "a 5M12.5 camera halved: 1296x1944 (%ux%u)", w, h);
    CHECK(afe_fit(c0, 1, AFE_FMT_AHD_5M20, AFE_SIG_NONE, "5MP", 0, px) == AFE_FMT_AHD_5M12 &&
              afe_fit_rate(c0, 1, AFE_FMT_AHD_5M20, AFE_FMT_AHD_5M12, px, &nrt) == AFE_FMT_AHD_5M12 && nrt == 1,
          "a 5M20 camera (no slot carries it) set to 5M12.5 and asked for it");
    CHECK(afe_fit(c0, 2, AFE_FMT_AHD_1080P25, AFE_SIG_NONE, "5MP", 0, px) == AFE_FMT_AHD_1080P25 &&
              afe_fit_rate(c0, 2, AFE_FMT_AHD_1080P25, AFE_FMT_AHD_1080P25, px, &nrt) == AFE_FMT_AHD_1080P12 && nrt,
          "a 1080P25 camera in 5M-N: halved, and asked for 12.5 fps, whole within the plan's pixels");

    /* back in 1080N: a camera left at 1080P12.5 (whole, wider than 1080N's
     * pictures) is asked for its real time rate */
    CHECK(afe_plan(d, n, "1080N", 8, 0, AFE_SIG_NONE, 0, 2, &p) == 0 && afe_plan_apply(d, n, &p, &failed) == 0,
          "1080N applied");
    px = 960 * 1088;
    afe_fmt_t f = afe_fit(c0, 0, AFE_FMT_AHD_1080P12, AFE_SIG_NONE, "1080P", 0, px);
    CHECK(f == AFE_FMT_AHD_1080P25 && afe_fit_rate(c0, 0, AFE_FMT_AHD_1080P12, f, px, &nrt) == AFE_FMT_AHD_1080P25 &&
              nrt == 0,
          "1080P12.5 in 1080N: set to 1080P25, its camera asked for real time (%s)", afe_fmt_info(f)->id);
    CHECK(afe_fit_rate(c0, 1, AFE_FMT_AHD_1080P25, AFE_FMT_AHD_1080P25, px, NULL) == AFE_FMT_NONE,
          "1080P25 in 1080N stays at real time");
    afe_dev_t o = one(0xA0, 0);         /* an NVP6158C */
    CHECK(afe_coax_rate(&o, 0, 1) == AFE_EUNSUP, "no such command on a chip without it");
}

int main(void)
{
    test_formats();
    test_ids();
    test_6168_init();
    test_6168_audio();
    test_6168_fmt();
    test_6168_ports();
    test_6168_detect();
    test_6168_mixed();
    test_6168_reduced();
    test_6158_4p();
    test_6188();
    test_jaguar1();
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
