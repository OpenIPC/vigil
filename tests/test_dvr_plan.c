/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_dvr_plan.c — a recorder mode's analog part, from the Mode's row to
 * the SoC, on the host: the AFE's choice of input format for a class
 * (afe_fmt_for) and of multiplexing (afe_plan), the cameras' votes for 25
 * or 30 fps and the signal (afe_plan_vote), and hi3520dv200's numbers
 * (hi_dvr_plan.c): VI's devices and channels, the common pools, the media
 * memory, the Mode's budgets with an NVP6134 or an NVP6114 board, and
 * every row the catalogue offers fitting the memory the split gives it.
 * The chips answer on a fake I2C bus with their IDs only. */
#include <stdio.h>
#include <string.h>

#include "afe_plan.h"
#include "chmode.h"
#include "hi_dvr_plan.h"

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

/* One chip at 0x30: its DEV_ID in bank `id_bank`. */
static int board(int id_bank, uint8_t id, afe_dev_t *devs)
{
    memset(&fb, 0, sizeof fb);
    fb.present[0] = 1;
    fb.regs[0][id_bank][0xF4] = id;
    return afe_probe(&bus, devs, AFE_MAX_CHIPS);
}

/* ---- the format for a class --------------------------------------------------------- */

static void test_fmt_for(const afe_dev_t *d6134, const afe_dev_t *d6114)
{
    const afe_caps_t *c = d6134->caps, *c14 = d6114->caps;
    int half = -1;
    CHECK(afe_fmt_for(c, "720P", 0, AFE_SIG_NONE, &half) == AFE_FMT_AHD_720P25 && half == 0, "720P: AHD 720P25");
    CHECK(afe_fmt_for(c, "720P", 1, AFE_SIG_NONE, NULL) == AFE_FMT_AHD_720P30, "720P at 30: AHD 720P30");
    CHECK(afe_fmt_for(c, "720P", 0, AFE_SIG_TVI, NULL) == AFE_FMT_TVI_720P25, "720P, TVI asked: TVI 720P25");
    CHECK(afe_fmt_for(c, "1080P", 1, AFE_SIG_CVI, NULL) == AFE_FMT_CVI_1080P30, "1080P CVI at 30");
    CHECK(afe_fmt_for(c, "1080N", 0, AFE_SIG_NONE, &half) == AFE_FMT_AHD_1080P25 && half == 1,
          "1080N: AHD 1080P25 inputs on a half-width port");
    CHECK(afe_fmt_for(c, "720N", 1, AFE_SIG_NONE, &half) == AFE_FMT_AHD_720P30 && half == 1, "720N at 30");
    CHECK(afe_fmt_for(c, "960H", 0, AFE_SIG_NONE, NULL) == AFE_FMT_CVBS_PAL_960H, "960H: CVBS PAL 960H");
    CHECK(afe_fmt_for(c, "960H", 1, AFE_SIG_NONE, NULL) == AFE_FMT_CVBS_NTSC_960H, "960H at 30: NTSC");
    CHECK(afe_fmt_for(c, "D1", 0, AFE_SIG_NONE, NULL) == AFE_FMT_CVBS_PAL_D1, "D1: CVBS PAL D1");
    CHECK(afe_fmt_for(c, "3MP", 0, AFE_SIG_NONE, NULL) == AFE_FMT_NONE, "3MP: 18 fps is neither family");
    CHECK(afe_fmt_for(c, "8MP", 0, AFE_SIG_NONE, NULL) == AFE_FMT_NONE, "8MP: not an NVP6134C's");
    CHECK(afe_fmt_for(c14, "720P", 0, AFE_SIG_TVI, NULL) == AFE_FMT_AHD_720P25, "NVP6114, TVI asked: AHD");
    CHECK(afe_fmt_for(c14, "1080P", 0, AFE_SIG_NONE, NULL) == AFE_FMT_NONE, "NVP6114: no 1080P");
    CHECK(afe_fmt_for(c14, "1080N", 0, AFE_SIG_NONE, NULL) == AFE_FMT_NONE, "NVP6114: no X-format, no 1080N");
}

/* ---- the multiplexing --------------------------------------------------------------- */

