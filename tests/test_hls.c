/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_hls.c — HLS's formats (hls.h): addresses, playlists and the
 * transport stream, whole and cut anywhere. A file named on the command
 * line is taken apart as a segment and what came out of it is printed. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hls.h"

static int g_checks, g_fail;
#define CHECK(c, ...) do { ++g_checks; if (!(c)) { ++g_fail; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static void join(const char *base, const char *ref, const char *want)
{
    char out[256];
    int rc = hls_url_join(base, ref, strlen(ref), out, sizeof out);
    CHECK(want ? rc == 0 && !strcmp(out, want) : rc < 0, "%s + %s: %s", base, ref, rc ? "refused" : out);
}

static void test_urls(void)
{
    hls_url_t u;
    CHECK(hls_url_parse("https://a.b/c?d", &u) == 0 && u.tls && u.port == 443 && !strcmp(u.host, "a.b") && !strcmp(u.path, "/c?d"), "https");
    CHECK(hls_url_parse("HTTP://a:8080", &u) == 0 && !u.tls && u.port == 8080 && !u.path[0], "a port, no path");
    CHECK(hls_url_parse("ftp://a/", &u) < 0 && hls_url_parse("http://u:p@a/", &u) < 0 && hls_url_parse("http://a/b c", &u) < 0 &&
          hls_url_parse("http://a/b\r\nX: y", &u) < 0 && hls_url_parse("http:///x", &u) < 0 && hls_url_parse("http://a:0/", &u) < 0 &&
          hls_url_parse("http://a:99999/", &u) < 0, "refused");
    join("http://h/a/b/i.m3u8?t=1/2", "s.ts", "http://h/a/b/s.ts");
    join("http://h/a/b/i.m3u8", "../s.ts?x=../y", "http://h/a/s.ts?x=../y");
    join("http://h/a/b/i.m3u8", "../../../s.ts", "http://h/s.ts");
    join("http://h/a/i.m3u8", "./s.ts#f", "http://h/a/s.ts");
    join("https://h:9/a/i.m3u8", "/r/s.ts", "https://h:9/r/s.ts");
    join("https://h/a/i.m3u8", "//c/s.ts", "https://c/s.ts");
    join("https://h/a/i.m3u8", "http://c/s.ts", "http://c/s.ts");
    join("http://h", "s.ts", "http://h/s.ts");
    join("http://h/a/i.m3u8?q", "?r=2", "http://h/a/i.m3u8?r=2");
    join("http://h/a", "s .ts", NULL);
    char small[12];
    CHECK(hls_url_join("http://h/a/", "0123456789", 10, small, sizeof small) < 0, "too long");
}

