/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_dahua.c — Dahua's private protocol (dahua_proto.h, dahua_ctl.h,
 * source_dahua.c's URL handling): the login's hashes against published
 * vectors, the packets against captured layouts, the DHAV demuxer on
 * frames cut at every byte, with garbage and damaged frames between, the
 * events, the PTZ codes, and the control connection's reading of answers
 * in parts and of the device's own calls over a socket pair. */
#define _DEFAULT_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/time.h>

#include "cam_url.h"
#include "cJSON.h"
#include "cam_events.h"
#include "channel.h"
#include "dahua_ctl.h"
#include "dahua_proto.h"
#include "hal_capture.h"
#include "source.h"

static int g_fail, g_checks;
#define CHECK(cond, ...) do { ++g_checks; if (!(cond)) { ++g_fail; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

/* source.c lists the capture source; no HAL here. */
int hal_cap_start(int in, int ch, hal_cap_cb cb, void *user) { (void)in; (void)ch; (void)cb; (void)user; return -1; }
void hal_cap_stop(int in) { (void)in; }
int  hal_cap_sub_start(int in, hal_cap_cb cb, void *user) { (void)in; (void)cb; (void)user; return -1; }
void hal_cap_sub_stop(int in) { (void)in; }
int  hal_cap_force_idr(int in, int sub) { (void)in; (void)sub; return -1; }
void hal_cap_status(int in, hal_cap_status_t *st) { (void)in; *st = (hal_cap_status_t){ 0 }; }

static void hex(const uint8_t *p, size_t n, char *out)
{
    for (size_t i = 0; i < n; ++i) sprintf(out + 2 * i, "%02x", p[i]);
}

static void test_login(void)
{
    char g[9], body[200], h1[33];
    /* "admin" -> "6QNMIQGe": the widely published gen1 hash ([C]'s tests). */
    dh_gen1_hash("admin", g);
    CHECK(!strcmp(g, "6QNMIQGe"), "gen1(admin) %s", g);
    dh_gen1_hash("password", g);
    CHECK(!strcmp(g, "mF95aD4o"), "gen1(password) %s", g);
    dh_md5_upper("6QNMIQGe", h1);
    CHECK(!strcmp(h1, "40AF6DF1F4BF5F030A00B203ADFBB041"), "MD5(gen1) %s", h1);
    /* [C]'s known answer for the realm/random half (gen2). */
    int n = dh_login_body(body, sizeof body, "admin", "admin", "Login to ABCD", "1234567890");
    CHECK(n == 7 + 64 && !strcmp(body, "admin&&3DF03DBC9409480CF69E6EC80E7A231B40AF6DF1F4BF5F030A00B203ADFBB041"),
          "login body %s", body);
    CHECK(dh_login_body(body, 20, "admin", "admin", "r", "1") < 0, "a body that does not fit");

    uint8_t h[DH_HDR_LEN];
    char x[2 * DH_HDR_LEN + 1];
    dh_realm_request(h);
    hex(h, sizeof h, x);
    /* byte for byte [B]'s captured layout */
    CHECK(!strcmp(x, "a0010000" "0000000000000000000000000000000000000000" "050201010000a1aa"), "realm request %s", x);
    dh_login_header(h, 67);
    hex(h, sizeof h, x);
    CHECK(!strcmp(x, "a0050000" "43000000" "00000000000000000000000000000000" "050200080000a1aa"), "login header %s", x);
    dh_rpc_header(h, 7, 0x1234, 99);
    CHECK(h[0] == 0xf6 && dh_get32(h + 4) == 99 && dh_get32(h + 8) == 7 && dh_get32(h + 16) == 99 &&
          dh_get32(h + 24) == 0x1234, "rpc header");
    dh_subconn_header(h, 0xA1B2C3D4, 0);
    CHECK(h[0] == 0xf1 && h[2] == 0 && dh_get32(h + 8) == 0xA1B2C3D4 && h[12] == 1 && h[13] == 1, "subconn ch 0");
    dh_subconn_header(h, 1, 299);
    CHECK(h[2] == 1 && h[13] == 44, "subconn ch 299: (300 >> 8, 300 & 255)");

    uint8_t m[DH_HDR_LEN + 256];
    size_t ml = dh_monitor(m, sizeof m, 2, 1, 4);
    CHECK(ml == DH_HDR_LEN + 16 && m[0] == 0x11 && m[3] == 1 && dh_get32(m + 4) == 16 && m[10] == 1 && m[8] == 0 &&
          m[DH_HDR_LEN + 2] == 1, "monitor ch 2 sub of 4");
    ml = dh_monitor(m, sizeof m, 0, 0, 32);
    CHECK(ml == DH_HDR_LEN + 32 && m[8] == 1 && m[DH_HDR_LEN] == 0, "monitor of 32 channels");
    ml = dh_monitor(m, sizeof m, -1, 0, 1);
    int any = 0;
    for (size_t i = 8; i < ml; ++i) any |= m[i] && i != 3;
    CHECK(ml == DH_HDR_LEN + 16 && !any, "monitor of nothing (stop)");
    CHECK(dh_monitor(m, 40, 0, 0, 1) == 0, "monitor that does not fit");

    /* The answers. */
    const char *rr = "Realm:Login to 4K0123\r\nRandom:184467\r\n\r\n";
    char v[64];
    CHECK(dh_kv(rr, strlen(rr), "Realm", v, sizeof v) && !strcmp(v, "Login to 4K0123"), "realm %s", v);
    CHECK(dh_kv(rr, strlen(rr), "random", v, sizeof v) && !strcmp(v, "184467"), "random %s", v);
    CHECK(!dh_kv(rr, strlen(rr), "Rand", v, sizeof v) && !v[0], "no such key");
    CHECK(dh_kv("ConnectionID: 77 ", 17, "ConnectionID", v, sizeof v) && !strcmp(v, "77"), "trimmed %s", v);
    CHECK(dh_kv("A:12345", 7, "A", v, 3) && !strcmp(v, "12"), "cut to fit");

    memset(h, 0, sizeof h);
    h[0] = 0xb0;
    h[8] = 0x00, h[9] = 0x08, h[10] = 4, h[2] = 1, h[3] = 0x60;
    dh_put32(h + 16, 0xCAFE);
    dh_login_t l;
    dh_login_parse(h, &l);
    CHECK(l.result == 8 && l.session == 0xCAFE && l.channels == 260 && l.version == 6, "login answer");
    int auth;
    dh_login_error(0x0100, &auth);
    CHECK(auth == 1, "0x0100 is the password");
    dh_login_error(0x0101, &auth);
    CHECK(auth == 1, "0x0101 is the user");
    dh_login_error(0x0303, &auth);
    CHECK(auth == 0, "0x0303 is not");
}

