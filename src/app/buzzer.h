/* SPDX-License-Identifier: GPL-3.0-or-later */
/* buzzer.h — the alarm buzzer and the alarm outputs as alarm_actions says: buzzer_gpio (>= 0)
 * through sysfs (sys_gpio.h, active low when buzzer_active_low), else the
 * board's own (hal_buzzer). For the alarm rules' action and the Alarm
 * page's test. */
#ifndef BUZZER_H
#define BUZZER_H

#include <stddef.h>

/* 0, or -1 with `err` when there is no buzzer to sound or it failed. */
int app_buzzer(int on, char *err, size_t cap);

/* The recorder's alarm outputs as alarm_actions says: out_gpios (each
 * through sysfs, active low when out_active_low), else the board's own
 * (hal_alarm_out). How many there are (0 none), and output `n` (0-based)
 * on or off: 0, or -1 with `err`. */
int app_alarm_outs(void);
int app_alarm_out(int n, int on, char *err, size_t cap);

#endif /* BUZZER_H */
