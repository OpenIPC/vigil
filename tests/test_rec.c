/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_rec.c — the recording store (docs/recording.md): its records and
 * MP4 boxes, writing a pool and reading it back, the ring and the quotas,
 * a power cut at every write, the rebuild against the saved index, a
 * 24-hour export with gaps, and the queries on an 8 TB table.
 *
 *   test_rec DATA_DIR [WORK_DIR]
 */
#define _DEFAULT_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#include "ai_events.h"
#include "ev_ram.h"
#include "ai_img.h"
#include "au_blk.h"
#include "au_norm.h"
#include "bak_jobs.h"
#include "bak_rec.h"
#include "hal_capture.h"
#include "logbook.h"
#include "mp4.h"
#include "rec_fmt.h"
#include "cam_events.h"
#include "channel.h"
#include "rec_pool.h"
#include "rec_pre.h"
#include "rec_read.h"
#include "lapse.h"
#include "rec_sched.h"
#include "rec_store.h"
#include "snap_store.h"
#include "snap_where.h"
#include "sps.h"

#include "rec_fill.h"
#include "rec_ids.h"
#include "test_fs.h"

static int g_fail, g_checks;
#define CHECK(cond, ...) do { ++g_checks; if (!(cond)) { ++g_fail; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static char g_work[400];

/* Every closed chunk of the pool reads back: its vgix, each fragment's
 * moof and mdat, its samples' NAL lengths, time going forward. Returns
 * the fragments checked, -1 on a fault. */
static int verify_pool(rec_pool_t *p, const char *what)
{
    int total = 0;
    for (uint32_t i = 0; i < p->n; ++i) {
        rec_chunk_t c;
        rec_frag_t *fr;
        if (p->tab[i].state != RC_CLOSED) continue;
        int n = rec_pool_frags(p, i, &c, &fr);
        if (n < 0 || (uint32_t)n != c.nfrag) {
            CHECK(0, "%s: chunk %u: fragment table %d of %u", what, i, n, c.nfrag);
            free(fr);
            return -1;
        }
        char path[600];
        rec_pool_chunk_path(p, i, path, sizeof path);
        int fd = open(path, O_RDONLY);
        uint64_t prev = 0;
        for (int k = 0; k < n; ++k) {
            uint32_t size = fr[k].size & REC_FRAG_SIZE_MASK;
            uint8_t *b = malloc(size);
            mp4_moof_t m;
            int ok = b && pread(fd, b, size, fr[k].off) == (ssize_t)size && mp4_moof_parse(b, size, &m) == 0 &&
                     m.seq == (uint32_t)k + 1 && m.tfdt >= prev && rec_be32(b + rec_be32(b)) == 8 + m.data_size &&
                     rec_be32(b) + 8 + m.data_size == size;
            /* the samples: 4-byte lengths that add up */
            size_t at = rec_be32(b) + 8;
            for (uint32_t s = 0; ok && s < m.n; ++s) {
                mp4_sample_t sm;
                mp4_moof_sample(b, &m, s, &sm);
                size_t end = at + sm.size;
                while (ok && at < end) {
                    uint32_t l = rec_be32(b + at);
                    ok = l && at + 4 + l <= end;
                    at += 4 + l;
                }
            }
            if (!ok) {
                mp4_moof_t mm;
                int pr = b ? mp4_moof_parse(b, size, &mm) : -9;
                CHECK(0, "%s: chunk %u fragment %d does not read back (off %u size %u parse %d seq %u tfdt %llu prev %llu)",
                      what, i, k, fr[k].off, size, pr, pr == 0 ? mm.seq : 0, pr == 0 ? (unsigned long long)mm.tfdt : 0ull,
                      (unsigned long long)prev);
                free(b);
                close(fd);
                free(fr);
                return -1;
            }
            prev = m.tfdt + m.dur;
            free(b);
            ++total;
        }
        close(fd);
        free(fr);
    }
    return total;
}

/* ---- records and boxes ----------------------------------------------------------- */

static void test_records(void)
{
    uint64_t pool = 0x1122334455667788ull;
    rec_chunk_t c = { .state = RC_CLOSED, .cam = 3, .stream = 1, .codec = 2, .flags = RCF_GAPS, .use = 7,
                      .nfrag = 123, .start_us = T0, .end_us = T0 + 512345678, .bytes = 12345678, .init_len = 777,
                      .width = 2560, .height = 1440, .last_off = 12000000, .vgix_len = 2024, .no = 31999 }, d;
    uint8_t b[REC_CHUNK_REC];
    rec_chunk_encode(&c, pool, b);
    CHECK(rec_chunk_decode(&d, pool, b) == 0 && !memcmp(&c, &d, sizeof c), "chunk record round trip");
    CHECK(rec_chunk_decode(&d, pool + 1, b) < 0, "another pool's chunk record does not check");
    b[17] ^= 1;
    CHECK(rec_chunk_decode(&d, pool, b) < 0, "a flipped bit does not check");

    /* vgch: B wins when it is this use's close; a B of an earlier use does not. */
    uint8_t box[REC_VGCH_SIZE];
    rec_chunk_t a = c;
    a.state = RC_OPEN;
    a.nfrag = 0;
    rec_vgch_build(box, pool, &a, &c);
    CHECK(rec_vgch_pool(box) == pool && rec_vgch_parse(box, pool, &d) == 0 && d.state == RC_CLOSED && d.nfrag == 123,
          "vgch: the close copy");
    rec_chunk_t old = c;
    old.use = 6;
    rec_vgch_build(box, pool, &a, &old);
    CHECK(rec_vgch_parse(box, pool, &d) == 0 && d.state == RC_OPEN && d.use == 7, "vgch: an earlier use's B is not taken");
    rec_vgch_build(box, pool, &a, &c);
    memset(box + REC_VGCH_B + 10, 0xAB, 20);             /* a torn rewrite of B */
    CHECK(rec_vgch_parse(box, pool, &d) == 0 && d.state == RC_OPEN, "vgch: a torn B leaves A");
    CHECK(rec_vgch_parse(box, pool ^ 1, &d) < 0, "vgch: another pool's");

    rec_jrec_t j = { .type = RJ_FRAG, .a = 0x40, .b = 0x34, .c = 0x12, .chunk = 9, .use = 3, .w0 = 1, .w1 = 2,
                     .w2 = 3, .w3 = 4 | REC_FRAG_KEY }, k;
    uint8_t jb[REC_JREC], jb2[REC_JREC];
    rec_jrec_encode(&j, pool, jb);
    /* Field by field and as bytes again, not memcmp of the structs: their
     * padding is not data, and the decoded one's was whatever the stack
     * held (a failure now and then). */
    int jok = rec_jrec_decode(&k, pool, jb) == 0;
    if (jok) rec_jrec_encode(&k, pool, jb2);
    CHECK(jok && !memcmp(jb, jb2, sizeof jb) && k.type == j.type && k.a == j.a && k.b == j.b && k.c == j.c &&
              k.chunk == j.chunk && k.use == j.use && k.u64 == j.u64 && k.w0 == j.w0 && k.w1 == j.w1 &&
              k.w2 == j.w2 && k.w3 == j.w3,
          "journal record round trip");
    rec_jrec_t o = { .type = RJ_OPEN, .a = 1, .b = 0, .c = 1, .chunk = 5, .use = 1, .u64 = T0, .w0 = 700,
                     .w1 = 640 | 360u << 16 };
    rec_jrec_encode(&o, pool, jb);
    CHECK(rec_jrec_decode(&k, pool, jb) == 0 && k.u64 == T0 && k.w1 == o.w1, "journal open record");
    jb[31] ^= 0x80;
    CHECK(rec_jrec_decode(&k, pool, jb) < 0, "a torn journal record does not check");

    rec_event_t e = { .time_us = T0 + 5, .dur_ms = 12000, .cam = 4, .type = REC_EV_HUMAN, .detail = 2, .chunk = 17,
                      .frag = 3, .seq = 99 }, f;
    uint8_t eb[REC_EVREC], eb2[REC_EVREC];
    rec_event_encode(&e, pool, eb);
    int eok = rec_event_decode(&f, pool, eb) == 0;
    if (eok) rec_event_encode(&f, pool, eb2);
    CHECK(eok && !memcmp(eb, eb2, sizeof eb) && f.time_us == e.time_us && f.dur_ms == e.dur_ms && f.cam == e.cam &&
              f.type == e.type && f.detail == e.detail && f.chunk == e.chunk && f.frag == e.frag && f.seq == e.seq,
          "event record round trip");
    CHECK(rec_event_type("vehicle") == REC_EV_VEHICLE && !strcmp(rec_event_name(REC_EV_MOTION), "motion") &&
          !rec_event_type("nope") && !rec_event_name(0) && rec_event_type("line_crossing") == REC_EV_LINE &&
          !strcmp(rec_event_name(REC_EV_OTHER), "other"), "event names");

    rec_frag_t fr[3] = { { 0, 2000, 4800, 70000 | REC_FRAG_KEY }, { 2000, 2000, 74800, 60000 },
                         { 9000, 1000, 134800, 9000 | REC_FRAG_KEY | REC_FRAG_GAP } };
    size_t z = rec_vgix_size(3, 1);
    uint8_t *ix = malloc(z);
    rec_vgix_build(ix, pool, 7, fr, 3, &e, 1);
    uint32_t nf, ne;
    const uint8_t *pf, *pe;
    CHECK(rec_vgix_parse(ix, z, pool, 7, &nf, &pf, &ne, &pe) == 0 && nf == 3 && ne == 1, "vgix round trip");
    rec_frag_t g;
    rec_frag_decode(&g, pf + 2 * REC_FRAG);
    CHECK(!memcmp(&g, &fr[2], sizeof g), "vgix fragment entry");
    CHECK(rec_vgix_parse(ix, z, pool, 8, &nf, &pf, &ne, &pe) < 0, "vgix of another use");
    ix[z - 1] ^= 1;
    CHECK(rec_vgix_parse(ix, z, pool, 7, &nf, &pf, &ne, &pe) < 0, "vgix with a flipped bit");
    free(ix);

    rec_table_hdr_t th = { pool, 42, 256u << 20, 32000, 0xDEADBEEF }, th2;
    uint8_t hb[REC_TABLE_HDR];
    rec_table_hdr_encode(&th, hb);
    /* field by field: the struct has 4 bytes of padding at its end */
    CHECK(rec_table_hdr_decode(&th2, hb) == 0 && th2.pool_id == th.pool_id && th2.generation == th.generation &&
              th2.chunk_bytes == th.chunk_bytes && th2.n == th.n && th2.records_crc == th.records_crc,
          "table header round trip");
    CHECK(rec_crc32c(0, "123456789", 9) == 0xE3069283, "CRC32C check value");
}

/* Parameter sets of a clip's first keyframe, without start codes. */
static int clip_ps(const clip_t *c, mp4_track_t *t)
{
    memset(t, 0, sizeof *t);
    t->codec = c->codec;
    size_t pos = 0, nl;
    const uint8_t *nal;
    for (int i = 0; i < c->n && !c->au[i].key; ++i) {}
    int k = 0;
    while (!c->au[k].key) ++k;
    int h265 = c->codec == VG_CODEC_H265;
    while ((nal = au_next_nal(c->au[k].p, c->au[k].len, &pos, &nl))) {
        int type = h265 ? (nal[0] >> 1) & 0x3F : nal[0] & 0x1F;
        int slot = h265 ? (type >= 32 && type <= 34 ? type - 32 : -1) : type == 7 ? 0 : type == 8 ? 1 : -1;
        if (slot < 0 || t->ps[slot]) continue;
        t->ps[slot] = nal;
        t->ps_len[slot] = nl;
        t->n_ps++;
    }
    vg_stream_info_t si;
    if (sps_parse(c->codec, t->ps[h265 ? 1 : 0], t->ps_len[h265 ? 1 : 0], &si) < 0) return -1;
    t->width = si.width;
    t->height = si.height;
    return 0;
}

static void test_mp4(void)
{
    mp4_track_t t;
    char codecs[64], c2[64];
    for (int k = 0; k < 2; ++k) {
        const clip_t *c = k ? &g_h265 : &g_h264;
        CHECK(clip_ps(c, &t) == 0 && t.width == 640 && t.height == 360, "clip %d parameter sets", k);
        mp4_buf_t b = { 0 };
        CHECK(mp4_init(&b, &t, -1, 0) == 0 && b.len > 200 && !memcmp(b.p + 4, "ftyp", 4), "init segment %d", k);
        CHECK(mp4_codec_string(&t, codecs, sizeof codecs) == 0 &&
              mp4_init_codecs(b.p, b.len, c2, sizeof c2) == 0 && !strcmp(codecs, c2) &&
              !strncmp(codecs, k ? "hvc1." : "avc1.", 5), "codecs %s / %s", codecs, c2);
        mp4_buf_t e = { 0 };
        CHECK(mp4_init_edit(b.p, b.len, 45000, 7000, &e) == 0 && e.len > b.len + 36, "init with an edit list");
        CHECK(mp4_init_codecs(e.p, e.len, c2, sizeof c2) == 0 && !strcmp(codecs, c2), "the edited init still parses");
        mp4_buf_free(&b);
        mp4_buf_free(&e);
    }
    /* moof round trip, B-frames' signed offsets included */
    mp4_sample_t s[4] = { { 1000, 3600, MP4_SYNC, 0 }, { 200, 3600, MP4_NON_SYNC, 7200 },
                          { 300, 3600, MP4_NON_SYNC, -3600 }, { 300, 3600, MP4_NON_SYNC, -3600 } };
    uint8_t mb[256];
    size_t msz = mp4_moof_size(4, 1);
    mp4_moof_build(mb, 5, 123456789012ull, s, 4, 1);
    mp4_moof_t m;
    mp4_sample_t x;
    CHECK(mp4_moof_parse(mb, msz, &m) == 0 && m.seq == 5 && m.tfdt == 123456789012ull && m.n == 4 &&
          m.data_size == 1800 && m.dur == 14400 && m.data_offset == msz + 8 && m.first_flags == MP4_SYNC, "moof parse");
    mp4_moof_sample(mb, &m, 2, &x);
    CHECK(x.cts == -3600 && x.size == 300, "moof sample with a negative offset");
    mp4_moof_patch(mb, &m, 77, 42);
    CHECK(mp4_moof_parse(mb, msz, &m) == 0 && m.seq == 77 && m.tfdt == 42, "moof patch");
}

/* ---- the camera's sound as track 2 ------------------------------------------------------- */

/* An AU with start codes as an MP4 sample: 4-byte lengths. */
static size_t to_sample(const uint8_t *au, size_t len, uint8_t *out)
{
    size_t pos = 0, nl, o = 0;
    const uint8_t *nal;
    while ((nal = au_next_nal(au, len, &pos, &nl))) {
        out[o++] = (uint8_t)(nl >> 24);
        out[o++] = (uint8_t)(nl >> 16);
        out[o++] = (uint8_t)(nl >> 8);
        out[o++] = (uint8_t)nl;
        memcpy(out + o, nal, nl);
        o += nl;
    }
    return o;
}

typedef struct {
    int      n;
    const uint8_t *p[1024];
    size_t   len[1024];
    unsigned samples[1024];
} aframes_t;

/* The AUs of an ADTS file, and its AudioSpecificConfig. */
static void adts_frames(const uint8_t *b, size_t len, aframes_t *f, uint8_t asc[2])
{
    memset(f, 0, sizeof *f);
    for (size_t i = 0; i + 7 <= len && f->n < 1024;) {
        unsigned prof = b[i + 2] >> 6, fi = (b[i + 2] >> 2) & 15, ch = (b[i + 2] & 1u) << 2 | b[i + 3] >> 6;
        size_t fl = ((size_t)(b[i + 3] & 3) << 11) | (size_t)b[i + 4] << 3 | b[i + 5] >> 5;
        size_t hl = (b[i + 1] & 1) ? 7 : 9;
        asc[0] = (uint8_t)((prof + 1) << 3 | fi >> 1);
        asc[1] = (uint8_t)((fi & 1) << 7 | ch << 3);
        f->p[f->n] = b + i + hl;
        f->len[f->n] = fl - hl;
        f->samples[f->n++] = 1024;
        i += fl;
    }
}

/* The packets of an Ogg Opus file after its two headers. */
static void ogg_packets(const uint8_t *b, size_t len, aframes_t *f, uint8_t *store)
{
    memset(f, 0, sizeof *f);
    size_t plen = 0, used = 0;
    int pkts = 0;
    for (size_t i = 0; i + 27 <= len && !memcmp(b + i, "OggS", 4) && f->n < 1024;) {
        unsigned nseg = b[i + 26];
        size_t p = i + 27 + nseg;
        for (unsigned k = 0; k < nseg; ++k) {
            unsigned l = b[i + 27 + k];
            memcpy(store + used + plen, b + p, l);
            plen += l;
            p += l;
            if (l < 255) {
                if (++pkts > 2 && plen) {
                    unsigned c = store[used] >> 3, per = c < 12 ? (unsigned[]){ 480, 960, 1920, 2880 }[c & 3]
                                                     : c < 16 ? ((c & 1) ? 960 : 480)
                                                              : (unsigned[]){ 120, 240, 480, 960 }[c & 3];
                    unsigned code = store[used] & 3;
                    f->p[f->n] = store + used;
                    f->len[f->n] = plen;
                    f->samples[f->n++] = per * (code == 0 ? 1 : code < 3 ? 2 : (store[used + 1] & 0x3F));
                    used += plen;
                }
                plen = 0;
            }
        }
        i = p;
    }
}

/* Count the lines of a command's output that contain `want`; -1 if it
 * could not run. */
static int run_count(const char *cmd, const char *want)
{
    FILE *f = popen(cmd, "r");
    if (!f) return -1;
    char line[512];
    int n = 0;
    while (fgets(line, sizeof line, f)) n += strstr(line, want) != NULL;
    return pclose(f) == 0 ? n : -1;
}

/* An fMP4 of the H.264 clip (25 fps, 1 s fragments) with audio track `a`
 * and its frames; then ffprobe sees both tracks and ffmpeg decodes them. */
static void av_file(const char *name, const mp4_audio_t *a, const aframes_t *f)
{
    mp4_track_t t;
    clip_ps(&g_h264, &t);
    mp4_buf_t b = { 0 };
    CHECK(mp4_init_av(&b, &t, a, -1, 0) == 0, "%s: init with sound", name);
    char path[512];
    snprintf(path, sizeof path, "%s/%s.mp4", g_work, name);
    FILE *out = fopen(path, "wb");
    if (!out) return;
    fwrite(b.p, 1, b.len, out);
    static uint8_t data[4 << 20];
    static mp4_sample_t vs[64], as[256];
    static uint8_t moof[16384];
    uint64_t vt = 0, at = 0;
    int ai = 0, vi = 0;
    for (uint32_t frag = 1; frag <= 4; ++frag) {
        size_t dl = 0;
        uint32_t nv = 0, na = 0;
        for (; nv < 25; ++nv, ++vi) {
            size_t n = to_sample(g_h264.au[vi % g_h264.n].p, g_h264.au[vi % g_h264.n].len, data + dl);
            vs[nv] = (mp4_sample_t){ (uint32_t)n, 3600, g_h264.au[vi % g_h264.n].key ? MP4_SYNC : MP4_NON_SYNC, 0 };
            dl += n;
        }
        /* The sound of the same second, after the pictures. */
        uint64_t end = (uint64_t)frag * a->rate;
        uint64_t atfdt = at;
        while (at < end && na < 256) {
            int k = ai++ % f->n;
            memcpy(data + dl, f->p[k], f->len[k]);
            dl += f->len[k];
            as[na++] = (mp4_sample_t){ (uint32_t)f->len[k], f->samples[k], 0, 0 };
            at += f->samples[k];
        }
        size_t ms = mp4_moof_size_av(nv, 0, na);
        mp4_moof_build_av(moof, frag, vt, vs, nv, 0, atfdt, as, na);
        mp4_moof_t m;
        CHECK(mp4_moof_parse(moof, ms, &m) == 0 && m.n == nv && m.a_n == na && m.a_tfdt == atfdt &&
                  m.a_data_offset == m.data_offset + m.data_size && m.a_data_size + m.data_size == dl,
              "%s: fragment %u parses back, sound after the pictures", name, frag);
        uint8_t mh[8] = { (uint8_t)((dl + 8) >> 24), (uint8_t)((dl + 8) >> 16), (uint8_t)((dl + 8) >> 8),
                          (uint8_t)(dl + 8), 'm', 'd', 'a', 't' };
        fwrite(moof, 1, ms, out);
        fwrite(mh, 1, 8, out);
        fwrite(data, 1, dl, out);
        vt += 90000;
    }
    fclose(out);
    mp4_buf_free(&b);
    char cmd[1200];
    snprintf(cmd, sizeof cmd, "ffprobe -v error -show_entries stream=codec_type,codec_name -of csv=p=0 '%s' 2>&1", path);
    int v = run_count(cmd, "video"), au = run_count(cmd, "audio");
    if (v < 0) {
        printf("skip: no ffprobe for %s\n", path);
        return;
    }
    snprintf(cmd, sizeof cmd, "ffmpeg -v error -i '%s' -map 0:a -f null - 2>&1", path);
    int errs = run_count(cmd, "");
    snprintf(cmd, sizeof cmd, "ffprobe -v error -select_streams a -show_entries stream=duration -of csv=p=0 '%s' 2>&1",
             path);
    FILE *pf = popen(cmd, "r");
    double dur = 0;
    if (pf) {
        if (fscanf(pf, "%lf", &dur) != 1) dur = 0;
        pclose(pf);
    }
    CHECK(v == 1 && au == 1 && errs == 0 && dur > 3.9 && dur < 4.2,
          "%s: ffprobe sees the picture and the sound (%d, %d), ffmpeg decodes it (%d errors), %.2f s", name, v, au,
          errs, dur);
}

static void test_mp4_audio(void)
{
    mp4_track_t t;
    clip_ps(&g_h264, &t);
    static const uint8_t asc[2] = { 0x14, 0x08 };
    mp4_audio_t aac = { MP4_AUDIO_AAC, 16000, 1, asc, 2, 0 }, opus = { MP4_AUDIO_OPUS, 48000, 1, NULL, 0, 312 };
    mp4_audio_t alaw = { MP4_AUDIO_ALAW, 8000, 1, NULL, 0, 0 };
    char cs[32];
    CHECK(mp4_audio_codec_string(&aac, cs, sizeof cs) == 0 && !strcmp(cs, "mp4a.40.2"), "AAC: %s", cs);
    CHECK(mp4_audio_codec_string(&opus, cs, sizeof cs) == 0 && !strcmp(cs, "opus"), "Opus: %s", cs);
    CHECK(mp4_audio_codec_string(&alaw, cs, sizeof cs) < 0, "G.711: no MSE codec");
    mp4_buf_t b = { 0 }, e = { 0 };
    CHECK(mp4_init_av(&b, &t, &aac, -1, 0) == 0 && mp4_init_codecs(b.p, b.len, cs, sizeof cs) == 0 &&
              !strncmp(cs, "avc1.", 5),
          "an init with sound: the video's codecs string still found");
    CHECK(mp4_init_edit(b.p, b.len, 45000, 7000, &e) == 0, "edited, with sound");
    /* the edit list in each track's timescale: 45000 video ticks = 0.5 s =
     * 8000 samples at 16 kHz */
    int found = 0;
    for (size_t i = 0; i + 28 < e.len; ++i)
        if (!memcmp(e.p + i + 4, "elst", 4)) {
            uint64_t media = (uint64_t)e.p[i + 24] << 56 | (uint64_t)e.p[i + 25] << 48 | (uint64_t)e.p[i + 26] << 40 |
                             (uint64_t)e.p[i + 27] << 32 | (uint64_t)e.p[i + 28] << 24 | (uint64_t)e.p[i + 29] << 16 |
                             (uint64_t)e.p[i + 30] << 8 | e.p[i + 31];
            found |= media == 45000 ? 1 : media == 8000 ? 2 : 4;
        }
    CHECK(found == 3, "edit lists: 45000 video ticks, 8000 samples (%d)", found);
    mp4_buf_free(&b);
    mp4_buf_free(&e);

    /* A damaged chunk's header: the sound's mdhd cut to 24 bytes and said
     * to be version 1, whose timescale is at 28 (an 8-byte free box after
     * it keeps the boxes around whole). Refused, not read past its end. */
    CHECK(mp4_init_av(&b, &t, &alaw, -1, 0) == 0, "an init with G.711");
    mp4_acodec_t ac;
    unsigned rate = 0;
    vg_audio_info_t ai;
    CHECK(mp4_init_audio(b.p, b.len, &ac, &rate, NULL, 0) == 0 && rate == 8000 &&
              mp4_init_audio_info(b.p, b.len, &ai) == 0 && ai.rate == 8000, "its sound: 8 kHz (%u)", rate);
    uint8_t *mdhd = NULL;
    for (size_t i = 4; i + 28 <= b.len; ++i)
        if (!memcmp(b.p + i, "mdhd", 4) && b.p[i - 4] == 0 && b.p[i - 1] == 32 && b.p[i + 4] == 0 &&
            b.p[i + 16] == 0 && b.p[i + 17] == 0 && b.p[i + 18] == 0x1f && b.p[i + 19] == 0x40)
            mdhd = b.p + i - 4;          /* version 0, 32 bytes, timescale 8000 */
    CHECK(mdhd != NULL, "the sound's mdhd");
    if (mdhd) {
        static const uint8_t cut[8] = { 0, 0, 0, 24, 'm', 'd', 'h', 'd' }, fr[8] = { 0, 0, 0, 8, 'f', 'r', 'e', 'e' };
        memcpy(mdhd, cut, 8);
        mdhd[8] = 1;
        memcpy(mdhd + 24, fr, 8);
        rate = 0;
        CHECK(mp4_init_audio(b.p, b.len, &ac, &rate, NULL, 0) < 0 && mp4_init_audio_info(b.p, b.len, &ai) < 0,
              "a short version-1 mdhd: no sound (not a timescale from the next box: %u)", rate);
    }
    mp4_buf_free(&b);

    /* moof without sound is as before; with, both trafs */
    mp4_sample_t v[2] = { { 1000, 3600, MP4_SYNC, 0 }, { 200, 3600, MP4_NON_SYNC, 0 } };
    mp4_sample_t a[3] = { { 100, 1024, 0, 0 }, { 110, 1024, 0, 0 }, { 120, 1024, 0, 0 } };
    uint8_t m1[512], m2[512];
    mp4_moof_build(m1, 3, 7200, v, 2, 0);
    mp4_moof_build_av(m2, 3, 7200, v, 2, 0, 0, NULL, 0);
    CHECK(mp4_moof_size_av(2, 0, 0) == mp4_moof_size(2, 0) && !memcmp(m1, m2, mp4_moof_size(2, 0)),
          "no sound: the same moof");
    size_t ms = mp4_moof_size_av(2, 0, 3);
    mp4_moof_build_av(m2, 9, 7200, v, 2, 0, 3072, a, 3);
    mp4_moof_t m;
    mp4_sample_t x;
    CHECK(mp4_moof_parse(m2, ms, &m) == 0 && m.n == 2 && m.data_size == 1200 && m.a_n == 3 && m.a_tfdt == 3072 &&
              m.a_data_size == 330 && m.a_dur == 3072 && m.a_data_offset == ms + 8 + 1200,
          "moof with sound parses");
    mp4_moof_audio_sample(m2, &m, 1, &x);
    CHECK(x.size == 110 && x.dur == 1024, "an audio sample");
    mp4_moof_patch_av(m2, &m, 10, 9000, 4096);
    CHECK(mp4_moof_parse(m2, ms, &m) == 0 && m.seq == 10 && m.tfdt == 9000 && m.a_tfdt == 4096, "patched");

    /* Whole files: AAC, Opus, G.711 A-law and mu-law. */
    size_t len;
    uint8_t *aacb = load("tone_16k.aac", &len);
    static aframes_t f;
    uint8_t asc2[2];
    adts_frames(aacb, len, &f, asc2);
    aac.config = asc2;
    av_file("av_aac", &aac, &f);
    free(aacb);
    uint8_t *ogg = load("tone_48k.opus", &len);
    static uint8_t store[1 << 20];
    ogg_packets(ogg, len, &f, store);
    av_file("av_opus", &opus, &f);
    free(ogg);
    static uint8_t g711[160];
    memset(g711, 0xD5, sizeof g711);
    memset(&f, 0, sizeof f);
    f.n = 1;
    f.p[0] = g711;
    f.len[0] = 160;
    f.samples[0] = 160;
    av_file("av_alaw", &alaw, &f);
    alaw.codec = MP4_AUDIO_ULAW;
    memset(g711, 0xFF, sizeof g711);
    av_file("av_ulaw", &alaw, &f);
}

/* ---- writing and reading a pool ----------------------------------------------------- */