/* ---- DHAV ---------------------------------------------------------------------------- */

static size_t frame(uint8_t *out, int type, const uint8_t *ext, size_t el, const uint8_t *pay, size_t pl, uint32_t seq)
{
    size_t total = 24 + el + pl + 8;
    memset(out, 0, 24);
    memcpy(out, "DHAV", 4);
    out[4] = (uint8_t)type;
    dh_put32(out + 8, seq);
    dh_put32(out + 12, (uint32_t)total);
    out[20] = (uint8_t)seq;
    out[22] = (uint8_t)el;
    if (el) memcpy(out + 24, ext, el);
    memcpy(out + 24 + el, pay, pl);
    memcpy(out + 24 + el + pl, "dhav", 4);
    dh_put32(out + total - 4, (uint32_t)total);
    return total;
}

typedef struct {
    int n, video, key, audio;
    vg_codec_t codec;
    int w, h, fps;
    vg_acodec_t acodec;
    unsigned arate;
    size_t bytes;
    uint32_t seqs;
} seen_t;

static void on_frame(void *user, const dhav_frame_t *f)
{
    seen_t *s = user;
    ++s->n;
    s->bytes += f->len;
    s->seqs += f->seq;
    if (f->type == DHAV_AUDIO) {
        ++s->audio;
        s->acodec = f->acodec;
        s->arate = f->arate;
        return;
    }
    ++s->video;
    s->key += f->type == DHAV_I;
    s->codec = f->codec;
    s->w = f->width, s->h = f->height, s->fps = f->fps;
}

