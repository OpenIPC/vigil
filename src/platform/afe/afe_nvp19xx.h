/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe_nvp19xx.h — the 960H CVBS decoders' shared driver (afe_nvp19xx.c)
 * and what tells NVP1914, NVP1918 and NVP1918C apart. */
#ifndef VIGIL_AFE_NVP19XX_H
#define VIGIL_AFE_NVP19XX_H

#include "afe_nvp.h"

typedef struct {
    const afe_reg_t *t;
    const unsigned *n;
} nvp19_table_t;

typedef struct {
    nvp19_table_t ntsc, pal;                /* whole-chip recommended settings, 960H */
    nvp19_table_t ntsc_960h, ntsc_720h;     /* the 960H/SH720 difference tables */
    nvp19_table_t pal_960h, pal_720h;
    /* The difference table lists bank 0 registers of channels 1-4 only;
     * channels 5-8 are the same registers 0x80 higher. */
    uint8_t mirror_ch58;
} nvp19_variant_t;

#define NVP19_TABLE(name) { name, &name##_len }

int nvp19_init(afe_dev_t *d);
int nvp19_set_inputs(afe_dev_t *d, const nvp19_variant_t *v, const afe_fmt_t *fmts);
int nvp19_set_port(afe_dev_t *d, int port, const afe_port_cfg_t *cfg, int dry);
int nvp19_port_rate(const afe_dev_t *d, const afe_port_cfg_t *cfg);
int nvp19_detect(afe_dev_t *d, int in, afe_status_t *st);
int nvp19_video_loss(afe_dev_t *d, uint32_t *mask);

#endif /* VIGIL_AFE_NVP19XX_H */