static void test_lists(void)
{
    static const char master[] =
        "#EXTM3U\r\n#EXT-X-STREAM-INF:BANDWIDTH=6000000,CODECS=\"avc1.64,mp4a.40.2\",RESOLUTION=1920x1080\r\nbig.m3u8\r\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=9000000,RESOLUTION=3840x2160\r\nhuge.m3u8\r\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=800000,RESOLUTION=640x360\r\nmid.m3u8\r\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=200000,RESOLUTION=320x180\r\nlow.m3u8\r\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=5000000,CODECS=\"av01.0\",RESOLUTION=1920x1080\r\nav1.m3u8\r\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=64000,CODECS=\"mp4a.40.2\"\r\nsound.m3u8\r\n";
    hls_variant_t v;
    CHECK(hls_kind(master) == HLS_MASTER, "a master playlist");
    CHECK(hls_pick(master, 0, 1920, 1080, &v) == 0 && !strncmp(v.uri, "big.m3u8", v.uri_len) && v.sizes == 2, "the main one %.*s", (int)v.uri_len, v.uri);
    CHECK(hls_pick(master, 1, 1920, 1080, &v) == 0 && !strncmp(v.uri, "mid.m3u8", v.uri_len), "the small one %.*s", (int)v.uri_len, v.uri);
    static const char one[] = "#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=3000000,RESOLUTION=1280x720\na\n"
                              "#EXT-X-STREAM-INF:BANDWIDTH=2000000,RESOLUTION=1280x720\nb\n";
    CHECK(hls_pick(one, 1, 1920, 1080, &v) == 0 && v.sizes == 1 && v.uri[0] == 'b', "one size");
    CHECK(hls_pick("#EXTM3U\n#EXT-X-STREAM-INF:CODECS=\"vp09.0\"\na\n", 0, 1920, 1080, &v) < 0, "nothing to play");

    static const char media[] =
        "#EXTM3U\n#EXT-X-TARGETDURATION:6\n#EXT-X-MEDIA-SEQUENCE:41\n"
        "#EXT-X-KEY:METHOD=AES-128,URI=\"k,1\",IV=0x000102030405060708090a0b0c0d0e0f\n"
        "#EXTINF:5.5,\na.ts\n#EXT-X-KEY:METHOD=AES-128,URI=\"k2\"\n#EXT-X-DISCONTINUITY\n#EXTINF:6,x\nb.ts\n"
        "#EXT-X-KEY:METHOD=NONE\n#EXT-X-BYTERANGE:100@50\nc.ts\n#EXT-X-BYTERANGE:200\nc.ts\n#EXT-X-KEY:METHOD=SAMPLE-AES,URI=\"x\"\nd.ts";
    hls_media_t m;
    hls_seg_t g;
    hls_media_info(media, &m);
    CHECK(hls_kind(media) == HLS_MEDIA && m.first == 41 && m.next == 46 && m.target_ms == 6000 && !m.ended && !m.fmp4, "the media playlist");
    CHECK(hls_media_find(media, 0, &g) == 0 && g.seq == 41 && g.ms == 5500 && g.key == HLS_KEY_AES128 && g.key_uri_len == 3 &&
          g.iv[0] == 0 && g.iv[1] == 1 && g.iv[15] == 15 && !g.discont, "41");
    CHECK(hls_media_find(media, 42, &g) == 0 && g.discont && g.iv[15] == 42 && !g.iv[0] && g.key_uri_len == 2, "42");
    CHECK(hls_media_find(media, 43, &g) == 0 && g.key == HLS_KEY_NONE && g.off == 50 && g.len == 100 && !g.discont, "43");
    CHECK(hls_media_find(media, 44, &g) == 0 && g.off == 150 && g.len == 200, "44");
    CHECK(hls_media_find(media, 45, &g) == 0 && g.key == HLS_KEY_OTHER && !g.len && !strncmp(g.uri, "d.ts", g.uri_len), "45");
    CHECK(hls_media_find(media, 46, &g) < 0, "no 46");
    CHECK(hls_kind("#EXTM3U\n#EXTINF:-1,News\nhttp://x/1.ts\n") == HLS_LIST && hls_kind("<html>") == HLS_NOT && hls_kind("") == HLS_NOT, "others");
}

/* ---- a transport stream made here ---- */

typedef struct { int v, a, bad; size_t vb; uint64_t first_pts, last_dts; uint32_t sum; } got_t;

static void unit(void *user, const hls_unit_t *u)
{
    got_t *g = user;
    if (u->audio) ++g->a;
    else {
        if (!g->v++) g->first_pts = u->pts;
        g->last_dts = u->dts;
        g->vb += u->len;
        if (u->len < 4 || u->data[0] || u->data[1]) ++g->bad;
    }
    for (size_t i = 0; i < u->len; ++i) g->sum = g->sum * 31 + u->data[i];
}

static uint8_t g_ts[188 * 400];
static size_t g_n;
static int g_cc[3];

static void pkt(int slot, unsigned pid, int start, const uint8_t *d, size_t n)
{
    uint8_t *p = g_ts + g_n;
    size_t room = 184 - n;
    p[0] = 0x47, p[1] = (uint8_t)((start ? 0x40 : 0) | pid >> 8), p[2] = (uint8_t)pid;
    p[3] = (uint8_t)((room ? 0x30 : 0x10) | g_cc[slot]++ % 16);
    if (room) {
        p[4] = (uint8_t)(room - 1);
        if (room > 1) p[5] = 0, memset(p + 6, 0xff, room - 2);
    }
    memcpy(p + 4 + room, d, n);
    g_n += 188;
}

static void stamp(uint8_t *p, int mark, uint64_t t)
{
    p[0] = (uint8_t)(mark << 4 | (t >> 30 & 7) << 1 | 1);
    p[1] = (uint8_t)(t >> 22), p[2] = (uint8_t)((t >> 15) << 1 | 1), p[3] = (uint8_t)(t >> 7), p[4] = (uint8_t)(t << 1 | 1);
}

static void picture(uint64_t pts, uint64_t dts, size_t n)
{
    uint8_t b[3000] = { 0, 0, 1, 0xe0, 0, 0, 0x80, 0xc0, 10 };
    stamp(b + 9, 3, pts);
    stamp(b + 14, 1, dts);
    for (size_t i = 0; i < n; ++i) b[19 + i] = (uint8_t)(i < 3 ? 0 : i == 3 ? 1 : 0x41 + i % 7);
    n += 19;
    for (size_t at = 0; at < n; at += 184) pkt(1, 0x100, !at, b + at, n - at < 184 ? n - at : 184);
}

