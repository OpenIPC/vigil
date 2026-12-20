/* SPDX-License-Identifier: GPL-3.0-or-later */
/* nvt_face.h — the recorder's face stage on Novatek NA51103 (nvt_face.c):
 * OpenIPC/nvtnpu-models' yunet-160x160 on the top of each person a look
 * found (docs/platforms/novatek.md, "Faces"). Everything here runs under
 * nvt_detect.c's look lock, after the detector, the picture held. */
#ifndef NVT_FACE_H
#define NVT_FACE_H

#include <stdint.h>

#include "hdal.h"
#include "hal_detect.h"
#include "nvt_net.h"
#include "yolo.h"

/* The face model's file is there (models_path) and has not failed to load:
 * HAL_DET_FACE can be offered. Any thread, cheap. */
int      nvt_face_usable(void);
/* A look's face stage, on average over the looks it ran in (us), until
 * measured an estimate. */
unsigned nvt_face_stage_us(void);
/* Face search's network (sface-112) a face, on average, until measured
 * an estimate (us). */
unsigned nvt_face_embed_us(void);
/* The HDAL memory face search's network holds now (KiB; 0: not loaded),
 * and what loading it would (0: its file is not there). */
unsigned nvt_face_embed_kb(void);
unsigned nvt_face_embed_need_kb(void);
/* Its file is there and did not fail to load. Any thread. */
int      nvt_face_embed_there(void);
/* hal_det_face_embed's: face `obj` of channel `ch`'s last look, aligned
 * on its landmarks and run through SFace. Under the look lock. */
int      nvt_face_embed(int ch, int obj, float out[HAL_FACE_EMB], char *why, size_t cap);
/* hal_det_face_embed_pic's: the largest face of a picture given (XRGB
 * w x h, the CPU's), found by the face model, aligned and run through
 * SFace. Under the look lock. */
int      nvt_face_embed_rgb(const uint32_t *px, int w, int h, float out[HAL_FACE_EMB], char *why, size_t cap);
/* HDAL memory it needs past the detector's (KiB). */
unsigned nvt_face_reserve_kb(void);

/* The detector's view of the picture (the scaled frame, NV21 as the scaler
 * gives it, read by the CPU through an uncached mapping): what a face's
 * HAL_DET_STILL_FRAME is cut from. */
typedef struct {
    const uint8_t *y, *vu;          /* luma; chroma, Cr first */
    unsigned       w, h, ys, cs;
} nvt_face_frame_t;

/* The face stage of channel `ch`'s look at decoded picture `pic`, after
 * the detector found `det` (n of them, in its iw x ih input): the persons'
 * tops (biggest first, a few at most) cropped by the scaler, each turned
 * into the face network's input by NUE2 and run; the faces added to *out
 * as HAL_DET_FACE in the picture's fractions. The engine time it took (us,
 * 0 when there was no person to look at), or -1 (no face model: nothing
 * done). */
int  nvt_face_stage(int ch, const HD_VIDEO_FRAME *pic, const yolo_det_t *det, int n, int iw, int ih,
                    const nvt_face_frame_t *frame, hal_det_result_t *out);
/* A new look began: the last one's pictures are no longer had. */
void nvt_face_forget(void);
/* hal_det_still's: the last look's face `obj` of channel `ch`. */
int  nvt_face_still(int ch, int obj, int which, hal_pic_t *pic, int box[4]);
/* Before HDAL goes: the model's memory and the cropper given back. */
void nvt_face_shutdown(void);

#endif /* NVT_FACE_H */
