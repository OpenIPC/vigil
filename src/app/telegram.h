/* SPDX-License-Identifier: GPL-3.0-or-later */
/* telegram.h — the alarms' telegram action (alarm.h): each alarm a
 * message through the bot of vigil.yaml's telegram (sys_curl.h's
 * tg_send), with a picture of the camera (snapshot.h) and, once
 * recorded, a clip of its recording (bak_rec.h's export).
 *
 * A thread of its own works through a short queue, so the alarm engine
 * never waits on the network: the message goes as soon as the picture is
 * taken (or after PHOTO_WAIT s without one, as text); the clip
 * telegram.clip s after the alarm's start and a few seconds more for the
 * recording to reach the disk, from record.pre_s before the start. Only
 * what is recorded can go: no recording then, no clip (logged). The clip
 * is cut into /tmp (RAM on the boards): one over 16 MB is not sent. */
#ifndef TELEGRAM_H
#define TELEGRAM_H

#include <time.h>

int  telegram_start(void);
void telegram_stop(void);

/* An alarm's line, started at `t` on channel `ch` (-1: the recorder's
 * own). Never blocks: dropped (logged) when the queue is full. */
void telegram_alarm(int ch, time_t t, const char *text);

#endif
