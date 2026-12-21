/* SPDX-License-Identifier: GPL-3.0-or-later */
/* h264_hdr.c — the stream side of a stateless H.264 decoder (see
 * h264_hdr.h): parameter sets, the first slice header of each picture,
 * POC (8.2.1), reference marking (8.2.5), the initial reference lists
 * (8.2.4.2) and output order. Section numbers are ITU-T H.264 (08/2021).
 *
 * Every byte comes from a camera: each count and id is checked against
 * the spec's range (or the arrays' size, whichever is smaller) before it
 * is used, and the bit reader never reads past the NAL unit. */
#include <string.h>

#include "h264_hdr.h"

enum { NAL_SLICE = 1, NAL_IDR = 5, NAL_SPS = 7, NAL_PPS = 8, NAL_EOSEQ = 10 };
enum { SL_P = 0, SL_B = 1, SL_I = 2, SL_SP = 3, SL_SI = 4 };

/* ---- bit reader --------------------------------------------------------- */

/* RBSP bits straight from the NAL unit, emulation prevention bytes dropped
 * as they come: the hardware counts the header's skipped parts after the
 * same removal, so `bits` is the position they are measured in. */
typedef struct {
    const uint8_t *p;
    size_t   len, pos;
    unsigned zeros, cache, left;
    size_t   bits;
    int      err;
} br_t;

static void br_init(br_t *b, const uint8_t *p, size_t len)
{
    memset(b, 0, sizeof *b);
    b->p = p;
    b->len = len;
}

static int br_fill(br_t *b)
{
    if (b->pos >= b->len) { b->err = 1; return 0; }
    unsigned v = b->p[b->pos++];
    if (b->zeros >= 2 && v == 3) {
        b->zeros = 0;
        if (b->pos >= b->len) { b->err = 1; return 0; }
        v = b->p[b->pos++];
    }
    b->zeros = v ? 0 : b->zeros + 1;
    b->cache = v;
    b->left = 8;
    return 1;
}

static uint32_t u(br_t *b, unsigned n)
{
    uint32_t v = 0;
    while (n--) {
        if (b->err || (!b->left && !br_fill(b))) return 0;
        v = v << 1 | ((b->cache >> --b->left) & 1);
        ++b->bits;
    }
    return v;
}

static uint32_t ue(br_t *b)
{
    unsigned lz = 0;
    while (!b->err && u(b, 1) == 0)
        if (++lz > 31) { b->err = 1; return 0; }
    if (b->err) return 0;
    return lz ? (uint32_t)((1u << lz) - 1 + u(b, lz)) : 0;
}

static int32_t se(br_t *b)
{
    uint32_t k = ue(b);
    return (k & 1) ? (int32_t)((k >> 1) + 1) : -(int32_t)(k >> 1);
}

/* more_rbsp_data(): anything before the RBSP's stop bit. The stop bit is
 * the last 1 of the NAL unit (cabac_zero_words never follow a PPS). */
static int more_rbsp(const br_t *b)
{
    size_t end = b->len;
    while (end > 0 && b->p[end - 1] == 0) --end;
    if (!end) return 0;
    unsigned last = b->p[end - 1], stop = 0;
    while (!(last >> stop & 1)) ++stop;
    /* raw bit positions in the NAL unit: the next bit to read, the stop bit */
    size_t next = b->left ? (b->pos - 1) * 8 + (8 - b->left) : b->pos * 8;
    size_t stop_at = (end - 1) * 8 + (7 - stop);
    return next < stop_at;
}

#define UE(dst, max) do { uint32_t v_ = ue(b); if (b->err || v_ > (uint32_t)(max)) return H264_E_STREAM; \
                          (dst) = v_; } while (0)
#define SE(dst, lo, hi) do { int32_t v_ = se(b); if (b->err || v_ < (lo) || v_ > (hi)) return H264_E_STREAM; \
                             (dst) = v_; } while (0)
#define TRY(expr) do { int rc_ = (expr); if (rc_ < 0) return rc_; } while (0)

/* ---- scaling lists (7.3.2.1.1.1, Tables 7-2 to 7-4) --------------------------- */

/* Default_4x4_Intra / _Inter and Default_8x8_Intra / _Inter (Table 7-3,
 * 7-4), by the zig-zag index the lists are coded in. */
static const uint8_t k_def4[2][16] = {
    { 6, 13, 13, 20, 20, 20, 28, 28, 28, 28, 32, 32, 32, 37, 37, 42 },
    { 10, 14, 14, 20, 20, 20, 24, 24, 24, 24, 27, 27, 27, 30, 30, 34 },
};
static const uint8_t k_def8[2][64] = {
    { 6, 10, 10, 13, 11, 13, 16, 16, 16, 16, 18, 18, 18, 18, 18, 23, 23, 23, 23, 23, 23, 25, 25, 25, 25, 25,
      25, 25, 27, 27, 27, 27, 27, 27, 27, 27, 29, 29, 29, 29, 29, 29, 29, 31, 31, 31, 31, 31, 31, 33, 33, 33,
      33, 33, 36, 36, 36, 36, 38, 38, 38, 40, 40, 42 },
    { 9, 13, 13, 15, 13, 15, 17, 17, 17, 17, 19, 19, 19, 19, 19, 21, 21, 21, 21, 21, 21, 22, 22, 22, 22, 22,
      22, 22, 24, 24, 24, 24, 24, 24, 24, 24, 25, 25, 25, 25, 25, 25, 25, 27, 27, 27, 27, 27, 27, 28, 28, 28,
      28, 28, 30, 30, 30, 30, 32, 32, 32, 33, 33, 35 },
};

