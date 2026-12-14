/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_talk.c — talking to the cameras (talk.h): G.711 encoding, XM's
 * OPTalk messages and audio frames, the RTSP back channel's SDP, RTP
 * packets, and the sessions with fake backends: one talker per channel,
 * the pacing, the idle timeout, the tail sent at the end, a camera
 * without talk, a camera changed under a talker, the next talker waiting
 * for the last one's stop. */
#define _DEFAULT_SOURCE
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "cam_url.h"
#include "audio_dec.h"
#include "audio_enc.h"
#include "hal_capture.h"
#include "rtsp_client.h"
#include "talk.h"

static int g_fail, g_checks;
#define CHECK(cond, ...) do { ++g_checks; if (!(cond)) { ++g_fail; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

int  hal_cap_start(int in, int ch, hal_cap_cb cb, void *user) { (void)in; (void)ch; (void)cb; (void)user; return -1; }
void hal_cap_stop(int in) { (void)in; }
int  hal_cap_sub_start(int in, hal_cap_cb cb, void *user) { (void)in; (void)cb; (void)user; return -1; }
void hal_cap_sub_stop(int in) { (void)in; }
int  hal_cap_force_idr(int in, int sub) { (void)in; (void)sub; return -1; }
void hal_cap_status(int in, hal_cap_status_t *st) { (void)in; *st = (hal_cap_status_t){ 0 }; }

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* ---- the encodings --------------------------------------------------------------------- */

static void test_g711_enc(void)
{
    int bad_a = 0, bad_u = 0;
    for (int c = 0; c < 256; ++c) {
        if (g711_alaw_enc(g711_alaw((uint8_t)c)) != c) ++bad_a;
        if (c != 0x7F && g711_ulaw_enc(g711_ulaw((uint8_t)c)) != c) ++bad_u;   /* 0x7F is -0: 0xFF */
    }
    CHECK(!bad_a && !bad_u, "every G.711 code decoded and encoded again is itself (A %d, u %d wrong)", bad_a, bad_u);
    CHECK(g711_ulaw_enc(g711_ulaw(0x7F)) == 0xFF, "u-law -0 becomes +0");
    double worst_a = 0, worst_u = 0;
    for (int v = -32768; v < 32768; v += 7) {
        double a = fabs((double)g711_alaw(g711_alaw_enc((int16_t)v)) - v) / (fabs(v) + 128);
        double u = fabs((double)g711_ulaw(g711_ulaw_enc((int16_t)v)) - v) / (fabs(v) + 128);
        if (a > worst_a) worst_a = a;
        if (u > worst_u) worst_u = u;
    }
    CHECK(worst_a < 0.07 && worst_u < 0.07, "G.711's error within its segment's step (A %.3f, u %.3f)", worst_a,
          worst_u);
    CHECK(g711_alaw_enc(0) == 0xD5 && g711_ulaw_enc(0) == 0xFF, "silence: D5 / FF");
    CHECK(g711_alaw_enc(32767) == 0xAA && g711_alaw_enc(-32768) == 0x2A, "A-law's ends: %02X %02X",
          g711_alaw_enc(32767), g711_alaw_enc(-32768));
    CHECK(g711_ulaw_enc(32767) == 0x80 && g711_ulaw_enc(-32768) == 0x00, "u-law's ends: %02X %02X",
          g711_ulaw_enc(32767), g711_ulaw_enc(-32768));
    int16_t pcm[3] = { 0, 1000, -1000 };
    uint8_t out[3];
    CHECK(g711_encode(VG_AUDIO_PCMA, pcm, 3, out) == 0 && out[0] == 0xD5, "g711_encode A-law");
    CHECK(g711_encode(VG_AUDIO_AAC, pcm, 3, out) < 0, "g711_encode: no AAC");
}

