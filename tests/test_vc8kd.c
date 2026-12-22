/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_vc8kd.c — the XM8536D decoder's H.265 register images
 * (src/platform/xiongmai/vc8kd_h265.c, fed by src/core/h265_hdr.c) against
 * those of a decoder that works on an NBD88X09S-KL: six pictures, IDR then
 * P with up to three references, at the coded size and scaled down by the
 * post-processor (tests/vc8kd_vectors.h). With vigil's slots on that
 * decoder's buffers, every register it writes must be the same, and vigil
 * must write nothing else. */
#include <stdio.h>
#include <string.h>

#include "h264_hdr.h"
#include "h265_hdr.h"
#include "vc8kd.h"
#include "vc8kd_h264.h"
#include "vc8kd_h265.h"
#include "vc8kd_regs.h"
#include "h264_vectors.h"
#include "vc8kd_vectors.h"

static int g_fail, g_checks;
#define CHECK(c, ...) do { ++g_checks; if (!(c)) { ++g_fail; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                           printf(__VA_ARGS__); printf("\n"); } } while (0)

/* The recording decoder's buffers: frame buffers (luma, chroma at +w*h,
 * motion vectors at +1.5*w*h, the compression tables after them), the
 * post-processor's outputs, the tile table, the stream. */
static const uint32_t k_frame[5] = { 0x89efa000, 0x89fab000, 0x8a05c000, 0x8a10d000, 0x8a1be000 };
static const uint32_t k_out[5] = { 0x89f55000, 0x8a006000, 0x8a0b7000, 0x8a168000, 0x8a219000 };
#define TILES  0x89cf5000u
#define STREAM 0x89cf9000u
#define STREAM_BUF 2097152u

static void feed(h265_ctx_t *c, const uint8_t *buf, size_t len, int *pic)
{
    size_t i = 0;
    while (i + 3 <= len) {
        while (i + 3 <= len && !(buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1)) ++i;
        if (i + 3 > len) break;
        i += 3;
        size_t j = i;
        while (j + 3 <= len && !(buf[j] == 0 && buf[j + 1] == 0 && (buf[j + 2] == 1 || buf[j + 2] == 0))) ++j;
        if (j + 3 > len) j = len;
        int rc = h265_nal(c, buf + i, j - i);
        if (rc == H265_PICTURE) *pic = 1;
        CHECK(rc >= 0, "NAL unit refused: %d", rc);
        i = j;
    }
}

static void run(const vc_run_t *rec)
{
    static h265_ctx_t c;
    int pic = 0;
    h265_init(&c, 5);
    feed(&c, k_vc_ps, sizeof k_vc_ps, &pic);
    vc8kd_slot_t slot[5];
    for (int i = 0; i < 5; ++i)
        slot[i] = (vc8kd_slot_t){ k_frame[i], k_frame[i] + 230400, k_frame[i] + 345600, k_frame[i] + 0x58200,
                                  k_frame[i] + 0x59010 };
    for (int r = 0; r < 6; ++r) {
        pic = 0;
        feed(&c, k_vc_au[r], k_vc_au_len[r], &pic);
        CHECK(pic, "%ux%u run %d: no picture", rec->w, rec->h, r + 1);
        if (!pic) return;
        int32_t poc[5];
        for (int k = 0; k < 5; ++k) poc[k] = c.dpb.slot[k].poc;
        uint32_t regs[VC8KD_REGS];
        static uint8_t tab[VC8KD_TAB_SIZE];
        vc8kd_h265_in_t in = { .pic = &c.pic, .slot = slot, .slot_poc = poc, .cur = (unsigned)c.dpb.cur,
                               .strm = STREAM, .strm_len = k_vc_au_len[r], .strm_buf = STREAM_BUF };
        in.out.y = k_out[c.dpb.cur];
        in.out.c = k_out[c.dpb.cur] + rec->w * rec->h;
        in.out.stride = rec->w;
        in.out.w = rec->w;
        in.out.h = rec->h;
        CHECK(vc8kd_h265_regs(regs, &in, tab, TILES) == 0, "run %d: registers", r + 1);
        uint8_t theirs[VC8KD_REGS] = { 0 };
        for (unsigned k = 0; k < rec->n[r]; ++k) {
            const vc_reg_t *w = &rec->regs[r][k];
            theirs[w->reg] = 1;
            CHECK(regs[w->reg] == w->v, "%ux%u run %d swreg%u: 0x%08x, the board's decoder 0x%08x", rec->w, rec->h,
                  r + 1, w->reg, regs[w->reg], w->v);
        }
        for (unsigned k = 0; k < VC8KD_REGS; ++k)
            CHECK(theirs[k] || !regs[k], "%ux%u run %d swreg%u: 0x%08x, which the board's decoder leaves",
                  rec->w, rec->h, r + 1, k, regs[k]);
        h265_done(&c, 1);
        while (h265_output(&c, 0) >= 0) {}
    }
}