/* One scaling_list(): 0 coded, 1 "use the default" (useDefaultScalingMatrixFlag) */
static int parse_list(br_t *b, uint8_t *list, unsigned n, int *use_default)
{
    int last = 8, next = 8;
    *use_default = 0;
    for (unsigned j = 0; j < n; ++j) {
        if (next) {
            int32_t d;
            SE(d, -128, 127);
            next = (last + d + 256) % 256;
            if (j == 0 && next == 0) { *use_default = 1; return 0; }
        }
        list[j] = (uint8_t)(next ? next : last);
        last = list[j];
    }
    return 0;
}

/* The lists of an SPS (fall-back rule A) or a PPS (rule B, `seq` the SPS's
 * lists in force): present[i] says which were coded. */
static int parse_matrix(br_t *b, unsigned n_lists, uint8_t l4[6][16], uint8_t l8[2][64], uint8_t present[8],
                        const uint8_t (*seq4)[16], const uint8_t (*seq8)[64])
{
    for (unsigned i = 0; i < 8; ++i) {
        present[i] = i < n_lists ? (uint8_t)u(b, 1) : 0;
        if (b->err) return H264_E_STREAM;
        int def = 0;
        if (present[i]) TRY(i < 6 ? parse_list(b, l4[i], 16, &def) : parse_list(b, l8[i - 6], 64, &def));
        if (present[i] && !def) continue;
        if (present[i] && def) {
            if (i < 6) memcpy(l4[i], k_def4[i >= 3], 16);
            else memcpy(l8[i - 6], k_def8[i - 6], 64);
            continue;
        }
        /* not coded: the fall-back */
        if (i == 0 || i == 3) {
            if (seq4) memcpy(l4[i], seq4[i], 16);
            else memcpy(l4[i], k_def4[i == 3], 16);
        } else if (i < 6) {
            memcpy(l4[i], l4[i - 1], 16);
        } else if (seq8) {
            memcpy(l8[i - 6], seq8[i - 6], 64);
        } else {
            memcpy(l8[i - 6], k_def8[i - 6], 64);
        }
    }
    return 0;
}

static void flat(uint8_t l4[6][16], uint8_t l8[2][64])
{
    memset(l4, 16, 6 * 16);
    memset(l8, 16, 2 * 64);
}

/* ---- SPS (7.3.2.1) ---------------------------------------------------------- */

static int skip_hrd(br_t *b)
{
    unsigned cnt;
    UE(cnt, 31);
    u(b, 8);                                        /* bit_rate_scale, cpb_size_scale */
    for (unsigned i = 0; i <= cnt; ++i) {
        ue(b);
        ue(b);
        u(b, 1);
    }
    u(b, 20);                                       /* the four delay lengths */
    return b->err ? H264_E_STREAM : 0;
}

/* The VUI as far as bitstream_restriction (E.1.1). */
static int parse_vui(br_t *b, h264_sps_t *s, int *have_restriction)
{
    *have_restriction = 0;
    if (u(b, 1) && u(b, 8) == 255) u(b, 32);       /* aspect_ratio_idc, Extended_SAR */
    if (u(b, 1)) u(b, 1);                           /* overscan */
    if (u(b, 1)) {                                  /* video_signal_type */
        u(b, 4);
        if (u(b, 1)) u(b, 24);
    }
    if (u(b, 1)) { ue(b); ue(b); }                  /* chroma_loc_info */
    if (u(b, 1)) { u(b, 32); u(b, 32); u(b, 1); }   /* timing_info */
    unsigned nal_hrd = u(b, 1);
    if (nal_hrd) TRY(skip_hrd(b));
    unsigned vcl_hrd = u(b, 1);
    if (vcl_hrd) TRY(skip_hrd(b));
    if (nal_hrd || vcl_hrd) u(b, 1);                /* low_delay_hrd_flag */
    u(b, 1);                                        /* pic_struct_present_flag */
    if (u(b, 1)) {                                  /* bitstream_restriction_flag */
        u(b, 1);
        ue(b); ue(b); ue(b); ue(b);
        UE(s->max_num_reorder, 16);
        UE(s->max_dec_frame_buffering, 16);
        *have_restriction = 1;
    }
    return b->err ? H264_E_STREAM : 0;
}

