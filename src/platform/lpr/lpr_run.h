/* SPDX-License-Identifier: GPL-3.0-or-later */
/* lpr_run.h — licence plates beside the recorder's detection, whatever
 * engine runs the networks (docs/detection.md, "Licence plates").
 *
 * A platform's backend runs the three networks (the plate spotter, the
 * recognizer's spatial transformer and its backbone); everything between
 * and after them is here and in lpr.c, on the host as on a board:
 *
 *   - one reader (LprReader) holds the models, shared by every camera;
 *   - each camera read (LprChan) tracks the vehicles its detector found,
 *     aims the next look at one still to be read (lpr_chan_aim), reads
 *     the platform's picture of it (lpr_chan_read: LPR_ROI_W x LPR_ROI_H
 *     NV12 of aim->roi), votes the reads of each vehicle, and hands out
 *     what it decided (lpr_chan_take): a confirmed plate, or the best
 *     guess at one whose vehicle left unconfirmed.
 *
 * One thread at a time: the platform's look. */
#ifndef LPR_RUN_H
#define LPR_RUN_H

#include <stdbool.h>
#include <stdint.h>

#include "lpr.h"
#include "lpr_compat.h"

/* The networks, as a backend runs them. Each adds the engine time it took
 * to `us`. The maps it hands back are int16 NHWC with a scale (LprMap)
 * and stay valid until its next call. */
typedef struct {
    void *be;
    /* The models' file extension (".nvtm"). */
    const char *ext;
    /* The STN is split, its head a file beside it (lpr_head.h). */
    bool stn_head;
    /* The pictures are BT.601 already, so a crop is not converted. */
    bool bt601;
    /* Where the spotter's input goes: LPR_SPOT_W x LPR_SPOT_H NV12, packed. */
    uint8_t *(*spot_in)(void *be);
    bool (*spot)(void *be, LprMap *s8, LprMap *s16, uint64_t *us);
    /* `crop`: LPR_CROP_W x LPR_CROP_H x 3, packed. `raw`: 2 * LPR_K. */
    bool (*stn)(void *be, const uint8_t *crop, float *raw, uint64_t *us);
    /* `rect`: LPR_RECT_W x LPR_RECT_H x 3, packed. */
    bool (*rec)(void *be, const uint8_t *rect, LprMap *feat, LprMap *proj, uint64_t *us);
    /* Gives `be` back when the reader closes; NULL when nothing is owned. */
    void (*free)(void *be);
} LprBackend;

/* A model set's files: spotter, STN, recognizer (networks ending in the
 * backend's extension) and the CPU's decoder. */
enum { LPR_MODEL_FILES = 4 };
#define LPR_PATH 256

typedef struct {
    char manifest[LPR_PATH];        /* "" for the first models, which have none */
    char path[LPR_MODEL_FILES][LPR_PATH];
} LprFiles;

/* The plate model in `dir`: of the lpr-*.json manifests whose files are
 * all there (networks ending in `ext`, and with `stn_head` the STN's head
 * beside it), the latest by name (lpr-world-v10 after lpr-world-v9);
 * else the first models' fixed names. False, saying what is missing when
 * `log`, when no set is whole. */
bool lpr_find_model(const char *dir, const char *ext, bool stn_head, bool log, LprFiles *out);

typedef struct LprReader LprReader;

/* The backend with the model `f` names: its manifest (alphabet, formats,
 * country head), decoder and spline. NULL, saying why; the backend is the
 * reader's from here, given back through its `free` either way. */
LprReader *lpr_reader_open(const LprBackend *be, const char *dir, const LprFiles *f);
void lpr_reader_close(LprReader *r);
/* Engine time spent and looks read since the last call, then zero. */
void lpr_reader_stats(LprReader *r, uint64_t *engine_us, uint64_t *looks);

/* What a camera's reads decided. */
typedef struct {
    char     text[LPR_TEXT_MAX];
    int      conf;                  /* 0..100 */
    char     region[LPR_REGION_CODE]; /* "nl", "ru"; "" without a country head */
    int      region_conf;
    bool     unconfirmed;           /* the best guess of a vehicle that left unconfirmed */
    LprRect  plate;                 /* the picture's pixels */
    LprRect  vehicle;               /* the vehicle (the plate, unconfirmed) */
    uint32_t vehicle_id;            /* the tracker's, 0 none */
    uint64_t pts_us;                /* the picture's, 0 unknown */
} LprOut;

typedef struct LprChan LprChan;

/* A camera's reads, of a picture `w` x `h`; NULL without memory. */
LprChan *lpr_chan_new(int w, int h);
void lpr_chan_free(LprChan *c);
/* Whether `c` reads pictures of `w` x `h` (another size: a new LprChan). */
int lpr_chan_size_is(const LprChan *c, int w, int h);

/* After a look: `boxes` (the picture's pixels, ACLASS_*, scores 0..1)
 * are what the detector found in that picture at `now_ms`
 * (CLOCK_MONOTONIC). The vehicles among them are tracked; true with one
 * to read now, its picture to take of aim->roi. */
bool lpr_chan_aim(LprChan *c, const DetectBox *boxes, int n, uint64_t now_ms, LprAim *aim);

/* The aim's picture could not be taken: a look that found nothing. */
void lpr_chan_refused(LprChan *c, const LprAim *aim, uint64_t now_ms);

/* Reads the plate in `nv12`, LPR_ROI_W x LPR_ROI_H, the picture of
 * aim->roi. False when a network did not run (the look counts as empty). */
bool lpr_chan_read(LprReader *r, LprChan *c, const LprAim *aim, const uint8_t *nv12, uint64_t pts_us,
                   uint64_t now_ms);

/* One look read on its own, the whole of `nv12` (LPR_ROI_W x LPR_ROI_H) a
 * vehicle: the surest read of the plates the spotter found on it, into
 * `text` (LPR_TEXT_MAX; "" none) and *conf (0..1); how many plates the
 * spotter found, or -1 when a network did not run. For checking the
 * networks on stored looks. */
int lpr_reader_probe(LprReader *r, const uint8_t *nv12, char *text, float *conf);

/* The next thing decided, into *out: true while there is one. */
bool lpr_chan_take(LprChan *c, LprOut *out);

#endif /* LPR_RUN_H */