/* The post-processor's fields alone, at the ratios of the second set of
 * records (1.1 to 2.7, per axis), against what the board's decoder wrote. */
static void pp(void)
{
    for (unsigned i = 0; i < sizeof k_vc_pp / sizeof k_vc_pp[0]; ++i) {
        const vc_pp_t *c = &k_vc_pp[i];
        uint32_t r[VC8KD_REGS];
        memset(r, 0, sizeof r);
        vc8kd_pp(r, c->vw, c->vh, 0, 0, c->ow, c->oh);
        static const unsigned reg[5] = { 322, 324, 330, 331, 332 };
        const uint32_t want[5] = { c->r322, c->r324, c->r330, c->r331, c->r332 };
        for (int k = 0; k < 5; ++k)
            CHECK(r[reg[k]] == want[k], "%ux%u into %ux%u swreg%u: 0x%08x, the board's decoder 0x%08x", c->vw,
                  c->vh, c->ow, c->oh, reg[k], r[reg[k]], want[k]);
    }
}

/* The XM8536E's post-processor (swreg384 on): the stock application's
 * unscaled boot logo (800x600, seen in qemu-bench), and a sub-stream
 * scaled into a 2x2 tile as it decoded on an NBD88X16S-KL-V3. */
static void pp384(void)
{
    static const struct {
        unsigned vw, vh, cx, cy, ow, oh;
        uint32_t r353, r384, r391, r392, r393, r394, r395, r397, r398, r399, r400;
    } k[] = {
        { 800, 600, 0, 0, 800, 600, 1, 0, 0x03200320, 0, 0x0190012c, 0x101, 0x03200258, 0x05000000, 0x05000000, 0,
          0 },
        { 704, 576, 0, 0, 640, 360, 1, 0, 0x02800280, 0, 0x01600120, 0, 0x02800168, 0x5501199a, 0x0501999a,
          0x1199a, 0x1999a },
    };
    for (unsigned i = 0; i < sizeof k / sizeof k[0]; ++i) {
        uint32_t r[VC8KD_REGS];
        memset(r, 0, sizeof r);
        vc8kd_pp384(r, k[i].vw, k[i].vh, k[i].cx, k[i].cy, k[i].ow, k[i].oh, 0x8d000000, 0x8d075300, k[i].ow);
        static const unsigned reg[] = { 353, 384, 386, 388, 391, 392, 393, 394, 395, 397, 398, 399, 400 };
        const uint32_t want[] = { k[i].r353, k[i].r384, 0x8d000000, 0x8d075300, k[i].r391, k[i].r392, k[i].r393,
                                  k[i].r394, k[i].r395, k[i].r397, k[i].r398, k[i].r399, k[i].r400 };
        for (unsigned j = 0; j < sizeof reg / sizeof reg[0]; ++j)
            CHECK(r[reg[j]] == want[j], "%ux%u into %ux%u swreg%u: 0x%08x, want 0x%08x", k[i].vw, k[i].vh, k[i].ow,
                  k[i].oh, reg[j], r[reg[j]], want[j]);
    }
}

static uint32_t fld(const uint32_t *r, unsigned reg, unsigned lsb, unsigned width)
{
    return width >= 32 ? r[reg] : r[reg] >> lsb & ((1u << width) - 1);
}
#define GET(r, f) fld((r), f)

/* H.264: on the XM8536E's core the reference registers are entries of a
 * list (the P list's order), not DPB slots; with slots it predicted from
 * the wrong pictures. Every P picture of main_p (three references). */
