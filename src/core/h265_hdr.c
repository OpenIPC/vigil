/* SPDX-License-Identifier: GPL-3.0-or-later */
/* h265_hdr.c — the stream side of a stateless H.265 decoder (see
 * h265_hdr.h): parameter sets, the first slice segment header of each
 * picture, POC (8.3.1), the reference picture set and the DPB's marking
 * (8.3.2) and output order (C.5.2). Section numbers are ITU-T H.265 (V10).
 *
 * Every byte comes from a camera: each count and id is checked against
 * the spec's range (or the arrays' size, whichever is smaller) before it
 * is used, and the bit reader never reads past the NAL unit. */
#include <string.h>

#include "h265_hdr.h"

/* NAL unit types (Table 7-1) */
enum {
    NAL_RADL_N = 6, NAL_RADL_R = 7, NAL_RASL_N = 8, NAL_RASL_R = 9,
    NAL_BLA_W_LP = 16, NAL_IDR_W_RADL = 19, NAL_IDR_N_LP = 20, NAL_CRA = 21,
    NAL_VPS = 32, NAL_SPS = 33, NAL_PPS = 34, NAL_EOS = 36, NAL_EOB = 37,
};

/* ---- bit reader ------------------------------------------------------- */

/* Reads RBSP bits straight from the NAL unit, dropping emulation
 * prevention bytes as it goes: a slice is far longer than its header,
 * and the hardware counts header bits after the same removal, so `bits`
 * is the position the skip lengths are measured in. */
typedef struct {
    const uint8_t *p;
    size_t   len, pos;              /* next byte of the NAL unit */
    unsigned zeros;                 /* zero bytes just read */
    unsigned cache, left;           /* the byte being read, its bits not yet read */
    size_t   bits;                  /* RBSP bits read */
    int      err;                   /* read past the end */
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

/* Ceil(Log2(n)), the width of an index into n entries */
static unsigned ceil_log2(unsigned n)
{
    unsigned l = 0;
    while (l < 32 && (1u << l) < n) ++l;
    return l;
}

/* A value read with its allowed range; out of it, or past the end, the
 * unit is malformed. */
#define UE(dst, max) do { uint32_t v_ = ue(b); if (b->err || v_ > (uint32_t)(max)) return H265_E_STREAM; \
                          (dst) = v_; } while (0)
#define SE(dst, lo, hi) do { int32_t v_ = se(b); if (b->err || v_ < (lo) || v_ > (hi)) return H265_E_STREAM; \
                             (dst) = v_; } while (0)
#define TRY(expr) do { int rc_ = (expr); if (rc_ < 0) return rc_; } while (0)

/* ---- profile_tier_level (7.3.3) --------------------------------------- */

static int parse_ptl(br_t *b, unsigned max_sub, h265_sps_t *s)
{
    u(b, 2);                                        /* general_profile_space */
    s->tier = u(b, 1);
    s->profile_idc = u(b, 5);
    u(b, 32);                                       /* compatibility flags */
    u(b, 16);                                       /* source flags, constraint flags: 48 bits */
    u(b, 32);
    s->level_idc = u(b, 8);
    uint8_t prof[8] = { 0 }, lvl[8] = { 0 };
    for (unsigned i = 0; i < max_sub; ++i) {
        prof[i] = (uint8_t)u(b, 1);
        lvl[i] = (uint8_t)u(b, 1);
    }
    if (max_sub > 0)
        for (unsigned i = max_sub; i < 8; ++i) u(b, 2);   /* reserved_zero_2bits */
    for (unsigned i = 0; i < max_sub; ++i) {
        if (prof[i]) { u(b, 32); u(b, 32); u(b, 24); }    /* 88 bits */
        if (lvl[i]) u(b, 8);
    }
    return b->err ? H265_E_STREAM : 0;
}

/* ---- scaling lists (7.3.4, 7.4.5) ------------------------------------- */

/* Table 7-6: the default 8x8 lists in coded (up-right diagonal) order,
 * the order they are stored in; sizes 16x16 and 32x32 use the same. */
static const uint8_t k_sl_intra[64] = {
    16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 17, 16, 17, 16, 17, 18,
    17, 18, 18, 17, 18, 21, 19, 20, 21, 20, 19, 21, 24, 22, 22, 24,
    24, 22, 22, 24, 25, 25, 27, 30, 27, 25, 25, 29, 31, 35, 35, 31,
    29, 36, 41, 44, 41, 36, 47, 54, 54, 47, 65, 70, 65, 88, 88, 115,
};
static const uint8_t k_sl_inter[64] = {
    16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 17, 17, 17, 17, 17, 18,
    18, 18, 18, 18, 18, 20, 20, 20, 20, 20, 20, 20, 24, 24, 24, 24,
    24, 24, 24, 24, 25, 25, 25, 25, 25, 25, 25, 28, 28, 28, 28, 28,
    28, 33, 33, 33, 33, 33, 41, 41, 41, 41, 54, 54, 54, 71, 71, 91,
};

/* One list as Table 7-5 (4x4: flat 16) or 7-6 has it. */
static void sl_default(uint8_t sl[4][6][64], uint8_t dc[2][6], unsigned size, unsigned m)
{
    if (size == 0) memset(sl[0][m], 16, 64);
    else memcpy(sl[size][m], m < 3 ? k_sl_intra : k_sl_inter, 64);
    if (size >= 2) dc[size - 2][m] = 16;
}

static void sl_defaults(uint8_t sl[4][6][64], uint8_t dc[2][6])
{
    for (unsigned size = 0; size < 4; ++size)
        for (unsigned m = 0; m < 6; ++m) sl_default(sl, dc, size, m);
}

