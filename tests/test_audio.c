/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_audio.c — the cameras' sound: formats, RTP and NETIP audio, the
 * audio's timestamps on the video's clock. */
#define _DEFAULT_SOURCE
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "alsa_pick.h"
#include "cam_url.h"
#include "audio_dec.h"
#include "audio_fmt.h"
#include "av_sync.h"
#include "resample.h"
#include "hal_capture.h"
#include "rtp_audio.h"
#include "rtsp_client.h"
#include "source.h"

static int g_fail, g_checks;
#define CHECK(cond, ...) do { ++g_checks; if (!(cond)) { ++g_fail; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

/* The capture source is linked in with the others; no inputs here. */
int  hal_cap_start(int in, int ch, hal_cap_cb cb, void *user) { (void)in; (void)ch; (void)cb; (void)user; return -1; }
void hal_cap_stop(int in) { (void)in; }
int  hal_cap_sub_start(int in, hal_cap_cb cb, void *user) { (void)in; (void)cb; (void)user; return -1; }
void hal_cap_sub_stop(int in) { (void)in; }
int  hal_cap_force_idr(int in, int sub) { (void)in; (void)sub; return -1; }
void hal_cap_status(int in, hal_cap_status_t *st) { (void)in; *st = (hal_cap_status_t){ 0 }; }

/* ---- formats --------------------------------------------------------------- */

static void test_formats(void)
{
    aac_asc_t a;
    static const uint8_t lc16[] = { 0x14, 0x08 };       /* AAC LC, 16 kHz, mono */
    CHECK(aac_asc_parse(lc16, 2, &a) == 0 && a.aot == 2 && a.rate == 16000 && a.channels == 1 &&
          a.frame_len == 1024, "ASC 1408: LC 16 kHz mono (%u %u %u %u)", a.aot, a.rate, a.channels, a.frame_len);
    static const uint8_t lc48s[] = { 0x11, 0x90 };      /* LC, 48 kHz, stereo */
    CHECK(aac_asc_parse(lc48s, 2, &a) == 0 && a.rate == 48000 && a.channels == 2, "ASC 1190: 48 kHz stereo");
    static const uint8_t he[] = { 0x2B, 0x92, 0x08, 0x00 };  /* SBR (5), 22050 core ... explicit */
    CHECK(aac_asc_parse(he, 4, &a) == 0 && a.aot == 5, "ASC with explicit SBR");
    CHECK(aac_asc_parse(lc16, 1, &a) < 0, "ASC too short");
    uint8_t asc[2];
    CHECK(aac_asc_make(2, 8000, 1, asc) == 2 && asc[0] == 0x15 && asc[1] == 0x88, "ASC made for 8 kHz: %02X%02X",
          asc[0], asc[1]);
    CHECK(aac_asc_make(2, 12345, 1, asc) < 0, "no ASC for 12345 Hz");

    /* ADTS: LC (profile 1), 16 kHz (index 8), mono, 100 bytes, no CRC */
    uint8_t adts[7] = { 0xFF, 0xF1, (uint8_t)(1 << 6 | 8 << 2), (uint8_t)(1 << 6), 0, 0, 0xFC };
    size_t fl = 100, hl, got;
    adts[3] |= (uint8_t)(fl >> 11);
    adts[4] = (uint8_t)(fl >> 3);
    adts[5] = (uint8_t)((fl & 7) << 5 | 0x1F);
    CHECK(adts_parse(adts, 7, &hl, &got, asc) == 0 && hl == 7 && got == 100 && asc[0] == 0x14 && asc[1] == 0x08,
          "ADTS header: %zu/%zu %02X%02X", hl, got, asc[0], asc[1]);
    adts[1] = 0xF0;
    CHECK(adts_parse(adts, 7, &hl, &got, asc) == 0 && hl == 9, "ADTS with CRC: 9 bytes");
    uint8_t notadts[7] = { 0x12, 0x34 };
    CHECK(adts_parse(notadts, 7, &hl, &got, asc) < 0, "not ADTS");

    vg_audio_info_t ai = { .codec = VG_AUDIO_AAC, .rate = 16000, .channels = 1, .config = { 0x14, 0x08 }, .config_len = 2 };
    CHECK(aac_au_samples(&ai) == 1024, "an AAC AU: 1024 samples");
    ai.rate = 32000;                                    /* HE-AAC given at its output rate */
    CHECK(aac_au_samples(&ai) == 2048, "HE-AAC at twice the core's rate: 2048");

    /* Opus TOC: config 1 (SILK NB 20 ms), code 0 -> 960; CELT FB 20 ms
     * (config 31) code 1 (two frames) -> 1920; code 3 with 3 frames of
     * 2.5 ms (config 16) -> 360. */
    uint8_t op[3] = { 1 << 3 };
    CHECK(opus_packet_samples(op, 1) == 960, "Opus SILK 20 ms: %u", opus_packet_samples(op, 1));
    op[0] = 31 << 3 | 1;
    CHECK(opus_packet_samples(op, 1) == 1920, "Opus CELT 2x20 ms");
    op[0] = 16 << 3 | 3;
    op[1] = 3;
    CHECK(opus_packet_samples(op, 2) == 360, "Opus CELT 3x2.5 ms");
    op[1] = 63;
    CHECK(opus_packet_samples(op, 2) == 0, "Opus over 120 ms: malformed");
    CHECK(opus_packet_samples(op, 0) == 0, "Opus empty");
    op[0] = 1 << 3 | 4;
    CHECK(opus_packet_stereo(op, 1), "Opus stereo bit");

    /* NETIP codes */
    CHECK(netip_audio_codec(14) == VG_AUDIO_PCMA && netip_audio_codec(10) == VG_AUDIO_PCMU &&
          netip_audio_codec(22) == VG_AUDIO_PCMU && netip_audio_codec(26) == VG_AUDIO_AAC &&
          netip_audio_codec(0x30) == VG_AUDIO_OPUS && netip_audio_codec(13) == VG_AUDIO_NONE, "NETIP codec codes");
    CHECK(netip_audio_code(VG_AUDIO_PCMA) == 14 && netip_audio_code(VG_AUDIO_PCMU) == 10 &&
          netip_audio_code(VG_AUDIO_AAC) == 26, "NETIP codes sent");
    CHECK(netip_audio_rate(2) == 8000 && netip_audio_rate(4) == 16000 && netip_audio_rate(9) == 48000 &&
          netip_audio_rate(200) == 0, "NETIP rate codes");
    CHECK(netip_audio_rate_code(8000) == 2 && netip_audio_rate_code(16000) == 4 && netip_audio_rate_code(48000) == 9 &&
          netip_audio_rate_code(12345) == 0, "NETIP rate codes sent");
    char t[48];
    vg_audio_info_t g = { .codec = VG_AUDIO_PCMA, .rate = 8000, .channels = 1 };
    audio_info_text(&g, t, sizeof t);
    CHECK(!strcmp(t, "G.711A 8000 Hz mono"), "info text: %s", t);
}