static void test_dhav(void)
{
    static uint8_t stream[8192];
    size_t len = 0;
    static const uint8_t idr[] = { 0, 0, 0, 1, 0x40, 1, 0x0c, 0, 0, 0, 1, 0x26, 1, 0xaf, 0x11, 0x22 };
    static const uint8_t p[] = { 0, 0, 0, 1, 0x02, 1, 0xd0, 0x33 };
    static const uint8_t pcm[160] = { 0xd5 };
    static const uint8_t vext[] = { 0x80, 0, 1920 / 8, 1080 / 8, 0x81, 0, 0x0c, 25 };
    static const uint8_t aext[] = { 0x83, 1, 0x0e, 2 };
    static const uint8_t odd[] = { 0x88, 0, 0, 0, 0, 0, 0, 0, 0x96, 0, 0, 0, 0x82, 0, 0, 0, 0x00, 0x0a, 0x40, 0x06 };
    len += frame(stream + len, DHAV_I, vext, sizeof vext, idr, sizeof idr, 1);
    len += frame(stream + len, DHAV_P, NULL, 0, p, sizeof p, 2);
    len += frame(stream + len, DHAV_AUDIO, aext, sizeof aext, pcm, sizeof pcm, 3);
    len += frame(stream + len, DHAV_AUX, NULL, 0, p, sizeof p, 100);       /* not handed out */
    len += frame(stream + len, DHAV_P, odd, sizeof odd, p, sizeof p, 4);   /* extensions skipped by size */
    size_t whole = len;

    /* Whole, and cut at every byte into two feeds. */
    for (size_t cut = 0; cut <= whole; ++cut) {
        dhav_t d = { 0 };
        seen_t s = { 0 };
        dhav_feed(&d, stream, cut, on_frame, &s);
        dhav_feed(&d, stream + cut, whole - cut, on_frame, &s);
        if (s.n != 4 || s.video != 3 || s.key != 1 || s.audio != 1 || s.codec != VG_CODEC_H265 || s.w != 2560 ||
            s.h != 1600 || s.fps != 25 || s.acodec != VG_AUDIO_PCMA || s.arate != 8000 || d.bad ||
            s.bytes != sizeof idr + 2 * sizeof p + sizeof pcm || s.seqs != 1 + 2 + 3 + 4) {
            CHECK(0, "cut at %zu: %d frames %d video %d key %d audio %dx%d bad %u", cut, s.n, s.video, s.key,
                  s.audio, s.w, s.h, d.bad);
            dhav_free(&d);
            break;
        }
        dhav_free(&d);
    }
    ++g_checks;

    /* A byte at a time, garbage first and a damaged frame in the middle. */
    {
        uint8_t buf[16384];
        size_t n = 0;
        memcpy(buf, "junk DHA", 8);
        n = 8;
        n += frame(buf + n, DHAV_I, vext, sizeof vext, idr, sizeof idr, 1);
        size_t bad_at = n;
        n += frame(buf + n, DHAV_P, NULL, 0, p, sizeof p, 2);
        buf[n - 6] ^= 0xff;                                     /* its trailer's length broken */
        n += frame(buf + n, DHAV_P, NULL, 0, p, sizeof p, 3);
        dhav_t d = { 0 };
        seen_t s = { 0 };
        for (size_t i = 0; i < n; ++i) dhav_feed(&d, buf + i, 1, on_frame, &s);
        CHECK(s.video == 2 && s.key == 1 && d.bad >= 1 && s.seqs == 4, "garbage and a damaged frame: %d video, bad %u",
              s.video, d.bad);
        (void)bad_at;
        dhav_free(&d);
    }

    /* No codec extension anywhere: the first NAL unit says it. */
    {
        uint8_t buf[256];
        static const uint8_t h264[] = { 0, 0, 0, 1, 0x67, 0x42, 0, 0, 0, 1, 0x65, 0x88 };
        size_t n = frame(buf, DHAV_I, NULL, 0, h264, sizeof h264, 1);
        dhav_t d = { 0 };
        seen_t s = { 0 };
        dhav_feed(&d, buf, n, on_frame, &s);
        CHECK(s.codec == VG_CODEC_H264 && s.key == 1, "sniffed H.264");

        /* The camera set to H.265 at a smaller size, then connected again:
         * a frame without extensions takes nothing from the old stream. */
        static const uint8_t h265[] = { 0, 0, 0, 1, 0x40, 1, 0x0c, 0, 0, 0, 1, 0x26, 1, 0xaf };
        static const uint8_t sz[] = { 0x80, 0, 1920 / 8, 1080 / 8 };
        n = frame(buf, DHAV_I, sz, sizeof sz, h264, sizeof h264, 2);
        dhav_feed(&d, buf, n, on_frame, &s);
        dhav_reset(&d);
        memset(&s, 0, sizeof s);
        n = frame(buf, DHAV_I, NULL, 0, h265, sizeof h265, 3);
        dhav_feed(&d, buf, n, on_frame, &s);
        CHECK(s.codec == VG_CODEC_H265 && s.w == 0 && s.h == 0, "after a reset the codec is sniffed again (%d, %dx%d)",
              (int)s.codec, s.w, s.h);
        dhav_free(&d);
    }

    /* A length beyond any frame: skipped, the next frame still found. */
    {
        uint8_t buf[512];
        memcpy(buf, "DHAV", 4);
        memset(buf + 4, 0, 20);
        dh_put32(buf + 12, 0xFFFFFFF0u);
        size_t n = 24 + frame(buf + 24, DHAV_P, vext, sizeof vext, p, sizeof p, 9);
        dhav_t d = { 0 };
        seen_t s = { 0 };
        dhav_feed(&d, buf, n, on_frame, &s);
        CHECK(s.video == 1 && d.bad == 1 && s.codec == VG_CODEC_H265, "a huge length skipped");
        dhav_free(&d);
    }
}

