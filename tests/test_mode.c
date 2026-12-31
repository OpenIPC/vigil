/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_mode.c — the recorder's Mode (chmode.h, config_mode.h): the rows
 * made-up platforms' budgets allow, the cameras a new mode moves and the
 * settings that follow them, the channels' numbers in the store, what each
 * kind of channel can do, and an older configuration's mode. */
#define _DEFAULT_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "analog.h"
#include "chmode.h"
#include "config.h"
#include "config_mode.h"
#include "hal_capture.h"
#include "nvr_budget.h"
#include "nvr_fixtures.h"
#include "rec_ids.h"
#include "rec_store.h"

static int g_fail, g_checks;
#define CHECK(cond, ...) do { ++g_checks; if (!(cond)) { ++g_fail; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

int hal_cap_start(int in, int ch, hal_cap_cb cb, void *user) { (void)in; (void)ch; (void)cb; (void)user; return -1; }
void hal_cap_stop(int in) { (void)in; }
int  hal_cap_sub_start(int in, hal_cap_cb cb, void *user) { (void)in; (void)cb; (void)user; return -1; }
void hal_cap_sub_stop(int in) { (void)in; }
int  hal_cap_force_idr(int in, int sub) { (void)in; (void)sub; return -1; }
void hal_cap_status(int in, hal_cap_status_t *st) { (void)in; *st = (hal_cap_status_t){ 0 }; }

#define FMT(f) HAL_FMT_BIT(HAL_FMT_##f)

/* A DVR on hi3520dv200 as its figures were first given (analog or IP,
 * not both; the media memory as a base and bytes per pixel, the linear
 * form a platform without its own figure uses). The board's exact
 * figures: k_measured, below. */
static const char *const k_v3520[] = { "4x720p", NULL };
static const hal_mode_budget_t k_hi3520dv200 = {
    .analog_inputs = 4, .analog_fmts = FMT(960H) | FMT(720P) | FMT(1080N) | FMT(1080P), .analog_fmt = HAL_FMT_720P,
    .ip_fmts = FMT(1080P), .mixed = 0, .ip_max = 4, .channels_max = 4,
    .enc_px_s = 4ull * 960 * 1080 * 25 * 5 / 4,
    .mem_mb = 128, .mmz_base_mb = 24, .mmz_analog_bpp = 9, .mmz_ip_bpp = 6, .mmz_step_mb = 16, .os_min_mb = 40,
    .split = 1, .verified = k_v3520,
};

/* The same SoC as Xiongmai sells it, hybrid: 4 inputs and IP cameras
 * together, eight channels on screen, two 1080P cameras decoded at once
 * (or four 720P), 256 MB. */
static const hal_mode_budget_t k_xm_hybrid = {
    .analog_inputs = 4, .analog_fmts = FMT(960H) | FMT(720P) | FMT(1080N) | FMT(1080P), .analog_fmt = HAL_FMT_720P,
    .ip_fmts = FMT(1080P) | FMT(4M) | FMT(5M), .mixed = 1, .ip_max = 8, .channels_max = 8,
    .enc_px_s = 4ull * 960 * 1080 * 25 * 5 / 4, .dec_px_s = 2ull * 1920 * 1080 * 25,
    .mem_mb = 256, .mmz_base_mb = 24, .mmz_analog_bpp = 9, .mmz_ip_bpp = 6, .mmz_step_mb = 16, .os_min_mb = 40,
    .split = 1,
};

/* hi3520dv200's media memory as measured on the Xiongmai DVR
 * (hi_dvr_mode_mmz_kb, test_dvr_plan): the modules' 14096 KiB, what
 * vigild allocates, the 2048 KiB margin. */
static uint64_t measured_kb(const hal_run_mode_t *m)
{
    /* The zero channel's stream at 720x400, as measured (1080 KiB). */
    if (m->analog == 4 && m->afmt == HAL_FMT_720P && !m->ip) return 14096 + 69264 + 2048 + (m->zero_w ? 1080 : 0);
    if (m->analog == 4 && m->afmt == HAL_FMT_960H && !m->ip) return 14096 + 47812 + 2048;
    if (m->analog == 2 && m->afmt == HAL_FMT_720P && m->ip == 1 && m->sub) return 71928;
    return 200 * 1024;                              /* the rest: more than the board has */
}

static const hal_mode_budget_t k_measured = {
    .analog_inputs = 4, .analog_fmts = FMT(960H) | FMT(720P), .analog_fmt = HAL_FMT_720P,
    .ip_fmts = FMT(1080P), .mixed = 1, .ip_max = 4, .channels_max = 8,
    .enc_px_s = 4ull * 960 * 1080 * 25 * 5 / 4,
    .mem_mb = 128, .mmz_kb = measured_kb, .os_min_mb = 40, .split = 1,
};

static const hal_mode_budget_t k_nvr16 = { .ip_max = 16, .channels_max = 16 };
static const hal_mode_budget_t k_nvr32 = { .ip_max = 32, .channels_max = 32 };

static int has_row(const chmode_row_t *rows, int n, const char *id)
{
    char x[CHMODE_ID_MAX];
    for (int i = 0; i < n; ++i) {
        chmode_row_id(&rows[i], x, sizeof x);
        if (!strcmp(x, id)) return 1;
    }
    return 0;
}

static void ids_of(const chmode_row_t *rows, int n, char *out, size_t cap)
{
    size_t k = 0;
    out[0] = 0;
    for (int i = 0; i < n && k < cap; ++i) {
        char x[CHMODE_ID_MAX];
        chmode_row_id(&rows[i], x, sizeof x);
        k += (size_t)snprintf(out + k, cap - k, "%s%s", i ? " " : "", x);
    }
}

/* The AHB8008R-LME-NVT's (nvt_cap_budget): eight inputs on 74.25 MHz
 * slots, 1080P and the N classes over 2M only at the cameras' reduced
 * rates; the encoder not counted. */
static const hal_mode_budget_t k_lme = {
    .analog_inputs = 8,
    .analog_fmts = FMT(720N) | FMT(960H) | FMT(720P) | FMT(1080N) | FMT(3MN) | FMT(4MN) | FMT(1080P) | FMT(5MN),
    .analog_fps = { [HAL_FMT_1080P] = 12, [HAL_FMT_3MN] = 18, [HAL_FMT_4MN] = 15, [HAL_FMT_5MN] = 12 },
    .analog_fmt = HAL_FMT_NONE, .mixed = 1, .ip_max = 32, .channels_max = 32,
};

static void test_reduced_classes(void)
{
    chmode_row_t r = { 8, HAL_FMT_1080P, 0, HAL_FMT_NONE };
    char label[64], id[CHMODE_ID_MAX], why[160];
    chmode_row_label(&k_lme, &r, label, sizeof label);
    CHECK(chmode_analog_fps(&k_lme, &r) == 12 && !strcmp(label, "8x1080P at 12 fps"), "8x1080P: %s", label);
    r.afmt = HAL_FMT_5MN;
    chmode_row_label(&k_lme, &r, label, sizeof label);
    chmode_row_id(&r, id, sizeof id);
    CHECK(!strcmp(label, "8x5M-N at 12 fps") && !strcmp(id, "8x5mn") && chmode_check(&k_lme, &r, 0, 36, why, sizeof why) == 0,
          "8x5M-N: %s, %s", label, id);
    r.afmt = HAL_FMT_1080N;
    chmode_row_label(&k_lme, &r, label, sizeof label);
    CHECK(chmode_analog_fps(&k_lme, &r) == 25 && !strcmp(label, "8x1080N"), "8x1080N at full rate: %s", label);
    r = (chmode_row_t){ 4, HAL_FMT_1080P, 0, HAL_FMT_NONE };
    CHECK(chmode_check(&k_lme, &r, 0, 36, why, sizeof why) < 0, "never fewer inputs for a larger class: %s", why);
    /* the NT98321's measured hybrid limits: 20 decoder sessions, the
     * scaler's ~450 Mpx/s with the analog live views beside the IP tiles;
     * analog-only rows never refused by them, every class still offered */
    hal_mode_budget_t hy = k_lme;
    hy.hy_slots = 20;
    hy.hy_scl_px_s = 450000000ull;
    r = (chmode_row_t){ 8, HAL_FMT_1080P, 16, HAL_FMT_NONE };
    CHECK(chmode_check(&hy, &r, 0, 36, why, sizeof why) == 0, "8x1080P + 16 IP fits the scaler: %s", why);
    hy.hy_slots = 8;
    CHECK(chmode_check(&hy, &r, 0, 36, why, sizeof why) < 0 && strstr(why, "takes 8"), "16 IP on 8 sessions: %s", why);
    hy.hy_slots = 20;
    r = (chmode_row_t){ 8, HAL_FMT_5MN, 16, HAL_FMT_NONE };
    int five = chmode_check(&hy, &r, 0, 36, why, sizeof why);
    r.ip = 0;
    CHECK(chmode_check(&hy, &r, 0, 36, why, sizeof why) == 0, "8x5M-N alone is never refused by the scaler: %s", why);
    r = (chmode_row_t){ 8, HAL_FMT_1080P, 0, HAL_FMT_NONE };
    CHECK(chmode_check(&hy, &r, 0, 36, why, sizeof why) == 0 && five <= 0, "8x1080P alone: %s", why);
    r = (chmode_row_t){ 0, HAL_FMT_NONE, 32, HAL_FMT_NONE };
    CHECK(chmode_check(&hy, &r, 0, 36, why, sizeof why) == 0, "32 IP alone kept (a mode in force): %s", why);
    /* with an encoder counted, the lower of the two */
    hal_mode_budget_t enc = k_lme;
    enc.enc_px_s = 8ull * 1296 * 1944 * 10 * 5 / 4;
    r = (chmode_row_t){ 8, HAL_FMT_5MN, 0, HAL_FMT_NONE };
    CHECK(chmode_analog_fps(&enc, &r) == 10, "5M-N: the encoder's 10 below the class's 12 (%u)",
          chmode_analog_fps(&enc, &r));
    r.afmt = HAL_FMT_1080P;
    CHECK(chmode_analog_fps(&enc, &r) == 12, "1080P: the class's 12 below the encoder's (%u)",
          chmode_analog_fps(&enc, &r));
    chmode_row_t rows[CHMODE_ROWS_MAX];
    int n = chmode_catalogue(&k_lme, 0, 36, rows, CHMODE_ROWS_MAX);
    char ids[512];
    ids_of(rows, n, ids, sizeof ids);
    CHECK(strstr(ids, "8x5mn+") && strstr(ids, "8x1080p+") && strstr(ids, "8x4mn+") && strstr(ids, "8x3mn+") &&
              strstr(ids, "8x1080n+") && strstr(ids, "8x5mn+") < strstr(ids, "8x1080p+") &&
              strstr(ids, "8x1080p+") < strstr(ids, "8x4mn+"),
          "every class in the catalogue, largest first: %s", ids);
    CHECK(chmode_fmt_by_name("5M-N") == HAL_FMT_5MN && chmode_fmt_parse("4mn") == HAL_FMT_4MN &&
              chmode_fmt_by_size(1296, 1944) == HAL_FMT_5MN && chmode_fmt_by_size(1920, 1080) == HAL_FMT_1080P &&
              chmode_fmt_by_size(1280, 1440) == HAL_FMT_4MN,
          "the N classes by name, key and size");
}