static int parse_scaling_lists(br_t *b, uint8_t sl[4][6][64], uint8_t dc[2][6])
{
    sl_defaults(sl, dc);
    for (unsigned size = 0; size < 4; ++size) {
        unsigned step = size == 3 ? 3 : 1;
        for (unsigned m = 0; m < 6; m += step) {
            if (!u(b, 1)) {                         /* scaling_list_pred_mode_flag */
                unsigned delta;
                UE(delta, m / step);                /* scaling_list_pred_matrix_id_delta */
                if (!delta) {
                    sl_default(sl, dc, size, m);
                } else {
                    unsigned ref = m - delta * step;
                    memcpy(sl[size][m], sl[size][ref], 64);
                    if (size >= 2) dc[size - 2][m] = dc[size - 2][ref];
                }
                continue;
            }
            int next = 8;
            unsigned n = size == 0 ? 16 : 64;
            if (size >= 2) {
                int d;
                SE(d, -7, 247);                     /* scaling_list_dc_coef_minus8 */
                next = d + 8;
                dc[size - 2][m] = (uint8_t)next;
            }
            for (unsigned i = 0; i < n; ++i) {
                int d;
                SE(d, -128, 127);                   /* scaling_list_delta_coef */
                next = (next + d + 256) % 256;
                /* A zero factor would make the hardware divide by zero
                 * in dequantization; the spec forbids it. */
                if (!next) return H265_E_STREAM;
                sl[size][m][i] = (uint8_t)next;
            }
        }
    }
    /* 32x32 chroma lists only exist for 4:4:4 (7.4.5), which is refused;
     * keep them equal to the 16x16 ones so no entry is left undefined. */
    for (unsigned m = 1; m < 6; ++m)
        if (m != 3) {
            memcpy(sl[3][m], sl[2][m], 64);
            dc[1][m] = dc[0][m];
        }
    return 0;
}

/* ---- st_ref_pic_set() (7.3.7, 7.4.8) ---------------------------------- */

/* Set `idx` of `num` (idx == num: the one in a slice header); `sets`
 * are the SPS's, already parsed. */
static int parse_strps(br_t *b, unsigned idx, unsigned num, const h265_strps_t *sets, h265_strps_t *o)
{
    memset(o, 0, sizeof *o);
    if (idx && u(b, 1)) {                           /* inter_ref_pic_set_prediction_flag */
        unsigned di = 0;
        if (idx == num) UE(di, idx - 1);            /* delta_idx_minus1 */
        const h265_strps_t *r = &sets[idx - (di + 1)];
        unsigned sign = u(b, 1), abs_m1;
        UE(abs_m1, 32767);
        int32_t drps = (sign ? -1 : 1) * (int32_t)(abs_m1 + 1);
        unsigned nneg = r->num_negative, npos = r->num_positive, n = nneg + npos;
        uint8_t used[17], use[17];
        for (unsigned j = 0; j <= n; ++j) {
            used[j] = (uint8_t)u(b, 1);             /* used_by_curr_pic_flag */
            use[j] = used[j] ? 1 : (uint8_t)u(b, 1); /* use_delta_flag */
        }
        if (b->err) return H265_E_STREAM;
        /* (7-61): the reference set's pictures moved by deltaRps, those
         * before the current picture in decreasing order... */
        unsigned i = 0;
#define PUT(arr, us, val, flag) do { if (i >= 16) return H265_E_STREAM; \
                                     o->arr[i] = (val); o->us[i++] = (flag); } while (0)
        for (int j = (int)npos - 1; j >= 0; --j) {
            int32_t d = r->delta_poc_s1[j] + drps;
            if (d < 0 && use[nneg + (unsigned)j]) PUT(delta_poc_s0, used_s0, d, used[nneg + (unsigned)j]);
        }
        if (drps < 0 && use[n]) PUT(delta_poc_s0, used_s0, drps, used[n]);
        for (unsigned j = 0; j < nneg; ++j) {
            int32_t d = r->delta_poc_s0[j] + drps;
            if (d < 0 && use[j]) PUT(delta_poc_s0, used_s0, d, used[j]);
        }
        o->num_negative = (uint8_t)i;
        /* ...and (7-62) those after it in increasing order. */
        i = 0;
        for (int j = (int)nneg - 1; j >= 0; --j) {
            int32_t d = r->delta_poc_s0[j] + drps;
            if (d > 0 && use[j]) PUT(delta_poc_s1, used_s1, d, used[j]);
        }
        if (drps > 0 && use[n]) PUT(delta_poc_s1, used_s1, drps, used[n]);
        for (unsigned j = 0; j < npos; ++j) {
            int32_t d = r->delta_poc_s1[j] + drps;
            if (d > 0 && use[nneg + (unsigned)j]) PUT(delta_poc_s1, used_s1, d, used[nneg + (unsigned)j]);
        }
#undef PUT
        o->num_positive = (uint8_t)i;
        if (o->num_negative + o->num_positive > 16) return H265_E_STREAM;
        return 0;
    }
    unsigned nneg, npos;
    UE(nneg, 16);
    UE(npos, 16);
    if (nneg + npos > 16) return H265_E_STREAM;
    o->num_negative = (uint8_t)nneg;
    o->num_positive = (uint8_t)npos;
    int32_t poc = 0;
    for (unsigned i = 0; i < nneg; ++i) {
        unsigned d;
        UE(d, 32767);                               /* delta_poc_s0_minus1 */
        poc -= (int32_t)d + 1;
        o->delta_poc_s0[i] = poc;
        o->used_s0[i] = (uint8_t)u(b, 1);
    }
    poc = 0;
    for (unsigned i = 0; i < npos; ++i) {
        unsigned d;
        UE(d, 32767);                               /* delta_poc_s1_minus1 */
        poc += (int32_t)d + 1;
        o->delta_poc_s1[i] = poc;
        o->used_s1[i] = (uint8_t)u(b, 1);
    }
    return b->err ? H265_E_STREAM : 0;
}