static void test_pool_basic(void)
{
    char dir[600];
    snprintf(dir, sizeof dir, "%s/basic", g_work);
    rm_rf(dir);
    rec_pool_t p;
    rec_pool_init(&p);
    rec_pool_cfg_t cfg = pool_cfg(dir, 1, 8);
    CHECK(mount_full(&p, &cfg) == 0 && p.n == 8 && p.state == RP_READY, "a new pool of 8 chunks: %s", p.why);
    uint64_t t = record(&p, &g_h264, 0, T0, 30);
    /* a 10 s pause, then 20 s more: a gap inside the chunk */
    rec_pool_break(&p, 0, 0);
    t = record(&p, &g_h264, 0, t + 10000000, 20);
    record(&p, &g_h265, 1, T0, 20);
    rec_pool_event(&p, 0, REC_EV_MOTION, 1, T0 + 5000000);
    rec_pool_event(&p, 0, REC_EV_MOTION, 1, T0 + 6000000);   /* going on: no second record */
    rec_pool_event(&p, 0, REC_EV_MOTION, 0, T0 + 12000000);
    rec_pool_tick(&p, (time_t)(T0 / 1000000) + 20, T0 + 20000000);
    rec_pool_event(&p, 1, REC_EV_HUMAN, 1, T0 + 21000000);
    rec_pool_unmount(&p);

    CHECK(mount_full(&p, &cfg) == 0, "mounted again");
    int closed = 0, cam1 = 0;
    for (uint32_t i = 0; i < p.n; ++i) {
        closed += p.tab[i].state == RC_CLOSED;
        cam1 += p.tab[i].cam == 1 && p.tab[i].state == RC_CLOSED;
    }
    CHECK(closed >= 3 && cam1 >= 2, "closed chunks: %d, CAM1's %d", closed, cam1);
    int frags = verify_pool(&p, "basic");
    CHECK(frags > 20, "fragments read back: %d", frags);

    rec_span_t *sp;
    int n = rec_q_spans(&p, 1, 0, T0 - 1000000, T0 + 3600000000ull, &sp);
    CHECK(n == 2 && sp[0].from_us <= T0 + 100 && sp[0].to_us >= T0 + 29900000 && sp[0].to_us <= T0 + 30100000 &&
          sp[1].from_us >= T0 + 39900000 && sp[1].to_us >= T0 + 59900000,
          "CAM1: two spans around the pause: %d (%.3f-%.3f, %.3f-%.3f)", n, n ? (sp[0].from_us - T0) / 1e6 : 0,
          n ? (sp[0].to_us - T0) / 1e6 : 0, n > 1 ? (sp[1].from_us - T0) / 1e6 : 0, n > 1 ? (sp[1].to_us - T0) / 1e6 : 0);
    free(sp);
    n = rec_q_spans(&p, 2, 0, T0, T0 + 10000000, &sp);
    CHECK(n == 1 && sp[0].from_us == T0 && sp[0].to_us == T0 + 10000000, "CAM2: a span clipped to the range");
    free(sp);

    uint32_t mask;
    time_t day = (time_t)(T0 / 1000000);
    struct tm tm;
    localtime_r(&day, &tm);
    CHECK(rec_q_days(&p, 1, 0, tm.tm_year + 1900, tm.tm_mon + 1, &mask) == 0 && mask == 1u << (tm.tm_mday - 1),
          "days: the day recorded (%08x)", mask);
    CHECK(rec_q_days(&p, 3, 0, tm.tm_year + 1900, tm.tm_mon + 1, &mask) == 0 && !mask, "days: none for CAM3");

    rec_event_t *ev;
    n = rec_q_events(&p, 0, 0, T0, T0 + 60000000, 0, 100, &ev);
    CHECK(n == 2 && ev[0].cam == 1 && ev[0].type == REC_EV_MOTION && ev[0].time_us == T0 + 5000000 &&
          ev[0].dur_ms == 7000 && ev[0].chunk != REC_NONE && ev[1].cam == 2 && ev[1].type == REC_EV_HUMAN,
          "events: two, the motion lasting 7 s: %d (%u ms)", n, n ? ev[0].dur_ms : 0);
    free(ev);
    n = rec_q_events(&p, 2, 0, T0, T0 + 60000000, 1, 100, &ev);
    CHECK(n == 1 && ev[0].cam == 2, "events of CAM2 only");
    free(ev);
    n = rec_q_events(&p, 0, REC_EV_MOTION, T0 + 6000000, T0 + 60000000, 0, 100, &ev);
    CHECK(n == 0, "events from a time on");
    free(ev);
    /* The chunk's vgix has CAM1's event too. */
    int found = 0;
    for (uint32_t i = 0; i < p.n; ++i) {
        rec_event_t *ce;
        int k = rec_pool_chunk_events(&p, i, &ce);
        for (int j = 0; j < k; ++j) found += ce[j].cam == 1 && ce[j].type == REC_EV_MOTION;
        free(ce);
    }
    CHECK(found == 1, "the motion event is in its chunk's vgix: %d", found);

    /* A Mode put four analog inputs first: CAM1 is CAM5 now, CAM2 CAM6,
     * keeping their store numbers 1 and 2 (rec_ids.h); the new inputs
     * have 3, 4, 7, 8. Their recordings are found under the new channels,
     * and nothing under CAM1. */
    int ids[REC_CAMS] = { 3, 4, 7, 8, 1, 2, 5, 6 };
    for (int i = 8; i < REC_CAMS; ++i) ids[i] = i + 1;
    CHECK(rec_ids_set(ids) == 0, "the store numbers of a Mode");
    n = rec_q_spans(&p, 5, 0, T0 - 1000000, T0 + 3600000000ull, &sp);
    CHECK(n == 2, "CAM5 (CAM1 before): its two spans");
    free(sp);
    n = rec_q_spans(&p, 1, 0, T0 - 1000000, T0 + 3600000000ull, &sp);
    CHECK(n == 0, "CAM1, an analog input now: none of the camera's");
    free(sp);
    CHECK(rec_q_days(&p, 5, 0, tm.tm_year + 1900, tm.tm_mon + 1, &mask) == 0 && mask == 1u << (tm.tm_mday - 1),
          "CAM5: the day recorded");
    n = rec_q_events(&p, 0, 0, T0, T0 + 60000000, 0, 100, &ev);
    CHECK(n == 2 && ev[0].cam == 5 && ev[1].cam == 6, "events: CAM5's and CAM6's (%d: %d %d)", n, n ? ev[0].cam : 0,
          n > 1 ? ev[1].cam : 0);
    free(ev);
    n = rec_q_events(&p, 6, 0, T0, T0 + 60000000, 0, 100, &ev);
    CHECK(n == 1 && ev[0].cam == 6 && ev[0].type == REC_EV_HUMAN, "events of CAM6 (CAM2 before) only");
    free(ev);
    rec_plan_t pl;
    CHECK(rec_q_plan(&p, 5, 0, T0, T0 + 10000000, 0, 0, &pl) == 0 && pl.n > 0, "CAM5 plays: %d pieces", pl.n);
    rec_plan_free(&pl);
    int id0[REC_CAMS] = { 0 };
    rec_ids_set(id0);
    rec_pool_unmount(&p);
    rec_pool_free(&p);
}

/* ---- the writer from a shared block (au_blk.h) ----------------------------------------- */

/* A stream's samples, the mdat bytes of its chunks' fragments in order. */
static uint8_t *samples_of(rec_pool_t *p, int cam, size_t *len)
{
    uint8_t *out = NULL;
    *len = 0;
    for (uint32_t i = 0; i < p->n; ++i) {
        rec_chunk_t c;
        rec_frag_t *fr;
        if (p->tab[i].state != RC_CLOSED || p->tab[i].cam != cam) continue;
        int n = rec_pool_frags(p, i, &c, &fr);
        char path[600];
        rec_pool_chunk_path(p, i, path, sizeof path);
        int fd = open(path, O_RDONLY);
        for (int k = 0; k < n && fd >= 0; ++k) {
            uint32_t size = fr[k].size & REC_FRAG_SIZE_MASK;
            uint8_t *b = malloc(size);
            mp4_moof_t m;
            if (b && pread(fd, b, size, fr[k].off) == (ssize_t)size && mp4_moof_parse(b, size, &m) == 0) {
                uint8_t *o = realloc(out, *len + m.data_size);
                if (o) {
                    out = o;
                    memcpy(out + *len, b + rec_be32(b) + 8, m.data_size);
                    *len += m.data_size;
                }
            }
            free(b);
        }
        if (fd >= 0) close(fd);
        free(fr);
    }
    return out;
}

/* The same streams recorded from the AUs' bytes and from shared blocks
 * (the writer putting each unit after its length as it writes): the
 * same samples, byte for byte, and the same parameter sets. */
static void test_blk_writes(void)
{
    char dir[600];
    snprintf(dir, sizeof dir, "%s/blk", g_work);
    rm_rf(dir);
    rec_pool_t p;
    rec_pool_init(&p);
    rec_pool_cfg_t cfg = pool_cfg(dir, 1, 16);
    CHECK(mount_full(&p, &cfg) == 0, "blk: a pool: %s", p.why);
    const clip_t *clips[2] = { &g_h264, &g_h265 };
    int same_ps = 1;
    uint64_t t = T0;
    for (int i = 0; i < 12 * 25; ++i, t += FRAME) {
        for (int k = 0; k < 2; ++k) {
            const clip_t *c = clips[k];
            vg_au_t au = { .codec = c->codec, .data = c->au[i % c->n].p, .len = c->au[i % c->n].len,
                           .pts_us = t, .key = c->au[i % c->n].key };
            rec_au_t *a = rec_au_from(2 * k, 0, &au, t, 0);
            au_blk_t *bk = au_blk_new(&au);
            vg_au_t view;
            au_blk_au(bk, &view);
            rec_au_t *b = rec_au_from(2 * k + 1, 0, &view, t, 0);
            au_blk_unref(bk);       /* the rec_au_t keeps its own */
            if (!a || !b) {
                CHECK(0, "blk: AU %d made (%p %p)", i, (void *)a, (void *)b);
                free(a);
                if (b) au_blk_unref(b->blk);
                free(b);
                continue;
            }
            same_ps &= a->len == b->len && a->n_ps == b->n_ps && !b->data && b->blk;
            for (int j = 0; j < 3; ++j)
                same_ps &= a->ps_len[j] == b->ps_len[j] && (!a->ps_len[j] || !memcmp(a->ps[j], b->ps[j], a->ps_len[j]));
            rec_pool_put(&p, a);
            rec_pool_put(&p, b);
            free(a);
            au_blk_unref(b->blk);
            free(b);
        }
        if (i % 25 == 24) rec_pool_tick(&p, (time_t)(t / 1000000), t);
    }
    CHECK(same_ps, "blk: the same length and parameter sets as a copy");
    rec_pool_unmount(&p);
    CHECK(mount_full(&p, &cfg) == 0, "blk: mounted again");
    for (int k = 0; k < 2; ++k) {
        size_t la, lb;
        uint8_t *sa = samples_of(&p, 2 * k + 1, &la), *sb = samples_of(&p, 2 * k + 2, &lb);
        CHECK(la > 100000 && la == lb && !memcmp(sa, sb, la), "blk: %s written from blocks as from copies (%zu, %zu bytes)",
              k ? "H.265" : "H.264", la, lb);
        free(sa);
        free(sb);
    }
    rec_pool_unmount(&p);
    rec_pool_free(&p);
}

/* ---- a target's own size (record_targets[].size_gb) ---------------------------------- */

static void test_pool_target_size(void)
{
    char dir[600], path[700];
    snprintf(dir, sizeof dir, "%s/tsize", g_work);
    rm_rf(dir);
    rec_pool_t p;
    rec_pool_init(&p);
    rec_pool_cfg_t cfg = pool_cfg(dir, 1, 8);
    CHECK(mount_full(&p, &cfg) == 0 && p.n == 8, "a pool of 8 chunks: %s", p.why);
    uint64_t t = record(&p, &g_h264, 0, T0, 120);
    record(&p, &g_h264, 1, T0, 60);
    (void)t;
    rec_pool_unmount(&p);
    int used = 0;
    CHECK(mount_full(&p, &cfg) == 0, "mounted again");
    for (uint32_t i = 0; i < p.n; ++i) used += p.tab[i].state == RC_CLOSED;
    rec_pool_unmount(&p);

    /* The global size lowered: a pool never shrinks for it. */
    cfg = pool_cfg(dir, 1, 4);
    CHECK(mount_full(&p, &cfg) == 0 && p.n == 8 && p.want == 8, "record.pool_mb lowered: still 8 (%u, %u)", p.n,
          p.want);
    rec_pool_unmount(&p);

    /* The target's own size lowered: cut to it, the files past it gone. */
    cfg = pool_cfg(dir, 1, 4);
    cfg.shrink = 1;
    CHECK(mount_full(&p, &cfg) == 0 && p.n == 4 && p.want == 4 && p.state == RP_READY,
          "the target's size, 4 MiB: 4 chunks (%u, want %u): %s", p.n, p.want, p.why);
    rec_pool_chunk_path(&p, 4, path, sizeof path);
    struct stat st;
    CHECK(stat(path, &st) < 0 && errno == ENOENT, "chunk 4's file deleted");
    int kept = 0;
    for (uint32_t i = 0; i < p.n; ++i) kept += p.tab[i].state == RC_CLOSED;
    CHECK(used > 4 && kept >= 1 && kept <= 4, "closed chunks: %d before, %d kept", used, kept);
    CHECK(verify_pool(&p, "tsize") > 0, "what is kept reads back");
    record(&p, &g_h264, 0, T0 + 200000000ull, 60);
    rec_pool_unmount(&p);
    CHECK(mount_full(&p, &cfg) == 0 && p.n == 4, "mounted again: still 4 (%u), nothing bad", p.n);
    int bad = 0;
    for (uint32_t i = 0; i < p.n; ++i) bad += p.tab[i].state == RC_BAD;
    CHECK(!bad, "no bad chunk: %d", bad);
    rec_pool_unmount(&p);

    /* Raised again: it grows. */
    cfg = pool_cfg(dir, 1, 6);
    cfg.shrink = 1;
    CHECK(mount_full(&p, &cfg) == 0 && p.n == 6, "raised to 6 MiB: 6 chunks (%u)", p.n);
    /* A chunk's file gone from the middle (not a cut): the chunks after
     * it keep their video when it mounts again at its size. */
    record(&p, &g_h264, 0, T0 + 400000000ull, 120);
    rec_pool_unmount(&p);
    int later0 = 0;
    CHECK(mount_full(&p, &cfg) == 0, "mounted");
    for (uint32_t i = 3; i < p.n; ++i) later0 += p.tab[i].state == RC_CLOSED;
    rec_pool_unmount(&p);
    rec_pool_chunk_path(&p, 2, path, sizeof path);
    unlink(path);
    CHECK(mount_full(&p, &cfg) == 0 && p.n == 6, "chunk 2's file gone: mounted, 6 chunks (%u): %s", p.n, p.why);
    int later = 0;
    for (uint32_t i = 3; i < p.n; ++i) later += p.tab[i].state == RC_CLOSED;
    CHECK(later0 > 0 && later == later0, "the chunks after the hole keep their video (%d of %d)", later, later0);
    rec_pool_unmount(&p);
    /* Lowered to 4 MiB with that hole below it: the files past 4 go too
     * (the count of files stops at the hole), 3's stays. */
    cfg = pool_cfg(dir, 1, 4);
    cfg.shrink = 1;
    CHECK(mount_full(&p, &cfg) == 0 && p.n == 4, "cut to 4 past the hole: 4 chunks (%u): %s", p.n, p.why);
    rec_pool_chunk_path(&p, 4, path, sizeof path);
    int gone4 = stat(path, &st) < 0;
    rec_pool_chunk_path(&p, 5, path, sizeof path);
    int gone5 = stat(path, &st) < 0;
    rec_pool_chunk_path(&p, 3, path, sizeof path);
    CHECK(gone4 && gone5 && stat(path, &st) == 0 && p.tab[3].state == RC_CLOSED,
          "chunks 4 and 5's files gone, 3 kept with its video");
    rec_pool_unmount(&p);
    rec_pool_free(&p);
    rm_rf(dir);

    /* A new target whose size is under two chunks: two, as a pool there
     * already would keep (a 1 MiB size with 4 MiB chunks). */
    rec_pool_init(&p);
    cfg = pool_cfg(dir, 4, 1);
    cfg.shrink = 1;
    CHECK(mount_full(&p, &cfg) == 0 && p.n == 2 && p.state == RP_READY, "a new pool under two chunks: two (%u): %s",
          p.n, p.why);
    rec_pool_unmount(&p);
    rec_pool_free(&p);
    rm_rf(dir);
}

/* ---- ring, quotas, on_full ---------------------------------------------------------- */

static void test_ring(void)
{
    char dir[600];
    snprintf(dir, sizeof dir, "%s/ring", g_work);
    rm_rf(dir);
    rec_pool_t p;
    rec_pool_init(&p);
    rec_pool_cfg_t cfg = pool_cfg(dir, 1, 6);
    CHECK(mount_full(&p, &cfg) == 0 && p.n == 6, "a pool of 6");
    /* Far more than 6 MiB: the ring goes round; the oldest go first. */
    uint64_t t = T0;
    for (int k = 0; k < 8; ++k) t = record(&p, &g_h264, 0, t, 60);
    rec_pool_save(&p);
    uint64_t oldest = UINT64_MAX;
    int used = 0, max_use = 0;
    for (uint32_t i = 0; i < p.n; ++i) {
        if (p.tab[i].state != RC_CLOSED && p.tab[i].state != RC_OPEN) continue;
        ++used;
        if (p.tab[i].start_us < oldest) oldest = p.tab[i].start_us;
        if ((int)p.tab[i].use > max_use) max_use = (int)p.tab[i].use;
    }
    CHECK(used == 6 && max_use >= 2 && oldest > T0 + 60000000ull, "the ring went round: %d used, use %d, oldest +%.0f s",
          used, max_use, (oldest - T0) / 1e6);
    rec_span_t *sp;
    int n = rec_q_spans(&p, 1, 0, T0, t + 1, &sp);
    CHECK(n == 1 && sp[0].to_us > t - 5000000, "one span to the end, the chunks joined: %d", n);
    free(sp);

    /* A quota: CAM2 limited to 2 chunks takes back its own; CAM1 keeps
     * the rest. */
    cfg.quota[0] = (rec_quota_t){ .cams = 1u << 1, .bytes = { 2u << 20 } };
    rec_pool_update(&p, &cfg);
    for (int k = 0; k < 3; ++k) t = record(&p, &g_h264, 1, t, 60);
    int c2 = 0;
    for (uint32_t i = 0; i < p.n; ++i) c2 += p.tab[i].cam == 2 && p.tab[i].state != RC_FREE;
    CHECK(c2 <= 2, "CAM2 within its quota of 2 chunks: %d", c2);
    /* on_full stop: nothing is reused, the stream says it is full */
    cfg.stop_when_full = 1;
    cfg.quota[0].bytes[0] = 0;
    rec_pool_update(&p, &cfg);
    uint32_t uses[64];
    for (uint32_t i = 0; i < p.n; ++i) uses[i] = p.tab[i].use;
    t = record(&p, &g_h264, 0, t, 120);
    int reused = 0;
    for (uint32_t i = 0; i < p.n; ++i) reused += p.tab[i].use != uses[i];
    CHECK(reused == 0 && p.ws[0][0].full, "on_full stop: no chunk reused, full (%d)", reused);
    /* the age quota frees CAM2's chunks */
    cfg.stop_when_full = 0;
    cfg.quota[0].age[0] = 60;
    rec_pool_update(&p, &cfg);
    p.next_quota = 0;
    rec_pool_tick(&p, (time_t)(t / 1000000) + 3600, t + 3600000000ull);
    c2 = 0;
    for (uint32_t i = 0; i < p.n; ++i) c2 += p.tab[i].cam == 2 && p.tab[i].state == RC_CLOSED;
    CHECK(c2 == 0, "age quota: CAM2's old chunks freed (%d left)", c2);
    CHECK(rec_pool_delete(&p, 1, -1, 0, UINT64_MAX) >= 1, "delete frees CAM1's closed chunks");
    rec_pool_unmount(&p);
    CHECK(mount_full(&p, &cfg) == 0, "mounted after the frees");
    int alive = 0;
    for (uint32_t i = 0; i < p.n; ++i) alive += p.tab[i].state == RC_CLOSED;
    CHECK(alive == 0, "the freed chunks stay free: %d closed", alive);
    rec_pool_unmount(&p);
    rec_pool_free(&p);
}

/* Segments (record.block) in the pool: the writer keeps the marks the
 * store put on the AUs (rec_au_t.seg, event) in the fragments it writes,
 * through the journal and a rebuild; the chunks are filled whole all the
 * same; the segments read back between the marks and at gaps, each with
 * its bytes and kind, while the spans stay one stretch. The marks are
 * made here as rec_store does: the first keyframe 20 s after a segment
 * began. */
typedef struct {
    uint64_t start;
    int      open;
} segmk_t;

static uint64_t record_segs(rec_pool_t *p, int cam, uint64_t t0, int secs, unsigned seg_s, int event, segmk_t *m)
{
    uint64_t t = t0;
    for (int i = 0; i < secs * 25; ++i, t += FRAME) {
        const clip_t *c = &g_h264;
        vg_au_t au = { .codec = c->codec, .data = c->au[i % c->n].p, .len = c->au[i % c->n].len, .pts_us = t,
                       .key = c->au[i % c->n].key };
        rec_au_t *a = rec_au_from(cam, 0, &au, t, 0);
        if (!a) continue;
        if (a->key && (!m->open || t >= m->start + (uint64_t)seg_s * 1000000)) {
            a->seg = 1;
            m->open = 1;
            m->start = t;
        }
        a->event = (uint8_t)event;
        rec_pool_put(p, a);
        free(a);
        if (i % 25 == 24) rec_pool_tick(p, (time_t)(t / 1000000), t);
    }
    return t;
}

static int segs_of(rec_pool_t *p, uint64_t from, uint64_t to, rec_seg_t **sg, const char *what)
{
    int n = rec_q_segments(p, 1, 0, from, to, sg);
    for (int i = 0; i < n; ++i)
        printf("  %s: segment %.2f .. %.2f, %llu KiB, %s\n", what, ((double)(*sg)[i].from_us - (double)T0) / 1e6,
               ((double)(*sg)[i].to_us - (double)T0) / 1e6, (unsigned long long)((*sg)[i].bytes >> 10),
               (*sg)[i].event ? "event" : "continuous");
    return n;
}

static void test_segments_pool(void)
{
    char dir[600], path[700];
    snprintf(dir, sizeof dir, "%s/segments", g_work);
    rm_rf(dir);
    rec_pool_t p;
    rec_pool_init(&p);
    rec_pool_cfg_t cfg = pool_cfg(dir, 1, 12);
    CHECK(mount_full(&p, &cfg) == 0 && p.n == 12, "a pool of 12 chunks of 1 MiB");
    segmk_t m = { 0 };
    /* 70 s continuous, then 30 s for an event without a pause. */
    uint64_t t = record_segs(&p, 0, T0, 70, 20, 0, &m);
    m.open = 0;
    t = record_segs(&p, 0, t, 30, 20, 1, &m);
    rec_pool_tick(&p, (time_t)(t / 1000000), t);
    rec_seg_t *sg;
    int n = segs_of(&p, T0, t, &sg, "pool");
    int ok = n == 6, joined = 1;
    uint64_t bytes = 0;
    for (int i = 0; ok && i < n; ++i) {
        bytes += sg[i].bytes;
        if (i) joined &= sg[i].from_us >= sg[i - 1].to_us && sg[i].from_us - sg[i - 1].to_us < 500000;
        uint64_t len = sg[i].to_us - sg[i].from_us;
        ok &= i == 3 || i == 5 ? len <= 20500000 : len >= 19500000 && len <= 22500000;
        ok &= sg[i].event == (i >= 4);
    }
    CHECK(ok && joined && sg[0].from_us == T0, "70 s by 20 s and 30 s of an event: 6 segments, end to end, %d", n);
    /* The chunks are filled whole: closed only when full. */
    int closed = 0, full = 1;
    uint64_t data = 0;
    for (uint32_t i = 0; i < p.n; ++i) {
        const rec_chunk_t *c = &p.tab[i];
        if (c->state != RC_CLOSED && c->state != RC_OPEN) continue;
        data += c->bytes - REC_VGCH_SIZE - c->init_len;
        if (c->state != RC_CLOSED) continue;
        ++closed;
        full &= c->bytes + (128u << 10) > p.chunk_bytes;
    }
    CHECK(closed >= 3 && full, "the chunks filled whole (%d closed)", closed);
    CHECK(bytes > data - data / 50 && bytes <= data, "the segments' bytes are the chunks' video: %llu of %llu",
          (unsigned long long)bytes, (unsigned long long)data);
    free(sg);
    rec_span_t *sp;
    int ns = rec_q_spans(&p, 1, 0, T0, t, &sp);
    CHECK(ns == 1, "one span on the timeline: %d", ns);
    free(sp);
    /* A range in the middle: the segments it touches, whole. */
    n = rec_q_segments(&p, 1, 0, T0 + 30000000, T0 + 31000000, &sg);
    CHECK(n == 1 && sg[0].from_us < T0 + 30000000 && sg[0].to_us > T0 + 31000000, "one segment, whole: %d", n);
    free(sg);

    /* A pause: what follows is a segment of its own. */
    rec_pool_break(&p, 0, 0);
    m.open = 0;
    uint64_t t2 = record_segs(&p, 0, t + 10000000, 10, 20, 0, &m);
    n = rec_q_segments(&p, 1, 0, T0, t2, &sg);
    CHECK(n == 7 && sg[6].from_us >= t + 10000000 && !sg[6].event, "after a pause: %d segments", n);
    free(sg);

    /* Through the journal (no table saved since), and a rebuild. */
    rec_pool_tick(&p, (time_t)(t2 / 1000000) + 120, t2 + 120000000);
    rec_pool_unmount(&p);
    CHECK(rec_pool_mount(&p, &cfg, (time_t)(t2 / 1000000)) == 0, "mounted again");
    n = rec_q_segments(&p, 1, 0, T0, t2, &sg);
    CHECK(n == 7 && sg[4].event && !sg[3].event, "after a restart: %d segments", n);
    free(sg);
    rec_pool_unmount(&p);
    static const char *const files[] = { "index/chunks.a", "index/chunks.b", "index/journal", "index/events.log" };
    for (int i = 0; i < 4; ++i) {
        snprintf(path, sizeof path, "%s/%s", dir, files[i]);
        unlink(path);
    }
    CHECK(mount_full(&p, &cfg) == 0, "rebuilt");
    n = segs_of(&p, T0, t2, &sg, "rebuilt");
    CHECK(n == 7 && sg[4].event && !sg[3].event && !sg[6].event, "the marks in the chunks: %d segments", n);
    free(sg);
    rec_pool_unmount(&p);
    rec_pool_free(&p);
    rm_rf(dir);
}

/* A quota shared by two cameras: what they keep together stays under its
 * size, whichever of them recorded it, the oldest of either going first;
 * its age applies to both; a camera outside it is left alone. */
static int cam_chunks(const rec_pool_t *p, int cam, int closed_only, uint64_t *oldest)
{
    int n = 0;
    if (oldest) *oldest = UINT64_MAX;
    for (uint32_t i = 0; i < p->n; ++i) {
        const rec_chunk_t *c = &p->tab[i];
        if (c->cam != cam || c->state == RC_FREE || c->state == RC_BAD || (closed_only && c->state != RC_CLOSED))
            continue;
        ++n;
        if (oldest && c->start_us < *oldest) *oldest = c->start_us;
    }
    return n;
}

static void test_quota_shared(void)
{
    char dir[600];
    snprintf(dir, sizeof dir, "%s/quota", g_work);
    rm_rf(dir);
    rec_pool_t p;
    rec_pool_init(&p);
    rec_pool_cfg_t cfg = pool_cfg(dir, 1, 12);
    cfg.quota[0] = (rec_quota_t){ .cams = 1u << 0 | 1u << 1, .bytes = { 4u << 20 } };
    CHECK(mount_full(&p, &cfg) == 0 && p.n == 12, "a pool of 12, CAM1 and CAM2 sharing 4 chunks");
    uint64_t t = T0;
    t = record(&p, &g_h264, 0, t, 240);
    t = record(&p, &g_h264, 2, t, 120);
    uint64_t old1;
    int c1 = cam_chunks(&p, 1, 0, &old1), c3 = cam_chunks(&p, 3, 0, NULL);
    CHECK(c1 == 4 && c3 >= 2 && c1 + c3 <= 12, "CAM1 alone at the quota's 4 chunks (%d), CAM3 beside it (%d)", c1, c3);
    t = record(&p, &g_h264, 1, t, 120);
    uint64_t now1;
    int n1 = cam_chunks(&p, 1, 0, &now1), n2 = cam_chunks(&p, 2, 0, NULL);
    CHECK(n1 + n2 <= 4 && n2 >= 2 && n1 < c1 && now1 > old1,
          "CAM2 took CAM1's oldest: together %d + %d within the 4 shared", n1, n2);
    CHECK(cam_chunks(&p, 3, 0, NULL) == c3, "CAM3, in no quota, kept its %d chunks", c3);

    /* The size lowered: the oldest of either go down to it. */
    for (int cam = 0; cam < 3; ++cam) rec_pool_close_stream(&p, cam, 0);
    cfg.quota[0].bytes[0] = 2u << 20;
    rec_pool_update(&p, &cfg);
    p.next_quota = 0;
    rec_pool_tick(&p, (time_t)(t / 1000000), t);
    n1 = cam_chunks(&p, 1, 0, NULL);
    n2 = cam_chunks(&p, 2, 0, NULL);
    CHECK(n1 + n2 == 2 && n2 == 2, "lowered to 2 chunks: CAM1's go first (%d CAM1, %d CAM2)", n1, n2);

    /* The age applies to each camera of it. */
    cfg.quota[0].age[0] = 60;
    rec_pool_update(&p, &cfg);
    p.next_quota = 0;
    rec_pool_tick(&p, (time_t)(t / 1000000) + 3600, t + 3600000000ull);
    CHECK(!cam_chunks(&p, 1, 1, NULL) && !cam_chunks(&p, 2, 1, NULL) && cam_chunks(&p, 3, 1, NULL) == c3,
          "the age quota freed CAM1's and CAM2's chunks, not CAM3's");
    rec_pool_unmount(&p);
    rec_pool_free(&p);
}

/* ---- sub-streams ---------------------------------------------------------------------- */

/* Record camera `cam`'s main stream (the clip at 25 fps) and its sub-stream
 * (`sub`, the clip at a quarter of that: a quarter of the bitrate) for
 * `secs` seconds from `t0`; returns the time after. */
static uint64_t record_both(rec_pool_t *p, const clip_t *main, const clip_t *sub, int cam, uint64_t t0, int secs,
                            int *sub_i)
{
    uint64_t t = t0;
    for (int i = 0; i < secs * 25; ++i, t += FRAME) {
        feed_s(p, main, i, cam, 0, t);
        if (i % 4 == 0) feed_s(p, sub, (*sub_i)++, cam, 1, t);
        if (i % 25 == 24) rec_pool_tick(p, (time_t)(t / 1000000), t);
    }
    return t;
}

/* ---- time-lapses (lapse.h) ---- */

typedef struct {
    uint8_t *b;
    size_t   len, cap;
    int      stop_at;                   /* pieces taken before it stops; 0: all */
    int      calls;
} lapse_out_t;

static int lapse_take(void *user, const void *d, size_t n)
{
    lapse_out_t *o = user;
    if (o->stop_at && ++o->calls > o->stop_at) return -1;
    if (o->len + n > o->cap) {
        size_t c = (o->len + n) * 2;
        uint8_t *b = realloc(o->b, c);
        if (!b) return -1;
        o->b = b;
        o->cap = c;
    }
    memcpy(o->b + o->len, d, n);
    o->len += n;
    return 0;
}

static uint32_t be32(const uint8_t *b) { return (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3]; }

/* The box at `path` ("moov/trak") in b[0..len): its body and length. */
static const uint8_t *box_at(const uint8_t *b, size_t len, const char *path, size_t *bl)
{
    while (len >= 8) {
        size_t l = be32(b);
        if (l < 8 || l > len) return NULL;
        if (!memcmp(b + 4, path, 4)) {
            if (!path[4]) return *bl = l - 8, b + 8;
            return box_at(b + 8, l - 8, path + 5, bl);
        }
        b += l;
        len -= l;
    }
    return NULL;
}

