/* SPDX-License-Identifier: GPL-3.0-or-later */
/* mem_none.c — vg_mem.h for a C library without malloc_trim (musl). */
#include "vg_mem.h"

int vg_mem_give_back(void) { return 0; }