/* ---- VUI and HRD (E.2.1, E.2.2, E.2.3) -------------------------------- */

/* Nothing in them matters to the decoder, but the SPS's extension flags
 * come after them: they are parsed to be stepped over exactly. */
static int parse_sub_layer_hrd(br_t *b, unsigned cpb_cnt, unsigned sub_pic)
{
    for (unsigned k = 0; k <= cpb_cnt; ++k) {
        ue(b);                                      /* bit_rate_value_minus1 */
        ue(b);                                      /* cpb_size_value_minus1 */
        if (sub_pic) { ue(b); ue(b); }              /* the same per decoding unit */
        u(b, 1);                                    /* cbr_flag */
    }
    return b->err ? H265_E_STREAM : 0;
}

static int parse_hrd(br_t *b, int common, unsigned max_sub)
{
    unsigned nal = 0, vcl = 0, sub_pic = 0;
    if (common) {
        nal = u(b, 1);
        vcl = u(b, 1);
        if (nal || vcl) {
            sub_pic = u(b, 1);
            if (sub_pic) u(b, 8 + 5 + 1 + 5);       /* tick divisor ... dpb_output_delay_du_length */
            u(b, 8);                                /* bit_rate_scale, cpb_size_scale */
            if (sub_pic) u(b, 4);                   /* cpb_size_du_scale */
            u(b, 15);                               /* three delay lengths */
        }
    }
    for (unsigned i = 0; i <= max_sub; ++i) {
        unsigned fixed_within = 1, low_delay = 0, cpb_cnt = 0;
        if (!u(b, 1))                               /* fixed_pic_rate_general_flag */
            fixed_within = u(b, 1);
        if (fixed_within) ue(b);                    /* elemental_duration_in_tc_minus1 */
        else low_delay = u(b, 1);
        if (!low_delay) UE(cpb_cnt, 31);
        if (nal) TRY(parse_sub_layer_hrd(b, cpb_cnt, sub_pic));
        if (vcl) TRY(parse_sub_layer_hrd(b, cpb_cnt, sub_pic));
        if (b->err) return H265_E_STREAM;
    }
    return 0;
}

static int parse_vui(br_t *b, unsigned max_sub)
{
    if (u(b, 1)) {                                  /* aspect_ratio_info_present_flag */
        if (u(b, 8) == 255) u(b, 32);               /* Extended_SAR: sar_width, sar_height */
    }
    if (u(b, 1)) u(b, 1);                           /* overscan */
    if (u(b, 1)) {                                  /* video_signal_type_present_flag */
        u(b, 4);                                    /* video_format, video_full_range_flag */
        if (u(b, 1)) u(b, 24);                      /* colour primaries, transfer, matrix */
    }
    if (u(b, 1)) { ue(b); ue(b); }                  /* chroma sample locations */
    u(b, 3);                                        /* neutral_chroma, field_seq, frame_field_info */
    if (u(b, 1)) { ue(b); ue(b); ue(b); ue(b); }    /* default display window */
    if (u(b, 1)) {                                  /* vui_timing_info_present_flag */
        u(b, 32);
        u(b, 32);
        if (u(b, 1)) ue(b);                         /* num_ticks_poc_diff_one_minus1 */
        if (u(b, 1)) TRY(parse_hrd(b, 1, max_sub));
    }
    if (u(b, 1)) {                                  /* bitstream_restriction_flag */
        u(b, 3);
        for (int i = 0; i < 5; ++i) ue(b);
    }
    return b->err ? H265_E_STREAM : 0;
}

/* ---- SPS (7.3.2.2) ---------------------------------------------------- */

