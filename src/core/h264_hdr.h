/* SPDX-License-Identifier: GPL-3.0-or-later */
/* h264_hdr.h — what a stateless H.264 decoder needs from the stream that
 * the hardware does not work out itself: the parameter sets in full, the
 * first slice header of each picture (with the bit lengths of the parts
 * the hardware skips), the picture order count (8.2.1), and the decoded
 * picture buffer: a slot for each picture, the reference marking (8.2.5,
 * sliding window and memory management operations), the frame numbers and
 * long-term indices the hardware's reference list modification works
 * from, the initial reference lists (8.2.4.2) and the output order (C.4.5).
 * Section numbers are ITU-T H.264 (08/2021).
 *
 * Pure: no platform knowledge. The platform's decoder keeps one
 * h264_ctx_t per channel, feeds every NAL unit of an access unit to
 * h264_nal(), and once the access unit's first slice has been seen takes
 * the picture (h264_pic_t) to program its hardware. Slot numbers are the
 * platform's buffers.
 *
 * Frames only (frame_mbs_only_flag): field and MBAFF streams, slice
 * groups, 4:4:4 and the SVC/MVC extensions are refused
 * (H264_E_UNSUPPORTED), as cameras send none of them. */
#ifndef H264_HDR_H
#define H264_HDR_H

#include <stddef.h>
#include <stdint.h>

#define H264_MAX_SPS 32
#define H264_MAX_PPS 256
#define H264_MAX_DPB 16             /* slots */

enum {
    H264_OK = 0,                    /* consumed (a parameter set, SEI, a later slice) */
    H264_PICTURE = 1,               /* the first slice of a picture: h264_pic_t filled */
    H264_SKIP = 2,                  /* a picture not to decode (before the first IDR) */
    H264_E_STREAM = -1,             /* malformed */
    H264_E_UNSUPPORTED = -2,        /* a tool this decoder does not take */
    H264_E_MISSING = -3,            /* refers to a parameter set not seen */
    H264_E_NOREF = -4,              /* predicts from a picture not in the DPB */
};

typedef struct {
    int      valid;
    unsigned id;
    unsigned profile_idc, level_idc;
    unsigned chroma_format_idc;     /* 0 monochrome, 1 4:2:0 */
    unsigned bit_depth_luma, bit_depth_chroma;
    unsigned scaling_matrix_present;
    uint8_t  scaling_4x4[6][16];    /* in force (coded or fall-back), zig-zag order as coded */
    uint8_t  scaling_8x8[2][64];    /* Intra Y, Inter Y */
    unsigned log2_max_frame_num;
    unsigned poc_type, log2_max_poc_lsb;
    unsigned delta_pic_order_always_zero;
    int32_t  offset_for_non_ref_pic, offset_for_top_to_bottom_field;
    unsigned num_ref_frames_in_poc_cycle;
    int32_t  offset_for_ref_frame[255];
    unsigned max_num_ref_frames;
    unsigned gaps_in_frame_num_allowed;
    unsigned width_mbs, height_mbs; /* frames: map units are macroblocks */
    unsigned width, height;         /* in luma samples, before cropping */
    unsigned crop_left, crop_right, crop_top, crop_bottom;  /* in luma samples */
    unsigned direct_8x8_inference;
    unsigned max_num_reorder;       /* VUI bitstream_restriction, else what the profile allows */
    unsigned max_dec_frame_buffering;
} h264_sps_t;

typedef struct {
    int      valid;
    unsigned id, sps_id;
    unsigned entropy_coding_mode;   /* 1 CABAC */
    unsigned bottom_field_pic_order_in_frame_present;
    unsigned num_ref_idx_l0_default, num_ref_idx_l1_default;  /* the _minus1 + 1 */
    unsigned weighted_pred, weighted_bipred_idc;
    int      pic_init_qp;
    int      chroma_qp_index_offset, second_chroma_qp_index_offset;
    unsigned deblocking_filter_control_present;
    unsigned constrained_intra_pred, redundant_pic_cnt_present;
    unsigned transform_8x8_mode;
    unsigned scaling_matrix_present;
    uint8_t  scaling_4x4[6][16];    /* resolved with the SPS's (Table 7-2) at activation */
    uint8_t  scaling_8x8[2][64];
    int      has_own_lists;         /* pic_scaling_matrix_present_flag */
    uint8_t  own_present[8];
    uint8_t  own_4x4[6][16], own_8x8[2][64];
} h264_pps_t;

