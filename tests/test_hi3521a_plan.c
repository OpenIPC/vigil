/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_hi3521a_plan.c — Hi3521A / Hi3520DV300's numbers (hi3521a_plan.c) on
 * the host: VI's devices, channels and ways for the AFE's plans, the
 * common pools, the Mode's budgets with one or two NVP6134 chips (four or
 * eight inputs) or none, for both models, and every row the catalogue
 * offers fitting the memory the split gives it. The chips answer on a
 * fake I2C bus with their IDs only. */
#include <stdio.h>
#include <string.h>

#include "afe_plan.h"
#include "chmode.h"
#include "hi3521a_plan.h"

static int g_fail, g_checks;
#define CHECK(cond, ...) do { ++g_checks; if (!(cond)) { ++g_fail; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } \
    else { printf("ok   "); printf(__VA_ARGS__); putchar('\n'); } } while (0)

/* ---- a bus with chips that only answer their IDs ------------------------------------ */

static struct {
    int     present[4];
    uint8_t bank[4];
    uint8_t regs[4][2][256];
} fb;

static int f_read(void *ctx, uint8_t addr, uint8_t reg, uint8_t *val)
{
    (void)ctx;
    int k = addr - 0x30;
    if (k < 0 || k > 3 || !fb.present[k]) {
        *val = 0xFF;
        return 0;
    }
    *val = reg == 0xFF ? fb.bank[k] : fb.regs[k][fb.bank[k] & 1][reg];
    return 0;
}

static int f_write(void *ctx, uint8_t addr, uint8_t reg, uint8_t val)
{
    (void)ctx;
    int k = addr - 0x30;
    if (k >= 0 && k <= 3 && fb.present[k]) {
        if (reg == 0xFF) fb.bank[k] = val;
        else if (fb.bank[k] <= 1) fb.regs[k][fb.bank[k]][reg] = val;   /* banks 0 and 1 kept, for the ports */
    }
    return 0;
}

static void f_sleep(void *ctx, unsigned ms) { (void)ctx; (void)ms; }

static const afe_i2c_ops_t ops = { f_read, f_write, NULL, f_sleep };
static afe_bus_t bus = { &ops, NULL };

/* `chips` of DEV_ID `id` (bank 0) at 0x30 onwards: 0x90 NVP6134, 0x84
 * NVP6124, 0x86 NVP6124B; wired as the SDK's samples (hi3521a_wire). */
static int board_id(int chips, afe_dev_t *devs, uint8_t id)
{
    memset(&fb, 0, sizeof fb);
    for (int k = 0; k < chips; ++k) {
        fb.present[k] = 1;
        fb.regs[k][0][0xF4] = id;
    }
    int n = afe_probe(&bus, devs, AFE_MAX_CHIPS);
    hi3521a_wire(devs, n);
    return n;
}

static int board(int chips, afe_dev_t *devs) { return board_id(chips, devs, 0x90); }

static const char *model_name(hi3521a_model_t m) { return m == HI3521A_MODEL_HI3520DV300 ? "Hi3520DV300" : "Hi3521A"; }

/* ---- VI ------------------------------------------------------------------------------ */