static int parse_sps(br_t *b, h265_sps_t *s)
{
    memset(s, 0, sizeof *s);
    u(b, 4);                                        /* sps_video_parameter_set_id */
    unsigned max_sub = u(b, 3);
    if (max_sub > 6) return H265_E_STREAM;
    u(b, 1);                                        /* sps_temporal_id_nesting_flag */
    TRY(parse_ptl(b, max_sub, s));
    UE(s->id, H265_MAX_SPS - 1);
    UE(s->chroma_format_idc, 3);
    if (s->chroma_format_idc == 3) s->separate_colour_plane = u(b, 1);
    UE(s->width, 16888);                            /* sqrt(8 * MaxLumaPs) of level 6.2 */
    UE(s->height, 16888);
    if (!s->width || !s->height) return H265_E_STREAM;
    unsigned cfa = s->separate_colour_plane ? 0 : s->chroma_format_idc;
    unsigned sw = cfa == 1 || cfa == 2 ? 2 : 1, sh = cfa == 1 ? 2 : 1;
    if (u(b, 1)) {                                  /* conformance_window_flag */
        unsigned l, r, t, bt;
        UE(l, 16888); UE(r, 16888); UE(t, 16888); UE(bt, 16888);
        s->conf_left = l * sw; s->conf_right = r * sw;
        s->conf_top = t * sh; s->conf_bottom = bt * sh;
        if (s->conf_left + s->conf_right >= s->width || s->conf_top + s->conf_bottom >= s->height)
            return H265_E_STREAM;
    }
    unsigned v;
    UE(v, 8); s->bit_depth_luma = v + 8;
    UE(v, 8); s->bit_depth_chroma = v + 8;
    UE(v, 12); s->log2_max_poc_lsb = v + 4;
    unsigned all = u(b, 1);                         /* sps_sub_layer_ordering_info_present_flag */
    /* Only the highest sub-layer's values are kept: vigil decodes every
     * sub-layer, and they are the largest (7.4.3.2.1). */
    for (unsigned i = all ? 0 : max_sub; i <= max_sub; ++i) {
        unsigned dec, reorder;
        UE(dec, H265_MAX_DPB - 1);
        UE(reorder, dec);
        s->max_dec_pic_buffering = dec + 1;
        s->max_num_reorder = reorder;
        s->max_latency_increase = ue(b);
        if (b->err) return H265_E_STREAM;
    }
    UE(v, 3); s->log2_min_cb = v + 3;
    UE(v, 3); s->log2_ctb = s->log2_min_cb + v;
    /* CtbLog2SizeY is 4..6 in every profile (A.3) */
    if (s->log2_ctb < 4 || s->log2_ctb > 6) return H265_E_STREAM;
    if (s->width % (1u << s->log2_min_cb) || s->height % (1u << s->log2_min_cb)) return H265_E_STREAM;
    UE(v, 3); s->log2_min_tb = v + 2;
    if (s->log2_min_tb >= s->log2_min_cb) return H265_E_STREAM;
    UE(v, 3); s->log2_max_tb = s->log2_min_tb + v;
    if (s->log2_max_tb > 5 || s->log2_max_tb > s->log2_ctb) return H265_E_STREAM;
    UE(s->max_transform_hierarchy_depth_inter, s->log2_ctb - s->log2_min_tb);
    UE(s->max_transform_hierarchy_depth_intra, s->log2_ctb - s->log2_min_tb);
    s->scaling_list_enabled = u(b, 1);
    sl_defaults(s->scaling_list, s->scaling_dc);
    if (s->scaling_list_enabled) {
        s->sps_scaling_list_data_present = u(b, 1);
        if (s->sps_scaling_list_data_present) TRY(parse_scaling_lists(b, s->scaling_list, s->scaling_dc));
    } else {
        /* no scaling: every factor 16 (7.4.5, m[x][y] = 16) */
        memset(s->scaling_list, 16, sizeof s->scaling_list);
        memset(s->scaling_dc, 16, sizeof s->scaling_dc);
    }
    s->amp_enabled = u(b, 1);
    s->sao_enabled = u(b, 1);
    s->pcm_enabled = u(b, 1);
    if (s->pcm_enabled) {
        s->pcm_bit_depth_luma = u(b, 4) + 1;
        s->pcm_bit_depth_chroma = u(b, 4) + 1;
        if (s->pcm_bit_depth_luma > s->bit_depth_luma || s->pcm_bit_depth_chroma > s->bit_depth_chroma)
            return H265_E_STREAM;
        UE(v, 2); s->log2_min_pcm_cb = v + 3;
        UE(v, 2); s->log2_max_pcm_cb = s->log2_min_pcm_cb + v;
        if (s->log2_max_pcm_cb > 5 || s->log2_max_pcm_cb > s->log2_ctb || s->log2_min_pcm_cb < s->log2_min_cb)
            return H265_E_STREAM;
        s->pcm_loop_filter_disabled = u(b, 1);
    }
    UE(s->num_short_term_ref_pic_sets, H265_MAX_STRPS);
    for (unsigned i = 0; i < s->num_short_term_ref_pic_sets; ++i)
        TRY(parse_strps(b, i, s->num_short_term_ref_pic_sets, s->st_rps, &s->st_rps[i]));
    s->long_term_ref_pics_present = u(b, 1);
    if (s->long_term_ref_pics_present) {
        UE(s->num_long_term_ref_pics_sps, H265_MAX_LT_SPS);
        for (unsigned i = 0; i < s->num_long_term_ref_pics_sps; ++i) {
            s->lt_ref_pic_poc_lsb_sps[i] = u(b, s->log2_max_poc_lsb);
            s->used_by_curr_pic_lt_sps[i] = (uint8_t)u(b, 1);
        }
    }
    s->temporal_mvp_enabled = u(b, 1);
    s->strong_intra_smoothing_enabled = u(b, 1);
    if (u(b, 1)) TRY(parse_vui(b, max_sub));        /* vui_parameters_present_flag */
    if (b->err) return H265_E_STREAM;
    unsigned ext = u(b, 1) ? u(b, 8) : 0;           /* sps_extension_present_flag, the flags */
    if (b->err) return H265_E_STREAM;
    /* range, multilayer, 3D, SCC (the top four bits); the other four
     * (sps_extension_4bits) only announce extension data to ignore. */
    if (ext & 0xf0) return H265_E_UNSUPPORTED;
    /* What the VC8000D's Main 10 mode decodes: 4:2:0, up to 10 bits. */
    if (s->chroma_format_idc != 1 || s->bit_depth_luma > 10 || s->bit_depth_chroma > 10)
        return H265_E_UNSUPPORTED;
    return 0;
}

/* ---- PPS (7.3.2.3.1) -------------------------------------------------- */

