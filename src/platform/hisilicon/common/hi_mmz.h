/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hi_mmz.h — how much of the media memory (MMZ) is free, as mmz.ko's
 * /proc/media-mem says it. For allocations a mode's memory plan does not
 * count (the Console's hardware JPEG): they are made only where they
 * leave the plan's margin free. Plain C, no SDK header: test_core checks
 * it. */
#ifndef HI_MMZ_H
#define HI_MMZ_H

#include <stdint.h>

/* The free KiB in the summary mmz.ko ends `path` with ("---MMZ_USE_INFO:
 * total size=...,used=...,remain=NKB(...)", every SDK of this family);
 * -1 when the file cannot be read or has no such line. */
long hi_mmz_free_kb(const char *path);
/* ... and the MMZ's whole size ("total size=NKB"): the Mode's video
 * memory (hal_mem_budget). */
long hi_mmz_total_kb(const char *path);

/* Whether `bytes` more of the MMZ still leave `margin_kb` free: 1 yes, or
 * when how much is free is not known (the allocation itself decides
 * then); 0 no. */
int hi_mmz_room(const char *path, uint64_t bytes, unsigned margin_kb);

#endif
