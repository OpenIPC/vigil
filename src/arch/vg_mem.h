/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vg_mem.h — freed memory given back to the system.
 *
 * A C library keeps what was freed for the next malloc, each thread's share
 * apart. What a peak took (a target's queue while its disk stalled, a page
 * of pictures) so stayed with vigild: on a board with 80 MB for Linux a
 * queue of 10 MB, filled once by the cameras' threads, was there for good,
 * and the next peak came on top. */
#ifndef VG_MEM_H
#define VG_MEM_H

/* Give back every whole free page; the heaps are locked meanwhile, one at
 * a time. 1 when something was given back, 0 when not (or the C library
 * has no call for it: it does so by itself, or keeps it). */
int vg_mem_give_back(void);

#endif /* VG_MEM_H */