static void test_netip_msgs(void)
{
    char b[256];
    int n = talk_netip_body(b, sizeof b, 0x1A, "Claim", VG_AUDIO_PCMA);
    CHECK(n > 0 && !strcmp(b, "{\"Name\":\"OPTalk\",\"OPTalk\":{\"Action\":\"Claim\",\"AudioFormat\":"
                              "{\"EncodeType\":\"G711_ALAW\"}},\"SessionID\":\"0x0000001A\"}"),
          "OPTalk Claim: %s", b);
    talk_netip_body(b, sizeof b, 1, "Start", VG_AUDIO_PCMU);
    CHECK(strstr(b, "\"Start\"") && strstr(b, "G711_ULAW"), "OPTalk Start, u-law: %s", b);
    CHECK(talk_netip_body(b, 20, 1, "Stop", VG_AUDIO_PCMA) < 0, "OPTalk too long for the buffer");

    uint8_t g[320], f[8 + 320];
    memset(g, 0xD5, sizeof g);
    size_t fl = talk_netip_frame(f, VG_AUDIO_PCMA, g, sizeof g);
    CHECK(fl == 328 && f[0] == 0 && f[1] == 0 && f[2] == 1 && f[3] == 0xFA && f[4] == 14 && f[5] == 2 &&
          f[6] == 0x40 && f[7] == 0x01 && f[8] == 0xD5, "0x1FA frame: codec 14, rate 2, 320 bytes LE");
    talk_netip_frame(f, VG_AUDIO_PCMU, g, 160);
    CHECK(f[4] == 10 && f[6] == 160 && f[7] == 0, "u-law frame: codec 10");

    vg_acodec_t c = VG_AUDIO_NONE;
    CHECK(talk_netip_formats("{\"Name\":\"TalkAudioFormat\",\"Ret\":100,\"TalkAudioFormat\":{\"TalkAudio\":["
                             "{\"BitRate\":64,\"EncodeType\":\"G711_ULAW\",\"SampleBit\":8,\"SampleRate\":8000}]}}",
                             &c) == 0 && c == VG_AUDIO_PCMU, "TalkAudioFormat: u-law only");
    CHECK(talk_netip_formats("{\"TalkAudioFormat\":[{\"EncodeType\":\"G711_ULAW\"},{\"EncodeType\":\"G711_ALAW\"}]}",
                             &c) == 0 && c == VG_AUDIO_PCMA, "TalkAudioFormat: both, A-law");
    CHECK(talk_netip_formats("{\"TalkAudioFormat\":[{\"EncodeType\":\"AAC\"}]}", &c) == 1, "TalkAudioFormat: AAC only");
    CHECK(talk_netip_formats("{\"Ret\":100}", &c) == -1, "no TalkAudioFormat");
    CHECK(talk_netip_has_talk("{\"SystemFunction\":{\"PreviewFunction\":{\"Talk\":true}}}") == 1, "Talk true");
    CHECK(talk_netip_has_talk("{\"SystemFunction\":{\"PreviewFunction\":{\"Talk\":false,\"Tour\":true}}}") == 0,
          "Talk false");
    CHECK(talk_netip_has_talk("{\"SystemFunction\":{}}") == -1 && talk_netip_has_talk("garbage") == -1,
          "Talk not said");
}