static int parse_sps(br_t *b, h264_sps_t *s)
{
    memset(s, 0, sizeof *s);
    s->profile_idc = u(b, 8);
    unsigned constraints = u(b, 8);
    s->level_idc = u(b, 8);
    UE(s->id, H264_MAX_SPS - 1);
    s->chroma_format_idc = 1;
    s->bit_depth_luma = s->bit_depth_chroma = 8;
    unsigned p = s->profile_idc;
    if (p == 100 || p == 110 || p == 122 || p == 244 || p == 44 || p == 83 || p == 86 || p == 118 || p == 128 ||
        p == 138 || p == 139 || p == 134 || p == 135) {
        UE(s->chroma_format_idc, 3);
        if (s->chroma_format_idc == 3) u(b, 1);     /* separate_colour_plane_flag */
        unsigned d;
        UE(d, 6);
        s->bit_depth_luma = d + 8;
        UE(d, 6);
        s->bit_depth_chroma = d + 8;
        if (u(b, 1)) return H264_E_UNSUPPORTED;     /* qpprime_y_zero_transform_bypass */
        s->scaling_matrix_present = u(b, 1);
        if (s->scaling_matrix_present) {
            uint8_t present[8];
            TRY(parse_matrix(b, s->chroma_format_idc == 3 ? 12 : 8, s->scaling_4x4, s->scaling_8x8, present,
                             NULL, NULL));
        }
    }
    if (!s->scaling_matrix_present) flat(s->scaling_4x4, s->scaling_8x8);
    unsigned v;
    UE(v, 12);
    s->log2_max_frame_num = v + 4;
    UE(s->poc_type, 2);
    if (s->poc_type == 0) {
        UE(v, 12);
        s->log2_max_poc_lsb = v + 4;
    } else if (s->poc_type == 1) {
        s->delta_pic_order_always_zero = u(b, 1);
        SE(s->offset_for_non_ref_pic, -2147483647, 2147483647);
        SE(s->offset_for_top_to_bottom_field, -2147483647, 2147483647);
        UE(s->num_ref_frames_in_poc_cycle, 254);
        for (unsigned i = 0; i < s->num_ref_frames_in_poc_cycle; ++i)
            SE(s->offset_for_ref_frame[i], -2147483647, 2147483647);
    }
    UE(s->max_num_ref_frames, 16);
    s->gaps_in_frame_num_allowed = u(b, 1);
    UE(v, 1023);
    s->width_mbs = v + 1;
    UE(v, 1023);
    s->height_mbs = v + 1;
    unsigned frame_mbs_only = u(b, 1);
    if (!frame_mbs_only) return H264_E_UNSUPPORTED; /* fields, MBAFF */
    s->direct_8x8_inference = u(b, 1);
    s->width = s->width_mbs * 16;
    s->height = s->height_mbs * 16;
    if (u(b, 1)) {                                  /* frame_cropping_flag */
        unsigned l, r, t, bo;
        UE(l, 8192); UE(r, 8192); UE(t, 8192); UE(bo, 8192);
        unsigned cx = s->chroma_format_idc == 1 || s->chroma_format_idc == 2 ? 2 : 1;
        unsigned cy = s->chroma_format_idc == 1 ? 2 : 1;
        s->crop_left = l * cx;
        s->crop_right = r * cx;
        s->crop_top = t * cy;
        s->crop_bottom = bo * cy;
        if (s->crop_left + s->crop_right >= s->width || s->crop_top + s->crop_bottom >= s->height)
            return H264_E_STREAM;
    }
    int have_restriction = 0;
    if (u(b, 1)) TRY(parse_vui(b, s, &have_restriction));
    if (b->err) return H264_E_STREAM;
    if (!have_restriction) {
        /* E.2.1: without bitstream_restriction a decoder may have to wait
         * for the whole DPB. Baseline and the intra profiles never reorder;
         * for the others 0 is taken until a B picture shows up
         * (first_slice), as cameras' main and high streams mostly have none
         * and waiting a DPB's worth of pictures would delay every one. */
        s->max_num_reorder = 0;
        s->max_dec_frame_buffering = s->max_num_ref_frames;
    }
    (void)constraints;
    if (s->chroma_format_idc != 1 || s->bit_depth_luma != 8 || s->bit_depth_chroma != 8)
        return H264_E_UNSUPPORTED;                  /* 8-bit 4:2:0, as the platforms are told */
    s->valid = 1;
    return 0;
}

/* ---- PPS (7.3.2.2) ------------------------------------------------------------ */

static int parse_pps(br_t *b, h264_pps_t *p)
{
    memset(p, 0, sizeof *p);
    UE(p->id, H264_MAX_PPS - 1);
    UE(p->sps_id, H264_MAX_SPS - 1);
    p->entropy_coding_mode = u(b, 1);
    p->bottom_field_pic_order_in_frame_present = u(b, 1);
    unsigned groups;
    UE(groups, 7);
    if (groups) return H264_E_UNSUPPORTED;          /* slice groups (FMO) */
    unsigned v;
    UE(v, 31);
    p->num_ref_idx_l0_default = v + 1;
    UE(v, 31);
    p->num_ref_idx_l1_default = v + 1;
    p->weighted_pred = u(b, 1);
    p->weighted_bipred_idc = u(b, 2);
    if (p->weighted_bipred_idc == 3) return H264_E_STREAM;
    int qp;
    SE(qp, -26, 25);
    p->pic_init_qp = 26 + qp;
    SE(qp, -26, 25);                                /* pic_init_qs */
    SE(p->chroma_qp_index_offset, -12, 12);
    p->second_chroma_qp_index_offset = p->chroma_qp_index_offset;
    p->deblocking_filter_control_present = u(b, 1);
    p->constrained_intra_pred = u(b, 1);
    p->redundant_pic_cnt_present = u(b, 1);
    if (b->err) return H264_E_STREAM;
    if (more_rbsp(b)) {
        p->transform_8x8_mode = u(b, 1);
        p->has_own_lists = (int)u(b, 1);
        if (p->has_own_lists) {
            /* parsed against flat SPS lists for now; resolved at activation */
            TRY(parse_matrix(b, 6 + 2 * p->transform_8x8_mode, p->own_4x4, p->own_8x8, p->own_present, NULL,
                             NULL));
        }
        SE(p->second_chroma_qp_index_offset, -12, 12);
    }
    if (b->err) return H264_E_STREAM;
    p->valid = 1;
    return 0;
}

