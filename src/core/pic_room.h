/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pic_room.h — how large a picture the memory left has room for. */
#ifndef PIC_ROOM_H
#define PIC_ROOM_H

/* A w x h 4:2:0 picture in the process and its JPEG beside it, with `avail`
 * bytes available (MemAvailable; < 0: not known): 1, there is room at its own
 * size; 2 or 4, that many times smaller each way; 0, not even then.
 * more[0], [1], [2]: the bytes the caller takes beside it at each of the
 * three, a second picture's (NULL: none). Asked before, since Linux grants the
 * memory whatever is left and kills the process that uses it. */
unsigned pic_room(unsigned w, unsigned h, const long long more[3], long long avail);

#endif /* PIC_ROOM_H */
