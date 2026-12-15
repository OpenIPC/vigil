/* SPDX-License-Identifier: GPL-3.0-or-later */
/* thread_none.c — vg_thread.h where threads have no names vigil sets
 * (Windows so far). */
#include "vg_thread.h"

void vg_thread_name(const char *fmt, ...)
{
    (void)fmt;
}