/* The file in `o` is `n` pictures of `dur` ticks, each where the index
 * says: an mdat's whole body. */
static int lapse_file_ok(const lapse_out_t *o, int n, uint32_t dur)
{
    size_t l;
    const uint8_t *z = box_at(o->b, o->len, "moov/trak/mdia/minf/stbl/stsz", &l);
    if (!z || l != 12 + 4 * (size_t)n || be32(z + 8) != (uint32_t)n) return 0;
    const uint8_t *c = box_at(o->b, o->len, "moov/trak/mdia/minf/stbl/stco", &l);
    if (!c || l != 8 + 4 * (size_t)n || be32(c + 4) != (uint32_t)n) return 0;
    const uint8_t *t = box_at(o->b, o->len, "moov/trak/mdia/minf/stbl/stts", &l);
    if (!t || l != 16 || be32(t + 4) != 1 || be32(t + 8) != (uint32_t)n || be32(t + 12) != dur) return 0;
    if (box_at(o->b, o->len, "moov/mvex", &l)) return 0;
    for (int i = 0; i < n; ++i) {
        uint32_t at = be32(c + 8 + 4 * i), sz = be32(z + 12 + 4 * i);
        if (at < 8 || at + (size_t)sz > o->len || be32(o->b + at - 8) != sz + 8 || memcmp(o->b + at - 4, "mdat", 4)) return 0;
    }
    return 1;
}

static void test_lapse(rec_pool_t *p, uint64_t t0, uint64_t change, uint64_t t1)
{
    int a, b;
    CHECK(lapse_hours_parse("08:00-18:30", &a, &b) == 0 && a == 480 && b == 1110, "hours read");
    CHECK(lapse_hours_parse("", &a, &b) == 0 && a == b, "no hours: all day");
    CHECK(lapse_hours_parse("22:00-24:00", &a, &b) == 0 && a == 1320 && b == 0, "hours to midnight");
    CHECK(lapse_hours_parse("8-18", &a, &b) < 0 && lapse_hours_parse("08:00-25:00", &a, &b) < 0 &&
          lapse_hours_parse("08:00-18:00x", &a, &b) < 0 && lapse_hours_parse("24:00-08:00", &a, &b) < 0, "bad hours refused");
    /* over midnight, whatever the time zone: of the minutes of a day, 120 */
    int in = 0;
    for (int m = 0; m < 1440; ++m) in += lapse_in_hours(t0 + (uint64_t)m * 60000000, 23 * 60, 60);
    CHECK(in == 120, "23:00-01:00 is two hours of a day (%d min)", in);

    char err[128] = "";
    lapse_info_t li;
    lapse_req_t r = { .cam = 1, .stream = 0, .from_us = t0, .to_us = t1, .speed = 1 };
    CHECK(lapse_resolve(p, &r, &li, err, sizeof err) == 0 && li.fps == LAPSE_FPS_MIN && li.key_s > 0.5 && li.key_s < 5 &&
          fabs(li.speed - li.key_s * LAPSE_FPS_MIN) < 0.01, "too slow: the slowest there is (%.2fx, a keyframe every %.2f s)",
          li.speed, li.key_s);
    double key = li.key_s;

    /* A picture each step, a keyframe each, none twice. */
    r.speed = key * 25 * 3;
    CHECK(lapse_resolve(p, &r, &li, err, sizeof err) == 0 && li.fps == LAPSE_FPS, "fast enough for 25 a second (%u)", li.fps);
    rec_plan_t pl;
    CHECK(lapse_plan(p, &r, &li, t0, &pl) == 0 && pl.n > 2 && !pl.format_change, "a plan of %d pictures", pl.n);
    double want = (double)li.recorded_us / (double)li.step_us;
    CHECK(fabs(pl.n - want) <= want * 0.1 + 1, "as many as steps in the recording (%d of %.1f)", pl.n, want);
    int even = 1;
    for (int i = 1; i < pl.n; ++i) {
        double d = (double)(pl.p[i].chunk_start_us + pl.p[i].t_ms * 1000ull) - (double)(pl.p[i - 1].chunk_start_us + pl.p[i - 1].t_ms * 1000ull);
        if (d < (double)li.step_us - key * 1.1e6 || d > (double)li.step_us + key * 1.1e6) even = 0;
    }
    CHECK(even, "evenly apart");
    lapse_out_t o = { 0 };
    uint64_t next = 1;
    CHECK(lapse_send(p, &pl, li.fps, 0, &next, lapse_take, &o) == 0 && !next && lapse_file_ok(&o, pl.n, MP4_TIMESCALE / 25),
          "the file: every picture where its index says (%zu bytes)", o.len);
    uint64_t est = lapse_bytes(p, &pl);
    CHECK(est > o.len * 7 / 10 && est < o.len * 13 / 10, "its size told before (%llu, was %zu)", (unsigned long long)est, o.len);
    /* No larger than asked: the rest from next_us on. */
    size_t whole = o.len, most = o.len / 2 + 6000;
    o.len = 0;
    CHECK(lapse_send(p, &pl, li.fps, most, &next, lapse_take, &o) == 0 && next > t0 && next < t1 && o.len <= most,
          "cut at %zu bytes (%zu)", most, o.len);
    size_t part = o.len;
    rec_plan_t rest;
    o.len = 0;
    CHECK(lapse_plan(p, &r, &li, next, &rest) == 0 && rest.n > 0 && rest.n < pl.n &&
          lapse_send(p, &rest, li.fps, 0, &next, lapse_take, &o) == 0 && part + o.len > whole, "... and the rest (%d)", rest.n);
    rec_plan_free(&rest);
    /* The sink stops: said so. */
    lapse_out_t s = { .stop_at = 4 };
    CHECK(lapse_send(p, &pl, li.fps, 0, &next, lapse_take, &s) < 0, "a sink that stops");
    free(s.b);
    rec_plan_free(&pl);

    /* A length instead of a speed. */
    lapse_req_t l = { .cam = 1, .from_us = t0, .to_us = t1, .length_s = 1 };
    CHECK(lapse_resolve(p, &l, &li, err, sizeof err) == 0 && fabs(li.speed - (double)li.recorded_us / 1e6) < 1 + key * 5,
          "1 s long: %.0fx", li.speed);

    /* The format changes: a file each. */
    lapse_req_t f = { .cam = 1, .stream = 1, .from_us = change - 60000000, .to_us = t1, .speed = 1 };
    lapse_part_t part2[4];
    int n = lapse_look(p, &f, &li, part2, 4, err, sizeof err);
    CHECK(n == 2 && part2[0].frames && part2[1].frames && part2[0].to_us == part2[1].from_us && part2[1].to_us == t1,
          "a file for each format (%d)", n);
    for (int i = 0; i < n; ++i) {
        o.len = 0;
        CHECK(lapse_plan(p, &f, &li, part2[i].from_us, &pl) == 0 && lapse_send(p, &pl, li.fps, 0, &next, lapse_take, &o) == 0 &&
              lapse_file_ok(&o, pl.n, MP4_TIMESCALE / li.fps), "file %d of them", i + 1);
        size_t bl;
        const uint8_t *d = box_at(o.b, o.len, "moov/trak/mdia/minf/stbl/stsd", &bl);
        CHECK(d && bl > 16 && !memcmp(d + 12, i ? "hvc1" : "avc1", 4), "... in its own format");
        rec_plan_free(&pl);
    }
    free(o.b);
    /* One of several is made as they all are, whatever its keyframes say. */
    lapse_req_t g = { .cam = 1, .stream = 1, .from_us = part2[1].from_us, .to_us = t1, .speed = 50, .fps = 10 };
    CHECK(lapse_resolve(p, &g, &li, err, sizeof err) == 0 && li.fps == 10 && li.step_us == 5000000, "10 a second as told (%u, %s)", li.fps, err);
    g.fps = 26;
    CHECK(lapse_resolve(p, &g, &li, err, sizeof err) < 0, "26 a second refused");
    n = lapse_look(p, &f, &li, part2, 1, err, sizeof err);
    CHECK(n < 0 && strstr(err, "more than 1 files"), "more files than there is room for: none told (%s)", err);

    /* Only hours it was not recorded in; nothing at all; bad values. */
    time_t ts = (time_t)(t0 / 1000000);
    struct tm tm;
    localtime_r(&ts, &tm);
    r.day_a = ((tm.tm_hour + 6) % 24) * 60;
    r.day_b = r.day_a + 60;
    CHECK(lapse_resolve(p, &r, &li, err, sizeof err) < 0 && strstr(err, "nothing recorded"), "other hours: %s", err);
    r.day_a = r.day_b = 0;
    r.from_us = t1 + 1000000000ull;
    r.to_us = t1 + 2000000000ull;
    CHECK(lapse_resolve(p, &r, &li, err, sizeof err) < 0 && strstr(err, "nothing recorded"), "later: %s", err);
    r.speed = NAN;
    CHECK(lapse_resolve(p, &r, &li, err, sizeof err) < 0, "neither a speed nor a length");
    r.speed = 0;
    r.length_s = INFINITY;
    CHECK(lapse_resolve(p, &r, &li, err, sizeof err) < 0, "an endless length");
}

typedef struct {
    int      chunks[REC_STREAMS];
    uint64_t oldest[REC_STREAMS];
} kinds_t;

static kinds_t kinds(const rec_pool_t *p, int cam)
{
    kinds_t k;
    memset(&k, 0, sizeof k);
    for (uint32_t i = 0; i < p->n; ++i) {
        const rec_chunk_t *c = &p->tab[i];
        if ((c->state != RC_OPEN && c->state != RC_CLOSED) || c->cam != cam || c->stream >= REC_STREAMS) continue;
        k.chunks[c->stream]++;
        if (!k.oldest[c->stream] || c->start_us < k.oldest[c->stream]) k.oldest[c->stream] = c->start_us;
    }
    return k;
}

/* A camera that changes its parameter sets, not its picture, and back: one
 * file, each picture after its own sets. */
static void test_lapse_sets(void)
{
    static clip_t c;
    c = g_h264;
    size_t len = 0;
    for (int i = 0; i < c.n; ++i) len += c.au[i].len;
    c.buf = malloc(len);
    if (!c.buf) return;
    int sps = 0;
    size_t o = 0;
    for (int i = 0; i < c.n; o += c.au[i++].len) {
        memcpy(c.buf + o, g_h264.au[i].p, c.au[i].len);
        c.au[i].p = c.buf + o;
        for (size_t k = 0; k + 6 < c.au[i].len; ++k) {
            uint8_t *q = c.buf + o + k;
            if (!q[0] && !q[1] && q[2] == 1 && (q[3] & 31) == 7) q[5] ^= 0x04, ++sps;     /* a reserved bit of the SPS */
        }
    }
    CHECK(sps > 0, "the clip with another SPS (%d)", sps);
    char dir[600];
    snprintf(dir, sizeof dir, "%s/sets", g_work);
    rm_rf(dir);
    rec_pool_t p;
    rec_pool_init(&p);
    rec_pool_cfg_t cfg = pool_cfg(dir, 1, 12);
    CHECK(mount_full(&p, &cfg) == 0, "a pool for it");
    int si = 0;
    uint64_t t = record_both(&p, &g_h264, &g_h264, 0, T0, 30, &si), t1 = t;
    t = record_both(&p, &c, &g_h264, 0, t, 30, &si);
    t = record_both(&p, &g_h264, &g_h264, 0, t, 30, &si);
    char err[128] = "";
    lapse_info_t li;
    lapse_part_t part[4];
    lapse_req_t r = { .cam = 1, .from_us = T0, .to_us = t, .speed = 1 };
    int n = lapse_look(&p, &r, &li, part, 4, err, sizeof err);
    CHECK(n == 1 && part[0].to_us == t, "other parameter sets: still one file (%d, %s)", n, err);
    rec_plan_t pl;
    lapse_out_t f = { 0 };
    uint64_t next;
    CHECK(lapse_plan(&p, &r, &li, T0, &pl) == 0 && pl.n_alt == 1 && !pl.format_change, "one more set of them (%d)", pl.n_alt);
    CHECK(lapse_send(&p, &pl, li.fps, 0, &next, lapse_take, &f) == 0 && lapse_file_ok(&f, pl.n, MP4_TIMESCALE / li.fps),
          "the file");
    size_t l;
    const uint8_t *co = box_at(f.b, f.len, "moov/trak/mdia/minf/stbl/stco", &l);
    int bad = 0, other = 0;
    for (int i = 0; co && i < pl.n; ++i) {
        const uint8_t *s = f.b + be32(co + 8 + 4 * i);              /* length, SPS: 67 profile compat level */
        int in = pl.p[i].chunk_start_us + pl.p[i].t_ms * 1000ull >= t1 && pl.p[i].chunk_start_us + pl.p[i].t_ms * 1000ull < t1 + 30000000;
        if ((s[4] & 31) != 7 || !!(s[6] & 4) != in) ++bad;
        other += in;
    }
    CHECK(co && !bad && other > 2 && other < pl.n, "each picture after its own sets (%d of %d the other's, %d wrong)", other, pl.n, bad);
    rec_plan_free(&pl);
    free(f.b);
    free(c.buf);
    rec_pool_unmount(&p);
    rec_pool_free(&p);
    rm_rf(dir);
}

static void test_sub_streams(void)
{
    char dir[600], path[700];
    snprintf(dir, sizeof dir, "%s/sub", g_work);
    rm_rf(dir);
    rec_pool_t p;
    rec_pool_init(&p);
    rec_pool_cfg_t cfg = pool_cfg(dir, 1, 12);
    CHECK(mount_full(&p, &cfg) == 0 && p.n == 12, "a pool of 12 for the sub-streams");
    int si = 0;

    /* Both streams of one camera, each into chunks of its own. */
    uint64_t t = record_both(&p, &g_h264, &g_h264, 0, T0, 120, &si);
    rec_pool_event(&p, 0, REC_EV_MOTION, 1, t - 20000000);
    t = record_both(&p, &g_h264, &g_h264, 0, t, 10, &si);
    rec_pool_event(&p, 0, REC_EV_MOTION, 0, t - 5000000);
    t = record_both(&p, &g_h264, &g_h264, 0, t, 10, &si);
    kinds_t k = kinds(&p, 1);
    CHECK(k.chunks[0] >= 2 && k.chunks[1] >= 1 && k.chunks[1] < k.chunks[0] && p.ws[0][0].open && p.ws[0][1].open,
          "both streams written: %d main chunks, %d sub", k.chunks[0], k.chunks[1]);
    rec_span_t *sp;
    int n = rec_q_spans(&p, 1, 1, T0 - 1000000, t + 1, &sp);
    CHECK(n == 1 && sp[0].from_us <= T0 + 100 && sp[0].to_us > t - 2000000, "the sub-stream: one span (%d)", n);
    free(sp);
    rec_event_t *ev;
    n = rec_q_events(&p, 1, 0, T0, t, 0, 10, &ev);
    CHECK(n == 1 && ev[0].chunk < p.n && p.tab[ev[0].chunk].stream == 0 && ev[0].dur_ms == 25000,
          "the event logged once, in the main stream's chunk (%d, %u ms)", n, n ? ev[0].dur_ms : 0);
    free(ev);
    int in[REC_STREAMS] = { 0 };
    uint32_t sub_dur = 0;
    for (uint32_t i = 0; i < p.n; ++i) {
        rec_event_t *ce;
        int m = rec_pool_chunk_events(&p, i, &ce);
        for (int j = 0; j < m; ++j)
            if (ce[j].type == REC_EV_MOTION && p.tab[i].stream < REC_STREAMS) {
                in[p.tab[i].stream]++;
                if (p.tab[i].stream) sub_dur = ce[j].dur_ms;
            }
        free(ce);
    }
    CHECK(in[0] == 1 && in[1] == 1 && sub_dur == 25000, "the event is in both streams' chunks (%d, %d; %u ms)", in[0],
          in[1], sub_dur);

    /* The sub-stream changes its format: its chunk closes, the next is
     * of the new one; a plan stops there. */
    uint32_t old_idx = p.ws[0][1].idx;
    uint64_t t_change = t;
    for (int i = 0; i < 25 * 20; ++i, t += FRAME) {
        feed_s(&p, &g_h264, i, 0, 0, t);
        if (i % 4 == 0) feed_s(&p, &g_h265, i / 4, 0, 1, t);
        if (i % 25 == 24) rec_pool_tick(&p, (time_t)(t / 1000000), t);
    }
    CHECK(p.tab[old_idx].state == RC_CLOSED && p.ws[0][1].open && p.ws[0][1].idx != old_idx &&
          p.tab[p.ws[0][1].idx].codec == VG_CODEC_H265 && p.tab[p.ws[0][1].idx].stream == 1,
          "a sub-stream codec change closes its chunk (%u, now %u)", old_idx, p.ws[0][1].idx);
    rec_plan_t pl;
    CHECK(rec_q_plan(&p, 1, 1, t_change - 30000000, t, 0, 0, &pl) == 0 && pl.n > 0 && pl.format_change &&
          !strncmp(pl.codecs, "avc1", 4), "a sub-stream plan stops at the change (%d, %s)", pl.n, pl.codecs);
    /* Ranges joined stop there too; from there on (the time an answer's
     * header carries, whole ms) with `cont`, nothing of the old format. */
    uint64_t ch = pl.next_us / 1000 * 1000;
    rec_plan_free(&pl);
    rec_span_t two[2] = { { t_change - 30000000, t_change - 20000000 }, { t_change - 10000000, t } };
    CHECK(rec_q_plan_ranges(&p, 1, 1, two, 2, 0, 0, &pl) == 0 && pl.n > 0 && pl.format_change &&
          pl.next_us / 1000 * 1000 == ch && !strncmp(pl.codecs, "avc1", 4), "joined ranges stop at the change");
    rec_plan_free(&pl);
    rec_span_t rest = { ch, t };
    CHECK(rec_q_plan_ranges(&p, 1, 1, &rest, 1, 0, 1, &pl) == 0 && pl.n > 0 && !pl.format_change &&
          !strncmp(pl.codecs, "hvc1", 4) && pl.p[0].key, "... and go on from it in the new format (%s)", pl.codecs);
    rec_plan_free(&pl);
    CHECK(rec_q_plan(&p, 1, 1, t_change + 2000000, t, 0, 0, &pl) == 0 && pl.n > 0 && !strncmp(pl.codecs, "hvc1", 4),
          "and the H.265 part plays from there (%s)", pl.codecs);
    rec_plan_free(&pl);
    CHECK(rec_q_plan(&p, 1, 0, t_change - 30000000, t, 0, 0, &pl) == 0 && pl.n > 0 && !pl.format_change,
          "the main stream goes on unchanged");
    rec_plan_free(&pl);
    test_lapse(&p, T0, t_change, t);

    /* No split: the oldest chunk goes, whichever stream. Record until the
     * ring went round. */
    t = record_both(&p, &g_h264, &g_h264, 0, t, 900, &si);
    k = kinds(&p, 1);
    uint64_t now = t;
    CHECK(k.chunks[0] + k.chunks[1] == 12 && k.oldest[0] > T0 + 60000000ull,
          "no split: the ring went round (%d main, %d sub; main from -%.0f s, sub from -%.0f s)", k.chunks[0],
          k.chunks[1], (now - k.oldest[0]) / 1e6, (now - k.oldest[1]) / 1e6);
    CHECK(k.oldest[1] + 400000000ull > k.oldest[0], "no split: the sub-stream kept about as long (%.0f s vs %.0f s)",
          (now - k.oldest[1]) / 1e6, (now - k.oldest[0]) / 1e6);

    /* Half the pool for the sub-streams: the main stream's oldest go
     * first until the sub-stream has its half; then each kind goes round
     * in its own. At a quarter of the bitrate, the sub-stream is kept
     * about four times as long. */
    cfg.sub_share = 50;
    rec_pool_update(&p, &cfg);
    uint32_t uses[64];
    uint8_t was[64];
    for (uint32_t i = 0; i < p.n; ++i) {
        uses[i] = p.tab[i].use;
        was[i] = p.tab[i].stream;
    }
    int sub_taken = 0;
    for (int step = 0; step < 30; ++step) {
        t = record_both(&p, &g_h264, &g_h264, 0, t, 30, &si);
        k = kinds(&p, 1);
        for (uint32_t i = 0; i < p.n; ++i) {
            if (p.tab[i].use != uses[i] && was[i] == 1 && p.tab[i].stream == 0 && k.chunks[1] < 6) ++sub_taken;
            uses[i] = p.tab[i].use;
            was[i] = p.tab[i].stream;
        }
    }
    k = kinds(&p, 1);
    now = t;
    CHECK(!sub_taken, "split: a sub-stream within its share loses no chunk to the main stream (%d)", sub_taken);
    CHECK(k.chunks[1] == 6 && k.chunks[0] == 6, "split: 6 chunks each (%d main, %d sub)", k.chunks[0], k.chunks[1]);
    CHECK(now - k.oldest[1] > 2 * (now - k.oldest[0]),
          "split: the sub-stream kept longer (main %.0f s, sub %.0f s)", (now - k.oldest[0]) / 1e6,
          (now - k.oldest[1]) / 1e6);
    printf("sub-streams: kept with sub_share 50 %%: main %.0f s, sub (a quarter of the bitrate) %.0f s\n",
           (now - k.oldest[0]) / 1e6, (now - k.oldest[1]) / 1e6);

    /* A size quota on the sub-stream alone: it takes back its own. */
    cfg.quota[0] = (rec_quota_t){ .cams = 1u << 0, .bytes = { 0, 3u << 20 } };
    rec_pool_update(&p, &cfg);
    p.next_quota = 0;
    t = record_both(&p, &g_h264, &g_h264, 0, t, 600, &si);
    k = kinds(&p, 1);
    CHECK(k.chunks[1] <= 3 && k.chunks[0] >= 8, "a sub-stream quota of 3 chunks: %d sub, %d main", k.chunks[1],
          k.chunks[0]);
    cfg.quota[0].bytes[1] = 0;

    /* An age quota on the main stream: its old chunks go, the sub's stay. */
    rec_pool_break(&p, 0, 0);
    rec_pool_break(&p, 0, 1);
    rec_pool_close_stream(&p, 0, 0);
    rec_pool_close_stream(&p, 0, 1);
    kinds_t before = kinds(&p, 1);
    cfg.quota[0].age[0] = 60;
    rec_pool_update(&p, &cfg);
    p.next_quota = 0;
    rec_pool_tick(&p, (time_t)(t / 1000000) + 3600, t + 3600000000ull);
    k = kinds(&p, 1);
    CHECK(k.chunks[0] == 0 && k.chunks[1] == before.chunks[1] && before.chunks[1] > 0,
          "a main-stream age quota frees the main stream's chunks only (%d main, %d of %d sub)", k.chunks[0],
          k.chunks[1], before.chunks[1]);
    cfg.quota[0].age[0] = 0;
    rec_pool_update(&p, &cfg);
    t = record_both(&p, &g_h264, &g_h264, 0, t + 3600000000ull, 120, &si);
    rec_pool_close_stream(&p, 0, 0);
    rec_pool_close_stream(&p, 0, 1);
    before = kinds(&p, 1);
    CHECK(rec_pool_delete(&p, 1, 1, 0, UINT64_MAX) == before.chunks[1] && kinds(&p, 1).chunks[0] == before.chunks[0] &&
          kinds(&p, 1).chunks[1] == 0, "delete stream=sub frees the sub-stream's chunks only (%d, %d main kept)",
          before.chunks[1], before.chunks[0]);

    /* An event in both streams' chunks comes back once from a rebuild. */
    t = record_both(&p, &g_h264, &g_h264, 0, t, 20, &si);
    rec_pool_event(&p, 0, REC_EV_HUMAN, 1, t - 10000000);
    t = record_both(&p, &g_h264, &g_h264, 0, t, 5, &si);
    rec_pool_event(&p, 0, REC_EV_HUMAN, 0, t - 1000000);
    t = record_both(&p, &g_h264, &g_h264, 0, t, 5, &si);
    rec_pool_unmount(&p);
    static const char *const files[] = { "index/chunks.a", "index/chunks.b", "index/journal", "index/events.log" };
    for (int i = 0; i < 4; ++i) {
        snprintf(path, sizeof path, "%s/%s", dir, files[i]);
        unlink(path);
    }
    CHECK(mount_full(&p, &cfg) == 0, "rebuilt");
    n = rec_q_events(&p, 1, REC_EV_HUMAN, 0, UINT64_MAX, 0, 10, &ev);
    CHECK(n == 1 && ev[0].dur_ms == 14000, "a rebuilt log has the event once (%d)", n);
    free(ev);
    CHECK(verify_pool(&p, "sub-streams") > 0, "every chunk reads back");
    rec_pool_unmount(&p);
    rec_pool_free(&p);
    rm_rf(dir);
}

/* ---- the rebuild equals the index ---------------------------------------------------- */

static int same_chunk(const rec_chunk_t *a, const rec_chunk_t *b)
{
    if (a->state == RC_FREE && b->state == RC_FREE) return 1;
    return !memcmp(a, b, sizeof *a);
}

static void test_rebuild(void)
{
    char dir[600], path[700];
    snprintf(dir, sizeof dir, "%s/rebuild", g_work);
    rm_rf(dir);
    rec_pool_t p;
    rec_pool_init(&p);
    rec_pool_cfg_t cfg = pool_cfg(dir, 1, 10);
    mount_full(&p, &cfg);
    uint64_t t = T0;
    for (int k = 0; k < 6; ++k) {
        t = record(&p, &g_h264, 0, t, 40);
        record(&p, &g_h265, 1, t - 40000000, 40);
        rec_pool_event(&p, 0, REC_EV_MOTION, 1, t - 1000000);
        rec_pool_event(&p, 1, REC_EV_VEHICLE, 1, t - 500000);
        rec_pool_event(&p, 0, REC_EV_MOTION, 0, t + 4000000);
        rec_pool_event(&p, 1, REC_EV_VEHICLE, 0, t + 4500000);
        rec_pool_tick(&p, (time_t)(t / 1000000) + 6, t + 6000000);
        rec_pool_break(&p, 0, 0);
        t += 5000000;
    }
    rec_pool_unmount(&p);
    CHECK(mount_full(&p, &cfg) == 0, "mounted");
    uint32_t n = p.n;
    rec_chunk_t *saved = malloc(n * sizeof *saved);
    memcpy(saved, p.tab, n * sizeof *saved);
    rec_event_t *ev0;
    int ne0 = rec_q_events(&p, 0, 0, 0, UINT64_MAX, 0, 1000, &ev0);
    rec_pool_unmount(&p);

    /* The index gone: the chunks' headers tell it all again. */
    static const char *const files[] = { "index/chunks.a", "index/chunks.b", "index/journal", "index/events.log" };
    for (int i = 0; i < 4; ++i) {
        snprintf(path, sizeof path, "%s/%s", dir, files[i]);
        unlink(path);
    }
    CHECK(rec_pool_mount(&p, &cfg, (time_t)(t / 1000000)) == 0 && p.rebuilding, "no index: a rebuild");
    volatile int stop = 0;
    /* Recording may start before the rebuild is through: with no chunk
     * known yet, it waits (not "disk full"). */
    feed(&p, &g_h264, 0, 2, t);
    CHECK(!p.ws[2][0].open && !p.ws[2][0].full, "nothing known yet: not recording, not full");
    rec_pool_rebuild(&p, &stop);
    CHECK(!p.rebuilding && p.n == n, "rebuilt: %u chunks", p.n);
    int same = 0;
    for (uint32_t i = 0; i < n; ++i) {
        if (same_chunk(&saved[i], &p.tab[i])) ++same;
        else fprintf(stderr, "  chunk %u: saved state %d use %u nfrag %u end %llu / rebuilt state %d use %u nfrag %u end %llu\n",
                     i, saved[i].state, saved[i].use, saved[i].nfrag, (unsigned long long)saved[i].end_us,
                     p.tab[i].state, p.tab[i].use, p.tab[i].nfrag, (unsigned long long)p.tab[i].end_us);
    }
    CHECK(same == (int)n, "the rebuilt table equals the saved one: %d of %u", same, n);
    rec_event_t *ev1;
    int ne1 = rec_q_events(&p, 0, 0, 0, UINT64_MAX, 0, 1000, &ev1);
    /* What the chunks still hold: the events of the chunks not reused since. */
    int keep = 0;
    for (int i = 0; i < ne0; ++i) {
        const rec_chunk_t *c = ev0[i].chunk < n ? &saved[ev0[i].chunk] : NULL;
        if (c && c->state == RC_CLOSED && c->cam == ev0[i].cam && ev0[i].time_us >= c->start_us &&
            ev0[i].time_us <= c->end_us + 6000000)
            ev0[keep++] = ev0[i];
    }
    int ev_same = keep == ne1 && keep >= 4;
    for (int i = 0; ev_same && i < keep; ++i)
        ev_same = ev0[i].time_us == ev1[i].time_us && ev0[i].cam == ev1[i].cam && ev0[i].type == ev1[i].type &&
                  ev0[i].dur_ms == ev1[i].dur_ms && ev0[i].chunk == ev1[i].chunk;
    CHECK(ev_same, "the event log rebuilt from the chunks: %d of %d events still in chunks, %d rebuilt", keep, ne0,
          ne1);
    free(ev0);
    free(ev1);
    rec_pool_unmount(&p);
    /* and saved: no rebuild the next time */
    CHECK(rec_pool_mount(&p, &cfg, (time_t)(t / 1000000)) == 0 && !p.rebuilding, "saved after the rebuild");
    rec_pool_unmount(&p);
    rec_pool_free(&p);
    free(saved);
}

/* ---- power cuts --------------------------------------------------------------------- */

/* The disk as a power cut leaves it: writes up to number `cut` happen
 * (that one torn in half), none after; with `revert`, every write not
 * synced since is undone too (the page cache lost). */
static struct {
    long   count, cut;
    int    revert, cutting;
    struct { char path[160]; off_t off, size; size_t len; uint8_t *old; int synced; } log[200000];
    int    n_log;
} g_pc;

/* Writes are logged by file, not by descriptor: after the cut the pool
 * goes on closing and opening chunks, and their numbers come back. */
static void fd_path(int fd, char *out, size_t cap)
{
    char l[32];
    snprintf(l, sizeof l, "/proc/self/fd/%d", fd);
    ssize_t n = readlink(l, out, cap - 1);
    out[n > 0 ? n : 0] = 0;
}

