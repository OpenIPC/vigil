/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vc8kd_h265.c — one H.265 picture's register image for the VC8000D
 * (mode 12), from what the stream side (src/core/h265_hdr.c) parsed and
 * derived, and the buffers the platform gave it.
 *
 * Written from the H.265 specification and the register fields' positions
 * (vc8kd_regs.h), then set against the register images of a decoder that
 * works on an NBD88X09S-KL (core 0x80017030, build 0x1f52: lexleite's
 * records of six pictures, IDR and P, on OpenIPC/vigil#71). Matching them:
 *   - the reference list: the references in the order StCurrBefore,
 *     StCurrAfter, LtCurr, then the current picture, the rest 0; CUR_POC_i
 *     the current POC less each one's, 0 for the current picture and the
 *     current POC for the rest; INIT_RLIST_* entries of the list, cycled;
 *   - the sizes' fields as log2 values (CB, TB, the merge level);
 *   - the constants: tiled references, the bus, the timeouts, the
 *     post-processor's formats (in 1, NV12 out 3);
 *   - the post-processor (vc8kd_pp): its formats (in 1, NV12 out 3), half
 *     the visible size in swreg331 when scaling, the inverse ratios.
 * The first records also had bits no field names set (swreg2 [7], swreg3
 * [19,9,2], swreg7 [29,2:0], swreg8 [17]); later ones, decoding as well,
 * had none: the core is shared with the NVR's own decoder, and they were
 * its leftovers. They are not written.
 * Still inferred, no record having them: REFER_LTERM_E's bit order (no
 * long-term pictures), the scaling-list buffer (no lists), the tile table
 * with tiles, cropping (the records' pictures need none), PCM's sizes. */
#include <string.h>

#include "vc8kd_h265.h"
#include "vc8kd_regs.h"

/* field = value; the field given as VF_<NAME> (swreg, lsb, width) */
static void put(uint32_t *r, unsigned reg, unsigned lsb, unsigned width, uint32_t v)
{
    uint32_t mask = width >= 32 ? 0xffffffffu : ((1u << width) - 1) << lsb;
    r[reg] = (r[reg] & ~mask) | ((v << lsb) & mask);
}
#define SET(r, f, v) put((r), f, (uint32_t)(v))

/* A field's position as data: { swreg, lsb, width } */
typedef struct { uint16_t reg; uint8_t lsb, width; } field_t;
#define F(f) { f }

/* REFERi_{Y,C,D}BASE_LSB of list entry i (the MSBs stay 0 on a 32-bit SoC) */
static const field_t k_ref_y[16] = { { VF_REFER0_YBASE_LSB }, { VF_REFER1_YBASE_LSB }, { VF_REFER2_YBASE_LSB }, { VF_REFER3_YBASE_LSB }, { VF_REFER4_YBASE_LSB }, { VF_REFER5_YBASE_LSB }, { VF_REFER6_YBASE_LSB }, { VF_REFER7_YBASE_LSB }, { VF_REFER8_YBASE_LSB }, { VF_REFER9_YBASE_LSB }, { VF_REFER10_YBASE_LSB }, { VF_REFER11_YBASE_LSB }, { VF_REFER12_YBASE_LSB }, { VF_REFER13_YBASE_LSB }, { VF_REFER14_YBASE_LSB }, { VF_REFER15_YBASE_LSB } };
static const field_t k_ref_c[16] = { { VF_REFER0_CBASE_LSB }, { VF_REFER1_CBASE_LSB }, { VF_REFER2_CBASE_LSB }, { VF_REFER3_CBASE_LSB }, { VF_REFER4_CBASE_LSB }, { VF_REFER5_CBASE_LSB }, { VF_REFER6_CBASE_LSB }, { VF_REFER7_CBASE_LSB }, { VF_REFER8_CBASE_LSB }, { VF_REFER9_CBASE_LSB }, { VF_REFER10_CBASE_LSB }, { VF_REFER11_CBASE_LSB }, { VF_REFER12_CBASE_LSB }, { VF_REFER13_CBASE_LSB }, { VF_REFER14_CBASE_LSB }, { VF_REFER15_CBASE_LSB } };
static const field_t k_ref_ty[16] = { { VF_REFER0_TYBASE_LSB }, { VF_REFER1_TYBASE_LSB }, { VF_REFER2_TYBASE_LSB }, { VF_REFER3_TYBASE_LSB }, { VF_REFER4_TYBASE_LSB }, { VF_REFER5_TYBASE_LSB }, { VF_REFER6_TYBASE_LSB }, { VF_REFER7_TYBASE_LSB }, { VF_REFER8_TYBASE_LSB }, { VF_REFER9_TYBASE_LSB }, { VF_REFER10_TYBASE_LSB }, { VF_REFER11_TYBASE_LSB }, { VF_REFER12_TYBASE_LSB }, { VF_REFER13_TYBASE_LSB }, { VF_REFER14_TYBASE_LSB }, { VF_REFER15_TYBASE_LSB } };
static const field_t k_ref_tc[16] = { { VF_REFER0_TCBASE_LSB }, { VF_REFER1_TCBASE_LSB }, { VF_REFER2_TCBASE_LSB }, { VF_REFER3_TCBASE_LSB }, { VF_REFER4_TCBASE_LSB }, { VF_REFER5_TCBASE_LSB }, { VF_REFER6_TCBASE_LSB }, { VF_REFER7_TCBASE_LSB }, { VF_REFER8_TCBASE_LSB }, { VF_REFER9_TCBASE_LSB }, { VF_REFER10_TCBASE_LSB }, { VF_REFER11_TCBASE_LSB }, { VF_REFER12_TCBASE_LSB }, { VF_REFER13_TCBASE_LSB }, { VF_REFER14_TCBASE_LSB }, { VF_REFER15_TCBASE_LSB } };
static const field_t k_ref_d[16] = { { VF_REFER0_DBASE_LSB }, { VF_REFER1_DBASE_LSB }, { VF_REFER2_DBASE_LSB }, { VF_REFER3_DBASE_LSB }, { VF_REFER4_DBASE_LSB }, { VF_REFER5_DBASE_LSB }, { VF_REFER6_DBASE_LSB }, { VF_REFER7_DBASE_LSB }, { VF_REFER8_DBASE_LSB }, { VF_REFER9_DBASE_LSB }, { VF_REFER10_DBASE_LSB }, { VF_REFER11_DBASE_LSB }, { VF_REFER12_DBASE_LSB }, { VF_REFER13_DBASE_LSB }, { VF_REFER14_DBASE_LSB }, { VF_REFER15_DBASE_LSB } };
static const field_t k_cur_poc[16] = { { VF_CUR_POC_00 }, { VF_CUR_POC_01 }, { VF_CUR_POC_02 }, { VF_CUR_POC_03 }, { VF_CUR_POC_04 }, { VF_CUR_POC_05 }, { VF_CUR_POC_06 }, { VF_CUR_POC_07 }, { VF_CUR_POC_08 }, { VF_CUR_POC_09 }, { VF_CUR_POC_10 }, { VF_CUR_POC_11 }, { VF_CUR_POC_12 }, { VF_CUR_POC_13 }, { VF_CUR_POC_14 }, { VF_CUR_POC_15 } };
static const field_t k_rlist_f[16] = { { VF_INIT_RLIST_F0 }, { VF_INIT_RLIST_F1 }, { VF_INIT_RLIST_F2 }, { VF_INIT_RLIST_F3 }, { VF_INIT_RLIST_F4 }, { VF_INIT_RLIST_F5 }, { VF_INIT_RLIST_F6 }, { VF_INIT_RLIST_F7 }, { VF_INIT_RLIST_F8 }, { VF_INIT_RLIST_F9 }, { VF_INIT_RLIST_F10 }, { VF_INIT_RLIST_F11 }, { VF_INIT_RLIST_F12 }, { VF_INIT_RLIST_F13 }, { VF_INIT_RLIST_F14 }, { VF_INIT_RLIST_F15 } };
static const field_t k_rlist_b[16] = { { VF_INIT_RLIST_B0 }, { VF_INIT_RLIST_B1 }, { VF_INIT_RLIST_B2 }, { VF_INIT_RLIST_B3 }, { VF_INIT_RLIST_B4 }, { VF_INIT_RLIST_B5 }, { VF_INIT_RLIST_B6 }, { VF_INIT_RLIST_B7 }, { VF_INIT_RLIST_B8 }, { VF_INIT_RLIST_B9 }, { VF_INIT_RLIST_B10 }, { VF_INIT_RLIST_B11 }, { VF_INIT_RLIST_B12 }, { VF_INIT_RLIST_B13 }, { VF_INIT_RLIST_B14 }, { VF_INIT_RLIST_B15 } };

static void putf(uint32_t *r, const field_t *f, uint32_t v) { put(r, f->reg, f->lsb, f->width, v); }

/* The up-right diagonal scan of an n x n block (6.5.3): position k's
 * raster index. */
static void diag_scan(unsigned n, uint8_t *out)
{
    unsigned k = 0;
    for (unsigned d = 0; d < 2 * n - 1; ++d)
        for (int y = (int)(d < n ? d : n - 1); y >= 0; --y) {
            int x = (int)d - y;
            if (x >= (int)n) break;
            out[k++] = (uint8_t)(y * (int)n + x);
        }
}

/* The scaling lists for the core (inferred layout): the six 16x16 DC
 * values, the two 32x32 ones, padding to 16 bytes, then the 4x4 (6 x 16),
 * 8x8 (6 x 64), 16x16 (6 x 64) and 32x32 (2 x 64) lists, each written
 * column by column of its 4x4 / 8x8 matrix. Returns the bytes written. */
static unsigned scaling_table(uint8_t *out, const uint8_t (*list)[6][64], const uint8_t (*dc)[6])
{
    uint8_t s4[16], s8[64];
    diag_scan(4, s4);
    diag_scan(8, s8);
    unsigned n = 0;
    for (unsigned m = 0; m < 6; ++m) out[n++] = dc[0][m];
    out[n++] = dc[1][0];
    out[n++] = dc[1][3];
    while (n % 16) out[n++] = 0;
    for (unsigned size = 0; size < 4; ++size) {
        unsigned side = size ? 8 : 4, cnt = side * side;
        const uint8_t *scan = size ? s8 : s4;
        for (unsigned m = 0; m < 6; ++m) {
            if (size == 3 && m != 0 && m != 3) continue;
            uint8_t raster[64];
            for (unsigned k = 0; k < cnt; ++k) raster[scan[k]] = list[size][m][k];
            for (unsigned x = 0; x < side; ++x)
                for (unsigned y = 0; y < side; ++y) out[n++] = raster[y * side + x];
        }
    }
    return n;
}

int vc8kd_h265_regs(uint32_t *r, const vc8kd_h265_in_t *in, uint8_t *tab, uint32_t tab_phys)
{
    const h265_pic_t *p = in->pic;
    const h265_sps_t *s = p->sps;
    const h265_pps_t *q = p->pps;
    if (!s || !q || s->chroma_format_idc != 1 || s->bit_depth_luma != 8 || s->bit_depth_chroma != 8)
        return -2;                              /* Main only, as the board was seen to decode */
    if (q->num_tile_columns > 1)
        return -2;                              /* the column buffers are not set up */
    memset(r, 0, VC8KD_REGS * sizeof *r);

    unsigned ctb = 1u << s->log2_ctb, mincb = 1u << s->log2_min_cb;
    SET(r, VF_DEC_MODE, 12);
    SET(r, VF_DEC_OUT_EC_BYPASS, 1);
    SET(r, VF_DEC_CLK_GATE_E, 1);
    SET(r, VF_WRITE_MVS_E, 1);
    SET(r, VF_START_CODE_E, 1);
    SET(r, VF_APF_THRESHOLD, 8);
    SET(r, VF_DEC_BUSWIDTH, 2);
    SET(r, VF_DEC_MAX_BURST, 16);
    SET(r, VF_DEC_AXI_RD_ID, 16);
    SET(r, VF_TIMEOUT_OVERRIDE_E, 1);
    SET(r, VF_TIMEOUT_CYCLES, 0x5000000);
    SET(r, VF_EXT_TIMEOUT_OVERRIDE_E, 1);
    SET(r, VF_EXT_TIMEOUT_CYCLES, 0x5000000);

    /* the picture */
    SET(r, VF_PIC_WIDTH_IN_CBS, (s->width + mincb - 1) / mincb);
    SET(r, VF_PIC_HEIGHT_IN_CBS, (s->height + mincb - 1) / mincb);
    SET(r, VF_PIC_WIDTH_4X4, s->width / 4);
    SET(r, VF_PIC_HEIGHT_4X4, s->height / 4);
    SET(r, VF_PARTIAL_CTB_X, s->width % ctb != 0);
    SET(r, VF_PARTIAL_CTB_Y, s->height % ctb != 0);
    SET(r, VF_MIN_CB_SIZE, s->log2_min_cb);
    SET(r, VF_MAX_CB_SIZE, s->log2_ctb);
    SET(r, VF_MIN_TRB_SIZE, s->log2_min_tb);
    SET(r, VF_MAX_TRB_SIZE, s->log2_max_tb);
    SET(r, VF_MAX_INTRA_HIERDEPTH, s->max_transform_hierarchy_depth_intra);
    SET(r, VF_MAX_INTER_HIERDEPTH, s->max_transform_hierarchy_depth_inter);
    SET(r, VF_BIT_DEPTH_Y_MINUS8, s->bit_depth_luma - 8);
    SET(r, VF_BIT_DEPTH_C_MINUS8, s->bit_depth_chroma - 8);
    if (s->pcm_enabled) {
        SET(r, VF_PCM_E, 1);
        SET(r, VF_MIN_PCM_SIZE, s->log2_min_pcm_cb);   /* log2, as the CB sizes (inferred) */
        SET(r, VF_MAX_PCM_SIZE, s->log2_max_pcm_cb);
        SET(r, VF_PCM_BITDEPTH_Y, s->pcm_bit_depth_luma - 1);
        SET(r, VF_PCM_BITDEPTH_C, s->pcm_bit_depth_chroma - 1);
        SET(r, VF_PCM_FILT_DISABLE, s->pcm_loop_filter_disabled);
    }
    SET(r, VF_ASYM_PRED_E, s->amp_enabled);
    SET(r, VF_SAO_E, s->sao_enabled);
    SET(r, VF_STRONG_SMOOTH_E, s->strong_intra_smoothing_enabled);
    SET(r, VF_TEMPOR_MVP_E, p->slice_temporal_mvp_enabled);

    /* the picture parameter set */
    SET(r, VF_SIGN_DATA_HIDE, q->sign_data_hiding);
    SET(r, VF_CU_QPD_E, q->cu_qp_delta_enabled);
    SET(r, VF_MAX_CU_QPD_DEPTH, q->diff_cu_qp_delta_depth);
    SET(r, VF_CH_QP_OFFSET, (uint32_t)q->cb_qp_offset);
    SET(r, VF_CH_QP_OFFSET2, (uint32_t)q->cr_qp_offset);
    SET(r, VF_INIT_QP, (uint32_t)q->init_qp);
    SET(r, VF_CABAC_INIT_PRESENT, q->cabac_init_present);
    SET(r, VF_WEIGHT_PRED_E, q->weighted_pred);
    SET(r, VF_WEIGHT_BIPR_IDC, q->weighted_bipred);
    SET(r, VF_FILT_SLICE_BORDER, q->loop_filter_across_slices);
    SET(r, VF_FILT_TILE_BORDER, q->tiles_enabled && q->loop_filter_across_tiles);
    SET(r, VF_SLICE_CHQP_FLAG, q->slice_chroma_qp_offsets_present);
    SET(r, VF_DEPEND_SLICE_E, q->dependent_slice_segments_enabled);
    SET(r, VF_FILT_CTRL_PRES, q->deblocking_control_present);
    SET(r, VF_FILT_OVERRIDE_E, q->deblocking_override_enabled);
    SET(r, VF_FILTERING_DIS, q->pps_deblocking_disabled);
    SET(r, VF_FILT_OFFSET_BETA, (uint32_t)q->beta_offset_div2);
    SET(r, VF_FILT_OFFSET_TC, (uint32_t)q->tc_offset_div2);
    SET(r, VF_SLICE_HDR_EXT_E, q->slice_segment_header_extension_present);
    SET(r, VF_SLICE_HDR_EBITS, q->num_extra_slice_header_bits);
    SET(r, VF_CONST_INTRA_E, q->constrained_intra_pred);
    SET(r, VF_TRANSFORM_SKIP_E, q->transform_skip_enabled);
    SET(r, VF_TRANSQ_BYPASS_E, q->transquant_bypass_enabled);
    SET(r, VF_REFPICLIST_MOD_E, q->lists_modification_present);
    SET(r, VF_PARALLEL_MERGE, q->log2_parallel_merge_level);
    SET(r, VF_REFIDX0_ACTIVE, q->num_ref_idx_l0_default);
    SET(r, VF_REFIDX1_ACTIVE, q->num_ref_idx_l1_default);
    SET(r, VF_ENTR_CODE_SYNCH_E, q->entropy_coding_sync_enabled);
    SET(r, VF_TILE_ENABLE, q->tiles_enabled);
    SET(r, VF_NUM_TILE_COLS, q->num_tile_columns);
    SET(r, VF_NUM_TILE_ROWS, q->num_tile_rows);

    /* the slice header: what the core skips, and what it cannot know */
    SET(r, VF_IDR_PIC_E, p->irap);
    SET(r, VF_HDR_SKIP_LENGTH, p->hdr_skip_bits);

    /* the references: the list, then the current picture after them */
    unsigned n = 0;
    uint8_t list[16];
    for (unsigned i = 0; i < p->n_st_before && n < 15; ++i) list[n++] = p->st_before[i];
    for (unsigned i = 0; i < p->n_st_after && n < 15; ++i) list[n++] = p->st_after[i];
    unsigned lt0 = n;
    for (unsigned i = 0; i < p->n_lt_curr && n < 15; ++i) list[n++] = p->lt_curr[i];
    /* never 0: an all-intra picture with no reference frame count hangs
     * the core (as the Linux driver notes for its G2) */
    SET(r, VF_REF_FRAMES, n ? n : 1);
    uint32_t lterm = 0;
    for (unsigned i = 0; i < 16; ++i) {
        /* the references, the current picture after them, nothing after it */
        const vc8kd_slot_t *b = i < n ? &in->slot[list[i]] : i == n ? &in->slot[in->cur] : NULL;
        if (b) {
            putf(r, &k_ref_y[i], b->y);
            putf(r, &k_ref_c[i], b->c);
            putf(r, &k_ref_d[i], b->mv);
            putf(r, &k_ref_ty[i], b->ty);
            putf(r, &k_ref_tc[i], b->tc);
        }
        int32_t d = i < n ? p->poc - in->slot_poc[list[i]] : i == n ? 0 : p->poc;
        putf(r, &k_cur_poc[i], (uint32_t)d & 0xff);
        if (i >= lt0 && i < n) lterm |= 1u << (31 - i);   /* bit order inferred */
    }
    SET(r, VF_REFER_LTERM_E, lterm);
    /* initial lists (8.3.4), as entries of the list above, cycled to 16 */
    for (unsigned i = 0; i < 16 && n; ++i) {
        unsigned nb = p->n_st_before, na = p->n_st_after;
        unsigned k = i % n;
        /* L0: before, after, long-term; L1: after, before, long-term */
        unsigned l1 = k < na ? nb + k : k < na + nb ? k - na : k;
        putf(r, &k_rlist_f[i], k);
        putf(r, &k_rlist_b[i], l1);
    }

    /* the current picture */
    const vc8kd_slot_t *cur = &in->slot[in->cur];
    SET(r, VF_DEC_OUT_YBASE_LSB, cur->y);
    SET(r, VF_DEC_OUT_CBASE_LSB, cur->c);
    SET(r, VF_DEC_OUT_DBASE_LSB, cur->mv);
    SET(r, VF_DEC_OUT_TYBASE_LSB, cur->ty);
    SET(r, VF_DEC_OUT_TCBASE_LSB, cur->tc);
    SET(r, VF_DEC_OUT_Y_STRIDE, ((s->width + 3) & ~3u) * 4);   /* a row of 4x4 tiles */
    SET(r, VF_DEC_OUT_C_STRIDE, ((s->width + 3) & ~3u) * 4);

    /* tables: tile sizes (one entry, the picture, without tiles), then the
     * scaling lists at +256 */
    unsigned cols = q->tiles_enabled ? q->num_tile_columns : 1, rows = q->tiles_enabled ? q->num_tile_rows : 1;
    uint16_t *t = (uint16_t *)(void *)tab;
    unsigned wc = (s->width + ctb - 1) / ctb, hc = (s->height + ctb - 1) / ctb;
    for (unsigned y = 0; y < rows; ++y)
        for (unsigned x = 0; x < cols; ++x) {
            *t++ = (uint16_t)(q->tiles_enabled ? q->column_width[x] : wc);
            *t++ = (uint16_t)(q->tiles_enabled ? q->row_height[y] : hc);
        }
    SET(r, VF_TILE_BASE_LSB, tab_phys);
    if (s->scaling_list_enabled) {
        SET(r, VF_SCALING_LIST_E, 1);
        if (q->scaling_list_data_present)
            scaling_table(tab + VC8KD_SCALING_AT, (const uint8_t (*)[6][64])q->scaling_list, q->scaling_dc);
        else
            scaling_table(tab + VC8KD_SCALING_AT, (const uint8_t (*)[6][64])s->scaling_list, s->scaling_dc);
        SET(r, VF_SCALE_LIST_BASE_LSB, tab_phys + VC8KD_SCALING_AT);
    }

    /* the stream: from its 16-byte aligned base, the first byte's bit */
    uint32_t base = in->strm & ~15u, skip = in->strm & 15u;
    SET(r, VF_STREAM_BASE_LSB, base);
    SET(r, VF_STRM_START_BIT, skip * 8);
    SET(r, VF_STREAM_LEN, in->strm_len + skip);
    SET(r, VF_STRM_BUFFER_LEN, (in->strm_buf ? in->strm_buf : in->strm_len) + skip);

    /* the post-processor: the picture, cropped by the conformance window,
     * scaled down to the output */
    if (in->out.y && in->pp384) {
        vc8kd_pp384(r, s->width - s->conf_left - s->conf_right, s->height - s->conf_top - s->conf_bottom,
                    s->conf_left, s->conf_top, in->out.w, in->out.h, in->out.y, in->out.c, in->out.stride);
    } else if (in->out.y) {
        /* The XM8536D's post-processor takes the chroma after as many
         * luma rows as its input height: a window shorter than the coded
         * picture reads the rows below it as chroma (a 640x360 picture
         * coded as 640x368: luma rows 360..367 became the first 8 chroma
         * rows, a green bar at the top of the tile). The bottom of the
         * conformance window is therefore not cropped here: those rows
         * are scaled into the output with the rest. */
        vc8kd_pp(r, s->width - s->conf_left - s->conf_right, s->height - s->conf_top,
                 s->conf_left, s->conf_top, in->out.w, in->out.h);
        SET(r, VF_PP_OUT_LU_BASE_U_LSB, in->out.y);
        SET(r, VF_PP_OUT_CH_BASE_U_LSB, in->out.c);
        SET(r, VF_PP_OUT_Y_STRIDE, in->out.stride);
        SET(r, VF_PP_OUT_C_STRIDE, in->out.stride);
    }
    return 0;
}

/* The post-processor's fields, as a decoder that works on the board sets
 * them (lexleite's records at ratios from 1.1 to 2.7 and unscaled):
 *   swreg331 half the visible size when either axis shrinks, the visible
 *   size when neither does; swreg332 the output; swreg330 the crop offset
 *   in steps of two; for each axis that shrinks its scale-down mode and
 *   ceil(out * 65536 / visible) in swreg324 (horizontal above), 0 for an
 *   axis that does not. It does not scale up: a window larger than the
 *   picture gets the picture's size. */
void vc8kd_pp(uint32_t *r, unsigned vw, unsigned vh, unsigned cx, unsigned cy, unsigned ow, unsigned oh)
{
    if (ow > vw) ow = vw;
    if (oh > vh) oh = vh;
    int sx = ow < vw, sy = oh < vh;
    SET(r, VF_PP_OUT_E_U, 1);
    SET(r, VF_PP_IN_FORMAT_U, 1);
    SET(r, VF_PP_OUT_FORMAT_U, 3);              /* NV12 */
    SET(r, VF_CROP_STARTX_U, cx / 2);
    SET(r, VF_CROP_STARTY_U, cy / 2);
    SET(r, VF_PP_IN_WIDTH_U, sx || sy ? vw / 2 : vw);
    SET(r, VF_PP_IN_HEIGHT_U, sx || sy ? vh / 2 : vh);
    SET(r, VF_PP_OUT_WIDTH_U, ow);
    SET(r, VF_PP_OUT_HEIGHT_U, oh);
    if (sx) {
        SET(r, VF_HOR_SCALE_MODE_U, 2);
        SET(r, VF_WSCALE_INVRA_U, ((uint64_t)ow * 65536 + vw - 1) / vw);
    }
    if (sy) {
        SET(r, VF_VER_SCALE_MODE_U, 2);
        SET(r, VF_HSCALE_INVRA_U, ((uint64_t)oh * 65536 + vh - 1) / vh);
    }
}

/* The XM8536E's post-processor, as its stock DVR application's set-up
 * writes it for an NV12 output (no planes, not tiled, CbCr; the field
 * table and the set-up read from the NBD88X16S-KL-V3's Sofia, a run's
 * registers seen in qemu-bench): unit 0 on in the mask; the crop and the
 * visible size in pixel pairs (a whole size read past the picture, into
 * whatever memory follows it); the filters' taps 5. Each axis on its own:
 * - shrinking: mode 2, in * 65536 / out rounded, and again rounded up to
 *   even in the other field (its "ceil(out * 65536 / in)" form hung the
 *   horizontal pass on a board);
 * - growing (a tile larger than the stream, at 1080p): mode 1,
 *   (out - 1) * 65536 / (in - 1), and (in - 1) * 65536 / (out - 1) in the
 *   other field, as the application's set-up has it;
 * - the same size: step 1. */
void vc8kd_pp384(uint32_t *r, unsigned vw, unsigned vh, unsigned cx, unsigned cy, unsigned ow, unsigned oh,
                 uint32_t y, uint32_t c, uint32_t stride)
{
    SET(r, VF_E_PP_UNITS, 1);
    SET(r, VF_E_PP_OUT_LU_BASE_LSB, y);
    SET(r, VF_E_PP_OUT_CH_BASE_LSB, c);
    SET(r, VF_E_PP_OUT_Y_STRIDE, stride);
    SET(r, VF_E_PP_OUT_C_STRIDE, stride);
    SET(r, VF_E_PP_CROP_X, cx / 2);
    SET(r, VF_E_PP_CROP_Y, cy / 2);
    SET(r, VF_E_PP_IN_WIDTH, vw / 2);
    SET(r, VF_E_PP_IN_HEIGHT, vh / 2);
    SET(r, VF_E_PP_OUT_WIDTH, ow);
    SET(r, VF_E_PP_OUT_HEIGHT, oh);
    SET(r, VF_E_PP_HOR_TAPS, 5);
    SET(r, VF_E_PP_VER_TAPS, 5);
    if (ow < vw) {
        uint32_t q = (uint32_t)(((uint64_t)vw * 65536 + ow / 2) / ow);
        SET(r, VF_E_PP_HOR_SCALE_MODE, 2);
        SET(r, VF_E_PP_HOR_RATIO, q);
        SET(r, VF_E_PP_HOR_RATIO_EVEN, q + (q & 1));
    } else if (ow > vw && vw > 1) {
        SET(r, VF_E_PP_HOR_SCALE_MODE, 1);
        SET(r, VF_E_PP_HOR_RATIO, (uint32_t)(((uint64_t)(ow - 1) << 16) / (vw - 1)));
        SET(r, VF_E_PP_HOR_RATIO_EVEN, (uint32_t)(((uint64_t)(vw - 1) << 16) / (ow - 1)));
    } else {
        SET(r, VF_E_PP_STEP_X, 1);
    }
    if (oh < vh) {
        uint32_t q = (uint32_t)(((uint64_t)vh * 65536 + oh / 2) / oh);
        SET(r, VF_E_PP_VER_SCALE_MODE, 2);
        SET(r, VF_E_PP_VER_RATIO, q);
        SET(r, VF_E_PP_VER_RATIO_EVEN, q + (q & 1));
    } else if (oh > vh && vh > 1) {
        SET(r, VF_E_PP_VER_SCALE_MODE, 1);
        SET(r, VF_E_PP_VER_RATIO, (uint32_t)(((uint64_t)(oh - 1) << 16) / (vh - 1)));
        SET(r, VF_E_PP_VER_RATIO_EVEN, (uint32_t)(((uint64_t)(vh - 1) << 16) / (oh - 1)));
    } else {
        SET(r, VF_E_PP_STEP_Y, 1);
    }
}

/* One slot's layout for a w x h picture in 2^log2_ctb CTBs, as the
 * working decoder lays it out: luma, chroma, the motion vectors (16 bytes
 * a 16x16 block), then the compression tables of luma and chroma. Offsets
 * into *off, the size returned. */
uint32_t vc8kd_h265_slot_size(unsigned w, unsigned h, unsigned log2_ctb, vc8kd_slot_t *off)
{
    unsigned ctb = 1u << log2_ctb;
    uint32_t aw = (w + 63) & ~63u, ah = (h + 63) & ~63u;
    uint32_t luma = aw * ah;
    uint32_t ctbs = ((w + ctb - 1) / ctb) * ((h + ctb - 1) / ctb);
    off->y = 0;
    off->c = luma;
    off->mv = (luma + luma / 2 + 15) & ~15u;
    off->ty = (off->mv + ctbs * (ctb / 16) * (ctb / 16) * 16 + 15) & ~15u;
    off->tc = (off->ty + luma / 64 + 15) & ~15u;
    return (off->tc + luma / 64 + 4095) & ~4095u;
}
