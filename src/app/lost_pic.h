/* SPDX-License-Identifier: GPL-3.0-or-later */
/* lost_pic.h — a lost thing's box read from a decoded picture into the
 * core's sample (lost.h): outside the core, which pixels never reach. */
#ifndef LOST_PIC_H
#define LOST_PIC_H

#include <stdint.h>

#include "lost.h"

/* The box's sample of a 4:2:0 picture (y w x h, u and v half that, rows
 * ys and cs bytes; u, v NULL: colour not known, taken as colour). 0, or
 * -1 (a box with no size, a picture of none). */
int lost_pic_sample(const uint8_t *y, unsigned ys, const uint8_t *u, const uint8_t *v, unsigned cs, unsigned w,
                    unsigned h, const lost_box_t *box, lost_sample_t *out);

#endif /* LOST_PIC_H */
