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

typedef struct afe_driver {
    afe_chip_t chip;
    uint8_t id_bank;            /* bank holding DEV_ID at 0xF4 */
    uint8_t dev_id;
    const afe_caps_t *caps;
    /* A name for this revision (rev_id from 0xF5), NULL for caps->name. */
    const char *(*rev_name)(uint8_t rev);
    int (*init)(afe_dev_t *d);
    int (*set_inputs)(afe_dev_t *d, const afe_fmt_t *fmts);
    /* dry: check that the chip can, write nothing. */
    int (*set_port)(afe_dev_t *d, int port, const afe_port_cfg_t *cfg, int dry);
    int (*port_rate)(const afe_dev_t *d, const afe_port_cfg_t *cfg);
    int (*detect)(afe_dev_t *d, int in, afe_status_t *st);
    int (*video_loss)(afe_dev_t *d, uint32_t *mask);
} afe_driver_t;

extern const afe_driver_t afe_nvp6114, afe_nvp6134, afe_nvp6158;
extern const afe_driver_t afe_nvp1914, afe_nvp1918, afe_nvp1918c;

/* Register access through the device's bank cache: 0 or AFE_EIO. */
int nvp_wr(afe_dev_t *d, uint8_t bank, uint8_t reg, uint8_t val);
int nvp_rd(afe_dev_t *d, uint8_t bank, uint8_t reg, uint8_t *val);
int nvp_rmw(afe_dev_t *d, uint8_t bank, uint8_t reg, uint8_t mask, uint8_t val);
int nvp_wr_table(afe_dev_t *d, const afe_reg_t *t, unsigned n);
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
 * register maps): status in bank 0, output ports in bank 1. */
int nvp_uni_set_port(afe_dev_t *d, int port, const afe_port_cfg_t *cfg, int dry);
int nvp_uni_port_rate(const afe_dev_t *d, const afe_port_cfg_t *cfg);
int nvp_uni_video_loss(afe_dev_t *d, uint32_t *mask);
int nvp_uni_detect(afe_dev_t *d, int in, afe_status_t *st);
int nvp_uni_init(afe_dev_t *d);
/* NVP6134C 7.3's classifier code (bank 5+ch, 0xF0) to a format. */
afe_fmt_t nvp_uni_classify(uint8_t code);

/* Generated from the datasheets (afe_nvp_tables.c). */
#define NVP_TABLE(name) extern const afe_reg_t name[]; extern const unsigned name##_len
NVP_TABLE(nvp1914_ntsc); NVP_TABLE(nvp1914_pal);
NVP_TABLE(nvp1914_ntsc_960h); NVP_TABLE(nvp1914_ntsc_720h);
NVP_TABLE(nvp1914_pal_960h); NVP_TABLE(nvp1914_pal_720h);
NVP_TABLE(nvp1918_ntsc); NVP_TABLE(nvp1918_pal);
NVP_TABLE(nvp1918_ntsc_960h); NVP_TABLE(nvp1918_ntsc_720h);
NVP_TABLE(nvp1918_pal_960h); NVP_TABLE(nvp1918_pal_720h);
NVP_TABLE(nvp1918c_ntsc); NVP_TABLE(nvp1918c_pal);
NVP_TABLE(nvp1918c_960h); NVP_TABLE(nvp1918c_720h);
NVP_TABLE(nvp6114_def); NVP_TABLE(nvp6114_30p); NVP_TABLE(nvp6114_25p);

#endif /* VIGIL_AFE_NVP_H */