static void test_backchannel_sdp(void)
{
    rtsp_backchannel_t bc;
    const char *onvif =
        "v=0\r\no=- 1 1 IN IP4 10.0.0.2\r\ns=cam\r\nt=0 0\r\na=control:*\r\n"
        "m=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\na=control:trackID=0\r\na=recvonly\r\n"
        "m=audio 0 RTP/AVP 8\r\na=rtpmap:8 PCMA/8000\r\na=control:trackID=1\r\na=recvonly\r\n"
        "m=audio 0 RTP/AVP 0 8\r\na=control:trackID=2\r\na=rtpmap:0 PCMU/8000\r\na=sendonly\r\n";
    CHECK(rtsp_parse_backchannel(onvif, "rtsp://10.0.0.2/live/", &bc) == 0 && bc.codec == VG_AUDIO_PCMU &&
          bc.pt == 0 && bc.rate == 8000 && !strcmp(bc.control, "rtsp://10.0.0.2/live/trackID=2"),
          "the sendonly track, its first format: %d %s", bc.pt, bc.control);
    const char *dyn = "m=audio 0 RTP/AVP 97 98\r\na=rtpmap:97 PCMA/16000\r\na=rtpmap:98 PCMA/8000\r\n"
                      "a=sendonly\r\na=control:rtsp://cam/back\r\n";
    CHECK(rtsp_parse_backchannel(dyn, "rtsp://cam/", &bc) == 0 && bc.pt == 98 && bc.codec == VG_AUDIO_PCMA &&
          !strcmp(bc.control, "rtsp://cam/back"), "16 kHz skipped, the 8 kHz dynamic one taken");
    const char *aac = "m=audio 0 RTP/AVP 97\r\na=rtpmap:97 MPEG4-GENERIC/16000/1\r\na=sendonly\r\n";
    CHECK(rtsp_parse_backchannel(aac, "rtsp://cam/", &bc) == 1 && !strcmp(bc.other, "MPEG4-GENERIC/16000/1"),
          "an AAC back channel: %s", bc.other);
    const char *none = "m=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\n"
                       "m=audio 0 RTP/AVP 0\r\na=recvonly\r\n";
    CHECK(rtsp_parse_backchannel(none, "rtsp://cam/", &bc) == -1, "no sendonly track: none");
    CHECK(rtsp_parse_backchannel("m=audio 0 RTP/AVP 8\na=sendonly\n", "rtsp://cam/x", &bc) == 0 &&
          bc.codec == VG_AUDIO_PCMA && !strcmp(bc.control, "rtsp://cam/x"), "LF only, static 8, no control");

    uint8_t pkt[12 + 4], pl[4] = { 1, 2, 3, 4 };
    size_t n = talk_rtp_packet(pkt, 8, 1, 0x1234, 0xA0B0C0D0, 0x01020304, pl, 4);
    CHECK(n == 16 && pkt[0] == 0x80 && pkt[1] == 0x88 && pkt[2] == 0x12 && pkt[3] == 0x34 && pkt[4] == 0xA0 &&
          pkt[7] == 0xD0 && pkt[8] == 1 && pkt[11] == 4 && pkt[12] == 1, "RTP header");
}

/* ---- sessions with a fake backend -------------------------------------------------------- */

typedef struct {
    pthread_mutex_t lock;
    int  opens, closes, probes;
    int  refuse;                    /* open: 1 no talk */
    int  fail_after;                /* send: fail after this many frames (0 never) */
    int  open_ms;                   /* open takes */
    long long first_ms, last_ms;    /* when the first and last frames went */
    long long close_ms;
    int  frames;
    uint8_t data[8000 * 10];
    size_t  n;
} fake_t;

static fake_t g_fake = { .lock = PTHREAD_MUTEX_INITIALIZER };

static void *f_create(const cam_addr_t *cam, const volatile int *quit, char *err, size_t cap)
{
    (void)cam;
    (void)err;
    (void)cap;
    return (void *)quit;
}
static void f_destroy(void *l) { (void)l; }
static int  f_probe(void *l, vg_acodec_t *codec, char *err, size_t cap)
{
    (void)l;
    pthread_mutex_lock(&g_fake.lock);
    ++g_fake.probes;
    int r = g_fake.refuse;
    pthread_mutex_unlock(&g_fake.lock);
    if (r) snprintf(err, cap, "no speaker");
    *codec = VG_AUDIO_PCMA;
    return r ? 1 : 0;
}
static int f_open(void *l, vg_acodec_t *codec, unsigned *frame, char *err, size_t cap)
{
    const volatile int *quit = l;
    pthread_mutex_lock(&g_fake.lock);
    int r = g_fake.refuse, ms = g_fake.open_ms;
    pthread_mutex_unlock(&g_fake.lock);
    for (int i = 0; i < ms / 10 && !*quit; ++i) usleep(10000);
    if (r) {
        snprintf(err, cap, "no speaker");
        return 1;
    }
    pthread_mutex_lock(&g_fake.lock);
    ++g_fake.opens;
    pthread_mutex_unlock(&g_fake.lock);
    *codec = VG_AUDIO_PCMA;
    *frame = 160;
    return 0;
}
static int f_send(void *l, const uint8_t *g711, size_t n, char *err, size_t cap)
{
    (void)l;
    pthread_mutex_lock(&g_fake.lock);
    long long t = now_ms();
    if (!g_fake.frames) g_fake.first_ms = t;
    g_fake.last_ms = t;
    ++g_fake.frames;
    if (g_fake.n + n <= sizeof g_fake.data) {
        memcpy(g_fake.data + g_fake.n, g711, n);
        g_fake.n += n;
    }
    int fail = g_fake.fail_after && g_fake.frames >= g_fake.fail_after;
    pthread_mutex_unlock(&g_fake.lock);
    if (fail) snprintf(err, cap, "camera went away");
    return fail ? -1 : 0;
}
static int  f_poll(void *l, char *err, size_t cap) { (void)l; (void)err; (void)cap; return 0; }
static void f_close(void *l)
{
    (void)l;
    pthread_mutex_lock(&g_fake.lock);
    ++g_fake.closes;
    g_fake.close_ms = now_ms();
    pthread_mutex_unlock(&g_fake.lock);
}