/* ---- events -------------------------------------------------------------------------- */

static void test_events(void)
{
    dh_event_t e[8];
    const char *j = "{\"method\":\"client.notifyEventStream\",\"params\":{\"SID\":5,\"eventList\":["
                    "{\"Action\":\"Start\",\"Code\":\"VideoMotion\",\"Data\":{},\"Index\":0},"
                    "{\"Action\":\"Pulse\",\"Code\":\"CrossLineDetection\",\"Index\":1},"
                    "{\"Action\":\"Stop\",\"Code\":\"NewFile\",\"Index\":0},"
                    "{\"Action\":\"Start\",\"Code\":\"SmartMotionHuman\",\"Index\":0},"
                    "{\"Action\":\"Start\",\"Code\":\"VideoBlind\"},"
                    "{\"Code\":\"\"}]},\"session\":1,\"id\":0}";
    int n = dh_events_parse(j, strlen(j), e, 8);
    CHECK(n == 5, "5 events (%d)", n);
    CHECK(n > 4 && e[0].type == CH_EV_MOTION && e[0].action == CAM_EV_START && e[0].index == 0 &&
          !strcmp(e[0].code, "VideoMotion"), "VideoMotion Start");
    CHECK(n > 4 && e[1].type == CH_EV_LINE && e[1].action == CAM_EV_PULSE && e[1].index == 1, "CrossLine Pulse");
    CHECK(n > 4 && e[2].type == 0 && e[2].action == CAM_EV_STOP, "NewFile: not an alarm");
    CHECK(n > 4 && e[3].type == CH_EV_HUMAN, "SmartMotionHuman");
    CHECK(n > 4 && e[4].type == CH_EV_TAMPER && e[4].index == -1, "VideoBlind without an index");
    CHECK(dh_events_parse(j, strlen(j), e, 2) == 2, "at most max");
    const char *bare = "{\"method\":\"client.notifyEventStream\",\"params\":{\"Code\":\"AlarmLocal\",\"Action\":\"start\","
                       "\"Index\":3}}";
    n = dh_events_parse(bare, strlen(bare), e, 8);
    CHECK(n == 1 && e[0].type == CH_EV_ALARM_IN && e[0].action == CAM_EV_START && e[0].index == 3, "a bare event");
    const char *other = "{\"method\":\"client.notifyConsoleResult\",\"params\":{}}";
    CHECK(dh_events_parse(other, strlen(other), e, 8) == -1, "another call");
    CHECK(dh_events_parse("{\"method\":", 10, e, 8) == -1, "broken JSON");
    static const char *const kinds[][2] = { { "CrossRegionDetection", "intrusion" }, { "FaceDetection", "face" },
                                            { "VideoLoss", "video_loss" }, { "SmartMotionVehicle", "vehicle" } };
    for (size_t i = 0; i < sizeof kinds / sizeof kinds[0]; ++i) {
        unsigned t = dh_event_type(kinds[i][0]);
        CHECK(t && t == 1u << ch_event_bit(kinds[i][1]), "%s -> %s", kinds[i][0], kinds[i][1]);
    }
}

/* ---- PTZ ----------------------------------------------------------------------------- */