static void test_formats_and_ids(void)
{
    CHECK(chmode_fmt_by_name("4MP") == HAL_FMT_4M && chmode_fmt_by_name("1080N") == HAL_FMT_1080N &&
              chmode_fmt_by_name("D1") == HAL_FMT_D1 && chmode_fmt_by_name("4M") == HAL_FMT_NONE,
          "the AFE's short names");
    CHECK(chmode_fmt_parse("1080N") == HAL_FMT_1080N && chmode_fmt_parse("") == HAL_FMT_NONE &&
              chmode_fmt_parse("8k") == HAL_FMT_NONE,
          "format keys");
    /* An analog decoder's formats by their size: PAL and NTSC alike. */
    CHECK(chmode_fmt_by_size(960, 576) == HAL_FMT_960H && chmode_fmt_by_size(960, 480) == HAL_FMT_960H &&
              chmode_fmt_by_size(720, 480) == HAL_FMT_D1 && chmode_fmt_by_size(1280, 720) == HAL_FMT_720P &&
              chmode_fmt_by_size(960, 1080) == HAL_FMT_1080N && chmode_fmt_by_size(640, 720) == HAL_FMT_720N &&
              chmode_fmt_by_size(2560, 1920) == HAL_FMT_4M && chmode_fmt_by_size(352, 288) == HAL_FMT_NONE,
          "formats by size");
    chmode_row_t r = { 4, HAL_FMT_960H, 2, HAL_FMT_1080P }, b;
    char id[CHMODE_ID_MAX], name[64];
    chmode_row_id(&r, id, sizeof id);
    chmode_row_name(&r, name, sizeof name);
    CHECK(!strcmp(id, "4x960h+2xip1080p") && !strcmp(name, "4x960H + 2xIP 1080P"), "%s, %s", id, name);
    CHECK(chmode_row_parse(id, &b) == 0 && chmode_row_eq(&r, &b), "the id read back");
    r = (chmode_row_t){ 0, HAL_FMT_NONE, 8, HAL_FMT_NONE };
    chmode_row_id(&r, id, sizeof id);
    chmode_row_name(&r, name, sizeof name);
    CHECK(!strcmp(id, "8xip") && !strcmp(name, "8 channels"), "an NVR's: %s, %s", id, name);
    CHECK(chmode_row_parse("8xip", &b) == 0 && b.ip == 8 && b.ipfmt == HAL_FMT_NONE, "8xip read");
    CHECK(chmode_row_parse("4x720p", &b) == 0 && b.analog == 4 && b.afmt == HAL_FMT_720P && !b.ip, "4x720p read");
    static const char *const bad[] = { "", "x720p", "4x", "4x8k", "4x720p+", "4x720p+2x1080p", "ip", "4x720p+2xip+1xip",
                                       "-1x720p", "4xipfoo" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i)
        CHECK(chmode_row_parse(bad[i], &b) < 0, "'%s' refused", bad[i]);
}

static void test_catalogue(void)
{
    chmode_row_t rows[CHMODE_ROWS_MAX];
    char ids[1024];

    /* hi3520dv200: every input at one format (never part of them), or IP
     * only with at least as many cameras; 1080P would be capped to 12 fps
     * but does not fit the 128 MB; none of IP and analog together. */
    int n = chmode_catalogue(&k_hi3520dv200, 0, 16, rows, CHMODE_ROWS_MAX);
    ids_of(rows, n, ids, sizeof ids);
    CHECK(!strcmp(ids, "4x1080n 4x720p 4x960h 4xip1080p"), "hi3520dv200: %s", ids);
    for (int i = 0; i < n; ++i) CHECK(!rows[i].analog || rows[i].analog == 4, "every input: %d", rows[i].analog);
    chmode_row_t r = { 4, HAL_FMT_720P, 0, HAL_FMT_NONE };
    CHECK(chmode_verified(&k_hi3520dv200, &r), "4x720P verified");
    r.afmt = HAL_FMT_1080N;
    CHECK(!chmode_verified(&k_hi3520dv200, &r), "4x1080N not verified");
    hal_mode_budget_t part = k_hi3520dv200;
    part.analog_partial = FMT(720P);
    r.afmt = HAL_FMT_720P;
    CHECK(!chmode_verified(&part, &r), "a format set up from an incomplete datasheet: never verified");
    unsigned mmz = 0, os = 0;
    r.afmt = HAL_FMT_720P;
    CHECK(chmode_split(&k_hi3520dv200, &r, 0, &mmz, &os) == 0 && mmz == 64 && os == 64,
          "4x720P: 64 MB of MMZ, osmem 64 on 128 (%u, %u)", mmz, os);
    CHECK(chmode_split(&k_hi3520dv200, &r, 256, &mmz, &os) == 0 && os == 192, "on 256 MB: osmem %u", os);
    r = (chmode_row_t){ 4, HAL_FMT_960H, 0, HAL_FMT_NONE };
    CHECK(chmode_split(&k_hi3520dv200, &r, 0, &mmz, &os) == 0 && mmz == 48 && os == 80, "4x960H: %u/%u", mmz, os);
    /* The platform's own figure: whole MB of it for the MMZ, the rest
     * Linux's, a row leaving Linux less than os_min_mb out. */
    r = (chmode_row_t){ 4, HAL_FMT_720P, 0, HAL_FMT_NONE };
    CHECK(chmode_split(&k_measured, &r, 0, &mmz, &os) == 0 && mmz == 84 && os == 44,
          "4x720P as measured: 85408 KiB, 84 MB, osmem 44 (%u, %u)", mmz, os);
    r.afmt = HAL_FMT_960H;
    CHECK(chmode_split(&k_measured, &r, 0, &mmz, &os) == 0 && mmz == 63 && os == 65, "4x960H: %u/%u", mmz, os);
    r = (chmode_row_t){ 2, HAL_FMT_720P, 1, HAL_FMT_1080P };
    CHECK(chmode_split(&k_measured, &r, 0, &mmz, &os) == 0 && mmz == 71 && os == 57,
          "2x720P + an IP 1080P, every sub-stream counted: %u/%u", mmz, os);
    CHECK(chmode_split(&k_measured, &r, 110, &mmz, &os) < 0 && os == 39, "on 110 MB: Linux 39, too little");
    char why[160];
    r = (chmode_row_t){ 4, HAL_FMT_720P, 1, HAL_FMT_1080P };
    CHECK(chmode_check(&k_measured, &r, 0, 16, why, sizeof why) < 0 && strstr(why, "200 MB"), "%s", why);
    chmode_row_t mrows[CHMODE_ROWS_MAX];
    int mn = chmode_catalogue(&k_measured, 0, 16, mrows, CHMODE_ROWS_MAX);
    ids_of(mrows, mn, ids, sizeof ids);
    CHECK(!strcmp(ids, "4x720p 4x960h"), "the rows that fit as measured: %s", ids);
    r = (chmode_row_t){ 4, HAL_FMT_1080P, 0, HAL_FMT_NONE };
    CHECK(chmode_analog_fps(&k_hi3520dv200, &r) == 12, "4x1080P capped to 12 fps: %u", chmode_analog_fps(&k_hi3520dv200, &r));
    CHECK(chmode_check(&k_hi3520dv200, &r, 0, 16, why, sizeof why) < 0 && strstr(why, "media memory"), "4x1080P: %s", why);
    CHECK(chmode_check(&k_hi3520dv200, &r, 256, 16, why, sizeof why) == 0, "4x1080P at 12 fps on 256 MB: %s", why);
    char label[64];
    chmode_row_label(&k_hi3520dv200, &r, label, sizeof label);
    CHECK(!strcmp(label, "4x1080P at 12 fps"), "its name: %s", label);
    r.afmt = HAL_FMT_720P;
    chmode_row_label(&k_hi3520dv200, &r, label, sizeof label);
    CHECK(chmode_analog_fps(&k_hi3520dv200, &r) == 25 && !strcmp(label, "4x720P"), "4x720P at 25: %s", label);
    hal_mode_budget_t slow = k_hi3520dv200;
    slow.enc_px_s = 4ull * 1920 * 1080 * 5 * 5 / 4;
    r.afmt = HAL_FMT_1080P;
    CHECK(chmode_analog_fps(&slow, &r) == 0 && chmode_check(&slow, &r, 256, 16, why, sizeof why) < 0 &&
              strstr(why, "even at 6 fps"),
          "below 6 fps not offered: %s", why);
    r = (chmode_row_t){ 0, HAL_FMT_NONE, 2, HAL_FMT_1080P };
    CHECK(chmode_check(&k_hi3520dv200, &r, 0, 16, why, sizeof why) < 0 && strstr(why, "at least 4"),
          "fewer IP cameras than the inputs: %s", why);
    r = (chmode_row_t){ 4, HAL_FMT_720P, 1, HAL_FMT_1080P };
    CHECK(chmode_check(&k_hi3520dv200, &r, 0, 16, why, sizeof why) < 0 && strstr(why, "together"), "%s", why);
    r = (chmode_row_t){ 3, HAL_FMT_720P, 0, HAL_FMT_NONE };
    CHECK(chmode_check(&k_hi3520dv200, &r, 0, 16, why, sizeof why) < 0, "3 of 4 inputs: %s", why);
    r.analog = 2;
    CHECK(chmode_check(&k_hi3520dv200, &r, 0, 16, why, sizeof why) < 0 && strstr(why, "all 4"), "half: %s", why);
    r = (chmode_row_t){ 4, HAL_FMT_5M, 0, HAL_FMT_NONE };
    CHECK(chmode_check(&k_hi3520dv200, &r, 0, 16, why, sizeof why) < 0 && strstr(why, "5M"), "%s", why);
    /* Too little RAM for anything but the smallest. */
    n = chmode_catalogue(&k_hi3520dv200, 96, 16, rows, CHMODE_ROWS_MAX);
    ids_of(rows, n, ids, sizeof ids);
    CHECK(!strcmp(ids, "4x960h 4xip1080p"), "on 96 MB: 960H, never half the inputs: %s", ids);

    /* A hybrid DVR as Xiongmai sells one: the vendor's table. */
    n = chmode_catalogue(&k_xm_hybrid, 0, 16, rows, CHMODE_ROWS_MAX);
    ids_of(rows, n, ids, sizeof ids);
    printf("xm hybrid: %s\n", ids);
    /* IP cameras costed at their sub-streams and one main stream
     * (hal_mode.h HAL_SUB_W): four 1080P or two 4MP beside the inputs. */
    CHECK(has_row(rows, n, "4x1080n") && has_row(rows, n, "4x1080n+4xip1080p") && has_row(rows, n, "4x960h+4xip1080p") &&
              has_row(rows, n, "4x720p+4xip1080p") && has_row(rows, n, "4x1080p+4xip1080p") &&
              has_row(rows, n, "4x720p+2xip4mp") && has_row(rows, n, "4xip1080p"),
          "the vendor's rows, 1080P at a capped rate: %s", ids);
    CHECK(!has_row(rows, n, "2x720p") && !has_row(rows, n, "2x1080p+2xip1080p") && !has_row(rows, n, "4x720p+1xip1080p") &&
              !has_row(rows, n, "2xip1080p") && !has_row(rows, n, "1xip4mp"),
          "half rows, beaten rows and IP rows short of the inputs left out: %s", ids);
    /* The decoder (two 1080P at 25 fps): four IP 1080P, three sub-streams
     * and one main stream (as main streams only two); not eight. */
    hal_mode_budget_t dec = k_xm_hybrid;
    dec.ip_max = 16;
    dec.channels_max = 32;
    r = (chmode_row_t){ 0, HAL_FMT_NONE, 4, HAL_FMT_1080P };
    CHECK(chmode_check(&dec, &r, 256, 32, why, sizeof why) == 0, "4 IP 1080P on two 1080P decoders' worth (%s)", why);
    r.ip = 8;
    CHECK(chmode_check(&dec, &r, 256, 32, why, sizeof why) < 0 && strstr(why, "decoder"), "8: %s", why);
    for (int i = 0; i < n; ++i) {
        CHECK(chmode_check(&k_xm_hybrid, &rows[i], 0, 16, why, sizeof why) == 0, "row %d fits: %s", i, why);
        CHECK(rows[i].analog == 4 || rows[i].ip >= 4, "all the inputs, or as many IP cameras");
    }
    /* Analog formats from the largest, then IP only. */
    CHECK(n > 2 && rows[0].afmt == HAL_FMT_1080P && rows[n - 1].analog == 0, "the order");

    /* NVRs: channel counts only. */
    n = chmode_catalogue(&k_nvr16, 0, 16, rows, CHMODE_ROWS_MAX);
    ids_of(rows, n, ids, sizeof ids);
    CHECK(!strcmp(ids, "1xip 4xip 8xip 9xip 10xip 16xip"), "16-channel NVR: %s", ids);
    n = chmode_catalogue(&k_nvr32, 0, 64, rows, CHMODE_ROWS_MAX);
    ids_of(rows, n, ids, sizeof ids);
    CHECK(!strcmp(ids, "1xip 4xip 8xip 9xip 10xip 16xip 25xip 32xip"), "32-channel NVR: %s", ids);
    n = chmode_catalogue(&k_nvr32, 0, 16, rows, CHMODE_ROWS_MAX);
    ids_of(rows, n, ids, sizeof ids);
    CHECK(!strcmp(ids, "1xip 4xip 8xip 9xip 10xip 16xip"), "32-channel NVR, vigild's 16: %s", ids);
    r = (chmode_row_t){ 0, HAL_FMT_NONE, 12, HAL_FMT_NONE };
    CHECK(chmode_check(&k_nvr32, &r, 0, 64, why, sizeof why) < 0, "12 channels: %s", why);

    /* A platform that declares nothing: an NVR of its channels. */
    hal_caps_t caps = { .name = "x", .max_channels = 4 };
    hal_mode_budget_t tmp;
    const hal_mode_budget_t *b = chmode_budget(&caps, 16, &tmp);
    n = chmode_catalogue(b, 0, 16, rows, CHMODE_ROWS_MAX);
    ids_of(rows, n, ids, sizeof ids);
    CHECK(!strcmp(ids, "1xip 4xip"), "a 4-channel platform without budgets: %s", ids);

    /* Before a mode is chosen: today's. */
    r = chmode_default(&k_hi3520dv200, 4, 16);
    CHECK(r.analog == 4 && r.afmt == HAL_FMT_720P && !r.ip, "hi3520dv200 with capture cameras: 4x720P");
    r = chmode_default(&k_hi3520dv200, 0, 16);
    CHECK(!r.analog && r.ip == 4, "hi3520dv200 without: 4 IP");
    r = chmode_default(&k_nvr32, 0, 16);
    CHECK(!r.analog && r.ip == 16 && r.ipfmt == HAL_FMT_NONE, "an NVR: its channels, vigild's limit (%d)", r.ip);
}