static ssize_t pc_pwrite(int fd, const void *buf, size_t len, off_t off)
{
    size_t asked = len;
    if (g_pc.cutting) return (ssize_t)len;             /* the power is off: lost */
    if (++g_pc.count >= g_pc.cut) {
        g_pc.cutting = 1;
        len /= 2;
    }
    if (g_pc.revert && g_pc.n_log < (int)(sizeof g_pc.log / sizeof g_pc.log[0])) {
        __typeof__(g_pc.log[0]) *e = &g_pc.log[g_pc.n_log++];
        struct stat st;
        e->old = malloc(len ? len : 1);
        ssize_t r = pread(fd, e->old, len, off);
        e->len = r > 0 ? (size_t)r : 0;
        e->off = off;
        e->size = fstat(fd, &st) == 0 ? st.st_size : 0;
        e->synced = 0;
        fd_path(fd, e->path, sizeof e->path);
    }
    ssize_t w = pwrite(fd, buf, len, off);
    return w < 0 ? w : g_pc.cutting ? (ssize_t)asked : w;
}

static int pc_sync(int fd)
{
    if (g_pc.cutting) return 0;
    char path[160];
    fd_path(fd, path, sizeof path);
    for (int i = 0; i < g_pc.n_log; ++i)
        if (!strcmp(g_pc.log[i].path, path)) g_pc.log[i].synced = 1;
    return 0;
}

/* Undo what was not synced, newest first: old bytes back, a file grown
 * by the write back to its size. */
static void pc_revert(void)
{
    for (int i = g_pc.n_log; i-- > 0;) {
        __typeof__(g_pc.log[0]) *e = &g_pc.log[i];
        if (e->synced) continue;
        int fd = open(e->path, O_WRONLY);
        if (fd < 0) continue;
        if (e->len && pwrite(fd, e->old, e->len, e->off) < 0) {}
        struct stat st;
        if (fstat(fd, &st) == 0 && st.st_size > e->size && ftruncate(fd, e->size) < 0) {}
        close(fd);
    }
}

/* What the disk holds for sure, after each flush that happened before the cut. */
typedef struct {
    rec_chunk_t tab[16];
    uint32_t    journaled[16];          /* open chunks: fragments the journal vouches for */
    int         n, valid;
} truth_t;
static truth_t g_truth;
static rec_pool_t *g_pc_pool;

static void pc_flush(void *user)
{
    (void)user;
    if (g_pc.cutting) return;
    rec_pool_t *p = g_pc_pool;
    g_truth.n = (int)p->n;
    memcpy(g_truth.tab, p->tab, p->n * sizeof *p->tab);
    memset(g_truth.journaled, 0, sizeof g_truth.journaled);
    for (int c = 0; c < REC_CAMS; ++c)
        if (p->ws[c][0].open) g_truth.journaled[p->ws[c][0].idx] = p->ws[c][0].journaled;
    g_truth.valid = 1;
}

/* Close chunks are only vouched for once their close is in the journal:
 * truth for a chunk is the last flush's. */
static int pc_run(const char *dir, long cut, int revert, long *writes)
{
    rm_rf(dir);
    rec_pool_t p;
    rec_pool_init(&p);
    rec_pool_cfg_t cfg = pool_cfg(dir, 1, 4);
    mount_full(&p, &cfg);
    memset(&g_truth, 0, sizeof g_truth);
    g_pc.count = 0;
    g_pc.cut = cut;
    g_pc.revert = revert;
    g_pc.cutting = 0;
    g_pc.n_log = 0;
    g_pc_pool = &p;
    p.io.pwrite = pc_pwrite;
    p.io.fdatasync = pc_sync;
    p.on_flush = pc_flush;
    pc_flush(NULL);
    uint64_t t = T0;
    /* Two cameras, the first with its sub-stream too (both of its
     * streams open at the cut), the ring going round once, a pause. */
    for (int k = 0; k < 3; ++k) {
        for (int i = 0; i < 25 * 30; ++i, t += FRAME) {
            feed(&p, &g_h264, i, 0, t);
            if (i % 2 == 0) feed(&p, &g_h265, i / 2, 1, t);
            if (i % 4 == 0) feed_s(&p, &g_h265, k * 200 + i / 4, 0, 1, t);
            if (i % 25 == 24) rec_pool_tick(&p, (time_t)(t / 1000000), t);
        }
        rec_pool_break(&p, 0, 0);
    }
    *writes = g_pc.count;
    /* The power goes. */
    if (revert) pc_revert();
    for (int i = 0; i < g_pc.n_log; ++i) free(g_pc.log[i].old);
    g_pc.n_log = 0;
    rec_pool_abandon(&p);
    truth_t truth = g_truth;
    if (getenv("REC_CUT_DEBUG")) {
        char copy[700];
        snprintf(copy, sizeof copy, "%s.copy%d", dir, revert);
        fs_rm_rf(copy);
        fs_cp_a(dir, copy);
        for (int i = 0; i < truth.n; ++i)
            fprintf(stderr, "  truth chunk %d: state %d use %u nfrag %u bytes %u journaled %u\n", i, truth.tab[i].state,
                    truth.tab[i].use, truth.tab[i].nfrag, truth.tab[i].bytes, truth.journaled[i]);
    }

    /* Back on. */
    rec_pool_cfg_t c2 = cfg;
    int bad = 0;
    p.io.pwrite = NULL;
    p.io.fdatasync = NULL;
    p.on_flush = NULL;
    if (mount_full(&p, &c2) < 0) {
        CHECK(0, "cut %ld%s: does not mount: %s", cut, revert ? " (reverted)" : "", p.why);
        rec_pool_free(&p);
        return -1;
    }
    for (int i = 0; truth.valid && i < truth.n; ++i) {
        const rec_chunk_t *w = &truth.tab[i], *g = &p.tab[i];
        if (w->state == RC_CLOSED && !(g->state == RC_CLOSED && g->use == w->use && g->nfrag == w->nfrag &&
                                       g->end_us == w->end_us && g->bytes == w->bytes)) {
            /* A chunk closed and vouched for may only have been reused
             * since, never lost. */
            if (!(g->use > w->use)) {
                CHECK(0, "cut %ld%s: closed chunk %d lost (state %d use %u/%u nfrag %u/%u)", cut,
                      revert ? " (reverted)" : "", i, g->state, g->use, w->use, g->nfrag, w->nfrag);
                bad = 1;
            }
        }
        if (w->state == RC_OPEN && truth.journaled[i] &&
            !(g->use > w->use || (g->state == RC_CLOSED && g->use == w->use && g->nfrag >= truth.journaled[i]))) {
            CHECK(0, "cut %ld%s: open chunk %d lost journaled fragments (state %d use %u/%u, %u of %u)", cut,
                  revert ? " (reverted)" : "", i, g->state, g->use, w->use, g->nfrag, truth.journaled[i]);
            bad = 1;
        }
    }
    for (uint32_t i = 0; i < p.n; ++i)
        if (p.tab[i].state == RC_OPEN) {
            CHECK(0, "cut %ld: chunk %u still open after the recovery", cut, i);
            bad = 1;
        }
    if (verify_pool(&p, "after a cut") < 0) bad = 1;
    /* and it records on */
    record(&p, &g_h264, 0, t + 1000000, 20);
    rec_pool_unmount(&p);
    if (mount_full(&p, &c2) < 0 || verify_pool(&p, "after a cut, recorded on") < 0) bad = 1;
    rec_pool_unmount(&p);
    rec_pool_free(&p);
    return bad ? -1 : 0;
}

static void test_power_cut(int all)
{
    char dir[600];
    snprintf(dir, sizeof dir, "%s/cut", g_work);
    long writes = 0;
    pc_run(dir, LONG_MAX, 0, &writes);          /* no cut: count the writes */
    CHECK(writes > 100, "the scenario writes %ld times", writes);
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int runs = 0, bad = 0;
    long step = all ? 1 : writes / 97 + 1, first = 1;
    if (getenv("REC_CUT_AT")) first = step = atol(getenv("REC_CUT_AT")), writes = first;
    for (long k = first; k <= writes; k += step)
        for (int rv = 0; rv < 2; ++rv) {
            long w;
            bad += pc_run(dir, k, rv, &w) < 0;
            ++runs;
        }
    CHECK(!bad, "power cuts: %d of %d runs lost what was vouched for", bad, runs);
    printf("power cut: %d runs (every %ld of %ld writes, torn, with and without the unsynced writes) in %.1f s, "
           "%d bad\n", runs, step, writes, ms_since(&t0) / 1000, bad);
    rm_rf(dir);
}

/* ---- chunks written over their last use ---------------------------------------- */

/* A chunk reused is written over its last use's data, which the page
 * cache no longer holds: a write covering part of a page not written in
 * this use makes the kernel read that page first (one seek per picture
 * on the NT98321's disk, two thirds of the pictures dropped). Modelled:
 * a page is "there" once written whole, or after such a read; the pool
 * goes round its ring twice with H.264, H.265, a sub-stream and sound
 * off, and no write may need a read. */
static struct {
    uint32_t use[16];
    uint8_t  there[16][1024];           /* 4 MiB chunks at most */
    long     reads, writes;
    rec_pool_t *p;
} g_pg;

static ssize_t pg_pwrite(int fd, const void *buf, size_t len, off_t off)
{
    char path[160];
    fd_path(fd, path, sizeof path);
    const char *base = strrchr(path, '/');
    unsigned i;
    if (strstr(path, "/pool/c") && len && sscanf(base + 1, "c%u.mp4", &i) == 1 && i < 16) {
        /* a new use of the chunk: nothing of it cached */
        if (g_pg.p->tab[i].use != g_pg.use[i]) {
            g_pg.use[i] = g_pg.p->tab[i].use;
            memset(g_pg.there[i], 0, sizeof g_pg.there[i]);
        }
        uint64_t a = (uint64_t)off, e = a + len;
        for (uint64_t pg = a / 4096; pg * 4096 < e && pg < 1024; ++pg) {
            int whole = pg * 4096 >= a && (pg + 1) * 4096 <= e;
            if (!whole && !g_pg.there[i][pg]) {
                g_pg.reads++;
                if (getenv("PG_DEBUG"))
                    fprintf(stderr, "  read first: %s at %lld, %zu bytes\n", base + 1, (long long)off, len);
            }
            g_pg.there[i][pg] = 1;
        }
        g_pg.writes++;
    }
    return pwrite(fd, buf, len, off);
}

static void test_pages_whole(void)
{
    char dir[600];
    snprintf(dir, sizeof dir, "%s/pages", g_work);
    rm_rf(dir);
    rec_pool_t p;
    rec_pool_init(&p);
    rec_pool_cfg_t cfg = pool_cfg(dir, 1, 6);
    CHECK(mount_full(&p, &cfg) == 0 && p.n == 6, "pages: a pool of 6");
    memset(&g_pg, 0, sizeof g_pg);
    g_pg.p = &p;
    p.io.pwrite = pg_pwrite;
    uint64_t t = T0;
    for (int k = 0; k < 6; ++k) {
        for (int i = 0; i < 25 * 40; ++i, t += FRAME) {
            feed(&p, &g_h264, i, 0, t);
            if (i % 2 == 0) feed(&p, &g_h265, i / 2, 1, t);
            if (i % 4 == 0) feed_s(&p, &g_h265, k * 250 + i / 4, 0, 1, t);
            if (i % 25 == 24) rec_pool_tick(&p, (time_t)(t / 1000000), t);
        }
    }
    rec_pool_save(&p);
    int max_use = 0;
    for (uint32_t i = 0; i < p.n; ++i)
        if ((int)p.tab[i].use > max_use) max_use = (int)p.tab[i].use;
    CHECK(max_use >= 3, "pages: the ring went round (use %d)", max_use);
    CHECK(g_pg.writes > 1000 && g_pg.reads == 0, "pages: %ld chunk writes, %ld of them needing a page read first",
          g_pg.writes, g_pg.reads);
    p.io.pwrite = NULL;
    CHECK(verify_pool(&p, "pages") > 0, "pages: the fragments read back");
    rec_pool_unmount(&p);
    rec_pool_free(&p);
    rm_rf(dir);
}

/* ---- keyframes only (REC_SEND_KEYS: /record/fragments?keys=1) -------------------------- */

typedef struct {
    uint8_t *b;
    size_t   n, cap;
    uint64_t counted;                   /* REC_SEND_SIZE's lengths */
} msink_t;

static int to_mem(void *user, const void *data, size_t len)
{
    msink_t *m = user;
    if (!data) {
        m->counted += len;
        return 0;
    }
    if (m->n + len > m->cap) {
        size_t c = (m->n + len) * 2;
        uint8_t *nb = realloc(m->b, c);
        if (!nb) return -1;
        m->b = nb;
        m->cap = c;
    }
    memcpy(m->b + m->n, data, len);
    m->n += len;
    return 0;
}

/* A 2 s GOP in 1 s fragments (record.fragment_s 1): the GOP goes on in
 * fragments that do not start with a keyframe. Keyframes only: a moof
 * and an mdat for each keyframe, its one sample lasting the whole GOP,
 * so one keyframe ends where the next begins (no holes); the sizes
 * counted first (REC_SEND_SIZE) are the bytes sent. */
static void test_send_keys(void)
{
    char dir[600];
    snprintf(dir, sizeof dir, "%s/sendkeys", g_work);
    rm_rf(dir);
    rec_pool_t p;
    rec_pool_init(&p);
    rec_pool_cfg_t cfg = pool_cfg(dir, 1, 4);
    cfg.fragment_s = 1;
    mount_full(&p, &cfg);
    uint64_t t = T0;
    for (int i = 0; i < 250; ++i, t += FRAME) {
        int key = i % 50 == 0;
        vg_au_t au = { .codec = VG_CODEC_H264, .data = g_h264.au[key ? 0 : 1 + i % 20].p,
                       .len = g_h264.au[key ? 0 : 1 + i % 20].len, .pts_us = t, .key = key };
        rec_au_t *a = rec_au_from(0, 0, &au, t, 0);
        rec_pool_put(&p, a);
        free(a);
        if (i % 25 == 24) rec_pool_tick(&p, (time_t)(t / 1000000), t);
    }
    rec_pool_unmount(&p);
    mount_full(&p, &cfg);
    rec_plan_t pl;
    int pr = rec_q_plan(&p, 1, 0, T0, T0 + 10000000, 0, 0, &pl);
    int nkey = 0, nplain = 0;
    for (int i = 0; pr == 0 && i < pl.n; ++i) pl.p[i].key ? ++nkey : ++nplain;
    CHECK(pr == 0 && nkey >= 4 && nplain >= nkey, "keys: a 2 s GOP in 1 s fragments (%d with a keyframe, %d without)",
          nkey, nplain);
    msink_t m = { 0 };
    int s1 = pr == 0 ? rec_q_send(&p, &pl, pl.first_tick, REC_GAPS_KEEP | REC_SEND_KEYS | REC_SEND_SIZE, 1, to_mem, &m)
                     : -1;
    int s2 = pr == 0 ? rec_q_send(&p, &pl, pl.first_tick, REC_GAPS_KEEP | REC_SEND_KEYS, 1, to_mem, &m) : -1;
    CHECK(s1 == 0 && s2 == 0 && m.n && m.counted == m.n, "keys: the size counted is what is sent (%llu, %zu)",
          (unsigned long long)m.counted, m.n);
    int frags = 0, one = 1, holes = 0, keyok = 1;
    uint64_t end = 0;
    for (size_t at = 0; at + 8 <= m.n;) {
        uint32_t sz = rec_be32(m.b + at);
        if (sz < 8 || at + sz > m.n) break;
        if (!memcmp(m.b + at + 4, "moof", 4)) {
            mp4_moof_t mf;
            if (mp4_moof_parse(m.b + at, sz, &mf) < 0) break;
            mp4_sample_t sm;
            mp4_moof_sample(m.b + at, &mf, 0, &sm);
            one &= mf.n == 1;
            keyok &= !(sm.flags & 0x10000);
            if (frags && mf.tfdt != end) ++holes;
            end = mf.tfdt + mf.dur;
            ++frags;
        }
        at += sz;
    }
    CHECK(frags == nkey && one && keyok && !holes,
          "keys: a fragment of one keyframe each (%d of %d), each lasting until the next (%d holes)", frags, nkey, holes);
    /* A still of a moment (rec_q_keyframe, the Day summary's pictures):
     * the first keyframe at or after it, with its parameter sets in
     * front, start codes for the stored lengths; the one holding it when
     * none comes within the window. */
    {
        uint8_t *au = NULL;
        size_t alen = 0;
        vg_codec_t codec = VG_CODEC_H265;
        vg_stream_info_t si;
        uint64_t key_us = 0;
        int kr = rec_q_keyframe(&p, 1, 0, T0 + 500000, 4000000, &au, &alen, &codec, &si, &key_us);
        int sps = 0, idr = 0;
        for (size_t i = 0; kr == 0 && i + 4 < alen; ++i)
            if (!memcmp(au + i, "\0\0\0\1", 4)) {
                int t = au[i + 4] & 31;
                sps += t == 7;
                idr += t == 5;
            }
        CHECK(kr == 0 && codec == VG_CODEC_H264 && si.width > 0 && key_us == T0 + 2000000 && sps == 1 && idr >= 1,
              "a still: the keyframe 2 s on, Annex-B with its SPS (%d: %llu, %d %d)", kr,
              (unsigned long long)(key_us - T0), sps, idr);
        free(au);
        kr = rec_q_keyframe(&p, 1, 0, T0 + 2500000, 500000, &au, &alen, &codec, &si, &key_us);
        CHECK(kr == 0 && key_us == T0 + 2000000, "none within the window: the keyframe of the moment's GOP (%llu)",
              (unsigned long long)(key_us - T0));
        free(au);
        kr = rec_q_keyframe(&p, 1, 0, T0 + 3600000000ull, 4000000, &au, &alen, &codec, &si, &key_us);
        CHECK(kr < 0 && !au, "nothing recorded then: none");
        CHECK(rec_q_keyframe(&p, 2, 0, T0 + 500000, 4000000, &au, &alen, &codec, &si, &key_us) < 0, "another camera: none");
    }
    free(m.b);
    if (pr == 0) rec_plan_free(&pl);
    rec_pool_unmount(&p);
    rm_rf(dir);
}

/* ---- a 24-hour export with gaps --------------------------------------------------------- */

typedef struct {
    FILE    *f;
    uint64_t bytes;
} fsink_t;

static int to_file(void *user, const void *data, size_t len)
{
    fsink_t *s = user;
    s->bytes += len;
    return fwrite(data, 1, len, s->f) == len ? 0 : -1;
}

/* ffprobe's answer about a file, "" without ffprobe. */
static void probe(const char *file, const char *entries, char *out, size_t cap)
{
    char cmd[900];
    out[0] = 0;
    if (system("command -v ffprobe >/dev/null 2>&1")) return;
    snprintf(cmd, sizeof cmd, "ffprobe -v error -count_frames -select_streams v:0 -show_entries %s -of csv=p=0 '%s' 2>&1",
             entries, file);
    FILE *f = popen(cmd, "r");
    if (!f) return;
    size_t n = fread(out, 1, cap - 1, f);
    out[n] = 0;
    pclose(f);
    out[strcspn(out, "\n")] = 0;
}

/* ---- the camera's sound in the pool ------------------------------------------------------- */

/* Every stream of a file: "video:h264:4.000|audio:aac:4.032|" ("" without ffprobe). */
static void probe_all(const char *file, char *out, size_t cap)
{
    char cmd[900];
    out[0] = 0;
    if (system("command -v ffprobe >/dev/null 2>&1")) return;
    snprintf(cmd, sizeof cmd,
             "ffprobe -v error -show_entries stream=codec_type,codec_name,duration -of csv=p=0 '%s' 2>&1", file);
    FILE *f = popen(cmd, "r");
    if (!f) return;
    char line[256];
    size_t n = 0;
    while (fgets(line, sizeof line, f) && n + strlen(line) + 2 < cap) {
        line[strcspn(line, "\n")] = 0;
        /* csv gives codec_name:codec_type:duration */
        char name[32] = "", type[16] = "", dur[32] = "";
        sscanf(line, "%31[^,],%15[^,],%31s", name, type, dur);
        n += (size_t)snprintf(out + n, cap - n, "%s:%s:%s|", type, name, dur);
    }
    pclose(f);
}

static int decode_errors(const char *file)
{
    char cmd[900];
    if (system("command -v ffmpeg >/dev/null 2>&1")) return 0;
    snprintf(cmd, sizeof cmd, "ffmpeg -v error -i '%s' -f null - 2>&1", file);
    FILE *f = popen(cmd, "r");
    if (!f) return -1;
    char line[512];
    int n = 0;
    while (fgets(line, sizeof line, f)) ++n;
    pclose(f);
    return n;
}

static double stream_dur(const char *probed, const char *type)
{
    const char *p = strstr(probed, type);
    if (!p) return -1;
    p += strlen(type);
    return *p == ':' ? atof(p + 1) : -1;
}

/* `secs` of camera `cam`: the H.264 clip at 25 fps and the sound `ai`,
 * frames from `f` (`samples` each), interleaved by time from `t0`; the
 * sound starting `a_delay_us` after the picture. */
static uint64_t record_av(rec_pool_t *p, int cam, uint64_t t0, int secs, const vg_audio_info_t *ai, const aframes_t *f,
                          uint64_t a_delay_us)
{
    uint64_t end = t0 + (uint64_t)secs * 1000000, tv = t0, ta = t0 + a_delay_us;
    int vi = 0, ai_i = 0;
    while (tv < end || ta < end) {
        if (tv <= ta && tv < end) {
            feed(p, &g_h264, vi++, cam, tv);
            if (vi % 25 == 0) rec_pool_tick(p, (time_t)(tv / 1000000), tv);
            tv += FRAME;
        } else if (ta < end) {
            int k = ai_i++ % f->n;
            rec_aframe_t a = { .cam = (uint8_t)cam, .stream = 0, .info = *ai, .pts_us = ta, .samples = f->samples[k],
                               .data = f->p[k], .len = (uint32_t)f->len[k] };
            rec_pool_put_audio(p, &a);
            ta += (uint64_t)f->samples[k] * 1000000 / ai->rate;
        } else {
            break;
        }
    }
    return end;
}

/* An export of camera `cam` (1-based) for [from, to) into `file`;
 * `mse`: as the API's MSE fragments (G.711 left out). */
static int export_av(rec_pool_t *p, int cam, uint64_t from, uint64_t to, const char *file, int mse, rec_plan_t *pl)
{
    if (rec_q_plan(p, cam, 0, from, to, 0, 0, pl) < 0 || !pl->n) return -1;
    mp4_buf_t init = { 0 };
    int drop = mse && pl->arate && !pl->amse;
    int rc = drop ? mp4_init_drop_audio(pl->init, pl->init_len, &init) : rec_q_export_init(pl, from, to, 0, &init);
    fsink_t s = { fopen(file, "wb"), 0 };
    if (rc == 0 && s.f && to_file(&s, init.p, init.len) == 0)
        rc = rec_q_send(p, pl, pl->first_tick, REC_GAPS_KEEP | (drop ? REC_SEND_NO_AUDIO : 0), 1, to_file, &s);
    else
        rc = -1;
    if (s.f) fclose(s.f);
    mp4_buf_free(&init);
    return rc;
}

static void test_pool_audio(void)
{
    char dir[600], file[700], out[512];
    snprintf(dir, sizeof dir, "%s/audio", g_work);
    rm_rf(dir);
    rec_pool_t p;
    rec_pool_init(&p);
    rec_pool_cfg_t cfg = pool_cfg(dir, 4, 64);
    CHECK(mount_full(&p, &cfg) == 0, "a pool for the sound");
    size_t len;
    uint8_t *aacb = load("tone_16k.aac", &len);
    static aframes_t aac, g711;
    uint8_t asc[2];
    adts_frames(aacb, len, &aac, asc);
    vg_audio_info_t ai_aac = { .codec = VG_AUDIO_AAC, .rate = 16000, .channels = 1, .config = { asc[0], asc[1] },
                               .config_len = 2 };
    vg_audio_info_t ai_alaw = { .codec = VG_AUDIO_PCMA, .rate = 8000, .channels = 1 };
    static uint8_t tone[50][160];
    for (int k = 0; k < 50; ++k)
        for (int j = 0; j < 160; ++j) {
            /* a 1 kHz tone, A-law by the table's inverse for a few levels: close enough */
            double v = sin(2 * 3.14159265358979 * 1000 * (k * 160 + j) / 8000.0);
            tone[k][j] = v > 0.5 ? 0xA5 : v > 0 ? 0xD5 : v > -0.5 ? 0x55 : 0x25;
        }
    memset(&g711, 0, sizeof g711);
    g711.n = 50;
    for (int k = 0; k < 50; ++k) {
        g711.p[k] = tone[k];
        g711.len[k] = 160;
        g711.samples[k] = 160;
    }
    /* CAM1 AAC, CAM2 G.711, CAM3 AAC then G.711 (a change), CAM4 the
     * sound 300 ms after its first picture (the init takes it in). */
    uint64_t t0 = T0;
    record_av(&p, 0, t0, 12, &ai_aac, &aac, 0);
    record_av(&p, 1, t0, 12, &ai_alaw, &g711, 0);
    uint64_t t = record_av(&p, 2, t0, 6, &ai_aac, &aac, 0);
    record_av(&p, 2, t, 6, &ai_alaw, &g711, 0);
    record_av(&p, 3, t0, 12, &ai_aac, &aac, 300000);
    rec_pool_unmount(&p);
    CHECK(mount_full(&p, &cfg) == 0, "mounted again");

    static const struct { int cam; const char *name, *codec; } k[] = {
        { 1, "aac", "aac" }, { 2, "alaw", "pcm_alaw" }, { 4, "late", "aac" } };
    for (size_t i = 0; i < sizeof k / sizeof k[0]; ++i) {
        rec_plan_t pl;
        snprintf(file, sizeof file, "%s/av-%s.mp4", g_work, k[i].name);
        CHECK(export_av(&p, k[i].cam, t0, t0 + 12000000, file, 0, &pl) == 0 && !pl.format_change,
              "%s: exported, one format", k[i].name);
        CHECK(pl.arate == (k[i].cam == 2 ? 8000u : 16000u) && pl.amse == (k[i].cam != 2) &&
                  (k[i].cam == 2 ? !strchr(pl.codecs, ',') : strstr(pl.codecs, ",mp4a.40.2") != NULL),
              "%s: the plan's sound: %u Hz, MSE %d, codecs %s", k[i].name, pl.arate, pl.amse, pl.codecs);
        rec_plan_free(&pl);
        probe_all(file, out, sizeof out);
        if (!out[0]) continue;
        double vd = stream_dur(out, "video:h264"), ad = stream_dur(out, k[i].codec);
        int errs = decode_errors(file);
        CHECK(strstr(out, "audio") && vd > 11 && ad > 11 && ad < 12.6 && errs == 0,
              "%s: ffprobe sees the picture and the sound, ffmpeg decodes them: %s (%d errors)", k[i].name, out, errs);
    }
    /* MSE: G.711 left out, the picture alone and whole. */
    rec_plan_t pl;
    snprintf(file, sizeof file, "%s/av-alaw-mse.mp4", g_work);
    CHECK(export_av(&p, 2, t0, t0 + 12000000, file, 1, &pl) == 0, "G.711 for MSE");
    rec_plan_free(&pl);
    probe_all(file, out, sizeof out);
    if (out[0]) CHECK(!strstr(out, "audio") && strstr(out, "video") && decode_errors(file) == 0, "MSE without G.711: %s", out);
    /* The change of sound: the plan stops at it, the next chunk has the G.711. */
    CHECK(rec_q_plan(&p, 3, 0, t0, t0 + 12000000, 0, 0, &pl) == 0 && pl.format_change && pl.arate == 16000,
          "a change of sound: a chunk of its own (at %llu)", (unsigned long long)pl.next_us);
    uint64_t next = pl.next_us;
    rec_plan_free(&pl);
    CHECK(next && rec_q_plan(&p, 3, 0, next, t0 + 12000000, 0, 0, &pl) == 0 && pl.arate == 8000,
          "after it: G.711 (%u Hz)", pl.arate);
    rec_plan_free(&pl);

    /* A power cut with sound in the open chunk: what was written comes back with it. */
    record_av(&p, 0, t0 + 20000000, 6, &ai_aac, &aac, 0);
    rec_pool_flush(&p);
    rec_pool_abandon(&p);
    CHECK(mount_full(&p, &cfg) == 0, "mounted after the cut");
    snprintf(file, sizeof file, "%s/av-cut.mp4", g_work);
    CHECK(export_av(&p, 1, t0 + 20000000, t0 + 26000000, file, 0, &pl) == 0 && pl.arate == 16000,
          "recovered with its sound");
    rec_plan_free(&pl);
    probe_all(file, out, sizeof out);
    if (out[0]) CHECK(strstr(out, "audio:aac") && decode_errors(file) == 0, "recovered: %s", out);
    rec_pool_unmount(&p);
    rec_pool_free(&p);
    free(aacb);
    rm_rf(dir);
}

