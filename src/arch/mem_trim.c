/* SPDX-License-Identifier: GPL-3.0-or-later */
/* mem_trim.c — vg_mem.h with malloc_trim (glibc: every arena, 2.8 on). */
#include <malloc.h>

#include "vg_mem.h"

int vg_mem_give_back(void) { return malloc_trim(0); }