static void test_vi(const afe_dev_t *d, int n)
{
    afe_plan_t p;
    hi3521a_vi_t vi;
    /* 8x720P on the Hi3521A: four ports, two inputs each, channels 4k and
     * 4k+2 (SAMPLE_VI_MODE_8_720P's 0,2,4,...14), the second on way 1. */
    int ok = afe_plan(d, n, "720P", 8, 0, AFE_SIG_NONE, HI3521A_PORT_KHZ, 4, &p) == 0 &&
             hi3521a_vi(&p, HI3521A_MODEL_HI3521A, &vi) == 0;
    CHECK(ok && vi.n == 8 && vi.mux == 2 && vi.devs == 0xF && vi.in[1].chn == 2 && vi.in[1].way == 1 &&
              vi.in[7].dev == 3 && vi.in[7].chn == 14 && vi.w == 1280 && vi.sub_w == 640,
          "8x720P: 2-mux on four devices, input 2 on channel %d way %d, input 8 on device %d channel %d",
          vi.in[1].chn, vi.in[1].way, vi.in[7].dev, vi.in[7].chn);
    /* The same plan does not fit the Hi3520DV300's two VI devices. */
    CHECK(hi3521a_vi(&p, HI3521A_MODEL_HI3520DV300, &vi) < 0, "8x720P on four ports: not a Hi3520DV300's");
    /* 1080P: one input a port, channels 0, 4 (SAMPLE_VI_MODE_4_1080P's
     * 0, 4, 8, 12); an NVP6134's two ports carry two of its inputs. */
    ok = afe_plan(d, 1, "1080P", 2, 0, AFE_SIG_NONE, HI3521A_PORT_KHZ, 4, &p) == 0 &&
         hi3521a_vi(&p, HI3521A_MODEL_HI3521A, &vi) == 0;
    CHECK(ok && vi.mux == 1 && vi.in[1].chn == 4 && vi.in[1].dev == 1 && vi.in[1].way == 0 && !vi.interlaced,
          "2x1080P: 1-mux, input 2 on device %d channel %d", vi.in[1].dev, vi.in[1].chn);
    CHECK(afe_plan(d, 1, "1080P", 4, 0, AFE_SIG_NONE, HI3521A_PORT_KHZ, 4, &p) != 0,
          "4x1080P: no plan on one NVP6134's two ports");
    /* CVBS is interlaced. */
    ok = afe_plan(d, n, "960H", 4, 0, AFE_SIG_NONE, HI3521A_PORT_KHZ, 2, &p) == 0 &&
         hi3521a_vi(&p, HI3521A_MODEL_HI3520DV300, &vi) == 0;
    CHECK(ok && vi.interlaced && vi.w == 960, "4x960H on a Hi3520DV300: interlaced %ux%u", vi.w, vi.h);
}

static void test_pools(const afe_dev_t *d)
{
    afe_plan_t p;
    hi3521a_vi_t vi;
    hi3521a_pool_t pools[HI3521A_POOLS];
    afe_plan(d, 1, "720P", 4, 0, AFE_SIG_NONE, HI3521A_PORT_KHZ, 2, &p);
    hi3521a_vi(&p, HI3521A_MODEL_HI3520DV300, &vi);
    int n = hi3521a_pools(&vi, 1, pools);
    CHECK(n == 2 && pools[0].size == hi3521a_pic_bytes(1280, 720) && pools[0].count == 24 &&
              pools[1].size == hi3521a_pic_bytes(640, 360) && pools[1].count == 8,
          "4x720P with sub-streams: %u x %u, %u x %u", pools[0].count, pools[0].size, pools[1].count, pools[1].size);
    CHECK(hi3521a_pools(&vi, 0, pools) == 1, "no sub-stream pool without sub-streams");
    CHECK(hi3521a_pools(NULL, 1, pools) == 0, "an NVR: no analog pools");
    /* A D1 input's blocks are at least a 2x2 tile at 1080p. */
    afe_plan(d, 1, "D1", 4, 0, AFE_SIG_NONE, HI3521A_PORT_KHZ, 2, &p);
    hi3521a_vi(&p, HI3521A_MODEL_HI3520DV300, &vi);
    hi3521a_pools(&vi, 0, pools);
    CHECK(pools[0].size == hi3521a_pic_bytes(960, 540), "D1: blocks of a 960x540 tile (%u)", pools[0].size);
}

/* ---- budgets and the catalogue -------------------------------------------------------- */

