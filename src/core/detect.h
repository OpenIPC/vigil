/* SPDX-License-Identifier: GPL-3.0-or-later */
/* detect.h — what the cameras detect on their own and how they are set to
 * (docs/api.md, Detection; docs/ui.md, AI): read from the camera and
 * written to it, in the camera's own protocol. The recorder runs no
 * detector of its own: on a dual Cortex-A7 without an NPU the cameras'
 * SoCs do it (motion, people, vehicles, faces, a line crossed, a field
 * entered), and their events come in already (cam_events.h).
 *
 * One model for every protocol, in the picture's coordinates:
 *   enabled      which kinds are on (CH_EV_* bits)
 *   sensitivity  per kind, 0..100 (the camera's own steps: XM's motion
 *                Level 1..6 is 0, 20, .. 100)
 *   motion grid  `cols` x `rows` cells, a row a bit mask (bit c: column c
 *                from the left), as the camera divides its picture
 *   lines        a segment a..b and the direction that counts (both, a
 *                to b: crossing from its left to its right as seen
 *                walking from a to b, or b to a)
 *   fields       polygons (intrusion)
 * Points are 0..DET_COORD from the picture's top left. What a camera
 * cannot do is not in its det_caps_t, and is neither shown nor written.
 *
 * Backends (detect_netip.c, detect_onvif.c), chosen per camera as its
 * events are (cameras[].events: netip, onvif; auto: NETIP for netip,
 * ONVIF for the others, Dahua's own for dahua, ISAPI for hikvision):
 *   NETIP  Xiongmai's configuration (ConfigGet 1042 / ConfigSet 1040):
 *          Detect.MotionDetect, Detect.HumanDetection (with its PedRule
 *          lines and areas), Detect.FaceDetection,
 *          Detect.CarShapeDetection; SystemFunction says which exist.
 *   ONVIF  the Analytics service: GetSupportedRules,
 *          GetAnalyticsModules (the cell motion engine's Sensitivity and
 *          CellLayout), GetRules (CellMotionDetector's ActiveCells,
 *          LineDetector's Segments, FieldDetector's Field);
 *          ModifyAnalyticsModules, ModifyRules, CreateRules, DeleteRules.
 *
 *   Dahua  its MotionDetect table (configManager): the switch, the
 *          sensitivity, the area.
 *   ISAPI  Hikvision's MotionDetection, LineDetection and FieldDetection
 *          documents (detect_hik.c).
 *
 * Writing changes the camera: it is done only when asked (the API's PUT,
 * the AI page's Save after its question), never by vigild on its own.
 * Every write is read back and compared: a camera that answers "OK" and
 * keeps its old values (seen on XM's ONVIF) is reported, not believed.
 *
 * Every call blocks on the network with its own time limits; the UI goes
 * through det_request / det_poll (a worker thread), the API calls det_read
 * and det_write on its own thread. Calls to one camera are one at a time.
 */
#ifndef DETECT_H
#define DETECT_H

#include <stddef.h>
#include <stdint.h>

#include "channel.h"
#include "hik_xml.h"

#define DET_CH_MAX      CHANNEL_MAX
#define DET_COORD       10000
#define DET_GRID_MAX    32
#define DET_LINES_MAX   4
#define DET_FIELDS_MAX  4
#define DET_PTS_MAX     8
#define DET_KINDS       6               /* CH_EV_MOTION .. CH_EV_INTRUSION: bits 0..5 */

typedef enum { DET_BACKEND_NONE = 0, DET_BACKEND_NETIP, DET_BACKEND_ONVIF, DET_BACKEND_DAHUA,
               DET_BACKEND_ISAPI } det_backend_t;
const char *det_backend_name(det_backend_t b);     /* "", "netip", "onvif", "dahua", "isapi" */

enum { DET_DIR_BOTH = 0, DET_DIR_AB, DET_DIR_BA };
const char *det_dir_name(int dir);                 /* "both", "a_to_b", "b_to_a" */
int det_dir_parse(const char *s);                  /* -1 for another */

typedef struct {
    int x, y;                           /* 0..DET_COORD */
} det_pt_t;

typedef struct {
    det_pt_t a, b;
    int      dir;                       /* DET_DIR_* */
} det_line_t;

typedef struct {
    int      n;
    det_pt_t p[DET_PTS_MAX];
} det_field_t;

/* What the camera does itself on motion, and whether it draws what it
 * follows on its picture. */
