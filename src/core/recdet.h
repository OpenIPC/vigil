/* SPDX-License-Identifier: GPL-3.0-or-later */
/* recdet.h — the recorder's own detection (Events > Recorder events;
 * docs/detection.md): on a board with a neural-network engine
 * (hal_detect.h), the recorder looks at the cameras itself and reports
 * people, vehicles and animals as the cameras' own events would be.
 *
 * Per camera, what it looks for: the kinds whose Recorder events rule
 * (rec_human, rec_vehicle, rec_animal) is enabled for that camera, its
 * own rule or every camera's; how often (cameras[].rec_detect): low once
 * a second, normal 4 times, high 8 times, motion 4 times while the camera
 * reports motion; how sure (rec_sensitivity). recdet_sync keeps the two
 * in step: a camera looks exactly when one of its kinds is switched on.
 * The stream it looks at is the camera's sub-stream (its main stream when
 * it has none), taken through a stream tap (stream_tap.h) and decoded by
 * the platform on a decoder of its own, so what the screen shows does not
 * matter.
 *
 * One thread shares the engine: each camera earns looks at its rate and
 * the one owed most goes next, so when the cameras ask for more than the
 * engine has, each gets its share. What it finds is reported through
 * cam_event_report (origin CAM_EV_SRC_RECORDER) as the camera's human,
 * vehicle and animal events: recorded, searched, counted and shown as a
 * camera's; a report holds the event CHANNEL_EVENT_HOLD s, so a person
 * standing there is one event, not four a second. The alarm engine gives
 * these their own rules (ALARM_SRC_REC_*).
 *
 * Faces (rec_face) are a second stage on the people found, where the
 * platform has it (HAL_DET_FACE): a camera with Face on is looked at for
 * people whether or not its Person is on, and the top of each person
 * looked at again for a face; people are reported only with Person on.
 * A face is the camera's face event (CH_EV_FACE, origin recorder), with
 * its pictures (the frame and the crop) kept in the images share like a
 * camera's AI pictures, through the app's recdet_on_face.
 *
 * Where the platform reads plates (HAL_DET_PLATE), a camera whose
 * rec_plate switch is on is still looked at on its sub-stream, which
 * tracks its vehicles; its plates are read from its main stream, for their
 * detail, one keyframe at a time (hal_detect.h): when a look has a vehicle
 * due a read, or first sees one (asked ahead, so the keyframe is in hand
 * by the look that has it due), the camera is asked for a keyframe of its
 * main stream (channels_want_keyframe) and the next one that comes, asked
 * for or the camera's own, is taken through a keyframes-only tap and,
 * once a vehicle is due, handed to the platform, which decodes that one
 * picture and reads the plates in it. At
 * most one keyframe a second a camera (RECDET_KEY_GAP_MS), so a vehicle
 * that stays is read again a second later and its reads can agree. A
 * camera without a sub-stream is looked at on its main stream, and its
 * looks read the plates. A plate its reads agree on goes to the plate hub
 * (plate.h) with origin PLATE_SRC_RECORDER, and to the rec_plate rule.
 */
#ifndef RECDET_H
#define RECDET_H

#include "channel.h"
#include "config.h"
#include "hal_detect.h"

/* Looks a second at each rate. (An older "motion", 4 a second while the
 * camera reported motion, is normal: the motion gate, detgate.h, waits for
 * something to move at every rate, and also where the camera sends no
 * motion alarms.) */
enum { RECDET_OFF = 0, RECDET_LOW, RECDET_NORMAL, RECDET_HIGH, RECDET_RATES };
/* "off", "low", ...: cameras[].rec_detect ("motion": RECDET_NORMAL);
 * RECDET_OFF for anything else. */
int recdet_rate_of(const char *s);
/* Looks a second at rate `r`. */
int recdet_rate_looks(int r);
/* The score a find needs at sensitivity "low" | "normal" | "high" (0..100). */
int recdet_min_score(const char *sensitivity);

/* The score a face needs at sensitivity "low" | "normal" | "high" (0..100):
 * the face network's, apart from the person's. */
int recdet_face_min_score(const char *sensitivity);

/* The kinds (CH_EV_HUMAN, CH_EV_VEHICLE, CH_EV_ANIMAL, CH_EV_FACE, and
 * RECDET_KIND_PLATE: its vehicles' plates read, rec_plate's switch) camera
 * `ch` (0-based) is looked at for: those whose rule in force is enabled. A
 * camera read for plates is decoded from its main stream. */
#define RECDET_KIND_PLATE (1u << 30)
unsigned recdet_kinds(const vigil_config_t *c, int ch);