static void test_budget(const afe_dev_t *d, int n, hi3521a_model_t model, unsigned mem, const char *board_name,
                        const char *want_row, const char *not_row)
{
    hal_mode_budget_t b;
    hi3521a_budget(&b, model, d, n);
    char what[96];
    snprintf(what, sizeof what, "%s, %s, %u MB", model_name(model), board_name, mem);
    int inputs = 0;
    for (int c = 0; c < n; ++c) inputs += d[c].caps->inputs;
    CHECK(b.analog_inputs == (inputs > HI3521A_IN_MAX ? HI3521A_IN_MAX : inputs) && b.mixed == (n ? 1 : 0) &&
              b.channels_max <= HI3521A_CH_MAX,
          "%s: formats 0x%x, %d inputs, %d channels", what, b.analog_fmts, b.analog_inputs, b.channels_max);
    chmode_row_t rows[CHMODE_ROWS_MAX];
    int nr = chmode_catalogue(&b, mem, 16, rows, CHMODE_ROWS_MAX);
    int fits = 0, want = 0, not_ = 0;
    for (int i = 0; i < nr; ++i) {
        char id[CHMODE_ID_MAX];
        chmode_row_id(&rows[i], id, sizeof id);
        unsigned mmz = 0, os = 0;
        chmode_split(&b, &rows[i], mem, &mmz, &os);
        hi3521a_vi_t vi = { 0 };
        int ok = 1;
        if (rows[i].analog) {
            afe_plan_t p;
            ok = afe_plan_ex(d, n, hi3521a_class(rows[i].afmt), rows[i].analog, 0, AFE_SIG_NONE, HI3521A_PORT_KHZ,
                             HI3521A_PORT_KHZ_DUAL, hi3521a_ports(model), &p) == 0 &&
                 hi3521a_vi(&p, model, &vi) == 0;
        }
        unsigned ipw = rows[i].ipfmt ? chmode_fmt_w(rows[i].ipfmt) : 1920, iph = rows[i].ipfmt ? chmode_fmt_h(rows[i].ipfmt) : 1080;
        uint64_t need = hi3521a_mmz_bytes(rows[i].analog ? &vi : NULL, 1, rows[i].ip, ipw, iph);
        printf("     %-24s mmz %3u MB, Linux %3u MB, allocated %5.1f MB\n", id, mmz, os, need / 1048576.0);
        ok = ok && need <= (uint64_t)mmz << 20;
        fits += ok;
        if (!ok) CHECK(0, "%s %s: a plan, and %.1f MB in %u MB of MMZ", what, id, need / 1048576.0, mmz);
        if (want_row && !strcmp(id, want_row)) want = 1;
        if (not_row && !strcmp(id, not_row)) not_ = 1;
    }
    CHECK(fits == nr && nr > 0, "%s: %d rows, each fits", what, nr);
    if (want_row) CHECK(want, "%s: offers %s", what, want_row);
    if (not_row) CHECK(!not_, "%s: does not offer %s", what, not_row);
}

/* The encoder's rates: 4x1080P at 25 fps (with quarter sub-streams) fits
 * the Hi3521A's, not the Hi3520DV300's; cameras at 30 fps over the budget
 * are encoded at 25 (8x720P30), those within it at 30 (4x720P30). */
static void test_enc(const afe_dev_t *d)
{
    uint64_t px = 4ull * 1920 * 1080 * 25 * 5 / 4;
    CHECK(px <= hi3521a_enc_px_s(HI3521A_MODEL_HI3521A) && px > hi3521a_enc_px_s(HI3521A_MODEL_HI3520DV300),
          "4x1080P25: %llu px/s, Hi3521A %llu, Hi3520DV300 %llu", (unsigned long long)px,
          (unsigned long long)hi3521a_enc_px_s(HI3521A_MODEL_HI3521A),
          (unsigned long long)hi3521a_enc_px_s(HI3521A_MODEL_HI3520DV300));
    afe_plan_t p;
    hi3521a_vi_t vi;
    afe_plan(d, 2, "720P", 8, 1, AFE_SIG_NONE, HI3521A_PORT_KHZ, 4, &p);
    hi3521a_vi(&p, HI3521A_MODEL_HI3521A, &vi);
    CHECK(vi.fps == 30 && hi3521a_enc_fps(&vi, HI3521A_MODEL_HI3521A) == 25, "8x720P30 on a Hi3521A: encoded at %u",
          hi3521a_enc_fps(&vi, HI3521A_MODEL_HI3521A));
    afe_plan(d, 1, "720P", 4, 1, AFE_SIG_NONE, HI3521A_PORT_KHZ, 2, &p);
    hi3521a_vi(&p, HI3521A_MODEL_HI3520DV300, &vi);
    CHECK(hi3521a_enc_fps(&vi, HI3521A_MODEL_HI3520DV300) == 30, "4x720P30 on a Hi3520DV300: encoded at %u",
          hi3521a_enc_fps(&vi, HI3521A_MODEL_HI3520DV300));
}