static int parse_pps(br_t *b, h265_pps_t *p)
{
    memset(p, 0, sizeof *p);
    UE(p->id, H265_MAX_PPS - 1);
    UE(p->sps_id, H265_MAX_SPS - 1);
    p->dependent_slice_segments_enabled = u(b, 1);
    p->output_flag_present = u(b, 1);
    p->num_extra_slice_header_bits = u(b, 3);
    p->sign_data_hiding = u(b, 1);
    p->cabac_init_present = u(b, 1);
    unsigned v;
    UE(v, 14); p->num_ref_idx_l0_default = v + 1;
    UE(v, 14); p->num_ref_idx_l1_default = v + 1;
    int qp;
    SE(qp, -(26 + 6 * 8), 25);                      /* -(26 + QpBdOffsetY) at 16 bits */
    p->init_qp = 26 + qp;
    p->constrained_intra_pred = u(b, 1);
    p->transform_skip_enabled = u(b, 1);
    p->cu_qp_delta_enabled = u(b, 1);
    if (p->cu_qp_delta_enabled) UE(p->diff_cu_qp_delta_depth, 3);
    SE(p->cb_qp_offset, -12, 12);
    SE(p->cr_qp_offset, -12, 12);
    p->slice_chroma_qp_offsets_present = u(b, 1);
    p->weighted_pred = u(b, 1);
    p->weighted_bipred = u(b, 1);
    p->transquant_bypass_enabled = u(b, 1);
    p->tiles_enabled = u(b, 1);
    p->entropy_coding_sync_enabled = u(b, 1);
    p->num_tile_columns = p->num_tile_rows = 1;
    p->uniform_spacing = 1;
    p->loop_filter_across_tiles = 1;
    if (p->tiles_enabled) {
        UE(v, H265_MAX_TILES - 1); p->num_tile_columns = v + 1;
        UE(v, H265_MAX_TILES - 1); p->num_tile_rows = v + 1;
        p->uniform_spacing = u(b, 1);
        if (!p->uniform_spacing) {
            /* the last column and row are what is left (6.5.1), worked
             * out when the SPS is known */
            for (unsigned i = 0; i + 1 < p->num_tile_columns; ++i) { UE(v, 1056); p->column_width[i] = v + 1; }
            for (unsigned i = 0; i + 1 < p->num_tile_rows; ++i) { UE(v, 1056); p->row_height[i] = v + 1; }
        }
        p->loop_filter_across_tiles = u(b, 1);
    }
    p->loop_filter_across_slices = u(b, 1);
    p->deblocking_control_present = u(b, 1);
    if (p->deblocking_control_present) {
        p->deblocking_override_enabled = u(b, 1);
        p->pps_deblocking_disabled = u(b, 1);
        if (!p->pps_deblocking_disabled) {
            SE(p->beta_offset_div2, -6, 6);
            SE(p->tc_offset_div2, -6, 6);
        }
    }
    p->scaling_list_data_present = u(b, 1);
    if (p->scaling_list_data_present) TRY(parse_scaling_lists(b, p->scaling_list, p->scaling_dc));
    p->lists_modification_present = u(b, 1);
    UE(v, 4); p->log2_parallel_merge_level = v + 2;
    p->slice_segment_header_extension_present = u(b, 1);
    unsigned ext = u(b, 1) ? u(b, 8) : 0;           /* pps_extension_present_flag, the flags */
    if (b->err) return H265_E_STREAM;
    if (ext & 0xf0) return H265_E_UNSUPPORTED;      /* range, multilayer, 3D, SCC */
    return 0;
}

/* What of a PPS depends on its SPS: the tiles' sizes in CTBs (6.5.1) and
 * the limits set by the CTB size. Run each time a picture uses the PPS,
 * as the SPS may have been replaced since; it gives the same answer
 * every time for the same pair. */
static int pps_activate(h265_pps_t *p, const h265_sps_t *s)
{
    unsigned ctb = 1u << s->log2_ctb;
    unsigned wc = (s->width + ctb - 1) >> s->log2_ctb, hc = (s->height + ctb - 1) >> s->log2_ctb;
    if (p->num_tile_columns > wc || p->num_tile_rows > hc) return H265_E_STREAM;
    if (p->diff_cu_qp_delta_depth > s->log2_ctb - s->log2_min_cb) return H265_E_STREAM;
    if (p->log2_parallel_merge_level > s->log2_ctb) return H265_E_STREAM;
    unsigned nc = p->num_tile_columns, nr = p->num_tile_rows;
    if (p->uniform_spacing) {
        for (unsigned i = 0; i < nc; ++i) p->column_width[i] = (i + 1) * wc / nc - i * wc / nc;
        for (unsigned j = 0; j < nr; ++j) p->row_height[j] = (j + 1) * hc / nr - j * hc / nr;
        return 0;
    }
    unsigned sum = 0;
    for (unsigned i = 0; i + 1 < nc; ++i) sum += p->column_width[i];
    if (sum >= wc) return H265_E_STREAM;
    p->column_width[nc - 1] = wc - sum;
    sum = 0;
    for (unsigned j = 0; j + 1 < nr; ++j) sum += p->row_height[j];
    if (sum >= hc) return H265_E_STREAM;
    p->row_height[nr - 1] = hc - sum;
    return 0;
}

/* ---- the DPB ---------------------------------------------------------- */

/* A slot no reference and no output needs any more is free again. */
static void dpb_gc(h265_dpb_t *d)
{
    for (unsigned i = 0; i < d->n_slots; ++i)
        if (d->slot[i].used && !d->slot[i].ref && !d->slot[i].output && (int)i != d->cur) {
            /* its POC stays readable: h265_output()'s caller still wants it */
            d->slot[i].used = 0;
            d->slot[i].prior = 0;
        }
}

/* The slot waiting for output that goes first: a picture from before an
 * IRAP that restarted decoding goes before any after it (C.5.2.2, the
 * DPB is emptied by bumping), otherwise the smallest POC (C.5.2.4). */
static int dpb_next_out(const h265_dpb_t *d, unsigned *waiting)
{
    int best = -1, prior = 0;
    unsigned n = 0;
    for (unsigned i = 0; i < d->n_slots; ++i) {
        if (!d->slot[i].used || !d->slot[i].output || (int)i == d->cur) continue;
        ++n;
        int p = d->slot[i].prior;
        if (best < 0 || p > prior || (p == prior && d->slot[i].poc < d->slot[best].poc)) {
            best = (int)i;
            prior = p;
        }
    }
    if (waiting) *waiting = n;
    return best;
}