static void test_ptz(void)
{
    int a1, a2;
    double v[5] = { 0 };
    CHECK(!dh_ptz_code(v, &a1, &a2), "no move");
    v[0] = 1;
    CHECK(!strcmp(dh_ptz_code(v, &a1, &a2), "Right") && a1 == 0 && a2 == 8, "right at full speed");
    v[0] = -0.5, v[1] = 0.5;
    CHECK(!strcmp(dh_ptz_code(v, &a1, &a2), "LeftUp") && a1 == 4 && a2 == 4, "left-up: both speeds (%d %d)", a1, a2);
    v[0] = 0, v[1] = -0.2;
    CHECK(!strcmp(dh_ptz_code(v, &a1, &a2), "Down") && a2 == 2, "down slowly");
    v[1] = 0.1, v[2] = 0.6;
    CHECK(!strcmp(dh_ptz_code(v, &a1, &a2), "ZoomTele") && a2 == 5, "zoom in (pan/tilt in the dead zone)");
    v[2] = 0, v[3] = -1;
    CHECK(!strcmp(dh_ptz_code(v, &a1, &a2), "FocusNear"), "focus near");
    v[3] = 0, v[4] = 1;
    CHECK(!strcmp(dh_ptz_code(v, &a1, &a2), "IrisLarge"), "iris open");
}

/* ---- URLs, titles ---------------------------------------------------------------------- */

static void test_urls(void)
{
    char out[256];
    cam_addr_t a = cam_url("dahua://admin:pw@10.0.0.5:37777/?ch=2&stream=main"), sub;
    CHECK(cam_addr_sub(&a, &sub) == 0 && cam_stream_sub(&sub) && sub.channel == 2 && !strcmp(sub.host, "10.0.0.5") &&
          !strcmp(sub.password, "pw"), "sub of main");
    cam_addr_str(&sub, out, sizeof out);
    CHECK(!strcmp(out, "dahua://10.0.0.5:37777/?ch=2&stream=sub"), "its text: %s", out);
    a = cam_url("dahua://10.0.0.5/?stream=sub");
    CHECK(cam_addr_sub(&a, &sub) < 0, "the sub-stream has none");
    a = cam_url("dahua://u:p@cam.lan/?ch=3");
    source_t *s = source_create(&a, 0);
    CHECK(s && !strcmp(s->host, "cam.lan"), "dahua is a source");
    source_destroy(s);
    memset(&a, 0, sizeof a);
    snprintf(a.protocol, sizeof a.protocol, "dahua");
    CHECK(!source_create(&a, 0), "no host");

    dahua_ctl_t c;
    char err[64];
    a = cam_url("dahua://op:se:cret@10.1.2.3:3777/?ch=5&stream=sub");
    CHECK(dahua_ctl_init(&c, &a, NULL, err, sizeof err) == 0 &&
          !strcmp(c.user, "op") && !strcmp(c.pass, "se:cret") && c.port == 3777 && c.channel == 5 && c.stream == 1,
          "the camera's parts");
    dahua_ctl_close(&c);
    a = cam_url("rtsp://10.1.2.3:554/cam/realmonitor?channel=1");
    CHECK(dahua_ctl_init(&c, &a, NULL, err, sizeof err) == 0 &&
          c.port == 37777 && c.channel == 0 && !strcmp(c.user, "admin"), "an RTSP camera's host on 37777");
    dahua_ctl_close(&c);

    char name[32];
    cJSON *t = cJSON_Parse("[{\"Name\":\"Gate\"},{\"Name\":\"Yard\\u0001 \"}]");
    CHECK(dahua_title_parse(t, 1, name, sizeof name) == 0 && !strcmp(name, "Yard"), "title of channel 1: %s", name);
    CHECK(dahua_title_parse(t, 2, name, sizeof name) < 0, "no channel 2");
    cJSON_Delete(t);
    t = cJSON_Parse("{\"Name\":\"Door\"}");
    CHECK(dahua_title_parse(t, 0, name, sizeof name) == 0 && !strcmp(name, "Door"), "one object");
    cJSON_Delete(t);
}

/* ---- the control connection over a socket pair ---------------------------------------- */

typedef struct {
    int n;
    char last[256];
} notes_t;

static void on_note(void *user, const char *json, size_t len)
{
    notes_t *n = user;
    ++n->n;
    snprintf(n->last, sizeof n->last, "%.*s", (int)len, json);
}

