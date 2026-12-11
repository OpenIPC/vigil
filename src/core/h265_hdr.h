/* SPDX-License-Identifier: GPL-3.0-or-later */
/* h265_hdr.h — what a stateless H.265 decoder needs from the stream that
 * the hardware does not work out itself: the parameter sets in full, the
 * first slice segment header of each picture up to its reference picture
 * set (with the bit lengths the hardware skips), the picture order count
 * and the reference picture set, with a slot of the decoded picture buffer
 * for each picture (ITU-T H.265 (V10) 7.3, 7.4, 8.3.1, 8.3.2).
 *
 * Pure: no platform knowledge. A platform's decoder keeps one h265_ctx_t
 * and one h265_dpb_t per channel, feeds every NAL unit of an access unit
 * to h265_nal(), and when the access unit's first slice has been seen
 * takes the picture (h265_pic_t) and its reference lists to program its
 * hardware. Slot numbers are the platform's buffers: h265_dpb_t says which
 * slot the current picture is decoded into and which slots the references
 * are in; a slot is free again once no reference and no output needs it.
 *
 * Main and Main Still Picture profiles (8-bit 4:2:0; Main 10 is parsed and
 * reported, so a platform may refuse it). Range-extension tools,
 * multi-layer and 3D extensions are refused (H265_E_UNSUPPORTED). */
#ifndef H265_HDR_H
#define H265_HDR_H

#include <stddef.h>
#include <stdint.h>

#define H265_MAX_SPS     16
#define H265_MAX_PPS     64
#define H265_MAX_STRPS   64         /* num_short_term_ref_pic_sets */
#define H265_MAX_DPB     16         /* slots */
#define H265_MAX_LT_SPS  32         /* num_long_term_ref_pics_sps */
#define H265_MAX_TILES   20         /* columns, rows: Main level 6.2's limits */

/* Results of h265_nal(); negative: the NAL unit (or its picture) is not
 * decodable and the decoder must wait for the next IRAP picture. */
enum {
    H265_OK = 0,                    /* consumed (a parameter set, SEI, ...) */
    H265_PICTURE = 1,               /* the first slice of a picture: h265_pic_t filled */
    H265_SKIP = 2,                  /* a picture not to decode (RASL after a CRA that
                                       starts decoding, or before the first IRAP) */
    H265_E_STREAM = -1,             /* malformed */
    H265_E_UNSUPPORTED = -2,        /* a tool or profile outside Main / Main 10 */
    H265_E_MISSING = -3,            /* refers to a parameter set not seen */
    H265_E_NOREF = -4,              /* a picture it predicts from is not in the DPB */
};

/* A short-term reference picture set, resolved (7.4.8): delta POCs from
 * the current picture, negative ones in decreasing order, then positive in
 * increasing order, each with its used_by_curr_pic flag. */
typedef struct {
    uint8_t num_negative, num_positive;
    int32_t delta_poc_s0[16], delta_poc_s1[16];
    uint8_t used_s0[16], used_s1[16];
} h265_strps_t;

