/* SPDX-License-Identifier: GPL-3.0-or-later */
/* yunet.h — the faces a YuNet network found, from its raw output maps
 * (docs/detection.md, "Faces"): numbers only, so it lives in the core and
 * is tested on the host, as yolo.h is.
 *
 * OpenIPC/nvtnpu-models' yunet-160x160 and yunet-320x192 (OpenCV's YuNet,
 * MIT) are exported without their sigmoids and reshapes: per stride s of
 * 8, 16 and 32, four int16 maps at in_h/s x in_w/s, planar C x H x W, an
 * element standing for element x its tensor's scale (the scales come from
 * the .nvtm's tensor table: they change with every build):
 *
 *   cls   1 channel    face logit
 *   obj   1 channel    objectness logit; score = sqrt(sigmoid(cls) * sigmoid(obj))
 *   bbox  4 channels   at column c, row r: centre ((c + b0) s, (r + b1) s),
 *                      size (e^b2 s, e^b3 s)
 *   kps  10 channels   right eye, left eye, nose tip, right and left mouth
 *                      corner: ((c + k[2i]) s, (r + k[2i+1]) s)
 *
 * in the input's pixels, then NMS. The reference is nvtnpu-models'
 * scripts/yunet_eval.py decode() (OpenCV's FaceDetectorYN decode). */
#ifndef YUNET_H
#define YUNET_H

#include <stdint.h>

typedef struct {
    const int16_t *cls, *obj, *bbox, *kps;
    int            gw, gh, stride;
    float          cls_scale, obj_scale, bbox_scale, kps_scale;
} yunet_level_t;

#define YUNET_KPS 5

typedef struct {
    float x1, y1, x2, y2;           /* in the input's pixels, not clipped */
    float score;                    /* 0..1 */
    float kp[2 * YUNET_KPS];        /* x, y of each landmark, in the input's pixels */
} yunet_face_t;

/* The faces of `nlv` levels scoring at least `conf`, best first, those
 * overlapping a better one more than `nms` (IoU) left out, at most `max`:
 * their number. Thread-safe (no state). */
int yunet_decode(const yunet_level_t *lv, int nlv, float conf, float nms, yunet_face_t *out, int max);

/* The square the face detector is given of a person's box x1..x2, y1..y2
 * in an iw x ih picture (nvtnpu-models' scripts/yunet_crops.py head_crop,
 * which the 160x160 model is calibrated and checked on): on the box's top
 * centre, as wide as the person (at least a third and at most all of its
 * height), starting a twentieth of that above the box, moved inside the
 * picture where it overlaps an edge. *x, *y, *side in the picture's
 * pixels (rounded as Python's round(), half to even). */
void yunet_head_crop(float x1, float y1, float x2, float y2, int iw, int ih, int *x, int *y, int *side);

#endif /* YUNET_H */
