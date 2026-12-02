/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rec_ids.h — the channels' numbers in the recording store.
 *
 * The store keeps a camera's recordings under a number of its own (in the
 * chunk headers, the index, the event log), which is its channel's
 * unless a new Mode moved it: analog inputs come first (chmode.h), so a
 * change of their count moves the IP cameras to other channels, and each
 * keeps its number in the store (cameras[].rec_id, config_rec_ids).
 * Every public call of rec_store.h and rec_read.h takes and gives
 * channels; they are turned into the store's numbers here, and back.
 * Without a map (rec_ids_set never called, or all zero) the two are the
 * same. A channel may have no number (nothing recorded, nothing found) and
 * a number no channel (a camera a Mode took off: its recordings are no
 * channel's). Any thread; a map is replaced whole (rec_ids_get), so what
 * takes several channels or numbers at once takes them of one map. */
#ifndef REC_IDS_H
#define REC_IDS_H

#include <stdint.h>

#include "rec_pool.h"

/* The map at one moment: st[ch] its 0-based store number, ch[st] its
 * channel; -1 none. */
typedef struct {
    signed char st[REC_CAMS], ch[REC_CAMS];
} rec_ids_map_t;

/* ids[ch] (0-based channel) = its 1-based number in the store; 0: ch + 1;
 * negative: none. A number given twice is refused (-1) and the map left. */
int rec_ids_set(const int ids[REC_CAMS]);
void rec_ids_get(rec_ids_map_t *m);
/* As below, of one map. */
int rec_ids_m_store(const rec_ids_map_t *m, int ch);
int rec_ids_m_chan(const rec_ids_map_t *m, int st);
int rec_ids_m_chan1(const rec_ids_map_t *m, int st1);
/* 0-based channel -> 0-based store number; -1 when it has none (out of
 * range: as it is). */
int rec_ids_store(int ch);
/* 0-based store number -> 0-based channel; -1 when no channel has it. */
int rec_ids_chan(int st);
/* 1-based, 0 (any camera) staying 0, -1 none: as the read calls take
 * cameras. */
int rec_ids_store1(int ch1);
int rec_ids_chan1(int st1);
/* Bit c (channel c + 1) masks, each way. */
uint32_t rec_ids_bits_store(uint32_t chans);
uint32_t rec_ids_bits_chan(uint32_t store);

#endif /* REC_IDS_H */
