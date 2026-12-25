/* SPDX-License-Identifier: GPL-3.0-or-later */
/* snapshot.h — still pictures of the cameras (docs/api.md, Snapshots).
 *
 * Where a picture comes from (snapshot.source, or the caller's choice):
 *   camera  the camera's own JPEG (snap_cam.h): cameras[].snapshot_url
 *           when set, else NETIP's snapshot for a netip:// camera, else
 *           ONVIF's GetSnapshotUri (remembered per camera). Full size, the
 *           camera's encoder. A camera found to have none is not asked
 *           again for SNAPSHOT_ONVIF_RETRY s, by ONVIF nor, under auto, at
 *           all.
 *   nvr     the picture the recorder decodes for the screen
 *           (hal_display_still), encoded here (jpeg_enc.h) at
 *           snapshot.quality: at the size it is decoded at, and only for a
 *           channel that is decoding (on the screen; decoders are scarce).
 *   auto    camera, else nvr.
 * Kept pictures go to the snapshot directory (snap_store.h), the oldest
 * going past snapshot.max_mb. By each channel's Snapshot week
 * (rec_sched.h; its Record Mode's snapshots on): in a half hour whose row
 * of an event's kind is on, snapshot.event_count pictures,
 * snapshot.event_interval s apart, when the event starts (cam_events.h),
 * named after it, mailed when snapshot.mail and smtp.enabled say so; in a
 * continuous half hour, one every snapshot.interval s, named "schedule".
 *
 * Any thread unless said; the blocking calls take seconds at most.
 */
#ifndef SNAPSHOT_H
#define SNAPSHOT_H

#include <stddef.h>

#include "hal_detect.h"
#include "hal_display.h"

#define SNAPSHOT_ONVIF_RETRY 600

typedef enum { SNAPSHOT_AUTO = 0, SNAPSHOT_CAMERA, SNAPSHOT_NVR } snapshot_src_t;

/* "auto", "camera", "nvr" -> the source; -1 for another. */
int snapshot_src(const char *s);

/* Channel `ch`'s (0-based) picture now: 0 with *jpeg (malloc'd) and *len,
 * `used` the way it came ("camera/netip", "camera/onvif", "camera/url",
 * "nvr"); -1 with `err` and *status an HTTP status for it (404 no camera
 * there, 503 no picture to be had, 502 the camera failed). */
int snapshot_take(int ch, snapshot_src_t src, unsigned char **jpeg, size_t *len, char *used, size_t ucap,
                  int *status, char *err, size_t cap);

/* A size and quality asked for (majestic's image.jpg: width, height,
 * qfactor): 0 for "as it is", "the configured quality". */
typedef struct {
    unsigned w, h;
    int      quality;               /* 1..100; 0: snapshot.quality */
    int      asked;                 /* any of the three given (width=0 too): the recorder encodes it */
} snapshot_size_t;

/* snapshot_take at a size or quality: the decoder's picture scaled down to
 * it (never up; one side alone keeps the shape) and encoded at
 * sz->quality, by the
 * platform's JPEG encoder where it has one. With SNAPSHOT_AUTO the
 * decoder's picture comes first; the camera's own JPEG, as it is, only
 * when the channel is not being decoded. *w and *h: the size made (0 when
 * it is the camera's, unknown here). */
int snapshot_take_sized(int ch, snapshot_src_t src, const snapshot_size_t *sz, unsigned char **jpeg, size_t *len,
                        unsigned *w, unsigned *h, char *used, size_t ucap, int *status, char *err, size_t cap);

/* ... and kept, as `kind` ("manual", an event's name): 0 with `name` (the
 * file's, in the snapshot directory) and `used`; -1 as above (507 when
 * there is no disk for it). */
int snapshot_save(int ch, snapshot_src_t src, const char *kind, char *name, size_t ncap, char *used, size_t ucap,
                  int *status, char *err, size_t cap);

/* Keyframe `key` (as snapshot_key_crop's) decoded on the side, whole: 0
 * with *pic (4:2:0, video range; 2 or 4 times smaller each way where the
 * memory left has no room for all of it, pic_room.h), or -1 with `err`.
 * *shrink: how many times smaller, for pictures that are compared: 0, set to
 * what it was; else this one is as many times smaller, or -1.
 * One picture of a camera's full size is in memory at a time: every other
 * one, a snapshot's too, waits until this is given back with
 * snapshot_key_pic_done, on the same thread, soon. Any thread; blocks while it waits and decodes. */
int snapshot_key_pic(vg_codec_t codec, const vg_stream_info_t *si, const vg_au_t *key, unsigned *shrink,
                     hal_pic_t *pic, char *err, size_t cap);
void snapshot_key_pic_done(hal_pic_t *pic);
/* Keyframe `key` (Annex-B, its parameter sets in front: a recording's,
 * rec_q_keyframe) decoded on the side (hal_dec_still, one at a time with
 * the main stream's snapshots), the part (cx, cy, cw, ch: fractions of
 * the picture) scaled down to *w x *h at most (never up) and encoded.
 * 0 with *jpeg (malloc'd), its size in *w and *h and in *shrunk (may be
 * NULL) whether the picture was made smaller for want of memory, or -1 with
 * `err`. Any thread; blocks while it decodes (a few tens of ms, up to 2 s). */
int snapshot_key_crop(vg_codec_t codec, const vg_stream_info_t *si, const vg_au_t *key, float cx, float cy, float cw,
                      float ch, unsigned *w, unsigned *h, int quality, unsigned char **jpeg, size_t *len, int *shrunk,
                      char *err, size_t cap);

/* The worker (event pictures, the screen's requests) and the event
 * subscription. 0, or -1. */
/* recdet_on_face's: face `obj` of `r`, found on channel `ch`, its frame
 * and crop (hal_det_still) kept in the images share (ai_img_keep). The
 * detection thread. */
void snapshot_face(int ch, const hal_det_result_t *r, int obj);
/* recdet_on_object's: a person or a vehicle the recorder found on channel
 * `ch`, the camera's picture now queued for the images share (the worker
 * takes it; one at a time a channel and kind). The detection thread. */
void snapshot_object(int ch, const hal_det_obj_t *o);
int  snapshot_start(void);
void snapshot_stop(void);

/* A picture of channel `ch` kept, by the worker (the screen's: it must not
 * wait). The request's id, or -1 when the queue is full or not running. */
int snapshot_request(int ch);
/* ... the picture decoder `dec` (the platform's channel) shows now, kept as
 * channel `ch`'s, named after `at_ms` (Unix ms: the recorded moment it
 * shows; 0 now), kind "playback": a still of the screen's playback. */
int snapshot_request_still(int ch, int dec, long long at_ms);
/* How request `id` went: 0 still to come; 1 kept, `msg` the file's name;
 * -1 failed (or forgotten), `msg` why. */
int snapshot_result(int id, char *msg, size_t cap);

/* The same request named `kind` (an alarm's source: the file is named
 * after it), and once kept (1) the file's whole path (an alarm mail
 * attaches it). */
int snapshot_request_as(int ch, const char *kind);
/* The same, the picture also uploaded to FTP share `share` (an alarm
 * rule's ftp action), whatever that share's own choice. */
int snapshot_request_ftp(int ch, const char *kind, const char *share);
int snapshot_result_path(int id, char *path, size_t cap);

#endif /* SNAPSHOT_H */