/* The PPS's lists in force with its SPS (rule B for the lists it lacks). */
static void pps_activate(h264_pps_t *p, const h264_sps_t *s)
{
    p->scaling_matrix_present = s->scaling_matrix_present || p->has_own_lists;
    if (!p->has_own_lists) {
        memcpy(p->scaling_4x4, s->scaling_4x4, sizeof p->scaling_4x4);
        memcpy(p->scaling_8x8, s->scaling_8x8, sizeof p->scaling_8x8);
        return;
    }
    const uint8_t (*seq4)[16] = s->scaling_matrix_present ? (const uint8_t (*)[16])s->scaling_4x4 : NULL;
    const uint8_t (*seq8)[64] = s->scaling_matrix_present ? (const uint8_t (*)[64])s->scaling_8x8 : NULL;
    for (unsigned i = 0; i < 8; ++i) {
        if (p->own_present[i] && i < 6) { memcpy(p->scaling_4x4[i], p->own_4x4[i], 16); continue; }
        if (p->own_present[i]) { memcpy(p->scaling_8x8[i - 6], p->own_8x8[i - 6], 64); continue; }
        if (i == 0 || i == 3) memcpy(p->scaling_4x4[i], seq4 ? seq4[i] : k_def4[i == 3], 16);
        else if (i < 6) memcpy(p->scaling_4x4[i], p->scaling_4x4[i - 1], 16);
        else memcpy(p->scaling_8x8[i - 6], seq8 ? seq8[i - 6] : k_def8[i - 6], 64);
    }
}

/* ---- DPB ----------------------------------------------------------------------- */

static void slot_gc(h264_dpb_t *d)
{
    for (unsigned i = 0; i < d->n_slots; ++i)
        if (d->slot[i].used && !d->slot[i].ref && !d->slot[i].output && (int)i != d->cur) d->slot[i].used = 0;
}

static int free_slot(const h264_dpb_t *d)
{
    for (unsigned i = 0; i < d->n_slots; ++i)
        if (!d->slot[i].used) return (int)i;
    return -1;
}

void h264_init(h264_ctx_t *c, unsigned n_slots)
{
    memset(c, 0, sizeof *c);
    c->dpb.n_slots = n_slots > H264_MAX_DPB ? H264_MAX_DPB : n_slots;
    c->dpb.cur = -1;
    c->dpb.max_lt_idx = -1;
}

void h264_reset(h264_ctx_t *c)
{
    h264_dpb_t *d = &c->dpb;
    unsigned n = d->n_slots;
    memset(d, 0, sizeof *d);
    d->n_slots = n;
    d->cur = -1;
    d->max_lt_idx = -1;
}

static int pic_poc(const h264_dpb_t *d, unsigned i)
{
    return d->slot[i].poc_top < d->slot[i].poc_bottom ? d->slot[i].poc_top : d->slot[i].poc_bottom;
}

int h264_output(h264_ctx_t *c, int flush)
{
    h264_dpb_t *d = &c->dpb;
    unsigned waiting = 0;
    int best = -1;
    for (unsigned i = 0; i < d->n_slots; ++i) {
        if (!d->slot[i].used || !d->slot[i].output) continue;
        ++waiting;
        if (best < 0 || d->slot[i].epoch < d->slot[best].epoch ||
            (d->slot[i].epoch == d->slot[best].epoch && pic_poc(d, i) < pic_poc(d, (unsigned)best)))
            best = (int)i;
    }
    unsigned reorder = c->pic.sps ? c->pic.sps->max_num_reorder : 0;
    if (best < 0 || (!flush && waiting <= reorder)) return -1;
    d->slot[best].output = 0;
    if (!d->slot[best].ref && best != d->cur) d->slot[best].used = 0;
    return best;
}

/* the short-term slot with PicNum n, -1 none */
static int find_short(const h264_dpb_t *d, int32_t n)
{
    for (unsigned i = 0; i < d->n_slots; ++i)
        if (d->slot[i].used && d->slot[i].ref == 1 && (int)i != d->cur && d->slot[i].frame_num_wrap == n)
            return (int)i;
    return -1;
}

static void unmark_long_idx(h264_dpb_t *d, uint32_t idx, int except)
{
    for (unsigned i = 0; i < d->n_slots; ++i)
        if (d->slot[i].used && d->slot[i].ref == 2 && d->slot[i].lt_idx == idx && (int)i != except) d->slot[i].ref = 0;
}

/* 8.2.5.4: the operations of the current picture; *mmco5 set by op 5 */
static void apply_mmco(h264_ctx_t *c, int *cur_long, int *mmco5)
{
    h264_dpb_t *d = &c->dpb;
    int32_t curr_pic_num = (int32_t)c->pic.frame_num;
    for (unsigned k = 0; k < c->mmco.n; ++k) {
        uint32_t a = c->mmco.op[k].a, bb = c->mmco.op[k].b;
        int s;
        switch (c->mmco.op[k].op) {
        case 1:
            s = find_short(d, curr_pic_num - (int32_t)(a + 1));
            if (s >= 0) d->slot[s].ref = 0;
            break;
        case 2:
            for (unsigned i = 0; i < d->n_slots; ++i)
                if (d->slot[i].used && d->slot[i].ref == 2 && d->slot[i].lt_idx == a) d->slot[i].ref = 0;
            break;
        case 3:
            s = find_short(d, curr_pic_num - (int32_t)(a + 1));
            if (s >= 0 && (int)bb <= d->max_lt_idx) {
                unmark_long_idx(d, bb, s);
                d->slot[s].ref = 2;
                d->slot[s].lt_idx = bb;
            }
            break;
        case 4:
            d->max_lt_idx = (int)a - 1;
            for (unsigned i = 0; i < d->n_slots; ++i)
                if (d->slot[i].used && d->slot[i].ref == 2 && (int)d->slot[i].lt_idx > d->max_lt_idx)
                    d->slot[i].ref = 0;
            break;
        case 5:
            for (unsigned i = 0; i < d->n_slots; ++i)
                if ((int)i != d->cur) d->slot[i].ref = 0;
            d->max_lt_idx = -1;
            *mmco5 = 1;
            break;
        case 6:
            if ((int)a <= d->max_lt_idx) {
                unmark_long_idx(d, a, d->cur);
                d->slot[d->cur].lt_idx = a;
                *cur_long = 1;
            }
            break;
        }
    }
}

