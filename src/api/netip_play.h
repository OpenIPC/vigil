/* SPDX-License-Identifier: GPL-3.0-or-later */
/* netip_play.h — a recording played to a NETIP client (netip_srv.c's
 * OPPlayBack): one stream of one camera from a time to a time, read from
 * the store (rec_replay.h) and turned into XM frames, the same framing as
 * live view (netip_proto.h): video as 0x1FC / 0x1FD frames, the recorded
 * sound as 0x1FA ones where XM's frames can carry it.
 *
 * Playback hands the frames out when they are due, by the recording's own
 * times at the speed asked for (1x, faster, slower, paused); a download
 * hands them out as fast as they are read. Disk reads happen in
 * nplay_next, on the caller's thread.
 *
 * Sources for XM's side: OPPlayBack's messages (1420 claim, 1424 control,
 * 1422 data, 1426 download data, 1423 end) and its Action, Parameter and
 * speed values from OpenIPC's python-dvr (its file list, download and
 * playback) and xmdms, as XM's CMS sends them; the frames' headers
 * (0x1FC/0x1FD video, 0x1FA audio, their codec and rate codes) are
 * netip_proto.h's, the same as live view and vigil's NETIP camera source. */
#ifndef NETIP_PLAY_H
#define NETIP_PLAY_H

#include <stddef.h>
#include <stdint.h>

typedef struct nplay nplay_t;

/* Camera `ch` (0-based), stream 0 main / 1 sub, [from_us, to_us) UTC;
 * `paced` 0 for a download. NULL when nothing can be read there. */
nplay_t *nplay_open(int ch, int stream, uint64_t from_us, uint64_t to_us, int paced);
void     nplay_close(nplay_t *p);

/* The next frame: 1 with *frame (header and payload; good until the next
 * call) and *len; 0 with *wait_ms the time until one is due (paused: a
 * while); -1 at the end of the range or of what is recorded. */
int nplay_next(nplay_t *p, const uint8_t **frame, size_t *len, int *wait_ms);

/* Speed: 1, 2, 4, 8 faster, -2, -4, -8 slower (1/2 ...); pausing holds
 * the clock. */
void nplay_speed(nplay_t *p, int speed);
void nplay_pause(nplay_t *p, int on);
/* Smart playback (XM's "intelligent", OPPlayBack SetIntelligentType),
 * `on`: the recording inside `n` intervals ([iv[2k], iv[2k+1]) UTC us,
 * sorted, the events asked for) at the speed set, the rest at `fast`
 * (2..16; 0: as fast as it goes, 16): with no interval, all of it fast.
 * Off: the speed set throughout. The intervals are copied. */
void nplay_smart(nplay_t *p, int on, const uint64_t *iv, int n, int fast);

#endif /* NETIP_PLAY_H */