static void test_renumber(void)
{
    enum { E = CHMODE_SLOT_EMPTY, A = CHMODE_SLOT_ANALOG, I = CHMODE_SLOT_IP };
    chmode_plan_t p;
    /* 4 analog + IP at 5, 6, 8 (7 empty) -> 2 analog: the IP cameras move
     * down by two, the gap kept; inputs 2 and 3 go. */
    int kind[] = { A, A, A, A, I, I, E, I }, input[] = { 0, 1, 2, 3, -1, -1, -1, -1 };
    chmode_row_t r = { 2, HAL_FMT_1080N, 8, HAL_FMT_1080P };
    CHECK(chmode_renumber(kind, input, 8, 4, &r, &p) == 0, "plan");
    CHECK(p.new_of_old[0] == 0 && p.new_of_old[1] == 1 && p.new_of_old[2] == CHMODE_GONE &&
              p.new_of_old[3] == CHMODE_GONE && p.new_of_old[4] == 2 && p.new_of_old[5] == 3 &&
              p.new_of_old[7] == 5 && !p.n_dropped && p.moved == 3,
          "down: %d %d %d", p.new_of_old[4], p.new_of_old[5], p.new_of_old[7]);
    /* IP only (an NVR's 8) -> 4 analog + 2 IP: up, packed, two taken off. */
    int k2[] = { I, I, E, I, I }, in2[] = { -1, -1, -1, -1, -1 };
    r = (chmode_row_t){ 4, HAL_FMT_720P, 2, HAL_FMT_1080P };
    chmode_renumber(k2, in2, 5, 0, &r, &p);
    CHECK(p.new_of_old[0] == 4 && p.new_of_old[1] == 5 && p.new_of_old[3] == CHMODE_GONE &&
              p.new_of_old[4] == CHMODE_GONE && p.n_dropped == 2 && p.dropped[0] == 3 && p.dropped[1] == 4,
          "up with overflow: %d dropped", p.n_dropped);
    for (int k = 0; k < 4; ++k) CHECK(p.from_analog[k] == -1, "input %d new", k);
    /* Up, room enough: shifted with the gap. */
    r.ip = 8;
    chmode_renumber(k2, in2, 5, 0, &r, &p);
    CHECK(p.new_of_old[0] == 4 && p.new_of_old[3] == 7 && p.new_of_old[4] == 8 && !p.n_dropped, "up, shifted");
    /* Capture cameras out of order (an older file): each input to its slot. */
    int k3[] = { I, A, A }, in3[] = { -1, 1, 0 };
    r = (chmode_row_t){ 2, HAL_FMT_720P, 2, HAL_FMT_1080P };
    chmode_renumber(k3, in3, 3, 0, &r, &p);
    CHECK(p.from_analog[0] == 2 && p.from_analog[1] == 1 && p.new_of_old[2] == 0 && p.new_of_old[1] == 1 &&
              p.new_of_old[0] == 2,
          "inputs to their channels, the IP camera after them");
}

static unsigned fk_caps(int in) { return in == 1 ? HAL_ANALOG_COAX | HAL_ANALOG_PICTURE : 0; }
static const analog_ops_t k_fake_ops = { .caps = fk_caps };

static void test_caps(void)
{
    CHECK(chmode_caps(0) == CHMODE_CAP_IP && chmode_caps(1) == 0, "IP all, analog none");
    CHECK(!strcmp(chmode_cap_lack(CHMODE_CAP_ANALYTICS), "no camera analytics") &&
              !strcmp(chmode_cap_key(4), "camera_events") && !strcmp(chmode_cap_key(5), "coax") &&
              !strcmp(chmode_cap_key(6), "picture") && !strcmp(chmode_cap_key(7), "signal") && !chmode_cap_key(8) &&
              !strcmp(chmode_cap_lack(CHMODE_CAP_COAX), "no UTC control"),
          "words");
    vigil_config_t *c = calloc(1, sizeof *c);
    config_defaults(c);
    c->n_cameras = 3;
    snprintf(c->cameras[0].addr.protocol, 8, "capture");
    snprintf(c->cameras[2].addr.protocol, 8, "rtsp");
    chmode_row_t r = { 2, HAL_FMT_720P, 2, HAL_FMT_1080P };
    CHECK(config_chan_caps(c, &r, 0) == 0 && config_chan_caps(c, &r, 1) == 0 && config_chan_caps(c, &r, 2) == CHMODE_CAP_IP &&
              config_chan_caps(c, &r, 3) == CHMODE_CAP_IP,
          "an analog input, an empty analog channel, a camera, an empty IP channel");
    /* A decoder chip with coax and picture on input 2 (the fake's). */
    c->cameras[0].addr.channel = 1;
    CHECK(analog_start(&k_fake_ops) == 0, "analog started");
    CHECK(config_chan_caps(c, &r, 0) == (CHMODE_CAP_COAX | CHMODE_CAP_PICTURE) && config_chan_caps(c, &r, 1) == (CHMODE_CAP_COAX | CHMODE_CAP_PICTURE) &&
              config_chan_caps(c, &r, 2) == CHMODE_CAP_IP && config_chan_input(c, &r, 0) == 1 && config_chan_input(c, &r, 1) == 1 && config_chan_input(c, &r, 2) < 0,
          "capture:1 and the empty analog channel 2 (input 2): the chip's coax and picture; IP: not");
    analog_stop();
    free(c);
}

static vigil_config_t *load(const char *dir, const char *yaml)
{
    char path[512];
    snprintf(path, sizeof path, "%s/vigil.yaml", dir);
    FILE *f = fopen(path, "w");
    fputs(yaml, f);
    fclose(f);
    vigil_config_t *c = malloc(sizeof *c);
    schema_errors_t e = { 0 };
    int rc = config_load_file(path, c, &e);
    CHECK(rc == 0, "loaded: %s %s", e.n ? e.e[0].path : "", e.n ? e.e[0].msg : "");
    return c;
}

