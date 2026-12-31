/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ai_push.h — the pictures a NETIP camera pushes with its AI detections
 * (XM's OPIntelAnalysePushImg, as OpenIPC majestic implements it:
 * OpenIPC/majestic#375), as pure functions: the subscription, the push
 * record, and the pairing of a detection's two pictures.
 *
 * Subscription, msgid 2060 (NETIP_AI_SUB), on a logged-in connection:
 *   {"Name": "OPIntelAnalysePushImg", "SessionID": "0x...",
 *    "OPIntelAnalysePushImg": {"Channel": 0, "IntelType": "CarPlate",
 *                              "Opr": "Start", "ImgTypeMsk": 3}}
 * answered 2061 {"Name": "OPIntelAnalysePushImg", "Ret": 100}; another
 * Ret: the camera does not push that kind. IntelType CarPlate, FDR (face
 * detection and recognition), HumanDetection, RSP (behaviour), Face (face
 * detection only); Opr Start, Stop, Request (one result); ImgTypeMsk 1
 * the whole frame, 2 the target (the plate, the person, the face), 3 both;
 * a CarPlate's 4 more the plate cut out of the picture it was read in
 * (OpenIPC majestic, whose target is the car's close-up:
 * OpenIPC/majestic#537), 7 all three.
 *
 * Push: a binary record, on the connection that subscribed (majestic) or
 * on one that claimed the session's pushes (2062: stock XM cameras,
 * source_netip.c):
 *   @0x00  u32 image_len     the JPEG's length (little-endian)
 *   @0x04  u32 0
 *   @0x08  u32 json_len      the JSON's length + 1 (its NUL; a stock XM
 *                            camera counts its "\n\0")
 *   @0x0C  u32 0             (stock XM cameras: 20 bytes of leftovers
 *   @0x10  16 bytes reserved  up to 0x20, then a JPEG must start there)
 *   @0x20  the JPEG, image_len bytes
 *          16 bytes of padding (majestic; looked for, not counted on;
 *          none from a stock XM camera)
 *   @0x30 + image_len: the JSON, NUL-terminated:
 *   {"Name": "OPIntelAnalysePushImg", "OPIntelAnalysePushImg": {
 *     "FaceDetectType": "VehicleDetection", "EnterOrLeave": 0,
 *     "PictureType": "jpg", "VehicleID": "track-0001",
 *     "Time": "2026-11-29 12:00:00", "TCPTime": "20261129120000",
 *     "CarPlate": "ABC123", "CarPlateColor": 0, "CarPlateAccuracy": 95.0,
 *     "CarPlateX": 100, "CarPlateY": 200, "CarPlateWidth": 120,
 *     "CarPlateHeight": 40,                                  (XM's old schema)
 *     "PlateCode": "ABC123", "PlateType": 1,
 *     "PlateRect": {"TopY": 200, "LeftX": 100, "Width": 120, "Height": 40}}}
 *                                                            (and its new one)
 * Either schema, or both, is taken. CarPlateColor 0 blue, 1 yellow, 2
 * white, 3 black, 4 other. The push's msgid is not known yet: a record is
 * recognised by what it holds (ai_push_looks), whatever message brings it,
 * and one that does not fit one message continues in the next ones of the
 * same msgid (ai_push_parse says how much it still needs).
 *
 * Which picture a push carries is not said by the spec: a field that says
 * so is taken when there is one (ImgType, PicType, ... 1 or "full", 2 or
 * "target"; a plate's 3, asked for, the plate), else the pictures of one detection (the same object id, or
 * time and plate) are told apart by their size (the larger is the frame)
 * or, for one alone, by the target's box (a picture much larger than the
 * box is the frame) or, with no box in pixels, by its size (under QVGA:
 * the target; two such, both crops of it: a stock XM camera sends a face
 * as it enters and as it leaves, and no frame; the clearer is kept).
 * Asked for both, a camera may send them in either
 * order: ai_pair_t holds the first for AI_PAIR_MS for its twin. The plate's
 * own picture is waited for only until a camera has shown that it sends
 * none (one that takes ImgTypeMsk 7 as 3).
 */
#ifndef AI_PUSH_H
#define AI_PUSH_H

#include <stddef.h>
#include <stdint.h>

#define AI_PUSH_HDR      0x20
#define AI_PUSH_PAD      16
#define AI_PUSH_IMG_MAX  (2u << 20)         /* a picture, at most */
#define AI_PUSH_JSON_MAX (64u << 10)        /* its JSON, at most */
#define AI_PUSH_MAX      (AI_PUSH_HDR + AI_PUSH_IMG_MAX + 64 + AI_PUSH_JSON_MAX)
#define AI_PAIR_MS       2000               /* a picture waits this long for its twin */
#define AI_PAIR_SLOTS    4

#define AI_TEXT   24
#define AI_DETECT 32

/* What a push is of. */
typedef enum { AI_KIND_NONE = 0, AI_KIND_PLATE, AI_KIND_HUMAN, AI_KIND_FACE, AI_KIND_VEHICLE } ai_kind_t;
/* "plate", "human", "face", "vehicle"; "" none. */
const char *ai_kind_name(ai_kind_t k);
/* ... and back; AI_KIND_NONE for another. */
ai_kind_t ai_kind_of(const char *name);

/* Which picture (ImgTypeMsk's bits). */
enum { AI_PIC_FULL = 1, AI_PIC_TARGET = 2, AI_PIC_BOTH = 3, AI_PIC_PLATE = 4, AI_PIC_ALL = 7 };

/* The subscription's kinds (a camera's ai_push setting), as bits. */
enum { AI_SUB_PLATE = 1, AI_SUB_HUMAN = 2, AI_SUB_FACE = 4 };