static void test_ts(void)
{
    static const uint8_t pat[] = { 0, 0, 0xb0, 13, 0, 1, 0xc1, 0, 0, 0, 1, 0xe1, 0x23, 0, 0, 0, 0 };
    static const uint8_t pmt[] = { 0, 2, 0xb0, 18, 0, 1, 0xc1, 0, 0, 0xe1, 0, 0xf0, 0, 0x1b, 0xe1, 0, 0xf0, 0, 0, 0, 0, 0 };
    g_cc[0] = 0;
    pkt(0, 0, 1, pat, sizeof pat);
    pkt(2, 0x123, 1, pmt, sizeof pmt);
    uint64_t t0 = 0x1ffffff00ull;               /* it wraps on the way */
    for (int i = 0; i < 40; ++i) picture((t0 + (uint64_t)i * 3600 + 7200) & 0x1ffffffffull, (t0 + (uint64_t)i * 3600) & 0x1ffffffffull, 40 + (size_t)i * 60);
    got_t whole = { 0 };
    hls_ts_t *t = hls_ts_new(unit, &whole);
    hls_ts_feed(t, g_ts, g_n);
    CHECK(whole.v == 39, "the last picture waits for its end: %d", whole.v);
    hls_ts_end(t, 0);
    CHECK(whole.v == 40 && !whole.bad && hls_ts_codec(t) == VG_CODEC_H264 && hls_ts_synced(t), "forty pictures: %d", whole.v);
    CHECK(whole.first_pts == ((t0 + 7200) & 0x1ffffffffull) && whole.last_dts == ((t0 + 39 * 3600) & 0x1ffffffffull), "their stamps");
    hls_ts_free(t);
    for (size_t step = 1; step < 700; step += 37) {     /* in pieces of any size, after rubbish */
        got_t g = { 0 };
        t = hls_ts_new(unit, &g);
        hls_ts_feed(t, (const uint8_t *)"G\x47rubbish", 9);
        for (size_t at = 0; at < g_n; at += step) hls_ts_feed(t, g_ts + at, g_n - at < step ? g_n - at : step);
        hls_ts_end(t, 0);
        CHECK(g.v == 40 && g.sum == whole.sum, "pieces of %zu: %d pictures", step, g.v);
        hls_ts_free(t);
    }
    got_t pad = { 0 };                          /* the cipher's padding after the last packet */
    t = hls_ts_new(unit, &pad);
    hls_ts_feed(t, g_ts, g_n);
    hls_ts_feed(t, (const uint8_t *)"\4\4\4\4", 4);
    hls_ts_end(t, 0);
    CHECK(pad.v == 40 && pad.sum == whole.sum, "padding after it: %d pictures", pad.v);
    hls_ts_free(t);
    got_t g = { 0 };                            /* a packet lost: its picture goes, no more */
    t = hls_ts_new(unit, &g);
    size_t hole = g_n - 188 * 5;
    hls_ts_feed(t, g_ts, hole);
    hls_ts_feed(t, g_ts + hole + 188, g_n - hole - 188);
    hls_ts_end(t, 0);
    CHECK(g.v == 39, "a packet lost: %d", g.v);
    hls_ts_free(t);
    unsigned seed = 1;                          /* anything at all: no crash */
    uint8_t *mess = malloc(g_n);
    for (int round = 0; round < 300; ++round) {
        memcpy(mess, g_ts, g_n);
        for (int k = 0; k < 40; ++k) mess[(seed = seed * 1103515245u + 12345u) / 7 % g_n] = (uint8_t)(seed >> 9);
        got_t j = { 0 };
        t = hls_ts_new(unit, &j);
        hls_ts_feed(t, mess, g_n);
        hls_ts_end(t, round & 1);
        hls_ts_free(t);
    }
    free(mess);
    CHECK(1, "broken streams");
}

static uint64_t g_apts[64];
static int g_na;

static void sound(void *user, const hls_unit_t *u)
{
    (void)user;
    if (u->audio && g_na < 64) g_apts[g_na++] = u->pts;
}

/* `n` ADTS frames of 300 bytes (AAC-LC, 44.1 kHz) in one PES */
static void frames(uint64_t pts, int n)
{
    uint8_t b[3000] = { 0, 0, 1, 0xc0, 0, 0, 0x80, 0x80, 5 };
    size_t at = 14;
    stamp(b + 9, 2, pts);
    for (int i = 0; i < n; ++i, at += 300) {
        static const uint8_t h[7] = { 0xff, 0xf1, 0x50, 0x80, 300 >> 3, (300 & 7) << 5 | 0x1f, 0xfc };
        memcpy(b + at, h, 7);
        memset(b + at + 7, 0x21, 293);
    }
    for (size_t k = 0; k < at; k += 184) pkt(1, 0x101, !k, b + k, at - k < 184 ? at - k : 184);
}