static void test_export_day(void)
{
    char dir[600], file[700];
    snprintf(dir, sizeof dir, "%s/day", g_work);
    rm_rf(dir);
    rec_pool_t p;
    rec_pool_init(&p);
    rec_pool_cfg_t cfg = pool_cfg(dir, 1, 40);
    mount_full(&p, &cfg);
    /* A day of event recording: 60 s every two hours. */
    uint64_t day0 = T0;
    for (int h = 0; h < 24; h += 2) {
        record(&p, &g_h264, 0, day0 + (uint64_t)h * 3600000000ull, 60);
        rec_pool_break(&p, 0, 0);
    }
    rec_pool_unmount(&p);
    mount_full(&p, &cfg);
    rec_span_t *sp;
    int n = rec_q_spans(&p, 1, 0, day0, day0 + 86400000000ull, &sp);
    CHECK(n == 12, "12 spans in the day: %d", n);
    free(sp);

    for (int mode = 0; mode < 2; ++mode) {
        /* From 30.5 s into the first span to 20 s into the last. */
        uint64_t from = day0 + 30500000, to = day0 + 22 * 3600000000ull + 20000000;
        rec_plan_t pl;
        CHECK(rec_q_plan(&p, 1, 0, from, to, 0, 0, &pl) == 0 && pl.n > 12 && !pl.format_change, "a plan: %d", pl.n);
        CHECK(pl.p[0].key, "the export starts at a keyframe");
        mp4_buf_t init = { 0 };
        CHECK(rec_q_export_init(&pl, from, to, mode, &init) == 0 && rec_q_export_sidx(&pl, mode, &init) == 0,
              "export init and segment index");
        snprintf(file, sizeof file, "%s/day-%s.mp4", g_work, mode ? "remove" : "keep");
        fsink_t s = { fopen(file, "wb"), 0 };
        CHECK(s.f && to_file(&s, init.p, init.len) == 0 && rec_q_send(&p, &pl, pl.first_tick, mode, 1, to_file, &s) == 0,
              "export sent");
        fclose(s.f);
        CHECK(s.bytes == init.len + pl.bytes, "the size is known ahead: %llu", (unsigned long long)s.bytes);
        /* Read the decode times back: a jump at each gap, or none. */
        FILE *f = fopen(file, "rb");
        uint8_t *b = malloc(s.bytes);
        CHECK(fread(b, 1, s.bytes, f) == s.bytes, "read back");
        fclose(f);
        uint64_t at = init.len, prev_end = 0, jumps = 0, frames = 0, seq = 0, ok = 1;
        while (at + 8 <= s.bytes) {
            uint32_t sz = rec_be32(b + at);
            mp4_moof_t m;
            if (mp4_moof_parse(b + at, sz, &m) < 0 || m.seq != ++seq) {
                ok = 0;
                break;
            }
            if (m.tfdt > prev_end + 90000) ++jumps;
            if (m.tfdt < prev_end) ok = 0;
            prev_end = m.tfdt + m.dur;
            frames += m.n;
            at += sz + rec_be32(b + at + sz);
        }
        free(b);
        CHECK(ok && at == s.bytes, "%s: the fragments follow on", mode ? "remove" : "keep");
        CHECK(mode ? jumps == 0 : jumps == 11, "%s: %llu jumps in time", mode ? "remove" : "keep",
              (unsigned long long)jumps);
        /* 11 spans of 60 s, the first from its keyframe before 30.5 s, the last to 20 s, whole fragments */
        CHECK(frames >= (30 + 10 * 60 + 20) * 25 && frames <= (34 + 10 * 60 + 24) * 25, "%llu frames",
              (unsigned long long)frames);
        char out[256];
        probe(file, "stream=codec_name,nb_read_frames", out, sizeof out);
        if (out[0]) {
            unsigned long fr = 0;
            char codec[16] = "";
            sscanf(out, "%15[^,],%lu", codec, &fr);
            CHECK(!strcmp(codec, "h264") && fr == frames, "ffprobe %s: %s (want %llu frames)", file, out,
                  (unsigned long long)frames);
            probe(file, "format=duration", out, sizeof out);
            double d = atof(out);
            double want = mode ? (60 - 30.5) + 10 * 60 + 20 : 22 * 3600 + 20 - 30.5;
            /* ffprobe counts from the keyframe before the start (the edit
             * list starts the picture later) to the last fragment's end */
            CHECK(d >= want - 1 && d <= want + 8, "ffprobe %s: duration %.3f, the range %.1f", file, d, want);
        }
        mp4_buf_free(&init);
        rec_plan_free(&pl);
    }
    /* the MSE pieces: four fragments from a time, then what follows */
    rec_plan_t a, b2;
    rec_q_plan(&p, 1, 0, day0 + 10000000, UINT64_MAX, 4, 0, &a);
    rec_q_plan(&p, 1, 0, a.next_us, UINT64_MAX, 4, 1, &b2);
    CHECK(a.n == 4 && a.next_us && b2.n == 4 &&
          b2.p[0].chunk_start_us + b2.p[0].t_ms * 1000ull == a.next_us, "fragments: the next request follows on");
    rec_plan_free(&a);
    rec_plan_free(&b2);
    rec_pool_unmount(&p);
    rec_pool_free(&p);
    rm_rf(dir);
}

/* ---- B-frames ----------------------------------------------------------------------- */

static void test_bframes(void)
{
    char dir[600];
    snprintf(dir, sizeof dir, "%s/bframes", g_work);
    rm_rf(dir);
    rec_pool_t p;
    rec_pool_init(&p);
    rec_pool_cfg_t cfg = pool_cfg(dir, 1, 4);
    mount_full(&p, &cfg);
    /* I P B B P B B ... in decode order: pts 0 3 1 2 6 4 5 ... frames */
    const int order[] = { 0, 3, 1, 2 };
    for (int i = 0; i < 200; ++i) {
        int g = i / 4, k = i % 4;
        uint64_t pts = T0 + (uint64_t)(g * 4 + order[k]) * FRAME;
        int key = i % 48 == 0;
        vg_au_t au = { .codec = VG_CODEC_H264, .data = g_h264.au[key ? 0 : 1 + i % 20].p,
                       .len = g_h264.au[key ? 0 : 1 + i % 20].len, .pts_us = pts, .key = key };
        rec_au_t *a = rec_au_from(0, 0, &au, T0 + (uint64_t)i * FRAME, 0);
        rec_pool_put(&p, a);
        free(a);
    }
    rec_pool_unmount(&p);
    mount_full(&p, &cfg);
    rec_chunk_t c;
    rec_frag_t *fr;
    int n = rec_pool_frags(&p, 0, &c, &fr);
    CHECK(n >= 3, "B-frames: %d fragments", n);
    char path[700];
    rec_pool_chunk_path(&p, 0, path, sizeof path);
    int fd = open(path, O_RDONLY);
    uint8_t mb[8192];
    mp4_moof_t m;
    int ok = n > 0 && pread(fd, mb, sizeof mb, fr[1].off) > 0 && mp4_moof_parse(mb, rec_be32(mb), &m) == 0;
    int neg = 0, dur_ok = 1;
    for (uint32_t i = 0; ok && i < m.n; ++i) {
        mp4_sample_t s;
        mp4_moof_sample(mb, &m, i, &s);
        neg += s.cts < 0;
        dur_ok &= s.dur == 3600;
        /* presentation = decode + offset: back to the frames' own order */
    }
    CHECK(ok && neg > 0 && dur_ok && m.dur == m.n * 3600ull, "B-frames: composition offsets, 40 ms decode steps "
          "(%d fragments, %u samples, %d negative, durations %s, %llu)", n, ok ? m.n : 0, neg, dur_ok ? "ok" : "not 3600",
          ok ? (unsigned long long)m.dur : 0ull);
    close(fd);
    free(fr);
    rec_pool_unmount(&p);
    rec_pool_free(&p);
    rm_rf(dir);
}

/* Times that are only when each picture arrived (NETIP), in bursts and
 * late: the recorded durations are even all the same. `fps` pictures a
 * second from T0; at[i], when picture i arrives. */
static void even_times(const char *what, const uint64_t *at, int n, unsigned fps, int from, int max_uneven)
{
    char dir[600];
    snprintf(dir, sizeof dir, "%s/even", g_work);
    rm_rf(dir);
    rec_pool_t p;
    rec_pool_init(&p);
    rec_pool_cfg_t cfg = pool_cfg(dir, 16, 2);
    mount_full(&p, &cfg);
    for (int i = 0; i < n; ++i) {
        int key = i % (int)fps == 0;
        vg_au_t au = { .codec = VG_CODEC_H264, .data = g_h264.au[key ? 0 : 1 + i % 20].p,
                       .len = g_h264.au[key ? 0 : 1 + i % 20].len, .pts_us = at[i], .key = key };
        rec_au_t *a = rec_au_from(0, 0, &au, at[i], 0);
        rec_pool_put(&p, a);
        free(a);
    }
    rec_pool_unmount(&p);
    mount_full(&p, &cfg);
    rec_chunk_t c;
    rec_frag_t *fr;
    int nf = rec_pool_frags(&p, 0, &c, &fr), k = 0, uneven = 0;
    char path[700];
    rec_pool_chunk_path(&p, 0, path, sizeof path);
    int fd = open(path, O_RDONLY);
    static uint8_t mb[8192];
    unsigned lo = 90000, hi = 0;
    double sum = 0;
    for (int f = 0; f < nf; ++f) {
        mp4_moof_t m;
        if (pread(fd, mb, sizeof mb, fr[f].off) <= 0 || mp4_moof_parse(mb, rec_be32(mb), &m) < 0) break;
        for (uint32_t i = 0; i < m.n; ++i, ++k) {
            mp4_sample_t x;
            mp4_moof_sample(mb, &m, i, &x);
            sum += x.dur;
            if (k < from) continue;
            if (x.dur < lo) lo = x.dur;
            if (x.dur > hi) hi = x.dur;
            uneven += x.dur < 90000 / fps / 2 || x.dur > 90000 / fps * 2;
        }
    }
    CHECK(k > n - 2 * (int)fps && uneven <= max_uneven,
          "%s: %d of %d pictures, %d not near %u ms (%u to %u ms), %.1f s in all", what, k, n, uneven, 1000 / fps, lo / 90,
          hi / 90, sum / 90000);
    CHECK(fabs(sum / 90000 - (double)(at[n - 1] - at[0]) / 1e6) < 2.2, "%s: as long as it took (%.1f of %.1f s)", what,
          sum / 90000, (double)(at[n - 1] - at[0]) / 1e6);
    close(fd);
    free(fr);
    rec_pool_unmount(&p);
    rec_pool_free(&p);
    rm_rf(dir);
}

static void test_even_times(void)
{
    enum { N = 1200, FPS = 20 };
    static uint64_t at[N];
    const uint64_t d = 1000000 / FPS;
    for (int i = 0; i < N; ++i) at[i] = T0 + (uint64_t)i * d + (uint64_t)(i * 7919 % 13) * 1000;
    even_times("a little late each", at, N, FPS, 60, 0);
    /* once, a second's worth together; then as before */
    for (int i = 0; i < N; ++i) at[i] = T0 + (uint64_t)(i >= 200 && i < 220 ? 220 : i) * d + (uint64_t)i;
    even_times("one burst", at, N, FPS, 60, 0);
    /* always: twenty together, once a second */
    for (int i = 0; i < N; ++i) at[i] = T0 + (uint64_t)(i / 20 * 20 + 20) * d + (uint64_t)(i % 20) * 300;
    even_times("always in bursts", at, N, FPS, 100, 0);
    /* a slow link: a keyframe takes it 0.7 s, what waited comes behind it */
    uint64_t t = T0;
    for (int i = 0; i < N; ++i) {
        uint64_t cap = T0 + (uint64_t)i * d, took = i % 20 ? 9000 : 700000;
        t = (t > cap ? t : cap) + took;
        at[i] = t;
    }
    even_times("behind large keyframes", at, N, FPS, 100, 0);
    /* nothing for 3 s: the hole stays a hole, even on both sides */
    for (int i = 0; i < N; ++i) at[i] = T0 + (uint64_t)(i < 600 ? i : i + 60) * d;
    even_times("a hole of 3 s", at, N, FPS, 60, 1);
    /* night: the camera goes from 20 to 10 a second */
    for (int i = 0; i < N; ++i) at[i] = T0 + (uint64_t)(i < 600 ? i : 600 + (i - 600) * 2) * d;
    even_times("20, then 10 a second", at, N, FPS, 60, N);
}

/* ---- pre and post event recording ------------------------------------------------------ */

/* AU i of a clip at t_us; `pad` grows it with filler to about that many
 * bytes (a higher bitrate). `buf` holds a padded one. */
static void clip_au(const clip_t *c, int i, uint64_t t_us, size_t pad, uint8_t *buf, vg_au_t *au)
{
    i %= c->n;
    size_t n = c->au[i].len;
    *au = (vg_au_t){ .codec = c->codec, .data = c->au[i].p, .len = n, .pts_us = t_us, .key = c->au[i].key };
    if (pad <= n + 8) return;
    memcpy(buf, c->au[i].p, n);
    buf[n] = 0; buf[n + 1] = 0; buf[n + 2] = 1; buf[n + 3] = 12;   /* H.264 filler */
    memset(buf + n + 4, 0xFF, pad - n - 5);
    buf[pad - 1] = 0x80;
    au->data = buf;
    au->len = pad;
}

static int list_len(const rec_list_t *l, int *marks, rec_item_t **first_au)
{
    int n = 0;
    if (marks) *marks = 0;
    if (first_au) *first_au = NULL;
    for (rec_item_t *it = l->head; it; it = it->next) {
        if (it->brk == REC_ITEM_AU) {
            ++n;
            if (first_au && !*first_au) *first_au = it;
        } else if (marks) {
            ++*marks;
        }
    }
    return n;
}

static void list_free(rec_list_t *l)
{
    for (rec_item_t *it = l->head, *n; it; it = n) {
        n = it->next;
        free(it);
    }
    memset(l, 0, sizeof *l);
}

static void pre_keep(rec_pre_t *p, int cam, const clip_t *c, int i, uint64_t t, size_t pad, rec_list_t *out)
{
    static uint8_t buf[64 << 10];
    vg_au_t au;
    clip_au(c, i, t, pad, buf, &au);
    if (!rec_pre_wants(p, cam, 0, au.key)) return;
    rec_item_t *it = rec_item_au(cam, 0, &au, t);
    if (it) rec_pre_keep(p, it, out);
}

/* The buffer itself: whole GOPs, at least pre_s, a flush with the times
 * kept, the pause that lets a recording go on, the memory cap. */
static void test_pre_buffer(void)
{
    rec_pre_t p;
    rec_pre_init(&p, 5, 64u << 20, 0);
    rec_list_t out = { 0 };
    uint64_t t = T0;
    int ok_start = 1, ok_cover = 1, before_key = 0;
    /* From the middle of a GOP: nothing until the keyframe (frame 25). */
    for (int i = 10; i < 10 + 20 * 25; ++i, t += FRAME) {
        pre_keep(&p, 0, &g_h264, i, t, 0, &out);
        const rec_pre_stream_t *s = &p.s[0][0];
        if (i < 25) before_key += s->head != NULL;
        if (s->head) ok_start &= s->head->au.key && s->head == s->key[0];
        uint64_t span = rec_pre_span_us(&p, 0, 0);
        if (t - T0 >= 7000000) ok_cover &= span >= 5000000 - FRAME && span < 6000000;
    }
    CHECK(!before_key && ok_start && ok_cover && !out.head,
          "pre-buffer: from a keyframe, 5 s to 5 s + a GOP, nothing for the writer (%d %d %d)", before_key, ok_start,
          ok_cover);
    uint64_t newest = t - FRAME;
    int marks;
    rec_item_t *first;
    rec_pre_flush(&p, 0, 0, SIZE_MAX, &out);
    int n = list_len(&out, &marks, &first);
    CHECK(out.head && out.head->brk == REC_ITEM_BREAK && marks == 1 && first && first->au.key &&
          newest - first->au.wall_us >= 5000000 - FRAME && newest - first->au.wall_us < 6000000 && n >= 125 && n <= 150,
          "flush: a break (GOPs were let go), then %d AUs from a keyframe %.2f s back, times kept", n,
          first ? (double)(newest - first->au.wall_us) / 1e6 : -1.0);
    CHECK(rec_pre_tail(&p, 0, 0) && p.used == 0 && rec_pre_wants(&p, 0, 0, 0), "flushed: live, nothing held");
    list_free(&out);

    /* Live, then waiting again: the GOP's end was the caller's; the
     * keyframe pauses the writer and starts the buffer; a flush within
     * pre_s goes on without a break. */
    int i0 = 10 + 20 * 25;
    while (!g_h264.au[i0 % g_h264.n].key) ++i0, t += FRAME;
    uint64_t k0 = t;
    for (int i = i0; i < i0 + 3 * 25; ++i, t += FRAME) pre_keep(&p, 0, &g_h264, i, t, 0, &out);
    CHECK(out.head && out.head->brk == REC_ITEM_PAUSE && !out.head->next, "stopped at a keyframe: a pause");
    list_free(&out);
    rec_pre_flush(&p, 0, 0, SIZE_MAX, &out);
    n = list_len(&out, &marks, &first);
    CHECK(marks == 0 && n == 75 && first && first->au.wall_us == k0,
          "flushed within pre_s: no break, the 75 AUs since the pause (%d, %d marks)", n, marks);
    list_free(&out);

    /* Sound: none before a keyframe is kept, then in the order it came,
     * out with the pictures, and gone with their GOP. */
    {
        static const vg_audio_info_t ai = { .codec = VG_AUDIO_PCMA, .rate = 8000, .channels = 1 };
        static const uint8_t pcm[160];
        rec_pre_t q;
        rec_pre_init(&q, 2, 64u << 20, 0);
        rec_list_t o = { 0 };
        uint64_t u = T0;
        int na = 0;
        for (int i = 10; i < 10 + 6 * 25; ++i, u += FRAME) {
            pre_keep(&q, 0, &g_h264, i, u, 0, &o);
            vg_audio_t a = { .info = &ai, .data = pcm, .len = sizeof pcm, .pts_us = u, .samples = 160 };
            rec_pre_keep(&q, rec_item_audio(0, 0, &a, u), &o);
        }
        rec_pre_flush(&q, 0, 0, SIZE_MAX, &o);
        uint64_t prev = 0;
        int ordered = 1, first_key = 0, seen_au = 0;
        for (rec_item_t *it = o.head; it; it = it->next) {
            if (it->brk) continue;
            if (!seen_au) first_key = !it->af && it->au.key;
            seen_au = 1;
            na += it->af != NULL;
            ordered &= it->au.wall_us >= prev;
            prev = it->au.wall_us;
        }
        int nv = list_len(&o, NULL, NULL) - na;
        CHECK(first_key && ordered && na == nv && nv >= 50 && nv <= 75,
              "pre-buffer with sound: from a keyframe, %d pictures and %d frames of sound in order", nv, na);
        for (rec_item_t *it = o.head, *n; it; it = n) {
            n = it->next;
            rec_item_free(it);
        }
        rec_pre_free(&q);
    }

    /* pre_s 0: nothing kept, a break before the next recording. */
    rec_pre_set(&p, 0);
    for (int i = 0; i < 50; ++i, t += FRAME) pre_keep(&p, 0, &g_h264, i, t, 0, &out);
    CHECK(p.used == 0 && out.head && out.head->brk == REC_ITEM_PAUSE, "pre_s 0: nothing kept");
    list_free(&out);
    rec_pre_flush(&p, 0, 0, SIZE_MAX, &out);
    CHECK(out.head && out.head->brk == REC_ITEM_BREAK && !out.head->next, "pre_s 0: a break, then live");
    list_free(&out);
    rec_pre_free(&p);

    /* The cap: two small streams (~50 KiB/s) and two big ones (~500
     * KiB/s) want ~6.6 MiB; 4 MiB are there. The big ones are shortened,
     * the small ones keep their 5 s, all from a keyframe. */
    rec_pre_init(&p, 5, 4u << 20, 0);
    int over = 0;
    t = T0;
    for (int i = 0; i < 20 * 25; ++i, t += FRAME) {
        for (int cam = 0; cam < 4; ++cam) pre_keep(&p, cam, &g_h264, i, t, cam >= 2 ? 20000 : 0, &out);
        over |= p.used > p.budget;
    }
    int heads = 1;
    for (int cam = 0; cam < 4; ++cam) heads &= p.s[cam][0].head && p.s[cam][0].head->au.key;
    double small = rec_pre_span_us(&p, 0, 0) / 1e6, big = rec_pre_span_us(&p, 2, 0) / 1e6;
    printf("pre-buffer cap: 4 MiB for 2 x 50 + 2 x 500 KiB/s: %.2f s and %.2f s kept, %llu GOPs given up, peak %zu KiB\n",
           small, big, (unsigned long long)p.trimmed, p.peak >> 10);
    CHECK(!over && heads && small >= 5 - 0.04 && big >= 1 && big < 5 && p.trimmed > 0 && p.over_told &&
              rec_pre_span_us(&p, 3, 0) < 5e6,
          "cap: within it (%d), the busiest shortened (%.2f s), the others whole (%.2f s)", over, big, small);
    /* So small that not even the current GOPs fit: whole buffers go. */
    rec_pre_free(&p);
    rec_pre_init(&p, 5, 300u << 10, 0);
    over = 0;
    for (int i = 0; i < 10 * 25; ++i, t += FRAME) {
        for (int cam = 0; cam < 4; ++cam) pre_keep(&p, cam, &g_h264, i, t, 20000, &out);
        over |= p.used > p.budget;
    }
    heads = 1;
    for (int cam = 0; cam < 4; ++cam) heads &= !p.s[cam][0].head || p.s[cam][0].head->au.key;
    CHECK(!over && heads && !out.head, "cap below a GOP each: within it, what is kept starts at a keyframe");
    rec_pre_free(&p);

    /* Eight ~8 Mbit/s streams of 1 s GOPs (about 1 MiB each): a 4 MiB
     * share cannot hold their current GOPs, and whole buffers would go
     * (an event clip would start at the next keyframe). Raised for a GOP
     * a camera, up to 16 MiB, each keeps its current GOP at every
     * moment, within the raised budget and never past the most. */
    for (int raise = 0; raise < 2; ++raise) {
        rec_pre_init(&p, 5, 4u << 20, raise ? 16u << 20 : 0);
        int lost = 0, within = 1;
        size_t top = 0;
        for (int i = 0; i < 12 * 25; ++i, t += FRAME) {
            for (int cam = 0; cam < 8; ++cam) {
                pre_keep(&p, cam, &g_h264, i, t, 40000, &out);
                if (i >= 3 * 25) lost += !p.s[cam][0].head || !p.s[cam][0].head->au.key;
            }
            within &= p.used <= p.budget && p.budget <= (raise ? 16u << 20 : 4u << 20);
            if (p.budget > top) top = p.budget;
        }
        printf("pre-buffer, 8 x 1 MiB GOPs in 4 MiB%s: budget up to %zu KiB, %d moments a camera held nothing\n",
               raise ? " raised up to 16" : "", top >> 10, lost);
        if (raise)
            CHECK(within && !lost && top > 8u << 20 && top < 10u << 20 && !out.head,
                  "raised for a GOP a camera: each keeps its current GOP (%d lost, budget %zu KiB)", lost, top >> 10);
        else
            CHECK(within && lost > 0, "not raised: whole buffers go (%d)", lost);
        rec_pre_free(&p);
    }
    /* The most bounds it: 2 MiB for the same eight. */
    rec_pre_init(&p, 5, 1u << 20, 2u << 20);
    int within = 1;
    for (int i = 0; i < 6 * 25; ++i, t += FRAME) {
        for (int cam = 0; cam < 8; ++cam) pre_keep(&p, cam, &g_h264, i, t, 40000, &out);
        within &= p.used <= p.budget && p.budget <= 2u << 20;
    }
    CHECK(within && p.budget == 2u << 20, "raised no further than the most (%zu KiB)", p.budget >> 10);
    rec_pre_free(&p);
    CHECK(p.budget == 1u << 20, "nothing waiting: the base again (%zu KiB)", p.budget >> 10);

    /* GOPs of 2 and 12 MiB in turn (a camera whose GOP grows with
     * motion), a base of 8 and a most of 16: a short GOP does not make
     * the budget forget the long one, and once learned every long GOP
     * is kept whole to its end. */
    {
        static uint8_t big[512 << 10];
        memset(big, 0xAA, sizeof big);
        memcpy(big, "\0\0\0\1", 4);
        rec_pre_init(&p, 30, 8u << 20, 16u << 20);
        int lost = 0, longs = 0;
        size_t top = 0;
        for (int gop = 0; gop < 24; ++gop) {
            int lng = gop & 1;
            size_t fsz = lng ? (480u << 10) : (80u << 10);        /* 25 a GOP: 12 or 2 MiB */
            uint64_t t_key = t;
            for (int f = 0; f < 25; ++f, t += FRAME) {
                big[4] = f ? 0x41 : 0x65;
                vg_au_t au = { .codec = VG_CODEC_H264, .data = big, .len = fsz, .key = !f };
                if (!rec_pre_wants(&p, 0, 0, au.key)) continue;
                rec_item_t *it = rec_item_au(0, 0, &au, t);
                if (it) rec_pre_keep(&p, it, &out);
                if (p.budget > top) top = p.budget;
            }
            if (lng && gop >= 12) {
                const rec_pre_stream_t *st = &p.s[0][0];
                ++longs;
                lost += !(st->nkey && st->key[st->nkey - 1]->au.wall_us == t_key);
            }
        }
        CHECK(!lost && top <= 16u << 20 && !out.head,
              "GOPs of 2 and 12 MiB in turn: each long one kept whole (%d of %d lost, budget up to %zu KiB)", lost,
              longs, top >> 10);
        rec_pre_free(&p);
    }
}

/* The post: an event's end, its post_s, a later end extends it, each
 * kind of event its own. */
static void test_post(void)
{
    cam_events_reset();
    rec_sched_set_post(10);
    rec_sched_event(3, CH_EV_MOTION, 0, 1000);
    CHECK(rec_sched_events(3, 1009) == SCHED_EV_MOTION && !rec_sched_events(3, 1010) && !rec_sched_events(2, 1005),
          "post: 10 s after the end");
    rec_sched_event(3, CH_EV_MOTION, 0, 1003);
    rec_sched_event(3, CH_EV_MOTION, 0, 1001);
    CHECK(rec_sched_events(3, 1012) && !rec_sched_events(3, 1013), "post: the later end counts");
    rec_sched_event(3, CH_EV_HUMAN, CH_EV_MOTION, 1100);
    CHECK(rec_sched_events(3, 1105) == SCHED_EV_AI, "a person: AI, not motion");
    /* Through the camera events: held, then 10 s after its stop. */
    cam_event_report_at(4, CH_EV_MOTION, CAM_EV_START, CAM_EV_SRC_API, NULL, 2000);
    CHECK(rec_sched_events(4, 2100) == SCHED_EV_MOTION, "held: on");
    cam_event_report_at(4, CH_EV_MOTION, CAM_EV_STOP, CAM_EV_SRC_API, NULL, 2200);
    CHECK(rec_sched_events(4, 2209) && !rec_sched_events(4, 2210), "a stop: on for post_s");
    cam_event_report_at(4, CH_EV_ALARM_IN, CAM_EV_START, CAM_EV_SRC_API, NULL, 2300);
    CHECK(rec_sched_events(4, 2301) == SCHED_EV_ALARM, "an alarm input: alarm");
    cam_event_report_at(4, CH_EV_ALARM_IN, CAM_EV_STOP, CAM_EV_SRC_API, NULL, 2301);
    /* Video loss is no kind a row records on. */
    cam_event_report_at(5, CH_EV_VIDEO_LOSS, CAM_EV_START, CAM_EV_SRC_API, NULL, 3000);
    cam_event_report_at(5, CH_EV_VIDEO_LOSS, CAM_EV_STOP, CAM_EV_SRC_API, NULL, 3001);
    CHECK(!rec_sched_events(5, 3002), "video loss records nothing");
    cam_events_reset();
}

/* What a stream records: its Record Mode, then the Record week's rows,
 * each on its own kind of event. */
static void test_sched_rows(void)
{
    cam_events_reset();
    rec_sched_set_post(10);
    rec_week_t w[CHANNEL_MAX];
    memset(w, 0, sizeof w);
    for (int i = 6; i < 12; ++i) w[i].set = 1;
    unsigned char row[6] = { SCHED_EV_CONT, SCHED_EV_MOTION, SCHED_EV_AI, SCHED_EV_ALARM, SCHED_EV_POS, 0 };
    for (int i = 0; i < 6; ++i)
        for (int d = 0; d < 7; ++d) memset(w[6 + i].slot[d], row[i], REC_SCHED_SLOTS);
    rec_sched_set(REC_SCHED_RECORD, w, CHANNEL_MAX);
    time_t t = 50000;
    CHECK(rec_sched_record(6, 0, t) == REC_ON && rec_sched_record(0, 0, t) == REC_ON &&
              rec_sched_record(7, 0, t) == REC_WAIT && rec_sched_record(10, 0, t) == REC_WAIT &&
              rec_sched_record(11, 0, t) == REC_OFF,
          "continuous records; no week records; event rows wait; nothing drawn: off");
    CHECK(rec_sched_record(6, 1, t) == REC_STOPPED, "a sub-stream's default: stop");
    for (int ch = 7; ch <= 9; ++ch) cam_event_report_at(ch, CH_EV_MOTION, CAM_EV_START, CAM_EV_SRC_API, NULL, t);
    CHECK(rec_sched_record(7, 0, t + 1) == REC_ON && rec_sched_record(8, 0, t + 1) == REC_WAIT &&
              rec_sched_record(9, 0, t + 1) == REC_WAIT,
          "motion: the motion row records, the AI and alarm rows do not");
    cam_event_report_at(8, CH_EV_VEHICLE, CAM_EV_START, CAM_EV_SRC_API, NULL, t + 2);
    rec_sched_alarm(9, t + 20);
    CHECK(rec_sched_record(8, 0, t + 3) == REC_ON && rec_sched_record(9, 0, t + 3) == REC_ON,
          "a vehicle: the AI row; an alarm rule's record action: the alarm row");
    CHECK(rec_sched_record(10, 0, t + 3) == REC_WAIT, "POS: nothing reports it yet");
    rec_mode_t m[CHANNEL_MAX];
    for (int i = 0; i < CHANNEL_MAX; ++i) m[i] = (rec_mode_t){ REC_MODE_AUTO, REC_MODE_STOP, 1 };
    m[11] = (rec_mode_t){ REC_MODE_MANUAL, REC_MODE_AUTO, 0 };
    m[6] = (rec_mode_t){ REC_MODE_STOP, REC_MODE_MANUAL, 1 };
    rec_sched_set_modes(m, CHANNEL_MAX);
    CHECK(rec_sched_record(11, 0, t) == REC_ON && rec_sched_record(11, 1, t) == REC_OFF &&
              rec_sched_record(6, 0, t) == REC_STOPPED && rec_sched_record(6, 1, t) == REC_ON,
          "Record Mode: manual records whatever the week, auto follows it, stop never");
    /* The Snapshot week, with the channel's snapshots on or off. */
    rec_sched_set(REC_SCHED_SNAP, w, CHANNEL_MAX);
    CHECK(rec_sched_snap(6, t) == SCHED_EV_CONT && rec_sched_snap(7, t) == SCHED_EV_MOTION && !rec_sched_snap(0, t) &&
              !rec_sched_snap(11, t),
          "Snapshot week: its rows; none without one; none with snapshots off");
    rec_sched_set_modes(NULL, 0);
    rec_sched_set(REC_SCHED_RECORD, NULL, 0);
    rec_sched_set(REC_SCHED_SNAP, NULL, 0);
    cam_events_reset();
}

/* A scenario fed through the store (its queue, writer and pool), with
 * the times the AUs came: what the channel does in a motion slot. */
typedef struct {
    double c_from[2], c_to[2];              /* continuous slots (seconds from the start) */
    double ev_from[3], ev_to[3];            /* events */
    int    n_c, n_ev;
} pp_cam_t;

static int pp_wants(const pp_cam_t *k, double s, double post)
{
    for (int i = 0; i < k->n_c; ++i)
        if (s >= k->c_from[i] && s < k->c_to[i]) return 1;
    for (int i = 0; i < k->n_ev; ++i)
        if (s >= k->ev_from[i] && s < k->ev_to[i] + post) return 1;
    return 0;
}

