/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hi_zero.h — the zero channel in hardware on HiSilicon (hi3520dv200/hi_zero.c, common/hi_zero_mpp.c). */
#ifndef HI_ZERO_H
#define HI_ZERO_H

/* VO's device going down (0) for another output mode, and up (1). */
void hi_zero_vo(int up);

#endif /* HI_ZERO_H */
