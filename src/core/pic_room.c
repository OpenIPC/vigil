/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pic_room.c — how large a picture the memory left has room for. */
#include "pic_room.h"

/* Of what the kernel calls available, not for a picture: the running
 * programs' own pages count in it. An SSR621Q (80 MiB) with 13.2 MiB
 * available was killed making a 2592x1944 picture, which takes 8.2 at its
 * most: 5 left were not enough. */
#define PIC_KEEP (10ll << 20)
/* A picture this small is made all the same: a tile's is about as large. */
#define PIC_SMALL (1ll << 20)

unsigned pic_room(unsigned w, unsigned h, long long more, long long avail)
{
    if (avail < 0) return 1;
    for (unsigned by = 1; by <= 4; by *= 2) {
        long long pic = (long long)(w / by) * (h / by) * 3 / 2;
        /* a quarter over for the JPEG: a 4K one took 15 MiB with it, 12 without */
        long long need = pic + pic / 4 + more;
        if (need <= PIC_SMALL || need + PIC_KEEP <= avail) return by;
    }
    return 0;
}
