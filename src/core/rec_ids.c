/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rec_ids.c — the channels' numbers in the recording store (rec_ids.h). */
#include <pthread.h>
#include <stdatomic.h>

#include "rec_ids.h"

/* The map, both ways, published as one: a new one is written under a
 * sequence count (odd while it changes) and a reader copies it until the
 * count is even and the same before and after. A reader racing a new map
 * therefore sees the old one or the new one whole, never some channels
 * of each: with cameras moving between channels, a mix would hand two
 * channels one store number and file one camera's video under the other.
 * Stored: number + 1; -1 none; 0 never set (the identity). */
static _Atomic unsigned g_seq;
static _Atomic int      to_st[REC_CAMS], to_ch[REC_CAMS];
static pthread_mutex_t  g_wmu = PTHREAD_MUTEX_INITIALIZER;

static int decode(int v, int self) { return v > 0 ? v - 1 : v < 0 ? -1 : self; }

void rec_ids_get(rec_ids_map_t *m)
{
    int st[REC_CAMS], ch[REC_CAMS];
    for (;;) {
        unsigned s = atomic_load_explicit(&g_seq, memory_order_acquire);
        if (s & 1) continue;                /* a writer is in the middle: a few stores */
        for (int i = 0; i < REC_CAMS; ++i) {
            st[i] = atomic_load_explicit(&to_st[i], memory_order_relaxed);
            ch[i] = atomic_load_explicit(&to_ch[i], memory_order_relaxed);
        }
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&g_seq, memory_order_relaxed) == s) break;
    }
    for (int i = 0; i < REC_CAMS; ++i) {
        m->st[i] = (signed char)decode(st[i], i);
        m->ch[i] = (signed char)decode(ch[i], i);
    }
}

int rec_ids_set(const int ids[REC_CAMS])
{
    int seen[REC_CAMS] = { 0 }, st[REC_CAMS], ch[REC_CAMS];
    for (int c = 0; c < REC_CAMS; ++c) {
        st[c] = ids[c] > 0 ? ids[c] : ids[c] < 0 ? 0 : c + 1;
        ch[c] = -1;
        if (st[c] > REC_CAMS || (st[c] && seen[st[c] - 1]++)) return -1;
    }
    for (int c = 0; c < REC_CAMS; ++c)
        if (st[c]) ch[st[c] - 1] = c + 1;
    pthread_mutex_lock(&g_wmu);
    unsigned s = atomic_load_explicit(&g_seq, memory_order_relaxed);
    atomic_store_explicit(&g_seq, s + 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    for (int c = 0; c < REC_CAMS; ++c) {
        atomic_store_explicit(&to_st[c], st[c] ? st[c] : -1, memory_order_relaxed);
        atomic_store_explicit(&to_ch[c], ch[c], memory_order_relaxed);
    }
    atomic_store_explicit(&g_seq, s + 2, memory_order_release);
    pthread_mutex_unlock(&g_wmu);
    return 0;
}

int rec_ids_m_store(const rec_ids_map_t *m, int ch) { return ch < 0 || ch >= REC_CAMS ? ch : m->st[ch]; }

int rec_ids_m_chan(const rec_ids_map_t *m, int st) { return st < 0 || st >= REC_CAMS ? -1 : m->ch[st]; }

int rec_ids_m_chan1(const rec_ids_map_t *m, int st1)
{
    if (st1 <= 0) return st1;
    int c = rec_ids_m_chan(m, st1 - 1);
    return c < 0 ? -1 : c + 1;
}

int rec_ids_store(int ch)
{
    rec_ids_map_t m;
    rec_ids_get(&m);
    return rec_ids_m_store(&m, ch);
}

int rec_ids_chan(int st)
{
    rec_ids_map_t m;
    rec_ids_get(&m);
    return rec_ids_m_chan(&m, st);
}

int rec_ids_store1(int ch1)
{
    if (ch1 <= 0) return ch1;
    int s = rec_ids_store(ch1 - 1);
    return s < 0 ? -1 : s + 1;
}

int rec_ids_chan1(int st1)
{
    rec_ids_map_t m;
    rec_ids_get(&m);
    return rec_ids_m_chan1(&m, st1);
}

uint64_t rec_ids_bits_store(uint64_t chans)
{
    rec_ids_map_t m;
    rec_ids_get(&m);
    uint64_t r = 0;
    for (int c = 0; c < REC_CAMS; ++c)
        if (chans >> c & 1 && m.st[c] >= 0) r |= 1ull << m.st[c];
    return r;
}

uint64_t rec_ids_bits_chan(uint64_t store)
{
    rec_ids_map_t m;
    rec_ids_get(&m);
    uint64_t r = 0;
    for (int s = 0; s < REC_CAMS; ++s)
        if (store >> s & 1 && m.ch[s] >= 0) r |= 1ull << m.ch[s];
    return r;
}
