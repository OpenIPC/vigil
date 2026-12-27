/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vc8kd_h264.c — one H.264 picture's register image for the VC8000D, in
 * mode 15 (the High 10 pipeline, which takes 8-bit streams too: on an
 * NBD88X09S-KL a mode 0 run hung the core until a reboot), from what the
 * stream side parsed and derived (src/core/h264_hdr.c).
 *
 * The core parses each slice header itself: it is told how long the parts
 * it skips are (the picture order count fields, dec_ref_pic_marking()),
 * and applies the reference list modifications from the references'
 * frame numbers (REFERi_NBR) and the initial lists; on the XM8536E's
 * core all of these are by entry of the reference list, not by DPB slot
 * (see the DPB part below). The
 * fields are VeriSilicon's names at the positions its published register
 * table gives (vc8kd_regs.h), checked against the table in the XM8536E's
 * stock DVR application; the way each is filled is the H.264 standard's
 * and what VeriSilicon's own driver code does with it. Frames only.
 *
 * The table buffer (QTABLE_BASE) holds the CABAC initialisation values
 * (vc8kd_h264_cabac.h), the 16 slots' top and bottom POCs with the
 * current picture's, then the scaling lists. */
#include <string.h>

#include "vc8kd_h264.h"
#include "vc8kd_h264_cabac.h"
#include "vc8kd_h265.h"
#include "vc8kd_regs.h"

static void put(uint32_t *r, unsigned reg, unsigned lsb, unsigned width, uint32_t v)
{
    uint32_t mask = width >= 32 ? 0xffffffffu : ((1u << width) - 1) << lsb;
    r[reg] = (r[reg] & ~mask) | ((v << lsb) & mask);
}
#define SET(r, f, v) put((r), f, (uint32_t)(v))

typedef struct { uint16_t reg; uint8_t lsb, width; } field_t;
static void putf(uint32_t *r, const field_t *f, uint32_t v) { put(r, f->reg, f->lsb, f->width, v); }