/* Tables over several packets, and the sound after a hole. */
static void test_ts_tables(void)
{
    static const uint8_t pat[] = { 0, 0, 0xb0, 13, 0, 1, 0xc1, 0, 0, 0, 1, 0xe1, 0x23, 0, 0, 0, 0 };
    uint8_t sec[360] = { 2, 0xb0 | (357 >> 8), 357 & 255, 0, 1, 0xc1, 0, 0, 0xe1, 0, 0xf0 | (334 >> 8), 334 & 255 };
    static const uint8_t es[] = { 0x1b, 0xe1, 0, 0xf0, 0, 0x0f, 0xe1, 1, 0xf0, 0 };
    memset(sec + 12, 0xff, 334);                /* the programme's descriptors push the streams on */
    memcpy(sec + 346, es, sizeof es);
    for (int hole = 0; hole < 2; ++hole) {
        /* the section's start, and its rest before another one's start in the same packet */
        uint8_t one[184] = { 0 }, two[184];
        memcpy(one + 1, sec, 183);
        memset(two, 0xff, sizeof two);
        two[0] = 360 - 183;
        memcpy(two + 1, sec + 183, 360 - 183);
        memcpy(two + 178, sec, 6);
        memset(g_cc, 0, sizeof g_cc);
        g_n = 0;
        pkt(0, 0, 1, pat, sizeof pat);
        pkt(2, 0x123, 1, one, 184);
        if (hole) ++g_cc[2];
        pkt(2, 0x123, 1, two, 184);
        got_t g = { 0 };
        hls_ts_t *t = hls_ts_new(unit, &g);
        hls_ts_feed(t, g_ts, g_n);
        hls_ts_end(t, 0);
        CHECK(hls_ts_codec(t) == (hole ? VG_CODEC_NONE : VG_CODEC_H264), "a table over two packets, %s", hole ? "with a hole" : "whole");
        hls_ts_free(t);
    }
    for (int hole = 0; hole < 2; ++hole) {
        memset(g_cc, 0, sizeof g_cc);
        g_n = 0;
        uint8_t one[184] = { 0 };
        memcpy(one + 1, sec, 183);
        pkt(0, 0, 1, pat, sizeof pat);
        pkt(2, 0x123, 1, one, 184);
        pkt(2, 0x123, 0, sec + 183, 360 - 183);
        size_t at = g_n;
        frames(900000, 9);
        size_t end = g_n;
        frames(1000000, 2);
        g_na = 0;
        hls_ts_t *t = hls_ts_new(sound, NULL);
        /* the third packet of the first nine frames lost: those after it have no time */
        hls_ts_feed(t, g_ts, at + 188 * (hole ? 2 : 3));
        hls_ts_feed(t, g_ts + at + 188 * 3, end - at - 188 * 3);
        hls_ts_feed(t, g_ts + end, g_n - end);
        hls_ts_end(t, 0);
        int before = hole ? 1 : 9, ok = g_na == before + 2;
        for (int i = 0; ok && i < g_na; ++i) {
            uint64_t want = i < before ? 900000 + (uint64_t)i * 2089 : 1000000 + (uint64_t)(i - before) * 2089;
            ok = g_apts[i] == want;
        }
        CHECK(ok, "sound%s: %d frames, the last at %llu", hole ? " after a hole" : "", g_na,
              g_na ? (unsigned long long)g_apts[g_na - 1] : 0ull);
        hls_ts_free(t);
    }
}

int main(int argc, char **argv)
{
    if (argc > 1) {
        FILE *f = fopen(argv[1], "rb");
        if (!f) return 1;
        got_t g = { 0 };
        hls_ts_t *t = hls_ts_new(unit, &g);
        uint8_t b[4096];
        size_t k;
        while ((k = fread(b, 1, sizeof b, f)) > 0) hls_ts_feed(t, b, k);
        fclose(f);
        hls_ts_end(t, 0);
        printf("%s: %d pictures, %d frames of sound%s%s\n", vg_codec_name(hls_ts_codec(t)), g.v, g.a,
               hls_ts_untaken(t) ? ", " : "", hls_ts_untaken(t) ? hls_ts_untaken(t) : "");
        hls_ts_free(t);
        return 0;
    }
    test_urls();
    test_lists();
    test_ts();
    test_ts_tables();
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