static void put_rpc(int fd, uint32_t id, const char *json, size_t part)
{
    size_t len = strlen(json);
    for (size_t off = 0; off < len; off += part) {
        size_t k = len - off < part ? len - off : part;
        uint8_t h[DH_HDR_LEN];
        dh_header(h, DH_CMD_RPC, k);
        dh_put32(h + 8, id);
        dh_put32(h + 16, (uint32_t)len);
        if (write(fd, h, sizeof h) != (ssize_t)sizeof h || write(fd, json + off, k) != (ssize_t)k) return;
    }
}

static void test_ctl(void)
{
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) {
        CHECK(0, "socketpair");
        return;
    }
    dahua_ctl_t c;
    char err[96];
    notes_t notes = { 0 };
    cam_addr_t a = cam_url("dahua://admin:x@127.0.0.1/");
    dahua_ctl_init(&c, &a, NULL, err, sizeof err);
    c.fd = sv[0];
    c.notify = on_note;
    c.notify_user = &notes;
    /* Two of the device's calls in one message, then one in 7-byte parts. */
    put_rpc(sv[1], 0, "{\"method\":\"client.notifyEventStream\",\"params\":{\"eventList\":[]}}\n"
                      "{\"method\":\"client.notifyEventStream\",\"params\":{\"eventList\":[{\"Code\":\"A\"}]}}", 4096);
    put_rpc(sv[1], 9, "{\"method\":\"client.notifyEventStream\",\"params\":{\"Code\":\"B\"}}", 7);
    /* A heartbeat answer and a text answer nobody waits for: dropped. */
    uint8_t h[DH_HDR_LEN];
    dh_header(h, 0xb1, 0);
    if (write(sv[1], h, sizeof h) != (ssize_t)sizeof h) CHECK(0, "write");
    dh_header(h, DH_CMD_TEXT, 4);
    if (write(sv[1], h, sizeof h) != (ssize_t)sizeof h || write(sv[1], "A:1\n", 4) != 4) CHECK(0, "write");
    for (int i = 0; i < 20 && notes.n < 3; ++i) dahua_ctl_pump(&c, 50, err, sizeof err);
    CHECK(notes.n == 3 && strstr(notes.last, "\"B\""), "three calls of the device's (%d): %s", notes.n, notes.last);
    CHECK(net_rx_have(&c.rx) == c.pending && c.frag_len == 0, "nothing half read");

    /* A call's answer and an event behind it, in one write: the call's
     * wait reads both, takes the answer and leaves the event read. The
     * socket stays empty; the wait must not sleep on it, and the event
     * reaches the callback with no new bytes. */
    {
        char ans[96], ev[] = "{\"method\":\"client.notifyEventStream\",\"params\":{\"Code\":\"C\"}}";
        uint32_t id = c.id + 1;
        int an = snprintf(ans, sizeof ans, "{\"id\":%u,\"result\":true,\"params\":null}", id);
        uint8_t w[2 * DH_HDR_LEN + 192];
        size_t wn = 0, en = strlen(ev);
        dh_header(w, DH_CMD_RPC, (size_t)an);
        dh_put32(w + 8, id);
        dh_put32(w + 16, (uint32_t)an);
        memcpy(w + DH_HDR_LEN, ans, (size_t)an);
        wn = DH_HDR_LEN + (size_t)an;
        dh_header(w + wn, DH_CMD_RPC, en);
        dh_put32(w + wn + 16, (uint32_t)en);
        memcpy(w + wn + DH_HDR_LEN, ev, en);
        wn += DH_HDR_LEN + en;
        CHECK(write(sv[1], w, wn) == (ssize_t)wn, "one write");
        int before = notes.n;
        cJSON *doc = dahua_ctl_rpc(&c, "magicBox.getDeviceType", NULL, 0, 2, NULL, err, sizeof err);
        CHECK(doc != NULL, "the call answered: %s", doc ? "" : err);
        cJSON_Delete(doc);
        CHECK(notes.n == before && dahua_ctl_ready(&c), "the event behind the answer read, not yet handled");
        dahua_ctl_t *const cs[2] = { &c, NULL };
        int due[2] = { 0, 0 };
        struct timeval t0, t1;
        gettimeofday(&t0, NULL);
        int k = dahua_ctl_wait(cs, 2, 2000, due);
        gettimeofday(&t1, NULL);
        long ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_usec - t0.tv_usec) / 1000;
        CHECK(k == 1 && due[0] && !due[1] && ms < 500, "due at once with an empty socket (%d, %ld ms)", k, ms);
        CHECK(dahua_ctl_pump(&c, 0, err, sizeof err) == 0 && notes.n == before + 1 && strstr(notes.last, "\"C\""),
              "... and pumped to the callback: %s", notes.last);
        due[0] = 1;
        gettimeofday(&t0, NULL);
        CHECK(dahua_ctl_wait(cs, 2, 100, due) == 0 && !due[0], "then nothing due");
        gettimeofday(&t1, NULL);
        ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_usec - t0.tv_usec) / 1000;
        CHECK(ms >= 80, "and the wait waited (%ld ms)", ms);
        /* the call itself, read off the camera's end */
        uint8_t junk[512];
        while (recv(sv[1], junk, sizeof junk, MSG_DONTWAIT) > 0) {}
    }

    /* More than a pump's 64 packets in one read: what is left is due
     * without new bytes, until all are handled. */
    {
        enum { N = 100 };
        static uint8_t w[N * (DH_HDR_LEN + 80)];
        size_t wn = 0;
        for (int i = 0; i < N; ++i) {
            char ev[80];
            int en = snprintf(ev, sizeof ev, "{\"method\":\"client.notifyEventStream\",\"params\":{\"N\":%d}}", i);
            dh_header(w + wn, DH_CMD_RPC, (size_t)en);
            dh_put32(w + wn + 16, (uint32_t)en);
            memcpy(w + wn + DH_HDR_LEN, ev, (size_t)en);
            wn += DH_HDR_LEN + (size_t)en;
        }
        CHECK(write(sv[1], w, wn) == (ssize_t)wn, "a burst in one write");
        int before = notes.n, rounds = 0;
        dahua_ctl_t *const cs[1] = { &c };
        int due[1];
        while (rounds < 10 && dahua_ctl_wait(cs, 1, 1000, due)) {
            ++rounds;
            dahua_ctl_pump(&c, 0, err, sizeof err);
        }
        CHECK(notes.n == before + N && rounds >= 2, "all %d of the burst (%d) in %d pumps", N, notes.n - before, rounds);
    }

    /* The other end gone: the pump says so. */
    close(sv[1]);
    CHECK(dahua_ctl_pump(&c, 50, err, sizeof err) < 0 && c.fd < 0, "closed: %s", err);
    dahua_ctl_close(&c);
}