/* ---- SDP -------------------------------------------------------------------- */

static void test_sdp(void)
{
    rtp_audio_fmt_t f;
    char other[48];
    CHECK(rtp_audio_fmt(&f, 8, NULL, NULL, other, sizeof other) == 1 && f.info.codec == VG_AUDIO_PCMA &&
          f.info.rate == 8000 && f.info.channels == 1, "static PT 8: PCMA");
    CHECK(rtp_audio_fmt(&f, 0, NULL, NULL, other, sizeof other) == 1 && f.info.codec == VG_AUDIO_PCMU, "static PT 0");
    CHECK(rtp_audio_fmt(&f, 97, "PCMU/16000", NULL, other, sizeof other) == 1 && f.info.codec == VG_AUDIO_PCMU &&
          f.info.rate == 16000, "PCMU/16000");
    CHECK(rtp_audio_fmt(&f, 97, "MPEG4-GENERIC/16000/1",
                        "streamtype=5;profile-level-id=15;mode=AAC-hbr;config=1408;SizeLength=13;IndexLength=3;"
                        "IndexDeltaLength=3;Profile=1",
                        other, sizeof other) == 1 &&
              f.info.codec == VG_AUDIO_AAC && f.info.rate == 16000 && f.info.channels == 1 && f.sizelength == 13 &&
              f.indexlength == 3 && f.indexdeltalength == 3 && f.info.config_len == 2 && f.info.config[0] == 0x14,
          "AAC-hbr fmtp");
    CHECK(rtp_audio_fmt(&f, 97, "MPEG4-GENERIC/16000/1", "streamtype=5;mode=AAC-hbr;sizelength=13", other,
                        sizeof other) == 0, "AAC without config: not taken");
    CHECK(rtp_audio_fmt(&f, 111, "opus/48000/2", "sprop-stereo=1", other, sizeof other) == 1 &&
              f.info.codec == VG_AUDIO_OPUS && f.info.rate == 48000 && f.info.channels == 2, "opus stereo");
    CHECK(rtp_audio_fmt(&f, 111, "opus/48000/2", NULL, other, sizeof other) == 1 && f.info.channels == 1,
          "opus mono by default");
    CHECK(rtp_audio_fmt(&f, 98, "G726-32/8000", NULL, other, sizeof other) == 0 && !strcmp(other, "G726-32/8000"),
          "G.726: named, not taken (%s)", other);
    CHECK(rtp_audio_fmt(&f, 99, "MP4A-LATM/90000", "cpresent=0", other, sizeof other) == 0, "LATM not taken");

    rtsp_t r;
    rtsp_init(&r, "cam", 0, NULL, NULL, "/live");
    const char *sdp = "v=0\r\no=- 1 1 IN IP4 1.2.3.4\r\ns=x\r\nt=0 0\r\na=control:*\r\n"
                      "m=audio 0 RTP/AVP 98 8\r\na=rtpmap:98 G726-32/8000\r\na=control:trackID=1\r\n"
                      "m=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\n"
                      "a=fmtp:96 packetization-mode=1;sprop-parameter-sets=Z0IAH5WoFAFuQA==,aM48gA==\r\n"
                      "a=control:trackID=0\r\n";
    CHECK(rtsp_parse_sdp(&r, sdp, "rtsp://cam/live/") == 0 && r.codec == VG_CODEC_H264 && r.sprop_n == 2 &&
              !strcmp(r.control, "rtsp://cam/live/trackID=0"),
          "audio first, video second: video %d, %s", r.codec, r.control);
    CHECK(r.audio_found && r.afmt.info.codec == VG_AUDIO_PCMA && r.afmt.pt == 8 &&
              !strcmp(r.acontrol, "rtsp://cam/live/trackID=1"),
          "the second audio format (PCMA) taken, G.726 skipped: %d %s", r.afmt.info.codec, r.acontrol);
    sdp = "v=0\r\nm=video 0 RTP/AVP 96\r\na=rtpmap:96 H265/90000\r\na=control:rtsp://cam/v\r\n"
          "m=audio 0 RTP/AVP 98\r\na=rtpmap:98 G726-32/8000\r\na=control:a\r\n";
    CHECK(rtsp_parse_sdp(&r, sdp, "rtsp://cam/live") == 0 && r.codec == VG_CODEC_H265 && !r.audio_found &&
              !strcmp(r.audio_other, "G726-32/8000") && !strcmp(r.control, "rtsp://cam/v"),
          "only G.726: video alone, the codec named (%s)", r.audio_other);
    sdp = "v=0\r\nm=audio 0 RTP/AVP 0\r\na=control:a\r\n";
    CHECK(rtsp_parse_sdp(&r, sdp, "rtsp://cam/live") < 0 && r.fail == SRC_FAIL_CODEC, "audio only: no video");
    rtsp_free(&r);
}

/* ---- RTP ---------------------------------------------------------------------- */

typedef struct {
    int      n;
    size_t   len[64];
    uint32_t ts[64];
    unsigned samples[64];
    int      discont[64];
    uint8_t  first[64];
} frames_t;

static void collect(void *user, const uint8_t *frame, size_t len, uint32_t ts, unsigned samples, int discont)
{
    frames_t *f = user;
    if (f->n >= 64) return;
    f->len[f->n] = len;
    f->ts[f->n] = ts;
    f->samples[f->n] = samples;
    f->discont[f->n] = discont;
    f->first[f->n] = len ? frame[0] : 0;
    ++f->n;
}

