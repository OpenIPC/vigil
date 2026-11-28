/* SPDX-License-Identifier: GPL-3.0-or-later */
/* buzzer.h — the alarm buzzer as alarm_actions says: buzzer_gpio (>= 0)
 * through sysfs (sys_gpio.h, active low when buzzer_active_low), else the
 * board's own (hal_buzzer). For the alarm rules' action and the Alarm
 * page's test. */
#ifndef BUZZER_H
#define BUZZER_H

#include <stddef.h>

/* 0, or -1 with `err` when there is no buzzer to sound or it failed. */
int app_buzzer(int on, char *err, size_t cap);

#endif /* BUZZER_H */