static const field_t k_ref_y[16] = { { VF_REFER0_YBASE_LSB }, { VF_REFER1_YBASE_LSB }, { VF_REFER2_YBASE_LSB }, { VF_REFER3_YBASE_LSB }, { VF_REFER4_YBASE_LSB }, { VF_REFER5_YBASE_LSB }, { VF_REFER6_YBASE_LSB }, { VF_REFER7_YBASE_LSB }, { VF_REFER8_YBASE_LSB }, { VF_REFER9_YBASE_LSB }, { VF_REFER10_YBASE_LSB }, { VF_REFER11_YBASE_LSB }, { VF_REFER12_YBASE_LSB }, { VF_REFER13_YBASE_LSB }, { VF_REFER14_YBASE_LSB }, { VF_REFER15_YBASE_LSB } };
static const field_t k_ref_c[16] = { { VF_REFER0_CBASE_LSB }, { VF_REFER1_CBASE_LSB }, { VF_REFER2_CBASE_LSB }, { VF_REFER3_CBASE_LSB }, { VF_REFER4_CBASE_LSB }, { VF_REFER5_CBASE_LSB }, { VF_REFER6_CBASE_LSB }, { VF_REFER7_CBASE_LSB }, { VF_REFER8_CBASE_LSB }, { VF_REFER9_CBASE_LSB }, { VF_REFER10_CBASE_LSB }, { VF_REFER11_CBASE_LSB }, { VF_REFER12_CBASE_LSB }, { VF_REFER13_CBASE_LSB }, { VF_REFER14_CBASE_LSB }, { VF_REFER15_CBASE_LSB } };
static const field_t k_ref_d[16] = { { VF_REFER0_DBASE_LSB }, { VF_REFER1_DBASE_LSB }, { VF_REFER2_DBASE_LSB }, { VF_REFER3_DBASE_LSB }, { VF_REFER4_DBASE_LSB }, { VF_REFER5_DBASE_LSB }, { VF_REFER6_DBASE_LSB }, { VF_REFER7_DBASE_LSB }, { VF_REFER8_DBASE_LSB }, { VF_REFER9_DBASE_LSB }, { VF_REFER10_DBASE_LSB }, { VF_REFER11_DBASE_LSB }, { VF_REFER12_DBASE_LSB }, { VF_REFER13_DBASE_LSB }, { VF_REFER14_DBASE_LSB }, { VF_REFER15_DBASE_LSB } };
static const field_t k_nbr[16] = { { VF_REFER0_NBR }, { VF_REFER1_NBR }, { VF_REFER2_NBR }, { VF_REFER3_NBR }, { VF_REFER4_NBR }, { VF_REFER5_NBR }, { VF_REFER6_NBR }, { VF_REFER7_NBR }, { VF_REFER8_NBR }, { VF_REFER9_NBR }, { VF_REFER10_NBR }, { VF_REFER11_NBR }, { VF_REFER12_NBR }, { VF_REFER13_NBR }, { VF_REFER14_NBR }, { VF_REFER15_NBR } };
static const field_t k_plist[16] = { { VF_PINIT_RLIST_F0 }, { VF_PINIT_RLIST_F1 }, { VF_PINIT_RLIST_F2 }, { VF_PINIT_RLIST_F3 }, { VF_PINIT_RLIST_F4 }, { VF_PINIT_RLIST_F5 }, { VF_PINIT_RLIST_F6 }, { VF_PINIT_RLIST_F7 }, { VF_PINIT_RLIST_F8 }, { VF_PINIT_RLIST_F9 }, { VF_PINIT_RLIST_F10 }, { VF_PINIT_RLIST_F11 }, { VF_PINIT_RLIST_F12 }, { VF_PINIT_RLIST_F13 }, { VF_PINIT_RLIST_F14 }, { VF_PINIT_RLIST_F15 } };
static const field_t k_blist0[16] = { { VF_INIT_RLIST_F0 }, { VF_INIT_RLIST_F1 }, { VF_INIT_RLIST_F2 }, { VF_INIT_RLIST_F3 }, { VF_INIT_RLIST_F4 }, { VF_INIT_RLIST_F5 }, { VF_INIT_RLIST_F6 }, { VF_INIT_RLIST_F7 }, { VF_INIT_RLIST_F8 }, { VF_INIT_RLIST_F9 }, { VF_INIT_RLIST_F10 }, { VF_INIT_RLIST_F11 }, { VF_INIT_RLIST_F12 }, { VF_INIT_RLIST_F13 }, { VF_INIT_RLIST_F14 }, { VF_INIT_RLIST_F15 } };
static const field_t k_blist1[16] = { { VF_INIT_RLIST_B0 }, { VF_INIT_RLIST_B1 }, { VF_INIT_RLIST_B2 }, { VF_INIT_RLIST_B3 }, { VF_INIT_RLIST_B4 }, { VF_INIT_RLIST_B5 }, { VF_INIT_RLIST_B6 }, { VF_INIT_RLIST_B7 }, { VF_INIT_RLIST_B8 }, { VF_INIT_RLIST_B9 }, { VF_INIT_RLIST_B10 }, { VF_INIT_RLIST_B11 }, { VF_INIT_RLIST_B12 }, { VF_INIT_RLIST_B13 }, { VF_INIT_RLIST_B14 }, { VF_INIT_RLIST_B15 } };

uint32_t vc8kd_h264_stride(unsigned wmbs)
{
    return (wmbs * 64 + 127) & ~127u;               /* a row of 4x4 tiles, 128-byte aligned */
}

