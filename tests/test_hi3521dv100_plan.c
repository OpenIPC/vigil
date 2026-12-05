/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_hi3521dv100_plan.c — Hi3521DV100 / Hi3520DV400's numbers (hi3521dv100_plan.c) on
 * the host: VI's devices, channels and ways for the AFE's plans, the
 * common pools, the Mode's budgets with one or two NVP6134 chips (four or
 * eight inputs) or none, for both models, and every row the catalogue
 * offers fitting the memory the split gives it. The chips answer on a
 * fake I2C bus with their IDs only. */
#include <stdio.h>
#include <string.h>

#include "afe_plan.h"
#include "chmode.h"
#include "hi3521dv100_plan.h"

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
    if (k >= 0 && k <= 3 && fb.present[k] && reg == 0xFF) fb.bank[k] = val;
    return 0;
}

static void f_sleep(void *ctx, unsigned ms) { (void)ctx; (void)ms; }

static const afe_i2c_ops_t ops = { f_read, f_write, NULL, f_sleep };
static afe_bus_t bus = { &ops, NULL };

/* `chips` NVP6134 at 0x30 onwards (DEV_ID 0x90 in bank 0). */
static int board(int chips, afe_dev_t *devs)
{
    memset(&fb, 0, sizeof fb);
    for (int k = 0; k < chips; ++k) {
        fb.present[k] = 1;
        fb.regs[k][0][0xF4] = 0x90;
    }
    return afe_probe(&bus, devs, AFE_MAX_CHIPS);
}

static const char *model_name(hi3521dv100_model_t m) { return m == HI3521DV100_MODEL_HI3520DV400 ? "Hi3520DV400" : "Hi3521DV100"; }

/* ---- VI ------------------------------------------------------------------------------ */

static void test_vi(const afe_dev_t *d, int n)
{
    afe_plan_t p;
    hi3521dv100_vi_t vi;
    /* 8x720P on the Hi3521DV100: four ports, two inputs each, channels 4k
     * and 4k+1, each bound to its device and way. */
    int ok = afe_plan(d, n, "720P", 8, 0, AFE_SIG_NONE, HI3521DV100_PORT_KHZ, 4, &p) == 0 &&
             hi3521dv100_vi(&p, HI3521DV100_MODEL_HI3521DV100, &vi) == 0;
    CHECK(ok && vi.n == 8 && vi.mux == 2 && vi.devs == 0xF && vi.in[1].chn == 1 && vi.in[1].way == 1 &&
              vi.in[7].dev == 3 && vi.in[7].chn == 13 && vi.w == 1280 && vi.sub_w == 640,
          "8x720P: 2-mux on four devices, input 2 on channel %d way %d, input 8 on device %d channel %d",
          vi.in[1].chn, vi.in[1].way, vi.in[7].dev, vi.in[7].chn);
    /* The bus bytes of SAMPLE_COMM_VI_SetMask: by the device's parity. */
    CHECK(hi3521dv100_vi_mask(0) == 0xFF000000u && hi3521dv100_vi_mask(1) == 0x00FF0000u &&
              hi3521dv100_vi_mask(2) == 0xFF000000u && hi3521dv100_vi_mask(3) == 0x00FF0000u,
          "VI masks 0x%08x 0x%08x 0x%08x 0x%08x", hi3521dv100_vi_mask(0), hi3521dv100_vi_mask(1),
          hi3521dv100_vi_mask(2), hi3521dv100_vi_mask(3));
    /* The same plan does not fit the Hi3520DV400's two ports. */
    CHECK(hi3521dv100_vi(&p, HI3521DV100_MODEL_HI3520DV400, &vi) < 0, "8x720P on four ports: not a Hi3520DV400's");
    /* 1080P: one input a port, channels 0, 4 (SAMPLE_VI_MODE_4_1080P's
     * 0, 4, 8, 12); an NVP6134's two ports carry two of its inputs. */
    ok = afe_plan(d, 1, "1080P", 2, 0, AFE_SIG_NONE, HI3521DV100_PORT_KHZ, 4, &p) == 0 &&
         hi3521dv100_vi(&p, HI3521DV100_MODEL_HI3521DV100, &vi) == 0;
    CHECK(ok && vi.mux == 1 && vi.in[1].chn == 4 && vi.in[1].dev == 1 && vi.in[1].way == 0 && !vi.interlaced,
          "2x1080P: 1-mux, input 2 on device %d channel %d", vi.in[1].dev, vi.in[1].chn);
    CHECK(afe_plan(d, 1, "1080P", 4, 0, AFE_SIG_NONE, HI3521DV100_PORT_KHZ, 4, &p) != 0,
          "4x1080P: no plan on one NVP6134's two ports");
    /* CVBS is interlaced. */
    ok = afe_plan(d, n, "960H", 4, 0, AFE_SIG_NONE, HI3521DV100_PORT_KHZ, 2, &p) == 0 &&
         hi3521dv100_vi(&p, HI3521DV100_MODEL_HI3520DV400, &vi) == 0;
    CHECK(ok && vi.interlaced && vi.w == 960, "4x960H on a Hi3520DV400: interlaced %ux%u", vi.w, vi.h);
}