static size_t rtp(uint8_t *b, int pt, int marker, uint16_t seq, uint32_t ts, const uint8_t *pl, size_t n)
{
    b[0] = 0x80;
    b[1] = (uint8_t)(pt | (marker ? 0x80 : 0));
    b[2] = (uint8_t)(seq >> 8);
    b[3] = (uint8_t)seq;
    b[4] = (uint8_t)(ts >> 24);
    b[5] = (uint8_t)(ts >> 16);
    b[6] = (uint8_t)(ts >> 8);
    b[7] = (uint8_t)ts;
    memset(b + 8, 0x11, 4);
    memcpy(b + 12, pl, n);
    return 12 + n;
}

static void test_depay(void)
{
    rtp_audio_fmt_t f;
    audio_depay_t d;
    frames_t got = { 0 };
    uint8_t pkt[4096], pl[2048];

    /* G.711: 160 samples a packet, a lost packet flags the next frame */
    rtp_audio_fmt(&f, 8, NULL, NULL, NULL, 0);
    audio_depay_init(&d, &f);
    memset(pl, 0xD5, 160);
    for (int i = 0; i < 4; ++i) {
        if (i == 2) continue;
        size_t n = rtp(pkt, 8, 0, (uint16_t)(100 + i), 1000u + 160u * (unsigned)i, pl, 160);
        CHECK(audio_depay_push(&d, pkt, n, collect, &got) == 0, "G.711 packet %d", i);
    }
    CHECK(got.n == 3 && got.len[0] == 160 && got.samples[0] == 160 && got.ts[2] == 1480 && !got.discont[1] &&
              got.discont[2] && d.lost == 1,
          "G.711: 3 frames, the one after the gap flagged (%d)", got.n);
    size_t n = rtp(pkt, 0, 0, 104, 0, pl, 160);
    CHECK(audio_depay_push(&d, pkt, n, collect, &got) < 0, "another payload type: refused");
    CHECK(audio_depay_push(&d, pkt, 5, collect, &got) < 0, "too short: refused");
    audio_depay_free(&d);

    /* AAC-hbr: two AUs in one packet (13-bit size, 3-bit index), then one
     * AU over three packets */
    rtp_audio_fmt(&f, 97, "MPEG4-GENERIC/16000/1", "mode=AAC-hbr;config=1408;sizelength=13;indexlength=3;indexdeltalength=3",
                  NULL, 0);
    audio_depay_init(&d, &f);
    memset(&got, 0, sizeof got);
    size_t s1 = 100, s2 = 120;
    pl[0] = 0;
    pl[1] = 32;                                      /* two 16-bit headers */
    pl[2] = (uint8_t)(s1 >> 5);
    pl[3] = (uint8_t)(s1 << 3);
    pl[4] = (uint8_t)(s2 >> 5);
    pl[5] = (uint8_t)(s2 << 3);
    memset(pl + 6, 0xA1, s1);
    memset(pl + 6 + s1, 0xB2, s2);
    n = rtp(pkt, 97, 1, 1, 5000, pl, 6 + s1 + s2);
    CHECK(audio_depay_push(&d, pkt, n, collect, &got) == 0, "AAC: two AUs");
    CHECK(got.n == 2 && got.len[0] == s1 && got.len[1] == s2 && got.first[0] == 0xA1 && got.first[1] == 0xB2 &&
              got.ts[0] == 5000 && got.ts[1] == 5000 + 1024 && got.samples[0] == 1024,
          "AAC: two AUs, timestamps a frame apart (%d: %zu %zu)", got.n, got.len[0], got.len[1]);
    size_t big = 3000, part = 1200;
    for (int i = 0; i < 3; ++i) {
        size_t take = i < 2 ? part : big - 2 * part;
        pl[0] = 0;
        pl[1] = 16;
        pl[2] = (uint8_t)(big >> 5);
        pl[3] = (uint8_t)(big << 3);
        memset(pl + 4, 0xC0 + i, take);
        n = rtp(pkt, 97, i == 2, (uint16_t)(2 + i), 7048, pl, 4 + take);
        CHECK(audio_depay_push(&d, pkt, n, collect, &got) == 0, "AAC fragment %d", i);
    }
    CHECK(got.n == 3 && got.len[2] == big && got.first[2] == 0xC0 && got.ts[2] == 7048,
          "AAC: one AU over three packets (%d, %zu)", got.n, got.n > 2 ? got.len[2] : 0);
    /* a fragment lost: the AU is dropped, the next one flagged */
    for (int i = 0; i < 3; ++i) {
        if (i == 1) continue;
        size_t take = i < 2 ? part : big - 2 * part;
        pl[0] = 0;
        pl[1] = 16;
        pl[2] = (uint8_t)(big >> 5);
        pl[3] = (uint8_t)(big << 3);
        n = rtp(pkt, 97, i == 2, (uint16_t)(5 + i), 9096, pl, 4 + take);
        audio_depay_push(&d, pkt, n, collect, &got);
    }
    CHECK(got.n == 3, "AAC: an AU missing a fragment is dropped (%d)", got.n);
    pl[0] = 0;
    pl[1] = 16;
    pl[2] = (uint8_t)(s1 >> 5);
    pl[3] = (uint8_t)(s1 << 3);
    n = rtp(pkt, 97, 1, 8, 11144, pl, 4 + s1);
    audio_depay_push(&d, pkt, n, collect, &got);
    CHECK(got.n == 4 && got.discont[3], "AAC: the next AU flagged");
    pl[1] = 200;                                     /* headers longer than the packet */
    n = rtp(pkt, 97, 1, 9, 12168, pl, 10);
    CHECK(audio_depay_push(&d, pkt, n, collect, &got) < 0 && got.n == 4, "AAC: bad header length refused");
    audio_depay_free(&d);

    /* Opus: a packet a frame, its length from the TOC */
    rtp_audio_fmt(&f, 111, "opus/48000/2", NULL, NULL, 0);
    audio_depay_init(&d, &f);
    memset(&got, 0, sizeof got);
    pl[0] = 31 << 3;                                 /* CELT FB 20 ms */
    memset(pl + 1, 0x55, 60);
    n = rtp(pkt, 111, 1, 1, 960, pl, 61);
    CHECK(audio_depay_push(&d, pkt, n, collect, &got) == 0 && got.n == 1 && got.samples[0] == 960 &&
              got.len[0] == 61,
          "Opus: one packet, 960 samples");
    pl[0] = 16 << 3 | 3;
    pl[1] = 60;
    n = rtp(pkt, 111, 1, 2, 1920, pl, 2);
    CHECK(audio_depay_push(&d, pkt, n, collect, &got) < 0 && got.n == 1, "Opus: malformed TOC refused");
    audio_depay_free(&d);
}