typedef struct {
    int x, y, w, h;                         /* w 0: none */
} ai_box_t;

typedef struct {
    ai_kind_t      kind;
    char           detect[AI_DETECT];       /* the camera's word for it (FaceDetectType), cut */
    char           object[AI_TEXT];         /* its id of the object (VehicleID ...); "" */
    char           cam_time[AI_TEXT];       /* its Time ("2026-11-29 12:00:00"), or TCPTime; "" */
    char           plate[AI_TEXT];          /* as sent (cleaned by plate.h later); "" */
    int            color;                   /* CarPlateColor 0..4; -1 not said */
    int            plate_type;              /* PlateType; -1 */
    int            conf;                    /* 0..100; -1 not said */
    int            enter;                   /* EnterOrLeave; -1 */
    int            clear;                   /* Clearness, a stock XM camera's face; -1 */
    int            unconfirmed;             /* "Unconfirmed": true (OpenIPC majestic's plate guess) */
    ai_box_t       box;                     /* the target in the frame, the camera's pixels */
    int            pic;                     /* AI_PIC_FULL / _TARGET / _PLATE as a field says; 0 not said */
    const uint8_t *jpeg;                    /* into the record; NULL none */
    size_t         jpeg_len;
    int            jpeg_w, jpeg_h;          /* from its SOF; 0 not read */
} ai_push_t;

/* Does `b` (len bytes, at least the header's) start like a push record:
 * the reserved words 0, the lengths within bounds? 1 or 0. */
int ai_push_looks(const uint8_t *b, size_t len);

/* A whole record: 0 with `p` (its jpeg pointing into `b`); 1 when `b` is
 * its beginning only, *need the least it must grow to; -1 not a push
 * (lengths out of bounds, no JSON naming OPIntelAnalysePushImg). A JPEG
 * that does not start with SOI is left out (p->jpeg NULL), the rest kept. */
int ai_push_parse(const uint8_t *b, size_t len, ai_push_t *p, size_t *need);

/* The JSON alone (len bytes, NUL or not) into `p` (its picture fields
 * left as they are). 0, or -1 when it is not OPIntelAnalysePushImg's. */
int ai_push_json(const char *json, size_t len, ai_push_t *p);

/* A JPEG's size from its first SOFn. 0, or -1. */
int ai_jpeg_size(const uint8_t *b, size_t len, int *w, int *h);

/* The subscription's body (without NETIP's "\n\0"): channel `ch`'s
 * `intel` ("CarPlate", ...), `opr` ("Start", "Stop", "Request"), `mask`
 * (AI_PIC_*). Its length, 0 when it does not fit. */
size_t ai_push_sub_json(char *out, size_t cap, uint32_t session, int ch, const char *intel, const char *opr,
                        int mask);

/* A 2061 answer's Ret; -1 none. */
int ai_push_ret(const char *body, size_t len);

/* "blue", "yellow", "white", "black", "other"; "" for -1. */
const char *ai_plate_color(int c);

/* ---- one detection's pictures ------------------------------------------------------------- */

/* A detection with its pictures, resolved: `full` the frame, `target`
 * the crop, `plate` the plate cut out of the picture it was read in
 * (NULL any). The pointers are the pair's, valid during the
 * callback only. */
typedef struct {
    ai_push_t      meta;                    /* jpeg fields unused */
    const uint8_t *full, *target, *plate;
    size_t         full_len, target_len, plate_len;
    int            full_w, full_h, target_w, target_h, plate_w, plate_h;
} ai_shot_t;

typedef void (*ai_shot_fn)(void *user, const ai_shot_t *s);

/* Whether the camera sends the plate's own picture: not asked for it;
 * asked, not known yet; it does; it does not. */
enum { AI_PLATE_OFF = 0, AI_PLATE_ASKED, AI_PLATE_COMES, AI_PLATE_NONE };

typedef struct {
    struct {
        int       used;
        ai_push_t meta;
        uint8_t  *pic[2];                   /* in arrival order */
        size_t    len[2];
        int       w[2], h[2], said[2];      /* said: AI_PIC_* the push's field gave, 0 */
        int       clear[2];
        int       n;
        uint8_t  *plate;                    /* the plate's own; not one of the n */
        size_t    plate_len;
        int       plate_w, plate_h;
        int64_t   since_ms;
    } s[AI_PAIR_SLOTS];
    int mask;                               /* what was asked (AI_PIC_*): one picture needs no twin */
    int plate;                              /* AI_PLATE_*: the plate's own picture beside them */
} ai_pair_t;

void ai_pair_init(ai_pair_t *p, int mask);
/* The plates asked for with (`on`) or without their own picture, on a new
 * connection or again. */
void ai_pair_plate(ai_pair_t *p, int on);
/* A push: held for its twin, or (with it, or when no twin is to come)
 * given to `fn`; a held one it pushes out (a third picture, no room)
 * goes first. Its JPEG is copied. */
void ai_pair_add(ai_pair_t *p, const ai_push_t *push, int64_t now_ms, ai_shot_fn fn, void *user);
/* Those held for AI_PAIR_MS by `now_ms` go to `fn` as they are. */
void ai_pair_due(ai_pair_t *p, int64_t now_ms, ai_shot_fn fn, void *user);
/* All of them now (a connection closed), or forgotten when `fn` is NULL. */
void ai_pair_flush(ai_pair_t *p, ai_shot_fn fn, void *user);

/* The pushes channel `ch`'s camera accepted (AI_SUB_* bits; its source
 * sets them, 0 when it lost the connection), and all channels' together
 * (the NETIP server's abilities). Any thread. */
void     ai_push_set_accepted(int ch, unsigned kinds);
unsigned ai_push_accepted(void);

#endif /* AI_PUSH_H */
