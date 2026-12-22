/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe_nvp.h — what the Nextchip drivers share inside the AFE layer. */
#ifndef VIGIL_AFE_NVP_H
#define VIGIL_AFE_NVP_H

#include "afe.h"

/* All six datasheets select the register bank by writing it to 0xFF
 * (BANK_SEL [3:0], e.g. NVP1914 p52, NVP6114 p47); the NVP6134C/6158C maps
 * do not list 0xFF but number their banks the same way. */
#define NVP_BANK_SEL 0xFF

typedef struct {
    uint8_t bank, reg, val;
} afe_reg_t;

/* A per-input picture register (afe_pic_*) of a chip whose layout is not
 * the NVP datasheets' bank 0 one: in the input's own bank (page), the
 * value in [lo + bits - 1 : lo], `step` register units a vigil unit (0:
 * one per -step units), signed or wrapping. reg 0: the chip has none. */
typedef struct {
    uint8_t reg, lo, bits, sign, wrap;
    int8_t step;
    uint8_t reg2;               /* written the same value too (Techwell's U and V saturation), 0 none */
    /* In bank 0 at reg + input (the Jaguar1's layout), not in the
     * input's own page. */
    uint8_t per_ch;
} afe_pic_reg_t;

/* A set-up sequence with read-modify-writes (Techpoint's): kind, bank
 * (page), register, the bits written (0xFF: all, a plain write), value;
 * AFE_SEQ_SLEEP's pause in val, ms. */
typedef struct {
    uint8_t kind, bank, reg, mask, val;
} afe_seq_t;
enum { AFE_SEQ_W, AFE_SEQ_RMW, AFE_SEQ_SLEEP_K };
#define AFE_SEQ_SLEEP(ms) { AFE_SEQ_SLEEP_K, 0, 0, 0, (ms) }
int afe_run_seq(afe_dev_t *d, const afe_seq_t *t, unsigned n);

typedef struct afe_driver {
    afe_chip_t chip;
    /* Techpoint: identified by 0xFE = 0x28 and dev_id at 0xFF (no bank
     * written), at AFE_ADDR_TP_FIRST.. */
    uint8_t techpoint;
    /* TI's TVP5150: identified by 0x80-0x83 (dev_id: 0x81, rev_id: 0x82)
     * at AFE_ADDR_TI_FIRST.., nothing written. */
    uint8_t ti;
    /* The bank (page) select register; 0: NVP_BANK_SEL. */
    uint8_t bank_reg;
    uint8_t id_bank;            /* bank holding DEV_ID at 0xF4 */
    uint8_t dev_id;
    const afe_caps_t *caps;
    /* What identification gives where the ID is shared with a smaller
     * chip (afe_full_inputs gives `caps`); NULL: `caps`. */
    const afe_caps_t *caps_probe;
    /* A name for this revision (rev_id from 0xF5), NULL for caps->name. */
    const char *(*rev_name)(uint8_t rev);
    /* The caps this revision has, given the ones identification picked
     * (caps_probe, or caps); NULL: those. */
    const afe_caps_t *(*rev_caps)(uint8_t rev, const afe_caps_t *caps);
    int (*init)(afe_dev_t *d);
    int (*set_inputs)(afe_dev_t *d, const afe_fmt_t *fmts);
    /* dry: check that the chip can, write nothing. */
    int (*set_port)(afe_dev_t *d, int port, const afe_port_cfg_t *cfg, int dry);
    /* The output ports set up on (d->ports_set), every other one off
     * (Hi-Z); NULL: the chip leaves them as they are. */
    int (*ports_only)(afe_dev_t *d);
    int (*port_rate)(const afe_dev_t *d, const afe_port_cfg_t *cfg);
    int (*detect)(afe_dev_t *d, int in, afe_status_t *st);
    int (*video_loss)(afe_dev_t *d, uint32_t *mask);
    /* Coax camera control (afe.h, afe_coax_*); NULL: none. `p` is never
     * AUTO here: afe.c resolves it with coax_auto first. */
    int (*coax_auto)(const afe_dev_t *d, int in);           /* the format's protocol, 0 none */
    uint32_t (*coax_cmds)(const afe_dev_t *d, int in, int p);
    int (*coax_init)(afe_dev_t *d, int in, int p);
    int (*coax_send)(afe_dev_t *d, int in, int p, int cmd);
    /* afe_coax_rate; NULL: none */
    int (*coax_rate)(afe_dev_t *d, int in, int nrt);
    /* Picture registers when not the NVP bank 0 layout; NULL: that. */
    const afe_pic_reg_t *pic;
    /* Techwell: no page register at all (the 4-input chips); `bank`
     * arguments are ignored and nothing is ever written to select one. */
    uint8_t flat;
    /* Where input `in`'s picture registers are when not in its own bank:
     * the bank, and an offset added to each afe_pic_reg_t's registers.
     * NULL: bank `in`, offset 0. */
    void (*pic_loc)(const afe_dev_t *d, int in, uint8_t *bank, uint8_t *off);
    /* Channel `in` back in the chip's no-video mode, where its format
     * classifier reads whatever comes (afe_input_detect); NULL: none. */
    int (*detect_mode)(afe_dev_t *d, int in);
    /* afe_audio_out; NULL: AFE_EUNSUP. */
    int (*audio_out)(afe_dev_t *d, int idx, int n);
} afe_driver_t;

