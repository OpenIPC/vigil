/* SPDX-License-Identifier: GPL-3.0-or-later */
/* plate_majestic.h — licence plates from OpenIPC majestic's own analytics
 * feed (cameras[].events: majestic).
 *
 * A camera running majestic reads the plate of each vehicle its object
 * detection finds and lists what it read at /api/v1/analytics (and sends
 * it on /ws/analytics), a plate's record marked "src": "plate". That much
 * is what the camera's owner described; the record's other fields are NOT
 * CONFIRMED: no sample of the feed has been seen. The reader takes them by
 * the names of one small table in plate_majestic.c (k_fields: the plate's
 * text, its time, the vehicle object's id, a confidence, a country),
 * guessed from what a plate record needs, so that a sample changes that
 * table and nothing else.
 *
 * What it reads (pure, plate_majestic_parse): a JSON array of records, an
 * object with an array of them under any key, or one record. A record is
 * a plate's when its "src" is "plate"; its text is the first of the text
 * names that is a non-empty string (or, when "plate" is an object, the
 * same names inside it).
 *
 * The watcher: a thread per camera that GETs
 * http://<camera's host>[:VIGIL_MAJESTIC_PORT]/api/v1/analytics every
 * second with the user and password of the camera's URL (Basic or Digest,
 * as snap_cam.h's client) and reports to plate.h the records that were
 * not in the answer before (the first answer is where it starts from:
 * what the camera read before vigild looked is not news). The WebSocket
 * is not used yet. A camera without the feed (404) is said once and asked
 * again every PLATE_MJ_RETRY s; any other failure is said once and asked
 * again after a doubling pause up to a minute.
 */
#ifndef PLATE_MAJESTIC_H
#define PLATE_MAJESTIC_H

#include <stddef.h>

#include "plate.h"

#define PLATE_MJ_PATH   "/api/v1/analytics"
#define PLATE_MJ_POLL_MS 1000
#define PLATE_MJ_RETRY  600         /* s between tries at a camera without the feed */

/* The plate records of an answer (or one WebSocket message) into `out`
 * (ch left to the caller; time_us from the record when it has one that
 * parses, else 0). How many, at most `max`; -1 when it is not JSON. */
int plate_majestic_parse(const char *json, size_t len, plate_t *out, int max);

typedef struct plate_mj plate_mj_t;

/* Watch channel `ch`'s (0-based) camera at `cam_url` (its host, user and
 * password). NULL when the URL has no host or the thread cannot start. */
plate_mj_t *plate_mj_start(int ch, const char *cam_url);
/* Stop it and free it (waits for its thread: at most a call's time). */
void plate_mj_stop(plate_mj_t *w);

#endif /* PLATE_MAJESTIC_H */
