/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sys_gpio.c — a GPIO output through sysfs (sys_gpio.h). */
#define _DEFAULT_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "sys.h"
#include "sys_gpio.h"

/* Write `text` into sysfs file `path` (under the root): not sys_write,
 * which replaces a file by renaming another over it. */
static int put(const char *path, const char *text, char *err, size_t cap)
{
    char p[256];
    sys_path(p, sizeof p, path);
    int fd = open(p, O_WRONLY | O_TRUNC | O_CLOEXEC);
    if (fd < 0) {
        snprintf(err, cap, "%s: %s", path, strerror(errno));
        return -1;
    }
    size_t n = strlen(text);
    ssize_t w = write(fd, text, n);
    int e = errno;
    close(fd);
    if (w != (ssize_t)n) {
        snprintf(err, cap, "%s: %s", path, w < 0 ? strerror(e) : "short write");
        return -1;
    }
    return 0;
}

int sys_gpio_set(int gpio, int value, char *err, size_t cap)
{
    char dir[64], p[96], v[16];
    if (gpio < 0) {
        snprintf(err, cap, "no GPIO");
        return -1;
    }
    snprintf(dir, sizeof dir, "/sys/class/gpio/gpio%d", gpio);
    if (!sys_exists(dir)) {
        snprintf(v, sizeof v, "%d", gpio);
        /* EBUSY: exported meanwhile (or by someone else); it is there now. */
        if (put("/sys/class/gpio/export", v, err, cap) < 0 && !sys_exists(dir)) return -1;
    }
    snprintf(p, sizeof p, "%s/direction", dir);
    char cur[16];
    if (strcmp(sys_read_line(p, cur, sizeof cur), "out") && put(p, "out", err, cap) < 0) return -1;
    snprintf(p, sizeof p, "%s/value", dir);
    return put(p, value ? "1" : "0", err, cap);
}