/* afe_nvp6134_coax.c */
int nvp6134_coax_auto(const afe_dev_t *d, int in);
uint32_t nvp6134_coax_cmds(const afe_dev_t *d, int in, int p);
int nvp6134_coax_init(afe_dev_t *d, int in, int p);
int nvp6134_coax_send(afe_dev_t *d, int in, int p, int cmd);

extern const afe_driver_t afe_nvp6114, afe_nvp6134, afe_nvp6158;
extern const afe_driver_t afe_nvp6134_91;
extern const afe_driver_t afe_tvp5150, afe_tvp5151;
const char *nvp11xx_rev_name(uint8_t rev, const char *v11);
extern const afe_driver_t afe_nvp1914, afe_nvp1918, afe_nvp1918c;
extern const afe_driver_t afe_nvp6124, afe_nvp6124b, afe_nvp6114a, afe_tp2823;
/* Techwell (afe_tw286x.c): the driver of the chip whose ID (0xFF [7:3])
 * this is, NULL none. */
const afe_driver_t *tw286x_match(uint8_t dev_id);
/* Techpoint (afe_tp2823.c, afe_tp2825.c, afe_tp_rk.c) */
extern const afe_driver_t afe_tp2802, afe_tp2822, afe_tp2825, afe_tp2850, afe_tp2860;
extern const afe_driver_t afe_tp2855, afe_tp2815, afe_tp9930;
/* Nextchip's newer parts */
extern const afe_driver_t afe_nvp6168c, afe_nvp6168, afe_nvp6188, afe_nvp6188_d3, afe_jaguar1,
    afe_nvp6158_4p;
/* The MIPI CSI-2 chips' link (afe_nvp6188.c; afe.h, mipi_lanes): port 0
 * only, VC n = input n; the arbiter's channel enables in bank 0x20 0x00. */
int nc_mipi_port_check(const afe_dev_t *d, int port, const afe_port_cfg_t *cfg);
int nc_mipi_enable(afe_dev_t *d, const afe_port_cfg_t *cfg);

/* Register access through the device's bank cache: 0 or AFE_EIO. */
int nvp_wr(afe_dev_t *d, uint8_t bank, uint8_t reg, uint8_t val);
int nvp_rd(afe_dev_t *d, uint8_t bank, uint8_t reg, uint8_t *val);
int nvp_rmw(afe_dev_t *d, uint8_t bank, uint8_t reg, uint8_t mask, uint8_t val);
int nvp_wr_table(afe_dev_t *d, const afe_reg_t *t, unsigned n);
/* ---- per-channel register sequences ------------------------------------
 * The vendor drivers set a channel up by long straight-line sequences in
 * which the bank and the register follow the channel number (bank 5+ch,
 * register 0x81+ch, 0x50+4*ch, bank 0x0A+ch/2 at 0x74+0x80*(ch&1) ...).
 * A table of nvp_chop_t holds such a sequence once, for channel 0, with
 * how each entry moves with the channel; nvp_run_chops() plays it for one.
 * op: [2:0] register step per channel, [4:3] bank step, [7:5] kind. */