static void test_config(const char *dir)
{
    /* An older file: no mode, as vigild ran it. */
    vigil_config_t *c = load(dir, "version: 2\n"
                                  "cameras:\n"
                                  "  - protocol: capture\n    channel: 0\n"
                                  "  - protocol: capture\n    channel: 1\n"
                                  "  - protocol: capture\n    channel: 2\n"
                                  "  - protocol: capture\n    channel: 3\n");
    chmode_row_t r;
    CHECK(c->mode.ip == -1 && config_mode_row(c, &k_hi3520dv200, 0, &r, NULL, 0) == 0 && r.analog == 4 &&
              r.afmt == HAL_FMT_720P && !r.ip,
          "hi3520dv200's capture cameras: 4x720P");
    free(c);
    c = load(dir, "version: 2\ncameras:\n  - protocol: rtsp\n    host: 10.0.0.2\n");
    CHECK(config_mode_row(c, &k_nvr16, 0, &r, NULL, 0) == 0 && !r.analog && r.ip == 16, "an NVR's: 16 IP");
    free(c);
    /* A chosen mode the platform cannot run (another board's file). */
    c = load(dir, "version: 2\nmode:\n  analog: 4\n  analog_format: 1080p\n  ip: 0\n");
    char why[128];
    CHECK(config_mode_row(c, &k_hi3520dv200, 0, &r, why, sizeof why) == -1 && strstr(why, "media memory") && !r.analog &&
              r.ip == 4,
          "4x1080P refused here (%s), today's instead", why);
    free(c);

    /* An NVR of 8 IP cameras with settings on their channels, made a
     * hybrid of 4x720P + 4 IP: the cameras move up, keep their recordings,
     * their schedules, quotas, groups and rules follow; the ones past
     * CAM8 are off the list. */
    c = load(dir, "version: 2\n"
                  "mode:\n  ip: 8\n"
                  "cameras:\n"
                  "  - {protocol: rtsp, host: 10.0.0.1, name: A}\n"
                  "  - {protocol: rtsp, host: 10.0.0.2, name: B}\n"
                  "  - {protocol: \"\"}\n"
                  "  - {protocol: rtsp, host: 10.0.0.4, name: D}\n"
                  "  - {protocol: rtsp, host: 10.0.0.5, name: E}\n"
                  "  - {protocol: rtsp, host: 10.0.0.6, name: F}\n"
                  "schedule:\n"
                  "  - camera: 2\n    mon: " "CCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCC\n"
                  "  - camera: 6\n    mon: " "MMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMM\n"
                  "quota:\n  - {name: q, cameras: \"1,6\", max_gb: 10}\n"
                  "views:\n  - {name: v, tiles: \"0,0,12,12,1 12,0,12,12,6 0,12,12,12\"}\n"
                  "record_targets:\n  - {id: sata, path: /mnt/sata/rec, group: main}\n"
                  "record_groups:\n  - {name: main, cameras: \"2,4\"}\n"
                  "alarm_rules:\n"
                  "  - {source: motion, camera: 1, record_cameras: \"2,5\", tour: \"2,5\", ptz_camera: 6}\n"
                  "  - {source: motion, camera: 6}\n"
                  "  - {source: disk_full, camera: 0}\n");
    hal_mode_budget_t hy = k_xm_hybrid;
    hy.dec_px_s = 0;                    /* four 1080P cameras here */
    chmode_row_t cur, to = { 4, HAL_FMT_720P, 4, HAL_FMT_1080P };
    CHECK(config_mode_row(c, &k_nvr16, 0, &cur, NULL, 0) == 1 && cur.ip == 8, "8 IP chosen");
    CHECK(chmode_check(&hy, &to, 0, 16, why, sizeof why) == 0, "4x720P + 4xIP fits: %s", why);
    chmode_plan_t p;
    CHECK(config_mode_plan(c, &cur, &to, &p) == 0, "planned");
    /* Packed (6 slots do not shift into 4): A B D E move to CAM5-8, F goes. */
    CHECK(p.n_dropped == 1 && p.dropped[0] == 5 && p.new_of_old[0] == 4 && p.new_of_old[1] == 5 &&
              p.new_of_old[3] == 6 && p.new_of_old[4] == 7,
          "packed: F off (%d dropped)", p.n_dropped);
    CHECK(config_mode_apply(c, &to, &p) == 0, "applied");
    CHECK(c->n_cameras == 8 && !strcmp(c->mode.analog_format, "720p") && c->mode.analog == 4 && c->mode.ip == 4 &&
              !strcmp(c->mode.ip_format, "1080p"),
          "the mode section (%d cameras)", c->n_cameras);
    for (int k = 0; k < 4; ++k)
        CHECK(cam_is(&c->cameras[k].addr, "capture") && c->cameras[k].addr.channel == k && c->cameras[k].enabled,
              "CAM%d: input %d", k + 1, k);
    CHECK(!strcmp(c->cameras[4].name, "A") && !strcmp(c->cameras[5].name, "B") && !strcmp(c->cameras[6].name, "D") &&
              !strcmp(c->cameras[7].name, "E"),
          "the IP cameras in order after them");
    /* Their recordings: under the numbers they had. */
    int ids[CHANNEL_MAX];
    config_rec_ids(c, ids);
    CHECK(ids[4] == 1 && ids[5] == 2 && ids[6] == 4 && ids[7] == 5, "A B D E keep store numbers 1 2 4 5 (%d %d %d %d)",
          ids[4], ids[5], ids[6], ids[7]);
    /* The new inputs: numbers no camera had (3 was empty, 6 was F's). */
    CHECK(ids[0] == 3 && ids[1] == 7 && ids[2] == 8 && ids[3] == 9, "the inputs' numbers %d %d %d %d", ids[0], ids[1],
          ids[2], ids[3]);
    CHECK(config_chan_no(c, &to, 0) == 1 && config_chan_no(c, &to, 3) == 4 && config_chan_no(c, &to, 4) == 1 &&
              config_chan_no(c, &to, 7) == 4 && !config_chan_analog(c, &to, 4),
          "named A01-A04, then the IP cameras from D01");
    CHECK(c->n_schedules == 1 && c->schedule[0].camera == 6, "B's schedule follows it to CAM6; F's goes");
    CHECK(!strcmp(c->views[0].tiles, "0,0,12,12,5 12,0,12,12 0,12,12,12"), "the view: A at CAM5, F's window free (%s)",
          c->views[0].tiles);
    CHECK(!strcmp(c->quota[0].cameras, "5"), "the quota: A at CAM5 (%s)", c->quota[0].cameras);
    CHECK(!strcmp(c->rec_group[0].cameras, "6,7"), "the group: B and D (%s)", c->rec_group[0].cameras);
    CHECK(c->n_alarm_rules == 2 && c->alarm_rule[0].camera == 5 && c->alarm_rule[0].record_cameras == (1ull << 5 | 1ull << 7) &&
              c->alarm_rule[0].tour == c->alarm_rule[0].record_cameras &&
              c->alarm_rule[0].ptz_camera == 0 && c->alarm_rule[1].camera == 0,
          "rules: A's at CAM5 with B and E, F's PTZ gone, F's rule gone, the disk's kept");
    schema_errors_t e = { 0 };
    CHECK(schema_validate(&config_schema, c, &e) == 0, "still valid: %s", e.n ? e.e[0].msg : "");

    /* The store's numbers as the store takes them: groups and quotas too. */
    rec_store_cfg_t *rc = calloc(1, sizeof *rc);
    config_to_store(c, rc);
    CHECK(rc->ids[4] == 1 && rc->ids[0] == 3, "the store's map");
    CHECK(rc->n_groups >= 1, "a group");
    int g = -1;
    for (int i = 0; i < rc->n_groups; ++i)
        if (!strcmp(rc->groups[i].name, "main")) g = i;
    /* store numbers 2 (B) and 4 (D): bits 1 and 3 */
    CHECK(g >= 0 && rc->groups[g].cams == ((1u << 1) | (1u << 3)), "the group in store numbers: %llx",
          g >= 0 ? (unsigned long long)rc->groups[g].cams : 0ull);
    CHECK(rc->pool.quota[0].cams == 1u << 0, "the quota in store numbers: %llx", (unsigned long long)rc->pool.quota[0].cams);
    free(rc);

    /* A camera added later where another's number is: a free one, kept. */
    config_camera_t *add = &c->cameras[9];
    memset(add, 0, sizeof *add);
    snprintf(add->addr.protocol, 8, "rtsp");
    snprintf(add->addr.host, 16, "10.0.0.9");
    c->n_cameras = 10;
    config_trim(c);
    config_rec_ids(c, ids);
    CHECK(ids[9] == 10 && c->cameras[9].rec_id == 10, "CAM10: its own number (%d)", ids[9]);
    c->cameras[8] = *add;
    c->cameras[8].rec_id = 0;           /* CAM9: 9 is an input's */
    config_trim(c);
    CHECK(c->cameras[8].rec_id != 9 && c->cameras[8].rec_id > 0, "CAM9: a free number, written (%d)",
          c->cameras[8].rec_id);
    free(c);
}

/* Eight IP cameras, then 4x720P + 4xIP: cameras 1-4 move to CAM5-8 with
 * their store numbers 1-4, 5-8 are taken off, the inputs get 9-12. The
 * numbers 5-8 are retired: no channel shows those cameras' recordings
 * (CAM9-12, empty, have none rather than 5-8), and a camera added later
 * does not record after them. */
static void test_retired(const char *dir)
{
    vigil_config_t *c = load(dir, "version: 2\nmode:\n  ip: 8\ncameras:\n"
                                  "  - {protocol: rtsp, host: 10.0.0.1}\n  - {protocol: rtsp, host: 10.0.0.2}\n"
                                  "  - {protocol: rtsp, host: 10.0.0.3}\n  - {protocol: rtsp, host: 10.0.0.4}\n"
                                  "  - {protocol: rtsp, host: 10.0.0.5}\n  - {protocol: rtsp, host: 10.0.0.6}\n"
                                  "  - {protocol: rtsp, host: 10.0.0.7}\n  - {protocol: rtsp, host: 10.0.0.8}\n");
    chmode_row_t cur, to = { 4, HAL_FMT_720P, 4, HAL_FMT_1080P };
    chmode_plan_t p;
    CHECK(config_mode_row(c, &k_nvr16, 0, &cur, NULL, 0) == 1 && config_mode_plan(c, &cur, &to, &p) == 0 &&
              config_mode_apply(c, &to, &p) == 0 && p.n_dropped == 4,
          "applied, four off");
    CHECK(!strcmp(c->mode.rec_retired, "5,6,7,8"), "5-8 retired (%s)", c->mode.rec_retired);
    int ids[CHANNEL_MAX];
    config_rec_ids(c, ids);
    CHECK(ids[0] == 9 && ids[3] == 12 && ids[4] == 1 && ids[7] == 4, "inputs 9-12, the cameras 1-4");
    CHECK(ids[8] == -1 && ids[11] == -1 && ids[12] == 13 && ids[15] == 16, "CAM9-12: none; CAM13-16 their own");
    int rid[REC_CAMS];
    for (int i = 0; i < REC_CAMS; ++i) rid[i] = ids[i];
    CHECK(rec_ids_set(rid) == 0, "the store takes it");
    CHECK(rec_ids_chan(4) == -1 && rec_ids_chan1(8) == -1 && rec_ids_store1(9) == -1 && rec_ids_store1(5) == 1,
          "store 5 is no channel's, CAM9 has nothing");
    int id0[REC_CAMS] = { 0 };
    rec_ids_set(id0);

    /* A camera added at CAM9: not camera 5's old number. */
    snprintf(c->cameras[8].addr.protocol, sizeof c->cameras[8].addr.protocol, "rtsp");
    snprintf(c->cameras[8].addr.host, sizeof c->cameras[8].addr.host, "10.0.0.9");
    c->n_cameras = 9;
    config_trim(c);
    CHECK(c->cameras[8].rec_id == 13, "CAM9 added: 13, the lowest free (%d)", c->cameras[8].rec_id);
    config_rec_ids(c, ids);
    CHECK(ids[12] == -1, "CAM13 has none now");

    /* CAM5 (store 1) deleted: 1 is retired, not given to the next camera. */
    vigil_config_t *nc = malloc(sizeof *nc);
    *nc = *c;
    memset(&nc->cameras[4], 0, sizeof nc->cameras[4]);
    config_rec_retire(c, nc);
    config_trim(nc);
    CHECK(!strcmp(nc->mode.rec_retired, "1,5,6,7,8"), "1 retired with them (%s)", nc->mode.rec_retired);
    snprintf(nc->cameras[9].addr.protocol, sizeof nc->cameras[9].addr.protocol, "rtsp");
    snprintf(nc->cameras[9].addr.host, sizeof nc->cameras[9].addr.host, "10.0.0.10");
    nc->n_cameras = 10;
    config_trim(nc);
    CHECK(nc->cameras[9].rec_id == 14, "CAM10 added: 14 (10 is an input's, 1 retired) (%d)",
          nc->cameras[9].rec_id);
    config_rec_ids(nc, ids);
    CHECK(ids[4] == -1, "CAM5, empty: its own 5 is retired, none");

    /* Only when every other number is taken does a retired one come back,
     * and it is no longer retired then. */
    for (int i = 10; i < CHANNEL_MAX; ++i) {
        snprintf(nc->cameras[i].addr.protocol, sizeof nc->cameras[i].addr.protocol, "rtsp");
        snprintf(nc->cameras[i].addr.host, sizeof nc->cameras[i].addr.host, "10.0.1.%d", i);
    }
    snprintf(nc->cameras[4].addr.protocol, sizeof nc->cameras[4].addr.protocol, "rtsp");
    snprintf(nc->cameras[4].addr.host, sizeof nc->cameras[4].addr.host, "10.0.0.50");
    nc->n_cameras = CHANNEL_MAX;
    config_trim(nc);
    config_rec_ids(nc, ids);
    int seen[CHANNEL_MAX + 1] = { 0 }, dup = 0;
    for (int i = 0; i < CHANNEL_MAX; ++i) dup |= ids[i] < 1 || seen[ids[i]]++;
    CHECK(!dup && !strcmp(nc->mode.rec_retired, ""), "sixteen cameras: every number, none retired (%s)",
          nc->mode.rec_retired);
    free(nc);
    free(c);
}

/* A mode not chosen yet counts capture cameras anywhere in the list; one
 * after an IP camera that records its sub-stream needs the analog
 * sub-encoders as much as one at CAM1. */
static void test_analog_sub(const char *dir)
{
    vigil_config_t *c = load(dir, "version: 2\ncameras:\n  - {protocol: rtsp, host: 10.0.0.1}\n"
                                  "  - {protocol: capture, channel: 0, record_sub: \"on\"}\n");
    chmode_row_t r;
    CHECK(config_mode_row(c, &k_hi3520dv200, 0, &r, NULL, 0) == 0, "no mode chosen");
    CHECK(config_analog_sub(c) == 1, "CAM2's sub-stream: the sub-encoders wanted");
    snprintf(c->cameras[1].record_sub, sizeof c->cameras[1].record_sub, "stop");
    CHECK(config_analog_sub(c) == 0, "none recorded: none wanted");
    free(c);
}

static void test_rec_ids(void)
{
    int ids[REC_CAMS] = { 3, 7, 8, 9, 1, 2, 4, 5 };
    for (int i = 8; i < REC_CAMS; ++i) ids[i] = 0;
    /* 6 is nobody's: 9..16 keep theirs but 9 is CAM4's -> not a
     * permutation, refused. */
    CHECK(rec_ids_set(ids) < 0, "a repeated number refused");
    ids[8] = 6;                         /* CAM9 takes F's old 6 */
    CHECK(rec_ids_set(ids) == 0, "a permutation");
    CHECK(rec_ids_store(4) == 0 && rec_ids_chan(0) == 4 && rec_ids_store1(5) == 1 && rec_ids_chan1(1) == 5 &&
              rec_ids_store1(0) == 0,
          "both ways");
    CHECK(rec_ids_bits_store(1u << 4) == 1u && rec_ids_bits_chan(1u << 2) == 1u << 0, "bits");
    int id0[REC_CAMS] = { 0 };
    rec_ids_set(id0);
    CHECK(rec_ids_store(5) == 5 && rec_ids_chan(5) == 5, "no map: the same");

    /* A channel without a number, a number without a channel. */
    int part[REC_CAMS] = { 0 };
    part[8] = -1;                       /* CAM9: none */
    part[4] = 9;                        /* CAM5 takes 9; 5 is nobody's */
    CHECK(rec_ids_set(part) == 0, "a partial map");
    CHECK(rec_ids_store(8) == -1 && rec_ids_store1(9) == -1 && rec_ids_chan(8) == 4 && rec_ids_chan(4) == -1 &&
              rec_ids_chan1(5) == -1 && rec_ids_bits_store(1u << 8) == 0 && rec_ids_bits_chan(1u << 4) == 0,
          "none either way");
    rec_ids_set(id0);
}