static int dpb_free_slot(const h265_dpb_t *d)
{
    for (unsigned i = 0; i < d->n_slots; ++i)
        if (!d->slot[i].used) return (int)i;
    return -1;
}

void h265_init(h265_ctx_t *c, unsigned n_slots)
{
    memset(c, 0, sizeof *c);
    c->dpb.n_slots = n_slots > H265_MAX_DPB ? H265_MAX_DPB : n_slots;
    c->dpb.cur = -1;
    c->dpb.first_after_eos = 1;
}

void h265_reset(h265_ctx_t *c)
{
    unsigned n = c->dpb.n_slots;
    memset(&c->dpb, 0, sizeof c->dpb);
    memset(&c->pic, 0, sizeof c->pic);
    c->dpb.n_slots = n;
    c->dpb.cur = -1;
    c->dpb.first_after_eos = 1;
}

void h265_done(h265_ctx_t *c, int ok)
{
    h265_dpb_t *d = &c->dpb;
    if (d->cur < 0 || (unsigned)d->cur >= d->n_slots) { d->cur = -1; return; }
    if (ok) {
        /* a decoded picture is a short-term reference until a later
         * picture's RPS says otherwise (8.3.2, 8.1.3) */
        d->slot[d->cur].ref = 1;
    } else {
        memset(&d->slot[d->cur], 0, sizeof d->slot[d->cur]);
        d->have_irap = 0;
    }
    d->cur = -1;
    dpb_gc(d);
}

int h265_output(h265_ctx_t *c, int flush)
{
    h265_dpb_t *d = &c->dpb;
    unsigned waiting;
    int s = dpb_next_out(d, &waiting);
    if (s < 0) return -1;
    if (!flush && !d->slot[s].prior) {
        unsigned reorder = c->pic.sps ? c->pic.sps->max_num_reorder : 0;
        /* C.5.2.3: more pictures waiting than may come before one in
         * output order. Without a free slot for the next picture one is
         * output too (C.5.2.2's "DPB full"), or decoding would stop. */
        if (waiting <= reorder && dpb_free_slot(d) >= 0) return -1;
    }
    d->slot[s].output = 0;
    d->slot[s].prior = 0;
    dpb_gc(d);
    return s;
}

/* ---- slice segment header (7.3.6.1) ----------------------------------- */

typedef struct {
    unsigned n;                                     /* num_long_term_sps + num_long_term_pics */
    uint32_t poc_lsb[16];
    uint8_t  used[16], msb_present[16];
    uint32_t msb_cycle[16];                         /* DeltaPocMsbCycleLt (7-52) */
} lt_set_t;

static int parse_slice(h265_ctx_t *c, br_t *b, h265_pic_t *pic, lt_set_t *lt)
{
    if (pic->irap) pic->no_output_of_prior_pics = u(b, 1);
    UE(pic->pps_id, H265_MAX_PPS - 1);
    h265_pps_t *p = &c->pps[pic->pps_id];
    if (!p->valid) return H265_E_MISSING;
    h265_sps_t *s = &c->sps[p->sps_id];
    if (!s->valid) return (c->sps_refused >> p->sps_id) & 1 ? H265_E_UNSUPPORTED : H265_E_MISSING;
    TRY(pps_activate(p, s));
    pic->sps = s;
    pic->pps = p;
    u(b, p->num_extra_slice_header_bits);           /* slice_reserved_flag */
    UE(pic->slice_type, 2);
    size_t skip_from = b->bits;
    pic->pic_output_flag = p->output_flag_present ? u(b, 1) : 1;
    if (s->separate_colour_plane) pic->colour_plane_id = u(b, 2);
    if (!pic->idr) {
        pic->poc_lsb = u(b, s->log2_max_poc_lsb);
        pic->st_rps_sps_flag = u(b, 1);
        if (b->err) return H265_E_STREAM;
        if (!pic->st_rps_sps_flag) {
            size_t at = b->bits;
            TRY(parse_strps(b, s->num_short_term_ref_pic_sets, s->num_short_term_ref_pic_sets,
                            s->st_rps, &pic->st));
            pic->st_rps_bits = (unsigned)(b->bits - at);
        } else {
            if (!s->num_short_term_ref_pic_sets) return H265_E_STREAM;
            unsigned bits = ceil_log2(s->num_short_term_ref_pic_sets);
            pic->st_rps_idx = u(b, bits);
            if (pic->st_rps_idx >= s->num_short_term_ref_pic_sets) return H265_E_STREAM;
            pic->st = s->st_rps[pic->st_rps_idx];
        }
        size_t lt_from = b->bits;
        if (s->long_term_ref_pics_present) {
            unsigned nsps = 0, npics;
            if (s->num_long_term_ref_pics_sps) UE(nsps, s->num_long_term_ref_pics_sps);
            UE(npics, 16);
            lt->n = nsps + npics;
            if (lt->n + pic->st.num_negative + pic->st.num_positive > 16) return H265_E_STREAM;
            unsigned idx_bits = ceil_log2(s->num_long_term_ref_pics_sps);
            for (unsigned i = 0; i < lt->n; ++i) {
                if (i < nsps) {
                    unsigned idx = s->num_long_term_ref_pics_sps > 1 ? u(b, idx_bits) : 0;
                    if (idx >= s->num_long_term_ref_pics_sps) return H265_E_STREAM;
                    lt->poc_lsb[i] = s->lt_ref_pic_poc_lsb_sps[idx];
                    lt->used[i] = s->used_by_curr_pic_lt_sps[idx];
                } else {
                    lt->poc_lsb[i] = u(b, s->log2_max_poc_lsb);
                    lt->used[i] = (uint8_t)u(b, 1);
                }
                lt->msb_present[i] = (uint8_t)u(b, 1);
                uint32_t cyc = 0;
                if (lt->msb_present[i]) UE(cyc, 1u << (32 - s->log2_max_poc_lsb));
                /* each list's cycles add up from its first entry (7-52) */
                if (i != 0 && i != nsps) cyc += lt->msb_cycle[i - 1];
                if (cyc > 1u << (32 - s->log2_max_poc_lsb)) return H265_E_STREAM;
                lt->msb_cycle[i] = cyc;
            }
            pic->num_lt = lt->n;
        }
        pic->lt_rps_bits = (unsigned)(b->bits - lt_from);
    }
    /* The hardware parses the header itself again from
     * slice_temporal_mvp_enabled_flag on. */
    pic->hdr_skip_bits = (unsigned)(b->bits - skip_from);
    if (!pic->idr && s->temporal_mvp_enabled) pic->slice_temporal_mvp_enabled = u(b, 1);
    if (s->sao_enabled) {
        pic->slice_sao_luma = u(b, 1);
        pic->slice_sao_chroma = u(b, 1);            /* ChromaArrayType is 1 here */
    }
    return b->err ? H265_E_STREAM : 0;
}

