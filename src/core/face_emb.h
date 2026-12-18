/* SPDX-License-Identifier: GPL-3.0-or-later */
/* face_emb.h — faces found again by likeness (AI > Face search;
 * docs/detection.md, "Face search"): the embeddings of the faces the
 * recorder found, kept compactly with them on the recording disk, and
 * the search over them.
 *
 * An embedding is what a face-recognition network (hal_detect.h's
 * hal_det_face_embed: OpenCV's SFace, 112 x 112 aligned faces, 128
 * numbers) says of a face; two of the same person point the same way.
 * It is kept L2-normalised and rounded to int8 (x 127: cosine within
 * 0.01 of the float's), so a face is FACE_EMB_REC bytes and a search a
 * dot product of 128 bytes per face kept, which compilers vectorise.
 *
 *   vigil-faces/               beside the recordings, as vigil-activity
 *     YYYYMMDD.emb             the local day's faces, in the order found
 *
 * A record: u64 time (Unix ms), u8 camera (1-based), u8 version 1, u16 0,
 * 128 int8, u32 CRC32C (from 0) of the 140 bytes before it. A torn last
 * record fails its CRC and is not read. Days go oldest first beyond
 * FACE_EMB_KEEP_DAYS or FACE_EMB_KEEP_BYTES (64 MiB: 460 000 faces).
 *
 * A face's pictures are the images share's (ai_img.h), the face record
 * of the same camera and time; the search answers time and camera, the
 * caller finds them (ai_img_match).
 *
 * The alignment (pure): the five landmarks YuNet gives (right eye, left
 * eye, nose tip, right and left mouth corners: the person's right, the
 * image's left) fitted to ArcFace's 112 x 112 template by a similarity
 * (rotation, one scale, a shift), least squares: what the platform warps
 * the face with before the network sees it.
 */
#ifndef FACE_EMB_H
#define FACE_EMB_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#define FACE_EMB_DIM        128
#define FACE_EMB_REC        (16 + FACE_EMB_DIM + 4)
#define FACE_EMB_DIR        "vigil-faces"
#define FACE_EMB_KEEP_DAYS  400
#define FACE_EMB_KEEP_BYTES (64u << 20)
#define FACE_EMB_SIDE       112             /* the network's input, square */
#define FACE_EMB_MATCH      363             /* cosine x 1000 from which two faces are one person (SFace's 0.363) */

typedef struct {
    int64_t time_ms;
    int     cam;                            /* 1-based */
    int8_t  v[FACE_EMB_DIM];                /* L2-normalised x 127 */
} face_emb_t;

/* A network's output (any scale) normalised and rounded: 0, or -1 (all
 * zero, not a number). */
int  face_emb_quant(const float *f, int n, int8_t out[FACE_EMB_DIM]);
/* Their cosine x 1000 (-1000..1000). */
int  face_emb_cos(const int8_t a[FACE_EMB_DIM], const int8_t b[FACE_EMB_DIM]);

void face_emb_encode(const face_emb_t *e, uint8_t out[FACE_EMB_REC]);
int  face_emb_decode(face_emb_t *e, const uint8_t in[FACE_EMB_REC]);     /* 0, or -1 (CRC, version) */

/* The similarity taking the landmarks kp (x, y five times, any units) to
 * the 112 x 112 template: m = [a, -b, tx, b, a, ty], a template point
 * (u, v) = (a x - b y + tx, b x + a y + ty). 0, or -1 (landmarks all in
 * one place). */
int  face_align_fit(const float kp[10], float m[6]);

typedef struct {
    int64_t time_ms;
    int     cam;
    int     cos;                            /* x 1000 */
} face_hit_t;

/* The faces under `root` of cameras `cams` (bit cam-1; 0 every one) found
 * in [from_ms, to_ms) whose cosine with `q` is at least `min_cos` (x
 * 1000), newest first, the first `max` into `out`: how many there are (at
 * most FACE_EMB_HITS counted), or -1 (no such directory). */
#define FACE_EMB_HITS 5000
int  face_emb_search(const char *root, const int8_t q[FACE_EMB_DIM], int min_cos, int64_t from_ms, int64_t to_ms,
                     uint64_t cams, face_hit_t *out, int max);
/* The face of camera `cam` kept at `time_ms` (within 3 s: the picture's
 * time and the likeness's are a look apart): 0 with *e, or -1. */
int  face_emb_find(const char *root, int cam, int64_t time_ms, face_emb_t *e);
/* Each hit's pictures in the images share `img_root` (ai_img.h: the face
 * of that camera within 3 s): img[i] its id (0 none), pics[i] AI_PIC_*. */
void face_emb_images(const char *img_root, const face_hit_t *h, int n, uint64_t *img, int *pics);
/* Append `e` to its day's file under `root` (made), then keep the limits. 0, or -1. */
int  face_emb_append(const char *root, const face_emb_t *e);

/* ---- the running vigild ------------------------------------------------------------------ */

/* Where they are now: beside the activity grids on the recording disk. 0
 * with `out`, or -1 (no recording disk). */
int  face_emb_root(char *out, size_t cap);
/* A face found: kept (no recording disk: dropped). Any thread; a small
 * file append. */
void face_emb_add(int cam, int64_t time_ms, const int8_t v[FACE_EMB_DIM]);

#endif /* FACE_EMB_H */