static void test_plan(const afe_dev_t *d)
{
    afe_plan_t p;
    CHECK(afe_plan(d, 1, "720P", 4, 0, AFE_SIG_NONE, HI_DVR_PORT_KHZ, HI_DVR_VI_DEVS, &p) == 0 && p.mux == 2 &&
              p.nport == 2 && p.rate_khz == 148500 && p.in == AFE_FMT_AHD_720P25 && p.pic == p.in &&
              p.port[0].in[0] == 0 && p.port[0].in[1] == 1 && p.port[1].in[0] == 2 && p.port[1].in[1] == 3,
          "4x720P: 2-mux on two ports at 148.5 MHz, inputs 1,2 and 3,4 (as the board ran)");
    CHECK(afe_plan(d, 1, "720P", 2, 0, AFE_SIG_NONE, HI_DVR_PORT_KHZ, HI_DVR_VI_DEVS, &p) == 0 && p.mux == 1 &&
              p.nport == 2 && p.rate_khz == 74250, "2x720P: one input a port at 74.25 MHz");
    CHECK(afe_plan(d, 1, "1080P", 2, 0, AFE_SIG_NONE, HI_DVR_PORT_KHZ, HI_DVR_VI_DEVS, &p) == 0 && p.mux == 1 &&
              p.rate_khz == 148500, "2x1080P: 1-mux at 148.5 MHz");
    CHECK(afe_plan(d, 1, "1080P", 4, 0, AFE_SIG_NONE, HI_DVR_PORT_KHZ, HI_DVR_VI_DEVS, &p) == AFE_ECOMBO,
          "4x1080P: 2-mux would need 297 MHz, more than a VI port takes");
    CHECK(afe_plan(d, 1, "1080P", 4, 0, AFE_SIG_NONE, 0, 0, &p) == 0 && p.mux == 2 && p.rate_khz == 297000,
          "... which the chip itself runs on both edges");
    CHECK(afe_plan(d, 1, "1080N", 4, 0, AFE_SIG_NONE, HI_DVR_PORT_KHZ, HI_DVR_VI_DEVS, &p) == 0 && p.mux == 2 &&
              p.half && p.pic == AFE_FMT_AHD_1080N25 && p.rate_khz == 148500, "4x1080N: 2-mux X-format at 148.5");
    CHECK(afe_plan(d, 1, "960H", 4, 0, AFE_SIG_NONE, HI_DVR_PORT_KHZ, HI_DVR_VI_DEVS, &p) == 0 && p.mux == 2 &&
              p.rate_khz == 74250 && p.in == AFE_FMT_CVBS_PAL_960H, "4x960H: 2-mux (two ports), 74.25 MHz");
    CHECK(afe_plan(d, 1, "960H", 4, 0, AFE_SIG_NONE, HI_DVR_PORT_KHZ, 1, &p) == 0 && p.mux == 4 && p.nport == 1,
          "4x960H on one capture port: 4-mux");
    CHECK(afe_plan(d, 1, "720P", 5, 0, AFE_SIG_NONE, 0, 0, &p) == AFE_EINVAL, "5 inputs of 4: refused");
    CHECK(afe_plan(d, 1, "5MP", 4, 0, AFE_SIG_NONE, 0, 0, &p) == AFE_EUNSUP, "5MP (12.5 fps): no class format");
}

static void test_vote(void)
{
    int r30 = 0, sig = AFE_SIG_NONE;
    afe_fmt_t seen[4] = { AFE_FMT_AHD_720P30, AFE_FMT_NONE, AFE_FMT_AHD_720P30, AFE_FMT_AHD_720P25 };
    CHECK(afe_plan_vote(seen, 4, "720P", &r30, &sig) == 3 && r30 == 1 && sig == AFE_SIG_AHD,
          "two 720P30 cameras and a 720P25: 30 fps, AHD");
    afe_fmt_t fhd[2] = { AFE_FMT_TVI_1080P25, AFE_FMT_CVBS_PAL_960H };
    r30 = 1;
    sig = AFE_SIG_NONE;
    CHECK(afe_plan_vote(fhd, 2, "1080N", &r30, &sig) == 1 && r30 == 0 && sig == AFE_SIG_TVI,
          "1080N: a TVI 1080P25 camera counts, the 960H one does not");
    afe_fmt_t none[2] = { AFE_FMT_NONE, AFE_FMT_CVBS_NTSC_D1 };
    r30 = 0;
    sig = AFE_SIG_AHD;
    CHECK(afe_plan_vote(none, 2, "720P", &r30, &sig) == 0 && r30 == 0 && sig == AFE_SIG_AHD,
          "no camera of the class: left as they were");
    CHECK(afe_plan_vote(none, 2, "D1", &r30, &sig) == 1 && r30 == 1 && sig == AFE_SIG_CVBS, "an NTSC D1 camera");
}