/* Frames of an export of stream `stream` of `cam` over [from, to) and
 * the largest step between two frames' times inside it. */
static int export_frames(rec_pool_t *p, int cam, int stream, uint64_t from, uint64_t to, const char *name,
                         double *max_step, int *jumps)
{
    char file[700];
    snprintf(file, sizeof file, "%s/%s", g_work, name);
    rec_plan_t pl;
    if (rec_q_plan(p, cam, stream, from, to, 0, 0, &pl) < 0 || !pl.n) return -1;
    mp4_buf_t init = { 0 };
    fsink_t s = { fopen(file, "wb"), 0 };
    int rc = rec_q_export_init(&pl, from, to, 0, &init) == 0 && rec_q_export_sidx(&pl, 0, &init) == 0 && s.f &&
             to_file(&s, init.p, init.len) == 0 && rec_q_send(p, &pl, pl.first_tick, 0, 1, to_file, &s) == 0;
    if (s.f) fclose(s.f);
    mp4_buf_free(&init);
    rec_plan_free(&pl);
    if (!rc) return -1;
    *max_step = 0;
    *jumps = 0;
    if (system("command -v ffprobe >/dev/null 2>&1")) return -2;
    char cmd[900];
    snprintf(cmd, sizeof cmd, "ffprobe -v error -select_streams v:0 -show_entries packet=pts_time -of csv=p=0 '%s'",
             file);
    FILE *f = popen(cmd, "r");
    if (!f) return -2;
    int n = 0;
    double prev = 0, v;
    while (fscanf(f, "%lf", &v) == 1) {
        if (n) {
            double d = v - prev;
            if (d > 1) ++*jumps;
            else if (d > *max_step) *max_step = d;
            if (d <= 0) *max_step = 99;     /* back, or twice the same */
        }
        prev = v;
        ++n;
    }
    pclose(f);
    return n;
}

/* The member pool of the store's view that is in `dir`. */
static rec_pool_t *member_in(const char *dir)
{
    rec_pool_t *ms[16];
    int n = rec_pool_members(rec_store_pool(), ms, 16);
    for (int i = 0; i < n; ++i)
        if (!strcmp(ms[i]->dir, dir)) return ms[i];
    return NULL;
}

/* Through the store (its queues, writers, pools), with the times the AUs
 * came: what the channel does in a motion slot. Layout 0: record.path,
 * one target. Layout 1: two targets in one group (the streams move
 * between them at their chunks) and a redundant group copying CAM1 onto
 * a third. CAM1 records its sub-stream too, with the same schedule, and
 * has sound. */
static void test_prepost_run(int layout)
{
    char dir[3][192];
    const char *tag = layout ? "two targets and a copy" : "one target";
    for (int i = 0; i < 3; ++i) {
        snprintf(dir[i], sizeof dir[i], "%.150s/prepost%d%c", g_work, layout, "abr"[i]);
        rm_rf(dir[i]);
    }
    rec_store_cfg_t sc;
    memset(&sc, 0, sizeof sc);
    sc.allow_rootfs = 1;
    sc.pre_s = 5;
    sc.check_s = 1;
    sc.retry_s = 1;
    if (!layout) {
        sc.pool = pool_cfg(dir[0], 1, 24);
    } else {
        sc.pool = pool_cfg("", 1, 12);
        sc.n_groups = 2;
        snprintf(sc.groups[0].name, sizeof sc.groups[0].name, "main");
        sc.groups[0].cams = 0x3;
        snprintf(sc.groups[1].name, sizeof sc.groups[1].name, "copy");
        sc.groups[1].cams = 0x1;
        static const char *ids[] = { "a", "b", "r" };
        for (int i = 0; i < 3; ++i) {
            rec_target_cfg_t *t = &sc.targets[sc.n_targets++];
            memset(t, 0, sizeof *t);
            snprintf(t->id, sizeof t->id, "%s", ids[i]);
            snprintf(t->path, sizeof t->path, "%s", dir[i]);
            t->role = i == 2 ? REC_ROLE_REDUNDANT : REC_ROLE_RECORD;
            t->group = i == 2;
        }
    }
    rec_store_configure(&sc);
    rec_store_status_t st;
    int up = 0, want = sc.n_targets ? sc.n_targets : 1;
    for (int i = 0; i < 300 && !up; ++i) {
        rec_target_status_t ts[REC_TARGETS];
        int n = rec_store_targets(ts, REC_TARGETS), ready = 0;
        for (int k = 0; k < n; ++k) ready += ts[k].state == RP_READY && ts[k].chunks && ts[k].chunks == ts[k].want;
        up = ready == want;
        if (!up) usleep(20000);
    }
    CHECK(up, "%s: the store is up", tag);
    if (!up) {
        rec_store_shutdown();
        return;
    }
    const double post = 10;
    /* CAM1 motion only: an event, a second one 2.7 s after the first
     * one's post (merged), a third long after (a span of its own). CAM2:
     * continuous, then motion only with an event, then continuous again. */
    pp_cam_t k[2] = {
        { .n_ev = 3, .ev_from = { 20.5, 38.2, 70.3 }, .ev_to = { 25.5, 40.0, 72.0 } },
        { .n_c = 2, .c_from = { 0, 60 }, .c_to = { 30.3, 90 }, .n_ev = 1, .ev_from = { 45.5 }, .ev_to = { 47.0 } },
    };
    /* Near the real clock: the writer closes a chunk idle for a minute of it. */
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    uint64_t base = ((uint64_t)now.tv_sec - 5) * 1000000;
    static const vg_audio_info_t alaw = { .codec = VG_AUDIO_PCMA, .rate = 8000, .channels = 1 };
    static uint8_t silence[160];
    memset(silence, 0xD5, sizeof silence);
    for (int i = 0; i < 90 * 25; ++i) {
        uint64_t t = base + (uint64_t)i * FRAME;
        double s = i / 25.0;
        for (int cam = 0; cam < 2; ++cam) {
            for (int e = 0; e < k[cam].n_ev; ++e) {
                uint64_t a = base + (uint64_t)(k[cam].ev_from[e] * 1e6), b = base + (uint64_t)(k[cam].ev_to[e] * 1e6);
                if (a > t - FRAME && a <= t) rec_store_event_at(cam, REC_EV_MOTION, 1, a);
                if (b > t - FRAME && b <= t) rec_store_event_at(cam, REC_EV_MOTION, 0, b);
            }
            vg_au_t au;
            clip_au(&g_h264, i, t, 0, NULL, &au);
            int live = pp_wants(&k[cam], s, post);
            for (int stream = 0; stream < (cam ? 1 : 2); ++stream) {
                if (live) rec_store_put_at(cam, stream, &au, t);
                else rec_store_pre_at(cam, stream, &au, t);
            }
            if (cam) continue;
            /* CAM1's sound: G.711, 20 ms a frame, kept and recorded with
             * its pictures. */
            for (int h = 0; h < 2; ++h) {
                vg_audio_t a = { .info = &alaw, .data = silence, .len = sizeof silence,
                                 .pts_us = t + (uint64_t)h * 20000, .samples = 160 };
                if (live) rec_store_put_audio(cam, 0, &a);
                else rec_store_pre_audio(cam, 0, &a);
            }
        }
        if (i % 25 == 24) {
            rec_store_sync();
            rec_store_sync();               /* what was handed to another target meanwhile */
        }
    }
    /* Every stream stops: the fragments being written are closed. */
    for (int cam = 0; cam < 2; ++cam)
        for (int stream = 0; stream < 2; ++stream) rec_store_break(cam, stream);
    rec_store_sync();
    rec_store_sync();
    rec_store_status(&st);
    CHECK(!st.dropped && st.pre_s == 5 && st.pre_peak > 0, "%s: nothing dropped, pre-record peak %llu KiB", tag,
          (unsigned long long)(st.pre_peak >> 10));

    rec_pool_t *p = rec_store_pool();
    uint64_t end = base + 91 * 1000000ull;
#define REL(u) (((double)(u) - (double)base) / 1e6)
#define NEAR(v, w) ((v) > (w) - 0.05 && (v) < (w) + 0.05)
    /* CAM1, both streams, and in layout 1 its copy: the pre-buffer's
     * keyframe 5.5 s before the first event, the post and the GOP's end;
     * the second event within pre_s of the post: the same span; the third:
     * its own, from 5.3 s before it. */
    rec_pool_t *where[3] = { p, p, layout ? member_in(dir[2]) : NULL };
    const char *what[3] = { "CAM1", "CAM1 sub", "CAM1's copy" };
    rec_span_t *sp0 = NULL;
    int n0 = 0;
    for (int w = 0; w < 3; ++w) {
        if (!where[w] && w == 2) continue;
        rec_span_t *sp;
        int n = where[w] ? rec_q_spans(where[w], 1, w == 1, base - 1000000, end, &sp) : -1;
        for (int i = 0; i < n; ++i) printf("  %s: %s span %.2f .. %.2f\n", tag, what[w], REL(sp[i].from_us), REL(sp[i].to_us));
        CHECK(n == 2 && NEAR(REL(sp[0].from_us), 15.0) && NEAR(REL(sp[0].to_us), 50.0) && NEAR(REL(sp[1].from_us), 65.0) &&
                  NEAR(REL(sp[1].to_us), 82.0),
              "%s: %s: two spans, 15..50 and 65..82 (%d)", tag, what[w], n);
        if (!w) {
            sp0 = sp;
            n0 = n;
        } else if (n > 0) {
            free(sp);
        }
    }
    /* CAM1's segments: the recording that started again for the second
     * event is a segment of its own though the span goes on; a copy's
     * segments are the same ones, given once by the view. */
    for (int w = 0; w < 3; w += 2) {
        if (!where[w]) continue;
        rec_seg_t *sg;
        int n = rec_q_segments(where[w], 1, 0, base - 1000000, end, &sg);
        for (int i = 0; i < n; ++i)
            printf("  %s: %s segment %.2f .. %.2f, %llu KiB\n", tag, what[w], REL(sg[i].from_us), REL(sg[i].to_us),
                   (unsigned long long)(sg[i].bytes >> 10));
        CHECK(n == 3 && NEAR(REL(sg[0].from_us), 15.0) && sg[1].from_us - sg[0].to_us < 500000 &&
                  REL(sg[1].from_us) > 33 && REL(sg[1].from_us) < 39 && NEAR(REL(sg[1].to_us), 50.0) &&
                  NEAR(REL(sg[2].from_us), 65.0) && NEAR(REL(sg[2].to_us), 82.0),
              "%s: %s: three segments, the second from the second event's recording (%d)", tag, what[w], n);
        free(sg);
    }
    /* CAM2: continuous to the GOP after 30.3; the event's pre from 40;
     * the post's end (57) and continuous from 60 one span. */
    rec_span_t *sp1;
    int n1 = rec_q_spans(p, 2, 0, base - 1000000, end, &sp1);
    for (int i = 0; i < n1; ++i) printf("  %s: CAM2 span %.2f .. %.2f\n", tag, REL(sp1[i].from_us), REL(sp1[i].to_us));
    CHECK(n1 == 2 && NEAR(REL(sp1[0].from_us), 0.0) && NEAR(REL(sp1[0].to_us), 31.0) &&
              NEAR(REL(sp1[1].from_us), 40.0) && NEAR(REL(sp1[1].to_us), 90.0),
          "%s: CAM2: C to M to C: 0..31 and 40..90 (%d)", tag, n1);
    rec_event_t *ev;
    int ne = rec_q_events(p, 1, 0, base - 1000000, end, 0, 100, &ev);
    int in = ne == 3;
    for (int i = 0; in && i < ne; ++i) {
        int s = i < 2 ? 0 : 1;
        in = n0 == 2 && ev[i].time_us >= sp0[s].from_us && ev[i].time_us < sp0[s].to_us && ev[i].chunk != REC_NONE;
        printf("  %s: CAM1 event %.2f (%.2f s into its span, chunk %u frag %u)\n", tag, REL(ev[i].time_us),
               n0 == 2 ? (double)(ev[i].time_us - sp0[s].from_us) / 1e6 : -1.0, ev[i].chunk, ev[i].frag);
    }
    CHECK(in && ev[0].time_us - sp0[0].from_us >= 5000000 && ev[2].time_us - sp0[1].from_us >= 5000000,
          "%s: CAM1: each event inside its span, in its chunk, after pre_s of video (%d)", tag, ne);
    free(ev);
    /* The merged span: every frame once, one timeline, the main stream
     * and the sub-stream, across the targets. */
    double step;
    int jumps;
    for (int stream = 0; stream < 2 && n0 == 2; ++stream) {
        char name[32];
        snprintf(name, sizeof name, "pp%d-cam1-%d.mp4", layout, stream);
        int fr = export_frames(p, 1, stream, sp0[0].from_us, sp0[0].to_us - 1, name, &step, &jumps);
        if (fr != -2)
            CHECK(fr == 35 * 25 && step < 0.045 && !jumps,
                  "%s: CAM1%s's merged span exports: %d frames (875), steps up to %.3f s", tag, stream ? " sub" : "",
                  fr, step);
    }
    /* Its sound from the first kept picture to the last recorded one. */
    if (n0 == 2) {
        char file[700], out[512];
        rec_plan_t pl;
        snprintf(file, sizeof file, "%s/pp%d-cam1-av.mp4", g_work, layout);
        int ok = export_av(p, 1, sp0[0].from_us, sp0[0].to_us - 1, file, 0, &pl) == 0;
        rec_plan_free(&pl);
        probe_all(file, out, sizeof out);
        if (out[0]) {
            double ad = stream_dur(out, "pcm_alaw");
            CHECK(ok && ad > 34.8 && ad < 35.2 && !decode_errors(file),
                  "%s: CAM1's merged span has its sound throughout: %.2f s of 35 (%s)", tag, ad, out);
        }
    }
    char name[32];
    snprintf(name, sizeof name, "pp%d-cam2.mp4", layout);
    int fr = export_frames(p, 2, 0, base, end, name, &step, &jumps);
    if (fr != -2)
        CHECK(fr == (31 + 50) * 25 && step < 0.045 && jumps == 1,
              "%s: CAM2: C to M to C exports %d frames (2025: none twice), one jump, steps up to %.3f s", tag, fr,
              step);
    if (layout) {
        /* Both targets of the group took part. */
        int used[2] = { 0, 0 };
        for (int i = 0; i < 2; ++i) {
            rec_pool_t *m = member_in(dir[i]);
            if (!m) continue;
            pthread_mutex_lock(&m->mu);
            for (uint32_t c = 0; c < m->n; ++c) used[i] += m->tab[c].nfrag && m->tab[c].cam == 1;
            pthread_mutex_unlock(&m->mu);
        }
        CHECK(used[0] && used[1], "%s: CAM1's chunks on both targets of its group (%d, %d)", tag, used[0], used[1]);
    }
#undef NEAR
#undef REL
    free(sp0);
    free(sp1);
    rec_store_shutdown();
    for (int i = 0; i < 3; ++i) rm_rf(dir[i]);
}

/* Segments through the store, as the channels record (rec_store.h): by
 * time, a new one where the kind changes and where recording starts
 * again, then by size; the same through the backup jobs' source, which
 * lists each segment and writes each to a file of its own. */
static void test_segments_store(void)
{
    char dir[192], out[256];
    snprintf(dir, sizeof dir, "%.150s/segstore", g_work);
    snprintf(out, sizeof out, "%.150s/segstore-bak", g_work);
    rm_rf(dir);
    rm_rf(out);
    rec_store_cfg_t sc;
    memset(&sc, 0, sizeof sc);
    sc.allow_rootfs = 1;
    sc.check_s = 1;
    sc.retry_s = 1;
    sc.pool = pool_cfg(dir, 4, 40);
    sc.seg_s = 20;
    rec_store_configure(&sc);
    int up = 0;
    for (int i = 0; i < 300 && !up; ++i) {
        rec_target_status_t ts[REC_TARGETS];
        int n = rec_store_targets(ts, REC_TARGETS);
        up = n == 1 && ts[0].state == RP_READY && ts[0].chunks && ts[0].chunks == ts[0].want;
        if (!up) usleep(20000);
    }
    CHECK(up, "segments: the store is up");
    if (!up) {
        rec_store_shutdown();
        return;
    }
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    uint64_t base = ((uint64_t)now.tv_sec - 5) * 1000000;
#define REL(u) (((double)(u) - (double)base) / 1e6)
    /* 0..70 continuous, 70..85 for an event, a pause, 90..100 continuous. */
    for (int i = 0; i < 100 * 25; ++i) {
        uint64_t t = base + (uint64_t)i * FRAME;
        double s = i / 25.0;
        if (s >= 85 && s < 90) {
            if (i == 85 * 25) rec_store_break(0, 0);
            continue;
        }
        rec_store_kind(0, 0, s >= 70 && s < 85);
        vg_au_t au;
        clip_au(&g_h264, i, t, 0, NULL, &au);
        rec_store_put_at(0, 0, &au, t);
        if (i % 25 == 24) rec_store_sync();
    }
    rec_store_sync();
    rec_pool_t *p = rec_store_pool();
    rec_seg_t *sg;
    int n = rec_q_segments(p, 1, 0, base, base + 101000000ull, &sg);
    for (int i = 0; i < n; ++i)
        printf("  store: segment %.2f .. %.2f, %llu KiB, %s\n", REL(sg[i].from_us), REL(sg[i].to_us),
               (unsigned long long)(sg[i].bytes >> 10), sg[i].event ? "event" : "continuous");
    static const double from[] = { 0, 20, 40, 60, 70, 90 };
    int ok = n == 6;
    for (int i = 0; ok && i < 6; ++i)
        ok = REL(sg[i].from_us) >= from[i] - 0.05 && REL(sg[i].from_us) < from[i] + 2.6 && sg[i].event == (i == 4);
    CHECK(ok, "by 20 s, the event, after the pause: 6 segments (%d)", n);
    uint64_t per_s = n >= 1 ? sg[0].bytes / 20 : 0;
    free(sg);

    /* By size: about 15 s of it each. */
    sc.seg_s = 0;
    sc.seg_bytes = per_s * 15;
    rec_store_configure(&sc);
    uint64_t b2 = base + 100000000ull;
    for (int i = 0; i < 60 * 25; ++i) {
        uint64_t t = b2 + (uint64_t)i * FRAME;
        rec_store_kind(0, 0, 0);
        vg_au_t au;
        clip_au(&g_h264, i, t, 0, NULL, &au);
        rec_store_put_at(0, 0, &au, t);
        if (i % 25 == 24) rec_store_sync();
    }
    rec_store_break(0, 0);
    rec_store_sync();
    rec_store_sync();
    n = rec_q_segments(p, 1, 0, b2 + 1000000, b2 + 61000000ull, &sg);
    ok = n == 4 || n == 5;
    for (int i = 0; ok && i + 1 < n; ++i)
        ok = sg[i].bytes >= sc.seg_bytes && sg[i].bytes < sc.seg_bytes + per_s * 3;
    for (int i = 0; i < n; ++i)
        printf("  store: by size: %.2f .. %.2f, %llu KiB (%llu)\n", REL(sg[i].from_us), REL(sg[i].to_us),
               (unsigned long long)(sg[i].bytes >> 10), (unsigned long long)(sc.seg_bytes >> 10));
    CHECK(ok, "by size: 60 s in segments of %llu KiB (%d)", (unsigned long long)(sc.seg_bytes >> 10), n);
    free(sg);

    /* The backup's source: the segments, each one file. */
    bak_cfg_t bc = { .src = *bak_rec_source() };
    CHECK(bak_start(&bc) == 0, "backup jobs started");
    bak_query_t q = { 1, 0, base, base + 100000000ull, 0, 5, 10 };
    bak_row_t *r;
    int nr = bak_search(&q, &r);
    ok = nr == 6;
    for (int i = 0; ok && i < nr; ++i) ok = r[i].event == (i == 4) && (!i || r[i].seg_us > r[i - 1].seg_us);
    CHECK(ok, "backup search: the 6 segments with their kinds (%d)", nr);
    free(r);
    bak_req_t *req = calloc(1, sizeof *req);
    snprintf(req->dir, sizeof req->dir, "%s", out);
    snprintf(req->dest, sizeof req->dest, "test");
    req->rate = 1u << 30;
    req->items[req->n++] = (bak_item_t){ 1, 0, base, base + 100000000ull };
    char err[200] = "";
    int id = bak_submit(req, err, sizeof err);
    bak_job_t j = { 0 };
    for (int i = 0; id > 0 && i < 3000; ++i) {
        if (bak_job((unsigned)id, &j, NULL, 0, 0, NULL) < 0 || j.state >= BAK_DONE) break;
        usleep(10000);
    }
    CHECK(id > 0 && j.state == BAK_DONE && j.n_files == 6 && j.files_done == 6,
          "backed up: a file per segment, %d of 6 (%s %s)", j.n_files, err, j.msg);
    free(req);
    bak_stop();
#undef REL
    rec_store_shutdown();
    rm_rf(dir);
    rm_rf(out);
}

/* ---- queries on an 8 TB table ----------------------------------------------------------- */

static void test_query_speed(void)
{
    rec_pool_t p;
    rec_pool_init(&p);
    p.mounted = 1;
    p.state = RP_READY;
    p.n = p.cap = 32000;
    p.tab = calloc(p.n, sizeof *p.tab);
    p.known = malloc(p.n);
    memset(p.known, 1, p.n);
    p.chunk_bytes = 256u << 20;
    /* 16 cameras, 256 MiB chunks of ~8.5 minutes each, back to back: 2000 chunks each, ~12 days */
    for (uint32_t i = 0; i < p.n; ++i) {
        int cam = (int)(i % 16), k = (int)(i / 16);
        rec_chunk_t *c = &p.tab[i];
        c->state = RC_CLOSED;
        c->cam = (uint8_t)(cam + 1);
        c->use = 1;
        c->nfrag = 128;
        c->start_us = T0 + (uint64_t)k * 512000000ull;
        c->end_us = c->start_us + 512000000ull;
        c->no = i;
    }
    time_t day = (time_t)(T0 / 1000000) + 5 * 86400;
    struct tm tm;
    localtime_r(&day, &tm);
    struct timespec t0;
    uint32_t mask = 0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int r = 0; r < 10; ++r) rec_q_days(&p, 7, 0, tm.tm_year + 1900, tm.tm_mon + 1, &mask);
    double days_ms = ms_since(&t0) / 10;
    rec_span_t *sp = NULL;
    int n = 0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int r = 0; r < 10; ++r) {
        free(sp);
        n = rec_q_spans(&p, 7, 0, (uint64_t)day * 1000000, (uint64_t)(day + 86400) * 1000000, &sp);
    }
    double spans_ms = ms_since(&t0) / 10;
    free(sp);
    printf("queries on 32000 chunks: days %.3f ms, a day's spans %.3f ms\n", days_ms, spans_ms);
    CHECK(mask && n == 1 && days_ms < 10 && spans_ms < 10, "queries under 10 ms: days %.3f, spans %.3f (%d)",
          days_ms, spans_ms, n);
    rec_store_status_t st;
    (void)st;
    p.mounted = 0;
    free(p.tab);
    free(p.known);
    p.tab = NULL;
    p.known = NULL;
    rec_pool_free(&p);
}

/* The writer's pace: 16 cameras at 4 Mbit/s and 25 fps (the clip's AUs
 * with filler data to ~20 KiB), as fast as it goes, ticking (flushes,
 * saves) on the recording's clock. A rough proxy for the board: run it
 * there (test_rec DATA DIR --bench SECS) with the disk in DIR. */
static int bench(const char *dir, int secs)
{
    rec_pool_t p;
    rec_pool_init(&p);
    rec_pool_cfg_t cfg = pool_cfg(dir, 64, 1024);
    if (mount_full(&p, &cfg) < 0) {
        fprintf(stderr, "bench: %s\n", p.why);
        return 1;
    }
    static uint8_t buf[64 << 10];
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    clock_t c0 = clock();
    uint64_t bytes = 0, t = T0;
    for (int f = 0; f < secs * 25; ++f, t += FRAME) {
        for (int cam = 0; cam < 16; ++cam) {
            const clip_t *c = cam % 2 ? &g_h265 : &g_h264;
            int i = f % c->n;
            size_t n = c->au[i].len;
            memcpy(buf, c->au[i].p, n);
            /* filler: H.264 type 12, H.265 type 38 */
            size_t fill = n < 20000 ? 20000 - n : 0;
            buf[n] = 0; buf[n + 1] = 0; buf[n + 2] = 1;
            if (c->codec == VG_CODEC_H264) {
                buf[n + 3] = 12;
                memset(buf + n + 4, 0xFF, fill);
                n += 4 + fill;
            } else {
                buf[n + 3] = 38 << 1;
                buf[n + 4] = 1;
                memset(buf + n + 5, 0xFF, fill);
                n += 5 + fill;
            }
            buf[n++] = 0x80;
            vg_au_t au = { .codec = c->codec, .data = buf, .len = n, .pts_us = t, .key = c->au[i].key };
            rec_au_t *a = rec_au_from(cam, 0, &au, t, 0);
            if (a) {
                rec_pool_put(&p, a);
                bytes += a->len;
                free(a);
            }
        }
        if (f % 25 == 24) rec_pool_tick(&p, (time_t)(t / 1000000), t);
    }
    rec_pool_unmount(&p);
    double wall = ms_since(&t0) / 1000, cpu = (double)(clock() - c0) / CLOCKS_PER_SEC;
    printf("bench: 16 streams, %d s of video, %.1f MiB in %.2f s (%.1f MiB/s, %.1fx real time), CPU %.2f s "
           "(%.1f %% of one core at real time)\n", secs, bytes / 1048576.0, wall, bytes / 1048576.0 / wall,
           secs / wall, cpu, cpu * 100 / secs);
    rec_pool_free(&p);
    return 0;
}

/* ai_events.c reads the configuration, whose URL check can make a capture source: no HAL here. */
int hal_cap_start(int in, int ch, hal_cap_cb cb, void *user) { (void)in; (void)ch; (void)cb; (void)user; return -1; }
void hal_cap_stop(int in) { (void)in; }
int  hal_cap_sub_start(int in, hal_cap_cb cb, void *user) { (void)in; (void)cb; (void)user; return -1; }
void hal_cap_sub_stop(int in) { (void)in; }
int  hal_cap_force_idr(int in, int sub) { (void)in; (void)sub; return -1; }
void hal_cap_status(int in, hal_cap_status_t *st) { (void)in; *st = (hal_cap_status_t){ 0 }; }

/* ---- the AI page's search and statistics (ai_events.h) ------------------------------- */

static int prog_n, prog_total, prog_stop;
static int prog_cb(void *u, int done, int total)
{
    (void)u;
    prog_n = done;
    prog_total = total;
    return prog_stop;
}

