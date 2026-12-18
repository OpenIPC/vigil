/* SPDX-License-Identifier: GPL-3.0-or-later */
/* kvm_app.h — the zero channel (kvm.h) on the UI's display: frontend_ui.c
 * attaches it once the display and the evdev reader are up. */
#ifndef KVM_APP_H
#define KVM_APP_H

#include "lvgl.h"

/* On the LVGL (main) thread. */
void kvm_attach(lv_display_t *disp);
void kvm_detach(void);

/* The zero channel's video stream where the platform encodes pictures
 * given to it (hal_zero.h, push): the screen composed here at `fps`,
 * w x h (at most the screen's, even), each handed to hal_zero_push from a
 * thread of its own until kvm_feed_stop. `watched` (NULL: always), asked
 * from that thread a few times a second, says whether anyone watches the
 * stream now: it is composed only then (and a few seconds after: kvm.c).
 * 0; -2 no screen yet (the UI not up: ask again); -1 with `why`, not to
 * be asked again as it is. The main thread. */
int  kvm_feed_start(unsigned w, unsigned h, unsigned fps, int (*watched)(void), char *why, size_t cap);
void kvm_feed_stop(void);

#endif /* KVM_APP_H */
