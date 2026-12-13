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
#include "yolo.h"

/* One link list on engine `eng` (0 the CNN, 2 NUE2) from `prog_pa`; blocks
 * till its end. nvt_detect.c's, on the engine it opened with the
 * detector's model (OpenIPC/vigil#88 moves it to nvt_net.c, the same). */
int nvt_engine_run(uint32_t eng, uint32_t prog_pa, uint32_t prog_size);
/* The mapping to read bytes lo..hi of an arena the engines just wrote
 * through: the cached one `va` with those lines invalidated, else (the
 * invalidate refused) the uncached `va_nc`. */
const uint8_t *nvt_engine_out(uint8_t *va, const uint8_t *va_nc, uint32_t lo, uint32_t hi);

/* The face model's file is there (models_path) and has not failed to load:
 * HAL_DET_FACE can be offered. Any thread, cheap. */
int      nvt_face_usable(void);
/* A look's face stage, on average over the looks it ran in (us), until
 * measured an estimate. */
unsigned nvt_face_stage_us(void);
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