static void test_pools(const afe_dev_t *d)
{
    afe_plan_t p;
    hi3521dv100_vi_t vi;
    hi3521dv100_pool_t pools[HI3521DV100_POOLS];
    afe_plan(d, 1, "720P", 4, 0, AFE_SIG_NONE, HI3521DV100_PORT_KHZ, 2, &p);
    hi3521dv100_vi(&p, HI3521DV100_MODEL_HI3520DV400, &vi);
    int n = hi3521dv100_pools(&vi, 1, pools);
    CHECK(n == 2 && pools[0].size == hi3521dv100_pic_bytes(1280, 720) && pools[0].count == 24 &&
              pools[1].size == hi3521dv100_pic_bytes(640, 360) && pools[1].count == 8,
          "4x720P with sub-streams: %u x %u, %u x %u", pools[0].count, pools[0].size, pools[1].count, pools[1].size);
    CHECK(hi3521dv100_pools(&vi, 0, pools) == 1, "no sub-stream pool without sub-streams");
    CHECK(hi3521dv100_pools(NULL, 1, pools) == 0, "an NVR: no analog pools");
    /* A D1 input's blocks are at least a 2x2 tile at 1080p. */
    afe_plan(d, 1, "D1", 4, 0, AFE_SIG_NONE, HI3521DV100_PORT_KHZ, 2, &p);
    hi3521dv100_vi(&p, HI3521DV100_MODEL_HI3520DV400, &vi);
    hi3521dv100_pools(&vi, 0, pools);
    CHECK(pools[0].size == hi3521dv100_pic_bytes(960, 540), "D1: blocks of a 960x540 tile (%u)", pools[0].size);
}

/* ---- budgets and the catalogue -------------------------------------------------------- */