typedef struct {
    int      valid;
    unsigned id;
    unsigned profile_idc, level_idc, tier;
    unsigned chroma_format_idc;     /* 1: 4:2:0 */
    unsigned separate_colour_plane;
    unsigned width, height;         /* pic_width/height_in_luma_samples */
    unsigned conf_left, conf_right, conf_top, conf_bottom;  /* in luma samples */
    unsigned bit_depth_luma, bit_depth_chroma;              /* 8..16 */
    unsigned log2_max_poc_lsb;
    unsigned max_dec_pic_buffering, max_num_reorder; /* highest sub-layer */
    unsigned max_latency_increase;  /* sps_max_latency_increase_plus1 as coded: 0 no limit */
    unsigned log2_min_cb, log2_ctb;                          /* sizes as log2 */
    unsigned log2_min_tb, log2_max_tb;
    unsigned max_transform_hierarchy_depth_inter, max_transform_hierarchy_depth_intra;
    unsigned scaling_list_enabled;
    unsigned sps_scaling_list_data_present;
    /* The lists in force: coded, or Tables 7-5/7-6 when enabled without
     * data, or all 16 when scaling lists are off. */
    uint8_t  scaling_list[4][6][64];    /* sizeId, matrixId, coefficients in up-right diagonal order
                                           (as coded, after prediction); 32x32 uses matrixId 0 and 3 */
    uint8_t  scaling_dc[2][6];          /* 16x16, 32x32 DC (sizeId 2, 3) */
    unsigned amp_enabled, sao_enabled;
    unsigned pcm_enabled, pcm_bit_depth_luma, pcm_bit_depth_chroma;
    unsigned log2_min_pcm_cb, log2_max_pcm_cb, pcm_loop_filter_disabled;
    unsigned num_short_term_ref_pic_sets;
    h265_strps_t st_rps[H265_MAX_STRPS];
    unsigned long_term_ref_pics_present;
    unsigned num_long_term_ref_pics_sps;
    unsigned lt_ref_pic_poc_lsb_sps[H265_MAX_LT_SPS];
    uint8_t  used_by_curr_pic_lt_sps[H265_MAX_LT_SPS];
    unsigned temporal_mvp_enabled, strong_intra_smoothing_enabled;
} h265_sps_t;

typedef struct {
    int      valid;
    unsigned id, sps_id;
    unsigned dependent_slice_segments_enabled, output_flag_present;
    unsigned num_extra_slice_header_bits;
    unsigned sign_data_hiding, cabac_init_present;
    unsigned num_ref_idx_l0_default, num_ref_idx_l1_default;   /* the _minus1 + 1 */
    int      init_qp;                                          /* 26 + init_qp_minus26 */
    unsigned constrained_intra_pred, transform_skip_enabled;
    unsigned cu_qp_delta_enabled, diff_cu_qp_delta_depth;
    int      cb_qp_offset, cr_qp_offset;
    unsigned slice_chroma_qp_offsets_present;
    unsigned weighted_pred, weighted_bipred;
    unsigned transquant_bypass_enabled;
    unsigned tiles_enabled, entropy_coding_sync_enabled;
    unsigned num_tile_columns, num_tile_rows;                  /* 1 when no tiles */
    unsigned uniform_spacing;
    unsigned column_width[H265_MAX_TILES], row_height[H265_MAX_TILES];   /* in CTBs, resolved */
    unsigned loop_filter_across_tiles, loop_filter_across_slices;
    unsigned deblocking_control_present, deblocking_override_enabled;
    unsigned pps_deblocking_disabled;
    int      beta_offset_div2, tc_offset_div2;
    unsigned scaling_list_data_present;
    uint8_t  scaling_list[4][6][64];    /* only when scaling_list_data_present; otherwise */
    uint8_t  scaling_dc[2][6];          /* the SPS's lists apply (7.4.3.3) */
    unsigned lists_modification_present;
    unsigned log2_parallel_merge_level;
    unsigned slice_segment_header_extension_present;
} h265_pps_t;

/* The first slice segment of a picture, as far as the hardware does not
 * parse it, and what was derived from it. */
typedef struct {
    unsigned nal_type, temporal_id;
    unsigned irap, idr;                 /* IRAP (16..21; 22, 23 are reserved), IDR (19, 20) */
    unsigned no_output_of_prior_pics;
    unsigned no_rasl_output;            /* NoRaslOutputFlag (8.1.3) */
    unsigned pps_id;
    const h265_sps_t *sps;              /* valid until the next h265_nal() */
    const h265_pps_t *pps;
    unsigned slice_type;                /* of the first slice: 0 B, 1 P, 2 I */
    unsigned pic_output_flag;           /* 1 when not coded */
    unsigned colour_plane_id;
    unsigned poc_lsb;
    int32_t  poc;                       /* PicOrderCntVal */
    /* The reference picture set of this picture (8.3.2), as h265_dpb_t
     * slot numbers: */
    unsigned n_st_before, n_st_after, n_lt_curr, n_foll;     /* n_foll: StFoll + LtFoll */
    uint8_t  st_before[16], st_after[16], lt_curr[16];
    /* HDR_SKIP_LENGTH: the bits of the slice header after
     * num_extra_slice_header_bits' and slice_type, up to and including
     * the long-term part of the RPS (what the hardware skips: pic_output_flag,
     * colour_plane_id, slice_pic_order_cnt_lsb, short_term_ref_pic_set_sps_flag,
     * st_ref_pic_set() or its index, and the long-term pictures). */
    unsigned hdr_skip_bits;
    unsigned st_rps_bits;               /* of st_ref_pic_set() in the slice; 0 from the SPS */
    unsigned lt_rps_bits;               /* of the long-term part (num_long_term_sps ...) */
    unsigned st_rps_sps_flag, st_rps_idx;   /* short_term_ref_pic_set_sps_flag, _idx */
    unsigned num_lt;                    /* num_long_term_sps + num_long_term_pics */
    h265_strps_t st;                    /* this picture's short-term RPS, resolved */
    unsigned slice_temporal_mvp_enabled;
    unsigned slice_sao_luma, slice_sao_chroma;
} h265_pic_t;

