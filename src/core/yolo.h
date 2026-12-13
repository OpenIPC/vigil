/* SPDX-License-Identifier: GPL-3.0-or-later */
/* yolo.h — what a YOLOv8 network found, from its raw output maps
 * (docs/detection.md): no picture, only numbers, so it lives in the core
 * and is tested on the host.
 *
 * The network is exported without its decode head (OpenIPC/nvtnpu-models,
 * xmnpu-models): per stride (8, 16, 32 for a 640x384 input) a box map of
 * 4 x 16 channels, each side of the box a distribution over 16 bins (DFL),
 * and a class map, one logit per class; both planar C x H x W, int16, an
 * element standing for element x scale. A cell's class is its best
 * logit's, kept when its sigmoid reaches the threshold; its box is the
 * cell's centre less / plus each side's expected bin, in strides. Boxes of
 * one class that overlap more than `iou` keep the best scoring (NMS).
 */
#ifndef YOLO_H
#define YOLO_H

#include <stdint.h>

typedef struct {
    const int16_t *box;             /* 64 x gh x gw */
    const int16_t *cls;             /* ncls x gh x gw */
    int            gw, gh;
    float          box_scale, cls_scale;
} yolo_level_t;

typedef struct {
    float x1, y1, x2, y2;           /* in the input's pixels */
    float score;                    /* 0..1 */
    int   cls;                      /* the network's class index */
} yolo_det_t;

/* The detections of `nlv` levels of a network with `ncls` classes and an
 * in_w x in_h input, best first, at most `max` of them: their number.
 * Below `conf` a cell is not considered. Thread-safe (no state). */
int yolo_decode(const yolo_level_t *lv, int nlv, int ncls, int in_w, int in_h, float conf, float iou,
                yolo_det_t *out, int max);

/* The classes of the network vigil runs (OpenIPC/nvtnpu-models' yolov8n),
 * in its order, and the kind (a HAL_DET_* bit) each is reported as: person;
 * bicycle, car, motorcycle, bus, truck as a vehicle; cat, dog as an
 * animal. A find keeps its class's name as its label ("car"). */
typedef struct {
    const char *name;
    unsigned    kind;
} yolo_class_t;
#define YOLO_CLASSES 8
extern const yolo_class_t yolo_classes[YOLO_CLASSES];
/* The class named `name`: its index, -1 none. */
int yolo_class_of(const char *name);

/* The overlap of two boxes (intersection over union), 0..1. */
float yolo_iou(const yolo_det_t *a, const yolo_det_t *b);

#endif /* YOLO_H */
