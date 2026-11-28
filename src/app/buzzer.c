/* SPDX-License-Identifier: GPL-3.0-or-later */
/* buzzer.c — the alarm buzzer (buzzer.h). */
#include <stdio.h>
#include <stdlib.h>

#include "buzzer.h"
#include "config.h"
#include "hal.h"
#include "sys_gpio.h"

int app_buzzer(int on, char *err, size_t cap)
{
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) {
        snprintf(err, cap, "out of memory");
        return -1;
    }
    config_get(c);
    config_alarm_actions_t a = c->alarm_actions;
    free(c);
    if (a.buzzer_gpio >= 0) return sys_gpio_set(a.buzzer_gpio, on ^ a.buzzer_active_low, err, cap);
    if (hal_buzzer(on) == 0) return 0;
    snprintf(err, cap, "this board has no buzzer vigil knows: set alarm_actions.buzzer_gpio");
    return -1;
}