#define DET_SOUNDS     16
#define DET_REPEAT_MAX 3600
typedef struct {
    int id;                             /* the camera's */
    char name[48];
} det_sound_t;

typedef struct {
    int siren;                          /* 1: it sounds a warning */
    int sound;                          /* which: det_sound_t.id */
    int repeat;                         /* seconds until it sounds again, 0 once */
    int light;                          /* 1: it lights its lamp */
    int traces;                         /* 1: it draws the way of what it follows */
} det_alarm_t;

/* What can be read and set on this camera. */
typedef struct {
    unsigned supported;                 /* CH_EV_* kinds it detects */
    unsigned switchable;                /* ... turned on and off here */
    unsigned sensitive;                 /* ... with a sensitivity set here */
    int      sens_step[DET_KINDS];      /* the camera's steps on 0..100 (1: any value) */
    int      cols, rows;                /* the motion grid; 0: no region set here */
    int      max_lines, max_fields;     /* 0: none set here */
    int      line_dir;                  /* a line's direction can be set */
    int      field_pts;                 /* the most points a field can have */
    int      max_shapes;                /* lines and fields together at most; 0: no such limit */
    int      siren, repeat, light, traces;  /* det_alarm_t's that can be set here */
    int         n_sounds;               /* 0: the sound is not chosen here */
    det_sound_t sounds[DET_SOUNDS];
} det_caps_t;

/* How it is set. */
typedef struct {
    unsigned    enabled;                /* CH_EV_* */
    int         sens[DET_KINDS];        /* 0..100; -1 not known */
    uint32_t    grid[DET_GRID_MAX];
    int         n_lines;
    det_line_t  lines[DET_LINES_MAX];
    int         n_fields;
    det_field_t fields[DET_FIELDS_MAX];
    det_alarm_t alarm;
} det_set_t;

typedef enum {
    DET_OFF = 0,                        /* no camera, or disabled */
    DET_IDLE,                           /* not read yet */
    DET_BUSY,                           /* reading or writing (det_poll) */
    DET_READY,
    DET_NONE,                           /* the camera has no detection to set this way */
    DET_ERROR,                          /* unreachable, refused, ...: `error` */
} det_state_t;
const char *det_state_name(det_state_t s);  /* "off", "idle", "busy", "ready", "none", "error" */

typedef struct {
    det_state_t   state;
    det_backend_t backend;
    det_caps_t    caps;
    det_set_t     set;
    char          error[160];           /* why ERROR or NONE */
    /* After a write: 1 the camera reads back as written; 0 it does not
     * (`mismatch` says what differs), -1 no write yet. */
    int           verified;
    char          mismatch[160];
    unsigned      gen;                  /* moves with every result */
} det_info_t;

/* One channel's camera as the configuration has it. */
typedef struct {
    cam_addr_t addr;                    /* protocol "": no camera */
    char events[12];                    /* "auto", "netip", "onvif", "majestic", "off" */
    int  enabled;
} det_camera_t;

/* ---- the channels ------------------------------------------------------------------- */

/* The cameras (from the main thread, when the configuration changes): a
 * channel whose camera changed forgets what it read. Never blocks on the
 * network. */
void det_apply(const det_camera_t *cams, int n);

/* Channel `ch`'s camera as det_apply gave it: 0 (the caller wipes the
 * copy's password), or -1 (none, switched off). Never blocks long. */
int det_camera(int ch, det_camera_t *out);

/* Read channel `ch`'s (0-based) camera now. 0 with `out` (state READY,
 * NONE or ERROR), -1 for no such channel. Blocks (seconds). */
int det_read(int ch, det_info_t *out);

/* Write `want` to channel `ch`'s camera, then read it back: 0 with `out`
 * (verified 1 or 0), -1 when nothing could be written (`out->error`),
 * -2 no such channel. `want` is checked first (det_check). Blocks. */
int det_write(int ch, const det_set_t *want, det_info_t *out);

/* The same as a read-modify-write under the channel's lock: `merge` gets
 * what the camera has now in `s` (its caps in `caps`) and changes only
 * what its caller means to; -1 refuses (`why` says why: nothing is
 * written). So two clients setting different things do not undo each
 * other. Returns as det_write. Blocks. */
typedef int (*det_merge_fn)(void *ctx, const det_caps_t *caps, det_set_t *s, char *why, size_t cap);
int det_update(int ch, det_merge_fn merge, void *ctx, det_info_t *out);