/* ---- timestamps ------------------------------------------------------------------ */

static uint64_t ntp_of(double secs)
{
    return (uint64_t)(secs * 4294967296.0);
}

static void test_av_sync(void)
{
    av_sync_t s;
    uint64_t pts;
    av_sync_init(&s, 8000);
    CHECK(av_sync_audio(&s, 1234, 1000000, &pts) < 0, "no video yet: no pts");

    /* Arrival: video RTP 90000 at pts 1 s arrives at mono 50 s; audio
     * arriving 40 ms later lands 40 ms after it, and is counted on by its
     * own clock from there (jitter in its arrival does not move it). */
    av_sync_video(&s, 90000, 1000000, 50000000);
    CHECK(av_sync_audio(&s, 777, 50040000, &pts) == 0 && pts == 1040000, "arrival: %llu", (unsigned long long)pts);
    CHECK(av_sync_audio(&s, 777 + 160, 50090000, &pts) == 0 && pts == 1060000,
          "counted by samples, not by arrival: %llu", (unsigned long long)pts);
    /* a jump of the audio's clock far from arrival: anchored again */
    CHECK(av_sync_audio(&s, 777 + 8000 * 30, 50100000, &pts) == 0 && pts == 1100000, "a jump: anchored again %llu",
          (unsigned long long)pts);

    /* Sender reports: video RTP 180000 is wall 1000.0 s, audio RTP 50000
     * is wall 1000.5 s. The audio frame of RTP 50000 + 8000 (1 s later:
     * wall 1001.5 s) is video RTP 180000 + 1.5 s = 315000. With the
     * newest video frame RTP 270000 at pts 2 s, that is pts 2.5 s,
     * whatever the arrival says (within the slip). */
    av_sync_init(&s, 8000);
    av_sync_video(&s, 270000, 2000000, 10000000);
    av_sync_sr(&s, 0, ntp_of(1000.0), 180000);
    av_sync_sr(&s, 1, ntp_of(1000.5), 50000);
    CHECK(av_sync_audio(&s, 58000, 10300000, &pts) == 0 && pts > 2499000 && pts < 2501000 && s.by_sr,
          "by the sender reports: %llu", (unsigned long long)pts);
    /* The RTP clocks wrap: video RTP near 2^32 */
    av_sync_init(&s, 16000);
    av_sync_video(&s, 0xFFFFFF00u + 900, 5000000, 1000000);
    av_sync_sr(&s, 0, ntp_of(500.0), 0xFFFFFF00u);
    av_sync_sr(&s, 1, ntp_of(500.0), 0xFFFFFFF0u);
    /* audio RTP 0xFFFFFFF0 + 160 (10 ms later, wrapped) is video RTP
     * 0xFFFFFF00 + 900 (the newest video frame, pts 5 s) */
    CHECK(av_sync_audio(&s, 0xFFFFFFF0u + 160u, 1000000, &pts) == 0 && pts > 4999000 && pts < 5001000,
          "across the wrap: %llu", (unsigned long long)pts);
    /* reports a minute off what arrives: not trusted */
    av_sync_init(&s, 8000);
    av_sync_video(&s, 90000, 1000000, 1000000);
    av_sync_sr(&s, 0, ntp_of(100.0), 90000);
    av_sync_sr(&s, 1, ntp_of(160.0), 0);
    CHECK(av_sync_audio(&s, 0, 1020000, &pts) == 0 && pts == 1020000 && !s.by_sr, "reports a minute off: arrival %llu",
          (unsigned long long)pts);

    /* NETIP: counted by samples from the first arrival */
    av_clock_t c = { 0 };
    CHECK(av_clock_stamp(&c, 320, 8000, 7000000) == 7000000, "first frame: its arrival");
    CHECK(av_clock_stamp(&c, 320, 8000, 7055000) == 7040000, "then 40 ms on, whatever the arrival");
    CHECK(av_clock_stamp(&c, 320, 8000, 9000000) == 9000000, "a gap: anchored again");

    /* RTCP: a compound RR + SR */
    uint8_t p[8 + 28] = { 0x80, 201, 0, 1, 1, 2, 3, 4, 0x80, 200, 0, 6, 9, 9, 9, 9,
                          0x00, 0x00, 0x03, 0xE8, 0x80, 0, 0, 0, 0x12, 0x34, 0x56, 0x78 };
    uint64_t ntp;
    uint32_t ts;
    CHECK(rtcp_sender_report(p, sizeof p, &ntp, &ts) == 1 && ntp == (1000ull << 32 | 0x80000000u) && ts == 0x12345678,
          "SR in a compound packet");
    CHECK(rtcp_sender_report(p, 8, &ntp, &ts) == 0, "RR only: none");
}

/* ---- NETIP --------------------------------------------------------------------------- */

typedef struct {
    int         n;
    vg_audio_info_t ai[16];
    size_t      len[16];
    unsigned    samples[16];
    uint64_t    pts[16];
    int         video;
    int         vkey;               /* the last picture's */
    int         vdisc;
    size_t      vlen;
    uint8_t     vdata[24000];
} netip_got_t;

static void netip_audio(void *user, const vg_audio_t *a)
{
    netip_got_t *g = user;
    if (g->n >= 16) return;
    g->ai[g->n] = *a->info;
    g->len[g->n] = a->len;
    g->samples[g->n] = a->samples;
    g->pts[g->n] = a->pts_us;
    ++g->n;
}

