/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hooks.h — the alarms' webhook action (alarm.h): each alarm's start
 * (and its stop, for a hook with on_stop) sent to the webhooks of
 * vigil.yaml's hooks[] that its rule names (sys_curl.h's hook_fire), with
 * a picture of the camera for a hook with snapshot (snapshot.h).
 *
 * A thread of its own works through a short queue, so the alarm engine
 * never waits on the network: a request goes as soon as its picture is
 * taken (or after PHOTO_WAIT s without one, without it). One that got no
 * answer, or a 5xx, is tried once more RETRY_S later. Each hook's last
 * outcome is kept for the page (mgmt_hook_result). */
#ifndef HOOKS_H
#define HOOKS_H

#include "alarm.h"

int  hooks_start(void);
void hooks_stop(void);

/* An alarm's start or stop for `hook` (a name, or "all"). Never blocks:
 * dropped (logged) when the queue is full. */
void hooks_alarm(const char *hook, const alarm_hook_ev_t *ev);

#endif