static const talk_drv_t k_fake = { "fake", f_create, f_destroy, f_probe, f_open, f_send, f_poll, f_close };

static void fake_reset(void)
{
    pthread_mutex_lock(&g_fake.lock);
    g_fake.opens = g_fake.closes = g_fake.probes = g_fake.refuse = g_fake.fail_after = g_fake.open_ms = 0;
    g_fake.frames = 0;
    g_fake.n = 0;
    g_fake.first_ms = g_fake.last_ms = g_fake.close_ms = 0;
    pthread_mutex_unlock(&g_fake.lock);
}

static int fake_get(int *field)
{
    pthread_mutex_lock(&g_fake.lock);
    int v = *field;
    pthread_mutex_unlock(&g_fake.lock);
    return v;
}

static talk_sstate_t wait_state(talk_sess_t *s, talk_sstate_t want, int ms)
{
    talk_status_t st;
    for (int i = 0; i < ms / 10; ++i) {
        talk_status(s, &st);
        if (st.state == want) return st.state;
        usleep(10000);
    }
    talk_status(s, &st);
    return st.state;
}

/* `ms` of a 500 Hz tone at `rate`, in 20 ms writes, at real time. */
static void speak(talk_sess_t *s, unsigned rate, int ms, int burst)
{
    int16_t buf[48000 / 50];
    unsigned per = rate / 50;
    static double ph;
    for (int t = 0; t < ms; t += 20) {
        for (unsigned i = 0; i < per; ++i) {
            buf[i] = (int16_t)(8000 * sin(ph));
            ph += 2 * M_PI * 500 / rate;
        }
        talk_write(s, buf, per, rate);
        if (!burst) usleep(20000);
    }
}

static double tone_of(const uint8_t *a, size_t n)
{
    int cross = 0;
    for (size_t i = 1; i < n; ++i) cross += (g711_alaw(a[i - 1]) < 0) != (g711_alaw(a[i]) < 0);
    return n ? cross / 2.0 / (n / 8000.0) : 0;
}

