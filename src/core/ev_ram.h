/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ev_ram.h — the newest detections' pictures in memory, for a recorder with
 * no disk to keep them on, or only one it may not write to
 * (docs/recording.md, Event images).
 *
 * With a recording disk an event has its pictures there: the camera's own
 * in the images share, a snapshot, or one made of the recording. Without
 * one all of those are gone the moment they come, and whoever looks a
 * minute later (a browser opened, a page loaded again) finds none. So the
 * last EV_RAM_MAX detections are noted here with a small JPEG each, at most
 * EV_RAM_BYTES of them together; the oldest go first, and all with the
 * process.
 *
 * A picture is found as a snapshot is, by its name (snap_name): Event
 * search gives it as the event's (ai_events.h) and whoever reads
 * snapshots by name asks here too. The plates read are given as events
 * as well: they are in the store's log only, and there is no store.
 */
#ifndef EV_RAM_H
#define EV_RAM_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "snap_store.h"

#define EV_RAM_MAX    64
#define EV_RAM_BYTES  (2u << 20)
#define EV_RAM_ONE    (256u << 10)      /* a larger picture is not kept */
#define EV_RAM_WAIT_S 30                /* a picture may come this long after its event */

/* A detection of camera `cam` (1-based), a REC_EV_* `type`, began at `t`;
 * `plate`: what was read (NULL: not a plate). Its number, for ev_ram_fill;
 * 0 when it was not noted. Any thread, as all here. */
unsigned ev_ram_note(int cam, int type, time_t t, const char *plate, int unconfirmed);

/* The picture of the newest detection noted of `cam` and `type` (and that
 * plate, when given) within EV_RAM_WAIT_S before `t`: copied. `own`: the
 * camera sent it, so it replaces one the recorder made, under a name of
 * its own: who shows the old one sees that it changed. The recorder's is not
 * put over any. 0, or -1 (no such detection, it has one, too large). */
int ev_ram_put(int cam, int type, time_t t, const char *plate, int own, const void *jpeg, size_t len);

/* The recorder's own picture of the detection noted as `id` (never
 * another's that came meanwhile), and whether it still wants one. */
int ev_ram_fill(unsigned id, const void *jpeg, size_t len);
int ev_ram_wants(unsigned id);

/* The name of the picture of `cam`'s `type` that began at `t` (2 s either
 * way, as the logs' times differ, the nearest first; and that plate, when
 * given): 0, or -1. */
int ev_ram_find(int cam, int type, time_t t, const char *plate, char name[SNAP_NAME_MAX]);

/* The picture of that name: 0 with a copy in *jpeg (malloc'd), or -1. */
int ev_ram_read(const char *name, unsigned char **jpeg, size_t *len);

/* The plates noted in [from, to), oldest first, at most `max`. */
typedef struct {
    time_t time;
    int    cam;
    char   text[25];
    int    unconfirmed;
} ev_ram_plate_t;
int ev_ram_plates(time_t from, time_t to, ev_ram_plate_t *out, int max);

/* Everything forgotten (a stop, the tests). */
void ev_ram_clear(void);

#endif /* EV_RAM_H */