/* The same off the caller's thread (the UI's): queued for the worker,
 * which runs one at a time. 0, or -1 (no channel, the queue is full).
 * det_poll: what is known now (state BUSY while one is queued or runs). */
int  det_request_read(int ch);
int  det_request_write(int ch, const det_set_t *want);
void det_poll(int ch, det_info_t *out);

/* What was read of channel `ch`'s camera counts no more (it was put back
 * to its defaults): read again when next asked for. */
void det_forget(int ch);

/* Stop the worker (waiting for a call in flight to give up). */
void det_shutdown(void);

/* ---- the model ---------------------------------------------------------------------- */

/* Make `s` something `caps` can take: kinds it cannot switch keep `cur`'s
 * state, sensitivities on its steps and in range, the grid inside it,
 * lines and fields within their numbers, points inside the picture, a
 * field with 3 or more points. 0 when it needed nothing, 1 when something
 * was changed (`why` says the first), -1 when it cannot be (`why`). */
int det_check(const det_caps_t *caps, const det_set_t *cur, det_set_t *s, char *why, size_t cap);

/* The differences between what was written and what reads back, in words
 * ("motion grid", "line 2", "human sensitivity 50 -> 60"), the ones
 * `caps` covers. 0: none. */
int det_diff(const det_caps_t *caps, const det_set_t *want, const det_set_t *got, char *out, size_t cap);

/* A sensitivity on the camera's steps (`step` 1..100). */
int det_sens_snap(int v, int step);

/* CH_EV_* bit k <-> kind k ("motion", "human", "face", "vehicle",
 * "line_crossing", "intrusion": ch_event_name's). */
int det_kind_of(const char *name);      /* the bit index, -1 none */

/* ---- JSON (the API's) ------------------------------------------------------------------- */

struct cJSON;
/* { "channel", "state", "backend", "error", "supported": [...],
 *   "editable": {...}, "grid": {...}, "settings": {...}, "verified",
 *   "mismatch" } */
struct cJSON *det_info_json(int ch, const det_info_t *i);
struct cJSON *det_set_json(const det_caps_t *caps, const det_set_t *s);
/* The settings object over `s` (what it leaves out stays as in `s`).
 * 0, or -1 with `why`. */
int det_set_from_json(const struct cJSON *o, const det_caps_t *caps, det_set_t *s, char *why, size_t cap);

/* ---- the backends ------------------------------------------------------------------------ */

/* A backend's calls, each on a fresh connection, blocking, giving up once
 * *quit is set. read: 0 with caps and set, 1 the camera has none (`err`),
 * -1 failed (`err`). write: 0 written, 1 none to write, -1 failed. */
typedef struct {
    int (*read)(const det_camera_t *cam, int ch, const volatile int *quit, det_caps_t *caps, det_set_t *set,
                char *err, size_t cap);
    int (*write)(const det_camera_t *cam, int ch, const volatile int *quit, const det_set_t *want, char *err,
                 size_t cap);
} det_ops_t;

extern const det_ops_t det_netip_ops, det_onvif_ops, det_dahua_ops, det_hik_ops;

/* Tests: every camera through `ops` (NULL: the real backends again). */
void det_set_ops_for_tests(const det_ops_t *ops);

/* ---- NETIP's wire (pure, for tests) -------------------------------------------------------- */

struct cJSON;
/* From one channel's objects of Detect.MotionDetect, Detect.HumanDetection,
 * Detect.FaceDetection, Detect.CarShapeDetection (any may be NULL: the
 * camera has none) and SystemFunction's AlarmFunction (may be NULL). */
void det_netip_parse(const struct cJSON *motion, const struct cJSON *human, const struct cJSON *face,
                     const struct cJSON *car, const struct cJSON *alarm_fn, det_caps_t *caps, det_set_t *s);
/* `s` into those objects, in place (only what `caps` covers; the rest of
 * each object as the camera gave it). */
/* The camera's own siren and light (motion's EventHandler, as
 * SystemFunction's OtherFunction says it has them; the sounds' names from
 * Ability.VoiceTipType, NULL: not asked) and the traces (HumanDetection). */
void det_netip_parse_alarm(const struct cJSON *motion, const struct cJSON *human, const struct cJSON *other_fn,
                           const struct cJSON *voices, det_caps_t *caps, det_set_t *s);