static void h264_entries(void)
{
    static h264_ctx_t c;
    h264_init(&c, 5);
    vc8kd_h264_slot_t slot[5], off;
    uint32_t sz = vc8kd_h264_slot_size(4, 3, &off);
    for (unsigned i = 0; i < 5; ++i) {
        uint32_t at = 0x80000000u + i * sz;
        slot[i] = (vc8kd_h264_slot_t){ at, at + off.c, at + off.mv, at + off.sync };
    }
    static uint8_t tab[VC8KD_H264_TAB_SIZE];
    vc8kd_h264_tab_init(tab);
    size_t i = 0, len = sizeof h264v_main_p;
    const uint8_t *buf = h264v_main_p;
    unsigned pics = 0;
    while (i + 3 <= len) {
        while (i + 3 <= len && !(buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1)) ++i;
        if (i + 3 > len) break;
        i += 3;
        size_t j = i;
        while (j + 3 <= len && !(buf[j] == 0 && buf[j + 1] == 0 && (buf[j + 2] == 1 || buf[j + 2] == 0))) ++j;
        if (j + 3 > len) j = len;
        if (h264_nal(&c, buf + i, j - i) == H264_PICTURE) {
            uint32_t r[VC8KD_REGS];
            vc8kd_h264_in_t in = { .pic = &c.pic, .dpb = &c.dpb, .slot = slot, .strm = 0x90000010u, .strm_len = 100 };
            CHECK(vc8kd_h264_regs(r, &in, tab, 0x88000000u) == 0, "main_p %u: registers", pics);
            CHECK(GET(r, VF_DEC_MODE) == 15 && GET(r, VF_DEC_TAB_SWAP) == 3, "main_p %u: mode 15, swap 3", pics);
            unsigned n = c.pic.n_list_p;
            uint32_t valid = GET(r, VF_REFER_VALID_E);
            CHECK(valid == (n ? ~0u << (32 - n) : 0), "main_p %u: %u references, valid 0x%08x", pics, n, valid);
            CHECK(GET(r, VF_REFER0_YBASE_LSB) == (n ? slot[c.pic.list_p[0]].y : slot[c.dpb.cur].y) &&
                      GET(r, VF_PINIT_RLIST_F0) == 0 && GET(r, VF_PINIT_RLIST_F1) == 1,
                  "main_p %u: entry 0 is the P list's first", pics);
            if (n > 1)
                CHECK(GET(r, VF_REFER1_YBASE_LSB) == slot[c.pic.list_p[1]].y &&
                          GET(r, VF_REFER1_NBR) == c.dpb.slot[c.pic.list_p[1]].frame_num,
                      "main_p %u: entry 1", pics);
            CHECK(GET(r, VF_DEC_OUT_YBASE_LSB) == slot[c.dpb.cur].y && GET(r, VF_QTABLE_BASE_LSB) == 0x88000000u,
                  "main_p %u: output, table", pics);
            ++pics;
            h264_done(&c, 1);
            while (h264_output(&c, 0) >= 0) {}
        }
        i = j;
    }
    CHECK(pics == sizeof h264v_main_p_pics / sizeof h264v_main_p_pics[0], "main_p: %u pictures", pics);
    /* the CABAC table's first contexts (Table 9-12: ctxIdx 0 m 20 n -15, ctxIdx 1 m 2 n 54) */
    CHECK(((uint32_t *)(void *)tab)[0] == 0x14f10236u, "CABAC table: 0x%08x", ((uint32_t *)(void *)tab)[0]);
}


/* A picture coded taller than it is shown: 64x60 coded as 64x64 with the
 * bottom 4 rows in the conformance window (x265, x264; a grey picture).
 * The XM8536D's post-processor takes the chroma after as many luma rows
 * as its input height, so it is given the coded height: with the window's
 * 60 it read luma rows 60..63 as chroma (a green bar on a board, 640x360
 * coded as 640x368). */
static const uint8_t k_crop_h265[] = {
    0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0c, 0x01, 0xff, 0xff, 0x04, 0x08, 0x00, 0x00, 0x03, 0x00,
    0x9f, 0xa8, 0x00, 0x00, 0x03, 0x00, 0x00, 0x1e, 0xba, 0x02, 0x40, 0x00, 0x00, 0x00, 0x01, 0x42,
    0x01, 0x01, 0x04, 0x08, 0x00, 0x00, 0x03, 0x00, 0x9f, 0xa8, 0x00, 0x00, 0x03, 0x00, 0x00, 0x1e,
    0xa0, 0x20, 0x81, 0x07, 0xde, 0x5b, 0xaa, 0xbc, 0xaf, 0x01, 0x68, 0x08, 0x00, 0x00, 0x03, 0x00,
    0x08, 0x00, 0x00, 0x03, 0x00, 0x08, 0x40, 0x00, 0x00, 0x00, 0x01, 0x44, 0x01, 0xc1, 0x73, 0xc1,
    0x89, 0x00, 0x00, 0x01, 0x28, 0x01, 0xaf, 0x72, 0x11, 0xd1, 0x20, 0xf8, 0x5d, 0xf7, 0xd7, 0x3e,
    0xd4, 0xd9, 0x68, 0xa5, 0x4d, 0x30, 0x31, 0xe4, 0x98, 0x2f, 0xfc, 0xc3, 0x40, 0x8c, 0x37, 0xd3,
    0x46,
};

static const uint8_t k_crop_h264[] = {
    0x00, 0x00, 0x00, 0x01, 0x67, 0x4d, 0x40, 0x0a, 0xec, 0xa2, 0x13, 0xf7, 0x80, 0x88, 0x00, 0x00,
    0x03, 0x00, 0x08, 0x00, 0x00, 0x03, 0x00, 0x10, 0x78, 0x91, 0x2c, 0xb0, 0x00, 0x00, 0x00, 0x01,
    0x68, 0xeb, 0xe3, 0xcb, 0x20, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x00, 0x15, 0xff, 0xfe, 0xf7,
    0xc9, 0xef, 0xc0, 0x9f, 0xd2, 0xad, 0x6f, 0xe4, 0xf3, 0xd2, 0x3e, 0x1e, 0xf1, 0x94, 0x03, 0xeb,
    0x06, 0x6a, 0xfa, 0xf6, 0xd2, 0x1f, 0xfe, 0xcd,
};