/* ---- hi3520dv200 ------------------------------------------------------------------- */

static void test_vi(const afe_dev_t *d)
{
    afe_plan_t p;
    hi_dvr_vi_t vi;
    afe_plan(d, 1, "720P", 4, 0, AFE_SIG_NONE, HI_DVR_PORT_KHZ, HI_DVR_VI_DEVS, &p);
    CHECK(hi_dvr_vi(&p, &vi) == 0 && vi.n == 4 && vi.mux == 2 && vi.hd && !vi.interlaced && vi.w == 1280 &&
              vi.h == 720 && vi.sub_w == 640 && vi.sub_h == 360 && vi.fps == 25 && vi.devs == 3,
          "4x720P: VI 2-mux in 720P mode, 1280x720, sub 640x360");
    CHECK(vi.in[0].chn == 0 && vi.in[1].chn == 2 && vi.in[2].chn == 4 && vi.in[3].chn == 6 && vi.in[1].way == 1 &&
              vi.in[2].dev == 1 && vi.in[3].way == 1,
          "channels 0/2 on device 0, 4/6 on device 1 (SAMPLE_VI_MODE_4_720P)");
    CHECK(hi_dvr_jpeg_buf(vi.w, vi.h) >= 1280 * 720, "the JPEG channel's buffer: jpege.ko's minimum, w x h");
    afe_plan(d, 1, "1080P", 2, 1, AFE_SIG_NONE, HI_DVR_PORT_KHZ, HI_DVR_VI_DEVS, &p);
    CHECK(hi_dvr_vi(&p, &vi) == 0 && vi.mux == 1 && vi.in[0].chn == 0 && vi.in[1].chn == 4 && vi.in[1].dev == 1 &&
              vi.w == 1920 && vi.sub_w == 960 && vi.sub_h == 540 && vi.fps == 30,
          "2x1080P30: channels 0 and 4, sub 960x540");
    afe_plan(d, 1, "960H", 4, 0, AFE_SIG_NONE, HI_DVR_PORT_KHZ, HI_DVR_VI_DEVS, &p);
    CHECK(hi_dvr_vi(&p, &vi) == 0 && !vi.hd && vi.interlaced && vi.w == 960 && vi.h == 576 && vi.sub_w == 480 &&
              vi.sub_h == 288, "4x960H: D1 mode, interlaced, 960x576, sub 480x288");
    afe_plan(d, 1, "960H", 4, 0, AFE_SIG_NONE, HI_DVR_PORT_KHZ, 1, &p);
    CHECK(hi_dvr_vi(&p, &vi) == 0 && vi.mux == 4 && vi.in[3].chn == 3 && vi.in[3].way == 3, "4-mux: channels 0-3");
    afe_plan(d, 1, "1080P", 4, 0, AFE_SIG_NONE, 0, 0, &p);
    p.nport = 3;
    CHECK(hi_dvr_vi(&p, &vi) < 0, "three ports: VI has two");
}

static uint64_t pools_bytes(const hi_dvr_pool_t *p, int n)
{
    uint64_t b = 0;
    for (int i = 0; i < n; ++i) b += (uint64_t)p[i].size * p[i].count;
    return b;
}

static void test_pools(const afe_dev_t *d)
{
    hi_dvr_pool_t p[HI_DVR_POOLS];
    int n = hi_dvr_pools(NULL, 4, p);
    CHECK(n == 1 && p[0].size == 784 && p[0].count == 6 * HI_DVR_MAX_CH,
          "an NVR of four: the histograms only (the decoders' VPSS takes no common block)");
    CHECK(hi_dvr_pools(NULL, 0, p) == 1, "no mode told: the same");
    afe_plan_t ap;
    hi_dvr_vi_t vi;
    afe_plan(d, 1, "720P", 4, 0, AFE_SIG_NONE, HI_DVR_PORT_KHZ, HI_DVR_VI_DEVS, &ap);
    hi_dvr_vi(&ap, &vi);
    n = hi_dvr_pools(&vi, 0, p);
    CHECK(n == 3 && p[1].size == 1280 * 720 * 3 / 2 && p[1].count == 20 && p[2].size == 640 * 368 * 3 / 2 &&
              p[2].count == 8 && p[0].count == 6 * (HI_DVR_MAX_CH + 4),
          "4x720P: twenty 720p blocks (as it ran), two sub-stream ones an input");
    CHECK(hi_dvr_pools(&vi, 2, p) == 3, "4x720P + 2 IP: no pool more");
    afe_plan(d, 1, "D1", 4, 0, AFE_SIG_NONE, HI_DVR_PORT_KHZ, HI_DVR_VI_DEVS, &ap);
    hi_dvr_vi(&ap, &vi);
    n = hi_dvr_pools(&vi, 0, p);
    CHECK(p[1].size == hi_dvr_pic_bytes(960, 540) && p[1].count == 20,
          "4xD1: blocks of a 2x2 tile's size at least (%u), VPSS's tiles draw on them", p[1].size);
    uint64_t mmz = hi_dvr_mmz_bytes(&vi, 1, 0, 0, 0);
    CHECK(mmz > pools_bytes(p, n), "the media memory counts more than the pools (%llu KiB)",
          (unsigned long long)(mmz >> 10));
}

