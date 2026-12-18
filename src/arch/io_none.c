/* SPDX-License-Identifier: GPL-3.0-or-later */
/* io_none.c — vg_io.h where the OS has no vectored positional write
 * (Windows so far): a pwrite() a piece, stopping at a short one. */
#include <unistd.h>

#include "vg_io.h"

ssize_t vg_pwritev(int fd, const struct iovec *iov, int n, off_t off)
{
    ssize_t done = 0;
    for (int i = 0; i < n; ++i) {
        ssize_t w = pwrite(fd, iov[i].iov_base, iov[i].iov_len, off + done);
        if (w < 0) return done ? done : -1;
        done += w;
        if ((size_t)w < iov[i].iov_len) break;
    }
    return done;
}