typedef struct {
    unsigned nal_ref_idc, idr;
    unsigned slice_type;            /* 0 P, 1 B, 2 I (mod 5) */
    unsigned pps_id;
    const h264_sps_t *sps;          /* valid until the next h264_nal() */
    const h264_pps_t *pps;
    unsigned frame_num, idr_pic_id;
    int32_t  poc_top, poc_bottom, poc;  /* poc: the smaller */
    /* The parts of the slice header the hardware is told the length of,
     * in RBSP bits: the picture order count fields, and dec_ref_pic_marking() */
    unsigned poc_bits, marking_bits;
    unsigned num_ref_idx_l0, num_ref_idx_l1;   /* active, after the override */
    /* The initial reference lists (8.2.4.2) as slots, for P (list0) and B
     * (b0, b1), each n long; the hardware applies the modifications. */
    uint8_t  list_p[16], list_b0[16], list_b1[16];
    unsigned n_list_p, n_list_b;
} h264_pic_t;

/* The decoded picture buffer, in slots the platform owns. */
typedef struct {
    struct {
        int32_t  poc_top, poc_bottom;
        uint32_t frame_num;
        int32_t  frame_num_wrap;    /* for the current picture */
        uint32_t lt_idx;            /* LongTermFrameIdx */
        uint8_t  used;              /* holds a picture */
        uint8_t  ref;               /* 0 none, 1 short-term, 2 long-term */
        uint8_t  output;            /* waiting to be output */
        uint8_t  missing;           /* a "non-existing" frame (a gap in frame_num) */
        uint32_t epoch;             /* output before any later epoch's (IDR, MMCO 5) */
    } slot[H264_MAX_DPB];
    uint32_t epoch;
    unsigned n_slots;
    int      cur;                   /* the slot being decoded; -1 none */
    int      have_idr;
    /* the previous reference picture's values (8.2.1) */
    int32_t  prev_poc_msb, prev_poc_lsb;
    uint32_t prev_frame_num, prev_ref_frame_num;
    int32_t  prev_frame_num_offset;
    int      prev_mmco5;
    int32_t  prev_poc_top_after_mmco5;
    int      max_lt_idx;            /* MaxLongTermFrameIdx; -1 "no long-term frame indices" */
    /* the picture being decoded's, for prev_* at h264_done() */
    int32_t  prev_poc_msb_cur;
    uint32_t prev_poc_lsb_cur;
    int32_t  frame_num_offset_cur;
} h264_dpb_t;

/* The memory management operations of the current picture, kept for its
 * marking after it is decoded. */
typedef struct {
    unsigned idr_long_term;         /* long_term_reference_flag */
    unsigned no_output_of_prior_pics;
    unsigned adaptive;
    unsigned n;
    struct { uint8_t op; uint32_t a, b; } op[66];
} h264_mmco_t;

typedef struct {
    h264_sps_t sps[H264_MAX_SPS];
    h264_pps_t pps[H264_MAX_PPS];
    h264_dpb_t dpb;
    h264_pic_t pic;                 /* the last H264_PICTURE */
    h264_mmco_t mmco;
} h264_ctx_t;

/* A fresh context with `n_slots` DPB slots (at least max_num_ref_frames
 * + 1, more for the pictures waiting to be output). */
void h264_init(h264_ctx_t *c, unsigned n_slots);

/* One NAL unit (header included, no start code, emulation prevention
 * bytes still in). An SPS or PPS is stored; the first slice of a picture
 * is parsed, its POC derived, a free slot taken (dpb.cur), the initial
 * lists built, and H264_PICTURE returned with c->pic. */
int h264_nal(h264_ctx_t *c, const uint8_t *nal, size_t len);

/* After a picture was decoded: its reference marking (8.2.5); ok 0 frees
 * its slot and makes the decoder wait for the next IDR. */
void h264_done(h264_ctx_t *c, int ok);

/* The slot to show next in output order, -1 when none is due: with no
 * reordering each picture as soon as it is decoded, otherwise by POC
 * once more than max_num_reorder wait; `flush` outputs whatever waits. */
int h264_output(h264_ctx_t *c, int flush);

/* Back to waiting for an IDR picture; the parameter sets are kept. */
void h264_reset(h264_ctx_t *c);

#endif /* H264_HDR_H */
