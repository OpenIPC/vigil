/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe_i2c_linux.c — the two ways a Linux board reaches its decoders.
 *
 * gpioi2c: HiSilicon's bit-banged GPIO bus (OpenIPC/openhisilicon,
 * kernel/gpio_i2c, gpio_i2c.h). One ioctl per byte, the 8-bit device
 * address, register and value packed into an int: address in [31:24],
 * register in [23:16], value in [7:0] (gpioi2c_ioctl's READ_BYTE and
 * WRITE_BYTE). It cannot tell a missing device: an unanswered read comes
 * back 0xFF, which no Nextchip ID is.
 *
 * i2c-dev: the kernel's /dev/i2c-N, a register read as the datasheets
 * draw it (address+W, register, repeated start, address+R, data) in one
 * I2C_RDWR so no other master gets between.
 *
 * i2c-dev on HiSilicon's own controller driver (i2c-hisilicon.c of the
 * Hi3521A/Hi3531A/Hi3536 kernels): it runs the controller in its "auto"
 * mode and looks at the first message only. A write is one message
 * {register, value}; a read is one I2C_M_RD message whose first byte
 * carries the register in and the value out (hi_i2c_read). The address
 * is the 8-bit one (it writes addr >> 1 to I2C_TAR_REG). Its decoder
 * drivers talk to it so (the SDK's nvp6124 __I2CReadByte8:
 * i2c_master_recv with buf[0] = reg, client addr 0x60). A plain
 * two-message read there would be taken as a write of the register with
 * a byte past the message, and its value never read. */
#define _DEFAULT_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "afe.h"

#define GPIO_I2C_READ_BYTE  _IOR('I', 0x01, int)
#define GPIO_I2C_WRITE_BYTE _IOW('I', 0x02, int)

typedef struct {
    int fd;
} linux_bus_t;

static int gpio_read(void *ctx, uint8_t addr7, uint8_t reg, uint8_t *val)
{
    linux_bus_t *b = ctx;
    unsigned v = (unsigned)addr7 << 25 | (unsigned)reg << 16;
    if (ioctl(b->fd, GPIO_I2C_READ_BYTE, &v) < 0) return -1;
    *val = (uint8_t)v;
    return 0;
}

static int gpio_write(void *ctx, uint8_t addr7, uint8_t reg, uint8_t val)
{
    linux_bus_t *b = ctx;
    unsigned v = (unsigned)addr7 << 25 | (unsigned)reg << 16 | val;
    return ioctl(b->fd, GPIO_I2C_WRITE_BYTE, &v) < 0 ? -1 : 0;
}

static int dev_read(void *ctx, uint8_t addr7, uint8_t reg, uint8_t *val)
{
    linux_bus_t *b = ctx;
    struct i2c_msg m[2] = {
        { .addr = addr7, .flags = 0, .len = 1, .buf = &reg },
        { .addr = addr7, .flags = I2C_M_RD, .len = 1, .buf = val },
    };
    /* I2C_RDWR answers how many messages went through: a read is both
     * (the register, then its value), or *val was never filled. */
    struct i2c_rdwr_ioctl_data x = { .msgs = m, .nmsgs = 2 };
    return ioctl(b->fd, I2C_RDWR, &x) == 2 ? 0 : -1;
}

static int dev_write(void *ctx, uint8_t addr7, uint8_t reg, uint8_t val)
{
    linux_bus_t *b = ctx;
    uint8_t buf[2] = { reg, val };
    struct i2c_msg m = { .addr = addr7, .flags = 0, .len = 2, .buf = buf };
    struct i2c_rdwr_ioctl_data x = { .msgs = &m, .nmsgs = 1 };
    return ioctl(b->fd, I2C_RDWR, &x) == 1 ? 0 : -1;
}

static int hisi_read(void *ctx, uint8_t addr7, uint8_t reg, uint8_t *val)
{
    linux_bus_t *b = ctx;
    uint8_t buf[2] = { reg, 0 };
    struct i2c_msg m = { .addr = (uint16_t)(addr7 << 1), .flags = I2C_M_RD, .len = 1, .buf = buf };
    struct i2c_rdwr_ioctl_data x = { .msgs = &m, .nmsgs = 1 };
    if (ioctl(b->fd, I2C_RDWR, &x) < 1) return -1;
    *val = buf[0];
    return 0;
}

static int hisi_write(void *ctx, uint8_t addr7, uint8_t reg, uint8_t val)
{
    linux_bus_t *b = ctx;
    uint8_t buf[2] = { reg, val };
    struct i2c_msg m = { .addr = (uint16_t)(addr7 << 1), .flags = 0, .len = 2, .buf = buf };
    struct i2c_rdwr_ioctl_data x = { .msgs = &m, .nmsgs = 1 };
    /* It answers the bytes it sent (2), not the messages. */
    return ioctl(b->fd, I2C_RDWR, &x) < 1 ? -1 : 0;
}

static void bus_close(void *ctx)
{
    linux_bus_t *b = ctx;
    if (b->fd >= 0) close(b->fd);
    free(b);
}

static const afe_i2c_ops_t gpio_ops = { gpio_read, gpio_write, bus_close, NULL };
static const afe_i2c_ops_t dev_ops = { dev_read, dev_write, bus_close, NULL };
static const afe_i2c_ops_t hisi_ops = { hisi_read, hisi_write, bus_close, NULL };

static int bus_open(afe_bus_t *bus, const char *path, const afe_i2c_ops_t *ops)
{
    linux_bus_t *b = malloc(sizeof *b);
    if (!b) return -1;
    if ((b->fd = open(path, O_RDWR | O_CLOEXEC)) < 0) {
        int e = errno;
        free(b);
        errno = e;
        return -1;
    }
    bus->ops = ops;
    bus->ctx = b;
    return 0;
}

int afe_i2c_open_gpioi2c(afe_bus_t *bus, const char *path)
{
    return bus_open(bus, path ? path : "/dev/gpioi2c", &gpio_ops);
}

int afe_i2c_open_dev(afe_bus_t *bus, const char *path)
{
    if (!path) {
        errno = EINVAL;
        return -1;
    }
    return bus_open(bus, path, &dev_ops);
}

int afe_i2c_open_hisi(afe_bus_t *bus, const char *path)
{
    if (!path) {
        errno = EINVAL;
        return -1;
    }
    return bus_open(bus, path, &hisi_ops);
}

void afe_sleep_ms(unsigned ms)
{
    struct timespec ts = { (time_t)(ms / 1000), (long)(ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {
    }
}

void afe_i2c_close(afe_bus_t *bus)
{
    if (bus && bus->ops && bus->ops->close) bus->ops->close(bus->ctx);
    if (bus) bus->ops = NULL, bus->ctx = NULL;
}