/* A new map while channels record and searches read: each reader sees
 * one whole map, never two channels with one store number. */
static atomic_int g_flip_stop;
static void *flip_main(void *arg)
{
    (void)arg;
    int a[REC_CAMS], b[REC_CAMS];
    for (int c = 0; c < REC_CAMS; ++c) {
        a[c] = c + 1;
        b[c] = REC_CAMS - c;
    }
    for (unsigned k = 0; !atomic_load(&g_flip_stop); ++k) rec_ids_set(k & 1 ? b : a);
    return NULL;
}

static void test_rec_ids_race(void)
{
    pthread_t t;
    atomic_store(&g_flip_stop, 0);
    if (pthread_create(&t, NULL, flip_main, NULL) != 0) return;
    const uint64_t all = (1ull << REC_CAMS) - 1;
    int torn = 0, mixed = 0;
    for (int i = 0; i < 400000 && !(torn && mixed); ++i) {
        torn += rec_ids_bits_store(all) != all;
        rec_ids_map_t m;
        rec_ids_get(&m);
        for (int c = 0; c < REC_CAMS; ++c)
            if (m.st[c] < 0 || m.ch[(int)m.st[c]] != c) {
                ++mixed;
                break;
            }
    }
    atomic_store(&g_flip_stop, 1);
    pthread_join(t, NULL);
    CHECK(!torn && !mixed, "a new map is seen whole (%d torn, %d mixed)", torn, mixed);
    int id0[REC_CAMS] = { 0 };
    rec_ids_set(id0);
}

/* The store refuses a direct change of the mode; config_replace (the
 * Mode's own path) takes it. */
static void test_store(const char *dir)
{
    char path[512];
    snprintf(path, sizeof path, "%s/vigil-store.yaml", dir);
    unlink(path);
    CHECK(config_init(path) >= 0, "store");
    schema_errors_t e = { 0 };
    const char *m = "{\"analog\":0,\"analog_format\":\"\",\"ip\":8,\"ip_format\":\"\"}";
    CHECK(config_put_json("mode", m, strlen(m), &e) == CONFIG_EINVAL && e.n && !strcmp(e.e[0].path, "mode"),
          "PUT config/mode refused");
    memset(&e, 0, sizeof e);
    const char *doc = "{\"record\":{\"segment\":30}}";
    CHECK(config_put_json(NULL, doc, strlen(doc), &e) == CONFIG_OK, "a document without mode keeps it");
    vigil_config_t *c = malloc(sizeof *c);
    config_get(c);
    c->mode.ip = 8;
    memset(&e, 0, sizeof e);
    CHECK(config_replace(c, &e) == CONFIG_OK, "config_replace takes it");
    config_get(c);
    CHECK(c->mode.ip == 8, "in force");
    free(c);
    unlink(path);
}

/* The zero channel's stream in the budget: the encoder's time beside the
 * analog inputs, its memory in the split only when it is on, and a split
 * made without it short of the mode with it. */
static void test_zero_budget(void)
{
    chmode_zero_t z = { 720, 400, 15 };
    chmode_row_t r720 = { 4, HAL_FMT_720P, 0, HAL_FMT_NONE }, r1080n = { 4, HAL_FMT_1080N, 0, HAL_FMT_NONE };
    char why[200] = "";
    CHECK(chmode_check(&k_hi3520dv200, &r1080n, 0, 16, NULL, 0) == 0 &&
              chmode_check_zero(&k_hi3520dv200, &r1080n, 0, 16, &z, why, sizeof why) < 0 &&
              strstr(why, "encoder takes with the zero channel's stream"),
          "zero: 4x1080N fills the encoder, no room for the stream (%s)", why);
    CHECK(chmode_check_zero(&k_hi3520dv200, &r720, 0, 16, &z, NULL, 0) == 0, "zero: 4x720P leaves it room");
    unsigned m0 = 0, o0 = 0, m1 = 0, o1 = 0;
    chmode_split_zero(&k_measured, &r720, 128, NULL, &m0, &o0);
    chmode_split_zero(&k_measured, &r720, 128, &z, &m1, &o1);
    CHECK(m0 == 84 && o0 == 44 && m1 == 85 && o1 == 43, "zero: counted in the split only when on (%u/%u, %u/%u)", m0,
          o0, m1, o1);
    unsigned rm = 0, ro = 0;
    why[0] = 0;
    CHECK(chmode_zero_room(&k_measured, &r720, 128, 84, &z, &rm, &ro, why, sizeof why) == 1 && rm == 85 && ro == 43 &&
              strstr(why, "applying the mode again") && strstr(why, "85 MB"),
          "zero: the split in force made without it is short; applying again makes room (%s)", why);
    CHECK(chmode_zero_room(&k_measured, &r720, 128, 85, &z, NULL, NULL, NULL, 0) == 0,
          "zero: a split made with it has room");
    CHECK(chmode_zero_room(&k_measured, &r720, 128, 0, &z, NULL, NULL, NULL, 0) == 0,
          "zero: the split in force not known: not held against it");
}

/* The split set at start (mode.auto_split): the kernel's mem= read back,
 * the marker, and the decision: a split in force within the margin is
 * left alone, a different one set, one already set for this target and
 * still not in force reported (never a reboot loop). */
static void test_auto_split(void)
{
    CHECK(chmode_cmdline_mem_kb("mem=32M console=ttyAMA0,115200 panic=20") == 32 * 1024, "mem=32M");
    CHECK(chmode_cmdline_mem_kb("console=ttyAMA0 mem=167936K root=/dev/mtdblock3") == 167936, "mem=167936K");
    CHECK(chmode_cmdline_mem_kb("mem=1G") == 1024 * 1024 && chmode_cmdline_mem_kb("mem=134217728") == 131072,
          "mem=1G, mem= in bytes");
    CHECK(chmode_cmdline_mem_kb("osmem=64M mmz=anonymous,0,0x84000000,64M console=ttyAMA0") == 0,
          "osmem= and mmz= are not the kernel's mem=");
    CHECK(chmode_cmdline_mem_kb("mem=64M mem=96M") == 96 * 1024, "the last mem= wins, as in the kernel");
    CHECK(chmode_cmdline_mem_kb("") == 0 && chmode_cmdline_mem_kb(NULL) == 0 && chmode_cmdline_mem_kb("mem=x") == 0,
          "none");

    unsigned o = 0, t = 0;
    CHECK(chmode_auto_marker_parse("164M/256M", &o, &t) == 0 && o == 164 && t == 256, "the marker read");
    CHECK(chmode_auto_marker_parse("", &o, &t) < 0 && chmode_auto_marker_parse("164/256", &o, &t) < 0 &&
              chmode_auto_marker_parse("164M/256Mx", &o, &t) < 0 && chmode_auto_marker_parse("256M/164M", &o, &t) < 0 &&
              chmode_auto_marker_parse(NULL, &o, &t) < 0,
          "malformed markers are none");

    /* Fits: exactly, and within the margin (an 8 MB step) either way. */
    CHECK(chmode_auto_split(172, 256, 172 * 1024, 0, 0, 8) == CHMODE_AUTO_FITS, "fits: the same");
    CHECK(chmode_auto_split(172, 256, 168960, 0, 0, 8) == CHMODE_AUTO_FITS, "fits: 165M (in K) against 172M, under a step");
    CHECK(chmode_auto_split(172, 256, 179 * 1024, 0, 0, 8) == CHMODE_AUTO_FITS, "fits: 179M, under a step");
    CHECK(chmode_auto_split(172, 256, 180 * 1024, 0, 0, 8) == CHMODE_AUTO_SET, "a whole step off: set");
    CHECK(chmode_auto_split(172, 256, 172 * 1024 + 900, 0, 0, 0) == CHMODE_AUTO_FITS &&
              chmode_auto_split(172, 256, 173 * 1024, 0, 0, 0) == CHMODE_AUTO_SET,
          "no step: within 1 MB");
    /* Needs a change: the firmware's default, no mem= at all. */
    CHECK(chmode_auto_split(172, 256, 32 * 1024, 0, 0, 8) == CHMODE_AUTO_SET, "osmem=32M: set");
    CHECK(chmode_auto_split(172, 256, 0, 0, 0, 8) == CHMODE_AUTO_SET, "no mem=: set");
    /* Marked for this target, still not in force: no second reboot. */
    CHECK(chmode_auto_split(172, 256, 32 * 1024, 172, 256, 8) == CHMODE_AUTO_STUCK, "marked, not in force: stuck");
    CHECK(chmode_auto_split(172, 256, 172 * 1024, 172, 256, 8) == CHMODE_AUTO_FITS, "marked and in force: fits");
    /* Marked for another target (a mode applied since, the stream on): set. */
    CHECK(chmode_auto_split(166, 256, 172 * 1024, 172, 256, 8) == CHMODE_AUTO_FITS, "another target within the step");
    CHECK(chmode_auto_split(140, 256, 172 * 1024, 172, 256, 8) == CHMODE_AUTO_SET, "another target: set");
    CHECK(chmode_auto_split(172, 128, 32 * 1024, 172, 256, 8) == CHMODE_AUTO_SET, "other RAM: another target");
}

/* Order on the Channels page: two channels trade cameras, everything that
 * names them follows, an analog input does not move. */
