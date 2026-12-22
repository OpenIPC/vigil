/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_nvt_audio.c — the pure parts of the Novatek sound (nvt_audio_pcm.c):
 * the volume's gain, the stereo mixed to mono, the playback devices as
 * the kernel lists them. */
#include <stdio.h>
#include <string.h>

#include "nvt_audio_pcm.h"

static int g_fail, g_checks;
#define CHECK(cond, ...) do { ++g_checks; if (!(cond)) { ++g_fail; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static void test_gain(void)
{
    CHECK(nvt_ao_gain(0, 0) == 0, "0 is silent");
    CHECK(nvt_ao_gain(80, 1) == 0, "mute is silent");
    CHECK(nvt_ao_gain(100, 0) == 32768, "100 unchanged");
    CHECK(nvt_ao_gain(150, 0) == 32768, "never above unchanged");
    /* 80: -10 dB, 0.3162 */
    CHECK(nvt_ao_gain(80, 0) == 10362, "80 is -10 dB: %u", nvt_ao_gain(80, 0));
    unsigned prev = 0;
    int mono = 1;
    for (unsigned v = 1; v <= 100; ++v) {
        unsigned g = nvt_ao_gain(v, 0);
        if (g < prev) mono = 0;
        prev = g;
    }
    CHECK(mono, "the gain rises with the volume");
}

static void test_mono(void)
{
    const int16_t st[] = { 1000, 3000, -32768, -32768, 32767, 32767, 100, -100 };
    int16_t m[4];
    nvt_ao_mono(st, 4, 32768, m);
    CHECK(m[0] == 2000 && m[1] == -32768 && m[2] == 32767 && m[3] == 0, "unity: %d %d %d %d", m[0], m[1], m[2],
          m[3]);
    nvt_ao_mono(st, 4, 16384, m);
    CHECK(m[0] == 1000 && m[1] == -16384 && m[2] == 16383 && m[3] == 0, "half: %d %d %d %d", m[0], m[1], m[2],
          m[3]);
    nvt_ao_mono(st, 4, 0, m);
    CHECK(!m[0] && !m[1] && !m[2] && !m[3], "silent");
}

static void test_vg_info(void)
{
    /* an NT98332 NVR's (open_kflow_audio) */
    const char *t =
        "#type  chip dev_no: kdrv_engine  sample_rate   bit_width   type,  channel_num  bitclk_ratio  queue  op_mode Description\n"
        "   RX     0      0: 0x00006000          8000          16      0,            2            32     16   master\n"
        "   LB     0      4: 0x00006010          8000          16      0,            1            32     16   master tx(0x7000)\n"
        "   TX     0      0: 0x00007000          8000          16      0,            2            32     16   master \n"
        "   TX     0      4: 0x00007004         48000          16      0,            1            64     16   master HDMI\n"
        "#  type: 0(mono) 1(stereo)\n";
    nvt_ao_dev_t d[4];
    int n = nvt_ao_vg_info(t, d, 4);
    CHECK(n == 2, "two TX devices: %d", n);
    CHECK(n == 2 && d[0].dev == 0 && d[0].rate == 8000 && !d[0].hdmi, "DAI0 at 8 kHz");
    CHECK(n == 2 && d[1].dev == 4 && d[1].rate == 48000 && d[1].hdmi, "the HDMI port at 48 kHz");
    CHECK(nvt_ao_vg_info(t, d, 1) == 1, "at most max");
    CHECK(nvt_ao_vg_info("", d, 4) == 0, "none");
}

static void test_slots(void)
{
    /* an NT98321 DVR's tree: SSP1 16-channel TDM records and plays, SSP6 (HDMI) plays */
    const int ssp[4] = { 1, 6, -1, -1 }, pb[4] = { 1, 1, 0, 0 }, rate[4] = { 8000, 8000, 8000, 8000 };
    nvt_ao_dev_t d[4];
    int n = nvt_ao_slots(ssp, pb, rate, d, 4);
    CHECK(n == 2 && d[0].dev == 0 && !d[0].hdmi && d[1].dev == 1 && d[1].hdmi && d[1].rate == 8000,
          "device 0 the TDM port, 1 HDMI at the record rate");
    const int ssp2[4] = { 6, -1, -1, -1 }, pb2[4] = { 1, 0, 0, 0 };
    n = nvt_ao_slots(ssp2, pb2, rate, d, 4);
    CHECK(n == 1 && d[0].dev == 0 && d[0].hdmi, "HDMI only");
    const int pb3[4] = { 0, 1, 0, 0 };
    n = nvt_ao_slots(ssp, pb3, rate, d, 4);
    CHECK(n == 1 && d[0].dev == 0 && d[0].hdmi, "a slot that does not play is no device");
}

/* hal_audio_pick's choice over the boards' devices */
static void test_pick(void)
{
    unsigned r, c;
    /* NA51068 DVR: both devices take the record rate */
    const nvt_ao_dev_t d68[] = { { 0, 8000, 0 }, { 1, 8000, 1 } };
    nvt_ao_pick(d68, 2, 8000, &r, &c);
    CHECK(r == 8000 && c == 1, "NA51068, a stock 8 kHz camera: as it comes");
    nvt_ao_pick(d68, 2, 48000, &r, &c);
    CHECK(r == 8000 && c == 1, "NA51068, a 48 kHz camera: down to 8 kHz once");
    nvt_ao_pick(d68, 2, 16000, &r, &c);
    CHECK(r == 8000 && c == 1, "NA51068, 16 kHz: 8 kHz");
    /* NA51103 NVR: DAI0 at 8 kHz (the ES8310), DAI5 HDMI at 48 kHz */
    const nvt_ao_dev_t d03[] = { { 0, 8000, 0 }, { 4, 48000, 1 } };
    nvt_ao_pick(d03, 2, 8000, &r, &c);
    CHECK(r == 8000 && c == 1, "NA51103, 8 kHz: as it comes, the HAL x6 for HDMI");
    nvt_ao_pick(d03, 2, 48000, &r, &c);
    CHECK(r == 48000 && c == 1, "NA51103, 48 kHz: as it comes for HDMI");
    nvt_ao_pick(d03, 2, 16000, &r, &c);
    CHECK(r == 48000 && c == 1, "NA51103, 16 kHz: HDMI's rate, nothing lost there");
    nvt_ao_pick(d03, 0, 16000, &r, &c);
    CHECK(r == 48000 && c == 2, "no device: the core's default");
}