/* What vigild took of the MMZ on the Xiongmai DVR (/proc/media-mem's
 * "used" less the modules' 14096 KiB, 1080p output, every sub-stream
 * running, a snapshot taken), against what hi_dvr_mmz_bytes says, KiB
 * for KiB; the IP cameras H.264 1080p with one reference frame. */
static void test_mmz_measured(const afe_dev_t *d)
{
    static const struct {
        const char *cls;
        int n, ip;
        uint64_t kib, less;         /* measured; what the run did not allocate of the model */
    } runs[] = {
        { "720P", 4, 0, 83360 - 14096, 0 },
        { "960H", 4, 0, 61908 - 14096, 0 },
        { "D1", 4, 0, 56196 - 14096, 0 },
        { "720N", 4, 0, 55752 - 14096, 0 },
        { "720P", 2, 1, 69880 - 14096, 0 },
        { NULL, 0, 3, 70004 - 14096, 0 },             /* an NVR's three 1080p cameras */
    };
    for (unsigned i = 0; i < sizeof runs / sizeof runs[0]; ++i) {
        afe_plan_t p;
        hi_dvr_vi_t vi;
        if (runs[i].cls)
            CHECK(afe_plan(d, 1, runs[i].cls, runs[i].n, 0, AFE_SIG_NONE, HI_DVR_PORT_KHZ, HI_DVR_VI_DEVS, &p) == 0 &&
                      hi_dvr_vi(&p, &vi) == 0, "%dx%s: a plan", runs[i].n, runs[i].cls);
        uint64_t kib = (hi_dvr_mmz_bytes(runs[i].cls ? &vi : NULL, 1, runs[i].ip, 1920, 1080) >> 10) - runs[i].less;
        CHECK(kib == runs[i].kib, "%dx%s + %d IP: %llu KiB as measured (%llu)", runs[i].n,
              runs[i].cls ? runs[i].cls : "-", runs[i].ip, (unsigned long long)kib, (unsigned long long)runs[i].kib);
    }
    /* An NVR's four: three 1080p cameras and a 720p one (the decoder
     * opens no fourth at 1080p): 77040 KiB in use. */
    uint64_t one720 = hi_dvr_mmz_bytes(NULL, 1, 1, 1280, 720) - hi_dvr_mmz_bytes(NULL, 1, 0, 0, 0) - 736 * 1024;
    uint64_t four = (hi_dvr_mmz_bytes(NULL, 1, 3, 1920, 1080) + one720) >> 10;
    CHECK(four == 77040 - 14096, "3 x 1080p + 720p: %llu KiB as measured (%d)", (unsigned long long)four, 77040 - 14096);
    /* The mode's figure: the modules', vigild's and the margin. */
    hal_run_mode_t m = { 4, HAL_FMT_720P, 0, HAL_FMT_NONE, 1 };
    CHECK(hi_dvr_mmz_load_kb() == HI_DVR_MMZ_LOAD_KB && hi_dvr_mode_mmz_kb(&m) == 14096 + 69264 + 2048,
          "4x720P: %llu KiB", (unsigned long long)hi_dvr_mode_mmz_kb(&m));
    hi_dvr_mmz_load_set(14096 - 3240);              /* hifb without its layers 1 and 2 */
    CHECK(hi_dvr_mode_mmz_kb(&m) == 14096 - 3240 + 69264 + 2048, "the modules' as read at start");
    hi_dvr_mmz_load_set(0);
    CHECK(hi_dvr_mmz_load_kb() == 14096 - 3240, "0: kept");
    hi_dvr_mmz_load_set(HI_DVR_MMZ_LOAD_KB);
}

