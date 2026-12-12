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

#include "h265_hdr.h"
#include "vc8kd.h"
#include "vc8kd_h265.h"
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

int main(void)
{
    run(&k_vc_640x360);
    run(&k_vc_320x180);
    pp();
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail != 0;
}