static void crop_bottom(void)
{
    static h265_ctx_t c5;
    int pic = 0;
    h265_init(&c5, 5);
    feed(&c5, k_crop_h265, sizeof k_crop_h265, &pic);
    CHECK(pic, "crop H.265: no picture");
    if (pic) {
        vc8kd_slot_t slot[5];
        int32_t poc[5] = { 0 };
        for (int i = 0; i < 5; ++i)
            slot[i] = (vc8kd_slot_t){ k_frame[i], k_frame[i] + 8192, k_frame[i] + 12288, k_frame[i] + 16384,
                                      k_frame[i] + 20480 };
        uint32_t r[VC8KD_REGS];
        static uint8_t tab[VC8KD_TAB_SIZE];
        vc8kd_h265_in_t in = { .pic = &c5.pic, .slot = slot, .slot_poc = poc, .cur = (unsigned)c5.dpb.cur,
                               .strm = STREAM, .strm_len = sizeof k_crop_h265, .strm_buf = STREAM_BUF };
        in.out.y = k_out[0];
        in.out.c = k_out[0] + 64 * 60;
        in.out.stride = 64;
        in.out.w = 64;
        in.out.h = 60;
        CHECK(vc8kd_h265_regs(r, &in, tab, TILES) == 0, "crop H.265: registers");
        CHECK(c5.pic.sps->height == 64 && c5.pic.sps->conf_bottom == 4, "crop H.265: coded %u, window bottom %u",
              c5.pic.sps->height, c5.pic.sps->conf_bottom);
        CHECK(GET(r, VF_PP_IN_HEIGHT_U) == 64 / 2 && GET(r, VF_PP_OUT_HEIGHT_U) == 60,
              "crop H.265: post-processor in %u (pairs), out %u", GET(r, VF_PP_IN_HEIGHT_U), GET(r, VF_PP_OUT_HEIGHT_U));
        h265_done(&c5, 1);
    }

    static h264_ctx_t c4;
    h264_init(&c4, 5);
    vc8kd_h264_slot_t s4[5], off;
    uint32_t sz = vc8kd_h264_slot_size(4, 4, &off);
    for (unsigned i = 0; i < 5; ++i) {
        uint32_t at = 0x80000000u + i * sz;
        s4[i] = (vc8kd_h264_slot_t){ at, at + off.c, at + off.mv, at + off.sync };
    }
    static uint8_t tab4[VC8KD_H264_TAB_SIZE];
    vc8kd_h264_tab_init(tab4);
    size_t i = 0, len = sizeof k_crop_h264;
    const uint8_t *buf = k_crop_h264;
    unsigned pics = 0;
    while (i + 3 <= len) {
        while (i + 3 <= len && !(buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1)) ++i;
        if (i + 3 > len) break;
        i += 3;
        size_t j = i;
        while (j + 3 <= len && !(buf[j] == 0 && buf[j + 1] == 0 && (buf[j + 2] == 1 || buf[j + 2] == 0))) ++j;
        if (j + 3 > len) j = len;
        if (h264_nal(&c4, buf + i, j - i) == H264_PICTURE) {
            uint32_t r[VC8KD_REGS];
            vc8kd_h264_in_t in = { .pic = &c4.pic, .dpb = &c4.dpb, .slot = s4, .strm = 0x90000010u,
                                   .strm_len = (uint32_t)len };
            in.out.y = k_out[0];
            in.out.c = k_out[0] + 64 * 60;
            in.out.stride = 64;
            in.out.w = 64;
            in.out.h = 60;
            CHECK(vc8kd_h264_regs(r, &in, tab4, 0x88000000u) == 0, "crop H.264: registers");
            CHECK(GET(r, VF_PP_IN_HEIGHT_U) == 64 / 2 && GET(r, VF_PP_OUT_HEIGHT_U) == 60,
                  "crop H.264: post-processor in %u (pairs), out %u", GET(r, VF_PP_IN_HEIGHT_U),
                  GET(r, VF_PP_OUT_HEIGHT_U));
            ++pics;
            h264_done(&c4, 1);
        }
        i = j;
    }
    CHECK(pics == 1, "crop H.264: %u pictures", pics);
}

int main(void)
{
    h264_entries();
    run(&k_vc_640x360);
    run(&k_vc_320x180);
    pp();
    pp384();
    crop_bottom();
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail != 0;
}