/* The decoded picture buffer, in slots the platform owns (0..n_slots-1). */
typedef struct {
    struct {
        int32_t  poc;
        uint8_t  used;                  /* holds a picture */
        uint8_t  ref;                   /* 0 unused, 1 short-term, 2 long-term reference */
        uint8_t  output;                /* waiting to be output (PicOutputFlag) */
        uint8_t  prior;                 /* from before an IRAP that restarted decoding:
                                           output before any picture after it */
    } slot[H265_MAX_DPB];
    unsigned n_slots;
    int      cur;                       /* the slot of the picture being decoded; -1 none */
    int32_t  prev_tid0_poc;             /* prevTid0Pic's POC (8.3.1) */
    int      have_irap;                 /* an IRAP picture started decoding */
    int      first_after_eos;           /* the next IRAP has NoRaslOutputFlag */
    int      rasl_skip;                 /* the last IRAP's NoRaslOutputFlag: its RASL
                                           pictures are skipped */
} h265_dpb_t;

typedef struct {
    h265_sps_t sps[H265_MAX_SPS];
    h265_pps_t pps[H265_MAX_PPS];
    h265_dpb_t dpb;
    h265_pic_t pic;                     /* the last H265_PICTURE */
    uint32_t   sps_refused;             /* SPS ids last seen with H265_E_UNSUPPORTED */
} h265_ctx_t;

/* A fresh context with `n_slots` DPB slots (the platform's buffers:
 * at least the SPS's max_dec_pic_buffering + 1). */
void h265_init(h265_ctx_t *c, unsigned n_slots);

/* One NAL unit (header included, no start code, emulation prevention
 * bytes still in). A VPS, SPS or PPS is stored; the first slice segment of
 * a picture (first_slice_segment_in_pic_flag) is parsed, its POC derived,
 * the DPB's references marked by its RPS (8.3.2), a free slot taken for it
 * (dpb.cur), and H265_PICTURE returned with c->pic; later slice segments,
 * SEI and the rest are H265_OK. EOS (36) makes the next IRAP start afresh. */
int h265_nal(h265_ctx_t *c, const uint8_t *nal, size_t len);

/* After a picture was decoded (or failed: ok 0, which frees its slot and
 * makes the decoder wait for the next IRAP). */
void h265_done(h265_ctx_t *c, int ok);
/* (A new picture before h265_done() counts the previous one decoded.) */

/* The slot to show next in output order, -1 when none is due yet: with
 * no reordering (max_num_reorder 0) each picture as soon as it is
 * decoded; otherwise by POC once more than max_num_reorder wait (C.5.2).
 * `flush` (end of stream, a new IRAP with NoOutputOfPriorPics) outputs
 * whatever waits. The caller shows the slot's picture; the slot stays
 * used while it is still a reference. */
int h265_output(h265_ctx_t *c, int flush);
/* (A slot output and not a reference is free again at once: the caller
 * is done with its picture before the next h265_nal().) */

/* Back to waiting for an IRAP picture; the parameter sets are kept. */
void h265_reset(h265_ctx_t *c);

#endif /* H265_HDR_H */