static void test_swap(const char *dir)
{
    vigil_config_t *c = load(dir, "version: 2\nmode:\n  analog: 2\n  analog_format: 720p\n  ip: 4\ncameras:\n"
                                  "  - {protocol: capture, channel: 0}\n  - {protocol: capture, channel: 1}\n"
                                  "  - {protocol: rtsp, host: 10.0.0.3, name: A}\n"
                                  "  - {protocol: rtsp, host: 10.0.0.4, name: B, enabled: false}\n");
    CHECK(c->n_cameras == 4, "loaded (%d)", c->n_cameras);
    int ids[CHANNEL_MAX];
    config_rec_ids(c, ids);
    int id2 = ids[2], id3 = ids[3];
    c->n_schedules = 1;
    memset(&c->schedule[0], 0, sizeof c->schedule[0]);
    c->schedule[0].camera = 3;
    snprintf(c->schedule[0].kind, sizeof c->schedule[0].kind, "record");
    c->n_rec_groups = 1;
    memset(&c->rec_group[0], 0, sizeof c->rec_group[0]);
    snprintf(c->rec_group[0].name, sizeof c->rec_group[0].name, "g");
    snprintf(c->rec_group[0].cameras, sizeof c->rec_group[0].cameras, "3");
    snprintf(c->rec_group[0].snap, sizeof c->rec_group[0].snap, "1,4");
    snprintf(c->ai_feed.cameras, sizeof c->ai_feed.cameras, "1,3");
    CHECK(config_swap_channels(c, 2, 3) == 0, "3 and 4 swapped");
    CHECK(!strcmp(c->ai_feed.cameras, "1,4"), "the events bar's cameras too: %s", c->ai_feed.cameras);
    CHECK(!strcmp(c->cameras[2].name, "B") && !c->cameras[2].enabled && !strcmp(c->cameras[3].name, "A") &&
              c->cameras[3].enabled,
          "the cameras with their settings");
    config_rec_ids(c, ids);
    CHECK(ids[3] == id2 && ids[2] == id3, "their recordings follow (%d %d)", ids[2], ids[3]);
    CHECK(c->schedule[0].camera == 4, "the schedule follows (%d)", c->schedule[0].camera);
    CHECK(!strcmp(c->rec_group[0].cameras, "4") && !strcmp(c->rec_group[0].snap, "1,3"), "the groups follow (%s, %s)",
          c->rec_group[0].cameras, c->rec_group[0].snap);
    CHECK(config_swap_channels(c, 3, 4) == 0 && c->n_cameras == 5 && !c->cameras[3].addr.protocol[0] &&
              !strcmp(c->cameras[4].name, "A"),
          "onto an empty channel (%d)", c->n_cameras);
    CHECK(config_swap_channels(c, 4, 3) == 0 && c->n_cameras == 4, "and back, the list as long as before");
    CHECK(config_swap_channels(c, 1, 2) < 0 && config_swap_channels(c, 0, 1) < 0, "an analog input stays");
    CHECK(config_swap_channels(c, 6, 7) < 0, "two empty channels: nothing to move");

    /* A whole new order at once: A (channel 3) to 5, B (4) to 3, the
     * empty 5 to 4; recordings, schedule and groups follow. */
    config_rec_ids(c, ids);
    int ida = ids[2], idb = ids[3];
    c->schedule[0].camera = 3;
    snprintf(c->rec_group[0].cameras, sizeof c->rec_group[0].cameras, "3,4");
    const char *na = c->cameras[2].name, *nb = c->cameras[3].name;
    char a_name[32], b_name[32];
    snprintf(a_name, sizeof a_name, "%s", na);
    snprintf(b_name, sizeof b_name, "%s", nb);
    int order[5] = { 0, 1, 3, 4, 2 };
    CHECK(config_reorder_channels(c, order, 5, 0) == 0, "reordered");
    config_rec_ids(c, ids);
    CHECK(!strcmp(c->cameras[2].name, b_name) && !c->cameras[3].addr.protocol[0] && !strcmp(c->cameras[4].name, a_name) &&
              c->n_cameras == 5,
          "3 has B, 4 empty, 5 has A (%s, %s, %d)", c->cameras[2].name, c->cameras[4].name, c->n_cameras);
    CHECK(ids[2] == idb && ids[4] == ida, "the recordings follow (%d %d)", ids[2], ids[4]);
    {
        /* The cameras alone (the test's schedule and groups are made up
         * by hand, not whole). */
        vigil_config_t *v = malloc(sizeof *v);
        schema_errors_t e = { 0 };
        config_defaults(v);
        memcpy(v->cameras, c->cameras, sizeof v->cameras);
        v->n_cameras = c->n_cameras;
        CHECK(schema_validate(&config_schema, v, &e) == 0, "the empty channel in the middle is a valid entry (%s %s)",
              e.n ? e.e[0].path : "", e.n ? e.e[0].msg : "");
        free(v);
    }
    CHECK(c->schedule[0].camera == 5 && !strcmp(c->rec_group[0].cameras, "3,5"), "schedule and groups follow (%d, %s)",
          c->schedule[0].camera, c->rec_group[0].cameras);
    int bad1[5] = { 2, 1, 0, 3, 4 }, bad2[5] = { 0, 1, 2, 2, 4 }, bad3[3] = { 0, 1, 5 };
    CHECK(config_reorder_channels(c, bad1, 5, 0) == CONFIG_REORDER_EANALOG &&
              config_reorder_channels(c, bad2, 5, 0) == CONFIG_REORDER_EORDER &&
              config_reorder_channels(c, bad3, 3, 0) == CONFIG_REORDER_EORDER && !strcmp(c->cameras[2].name, b_name),
          "an analog input moved, a channel twice, one out of range: refused, each said, nothing changed");
    /* An empty channel the mode gives an analog input (no camera set up
     * there yet) is the input's too: no IP camera takes it. */
    {
        int e = -1;
        for (int k = 0; k < c->n_cameras && e < 0; ++k)
            if (!c->cameras[k].addr.protocol[0]) e = k;
        int ip = -1;
        for (int k = 0; k < c->n_cameras && ip < 0; ++k)
            if (c->cameras[k].addr.protocol[0] && !cam_is(&c->cameras[k].addr, "capture")) ip = k;
        if (e >= 0 && ip >= 0) {
            int ord[5] = { 0, 1, 2, 3, 4 };
            ord[e] = ip;
            ord[ip] = e;
            CHECK(config_reorder_channels(c, ord, 5, e + 1) == CONFIG_REORDER_EANALOG,
                  "an IP camera into an empty channel the mode keeps for an analog input: refused");
            CHECK(config_reorder_channels(c, ord, 5, 0) == 0 && !c->cameras[ip].addr.protocol[0],
                  "... and into an empty one it does not: done");
        } else {
            CHECK(0, "the test's channels: an empty one and an IP camera (%d %d)", e, ip);
        }
    }
    free(c);
}

/* An NVR's trade (nvr_budget.h) on a board with an NT98332's figures: the
 * decoders' as measured (tools/nvt_decmem; hal_novatek.c dec_parts), 674
 * MB of video memory, the pools every layout has. */
static const hal_mem_point_t k_nt_dec[] = { { 704, 576, 3068 },    { 1280, 720, 6854 },   { 1920, 1080, 14104 },
                                            { 2560, 1440, 25112 }, { 2592, 1944, 34536 }, { 3840, 2160, 55184 },
                                            { 4000, 3000, 79913 } };
static const hal_mem_point_t k_nt_det[] = { { 704, 576, 2948 }, { 1920, 1080, 10624 } };
static const hal_mem_point_t k_nt_key[] = { { 1920, 1080, 7268 }, { 3840, 2160, 16341 }, { 4000, 3000, 21868 } };
static const hal_mem_budget_t k_nt = {
    .video_kb = 690304, .base_kb = 6120 + 4096 + 3312 + 32768, .plane_kb = 40960, .gui_kb = 8160, .zero_kb = 12800,
    .dec = NVR_FX_NT_DEC, .det_chan = k_nt_det, .n_det_chan = 2, .key = k_nt_key, .n_key = 3,
    .main_decoders = 2, .max_w = 4096, .max_h = 4096,
    .det_kb = 600, .plate_kb = 1648, .face_kb = 1024, .embed_kb = 64,
    .det_arena_kb = 7576, .plate_arena_kb = 13100, .face_arena_kb = 1007, .embed_arena_kb = 22701,
    .det_us = 15300, .plate_us = 30000, .face_us = 3600, .embed_us = 20000, .npu_us = 1000000, .analytics = 1,
};


/* The measured rates (hal_novatek.c's figures, docs/platforms/novatek.md,
 * "Decoder throughput"): an NT98332 kept up with 32 D1 tiles at 25 fps
 * and not 36 (every tile scaled at the 30 Hz tick), its engine 62 % busy
 * then; an NT98321's driver takes 20 decoder sessions. */
static void test_nvr_rates(void)
{
    hal_mem_budget_t b = k_nt;
    b.dec_pic_us = 100, b.dec_mpx_us = 1800, b.dec_busy_pct = 90, b.dec_slots = 64, b.rate_shown_only = 1;
    b.tile_hz = HAL_TICK_HZ, b.pipe_jobs_s = 1900;
    nvr_row_t r;
    nvr_row(&b, NULL, 32, NVR_RES_4MP, HAL_DISP_LIVE, &r);
    CHECK(r.fits && r.jobs_s >= 1760 && r.busy_pct >= 55 && r.busy_pct <= 90 && strstr(r.rate_note, "scaler jobs"),
          "32 D1 tiles fit, near the pipeline's limit: said (%u jobs, %u %%: %s)", r.jobs_s, r.busy_pct, r.rate_note);
    CHECK(r.analysed < 32, "the channels analysed take the engine's and pipeline's room too (%d)", r.analysed);
    nvr_row(&b, NULL, 36, NVR_RES_4MP, HAL_DISP_LIVE, &r);
    CHECK(!r.fits && strstr(r.why, "scaler jobs") && strstr(r.why, "1900"), "36 do not: %s", r.why);
    nvr_row(&b, NULL, 36, NVR_RES_4MP, HAL_DISP_MENUS, &r);
    CHECK(r.fits && r.jobs_s == (unsigned)r.analysed * HAL_CAM_FPS && r.analysed == 36,
          "menus only: nothing decoded for the screen, every channel analysed (%d, %u)", r.analysed, r.jobs_s);
    /* one 12MP camera full screen: 25 x (0.1 + 1.8 x 12) ms = 54 % (no
     * analytics counted beside it) */
    hal_mem_budget_t plain = b;
    plain.analytics = 0;
    nvr_row(&plain, NULL, 4, NVR_RES_12MP, HAL_DISP_LIVE, &r);
    CHECK(r.fits && r.busy_pct >= 50 && r.busy_pct <= 58, "a 12MP main stream full screen: %u %% of the engine",
          r.busy_pct);
    /* the NT98321's 20 sessions */
    hal_mem_budget_t n68 = b;
    n68.dec_slots = 20, n68.pipe_jobs_s = 0, n68.dec_pic_us = 30, n68.dec_mpx_us = 2170, n68.scl_mpx_s = 450;
    n68.warn_pct = 70;
    nvr_row(&n68, NULL, 32, NVR_RES_2MP, HAL_DISP_LIVE, &r);
    CHECK(!r.fits && strstr(r.why, "decoder driver takes 20"), "32 on 20 sessions: %s", r.why);
    nvr_row(&n68, NULL, 16, NVR_RES_2MP, HAL_DISP_LIVE, &r);
    CHECK(r.fits && r.analysed <= 4 && r.scl_mpx >= 190 && r.scl_mpx <= 200,
          "16 on 20 sessions: 4 left for detection at most (%d), the scaler %u Mpx/s", r.analysed, r.scl_mpx);
    /* keep-frame (tile_hz 0): each tile scaled at its camera's rate, not the tick */
    hal_mem_budget_t kf = n68;
    kf.tile_hz = 0;
    nvr_row(&kf, NULL, 16, NVR_RES_2MP, HAL_DISP_LIVE, &r);
    CHECK(r.fits && r.scl_mpx >= 158 && r.scl_mpx <= 166, "keep-frame: 16 tiles at 25 fps, the scaler %u Mpx/s",
          r.scl_mpx);
    hal_mem_budget_t kf32 = b;
    kf32.tile_hz = 0;
    nvr_row(&kf32, NULL, 36, NVR_RES_4MP, HAL_DISP_LIVE, &r);
    CHECK(r.fits && r.jobs_s <= 1900, "keep-frame: 36 D1 tiles fit the NT98332's pipeline (%u jobs: %s)", r.jobs_s,
          r.why);
    /* a playback (nvr_row_play): the NT98332's reference, 16 x 1080p25 ~830
     * Mpx/s (not real time), 4 x 4MP25 ~400 (fits) */
    nvr_row_play(&plain, NULL, 16, NVR_RES_2MP, HAL_DISP_LIVE, 16, &r);
    CHECK(r.fits && strstr(r.play_note, "16 main streams play keyframes"), "16 x 1080p: keyframes, said: %s",
          r.play_note);
    nvr_row_play(&plain, NULL, 16, NVR_RES_4MP, HAL_DISP_LIVE, 4, &r);
    CHECK(r.fits && !r.play_note[0], "4 x 4MP plays every picture (%s)", r.play_note);
    /* from sub-streams: the live grid's room, every channel of a row that fits */
    CHECK(r.play_subs == 16, "16 sub-streams play in the grid's room (%d)", r.play_subs);
    nvr_row_play(&plain, NULL, 4, NVR_RES_12MP, HAL_DISP_LIVE, 16, &r);
    unsigned with = nvr_dec_kb(&r);
    nvr_row(&plain, NULL, 4, NVR_RES_12MP, HAL_DISP_LIVE, &r);
    CHECK(with > nvr_dec_kb(&r), "16 x 12MP playback takes more memory than the live view (%u > %u)", with, nvr_dec_kb(&r));
    nvr_row(&plain, NULL, 16, NVR_RES_4MP, HAL_DISP_MENUS, &r);
    CHECK(r.fits && r.play_subs == 0, "menus only: no playback on the screen (%d)", r.play_subs);
    hal_mem_budget_t ses = plain;
    ses.dec_slots = 8;
    nvr_row_play(&ses, NULL, 4, NVR_RES_2MP, HAL_DISP_LIVE, 16, &r);
    CHECK(!r.fits && strstr(r.why, "playback of 16") && strstr(r.why, "takes 8"), "16 on 8 sessions: %s", r.why);
    nvr_row_play(&ses, NULL, 4, NVR_RES_2MP, HAL_DISP_LIVE, 1, &r);
    CHECK(r.fits && r.play_subs == 4, "4 channels on 8 sessions: 4 sub-streams (%d)", r.play_subs);
    /* the pipeline's rate caps the sub-streams as it caps the grid */
    nvr_row_play(&b, NULL, 32, NVR_RES_4MP, HAL_DISP_LIVE, 1, &r);
    CHECK(r.fits && r.play_subs >= 30 && r.play_subs <= 32, "32 channels: about every one from its sub-stream (%d)",
          r.play_subs);
    int pc[8], npc = nvr_play_counts(16, pc, 8);
    CHECK(npc == 5 && pc[0] == 1 && pc[1] == 4 && pc[2] == 9 && pc[3] == 10 && pc[4] == 16,
          "counts: the live view's grids, 2+8 among them (%d)", npc);
    int rows[] = { 4, 16 };
    npc = nvr_play_offered(&ses, NULL, rows, 2, NVR_RES_2MP, HAL_DISP_LIVE, pc, 8);
    CHECK(npc == 2 && pc[1] == 4, "offered: what a row's sessions take (%d: %d)", npc, npc > 1 ? pc[npc - 1] : 0);
    int mn, sn;
    nvr_play_limits(&plain, 16, NVR_RES_4MP, HAL_DISP_LIVE, 4, &mn, &sn);
    CHECK(mn == 4 && sn == 16, "limits: 4 main, 16 sub (%d, %d)", mn, sn);
    nvr_play_limits(&plain, 4, NVR_RES_4MP, HAL_DISP_LIVE, 9, &mn, &sn);
    CHECK(mn == 4 && sn == 4, "limits: never more than the channels (%d, %d)", mn, sn);
    /* rates never make more channels cost less */
    for (int c = 1; c < NVR_RES_N; ++c) {
        static const int cnt[] = { 4, 9, 16, 32 };
        for (size_t i = 1; i < sizeof cnt / sizeof cnt[0]; ++i) {
            nvr_row_t a, z;
            nvr_row(&plain, NULL, cnt[i - 1], (nvr_res_t)c, HAL_DISP_LIVE, &a);
            nvr_row(&plain, NULL, cnt[i], (nvr_res_t)c, HAL_DISP_LIVE, &z);
            CHECK(z.jobs_s > a.jobs_s && z.busy_pct >= a.busy_pct, "rates grow with the channels (%d: %u, %d: %u)",
                  cnt[i - 1], a.jobs_s, cnt[i], z.jobs_s);
        }
    }
}

