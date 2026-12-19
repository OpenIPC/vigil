/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hal_detect.h — the recorder's own detection (Events > Recorder events):
 * a board with a neural-network engine looks at a channel's pictures and
 * says what is in them (docs/ui.md, Alarm; docs/detection.md).
 *
 * The pictures stay inside the platform, as everywhere: a channel the core
 * wants looked at gets a decoder of its own here (hal_det_open), fed the
 * access units of the stream detection uses (its sub-stream, the one a
 * grid shows; its main stream only where it has no other), which the
 * platform scales to its networks' input. The core
 * only asks for looks (hal_det_look), one at a time from its scheduler
 * thread, and gets back what was found, in the picture's own fractions.
 *
 * A look costs engine time; how much each kind costs (hal_det_caps_t's
 * look_us, measured by the platform) and how much engine time there is
 * a second (budget_us) is what the scheduler shares among the channels
 * and what Recorder events shows as the engine's load.
 *
 * Faces (HAL_DET_FACE) are a second stage on the people a look finds: the
 * top of each person's box looked at again by a face network, so asking
 * for faces runs the person stage whatever else is asked; people are
 * reported only when HAL_DET_PERSON is asked too. Their engine time is in
 * the look's (engine_us) and, on average over the looks it ran in, in
 * look_us[face's bit]. Each face's pictures can be had after its look
 * (hal_det_still), for the event images.
 *
 * Plates (HAL_DET_PLATE) are read from the main stream, for their detail
 * (a plate is some 20 pixels wide on a 640x360 sub-stream), but not by
 * decoding it all the time: a look for plates on the sub-stream tracks the
 * vehicles it finds, in the main stream's pixels (hal_det_plate_frame), and
 * sets want_key when one is due a read, or only just seen (its track not
 * confirmed yet, so due by a later look). The core then takes the main
 * stream's next keyframe (asking the camera for one, ahead of the read for
 * a vehicle just seen, so the keyframe is in hand by the look that has it
 * due) and, once a vehicle is due, hands it to hal_det_plate, which decodes that one picture, crops the vehicles' plate
 * areas from it at full resolution and reads them. A keyframe needs no
 * other picture, so its decoder (one, shared by the cameras) holds one
 * picture, only while plates are being read (hal_det_plate_close).
 * Where the looks are of the main stream itself (a camera without a
 * sub-stream), a look reads the plate in its own picture.
 */
#ifndef HAL_DETECT_H
#define HAL_DETECT_H

#include <stddef.h>
#include <stdint.h>

#include "hal_display.h"
#include "vg_types.h"

/* What can be looked for. */
enum {
    HAL_DET_PERSON  = 1u << 0,
    HAL_DET_VEHICLE = 1u << 1,      /* a car, truck, bus, motorcycle or bicycle */
    HAL_DET_ANIMAL  = 1u << 2,      /* a cat or a dog */
    HAL_DET_PLATE   = 1u << 3,      /* a licence plate read */
    HAL_DET_FACE    = 1u << 4,      /* a face, on a person found */
};
#define HAL_DET_KINDS 5             /* the bits above, in order */

typedef struct {
    unsigned kinds;                 /* HAL_DET_* the platform can look for; 0: no detection */
    /* Engine time one look for the kind takes (index: the bit's number),
     * microseconds; looks for several kinds whose networks are the same
     * (person, vehicle, animal: one network) cost it once; a face's
     * is what a look's face stage added, on average, when it ran. */
    unsigned look_us[HAL_DET_KINDS];
    unsigned budget_us;             /* engine time there is a second (its engines' 1 s) */
    int      max_channels;          /* channels it can look at, at most (decoders kept for it) */
    unsigned in_w, in_h;            /* the size it looks at (the network's input) */
    /* The motion measure gives a map of blocks (hal_det_result_t's
     * motion_map) and costs an engine's time, not the CPU's (Novatek's
     * DEI): measured on every look, the gate's or not, for the activity
     * grid's motion (det_box.h). */
    int      motion_map;
    /* Why a kind the platform has the code for is not in `kinds` now ("":
     * it is, or no engine at all): faces' (no face model, or it did not
     * load) and plates' (no whole plate set, too little memory set aside,
     * its networks refused). Shown where the kind cannot be switched on. */
    char     why_face[96];
    char     why_plate[160];
    /* Faces' likeness (hal_det_face_embed): a face-recognition network
     * here; else why not ("" with no engine at all). */
    int      face_embed;
    char     why_embed[96];
    /* The video memory set aside for the analytics (an NVR's Mode lays it
     * out, hal_mode.h) and what each part holds of it now, KiB: detection
     * (its network, pictures, the channels looked at), plates (their
     * networks, the keyframe decoder), faces (YuNet), face search (SFace);
     * mem_kb 0: not counted here. */
    unsigned mem_kb;
    unsigned mem_used_kb[4];
} hal_det_caps_t;

