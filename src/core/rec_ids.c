/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rec_ids.c — the channels' numbers in the recording store (rec_ids.h). */
#include <stdatomic.h>

#include "rec_ids.h"

/* to_st[ch] = store number + 1 and to_ch[st] = channel + 1; 0: unmapped
 * (the identity). Each entry is read and written whole: a reader racing a
 * new map sees one or the other for each channel, never a torn number. */
static _Atomic int to_st[REC_CAMS], to_ch[REC_CAMS];

int rec_ids_set(const int ids[REC_CAMS])
{
    int seen[REC_CAMS] = { 0 }, st[REC_CAMS];
    for (int c = 0; c < REC_CAMS; ++c) {
        st[c] = ids[c] > 0 ? ids[c] : c + 1;
        if (st[c] > REC_CAMS || seen[st[c] - 1]++) return -1;
    }
    for (int c = 0; c < REC_CAMS; ++c) {
        atomic_store(&to_st[c], st[c]);
        atomic_store(&to_ch[st[c] - 1], c + 1);
    }
    return 0;
}

int rec_ids_store(int ch)
{
    if (ch < 0 || ch >= REC_CAMS) return ch;
    int v = atomic_load(&to_st[ch]);
    return v ? v - 1 : ch;
}

int rec_ids_chan(int st)
{
    if (st < 0 || st >= REC_CAMS) return -1;
    int v = atomic_load(&to_ch[st]);
    return v ? v - 1 : st;
}

int rec_ids_store1(int ch1) { return ch1 <= 0 ? ch1 : rec_ids_store(ch1 - 1) + 1; }

int rec_ids_chan1(int st1)
{
    if (st1 <= 0) return st1;
    int c = rec_ids_chan(st1 - 1);
    return c < 0 ? -1 : c + 1;
}

uint32_t rec_ids_bits_store(uint32_t chans)
{
    uint32_t m = 0;
    for (int c = 0; c < REC_CAMS; ++c)
        if (chans >> c & 1) m |= 1u << rec_ids_store(c);
    return m;
}

uint32_t rec_ids_bits_chan(uint32_t store)
{
    uint32_t m = 0;
    for (int s = 0; s < REC_CAMS; ++s) {
        int c = store >> s & 1 ? rec_ids_chan(s) : -1;
        if (c >= 0) m |= 1u << c;
    }
    return m;
}
