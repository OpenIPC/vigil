/* SPDX-License-Identifier: GPL-3.0-or-later */
/* thread_linux.c — vg_thread.h on Linux: the thread's comm. */
#include <stdarg.h>
#include <stdio.h>
#include <sys/prctl.h>

#include "vg_thread.h"

void vg_thread_name(const char *fmt, ...)
{
    char name[16];                      /* TASK_COMM_LEN */
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(name, sizeof name, fmt, ap);
    va_end(ap);
    prctl(PR_SET_NAME, name, 0, 0, 0);
}