static void test_nvr_budget(const char *dir)
{
    /* the classes and the display's choices */
    CHECK(nvr_res_parse("8mp") == NVR_RES_8MP && nvr_res_parse("12MP") == NVR_RES_12MP &&
              nvr_res_parse("") == NVR_RES_NONE && nvr_res_parse("5mp") == NVR_RES_5MP &&
              nvr_res_parse("6mp") == NVR_RES_NONE && nvr_res_w(NVR_RES_5MP) == 2592 && nvr_res_h(NVR_RES_5MP) == 1944,
          "picture classes by key: 5MP is 2592x1944");
    CHECK(nvr_res_fits(NVR_RES_5MP, 2592, 1944) && nvr_res_fits(NVR_RES_5MP, 2560, 1920) &&
              !nvr_res_fits(NVR_RES_5MP, 3840, 2160),
          "5MP: both 5MP shapes within it, a 4K camera over it");
    CHECK(nvr_res_fits(NVR_RES_4MP, 2560, 1440) && nvr_res_fits(NVR_RES_4MP, 2688, 1520) &&
              !nvr_res_fits(NVR_RES_4MP, 2592, 1944) && nvr_res_fits(NVR_RES_8MP, 3840, 2160) &&
              !nvr_res_fits(NVR_RES_8MP, 4000, 3000) && nvr_res_fits(NVR_RES_NONE, 8000, 6000),
          "a 5MP camera is over 4MP, a 4K one within 8MP, 12MP over it; no class: any");
    CHECK(nvr_disp_parse("menus") == HAL_DISP_MENUS && nvr_disp_parse("none") == HAL_DISP_NONE &&
              nvr_disp_parse("tv") == -1 && !strcmp(nvr_disp_key(HAL_DISP_LIVE), "live"),
          "local display by key");

    /* the figures between the points measured */
    for (int i = 0; i < 7; ++i)
        CHECK(nvr_dec_cost_kb(&k_nt.dec, k_nt_dec[i].w, k_nt_dec[i].h) - k_nt_dec[i].kb <= 1,
              "NT98332 %ux%u: the constants give the measured %u KiB (%u)", k_nt_dec[i].w, k_nt_dec[i].h, k_nt_dec[i].kb,
              nvr_dec_cost_kb(&k_nt.dec, k_nt_dec[i].w, k_nt_dec[i].h));
    CHECK(nvr_mem_at(k_nt_dec, 7, 1920, 1080) == 14104, "a point measured: its own (%u)",
          nvr_mem_at(k_nt_dec, 7, 1920, 1080));
    unsigned mid = nvr_mem_at(k_nt_dec, 7, 2304, 1296);   /* 3.0 MP: between 1080p and 4MP */
    CHECK(mid > 14104 && mid < 25112, "between two points: between their figures (%u)", mid);
    CHECK(nvr_mem_at(k_nt_dec, 7, 8192, 4320) > 79913 * 2, "past the last: the last two's slope on");
    CHECK(nvr_mem_at(k_nt_dec, 7, 352, 288) < 3068 && nvr_mem_at(k_nt_dec, 7, 352, 288) > 0,
          "below the first: less, never nothing (%u)", nvr_mem_at(k_nt_dec, 7, 352, 288));
    CHECK(nvr_mem_at(NULL, 0, 1920, 1080) == 0, "no table: nothing");

    /* the table's channel counts: never hard-wired to a board */
    int c[8], n = nvr_counts(36, c, 8);
    CHECK(n == 6 && c[0] == 4 && c[2] == 10 && c[4] == 32 && c[5] == 36, "36 channels: 4, 9, 10, 16, 32, 36 (%d)", n);
    n = nvr_counts(25, c, 8);
    CHECK(n == 5 && c[3] == 16 && c[4] == 25, "25: the board's own count last (%d: %d)", n, n ? c[n - 1] : 0);
    n = nvr_counts(64, c, 8);
    CHECK(n == 7 && c[6] == 64, "64: up to 64");
    n = nvr_counts(9, c, 8);
    CHECK(n == 2 && c[1] == 9, "9 channels: no 10 (%d)", n);
    n = nvr_counts(2, c, 8);
    CHECK(n == 1 && c[0] == 2, "2 channels: only 2");

    /* the classes a decoder takes */
    nvr_res_t cls[NVR_RES_N];
    CHECK(nvr_classes(&k_nt, cls, NVR_RES_N) == 5 && cls[2] == NVR_RES_5MP && cls[4] == NVR_RES_12MP,
          "NT98332: 2MP to 12MP, 5MP among them");
    hal_mem_budget_t nt68 = k_nt;
    nt68.max_w = 2560;
    nt68.max_h = 1440;
    CHECK(nvr_classes(&nt68, cls, NVR_RES_N) == 2 && cls[1] == NVR_RES_4MP,
          "a decoder of 2560x1440 at most: 2MP and 4MP (its 2560x1440 shape)");

    /* a row's decoders grow with its channels: every tile of a split of
     * them all decoded beside the main streams (no shown_only here) */
    for (int c = 1; c < NVR_RES_N; ++c) {
        static const int cnt[] = { 4, 9, 16, 32 };
        for (size_t i = 1; i < sizeof cnt / sizeof cnt[0]; ++i) {
            nvr_row_t a, z;
            nvr_row(&k_nt, NULL, cnt[i - 1], (nvr_res_t)c, HAL_DISP_LIVE, &a);
            nvr_row(&k_nt, NULL, cnt[i], (nvr_res_t)c, HAL_DISP_LIVE, &z);
            CHECK(nvr_dec_kb(&z) > nvr_dec_kb(&a) && !a.note[0], "NT98332 %s: %d channels %u KiB, %d channels %u KiB",
                  nvr_res_name((nvr_res_t)c), cnt[i - 1], nvr_dec_kb(&a), cnt[i], nvr_dec_kb(&z));
        }
    }

    /* rows: 16 channels at 8MP, the live view */
    nvr_row_t r;
    nvr_row(&k_nt, NULL, 16, NVR_RES_8MP, HAL_DISP_LIVE, &r);
    CHECK(r.fits && r.grid_kb == 16 * nvr_dec_cost_kb(&k_nt.dec, 704, 576) && r.main_kb == 2 * 55184 &&
              r.display_kb == 40960 + 8160 + 12800,
          "16 x D1 in the grid, two 4K main streams, the planes and the zero channel (%u %u %u)", r.grid_kb,
          r.main_kb, r.display_kb);
    CHECK(r.left_kb == k_nt.video_kb - nvr_dec_kb(&r), "the rest is the analytics'");
    int all = 1;
    for (int k = 0; k < NVR_KINDS; ++k) all &= r.kind[k].fits;
    CHECK(all && r.analysed == 16, "an NT98332's 674 MB: every kind, every channel analysed (%d)", r.analysed);
    CHECK(r.look_ms == 245, "16 channels share the engine: each looked at every 245 ms (%u)", r.look_ms);

    /* a board with a quarter of that: the kinds greyed, with what they need */
    hal_mem_budget_t small = k_nt;
    small.video_kb = 280 * 1024;
    nvr_row(&small, NULL, 16, NVR_RES_8MP, HAL_DISP_LIVE, &r);
    CHECK(r.fits && r.kind[NVR_K_DETECT].fits && !r.kind[NVR_K_EMBED].fits &&
              strstr(r.kind[NVR_K_EMBED].why, "MB of video memory") && strstr(r.kind[NVR_K_EMBED].why, "left"),
          "280 MB at 16 x 8MP: detection fits, face search does not (%s)", r.kind[NVR_K_EMBED].why);
    CHECK(r.kind[NVR_K_LOITER].fits == r.kind[NVR_K_DETECT].fits, "loitering goes with detection");
    nvr_row_t r2;
    nvr_row(&small, NULL, 16, NVR_RES_2MP, HAL_DISP_LIVE, &r2);
    CHECK(r2.left_kb > r.left_kb && r2.kind[NVR_K_EMBED].fits,
          "a smaller picture leaves more: face search fits at 2MP (%u > %u)", r2.left_kb, r.left_kb);
    nvr_row(&small, NULL, 32, NVR_RES_12MP, HAL_DISP_LIVE, &r2);
    CHECK(!r2.fits && strstr(r2.why, "needs 358 MB") && !r2.kind[NVR_K_DETECT].fits,
          "32 x 12MP on 280 MB: the decoders do not fit (%s)", r2.why);

    /* the local display: what each choice gives back */
    nvr_row_t live, menus, none;
    nvr_row(&small, NULL, 16, NVR_RES_8MP, HAL_DISP_LIVE, &live);
    nvr_row(&small, NULL, 16, NVR_RES_8MP, HAL_DISP_MENUS, &menus);
    nvr_row(&small, NULL, 16, NVR_RES_8MP, HAL_DISP_NONE, &none);
    CHECK(menus.left_kb == live.left_kb + live.grid_kb + live.main_kb + k_nt.plane_kb && menus.grid_kb == 0,
          "menus only: the grid, the main streams and the video plane go to the analytics");
    CHECK(none.left_kb == menus.left_kb + k_nt.gui_kb + k_nt.zero_kb,
          "no display: the UI plane and the zero channel's encoder too");
    CHECK(menus.analysed >= live.analysed && none.analysed >= menus.analysed, "more channels analysed each step");

    /* the trade saved against the one this start laid out (Mode's
     * "takes effect after the reboot") */
    CHECK(!nvr_boot_pending("8mp", "menus", 4), "before the start set it: nothing pending");
    nvr_boot_set(NVR_RES_NONE, HAL_DISP_LIVE, 16);
    CHECK(!nvr_boot_pending("", "", 16) && !nvr_boot_pending("", "menus", 16),
          "none chosen, the platform's own running: nothing pending (no display without a size)");
    CHECK(nvr_boot_pending("8mp", "live", 16) && nvr_boot_pending("", "", 9), "a size or channels saved: pending");
    nvr_boot_set(NVR_RES_8MP, HAL_DISP_MENUS, 16);
    CHECK(!nvr_boot_pending("8mp", "menus", 16) && nvr_boot_pending("8mp", "live", 16), "the display saved: pending");
    nvr_boot_set(NVR_RES_NONE, HAL_DISP_LIVE, 0);

    /* no engine: nothing offered, saying so */
    hal_mem_budget_t noeng = k_nt;
    noeng.analytics = 0;
    nvr_row(&noeng, NULL, 4, NVR_RES_2MP, HAL_DISP_LIVE, &r);
    CHECK(r.fits && !r.kind[NVR_K_DETECT].fits && strstr(r.kind[NVR_K_DETECT].why, "no engine"), "no engine");

    /* the networks' own arenas where their files are read */
    nvr_models_t m = { .embed_arena_kb = 96 * 1024 };
    nvr_row(&small, &m, 16, NVR_RES_2MP, HAL_DISP_LIVE, &r);
    CHECK(!r.kind[NVR_K_EMBED].fits, "a larger face network read from its file: face search no longer fits");

    /* an .nvtm's header */
    char path[512];
    snprintf(path, sizeof path, "%s/arena.nvtm", dir);
    FILE *f = fopen(path, "wb");
    static const unsigned char hdr[] = { 'N', 'V', 'T', 'M', 1, 0, 0, 0, 0x70, 0xb3, 0x62, 0x01 };
    if (f) {
        fwrite(hdr, 1, sizeof hdr, f);
        fclose(f);
    }
    CHECK(nvr_nvtm_arena_kb(path) == 22701, "sface-112's arena from its header (%u)", nvr_nvtm_arena_kb(path));
    unlink(path);
    CHECK(nvr_nvtm_arena_kb(path) == 0, "no file: 0");

    /* a kind the mode has no room for: the nearest mode that has */
    char need[120];
    CHECK(nvr_mode_need(&small, NULL, 16, NVR_RES_8MP, HAL_DISP_LIVE, NVR_K_DETECT, need, sizeof need) == 0,
          "detection fits 16 x 8MP: nothing needed");
    CHECK(nvr_mode_need(&small, NULL, 16, NVR_RES_8MP, HAL_DISP_LIVE, NVR_K_EMBED, need, sizeof need) == 1 &&
              strstr(need, "needs mode 16 channels at 5MP") && strstr(need, "Operation > Mode"),
          "face search at 16 x 8MP: a smaller picture first (%s)", need);
    hal_mem_budget_t tiny = k_nt;
    tiny.video_kb = 150 * 1024;
    CHECK(nvr_mode_need(&tiny, NULL, 16, NVR_RES_2MP, HAL_DISP_LIVE, NVR_K_EMBED, need, sizeof need) == 1 &&
              strstr(need, "menus only"), "at 2MP already: a display that decodes less (%s)", need);
    tiny.video_kb = 60 * 1024;
    CHECK(nvr_mode_need(&tiny, NULL, 16, NVR_RES_2MP, HAL_DISP_LIVE, NVR_K_EMBED, need, sizeof need) == -1 &&
              strstr(need, "any mode"), "no mode at all: said (%s)", need);
    /* a board with no analytics in its trade: nothing said, the platform's own reasons stand */
    {
        hal_mem_budget_t none = k_nt;
        none.analytics = 0;
        char why[NVR_KINDS][96];
        nvr_boot_set(NVR_RES_8MP, HAL_DISP_LIVE, 16);
        nvr_boot_whys(&none, why, NVR_KINDS);
        int empty = 1;
        for (int k = 0; k < NVR_KINDS; ++k) empty &= !why[k][0];
        CHECK(empty, "no analytics engine: no mode's reason in place of the platform's (%s)", why[0]);
        nvr_boot_set(NVR_RES_NONE, HAL_DISP_LIVE, 0);
    }

    /* the trade's settings survive a new row */
    config_mode_t cm;
    memset(&cm, 0, sizeof cm);
    snprintf(cm.max_res, sizeof cm.max_res, "8mp");
    snprintf(cm.display, sizeof cm.display, "menus");
    chmode_row_t row = { 0, HAL_FMT_NONE, 16, HAL_FMT_NONE };
    config_mode_set(&cm, &row);
    CHECK(cm.ip == 16 && !strcmp(cm.max_res, "8mp") && !strcmp(cm.display, "menus"),
          "a new row keeps the picture size and the display");
}