enum { HAL_DET_MEM_DETECT = 0, HAL_DET_MEM_PLATE, HAL_DET_MEM_FACE, HAL_DET_MEM_EMBED };

/* Fills *out (all zero on a platform without detection). Cheap, any thread. */
void hal_det_caps(hal_det_caps_t *out);

/* Channel `ch`'s detection decoder for `codec` at the stream's size
 * (replaced if it has one). 0, or -1 (no decoder or memory for it). */
int  hal_det_open(int ch, vg_codec_t codec, const vg_stream_info_t *si);
/* One normalized access unit of that stream (au_norm.h). 0, -1 dropped,
 * -2 the decoder can never take it (closed, as hal_dec_send's). Never
 * blocks long: a decoder behind drops (detection wants recent pictures,
 * not every one). */
int  hal_det_send(int ch, const vg_au_t *au);
void hal_det_reset(int ch);         /* after a reconnect: drop what it holds */
void hal_det_close(int ch);

#define HAL_DET_MAP_ROWS 34
#define HAL_DET_OBJS  32
#define HAL_DET_LABEL 12

typedef struct {
    unsigned kind;                  /* one HAL_DET_* bit */
    int      score;                 /* 0..100 */
    float    x, y, w, h;            /* the box, fractions of the picture (0..1) */
    char     label[HAL_DET_LABEL];  /* what it is: "person", "car", "dog", ... */
    char     plate[24];             /* HAL_DET_PLATE: the text read (label: its country, "nl"; "" unknown) */
    int      unconfirmed;           /* HAL_DET_PLATE: the best guess of a vehicle that left without a sure read */
    /* HAL_DET_FACE: right eye, left eye, nose tip, right and left mouth
     * corner, x and y each, fractions of the picture */
    float    kp[10];
} hal_det_obj_t;

typedef struct {
    int           n;
    hal_det_obj_t obj[HAL_DET_OBJS];
    unsigned      engine_us;        /* engine time the look took */
    /* HAL_DET_PLATE, a look of the sub-stream: HAL_DET_KEY_DUE, a vehicle
     * is due a read, from the main stream's next keyframe (hal_det_plate);
     * HAL_DET_KEY_SOON, a vehicle only just seen will be (its keyframe can
     * be asked for ahead); 0 neither */
    int           want_key;
    /* HAL_DET_PLATE: a vehicle only just seen, due a read from the look
     * that sees it again: the next pictures are worth a look whatever
     * their motion (a car that pulls up and stops) */
    int           plate_new;
    /* HAL_DET_MOTION_MEASURE / _GATE: whether the picture moved against
     * what the platform keeps of the channel's recent pictures (its last
     * one measured, or a learned background): -1 not measured (no measure here,
     * or it failed), 0 still, 1 moved; and how many of the measure's
     * blocks moved */
    int           motion, motion_blocks;
    /* The measure's moved blocks where it is a map of them (Novatek's DEI),
     * the scene's habitual ones left out: map_rows x map_cols, bit c of
     * motion_map[r] block (r, c); map_rows 0: none (no map, the CPU's
     * measure, not measured). The activity grid's motion (det_box.h). */
    int           map_rows, map_cols;
    uint32_t      motion_map[HAL_DET_MAP_ROWS];
    int           skipped;          /* HAL_DET_MOTION_GATE and still: no look run, nothing known
                                     * about what is there (n 0) */
} hal_det_result_t;

/* HAL_DET_KEY_DUE_QUIET: due, but only parked cars' re-checks: the
 * camera's own next keyframe, none asked for (each ask is an IDR the
 * camera sends to every client, and a parked car tried before has time). */
enum { HAL_DET_KEY_SOON = 1, HAL_DET_KEY_DUE = 2, HAL_DET_KEY_DUE_QUIET = 3 };