static void test_ai_events(void)
{
    char dir[600], snaps[700], snaps2[700];
    snprintf(dir, sizeof dir, "%s/ai", g_work);
    snprintf(snaps, sizeof snaps, "%s/ai-snaps", g_work);
    snprintf(snaps2, sizeof snaps2, "%s/ai-snaps-b", g_work);
    rm_rf(dir);
    rm_rf(snaps);
    rm_rf(snaps2);
    mkdir(snaps, 0755);
    mkdir(snaps2, 0755);
    rec_pool_t p;
    rec_pool_init(&p);
    rec_pool_cfg_t cfg = pool_cfg(dir, 1, 8);
    CHECK(mount_full(&p, &cfg) == 0, "a pool for the events: %s", p.why);
    time_t t0 = (time_t)(T0 / 1000000);
    record(&p, &g_h264, 0, T0, 20);
    /* CAM1: motion at +2 s (recorded), human at +3 h; CAM2: vehicle at +1 h,
     * +25 h (the next day); CAM3 a disk event that is not the cameras'. */
    rec_pool_event(&p, 0, REC_EV_MOTION, 1, T0 + 2000000);
    rec_pool_event(&p, 0, REC_EV_MOTION, 0, T0 + 6000000);
    rec_pool_event(&p, 1, REC_EV_VEHICLE, 1, T0 + 3600000000ull);
    rec_pool_event(&p, 1, REC_EV_VEHICLE, 0, T0 + 3601000000ull);
    rec_pool_event(&p, 0, REC_EV_HUMAN, 1, T0 + 3 * 3600000000ull);
    rec_pool_event(&p, 0, REC_EV_HUMAN, 0, T0 + 3 * 3600000000ull + 2000000);
    rec_pool_event(&p, 2, REC_EV_DISK, 1, T0 + 4 * 3600000000ull);
    /* the log in time order, as a running recorder writes it: ranges are
     * found in it by a binary search (a day at a time for the counts) */
    rec_pool_event(&p, 1, REC_EV_VEHICLE, 1, T0 + 25 * 3600000000ull);
    rec_pool_event(&p, 1, REC_EV_VEHICLE, 0, T0 + 25 * 3600000000ull + 1000000);
    rec_pool_tick(&p, t0 + 30 * 3600, T0 + 30 * 3600000000ull);

    /* The alarm log: the same CAM1 motion (not twice), and CAM4's line
     * crossing from before the disk. */
    logbook_conf_t lc = { "ai-test", 100, 0, 0, 0, 0, 0 };
    logbook_t *lb = logbook_create(&lc);
    logrec_t r;
    memset(&r, 0, sizeof r);
    r.time = t0 + 3;
    r.ch = 1;
    r.active = 1;
    snprintf(r.type, sizeof r.type, "motion");
    logbook_push(lb, &r);
    r.time = t0 - 600;
    r.ch = 4;
    snprintf(r.type, sizeof r.type, "line_crossing");
    logbook_push(lb, &r);
    r.active = 0;
    r.time = t0 - 590;
    logbook_push(lb, &r);
    r.time = t0 - 100;
    r.active = 1;
    snprintf(r.type, sizeof r.type, "offline");
    logbook_push(lb, &r);

    /* CAM1's motion picture, in another directory (its disk group's,
     * snap_where.h), and one of CAM2 too late for its event. */
    char name[SNAP_NAME_MAX], err[128];
    snap_name(name, sizeof name, 1, t0 + 4, 120, "motion");
    CHECK(snap_save(snaps2, name, "\xff\xd8\xff\xd9", 4, err, sizeof err) == 0, "a picture: %s", err);
    char late[SNAP_NAME_MAX];
    snap_name(late, sizeof late, 2, t0 + 3600 + 300, 0, "vehicle");
    snap_save(snaps, late, "\xff\xd8\xff\xd9", 4, err, sizeof err);

    static snap_dirs_t sd;
    sd.n = 2;
    snprintf(sd.d[0], sizeof sd.d[0], "%.255s", snaps);
    snprintf(sd.d[1], sizeof sd.d[1], "%.255s", snaps2);
    ai_sources_t src = { &p, lb, &sd };
    char found[512];
    CHECK(snap_find(&sd, name, found, sizeof found) == 0 && !strncmp(found, snaps2, strlen(snaps2)) &&
              snap_find(&sd, "ch01_20990101-000000-000_motion.jpg", found, sizeof found) < 0,
          "a picture found in the directory that has it (%s), none that is not there", found);
    ai_query_t q = { t0 - 3600, t0 + 2 * 86400, 0, 0, 0 };
    ai_event_t ev[16];
    int n = ai_events_search(&src, &q, ev, 16);
    CHECK(n == 5, "five camera events: the disk's not, the log's motion once: %d", n);
    CHECK(n == 5 && ev[0].cam == 2 && ev[0].type == REC_EV_VEHICLE && ev[0].time == t0 + 25 * 3600,
          "newest first: CAM2's vehicle the next day");
    CHECK(n == 5 && ev[4].cam == 4 && ev[4].type == REC_EV_LINE && ev[4].from_log && !ev[4].recorded,
          "oldest: CAM4's line crossing, only in the alarm log");
    CHECK(n == 5 && ev[3].cam == 1 && ev[3].type == REC_EV_MOTION && ev[3].recorded && ev[3].dur_ms == 4000 &&
              !ev[3].from_log && !strcmp(ev[3].snapshot, name), "CAM1's motion: recorded, 4 s, its picture %s",
          n == 5 ? ev[3].snapshot : "");
    int veh = -1;
    for (int i = 0; i < n; ++i)
        if (ev[i].cam == 2 && ev[i].time == t0 + 3600) veh = i;
    CHECK(veh >= 0 && !ev[veh].snapshot[0], "a picture 5 min later is not the event's");

    ai_query_t q2 = q;
    q2.cams = 1u << 1;
    q2.oldest_first = 1;
    n = ai_events_search(&src, &q2, ev, 16);
    CHECK(n == 2 && ev[0].time < ev[1].time && ev[0].cam == 2, "CAM2 only, oldest first: %d", n);
    q2.cams = 0;
    q2.types = 1u << REC_EV_HUMAN | 1u << REC_EV_LINE;
    n = ai_events_search(&src, &q2, NULL, 0);
    CHECK(n == 2, "people and lines: %d", n);

    ai_stats_t st;
    CHECK(ai_stats_init(&st, t0, t0 + 2 * 86400, 86400) == 0 && st.n_buckets >= 2 && st.n_buckets <= 3,
          "days: %d buckets", st.n_buckets);
    CHECK(ai_stats_collect(&src, &q, &st) == 0, "collected");
    CHECK(st.total[REC_EV_VEHICLE] == 2 && st.total[REC_EV_HUMAN] == 1 && st.total[REC_EV_MOTION] == 1 &&
              st.by_cam[2][REC_EV_VEHICLE] == 2 && st.total[REC_EV_DISK] == 0,
          "totals: 2 vehicles, 1 person, 1 motion (%u %u %u)", st.total[REC_EV_VEHICLE], st.total[REC_EV_HUMAN],
          st.total[REC_EV_MOTION]);
    unsigned sum = 0;
    for (int b = 0; b < st.n_buckets; ++b) sum += st.by_bucket[b][REC_EV_VEHICLE];
    CHECK(sum == 2 && st.by_bucket[st.n_buckets - 1][REC_EV_VEHICLE] + st.by_bucket[st.n_buckets - 2][REC_EV_VEHICLE] >= 1,
          "vehicles over the days");
    CHECK(ai_stats_init(&st, t0, t0 + 6 * 3600, 3600) == 0 && st.n_buckets >= 6 && ai_stats_collect(&src, &q, &st) == 0 &&
              st.events == 3, "hours: three events in the first six hours (%u)", st.events);
    /* the days that ended are kept: counted again from what was kept, alike */
    ai_stats_forget();
    ai_stats_t st1, st2;
    ai_stats_init(&st1, t0, t0 + 2 * 86400, 86400);
    ai_stats_init(&st2, t0, t0 + 2 * 86400, 86400);
    int kept0 = ai_stats_kept();
    CHECK(ai_stats_collect(&src, &q, &st1) == 0 && ai_stats_kept() > kept0, "days kept after a count (%d)", ai_stats_kept());
    CHECK(ai_stats_collect(&src, &q, &st2) == 0 && !memcmp(&st1, &st2, sizeof st1) && st2.total[REC_EV_VEHICLE] == 2,
          "counted again from the days kept: the same counts");
    ai_query_t q3 = q;
    q3.cams = 1u << 1;
    ai_stats_init(&st2, t0, t0 + 2 * 86400, 86400);
    CHECK(ai_stats_collect(&src, &q3, &st2) == 0 && st2.total[REC_EV_VEHICLE] == 2 && st2.events == 2,
          "a kept day asked for one camera (%u)", st2.events);
    ai_stats_init(&st2, t0, t0 + 6 * 3600, 3600);
    CHECK(ai_stats_collect(&src, &q, &st2) == 0 && st2.events == 3, "a kept day's first six hours: three (%u)", st2.events);
    /* progress a day at a time, and stopped when asked */
    ai_prog_t pr = { prog_cb, NULL };
    prog_n = prog_total = prog_stop = 0;
    ai_stats_init(&st2, t0, t0 + 2 * 86400, 86400);
    CHECK(ai_stats_collect_p(&src, &q, &st2, &pr) == 0 && prog_n == st2.n_buckets && prog_total == st2.n_buckets,
          "progress after each day (%d of %d, %d days)", prog_n, prog_total, st2.n_buckets);
    prog_n = 0;
    prog_stop = 1;
    ai_stats_init(&st2, t0, t0 + 2 * 86400, 86400);
    CHECK(ai_stats_collect_p(&src, &q, &st2, &pr) == -2 && prog_n == 1, "stopped after the first day (%d)", prog_n);
    ai_stats_forget();
    CHECK(ai_stats_kept() == 0, "forgotten");
    CHECK(ai_stats_init(&st, t0, t0 + 400 * 3600, 3600) == 0 && st.n_buckets == AI_BUCKETS_MAX, "the range cut");
    CHECK(ai_stats_init(&st, t0, t0, 3600) < 0 && ai_stats_init(&st, t0, t0 + 10, 60) < 0, "bad ranges refused");

    /* No store: the alarm log alone. */
    ai_sources_t only_log = { NULL, lb, NULL };
    n = ai_events_search(&only_log, &q, ev, 16);
    CHECK(n == 2, "the log alone: its motion and line crossing (%d)", n);
    /* ... with the pictures and plates kept in memory (ev_ram.h) */
    ev_ram_clear();
    unsigned char *mem = NULL;
    size_t ml = 0;
    CHECK(ev_ram_put(4, REC_EV_LINE, t0 - 600, NULL, 0, "none", 4) < 0, "a picture of nothing noted: not kept");
    unsigned li_id = ev_ram_note(4, REC_EV_LINE, t0 - 601, NULL, 0);
    ev_ram_note(2, REC_EV_PLATE, t0 + 50, "A123BC77", 1);
    CHECK(ev_ram_wants(li_id) && !ev_ram_wants(0) && !ev_ram_wants(li_id + 2), "a picture wanted");
    CHECK(ev_ram_fill(li_id, "recorder", 8) == 0 &&
              ev_ram_put(4, REC_EV_LINE, t0 - 598, NULL, 0, "again", 5) < 0 && !ev_ram_wants(li_id),
          "the recorder's, once");
    char nm0[SNAP_NAME_MAX], nm1[SNAP_NAME_MAX];
    CHECK(ev_ram_find(4, REC_EV_LINE, t0 - 601, NULL, nm0) == 0, "found");
    CHECK(ev_ram_put(4, REC_EV_LINE, t0 - 598, NULL, 1, "camera", 6) == 0 &&
              ev_ram_put(4, REC_EV_LINE, t0 - 597, NULL, 1, "later", 5) < 0, "the camera's in its place, the first one");
    CHECK(ev_ram_put(2, REC_EV_PLATE, t0 + 51, "B1", 1, "x", 1) < 0 &&
              ev_ram_put(2, REC_EV_PLATE, t0 + 51, "A123BC77", 1, "plate", 5) == 0, "a plate's by its text");
    n = ai_events_search(&only_log, &q, ev, 16);
    CHECK(n == 3 && ev[0].type == REC_EV_PLATE && ev[0].cam == 2 && !strcmp(ev[0].plate, "A123BC77") &&
              ev[0].plate_unconfirmed && ev[0].snapshot[0], "the plate read, with its picture (%d)", n);
    CHECK(n == 3 && ev[2].type == REC_EV_LINE && ev_ram_read(ev[2].snapshot, &mem, &ml) == 0 && ml == 6 &&
              !memcmp(mem, "camera", 6), "the line crossing's picture by its name (%s)", n == 3 ? ev[2].snapshot : "");
    free(mem);
    CHECK(n == 3 && !ev[1].snapshot[0], "none for the motion");
    /* a store that is there but not written to (a read-only share): the same */
    n = ai_events_search(&src, &q, ev, 16);
    int pi = -1, li = -1;
    for (int i = 0; i < n; ++i)
        if (ev[i].type == REC_EV_PLATE) pi = i;
        else if (ev[i].type == REC_EV_LINE) li = i;
    CHECK(n == 6 && pi >= 0 && ev[pi].snapshot[0] && li >= 0 && ev[li].snapshot[0],
          "beside a store: the plate and the line crossing with their pictures (%d)", n);
    ai_query_t qh = q;
    qh.types = 1u << REC_EV_HUMAN;
    CHECK(ai_events_search(&only_log, &qh, ev, 16) == 0, "the plate not among people");
    CHECK(ev_ram_find(4, REC_EV_LINE, t0 - 601, NULL, nm1) == 0 && strcmp(nm0, nm1), "another picture, another name");
    /* two of a kind a second apart: each its own */
    unsigned id1 = ev_ram_note(6, REC_EV_FACE, t0 + 300, NULL, 0), id2 = ev_ram_note(6, REC_EV_FACE, t0 + 301, NULL, 0);
    CHECK(ev_ram_fill(id2, "two", 3) == 0 && ev_ram_find(6, REC_EV_FACE, t0 + 300, NULL, nm0) < 0,
          "the first is not shown with the second's");
    CHECK(ev_ram_fill(id1, "one", 3) == 0 && ev_ram_find(6, REC_EV_FACE, t0 + 300, NULL, nm0) == 0 &&
              ev_ram_find(6, REC_EV_FACE, t0 + 301, NULL, nm1) == 0 && strcmp(nm0, nm1), "each its own");
    /* what the AI Events bar may show */
    config_ai_feed_t fc = { .cameras = "all", .kinds = "all" };
    ai_query_t qf = q;
    CHECK(ai_feed_limit(&fc, &qf) == 0 && qf.types & 1u << REC_EV_PLATE && !(qf.types & 1u << REC_EV_MOTION) &&
              qf.types & 1u << REC_EV_LOITER, "all: every detection, no plain motion");
    fc = (config_ai_feed_t){ .cameras = "2,4", .kinds = "plate,face" };
    qf = q;
    CHECK(ai_feed_limit(&fc, &qf) == 0 && qf.cams == 0xa && qf.types == (1u << REC_EV_PLATE | 1u << REC_EV_FACE), "some");
    qf = q;
    qf.types = 1u << REC_EV_HUMAN;
    CHECK(ai_feed_limit(&fc, &qf) < 0, "people asked for, not let by: nothing");
    fc.cameras[0] = 0;
    qf = q;
    CHECK(ai_feed_limit(&fc, &qf) < 0, "no camera: nothing");
    /* an animal and a loiterer of the alarm log, asked for by kind */
    logrec_t an = { .time = t0 + 400, .ch = 7, .active = 1 };
    snprintf(an.type, sizeof an.type, "%s", rec_event_name(REC_EV_ANIMAL));
    logbook_push(lb, &an);
    snprintf(an.type, sizeof an.type, "%s", rec_event_name(REC_EV_LOITER));
    logbook_push(lb, &an);
    ai_query_t qa = q;
    qa.types = 1u << REC_EV_ANIMAL | 1u << REC_EV_LOITER;
    qa.to = t0 + 500;
    CHECK(ai_events_search(&only_log, &qa, ev, 16) == 2, "an animal and loitering, from the log alone");
    /* bounded: the oldest pictures go, then the oldest detections */
    unsigned char *big = calloc(1, EV_RAM_ONE + 1);
    ev_ram_note(1, REC_EV_HUMAN, t0 + 100, NULL, 0);
    CHECK(big && ev_ram_put(1, REC_EV_HUMAN, t0 + 100, NULL, 1, big, EV_RAM_ONE + 1) < 0, "too large: not kept");
    for (int i = 0; big && i < 10; ++i) {
        ev_ram_note(3, REC_EV_FACE, t0 + 1000 + 60 * i, NULL, 0);
        ev_ram_put(3, REC_EV_FACE, t0 + 1000 + 60 * i, NULL, 1, big, EV_RAM_ONE);
    }
    free(big);
    int have = 0;
    char nm[SNAP_NAME_MAX];
    for (int i = 0; i < 10; ++i) have += ev_ram_find(3, REC_EV_FACE, t0 + 1000 + 60 * i, NULL, nm) == 0;
    CHECK(have == (int)(EV_RAM_BYTES / EV_RAM_ONE) && ev_ram_find(3, REC_EV_FACE, t0 + 1540, NULL, nm) == 0 &&
              ev_ram_find(2, REC_EV_PLATE, t0 + 50, NULL, nm) < 0, "2 MB of them, the newest (%d)", have);
    ev_ram_plate_t pl[4];
    CHECK(ev_ram_plates(t0, t0 + 100, pl, 4) == 1, "the plate still known without its picture");
    for (int i = 0; i < EV_RAM_MAX; ++i) ev_ram_note(5, REC_EV_FACE, t0 + 5000 + i, NULL, 0);
    CHECK(ev_ram_plates(t0, t0 + 100, pl, 4) == 0 && ev_ram_find(3, REC_EV_FACE, t0 + 1540, NULL, nm) < 0,
          "the oldest detections gone");
    ev_ram_clear();
    logbook_destroy(lb);
    rec_pool_unmount(&p);
}

/* The process' peak memory, kB: from now on (reset), or since then. */
static long peak_kb(int reset)
{
    if (reset) {
        FILE *f = fopen("/proc/self/clear_refs", "w");
        if (!f) return -1;
        int ok = fputs("5", f) >= 0;
        if (fclose(f) != 0 || !ok) return -1;
    }
    long kb = -1;
    char l[128];
    FILE *f = fopen("/proc/self/status", "r");
    while (f && fgets(l, sizeof l, f)) sscanf(l, "VmHWM: %ld", &kb);
    if (f) fclose(f);
    return kb;
}

/* A long log: a page of it, and how many there are, in the memory of a
 * piece of it (two days of one recorder were 58000 events: all of them in
 * memory for a page of 210 ended a board with 80 MB). */
static void test_ai_events_long(void)
{
    char dir[600];
    snprintf(dir, sizeof dir, "%s/ai-long", g_work);
    rm_rf(dir);
    rec_pool_t p;
    rec_pool_init(&p);
    rec_pool_cfg_t cfg = pool_cfg(dir, 1, 8);
    CHECK(mount_full(&p, &cfg) == 0, "a pool for a long log: %s", p.why);
    time_t t0 = (time_t)(T0 / 1000000);
    p.ev_cap = 65536;                   /* a large disk's log (evlog_open), empty yet */
    int total = 60000;
    /* one a second for the most part, a dense minute, and a quiet month in the middle */
    uint64_t at = T0;
    for (int i = 0; i < total; ++i) {
        at += i == total / 2 ? 30 * 86400000000ull : i % 20000 < 9000 ? 2000 : 4000000;
        rec_pool_event(&p, i % 4, REC_EV_MOTION, 1, at);
        rec_pool_event(&p, i % 4, REC_EV_MOTION, 0, at + 1000);
        if (i % 256 == 0) rec_pool_tick(&p, (time_t)(at / 1000000), at);
    }
    rec_pool_tick(&p, (time_t)(at / 1000000), at);
    ai_sources_t src = { &p, NULL, NULL };
    ai_query_t q = { t0 - 86400, (time_t)(at / 1000000) + 10, 0, 0, 0 };
    ai_event_t *ev = malloc(210 * sizeof *ev);
    for (int old = 0; ev && old < 2; ++old) {
        q.oldest_first = old;
        long before = peak_kb(1);
        int n = ai_events_search(&src, &q, ev, 210);
        long used = peak_kb(0) - before;
        CHECK(n == total, "%d of %d events counted", n, total);
        int ordered = 1;
        for (int i = 1; i < 210; ++i) ordered &= old ? ev[i].time >= ev[i - 1].time : ev[i].time <= ev[i - 1].time;
        CHECK(ordered && (old ? ev[0].time <= t0 + 1 : ev[0].time == (time_t)(at / 1000000)), "the %s 210, in order",
              old ? "oldest" : "newest");
#if !defined(__SANITIZE_ADDRESS__)
        CHECK(before < 0 || used < 6000, "a page of %d events takes %ld kB", total, used);
#endif
    }
    q.oldest_first = 0;
    q.cams = 1u << 2;
    int n = ai_events_search(&src, &q, ev, 210);
    CHECK(n == total / 4 && ev && ev[0].cam == 3 && ev[209].cam == 3, "one camera of four: %d", n);
    /* every camera's a page further: no event missed or twice at the pieces' edges */
    q.cams = 0;
    int sum = 0;
    for (time_t a = q.from; a < q.to; a += 86400) {
        ai_query_t d = q;
        d.from = a;
        d.to = a + 86400 < q.to ? a + 86400 : q.to;
        sum += ai_events_search(&src, &d, NULL, 0);
    }
    CHECK(sum == total, "a day at a time: %d, the same", sum);
    free(ev);
    rec_pool_unmount(&p);
}

/* ---- licence plates in the event log ------------------------------------------------- */

#define PLATE_RU "\xd0\x90" "123" "\xd0\x92\xd0\xa1" " 77"           /* А123ВС 77 */

static rec_plate_t plate_of(const char *text, const char *cc, int conf)
{
    rec_plate_t r;
    memset(&r, 0, sizeof r);
    snprintf(r.text, sizeof r.text, "%s", text);
    snprintf(r.country, sizeof r.country, "%s", cc);
    snprintf(r.kind, sizeof r.kind, "Normal");
    r.conf = (uint8_t)conf;
    return r;
}

/* The event log as an older vigild left it: version 1 headers, no plates' log. */
static void make_old(const char *dir)
{
    char path[700];
    snprintf(path, sizeof path, "%s/index/events.log", dir);
    int fd = open(path, O_RDWR);
    uint8_t b[64];
    rec_evlog_hdr_t h;
    for (int k = 0; fd >= 0 && k < 2; ++k)
        if (pread(fd, b, sizeof b, k * 512) == 64 && rec_evlog_hdr_decode(&h, b) == 0) {
            rec_evlog_hdr_encode_v1(&h, b);
            if (pwrite(fd, b, sizeof b, k * 512) != 64) {}
        }
    if (fd >= 0) close(fd);
    snprintf(path, sizeof path, "%s/index/plates.log", dir);
    unlink(path);
}

static int evlog_version(const char *dir)
{
    char path[700];
    snprintf(path, sizeof path, "%s/index/events.log", dir);
    int fd = open(path, O_RDONLY), v = -1;
    uint8_t b[64];
    rec_evlog_hdr_t h, best = { 0 };
    for (int k = 0; fd >= 0 && k < 2; ++k)
        if (pread(fd, b, sizeof b, k * 512) == 64 && rec_evlog_hdr_decode(&h, b) == 0 && h.generation >= best.generation) {
            best = h;
            v = rec_get16(b + 4);
        }
    if (fd >= 0) close(fd);
    return v;
}

static ai_img_rec_t img_rec(int64_t t, int cam, ai_kind_t k, const char *plate);

static void test_plates_store(void)
{
    /* The record itself. */
    rec_plate_t a = plate_of(PLATE_RU, "RU", 93), b;
    a.time_us = T0 + 5;
    a.ev_seq = 7;
    a.cam = 2;
    a.seq = 3;
    uint8_t raw[REC_PLREC];
    rec_plate_encode(&a, 42, raw);
    CHECK(rec_plate_decode(&b, 42, raw) == 0 && !strcmp(b.text, PLATE_RU) && !strcmp(b.country, "RU") &&
              !strcmp(b.kind, "Normal") && b.conf == 93 && b.ev_seq == 7 && b.cam == 2 && b.seq == 3 &&
              b.time_us == T0 + 5,
          "plate record: round trip, the Cyrillic as it was");
    CHECK(rec_plate_decode(&b, 43, raw) < 0, "plate record: another pool's does not check");
    CHECK(rec_plate_decode(&b, 42, raw) == 0 && !b.unconfirmed, "plate record: confirmed unless marked");
    a.unconfirmed = 1;
    rec_plate_encode(&a, 42, raw);
    CHECK(raw[14] == 1 && rec_plate_decode(&b, 42, raw) == 0 && b.unconfirmed && b.conf == 93,
          "plate record: an unconfirmed guess keeps its mark (the spare byte)");
    a.unconfirmed = 0;
    rec_plate_t full = plate_of("ABCDEFGHIJKLMNOPQRSTUVWX", "RUSX", 0);     /* every byte of the field */
    rec_plate_encode(&full, 42, raw);
    CHECK(rec_plate_decode(&b, 42, raw) == 0 && strlen(b.text) == 24 && !strcmp(b.country, "RUSX"),
          "plate record: full fields without a NUL");
    rec_evlog_hdr_t h = { 42, 5, 4096, 10 }, h2;
    uint8_t hb[64];
    rec_evlog_hdr_encode_v1(&h, hb);
    CHECK(rec_evlog_hdr_decode(&h2, hb) == 0 && h2.cap == 4096 && h2.head == 10, "event log: version 1 still read");
    rec_evlog_hdr_encode(&h, hb);
    CHECK(rec_get16(hb + 4) == REC_EVLOG_VERSION && rec_evlog_hdr_decode(&h2, hb) == 0, "event log: written as 2");
    rec_put16(hb + 4, 3);
    rec_put32(hb + 60, rec_crc32c(0, hb, 60));
    CHECK(rec_evlog_hdr_decode(&h2, hb) < 0, "event log: a later version is not taken for this one");
    CHECK(rec_event_type("plate") == REC_EV_PLATE && !strcmp(rec_event_name(REC_EV_PLATE), "plate"), "type plate");

    char dir[600];
    snprintf(dir, sizeof dir, "%s/plates", g_work);
    rm_rf(dir);
    rec_pool_t p;
    rec_pool_init(&p);
    rec_pool_cfg_t cfg = pool_cfg(dir, 1, 8);
    CHECK(mount_full(&p, &cfg) == 0 && p.pl_cap >= 1024, "a pool with a plates' log: %s", p.why);
    /* CAM1 recorded: the event before the plates (an old log's). */
    record(&p, &g_h264, 0, T0, 20);
    rec_pool_event(&p, 0, REC_EV_VEHICLE, 1, T0 + 4000000);
    rec_pool_event(&p, 0, REC_EV_VEHICLE, 0, T0 + 6000000);
    rec_plate_t r1 = plate_of(PLATE_RU, "RU", 93), r2 = plate_of("K777OO 99", "", 255);
    rec_pool_plate(&p, 0, &r1, T0 + 5000000);
    rec_pool_plate(&p, 1, &r2, T0 + 8000000);          /* CAM2: not recorded */
    rec_pool_tick(&p, (time_t)(T0 / 1000000) + 30, T0 + 30000000);

    rec_plate_q_t *q;
    int n = rec_q_plates(&p, 0, T0, T0 + 60000000, NULL, 0, 100, &q);
    CHECK(n == 2 && !strcmp(q[0].pl.text, PLATE_RU) && q[0].pl.cam == 1 && q[0].pl.conf == 93 && q[0].chunk != REC_NONE &&
              q[0].pl.time_us == T0 + 5000000 && !strcmp(q[1].pl.text, "K777OO 99") && q[1].pl.cam == 2 &&
              q[1].chunk == REC_NONE && q[1].pl.conf == 255,
          "plates: both, CAM1's recorded, CAM2's not: %d", n);
    free(q);
    n = rec_q_plates(&p, 0, T0, T0 + 60000000, "a123bc", 1, 100, &q);
    CHECK(n == 1 && q[0].pl.cam == 1, "plates: \"a123bc\" finds the Cyrillic one: %d", n);
    free(q);
    n = rec_q_plates(&p, 2, T0, T0 + 60000000, "", 1, 100, &q);
    CHECK(n == 1 && q[0].pl.cam == 2, "plates: of CAM2");
    free(q);
    rec_event_t *ev;
    n = rec_q_events(&p, 0, REC_EV_PLATE, T0, T0 + 60000000, 0, 100, &ev);
    rec_plate_t of;
    CHECK(n == 2 && ev[0].dur_ms == 0 && rec_q_plate_of(&p, &ev[0], &of) == 0 && !strcmp(of.text, PLATE_RU),
          "events: two plates, moments, their text found: %d", n);
    free(ev);
    int in_vgix = 0;
    for (uint32_t i = 0; i < p.n; ++i) {
        rec_event_t *ce;
        int k = rec_pool_chunk_events(&p, i, &ce);
        for (int j = 0; j < k; ++j) in_vgix += ce[j].type == REC_EV_PLATE;
        free(ce);
    }
    CHECK(in_vgix == 1, "the recorded plate is in its chunk's vgix: %d", in_vgix);
    /* The boxes' log: CAM1's vehicle seen at the bottom right during its
     * event, CAM2's nothing; a box of another time, of no event. */
    uint8_t braw[REC_BXREC];
    rec_box_t b1 = { .seq = 7, .time = (uint32_t)(T0 / 1000000) + 5, .cam = 1, .type = REC_EV_VEHICLE, .x = 200,
                     .y = 180, .w = 40, .h = 60 }, b2;
    rec_box_encode(&b1, 42, braw);
    CHECK(rec_box_decode(&b2, 42, braw) == 0 && !memcmp(&b1, &b2, sizeof b1) && rec_box_decode(&b2, 43, braw) < 0,
          "box record: there and back, another pool's refused");
    memset(braw, 0, sizeof braw);
    CHECK(rec_box_decode(&b2, 42, braw) < 0, "box record: zeros are no box");
    CHECK(p.bx_cap >= 4096, "a boxes' log: %u", p.bx_cap);
    rec_pool_box(&p, 0, &b1);
    rec_box_t b3 = b1;
    b3.time += 300;
    b3.x = 0;
    rec_pool_box(&p, 0, &b3);
    rec_box_t *bq;
    n = rec_q_boxes(&p, 0, T0, T0 + 60000000, 100, &bq);
    CHECK(n == 1 && bq[0].cam == 1 && bq[0].type == REC_EV_VEHICLE && bq[0].x == 200 && bq[0].seq == 0,
          "boxes: the one in the range, numbered by the log: %d", n);
    free(bq);
    ai_sources_t src = { &p, NULL, NULL };
    ai_query_t aq0 = { (time_t)(T0 / 1000000) - 60, (time_t)(T0 / 1000000) + 600, 0, 1u << REC_EV_VEHICLE, 0, 0, { 0 } };
    ai_event_t ab[4];
    n = ai_events_search(&src, &aq0, ab, 4);
    CHECK(n == 1 && ab[0].n_boxes == 0, "ai: every camera's events, no area: their boxes not read: %d", n);
    aq0.cams = 1;
    n = ai_events_search(&src, &aq0, ab, 4);
    CHECK(n == 1 && ab[0].n_boxes == 1 && ab[0].box[0][0] == 200, "ai: CAM1's vehicle event with its box: %d", n);
    aq0.cams = 0;
    aq0.has_area = 1;
    aq0.area = (det_box_t){ 0.8f, 0.7f, 0.2f, 0.3f };
    n = ai_events_search(&src, &aq0, ab, 4);
    CHECK(n == 1, "ai: an area it was in: %d", n);
    aq0.area = (det_box_t){ 0, 0, 0.5f, 0.5f };
    n = ai_events_search(&src, &aq0, ab, 4);
    CHECK(n == 0, "ai: an area it was not in: %d", n);
    ai_query_t aq = { (time_t)(T0 / 1000000) - 60, (time_t)(T0 / 1000000) + 600, 0, 0, 0 };
    ai_plate_t ap[4];
    n = ai_plates_search(&src, &aq, "k777", ap, 4);
    CHECK(n == 1 && ap[0].cam == 2 && !ap[0].recorded && ap[0].conf == -1, "ai: plates by part, unknown confidence");
    ai_event_t ae[8];
    aq.types = 1u << REC_EV_PLATE;
    n = ai_events_search(&src, &aq, ae, 8);
    CHECK(n == 2 && ae[0].type == REC_EV_PLATE && !strcmp(ae[0].plate, "K777OO 99"), "ai: the event search has them");
    /* The camera's pictures of them (ai_img.h): a plate's by its text (the
     * Latin look-alikes of the Cyrillic one), within PLATE_SAME_S; CAM1's
     * vehicle event (a PlateDetect alarm) takes its plate's pictures. */
    char iroot[700], err[200];
    snprintf(iroot, sizeof iroot, "%s/plates-images", g_work);
    rm_rf(iroot);
    ai_img_store_t is;
    CHECK(ai_img_open(&is, iroot, err, sizeof err) == 0, "an images share: %s", err);
    static uint8_t jf[5000], jt[800];
    ai_img_rec_t ir = img_rec((int64_t)(T0 / 1000) + 5500, 1, AI_KIND_PLATE, "A123BC 77");
    ai_img_put(&is, &ir, jf, sizeof jf, jt, sizeof jt, NULL, 0, 1u << 30, 0, err, sizeof err);
    uint64_t id_ru = ir.id;
    ir = img_rec((int64_t)(T0 / 1000) + 9000, 2, AI_KIND_PLATE, "X000XX 99");       /* another plate */
    ai_img_put(&is, &ir, jf, sizeof jf, NULL, 0, NULL, 0, 1u << 30, 0, err, sizeof err);
    ai_img_close(&is);
    src.img_root = iroot;
    aq.types = 0;
    n = ai_events_search(&src, &aq, ae, 8);
    int plate_ru = -1, plate_k = -1, vh = -1;
    for (int i = 0; i < n && i < 8; ++i) {
        if (ae[i].type == REC_EV_PLATE && ae[i].cam == 1) plate_ru = i;
        if (ae[i].type == REC_EV_PLATE && ae[i].cam == 2) plate_k = i;
        if (ae[i].type == REC_EV_VEHICLE) vh = i;
    }
    CHECK(plate_ru >= 0 && ae[plate_ru].img == id_ru && ae[plate_ru].img_pics == AI_PIC_BOTH && plate_k >= 0 &&
              !ae[plate_k].img && vh >= 0 && ae[vh].img == id_ru,
          "ai: events with the camera's pictures, by plate text (%d %d %d)", plate_ru, plate_k, vh);
    n = ai_plates_search(&src, &aq, "", ap, 4);
    CHECK(n == 2 && ap[1].cam == 1 && ap[1].img == id_ru && !ap[0].img, "ai: the plate search has them too");
    src.img_root = NULL;
    rm_rf(iroot);
    rec_pool_unmount(&p);
    CHECK(evlog_version(dir) == REC_EVLOG_VERSION, "the event log saved as version %d", REC_EVLOG_VERSION);

    CHECK(mount_full(&p, &cfg) == 0, "mounted again");
    n = rec_q_plates(&p, 0, T0, T0 + 60000000, "a 1 2 3", 0, 100, &q);
    CHECK(n == 1 && !strcmp(q[0].pl.text, PLATE_RU) && q[0].chunk != REC_NONE, "plates kept across a mount");
    free(q);
    {
        rec_box_t *bq;
        int nb = rec_q_boxes(&p, 1, T0, T0 + 600000000, 100, &bq);
        CHECK(nb == 2 && bq[0].x == 200 && bq[1].x == 0, "boxes kept across a mount: %d", nb);
        free(bq);
    }
    rec_pool_unmount(&p);

    /* An older vigild's pool: a version-1 log, no plates' log. Its events
     * read as before; plates begin with a new plates' log. */
    make_old(dir);
    CHECK(evlog_version(dir) == 1, "made old");
    CHECK(mount_full(&p, &cfg) == 0 && p.pl_cap, "an old pool mounts, a plates' log made");
    n = rec_q_events(&p, 0, 0, T0, T0 + 60000000, 0, 100, &ev);
    int veh = 0;
    for (int i = 0; i < n; ++i) veh += ev[i].type == REC_EV_VEHICLE && ev[i].dur_ms == 2000;
    CHECK(n == 3 && veh == 1, "the old log's events read: %d", n);
    free(ev);
    n = rec_q_plates(&p, 0, T0, T0 + 60000000, NULL, 0, 100, &q);
    CHECK(n == 0, "its plates' text was not there: none");
    free(q);
    rec_plate_t r3 = plate_of("O001OO 178", "RU", 80);
    rec_pool_plate(&p, 0, &r3, T0 + 40000000);
    n = rec_q_plates(&p, 0, T0, T0 + 60000000, "o001", 0, 100, &q);
    CHECK(n == 1 && q[0].pl.ev_seq == 3, "a plate into the old pool: %d", n);
    free(q);
    rec_pool_unmount(&p);
    CHECK(evlog_version(dir) == REC_EVLOG_VERSION, "the old log written as version %d", REC_EVLOG_VERSION);
    rec_pool_free(&p);
}