/* cameras[].rec_detect and Recorder events' rules in step, in `nc`, each
 * camera compared with `old` (the settings before this write; NULL for a
 * file loaded, or a whole configuration replaced):
 *   - an older "motion" written as "normal", what it is read as;
 *   - a kind switched on for a camera that does not look: it looks, at
 *     normal;
 *   - its last kind switched off: it does not look (off);
 *   - looking set to off with its kinds left on: they go off (its own
 *     rules, disabled);
 *   - looking at some rate with no kind on (a file from before the kinds
 *     were switches, or a rate written alone): all three kinds on (its
 *     own rules; one made from nothing does nothing but list the event,
 *     as it was);
 *   - a loaded file's camera with kinds on that does not look: its kinds
 *     off, so it goes on not looking.
 * Another rate stays the one chosen. How many cameras changed; `note`
 * says how (may be NULL). */
int recdet_sync(const vigil_config_t *old, vigil_config_t *nc, char *note, size_t cap);

/* cameras[].rec_ignore, the classes (yolo_classes) a camera's kinds leave
 * out: "bus,truck" a bit per class index; a name not in the table counts
 * as none. */
unsigned recdet_ignore_mask(const char *list);
/* A find labelled `label` (its class's name) reported on a camera whose
 * classes left out are `ignore`: 1, or 0. A label not in the table (a
 * plate, another network's) is reported. */
int recdet_class_reported(unsigned ignore, const char *label);
/* The list of `mask`'s classes, in the table's order. */
void recdet_ignore_text(unsigned mask, char *out, size_t cap);
/* The setting's check (schema_check_fn): only the classes of a kind that
 * has several (a vehicle's, an animal's), never every class of one. */
int recdet_ignore_check(const char *value, char *msg, size_t cap);

/* A plate camera's main-stream keyframes, the worker's state machine
 * (pure; exported for the tests). After each look, recdet_key_look with
 * what the platform said of its vehicles (hal_det_result_t.want_key):
 * RECDET_WANT_DUE, one is due a read; RECDET_WANT_SOON, one only just
 * seen will be (its track not confirmed yet), so the keyframe is asked for
 * ahead and is in hand by the look that has it due. RECDET_KEY_ASK: ask
 * the camera for a keyframe and take the next one. The one that comes,
 * recdet_key_came (1: keep it). recdet_key_take (1: read it now): a
 * keyframe in hand and the last look had a vehicle due. Time passing,
 * recdet_key_tick: RECDET_KEY_GIVEN_UP, none came in RECDET_KEY_WAIT_MS
 * (the next look with a vehicle due or new waits again); RECDET_KEY_DROP,
 * the one in hand was not read in RECDET_KEY_HOLD_MS (asked for ahead:
 * no ask ahead for RECDET_KEY_SOON_BACKOFF_MS). The keyframe taken that
 * the platform could not read, recdet_key_failed: not counted read, and
 * none asked for RECDET_KEY_RETRY_MS. While any camera
 * is recdet_key_busy (waiting, one in hand, or read in the last
 * RECDET_KEY_KEEP_MS), the platform's keyframe decoder is kept; else
 * given back. */
#define RECDET_KEY_GAP_MS   1000    /* between two keyframes read, at least: a vehicle that stays is read again then */
#define RECDET_KEY_WAIT_MS  4000    /* a keyframe waited for at most: asked for, or the camera's next */
#define RECDET_KEY_HOLD_MS  1000    /* one asked for ahead, kept at most for a vehicle to come due */
#define RECDET_KEY_SOON_BACKOFF_MS 10000 /* no ask ahead after one went unread (an IDR the camera sent for nothing) */
/* the keyframe decoder kept after the last read: 3 s closed and opened it
 * again for nearly every read of a car that stood a while (11 opens in an
 * NT98321's run); its memory is set aside for it whether open or not
 * (nvt_detect.c pd_held_back), so only its decoder channel is held longer */
#define RECDET_KEY_KEEP_MS  30000
#define RECDET_KEY_RETRY_MS 30000
/* RECDET_WANT_DUE_QUIET: due, but only a parked car's re-check: no
 * keyframe is asked for, the camera's own next one is taken (waited for
 * RECDET_KEY_QUIET_WAIT_MS, a GOP of up to 10 s), and the decoder is not
 * kept for it meanwhile. A vehicle due that moves or is new asks at once,
 * a quiet wait already on included. */
#define RECDET_KEY_QUIET_WAIT_MS 10000
enum { RECDET_WANT_NONE = 0, RECDET_WANT_SOON, RECDET_WANT_DUE, RECDET_WANT_DUE_QUIET };
enum { RECDET_KEY_NONE = 0, RECDET_KEY_ASK = 1, RECDET_KEY_WAIT = 2 };  /* recdet_key_look */
enum { RECDET_KEY_GIVEN_UP = 1, RECDET_KEY_DROP = 2 };            /* recdet_key_tick */
typedef struct {
    int       waiting;              /* the next keyframe is taken */
    int       early;                /* ... asked for ahead (RECDET_WANT_SOON) */
    int       quiet;                /* ... not asked for: the camera's own (RECDET_WANT_DUE_QUIET) */
    long long asked_ms;             /* since */
    int       held;                 /* one taken and not read yet */
    long long held_ms;              /* since */
    int       due;                  /* the last look had a vehicle due */
    long long next_ms;              /* no wait starts before this */
    long long soon_ms;              /* no wait ahead of a vehicle's read starts before this */
    long long read_ms;              /* the last one read (0: none) */
    unsigned  asked, came, read;    /* waits started, keyframes taken, read */
    unsigned  missed, unused;       /* waits given up, keyframes asked for ahead and never read */
    unsigned  quiet_waits;          /* waits for the camera's own keyframe (no ask) */
    unsigned long long wait_ms;     /* the taken ones' waits, summed */
} recdet_key_t;
int  recdet_key_look(recdet_key_t *k, int want, long long now_ms);
int  recdet_key_came(recdet_key_t *k, long long now_ms);
int  recdet_key_take(recdet_key_t *k, long long now_ms);
int  recdet_key_tick(recdet_key_t *k, long long now_ms);
void recdet_key_failed(recdet_key_t *k, long long now_ms);
int  recdet_key_busy(const recdet_key_t *k, long long now_ms);