static void netip_video(void *user, const vg_au_t *au)
{
    netip_got_t *g = user;
    ++g->video;
    g->vkey = au->key;
    g->vdisc = au->discont;
    g->vlen = au->len;
    if (au->len <= sizeof g->vdata) memcpy(g->vdata, au->data, au->len);
}

static size_t xm_audio(uint8_t *b, uint8_t code, uint8_t rate, const uint8_t *pl, size_t n)
{
    b[0] = 0;
    b[1] = 0;
    b[2] = 1;
    b[3] = 0xFA;
    b[4] = code;
    b[5] = rate;
    b[6] = (uint8_t)n;
    b[7] = (uint8_t)(n >> 8);
    memcpy(b + 8, pl, n);
    return 8 + n;
}

static void test_netip(void)
{
    cam_addr_t na = cam_url("netip://admin:@127.0.0.1:1/");
    source_t *s = source_create(&na, 0);
    netip_got_t g = { 0 };
    s->audio = netip_audio;
    s->audio_user = &g;
    uint8_t b[4096], pl[2048];
    memset(pl, 0xD5, 320);
    size_t n = xm_audio(b, 14, 2, pl, 320);
    netip_media_feed(s, b, n, netip_video, &g);
    netip_media_feed(s, b, n, netip_video, &g);
    CHECK(g.n == 2 && g.ai[0].codec == VG_AUDIO_PCMA && g.ai[0].rate == 8000 && g.len[0] == 320 &&
              g.samples[0] == 320 && s->audio_info.codec == VG_AUDIO_PCMA,
          "NETIP G.711A 8 kHz: %d frames", g.n);
    CHECK(g.pts[1] - g.pts[0] == 40000, "40 ms apart by their samples: %llu",
          (unsigned long long)(g.pts[1] - g.pts[0]));
    /* split over two messages, as video is */
    n = xm_audio(b, 10, 4, pl, 640);
    netip_media_feed(s, b, 300, netip_video, &g);
    netip_media_feed(s, b + 300, n - 300, netip_video, &g);
    CHECK(g.n == 3 && g.ai[2].codec == VG_AUDIO_PCMU && g.ai[2].rate == 16000 && g.len[2] == 640,
          "NETIP G.711U 16 kHz over two messages");
    /* AAC (26) in two ADTS frames */
    size_t a1 = 90, a2 = 110, off = 0;
    for (int k = 0; k < 2; ++k) {
        size_t fl = k ? a2 : a1;
        uint8_t *h = pl + off;
        h[0] = 0xFF;
        h[1] = 0xF1;
        h[2] = (uint8_t)(1 << 6 | 8 << 2);
        h[3] = (uint8_t)(1 << 6 | fl >> 11);
        h[4] = (uint8_t)(fl >> 3);
        h[5] = (uint8_t)((fl & 7) << 5 | 0x1F);
        h[6] = 0xFC;
        memset(h + 7, 0x21, fl - 7);
        off += fl;
    }
    n = xm_audio(b, 26, 4, pl, off);
    netip_media_feed(s, b, n, netip_video, &g);
    CHECK(g.n == 5 && g.ai[3].codec == VG_AUDIO_AAC && g.ai[3].rate == 16000 && g.ai[3].config_len == 2 &&
              g.ai[3].config[0] == 0x14 && g.ai[3].config[1] == 0x08 && g.len[3] == a1 - 7 && g.len[4] == a2 - 7 &&
              g.samples[3] == 1024,
          "NETIP AAC: two ADTS frames, headers off (%d)", g.n);
    /* Opus, vigil's code */
    pl[0] = 31 << 3 | 4;
    n = xm_audio(b, 0x30, 9, pl, 80);
    netip_media_feed(s, b, n, netip_video, &g);
    CHECK(g.n == 6 && g.ai[5].codec == VG_AUDIO_OPUS && g.ai[5].rate == 48000 && g.ai[5].channels == 2 &&
              g.samples[5] == 960,
          "NETIP Opus");
    /* a codec vigil does not take, then video still plays */
    n = xm_audio(b, 13, 2, pl, 100);
    netip_media_feed(s, b, n, netip_video, &g);
    CHECK(g.n == 6, "NETIP ADPCM: dropped");
    uint8_t v[32] = { 0, 0, 1, 0xFD, 8, 0, 0, 0, 0, 0, 0, 1, 0x41, 0x9a, 0, 0 };
    netip_media_feed(s, v, 16, netip_video, &g);
    CHECK(g.video == 1, "video after the audio");
    /* An audio frame between two messages of a picture, the picture going
     * on after it: what OpenIPC majestic sent before #470. The audio is
     * played and the picture comes out whole. */
    {
        enum { PIC = 20000 };
        static uint8_t f[16 + PIC];
        static const uint8_t ih[16] = { 0, 0, 1, 0xFC, 0x03, 25, 100, 56, 0, 0, 0, 0,
                                        PIC & 255, PIC >> 8 & 255, 0, 0 };
        memcpy(f, ih, 16);
        for (size_t i = 0; i < PIC; ++i) f[16 + i] = (uint8_t)(i * 7 + 3);
        memcpy(f + 16, "\0\0\0\1\x40\x01", 6);
        int frames = g.n, video = g.video;
        n = xm_audio(b, 14, 2, pl, 320);
        netip_media_feed(s, f, 8192, netip_video, &g);
        netip_media_feed(s, f + 8192, 8192, netip_video, &g);
        netip_media_feed(s, b, n, netip_video, &g);
        netip_media_feed(s, f + 16384, sizeof f - 16384, netip_video, &g);
        CHECK(g.n == frames + 1 && g.ai[frames].codec == VG_AUDIO_PCMA && g.len[frames] == 320,
              "the audio inside the picture played (%d)", g.n - frames);
        CHECK(g.video == video + 1 && g.vkey && g.vlen == PIC && !memcmp(g.vdata, f + 16, PIC) && !g.vdisc,
              "the picture around it whole: %zu bytes", g.vlen);
        /* A picture cut short by the next one's header: dropped, not
         * decoded; the next one comes out flagged, so the normalizer holds
         * it back until a keyframe. */
        video = g.video;
        netip_media_feed(s, f, 8192, netip_video, &g);
        netip_media_feed(s, v, 16, netip_video, &g);
        CHECK(g.video == video + 1 && !g.vkey && g.vlen == 8 && g.vdisc,
              "a cut picture dropped, the next one flagged a discontinuity");
        /* An audio frame inside a picture that runs past its own message:
         * its rest cannot be told from the picture's, so the picture is
         * given up and the audio played whole; the picture's leftovers are
         * skipped to the next frame header. */
        frames = g.n;
        video = g.video;
        memset(pl, 0xD5, 600);
        n = xm_audio(b, 14, 2, pl, 600);
        netip_media_feed(s, f, 8192, netip_video, &g);
        netip_media_feed(s, b, 308, netip_video, &g);
        netip_media_feed(s, b + 308, n - 308, netip_video, &g);
        netip_media_feed(s, f + 8192, 8192, netip_video, &g);
        netip_media_feed(s, f + 16384, sizeof f - 16384, netip_video, &g);
        CHECK(g.n == frames + 1 && g.len[frames] == 600, "split audio inside a picture played whole (%d)",
              g.n - frames);
        CHECK(g.video == video, "and the picture it cut not emitted");
        netip_media_feed(s, v, 16, netip_video, &g);
        CHECK(g.video == video + 1 && g.vdisc, "the next picture flagged a discontinuity");
        netip_media_feed(s, v, 16, netip_video, &g);
        CHECK(g.video == video + 2 && !g.vdisc, "and the one after it not");
    }
    /* audio not asked for: none */
    s->audio = NULL;
    int heard = g.n;
    n = xm_audio(b, 14, 2, pl, 320);
    netip_media_feed(s, b, n, netip_video, &g);
    CHECK(g.n == heard, "audio not asked for: none");
    source_destroy(s);
}