void h264_done(h264_ctx_t *c, int ok)
{
    h264_dpb_t *d = &c->dpb;
    int cur = d->cur;
    if (cur < 0) return;
    if (!ok) {
        d->slot[cur].used = 0;
        d->slot[cur].ref = 0;
        d->slot[cur].output = 0;
        d->cur = -1;
        h264_reset(c);
        return;
    }
    const h264_pic_t *p = &c->pic;
    const h264_sps_t *s = p->sps;
    int mmco5 = 0, cur_long = 0;
    if (p->nal_ref_idc) {
        if (p->idr) {
            for (unsigned i = 0; i < d->n_slots; ++i)
                if ((int)i != cur) d->slot[i].ref = 0;
            cur_long = (int)c->mmco.idr_long_term;
            d->slot[cur].lt_idx = 0;
            d->max_lt_idx = cur_long ? 0 : -1;
        } else if (c->mmco.adaptive) {
            apply_mmco(c, &cur_long, &mmco5);
        } else {
            /* sliding window (8.2.5.3) */
            unsigned n = 0;
            int oldest = -1;
            for (unsigned i = 0; i < d->n_slots; ++i) {
                if (!d->slot[i].used || !d->slot[i].ref || (int)i == cur) continue;
                ++n;
                if (d->slot[i].ref == 1 &&
                    (oldest < 0 || d->slot[i].frame_num_wrap < d->slot[oldest].frame_num_wrap))
                    oldest = (int)i;
            }
            unsigned max = s->max_num_ref_frames ? s->max_num_ref_frames : 1;
            if (n >= max && oldest >= 0) d->slot[oldest].ref = 0;
        }
        d->slot[cur].ref = cur_long ? 2 : 1;
        /* never more references than the SPS allows, whatever the stream
         * did: the oldest short-term ones go */
        for (;;) {
            unsigned n = 0;
            int oldest = -1;
            for (unsigned i = 0; i < d->n_slots; ++i) {
                if (!d->slot[i].used || !d->slot[i].ref) continue;
                ++n;
                if ((int)i != cur && d->slot[i].ref == 1 &&
                    (oldest < 0 || d->slot[i].frame_num_wrap < d->slot[oldest].frame_num_wrap))
                    oldest = (int)i;
            }
            unsigned max = s->max_num_ref_frames ? s->max_num_ref_frames : 1;
            if (n <= max || oldest < 0) break;
            d->slot[oldest].ref = 0;
        }
    }
    if (mmco5) {
        /* 8.2.1: the picture is as if frame_num 0, POC from 0; whatever
         * waits for output goes before it */
        int32_t t = d->slot[cur].poc_top < d->slot[cur].poc_bottom ? d->slot[cur].poc_top : d->slot[cur].poc_bottom;
        d->slot[cur].poc_top -= t;
        d->slot[cur].poc_bottom -= t;
        d->slot[cur].frame_num = 0;
        d->slot[cur].frame_num_wrap = 0;
        d->slot[cur].epoch = ++d->epoch;
    }
    /* the previous picture's values for the next POC (8.2.1) */
    d->prev_frame_num = mmco5 ? 0 : p->frame_num;
    d->prev_mmco5 = mmco5;
    if (p->nal_ref_idc) {
        d->prev_ref_frame_num = mmco5 ? 0 : p->frame_num;
        if (mmco5) {
            d->prev_poc_msb = 0;
            d->prev_poc_lsb = d->slot[cur].poc_top;
        } else {
            d->prev_poc_msb = d->prev_poc_msb_cur;
            d->prev_poc_lsb = (int32_t)d->prev_poc_lsb_cur;
        }
    }
    if (mmco5) d->prev_frame_num_offset = 0;
    else d->prev_frame_num_offset = d->frame_num_offset_cur;
    d->slot[cur].output = 1;
    d->cur = -1;
    slot_gc(d);
}

/* ---- the first slice of a picture (7.3.3) --------------------------------------- */

static int skip_list_mod(br_t *b)
{
    if (!u(b, 1)) return 0;                         /* ref_pic_list_modification_flag_lX */
    for (unsigned n = 0; n < 33; ++n) {
        unsigned idc;
        UE(idc, 5);
        if (idc == 3) return 0;
        if (idc > 5) return H264_E_STREAM;
        if (idc >= 4) return H264_E_UNSUPPORTED;    /* MVC's */
        ue(b);
    }
    return H264_E_STREAM;
}