typedef struct {
    uint8_t op, bank, reg, val;
} nvp_chop_t;

#define NVP_R1   0x01   /* reg + ch */
#define NVP_R4   0x02   /* reg + 4*ch */
#define NVP_R6   0x03   /* reg + 6*ch */
#define NVP_R7   0x04   /* reg + 7*ch */
#define NVP_R10  0x05   /* reg + 0x10*ch */
#define NVP_R20  0x06   /* reg + 0x20*ch */
#define NVP_R80  0x07   /* reg + 0x80*(ch&1) */
#define NVP_BCH  0x08   /* bank + ch */
#define NVP_BCH2 0x10   /* bank + ch/2 */
#define NVP_CLR  0x20   /* clear bit ch of the register (read-modify-write) */
#define NVP_SET  0x40   /* set bit ch */
#define NVP_WEVEN 0x80  /* write on an even channel only */
#define NVP_WODD 0xA0   /* write on an odd channel only */
#define NVP_CLR4 0xC0   /* clear bit ch+4 */
#define NVP_SET4 0xE0   /* set bit ch+4 */
#define NVP_SLEEP(ms) { 0x60, 0, 0, (ms) }   /* pause, ms */
int nvp_run_chops(afe_dev_t *d, int ch, const nvp_chop_t *t, unsigned n);
#define NVP_RUN(d, ch, t) nvp_run_chops((d), (ch), t, t##_len)
/* nvp_chop_t with a mask, for drivers that write register fields
 * (the Jaguar1's vd_register_set with its bit position and size): a W
 * kind writes only `mask`'s bits (0xFF: the whole register); mask 0 writes
 * val + ch (the Jaguar1's channel-ID register). The other kinds as above. */
typedef struct {
    uint8_t op, bank, reg, mask, val;
} nvp_chopm_t;
#define NVP_SLEEPM(ms) { 0x60, 0, 0, 0, (ms) }
int nvp_run_chopm(afe_dev_t *d, int ch, const nvp_chopm_t *t, unsigned n);
void nvp_sleep(afe_dev_t *d, unsigned ms);

/* Write back every port configured so far (after a mode table); dry:
 * only check that they still can be with the inputs' formats. */
int nvp_reapply_ports(afe_dev_t *d, int dry);

/* The byte rate of one input's picture on a port, kHz; 0 for NONE. The
 * chips' clocks are fixed steps, so this is the step a format needs. */
typedef int (*nvp_rate_fn)(afe_fmt_t f);
/* A port's byte rate: the fastest slot times the multiplexing. */
int nvp_port_rate(const afe_dev_t *d, const afe_port_cfg_t *cfg, nvp_rate_fn rate);
/* Validate the generic parts of a port configuration. */
int nvp_port_check(const afe_dev_t *d, int port, const afe_port_cfg_t *cfg);
/* The one format shared by every set input, AFE_FMT_NONE when none is
 * set, AFE_ECOMBO (as a negative afe_fmt_t) when they differ. */
int nvp_one_format(const afe_dev_t *d, const afe_fmt_t *fmts);

/* The NVP6134C's layout, shared by the NVP6158C (same addresses in both
 * register maps): status in bank 0, output ports in bank 1. The vendor
 * drivers' port modes differ between the two in a few values: a profile
 * gives them. */
typedef struct {
    uint8_t oclk;       /* VPORT_x_OCLK_SEL byte: selector [7:4], delay [3:0] */
    uint8_t tm;         /* bank 1 0xA0+port ("TM clock mode") */
    int16_t cif;        /* bank 1 0xE4/0xE5 ("2mix cif"), -1 not written */
} nvp_uni_mode_t;
typedef nvp_uni_mode_t (*nvp_uni_prof_fn)(const afe_dev_t *d, const afe_port_cfg_t *cfg, int rate, int clk);
int nvp_uni_port(afe_dev_t *d, int port, const afe_port_cfg_t *cfg, int dry, nvp_uni_prof_fn prof);
/* The same at the chip's port number `psel` (nvp_uni_port: port + 1). */
int nvp_uni_port_sel(afe_dev_t *d, int psel, const afe_port_cfg_t *cfg, int dry, nvp_uni_prof_fn prof);
int nvp_uni_set_port(afe_dev_t *d, int port, const afe_port_cfg_t *cfg, int dry);
int nvp_uni_ports_only(afe_dev_t *d);
int nvp_uni_port_rate(const afe_dev_t *d, const afe_port_cfg_t *cfg);
int nvp_uni_video_loss(afe_dev_t *d, uint32_t *mask);
int nvp_uni_detect(afe_dev_t *d, int in, afe_status_t *st);
int nvp_uni_init(afe_dev_t *d);
/* The bank 9 0x40+ch restart both drivers end a channel's set-up with:
 * 0x61, 35 ms, then 0x60 for SD or 0x00. */