/* Every row the Mode offers with this board fits the media memory its
 * split gives it, and its analog part has a plan. */
static void test_budget(const afe_dev_t *d, int n, const char *board, unsigned want_fmts, unsigned not_fmts)
{
    hal_mode_budget_t b;
    hi_dvr_budget(&b, d, n);
    CHECK((b.analog_fmts & want_fmts) == want_fmts && !(b.analog_fmts & not_fmts) && b.analog_inputs == (n ? 4 : 0) &&
              b.mixed == (n ? 1 : 0), "%s: formats 0x%x, %d inputs", board, b.analog_fmts, b.analog_inputs);
    chmode_row_t rows[CHMODE_ROWS_MAX];
    int nr = chmode_catalogue(&b, 128, 64, rows, CHMODE_ROWS_MAX);
    int fits = 0, has_4x720 = 0, hybrid = 0;
    for (int i = 0; i < nr; ++i) {
        char id[CHMODE_ID_MAX];
        chmode_row_id(&rows[i], id, sizeof id);
        unsigned mmz = 0, os = 0;
        chmode_split(&b, &rows[i], 128, &mmz, &os);
        hi_dvr_vi_t vi = { 0 };
        int ok = 1;
        if (rows[i].analog) {
            afe_plan_t p;
            ok = afe_plan(d, n, hi_dvr_class(rows[i].afmt), rows[i].analog, 0, AFE_SIG_NONE, HI_DVR_PORT_KHZ,
                          HI_DVR_VI_DEVS, &p) == 0 && hi_dvr_vi(&p, &vi) == 0;
        }
        /* What vigild allocates for the plan's pictures, the modules' and
         * the margin, in whole MB: the split, not a MB more. */
        uint64_t need = hi_dvr_mode_bytes(rows[i].analog ? &vi : NULL, rows[i].ip, 1920, 1080);
        uint64_t kib = HI_DVR_MMZ_LOAD_KB + (need + 1023) / 1024 + HI_DVR_MMZ_MARGIN_KB;
        printf("     %-24s mmz %3u MB, Linux %3u MB, vigild's %5.1f MB%s\n", id, mmz, os, need / 1048576.0,
               chmode_verified(&b, &rows[i]) ? " (verified)" : "");
        ok = ok && mmz == (kib + 1023) / 1024 && os == 128 - mmz && os >= HI_DVR_OS_MIN_MB;
        fits += ok;
        if (!ok) CHECK(0, "%s %s: a plan, and %llu KiB in %u MB of MMZ", board, id, (unsigned long long)kib, mmz);
        if (!strcmp(id, "4x720p")) has_4x720 = mmz == 84 && os == 44 && chmode_verified(&b, &rows[i]);
        hybrid += rows[i].analog && rows[i].ip;
    }
    CHECK(fits == nr && nr > 0, "%s: %d rows, each fits", board, nr);
    if (n) CHECK(has_4x720 && hybrid > 0, "%s: 4x720P in 84 MB of MMZ (osmem 44); %d hybrid rows", board, hybrid);
}

/* Cameras at 30 fps pick a class's 30 fps variant; the encoders take
 * the inputs at a rate that keeps every row within the budget the Mode
 * offered it on (costed at 25 fps): 4x720P30 at 25, 2x720P30 at 30. */
static void test_enc_fps(afe_dev_t *d)
{
    for (int f = 1; f < HAL_FMT_N; ++f) {
        const char *cls = hi_dvr_class((hal_fmt_t)f);
        for (int n = 2; cls && n <= 4; n += 2) {
            afe_plan_t p;
            hi_dvr_vi_t vi;
            if (afe_plan(d, 1, cls, n, 1, AFE_SIG_NONE, HI_DVR_PORT_KHZ, HI_DVR_VI_DEVS, &p) || hi_dvr_vi(&p, &vi)) continue;
            unsigned fps = hi_dvr_enc_fps(&vi);
            uint64_t px = (uint64_t)vi.n * vi.w * vi.h * fps * 5 / 4;
            CHECK(px <= HI_DVR_ENC_PX_S && (fps == vi.fps || fps == 25), "%dx%s at %u fps of %u: %llu px/s", n, cls, fps,
                  vi.fps, (unsigned long long)px);
            if (f == HAL_FMT_720P)
                CHECK(vi.fps == 30 && fps == (n == 4 ? 25u : 30u), "%dx720P30: encoded at %u", n, fps);
        }
    }
}