static int skip_weights(br_t *b, unsigned n, int chroma)
{
    for (unsigned i = 0; i < n; ++i) {
        if (u(b, 1)) { se(b); se(b); }
        if (chroma && u(b, 1)) { se(b); se(b); se(b); se(b); }
    }
    return b->err ? H264_E_STREAM : 0;
}

/* POC (8.2.1) of the picture being started; the values the next picture
 * takes from it stay in the dpb until h264_done(). */
static void derive_poc(h264_ctx_t *c, h264_pic_t *pic, uint32_t poc_lsb, int32_t delta_bottom, const int32_t delta[2])
{
    h264_dpb_t *d = &c->dpb;
    const h264_sps_t *s = pic->sps;
    uint32_t max_frame_num = 1u << s->log2_max_frame_num;
    if (s->poc_type == 0) {
        int32_t prev_msb = pic->idr ? 0 : d->prev_poc_msb, prev_lsb = pic->idr ? 0 : d->prev_poc_lsb;
        int32_t max_lsb = (int32_t)(1u << s->log2_max_poc_lsb), msb;
        int32_t lsb = (int32_t)poc_lsb;
        if (lsb < prev_lsb && prev_lsb - lsb >= max_lsb / 2) msb = prev_msb + max_lsb;
        else if (lsb > prev_lsb && lsb - prev_lsb > max_lsb / 2) msb = prev_msb - max_lsb;
        else msb = prev_msb;
        pic->poc_top = msb + lsb;
        pic->poc_bottom = pic->poc_top + delta_bottom;
        d->prev_poc_msb_cur = msb;
        d->prev_poc_lsb_cur = poc_lsb;
        d->frame_num_offset_cur = 0;
        return;
    }
    int32_t prev_off = d->prev_mmco5 ? 0 : d->prev_frame_num_offset, off;
    if (pic->idr) off = 0;
    else if (d->prev_frame_num > pic->frame_num) off = prev_off + (int32_t)max_frame_num;
    else off = prev_off;
    d->frame_num_offset_cur = off;
    if (s->poc_type == 2) {
        int32_t t = pic->idr ? 0 : pic->nal_ref_idc ? 2 * (off + (int32_t)pic->frame_num)
                                                    : 2 * (off + (int32_t)pic->frame_num) - 1;
        pic->poc_top = pic->poc_bottom = t;
        return;
    }
    /* type 1 */
    int32_t abs_fn = s->num_ref_frames_in_poc_cycle ? off + (int32_t)pic->frame_num : 0;
    if (!pic->nal_ref_idc && abs_fn > 0) --abs_fn;
    int32_t expected = 0;
    if (abs_fn > 0) {
        int32_t delta_cycle = 0;
        for (unsigned i = 0; i < s->num_ref_frames_in_poc_cycle; ++i) delta_cycle += s->offset_for_ref_frame[i];
        int32_t cnt = (abs_fn - 1) / (int32_t)s->num_ref_frames_in_poc_cycle;
        int32_t in = (abs_fn - 1) % (int32_t)s->num_ref_frames_in_poc_cycle;
        expected = cnt * delta_cycle;
        for (int32_t i = 0; i <= in; ++i) expected += s->offset_for_ref_frame[i];
    }
    if (!pic->nal_ref_idc) expected += s->offset_for_non_ref_pic;
    pic->poc_top = expected + delta[0];
    pic->poc_bottom = pic->poc_top + s->offset_for_top_to_bottom_field + delta[1];
}

/* The initial lists (8.2.4.2.1, 8.2.4.2.3) as slot numbers. */
static void init_lists(h264_ctx_t *c, h264_pic_t *pic)
{
    h264_dpb_t *d = &c->dpb;
    uint8_t st[16], lt[16];
    unsigned ns = 0, nl = 0;
    for (unsigned i = 0; i < d->n_slots; ++i) {
        if (!d->slot[i].used || (int)i == d->cur) continue;
        if (d->slot[i].ref == 1) st[ns++] = (uint8_t)i;
        else if (d->slot[i].ref == 2) lt[nl++] = (uint8_t)i;
    }
    /* long-term by ascending LongTermPicNum */
    for (unsigned i = 1; i < nl; ++i)
        for (unsigned j = i; j > 0 && d->slot[lt[j]].lt_idx < d->slot[lt[j - 1]].lt_idx; --j) {
            uint8_t t = lt[j]; lt[j] = lt[j - 1]; lt[j - 1] = t;
        }
    /* P: short-term by descending PicNum */
    uint8_t ps[16];
    memcpy(ps, st, ns);
    for (unsigned i = 1; i < ns; ++i)
        for (unsigned j = i; j > 0 && d->slot[ps[j]].frame_num_wrap > d->slot[ps[j - 1]].frame_num_wrap; --j) {
            uint8_t t = ps[j]; ps[j] = ps[j - 1]; ps[j - 1] = t;
        }
    pic->n_list_p = 0;
    for (unsigned i = 0; i < ns; ++i) pic->list_p[pic->n_list_p++] = ps[i];
    for (unsigned i = 0; i < nl; ++i) pic->list_p[pic->n_list_p++] = lt[i];
    /* B: by POC around the current picture's */
    uint8_t before[16], after[16];
    unsigned nb = 0, na = 0;
    for (unsigned i = 0; i < ns; ++i) {
        if (pic_poc(d, st[i]) < pic->poc) before[nb++] = st[i];
        else after[na++] = st[i];
    }
    for (unsigned i = 1; i < nb; ++i)
        for (unsigned j = i; j > 0 && pic_poc(d, before[j]) > pic_poc(d, before[j - 1]); --j) {
            uint8_t t = before[j]; before[j] = before[j - 1]; before[j - 1] = t;
        }
    for (unsigned i = 1; i < na; ++i)
        for (unsigned j = i; j > 0 && pic_poc(d, after[j]) < pic_poc(d, after[j - 1]); --j) {
            uint8_t t = after[j]; after[j] = after[j - 1]; after[j - 1] = t;
        }
    unsigned n = 0;
    for (unsigned i = 0; i < nb; ++i) pic->list_b0[n++] = before[i];
    for (unsigned i = 0; i < na; ++i) pic->list_b0[n++] = after[i];
    for (unsigned i = 0; i < nl; ++i) pic->list_b0[n++] = lt[i];
    n = 0;
    for (unsigned i = 0; i < na; ++i) pic->list_b1[n++] = after[i];
    for (unsigned i = 0; i < nb; ++i) pic->list_b1[n++] = before[i];
    for (unsigned i = 0; i < nl; ++i) pic->list_b1[n++] = lt[i];
    pic->n_list_b = n;
    if (n > 1 && !memcmp(pic->list_b0, pic->list_b1, n)) {
        uint8_t t = pic->list_b1[0]; pic->list_b1[0] = pic->list_b1[1]; pic->list_b1[1] = t;
    }
}