/* ---- decoding and resampling --------------------------------------------------------- */

static const char *g_data = "tests/data";

static uint8_t *load(const char *name, size_t *len)
{
    char path[512];
    snprintf(path, sizeof path, "%s/%s", g_data, name);
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    *len = (size_t)ftell(f);
    rewind(f);
    uint8_t *b = malloc(*len);
    if (b && fread(b, 1, *len, f) != *len) {
        free(b);
        b = NULL;
    }
    fclose(f);
    return b;
}

/* The frequency of a tone by its zero crossings, and its peak. */
static double tone(const int16_t *x, size_t n, unsigned step, unsigned rate, int *peak)
{
    size_t cross = 0;
    *peak = 0;
    for (size_t i = step; i < n * step; i += step) {
        if ((x[i - step] < 0) != (x[i] < 0)) ++cross;
        if (abs(x[i]) > *peak) *peak = abs(x[i]);
    }
    return cross / 2.0 / ((double)n / rate);
}

static void test_g711(void)
{
    /* G.711 tables: the codes' well-known values */
    CHECK(g711_alaw(0xD5) == 8 && g711_alaw(0x55) == -8 && g711_alaw(0xAA) == 32256 && g711_alaw(0x2A) == -32256,
          "A-law: %d %d %d %d", g711_alaw(0xD5), g711_alaw(0x55), g711_alaw(0xAA), g711_alaw(0x2A));
    CHECK(g711_ulaw(0xFF) == 0 && g711_ulaw(0x7F) == 0 && g711_ulaw(0x80) == 32124 && g711_ulaw(0x00) == -32124,
          "mu-law: %d %d %d %d", g711_ulaw(0xFF), g711_ulaw(0x7F), g711_ulaw(0x80), g711_ulaw(0x00));
    int mono = 1;
    for (int i = 1; i < 128; ++i)                    /* positive A-law codes rise with the magnitude */
        if (g711_alaw((uint8_t)((i | 0x80) ^ 0x55)) <= g711_alaw((uint8_t)(((i - 1) | 0x80) ^ 0x55))) mono = 0;
    CHECK(mono, "A-law: monotonic");
    vg_audio_info_t ai = { .codec = VG_AUDIO_PCMA, .rate = 8000, .channels = 1 };
    char err[80];
    audio_dec_t *d = audio_dec_open(&ai, err, sizeof err);
    uint8_t in[160];
    int16_t pcm[160];
    memset(in, 0xD5, sizeof in);
    unsigned rate, ch;
    CHECK(d && audio_dec_frame(d, in, 160, pcm, 160, &rate, &ch) == 160 && pcm[5] == 8 && rate == 8000 && ch == 1,
          "G.711 decoder: 160 samples");
    audio_dec_close(d);
}

static void test_resample(void)
{
    /* 1 kHz at 8 kHz -> 48 kHz stereo, in blocks of 160: 6 x the samples,
     * the tone's frequency and level kept, both channels alike. */
    static int16_t in[8000], out[2 * 48100];
    for (int i = 0; i < 8000; ++i) in[i] = (int16_t)(10000 * sin(2 * 3.14159265358979 * 1000 * i / 8000));
    resampler_t *r = resample_new(8000, 48000, 1, 2);
    size_t got = 0;
    for (int b = 0; b < 50; ++b) got += resample_run(r, in + b * 160, 160, out + 2 * got, 48100 - got);
    CHECK(got == 48000, "8 kHz -> 48 kHz: 48000 frames (%zu)", got);
    int peak;
    double hz = tone(out + 2 * 2000, 44000, 2, 48000, &peak);
    CHECK(fabs(hz - 1000) < 5 && peak > 9000 && peak < 11000, "the tone kept: %.1f Hz, peak %d", hz, peak);
    CHECK(out[2 * 30000] == out[2 * 30000 + 1], "mono on both channels");
    resample_free(r);

    /* 16 kHz -> 48 kHz, a 5 kHz tone stays (the pass band ends near 6 kHz); 44.1
     * kHz -> 48 kHz with an odd ratio (160/147) counts right */
    static int16_t in2[16000];
    for (int i = 0; i < 16000; ++i) in2[i] = (int16_t)(8000 * sin(2 * 3.14159265358979 * 5000 * i / 16000));
    r = resample_new(16000, 48000, 1, 1);
    got = resample_run(r, in2, 16000, out, 48100);
    hz = tone(out + 1000, 46000, 1, 48000, &peak);
    CHECK(got == 48000 && fabs(hz - 5000) < 20 && peak > 7500 && peak < 8500, "16 kHz -> 48 kHz, 5 kHz tone: %zu, %.0f Hz, %d", got,
          hz, peak);
    resample_free(r);
    r = resample_new(44100, 48000, 2, 2);
    static int16_t st[2 * 4410];
    got = 0;
    for (int b = 0; b < 10; ++b) got += resample_run(r, st, 441, out + 2 * got, 48100 - got);
    CHECK(r && got == 4800, "44.1 -> 48 kHz: 4410 frames make 4800 (%zu)", got);
    resample_free(r);
    /* 48 -> 48: as it is (but for the filter's delay) */
    r = resample_new(48000, 48000, 1, 2);
    got = resample_run(r, in, 8000, out, 48100);
    CHECK(got == 8000, "48 -> 48: 8000 frames");
    resample_free(r);
    CHECK(resample_new(48000, 47999, 1, 2) == NULL, "a ratio of over 1024 phases: refused");
}

