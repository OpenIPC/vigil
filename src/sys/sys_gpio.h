/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sys_gpio.h — a GPIO line through the kernel's sysfs interface
 * (/sys/class/gpio, under sys.h's root): the alarm buzzer of a board vigil
 * does not know (alarm_actions.buzzer_gpio). */
#ifndef SYS_GPIO_H
#define SYS_GPIO_H

#include <stddef.h>

/* GPIO `gpio` as an output at `value` (0/1), exported first if it is not
 * yet. 0, or -1 with `err`. */
int sys_gpio_set(int gpio, int value, char *err, size_t cap);

#endif /* SYS_GPIO_H */
