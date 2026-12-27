/* SPDX-License-Identifier: GPL-3.0-or-later */
/* lost_src.h — the lost-things search's sampler from the recordings
 * (lost_job.h's lost_sampler_fn), set at start. */
#ifndef LOST_SRC_H
#define LOST_SRC_H

#include <stddef.h>
#include <stdint.h>

#include "lost.h"

int lost_src_sample(int cam1, int stream, uint64_t at_us, uint64_t within_us, const lost_box_t *box,
                    lost_sample_t *out, uint64_t *key_us, unsigned *pic_w, unsigned *pic_h, unsigned *shrink,
                    char *err, size_t cap);

#endif /* LOST_SRC_H */
