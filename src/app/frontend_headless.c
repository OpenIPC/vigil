/* SPDX-License-Identifier: GPL-3.0-or-later */
/* frontend_headless.c — no display: log each channel's status every 10 s
 * and the events as they happen. */
#include <stdio.h>

#include "frontend.h"
#include "ui_i18n.h"

/* The menus' languages are not in this build: the status texts it shares
 * with them stay English. */
const char *ui_t(const char *en) { return en; }

int frontend_zero_feed(unsigned w, unsigned h, unsigned fps, int (*watched)(void), char *why, size_t cap)
{
    (void)w, (void)h, (void)fps, (void)watched;
    snprintf(why, cap, "no screen (vigild runs without its UI)");
    return -1;
}

void frontend_zero_feed_stop(void) {}

int frontend_run(int run_secs, volatile sig_atomic_t *stop, void (*tick)(void))
{
    return frontend_run_quiet(run_secs, stop, tick);
}