/* ---- POC and RPS (8.3.1, 8.3.2) --------------------------------------- */

/* A sub-layer non-reference picture (Table 7-1: the even types up to 14) */
static int is_slnr(unsigned t) { return t <= 14 && !(t & 1); }

/* The RPS's POCs found in the DPB, its marking applied and the current
 * picture given a slot. Nothing changes when a picture the current one
 * uses is missing: the caller gives up on it. */
static int apply_rps(h265_ctx_t *c, h265_pic_t *pic, const lt_set_t *lt)
{
    h265_dpb_t *d = &c->dpb;
    const h265_sps_t *s = pic->sps;
    uint8_t keep[H265_MAX_DPB] = { 0 };             /* 1 short-term, 2 long-term */
    pic->n_st_before = pic->n_st_after = pic->n_lt_curr = pic->n_foll = 0;
    if (!pic->idr) {
        uint32_t max_lsb = 1u << s->log2_max_poc_lsb;
        /* long-term first: a picture named in both is long-term (8.3.2) */
        for (unsigned i = 0; i < lt->n; ++i) {
            int64_t poc = lt->poc_lsb[i];
            if (lt->msb_present[i])
                poc += (int64_t)pic->poc - (int64_t)lt->msb_cycle[i] * max_lsb -
                       (int64_t)((uint32_t)pic->poc & (max_lsb - 1));
            int found = -1;
            for (unsigned k = 0; k < d->n_slots && found < 0; ++k) {
                if (!d->slot[k].used || !d->slot[k].ref || keep[k]) continue;
                int64_t sp = lt->msb_present[i] ? (int64_t)d->slot[k].poc
                                                : (int64_t)((uint32_t)d->slot[k].poc & (max_lsb - 1));
                if (sp == poc) found = (int)k;
            }
            if (found >= 0) keep[found] = 2;
            if (lt->used[i] && !(found < 0 && pic->irap)) {
                if (found < 0) return H265_E_NOREF;
                pic->lt_curr[pic->n_lt_curr++] = (uint8_t)found;
            } else {
                ++pic->n_foll;
            }
        }
        const h265_strps_t *st = &pic->st;
        for (unsigned i = 0; i < (unsigned)st->num_negative + st->num_positive; ++i) {
            int neg = i < st->num_negative;
            unsigned j = neg ? i : i - st->num_negative;
            int64_t poc = (int64_t)pic->poc + (neg ? st->delta_poc_s0[j] : st->delta_poc_s1[j]);
            int used = neg ? st->used_s0[j] : st->used_s1[j];
            int found = -1;
            for (unsigned k = 0; k < d->n_slots && found < 0; ++k)
                if (d->slot[k].used && d->slot[k].ref == 1 && !keep[k] && d->slot[k].poc == poc)
                    found = (int)k;
            if (found >= 0) keep[found] = 1;
            /* An IRAP picture predicts from nothing; a BLA's or a
             * restarting CRA's RPS names pictures that are gone (8.3.3). */
            if (!used || (found < 0 && pic->irap)) { ++pic->n_foll; continue; }
            if (found < 0) return H265_E_NOREF;
            if (neg) pic->st_before[pic->n_st_before++] = (uint8_t)found;
            else pic->st_after[pic->n_st_after++] = (uint8_t)found;
        }
    }
    /* Everything else is no longer a reference; an IDR's RPS is empty, an
     * IRAP that restarts decoding drops them all anyway (8.3.2). */
    for (unsigned k = 0; k < d->n_slots; ++k)
        if (d->slot[k].used) d->slot[k].ref = keep[k];
    dpb_gc(d);
    int cur = dpb_free_slot(d);
    if (cur < 0) {
        /* Every slot is a reference or waits for output: the platform
         * gave fewer slots than the stream needs. Lose the next picture
         * due for output rather than stop decoding. */
        int s2 = dpb_next_out(d, NULL);
        if (s2 < 0 || d->slot[s2].ref) return H265_E_STREAM;
        memset(&d->slot[s2], 0, sizeof d->slot[s2]);
        cur = s2;
    }
    d->cur = cur;
    d->slot[cur].used = 1;
    d->slot[cur].ref = 0;
    d->slot[cur].poc = pic->poc;
    d->slot[cur].output = (uint8_t)pic->pic_output_flag;
    d->slot[cur].prior = 0;
    return 0;
}

