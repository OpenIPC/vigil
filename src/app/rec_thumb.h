/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rec_thumb.h — a recording's picture of a moment, around where a
 * detection was: the Day summary's tile for an event that has no picture
 * of its own (day_sum.h; GET /api/v1/ai/thumb, the screen's "rec:" key),
 * and Event search's and Licence plates' row for one, whole.
 *
 * Made lazily, the first time a tile is shown: the first keyframe of the
 * camera's sub-stream (its main stream when it recorded none) at or
 * after the moment (rec_q_keyframe), decoded on the side
 * (snapshot_key_crop, one at a time), the part around the box cut out
 * and scaled to REC_THUMB_W x REC_THUMB_H, encoded (a few KiB), and kept
 * on the recording disk beside the activity grids:
 *
 *   vigil-thumbs/<cam>-<unix time>-<box as 8 hex digits, or "all">.jpg
 *
 * so a day looked at again costs nothing; the oldest go past
 * REC_THUMB_KEEP_BYTES. The sub-stream: a quarter of a 1080p decode's
 * memory and time, and a tile is 192 pixels wide.
 */
#ifndef REC_THUMB_INC_H
#define REC_THUMB_INC_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#define REC_THUMB_W 192
#define REC_THUMB_H 108
#define REC_THUMB_Q 70
#define REC_THUMB_DIR "vigil-thumbs"
#define REC_THUMB_KEEP_BYTES (16u << 20)
#define REC_THUMB_LATER (-2)
#define REC_THUMB_WITHIN_S 4            /* a keyframe looked for this long after the moment */

/* Store camera `cam1`'s (1-based) picture at `t` around `box` (0..255:
 * x, y, w, h; NULL the whole picture): 0 with *jpeg (malloc'd) and *len;
 * -1 with `err` (no recording disk, nothing recorded then);
 * REC_THUMB_LATER with `err`: it is recorded, but could not be decoded now
 * (the live view has the decoders' memory): worth asking again soon.
 * Any thread; blocks while it is made (tens of ms, seconds at worst). */
int rec_thumb_get(int cam1, time_t t, const uint8_t *box, unsigned char **jpeg, size_t *len, char *err, size_t cap);

/* Camera `cam1`'s recorded picture at `t`, whole: the first keyframe of
 * its sub-stream (its main stream when it recorded none) from `t` to
 * `within_s` after, decoded at its size, at most `max_w` x `max_h`
 * (never scaled up), not kept here. 0 with *jpeg (malloc'd), *w, *h;
 * -1 with `err`. A detection's event picture where the screen decodes
 * none of the camera: the sub-stream's few tens of KiB, not the camera's
 * full-size JPEG. Any thread; blocks while it decodes. */
int rec_thumb_frame(int cam1, time_t t, int within_s, unsigned max_w, unsigned max_h, unsigned char **jpeg,
                    size_t *len, unsigned *w, unsigned *h, char *err, size_t cap);

/* A kept picture (a camera's, a snapshot: `jpg`, a few hundred KiB and up
 * to 4K) made small for a list, at most REC_SMALL_W x REC_SMALL_H with its
 * shape kept, and kept in the same directory as `name`.jpg (letters,
 * digits, - and _; the caller's name for that very picture). `jpg` NULL:
 * only one kept already. 0 with *out (malloc'd) and *out_len; -1: the
 * picture itself is to be shown (small enough already, not to be decoded
 * here, no memory). Any thread; blocks while it is made. */
#define REC_SMALL_W     480
#define REC_SMALL_H     270
#define REC_SMALL_BYTES (24u << 10)     /* not made for a picture of less */
int rec_thumb_small(const char *name, const uint8_t *jpg, size_t len, uint8_t **out, size_t *out_len);
/* What decodes for it (jpeg_dec.h's jpeg_dec_xrgb); without one none is made. */
void rec_thumb_set_dec(int (*fn)(const uint8_t *jpg, size_t len, int max_w, int max_h, uint32_t **px, int *w, int *h));

#endif /* REC_THUMB_INC_H */