/* The NVP6124 as the Hi3521A SDK's samples run it: ports 3 and 4 of each
 * chip to VI (VI_MST_NVP6124_CfgV), 2MUX_HD for 8x720P
 * (SAMPLE_VI_MODE_8_720P), 2MUX_FHD on both edges for 8x1080P
 * (SAMPLE_VI_MODE_8_1080P), VI device k on the plan's port k. */
static void test_nvp6124(void)
{
    afe_dev_t d[AFE_MAX_CHIPS];
    CHECK(board_id(2, d, 0x84) == 2 && d[0].caps->chip == AFE_CHIP_NVP6124 && d[0].nwired == 2 &&
              d[0].wired[0] == 2 && d[1].wired[1] == 3, "two NVP6124, ports 3 and 4 wired");
    afe_plan_t p;
    hi3521a_vi_t vi;
    int ok = afe_plan_ex(d, 2, "720P", 8, 0, AFE_SIG_NONE, HI3521A_PORT_KHZ, HI3521A_PORT_KHZ_DUAL, 4, &p) == 0 &&
             hi3521a_vi(&p, HI3521A_MODEL_HI3521A, &vi) == 0;
    CHECK(ok && p.mux == 2 && !vi.dual_edge && p.port[0].port == 2 && p.port[3].port == 3 && vi.in[7].dev == 3 &&
              vi.in[7].chn == 14 && vi.in[7].way == 1, "8x720P: 2-mux, VI dev 3 chn 14 way 1 for input 8");
    ok = afe_plan_ex(d, 2, "1080P", 8, 0, AFE_SIG_NONE, HI3521A_PORT_KHZ, HI3521A_PORT_KHZ_DUAL, 4, &p) == 0 &&
         hi3521a_vi(&p, HI3521A_MODEL_HI3521A, &vi) == 0;
    CHECK(ok && p.mux == 2 && vi.dual_edge && vi.w == 1920, "8x1080P: 2-mux, VI on both edges");
    ok = afe_plan_ex(d, 2, "960H", 8, 0, AFE_SIG_NONE, HI3521A_PORT_KHZ, HI3521A_PORT_KHZ_DUAL, 4, &p) == 0;
    CHECK(ok && p.mux == 2 && p.rate_khz == 74250, "8x960H on four VI ports: 2-mux");
    test_budget(d, 2, HI3521A_MODEL_HI3521A, 256, "two NVP6124", "8x720p", NULL);
    CHECK(board_id(1, d, 0x86) == 1 && d[0].nwired == 0 && d[0].caps->ports == 2, "an NVP6124B: its two ports");
    test_budget(d, 1, HI3521A_MODEL_HI3520DV300, 128, "one NVP6124B", "4x720p", "4x1080p");
}

/* The NVP6114A as Xiongmai's AHB7004T-MH-V2 runs it (Hi3520DV300, 256 MB;
 * its Sofia's nvp6114a_set_portmode on ports 1 and 2): two inputs a port,
 * 2MUX_HD for 720P, 2MUX_FHD_X for 1080N, 2MUX_SD for 960H; no 297 MHz. */
