/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_afe_sofia.c — the decoders Xiongmai's DVR application (Sofia,
 * V4.03.R11) tells apart, on a fake I2C bus: the NVP6134 at DEV_ID 0x91,
 * the NVP1114/NVP1118 at the NVP1914/NVP1918 IDs, and the chips that
 * answer with an ID no driver takes, reported by name (afe_probe_unknown):
 * NVP6188C, TP2826/TP2827, TP2827C, TW2815; and TI's TVP5150 family at
 * 7-bit 0x5C/0x5D ("tvp" below: Linux's drivers/media/i2c/tvp5150.c).
 *
 * "sofia" below is SampleChipType_V1 in the AHB7004T-MH-V2 build and
 * PrintFvideoType in the AHB7008T-MH-V2 one; "vendor" Nextchip's
 * nvp6134_ex common.h; "solo" Linux's solo6x10-tw28.c solo_tw28_init. */
#include <stdio.h>
#include <string.h>

#include "afe.h"
#include "afe_plan.h"

static int g_fail, g_checks;
#define CHECK(cond, ...) do { ++g_checks; if (!(cond)) { ++g_fail; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

/* ---- the fake bus: Nextchip chips page by 0xFF, the others do not ---------- */

enum { NONE, NEXTCHIP, PLAIN };

typedef struct {
    int kind;
    uint8_t bank;
    uint8_t regs[4][256];
} fake_chip_t;

static fake_chip_t fb[128];
static int g_writes;

static int f_read(void *ctx, uint8_t addr, uint8_t reg, uint8_t *val)
{
    (void)ctx;
    fake_chip_t *c = &fb[addr & 0x7F];
    if (c->kind == NONE) return -1;
    if (c->kind == NEXTCHIP) *val = reg == 0xFF ? c->bank : c->regs[c->bank & 3][reg];
    else *val = c->regs[0][reg];
    return 0;
}

static int f_write(void *ctx, uint8_t addr, uint8_t reg, uint8_t val)
{
    (void)ctx;
    fake_chip_t *c = &fb[addr & 0x7F];
    if (c->kind == NONE) return -1;
    if (c->kind == NEXTCHIP && reg == 0xFF) c->bank = val;
    else {
        ++g_writes;             /* anything but a bank select */
        c->regs[c->kind == NEXTCHIP ? c->bank & 3 : 0][reg] = val;
    }
    return 0;
}

static void f_sleep(void *ctx, unsigned ms) { (void)ctx; (void)ms; }

static const afe_i2c_ops_t fake_ops = { f_read, f_write, NULL, f_sleep };
static afe_bus_t bus = { &fake_ops, NULL };

static void reset(void) { memset(fb, 0, sizeof fb); g_writes = 0; }

static void nvp(uint8_t addr, int bank, uint8_t id, uint8_t rev)
{
    fb[addr].kind = NEXTCHIP;
    fb[addr].regs[bank][0xF4] = id;
    fb[addr].regs[bank][0xF5] = rev;
}

static void tp(uint8_t addr, uint8_t part, uint8_t rev)
{
    fb[addr].kind = PLAIN;
    fb[addr].regs[0][0xFE] = 0x28;
    fb[addr].regs[0][0xFF] = part;
    fb[addr].regs[0][0xFD] = rev;
}

static afe_dev_t devs[AFE_MAX_CHIPS];
static afe_unknown_t unk[16];
static int nunk;

static int probe(void)
{
    int n = afe_probe(&bus, devs, AFE_MAX_CHIPS);
    nunk = afe_probe_unknown(unk, 16);
    return n;
}

/* ---- the NVP6134 family -------------------------------------------------------- */

static void test_nvp6134(void)
{
    /* vendor: NVP6134_R0_ID 0x91, NVP6134B_R0_ID 0x90 (6134B and 6134C share
     * it, REV_ID tells); sofia: 0x91 "6134", 0x90 REV 0 "6134B", REV 1 "6134C". */
    static const struct { uint8_t id, rev; const char *name; } k[] = {
        { 0x91, 0x00, "NVP6134" }, { 0x90, 0x00, "NVP6134B" }, { 0x90, 0x01, "NVP6134C" },
    };
    for (unsigned i = 0; i < sizeof k / sizeof k[0]; ++i) {
        reset();
        nvp(0x30, 0, k[i].id, k[i].rev);
        int n = probe();
        CHECK(n == 1 && nunk == 0, "0x%02X/%u: %d chips, %d unknown", k[i].id, k[i].rev, n, nunk);
        if (n != 1) continue;
        CHECK(!strcmp(afe_name(&devs[0]), k[i].name), "0x%02X/%u named %s", k[i].id, k[i].rev, afe_name(&devs[0]));
        CHECK(devs[0].caps->chip == AFE_CHIP_NVP6134 && devs[0].caps->inputs == 4 && devs[0].caps->ports == 2,
              "0x%02X: the NVP6134's caps", k[i].id);
        CHECK(devs[0].dev_id == k[i].id, "dev_id 0x%02X", devs[0].dev_id);
    }
    /* The 0x91 chip gets the NVP6134's set-up: the same first writes. */
    reset();
    nvp(0x30, 0, 0x91, 0x00);
    CHECK(probe() == 1 && afe_init(&devs[0]) == 0, "NVP6134 init");
    CHECK(fb[0x30].regs[0][0x80] == 0x0F && fb[0x30].regs[1][0xCA] == 0x66,
          "NVP6134 init: bank 0 0x80 = 0x0F, bank 1 0xCA = 0x66 as the 6134C's (0x%02X, 0x%02X)",
          fb[0x30].regs[0][0x80], fb[0x30].regs[1][0xCA]);

    /* Two NVP6134C, as on the AHB7004T-MH-V2 (two VI ports): 8x1080N,
     * four inputs on each chip's first port and its second off (0xCA
     * 0x22, Sofia's); then four inputs, two a port on the first chip: the
     * second chip's ports all off; then eight again: its first port back
     * on. */
    reset();
    nvp(0x30, 0, 0x90, 0x01);
    nvp(0x31, 0, 0x90, 0x01);
    CHECK(probe() == 2 && afe_init(&devs[0]) == 0 && afe_init(&devs[1]) == 0, "two NVP6134C");
    static const int plan_in[] = { 8, 4, 8 };
    static const uint8_t want0[] = { 0x22, 0x66, 0x22 }, want1[] = { 0x22, 0x00, 0x22 };
    for (int k = 0; k < 3; ++k) {
        afe_plan_t pl;
        int failed = -1;
        int rc = afe_plan(devs, 2, "1080N", plan_in[k], 0, AFE_SIG_AHD, 0, 2, &pl);
        CHECK(rc == 0 && afe_plan_apply(devs, 2, &pl, &failed) == 0, "%d inputs at 1080N: applied (%d)", plan_in[k], rc);
        CHECK(fb[0x30].regs[1][0xCA] == want0[k] && fb[0x31].regs[1][0xCA] == want1[k],
              "%d inputs: port enables 0x%02X 0x%02X, want 0x%02X 0x%02X", plan_in[k], fb[0x30].regs[1][0xCA],
              fb[0x31].regs[1][0xCA], want0[k], want1[k]);
    }
}

/* ---- NVP1114 / NVP1118 ------------------------------------------------------------ */

static void test_nvp11xx(void)
{
    /* sofia (AHB7008T-MH-V2): DEV_ID 0x80 REV 0x00 "NVP1918/4_R0", 0x40
     * "NVP1118/4_R0", 0x80 "NVP1918/4_R1_R2", 0xC0 "NVP1118/4_R1_R2"; 0x81
     * REV 0x00 "NVP1914_R2", 0x40 "NVP1114_R2". In bank 1. */
    static const struct { uint8_t id, rev; const char *name; afe_chip_t chip; } k[] = {
        { 0x80, 0x40, "NVP1118", AFE_CHIP_NVP1918 }, { 0x80, 0xC0, "NVP1118", AFE_CHIP_NVP1918 },
        { 0x80, 0x00, "NVP1918/NVP1914", AFE_CHIP_NVP1918 }, { 0x80, 0x80, "NVP1918/NVP1914", AFE_CHIP_NVP1918 },
        { 0x81, 0x40, "NVP1114", AFE_CHIP_NVP1914 }, { 0x81, 0x00, "NVP1914", AFE_CHIP_NVP1914 },
    };
    for (unsigned i = 0; i < sizeof k / sizeof k[0]; ++i) {
        reset();
        nvp(0x31, 1, k[i].id, k[i].rev);
        int n = probe();
        CHECK(n == 1, "0x%02X/0x%02X: %d chips", k[i].id, k[i].rev, n);
        if (n != 1) continue;
        CHECK(!strcmp(afe_name(&devs[0]), k[i].name), "0x%02X/0x%02X named %s, want %s", k[i].id, k[i].rev,
              afe_name(&devs[0]), k[i].name);
        CHECK(devs[0].drv && devs[0].caps->chip == k[i].chip, "0x%02X/0x%02X: driven as the NVP19xx", k[i].id,
              k[i].rev);
        /* Hi3521 SDK nvp1918_drv.c: built -DNVP1118B it sets 720H only. */
        uint64_t sd960 = AFE_FMT_BIT(AFE_FMT_CVBS_NTSC_960H) | AFE_FMT_BIT(AFE_FMT_CVBS_PAL_960H);
        uint64_t d1 = AFE_FMT_BIT(AFE_FMT_CVBS_NTSC_D1) | AFE_FMT_BIT(AFE_FMT_CVBS_PAL_D1);
        if (k[i].rev & 0x40)
            CHECK(devs[0].caps->in_fmts == d1, "0x%02X/0x%02X: D1 only", k[i].id, k[i].rev);
        else
            CHECK((devs[0].caps->in_fmts & sd960) == sd960, "0x%02X/0x%02X: 960H as before", k[i].id, k[i].rev);
    }
    /* afe_full_inputs on an NVP1118: its eight inputs, still D1 only. */
    reset();
    nvp(0x30, 1, 0x80, 0x40);
    CHECK(probe() == 1 && devs[0].caps->inputs == 4, "NVP1118 probed with four inputs");
    CHECK(afe_full_inputs(&devs[0]) == 0 && devs[0].caps->inputs == 8 &&
          devs[0].caps->in_fmts == (AFE_FMT_BIT(AFE_FMT_CVBS_NTSC_D1) | AFE_FMT_BIT(AFE_FMT_CVBS_PAL_D1)) &&
          !strcmp(afe_name(&devs[0]), "NVP1118"), "NVP1118 full: eight D1 inputs");
    CHECK(afe_full_inputs(&devs[0]) == AFE_EINVAL, "a second afe_full_inputs changes nothing");
    reset();
    nvp(0x30, 1, 0x80, 0x00);
    CHECK(probe() == 1 && afe_full_inputs(&devs[0]) == 0 && devs[0].caps->inputs == 8 &&
          !strcmp(devs[0].caps->name, "NVP1918"), "NVP1918 full as before");
}

/* ---- chips reported, not driven ------------------------------------------------- */

static void test_unknown(void)
{
    /* sofia: bank 0 0xD2 "6188c" (no set-up in Sofia either). */
    reset();
    nvp(0x30, 0, 0xD2, 0x00);
    CHECK(probe() == 0 && nunk == 1 && unk[0].addr == 0x30 && !strcmp(unk[0].name, "NVP6188C"),
          "NVP6188C reported: %d, %s", nunk, nunk ? unk[0].name : "-");

    /* An unknown Nextchip ID, named by its number (0x87: no driver takes it). */
    reset();
    nvp(0x32, 0, 0x87, 0x00);
    CHECK(probe() == 0 && nunk == 1 && !strcmp(unk[0].name, "Nextchip DEV_ID 0x87 (bank 0)") && unk[0].addr == 0x32,
          "DEV_ID 0x87 reported: %s", nunk ? unk[0].name : "-");

    /* An empty address on a bus that reads it as 0xFF (gpioi2c: no NAK):
     * 0xFF in both banks is no chip, not "Nextchip DEV_ID 0xFF". */
    reset();
    nvp(0x31, 0, 0xFF, 0x00);
    fb[0x31].regs[1][0xF4] = 0xFF;
    CHECK(probe() == 0 && nunk == 0, "0xFF in both banks not reported (%d)", nunk);

    /* Something at a Nextchip address with no Nextchip ID: not reported. */
    reset();
    nvp(0x30, 0, 0x12, 0x00);
    CHECK(probe() == 0 && nunk == 0, "a non-Nextchip device is not reported (%d)", nunk);

    /* sofia: Techpoint 0xFF << 8 | 0xFD: 0x2601 "TP2826" (TP2827 by a board
     * strap read on two boards only), 0x270C "TP2827c", 0x2610 unnamed. */
    static const struct { uint8_t part, rev; const char *name; } t[] = {
        { 0x26, 0x01, "TP2826/TP2827" }, { 0x27, 0x0C, "TP2827C" }, { 0x26, 0x10, "Techpoint part 0x26 rev 0x10" },
    };
    for (unsigned i = 0; i < sizeof t / sizeof t[0]; ++i) {
        reset();
        tp(0x44, t[i].part, t[i].rev);
        CHECK(probe() == 0 && nunk == 1 && unk[0].addr == 0x44 && !strcmp(unk[0].name, t[i].name),
              "Techpoint 0x%02X/0x%02X reported as %s", t[i].part, t[i].rev, nunk ? unk[0].name : "-");
        CHECK(g_writes == 0, "Techpoint address only read (%d writes)", g_writes);
    }

    /* solo: 0xFF [7:3] no TW286x ID, 0x59 [7:3] = 0x04: a TW2815. */
    reset();
    fb[0x28].kind = PLAIN;
    fb[0x28].regs[0][0xFF] = 0x00;
    fb[0x28].regs[0][0x59] = 0x21;     /* ID 0x04, revision 1 */
    CHECK(probe() == 0 && nunk == 1 && !strcmp(unk[0].name, "TW2815") && unk[0].addr == 0x28,
          "TW2815 reported: %s", nunk ? unk[0].name : "-");
    CHECK(g_writes == 0, "Techwell address only read (%d writes)", g_writes);
    reset();
    fb[0x28].kind = PLAIN;
    fb[0x28].regs[0][0x59] = 0x40;
    CHECK(probe() == 0 && nunk == 0, "0x59 [7:3] 0x08: nothing reported (%d)", nunk);

    /* A driven chip next to an unknown one; the list is the last probe's. */
    reset();
    nvp(0x30, 0, 0x91, 0x00);
    tp(0x45, 0x27, 0x0C);
    CHECK(probe() == 1 && nunk == 1 && !strcmp(unk[0].name, "TP2827C"), "one driven, one reported");
    reset();
    CHECK(probe() == 0 && nunk == 0, "an empty bus clears the list (%d)", nunk);
}

/* ---- TI TVP5150 ---------------------------------------------------------------- */

static void ti(uint8_t addr, uint8_t lsb, uint8_t rom)
{
    fb[addr].kind = PLAIN;
    fb[addr].regs[0][0x80] = 0x51;
    fb[addr].regs[0][0x81] = lsb;
    fb[addr].regs[0][0x82] = rom;
}

static void test_tvp5150(void)
{
    /* tvp tvp5150_detect_version: 0x5150 ROM 4.00 the AM1, 3.21 the A,
     * 0x5151 ROM 1.00 the TVP5151. */
    static const struct { uint8_t addr, lsb, rom; const char *name; } k[] = {
        { 0x5C, 0x50, 0x04, "TVP5150AM1" }, { 0x5D, 0x50, 0x03, "TVP5150A" }, { 0x5C, 0x51, 0x01, "TVP5151" },
    };
    for (unsigned i = 0; i < sizeof k / sizeof k[0]; ++i) {
        reset();
        ti(k[i].addr, k[i].lsb, k[i].rom);
        int n = probe();
        CHECK(n == 1 && nunk == 0, "%s: %d chips", k[i].name, n);
        if (n != 1) continue;
        CHECK(!strcmp(afe_name(&devs[0]), k[i].name) && devs[0].addr == k[i].addr, "named %s at 0x%02X",
              afe_name(&devs[0]), devs[0].addr);
        CHECK(devs[0].caps->inputs == 1 && devs[0].caps->ports == 1 && devs[0].caps->mux_mask == 1 &&
              devs[0].caps->in_fmts == (AFE_FMT_BIT(AFE_FMT_CVBS_NTSC_D1) | AFE_FMT_BIT(AFE_FMT_CVBS_PAL_D1)),
              "%s: one D1 input, one port", k[i].name);
        CHECK(g_writes == 0, "%s: identification only reads (%d writes)", k[i].name, g_writes);
    }
    /* Not the ID: nothing found, nothing written, nothing reported. */
    reset();
    ti(0x5C, 0x52, 0x01);
    CHECK(probe() == 0 && nunk == 0 && g_writes == 0, "0x5152 not taken");
    reset();
    fb[0x5C].kind = PLAIN;
    fb[0x5C].regs[0][0x80] = 0x50;
    fb[0x5C].regs[0][0x81] = 0x50;
    CHECK(probe() == 0 && g_writes == 0, "0x80 = 0x50 not taken");

    /* Set-up (tvp tvp5150_reset/tvp5150_enable/tvp5150_s_stream, BT.656,
     * no IRQ, composite AIP1A). */
    reset();
    ti(0x5C, 0x50, 0x04);
    fb[0x5C].regs[0][0x30] = 0x55;
    CHECK(probe() == 1 && afe_init(&devs[0]) == 0, "AM1 init");
    const uint8_t *r = fb[0x5C].regs[0];
    CHECK(r[0x03] == 0x6B, "MISC_CTL 0x6B: YCbCr and clock out, syncs off, GPCL high (0x%02X)", r[0x03]);
    CHECK(r[0x0F] == 0x02 && r[0xC2] == 0x04 && r[0x1E] == 0x00, "pins FID/VSYNC/GPCL/SCLK, interrupt active low");
    CHECK(r[0x0D] == 0x47 && r[0x00] == 0x00 && r[0x02] == 0x00 && r[0x28] == 0x00,
          "BT.656 data rate 0x47, input AIP1A, normal mode, standard on autoswitch");
    CHECK(r[0x1B] == 0x54 && r[0x04] == 0x00 && r[0x27] == 0x20, "the enable table's chroma, autoswitch mask, 0x27");
    CHECK(r[0x30] == 0x00, "AM1: REV_SELECT 0 (BT.656.4 timing)");
    reset();
    ti(0x5C, 0x51, 0x01);
    fb[0x5C].regs[0][0x30] = 0x55;
    CHECK(probe() == 1 && afe_init(&devs[0]) == 0 && fb[0x5C].regs[0][0x30] == 0x55,
          "TVP5151: REV_SELECT untouched (AM1 only)");

    /* Standards: VIDEO_STD 0x02 NTSC M, 0x04 PAL B/D/G/H/I/N; no 960H. */
    afe_fmt_t f = AFE_FMT_CVBS_PAL_D1;
    CHECK(afe_set_inputs(&devs[0], &f) == 0 && fb[0x5C].regs[0][0x28] == 0x04, "PAL: 0x28 = 0x04");
    f = AFE_FMT_CVBS_NTSC_D1;
    CHECK(afe_set_inputs(&devs[0], &f) == 0 && fb[0x5C].regs[0][0x28] == 0x02, "NTSC: 0x28 = 0x02");
    f = AFE_FMT_CVBS_PAL_960H;
    CHECK(afe_set_inputs(&devs[0], &f) == AFE_EUNSUP, "960H refused");

    /* The port: one input, 27 MHz; no multiplexing. */
    afe_port_cfg_t pc = { .mux = 1, .in = { 0, -1, -1, -1 }, .delay = -1 };
    CHECK(afe_port_check(&devs[0], 0, &pc) == 0 && afe_port_rate_khz(&devs[0], &pc) == 27000,
          "one input at 27 MHz (%d)", afe_port_rate_khz(&devs[0], &pc));
    afe_port_cfg_t pc2 = { .mux = 2, .in = { 0, 0, -1, -1 }, .delay = -1 };
    CHECK(afe_port_check(&devs[0], 0, &pc2) != 0, "2-mux refused");

    /* Status: 0x88 bits 1-3 locked, 0x8C [3:0] 0x03 PAL, 0x01 NTSC. */
    afe_status_t st;
    uint32_t loss;
    fb[0x5C].regs[0][0x88] = 0x0E;
    fb[0x5C].regs[0][0x8C] = 0x03;
    memset(&st, 0, sizeof st);
    CHECK(afe_detect(&devs[0], 0, &st) == 0 && st.fmt == AFE_FMT_CVBS_PAL_D1 && st.locked && !st.novideo,
          "locked PAL detected");
    fb[0x5C].regs[0][0x8C] = 0x01;
    memset(&st, 0, sizeof st);
    CHECK(afe_detect(&devs[0], 0, &st) == 0 && st.fmt == AFE_FMT_CVBS_NTSC_D1, "locked NTSC detected");
    fb[0x5C].regs[0][0x8C] = 0x0B;
    memset(&st, 0, sizeof st);
    CHECK(afe_detect(&devs[0], 0, &st) == 0 && st.fmt == AFE_FMT_NONE, "SECAM: no format");
    CHECK(afe_video_loss(&devs[0], &loss) == 0 && loss == 0, "signal: no loss");
    fb[0x5C].regs[0][0x88] = 0x00;
    memset(&st, 0, sizeof st);
    CHECK(afe_detect(&devs[0], 0, &st) == 0 && st.novideo && st.fmt == AFE_FMT_NONE, "no sync: no video");
    CHECK(afe_video_loss(&devs[0], &loss) == 0 && loss == 1, "no sync: loss");

    /* Next to a Nextchip chip: both found, the TI one last. */
    reset();
    nvp(0x30, 0, 0x91, 0x00);
    ti(0x5D, 0x50, 0x04);
    CHECK(probe() == 2 && devs[0].addr == 0x30 && devs[1].addr == 0x5D, "NVP6134 then TVP5150");
}

int main(void)
{
    test_nvp6134();
    test_nvp11xx();
    test_unknown();
    test_tvp5150();
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