/* What a look does about motion (docs/detection.md, "The motion gate"):
 * nothing; measure the picture's motion against what the platform keeps
 * of the channel's recent pictures (a hardware block, or the CPU where
 * that costs less than a look) and look anyway; measure it and look only if it moved. */
enum { HAL_DET_MOTION_OFF = 0, HAL_DET_MOTION_MEASURE, HAL_DET_MOTION_GATE };

/* Look at channel `ch`'s latest picture for `kinds` (HAL_DET_*), keeping
 * what scores at least `min_score`, with `motion` (HAL_DET_MOTION_*). 0
 * with *out filled (skipped: the motion gate judged it still); 1 when
 * there is no picture newer than the last look's (nothing run, nothing
 * spent); -1 (no decoder, the engine failed). Blocks while the engines run
 * (some tens of ms). One caller at a time: the core's detection thread. */
int  hal_det_look(int ch, unsigned kinds, int min_score, int motion, hal_det_result_t *out);

/* Channel `ch`'s main stream is `w` x `h` (0 x 0: not known): the size its
 * plates are read at, and the pixels its looks track vehicles in. Any
 * thread; cheap. */
void hal_det_plate_frame(int ch, unsigned w, unsigned h);
/* Keyframe `key` of channel `ch`'s main stream (`codec`, `si`), which
 * came at `at_ms` (CLOCK_MONOTONIC, ms): decoded alone and the plates of
 * the vehicles its looks have due a read read in it; what the reads
 * decided (HAL_DET_PLATE objects, the picture's fractions) in *out. 0, or
 * -1 (no decoder or memory for it, plates not read here). Blocks while
 * it decodes and reads (some tens of ms). The detection thread. */
int  hal_det_plate(int ch, vg_codec_t codec, const vg_stream_info_t *si, const vg_au_t *key, long long at_ms,
                   hal_det_result_t *out);
/* No plate read for a while: the keyframes' decoder and its memory given
 * back (opened again by the next hal_det_plate). The detection thread. */
void hal_det_plate_close(void);

/* The pictures of face `obj` (out->obj[obj], a HAL_DET_FACE) of channel
 * `ch`'s last look, for its event image: `which` HAL_DET_STILL_FRAME, the
 * picture the look was of, as the detector saw it; HAL_DET_STILL_CROP,
 * what the face network was given (the top of the person). 0 with *pic
 * as hal_display_still's (4:2:0, video range, one malloc'd block at
 * pic->y, the caller's) and *box (may be NULL) the face in that picture's
 * pixels (x, y, w, h); -1 when there is none (another look ran since, no
 * such face, the platform keeps none). The detection thread, after the
 * look. */
enum { HAL_DET_STILL_FRAME = 0, HAL_DET_STILL_CROP = 1 };
int  hal_det_still(int ch, int obj, int which, hal_pic_t *pic, int box[4]);

/* Faces' likeness (AI > Face search, face_emb.h): what a face-recognition
 * network says of face `obj` (a HAL_DET_FACE) of channel `ch`'s last look,
 * aligned on its five landmarks (face_align_fit) from the picture the look
 * was of, at its full size: HAL_FACE_EMB numbers, any scale (the core
 * normalises them). 0, or -1 with `why` ("no face embedding model", the
 * look gone). The detection thread, after the look. */
#define HAL_FACE_EMB 128
int  hal_det_face_embed(int ch, int obj, float out[HAL_FACE_EMB], char *why, size_t cap);
/* The same of the largest face in a picture given (a picture to search
 * for, decoded by the caller: XRGB8888, w x h): 0, or -1 with `why` (no
 * model, no face found). Any thread; blocks while it runs (the engine is
 * shared with the looks). */
int  hal_det_face_embed_pic(const uint32_t *xrgb, int w, int h, float out[HAL_FACE_EMB], char *why, size_t cap);

/* The engines' work since start, for the load the page shows: microseconds
 * busy and looks run (skipped ones add nothing); and the motion measure:
 * pictures measured, the microseconds it took (the call: a hardware
 * block's time and the CPU's), which measure ("dei": the DEI engine,
 * "cpu", "" none yet). */
typedef struct {
    unsigned long long busy_us, looks;
    unsigned long long measured, measure_us;
    const char        *measure;
} hal_det_stats_t;
void hal_det_stats(hal_det_stats_t *out);

#endif /* HAL_DETECT_H */