static int first_slice(h265_ctx_t *c, br_t *b, unsigned type, unsigned tid)
{
    h265_dpb_t *d = &c->dpb;
    h265_pic_t *pic = &c->pic;
    /* the caller did not say how the previous picture went: it was decoded */
    if (d->cur >= 0) h265_done(c, 1);
    unsigned irap = type >= NAL_BLA_W_LP && type <= NAL_CRA;
    if (!irap && !d->have_irap) return H265_SKIP;
    memset(pic, 0, sizeof *pic);
    pic->nal_type = type;
    pic->temporal_id = tid;
    pic->irap = irap;
    pic->idr = type == NAL_IDR_W_RADL || type == NAL_IDR_N_LP;
    /* NoRaslOutputFlag (8.1.3): IDR and BLA always; a CRA when it is the
     * first picture vigil decodes, or the first after an end of
     * sequence or an error, as its leading pictures may refer to
     * pictures vigil never had. */
    pic->no_rasl_output = irap && (type != NAL_CRA || !d->have_irap || d->first_after_eos);
    lt_set_t lt;
    memset(&lt, 0, sizeof lt);
    TRY(parse_slice(c, b, pic, &lt));
    if ((type == NAL_RASL_N || type == NAL_RASL_R) && d->rasl_skip) return H265_SKIP;

    /* 8.3.1 */
    const h265_sps_t *s = pic->sps;
    uint32_t max_lsb = 1u << s->log2_max_poc_lsb;
    int64_t msb;
    if (irap && pic->no_rasl_output) {
        msb = 0;
    } else {
        int64_t prev_lsb = (uint32_t)d->prev_tid0_poc & (max_lsb - 1);
        int64_t prev_msb = (int64_t)d->prev_tid0_poc - prev_lsb;
        if (pic->poc_lsb < prev_lsb && prev_lsb - pic->poc_lsb >= max_lsb / 2) msb = prev_msb + max_lsb;
        else if (pic->poc_lsb > prev_lsb && pic->poc_lsb - prev_lsb > max_lsb / 2) msb = prev_msb - max_lsb;
        else msb = prev_msb;
    }
    int64_t poc = msb + pic->poc_lsb;
    /* far beyond any stream's life (2^31 pictures without an IDR) */
    if (poc > INT32_MAX - 65536 || poc < INT32_MIN + 65536) return H265_E_STREAM;
    pic->poc = (int32_t)poc;

    if (irap && pic->no_rasl_output) {
        /* C.5.2.2: pictures still to be shown are shown first, or
         * dropped when the stream asks for that */
        for (unsigned k = 0; k < d->n_slots; ++k) {
            if (!d->slot[k].used) continue;
            d->slot[k].ref = 0;
            if (pic->no_output_of_prior_pics) d->slot[k].output = 0;
            else if (d->slot[k].output) d->slot[k].prior = 1;
        }
        dpb_gc(d);
    }
    TRY(apply_rps(c, pic, &lt));

    if (irap) {
        d->have_irap = 1;
        d->first_after_eos = 0;
        d->rasl_skip = (int)pic->no_rasl_output;
    }
    if (tid == 0 && !is_slnr(type) && !(type >= NAL_RADL_N && type <= NAL_RASL_R))
        d->prev_tid0_poc = pic->poc;
    return H265_PICTURE;
}

/* ---- NAL units -------------------------------------------------------- */

static int nal_unit(h265_ctx_t *c, const uint8_t *nal, size_t len)
{
    if (!nal || len < 2) return H265_E_STREAM;
    br_t b;
    br_init(&b, nal, len);
    if (u(&b, 1)) return H265_E_STREAM;             /* forbidden_zero_bit */
    unsigned type = u(&b, 6), layer = u(&b, 6), tid1 = u(&b, 3);
    if (!tid1) return H265_E_STREAM;
    /* Only the base layer is decoded; other layers' units are to be
     * ignored by a single-layer decoder (F.8). */
    if (layer) return H265_OK;
    switch (type) {
    case NAL_SPS: {
        h265_sps_t s;
        int rc = parse_sps(&b, &s);
        if (rc == H265_E_UNSUPPORTED && s.id < H265_MAX_SPS) {
            c->sps[s.id].valid = 0;
            c->sps_refused |= 1u << s.id;
        }
        if (rc < 0) return rc;
        s.valid = 1;
        c->sps[s.id] = s;
        c->sps_refused &= ~(1u << s.id);
        return H265_OK;
    }
    case NAL_PPS: {
        h265_pps_t p;
        int rc = parse_pps(&b, &p);
        if (rc == H265_E_UNSUPPORTED && p.id < H265_MAX_PPS) c->pps[p.id].valid = 0;
        if (rc < 0) return rc;
        p.valid = 1;
        if (c->sps[p.sps_id].valid) pps_activate(&p, &c->sps[p.sps_id]);
        c->pps[p.id] = p;
        return H265_OK;
    }
    case NAL_EOS:
    case NAL_EOB:
        c->dpb.first_after_eos = 1;
        return H265_OK;
    default:
        break;
    }
    /* VCL types decoded: 0..9 and 16..21; the reserved ones are ignored */
    if (!(type <= NAL_RASL_R || (type >= NAL_BLA_W_LP && type <= NAL_CRA))) return H265_OK;
    if (!u(&b, 1)) return b.err ? H265_E_STREAM : H265_OK;   /* first_slice_segment_in_pic_flag */
    return first_slice(c, &b, type, tid1 - 1);
}

int h265_nal(h265_ctx_t *c, const uint8_t *nal, size_t len)
{
    int rc = nal_unit(c, nal, len);
    if (rc < 0) {
        /* the picture is lost: its slot goes, and decoding waits for an
         * IRAP that does not need what came before */
        if (c->dpb.cur >= 0) h265_done(c, 0);
        c->dpb.have_irap = 0;
    }
    return rc;
}
