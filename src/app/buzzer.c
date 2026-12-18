/* SPDX-License-Identifier: GPL-3.0-or-later */
/* buzzer.c — the alarm buzzer (buzzer.h). */
#include <pthread.h>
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

/* The GPIO numbers of out_gpios ("12,13"), up to `max`: how many. */
static int gpios_of(const char *list, int *g, int max)
{
    int n = 0;
    for (const char *p = list; *p && n < max;) {
        while (*p == ',' || *p == ' ') ++p;
        if (!*p) break;
        char *end;
        long v = strtol(p, &end, 10);
        if (end == p) break;
        g[n++] = (int)v;
        p = end;
    }
    return n;
}

static int actions_of(config_alarm_actions_t *a)
{
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) return -1;
    config_get(c);
    *a = c->alarm_actions;
    free(c);
    return 0;
}

int app_alarm_outs(void)
{
    /* asked by every GET /api/v1/alarms: the configuration copied again
     * only when it changed */
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static unsigned gen;
    static int n_was = -1;
    unsigned now = config_generation();
    pthread_mutex_lock(&lock);
    int n = now == gen ? n_was : -1;
    pthread_mutex_unlock(&lock);
    if (n >= 0) return n;
    config_alarm_actions_t a;
    int g[ALARM_OUTS_MAX];
    if (actions_of(&a) < 0) return 0;
    n = gpios_of(a.out_gpios, g, ALARM_OUTS_MAX);
    if (!n) n = hal_alarm_outs();
    pthread_mutex_lock(&lock);
    gen = now;
    n_was = n;
    pthread_mutex_unlock(&lock);
    return n;
}

int app_alarm_out(int n, int on, char *err, size_t cap)
{
    config_alarm_actions_t a;
    int g[ALARM_OUTS_MAX];
    if (actions_of(&a) < 0) {
        snprintf(err, cap, "out of memory");
        return -1;
    }
    int ng = gpios_of(a.out_gpios, g, ALARM_OUTS_MAX);
    if (ng) {
        if (n < 0 || n >= ng) {
            snprintf(err, cap, "alarm_actions.out_gpios has no output %d", n + 1);
            return -1;
        }
        return sys_gpio_set(g[n], on ^ a.out_active_low, err, cap);
    }
    if (n >= 0 && n < hal_alarm_outs() && hal_alarm_out(n, on) == 0) return 0;
    snprintf(err, cap, "this board has no alarm output %d vigil knows: set alarm_actions.out_gpios", n + 1);
    return -1;
}