int nvp_uni_restart(afe_dev_t *d, int ch, int sd);
/* NVP6134C 7.3's classifier code (bank 5+ch, 0xF0) to a format. */
afe_fmt_t nvp_uni_classify(uint8_t code);

/* Generated from the datasheets (afe_nvp_tables.c). */
#define NVP_TABLE(name) extern const afe_reg_t name[]; extern const unsigned name##_len
NVP_TABLE(nvp6114_def);

/* From the vendor's NVP6134C driver (afe_nvp6134_seq.c, generated). */
#define NVP_SEQ(name) extern const nvp_chop_t name[]; extern const unsigned name##_len
NVP_SEQ(nvp6134_seq_common); NVP_SEQ(nvp6134_seq_novideo);
NVP_SEQ(nvp6134_seq_cvbs_ntsc_d1); NVP_SEQ(nvp6134_seq_cvbs_pal_d1);
NVP_SEQ(nvp6134_seq_cvbs_ntsc_960h); NVP_SEQ(nvp6134_seq_cvbs_pal_960h);
NVP_SEQ(nvp6134_seq_ahd_720p25); NVP_SEQ(nvp6134_seq_ahd_720p30);
NVP_SEQ(nvp6134_seq_ahd_720p50); NVP_SEQ(nvp6134_seq_ahd_720p60);
NVP_SEQ(nvp6134_seq_ahd_1080p25); NVP_SEQ(nvp6134_seq_ahd_1080p30);
NVP_SEQ(nvp6134_seq_ahd_3m18); NVP_SEQ(nvp6134_seq_ahd_4m15); NVP_SEQ(nvp6134_seq_ahd_5m12);
NVP_SEQ(nvp6134_seq_tvi_720p25); NVP_SEQ(nvp6134_seq_tvi_720p30);
NVP_SEQ(nvp6134_seq_tvi_1080p25); NVP_SEQ(nvp6134_seq_tvi_1080p30);
NVP_SEQ(nvp6134_seq_cvi_720p25); NVP_SEQ(nvp6134_seq_cvi_720p30);
NVP_SEQ(nvp6134_seq_cvi_1080p25); NVP_SEQ(nvp6134_seq_cvi_1080p30);
/* From HiSilicon's Hi3520DV200 SDK NVP6114 driver (afe_nvp6114_seq.c). */
NVP_SEQ(nvp6114_seq_30p); NVP_SEQ(nvp6114_seq_25p);
NVP_SEQ(nvp6114_seq_ahd_ntsc); NVP_SEQ(nvp6114_seq_ahd_pal);
NVP_SEQ(nvp6114_seq_960h_ntsc); NVP_SEQ(nvp6114_seq_960h_pal);
/* From Grain Media's GM8136 SDK NVP19xx drivers (afe_nvp19xx_seq.c). */
#define NVP19_SEQS(c) NVP_SEQ(c##_seq_ntsc); NVP_SEQ(c##_seq_pal); \
    NVP_SEQ(c##_seq_ntsc_720h); NVP_SEQ(c##_seq_ntsc_960h); \
    NVP_SEQ(c##_seq_pal_720h); NVP_SEQ(c##_seq_pal_960h)
NVP19_SEQS(nvp1914); NVP19_SEQS(nvp1918); NVP19_SEQS(nvp1918c);
/* From Rockchip's port of the NVP6158 driver (afe_nvp6158_seq.c, generated). */
NVP_SEQ(nvp6158_seq_init); NVP_SEQ(nvp6158_seq_novideo);
NVP_SEQ(nvp6158_seq_cvbs_ntsc_d1); NVP_SEQ(nvp6158_seq_cvbs_pal_d1);
NVP_SEQ(nvp6158_seq_cvbs_ntsc_960h); NVP_SEQ(nvp6158_seq_cvbs_pal_960h);
NVP_SEQ(nvp6158_seq_ahd_720p25); NVP_SEQ(nvp6158_seq_ahd_720p30);
NVP_SEQ(nvp6158_seq_ahd_720p50); NVP_SEQ(nvp6158_seq_ahd_720p60);
NVP_SEQ(nvp6158_seq_ahd_1080p25); NVP_SEQ(nvp6158_seq_ahd_1080p30);
NVP_SEQ(nvp6158_seq_ahd_3m18); NVP_SEQ(nvp6158_seq_ahd_4m15); NVP_SEQ(nvp6158_seq_ahd_5m12);
NVP_SEQ(nvp6158_seq_ahd_8m7);
NVP_SEQ(nvp6158_seq_tvi_720p25); NVP_SEQ(nvp6158_seq_tvi_720p30);
NVP_SEQ(nvp6158_seq_tvi_1080p25); NVP_SEQ(nvp6158_seq_tvi_1080p30);
NVP_SEQ(nvp6158_seq_cvi_720p25); NVP_SEQ(nvp6158_seq_cvi_720p30);
NVP_SEQ(nvp6158_seq_cvi_1080p25); NVP_SEQ(nvp6158_seq_cvi_1080p30);

/* From the Hi3521A SDK's NVP6124 driver and Rockchip's NVP6124B one
 * (afe_nvp6124_seq.c, generated). */
NVP_SEQ(nvp6124_seq_common_ntsc); NVP_SEQ(nvp6124_seq_common_pal); NVP_SEQ(nvp6124b_seq_common);
#define NVP6124_SEQS(c) NVP_SEQ(c##_seq_cvbs_ntsc_d1); NVP_SEQ(c##_seq_cvbs_pal_d1); \
    NVP_SEQ(c##_seq_cvbs_ntsc_960h); NVP_SEQ(c##_seq_cvbs_pal_960h); \
    NVP_SEQ(c##_seq_ahd_720p25); NVP_SEQ(c##_seq_ahd_720p30); \
    NVP_SEQ(c##_seq_ahd_720p50); NVP_SEQ(c##_seq_ahd_720p60); \
    NVP_SEQ(c##_seq_ahd_1080p25); NVP_SEQ(c##_seq_ahd_1080p30)
NVP6124_SEQS(nvp6124); NVP6124_SEQS(nvp6124b);

/* From the NVP6168 paths of Rockchip's NVP6158 driver (afe_nvp6168_seq.c,
 * generated by scripts/afe/nvp_vendor2.py). */
NVP_SEQ(nvp6168_seq_init); NVP_SEQ(nvp6168_seq_novideo);
NVP_SEQ(nvp6168_seq_cvbs_ntsc_960h); NVP_SEQ(nvp6168_seq_cvbs_pal_960h);
NVP_SEQ(nvp6168_seq_cvbs_ntsc_960h_4x); NVP_SEQ(nvp6168_seq_cvbs_pal_960h_4x);
NVP_SEQ(nvp6168_seq_ahd_720p25); NVP_SEQ(nvp6168_seq_ahd_720p30);
NVP_SEQ(nvp6168_seq_ahd_1080p25); NVP_SEQ(nvp6168_seq_ahd_1080p30);
NVP_SEQ(nvp6168_seq_ahd_1080p50); NVP_SEQ(nvp6168_seq_ahd_1080p60);
NVP_SEQ(nvp6168_seq_ahd_1080p12); NVP_SEQ(nvp6168_seq_ahd_1080p15);
NVP_SEQ(nvp6168_seq_ahd_960p25); NVP_SEQ(nvp6168_seq_ahd_960p30);
NVP_SEQ(nvp6168_seq_ahd_3m18); NVP_SEQ(nvp6168_seq_ahd_3m25); NVP_SEQ(nvp6168_seq_ahd_3m30);
NVP_SEQ(nvp6168_seq_ahd_4m15); NVP_SEQ(nvp6168_seq_ahd_4m25); NVP_SEQ(nvp6168_seq_ahd_4m30);
NVP_SEQ(nvp6168_seq_ahd_5m12); NVP_SEQ(nvp6168_seq_ahd_5m20);
NVP_SEQ(nvp6168_seq_ahd_8m7); NVP_SEQ(nvp6168_seq_ahd_8m12); NVP_SEQ(nvp6168_seq_ahd_8m15);
NVP_SEQ(nvp6168_seq_tvi_720p25); NVP_SEQ(nvp6168_seq_tvi_720p30);
NVP_SEQ(nvp6168_seq_tvi_1080p25); NVP_SEQ(nvp6168_seq_tvi_1080p30);
NVP_SEQ(nvp6168_seq_cvi_720p25); NVP_SEQ(nvp6168_seq_cvi_720p30);
NVP_SEQ(nvp6168_seq_cvi_1080p25); NVP_SEQ(nvp6168_seq_cvi_1080p30);
/* The coax transmitter's set-up per format (afe_nvp6168_seq.c, generated):
 * tx[i] to bank 3/4 register nvp6168_coax_tx_regs[i] (+0x80 the odd
 * channel), rx_src and rx_slice_lev to bank 5+ch 0x7C, 0x7D. */
#define NVP_COAX_TX 13
typedef struct {
    afe_fmt_t fmt;
    uint8_t   rx_src, rx_slice_lev;
    uint8_t   tx[NVP_COAX_TX];
} nvp_coax_tx_t;
extern const uint8_t nvp6168_coax_tx_regs[NVP_COAX_TX];
extern const nvp_coax_tx_t nvp6168_coax_tx[];
extern const unsigned nvp6168_coax_tx_len;
/* From Rockchip's NVP6188 driver (afe_nvp6188_seq.c, nvp_vendor2.py); each
 * format's arbiter triple: scale, 0x12+2ch, 0x13+2ch. */
#define NVP6188_SEQ(n) NVP_SEQ(nvp6188_seq_##n); extern const uint8_t nvp6188_arb_##n[3]
NVP_SEQ(nvp6188_seq_common); NVP_SEQ(nvp6188_seq_autodet); NVP6188_SEQ(novideo);
NVP6188_SEQ(cvbs_ntsc_960h); NVP6188_SEQ(cvbs_pal_960h); NVP6188_SEQ(ahd_720p25); NVP6188_SEQ(ahd_720p30);
NVP6188_SEQ(ahd_960p25); NVP6188_SEQ(ahd_960p30); NVP6188_SEQ(ahd_1080p25); NVP6188_SEQ(ahd_1080p30);
/* From Nextchip's Jaguar1 driver (afe_jaguar1_seq.c, nvp_vendor2.py); each
 * format's MIPI pair: arbiter scale, frame option. */
NVP_SEQ(jaguar1_seq_load); NVP_SEQ(jaguar1_seq_tx_756); NVP_SEQ(jaguar1_seq_tx_1242); NVP_SEQ(jaguar1_seq_arb);
#define JAGUAR1_SEQ(n) extern const nvp_chopm_t jaguar1_seq_##n[]; extern const unsigned jaguar1_seq_##n##_len; \
    extern const uint8_t jaguar1_mipi_##n[2]
JAGUAR1_SEQ(cvbs_ntsc_d1); JAGUAR1_SEQ(cvbs_pal_d1);
JAGUAR1_SEQ(ahd_720p25); JAGUAR1_SEQ(ahd_720p30); JAGUAR1_SEQ(ahd_720p50); JAGUAR1_SEQ(ahd_720p60);
JAGUAR1_SEQ(ahd_1080p25); JAGUAR1_SEQ(ahd_1080p30); JAGUAR1_SEQ(ahd_960p25); JAGUAR1_SEQ(ahd_960p30);
JAGUAR1_SEQ(tvi_720p25); JAGUAR1_SEQ(tvi_720p30); JAGUAR1_SEQ(tvi_1080p25); JAGUAR1_SEQ(tvi_1080p30);
JAGUAR1_SEQ(cvi_720p25); JAGUAR1_SEQ(cvi_720p30); JAGUAR1_SEQ(cvi_1080p25); JAGUAR1_SEQ(cvi_1080p30);

#endif /* VIGIL_AFE_NVP_H */