static void test_decoders(void)
{
    char err[80];
    size_t len;
    uint8_t *aac = load("tone_16k.aac", &len);
    if (!audio_dec_available(VG_AUDIO_AAC)) {
        printf("skip: no AAC decoder in this build\n");
    } else if (aac) {
        size_t hl, fl, off = 0;
        uint8_t asc[2];
        vg_audio_info_t ai = { .codec = VG_AUDIO_AAC };
        adts_parse(aac, len, &hl, &fl, asc);
        memcpy(ai.config, asc, 2);
        ai.config_len = 2;
        ai.rate = 16000;
        ai.channels = 1;
        audio_dec_t *d = audio_dec_open(&ai, err, sizeof err);
        static int16_t pcm[AUDIO_DEC_MAX_SAMPLES], all[16000 * 5];
        size_t n_all = 0;
        unsigned rate = 0, ch = 0;
        while (d && off + 7 <= len && adts_parse(aac + off, len - off, &hl, &fl, asc) == 0) {
            int n = audio_dec_frame(d, aac + off + hl, fl - hl, pcm, AUDIO_DEC_MAX_SAMPLES, &rate, &ch);
            for (int i = 0; n > 0 && i < n && n_all < sizeof all / sizeof all[0]; ++i) all[n_all++] = pcm[(size_t)i * ch];
            off += fl;
        }
        int peak;
        double hz = n_all > 32000 && rate ? tone(all + 8000, 24000, 1, rate, &peak) : 0;
        CHECK(d && rate == 16000 && n_all > 60000 && fabs(hz - 1000) < 10, "AAC (faad2): %zu samples at %u, %.0f Hz",
              n_all, rate, hz);
        audio_dec_close(d);
    }
    free(aac);

    uint8_t *ogg = load("tone_48k.opus", &len);
    if (!audio_dec_available(VG_AUDIO_OPUS)) {
        printf("skip: no Opus decoder in this build\n");
    } else if (ogg) {
        vg_audio_info_t ai = { .codec = VG_AUDIO_OPUS, .rate = 48000, .channels = 1 };
        audio_dec_t *d = audio_dec_open(&ai, err, sizeof err);
        static int16_t pcm[AUDIO_DEC_MAX_SAMPLES], all[48000 * 5];
        static uint8_t pkt[8192];
        size_t n_all = 0, plen = 0;
        int pkts = 0;
        unsigned rate = 0, ch = 0;
        /* Ogg pages: the packets after the two headers */
        for (size_t i = 0; d && i + 27 <= len && !memcmp(ogg + i, "OggS", 4);) {
            unsigned nseg = ogg[i + 26];
            size_t p = i + 27 + nseg;
            for (unsigned k = 0; k < nseg; ++k) {
                unsigned l = ogg[i + 27 + k];
                if (plen + l <= sizeof pkt) memcpy(pkt + plen, ogg + p, l);
                plen += l;
                p += l;
                if (l < 255) {
                    if (++pkts > 2 && plen) {
                        int n = audio_dec_frame(d, pkt, plen, pcm, AUDIO_DEC_MAX_SAMPLES, &rate, &ch);
                        for (int j = 0; n > 0 && j < n && n_all < sizeof all / sizeof all[0]; ++j) all[n_all++] = pcm[j];
                    }
                    plen = 0;
                }
            }
            i = p;
        }
        int peak;
        double hz = n_all > 96000 ? tone(all + 24000, 72000, 1, 48000, &peak) : 0;
        CHECK(d && rate == 48000 && n_all > 180000 && fabs(hz - 1000) < 10, "Opus (libopus): %zu samples, %.0f Hz",
              n_all, hz);
        audio_dec_close(d);
    }
    free(ogg);
    vg_audio_info_t none = { .codec = VG_AUDIO_NONE };
    CHECK(audio_dec_open(&none, err, sizeof err) == NULL, "no decoder for no codec: %s", err);
}

/* Down by six (48 kHz to a Novatek board's 8 kHz line out): a 1 kHz tone
 * keeps its level; 5 kHz, above the output's 4 kHz, is stopped rather
 * than folded down to 3 kHz (with 24 taps it came out 13 dB down). */
static double down_level(unsigned hz)
{
    resampler_t *r = resample_new(48000, 8000, 1, 1);
    if (!r) return -1;
    static int16_t in[48000], out[8100];
    for (int i = 0; i < 48000; ++i) in[i] = (int16_t)lrint(16000 * sin(2 * M_PI * hz * i / 48000.0));
    size_t n = 0;
    for (int off = 0; off < 48000; off += 960) n += resample_run(r, in + off, 960, out + n, 8100 - n);
    resample_free(r);
    double sum = 0;
    for (size_t i = 400; i < n; ++i) sum += (double)out[i] * out[i];
    return n > 400 ? sqrt(sum / (double)(n - 400)) : -1;
}