static void test_nvp6114a(void)
{
    afe_dev_t d[AFE_MAX_CHIPS];
    CHECK(board_id(1, d, 0x85) == 1 && d[0].caps->chip == AFE_CHIP_NVP6114A && d[0].nwired == 0 &&
              d[0].caps->ports == 2, "an NVP6114A: its two ports, in order");
    afe_plan_t p;
    hi3521a_vi_t vi;
    int ok = afe_plan_ex(d, 1, "720P", 4, 0, AFE_SIG_NONE, HI3521A_PORT_KHZ, HI3521A_PORT_KHZ_DUAL, 2, &p) == 0 &&
             hi3521a_vi(&p, HI3521A_MODEL_HI3520DV300, &vi) == 0;
    CHECK(ok && p.mux == 2 && p.nport == 2 && p.rate_khz == 148500 && !vi.dual_edge && vi.in[3].dev == 1,
          "4x720P: 2MUX_HD on both ports, 148.5 MHz, input 4 on VI dev 1");
    ok = afe_plan_ex(d, 1, "1080N", 4, 0, AFE_SIG_NONE, HI3521A_PORT_KHZ, HI3521A_PORT_KHZ_DUAL, 2, &p) == 0 &&
         hi3521a_vi(&p, HI3521A_MODEL_HI3520DV300, &vi) == 0;
    CHECK(ok && p.mux == 2 && p.half && p.rate_khz == 148500, "4x1080N: 2MUX_FHD_X, 148.5 MHz");
    CHECK(afe_plan_ex(d, 1, "1080P", 4, 0, AFE_SIG_NONE, HI3521A_PORT_KHZ, HI3521A_PORT_KHZ_DUAL, 2, &p) != 0,
          "4x1080P: would need 297 MHz, not offered");
    test_budget(d, 1, HI3521A_MODEL_HI3520DV300, 256, "one NVP6114A", "4x720p", "4x1080p");
    test_budget(d, 1, HI3521A_MODEL_HI3520DV300, 256, "one NVP6114A", "4x1080n", NULL);
    test_budget(d, 1, HI3521A_MODEL_HI3520DV300, 256, "one NVP6114A", "4x960h", NULL);
}

/* Xiongmai's AHB7004T-MH-V2 (Hi3520DV300): two NVP6134B at 0x60/0x62, each
 * with its four inputs 4-mux on its port 1 (its Sofia, qemu-bench: bank 1
 * 0xC2/0xC3 = 0x10/0x32, 0xCD = 0x66, CH0-3 and CH4-7 at 1080N), one chip
 * per VI port (hi3520dv300_wire). */
