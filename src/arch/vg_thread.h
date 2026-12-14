/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vg_thread.h — what the core asks of the OS about its own threads, outside
 * the POSIX-only core (as the HAL is): declarations only, one
 * implementation per OS in src/arch.
 *
 * Every thread names itself as it starts, so `top -H` and
 * /proc/<pid>/task/<tid>/comm say which job each one is (a camera's main
 * stream, a recording disk's writer, the screen's cursor) on any board,
 * including those without perf. */
#ifndef VG_THREAD_H
#define VG_THREAD_H

/* Names the calling thread, printf-style; the kernel keeps 15 characters.
 * Where the OS has no names, nothing. */
void vg_thread_name(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#endif /* VG_THREAD_H */