uint32_t vc8kd_h264_slot_size(unsigned wmbs, unsigned hmbs, vc8kd_h264_slot_t *off)
{
    uint32_t stride = vc8kd_h264_stride(wmbs);
    uint32_t luma = stride * hmbs * 4, chroma = stride * hmbs * 2;
    off->y = 0;
    off->c = (luma + 127) & ~127u;
    off->sync = (off->c + chroma + 127) & ~127u;
    off->mv = off->sync + 128;                      /* the 32 bytes, padded */
    /* direct-mode motion vectors: 80 bytes a macroblock in the High 10
     * pipeline */
    return (off->mv + wmbs * hmbs * 80 + 4095) & ~4095u;
}

void vc8kd_h264_tab_init(uint8_t *tab)
{
    memset(tab, 0, VC8KD_H264_TAB_SIZE);
    /* 32-bit words as the core reads them: the first context's (m, n) in
     * the high half */
    uint32_t *w = (uint32_t *)(void *)tab;
    for (unsigned i = 0; i < sizeof k_h264_cabac_init / sizeof k_h264_cabac_init[0]; ++i) w[i] = k_h264_cabac_init[i];
}

int vc8kd_h264_regs(uint32_t *r, const vc8kd_h264_in_t *in, uint8_t *tab, uint32_t tab_phys)
{
    const h264_pic_t *p = in->pic;
    const h264_sps_t *s = p->sps;
    const h264_pps_t *q = p->pps;
    const h264_dpb_t *d = in->dpb;
    if (!s || !q || d->cur < 0) return -2;
    memset(r, 0, VC8KD_REGS * sizeof *r);

    /* the bus and timeouts, as for H.265 */
    SET(r, VF_DEC_MODE, VC8KD_MODE_H264);
    SET(r, VF_DEC_OUT_EC_BYPASS, 1);
    SET(r, VF_DEC_CLK_GATE_E, 1);
    /* the tables' 32-bit words swapped in pairs, as the stock application
     * has it (swreg2 0x3400): the table buffer is little-endian words */
    SET(r, VF_DEC_TAB_SWAP, 3);
    SET(r, VF_APF_THRESHOLD, 8);
    SET(r, VF_DEC_BUSWIDTH, 2);
    SET(r, VF_DEC_MAX_BURST, 16);
    SET(r, VF_DEC_AXI_RD_ID, 16);
    SET(r, VF_TIMEOUT_OVERRIDE_E, 1);
    SET(r, VF_TIMEOUT_CYCLES, 0x5000000);
    SET(r, VF_EXT_TIMEOUT_OVERRIDE_E, 1);
    SET(r, VF_EXT_TIMEOUT_CYCLES, 0x5000000);
    SET(r, VF_BUFFER_EMPTY_INT_E, 1);
    SET(r, VF_PRED_BC_TAP_0_0, 1);                  /* the 6-tap luma filter: 1, -5, 20 */
    SET(r, VF_PRED_BC_TAP_0_1, (uint32_t)-5);
    SET(r, VF_PRED_BC_TAP_0_2, 20);

    /* the picture, in 8x8 "coding blocks" (the pipeline is HEVC's) */
    SET(r, VF_MIN_CB_SIZE, 3);
    SET(r, VF_MAX_CB_SIZE, 4);
    SET(r, VF_PIC_WIDTH_IN_CBS, s->width_mbs * 2);
    SET(r, VF_PIC_HEIGHT_IN_CBS, s->height_mbs * 2);
    SET(r, VF_PIC_WIDTH_4X4, s->width_mbs * 4);
    SET(r, VF_PIC_HEIGHT_4X4, s->height_mbs * 4);
    SET(r, VF_BIT_DEPTH_Y_MINUS8, s->bit_depth_luma - 8);
    SET(r, VF_BIT_DEPTH_C_MINUS8, s->bit_depth_chroma - 8);
    SET(r, VF_REF_FRAMES, s->max_num_ref_frames);
    SET(r, VF_FRAMENUM_LEN, s->log2_max_frame_num);
    SET(r, VF_FRAMENUM, p->frame_num);
    SET(r, VF_DIR_8X8_INFER_E, s->direct_8x8_inference);
    SET(r, VF_PIC_TOPFIELD_E, 1);
    SET(r, VF_BLACKWHITE_E, s->profile_idc >= 100 && s->chroma_format_idc == 0);

    /* the picture parameter set */
    SET(r, VF_INIT_QP, (uint32_t)q->pic_init_qp);
    SET(r, VF_REFIDX0_ACTIVE, q->num_ref_idx_l0_default);
    SET(r, VF_REFIDX1_ACTIVE, q->num_ref_idx_l1_default);
    SET(r, VF_CONST_INTRA_E, q->constrained_intra_pred);
    SET(r, VF_FILT_CTRL_PRES, q->deblocking_filter_control_present);
    SET(r, VF_RDPIC_CNT_PRES, q->redundant_pic_cnt_present);
    SET(r, VF_WEIGHT_PRED_E, q->weighted_pred);
    SET(r, VF_WEIGHT_BIPR_IDC, q->weighted_bipred_idc);
    SET(r, VF_TRANSFORM_8X8_E, q->transform_8x8_mode);
    SET(r, VF_CH_QP_OFFSET, (uint32_t)q->chroma_qp_index_offset);
    SET(r, VF_CH_QP_OFFSET2, (uint32_t)q->second_chroma_qp_index_offset);
    SET(r, VF_CABAC_E, q->entropy_coding_mode);
    SET(r, VF_PPS_ID, q->id);

    /* the slice header: what the core skips, and what it cannot know */
    SET(r, VF_IDR_PIC_E, p->idr);
    SET(r, VF_IDR_PIC_ID_H10, p->idr_pic_id);
    SET(r, VF_POC_LENGTH, p->poc_bits);
    SET(r, VF_REFPIC_MK_LEN, p->marking_bits);
    SET(r, VF_WRITE_MVS_E, p->nal_ref_idc != 0);
    SET(r, VF_PICORD_COUNT_E, 1);

    /* The references. On this core the reference registers are entries
     * of a list, not DPB slots: entry i's buffers, frame number (or
     * long-term index), validity and long-term flag; the initial lists
     * name entries. With slots there (as VeriSilicon's code for its own
     * cores has it) an XM8536E predicted from the wrong pictures, old ones
     * showing through. The entries are the P list's order, so its initial
     * list is 0, 1, 2 ...; the B lists name the same entries. Unused
     * entries point at the current picture's buffers, so a broken stream
     * reads valid memory. */
    const vc8kd_h264_slot_t *cur = &in->slot[d->cur];
    uint8_t ent_of_slot[H264_MAX_DPB];
    memset(ent_of_slot, 0, sizeof ent_of_slot);
    uint32_t valid = 0, lterm = 0;
    unsigned n_ent = p->n_list_p < 16 ? p->n_list_p : 16;
    int32_t *poc = (int32_t *)(void *)(tab + VC8KD_H264_POC_AT);
    for (unsigned i = 0; i < 16; ++i) {
        unsigned sl = i < n_ent ? p->list_p[i] : (unsigned)d->cur;
        const vc8kd_h264_slot_t *b = i < n_ent ? &in->slot[sl] : cur;
        putf(r, &k_ref_y[i], b->y);
        putf(r, &k_ref_c[i], b->c);
        putf(r, &k_ref_d[i], b->mv);
        poc[2 * i] = i < n_ent ? d->slot[sl].poc_top : 0;
        poc[2 * i + 1] = i < n_ent ? d->slot[sl].poc_bottom : 0;
        if (i >= n_ent) continue;
        ent_of_slot[sl] = (uint8_t)i;
        valid |= 1u << (31 - i);
        if (d->slot[sl].ref == 2) {
            lterm |= 1u << (31 - i);
            putf(r, &k_nbr[i], d->slot[sl].lt_idx);
        } else {
            putf(r, &k_nbr[i], d->slot[sl].frame_num);
        }
    }
    poc[32] = p->poc;
    poc[33] = 0;
    SET(r, VF_REFER_VALID_E, valid);
    SET(r, VF_REFER_LTERM_E, lterm);
    for (unsigned i = 0; i < 16; ++i) {
        putf(r, &k_plist[i], i);
        putf(r, &k_blist0[i], i < p->n_list_b ? ent_of_slot[p->list_b0[i]] : i);
        putf(r, &k_blist1[i], i < p->n_list_b ? ent_of_slot[p->list_b1[i]] : i);
    }

    /* the current picture */
    SET(r, VF_DEC_OUT_YBASE_LSB, cur->y);
    SET(r, VF_DEC_OUT_CBASE_LSB, cur->c);
    SET(r, VF_DEC_OUT_DBASE_LSB, cur->mv);
    uint32_t stride = vc8kd_h264_stride(s->width_mbs);
    SET(r, VF_DEC_OUT_Y_STRIDE, stride);
    SET(r, VF_DEC_OUT_C_STRIDE, stride);

    /* the table buffer: the scaling lists when the stream has any (the
     * POCs went in above, by entry) */
    if (q->scaling_matrix_present) {
        /* each list's coefficients four to a big-endian word, the six 4x4
         * lists then the two 8x8 ones */
        uint8_t *t = tab + VC8KD_H264_SCALE_AT;
        for (unsigned i = 0; i < 6; ++i)
            for (unsigned j = 0; j < 16; j += 4) {
                t[0] = q->scaling_4x4[i][j + 3];
                t[1] = q->scaling_4x4[i][j + 2];
                t[2] = q->scaling_4x4[i][j + 1];
                t[3] = q->scaling_4x4[i][j];
                t += 4;
            }
        for (unsigned i = 0; i < 2; ++i)
            for (unsigned j = 0; j < 64; j += 4) {
                t[0] = q->scaling_8x8[i][j + 3];
                t[1] = q->scaling_8x8[i][j + 2];
                t[2] = q->scaling_8x8[i][j + 1];
                t[3] = q->scaling_8x8[i][j];
                t += 4;
            }
        SET(r, VF_TYPE1_QUANT_E, 1);
    }
    SET(r, VF_QTABLE_BASE_LSB, tab_phys);

    /* the stream: from its 16-byte aligned base, the first byte's bit */
    uint32_t base = in->strm & ~15u, skip = in->strm & 15u;
    SET(r, VF_START_CODE_E, 1);
    SET(r, VF_STREAM_BASE_LSB, base);
    SET(r, VF_STRM_START_BIT, skip * 8);
    SET(r, VF_STREAM_LEN, in->strm_len + skip);
    SET(r, VF_STRM_BUFFER_LEN, (in->strm_buf ? in->strm_buf : in->strm_len) + skip);

    /* the post-processor: the cropped picture scaled to the output */
    if (in->out.y) {
        unsigned vw = s->width - s->crop_left - s->crop_right, vh = s->height - s->crop_top - s->crop_bottom;
        if (in->pp384) {
            vc8kd_pp384(r, vw, vh, s->crop_left, s->crop_top, in->out.w, in->out.h, in->out.y, in->out.c,
                        in->out.stride);
        } else {
            /* the XM8536D's post-processor reads the rows below a shorter
             * window as chroma (vc8kd_h265.c): the bottom crop is not
             * applied, as there */
            vc8kd_pp(r, vw, s->height - s->crop_top, s->crop_left, s->crop_top, in->out.w, in->out.h);
            SET(r, VF_PP_OUT_LU_BASE_U_LSB, in->out.y);
            SET(r, VF_PP_OUT_CH_BASE_U_LSB, in->out.c);
            SET(r, VF_PP_OUT_Y_STRIDE, in->out.stride);
            SET(r, VF_PP_OUT_C_STRIDE, in->out.stride);
        }
    }
    return 0;
}