/* The camera's end of a send: it reads nothing for 300 ms, then all. */
typedef struct {
    int    fd;
    size_t want, got;
} slow_reader_t;

static void *slow_read(void *arg)
{
    slow_reader_t *r = arg;
    static uint8_t buf[65536];
    usleep(300 * 1000);
    while (r->got < r->want) {
        ssize_t n = read(r->fd, buf, sizeof buf);
        if (n <= 0) break;
        r->got += (size_t)n;
    }
    return NULL;
}

/* A packet larger than the socket takes before the send timeout runs
 * out: sendmsg writes part of it; the rest follows on the same
 * connection, which stays up. */
static void test_short_write(void)
{
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) {
        CHECK(0, "socketpair");
        return;
    }
    int small = 4096;
    setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof small);
    struct timeval tv = { .tv_usec = 200 * 1000 };
    setsockopt(sv[0], SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    dahua_ctl_t c;
    char err[96];
    cam_addr_t a = cam_url("dahua://admin:x@127.0.0.1/");
    dahua_ctl_init(&c, &a, NULL, err, sizeof err);
    c.fd = sv[0];
    size_t len = 256 * 1024;
    uint8_t *body = calloc(1, len), h[DH_HDR_LEN];
    dh_header(h, DH_CMD_RPC, (uint32_t)len);
    slow_reader_t r = { .fd = sv[1], .want = DH_HDR_LEN + len };
    pthread_t t;
    pthread_create(&t, NULL, slow_read, &r);
    int rc = dahua_ctl_send(&c, h, body, len);
    pthread_join(t, NULL);
    CHECK(rc == 0 && c.fd == sv[0] && r.got == DH_HDR_LEN + len, "a short write: the rest sent (%d, %zu of %zu bytes)",
          rc, r.got, DH_HDR_LEN + len);
    free(body);
    close(sv[1]);
    dahua_ctl_close(&c);
}

