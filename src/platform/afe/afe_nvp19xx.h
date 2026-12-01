/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe_nvp19xx.h — the 960H CVBS decoders' shared driver (afe_nvp19xx.c)
 * and what tells NVP1914, NVP1918 and NVP1918C apart. */
#ifndef VIGIL_AFE_NVP19XX_H
#define VIGIL_AFE_NVP19XX_H

#include "afe_nvp.h"

typedef struct {
    const nvp_chop_t *t;
    const unsigned *n;
} nvp19_seq_t;

/* A chip's modes as its vendor driver sets them: the standard's common
 * tables, then the width's writes (720H "SH720" or 960H, both 4 x 36 MHz
 * at 144 MHz). */
typedef struct {
    nvp19_seq_t ntsc, pal;
    nvp19_seq_t ntsc_720h, ntsc_960h, pal_720h, pal_960h;
} nvp19_variant_t;

#define NVP19_SEQ(name) { name, &name##_len }
#define NVP19_VARIANT(c) { NVP19_SEQ(c##_seq_ntsc), NVP19_SEQ(c##_seq_pal), \
    NVP19_SEQ(c##_seq_ntsc_720h), NVP19_SEQ(c##_seq_ntsc_960h), \
    NVP19_SEQ(c##_seq_pal_720h), NVP19_SEQ(c##_seq_pal_960h) }

int nvp19_init(afe_dev_t *d);
int nvp19_set_inputs(afe_dev_t *d, const nvp19_variant_t *v, const afe_fmt_t *fmts);
int nvp19_set_port(afe_dev_t *d, int port, const afe_port_cfg_t *cfg, int dry);
int nvp19_port_rate(const afe_dev_t *d, const afe_port_cfg_t *cfg);
int nvp19_detect(afe_dev_t *d, int in, afe_status_t *st);
int nvp19_video_loss(afe_dev_t *d, uint32_t *mask);

#endif /* VIGIL_AFE_NVP19XX_H */