static int first_slice(h264_ctx_t *c, br_t *b, unsigned nal_type, unsigned ref_idc)
{
    h264_pic_t pic;
    memset(&pic, 0, sizeof pic);
    pic.nal_ref_idc = ref_idc;
    pic.idr = nal_type == NAL_IDR;
    ue(b);                                          /* first_mb_in_slice: 0, checked by the caller */
    unsigned st;
    UE(st, 9);
    pic.slice_type = st % 5;
    if (pic.slice_type == SL_SP || pic.slice_type == SL_SI) return H264_E_UNSUPPORTED;
    if (pic.idr && pic.slice_type != SL_I) return H264_E_STREAM;
    UE(pic.pps_id, H264_MAX_PPS - 1);
    h264_pps_t *pp = &c->pps[pic.pps_id];
    if (!pp->valid) return H264_E_MISSING;
    const h264_sps_t *s = &c->sps[pp->sps_id];
    if (!s->valid) return H264_E_MISSING;
    pps_activate(pp, s);
    pic.pps = pp;
    pic.sps = s;
    pic.frame_num = u(b, s->log2_max_frame_num);
    if (pic.idr) UE(pic.idr_pic_id, 65535);
    size_t at = b->bits;
    uint32_t poc_lsb = 0;
    int32_t delta_bottom = 0, delta[2] = { 0, 0 };
    if (s->poc_type == 0) {
        poc_lsb = u(b, s->log2_max_poc_lsb);
        if (pp->bottom_field_pic_order_in_frame_present) delta_bottom = se(b);
    }
    if (s->poc_type == 1 && !s->delta_pic_order_always_zero) {
        delta[0] = se(b);
        if (pp->bottom_field_pic_order_in_frame_present) delta[1] = se(b);
    }
    pic.poc_bits = (unsigned)(b->bits - at);
    if (pp->redundant_pic_cnt_present) ue(b);
    if (pic.slice_type == SL_B) u(b, 1);            /* direct_spatial_mv_pred_flag */
    pic.num_ref_idx_l0 = pp->num_ref_idx_l0_default;
    pic.num_ref_idx_l1 = pp->num_ref_idx_l1_default;
    if (pic.slice_type == SL_P || pic.slice_type == SL_B) {
        if (u(b, 1)) {                              /* num_ref_idx_active_override_flag */
            unsigned v;
            UE(v, 31);
            pic.num_ref_idx_l0 = v + 1;
            if (pic.slice_type == SL_B) {
                UE(v, 31);
                pic.num_ref_idx_l1 = v + 1;
            }
        }
        TRY(skip_list_mod(b));
        if (pic.slice_type == SL_B) TRY(skip_list_mod(b));
    }
    if ((pp->weighted_pred && pic.slice_type == SL_P) || (pp->weighted_bipred_idc == 1 && pic.slice_type == SL_B)) {
        ue(b);                                      /* luma_log2_weight_denom */
        ue(b);                                      /* chroma_log2_weight_denom (4:2:0) */
        TRY(skip_weights(b, pic.num_ref_idx_l0, 1));
        if (pic.slice_type == SL_B) TRY(skip_weights(b, pic.num_ref_idx_l1, 1));
    }
    h264_mmco_t mm;
    memset(&mm, 0, sizeof mm);
    at = b->bits;
    if (ref_idc) {
        if (pic.idr) {
            mm.no_output_of_prior_pics = u(b, 1);
            mm.idr_long_term = u(b, 1);
        } else if ((mm.adaptive = u(b, 1)) != 0) {
            for (;;) {
                unsigned op;
                UE(op, 6);
                if (!op) break;
                if (mm.n == sizeof mm.op / sizeof mm.op[0]) return H264_E_STREAM;
                mm.op[mm.n].op = (uint8_t)op;
                if (op == 1 || op == 3) mm.op[mm.n].a = ue(b);         /* difference_of_pic_nums_minus1 */
                if (op == 2) mm.op[mm.n].a = ue(b);                     /* long_term_pic_num */
                if (op == 3) mm.op[mm.n].b = ue(b);                     /* long_term_frame_idx */
                if (op == 6) mm.op[mm.n].a = ue(b);
                if (op == 4) mm.op[mm.n].a = ue(b);                     /* max_long_term_frame_idx_plus1 */
                if (b->err) return H264_E_STREAM;
                ++mm.n;
            }
        }
    }
    pic.marking_bits = (unsigned)(b->bits - at);
    if (b->err) return H264_E_STREAM;

    h264_dpb_t *d = &c->dpb;
    if (!pic.idr && !d->have_idr) return H264_SKIP;
    if (pic.idr) {
        if (mm.no_output_of_prior_pics)
            for (unsigned i = 0; i < d->n_slots; ++i) d->slot[i].output = 0;
        for (unsigned i = 0; i < d->n_slots; ++i) d->slot[i].ref = 0;
        d->have_idr = 1;
        ++d->epoch;
        d->max_lt_idx = -1;
    } else {
        /* a gap in frame_num. Where the SPS forbids one it is a loss: the
         * decoder waits for the next IDR rather than predict from what is
         * not there. Where it allows one (gaps_in_frame_num_allowed, a
         * stream thinned on purpose) the gap's "non-existing" frames would
         * take places in the reference lists (8.2.5.2), which are not made
         * here: such a stream is refused, for the camera's other one,
         * rather than frozen until each IDR. */
        uint32_t max_fn = 1u << s->log2_max_frame_num;
        if (pic.frame_num != d->prev_ref_frame_num && pic.frame_num != (d->prev_ref_frame_num + 1) % max_fn)
            return s->gaps_in_frame_num_allowed ? H264_E_UNSUPPORTED : H264_E_NOREF;
    }
    /* FrameNumWrap of the short-term references (8.2.4.1) */
    uint32_t max_fn = 1u << s->log2_max_frame_num;
    for (unsigned i = 0; i < d->n_slots; ++i)
        if (d->slot[i].used && d->slot[i].ref == 1)
            d->slot[i].frame_num_wrap = d->slot[i].frame_num > pic.frame_num
                                            ? (int32_t)d->slot[i].frame_num - (int32_t)max_fn
                                            : (int32_t)d->slot[i].frame_num;
    derive_poc(c, &pic, poc_lsb, delta_bottom, delta);
    pic.poc = pic.poc_top < pic.poc_bottom ? pic.poc_top : pic.poc_bottom;
    if (pic.slice_type == SL_B && !s->max_num_reorder) {
        /* a B picture with no bitstream_restriction: reorder as far as the
         * references go (parse_sps) */
        h264_sps_t *sw = &c->sps[pp->sps_id];
        sw->max_num_reorder = s->max_num_ref_frames ? s->max_num_ref_frames : 1;
    }
    slot_gc(d);
    int slot = free_slot(d);
    if (slot < 0) {
        /* no room: whatever waits for output goes, oldest first */
        int o;
        while (slot < 0 && (o = h264_output(c, 1)) >= 0) slot = free_slot(d);
        if (slot < 0) return H264_E_STREAM;
    }
    d->cur = slot;
    d->slot[slot].used = 1;
    d->slot[slot].ref = 0;
    d->slot[slot].output = 0;
    d->slot[slot].missing = 0;
    d->slot[slot].epoch = d->epoch;
    d->slot[slot].frame_num = pic.frame_num;
    d->slot[slot].frame_num_wrap = (int32_t)pic.frame_num;
    d->slot[slot].poc_top = pic.poc_top;
    d->slot[slot].poc_bottom = pic.poc_bottom;
    init_lists(c, &pic);
    if (pic.slice_type != SL_I && !pic.n_list_p) {
        d->slot[slot].used = 0;
        d->cur = -1;
        return H264_E_NOREF;
    }
    c->pic = pic;
    c->mmco = mm;
    return H264_PICTURE;
}