static void test_sessions(void)
{
    talk_set_drivers(&k_fake, &k_fake);
    talk_camera_t cams[4];
    memset(cams, 0, sizeof cams);
    cams[0].addr = cam_url("netip://admin:x@cam1/");
    cams[1].addr = cam_url("rtsp://cam2/live");
    cams[2].addr = cam_url("capture:0");
    cams[3].addr = cam_url("rtsp://cam4/live");
    for (int i = 0; i < 4; ++i) {
        snprintf(cams[i].mode, sizeof cams[i].mode, "auto");
        cams[i].enabled = 1;
    }
    snprintf(cams[3].mode, sizeof cams[3].mode, "off");
    CHECK(talk_backend_for(&cams[0]) == TALK_BACKEND_NETIP && talk_backend_for(&cams[1]) == TALK_BACKEND_ONVIF &&
          talk_backend_for(&cams[2]) == TALK_BACKEND_NONE && talk_backend_for(&cams[3]) == TALK_BACKEND_NONE,
          "backends: netip, onvif, none for capture, none when off");
    talk_camera_t t = cams[1];
    snprintf(t.mode, sizeof t.mode, "netip");
    CHECK(talk_backend_for(&t) == TALK_BACKEND_NETIP, "talk: netip on an RTSP camera");
    t = cams[0];
    snprintf(t.mode, sizeof t.mode, "onvif");
    CHECK(talk_backend_for(&t) == TALK_BACKEND_NONE, "talk: onvif on a netip:// camera: none");
    talk_apply(cams, 4);

    talk_info_t in;
    CHECK(talk_info(0, &in, 0) == 0 && in.state == TALK_UNKNOWN && in.backend == TALK_BACKEND_NETIP, "unknown first");
    CHECK(talk_info(2, &in, 1) == 0 && in.state == TALK_OFF, "capture: off");
    CHECK(talk_info(9, &in, 0) < 0, "no channel 10");
    talk_info(0, &in, 1);
    for (int i = 0; i < 100 && in.state == TALK_PROBING; ++i) {
        usleep(10000);
        talk_info(0, &in, 0);
    }
    CHECK(in.state == TALK_READY && in.codec == VG_AUDIO_PCMA && fake_get(&g_fake.probes) == 1, "probed: ready, A-law");

    /* One talker; the second is told who. */
    fake_reset();
    talk_sess_t *a = NULL, *b = NULL;
    char who[64];
    CHECK(talk_open(0, "admin (web 10.0.0.5)", &a, who, sizeof who) == TALK_OK && a, "open");
    CHECK(talk_open(0, "guard (screen)", &b, who, sizeof who) == TALK_EBUSY && !b && !strcmp(who, "admin (web 10.0.0.5)"),
          "busy: %s", who);
    CHECK(talk_open(2, "x", &b, who, sizeof who) == TALK_ENOTALK, "capture: no talk (%s)", who);
    CHECK(talk_open(3, "x", &b, who, sizeof who) == TALK_ENOTALK && strstr(who, "off"), "off: %s", who);
    talk_info(0, &in, 0);
    CHECK(in.busy && !strcmp(in.owner, "admin (web 10.0.0.5)"), "info: busy, the owner");
    CHECK(wait_state(a, TALK_S_TALKING, 1000) == TALK_S_TALKING, "talking");

    /* A second of tone at 16 kHz, written in bursts of 100 ms: paced out
     * at 20 ms a frame, a second long, 500 Hz at 8 kHz. */
    long long t0 = now_ms();
    for (int k = 0; k < 10; ++k) {
        speak(a, 16000, 100, 1);
        usleep(100000);
    }
    talk_close(a);
    for (int i = 0; i < 200 && !fake_get(&g_fake.closes); ++i) usleep(10000);
    pthread_mutex_lock(&g_fake.lock);
    long long span = g_fake.last_ms - g_fake.first_ms;
    double hz = tone_of(g_fake.data + 800, g_fake.n > 1600 ? g_fake.n - 1600 : 0);
    int frames = g_fake.frames, closes = g_fake.closes;
    size_t got = g_fake.n;
    pthread_mutex_unlock(&g_fake.lock);
    CHECK(closes == 1 && frames >= 48 && frames <= 51 && got >= 7680, "1 s of voice: %d frames, %zu bytes", frames, got);
    CHECK(span >= 900 && span <= 1200, "paced: first to last frame %lld ms (written in %lld ms bursts)", span,
          now_ms() - t0);
    CHECK(fabs(hz - 500) < 15, "the tone is 500 Hz at the camera: %.1f", hz);
    talk_info(0, &in, 0);
    CHECK(!in.busy, "free again");

    /* The idle timeout: a talker that says nothing for TALK_IDLE_MS. */
    fake_reset();
    CHECK(talk_open(0, "quiet", &a, who, sizeof who) == TALK_OK, "open (quiet)");
    speak(a, 8000, 100, 1);
    talk_sstate_t s = wait_state(a, TALK_S_ENDED, TALK_IDLE_MS + 2000);
    talk_status_t st;
    talk_status(a, &st);
    CHECK(s == TALK_S_ENDED && strstr(st.error, "no sound"), "idle: ended (%s)", st.error);
    CHECK(talk_write(a, (int16_t[1]){ 0 }, 1, 8000) < 0, "write after the end: -1");
    talk_info(0, &in, 0);
    CHECK(!in.busy, "idle: the channel is free");
    talk_close(a);

    /* The camera fails while talking. */
    fake_reset();
    g_fake.fail_after = 5;
    CHECK(talk_open(0, "x", &a, who, sizeof who) == TALK_OK, "open (failing camera)");
    speak(a, 8000, 400, 0);
    talk_status(a, &st);
    CHECK(st.state == TALK_S_ENDED && strstr(st.error, "went away"), "camera failure ends it: %s", st.error);
    talk_close(a);

    /* A camera without talk: the open says so, and then the channel. */
    fake_reset();
    g_fake.refuse = 1;
    CHECK(talk_open(1, "x", &a, who, sizeof who) == TALK_OK, "open (no talk)");
    talk_status(a, &st);
    CHECK(wait_state(a, TALK_S_ENDED, 1000) == TALK_S_ENDED, "no talk: ended");
    talk_status(a, &st);
    CHECK(strstr(st.error, "no speaker") != NULL, "... why: %s", st.error);
    talk_close(a);
    talk_info(1, &in, 0);
    CHECK(in.state == TALK_NONE, "channel 2: none");
    CHECK(talk_open(1, "x", &a, who, sizeof who) == TALK_ENOTALK && strstr(who, "no speaker"), "then refused: %s", who);

    /* The camera changed under a talker. */
    fake_reset();
    CHECK(talk_open(0, "x", &a, who, sizeof who) == TALK_OK, "open (changed)");
    wait_state(a, TALK_S_TALKING, 1000);
    cams[0].addr = cam_url("netip://admin:x@cam9/");
    talk_apply(cams, 4);
    talk_status(a, &st);
    CHECK(st.state == TALK_S_ENDED && strstr(st.error, "changed"), "camera changed: %s", st.error);
    talk_close(a);
    for (int i = 0; i < 300 && fake_get(&g_fake.closes) < 1; ++i) usleep(10000);

    /* A talker connecting while the last one's stop is under way waits
     * for it; a release while connecting sends what was said. */
    fake_reset();
    CHECK(talk_open(0, "first", &a, who, sizeof who) == TALK_OK, "open (first)");
    wait_state(a, TALK_S_TALKING, 1000);
    speak(a, 8000, 300, 1);                         /* 300 ms queued */
    talk_close(a);
    long long closed = now_ms();
    CHECK(talk_open(0, "second", &b, who, sizeof who) == TALK_OK, "the second at once: %s", who);
    speak(b, 8000, 100, 1);
    CHECK(wait_state(b, TALK_S_TALKING, 2000) == TALK_S_TALKING, "the second talks");
    pthread_mutex_lock(&g_fake.lock);
    long long first_closed = g_fake.close_ms;
    int opens = g_fake.opens;
    pthread_mutex_unlock(&g_fake.lock);
    CHECK(opens == 2 && first_closed && first_closed - closed >= 200, "it opened after the first's tail and stop (%lld ms)",
          first_closed - closed);
    talk_close(b);
    for (int i = 0; i < 300 && fake_get(&g_fake.closes) < 2; ++i) usleep(10000);

    fake_reset();
    g_fake.open_ms = 300;
    CHECK(talk_open(0, "tap", &a, who, sizeof who) == TALK_OK, "open (a tap)");
    speak(a, 8000, 100, 1);
    talk_close(a);                                  /* still connecting */
    for (int i = 0; i < 200 && !fake_get(&g_fake.closes); ++i) usleep(10000);
    CHECK(fake_get(&g_fake.frames) == 5, "a tap released while connecting still goes: %d frames",
          fake_get(&g_fake.frames));

    talk_shutdown();
    CHECK(talk_open(0, "late", &a, who, sizeof who) == TALK_EDOWN, "after shutdown: refused");
}

int main(void)
{
    test_g711_enc();
    test_netip_msgs();
    test_backchannel_sdp();
    test_sessions();
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