/* An SSR621Q's (hal_sigmastar.c, measured with tools/sstar_decmem): no
 * engine, only the tiles on screen decoded, the VLC buffer kept once, the
 * heap hal_init found (161788 KiB). What tools/sstar_decmem measured
 * (H.264, four 1080p output pictures held) the constants must not
 * undercount, nor overcount by more than 3%. */
static const hal_mem_point_t k_ss_measured[] = { { 704, 576, 4544 },    { 1920, 1080, 21088 }, { 2592, 1944, 33120 },
                                                 { 3840, 2160, 46800 }, { 4000, 3000, 60376 } };
static const hal_mem_budget_t k_ss = {
    .video_kb = 161788, .base_kb = 4096, .zero_kb = 1368, .dec = NVR_FX_SS_DEC, .main_decoders = 2,
    .shown_only = 1, .max_decoders = 32, .max_w = 4096, .max_h = 4096, .measured = 1,
};

static void test_nvr_sigmastar(void)
{
    for (size_t i = 0; i < sizeof k_ss_measured / sizeof k_ss_measured[0]; ++i) {
        const hal_mem_point_t *m = &k_ss_measured[i];
        unsigned c = nvr_dec_cost_kb(&k_ss.dec, m->w, m->h);
        CHECK(c >= m->kb && c <= m->kb + m->kb * 3 / 100, "SSR621Q %ux%u: %u KiB counted, %u measured", m->w, m->h, c,
              m->kb);
    }
    unsigned vlc = nvr_dec_once_kb(&k_ss.dec, 3840, 2160);
    CHECK(nvr_dec_once_kb(&k_ss.dec, 704, 576) == 0 && vlc >= 5504 - 512 && vlc < 5504,
          "the VLC buffer's growth: none at D1, a 4K camera's at 4K (%u)", vlc);
    nvr_res_t cls[NVR_RES_N];
    CHECK(nvr_classes(&k_ss, cls, NVR_RES_N) == 5 && cls[4] == NVR_RES_12MP, "SSR621Q: 2MP to 12MP");
    nvr_row_t r;
    /* 16 tiles of D1 sub-streams (16 x 4544 + an eighth: none here) with
     * one 8MP main stream decoded beside them (a still), against two 8MP
     * main streams alone (full screen and a playback), each with the
     * VLC's growth: the larger counts */
    nvr_row(&k_ss, NULL, 16, NVR_RES_8MP, HAL_DISP_LIVE, &r);
    unsigned one = nvr_dec_cost_kb(&k_ss.dec, 3840, 2160), once = nvr_dec_once_kb(&k_ss.dec, 3840, 2160);
    unsigned grid = 16 * nvr_dec_cost_kb(&k_ss.dec, 704, 576), mains = 2 * one + once;
    CHECK(r.fits && r.grid_kb == grid && r.main_kb == mains && r.side_kb == one + once &&
              nvr_dec_kb(&r) == 4096 + 1368 + grid + one + once && !r.mains_peak && !r.note[0],
          "only the tiles on screen: the grid and a still beside it (%u: grid %u, mains %u)", nvr_dec_kb(&r), r.grid_kb,
          r.main_kb);
    /* 4 tiles take less than full screen and a playback: that counts, and
     * the row says so */
    nvr_row(&k_ss, NULL, 4, NVR_RES_8MP, HAL_DISP_LIVE, &r);
    CHECK(r.fits && r.mains_peak && nvr_dec_kb(&r) == 4096 + 1368 + mains && strstr(r.note, "full screen") &&
              strstr(r.note, "4 tiles"),
          "4 at 8MP: the main streams alone (%u): %s", nvr_dec_kb(&r), r.note);
    /* a row's memory grows with its channels, or says why it does not */
    for (int c = 1; c < NVR_RES_N; ++c) {
        nvr_row_t a, z;
        static const int cnt[] = { 4, 9, 16, 32 };
        for (size_t i = 1; i < sizeof cnt / sizeof cnt[0]; ++i) {
            nvr_row(&k_ss, NULL, cnt[i - 1], (nvr_res_t)c, HAL_DISP_LIVE, &a);
            nvr_row(&k_ss, NULL, cnt[i], (nvr_res_t)c, HAL_DISP_LIVE, &z);
            CHECK(nvr_dec_kb(&z) > nvr_dec_kb(&a) || (a.mains_peak && a.note[0]),
                  "SSR621Q %s: %d channels %u KiB, %d channels %u KiB", nvr_res_name((nvr_res_t)c), cnt[i - 1],
                  nvr_dec_kb(&a), cnt[i], nvr_dec_kb(&z));
            CHECK(nvr_dec_kb(&z) >= nvr_dec_kb(&a), "SSR621Q %s: more channels never less", nvr_res_name((nvr_res_t)c));
        }
    }
    CHECK(r.left_kb == k_ss.video_kb - nvr_dec_kb(&r), "the rest free");
    CHECK(!r.analysed && !r.kind[NVR_K_DETECT].fits && strstr(r.kind[NVR_K_DETECT].why, "no engine"),
          "no engine: no kind, none analysed");
    nvr_row(&k_ss, NULL, 16, NVR_RES_12MP, HAL_DISP_LIVE, &r);
    CHECK(r.fits, "16 at 12MP fit the heap (%u of %u KiB)", nvr_dec_kb(&r), k_ss.video_kb);
    /* the SDK's mi_vdec with a real chip UUID: 4 decoders */
    hal_mem_budget_t four = k_ss;
    four.max_decoders = 4;
    nvr_row(&four, NULL, 4, NVR_RES_8MP, HAL_DISP_LIVE, &r);
    CHECK(r.fits, "4 channels on 4 decoders");
    nvr_row(&four, NULL, 9, NVR_RES_8MP, HAL_DISP_LIVE, &r);
    CHECK(!r.fits && strstr(r.why, "needs 9 decoders") && strstr(r.why, "has 4"), "9 on 4 decoders: %s", r.why);
    nvr_row(&four, NULL, 16, NVR_RES_8MP, HAL_DISP_MENUS, &r);
    CHECK(r.fits && nvr_dec_kb(&r) == 4096 + 1368, "menus only decode nothing: any count (%u)", nvr_dec_kb(&r));
    nvr_row(&four, NULL, 16, NVR_RES_8MP, HAL_DISP_NONE, &r);
    CHECK(r.fits && nvr_dec_kb(&r) == 4096, "no display: no zero channel either (%u)", nvr_dec_kb(&r));
    /* a heap too small for two 12MP main streams */
    hal_mem_budget_t small = k_ss;
    small.video_kb = 110 * 1024;
    nvr_row(&small, NULL, 4, NVR_RES_12MP, HAL_DISP_LIVE, &r);
    CHECK(!r.fits && strstr(r.why, "video memory"), "12MP on 110 MB: %s", r.why);
    nvr_row(&small, NULL, 4, NVR_RES_8MP, HAL_DISP_LIVE, &r);
    CHECK(r.fits, "8MP on 110 MB fits (%u)", nvr_dec_kb(&r));
}

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : ".";
    test_formats_and_ids();
    test_reduced_classes();
    test_catalogue();
    test_renumber();
    test_caps();
    test_zero_budget();
    test_auto_split();
    test_config(dir);
    test_retired(dir);
    test_swap(dir);
    test_analog_sub(dir);
    test_rec_ids();
    test_rec_ids_race();
    test_store(dir);
    test_nvr_budget(dir);
    test_nvr_sigmastar();
    test_nvr_rates();
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