static void test_resample_down(void)
{
    double pass = down_level(1000), stop = down_level(5000);
    CHECK(pass > 16000 / sqrt(2) * 0.9 && pass < 16000 / sqrt(2) * 1.1, "1 kHz passes: rms %.0f", pass);
    CHECK(stop >= 0 && stop < 16000 / sqrt(2) * 0.03, "5 kHz is stopped, not aliased: rms %.0f", stop);
    resampler_t *r = resample_new(48000, 8000, 1, 1);
    CHECK(r && resample_out_max(r, 960) >= 160, "room for a 20 ms block");
    resample_free(r);
}

/* The ALSA output's choices (src/platform/alsa/alsa_pick.c): the monitor's
 * device among a board's cards, and the volume as a gain. */
static void test_alsa_pick(void)
{
    /* An Intel box: the HDA controller's analog out and four HDMI/DP
     * devices, the monitor's ELD on the third. */
    const alsa_cand_t intel[] = {
        { 0, 0, "PCH", "HDA Intel PCH", "ALC897 Analog", 0 },
        { 0, 3, "PCH", "HDA Intel PCH", "HDMI 0", 0 },
        { 0, 7, "PCH", "HDA Intel PCH", "HDMI 1", 0 },
        { 0, 8, "PCH", "HDA Intel PCH", "HDMI 2", 1 },
        { 0, 9, "PCH", "HDA Intel PCH", "HDMI 3", 0 },
    };
    CHECK(alsa_pick(intel, 5, "DP-2") == 3, "intel: the HDMI device with the monitor's ELD");
    alsa_cand_t no_eld[5];
    memcpy(no_eld, intel, sizeof no_eld);
    no_eld[3].eld = 0;
    CHECK(alsa_pick(no_eld, 5, "HDMI-A-1") == 1, "intel, no ELD: the first HDMI device, never the analog out");
    CHECK(alsa_pick(intel, 1, NULL) == -1, "the analog out alone: none (ALSA's default then)");
    /* An RK3588 (vendor kernel): the hdmi0 and hdmi1 cards, a DP one, the
     * codec's analog out. */
    const alsa_cand_t rk[] = {
        { 0, 0, "rockchipes8388", "rockchip-es8388", "dailink-multicodecs es8323.7-0011-0", 0 },
        { 1, 0, "rockchipdp0", "rockchip-dp0", "rockchip-dp0 spdif-hifi-0", 0 },
        { 2, 0, "rockchiphdmi0", "rockchip-hdmi0", "rockchip-hdmi0 i2s-hifi-0", 0 },
        { 3, 0, "rockchiphdmi1", "rockchip-hdmi1", "rockchip-hdmi1 i2s-hifi-0", 0 },
    };
    CHECK(alsa_pick(rk, 4, "HDMI-A-2") == 3, "rk3588: HDMI-A-2 is hdmi1's card");
    CHECK(alsa_pick(rk, 4, "HDMI-A-1") == 2, "rk3588: HDMI-A-1 is hdmi0's card");
    CHECK(alsa_pick(rk, 4, "DP-1") == 1, "rk3588: DP-1 is dp0's card");
    CHECK(alsa_pick(rk, 4, "") == 1, "rk3588 headless: the first HDMI/DP card");
    alsa_cand_t rk_eld[4];
    memcpy(rk_eld, rk, sizeof rk_eld);
    rk_eld[3].eld = 1;
    CHECK(alsa_pick(rk_eld, 4, "HDMI-A-1") == 3, "rk3588: the monitor's ELD over the connector's number");
    /* mainline's simple-audio-card names */
    const alsa_cand_t ml[] = { { 0, 0, "HDMI0", "HDMI0", "fdee0000.i2s-i2s-hifi i2s-hifi-0", 0 },
                               { 1, 0, "HDMI1", "HDMI1", "fde80000.i2s-i2s-hifi i2s-hifi-0", 0 } };
    CHECK(alsa_pick(ml, 2, "HDMI-A-2") == 1, "mainline: HDMI-A-2 is the HDMI1 card");
    /* "dp" inside another word is no DisplayPort */
    const alsa_cand_t dpcm[] = { { 0, 0, "Codec", "dpcm-codec", "dpcm out", 0 } };
    CHECK(alsa_pick(dpcm, 1, "DP-1") == -1, "a DPCM card is not DisplayPort");

    CHECK(alsa_gain_q8(100, 0) == 256 && alsa_gain_q8(0, 0) == 0 && alsa_gain_q8(100, 1) == 0 &&
          alsa_gain_q8(50, 0) == 64 && alsa_gain_q8(250, 0) == 256, "gain: squared volume, muted 0");
    int16_t in[5] = { 32767, -32768, 1000, -1, 0 }, out[5];
    alsa_scale(out, in, 5, 128);
    CHECK(out[0] == 16383 && out[1] == -16384 && out[2] == 500 && out[3] == -1 && out[4] == 0,
          "scale: half, never past the ends (%d %d %d %d)", out[0], out[1], out[2], out[3]);
    alsa_scale(out, in, 5, 256);
    CHECK(!memcmp(out, in, sizeof in), "scale: 256 is the PCM as it is");
}

/* hal_audio_pick's answer checked: an answer the core cannot use is its
 * own default. */
static void test_pick_check(void)
{
    unsigned r = 8000, c = 1;
    audio_out_pick_check(&r, &c);
    CHECK(r == 8000 && c == 1, "8 kHz mono kept");
    r = 48000, c = 2;
    audio_out_pick_check(&r, &c);
    CHECK(r == 48000 && c == 2, "48 kHz stereo kept");
    r = 0, c = 1;
    audio_out_pick_check(&r, &c);
    CHECK(r == 48000 && c == 2, "no rate: the default");
    r = 8000, c = 6;
    audio_out_pick_check(&r, &c);
    CHECK(r == 48000 && c == 2, "six channels: the default");
}

int main(int argc, char **argv)
{
    if (argc > 1) g_data = argv[1];
    test_formats();
    test_sdp();
    test_depay();
    test_av_sync();
    test_netip();
    test_g711();
    test_resample();
    test_resample_down();
    test_pick_check();
    test_decoders();
    test_alsa_pick();
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
