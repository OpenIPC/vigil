/* SPDX-License-Identifier: GPL-3.0-or-later */
/* plate_majestic.h — licence plates from OpenIPC majestic's own analytics
 * feed (cameras[].events: majestic).
 *
 * A camera running majestic reads the plate of each vehicle its object
 * detection finds; /api/v1/analytics holds the latest event of each of its
 * detectors (and /ws/analytics sends them), a plate's "src": "plate", its
 * text in "text", each character's confidence in "chars", the read's
 * number in "read", the time in "t" (µs) and "active" while it is current,
 * as OpenIPC's wiki describes them (en/analytics-metadata.md,
 * ru/majestic-lpr.md). The names are in one table in plate_majestic.c
 * (k_fields).
 *
 * What it reads (pure, plate_majestic_parse): a JSON array of records, an
 * object with an array of them under any key, or one record. A record is
 * a plate's when its "src" is "plate", it is not "active": false, and its
 * "text" is a non-empty string.
 *
 * The watcher: a thread per camera that GETs
 * http://<camera's host>[:VIGIL_MAJESTIC_PORT]/api/v1/plates?after=<seq>
 * every second with the user and password of the camera's URL: the camera's
 * reads numbered above the last told of, so none is missed between polls
 * (the latest event of /api/v1/analytics holds one plate for 2 s; two cars
 * in a second lose one), and an answer with nothing new is a few bytes. A
 * camera that took Basic is sent it with the first request: one request a
 * poll. Each read is reported to plate.h once, oldest first; the first
 * answer is where it starts from (what the camera read before vigild
 * looked is not news); a "newest" below the last one told of is a camera
 * that started again. A camera without the ring (404: an older majestic)
 * or a login that may not read it (403: the ring is the owner's) is
 * followed on /api/v1/analytics instead, each record reported once (by its
 * text and "read"). The WebSocket is not used: it needs a login the
 * bundled client cannot send, and the ring is lossless already. A camera
 * without either is said once and asked again every PLATE_MJ_RETRY s; any
 * other failure is said once and asked again after a doubling pause up to
 * a minute.
 *
 * A plate the camera reports "unconfirmed" (its best guess for a vehicle
 * none of whose reads was sure enough) is reported marked (plate_t's
 * unconfirmed): it raises no plate alarm.
 */
#ifndef PLATE_MAJESTIC_H
#define PLATE_MAJESTIC_H

#include <stddef.h>

#include "cam_addr.h"
#include "plate.h"

#define PLATE_MJ_PATH   "/api/v1/analytics"
#define PLATE_MJ_RING   "/api/v1/plates"
#define PLATE_MJ_POLL_MS 1000
#define PLATE_MJ_RETRY  600         /* s between tries at a camera without the feed */

/* The plate records of an answer (or one WebSocket message) into `out`
 * (ch left to the caller; time_us from the record when it has one that
 * parses, else 0). How many, at most `max`; -1 when it is not JSON. */
int plate_majestic_parse(const char *json, size_t len, plate_t *out, int max);

/* /api/v1/plates' "newest": the camera's newest read's number, or -1 for an
 * answer without it (an older majestic, not JSON). */
long long plate_majestic_newest(const char *json, size_t len);

typedef struct plate_mj plate_mj_t;

/* Watch channel `ch`'s (0-based) camera `cam` (its host, user and
 * password, copied). NULL when it has no host or the thread cannot start. */
plate_mj_t *plate_mj_start(int ch, const cam_addr_t *cam);
/* Stop it and free it (waits for its thread: at most a call's time). */
void plate_mj_stop(plate_mj_t *w);

#endif /* PLATE_MAJESTIC_H */