/* ---- event images (ai_img.h) ------------------------------------------------------------- */

static int64_t day_ms(int y, int m, int d, int h)
{
    struct tm tm = { .tm_year = y - 1900, .tm_mon = m - 1, .tm_mday = d, .tm_hour = h, .tm_isdst = -1 };
    return (int64_t)mktime(&tm) * 1000;
}

static ai_img_rec_t img_rec(int64_t t, int cam, ai_kind_t k, const char *plate)
{
    ai_img_rec_t r;
    memset(&r, 0, sizeof r);
    r.time_ms = t;
    r.cam = cam;
    r.kind = k;
    r.full_w = 1920;
    r.full_h = 1080;
    r.target_w = 120;
    r.target_h = 40;
    r.box = (ai_box_t){ 100, 200, 120, 40 };
    r.conf = 95;
    r.color = 1;
    snprintf(r.object, sizeof r.object, "track\t%d", cam);      /* a tab: cleaned, not a new field */
    snprintf(r.plate, sizeof r.plate, "%s", plate ? plate : "");
    snprintf(r.detect, sizeof r.detect, "VehicleDetection");
    return r;
}

static int file_size(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 ? (int)st.st_size : -1;
}

/* A disk of few files (inodes): its count, as statvfs would say. */
static uint64_t g_files_avail;
static int fake_files(const char *root, uint64_t *total, uint64_t *avail)
{
    (void)root;
    *total = 100000;
    *avail = g_files_avail;
    return 0;
}

/* The pictures run a disk made with an inode per 4 MiB out of files long
 * before its bytes (seen: 119264 inodes on 500 GB, a week of plates): the
 * oldest day goes for files as for bytes, never today's. */
static void test_images_files(void)
{
    char root[700], err[200];
    snprintf(root, sizeof root, "%s/vigil-images-files", g_work);
    rm_rf(root);
    CHECK(!ai_img_files_short(0, 0, 3) && !ai_img_files_short(100000, 2300, 3) && ai_img_files_short(100000, 2000, 3) &&
              ai_img_files_short(1000, 258, 3) && !ai_img_files_short(1000, 259, 3),
          "short of files: 2 %% of them kept, 256 at least, a disk that does not count them never");
    ai_img_store_t s;
    CHECK(ai_img_open(&s, root, err, sizeof err) == 0, "open: %s", err);
    s.files = fake_files;
    g_files_avail = 50000;
    static uint8_t full[2000], crop[300];
    full[0] = crop[0] = 0xFF;
    full[1] = crop[1] = 0xD8;
    int64_t d1 = day_ms(2026, 12, 14, 10), d2 = day_ms(2026, 12, 15, 10), d3 = day_ms(2026, 12, 16, 10);
    ai_img_rec_t r = img_rec(d1, 6, AI_KIND_PLATE, "P683KB32");
    CHECK(ai_img_put(&s, &r, full, sizeof full, crop, sizeof crop, NULL, 0, 1u << 30, d1, err, sizeof err) == 0, "day 1: %s", err);
    r = img_rec(d2, 6, AI_KIND_PLATE, "O170OE32");
    CHECK(ai_img_put(&s, &r, full, sizeof full, crop, sizeof crop, NULL, 0, 1u << 30, d2, err, sizeof err) == 0 && s.n_days == 2,
          "day 2: %s", err);
    /* the files run out: day 1 goes (as removing it frees them), bytes plenty */
    g_files_avail = 0;
    r = img_rec(d3, 6, AI_KIND_PLATE, "K259OH32");
    int rc = ai_img_put(&s, &r, full, sizeof full, crop, sizeof crop, NULL, 0, 1u << 30, d3, err, sizeof err);
    CHECK(rc < 0 && errno == ENOSPC && s.n_days == 0 && s.days_gone == 2 &&
              strstr(err, "files"),
          "no files even with the older days gone: those gone, today's refused (%s, %d days)", err, s.n_days);
    g_files_avail = 50000;
    r = img_rec(d3 + 1000, 6, AI_KIND_PLATE, "K259OH32");
    CHECK(ai_img_put(&s, &r, full, sizeof full, crop, sizeof crop, NULL, 0, 1u << 30, d3, err, sizeof err) == 0,
          "files again: kept (%s)", err);
    CHECK(s.n_days == 1 && s.days[0].ymd == 20261216, "today's day only");
    ai_img_close(&s);
    rm_rf(root);
}

static void test_images_store(void)
{
    char root[700], err[200], path[800];
    snprintf(root, sizeof root, "%s/vigil-images", g_work);
    rm_rf(root);
    ai_img_store_t s;
    CHECK(ai_img_open(&s, root, err, sizeof err) == 0 && s.n_days == 0 && s.used == 0, "a new share: %s", err);
    static uint8_t full[20000], crop[3000];
    full[0] = crop[0] = 0xFF;
    full[1] = crop[1] = 0xD8;
    uint64_t limit = 80000;                 /* room for three detections of 23 KB */
    int64_t d1 = day_ms(2026, 11, 26, 10), d2 = day_ms(2026, 11, 27, 10), d3 = day_ms(2026, 11, 28, 10);
    ai_img_rec_t r = img_rec(d1, 1, AI_KIND_PLATE, "ABC123");
    r.unconfirmed = 1;
    CHECK(ai_img_put(&s, &r, full, sizeof full, crop, sizeof crop, NULL, 0, limit, d1, err, sizeof err) == 0 &&
              r.id == 20261126000000ull && r.pics == AI_PIC_BOTH && r.full_len == sizeof full,
          "kept: id %llu (%s)", (unsigned long long)r.id, err);
    r = img_rec(d1 + 1000, 2, AI_KIND_HUMAN, NULL);
    CHECK(ai_img_put(&s, &r, full, sizeof full, NULL, 0, NULL, 0, limit, d1, err, sizeof err) == 0 && r.id == 20261126000001ull &&
              r.pics == AI_PIC_FULL,
          "a person, the frame alone");
    {
        uint8_t *pb = NULL, *fb = NULL;
        size_t pn = 0, fn = 0;
        snprintf(path, sizeof path, "%s/2026/11/26/pics", root);
        int rt = ai_img_read_id(root, 20261126000000ull, AI_PIC_TARGET, &pb, &pn);
        int rf = ai_img_read_id(root, 20261126000000ull, AI_PIC_FULL, &fb, &fn);
        CHECK(rt == 0 && pn == sizeof crop && !memcmp(pb, crop, pn) && rf == 0 && fn == sizeof full &&
                  !memcmp(fb, full, fn) && file_size(path) == (int)(2 * sizeof full + sizeof crop),
              "the pictures by id from the day's pack, the frame then the target (%d %zu, %d %zu)", rt, pn, rf, fn);
        free(pb);
        free(fb);
        /* a plate's own picture, after the two; a line of before it has none */
        static uint8_t own[700];
        own[0] = 0xFF;
        own[1] = 0xD8;
        own[699] = 7;
        char oroot[760];
        snprintf(oroot, sizeof oroot, "%s-own", root);
        rm_rf(oroot);
        ai_img_store_t os;
        ai_img_rec_t o = img_rec(d1, 1, AI_KIND_PLATE, "OWN777"), *ol = NULL;
        o.plate_w = 128;
        o.plate_h = 64;
        CHECK(ai_img_open(&os, oroot, err, sizeof err) == 0 &&
                  ai_img_put(&os, &o, full, sizeof full, crop, sizeof crop, own, sizeof own, limit, d1, err, sizeof err) == 0 &&
                  o.pics == AI_PIC_ALL && os.used > sizeof full + sizeof crop + sizeof own,
              "three pictures kept: %s", err);
        ai_img_rec_t o2 = img_rec(d1 + 1000, 1, AI_KIND_PLATE, "OWN778");
        CHECK(ai_img_put(&os, &o2, NULL, 0, crop, sizeof crop, own, sizeof own, limit, d1, err, sizeof err) == 0,
              "without the frame: %s", err);
        uint64_t used = os.used;
        ai_img_close(&os);
        CHECK(ai_img_open(&os, oroot, err, sizeof err) == 0 && os.used == used, "counted the same at a start");
        ai_img_close(&os);
        int on = ai_img_day_read(oroot, 20261126, &ol);
        CHECK(on == 2 && ol[0].pics == AI_PIC_ALL && ol[0].plate_len == sizeof own && ol[0].plate_w == 128 &&
                  ol[0].plate_h == 64 && ol[1].pics == (AI_PIC_TARGET | AI_PIC_PLATE),
              "in the index (%d)", on);
        for (int i = 0; i < on; ++i) {
            CHECK(ai_img_read(oroot, &ol[i], AI_PIC_PLATE, &pb, &pn) == 0 && pn == sizeof own && !memcmp(pb, own, pn),
                  "detection %d's own picture read back", i);
            free(pb);
            CHECK(ai_img_read(oroot, &ol[i], AI_PIC_TARGET, &pb, &pn) == 0 && pn == sizeof crop && !memcmp(pb, crop, pn),
                  "and its target");
            free(pb);
        }
        free(ol);
        rm_rf(oroot);
        CHECK(ai_img_read_id(root, 20261126000000ull, AI_PIC_PLATE, &pb, &pn) < 0, "none where none was kept");
        /* a day written before the pack: a file each, still read */
        ai_img_rec_t old = { .id = 20261126000042ull, .pics = AI_PIC_FULL, .full_len = sizeof crop, .pack_off = -1 };
        char op[800];
        CHECK(ai_img_path(root, old.id, AI_PIC_FULL, op, sizeof op) == 0, "an old picture's path");
        FILE *of = fopen(op, "wb");
        fwrite(crop, 1, sizeof crop, of);
        fclose(of);
        CHECK(ai_img_read(root, &old, AI_PIC_FULL, &pb, &pn) == 0 && pn == sizeof crop && !memcmp(pb, crop, pn),
              "a picture of its own file read as before");
        free(pb);
        unlink(op);
    }
    ai_img_rec_t *all;
    int n = ai_img_day_read(root, 20261126, &all);
    CHECK(n == 2 && all[0].cam == 1 && all[0].kind == AI_KIND_PLATE && !strcmp(all[0].plate, "ABC123") &&
              all[0].box.w == 120 && all[0].conf == 95 && all[0].color == 1 && all[0].target_w == 120 &&
              !strcmp(all[0].object, "track 1") && all[1].kind == AI_KIND_HUMAN && all[1].pics == AI_PIC_FULL &&
              all[1].time_ms == d1 + 1000 && all[0].unconfirmed && !all[1].unconfirmed,
          "the day's index read back, the plate's unconfirmed mark with it: %d", n);
    free(all);
    ai_img_rec_t g;
    CHECK(ai_img_get(root, 20261126000001ull, &g) == 0 && g.cam == 2 && ai_img_get(root, 20261126000009ull, &g) < 0,
          "one by id");
    /* A torn line (a power cut in the middle of a write) is not read, and
     * the next one starts on a line of its own. */
    snprintf(path, sizeof path, "%s/2026/11/26/index", root);
    FILE *f = fopen(path, "a");
    fputs("2\t17", f);
    fclose(f);
    n = ai_img_day_read(root, 20261126, &all);
    free(all);
    CHECK(n == 2, "a torn last line is left out");
    r = img_rec(d2, 1, AI_KIND_PLATE, "XYZ789");
    CHECK(ai_img_put(&s, &r, full, sizeof full, crop, sizeof crop, NULL, 0, limit, d2, err, sizeof err) == 0 &&
              r.id == 20261127000000ull,
          "the next day starts at 0");
    r = img_rec(d1 + 2000, 3, AI_KIND_FACE, NULL);
    CHECK(ai_img_put(&s, &r, NULL, 0, crop, sizeof crop, NULL, 0, limit, d2, err, sizeof err) == 0 && r.id == 20261126000002ull,
          "a late one into its own day: seq 2");
    n = ai_img_day_read(root, 20261126, &all);
    CHECK(n == 3 && all[2].kind == AI_KIND_FACE, "after the torn line: %d", n);
    free(all);
    /* A line from before the mark (20 fields): a confirmed plate. */
    snprintf(path, sizeof path, "%s/2026/11/26/index", root);
    FILE *old = fopen(path, "a");
    fprintf(old, "7\t%lld\t4\tplate\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0\t90\t-1\t\tOLD777\tVehicleDetection\n",
            (long long)(d1 + 1500));
    fclose(old);
    n = ai_img_day_read(root, 20261126, &all);
    int seen_old = 0;
    for (int i = 0; i < n; ++i)
        if (!strcmp(all[i].plate, "OLD777")) seen_old = !all[i].unconfirmed && all[i].cam == 4;
    free(all);
    CHECK(seen_old, "an index line from before the mark is read, confirmed");
    CHECK(s.n_days == 2 && s.used > 60000 && s.used < limit, "two days, %llu bytes", (unsigned long long)s.used);
    uint64_t used = s.used;
    ai_img_close(&s);

    /* A restart: the days file, the newest day counted again. */
    CHECK(ai_img_open(&s, root, err, sizeof err) == 0 && s.n_days == 2 && s.used == used && s.days[1].n == 1,
          "reopened: %d days, %llu bytes (%llu before)", s.n_days, (unsigned long long)s.used,
          (unsigned long long)used);
    /* The ring: a third day that does not fit beside the others takes
     * the oldest day's room, whole. */
    r = img_rec(d3, 1, AI_KIND_PLATE, "LAST01");
    CHECK(ai_img_put(&s, &r, full, sizeof full, crop, sizeof crop, NULL, 0, limit, d3, err, sizeof err) == 0 &&
              s.n_days == 2 && s.days[0].ymd == 20261127 && s.days_gone == 1 && s.used <= limit,
          "the oldest day gone for room: %d days from %d, %llu bytes", s.n_days, s.n_days ? s.days[0].ymd : 0,
          (unsigned long long)s.used);
    snprintf(path, sizeof path, "%s/2026/11/26", root);
    struct stat st;
    CHECK(stat(path, &st) < 0 && ai_img_get(root, 20261126000000ull, &g) < 0, "its directory and files removed");
    snprintf(path, sizeof path, "%s/2026/11", root);
    CHECK(stat(path, &st) == 0, "the month stays while it has days");
    /* One that would not fit in all of the room: refused, nothing removed. */
    r = img_rec(d3 + 1000, 1, AI_KIND_PLATE, "BIG001");
    int rc = ai_img_put(&s, &r, full, sizeof full, crop, sizeof crop, NULL, 0, 20000, d3, err, sizeof err);
    CHECK(rc < 0 && errno == ENOSPC && s.n_days == 2, "larger than the room: refused (%s), nothing removed for it", err);
    /* Room for one: today's older one goes, the new one is kept. */
    rc = ai_img_put(&s, &r, full, sizeof full, crop, sizeof crop, NULL, 0, 30000, d3, err, sizeof err);
    n = ai_img_day_read(root, 20261128, &all);
    CHECK(rc == 0 && s.n_days == 1 && s.days[0].ymd == 20261128 && n == 2 && !all[0].pics && !strcmp(all[0].plate, "LAST01") &&
              all[1].pics == AI_PIC_BOTH && r.id == 20261128000001ull,
          "today's oldest gone for the newest, its line stays (%s, %d)", err, n);
    free(all);
    ai_img_close(&s);
    /* No days file (lost, or an older version): rebuilt from the directories. */
    snprintf(path, sizeof path, "%s/days", root);
    unlink(path);
    CHECK(ai_img_open(&s, root, err, sizeof err) == 0 && s.n_days == 1 && s.days[0].ymd == 20261128 &&
              s.days[0].n == 2 && s.used > 23000 && s.used < 24000,
          "rebuilt from the directories: %d days, %llu bytes", s.n_days, (unsigned long long)s.used);
    ai_img_close(&s);

    /* Matching an event: camera, kind, time, the plate's normalized text. */
    ai_img_rec_t list[4] = { img_rec(1000000, 1, AI_KIND_PLATE, "A123BC 77"), img_rec(1005000, 1, AI_KIND_HUMAN, NULL),
                             img_rec(1009000, 2, AI_KIND_PLATE, "A123BC77"), img_rec(1040000, 1, AI_KIND_PLATE, "K777OO") };
    for (int i = 0; i < 4; ++i) list[i].pics = AI_PIC_FULL;
    CHECK(ai_img_match(list, 4, 1, AI_KIND_PLATE, 999000, 30000, "A123BC77") == 0 &&
              ai_img_match(list, 4, 2, AI_KIND_PLATE, 1000000, 30000, "A123BC77") == 2 &&
              ai_img_match(list, 4, 1, AI_KIND_HUMAN, 1004000, 5000, NULL) == 1 &&
              ai_img_match(list, 4, 1, AI_KIND_PLATE, 1000000, 30000, "K777OO") < 0 &&
              ai_img_match(list, 4, 1, AI_KIND_FACE, 1000000, 30000, NULL) < 0,
          "an event's pictures by camera, kind, time and plate");
}

/* Picture `i` of test_images_ring: its own bytes. */
static void ring_pic(uint8_t *b, size_t len, int i)
{
    for (size_t k = 0; k < len; ++k) b[k] = (uint8_t)(i * 37 + (int)k * 11);
}

/* How many of day `ymd`'s have their pictures, those the last ones, each
 * its own; -1 when not so. */
static int ring_kept(const char *root, int ymd, size_t fl, size_t tl)
{
    static uint8_t want[20000];
    ai_img_rec_t *all;
    int n = ai_img_day_read(root, ymd, &all), kept = 0;
    for (int i = 0; i < n && kept >= 0; ++i) {
        if (!all[i].pics) {
            if (kept) kept = -1;
            continue;
        }
        uint8_t *f = NULL, *t = NULL;
        size_t fn = 0, tn = 0;
        int seq = ai_img_id_seq(all[i].id);
        int ok = ai_img_read(root, &all[i], AI_PIC_FULL, &f, &fn) == 0 && ai_img_read(root, &all[i], AI_PIC_TARGET, &t, &tn) == 0 &&
                 fn == fl && tn == tl;
        ring_pic(want, fl, seq);
        ok = ok && !memcmp(f, want, fl);
        ring_pic(want, tl, seq + 1000);
        ok = ok && !memcmp(t, want, tl);
        free(f);
        free(t);
        kept = ok ? kept + 1 : -1;
    }
    free(all);
    return kept;
}

/* A day that fills all of the room (seen: 1.1 GB of a busy street by
 * noon, and nothing kept after it): its oldest pictures go, a pack at a
 * time, and the newest are kept. */
static void test_images_ring(void)
{
    char root[700], err[200] = "", path[800];
    snprintf(root, sizeof root, "%s/vigil-images-ring", g_work);
    rm_rf(root);
    ai_img_store_t s;
    CHECK(ai_img_open(&s, root, err, sizeof err) == 0, "open: %s", err);
    s.pack_max = 50000;                     /* two of 23 KB a pack */
    static uint8_t full[20000], crop[3000];
    uint64_t limit = 200000;
    int64_t d1 = day_ms(2026, 12, 21, 23), d2 = day_ms(2026, 12, 22, 8);
    int bad = 0, over = 0, seq = 0;
#define RING_PUT(t, i)                                                                                           \
    do {                                                                                                         \
        ai_img_rec_t r = img_rec((t) + (i) * 1000, 1, AI_KIND_HUMAN, NULL);                                       \
        ring_pic(full, sizeof full, i);                                                                          \
        ring_pic(crop, sizeof crop, (i) + 1000);                                                                 \
        bad += ai_img_put(&s, &r, full, sizeof full, crop, sizeof crop, NULL, 0, limit, t, err, sizeof err) < 0 ||        \
               ai_img_id_seq(r.id) != (i);                                                                       \
        over += s.used > limit;                                                                                  \
    } while (0)
    for (int i = 0; i < 5; ++i) RING_PUT(d1, i);
    for (; seq < 5; ++seq) RING_PUT(d2, seq);
    int k1 = ring_kept(root, 20261221, sizeof full, sizeof crop);
    CHECK(!bad && !over && s.n_days == 2 && k1 >= 2 && k1 < 5 && ring_kept(root, 20261222, sizeof full, sizeof crop) == 5,
          "the day before loses its oldest only: %d of 5 left (%s)", k1, err);
    for (; seq < 60; ++seq) RING_PUT(d2, seq);
    int k = ring_kept(root, 20261222, sizeof full, sizeof crop);
    CHECK(!bad && !over && s.n_days == 1 && k >= 6 && k <= 8, "one day over all of the room: the last %d of 60 kept (%d refused, %d "
          "over; %s)", k, bad, over, err);
    /* a restart, with the days file and without: counted the same, and on */
    for (int round = 0; round < 2; ++round) {
        uint64_t used = s.used;
        ai_img_close(&s);
        if (round) {
            snprintf(path, sizeof path, "%s/days", root);
            unlink(path);
        }
        CHECK(ai_img_open(&s, root, err, sizeof err) == 0 && s.used == used && s.days[0].n == (uint32_t)seq,
              "counted again: %llu bytes (%llu)", (unsigned long long)s.used, (unsigned long long)used);
        s.pack_max = 50000;
        for (int e = seq + 11; seq < e; ++seq) RING_PUT(d2, seq);
        k = ring_kept(root, 20261222, sizeof full, sizeof crop);
        CHECK(!bad && !over && k >= 6 && k <= 8, "after a restart: the last %d of %d (%s)", k, seq, err);
    }
    /* Every pack gone, then a restart: a gone one's number is not taken,
     * or its lines would show the new pictures. */
    ai_img_close(&s);
    for (int i = 0; i < 200; ++i) {
        snprintf(path, sizeof path, i ? "%s/2026/12/22/pics.%d" : "%s/2026/12/22/pics", root, i);
        unlink(path);
    }
    CHECK(ai_img_open(&s, root, err, sizeof err) == 0, "open: %s", err);
    s.pack_max = 50000;
    RING_PUT(d2, seq);
    k = ring_kept(root, 20261222, sizeof full, sizeof crop);
    CHECK(!bad && k == 1, "only the new one has pictures: %d", k);
#undef RING_PUT
    ai_img_close(&s);
    rm_rf(root);

    /* What they may take of a disk: beside the reserve (2 %), half of it
     * where the filesystem holds back as much itself. */
    uint64_t gb = 1ull << 30, h = 16ull << 20;
    CHECK(ai_img_room(1000 * gb, 30 * gb, 30 * gb) == 10 * gb - h && ai_img_room(1000 * gb, 20 * gb, 20 * gb) == 0,
          "the room beside the reserve");
    CHECK(ai_img_room(1000 * gb, 70 * gb, 20 * gb) == 10 * gb - h && ai_img_room(1000 * gb, 25 * gb, 20 * gb) == 0 &&
              ai_img_room(1000 * gb, 60 * gb, 10 * gb) == 0,
          "... and where 5 %% is held back for root");
}

/* A pool made beside the images' share leaves it free; one made before
 * is not made smaller. */
static void test_pool_images_share(void)
{
    char a[600], b[600];
    snprintf(a, sizeof a, "%s/share-a", g_work);
    snprintf(b, sizeof b, "%s/share-b", g_work);
    rm_rf(a);
    rm_rf(b);
    mkdir(a, 0755);
    struct statvfs fs;
    char *cap = getenv("VIGIL_REC_POOL_MB_MAX") ? strdup(getenv("VIGIL_REC_POOL_MB_MAX")) : NULL;
    unsetenv("VIGIL_REC_POOL_MB_MAX");
    uint64_t total = statvfs(a, &fs) == 0 ? (uint64_t)fs.f_blocks * fs.f_frsize : 0;
    uint64_t avail = (uint64_t)fs.f_bavail * fs.f_frsize;
    if (!total || avail < total / 10 + rec_pool_reserve(total) + (4ull << 30)) {
        printf("test_pool_images_share: skipped, too little room on the work directory's disk\n");
    } else {
        rec_pool_t p;
        rec_pool_init(&p);
        rec_pool_cfg_t cfg;
        uint32_t want0 = 0, want5 = 0;
        /* A pool's size follows the disk's free space, which other tests
         * on the same disk change (parallel ctest: hundreds of MiB between
         * the two mounts). Measured again until the free space held still
         * across both, for a chunk's worth. */
        for (int tries = 0; tries < 20; ++tries) {
            struct statvfs f0, f1;
            if (tries) {
                rm_rf(a);
                mkdir(a, 0755);
            }
            statvfs(a, &f0);
            cfg = pool_cfg(a, 64, 0);
            CHECK(rec_pool_mount(&p, &cfg, (time_t)(T0 / 1000000)) == 0, "a pool, no share: %s", p.why);
            want0 = p.want;
            rec_pool_unmount(&p);
            rm_rf(b);
            cfg = pool_cfg(b, 64, 0);
            cfg.images_pct = 5;
            CHECK(rec_pool_mount(&p, &cfg, (time_t)(T0 / 1000000)) == 0, "a pool beside a 5 %% share: %s", p.why);
            want5 = p.want;
            rec_pool_unmount(&p);
            statvfs(a, &f1);
            uint64_t x0 = (uint64_t)f0.f_bavail * f0.f_frsize, x1 = (uint64_t)f1.f_bavail * f1.f_frsize;
            if ((x0 > x1 ? x0 - x1 : x1 - x0) < (32u << 20)) break;
            usleep(200 * 1000);
        }
        long d = (long)want0 - (long)want5, expect = (long)(total / 100 * 5 / (64u << 20));
        CHECK(d >= expect - 1 && d <= expect + 1, "the share's chunks left out: %ld (%ld expected; %u, %u)", d, expect,
              want0, want5);
        /* The first pool again with the share: it keeps its size. */
        cfg = pool_cfg(a, 64, 0);
        cfg.images_pct = 5;
        CHECK(rec_pool_mount(&p, &cfg, (time_t)(T0 / 1000000)) == 0 && p.want == want0,
              "a pool made before the share is not made smaller: %u (%u)", p.want, want0);
        uint64_t sh = 0, lim = ai_img_limit(a, 5, 0, &sh);
        CHECK(sh == total / 100 * 5 && lim <= sh, "the share's limit: %llu of %llu", (unsigned long long)lim,
              (unsigned long long)sh);
        CHECK(ai_img_limit(a, 0, 0, &sh) == 0 && sh == 0, "no share at 0 %%");
        rec_pool_unmount(&p);
        rec_pool_free(&p);
    }
    if (cap) setenv("VIGIL_REC_POOL_MB_MAX", cap, 1);
    free(cap);
    rm_rf(a);
    rm_rf(b);
}

int main(int argc, char **argv)
{
    g_data = argc > 1 ? argv[1] : "tests/data";
    snprintf(g_work, sizeof g_work, "%s", argc > 2 ? argv[2] : "/tmp/vigil-test-rec");
    int all = getenv("REC_CUT_ALL") != NULL;
    mkdir(g_work, 0755);
    clip_load(&g_h264, "testsrc_640x360.h264", VG_CODEC_H264);
    clip_load(&g_h265, "testsrc_640x360.h265", VG_CODEC_H265);
    CHECK(g_h264.n >= 100 && g_h264.au[0].key && g_h265.n >= 100, "clips: %d and %d AUs", g_h264.n, g_h265.n);
    if (argc > 4 && !strcmp(argv[3], "--bench")) return bench(g_work, atoi(argv[4]));
    test_records();
    test_mp4();
    test_mp4_audio();
    test_pool_basic();
    test_blk_writes();
    test_ai_events();
    test_ai_events_long();
    test_plates_store();
    test_images_store();
    test_images_ring();
    test_images_files();
    test_pool_images_share();
    test_pool_target_size();
    test_ring();
    test_segments_pool();
    test_quota_shared();
    test_lapse_sets();
    test_sub_streams();
    test_rebuild();
    test_bframes();
    test_even_times();
    test_send_keys();
    test_export_day();
    test_pool_audio();
    test_pre_buffer();
    test_post();
    test_sched_rows();
    test_prepost_run(0);
    test_prepost_run(1);
    test_segments_store();
    test_query_speed();
    test_pages_whole();
    test_power_cut(all);
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