/* Who keeps a face's pictures (the app: they are pixels, which the core
 * never holds): called on the detection thread right after the look that
 * found face `obj` (a HAL_DET_FACE of `r`) on channel `ch` (0-based), at
 * most once per camera per CHANNEL_EVENT_HOLD s, the best face of that
 * look; it takes them with hal_det_still before the next look. Quick:
 * the looks wait. NULL: none kept. */
typedef void (*recdet_face_fn)(int ch, const hal_det_result_t *r, int obj);
void recdet_on_face(recdet_face_fn fn);

/* Who keeps a picture of a person or a vehicle the recorder found (the
 * app: the camera's picture now, as a camera's own detection brings one,
 * so event lists show it): the best of the look as its event starts (none
 * of its kind on that camera for CHANNEL_EVENT_HOLD s before). On the detection thread, quick: it
 * only queues. NULL: none. */
typedef void (*recdet_obj_fn)(int ch, const hal_det_obj_t *o);
void recdet_on_object(recdet_obj_fn fn);

/* The configuration's new generation (main thread). */
void recdet_apply(const vigil_config_t *c);

/* The thread: 0, or -1. A platform without detection starts nothing and
 * returns 0. */
int  recdet_start(void);
void recdet_stop(void);

typedef struct {
    int      rate;                  /* RECDET_* asked for */
    unsigned kinds;                 /* HAL_DET_* it looks for (0: none) */
    int      looking;               /* its stream is being decoded for detection */
    int      plates;                /* its vehicles' plates are read too */
    unsigned keys_read, keys_missed; /* plates: main-stream keyframes read, waits for one given up */
    unsigned keys_unused;           /* ... asked for ahead of a vehicle that never came due */
    unsigned key_wait_ms;           /* and the wait for one, on average (asked to taken) */
    float    want_ps, got_ps;       /* looks a second asked for now and had (over the last seconds) */
    unsigned found;                 /* CH_EV_* it found in the last look */
    unsigned faces;                 /* faces it found, since start */
    char     why[48];               /* not looking: why ("no camera", "no stream yet", "no decoder") */
    /* its gate (detgate.h): what decides now (DETGATE_BY_*), whether the
     * camera's alarm is on, and since the gate was made the pictures
     * judged, skipped, looked at by why (DETGATE_WHY_*) and the looks
     * that found activity */
    int      gate_by, alarm;
    unsigned long long gate_pictures, gate_skipped, gate_looked[4], gate_active;
} recdet_ch_t;

typedef struct {
    unsigned    kinds;              /* HAL_DET_* the platform has; 0: no detection here */
    unsigned    look_us;            /* engine time of a look (person, vehicle, animal) */
    unsigned    face_us;            /* and of its face stage, on average when it runs (0: no faces here) */
    unsigned    plate_us;           /* and of a look's plate stage, where plates are read */
    unsigned    budget_us;          /* engine time a second */
    /* The engine's load, percent of budget_us: asked for by the settings
     * (motion cameras at their most) and had over the last seconds. */
    int         planned_pct, planned_min_pct, actual_pct;
    int         room_normal;        /* more cameras at "normal" that fit what is left */
    unsigned long long looks, behind; /* looks run; looks owed that could not be had */
    /* the gate before the looks (detgate.h), every camera's since its
     * gate was made: pictures judged, skipped; and the platform's motion
     * measure (hal_det_stats_t): its name ("dei", "cpu"; "" none used),
     * pictures measured and what one took (us) */
    unsigned long long gate_pictures, gate_skipped, measured;
    unsigned    measure_us;
    char        measure[8];
    char        why_face[96];       /* hal_det_caps_t's: why faces, plates are not in kinds ("") */
    char        why_plate[160];
    int         face_embed;         /* faces' likeness here (hal_det_face_embed: Face search) */
    char        why_embed[96];      /* ... else why not */
    unsigned    mem_kb, mem_used_kb[4]; /* hal_det_caps_t's: the analytics' video memory, by part */
    recdet_ch_t ch[CHANNEL_MAX];
} recdet_status_t;

/* A snapshot of it; any thread. */
void recdet_status(recdet_status_t *out);

#endif /* RECDET_H */