static void test_budget(const afe_dev_t *d, int n, hi3521dv100_model_t model, unsigned mem, const char *board_name,
                        const char *want_row, const char *not_row)
{
    hal_mode_budget_t b;
    hi3521dv100_budget(&b, model, d, n);
    char what[96];
    snprintf(what, sizeof what, "%s, %s, %u MB", model_name(model), board_name, mem);
    int inputs = 0;
    for (int c = 0; c < n; ++c) inputs += d[c].caps->inputs;
    CHECK(b.analog_inputs == (inputs > HI3521DV100_IN_MAX ? HI3521DV100_IN_MAX : inputs) && b.mixed == (n ? 1 : 0) &&
              b.channels_max <= HI3521DV100_CH_MAX,
          "%s: formats 0x%x, %d inputs, %d channels", what, b.analog_fmts, b.analog_inputs, b.channels_max);
    chmode_row_t rows[CHMODE_ROWS_MAX];
    int nr = chmode_catalogue(&b, mem, 16, rows, CHMODE_ROWS_MAX);
    int fits = 0, want = 0, not_ = 0;
    for (int i = 0; i < nr; ++i) {
        char id[CHMODE_ID_MAX];
        chmode_row_id(&rows[i], id, sizeof id);
        unsigned mmz = 0, os = 0;
        chmode_split(&b, &rows[i], mem, &mmz, &os);
        hi3521dv100_vi_t vi = { 0 };
        int ok = 1;
        if (rows[i].analog) {
            afe_plan_t p;
            ok = afe_plan(d, n, hi3521dv100_class(rows[i].afmt), rows[i].analog, 0, AFE_SIG_NONE, HI3521DV100_PORT_KHZ,
                          hi3521dv100_ports(model), &p) == 0 &&
                 hi3521dv100_vi(&p, model, &vi) == 0;
        }
        unsigned ipw = rows[i].ipfmt ? chmode_fmt_w(rows[i].ipfmt) : 1920, iph = rows[i].ipfmt ? chmode_fmt_h(rows[i].ipfmt) : 1080;
        uint64_t need = hi3521dv100_mmz_bytes(rows[i].analog ? &vi : NULL, 1, rows[i].ip, ipw, iph);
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

/* The encoder's rates (estimates): 4x1080P at 25 fps (with quarter
 * sub-streams) fits the Hi3521DV100's, not the Hi3520DV400's; cameras at
 * 30 fps over the budget are encoded at 25 (8x720P30 on the Hi3521DV100,
 * 4x720P30 on the Hi3520DV400), those within it at 30 (2x720P30). */
static void test_enc(const afe_dev_t *d)
{
    uint64_t px = 4ull * 1920 * 1080 * 25 * 5 / 4;
    CHECK(px <= hi3521dv100_enc_px_s(HI3521DV100_MODEL_HI3521DV100) && px > hi3521dv100_enc_px_s(HI3521DV100_MODEL_HI3520DV400),
          "4x1080P25: %llu px/s, Hi3521DV100 %llu, Hi3520DV400 %llu", (unsigned long long)px,
          (unsigned long long)hi3521dv100_enc_px_s(HI3521DV100_MODEL_HI3521DV100),
          (unsigned long long)hi3521dv100_enc_px_s(HI3521DV100_MODEL_HI3520DV400));
    afe_plan_t p;
    hi3521dv100_vi_t vi;
    afe_plan(d, 2, "720P", 8, 1, AFE_SIG_NONE, HI3521DV100_PORT_KHZ, 4, &p);
    hi3521dv100_vi(&p, HI3521DV100_MODEL_HI3521DV100, &vi);
    CHECK(vi.fps == 30 && hi3521dv100_enc_fps(&vi, HI3521DV100_MODEL_HI3521DV100) == 25, "8x720P30 on a Hi3521DV100: encoded at %u",
          hi3521dv100_enc_fps(&vi, HI3521DV100_MODEL_HI3521DV100));
    afe_plan(d, 1, "720P", 4, 1, AFE_SIG_NONE, HI3521DV100_PORT_KHZ, 2, &p);
    hi3521dv100_vi(&p, HI3521DV100_MODEL_HI3520DV400, &vi);
    CHECK(hi3521dv100_enc_fps(&vi, HI3521DV100_MODEL_HI3520DV400) == 25, "4x720P30 on a Hi3520DV400: encoded at %u",
          hi3521dv100_enc_fps(&vi, HI3521DV100_MODEL_HI3520DV400));
    afe_plan(d, 1, "720P", 2, 1, AFE_SIG_NONE, HI3521DV100_PORT_KHZ, 2, &p);
    hi3521dv100_vi(&p, HI3521DV100_MODEL_HI3520DV400, &vi);
    CHECK(hi3521dv100_enc_fps(&vi, HI3521DV100_MODEL_HI3520DV400) == 30, "2x720P30 on a Hi3520DV400: encoded at %u",
          hi3521dv100_enc_fps(&vi, HI3521DV100_MODEL_HI3520DV400));
}

int main(void)
{
    afe_dev_t one[AFE_MAX_CHIPS], two[AFE_MAX_CHIPS];
    CHECK(board(1, one) == 1, "an NVP6134 at 0x30");
    CHECK(board(2, two) == 2 && two[1].caps->inputs == 4, "two NVP6134, eight inputs");
    test_vi(two, 2);
    test_pools(one);
    test_enc(two);
    test_budget(two, 2, HI3521DV100_MODEL_HI3521DV100, 256, "two NVP6134", "8x720p", "8x1080p");
    /* 1080P plans for two of one chip's four inputs only, and the encoder
     * would take four: no 1080P row (4x1080P would have no plan). */
    test_budget(one, 1, HI3521DV100_MODEL_HI3521DV100, 256, "one NVP6134", "4x1080n", "4x1080p");
    test_budget(one, 1, HI3521DV100_MODEL_HI3520DV400, 256, "one NVP6134", "4x720p", "4x1080p");
    /* The Hi3520DV400's encoder takes 2x1080P (or 4x1080N) but not four
     * 1080P: 2x1080P stays. */
    /* 1080P plans for two of the four inputs only (two ports): not offered. */
    test_budget(one, 1, HI3521DV100_MODEL_HI3520DV400, 256, "one NVP6134", "4x1080n", "2x1080p");
    test_budget(one, 1, HI3521DV100_MODEL_HI3520DV400, 128, "one NVP6134", "4x1080n", "4x1080p");
    test_budget(NULL, 0, HI3521DV100_MODEL_HI3521DV100, 256, "NVR", "8xip", NULL);
    /* Sub-streams decoded in the grid, one main stream (hal_mode.h). */
    test_budget(NULL, 0, HI3521DV100_MODEL_HI3520DV400, 128, "NVR", "8xip", NULL);
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