static void test_ahb7004t(void)
{
    afe_dev_t d[AFE_MAX_CHIPS];
    int n = board(2, d);
    hi3520dv300_wire(d, n);
    CHECK(n == 2 && d[0].nwired == 1 && d[0].wired[0] == 0 && d[1].nwired == 1 && d[1].wired[0] == 0,
          "two NVP6134, the first port of each wired (the vendor's port 1)");
    CHECK(d[0].ninmap == 4 && d[0].inmap[0] == 2 && d[0].inmap[1] == 3 && d[0].inmap[2] == 0 && d[0].inmap[3] == 1,
          "the board's input k is the chip's channel (k + 2) %% 4, as the VI ways Sofia maps it to");
    afe_plan_t p;
    hi3521a_vi_t vi;
    unsigned lk, ld;
    hi3521a_port_limits(HI3521A_MODEL_HI3520DV300, 0, 0, &lk, &ld);
    int ok = afe_plan_ex(d, n, "1080N", 8, 0, AFE_SIG_NONE, lk, ld, hi3521a_ports(HI3521A_MODEL_HI3520DV300), &p) == 0 &&
             hi3521a_vi(&p, HI3521A_MODEL_HI3520DV300, &vi) == 0;
    /* As Sofia: four inputs on the first port of each chip, 297 MHz on
     * one edge, VI devices 0 and 1, channels 0-7. */
    CHECK(ok && p.mux == 4 && p.nport == 2 && p.half && p.rate_khz == 297000 && !p.dual_edge &&
              p.port[0].chip == 0 && p.port[0].port == 0 && p.port[1].chip == 1 && p.port[1].port == 0 &&
              vi.mux == 4 && !vi.dual_edge && vi.crop_n && vi.in[0].dev == 1 && vi.in[0].chn == 6 &&
              vi.in[0].way == 2 && vi.in[1].chn == 7 && vi.in[2].chn == 4 && vi.in[3].chn == 5 &&
              vi.in[4].dev == 0 && vi.in[4].chn == 2 && vi.in[6].chn == 0 && vi.in[7].chn == 1 && vi.devs == 3,
          "8x1080N: 4-mux on the first port of each chip, 297 MHz one edge, inputs 1-8 on VI channels 6,7,4,5,2,3,0,1 as Sofia (mux %d, %d ports, %u kHz)",
          p.mux, p.nport, p.rate_khz);
    for (int c = 0; c < n; ++c) afe_init(&d[c]);
    int f3 = -1;
    CHECK(afe_plan_apply(d, n, &p, &f3) == 0 && fb.regs[0][1][0xCA] == 0x22 && fb.regs[1][1][0xCA] == 0x22 &&
              fb.regs[0][1][0xCD] == 0x66 && fb.regs[0][1][0xC2] == 0x98 && fb.regs[0][1][0xC3] == 0xBA,
          "set up as Sofia's 4MUX_MIX: 0xCA = 0x22 (the second port off), 0xCD = 0x66, 0xC2/0xC3 = 0x98/0xBA "
          "(%02x %02x %02x %02x)", fb.regs[0][1][0xCA], fb.regs[0][1][0xCD], fb.regs[0][1][0xC2], fb.regs[0][1][0xC3]);
    /* Each input its own kind (afe_host.c sig_fmt): the plan's input class,
     * full width, has AHD, TVI and CVI 1080P on the chip (the ports'
     * H_half makes their 1080N), no CVBS. */
    /* The Hi3520DV300's first clocking: 297 MHz on one edge, as Sofia's
     * VI (0xCD = 0x66); set up, port 1 of each chip says so. */
    unsigned mk, md;
    CHECK(hi3521a_port_limits(HI3521A_MODEL_HI3520DV300, 0, 0, &mk, &md) == 0 && mk == 297000 && !md &&
              hi3521a_port_limits(HI3521A_MODEL_HI3520DV300, 1, 0, &mk, &md) == 0 && mk == 148500 && md == 297000 &&
              hi3521a_port_limits(HI3521A_MODEL_HI3520DV300, 0, 1, &mk, &md) == 0 && mk == 148500 && md == 297000 &&
              hi3521a_port_limits(HI3521A_MODEL_HI3520DV300, 2, 0, &mk, &md) < 0 &&
              hi3521a_port_limits(HI3521A_MODEL_HI3521A, 0, 1, &mk, &md) == 0 && mk == 148500 &&
              hi3521a_port_limits(HI3521A_MODEL_HI3521A, 1, 0, &mk, &md) < 0,
          "clockings: Hi3520DV300 297 one edge, then 148.5/297 both (first when asked); Hi3521A 148.5/297 both");
    afe_plan_t p1;
    hi3521a_vi_t vi1;
    int ok1 = afe_plan_ex(d, n, "1080N", 8, 0, AFE_SIG_NONE, 297000, 0, 2, &p1) == 0 &&
              hi3521a_vi(&p1, HI3521A_MODEL_HI3520DV300, &vi1) == 0;
    CHECK(ok1 && p1.mux == 4 && p1.rate_khz == 297000 && !p1.dual_edge && !vi1.dual_edge,
          "8x1080N at 297 MHz on one edge: 4-mux, VI single edge (rate %u, dual %d)", p1.rate_khz, p1.dual_edge);
    for (int c = 0; c < n; ++c) afe_init(&d[c]);
    int failed = -1, arc = ok1 ? afe_plan_apply(d, n, &p1, &failed) : -99;
    CHECK(arc == 0 && fb.regs[0][1][0xCD] == 0x66 && fb.regs[1][1][0xCD] == 0x66 &&
              fb.regs[0][1][0xC2] == 0x98 && fb.regs[0][1][0xC3] == 0xBA,
          "set up: bank 1 0xCD = 0x66 on both chips (Sofia's), 0xC2/0xC3 = 0x98/0xBA (H_half) (%02x %02x %02x %02x)",
          fb.regs[0][1][0xCD], fb.regs[1][1][0xCD], fb.regs[0][1][0xC2], fb.regs[0][1][0xC3]);
    /* A smaller camera on an input of the 1080N Mode, as the stock firmware
     * takes it: its 720P sent whole in its slot (no H_half on it), the
     * 1080P ones beside it halved, the port's clock the same. */
    unsigned w0 = 0, h0 = 0, w1 = 0, h1 = 0;
    CHECK(ok1 && p1.slot_khz == 74250 && afe_set_input(&d[0], 1, AFE_FMT_AHD_720P25) == 0 &&
              fb.regs[0][1][0xC2] == 0x18 && fb.regs[0][1][0xC3] == 0xBA && fb.regs[0][1][0xCD] == 0x66 &&
              afe_input_size(&d[0], 0, &w0, &h0) == 0 && afe_input_size(&d[0], 1, &w1, &h1) == 0 && w0 == 960 &&
              h0 == 1080 && w1 == 1280 && h1 == 720,
          "a 720P camera beside 1080P ones: slot 74.25 MHz, 0xC2 = 0x18 (input 2 whole), 960x1080 and 1280x720 "
          "(%u %02x %02x, %ux%u, %ux%u)", p1.slot_khz, fb.regs[0][1][0xC2], fb.regs[0][1][0xC3], w0, h0, w1, h1);
    CHECK(afe_set_input(&d[0], 2, AFE_FMT_CVI_720P30) == 0 && afe_set_input(&d[0], 3, AFE_FMT_AHD_1080P60) != 0 &&
              d[0].fmt[3] == AFE_FMT_AHD_1080P25,
          "CVI 720P30 taken too; 1080P60 refused with nothing changed");
    const char *full = afe_fmt_info(p.in)->name;
    CHECK(!strcmp(full, "1080P") && p.half &&
              afe_fmt_for(d[0].caps, full, 0, AFE_SIG_TVI, NULL) == AFE_FMT_TVI_1080P25 &&
              afe_fmt_for(d[0].caps, full, 0, AFE_SIG_CVI, NULL) == AFE_FMT_CVI_1080P25 &&
              afe_fmt_for(d[0].caps, full, 0, AFE_SIG_AHD, NULL) == AFE_FMT_AHD_1080P25 &&
              afe_fmt_info(afe_fmt_for(d[0].caps, full, 0, AFE_SIG_CVBS, NULL))->signal != AFE_SIG_CVBS,
          "8x1080N: its inputs AHD, TVI or CVI 1080P25, not CVBS (class %s)", full);
    afe_port_cfg_t pc = { .mux = 4, .in = { 0, 1, 2, 3 }, .half = 1, .delay = -1 };
    afe_fmt_t ahd[4] = { AFE_FMT_AHD_1080P25, AFE_FMT_AHD_1080P25, AFE_FMT_AHD_1080P25, AFE_FMT_AHD_1080P25 };
    afe_fmt_t mixed[4] = { AFE_FMT_AHD_1080P25, AFE_FMT_CVI_1080P25, AFE_FMT_TVI_1080P25, AFE_FMT_AHD_1080P25 };
    memcpy(d[0].fmt, ahd, sizeof ahd);
    int r_ahd = afe_port_rate_khz(&d[0], &pc);
    memcpy(d[0].fmt, mixed, sizeof mixed);
    int r_mix = afe_port_rate_khz(&d[0], &pc);
    CHECK(r_ahd == (int)p.rate_khz && r_mix == r_ahd,
          "AHD, CVI and TVI 1080N 4-mux on one port: the plan's rate (%d, all AHD %d, plan %u)", r_mix, r_ahd, p.rate_khz);
    /* Every one of the eight inputs, always: 960H, 720N and D1 at 25 fps;
     * 1080N past the Hi3520DV300's encoder (8x960H at 30 fps) capped to 15
     * fps, as its Sofia runs 8x1080N; never a 4-input row. */
    test_budget(d, n, HI3521A_MODEL_HI3520DV300, 256, "AHB7004T-MH-V2, two NVP6134", "8x960h", "4x1080n");
    test_budget(d, n, HI3521A_MODEL_HI3520DV300, 256, "AHB7004T-MH-V2, two NVP6134", "8x1080n", "4x960h");
    /* With IP cameras beside them (the stock HVR firmware's 8+8) and IP only. */
    test_budget(d, n, HI3521A_MODEL_HI3520DV300, 256, "AHB7004T-MH-V2, two NVP6134", "8x960h+8xip1080p", "8xip1080p");
    test_budget(d, n, HI3521A_MODEL_HI3520DV300, 256, "AHB7004T-MH-V2, two NVP6134", "16xip1080p", "4xip1080p");
    hal_mode_budget_t b;
    hi3521a_budget(&b, HI3521A_MODEL_HI3520DV300, d, n);
    chmode_row_t r = { 8, HAL_FMT_1080N, 0, HAL_FMT_NONE };
    CHECK(chmode_analog_fps(&b, &r) == 15, "AHB7004T-MH-V2: 8x1080N at %u fps", chmode_analog_fps(&b, &r));
    for (hal_fmt_t f = HAL_FMT_D1; f <= HAL_FMT_960H; ++f) {
        r.afmt = f;
        if (b.analog_fmts & HAL_FMT_BIT(f))
            CHECK(chmode_analog_fps(&b, &r) == 25, "AHB7004T-MH-V2: 8x%s at %u fps", chmode_fmt_name(f),
                  chmode_analog_fps(&b, &r));
    }
    chmode_row_t rows[CHMODE_ROWS_MAX];
    int nr = chmode_catalogue(&b, 256, 64, rows, CHMODE_ROWS_MAX), short_rows = 0;
    for (int i = 0; i < nr; ++i) short_rows += rows[i].analog ? rows[i].analog != 8 : rows[i].ip < 8;
    CHECK(nr > 0 && !short_rows, "AHB7004T-MH-V2: %d rows, none of fewer than 8 channels (%d)", nr, short_rows);
    /* The pipeline encodes at the cap the Mode offered. */
    afe_plan_t q;
    hi3521a_vi_t v;
    CHECK(afe_plan_ex(d, n, "1080N", 8, 0, AFE_SIG_NONE, HI3521A_PORT_KHZ, HI3521A_PORT_KHZ_DUAL,
                      hi3521a_ports(HI3521A_MODEL_HI3520DV300), &q) == 0 &&
              hi3521a_vi(&q, HI3521A_MODEL_HI3520DV300, &v) == 0 &&
              hi3521a_enc_fps(&v, HI3521A_MODEL_HI3520DV300) == 15,
          "8x1080N encoded at %u", hi3521a_enc_fps(&v, HI3521A_MODEL_HI3520DV300));
}