void det_netip_apply_alarm(struct cJSON *motion, struct cJSON *human, const det_caps_t *caps, const det_alarm_t *cur,
                           const det_alarm_t *want);
void det_netip_apply(struct cJSON *motion, struct cJSON *human, struct cJSON *face, struct cJSON *car,
                     const det_caps_t *caps, const det_set_t *s);

/* ---- Dahua's wire (pure, for tests) --------------------------------------------------------- */

/* One channel's object of MotionDetect: its switch and sensitivity over
 * what ONVIF gave. 0, -1 not one. */
int det_dahua_parse(const struct cJSON *motion, det_caps_t *caps, det_set_t *s);
/* Into it: 1 changed. */
int det_dahua_apply(struct cJSON *motion, const det_set_t *want);

/* ---- Hikvision's wire (pure, for tests) ------------------------------------------------------ */

/* The documents, empty what the camera has not; motion's sensitivity range
 * is in its capabilities. */
enum { DET_HK_MOTION, DET_HK_LINE, DET_HK_FIELD, DET_HK_N };
typedef struct {
    hx_doc_t d[DET_HK_N], motion_caps;
} det_hik_t;
void det_hik_free(det_hik_t *h);
void det_hik_parse(const det_hik_t *h, det_caps_t *caps, det_set_t *s);
/* `want` into them: which changed, bits. */
unsigned det_hik_apply(det_hik_t *h, const det_set_t *want);

/* ---- ONVIF's wire (pure, for tests) --------------------------------------------------------- */

#define DET_ONVIF_RULES 16

typedef struct {
    char name[64];                      /* the rule's Name */
    char type[64];                      /* its Type, as written ("tt:LineDetector") */
    int  kind;                          /* the CH_EV_* bit index; -1 none vigil sets */
    int  index;                         /* lines and fields: which one in det_set_t */
} det_onvif_rule_t;

typedef struct {
    char             vac[64];           /* the VideoAnalyticsConfiguration's token */
    char             module[64];        /* the cell motion engine's Name ("" none) */
    char             layout[512];       /* its Layout ElementItem's content, as written */
    int              n_rules;
    det_onvif_rule_t rules[DET_ONVIF_RULES];
    char             motion_items[8][2][96];    /* the motion rule's other SimpleItems: name, value */
} det_onvif_state_t;

/* The token of the VideoAnalyticsConfiguration of device channel
 * `channel`'s first profile that has one, in a GetProfiles answer (any
 * profile's where it has no such channel: disc_onvif_channel_profiles). 0,
 * or -1 (none). */
int det_onvif_vac(const char *xml, size_t len, int channel, char *out, size_t cap);
/* What GetSupportedRules says the camera can do. */
void det_onvif_supported(const char *xml, size_t len, det_caps_t *caps, det_onvif_state_t *st);
/* GetAnalyticsModules: the cell motion engine's sensitivity and layout. */
void det_onvif_modules(const char *xml, size_t len, det_caps_t *caps, det_set_t *s, det_onvif_state_t *st);
/* GetRules: motion cells, lines and fields, the rules' names. */
void det_onvif_rules(const char *xml, size_t len, det_caps_t *caps, det_set_t *s, det_onvif_state_t *st);
/* The request bodies. -1 when they do not fit. */
int det_onvif_modify_modules_body(const det_onvif_state_t *st, int sens, char *out, size_t cap);
/* ModifyRules for the rules that stay, CreateRules for the new ones,
 * DeleteRules for the ones gone: each "" when there is nothing to do. */
int det_onvif_rules_bodies(const det_onvif_state_t *st, const det_caps_t *caps, const det_set_t *s,
                           char *modify, size_t mcap, char *create, size_t ccap, char *del, size_t dcap);

/* ONVIF's ActiveCells: a bitmap of the cells row by row, the first cell in
 * the top bit, PackBits-compressed, in base64 (Analytics Service
 * Specification, CellMotionDetector). */
int det_cells_decode(const char *b64, int cols, int rows, uint32_t *grid);
int det_cells_encode(const uint32_t *grid, int cols, int rows, char *out, size_t cap);
/* PackBits (Apple's TIFF run-length coding), for the tests. */
size_t det_packbits(const uint8_t *in, size_t n, uint8_t *out, size_t cap);
long   det_unpackbits(const uint8_t *in, size_t n, uint8_t *out, size_t cap);

#endif /* DETECT_H */
