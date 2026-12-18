/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vg_io.h — file writes the core asks of the OS beyond POSIX: declarations
 * only, one implementation per OS in src/arch (as vg_thread.h). */
#ifndef VG_IO_H
#define VG_IO_H

#include <sys/types.h>
#include <sys/uio.h>

/* pwrite() of `n` pieces, one after another from `off`, in one call where
 * the OS has one (Linux: pwritev): the recorder writes each NAL unit
 * after its length straight from the shared AU (au_blk.h). What
 * pwrite() returns: the bytes written (maybe fewer), or -1 and errno. */
ssize_t vg_pwritev(int fd, const struct iovec *iov, int n, off_t off);

#endif /* VG_IO_H */