int h264_nal(h264_ctx_t *c, const uint8_t *nal, size_t len)
{
    if (len < 2 || (nal[0] & 0x80)) return H264_E_STREAM;
    unsigned type = nal[0] & 0x1f, ref_idc = nal[0] >> 5 & 3;
    br_t br, *b = &br;
    br_init(b, nal + 1, len - 1);
    switch (type) {
    case NAL_SPS: {
        h264_sps_t s;
        int rc = parse_sps(b, &s);
        if (rc == H264_E_UNSUPPORTED) {
            /* known to be refused: its pictures are refused too */
            unsigned id = s.id < H264_MAX_SPS ? s.id : 0;
            c->sps[id].valid = 0;
            return rc;
        }
        if (rc < 0) return rc;
        c->sps[s.id] = s;
        return H264_OK;
    }
    case NAL_PPS: {
        h264_pps_t p;
        int rc = parse_pps(b, &p);
        if (rc < 0) return rc;
        c->pps[p.id] = p;
        return H264_OK;
    }
    case NAL_SLICE:
    case NAL_IDR: {
        br_t peek = br;
        if (ue(&peek) != 0 || peek.err) return H264_OK;   /* a later slice of the picture */
        if (c->dpb.cur >= 0) h264_done(c, 1);       /* the previous picture counted decoded */
        return first_slice(c, b, type, ref_idc);
    }
    case 14: case 15: case 20:                      /* SVC / MVC */
        return H264_E_UNSUPPORTED;
    default:
        return H264_OK;                             /* SEI, AUD, end of sequence, filler, ... */
    }
}