int main(void)
{
    afe_dev_t one[AFE_MAX_CHIPS], two[AFE_MAX_CHIPS];
    CHECK(board(1, one) == 1, "an NVP6134 at 0x30");
    CHECK(board(2, two) == 2 && two[1].caps->inputs == 4, "two NVP6134, eight inputs");
    test_vi(two, 2);
    test_pools(one);
    test_enc(two);
    test_budget(two, 2, HI3521A_MODEL_HI3521A, 256, "two NVP6134", "8x720p", "8x1080p");
    /* Four 1080P on a chip's two ports: 2-mux at 297 MHz, VI on both
     * edges (SAMPLE_VI_MODE_8_1080P's way). */
    test_budget(one, 1, HI3521A_MODEL_HI3521A, 256, "one NVP6134", "4x1080p", NULL);
    test_budget(one, 1, HI3521A_MODEL_HI3520DV300, 256, "one NVP6134", "4x720p", "2x1080p");
    /* The Hi3520DV300's encoder takes 2x1080P but not four: 2x1080P stays. */
    test_budget(one, 1, HI3521A_MODEL_HI3520DV300, 256, "one NVP6134", "4x1080p", "2x720p");
    test_budget(one, 1, HI3521A_MODEL_HI3520DV300, 128, "one NVP6134", "4x960h", "4x1080p");
    test_budget(NULL, 0, HI3521A_MODEL_HI3521A, 256, "NVR", "8xip", NULL);
    test_nvp6124();
    test_nvp6114a();
    test_ahb7004t();
    /* Sub-streams decoded in the grid, one main stream (hal_mode.h): the
     * HAL's sixteen channels fit a 128 MB NVR. */
    test_budget(NULL, 0, HI3521A_MODEL_HI3520DV300, 128, "NVR", "16xip", NULL);
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
