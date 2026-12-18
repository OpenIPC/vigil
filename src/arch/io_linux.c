/* SPDX-License-Identifier: GPL-3.0-or-later */
/* io_linux.c — vg_io.h on Linux. */
#define _GNU_SOURCE
#include <sys/uio.h>

#include "vg_io.h"

ssize_t vg_pwritev(int fd, const struct iovec *iov, int n, off_t off) { return pwritev(fd, iov, n, off); }