/* An NVR's eight cameras: the grid's sub-streams and one main stream.
 * Costed at its main stream each, eight took 148 MiB of the MMZ; on a
 * board (an NVR3520D, Hi3520D V100, four cameras with 800x448
 * sub-streams) the four decoders took 22576 KiB, the model 22320. Up to
 * four, and beside analog inputs, every camera keeps its main stream's
 * cost. */
static void test_nvr_eight(const afe_dev_t *d)
{
    hal_mode_budget_t b;
    hi_dvr_budget(&b, NULL, 0);
    CHECK(b.ip_max == 8 && b.channels_max == 8, "NVR: %d IP cameras, %d channels", b.ip_max, b.channels_max);
    uint64_t one = hi_dvr_mode_bytes(NULL, 1, 1920, 1080), eight = hi_dvr_mode_bytes(NULL, 8, 1920, 1080);
    uint64_t sub = hi_dvr_mmz_bytes(NULL, 0, 2, HAL_SUB_W, HAL_SUB_H) - hi_dvr_mmz_bytes(NULL, 0, 1, HAL_SUB_W, HAL_SUB_H);
    CHECK(one == hi_dvr_mmz_bytes(NULL, 1, 1, 1920, 1080) && eight == one + 7 * sub,
          "8 IP: one 1080p main stream and seven sub-streams, %llu KiB", (unsigned long long)(eight >> 10));
    for (int ip = 2; ip <= HI_DVR_IP_MAIN; ++ip)
        CHECK(hi_dvr_mode_bytes(NULL, ip, 1920, 1080) == hi_dvr_mmz_bytes(NULL, 1, ip, 1920, 1080),
              "%d IP: main streams", ip);
    CHECK(hi_dvr_mode_bytes(NULL, HI_DVR_IP_MAIN + 1, 1920, 1080) == one + HI_DVR_IP_MAIN * sub,
          "%d IP: one main stream, the others' sub-streams", HI_DVR_IP_MAIN + 1);
    afe_plan_t p;
    hi_dvr_vi_t vi;
    CHECK(afe_plan(d, 1, "960H", 4, 0, AFE_SIG_NONE, HI_DVR_PORT_KHZ, HI_DVR_VI_DEVS, &p) == 0 && hi_dvr_vi(&p, &vi) == 0 &&
              hi_dvr_mode_bytes(&vi, 8, 1920, 1080) == hi_dvr_mmz_bytes(&vi, 1, 8, 1920, 1080),
          "analog inputs and IP cameras: main streams");
    uint64_t four = hi_dvr_mmz_bytes(NULL, 1, 4, 800, 448) >> 10;
    CHECK(four > 22576 * 97 / 100 && four < 22576 * 103 / 100, "4 x 800x448: %llu KiB, measured 22576",
          (unsigned long long)four);
}

int main(void)
{
    afe_dev_t d6134[AFE_MAX_CHIPS], d6114[AFE_MAX_CHIPS];
    CHECK(board(0, 0x90, d6134) == 1 && d6134[0].caps->inputs == 4, "an NVP6134 at 0x30");
    CHECK(board(1, 0x83, d6114) == 1 && d6114[0].caps->inputs == 4, "an NVP6114 at 0x30");
    test_fmt_for(d6134, d6114);
    test_plan(d6134);
    test_vote();
    test_vi(d6134);
    test_pools(d6134);
    test_mmz_measured(d6134);
    test_enc_fps(d6134);
    unsigned hd = HAL_FMT_BIT(HAL_FMT_720P), x = HAL_FMT_BIT(HAL_FMT_720N) | HAL_FMT_BIT(HAL_FMT_1080N);
    unsigned sd = HAL_FMT_BIT(HAL_FMT_D1) | HAL_FMT_BIT(HAL_FMT_960H), big = HAL_FMT_BIT(HAL_FMT_3M) |
                  HAL_FMT_BIT(HAL_FMT_4M) | HAL_FMT_BIT(HAL_FMT_5M);
    /* 1080P plans for half the inputs only (two ports): not offered. */
    test_budget(d6134, 1, "NVP6134 board", sd | hd | x, HAL_FMT_BIT(HAL_FMT_1080P) | big);
    test_budget(d6114, 1, "NVP6114 board", HAL_FMT_BIT(HAL_FMT_960H) | hd, x | HAL_FMT_BIT(HAL_FMT_1080P) | big);
    test_budget(NULL, 0, "NVR", 0, ~0u);
    test_nvr_eight(d6134);
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
