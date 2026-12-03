/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe_i2c_none.c — a system without a board's I2C buses (Windows): the
 * decoders' drivers build and run against a bus of the caller's
 * (afe_i2c_ops_t), the system's own cannot be opened. */
#include <errno.h>
#include <stddef.h>

#include "afe.h"

static int none(afe_bus_t *bus, const char *path)
{
    (void)bus;
    (void)path;
    errno = ENODEV;
    return -1;
}

int afe_i2c_open_gpioi2c(afe_bus_t *bus, const char *path) { return none(bus, path); }
int afe_i2c_open_dev(afe_bus_t *bus, const char *path) { return none(bus, path); }
int afe_i2c_open_hisi(afe_bus_t *bus, const char *path) { return none(bus, path); }