static void test_gain_mono(void)
{
    const int16_t in[] = { 1000, -32768, 32767 };
    int16_t out[3];
    nvt_ao_gain_mono(in, 3, 32768, out);
    CHECK(out[0] == 1000 && out[1] == -32768 && out[2] == 32767, "unity");
    nvt_ao_gain_mono(in, 3, 16384, out);
    CHECK(out[0] == 500 && out[1] == -16384 && out[2] == 16383, "half: %d %d %d", out[0], out[1], out[2]);
}

/* A second of a device's life in blocks of 40 ms: what it takes. */
static int run(nvt_ao_health_t *h, long long *now, int blocks, unsigned taken)
{
    int last = NVT_AO_SAME;
    for (int i = 0; i < blocks; ++i) {
        *now += 40;
        int r = nvt_ao_wrote(h, *now, 0, taken, 320 - taken, 8000);
        if (r != NVT_AO_SAME) last = r;
    }
    return last;
}

static void test_health(void)
{
    static const nvt_ao_dev_t line = { .dev = 0, .hdmi = 0, .rate = 8000 }, hdmi = { .dev = 5, .hdmi = 1, .rate = 8000 };
    const nvt_ao_dev_t *d[2] = { &line, &hdmi };
    nvt_ao_health_t l = { 0 }, t = { 0 };
    const nvt_ao_health_t *h[2] = { &l, &t };
    long long now = 1000;
    CHECK(nvt_ao_pacer(d, h, 2) == 1, "both up: HDMI paces");
    /* a block dropped now and then is no failure */
    for (int i = 0; i < 100; ++i) {
        CHECK(run(&t, &now, 2, 0) == NVT_AO_SAME, "two blocks refused: still up");
        CHECK(run(&t, &now, 1, 320) == NVT_AO_SAME && t.state == NVT_AO_UP, "then taken");
    }
    /* stuck without waiting: down within a second */
    long long at = now;
    CHECK(run(&t, &now, 30, 0) == NVT_AO_FAILED && t.state == NVT_AO_DOWN, "nothing taken: failed, said once");
    CHECK(t.at - at >= NVT_AO_STUCK_MS - 40 && t.at - at <= NVT_AO_STUCK_MS + 80, "after %lld ms", t.at - at);
    CHECK(l.state == NVT_AO_UP && nvt_ao_pacer(d, h, 2) == 0, "the line out plays on and paces");
    CHECK(run(&t, &now, 5, 320) == NVT_AO_SAME && t.state == NVT_AO_DOWN, "down: writes count for nothing");
    CHECK(!nvt_ao_due(&t, t.at + NVT_AO_RETRY_MS - 1) && nvt_ao_due(&t, t.at + NVT_AO_RETRY_MS), "tried again in 10 s");
    /* on trial: it takes its ring's 640 ms, then nothing: down, not said */
    now = t.at + NVT_AO_RETRY_MS;
    nvt_ao_trial(&t, now);
    CHECK(nvt_ao_pacer(d, h, 2) == 0, "on trial: the line out still paces");
    CHECK(run(&t, &now, 16, 320) == NVT_AO_SAME && t.state == NVT_AO_TRIAL, "a ring filled is not playing yet");
    CHECK(run(&t, &now, 30, 0) == NVT_AO_SAME && t.state == NVT_AO_DOWN, "still stuck: down again, nothing said");
    /* one that dribbles is not back either */
    nvt_ao_trial(&t, now);
    CHECK(run(&t, &now, 80, 60) == NVT_AO_SAME && t.state == NVT_AO_DOWN, "a fifth of the sound taken: down again");
    /* it plays: back, and paces */
    nvt_ao_trial(&t, now);
    CHECK(run(&t, &now, 30, 320) == NVT_AO_BACK && t.state == NVT_AO_UP && nvt_ao_pacer(d, h, 2) == 1, "back: HDMI paces");
    /* the pacing device waits: two pushes of 500 ms in vain */
    CHECK(nvt_ao_wrote(&t, now += 500, 500, 0, 320, 8000) == NVT_AO_SAME, "one push timed out: not yet");
    CHECK(nvt_ao_wrote(&t, now += 500, 500, 0, 320, 8000) == NVT_AO_FAILED, "two: failed");
    /* the line out fails outright; both down */
    CHECK(nvt_ao_fail(&l, now) == 1 && nvt_ao_fail(&l, now) == 0, "failed: news once");
    CHECK(nvt_ao_pacer(d, h, 2) == -1, "every output down: none paces");
    nvt_ao_trial(&l, now);
    CHECK(nvt_ao_pacer(d, h, 2) == 0, "the only one, on trial: it paces");
}

int main(void)
{
    test_gain();
    test_mono();
    test_vg_info();
    test_slots();
    test_pick();
    test_gain_mono();
    test_health();
    printf("nvt_audio: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail != 0;
}
