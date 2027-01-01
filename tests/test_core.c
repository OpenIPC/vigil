/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_core.c — unit tests for the hardware-free core. */
#define _DEFAULT_SOURCE
#include <dirent.h>
#include <errno.h>
#include <stddef.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdarg.h>
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>

#include <pthread.h>

#include <mbedtls/rsa.h>
#include <mbedtls/version.h>

#include "view_tiles.h"
#include "activity.h"
#include "ai_events.h"
#include "ai_img.h"
#include "dahua_proto.h"
#include "det_box.h"
#include "hik_proto.h"
#include "rec_fmt.h"
#include "ai_push.h"
#include "cam_url.h"
#include "alarm.h"
#include "analog.h"
#include "aspect.h"
#include "autoreboot.h"
#include "health.h"
#include "h264_hdr.h"
#include "h265_hdr.h"
#include "au_norm.h"
#include "au_blk.h"
#include "gop_cache.h"
#include "cam_events.h"
#include "channel.h"
#include "cJSON.h"
#include "config.h"
#include "events.h"
#include "hal.h"
#include "hal_capture.h"
#include "key_req.h"
#include "hal_decoder.h"
#include "hal_display.h"
#include "disc_proto.h"
#include "detect.h"
#include "cam_io.h"
#include "ptz.h"
#include "live_order.h"
#include "mp4.h"
#include "link_stats.h"
#include "net.h"
#include "netip_ctl.h"
#include "md5.h"
#include "netip_crypt.h"
#include "netip_proto.h"
#include "overscan.h"
#include "picture.h"
#include "plate.h"
#include "yolo.h"
#include "yunet.h"
#include "yunet_vectors.h"
#include "samples.h"
#include "plate_majestic.h"
#include "plate_onvif.h"
#include "vg_qos.h"
#include "zip_out.h"
#include "rec_depth.h"
#include "rec_place.h"
#include "rec_sched.h"
#include "rec_store.h"
#include "recdet.h"
#include "loiter.h"
#include "day_sum.h"
#include "face_emb.h"
#include "secret.h"
#include "sha1.h"
#include "tar.h"
#include "vg_mem.h"
#include "vg_random.h"
#include "rtp_depay.h"
#include "aac_enc.h"
#include "audio_fmt.h"
#include "rtmp_proto.h"
#include "source.h"
#include "sstar_geom.h"
#include "hi_mmz.h"
#include "hi_pic.h"
#include "sp420.h"
#include "pic_room.h"
#include "px_scale.h"
#include "nvt_gs.h"
#include "view_mem.h"
#include "mem_budget.h"
#include "rtsp_client.h"
#include "qr.h"
#include "schema.h"
#include "schema_yaml.h"
#include "seg_writer.h"
#include "link_late.h"
#include "lldp.h"
#include "hook_tmpl.h"
#include "snap_cam.h"
#include "snap_store.h"
#include "sps.h"
#include "stream_tap.h"
#include "test_fs.h"

static int g_fail, g_checks;
#define CHECK(cond, ...) do { ++g_checks; if (!(cond)) { ++g_fail; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static const char *g_data;

static uint8_t *load(const char *name, size_t *len)
{
    char path[512];
    snprintf(path, sizeof path, "%s/%s", g_data, name);
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "cannot open %s\n", path); exit(1); }
    fseek(f, 0, SEEK_END);
    *len = (size_t)ftell(f);
    rewind(f);
    uint8_t *b = malloc(*len);
    if (fread(b, 1, *len, f) != *len) exit(1);
    fclose(f);
    return b;
}

static int nal_type(vg_codec_t c, const uint8_t *nal)
{
    return c == VG_CODEC_H264 ? nal[0] & 0x1f : (nal[0] >> 1) & 0x3f;
}

/* First NAL unit of `type` in an Annex-B buffer. */
static const uint8_t *find_nal(const uint8_t *b, size_t len, vg_codec_t c, int type, size_t *nl)
{
    size_t pos = 0;
    const uint8_t *n;
    while ((n = au_next_nal(b, len, &pos, nl)) != NULL)
        if (nal_type(c, n) == type) return n;
    return NULL;
}

/* ---- SPS ----------------------------------------------------------------- */

#include "test_models.c"

/* yolo.h: a strong cell's class and its DFL box; NMS within a class only;
 * a threshold that keeps nothing. Checked against nvtnpu-models' decode on
 * a real YOLOv8n output (an NT98332's) when written. */
static void test_yolo(void)
{
    enum { GW = 4, GH = 2, CELLS = GW * GH, NC = 3 };
    static int16_t box[64 * CELLS], cls[NC * CELLS];
    for (size_t i = 0; i < sizeof cls / sizeof cls[0]; ++i) cls[i] = -1000;  /* x 0.01: logit -10 */
    memset(box, 0, sizeof box);
    /* a side's distribution: bin `b` far above the rest, so its expectation is b */
    #define SIDE(cell, s, b) (box[((s) * 16 + (b)) * CELLS + (cell)] = 3000)    /* x 0.01: logit 30 */
    /* cell (1, 0): class 2, sides 1, 2, 3, 4 bins */
    cls[2 * CELLS + 1] = 300;                                   /* logit 3: 0.95 */
    SIDE(1, 0, 1); SIDE(1, 1, 2); SIDE(1, 2, 3); SIDE(1, 3, 4);
    /* cell (2, 0): the same class, overlapping the first a lot, weaker */
    cls[2 * CELLS + 2] = 200;                                   /* 0.88 */
    SIDE(2, 0, 2); SIDE(2, 1, 2); SIDE(2, 2, 2); SIDE(2, 3, 4);
    /* cell (2, 1): another class at the same place: kept */
    cls[0 * CELLS + 6] = 100;                                   /* 0.73 */
    SIDE(6, 0, 1); SIDE(6, 1, 1); SIDE(6, 2, 1); SIDE(6, 3, 1);
    #undef SIDE
    yolo_level_t lv = { box, cls, GW, GH, 0.01f, 0.01f };
    yolo_det_t d[8];
    /* input 32 x 16: stride 8 */
    int n = yolo_decode(&lv, 1, NC, 32, 16, 0.5f, 0.3f, d, 8);
    CHECK(n == 2, "yolo: %d detections, want 2 (the weaker overlap of class 2 suppressed)", n);
    if (n == 2) {
        /* cell (1, 0)'s centre (12, 4), sides 1, 2, 3, 4 strides of 8 */
        CHECK(d[0].cls == 2 && fabsf(d[0].score - 0.9526f) < 1e-3f, "yolo: first cls %d score %f", d[0].cls,
              (double)d[0].score);
        CHECK(fabsf(d[0].x1 - 4) < 0.01f && fabsf(d[0].y1 - 0) < 0.01f && fabsf(d[0].x2 - 32) < 0.01f &&
              fabsf(d[0].y2 - 16) < 0.01f, "yolo: box %.2f %.2f %.2f %.2f, want 4 0 32 16 (clipped)",
              (double)d[0].x1, (double)d[0].y1, (double)d[0].x2, (double)d[0].y2);
        CHECK(d[1].cls == 0, "yolo: the other class at the same place kept (cls %d)", d[1].cls);
        CHECK(fabsf(d[1].x1 - 12) < 0.01f && fabsf(d[1].y1 - 4) < 0.01f && fabsf(d[1].x2 - 28) < 0.01f &&
              fabsf(d[1].y2 - 16) < 0.01f, "yolo: second box %.2f %.2f %.2f %.2f", (double)d[1].x1,
              (double)d[1].y1, (double)d[1].x2, (double)d[1].y2);
    }
    CHECK(yolo_decode(&lv, 1, NC, 32, 16, 0.97f, 0.3f, d, 8) == 0, "yolo: nothing reaches 0.97");
    CHECK(yolo_decode(&lv, 1, NC, 32, 16, 0.5f, 0.3f, d, 1) == 1, "yolo: at most max");
    yolo_det_t a = { 0, 0, 10, 10, 1, 0 }, b = { 5, 0, 15, 10, 1, 0 };
    CHECK(fabsf(yolo_iou(&a, &b) - 1.f / 3) < 1e-4f, "yolo: iou %f", (double)yolo_iou(&a, &b));
}

/* yunet.h: the faces of real YuNet outputs (yunet_vectors.h: nvtnpu-models'
 * yunet-160x160 on coco128 person crops, through nvtc's simulator, which
 * the NT98332's engine equals byte for byte) are those of the reference
 * decode (nvtnpu-models' scripts/yunet_eval.py decode()), to a hundredth of
 * a pixel; and the head crop is yunet_crops.py's head_crop. */
static int yunet_vec(const yv_level_t *v, const float (*want)[15], int nwant, const char *what)
{
    yunet_level_t lv[3];
    for (int i = 0; i < 3; ++i)
        lv[i] = (yunet_level_t){ v[i].cls, v[i].obj, v[i].bbox, v[i].kps, v[i].gw, v[i].gh, v[i].stride,
                                 v[i].cls_s, v[i].obj_s, v[i].bbox_s, v[i].kps_s };
    yunet_face_t f[16];
    int n = yunet_decode(lv, 3, 0.5f, 0.3f, f, 16);
    CHECK(n == nwant, "yunet %s: %d faces, want %d", what, n, nwant);
    int bad = 0;
    for (int i = 0; i < n && i < nwant; ++i) {
        const float *w = want[i];
        float got[15] = { f[i].x1, f[i].y1, f[i].x2, f[i].y2, f[i].score };
        memcpy(got + 5, f[i].kp, sizeof f[i].kp);
        for (int k = 0; k < 15; ++k)
            if (fabsf(got[k] - w[k]) > (k == 4 ? 1e-4f : 0.01f)) {
                CHECK(0, "yunet %s: face %d value %d is %f, want %f", what, i, k, (double)got[k], (double)w[k]);
                ++bad;
                break;
            }
    }
    return n == nwant && !bad;
}

static void test_yunet(void)
{
    yunet_vec(c00308_2_lv, c00308_2_want, C00308_2_N, "308_2");
    yunet_vec(c00136_0_lv, c00136_0_want, C00136_0_N, "136_0 (no face)");
    yunet_level_t lv[3];
    for (int i = 0; i < 3; ++i) {
        const yv_level_t *v = &c00308_2_lv[i];
        lv[i] = (yunet_level_t){ v->cls, v->obj, v->bbox, v->kps, v->gw, v->gh, v->stride,
                                 v->cls_s, v->obj_s, v->bbox_s, v->kps_s };
    }
    yunet_face_t f[4];
    CHECK(yunet_decode(lv, 3, 0.5f, 0.3f, f, 2) == 2 && fabsf(f[0].score - c00308_2_want[0][4]) < 1e-4f,
          "yunet: at most max, the best first");
    CHECK(yunet_decode(lv, 3, 0.86f, 0.3f, f, 4) == 2, "yunet: two faces reach 0.86");
    CHECK(yunet_decode(lv, 3, 0.99f, 0.3f, f, 4) == 0, "yunet: none reaches 0.99");
    /* NMS off (1.0): every candidate over the threshold, more than with it */
    yunet_face_t g[64];
    CHECK(yunet_decode(lv, 3, 0.5f, 1.0f, g, 64) > C00308_2_N, "yunet: NMS leaves out overlapping candidates");
    static const struct { float x1, y1, x2, y2; int iw, ih, x, y, s; } H[] = {
        { 100, 50, 160, 250, 640, 384, 97, 47, 67 },
        { 0, 0, 40, 300, 640, 384, 0, 0, 100 },         /* a third of the height, at the left edge */
        { 600, 10, 640, 100, 640, 384, 600, 8, 40 },
        { 200, 100, 400, 140, 640, 384, 280, 98, 40 },  /* wider than tall: the height at most */
        { 10.5f, 20.25f, 51.5f, 140.75f, 640, 384, 10, 18, 41 },
        { 0, 0, 700, 500, 640, 384, 158, 0, 384 },      /* the picture's height at most */
        { 300, -5, 330, 90, 640, 360, 299, 0, 32 },
    };
    for (size_t i = 0; i < sizeof H / sizeof H[0]; ++i) {
        int x, y, s;
        yunet_head_crop(H[i].x1, H[i].y1, H[i].x2, H[i].y2, H[i].iw, H[i].ih, &x, &y, &s);
        CHECK(x == H[i].x && y == H[i].y && s == H[i].s, "yunet head crop %zu: %d %d %d, want %d %d %d", i, x, y,
              s, H[i].x, H[i].y, H[i].s);
    }
}

static void test_sps(void)
{
    static const struct { const char *file; vg_codec_t c; int sps; unsigned w, h, refs, sar_w, sar_h, reorder; } T[] = {
        /* x264 and x265 say 1:1 */
        { "testsrc_640x360.h264", VG_CODEC_H264, 7, 640, 360, 2, 1, 1, 0 },
        /* x265 ref=1 still signals a DPB of 3 (max_dec_pic_buffering_minus1 = 2) */
        { "testsrc_640x360.h265", VG_CODEC_H265, 33, 640, 360, 2, 1, 1, 0 },
        { "majestic_1080p.h265", VG_CODEC_H265, 33, 1920, 1080, 1, 0, 0, 0 },   /* no VUI SAR */
        /* anamorphic D1 and CIF: a 16:9 D1 (aspect_ratio_idc 4), a 4:3 CIF
         * in H.265 (idc 2) after scaling lists and predicted short-term
         * reference picture sets */
        { "testsrc_704x576_sar16x11.h264", VG_CODEC_H264, 7, 704, 576, 1, 16, 11, 0 },
        { "testsrc_352x288_sar12x11.h265", VG_CODEC_H265, 33, 352, 288, 3, 12, 11, 0 },
        /* square pixels, as many D1 cameras claim */
        { "testsrc_704x576.h264", VG_CODEC_H264, 7, 704, 576, 1, 1, 1, 0 },
    };
    for (size_t i = 0; i < sizeof T / sizeof T[0]; ++i) {
        size_t len, nl;
        uint8_t *b = load(T[i].file, &len);
        const uint8_t *sps = find_nal(b, len, T[i].c, T[i].sps, &nl);
        vg_stream_info_t si;
        CHECK(sps && sps_parse(T[i].c, sps, nl, &si) == 0, "%s: no SPS", T[i].file);
        CHECK(si.width == T[i].w && si.height == T[i].h && si.refs == T[i].refs,
              "%s: %ux%u refs %u", T[i].file, si.width, si.height, si.refs);
        CHECK(si.sar_w == T[i].sar_w && si.sar_h == T[i].sar_h, "%s: SAR %u:%u", T[i].file, si.sar_w, si.sar_h);
        CHECK(si.reorder == T[i].reorder, "%s: %u pictures reordered", T[i].file, si.reorder);
        /* a VUI cut short leaves the SAR unknown, never the size */
        vg_stream_info_t cut;
        CHECK(sps_parse(T[i].c, sps, nl - 2 > 12 ? 12 : nl - 2, &cut) < 0 ||
              (cut.width == T[i].w && cut.height == T[i].h), "%s: cut short", T[i].file);
        free(b);
    }
}

/* ---- H.265 stream side of a stateless decoder (h265_hdr.c) ------------------ */

#include "h265_vectors.h"

/* Feeds a whole Annex-B stream the way a platform would: each first slice
 * checked against the trace's values, decoded at once, pictures output as
 * h265_output() allows, then flushed. Returns the pictures seen. */
typedef struct {
    int32_t out[64];
    unsigned n_out, n_pic, n_skip;
    int errors;
} h265_run_t;

static void h265_check_pic(const char *name, unsigned i, const h265_ctx_t *c, const h265v_pic_t *e)
{
    const h265_pic_t *p = &c->pic;
    CHECK(p->nal_type == e->type && p->temporal_id == e->tid && p->slice_type == e->slice_type,
          "%s pic %u: type %u tid %u slice %u", name, i, p->nal_type, p->temporal_id, p->slice_type);
    CHECK(p->poc == e->poc, "%s pic %u: POC %d, want %d", name, i, p->poc, e->poc);
    CHECK(p->hdr_skip_bits == e->skip, "%s pic %u: hdr_skip_bits %u, want %u", name, i, p->hdr_skip_bits, e->skip);
    CHECK(p->st_rps_bits == e->st_bits, "%s pic %u: st_rps_bits %u, want %u", name, i, p->st_rps_bits, e->st_bits);
    CHECK(p->st.num_negative == e->n_s0 && p->st.num_positive == e->n_s1, "%s pic %u: RPS %u/%u",
          name, i, p->st.num_negative, p->st.num_positive);
    unsigned before = 0, after = 0, foll = 0;
    for (unsigned k = 0; k < e->n_s0 && k < 8; ++k) {
        CHECK(p->st.delta_poc_s0[k] == e->s0[k].delta && p->st.used_s0[k] == e->s0[k].used,
              "%s pic %u: s0[%u] %d", name, i, k, p->st.delta_poc_s0[k]);
        if (!e->s0[k].used) { ++foll; continue; }
        CHECK(before < p->n_st_before && c->dpb.slot[p->st_before[before]].poc == e->poc + e->s0[k].delta,
              "%s pic %u: StCurrBefore[%u]", name, i, before);
        ++before;
    }
    for (unsigned k = 0; k < e->n_s1 && k < 8; ++k) {
        CHECK(p->st.delta_poc_s1[k] == e->s1[k].delta && p->st.used_s1[k] == e->s1[k].used,
              "%s pic %u: s1[%u] %d", name, i, k, p->st.delta_poc_s1[k]);
        if (!e->s1[k].used) { ++foll; continue; }
        CHECK(after < p->n_st_after && c->dpb.slot[p->st_after[after]].poc == e->poc + e->s1[k].delta,
              "%s pic %u: StCurrAfter[%u]", name, i, after);
        ++after;
    }
    CHECK(p->n_st_before == before && p->n_st_after == after && p->n_foll == foll && p->n_lt_curr == 0,
          "%s pic %u: %u before, %u after, %u foll", name, i, p->n_st_before, p->n_st_after, p->n_foll);
    CHECK(c->dpb.cur >= 0 && c->dpb.slot[c->dpb.cur].poc == e->poc, "%s pic %u: current slot", name, i);
}

static void h265_drain(h265_ctx_t *c, h265_run_t *r, int flush)
{
    int s;
    while ((s = h265_output(c, flush)) >= 0)
        if (r->n_out < 64) r->out[r->n_out++] = c->dpb.slot[s].poc;
}

/* `pics`: expected per picture, NULL not to check; `from`: start at
 * the n-th VPS (a stream joined at a later IRAP). */
static h265_run_t h265_run(const char *name, const uint8_t *data, size_t len, const h265v_pic_t *pics,
                           unsigned n_pics, unsigned from)
{
    h265_ctx_t *c = malloc(sizeof *c);
    h265_run_t r;
    memset(&r, 0, sizeof r);
    h265_init(c, 6);
    size_t pos = 0, nl;
    const uint8_t *n;
    unsigned vps = 0, idx = 0;
    while ((n = au_next_nal(data, len, &pos, &nl)) != NULL) {
        int t = (n[0] >> 1) & 0x3f;
        if (t == 32) ++vps;
        if (vps <= from) {
            if (t < 32) ++idx;
            continue;
        }
        int rc = h265_nal(c, n, nl);
        if (rc < 0) ++r.errors;
        if (rc == H265_SKIP) { ++r.n_skip; ++idx; }
        if (rc != H265_PICTURE) continue;
        if (pics && idx < n_pics) h265_check_pic(name, idx, c, &pics[idx]);
        ++idx;
        ++r.n_pic;
        h265_done(c, 1);
        h265_drain(c, &r, 0);
    }
    h265_drain(c, &r, 1);
    free(c);
    return r;
}

/* ---- h264_hdr.c --------------------------------------------------------------- */

#include "h264_vectors.h"

/* Every picture of an x264 stream as trace_headers saw it: slice type,
 * frame_num, POC, the bit lengths the hardware skips; then each shown
 * once, in display order. */
/* A gap in frame_num (a picture dropped from the Baseline stream, which
 * has one reference and IDR, P, P, P, IDR, P): a loss without
 * gaps_in_frame_num_allowed (H264_E_NOREF, decoding waits for the IDR);
 * refused with it (H264_E_UNSUPPORTED: the platform says -2, the core
 * takes the camera's other stream) rather than frozen until each IDR. */
static void test_h264_frame_num_gap(void)
{
    h264_ctx_t *c = malloc(sizeof *c);
    for (int allowed = 0; c && allowed < 2; ++allowed) {
        h264_init(c, 8);
        size_t pos = 0, nl;
        const uint8_t *n;
        unsigned pics = 0;
        int got = 0;
        while ((n = au_next_nal(h264v_baseline, sizeof h264v_baseline, &pos, &nl)) != NULL) {
            unsigned t = n[0] & 0x1f;
            if (t == 1 || t == 5) {
                if (pics++ == 2) continue;          /* the third picture lost */
            }
            int rc = h264_nal(c, n, nl);
            if (t == 7) c->sps[0].gaps_in_frame_num_allowed = (unsigned)allowed;
            if (rc < 0 && !got) got = rc;
        }
        CHECK(got == (allowed ? H264_E_UNSUPPORTED : H264_E_NOREF),
              "h264 frame_num gap, gaps %s: %d", allowed ? "allowed" : "not allowed", got);
    }
    free(c);

    /* an access unit ending in a start code: the empty unit is skipped,
     * never handed out (the XM8536E's decoders read its first byte) */
    static const uint8_t tail[] = { 0, 0, 0, 1, 0x65, 0xaa, 0, 0, 1 }, two[] = { 0, 0, 1, 0, 0, 1, 0x41, 0x9a };
    size_t pos = 0, nl = 0;
    const uint8_t *n = au_next_nal(tail, sizeof tail, &pos, &nl);
    CHECK(n == tail + 4 && nl == 2 && !au_next_nal(tail, sizeof tail, &pos, &nl), "annex-b: a trailing start code");
    pos = 0;
    n = au_next_nal(two, sizeof two, &pos, &nl);
    CHECK(n == two + 6 && nl == 2 && !au_next_nal(two, sizeof two, &pos, &nl), "annex-b: two start codes in a row");
}

static void test_h264_streams(void)
{
    static const struct {
        const char *name;
        const uint8_t *data;
        size_t len;
        const h264v_pic_t *pics;
        unsigned n;
        unsigned reorder;           /* the stream's max_num_reorder_frames */
    } S[] = {
        { "main_p", h264v_main_p, sizeof h264v_main_p, h264v_main_p_pics,
          sizeof h264v_main_p_pics / sizeof h264v_main_p_pics[0], 0 },
        { "baseline", h264v_baseline, sizeof h264v_baseline, h264v_baseline_pics,
          sizeof h264v_baseline_pics / sizeof h264v_baseline_pics[0], 0 },
        { "high_b", h264v_high_b, sizeof h264v_high_b, h264v_high_b_pics,
          sizeof h264v_high_b_pics / sizeof h264v_high_b_pics[0], 2 },
    };
    h264_ctx_t *c = malloc(sizeof *c);
    for (size_t i = 0; i < sizeof S / sizeof S[0]; ++i) {
        h264_init(c, 8);
        size_t pos = 0, nl;
        const uint8_t *n;
        unsigned idx = 0, n_out = 0, errors = 0;
        int32_t out[64];
        while ((n = au_next_nal(S[i].data, S[i].len, &pos, &nl)) != NULL) {
            int rc = h264_nal(c, n, nl);
            if (rc < 0) ++errors;
            if (rc != H264_PICTURE) continue;
            const h264_pic_t *p = &c->pic;
            if (idx < S[i].n) {
                const h264v_pic_t *w = &S[i].pics[idx];
                CHECK(p->idr == (w->type == 5) && p->nal_ref_idc == w->ref && p->slice_type == w->slice_type &&
                          p->frame_num == w->frame_num,
                      "%s %u: idr %u ref %u type %u frame_num %u", S[i].name, idx, p->idr, p->nal_ref_idc,
                      p->slice_type, p->frame_num);
                CHECK(p->poc == w->poc, "%s %u: POC %d, the stream's %d", S[i].name, idx, (int)p->poc, (int)w->poc);
                CHECK(p->poc_bits == w->poc_bits && p->marking_bits == w->mark_bits,
                      "%s %u: POC fields %u bits, marking %u (the stream's %u, %u)", S[i].name, idx, p->poc_bits,
                      p->marking_bits, w->poc_bits, w->mark_bits);
                if (p->slice_type != 2) CHECK(p->n_list_p > 0, "%s %u: no references", S[i].name, idx);
            }
            ++idx;
            h264_done(c, 1);
            int sl;
            while ((sl = h264_output(c, 0)) >= 0)
                if (n_out < 64) out[n_out++] = c->dpb.slot[sl].poc_top;
        }
        int sl;
        while ((sl = h264_output(c, 1)) >= 0)
            if (n_out < 64) out[n_out++] = c->dpb.slot[sl].poc_top;
        CHECK(errors == 0 && idx == S[i].n, "%s: %u pictures, %d errors", S[i].name, idx, errors);
        CHECK(c->sps[0].max_num_reorder == S[i].reorder, "%s: reorder %u", S[i].name, c->sps[0].max_num_reorder);
        /* each shown once, in display order (the IDRs restart the POCs) */
        CHECK(n_out == S[i].n, "%s: %u output", S[i].name, n_out);
        for (unsigned k = 1; k < n_out; ++k)
            CHECK(out[k] > out[k - 1] || out[k] == 0, "%s: output %u is POC %d after %d", S[i].name, k, out[k],
                  out[k - 1]);
    }
    free(c);
}

static void test_h265_streams(void)
{
    static const struct {
        const char *name;
        const uint8_t *data;
        size_t len;
        const h265v_pic_t *pics;
        unsigned n;
    } S[] = {
        { "p_only", h265v_p_only, sizeof h265v_p_only, h265v_p_only_pics, 6 },
        { "open_gop", h265v_open_gop, sizeof h265v_open_gop, h265v_open_gop_pics, 20 },
        { "temporal", h265v_temporal, sizeof h265v_temporal, h265v_temporal_pics, 12 },
    };
    for (size_t i = 0; i < sizeof S / sizeof S[0]; ++i) {
        h265_run_t r = h265_run(S[i].name, S[i].data, S[i].len, S[i].pics, S[i].n, 0);
        CHECK(r.errors == 0 && r.n_skip == 0 && r.n_pic == S[i].n, "%s: %u pictures, %d errors, %u skipped",
              S[i].name, r.n_pic, r.errors, r.n_skip);
        /* every picture shown once, in display (POC) order */
        CHECK(r.n_out == S[i].n, "%s: %u output", S[i].name, r.n_out);
        for (unsigned k = 0; k < r.n_out; ++k)
            CHECK(r.out[k] == (int32_t)k, "%s: output %u is POC %d", S[i].name, k, r.out[k]);
    }

    /* The parameter sets as x265 wrote them (the trace's values). */
    h265_ctx_t *c = malloc(sizeof *c);
    h265_init(c, 6);
    size_t pos = 0, nl;
    const uint8_t *n;
    while ((n = au_next_nal(h265v_p_only, sizeof h265v_p_only, &pos, &nl)) != NULL)
        if (((n[0] >> 1) & 0x3f) >= 32) CHECK(h265_nal(c, n, nl) == H265_OK, "p_only: parameter set");
    const h265_sps_t *s = &c->sps[0];
    CHECK(s->valid && s->profile_idc == 1 && s->level_idc == 30 && s->chroma_format_idc == 1, "p_only: SPS");
    /* 62x50 is coded as 64x56 with a conformance window in chroma units */
    CHECK(s->width == 64 && s->height == 56 && s->conf_left == 0 && s->conf_right == 2 && s->conf_top == 0 &&
          s->conf_bottom == 6, "p_only: %ux%u, window %u %u", s->width, s->height, s->conf_right, s->conf_bottom);
    CHECK(s->bit_depth_luma == 8 && s->log2_max_poc_lsb == 8 && s->max_dec_pic_buffering == 3 &&
          s->max_num_reorder == 0 && s->max_latency_increase == 1, "p_only: DPB sizes");
    CHECK(s->log2_min_cb == 3 && s->log2_ctb == 5 && s->sao_enabled && !s->amp_enabled && !s->pcm_enabled &&
          s->temporal_mvp_enabled && s->strong_intra_smoothing_enabled, "p_only: tools");
    CHECK(c->pps[0].valid && c->pps[0].num_tile_columns == 1 && c->pps[0].column_width[0] == 2 &&
          c->pps[0].row_height[0] == 2, "p_only: PPS");

    /* Three sub-layers: the highest one's DPB sizes, after a VUI with HRD. */
    h265_init(c, 6);
    pos = 0;
    while ((n = au_next_nal(h265v_temporal, sizeof h265v_temporal, &pos, &nl)) != NULL)
        if (((n[0] >> 1) & 0x3f) >= 32) CHECK(h265_nal(c, n, nl) == H265_OK, "temporal: parameter set");
    CHECK(c->sps[0].valid && c->sps[0].max_dec_pic_buffering == 5 && c->sps[0].max_num_reorder == 2 &&
          c->sps[0].level_idc == 60 && c->sps[0].log2_ctb == 6, "temporal: SPS");

    /* Scaling lists: on with the default ones... */
    h265_init(c, 6);
    pos = 0;
    while ((n = au_next_nal(h265v_sl_default, sizeof h265v_sl_default, &pos, &nl)) != NULL)
        CHECK(h265_nal(c, n, nl) >= 0, "sl_default");
    s = &c->sps[0];
    CHECK(s->scaling_list_enabled && !s->sps_scaling_list_data_present && !c->pps[0].scaling_list_data_present,
          "sl_default: flags");
    /* Tables 7-5 and 7-6, in coded order: their last entries, and the
     * 32x32 DC */
    CHECK(s->scaling_list[0][4][15] == 16 && s->scaling_list[1][0][63] == 115 && s->scaling_list[1][3][63] == 91 &&
          s->scaling_list[3][0][10] == 17 && s->scaling_list[3][3][21] == 20 && s->scaling_dc[1][3] == 16,
          "sl_default: lists");
    /* ...and coded, some copied from another list or the default one */
    h265_init(c, 6);
    pos = 0;
    while ((n = au_next_nal(h265v_sl_custom, sizeof h265v_sl_custom, &pos, &nl)) != NULL)
        CHECK(h265_nal(c, n, nl) >= 0, "sl_custom");
    s = &c->sps[0];
    CHECK(s->scaling_list_enabled && s->sps_scaling_list_data_present, "sl_custom: flags");
    for (unsigned size = 0; size < 4; ++size)
        for (unsigned m = 0; m < 6; m += size == 3 ? 3 : 1) {
            unsigned cnt = size ? 64 : 16;
            CHECK(!memcmp(s->scaling_list[size][m], h265v_sl_custom_lists[size][m], cnt),
                  "sl_custom: list %u/%u", size, m);
            if (size >= 2)
                CHECK(s->scaling_dc[size - 2][m] == h265v_sl_custom_dc[size - 2][m], "sl_custom: DC %u/%u", size, m);
        }
    free(c);

    /* Joined at the second CRA: its RASL pictures refer to pictures never
     * seen and are skipped; the rest decode and show in order, the next
     * CRA's RASL pictures included. */
    h265_run_t r = h265_run("open_gop/cra", h265v_open_gop, sizeof h265v_open_gop, NULL, 0, 1);
    CHECK(r.errors == 0 && r.n_skip == 3 && r.n_pic == 12, "open_gop/cra: %u pictures, %u skipped, %d errors",
          r.n_pic, r.n_skip, r.errors);
    CHECK(r.n_out == 12 && r.out[0] == 8 && r.out[11] == 19, "open_gop/cra: output %u", r.n_out);
    for (unsigned k = 1; k < r.n_out; ++k) CHECK(r.out[k] == r.out[k - 1] + 1, "open_gop/cra: order at %u", k);
}

/* A small bit writer for hand-made parameter sets and slice headers:
 * what x265 never writes (tiles, long-term pictures, RPS sets in the SPS
 * predicted from each other). */
typedef struct { uint8_t b[512]; size_t bits; } h265_bw_t;

static void bw_u(h265_bw_t *w, unsigned n, uint32_t v)
{
    while (n--) {
        if (w->bits / 8 < sizeof w->b && ((v >> n) & 1)) w->b[w->bits / 8] |= (uint8_t)(0x80 >> (w->bits & 7));
        ++w->bits;
    }
}

static void bw_ue(h265_bw_t *w, uint32_t v)
{
    unsigned len = 0;
    while ((v + 1) >> (len + 1)) ++len;
    bw_u(w, len, 0);
    bw_u(w, len + 1, v + 1);
}

static void bw_se(h265_bw_t *w, int32_t v) { bw_ue(w, v > 0 ? 2 * (uint32_t)v - 1 : 2 * (uint32_t)-v); }

static void bw_start(h265_bw_t *w, unsigned type)
{
    memset(w, 0, sizeof *w);
    bw_u(w, 16, type << 9 | 1);
}

/* rbsp_trailing_bits(), then emulation prevention bytes put in */
static size_t bw_nal(h265_bw_t *w, uint8_t *out, size_t cap)
{
    bw_u(w, 1, 1);
    while (w->bits & 7) bw_u(w, 1, 0);
    size_t n = 0, zeros = 0;
    for (size_t i = 0; i < w->bits / 8 && n + 2 < cap; ++i) {
        if (zeros >= 2 && w->b[i] <= 3) { out[n++] = 3; zeros = 0; }
        zeros = w->b[i] ? 0 : zeros + 1;
        out[n++] = w->b[i];
    }
    return n;
}

static int bw_feed(h265_ctx_t *c, h265_bw_t *w)
{
    uint8_t nal[600];
    size_t n = bw_nal(w, nal, sizeof nal);
    return h265_nal(c, nal, n);
}

/* An SPS: 64x64, CTB 16 (4x4 CTBs), 8-bit POC LSB, SAO and TMVP on, three
 * RPS sets (the second predicted from the first), two long-term
 * pictures; `sps_id` and `chroma` for the out-of-range cases. */
static void bw_sps(h265_bw_t *w, unsigned sps_id, unsigned chroma, unsigned ext)
{
    bw_start(w, 33);
    bw_u(w, 4, 0);                  /* vps id */
    bw_u(w, 3, 0);                  /* max_sub_layers_minus1 */
    bw_u(w, 1, 1);
    bw_u(w, 8, 1);                  /* profile space, tier, Main */
    bw_u(w, 32, 0x60000000);
    bw_u(w, 16, 0);
    bw_u(w, 32, 0);
    bw_u(w, 8, 93);
    bw_ue(w, sps_id);
    bw_ue(w, chroma);
    if (chroma == 3) bw_u(w, 1, 0);
    bw_ue(w, 64);
    bw_ue(w, 64);
    bw_u(w, 1, 0);                  /* conformance window */
    bw_ue(w, 0);
    bw_ue(w, 0);
    bw_ue(w, 4);                    /* log2_max_pic_order_cnt_lsb_minus4 */
    bw_u(w, 1, 1);
    bw_ue(w, 4);                    /* max_dec_pic_buffering_minus1 */
    bw_ue(w, 0);
    bw_ue(w, 0);
    bw_ue(w, 0);                    /* min CB 8 */
    bw_ue(w, 1);                    /* CTB 16 */
    bw_ue(w, 0);                    /* min TB 4 */
    bw_ue(w, 2);                    /* max TB 16 */
    bw_ue(w, 1);
    bw_ue(w, 1);
    bw_u(w, 1, 0);                  /* scaling lists */
    bw_u(w, 1, 0);                  /* AMP */
    bw_u(w, 1, 1);                  /* SAO */
    bw_u(w, 1, 0);                  /* PCM */
    bw_ue(w, 3);                    /* num_short_term_ref_pic_sets */
    /* set 0: -1, -3 */
    bw_ue(w, 2);
    bw_ue(w, 0);
    bw_ue(w, 0); bw_u(w, 1, 1);
    bw_ue(w, 1); bw_u(w, 1, 1);
    /* set 1: set 0 moved by -1: -1 (deltaRps itself), -2, -4 not used */
    bw_u(w, 1, 1);
    bw_u(w, 1, 1);                  /* delta_rps_sign */
    bw_ue(w, 0);
    bw_u(w, 1, 1);                  /* -1-1: used */
    bw_u(w, 1, 0); bw_u(w, 1, 1);   /* -3-1: kept, not used */
    bw_u(w, 1, 1);                  /* deltaRps: used */
    /* set 2: -1, +2 */
    bw_u(w, 1, 0);
    bw_ue(w, 1);
    bw_ue(w, 1);
    bw_ue(w, 0); bw_u(w, 1, 1);
    bw_ue(w, 1); bw_u(w, 1, 1);
    bw_u(w, 1, 1);                  /* long_term_ref_pics_present_flag */
    bw_ue(w, 2);
    bw_u(w, 8, 0); bw_u(w, 1, 1);
    bw_u(w, 8, 200); bw_u(w, 1, 0);
    bw_u(w, 1, 1);                  /* sps_temporal_mvp_enabled_flag */
    bw_u(w, 1, 0);
    bw_u(w, 1, 0);                  /* VUI */
    bw_u(w, 1, ext != 0);
    if (ext) bw_u(w, 8, ext);
}

/* A PPS on SPS 0 with pic_output_flag and two extra slice header bits;
 * tiles 3x2 given (1, 2, rest; 3, rest) or 3x3 uniform. */
static void bw_pps(h265_bw_t *w, unsigned pps_id, unsigned sps_id, int uniform)
{
    bw_start(w, 34);
    bw_ue(w, pps_id);
    bw_ue(w, sps_id);
    bw_u(w, 1, 0);
    bw_u(w, 1, 1);                  /* output_flag_present_flag */
    bw_u(w, 3, 2);                  /* num_extra_slice_header_bits */
    bw_u(w, 2, 0);
    bw_ue(w, 0);
    bw_ue(w, 0);
    bw_se(w, -3);                   /* init_qp_minus26 */
    bw_u(w, 3, 0);
    bw_se(w, 2);
    bw_se(w, -2);
    bw_u(w, 4, 0);
    bw_u(w, 1, 1);                  /* tiles_enabled_flag */
    bw_u(w, 1, 0);
    bw_ue(w, 2);
    bw_ue(w, uniform ? 2 : 1);
    bw_u(w, 1, uniform != 0);
    if (!uniform) {
        bw_ue(w, 0);
        bw_ue(w, 1);
        bw_ue(w, 2);
    }
    bw_u(w, 1, 0);                  /* loop filter across tiles */
    bw_u(w, 1, 1);
    bw_u(w, 1, 1);                  /* deblocking control */
    bw_u(w, 1, 0);
    bw_u(w, 1, 0);
    bw_se(w, 3);
    bw_se(w, -6);
    bw_u(w, 1, 0);
    bw_u(w, 1, 0);
    bw_ue(w, 1);
    bw_u(w, 1, 0);
    bw_u(w, 1, 0);
}

/* A first slice segment header up to the end of what is parsed, on PPS
 * `pps`, and a byte of "slice data". */
static void bw_slice(h265_bw_t *w, unsigned type, unsigned pps, unsigned slice_type, unsigned lsb)
{
    bw_start(w, type);
    bw_u(w, 1, 1);
    if (type >= 16 && type <= 23) bw_u(w, 1, 0);
    bw_ue(w, pps);
    bw_u(w, 2, 0);                  /* slice_reserved_flag x2 */
    bw_ue(w, slice_type);
    bw_u(w, 1, 1);                  /* pic_output_flag */
    if (type != 19 && type != 20) bw_u(w, 8, lsb);
}

static void bw_slice_end(h265_bw_t *w, unsigned type)
{
    if (type != 19 && type != 20) bw_u(w, 1, 1);    /* slice_temporal_mvp_enabled_flag */
    bw_u(w, 2, 2);                                  /* SAO luma on, chroma off */
    bw_u(w, 16, 0xa5a5);
}

static void test_h265_handmade(void)
{
    h265_ctx_t *c = malloc(sizeof *c);
    h265_bw_t w;
    h265_init(c, 6);
    bw_sps(&w, 0, 1, 0);
    CHECK(bw_feed(c, &w) == H265_OK, "hand SPS");
    const h265_sps_t *s = &c->sps[0];
    CHECK(s->num_short_term_ref_pic_sets == 3 && s->num_long_term_ref_pics_sps == 2 &&
          s->lt_ref_pic_poc_lsb_sps[1] == 200 && s->used_by_curr_pic_lt_sps[0] == 1, "hand SPS: sets");
    const h265_strps_t *st = &s->st_rps[1];
    CHECK(st->num_negative == 3 && st->num_positive == 0 && st->delta_poc_s0[0] == -1 && st->delta_poc_s0[1] == -2 &&
          st->delta_poc_s0[2] == -4 && st->used_s0[0] && st->used_s0[1] && !st->used_s0[2],
          "hand SPS: predicted set %u %d %d %d", st->num_negative, st->delta_poc_s0[0], st->delta_poc_s0[1],
          st->delta_poc_s0[2]);
    st = &s->st_rps[2];
    CHECK(st->num_negative == 1 && st->num_positive == 1 && st->delta_poc_s0[0] == -1 && st->delta_poc_s1[0] == 2,
          "hand SPS: set 2");

    /* tiles: given sizes, the last column and row what is left of 4x4 CTBs */
    bw_pps(&w, 0, 0, 0);
    CHECK(bw_feed(c, &w) == H265_OK, "hand PPS 0");
    const h265_pps_t *p = &c->pps[0];
    CHECK(p->tiles_enabled && p->num_tile_columns == 3 && p->num_tile_rows == 2 && !p->uniform_spacing &&
          p->column_width[0] == 1 && p->column_width[1] == 2 && p->column_width[2] == 1 &&
          p->row_height[0] == 3 && p->row_height[1] == 1 && !p->loop_filter_across_tiles,
          "hand PPS 0: tiles %u %u %u / %u %u", p->column_width[0], p->column_width[1], p->column_width[2],
          p->row_height[0], p->row_height[1]);
    CHECK(p->init_qp == 23 && p->cb_qp_offset == 2 && p->cr_qp_offset == -2 && p->beta_offset_div2 == 3 &&
          p->tc_offset_div2 == -6 && p->log2_parallel_merge_level == 3 && p->num_extra_slice_header_bits == 2,
          "hand PPS 0: fields");
    /* uniform: (i + 1) * 4 / 3 - i * 4 / 3 (6-3) */
    bw_pps(&w, 1, 0, 1);
    CHECK(bw_feed(c, &w) == H265_OK, "hand PPS 1");
    p = &c->pps[1];
    CHECK(p->num_tile_columns == 3 && p->num_tile_rows == 3 && p->column_width[0] == 1 && p->column_width[1] == 1 &&
          p->column_width[2] == 2 && p->row_height[2] == 2, "hand PPS 1: uniform tiles");

    /* IDR: only pic_output_flag is skipped */
    bw_slice(&w, 19, 0, 2, 0);
    bw_slice_end(&w, 19);
    CHECK(bw_feed(c, &w) == H265_PICTURE, "hand IDR");
    CHECK(c->pic.poc == 0 && c->pic.hdr_skip_bits == 1 && c->pic.pic_output_flag && c->pic.slice_sao_luma &&
          !c->pic.slice_sao_chroma && c->pic.idr && c->pic.no_rasl_output, "hand IDR: skip %u", c->pic.hdr_skip_bits);
    int slot0 = c->dpb.cur;
    h265_done(c, 1);

    /* POC 1: its own RPS, predicted from SPS set 0 (delta_idx_minus1 2)
     * moved by -1, only deltaRps itself kept: {-1}; no long-term ones */
    bw_slice(&w, 1, 0, 1, 1);
    bw_u(&w, 1, 0);                 /* short_term_ref_pic_set_sps_flag */
    bw_u(&w, 1, 1);
    bw_ue(&w, 2);
    bw_u(&w, 1, 1);
    bw_ue(&w, 0);
    bw_u(&w, 2, 0);
    bw_u(&w, 2, 0);
    bw_u(&w, 1, 1);
    bw_ue(&w, 0);                   /* num_long_term_sps */
    bw_ue(&w, 0);                   /* num_long_term_pics */
    bw_slice_end(&w, 1);
    CHECK(bw_feed(c, &w) == H265_PICTURE, "hand POC 1");
    CHECK(c->pic.poc == 1 && c->pic.st_rps_bits == 11 && c->pic.lt_rps_bits == 2 && c->pic.hdr_skip_bits == 23 &&
          c->pic.slice_temporal_mvp_enabled && c->pic.n_st_before == 1 && c->pic.st_before[0] == slot0,
          "hand POC 1: st %u lt %u skip %u", c->pic.st_rps_bits, c->pic.lt_rps_bits, c->pic.hdr_skip_bits);
    int slot1 = c->dpb.cur;
    h265_done(c, 1);

    /* POC 2: SPS set 1 by its index (2 bits): 1 and 0 used, -2 to keep
     * but missing, which is not an error */
    bw_slice(&w, 1, 0, 0, 2);
    bw_u(&w, 1, 1);
    bw_u(&w, 2, 1);
    bw_ue(&w, 0);
    bw_ue(&w, 0);
    bw_slice_end(&w, 1);
    CHECK(bw_feed(c, &w) == H265_PICTURE, "hand POC 2");
    CHECK(c->pic.poc == 2 && c->pic.st_rps_sps_flag && c->pic.st_rps_idx == 1 && c->pic.st_rps_bits == 0 &&
          c->pic.hdr_skip_bits == 14 && c->pic.n_st_before == 2 && c->pic.st_before[0] == slot1 &&
          c->pic.st_before[1] == slot0 && c->pic.n_foll == 1, "hand POC 2: skip %u", c->pic.hdr_skip_bits);
    int slot2 = c->dpb.cur;
    h265_done(c, 1);

    /* POC 3: {-1} coded, POC 0 long-term from the SPS's list, POC 1
     * long-term kept (its LSB and an MSB cycle of 0) */
    bw_slice(&w, 1, 0, 0, 3);
    bw_u(&w, 1, 0);
    bw_u(&w, 1, 0);                 /* inter_ref_pic_set_prediction_flag */
    bw_ue(&w, 1);
    bw_ue(&w, 0);
    bw_ue(&w, 0); bw_u(&w, 1, 1);
    bw_ue(&w, 1);                   /* num_long_term_sps */
    bw_ue(&w, 1);                   /* num_long_term_pics */
    bw_u(&w, 1, 0);                 /* lt_idx_sps */
    bw_u(&w, 1, 0);
    bw_u(&w, 8, 1);                 /* poc_lsb_lt */
    bw_u(&w, 1, 0);
    bw_u(&w, 1, 1);
    bw_ue(&w, 0);                   /* delta_poc_msb_cycle_lt */
    bw_slice_end(&w, 1);
    CHECK(bw_feed(c, &w) == H265_PICTURE, "hand POC 3");
    CHECK(c->pic.poc == 3 && c->pic.st_rps_bits == 7 && c->pic.lt_rps_bits == 19 && c->pic.hdr_skip_bits == 36 &&
          c->pic.num_lt == 2 && c->pic.n_st_before == 1 && c->pic.st_before[0] == slot2 && c->pic.n_lt_curr == 1 &&
          c->pic.lt_curr[0] == slot0 && c->pic.n_foll == 1, "hand POC 3: st %u lt %u skip %u",
          c->pic.st_rps_bits, c->pic.lt_rps_bits, c->pic.hdr_skip_bits);
    CHECK(c->dpb.slot[slot0].ref == 2 && c->dpb.slot[slot1].ref == 2 && c->dpb.slot[slot2].ref == 1,
          "hand POC 3: marking");
    h265_done(c, 1);

    /* POC 4: an empty RPS; nothing before it is a reference any more */
    bw_slice(&w, 1, 0, 2, 4);
    bw_u(&w, 1, 0);
    bw_u(&w, 1, 0);
    bw_ue(&w, 0);
    bw_ue(&w, 0);
    bw_ue(&w, 0);
    bw_ue(&w, 0);
    bw_slice_end(&w, 1);
    CHECK(bw_feed(c, &w) == H265_PICTURE, "hand POC 4");
    unsigned refs = 0;
    for (unsigned k = 0; k < c->dpb.n_slots; ++k) refs += c->dpb.slot[k].ref != 0;
    CHECK(refs == 0, "hand POC 4: %u references left", refs);
    h265_done(c, 1);
    int out[8], n_out = 0, sl;
    while ((sl = h265_output(c, 1)) >= 0 && n_out < 8) out[n_out++] = c->dpb.slot[sl].poc;
    CHECK(n_out == 5 && out[0] == 0 && out[4] == 4, "hand: %d output", n_out);
    /* only POC 4 is left: a reference until a later RPS drops it */
    for (unsigned k = 0; k < c->dpb.n_slots; ++k)
        CHECK(!c->dpb.slot[k].used || (c->dpb.slot[k].poc == 4 && c->dpb.slot[k].ref == 1), "hand: slot %u", k);

    /* POC 6 refers to POC 5, never decoded: not decodable, and the
     * pictures after it wait for an IRAP */
    bw_slice(&w, 1, 0, 1, 6);
    bw_u(&w, 1, 0);
    bw_u(&w, 1, 0);
    bw_ue(&w, 1);
    bw_ue(&w, 0);
    bw_ue(&w, 0); bw_u(&w, 1, 1);
    bw_ue(&w, 0);
    bw_ue(&w, 0);
    bw_slice_end(&w, 1);
    CHECK(bw_feed(c, &w) == H265_E_NOREF, "hand: missing reference");
    CHECK(c->dpb.cur < 0 && !c->dpb.have_irap, "hand: waits for an IRAP");
    CHECK(bw_feed(c, &w) == H265_SKIP, "hand: skipped until an IRAP");
    bw_slice(&w, 19, 0, 2, 0);
    bw_slice_end(&w, 19);
    CHECK(bw_feed(c, &w) == H265_PICTURE, "hand: IDR again");
    h265_done(c, 1);

    /* Out-of-range ids and counts */
    bw_sps(&w, 16, 1, 0);
    CHECK(bw_feed(c, &w) == H265_E_STREAM, "SPS id 16");
    bw_pps(&w, 64, 0, 0);
    CHECK(bw_feed(c, &w) == H265_E_STREAM, "PPS id 64");
    bw_pps(&w, 2, 16, 0);
    CHECK(bw_feed(c, &w) == H265_E_STREAM, "PPS on SPS 16");
    bw_slice(&w, 19, 64, 2, 0);
    bw_slice_end(&w, 19);
    CHECK(bw_feed(c, &w) == H265_E_STREAM, "slice on PPS 64");
    bw_slice(&w, 19, 5, 2, 0);
    bw_slice_end(&w, 19);
    CHECK(bw_feed(c, &w) == H265_E_MISSING, "slice on a PPS not seen");
    bw_slice(&w, 19, 0, 3, 0);
    bw_slice_end(&w, 19);
    CHECK(bw_feed(c, &w) == H265_E_STREAM, "slice_type 3");
    /* a slice asking for an SPS RPS set the SPS does not have (idx 3 of 3) */
    bw_slice(&w, 21, 0, 2, 9);
    bw_u(&w, 1, 1);
    bw_u(&w, 2, 3);
    bw_ue(&w, 0);
    bw_ue(&w, 0);
    bw_slice_end(&w, 21);
    CHECK(bw_feed(c, &w) == H265_E_STREAM, "RPS index 3 of 3");
    /* tiles wider than the picture: 5 columns of 4 CTBs */
    bw_start(&w, 34);
    bw_ue(&w, 3); bw_ue(&w, 0); bw_u(&w, 7, 0); bw_ue(&w, 0); bw_ue(&w, 0); bw_se(&w, 0); bw_u(&w, 3, 0);
    bw_se(&w, 0); bw_se(&w, 0); bw_u(&w, 4, 0); bw_u(&w, 1, 1); bw_u(&w, 1, 0); bw_ue(&w, 4); bw_ue(&w, 0);
    bw_u(&w, 1, 1); bw_u(&w, 1, 1); bw_u(&w, 6, 0); bw_ue(&w, 0); bw_u(&w, 2, 0);
    CHECK(bw_feed(c, &w) == H265_OK, "PPS 3: parsed alone");
    bw_slice(&w, 19, 3, 2, 0);
    bw_slice_end(&w, 19);
    CHECK(bw_feed(c, &w) == H265_E_STREAM, "PPS 3: 5 tile columns in 4 CTBs");
    /* 4:4:4 and the range extension are refused, and so are slices on them */
    bw_sps(&w, 1, 3, 0);
    CHECK(bw_feed(c, &w) == H265_E_UNSUPPORTED, "4:4:4 SPS");
    bw_sps(&w, 2, 1, 0x80);
    CHECK(bw_feed(c, &w) == H265_E_UNSUPPORTED, "range extension SPS");
    bw_pps(&w, 4, 1, 0);
    CHECK(bw_feed(c, &w) == H265_OK, "PPS on the 4:4:4 SPS");
    bw_slice(&w, 19, 4, 2, 0);
    bw_slice_end(&w, 19);
    CHECK(bw_feed(c, &w) == H265_E_UNSUPPORTED, "slice on the 4:4:4 SPS");
    /* a NAL unit too short for its header, and a TemporalId of -1 */
    uint8_t tiny[2] = { 0x26, 0x00 };
    CHECK(h265_nal(c, tiny, 1) == H265_E_STREAM && h265_nal(c, tiny, 2) == H265_E_STREAM, "short NAL");
    free(c);
}

/* Malformed input: every truncation of every unit, and units with bytes
 * changed at random, fed after the stream's own parameter sets. Nothing
 * may crash or read past a unit (run under ASan to see that). */
static void test_h265_fuzz(void)
{
    static const struct { const uint8_t *d; size_t n; } S[] = {
        { h265v_p_only, sizeof h265v_p_only },
        { h265v_open_gop, sizeof h265v_open_gop },
        { h265v_sl_custom, sizeof h265v_sl_custom },
        { h265v_temporal, sizeof h265v_temporal },
    };
    h265_ctx_t *c = malloc(sizeof *c);
    uint32_t seed = 12345;
    unsigned runs = 0;
    for (size_t i = 0; i < sizeof S / sizeof S[0]; ++i) {
        h265_init(c, 6);
        size_t pos = 0, nl;
        const uint8_t *n;
        while ((n = au_next_nal(S[i].d, S[i].n, &pos, &nl)) != NULL) {
            /* each unit cut short at every length (slices only up to the
             * part that is parsed, plus a little) */
            size_t max = nl > 96 ? 96 : nl;
            for (size_t l = 0; l <= max; ++l) {
                uint8_t *cut = malloc(l ? l : 1);
                memcpy(cut, n, l);
                h265_nal(c, cut, l);
                free(cut);
                h265_done(c, 1);
                while (h265_output(c, 0) >= 0) {}
                ++runs;
            }
            /* restore a good state for the next unit */
            h265_nal(c, n, nl);
            h265_done(c, 1);
            for (int k = 0; k < 40; ++k) {
                uint8_t buf[2048];
                size_t l = nl < sizeof buf ? nl : sizeof buf;
                memcpy(buf, n, l);
                for (int f = 0; f < 1 + k % 4; ++f) {
                    seed = seed * 1103515245u + 12345u;
                    size_t at = (seed >> 8) % l;
                    seed = seed * 1103515245u + 12345u;
                    buf[at] ^= (uint8_t)(1u << ((seed >> 16) & 7));
                    if (k & 1) buf[at] = (uint8_t)(seed >> 24);
                }
                if (k > 30) buf[0] = (uint8_t)((buf[0] & 0x81) | (k & 1 ? 0x42 : 0x44));   /* as an SPS, a PPS */
                int rc = h265_nal(c, buf, l);
                CHECK(rc >= H265_E_NOREF && rc <= H265_SKIP, "fuzz: result %d", rc);
                if (rc == H265_PICTURE) {
                    CHECK(c->dpb.cur >= 0 && (unsigned)c->dpb.cur < c->dpb.n_slots, "fuzz: slot");
                    CHECK(c->pic.n_st_before + c->pic.n_st_after + c->pic.n_lt_curr <= 16, "fuzz: lists");
                }
                h265_done(c, k & 1);
                while (h265_output(c, k % 3 == 0) >= 0) {}
                /* the stream's own parameter sets back for the next try */
                size_t p2 = 0, l2;
                const uint8_t *m;
                while ((m = au_next_nal(S[i].d, S[i].n, &p2, &l2)) != NULL && ((m[0] >> 1) & 0x3f) >= 32)
                    h265_nal(c, m, l2);
                ++runs;
            }
        }
    }
    /* units of random bytes, of each type that is parsed */
    for (int k = 0; k < 20000; ++k) {
        uint8_t buf[64];
        size_t l = 2 + k % 62;
        for (size_t j = 0; j < l; ++j) {
            seed = seed * 1103515245u + 12345u;
            buf[j] = (uint8_t)(seed >> 24);
        }
        static const uint8_t types[] = { 1, 0, 8, 19, 21, 16, 33, 34, 36 };
        buf[0] = (uint8_t)(types[k % sizeof types] << 1);
        buf[1] = (uint8_t)(1 + k % 3);
        if (k % 500 == 0) {
            size_t p2 = 0, l2;
            const uint8_t *m;
            h265_init(c, (unsigned)(k / 500 % 18));
            while ((m = au_next_nal(h265v_open_gop, sizeof h265v_open_gop, &p2, &l2)) != NULL && ((m[0] >> 1) & 0x3f) >= 32)
                h265_nal(c, m, l2);
        }
        int rc = h265_nal(c, buf, l);
        CHECK(rc >= H265_E_NOREF && rc <= H265_SKIP, "fuzz: result %d", rc);
        h265_done(c, k & 1);
        while (h265_output(c, k % 5 == 0) >= 0) {}
        ++runs;
    }
    CHECK(runs > 1000, "fuzz: %u runs", runs);
    free(c);
}

/* ---- fragmented MP4 for the browser (mp4.c) ---------------------------------------- */

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

/* The box of `type` among the boxes in [p, p+len), descending through
 * `path` ("moov/trak/mdia"); `skip` bytes of a box's own fields before
 * its children (stsd: 8, a sample entry: 78). */
static const uint8_t *mp4_find(const uint8_t *p, size_t len, const char *path, size_t *blen)
{
    char name[5] = { 0 };
    memcpy(name, path, 4);
    for (size_t off = 0; off + 8 <= len;) {
        uint32_t sz = rd32(p + off);
        if (sz < 8 || off + sz > len) return NULL;
        if (!memcmp(p + off + 4, name, 4)) {
            if (!path[4]) {
                *blen = sz;
                return p + off;
            }
            size_t skip = !strcmp(name, "stsd") ? 16 : !strcmp(name, "avc1") || !strcmp(name, "hvc1") ? 86 : 8;
            return sz < skip ? NULL : mp4_find(p + off + skip, sz - skip, path + 5, blen);
        }
        off += sz;
    }
    return NULL;
}

static void test_mp4(void)
{
    static const struct { const char *file; vg_codec_t c; const char *codec; const char *entry; } T[] = {
        { "testsrc_640x360.h264", VG_CODEC_H264, "avc1.", "moov/trak/mdia/minf/stbl/stsd/avc1/avcC" },
        { "testsrc_640x360.h265", VG_CODEC_H265, "hvc1.1.6.L", "moov/trak/mdia/minf/stbl/stsd/hvc1/hvcC" },
        { "majestic_1080p.h265", VG_CODEC_H265, "hvc1.1.6.H120", "moov/trak/mdia/minf/stbl/stsd/hvc1/hvcC" },
    };
    for (size_t i = 0; i < sizeof T / sizeof T[0]; ++i) {
        size_t len, nl, pos = 0;
        uint8_t *b = load(T[i].file, &len);
        mp4_track_t t = { .codec = T[i].c, .width = 640, .height = 360 };
        const uint8_t *n;
        while ((n = au_next_nal(b, len, &pos, &nl)) != NULL && t.n_ps < 3) {
            int ty = nal_type(T[i].c, n);
            int ps = T[i].c == VG_CODEC_H264 ? ty == 7 || ty == 8 : ty >= 32 && ty <= 34;
            int dup = 0;
            for (int k = 0; k < t.n_ps; ++k) dup |= nal_type(T[i].c, t.ps[k]) == ty;
            if (ps && !dup) {
                t.ps[t.n_ps] = n;
                t.ps_len[t.n_ps++] = nl;
            }
        }
        char codec[64] = "";
        CHECK(mp4_codec_string(&t, codec, sizeof codec) == 0 && !strncmp(codec, T[i].codec, strlen(T[i].codec)),
              "%s: codecs %s", T[i].file, codec);
        if (T[i].c == VG_CODEC_H264) {
            char want[16];
            snprintf(want, sizeof want, "avc1.%02X%02X%02X", t.ps[0][1], t.ps[0][2], t.ps[0][3]);
            CHECK(!strcmp(codec, want), "%s: %s, not %s", T[i].file, codec, want);
        }
        mp4_buf_t m = { 0 };
        CHECK(mp4_init(&m, &t, -1, 0) == 0 && !m.err, "%s: init", T[i].file);
        size_t bl = 0;
        const uint8_t *ftyp = mp4_find(m.p, m.len, "ftyp", &bl);
        CHECK(ftyp == m.p, "%s: ftyp first", T[i].file);
        const uint8_t *moov = mp4_find(m.p, m.len, "moov", &bl);
        CHECK(moov && moov + bl == m.p + m.len, "%s: moov last, to the end", T[i].file);
        CHECK(mp4_find(m.p, m.len, "moov/mvex/trex", &bl) != NULL, "%s: mvex", T[i].file);
        const uint8_t *cfg = mp4_find(m.p, m.len, T[i].entry, &bl);
        CHECK(cfg && cfg[8] == 1, "%s: %s", T[i].file, T[i].entry);
        if (cfg && T[i].c == VG_CODEC_H265)
            CHECK(cfg[8 + 22] == 3 && (cfg[8 + 21] & 3) == 3, "%s: hvcC: three arrays, 4-byte lengths", T[i].file);
        const uint8_t *mdhd = mp4_find(m.p, m.len, "moov/trak/mdia/mdhd", &bl);
        CHECK(mdhd && rd32(mdhd + 20) == MP4_TIMESCALE, "%s: 90 kHz", T[i].file);
        mp4_buf_free(&m);
        t.n_ps = 1;             /* the SPS alone: no PPS, no avcC/hvcC */
        CHECK(mp4_init(&m, &t, -1, 0) < 0, "%s: an init without every parameter set is refused", T[i].file);
        mp4_buf_free(&m);
        free(b);
    }
    /* a fragment of one sample: its trun points past the moof and the mdat header */
    mp4_sample_t s = { .size = 1234, .dur = 3600, .flags = MP4_SYNC };
    uint8_t moof[256];
    size_t ms = mp4_moof_size(1, 0);
    CHECK(ms == 100 && mp4_moof_size(2, 1) == 88 + 32, "moof sizes %zu", ms);
    mp4_moof_build(moof, 7, 0x123456789ull, &s, 1, 0);
    size_t bl = 0;
    CHECK(rd32(moof) == ms && !memcmp(moof + 4, "moof", 4), "moof box");
    const uint8_t *mfhd = mp4_find(moof, ms, "moof/mfhd", &bl);
    CHECK(mfhd && rd32(mfhd + 12) == 7, "mfhd: the sequence number");
    const uint8_t *tfdt = mp4_find(moof, ms, "moof/traf/tfdt", &bl);
    CHECK(tfdt && tfdt[8] == 1 && rd32(tfdt + 12) == 1 && rd32(tfdt + 16) == 0x23456789, "tfdt: version 1, 64 bits");
    const uint8_t *trun = mp4_find(moof, ms, "moof/traf/trun", &bl);
    CHECK(trun && rd32(trun + 12) == 1 && rd32(trun + 16) == ms + 8 && rd32(trun + 20) == 3600 &&
          rd32(trun + 24) == 1234 && rd32(trun + 28) == MP4_SYNC, "trun: one sample, data after the mdat header");
}

/* ---- the picture's shape and place (aspect.c) ------------------------------------ */

static int rect_eq(vg_rect_t a, vg_rect_t b) { return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h; }

static vg_stream_info_t SI(unsigned w, unsigned h, unsigned sw, unsigned sh)
{
    return (vg_stream_info_t){ .width = w, .height = h, .refs = 1, .sar_w = sw, .sar_h = sh };
}

static int ratio_is(vg_ratio_t r, unsigned w, unsigned h) { return r.w == w && r.h == h; }

static void test_aspect_ratio(void)
{
    static const struct { unsigned w, h, sw, sh, aw, ah; } T[] = {
        { 2592, 1944, 0, 0, 4, 3 },     /* 5 MP */
        { 2560, 1440, 0, 0, 16, 9 },    /* 4 MP */
        { 1920, 1080, 0, 0, 16, 9 },
        { 1920, 1088, 0, 0, 16, 9 },    /* the crop left out: within 2 % */
        { 800, 448, 0, 0, 16, 9 },      /* 450 rounded to 16 */
        { 640, 360, 1, 1, 16, 9 },
        { 2048, 1536, 0, 0, 4, 3 },
        { 1280, 1024, 0, 0, 5, 4 },
        { 3840, 1080, 0, 0, 32, 9 },
        { 704, 576, 0, 0, 11, 9 },      /* not 5:4: 2.2 % off */
        { 704, 480, 0, 0, 22, 15 },     /* not 3:2 either */
        { 352, 288, 0, 0, 11, 9 },
        { 720, 576, 0, 0, 5, 4 },
        { 704, 576, 16, 11, 16, 9 },    /* PAL 16:9 */
        { 704, 576, 12, 11, 4, 3 },     /* PAL 4:3 */
        { 352, 288, 12, 11, 4, 3 },
        { 720, 576, 64, 45, 16, 9 },
        { 704, 480, 10, 11, 4, 3 },     /* NTSC 4:3 */
        { 704, 480, 40, 33, 16, 9 },    /* NTSC 16:9 */
        { 1000, 300, 0, 0, 10, 3 },
        { 0, 0, 0, 0, 0, 0 },
    };
    for (size_t i = 0; i < sizeof T / sizeof T[0]; ++i) {
        vg_stream_info_t si = SI(T[i].w, T[i].h, T[i].sw, T[i].sh);
        vg_ratio_t r = aspect_of_stream(&si);
        CHECK(ratio_is(r, T[i].aw, T[i].ah), "%ux%u SAR %u:%u: %u:%u, not %u:%u", T[i].w, T[i].h, T[i].sw, T[i].sh,
              r.w, r.h, T[i].aw, T[i].ah);
    }

    /* A sub-stream at its main stream's shape, whatever its own. */
    static const struct { unsigned mw, mh, sw, sh, aw, ah; } C[] = {
        { 2592, 1944, 704, 576, 4, 3 },
        { 2592, 1944, 352, 288, 4, 3 },
        { 2560, 1440, 704, 576, 16, 9 },
        { 2560, 1440, 800, 448, 16, 9 },
        { 1920, 1080, 704, 576, 16, 9 },
        { 1920, 1080, 800, 448, 16, 9 },
        { 1920, 1080, 640, 480, 16, 9 },
        { 2592, 1944, 800, 448, 4, 3 },
    };
    for (size_t i = 0; i < sizeof C / sizeof C[0]; ++i) {
        vg_stream_info_t m = SI(C[i].mw, C[i].mh, 0, 0), sub = SI(C[i].sw, C[i].sh, 0, 0);
        vg_ratio_t r = aspect_of_camera(&sub, 1, &m), rm = aspect_of_camera(&m, 0, &m);
        CHECK(ratio_is(r, C[i].aw, C[i].ah) && ratio_is(rm, C[i].aw, C[i].ah),
              "sub %ux%u of %ux%u: %u:%u, main %u:%u", C[i].sw, C[i].sh, C[i].mw, C[i].mh, r.w, r.h, rm.w, rm.h);
    }
    vg_stream_info_t d1 = SI(704, 576, 0, 0), d1sar = SI(704, 576, 16, 11), fhd = SI(1920, 1080, 0, 0);
    CHECK(ratio_is(aspect_of_camera(&d1, 1, NULL), 11, 9), "main not known yet: the sub's own size");
    CHECK(ratio_is(aspect_of_camera(&d1sar, 1, NULL), 16, 9), "main not known yet: the sub's SAR");
    CHECK(ratio_is(aspect_of_camera(&d1, 0, &fhd), 11, 9), "a main stream keeps its own shape");
}

/* The UI's cells for an n x n layout on a w x h screen: edges at i * w / n. */
static vg_rect_t cell(int n, int i, unsigned w, unsigned h)
{
    int c = i % n, r = i / n;
    int x0 = (int)(c * w / n), x1 = (int)((c + 1) * w / n), y0 = (int)(r * h / n), y1 = (int)((r + 1) * h / n);
    return (vg_rect_t){ x0, y0, x1 - x0, y1 - y0 };
}

static void test_aspect_fit(void)
{
    /* Known places: full screen and 2x2 on each output. */
    static const struct { unsigned ow, oh; vg_rect_t tile; unsigned aw, ah; vg_rect_t want; } K[] = {
        { 1280, 720, { 0, 0, 1280, 720 }, 4, 3, { 160, 0, 960, 720 } },
        { 1280, 720, { 0, 0, 1280, 720 }, 16, 9, { 0, 0, 1280, 720 } },
        { 1920, 1080, { 0, 0, 1280, 720 }, 4, 3, { 240, 0, 1440, 1080 } },
        { 1280, 1024, { 0, 0, 1280, 720 }, 16, 9, { 0, 152, 1280, 720 } },
        { 1280, 1024, { 0, 0, 1280, 720 }, 4, 3, { 0, 32, 1280, 960 } },
        { 1440, 900, { 0, 0, 1280, 720 }, 16, 9, { 0, 44, 1440, 810 } },
        { 1440, 900, { 0, 0, 1280, 720 }, 4, 3, { 120, 0, 1200, 900 } },
        { 1280, 720, { 640, 360, 640, 360 }, 4, 3, { 720, 360, 480, 360 } },
        { 1920, 1080, { 640, 360, 640, 360 }, 4, 3, { 1080, 540, 720, 540 } },
        { 1280, 1024, { 640, 360, 640, 360 }, 16, 9, { 640, 588, 640, 360 } },
        { 1280, 720, { 0, 0, 1280, 720 }, 0, 0, { 0, 0, 1280, 720 } },
        { 1280, 1024, { 0, 0, 1280, 720 }, 0, 0, { 0, 0, 1280, 1024 } },
    };
    for (size_t i = 0; i < sizeof K / sizeof K[0]; ++i) {
        vg_rect_t t = aspect_map(&K[i].tile, 1280, 720, K[i].ow, K[i].oh, 2);
        vg_rect_t r = aspect_fit(&t, (vg_ratio_t){ K[i].aw, K[i].ah }, 2);
        CHECK(rect_eq(r, K[i].want), "%u:%u in %dx%d at %ux%u: %d,%d %dx%d", K[i].aw, K[i].ah, K[i].tile.w,
              K[i].tile.h, K[i].ow, K[i].oh, r.x, r.y, r.w, r.h);
    }

    /* Every camera size, every layout, every output, fit and stretch: the
     * picture inside its tile, centred, filling it one way, at its shape
     * to a pixel; stretched, the whole tile; neighbouring tiles meet. */
    static const unsigned sizes[][2] = { { 2592, 1944 }, { 2560, 1440 }, { 1920, 1080 }, { 800, 448 }, { 704, 576 } };
    static const unsigned outs[][2] = { { 1280, 720 }, { 1920, 1080 }, { 1280, 1024 }, { 1440, 900 } };
    /* the 704x576 sub-stream of a 5 MP camera and of a 16:9 one */
    static const unsigned mains[][2] = { { 0, 0 }, { 2592, 1944 }, { 1920, 1080 } };
    int bad = 0, cases = 0;
    for (size_t o = 0; o < 4; ++o)
        for (int n = 1; n <= 4; ++n)
            for (int i = 0; i < n * n; ++i) {
                vg_rect_t ui = cell(n, i, 1280, 720), t = aspect_map(&ui, 1280, 720, outs[o][0], outs[o][1], 2);
                if (i % n) {
                    vg_rect_t lc = cell(n, i - 1, 1280, 720);
                    vg_rect_t left = aspect_map(&lc, 1280, 720, outs[o][0], outs[o][1], 2);
                    bad += left.x + left.w != t.x;
                }
                for (size_t z = 0; z < 5; ++z)
                    for (size_t m = 0; m < 3; ++m)
                        for (int stretch = 0; stretch < 2; ++stretch) {
                            if (m && sizes[z][0] != 704) continue;
                            vg_stream_info_t si = SI(sizes[z][0], sizes[z][1], 0, 0);
                            vg_stream_info_t mi = SI(mains[m][0], mains[m][1], 0, 0);
                            vg_ratio_t a = stretch ? (vg_ratio_t){ 0, 0 } : aspect_of_camera(&si, m != 0, m ? &mi : NULL);
                            vg_rect_t r = aspect_fit(&t, a, 2);
                            ++cases;
                            int in = r.x >= t.x && r.y >= t.y && r.x + r.w <= t.x + t.w && r.y + r.h <= t.y + t.h &&
                                     r.w > 0 && r.h > 0 && !(r.x & 1) && !(r.y & 1) && !(r.w & 1) && !(r.h & 1);
                            int lm = r.x - t.x, rm = t.x + t.w - r.x - r.w, tm = r.y - t.y, bm = t.y + t.h - r.y - r.h;
                            int centred = abs(lm - rm) <= 2 && abs(tm - bm) <= 2;
                            int full = stretch ? r.w >= t.w - 1 && r.h >= t.h - 1 : r.w >= t.w - 1 || r.h >= t.h - 1;
                            /* the shape: w:h against a, to within the rounding of one side to 2 px */
                            long long d = stretch ? 0 : (long long)r.w * a.h - (long long)r.h * a.w;
                            int shape = stretch || llabs(d) <= (long long)(a.w > a.h ? a.w : a.h) * 2;
                            if (!(in && centred && full && shape)) {
                                if (bad < 10)
                                    fprintf(stderr, "  %ux%u%s %dx%d #%d out %ux%u %s: %d,%d %dx%d in %d,%d %dx%d\n",
                                            sizes[z][0], sizes[z][1], m ? " (sub)" : "", n, n, i, outs[o][0],
                                            outs[o][1], stretch ? "stretch" : "fit", r.x, r.y, r.w, r.h, t.x, t.y,
                                            t.w, t.h);
                                ++bad;
                            }
                        }
            }
    CHECK(bad == 0, "%d of %d placements wrong", bad, cases);
}

/* The output's margins: the inner rectangle, and the screen placed in it. */
static void test_overscan(void)
{
    vg_margins_t none = { 0, 0, 0, 0 }, five = { 5, 5, 5, 5 }, odd = { 3, 1, 7, 2 }, big = { 40, 0, 0, 0 };
    CHECK(rect_eq(overscan_inner(1920, 1080, &none, 2), (vg_rect_t){ 0, 0, 1920, 1080 }) && overscan_none(&none) &&
          overscan_none(NULL), "no margins: the whole output");
    CHECK(rect_eq(overscan_inner(1920, 1080, &five, 2), (vg_rect_t){ 96, 54, 1728, 972 }), "5 %% at 1080p");
    CHECK(rect_eq(overscan_inner(1280, 720, &five, 2), (vg_rect_t){ 64, 36, 1152, 648 }), "5 %% at 720p");
    /* 3 % of 720 = 21.6 -> 20 (even); 1 % = 7.2 -> 6; 7 % of 1280 = 89.6 -> 88; 2 % = 25.6 -> 24 */
    CHECK(rect_eq(overscan_inner(1280, 720, &odd, 2), (vg_rect_t){ 88, 20, 1280 - 88 - 24, 720 - 20 - 6 }),
          "each edge on its own, even");
    CHECK(rect_eq(overscan_inner(1280, 720, &big, 2), (vg_rect_t){ 0, 72, 1280, 648 }), "at most 10 %%");
    vg_rect_t in = overscan_inner(1920, 1080, &five, 2);
    /* the whole screen fills the inner rectangle; a 2x2 grid's cells still meet */
    CHECK(rect_eq(overscan_map(&(vg_rect_t){ 0, 0, 1280, 720 }, 1280, 720, &in, 2), in), "full screen: the inner rect");
    vg_rect_t a = overscan_map(&(vg_rect_t){ 0, 0, 640, 360 }, 1280, 720, &in, 2);
    vg_rect_t b = overscan_map(&(vg_rect_t){ 640, 360, 640, 360 }, 1280, 720, &in, 2);
    CHECK(a.x == 96 && a.y == 54 && a.x + a.w == b.x && a.y + a.h == b.y && b.x + b.w == 96 + 1728 &&
          b.y + b.h == 54 + 972 && !(a.w & 1) && !(b.x & 1), "2x2: cells meet, inside, even (%d,%d %dx%d)", b.x,
          b.y, b.w, b.h);
    int x, y;
    overscan_point(0, 0, 1280, 720, &in, &x, &y);
    CHECK(x == 96 && y == 54, "the pointer's top left: the inner rect's");
    overscan_point(1279, 719, 1280, 720, &in, &x, &y);
    CHECK(x < 96 + 1728 && y < 54 + 972 && x >= 96 + 1728 - 2 && y >= 54 + 972 - 2,
          "its bottom right: inside (%d, %d)", x, y);
    overscan_point(640, 360, 1280, 720, &in, &x, &y);
    CHECK(x == 96 + 864 && y == 54 + 486, "the centre");
    /* back to the screen: a cell, and something partly outside */
    vg_rect_t u = overscan_unmap(&b, &in, 1280, 720);
    CHECK(u.x >= 638 && u.x <= 640 && u.x + u.w == 1280 && u.y + u.h == 720, "unmap a cell (%d,%d %dx%d)", u.x,
          u.y, u.w, u.h);
    u = overscan_unmap(&(vg_rect_t){ 0, 0, 1920, 1080 }, &in, 1280, 720);
    CHECK(rect_eq(u, (vg_rect_t){ 0, 0, 1280, 720 }), "the margins cut off");
    vg_rect_t full = overscan_inner(1920, 1080, &none, 2);
    u = overscan_unmap(&(vg_rect_t){ 960, 540, 960, 540 }, &full, 1280, 720);
    CHECK(rect_eq(u, (vg_rect_t){ 640, 360, 640, 360 }), "no margins: plain scaling");
}

static void test_picture(void)
{
    vg_picture_t p;
    CHECK(picture_preset("standard", &p) == 0 && p.luma == 50 && p.contrast == 50 && p.hue == 50 &&
          p.saturation == 50 && p.sharpness == 50, "standard: unchanged");
    CHECK(picture_preset("bright", &p) == 0 && p.contrast > 50, "bright: more contrast");
    CHECK(picture_preset("soft", &p) == 0 && p.contrast < 50 && p.sharpness < 50, "soft: less contrast, sharpness");
    CHECK(picture_preset("vivid", &p) == 0 && p.saturation > 50 && p.contrast > 50, "vivid: colour and contrast");
    /* no preset moves luma (where the SigmaStar display adds its offset is
     * not established, picture.h) or hue */
    int neutral = 1;
    for (int i = 0; picture_presets[i]; ++i)
        neutral &= picture_preset(picture_presets[i], &p) == 0 && p.luma == 50 && p.hue == 50;
    CHECK(neutral, "every preset keeps luma and hue at 50");
    CHECK(picture_preset("cinema", &p) < 0 && p.contrast == 50 && p.luma == 50, "unknown: standard");
}

static void write_file(const char *path, const char *text);

static void test_output_adj_config(void)
{
    vigil_config_t c;
    config_defaults(&c);
    CHECK(!c.display.margin_top && !c.display.margin_bottom && !c.display.margin_left && !c.display.margin_right &&
          !strcmp(c.display.picture, "standard") && c.display.hdmi_volume == 80 && !c.display.hdmi_mute,
          "defaults: no margins, standard, volume 80, not muted");
    CHECK(!strcmp(c.display.ui_format, "argb8888"), "default UI plane: argb8888 (%s)", c.display.ui_format);
    char dir[] = "/tmp/vigil-adj-XXXXXX", path[128];
    if (!mkdtemp(dir)) return;
    snprintf(path, sizeof path, "%s/vigil.yaml", dir);
    schema_errors_t e = { 0 };
    write_file(path, "version: 1\ndisplay:\n  margin_top: 3\n  margin_right: 10\n  picture: vivid\n"
                     "  hdmi_volume: 40\n  hdmi_mute: true\n");
    CHECK(config_load_file(path, &c, &e) == 0 && c.display.margin_top == 3 && c.display.margin_right == 10 &&
          !c.display.margin_left && !strcmp(c.display.picture, "vivid") && c.display.hdmi_volume == 40 &&
          c.display.hdmi_mute, "loaded: %s", e.n ? e.e[0].msg : "");
    memset(&e, 0, sizeof e);
    write_file(path, "version: 1\ndisplay:\n  margin_left: 11\n");
    CHECK(config_load_file(path, &c, &e) < 0 && e.n && strstr(e.e[0].path, "margin_left"), "11 %%: refused");
    memset(&e, 0, sizeof e);
    write_file(path, "version: 1\ndisplay:\n  picture: cinema\n");
    CHECK(config_load_file(path, &c, &e) < 0 && e.n && strstr(e.e[0].path, "picture"), "an unknown preset: refused");
    memset(&e, 0, sizeof e);
    write_file(path, "version: 1\ndisplay:\n  hdmi_volume: 101\n");
    CHECK(config_load_file(path, &c, &e) < 0, "volume 101: refused");
    memset(&e, 0, sizeof e);
    write_file(path, "version: 1\ndisplay:\n  ui_format: argb1555\n");
    CHECK(config_load_file(path, &c, &e) == 0 && !strcmp(c.display.ui_format, "argb1555"), "ui_format argb1555: %s",
          e.n ? e.e[0].msg : c.display.ui_format);
    memset(&e, 0, sizeof e);
    write_file(path, "version: 1\ndisplay:\n  ui_format: argb4444\n");
    CHECK(config_load_file(path, &c, &e) < 0 && e.n && strstr(e.e[0].path, "ui_format"), "ui_format argb4444: refused");
    /* mode.play_from (a day's): sub meant play_n sub-streams, which the
     * Mode counts by itself now: one main stream; main kept its count */
    memset(&e, 0, sizeof e);
    write_file(path, "version: 1\nmode:\n  play_n: 16\n  play_from: sub\n");
    CHECK(config_load_file(path, &c, &e) == 0 && c.mode.play_n == 1, "play_from sub: play_n 1 (%d)", c.mode.play_n);
    memset(&e, 0, sizeof e);
    write_file(path, "version: 1\nmode:\n  play_n: 4\n  play_from: main\n");
    CHECK(config_load_file(path, &c, &e) == 0 && c.mode.play_n == 4, "play_from main: play_n kept (%d)", c.mode.play_n);
    /* the limits on viewers: the old defaults, which every file has written
     * out, become the new ones; a number of someone's own is kept */
    write_file(path, "version: 2\nweb:\n  live_viewers: 4\n  live_streams: 16\nrtsp_server:\n  max_clients: 8\n");
    CHECK(config_load_file(path, &c, &e) == 0 && c.web.viewers_max == 16 && !c.web.streams_max && !c.rtsp_server.clients_max,
          "the old limits' defaults: no limit now (%d %d %d)", c.web.viewers_max, c.web.streams_max, c.rtsp_server.clients_max);
    write_file(path, "version: 2\nweb:\n  live_viewers: 0\n  live_streams: 9\nrtsp_server:\n  max_clients: 3\n");
    CHECK(config_load_file(path, &c, &e) == 0 && !c.web.viewers_max && c.web.streams_max == 9 && c.rtsp_server.clients_max == 3,
          "limits someone chose: kept (%d %d %d)", c.web.viewers_max, c.web.streams_max, c.rtsp_server.clients_max);
    unlink(path);
    rmdir(dir);
}

static void test_aspect_scaled(void)
{
    /* The SigmaStar decoder: shrinks only, to multiples of 8, at most 8x. */
    static const struct { unsigned sw, sh, ww, wh, ow, oh; } T[] = {
        { 2592, 1944, 960, 720, 960, 720 },     /* full screen at 720p */
        { 2592, 1944, 1440, 1080, 1440, 1080 }, /* ... at 1080p */
        { 2592, 1944, 480, 360, 480, 360 },     /* 2x2 */
        { 2592, 1944, 240, 180, 328, 248 },     /* 4x4: 8x is the most, the display crops */
        { 2560, 1440, 320, 180, 320, 184 },     /* 1440 / 8 = 180, a multiple of 8 up: 184 */
        { 1920, 1080, 960, 540, 960, 536 },     /* rounded down to 8: the display enlarges 4 lines */
        { 1920, 1080, 1920, 1080, 1920, 1080 }, /* as decoded: no scaler */
        { 704, 576, 640, 360, 640, 360 },       /* anamorphic, at 16:9 */
        { 704, 576, 480, 360, 480, 360 },       /* ... at 4:3 */
        { 704, 576, 1280, 720, 704, 576 },      /* larger: the display enlarges */
        { 704, 576, 960, 540, 704, 536 },       /* one way each */
        { 800, 448, 426, 240, 424, 240 },
        { 800, 448, 1440, 810, 800, 448 },
    };
    for (size_t i = 0; i < sizeof T / sizeof T[0]; ++i) {
        unsigned ow, oh;
        aspect_scaled_size(T[i].sw, T[i].sh, T[i].ww, T[i].wh, 8, 8, &ow, &oh);
        CHECK(ow == T[i].ow && oh == T[i].oh, "%ux%u for %ux%u: %ux%u, not %ux%u", T[i].sw, T[i].sh, T[i].ww, T[i].wh,
              ow, oh, T[i].ow, T[i].oh);
    }
}

static void test_aspect_fill(void)
{
    /* The picture over the whole tile: the rectangle it takes. */
    static const struct { vg_rect_t tile; unsigned aw, ah; vg_rect_t want; } V[] = {
        { { 0, 0, 1280, 720 }, 4, 3, { 0, -120, 1280, 960 } },       /* 4:3 in 16:9: over top and bottom */
        { { 0, 0, 1280, 720 }, 32, 9, { -640, 0, 2560, 720 } },      /* wider: over the sides */
        { { 640, 360, 640, 360 }, 16, 9, { 640, 360, 640, 360 } },   /* the same shape: the tile */
        { { 640, 360, 640, 360 }, 4, 3, { 640, 300, 640, 480 } },
        { { 0, 0, 1280, 720 }, 0, 0, { 0, 0, 1280, 720 } },
    };
    for (size_t i = 0; i < sizeof V / sizeof V[0]; ++i) {
        vg_rect_t r = aspect_cover(&V[i].tile, (vg_ratio_t){ V[i].aw, V[i].ah });
        CHECK(rect_eq(r, V[i].want), "cover %u:%u over %dx%d: %d,%d %dx%d", V[i].aw, V[i].ah, V[i].tile.w,
              V[i].tile.h, r.x, r.y, r.w, r.h);
    }

    /* The part of the picture that shows, in its pixels. */
    static const struct { unsigned sw, sh, aw, ah, tw, th, align; vg_rect_t want; } K[] = {
        { 1920, 1440, 4, 3, 1920, 1080, 2, { 0, 180, 1920, 1080 } },  /* 4:3 full screen at 1080p */
        { 704, 576, 4, 3, 640, 360, 2, { 0, 72, 704, 432 } },         /* anamorphic 4:3 D1 in a 16:9 tile */
        { 704, 576, 16, 9, 480, 360, 2, { 88, 0, 528, 576 } },        /* ... 16:9 D1 in a 4:3 tile */
        { 704, 576, 16, 9, 640, 360, 2, { 0, 0, 704, 576 } },         /* the tile's shape: all of it */
        { 2592, 1944, 0, 0, 1280, 720, 2, { 0, 242, 2592, 1458 } },   /* 0:0: the size's own shape */
        { 960, 720, 4, 3, 1280, 720, 8, { 0, 88, 960, 544 } },        /* to multiples of 8 */
        { 1920, 1080, 16, 9, 0, 0, 2, { 0, 0, 1920, 1080 } },         /* no tile: all of it */
    };
    for (size_t i = 0; i < sizeof K / sizeof K[0]; ++i) {
        vg_rect_t r = aspect_crop(K[i].sw, K[i].sh, (vg_ratio_t){ K[i].aw, K[i].ah }, K[i].tw, K[i].th, K[i].align);
        CHECK(rect_eq(r, K[i].want), "crop %ux%u %u:%u for %ux%u: %d,%d %dx%d", K[i].sw, K[i].sh, K[i].aw, K[i].ah,
              K[i].tw, K[i].th, r.x, r.y, r.w, r.h);
    }

    /* Every camera size and shape, every layout, every output: inside the
     * picture, even, centred, all of it one way, and shown at the camera's
     * shape it is the tile's shape, to within the rounding to 2 px. */
    static const unsigned sizes[][2] = { { 2592, 1944 }, { 2560, 1440 }, { 1920, 1080 }, { 800, 448 }, { 704, 576 } };
    static const vg_ratio_t shapes[] = { { 0, 0 }, { 4, 3 }, { 16, 9 }, { 32, 9 }, { 1, 1 } };
    static const unsigned outs[][2] = { { 1280, 720 }, { 1920, 1080 }, { 1280, 1024 }, { 1440, 900 } };
    int bad = 0, cases = 0;
    for (size_t o = 0; o < 4; ++o)
        for (int n = 1; n <= 4; ++n)
            for (int i = 0; i < n * n; ++i) {
                vg_rect_t ui = cell(n, i, 1280, 720), t = aspect_map(&ui, 1280, 720, outs[o][0], outs[o][1], 2);
                for (size_t z = 0; z < 5; ++z)
                    for (size_t k = 0; k < 5; ++k) {
                        unsigned sw = sizes[z][0], sh = sizes[z][1];
                        vg_ratio_t a = shapes[k].w ? shapes[k] : (vg_ratio_t){ sw, sh };
                        vg_rect_t r = aspect_crop(sw, sh, shapes[k], (unsigned)t.w, (unsigned)t.h, 2);
                        ++cases;
                        int in = r.x >= 0 && r.y >= 0 && r.x + r.w <= (int)sw && r.y + r.h <= (int)sh && r.w > 0 &&
                                 r.h > 0 && !(r.x & 1) && !(r.y & 1) && !(r.w & 1) && !(r.h & 1);
                        int lm = r.x, rm = (int)sw - r.x - r.w, tm = r.y, bm = (int)sh - r.y - r.h;
                        int centred = abs(lm - rm) <= 2 && abs(tm - bm) <= 2;
                        int full = r.w == (int)sw || r.h == (int)sh;
                        /* shown at a: (r.w / sw * a.w) : (r.h / sh * a.h) against t.w : t.h */
                        double shown = (double)r.w * a.w * sh / ((double)r.h * a.h * sw), want = (double)t.w / t.h;
                        int cut = r.w < (int)sw ? r.w : r.h;
                        int shape = fabs(shown / want - 1) <= 2.0 / cut;
                        if (!(in && centred && full && shape)) {
                            if (bad < 10)
                                fprintf(stderr, "  %ux%u %u:%u %dx%d #%d out %ux%u: %d,%d %dx%d for %dx%d\n", sw,
                                        sh, a.w, a.h, n, n, i, outs[o][0], outs[o][1], r.x, r.y, r.w, r.h, t.w, t.h);
                            ++bad;
                        }
                    }
            }
    CHECK(bad == 0, "%d of %d crops wrong", bad, cases);
}

/* Where a platform puts a picture and which part of it shows, all at once. */
static void test_aspect_place(void)
{
    static const vg_rect_t zoom = { 25, 25, 50, 50 };
    static const struct { vg_rect_t tile; unsigned w, h, aw, ah; vg_aspect_t how; vg_rect_t win, src; } V[] = {
        /* no shape said: the picture's own, fitted */
        { { 0, 0, 1280, 720 }, 640, 480, 0, 0, VG_ASPECT_FIT, { 160, 0, 960, 720 }, { 0, 0, 640, 480 } },
        /* D1 at 4:3 */
        { { 0, 0, 1280, 720 }, 704, 576, 4, 3, VG_ASPECT_FIT, { 160, 0, 960, 720 }, { 0, 0, 704, 576 } },
        { { 0, 0, 640, 360 }, 704, 576, 4, 3, VG_ASPECT_STRETCH, { 0, 0, 640, 360 }, { 0, 0, 704, 576 } },
        { { 0, 0, 640, 360 }, 704, 576, 4, 3, VG_ASPECT_FILL, { 0, 0, 640, 360 }, { 0, 72, 704, 432 } },
    };
    for (size_t i = 0; i < sizeof V / sizeof V[0]; ++i) {
        vg_rect_t win, src, z0 = { 0, 0, 0, 0 };
        vg_ratio_t a = { V[i].aw, V[i].ah };
        aspect_place(&V[i].tile, V[i].w, V[i].h, a, V[i].how, NULL, 2, &win, &src);
        CHECK(rect_eq(win, V[i].win) && rect_eq(src, V[i].src), "place #%zu: %d,%d %dx%d from %d,%d %dx%d", i, win.x,
              win.y, win.w, win.h, src.x, src.y, src.w, src.h);
        aspect_place(&V[i].tile, V[i].w, V[i].h, a, V[i].how, &z0, 2, &win, &src);
        CHECK(rect_eq(win, V[i].win) && rect_eq(src, V[i].src), "place #%zu: an empty zoom is none", i);

        /* zoomed: aspect_zoom's answer on the same window and part */
        vg_rect_t zw, zs;
        aspect_place(&V[i].tile, V[i].w, V[i].h, a, V[i].how, &zoom, 2, &win, &src);
        CHECK(aspect_zoom(&V[i].tile, &V[i].win, &V[i].src, &zoom, 2, &zw, &zs) && rect_eq(win, zw) && rect_eq(src, zs),
              "place #%zu zoomed: %d,%d %dx%d from %d,%d %dx%d", i, win.x, win.y, win.w, win.h, src.x, src.y, src.w,
              src.h);
    }
}

/* Digital zoom: the window and the part of the picture under a zoom
 * (aspect_zoom), and SigmaStar's port with fill and its decoder's size. */
static int z_rect(int x, int y, int w, int h, vg_rect_t r) { return r.x == x && r.y == y && r.w == w && r.h == h; }

/* The MMZ's free size from /proc/media-mem (hi_mmz.c), as hi3520dv200's
 * mmz.ko prints it: the Console's hardware JPEG is set up only where it
 * leaves the mode's margin free. */
static void test_hi_mmz(void)
{
    char dir[] = "/tmp/vigil-mmz-XXXXXX", path[128];
    if (!mkdtemp(dir)) return;
    snprintf(path, sizeof path, "%s/media-mem", dir);
    FILE *f = fopen(path, "w");
    if (!f) return;
    fputs("+---ZONE: PHYS(0x84000000, 0x89FFFFFF), GFP=0, nBYTES=98304KB,    NAME=\"anonymous\"\n"
          "   |-MMB: phys(0x84000000, 0x847E9FFF), kvirt=0xC6000000, flags=0x00000003, length=8104KB,    "
          "name=\"hifb_layer0\"\n"
          "\n---MMZ_USE_INFO:\n total size=98304KB(96MB),used=92774KB(90MB + 614KB),remain=5530KB(5MB + 410KB),"
          "zone_number=1,block_number=60\n", f);
    fclose(f);
    CHECK(hi_mmz_free_kb(path) == 5530, "hi_mmz: remain 5530 KiB (%ld)", hi_mmz_free_kb(path));
    CHECK(hi_mmz_total_kb(path) == 98304, "hi_mmz: total 98304 KiB (%ld)", hi_mmz_total_kb(path));
    /* 720p's JPEG: a 1382400-byte picture and a 921600-byte stream buffer */
    CHECK(!hi_mmz_room(path, 1382400 + 921600, 4096), "hi_mmz: 2250 KiB more leave less than 4096 free");
    CHECK(hi_mmz_room(path, 1382400 + 921600, 2048), "hi_mmz: 2250 KiB more leave 2048 free");
    CHECK(!hi_mmz_room(path, 3700ull * 1024, 2048), "hi_mmz: 3700 KiB more leave less than 2048 free");
    unlink(path);
    CHECK(hi_mmz_free_kb(path) == -1 && hi_mmz_room(path, 1ull << 30, 2048), "hi_mmz: not known: not refused");
    f = fopen(path, "w");
    if (f) {
        fputs("+---ZONE: PHYS(0x84000000, 0x89FFFFFF), GFP=0, nBYTES=98304KB,    NAME=\"anonymous\"\n", f);
        fclose(f);
    }
    CHECK(hi_mmz_free_kb(path) == -1, "hi_mmz: no summary line: not known");
    unlink(path);
    rmdir(dir);
}

/* hi3536dv100's zero channel and snapshots (hi_pic.c): VO's NV21 pictures
 * into the planar screen, where the output shows them. */
static void test_hi_pic(void)
{
    /* A 1080p output with 5% margins: the inner rectangle 96,54 1728x972.
     * A 2x2 tile's picture at its top left (96,54 864x486 on the output)
     * is the screen's 0,0 640x360. */
    vg_rect_t inner = { 96, 54, 1728, 972 }, v = { 96, 54, 864, 486 };
    vg_rect_t r = hi_pic_screen_rect(&v, &inner, 1280, 720);
    CHECK(r.x == 0 && r.y == 0 && r.w == 640 && r.h == 360, "hi_pic tile: %d,%d %dx%d", r.x, r.y, r.w, r.h);
    /* a fitted 4:3 picture in the right half, odd edges: even, on the screen */
    v = (vg_rect_t){ 96 + 864 + 107, 54 + 486, 649, 487 };
    r = hi_pic_screen_rect(&v, &inner, 1280, 720);
    CHECK(!(r.x & 1) && !(r.y & 1) && !(r.w & 1) && !(r.h & 1) && r.x >= 640 && r.y == 360 && r.x + r.w <= 1280 &&
          r.y + r.h <= 720 && r.w > 470 && r.w < 484, "hi_pic fitted: %d,%d %dx%d", r.x, r.y, r.w, r.h);
    /* outside the inner rectangle (in the margins): nothing */
    v = (vg_rect_t){ 0, 0, 90, 50 };
    r = hi_pic_screen_rect(&v, &inner, 1280, 720);
    CHECK(r.w == 0 || r.h == 0, "hi_pic in the margins: %d,%d %dx%d", r.x, r.y, r.w, r.h);

    /* An 8x4 NV21 picture with padded rows: Y = 10 * column + row, each
     * chroma pair V = 100 + its column, U = 200 + its row. */
    enum { SW = 8, SH = 4, YS = 16, CS = 12 };
    unsigned char sy[YS * SH], sc[CS * SH / 2];
    memset(sy, 0xee, sizeof sy);
    memset(sc, 0xee, sizeof sc);
    for (int y = 0; y < SH; ++y)
        for (int x = 0; x < SW; ++x) sy[y * YS + x] = (unsigned char)(10 * x + y);
    for (int y = 0; y < SH / 2; ++y)
        for (int x = 0; x < SW / 2; ++x) {
            sc[y * CS + 2 * x] = (unsigned char)(100 + x);
            sc[y * CS + 2 * x + 1] = (unsigned char)(200 + y);
        }
    hi_sp420_t src = { sy, sc, SW, SH, YS, CS };
    /* Drawn twice its size at 2,2 of a 24x12 screen: each pixel doubled,
     * U and V in their own planes, nothing outside the rectangle touched. */
    enum { DW = 24, DH = 12 };
    unsigned char dy[DW * DH], du[DW / 2 * DH / 2], dv[DW / 2 * DH / 2], row[YS];
    memset(dy, 1, sizeof dy);
    memset(du, 2, sizeof du);
    memset(dv, 3, sizeof dv);
    hal_pic_t dst = { dy, du, dv, DW, DH, DW, DW / 2 };
    r = (vg_rect_t){ 2, 2, 16, 8 };
    hi_pic_draw(&dst, &r, &src, row);
    int bad = 0;
    for (int y = 0; y < DH; ++y)
        for (int x = 0; x < DW; ++x) {
            int in = x >= 2 && x < 18 && y >= 2 && y < 10;
            int want = in ? 10 * ((x - 2) / 2) + (y - 2) / 2 : 1;
            bad += dy[y * DW + x] != want;
        }
    for (int y = 0; y < DH / 2; ++y)
        for (int x = 0; x < DW / 2; ++x) {
            int in = x >= 1 && x < 9 && y >= 1 && y < 5;
            bad += du[y * (DW / 2) + x] != (in ? 200 + (y - 1) / 2 : 2);
            bad += dv[y * (DW / 2) + x] != (in ? 100 + (x - 1) / 2 : 3);
        }
    CHECK(bad == 0, "hi_pic_draw: %d pixels wrong", bad);
    /* Halved: every other pixel. */
    memset(dy, 1, sizeof dy);
    r = (vg_rect_t){ 0, 0, 4, 2 };
    hi_pic_draw(&dst, &r, &src, row);
    CHECK(dy[0] == 0 && dy[1] == 20 && dy[2] == 40 && dy[3] == 60 && dy[4] == 1 && dy[DW] == 2 && dy[DW + 1] == 22 &&
          du[0] == 200 && dv[0] == 100 && dv[1] == 102, "hi_pic_draw halved: %u %u %u %u / %u %u, U %u V %u %u",
          dy[0], dy[1], dy[2], dy[3], dy[DW], dy[DW + 1], du[0], dv[0], dv[1]);
    /* The still: whole, planar, packed rows. */
    hal_pic_t st;
    CHECK(hi_pic_copy(&src, 1, &st) == 0 && st.w == SW && st.h == SH && st.ys == SW && st.cs == SW / 2 &&
          st.y[1 * SW + 3] == 31 && st.u[1 * (SW / 2) + 2] == 201 && st.v[2] == 102 && st.u == st.y + SW * SH &&
          st.v == st.u + SW * SH / 4, "hi_pic_copy");
    free(st.y);

    /* sp420 (every platform's semi-planar pictures): the same rows read as
     * NV12 (U first: SigmaStar, Rockchip, Intel) swap the planes; a part
     * of it at its own size (a DRM tile's still) starts at its corner. */
    sp420_t nv12 = { sy, sc, SW, SH, YS, CS, 0 };
    CHECK(sp420_copy(&nv12, NULL, &st) == 0 && st.u[2] == 102 && st.v[1 * (SW / 2) + 2] == 201 &&
          st.y[1 * SW + 3] == 31, "sp420_copy NV12: U %u V %u", st.u[2], st.v[1 * (SW / 2) + 2]);
    free(st.y);
    vg_rect_t part = { 4, 2, 4, 2 };
    CHECK(sp420_copy(&nv12, &part, &st) == 0 && st.w == 4 && st.h == 2 && st.y[0] == 42 && st.y[1] == 52 &&
              st.y[4] == 43 && st.u[0] == 102 && st.u[1] == 103 && st.v[0] == 201,
          "sp420_copy part: %ux%u Y %u %u %u U %u %u V %u", st.w, st.h, st.y[0], st.y[1], st.y[4], st.u[0], st.u[1],
          st.v[0]);
    free(st.y);
    part = (vg_rect_t){ 6, 0, 4, 2 };
    CHECK(sp420_copy(&nv12, &part, &st) < 0, "sp420_copy: a part past the picture refused");
    memset(du, 2, sizeof du);
    memset(dv, 3, sizeof dv);
    r = (vg_rect_t){ 0, 0, 8, 4 };
    sp420_draw(&dst, &r, &nv12, row);
    CHECK(du[0] == 100 && dv[0] == 200 && du[1] == 101, "sp420_draw NV12: U %u V %u", du[0], dv[0]);
}

/* A picture made smaller as it is copied out: each pixel the mean of those
 * it covers, the chroma's planes by the layout, the padding never read. */
static void test_sp420_shrink(void)
{
    enum { W = 20, H = 12, S = 32 };
    unsigned char y[S * H], c[S * H / 2];
    memset(y, 0xee, sizeof y);
    memset(c, 0xee, sizeof c);
    for (int r = 0; r < H; ++r)
        for (int x = 0; x < W; ++x) y[r * S + x] = (unsigned char)(x + 10 * r);
    for (int r = 0; r < H / 2; ++r)
        for (int x = 0; x < W / 2; ++x) {
            c[r * S + 2 * x] = (unsigned char)(100 + x);        /* NV12: U first */
            c[r * S + 2 * x + 1] = (unsigned char)(200 + r);
        }
    for (int vu = 0; vu < 2; ++vu) {
        sp420_t s = { y, c, W, H, S, S, vu };
        hal_pic_t p;
        CHECK(sp420_shrink(&s, 1, &p) == 0 && p.w == W && p.h == H && p.y[W + 3] == 13, "sp420_shrink by 1: a copy");
        free(p.y);
        for (int by = 2; by <= 4; by += 2) {
            int w = W / by & ~1, h = H / by & ~1, bad = 0;
            if (sp420_shrink(&s, (unsigned)by, &p) != 0) {
                CHECK(0, "sp420_shrink by %d", by);
                continue;
            }
            const unsigned char *a = vu ? p.v : p.u, *b = vu ? p.u : p.v;
            for (int r = 0; r < h; ++r)
                for (int x = 0; x < w; ++x) {
                    /* the mean of a ramp: its middle, .5 rounded up */
                    int twice = 2 * (x * by + 10 * r * by) + 11 * (by - 1);
                    bad += p.y[r * w + x] != (twice + 1) / 2;
                }
            for (int r = 0; r < h / 2; ++r)
                for (int x = 0; x < w / 2; ++x) {
                    bad += a[r * (w / 2) + x] != 100 + (2 * x * by + by) / 2;
                    bad += b[r * (w / 2) + x] != 200 + (2 * r * by + by) / 2;
                }
            CHECK((int)p.w == w && (int)p.h == h && (int)p.ys == w && (int)p.cs == w / 2 && !bad,
                  "sp420_shrink by %d, %s: %ux%u, %d wrong", by, vu ? "NV21" : "NV12", p.w, p.h, bad);
            free(p.y);
        }
        CHECK(sp420_shrink(&s, 3, &p) < 0, "sp420_shrink by 3 refused");
        s.w = 6;
        CHECK(sp420_shrink(&s, 4, &p) < 0, "sp420_shrink: nothing left of 6 pixels by 4");
    }
}

static void test_pic_room(void)
{
    const long long K = 1024;
    /* the second pictures: a size asked, a part cut out whatever its size */
    const long long big[3] = { 6 << 20 }, hd[3] = { 1920 * 1080 * 3 / 2, 0, 0 };
    const long long part[3] = { 1280 * 720 * 3 / 2, 1280 * 720 * 3 / 2, 648 * 486 * 3 / 2 };
    CHECK(pic_room(3840, 2160, NULL, -1) == 1, "pic_room: memory not known: as it is");
    CHECK(pic_room(2592, 1944, NULL, 34500 * K) == 1, "pic_room: 5 MP with 34 MiB (made on an SSR621Q)");
    CHECK(pic_room(2592, 1944, NULL, 13500 * K) == 2, "pic_room: 5 MP with 13 MiB (killed the recorder there): halved");
    CHECK(pic_room(2592, 1944, big, 22000 * K) == 2 &&
              pic_room(2592, 1944, NULL, 22000 * K) == 1,
          "pic_room: a second picture beside it counts");
    CHECK(pic_room(3840, 2160, NULL, 27000 * K) == 1 &&
              pic_room(3840, 2160, NULL, 15000 * K) == 2 &&
              pic_room(3840, 2160, NULL, 13500 * K) == 4, "pic_room: 4K, less and less");
    CHECK(pic_room(640, 360, NULL, 3600 * K) == 1 && pic_room(3840, 2160, NULL, 4200 * K) == 4 &&
              pic_room(640, 360, NULL, 3000 * K) == 0 && pic_room(3840, 2160, NULL, 3900 * K) == 0,
          "pic_room: a small one with less kept, never without");
    CHECK(pic_room(7680, 4320, NULL, 5000 * K) == 0, "pic_room: 8K with 5 MiB: none");
    CHECK(pic_room(3840, 2160, hd, 13 * 1024 * K) == 4,
          "pic_room: made smaller than was asked for: no second picture, so none counted");
    CHECK(pic_room(2592, 1944, NULL, 3700 * K) == 4 && pic_room(2592, 1944, part, 3700 * K) == 0,
          "pic_room: a part of it cut out is a second picture whatever its size");
}

static void test_aspect_zoom(void)
{
    const int ONE = VG_ZOOM_ONE, H2 = VG_ZOOM_ONE / 2, Q = VG_ZOOM_ONE / 4;
    vg_rect_t t = { 0, 0, 1280, 720 }, src = { 0, 0, 1920, 1080 }, w, c;
    vg_rect_t none = { 0, 0, ONE, ONE }, centre2 = { Q, Q, H2, H2 };
    CHECK(!aspect_zoom(&t, &t, &src, NULL, 2, &w, &c) && !aspect_zoom(&t, &t, &src, &none, 2, &w, &c) &&
          z_rect(0, 0, 1280, 720, w) && z_rect(0, 0, 1920, 1080, c), "no zoom: as at 1x");
    CHECK(!aspect_zoomed(NULL) && !aspect_zoomed(&none) && aspect_zoomed(&centre2), "aspect_zoomed");
    /* 2x in the middle of a stretched 16:9 picture: the middle quarter. */
    CHECK(aspect_zoom(&t, &t, &src, &centre2, 2, &w, &c) && z_rect(0, 0, 1280, 720, w) &&
          z_rect(480, 270, 960, 540, c), "2x in the middle: %d,%d %dx%d", c.x, c.y, c.w, c.h);
    /* 4:3 fitted (bars at the sides, 160 px each), 2x at the left edge:
     * the left bar's part stays a bar, the window starts at 320. */
    vg_rect_t fit = { 160, 0, 960, 720 }, s43 = { 0, 0, 1440, 1080 }, left = { 0, Q, H2, H2 };
    CHECK(aspect_zoom(&t, &fit, &s43, &left, 2, &w, &c) && z_rect(320, 0, 960, 720, w) &&
          z_rect(0, 270, 720, 540, c), "2x at the left of a fitted 4:3: %d,%d %dx%d of %d,%d %dx%d", w.x, w.y,
          w.w, w.h, c.x, c.y, c.w, c.h);
    /* All bar: the picture's nearest edge, a sliver. */
    vg_rect_t bar = { 0, 0, ONE / 8, ONE / 8 };
    CHECK(aspect_zoom(&t, &fit, &s43, &bar, 2, &w, &c) && w.w == 2 && w.x == 1278 && c.x == 0 && c.w == 2,
          "8x in the bar: %d,%d %dx%d", w.x, w.y, w.w, w.h);
    /* A tile elsewhere on the screen; the source part a crop of its own. */
    vg_rect_t t2 = { 640, 360, 640, 360 }, s2 = { 100, 50, 640, 360 };
    CHECK(aspect_zoom(&t2, &t2, &s2, &centre2, 2, &w, &c) && z_rect(640, 360, 640, 360, w) &&
          z_rect(260, 140, 320, 180, c), "a tile at 640,360: %d,%d %dx%d", c.x, c.y, c.w, c.h);
    /* Out of range is clamped into the tile. */
    vg_rect_t past = { ONE, -5, H2, H2 };
    CHECK(aspect_zoom(&t, &t, &src, &past, 2, &w, &c) && z_rect(960, 0, 960, 540, c), "clamped: %d,%d %dx%d",
          c.x, c.y, c.w, c.h);

    /* Any zoom: a point of the tile shows what was at its place in the
     * zoomed part at 1x (to within the rounding), edges aligned, inside. */
    int bad = 0, cases = 0;
    static const vg_rect_t tiles[] = { { 0, 0, 1280, 720 }, { 640, 0, 640, 360 }, { 426, 240, 426, 240 } };
    for (size_t ti = 0; ti < 3; ++ti)
        for (int f = 0; f < 2; ++f)
            for (int zi = 0; zi < 200; ++zi) {
                const vg_rect_t *tt = &tiles[ti];
                vg_rect_t win = f ? aspect_fit(tt, (vg_ratio_t){ 4, 3 }, 2) : *tt, s = { 0, 0, 2560, 1920 };
                if (!f) s = (vg_rect_t){ 0, 240, 2560, 1440 };
                int zw = ONE / 8 + (int)((unsigned)zi * 2654435761u % (unsigned)(ONE - ONE / 8));
                vg_rect_t z = { (int)((unsigned)zi * 40503u % (unsigned)(ONE - zw + 1)),
                                (int)((unsigned)zi * 9973u % (unsigned)(ONE - zw + 1)), zw, zw };
                aspect_zoom(tt, &win, &s, &z, 2, &w, &c);
                ++cases;
                int ok = w.x >= tt->x && w.x + w.w <= tt->x + tt->w && w.y >= tt->y && w.y + w.h <= tt->y + tt->h &&
                         c.x >= s.x && c.x + c.w <= s.x + s.w && c.y >= s.y && c.y + c.h <= s.y + s.h &&
                         !(w.x & 1) && !(w.w & 1) && !(c.x & 1) && !(c.w & 1) && w.w >= 2 && c.w >= 2;
                /* the window's middle */
                double mx = w.x + w.w / 2.0, my = w.y + w.h / 2.0;
                double cx = c.x + c.w / 2.0, cy = c.y + c.h / 2.0;
                /* where the middle was at 1x, and what showed there */
                double ux = tt->x + (z.x + (mx - tt->x) / tt->w * z.w) / ONE * tt->w;
                double uy = tt->y + (z.y + (my - tt->y) / tt->h * z.h) / ONE * tt->h;
                double sx = s.x + (ux - win.x) / win.w * s.w, sy = s.y + (uy - win.y) / win.h * s.h;
                double px = (double)s.w / win.w * ((double)z.w / ONE) * 3 + 3;    /* a few window pixels */
                ok &= fabs(sx - cx) <= px && fabs(sy - cy) <= px * 2;
                if (!ok) {
                    if (bad < 5)
                        fprintf(stderr, "  tile %d,%d %dx%d zoom %d,%d %d: win %d,%d %dx%d src %d,%d %dx%d (%f,%f)\n",
                                tt->x, tt->y, tt->w, tt->h, z.x, z.y, z.w, w.x, w.y, w.w, w.h, c.x, c.y, c.w, c.h,
                                sx, sy);
                    ++bad;
                }
            }
    CHECK(bad == 0, "%d of %d zooms wrong", bad, cases);

    /* SigmaStar: the port's window and zoom-in window. A 2560x1440 picture
     * decoded to 1280x720 full screen: 2x in the middle is its middle
     * 640x360, even. */
    vg_rect_t full = { 0, 0, 1280, 720 };
    sstar_port(&full, (vg_ratio_t){ 16, 9 }, VG_ASPECT_FIT, &centre2, 1280, 720, &w, &c);
    CHECK(z_rect(0, 0, 1280, 720, w) && z_rect(320, 180, 640, 360, c), "sigmastar 2x: %d,%d %dx%d", c.x, c.y,
          c.w, c.h);
    /* Fill: a 4:3 704x576 picture over a 16:9 tile, cut top and bottom
     * (0,72 704x432 at 1x), then 2x in the middle of that: even edges,
     * never larger than the window (the display only enlarges). */
    vg_rect_t q = { 640, 360, 640, 360 };
    sstar_port(&q, (vg_ratio_t){ 4, 3 }, VG_ASPECT_FILL, NULL, 640, 524, &w, &c);
    vg_rect_t c1 = c;
    sstar_port(&q, (vg_ratio_t){ 4, 3 }, VG_ASPECT_FILL, &centre2, 640, 524, &w, &c);
    CHECK(z_rect(640, 360, 640, 360, w) && c1.w == 640 && c1.y > 0 && c.w == 320 && c.h == c1.h / 2 &&
          abs(c.x - 160) <= 2 && abs(c.y - (c1.y + c1.h / 4)) <= 2 && !(c.x & 1) && !(c.y & 1) && !(c.h & 1),
          "sigmastar fill 2x: %d,%d %dx%d of %d,%d %dx%d", c.x, c.y, c.w, c.h, c1.x, c1.y, c1.w, c1.h);
    /* Fit with odd numbers everywhere: still even. */
    vg_rect_t odd = { 0, 0, 1280, 720 }, zo = { 12345, 23457, 21845, 21845 };
    sstar_port(&odd, (vg_ratio_t){ 4, 3 }, VG_ASPECT_FIT, &zo, 954, 718, &w, &c);
    CHECK(!(w.x & 1) && !(w.y & 1) && !(w.w & 1) && !(w.h & 1) && !(c.x & 1) && !(c.y & 1) && !(c.w & 1) &&
          !(c.h & 1) && c.w <= w.w && c.h <= w.h && c.x + c.w <= 954 && c.y + c.h <= 718,
          "sigmastar 3x fitted: %d,%d %dx%d in %d,%d %dx%d", c.x, c.y, c.w, c.h, w.x, w.y, w.w, w.h);
    /* The decoder: 1x the window's size, zoomed up to 2, 4, 8 times it,
     * rounded down (1.5x: 1x; 3x: 2x), never past the picture. */
    unsigned ow, oh;
    vg_rect_t z15 = { 0, 0, ONE * 2 / 3, ONE * 2 / 3 }, z3 = { 0, 0, ONE / 3, ONE / 3 }, z8 = { 0, 0, ONE / 8, ONE / 8 };
    sstar_out_size(&full, (vg_ratio_t){ 16, 9 }, VG_ASPECT_FIT, NULL, 3840, 2160, &ow, &oh);
    CHECK(ow == 1280 && oh == 720, "decoder 1x: %ux%u", ow, oh);
    sstar_out_size(&full, (vg_ratio_t){ 16, 9 }, VG_ASPECT_FIT, &z15, 3840, 2160, &ow, &oh);
    CHECK(ow == 1280 && oh == 720, "decoder 1.5x: %ux%u", ow, oh);
    sstar_out_size(&full, (vg_ratio_t){ 16, 9 }, VG_ASPECT_FIT, &z3, 3840, 2160, &ow, &oh);
    CHECK(ow == 2560 && oh == 1440, "decoder 3x: %ux%u", ow, oh);
    sstar_out_size(&full, (vg_ratio_t){ 16, 9 }, VG_ASPECT_FIT, &z8, 3840, 2160, &ow, &oh);
    CHECK(ow == 3840 && oh == 2160, "decoder 8x: the picture's own %ux%u", ow, oh);
}

/* ---- au_norm --------------------------------------------------------------- */

typedef struct { int n, keys; size_t len; int sps_count; uint8_t last[1 << 20]; } sink_t;

static void sink(void *user, const vg_au_t *au)
{
    sink_t *s = user;
    ++s->n;
    s->keys += au->key;
    s->len = au->len;
    memcpy(s->last, au->data, au->len < sizeof s->last ? au->len : sizeof s->last);
    size_t pos = 0, nl;
    const uint8_t *nal;
    s->sps_count = 0;
    while ((nal = au_next_nal(au->data, au->len, &pos, &nl)) != NULL)
        if (nal_type(au->codec, nal) == (au->codec == VG_CODEC_H264 ? 7 : 33)) ++s->sps_count;
}

/* Split a stream into NAL units with start codes, for building AUs. */
typedef struct { const uint8_t *p; size_t len; int type; } nalref_t;

static int split(const uint8_t *b, size_t len, vg_codec_t c, nalref_t *out, int max)
{
    size_t pos = 0, nl;
    const uint8_t *nal;
    int n = 0;
    while (n < max && (nal = au_next_nal(b, len, &pos, &nl)) != NULL) {
        out[n].p = nal;
        out[n].len = nl;
        out[n].type = nal_type(c, nal);
        ++n;
    }
    return n;
}

static vg_au_t make_au(vg_codec_t c, nalref_t *nals, int count, uint8_t *buf)
{
    size_t o = 0;
    for (int i = 0; i < count; ++i) {
        memcpy(buf + o, "\0\0\0\1", 4);
        memcpy(buf + o + 4, nals[i].p, nals[i].len);
        o += 4 + nals[i].len;
    }
    vg_au_t au = { .codec = c, .data = buf, .len = o };
    return au;
}

static void test_au_norm(void)
{
    static sink_t s;
    static uint8_t buf[1 << 20];
    static nalref_t nals[4096];
    size_t len;
    uint8_t *b = load("majestic_1080p.h265", &len);
    int n = split(b, len, VG_CODEC_H265, nals, 4096);
    CHECK(n > 10 && nals[0].type == 32 && nals[1].type == 33 && nals[2].type == 34 && nals[3].type == 19,
          "majestic stream starts VPS SPS PPS IDR (got %d %d %d %d)", nals[0].type, nals[1].type, nals[2].type, nals[3].type);

    au_norm_t a;
    au_norm_init(&a, VG_CODEC_H265);
    memset(&s, 0, sizeof s);

    /* A P-frame before any keyframe is dropped. */
    vg_au_t au = make_au(VG_CODEC_H265, &nals[4], 1, buf);
    au_norm_push(&a, &au, sink, &s);
    CHECK(s.n == 0, "P before keyframe emitted");

    /* majestic: parameter sets as their own "frame", then the IDR. */
    au = make_au(VG_CODEC_H265, &nals[0], 3, buf);
    au_norm_push(&a, &au, sink, &s);
    CHECK(s.n == 0, "parameter-set-only AU emitted");
    au = make_au(VG_CODEC_H265, &nals[3], 1, buf);
    au_norm_push(&a, &au, sink, &s);
    CHECK(s.n == 1 && s.keys == 1 && s.sps_count == 1, "IDR: n=%d keys=%d sps=%d", s.n, s.keys, s.sps_count);
    CHECK(a.info_gen == 1 && a.info.width == 1920 && a.info.height == 1080, "stream info");

    /* A later IDR without in-band parameter sets gets the cached ones. */
    au = make_au(VG_CODEC_H265, &nals[3], 1, buf);
    au_norm_push(&a, &au, sink, &s);
    CHECK(s.n == 2 && s.sps_count == 1, "cached parameter sets prepended (sps=%d)", s.sps_count);

    /* P-frames pass; after a discontinuity they wait for a keyframe. */
    au = make_au(VG_CODEC_H265, &nals[4], 1, buf);
    au_norm_push(&a, &au, sink, &s);
    CHECK(s.n == 3, "P after keyframe");
    au.discont = 1;
    au_norm_push(&a, &au, sink, &s);
    au.discont = 0;
    au_norm_push(&a, &au, sink, &s);
    CHECK(s.n == 3, "P after discontinuity emitted");
    au = make_au(VG_CODEC_H265, &nals[3], 1, buf);
    au_norm_push(&a, &au, sink, &s);
    CHECK(s.n == 4 && s.keys == 3, "keyframe after discontinuity");
    CHECK(a.info_gen == 1, "info_gen stable for the same SPS");

    /* A keyframe that carries its SPS but not its VPS/PPS gets the cached
     * VPS and PPS (not "has an SPS, so it has them all"). */
    nalref_t sps_idr[2] = { nals[1], nals[3] };
    au = make_au(VG_CODEC_H265, sps_idr, 2, buf);
    au_norm_push(&a, &au, sink, &s);
    {
        size_t pos = 0, nl;
        const uint8_t *nal;
        int vps = 0, pps = 0;
        while ((nal = au_next_nal(s.last, s.len, &pos, &nl)) != NULL) {
            vps += nal_type(VG_CODEC_H265, nal) == 32;
            pps += nal_type(VG_CODEC_H265, nal) == 34;
        }
        CHECK(s.n == 5 && s.sps_count == 1 && vps == 1 && pps == 1,
              "SPS-only keyframe: sps=%d vps=%d pps=%d", s.sps_count, vps, pps);
    }

    au_norm_free(&a);

    /* Parameter sets behind the slice in one AU (an RTP camera without
     * marker bits that stamps its SPS and PPS with the last picture's
     * time): cached all the same, here from a P-frame that is itself
     * dropped (no keyframe yet), and given to the next keyframe. */
    au_norm_init(&a, VG_CODEC_H265);
    memset(&s, 0, sizeof s);
    nalref_t p_ps[4] = { nals[4], nals[0], nals[1], nals[2] };
    au = make_au(VG_CODEC_H265, p_ps, 4, buf);
    au_norm_push(&a, &au, sink, &s);
    CHECK(s.n == 0 && a.ps_len[0] && a.ps_len[1] && a.ps_len[2] && a.info_gen == 1 && a.info.width == 1920,
          "PS after the slice: cached (vps %zu sps %zu pps %zu, gen %u)", a.ps_len[0], a.ps_len[1], a.ps_len[2],
          a.info_gen);
    au = make_au(VG_CODEC_H265, &nals[3], 1, buf);
    au_norm_push(&a, &au, sink, &s);
    CHECK(s.n == 1 && s.keys == 1 && s.sps_count == 1, "... and put before the next keyframe (sps=%d)", s.sps_count);
    /* behind a keyframe's slice: cached, not counted as this picture's
     * (it gets the cached ones in front too) */
    nalref_t idr_ps[4] = { nals[3], nals[0], nals[1], nals[2] };
    au = make_au(VG_CODEC_H265, idr_ps, 4, buf);
    au_norm_push(&a, &au, sink, &s);
    CHECK(s.n == 2 && s.keys == 2 && s.sps_count == 2, "IDR then PS: a keyframe, PS in front (sps=%d)", s.sps_count);
    /* A different PPS behind a keyframe's slice is the next picture's:
     * this keyframe still gets the cached one in front, the next the new. */
    {
        static uint8_t pps2[256];
        CHECK(nals[2].len < sizeof pps2, "PPS fits");
        memcpy(pps2, nals[2].p, nals[2].len);
        pps2[nals[2].len] = 0x80;                       /* one more byte: another PPS */
        nalref_t idr_pps2[2] = { nals[3], { pps2, nals[2].len + 1, 34 } };
        au = make_au(VG_CODEC_H265, idr_pps2, 2, buf);
        au_norm_push(&a, &au, sink, &s);
        size_t pos = 0, nl;
        const uint8_t *nal, *first = NULL;
        size_t first_len = 0;
        while ((nal = au_next_nal(s.last, s.len, &pos, &nl)) != NULL)
            if (nal_type(VG_CODEC_H265, nal) == 34) { first = nal; first_len = nl; break; }
        CHECK(s.n == 3 && first && first_len == nals[2].len && memcmp(first, nals[2].p, nl) == 0,
              "trailing PPS: the keyframe gets the cached one first (len %zu)", first_len);
        au = make_au(VG_CODEC_H265, &nals[3], 1, buf);
        au_norm_push(&a, &au, sink, &s);
        pos = 0;
        first = NULL;
        while ((nal = au_next_nal(s.last, s.len, &pos, &nl)) != NULL)
            if (nal_type(VG_CODEC_H265, nal) == 34) { first = nal; first_len = nl; break; }
        CHECK(s.n == 4 && first && first_len == nals[2].len + 1, "... and the next keyframe the new one (len %zu)",
              first_len);
    }
    au_norm_free(&a);

    /* What the picture is comes from its first slice alone. */
    au_norm_init(&a, VG_CODEC_H265);
    memset(&s, 0, sizeof s);
    au = make_au(VG_CODEC_H265, &nals[0], 4, buf);
    au_norm_push(&a, &au, sink, &s);
    nalref_t p_idr[2] = { nals[4], nals[3] }, idr_p[2] = { nals[3], nals[4] };
    au = make_au(VG_CODEC_H265, p_idr, 2, buf);
    au_norm_push(&a, &au, sink, &s);
    CHECK(s.n == 2 && s.keys == 1, "first slice P, an IDR slice after it: not a keyframe (keys %d)", s.keys);
    au = make_au(VG_CODEC_H265, idr_p, 2, buf);
    au_norm_push(&a, &au, sink, &s);
    CHECK(s.n == 3 && s.keys == 2, "first slice IDR: a keyframe (keys %d)", s.keys);
    au_norm_free(&a);
    free(b);
}

/* ---- the NAL scanner --------------------------------------------------------- */

/* The scanner as it was (byte by byte): the reference au_next_nal must
 * agree with on every buffer. */
static const uint8_t *ref_next_nal(const uint8_t *buf, size_t len, size_t *pos, size_t *nal_len)
{
    size_t i = *pos;
    while (i + 3 <= len && !(buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1)) ++i;
    if (i + 3 > len) return NULL;
    size_t start = i + 3, end = start;
    while (end + 3 <= len && !(buf[end] == 0 && buf[end + 1] == 0 &&
                               (buf[end + 2] == 1 || (buf[end + 2] == 0 && end + 3 < len && buf[end + 3] == 1))))
        ++end;
    if (end + 3 > len) end = len;
    *pos = end;
    *nal_len = end - start;
    return *nal_len ? buf + start : ref_next_nal(buf, len, pos, nal_len);
}

/* 1 when au_next_nal, the au_nals walker (twice) and the reference walk
 * `b` alike; on a difference, says where. */
static int nal_walks_agree(const uint8_t *b, size_t len, const char *what)
{
    size_t p1 = 0, p2 = 0, l1 = 0, l2 = 0, l3 = 0;
    const uint8_t *n1, *n2, *n3;
    int k = 0;
    static au_nals_t w;
    au_nals_init(&w, b, len);
    for (;; ++k) {
        n1 = au_next_nal(b, len, &p1, &l1);
        n2 = ref_next_nal(b, len, &p2, &l2);
        n3 = au_nals_next(&w, &l3);
        if (n1 != n2 || n1 != n3 || (n1 && (l1 != l2 || l1 != l3 || p1 != p2))) {
            CHECK(0, "%s: NAL %d differs: new %td+%zu, walker %td+%zu, old %td+%zu", what, k,
                  n1 ? n1 - b : -1, l1, n3 ? n3 - b : -1, l3, n2 ? n2 - b : -1, l2);
            return 0;
        }
        if (!n1) break;
    }
    au_nals_rewind(&w);
    for (int j = 0; j < k; ++j) {
        size_t l;
        const uint8_t *n = au_nals_next(&w, &l);
        if (!n) { CHECK(0, "%s: rewound walker ends at %d of %d", what, j, k); return 0; }
    }
    CHECK(au_nals_next(&w, &l3) == NULL, "%s: rewound walker has more than %d", what, k);
    return 1;
}

static void test_nal_scan(void)
{
    /* Hand-made cases: what each unit must be. */
    static const struct {
        const char *what;
        uint8_t b[24];
        size_t len;
        int n;                          /* units */
        size_t off[3], nl[3];
    } c[] = {
        { "3-byte codes", { 0, 0, 1, 0x65, 0xAA, 0, 0, 1, 0x41, 0xBB }, 10, 2, { 3, 8 }, { 2, 2 } },
        { "4-byte codes", { 0, 0, 0, 1, 0x67, 0xAA, 0, 0, 0, 1, 0x68 }, 11, 2, { 4, 10 }, { 2, 1 } },
        { "4-byte, the zero not the unit's", { 0, 0, 1, 0x65, 0, 0, 0, 1, 0x41 }, 9, 2, { 3, 8 }, { 1, 1 } },
        { "emulation prevention", { 0, 0, 1, 0x65, 0, 0, 3, 1, 0, 0, 3, 0, 0, 0, 1, 0x41 }, 16, 2, { 3, 15 }, { 8, 1 } },
        { "trailing zeros kept but one", { 0, 0, 1, 0x65, 0xAA, 0, 0, 0, 0, 1, 0x41 }, 11, 2, { 3, 10 }, { 3, 1 } },
        { "zeros at the end", { 0, 0, 1, 0x65, 0xAA, 0, 0, 0 }, 8, 1, { 3 }, { 5 } },
        { "start code at the very end", { 0, 0, 1, 0x65, 0xAA, 0, 0, 1 }, 8, 1, { 3 }, { 2 } },
        { "empty unit skipped", { 0, 0, 1, 0, 0, 1, 0x65 }, 7, 1, { 6 }, { 1 } },
        { "empty unit, 4-byte", { 0, 0, 0, 1, 0, 0, 0, 1, 0x65, 0xCC }, 10, 1, { 8 }, { 2 } },
        { "junk before the first code", { 0x12, 0x34, 0, 0, 1, 0x65 }, 6, 1, { 5 }, { 1 } },
        { "no start code", { 0x12, 0, 0, 2, 0, 1, 0 }, 7, 0, { 0 }, { 0 } },
        { "too short", { 0, 0 }, 2, 0, { 0 }, { 0 } },
        { "one byte unit at the end", { 0, 0, 1, 0x09 }, 4, 1, { 3 }, { 1 } },
    };
    for (size_t k = 0; k < sizeof c / sizeof c[0]; ++k) {
        size_t pos = 0, nl;
        const uint8_t *nal;
        int n = 0;
        while ((nal = au_next_nal(c[k].b, c[k].len, &pos, &nl)) != NULL) {
            if (n < c[k].n)
                CHECK((size_t)(nal - c[k].b) == c[k].off[n] && nl == c[k].nl[n],
                      "nal scan, %s: unit %d at %td+%zu, want %zu+%zu", c[k].what, n, nal - c[k].b, nl,
                      c[k].off[n], c[k].nl[n]);
            ++n;
        }
        CHECK(n == c[k].n, "nal scan, %s: %d units, want %d", c[k].what, n, c[k].n);
        nal_walks_agree(c[k].b, c[k].len, c[k].what);
    }

    /* A start code at every alignment, 3- and 4-byte, after units of every
     * length 1..9 (the skip of three must not step over one), and a buffer
     * cut at every length. */
    static uint8_t b[256];
    for (int sc = 3; sc <= 4; ++sc)
        for (size_t lead = 0; lead < 8; ++lead)
            for (size_t ul = 1; ul <= 9; ++ul) {
                size_t o = 0;
                for (size_t i = 0; i < lead; ++i) b[o++] = 0x55;
                for (int r = 0; r < 3; ++r) {
                    if (sc == 4) b[o++] = 0;
                    b[o++] = 0; b[o++] = 0; b[o++] = 1;
                    for (size_t i = 0; i < ul; ++i) b[o++] = (uint8_t)(0x40 + i);
                }
                size_t pos = 0, nl;
                int n = 0;
                while (au_next_nal(b, o, &pos, &nl)) { CHECK(nl == ul, "nal scan: unit of %zu after %zu, got %zu", ul, lead, nl); ++n; }
                CHECK(n == 3, "nal scan: %d-byte codes, lead %zu, units of %zu: %d found", sc, lead, ul, n);
                for (size_t cut = 0; cut <= o; ++cut) nal_walks_agree(b, cut, "cut buffer");
            }
    /* au_find_start_code against a plain search, a code at each offset. */
    for (size_t at = 0; at + 3 <= 40; ++at) {
        memset(b, 0xFF, 40);
        b[at] = 0; b[at + 1] = 0; b[at + 2] = 1;
        for (size_t from = 0; from <= 40; ++from) {
            size_t want = from <= at ? at : 40;
            CHECK(au_find_start_code(b, 40, from) == want, "start code at %zu from %zu: %zu", at, from,
                  au_find_start_code(b, 40, from));
        }
    }

    /* Random buffers made mostly of 00, 01 and 03 (where start codes and
     * emulation prevention live), every length, walked both ways. */
    uint32_t r = 12345;
    static uint8_t rb[512];
    int bad = 0;
    for (int it = 0; it < 20000 && !bad; ++it) {
        size_t len = (size_t)(it % 200) + 1;
        for (size_t i = 0; i < len; ++i) {
            r = r * 1103515245u + 12345u;
            unsigned v = (r >> 16) & 7;
            rb[i] = v < 4 ? 0 : v == 4 ? 1 : v == 5 ? 3 : (uint8_t)(r >> 8);
        }
        bad = !nal_walks_agree(rb, len, "random buffer");
    }

    /* More units than the walker keeps: it walks again, the same units. */
    size_t o = 0;
    for (int u = 0; u < AU_NALS_MAX + 6; ++u) { rb[o++] = 0; rb[o++] = 0; rb[o++] = 1; rb[o++] = (uint8_t)(0x41 + (u & 1)); rb[o++] = 0x9A; }
    nal_walks_agree(rb, o, "more than AU_NALS_MAX units");

    /* A real stream walks the same. */
    size_t len;
    uint8_t *m = load("majestic_1080p.h265", &len);
    nal_walks_agree(m, len, "majestic_1080p.h265");
    free(m);
}

/* ---- the Novatek UI scale --------------------------------------------------- */

/* The scale as it was (a 64-bit division per pixel and per differing
 * alpha), the reference px_scale_put must match pixel for pixel. */
static inline uint32_t ref_mix(uint32_t a, uint32_t b, uint32_t c, uint32_t d, unsigned fx, unsigned fy, int sh)
{
    uint32_t t = ((a >> sh) & 255) * (256 - fx) + ((b >> sh) & 255) * fx;
    uint32_t u = ((c >> sh) & 255) * (256 - fx) + ((d >> sh) & 255) * fx;
    return ((t * (256 - fy) + u * fy + 32768) >> 16) << sh;
}

static inline uint32_t ref_mix_px(uint32_t a, uint32_t b, uint32_t c, uint32_t d, unsigned fx, unsigned fy)
{
    unsigned aa = a >> 24, ab = b >> 24, ac = c >> 24, ad = d >> 24;
    if (aa == ab && aa == ac && aa == ad)
        return ref_mix(a, b, c, d, fx, fy, 24) | ref_mix(a, b, c, d, fx, fy, 16) | ref_mix(a, b, c, d, fx, fy, 8) |
               ref_mix(a, b, c, d, fx, fy, 0);
    uint64_t wa = (uint64_t)aa * (256 - fx) * (256 - fy), wb = (uint64_t)ab * fx * (256 - fy),
             wc = (uint64_t)ac * (256 - fx) * fy, wd = (uint64_t)ad * fx * fy, w = wa + wb + wc + wd;
    if (!w) return 0;
    uint32_t o = (uint32_t)((w + 32768) >> 16) << 24;
    for (int sh = 0; sh < 24; sh += 8)
        o |= (uint32_t)((((a >> sh) & 255) * wa + ((b >> sh) & 255) * wb + ((c >> sh) & 255) * wc +
                         ((d >> sh) & 255) * wd + w / 2) / w) << sh;
    return o;
}

/* ARGB1555 worked out the plain way: the 4x4 Bayer index built
 * recursively, the colour with a division. */
static uint16_t ref_1555(uint32_t v, unsigned x, unsigned y)
{
    if (v >> 24 < 128) return 0;
    unsigned i = x & 3, j = y & 3;
    unsigned m = (((i ^ j) & 1) << 1 | (j & 1)) << 2 | (((i >> 1) ^ (j >> 1)) & 1) << 1 | (j >> 1 & 1);
    unsigned t = m * 16 + 8;
    unsigned r = ((v >> 16 & 255) * 31 + t) / 255, g = ((v >> 8 & 255) * 31 + t) / 255, b = ((v & 255) * 31 + t) / 255;
    return (uint16_t)(0x8000 | r << 10 | g << 5 | b);
}

static void ref_store(uint8_t *row, int x, unsigned y, int bytes, uint32_t v)
{
    if (bytes == 4) ((uint32_t *)row)[x] = v;
    else ((uint16_t *)row)[x] = ref_1555(v, (unsigned)x, y);
}

static void ref_put(const uint32_t *ui, unsigned W, unsigned H, uint8_t *p, size_t line, int bytes, int tw, int th,
                    int x0, int y0, int x1, int y1)
{
    if (tw <= 0 || th <= 0) return;
    if ((unsigned)tw == W && (unsigned)th == H) {
        for (int y = y0; y <= y1; ++y)
            for (int x = x0; x <= x1; ++x) ref_store(p + (size_t)y * line, x, (unsigned)y, bytes, ui[(size_t)y * W + x]);
        return;
    }
    int dx0 = (int)((int64_t)(x0 - 1) * tw / (int)W) - 1, dx1 = (int)((int64_t)(x1 + 2) * tw / (int)W) + 1;
    int dy0 = (int)((int64_t)(y0 - 1) * th / (int)H) - 1, dy1 = (int)((int64_t)(y1 + 2) * th / (int)H) + 1;
    if (dx0 < 0) dx0 = 0;
    if (dy0 < 0) dy0 = 0;
    if (dx1 > tw - 1) dx1 = tw - 1;
    if (dy1 > th - 1) dy1 = th - 1;
    for (int dy = dy0; dy <= dy1; ++dy) {
        int64_t fy = ((int64_t)(2 * dy + 1) * H << 8) / (2 * th) - 128;
        if (fy < 0) fy = 0;
        unsigned yi = (unsigned)(fy >> 8), wy = (unsigned)(fy & 255);
        if (yi >= H - 1) yi = H - 1, wy = 0;
        const uint32_t *r0 = ui + (size_t)yi * W, *r1 = yi + 1 < H ? r0 + W : r0;
        uint8_t *o = p + (size_t)dy * line;
        for (int dx = dx0; dx <= dx1; ++dx) {
            int64_t fx = ((int64_t)(2 * dx + 1) * W << 8) / (2 * tw) - 128;
            if (fx < 0) fx = 0;
            unsigned xi = (unsigned)(fx >> 8), wx = (unsigned)(fx & 255);
            if (xi >= W - 1) xi = W - 1, wx = 0;
            unsigned xj = xi + 1 < W ? xi + 1 : xi;
            uint32_t a = r0[xi], b = r0[xj], c = r1[xi], d = r1[xj];
            ref_store(o, dx, (unsigned)dy, bytes, a == b && a == c && a == d ? a : ref_mix_px(a, b, c, d, wx, wy));
        }
    }
}

/* A UI-like picture: flat panels, tile holes (alpha 0, black), text-like
 * speckle with alphas in between, gradients and random pixels. */
static void ui_picture(uint32_t *ui, unsigned w, unsigned h, uint32_t seed)
{
    uint32_t r = seed;
    for (unsigned y = 0; y < h; ++y)
        for (unsigned x = 0; x < w; ++x) {
            r = r * 1103515245u + 12345u;
            uint32_t v;
            /* the alpha mix's extremes: full colours beside alphas 0, 1, 254, 255 */
            static const uint32_t ext[] = { 0, 0xFFFFFFFFu, 0x01FFFFFFu, 0xFF000000u, 0x80FF00FFu, 0x00FFFFFFu,
                                            0xFE7F7F7Fu, 0xFEFFFFFFu };
            unsigned zone = (x * 6 / w) + 6 * (y * 3 / h);
            switch (zone % 6) {
            case 5: v = ext[(r >> 11) & 7]; break;
            case 0: v = (x / 37 + y / 23) & 1 ? 0 : 0xFF202830u; break;              /* holes and panel */
            case 1: v = (r >> 13) & 3 ? 0xE0303840u : 0xFFF0F0F0u; break;           /* text-like */
            case 2: v = ((x & 255) << 24) | ((y & 255) << 16) | (((x + y) & 255) << 8) | (x ^ y) & 255; break;
            case 3: v = r; break;                                                    /* anything */
            default: v = (r >> 7) & 1 ? 0 : (uint32_t)((r >> 16) & 255) << 24 | 0x00FF8000u; break;
            }
            ui[(size_t)y * w + x] = v;
        }
}

static void *no_alloc(size_t n)
{
    (void)n;
    return NULL;
}

static void test_ui_scale(void)
{
    static const struct { unsigned w, h; int tw, th; } g[] = {
        { 1280, 720, 1920, 1080 },          /* the default: 2 to 3 */
        { 1280, 720, 1880, 1040 },          /* inside margins */
        { 1280, 720, 1280, 720 },           /* 1:1, copied */
        { 1280, 720, 1024, 600 },           /* smaller */
        { 1024, 768, 1920, 1080 },
        { 800, 600, 3840, 2160 },
        { 97, 53, 211, 139 },               /* odd sizes */
        { 2, 2, 7, 5 },
        { 1, 1, 3, 2 },
    };
    /* the 1-bit alpha's cut; colours 5 bits hold come out plain */
    CHECK(px_1555(0, 0, 0) == 0 && px_1555(0x7FFFFFFFu, 1, 2) == 0, "ui 1555: below half alpha is the hole, 0");
    {
        int plain = 1;
        for (unsigned y = 0; y < 4; ++y)
            for (unsigned x = 0; x < 4; ++x)
                plain &= px_1555(0xFFFFFFFFu, x, y) == 0xFFFF && px_1555(0x80000000u, x, y) == 0x8000 &&
                         px_1555(0xFF4A8CDEu, x, y) == (0x8000 | 9 << 10 | 17 << 5 | 27);
        CHECK(plain, "ui 1555: white, black and a colour of 5-bit levels are not dithered");
    }
    {
        /* a colour between two levels: each 4x4 block averages to it */
        static const unsigned c[] = { 1, 30, 100, 128, 200, 254 };
        for (size_t k = 0; k < sizeof c / sizeof c[0]; ++k) {
            unsigned sum = 0;
            for (unsigned y = 0; y < 4; ++y)
                for (unsigned x = 0; x < 4; ++x) sum += px_1555(0xFF000000u | c[k], x + 4, y + 8) & 31;
            double avg = sum / 16.0 * 255 / 31, d = avg - c[k];
            CHECK(d > -8.3 && d < 8.3 && (d > -4.2 || c[k] < 8) && (d < 4.2 || c[k] > 247),
                  "ui 1555: %u dithers to %.1f on average", c[k], avg);
        }
    }
    for (uint32_t v = 0; v < 1u << 20; ++v) {
        uint32_t px = v * 2654435761u ^ v << 12;
        unsigned x = v & 7, y = v >> 3 & 7;
        if (px_1555(px, x, y) != ref_1555(px, x, y)) {
            CHECK(0, "ui 1555: %08x at %u,%u differs from the reference", px, x, y);
            break;
        }
    }
    px_scale_t sc = { 0 };
    /* with the tables, then with no memory for them (each tap worked out
     * in place, the same pixels); each into ARGB8888 and ARGB1555 */
    size_t ng = sizeof g / sizeof g[0];
    for (size_t kk = 0; kk < 4 * ng; ++kk) {
        size_t k = kk % ng;
        px_fmt_t fmt = kk / ng & 1 ? PX_ARGB1555 : PX_ARGB8888;
        if (k == 0 && kk == 2 * ng) {
            px_scale_free(&sc);
            px_scale_set_alloc_for_tests(no_alloc);
        }
        unsigned w = g[k].w, h = g[k].h;
        int tw = g[k].tw, th = g[k].th;
        size_t line = (size_t)tw * fmt + 64;
        uint32_t *ui = malloc((size_t)w * h * 4);
        uint8_t *a = malloc(line * (size_t)th), *b = malloc(line * (size_t)th);
        ui_picture(ui, w, h, (uint32_t)k * 7919u + 1u);
        memset(a, 0x5A, line * (size_t)th);
        memset(b, 0x5A, line * (size_t)th);
        /* the whole picture, then flushes of every size and place */
        ref_put(ui, w, h, a, line, (int)fmt, tw, th, 0, 0, (int)w - 1, (int)h - 1);
        CHECK(px_scale_put(&sc, ui, w, h, b, line, fmt, tw, th, 0, 0, (int)w - 1, (int)h - 1) == 0, "ui scale: put");
        uint32_t r = 99;
        for (int f = 0; f < 60; ++f) {
            r = r * 1103515245u + 12345u;
            int x0 = (int)((r >> 8) % w), y0 = (int)((r >> 4) % h);
            r = r * 1103515245u + 12345u;
            int x1 = x0 + (int)((r >> 8) % (w - (unsigned)x0)), y1 = y0 + (int)((r >> 4) % (h - (unsigned)y0));
            ui_picture(ui, w, h, r);    /* the UI changed */
            ref_put(ui, w, h, a, line, (int)fmt, tw, th, x0, y0, x1, y1);
            px_scale_put(&sc, ui, w, h, b, line, fmt, tw, th, x0, y0, x1, y1);
        }
        size_t at = 0;
        while (at < line * (size_t)th && a[at] == b[at]) ++at;
        CHECK(at == line * (size_t)th, "ui scale %ux%u to %dx%d %s%s: first difference at byte %zu (row %zu)", w, h,
              tw, th, fmt == PX_ARGB1555 ? "ARGB1555" : "ARGB8888", kk < 2 * ng ? "" : " without tables", at,
              at / line);
        free(ui);
        free(a);
        free(b);
    }
    px_scale_set_alloc_for_tests(NULL);
    px_scale_free(&sc);

    /* split as the XM8536E's HAL does (hal_ui_vo.c): px_scale_area's part,
     * its rows in two px_scale_rect calls with tables of their own, the
     * same bytes as px_scale_put */
    {
        unsigned w = 1280, h = 720;
        int tw = 1920, th = 1080;
        size_t line = (size_t)tw * 2;
        uint32_t *ui = malloc((size_t)w * h * 4);
        uint8_t *a = calloc(line, (size_t)th), *b = calloc(line, (size_t)th);
        px_scale_t s1 = { 0 }, s2 = { 0 };
        ui_picture(ui, w, h, 4242u);
        int ok = ui && a && b;
        for (int f = 0; ok && f < 3; ++f) {
            int x0 = f ? 100 * f : 0, y0 = f ? 37 * f : 0, x1 = f ? 700 + f : (int)w - 1, y1 = f ? 500 - f : (int)h - 1;
            int dx0, dy0, dx1, dy1;
            px_scale_put(&sc, ui, w, h, a, line, PX_ARGB1555, tw, th, x0, y0, x1, y1);
            px_scale_area(w, h, tw, th, x0, y0, x1, y1, &dx0, &dy0, &dx1, &dy1);
            int mid = dy0 + (dy1 - dy0 + 1) / 2;
            px_scale_rect(&s2, ui, w, h, b, line, PX_ARGB1555, tw, th, dx0, mid, dx1, dy1);
            px_scale_rect(&s1, ui, w, h, b, line, PX_ARGB1555, tw, th, dx0, dy0, dx1, mid - 1);
        }
        CHECK(ok && memcmp(a, b, line * (size_t)th) == 0, "ui scale: area and rect in two halves = put");
        px_scale_free(&s1);
        px_scale_free(&s2);
        px_scale_free(&sc);
        free(ui);
        free(a);
        free(b);
    }
}

/* ---- memory budgets ----------------------------------------------------------- */

/* ---- the open gs's keep-frame line (nvt_gs.h) --------------------------------------------- */

static void test_gs_keep_frame(void)
{
    const char *on = "jobs 3 buffers 9 alloc_fail 0 putjob_fail 0 notified 0 forced 0 apply 2\n"
                     "group frames put 0 (after the timeout 0)\n"
                     "keep-frame on: frames copied 12 (as window blocks 9, 4410000 bytes), copies failed 0, "
                     "copies not needed 3\n";
    CHECK(nvt_gs_keep_frame(on), "keep-frame: on");
    CHECK(!nvt_gs_keep_frame("jobs 0\nkeep-frame off: frames copied 0 (as window blocks 0, 0 bytes)\n"),
          "keep-frame: off");
    CHECK(!nvt_gs_keep_frame("jobs 0\nkeep-frame off (copies failed): frames copied 40\n"),
          "keep-frame: given up after failed copies");
    CHECK(!nvt_gs_keep_frame("jobs 0 buffers 0\ngroup frames put 0\n"), "the vendor's gs: no such line");
    CHECK(!nvt_gs_keep_frame("") && !nvt_gs_keep_frame(NULL), "keep-frame: nothing read");
    CHECK(!nvt_gs_keep_frame("x keep-frame on: 1\n"), "keep-frame: only at a line's start");
    CHECK(nvt_gs_keep_frame("keep-frame on: frames copied 0\n"), "keep-frame: the first line");
}

/* Byte queues out of one budget: whole or nothing, in order across the
 * blocks, given back as read, a share each while memory is short. */
/* What waits for the network's viewers: references, counted once. */
static au_blk_t *view_blk(size_t len)
{
    uint8_t *d = calloc(1, len);
    memcpy(d, "\0\0\0\1\x65", 5);
    vg_au_t au = { .codec = VG_CODEC_H264, .data = d, .len = len, .key = 1 };
    au_blk_t *b = au_blk_new(&au);
    free(d);
    return b;
}

static void test_view_mem(void)
{
    const size_t M = 1u << 20;
    enum { STREAMS = 16, VIEWERS = 8 };
    au_blk_t *b[STREAMS];
    size_t one = 0;
    mem_budget_set(256ull * M);                 /* the viewers' budget: 16 MiB */
    CHECK(view_mem_used() == 0, "viewers: nothing held at first");
    for (int i = 0; i < STREAMS; ++i) b[i] = view_blk(300000);
    /* one viewer of 16 cameras, then seven more of the same ones */
    int bad = 0;
    for (int v = 0; v < VIEWERS; ++v) {
        for (int i = 0; i < STREAMS; ++i) {
            view_mem_open();
            bad += view_mem_take(b[i], 0, M) < 0;
        }
        if (!v) one = view_mem_used();
    }
    CHECK(!bad && one >= STREAMS * 300000u && view_mem_used() == one,
          "viewers: 8 of the same 16 cameras hold what one does (%zu, one %zu)", view_mem_used(), one);
    for (int i = 0; i < STREAMS; ++i) au_blk_unref(b[i]);      /* the camera's thread is done with them */
    for (int v = 0; v < VIEWERS; ++v)
        for (int i = 0; i < STREAMS; ++i) {
            if (v == VIEWERS - 1 && !i) CHECK(view_mem_used() == one, "viewers: held while the last one has them");
            view_mem_give(b[i]);
            view_mem_close();
        }
    CHECK(view_mem_used() == 0, "viewers: all let go (%zu)", view_mem_used());

    /* the queue's own cap */
    au_blk_t *x = view_blk(300000);
    view_mem_open();
    CHECK(view_mem_take(x, M, M) < 0 && view_mem_used() == 0, "viewers: at most the queue's cap");
    /* past half the budget one that holds something has its part only; an
     * empty one takes a picture while there is room, and none past it */
    for (int i = 0; i < 3; ++i) view_mem_open();
    au_blk_t *big[4];
    for (int i = 0; i < 4; ++i) big[i] = view_blk(5 * M);
    CHECK(!view_mem_short() && view_mem_take(big[0], 0, 8 * M) == 0 && !view_mem_short(), "viewers: under half");
    CHECK(view_mem_take(big[1], 0, 8 * M) == 0 && view_mem_short(), "viewers: over half: short");
    CHECK(view_mem_share() == 4 * M && view_mem_take(x, 4 * M - 100000, 8 * M) < 0 && view_mem_take(x, M, 8 * M) == 0,
          "viewers: short, a queue has its part of the budget");
    CHECK(view_mem_take(big[2], 0, 8 * M) == 0 && view_mem_take(big[3], 0, 8 * M) < 0, "viewers: the budget is all there is");
    CHECK(view_mem_take(big[2], 0, 8 * M) == 0, "... but another's picture costs nothing more");
    view_mem_give(big[2]);
    for (int i = 0; i < 3; ++i) view_mem_give(big[i]);
    view_mem_give(x);
    for (int i = 0; i < 4; ++i) {
        au_blk_unref(big[i]);
        view_mem_close();
    }
    au_blk_unref(x);
    CHECK(view_mem_used() == 0, "viewers: all given back (%zu)", view_mem_used());
    mem_budget_set(0);
}

static void test_mem_budget(void)
{
    const size_t M = 1u << 20;
    mem_budget_t b;
    mem_budget_for(0, &b);              /* not known: the most, the values before */
    CHECK(b.gop == 24 * M && b.pre == 16 * M && b.pre_gops == 24 * M && b.queue == 24 * M &&
              b.queue_start == 64 * M && b.views == 24 * M && b.netip_ai == 24 * M,
          "mem budget, unknown RAM: the most");
    /* an NT98321 (mem=0x8200000: MemTotal 123792 kB) */
    unsigned long long nt321 = 123792ull << 10;
    mem_budget_for(nt321, &b);
    CHECK(b.gop == nt321 / 16 && b.pre == nt321 / 16 && b.pre_gops == nt321 / 8 && b.queue == nt321 / 8 && b.queue_start == nt321 / 8 &&
              b.views == nt321 / 16 && b.netip_ai == nt321 / 16,
          "mem budget, 121 MiB: shares (gop %zu pre %zu queue %zu)", b.gop, b.pre, b.queue);
    CHECK(b.gop + b.pre + b.queue + b.views + b.netip_ai < 46 * M, "mem budget, 121 MiB: %zu at most",
          b.gop + b.pre + b.queue + b.views + b.netip_ai);
    mem_budget_for(32ull * M, &b);      /* a small board: the floors */
    CHECK(b.gop == 4 * M && b.pre == 4 * M && b.pre_gops == 4 * M && b.queue == 4 * M && b.queue_start == 4 * M &&
              b.views == 4 * M && b.netip_ai == 4 * M, "mem budget, 32 MiB: the floors");
    mem_budget_for(512ull * M, &b);     /* 512 MiB: every one at its most */
    CHECK(b.gop == 24 * M && b.pre == 16 * M && b.queue == 24 * M && b.queue_start == 64 * M &&
              b.views == 24 * M && b.netip_ai == 24 * M, "mem budget, 512 MiB: the most (as mem_budget.h says)");
    mem_budget_for(384ull * M, &b);
    CHECK(b.queue_start == 48 * M && b.gop == 24 * M, "mem budget, 384 MiB: all but the queue before its rate");
    mem_budget_for(4096ull * M, &b);    /* a large one: the most */
    CHECK(b.gop == 24 * M && b.pre == 16 * M && b.queue == 24 * M && b.queue_start == 64 * M &&
              b.views == 24 * M && b.netip_ai == 24 * M, "mem budget, 4 GiB: the most");
    /* Never more pre-record than a target's queue takes of it when every
     * camera's event flushes to one target at once. */
    int over = 0;
    for (unsigned long long mb = 16; mb <= 8192; mb += 16) {
        mem_budget_for(mb * M, &b);
        over += b.pre_gops > b.queue;
    }
    mem_budget_for(0, &b);
    over += b.pre_gops > b.queue;
    CHECK(!over, "mem budget: the raised pre-record within a target's queue (%d sizes over)", over);
    /* unset: what the rest of the tests run with */
    CHECK(mem_budget()->gop == 24 * M && gop_cache_budget() == 24 * M, "mem budget unset: the most");
}

/* ---- net_rx: length-prefixed messages read in large pieces ------------------------------- */

/* Messages of a 4-byte header (big-endian body length) and a body filled
 * with its index: parsed in place out of what each read brings. */
static int rx_parse(net_rx_t *rx, int *next, size_t *need)
{
    for (;;) {
        *need = 4;
        if (net_rx_have(rx) < 4) return 0;
        const uint8_t *h = net_rx_data(rx);
        size_t len = (size_t)h[0] << 24 | (size_t)h[1] << 16 | (size_t)h[2] << 8 | h[3];
        *need = 4 + len;
        if (net_rx_have(rx) < *need) return 0;
        for (size_t i = 0; i < len; ++i)
            if (h[4 + i] != (uint8_t)*next) return -1;
        ++*next;
        net_rx_take(rx, *need);
    }
}

static void test_net_rx(void)
{
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "net_rx: socketpair");
    /* sizes around the buffer's first size (4 KiB), its bulk size (32
     * KiB) and well past it */
    static const size_t sizes[] = { 0, 1, 7, 1000, 4092, 4093, 32764, 32765, 40000, 200000, 3, 65536 };
    size_t n = sizeof sizes / sizeof sizes[0], total = 0;
    for (size_t i = 0; i < n; ++i) total += 4 + sizes[i];
    uint8_t *all = malloc(total), *p = all;
    for (size_t i = 0; i < n; ++i) {
        p[0] = (uint8_t)(sizes[i] >> 24), p[1] = (uint8_t)(sizes[i] >> 16), p[2] = (uint8_t)(sizes[i] >> 8);
        p[3] = (uint8_t)sizes[i];
        memset(p + 4, (int)i, sizes[i]);
        p += 4 + sizes[i];
    }
    net_rx_t rx = { 0 };
    int next = 0, bad = 0;
    size_t need = 4, sent = 0, step = 1;
    /* written in pieces of growing odd sizes, read as they come */
    while (sent < total && !bad) {
        size_t k = step < total - sent ? step : total - sent;
        CHECK(write(sv[1], all + sent, k) == (ssize_t)k, "net_rx: write");
        sent += k;
        step = step < 5000 ? step * 3 + 1 : 4999;     /* the socket's buffer never fills */
        for (;;) {
            ssize_t r = net_rx_fill(&rx, sv[0], need, MSG_DONTWAIT);
            if (r <= 0) break;
            if (rx_parse(&rx, &next, &need) < 0) bad = 1;
        }
    }
    CHECK(!bad && next == (int)n && net_rx_have(&rx) == 0, "net_rx: %d of %zu messages whole and in order", next, n);
    CHECK(rx.cap >= 4 + 200000, "net_rx: grown to the longest message (%zu)", rx.cap);
    close(sv[1]);
    CHECK(net_rx_fill(&rx, sv[0], 4, MSG_DONTWAIT) == -1, "net_rx: the peer's close");
    net_rx_free(&rx);
    close(sv[0]);
    free(all);

    /* A control connection's small messages keep the first, small buffer;
     * a stream of them faster than they are read grows it to the bulk
     * size, no further. */
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "net_rx: socketpair");
    uint8_t msg[104] = { 0, 0, 0, 100 };
    memset(msg + 4, 0, 100);
    net_rx_t small = { 0 };
    next = 0, bad = 0;
    for (int i = 0; i < 50 && !bad; ++i) {
        memset(msg + 4, i, 100);
        CHECK(write(sv[1], msg, sizeof msg) == (ssize_t)sizeof msg, "net_rx: write");
        while (net_rx_fill(&small, sv[0], need, MSG_DONTWAIT) > 0)
            if (rx_parse(&small, &next, &need) < 0) bad = 1;
    }
    CHECK(!bad && next == 50 && small.cap == 4096, "net_rx: small messages, a small buffer (%zu)", small.cap);
    uint8_t *burst = malloc(400 * sizeof msg);
    for (int i = 0; i < 400; ++i) {
        memcpy(burst + i * sizeof msg, msg, 4);
        memset(burst + i * sizeof msg + 4, 50 + i, 100);
    }
    CHECK(write(sv[1], burst, 400 * sizeof msg) == (ssize_t)(400 * sizeof msg), "net_rx: a burst");
    while (net_rx_fill(&small, sv[0], need, MSG_DONTWAIT) > 0)
        if (rx_parse(&small, &next, &need) < 0) bad = 1;
    CHECK(!bad && next == 450 && small.cap == 32u << 10, "net_rx: a burst grows it to 32 KiB (%zu)", small.cap);
    net_rx_free(&small);
    free(burst);
    close(sv[0]);
    close(sv[1]);
}

/* ---- GOP cache ------------------------------------------------------------- */

static vg_au_t gop_test_au(uint8_t *buf, size_t len, int n, int key)
{
    memset(buf, n & 0xff, len);
    return (vg_au_t){ .codec = VG_CODEC_H264, .data = buf, .len = len, .pts_us = 1000u * (unsigned)n, .key = key };
}

static void test_gop_cache(void)
{
    static uint8_t buf[200000];
    gop_cache_t g;
    gop_cache_init(&g, 1u << 20);
    CHECK(gop_cache_used() == 0, "nothing held at first");

    /* Nothing before a keyframe; then the keyframe and every AU after it,
     * in order, as they came. */
    vg_au_t au = gop_test_au(buf, 100, 1, 0);
    CHECK(gop_cache_add(&g, &au, 1) == GOP_IDLE && !gop_cache_ready(&g), "no keyframe yet: nothing kept");
    for (int i = 0; i < 30; ++i) {
        au = gop_test_au(buf, 1000 + (size_t)i * 100, i, i == 0);
        CHECK(gop_cache_add(&g, &au, 1) == GOP_KEPT, "AU %d kept", i);
    }
    CHECK(gop_cache_ready(&g) && g.n == 30, "a GOP of 30 (%u)", g.n);
    int order = 1;
    for (unsigned i = 0; i < g.n; ++i) {
        vg_au_t o;
        gop_cache_get(&g, i, &o);
        order &= o.len == 1000 + i * 100 && o.data[0] == i && o.data[o.len - 1] == i &&
                 o.pts_us == 1000u * i && o.key == (i == 0) && o.codec == VG_CODEC_H264;
    }
    CHECK(order, "replayed in order, keyframe first, data and times intact");
    size_t held = gop_cache_used();
    CHECK(held >= g.len && held <= g.len + 30 * 128 + 64 * sizeof(void *), "held %zu for %zu bytes: the AUs, no slack",
          held, g.len);

    /* The next keyframe starts over: the GOP before let go, its index kept. */
    au = gop_test_au(buf, 500, 40, 1);
    CHECK(gop_cache_add(&g, &au, 1) == GOP_KEPT && g.n == 1 && gop_cache_used() < 500 + 256 + 64 * sizeof(void *),
          "a keyframe starts over, the GOP before given back (%u, %zu)", g.n, gop_cache_used());

    /* An AU that comes as a shared block (au_blk.h) is kept by reference:
     * the same bytes, no copy, let go with the GOP. */
    {
        vg_au_t k = gop_test_au(buf, 700, 41, 0);
        au_blk_t *b = au_blk_new(&k);
        vg_au_t view;
        au_blk_au(b, &view);
        CHECK(b && gop_cache_add(&g, &view, 1) == GOP_KEPT && atomic_load(&b->ref) == 2,
              "a block kept by reference (%u)", b ? atomic_load(&b->ref) : 0);
        vg_au_t o;
        gop_cache_get(&g, g.n - 1, &o);
        CHECK(o.blk == b && o.data == b->data && o.len == 700 && o.data[0] == 41, "... handed out as itself");
        au = gop_test_au(buf, 500, 42, 1);
        gop_cache_add(&g, &au, 1);
        CHECK(atomic_load(&b->ref) == 1, "... let go at the next keyframe");
        au_blk_unref(b);
    }

    /* Over the cap: dropped, its memory given back, nothing kept until
     * the next keyframe. */
    int rc = GOP_KEPT, i;
    for (i = 0; i < 20 && rc == GOP_KEPT; ++i) {
        au = gop_test_au(buf, sizeof buf, i, 0);
        rc = gop_cache_add(&g, &au, 1);
    }
    CHECK(rc == GOP_OVER_CAP && i == 6 && !gop_cache_ready(&g) && gop_cache_used() == 0,
          "over 1 MiB: dropped after %d AUs, %zu held", i, gop_cache_used());
    au = gop_test_au(buf, 100, 1, 0);
    CHECK(gop_cache_add(&g, &au, 1) == GOP_IDLE && !gop_cache_ready(&g), "then nothing until a keyframe");
    au = gop_test_au(buf, 100, 2, 1);
    CHECK(gop_cache_add(&g, &au, 1) == GOP_KEPT && gop_cache_ready(&g), "a keyframe: kept again");

    /* A new SPS without a keyframe: not a GOP a decoder could start. */
    au = gop_test_au(buf, 100, 3, 0);
    CHECK(gop_cache_add(&g, &au, 2) == GOP_OVER_CAP && !gop_cache_ready(&g), "stream changed mid-GOP: dropped");

    /* The budget, shared: a second cache cannot take what the first holds. */
    gop_cache_t h;
    gop_cache_init(&h, 1u << 20);
    gop_cache_set_budget(300000);
    au = gop_test_au(buf, 150000, 1, 1);
    CHECK(gop_cache_add(&g, &au, 1) == GOP_KEPT, "first cache within the budget");
    au = gop_test_au(buf, 150000, 2, 1);
    CHECK(gop_cache_add(&h, &au, 1) == GOP_OVER_BUDGET && !gop_cache_ready(&h) &&
              gop_cache_used() <= 300000, "second over the budget: dropped (%zu used)", gop_cache_used());
    gop_cache_free(&g);
    CHECK(gop_cache_add(&h, &au, 1) == GOP_KEPT, "the first freed: the second fits");
    gop_cache_free(&h);
    gop_cache_set_budget(0);
    CHECK(gop_cache_used() == 0, "all given back (%zu)", gop_cache_used());
}

/* ---- RTP depacketizer -------------------------------------------------------- */

typedef struct { int n, discont; size_t len; uint8_t data[1 << 20]; } dsink_t;

static void dsink(void *user, const vg_au_t *au)
{
    dsink_t *s = user;
    ++s->n;
    s->discont += au->discont;
    s->len = au->len;
    memcpy(s->data, au->data, au->len);
}

/* Packetize one AU (NAL list) like a camera: aggregate the small leading
 * units (STAP-A / AP), fragment big ones (FU-A / FU), marker on the last. */
static int packetize(vg_codec_t c, nalref_t *nals, int count, uint16_t *seq, uint32_t ts,
                     uint8_t pkts[][1500], size_t *plen, int max_pkts, size_t mtu)
{
    int np = 0;
    size_t hl = c == VG_CODEC_H264 ? 1 : 2;
    int i = 0;
    while (i < count && np < max_pkts) {
        uint8_t *p = pkts[np];
        p[0] = 0x80; p[1] = 96;
        p[2] = *seq >> 8; p[3] = *seq & 0xff; ++*seq;
        p[4] = ts >> 24; p[5] = ts >> 16; p[6] = ts >> 8; p[7] = ts;
        memset(p + 8, 0, 4);
        size_t o = 12;
        if (nals[i].len + 12 <= mtu && i + 1 < count && nals[i + 1].len + nals[i].len + 20 <= mtu) {
            /* aggregation of as many small units as fit */
            if (c == VG_CODEC_H264) p[o++] = 24;
            else { p[o++] = 48 << 1; p[o++] = 1; }
            while (i < count && o + 2 + nals[i].len <= mtu) {
                p[o++] = nals[i].len >> 8; p[o++] = nals[i].len & 0xff;
                memcpy(p + o, nals[i].p, nals[i].len); o += nals[i].len; ++i;
            }
        } else if (nals[i].len + 12 <= mtu) {
            memcpy(p + o, nals[i].p, nals[i].len); o += nals[i].len; ++i;
        } else {
            /* fragmentation */
            size_t off = hl, chunk = mtu - 12 - hl - 1;
            int first = 1;
            while (off < nals[i].len) {
                if (!first) {                   /* close the previous fragment */
                    plen[np++] = o;
                    p = pkts[np];
                    p[0] = 0x80; p[1] = 96;
                    p[2] = *seq >> 8; p[3] = *seq & 0xff; ++*seq;
                    p[4] = ts >> 24; p[5] = ts >> 16; p[6] = ts >> 8; p[7] = ts;
                    memset(p + 8, 0, 4);
                    o = 12;
                }
                size_t take = nals[i].len - off < chunk ? nals[i].len - off : chunk;
                int last = off + take == nals[i].len;
                if (c == VG_CODEC_H264) {
                    p[o++] = (nals[i].p[0] & 0xe0) | 28;
                    p[o++] = (first ? 0x80 : 0) | (last ? 0x40 : 0) | (nals[i].p[0] & 0x1f);
                } else {
                    p[o++] = (nals[i].p[0] & 0x81) | (49 << 1);
                    p[o++] = nals[i].p[1];
                    p[o++] = (first ? 0x80 : 0) | (last ? 0x40 : 0) | nal_type(c, nals[i].p);
                }
                memcpy(p + o, nals[i].p + off, take);
                o += take;
                off += take;
                first = 0;
            }
            ++i;
        }
        plen[np++] = o;
    }
    pkts[np - 1][1] |= 0x80;
    return np;
}

static void depay_case(const char *file, vg_codec_t c)
{
    static uint8_t pkts[512][1500], expect[1 << 20];
    static size_t plen[512];
    static nalref_t nals[4096];
    static dsink_t s;
    size_t len;
    uint8_t *b = load(file, &len);
    int n = split(b, len, c, nals, 4096);
    /* AU 0: everything up to and including the first picture. */
    int first_vcl = 0;
    while (first_vcl < n && !(c == VG_CODEC_H264 ? (nals[first_vcl].type >= 1 && nals[first_vcl].type <= 5)
                                                 : nals[first_vcl].type < 32)) ++first_vcl;
    int cnt = first_vcl + 1;
    size_t elen = 0;
    for (int i = 0; i < cnt; ++i) {
        memcpy(expect + elen, "\0\0\0\1", 4);
        memcpy(expect + elen + 4, nals[i].p, nals[i].len);
        elen += 4 + nals[i].len;
    }

    depay_t d;
    depay_init(&d, c);
    memset(&s, 0, sizeof s);
    uint16_t seq = 100;
    int np = packetize(c, nals, cnt, &seq, 9000, pkts, plen, 512, 1400);
    for (int i = 0; i < np; ++i) depay_push(&d, pkts[i], plen[i], dsink, &s);
    CHECK(s.n == 1 && s.len == elen && memcmp(s.data, expect, elen) == 0,
          "%s: round trip (%d packets, n=%d len=%zu/%zu)", file, np, s.n, s.len, elen);

    /* Lose one packet of the next AU: it is dropped, the one after is flagged. */
    np = packetize(c, nals, cnt, &seq, 12600, pkts, plen, 512, 1400);
    for (int i = 0; i < np; ++i) if (i != np / 2) depay_push(&d, pkts[i], plen[i], dsink, &s);
    CHECK(s.n == 1, "%s: AU with a lost packet emitted", file);
    np = packetize(c, nals, cnt, &seq, 16200, pkts, plen, 512, 1400);
    for (int i = 0; i < np; ++i) depay_push(&d, pkts[i], plen[i], dsink, &s);
    CHECK(s.n == 2 && s.discont == 1 && d.lost == 1, "%s: discontinuity flagged (n=%d discont=%d lost=%llu)",
          file, s.n, s.discont, (unsigned long long)d.lost);

    /* Lose the FIRST packet of an AU whose timestamp is new: the packet that
     * reveals the gap also starts the AU, and that AU must still be dropped. */
    np = packetize(c, nals, cnt, &seq, 19800, pkts, plen, 512, 1400);
    for (int i = 1; i < np; ++i) depay_push(&d, pkts[i], plen[i], dsink, &s);
    CHECK(s.n == 2, "%s: AU missing its first packet emitted", file);
    np = packetize(c, nals, cnt, &seq, 23400, pkts, plen, 512, 1400);
    for (int i = 0; i < np; ++i) depay_push(&d, pkts[i], plen[i], dsink, &s);
    CHECK(s.n == 3 && s.discont == 2, "%s: next AU flagged (n=%d discont=%d)", file, s.n, s.discont);
    depay_free(&d);
    free(b);
}

static void test_depay(void)
{
    depay_case("testsrc_640x360.h264", VG_CODEC_H264);
    depay_case("testsrc_640x360.h265", VG_CODEC_H265);
}

/* ---- RTSP interleaved reader ---------------------------------------------------- */

static void test_rtsp_read(void)
{
    int sv[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    struct timeval tv = { .tv_usec = 100000 };
    setsockopt(sv[0], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    rtsp_t r;
    rtsp_init(&r, "test", 0, NULL, NULL, "/");
    r.fd = sv[0];

    const uint8_t *p;
    size_t n;
    int ch;
    /* A frame whose 4-byte header arrives in pieces must not be dropped. */
    if (write(sv[1], "$", 1) != 1) return;
    CHECK(rtsp_read(&r, &p, &n, &ch) == 0, "partial header returned a packet");
    if (write(sv[1], "\0\0", 2) != 2) return;
    CHECK(rtsp_read(&r, &p, &n, &ch) == 0, "partial header returned a packet");
    if (write(sv[1], "\5hello$\1\0\2ab", 13) != 13) return;
    CHECK(rtsp_read(&r, &p, &n, &ch) == 1 && n == 5 && ch == 0 && memcmp(p, "hello", 5) == 0, "first packet");
    CHECK(rtsp_read(&r, &p, &n, &ch) == 1 && n == 2 && ch == 1 && memcmp(p, "ab", 2) == 0, "second packet");
    /* An RTSP reply in between is consumed, not mistaken for data. */
    const char *msg = "RTSP/1.0 200 OK\r\nCSeq: 7\r\n\r\n$\0\0\1x";
    if (write(sv[1], msg, strlen(msg) + 5) < 0) return;
    CHECK(rtsp_read(&r, &p, &n, &ch) == 1 && n == 1 && p[0] == 'x', "packet after RTSP reply");
    close(sv[1]);
    rtsp_free(&r);
}

/* ---- RTSP request headers ------------------------------------------------------------ */

static void test_rtsp_request(void)
{
    int sv[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    rtsp_t r;
    rtsp_init(&r, "cam", 8554, NULL, NULL, "/live");
    r.fd = sv[0];
    snprintf(r.session, sizeof r.session, "12345678");
    CHECK(rtsp_keepalive(&r) == 0, "keepalive sent");
    char req[1024];
    ssize_t n = read(sv[1], req, sizeof req - 1);
    req[n > 0 ? n : 0] = 0;
    CHECK(strncmp(req, "OPTIONS rtsp://cam:8554/live RTSP/1.0\r\n", 39) == 0, "request line: %.40s", req);
    CHECK(strstr(req, "\r\nCSeq: 1\r\n") != NULL, "CSeq");
    CHECK(strstr(req, "\r\nUser-Agent: vigil\r\n") != NULL, "User-Agent");
    CHECK(strstr(req, "\r\nSession: 12345678\r\n") != NULL, "Session");
    CHECK(n > 4 && strcmp(req + n - 4, "\r\n\r\n") == 0, "request ends with an empty line");
    close(sv[1]);
    r.fd = -1;
    close(sv[0]);
    rtsp_free(&r);

    /* Any user and password: never in the request URI; Digest's username
     * a quoted-string ('"' and '\\' escaped), the hash over them as they
     * are; Basic's base64 of user:password. */
    static const char user[] = "a\"d\\m:i@n", pass[] = "p@ss:w/o?r#d \"x\" \\y %41 z";
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    CHECK(rtsp_init(&r, "cam", 554, user, pass, "/live?a=1") == 0, "rtsp_init with any login");
    CHECK(!strcmp(r.url, "rtsp://cam:554/live?a=1"), "request URL without the login: %s", r.url);
    r.fd = sv[0];
    r.auth = 2;
    snprintf(r.realm, sizeof r.realm, "cam");
    snprintf(r.nonce, sizeof r.nonce, "n0nce");
    rtsp_keepalive(&r);
    n = read(sv[1], req, sizeof req - 1);
    req[n > 0 ? n : 0] = 0;
    char want[33], hdr[512];
    rtsp_digest_response(user, "cam", pass, "OPTIONS", "rtsp://cam:554/live?a=1", "n0nce", "", "", NULL, want);
    snprintf(hdr, sizeof hdr, "Authorization: Digest username=\"a\\\"d\\\\m:i@n\", realm=\"cam\", nonce=\"n0nce\", "
             "uri=\"rtsp://cam:554/live?a=1\", response=\"%s\"\r\n", want);
    CHECK(strstr(req, hdr) && !strstr(req, "p@ss"), "Digest with any login:\n%s", req);
    r.auth = 1;
    rtsp_keepalive(&r);
    n = read(sv[1], req, sizeof req - 1);
    req[n > 0 ? n : 0] = 0;
    char cred[256], b64[400];
    snprintf(cred, sizeof cred, "%s:%s", user, pass);
    base64_encode(cred, strlen(cred), b64, sizeof b64);
    snprintf(hdr, sizeof hdr, "Authorization: Basic %s\r\n", b64);
    CHECK(strstr(req, hdr) != NULL, "Basic with any login:\n%s", req);
    close(sv[1]);
    r.fd = -1;
    close(sv[0]);
    rtsp_free(&r);
}

/* A camera that answers a stale Digest nonce with 400 (seen on one whose
 * realm is "HIipCamera"): it gets two requests, the first answered with a
 * new challenge, the second refused; both are kept for the checks. */
static char g_stale_req[2][2048];

static void *stale_nonce_cam(void *arg)
{
    int l = (int)(intptr_t)arg, fd = accept(l, NULL, NULL);
    if (fd < 0) return NULL;
    static const char *const reply[2] = {
        "RTSP/1.0 401 Unauthorized\r\nCSeq: 1\r\n"
        "WWW-Authenticate: Digest realm=\"HIipCamera\", nonce=\"fresh\"\r\n\r\n",
        "RTSP/1.0 400 Bad Request\r\nCSeq: 2\r\n\r\n",
    };
    for (int i = 0; i < 2; ++i) {
        size_t n = 0;
        while (n + 1 < sizeof g_stale_req[i] && !strstr(g_stale_req[i], "\r\n\r\n")) {
            ssize_t k = read(fd, g_stale_req[i] + n, sizeof g_stale_req[i] - 1 - n);
            if (k <= 0) break;
            n += (size_t)k;
            g_stale_req[i][n] = 0;
        }
        if (write(fd, reply[i], strlen(reply[i])) < 0) break;
    }
    close(fd);
    return NULL;
}

static void test_rtsp_reconnect_auth(void)
{
    int l = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t al = sizeof a;
    if (l < 0 || bind(l, (struct sockaddr *)&a, sizeof a) < 0 || listen(l, 1) < 0 ||
        getsockname(l, (struct sockaddr *)&a, &al) < 0) {
        fprintf(stderr, "rtsp reconnect test: no listener, skipped\n");
        if (l >= 0) close(l);
        return;
    }
    rtsp_t r;
    CHECK(rtsp_init(&r, "127.0.0.1", ntohs(a.sin_port), "admin", "pw", "/onvif1") == 0, "rtsp_init");
    /* What the last connection left: a Digest challenge with its nonce. */
    r.auth = 2;
    r.nc = 7;
    snprintf(r.realm, sizeof r.realm, "HIipCamera");
    snprintf(r.nonce, sizeof r.nonce, "stale");
    memset(g_stale_req, 0, sizeof g_stale_req);
    pthread_t t;
    pthread_create(&t, NULL, stale_nonce_cam, (void *)(intptr_t)l);
    CHECK(rtsp_open(&r, 2000) < 0, "the camera refused the DESCRIBE");
    pthread_join(t, NULL);
    close(l);
    CHECK(strncmp(g_stale_req[0], "DESCRIBE ", 9) == 0 && !strstr(g_stale_req[0], "Authorization:"),
          "a new connection asks without the old challenge:\n%s", g_stale_req[0]);
    CHECK(strstr(g_stale_req[1], "nonce=\"fresh\"") && !strstr(g_stale_req[1], "stale"),
          "then answers the camera's new nonce:\n%s", g_stale_req[1]);
    rtsp_close(&r);
    rtsp_free(&r);
}

/* ---- RTSP helpers ------------------------------------------------------------------- */

static void test_rtsp_helpers(void)
{
    /* RFC 2617 section 3.5 example (qop=auth). */
    char r[33];
    rtsp_digest_response("Mufasa", "testrealm@host.com", "Circle Of Life", "GET", "/dir/index.html",
                         "dcd98b7102dd2f0e8b11d0f600bfb0c093", "00000001", "0a4f113b", "auth", r);
    CHECK(strcmp(r, "6629fae49393a05397450978507c4ef1") == 0, "digest qop=auth: %s", r);
    rtsp_digest_response("u", "r", "p", "DESCRIBE", "rtsp://h/s", "n", "", "", NULL, r);
    CHECK(strlen(r) == 32, "legacy digest");
    CHECK(rtsp_transport_channel("RTP/AVP/TCP;unicast;interleaved=2-3;ssrc=1234") == 2, "interleaved=2-3");
    CHECK(rtsp_transport_channel("RTP/AVP/TCP;unicast") == 0, "no interleaved");
}

/* ---- capture source (fake HAL) ------------------------------------------------------- */

static hal_cap_cb g_cap_cb;
static void      *g_cap_user;
int  hal_cap_start(int in, int ch, hal_cap_cb cb, void *user) { (void)ch; if (in != 0) return -1; g_cap_cb = cb; g_cap_user = user; return 0; }
void hal_cap_stop(int in) { (void)in; g_cap_cb = NULL; }
static int g_cap_sub = -1;          /* the input whose sub-stream runs */
int  hal_cap_sub_start(int in, hal_cap_cb cb, void *user) { if (in != 0) return -1; g_cap_sub = in; g_cap_cb = cb; g_cap_user = user; return 0; }
void hal_cap_sub_stop(int in) { if (in == g_cap_sub) g_cap_sub = -1; g_cap_cb = NULL; }
static int g_cap_idr[2];
int  hal_cap_force_idr(int in, int sub) { if (in != 0) return -1; ++g_cap_idr[sub ? 1 : 0]; return 0; }
static hal_cap_status_t g_cap_st;
void hal_cap_status(int in, hal_cap_status_t *st) { *st = in == 0 ? g_cap_st : (hal_cap_status_t){ 0 }; }
int  hal_cap_signal(int in) { return in == 0; }

typedef struct { int n, discont, first_discont_at; uint8_t first[8]; } csink_t;

static void csink(void *user, const vg_au_t *au)
{
    csink_t *s = user;
    if (au->discont && s->first_discont_at < 0) s->first_discont_at = s->n;
    /* no more than the unit has: the sub-stream's test sends a 1-byte one */
    if (s->n == 0) memcpy(s->first, au->data, au->len < sizeof s->first ? au->len : sizeof s->first);
    s->discont += au->discont;
    ++s->n;
}

static void test_capture_source(void)
{
    static const volatile int stop = 0;
    cam_addr_t bad = cam_url("rtsp://x/"), in0 = cam_url("capture:0");
    snprintf(bad.protocol, sizeof bad.protocol, "capture");
    bad.channel = -1;
    CHECK(source_create(&bad, 0) == NULL, "bad capture input accepted");
    source_t *src = source_create(&in0, 2);
    CHECK(src && src->ops->self_displayed, "capture source");
    if (!src) return;
    src->stop = &stop;
    CHECK(src->ops->open(src) == 0 && g_cap_cb, "capture open");

    /* 40 AUs into a 32-deep queue: the 8 oldest are dropped, and the gap is
     * marked on the first AU that survives it. */
    uint8_t data[4];
    for (int i = 0; i < 40; ++i) {
        memcpy(data, &i, sizeof i);
        vg_au_t au = { .codec = VG_CODEC_H264, .data = data, .len = 4, .key = i == 0 };
        g_cap_cb(g_cap_user, &au);
    }
    csink_t cs = { .first_discont_at = -1 };
    CHECK(src->ops->poll(src, csink, &cs) == 1, "capture poll");
    int first;
    memcpy(&first, cs.first, sizeof first);
    CHECK(cs.n == 32 && first == 8 && cs.discont == 1 && cs.first_discont_at == 0,
          "overflow: n=%d first=%d discont=%d at=%d", cs.n, first, cs.discont, cs.first_discont_at);
    source_destroy(src);
    CHECK(g_cap_cb == NULL, "capture stopped on destroy");

    /* What the platform says of the input's signal, at each poll. */
    src = source_create(&in0, 2);
    src->stop = &stop;
    CHECK(src->ops->open(src) == 0, "capture open again");
    g_cap_st = (hal_cap_status_t){ .known = 1, .signal = 1, .format = "AHD 720P25", .w = 1280, .h = 720 };
    src->ops->poll(src, csink, &cs);
    CHECK(!src->no_signal && !strcmp(src->signal, "AHD 720P25"), "a signal: %s", src->signal);
    g_cap_st = (hal_cap_status_t){ .known = 1, .signal = 0 };
    src->ops->poll(src, csink, &cs);
    CHECK(src->no_signal && !src->signal[0], "video loss: no signal");
    g_cap_st = (hal_cap_status_t){ 0 };
    src->ops->poll(src, csink, &cs);
    CHECK(!src->no_signal, "a platform that cannot tell: not 'no signal'");
    source_destroy(src);

    /* The sub-stream: the platform's second encoder of the same input. */
    cam_addr_t sub;
    CHECK(cam_addr_sub(&in0, &sub) == 0, "capture:0 has a sub-stream");
    src = source_create(&sub, 2);
    CHECK(src && src->ops->open(src) == 0 && g_cap_sub == 0 && g_cap_cb, "its open starts the sub-stream's encoder");
    if (src) {
        uint8_t one = 0;
        vg_au_t au = { .codec = VG_CODEC_H264, .data = &one, .len = 1, .key = 1 };
        g_cap_cb(g_cap_user, &au);
        csink_t cs2 = { .first_discont_at = -1 };
        CHECK(src->ops->poll(src, csink, &cs2) == 1 && cs2.n == 1, "its access units come through");
        CHECK(src->ops->keyframe && src->ops->keyframe(src) == 0 && g_cap_idr[1] == 1 && g_cap_idr[0] == 0,
              "a keyframe asked of the sub-stream's encoder");
        source_destroy(src);
    }
    CHECK(g_cap_sub < 0 && g_cap_cb == NULL, "... and stop with it");
}

static void key_tap_cb(void *user, const vg_au_t *au, const vg_stream_info_t *si, vg_codec_t codec)
{
    (void)au, (void)si, (void)codec;
    ++*(int *)user;
}

/* Asking the cameras for keyframes (key_req.h): the limits, whoever
 * wants one, and the wire formats. */
static void test_key_req(void)
{
    /* A server's client waiting for its first keyframe says so (the
     * channel then asks the camera); started, it does not. */
    int calls = 0;
    uint8_t p_au[] = { 0, 0, 0, 1, 0x41, 0x9a }, i_au[] = { 0, 0, 0, 1, 0x65, 0x88 };
    vg_au_t pa = { .codec = VG_CODEC_H264, .data = p_au, .len = sizeof p_au };
    vg_au_t ia = { .codec = VG_CODEC_H264, .data = i_au, .len = sizeof i_au, .key = 1 };
    vg_stream_info_t si = { .width = 640, .height = 360 };
    stream_tap_present(30, 1, 1);
    CHECK(stream_tap_feed(30, 1, &pa, &si, 1, NULL) == 0, "tap: none open, none waits");
    stream_tap_t *kt = stream_tap_open(30, 1, key_tap_cb, &calls);
    CHECK(kt && stream_tap_feed(30, 1, &pa, &si, 1, NULL) == 1 && calls == 0, "tap: opened mid-GOP, it waits");
    CHECK(stream_tap_feed(30, 1, &ia, &si, 1, NULL) == 0 && calls == 1, "tap: its keyframe");
    CHECK(stream_tap_feed(30, 1, &pa, &si, 1, NULL) == 0 && calls == 2, "tap: started, it does not wait");
    stream_tap_close(kt);
    /* A keyframes-only tap (the plate reader's): its keyframes as they
     * come, nothing between, no wait said, no GOP kept for it, not a
     * client. */
    int keys = 0;
    stream_tap_t *ko = stream_tap_open_keys(30, 1, key_tap_cb, &keys);
    CHECK(ko && stream_tap_feed(30, 1, &pa, &si, 1, NULL) == 0 && keys == 0, "keys tap: a P-frame, not given, no wait");
    CHECK(stream_tap_feed(30, 1, &ia, &si, 1, NULL) == 0 && keys == 1, "keys tap: a keyframe given");
    CHECK(stream_tap_feed(30, 1, &pa, &si, 1, NULL) == 0 && keys == 1, "keys tap: the P-frames after it are not");
    CHECK(stream_tap_keep(30, 1) == TAP_KEEP_NONE && stream_tap_clients(30, 1) == 0,
          "keys tap: no GOP kept for it, no client counted");
    stream_tap_close(ko);
    CHECK(stream_tap_feed(30, 1, &ia, &si, 1, NULL) == 0 && keys == 1, "keys tap: closed, not called");
    stream_tap_present(30, 1, 0);

    key_req_t k;
    memset(&k, 0, sizeof k);
    key_req_reset(&k);
    CHECK(key_req_due(&k, 1000) == 0, "key: nothing wanted, nothing asked");
    key_req_want(&k);
    CHECK(key_req_due(&k, 1000) == 1, "key: wanted, asked");
    CHECK(key_req_due(&k, 1001) == 0, "key: the wish was taken");
    key_req_want(&k);
    CHECK(key_req_due(&k, 1500) == 0, "key: one out: waits for its keyframe");
    CHECK(key_req_seen(&k, 1080) == 80, "key: answered in 80 ms");
    CHECK(atomic_load(&k.want) == 0, "key: the keyframe is what was wanted");
    key_req_want(&k);
    CHECK(key_req_due(&k, 1900) == 0, "key: not twice within a second");
    CHECK(key_req_due(&k, 2000) == 1, "key: a second later");
    CHECK(key_req_seen(&k, 2000 + KEY_ANSWER_MS + 1) == -1, "key: a keyframe too late is the camera's own");
    CHECK(k.unanswered == 1 && !k.pending, "key: ... and the request went unanswered");

    /* A camera that ignores them: KEY_IGNORED_N in a row, then never on this connection. */
    memset(&k, 0, sizeof k);
    key_req_reset(&k);
    int64_t t = 10000;
    int asked = 0, ignored = 0;
    for (int i = 0; i < 200; ++i, t += 100) {
        key_req_want(&k);
        int d = key_req_due(&k, t);
        asked += d == 1;
        ignored += d == KEY_DUE_IGNORED;
    }
    CHECK(asked == KEY_IGNORED_N && ignored == 1 && k.off == KEY_IGNORED, "key: ignored: %d asked, %d said", asked,
          ignored);
    key_req_want(&k);
    CHECK(key_req_due(&k, t + 60000) == 0, "key: not asked again on this connection");
    key_req_reset(&k);
    key_req_want(&k);
    CHECK(key_req_due(&k, t + 60000) == 1, "key: a new connection asks again");

    /* Answered every time, still at most KEY_PER_MIN a minute. */
    memset(&k, 0, sizeof k);
    key_req_reset(&k);
    asked = 0;
    for (t = 100000; t < 160000; t += 100) {
        key_req_want(&k);
        if (key_req_due(&k, t) == 1) {
            ++asked;
            key_req_seen(&k, t + 50);
        }
    }
    CHECK(asked == KEY_PER_MIN, "key: %d a minute", asked);

    memset(&k, 0, sizeof k);
    key_req_reset(&k);
    key_req_want(&k);
    key_req_refused(&k);
    key_req_want(&k);
    CHECK(key_req_due(&k, 5000) == 0 && k.off == KEY_UNSUPPORTED, "key: a camera that cannot is not asked");

    /* A refusal (an XM camera's Ret -1, now and then, even to its first
     * request): asked again a second on, and only KEY_IGNORED_N in a row
     * turn it off. */
    key_req_reset(&k);
    key_req_want(&k);
    CHECK(key_req_due(&k, 1000) == 1 && key_req_said_no(&k) == 0 && k.off == KEY_ON && !k.pending,
          "key: refused: still asked");
    CHECK(key_req_due(&k, 1500) == 0 && key_req_due(&k, 2000) == 1, "key: ... again a second after the refusal");
    CHECK(key_req_seen(&k, 2100) == 100 && k.unanswered == 0, "key: ... and answered");
    for (int i = 0; i < KEY_IGNORED_N; ++i) {
        key_req_want(&k);
        CHECK(key_req_due(&k, 3100 + 1000 * i) == 1, "key: refusal %d asked", i + 1);
        CHECK(key_req_said_no(&k) == (i == KEY_IGNORED_N - 1), "key: refusal %d", i + 1);
    }
    key_req_want(&k);
    CHECK(k.off == KEY_UNSUPPORTED && key_req_due(&k, 9000) == 0, "key: %d refusals in a row: off", KEY_IGNORED_N);
    key_req_reset(&k);
    key_req_want(&k);
    CHECK(key_req_due(&k, 1000) == 1 && key_req_due(&k, 1000 + KEY_ANSWER_MS) == 0 && !k.pending && k.unanswered == 1 &&
              key_req_said_no(&k) == 0 && k.unanswered == 1,
          "key: a refusal after its request's time: not counted twice");

    /* A request that did not go (a job busy, no SSRC yet, a failed send)
     * is neither counted nor forgotten. */
    key_req_reset(&k);
    for (int i = 0; i < 3 * KEY_PER_MIN; ++i) {
        key_req_want(&k);
        CHECK(key_req_due(&k, 10000 + i * KEY_MIN_MS) == 1, "key: due");
        key_req_unsent(&k);
    }
    CHECK(atomic_load(&k.want) && !k.pending && k.win_n == 0 && k.off == KEY_ON,
          "key: unsent requests: wanted still, none counted, no strike");
    /* A job's slow calls (an ONVIF lookup) are not the camera ignoring
     * it: the answer's time starts when the job has finished. */
    key_req_reset(&k);
    key_req_want(&k);
    CHECK(key_req_due(&k, 100000) == 1, "key: asked through a job");
    atomic_store(&k.busy, 1);
    for (int64_t t = 100000; t < 100000 + 4 * KEY_ANSWER_MS * KEY_IGNORED_N; t += 100) key_req_due(&k, t);
    CHECK(k.pending && k.unanswered == 0 && k.off == KEY_ON, "key: a busy job: no strike while it runs");
    atomic_store(&k.busy, 0);
    int64_t done = 100000 + 4 * KEY_ANSWER_MS * KEY_IGNORED_N;
    CHECK(key_req_seen(&k, done + 120) == 120 + 100, "key: its keyframe timed from the job's end");

    /* The SDP's feedback for the video's payload type. */
    CHECK(key_sdp_fb("a=rtcp-fb:96 nack pli\r", 96) == KEY_FB_PLI, "sdp fb: pli");
    CHECK(key_sdp_fb("a=rtcp-fb:96 ccm fir", 96) == KEY_FB_FIR, "sdp fb: fir");
    CHECK(key_sdp_fb("a=rtcp-fb:* nack pli", 97) == KEY_FB_PLI, "sdp fb: every type");
    CHECK(key_sdp_fb("a=rtcp-fb:97 nack pli", 96) == 0, "sdp fb: another type's");
    CHECK(key_sdp_fb("a=rtcp-fb:96 nack", 96) == 0, "sdp fb: plain nack is not a keyframe request");
    CHECK(key_sdp_fb("a=rtcp-fb:96 ccm tmmbr", 96) == 0, "sdp fb: tmmbr is not either");
    rtsp_t r;
    memset(&r, 0, sizeof r);
    const char *sdp = "v=0\r\nm=video 0 RTP/AVPF 96\r\na=rtpmap:96 H264/90000\r\na=rtcp-fb:96 nack\r\n"
                      "a=rtcp-fb:96 nack pli\r\na=rtcp-fb:96 ccm fir\r\na=control:track1\r\n"
                      "m=audio 0 RTP/AVP 8\r\na=rtcp-fb:8 nack pli\r\n";
    CHECK(rtsp_parse_sdp(&r, sdp, "rtsp://cam/") == 0 && r.fb == (KEY_FB_PLI | KEY_FB_FIR), "sdp: video fb %u", r.fb);
    sdp = "v=0\r\nm=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\n";
    CHECK(rtsp_parse_sdp(&r, sdp, "rtsp://cam/") == 0 && r.fb == 0, "sdp: no feedback offered");

    /* RTCP: an empty RR, then the PLI or the FIR (RFC 4585, 5104). */
    uint8_t pkt[32];
    size_t n = key_rtcp(pkt, sizeof pkt, KEY_FB_PLI, 0x11223344, 0xA1B2C3D4, 0);
    static const uint8_t pli[] = { 0x80, 201, 0, 1, 0x11, 0x22, 0x33, 0x44,
                                   0x81, 206, 0, 2, 0x11, 0x22, 0x33, 0x44, 0xA1, 0xB2, 0xC3, 0xD4 };
    CHECK(n == sizeof pli && !memcmp(pkt, pli, n), "rtcp: rr + pli (%zu)", n);
    n = key_rtcp(pkt, sizeof pkt, KEY_FB_PLI | KEY_FB_FIR, 0x11223344, 0xA1B2C3D4, 7);
    static const uint8_t fir[] = { 0x80, 201, 0, 1, 0x11, 0x22, 0x33, 0x44, 0x84, 206, 0, 4, 0x11, 0x22, 0x33, 0x44,
                                   0, 0, 0, 0, 0xA1, 0xB2, 0xC3, 0xD4, 7, 0, 0, 0 };
    CHECK(n == sizeof fir && !memcmp(pkt, fir, n), "rtcp: rr + fir (%zu)", n);
    CHECK(key_rtcp(pkt, 10, KEY_FB_PLI, 1, 2, 0) == 0 && key_rtcp(pkt, sizeof pkt, 0, 1, 2, 0) == 0,
          "rtcp: too small, or nothing offered");

    char body[320];
    CHECK(key_netip_body(body, sizeof body, 0x1234ABCD, 2, 1) == 0 &&
          !strcmp(body, "{\"Name\":\"OPForceIframe\",\"OPForceIframe\":{\"Channel\":2,\"Stream\":\"Extra\"},"
                        "\"SessionID\":\"0x1234ABCD\"}"), "netip: %s", body);
    CHECK(key_onvif_body(body, sizeof body, 0, "Profile_<1>") == 0 &&
          !strcmp(body, "<trt:SetSynchronizationPoint><trt:ProfileToken>Profile_&lt;1&gt;</trt:ProfileToken>"
                        "</trt:SetSynchronizationPoint>"), "onvif: %s", body);
    CHECK(key_onvif_body(body, sizeof body, 1, "p2") == 0 && strstr(body, "<tr2:SetSynchronizationPoint xmlns:tr2=") &&
          strstr(body, "<tr2:ProfileToken>p2</tr2:ProfileToken>"), "onvif media2: %s", body);
}

/* ---- segment writer ---------------------------------------------------------------- */

static int count_files(const char *dir)
{
    DIR *d = opendir(dir);
    int n = 0;
    struct dirent *e;
    while (d && (e = readdir(d)) != NULL) n += e->d_name[0] != '.';
    if (d) closedir(d);
    return n;
}

/* A camera's link told from how its pictures come (link_late.h). */
static int late_run(link_late_t *l, int64_t *t, uint64_t *pts, int secs, int stall_every, int stamped, int fps)
{
    int slow = 0, step = 1000 / fps;
    int64_t held = 0;
    for (int64_t e = *t + secs * 1000; *t < e; *t += step, *pts += (uint64_t)step * 1000) {
        /* a stall of 1.5 s: what was sent meanwhile comes in one go after it */
        int64_t in = stall_every ? *t / 1000 % stall_every * 1000 + *t % 1000 : 5000;
        held = in < 1500 ? *t - in + 1500 : *t;
        link_late_push(l, stamped ? *pts : (uint64_t)held * 1000, held);
        slow |= link_late_slow(l, held);
    }
    return slow;
}

static void test_link_late(void)
{
    for (int stamped = 0; stamped < 2; ++stamped) {
        const char *w = stamped ? "the camera's stamps" : "stamped as they come";
        link_late_t l = { 0 };
        int64_t t = 100000;
        uint64_t pts = 7000000;
        CHECK(!late_run(&l, &t, &pts, 120, 0, stamped, 25), "%s: a good link", w);
        CHECK(!late_run(&l, &t, &pts, 90, 100, stamped, 25), "%s: one stall is not a slow link", w);
        CHECK(late_run(&l, &t, &pts, 60, 10, stamped, 25), "%s: a stall every 10 s is", w);
        late_run(&l, &t, &pts, 40, 0, stamped, 25);
        CHECK(link_late_slow(&l, t), "%s: still said 40 s after", w);
        late_run(&l, &t, &pts, 30, 0, stamped, 25);
        CHECK(!link_late_slow(&l, t), "%s: not a minute after", w);
        memset(&l, 0, sizeof l);
        CHECK(!late_run(&l, &t, &pts, 120, 0, stamped, 1), "%s: one picture a second is no gap", w);
        memset(&l, 0, sizeof l);
        int slow = 0;
        for (int k = 0; k < 60; ++k, t += 2000, pts += 2000000) {
            link_late_push(&l, stamped ? pts : (uint64_t)t * 1000, t);
            slow |= link_late_slow(&l, t);
        }
        CHECK(!slow, "%s: nor one in two seconds, from its first", w);
    }
    /* A clock a little fast, and one set back and forth: no delay. */
    link_late_t l = { 0 };
    int slow = 0;
    for (int64_t t = 0; t < 3600000; t += 40) {
        uint64_t pts = (uint64_t)(100000000 + t * 1004);
        if (t > 1200000) pts -= 60000000;
        if (t > 2400000) pts += 3600000000ull;
        link_late_push(&l, pts, t);
        slow |= link_late_slow(&l, t);
    }
    CHECK(!slow, "a camera's clock 0.4 %% fast, set back a minute, forward an hour");
}

static void test_seg_writer(void)
{
    char dir[] = "/tmp/vigil-test-XXXXXX";
    if (!mkdtemp(dir)) return;
    seg_writer_t w;
    CHECK(seg_init(&w, dir, "CAM1", 1, 2) == 0, "seg_init");
    seg_set_ext(&w, "h265");
    uint8_t data[1000] = {0};
    seg_write(&w, data, sizeof data, 0);
    CHECK(count_files(dir) == 0 && w.bytes == 0, "written before the first keyframe");
    seg_write(&w, data, sizeof data, 1);
    CHECK(count_files(dir) == 1 && w.bytes == 1000, "first segment");

    /* Closed and reopened within the same second: a second file, not a
     * truncated first one. */
    seg_close(&w);
    seg_write(&w, data, sizeof data, 1);
    CHECK(count_files(dir) == 2, "same-second reopen: %d files", count_files(dir));
    for (int i = 0; i < 3; ++i) {
        sleep(1);
        seg_write(&w, data, sizeof data, 1);           /* rotates every second */
    }
    seg_close(&w);
    CHECK(count_files(dir) == 2, "keep=2 left %d files", count_files(dir));

    /* Space guard: an idle open segment of another writer is never deleted,
     * and one check deletes at most one finished file. */
    seg_writer_t idle, busy;
    seg_init(&idle, dir, "CAM2", 3600, 0);
    seg_set_ext(&idle, "h265");
    seg_write(&idle, data, sizeof data, 1);
    fflush(idle.f);
    char idle_name[320];
    snprintf(idle_name, sizeof idle_name, "%s", seg_current(&idle));
    sleep(3);                                       /* older than any mtime heuristic */
    seg_init(&busy, dir, "CAM3", 3600, 0);
    seg_set_ext(&busy, "h265");
    busy.reserve = UINT64_MAX;                      /* always "low on space" */
    int before = count_files(dir);
    seg_write(&busy, data, sizeof data, 1);
    struct stat st;
    CHECK(stat(idle_name, &st) == 0, "the guard deleted another writer's open segment");
    CHECK(count_files(dir) >= before - 1 + 1, "one check deleted more than one file (%d -> %d)",
          before, count_files(dir));
    seg_close(&idle);
    seg_close(&busy);

    fs_rm_rf(dir);
}


/* ---- net_connect gives up on a stop -------------------------------------------- */

static volatile int g_net_stop;

static void *set_stop_later(void *arg)
{
    (void)arg;
    usleep(300 * 1000);
    g_net_stop = 1;
    return NULL;
}

static double now_s(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec + tv.tv_usec / 1e6;
}

static void test_net_connect_stop(void)
{
    /* A listener whose accept queue is full: Linux drops further SYNs, so
     * a connect stays pending as it does to a camera that is gone. */
    int l = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t al = sizeof a;
    if (l < 0 || bind(l, (struct sockaddr *)&a, sizeof a) < 0 || listen(l, 0) < 0 ||
        getsockname(l, (struct sockaddr *)&a, &al) < 0) {
        fprintf(stderr, "net_connect test: no listener, skipped\n");
        return;
    }
    int fill[4];
    for (int i = 0; i < 4; ++i) {
        fill[i] = socket(AF_INET, SOCK_STREAM, 0);
        fcntl(fill[i], F_SETFL, O_NONBLOCK);
        if (connect(fill[i], (struct sockaddr *)&a, sizeof a)) {}
    }
    usleep(100 * 1000);
    char port[8], err[64];
    snprintf(port, sizeof port, "%d", ntohs(a.sin_port));
    pthread_t t;
    g_net_stop = 0;
    pthread_create(&t, NULL, set_stop_later, NULL);
    double t0 = now_s();
    int fd = net_connect("127.0.0.1", ntohs(a.sin_port), 5000, &g_net_stop, err, sizeof err);
    double took = now_s() - t0;
    pthread_join(t, NULL);
    CHECK(fd < 0 && took < 1.5 && strstr(err, "stopped"), "connect: fd %d after %.1f s (%s)", fd, took, err);
    if (fd >= 0) close(fd);
    for (int i = 0; i < 4; ++i) close(fill[i]);
    close(l);
}

/* ---- settings schema ------------------------------------------------------------- */

/* A schema of its own, with every field type (vigild's has no enum yet). */
typedef struct { char host[16]; int port; } t_item_t;
typedef struct {
    struct { char mode[8]; int level; int on; char tag[8]; } main;
    t_item_t items[3];
    int      n_items;
} t_root_t;

static int t_check_tag(const char *v, char *msg, size_t cap)
{
    if (strchr(v, ' ')) { snprintf(msg, cap, "no spaces"); return -1; }
    return 0;
}

static const char *const t_modes[] = { "fast", "slow", NULL };
static const schema_field_t t_main[] = {
    { .key = "mode", .type = SCHEMA_ENUM, .off = offsetof(t_root_t, main.mode) - offsetof(t_root_t, main),
      .size = 8, .def_str = "fast", .values = t_modes },
    { .key = "level", .type = SCHEMA_INT, .off = offsetof(t_root_t, main.level) - offsetof(t_root_t, main),
      .def_int = 5, .min = 1, .max = 10 },
    { .key = "on", .type = SCHEMA_BOOL, .off = offsetof(t_root_t, main.on) - offsetof(t_root_t, main),
      .def_int = 1 },
    { .key = "tag", .type = SCHEMA_STRING, .off = offsetof(t_root_t, main.tag) - offsetof(t_root_t, main),
      .size = 8, .def_str = "x", .check = t_check_tag },
};
static const schema_field_t t_item[] = {
    { .key = "host", .type = SCHEMA_STRING, .off = offsetof(t_item_t, host), .size = 16, .required = 1 },
    { .key = "port", .type = SCHEMA_INT, .off = offsetof(t_item_t, port), .def_int = 80, .min = 1, .max = 65535 },
};
static const schema_section_t t_sections[] = {
    { .key = "main", .off = offsetof(t_root_t, main), .fields = t_main, .n_fields = 4 },
    { .key = "items", .is_array = 1, .off = offsetof(t_root_t, items), .count_off = offsetof(t_root_t, n_items),
      .item_size = sizeof(t_item_t), .max_items = 3, .fields = t_item, .n_fields = 2 },
};
static const schema_t t_schema = { .version = 1, .sections = t_sections, .n_sections = 2 };

/* Parse `json` into a fresh t_root_t; returns schema_from_json's result. */
static int t_parse(const char *json, t_root_t *r, int strict, schema_errors_t *errs)
{
    memset(r, 0, sizeof *r);
    memset(errs, 0, sizeof *errs);
    schema_defaults(&t_schema, r);
    cJSON *doc = cJSON_Parse(json);
    if (!doc) return -2;
    int rc = schema_from_json(&t_schema, doc, r, strict, errs);
    cJSON_Delete(doc);
    return rc;
}

/* A camera for channels_config_t.cams, alive to the end of the block. */
#define CAM(u) (&(cam_addr_t[1]){ cam_url(u) }[0])


static int has_error(const schema_errors_t *e, const char *path, const char *msg_part)
{
    for (int i = 0; i < e->n; ++i)
        if (!strcmp(e->e[i].path, path) && strstr(e->e[i].msg, msg_part)) return 1;
    return 0;
}

static void test_schema(void)
{
    t_root_t r;
    schema_errors_t e;

    CHECK(t_parse("{}", &r, 1, &e) == 0 && !strcmp(r.main.mode, "fast") && r.main.level == 5 &&
          r.main.on == 1 && !strcmp(r.main.tag, "x") && r.n_items == 0, "defaults");
    CHECK(t_parse("{\"version\":1,\"main\":{\"mode\":\"slow\",\"level\":10,\"on\":false},"
                  "\"items\":[{\"host\":\"a\"},{\"host\":\"b\",\"port\":554}]}", &r, 1, &e) == 0,
          "good document: %s", e.n ? e.e[0].msg : "");
    CHECK(!strcmp(r.main.mode, "slow") && r.main.level == 10 && r.main.on == 0 && r.n_items == 2 &&
          r.items[0].port == 80 && r.items[1].port == 554 && !strcmp(r.items[1].host, "b"), "values");

    /* limits, types, enums */
    CHECK(t_parse("{\"main\":{\"level\":11}}", &r, 1, &e) < 0 && has_error(&e, "main.level", "out of range 1..10"),
          "max");
    CHECK(t_parse("{\"main\":{\"level\":0}}", &r, 1, &e) < 0 && has_error(&e, "main.level", "out of range"), "min");
    CHECK(t_parse("{\"main\":{\"level\":2.5}}", &r, 1, &e) < 0 && has_error(&e, "main.level", "integer"),
          "fraction");
    CHECK(t_parse("{\"main\":{\"level\":1e12}}", &r, 1, &e) < 0 && has_error(&e, "main.level", "integer"),
          "beyond int");
    CHECK(t_parse("{\"main\":{\"level\":\"5\"}}", &r, 1, &e) < 0 && has_error(&e, "main.level", "integer"),
          "string for int");
    CHECK(t_parse("{\"main\":{\"on\":1}}", &r, 1, &e) < 0 && has_error(&e, "main.on", "true or false"),
          "number for bool");
    CHECK(t_parse("{\"main\":{\"mode\":\"medium\"}}", &r, 1, &e) < 0 &&
          has_error(&e, "main.mode", "one of: fast, slow"), "enum");
    CHECK(t_parse("{\"main\":{\"tag\":\"a b\"}}", &r, 1, &e) < 0 && has_error(&e, "main.tag", "no spaces"),
          "custom check");
    CHECK(t_parse("{\"main\":{\"tag\":\"12345678\"}}", &r, 1, &e) < 0 && has_error(&e, "main.tag", "at most 7"),
          "too long");
    CHECK(t_parse("{\"main\":{\"tag\":\"a\\nb\"}}", &r, 1, &e) < 0 && has_error(&e, "main.tag", "control"),
          "control character");
    CHECK(t_parse("{\"main\":[]}", &r, 1, &e) < 0 && has_error(&e, "main", "object"), "array for object");
    CHECK(t_parse("{\"items\":{}}", &r, 1, &e) < 0 && has_error(&e, "items", "array"), "object for array");
    CHECK(t_parse("{\"items\":[{},{},{},{}]}", &r, 1, &e) < 0 && has_error(&e, "items", "at most 3"),
          "too many items");
    CHECK(t_parse("{\"items\":[{\"port\":1}]}", &r, 1, &e) < 0 && has_error(&e, "items[0].host", "required"),
          "required");
    CHECK(t_parse("{\"items\":[{\"host\":\"\"}]}", &r, 1, &e) < 0 && has_error(&e, "items[0].host", "empty"),
          "required but empty");
    CHECK(t_parse("{\"version\":2}", &r, 1, &e) < 0 && has_error(&e, "version", "must be 1"), "version");
    CHECK(t_parse("[]", &r, 1, &e) < 0, "not an object");

    /* every error is reported, not only the first */
    CHECK(t_parse("{\"main\":{\"level\":0,\"on\":2},\"items\":[{\"port\":0}]}", &r, 1, &e) < 0 && e.total == 4,
          "all errors: %d", e.total);

    /* unknown keys: errors from the API (strict), skipped in a file */
    CHECK(t_parse("{\"main\":{\"levle\":3},\"extra\":{}}", &r, 1, &e) < 0 &&
          has_error(&e, "main.levle", "unknown setting") && has_error(&e, "extra", "unknown section"),
          "unknown keys, strict");
    CHECK(t_parse("{\"main\":{\"levle\":3,\"level\":4},\"extra\":{}}", &r, 0, &e) == 0 && r.main.level == 4,
          "unknown keys, lenient");

    /* schema_validate: the same limits on a struct built in C */
    t_parse("{}", &r, 1, &e);
    r.main.level = 99;
    snprintf(r.main.mode, sizeof r.main.mode, "x");
    memset(&e, 0, sizeof e);
    CHECK(schema_validate(&t_schema, &r, &e) < 0 && has_error(&e, "main.level", "range") &&
          has_error(&e, "main.mode", "one of"), "validate");

    /* to JSON and back */
    t_parse("{\"main\":{\"mode\":\"slow\",\"level\":7,\"on\":false,\"tag\":\"t\"},\"items\":[{\"host\":\"h\",\"port\":9}]}",
            &r, 1, &e);
    cJSON *doc = schema_to_json(&t_schema, &r, 0);
    char *text = cJSON_PrintUnformatted(doc);
    cJSON_Delete(doc);
    t_root_t r2;
    CHECK(text && t_parse(text, &r2, 1, &e) == 0 && r2.main.level == 7 && !r2.main.on &&
          !strcmp(r2.main.mode, "slow") && r2.n_items == 1 && r2.items[0].port == 9, "round trip: %s", text);
    free(text);

    /* the schema describes itself */
    doc = schema_describe(&t_schema);
    text = cJSON_PrintUnformatted(doc);
    cJSON_Delete(doc);
    CHECK(text && strstr(text, "\"path\":\"main.mode\"") && strstr(text, "\"values\":[\"fast\",\"slow\"]") &&
          strstr(text, "\"path\":\"items[].port\"") && strstr(text, "\"min\":1,\"max\":65535"),
          "describe: %s", text ? text : "");
    free(text);
}

static void test_redact(void)
{
    static const char *const cases[][2] = {
        { "rtsp://admin:12345@10.0.0.2/stream", "rtsp://admin:***@10.0.0.2/stream" },
        { "rtsp://10.0.0.2:554/stream", "rtsp://10.0.0.2:554/stream" },
        { "rtsp://admin@10.0.0.2/s", "rtsp://admin@10.0.0.2/s" },
        { "netip://admin:@10.0.0.3:34567/?ch=0", "netip://admin:@10.0.0.3:34567/?ch=0" },
        { "netip://admin:p@ss/w@10.0.0.3/?ch=0", "netip://admin:***@10.0.0.3/?ch=0" },
        /* the RTSP parser accepts '?' and '#' in a password */
        { "rtsp://u:pa?ss@h/x", "rtsp://u:***@h/x" },
        { "rtsp://u:pa#ss@h/x", "rtsp://u:***@h/x" },
        { "netip://u:p?a@ss@h:34567/?ch=1", "netip://u:***@h:34567/?ch=1" },
        /* an '@' in the query hides too much, never too little */
        { "rtsp://u:pw@h/x?token=a@b", "rtsp://u:***@b" },
        { "rtsp://h/x?token=a@b", "rtsp://h/x?token=a@b" },
        { "capture:0", "capture:0" },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        char out[128];
        schema_redact_url(cases[i][0], out, sizeof out);
        CHECK(!strcmp(out, cases[i][1]), "redact %s -> %s", cases[i][0], out);
    }
}

/* ---- a camera's address and login ------------------------------------------------------- */

static void test_cam_addr(void)
{
    static const char odd[] = "p@ss:w/o?r#d \"x\" \\y %41 z";
    char out[512], why[96];
    cam_addr_t a;
    /* Older files' URLs: every form, the credentials as written (no
     * '%' decoding), up to the last '@' before the path. */
    static const struct {
        const char *url, *proto, *host, *user, *pass, *path, *stream;
        int port, ch;
    } ok[] = {
        { "rtsp://admin:12345@10.0.0.2/stream=0", "rtsp", "10.0.0.2", "admin", "12345", "/stream=0", "main", 0, 0 },
        { "rtsp://10.0.0.2:8554", "rtsp", "10.0.0.2", "", "", "/", "main", 8554, 0 },
        { "rtsp://u:p%41ss@h/x?a=1&b=2#frag", "rtsp", "h", "u", "p%41ss", "/x?a=1&b=2", "main", 0, 0 },
        { "rtsp://u:p@ss@h/x", "rtsp", "h", "u", "p@ss", "/x", "main", 0, 0 },
        { "rtsp://u:a:b:c@h/x", "rtsp", "h", "u", "a:b:c", "/x", "main", 0, 0 },
        { "rtsp://u@[fe80::1]:554/x", "rtsp", "fe80::1", "u", "", "/x", "main", 554, 0 },
        { "netip://admin:@10.0.0.3:34567/?ch=2&stream=extra", "netip", "10.0.0.3", "admin", "", "", "sub", 34567, 2 },
        { "netip://10.0.0.3", "netip", "10.0.0.3", "", "", "", "main", 0, 0 },
        { "netip://h/?stream=Main&ch=1", "netip", "h", "", "", "", "main", 0, 1 },
        { "dahua://op:pw@cam.lan:3777/?ch=5&stream=sub", "dahua", "cam.lan", "op", "pw", "", "sub", 3777, 5 },
        { "capture:3", "capture", "", "", "", "", "", 0, 3 },
    };
    for (size_t i = 0; i < sizeof ok / sizeof ok[0]; ++i) {
        memset(&a, 0, sizeof a);
        int rc = cam_addr_from_url(ok[i].url, &a, why, sizeof why);
        CHECK(rc == 0 && !strcmp(a.protocol, ok[i].proto) && !strcmp(a.host, ok[i].host) &&
                  !strcmp(a.user, ok[i].user) && !strcmp(a.password, ok[i].pass) && !strcmp(a.path, ok[i].path) &&
                  !strcmp(a.stream, ok[i].stream) && a.port == ok[i].port && a.channel == ok[i].ch,
              "from %s: %s %s:%d %s/%s %s %s ch %d (%s)", ok[i].url, a.protocol, a.host, a.port, a.user, a.password,
              a.path, a.stream, a.channel, rc ? why : "");
    }
    static const char *const bad[] = {
        "", "http://x/", "rtsp://", "rtsp://h:99999/x", "rtsp://h:x/", "netip://h/?ch=300", "capture:x",
        "capture:-1", "ftp://h/", "rtsp://u:p/w@h/x",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        memset(&a, 0, sizeof a);
        CHECK(cam_addr_from_url(bad[i], &a, why, sizeof why) < 0 && why[0] && !a.protocol[0], "not read: %s (%s)",
              bad[i], why);
    }
    /* Text for people: never the login, whatever it holds. */
    memset(&a, 0, sizeof a);
    snprintf(a.protocol, sizeof a.protocol, "rtsp");
    snprintf(a.host, sizeof a.host, "10.0.0.2");
    snprintf(a.user, sizeof a.user, "ad@min");
    snprintf(a.password, sizeof a.password, "%s", odd);
    snprintf(a.path, sizeof a.path, "/live?x=1");
    cam_addr_str(&a, out, sizeof out);
    CHECK(!strcmp(out, "rtsp://10.0.0.2:554/live?x=1"), "str: %s", out);
    snprintf(a.protocol, sizeof a.protocol, "netip");
    a.channel = 3;
    cam_addr_str(&a, out, sizeof out);
    CHECK(!strcmp(out, "netip://10.0.0.2:34567/?ch=3&stream=main") && !strstr(out, "ad@min"), "str: %s", out);
    snprintf(a.host, sizeof a.host, "fe80::2");
    snprintf(a.stream, sizeof a.stream, "sub");
    cam_addr_str(&a, out, sizeof out);
    CHECK(!strcmp(out, "netip://[fe80::2]:34567/?ch=3&stream=extra"), "str, IPv6: %s", out);
    /* The device service and the snapshot: on its host, no login in them. */
    snprintf(a.host, sizeof a.host, "cam");
    cam_addr_onvif_url(&a, out, sizeof out);
    CHECK(!out[0], "no ONVIF set: found from the host");
    a.onvif_port = 8899;
    cam_addr_onvif_url(&a, out, sizeof out);
    CHECK(!strcmp(out, "http://cam:8899/onvif/device_service"), "onvif: %s", out);
    a.onvif_port = 0;
    snprintf(a.onvif_path, sizeof a.onvif_path, "/dev");
    cam_addr_onvif_url(&a, out, sizeof out);
    CHECK(!strcmp(out, "http://cam/dev"), "onvif, its path: %s", out);
    snprintf(a.snapshot_path, sizeof a.snapshot_path, "/cgi-bin/snap.cgi?c=1");
    a.snapshot_port = 8080;
    cam_addr_snapshot_url(&a, out, sizeof out);
    CHECK(!strcmp(out, "http://cam:8080/cgi-bin/snap.cgi?c=1") && !strstr(out, "p@ss"), "snapshot: %s", out);
    /* The login copied out for a protocol, as it is. */
    char host[128], user[CAM_USER_MAX], pass[CAM_PASS_MAX];
    CHECK(cam_addr_login(&a, "admin", host, sizeof host, user, sizeof user, pass, sizeof pass) == 0 &&
              !strcmp(user, "ad@min") && !strcmp(pass, odd) && !strcmp(host, "cam"), "login: %s / %s", user, pass);
    a.user[0] = 0;
    CHECK(cam_addr_login(&a, "admin", host, sizeof host, user, sizeof user, pass, sizeof pass) == 0 &&
              !strcmp(user, "admin"), "no user: admin");
    CHECK(cam_addr_login(&a, "admin", host, 3, user, sizeof user, pass, sizeof pass) < 0, "a host too long");
    char hu[64], hp[64], hh[64], hpath[64];
    int hport = 0;
    CHECK(cam_http_split("http://u:p@h:81/a?b", hu, sizeof hu, hp, sizeof hp, hh, sizeof hh, &hport, hpath,
                         sizeof hpath) == 0 && !strcmp(hh, "h") && hport == 81 && !strcmp(hpath, "/a?b") &&
              !strcmp(hu, "u") && !strcmp(hp, "p"), "http split");
    CHECK(cam_http_split("http://h", hu, sizeof hu, hp, sizeof hp, hh, sizeof hh, &hport, hpath, sizeof hpath) == 0 &&
              !strcmp(hpath, "/") && !hport, "http split, no path");
    CHECK(cam_http_split("https://h:443/a", hu, sizeof hu, hp, sizeof hp, hh, sizeof hh, &hport, hpath,
                         sizeof hpath) < 0, "https: not split (vigil has no TLS; its fields say http)");
    /* NETIP's login: JSON, the user escaped; the password only hashed. */
    char body[512];
    CHECK(netip_login_body("a\"d\\m\n", odd, body, sizeof body) == 0, "netip login body");
    cJSON *j = cJSON_Parse(body);
    const cJSON *un = cJSON_GetObjectItemCaseSensitive(j, "UserName"), *pw = cJSON_GetObjectItemCaseSensitive(j, "PassWord");
    char hash[9];
    md5_sofia(odd, hash);
    CHECK(cJSON_IsString(un) && !strcmp(un->valuestring, "a\"d\\m\n") && cJSON_IsString(pw) &&
              !strcmp(pw->valuestring, hash) && !strstr(body, "p@ss"),
          "netip login: %s", body);
    cJSON_Delete(j);
    CHECK(netip_login_body("admin", odd, body, 20) < 0, "netip login: too long for the buffer");
}

/* The channels a NETIP login's answer says the device has: a two-lens
 * camera's three pictures, an NVR's inputs; 0 when it does not say. */
static void test_netip_login_channels(void)
{
    static const char *const ok[] = {
        "{\"Ret\":100,\"SessionID\":\"0x0B\",\"ChannelNum\":3}",
        "{\"ChannelNum\":\"16\",\"Ret\":100}",
        "{\"ChannelNum\":1}",
    };
    static const int want[] = { 3, 16, 1 };
    for (size_t i = 0; i < sizeof ok / sizeof ok[0]; ++i)
        CHECK(netip_login_channels(ok[i], strlen(ok[i])) == want[i], "netip login channels: %s", ok[i]);
    static const char *const none[] = {
        "{\"Ret\":100}", "{\"ChannelNum\":0}", "{\"ChannelNum\":-2}", "{\"ChannelNum\":257}",
        "{\"ChannelNum\":2.5}", "{\"ChannelNum\":\"x\"}", "{\"ChannelNum\":null}", "not json", "",
    };
    for (size_t i = 0; i < sizeof none / sizeof none[0]; ++i)
        CHECK(netip_login_channels(none[i], strlen(none[i])) == 0, "netip login channels, none: %s", none[i]);
    CHECK(netip_login_channels(NULL, 0) == 0, "netip login channels: no answer");
}

/* ---- configuration file and store ---------------------------------------------------------- */

static void write_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    if (!f) return;
    fputs(text, f);
    fclose(f);
}

/* A file whole (docs/vigil.example.yaml is past 64 KiB) */
static char *read_file(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    size_t cap = 65536, n = 0;
    char *b = calloc(1, cap);
    while (b) {
        n += fread(b + n, 1, cap - 1 - n, f);
        if (n < cap - 1 || feof(f)) break;
        char *nb = realloc(b, cap * 2);   /* docs/vigil.example.yaml is past 64 KiB */
        if (!nb) { free(b); b = NULL; break; }
        b = nb;
        memset(b + cap, 0, cap);
        cap *= 2;
    }
    fclose(f);
    return b;
}

static char *config_text(const vigil_config_t *c)
{
    cJSON *doc = schema_to_json(&config_schema, c, 0);
    char *t = cJSON_PrintUnformatted(doc);
    cJSON_Delete(doc);
    return t;
}

/* `t` with every sealed value's base64 cut (secret.h): files that differ
 * only in the nonces compare equal. In place; returns `t`. */
static char *unsealed(char *t)
{
    char *w = t;
    for (const char *r = t; *r;) {
        if (!strncmp(r, "enc:v1:", 7)) {
            memcpy(w, "enc:v1:", 7);
            w += 7;
            r += 7 + strspn(r + 7, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=");
        } else {
            *w++ = *r++;
        }
    }
    *w = 0;
    return t;
}

/* Write `text` to `path` and load it into `d`, errors into `e`. */
static int load_text(const char *path, const char *text, vigil_config_t *d, schema_errors_t *e)
{
    write_file(path, text);
    memset(e, 0, sizeof *e);
    return config_load_file(path, d, e);
}

/* Events' rules as older files have them (every field written, the week
 * in letters, "2, 5" with a space, a rate "motion" from before the motion
 * gate): read as they were, kept packed (a week as bits, the cameras as a
 * mask), written back with only what is not a default, and the same when
 * read again. A table with a rule of its own for every camera and every
 * kind of Events' pages fits. */
static void test_alarm_rules_file(void)
{
    char dir[] = "/tmp/vigil-rules-XXXXXX", path[128];
    if (!mkdtemp(dir)) return;
    snprintf(path, sizeof path, "%s/vigil.yaml", dir);
    static vigil_config_t c, d;
    schema_errors_t e = { 0 };
    const char *night = "AAAAAAAAAAAA--------------------------------AAAA";
    char text[4096];
    snprintf(text, sizeof text,
             "cameras:\n  - protocol: rtsp\n    host: 10.0.0.2\n    rec_detect: motion\n"
             "alarm_rules:\n"
             "  - source: motion\n    camera: 0\n    enabled: true\n    mon: %s\n    tue: %s\n    wed: %s\n"
             "    thu: %s\n    fri: %s\n    sat: %s\n    sun: %s\n    latch: false\n    cooldown: 30\n"
             "    popup: true\n    toast: true\n    buzzer: false\n    record: true\n    record_cameras: \"5, 2\"\n"
             "    snapshot: false\n    mail: false\n    telegram: false\n    center: false\n    hook: \"\"\n"
             "    ptz_camera: 0\n    ptz_preset: \"\"\n"
             "  - source: rec_human\n    camera: 1\n    enabled: true\n    toast: false\n",
             night, night, night, night, night, night, night);
    CHECK(load_text(path, text, &c, &e) == 0 && c.n_alarm_rules == 2, "an older file's rules: loaded (%s)",
          e.n ? e.e[0].msg : "");
    const config_alarm_rule_t *r = &c.alarm_rule[0];
    CHECK(r->popup && r->record && r->toast && r->cooldown == 30 && r->record_cameras == (1ull << 1 | 1ull << 4) &&
              config_slot_on(r->day[0], 0) && config_slot_on(r->day[6], 47) && !config_slot_on(r->day[3], 30),
          "packed: the week as bits, \"5, 2\" as CAM2 and CAM5");
    char note[200];
    CHECK(recdet_sync(NULL, &c, note, sizeof note) == 1 && !strcmp(c.cameras[0].rec_detect, "normal") &&
              recdet_kinds(&c, 0) == CH_EV_HUMAN,
          "\"motion\" looks at normal now, its kind as it was (%s)", note);
    struct tm tm = { .tm_wday = 3, .tm_hour = 23 };     /* Wednesday 23:00 */
    CHECK(alarm_week_armed(r->day, &tm), "armed on Wednesday night");
    tm.tm_hour = 12;
    CHECK(!alarm_week_armed(r->day, &tm), "not at noon");
    char *t = config_file_text(&c, CONFIG_YAML);
    const char *rules = t ? strstr(t, "\nalarm_rules:\n") : NULL;
    CHECK(rules && strstr(rules, "  - source: motion\n    mon: AAAAAAAAAAAA----") && strstr(rules, "record_cameras: \"2,5\"\n") &&
              !strstr(rules, "\n    camera: 0") && !strstr(rules, "cooldown:") && !strstr(rules, "latch:") &&
              strstr(rules, "  - source: rec_human\n    camera: 1\n    toast: false\n"),
          "written with only what is not a default:\n%s", rules ? rules : "");
    if (t) write_file(path, t);
    free(t);
    memset(&e, 0, sizeof e);
    CHECK(config_load_file(path, &d, &e) == 0 && d.n_alarm_rules == 2 &&
              !memcmp(d.alarm_rule, c.alarm_rule, sizeof d.alarm_rule[0] * 2),
          "read again: the same rules");

    /* every camera's every kind of Events' pages, each a rule of its own */
    static const char *const kinds[] = { "motion", "human", "face", "vehicle", "line_crossing", "intrusion",
                                         "video_loss", "tamper", "alarm_input", "other", "animal", "plate",
                                         "rec_human", "rec_vehicle", "rec_animal", "rec_face", "rec_plate" };
    config_defaults(&d);
    for (int ch = 0; ch <= CHANNEL_MAX; ++ch)
        for (int k = 0; k < 17; ++k) {
            if (d.n_alarm_rules == ALARM_RULES_MAX) break;
            config_alarm_rule_t *x = &d.alarm_rule[d.n_alarm_rules++];
            *x = c.alarm_rule[0];
            snprintf(x->source, sizeof x->source, "%s", kinds[k]);
            x->camera = ch;
        }
    CHECK(d.n_alarm_rules == (CHANNEL_MAX + 1) * 17 && ALARM_RULES_MAX >= (CHANNEL_MAX + 1) * 17,
          "room for every camera's own and every camera's rule of each kind (%d)", ALARM_RULES_MAX);
    memset(&e, 0, sizeof e);
    CHECK(schema_validate(&config_schema, &d, &e) == 0, "the full table is valid");
    t = config_file_text(&d, CONFIG_YAML);
    if (t) write_file(path, t);
    memset(&e, 0, sizeof e);
    CHECK(t && config_load_file(path, &c, &e) == 0 && c.n_alarm_rules == d.n_alarm_rules &&
              !memcmp(c.alarm_rule, d.alarm_rule, sizeof c.alarm_rule[0] * (size_t)d.n_alarm_rules),
          "the full table written and read back (%zu bytes: %s)", t ? strlen(t) : 0, e.n ? e.e[0].msg : "");
    free(t);
    fs_rm_rf(dir);
}

static void test_config_file(void)
{
    char dir[] = "/tmp/vigil-cfg-XXXXXX", path[128], tmp[160], err[160];
    if (!mkdtemp(dir)) return;
    snprintf(path, sizeof path, "%s/vigil.yaml", dir);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    vigil_config_t c, d;
    schema_errors_t e = { 0 };

    CHECK(config_format("/etc/vigil.yaml") == CONFIG_YAML && config_format("vigil.yml") == CONFIG_YAML &&
          config_format("/etc/vigil") == CONFIG_YAML && config_format("/etc/vigil.json") == CONFIG_JSON &&
          config_format(".json") == CONFIG_JSON && config_format("json") == CONFIG_YAML, "format by name");
    CHECK(config_load_file(path, &c, &e) == 1 && c.n_cameras == 0 && c.record.segment == 60 &&
          c.record.keep == 3 && !c.record.path[0] && c.api.auth == 1 && !strcmp(c.api.listen, "0.0.0.0:8080"),
          "missing file: defaults");

    /* save + load: the same settings */
    c.n_cameras = 2;
    c.cameras[0].addr = cam_url("rtsp://admin:secret@10.0.0.2/stream");
    snprintf(c.cameras[0].name, sizeof c.cameras[0].name, "Gate");
    c.cameras[0].enabled = 1;
    c.cameras[1].addr = cam_url("netip://admin:@10.0.0.3/?ch=1&stream=extra");
    c.cameras[1].enabled = 0;
    /* Items built in C carry their defaults themselves (an array's are zeroed). */
    snprintf(c.cameras[0].events, sizeof c.cameras[0].events, "auto");
    snprintf(c.cameras[1].events, sizeof c.cameras[1].events, "onvif");
    snprintf(c.cameras[0].snapshots, sizeof c.cameras[0].snapshots, "on");
    snprintf(c.cameras[1].snapshots, sizeof c.cameras[1].snapshots, "off");
    snprintf(c.cameras[0].record_main, sizeof c.cameras[0].record_main, "auto");
    snprintf(c.cameras[1].record_main, sizeof c.cameras[1].record_main, "manual");
    snprintf(c.cameras[0].record_sub, sizeof c.cameras[0].record_sub, "stop");
    snprintf(c.cameras[1].record_sub, sizeof c.cameras[1].record_sub, "auto");
    snprintf(c.cameras[0].ai_push, sizeof c.cameras[0].ai_push, "auto");
    snprintf(c.cameras[1].ai_push, sizeof c.cameras[1].ai_push, "plates");
    snprintf(c.cameras[0].snapshot_source, sizeof c.cameras[0].snapshot_source, "auto");
    snprintf(c.cameras[1].snapshot_source, sizeof c.cameras[1].snapshot_source, "nvr");
    /* the recorder's detection of them (recdet.h): saved and read back */
    snprintf(c.cameras[0].rec_detect, sizeof c.cameras[0].rec_detect, "off");
    snprintf(c.cameras[1].rec_detect, sizeof c.cameras[1].rec_detect, "motion");
    snprintf(c.cameras[0].rec_sensitivity, sizeof c.cameras[0].rec_sensitivity, "normal");
    snprintf(c.cameras[1].rec_sensitivity, sizeof c.cameras[1].rec_sensitivity, "high");
    snprintf(c.cameras[0].loiter_kinds, sizeof c.cameras[0].loiter_kinds, "both");
    snprintf(c.cameras[1].loiter_kinds, sizeof c.cameras[1].loiter_kinds, "people");
    c.cameras[1].loiter_s = 45;
    snprintf(c.cameras[1].loiter_area, sizeof c.cameras[1].loiter_area, "0.25,0.4,0.5,0.6");
    c.cameras[1].addr.onvif_port = 8899;
    snprintf(c.cameras[1].addr.onvif_path, sizeof c.cameras[1].addr.onvif_path, "/onvif/device_service");
    snprintf(c.cameras[0].audio, sizeof c.cameras[0].audio, "auto");
    snprintf(c.cameras[1].audio, sizeof c.cameras[1].audio, "off");
    snprintf(c.cameras[0].ptz, sizeof c.cameras[0].ptz, "auto");
    snprintf(c.cameras[1].ptz, sizeof c.cameras[1].ptz, "netip");
    snprintf(c.cameras[0].talk, sizeof c.cameras[0].talk, "auto");
    snprintf(c.cameras[1].talk, sizeof c.cameras[1].talk, "off");
    snprintf(c.cameras[0].metadata, sizeof c.cameras[0].metadata, "auto");
    snprintf(c.cameras[1].metadata, sizeof c.cameras[1].metadata, "off");
    snprintf(c.cameras[0].time_sync, sizeof c.cameras[0].time_sync, "off");
    snprintf(c.cameras[1].time_sync, sizeof c.cameras[1].time_sync, "on");
    for (int k = 0; k < 2; ++k) {
        snprintf(c.cameras[k].coax_protocol, sizeof c.cameras[k].coax_protocol, "auto");
        snprintf(c.cameras[k].signal, sizeof c.cameras[k].signal, k ? "cvi" : "auto");
        for (int w = 0; w < 7; ++w) c.cameras[k].pic[w] = 50;
    }
    c.cameras[1].pic[0] = 62;               /* an analog input's brightness, kept */
    snprintf(c.cameras[1].coax_protocol, sizeof c.cameras[1].coax_protocol, "acp8");
    snprintf(c.record.path, sizeof c.record.path, "/mnt/sda1/rec");
    c.record.segment = 300;
    /* A world-readable file and a symlink where an older vigild put its
     * temporary file: neither may receive the passwords. */
    char victim[160];
    snprintf(victim, sizeof victim, "%s/victim", dir);
    write_file(victim, "victim");
    chmod(victim, 0644);
    if (symlink(victim, tmp)) {}
    write_file(path, "{}");
    chmod(path, 0644);
    CHECK(config_save_file(path, &c, err, sizeof err) == 0, "save: %s", err);
    struct stat st;
    CHECK(stat(path, &st) == 0 && (st.st_mode & 0777) == 0600, "saved 0600 (it holds passwords)");
    char *v = read_file(victim);
    CHECK(v && !strcmp(v, "victim"), "a symlink at PATH.tmp is not written through");
    free(v);
    unlink(tmp);
    unlink(victim);
    CHECK(count_files(dir) == 1, "no temporary file left: %d files", count_files(dir));
    memset(&e, 0, sizeof e);
    CHECK(config_load_file(path, &d, &e) == 0, "load what was saved: %s", e.n ? e.e[0].msg : "");
    char *a = config_text(&c), *b = config_text(&d);
    CHECK(a && b && !strcmp(a, b), "round trip:\n%s\n%s", a, b);
    CHECK(d.cameras[1].pic[0] == 62 && d.cameras[1].pic[1] == 50 && !strcmp(d.cameras[1].coax_protocol, "acp8") &&
              !strcmp(d.cameras[1].signal, "cvi") && !strcmp(d.cameras[0].signal, "auto"),
          "an analog input's picture and coax protocol kept");
    free(b);
    char *raw = read_file(path);
    CHECK(raw && strstr(raw, "\n    password: \"enc:v1:") && !strstr(raw, "secret"),
          "the file has the password, sealed");
    CHECK(raw && !strncmp(raw, "# vigild configuration", 22) && strstr(raw, "\nversion: 2\n") &&
          strstr(raw, "\ncameras:\n  - protocol: rtsp\n    host: \"10.0.0.2\"\n    port: 0\n    user: admin\n") &&
          strstr(raw, "\n    path: /stream\n") && strstr(raw, "\n    name: Gate\n    enabled: true\n") &&
          strstr(raw, "\nrecord:\n  path: /mnt/sda1/rec\n") && strstr(raw, "\n  listen: \"0.0.0.0:8080\"\n") &&
          strstr(raw, "not kept") && !strstr(raw, "\n  #") && !strstr(raw, "# Cameras"),
          "YAML, the settings alone:\n%s", raw ? raw : "");
    /* and to be read, with the schema's own help text */
    char *help = config_file_text(&c, CONFIG_YAML);
    CHECK(help && strstr(help, "\nrecord:\n  # Recording directory: Not set on the screen") &&
          strstr(help, "\n  path: /mnt/sda1/rec\n") &&
          strstr(help, "  # is recorded into the pool. Kept so that older files load. 10..3600,\n"
                      "  # default 60.\n  segment: 300\n") &&
          strstr(help, "  # made; a pool keeps its own. 4..1024, default 256.\n  chunk_mb: 256\n") &&
          strstr(help, "# Cameras: In tile order: the first is CAM1. One per channel at most. Each\n# one:\n#   protocol: Protocol.") &&
          strstr(help, "\n  listen: \"0.0.0.0:8080\"\n") && strstr(help, "not kept"),
          "YAML with the help as comments:\n%s", help ? help : "");
    CHECK(help && raw && strlen(raw) * 5 < strlen(help), "the help is most of it: %zu of %zu bytes saved",
          raw ? strlen(raw) : 0, help ? strlen(help) : 0);
    free(help);
    free(raw);
    /* and saved again, the same file */
    char path2[160];
    snprintf(path2, sizeof path2, "%s/again.yaml", dir);
    CHECK(config_save_file(path2, &d, err, sizeof err) == 0, "save again: %s", err);
    raw = read_file(path);
    char *raw2 = read_file(path2);
    CHECK(raw && raw2 && !strcmp(unsealed(raw), unsealed(raw2)), "load, save: the same text but for the nonces");
    free(raw);
    free(raw2);
    unlink(path2);

    /* Strings that YAML would read as something else, or not at all, are
     * quoted; each one comes back as it was. */
    static const char *const names[] = {
        "", "yes", "No", "on", "OFF", "true", "False", "y", "n", "null", "Null", "~", "123", "-1", "+1",
        "0x1f", "1e3", ".5", "1.0", "0", "007", " lead", "trail ", "a: b", "a #b", "#hash", "a#b", "key:",
        "-", "- x", "?", "? x", ":", "@at", "`tick", "!tag", "&anchor", "*alias", "%pct", "|lit", ">fold",
        "'single'", "\"double\"", "back\\slash", "[x]", "{y}", "a,b", "Gate 2", "Ворота", "門",
        "\xc2\x80" "c1", "nel\xc2\x85", "ls\xe2\x80\xa8", "bom\xef\xbb\xbf", "nb\xc2\xa0sp", "emoji \xf0\x9f\x93\xb7",
        "tab\tinside", "x\x7f",
    };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; ++i) {
        int control = strchr(names[i], '\t') || strchr(names[i], 0x7f);
        snprintf(c.cameras[0].name, sizeof c.cameras[0].name, "%s", names[i]);
        memset(&e, 0, sizeof e);
        if (control) {                  /* refused before it could be saved */
            CHECK(schema_validate(&config_schema, &c, &e) < 0 && has_error(&e, "cameras[0].name", "control"),
                  "control character refused: %s", names[i]);
            continue;
        }
        CHECK(config_save_file(path, &c, err, sizeof err) == 0, "save name '%s': %s", names[i], err);
        memset(&e, 0, sizeof e);
        int rc = config_load_file(path, &d, &e);
        CHECK(rc == 0 && !strcmp(d.cameras[0].name, names[i]) && d.n_cameras == 2 && d.cameras[0].enabled,
              "name '%s' comes back as '%s' (%s)", names[i], d.cameras[0].name, e.n ? e.e[0].msg : "");
    }
    /* Any user and password, saved and read back as they are: the
     * password sealed, the user quoted as YAML needs. */
    static const struct {
        const char *proto, *user, *pass, *path;
    } logins[] = {
        { "rtsp", "admin", "p@ss:w/o?r#d \"x\" \\y %41 z", "/live?a=1&b=2" },
        { "rtsp", "a\"d\\m:i@n/#?", "\"q\" \\ @", "/x" },
        { "netip", "admin", "%%25%zz%", "" },
        { "dahua", "ад:мин", "пароль\twith\x01" "control", "" },
        { "rtsp", "u", "", "/x?token=a@b" },
    };
    snprintf(c.cameras[0].name, sizeof c.cameras[0].name, "Gate");
    for (size_t i = 0; i < sizeof logins / sizeof logins[0]; ++i) {
        cam_addr_t *a = &c.cameras[0].addr;
        memset(a, 0, sizeof *a);
        snprintf(a->protocol, sizeof a->protocol, "%s", logins[i].proto);
        snprintf(a->host, sizeof a->host, "10.0.0.2");
        snprintf(a->user, sizeof a->user, "%s", logins[i].user);
        snprintf(a->password, sizeof a->password, "%s", logins[i].pass);
        snprintf(a->path, sizeof a->path, "%s", logins[i].path);
        snprintf(a->stream, sizeof a->stream, "main");
        snprintf(a->transport, sizeof a->transport, "auto");
        memset(&e, 0, sizeof e);
        CHECK(schema_validate(&config_schema, &c, &e) == 0, "login %s valid: %s", logins[i].user,
              e.n ? e.e[0].msg : "");
        CHECK(config_save_file(path, &c, err, sizeof err) == 0, "save login: %s", err);
        raw = read_file(path);
        CHECK(raw && (!logins[i].pass[0] || !strstr(raw, logins[i].pass)), "the password sealed in the file");
        free(raw);
        memset(&e, 0, sizeof e);
        CHECK(config_load_file(path, &d, &e) == 0 && cam_addr_same(&d.cameras[0].addr, a),
              "login %s / %s comes back as %s / %s (%s)", logins[i].user, logins[i].pass, d.cameras[0].addr.user,
              d.cameras[0].addr.password, e.n ? e.e[0].msg : "");
    }
    c.cameras[0].addr = cam_url("rtsp://admin:secret@10.0.0.2/stream");

    /* the documented example stays valid, and is what vigild writes */
    char example[512];
    snprintf(example, sizeof example, "%s/../../docs/vigil.example.yaml", g_data);
    memset(&e, 0, sizeof e);
    CHECK(config_load_file(example, &d, &e) == 0 && d.n_cameras == 3 && !d.cameras[2].enabled &&
          !strcmp(cam_s(&d.cameras[1].addr), "netip://admin@192.168.1.11:34567/?ch=0&stream=main"),
          "docs/vigil.example.yaml: %s", e.n ? e.e[0].msg : "");
    char *ex = read_file(example), *gen = config_file_text(&d, CONFIG_YAML);
    CHECK(ex && gen && !strcmp(ex, gen),
          "docs/vigil.example.yaml is what vigild prints (vigild -f docs/vigil.example.yaml -w -):\n%s",
          gen ? gen : "");
    free(ex);
    free(gen);

    /* what people type */
    CHECK(load_text(path, "# just a comment\n", &d, &e) == 0 && d.record.segment == 60, "comments only: defaults");
    CHECK(load_text(path, "", &d, &e) == 0 && d.n_cameras == 0, "empty: defaults");
    CHECK(load_text(path,
                    "cameras:\n"
                    "- url: rtsp://10.0.0.2/live\n"         /* plain: a ':' not followed by a space */
                    "  enabled: yes\n"
                    "  name:\n"                             /* empty */
                    "- {url: 'netip://admin:@10.0.0.3/?ch=0', enabled: Off, name: 'it''s'}\n"
                    "- url: \"capture:0\"\n"
                    "  enabled: \"no\"\n"
                    "record:\n"
                    "  path: '/mnt/sda1/rec'\n"
                    "  segment: +90   # seconds\n"
                    "  keep: \"5\"\n"
                    "  allow_rootfs: TRUE\n"
                    "api:\n"
                    "  listen: 8080\n"                      /* a string setting given a number */
                    "  auth: on\n", &d, &e) == 0,
          "hand-written YAML: %s %s", e.n ? e.e[0].path : "", e.n ? e.e[0].msg : "");
    CHECK(d.n_cameras == 3 && d.cameras[0].enabled == 1 && !d.cameras[0].name[0] &&
          !strcmp(d.cameras[1].name, "it's") && d.cameras[1].enabled == 0 && d.cameras[2].enabled == 0 &&
          !strcmp(cam_s(&d.cameras[2].addr), "capture:0") && !strcmp(d.record.path, "/mnt/sda1/rec") &&
          d.record.segment == 90 && d.record.keep == 5 && d.record.allow_rootfs == 1 &&
          !strcmp(d.api.listen, "8080") && d.api.auth == 1, "values as typed");
    /* the firmware's earlier vigil.yaml: a camera is just its URL (read as
     * an older file's: fields now) */
    CHECK(load_text(path,
                    "cameras:\n"
                    "  - rtsp://admin:12345@192.168.1.10/stream=0\n"
                    "  - \"netip://admin:@192.168.1.11:34567/?ch=0&stream=main\"\n"
                    "record:\n"
                    "  path: \"\"\n"
                    "  segment: 60\n"
                    "  keep: 0\n", &d, &e) == 0 && d.n_cameras == 2 && d.cameras[0].enabled &&
          !strcmp(cam_s(&d.cameras[0].addr), "rtsp://admin:12345@192.168.1.10/stream=0") && !d.cameras[0].name[0] &&
          !strcmp(cam_s(&d.cameras[1].addr), "netip://admin@192.168.1.11:34567/?ch=0&stream=main") &&
          d.record.keep == 0,
          "a camera given as its URL: %s %s", e.n ? e.e[0].path : "", e.n ? e.e[0].msg : "");
    /* An older URL that does not read: the camera kept, switched off,
     * no host, for its address to be set again; never dropped. */
    CHECK(load_text(path, "cameras:\n  - url: http://x/\n    name: Odd\n  -\n", &d, &e) == 0 && d.n_cameras == 2 &&
              !d.cameras[0].enabled && !strcmp(d.cameras[0].name, "Odd") && d.cameras[0].addr.protocol[0] &&
              !d.cameras[0].addr.host[0] && !d.cameras[1].addr.protocol[0],
          "a bad URL: kept, off; an empty item is an empty slot (%d %s)", d.n_cameras, e.n ? e.e[0].msg : "");
    CHECK(load_text(path, "cameras:\nrecord:\n", &d, &e) == 0 && d.n_cameras == 0 && d.record.segment == 60,
          "an empty section: no cameras, defaults");
    CHECK(load_text(path, "{\"version\": 2, \"record\": {\"segment\": 120, \"allow_rootfs\": true}}", &d, &e) == 0 &&
          d.record.segment == 120 && d.record.allow_rootfs, "JSON is YAML too");
    CHECK(load_text(path, "version: 2\nfuture:\n  x: [1, {y: 2}]\nrecord:\n  segment: 90\n  later: true\n",
                    &d, &e) == 0 && d.record.segment == 90, "a newer file's keys are skipped");

    /* wrong values: the defaults, with each error and its path */
    CHECK(load_text(path, "record:\n  allow_rootfs: maybe\n  segment: 1e2\ncameras:\n  - protocol: capture\n"
                          "    enabled: 1\n", &d, &e) < 0 &&
          has_error(&e, "record.allow_rootfs", "true or false") && has_error(&e, "record.segment", "integer") &&
          has_error(&e, "cameras[0].enabled", "true or false") && !d.n_cameras && !d.record.allow_rootfs,
          "wrong types: %d errors", e.total);
    CHECK(load_text(path, "record:\n  segment: 060\n", &d, &e) < 0 && has_error(&e, "record.segment", "integer"),
          "a leading 0 is not guessed at");
    CHECK(load_text(path, "record:\n  segment: 99999999999\n", &d, &e) < 0 &&
          has_error(&e, "record.segment", "integer"), "beyond int");
    CHECK(load_text(path, "record:\n  segment: ~\n", &d, &e) < 0 && has_error(&e, "record.segment", "integer"),
          "null for an integer");
    CHECK(load_text(path, "record:\n  segment: 5\ncameras:\n  - protocol: http\n    host: a/b\n", &d, &e) < 0 &&
          has_error(&e, "record.segment", "range") && has_error(&e, "cameras[0].protocol", "one of") &&
          has_error(&e, "cameras[0].host", "host name") && !d.n_cameras, "bad values");
    CHECK(load_text(path, "record: [1, 2]\ncameras:\n  protocol: capture\n", &d, &e) < 0 &&
          has_error(&e, "record", "object") && has_error(&e, "cameras", "array"), "wrong shapes");
    CHECK(load_text(path, "cameras:\n  - name: x\n", &d, &e) == 0 && d.n_cameras == 1 &&
              !d.cameras[0].addr.protocol[0], "no protocol: an empty slot");
    CHECK(load_text(path, "version: 3\n", &d, &e) < 0 && has_error(&e, "version", "must be 2"), "version");
    CHECK(load_text(path, "version: 1\nrecord:\n  segment: 90\n", &d, &e) == 0 && d.record.segment == 90,
          "version 1: an older file, read");
    CHECK(load_text(path, "api:\n  listen: 1.2.3:80\n", &d, &e) < 0 && has_error(&e, "api.listen", "IPv4"),
          "listen address");
    CHECK(load_text(path, "api:\n  listen: 0.0.0.0:0\n", &d, &e) < 0 && has_error(&e, "api.listen", "port"),
          "listen port");
    CHECK(load_text(path, "record:\n  path: rec\n", &d, &e) < 0 && has_error(&e, "record.path", "absolute"),
          "relative path");
    CHECK(load_text(path, "cameras:\n  - url: capture:0\n    name: \"\\x01\"\n", &d, &e) < 0 &&
          has_error(&e, "cameras[0].name", "control"), "an escape for a control character");

    /* not YAML this reads: the defaults, with the reason */
    CHECK(load_text(path, "record:\n  segment: [60,\n", &d, &e) < 0 && e.n && strstr(e.e[0].msg, "not valid YAML") &&
          strstr(e.e[0].msg, "line 3") && d.record.segment == 60, "syntax error: %s", e.n ? e.e[0].msg : "");
    CHECK(load_text(path, "record:\n  segment: 60\n   keep: 1\n", &d, &e) < 0 && e.n &&
          strstr(e.e[0].msg, "not valid YAML"), "bad indentation: %s", e.n ? e.e[0].msg : "");
    CHECK(load_text(path, "record:\n  segment: 60\n\tkeep: 1\n", &d, &e) < 0 && e.n &&
          strstr(e.e[0].msg, "not valid YAML"), "a tab for indentation: %s", e.n ? e.e[0].msg : "");
    CHECK(load_text(path, "x: &a [1, 2]\nrecord:\n  keep: *a\n", &d, &e) < 0 &&
          has_error(&e, "record.keep", "aliases"), "an alias is refused");
    CHECK(load_text(path, "a: &a [x, x, x, x, x, x, x, x, x]\nb: &b [*a, *a, *a, *a, *a, *a, *a, *a, *a]\n"
                          "c: &c [*b, *b, *b, *b, *b, *b, *b, *b, *b]\n", &d, &e) < 0 && has_error(&e, "b[0]", "aliases"),
          "billion laughs: refused at the first alias");
    CHECK(load_text(path, "x: [[[[[[[[[[1]]]]]]]]]]\n", &d, &e) < 0 && has_error(&e, "x[0][0][0][0][0][0][0]", "deep"),
          "nested too deeply: %s %s", e.n ? e.e[0].path : "", e.n ? e.e[0].msg : "");
    {
        size_t cap = 2 * SCHEMA_YAML_MAX_NODES + 64, n = 0;
        char *big = malloc(cap);
        n += (size_t)snprintf(big + n, cap - n, "x: [");
        for (int i = 0; i < SCHEMA_YAML_MAX_NODES + 1; ++i) n += (size_t)snprintf(big + n, cap - n, "1,");
        snprintf(big + n, cap - n, "1]\n");
        CHECK(load_text(path, big, &d, &e) < 0 && e.n && strstr(e.e[0].msg, "too many"),
              "too many values: %s", e.n ? e.e[0].msg : "");
        free(big);
    }
    CHECK(load_text(path, "record:\n  keep: 1\n  keep: 2\n", &d, &e) < 0 && has_error(&e, "record.keep", "twice"),
          "a key twice");
    CHECK(load_text(path, "record:\n  ? [a]\n  : 1\n", &d, &e) < 0 && has_error(&e, "record", "plain text"),
          "a key that is not text");
    CHECK(load_text(path, "record:\n  path: \"/a\\0b\"\n", &d, &e) < 0 && has_error(&e, "record.path", "NUL"),
          "a NUL character");
    CHECK(load_text(path, "record: {}\n---\nrecord: {}\n", &d, &e) < 0 && e.n && strstr(e.e[0].msg, "one YAML document"),
          "two documents");
    CHECK(load_text(path, "- record\n", &d, &e) < 0 && e.n && strstr(e.e[0].msg, "mapping"), "a list");
    CHECK(load_text(path, "hello\n", &d, &e) < 0 && e.n && strstr(e.e[0].msg, "mapping"), "a word");
    CHECK(load_text(path, "record:\n  path: \"\xff\"\n", &d, &e) < 0 && e.n && strstr(e.e[0].msg, "not valid YAML"),
          "not UTF-8: %s", e.n ? e.e[0].msg : "");

    /* a .json file is still JSON, read and written */
    char jpath[160];
    snprintf(jpath, sizeof jpath, "%s/vigil.json", dir);
    CHECK(config_save_file(jpath, &c, err, sizeof err) == 0, "save JSON: %s", err);
    raw = read_file(jpath);
    CHECK(raw && raw[0] == '{' && strstr(raw, "\"segment\":\t300") && raw[strlen(raw) - 1] == '\n' &&
          raw[strlen(raw) - 2] == '}', "a .json file is written as JSON: %s", raw ? raw : "");
    free(raw);
    memset(&e, 0, sizeof e);
    CHECK(config_load_file(jpath, &d, &e) == 0 && (b = config_text(&d)) && !strcmp(a, b), "JSON round trip");
    free(b);
    CHECK(load_text(jpath, "{\"record\": {\"segment\": 60,}}", &d, &e) < 0 && e.n &&
          strstr(e.e[0].msg, "not valid JSON") && d.record.segment == 60 && !d.n_cameras,
          "bad JSON: %s", e.n ? e.e[0].msg : "");
    CHECK(load_text(jpath, "record:\n  segment: 90\n", &d, &e) < 0 && e.n && strstr(e.e[0].msg, "not valid JSON"),
          "a .json file is not read as YAML");
    /* An earlier version took any bytes: such a file still loads and is
     * saved as JSON, but cannot become YAML. */
    CHECK(load_text(jpath, "{\"cameras\": [{\"url\": \"capture:0\", \"name\": \"Garage \xe9\"}]}", &d, &e) == 0 &&
          !strcmp(d.cameras[0].name, "Garage \xe9"), "a .json file with a Latin-1 name loads");
    CHECK(config_save_file(jpath, &d, err, sizeof err) == 0, "and is saved as JSON: %s", err);
    CHECK(config_check_text(&d, CONFIG_JSON, err, sizeof err) == 0 &&
          config_check_text(&d, CONFIG_YAML, err, sizeof err) < 0 && strstr(err, "cameras[0].name: not valid UTF-8"),
          "not as YAML: %s", err);
    CHECK(config_save_file(path2, &d, err, sizeof err) < 0 && strstr(err, "UTF-8") && access(path2, F_OK) < 0,
          "a YAML save refuses it, writing nothing");
    free(a);

    /* atomic save: a failed save leaves the old file as it was */
    unlink(jpath);
    write_file(path, "old");
    if (geteuid() != 0) {                       /* root writes anywhere */
        chmod(dir, 0500);
        CHECK(config_write_atomic(path, "new", 3, err, sizeof err) < 0 && strstr(err, "cannot create"),
              "save into a read-only directory fails");
        chmod(dir, 0700);
        raw = read_file(path);
        CHECK(raw && !strcmp(raw, "old"), "old file intact after a failed save");
        free(raw);
    }
    CHECK(config_write_atomic(path, "new", 3, err, sizeof err) == 0, "save: %s", err);
    raw = read_file(path);
    CHECK(raw && !strcmp(raw, "new") && count_files(dir) == 1, "replaced");
    free(raw);

    fs_rm_rf(dir);
}

/* Recorder events' switches choose what the recorder looks for, and
 * cameras[].rec_detect follows them (recdet_sync): the derivation, every
 * write's cases, and a file from before the switches chose the kinds. */
static int rule_add(vigil_config_t *c, const char *src, int camera, int enabled)
{
    config_alarm_rule_t *r = &c->alarm_rule[c->n_alarm_rules];
    memset(r, 0, sizeof *r);
    snprintf(r->source, sizeof r->source, "%s", src);
    r->camera = camera;
    r->enabled = enabled;
    r->toast = 1;
    memset(r->day, 0xff, sizeof r->day);
    return c->n_alarm_rules++;
}

static void cam_set(vigil_config_t *c, int n, const char *rate)
{
    config_camera_t *k = &c->cameras[n];
    snprintf(k->addr.protocol, sizeof k->addr.protocol, "rtsp");
    snprintf(k->addr.host, sizeof k->addr.host, "10.0.0.%d", n + 2);
    k->enabled = 1;
    snprintf(k->rec_detect, sizeof k->rec_detect, "%s", rate);
    if (c->n_cameras <= n) c->n_cameras = n + 1;
}

/* A plate camera's main-stream keyframes (recdet.h, recdet_key_*): asked
 * for when a look has a vehicle due, or ahead when one is only just seen,
 * and kept until one is due; one a second at most, a wait given up after
 * RECDET_KEY_WAIT_MS, one never needed dropped and the asks ahead backed
 * off, a failure backed off, the decoder kept a while after a read. */
static void test_recdet_key(void)
{
    recdet_key_t k;
    memset(&k, 0, sizeof k);
    const int DUE = RECDET_WANT_DUE, SOON = RECDET_WANT_SOON;
    CHECK(recdet_key_look(&k, 0, 1000) == RECDET_KEY_NONE && !recdet_key_busy(&k, 1000),
          "key: no vehicle due, nothing asked, nothing kept");
    CHECK(recdet_key_came(&k, 1000) == 0, "key: a keyframe nobody waits for is not taken");
    CHECK(recdet_key_look(&k, DUE, 1000) == RECDET_KEY_ASK && k.waiting && recdet_key_busy(&k, 1000),
          "key: a vehicle due: asked, waiting");
    CHECK(recdet_key_look(&k, DUE, 1250) == RECDET_KEY_NONE && k.asked == 1, "key: waiting, not asked again");
    CHECK(recdet_key_came(&k, 1300) == 1 && !k.waiting && k.held && k.wait_ms == 300,
          "key: the keyframe taken, 300 ms after asking");
    CHECK(recdet_key_take(&k, 1300) == 1 && !k.held && k.read == 1, "key: a vehicle due: read at once");
    CHECK(recdet_key_look(&k, DUE, 1550) == RECDET_KEY_NONE && recdet_key_look(&k, DUE, 2299) == RECDET_KEY_NONE &&
              recdet_key_look(&k, SOON, 2299) == RECDET_KEY_NONE,
          "key: the vehicle stays, but not within a second of the last read, ahead or not");
    CHECK(recdet_key_look(&k, DUE, 2300) == RECDET_KEY_ASK, "key: a second on, the vehicle stays: asked again");
    CHECK(recdet_key_tick(&k, 2300 + RECDET_KEY_WAIT_MS - 1) == RECDET_KEY_NONE && k.waiting, "key: still waiting");
    CHECK(recdet_key_busy(&k, 2300 + RECDET_KEY_WAIT_MS - 1), "key: the decoder kept while one is waited for");
    CHECK(recdet_key_tick(&k, 2300 + RECDET_KEY_WAIT_MS) == RECDET_KEY_GIVEN_UP && !k.waiting && k.missed == 1,
          "key: none came in %d ms: given up", RECDET_KEY_WAIT_MS);
    CHECK(recdet_key_came(&k, 2300 + RECDET_KEY_WAIT_MS + 10) == 0, "key: one after the wait ended is not taken");
    {
        recdet_key_t l;
        memset(&l, 0, sizeof l);
        recdet_key_look(&l, DUE, 1000);
        CHECK(recdet_key_came(&l, 1000 + RECDET_KEY_WAIT_MS) == 0 && !l.waiting && l.missed == 1,
              "key: one that comes after the wait's end, before its tick: missed, not taken");
    }
    long long t = 2300 + RECDET_KEY_WAIT_MS + 20;
    CHECK(recdet_key_look(&k, DUE, t) == RECDET_KEY_ASK, "key: a miss: the next look with a vehicle due waits again");
    CHECK(recdet_key_came(&k, t + 40) == 1 && recdet_key_take(&k, t + 40) == 1, "key: read");
    CHECK(recdet_key_busy(&k, t + 40 + RECDET_KEY_KEEP_MS - 1) && !recdet_key_busy(&k, t + 40 + RECDET_KEY_KEEP_MS),
          "key: the decoder kept %d ms after the last read, then given back", RECDET_KEY_KEEP_MS);
    recdet_key_failed(&k, t + 50);
    CHECK(k.read == 1 && !recdet_key_busy(&k, t + 50),
          "key: the one taken not read: not counted, the decoder not kept for it");
    CHECK(recdet_key_look(&k, DUE, t + 50 + RECDET_KEY_RETRY_MS - 1) == RECDET_KEY_NONE &&
              recdet_key_look(&k, DUE, t + 50 + RECDET_KEY_RETRY_MS) == RECDET_KEY_ASK,
          "key: not read (no decoder): asked again %d s on", RECDET_KEY_RETRY_MS / 1000);
    CHECK(k.asked == 4 && k.came == 2 && k.read == 1 && k.missed == 1 && k.wait_ms / k.came == 170,
          "key: counted: %u asked, %u taken, %u read, %u missed, %llu ms waited", k.asked, k.came, k.read, k.missed,
          k.wait_ms);

    /* Ahead: a car only just seen asks; its keyframe is kept, not read,
     * until the look that has the car due, and then read at once. */
    memset(&k, 0, sizeof k);
    CHECK(recdet_key_look(&k, SOON, 1000) == RECDET_KEY_ASK, "key ahead: a new car: asked for at once");
    CHECK(recdet_key_came(&k, 1200) == 1 && recdet_key_take(&k, 1200) == 0 && k.held && recdet_key_busy(&k, 1200),
          "key ahead: taken, kept, not read: no vehicle due yet");
    CHECK(recdet_key_look(&k, SOON, 1250) == RECDET_KEY_NONE && k.asked == 1, "key ahead: one in hand: not asked again");
    CHECK(recdet_key_look(&k, DUE, 1500) == RECDET_KEY_NONE && recdet_key_take(&k, 1500) == 1 && k.read == 1,
          "key ahead: the look that has the car due reads the one in hand, nothing asked");
    CHECK(recdet_key_look(&k, SOON, 2499) == RECDET_KEY_NONE && recdet_key_look(&k, SOON, 2500) == RECDET_KEY_ASK,
          "key ahead: a second after a read at the least");
    CHECK(recdet_key_came(&k, 2700) == 1 && recdet_key_tick(&k, 2700 + RECDET_KEY_HOLD_MS - 1) == RECDET_KEY_NONE,
          "key ahead: kept while a car may still come due");
    CHECK(recdet_key_tick(&k, 2700 + RECDET_KEY_HOLD_MS) == RECDET_KEY_DROP && !k.held && k.unused == 1 &&
              !recdet_key_take(&k, 2700 + RECDET_KEY_HOLD_MS),
          "key ahead: none came due in %d ms: dropped unread", RECDET_KEY_HOLD_MS);
    t = 2700 + RECDET_KEY_HOLD_MS;
    CHECK(recdet_key_look(&k, SOON, t + RECDET_KEY_SOON_BACKOFF_MS - 1) == RECDET_KEY_NONE,
          "key ahead: after one unread, no ask ahead for %d s", RECDET_KEY_SOON_BACKOFF_MS / 1000);
    CHECK(recdet_key_look(&k, DUE, t + 10) == RECDET_KEY_ASK, "key ahead: a car due is still asked for meanwhile");
    CHECK(recdet_key_came(&k, t + 200) == 1 && recdet_key_take(&k, t + 200) == 1,
          "key ahead: and read as it comes, the look that asked having had it due");
    /* one asked for a car due that left before it came: dropped, but the
     * asks ahead are not held back for it (past the last one's) */
    t += RECDET_KEY_SOON_BACKOFF_MS;
    unsigned unused = k.unused;
    CHECK(recdet_key_look(&k, DUE, t) == RECDET_KEY_ASK && recdet_key_came(&k, t + 100) == 1, "key: asked, came");
    CHECK(recdet_key_look(&k, 0, t + 150) == RECDET_KEY_NONE && recdet_key_take(&k, t + 150) == 0,
          "key: the car gone: not read");
    CHECK(recdet_key_tick(&k, t + 100 + RECDET_KEY_HOLD_MS) == RECDET_KEY_DROP && k.unused == unused,
          "key: dropped unread, not counted as asked for ahead");
    CHECK(recdet_key_look(&k, SOON, t + 100 + RECDET_KEY_HOLD_MS) == RECDET_KEY_ASK,
          "key: a car due that left holds no ask ahead back");
    recdet_key_failed(&k, t + 300);
    CHECK(!recdet_key_busy(&k, t + 300 + RECDET_KEY_KEEP_MS) && !k.held && !k.waiting,
          "key ahead: a failure drops what is in hand");

    /* A parked car's re-check: no keyframe asked for, the camera's own next
     * one taken; two minutes of it ask the camera nothing. */
    {
        const int QUIET = RECDET_WANT_DUE_QUIET;
        recdet_key_t q;
        memset(&q, 0, sizeof q);
        long long now = 100000;
        int asks = 0, reads = 0;
        for (; now < 100000 + 120000; now += 250) {
            int r = recdet_key_look(&q, QUIET, now);
            asks += r == RECDET_KEY_ASK;
            /* the camera's own keyframe every 2 s */
            if (now % 2000 == 0 && recdet_key_came(&q, now) && recdet_key_take(&q, now)) ++reads;
            recdet_key_tick(&q, now);
        }
        CHECK(asks == 0 && q.asked == 0 && reads >= 55 && q.quiet_waits >= 55,
              "key quiet: a parked car's re-checks asked nothing in 2 min, read %d of the camera's own (%u waits)", reads,
              q.quiet_waits);
        memset(&q, 0, sizeof q);
        CHECK(recdet_key_look(&q, QUIET, now) == RECDET_KEY_WAIT && q.waiting && q.quiet && !recdet_key_busy(&q, now),
              "key quiet: waiting on the camera's own, the decoder not held for it");
        CHECK(recdet_key_tick(&q, now + RECDET_KEY_WAIT_MS) == RECDET_KEY_NONE && q.waiting,
              "key quiet: waited longer than an ask's %d ms (a GOP)", RECDET_KEY_WAIT_MS);
        CHECK(recdet_key_look(&q, DUE, now + 500) == RECDET_KEY_ASK && !q.quiet && q.asked == 1,
              "key quiet: a vehicle that moves comes due: asked for at once");
        CHECK(recdet_key_came(&q, now + 700) == 1 && recdet_key_take(&q, now + 700) == 1, "key quiet: read");
        memset(&q, 0, sizeof q);
        CHECK(recdet_key_look(&q, QUIET, 1000) == RECDET_KEY_WAIT &&
                  recdet_key_tick(&q, 1000 + RECDET_KEY_QUIET_WAIT_MS) == RECDET_KEY_GIVEN_UP && q.missed == 1,
              "key quiet: a camera whose GOP is longer than %d s: given up", RECDET_KEY_QUIET_WAIT_MS / 1000);
        CHECK(recdet_key_look(&q, SOON, 1000 + RECDET_KEY_QUIET_WAIT_MS) == RECDET_KEY_ASK,
              "key quiet: a new car asks at once");
        memset(&q, 0, sizeof q);
        q.soon_ms = 50000;
        CHECK(recdet_key_look(&q, QUIET, 1000) == RECDET_KEY_WAIT && recdet_key_look(&q, SOON, 1250) == RECDET_KEY_NONE &&
                  q.quiet && q.asked == 0,
              "key quiet: a box only just seen while asks ahead are backed off does not turn a quiet wait into an ask");
    }
}

static void test_recdet_sync(void)
{
    enum { H = CH_EV_HUMAN, V = CH_EV_VEHICLE, A = CH_EV_ANIMAL };
    vigil_config_t *two = calloc(2, sizeof *two);
    if (!two) return;
    vigil_config_t *o = &two[0], *c = &two[1];
    config_defaults(c);
    for (int i = 0; i < 3; ++i) cam_set(c, i, "off");
    char note[400];

    /* the kinds: the rule in force, the camera's own before every camera's */
    CHECK(recdet_kinds(c, 0) == 0, "no rules: nothing looked for");
    rule_add(c, "rec_human", 0, 1);
    int v1 = rule_add(c, "rec_vehicle", 3, 1);
    rule_add(c, "rec_human", 3, 0);
    rule_add(c, "human", 2, 1);                 /* a camera's own event: not the recorder's */
    CHECK(recdet_kinds(c, 0) == H && recdet_kinds(c, 1) == H && recdet_kinds(c, 2) == V,
          "kinds from the rules in force: %x %x %x", recdet_kinds(c, 0), recdet_kinds(c, 1), recdet_kinds(c, 2));

    /* a file loaded (old NULL): CAM1 and CAM2 have Person on (every
     * camera's) but did not look: their kinds go off, they keep not
     * looking; CAM3 looks for vehicles, at normal */
    snprintf(c->cameras[2].rec_detect, sizeof c->cameras[2].rec_detect, "high");
    CHECK(recdet_sync(NULL, c, note, sizeof note) == 2 && recdet_kinds(c, 0) == 0 && recdet_kinds(c, 1) == 0 &&
              recdet_kinds(c, 2) == V && !strcmp(c->cameras[0].rec_detect, "off") &&
              !strcmp(c->cameras[2].rec_detect, "high") && strstr(note, "CAM1"),
          "loaded: switches on where nothing looked go off (%s)", note);
    CHECK(recdet_sync(NULL, c, note, sizeof note) == 0, "in step: nothing more to do (%s)", note);
    vigil_config_t fresh = *c;

    /* a write switching Person on for CAM1: it looks, at normal */
    *o = *c;
    int i0 = -1;
    for (int i = 0; i < c->n_alarm_rules; ++i)
        if (c->alarm_rule[i].camera == 1 && !strcmp(c->alarm_rule[i].source, "rec_human")) i0 = i;
    CHECK(i0 >= 0, "CAM1's own person rule, off");
    if (i0 >= 0) c->alarm_rule[i0].enabled = 1;
    CHECK(recdet_sync(o, c, note, sizeof note) == 1 && !strcmp(c->cameras[0].rec_detect, "normal") &&
              recdet_kinds(c, 0) == H, "Person on: CAM1 looks, normal (%s)", c->cameras[0].rec_detect);

    /* its rate chosen stays when another kind goes on or off */
    snprintf(c->cameras[0].rec_detect, sizeof c->cameras[0].rec_detect, "low");
    *o = *c;
    rule_add(c, "rec_animal", 1, 1);
    CHECK(recdet_sync(o, c, note, sizeof note) == 0 && !strcmp(c->cameras[0].rec_detect, "low") &&
              recdet_kinds(c, 0) == (H | A), "another kind: the rate stays low");

    /* the last kind off: not looked at */
    *o = *c;
    for (int i = 0; i < c->n_alarm_rules; ++i)
        if (c->alarm_rule[i].camera == 1) c->alarm_rule[i].enabled = 0;
    CHECK(recdet_sync(o, c, note, sizeof note) == 1 && !strcmp(c->cameras[0].rec_detect, "off"),
          "every kind off: CAM1 off (%s)", c->cameras[0].rec_detect);

    /* looking set to off with its kinds on: they go off */
    *o = *c;
    snprintf(c->cameras[2].rec_detect, sizeof c->cameras[2].rec_detect, "off");
    CHECK(recdet_sync(o, c, note, sizeof note) == 1 && recdet_kinds(c, 2) == 0 && !c->alarm_rule[v1].enabled &&
              !strcmp(c->cameras[2].rec_detect, "off"), "CAM3 off: its vehicle switch off");

    /* a rate written for a camera with no kind on: all three. CAM2's own
     * Person rule is off and puts a message on screen: a rate (the
     * cameras' to write) does not arm it, nor the other kinds alone (one
     * kind on would make recdet look for it only); recdet looks for all
     * three by itself (none on) */
    *o = *c;
    int n0 = c->n_alarm_rules, own2 = -1;
    for (int i = 0; i < c->n_alarm_rules; ++i)
        if (c->alarm_rule[i].camera == 2 && !strcmp(c->alarm_rule[i].source, "rec_human")) own2 = i;
    CHECK(own2 >= 0 && !c->alarm_rule[own2].enabled && c->alarm_rule[own2].toast, "CAM2's own Person rule: off, with a message");
    snprintf(c->cameras[1].rec_detect, sizeof c->cameras[1].rec_detect, "high");
    CHECK(recdet_sync(o, c, note, sizeof note) == 0 && recdet_kinds(c, 1) == 0 && c->n_alarm_rules == n0 &&
              own2 >= 0 && !c->alarm_rule[own2].enabled && !strcmp(c->cameras[1].rec_detect, "high") &&
              strstr(note, "stay off"),
          "CAM2 set to high: its rule with actions stays off, no kind on alone (%s)", note);
    /* the same rule without actions: switched on with the rest, rules of
     * its own that only list the events (none was there before) */
    if (own2 >= 0) c->alarm_rule[own2].toast = 0;
    *o = *c;
    snprintf(c->cameras[1].rec_detect, sizeof c->cameras[1].rec_detect, "off");
    *o = *c;
    snprintf(c->cameras[1].rec_detect, sizeof c->cameras[1].rec_detect, "high");
    CHECK(recdet_sync(o, c, note, sizeof note) == 1 && recdet_kinds(c, 1) == (H | V | A) &&
              !strcmp(c->cameras[1].rec_detect, "high"), "CAM2 set to high: looks for all three (%s)", note);
    /* "With motion" from before the motion gate: normal, written so */
    *o = *c;
    snprintf(c->cameras[1].rec_detect, sizeof c->cameras[1].rec_detect, "motion");
    CHECK(recdet_rate_of("motion") == RECDET_NORMAL && recdet_sync(o, c, note, sizeof note) == 1 &&
              !strcmp(c->cameras[1].rec_detect, "normal") && recdet_kinds(c, 1) == (H | V | A) && strstr(note, "normal"),
          "an older \"motion\": normal, its kinds as they were (%s)", note);
    snprintf(c->cameras[1].rec_detect, sizeof c->cameras[1].rec_detect, "high");
    int quiet = 1;
    for (int i = n0; i < c->n_alarm_rules; ++i)
        if (c->alarm_rule[i].camera != 2 || c->alarm_rule[i].toast) quiet = 0;
    CHECK(c->n_alarm_rules > n0 && quiet, "made for CAM2, from every camera's or quiet ones");

    /* CAM1's and CAM2's own Person rules (off) dropped: every camera's
     * (on) is theirs again, and they look; CAM3's own stays off. */
    *c = fresh;
    *o = *c;
    for (int i = 0; i < c->n_alarm_rules; ++i)
        if ((c->alarm_rule[i].camera == 1 || c->alarm_rule[i].camera == 2) &&
            !strcmp(c->alarm_rule[i].source, "rec_human")) {
            --c->n_alarm_rules;
            memmove(&c->alarm_rule[i], &c->alarm_rule[i + 1], sizeof c->alarm_rule[0] * (size_t)(c->n_alarm_rules - i));
            --i;
        }
    CHECK(recdet_sync(o, c, note, sizeof note) == 2 && !strcmp(c->cameras[0].rec_detect, "normal") &&
              !strcmp(c->cameras[1].rec_detect, "normal") && recdet_kinds(c, 2) == V,
          "every camera's Person: CAM1, CAM2 look (%s)", note);

    /* a file from before the switches: CAM1 looked with no rule at all,
     * CAM2 not. CAM1 keeps looking for all three. */
    config_defaults(c);
    cam_set(c, 0, "normal");
    cam_set(c, 1, "off");
    CHECK(recdet_sync(NULL, c, note, sizeof note) == 1 && recdet_kinds(c, 0) == (H | V | A) &&
              recdet_kinds(c, 1) == 0 && !strcmp(c->cameras[0].rec_detect, "normal"),
          "an older file: CAM1 looks for all three as before (%s)", note);
    /* full of rules: left as it is (recdet looks for all three) */
    config_defaults(c);
    cam_set(c, 0, "normal");
    while (c->n_alarm_rules < ALARM_RULES_MAX) rule_add(c, "motion", c->n_alarm_rules % 8 + 1, 1);
    CHECK(recdet_sync(NULL, c, note, sizeof note) == 0 && !strcmp(c->cameras[0].rec_detect, "normal") &&
              strstr(note, "no room"), "no room for the rules: still normal (%s)", note);
    /* room for one of the three: none made (Person alone would leave
     * vehicles and animals unlooked for) */
    config_defaults(c);
    cam_set(c, 0, "normal");
    while (c->n_alarm_rules < ALARM_RULES_MAX - 1) rule_add(c, "motion", c->n_alarm_rules % 8 + 1, 1);
    CHECK(recdet_sync(NULL, c, note, sizeof note) == 0 && recdet_kinds(c, 0) == 0 &&
              c->n_alarm_rules == ALARM_RULES_MAX - 1 && strstr(note, "no room"),
          "room for one rule of three: none made, all three looked for (%x %s)", recdet_kinds(c, 0), note);
    /* full, every camera's Person on: CAM1 set to off stays off (its own
     * rule cannot be made), and stays so on the next write */
    config_defaults(c);
    cam_set(c, 0, "normal");
    rule_add(c, "rec_human", 0, 1);
    while (c->n_alarm_rules < ALARM_RULES_MAX) rule_add(c, "motion", c->n_alarm_rules % 8 + 1, 1);
    *o = *c;
    snprintf(c->cameras[0].rec_detect, sizeof c->cameras[0].rec_detect, "off");
    CHECK(recdet_sync(o, c, note, sizeof note) == 0 && !strcmp(c->cameras[0].rec_detect, "off") && strstr(note, "no room"),
          "full: CAM1 set to off is not looked at (%s, %s)", c->cameras[0].rec_detect, note);
    *o = *c;
    CHECK(recdet_sync(o, c, note, sizeof note) == 0 && !strcmp(c->cameras[0].rec_detect, "off"),
          "full: and stays off on the next write (%s)", c->cameras[0].rec_detect);
    /* a file whose every-camera Person rule is off and mails: a camera
     * that looked keeps looking, through a quiet rule of its own; the
     * mailing rule stays off */
    config_defaults(c);
    cam_set(c, 0, "normal");
    int rm = rule_add(c, "rec_human", 0, 0);
    c->alarm_rule[rm].mail = 1;
    CHECK(recdet_sync(NULL, c, note, sizeof note) == 1 && recdet_kinds(c, 0) == (H | V | A) &&
              !c->alarm_rule[rm].enabled, "loaded: the every-camera rule that mails stays off (%s)", note);
    int armed = 0;
    for (int i = 0; i < c->n_alarm_rules; ++i)
        if (c->alarm_rule[i].enabled && (c->alarm_rule[i].mail || c->alarm_rule[i].toast)) armed = 1;
    CHECK(!armed, "loaded: the rules switched on do nothing but list the events");

    /* Face, a kind like the others: switched on alone, the camera looks
     * (the person stage runs for it); its last switch off stops it; a rate
     * written with none on switches the first three on, not Face */
    config_defaults(c);
    for (int i = 0; i < 3; ++i) cam_set(c, i, "off");
    *o = *c;
    rule_add(c, "rec_face", 2, 1);
    CHECK(recdet_sync(o, c, note, sizeof note) == 1 && recdet_kinds(c, 1) == CH_EV_FACE &&
              !strcmp(c->cameras[1].rec_detect, "normal"), "Face on alone: CAM2 looks, normal (%s)", note);
    *o = *c;
    for (int i = 0; i < c->n_alarm_rules; ++i)
        if (!strcmp(c->alarm_rule[i].source, "rec_face")) c->alarm_rule[i].enabled = 0;
    CHECK(recdet_sync(o, c, note, sizeof note) == 1 && !strcmp(c->cameras[1].rec_detect, "off"),
          "Face, its last kind, off: CAM2 does not look");
    *o = *c;
    cam_set(c, 2, "low");
    CHECK(recdet_sync(o, c, note, sizeof note) == 1 && recdet_kinds(c, 2) == (H | V | A),
          "a rate alone: person, vehicle and animal, not Face (%x)", recdet_kinds(c, 2));
    CHECK(recdet_face_min_score("low") > recdet_face_min_score("normal") &&
              recdet_face_min_score("normal") > recdet_face_min_score("high") && recdet_face_min_score(NULL) == 60,
          "a face's thresholds, the face network's own");

    /* a kind's classes left out (cameras[].rec_ignore): the model's names */
    unsigned m = recdet_ignore_mask("bus,truck");
    char txt[64];
    recdet_ignore_text(m, txt, sizeof txt);
    CHECK(m == (1u << yolo_class_of("bus") | 1u << yolo_class_of("truck")) && !strcmp(txt, "bus,truck"),
          "classes left out: a bit per class of the table (%s)", txt);
    CHECK(recdet_class_reported(m, "car") && !recdet_class_reported(m, "truck") && recdet_class_reported(m, "person") &&
              recdet_class_reported(m, "plate") && recdet_class_reported(0, "truck"),
          "a truck left out, a car, a person and what the table lacks reported");
    char msg[160];
    CHECK(recdet_ignore_check("", msg, sizeof msg) == 0 && recdet_ignore_check("bicycle,cat", msg, sizeof msg) == 0,
          "empty, or classes of the vehicle and the animal: valid");
    CHECK(recdet_ignore_check("person", msg, sizeof msg) < 0 && strstr(msg, "(bicycle, car, motorcycle, bus, truck, cat, dog)"),
          "a person is no class to leave out: its kind's switch is (%s)", msg);
    CHECK(recdet_ignore_check("horse", msg, sizeof msg) < 0, "a class the network lacks refused");
    CHECK(recdet_ignore_check("cat,dog", msg, sizeof msg) < 0 && strstr(msg, "switch the kind off"),
          "every class of a kind refused (%s)", msg);
    schema_errors_t ve = { 0 };
    config_defaults(c);
    cam_set(c, 0, "off");
    snprintf(c->cameras[0].rec_ignore, sizeof c->cameras[0].rec_ignore, "car,motorcycle,bicycle,bus,truck");
    CHECK(schema_validate(&config_schema, c, &ve) < 0 && has_error(&ve, "cameras[0].rec_ignore", "every class"),
          "the setting checked: %s", ve.n ? ve.e[0].msg : "");

    /* the store: an older file migrated on loading and rewritten; a
     * section write keeps rec_detect in step */
    char dir[] = "/tmp/vigil-recdet-XXXXXX", path[128];
    if (mkdtemp(dir)) {
        snprintf(path, sizeof path, "%s/vigil.yaml", dir);
        write_file(path, "cameras:\n  - protocol: rtsp\n    host: 10.0.0.2\n    rec_detect: high\n"
                         "  - protocol: rtsp\n    host: 10.0.0.3\n");
        CHECK(config_init(path) == 0, "older file loaded");
        config_get(c);
        CHECK(recdet_kinds(c, 0) == (H | V | A) && !strcmp(c->cameras[0].rec_detect, "high") &&
                  recdet_kinds(c, 1) == 0, "loaded: CAM1 looks for all three, high");
        char *raw = read_file(path);
        CHECK(raw && strstr(raw, "rec_animal"), "the file rewritten with CAM1's rules");
        free(raw);
        schema_errors_t e = { 0 };
        static const char rules[] = "[{\"source\":\"rec_vehicle\",\"camera\":2}]";
        CHECK(config_put_json("alarm_rules", rules, strlen(rules), &e) == CONFIG_OK, "put rules: %s",
              e.n ? e.e[0].msg : "");
        config_get(c);
        CHECK(!strcmp(c->cameras[0].rec_detect, "off") && !strcmp(c->cameras[1].rec_detect, "normal") &&
                  recdet_kinds(c, 1) == V, "rules written: CAM1 off with no kind, CAM2 normal for vehicles (%s, %s)",
              c->cameras[0].rec_detect, c->cameras[1].rec_detect);
        fs_rm_rf(dir);
    }
    free(two);
}


static void test_config_store(void)
{
    char dir[] = "/tmp/vigil-cfg-XXXXXX", path[128], bad[140];
    if (!mkdtemp(dir)) return;
    snprintf(path, sizeof path, "%s/vigil.yaml", dir);
    snprintf(bad, sizeof bad, "%s.bad", path);
    char longp[400];
    memset(longp, 'a', sizeof longp - 1);
    longp[0] = '/';
    longp[sizeof longp - 1] = 0;
    CHECK(config_init(longp) == -2, "a path too long to keep is refused, not shortened");

    write_file(path, "record:\n  segment: 1\n");                   /* invalid: defaults */
    CHECK(config_init(path) < 0, "invalid file reported");

    /* The invalid file is not saved over unless a copy of it is kept. */
    char inbad[160];
    mkdir(bad, 0700);
    snprintf(inbad, sizeof inbad, "%s/x", bad);
    write_file(inbad, "x");
    schema_errors_t eb = { 0 };
    CHECK(config_put_json("record", "{}", 2, &eb) == CONFIG_EIO && eb.n && strstr(eb.e[0].msg, "not saving"),
          "no copy, no save: %s", eb.n ? eb.e[0].msg : "");
    char *still = read_file(path);
    CHECK(still && !strcmp(still, "record:\n  segment: 1\n"), "the invalid file is still there");
    free(still);
    unlink(inbad);
    rmdir(bad);
    vigil_config_t c;
    unsigned g0 = config_get(&c);
    CHECK(c.record.segment == 60, "defaults in force");
    /* config_ref: the store's own copy, unchanged while held */
    unsigned rg0 = 0;
    const vigil_config_t *held = config_ref(&rg0);
    int n0 = c.n_cameras;
    CHECK(held && rg0 == g0 && held->n_cameras == n0, "config_ref: the settings in force");

    schema_errors_t e = { 0 };
    /* The cameras as URLs, as API clients sent them before (deprecated):
     * taken, as fields. */
    static const char cams[] = "[{\"url\":\"rtsp://admin:s3cret@10.0.0.2/live\",\"name\":\"Gate\"},"
                               "{\"url\":\"netip://admin:@10.0.0.3/\",\"enabled\":false}]";
    CHECK(config_put_json("cameras", cams, strlen(cams), &e) == CONFIG_OK, "put cameras: %s",
          e.n ? e.e[0].msg : "");
    unsigned g1 = config_get(&c), rg1 = 0;
    const vigil_config_t *now = config_ref(&rg1);
    CHECK(held && held->n_cameras == n0 && n0 != 2 && now && now != held && rg1 == g1 && now->n_cameras == 2,
          "config_ref: the one held kept, a new one in force");
    config_unref(held);
    config_unref(now);
    config_unref(NULL);
    /* No memory for the readers' new copy while one is held: nothing
     * saved, nothing changed (the file and what runs never differ). */
    {
        unsigned rgh = 0;
        const vigil_config_t *h = config_ref(&rgh);
        char *before = read_file(path);
        config_set_alloc_for_tests(no_alloc);
        schema_errors_t ea = { 0 };
        config_rc_t rc = config_put_json("cameras", "[]", 2, &ea);
        config_set_alloc_for_tests(NULL);
        char *after = read_file(path);
        vigil_config_t ca;
        unsigned ga = config_get(&ca);
        CHECK(rc == CONFIG_EIO && before && after && !strcmp(before, after) && ga == rgh && ca.n_cameras == 2,
              "no memory for the copy: not saved, not changed (%d, gen %u of %u, %d cameras)", rc, ga, rgh,
              ca.n_cameras);
        free(before);
        free(after);
        config_unref(h);
    }
    CHECK(g1 == g0 + 1 && c.n_cameras == 2 && c.cameras[0].enabled && !c.cameras[1].enabled &&
          !strcmp(cam_s(&c.cameras[0].addr), "rtsp://admin:s3cret@10.0.0.2/live") &&
          !strcmp(cam_s(&c.cameras[1].addr), "netip://admin@10.0.0.3/?ch=0&stream=main"), "stored");
    struct stat st;
    CHECK(stat(bad, &st) == 0, "the invalid file is kept as .bad");
    char *raw = read_file(path);
    CHECK(raw && !strstr(raw, "s3cret") && strstr(raw, "\n    password: \"enc:v1:") && !strstr(raw, "\n  - url:") &&
              strstr(raw, "\n    name: Gate\n") &&
              !strstr(raw, "# Segment length"), "saved to the file, as YAML, the password sealed");
    free(raw);
    char *kept = read_file(bad);
    CHECK(kept && !strcmp(kept, "record:\n  segment: 1\n"), "the .bad copy is the file as it was");
    free(kept);
    /* Not UTF-8: it could be saved, but not read back from YAML. */
    static const char latin1[] = "[{\"protocol\":\"capture\",\"name\":\"Garage \xe9\"}]";
    memset(&e, 0, sizeof e);
    CHECK(config_put_json("cameras", latin1, strlen(latin1), &e) == CONFIG_EINVAL &&
          has_error(&e, "cameras[0].name", "UTF-8"), "a name that is not UTF-8 is refused");

    /* redacted out, "***" in = keep; cameras may be reordered */
    char *out = config_get_json("cameras", 1);
    CHECK(out && strstr(out, "\"password\":\t\"***\"") && strstr(out, "\"host\":\t\"10.0.0.2\"") &&
              !strstr(out, "s3cret") && !strstr(out, "\"url\""), "redacted: %s", out ? out : "");
    free(out);
    out = config_get_json(NULL, 1);
    CHECK(out && !strstr(out, "s3cret") && strstr(out, "\"record\""), "whole document redacted");
    free(out);
    /* Any password, as a field: stored as it is, redacted whole. */
    static const char odd[] = "[{\"protocol\":\"rtsp\",\"host\":\"10.0.0.4\",\"user\":\"ad\\\"min\","
                              "\"password\":\"p@ss:w/o?r#d \\\"x\\\" \\\\y %41 z\",\"path\":\"/live\"}]";
    memset(&e, 0, sizeof e);
    CHECK(config_put_json("cameras", odd, strlen(odd), &e) == CONFIG_OK, "any password: %s", e.n ? e.e[0].msg : "");
    config_get(&c);
    CHECK(!strcmp(c.cameras[0].addr.password, "p@ss:w/o?r#d \"x\" \\y %41 z") &&
              !strcmp(c.cameras[0].addr.user, "ad\"min"), "kept as sent: %s", c.cameras[0].addr.password);
    out = config_get_json(NULL, 1);
    CHECK(out && !strstr(out, "p@ss") && !strstr(out, "o?r#d") && strstr(out, "\"password\":\t\"***\""),
          "redacted whole: %s", out ? out : "");
    free(out);
    raw = read_file(path);
    CHECK(raw && !strstr(raw, "p@ss") && !strstr(raw, "%41"), "sealed in the file");
    free(raw);
    memset(&e, 0, sizeof e);
    CHECK(config_put_json("cameras", cams, strlen(cams), &e) == CONFIG_OK, "put cameras again");
    static const char back[] = "[{\"url\":\"netip://admin:@10.0.0.3/\"},"
                               "{\"url\":\"rtsp://admin:***@10.0.0.2/live\",\"name\":\"Gate 2\"}]";
    memset(&e, 0, sizeof e);
    CHECK(config_put_json("cameras", back, strlen(back), &e) == CONFIG_OK, "put redacted back");
    config_get(&c);
    CHECK(!strcmp(cam_s(&c.cameras[1].addr), "rtsp://admin:s3cret@10.0.0.2/live") &&
              !strcmp(c.cameras[1].name, "Gate 2"), "*** kept the stored password: %s", cam_s(&c.cameras[1].addr));
    static const char wrong[] = "[{\"protocol\":\"\"},{\"protocol\":\"\"},{\"url\":\"rtsp://admin:***@10.0.0.9/live\"}]";
    memset(&e, 0, sizeof e);
    CHECK(config_put_json("cameras", wrong, strlen(wrong), &e) == CONFIG_EINVAL &&
          has_error(&e, "cameras[2].password", "does not match"), "*** for an unknown camera on a new channel");
    static const char badurl[] = "[{\"url\":\"http://x/\"},{\"url\":\"rtsp://u:p/w@h/x\"}]";
    memset(&e, 0, sizeof e);
    CHECK(config_put_json("cameras", badurl, strlen(badurl), &e) == CONFIG_EINVAL &&
              has_error(&e, "cameras[0].url", "not a camera URL") && has_error(&e, "cameras[1].url", "not a port"),
          "a deprecated url the API cannot read: refused, not kept (%s)", e.n ? e.e[0].msg : "");
    /* The fields: "***" is the stored camera's (same protocol, host, port,
     * user), reordered or not. */
    static const char fields[] = "[{\"protocol\":\"rtsp\",\"host\":\"10.0.0.2\",\"user\":\"admin\","
                                 "\"password\":\"***\",\"path\":\"/live2\",\"name\":\"Gate 3\"}]";
    memset(&e, 0, sizeof e);
    CHECK(config_put_json("cameras", fields, strlen(fields), &e) == CONFIG_OK, "fields with ***: %s",
          e.n ? e.e[0].msg : "");
    config_get(&c);
    CHECK(c.n_cameras == 1 && !strcmp(cam_s(&c.cameras[0].addr), "rtsp://admin:s3cret@10.0.0.2/live2"),
          "*** of the same camera: %s", cam_s(&c.cameras[0].addr));
    /* The channel's camera edited: "***" keeps its password whatever
     * changed (address, port, protocol, user); a camera moved keeps its
     * own, and the one taking its place gets none; "" clears it. */
#define PW_PUT(json) (memset(&e, 0, sizeof e), config_put_json("cameras", json, strlen(json), &e))
    CHECK(PW_PUT("[{\"protocol\":\"rtsp\",\"host\":\"10.0.0.2\",\"user\":\"admin\",\"password\":\"pwA\",\"path\":\"/a\"},"
                 "{\"protocol\":\"netip\",\"host\":\"10.0.0.3\",\"user\":\"admin\",\"password\":\"pwB\"},"
                 "{\"protocol\":\"rtsp\",\"host\":\"10.0.0.5\",\"user\":\"admin\",\"password\":\"pwC\",\"path\":\"/c\"}]") ==
              CONFIG_OK,
          "three cameras: %s", e.n ? e.e[0].msg : "");
    CHECK(PW_PUT("[{\"protocol\":\"rtsp\",\"host\":\"10.0.0.12\",\"port\":8554,\"user\":\"admin\",\"password\":\"***\","
                 "\"path\":\"/a2\",\"name\":\"Moved\"},"
                 "{\"protocol\":\"netip\",\"host\":\"10.0.0.3\",\"user\":\"admim\",\"password\":\"***\"},"
                 "{\"protocol\":\"netip\",\"host\":\"10.0.0.5\",\"user\":\"admin\",\"password\":\"***\"}]") == CONFIG_OK,
          "a new address, user, protocol with ***: %s", e.n ? e.e[0].msg : "");
    config_get(&c);
    CHECK(!strcmp(c.cameras[0].addr.password, "pwA") && !strcmp(c.cameras[0].addr.host, "10.0.0.12") &&
              !strcmp(c.cameras[1].addr.password, "pwB") && !strcmp(c.cameras[1].addr.user, "admim") &&
              !strcmp(c.cameras[2].addr.password, "pwC") && !strcmp(c.cameras[2].addr.protocol, "netip"),
          "each channel's camera kept its password: %s %s %s", cam_s(&c.cameras[0].addr), cam_s(&c.cameras[1].addr),
          cam_s(&c.cameras[2].addr));
    /* Reordered: the passwords follow the cameras, not the channels. */
    CHECK(PW_PUT("[{\"protocol\":\"netip\",\"host\":\"10.0.0.3\",\"user\":\"admim\",\"password\":\"***\"},"
                 "{\"protocol\":\"rtsp\",\"host\":\"10.0.0.12\",\"port\":8554,\"user\":\"admin\",\"password\":\"***\","
                 "\"path\":\"/a2\"},"
                 "{\"protocol\":\"netip\",\"host\":\"10.0.0.5\",\"user\":\"admin\",\"password\":\"***\"}]") == CONFIG_OK,
          "swapped: %s", e.n ? e.e[0].msg : "");
    config_get(&c);
    CHECK(!strcmp(c.cameras[0].addr.password, "pwB") && !strcmp(c.cameras[1].addr.password, "pwA") &&
              !strcmp(c.cameras[2].addr.password, "pwC"),
          "swapped, the passwords with them: %s %s", cam_s(&c.cameras[0].addr), cam_s(&c.cameras[1].addr));
    /* B moved from 1 to 2 (C dropped), a new camera on channel 1 with
     * ***: B's password stays B's, the new one gets none of it. */
    static const char took[] = "[{\"protocol\":\"rtsp\",\"host\":\"10.0.0.99\",\"user\":\"admin\",\"password\":\"***\","
                               "\"path\":\"/n\"},"
                               "{\"protocol\":\"rtsp\",\"host\":\"10.0.0.12\",\"port\":8554,\"user\":\"admin\","
                               "\"password\":\"***\",\"path\":\"/a2\"},"
                               "{\"protocol\":\"netip\",\"host\":\"10.0.0.3\",\"user\":\"admim\",\"password\":\"***\"}]";
    CHECK(PW_PUT(took) == CONFIG_EINVAL && e.total == 1 && has_error(&e, "cameras[0].password", "does not match"),
          "a new camera where one moved from: *** refused (%s)", e.n ? e.e[0].path : "");
    CHECK(PW_PUT("[{\"protocol\":\"rtsp\",\"host\":\"10.0.0.99\",\"user\":\"admin\",\"password\":\"pwN\",\"path\":\"/n\"},"
                 "{\"protocol\":\"rtsp\",\"host\":\"10.0.0.12\",\"port\":8554,\"user\":\"admin\",\"password\":\"***\","
                 "\"path\":\"/a2\"},"
                 "{\"protocol\":\"netip\",\"host\":\"10.0.0.3\",\"user\":\"admim\",\"password\":\"***\"}]") == CONFIG_OK,
          "its password typed: %s", e.n ? e.e[0].msg : "");
    config_get(&c);
    CHECK(c.n_cameras == 3 && !strcmp(c.cameras[0].addr.password, "pwN") && !strcmp(c.cameras[1].addr.password, "pwA") &&
              !strcmp(c.cameras[2].addr.password, "pwB"),
          "moved: its own password: %s", cam_s(&c.cameras[2].addr));
    /* Two channels of one device (one login): the one edited keeps its own. */
    CHECK(PW_PUT("[{\"protocol\":\"netip\",\"host\":\"10.0.0.7\",\"user\":\"admin\",\"password\":\"pw0\",\"channel\":0},"
                 "{\"protocol\":\"netip\",\"host\":\"10.0.0.7\",\"user\":\"admin\",\"password\":\"pw1\",\"channel\":1}]") ==
              CONFIG_OK,
          "one device, two channels");
    CHECK(PW_PUT("[{\"protocol\":\"netip\",\"host\":\"10.0.0.8\",\"user\":\"admin\",\"password\":\"***\",\"channel\":0},"
                 "{\"protocol\":\"netip\",\"host\":\"10.0.0.7\",\"user\":\"admin\",\"password\":\"***\",\"channel\":1}]") ==
              CONFIG_OK,
          "the first moved to another address: %s", e.n ? e.e[0].msg : "");
    config_get(&c);
    CHECK(!strcmp(c.cameras[0].addr.password, "pw0") && !strcmp(c.cameras[1].addr.password, "pw1"),
          "each kept its own: %s %s", cam_s(&c.cameras[0].addr), cam_s(&c.cameras[1].addr));
    /* Cleared: no password. */
    CHECK(PW_PUT("[{\"protocol\":\"netip\",\"host\":\"10.0.0.8\",\"user\":\"admin\",\"password\":\"\",\"channel\":0},"
                 "{\"protocol\":\"netip\",\"host\":\"10.0.0.7\",\"user\":\"admin\",\"password\":\"***\",\"channel\":1}]") ==
              CONFIG_OK,
          "cleared");
    config_get(&c);
    CHECK(!c.cameras[0].addr.password[0] && !strcmp(c.cameras[1].addr.password, "pw1"), "\"\": no password, the other kept");
#undef PW_PUT
    static const char nohost[] = "[{\"protocol\":\"netip\",\"user\":\"admin\"}]";
    memset(&e, 0, sizeof e);
    CHECK(config_put_json("cameras", nohost, strlen(nohost), &e) == CONFIG_EINVAL &&
          has_error(&e, "cameras[0].host", "needs its host"), "an enabled camera without its host");

    /* errors change nothing */
    unsigned g2 = config_generation();
    raw = read_file(path);
    static const char badrec[] = "{\"segment\": 4000, \"keep\": -1}";
    memset(&e, 0, sizeof e);
    CHECK(config_put_json("record", badrec, strlen(badrec), &e) == CONFIG_EINVAL && e.total == 2 &&
          has_error(&e, "record.segment", "range") && has_error(&e, "record.keep", "range"), "bad record");
    memset(&e, 0, sizeof e);
    CHECK(config_put_json("record", "{\"segment\":", 11, &e) == CONFIG_EINVAL && e.n &&
          strstr(e.e[0].msg, "JSON"), "bad JSON");
    memset(&e, 0, sizeof e);
    CHECK(config_put_json("record", "{} {}", 5, &e) == CONFIG_EINVAL && e.n && strstr(e.e[0].msg, "byte 3"),
          "trailing data after the document: %s", e.n ? e.e[0].msg : "");
    CHECK(config_put_json("nope", "{}", 2, &e) == CONFIG_ENOENT, "unknown section");
    char *raw2 = read_file(path);
    CHECK(config_generation() == g2 && raw && raw2 && !strcmp(raw, raw2), "nothing changed on errors");
    free(raw);
    free(raw2);
    CHECK(config_put_json("record", "{} \n", 4, &e) == CONFIG_OK, "trailing white space is fine");

    /* the whole document: what it omits gets the defaults */
    static const char whole[] = "{\"version\":1,\"record\":{\"path\":\"/rec\",\"segment\":120}}";
    memset(&e, 0, sizeof e);
    CHECK(config_put_json(NULL, whole, strlen(whole), &e) == CONFIG_OK, "put whole");
    config_get(&c);
    CHECK(c.n_cameras == 0 && c.record.segment == 120 && c.record.keep == 3 && !strcmp(c.record.path, "/rec"),
          "whole document replaced");

    /* A write built from an old generation is refused, under the
     * writers' lock. */
    static const char K5[] = "{\"path\":\"/rec\",\"segment\":120,\"keep\":5}",
                      K6[] = "{\"path\":\"/rec\",\"segment\":120,\"keep\":6}";
    memset(&e, 0, sizeof e);
    unsigned gen = config_generation();
    CHECK(config_put_json_at("record", K5, strlen(K5), gen, &e) == CONFIG_OK, "current generation");
    CHECK(config_generation() == gen + 1, "generation moved");
    memset(&e, 0, sizeof e);
    CHECK(config_put_json_at("record", K6, strlen(K6), gen, &e) == CONFIG_ESTALE && e.n, "stale refused");
    config_get(&c);
    CHECK(c.record.keep == 5 && config_generation() == gen + 1, "nothing changed");

    channels_config_t cc;
    c.n_cameras = 2;
    c.cameras[0].addr = cam_url("capture:0");
    c.cameras[0].enabled = 0;
    c.cameras[1].addr = cam_url("capture:1");
    c.cameras[1].enabled = 1;
    config_to_channels(&c, &cc);
    CHECK(cc.n == 2 && cc.cams[0] == NULL && cc.disabled[0] && cc.cams[1] && cam_is(cc.cams[1], "capture") &&
              cc.cams[1]->channel == 1 && !strcmp(cc.rec_dir, "/rec") && cc.seg_secs == 120,
          "to channels: a disabled camera keeps its tile");

    fs_rm_rf(dir);
}

/* ---- events: every reader sees every event ---------------------------------------- */

static void test_events_plate(void)
{
    event_t ev;
    uint64_t cur = 0;
    while (events_next(&cur, &ev)) {}
    events_push_plate(2, "P704XM125", 1);
    CHECK(events_next(&cur, &ev) && ev.plate_unconfirmed && !strcmp(ev.plate, "P704XM125") &&
              strstr(ev.text, "(unconfirmed)"),
          "events: an unconfirmed plate is marked (%s)", ev.text);
    events_push_plate(2, "A123BC77", 0);
    CHECK(events_next(&cur, &ev) && !ev.plate_unconfirmed, "events: a confirmed one is not");
    events_push(0, "something else");
    CHECK(events_next(&cur, &ev) && !ev.plate_unconfirmed && !ev.plate[0], "events: nor another event");
}

static void test_events(void)
{
    uint64_t ui = events_head(), api = events_head();
    events_push(2, "online");
    events_push(0, "config %s", "applied");
    event_t ev;
    CHECK(events_next(&ui, &ev) && ev.ch == 2 && !strcmp(ev.text, "online"), "first reader");
    CHECK(events_next(&ui, &ev) && ev.ch == 0 && !strcmp(ev.text, "config applied"), "first reader, 2");
    CHECK(!events_next(&ui, &ev), "first reader drained");
    CHECK(events_next(&api, &ev) && ev.ch == 2 && events_next(&api, &ev) && ev.ch == 0 && !ev.missed,
          "second reader sees the same events");

    /* a reader that falls behind skips to the oldest kept and is told */
    uint64_t slow = events_head();
    for (int i = 0; i < EVENTS_KEEP + 5; ++i) events_push(1, "e%d", i);
    CHECK(events_next(&slow, &ev) && ev.missed == 5 && !strcmp(ev.text, "e5"), "missed %u, %s", ev.missed, ev.text);
    int n = 1;
    while (events_next(&slow, &ev)) ++n;
    CHECK(n == EVENTS_KEEP && !strcmp(ev.text, "e132"), "kept %d, last %s", n, ev.text);
}

/* ---- rec_place: where a recording may go ------------------------------------ */

/* A pretend filesystem: path -> device, directory or not. Anything not listed
 * does not exist (ENOTDIR under a listed file), as stat(2) would say. */
typedef struct { const char *path; int dev; int dir; } fake_node_t;
static const fake_node_t *g_fake;
static const char *g_fake_link, *g_fake_target;    /* one symbolic link */

static const fake_node_t *fake_find(const char *path)
{
    for (const fake_node_t *n = g_fake; n->path; ++n)
        if (!strcmp(n->path, path)) return n;
    return NULL;
}

static int fake_stat(const char *path, struct stat *st)
{
    char p[256];
    snprintf(p, sizeof p, "%s", path);
    if (g_fake_link && !strcmp(p, g_fake_link)) snprintf(p, sizeof p, "%s", g_fake_target);
    const fake_node_t *n = fake_find(p);
    if (n) {
        memset(st, 0, sizeof *st);
        st->st_dev = (dev_t)n->dev;
        st->st_mode = n->dir ? S_IFDIR | 0755 : S_IFREG | 0644;
        return 0;
    }
    /* A listed file on the way makes it ENOTDIR. */
    for (char *s = strrchr(p, '/'); s && s != p; s = strrchr(p, '/')) {
        *s = 0;
        const fake_node_t *up = fake_find(p);
        if (up) { errno = up->dir ? ENOENT : ENOTDIR; return -1; }
    }
    errno = ENOENT;
    return -1;
}

static char *fake_realpath(const char *path, char *out)
{
    snprintf(out, 256, "%s", g_fake_link && !strcmp(path, g_fake_link) ? g_fake_target : path);
    return out;
}

/* Samples to train the models on (samples.h): which detections are worth
 * sending, and sample.json in the Club's format. */
static void test_samples(void)
{
    ai_img_rec_t r;
    memset(&r, 0, sizeof r);
    r.id = 20261130000003ull;
    r.time_ms = 1796000000000LL;
    r.cam = 2;
    r.kind = AI_KIND_PLATE;
    r.pics = AI_PIC_FULL | AI_PIC_TARGET;
    r.full_w = 640, r.full_h = 360;
    r.box = (ai_box_t){ 270, 255, 100, 30 };
    r.conf = 95;
    r.color = -1;
    snprintf(r.plate, sizeof r.plate, "A123BC");
    snprintf(r.detect, sizeof r.detect, "CarPlate");
    CHECK(!strcmp(sample_why(&r, 0), ""), "samples: a sure plate is not worth sending");
    CHECK(!strcmp(sample_why(&r, 1), "random"), "samples: unless it is the hour's random one");
    r.unconfirmed = 1;
    CHECK(!strcmp(sample_why(&r, 0), "uncertain"), "samples: a plate the camera only guessed is");
    r.unconfirmed = 0;
    r.conf = 40;
    CHECK(!strcmp(sample_why(&r, 0), "uncertain"), "samples: and one it was unsure of");
    r.pics = 0;
    CHECK(!strcmp(sample_why(&r, 1), ""), "samples: nothing to show, nothing to send");
    r.pics = AI_PIC_FULL | AI_PIC_TARGET;

    char *js = sample_json(&r, "uncertain", 1, 1, "");
    cJSON *d = js ? cJSON_Parse(js) : NULL;
    free(js);
    const cJSON *st = cJSON_GetObjectItem(d, "stages");
    const cJSON *s0 = cJSON_GetArrayItem(st, 0), *s1 = cJSON_GetArrayItem(st, 1);
    const cJSON *m0 = cJSON_GetObjectItem(s0, "model");
    CHECK(d && cJSON_GetArraySize(st) == 2 && !strcmp(cJSON_GetObjectItem(s0, "output")->valuestring, "boxes") &&
              !strcmp(cJSON_GetObjectItem(s1, "output")->valuestring, "text") &&
              !strcmp(cJSON_GetObjectItem(m0, "name")->valuestring, "onboard-plate-box") &&
              strlen(cJSON_GetObjectItem(cJSON_GetObjectItem(m0, "files"), "detector")->valuestring) == 64,
          "samples: a plate is a box and the camera's text on its crop, the detector named");
    const cJSON *t = cJSON_GetArrayItem(cJSON_GetObjectItem(s1, "result"), 0);
    CHECK(!strcmp(cJSON_GetObjectItem(cJSON_GetObjectItem(s1, "input"), "file")->valuestring, "regions/1.jpg") &&
              !strcmp(cJSON_GetObjectItem(cJSON_GetObjectItem(d, "frame"), "file")->valuestring, "frame.jpg") &&
              cJSON_GetObjectItem(cJSON_GetObjectItem(s1, "parent"), "item")->valueint == 0 &&
              !strcmp(cJSON_GetObjectItem(t, "text")->valuestring, "A123BC") &&
              fabs(cJSON_GetObjectItem(t, "conf")->valuedouble - 0.4) < 1e-9,
          "samples: the crop is the text stage's input, on the box, with the camera's text and confidence");
    CHECK(!cJSON_GetObjectItem(d, "labels"), "samples: no labels: nobody labels them here");
    const char *tm = cJSON_GetObjectItem(d, "time")->valuestring;
    CHECK(strlen(tm) == 25 && tm[22] == ':', "samples: the time in RFC 3339 (%s)", tm);
    cJSON_Delete(d);

    r.kind = AI_KIND_HUMAN;
    r.plate[0] = 0;
    r.conf = 55;
    js = sample_json(&r, "uncertain", 1, 0, "");
    d = js ? cJSON_Parse(js) : NULL;
    free(js);
    st = cJSON_GetObjectItem(d, "stages");
    s0 = cJSON_GetArrayItem(st, 0);
    CHECK(cJSON_GetArraySize(st) == 1 &&
              !strcmp(cJSON_GetArrayItem(cJSON_GetObjectItem(s0, "labels"), 0)->valuestring, "person") &&
              fabs(cJSON_GetObjectItem(cJSON_GetArrayItem(cJSON_GetObjectItem(s0, "result"), 0), "score")->valuedouble -
                   0.55) < 1e-9 && !cJSON_GetObjectItem(cJSON_GetObjectItem(d, "frame"), "nofile"),
          "samples: a person is one box with its score");
    cJSON_Delete(d);
}

static void test_rec_place(void)
{
    char dir[] = "/tmp/vigil-recXXXXXX", mi[300], why[300];
    if (!mkdtemp(dir)) return;
    snprintf(mi, sizeof mi, "%s/mountinfo", dir);
    /* An OpenIPC board: an overlay root over squashfs + jffs2, /tmp in RAM,
     * a card at /mnt/mmcblk0p1, a disk at "/mnt/Disk One" (escaped), a
     * read-only stick at /mnt/sdb1. */
    FILE *f = fopen(mi, "w");
    fputs("15 1 0:13 / / rw,relatime - overlay overlay rw,lowerdir=/,upperdir=/overlay/root\n"
          "14 1 31:3 / /rom ro,relatime - squashfs /dev/root ro\n"
          "16 15 31:5 / /overlay rw,relatime - jffs2 /dev/mtdblock5 rw\n"
          "17 15 0:14 / /tmp rw,relatime - tmpfs tmpfs rw\n"
          "30 15 179:1 / /mnt/mmcblk0p1 rw,relatime - vfat /dev/mmcblk0p1 rw,fmask=0022\n"
          "31 15 8:1 / /mnt/Disk\\040One rw,relatime - ext4 /dev/sda1 rw\n"
          "32 15 8:17 / /mnt/sdb1 ro,relatime - vfat /dev/sdb1 ro\n", f);
    fclose(f);
    static const fake_node_t board[] = {
        { "/", 13, 1 }, { "/mnt", 13, 1 }, { "/mnt/file", 13, 0 }, { "/rom", 3, 1 },
        { "/overlay", 5, 1 }, { "/tmp", 14, 1 }, { "/mnt/mmcblk0p1", 101, 1 },
        { "/mnt/mmcblk0p1/rec", 101, 1 }, { "/mnt/Disk One", 102, 1 }, { "/mnt/sdb1", 103, 1 },
        { NULL, 0, 0 },
    };
    g_fake = board;
    g_fake_link = g_fake_target = NULL;
    rec_place_ops_t ops = { fake_stat, fake_realpath, mi };
    struct { const char *path; int allow; rec_place_t want; const char *note; } T[] = {
        { "/mnt/sda1/rec",           0, REC_PLACE_NO_DISK,  "no disk mounted: would land on the overlay" },
        { "/mnt/sda1/rec",           1, REC_PLACE_OK,       "allow_rootfs: the root is a disk" },
        { "/mnt/mmcblk0p1/rec",      0, REC_PLACE_OK,       "a card, the directory there" },
        { "/mnt/mmcblk0p1/new/rec/", 0, REC_PLACE_OK,       "a card, the directory still to be made" },
        { "/mnt/mmcblk0p1",          0, REC_PLACE_OK,       "the card's own mount point" },
        { "/mnt/Disk One/rec",       0, REC_PLACE_OK,       "an escaped mount point" },
        { "/mnt/sdb1/rec",           0, REC_PLACE_READONLY, "a stick mounted read-only" },
        { "/tmp/rec",                0, REC_PLACE_NOT_DISK, "RAM" },
        { "/tmp/rec",                1, REC_PLACE_NOT_DISK, "RAM, allow_rootfs or not" },
        { "/overlay/rec",            0, REC_PLACE_NOT_DISK, "the jffs2 flash partition itself" },
        { "/rom/rec",                1, REC_PLACE_NOT_DISK, "the squashfs" },
        { "/mnt/file/rec",           0, REC_PLACE_ERROR,    "a file in the way" },
        { "/mnt/file",               1, REC_PLACE_ERROR,    "a file, not a directory" },
        { "rec",                     1, REC_PLACE_ERROR,    "a relative path" },
    };
    for (size_t i = 0; i < sizeof T / sizeof T[0]; ++i) {
        rec_place_t got = rec_place_check(T[i].path, T[i].allow, &ops, why, sizeof why);
        CHECK(got == T[i].want, "rec_place %s (allow_rootfs %d, %s): %s, want %s (%s)", T[i].path,
              T[i].allow, T[i].note, rec_place_name(got), rec_place_name(T[i].want), why);
    }
    /* A link on the root that leads into RAM is judged by where it leads. */
    static const fake_node_t linked[] = {
        { "/", 13, 1 }, { "/mnt", 13, 1 }, { "/tmp", 14, 1 }, { "/tmp/x", 14, 1 }, { NULL, 0, 0 },
    };
    g_fake = linked;
    g_fake_link = "/mnt/rec";
    g_fake_target = "/tmp/x";
    CHECK(rec_place_check("/mnt/rec/cams", 1, &ops, why, sizeof why) == REC_PLACE_NOT_DISK,
          "a link into tmpfs: %s", why);
    g_fake_link = g_fake_target = NULL;
    /* Without mountinfo a separate device cannot be told from tmpfs or
     * flash: refused. The root filesystem is refused before it is read. */
    g_fake = board;
    rec_place_ops_t nomi = { fake_stat, fake_realpath, "/nonexistent/mountinfo" };
    CHECK(rec_place_check("/mnt/sda1/rec", 0, &nomi, why, sizeof why) == REC_PLACE_NO_DISK,
          "no mountinfo: still not the root filesystem (%s)", why);
    CHECK(rec_place_check("/mnt/mmcblk0p1/rec", 0, &nomi, why, sizeof why) == REC_PLACE_ERROR,
          "no mountinfo: another device cannot be told apart, refused (%s)", why);
    /* allow_rootfs counts the root as a disk, not RAM or flash as one. */
    static const char *const roots[] = { "tmpfs", "rootfs", "jffs2", "ubifs" };
    for (size_t i = 0; i < sizeof roots / sizeof roots[0]; ++i) {
        f = fopen(mi, "w");
        fprintf(f, "1 0 0:2 / / rw,relatime - %s %s rw\n", roots[i], roots[i]);
        fclose(f);
        CHECK(rec_place_check("/mnt/sda1/rec", 1, &ops, why, sizeof why) == REC_PLACE_NOT_DISK,
              "allow_rootfs on a %s root: still not a disk (%s)", roots[i], why);
    }
    f = fopen(mi, "w");
    fputs("1 0 8:2 / / rw,relatime - ext4 /dev/sda2 rw\n", f);
    fclose(f);
    CHECK(rec_place_check("/mnt/sda1/rec", 1, &ops, why, sizeof why) == REC_PLACE_OK,
          "allow_rootfs on an ext4 root: recorded (%s)", why);
    unlink(mi);
    rmdir(dir);

    /* The real thing, on this host: /dev/shm is tmpfs on Linux. */
    struct stat st;
    if (stat("/dev/shm", &st) == 0 && stat("/proc/self/mountinfo", &st) == 0)
        CHECK(rec_place_check("/dev/shm/vigil-test/rec", 1, NULL, why, sizeof why) == REC_PLACE_NOT_DISK,
              "/dev/shm on this host: %s", why);

    /* record.path: "." and ".." are refused before anything is judged. */
    vigil_config_t c;
    config_defaults(&c);
    schema_errors_t e = { 0 };
    snprintf(c.record.path, sizeof c.record.path, "/mnt/mmcblk0p1/x/../../../flash");
    CHECK(schema_validate(&config_schema, &c, &e) < 0 && e.n == 1 && !strcmp(e.e[0].path, "record.path"),
          "record.path with \"..\" refused");
    memset(&e, 0, sizeof e);
    snprintf(c.record.path, sizeof c.record.path, "/mnt/./rec");
    CHECK(schema_validate(&config_schema, &c, &e) < 0, "record.path with \".\" refused");
    memset(&e, 0, sizeof e);
    snprintf(c.record.path, sizeof c.record.path, "/mnt/..rec/.x");
    CHECK(schema_validate(&config_schema, &c, &e) == 0, "names starting with dots are fine");
    CHECK(!c.record.allow_rootfs, "allow_rootfs is off by default");
}

/* ---- channels: tiles follow the layout ------------------------------------------ */

/* A display platform with four channels and `g_dec_slots` decoders (none
 * at first: the tile tests' channels point at a closed port anyway). */
static hal_caps_t g_fake_caps = { .name = "fake", .display = 1, .decoder = 1,
                                  .dec_max_w = 1920, .dec_max_h = 1080, .max_channels = 4 };
const hal_caps_t *hal_caps(void) { return &g_fake_caps; }

static pthread_mutex_t g_dec_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_dec_slots;                     /* decoders the fake platform has */
static unsigned g_dec_room_w;               /* no memory for a wider stream (0: for any) */
static int g_dec_open[CHANNEL_MAX];         /* channel holds one */
static int g_dec_opens[CHANNEL_MAX], g_dec_fails[CHANNEL_MAX], g_dec_sent[CHANNEL_MAX];
/* How decoders start: the first AU after each open not a keyframe (never
 * right), and opens while the camera was well into a GOP (from a GOP
 * cache: at a keyframe the camera's count is 0). */
static int g_dec_first[CHANNEL_MAX], g_dec_bad_start[CHANNEL_MAX], g_dec_mid_gop[CHANNEL_MAX];
static int g_dec_refuse[CHANNEL_MAX];       /* send says -2: opened, cannot take the stream */
/* Between hal_dec_catch_up's on and off: how often, the pictures sent
 * then, and one on or off out of turn. */
static int g_dec_past[CHANNEL_MAX], g_dec_catches[CHANNEL_MAX], g_dec_caught[CHANNEL_MAX], g_dec_catch_bad[CHANNEL_MAX];
static atomic_int g_cam_since_key[2];       /* the fake camera's, [0] main, [1] extra */

static int dec_count(int *a, int ch)
{
    pthread_mutex_lock(&g_dec_lock);
    int v = a[ch];
    pthread_mutex_unlock(&g_dec_lock);
    return v;
}

int hal_dec_open(int ch, vg_codec_t c, const vg_stream_info_t *si)
{
    (void)c; (void)si;
    pthread_mutex_lock(&g_dec_lock);
    int used = 0;
    for (int i = 0; i < CHANNEL_MAX; ++i) used += g_dec_open[i] && i != ch;
    int ok = used < g_dec_slots && (!g_dec_room_w || si->width <= g_dec_room_w);
    g_dec_open[ch] = ok;
    ++*(ok ? &g_dec_opens[ch] : &g_dec_fails[ch]);
    g_dec_first[ch] = ok;
    if (ok && atomic_load(&g_cam_since_key[si->width == 640]) > 3) ++g_dec_mid_gop[ch];
    pthread_mutex_unlock(&g_dec_lock);
    return ok ? 0 : -1;
}
int hal_dec_send(int ch, const vg_au_t *au)
{
    pthread_mutex_lock(&g_dec_lock);
    int ok = g_dec_open[ch];
    if (ok && g_dec_refuse[ch]) {
        pthread_mutex_unlock(&g_dec_lock);
        return -2;
    }
    g_dec_sent[ch] += ok;
    if (ok && g_dec_first[ch]) g_dec_bad_start[ch] += !au->key;
    g_dec_first[ch] = 0;
    g_dec_caught[ch] += ok && g_dec_past[ch];
    pthread_mutex_unlock(&g_dec_lock);
    return ok ? 0 : -1;
}
void hal_dec_catch_up(int ch, int on)
{
    pthread_mutex_lock(&g_dec_lock);
    g_dec_catch_bad[ch] += g_dec_past[ch] == on || (on && !g_dec_open[ch]);
    g_dec_past[ch] = on;
    g_dec_catches[ch] += on;
    pthread_mutex_unlock(&g_dec_lock);
}
void hal_dec_reset(int ch) { (void)ch; }
void hal_dec_close(int ch)
{
    pthread_mutex_lock(&g_dec_lock);
    g_dec_open[ch] = 0;
    pthread_mutex_unlock(&g_dec_lock);
}

static vg_ratio_t  g_aspect_at[CHANNEL_MAX]; /* hal_display_set_aspect, last */
static vg_aspect_t g_aspect_how[CHANNEL_MAX];
static int         g_aspect_sets[CHANNEL_MAX];
void hal_display_set_aspect(int ch, unsigned w, unsigned h, vg_aspect_t how)
{
    pthread_mutex_lock(&g_dec_lock);
    g_aspect_at[ch] = (vg_ratio_t){ w, h };
    g_aspect_how[ch] = how;
    ++g_aspect_sets[ch];
    pthread_mutex_unlock(&g_dec_lock);
}

static int aspect_is(int ch, unsigned w, unsigned h, vg_aspect_t how)
{
    pthread_mutex_lock(&g_dec_lock);
    int v = g_aspect_sets[ch] && g_aspect_at[ch].w == w && g_aspect_at[ch].h == h && g_aspect_how[ch] == how;
    pthread_mutex_unlock(&g_dec_lock);
    return v;
}

static int aspect_now(int ch, unsigned w, unsigned h) { return aspect_is(ch, w, h, VG_ASPECT_FIT); }

static vg_rect_t g_tile_at[CHANNEL_MAX];    /* w == 0: cleared */
static int       g_tile_sets[CHANNEL_MAX], g_tile_clears[CHANNEL_MAX];
int hal_display_set_tile(int ch, const vg_rect_t *r)
{
    g_tile_at[ch] = *r;
    ++g_tile_sets[ch];
    return 0;
}
int  hal_display_settling(int ch) { (void)ch; return 0; }
void hal_display_clear_tile(int ch)
{
    memset(&g_tile_at[ch], 0, sizeof g_tile_at[ch]);
    ++g_tile_clears[ch];
}


static void test_channel_tiles(void)
{
    /* A port nothing listens on: connecting fails at once, the channels
     * stay up and retry. */
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t al = sizeof a;
    bind(fd, (struct sockaddr *)&a, sizeof a);
    getsockname(fd, (struct sockaddr *)&a, &al);
    char url0[64], url1[64], url1b[64];
    snprintf(url0, sizeof url0, "netip://127.0.0.1:%d/", ntohs(a.sin_port));
    snprintf(url1, sizeof url1, "netip://127.0.0.1:%d/?ch=1", ntohs(a.sin_port));
    snprintf(url1b, sizeof url1b, "netip://127.0.0.1:%d/?ch=2", ntohs(a.sin_port));

    vg_rect_t quad[CHANNEL_MAX] = { { 0, 40, 640, 300 }, { 640, 40, 640, 300 },
                                    { 0, 340, 640, 300 }, { 640, 340, 640, 300 } };
    channels_config_t cc = { .cams = { CAM(url0), CAM(url1) }, .n = 2, .seg_secs = 60 };
    CHECK(channels_start(&cc, quad) == 0, "start");
    CHECK(rect_eq(g_tile_at[0], quad[0]) && rect_eq(g_tile_at[1], quad[1]), "quad tiles");
    CHECK(g_tile_sets[2] == 0 && g_tile_sets[3] == 0, "no tile for an empty slot");

    /* Channel 2 full screen: channel 1 is hidden, the empty slots untouched. */
    vg_rect_t one[CHANNEL_MAX] = { { 0 } };
    one[1] = (vg_rect_t){ 0, 40, 1280, 600 };
    channels_set_tiles(one);
    CHECK(rect_eq(g_tile_at[1], one[1]), "channel 2 full screen");
    CHECK(g_tile_at[0].w == 0 && g_tile_clears[0] == 1, "channel 1 hidden");
    CHECK(g_tile_sets[2] == 0 && g_tile_clears[2] == 0, "empty slot untouched");

    /* A channel started while hidden stays hidden; one shown starts in
     * its new tile. */
    int sets0 = g_tile_sets[0];
    cc.cams[1] = CAM(url1b);
    cc.cams[0] = CAM(url1);
    CHECK(channels_apply(&cc) == 0, "apply");
    CHECK(g_tile_sets[0] == sets0 && g_tile_at[0].w == 0, "restarted hidden channel not shown");
    CHECK(rect_eq(g_tile_at[1], one[1]), "restarted channel in its full-screen tile");

    channels_set_tiles(quad);
    CHECK(rect_eq(g_tile_at[0], quad[0]) && rect_eq(g_tile_at[1], quad[1]), "back to quad");
    channels_stop();
    close(fd);
}

/* A local input (capture:N) is shown by the platform, which still needs
 * its tile from the core, as a decoded camera's. */
static void test_capture_tiles(void)
{
    memset(g_tile_at, 0, sizeof g_tile_at);
    memset(g_tile_sets, 0, sizeof g_tile_sets);
    memset(g_tile_clears, 0, sizeof g_tile_clears);
    vg_rect_t quad[CHANNEL_MAX] = { { 0, 40, 640, 300 }, { 640, 40, 640, 300 },
                                    { 0, 340, 640, 300 }, { 640, 340, 640, 300 } };
    channels_config_t cc = { .cams = { CAM("capture:0") }, .n = 1, .seg_secs = 60 };
    CHECK(channels_start(&cc, quad) == 0, "capture: start");
    CHECK(rect_eq(g_tile_at[0], quad[0]), "capture: placed in its tile at start");

    vg_rect_t one[CHANNEL_MAX] = { { 0 } };
    one[1] = (vg_rect_t){ 0, 40, 1280, 600 };
    channels_set_tiles(one);
    CHECK(g_tile_at[0].w == 0 && g_tile_clears[0] >= 1, "capture: hidden with another channel full screen");

    channels_set_tiles(quad);
    CHECK(rect_eq(g_tile_at[0], quad[0]), "capture: back in its tile");
    int clears = g_tile_clears[0];
    channels_stop();
    CHECK(g_tile_clears[0] > clears && g_tile_at[0].w == 0, "capture: tile cleared at stop");
}

/* A local input's signal in the channel's status: whether a camera is on
 * it, its format for people, and a signal_seq that moves when a signal
 * comes (the first look too) or its format changes, not while it stays. */
static int cap_sig_wait(channel_status_t *st, int sig, unsigned not_seq, const char *label)
{
    for (int i = 0; i < 40; ++i) {
        channels_status(0, st);
        if (st->signal == sig && st->signal_seq != not_seq && !strcmp(st->signal_label, label)) return 1;
        usleep(100 * 1000);
    }
    return 0;
}

static void test_capture_signal(void)
{
    char lb[24];
    static const char *const fmts[][2] = {
        { "AHD 1080P25", "1080P (AHD)" }, { "TVI 720P30", "720P (TVI)" }, { "CVBS PAL 960H", "960H (CVBS)" },
        { "CVBS NTSC D1", "D1 (CVBS)" }, { "AHD 5M12.5", "5MP (AHD)" }, { "TVI 3M18.75", "3MP (TVI)" },
        { "AHD 1080N25", "1080N (AHD)" }, { "CVI 8M12.5", "8MP (CVI)" }, { "AHD 5M-N20", "5M-N (AHD)" },
        { "test input", "test input" }, { "", "" },
    };
    for (size_t i = 0; i < sizeof fmts / sizeof fmts[0]; ++i) {
        analog_format_label(fmts[i][0], lb, sizeof lb);
        CHECK(!strcmp(lb, fmts[i][1]), "format label: '%s' -> '%s' ('%s')", fmts[i][0], fmts[i][1], lb);
    }
    analog_format_label("AHD 1080P25", lb, 6);
    CHECK(!strcmp(lb, "1080P"), "format label: cut to its room ('%s')", lb);

    vg_rect_t quad[CHANNEL_MAX] = { { 0, 40, 640, 300 }, { 640, 40, 640, 300 } };
    channel_status_t st;
    channels_status(1, &st);
    CHECK(st.signal == CH_SIG_UNKNOWN && !st.signal_seq, "signal: none for a slot not running");
    g_cap_st = (hal_cap_status_t){ .known = 1, .signal = 1, .format = "AHD 1080P25", .w = 1920, .h = 1080 };
    channels_config_t cc = { .cams = { CAM("capture:0") }, .n = 1, .seg_secs = 60 };
    CHECK(channels_start(&cc, quad) == 0, "signal: start");
    CHECK(cap_sig_wait(&st, CH_SIG_ON, 0, "1080P (AHD)") && !strcmp(st.signal_format, "AHD 1080P25"),
          "signal: there at start, its format named once (%d '%s' %u)", st.signal, st.signal_label, st.signal_seq);
    unsigned seq = st.signal_seq;
    usleep(1500 * 1000);
    channels_status(0, &st);
    CHECK(st.signal == CH_SIG_ON && st.signal_seq == seq, "signal: the same format, the same seq (%u)", st.signal_seq);

    g_cap_st = (hal_cap_status_t){ .known = 1, .signal = 1, .format = "TVI 720P30", .w = 1280, .h = 720 };
    CHECK(cap_sig_wait(&st, CH_SIG_ON, seq, "720P (TVI)") && st.signal_seq > seq,
          "signal: another format, a new seq (%u '%s')", st.signal_seq, st.signal_label);
    seq = st.signal_seq;

    g_cap_st = (hal_cap_status_t){ .known = 1, .signal = 0 };
    CHECK(cap_sig_wait(&st, CH_SIG_NONE, 0, "") && st.signal_seq == seq && !st.signal_format[0],
          "signal: gone, no format (%d %u)", st.signal, st.signal_seq);
    g_cap_st = (hal_cap_status_t){ .known = 1, .signal = 1, .format = "TVI 720P30", .w = 1280, .h = 720 };
    CHECK(cap_sig_wait(&st, CH_SIG_ON, seq, "720P (TVI)"), "signal: back, the same format named again (%u)",
          st.signal_seq);
    seq = st.signal_seq;
    g_cap_st = (hal_cap_status_t){ .known = 1, .signal = 1 };
    CHECK(cap_sig_wait(&st, CH_SIG_ON, 0, "") && st.signal_seq == seq,
          "signal: a format not known (yet): nothing new to name (%u)", st.signal_seq);
    g_cap_st = (hal_cap_status_t){ 0 };
    CHECK(cap_sig_wait(&st, CH_SIG_UNKNOWN, 0, ""), "signal: a platform that cannot tell (%d)", st.signal);
    channels_stop();
}

/* ---- channels: decoders only for the tiles on screen ------------------------------ */

/* A NETIP camera on loopback: logs anyone in and streams a clip, one
 * access unit per message, at about 100 fps: the main stream (stream
 * "Main") one clip, the sub-stream ("Extra") another. It counts the
 * streams being sent and remembers the last channel asked for. It names
 * its channel `title` (ChannelTitle); `refuse[]` makes it refuse to claim
 * the main [0] or the sub-stream [1]; `wide` sends the main stream's
 * I-frame headers as an XM 4 MP camera does (2560x1440: codec byte 0x13). */
typedef struct {
    const uint8_t *data;
    size_t         len;
    int            h265;
} cam_clip_t;

static struct {
    int            fd;
    volatile int   stop;
    cam_clip_t     main, extra;
    atomic_int     streaming[2];       /* [0] main, [1] extra */
    atomic_int     last_channel;
    const char    *title;
    int            refuse[2];
    int            wide;
    int            claim_ms;           /* the claim answered this late */
    atomic_int     claims, starts;     /* the main stream's */
} g_cam;

static void put_le32(uint8_t *p, size_t v)
{
    p[0] = v & 0xff; p[1] = v >> 8 & 0xff; p[2] = v >> 16 & 0xff; p[3] = v >> 24 & 0xff;
}

static int cam_send(int fd, int msgid, const void *body, size_t len)
{
    uint8_t h[20] = { 0xff, 1 };
    h[14] = msgid & 0xff;
    h[15] = msgid >> 8;
    put_le32(h + 16, len);
    return send(fd, h, 20, MSG_NOSIGNAL) == 20 && send(fd, body, len, MSG_NOSIGNAL) == (ssize_t)len ? 0 : -1;
}

static int cam_recv(int fd, uint8_t *b, size_t len)
{
    size_t got = 0;
    while (got < len && !g_cam.stop) {
        ssize_t r = recv(fd, b + got, len - got, 0);
        if (r <= 0) return -1;
        got += (size_t)r;
    }
    return got == len ? 0 : -1;
}

static void *cam_client(void *arg)
{
    int fd = (int)(intptr_t)arg, extra = 0;
    static const char ok[] = "{\"Ret\":100,\"SessionID\":\"0x00000001\",\"AliveInterval\":20}\n";
    static const char no[] = "{\"Ret\":103,\"SessionID\":\"0x00000001\"}\n";
    uint8_t h[20], body[2049];
    for (;;) {                                      /* login, claim, start */
        if (cam_recv(fd, h, 20) < 0) goto out;
        uint32_t len = h[16] | h[17] << 8 | h[18] << 16 | (uint32_t)h[19] << 24;
        if (len >= sizeof body || cam_recv(fd, body, len) < 0) goto out;
        body[len] = 0;
        int msgid = h[14] | h[15] << 8;
        if (msgid == 1413) {
            extra = strstr((char *)body, "\"StreamType\":\"Extra\"") != NULL;
            const char *chn = strstr((char *)body, "\"Channel\":");
            if (chn) atomic_store(&g_cam.last_channel, atoi(chn + 10));
        }
        if (msgid == 1048) {
            char t[160];
            int n = snprintf(t, sizeof t, "{\"Name\":\"ChannelTitle\",\"ChannelTitle\":[\"%s\"],\"Ret\":100}\n",
                             g_cam.title ? g_cam.title : "");
            cam_send(fd, 1049, t, (size_t)n + 1);
        }
        if (msgid == 1413 && !extra) {
            atomic_fetch_add(&g_cam.claims, 1);
            if (g_cam.claim_ms) usleep((useconds_t)g_cam.claim_ms * 1000);
        }
        if (msgid == 1410 && !extra) atomic_fetch_add(&g_cam.starts, 1);
        if (msgid == 1413 && g_cam.refuse[extra]) {
            cam_send(fd, 1414, no, sizeof no);
            goto out;
        }
        if (msgid == 1000 || msgid == 1413) cam_send(fd, msgid + 1, ok, sizeof ok);
        if (msgid == 1410) break;
    }
    /* The clip in a loop; a message per picture: an I-frame header (0x1FC,
     * 2 H.264 or 3 H.265, 100 fps) or a P-frame header, then the picture
     * with the parameter sets before it. */
    const cam_clip_t *clip = extra ? &g_cam.extra : &g_cam.main;
    uint8_t *msg = malloc(16 + clip->len + 4 * 64);
    atomic_fetch_add(&g_cam.streaming[extra], 1);
    while (msg && !g_cam.stop) {
        size_t pos = 0, nl, len = 0;
        int key = 0;
        const uint8_t *n;
        while (!g_cam.stop && (n = au_next_nal(clip->data, clip->len, &pos, &nl)) != NULL) {
            memcpy(msg + 16 + len, "\0\0\0\1", 4);
            memcpy(msg + 20 + len, n, nl);
            len += 4 + nl;
            int t = clip->h265 ? (n[0] >> 1) & 0x3f : n[0] & 0x1f;
            int vcl = clip->h265 ? t < 32 : t >= 1 && t <= 5;
            key |= clip->h265 ? t >= 16 && t <= 21 : t == 5;
            if (!vcl) continue;
            uint8_t ihead[12] = { 0, 0, 1, 0xFC, clip->h265 ? 3 : 2, 100, 80, 45 };
            if (g_cam.wide && !extra) {                 /* 2560/8 = 0x140, 1440/8 = 180 */
                ihead[4] |= 0x10;
                ihead[6] = 0x40;
                ihead[7] = 180;
            }
            static const uint8_t phead[4] = { 0, 0, 1, 0xFD };
            size_t hl = key ? 16 : 8;
            uint8_t *m = msg + 16 - hl;
            memcpy(m, key ? ihead : phead, hl - 4);
            put_le32(m + hl - 4, len);
            if (cam_send(fd, 1412, m, hl + len) < 0) goto out_msg;
            if (key) atomic_store(&g_cam_since_key[extra], 0);
            else atomic_fetch_add(&g_cam_since_key[extra], 1);
            len = 0;
            key = 0;
            usleep(10 * 1000);
        }
    }
out_msg:
    atomic_fetch_sub(&g_cam.streaming[extra], 1);
    free(msg);
out:
    close(fd);
    return NULL;
}

static void *cam_server(void *arg)
{
    (void)arg;
    while (!g_cam.stop) {
        int c = accept(g_cam.fd, NULL, NULL);
        if (c < 0) break;
        pthread_t t;
        if (pthread_create(&t, NULL, cam_client, (void *)(intptr_t)c) == 0) pthread_detach(t);
        else close(c);
    }
    return NULL;
}

/* Start the camera: main stream `main_clip`, sub-stream `extra_clip`.
 * Returns its port, or 0. */
static pthread_t g_cam_thread;
static int cam_start(const char *main_clip, const char *extra_clip)
{
    memset(&g_cam, 0, sizeof g_cam);
    g_cam.main.data = load(main_clip, &g_cam.main.len);
    g_cam.main.h265 = strstr(main_clip, ".h265") != NULL;
    g_cam.extra.data = load(extra_clip, &g_cam.extra.len);
    g_cam.extra.h265 = strstr(extra_clip, ".h265") != NULL;
    g_cam.fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t al = sizeof a;
    if (g_cam.fd < 0 || bind(g_cam.fd, (struct sockaddr *)&a, sizeof a) < 0 || listen(g_cam.fd, 8) < 0 ||
        getsockname(g_cam.fd, (struct sockaddr *)&a, &al) < 0) {
        fprintf(stderr, "fake camera: no listener, test skipped\n");
        return 0;
    }
    pthread_create(&g_cam_thread, NULL, cam_server, NULL);
    return ntohs(a.sin_port);
}

static void cam_stop(void)
{
    g_cam.stop = 1;
    shutdown(g_cam.fd, SHUT_RDWR);
    close(g_cam.fd);
    pthread_join(g_cam_thread, NULL);
    usleep(100 * 1000);                     /* the clients see the stop */
    free((void *)g_cam.main.data);
    free((void *)g_cam.extra.data);
}

/* Wait up to `ms` for cond. */
#define WAIT_FOR(cond, ms) do { for (int w_ = 0; w_ < (ms) / 20 && !(cond); ++w_) usleep(20 * 1000); } while (0)

/* The camera's encoding changed (channels_reconnect) while the session
 * was still connecting: the camera may have described its stream before
 * the change, so the session connects once more rather than keep it. */
static void test_channel_kick_while_opening(void)
{
    int port = cam_start("testsrc_640x360.h264", "testsrc_640x360.h264");
    if (!port) return;
    g_cam.claim_ms = 600;
    char url[64];
    snprintf(url, sizeof url, "netip://127.0.0.1:%d/", port);
    vg_rect_t one[CHANNEL_MAX] = { { 0, 40, 640, 300 } };
    channels_config_t cc = { .cams = { CAM(url) }, .n = 1, .seg_secs = 60 };
    CHECK(channels_start(&cc, one) == 0, "start");
    WAIT_FOR(atomic_load(&g_cam.claims) >= 1, 5000);
    channels_reconnect(0, 1);
    WAIT_FOR(atomic_load(&g_cam.starts) >= 2, 5000);
    CHECK(atomic_load(&g_cam.claims) >= 1 && atomic_load(&g_cam.starts) >= 2,
          "a change said while connecting: connected again (%d claims, %d starts)", atomic_load(&g_cam.claims),
          atomic_load(&g_cam.starts));
    channels_stop();
    cam_stop();
}

static void test_channel_decode(void)
{
    int port = cam_start("testsrc_640x360.h264", "testsrc_640x360.h264");
    if (!port) return;
    char url[64];
    snprintf(url, sizeof url, "netip://127.0.0.1:%d/", port);

    /* One decoder for two cameras, both on screen: one gets it, the
     * other is told "no decoder" and keeps trying. (No screen size: the
     * main streams everywhere.) */
    g_fake_caps.dec_shown_only = 1;
    g_dec_slots = 1;
    vg_rect_t both[CHANNEL_MAX] = { { 0, 40, 640, 300 }, { 640, 40, 640, 300 } };
    channels_config_t cc = { .cams = { CAM(url), CAM(url) }, .n = 2, .seg_secs = 60 };
    CHECK(channels_start(&cc, both) == 0, "start");
    WAIT_FOR((dec_count(g_dec_open, 0) || dec_count(g_dec_open, 1)) &&
             dec_count(g_dec_fails, 0) + dec_count(g_dec_fails, 1) > 0, 5000);
    int has = dec_count(g_dec_open, 0) ? 0 : 1, other = 1 - has;
    CHECK(dec_count(g_dec_open, has) && dec_count(g_dec_sent, has) > 0, "one channel decodes");
    CHECK(!dec_count(g_dec_open, other) && dec_count(g_dec_fails, other) > 0, "the other has no decoder");
    /* Said a moment after the decoder refused. */
    channel_status_t st;
    WAIT_FOR((channels_status(other, &st), st.no_decoder), 2000);
    channels_status(other, &st);
    CHECK(st.no_decoder && !st.decoding, "its status says no decoder");
    channels_status(has, &st);
    CHECK(!st.no_decoder && st.decoding, "the decoding one's does not");

    /* The decoding channel leaves the screen: it frees its decoder, and
     * the other takes it at its next keyframe, not after the 10 s retry. */
    vg_rect_t one[CHANNEL_MAX] = { { 0 } };
    one[other] = (vg_rect_t){ 0, 40, 1280, 600 };
    channels_set_tiles(one);
    WAIT_FOR(dec_count(g_dec_open, other), 3000);
    CHECK(!dec_count(g_dec_open, has), "hidden channel freed its decoder");
    CHECK(dec_count(g_dec_open, other) && dec_count(g_dec_opens, other) == 1, "shown channel took it");
    usleep(500 * 1000);
    channels_status(has, &st);
    CHECK(st.live && !st.decoding && st.width == 640 && st.height == 360 && !st.view[0],
          "hidden channel live, not decoding, size known (%d %d %ux%u '%s')", st.live, st.decoding,
          st.width, st.height, st.view);
    CHECK(dec_count(g_dec_opens, has) == 1, "hidden channel did not decode again");

    /* Both back with a decoder each: the hidden one decodes again. */
    g_dec_slots = 2;
    channels_set_tiles(both);
    WAIT_FOR(dec_count(g_dec_open, has), 3000);
    CHECK(dec_count(g_dec_open, has) && dec_count(g_dec_open, other), "both decode");

    channels_stop();
    cam_stop();
    g_fake_caps.dec_shown_only = 0;
    g_dec_slots = 0;
}

/* A decoder that opened but finds at its first picture it cannot take the
 * stream (hal_dec_send -2: a profile the GPU lacks) is a decoder that did
 * not open: closed, "no decoder" said, tried again after the back-off, not
 * fed again at every keyframe. */
static void test_channel_dec_refused(void)
{
    int port = cam_start("testsrc_640x360.h264", "testsrc_640x360.h264");
    if (!port) return;
    char url[64];
    snprintf(url, sizeof url, "netip://127.0.0.1:%d/", port);
    g_fake_caps.dec_shown_only = 1;
    g_dec_slots = 1;
    pthread_mutex_lock(&g_dec_lock);
    g_dec_refuse[0] = 1;
    int opens0 = g_dec_opens[0];
    pthread_mutex_unlock(&g_dec_lock);
    vg_rect_t one[CHANNEL_MAX] = { { 0, 40, 640, 300 } };
    channels_config_t cc = { .cams = { CAM(url) }, .n = 1, .seg_secs = 60 };
    CHECK(channels_start(&cc, one) == 0, "start");
    channel_status_t st = { 0 };
    WAIT_FOR((channels_status(0, &st), st.no_decoder), 5000);
    CHECK(st.no_decoder && !st.decoding, "refused stream: status says no decoder (%d %d)", st.no_decoder,
          st.decoding);
    CHECK(!dec_count(g_dec_open, 0), "the refusing decoder is closed");
    /* Several keyframes later (the clip's GOP is shorter than this), still
     * one open of each stream (the sub-stream's in the main one's place): it
     * waits for the retry rather than reopening at each. */
    usleep(3000 * 1000);
    CHECK(dec_count(g_dec_opens, 0) - opens0 <= 2, "each stream opened once in 3 s (%d)", dec_count(g_dec_opens, 0) - opens0);
    channels_stop();
    cam_stop();
    pthread_mutex_lock(&g_dec_lock);
    g_dec_refuse[0] = 0;
    pthread_mutex_unlock(&g_dec_lock);
    g_fake_caps.dec_shown_only = 0;
    g_dec_slots = 0;
}

/* No memory for the main stream's decoder: its camera's sub-stream is
 * shown full screen, not "no decoder", and the main stream comes back once
 * a decoder is given back with room for it, or the tile changes; not tried
 * at every keyframe, as each try takes the picture down. */
static int view_is(int ch, const char *view, unsigned w);
static void test_channel_main_refused(void)
{
    int port = cam_start("majestic_1080p.h265", "testsrc_640x360.h264");
    if (!port) return;
    char url[64];
    snprintf(url, sizeof url, "netip://127.0.0.1:%d/?ch=0&stream=main", port);
    g_fake_caps.dec_shown_only = 1;
    pthread_mutex_lock(&g_dec_lock);
    g_dec_slots = 2;
    g_dec_room_w = 640;
    int fails0 = g_dec_fails[0];
    pthread_mutex_unlock(&g_dec_lock);
    channels_set_screen(1280, 720);
    vg_rect_t full[CHANNEL_MAX] = { { 0, 40, 1280, 600 } }, wide[CHANNEL_MAX] = { { 0, 0, 1280, 720 } };
    channels_config_t cc = { .cams = { CAM(url) }, .n = 1, .seg_secs = 60 };
    CHECK(channels_start(&cc, full) == 0, "start");
    channel_status_t st = { 0 };
    WAIT_FOR((channels_status(0, &st), st.decoding && !strcmp(st.view, "sub")), 8000);
    CHECK(!st.main_refused, "not said in the first moment");
    WAIT_FOR((channels_status(0, &st), st.main_refused && st.decoding && !strcmp(st.view, "sub")), 8000);
    CHECK(st.main_refused && st.decoding && !strcmp(st.view, "sub") && !st.no_decoder && st.status == CH_LIVE,
          "the sub-stream shown (refused %d, decoding %d, view '%s', no decoder %d)", st.main_refused, st.decoding,
          st.view, st.no_decoder);
    CHECK(st.streams[0].width == 1920 && st.streams[0].refs > 0 && st.streams[1].width == 640,
          "both streams' sizes and references known (%u, %u refs)", st.streams[0].width, st.streams[0].refs);
    int fails = dec_count(g_dec_fails, 0);
    usleep(2500 * 1000);
    CHECK(dec_count(g_dec_fails, 0) == fails && fails - fails0 <= 2, "not tried again with nothing freed (%d, %d)",
          fails - fails0, dec_count(g_dec_fails, 0) - fails);

    /* memory given back elsewhere */
    pthread_mutex_lock(&g_dec_lock);
    g_dec_room_w = 0;
    pthread_mutex_unlock(&g_dec_lock);
    channels_decoder_freed();
    WAIT_FOR(view_is(0, "main", 1920), 8000);
    channels_status(0, &st);
    CHECK(view_is(0, "main", 1920) && !st.main_refused, "a decoder freed: the main stream (view '%s')", st.view);

    /* another tile: tried at once, and again the sub-stream without room */
    pthread_mutex_lock(&g_dec_lock);
    g_dec_room_w = 640;
    pthread_mutex_unlock(&g_dec_lock);
    channels_reconnect(0, 1);
    WAIT_FOR((channels_status(0, &st), st.main_refused && !strcmp(st.view, "sub")), 10000);
    pthread_mutex_lock(&g_dec_lock);
    g_dec_room_w = 0;
    pthread_mutex_unlock(&g_dec_lock);
    channels_set_tiles(wide);
    WAIT_FOR(view_is(0, "main", 1920), 8000);
    CHECK(view_is(0, "main", 1920), "another tile: the main stream");
    channels_stop();
    cam_stop();
    channels_set_screen(0, 0);
    g_fake_caps.dec_shown_only = 0;
    g_dec_slots = 0;
}

static void test_sub_url(void)
{
    char out[512];
    static const struct { const char *url, *sub; } cases[] = {
        { "netip://admin:@10.0.0.5:34567/?ch=0&stream=main", "netip://10.0.0.5:34567/?ch=0&stream=extra" },
        { "netip://10.0.0.5", "netip://10.0.0.5:34567/?ch=0&stream=extra" },
        { "netip://10.0.0.5/?stream=Main&ch=2", "netip://10.0.0.5:34567/?ch=2&stream=extra" },
        { "dahua://u:p@10.0.0.5/?ch=1", "dahua://10.0.0.5:37777/?ch=1&stream=sub" },
        { "netip://10.0.0.5/?stream=extra", NULL },     /* the sub-stream already */
        { "netip://10.0.0.5/?ch=1&stream=sub", NULL },
        { "rtsp://10.0.0.5/stream1", NULL },            /* no vendor-neutral path */
        { "capture:0", "capture:0" },                  /* the platform's quarter-size encoder */
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        cam_addr_t a = cam_url(cases[i].url), sub;
        int rc = cam_addr_sub(&a, &sub);
        if (rc == 0) cam_addr_str(&sub, out, sizeof out);
        if (cases[i].sub)
            CHECK(rc == 0 && !strcmp(out, cases[i].sub) && !strcmp(sub.password, a.password),
                  "sub of %s: %s", cases[i].url, rc ? "none" : out);
        else
            CHECK(rc < 0, "%s has no sub-stream", cases[i].url);
        if (cases[i].sub) {
            source_t *src = source_create(&sub, 0);
            CHECK(src != NULL, "the derived %s is a source", out);
            source_destroy(src);
        }
    }
    cam_addr_t in1 = cam_url("capture:1"), in1s, again;
    CHECK(cam_addr_sub(&in1, &in1s) == 0 && cam_stream_sub(&in1s) && in1s.channel == 1 &&
              !cam_addr_same_stream(&in1, &in1s) && cam_addr_sub(&in1s, &again) < 0,
          "capture:1's sub-stream: the same input, stream sub, none of its own");
    cam_addr_t a = cam_url("rtsp://u:p@10.0.0.5:8554/main"), sub;
    snprintf(a.sub_path, sizeof a.sub_path, "/sub?x=1");
    CHECK(cam_addr_sub(&a, &sub) == 0 && !strcmp(sub.path, "/sub?x=1") && sub.port == 8554 &&
              !strcmp(sub.user, "u") && !strcmp(sub.password, "p"), "RTSP: the sub_path, the same login");
}

/* Count the files in `dir`, and whether one is open (the writer's .tmp?). */
static int dir_files(const char *dir)
{
    DIR *d = opendir(dir);
    int n = 0;
    struct dirent *e;
    while (d && (e = readdir(d)) != NULL) n += e->d_name[0] != '.';
    if (d) closedir(d);
    return n;
}

static int view_is(int ch, const char *view, unsigned w)
{
    channel_status_t st;
    channels_status(ch, &st);
    return st.decoding && !strcmp(st.view, view) && st.width == w;
}

static void test_channel_substream(void)
{
    /* main: 1080p H.265; sub: 640x360 H.264 */
    int port = cam_start("majestic_1080p.h265", "testsrc_640x360.h264");
    if (!port) return;
    char url[64], rtsp[64], dir[512], cwd[400];
    snprintf(url, sizeof url, "netip://127.0.0.1:%d/?ch=0&stream=main", port);
    snprintf(rtsp, sizeof rtsp, "rtsp://127.0.0.1:1/stream1");      /* nothing there */
    if (!getcwd(cwd, sizeof cwd)) cwd[0] = 0;
    snprintf(dir, sizeof dir, "%s/test_substream_rec", cwd);
    fs_rm_rf(dir);

    g_fake_caps.dec_shown_only = 1;
    g_dec_slots = 2;
    channels_set_screen(1280, 720);
    vg_rect_t quad[CHANNEL_MAX] = { { 0, 40, 640, 300 }, { 640, 40, 640, 300 } };
    vg_rect_t full[CHANNEL_MAX] = { { 0, 40, 1280, 600 } };
    vg_rect_t none[CHANNEL_MAX] = { { 0 } };
    channels_config_t cc = { .cams = { CAM(url), CAM(rtsp) }, .n = 2, .seg_secs = 60, .rec_dir = dir,
                             .allow_rootfs = 1 };
    /* The cameras are recorded into the pool (rec_store.h). */
    rec_store_cfg_t rc = { .allow_rootfs = 1 };
    snprintf(rc.pool.path, sizeof rc.pool.path, "%.191s", dir);
    rc.pool.chunk_mb = 4;
    rc.pool.pool_mb = 16;
    rc.pool.fragment_s = 4;
    rc.pool.index_save_s = 300;
    rec_store_configure(&rc);
    CHECK(channels_start(&cc, quad) == 0, "start");

    /* 2x2: the sub-stream, derived from the NETIP URL; the main stream
     * runs too, for the recording. An RTSP camera with no sub_url shows
     * its main stream. */
    WAIT_FOR(view_is(0, "sub", 640), 5000);
    CHECK(view_is(0, "sub", 640), "2x2: the sub-stream decodes");
    CHECK(atomic_load(&g_cam.streaming[0]) == 1 && atomic_load(&g_cam.streaming[1]) == 1,
          "two connections: main %d, extra %d", atomic_load(&g_cam.streaming[0]),
          atomic_load(&g_cam.streaming[1]));
    channel_status_t st;
    channels_status(1, &st);
    CHECK(!strcmp(st.view, "main"), "RTSP without a sub_url: the main stream ('%s')", st.view);
    WAIT_FOR((channels_status(0, &st), st.recording), 3000);
    CHECK(st.recording && st.live, "recording the main stream");

    /* 1x1: the main stream, through the recording's connection. */
    channels_set_tiles(full);
    WAIT_FOR(view_is(0, "main", 1920), 5000);
    CHECK(view_is(0, "main", 1920), "full screen: the main stream decodes");
    CHECK(atomic_load(&g_cam.streaming[0]) == 1, "still one main connection");

    /* Back to 2x2: the sub-stream's connection was never dropped. */
    channels_set_tiles(quad);
    WAIT_FOR(view_is(0, "sub", 640), 5000);
    CHECK(view_is(0, "sub", 640), "2x2 again: the sub-stream");
    CHECK(atomic_load(&g_cam.streaming[1]) == 1, "the sub-stream's connection was kept");

    /* Two windows over a quarter of the screen (a view of the user's own):
     * the largest has the main stream, the other its sub-stream. */
    vg_rect_t two[CHANNEL_MAX] = { { 0, 0, 480, 720 }, { 480, 0, 800, 720 } };
    channels_set_tiles(two);
    usleep(300 * 1000);
    CHECK(view_is(0, "sub", 640), "not the largest: the sub-stream");
    two[0].w = 800;
    two[1] = (vg_rect_t){ 800, 0, 480, 720 };
    channels_set_tiles(two);
    WAIT_FOR(view_is(0, "main", 1920), 5000);
    CHECK(view_is(0, "main", 1920), "the largest: the main stream");
    channels_set_tiles(quad);
    WAIT_FOR(view_is(0, "sub", 640), 5000);

    /* Off screen: no decoder; both streams stay connected, the main one
     * recording. */
    channels_set_tiles(none);
    WAIT_FOR(!dec_count(g_dec_open, 0), 3000);
    usleep(300 * 1000);
    channels_status(0, &st);
    CHECK(!st.decoding && !dec_count(g_dec_open, 0) && !st.view[0], "hidden: not decoding ('%s')", st.view);
    CHECK(atomic_load(&g_cam.streaming[1]) == 1 && atomic_load(&g_cam.streaming[0]) == 1 &&
              st.sub_status == CH_LIVE && st.main_status == CH_LIVE,
          "hidden: both connections stay (main %d, extra %d)", atomic_load(&g_cam.streaming[0]),
          atomic_load(&g_cam.streaming[1]));
    channels_set_tiles(quad);
    WAIT_FOR(view_is(0, "sub", 640), 5000);
    CHECK(view_is(0, "sub", 640), "shown again: the sub-stream decodes");

    /* All along: one recording, never broken by the view changes: one
     * chunk, no gap in it. */
    channels_status(0, &st);
    rec_store_status_t rs;
    rec_store_status(&rs);
    rec_pool_t *pool = rec_store_pool();
    int gaps = 0;
    pthread_mutex_lock(&pool->mu);
    for (uint32_t i = 0; i < pool->n; ++i)
        gaps += pool->tab[i].cam == 1 && (pool->tab[i].flags & RCF_GAPS);
    pthread_mutex_unlock(&pool->mu);
    CHECK(st.recording && rs.cam[0].chunks == 1 && !gaps, "one recording through every switch (%u chunks, %d gaps)",
          rs.cam[0].chunks, gaps);
    CHECK(atomic_load(&g_cam.streaming[0]) == 1, "the main connection never restarted");

    channels_stop();
    rec_store_shutdown();
    cam_stop();
    channels_set_screen(0, 0);
    g_fake_caps.dec_shown_only = 0;
    g_dec_slots = 0;
    fs_rm_rf(dir);
}

/* Full screen and back, and off screen and back: each time the stream
 * wanted decodes from the GOP it kept, without waiting for the camera's
 * next keyframe, every decoder starting at a keyframe all the same. */
static void test_channel_instant_switch(void)
{
    int port = cam_start("majestic_1080p.h265", "testsrc_640x360.h264");
    if (!port) return;
    char url[64];
    snprintf(url, sizeof url, "netip://127.0.0.1:%d/?ch=0&stream=main", port);
    g_fake_caps.dec_shown_only = 1;
    g_dec_slots = 2;
    channels_set_screen(1280, 720);
    vg_rect_t quad[CHANNEL_MAX] = { { 0, 40, 640, 300 } };
    vg_rect_t full[CHANNEL_MAX] = { { 0, 40, 1280, 600 } };
    vg_rect_t none[CHANNEL_MAX] = { { 0 } };
    channels_config_t cc = { .cams = { CAM(url) }, .n = 1, .seg_secs = 60 };
    CHECK(channels_start(&cc, quad) == 0, "start");
    WAIT_FOR(view_is(0, "sub", 640), 5000);
    CHECK(view_is(0, "sub", 640), "2x2: the sub-stream");
    pthread_mutex_lock(&g_dec_lock);
    g_dec_mid_gop[0] = g_dec_bad_start[0] = 0;
    g_dec_catches[0] = g_dec_caught[0] = g_dec_catch_bad[0] = 0;
    pthread_mutex_unlock(&g_dec_lock);

    int opens = dec_count(g_dec_opens, 0), ok = 1;
    for (int i = 0; i < 6; ++i) {
        usleep(300 * 1000);                 /* both GOPs kept again */
        channels_set_tiles(i % 3 == 2 ? none : full);
        if (i % 3 == 2) {
            WAIT_FOR(!dec_count(g_dec_open, 0), 2000);
            usleep(300 * 1000);
        } else {
            WAIT_FOR(view_is(0, "main", 1920), 2000);
            ok &= view_is(0, "main", 1920);
            usleep(300 * 1000);
        }
        channels_set_tiles(quad);
        WAIT_FOR(view_is(0, "sub", 640), 2000);
        ok &= view_is(0, "sub", 640);
    }
    CHECK(ok, "every switch decoded the stream wanted");
    int mid = dec_count(g_dec_mid_gop, 0), bad = dec_count(g_dec_bad_start, 0);
    CHECK(dec_count(g_dec_opens, 0) - opens >= 10 && mid >= 3,
          "decoders opened mid-GOP from the cache (%d of %d)", mid, dec_count(g_dec_opens, 0) - opens);
    CHECK(bad == 0, "every decoder started at a keyframe (%d did not)", bad);
    int past = dec_count(g_dec_catches, 0), caught = dec_count(g_dec_caught, 0);
    CHECK(past >= 3 && caught > 3 * past && !dec_count(g_dec_past, 0) && !dec_count(g_dec_catch_bad, 0),
          "the GOP so far said to be past, what came after not (%d times, %d pictures, %d out of turn)", past, caught,
          dec_count(g_dec_catch_bad, 0));
    CHECK(atomic_load(&g_cam.streaming[0]) == 1 && atomic_load(&g_cam.streaming[1]) == 1,
          "one connection per stream all along");

    channels_stop();
    CHECK(gop_cache_used() == 0, "stopped: every GOP given back (%zu)", gop_cache_used());
    cam_stop();
    channels_set_screen(0, 0);
    g_fake_caps.dec_shown_only = 0;
    g_dec_slots = 0;
}

/* ---- stream taps: a camera's AUs for vigild's own servers ---------------------- */

#define TAP_LOG 512
typedef struct {
    pthread_mutex_t lock;
    int             n, keys;
    uint64_t        pts[TAP_LOG];
    int             key[TAP_LOG];
    vg_codec_t      codec;
    unsigned        width;
    atomic_int      calls;
} tap_log_t;

static void tap_rec(void *user, const vg_au_t *au, const vg_stream_info_t *si, vg_codec_t codec)
{
    tap_log_t *l = user;
    pthread_mutex_lock(&l->lock);
    if (l->n < TAP_LOG) {
        l->pts[l->n] = au->pts_us;
        l->key[l->n] = au->key;
        ++l->n;
    }
    l->keys += au->key;
    l->codec = codec;
    l->width = si->width;
    pthread_mutex_unlock(&l->lock);
    atomic_fetch_add(&l->calls, 1);
}

static void tap_log_init(tap_log_t *l)
{
    memset(l, 0, sizeof *l);
    pthread_mutex_init(&l->lock, NULL);
}

static int tap_count(tap_log_t *l)
{
    pthread_mutex_lock(&l->lock);
    int n = l->n;
    pthread_mutex_unlock(&l->lock);
    return n;
}

typedef struct {
    volatile int stop;
    atomic_int   opens;
} tap_churn_t;

static void tap_nop(void *user, const vg_au_t *au, const vg_stream_info_t *si, vg_codec_t codec)
{
    (void)au; (void)si; (void)codec;
    atomic_fetch_add((atomic_int *)user, 1);
}

static void *tap_churn(void *arg)
{
    tap_churn_t *c = arg;
    atomic_int calls = 0;
    while (!c->stop) {
        stream_tap_t *t = stream_tap_open(0, rand() & 1, tap_nop, &calls);
        if (t) atomic_fetch_add(&c->opens, 1);
        usleep((unsigned)(rand() % 3000));
        stream_tap_close(t);
    }
    return NULL;
}

static void test_stream_tap(void)
{
    vg_stream_info_t si;
    vg_codec_t codec;
    tap_log_t a, b;
    tap_log_init(&a);
    tap_log_init(&b);
    CHECK(stream_tap_open(0, 0, tap_rec, &a) == NULL && stream_tap_info(0, 0, &si, &codec) < 0,
          "no channel: no tap, no stream");
    CHECK(stream_tap_open(CHANNEL_MAX, 0, tap_rec, &a) == NULL && stream_tap_open(0, 2, tap_rec, &a) == NULL,
          "out of range: no tap");

    int port = cam_start("majestic_1080p.h265", "testsrc_640x360.h264");
    if (!port) return;
    char url[64];
    snprintf(url, sizeof url, "netip://127.0.0.1:%d/?ch=0&stream=main", port);
    /* Off screen: the decoders keep no main-stream GOP of their own. */
    vg_rect_t none[CHANNEL_MAX] = { { 0 } };
    channels_config_t cc = { .cams = { CAM(url) }, .n = 1, .seg_secs = 60 };
    CHECK(channels_start(&cc, none) == 0, "start");
    WAIT_FOR(stream_tap_info(0, 0, &si, &codec) == 0 && stream_tap_info(0, 1, NULL, NULL) == 0, 5000);
    CHECK(stream_tap_info(0, 0, &si, &codec) == 0 && codec == VG_CODEC_H265 && si.width == 1920,
          "main stream: H.265 1920 (%s %u)", vg_codec_name(codec), si.width);
    CHECK(stream_tap_info(0, 1, &si, &codec) == 0 && codec == VG_CODEC_H264 && si.width == 640,
          "sub-stream: H.264 640 (%s %u)", vg_codec_name(codec), si.width);
    stream_tap_ps_t ps;
    CHECK(stream_tap_params(0, 0, &ps) == 3 && (ps.ps[0][0] >> 1 & 0x3f) == 32 && (ps.ps[1][0] >> 1 & 0x3f) == 33 &&
              (ps.ps[2][0] >> 1 & 0x3f) == 34, "main: VPS, SPS, PPS");
    CHECK(stream_tap_params(0, 1, &ps) == 2 && (ps.ps[0][0] & 0x1f) == 7 && (ps.ps[1][0] & 0x1f) == 8,
          "sub: SPS, PPS");
    CHECK(stream_tap_keep(0, 0) == TAP_KEEP_NONE, "no tap, no standby: nothing kept for one");

    /* The first tap on the main stream: no GOP kept, it starts at the
     * next keyframe; then its stream's GOP is kept. */
    stream_tap_t *ta = stream_tap_open(0, 0, tap_rec, &a);
    CHECK(ta && stream_tap_keep(0, 0) == TAP_KEEP_MUST, "a tap: its GOP kept");
    WAIT_FOR(a.keys >= 2, 3000);
    CHECK(a.n > 0 && a.key[0] && a.codec == VG_CODEC_H265 && a.width == 1920,
          "the first AU a tap gets is a keyframe, with the stream's codec and size");
    /* A second tap in the middle of a GOP: the GOP so far, at once. */
    WAIT_FOR(atomic_load(&g_cam_since_key[0]) >= 8, 2000);
    pthread_mutex_lock(&a.lock);
    int a_before = a.n;
    uint64_t last_key = 0;
    for (int i = 0; i < a.n; ++i)
        if (a.key[i]) last_key = a.pts[i];
    pthread_mutex_unlock(&a.lock);
    stream_tap_t *tb = stream_tap_open(0, 0, tap_rec, &b);
    WAIT_FOR(tap_count(&b) > 0, 1000);
    pthread_mutex_lock(&a.lock);
    pthread_mutex_lock(&b.lock);
    CHECK(b.n > 1 && b.key[0] && b.pts[0] == last_key,
          "a tap opened mid-GOP starts with the GOP so far, at its keyframe (%d AUs)", b.n);
    int same = 0, from = -1;
    for (int i = 0; i < a.n && from < 0; ++i)
        if (a.pts[i] == b.pts[0]) from = i;
    for (int i = 0; from >= 0 && i < b.n && from + i < a.n; ++i) same += a.pts[from + i] == b.pts[i];
    CHECK(from >= 0 && from < a_before && same == (b.n < a.n - from ? b.n : a.n - from),
          "in the order the stream had (%d of %d)", same, b.n);
    pthread_mutex_unlock(&b.lock);
    pthread_mutex_unlock(&a.lock);

    /* Closed: never called again. */
    stream_tap_close(tb);
    int bc = atomic_load(&b.calls);
    usleep(200 * 1000);
    CHECK(atomic_load(&b.calls) == bc, "a closed tap is not called (%d, %d)", bc, atomic_load(&b.calls));
    stream_tap_close(ta);
    CHECK(stream_tap_keep(0, 0) == TAP_KEEP_NONE, "the last tap closed: its GOP no longer wanted");

    /* Standing by: the main stream's GOP is kept off screen too, so the
     * first tap of it starts at once. */
    stream_tap_standby(1);
    CHECK(stream_tap_keep(0, 0) == TAP_KEEP_SPARE, "standing by");
    usleep(600 * 1000);
    tap_log_t c;
    tap_log_init(&c);
    WAIT_FOR(atomic_load(&g_cam_since_key[0]) >= 8, 2000);
    stream_tap_t *tc = stream_tap_open(0, 0, tap_rec, &c);
    WAIT_FOR(tap_count(&c) > 0, 1000);
    CHECK(c.n > 1 && c.key[0], "standing by: the first tap gets the GOP so far (%d AUs)", c.n);
    stream_tap_close(tc);
    stream_tap_standby(0);

    /* Taps opened and closed from several threads while the stream runs. */
    tap_churn_t ch = { 0 };
    pthread_t th[4];
    for (int i = 0; i < 4; ++i) pthread_create(&th[i], NULL, tap_churn, &ch);
    usleep(1000 * 1000);
    ch.stop = 1;
    for (int i = 0; i < 4; ++i) pthread_join(th[i], NULL);
    CHECK(atomic_load(&ch.opens) > 100 && stream_tap_keep(0, 0) == TAP_KEEP_NONE &&
              stream_tap_keep(0, 1) == TAP_KEEP_NONE, "%d taps opened and closed from 4 threads",
          atomic_load(&ch.opens));

    /* A tap outlives its channel's stop, and gets nothing after it. */
    tap_log_t d;
    tap_log_init(&d);
    stream_tap_t *td = stream_tap_open(0, 1, tap_rec, &d);
    WAIT_FOR(tap_count(&d) > 0, 1000);
    channels_stop();
    CHECK(stream_tap_info(0, 1, NULL, NULL) < 0 && stream_tap_open(0, 1, tap_rec, &d) == NULL,
          "stopped: the stream is gone");
    int dc = atomic_load(&d.calls);
    usleep(100 * 1000);
    CHECK(dc > 0 && atomic_load(&d.calls) == dc, "nothing after the stop");
    stream_tap_close(td);
    CHECK(gop_cache_used() == 0, "every GOP given back (%zu)", gop_cache_used());
    cam_stop();
}

/* A 16:9 camera whose sub-stream is anamorphic D1 (704x576, claiming square
 * pixels): the sub-stream is shown at the main stream's 16:9, before and
 * after a switch to full screen; stretch, at once 0:0; fill, at once at
 * 16:9. */
static void test_channel_aspect(void)
{
    int port = cam_start("majestic_1080p.h265", "testsrc_704x576.h264");
    if (!port) return;
    char url[64];
    snprintf(url, sizeof url, "netip://127.0.0.1:%d/?ch=0&stream=main", port);
    g_fake_caps.dec_shown_only = 1;
    g_dec_slots = 2;
    channels_set_screen(1280, 720);
    vg_rect_t quad[CHANNEL_MAX] = { { 0, 40, 640, 300 } };
    vg_rect_t full[CHANNEL_MAX] = { { 0, 40, 1280, 600 } };
    channels_config_t cc = { .cams = { CAM(url) }, .n = 1, .seg_secs = 60 };
    CHECK(channels_start(&cc, quad) == 0, "start");
    WAIT_FOR(view_is(0, "sub", 704) && aspect_now(0, 16, 9), 6000);
    CHECK(view_is(0, "sub", 704) && aspect_now(0, 16, 9), "the D1 sub-stream at the main stream's 16:9 (%u:%u)",
          g_aspect_at[0].w, g_aspect_at[0].h);
    channels_set_aspect(VG_ASPECT_STRETCH);
    CHECK(aspect_is(0, 0, 0, VG_ASPECT_STRETCH), "stretch: at once");
    channels_set_aspect(VG_ASPECT_FILL);
    CHECK(aspect_is(0, 16, 9, VG_ASPECT_FILL), "fill: at once, at the main stream's 16:9");
    channels_set_aspect(VG_ASPECT_FIT);
    CHECK(aspect_now(0, 16, 9), "fit again");
    channels_set_tiles(full);
    WAIT_FOR(view_is(0, "main", 1920), 5000);
    CHECK(view_is(0, "main", 1920) && aspect_now(0, 16, 9), "full screen: the main stream, the same shape");
    channels_set_tiles(quad);
    WAIT_FOR(view_is(0, "sub", 704), 5000);
    CHECK(view_is(0, "sub", 704) && aspect_now(0, 16, 9), "and back: the same shape");
    channels_stop();
    cam_stop();
    channels_set_screen(0, 0);
    g_fake_caps.dec_shown_only = 0;
    g_dec_slots = 0;
}

/* A recording the store does not take yet: "starting" while its first
 * mount goes on, not "error" (which the alarm poll makes disk_error: a
 * slow card at boot raised it, falsely, every time). */
static void test_channel_rec_word(void)
{
    CHECK(!strcmp(channel_rec_word(RP_OFF, ""), "starting"), "store not set up yet: starting ('%s')",
          channel_rec_word(RP_OFF, ""));
    CHECK(!strcmp(channel_rec_word(RP_ERROR, ""), "error"), "store cannot be set up: error");
    CHECK(!strcmp(channel_rec_word(RP_OFFLINE, ""), "error"), "store's disk gone: error");
    CHECK(!strcmp(channel_rec_word(RP_WAITING, "waiting for disk"), "waiting for disk"), "waiting: its place");
    CHECK(!strcmp(channel_rec_word(RP_WAITING, ""), "error"), "waiting, no place said: error");
    CHECK(!strcmp(channel_rec_word(RP_READONLY, ""), "read-only"), "another recorder's pool: read-only");
    CHECK(!strcmp(channel_rec_word(RP_READY, ""), "paused"), "store ready, the stream not taken: paused");
}

/* ---- NETIP: the camera's quirks, the stream on screen -------------------------------- */

/* An ONVIF device's channels are its video sources: a channel's profiles,
 * and the PTZ and analytics configuration it uses, are its own source's --
 * never the device's first profile, which is another lens's on a camera with
 * several (and listed whether or not a sub-stream is on). */
static void test_onvif_channel_profiles(void)
{
#define P(tok, src, extra) "<trt:Profiles token=\"" tok "\"><tt:VideoSourceConfiguration token=\"c" src "\">" \
    "<tt:SourceToken>" src "</tt:SourceToken></tt:VideoSourceConfiguration>" extra "</trt:Profiles>"
    static const char x[] = "<trt:GetProfilesResponse>"
        P("PROFILE_000", "V_SRC_000", "<tt:VideoAnalyticsConfiguration token=\"VAC0\"/>")
        P("PROFILE_002", "V_SRC_001", "<tt:VideoAnalyticsConfiguration token=\"VAC1\"/>")
        P("PROFILE_004", "V_SRC_002", "<tt:PTZConfiguration token=\"pz\"><tt:NodeToken>N</tt:NodeToken>"
                                      "</tt:PTZConfiguration>")
        "</trt:GetProfilesResponse>";
#undef P
    char tok[2][64], prof[64], vs[64], node[64], vac[64];
    int nch = 0;
    CHECK(disc_onvif_channel_profiles(x, sizeof x - 1, 2, tok, &nch) == 1 && !strcmp(tok[0], "PROFILE_004") && nch == 3,
          "channel 2: its source's profile (%s), 3 channels (%d)", tok[0], nch);
    CHECK(disc_onvif_channel_profiles(x, sizeof x - 1, 3, tok, NULL) == 0, "no channel 3");
    CHECK(ptz_onvif_profile(x, sizeof x - 1, 1, prof, vs, node, sizeof prof) == 0 && !strcmp(prof, "PROFILE_004") &&
          !strcmp(vs, "V_SRC_001") && !strcmp(node, "N"),
          "PTZ on channel 1: the device's head, channel 1's source focused (%s %s %s)", prof, vs, node);
    CHECK(ptz_onvif_profile(x, sizeof x - 1, 3, prof, vs, node, sizeof prof) < 0, "PTZ: no channel 3, no profile");
    CHECK(det_onvif_vac(x, sizeof x - 1, 1, vac, sizeof vac) == 0 && !strcmp(vac, "VAC1"),
          "detection on channel 1: its own analytics (%s)", vac);
    CHECK(det_onvif_vac(x, sizeof x - 1, 2, vac, sizeof vac) < 0, "detection on channel 2: none, never channel 0's");
}

static void test_netip_title_parse(void)
{
    char out[32];
    static const struct { const char *reply; int ch, rc; const char *want; } cases[] = {
        { "{\"Name\":\"ChannelTitle\",\"ChannelTitle\":[\"CAM01\"],\"Ret\":100,\"SessionID\":\"0x1\"}\n", 0, 0,
          "CAM01" },
        { "{\"ChannelTitle\":[\"Gate\",\"Yard\"],\"Ret\":100}", 1, 0, "Yard" },
        { "{\"ChannelTitle\":[\"Gate\"],\"Ret\":100}", 1, -1, "" },            /* no such channel */
        { "{\"ChannelTitle\":[{\"Name\":\"Porch\",\"SetOSD\":true}],\"Ret\":100}", 0, 0, "Porch" },
        { "{\"ChannelTitle\":\"Shed\",\"Ret\":100}", 0, 0, "Shed" },          /* one, not a list */
        { "{\"ChannelTitle\":[\"  Back door  \"]}", 0, 0, "Back door" },
        { "{\"ChannelTitle\":[\"\u0421\u0430\u0434\"],\"Ret\":100}", 0, 0, "\xd0\xa1\xd0\xb0\xd0\xb4" },
        { "{\"ChannelTitle\":[\"a\\tb\"],\"Ret\":100}", 0, 0, "ab" },        /* control characters go */
        { "{\"ChannelTitle\":[\"\xc4\xe3\xba\xc3\"],\"Ret\":100}", 0, 0, "????" },   /* GB2312, not UTF-8 */
        { "{\"Name\":\"ChannelTitle\",\"Ret\":103}", 0, -1, "" },
        { "{\"ChannelTitle\":[\"CAM01\"],\"Ret\":107}", 0, -1, "" },
        { "not json", 0, -1, "" },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        int rc = netip_title_parse(cases[i].reply, cases[i].ch, out, sizeof out);
        CHECK(rc == cases[i].rc && !strcmp(out, cases[i].want), "title %zu: %d '%s'", i, rc, out);
    }
    CHECK(netip_title_parse("{\"ChannelTitle\":[\"0123456789\xd0\xa1\"]}", 0, out, 12) == 0 &&
              !strcmp(out, "0123456789"), "cut on a character: '%s'", out);
}


/* vigild's NETIP server frames what its stream taps give it
 * (netip_proto.h); vigil's own NETIP source must read back the same
 * access units: codec, keyframes, every byte, a 4 MP picture's size bits
 * in the codec byte, frames split over messages as the server sends them. */
typedef struct { int n; vg_au_t au[4]; uint8_t *data[4]; } emitted_t;

static void collect(void *user, const vg_au_t *au)
{
    emitted_t *e = user;
    if (e->n >= 4) return;
    e->au[e->n] = *au;
    e->data[e->n] = malloc(au->len);
    memcpy(e->data[e->n], au->data, au->len);
    e->au[e->n].data = e->data[e->n];
    ++e->n;
}

/* As netip_srv.c sends a frame: its header and payload, 8 KiB a message. */
static void send_frame(source_t *src, const uint8_t *head, size_t hl, const uint8_t *p, size_t len, emitted_t *e)
{
    size_t total = hl + len;
    uint8_t *f = malloc(total);
    memcpy(f, head, hl);
    memcpy(f + hl, p, len);
    for (size_t off = 0; off < total; off += 8192)
        netip_media_feed(src, f + off, total - off > 8192 ? 8192 : total - off, collect, e);
    free(f);
}

/* NETIP AlarmInfo (msgid 1504) as XM cameras and OpenIPC majestic push them. */
static void test_netip_alarm_parse(void)
{
    netip_alarm_t a;
    /* An XM camera's, spaced as Sofia prints, with the "\n\0" tail. */
    static const char xm[] = "{ \"AlarmInfo\" : { \"Channel\" : 0, \"Event\" : \"VideoMotion\", "
                             "\"StartTime\" : \"2026-11-28 10:00:00\", \"Status\" : \"Start\" }, "
                             "\"Name\" : \"AlarmInfo\", \"SessionID\" : \"0x00000003\" }\n";
    CHECK(netip_alarm_parse(xm, sizeof xm, &a) == 0 && a.channel == 0 && a.type == CH_EV_MOTION &&
              a.what == CAM_EV_START && a.known && !strcmp(a.event, "VideoMotion"),
          "XM VideoMotion Start (%d %u %d %s)", a.channel, a.type, a.what, a.event);
    static const char maj[] = "{\"AlarmInfo\":{\"Channel\":0,\"Event\":\"appEventHumanDetectAlarm\","
                              "\"StartTime\":\"2026-11-27 04:44:10\",\"Status\":\"Stop\"},\"Name\":\"AlarmInfo\","
                              "\"SessionID\":\"0x0000000b\"}";
    CHECK(netip_alarm_parse(maj, strlen(maj), &a) == 0 && a.type == CH_EV_HUMAN && a.what == CAM_EV_STOP,
          "majestic's human detection, Stop");
    static const char dvr[] = "{\"AlarmInfo\":{\"Channel\":\"3\",\"Event\":\"VideoLoss\",\"Status\":\"START\"},"
                              "\"Name\":\"AlarmInfo\"}";
    CHECK(netip_alarm_parse(dvr, strlen(dvr), &a) == 0 && a.channel == 3 && a.type == CH_EV_VIDEO_LOSS &&
              a.what == CAM_EV_START,
          "a DVR's channel 4 lost its video (channel as text, status in capitals)");
    static const char bare[] = "{\"Event\":\"LocalAlarm\",\"Channel\":0}";
    CHECK(netip_alarm_parse(bare, strlen(bare), &a) == 0 && a.type == CH_EV_ALARM_IN && a.what == CAM_EV_PULSE,
          "no Status: a moment; the bare object taken");
    static const char odd[] = "{\"Name\":\"AlarmInfo\",\"AlarmInfo\":{\"Event\":\"SmartLightFlash\"}}";
    CHECK(netip_alarm_parse(odd, strlen(odd), &a) == 0 && a.type == CH_EV_OTHER && !a.known && a.channel == -1,
          "an unknown event: other, no channel");
    static const char noev[] = "{\"AlarmInfo\":{\"Status\":\"Start\"}}";
    CHECK(netip_alarm_parse(noev, strlen(noev), &a) < 0 &&
              netip_alarm_parse("not json", 8, &a) < 0 && netip_alarm_parse("", 0, &a) < 0,
          "no Event, not JSON: refused");
    CHECK(netip_alarm_type("VideoBlind") == CH_EV_TAMPER && netip_alarm_type("CarShapeDetect") == CH_EV_VEHICLE &&
              netip_alarm_type("FaceDetect") == CH_EV_FACE && netip_alarm_type("VideoAnalyze") == CH_EV_OTHER &&
              netip_alarm_type("PedestrianDetect") == CH_EV_HUMAN && netip_alarm_type("TripwireAlarm") == CH_EV_LINE &&
              netip_alarm_type("PerimeterAlarm") == CH_EV_INTRUSION && netip_alarm_type("Offline") == 0 &&
              netip_alarm_type("") == 0 && netip_alarm_type(NULL) == 0 &&
              netip_alarm_type("AnimalDetect") == CH_EV_ANIMAL && rec_event_of_bit(10) == REC_EV_ANIMAL &&
              rec_event_of_bit(9) == REC_EV_OTHER && !strcmp(rec_event_name(REC_EV_ANIMAL), "animal") &&
              !strcmp(ch_event_name(10), "animal"),
          "names to types");
    /* A recording's XM file name and back; a name XM's own devices make is not ours. */
    {
        char name[96], kind = 0;
        int ch = -1, st = -1;
        time_t a = 1764925950, back = 0;
        size_t n = netip_file_name(name, sizeof name, 4, 1, a, a + 600, 'M');
        CHECK(n && !strncmp(name, "/idea0/", 7) && strstr(name, "/005/") && strstr(name, "[M][@") &&
                  !strcmp(name + n - 8, "[1].h264"),
              "file name: %s", name);
        CHECK(netip_file_parse(name, &ch, &st, &back, &kind) == 0 && ch == 4 && st == 1 && back == a && kind == 'M',
              "parsed back: ch %d stream %d start %ld kind %c", ch, st, (long)back, kind);
        CHECK(netip_file_parse("/idea0/2009-02-16/001/10.08.41-10.23.30[R][@7cb][0].h264x", &ch, &st, &back, &kind) < 0 &&
                  netip_file_parse("/idea0/2009-02-16/000/10.08.41-10.23.30[R][@7cb][0].h264", &ch, &st, &back, &kind) < 0 &&
                  netip_file_parse(NULL, &ch, &st, &back, &kind) < 0,
              "names not ours refused");
        CHECK(netip_time_parse("2026-12-05 09:12:30") > 0 && netip_time_parse("2026-13-05 09:12:30") < 0 &&
                  netip_time_parse("yesterday") < 0, "XM's times");
        CHECK(netip_time_parse("2026-02-30 10:00:00") < 0 && netip_time_parse("2026-04-31 10:00:00") < 0 &&
                  netip_time_parse("2028-02-29 10:00:00") > 0 && netip_time_parse("2026-12-05 09:12") < 0 &&
                  netip_time_parse("2026-12-05 09:12:30x") < 0 && netip_time_parse("2026-12-05 24:00:00") < 0 &&
                  netip_time_parse("2026-12-05 09:60:00") < 0,
              "XM's times: no day that does not exist, nothing missing or after");
        /* talk's audio frames (1432) */
        static const uint8_t two[] = { 0, 0, 1, 0xFA, 14, 2, 3, 0, 0xD5, 0xD5, 0xD5,     /* A-law, 3 bytes */
                                       0, 0, 1, 0xFA, 10, 2, 2, 0, 0xFF, 0x7F };         /* mu-law, 2 */
        uint8_t code = 0, rate = 0;
        const uint8_t *d = NULL;
        size_t m = 0, t1 = netip_audio_frame(two, sizeof two, &code, &rate, &d, &m);
        CHECK(t1 == 11 && code == 14 && rate == 2 && m == 3 && d == two + 8, "an A-law frame: %zu, code %u, %zu bytes",
              t1, code, m);
        size_t t2 = netip_audio_frame(two + t1, sizeof two - t1, &code, &rate, &d, &m);
        CHECK(t2 == 10 && code == 10 && m == 2 && d[0] == 0xFF, "a mu-law frame after it: %zu, code %u", t2, code);
        static const uint8_t cut[] = { 0, 0, 1, 0xFA, 14, 2, 0x40, 0x01, 1, 2, 3 };       /* says 320, has 3 */
        CHECK(netip_audio_frame(cut, sizeof cut, &code, &rate, &d, &m) == sizeof cut && m == 3,
              "a frame longer than what came: cut to it (%zu)", m);
        static const uint8_t video[] = { 0, 0, 1, 0xFC, 0, 0, 0, 0 };
        CHECK(!netip_audio_frame(video, sizeof video, &code, &rate, &d, &m) && !netip_audio_frame(two, 7, &code, &rate, &d, &m),
              "not an audio frame, or too short: nothing taken");
    }
    {
        /* an event picture as an XM picture file, and back; its 0x1FE frame header */
        char pn[128];
        int pch = -1, ppic = 0;
        uint64_t pid = 0;
        time_t pt = 1796930000;
        size_t pl = netip_pic_name(pn, sizeof pn, 2, pt, 'N', 0x126d6e48ccc0ull, 1);
        CHECK(pl > 0 && netip_pic_parse(pn, &pch, &pid, &ppic) == 0 && pch == 2 && pid == 0x126d6e48ccc0ull && ppic == 1 &&
              strstr(pn, "[N][@126d6e48ccc0][1].jpg") && netip_pic_parse("/idea0/2026-12-11/001/x.h264", &pch, &pid, &ppic) < 0,
              "an event picture's XM file name, and back (%s)", pn);
        uint8_t fh[16];
        struct tm ptm;
        localtime_r(&pt, &ptm);
        netip_pic_head(fh, 1920, 1080, &ptm, 1234);
        struct tm back;
        netip_time_unpack(fh[8] | fh[9] << 8 | fh[10] << 16 | (uint32_t)fh[11] << 24, &back);
        CHECK(fh[3] == 0xfe && fh[6] == 240 && fh[7] == 135 && (fh[12] | fh[13] << 8) == 1234 && back.tm_min == ptm.tm_min &&
              back.tm_hour == ptm.tm_hour, "a picture's 0x1FE frame header: its size, length and time");
    }
    /* ... and back, for vigild's own AlarmInfo: each name read as the type it came from. */
    for (unsigned t = 0; t < CH_EV_TYPES; ++t) {
        unsigned bit = 1u << t;
        const char *n = netip_alarm_name(bit), *obj = netip_alarm_object(bit);
        unsigned back = obj ? netip_alarm_type(obj) : netip_alarm_type(n);
        CHECK(n && n[0] && (back == bit || (!strcmp(n, "VideoAnalyze") && back == CH_EV_OTHER)),
              "CH_EV bit %u: %s, read back as %#x", t, n ? n : "?", back);
    }
    {
        /* an animal: VideoMotion for stock clients, its ObjectType read back as an animal */
        static const char animal[] = "{\"Name\":\"AlarmInfo\",\"AlarmInfo\":{\"Channel\":0,\"Event\":\"VideoMotion\","
                                     "\"ObjectType\":\"animal\",\"Status\":\"Start\"}}";
        netip_alarm_t a;
        memset(&a, 0, sizeof a);
        int prc = netip_alarm_parse(animal, sizeof animal - 1, &a);
        CHECK(!strcmp(netip_alarm_name(CH_EV_ANIMAL), "VideoMotion") && prc == 0 && a.type == CH_EV_ANIMAL && a.what == CAM_EV_START,
              "an animal's AlarmInfo: VideoMotion with ObjectType animal, read as one (%#x)", a.type);
        /* another label on another event: the event's type (a person on a line crossed) */
        static const char line[] = "{\"AlarmInfo\":{\"Channel\":0,\"Event\":\"CrossLineDetect\",\"ObjectType\":\"human\",\"Status\":\"Start\"}}";
        memset(&a, 0, sizeof a);
        prc = netip_alarm_parse(line, sizeof line - 1, &a);
        CHECK(prc == 0 && a.type == CH_EV_LINE, "an ObjectType on a line crossed leaves it a line crossed (%#x)", a.type);
        /* a plate read: a pulse of a vehicle, its Stop nothing (a vehicle alarm held stays) */
        static const char ps[] = "{\"AlarmInfo\":{\"Channel\":0,\"Event\":\"PlateDetect\",\"CarPlate\":\"AB123C\",\"Status\":\"Start\"}}";
        static const char pe[] = "{\"AlarmInfo\":{\"Channel\":0,\"Event\":\"PlateDetect\",\"CarPlate\":\"AB123C\",\"Status\":\"Stop\"}}";
        netip_alarm_t b;
        memset(&a, 0, sizeof a);
        memset(&b, 0, sizeof b);
        int r1 = netip_alarm_parse(ps, sizeof ps - 1, &a), r2 = netip_alarm_parse(pe, sizeof pe - 1, &b);
        CHECK(r1 == 0 && r2 == 0 && a.type == CH_EV_VEHICLE && a.what == CAM_EV_PULSE && !a.plate_stop && b.plate_stop,
              "a plate read's PlateDetect: a vehicle's pulse, its Stop none (%d %d %d)", a.what, a.plate_stop, b.plate_stop);
    }
}

/* ---- AI pushes (ai_push.h) ------------------------------------------------------------------ */

/* A JPEG as far as its size goes: SOI, a SOF0 of w x h, filler, EOI. */
static uint8_t *fake_jpeg(int w, int h, size_t len)
{
    uint8_t *j = calloc(1, len);
    static const uint8_t app0[] = { 0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x04, 0x00, 0x00, 0xFF, 0xC0, 0x00, 0x11, 0x08 };
    memcpy(j, app0, sizeof app0);
    j[13] = (uint8_t)(h >> 8);
    j[14] = (uint8_t)h;
    j[15] = (uint8_t)(w >> 8);
    j[16] = (uint8_t)w;
    j[len - 2] = 0xFF;
    j[len - 1] = 0xD9;
    return j;
}

static void put32le(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }

/* A push record as the spec draws it: header, JPEG, `pad` bytes, JSON + NUL. */
static uint8_t *push_rec(const uint8_t *jpeg, size_t jl, const char *json, size_t pad, size_t *len)
{
    size_t sl = strlen(json) + 1;
    *len = AI_PUSH_HDR + jl + pad + sl;
    uint8_t *r = calloc(1, *len);
    put32le(r, (uint32_t)jl);
    put32le(r + 8, (uint32_t)sl);
    if (jl) memcpy(r + AI_PUSH_HDR, jpeg, jl);
    memcpy(r + AI_PUSH_HDR + jl + pad, json, sl);
    return r;
}

static const char k_push_old[] =
    "{\"Name\":\"OPIntelAnalysePushImg\",\"OPIntelAnalysePushImg\":{\"FaceDetectType\":\"VehicleDetection\","
    "\"EnterOrLeave\":0,\"PictureType\":\"jpg\",\"VehicleID\":\"track-0001\",\"Time\":\"2026-11-29 12:00:00\","
    "\"CarPlate\":\"ABC123\",\"CarPlateColor\":1,\"CarPlateAccuracy\":95.0,\"CarPlateX\":100,\"CarPlateY\":200,"
    "\"CarPlateWidth\":120,\"CarPlateHeight\":40,\"TCPTime\":\"20261129120000\"}}";
static const char k_push_new[] =
    "{\"Name\":\"OPIntelAnalysePushImg\",\"OPIntelAnalysePushImg\":{\"FaceDetectType\":\"VehicleDetection\","
    "\"VehicleID\":\"track-0002\",\"TCPTime\":\"20261129120001\",\"PlateCode\":\"XYZ789\",\"PlateType\":1,"
    "\"PlateRect\":{\"TopY\":20,\"LeftX\":10,\"Width\":60,\"Height\":30}}}";
static const char k_push_both[] =
    "{\"Name\":\"OPIntelAnalysePushImg\",\"OPIntelAnalysePushImg\":{\"FaceDetectType\":\"VehicleDetection\","
    "\"EnterOrLeave\":0,\"PictureType\":\"jpg\",\"VehicleID\":\"track-0001\",\"Time\":\"2026-11-29 12:00:00\","
    "\"CarPlate\":\"ABC123\",\"CarPlateColor\":0,\"CarPlateAccuracy\":95.0,\"CarPlateX\":100,\"CarPlateY\":200,"
    "\"CarPlateWidth\":120,\"CarPlateHeight\":40,\"TCPTime\":\"20261129120000\",\"PlateCode\":\"ABC123\","
    "\"PlateType\":1,\"PlateRect\":{\"TopY\":200,\"LeftX\":100,\"Width\":120,\"Height\":40}}}";

static void test_ai_push_parse(void)
{
    ai_push_t p;
    size_t need = 0;
    char sub[320];
    size_t sl = ai_push_sub_json(sub, sizeof sub, 0xB, 0, "CarPlate", "Start", AI_PIC_BOTH);
    CHECK(sl && !strcmp(sub, "{\"Name\":\"OPIntelAnalysePushImg\",\"SessionID\":\"0x0000000B\","
                             "\"OPIntelAnalysePushImg\":{\"Channel\":0,\"IntelType\":\"CarPlate\",\"Opr\":\"Start\","
                             "\"ImgTypeMsk\":3}}"),
          "the subscription: %s", sub);
    CHECK(ai_push_sub_json(sub, 20, 0xB, 0, "CarPlate", "Start", 3) == 0, "a subscription that does not fit");
    static const char ok[] = "{\"Name\":\"OPIntelAnalysePushImg\",\"SessionID\":\"0x0000000B\",\"Ret\":100}\n";
    CHECK(ai_push_ret(ok, sizeof ok) == 100 && ai_push_ret("{\"Ret\":607}", 11) == 607 && ai_push_ret("x", 1) < 0,
          "the answer's Ret");

    /* XM's old schema, the new one, both. */
    memset(&p, 0, sizeof p);
    CHECK(ai_push_json(k_push_old, strlen(k_push_old), &p) == 0 && p.kind == AI_KIND_PLATE &&
              !strcmp(p.plate, "ABC123") && p.color == 1 && p.conf == 95 && p.box.x == 100 && p.box.y == 200 &&
              p.box.w == 120 && p.box.h == 40 && !strcmp(p.object, "track-0001") &&
              !strcmp(p.cam_time, "2026-11-29 12:00:00") && p.enter == 0 && p.pic == 0 &&
              !strcmp(p.detect, "VehicleDetection"),
          "the old schema (%d %s %d %d box %d,%d %dx%d)", p.kind, p.plate, p.color, p.conf, p.box.x, p.box.y, p.box.w,
          p.box.h);
    memset(&p, 0, sizeof p);
    CHECK(ai_push_json(k_push_new, strlen(k_push_new), &p) == 0 && p.kind == AI_KIND_PLATE &&
              !strcmp(p.plate, "XYZ789") && p.color == -1 && p.conf == -1 && p.plate_type == 1 && p.box.x == 10 &&
              p.box.y == 20 && p.box.w == 60 && p.box.h == 30 && !strcmp(p.cam_time, "20261129120001"),
          "the new schema");
    memset(&p, 0, sizeof p);
    CHECK(ai_push_json(k_push_both, sizeof k_push_both, &p) == 0 && !strcmp(p.plate, "ABC123") && p.color == 0 &&
              p.box.w == 120 && !p.unconfirmed,
          "both schemas at once, with the NUL");
    /* OpenIPC majestic's guess for a vehicle none of whose reads was sure */
    static const char guess[] =
        "{\"Name\":\"OPIntelAnalysePushImg\",\"OPIntelAnalysePushImg\":{\"FaceDetectType\":\"VehicleDetection\","
        "\"VehicleID\":7,\"CarPlate\":\"P704XM125\",\"CarPlateAccuracy\":20.0,\"PlateCode\":\"P704XM125\","
        "\"PlateType\":1,\"PlateRect\":{\"TopY\":400,\"LeftX\":500,\"Width\":100,\"Height\":30},"
        "\"Unconfirmed\":true}}";
    memset(&p, 0, sizeof p);
    CHECK(ai_push_json(guess, strlen(guess), &p) == 0 && p.unconfirmed && p.conf == 20 && !strcmp(p.plate, "P704XM125"),
          "an unconfirmed plate over NETIP is marked (%d, %d)", p.unconfirmed, p.conf);
    static const char human[] = "{\"Name\":\"OPIntelAnalysePushImg\",\"OPIntelAnalysePushImg\":{\"FaceDetectType\":"
                                "\"HumanDetection\",\"ObjectID\":7,\"Rect\":{\"X\":5,\"Y\":6,\"W\":70,\"H\":180},"
                                "\"ImgType\":\"Target\",\"Confidence\":0.875}}";
    memset(&p, 0, sizeof p);
    CHECK(ai_push_json(human, strlen(human), &p) == 0 && p.kind == AI_KIND_HUMAN && !strcmp(p.object, "7") &&
              p.box.w == 70 && p.box.h == 180 && p.pic == AI_PIC_TARGET && p.conf == 88,
          "a person: numeric id, X/Y/W/H, a fraction for the confidence, the picture's kind said");
    static const char face[] = "{\"Name\":\"OPIntelAnalysePushImg\",\"OPIntelAnalysePushImg\":{\"FaceDetectType\":"
                               "\"FaceDetection\",\"PicType\":1}}";
    memset(&p, 0, sizeof p);
    CHECK(ai_push_json(face, strlen(face), &p) == 0 && p.kind == AI_KIND_FACE && p.pic == AI_PIC_FULL, "a face");
    static const char odd[] = "{\"Name\":\"OPIntelAnalysePushImg\",\"OPIntelAnalysePushImg\":{\"FaceDetectType\":"
                              "\"SmokeDetection\"}}";
    memset(&p, 0, sizeof p);
    CHECK(ai_push_json(odd, strlen(odd), &p) == 0 && p.kind == AI_KIND_NONE && !strcmp(p.detect, "SmokeDetection"),
          "an unknown type: no kind, its name kept to be said");
    CHECK(ai_push_json("{\"Name\":\"AlarmInfo\",\"AlarmInfo\":{}}", 33, &p) < 0 && ai_push_json("{", 1, &p) < 0,
          "not OPIntelAnalysePushImg's, not JSON");

    /* Whole records. */
    uint8_t *full = fake_jpeg(1920, 1080, 30000), *crop = fake_jpeg(120, 40, 2000);
    size_t rl;
    uint8_t *r = push_rec(full, 30000, k_push_old, AI_PUSH_PAD, &rl);
    CHECK(ai_push_looks(r, rl) && ai_push_parse(r, rl, &p, &need) == 0 && p.jpeg == r + AI_PUSH_HDR &&
              p.jpeg_len == 30000 && p.jpeg_w == 1920 && p.jpeg_h == 1080 && !strcmp(p.plate, "ABC123"),
          "a record: header, JPEG (%dx%d), padding, JSON", p.jpeg_w, p.jpeg_h);
    /* Every cut of it is a beginning, wanting more. */
    int cuts_ok = 1;
    for (size_t cut = AI_PUSH_HDR; cut < rl; cut += 997) {
        need = 0;
        if (ai_push_parse(r, cut, &p, &need) != 1 || need <= cut || need > rl) cuts_ok = 0;
    }
    CHECK(cuts_ok, "a truncated record asks for more, never more than it is");
    CHECK(ai_push_parse(r, 10, &p, &need) < 0 && !ai_push_looks(r, 10), "shorter than its header: not one");
    free(r);
    r = push_rec(crop, 2000, k_push_new, 0, &rl);
    CHECK(ai_push_parse(r, rl, &p, &need) == 0 && p.jpeg_w == 120 && p.jpeg_len == 2000 && !strcmp(p.plate, "XYZ789"),
          "no padding: the JSON right after the JPEG");
    free(r);
    r = push_rec(NULL, 0, k_push_new, AI_PUSH_PAD, &rl);
    CHECK(ai_push_parse(r, rl, &p, &need) == 0 && !p.jpeg, "no picture at all: the detection alone");
    free(r);
    uint8_t notjpeg[64] = { 1, 2, 3 };
    r = push_rec(notjpeg, sizeof notjpeg, k_push_new, AI_PUSH_PAD, &rl);
    CHECK(ai_push_parse(r, rl, &p, &need) == 0 && !p.jpeg && !strcmp(p.plate, "XYZ789"),
          "a picture that is not a JPEG left out, the rest kept");
    free(r);
    r = push_rec(crop, 2000, k_push_new, AI_PUSH_PAD, &rl);
    put32le(r, AI_PUSH_IMG_MAX + 1);
    CHECK(!ai_push_looks(r, rl) && ai_push_parse(r, rl, &p, &need) < 0, "a picture over 2 MiB: refused");
    put32le(r, 2000);
    put32le(r + 8, AI_PUSH_JSON_MAX + 1);
    CHECK(ai_push_parse(r, rl, &p, &need) < 0, "JSON over 64 KiB: refused");
    put32le(r + 8, (uint32_t)strlen(k_push_new) + 1);
    r[4] = 1;
    CHECK(ai_push_parse(r, rl, &p, &need) < 0, "a reserved word not 0: not a push");
    r[4] = 0;
    r[12] = 0xD7;
    CHECK(ai_push_looks(r, rl), "leftovers at 0x0C before a JPEG: a push");
    r[AI_PUSH_HDR] = 0;
    CHECK(!ai_push_looks(r, rl), "leftovers at 0x0C and no JPEG at 0x20: not a push");
    free(r);
    {
        /* A stock XM IPC's face (NT98566, V5.00.R02, measured): leftovers
         * from 0x0C to 0x20, the JPEG, the JSON at once with its "\n\0"
         * counted, on a claimed connection's msgid 3016. */
        static const char stock[] =
            "{ \"Name\" : \"OPIntelAnalysePushImg\", \"OPIntelAnalysePushImg\" : { \"AlgorithmVersion\" : 0, "
            "\"Clearness\" : 89, \"EnterOrLeave\" : 0, \"FaceDetectType\" : \"FaceDetection\", \"FaceID\" : 553, "
            "\"FaceSN\" : 553, \"OriginalCoordinates\" : { \"bottom\" : 6143, \"left\" : 2730, \"right\" : 6143, "
            "\"top\" : 2730 }, \"PictureType\" : \"jpg\", \"Time\" : \"2026-12-24 14:26:11\" } }\n";
        uint8_t *face_jpeg = fake_jpeg(48, 48, 1610);
        size_t jl = sizeof stock;                   /* with the "\n" and the NUL */
        rl = AI_PUSH_HDR + 1610 + jl;
        r = calloc(1, rl);
        put32le(r, 1610);
        put32le(r + 8, (uint32_t)jl);
        static const uint8_t left[20] = { 0xd7, 0xd7, 0xd4, 0xd7, 0xd4, 0xd7, 0xd7, 0xd7, 0xd7, 0xd7,
                                          0xd7, 0xd4, 0xd7, 0xd7, 0xd7, 0xd4, 0xd7, 0xd7, 0xd7, 0xd4 };
        memcpy(r + 12, left, sizeof left);
        memcpy(r + AI_PUSH_HDR, face_jpeg, 1610);
        memcpy(r + AI_PUSH_HDR + 1610, stock, jl);
        memset(&p, 0, sizeof p);
        CHECK(ai_push_looks(r, rl) && ai_push_parse(r, rl, &p, &need) == 0 && p.kind == AI_KIND_FACE &&
                  p.jpeg == r + AI_PUSH_HDR && p.jpeg_w == 48 && p.jpeg_h == 48 && !strcmp(p.object, "553") &&
                  p.enter == 0 && !strcmp(p.cam_time, "2026-12-24 14:26:11"),
              "a stock XM camera's record: leftovers in the header, no padding (%d %dx%d %s)", p.kind, p.jpeg_w,
              p.jpeg_h, p.object);
        need = 0;
        CHECK(ai_push_parse(r, AI_PUSH_HDR + 800, &p, &need) == 1 && need >= AI_PUSH_HDR + 1610,
              "... and cut short, how much more it needs (%zu)", need);
        free(r);
        free(face_jpeg);
        r = push_rec(crop, 2000, k_push_new, AI_PUSH_PAD, &rl);
    }
    memset(r + AI_PUSH_HDR + 2000, 'x', AI_PUSH_PAD + 4);
    CHECK(ai_push_parse(r, rl, &p, &need) < 0, "no JSON where it should be");
    free(r);
    static const char other[] = "{\"Name\":\"OPMonitor\",\"Ret\":100}";
    r = push_rec(crop, 2000, other, AI_PUSH_PAD, &rl);
    CHECK(ai_push_parse(r, rl, &p, &need) < 0, "another message's JSON: not a push");
    free(r);
    /* A media frame's first bytes (00 00 01 FC) are never taken for one. */
    uint8_t media[64] = { 0, 0, 1, 0xFC, 0x13, 25 };
    CHECK(!ai_push_looks(media, sizeof media), "a media frame is not a push");
    int w = 0, h = 0;
    CHECK(ai_jpeg_size(full, 30000, &w, &h) == 0 && w == 1920 && h == 1080 && ai_jpeg_size(notjpeg, 64, &w, &h) < 0,
          "JPEG sizes");
    free(full);
    free(crop);
    CHECK(netip_alarm_type("PlateDetect") == CH_EV_VEHICLE && netip_alarm_type("HumanDetect") == CH_EV_HUMAN &&
              netip_alarm_type("FaceDetect") == CH_EV_FACE,
          "NETIP alarms: PlateDetect, HumanDetect, FaceDetect");
}

typedef struct {
    int     n;
    ai_shot_t s[8];
    size_t  full_len[8], target_len[8], plate_len[8];
} shots_t;

static void shot_keep(void *user, const ai_shot_t *s)
{
    shots_t *k = user;
    if (k->n < 8) {
        k->s[k->n] = *s;
        k->s[k->n].full = k->s[k->n].target = k->s[k->n].plate = NULL;     /* the pair's, gone after this */
        k->full_len[k->n] = s->full ? s->full_len : 0;
        k->target_len[k->n] = s->target ? s->target_len : 0;
        k->plate_len[k->n] = s->plate ? s->plate_len : 0;
    }
    ++k->n;
}

static void push_of(ai_push_t *p, const char *json, const uint8_t *jpeg, size_t jl)
{
    memset(p, 0, sizeof *p);
    ai_push_json(json, strlen(json), p);
    p->jpeg = jpeg;
    p->jpeg_len = jl;
    ai_jpeg_size(jpeg, jl, &p->jpeg_w, &p->jpeg_h);
}

static void test_ai_push_pair(void)
{
    uint8_t *full = fake_jpeg(1920, 1080, 30000), *crop = fake_jpeg(120, 40, 2000);
    ai_pair_t pr;
    shots_t k;
    ai_push_t a, b;

    /* Frame then crop, nothing said: the larger is the frame. */
    ai_pair_init(&pr, AI_PIC_BOTH);
    memset(&k, 0, sizeof k);
    push_of(&a, k_push_old, full, 30000);
    push_of(&b, k_push_old, crop, 2000);
    ai_pair_add(&pr, &a, 1000, shot_keep, &k);
    CHECK(k.n == 0, "the first picture waits for its twin");
    ai_pair_add(&pr, &b, 1100, shot_keep, &k);
    CHECK(k.n == 1 && k.full_len[0] == 30000 && k.target_len[0] == 2000 && k.s[0].full_w == 1920 &&
              k.s[0].target_w == 120 && !strcmp(k.s[0].meta.plate, "ABC123"),
          "frame then crop: one detection, both pictures (%d)", k.n);
    /* Crop first. */
    memset(&k, 0, sizeof k);
    ai_pair_add(&pr, &b, 2000, shot_keep, &k);
    ai_pair_add(&pr, &a, 2050, shot_keep, &k);
    CHECK(k.n == 1 && k.full_len[0] == 30000 && k.target_len[0] == 2000, "crop then frame: the same");
    /* Two vehicles interleaved, each by its id. */
    memset(&k, 0, sizeof k);
    ai_push_t c, d;
    push_of(&c, k_push_new, full, 30000);
    push_of(&d, k_push_new, crop, 2000);
    ai_pair_add(&pr, &a, 3000, shot_keep, &k);
    ai_pair_add(&pr, &c, 3010, shot_keep, &k);
    ai_pair_add(&pr, &d, 3020, shot_keep, &k);
    ai_pair_add(&pr, &b, 3030, shot_keep, &k);
    CHECK(k.n == 2 && !strcmp(k.s[0].meta.plate, "XYZ789") && k.target_len[0] == 2000 &&
              !strcmp(k.s[1].meta.plate, "ABC123") && k.full_len[1] == 30000 && k.target_len[1] == 2000,
          "two vehicles' pictures interleaved: paired by their ids (%d)", k.n);
    /* The twin never comes: the picture alone after AI_PAIR_MS, a frame by its box. */
    memset(&k, 0, sizeof k);
    ai_pair_add(&pr, &a, 5000, shot_keep, &k);
    ai_pair_due(&pr, 5000 + AI_PAIR_MS - 1, shot_keep, &k);
    CHECK(k.n == 0, "still waiting");
    ai_pair_due(&pr, 5000 + AI_PAIR_MS, shot_keep, &k);
    CHECK(k.n == 1 && k.full_len[0] == 30000 && k.target_len[0] == 0,
          "alone after %d ms, the frame (much larger than the plate's box)", AI_PAIR_MS);
    memset(&k, 0, sizeof k);
    ai_pair_add(&pr, &b, 6000, shot_keep, &k);
    ai_pair_flush(&pr, shot_keep, &k);
    CHECK(k.n == 1 && k.target_len[0] == 2000 && k.full_len[0] == 0, "a crop alone (the box's size): the target");
    /* The kind said by a field beats the sizes. */
    static const char said_full[] = "{\"Name\":\"OPIntelAnalysePushImg\",\"OPIntelAnalysePushImg\":{\"FaceDetectType\":"
                                    "\"HumanDetection\",\"ObjectID\":\"p1\",\"ImgType\":1}}";
    static const char said_tgt[] = "{\"Name\":\"OPIntelAnalysePushImg\",\"OPIntelAnalysePushImg\":{\"FaceDetectType\":"
                                   "\"HumanDetection\",\"ObjectID\":\"p1\",\"ImgType\":2}}";
    memset(&k, 0, sizeof k);
    push_of(&a, said_tgt, full, 30000);
    push_of(&b, said_full, crop, 2000);
    ai_pair_add(&pr, &a, 7000, shot_keep, &k);
    ai_pair_add(&pr, &b, 7001, shot_keep, &k);
    CHECK(k.n == 1 && k.full_len[0] == 2000 && k.target_len[0] == 30000 && k.s[0].meta.kind == AI_KIND_HUMAN,
          "ImgType says which, whatever the sizes");
    /* Two frames of one object in a row: the first is complete as it is. */
    memset(&k, 0, sizeof k);
    ai_pair_add(&pr, &b, 8000, shot_keep, &k);
    ai_pair_add(&pr, &b, 8100, shot_keep, &k);
    CHECK(k.n == 1 && k.full_len[0] == 2000 && k.target_len[0] == 0, "a second frame starts a new detection");
    ai_pair_flush(&pr, NULL, NULL);
    /* A plate's own picture (ImgType 3), asked for: with the two. */
    {
        uint8_t *own = fake_jpeg(128, 64, 1500);
        ai_push_t t[3];
        char js[3][256];
        const uint8_t *j[3] = { full, crop, own };
        size_t l[3] = { 30000, 2000, 1500 };
        for (int i = 0; i < 3; ++i) {
            snprintf(js[i], sizeof js[i], "{\"Name\":\"OPIntelAnalysePushImg\",\"OPIntelAnalysePushImg\":{\"FaceDetectType\":"
                     "\"VehicleDetection\",\"VehicleID\":\"v1\",\"CarPlate\":\"ABC123\",\"ImgType\":%d}}", i + 1);
            push_of(&t[i], js[i], j[i], l[i]);
        }
        CHECK(t[2].pic == AI_PIC_PLATE, "ImgType 3: the plate");
        static const int order[4][3] = { { 0, 1, 2 }, { 2, 1, 0 }, { 0, 2, 1 }, { 1, 2, 0 } };
        for (int o = 0; o < 4; ++o) {
            ai_pair_plate(&pr, 1);
            memset(&k, 0, sizeof k);
            for (int i = 0; i < 3; ++i) {
                CHECK(k.n == 0, "waits for all three");
                ai_pair_add(&pr, &t[order[o][i]], 8200 + i, shot_keep, &k);
            }
            CHECK(k.n == 1 && k.full_len[0] == 30000 && k.target_len[0] == 2000 && k.plate_len[0] == 1500 &&
                      k.s[0].plate_w == 128 && k.s[0].plate_h == 64,
                  "order %d: one detection, three pictures (%d)", o, k.n);
        }
        /* it has sent one: waited for the next time too, however long none comes */
        memset(&k, 0, sizeof k);
        for (int r = 0; r < 2; ++r) {
            ai_pair_add(&pr, &t[0], 9000 + r * 5000, shot_keep, &k);
            ai_pair_add(&pr, &t[1], 9001 + r * 5000, shot_keep, &k);
            CHECK(k.n == r, "the third waited for");
            ai_pair_due(&pr, 9000 + r * 5000 + AI_PAIR_MS, shot_keep, &k);
            CHECK(k.n == r + 1 && !k.plate_len[r] && k.target_len[r] == 2000, "and given up after %d ms", AI_PAIR_MS);
        }
        /* a camera that never does: only its first plate waits */
        ai_pair_plate(&pr, 1);
        memset(&k, 0, sizeof k);
        ai_pair_add(&pr, &t[0], 20000, shot_keep, &k);
        ai_pair_add(&pr, &t[1], 20001, shot_keep, &k);
        CHECK(k.n == 0, "not known yet: waited for");
        ai_pair_due(&pr, 20000 + AI_PAIR_MS, shot_keep, &k);
        ai_pair_add(&pr, &t[0], 25000, shot_keep, &k);
        ai_pair_add(&pr, &t[1], 25001, shot_keep, &k);
        CHECK(k.n == 2 && k.full_len[1] == 30000 && k.target_len[1] == 2000, "it sends two: the next at once (%d)", k.n);
        /* a person has no such picture: never waited for */
        ai_pair_plate(&pr, 1);
        memset(&k, 0, sizeof k);
        ai_pair_add(&pr, &a, 26000, shot_keep, &k);
        ai_pair_add(&pr, &b, 26001, shot_keep, &k);
        CHECK(k.n == 1, "a person's two pictures: at once");
        /* alone, it is neither the frame nor the target */
        memset(&k, 0, sizeof k);
        ai_pair_add(&pr, &t[2], 27000, shot_keep, &k);
        ai_pair_flush(&pr, shot_keep, &k);
        CHECK(k.n == 1 && k.plate_len[0] == 1500 && !k.full_len[0] && !k.target_len[0], "the plate's picture alone");
        /* a mask that comes back is no ImgType */
        static const char msk[] = "{\"Name\":\"OPIntelAnalysePushImg\",\"OPIntelAnalysePushImg\":{\"FaceDetectType\":"
                                  "\"VehicleDetection\",\"CarPlate\":\"ABC123\",\"ImgTypeMsk\":3}}";
        push_of(&t[0], msk, full, 30000);
        CHECK(t[0].pic == 0, "ImgTypeMsk 3 says not which picture");
        ai_pair_plate(&pr, 0);
        free(own);
    }
    /* No box in pixels (a stock XM IPC's face: OriginalCoordinates in
     * 0..8191), one picture alone: a crop under QVGA is the target, a
     * picture as large as a frame the frame. */
    static const char stock_face[] = "{\"Name\":\"OPIntelAnalysePushImg\",\"OPIntelAnalysePushImg\":{\"FaceDetectType\":"
                                     "\"FaceDetection\",\"FaceID\":553,\"OriginalCoordinates\":{\"bottom\":6143,"
                                     "\"left\":2730,\"right\":6143,\"top\":2730}}}";
    uint8_t *face = fake_jpeg(48, 48, 1610);
    memset(&k, 0, sizeof k);
    push_of(&a, stock_face, face, 1610);
    CHECK(!a.box.w, "OriginalCoordinates are no box in pixels");
    ai_pair_add(&pr, &a, 8500, shot_keep, &k);
    ai_pair_due(&pr, 8500 + AI_PAIR_MS, shot_keep, &k);
    CHECK(k.n == 1 && k.target_len[0] == 1610 && k.full_len[0] == 0 && k.s[0].meta.kind == AI_KIND_FACE,
          "a stock face's crop alone: the target (%zu %zu)", k.full_len[0], k.target_len[0]);
    memset(&k, 0, sizeof k);
    push_of(&a, stock_face, full, 30000);
    ai_pair_add(&pr, &a, 8600, shot_keep, &k);
    ai_pair_flush(&pr, shot_keep, &k);
    CHECK(k.n == 1 && k.full_len[0] == 30000 && k.target_len[0] == 0, "a frame alone, no box: the frame");
    {
        /* The same face entering and leaving, a crop each time (measured:
         * 48x48 to 96x96): the clearer kept as the target, no frame. */
        uint8_t *face2 = fake_jpeg(96, 96, 3000);
        static const int clear[3][2] = { { 89, 60 }, { 60, 89 }, { 70, 70 } };
        static const size_t want[3] = { 1610, 3000, 3000 };
        for (int i = 0; i < 3; ++i) {
            char js[2][256];
            for (int j = 0; j < 2; ++j)
                snprintf(js[j], sizeof js[j], "{\"Name\":\"OPIntelAnalysePushImg\",\"OPIntelAnalysePushImg\":{"
                         "\"Clearness\":%d,\"EnterOrLeave\":%d,\"FaceDetectType\":\"FaceDetection\",\"FaceID\":553}}",
                         clear[i][j], j);
            memset(&k, 0, sizeof k);
            push_of(&a, js[0], face, 1610);
            push_of(&b, js[1], face2, 3000);
            ai_pair_add(&pr, &a, 8700, shot_keep, &k);
            ai_pair_add(&pr, &b, 8900, shot_keep, &k);
            CHECK(k.n == 1 && k.target_len[0] == want[i] && k.full_len[0] == 0,
                  "two crops of a face, clearness %d and %d: one target, no frame (%d, %zu %zu)", clear[i][0], clear[i][1],
                  k.n, k.full_len[0], k.target_len[0]);
        }
        free(face2);
    }
    free(face);
    /* Only the frame asked for: nothing waits. */
    ai_pair_init(&pr, AI_PIC_FULL);
    memset(&k, 0, sizeof k);
    push_of(&a, k_push_old, crop, 2000);
    ai_pair_add(&pr, &a, 9000, shot_keep, &k);
    CHECK(k.n == 1 && k.full_len[0] == 2000, "one picture asked: given at once, as what was asked");
    /* More detections than slots: the oldest goes out first. */
    ai_pair_init(&pr, AI_PIC_BOTH);
    memset(&k, 0, sizeof k);
    char js[256];
    for (int i = 0; i < AI_PAIR_SLOTS + 1; ++i) {
        snprintf(js, sizeof js, "{\"Name\":\"OPIntelAnalysePushImg\",\"OPIntelAnalysePushImg\":{\"FaceDetectType\":"
                                "\"HumanDetection\",\"ObjectID\":\"o%d\"}}", i);
        push_of(&a, js, full, 30000);
        ai_pair_add(&pr, &a, 10000 + i, shot_keep, &k);
    }
    CHECK(k.n == 1 && !strcmp(k.s[0].meta.object, "o0"), "no room: the oldest held goes on alone");
    ai_pair_flush(&pr, NULL, NULL);
    free(full);
    free(crop);
}

/* ---- a NETIP control connection's reading (netip_ctl.c) --------------------------------- */

/* One NETIP message, header and body, into `out`; its length. */
static size_t netip_msg(uint8_t *out, int msgid, uint8_t total, uint8_t cur, const char *body, uint32_t len)
{
    netip_hdr_t h = { .session = 0x77, .total = total, .cur = cur, .msgid = (uint16_t)msgid, .len = len };
    netip_hdr_put(out, &h);
    if (body) memcpy(out + NETIP_HDR_LEN, body, len);
    return NETIP_HDR_LEN + (body ? len : 0);
}

static void test_netip_ctl(void)
{
    /* The length check without the sum that wraps: on a 32-bit board
     * 1 + 0xFFFFFFFF is 0, and a 0-byte buffer took 4 GiB of the camera's
     * bytes. The sizes as size_t's limits make the same wrap here. */
    CHECK(netip_len_fits(0, 100, 256) && netip_len_fits(156, 100, 256) && !netip_len_fits(157, 100, 256),
          "fits: up to the limit");
    CHECK(!netip_len_fits(1, 0xFFFFFFFFu, 256u << 10), "a length near 4 GiB after a fragment");
    CHECK(!netip_len_fits(SIZE_MAX, 1, 256u << 10) && !netip_len_fits(SIZE_MAX - 9, 10, SIZE_MAX - 5),
          "a sum that wraps is not room");

    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) return;
    netip_ctl_t c;
    char err[128];
    CHECK(netip_ctl_init(&c, CAM("netip://admin:@cam/"), NULL, err, sizeof err) == 0, "init: %s", err);
    c.fd = sv[0];
    static uint8_t m[8192];
    /* A keepalive's answer cut by TCP: its header and part of its body
     * are dropped now, the rest when the next call reads. */
    static const char ka[] = "{ \"Name\" : \"KeepAlive\", \"Ret\" : 100, \"SessionID\" : \"0x00000077\" }\n";
    size_t n = netip_msg(m, NETIP_KEEPALIVE + 1, 0, 0, ka, (uint32_t)strlen(ka));
    if (write(sv[1], m, NETIP_HDR_LEN + 7) != NETIP_HDR_LEN + 7) return;
    CHECK(netip_ctl_drain(&c, err, sizeof err) == 0 && c.fd >= 0, "drained a part: %s", err);
    if (write(sv[1], m + NETIP_HDR_LEN + 7, n - NETIP_HDR_LEN - 7) < 0) return;
    static const char ans[] = "{ \"Name\" : \"x\", \"Ret\" : 100 }\n";
    n = netip_msg(m, NETIP_CONFIG_GET + 1, 0, 0, ans, (uint32_t)strlen(ans));
    if (write(sv[1], m, n) != (ssize_t)n) return;
    cJSON *doc = netip_ctl_call(&c, NETIP_CONFIG_GET, "{}", err, sizeof err);
    CHECK(doc && netip_ctl_ret(doc) == 100, "the answer after a keepalive's split reply: %s", doc ? "" : err);
    cJSON_Delete(doc);
    /* A split one whose second header says almost 4 GiB: refused, the
     * connection dropped, nothing written past a buffer. */
    n = netip_msg(m, NETIP_CONFIG_GET + 1, 2, 0, "{", 1);
    n += netip_msg(m + n, NETIP_CONFIG_GET + 1, 2, 1, NULL, 0xFFFFFFFFu);
    memset(m + n, 'x', 4096);
    if (write(sv[1], m, n + 4096) != (ssize_t)(n + 4096)) return;
    doc = netip_ctl_call(&c, NETIP_CONFIG_GET, "{}", err, sizeof err);
    CHECK(!doc && c.fd < 0, "a length past the answer's limit: refused (%s)", err);
    cJSON_Delete(doc);
    close(sv[1]);
}

/* Many questions at once, against a camera of the test's own: `mode` 0
 * answers in order but never "B" and refuses "C" without its name, 1 takes
 * only the first of what it reads at once, 2 closes at "B". */
typedef struct {
    int fd, mode, asked;
} ask_cam_t;

static void *ask_cam(void *arg)
{
    ask_cam_t *a = arg;
    static uint8_t m[4096], in[8192];
    for (;;) {
        ssize_t n = recv(a->fd, in, sizeof in, 0);
        if (n <= 0) break;
        for (size_t o = 0; o + NETIP_HDR_LEN <= (size_t)n;) {
            netip_hdr_t h;
            if (netip_hdr_get(in + o, &h) < 0 || o + NETIP_HDR_LEN + h.len > (size_t)n) break;
            const char *b = (const char *)in + o + NETIP_HDR_LEN, *nm = strstr(b, "\"Name\":\"");
            char name = nm ? nm[8] : '?', out[160];
            o += NETIP_HDR_LEN + h.len;
            ++a->asked;
            if (name == 'B' && a->mode == 2) goto end;
            if (name == 'B' && !a->mode) continue;
            if (name == 'C') snprintf(out, sizeof out, "{\"Ret\":607}\n");
            else snprintf(out, sizeof out, "{\"Name\":\"%c\",\"Ret\":100,\"%c\":{\"id\":%d}}\n", name, name, h.msgid);
            size_t len = netip_msg(m, h.msgid + 1, 0, 0, out, (uint32_t)strlen(out));
            if (send(a->fd, m, len, MSG_NOSIGNAL) != (ssize_t)len) goto end;
            if (a->mode == 1) break;
        }
        usleep(20000);                  /* what is asked meanwhile comes in one read */
    }
end:
    shutdown(a->fd, SHUT_RDWR);
    return NULL;
}

static void test_netip_ask(void)
{
    for (int mode = 0; mode < 3; ++mode) {
        int sv[2];
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) return;
        netip_ctl_t c;
        char err[128] = "";
        CHECK(netip_ctl_init(&c, CAM("netip://admin:@cam/"), NULL, err, sizeof err) == 0, "init: %s", err);
        c.fd = sv[0];
        ask_cam_t cam = { .fd = sv[1], .mode = mode };
        pthread_t t;
        if (pthread_create(&t, NULL, ask_cam, &cam)) return;
        netip_ask_t q[] = { { .id = 1042, .name = "A" }, { .id = 1360, .name = "C" }, { .id = 1360, .name = "B" },
                            { .id = 1360, .name = "D" }, { .id = 1042, .name = "E" } };
        int rc = netip_ctl_ask(&c, q, 5, err, sizeof err);
        CHECK(rc == 0, "asked together (%d): %s", mode, err);
        for (int i = 0; i < 5; ++i) {
            const cJSON *id = cJSON_GetObjectItemCaseSensitive(q[i].v, "id");
            CHECK(!q[i].v || (q[i].got == NETIP_ASK_GOT && id && id->valueint == q[i].id), "%s is its own answer (%d)",
                  q[i].name, mode);
        }
        if (mode == 0) {
            CHECK(q[0].v && q[3].v && q[4].v, "answered: three values");
            CHECK(q[2].got == NETIP_ASK_SILENT && !q[2].v, "one never answered is told so, not waited 4 s for (%d)", q[2].got);
            CHECK(q[1].got == NETIP_ASK_GOT && q[1].ret == 607, "a refusal without a name is the right one's (%d, %d)",
                  q[1].got, q[1].ret);
            CHECK(c.fd >= 0, "still connected");
            /* The one never answered, alone: known in two rounds. */
            netip_ask_t b[] = { { .id = 1360, .name = "B" } };
            struct timespec t0, t1;
            clock_gettime(CLOCK_MONOTONIC, &t0);
            CHECK(netip_ctl_ask(&c, b, 1, err, sizeof err) == 0 && b[0].got == NETIP_ASK_SILENT, "alone: told so too (%d)",
                  b[0].got);
            clock_gettime(CLOCK_MONOTONIC, &t1);
            CHECK(t1.tv_sec - t0.tv_sec < 3, "... without the 4 s an answer may take");
        } else {
            CHECK(q[0].got == NETIP_ASK_GOT && q[4].got == NETIP_ASK_NOT && c.fd < 0,
                  "one that does not take them together (%d): the rest to be asked by themselves", mode);
            for (int i = 0; i < 5; ++i) CHECK(q[i].got != NETIP_ASK_SILENT, "nothing said of %s (%d)", q[i].name, mode);
        }
        for (int i = 0; i < 5; ++i) cJSON_Delete(q[i].v);
        netip_ctl_close(&c);
        pthread_join(t, NULL);
        close(sv[1]);
    }
}

static void test_netip_server_proto(void)
{
    /* The header. */
    uint8_t b[NETIP_HDR_LEN];
    netip_hdr_t h = { .version = 1, .session = 0x1234ABCD, .seq = 7, .total = 3, .cur = 1, .msgid = 1412,
                      .len = 8192 }, g;
    netip_hdr_put(b, &h);
    CHECK(b[0] == 0xff && b[14] == (1412 & 255) && b[15] == 1412 >> 8 && b[12] == 3 && b[16] == 0 && b[17] == 0x20,
          "header bytes");
    CHECK(netip_hdr_get(b, &g) == 0 && g.version == 1 && g.session == h.session && g.seq == 7 && g.total == 3 &&
          g.cur == 1 && g.msgid == 1412 && g.len == 8192, "header round trip");
    b[0] = 0;
    CHECK(netip_hdr_get(b, &g) < 0, "not NETIP without 0xFF");

    /* XM's packed time. */
    struct tm t = { .tm_year = 126, .tm_mon = 10, .tm_mday = 27, .tm_hour = 23, .tm_min = 59, .tm_sec = 58 }, u;
    netip_time_unpack(netip_time_pack(&t), &u);
    CHECK(u.tm_year == 126 && u.tm_mon == 10 && u.tm_mday == 27 && u.tm_hour == 23 && u.tm_min == 59 &&
          u.tm_sec == 58, "time round trip");
    struct tm doc = { .tm_year = 109, .tm_mon = 1, .tm_mday = 13, .tm_hour = 12, .tm_min = 3, .tm_sec = 12 };
    CHECK(netip_time_pack(&doc) == (12u | 3u << 6 | 12u << 12 | 13u << 17 | 2u << 22 | 9u << 26), "time layout");

    uint32_t sid;
    CHECK(netip_session_parse("0x0000000B", &sid) == 0 && sid == 11 && netip_session_parse("x", &sid) < 0,
          "session ids");
    CHECK(netip_stream_type("Main") == 0 && netip_stream_type("Extra1") == 1 && netip_stream_type("Extra") == 1 &&
          netip_stream_type("Sub") == 1 && netip_stream_type("Fourth") < 0, "stream types");

    /* Frames, through source_netip's parser. */
    uint8_t head[NETIP_FRAME_HEAD];
    CHECK(netip_frame_head(head, 1, VG_CODEC_NONE, 640, 360, 25, &t, 10) == 0, "no codec, no frame");
    size_t n = 20000, hl;
    uint8_t *key = malloc(n), *p = malloc(5000);
    for (size_t i = 0; i < n; ++i) key[i] = (uint8_t)(i * 7 + 3);
    memcpy(key, "\0\0\0\1\x40\x01", 6);                /* VPS ... */
    for (size_t i = 0; i < 5000; ++i) p[i] = (uint8_t)(i * 13 + 1);
    memcpy(p, "\0\0\0\1\x02\x01", 6);                  /* a TRAIL_R slice */
    source_t *src = source_create(CAM("netip://admin:x@127.0.0.1/"), 0);
    CHECK(src != NULL, "a NETIP source to parse with");
    if (!src) return;
    emitted_t e = { 0 };
    hl = netip_frame_head(head, 1, VG_CODEC_H265, 2560, 1440, 25, &t, (uint32_t)n);
    CHECK(hl == 16 && head[3] == 0xfc && head[4] == 0x13 && head[5] == 25 && head[6] == (320 & 255) &&
          head[7] == 180, "a 2560x1440 H.265 I-frame header: codec byte 0x13 (%02x)", head[4]);
    send_frame(src, head, hl, key, n, &e);
    hl = netip_frame_head(head, 0, VG_CODEC_H265, 2560, 1440, 25, &t, 5000);
    CHECK(hl == 8 && head[3] == 0xfd, "a P-frame header");
    send_frame(src, head, hl, p, 5000, &e);
    CHECK(e.n == 2 && e.au[0].codec == VG_CODEC_H265 && e.au[0].key && e.au[0].len == n &&
          !memcmp(e.au[0].data, key, n) && e.au[1].codec == VG_CODEC_H265 && !e.au[1].key &&
          e.au[1].len == 5000 && !memcmp(e.au[1].data, p, 5000), "H.265 read back as sent (%d)", e.n);
    for (int i = 0; i < e.n; ++i) free(e.data[i]);
    memset(&e, 0, sizeof e);
    hl = netip_frame_head(head, 1, VG_CODEC_H264, 3840, 2160, 30, &t, 9000);
    CHECK(head[4] == (2 | 1 << 4 | 1 << 6) && head[6] == (480 & 255) && head[7] == (270 & 255),
          "3840x2160 H.264: 0x%02x", head[4]);
    key[4] = 0x67;
    send_frame(src, head, hl, key, 9000, &e);
    CHECK(e.n == 1 && e.au[0].codec == VG_CODEC_H264 && e.au[0].key && e.au[0].len == 9000 &&
          !memcmp(e.au[0].data, key, 9000), "H.264 read back as sent");
    for (int i = 0; i < e.n; ++i) free(e.data[i]);

    /* A frame header inside a picture: OpenIPC majestic before
     * OpenIPC/majestic#470 could send an audio frame between two of a
     * picture's 8 KiB messages under CPU load. The source has no audio
     * consumer here; what matters is the picture. */
    {
        enum { PIC = 20000 };
        uint8_t *f = malloc(16 + PIC), am[8 + 600];
        hl = netip_frame_head(f, 1, VG_CODEC_H265, 800, 448, 25, &t, PIC);
        key[4] = 0x40;
        memcpy(f + hl, key, PIC);
        const size_t fl = hl + PIC;
        memset(am, 0xD5, sizeof am);
        memcpy(am, "\0\0\1\xFA\x0E\x02", 6);
        /* an audio frame that fits its message, after the second chunk:
         * taken out, the picture whole and not flagged */
        memset(&e, 0, sizeof e);
        am[6] = 320 & 255;
        am[7] = 320 >> 8;
        netip_media_feed(src, f, 8192, collect, &e);
        netip_media_feed(src, f + 8192, 8192, collect, &e);
        netip_media_feed(src, am, 8 + 320, collect, &e);
        netip_media_feed(src, f + 16384, fl - 16384, collect, &e);
        CHECK(e.n == 1 && e.au[0].key && e.au[0].len == PIC && !memcmp(e.au[0].data, key, PIC) &&
                  !e.au[0].discont, "audio inside a picture: the picture whole (%d)", e.n);
        for (int i = 0; i < e.n; ++i) free(e.data[i]);
        /* cut by the next picture's header: the cut one dropped, the next
         * flagged (au_norm then waits for a keyframe), the one after not */
        memset(&e, 0, sizeof e);
        netip_media_feed(src, f, 8192, collect, &e);
        hl = netip_frame_head(head, 0, VG_CODEC_H265, 800, 448, 25, &t, 5000);
        send_frame(src, head, hl, p, 5000, &e);
        send_frame(src, head, hl, p, 5000, &e);
        CHECK(e.n == 2 && !e.au[0].key && e.au[0].len == 5000 && e.au[0].discont && !e.au[1].discont,
              "a cut picture dropped, the next flagged (%d)", e.n);
        for (int i = 0; i < e.n; ++i) free(e.data[i]);
        /* an audio frame longer than its message inside a picture: its rest
         * cannot be told from the picture's, so the picture is given up,
         * its leftovers skipped, and the next picture flagged */
        memset(&e, 0, sizeof e);
        am[6] = 600 & 255;
        am[7] = 600 >> 8;
        netip_media_feed(src, f, 8192, collect, &e);
        netip_media_feed(src, am, 308, collect, &e);
        netip_media_feed(src, am + 308, sizeof am - 308, collect, &e);
        netip_media_feed(src, f + 8192, 8192, collect, &e);
        netip_media_feed(src, f + 16384, fl - 16384, collect, &e);
        CHECK(e.n == 0, "split audio inside a picture: the picture not emitted (%d)", e.n);
        send_frame(src, head, hl, p, 5000, &e);
        CHECK(e.n == 1 && e.au[0].len == 5000 && e.au[0].discont, "and the next picture flagged");
        for (int i = 0; i < e.n; ++i) free(e.data[i]);
        free(f);
    }
    source_destroy(src);
    free(key);
    free(p);

    /* The search answer the server gives, as the camera search reads it. */
    disc_device_t d = { 0 }, r;
    snprintf(d.ip, sizeof d.ip, "192.168.1.10");
    snprintf(d.mask, sizeof d.mask, "255.255.255.0");
    snprintf(d.gateway, sizeof d.gateway, "192.168.1.1");
    snprintf(d.mac, sizeof d.mac, "02:00:00:00:00:42");
    snprintf(d.serial, sizeof d.serial, "0000020000000042");
    snprintf(d.name, sizeof d.name, "nvr");
    snprintf(d.version, sizeof d.version, "V26.12.27.vigil");
    d.netip_port = 34567;
    d.http_port = 80;
    d.channels = 9;
    uint8_t pkt[1024];
    size_t pl = disc_netip_reply(pkt, sizeof pkt, &d);
    CHECK(pl > 20 && pl <= 1024 && disc_netip_parse(pkt, pl, &r) == 0 && !strcmp(r.ip, "192.168.1.10") &&
          !strcmp(r.mask, "255.255.255.0") && !strcmp(r.gateway, "192.168.1.1") && !strcmp(r.mac, d.mac) &&
          !strcmp(r.serial, d.serial) && r.netip_port == 34567 && r.channels == 9 && !strcmp(r.name, "nvr"),
          "search answer round trip (%zu bytes)", pl);
    uint8_t q[32];
    CHECK(disc_netip_is_search(q, disc_netip_search(q, sizeof q)) && !disc_netip_is_search(pkt, pl), "a search");
    CHECK(disc_netip_reply(pkt, 100, &d) == 0, "too small a buffer");
}

static int status_is(int ch, ch_state_t want, int *live)
{
    channel_status_t st;
    channels_status(ch, &st);
    if (live) *live = st.live;
    return st.status == want;
}

/* The field report: a tile showing a camera's sub-stream said "No video"
 * while its main stream failed. The tile follows the stream on screen;
 * the main stream's state is said on its own. */
static void test_channel_stream_states(void)
{
    int port = cam_start("majestic_1080p.h265", "testsrc_640x360.h264");
    if (!port) return;
    char url[64], name[40];
    snprintf(url, sizeof url, "netip://127.0.0.1:%d/?ch=0&stream=main", port);
    g_cam.title = "Front door";
    g_cam.refuse[0] = 1;
    g_fake_caps.dec_shown_only = 1;
    g_dec_slots = 2;
    channels_set_screen(1280, 720);
    vg_rect_t quad[CHANNEL_MAX] = { { 0, 40, 640, 300 } };
    vg_rect_t full[CHANNEL_MAX] = { { 0, 40, 1280, 600 } };
    channels_config_t cc = { .cams = { CAM(url) }, .n = 1, .seg_secs = 60 };
    CHECK(channels_start(&cc, quad) == 0, "start");

    /* 2x2, the main stream refused: the sub-stream plays, the tile is live. */
    WAIT_FOR(view_is(0, "sub", 640), 5000);
    channel_status_t st;
    WAIT_FOR((channels_status(0, &st), st.main_status == CH_ERROR), 3000);
    channels_status(0, &st);
    CHECK(view_is(0, "sub", 640) && st.status == CH_LIVE && st.live,
          "sub-stream on screen, main refused: live (%s '%s')", ch_state_name(st.status), st.state);
    CHECK(st.main_status == CH_ERROR && strstr(st.main_state, "monitor refused (Ret 103)") &&
              st.sub_status == CH_LIVE, "the main stream's failure is its own (%s '%s', sub %s)",
          ch_state_name(st.main_status), st.main_state, ch_state_name(st.sub_status));
    /* No name configured: the camera's. */
    CHECK(!strcmp(st.title, "Front door") && !strcmp(st.name, "Front door"), "the camera's name: '%s' '%s'",
          st.title, st.name);

    /* Full screen: the main stream never comes to take over, so the
     * sub-stream, connected all along, keeps the picture up; the main
     * stream's failure is still said as its own. */
    channels_set_tiles(full);
    usleep(1500 * 1000);
    channels_status(0, &st);
    CHECK(st.status == CH_LIVE && st.decoding && !strcmp(st.view, "sub") && st.sub_status == CH_LIVE &&
              st.main_status == CH_ERROR && strstr(st.main_state, "monitor refused"),
          "full screen, main refused: the sub-stream's picture stays (%s '%s', view '%s', main %s)",
          ch_state_name(st.status), st.state, st.view, ch_state_name(st.main_status));

    /* A configured name wins over the camera's. */
    cc.names[0] = "Gate";
    CHECK(channels_apply(&cc) == 0, "rename");
    channels_status(0, &st);
    CHECK(!strcmp(st.name, "Gate") && !strcmp(st.title, "Front door"), "configured name: '%s' (title '%s')",
          st.name, st.title);
    /* A camera that is not running (one that cannot start, as one
     * restarting for a new configuration): its name all the same. The
     * live view took "" from a channel restarting under it. */
    cc.cams[1] = CAM("nosuchproto://10.0.0.9/");
    cc.names[1] = "Yard";
    cc.n = 2;
    CHECK(channels_apply(&cc) == 1, "a camera that cannot start");
    channel_status_t st1;
    channels_status(1, &st1);
    CHECK(!st1.configured && !strcmp(st1.name, "Yard"), "... keeps its name while not running: '%s'", st1.name);
    cc.cams[1] = NULL;
    cc.names[1] = NULL;
    cc.n = 1;
    CHECK(channels_apply(&cc) == 0, "and gone again");
    channels_status(1, &st1);
    CHECK(!st1.name[0], "... its name gone with it ('%s')", st1.name);
    channels_stop();

    /* The other way round: the sub-stream refused. Full screen shows the
     * main stream; in 2x2 it keeps its picture up (no sub-stream keyframe
     * comes to take over), so the tile is live, and the sub-stream's
     * failure is its own. */
    g_cam.refuse[0] = 0;
    g_cam.refuse[1] = 1;
    cc.names[0] = NULL;
    CHECK(channels_start(&cc, full) == 0, "start full screen");
    WAIT_FOR(view_is(0, "main", 1920) && status_is(0, CH_LIVE, NULL), 5000);   /* live comes a tick after the decoder */
    CHECK(view_is(0, "main", 1920) && status_is(0, CH_LIVE, NULL), "full screen: main, live");
    channels_set_tiles(quad);
    WAIT_FOR((channels_status(0, &st), st.sub_status == CH_ERROR), 5000);
    channels_status(0, &st);
    CHECK(st.status == CH_LIVE && st.decoding && st.sub_status == CH_ERROR && st.main_status == CH_LIVE,
          "2x2, sub refused: the main picture stays, live (%s, sub %s '%s')", ch_state_name(st.status),
          ch_state_name(st.sub_status), st.sub_state);
    channels_stop();

    /* An XM 4 MP camera: the codec byte carries the size's high bits. */
    g_cam.refuse[1] = 0;
    g_cam.wide = 1;
    CHECK(channels_start(&cc, full) == 0, "start a wide camera");
    WAIT_FOR(view_is(0, "main", 1920) && status_is(0, CH_LIVE, NULL), 5000);   /* live comes a tick after the decoder */
    CHECK(view_is(0, "main", 1920) && status_is(0, CH_LIVE, NULL), "codec byte 0x13: H.265, decoded");
    channels_stop();

    /* Asked when a camera is added: the name it gives its channel. */
    snprintf(url, sizeof url, "netip://127.0.0.1:%d/?ch=0", port);
    CHECK(source_title(CAM(url), name, sizeof name, NULL) == 0 && !strcmp(name, "Front door"), "source_title: '%s'",
          name);
    CHECK(source_title(CAM("rtsp://127.0.0.1:1/x"), name, sizeof name, NULL) < 0 && !name[0], "RTSP: no title");

    cam_stop();
    channels_set_screen(0, 0);
    g_fake_caps.dec_shown_only = 0;
    g_dec_slots = 0;
}

/* ---- empty camera slots, channel states, events ------------------------------------ */

static void test_camera_slots(void)
{
    char dir[] = "/tmp/vigil-slots-XXXXXX", path[128], err[160];
    if (!mkdtemp(dir)) return;
    vigil_config_t c, d;
    schema_errors_t e = { 0 };
    for (int fmt = 0; fmt < 2; ++fmt) {
        snprintf(path, sizeof path, "%s/vigil.%s", dir, fmt ? "json" : "yaml");
        config_defaults(&c);
        c.n_cameras = 4;
        c.cameras[0].addr = cam_url("rtsp://10.0.0.1/a");
        c.cameras[3].addr = cam_url("rtsp://10.0.0.4/a");
        for (int i = 0; i < 4; ++i) c.cameras[i].enabled = 1;
        CHECK(config_save_file(path, &c, err, sizeof err) == 0, "save with empty slots: %s", err);
        memset(&e, 0, sizeof e);
        CHECK(config_load_file(path, &d, &e) == 0 && d.n_cameras == 4 && !d.cameras[1].addr.protocol[0] &&
              !d.cameras[2].addr.protocol[0] && !strcmp(cam_s(&d.cameras[3].addr), "rtsp://10.0.0.4/a"),
              "%s: empty slots between cameras round-trip (%d)", fmt ? "JSON" : "YAML", d.n_cameras);
    }
    /* A YAML slot left empty by hand ("- ~") is an empty slot too. */
    snprintf(path, sizeof path, "%s/hand.yaml", dir);
    FILE *f = fopen(path, "w");
    fputs("version: 1\ncameras:\n  - rtsp://10.0.0.1/a\n  - ~\n  - rtsp://10.0.0.3/a\n", f);
    fclose(f);
    memset(&e, 0, sizeof e);
    CHECK(config_load_file(path, &d, &e) == 0 && d.n_cameras == 3 && !d.cameras[1].addr.protocol[0] &&
          !strcmp(cam_s(&d.cameras[2].addr), "rtsp://10.0.0.3/a"), "\"- ~\" is an empty slot");

    channels_config_t cc;
    d.cameras[2].enabled = 0;
    config_to_channels(&d, &cc);
    CHECK(cc.cams[0] && !cc.cams[1] && !cc.disabled[1] && !cc.cams[2] && cc.disabled[2],
          "empty slot: no camera, not disabled; switched off: no camera, disabled");

    /* Through the store, as the UI and the API add a camera at channel 4
     * with 2 and 3 empty; trailing empty slots are not kept. */
    snprintf(path, sizeof path, "%s/store.yaml", dir);
    CHECK(config_init(path) == 0, "store");
    static const char put[] = "[{\"url\":\"rtsp://10.0.0.1/a\"},{\"url\":\"\"},{\"url\":\"\"},"
                              "{\"url\":\"rtsp://10.0.0.4/a\",\"name\":\"Four\"},{\"url\":\"\"},{\"url\":\"\"}]";
    memset(&e, 0, sizeof e);
    CHECK(config_put_json("cameras", put, strlen(put), &e) == CONFIG_OK, "put with empty slots: %s",
          e.n ? e.e[0].msg : "");
    config_get(&c);
    CHECK(c.n_cameras == 4 && !strcmp(c.cameras[3].name, "Four") && !c.cameras[1].addr.protocol[0],
          "camera at channel 4 kept there, trailing slots trimmed (%d)", c.n_cameras);
    config_load_file(path, &d, &e);
    CHECK(d.n_cameras == 4 && !strcmp(cam_s(&d.cameras[3].addr), "rtsp://10.0.0.4/a"), "and so in the file");
    fs_rm_rf(dir);
}

/* A one-connection-at-a-time server on loopback that answers each request
 * with `reply` (RTSP: per request until the blank line; NETIP: per
 * message). */
static struct {
    int fd, netip;
    const char *reply;
    volatile int stop;
    pthread_t t;
} g_srv;

static int srv_recv(int fd, void *b, size_t len)
{
    size_t got = 0;
    while (got < len) {
        ssize_t r = recv(fd, (char *)b + got, len - got, 0);
        if (r <= 0) return -1;
        got += (size_t)r;
    }
    return 0;
}

static void *srv_thread(void *arg)
{
    (void)arg;
    while (!g_srv.stop) {
        int c = accept(g_srv.fd, NULL, NULL);
        if (c < 0) break;
        char buf[4096];
        for (;;) {
            if (g_srv.netip) {
                uint8_t h[20];
                if (srv_recv(c, h, 20) < 0) break;
                uint32_t len = h[16] | h[17] << 8 | h[18] << 16 | (uint32_t)h[19] << 24;
                if (len >= sizeof buf || srv_recv(c, buf, len) < 0) break;
                cam_send(c, (h[14] | h[15] << 8) + 1, g_srv.reply, strlen(g_srv.reply));
                continue;
            }
            size_t got = 0;
            while (got < sizeof buf - 1 && !strstr(buf, "\r\n\r\n")) {
                ssize_t r = recv(c, buf + got, sizeof buf - 1 - got, 0);
                if (r <= 0) goto done;
                got += (size_t)r;
                buf[got] = 0;
            }
            const char *cs = strstr(buf, "CSeq:");
            char reply[2048];
            snprintf(reply, sizeof reply, g_srv.reply, cs ? atoi(cs + 5) : 1);
            if (send(c, reply, strlen(reply), MSG_NOSIGNAL) < 0) break;
            buf[0] = 0;
        }
    done:
        close(c);
    }
    return NULL;
}

static int srv_start(int netip, const char *reply)
{
    memset(&g_srv, 0, sizeof g_srv);
    g_srv.netip = netip;
    g_srv.reply = reply;
    g_srv.fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t al = sizeof a;
    if (bind(g_srv.fd, (struct sockaddr *)&a, sizeof a) < 0 || listen(g_srv.fd, 4) < 0 ||
        getsockname(g_srv.fd, (struct sockaddr *)&a, &al) < 0)
        return 0;
    pthread_create(&g_srv.t, NULL, srv_thread, NULL);
    return ntohs(a.sin_port);
}

static void srv_stop(void)
{
    g_srv.stop = 1;
    shutdown(g_srv.fd, SHUT_RDWR);
    close(g_srv.fd);
    pthread_join(g_srv.t, NULL);
}

/* How a source failed, for the tile: unreachable, refused credentials,
 * a codec vigil has not. */
static src_fail_t open_fail(const char *url, char *err, size_t cap)
{
    source_t *s = source_create(CAM(url), 0);
    if (!s) return (src_fail_t)-1;
    static const volatile int no_stop;
    s->stop = &no_stop;
    int rc = s->ops->open(s);
    src_fail_t f = rc < 0 ? s->fail : (src_fail_t)-2;
    snprintf(err, cap, "%s", s->err);
    if (rc == 0) s->ops->close(s);
    source_destroy(s);
    return f;
}

static void test_fail_kinds(void)
{
    char url[128], err[160];
    int fd = socket(AF_INET, SOCK_STREAM, 0);       /* bound, never listening: refused */
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t al = sizeof a;
    bind(fd, (struct sockaddr *)&a, sizeof a);
    getsockname(fd, (struct sockaddr *)&a, &al);
    snprintf(url, sizeof url, "rtsp://127.0.0.1:%d/live", ntohs(a.sin_port));
    CHECK(open_fail(url, err, sizeof err) == SRC_FAIL_UNREACHABLE, "RTSP refused: unreachable (%s)", err);
    snprintf(url, sizeof url, "netip://127.0.0.1:%d/", ntohs(a.sin_port));
    CHECK(open_fail(url, err, sizeof err) == SRC_FAIL_UNREACHABLE, "NETIP refused: unreachable (%s)", err);
    close(fd);

    int port = srv_start(0, "RTSP/1.0 401 Unauthorized\r\nCSeq: %d\r\n"
                            "WWW-Authenticate: Basic realm=\"cam\"\r\n\r\n");
    snprintf(url, sizeof url, "rtsp://admin:wrong@127.0.0.1:%d/live", port);
    CHECK(port && open_fail(url, err, sizeof err) == SRC_FAIL_AUTH, "RTSP 401 with a password: auth (%s)", err);
    srv_stop();
    port = srv_start(0, "RTSP/1.0 200 OK\r\nCSeq: %d\r\nContent-Type: application/sdp\r\nContent-Length: 51\r\n\r\n"
                        "v=0\r\nm=video 0 RTP/AVP 26\r\na=rtpmap:26 JPEG/90000\r\n");
    snprintf(url, sizeof url, "rtsp://127.0.0.1:%d/live", port);
    CHECK(port && open_fail(url, err, sizeof err) == SRC_FAIL_CODEC, "RTSP MJPEG only: codec (%s)", err);
    srv_stop();
    port = srv_start(0, "RTSP/1.0 404 Not Found\r\nCSeq: %d\r\n\r\n");
    snprintf(url, sizeof url, "rtsp://127.0.0.1:%d/nothing", port);
    CHECK(port && open_fail(url, err, sizeof err) == SRC_FAIL_OTHER, "RTSP 404: other (%s)", err);
    srv_stop();
    port = srv_start(1, "{\"Ret\":203}\n");
    snprintf(url, sizeof url, "netip://admin:wrong@127.0.0.1:%d/", port);
    CHECK(port && open_fail(url, err, sizeof err) == SRC_FAIL_AUTH, "NETIP login 203: auth (%s)", err);

    /* ... and what the channel says: auth for that camera, disabled for a
     * camera switched off, nothing for an empty slot. */
    channels_config_t cc = { .cams = { CAM(url) }, .n = 3, .seg_secs = 60 };
    cc.disabled[1] = 1;
    cc.names[1] = "Gate";
    CHECK(channels_start(&cc, NULL) == 0, "start");
    channel_status_t st;
    WAIT_FOR((channels_status(0, &st), st.status == CH_AUTH), 3000);
    CHECK(st.status == CH_AUTH && !strcmp(ch_state_name(st.status), "auth"), "channel: auth (%s, %s)",
          ch_state_name(st.status), st.state);
    channels_status(1, &st);
    CHECK(st.status == CH_DISABLED && !strcmp(st.name, "Gate"), "switched off: disabled, named");
    channels_status(2, &st);
    CHECK(st.status == CH_EMPTY && !st.configured, "empty slot: empty");
    channels_stop();
    srv_stop();
}

static void test_channel_events(void)
{
    time_t last[CH_EV_TYPES] = { 0 };
    CHECK(channel_events_held(last, 1000) == 0, "nothing reported");
    last[0] = 1000;
    last[3] = 997;
    CHECK(channel_events_held(last, 1000) == (CH_EV_MOTION | CH_EV_VEHICLE), "motion and vehicle held");
    CHECK(channel_events_held(last, 1000 + CHANNEL_EVENT_HOLD - 1) == CH_EV_MOTION, "vehicle's hold over");
    CHECK(channel_events_held(last, 1000 + CHANNEL_EVENT_HOLD) == 0, "both over");
    CHECK(!strcmp(ch_event_name(1), "human") && !strcmp(ch_event_name(2), "face") && !ch_event_name(CH_EV_TYPES),
          "names");
    channels_report_events(5, CH_EV_HUMAN | CH_EV_FACE);
    /* Not running: no status to show it on; the report is kept for when
     * it is, within the hold. */
    channel_status_t st;
    channels_status(5, &st);
    CHECK(st.events == 0 && st.status == CH_EMPTY, "an empty slot shows no events");
    CHECK(!strcmp(ch_event_name(4), "line_crossing") && !strcmp(ch_event_name(9), "other") &&
              ch_event_bit("tamper") == 7 && ch_event_bit("video_loss") == 6 && ch_event_bit("nope") < 0 &&
              ch_event_bit(NULL) < 0,
          "the new types' names");
    CHECK(ch_events_mode("auto") == CH_EVENTS_AUTO && ch_events_mode("onvif") == CH_EVENTS_ONVIF &&
              ch_events_mode("off") == CH_EVENTS_OFF && ch_events_mode("") < 0,
          "events modes");
    cam_events_reset();
}

/* What the hub's subscriber heard. */
static struct {
    int         n;
    cam_event_t ev[32];
    unsigned    held_seen;          /* cam_events_held from inside the callback */
} g_cev;

static void cev_cb(void *user, const cam_event_t *ev)
{
    (void)user;
    if (g_cev.n < 32) g_cev.ev[g_cev.n++] = *ev;
    g_cev.held_seen = cam_events_held(ev->channel, ev->time);
}

static int cev_is(int i, int ch, unsigned type, int active)
{
    return i < g_cev.n && g_cev.ev[i].channel == ch && g_cev.ev[i].type == type && g_cev.ev[i].active == active;
}

/* cam_events.h: holding by start and stop, by pulses, several origins,
 * an origin cleared, the edges a subscriber and the events ring see. */
/* ---- licence plates (plate.h, plate_onvif.h, plate_majestic.h) ------------------------------ */

/* "А123ВС 77" in Cyrillic, as UTF-8. */
#define CYR_A "\xd0\x90"
#define CYR_V "\xd0\x92"
#define CYR_S "\xd0\xa1"
#define CYR_K "\xd0\x9a"
#define CYR_O "\xd0\x9e"
#define CYR_U "\xd0\xa3"
#define CYR_X "\xd0\xa5"
#define CYR_ZH "\xd0\x96"
#define CYR_a "\xd0\xb0"
#define CYR_v "\xd0\xb2"
#define CYR_s "\xd1\x81"
#define PLATE_RU CYR_A "123" CYR_V CYR_S " 77"

static void test_plate_text(void)
{
    char o[64];
    /* Kept as sent: Cyrillic stays Cyrillic; spaces squeezed, controls and broken bytes out. */
    CHECK(plate_clean(" " PLATE_RU "\t", 64, o, sizeof o) && !strcmp(o, PLATE_RU), "clean: the Cyrillic kept");
    CHECK(plate_clean("A1\x01" "23\xff\xc0\x80" "BC  \n 77", 64, o, sizeof o) && !strcmp(o, "A123BC 77"),
          "clean: control bytes, invalid and overlong UTF-8 dropped: %s", o);
    plate_clean(CYR_A CYR_A CYR_A CYR_A CYR_A CYR_A CYR_A CYR_A CYR_A CYR_A CYR_A CYR_A, 64, o, 24);
    CHECK(strlen(o) == 22, "clean: cut on a character's boundary (%zu bytes)", strlen(o));
    /* The form plates compare in. */
    CHECK(plate_norm(PLATE_RU, o, sizeof o) && !strcmp(o, "A123BC77"), "norm: look-alikes Latin, no spaces: %s", o);
    CHECK(plate_norm(CYR_a "123" CYR_v CYR_s "-77", o, sizeof o) && !strcmp(o, "A123BC77"), "norm: lower case Cyrillic");
    CHECK(plate_norm("a 123 bc.77", o, sizeof o) && !strcmp(o, "A123BC77"), "norm: Latin lower case, separators");
    CHECK(plate_norm(CYR_ZH "123", o, sizeof o) && !strcmp(o, CYR_ZH "123"), "norm: a Cyrillic letter without a twin stays");
    /* Each of the twelve look-alikes, upper and lower case, against its Latin twin. */
    static const struct { const char *cyr, *lat; } L[] = {
        { "\xd0\x90", "A" }, { "\xd0\x92", "B" }, { "\xd0\x95", "E" }, { "\xd0\x9a", "K" },
        { "\xd0\x9c", "M" }, { "\xd0\x9d", "H" }, { "\xd0\x9e", "O" }, { "\xd0\xa0", "P" },
        { "\xd0\xa1", "C" }, { "\xd0\xa2", "T" }, { "\xd0\xa3", "Y" }, { "\xd0\xa5", "X" },
        { "\xd0\xb0", "a" }, { "\xd0\xb2", "b" }, { "\xd0\xb5", "e" }, { "\xd0\xba", "k" },
        { "\xd0\xbc", "m" }, { "\xd0\xbd", "h" }, { "\xd0\xbe", "o" }, { "\xd1\x80", "p" },
        { "\xd1\x81", "c" }, { "\xd1\x82", "t" }, { "\xd1\x83", "y" }, { "\xd1\x85", "x" },
    };
    int all = 1;
    for (size_t i = 0; i < sizeof L / sizeof L[0]; ++i) {
        char plate[32], q[32], lat[32];
        snprintf(plate, sizeof plate, "%s777", L[i].cyr);
        snprintf(lat, sizeof lat, "%s777", L[i].lat);
        snprintf(q, sizeof q, "%s77", L[i].lat);
        if (!plate_match(plate, q) || !plate_match(lat, plate)) all = 0;
        if (!plate_match(L[i].lat, L[i].cyr)) all = 0;
    }
    CHECK(all, "match: each Cyrillic look-alike is its Latin twin, both ways, any case");
    CHECK(plate_match(PLATE_RU, "a123"), "match: part of it, typed in Latin");
    CHECK(plate_match(PLATE_RU, "3bc 7"), "match: across the space");
    CHECK(plate_match(PLATE_RU, ""), "match: an empty search matches every plate");
    CHECK(plate_match(PLATE_RU, "a1?3"), "match: ? any one character");
    CHECK(!plate_match(PLATE_RU, "a124"), "match: another plate does not");
    CHECK(!plate_match(CYR_ZH "123", "X123"), "match: Ж is not X");
    CHECK(plate_match("A123BC 750", CYR_A "123"), "match: a Cyrillic search finds a Latin plate");
    /* A '*': the whole plate's pattern. A123BC77 */
    static const struct { const char *q; int yes; } W[] = {
        { "*", 1 }, { "**", 1 }, { "a*77", 1 }, { "*77", 1 }, { "a12*", 1 }, { "*3b*", 1 }, { "a123bc77*", 1 },
        { "*a123bc77", 1 }, { "a*3*7", 1 }, { "a?2*?7", 1 }, { "*7", 1 }, { "a*c 77", 1 }, { CYR_A "*77", 1 },
        { "123*", 0 }, { "*bc", 0 }, { "a*78", 0 }, { "b*", 0 }, { "a*777", 0 }, { "a123bc77*?", 0 }, { "*x*", 0 },
    };
    for (size_t i = 0; i < sizeof W / sizeof W[0]; ++i) {
        CHECK(plate_match(PLATE_RU, W[i].q) == W[i].yes, "match: %s %s", W[i].q, W[i].yes ? "fits" : "does not fit");
        CHECK(plate_listed(PLATE_RU, W[i].q) == W[i].yes, "listed: %s %s", W[i].q, W[i].yes ? "fits" : "does not fit");
    }
    CHECK(plate_listed(PLATE_RU, "b*, *77") && !plate_listed(PLATE_RU, "b*, 123*"), "listed: patterns, any of them");
    char stars[96], as[64];             /* many of them: no long search */
    memset(as, 'A', 30), as[30] = 0;
    for (int i = 0; i < 30; ++i) memcpy(stars + 2 * i, "*A", 2);
    snprintf(stars + 60, sizeof stars - 60, "*B");
    CHECK(!plate_match(as, stars), "match: thirty stars and no B");
    /* The alarm's list: whole plates. */
    CHECK(plate_listed(PLATE_RU, "K777OO, a123bc77"), "listed: by its Latin spelling");
    CHECK(!plate_listed(PLATE_RU, "a123bc"), "listed: a part is not the plate");
    CHECK(plate_listed(PLATE_RU, "a123bc??"), "listed: ? any one character");
    CHECK(plate_listed(PLATE_RU, " * ") && !plate_listed(PLATE_RU, "") && !plate_listed("", "*"),
          "listed: * every plate, an empty list none");
}

static struct { int n; plate_t last; } g_pl;
static void pl_cb(void *user, const plate_t *p)
{
    (void)user;
    ++g_pl.n;
    g_pl.last = *p;
}

static void test_plate_dedup(void)
{
    static plate_dedup_t d;
    memset(&d, 0, sizeof d);
    plate_t p = { .ch = 1, .time_us = 1800000000000000ull, .conf = -1 };
    snprintf(p.text, sizeof p.text, "%s", PLATE_RU);
    CHECK(plate_dedup(&d, &p) == 1, "dedup: the first read is an event");
    p.time_us += 2000000;
    snprintf(p.text, sizeof p.text, "a123bc77");
    CHECK(plate_dedup(&d, &p) == 0, "dedup: the same plate (Latin, lower case) 2 s later: the same event");
    p.time_us += 25000000;
    CHECK(plate_dedup(&d, &p) == 0, "dedup: seen again 25 s later: still the same");
    p.time_us += 25000000;
    CHECK(plate_dedup(&d, &p) == 0, "dedup: 52 s after the first, 25 s after the last sighting: the same");
    p.ch = 2;
    CHECK(plate_dedup(&d, &p) == 1, "dedup: another camera: its own event");
    p.ch = 1;
    p.time_us += (PLATE_SAME_S + 1) * 1000000ull;
    CHECK(plate_dedup(&d, &p) == 1, "dedup: after %d s unseen: a new event", PLATE_SAME_S + 1);
    snprintf(p.text, sizeof p.text, "B456EK 99");
    CHECK(plate_dedup(&d, &p) == 1, "dedup: another plate at once: its own event");
    /* A guess, then its confirmation: the confirmation is news (the alarm
     * waits for it); a guess after a confirmation is not. */
    snprintf(p.text, sizeof p.text, "X999XX");
    p.unconfirmed = 1;
    CHECK(plate_dedup(&d, &p) == 1, "dedup: a guess is an event");
    p.time_us += 1000000;
    CHECK(plate_dedup(&d, &p) == 0, "dedup: the same guess again is not");
    p.unconfirmed = 0;
    p.time_us += 1000000;
    CHECK(plate_dedup(&d, &p) == 1, "dedup: its confirmation is");
    p.time_us += 1000000;
    CHECK(plate_dedup(&d, &p) == 0, "dedup: and the confirmation again is not");
    p.unconfirmed = 1;
    p.time_us += 1000000;
    CHECK(plate_dedup(&d, &p) == 0, "dedup: nor a guess after it");
    p.unconfirmed = 0;
    /* The camera read it first: the recorder's own confirmed read is still
     * told to its rule (rec_plate), once; its guess is not. */
    p.src = PLATE_SRC_RECORDER;
    p.unconfirmed = 1;
    p.time_us += 1000000;
    CHECK(plate_dedup(&d, &p) == 0, "dedup: the recorder's guess of a plate the camera read is not news");
    p.unconfirmed = 0;
    p.time_us += 1000000;
    CHECK(plate_dedup(&d, &p) == 2, "dedup: the recorder's read of a plate the camera read is for its rule");
    p.time_us += 1000000;
    CHECK(plate_dedup(&d, &p) == 0, "dedup: the recorder's read again is not");
    p.src = PLATE_SRC_NETIP;
    p.time_us += 1000000;
    CHECK(plate_dedup(&d, &p) == 0, "dedup: nor the camera's after it");
    snprintf(p.text, sizeof p.text, "Y111YY");
    p.src = PLATE_SRC_RECORDER;
    CHECK(plate_dedup(&d, &p) == 1, "dedup: a plate the recorder reads first is a new event");
    p.time_us += 1000000;
    CHECK(plate_dedup(&d, &p) == 0, "dedup: and its read again is not news for its rule");
    p.src = PLATE_SRC_ONVIF;
    /* Full: the plate seen longest ago makes room. */
    for (int i = 0; i < PLATE_SEEN_MAX + 4; ++i) {
        snprintf(p.text, sizeof p.text, "X%03d", i);
        p.time_us += 1000;
        plate_dedup(&d, &p);
    }
    CHECK(d.n == PLATE_SEEN_MAX, "dedup: bounded at %d", d.n);

    /* The hub: cleaned, told once, subscribers in order. */
    plate_reset();
    memset(&g_pl, 0, sizeof g_pl);
    int id = plate_subscribe(pl_cb, NULL);
    uint64_t cur = events_head();
    plate_t q = { .ch = 3, .conf = 140, .src = PLATE_SRC_ONVIF };
    snprintf(q.text, sizeof q.text, "  " PLATE_RU " ");
    CHECK(plate_report(&q) == 1 && g_pl.n == 1 && !strcmp(g_pl.last.text, PLATE_RU) && g_pl.last.conf == 100 &&
              g_pl.last.time_us > 0,
          "hub: told, its text cleaned, conf capped, the time now");
    snprintf(q.text, sizeof q.text, "A123BC77");
    CHECK(plate_report(&q) == 0 && g_pl.n == 1, "hub: the same plate again: not told");
    q.src = PLATE_SRC_RECORDER;
    CHECK(plate_report(&q) == 1 && g_pl.n == 2 && g_pl.last.again && g_pl.last.src == PLATE_SRC_RECORDER,
          "hub: the recorder's read of it: told again, marked, for the recorder's rule");
    q.src = PLATE_SRC_ONVIF;
    event_t ev;
    int got = 0;
    while (events_next(&cur, &ev))
        if (ev.plate[0]) got += ev.ch == 4 && !strcmp(ev.plate, PLATE_RU) && !strcmp(ev.text, "plate " PLATE_RU);
    CHECK(got == 1, "hub: one plate in the events ring");
    q.text[0] = 0;
    CHECK(plate_report(&q) == -1, "hub: no text, no plate");
    q.ch = CHANNEL_MAX;
    snprintf(q.text, sizeof q.text, "X1");
    CHECK(plate_report(&q) == -1, "hub: no such channel");
    plate_unsubscribe(id);
    plate_reset();
}

/* ONVIF analytics metadata, as the schema (metadatastream.xsd) has it,
 * with the prefixes and namespace declarations varying. */
static const char k_meta_tt[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<tt:MetadataStream xmlns:tt=\"http://www.onvif.org/ver10/schema\">\n"
    " <tt:VideoAnalytics>\n"
    "  <tt:Frame UtcTime=\"2026-11-29T10:00:00.120Z\">\n"
    "   <tt:Object ObjectId=\"7\">\n"
    "    <tt:Appearance><tt:Shape><tt:BoundingBox left=\"-0.5\" top=\"0.4\" right=\"-0.2\" bottom=\"0.1\"/>"
    "<tt:CenterOfGravity x=\"-0.35\" y=\"0.25\"/></tt:Shape>\n"
    "     <tt:Class><tt:Type Likelihood=\"0.9\">Human</tt:Type></tt:Class></tt:Appearance>\n"
    "   </tt:Object>\n"
    "   <tt:Object ObjectId=\"12\">\n"
    "    <tt:Appearance>\n"
    "     <tt:Shape><tt:BoundingBox left=\"0.1\" top=\"0.5\" right=\"0.6\" bottom=\"-0.2\"/>"
    "<tt:CenterOfGravity x=\"0.35\" y=\"0.15\"/></tt:Shape>\n"
    "     <tt:Class><tt:Type Likelihood=\"0.95\">Vehicle</tt:Type></tt:Class>\n"
    "     <tt:VehicleInfo><tt:Type Likelihood=\"0.8\">Car</tt:Type></tt:VehicleInfo>\n"
    "     <tt:LicensePlateInfo>\n"
    "      <tt:PlateNumber Likelihood=\"0.93\">" PLATE_RU "</tt:PlateNumber>\n"
    "      <tt:PlateType Likelihood=\"0.7\">Normal</tt:PlateType>\n"
    "      <tt:CountryCode Likelihood=\"0.99\">RU</tt:CountryCode>\n"
    "      <tt:IssuingEntity>77</tt:IssuingEntity>\n"
    "     </tt:LicensePlateInfo>\n"
    "    </tt:Appearance>\n"
    "   </tt:Object>\n"
    "  </tt:Frame>\n"
    " </tt:VideoAnalytics>\n"
    "</tt:MetadataStream>\n";

/* No prefix (the default namespace), the plate as character references. */
static const char k_meta_default[] =
    "<MetadataStream xmlns=\"http://www.onvif.org/ver10/schema\"><VideoAnalytics>"
    "<Frame UtcTime=\"2026-11-29T10:00:01Z\"><Object ObjectId=\"3\"><Appearance>"
    "<LicensePlateInfo><PlateNumber Likelihood=\"0.81\">&#x41A;777&#1054;&#1054; 99</PlateNumber>"
    "</LicensePlateInfo></Appearance></Object></Frame></VideoAnalytics></MetadataStream>";

/* Other prefixes, single quotes, a 0..100 likelihood, white space in the
 * number, two plates in one frame and one of them again in the next. */
static const char k_meta_ns2[] =
    "<ns2:MetadataStream xmlns:ns2='http://www.onvif.org/ver10/schema' xmlns:x='urn:vendor'>"
    "<ns2:VideoAnalytics><ns2:Frame UtcTime='2026-11-29T10:00:02Z'>"
    "<ns2:Object ObjectId='21'><ns2:Appearance><ns2:LicensePlateInfo>"
    "<ns2:PlateNumber Likelihood='87'>\n  B456EK\n 99 </ns2:PlateNumber><ns2:CountryCode>RU</ns2:CountryCode>"
    "</ns2:LicensePlateInfo><x:Colour>white</x:Colour></ns2:Appearance></ns2:Object>"
    "<ns2:Object ObjectId='22'><ns2:Appearance><ns2:LicensePlateInfo>"
    "<ns2:PlateNumber>O001OO 178</ns2:PlateNumber></ns2:LicensePlateInfo></ns2:Appearance></ns2:Object>"
    "</ns2:Frame><ns2:Frame UtcTime='2026-11-29T10:00:02.040Z'>"
    "<ns2:Object ObjectId='21'><ns2:Appearance><ns2:LicensePlateInfo>"
    "<ns2:PlateNumber Likelihood='87'>B456EK 99</ns2:PlateNumber>"
    "</ns2:LicensePlateInfo></ns2:Appearance></ns2:Object></ns2:Frame>"
    "</ns2:VideoAnalytics></ns2:MetadataStream>";

/* A vendor's layout: the plate outside any Object. */
static const char k_meta_vendor[] =
    "<onvif:MetadataStream xmlns:onvif=\"http://www.onvif.org/ver10/schema\"><onvif:VideoAnalytics>"
    "<onvif:Frame UtcTime=\"2026-11-29T10:00:03Z\"><onvif:Extension><onvif:LicensePlateInfo>"
    "<onvif:PlateNumber Likelihood=\"0.5\">T321YX 777</onvif:PlateNumber></onvif:LicensePlateInfo>"
    "</onvif:Extension></onvif:Frame></onvif:VideoAnalytics></onvif:MetadataStream>";

/* Boxes only: no plate (and not parsed at all). */
static const char k_meta_none[] =
    "<tt:MetadataStream xmlns:tt=\"http://www.onvif.org/ver10/schema\"><tt:VideoAnalytics>"
    "<tt:Frame UtcTime=\"2026-11-29T10:00:04Z\"><tt:Object ObjectId=\"1\"><tt:Appearance><tt:Shape>"
    "<tt:BoundingBox left=\"0\" top=\"0\" right=\"1\" bottom=\"1\"/></tt:Shape></tt:Appearance></tt:Object>"
    "</tt:Frame></tt:VideoAnalytics></tt:MetadataStream>";

/* RTP packets of a document: `parts` pieces, the marker on the last. */
static size_t meta_rtp(uint8_t *out, uint16_t seq, int marker, const char *p, size_t n)
{
    out[0] = 0x80;
    out[1] = (uint8_t)((marker ? 0x80 : 0) | 107);
    out[2] = (uint8_t)(seq >> 8);
    out[3] = (uint8_t)seq;
    memset(out + 4, 0, 8);
    memcpy(out + 12, p, n);
    return 12 + n;
}

static int meta_feed(plate_depay_t *d, uint16_t *seq, const char *doc, int parts, int skip, plate_t *pl, int max)
{
    size_t len = strlen(doc), step = (len + (size_t)parts - 1) / (size_t)parts;
    int n = -1;
    for (int i = 0; i < parts; ++i) {
        size_t at = (size_t)i * step, k = at + step > len ? len - at : step;
        uint8_t pkt[2048];
        size_t pn = meta_rtp(pkt, (*seq)++, i == parts - 1, doc + at, k);
        if (i == skip) continue;
        const char *x;
        size_t xl;
        if (plate_depay_push(d, pkt, pn, &x, &xl) == 1) n = plate_onvif_parse(x, xl, pl, max);
    }
    return n;
}

static void test_plate_onvif(void)
{
    plate_t pl[PLATE_DOC_MAXP];
    int n = plate_onvif_parse(k_meta_tt, strlen(k_meta_tt), pl, PLATE_DOC_MAXP);
    CHECK(n == 1 && !strcmp(pl[0].text, PLATE_RU) && pl[0].conf == 93 && !strcmp(pl[0].kind, "Normal") &&
              !strcmp(pl[0].country, "RU") && !strcmp(pl[0].object, "12") && pl[0].src == PLATE_SRC_ONVIF,
          "tt: the vehicle's plate, its likelihood, type, country, object: %d %s %d", n, n ? pl[0].text : "",
          n ? pl[0].conf : 0);
    n = plate_onvif_parse(k_meta_default, strlen(k_meta_default), pl, PLATE_DOC_MAXP);
    CHECK(n == 1 && !strcmp(pl[0].text, CYR_K "777" CYR_O CYR_O " 99") && pl[0].conf == 81 &&
              !strcmp(pl[0].object, "3"),
          "default namespace, character references: %s", n ? pl[0].text : "");
    n = plate_onvif_parse(k_meta_ns2, strlen(k_meta_ns2), pl, PLATE_DOC_MAXP);
    CHECK(n == 2 && !strcmp(pl[0].text, "B456EK 99") && pl[0].conf == 87 && !strcmp(pl[0].object, "21") &&
              !strcmp(pl[1].text, "O001OO 178") && pl[1].conf == -1 && !strcmp(pl[1].object, "22"),
          "ns2, single quotes, 0..100, white space; a plate twice in one document once: %d", n);
    n = plate_onvif_parse(k_meta_vendor, strlen(k_meta_vendor), pl, PLATE_DOC_MAXP);
    CHECK(n == 1 && !strcmp(pl[0].text, "T321YX 777") && !pl[0].object[0] && pl[0].conf == 50,
          "a plate outside an Object, no id");
    CHECK(plate_onvif_parse(k_meta_none, strlen(k_meta_none), pl, PLATE_DOC_MAXP) == 0, "boxes only: none");
    CHECK(plate_onvif_parse(k_meta_ns2, strlen(k_meta_ns2), pl, 1) == 1, "at most `max`");
    /* Cut at every length: never a crash, never a plate it did not have whole. */
    int bad = 0;
    for (size_t l = 0; l < sizeof k_meta_tt - 1; ++l) {
        char *b = malloc(l + 1);
        memcpy(b, k_meta_tt, l);
        n = plate_onvif_parse(b, l, pl, PLATE_DOC_MAXP);
        if (n < 0 || n > 1 || (n == 1 && strcmp(pl[0].text, PLATE_RU))) ++bad;
        free(b);
    }
    CHECK(!bad, "cut at every length: %d bad", bad);
    CHECK(plate_onvif_rtpmap("vnd.onvif.metadata/90000") && plate_onvif_rtpmap("VND.ONVIF.METADATA/90000") &&
              plate_onvif_rtpmap("x-onvif-metadata/90000") && plate_onvif_rtpmap("application/vnd.onvif.metadata") &&
              !plate_onvif_rtpmap("vnd.onvif.metadata.exi.onvif/90000") && !plate_onvif_rtpmap("H264/90000"),
          "the metadata track's rtpmap names");

    /* The RTP track: a document in packets, the marker on its last. */
    plate_depay_t d;
    plate_depay_init(&d);
    uint16_t seq = 65530;
    n = meta_feed(&d, &seq, k_meta_tt, 4, -1, pl, PLATE_DOC_MAXP);
    CHECK(n == 1 && !strcmp(pl[0].text, PLATE_RU), "rtp: four packets, across the sequence's wrap: %d", n);
    n = meta_feed(&d, &seq, k_meta_ns2, 3, 1, pl, PLATE_DOC_MAXP);
    CHECK(n == -1 && d.dropped == 1, "rtp: a packet lost: the document dropped");
    n = meta_feed(&d, &seq, k_meta_default, 1, -1, pl, PLATE_DOC_MAXP);
    CHECK(n == 1 && !strcmp(pl[0].object, "3"), "rtp: the next one whole again");
    uint8_t pkt[16] = { 0x40 };
    const char *x;
    size_t xl;
    CHECK(plate_depay_push(&d, pkt, sizeof pkt, &x, &xl) == -1 && plate_depay_push(&d, pkt, 5, &x, &xl) == -1,
          "rtp: not RTP");
    /* Too long: dropped, bounded. */
    char *big = malloc(PLATE_DOC_MAX + 2000);
    memset(big, ' ', PLATE_DOC_MAX + 1999);
    big[PLATE_DOC_MAX + 1999] = 0;
    n = meta_feed(&d, &seq, big, 100, -1, pl, PLATE_DOC_MAXP);
    CHECK(n == -1 && d.cap <= PLATE_DOC_MAX, "rtp: a document past %u bytes dropped, the buffer bounded",
          PLATE_DOC_MAX);
    free(big);
    plate_depay_free(&d);

    /* The SDP's metadata track. */
    static rtsp_t r;
    memset(&r, 0, sizeof r);
    const char *sdp = "v=0\r\no=- 1 1 IN IP4 0.0.0.0\r\ns=cam\r\nt=0 0\r\n"
                      "m=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\na=control:track1\r\n"
                      "m=application 0 RTP/AVP 107\r\na=rtpmap:107 vnd.onvif.metadata/90000\r\na=control:track3\r\n";
    CHECK(rtsp_parse_sdp(&r, sdp, "rtsp://cam/live/") == 0 && r.meta_found &&
              !strcmp(r.mcontrol, "rtsp://cam/live/track3"),
          "sdp: the metadata track (%s)", r.mcontrol);
    sdp = "v=0\r\nm=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\n"
          "m=application 0 RTP/AVP 98\r\na=rtpmap:98 something/1000\r\n";
    CHECK(rtsp_parse_sdp(&r, sdp, "rtsp://cam/live") == 0 && !r.meta_found, "sdp: another application track is not it");
}

/* ---- detection boxes (det_box.h, activity.h) ------------------------------------------------- */

static int near(float a, float b) { return fabsf(a - b) < 0.002f; }

static int box_is(const det_box_t *b, float x, float y, float w, float h)
{
    return near(b->x, x) && near(b->y, y) && near(b->w, w) && near(b->h, h);
}

static void test_det_box_sources(void)
{
    det_box_t b;
    /* the normalisers */
    CHECK(det_box_px(&b, 960, 540, 960, 540, 1920, 1080) == 0 && box_is(&b, 0.5f, 0.5f, 0.5f, 0.5f), "px box");
    CHECK(det_box_px(&b, 1800, 1000, 400, 400, 1920, 1080) == 0 && box_is(&b, 0.9375f, 0.9259f, 0.0625f, 0.0741f),
          "px box cut to the picture");
    CHECK(det_box_px(&b, 10, 10, 0, 5, 100, 100) < 0 && det_box_px(&b, 10, 10, 5, 5, 0, 100) < 0 &&
              det_box_px(&b, 200, 10, 5, 5, 100, 100) < 0,
          "no box without a size, a picture, or inside it");
    CHECK(det_box_corners(&b, 6144, 4096, 2048, 0, 8192, 8192) == 0 && box_is(&b, 0.25f, 0, 0.5f, 0.5f),
          "corners in either order");
    uint8_t q[4];
    det_box_t c = { 0.999f, 0.5f, 0.0001f, 0.5f }, d;
    det_box_q(&c, q);
    det_box_dq(q, &d);
    CHECK(q[2] >= 1 && q[0] + q[2] <= 255 && q[1] + q[3] <= 255 && q[3] == 128 && near(d.h, 0.502f), "quantised: at least 1, inside (%u %u %u %u)",
          q[0], q[1], q[2], q[3]);

    /* OpenIPC majestic's /api/v1/analytics (OpenIPC's wiki): motion's
     * boxes, an object's by class, a source not active has none */
    const char *mj = "{\"sources\":["
                     "{\"src\":\"motion\",\"active\":true,\"w\":3840,\"h\":2160,\"n\":2,\"total\":2,"
                     "\"t\":1789396178290757,\"q\":\"k\",\"r\":[[1920,1080,960,540,0,0],[0,0,384,216,0,0]]},"
                     "{\"src\":\"object\",\"active\":true,\"w\":1920,\"h\":1080,\"n\":3,"
                     "\"r\":[[0,540,480,540,1,88,7],[960,0,960,540,2,71,8],[10,10,10,10,5,50]]},"
                     "{\"src\":\"face\",\"active\":false,\"w\":3840,\"h\":2160,\"n\":0,\"total\":0,\"r\":[]}]}";
    mj_source_t ms[MJ_SOURCES];
    int n = majestic_sources_parse(mj, strlen(mj), ms, MJ_SOURCES);
    CHECK(n == 3 && !strcmp(ms[0].src, "motion") && ms[0].active && ms[0].t_us == 1789396178290757ull && ms[0].n == 2 &&
              ms[0].box[0].type == REC_EV_MOTION && box_is(&ms[0].box[0].box, 0.5f, 0.5f, 0.25f, 0.25f) &&
              box_is(&ms[0].box[1].box, 0, 0, 0.1f, 0.1f),
          "majestic: motion's boxes against its w, h (%d)", n);
    CHECK(n == 3 && ms[1].n == 2 && ms[1].box[0].type == REC_EV_HUMAN && box_is(&ms[1].box[0].box, 0, 0.5f, 0.25f, 0.5f) &&
              ms[1].box[1].type == REC_EV_VEHICLE && box_is(&ms[1].box[1].box, 0.5f, 0, 0.5f, 0.5f),
          "majestic: object boxes by class, \"other\" left out (%d)", ms[1].n);
    CHECK(n == 3 && !ms[2].active && ms[2].n == 0, "majestic: a source not active has none");
    const char *frame = "{\"src\":\"object\",\"active\":true,\"w\":640,\"h\":360,\"r\":[[0,0,64,36,4,90]]}";
    CHECK(majestic_sources_parse(frame, strlen(frame), ms, MJ_SOURCES) == 1 && ms[0].n == 1 &&
              ms[0].box[0].type == REC_EV_ANIMAL,
          "majestic: one websocket frame, an animal");
    CHECK(majestic_sources_parse("nope", 4, ms, MJ_SOURCES) < 0, "majestic: not JSON");

    /* ONVIF metadata: a normalised frame (y up), and pixels behind a
     * transformation (as majestic sends them); no class: motion */
    const char *ox =
        "<tt:MetadataStream xmlns:tt=\"http://www.onvif.org/ver10/schema\"><tt:VideoAnalytics>"
        "<tt:Frame UtcTime=\"2026-12-17T10:00:00Z\">"
        "<tt:Object ObjectId=\"1\"><tt:Appearance><tt:Shape>"
        "<tt:BoundingBox left=\"-1.0\" top=\"1.0\" right=\"0.0\" bottom=\"0.0\"/>"
        "<tt:CenterOfGravity x=\"-0.5\" y=\"0.5\"/></tt:Shape>"
        "<tt:Class><tt:Type Likelihood=\"0.9\">Human</tt:Type></tt:Class></tt:Appearance></tt:Object>"
        "<tt:Object ObjectId=\"2\"><tt:Appearance><tt:Shape>"
        "<tt:BoundingBox left=\"0.0\" top=\"0.0\" right=\"1.0\" bottom=\"-1.0\"/></tt:Shape>"
        "<tt:Class><tt:ClassCandidate><tt:Type>Vehicle</tt:Type><tt:Likelihood>0.8</tt:Likelihood>"
        "</tt:ClassCandidate></tt:Class></tt:Appearance></tt:Object>"
        "<tt:Object ObjectId=\"3\"><tt:Appearance><tt:Shape>"
        "<tt:BoundingBox left=\"0.0\" top=\"0.0\" right=\"0.5\" bottom=\"-0.5\"/></tt:Shape>"
        "<tt:Class><tt:Type>Bag</tt:Type></tt:Class></tt:Appearance></tt:Object>"
        "</tt:Frame></tt:VideoAnalytics></tt:MetadataStream>";
    onvif_obj_t ob[8];
    n = onvif_objects_parse(ox, strlen(ox), ob, 8);
    CHECK(n == 2 && ob[0].type == REC_EV_HUMAN && box_is(&ob[0].box, 0, 0, 0.5f, 0.5f) && ob[1].type == REC_EV_VEHICLE &&
              box_is(&ob[1].box, 0.5f, 0.5f, 0.5f, 0.5f),
          "onvif: the normalised frame's boxes, y up; a class not taken left out (%d)", n);
    const char *px =
        "<tt:MetadataStream><tt:VideoAnalytics><tt:Frame UtcTime=\"2026-12-17T10:00:00Z\">"
        "<tt:Transformation><tt:Translate x=\"-1\" y=\"1\"/><tt:Scale x=\"0.001041667\" y=\"-0.001851852\"/>"
        "</tt:Transformation>"
        "<tt:Object ObjectId=\"9\"><tt:Appearance><tt:Shape>"
        "<tt:BoundingBox left=\"480\" top=\"270\" right=\"960\" bottom=\"810\"/></tt:Shape></tt:Appearance></tt:Object>"
        "</tt:Frame></tt:VideoAnalytics></tt:MetadataStream>";
    n = onvif_objects_parse(px, strlen(px), ob, 8);
    CHECK(n == 1 && ob[0].type == REC_EV_MOTION && box_is(&ob[0].box, 0.25f, 0.25f, 0.25f, 0.5f),
          "onvif: pixels behind a transformation, no class: motion (%d %f %f %f %f)", n, n ? ob[0].box.x : 0,
          n ? ob[0].box.y : 0, n ? ob[0].box.w : 0, n ? ob[0].box.h : 0);
    CHECK(onvif_objects_parse("<tt:Frame/>", 11, ob, 8) == 0, "onvif: no box, nothing");

    /* Dahua: an IVS event's object box in the 8192 frame */
    const char *dh = "{\"method\":\"client.notifyEventStream\",\"params\":{\"eventList\":[{\"Code\":\"CrossLineDetection\","
                     "\"Action\":\"Start\",\"Index\":0,\"Data\":{\"Object\":{\"ObjectType\":\"Human\",\"BoundingBox\":"
                     "[2048,4096,4096,8192]}}},{\"Code\":\"VideoMotion\",\"Action\":\"Start\",\"Index\":0}]}}";
    dh_event_t de[4];
    n = dh_events_parse(dh, strlen(dh), de, 4);
    CHECK(n == 2 && de[0].has_box && box_is(&de[0].box, 0.25f, 0.5f, 0.25f, 0.5f) && de[0].box_as == DET_BOX_PEOPLE &&
              !de[1].has_box,
          "dahua: an IVS object's box and kind; motion has none (%d)", n);

    /* Hikvision: a smart event's rule region, y up */
    const char *hk = "<EventNotificationAlert version=\"2.0\"><channelID>1</channelID>"
                     "<eventType>fielddetection</eventType><eventState>active</eventState>"
                     "<DetectionRegionList><DetectionRegionEntry><regionID>1</regionID><RegionCoordinatesList>"
                     "<RegionCoordinates><positionX>250</positionX><positionY>1000</positionY></RegionCoordinates>"
                     "<RegionCoordinates><positionX>750</positionX><positionY>1000</positionY></RegionCoordinates>"
                     "<RegionCoordinates><positionX>750</positionX><positionY>500</positionY></RegionCoordinates>"
                     "</RegionCoordinatesList></DetectionRegionEntry></DetectionRegionList></EventNotificationAlert>";
    hik_alert_t ha;
    CHECK(hik_alert_parse(hk, strlen(hk), &ha) == 0 && ha.has_region && box_is(&ha.region, 0.25f, 0, 0.5f, 0.5f),
          "hikvision: the rule's region, y up (%d)", ha.has_region);
    const char *hk2 = "<EventNotificationAlert><eventType>VMD</eventType><eventState>active</eventState>"
                      "</EventNotificationAlert>";
    CHECK(hik_alert_parse(hk2, strlen(hk2), &ha) == 0 && !ha.has_region, "hikvision: motion has none");
}

static int g_sink_n, g_sink_type;
static det_box_t g_sink_box;
static void test_sink(int ch, int type, const det_box_t *b, time_t t)
{
    (void)ch;
    (void)t;
    ++g_sink_n;
    g_sink_type = type;
    g_sink_box = *b;
}

static void test_det_box_thin_grid(void)
{
    /* the log's thinning: a box a second at most, fewer while it stays */
    det_box_last_t last = { 0 };
    det_box_t a = { 0.1f, 0.1f, 0.2f, 0.2f }, moved = { 0.5f, 0.5f, 0.2f, 0.2f };
    CHECK(det_box_thin(&last, &a, 1000) && !det_box_thin(&last, &moved, 1000) && !det_box_thin(&last, &a, 1003) &&
              det_box_thin(&last, &moved, 1004) && det_box_thin(&last, &moved, 1004 + DET_THIN_S),
          "thinning: first, not twice a second, not while it stays, when it moves, every %d s", DET_THIN_S);
    CHECK(det_box_overlap(&a, &(det_box_t){ 0.25f, 0.25f, 0.1f, 0.1f }) && !det_box_overlap(&a, &moved),
          "overlap");

    /* cells: centres inside, or the box's centre */
    uint8_t bits[ACT_BYTES] = { 0 };
    det_box_t half = { 0, 0, 0.5f, 0.5f };
    act_box_bits(bits, &half);
    int set = 0;
    for (int i = 0; i < ACT_CELLS; ++i) set += bits[i >> 3] >> (i & 7) & 1;
    CHECK(set == (ACT_W / 2) * (ACT_H / 2), "a quarter of the picture: a quarter of the cells (%d)", set);
    memset(bits, 0, sizeof bits);
    act_box_bits(bits, &(det_box_t){ 0.51f, 0.51f, 0.001f, 0.001f });
    CHECK(bits[(9 * ACT_W + 16) >> 3] >> ((9 * ACT_W + 16) & 7) & 1, "a tiny box: its centre's cell");
    /* standing still: a parked car its first ACT_STILL_S seconds, what moves all its time */
    {
        act_track_t tr[ACT_TRACKS];
        memset(tr, 0, sizeof tr);
        det_box_t car = { 0.6f, 0.6f, 0.2f, 0.15f };
        int n = 0;
        for (uint32_t t = 5000; t < 5100; ++t) {
            det_box_t j = car;      /* the detector's jitter */
            j.x += (t & 1) * 0.005f;
            j.w -= (t & 2) * 0.004f;
            n += act_track_count(tr, &j, t);
        }
        CHECK(n == ACT_STILL_S, "a parked car: its first %d s counted, not 100 (%d)", ACT_STILL_S, n);
        int walk = 0, slow = 0, cars = 0;
        for (uint32_t t = 5100; t < 5150; ++t) {
            /* a walker crossing, a box width a second, beside the parked car */
            walk += act_track_count(tr, &(det_box_t){ (t - 5100) * 0.01f, 0.1f, 0.01f, 0.2f }, t);
            /* one walking slowly, a fifth of its width a second */
            slow += act_track_count(tr, &(det_box_t){ (t - 5100) * 0.004f, 0.4f, 0.02f, 0.1f }, t);
            cars += act_track_count(tr, &car, t);
        }
        CHECK(walk == 50 && slow == 50 && cars == 0, "people walking: every second (%d, %d), the car still not (%d)", walk,
              slow, cars);
        /* the car gone longer than ACT_GONE_S: a car there again is a new one */
        n = 0;
        for (uint32_t t = 5150 + ACT_GONE_S + 1; t < 5150 + ACT_GONE_S + 61; ++t) n += act_track_count(tr, &car, t);
        CHECK(n == ACT_STILL_S, "the car back after %d s: counted %d s again (%d)", ACT_GONE_S, ACT_STILL_S, n);
        /* moved: parked somewhere else, counted again */
        n = 0;
        for (uint32_t t = 5300; t < 5320; ++t) n += act_track_count(tr, &(det_box_t){ 0.1f, 0.6f, 0.2f, 0.15f }, t);
        CHECK(n == ACT_STILL_S, "parked elsewhere: its first %d s (%d)", ACT_STILL_S, n);
        /* more of them than tracks: the least recently seen makes room, nothing breaks */
        n = 0;
        for (int i = 0; i < ACT_TRACKS + 4; ++i)
            n += act_track_count(tr, &(det_box_t){ (i % 10) * 0.1f, i / 10 * 0.3f, 0.05f, 0.05f }, 5320);
        CHECK(n == ACT_TRACKS + 4, "a crowd: each new (%d)", n);
    }

    /* a 6 x 6 map's block (2, 3) moved */
    uint32_t map[6] = { 0, 0, 1u << 3, 0, 0, 0 };
    memset(bits, 0, sizeof bits);
    act_map_bits(bits, map, 6, 6);
    set = 0;
    for (int i = 0; i < ACT_CELLS; ++i) set += bits[i >> 3] >> (i & 7) & 1;
    CHECK(set > 0 && set <= (ACT_W / 6 + 1) * (ACT_H / 6 + 1) && (bits[(7 * ACT_W + 18) >> 3] >> ((7 * ACT_W + 18) & 7) & 1),
          "a map block's cells (%d)", set);

    /* records: dense and sparse, the shift, a torn one */
    uint16_t cnt[ACT_CELLS] = { 0 };
    cnt[0] = 3;
    cnt[100] = 1000;
    uint8_t rec[ACT_REC_MAX];
    size_t len = act_rec_encode(5, DET_GRID_PEOPLE, 7200, cnt, rec);
    uint32_t sum[ACT_CELLS] = { 0 };
    act_rec_t r;
    CHECK(len == 12 + ACT_BYTES + 2 + 4 && act_rec_decode(rec, len, &r, sum) == (long)len && r.cam == 5 &&
              r.kind == DET_GRID_PEOPLE && r.hour == 7200 && sum[0] >= 3 && sum[0] <= 4 && sum[100] >= 1000 &&
              sum[100] < 1004 && sum[1] == 0,
          "sparse record, shifted, nothing seen made 0 (%zu, %u %u)", len, sum[0], sum[100]);
    CHECK(act_rec_decode(rec, len - 1, &r, NULL) == 0, "a torn record: not whole");
    rec[20] ^= 1;
    CHECK(act_rec_decode(rec, len, &r, NULL) < 0, "a damaged record");
    for (int i = 0; i < ACT_CELLS; ++i) cnt[i] = (uint16_t)(i % 7 + 1);
    len = act_rec_encode(1, DET_GRID_MOTION, 3600, cnt, rec);
    memset(sum, 0, sizeof sum);
    CHECK(len == 12 + ACT_CELLS + 4 && act_rec_decode(rec, len, &r, sum) == (long)len && sum[13] == 7 && sum[14] == 1,
          "dense record (%zu)", len);
    memset(cnt, 0, sizeof cnt);
    CHECK(act_rec_encode(1, 0, 0, cnt, rec) == 0, "nothing: no record");
    /* the busiest cell rounded up past a byte: a shift more, never 0 */
    static const uint16_t BIG[] = { 511, 1023, 65535 };
    for (int i = 0; i < 3; ++i) {
        memset(cnt, 0, sizeof cnt);
        cnt[7] = BIG[i];
        cnt[8] = 1;
        memset(sum, 0, sizeof sum);
        len = act_rec_encode(1, 0, 0, cnt, rec);
        CHECK(act_rec_decode(rec, len, &r, sum) == (long)len && sum[7] >= BIG[i] && sum[7] <= BIG[i] * 1.01 + 256 &&
                  sum[8] >= 1,
              "%u kept (%u), the 1 beside it too", BIG[i], sum[7]);
    }

    /* the running grid: counted once a second, summed from files and RAM */
    char root[] = "/tmp/vigil-act-XXXXXX";
    CHECK(mkdtemp(root) != NULL, "a directory");
    activity_reset();
    activity_force(root);
    time_t t0 = 1798000000 - 1798000000 % 3600 + 600;
    det_box_t q1 = { 0, 0, 0.5f, 0.5f };
    for (int i = 0; i < 4; ++i) activity_box(2, DET_GRID_PEOPLE, &q1, t0);     /* one second */
    activity_box(2, DET_GRID_PEOPLE, &q1, t0 + 1);
    activity_box(2, DET_GRID_VEHICLES, &(det_box_t){ 0.5f, 0.5f, 0.5f, 0.5f }, t0 + 1);
    activity_map(2, map, 6, 6, t0 + 2);
    activity_box(2, DET_GRID_PEOPLE, &q1, t0 + 3600);   /* the next hour: the first goes to the queue */
    static uint32_t g3[ACT_KINDS][ACT_CELLS];
    activity_sum(3, t0 - 600, t0 + 3000, g3);
    CHECK(g3[DET_GRID_PEOPLE][0] == 2 && g3[DET_GRID_PEOPLE][ACT_CELLS - 1] == 0 &&
              g3[DET_GRID_VEHICLES][ACT_CELLS - 1] == 1 && g3[DET_GRID_MOTION][7 * ACT_W + 18] == 1,
          "the hour held: a second counted once (%u %u %u)", g3[DET_GRID_PEOPLE][0], g3[DET_GRID_VEHICLES][ACT_CELLS - 1],
          g3[DET_GRID_MOTION][7 * ACT_W + 18]);
    activity_flush();
    activity_sum(3, t0 - 600, t0 + 2 * 3600, g3);
    CHECK(g3[DET_GRID_PEOPLE][0] == 3, "written and read back, two hours (%u)", g3[DET_GRID_PEOPLE][0]);
    activity_sum(3, t0 + 3000, t0 + 2 * 3600, g3);
    CHECK(g3[DET_GRID_PEOPLE][0] == 1 && g3[DET_GRID_VEHICLES][ACT_CELLS - 1] == 0, "the second hour alone (%u)",
          g3[DET_GRID_PEOPLE][0]);
    activity_sum(4, t0 - 600, t0 + 2 * 3600, g3);
    CHECK(g3[DET_GRID_PEOPLE][0] == 0, "another camera's: none");
    /* a vehicle parked 2 minutes: its cells counted ACT_STILL_S, not 120 */
    det_box_t pk = { 0.75f, 0.75f, 0.25f, 0.25f };
    for (int i = 0; i < 120; ++i) activity_box(6, DET_GRID_VEHICLES, &pk, t0 + 100 + i);
    activity_box(6, DET_GRID_VEHICLES, &q1, t0 + 400);  /* the last second gathered goes in */
    activity_sum(7, t0 - 600, t0 + 3000, g3);
    CHECK(g3[DET_GRID_VEHICLES][ACT_CELLS - 1] == ACT_STILL_S, "a parked vehicle in the grid: %d s (%u)", ACT_STILL_S,
          g3[DET_GRID_VEHICLES][ACT_CELLS - 1]);

    /* a torn tail is cut before the next append */
    char path[300];
    act_day_path(root, (uint32_t)(t0 - t0 % 3600), path, sizeof path);
    int fd = open(path, O_WRONLY | O_APPEND);
    CHECK(fd >= 0 && write(fd, "\x40\x00\x01", 3) == 3, "a torn record appended");
    if (fd >= 0) close(fd);
    activity_box(2, DET_GRID_PEOPLE, &q1, t0 + 5);
    activity_flush();
    activity_sum(3, t0 - 600, t0 + 3000, g3);
    CHECK(g3[DET_GRID_PEOPLE][0] == 3, "the torn tail cut, the new record read (%u)", g3[DET_GRID_PEOPLE][0]);
    /* a motion map's moved blocks: their bounds, a motion box for the log */
    det_box_reset();
    det_box_set_sink(test_sink);
    uint32_t m2[6] = { 0, 1u << 1, 1u << 4, 0, 0, 0 };
    det_motion_map(5, m2, 6, 6, t0 + 30);
    CHECK(g_sink_n == 1 && g_sink_type == REC_EV_MOTION && box_is(&g_sink_box, 1 / 6.0f, 1 / 6.0f, 4 / 6.0f, 2 / 6.0f),
          "a motion map: the moved blocks' bounds logged (%d)", g_sink_n);
    det_box_set_sink(NULL);
    /* no recording disk: nothing gathered, not even in RAM */
    activity_force(NULL);
    activity_reset();
    activity_box(3, DET_GRID_PEOPLE, &q1, t0 + 7);
    CHECK(activity_sum(4, t0 - 600, t0 + 3000, g3) < 0 && g3[DET_GRID_PEOPLE][0] == 0,
          "no recording disk: no grid, none held");
    activity_force(root);
    activity_sum(4, t0 - 600, t0 + 3000, g3);
    CHECK(g3[DET_GRID_PEOPLE][0] == 0, "and nothing gathered meanwhile");
    activity_force(NULL);
    activity_reset();
    fs_rm_rf(root);
}

static void test_ai_area_filter(void)
{
    /* two events of camera 1 and one of camera 2; their boxes */
    ai_event_t ev[4];
    memset(ev, 0, sizeof ev);
    ev[0] = (ai_event_t){ .time = 1000, .dur_ms = 5000, .cam = 1, .type = REC_EV_HUMAN };
    ev[1] = (ai_event_t){ .time = 1010, .dur_ms = 0, .cam = 1, .type = REC_EV_MOTION };
    ev[2] = (ai_event_t){ .time = 1020, .dur_ms = 3000, .cam = 2, .type = REC_EV_HUMAN };
    ev[3] = (ai_event_t){ .time = 1030, .dur_ms = 1000, .cam = 1, .type = REC_EV_VEHICLE };
    rec_box_t bx[] = {
        { .time = 1001, .cam = 1, .type = REC_EV_HUMAN, .x = 0, .y = 0, .w = 50, .h = 50 },
        { .time = 1004, .cam = 1, .type = REC_EV_HUMAN, .x = 200, .y = 200, .w = 50, .h = 50 },
        { .time = 1009, .cam = 1, .type = REC_EV_HUMAN, .x = 100, .y = 100, .w = 50, .h = 50 },   /* after its end */
        { .time = 1021, .cam = 2, .type = REC_EV_HUMAN, .x = 0, .y = 0, .w = 255, .h = 255 },
        { .time = 1031, .cam = 1, .type = REC_EV_HUMAN, .x = 0, .y = 0, .w = 255, .h = 255 },     /* another type */
    };
    ai_event_t e2[4];
    memcpy(e2, ev, sizeof ev);
    int n = ai_events_boxes(e2, 4, bx, 5, NULL);
    CHECK(n == 4 && e2[0].n_boxes == 2 && e2[0].box[1][0] == 200 && e2[1].n_boxes == 0 && e2[2].n_boxes == 1 &&
              e2[3].n_boxes == 0,
          "boxes by camera, type and time (%d %d %d)", e2[0].n_boxes, e2[2].n_boxes, e2[3].n_boxes);
    /* the bottom right corner: the person's second box, camera 2's whole picture */
    det_box_t area = { 0.75f, 0.75f, 0.25f, 0.25f };
    memcpy(e2, ev, sizeof ev);
    n = ai_events_boxes(e2, 4, bx, 5, &area);
    CHECK(n == 2 && e2[0].cam == 1 && e2[0].type == REC_EV_HUMAN && e2[1].cam == 2,
          "the area: the events with a box in it, none without boxes (%d)", n);
    area = (det_box_t){ 0.39f, 0.39f, 0.02f, 0.02f };    /* the box after the event's end */
    memcpy(e2, ev, sizeof ev);
    n = ai_events_boxes(e2, 4, bx, 5, &area);
    CHECK(n == 1 && e2[0].cam == 2, "a box after its event's end is not its (%d)", n);
    /* an event with no box of its own time: the box thinned out was where
     * the last one kept, up to DET_THIN_S before it, was; not older */
    ai_event_t late[2] = {
        { .time = 1012, .dur_ms = 2000, .cam = 1, .type = REC_EV_HUMAN },
        { .time = 1030, .dur_ms = 1000, .cam = 1, .type = REC_EV_HUMAN },
    };
    rec_box_t lb[] = { bx[2] };   /* 1009, 100,100 */
    area = (det_box_t){ 0.39f, 0.39f, 0.02f, 0.02f };
    n = ai_events_boxes(late, 2, lb, 1, &area);
    CHECK(n == 1 && late[0].time == 1012 && late[0].n_boxes == 1 && late[0].box[0][0] == 100,
          "a later event in the same place: the box kept just before it (%d)", n);
}

/* ---- loitering (loiter.h) and the day's summary (day_sum.h) ------------------------------------ */

static loiter_obj_t lobj(float x, float y, float w, float h, unsigned cls)
{
    return (loiter_obj_t){ { x, y, w, h }, cls };
}

static void test_loiter_tracker(void)
{
    loiter_trk_t t;
    memset(&t, 0, sizeof t);
    loiter_cfg_t c = { .secs = 10, .kinds = LOITER_PERSON | LOITER_VEHICLE, .has_area = 1,
                       .area = { 0.5f, 0.5f, 0.5f, 0.5f } };
    loiter_hit_t h[LOITER_TRACKS];
    int64_t now = 1000;
    /* a person walking right along the bottom, one look a second, 3 %
     * of the picture a look; then standing in the area */
    int n = 0, first = 0, id = 0;
    float x = 0.1f;
    for (int i = 0; i < 40; ++i, now += 1000) {
        if (x < 0.6f) x += 0.03f;
        loiter_obj_t o = lobj(x, 0.6f, 0.08f, 0.3f, LOITER_PERSON);
        n = loiter_update(&t, &c, &o, 1, 1, now, h, LOITER_TRACKS);
        if (n && !first) {
            first = i;
            id = h[0].id;
            CHECK(h[0].first && h[0].secs >= 10, "the first report says so (%d s)", h[0].secs);
        }
        if (n && first && i > first) CHECK(!h[0].first && h[0].id == id, "then the same track, not first");
    }
    /* its feet (0.9) enter the area at x + 0.04 >= 0.5: x 0.46, look 12;
     * ten seconds after, look 22 */
    CHECK(t.n == 1 && first >= 21 && first <= 23 && n == 1, "one track; loitering ten seconds after entering (look %d)",
          first);
    /* missed by two whole looks but within the lost time: kept, its
     * clock on; then gone after LOITER_LOST_MS */
    n = loiter_update(&t, &c, NULL, 0, 1, now, h, LOITER_TRACKS);
    CHECK(t.n == 1 && n == 1, "missed once: still there, still loitering");
    n = loiter_update(&t, &c, NULL, 0, 1, now + 1000, h, LOITER_TRACKS);
    CHECK(t.n == 1, "missed twice within %d ms: kept", LOITER_LOST_MS);
    loiter_update(&t, &c, NULL, 0, 1, now + LOITER_LOST_MS, h, LOITER_TRACKS);
    CHECK(t.n == 0, "missed and %d ms unseen: gone", LOITER_LOST_MS);

    /* a camera's boxes (not whole looks): no misses, lost by time only */
    memset(&t, 0, sizeof t);
    now = 100000;
    loiter_obj_t v = lobj(0.6f, 0.6f, 0.2f, 0.15f, LOITER_VEHICLE);
    for (int i = 0; i < 12; ++i, now += 1000) n = loiter_update(&t, &c, &v, 1, 0, now, h, LOITER_TRACKS);
    CHECK(n == 1 && h[0].cls == LOITER_VEHICLE, "a parked vehicle in the area loiters (%d)", n);
    now -= 1000;                        /* its last box */
    n = loiter_update(&t, &c, NULL, 0, 0, now + LOITER_GAP_MS - 1, h, LOITER_TRACKS);
    CHECK(t.n == 1, "a camera's silence: kept up to %d ms", LOITER_GAP_MS);
    n = loiter_update(&t, &c, NULL, 0, 0, now + LOITER_GAP_MS, h, LOITER_TRACKS);
    CHECK(t.n == 0 && n == 0, "then gone");

    /* outside the area: never; a class not watched: never */
    memset(&t, 0, sizeof t);
    loiter_cfg_t cp = c;
    cp.kinds = LOITER_VEHICLE;
    loiter_obj_t out = lobj(0.05f, 0.05f, 0.1f, 0.3f, LOITER_PERSON), in = lobj(0.6f, 0.6f, 0.1f, 0.3f, LOITER_PERSON);
    int any = 0;
    for (int i = 0; i < 30; ++i) any += loiter_update(&t, &c, &out, 1, 1, 200000 + i * 1000, h, LOITER_TRACKS);
    CHECK(!any, "standing outside the area is not loitering");
    memset(&t, 0, sizeof t);
    for (int i = 0; i < 30; ++i) any += loiter_update(&t, &cp, &in, 1, 1, 300000 + i * 1000, h, LOITER_TRACKS);
    CHECK(!any && t.n == 0, "people not watched: no track");

    /* leaving the area for longer than LOITER_OUT_MS starts the clock
     * again; a short step out does not */
    memset(&t, 0, sizeof t);
    now = 400000;
    for (int i = 0; i < 8; ++i, now += 1000) loiter_update(&t, &c, &in, 1, 1, now, h, LOITER_TRACKS);
    loiter_obj_t edge = lobj(0.45f, 0.3f, 0.1f, 0.15f, LOITER_PERSON);     /* feet at 0.45: out */
    loiter_update(&t, &c, &edge, 1, 1, now, h, LOITER_TRACKS);
    now += 1000;
    n = 0;
    for (int i = 0; i < 3; ++i, now += 1000) n += loiter_update(&t, &c, &in, 1, 1, now, h, LOITER_TRACKS);
    CHECK(n >= 1, "a second out of the area: its clock went on (%d)", n);
    memset(&t, 0, sizeof t);
    now = 500000;
    for (int i = 0; i < 8; ++i, now += 1000) loiter_update(&t, &c, &in, 1, 1, now, h, LOITER_TRACKS);
    for (int i = 0; i < 5; ++i, now += 1000) loiter_update(&t, &c, &edge, 1, 1, now, h, LOITER_TRACKS);
    n = 0;
    for (int i = 0; i < 5; ++i, now += 1000) n += loiter_update(&t, &c, &in, 1, 1, now, h, LOITER_TRACKS);
    CHECK(n == 0, "five seconds out: its clock started again (%d)", n);

    /* two people side by side keep their own tracks; a one-look false
     * find is dropped */
    memset(&t, 0, sizeof t);
    now = 600000;
    loiter_obj_t two[2] = { lobj(0.55f, 0.6f, 0.08f, 0.3f, LOITER_PERSON), lobj(0.75f, 0.6f, 0.08f, 0.3f, LOITER_PERSON) };
    for (int i = 0; i < 12; ++i, now += 1000) n = loiter_update(&t, &c, two, 2, 1, now, h, LOITER_TRACKS);
    CHECK(n == 2 && h[0].id != h[1].id && t.n == 2, "two people: two tracks loitering (%d, %d)", n, t.n);
    loiter_obj_t ghost[3] = { two[0], two[1], lobj(0.1f, 0.1f, 0.05f, 0.05f, LOITER_PERSON) };
    loiter_update(&t, &c, ghost, 3, 1, now, h, LOITER_TRACKS);
    loiter_update(&t, &c, two, 2, 1, now + 1000, h, LOITER_TRACKS);
    CHECK(t.n == 2, "a find seen once is dropped at the next look (%d)", t.n);

    int has;
    det_box_t a;
    CHECK(loiter_area_parse("", &has, &a) == 0 && !has && loiter_area_parse("0.25,0.4,0.5,0.6", &has, &a) == 0 && has &&
              near(a.h, 0.6f) && loiter_area_parse("0.7,0,0.5,0.5", &has, &a) < 0 &&
              loiter_area_parse("0,0,0.5", &has, &a) < 0 && loiter_area_parse("0,0,0.5,0.5x", &has, &a) < 0,
          "loiter_area: empty, inside the picture, four numbers");
    CHECK(loiter_kinds_of("people") == LOITER_PERSON && loiter_kinds_of("vehicles") == LOITER_VEHICLE &&
              loiter_kinds_of("both") == (LOITER_PERSON | LOITER_VEHICLE),
          "loiter_kinds");
}

/* The hub: Recorder events' rule switches a camera on; a stay is the
 * camera's loitering event, the recorder's; the camera's own boxes feed
 * it where the recorder does not look. */
static void test_loiter_hub(void)
{
    vigil_config_t *c = calloc(1, sizeof *c);
    config_defaults(c);
    c->n_cameras = 2;
    for (int i = 0; i < 2; ++i) {
        snprintf(c->cameras[i].addr.protocol, sizeof c->cameras[i].addr.protocol, "rtsp");
        c->cameras[i].enabled = 1;
        c->cameras[i].loiter_s = 5;
        snprintf(c->cameras[i].loiter_kinds, sizeof c->cameras[i].loiter_kinds, "both");
    }
    c->n_alarm_rules = 1;
    config_alarm_rule_t *r = &c->alarm_rule[0];
    memset(r, 0, sizeof *r);
    snprintf(r->source, sizeof r->source, "rec_loiter");
    r->camera = 1;
    r->enabled = 1;
    loiter_reset();
    cam_events_reset();
    loiter_apply(c);
    CHECK(loiter_watching(0) == (LOITER_PERSON | LOITER_VEHICLE) && !loiter_watching(1), "only the camera switched on");
    CHECK(recdet_kinds(c, 0) & CH_EV_LOITER, "recdet: Loitering makes the camera looked at");
    loiter_obj_t p = lobj(0.4f, 0.4f, 0.1f, 0.3f, LOITER_PERSON);
    for (int i = 0; i < 7; ++i) loiter_look(0, &p, 1, 1000000 + i * 1000);
    CHECK(cam_events_held(0, time(NULL)) & CH_EV_LOITER, "a stay of 6 s on camera 1: its loitering event");
    loiter_look(1, &p, 1, 1000000);
    CHECK(!(cam_events_held(1, time(NULL)) & CH_EV_LOITER), "camera 2: nothing");
    free(c);
    loiter_reset();
    cam_events_reset();
}

static void test_day_summary(void)
{
    ai_event_t ev[8];
    memset(ev, 0, sizeof ev);
    /* a person at the door, reported again and again; a car; the person
     * again elsewhere at once; a motion (not shown); two plates */
    ev[0] = (ai_event_t){ .time = 1000, .dur_ms = 5000, .cam = 1, .type = REC_EV_HUMAN, .n_boxes = 1, .box = { { 10, 10, 20, 60 } } };
    ev[1] = (ai_event_t){ .time = 1030, .dur_ms = 5000, .cam = 1, .type = REC_EV_HUMAN, .n_boxes = 1, .box = { { 12, 10, 20, 60 } },
                          .img = 77, .img_pics = 2 };
    ev[2] = (ai_event_t){ .time = 1031, .dur_ms = 2000, .cam = 1, .type = REC_EV_VEHICLE, .recorded = 1 };
    ev[3] = (ai_event_t){ .time = 1040, .dur_ms = 2000, .cam = 1, .type = REC_EV_HUMAN, .n_boxes = 1, .box = { { 200, 150, 20, 60 } } };
    ev[4] = (ai_event_t){ .time = 1041, .cam = 1, .type = REC_EV_MOTION };
    ev[5] = (ai_event_t){ .time = 1050, .cam = 1, .type = REC_EV_PLATE, .plate = "A123BC" };
    ev[6] = (ai_event_t){ .time = 1052, .cam = 1, .type = REC_EV_PLATE, .plate = "X999XX" };
    ev[7] = (ai_event_t){ .time = 1200, .dur_ms = 1000, .cam = 1, .type = REC_EV_HUMAN, .n_boxes = 1, .box = { { 12, 10, 20, 60 } } };
    day_tile_t t[16];
    int n = day_sum_tiles(ev, 8, 60, t, 16);
    CHECK(n == 6, "tiles: the person once, the car, the other person, two plates, the person later (%d)", n);
    CHECK(t[0].events == 2 && t[0].img == 77 && t[0].time == 1000 && t[0].last == 1035 && t[0].pic_time == 1030,
          "the person at the door: one tile of two events, the camera's picture of the second (%d %llu)", t[0].events,
          (unsigned long long)t[0].img);
    CHECK(t[1].type == REC_EV_VEHICLE && t[1].recorded && !t[1].has_box && t[2].type == REC_EV_HUMAN && t[2].box[0] == 200,
          "the car, the other person");
    CHECK(t[3].type == REC_EV_PLATE && !strcmp(t[3].plate, "A123BC") && !strcmp(t[4].plate, "X999XX"),
          "two plates are two tiles");
    CHECK(t[5].time == 1200, "the person 165 s after the last: a tile of its own");
    n = day_sum_tiles(ev, 8, 300, t, 3);
    CHECK(n == 3 && t[0].events == 3 && t[0].last == 1201,
          "at most `max` tiles; the person's return still joins the first when there is no room (%d %d)", n, t[0].events);
    n = day_sum_tiles(ev, 8, 300, t, 16);
    CHECK(n == 5 && t[0].events == 3, "a longer gap folds the person's return into the first tile (%d)", n);
    det_box_t cr;
    uint8_t small[4] = { 120, 120, 10, 30 }, edge[4] = { 240, 0, 15, 255 };
    day_sum_crop(small, 1.0f, 0.25f, &cr);
    CHECK(near(cr.w, cr.h) && cr.w >= 0.25f && cr.x <= 120 / 255.0f && cr.x + cr.w >= 130 / 255.0f, "a small box: a "
          "square crop around it, at least a quarter (%.3f %.3f %.3f %.3f)", cr.x, cr.y, cr.w, cr.h);
    day_sum_crop(edge, 1.0f, 0.25f, &cr);
    CHECK(cr.x >= 0 && cr.y >= 0 && cr.x + cr.w <= 1.0001f && cr.y + cr.h <= 1.0001f, "a crop inside the picture");
}

/* Faces' likeness (face_emb.h): the int8 form, its records, the
 * alignment's fit, the day files searched newest first. */
static void test_face_emb(void)
{
    float f[FACE_EMB_DIM], g[FACE_EMB_DIM];
    for (int i = 0; i < FACE_EMB_DIM; ++i) {
        f[i] = sinf((float)i * 0.37f) * 3.0f;
        g[i] = f[i] + 0.4f * cosf((float)i * 1.3f);
    }
    double d = 0, nf = 0, ng = 0;
    for (int i = 0; i < FACE_EMB_DIM; ++i) d += f[i] * g[i], nf += f[i] * f[i], ng += g[i] * g[i];
    int8_t a[FACE_EMB_DIM], b[FACE_EMB_DIM], z[FACE_EMB_DIM];
    float zero[FACE_EMB_DIM] = { 0 };
    CHECK(face_emb_quant(f, FACE_EMB_DIM, a) == 0 && face_emb_quant(g, FACE_EMB_DIM, b) == 0 &&
              face_emb_quant(zero, FACE_EMB_DIM, z) < 0,
          "quantised: two faces; all zero is none");
    int c = face_emb_cos(a, b), want = (int)lrint(1000 * d / sqrt(nf * ng));
    CHECK(abs(c - want) <= 10 && face_emb_cos(a, a) == 1000, "int8 cosine within 0.01 of the float's (%d, %d)", c, want);
    face_emb_t e = { 1797000000123LL, 7, { 0 } }, e2;
    memcpy(e.v, a, sizeof a);
    uint8_t rec[FACE_EMB_REC];
    face_emb_encode(&e, rec);
    CHECK(face_emb_decode(&e2, rec) == 0 && e2.time_ms == e.time_ms && e2.cam == 7 && !memcmp(e2.v, a, sizeof a),
          "a record round trip (%d bytes)", FACE_EMB_REC);
    rec[40] ^= 1;
    CHECK(face_emb_decode(&e2, rec) < 0, "a changed byte fails its CRC");
    /* the template itself: the identity; scaled by 2, turned 90 degrees, moved */
    static const float tm[10] = { 38.2946f, 51.6963f, 73.5318f, 51.5014f, 56.0252f, 71.7366f, 41.5493f, 92.3655f,
                                  70.7299f, 92.2041f };
    float m[6], kp[10];
    CHECK(face_align_fit(tm, m) == 0 && fabsf(m[0] - 1) < 1e-4f && fabsf(m[3]) < 1e-4f && fabsf(m[2]) < 1e-3f &&
              fabsf(m[5]) < 1e-3f,
          "the template's own landmarks: no change (%.4f %.4f %.3f %.3f)", m[0], m[3], m[2], m[5]);
    for (int i = 0; i < 5; ++i) {           /* x' = -2y + 500, y' = 2x + 100: the template turned and doubled */
        kp[2 * i] = -2 * tm[2 * i + 1] + 500;
        kp[2 * i + 1] = 2 * tm[2 * i] + 100;
    }
    int ok = face_align_fit(kp, m) == 0;
    for (int i = 0; ok && i < 5; ++i) {
        float u = m[0] * kp[2 * i] + m[1] * kp[2 * i + 1] + m[2], v = m[3] * kp[2 * i] + m[4] * kp[2 * i + 1] + m[5];
        ok = fabsf(u - tm[2 * i]) < 0.01f && fabsf(v - tm[2 * i + 1]) < 0.01f;
    }
    CHECK(ok, "a face turned and twice as large: each landmark back on the template");
    float same[10] = { 5, 5, 5, 5, 5, 5, 5, 5, 5, 5 };
    CHECK(face_align_fit(same, m) < 0, "landmarks all in one place: no fit");

    /* kept and searched: three faces of a person (a's), one other (b turned
     * away); newest first; by camera; the window */
    char dir[] = "/tmp/vigil-faces-XXXXXX";
    CHECK(mkdtemp(dir) != NULL, "a directory");
    char root[64];
    snprintf(root, sizeof root, "%s/" FACE_EMB_DIR, dir);
    int8_t other[FACE_EMB_DIM];
    for (int i = 0; i < FACE_EMB_DIM; ++i) other[i] = (int8_t)(i % 2 ? 11 : -11);
    int64_t t0 = 1797000000000LL;
    const struct { int64_t t; int cam; const int8_t *v; } K[] = {
        { t0, 1, a }, { t0 + 60000, 2, b }, { t0 + 86400000, 1, other }, { t0 + 2 * 86400000, 3, a },
    };
    for (int i = 0; i < 4; ++i) {
        face_emb_t k = { K[i].t, K[i].cam, { 0 } };
        memcpy(k.v, K[i].v, FACE_EMB_DIM);
        CHECK(face_emb_append(root, &k) == 0, "kept %d", i);
    }
    face_hit_t h[8];
    int n = face_emb_search(root, a, FACE_EMB_MATCH, t0 - 1000, t0 + 3 * 86400000LL, 0, h, 8);
    CHECK(n == 3 && h[0].cam == 3 && h[1].cam == 2 && h[2].cam == 1 && h[0].cos == 1000 && h[1].cos >= 900,
          "a's face: three, newest first, the other person not (%d)", n);
    n = face_emb_search(root, a, FACE_EMB_MATCH, t0 - 1000, t0 + 3 * 86400000LL, 1ull << 0, h, 8);
    CHECK(n == 1 && h[0].cam == 1, "camera 1 only (%d)", n);
    n = face_emb_search(root, a, FACE_EMB_MATCH, t0 + 30000, t0 + 86400000LL, 0, h, 8);
    CHECK(n == 1 && h[0].cam == 2, "a window: the second only (%d)", n);
    CHECK(face_emb_find(root, 2, t0 + 61500, &e2) == 0 && !memcmp(e2.v, b, sizeof b) &&
              face_emb_find(root, 2, t0 + 70000, &e2) < 0,
          "found again by camera and time, within 3 s");
    {   /* a face kept a second before midnight, its picture 1.5 s after: the last day's file */
        time_t tt = (time_t)(t0 / 1000) + 5 * 86400;
        struct tm lt;
        localtime_r(&tt, &lt);
        lt.tm_hour = lt.tm_min = lt.tm_sec = 0;
        lt.tm_isdst = -1;
        int64_t mid = (int64_t)mktime(&lt) * 1000;
        face_emb_t k6 = { mid - 1000, 5, { 0 } };
        memcpy(k6.v, b, FACE_EMB_DIM);
        face_emb_append(root, &k6);
        CHECK(face_emb_find(root, 5, mid + 1500, &e2) == 0 && e2.time_ms == mid - 1000,
              "found again over midnight, in the last day's file");
    }
    /* a torn last record (a power cut) is not read, and the next append cuts it */
    char path[128];
    snprintf(path, sizeof path, "%s/%08d.emb", root, 0);
    {
        time_t tt = (time_t)(t0 / 1000);
        struct tm lt;
        localtime_r(&tt, &lt);
        snprintf(path, sizeof path, "%s/%04d%02d%02d.emb", root, lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday);
    }
    FILE *fp = fopen(path, "ab");
    if (fp) {
        fwrite("torn", 1, 4, fp);
        fclose(fp);
    }
    n = face_emb_search(root, a, FACE_EMB_MATCH, t0 - 1000, t0 + 120000, 0, h, 8);
    face_emb_t k5 = { t0 + 90000, 4, { 0 } };
    memcpy(k5.v, a, FACE_EMB_DIM);
    face_emb_append(root, &k5);
    int n2 = face_emb_search(root, a, FACE_EMB_MATCH, t0 - 1000, t0 + 120000, 0, h, 8);
    CHECK(n == 2 && n2 == 3 && h[0].cam == 4, "a torn tail: not read, cut before the next one (%d, %d)", n, n2);
    CHECK(face_emb_search("/nonexistent/vigil-faces", a, 0, 0, t0, 0, h, 8) < 0, "no directory: -1");
    fs_rm_rf(dir);
}

static void test_plate_majestic(void)
{
    plate_t pl[8];
    /* /api/v1/analytics as OpenIPC's wiki shows it: the latest event of
     * each detector under "sources"; a plate's text, chars, read, t. */
    const char *a = "{\"sources\":[{\"src\":\"motion\",\"active\":true,\"w\":3840,\"h\":2160,\"n\":1,\"r\":[[1,2,3,4,0,0]]},"
                    "{\"src\":\"plate\",\"active\":true,\"text\":\"" PLATE_RU "\",\"chars\":[99,97,91,98,99,96,95,99],"
                    "\"read\":7,\"t\":1795700820123456}]}";
    int n = plate_majestic_parse(a, strlen(a), pl, 8);
    CHECK(n == 1 && !strcmp(pl[0].text, PLATE_RU) && pl[0].time_us == 1795700820123456ull &&
              !strcmp(pl[0].object, "7") && pl[0].conf == 91 && pl[0].src == PLATE_SRC_MAJESTIC,
          "majestic: the plate among the sources, its least sure character's confidence: %d", n);
    /* one /ws/analytics frame: a single entry */
    const char *one = "{\"src\":\"plate\",\"active\":true,\"text\":\"O001OO 178\",\"read\":2}";
    n = plate_majestic_parse(one, strlen(one), pl, 8);
    CHECK(n == 1 && !strcmp(pl[0].text, "O001OO 178") && pl[0].conf == -1 && !pl[0].time_us && !strcmp(pl[0].object, "2"),
          "majestic: one record");
    const char *gone = "{\"src\":\"plate\",\"active\":false,\"text\":\"O001OO 178\",\"read\":2}";
    CHECK(plate_majestic_parse(gone, strlen(gone), pl, 8) == 0, "majestic: a withdrawn plate is nothing new");
    const char *none = "{\"src\":\"plate\",\"text\":\"\"}";
    CHECK(plate_majestic_parse(none, strlen(none), pl, 8) == 0 && plate_majestic_parse("<html>", 6, pl, 8) == -1,
          "majestic: no text, not JSON");
    /* An event's whole-plate figure is its box's score (as ONVIF's
     * Likelihood and NETIP's CarPlateAccuracy), not its least sure
     * character's; an unconfirmed plate is marked. */
    const char *ev = "{\"src\":\"plate\",\"active\":true,\"text\":\"P704XM125\",\"chars\":[99,47,95,59,94,96,89,96,100],"
                     "\"read\":9,\"unconfirmed\":true,\"r\":[[1936,1064,364,269,2,20]]}";
    n = plate_majestic_parse(ev, strlen(ev), pl, 8);
    CHECK(n == 1 && pl[0].conf == 20 && pl[0].unconfirmed, "majestic: the box's score, unconfirmed (%d %d)", pl[0].conf,
          pl[0].unconfirmed);
    /* /api/v1/plates: no "src", numbered; its "conf" a percentage (1 is 1 %) */
    const char *ring = "{\"reads\":[{\"seq\":12,\"t\":1796025026548,\"text\":\"A123BC77\",\"conf\":1,"
                       "\"chars\":[99,99,99,99,99,99,99,99],\"vehicle\":0},"
                       "{\"seq\":11,\"t\":1796025020000,\"text\":\"P704XM125\",\"conf\":20,\"unconfirmed\":true,"
                       "\"why\":\"unsure\"}],\"newest\":12,\"vehicles\":{\"read\":1}}";
    n = plate_majestic_parse(ring, strlen(ring), pl, 8);
    CHECK(n == 2 && !strcmp(pl[0].object, "12") && pl[0].conf == 1 && !pl[0].unconfirmed &&
              pl[0].time_us == 1796025026548000ull && !strcmp(pl[1].object, "11") && pl[1].unconfirmed && pl[1].conf == 20,
          "majestic: the plates ring (%d: %s %d %d)", n, n > 0 ? pl[0].object : "", n > 0 ? pl[0].conf : -1,
          n > 1 ? pl[1].unconfirmed : -1);
    CHECK(plate_majestic_newest(ring, strlen(ring)) == 12 && plate_majestic_newest("{\"reads\":[]}", 12) == -1 &&
              plate_majestic_newest("<html>", 6) == -1,
          "majestic: the ring's newest read");
}

static void test_cam_events(void)
{
    cam_events_reset();
    memset(&g_cev, 0, sizeof g_cev);
    int id = cam_events_subscribe(cev_cb, NULL);
    CHECK(id >= 0, "subscribed");
    uint64_t cur = events_head();
    time_t t = 1800000000;

    /* A start holds until its stop, however long. */
    cam_event_report_at(2, CH_EV_MOTION, CAM_EV_START, CAM_EV_SRC_NETIP, "VideoMotion", t);
    CHECK(cam_events_held(2, t) == CH_EV_MOTION && cev_is(0, 2, CH_EV_MOTION, 1) && g_cev.n == 1,
          "start: held, one edge");
    CHECK(!strcmp(g_cev.ev[0].detail, "VideoMotion") && g_cev.ev[0].source == CAM_EV_SRC_NETIP &&
              g_cev.ev[0].time == t && g_cev.held_seen == CH_EV_MOTION,
          "the edge: detail, origin, time; the state readable from the callback");
    cam_event_report_at(2, CH_EV_MOTION, CAM_EV_START, CAM_EV_SRC_NETIP, "VideoMotion", t + 1);
    cam_events_tick(t + 600);
    CHECK(cam_events_held(2, t + 600) == CH_EV_MOTION && g_cev.n == 1, "a repeated start, ten minutes: no news");
    cam_event_report_at(2, CH_EV_MOTION, CAM_EV_STOP, CAM_EV_SRC_NETIP, NULL, t + 601);
    CHECK(cam_events_held(2, t + 601) == 0 && cev_is(1, 2, CH_EV_MOTION, 0) && g_cev.n == 2,
          "stop: off at once, an edge");
    CHECK(!strcmp(g_cev.ev[1].detail, "VideoMotion"), "the stop keeps what began it");

    /* A pulse: held CHANNEL_EVENT_HOLD s, its stop from the tick. */
    cam_event_report_at(0, CH_EV_LINE | CH_EV_HUMAN, CAM_EV_PULSE, CAM_EV_SRC_ONVIF, "Crossed", t);
    CHECK(cam_events_held(0, t) == (CH_EV_LINE | CH_EV_HUMAN) && g_cev.n == 4, "a pulse of two types: two starts");
    cam_events_tick(t + CHANNEL_EVENT_HOLD - 1);
    CHECK(g_cev.n == 4, "still held before the hold runs out");
    cam_event_report_at(0, CH_EV_LINE, CAM_EV_PULSE, CAM_EV_SRC_ONVIF, "Crossed", t + 3);
    cam_events_tick(t + CHANNEL_EVENT_HOLD);
    CHECK(g_cev.n == 5 && cev_is(4, 0, CH_EV_HUMAN, 0) && cam_events_held(0, t + CHANNEL_EVENT_HOLD) == CH_EV_LINE,
          "the other pulse renewed the line's hold; human ended");
    cam_events_tick(t + 3 + CHANNEL_EVENT_HOLD);
    CHECK(g_cev.n == 6 && cev_is(5, 0, CH_EV_LINE, 0), "then the line's");

    /* Two origins: held until both are done. */
    cam_event_report_at(1, CH_EV_TAMPER, CAM_EV_START, CAM_EV_SRC_NETIP, "VideoBlind", t);
    cam_event_report_at(1, CH_EV_TAMPER, CAM_EV_START, CAM_EV_SRC_ONVIF, "GlobalSceneChange", t);
    cam_event_report_at(1, CH_EV_TAMPER, CAM_EV_STOP, CAM_EV_SRC_ONVIF, NULL, t + 1);
    CHECK(cam_events_held(1, t + 1) == CH_EV_TAMPER && g_cev.n == 7, "one origin's stop leaves the other's start");
    /* An origin that lost its camera ends what it held. */
    cam_event_report_at(1, CH_EV_VIDEO_LOSS, CAM_EV_START, CAM_EV_SRC_NETIP, "VideoLoss", t + 1);
    cam_events_clear_at(1, CAM_EV_SRC_NETIP, t + 2);
    CHECK(cam_events_held(1, t + 2) == 0 && g_cev.n == 10, "cleared: both of its events end");
    /* A loss counts with nothing held too (the recorder's gate stops
     * trusting the camera's alarms), and only for a camera's own origin. */
    unsigned lost = cam_events_lost(5);
    cam_events_clear_at(5, CAM_EV_SRC_ONVIF, t + 2);
    CHECK(cam_events_lost(5) == lost + 1 && g_cev.n == 10, "a loss with nothing held: counted, no edge");
    cam_events_clear_at(5, CAM_EV_SRC_API, t + 2);
    CHECK(cam_events_lost(5) == lost + 1, "the API's clear is no loss");
    /* A stop from someone else does not end an API pulse. */
    cam_event_report_at(3, CH_EV_MOTION, CAM_EV_PULSE, CAM_EV_SRC_API, NULL, t);
    cam_event_report_at(3, CH_EV_MOTION, CAM_EV_STOP, CAM_EV_SRC_ONVIF, NULL, t + 1);
    CHECK(cam_events_held(3, t + 1) == CH_EV_MOTION, "another origin's stop leaves the pulse");
    cam_event_report_at(3, CH_EV_MOTION, CAM_EV_STOP, CAM_EV_SRC_API, NULL, t + 1);
    CHECK(cam_events_held(3, t + 1) == 0, "its own ends it");
    cam_event_report_at(-1, CH_EV_MOTION, CAM_EV_START, CAM_EV_SRC_API, NULL, t);
    cam_event_report_at(CHANNEL_MAX, CH_EV_MOTION, CAM_EV_START, CAM_EV_SRC_API, NULL, t);
    CHECK(g_cev.n == 12, "out-of-range channels ignored (%d)", g_cev.n);

    /* The events ring: each edge, with its type and state. */
    event_t e;
    int n = 0, ok = 1;
    while (events_next(&cur, &e)) {
        if (!e.cam_type) continue;
        const cam_event_t *c = &g_cev.ev[n];
        ok &= n < g_cev.n && e.ch == c->channel + 1 && e.cam_type == c->type && e.cam_active == c->active &&
              !strcmp(e.cam_detail, c->detail);
        ++n;
    }
    CHECK(ok && n == g_cev.n, "the ring has every edge (%d of %d)", n, g_cev.n);
    CHECK(g_cev.n > 0 && !strcmp(g_cev.ev[0].detail, "VideoMotion"), "first detail");

    cam_events_unsubscribe(id);
    cam_event_report_at(4, CH_EV_OTHER, CAM_EV_PULSE, CAM_EV_SRC_API, NULL, t);
    CHECK(g_cev.n == 12, "unsubscribed: not called");
    int ids[CAM_EV_SUBS + 1];
    for (int i = 0; i <= CAM_EV_SUBS; ++i) ids[i] = cam_events_subscribe(cev_cb, NULL);
    CHECK(ids[CAM_EV_SUBS] < 0, "at most CAM_EV_SUBS subscribers");
    for (int i = 0; i < CAM_EV_SUBS; ++i) cam_events_unsubscribe(ids[i]);
    cam_events_reset();

    /* The recorder's own detection is held apart from the camera's: each
     * gets its start edge (their alarm rules differ) while the other
     * holds the type, and the type is held while either does. */
    memset(&g_cev, 0, sizeof g_cev);
    id = cam_events_subscribe(cev_cb, NULL);
    cam_event_report_at(4, CH_EV_HUMAN, CAM_EV_START, CAM_EV_SRC_ONVIF, "People", t);
    cam_event_report_at(4, CH_EV_HUMAN, CAM_EV_PULSE, CAM_EV_SRC_RECORDER, "person 70%", t + 1);
    CHECK(g_cev.n == 2 && cev_is(0, 4, CH_EV_HUMAN, 1) && g_cev.ev[0].source == CAM_EV_SRC_ONVIF &&
              cev_is(1, 4, CH_EV_HUMAN, 1) && g_cev.ev[1].source == CAM_EV_SRC_RECORDER,
          "the recorder's start while the camera holds human (%d edges)", g_cev.n);
    cam_event_report_at(4, CH_EV_HUMAN, CAM_EV_STOP, CAM_EV_SRC_ONVIF, NULL, t + 2);
    CHECK(g_cev.n == 3 && cev_is(2, 4, CH_EV_HUMAN, 0) && g_cev.ev[2].source == CAM_EV_SRC_ONVIF &&
              cam_events_held(4, t + 2) == CH_EV_HUMAN,
          "the camera's stop: its edge, human still held by the recorder");
    cam_events_tick(t + 1 + CHANNEL_EVENT_HOLD);
    CHECK(g_cev.n == 4 && cev_is(3, 4, CH_EV_HUMAN, 0) && !cam_events_held(4, t + 1 + CHANNEL_EVENT_HOLD),
          "the recorder's hold runs out: its stop, nothing held");
    cam_events_unsubscribe(id);
    cam_events_reset();
}


/* ---- recording: full disk, quotas, schedule --------------------------------------- */

static void touch_at(const char *dir, const char *name, size_t size, time_t mtime)
{
    char path[512];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    for (size_t i = 0; i < size; ++i) fputc(0, f);
    fclose(f);
    struct timeval tv[2] = { { mtime, 0 }, { mtime, 0 } };
    utimes(path, tv);
}

static int exists_in(const char *dir, const char *name)
{
    char path[512];
    struct stat st;
    snprintf(path, sizeof path, "%s/%s", dir, name);
    return stat(path, &st) == 0;
}

/* ---- alarm rules (alarm.h) ------------------------------------------------------------ */

static struct {
    char log[512][160];
    int  n;
    int  buzzer;
} g_alm;

static void alm_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void alm_log(const char *fmt, ...)
{
    if (g_alm.n == 512) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_alm.log[g_alm.n++], sizeof g_alm.log[0], fmt, ap);
    va_end(ap);
}

static int alm_count(const char *prefix)
{
    int c = 0;
    for (int i = 0; i < g_alm.n; ++i) c += !strncmp(g_alm.log[i], prefix, strlen(prefix));
    return c;
}

static const char *alm_find(const char *prefix)
{
    for (int i = g_alm.n - 1; i >= 0; --i)
        if (!strncmp(g_alm.log[i], prefix, strlen(prefix))) return g_alm.log[i];
    return "";
}

static void alm_buzzer(void *u, int on) { (void)u; g_alm.buzzer = on; alm_log("buzzer %d", on); }
static void alm_record(void *u, int ch, time_t until) { (void)u; alm_log("record %d %lld", ch, (long long)until); }
static void alm_snapshot(void *u, int ch, const char *kind) { (void)u; alm_log("snapshot %d %s", ch, kind); }
static void alm_mail(void *u, const char *to, const char *subj, const char *body)
{
    (void)u;
    int lines = 0;
    for (const char *p = strstr(body, "\n\n"); p && *p; ++p) lines += *p == '\n';
    alm_log("mail to=%s subject=%s lines=%d", to, subj, lines - 2);
}
static void alm_post(void *u, const char *json) { (void)u; alm_log("post %s", json); }
static void alm_ptz(void *u, int ch, const char *preset) { (void)u; alm_log("ptz %d %s", ch, preset); }
static void alm_tg(void *u, int ch, time_t t, const char *text)
{
    (void)u;
    alm_log("telegram %d %lld %s", ch, (long long)t, text);
}

static void alm_hook(void *u, const char *hook, const alarm_hook_ev_t *ev)
{
    (void)u;
    alm_log("hook %s %s %d %s %u %lld", hook, ev->stop ? "stop" : "start", ev->ch, alarm_src_name(ev->src), ev->id,
            (long long)ev->time);
}

static config_alarm_rule_t *alm_rule(vigil_config_t *c, const char *src, int camera)
{
    config_alarm_rule_t *r = &c->alarm_rule[c->n_alarm_rules++];
    memset(r, 0, sizeof *r);
    snprintf(r->source, sizeof r->source, "%s", src);
    r->camera = camera;
    r->enabled = 1;
    memset(r->day, 0xff, sizeof r->day);   /* armed all week */
    r->cooldown = 30;
    return r;
}

static int alm_listed(alarm_entry_t *out, int max) { return alarm_list(out, max); }

static void test_alarms(void)
{
    static vigil_config_t c;
    config_defaults(&c);
    alarm_reset();
    memset(&g_alm, 0, sizeof g_alm);
    alarm_ops_t ops = { alm_buzzer, alm_record, alm_snapshot, alm_mail, alm_post, alm_ptz, alm_tg, alm_hook, NULL };
    alarm_set_ops(&ops);
    CHECK(c.alarm_actions.popup_secs == 10 && c.alarm_actions.buzzer_gpio == -1 && c.alarm_actions.record_post == 30 &&
              c.alarm_actions.mail_interval == 60 && c.n_alarm_rules == 0,
          "alarm_actions' defaults, no rules");
    CHECK(alarm_src_bit("motion") == 0 && alarm_src_bit("login_lockout") == ALARM_SRC_LOGIN_LOCKOUT &&
              !strcmp(alarm_src_name(ALARM_SRC_VIDEO_LOSS), "video_loss") && alarm_src_bit("nope") < 0 &&
              alarm_src_per_camera(ALARM_SRC_CAMERA_OFFLINE) && !alarm_src_per_camera(ALARM_SRC_DISK_FULL),
          "source names");
    alarm_apply(&c);
    time_t t = 1800000000;
    struct tm tm;
    localtime_r(&t, &tm);
    int day = (tm.tm_wday + 6) % 7, slot = tm.tm_hour * 2 + (tm.tm_min >= 30);
    alarm_entry_t l[16];
    alarm_rec_t rec;
    uint64_t cur = 0;

    /* No rule: listed while it lasts, nothing done. */
    alarm_report_at(0, 1, ALARM_ORIG_CAMERA, ALARM_START, "VideoMotion", t);
    alarm_process(t);
    int n = alm_listed(l, 16);
    CHECK(n == 1 && l[0].ch == 1 && l[0].src == 0 && l[0].active && !l[0].armed && l[0].rule == -1 && !l[0].actions &&
              !strcmp(l[0].detail, "VideoMotion") && g_alm.n == 0,
          "no rule: listed, not armed, no actions (%d, %d)", n, g_alm.n);
    alarm_report_at(0, 1, ALARM_ORIG_CAMERA, ALARM_STOP, NULL, t + 2);
    alarm_process(t + 2);
    CHECK(alm_listed(l, 16) == 0, "its stop: gone");
    CHECK(alarm_next(&cur, &rec) && rec.what == ALARM_REC_START && rec.ch == 1 && rec.time == t &&
              alarm_next(&cur, &rec) && rec.what == ALARM_REC_STOP && rec.time == t + 2 && !alarm_next(&cur, &rec),
          "the history: start and stop");

    /* Every camera's motion: everything; CAM2 (ch 1) has its own rule, off. */
    config_alarm_rule_t *r = alm_rule(&c, "motion", 0);
    r->popup = r->toast = r->record = r->mail = r->center = r->snapshot = r->buzzer = r->telegram = 1;
    r->record_cameras = 1ull << 3;          /* CAM4 */
    snprintf(r->hook, sizeof r->hook, "ha");
    r->ptz_camera = 3;
    snprintf(r->ptz_preset, sizeof r->ptz_preset, "2");
    config_alarm_rule_t *off = alm_rule(&c, "motion", 2);
    off->enabled = 0;
    alm_rule(&c, "disk_full", 0)->toast = 1;
    c.alarm_actions.buzzer_secs = 0;
    alarm_apply(&c);

    t += 100;
    alarm_report_at(0, 1, ALARM_ORIG_CAMERA, ALARM_START, NULL, t);
    alarm_process(t);
    CHECK(alm_listed(l, 16) == 1 && !l[0].armed && l[0].rule == 1 && g_alm.n == 0,
          "CAM2's own rule (off) comes before every camera's");
    alarm_report_at(0, 1, ALARM_ORIG_CAMERA, ALARM_STOP, NULL, t);
    alarm_report_at(0, 0, ALARM_ORIG_CAMERA, ALARM_START, "VideoMotion", t);
    alarm_process(t);
    n = alm_listed(l, 16);
    CHECK(n == 1 && l[0].ch == 0 && l[0].armed && l[0].rule == 0 &&
              l[0].actions == (ALARM_ACT_POPUP | ALARM_ACT_TOAST | ALARM_ACT_BUZZER | ALARM_ACT_RECORD |
                               ALARM_ACT_SNAPSHOT | ALARM_ACT_MAIL | ALARM_ACT_CENTER | ALARM_ACT_PTZ |
                               ALARM_ACT_TELEGRAM | ALARM_ACT_HOOK),
          "CAM1: every camera's rule, every action (%d, %x)", n, n ? l[0].actions : 0);
    {
        char tg[96];
        snprintf(tg, sizeof tg, "telegram 0 %lld ", (long long)t);
        CHECK(alm_count("telegram ") == 1 && alm_count(tg) == 1 && strstr(alm_find("telegram "), "Motion (VideoMotion)"),
              "telegram: the alarm's line, its channel and start, once: %s", alm_find("telegram "));
    }
    {
        char hk[96];
        snprintf(hk, sizeof hk, "hook ha start 0 motion %u %lld", l[0].id, (long long)t);
        CHECK(alm_count("hook ") == 1 && alm_count(hk) == 1, "the webhook ha: the start, once: %s", alm_find("hook "));
    }
    char want[96];
    snprintf(want, sizeof want, "record 0 %lld", (long long)t + 30);
    CHECK(alm_count(want) == 1 && alm_count("record 3 ") == 1 && alm_count("ptz 2 2") == 1 &&
              alm_count("snapshot 0 motion") == 1 && alm_count("buzzer 1") == 1,
          "record CAM1 and CAM4 until +record_post, PTZ CAM3 to preset 2, a snapshot, the buzzer");
    CHECK(strstr(alm_find("post "), "\"state\":\"start\"") && strstr(alm_find("post "), "\"source\":\"motion\"") &&
              strstr(alm_find("post "), "\"camera\":1"),
          "the alarm center gets the start: %s", alm_find("post "));
    CHECK(alm_count("mail") == 0, "the mail waits for others to join it");
    alarm_ui_t ui;
    CHECK(alarm_ui_next(&ui) && ui.kind == ALARM_UI_TOAST && ui.ch == 0 && !strcmp(ui.text, "Motion: VideoMotion") &&
              alarm_ui_next(&ui) && ui.kind == ALARM_UI_POPUP && ui.ch == 0 && ui.secs == 10 && !alarm_ui_next(&ui),
          "the screen: a toast and the popup for 10 s");

    /* Another camera within the gathering: one mail for both. */
    alarm_report_at(0, 2, ALARM_ORIG_CAMERA, ALARM_START, NULL, t + 2);
    alarm_process(t + 2);
    alarm_process(t + ALARM_MAIL_GATHER);
    CHECK(alm_count("mail") == 1 && strstr(alm_find("mail"), "subject=2 alarms lines=2") &&
              strstr(alm_find("mail"), "to= "),
          "one mail, two alarms: %s", alm_find("mail"));
    /* Recording is kept on while the alarm lasts. */
    alarm_process(t + 20);
    snprintf(want, sizeof want, "record 0 %lld", (long long)t + 50);
    CHECK(alm_count(want) == 1, "still on at +20: recorded until +50");

    /* A third after the mail: it waits for mail_interval. */
    alarm_report_at(0, 3, ALARM_ORIG_CAMERA, ALARM_START, NULL, t + 21);
    alarm_process(t + 30);
    CHECK(alm_count("mail") == 1, "the next mail waits for the interval");
    alarm_process(t + ALARM_MAIL_GATHER + 60);
    CHECK(alm_count("mail") == 2 && strstr(alm_find("mail"), "lines=1"), "then goes: %s", alm_find("mail"));

    /* Ends: the stop to the center, recording until +record_post, buzzer off. */
    g_alm.n = 0;
    for (int ch = 0; ch < 4; ++ch) alarm_report_at(0, ch, ALARM_ORIG_CAMERA, ALARM_STOP, NULL, t + 70);
    alarm_process(t + 70);
    snprintf(want, sizeof want, "record 0 %lld", (long long)t + 100);
    CHECK(alm_count(want) == 1 && alm_count("post ") == 3 && strstr(alm_find("post "), "\"state\":\"stop\"") &&
              g_alm.buzzer == 0 && alm_listed(l, 16) == 0,
          "stopped: the center told, recording winds down, the buzzer off, nothing listed");
    CHECK(alm_count("hook ha stop ") == 3 && alm_count("hook ha stop 0 motion") == 1,
          "the webhook told of each stop that ran actions (its own on_stop decides): %d", alm_count("hook ha stop "));

    /* The cooldown: a start within it runs nothing. */
    g_alm.n = 0;
    alarm_report_at(0, 0, ALARM_ORIG_CAMERA, ALARM_START, NULL, t + 80);
    alarm_process(t + 80);
    CHECK(alm_count("ptz") == 1, "past the cooldown: the actions");
    while (alarm_ui_next(&ui)) {}
    alarm_report_at(0, 0, ALARM_ORIG_CAMERA, ALARM_STOP, NULL, t + 81);
    alarm_report_at(0, 0, ALARM_ORIG_CAMERA, ALARM_START, NULL, t + 85);
    alarm_process(t + 85);
    CHECK(alm_listed(l, 16) == 1 && l[0].armed && l[0].cooled && !l[0].actions && alm_count("ptz") == 1 &&
              !alarm_ui_next(&ui),
          "a start within the cooldown: listed, no actions");
    alarm_report_at(0, 0, ALARM_ORIG_CAMERA, ALARM_STOP, NULL, t + 86);
    alarm_report_at(0, 0, ALARM_ORIG_CAMERA, ALARM_START, NULL, t + 110);
    alarm_process(t + 110);
    CHECK(alm_count("ptz") == 2, "after it: the actions again");
    alarm_report_at(0, 0, ALARM_ORIG_CAMERA, ALARM_STOP, NULL, t + 200);
    alarm_process(t + 200);
    while (alarm_ui_next(&ui)) {}

    /* Not armed in this half hour. */
    r = &c.alarm_rule[0];
    config_slot_set(r->day[day], slot, 0);
    alarm_apply(&c);
    g_alm.n = 0;
    alarm_report_at(0, 5, ALARM_ORIG_CAMERA, ALARM_START, NULL, t);
    alarm_process(t + 1);
    CHECK(alm_listed(l, 16) == 1 && !l[0].armed && g_alm.n == 0, "a half hour not armed: nothing done");
    alarm_report_at(0, 5, ALARM_ORIG_CAMERA, ALARM_STOP, NULL, t + 2);
    alarm_process(t + 2);
    config_slot_set(r->day[day], slot, 1);

    /* Latched, with the buzzer: kept after its stop until acknowledged. */
    r->latch = 1;
    r->cooldown = 0;
    c.alarm_actions.buzzer_secs = 0;
    alarm_apply(&c);
    t += 1000;
    alarm_report_at(0, 6, ALARM_ORIG_CAMERA, ALARM_START, NULL, t);
    alarm_process(t);
    alarm_report_at(0, 6, ALARM_ORIG_CAMERA, ALARM_STOP, NULL, t + 1);
    alarm_process(t + 1);
    n = alm_listed(l, 16);
    CHECK(n == 1 && !l[0].active && l[0].latched && !l[0].acked && l[0].end == t + 1 && g_alm.buzzer == 1 &&
              alarm_buzzing(),
          "latched: listed after its stop, the buzzer on");
    unsigned id = l[0].id;
    CHECK(alarm_ack(id + 100) == 0 && alarm_ack_by(id, "admin") == 1 && alm_listed(l, 16) == 0, "acknowledged: gone");
    alarm_process(t + 2);
    CHECK(g_alm.buzzer == 0 && !alarm_buzzing(), "and the buzzer stops");
    uint64_t c2 = alarm_head() - 1;
    CHECK(alarm_next(&c2, &rec) && rec.what == ALARM_REC_ACK && rec.id == id && !strcmp(rec.detail, "admin"),
          "the history says who acknowledged it");

    /* An acknowledged one that goes on: the buzzer stops, it stays listed while on. */
    alarm_report_at(0, 6, ALARM_ORIG_CAMERA, ALARM_START, NULL, t + 10);
    alarm_process(t + 10);
    CHECK(g_alm.buzzer == 1, "buzzer again");
    CHECK(alarm_ack(0) == 1 && alm_listed(l, 16) == 1 && l[0].acked && l[0].active, "ack all: still on, listed");
    alarm_process(t + 11);
    CHECK(g_alm.buzzer == 0, "silenced");
    alarm_report_at(0, 6, ALARM_ORIG_CAMERA, ALARM_STOP, NULL, t + 12);
    alarm_process(t + 12);
    CHECK(alm_listed(l, 16) == 0, "acknowledged and over: gone");

    /* buzzer_secs: the buzzer stops by itself. */
    c.alarm_actions.buzzer_secs = 5;
    alarm_apply(&c);
    alarm_report_at(0, 7, ALARM_ORIG_CAMERA, ALARM_START, NULL, t + 20);
    alarm_process(t + 20);
    CHECK(g_alm.buzzer == 1, "on");
    alarm_process(t + 25);
    CHECK(g_alm.buzzer == 0 && alm_listed(l, 16) == 1, "off after buzzer_secs, the alarm still listed");
    alarm_ack(0);
    alarm_report_at(0, 7, ALARM_ORIG_CAMERA, ALARM_STOP, NULL, t + 26);
    alarm_process(t + 26);

    /* Two origins hold one alarm; a pulse is held ALARM_PULSE_SECS. */
    alarm_report_at(ALARM_SRC_VIDEO_LOSS, 2, ALARM_ORIG_CAMERA, ALARM_START, "VideoLoss", t + 30);
    alarm_report_at(ALARM_SRC_VIDEO_LOSS, 2, ALARM_ORIG_STATE, ALARM_START, "no video", t + 30);
    alarm_report_at(ALARM_SRC_VIDEO_LOSS, 2, ALARM_ORIG_CAMERA, ALARM_STOP, NULL, t + 31);
    alarm_process(t + 31);
    CHECK(alm_listed(l, 16) == 1 && l[0].active && !strcmp(l[0].detail, "VideoLoss"), "one origin left: still on");
    alarm_report_at(ALARM_SRC_VIDEO_LOSS, 2, ALARM_ORIG_STATE, ALARM_STOP, NULL, t + 32);
    alarm_report_at(ALARM_SRC_LOGIN_LOCKOUT, 4, ALARM_ORIG_AUTH, ALARM_PULSE, "10.0.0.9", t + 32);
    alarm_process(t + 32);
    n = alm_listed(l, 16);
    CHECK(n == 1 && l[0].src == ALARM_SRC_LOGIN_LOCKOUT && l[0].ch == -1 && !strcmp(l[0].detail, "10.0.0.9"),
          "video loss over; a lockout (the system's: channel -1)");
    alarm_process(t + 32 + ALARM_PULSE_SECS - 1);
    CHECK(alm_listed(l, 16) == 1, "held");
    alarm_process(t + 32 + ALARM_PULSE_SECS);
    CHECK(alm_listed(l, 16) == 0, "its hold ran out");

    /* A system alarm with its rule (camera 0). */
    while (alarm_ui_next(&ui)) {}
    alarm_report_at(ALARM_SRC_DISK_FULL, -1, ALARM_ORIG_STATE, ALARM_START, "CAM1, CAM2", t + 50);
    alarm_process(t + 50);
    CHECK(alm_listed(l, 16) == 1 && l[0].armed && l[0].actions == ALARM_ACT_TOAST && alarm_ui_next(&ui) &&
              ui.kind == ALARM_UI_TOAST && ui.ch == -1 && !strcmp(ui.text, "Disk full: CAM1, CAM2"),
          "disk full: its rule's toast");
    alarm_report_at(ALARM_SRC_DISK_FULL, -1, ALARM_ORIG_STATE, ALARM_STOP, NULL, t + 51);
    alarm_process(t + 51);

    /* One alarm per subject: two disks warn, each an alarm of its own with
     * its own actions and its own stop; a share lost likewise, without a
     * rule. */
    CHECK(alarm_src_bit("nas_lost") == ALARM_SRC_NAS_LOST && alarm_src_bit("disk_warning") == ALARM_SRC_DISK_WARN &&
              !strcmp(alarm_src_label(ALARM_SRC_NAS_LOST), "Network storage lost") &&
              !strcmp(alarm_src_label(ALARM_SRC_DISK_WARN), "Disk health warning") &&
              !alarm_src_per_camera(ALARM_SRC_NAS_LOST) && !alarm_src_per_camera(ALARM_SRC_DISK_WARN),
          "the new sources: appended, the recorder's own");
    config_alarm_rule_t *wr = alm_rule(&c, "disk_warning", 0);
    wr->toast = wr->mail = 1;
    alarm_apply(&c);
    time_t w = t + 300;
    alarm_process(w - 100);                     /* the mail gathered before goes */
    while (alarm_ui_next(&ui)) {}
    g_alm.n = 0;
    alarm_report_subject_at(ALARM_SRC_DISK_WARN, "sda", ALARM_ORIG_SYSTEM, ALARM_START, "sda: 8 reallocated sectors", w);
    alarm_report_subject_at(ALARM_SRC_DISK_WARN, "sdb", ALARM_ORIG_SYSTEM, ALARM_START, "sdb: too hot (61 °C)", w);
    alarm_report_subject_at(ALARM_SRC_NAS_LOST, "office", ALARM_ORIG_SYSTEM, ALARM_START,
                            "office: the server did not answer", w);
    alarm_process(w);
    n = alm_listed(l, 16);
    CHECK(n == 3 && l[0].src == ALARM_SRC_DISK_WARN && l[0].ch == -1 && !strcmp(l[0].detail, "sda: 8 reallocated sectors") &&
              l[1].src == ALARM_SRC_DISK_WARN && !strcmp(l[1].detail, "sdb: too hot (61 °C)") && l[0].id != l[1].id &&
              l[0].armed && l[1].armed && l[0].actions == (ALARM_ACT_TOAST | ALARM_ACT_MAIL) &&
              l[2].src == ALARM_SRC_NAS_LOST && !l[2].armed && !strcmp(l[2].detail, "office: the server did not answer"),
          "two disks, two alarms; the share's listed without a rule (%d)", n);
    CHECK(alarm_ui_next(&ui) && !strcmp(ui.text, "Disk health warning: sda: 8 reallocated sectors") &&
              alarm_ui_next(&ui) && !strcmp(ui.text, "Disk health warning: sdb: too hot (61 °C)") && !alarm_ui_next(&ui),
          "a message for each disk: %s", ui.text);
    alarm_process(w + ALARM_MAIL_GATHER + 200);
    CHECK(strstr(alm_find("mail "), "subject=2 alarms lines=2"), "both in one mail: %s", alm_find("mail "));
    alarm_report_subject_at(ALARM_SRC_DISK_WARN, "sda", ALARM_ORIG_SYSTEM, ALARM_STOP, NULL, w + 300);
    alarm_report_subject_at(ALARM_SRC_DISK_WARN, "sdc", ALARM_ORIG_SYSTEM, ALARM_STOP, NULL, w + 300);
    alarm_report_subject_at(ALARM_SRC_MOTION, "sda", ALARM_ORIG_SYSTEM, ALARM_START, NULL, w + 300);
    alarm_process(w + 300);
    n = alm_listed(l, 16);
    CHECK(n == 2 && !strcmp(l[0].detail, "sdb: too hot (61 °C)") && l[0].active && l[1].src == ALARM_SRC_NAS_LOST,
          "sda over, sdb still on; a stop of a disk never on and a camera's source by subject: nothing (%d)", n);
    alarm_report_subject_at(ALARM_SRC_DISK_WARN, "sda", ALARM_ORIG_SYSTEM, ALARM_START, "sda: 16 reallocated sectors",
                            w + 310);
    alarm_process(w + 310);
    n = alm_listed(l, 16);
    CHECK(n == 3 && l[2].src == ALARM_SRC_DISK_WARN && !strcmp(l[2].detail, "sda: 16 reallocated sectors") &&
              l[2].actions == (ALARM_ACT_TOAST | ALARM_ACT_MAIL),
          "sda warns again after the cooldown: a new alarm, actions again (%d)", n);
    alarm_report_subject_at(ALARM_SRC_DISK_WARN, "sda", ALARM_ORIG_SYSTEM, ALARM_STOP, NULL, w + 311);
    alarm_report_subject_at(ALARM_SRC_DISK_WARN, "sdb", ALARM_ORIG_SYSTEM, ALARM_STOP, NULL, w + 311);
    alarm_report_subject_at(ALARM_SRC_NAS_LOST, "office", ALARM_ORIG_SYSTEM, ALARM_STOP, NULL, w + 311);
    alarm_process(w + 311);
    CHECK(alm_listed(l, 16) == 0, "all over");
    for (int i = 0; i <= ALARM_SUBJECTS; ++i) {
        char sub[8];
        snprintf(sub, sizeof sub, "sd%c", 'a' + i);
        alarm_report_subject_at(ALARM_SRC_DISK_WARN, sub, ALARM_ORIG_SYSTEM, ALARM_START, sub, w + 320);
    }
    alarm_process(w + 320);
    alarm_entry_t many[ALARM_SUBJECTS + 4];
    CHECK(alm_listed(many, ALARM_SUBJECTS + 4) == ALARM_SUBJECTS, "at most %d at once", ALARM_SUBJECTS);
    for (int i = 0; i <= ALARM_SUBJECTS; ++i) {
        char sub[8];
        snprintf(sub, sizeof sub, "sd%c", 'a' + i);
        alarm_report_subject_at(ALARM_SRC_DISK_WARN, sub, ALARM_ORIG_SYSTEM, ALARM_STOP, NULL, w + 321);
    }
    alarm_process(w + 321);
    --c.n_alarm_rules;
    alarm_apply(&c);
    while (alarm_ui_next(&ui)) {}

    /* Out of range and a full queue. */
    alarm_report_at(ALARM_SRC_N, 0, ALARM_ORIG_CAMERA, ALARM_START, NULL, t);
    alarm_report_at(0, CHANNEL_MAX, ALARM_ORIG_CAMERA, ALARM_START, NULL, t);
    alarm_report_at(0, -1, ALARM_ORIG_CAMERA, ALARM_START, NULL, t);
    alarm_process(t + 60);
    CHECK(alm_listed(l, 16) == 0, "out of range: ignored");
    for (int i = 0; i < 300; ++i) alarm_report_at(0, 0, ALARM_ORIG_CAMERA, i % 2 ? ALARM_STOP : ALARM_START, NULL, t + 61);
    CHECK(alarm_dropped() == 44, "a full queue drops (%u)", alarm_dropped());
    alarm_process(t + 61);

    /* The schema: a rule's checks. */
    schema_errors_t errs = { 0 };
    const char *bad = "[{\"source\":\"motion\",\"mon\":\"AX\"},{\"source\":\"flood\"},"
                      "{\"source\":\"motion\",\"record_cameras\":\"1,37\"}]";
    cJSON *j = cJSON_Parse(bad);
    static vigil_config_t c3;
    config_defaults(&c3);
    CHECK(schema_section_from_json(&config_schema, schema_section(&config_schema, "alarm_rules"), j, &c3, 1, &errs) < 0 &&
              errs.n == 3 && !strcmp(errs.e[0].path, "alarm_rules[0].mon") && !strcmp(errs.e[1].path, "alarm_rules[1].source") &&
              !strcmp(errs.e[2].path, "alarm_rules[2].record_cameras"),
          "bad arming, source, channels refused (%d: %s)", errs.n, errs.n ? errs.e[0].path : "");
    cJSON_Delete(j);
    j = cJSON_Parse("[{\"source\":\"camera_offline\",\"camera\":3,\"record_cameras\":\"1, 2,16\"}]");
    memset(&errs, 0, sizeof errs);
    CHECK(schema_section_from_json(&config_schema, schema_section(&config_schema, "alarm_rules"), j, &c3, 1, &errs) == 0 &&
              c3.n_alarm_rules == 1 && c3.alarm_rule[0].enabled && c3.alarm_rule[0].toast && c3.alarm_rule[0].cooldown == 30 &&
              c3.alarm_rule[0].day[6][0] == 0xff && c3.alarm_rule[0].day[6][CONFIG_DAY_BYTES - 1] == 0xff &&
              c3.alarm_rule[0].record_cameras == (1ull << 0 | 1ull << 1 | 1ull << 15),
          "a rule's defaults: enabled, a message, armed all week; its cameras \"1, 2,16\" as a mask");
    cJSON_Delete(j);

    /* A pass with more actions than it has room for (every channel's
     * motion at once, five actions each): a webhook whose start was not
     * sent sends no stop either; the starts that went out get theirs. */
    {
        static vigil_config_t c4;
        config_defaults(&c4);
        config_alarm_rule_t *h = alm_rule(&c4, "motion", 0);
        h->center = h->telegram = h->snapshot = 1;
        h->ptz_camera = 1;
        snprintf(h->ptz_preset, sizeof h->ptz_preset, "1");
        snprintf(h->hook, sizeof h->hook, "ha");
        alarm_apply(&c4);
        time_t t4 = t + 100000;
        g_alm.n = 0;
        for (int ch = 0; ch < CHANNEL_MAX; ++ch) alarm_report_at(0, ch, ALARM_ORIG_CAMERA, ALARM_START, NULL, t4);
        alarm_process(t4);
        int starts = alm_count("hook ha start ");
        g_alm.n = 0;
        for (int ch = 0; ch < CHANNEL_MAX; ++ch) alarm_report_at(0, ch, ALARM_ORIG_CAMERA, ALARM_STOP, NULL, t4 + 5);
        alarm_process(t4 + 5);
        int stops = alm_count("hook ha stop ");
        CHECK(starts > 0 && starts < CHANNEL_MAX && stops == starts,
              "a full pass: %d webhook starts sent, %d stops (as many)", starts, stops);
    }

    /* Recording kept on in the motion hours. */
    rec_sched_alarm(5, t + 10);
    rec_sched_alarm(5, t + 5);
    CHECK(rec_sched_alarm_on(5, t + 9) && !rec_sched_alarm_on(5, t + 10) && !rec_sched_alarm_on(6, t),
          "rec_sched_alarm: until the latest");

    /* A plate the recorder read itself (recdet.h, PLATE_SRC_RECORDER) goes
     * to its own rule, rec_plate, every one; its unconfirmed guess does not;
     * a camera's own plate is not the recorder's. */
    {
        alarm_reset();
        plate_reset();
        alarm_apply(&c);
        CHECK(alarm_start() == 0, "alarm engine started for plates");
        plate_t pr = { .ch = 2, .conf = 91, .src = PLATE_SRC_RECORDER };
        snprintf(pr.text, sizeof pr.text, "%s", "K777OO77");
        plate_t pu = pr;
        pu.ch = 3;
        pu.unconfirmed = 1;
        plate_t pc = pr;
        pc.ch = 4;
        pc.src = PLATE_SRC_ONVIF;
        CHECK(plate_report(&pr) == 1 && plate_report(&pu) == 1 && plate_report(&pc) == 1, "three plates told");
        /* the engine's worker takes the reports: wait for it (a second at most) */
        int n = 0, rec_ch2 = 0, others = 0;
        for (int tries = 0; tries < 100 && !rec_ch2; ++tries) {
            usleep(10000);
            n = alarm_list(l, 16);
            rec_ch2 = others = 0;
            for (int i = 0; i < n; ++i) {
                if (l[i].src == ALARM_SRC_REC_PLATE && l[i].ch == 2 && !strcmp(l[i].detail, "K777OO77")) ++rec_ch2;
                else if (l[i].src == ALARM_SRC_REC_PLATE) ++others;
            }
        }
        CHECK(rec_ch2 == 1 && others == 0, "rec_plate: the recorder's confirmed plate only (%d, %d of %d)", rec_ch2,
              others, n);
        /* Plate (plate_read): every plate a camera read, not the recorder's */
        int read4 = 0, read_other = 0;
        for (int tries = 0; tries < 100 && !read4; ++tries) {
            if (tries) usleep(10000);
            n = alarm_list(l, 16);
            read4 = read_other = 0;
            for (int i = 0; i < n; ++i)
                if (l[i].src == ALARM_SRC_PLATE_READ) {
                    if (l[i].ch == 4 && !strcmp(l[i].detail, "K777OO77")) ++read4;
                    else ++read_other;
                }
        }
        CHECK(read4 == 1 && read_other == 0, "plate_read: the camera's plate, not the recorder's (%d, %d)", read4,
              read_other);
        CHECK(!strcmp(plate_src_name(PLATE_SRC_RECORDER), "recorder"), "the source's name");
        alarm_stop();
        plate_reset();
    }

    alarm_set_ops(NULL);
    alarm_reset();
}

static void alm_out(void *u, int n, int on) { (void)u; alm_log("out %d %d", n, on); }
static void alm_cam_out(void *u, int ch, int n, int on) { (void)u; alm_log("camout %d %d %d", ch, n, on); }
static void alm_ftp_snap(void *u, int ch, const char *kind, const char *share)
{
    (void)u;
    alm_log("ftpsnap %d %s %s", ch, kind, share);
}
static void alm_ftp_clip(void *u, int ch, time_t from, time_t until, const char *share)
{
    (void)u;
    alm_log("ftpclip %d %lld %lld %s", ch, (long long)from, (long long)until, share);
}

/* The rules' alarm outputs (the recorder's and the camera's), FTP upload
 * and tour; the rule's new fields through the schema. */
static void test_alarm_outputs(void)
{
    static vigil_config_t c;
    config_defaults(&c);
    alarm_reset();
    memset(&g_alm, 0, sizeof g_alm);
    alarm_ops_t ops = { .buzzer = alm_buzzer, .alarm_out = alm_out, .camera_out = alm_cam_out,
                        .ftp_snapshot = alm_ftp_snap, .ftp_clip = alm_ftp_clip };
    alarm_set_ops(&ops);
    CHECK(c.alarm_actions.out_secs == 10 && c.alarm_actions.tour_secs == 10 && !strcmp(c.alarm_actions.ftp_what, "both"),
          "the new actions' defaults");
    config_alarm_rule_t *r = alm_rule(&c, "motion", 0);
    r->alarm_out = 0x3;                     /* outputs 1 and 2 */
    r->camera_out = 0x1;
    r->ftp = 1;
    r->tour = (1ull << 1) | (1ull << 2);
    config_alarm_rule_t *t2 = alm_rule(&c, "tamper", 0);
    t2->alarm_out = 0x2;
    t2->latch = 1;
    snprintf(c.alarm_actions.ftp_share, sizeof c.alarm_actions.ftp_share, "office");
    c.alarm_actions.out_secs = 20;
    alarm_apply(&c);
    time_t t = 1800000000;
    alarm_entry_t l[16];
    alarm_ui_t ui;
    alarm_report_at(ALARM_SRC_MOTION, 2, ALARM_ORIG_CAMERA, ALARM_START, NULL, t);
    alarm_process(t);
    CHECK(alm_listed(l, 16) == 1 &&
              l[0].actions == (ALARM_ACT_OUT | ALARM_ACT_CAM_OUT | ALARM_ACT_FTP | ALARM_ACT_TOUR),
          "the new actions ran (%x)", alm_listed(l, 16) ? l[0].actions : 0);
    CHECK(alm_count("out 0 1") == 1 && alm_count("out 1 1") == 1 && alm_count("camout 2 0 1") == 1 &&
              alm_count("ftpsnap 2 motion office") == 1,
          "outputs 1, 2 and CAM3's output 1 on, a snapshot to the share");
    CHECK(alarm_ui_next(&ui) && ui.kind == ALARM_UI_TOUR && ui.ch == 2 && ui.secs == 10 && ui.chans == 6,
          "the tour for the screen: CAM2 and CAM3, 10 s each");
    char want[96];
    snprintf(want, sizeof want, "ftpclip 2 %lld %lld office", (long long)t, (long long)t + 1 + 30);
    alarm_process(t + 1);
    CHECK(alm_count(want) == 1, "the clip kept open while it lasts: %s", alm_find("ftpclip"));
    /* Tamper on CAM1, latched: output 2 is held by both */
    alarm_report_at(ALARM_SRC_TAMPER, 0, ALARM_ORIG_CAMERA, ALARM_START, NULL, t + 2);
    alarm_process(t + 2);
    CHECK(alm_count("out 1 ") == 1, "an output already on is not switched again");
    /* Motion's outputs time out after out_secs; output 2 stays for tamper */
    alarm_process(t + 21);
    CHECK(alm_count("out 0 0") == 1 && alm_count("out 1 0") == 0 && alm_count("camout 2 0 0") == 1,
          "after out_secs: output 1 and the camera's off, output 2 held by tamper");
    alarm_report_at(ALARM_SRC_MOTION, 2, ALARM_ORIG_CAMERA, ALARM_STOP, NULL, t + 21);
    alarm_report_at(ALARM_SRC_TAMPER, 0, ALARM_ORIG_CAMERA, ALARM_STOP, NULL, t + 21);
    alarm_process(t + 21);
    snprintf(want, sizeof want, "ftpclip 2 %lld %lld office", (long long)t, (long long)t + 21 + 30);
    CHECK(alm_count(want) >= 1 && !strcmp(alm_find("ftpclip"), want), "the clip's last span at the stop: %s", alm_find("ftpclip"));
    CHECK(alm_count("out 1 0") == 0, "latched tamper keeps output 2 after it ended, within out_secs");
    alarm_ack(0);
    alarm_process(t + 21);
    CHECK(alm_count("out 1 0") == 1, "acknowledged: output 2 off");
    /* out_secs 0: while it lasts */
    c.alarm_actions.out_secs = 0;
    snprintf(c.alarm_actions.ftp_what, sizeof c.alarm_actions.ftp_what, "clip");
    alarm_apply(&c);
    g_alm.n = 0;
    alarm_report_at(ALARM_SRC_MOTION, 1, ALARM_ORIG_CAMERA, ALARM_START, NULL, t + 200);
    alarm_process(t + 200);
    alarm_process(t + 500);
    CHECK(alm_count("out 0 0") == 0 && alm_count("ftpsnap") == 0, "out_secs 0: on while it lasts; clip only: no snapshot");
    alarm_report_at(ALARM_SRC_MOTION, 1, ALARM_ORIG_CAMERA, ALARM_STOP, NULL, t + 501);
    alarm_process(t + 501);
    CHECK(alm_count("out 0 0") == 1 && alm_count("camout 1 0 0") == 1, "... and off as it ends");
    /* the system's alarms have no camera to switch or upload */
    config_alarm_rule_t *d = alm_rule(&c, "disk_full", 0);
    d->camera_out = 1;
    d->ftp = 1;
    d->alarm_out = 4;
    alarm_apply(&c);
    g_alm.n = 0;
    alarm_report_at(ALARM_SRC_DISK_FULL, -1, ALARM_ORIG_STATE, ALARM_START, NULL, t + 600);
    alarm_process(t + 600);
    CHECK(alm_count("camout") == 0 && alm_count("ftp") == 0 && alm_count("out 2 1") == 1,
          "disk full: the recorder's output 3 only");
    alarm_stop();
    alarm_set_ops(NULL);
    alarm_reset();

    /* The schema: outputs as "1,2", the tour as channels, bytes inside */
    const char *json = "{\"alarm_rules\": [{\"source\": \"plate_read\", \"camera\": 3, \"alarm_out\": \"1,3\", "
                       "\"camera_out\": \"2\", \"tour\": \"1,4\", \"ftp\": true, \"ptz_camera\": 2}]}";
    static vigil_config_t k;
    config_defaults(&k);
    schema_errors_t errs = { 0 };
    cJSON *doc = cJSON_Parse(json);
    int rc = doc ? schema_from_json(&config_schema, doc, &k, 1, &errs) : -1;
    CHECK(rc == 0 && k.n_alarm_rules == 1 && k.alarm_rule[0].alarm_out == 5 && k.alarm_rule[0].camera_out == 2 &&
              k.alarm_rule[0].tour == 9 && k.alarm_rule[0].ftp && k.alarm_rule[0].camera == 3 &&
              k.alarm_rule[0].ptz_camera == 2 && !strcmp(k.alarm_rule[0].source, "plate_read"),
          "schema: a rule's outputs, tour, FTP (%d: %s)", rc, errs.n ? errs.e[0].msg : "");
    cJSON_Delete(doc);
    doc = cJSON_Parse("{\"alarm_rules\": [{\"source\": \"motion\", \"alarm_out\": \"9\"}]}");
    memset(&errs, 0, sizeof errs);
    config_defaults(&k);
    CHECK(doc && schema_from_json(&config_schema, doc, &k, 1, &errs) < 0 && errs.n && strstr(errs.e[0].msg, "1..8"),
          "schema: output 9 refused");
    cJSON_Delete(doc);
    doc = cJSON_Parse("{\"alarm_actions\": {\"out_gpios\": \"12,x\"}}");
    memset(&errs, 0, sizeof errs);
    config_defaults(&k);
    CHECK(doc && schema_from_json(&config_schema, doc, &k, 1, &errs) < 0, "schema: out_gpios must be numbers");
    cJSON_Delete(doc);
    CHECK(sizeof(config_alarm_rule_t) <= 152, "a rule stays small (%zu bytes)", sizeof(config_alarm_rule_t));
}

/* What a camera says it reports (cam_io.h), each protocol's answer, and
 * its alarm outputs' writes. */
static void test_cam_io_wire(void)
{
    /* NETIP: SystemFunction's AlarmFunction and SystemInfo's counts */
    cJSON *fn = cJSON_Parse("{\"AlarmFunction\": {\"MotionDetect\": true, \"BlindDetect\": true, "
                            "\"LossDetect\": true, \"HumanDection\": false, \"HumanPedDetection\": true, "
                            "\"PEAInHumanPed\": false, \"FaceDetection\": false, \"NetAlarm\": true}}");
    cJSON *si = cJSON_Parse("{\"AlarmInChannel\": 0, \"AlarmOutChannel\": 1, \"VideoInChannel\": 1}");
    cio_caps_t c;
    memset(&c, 0, sizeof c);
    cio_netip_parse(fn, si, &c);
    CHECK(c.said == (CH_EV_MOTION | CH_EV_TAMPER | CH_EV_VIDEO_LOSS | CH_EV_HUMAN | CH_EV_LINE | CH_EV_INTRUSION |
                     CH_EV_FACE | CH_EV_ALARM_IN) &&
              c.events == (CH_EV_MOTION | CH_EV_TAMPER | CH_EV_VIDEO_LOSS | CH_EV_HUMAN) && c.inputs == 0 &&
              c.outputs == 1,
          "netip: kinds said and had, one output, no input (%x %x %d %d)", c.said, c.events, c.inputs, c.outputs);
    memset(&c, 0, sizeof c);
    cio_netip_parse(NULL, NULL, &c);
    CHECK(!c.said && c.inputs == -1 && c.outputs == -1, "netip: nothing said, nothing known");
    cJSON_Delete(fn);
    fn = cJSON_Parse("{\"AlarmFunction\": {\"FaceDetect\": true}}");
    cio_netip_parse(fn, NULL, &c);
    CHECK(c.events == CH_EV_FACE, "netip: faces as cameras say them, FaceDetect (%x)", c.events);
    cJSON_Delete(fn);
    cJSON_Delete(si);

    /* NETIP Alarm.AlarmOut: both vocabularies, written back as found */
    cJSON *ao = cJSON_Parse("[{\"AlarmOutStatus\": \"CLOSE\", \"AlarmOutType\": \"AUTO\"}, "
                            "{\"AlarmOutStatus\": \"CLOSE\", \"AlarmOutType\": \"CLOSE\"}]");
    int saved = -1;
    CHECK(cio_netip_out(ao, 1, 1, &saved) == 0 && saved == 2 &&
              !strcmp(cJSON_GetObjectItem(cJSON_GetArrayItem(ao, 1), "AlarmOutType")->valuestring, "MANUAL") &&
              !strcmp(cJSON_GetObjectItem(cJSON_GetArrayItem(ao, 1), "AlarmOutStatus")->valuestring, "OPEN") &&
              !strcmp(cJSON_GetObjectItem(cJSON_GetArrayItem(ao, 0), "AlarmOutType")->valuestring, "AUTO"),
          "netip: output 2 on, manual and OPEN, output 1 untouched");
    CHECK(cio_netip_out(ao, 1, 0, &saved) == 0 &&
              !strcmp(cJSON_GetObjectItem(cJSON_GetArrayItem(ao, 1), "AlarmOutType")->valuestring, "CLOSE") &&
              !strcmp(cJSON_GetObjectItem(cJSON_GetArrayItem(ao, 1), "AlarmOutStatus")->valuestring, "CLOSE"),
          "netip: off, its type back as it was");
    CHECK(cio_netip_out(ao, 2, 1, &saved) < 0, "netip: no output 3");
    cJSON_Delete(ao);
    ao = cJSON_Parse("[{\"AlarmOutType\": \"ConfigAlarm\", \"AlarmOutStatus\": \"CLOSE\"}]");
    CHECK(cio_netip_out(ao, 0, 1, &saved) == 0 && saved == 0 &&
              !strcmp(cJSON_GetObjectItem(cJSON_GetArrayItem(ao, 0), "AlarmOutType")->valuestring, "ManualAlarm") &&
              cio_netip_out(ao, 0, 0, &saved) == 0 &&
              !strcmp(cJSON_GetObjectItem(cJSON_GetArrayItem(ao, 0), "AlarmOutType")->valuestring, "ConfigAlarm"),
          "netip: the configuration format's words kept (ManualAlarm, back to ConfigAlarm)");
    cJSON_Delete(ao);

    /* ONVIF GetEventProperties: the topics as nested elements */
    const char *ep =
        "<tev:GetEventPropertiesResponse><wstop:TopicSet>"
        "<tns1:RuleEngine wstop:topic=\"false\"><CellMotionDetector><Motion wstop:topic=\"true\">"
        "<tt:MessageDescription IsProperty=\"true\"><tt:Source/></tt:MessageDescription></Motion></CellMotionDetector>"
        "<LineDetector><Crossed wstop:topic=\"true\"/></LineDetector></tns1:RuleEngine>"
        "<tns1:VideoSource><GlobalSceneChange><ImagingService wstop:topic=\"true\"/></GlobalSceneChange>"
        "</tns1:VideoSource>"
        "<tns1:Device><Trigger><DigitalInput wstop:topic=\"true\"/><Relay wstop:topic=\"true\"/></Trigger>"
        "</tns1:Device></wstop:TopicSet></tev:GetEventPropertiesResponse>";
    memset(&c, 0, sizeof c);
    int nt = cio_onvif_topics(ep, strlen(ep), &c);
    CHECK(nt == 5 && c.events == (CH_EV_MOTION | CH_EV_LINE | CH_EV_TAMPER | CH_EV_ALARM_IN) &&
              c.said == (((1u << CH_EV_TYPES) - 1) & ~CH_EV_OTHER),
          "onvif: motion, a line, tamper, an input; every kind said but other (%d, %x, %x)", nt, c.events, c.said);
    const char *ep2 = "<x><wstop:TopicSet><tns1:RuleEngine><ObjectDetection><Object wstop:topic='true'/>"
                      "</ObjectDetection></tns1:RuleEngine></wstop:TopicSet></x>";
    memset(&c, 0, sizeof c);
    CHECK(cio_onvif_topics(ep2, strlen(ep2), &c) == 1 && !(c.said & CH_EV_HUMAN) && (c.said & CH_EV_MOTION),
          "onvif: an object detector leaves its classes unknown");
    CHECK(cio_onvif_topics("<a/>", 4, &c) == -1, "onvif: no TopicSet");
    const char *rl = "<tds:GetRelayOutputsResponse><tds:RelayOutputs token=\"AlarmOut_0\"><tt:Properties/>"
                     "</tds:RelayOutputs><tds:RelayOutputs token=\"AlarmOut_1\"/></tds:GetRelayOutputsResponse>";
    char tok[4][64];
    CHECK(cio_onvif_relays(rl, strlen(rl), tok, 4) == 2 && !strcmp(tok[0], "AlarmOut_0") && !strcmp(tok[1], "AlarmOut_1"),
          "onvif: the relays' tokens");

    /* Hikvision */
    const char *hc = "<EventCap><isSupportMotionDetection>true</isSupportMotionDetection>"
                     "<isSupportTamperDetection>true</isSupportTamperDetection>"
                     "<isSupportLineDetection>false</isSupportLineDetection>"
                     "<isSupportFieldDetection>true</isSupportFieldDetection><isSupportHDFull>true</isSupportHDFull>"
                     "</EventCap>";
    memset(&c, 0, sizeof c);
    cio_hik_events(hc, strlen(hc), &c);
    CHECK(c.said == (CH_EV_MOTION | CH_EV_TAMPER | CH_EV_LINE | CH_EV_INTRUSION) &&
              c.events == (CH_EV_MOTION | CH_EV_TAMPER | CH_EV_INTRUSION),
          "hikvision: isSupport flags (%x, %x)", c.said, c.events);
    const char *ho = "<IOOutputPortList version=\"2.0\"><IOOutputPort><id>1</id><PowerOnState/></IOOutputPort>"
                     "<IOOutputPort><id>2</id></IOOutputPort></IOOutputPortList>";
    int ids[4];
    CHECK(cio_hik_ports(ho, strlen(ho), ids, 4) == 2 && ids[0] == 1 && ids[1] == 2, "hikvision: the outputs' ids");
    CHECK(cio_hik_ports("<IOInputPortList/>", 18, ids, 4) == 0 && cio_hik_ports("<x/>", 4, ids, 4) == -1,
          "hikvision: no inputs; not a list");

    /* Dahua AlarmOut */
    cJSON *dt = cJSON_Parse("[{\"Mode\": 2, \"Name\": \"o1\"}, {\"Mode\": 0}]");
    saved = -1;
    CHECK(dt && cio_dahua_out(dt, 0, 1, &saved) == 0 && saved == 2 &&
              cJSON_GetObjectItem(cJSON_GetArrayItem(dt, 0), "Mode")->valueint == 1 &&
              cio_dahua_out(dt, 0, 0, &saved) == 0 && cJSON_GetObjectItem(cJSON_GetArrayItem(dt, 0), "Mode")->valueint == 2 &&
              cio_dahua_out(dt, 5, 1, &saved) < 0,
          "dahua: Mode 1 on, back to what it was");
    cJSON_Delete(dt);
    memset(&c, 0, sizeof c);
    c.state = CIO_KNOWN;
    c.said = CH_EV_MOTION | CH_EV_HUMAN;
    c.events = CH_EV_MOTION;
    snprintf(c.via, sizeof c.via, "netip");
    cJSON *j = cio_caps_json(2, &c);
    char *js = cJSON_PrintUnformatted(j);
    CHECK(js && strstr(js, "\"channel\":3") && strstr(js, "\"state\":\"known\"") && strstr(js, "\"events\":[\"motion\"]") &&
              strstr(js, "\"said\":[\"motion\",\"human\"]"),
          "caps JSON: %s", js ? js : "");
    free(js);
    cJSON_Delete(j);
}

/* The event images' "only ... free beside the pool" line: not again for
 * the MiB the free space moves by between looks, again when the room
 * moved by a tenth or the share changed (images_pct raised, the room the
 * same). */
static void test_ai_img_retell(void)
{
    const uint64_t M = 1ull << 20;
    CHECK(ai_img_retell(0, 0, 1058 * M, 18766 * M), "ai_img_retell: told the first time");
    CHECK(!ai_img_retell(1058 * M, 18766 * M, 1059 * M, 18766 * M) && !ai_img_retell(1059 * M, 18766 * M, 1058 * M, 18766 * M),
          "ai_img_retell: not again for a MiB either way");
    CHECK(ai_img_retell(1058 * M, 18766 * M, 900 * M, 18766 * M) && ai_img_retell(1058 * M, 18766 * M, 1200 * M, 18766 * M),
          "ai_img_retell: again when the room moved by a tenth");
    CHECK(ai_img_retell(1058 * M, 18766 * M, 1058 * M, 30000 * M), "ai_img_retell: again when the share changed, the room the same");
}

static void test_rec_policies(void)
{
    char dir[] = "/tmp/vigil-pol-XXXXXX";
    if (!mkdtemp(dir)) return;
    uint8_t data[100] = {0};

    /* record.on_full stop: below the reserve nothing is deleted, the open
     * segment is closed and seg_write says SEG_FULL until there is room. */
    touch_at(dir, "CAM2_20260101_000000.h264", 10, 1000);
    seg_writer_t w;
    seg_init(&w, dir, "CAM1", 3600, 0);
    seg_set_ext(&w, "h264");
    seg_set_overwrite(&w, 0);
    /* the reserve is a tenth of the disk (seg_init): the test's own, so that
     * it passes on a host whose /tmp disk has less than that free */
    w.reserve = 0;
    CHECK(seg_write(&w, data, sizeof data, 1) == 0 && w.f, "writes while there is room");
    w.reserve = UINT64_MAX;
    w.space_checked = 0;
    CHECK(seg_write(&w, data, sizeof data, 1) == SEG_FULL && !w.f, "full: SEG_FULL, segment closed");
    CHECK(exists_in(dir, "CAM2_20260101_000000.h264"), "stop: another camera's recording is kept");
    w.space_checked = 0;
    CHECK(seg_write(&w, data, sizeof data, 1) == SEG_FULL, "still full");
    w.reserve = 0;
    w.space_checked = 0;
    CHECK(seg_write(&w, data, sizeof data, 1) == 0 && w.f, "room again: writing");
    seg_close(&w);
    /* overwrite (the default) deletes the oldest in the directory instead */
    seg_set_overwrite(&w, 1);
    w.reserve = UINT64_MAX;
    w.space_checked = 0;
    CHECK(seg_write(&w, data, sizeof data, 1) == 0, "overwrite: no SEG_FULL");
    CHECK(!exists_in(dir, "CAM2_20260101_000000.h264"), "overwrite: the oldest recording made room");
    seg_close(&w);
    fs_rm_prefix(dir, "");

    /* Quotas: by size the oldest of the camera's own go; by age those
     * older than the limit; another camera's (CAM10 is not CAM1) stay. */
    time_t now = 1800000000;
    touch_at(dir, "CAM1_20260101_000000.h264", 400, now - 10 * 86400);
    touch_at(dir, "CAM1_20260102_000000.h264", 400, now - 5 * 86400);
    touch_at(dir, "CAM1_20260103_000000.h265", 400, now - 2 * 86400);
    touch_at(dir, "CAM1_20260104_000000.h264", 400, now - 1 * 86400);
    touch_at(dir, "CAM10_20250101_000000.h264", 400, now - 100 * 86400);
    touch_at(dir, "CAM1_notes.txt", 400, now - 100 * 86400);
    CHECK(seg_quota_enforce(dir, "CAM1", 1000, 0, now) == 2, "size quota: two deleted");
    CHECK(!exists_in(dir, "CAM1_20260101_000000.h264") && !exists_in(dir, "CAM1_20260102_000000.h264") &&
          exists_in(dir, "CAM1_20260103_000000.h265") && exists_in(dir, "CAM1_20260104_000000.h264"),
          "size quota: the oldest two by name went");
    CHECK(exists_in(dir, "CAM10_20250101_000000.h264") && exists_in(dir, "CAM1_notes.txt"),
          "quota: CAM10 and other files untouched");
    CHECK(seg_quota_enforce(dir, "CAM1", 0, 36 * 3600, now) == 1 && !exists_in(dir, "CAM1_20260103_000000.h265") &&
          exists_in(dir, "CAM1_20260104_000000.h264"), "age quota: older than 36 h deleted");
    CHECK(seg_quota_enforce(dir, "CAM1", 0, 0, now) == 0, "no quota: nothing");
    /* Eleven segments in one second (_1 to _10 after the first): the
     * oldest go first, not _10 because it sorts before _2 as text. */
    fs_rm_prefix(dir, "CAM1_");
    for (int i = 0; i <= 10; ++i) {
        char nm[64];
        if (i) snprintf(nm, sizeof nm, "CAM1_20260105_120000_%d.h264", i);
        else snprintf(nm, sizeof nm, "CAM1_20260105_120000.h264");
        touch_at(dir, nm, 100, now);
    }
    CHECK(seg_quota_enforce(dir, "CAM1", 300, 0, now) == 8 && exists_in(dir, "CAM1_20260105_120000_10.h264") &&
              exists_in(dir, "CAM1_20260105_120000_9.h264") && exists_in(dir, "CAM1_20260105_120000_8.h264") &&
              !exists_in(dir, "CAM1_20260105_120000_7.h264") && !exists_in(dir, "CAM1_20260105_120000.h264"),
          "size quota, eleven in a second: _8, _9 and _10 kept");
    CHECK(seg_name_cmp("CAM1_20260105_120000_2.h264", "CAM1_20260105_120000_10.h264") < 0 &&
              seg_name_cmp("CAM1_20260105_120000.h264", "CAM1_20260105_120000_1.h264") < 0 &&
              seg_name_cmp("CAM1_20260105_120000_9.h264", "CAM1_20260105_120001.h264") < 0 &&
              seg_name_cmp("CAM1_20260105_120000_3.h264", "CAM1_20260105_120000_3.h264") == 0,
          "segment names in time order");
    fs_rm_rf(dir);

    /* The week: Monday first, half hours from 00:00 local time, a set of
     * kinds of event each. */
    rec_week_t wk;
    memset(&wk, 0, sizeof wk);
    struct tm tm = { .tm_wday = 1, .tm_hour = 12, .tm_min = 0 };
    CHECK(rec_week_at(&wk, REC_SCHED_RECORD, &tm) == SCHED_EV_CONT && rec_week_at(&wk, REC_SCHED_SNAP, &tm) == 0,
          "no week: Record continuous, Snapshot none");
    wk.set = 1;
    for (int d = 0; d < 7; ++d) memset(wk.slot[d], SCHED_EV_CONT, REC_SCHED_SLOTS);
    wk.slot[0][24] = 0;                     /* Monday 12:00-12:30 */
    wk.slot[0][25] = SCHED_EV_MOTION | SCHED_EV_POS;    /* Monday 12:30-13:00 */
    wk.slot[6][47] = 0;                     /* Sunday 23:30-24:00 */
    CHECK(rec_week_at(&wk, REC_SCHED_RECORD, &tm) == 0, "Monday 12:00: off");
    tm.tm_min = 29;
    CHECK(rec_week_at(&wk, REC_SCHED_RECORD, &tm) == 0, "Monday 12:29: off");
    tm.tm_min = 30;
    CHECK(rec_week_at(&wk, REC_SCHED_RECORD, &tm) == (SCHED_EV_MOTION | SCHED_EV_POS), "Monday 12:30: motion, POS");
    tm.tm_hour = 13;
    tm.tm_min = 0;
    CHECK(rec_week_at(&wk, REC_SCHED_RECORD, &tm) == SCHED_EV_CONT, "Monday 13:00: continuous");
    struct tm sun = { .tm_wday = 0, .tm_hour = 23, .tm_min = 45 };
    CHECK(rec_week_at(&wk, REC_SCHED_RECORD, &sun) == 0, "Sunday 23:45: off");

    /* From the configuration: per channel and week, rows adding up; an
     * older entry's C and M; the rest by default. */
    vigil_config_t c;
    config_defaults(&c);
    schema_errors_t e = { 0 };
    cJSON *doc = cJSON_Parse("{\"schedule\":[{\"camera\":3,\"sat\":\"------------------------------------------------\","
                             "\"sun\":\"MMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMM\"},"
                             "{\"camera\":4,\"event\":\"motion\",\"mon\":\"------------------------------------------------\"},"
                             "{\"camera\":4,\"event\":\"ai\",\"mon\":\"IIII--------------------------------------------\"},"
                             "{\"camera\":4,\"kind\":\"snapshot\",\"event\":\"continuous\","
                             "\"tue\":\"------------------------------------------------\"}],"
                             "\"quota\":[{\"name\":\"yard\",\"cameras\":\"2,3\",\"max_gb\":5,\"max_days\":7,"
                             "\"sub_max_gb\":2,\"sub_max_days\":30},"
                             "{\"name\":\"late\",\"cameras\":\"3,5\",\"max_gb\":1}],"
                             "\"cameras\":[{\"protocol\":\"rtsp\",\"host\":\"a\"},"
                             "{\"protocol\":\"rtsp\",\"host\":\"b\",\"record_sub\":\"auto\",\"record_main\":\"stop\","
                             "\"snapshots\":\"off\"}],"
                             "\"record\":{\"path\":\"/x\",\"on_full\":\"stop\",\"sub_share\":30}}");
    CHECK(schema_from_json(&config_schema, doc, &c, 1, &e) == 0, "schedule and quota load: %s",
          e.n ? e.e[0].msg : "");
    cJSON_Delete(doc);
    rec_week_t weeks[CHANNEL_MAX], snaps[CHANNEL_MAX];
    config_to_schedule(&c, REC_SCHED_RECORD, weeks);
    config_to_schedule(&c, REC_SCHED_SNAP, snaps);
    struct tm sat = { .tm_wday = 6, .tm_hour = 10 }, sun10 = { .tm_wday = 0, .tm_hour = 10 },
              mon1 = { .tm_wday = 1, .tm_hour = 1 }, tue = { .tm_wday = 2, .tm_hour = 5 };
    CHECK(!weeks[0].set && weeks[2].set && rec_week_at(&weeks[2], REC_SCHED_RECORD, &sat) == 0 &&
              rec_week_at(&weeks[2], REC_SCHED_RECORD, &tm) == SCHED_EV_CONT &&
              rec_week_at(&weeks[2], REC_SCHED_RECORD, &sun10) == (SCHED_EV_MOTION | SCHED_EV_AI | SCHED_EV_ALARM),
          "CAM3, an older week: Saturday off, Sunday's M motion, AI and alarms, the rest continuous");
    CHECK(weeks[3].set && rec_week_at(&weeks[3], REC_SCHED_RECORD, &mon1) == SCHED_EV_AI &&
              rec_week_at(&weeks[3], REC_SCHED_RECORD, &tue) == (SCHED_EV_MOTION | SCHED_EV_AI) &&
              !snaps[2].set && snaps[3].set && rec_week_at(&snaps[3], REC_SCHED_SNAP, &tue) == 0 &&
              rec_week_at(&snaps[3], REC_SCHED_SNAP, &mon1) == SCHED_EV_CONT,
          "CAM4: rows add up (a day left out is on all day); its Snapshot week apart");
    rec_mode_t modes[CHANNEL_MAX];
    config_to_rec_modes(&c, modes);
    CHECK(modes[0].main == REC_MODE_AUTO && modes[0].sub == REC_MODE_STOP && modes[0].snap &&
              modes[1].main == REC_MODE_STOP && modes[1].sub == REC_MODE_AUTO && !modes[1].snap &&
              modes[5].main == REC_MODE_AUTO && modes[5].sub == REC_MODE_STOP && modes[5].snap,
          "Record Modes: a camera's, the defaults without one");
    channels_config_t cc;
    config_to_channels(&c, &cc);
    /* A local input's files are its own: each channel of the quota an equal part of its size. A channel
     * in two quotas (by hand) is the first's. */
    CHECK(cc.stop_when_full && cc.quota_bytes[1] == 2500000000ull && cc.quota_bytes[2] == 2500000000ull &&
          cc.quota_age[1] == 7 * 86400 && cc.quota_age[2] == 7 * 86400 && !cc.quota_bytes[0] &&
          cc.quota_bytes[4] == 1000000000ull, "on_full and quotas reach the channels");
    CHECK(!cc.record_sub[0] && cc.record_sub[1], "record_sub (not stop) reaches the channels");
    rec_store_cfg_t rsc;
    config_to_store(&c, &rsc);
    const rec_quota_t *q = rsc.pool.quota;
    CHECK(q[0].cams == 0x6 && q[0].bytes[0] == 5000000000ull && q[0].age[0] == 7 * 86400 &&
              q[0].bytes[1] == 2000000000ull && q[0].age[1] == 30 * 86400 && q[1].cams == 0x10 &&
              q[1].bytes[0] == 1000000000ull && !q[2].cams && rsc.pool.sub_share == 30,
          "shared per-stream quotas (CAM3 the first's) and the sub-streams' share reach the store");
    /* the same past camera 32: the first quota's mask is 64 bits wide */
    e = (schema_errors_t){ 0 };
    config_defaults(&c);
    doc = cJSON_Parse("{\"quota\":[{\"name\":\"a\",\"cameras\":\"1,36\",\"max_gb\":1},"
                      "{\"name\":\"b\",\"cameras\":\"2,36\",\"max_gb\":1}]}");
    CHECK(schema_from_json(&config_schema, doc, &c, 1, &e) == 0, "two quotas with CAM36: %s", e.n ? e.e[0].msg : "");
    cJSON_Delete(doc);
    config_to_store(&c, &rsc);
    CHECK(q[0].cams == (0x1 | 1ull << 35) && q[1].cams == 0x2, "CAM36 in two quotas is the first's (%llx %llx)",
          (unsigned long long)q[0].cams, (unsigned long long)q[1].cams);
    /* A target's own size: its bytes as set (an editor shows them back as
     * the GB they were), the pool held to whole MiB. */
    config_defaults(&c);
    c.n_rec_targets = 1;
    snprintf(c.rec_target[0].id, sizeof c.rec_target[0].id, "a");
    snprintf(c.rec_target[0].path, sizeof c.rec_target[0].path, "/mnt/a");
    snprintf(c.rec_target[0].role, sizeof c.rec_target[0].role, "record");
    c.rec_target[0].size_gb = 1;
    config_to_store(&c, &rsc);
    CHECK(rsc.n_targets == 1 && rsc.targets[0].size_bytes == 1000000000ull && rsc.targets[0].size_mb == 953,
          "size_gb 1: %llu bytes as set, %u MiB held to", (unsigned long long)rsc.targets[0].size_bytes,
          rsc.targets[0].size_mb);
    e = (schema_errors_t){ 0 };
    doc = cJSON_Parse("{\"schedule\":[{\"camera\":1,\"mon\":\"CCX\"}]}");
    CHECK(schema_from_json(&config_schema, doc, &c, 1, &e) < 0 && e.n && !strcmp(e.e[0].path, "schedule[0].mon"),
          "a day that is not 48 letters is refused");
    cJSON_Delete(doc);
    /* Kept packed (3 bits a half hour), read back letter for letter, every
     * letter in every slot of every day. */
    {
        static const char L[] = "-CMAIP";
        char day[7][CONFIG_DAY_SLOTS + 1], js[1024];
        for (int d = 0; d < 7; ++d) {
            for (int i = 0; i < CONFIG_DAY_SLOTS; ++i) day[d][i] = L[(i * 5 + d * 7 + i / 6) % 6];
            day[d][CONFIG_DAY_SLOTS] = 0;
        }
        snprintf(js, sizeof js,
                 "{\"schedule\":[{\"camera\":2,\"event\":\"motion\",\"mon\":\"%s\",\"tue\":\"%s\",\"wed\":\"%s\","
                 "\"thu\":\"%s\",\"fri\":\"%s\",\"sat\":\"%s\",\"sun\":\"%s\"}]}",
                 day[0], day[1], day[2], day[3], day[4], day[5], day[6]);
        e = (schema_errors_t){ 0 };
        doc = cJSON_Parse(js);
        CHECK(schema_from_json(&config_schema, doc, &c, 1, &e) == 0 && c.n_schedules == 1, "a week of every letter: %s",
              e.n ? e.e[0].msg : "");
        cJSON_Delete(doc);
        int same = 1;
        for (int d = 0; d < 7; ++d)
            for (int i = 0; i < CONFIG_DAY_SLOTS; ++i) same &= config_sched_letter(c.schedule[0].day[d], i) == day[d][i];
        CHECK(same && sizeof c.schedule[0].day[0] == 18, "packed: each letter where it was, 18 bytes a day");
        CHECK(config_sched_bits(&c.schedule[0], 0, 1) == SCHED_EV_MOTION && config_sched_bits(&c.schedule[0], 0, 0) == 0,
              "packed: the row's event where a letter is on (%u %u)", config_sched_bits(&c.schedule[0], 0, 1),
              config_sched_bits(&c.schedule[0], 0, 0));
        cJSON *back = schema_to_json(&config_schema, &c, 0);
        cJSON *s0 = back ? cJSON_GetArrayItem(cJSON_GetObjectItem(back, "schedule"), 0) : NULL;
        int text = s0 != NULL;
        for (int d = 0; text && d < 7; ++d) {
            cJSON *v = cJSON_GetObjectItem(s0, config_day_keys[d]);
            text = cJSON_IsString(v) && !strcmp(v->valuestring, day[d]);
        }
        CHECK(text, "packed: the JSON the same letters");
        cJSON_Delete(back);
    }
}

static void test_secrets(void)
{
    char dir[] = "/tmp/vigil-sec-XXXXXX", path[128];
    if (!mkdtemp(dir)) return;
    snprintf(path, sizeof path, "%s/vigil.yaml", dir);
    write_file(path, "smtp:\n  server: mail.example.org\n  password: \"s3cret\"\nnas:\n  type: cifs\n  server: s\n  share: x\n");
    CHECK(config_init(path) == 0, "loaded");
    char *j = config_get_json("smtp", 1);
    CHECK(j && strstr(j, "\"password\":\t\"***\"") && !strstr(j, "s3cret"), "smtp password redacted: %s", j);
    free(j);
    j = config_get_json("nas", 1);
    CHECK(j && strstr(j, "\"password\":\t\"\""), "an empty password shows empty: %s", j);
    free(j);
    schema_errors_t e = { 0 };
    const char *body = "{\"server\":\"mail2.example.org\",\"password\":\"***\"}";
    CHECK(config_put_json("smtp", body, strlen(body), &e) == CONFIG_OK, "PUT with ***");
    vigil_config_t c;
    config_get(&c);
    CHECK(!strcmp(c.smtp.password, "s3cret") && !strcmp(c.smtp.server, "mail2.example.org"),
          "*** keeps the stored password");
    body = "{\"password\":\"new\"}";
    config_put_json("smtp", body, strlen(body), &e);
    config_get(&c);
    CHECK(!strcmp(c.smtp.password, "new"), "a new password replaces it");
    char *file = read_file(path);
    CHECK(file && !strstr(file, "password: new") && strstr(file, "  password: \"enc:v1:"),
          "the file holds the password sealed");
    free(file);
    body = "{\"to\":\"a@b.c, bad\"}";
    e = (schema_errors_t){ 0 };
    CHECK(config_put_json("smtp", body, strlen(body), &e) == CONFIG_EINVAL && !strcmp(e.e[0].path, "smtp.to"),
          "a bad address is refused");
    fs_rm_rf(dir);
}

/* A split view's windows (view_tiles.h) read, refused and written back, and
 * views[] in the store: names unique, and no layout's. */
static void test_views(void)
{
    view_tile_t t[VIEW_TILES_MAX];
    char msg[80] = "", out[sizeof((config_view_t *)0)->tiles];
    const char *pano = "0,0,24,12,3 0,12,12,12 12,12,4,12";
    CHECK(view_tiles_parse(pano, t, msg, sizeof msg) == 3 && t[0].w == 24 && t[0].h == 12 && t[0].cam == 3 &&
              t[1].cam == 0 && t[2].x == 12 && t[2].w == 4, "a panoramic, a usual and a corridor window: %s", msg);
    view_tiles_text(t, 3, out, sizeof out);
    CHECK(!strcmp(out, pano), "written back: %s", out);
    static const char *const bad[] = { "", " ", "0,0,24", "0,0,24,24,1,2", "0,0,25,12", "20,0,6,6", "0,0,2,12", "a,0,6,6",
                                       "0,0,12,12 11,0,6,6", "0,0,6,6,1 6,0,6,6,1", "0,0,6,6,0", "0,0,6,6,37", "0,0,6,6,",
                                       "-1,0,6,6", "0,0,6,6;6,0,6,6", "0,0,6,0006" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i)
        CHECK(view_tiles_parse(bad[i], t, msg, sizeof msg) < 0 && msg[0], "refused: '%s'", bad[i]);
    /* the most there can be, each with a camera: read, and it fits its setting */
    for (int i = 0; i < VIEW_TILES_MAX; ++i)
        t[i] = (view_tile_t){ (unsigned char)(i % 6 * 4), (unsigned char)(i / 6 * 4), 4, 4, (unsigned char)(i + 1) };
    view_tiles_text(t, VIEW_TILES_MAX, out, sizeof out);
    CHECK(view_tiles_parse(out, t, msg, sizeof msg) == VIEW_TILES_MAX && t[35].cam == 36, "36 windows: %s", msg);
    strcat(out, " 0,0,3,3");
    CHECK(view_tiles_parse(out, t, msg, sizeof msg) < 0, "37 refused");

    char dir[] = "/tmp/vigil-views-XXXXXX", path[128];
    if (!mkdtemp(dir)) return;
    snprintf(path, sizeof path, "%s/vigil.yaml", dir);
    write_file(path, "live:\n  view: Двор\nviews:\n  - name: Двор\n    tiles: \"0,0,24,12,3 0,12,12,12\"\n");
    CHECK(config_init(path) == 0, "a view loads");
    static vigil_config_t c;
    config_get(&c);
    CHECK(c.n_views == 1 && !strcmp(c.views[0].name, "Двор") && !strcmp(c.live.view, "Двор"), "its name in Russian");
    schema_errors_t e = { 0 };
    const char *body = "[{\"name\":\"a\",\"tiles\":\"0,0,24,24\"},{\"name\":\"a\",\"tiles\":\"0,0,12,12\"}]";
    CHECK(config_put_json("views", body, strlen(body), &e) == CONFIG_EINVAL && !strcmp(e.e[0].path, "views[1].name"),
          "a name twice refused");
    body = "[{\"name\":\"2x2\",\"tiles\":\"0,0,24,24\"}]";
    e = (schema_errors_t){ 0 };
    CHECK(config_put_json("views", body, strlen(body), &e) == CONFIG_EINVAL, "a layout's name refused");
    body = "[{\"name\":\"a\",\"tiles\":\"0,0,12,12 6,6,12,12\"}]";
    e = (schema_errors_t){ 0 };
    CHECK(config_put_json("views", body, strlen(body), &e) == CONFIG_EINVAL && !strcmp(e.e[0].path, "views[0].tiles") &&
              strstr(e.e[0].msg, "overlap"), "one window over another refused: %s", e.e[0].msg);
    fs_rm_rf(dir);
}

/* Quotas: an older file's per-camera entries become quotas of one
 * channel each, named after it, in the file too; a list in that shape
 * PUT through the API the same; a channel in two quotas, a name twice
 * refused. */
static void test_config_quota(void)
{
    char dir[] = "/tmp/vigil-quota-XXXXXX", path[128];
    if (!mkdtemp(dir)) return;
    snprintf(path, sizeof path, "%s/vigil.yaml", dir);
    write_file(path, "quota:\n  - camera: 2\n    max_gb: 50\n    max_days: 7\n  - camera: 4\n    sub_max_gb: 5\n"
                     "    sub_max_days: 30\n  - camera: 2\n    max_days: 3\n");
    CHECK(config_init(path) == 0, "an older file's quotas load");
    static vigil_config_t c;
    config_get(&c);
    CHECK(c.n_quotas == 3 && !strcmp(c.quota[0].name, "CAM2") && !strcmp(c.quota[0].cameras, "2") &&
              c.quota[0].max_gb == 50 && c.quota[0].max_days == 7 && !strcmp(c.quota[1].name, "CAM4") &&
              !strcmp(c.quota[1].cameras, "4") && c.quota[1].sub_max_gb == 5 && c.quota[1].sub_max_days == 30 &&
              !strcmp(c.quota[2].name, "CAM2-2"),
          "a quota per entry, named after its channel: %d, %s [%s], %s [%s], %s", c.n_quotas, c.quota[0].name,
          c.quota[0].cameras, c.quota[1].name, c.quota[1].cameras, c.quota[2].name);
    rec_store_cfg_t rsc;
    config_to_store(&c, &rsc);
    CHECK(rsc.pool.quota[0].cams == 0x2 && rsc.pool.quota[0].bytes[0] == 50000000000ull &&
              rsc.pool.quota[1].cams == 0x8 && rsc.pool.quota[1].bytes[1] == 5000000000ull && !rsc.pool.quota[2].cams,
          "the same limits on the same recordings (CAM2 listed twice: the first entry's)");
    char *t = read_file(path);
    CHECK(t && !strstr(t, "camera: 2") && strstr(t, "name: CAM2") && strstr(t, "cameras: \"2\""),
          "the file rewritten in the new shape:\n%s", t ? t : "");
    free(t);

    schema_errors_t e = { 0 };
    const char *body = "[{\"camera\":3,\"max_gb\":10}]";
    CHECK(config_put_json("quota", body, strlen(body), &e) == CONFIG_OK, "PUT in the old shape: %s",
          e.n ? e.e[0].msg : "");
    config_get(&c);
    CHECK(c.n_quotas == 1 && !strcmp(c.quota[0].name, "CAM3") && !strcmp(c.quota[0].cameras, "3") &&
              c.quota[0].max_gb == 10, "read as a quota of CAM3 alone");
    body = "[{\"name\":\"front\",\"cameras\":\"1,2\",\"max_gb\":10},{\"name\":\"back\",\"cameras\":\"3,2\"}]";
    e = (schema_errors_t){ 0 };
    CHECK(config_put_json("quota", body, strlen(body), &e) == CONFIG_EINVAL && e.n &&
              !strcmp(e.e[0].path, "quota[1].cameras") && strstr(e.e[0].msg, "channel 2 is in quota front"),
          "a channel in two quotas refused: %s %s", e.n ? e.e[0].path : "", e.n ? e.e[0].msg : "");
    body = "[{\"name\":\"front\",\"cameras\":\"1\"},{\"name\":\"front\",\"cameras\":\"2\"}]";
    e = (schema_errors_t){ 0 };
    CHECK(config_put_json("quota", body, strlen(body), &e) == CONFIG_EINVAL && e.n &&
              !strcmp(e.e[0].path, "quota[1].name"), "a name twice refused");
    body = "[{\"name\":\"front\",\"cameras\":\"1,2\",\"max_gb\":10,\"max_days\":30},{\"name\":\"back\",\"cameras\":\"3\"}]";
    e = (schema_errors_t){ 0 };
    CHECK(config_put_json("quota", body, strlen(body), &e) == CONFIG_OK, "two quotas: %s", e.n ? e.e[0].msg : "");
    fs_rm_rf(dir);
}

/* record.block: the segments' length or size reaches the store (an older
 * file gets 60-minute segments; one with the earlier block_min and block
 * size loads); out-of-range values are refused; chunk_mb is not touched.
 * The estimated depth from the rates and the groups' pools. */
static void test_rec_block_depth(void)
{
    char dir[] = "/tmp/vigil-block-XXXXXX", path[128];
    if (!mkdtemp(dir)) return;
    snprintf(path, sizeof path, "%s/vigil.yaml", dir);
    write_file(path, "record:\n  chunk_mb: 128\n");
    CHECK(config_init(path) == 0, "an older file loads");
    static vigil_config_t c;
    config_get(&c);
    rec_store_cfg_t rsc;
    config_to_store(&c, &rsc);
    CHECK(!strcmp(c.record.block, "time") && c.record.block_min == 60 && c.record.block_mb == 1024 &&
              c.record.chunk_mb == 128 && rsc.seg_s == 3600 && !rsc.seg_bytes && rsc.pool.chunk_mb == 128,
          "60-minute segments: %s, seg_s %u", c.record.block, rsc.seg_s);
    schema_errors_t e = { 0 };
    const char *body = "{\"block\":\"size\",\"block_mb\":512}";
    CHECK(config_put_json("record", body, strlen(body), &e) == CONFIG_OK, "block size: %s", e.n ? e.e[0].msg : "");
    config_get(&c);
    config_to_store(&c, &rsc);
    CHECK(rsc.seg_bytes == 512ull << 20 && !rsc.seg_s && rsc.pool.chunk_mb == (unsigned)c.record.chunk_mb,
          "seg_bytes %llu", (unsigned long long)rsc.seg_bytes);
    body = "{\"block\":\"time\",\"block_min\":15}";
    e = (schema_errors_t){ 0 };
    CHECK(config_put_json("record", body, strlen(body), &e) == CONFIG_OK, "block time: %s", e.n ? e.e[0].msg : "");
    config_get(&c);
    config_to_store(&c, &rsc);
    CHECK(rsc.seg_s == 900 && !rsc.seg_bytes, "seg_s %u", rsc.seg_s);
    static const char *const bad[] = { "{\"block_min\":0}", "{\"block_min\":121}", "{\"block_mb\":8}",
                                       "{\"block\":\"day\"}" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        e = (schema_errors_t){ 0 };
        CHECK(config_put_json("record", bad[i], strlen(bad[i]), &e) == CONFIG_EINVAL, "refused: %s", bad[i]);
    }
    /* A file of the blocks that closed chunks (block size, block_min 10). */
    write_file(path, "record:\n  block: size\n  block_min: 10\n");
    CHECK(config_init(path) == 0, "a file with block_min 10 loads");
    config_get(&c);
    config_to_store(&c, &rsc);
    CHECK(rsc.seg_bytes == 1024ull << 20 && c.record.block_min == 10, "by size, 1024 MiB");
    char cmd[80];
    snprintf(cmd, sizeof cmd, "rm -rf %s", dir);
    if (system(cmd)) {}

    /* CAM1 4 Mbit/s main + 512 kbit/s sub, CAM2 1 Mbit/s main, CAM3 asked
     * for but not coming; group main (1, 3) 1 TB, group back (2) 100 GB. */
    rec_depth_t d;
    memset(&d, 0, sizeof d);
    d.n_ch = 3;
    d.ch[0] = (rec_depth_ch_t){ .ch = 1, .rec = { 1, 1 }, .kbps = { 4000, 512 } };
    d.ch[1] = (rec_depth_ch_t){ .ch = 2, .rec = { 1, 0 }, .kbps = { 1000, 300 } };
    d.ch[2] = (rec_depth_ch_t){ .ch = 3, .rec = { 1, 0 } };
    d.n_groups = 2;
    d.g[0] = (rec_depth_grp_t){ .cams = 0x5, .sub = 0x5, .size = 1000000000000ull };
    d.g[1] = (rec_depth_grp_t){ .cams = 0x2, .sub = 0x2, .size = 100000000000ull };
    rec_depth_calc(&d);
    CHECK(d.ch[0].bytes_day == 4512ull * 125 * 86400 && d.ch[1].bytes_day == 1000ull * 125 * 86400 &&
              !d.ch[2].bytes_day && d.bytes_day == 5512ull * 125 * 86400,
          "a day: CAM1 %llu (main and sub), CAM2 %llu (its sub not recorded)", (unsigned long long)d.ch[0].bytes_day,
          (unsigned long long)d.ch[1].bytes_day);
    CHECK(d.g[0].days > 20.4 && d.g[0].days < 20.6 && d.g[1].days > 9.2 && d.g[1].days < 9.3,
          "days by size: main %.2f, back %.2f", d.g[0].days, d.g[1].days);
    /* CAM1's sub-stream in group back: its 512 kbit/s there, not in main. */
    d.g[0].sub = 0x4;
    d.g[1].sub = 0x3;
    rec_depth_calc(&d);
    CHECK(d.g[0].bytes_day == 4000ull * 125 * 86400 && d.g[1].bytes_day == 1512ull * 125 * 86400,
          "each stream in its own group: main %llu, back %llu", (unsigned long long)d.g[0].bytes_day,
          (unsigned long long)d.g[1].bytes_day);
    d.g[1].size = 0;
    rec_depth_calc(&d);
    CHECK(d.g[1].days == 0, "a group without a pool: no estimate");
}

/* An older file's Record Mode and pictures on events: record_sub on is
 * auto, off stop; snapshot_on_event on a Snapshot week of motion, AI and
 * alarms all week; its old C/M weeks kept as they are and read the same. */
static void test_config_rec_mode(void)
{
    char dir[] = "/tmp/vigil-recmode-XXXXXX", path[128];
    if (!mkdtemp(dir)) return;
    snprintf(path, sizeof path, "%s/vigil.yaml", dir);
    write_file(path, "cameras:\n  - protocol: rtsp\n    host: a\n    record_sub: \"on\"\n    snapshot_on_event: \"on\"\n"
                     "  - protocol: rtsp\n    host: b\n    record_sub: \"off\"\n    snapshot_on_event: \"off\"\n"
                     "schedule:\n  - camera: 2\n    mon: \"MMMMMMMMMMMMMMMMMMMMMMMMCCCCCCCCCCCCCCCCCCCCCCCC\"\n");
    CHECK(config_init(path) == 0, "an older file's cameras and schedule load");
    static vigil_config_t c;
    config_get(&c);
    CHECK(c.n_cameras == 2 && !strcmp(c.cameras[0].record_sub, "auto") && !strcmp(c.cameras[1].record_sub, "stop") &&
              !strcmp(c.cameras[0].record_main, "auto") && !strcmp(c.cameras[0].snapshots, "on"),
          "record_sub on: auto, off: stop (%s, %s)", c.cameras[0].record_sub, c.cameras[1].record_sub);
    rec_week_t w[CHANNEL_MAX];
    config_to_schedule(&c, REC_SCHED_SNAP, w);
    struct tm mon = { .tm_wday = 1, .tm_hour = 3 }, sat = { .tm_wday = 6, .tm_hour = 22 };
    CHECK(w[0].set && !w[1].set &&
              rec_week_at(&w[0], REC_SCHED_SNAP, &sat) == (SCHED_EV_MOTION | SCHED_EV_AI | SCHED_EV_ALARM),
          "snapshot_on_event on: CAM1's Snapshot week, its events all week; CAM2 none");
    config_to_schedule(&c, REC_SCHED_RECORD, w);
    CHECK(!w[0].set && w[1].set &&
              rec_week_at(&w[1], REC_SCHED_RECORD, &mon) == (SCHED_EV_MOTION | SCHED_EV_AI | SCHED_EV_ALARM) &&
              rec_week_at(&w[1], REC_SCHED_RECORD, &sat) == SCHED_EV_CONT,
          "CAM2's older week: M as motion, AI and alarms, C continuous");
    char *t = read_file(path);
    CHECK(t && !strstr(t, "snapshot_on_event: ") && strstr(t, "record_sub: auto") && strstr(t, "kind: snapshot"),
          "the file rewritten in the new shape:\n%s", t ? t : "");
    free(t);
    /* A cameras list in the older shape, through the API. */
    schema_errors_t e = { 0 };
    const char *body = "[{\"protocol\":\"rtsp\",\"host\":\"a\",\"record_sub\":\"off\"},"
                       "{\"protocol\":\"rtsp\",\"host\":\"b\",\"record_sub\":\"on\",\"snapshot_on_event\":\"on\"}]";
    CHECK(config_put_json("cameras", body, strlen(body), &e) == CONFIG_OK, "PUT cameras, older shape: %s",
          e.n ? e.e[0].msg : "");
    config_get(&c);
    config_to_schedule(&c, REC_SCHED_SNAP, w);
    CHECK(!strcmp(c.cameras[0].record_sub, "stop") && !strcmp(c.cameras[1].record_sub, "auto") && w[1].set &&
              rec_week_at(&w[1], REC_SCHED_SNAP, &mon) == (SCHED_EV_MOTION | SCHED_EV_AI | SCHED_EV_ALARM),
          "read as Record Mode and CAM2's Snapshot week");
    char cmd[80];
    snprintf(cmd, sizeof cmd, "rm -rf %s", dir);
    if (system(cmd)) {}
}

/* p2p: the network's name sealed in the file like a password, *** in the
 * API and kept when sent back so, the entries' checks, the options. */
static void test_config_p2p(void)
{
    char dir[] = "/tmp/vigil-p2p-XXXXXX", path[128];
    if (!mkdtemp(dir)) return;
    snprintf(path, sizeof path, "%s/vigil.yaml", dir);
    write_file(path, "p2p:\n  - name: office\n    server: vpn.example.org\n    network: \"north site cameras\"\n");
    CHECK(config_init(path) == 0, "loaded");
    vigil_config_t c;
    config_get(&c);
    CHECK(c.n_p2ps == 1 && !strcmp(c.p2p[0].network, "north site cameras") && c.p2p[0].port == 5800 &&
              c.p2p[0].enabled == 1 && !c.p2p[0].client_id[0] && !c.p2p[0].server_pubkey[0],
          "an entry, its defaults: port 5800, enabled");
    char *t = read_file(path);
    CHECK(t && !strstr(t, "north site") && strstr(t, "network: \"enc:v1:"),
          "a name found in the clear: sealed at once:\n%s", t ? t : "");
    free(t);
    char *j = config_get_json("p2p", 1);
    CHECK(j && strstr(j, "\"network\":\t\"***\"") && !strstr(j, "north") && !strstr(j, "enc:v1"),
          "the API shows ***: %s", j ? j : "");
    free(j);

    schema_errors_t e = { 0 };
    const char *body = "[{\"name\":\"head office\",\"server\":\"vpn.example.org\",\"network\":\"***\"},"
                       "{\"name\":\"lab\",\"server\":\"10.0.0.9\",\"port\":5801,\"network\":\"lab network\","
                       "\"client_id\":\"nvr-1\",\"enabled\":false,"
                       "\"server_pubkey\":\"08/L44r+k5Xqrv8CCooDPTJXsbrnC/qynZNfjAYM8ws=\","
                       "\"options\":\"--mtu 1280 --transport=tcp --create-network\"}]";
    CHECK(config_put_json("p2p", body, strlen(body), &e) == CONFIG_OK, "PUT: %s", e.n ? e.e[0].msg : "");
    config_get(&c);
    CHECK(c.n_p2ps == 2 && !strcmp(c.p2p[0].network, "north site cameras") && !strcmp(c.p2p[0].name, "head office") &&
              !strcmp(c.p2p[1].network, "lab network") && !c.p2p[1].enabled,
          "*** kept the stored name; a new one taken");
    t = read_file(path);
    CHECK(t && !strstr(t, "north site") && !strstr(t, "lab network") && strstr(t, "network: \"enc:v1:"),
          "both sealed in the file:\n%s", t ? t : "");
    free(t);
    vigil_config_t d;
    memset(&e, 0, sizeof e);
    CHECK(config_load_file(path, &d, &e) == 0 && !strcmp(d.p2p[1].network, "lab network") &&
              !strcmp(d.p2p[1].options, "--mtu 1280 --transport=tcp --create-network"),
          "read back");

    char buf[256];
    const char *argv[16];
    char msg[160];
    int n = config_p2p_options(c.p2p[1].options, buf, sizeof buf, argv, 16, msg, sizeof msg);
    CHECK(n == 3 && !strcmp(argv[0], "--mtu=1280") && !strcmp(argv[1], "--transport=tcp") &&
              !strcmp(argv[2], "--create-network"),
          "options as camex's arguments: %d", n);
    static const char *const bad[] = { "--mode server", "--pid-file=/etc/passwd", "--mtu 100", "--mtu",
                                       "--transport=quic", "--create-network=yes", "mtu=1280",
                                       "--bind-dev=eth0;reboot", NULL };
    for (int i = 0; bad[i]; ++i)
        CHECK(config_p2p_options(bad[i], buf, sizeof buf, argv, 16, msg, sizeof msg) < 0, "refused: %s", bad[i]);
    CHECK(config_p2p_options("", buf, sizeof buf, argv, 16, msg, sizeof msg) == 0, "none");

    /* The checks: a field each, and the list's own. */
    static const struct { const char *body, *path; } refuse[] = {
        { "[{\"name\":\"a/b\",\"server\":\"h\",\"network\":\"n\"}]", "p2p[0].name" },
        { "[{\"name\":\"a\",\"server\":\"h\"}]", "p2p[0].network" },
        { "[{\"name\":\"a\",\"server\":\"h h\",\"network\":\"n\"}]", "p2p[0].server" },
        { "[{\"name\":\"a\",\"server\":\"h\",\"network\":\"n\",\"server_pubkey\":\"short\"}]", "p2p[0].server_pubkey" },
        { "[{\"name\":\"a\",\"server\":\"h\",\"network\":\"n\",\"client_id\":\"a b\"}]", "p2p[0].client_id" },
        { "[{\"name\":\"a\",\"server\":\"h\",\"network\":\"n\",\"options\":\"--mode=server\"}]", "p2p[0].options" },
        { "[{\"name\":\"a\",\"server\":\"h\",\"network\":\"n\"},{\"name\":\"a\",\"server\":\"g\",\"network\":\"m\"}]",
          "p2p[1].name" },
        { "[{\"name\":\"a\",\"server\":\"h\",\"network\":\"n\"},{\"name\":\"b\",\"server\":\"h\",\"network\":\"n\"}]",
          "p2p[1].network" },
        { "[{\"name\":\"a\",\"server\":\"h\",\"network\":\"***\"},{\"name\":\"b\",\"server\":\"vpn.example.org\","
          "\"network\":\"***\"},{\"name\":\"c\",\"server\":\"x\",\"network\":\"***\"}]", "p2p[2].network" },
    };
    for (size_t i = 0; i < sizeof refuse / sizeof refuse[0]; ++i) {
        memset(&e, 0, sizeof e);
        CHECK(config_put_json("p2p", refuse[i].body, strlen(refuse[i].body), &e) == CONFIG_EINVAL && e.n &&
                  !strcmp(e.e[0].path, refuse[i].path),
              "refused at %s: %s %s", refuse[i].path, e.n ? e.e[0].path : "-", e.n ? e.e[0].msg : "");
    }
    body = "[{\"name\":\"a\",\"server\":\"h\",\"network\":\"n\"},{\"name\":\"b\",\"server\":\"h\",\"network\":\"n\","
           "\"client_id\":\"second\"}]";
    memset(&e, 0, sizeof e);
    CHECK(config_put_json("p2p", body, strlen(body), &e) == CONFIG_OK, "one network twice, another client ID: %s",
          e.n ? e.e[0].msg : "");
    fs_rm_rf(dir);
}

/* display: the output mode and what the live view draws over the video. */
/* ---- QoS (DSCP marking) ------------------------------------------------------------- */

static int sock_tos(int fd)
{
    int v = -1;
    socklen_t l = sizeof v;
    return getsockopt(fd, IPPROTO_IP, IP_TOS, &v, &l) < 0 ? -1 : v;
}

static void test_qos_config(void)
{
    CHECK(qos_tos(0) == 0 && qos_tos(34) == 136 && qos_tos(46) == 184 && qos_tos(63) == 252 &&
          qos_tos(64) == -1 && qos_tos(-1) == -1, "DSCP -> TOS: << 2, ECN bits 0, 0..63 only");
    CHECK(!strcmp(qos_dscp_name(34), "AF41") && !strcmp(qos_dscp_name(46), "EF") &&
          !strcmp(qos_dscp_name(16), "CS2") && !strcmp(qos_dscp_name(0), "CS0") && !qos_dscp_name(5),
          "DSCP names");

    vigil_config_t c;
    config_defaults(&c);
    int d[QOS_CLASSES];
    config_to_qos(&c, d);
    CHECK(!strcmp(c.qos.type, "off") && !d[QOS_VIDEO] && !d[QOS_MANAGEMENT] && !d[QOS_CAMERA] && !d[QOS_ALARM],
          "qos defaults: off, DSCP 0 everywhere");
    snprintf(c.qos.type, sizeof c.qos.type, "standard");
    c.qos.video = 7;                    /* ignored unless custom */
    config_to_qos(&c, d);
    CHECK(d[QOS_VIDEO] == 34 && d[QOS_MANAGEMENT] == 16 && d[QOS_CAMERA] == 34 && d[QOS_ALARM] == 18,
          "standard: AF41, CS2, AF41, AF21: %d %d %d %d", d[0], d[1], d[2], d[3]);
    snprintf(c.qos.type, sizeof c.qos.type, "custom");
    c.qos.management = 0;
    c.qos.camera = 63;
    config_to_qos(&c, d);
    CHECK(d[QOS_VIDEO] == 7 && d[QOS_MANAGEMENT] == 0 && d[QOS_CAMERA] == 63 && d[QOS_ALARM] == 18,
          "custom: the fields");

    const schema_section_t *sec = schema_section(&config_schema, "qos");
    schema_errors_t e = { 0 };
    cJSON *j = cJSON_Parse("{\"type\":\"custom\",\"video\":64}");
    CHECK(sec && schema_section_from_json(&config_schema, sec, j, &c, 1, &e) < 0 &&
          !strcmp(e.e[0].path, "qos.video"), "video 64: refused (%s %s)", e.n ? e.e[0].path : "", e.n ? e.e[0].msg : "");
    cJSON_Delete(j);
    memset(&e, 0, sizeof e);
    j = cJSON_Parse("{\"type\":\"custom\",\"alarm\":-1}");
    CHECK(sec && schema_section_from_json(&config_schema, sec, j, &c, 1, &e) < 0, "alarm -1: refused");
    cJSON_Delete(j);
    memset(&e, 0, sizeof e);
    j = cJSON_Parse("{\"type\":\"wfq\"}");
    CHECK(sec && schema_section_from_json(&config_schema, sec, j, &c, 1, &e) < 0, "an unknown type: refused");
    cJSON_Delete(j);
    memset(&e, 0, sizeof e);
    j = cJSON_Parse("{\"type\":\"custom\",\"video\":46,\"management\":0,\"camera\":63}");
    CHECK(sec && schema_section_from_json(&config_schema, sec, j, &c, 1, &e) == 0 && c.qos.video == 46 &&
          c.qos.camera == 63 && c.qos.alarm == 18, "custom 46/0/63: accepted, alarm its default");
    cJSON_Delete(j);
}

/* What qos_set and the markers do to real sockets: read back with
 * getsockopt(IP_TOS). */
static void test_qos_sockets(void)
{
    int l = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t al = sizeof a;
    if (l < 0 || bind(l, (struct sockaddr *)&a, sizeof a) < 0 || listen(l, 4) < 0 ||
        getsockname(l, (struct sockaddr *)&a, &al) < 0) {
        fprintf(stderr, "qos socket test: no listener, skipped\n");
        return;
    }
    int port = ntohs(a.sin_port);
    int dscp[QOS_CLASSES] = { [QOS_VIDEO] = 34, [QOS_MANAGEMENT] = 16, [QOS_CAMERA] = 26, [QOS_ALARM] = 18 };
    qos_set(dscp);
    CHECK(qos_mark_listeners(port, QOS_MANAGEMENT) == 1 && sock_tos(l) == 64, "the listener: CS2 (TOS %d)",
          sock_tos(l));

    char err[64];
    int c = net_connect("127.0.0.1", port, 2000, NULL, err, sizeof err);
    int s = c >= 0 ? accept(l, NULL, NULL) : -1;
    CHECK(c >= 0 && sock_tos(c) == 26 << 2, "net_connect: the camera class, AF31 (TOS %d)", sock_tos(c));
    CHECK(s >= 0 && sock_tos(s) == 64, "accepted: the listener's class (TOS %d)", sock_tos(s));

    /* the server's end found by its peer, as a WebSocket after its upgrade */
    struct sockaddr_in ca;
    socklen_t cal = sizeof ca;
    getsockname(c, (struct sockaddr *)&ca, &cal);
    CHECK(qos_mark_peer(port, "127.0.0.1", ntohs(ca.sin_port), QOS_VIDEO) == 0 && sock_tos(s) == 34 << 2,
          "by its peer: video (TOS %d)", sock_tos(s));
    CHECK(qos_mark_peer(port, "127.0.0.2", ntohs(ca.sin_port), QOS_VIDEO) < 0, "no such peer");

    /* a change marks the tracked ones again, each by its class */
    int dscp2[QOS_CLASSES] = { [QOS_VIDEO] = 46, [QOS_MANAGEMENT] = 8, [QOS_CAMERA] = 0, [QOS_ALARM] = 0 };
    int n = qos_set(dscp2);
    CHECK(n >= 3 && sock_tos(l) == 32 && sock_tos(s) == 184 && sock_tos(c) == 0,
          "qos_set: %d marked again; listener %d, video %d, camera %d", n, sock_tos(l), sock_tos(s), sock_tos(c));

    /* a closed fd whose number is reused by another socket is left alone */
    close(c);
    int u = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(u == c || u != c, "(fd %d reused as %d)", c, u);
    int dscp3[QOS_CLASSES] = { [QOS_CAMERA] = 10 };
    qos_set(dscp3);
    CHECK(u != c || sock_tos(u) == 0, "a reused fd: not marked (TOS %d)", sock_tos(u));

    /* IPv6: the traffic class */
    int s6 = socket(AF_INET6, SOCK_STREAM, 0);
    if (s6 >= 0) {
        int tc = -1;
        socklen_t tl = sizeof tc;
        CHECK(qos_apply(s6, 46) == 0 && getsockopt(s6, IPPROTO_IPV6, IPV6_TCLASS, &tc, &tl) == 0 && tc == 184,
              "IPv6: IPV6_TCLASS %d", tc);
        close(s6);
    }
    CHECK(qos_apply(l, 64) < 0, "64: refused");
    int zero[QOS_CLASSES] = { 0 };
    qos_set(zero);
    qos_forget(l);
    if (u >= 0) close(u);
    if (s >= 0) close(s);
    close(l);
}

/* ---- ports of vigild's servers ---------------------------------------------------- */

static char g_lc_what[8], g_lc_listen[64];
static int fake_listen_check(const char *what, const char *listen, char *err, size_t cap)
{
    snprintf(g_lc_what, sizeof g_lc_what, "%s", what);
    snprintf(g_lc_listen, sizeof g_lc_listen, "%s", listen);
    if (config_listen_port(listen) == 81) {
        snprintf(err, cap, "port 81 is in use");
        return -1;
    }
    return 0;
}

static void test_ports(void)
{
    CHECK(config_listen_port("0.0.0.0:80") == 80 && config_listen_port("8080") == 8080 &&
          config_listen_port("") == 0 && config_listen_port("x") == -1 && config_listen_port("1.2.3.4:") == -1,
          "the port of a listen setting");
    vigil_config_t c;
    config_defaults(&c);
    schema_errors_t e = { 0 };
    CHECK(c.rtsp_server.port == 554 && c.onvif_server.port == 8899 && c.netip_server.port == 34567 &&
          config_check_ports(&c, &e) == 0, "defaults: 80, 8080, 554, 8899, 34567, no clash");
    c.onvif_server.port = 80;
    CHECK(config_check_ports(&c, &e) < 0 && !strcmp(e.e[0].path, "onvif_server.port") &&
          strstr(e.e[0].msg, "web.listen"), "ONVIF on 80: the web server's (%s)", e.n ? e.e[0].msg : "");
    config_defaults(&c);
    memset(&e, 0, sizeof e);
    snprintf(c.api.listen, sizeof c.api.listen, "554");
    CHECK(config_check_ports(&c, &e) < 0 && !strcmp(e.e[0].path, "rtsp_server.port"), "API on 554: RTSP's");
    config_defaults(&c);
    memset(&e, 0, sizeof e);
    c.web.listen[0] = 0;
    c.netip_server.port = 80;
    CHECK(config_check_ports(&c, &e) == 0, "an empty web.listen holds no port");

    /* through the store: a clash, a listen the check refuses, then a good one */
    char dir[] = "/tmp/vigil-ports-XXXXXX", path[128];
    if (!mkdtemp(dir)) return;
    snprintf(path, sizeof path, "%s/vigil.yaml", dir);
    write_file(path, "web:\n  listen: \"0.0.0.0:80\"\n");
    config_init(path);
    memset(&e, 0, sizeof e);
    CHECK(config_put_json("netip_server", "{\"port\":80}", 11, &e) == CONFIG_EINVAL && e.n &&
          !strcmp(e.e[0].path, "netip_server.port"), "PUT NETIP onto the web server's port: refused");
    config_set_listen_check(fake_listen_check);
    memset(&e, 0, sizeof e);
    const char *w81 = "{\"listen\":\"0.0.0.0:81\"}";
    CHECK(config_put_json("web", w81, strlen(w81), &e) == CONFIG_EINVAL && !strcmp(e.e[0].path, "web.listen") &&
          strstr(e.e[0].msg, "in use") && !strcmp(g_lc_what, "web"), "web.listen onto a port in use: refused, why");
    const char *o81 = "{\"enabled\":true,\"port\":81}", *o81off = "{\"enabled\":false,\"port\":81}";
    memset(&e, 0, sizeof e);
    CHECK(config_put_json("onvif_server", o81, strlen(o81), &e) == CONFIG_EINVAL &&
          !strcmp(e.e[0].path, "onvif_server.port") && !strcmp(g_lc_what, "onvif") && !strcmp(g_lc_listen, "81"),
          "onvif_server.port onto a port in use: refused (%s)", e.n ? e.e[0].msg : "");
    g_lc_what[0] = 0;
    memset(&e, 0, sizeof e);
    CHECK(config_put_json("onvif_server", o81off, strlen(o81off), &e) == CONFIG_OK && !g_lc_what[0],
          "ONVIF off: its port is not tried");
    g_lc_what[0] = 0;
    const char *api_same = "{\"listen\":\"0.0.0.0:8080\"}";
    memset(&e, 0, sizeof e);
    CHECK(config_put_json("api", api_same, strlen(api_same), &e) == CONFIG_OK && !g_lc_what[0],
          "api.listen unchanged: not asked");
    const char *w82 = "{\"listen\":\"0.0.0.0:82\"}";
    vigil_config_t now;
    CHECK(config_put_json("web", w82, strlen(w82), &e) == CONFIG_OK && !strcmp(g_lc_listen, "0.0.0.0:82") &&
          (config_get(&now), !strcmp(now.web.listen, "0.0.0.0:82")), "web.listen to a free port: saved");
    config_set_listen_check(NULL);

    /* net_listen_check: a port this process listens on is in use */
    int l = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t al = sizeof a;
    if (l >= 0 && bind(l, (struct sockaddr *)&a, sizeof a) == 0 && listen(l, 1) == 0 &&
        getsockname(l, (struct sockaddr *)&a, &al) == 0) {
        char lst[32], err[160] = "";
        snprintf(lst, sizeof lst, "127.0.0.1:%d", ntohs(a.sin_port));
        CHECK(net_listen_check(lst, err, sizeof err) < 0 && strstr(err, "in use"), "a port in use: %s", err);
        close(l);
        CHECK(net_listen_check(lst, err, sizeof err) == 0, "free again: %s", err);
        CHECK(net_listen_check("1.2.3.4:x", err, sizeof err) < 0 && net_listen_check("10.0.0.1x:80", err, sizeof err) < 0,
              "not listen settings");
    }
    unlink(path);
    rmdir(dir);
}

/* ip_aliases: the address form, a duplicate, and an address the system
 * has (the check vigild sets) refused with the entry's path; one already
 * saved is not asked again. */
static uint32_t g_own_ip;
static int      g_alias_asked;
static int fake_alias_check(const char *ifname, uint32_t ip, char *err, size_t cap)
{
    ++g_alias_asked;
    if (ip != g_own_ip) return 0;
    snprintf(err, cap, "%s's own address", ifname);
    return -1;
}

static void test_alias_config(void)
{
    uint32_t ip;
    int p;
    char err[128];
    CHECK(config_cidr("192.168.1.250/24", &ip, &p, err, sizeof err) == 0 && ip == 0xc0a801fau && p == 24,
          "a.b.c.d/24");
    CHECK(config_cidr("10.1.2.3/32", &ip, &p, err, sizeof err) == 0 && p == 32, "/32: a host address");
    CHECK(config_cidr("192.168.1.250", NULL, NULL, err, sizeof err) < 0 && strstr(err, "prefix"), "no prefix: %s", err);
    CHECK(config_cidr("192.168.1.0/24", NULL, NULL, err, sizeof err) < 0 && strstr(err, "subnet's own"),
          "the subnet's own: %s", err);
    CHECK(config_cidr("192.168.1.255/24", NULL, NULL, err, sizeof err) < 0, "broadcast refused");
    CHECK(config_cidr("127.0.0.2/8", NULL, NULL, err, sizeof err) < 0 && config_cidr("224.0.0.1/4", NULL, NULL, err,
          sizeof err) < 0 && config_cidr("1.2.3.4/33", NULL, NULL, err, sizeof err) < 0 &&
          config_cidr("1.2.3.4/x", NULL, NULL, err, sizeof err) < 0 && config_cidr("1.2.3/24", NULL, NULL, err,
          sizeof err) < 0, "loopback, multicast, /33, /x, three octets: refused");

    vigil_config_t c;
    config_defaults(&c);
    CHECK(!c.network.vnic && c.n_ip_aliases == 0, "defaults: no VNIC, no aliases");
    schema_errors_t e = { 0 };
    const schema_section_t *sec = schema_section(&config_schema, "ip_aliases");
    cJSON *j = cJSON_Parse("[{\"address\":\"192.168.1.250/24\"},{\"interface\":\"wlan0\",\"address\":\"10.0.0.9/8\","
                           "\"auto\":true}]");
    CHECK(sec && schema_section_from_json(&config_schema, sec, j, &c, 1, &e) == 0 && c.n_ip_aliases == 2 &&
          !strcmp(c.ip_alias[0].interface, "eth0") && c.ip_alias[1].is_auto && !c.ip_alias[0].is_auto,
          "two aliases: eth0 by default, the second automatic");
    cJSON_Delete(j);
    memset(&e, 0, sizeof e);
    j = cJSON_Parse("[{\"interface\":\"eth0 up\",\"address\":\"192.168.1.250/24\"}]");
    CHECK(sec && schema_section_from_json(&config_schema, sec, j, &c, 1, &e) < 0, "an interface with a space: refused");
    cJSON_Delete(j);
    memset(&e, 0, sizeof e);
    j = cJSON_Parse("[{\"address\":\"192.168.1.250\"}]");
    CHECK(sec && schema_section_from_json(&config_schema, sec, j, &c, 1, &e) < 0 &&
          !strcmp(e.e[0].path, "ip_aliases[0].address"), "no prefix: refused at its path (%s)", e.n ? e.e[0].path : "");
    cJSON_Delete(j);

    /* through the store: a duplicate, the system's own address, then good */
    char dir[] = "/tmp/vigil-alias-XXXXXX", path[128];
    if (!mkdtemp(dir)) return;
    snprintf(path, sizeof path, "%s/vigil.yaml", dir);
    write_file(path, "");
    config_init(path);
    const char *dup = "[{\"address\":\"192.168.1.250/24\"},{\"interface\":\"wlan0\",\"address\":\"192.168.1.250/16\"}]";
    memset(&e, 0, sizeof e);
    CHECK(config_put_json("ip_aliases", dup, strlen(dup), &e) == CONFIG_EINVAL && e.n &&
          !strcmp(e.e[0].path, "ip_aliases[1].address") && strstr(e.e[0].msg, "listed already"),
          "the same address twice (another interface, another prefix): refused (%s)", e.n ? e.e[0].msg : "");
    g_own_ip = 0xc0a80114u;             /* 192.168.1.20 */
    config_set_alias_check(fake_alias_check);
    const char *own = "[{\"address\":\"192.168.1.20/24\"}]";
    memset(&e, 0, sizeof e);
    CHECK(config_put_json("ip_aliases", own, strlen(own), &e) == CONFIG_EINVAL && e.n &&
          strstr(e.e[0].msg, "eth0's own address"), "the interface's own address: refused (%s)", e.n ? e.e[0].msg : "");
    const char *good = "[{\"address\":\"192.168.1.250/24\"}]";
    memset(&e, 0, sizeof e);
    g_alias_asked = 0;
    CHECK(config_put_json("ip_aliases", good, strlen(good), &e) == CONFIG_OK && g_alias_asked == 1, "a free one: saved");
    g_own_ip = 0xc0a801fau;             /* the system has it now (it is applied) */
    g_alias_asked = 0;
    const char *more = "[{\"address\":\"192.168.1.250/24\"},{\"address\":\"10.0.0.250/24\"}]";
    memset(&e, 0, sizeof e);
    CHECK(config_put_json("ip_aliases", more, strlen(more), &e) == CONFIG_OK && g_alias_asked == 1,
          "the saved one is not asked again, the new one is");
    vigil_config_t now;
    config_get(&now);
    CHECK(now.n_ip_aliases == 2 && !strcmp(now.ip_alias[1].address, "10.0.0.250/24"), "in force");
    config_set_alias_check(NULL);
    const char *vn = "{\"vnic\":true}";
    CHECK(config_put_json("network", vn, strlen(vn), &e) == CONFIG_OK && (config_get(&now), now.network.vnic),
          "network.vnic saved");
    char *txt = read_file(path);
    CHECK(txt && strstr(txt, "vnic: true") && strstr(txt, "address: \"10.0.0.250/24\""), "in the file:\n%s",
          txt ? txt : "");
    free(txt);
    unlink(path);
    rmdir(dir);
}

static void test_display_config(void)
{
    vigil_config_t c;
    config_defaults(&c);
    CHECK(!strcmp(c.display.output, "auto") && !strcmp(c.display.clock_position, "top-right") &&
          !strcmp(c.display.clock_size, "medium") && !strcmp(c.display.clock_background, "outline") &&
          !strcmp(c.display.name_position, "auto") && !strcmp(c.display.name_background, "outline") &&
          !strcmp(c.display.icons_position, "bottom-right") && !strcmp(c.display.icons_background, "outline"),
          "display defaults: the monitor's own mode, an outlined clock at the top right, the names auto, "
          "icons bottom right");
    CHECK(c.display.rec_icon == 1 && c.display.alarm_icons == 1 && c.display.tile_dividers == 1 &&
              c.display.alert_frame == 0,
          "display defaults: REC and alarm icons, lines between tiles, no alarm frame");

    unsigned w = 0, h = 0, hz = 0;
    CHECK(config_output_mode("1920x1080@50", &w, &h, &hz) == 0 && w == 1920 && h == 1080 && hz == 50,
          "1920x1080@50: %ux%u@%u", w, h, hz);
    CHECK(config_output_mode("1920x1080", &w, &h, &hz) < 0 && config_output_mode("1920x1080@60Hz", &w, &h, &hz) < 0 &&
          config_output_mode("0x1080@60", &w, &h, &hz) < 0 && config_output_mode("", &w, &h, &hz) < 0,
          "not modes: no rate, a unit, a zero, nothing");
    w = h = hz = 7;
    CHECK(config_output_mode("auto", &w, &h, &hz) == 0 && !w && !h && !hz && config_output_mode("Auto", &w, &h, &hz) < 0,
          "auto: all zero (the monitor's own), and only so spelt");

    char dir[] = "/tmp/vigil-disp-XXXXXX", path[128], err[160];
    if (!mkdtemp(dir)) return;
    snprintf(path, sizeof path, "%s/vigil.yaml", dir);
    write_file(path, "display:\n"
                     "  output: 1920x1080@60\n"
                     "  clock_position: bottom-center\n"
                     "  clock_size: xlarge\n"
                     "  clock_background: box\n"
                     "  name_position: \"off\"\n"
                     "  icons_position: top-left\n"
                     "  icons_background: none\n"
                     "  rec_icon: false\n"
                     "  tile_dividers: false\n"
                     "  alert_frame: true\n");
    schema_errors_t e = { 0 };
    CHECK(config_load_file(path, &c, &e) == 0, "display read: %s %s", e.n ? e.e[0].path : "", e.n ? e.e[0].msg : "");
    CHECK(!strcmp(c.display.output, "1920x1080@60") && !strcmp(c.display.clock_position, "bottom-center") &&
          !strcmp(c.display.clock_size, "xlarge") && !strcmp(c.display.clock_background, "box") &&
          !strcmp(c.display.name_position, "off") && !strcmp(c.display.name_size, "medium") &&
          !strcmp(c.display.icons_position, "top-left") && !strcmp(c.display.icons_background, "none"),
          "display as written, the rest defaults");
    CHECK(!c.display.rec_icon && c.display.alarm_icons && !c.display.tile_dividers && c.display.alert_frame,
          "display switches as written, alarm_icons by default: %d %d %d %d", c.display.rec_icon,
          c.display.alarm_icons, c.display.tile_dividers, c.display.alert_frame);

    /* written back, and read again the same */
    CHECK(config_save_file(path, &c, err, sizeof err) == 0, "save: %s", err);
    char *raw = read_file(path);
    CHECK(raw && strstr(raw, "\ndisplay:\n") &&
          strstr(raw, "  output: \"1920x1080@60\"\n") && strstr(raw, "  clock_background: box\n") &&
          strstr(raw, "  name_position: \"off\"\n") && strstr(raw, "  icons_background: none\n") &&
          strstr(raw, "  rec_icon: false\n") &&
          strstr(raw, "  alarm_icons: true\n") && strstr(raw, "  alert_frame: true\n"),
          "display in the YAML:\n%s", raw ? raw : "");
    free(raw);
    raw = config_file_text(&c, CONFIG_YAML);
    CHECK(raw && strstr(raw, "\n# Display: The HDMI/VGA output") &&
          strstr(raw, "  # Clock background: outline: hard-edged text"), "and its help, printed:\n%s", raw ? raw : "");
    free(raw);
    vigil_config_t d;
    memset(&e, 0, sizeof e);
    CHECK(config_load_file(path, &d, &e) == 0 && !memcmp(&c.display, &d.display, sizeof c.display),
          "display round trip");

    /* values outside the lists: refused, each by its path */
    static const struct { const char *yaml, *path; } bad[] = {
        { "display:\n  output: 800x600@60\n", "display.output" },
        { "display:\n  output: 1920x1080\n", "display.output" },
        { "display:\n  clock_position: middle\n", "display.clock_position" },
        { "display:\n  name_position: top-center\n", "display.name_position" },
        { "display:\n  icons_position: \"off\"\n", "display.icons_position" },
        { "display:\n  clock_size: huge\n", "display.clock_size" },
        { "display:\n  name_background: shadow\n", "display.name_background" },
        { "display:\n  alert_frame: sometimes\n", "display.alert_frame" },
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        write_file(path, bad[i].yaml);
        memset(&e, 0, sizeof e);
        CHECK(config_load_file(path, &c, &e) < 0 && e.n && !strcmp(e.e[0].path, bad[i].path),
              "%s refused at %s (%s)", bad[i].yaml, bad[i].path, e.n ? e.e[0].path : "no error");
    }

    /* the API's section: a partial one, the rest its defaults */
    write_file(path, "display:\n  output: 1920x1080@60\n");
    CHECK(config_init(path) == 0, "store");
    const char *body = "{\"clock_position\":\"top-left\",\"clock_background\":\"box\"}";
    memset(&e, 0, sizeof e);
    CHECK(config_put_json("display", body, strlen(body), &e) == CONFIG_OK, "PUT display");
    config_get(&c);
    CHECK(!strcmp(c.display.clock_position, "top-left") && !strcmp(c.display.clock_background, "box") &&
          !strcmp(c.display.output, "auto"), "PUT display: what it says, the rest defaults");
    char *j = config_get_json("display", 1);
    CHECK(j && strstr(j, "\"output\":\t\"auto\"") && strstr(j, "\"clock_position\":\t\"top-left\""),
          "GET display: %s", j ? j : "");
    free(j);
    body = "{\"output\":\"640x480@60\"}";
    memset(&e, 0, sizeof e);
    CHECK(config_put_json("display", body, strlen(body), &e) == CONFIG_EINVAL && !strcmp(e.e[0].path, "display.output"),
          "PUT display: a mode not in the list is refused");
    body = "{\"colour\":\"red\"}";
    memset(&e, 0, sizeof e);
    CHECK(config_put_json("display", body, strlen(body), &e) == CONFIG_EINVAL && !strcmp(e.e[0].path, "display.colour"),
          "PUT display: an unknown setting is refused");
    fs_rm_rf(dir);
}

/* ---- NETIP's encryption (netip_crypt.c) ---------------------------------------------- */

static int never(void) { return 0; }
static int at_once(void) { return 1; }

static int test_rng(void *ctx, unsigned char *out, size_t n)
{
    (void)ctx;
    return vg_random(out, n, VG_RAND_WEAK);
}

/* `text` wrapped as a client does it, with only what the device gives out. */
static void rsa_wrap(const char *pub, const char *text, char hex[NETIP_RSA_HEX + 1])
{
    char n[NETIP_RSA_HEX + 1];
    unsigned char out[NETIP_RSA_BITS / 8] = { 0 };
    memcpy(n, pub, NETIP_RSA_HEX);
    n[NETIP_RSA_HEX] = 0;
    mbedtls_rsa_context r;
    mbedtls_mpi N, E;
    mbedtls_mpi_init(&N);
    mbedtls_mpi_init(&E);
#if MBEDTLS_VERSION_MAJOR >= 3
    mbedtls_rsa_init(&r);
#else
    mbedtls_rsa_init(&r, MBEDTLS_RSA_PKCS_V15, 0);
#endif
    int rc = mbedtls_mpi_read_string(&N, 16, n) | mbedtls_mpi_read_string(&E, 16, pub + NETIP_RSA_HEX + 1) |
             mbedtls_rsa_import(&r, &N, NULL, NULL, NULL, &E) | mbedtls_rsa_complete(&r);
#if MBEDTLS_VERSION_MAJOR >= 3
    rc |= mbedtls_rsa_pkcs1_encrypt(&r, test_rng, NULL, strlen(text), (const unsigned char *)text, out);
#else
    rc |= mbedtls_rsa_pkcs1_encrypt(&r, test_rng, NULL, MBEDTLS_RSA_PUBLIC, strlen(text), (const unsigned char *)text, out);
#endif
    CHECK(rc == 0, "netip rsa: a client wraps with the key given (%d)", rc);
    for (size_t i = 0; i < sizeof out; ++i) snprintf(hex + 2 * i, 3, "%02X", out[i]);
    mbedtls_rsa_free(&r);
    mbedtls_mpi_free(&N);
    mbedtls_mpi_free(&E);
}

static void test_netip_crypt(void)
{
    /* The bodies: made with openssl (aes-128-cbc, a zero IV, zeros after). */
    static const uint8_t key[] = "Ab3xQ9zK0mN7pR2s";
    static const char ka[] = "{\"Name\":\"KeepAlive\",\"SessionID\":\"0x00000001\"}\n";
    static const char ka_enc[] = "i3TnsLIsViPtuOoAjRV8sijG1BnGFDOKnnsA9RPnhKt+7dLvyFR84ngXfO06+ZA9";
    static const char full_enc[] = "r/opoquehIag5yEeWXlZVhkiPve3EJev26397OWLjLU=";
    size_t n = 0;
    char *t = netip_body_seal(key, ka, sizeof ka - 1, &n);
    CHECK(t && !strcmp(t, ka_enc) && n == sizeof ka_enc, "netip aes: a body sealed (%s)", t ? t : "-");
    free(t);
    t = netip_body_seal(key, "0123456789abcdef", 16, &n);
    CHECK(t && !strcmp(t, full_enc), "netip aes: a whole block is padded with another (%s)", t ? t : "-");
    free(t);
    uint8_t *b = netip_body_open(key, ka_enc, sizeof ka_enc, &n);
    CHECK(b && n == 48 && !strcmp((char *)b, ka), "netip aes: and opened, its NUL left out");
    free(b);
    b = netip_body_open(key, "i3TnsLIsViPtuOoAjRV8sg==\n", 25, &n);
    CHECK(b && n == 16 && !memcmp(b, ka, 16), "netip aes: a newline after it");
    free(b);
    CHECK(!netip_body_open(key, ka, sizeof ka - 1, &n) && !netip_body_open(key, "", 0, &n) &&
              !netip_body_open(key, "AAAA", 4, &n) && !netip_body_open(key, "\0\n", 2, &n),
          "netip aes: a clear body, none, less than a block: not opened");
    CHECK(netip_is_clear(1000) && netip_is_clear(1412) && netip_is_clear(1413) && !netip_is_clear(1006) &&
              !netip_is_clear(1410) && !netip_is_clear(1504),
          "netip: the login and the media stay clear, a keepalive, a start and an alarm do not");

    char pub[NETIP_RSA_HEX + 16], hex[NETIP_RSA_HEX + 1], out[NETIP_RSA_MAX + 1], small[4];
    CHECK(netip_rsa_public(pub, sizeof pub) < 0, "netip rsa: no key before it is made");
    CHECK(netip_rsa_make(at_once) < 0 && netip_rsa_public(pub, sizeof pub) < 0, "netip rsa: stopped while it is made");
    CHECK(netip_rsa_make(never) == 0 && netip_rsa_make(NULL) == 0, "netip rsa: made, once");
    CHECK(netip_rsa_public(pub, sizeof pub) == 0 && strlen(pub) == NETIP_RSA_HEX + 7 &&
              !strcmp(pub + NETIP_RSA_HEX, ",010001") && strspn(pub, "0123456789ABCDEF") == NETIP_RSA_HEX,
          "netip rsa: its public half as XM writes it (%s)", pub);
    CHECK(netip_rsa_public(pub, NETIP_RSA_HEX) < 0, "netip rsa: too small a place for it");
    rsa_wrap(pub, "viewer", hex);
    CHECK(netip_rsa_open(hex, out, sizeof out) == 6 && !strcmp(out, "viewer"), "netip rsa: a name opened (%s)", out);
    CHECK(netip_rsa_open(hex, small, sizeof small) < 0 && !small[0], "netip rsa: longer than its place");
    hex[7] = hex[7] == '0' ? '1' : '0';
    CHECK(netip_rsa_open(hex, out, sizeof out) < 0 && !out[0], "netip rsa: changed, not opened");
    hex[9] = 'g';
    CHECK(netip_rsa_open(hex, out, sizeof out) < 0 && netip_rsa_open("00", out, sizeof out) < 0,
          "netip rsa: no hex, or too short");
}

/* ---- the passwords' cipher (secret.c) and the configuration's sealed passwords ---- */

static void test_secret_cipher(const char *keydir)
{
    char key[128], other[128], none[128], buf[2048], out[1100];
    secret_key_path(key, sizeof key);
    snprintf(other, sizeof other, "%s/other.key", keydir);
    snprintf(none, sizeof none, "%s/none/vigil.key", keydir);
    CHECK(access(key, F_OK) < 0, "no key before it is needed");
    CHECK(secret_seal("t:a", "pass word", buf, sizeof buf) == SECRET_OK && secret_is_sealed(buf) &&
              !strstr(buf, "pass"), "sealed: %s", buf);
    struct stat st;
    char *k = read_file(key);
    CHECK(stat(key, &st) == 0 && (st.st_mode & 0777) == 0600 && k && strlen(k) == 65 &&
              strspn(k, "0123456789abcdef") == 64, "the key: made at the first seal, 0600, 64 hex digits");
    free(k);
    CHECK(strlen(buf) + 1 == SECRET_SEALED_SIZE(9), "SECRET_SEALED_SIZE is exact for 9 bytes (%zu)", strlen(buf));
    CHECK(secret_open("t:a", buf, out, sizeof out) == SECRET_OK && !strcmp(out, "pass word"), "round trip");
    chmod(key, 0644);
    secret_set_key_path(key);
    CHECK(secret_open("t:a", buf, out, sizeof out) == SECRET_OK && stat(key, &st) == 0 &&
              (st.st_mode & 0777) == 0600, "a key readable by others is read, and made 0600 again");
    char again[256];
    secret_seal("t:a", "pass word", again, sizeof again);
    CHECK(strcmp(again, buf) != 0, "a fresh nonce each time");
    CHECK(secret_open("t:b", buf, out, sizeof out) == SECRET_EAUTH && !out[0], "another field's value does not open");
    char bent[2048];
    snprintf(bent, sizeof bent, "%s", buf);
    bent[12] = bent[12] == 'A' ? 'B' : 'A';
    CHECK(secret_open("t:a", bent, out, sizeof out) == SECRET_EAUTH, "a changed value does not open");
    CHECK(secret_open("t:a", "enc:v1:@@@", out, sizeof out) == SECRET_EFORMAT, "not base64");
    CHECK(secret_open("t:a", "enc:v1:AAAA", out, sizeof out) == SECRET_EFORMAT, "too short");
    CHECK(secret_open("t:a", "plain", out, sizeof out) == SECRET_EFORMAT, "not sealed");
    CHECK(secret_open("t:a", buf, out, 5) == SECRET_EFORMAT, "does not fit");
    CHECK(secret_seal("t:a", "", buf + 1024, 1024) == SECRET_OK && secret_open("t:a", buf + 1024, out, sizeof out) ==
              SECRET_OK && !out[0], "an empty value");
    char longp[1025];
    memset(longp, 'x', 1024);
    longp[1024] = 0;
    CHECK(secret_seal("t:a", longp, buf, sizeof buf) == SECRET_OK && secret_open("t:a", buf, out, sizeof out) ==
              SECRET_OK && !strcmp(out, longp), "1024 bytes");
    CHECK(secret_seal("t:a", longp, buf, 100) == SECRET_EFORMAT, "too small for it");
    secret_seal("t:a", "pass word", buf, sizeof buf);

    /* Another key, no key, a broken one: the value does not open, nothing crashes. */
    secret_set_key_path(other);
    CHECK(secret_open("t:a", buf, out, sizeof out) == SECRET_ENOKEY && !out[0], "no key file: ENOKEY");
    CHECK(access(other, F_OK) < 0, "opening never makes a key");
    CHECK(secret_ensure_key() == SECRET_OK && access(other, F_OK) == 0, "secret_ensure_key makes one");
    CHECK(secret_open("t:a", buf, out, sizeof out) == SECRET_EAUTH && !out[0], "another key: EAUTH");
    write_file(other, "0123\n");
    secret_set_key_path(other);
    CHECK(secret_open("t:a", buf, out, sizeof out) == SECRET_EBADKEY &&
              secret_seal("t:a", "x", again, sizeof again) == SECRET_EBADKEY, "a short key file: EBADKEY");
    k = read_file(other);
    CHECK(k && !strcmp(k, "0123\n"), "and it is never replaced");
    free(k);
    secret_set_key_path(none);
    CHECK(secret_seal("t:a", "x", again, sizeof again) == SECRET_ENOKEY, "no directory for a key: ENOKEY");
    secret_set_key_path(key);
    CHECK(secret_open("t:a", buf, out, sizeof out) == SECRET_OK && !strcmp(out, "pass word"), "the key again");
}

/* An older file's one network share (nas: type cifs|nfs|none, mounted
 * at /mnt/nas) read as the list's share "nas" at /mnt/nas/nas, its
 * password (sealed under config:nas.password) opened, the recording paths
 * under /mnt/nas following it; rewritten in the list's form. */
static void test_config_nas_upgrade(const char *path)
{
    char sealed[256], text[1024];
    vigil_config_t d;
    schema_errors_t e = { 0 };
    CHECK(secret_seal("config:nas.password", "Old-Nas", sealed, sizeof sealed) == SECRET_OK, "sealed the old way");
    snprintf(text, sizeof text,
             "record:\n  path: /mnt/nas/rec\n"
             "record_targets:\n  - id: share\n    path: /mnt/nas/rec2\n  - id: other\n    path: /mnt/nasty/rec\n"
             "snapshot:\n  path: /mnt/nas\n"
             "nas:\n  type: cifs\n  server: 10.0.0.5\n  share: rec\n  user: \"\"\n  password: \"%s\"\n"
             "  options: vers=3.0\n", sealed);
    CHECK(load_text(path, text, &d, &e) == 0, "an older file loads: %s", e.n ? e.e[0].msg : "");
    CHECK(d.n_nas == 1 && !strcmp(d.nas[0].name, "nas") && !strcmp(d.nas[0].type, "smb") && d.nas[0].guest &&
              !strcmp(d.nas[0].server, "10.0.0.5") && !strcmp(d.nas[0].share, "rec") &&
              !strcmp(d.nas[0].options, "vers=3.0") && !strcmp(d.nas[0].password, "Old-Nas"),
          "cifs without a user: the SMB guest share nas, its password opened (%d, %s, %s, %d, %s)", d.n_nas,
          d.nas[0].name, d.nas[0].type, d.nas[0].guest, d.nas[0].password);
    CHECK(!strcmp(d.record.path, "/mnt/nas/nas/rec") && !strcmp(d.rec_target[0].path, "/mnt/nas/nas/rec2") &&
              !strcmp(d.rec_target[1].path, "/mnt/nasty/rec") && !strcmp(d.snapshot.path, "/mnt/nas/nas"),
          "the paths under /mnt/nas follow it: %s %s %s %s", d.record.path, d.rec_target[0].path,
          d.rec_target[1].path, d.snapshot.path);

    CHECK(load_text(path, "nas:\n  type: nfs\n  server: nas.lan\n  share: /export/nvr\n", &d, &e) == 0 &&
              d.n_nas == 1 && !strcmp(d.nas[0].type, "nfs") && d.nas[0].nfs_version == 3 && !d.nas[0].guest,
          "NFS stays at version 3: %s %d", d.nas[0].type, d.nas[0].nfs_version);
    CHECK(load_text(path, "nas:\n  type: cifs\n  server: nas.lan\n  share: rec\n  user: nvr\n", &d, &e) == 0 &&
              d.n_nas == 1 && !d.nas[0].guest && !strcmp(d.nas[0].user, "nvr"), "SMB with a user");
    CHECK(load_text(path, "record:\n  path: /mnt/nas/rec\nnas:\n  type: none\n  server: x\n", &d, &e) == 0 &&
              d.n_nas == 0 && !strcmp(d.record.path, "/mnt/nas/rec"),
          "none: no share, nothing moved (%d, %s)", d.n_nas, d.record.path);
    CHECK(load_text(path, "nas:\n  - name: a\n    type: cifs\n    server: s\n    share: x\n    guest: true\n",
                    &d, &e) == 0 && d.n_nas == 1 && !strcmp(d.nas[0].type, "smb") && d.nas[0].nfs_version == 4,
          "a list's cifs is smb; NFS 4 by default: %s", e.n ? e.e[0].msg : d.nas[0].type);
    CHECK(load_text(path, "nas:\n  - name: Bad.Name\n    server: s\n    share: x\n", &d, &e) < 0 &&
              e.n && strstr(e.e[0].path, "nas[0].name"), "a name: a-z, 0-9, - and _");

    /* config_init writes it back as a list, the password sealed anew. */
    write_file(path, text);
    CHECK(config_init(path) == 0, "the older file in force");
    char *t = read_file(path);
    CHECK(t && strstr(t, "  - name: nas") && strstr(t, "path: /mnt/nas/nas/rec") && !strstr(t, sealed) &&
              !strstr(t, "Old-Nas") && strstr(t, "password: \"enc:v1:"),
          "rewritten as a list:\n%s", t ? t : "");
    free(t);
    memset(&e, 0, sizeof e);
    CHECK(config_load_file(path, &d, &e) == 0 && d.n_nas == 1 && !strcmp(d.nas[0].password, "Old-Nas"),
          "and its password opens where it is now: %s", e.n ? e.e[0].msg : d.nas[0].password);

    /* "***" is the stored share's of that name, wherever it is in the list. */
    const char *two = "[{\"name\": \"b\", \"server\": \"s\", \"share\": \"x\", \"user\": \"u\", "
                      "\"password\": \"B-Pass\"}, {\"name\": \"nas\", \"type\": \"cifs\", \"server\": \"10.0.0.5\", "
                      "\"share\": \"rec\", \"guest\": true, \"password\": \"***\"}]";
    memset(&e, 0, sizeof e);
    CHECK(config_put_json("nas", two, strlen(two), &e) == CONFIG_OK, "two shares: %s", e.n ? e.e[0].msg : "");
    config_get(&d);
    CHECK(d.n_nas == 2 && !strcmp(d.nas[1].password, "Old-Nas") && !strcmp(d.nas[0].password, "B-Pass") &&
              !strcmp(d.nas[1].type, "smb"), "*** kept by name, not by place");
    const char *dup = "[{\"name\": \"b\", \"server\": \"s\", \"share\": \"x\", \"guest\": true}, "
                      "{\"name\": \"b\", \"server\": \"s\", \"share\": \"y\", \"guest\": true}]";
    memset(&e, 0, sizeof e);
    CHECK(config_put_json("nas", dup, strlen(dup), &e) == CONFIG_EINVAL && e.n && !strcmp(e.e[0].path, "nas[1].name"),
          "names unique: %s", e.n ? e.e[0].path : "");
    const char *nouser = "[{\"name\": \"c\", \"server\": \"s\", \"share\": \"x\"}]";
    memset(&e, 0, sizeof e);
    CHECK(config_put_json("nas", nouser, strlen(nouser), &e) == CONFIG_EINVAL && e.n &&
              !strcmp(e.e[0].path, "nas[0].user"), "SMB: a user or guest: %s", e.n ? e.e[0].path : "");
    const char *renamed = "[{\"name\": \"z\", \"server\": \"s\", \"share\": \"x\", \"user\": \"u\", "
                          "\"password\": \"***\"}]";
    memset(&e, 0, sizeof e);
    CHECK(config_put_json("nas", renamed, strlen(renamed), &e) == CONFIG_EINVAL && e.n &&
              !strcmp(e.e[0].path, "nas[0].password"), "*** of a name not stored: send it");
}

/* The configuration's passwords: sealed in the file, themselves in memory. */
static void test_config_seal(void)
{
    char dir[] = "/tmp/vigil-seal-XXXXXX", path[128], err[300], key[128];
    if (!mkdtemp(dir)) return;
    snprintf(path, sizeof path, "%s/vigil.yaml", dir);
    vigil_config_t c, d;
    schema_errors_t e = { 0 };
    config_defaults(&c);
    c.n_cameras = 3;
    c.cameras[0].addr = cam_url("rtsp://admin:Cam-Pa55@10.0.0.2/stream");
    snprintf(c.cameras[0].addr.sub_path, sizeof c.cameras[0].addr.sub_path, "/sub");
    c.cameras[1].addr = cam_url("netip://admin:@10.0.0.3/");
    c.cameras[2].addr = cam_url("rtsp://10.0.0.4/live");
    for (int i = 0; i < 3; ++i) c.cameras[i].enabled = 1;
    snprintf(c.smtp.password, sizeof c.smtp.password, "Mail-Pa55");
    snprintf(c.ddns.password, sizeof c.ddns.password, "Ddns-Pa55");
    c.n_nas = 1;
    c.nas[0] = (config_nas_t){ .name = "nas", .type = "smb", .server = "10.0.0.5", .share = "rec", .user = "nvr",
                               .password = "Nass-Pa55", .nfs_version = 4 };
    CHECK(config_save_file(path, &c, err, sizeof err) == 0, "save: %s", err);
    char *t = read_file(path);
    CHECK(t && !strstr(t, "Pa55") && strstr(t, "\n    password: \"enc:v1:") && strstr(t, "host: \"10.0.0.3\"\n") &&
              strstr(t, "path: /live\n") && !strstr(t, "\n  - url:"),
          "no password in the clear, the cameras as fields:\n%s", t ? t : "");
    memset(&e, 0, sizeof e);
    CHECK(config_load_file(path, &d, &e) == 0 && cam_addr_same(&d.cameras[0].addr, &c.cameras[0].addr) &&
              !strcmp(d.smtp.password, "Mail-Pa55") && !strcmp(d.ddns.password, "Ddns-Pa55") &&
              !strcmp(d.nas[0].password, "Nass-Pa55") && cam_addr_same(&d.cameras[1].addr, &c.cameras[1].addr),
          "read back as they were: %s", e.n ? e.e[0].msg : cam_s(&d.cameras[0].addr));

    /* A sealed value moved to another field does not open there. */
    char *nas = t ? strstr(t, "\nnas:") : NULL;
    char *p = nas ? strstr(nas, "password: \"enc:v1:") : NULL;  /* nas comes first */
    char *q = p ? strstr(p + 1, "password: \"enc:v1:") : NULL;  /* then ddns */
    if (p && q) {
        size_t lp = strcspn(p + 11, "\""), lq = strcspn(q + 11, "\"");
        if (lp == lq) {
            char tmpv[256];
            memcpy(tmpv, p + 11, lp);
            memmove(p + 11, q + 11, lq);
            memcpy(q + 11, tmpv, lp);
            write_file(path, t);
            memset(&e, 0, sizeof e);
            CHECK(config_load_file(path, &d, &e) == 0 && !d.nas[0].password[0] && !d.ddns.password[0] &&
                      !strcmp(d.smtp.password, "Mail-Pa55"), "swapped between fields: neither opens");
        } else {
            CHECK(0, "nas and ddns sealed to different lengths (%zu, %zu)", lp, lq);
        }
    }
    free(t);

    /* A version 1 file, its cameras as URLs with the passwords sealed in
     * them (as vigild wrote them then): read as fields, each password
     * opened under its old path and taken as written ('%' and all: older
     * vigil never escaped it), one login per camera (sub_url's differs:
     * the main's kept), an onvif_url on the camera's host as its fields. */
    {
        char s0[256], s1[256], s2[256], old[2048];
        CHECK(secret_seal("config:cameras[0].url", "Pa%41ss%", s0, sizeof s0) == SECRET_OK &&
                  secret_seal("config:cameras[0].sub_url", "Sub-Pa55", s1, sizeof s1) == SECRET_OK &&
                  secret_seal("config:cameras[1].url", "N:e!t$&'()*+,;=", s2, sizeof s2) == SECRET_OK,
              "sealed the old way");
        snprintf(old, sizeof old,
                 "version: 1\ncameras:\n"
                 "  - url: \"rtsp://admin:%s@10.0.0.2:8554/live?a=1\"\n"
                 "    sub_url: \"rtsp://admin:%s@10.0.0.2:8554/sub\"\n"
                 "    onvif_url: \"http://10.0.0.2:8899/onvif/device_service\"\n"
                 "    snapshot_url: \"http://10.0.0.2/cgi-bin/snap.cgi?ch=1\"\n"
                 "    name: Gate\n"
                 "  - url: \"netip://op:%s@10.0.0.3:34568/?ch=2&stream=extra\"\n"
                 "    sub_url: \"netip://op:x@10.0.0.9/?ch=2\"\n"
                 "    onvif_url: \"http://10.0.0.99/onvif/device_service\"\n"
                 "  - url: \"capture:3\"\n"
                 "  - url: \"\"\n"
                 "  - url: \"dahua://u:p@[fe80::1]/?ch=1\"\n"
                 "  - url: \"rtsp://10.0.0.6/my stream?x=a b\"\n"
                 "  - url: \"rtsp://u:p@ho'st/x\"\n"
                 "  - url: \"rtsp://10.0.0.7/s\"\n"
                 "    onvif_url: \"https://10.0.0.7/onvif/device_service\"\n"
                 "    snapshot_url: \"https://10.0.0.7:8443/snap.jpg\"\n",
                 s0, s1, s2);
        write_file(path, old);
        memset(&e, 0, sizeof e);
        CHECK(config_load_file(path, &d, &e) == 0 && d.n_cameras == 8, "version 1 read: %s", e.n ? e.e[0].msg : "");
        const cam_addr_t *a0 = &d.cameras[0].addr, *a1 = &d.cameras[1].addr;
        CHECK(!strcmp(cam_s(a0), "rtsp://admin:Pa%41ss%@10.0.0.2:8554/live?a=1") && !strcmp(a0->sub_path, "/sub") &&
                  a0->onvif_port == 8899 && !strcmp(a0->onvif_path, "/onvif/device_service") &&
                  !strcmp(a0->snapshot_path, "/cgi-bin/snap.cgi?ch=1") && !a0->snapshot_port &&
                  !strcmp(d.cameras[0].name, "Gate"),
              "camera 1: %s sub %s onvif %d%s snap %s", cam_s(a0), a0->sub_path, a0->onvif_port, a0->onvif_path,
              a0->snapshot_path);
        CHECK(!strcmp(cam_s(a1), "netip://op:N:e!t$&'()*+,;=@10.0.0.3:34568/?ch=2&stream=extra") &&
                  !a1->sub_path[0] && !a1->onvif_port && !a1->onvif_path[0],
              "camera 2: %s (its sub_url and onvif_url elsewhere: dropped)", cam_s(a1));
        CHECK(cam_is(&d.cameras[2].addr, "capture") && d.cameras[2].addr.channel == 3 &&
                  !d.cameras[3].addr.protocol[0] && !strcmp(d.cameras[4].addr.host, "fe80::1") &&
                  d.cameras[4].addr.channel == 1,
              "capture, an empty slot, an IPv6 host");
        CHECK(!strcmp(d.cameras[5].addr.path, "/my%20stream?x=a%20b") && d.cameras[5].enabled,
              "a space the RTSP client sent as it was: escaped (%s)", d.cameras[5].addr.path);
        CHECK(!d.cameras[6].enabled && cam_is(&d.cameras[6].addr, "rtsp") && !d.cameras[6].addr.host[0],
              "a host the fields refuse: kept, switched off");
        const cam_addr_t *a7 = &d.cameras[7].addr;
        CHECK(!a7->onvif_port && !a7->onvif_path[0] && !a7->snapshot_port && !a7->snapshot_path[0],
              "https endpoints, which vigil does not speak: dropped, not made plain http (onvif %d%s, snap %d%s)",
              a7->onvif_port, a7->onvif_path, a7->snapshot_port, a7->snapshot_path);
    }
    write_file(path, "cameras:\n  - url: \"rtsp://admin:Old-Pa55@10.0.0.2/stream\"\n"
                     "smtp:\n  server: mail.example.org\n  password: \"Old-Mail\"\n");
    CHECK(config_init(path) == 0, "old file loaded");
    config_get(&d);
    CHECK(!strcmp(cam_s(&d.cameras[0].addr), "rtsp://admin:Old-Pa55@10.0.0.2/stream") &&
              !strcmp(d.smtp.password, "Old-Mail"), "in force as they were");
    t = read_file(path);
    CHECK(t && !strstr(t, "Old-Pa55") && !strstr(t, "Old-Mail") && strstr(t, "\n    password: \"enc:v1:") &&
              strstr(t, "\nversion: 2\n") && !strstr(t, "\n  - url:"),
          "and the file rewritten, version 2, sealed:\n%s", t ? t : "");
    free(t);
    char *j = config_get_json(NULL, 1);
    CHECK(j && !strstr(j, "Old-") && !strstr(j, "enc:v1") && strstr(j, "\"password\":\t\"***\""),
          "the API shows neither the password nor its sealed form");
    free(j);

    char npath[160];
    snprintf(npath, sizeof npath, "%s/nas.yaml", dir);
    test_config_nas_upgrade(npath);

    /* Without the key (another board's file, the key deleted): the
     * passwords are unknown, the rest loads; nothing crashes. */
    secret_key_path(key, sizeof key);
    char moved[160];
    snprintf(moved, sizeof moved, "%s.away", key);
    CHECK(rename(key, moved) == 0, "key moved away");
    secret_set_key_path(key);
    memset(&e, 0, sizeof e);
    CHECK(config_load_file(path, &d, &e) == 0 && !strcmp(cam_s(&d.cameras[0].addr), "rtsp://admin@10.0.0.2/stream") &&
              !d.smtp.password[0] && !strcmp(d.smtp.server, "mail.example.org"),
          "no key: passwords unknown, the camera without one: %s", cam_s(&d.cameras[0].addr));
    CHECK(access(key, F_OK) < 0, "and no key made by reading");

    /* A save without the key keeps the values that did not open sealed as
     * they were: a later save of another setting must not empty them, and
     * the old key put back brings them back. A field set again is sealed
     * anew. */
    t = read_file(path);
    char cam[512] = "", mail[256] = "";
    const char *cs = t ? strstr(t, "\ncameras:") : NULL, *ms = t ? strstr(t, "\nsmtp:") : NULL;
    const char *cu = cs ? strstr(cs, "password: \"enc:v1:") : NULL, *mp = ms ? strstr(ms, "password: \"enc:v1:") : NULL;
    if (cu) snprintf(cam, sizeof cam, "%.*s", (int)strcspn(cu + 11, "\""), cu + 11);
    if (mp) snprintf(mail, sizeof mail, "%.*s", (int)strcspn(mp + 11, "\""), mp + 11);
    free(t);
    CHECK(cam[0] && mail[0], "sealed camera and mail passwords in the file");
    CHECK(config_init(path) == 0, "loaded without the key");
    memset(&e, 0, sizeof e);
    const char *smtp1 = "{\"server\": \"mail2.example.org\"}";
    CHECK(config_put_json("smtp", smtp1, strlen(smtp1), &e) == CONFIG_OK, "another setting saved: %s",
          e.n ? e.e[0].msg : "");
    t = read_file(path);
    CHECK(t && strstr(t, cam) && strstr(t, mail) && strstr(t, "mail2.example.org"),
          "the sealed values kept as they were:\n%s", t ? t : "");
    free(t);
    memset(&e, 0, sizeof e);
    const char *smtp2 = "{\"password\": \"New-Mail\"}";
    CHECK(config_put_json("smtp", smtp2, strlen(smtp2), &e) == CONFIG_OK, "the mail password set again: %s",
          e.n ? e.e[0].msg : "");
    t = read_file(path);
    CHECK(t && strstr(t, cam) && !strstr(t, mail) && !strstr(t, "New-Mail"),
          "that one sealed anew, the camera's still kept:\n%s", t ? t : "");
    free(t);
    unlink(key);
    rename(moved, key);
    secret_set_key_path(key);
    CHECK(config_init(path) == 0, "loaded with the old key back");
    config_get(&d);
    CHECK(!strcmp(cam_s(&d.cameras[0].addr), "rtsp://admin:Old-Pa55@10.0.0.2/stream"),
          "the camera's password back: %s", cam_s(&d.cameras[0].addr));
    fs_rm_rf(dir);
}

/* ---- snapshots: the camera's JPEG (snap_cam.h) and the kept files (snap_store.h) ---- */

static void test_snap_cam(void)
{
    size_t len;
    uint8_t *jpg = load("snapshot_640x360.jpg", &len);
    unsigned w = 0, h = 0;
    size_t n = len;
    CHECK(snap_jpeg_check(jpg, &n, &w, &h) == 0 && n == len && w == 640 && h == 360, "a JPEG: 640x360 (%ux%u)", w, h);
    /* NETIP's "\n\0" after it is cut off; a cut JPEG is not one */
    uint8_t *pad = malloc(len + 2);
    memcpy(pad, jpg, len);
    pad[len] = '\n';
    pad[len + 1] = 0;
    n = len + 2;
    CHECK(snap_jpeg_check(pad, &n, NULL, NULL) == 0 && n == len, "trailing \"\\n\\0\" cut off");
    n = len / 2;
    CHECK(snap_jpeg_check(jpg, &n, NULL, NULL) < 0, "half a JPEG is refused");
    /* a comment longer than it says, as a Dahua camera's */
    uint8_t *com = malloc(len + 12);
    memcpy(com, jpg, 2);
    memcpy(com + 2, "\xFF\xFE\x00\x04" "abcd\0\0\0", 12 - 1);
    com[12 + 1] = 0;
    memcpy(com + 14, jpg + 2, len - 2);
    n = len + 12;
    w = 0;
    CHECK(snap_jpeg_check(com, &n, &w, &h) == 0 && w == 640 && h == 360, "bytes between two markers passed over (%ux%u)", w, h);
    free(com);
    static const struct { const char *proto; int port, by; } ov[] = {
        { "rtsp", 0, 1 }, { "netip", 0, 0 }, { "netip", 80, 0 }, { "dahua", 80, 0 }, { "hikvision", 80, 0 },
        { "hls", 0, 0 },  { "hls", 80, 1 },  { "rtmp", 0, 0 },   { "capture", 0, 0 }, { "", 0, 0 },
    };
    for (size_t i = 0; i < sizeof ov / sizeof *ov; ++i) {
        cam_addr_t oa;
        memset(&oa, 0, sizeof oa);
        snprintf(oa.protocol, sizeof oa.protocol, "%s", ov[i].proto);
        oa.onvif_port = ov[i].port;
        CHECK(cam_by_onvif(&oa) == ov[i].by, "%s, ONVIF port %d: by ONVIF %d", ov[i].proto, ov[i].port, ov[i].by);
    }
    char su[128];
    dh_snapshot_url("10.0.0.5", 0, 2, su, sizeof su);
    CHECK(!strcmp(su, "http://10.0.0.5/cgi-bin/snapshot.cgi?channel=3"), "Dahua's picture: %s", su);
    dh_snapshot_url("fe80::1", 8000, 0, su, sizeof su);
    CHECK(!strcmp(su, "http://[fe80::1]:8000/cgi-bin/snapshot.cgi?channel=1"), "... %s", su);
    n = 4;
    CHECK(snap_jpeg_check((const uint8_t *)"{\"Re", &n, NULL, NULL) < 0, "JSON is not a JPEG");

    char body[128];
    CHECK(snap_netip_body(body, sizeof body, 0x1234ABCD, 2) == 0 &&
          !strcmp(body, "{\"Name\":\"OPSNAP\",\"OPSNAP\":{\"Channel\":2},\"SessionID\":\"0x1234ABCD\"}"),
          "OPSNAP request: %s", body);

    char err[160];
    /* one message */
    snap_netip_rx_t rx = { 0 };
    netip_hdr_t hd = { .msgid = SNAP_NETIP_RSP, .len = (uint32_t)len };
    CHECK(snap_netip_take(&rx, &hd, jpg, len, err, sizeof err) == 1 && rx.jpeg.len == len &&
          !memcmp(rx.jpeg.p, jpg, len), "NETIP: the JPEG in one message");
    snap_jpeg_free(&rx.jpeg);
    /* split, the header counting the messages */
    memset(&rx, 0, sizeof rx);
    int parts = (int)((len + 4095) / 4096), r = 0;
    for (int i = 0; i < parts; ++i) {
        size_t off = (size_t)i * 4096, l = len - off < 4096 ? len - off : 4096;
        netip_hdr_t hs = { .msgid = SNAP_NETIP_RSP, .total = (uint8_t)parts, .cur = (uint8_t)i, .len = (uint32_t)l };
        r = snap_netip_take(&rx, &hs, jpg + off, l, err, sizeof err);
        if (i < parts - 1 && r != 0) break;
    }
    CHECK(r == 1 && rx.jpeg.len == len && !memcmp(rx.jpeg.p, jpg, len), "NETIP: split over %d counted messages", parts);
    snap_jpeg_free(&rx.jpeg);
    /* split without a count: complete at its EOI */
    memset(&rx, 0, sizeof rx);
    netip_hdr_t h0 = { .msgid = SNAP_NETIP_RSP };
    int r1 = snap_netip_take(&rx, &h0, jpg, 5000, err, sizeof err);
    int r2 = snap_netip_take(&rx, &h0, jpg + 5000, len - 5000, err, sizeof err);
    CHECK(r1 == 0 && r2 == 1 && rx.jpeg.len == len, "NETIP: no count, complete at the end of the JPEG (%d %d)", r1, r2);
    snap_jpeg_free(&rx.jpeg);
    /* framed as a 0x1FE media frame */
    memset(&rx, 0, sizeof rx);
    uint8_t *fr = malloc(len + 16);
    memset(fr, 0, 16);
    fr[2] = 1;
    fr[3] = 0xFE;
    fr[12] = (uint8_t)len;
    fr[13] = (uint8_t)(len >> 8);
    fr[14] = (uint8_t)(len >> 16);
    memcpy(fr + 16, jpg, len);
    r1 = snap_netip_take(&rx, &h0, fr, 8000, err, sizeof err);
    r2 = snap_netip_take(&rx, &h0, fr + 8000, len + 16 - 8000, err, sizeof err);
    CHECK(r1 == 0 && r2 == 1 && rx.jpeg.len == len && !memcmp(rx.jpeg.p, jpg, len), "NETIP: a 0x1FE frame");
    snap_jpeg_free(&rx.jpeg);
    free(fr);
    /* refused, and garbage */
    memset(&rx, 0, sizeof rx);
    const char *no = "{\"Name\":\"OPSNAP\",\"Ret\":103}\n";
    CHECK(snap_netip_take(&rx, &h0, (const uint8_t *)no, strlen(no) + 1, err, sizeof err) < 0 && strstr(err, "Ret 103"),
          "NETIP: a refusal says its Ret: %s", err);
    snap_jpeg_free(&rx.jpeg);
    memset(&rx, 0, sizeof rx);
    const char *ok = "{\"Name\":\"OPSNAP\",\"Ret\":100}\n";
    CHECK(snap_netip_take(&rx, &h0, (const uint8_t *)ok, strlen(ok) + 1, err, sizeof err) == 0 &&
          snap_netip_take(&rx, &hd, jpg, len, err, sizeof err) == 1, "NETIP: Ret 100, then the JPEG");
    snap_jpeg_free(&rx.jpeg);
    memset(&rx, 0, sizeof rx);
    CHECK(snap_netip_take(&rx, &h0, (const uint8_t *)"\x00\x00\x01\xFDxxxxxxxxxxxx", 16, err, sizeof err) < 0,
          "NETIP: a P-frame is not a snapshot");
    snap_jpeg_free(&rx.jpeg);
    free(pad);
    free(jpg);

    /* RFC 2617's example, 3.5 */
    char a[512];
    CHECK(snap_digest("Digest realm=\"testrealm@host.com\", qop=\"auth,auth-int\", "
                      "nonce=\"dcd98b7102dd2f0e8b11d0f600bfb0c093\", opaque=\"5ccc069c403ebaf9f0171e9517f40e41\"",
                      "Mufasa", "Circle Of Life", "GET", "/dir/index.html", "0a4f113b", a, sizeof a) == 0 &&
          strstr(a, "response=\"6629fae49393a05397450978507c4ef1\"") && strstr(a, "qop=auth, nc=00000001") &&
          strstr(a, "opaque=\"5ccc069c403ebaf9f0171e9517f40e41\""), "Digest: RFC 2617's example: %s", a);
    CHECK(snap_digest("Digest realm=\"r\", nonce=\"n\"", "u", "p", "GET", "/x", "c", a, sizeof a) == 0 &&
          !strstr(a, "qop") && !strstr(a, "cnonce"), "Digest without qop (RFC 2069): %s", a);
    CHECK(snap_digest("Digest realm=\"r\", nonce=\"n\", qop=\"auth-int\"", "u", "p", "GET", "/x", "c", a, sizeof a) < 0,
          "Digest: auth-int alone is not answered");
    CHECK(snap_digest("Basic realm=\"r\"", "u", "p", "GET", "/x", "c", a, sizeof a) < 0, "Basic is not Digest");

    char u[64], pw[64], host[64];
    CHECK(snap_url_creds("rtsp://admin:pa:ss@10.0.0.2:554/x", u, sizeof u, pw, sizeof pw, host, sizeof host) == 0 &&
          !strcmp(u, "admin") && !strcmp(pw, "pa:ss") && !strcmp(host, "10.0.0.2"), "URL credentials: %s %s %s", u, pw,
          host);
    CHECK(snap_url_creds("capture:1", u, sizeof u, pw, sizeof pw, host, sizeof host) < 0, "capture: no host");
}

static void test_snap_store(void)
{
    char name[SNAP_NAME_MAX];
    struct tm tm = { .tm_year = 126, .tm_mon = 10, .tm_mday = 28, .tm_hour = 10, .tm_min = 15, .tm_sec = 0,
                     .tm_isdst = -1 };
    time_t t = mktime(&tm);
    CHECK(snap_name(name, sizeof name, 3, t, 42, "motion") == 0 && !strcmp(name, "ch03_20261128-101500-042_motion.jpg"),
          "name: %s", name);
    CHECK(snap_name(name, sizeof name, 3, t, 0, "a/b..c") == 0 && !strcmp(name, "ch03_20261128-101500-000_a_b__c.jpg"),
          "a kind's other characters become _: %s", name);
    snap_file_t f;
    CHECK(snap_name_parse("ch03_20261128-101500-042_motion.jpg", &f) == 0 && f.ch == 3 && f.time == t && f.ms == 42 &&
          !strcmp(f.kind, "motion"), "parsed back");
    static const char *const bad[] = { "../ch03_20261128-101500-042_motion.jpg", "ch03_20261128-101500-042_.jpg",
                                       "ch03_20261128-101500-042_mo/tion.jpg", "ch3_20261128-101500-042_motion.jpg",
                                       "ch03_20261128-101500-042_motion.png", "x", ".ch03_20261128-101500-042_m.jpg.tmp" };
    int all = 1;
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i) all &= snap_name_parse(bad[i], &f) < 0;
    CHECK(all, "names that are not ours are refused");

    char why[200], dir[256];
    CHECK(snap_dir("", "", 1, dir, sizeof dir, why, sizeof why) < 0, "no record.path, no snapshot.path: nowhere (%s)",
          why);
    CHECK(snap_dir("/proc/vigil-snap", "", 1, dir, sizeof dir, why, sizeof why) < 0, "not onto /proc: %s", why);
    /* On the disk the build is on (if it is one): next to the recordings */
    char cwd[200], rec[240];
    if (!getcwd(cwd, sizeof cwd)) return;
    snprintf(rec, sizeof rec, "%s/snapt/rec", cwd);
    char w2[160];
    if (rec_place_check(cwd, 1, NULL, w2, sizeof w2) != REC_PLACE_OK) {
        printf("skip   snap_store on disk: %s is not on one (%s)\n", cwd, w2);
        return;
    }
    char want[260];
    snprintf(want, sizeof want, "%s/snapt/snapshots", cwd);
    CHECK(snap_dir("", rec, 1, dir, sizeof dir, why, sizeof why) == 0 && !strcmp(dir, want),
          "next to record.path: %s", dir);
    fs_rm_rf("snapt");
    char err[160];
    CHECK(snap_save(dir, "ch01_20200101-000000-000_manual.jpg", "0123456789", 10, err, sizeof err) == 0 &&
          snap_save(dir, "ch02_20200101-000001-000_motion.jpg", "0123456789", 10, err, sizeof err) == 0 &&
          snap_save(dir, "ch01_20200101-000002-000_manual.jpg", "0123456789", 10, err, sizeof err) == 0,
          "three saved: %s", err);
    CHECK(snap_save(dir, "../x.jpg", "x", 1, err, sizeof err) < 0, "not under another name");
    snap_file_t l[4];
    uint64_t total;
    int n = snap_list(dir, l, 4, &total);
    CHECK(n == 3 && total == 30 && l[0].ch == 1 && l[0].time > l[1].time && l[1].ch == 2, "listed newest first");
    CHECK(snap_trim(dir, 25) == 1 && snap_list(dir, l, 4, &total) == 2 && total == 20 &&
          !strcmp(l[1].name, "ch02_20200101-000001-000_motion.jpg"), "trimmed: the oldest went");
    CHECK(snap_delete(dir, "ch02_20200101-000001-000_motion.jpg") == 0 && snap_list(dir, NULL, 0, NULL) == 1,
          "deleted");
    CHECK(snap_delete(dir, "../../vigil.yaml") < 0, "delete refuses other names");
    fs_rm_rf("snapt");
}

/* A configuration export's pieces: a key of one's own (PBKDF2, RFC 6070's
 * style vector for SHA-256), values sealed with it that the board's key
 * does not open, and the ustar archive they travel in. */
static void test_export_pieces(void)
{
    unsigned char key[SECRET_KEY_LEN], other[SECRET_KEY_LEN];
    /* PBKDF2-HMAC-SHA256("password", "salt", 1, 32) */
    static const unsigned char want[8] = { 0x12, 0x0f, 0xb6, 0xcf, 0xfc, 0xf8, 0xb3, 0x2c };
    CHECK(secret_derive("password", (const unsigned char *)"salt", 4, 1, key) == 0 && !memcmp(key, want, 8),
          "PBKDF2-HMAC-SHA256 as RFC 7914 has it");
    secret_derive("password", (const unsigned char *)"salt", 4, 2, other);
    char sealed[256], out[128];
    CHECK(secret_seal_with(key, "config:smtp.password", "m@il pw", sealed, sizeof sealed) == SECRET_OK &&
              !strncmp(sealed, SECRET_EXPORT_PREFIX, 7) && secret_is_export_sealed(sealed) && !secret_is_sealed(sealed),
          "sealed for an export: enc:p1:");
    CHECK(secret_open_with(key, "config:smtp.password", sealed, out, sizeof out) == SECRET_OK &&
              !strcmp(out, "m@il pw"), "opens with its key");
    CHECK(secret_open_with(other, "config:smtp.password", sealed, out, sizeof out) == SECRET_EAUTH && !out[0],
          "not with another");
    CHECK(secret_open_with(key, "config:ddns.password", sealed, out, sizeof out) == SECRET_EAUTH,
          "nor for another field");
    CHECK(secret_open("config:smtp.password", sealed, out, sizeof out) == SECRET_EFORMAT,
          "the board's own cipher does not take it");
    sealed[12] ^= 1;
    CHECK(secret_open_with(key, "config:smtp.password", sealed, out, sizeof out) != SECRET_OK, "changed: refused");

    tar_out_t t = { 0 };
    CHECK(tar_add(&t, "manifest.json", "{}", 2, 1700000000) == 0 && tar_add(&t, "a.yaml", "x: 1\n", 5, 0) == 0 &&
              tar_add(&t, "empty", "", 0, 0) == 0 && tar_add(&t, "../evil", "", 0, 0) < 0 &&
              tar_add(&t, "dir/file", "", 0, 0) < 0 && tar_finish(&t) == 0 && t.len == 512 * 7,
          "a tar of three files (%zu bytes)", t.len);
    tar_file_t f[TAR_FILES_MAX];
    char err[160];
    int n = tar_read(t.data, t.len, f, TAR_FILES_MAX, err, sizeof err);
    const tar_file_t *a = tar_find(f, n, "a.yaml");
    CHECK(n == 3 && a && a->len == 5 && !memcmp(a->data, "x: 1\n", 5) && tar_find(f, n, "empty")->len == 0,
          "read back: %d (%s)", n, n < 0 ? err : "");
    CHECK(tar_read(t.data, 1000, f, TAR_FILES_MAX, err, sizeof err) < 0, "cut short: %s", err);
    t.data[1024 + 5] ^= 1;              /* a.yaml's name: its header's checksum fails */
    CHECK(tar_read(t.data, t.len, f, TAR_FILES_MAX, err, sizeof err) < 0 && strstr(err, "checksum"),
          "a bad header: %s", err);
    t.data[1024 + 5] ^= 1;
    t.data[512 * 2 + 156] = '2';        /* a.yaml as a symlink, checksum made right */
    memset(t.data + 512 * 2 + 148, ' ', 8);
    unsigned sum = 0;
    for (int i = 0; i < 512; ++i) sum += (unsigned char)t.data[512 * 2 + i];
    snprintf(t.data + 512 * 2 + 148, 8, "%06o", sum);
    CHECK(tar_read(t.data, t.len, f, TAR_FILES_MAX, err, sizeof err) < 0 && strstr(err, "plain files"),
          "only plain files: %s", err);
    CHECK(tar_read("hello", 5, f, TAR_FILES_MAX, err, sizeof err) < 0, "not a tar");
    tar_out_free(&t);
}

/* ---- random numbers before the kernel's pool is ready (vg_random.c) ---------------- */

static atomic_int g_pool_ready, g_pool_calls, g_pool_short;

/* getrandom(2) of a kernel just after power-on: EAGAIN until
 * g_pool_ready; a blocking call waits for it. g_pool_short: a byte at a
 * time, as getrandom may on a signal. */
static long pool_stub(void *buf, size_t n, int nonblock)
{
    atomic_fetch_add(&g_pool_calls, 1);
    while (!atomic_load(&g_pool_ready)) {
        if (nonblock) {
            errno = EAGAIN;
            return -1;
        }
        usleep(5000);
    }
    if (atomic_load(&g_pool_short) && n > 1) n = 1;
    static unsigned char v = 1;
    for (size_t i = 0; i < n; ++i) ((unsigned char *)buf)[i] = v++;
    return (long)n;
}

static void *pool_ready_later(void *arg)
{
    usleep((useconds_t)(intptr_t)arg * 1000);
    atomic_store(&g_pool_ready, 1);
    return NULL;
}

static long ms_since(const struct timeval *t0)
{
    struct timeval t;
    gettimeofday(&t, NULL);
    return (t.tv_sec - t0->tv_sec) * 1000 + (t.tv_usec - t0->tv_usec) / 1000;
}

static void test_random_pool(const char *keydir)
{
    unsigned char a[32], b[32], z[32] = { 0 };
    /* The kernel's own, here long initialised. */
    CHECK(vg_random(a, sizeof a, VG_RAND_STRONG) == 0 && vg_random(b, sizeof b, VG_RAND_STRONG) == 0 &&
              memcmp(a, b, sizeof a) && memcmp(a, z, sizeof a) && vg_random_ready(),
          "strong bytes from the kernel");

    atomic_store(&g_pool_ready, 0);
    atomic_store(&g_pool_calls, 0);
    vg_random_set_source(pool_stub);
    errno = 0;
    CHECK(vg_random(a, sizeof a, VG_RAND_STRONG) < 0 && errno == EAGAIN && !vg_random_ready(),
          "not ready: strong refuses (EAGAIN), never blocks");
    int calls = atomic_load(&g_pool_calls);
    CHECK(vg_random(a, sizeof a, VG_RAND_WEAK) == 0 && vg_random(b, sizeof b, VG_RAND_WEAK) == 0 &&
              memcmp(a, b, sizeof a) && atomic_load(&g_pool_calls) == calls + 2,
          "not ready: weak still gives bytes, different each time, the kernel asked first");
    struct timeval t0;
    gettimeofday(&t0, NULL);
    errno = 0;
    CHECK(vg_random_wait(a, sizeof a, 150) < 0 && errno == EAGAIN && ms_since(&t0) >= 140,
          "a wait that runs out: EAGAIN after it (%ld ms)", ms_since(&t0));
    pthread_t th;
    pthread_create(&th, NULL, pool_ready_later, (void *)(intptr_t)100);
    gettimeofday(&t0, NULL);
    CHECK(vg_random_wait(a, sizeof a, 3000) == 0 && ms_since(&t0) < 2000 && vg_random_ready(),
          "a wait that sees the pool ready: the bytes (%ld ms)", ms_since(&t0));
    pthread_join(th, NULL);
    atomic_store(&g_pool_short, 1);
    memset(a, 0, sizeof a);
    CHECK(vg_random(a, sizeof a, VG_RAND_STRONG) == 0 && a[0] && a[31], "short reads: all of it filled");
    atomic_store(&g_pool_short, 0);

    /* The passwords' key: made at the first sealing, and not from a pool
     * that is not ready. */
    char key[160], old[160], sealed[200], out[64];
    secret_key_path(old, sizeof old);
    snprintf(key, sizeof key, "%s/lazy.key", keydir);
    secret_set_key_path(key);
    atomic_store(&g_pool_ready, 0);
    vg_random_set_source(pool_stub);
    gettimeofday(&t0, NULL);
    secret_rc_t rc = secret_seal("t:a", "pw", sealed, sizeof sealed);
    CHECK(rc == SECRET_ENORAND && access(key, F_OK) != 0 && !sealed[0] && ms_since(&t0) >= SECRET_RAND_WAIT_MS - 100,
          "not ready: no key made, nothing sealed, after waiting a moment (%d, %ld ms)", rc, ms_since(&t0));
    CHECK(strstr(secret_strerror(SECRET_ENORAND), "try again"), "and the reason says to try again");
    pthread_create(&th, NULL, pool_ready_later, (void *)(intptr_t)200);
    rc = secret_seal("t:a", "pw", sealed, sizeof sealed);
    CHECK(rc == SECRET_OK && access(key, F_OK) == 0 && secret_open("t:a", sealed, out, sizeof out) == SECRET_OK &&
              !strcmp(out, "pw"),
          "ready in that moment: the key made, the password sealed (%d)", rc);
    pthread_join(th, NULL);
    /* With the key there, a seal still needs a nonce. */
    atomic_store(&g_pool_ready, 0);
    vg_random_set_source(pool_stub);
    pthread_create(&th, NULL, pool_ready_later, (void *)(intptr_t)100);
    CHECK(secret_seal("t:a", "pw", sealed, sizeof sealed) == SECRET_OK, "a nonce waited for as well");
    pthread_join(th, NULL);

    /* Passwords in the clear at start-up, the pool not ready: the start
     * does not wait; they are sealed once it is. */
    char cfg[160];
    snprintf(cfg, sizeof cfg, "%s/early.yaml", keydir);
    write_file(cfg, "cameras:\n  - url: \"rtsp://admin:Early-Pa55@10.0.0.2/stream\"\n");
    atomic_store(&g_pool_ready, 0);
    vg_random_set_source(pool_stub);
    gettimeofday(&t0, NULL);
    CHECK(config_init(cfg) == 0 && ms_since(&t0) < 1000, "start-up does not wait (%ld ms)", ms_since(&t0));
    char *t = read_file(cfg);
    CHECK(t && strstr(t, "Early-Pa55"), "still in the clear while the pool is not ready");
    free(t);
    atomic_store(&g_pool_ready, 1);
    int sealed_now = 0;
    for (int i = 0; i < 200 && !sealed_now; ++i) {
        usleep(10000);
        t = read_file(cfg);
        sealed_now = t && !strstr(t, "Early-Pa55") && strstr(t, "password: \"enc:v1:");
        free(t);
    }
    CHECK(sealed_now, "sealed once it is ready");
    vigil_config_t d;
    config_get(&d);
    CHECK(!strcmp(cam_s(&d.cameras[0].addr), "rtsp://admin:Early-Pa55@10.0.0.2/stream"), "in force all along");

    vg_random_set_source(NULL);
    secret_set_key_path(old);
}

/* Channels -> Diag: the round trips' window and what it comes to. */
static void test_link_stats(void)
{
    link_ring_t r;
    link_sum_t s;
    link_ring_init(&r);
    link_ring_sum(&r, &s);
    CHECK(s.sent == 0 && s.min_us == -1 && s.avg_us == -1 && s.max_us == -1 && s.jitter_us == -1 &&
          s.loss_permille == 0, "nothing sent: nothing to say");
    link_ring_add(&r, -1);
    link_ring_sum(&r, &s);
    CHECK(s.sent == 1 && s.lost == 1 && s.min_us == -1 && s.loss_permille == 1000, "one lost: 100 %%");
    /* 1000, lost, 3000, 2000: min 1000, avg 2000, max 3000; jitter over
     * the answers in order, the lost one skipped: (2000 + 1000) / 2. */
    link_ring_init(&r);
    link_ring_add(&r, 1000);
    link_ring_add(&r, -1);
    link_ring_add(&r, 3000);
    link_ring_add(&r, 2000);
    link_ring_sum(&r, &s);
    CHECK(s.sent == 4 && s.lost == 1 && s.min_us == 1000 && s.avg_us == 2000 && s.max_us == 3000 &&
          s.jitter_us == 1500 && s.loss_permille == 250,
          "min/avg/max/jitter/loss: %d %d %d %d %d", s.min_us, s.avg_us, s.max_us, s.jitter_us, s.loss_permille);
    /* One answer: no jitter yet. Rounding: 1/3 lost is 333 per mille. */
    link_ring_init(&r);
    link_ring_add(&r, 500);
    link_ring_add(&r, -1);
    link_ring_add(&r, -1);
    link_ring_sum(&r, &s);
    CHECK(s.jitter_us == -1 && s.avg_us == 500 && s.loss_permille == 667, "one answer of three (%d)",
          s.loss_permille);
    /* The window: the last LINK_HIST probes; the oldest goes. */
    link_ring_init(&r);
    for (int i = 0; i < LINK_HIST; ++i) link_ring_add(&r, i < 10 ? -1 : 10000);
    link_ring_sum(&r, &s);
    CHECK(s.sent == LINK_HIST && s.lost == 10 && s.jitter_us == 0, "a full window, 10 lost");
    for (int i = 0; i < 10; ++i) link_ring_add(&r, 20000);
    link_ring_sum(&r, &s);
    CHECK(s.sent == LINK_HIST && s.lost == 0 && s.min_us == 10000 && s.max_us == 20000 &&
          s.avg_us == (110 * 10000 + 10 * 20000) / LINK_HIST && s.jitter_us == (10000 + LINK_HIST / 2) / (LINK_HIST - 1),
          "the losses slid out of it: avg %d jitter %d", s.avg_us, s.jitter_us);
    int32_t v[LINK_HIST];
    int n = link_ring_get(&r, v, LINK_HIST);
    CHECK(n == LINK_HIST && v[0] == 10000 && v[LINK_HIST - 1] == 20000, "oldest first");
    n = link_ring_get(&r, v, 3);
    CHECK(n == 3 && v[0] == 20000 && v[2] == 20000, "the newest three");
}

/* ---- the scheduled reboot's clock (autoreboot.h) and the threads' heartbeats (health.h) ---- */

static void tz(const char *posix)
{
    setenv("TZ", posix, 1);
    tzset();
}

static time_t utc(int y, int mon, int d, int h, int mi)
{
    struct tm t = { .tm_year = y - 1900, .tm_mon = mon - 1, .tm_mday = d, .tm_hour = h, .tm_min = mi };
    return timegm(&t);
}

static void test_autoreboot(void)
{
    char *saved = getenv("TZ") ? strdup(getenv("TZ")) : NULL;
    int h, m;
    ar_plan_t p;
    CHECK(ar_parse_hhmm("03:00", &h, &m) == 0 && h == 3 && m == 0, "03:00");
    CHECK(ar_parse_hhmm("23:59", &h, &m) == 0 && h == 23 && m == 59, "23:59");
    CHECK(ar_parse_hhmm("24:00", &h, &m) < 0 && ar_parse_hhmm("3:00", &h, &m) < 0 &&
          ar_parse_hhmm("03:60", &h, &m) < 0 && ar_parse_hhmm("03-00", &h, &m) < 0 && ar_parse_hhmm("", &h, &m) < 0,
          "bad times refused");
    CHECK(ar_plan_parse("off", "sun", "03:00", &p) == 0 && p.mode == AR_OFF, "off");
    CHECK(ar_plan_parse("weekly", "sun", "04:30", &p) == 0 && p.mode == AR_WEEKLY && p.wday == 0 && p.hour == 4 &&
          p.min == 30, "weekly sun 04:30");
    CHECK(ar_plan_parse("weekly", "xyz", "04:30", &p) < 0 && p.mode == AR_OFF, "a bad day: off");
    CHECK(ar_plan_parse("hourly", "sun", "04:30", &p) < 0, "a bad schedule");

    /* UTC, daily 03:00: the instant, and what ar_check says around it. */
    tz("UTC0");
    ar_plan_parse("daily", "sun", "03:00", &p);
    time_t T = utc(2026, 11, 30, 3, 0), boot = utc(2026, 1, 1, 0, 0);
    CHECK(ar_instant(&p, 2026, 11, 30) == T, "UTC 03:00");
    CHECK(ar_next(&p, T - 1) == T && ar_next(&p, T) == T + 86400, "the next one");
    ar_state_t st = { 0 };
    time_t at;
    CHECK(ar_check(&p, &st, T - 30, boot, NULL, &at) == AR_WAIT && !st.done, "not yet (yesterday's is past)");
    CHECK(ar_check(&p, &st, T + 5, boot, NULL, &at) == AR_GO && at == T, "due: go");
    CHECK(ar_check(&p, &st, T + 6, boot, NULL, &at) == AR_WAIT, "not twice for one instant");
    /* Back within the minute (the reboot took 20 s): the boot time says
     * it was done, without any state. */
    memset(&st, 0, sizeof st);
    CHECK(ar_check(&p, &st, T + 50, T + 20, NULL, &at) == AR_WAIT && st.done == T,
          "booted after it: done, not again in the same minute");
    /* A board just up (its clock maybe still a guess): not on the schedule. */
    memset(&st, 0, sizeof st);
    CHECK(ar_check(&p, &st, T + 5, T - 60, NULL, &at) == AR_WAIT, "up for a minute only: not rebooted");
    /* vigild was not running at T: skipped, not caught up. */
    memset(&st, 0, sizeof st);
    CHECK(ar_check(&p, &st, T + 120, boot, NULL, &at) == AR_MISSED && ar_check(&p, &st, T + 121, boot, NULL, &at) ==
          AR_WAIT, "missed: skipped once");
    memset(&st, 0, sizeof st);
    CHECK(ar_check(&p, &st, T + 5 * 3600, boot, NULL, &at) == AR_WAIT && st.done == T,
          "vigild started hours later: past, not said");
    /* A clock not set yet. */
    memset(&st, 0, sizeof st);
    CHECK(ar_check(&p, &st, 3 * 3600 + 5, 0, NULL, &at) == AR_WAIT, "1970: never");

    /* Busy: held, then gone as soon as it is not; or given up. */
    memset(&st, 0, sizeof st);
    CHECK(ar_check(&p, &st, T + 2, boot, "a firmware upgrade is under way", &at) == AR_HOLD && st.held == T, "held");
    CHECK(ar_check(&p, &st, T + 600, boot, "a firmware upgrade is under way", &at) == AR_WAIT, "still held");
    CHECK(ar_check(&p, &st, T + 601, boot, NULL, &at) == AR_GO && at == T && !st.held, "the upgrade over: go");
    CHECK(ar_check(&p, &st, T + 700, boot, NULL, &at) == AR_WAIT, "once");
    memset(&st, 0, sizeof st);
    ar_check(&p, &st, T + 2, boot, "a surface scan is under way", &at);
    CHECK(ar_check(&p, &st, T + AR_HOLD_MAX, boot, "a surface scan is under way", &at) == AR_GIVE_UP && !st.held &&
          st.done == T, "busy for too long: given up");
    CHECK(ar_check(&p, &st, T + AR_HOLD_MAX + 5, boot, NULL, &at) == AR_WAIT, "and not done later");
    /* Held across midnight: yesterday's instant still goes. */
    ar_plan_parse("daily", "sun", "23:50", &p);
    time_t T2 = utc(2026, 11, 30, 23, 50);
    memset(&st, 0, sizeof st);
    CHECK(ar_check(&p, &st, T2 + 10, boot, "a disk change (format of sda1) is under way", &at) == AR_HOLD, "held at 23:50");
    CHECK(ar_check(&p, &st, utc(2026, 12, 1, 0, 30), boot, NULL, &at) == AR_GO && at == T2, "goes at 00:30 the next day");
    /* The plan changed while held: the held instant is forgotten. */
    memset(&st, 0, sizeof st);
    ar_check(&p, &st, T2 + 10, boot, "busy", &at);
    ar_plan_parse("off", "", "", &p);
    CHECK(ar_check(&p, &st, T2 + 20, boot, NULL, &at) == AR_WAIT && !st.held, "turned off while held");

    /* Weekly, Sunday 04:00, New York: the next one from a Wednesday. */
    tz("EST5EDT,M3.2.0,M11.1.0");
    ar_plan_parse("weekly", "sun", "04:00", &p);
    CHECK(ar_next(&p, utc(2026, 12, 2, 12, 0)) == utc(2026, 12, 6, 9, 0), "Sun 2026-12-06 04:00 EST is 09:00 UTC");
    CHECK(ar_instant(&p, 2026, 12, 7) == 0, "not on a Monday");
    CHECK(ar_instant(&p, 2026, 7, 5) == utc(2026, 7, 5, 8, 0), "in summer: 04:00 EDT is 08:00 UTC");
    ar_plan_parse("weekly", "sat", "04:00", &p);
    CHECK(ar_next(&p, utc(2026, 12, 2, 12, 0)) == utc(2026, 12, 5, 9, 0), "Saturday's");

    /* Kathmandu, +05:45: local time is what counts. */
    tz("<+0545>-5:45");
    ar_plan_parse("daily", "sun", "03:00", &p);
    CHECK(ar_instant(&p, 2026, 11, 30) == utc(2026, 11, 29, 21, 15), "03:00 in Kathmandu is 21:15 UTC the day before");

    /* Central Europe: the night the clocks go forward (2026-03-29, 02:00
     * -> 03:00) has no 02:30, the reboot is at 03:00 CEST; the night they
     * go back (2026-10-25, 03:00 -> 02:00) has two, the first is taken
     * and the second is not acted on. */
    tz("CET-1CEST,M3.5.0,M10.5.0/3");
    ar_plan_parse("daily", "sun", "02:30", &p);
    CHECK(ar_instant(&p, 2026, 3, 28) == utc(2026, 3, 28, 1, 30), "an ordinary night: 02:30 CET");
    CHECK(ar_instant(&p, 2026, 3, 29) == utc(2026, 3, 29, 1, 0), "spring forward: no 02:30, the end of the gap (03:00 CEST)");
    CHECK(ar_instant(&p, 2026, 10, 25) == utc(2026, 10, 25, 0, 30), "fall back: the first 02:30 (CEST)");
    T = utc(2026, 10, 25, 0, 30);
    memset(&st, 0, sizeof st);
    CHECK(ar_check(&p, &st, T + 3, boot, NULL, &at) == AR_GO, "the first 02:30: go");
    CHECK(ar_check(&p, &st, T + 3600 + 3, boot, NULL, &at) == AR_WAIT, "the second 02:30 (CET): not again");
    memset(&st, 0, sizeof st);
    CHECK(ar_check(&p, &st, T + 3600 + 3, T + 40, NULL, &at) == AR_WAIT,
          "the second 02:30 after the reboot (no state): the boot time says done");
    ar_plan_parse("daily", "sun", "02:00", &p);
    CHECK(ar_instant(&p, 2026, 3, 29) == utc(2026, 3, 29, 1, 0), "02:00 on the spring night: 03:00 CEST");
    ar_plan_parse("daily", "sun", "03:00", &p);
    CHECK(ar_instant(&p, 2026, 3, 29) == utc(2026, 3, 29, 1, 0), "03:00 on the spring night is the same instant");
    /* Spring forward in ar_check: 02:30 is due at 03:00 CEST. */
    ar_plan_parse("daily", "sun", "02:30", &p);
    memset(&st, 0, sizeof st);
    CHECK(ar_check(&p, &st, utc(2026, 3, 29, 0, 59), boot, NULL, &at) == AR_WAIT &&
          ar_check(&p, &st, utc(2026, 3, 29, 1, 0) + 1, boot, NULL, &at) == AR_GO, "due at the jump");

    /* Lord Howe: half-hour summer time (02:00 -> 02:30 on 2026-10-04). */
    tz("<+1030>-10:30<+11>-11,M10.1.0,M4.1.0");
    ar_plan_parse("daily", "sun", "02:15", &p);
    CHECK(ar_instant(&p, 2026, 10, 4) == utc(2026, 10, 3, 15, 30), "02:15 skipped: 02:30 (+11)");
    CHECK(ar_instant(&p, 2026, 10, 3) == utc(2026, 10, 2, 15, 45), "the day before: 02:15 (+10:30)");

    if (saved) {
        setenv("TZ", saved, 1);
        free(saved);
    } else {
        unsetenv("TZ");
    }
    tzset();
}

static void test_health(void)
{
    int n0 = health_count();
    int a = health_add("ui", 60), b = health_add("CAM1 main", 10000);
    CHECK(a >= 0 && b >= 0 && health_count() == n0 + 2, "two slots");
    char who[HEALTH_NAME];
    unsigned long ms;
    CHECK(health_check(who, sizeof who, &ms) == 0 && !who[0], "none stalled");
    usleep(120 * 1000);
    CHECK(health_check(who, sizeof who, &ms) == 1 && !strcmp(who, "ui") && ms >= 100, "ui stalled: %s %lu", who, ms);
    health_beat(a);
    CHECK(health_check(who, sizeof who, &ms) == 0, "it beat: none");
    health_del(a);
    usleep(120 * 1000);
    CHECK(health_check(who, sizeof who, &ms) == 0 && health_count() == n0 + 1, "a slot gone is not checked");
    health_beat(-1);
    health_del(-1);
    health_del(b);
    CHECK(health_count() == n0, "all gone");
}

/* ---- analog.c's worker, on a fake chip whose coax sends wait for the test ---- */

static struct {
    pthread_mutex_t lock;
    pthread_cond_t  cond;
    int             sends, allowed;                 /* send k (1-based) returns once allowed >= k */
    int             pic[ANALOG_INPUTS][HAL_PICS], pics;
    char            proto[ANALOG_INPUTS][8];
    int             sig[ANALOG_INPUTS], sigs, sig_before_pic;
    int             sig_fail;                       /* the next sig_set calls failing on the chip */
} g_an = { .lock = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER };

static unsigned an_caps(int in) { (void)in; return HAL_ANALOG_COAX | HAL_ANALOG_PICTURE; }
static unsigned an_cmds(int in) { (void)in; return 1u << 1 | 1u << 3; }      /* menu, up */

static int an_send(int in, int cmd)
{
    (void)in, (void)cmd;
    pthread_mutex_lock(&g_an.lock);
    int k = ++g_an.sends;
    pthread_cond_broadcast(&g_an.cond);
    while (g_an.allowed < k) pthread_cond_wait(&g_an.cond, &g_an.lock);
    pthread_mutex_unlock(&g_an.lock);
    return 0;
}

static int an_protocol(int in, const char *p, char *now, unsigned cap)
{
    pthread_mutex_lock(&g_an.lock);
    if (p) snprintf(g_an.proto[in], sizeof g_an.proto[in], "%s", p);
    if (now) snprintf(now, cap, "%s", g_an.proto[in][0] ? g_an.proto[in] : "pelco");
    pthread_mutex_unlock(&g_an.lock);
    return 0;
}

static unsigned an_sig_caps(int in) { (void)in; return 1u << HAL_SIG_AHD | 1u << HAL_SIG_CVI; }
static int an_sig_now(int in)
{
    pthread_mutex_lock(&g_an.lock);
    int s = g_an.sig[in] ? g_an.sig[in] : HAL_SIG_AHD;
    pthread_mutex_unlock(&g_an.lock);
    return s;
}

static int an_sig_set(int in, int sig)
{
    pthread_mutex_lock(&g_an.lock);
    ++g_an.sigs;
    if (g_an.sig_fail > 0) {
        --g_an.sig_fail;
        pthread_mutex_unlock(&g_an.lock);
        return -2;
    }
    g_an.sig[in] = sig;
    if (g_an.sigs == 1 && !g_an.pics) g_an.sig_before_pic = 1;
    pthread_mutex_unlock(&g_an.lock);
    return 0;
}

static int an_pic(int in, int w, int v)
{
    pthread_mutex_lock(&g_an.lock);
    g_an.pic[in][w] = v;
    ++g_an.pics;
    pthread_mutex_unlock(&g_an.lock);
    return 0;
}

/* Until the fake has seen `n` sends (the worker inside the n-th), 2 s at most. */
static int an_wait_sends(int n)
{
    for (int i = 0; i < 200; ++i) {
        pthread_mutex_lock(&g_an.lock);
        int s = g_an.sends;
        pthread_mutex_unlock(&g_an.lock);
        if (s >= n) return 1;
        usleep(10 * 1000);
    }
    return 0;
}

static void an_allow(int k)
{
    pthread_mutex_lock(&g_an.lock);
    g_an.allowed = k;
    pthread_cond_broadcast(&g_an.cond);
    pthread_mutex_unlock(&g_an.lock);
}

static void test_analog_worker(void)
{
    static const analog_ops_t ops = { .caps = an_caps, .cmds = an_cmds, .protocol = an_protocol, .send = an_send,
                                      .pic_set = an_pic, .sig_caps = an_sig_caps, .sig_now = an_sig_now,
                                      .sig_set = an_sig_set };
    CHECK(analog_signal_by_name("cvi") == HAL_SIG_CVI && analog_signal_by_name("auto") == HAL_SIG_AUTO &&
              analog_signal_by_name("hdcvi") < 0 && !strcmp(analog_signal_name(HAL_SIG_CVBS), "cvbs"),
          "analog: signal names");
    CHECK(analog_signal_caps(0) == 0 && analog_signal_set(0, HAL_SIG_CVI) == ANALOG_EOFF, "analog: no signal before start");
    CHECK(analog_start(&ops) == 0, "analog: started");
    analog_last_t l;

    /* The same command twice: the first's end does not report the second. */
    CHECK(analog_coax_send(0, 0, 1) == ANALOG_OK && an_wait_sends(1), "analog: menu, being sent");
    CHECK(analog_coax_send(0, 0, 1) == ANALOG_OK, "analog: menu again, queued");
    analog_last(0, &l);
    unsigned second = l.seq;
    an_allow(1);                                    /* the first one ends; the worker takes the second */
    CHECK(an_wait_sends(2), "analog: the second menu being sent");
    analog_last(0, &l);
    CHECK(l.seq == second && l.state == ANALOG_LAST_QUEUED,
          "analog: the second menu still queued while it is sent (%s, seq %u of %u)", analog_last_state(l.state), l.seq,
          second);
    an_allow(2);
    CHECK(analog_wait_idle(2000) == 0, "analog: idle");
    analog_last(0, &l);
    CHECK(l.seq == second && l.state == ANALOG_LAST_SENT && !strcmp(l.protocol, "pelco"), "analog: then sent (%s)",
          analog_last_state(l.state));

    /* A boot: every input's picture and protocol at once, the worker busy
     * with a command meanwhile; none of them refused, every one given. */
    CHECK(analog_coax_send(1, 1, 3) == ANALOG_OK && an_wait_sends(3), "analog: up, being sent");
    int refused = 0;
    for (int in = 0; in < ANALOG_INPUTS; ++in) {
        for (int w = 0; w < HAL_PICS; ++w) refused += analog_pic_set(in, w, 10 + in + w) != ANALOG_OK;
        refused += analog_coax_protocol(in, in & 1 ? "acp16" : "tvi") != ANALOG_OK;
        refused += analog_signal_set(in, in & 1 ? HAL_SIG_CVI : HAL_SIG_AUTO) != ANALOG_OK;
    }
    CHECK(analog_signal_set(0, HAL_SIGS) == ANALOG_EINVAL && analog_signal_set(ANALOG_INPUTS, 0) == ANALOG_EINVAL,
          "analog: a kind or an input out of range refused");
    CHECK(!refused, "analog: %d of %d picture and protocol settings refused at once", refused, ANALOG_INPUTS * 8);
    CHECK(analog_pic_set(3, 0, 77) == ANALOG_OK, "analog: input 4's brightness again");
    an_allow(3);
    CHECK(analog_wait_idle(2000) == 0, "analog: idle again");
    int wrong = 0;
    pthread_mutex_lock(&g_an.lock);
    for (int in = 0; in < ANALOG_INPUTS; ++in) {
        for (int w = 0; w < HAL_PICS; ++w) wrong += g_an.pic[in][w] != (in == 3 && w == 0 ? 77 : 10 + in + w);
        wrong += strcmp(g_an.proto[in], in & 1 ? "acp16" : "tvi") != 0;
    }
    int pics = g_an.pics, sigs = g_an.sigs, first = g_an.sig_before_pic;
    for (int in = 0; in < ANALOG_INPUTS; ++in) wrong += g_an.sig[in] != (in & 1 ? HAL_SIG_CVI : HAL_SIG_AUTO);
    pthread_mutex_unlock(&g_an.lock);
    CHECK(sigs == ANALOG_INPUTS && first, "analog: every input's signal kind given once, before the pictures (%d)", sigs);
    CHECK(analog_signal_caps(1) == (1u << HAL_SIG_AHD | 1u << HAL_SIG_CVI) && analog_signal_now(1) == HAL_SIG_CVI &&
              analog_signal_now(0) == HAL_SIG_AHD,
          "analog: the kinds offered and in force, from the platform");
    CHECK(!wrong && pics == ANALOG_INPUTS * HAL_PICS, "analog: every input's given, the last of each once (%d wrong, %d writes)",
          wrong, pics);
    /* The chip's write failing twice: tried again until it takes. */
    pthread_mutex_lock(&g_an.lock);
    g_an.sig_fail = 2;
    int sigs0 = g_an.sigs;
    pthread_mutex_unlock(&g_an.lock);
    CHECK(analog_signal_set(2, HAL_SIG_AHD) == ANALOG_OK, "analog: input 3 to AHD");
    int took = 0, tries = 0;
    for (int ms = 0; ms < 8000 && !took; ms += 50) {
        usleep(50 * 1000);
        pthread_mutex_lock(&g_an.lock);
        took = g_an.sig[2] == HAL_SIG_AHD;
        tries = g_an.sigs - sigs0;
        pthread_mutex_unlock(&g_an.lock);
    }
    CHECK(took && tries == 3, "analog: a failed chip write tried again until it took (%d tries)", tries);
    analog_stop();
    CHECK(analog_pic_set(0, 0, 1) == ANALOG_EOFF && analog_coax_protocol(0, "auto") == ANALOG_EOFF, "analog: stopped");
}

/* LLDP (lldp.h): our frame read back; a switch's, tagged, with the
 * 802.1 PVID; the shutdown frame; malformed ones refused. */
/* QR codes (qr.h): one as another encoder writes it (byte mode, M), by
 * its rows' sum; the limits. */
static void test_qr(void)
{
    static uint8_t m[QR_MAX * QR_MAX];
    int n = qr_encode("0123456789abcdef", m);
    unsigned h = 2166136261u;
    for (int i = 0; i < n * n; ++i) h = (h ^ m[i]) * 16777619u;
    CHECK(n == 25 && h == 3423000079u, "a 16 character ID: %d, %u", n, h);
    char t[QR_CHARS + 2];
    memset(t, 'a', sizeof t);
    t[QR_CHARS] = 0;
    CHECK(qr_encode(t, m) == QR_MAX, "the longest");
    t[QR_CHARS] = 'a';
    t[QR_CHARS + 1] = 0;
    CHECK(!qr_encode(t, m) && !qr_encode("", m), "too long, nothing: none");
}

/* The plugins set up (docs/plugins.md): the settings' form. */
static void test_plugins_config(void)
{
    static vigil_config_t c;
    schema_errors_t e;
    memset(&c, 0, sizeof c);
    c.n_plugins = 2;
    snprintf(c.plugins[0].id, sizeof c.plugins[0].id, "gate");
    snprintf(c.plugins[1].id, sizeof c.plugins[1].id, "door");
    snprintf(c.plugins[0].settings, sizeof c.plugins[0].settings, "{\"port\":\"1\"}");
    memset(&e, 0, sizeof e);
    CHECK(config_check_plugins(&c, &e) == 0, "two plugins, one with settings");
    snprintf(c.plugins[1].settings, sizeof c.plugins[1].settings, "[1]");
    CHECK(config_check_plugins(&c, &e) < 0 && !strcmp(e.e[0].path, "plugins[1].settings"), "settings that are no object");
    c.plugins[1].settings[0] = 0;
    snprintf(c.plugins[1].id, sizeof c.plugins[1].id, "gate");
    memset(&e, 0, sizeof e);
    CHECK(config_check_plugins(&c, &e) < 0 && !strcmp(e.e[0].path, "plugins[1].id"), "one plugin twice");
}

static void test_hook_tmpl(void)
{
    hook_vars_t v = { .id = 7, .camera = 2, .name = "Gate \"A\"", .event = "motion", .label = "Motion",
                      .state = "start", .time = 1800000000, .detail = "line\nbreak & more", .device = "nvr" };
    char out[512];
    CHECK(hook_render("https://h/api?cam={camera}&n={name}&e={event}&d={detail}&x={nope}", &v, HOOK_ESC_URL, out,
                      sizeof out) == 0 &&
              !strcmp(out, "https://h/api?cam=2&n=Gate%20%22A%22&e=motion&d=line%0Abreak%20%26%20more&x={nope}"),
          "URL: values URL-encoded, an unknown name kept: %s", out);
    CHECK(hook_render("{\"text\": \"{name}: {label} ({detail}) #{id} {state} {time}\", \"k\": {camera}}", &v,
                      HOOK_ESC_JSON, out, sizeof out) == 0 &&
              !strcmp(out, "{\"text\": \"Gate \\\"A\\\": Motion (line\\nbreak & more) #7 start 1800000000\", \"k\": 2}"),
          "body: JSON's braces kept, values JSON-escaped: %s", out);
    char small[8];
    CHECK(hook_render("{event}{event}", &v, HOOK_ESC_URL, small, sizeof small) < 0 && strlen(small) == 7,
          "too long: -1, cut: %s", small);
    CHECK(hook_render("{iso_time}", &v, HOOK_ESC_JSON, out, sizeof out) == 0 && strlen(out) == 25 && out[10] == 'T' &&
              out[22] == ':',
          "iso_time with its offset: %s", out);
    char *b = hook_default_body(&v);
    cJSON *j = b ? cJSON_Parse(b) : NULL;
    CHECK(j && !strcmp(cJSON_GetObjectItem(j, "event")->valuestring, "motion") &&
              cJSON_GetObjectItem(j, "camera")->valueint == 2 && !strcmp(cJSON_GetObjectItem(j, "name")->valuestring, "Gate \"A\"") &&
              !strcmp(cJSON_GetObjectItem(j, "state")->valuestring, "start") &&
              cJSON_GetObjectItem(j, "id")->valueint == 7,
          "the default body: the alarm as JSON: %s", b ? b : "(none)");
    cJSON_Delete(j);
    free(b);
    CHECK(!strcmp(hook_content_type("  {\"a\":1}"), "application/json") && !strcmp(hook_content_type("[1]"),
              "application/json") && !strcmp(hook_content_type("alarm!"), "text/plain"),
          "content types");

    /* The configuration: names unique and not all, a secret where auth needs it, rules naming hooks there are. */
    static vigil_config_t c;
    schema_errors_t e = { 0 };
    char dir[] = "/tmp/vigil-hook-XXXXXX", path[128];
    if (!mkdtemp(dir)) return;
    snprintf(path, sizeof path, "%s/vigil.yaml", dir);
    write_file(path, "record:\n  path: \"\"\n");
    CHECK(config_init(path) == 0, "a store of its own");
#define PUT(sec, js) (memset(&e, 0, sizeof e), config_put_json(sec, js, strlen(js), &e))
    CHECK(PUT("hooks", "[{\"name\":\"ha\",\"url\":\"https://ha.local/api/webhook/{event}\"}]") == CONFIG_OK,
          "a hook: %s", e.n ? e.e[0].msg : "");
    config_get(&c);
    CHECK(c.n_hooks == 1 && !strcmp(c.hooks[0].method, "post") && c.hooks[0].enabled && c.hooks[0].timeout == 10 &&
              c.hooks[0].verify_tls && !strcmp(c.hooks[0].auth, "none") && !c.hooks[0].on_stop,
          "its defaults");
    CHECK(PUT("hooks", "[{\"name\":\"all\",\"url\":\"http://x/\"}]") != CONFIG_OK, "all is no hook's name");
    CHECK(PUT("hooks", "[{\"name\":\"a\",\"url\":\"http://x/\"},{\"name\":\"a\",\"url\":\"http://y/\"}]") !=
              CONFIG_OK && e.n && strstr(e.e[0].path, "hooks[1].name"),
          "two named the same refused");
    CHECK(PUT("hooks", "[{\"name\":\"a\",\"url\":\"http://x/\",\"auth\":\"bearer\"}]") != CONFIG_OK &&
              e.n && strstr(e.e[0].path, "token"),
          "bearer without a token refused");
    CHECK(PUT("hooks", "[{\"name\":\"a\",\"url\":\"ftp://x/\"}]") != CONFIG_OK, "not http(s) refused");
    CHECK(PUT("alarm_rules", "[{\"source\":\"motion\",\"hook\":\"nope\"}]") != CONFIG_OK, "a rule naming no hook refused");
    CHECK(PUT("alarm_rules", "[{\"source\":\"human\",\"hook\":\"all\"}]") == CONFIG_OK &&
              PUT("alarm_rules", "[{\"source\":\"motion\",\"hook\":\"ha\"}]") == CONFIG_OK,
          "a rule's hook: all, or one there is: %s", e.n ? e.e[0].msg : "");
    CHECK(PUT("hooks", "[]") != CONFIG_OK && e.n && strstr(e.e[0].path, "alarm_rules[0].hook"),
          "a hook a rule names cannot go: %s", e.n ? e.e[0].msg : "");
    CHECK(PUT("hooks", "[{\"name\":\"ha\",\"url\":\"https://ha.local/\",\"auth\":\"bearer\",\"token\":\"tok\"}]") ==
              CONFIG_OK && PUT("hooks", "[{\"name\":\"ha\",\"url\":\"https://ha.local/\",\"auth\":\"bearer\",\"token\":\"***\"}]") ==
              CONFIG_OK,
          "the token kept when sent back as ***: %s", e.n ? e.e[0].msg : "");
    config_get(&c);
    CHECK(!strcmp(c.hooks[0].token, "tok"), "kept: %s", c.hooks[0].token);
    /* Another hook first: the *** is ha's, found by its name, not its place. */
    CHECK(PUT("hooks", "[{\"name\":\"nr\",\"url\":\"http://nr/\",\"auth\":\"bearer\",\"token\":\"other\"},"
                       "{\"name\":\"ha\",\"url\":\"https://ha.local/\",\"auth\":\"bearer\",\"token\":\"***\"}]") == CONFIG_OK,
          "reordered: %s", e.n ? e.e[0].msg : "");
    config_get(&c);
    CHECK(c.n_hooks == 2 && !strcmp(c.hooks[1].token, "tok") && !strcmp(c.hooks[0].token, "other"),
          "ha's token followed ha (%s, %s)", c.hooks[0].token, c.hooks[1].token);
    CHECK(PUT("hooks", "[{\"name\":\"ha\",\"url\":\"https://ha.local/\",\"auth\":\"bearer\",\"token\":\"***\"}]") ==
              CONFIG_OK, "nr removed, ha first");
    config_get(&c);
    CHECK(c.n_hooks == 1 && !strcmp(c.hooks[0].token, "tok"), "ha's own token, not nr's (%s)", c.hooks[0].token);
    CHECK(PUT("hooks", "[{\"name\":\"new\",\"url\":\"https://elsewhere/\",\"auth\":\"bearer\",\"token\":\"***\"}]") !=
              CONFIG_OK && e.n && strstr(e.e[0].msg, "send the token"),
          "*** for a hook not stored (another name and URL): refused");
    CHECK(PUT("hooks", "[{\"name\":\"ha\",\"url\":\"https://elsewhere/\",\"auth\":\"bearer\",\"token\":\"***\"}]") ==
              CONFIG_OK,
          "*** for the same name at another URL: the name's (%s)", e.n ? e.e[0].msg : "");
    PUT("hooks", "[{\"name\":\"ha\",\"url\":\"https://ha.local/\",\"auth\":\"bearer\",\"token\":\"***\"}]");
    PUT("alarm_rules", "[]");
    CHECK(PUT("hooks", "[{\"name\":\"home\",\"url\":\"https://ha.local/\",\"auth\":\"bearer\",\"token\":\"***\"}]") ==
              CONFIG_OK,
          "renamed, its URL kept: its token kept (%s)", e.n ? e.e[0].msg : "");
    config_get(&c);
    CHECK(c.n_hooks == 1 && !strcmp(c.hooks[0].name, "home") && !strcmp(c.hooks[0].token, "tok"), "home has ha's token (%s)",
          c.hooks[0].token);
    /* Two hooks to one place with their own tokens: the one renamed takes
     * its own, not the other's; both renamed at once: refused. */
    CHECK(PUT("hooks", "[{\"name\":\"a\",\"url\":\"https://ha.local/\",\"auth\":\"bearer\",\"token\":\"ta\"},"
                       "{\"name\":\"b\",\"url\":\"https://ha.local/\",\"auth\":\"bearer\",\"token\":\"tb\"}]") == CONFIG_OK,
          "two to one place");
    CHECK(PUT("hooks", "[{\"name\":\"a\",\"url\":\"https://ha.local/\",\"auth\":\"bearer\",\"token\":\"***\"},"
                       "{\"name\":\"b2\",\"url\":\"https://ha.local/\",\"auth\":\"bearer\",\"token\":\"***\"}]") == CONFIG_OK,
          "b renamed b2: %s", e.n ? e.e[0].msg : "");
    config_get(&c);
    CHECK(c.n_hooks == 2 && !strcmp(c.hooks[0].token, "ta") && !strcmp(c.hooks[1].token, "tb"), "b2 has b's token (%s, %s)",
          c.hooks[0].token, c.hooks[1].token);
    CHECK(PUT("hooks", "[{\"name\":\"x\",\"url\":\"https://ha.local/\",\"auth\":\"bearer\",\"token\":\"***\"},"
                       "{\"name\":\"y\",\"url\":\"https://ha.local/\",\"auth\":\"bearer\",\"token\":\"***\"}]") != CONFIG_OK,
          "both renamed at once: whose token is whose is not known, refused");
    char *raw = read_file(path);
    CHECK(raw && strstr(raw, "token: \"enc:v1:") && !strstr(raw, "\"tok\""), "the token sealed in the file");
    free(raw);
    PUT("alarm_rules", "[]");
    PUT("hooks", "[]");
#undef PUT
    unlink(path);
    rmdir(dir);
}

static void test_lldp(void)
{
    lldp_local_t l = { .mac = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 }, .ifname = "eth0", .sysname = "nvr-hall",
                       .sysdesc = "vigil 1.0 NVR", .ifindex = 2, .ttl = 120 };
    l.ipv4 = htonl(0xc0a80105);         /* 192.168.1.5 */
    uint8_t f[LLDP_FRAME_MAX];
    size_t n = lldp_build(&l, f, sizeof f);
    CHECK(n >= 60 && !memcmp(f, lldp_mcast, 6) && !memcmp(f + 6, l.mac, 6) && f[12] == 0x88 && f[13] == 0xcc,
          "lldp: the frame's header (%zu bytes)", n);
    lldp_neighbor_t nb;
    CHECK(lldp_parse(f, n, &nb) == 0 && !strcmp(nb.chassis, "02:11:22:33:44:55") && !strcmp(nb.port, "eth0") &&
          nb.ttl == 120 && !strcmp(nb.port_desc, "eth0") && !strcmp(nb.sysname, "nvr-hall") &&
          !strcmp(nb.sysdesc, "vigil 1.0 NVR") && !strcmp(nb.mgmt, "192.168.1.5") &&
          nb.caps == LLDP_CAP_STATION && nb.caps_on == LLDP_CAP_STATION,
          "lldp: ours read back: %s %s %u %s %s", nb.chassis, nb.port, nb.ttl, nb.sysname, nb.mgmt);
    CHECK(lldp_build(&l, f, 40) == 0, "lldp: a buffer too small: 0");
    l.ttl = 0;
    n = lldp_build(&l, f, sizeof f);
    CHECK(n == 60 && lldp_parse(f, n, &nb) == 0 && nb.ttl == 0 && !nb.sysname[0], "lldp: the shutdown frame");

    /* A switch's, behind an 802.1Q tag: chassis by MAC, port by its
     * local name, a control byte in its description, bridge and router
     * (bridge on), management 10.0.0.1, PVID 20. */
    static const uint8_t sw[] = {
        0x01, 0x80, 0xc2, 0x00, 0x00, 0x0e, 0x00, 0x1b, 0x21, 0xaa, 0xbb, 0xcc, 0x81, 0x00, 0x00, 0x14, 0x88, 0xcc,
        0x02, 0x07, 0x04, 0x00, 0x1b, 0x21, 0xaa, 0xbb, 0xcc,
        0x04, 0x08, 0x07, 'G', 'i', '1', '/', '0', '/', '3',
        0x06, 0x02, 0x00, 0x78,
        0x08, 0x05, 'u', 'p', 0x01, 'l', 'k',
        0x0a, 0x07, 'c', 'o', 'r', 'e', '-', 's', 'w',
        0x0e, 0x04, 0x00, 0x14, 0x00, 0x04,
        0x10, 0x0c, 0x05, 0x01, 10, 0, 0, 1, 0x02, 0x00, 0x00, 0x00, 0x03, 0x00,
        0xfe, 0x06, 0x00, 0x80, 0xc2, 0x01, 0x00, 0x14,
        0xfe, 0x05, 0x00, 0x12, 0x0f, 0x01, 0x03,
        0x00, 0x00,
    };
    CHECK(lldp_parse(sw, sizeof sw, &nb) == 0 && !strcmp(nb.chassis, "00:1b:21:aa:bb:cc") &&
          !strcmp(nb.port, "Gi1/0/3") && nb.ttl == 120 && !strcmp(nb.port_desc, "up?lk") &&
          !strcmp(nb.sysname, "core-sw") && nb.caps == (LLDP_CAP_BRIDGE | LLDP_CAP_ROUTER) &&
          nb.caps_on == LLDP_CAP_BRIDGE && !strcmp(nb.mgmt, "10.0.0.1") && nb.vlan == 20,
          "lldp: a switch's: %s %s %s %s caps %x/%x vlan %d", nb.chassis, nb.port, nb.port_desc, nb.mgmt, nb.caps,
          nb.caps_on, nb.vlan);
    char caps[64];
    lldp_caps_text(nb.caps, caps, sizeof caps);
    CHECK(!strcmp(caps, "bridge, router"), "lldp: capabilities as text: %s", caps);
    uint8_t bad[sizeof sw];
    memcpy(bad, sw, sizeof sw);
    CHECK(lldp_parse(bad, sizeof sw - 2, &nb) < 0, "lldp: no End: refused");
    CHECK(lldp_parse(bad, 30, &nb) < 0, "lldp: cut in a TLV: refused");
    /* A second Chassis ID after the three (a TLV of 9 bytes put in
     * place of the system name's), a TTL of 3 bytes, an End with a
     * length: refused. */
    {
        uint8_t dup[sizeof sw];
        memcpy(dup, sw, sizeof sw);
        size_t sn = 18 + 9 + 10 + 4 + 7;  /* the system name TLV: after chassis, port, TTL, port desc */
        CHECK(dup[sn] == 0x0a && dup[sn + 1] == 0x07, "lldp test: the system name where expected (%02x)", dup[sn]);
        dup[sn] = 0x02;                   /* type 1, length 7: a Chassis ID again */
        CHECK(lldp_parse(dup, sizeof sw, &nb) < 0, "lldp: a second Chassis ID: refused");
        memcpy(dup, sw, sizeof sw);
        dup[sizeof sw - 1] = 0x01;        /* End with a length */
        CHECK(lldp_parse(dup, sizeof sw, &nb) < 0, "lldp: an End with a length: refused");
    }
    bad[5] = 0x03;                      /* to the nearest non-TPMR bridge: taken */
    CHECK(lldp_parse(bad, sizeof sw, &nb) == 0, "lldp: to 01-80-C2-00-00-03: taken");
    bad[0] = 0x02;                      /* unicast */
    CHECK(lldp_parse(bad, sizeof sw, &nb) < 0, "lldp: sent to a unicast address: refused");
    memcpy(bad, sw, sizeof sw);
    bad[18] = 0x04;                     /* the Port ID first */
    CHECK(lldp_parse(bad, sizeof sw, &nb) < 0, "lldp: the mandatory TLVs out of order: refused");
    memcpy(bad, sw, sizeof sw);
    bad[16] = 0x08;                     /* IPv4, not LLDP */
    CHECK(lldp_parse(bad, sizeof sw, &nb) < 0, "lldp: another EtherType: refused");
}

/* RTMP's wire formats (rtmp_proto.h): addresses, AMF0, chunks both ways,
 * FLV's tag bodies; AAC's silence and encoder (aac_enc.h). */
static void rtmp_rx_all(rtmp_rx_t *rx, const uint8_t *p, size_t len, size_t step, rtmp_msg_t *out, int *n_out,
                        uint8_t (*keep)[16384], int max)
{
    /* Fed `step` bytes more at a time: a chunk split anywhere waits. */
    static uint8_t buf[65536];
    size_t have = 0, at = 0;
    while (at < len || have) {
        size_t k = len - at < step ? len - at : step;
        memcpy(buf + have, p + at, k);
        have += k;
        at += k;
        for (;;) {
            rtmp_msg_t m;
            int done;
            long used = rtmp_rx_feed(rx, buf, have, &m, &done);
            if (used <= 0) break;
            memmove(buf, buf + used, have - (size_t)used);
            have -= (size_t)used;
            if (done && *n_out < max) {
                memcpy(keep[*n_out], m.data, m.len < 16384 ? m.len : 16384);
                out[*n_out] = m;
                out[*n_out].data = keep[*n_out];
                ++*n_out;
            }
        }
        if (!k) break;
    }
}

static int g_aac_frames;
static uint64_t g_aac_last;

static void count_aac(void *user, const uint8_t *au, size_t len, uint64_t first)
{
    (void)user;
    (void)au;
    if (len > 0 && len < 2048) ++g_aac_frames;
    g_aac_last = first;
}

static void test_rtmp(void)
{
    rtmp_url_t u;
    char err[160];
    CHECK(rtmp_url_parse("rtmp://a.rtmp.youtube.com/live2", "abcd-efgh", &u, err, sizeof err) == 0 && !u.tls &&
              u.port == 1935 && !strcmp(u.host, "a.rtmp.youtube.com") && !strcmp(u.app, "live2") &&
              !strcmp(u.stream, "abcd-efgh") && !strcmp(u.tc_url, "rtmp://a.rtmp.youtube.com/live2"),
          "rtmp url: a service's server and key (%s %s %s)", u.app, u.stream, u.tc_url);
    CHECK(rtmp_url_parse("rtmps://live-api-s.facebook.com:443/rtmp/", "FB-1?s_bl=1", &u, err, sizeof err) == 0 &&
              u.tls && u.port == 443 && !strcmp(u.app, "rtmp") && !strcmp(u.stream, "FB-1?s_bl=1") &&
              !strcmp(u.tc_url, "rtmps://live-api-s.facebook.com:443/rtmp"),
          "rtmp url: rtmps with its port, a trailing slash, a key with a query (%s)", u.tc_url);
    CHECK(rtmp_url_parse("rtmps://h/app", NULL, &u, err, sizeof err) < 0, "rtmp url: no stream without a key");
    CHECK(rtmp_url_parse("rtmp://h:1936/live/sub/cam1?token=x", NULL, &u, err, sizeof err) == 0 && u.port == 1936 &&
              !strcmp(u.app, "live/sub") && !strcmp(u.stream, "cam1?token=x"),
          "rtmp url: the last element is the stream (%s / %s)", u.app, u.stream);
    CHECK(rtmp_url_parse("rtmp://h/live/a/b?x=/y", NULL, &u, err, sizeof err) == 0 && !strcmp(u.app, "live/a") &&
              !strcmp(u.stream, "b?x=/y"), "rtmp url: a slash in the query stays with the stream (%s / %s)", u.app,
          u.stream);
    CHECK(rtmp_url_parse("http://h/live", "k", &u, err, sizeof err) < 0 &&
              rtmp_url_parse("rtmp://h:99999/live", "k", &u, err, sizeof err) < 0 &&
              rtmp_url_parse("rtmp:///live", "k", &u, err, sizeof err) < 0 &&
              rtmp_url_parse("rtmp://h", "k", &u, err, sizeof err) < 0,
          "rtmp url: another scheme, a bad port, no host, no application refused");

    /* AMF0: what a server answers. */
    uint8_t b[512];
    amf_w_t w = { b, 0, sizeof b, 0 };
    amf_str(&w, "onStatus");
    amf_num(&w, 0);
    amf_null(&w);
    amf_obj_begin(&w);
    amf_key(&w, "level");
    amf_str(&w, "error");
    amf_key(&w, "nested");
    amf_obj_begin(&w);
    amf_key(&w, "code");
    amf_str(&w, "not this one");
    amf_obj_end(&w);
    amf_key(&w, "list");
    amf_array_begin(&w, 2);
    amf_num(&w, 1);
    amf_bool(&w, 1);
    amf_key(&w, "code");
    amf_str(&w, "NetStream.Publish.BadName");
    amf_key(&w, "description");
    amf_str(&w, "Stream key is in use");
    amf_obj_end(&w);
    amf_cmd_t c;
    CHECK(!w.err && amf_cmd_parse(b, w.len, &c) == 0 && !strcmp(c.name, "onStatus") && c.txn == 0 &&
              !strcmp(c.code, "NetStream.Publish.BadName") && !strcmp(c.desc, "Stream key is in use") && !c.has_num,
          "amf: onStatus's code and description, a nested object's skipped (%s, %s)", c.code, c.desc);
    w.len = 0;
    amf_str(&w, "_result");
    amf_num(&w, 4);
    amf_null(&w);
    amf_num(&w, 7);
    CHECK(amf_cmd_parse(b, w.len, &c) == 0 && !strcmp(c.name, "_result") && c.txn == 4 && c.has_num && c.num == 7,
          "amf: createStream's _result gives the stream (%g)", c.num);
    CHECK(amf_cmd_parse(b, w.len - 3, &c) < 0, "amf: a command cut short is refused");
    uint8_t tiny[8];
    amf_w_t tw = { tiny, 0, sizeof tiny, 0 };
    amf_str(&tw, "a long name");
    CHECK(tw.err, "amf: no room is said, not overrun");

    /* Chunks: a message packed at 128 and 4096 bytes a chunk, read back
     * fed a few bytes at a time; an extended timestamp; Set Chunk Size
     * taking effect for what follows. */
    static uint8_t payload[10000], wire[40000];
    static uint8_t keep[4][16384];
    for (size_t i = 0; i < sizeof payload; ++i) payload[i] = (uint8_t)(i * 7 + 3);
    for (int pass = 0; pass < 3; ++pass) {
        size_t chunk = pass == 0 ? 128 : 4096;
        uint32_t ts = pass == 2 ? 0x1234567u : 40;
        size_t n = 0;
        rtmp_rx_t rx;
        rtmp_rx_init(&rx);
        if (chunk != 128) {
            uint8_t cs[4] = { 0, 0, (uint8_t)(chunk >> 8), (uint8_t)chunk };
            n += rtmp_chunk_pack(wire + n, sizeof wire - n, 2, 0, RTMP_MSG_CHUNK_SIZE, 0, cs, 4, 128);
        }
        size_t k = rtmp_chunk_pack(wire + n, sizeof wire - n, 6, ts, RTMP_MSG_VIDEO, 1, payload, sizeof payload, chunk);
        CHECK(k && k <= rtmp_chunk_room(sizeof payload, chunk), "rtmp chunks: packed within the room said (%zu)", k);
        n += k;
        rtmp_msg_t m[4];
        int got = 0;
        rtmp_rx_all(&rx, wire, n, pass == 1 ? 1 : 97, m, &got, keep, 4);
        int vi = got - 1;
        CHECK(vi >= 0 && m[vi].type == RTMP_MSG_VIDEO && m[vi].len == sizeof payload && m[vi].ts == ts &&
                  m[vi].msid == 1 && !memcmp(m[vi].data, payload, sizeof payload) && rx.chunk == chunk,
              "rtmp chunks: a 10000-byte message back whole at %zu a chunk, ts %u (%d messages)", chunk, ts, got);
        rtmp_rx_free(&rx);
    }
    /* A second message on the same chunk stream with a type 3 header:
     * the last delta again (5.3.1.2.4). */
    {
        static const uint8_t two[] = { 0x04, 0, 0, 20, 0, 0, 2, 8, 1, 0, 0, 0, 0xAA, 0xBB,      /* fmt 0, ts 20 */
                                       0x44, 0, 0, 23, 0, 0, 2, 8, 0xCC, 0xDD,                     /* fmt 1, +23 */
                                       0xC4, 0xEE, 0xFF };                                         /* fmt 3, +23 */
        rtmp_rx_t rx;
        rtmp_rx_init(&rx);
        rtmp_msg_t m[4];
        int got = 0;
        rtmp_rx_all(&rx, two, sizeof two, 5, m, &got, keep, 4);
        CHECK(got == 3 && m[0].ts == 20 && m[1].ts == 43 && m[2].ts == 66 && m[2].len == 2 && m[2].data[0] == 0xEE,
              "rtmp chunks: type 1 and 3 headers add their delta (%u %u %u)", got > 0 ? m[0].ts : 0,
              got > 1 ? m[1].ts : 0, got > 2 ? m[2].ts : 0);
        rtmp_rx_free(&rx);
    }

    /* FLV video: a sequence header from each test stream's parameter
     * sets, read back; an access unit without them, AUD or filler, and
     * back to Annex-B with them in front. */
    static const struct { const char *file; vg_codec_t c; } V[] = {
        { "testsrc_640x360.h264", VG_CODEC_H264 },
        { "testsrc_640x360.h265", VG_CODEC_H265 },
    };
    for (size_t i = 0; i < sizeof V / sizeof V[0]; ++i) {
        size_t len, nl, pos = 0;
        uint8_t *f = load(V[i].file, &len);
        const uint8_t *nal;
        size_t key_end = 0;
        int seen_slice = 0;
        while ((nal = au_next_nal(f, len, &pos, &nl)) != NULL) {
            int ty = nal_type(V[i].c, nal);
            int slice = V[i].c == VG_CODEC_H264 ? ty == 5 : ty >= 16 && ty <= 21;
            if (seen_slice && !slice) break;
            seen_slice |= slice;
            key_end = pos;
        }
        rtmp_ps_t ps;
        CHECK(rtmp_ps_from_au(V[i].c, f, key_end, &ps) == 0 && ps.n == (V[i].c == VG_CODEC_H265 ? 3 : 2),
              "%s: the keyframe's parameter sets (%d)", V[i].file, ps.n);
        static uint8_t seq[4096], au[200000], back[200000];
        long sl = flv_video_seq(seq, sizeof seq, &ps);
        flv_video_t v;
        CHECK(sl > 5 && flv_video_parse(seq, (size_t)sl, &v) == 0 && v.codec == V[i].c && v.seq && v.key &&
                  (V[i].c == VG_CODEC_H265 ? (seq[0] & 0x80) && !memcmp(seq + 1, "hvc1", 4) : seq[0] == 0x17),
              "%s: sequence header (%s)", V[i].file, V[i].c == VG_CODEC_H265 ? "Enhanced RTMP hvc1" : "AVC");
        rtmp_ps_t back_ps;
        int nlen = 0;
        int same = flv_record_ps(V[i].c, v.data, v.len, &back_ps, &nlen) == 0 && nlen == 4 && rtmp_ps_same(&ps, &back_ps);
        CHECK(same, "%s: its record gives the parameter sets back", V[i].file);
        uint8_t hd[8];
        size_t hl = flv_video_head(hd, V[i].c, 1);
        memcpy(au, hd, hl);
        long n = flv_video_nals(au + hl, sizeof au - hl, V[i].c, f, key_end);
        CHECK(n > 0 && flv_video_parse(au, hl + (size_t)n, &v) == 0 && v.key && !v.seq && v.codec == V[i].c &&
                  v.len == (size_t)n, "%s: an access unit's tag", V[i].file);
        long a = flv_nals_annexb(back, sizeof back, v.data, v.len, 4, &ps);
        rtmp_ps_t again;
        CHECK(a > n && rtmp_ps_from_au(V[i].c, back, (size_t)a, &again) == 0 && rtmp_ps_same(&ps, &again) &&
                  flv_video_nals(au, sizeof au, V[i].c, back, (size_t)a) == n,
              "%s: back to Annex-B with the parameter sets first, the same units", V[i].file);
        CHECK(flv_nals_annexb(back, 10, v.data, v.len, 4, NULL) < 0 &&
                  flv_nals_annexb(back, sizeof back, v.data, v.len - 1, 4, NULL) < 0,
              "%s: short room or a cut unit refused", V[i].file);
        if (V[i].c == VG_CODEC_H265) {
            /* The older codec id 12, as Chinese servers send H.265: H.264's
             * layout, an hvcC record. */
            static uint8_t legacy[4096];
            legacy[0] = 0x1C;
            legacy[1] = 0;
            legacy[2] = legacy[3] = legacy[4] = 0;
            memcpy(legacy + 5, seq + 5, (size_t)sl - 5);
            flv_video_t s2;
            CHECK(flv_video_parse(legacy, (size_t)sl, &s2) == 0 && s2.codec == VG_CODEC_H265 && s2.seq && s2.key &&
                      flv_record_ps(VG_CODEC_H265, s2.data, s2.len, &back_ps, &nlen) == 0 &&
                      rtmp_ps_same(&ps, &back_ps), "flv: H.265 as codec id 12 read too");
        }
        free(f);
    }
    uint8_t vp[] = { 0x14, 0 };             /* VP6: not taken */
    flv_video_t v;
    CHECK(flv_video_parse(vp, sizeof vp, &v) == 0 && v.codec == VG_CODEC_NONE, "flv: another video codec is none");

    /* FLV audio. */
    uint8_t aseq[] = { 0xAF, 0, 0x14, 0x08 }, alaw[] = { 0x72, 1, 2, 3 }, mp3[] = { 0x2F, 1 };
    flv_audio_t fa;
    CHECK(flv_audio_parse(aseq, sizeof aseq, &fa) == 0 && fa.codec == VG_AUDIO_AAC && fa.seq && fa.len == 2,
          "flv: AAC's sequence header");
    CHECK(flv_audio_parse(alaw, sizeof alaw, &fa) == 0 && fa.codec == VG_AUDIO_PCMA && fa.rate == 8000 &&
              fa.channels == 1 && fa.len == 3, "flv: G.711 A-law, 8 kHz mono");
    CHECK(flv_audio_parse(mp3, sizeof mp3, &fa) == 0 && fa.codec == VG_AUDIO_NONE, "flv: MP3 is not taken");

    /* AAC's silence, by the bit (ffmpeg decodes it: rtmp_e2e). */
    const uint8_t *sil;
    static const uint8_t mono[] = { 0x00, 0x00, 0x00, 0x07 }, stereo[] = { 0x20, 0, 0, 0, 0, 0, 0x0E };
    CHECK(aac_silent(1, &sil) == sizeof mono && !memcmp(sil, mono, sizeof mono) && aac_silent(2, &sil) ==
              sizeof stereo && !memcmp(sil, stereo, sizeof stereo) && aac_silent(6, &sil) == 0,
          "aac: a silent access unit (an SCE, a CPE, then END)");
    if (aac_enc_available()) {
        char e[96];
        aac_enc_t *enc = aac_enc_open(48000, 1, 64000, e, sizeof e);
        static int16_t pcm[4800];
        for (int i = 0; i < 4800; ++i) pcm[i] = (int16_t)(i % 48 < 24 ? 8000 : -8000);   /* 1 kHz */
        g_aac_frames = 0;
        g_aac_last = 1;
        int ok = enc != NULL;
        for (int k = 0; ok && k < 10; ++k) ok = aac_enc_push(enc, pcm, 4800, count_aac, NULL) == 0;
        uint8_t asc[2] = { 0 }, want[2];
        if (enc) aac_enc_asc(enc, asc);
        aac_asc_make(2, 48000, 1, want);
        /* 48000 samples: 46 whole frames, the 47th waits. */
        CHECK(ok && !memcmp(asc, want, 2) && g_aac_frames == 46 && g_aac_last == 45 * 1024,
              "aac: 1 s of a tone in 46 access units, counted by sample, LC 48 kHz mono (%d, %llu)", g_aac_frames,
              (unsigned long long)g_aac_last);
        aac_enc_close(enc);
        CHECK(!aac_enc_open(44100, 3, 64000, e, sizeof e) && !aac_enc_open(7000, 1, 64000, e, sizeof e),
              "aac: three channels, a rate outside the table refused (%s)", e);
    }
}

/* zip_out.c: past 4 GiB the directory carries the offsets as ZIP64. */
typedef struct { uint8_t b[1024]; size_t n; } zip_cap_t;
static int zip_keep(void *user, const void *data, size_t len)
{
    zip_cap_t *k = user;
    if (k->n + len > sizeof k->b) return -1;
    memcpy(k->b + k->n, data, len);
    k->n += len;
    return 0;
}

static int zip_has(const zip_cap_t *k, const char *sig)
{
    for (size_t i = 0; i + 4 <= k->n; ++i)
        if (!memcmp(k->b + i, sig, 4)) return 1;
    return 0;
}

static void test_zip_out(void)
{
    CHECK(zip_crc32(0, "123456789", 9) == 0xCBF43926u, "zip: the CRC's check value");
    CHECK(zip_crc32(zip_crc32(0, "12345", 5), "6789", 4) == 0xCBF43926u, "zip: the CRC in two pieces");
    for (int big = 0; big < 2; ++big) {
        zip_cap_t k = { { 0 }, 0 };
        zip_out_t z;
        zip_init(&z, zip_keep, &k);
        CHECK(zip_data(&z, "x", 1) < 0, "zip: no data before a file");
        if (big) z.off = 5ull << 30;
        CHECK(zip_file(&z, "a.mp4", 1795700000) == 0 && zip_data(&z, "abc", 3) == 0 &&
              zip_file(&z, "b.mp4", 1795700000) == 0 && zip_end(&z) == 0, "zip: two files");
        CHECK(zip_has(&k, "PK\6\6") == big && zip_has(&k, "PK\6\7") == big && zip_has(&k, "PK\5\6"),
              "zip: ZIP64 only past 4 GiB (%d)", big);
        zip_free(&z);
    }
}

/* The live view's times for B-frames: decode times that only go forward,
 * display times as the camera gave them, whatever the SPS said. */
static void test_live_order(void)
{
    /* I P B b b P B b b: decoding order, as x264's and x265's pyramids */
    static const int ord[] = { 0, 4, 2, 1, 3, 8, 6, 5, 7, 12, 10, 9, 11, 16, 14, 13, 15, 20, 18, 17, 19 };
    enum { N = sizeof ord / sizeof *ord };
    for (unsigned depth = 0; depth <= 3; ++depth) {
        live_order_t o;
        live_time_t x[N];
        live_order_start(&o, depth, 900, 0);
        int fwd = 1, right = 1, early = 0;
        for (int i = 0; i < N; ++i) {
            live_order_next(&o, 5000000u + (uint64_t)ord[i] * 40000, &x[i]);
            if (i && x[i].dts <= x[i - 1].dts) fwd = 0;
            int64_t p = (int64_t)x[i].dts + x[i].cts, p0 = (int64_t)x[0].dts + x[0].cts;
            if (llabs(p - p0 - ord[i] * 3600ll) > 2) right = 0;
            if (depth >= 2 && x[i].cts < 0) early = 1;
        }
        CHECK(x[0].dts == 900, "live order: starts where told (depth %u)", depth);
        CHECK(fwd, "live order: decode times go forward (depth %u)", depth);
        CHECK(right, "live order: each picture shown at its own time (depth %u)", depth);
        CHECK(!early, "live order: none shown before its decoding (depth %u)", depth);
        CHECK(o.depth >= 2 && o.depth <= 3, "live order: depth %u became %d", depth, o.depth);
    }
    /* B-frames nobody announced: the I and the P went out as they came, the
     * P 40 ms after the I; from there on each has its place after the I */
    live_order_t u;
    live_order_resume(&u, 5160000, 3600, 14400, 40000);
    int64_t was = 3600;
    int on = 1, place = 1;
    for (int i = 2; i < N; ++i) {
        live_time_t y;
        live_order_next(&u, 5000000u + (uint64_t)ord[i] * 40000, &y);
        if ((int64_t)y.dts <= was) on = 0;
        if (llabs((int64_t)y.dts + y.cts - ord[i] * 3600ll) > 2) place = 0;
        was = (int64_t)y.dts;
    }
    CHECK(on && place, "live order: B-frames found on the way keep their places (%d %d)", on, place);
    /* no reordering: decoded and shown at once; two at one time stay apart */
    live_order_t o;
    live_time_t a, b, c;
    live_order_start(&o, 0, 0, 0);
    live_order_next(&o, 1000000, &a);
    live_order_next(&o, 1040000, &b);
    live_order_next(&o, 1040000, &c);
    CHECK(a.dts == 0 && b.dts == 3600 && !a.cts && !b.cts && c.dts > b.dts && o.depth == 0, "live order: none needed");
    /* 13 pictures lost before a keyframe, with a window: no decode time more
     * than two durations on (a browser then drops up to the next keyframe),
     * and soon at the usual pace again */
    live_order_start(&o, 2, 0, 0);
    int near = 1, due = 1;
    memset(&b, 0, sizeof b);
    for (int i = 0; i < 2 * N; ++i) {
        live_order_next(&o, 5000000u + (uint64_t)(i / N * (N + 13) + ord[i % N]) * 40000, &a);
        if (i && a.dts - b.dts > 2 * b.dur) near = 0;
        if (a.cts < 0) due = 0;
        b = a;
    }
    CHECK(near, "live order: lost pictures are no jump of the decode time");
    CHECK(due && a.dur == 3600 && a.cts <= 2 * 3600, "live order: caught up after lost pictures (%u, %d)", a.dur, a.cts);
    /* the clock set an hour on, then back: closed up, in order */
    live_order_start(&o, 2, 0, 0);
    uint64_t base = 7200000000u, last = 0;
    int ok = 1;
    for (int i = 0; i < 3 * N; ++i) {
        uint64_t at = base + (i / N == 1 ? 3600000000u : 0) + (uint64_t)(i / N * 21 + ord[i % N]) * 40000;
        live_order_next(&o, at, &a);
        if (i && (a.dts <= last || a.dts > last + 90000)) ok = 0;
        if (a.cts < 0 || a.cts > 90000) ok = 0;
        last = a.dts;
    }
    CHECK(ok && last < 3 * N * 3600 + 9000, "live order: a clock set closes up (%llu)", (unsigned long long)last);
}

/* Freed memory goes back to the system (vg_mem.h): a recording queue's
 * worth of pictures, malloc'd by several threads and freed by another,
 * with small things kept between them. */
#define MB_THREADS 4
#define MB_N       600
static void *g_mb[MB_THREADS][MB_N];

static void *mb_fill(void *arg)
{
    int t = (int)(intptr_t)arg;
    for (int i = 0; i < MB_N; ++i) {
        size_t n = i % 4 ? 12000 : 100;
        if ((g_mb[t][i] = malloc(n)) != NULL) memset(g_mb[t][i], 1, n);
    }
    return NULL;
}

static long rss_kb(void)
{
    char line[128];
    long kb = 0;
    FILE *f = fopen("/proc/self/status", "r");
    if (!f) return 0;
    while (!kb && fgets(line, sizeof line, f)) sscanf(line, "VmRSS: %ld", &kb);
    fclose(f);
    return kb;
}

static void test_mem_give_back(void)
{
    pthread_t th[MB_THREADS];
    int n = 0;
    vg_mem_give_back();
    long before = rss_kb();
    for (; n < MB_THREADS; ++n)
        if (pthread_create(&th[n], NULL, mb_fill, (void *)(intptr_t)n) != 0) break;
    for (int i = 0; i < n; ++i) pthread_join(th[i], NULL);
    long full = rss_kb();
    for (int t = 0; t < n; ++t)
        for (int i = 0; i < MB_N; ++i)
            if (i % 4) free(g_mb[t][i]);
    long freed = rss_kb();
    int gave = vg_mem_give_back();
    long after = rss_kb();
    /* Not under a C library without the call, nor a sanitizer's own malloc. */
    if (gave)
        CHECK(after < before + (full - before) / 3, "freed memory given back: %ld KB, %ld full, %ld freed, %ld after",
              before, full, freed, after);
    for (int t = 0; t < n; ++t)
        for (int i = 0; i < MB_N; i += 4) free(g_mb[t][i]);
}

int main(int argc, char **argv)
{
    g_data = argc > 1 ? argv[1] : "tests/data";
    /* The passwords' key in a directory of the tests' own, not /etc. */
    char keydir[] = "/tmp/vigil-key-XXXXXX", key[64];
    if (!mkdtemp(keydir)) return 1;
    snprintf(key, sizeof key, "%s/vigil.key", keydir);
    secret_set_key_path(key);
    test_secret_cipher(keydir);
    test_netip_crypt();
    test_random_pool(keydir);
    test_mem_give_back();
    test_zip_out();
    test_export_pieces();
    test_link_late();
    test_sps();
    test_h264_streams();
    test_h264_frame_num_gap();
    test_h265_streams();
    test_h265_handmade();
    test_h265_fuzz();
    test_mp4();
    test_rtmp();
    test_au_norm();
    test_nal_scan();
    test_ui_scale();
    test_gs_keep_frame();
    test_view_mem();
    test_mem_budget();
    test_net_rx();
    test_gop_cache();
    test_depay();
    test_rtsp_read();
    test_rtsp_request();
    test_rtsp_reconnect_auth();
    test_rtsp_helpers();
    test_capture_source();
    test_key_req();
    test_seg_writer();
    test_rec_place();
    test_net_connect_stop();
    test_schema();
    test_redact();
    test_cam_addr();
    test_config_file();
    test_alarm_rules_file();
    test_config_store();
    test_recdet_sync();
    test_recdet_key();
    test_events();
    test_aspect_ratio();
    test_aspect_fit();
    test_aspect_scaled();
    test_overscan();
    test_picture();
    test_output_adj_config();
    test_aspect_fill();
    test_aspect_place();
    test_sp420_shrink();
    test_pic_room();
    test_aspect_zoom();
    test_hi_pic();
    test_hi_mmz();
    test_channel_tiles();
    test_capture_tiles();
    test_capture_signal();
    test_channel_decode();
    test_channel_dec_refused();
    test_channel_main_refused();
    test_channel_kick_while_opening();
    test_sub_url();
    test_channel_substream();
    test_channel_instant_switch();
    test_stream_tap();
    test_channel_aspect();
    test_channel_rec_word();
    test_netip_title_parse();
    test_netip_server_proto();
    test_onvif_channel_profiles();
    test_netip_ctl();
    test_netip_ask();
    test_channel_stream_states();
    test_camera_slots();
    test_fail_kinds();
    test_netip_login_channels();
    test_netip_alarm_parse();
    test_ai_push_parse();
    test_ai_push_pair();
    test_channel_events();
    test_cam_events();
    test_plate_text();
    test_plate_dedup();
    test_samples();
    test_plate_onvif();
    test_plate_majestic();
    test_det_box_sources();
    test_det_box_thin_grid();
    test_ai_area_filter();
    test_loiter_tracker();
    test_loiter_hub();
    test_day_summary();
    test_face_emb();
    test_events_plate();
    test_alarms();
    test_alarm_outputs();
    test_cam_io_wire();
    test_ai_img_retell();
    test_rec_policies();
    test_secrets();
    test_views();
    test_config_quota();
    test_rec_block_depth();
    test_config_rec_mode();
    test_config_seal();
    test_config_p2p();
    test_display_config();
    test_qos_config();
    test_qos_sockets();
    test_ports();
    test_alias_config();
    test_snap_cam();
    test_snap_store();
    test_link_stats();
    test_autoreboot();
    test_health();
    test_analog_worker();
    test_lldp();
    test_hook_tmpl();
    test_plugins_config();
    test_qr();
    test_yolo();
    test_models_catalogue();
    test_models_why();
    test_models_master();
    test_yunet();
    test_live_order();
    fs_rm_rf(keydir);
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