/* DHIP (dahua_proto.h): the header, the second global.login's password per
 * encryption, its refusals; the expected hashes worked out apart, in
 * Python's hashlib, as [C] dahua_logon_modes.py and [D] build them. */
static void test_dhip(void)
{
    uint8_t h[DH_HDR_LEN];
    dh_dhip_header(h, 0x11223344, 7, 120);
    CHECK(dh_get32(h) == 0x20 && !memcmp(h + 4, "DHIP", 4) && dh_get32(h + 8) == 0x11223344 && dh_get32(h + 12) == 7 &&
          dh_get32(h + 16) == 120 && dh_get32(h + 20) == 0 && dh_get32(h + 24) == 120 && dh_get32(h + 28) == 0,
          "DHIP header");
    CHECK(dh_is_dhip(h) && dh_dhip_len(h) == 120, "DHIP header recognised, its length");
    h[24] = h[25] = 0;
    CHECK(dh_dhip_len(h) == 120, "no message length: the package's");
    dh_rpc_header(h, 1, 2, 3);
    CHECK(!dh_is_dhip(h), "DVRIP's f6 is not DHIP");
    char pw[96];
    CHECK(dh_rpc_password(pw, sizeof pw, "Default", "admin", "pass word!", "Login to ABC123", "12345678") == 32 &&
          !strcmp(pw, "CC93F9B0B8E058C698E44D38C30297C2"), "Default %s", pw);
    CHECK(dh_rpc_password(pw, sizeof pw, NULL, "admin", "pass word!", "Login to ABC123", "12345678") == 32 &&
          !strcmp(pw, "CC93F9B0B8E058C698E44D38C30297C2"), "no encryption named: Default");
    CHECK(dh_rpc_password(pw, sizeof pw, "OldDigest", "admin", "admin", "r", "1") == 8 && !strcmp(pw, "6QNMIQGe"),
          "OldDigest: gen1 %s", pw);
    CHECK(dh_rpc_password(pw, sizeof pw, "Plain", "admin", "x y", "r", "1") == 3 && !strcmp(pw, "x y"), "Plain");
    CHECK(dh_rpc_password(pw, sizeof pw, "Basic", "admin", "pass word!", "r", "1") > 0 &&
          !strcmp(pw, "YWRtaW46cGFzcyB3b3JkIQ=="), "Basic %s", pw);
    CHECK(dh_rpc_password(pw, sizeof pw, "2DCode", "admin", "a", "r", "1") < 0, "an encryption not made: -1");
    CHECK(dh_rpc_password(pw, 8, "Default", "admin", "a", "r", "1") < 0, "no room: -1");
    int auth;
    CHECK(strstr(dh_rpc_login_error(DH_RPC_LOCKED, &auth), "locked") && auth, "locked: auth");
    CHECK(strstr(dh_rpc_login_error(DH_RPC_UNINIT, &auth), "initialised") && !auth, "not initialised: not auth");
    CHECK(strstr(dh_rpc_login_error(268632085, &auth), "password") && auth, "any other refusal: the password");

    cam_addr_t a;
    char why[96], out[160];
    CHECK(cam_addr_from_url("dahua://admin:pw@10.0.0.9:37777/?ch=1&stream=sub&transport=dhip", &a, why, sizeof why) == 0 &&
          !strcmp(a.transport, "dhip") && a.channel == 1, "transport=dhip read (%s)", why);
    cam_addr_str(&a, out, sizeof out);
    CHECK(!strcmp(out, "dahua://10.0.0.9:37777/?ch=1&stream=sub&transport=dhip"), "... and written: %s", out);
    CHECK(cam_addr_from_url("dahua://10.0.0.9/?transport=rtsp", &a, why, sizeof why) < 0, "transport=rtsp refused: %s", why);
    CHECK(cam_addr_from_url("dahua://10.0.0.9/", &a, why, sizeof why) == 0 && !strcmp(a.transport, "auto"),
          "none: auto");
    cam_addr_str(&a, out, sizeof out);
    CHECK(!strstr(out, "transport"), "auto not written: %s", out);
}

int main(void)
{
    test_login();
    test_dhav();
    test_events();
    test_ptz();
    test_urls();
    test_ctl();
    test_short_write();
    test_dhip();
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
