/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_afe_i2c.c — the analog front end's i2c-dev transport
 * (afe_i2c_linux.c) against an I2C_RDWR that moves fewer messages than
 * it was given: a read is good only when both its messages went (the
 * register, then the value), a write only when its one did. This program
 * stands in for ioctl(2), so it is a binary of its own. */
#define _DEFAULT_SOURCE
#include <errno.h>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "afe.h"

static int g_fail, g_checks;
#define CHECK(cond, ...) do { ++g_checks; if (!(cond)) { ++g_fail; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static int g_done;              /* messages the fake bus moves: -1 all */

int ioctl(int fd, unsigned long req, ...)
{
    (void)fd;
    va_list ap;
    va_start(ap, req);
    struct i2c_rdwr_ioctl_data *x = va_arg(ap, struct i2c_rdwr_ioctl_data *);
    va_end(ap);
    if (req != I2C_RDWR) {
        errno = ENOTTY;
        return -1;
    }
    int n = g_done < 0 || g_done > (int)x->nmsgs ? (int)x->nmsgs : g_done;
    for (int i = 0; i < n; ++i)
        if (x->msgs[i].flags & I2C_M_RD) x->msgs[i].buf[0] = 0x5A;
    return n;
}

int main(void)
{
    afe_bus_t b;
    if (afe_i2c_open_dev(&b, "/dev/null") < 0) {
        fprintf(stderr, "cannot open /dev/null\n");
        return 1;
    }
    uint8_t v = 0;
    g_done = -1;
    CHECK(b.ops->read(b.ctx, 0x30, 0xF4, &v) == 0 && v == 0x5A, "a whole read");
    CHECK(b.ops->write(b.ctx, 0x30, 0xFF, 1) == 0, "a whole write");
    g_done = 1;
    v = 0;
    CHECK(b.ops->read(b.ctx, 0x30, 0xF4, &v) < 0, "half a read (the register only) fails");
    g_done = 0;
    CHECK(b.ops->read(b.ctx, 0x30, 0xF4, &v) < 0, "a read of nothing fails");
    CHECK(b.ops->write(b.ctx, 0x30, 0xFF, 1) < 0, "a write of nothing fails");
    afe_dev_t d;
    CHECK(afe_identify(&b, 0x30, &d) != 0, "no chip identified from partial reads");
    afe_i2c_close(&b);
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
