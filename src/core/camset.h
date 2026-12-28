/* SPDX-License-Identifier: GPL-3.0-or-later */
/* camset.h — a camera's own settings, read from it and written to it in
 * its own protocol, as a recorder's "camera parameters" pages do
 * (docs/api.md, Camera settings; docs/ui.md, Channels):
 *
 *   image     brightness, contrast, saturation, sharpness, hue, day/night
 *             (the IR-cut filter: auto, day, night), mirror, flip, WDR
 *             and its level
 *   encoding  per stream (main, sub): on or off, its sound, codec (its
 *             smart modes with it), resolution, frame rate, bitrate and its
 *             mode (CBR, VBR), GOP, profile, quality; and what one leaves
 *             of the others (camset_enc.c)
 *   OSD       the name the camera draws on its picture, whether it and
 *             the time are drawn, and in which corner
 *   texts     more lines of text on the picture
 *   masks     rectangles of the picture the camera blacks out
 *   roi       rectangles it encodes better than the rest
 *   light     the white light, backlight compensation, the IR-cut filter
 *   params    exposure, gain, white balance, noise reduction, ... (both a
 *             table, cs_x_def: a new one is a line there and one in the
 *             backend)
 *
 * What a camera offers is read with its values (cs_caps_t): ranges in the
 * camera's own units, the choices it lists, and nothing it does not have,
 * which is then neither shown nor written.
 *
 * Protocols (backends) sit behind cs_ops_t, one source file each, listed
 * in camset.c (k_backends): NETIP (camset_netip.c, Xiongmai's
 * configuration), Dahua's own (camset_dahua.c), Hikvision's ISAPI
 * (camset_hik.c) and ONVIF (camset_onvif.c: Media, Media2, Imaging). A camera is read with the backend that fits it
 * best (the channel's own protocol: NETIP for a netip:// URL, Dahua's for
 * a dahua:// one, ISAPI for a hikvision:// one, ONVIF for the others); a part
 * (image, encoding, ...) that one does not offer is read with the next
 * backend that does, and written back through the same one.
 *
 * Writing changes the camera: only when asked (the API's PUT, the page's
 * Save), never by vigild on its own, only the parts asked for, and in
 * them only what the caller changed from what was last read: a setting
 * changed elsewhere since stays as it is.
 * What the camera refuses (a NETIP Ret, an ONVIF fault) is said per call;
 * what it answers OK to and keeps is found by reading it back and
 * comparing (`mismatch`). After an encoding change the channel's session
 * of that stream is told (cs_set_reconnect), so the recorder takes the
 * new stream at once.
 *
 * Every call blocks on the network with its own time limits: the API calls
 * cs_read and cs_write on its own thread, the UI goes through
 * cs_request_* / cs_poll (a worker). Calls to one camera are one at a
 * time.
 */
#ifndef CAMSET_H
#define CAMSET_H

#include <stddef.h>
#include <time.h>

#include "channel.h"
#include "hik_xml.h"

#define CS_CH_MAX    CHANNEL_MAX
#define CS_STREAMS   2                  /* main, sub */
#define CS_RES_MAX   32
#define CS_COORD     10000              /* OSD positions: 0..CS_COORD from the top left */
#define CS_NAME_MAX  64
#define CS_REFUSED   4

/* The parts, written separately. */
enum { CS_PART_IMAGE = 1u, CS_PART_ENC = 2u, CS_PART_OSD = 4u, CS_PART_LIGHT = 8u, CS_PART_PARAM = 16u,
       CS_PART_MASKS = 32u, CS_PART_ROI = 64u, CS_PART_TEXTS = 128u, CS_PARTS = 255u };
enum { CS_IMAGE = 0, CS_ENC = 1, CS_OSD = 2, CS_LIGHT = 3, CS_PARAM = 4, CS_MASKS = 5, CS_ROI = 6, CS_TEXTS = 7,
       CS_NPARTS = 8 };
const char *cs_part_name(int part);     /* "image", "encoding", "osd", "light", "params", "masks", "roi", "texts" */

/* SMART, WHITE, IR: a camera with both lights, at night: infrared until
 * something moves, then white; white; infrared only. PLATE: exposed for
 * licence plates. */
enum { CS_DN_AUTO, CS_DN_DAY, CS_DN_NIGHT, CS_DN_SMART, CS_DN_WHITE, CS_DN_IR, CS_DN_PLATE, CS_DN_N };
/* With the smart modes some cameras have ("H.265+": still parts of the
 * picture cost next to nothing; "H.265++": more so): a way of encoding,
 * the stream is H.264 or H.265 (cs_codec_base). */
enum { CS_CODEC_H264, CS_CODEC_H264P, CS_CODEC_H265, CS_CODEC_H265P, CS_CODEC_H265PP, CS_CODEC_N };
enum { CS_RC_CBR, CS_RC_VBR, CS_RC_N };
enum { CS_PROF_BASELINE, CS_PROF_MAIN, CS_PROF_HIGH, CS_PROF_N };
enum { CS_POS_UL, CS_POS_UR, CS_POS_LL, CS_POS_LR, CS_POS_CUSTOM, CS_POS_N };

/* Their names in the API ("auto", "h265+", "vbr", "main", "top_left");
 * cs_*_parse: the index, -1 for another. */
const char *cs_dn_name(int v);
const char *cs_codec_name(int v);
const char *cs_rc_name(int v);
const char *cs_prof_name(int v);
const char *cs_pos_name(int v);
int cs_dn_parse(const char *s);
int cs_codec_parse(const char *s);
int cs_rc_parse(const char *s);
int cs_prof_parse(const char *s);
int cs_pos_parse(const char *s);

/* A range in the camera's units; min > max: not offered. */
typedef struct {
    int min, max;
} cs_range_t;
#define CS_OFFERED(r) ((r).min <= (r).max)

/* ---- image ---------------------------------------------------------------------------- */

typedef struct {
    cs_range_t brightness, contrast, saturation, sharpness, hue, wdr_level;
    unsigned   daynight;                /* CS_DN_* bits offered */
    int        mirror, flip;            /* can be set */
    /* Mirror and flip only together (ONVIF's Rotate: 180 degrees). */
    int        rotate_only;
    int        wdr;                     /* WDR on/off can be set */
} cs_image_caps_t;

typedef struct {
    int brightness, contrast, saturation, sharpness, hue;
    int daynight;                       /* CS_DN_* */
    int mirror, flip;                   /* 0, 1 */
    int wdr, wdr_level;
} cs_image_t;

/* ---- encoding -------------------------------------------------------------------------- */

typedef struct {
    int  w, h;                          /* 0x0: the camera names it only */
    char name[16];                      /* the camera's word for it (XM "1080P"); "" none */
} cs_res_t;

enum { CS_EN_NONE, CS_EN_FIXED, CS_EN_SET };    /* not said; always on; can be set */

typedef struct {
    int        present;                 /* the camera has this stream and says how it is set */
    int        enable;                  /* CS_EN_*: whether it can be switched off */
    int        audio;                   /* its sound can be switched */
    unsigned   codecs;                  /* CS_CODEC_* bits */
    int        n_res;
    cs_res_t   res[CS_RES_MAX];
    unsigned   with_main[CS_RES_MAX];   /* the sub's: which of res[] go with the main's res[i]; 0 all */
    cs_range_t fps, bitrate, gop, quality;  /* bitrate kbit/s */
    int        gop_secs;                /* the GOP is set in seconds (XM's), else in frames */
    unsigned   rcs;                     /* CS_RC_* bits */
    unsigned   profiles[CS_CODEC_N];    /* CS_PROF_* bits per codec (cs_codec_base) */
} cs_stream_caps_t;

typedef struct {
    int      on, audio;                 /* sent at all; with its sound */
    int      codec;                     /* CS_CODEC_*; -1 another (MJPEG...) */
    cs_res_t res;
    int      fps, bitrate, rc, gop, profile, quality;   /* rc, profile: -1 not known */
} cs_stream_t;

/* ---- OSD ------------------------------------------------------------------------------- */

typedef struct {
    int      name_len;                  /* the name can be changed: its most bytes; 0 not */
    int      name_switch, time_switch;  /* can be shown and hidden */
    unsigned positions;                 /* CS_POS_* bits a position can be set to (0: none) */
} cs_osd_caps_t;

typedef struct {
    int on;                             /* drawn */
    int pos;                            /* CS_POS_* */
    int x, y;                           /* where (0..CS_COORD), as read */
} cs_osd_item_t;

typedef struct {
    char          name[CS_NAME_MAX];
    cs_osd_item_t title, time;
} cs_osd_t;

/* Lines of text beside the name: "" is none, and those there are come first. */
#define CS_TEXTS_MAX 4
typedef struct {
    int      max;                       /* how many it can draw; 0 none */
    int      len;                       /* a line's most bytes */
    unsigned positions;                 /* CS_POS_* bits */
} cs_texts_caps_t;

typedef struct {
    struct {
        char s[CS_NAME_MAX];
        int  pos;                       /* CS_POS_* */
    } t[CS_TEXTS_MAX];
} cs_texts_t;

/* ---- areas: the privacy masks, the regions of interest ----------------------------------- */

#define CS_AREAS     8
#define CS_AREA_MIN  100                /* a side's least: 1 % of the picture's */
typedef struct {
    int        max;                     /* how many the camera can have; 0 none */
    cs_range_t level;                   /* ROI: how much better; min > max: not said */
} cs_areas_caps_t;

typedef struct {
    int x, y, w, h;                     /* 0..CS_COORD from the top left */
    int level;
} cs_area_t;

typedef struct {
    int       n;
    cs_area_t a[CS_AREAS];
} cs_areas_t;

/* ---- light and parameters -------------------------------------------------------------- */

/* The settings most cameras have few of: one table (cs_x_def) says each
 * one's name, kind and part, and drives its check, comparison and JSON. */
enum {
    /* light */
    CS_X_WHITE, CS_X_WHITE_FROM, CS_X_WHITE_TO, CS_X_WHITE_LEVEL, CS_X_WHITE_SECS, CS_X_WHITE_SENS,
    CS_X_WHITE_HOURS, CS_X_BACKLIGHT, CS_X_OVEREXPOSURE, CS_X_HIGHLIGHT, CS_X_IRCUT, CS_X_IRCUT_SWAP,
    /* when it goes from day to night: by itself (how readily: DN_SENS in
     * the modes from SMART on, DN_LEVEL in the others), fixed, by time */
    CS_X_DN_SWITCH, CS_X_DAY_FROM, CS_X_DAY_TO, CS_X_DN_SENS, CS_X_SPECIAL_NIGHT, CS_X_DN_LEVEL,
    /* params */
    CS_X_EXPOSURE, CS_X_EXP_MIN, CS_X_EXP_MAX, CS_X_EXP_LEVEL, CS_X_AE_SPEED, CS_X_METERING, CS_X_AGC, CS_X_GAIN,
    CS_X_SLOW, CS_X_IRIS, CS_X_WB, CS_X_FLICKER, CS_X_NR_DAY, CS_X_NR_NIGHT, CS_X_DEFOG, CS_X_DEFOG_LEVEL,
    CS_X_DIS, CS_X_LDC, CS_X_LOW_LIGHT, CS_X_CORRIDOR, CS_X_STYLE, CS_X_VOLUME,
    /* light: which one it uses, WDR's strength where the backlight mode has
     * WDR; params: the mains' frequency, noise reduction day and night alike */
    CS_X_LIGHTS, CS_X_WDR_LEVEL, CS_X_MAINS, CS_X_NR,
    CS_X_N
};
/* A number in its range; off/on; one of the names `opts`; a shutter time
 * in microseconds (0: automatic) of the camera's; minutes into the day. */
typedef enum { CS_K_NUM, CS_K_BOOL, CS_K_CHOICE, CS_K_SHUTTER, CS_K_TIME } cs_kind_t;
typedef struct {
    const char        *key, *words;     /* in the API; in a mismatch */
    int                part;            /* CS_LIGHT, CS_PARAM */
    cs_kind_t          kind;
    const char *const *opts;            /* CHOICE: their names */
    int                n_opts;
} cs_x_def_t;
const cs_x_def_t *cs_x_def(int id);

#define CS_SHUTTERS 32
typedef struct {
    cs_range_t r[CS_X_N];               /* min > max: not offered (every kind) */
    unsigned   opts[CS_X_N];            /* CHOICE: the bits offered */
    /* The shutter times: the first n_fixed can be the exposure itself,
     * all n_shutters its limits. */
    int        n_fixed, n_shutters, shutter[CS_SHUTTERS];
} cs_x_caps_t;

typedef struct {
    int v[CS_X_N];                      /* -1: another than vigil names */
} cs_x_t;

/* Shutter time `us` can be setting `id` (0, automatic: the exposure only). */
int cs_x_shutter_ok(const cs_x_caps_t *c, int id, int us);

/* ---- the whole ------------------------------------------------------------------------- */

typedef struct {
    cs_image_caps_t  image;
    cs_stream_caps_t stream[CS_STREAMS];
    cs_osd_caps_t    osd;
    cs_x_caps_t      x;
    cs_areas_caps_t  masks, roi;
    cs_texts_caps_t  texts;
    long long        power;             /* pixels a second its streams have between them; 0 not said */
    int              vbr_fps;           /* VBR: the quality sets the bitrate (cs_vbr_bitrate); 0 it does not */
} cs_caps_t;

typedef struct {
    cs_image_t  image;
    cs_stream_t stream[CS_STREAMS];
    cs_osd_t    osd;
    cs_x_t      x;
    cs_areas_t  masks, roi;
    cs_texts_t  texts;
} cs_set_t;

/* The parts `c` offers anything of (CS_PART_* bits). */
unsigned cs_parts_offered(const cs_caps_t *c);
/* Nothing offered, every value unknown. */
void cs_caps_none(cs_caps_t *c);
void cs_set_none(cs_set_t *s);

typedef enum {
    CS_OFF = 0,                         /* no camera, or disabled */
    CS_IDLE,                            /* not read yet */
    CS_BUSY,                            /* reading or writing (cs_poll) */
    CS_READY,
    CS_NONE,                            /* the camera has no settings vigil can set */
    CS_ERROR,                           /* unreachable, refused: `error` */
} cs_state_t;
const char *cs_state_name(cs_state_t s);    /* "off", "idle", "busy", "ready", "none", "error" */

typedef struct {
    cs_state_t state;
    char       backend[CS_NPARTS][8];   /* which backend each part came from ("" none) */
    cs_caps_t  caps;
    cs_set_t   set;
    char       error[160];              /* why ERROR or NONE */
    /* After a write: the parts written; what the camera refused (a call
     * it answered with an error); whether it reads back as written (1),
     * not (0, `mismatch`), or -1 no write yet. */
    unsigned   written;
    int        n_refused;
    char       refused[CS_REFUSED][160];
    int        verified;
    char       mismatch[256];
    int        restarting;              /* the camera restarts to put it in force */
    char       adjusted[160];           /* what of a write cs_check changed, in words; "" nothing */
    unsigned   gen;                     /* moves with every result */
} cs_info_t;

/* One channel's camera as the configuration has it. */
typedef struct {
    cam_addr_t addr;                    /* protocol "": no camera */
    int  enabled;
} cs_camera_t;

/* ---- the channels -------------------------------------------------------------------------- */

/* The cameras (the main thread, when the configuration changes): a
 * channel whose camera changed forgets what it read. Never blocks. */
void cs_apply(const cs_camera_t *cams, int n);

/* Read channel `ch`'s (0-based) camera now: 0 with `out` (READY, NONE,
 * OFF or ERROR), -1 no such channel. Blocks (seconds). */
int cs_read(int ch, cs_info_t *out);

/* Write the parts `parts` of `want` to channel `ch`'s camera, then read it
 * back. `base`: what `want` was made from; only what differs between the
 * two is changed, over what the camera has now, so what somebody else set
 * meanwhile stays (NULL: `want` whole). It is checked against what the
 * camera can do (cs_check: -1 and nothing written when it cannot be).
 * 0 written (`out`: verified, mismatch, refused), -1 nothing written
 * (`out->error`), -2 no such channel. Blocks. */
int cs_write(int ch, unsigned parts, const cs_set_t *base, const cs_set_t *want, cs_info_t *out);

/* The same off the caller's thread (the UI's): queued for the workers, a
 * channel's in order, several channels side by side; every channel's at
 * once fit. 0, or -1 (no channel, the queue full). cs_poll: what is
 * known now (state BUSY while a call is queued or runs). */
int  cs_request_read(int ch);
int  cs_request_write(int ch, unsigned parts, const cs_set_t *base, const cs_set_t *want);
void cs_poll(int ch, cs_info_t *out);

/* Which cameras draw a name on their pictures themselves: their tiles go
 * without the recorder's (display.name_position auto). cs_titles_poll: about
 * once a second from the main thread; asks at most one camera a call, on
 * the workers, and only for that part: one that went live (`live`, by
 * channel), one that did not answer after some minutes, every one now and
 * then. `on` 0: nobody wants to know, none is asked and what was known is
 * forgotten. `now`: the steady clock. The channel asked, -1 none.
 * cs_draws_name: 0 also while it is not known. Whatever else reads or
 * writes a camera's settings brings it up to date too. */
int  cs_titles_poll(int on, const unsigned char *live, int n, time_t now);
int  cs_draws_name(int ch);

/* After an encoding change was written: channel `ch`'s sessions of the
 * streams in `streams` (bit 0 main, 1 sub) should connect again (the app
 * sets it: channels_reconnect). NULL: nothing. */
void cs_set_reconnect(void (*fn)(int ch, unsigned streams));

/* Channel `ch`'s camera as cs_apply had it: 0, or -1 (none, or disabled).
 * The caller wipes it (it has the password). For the calls beside its
 * settings (cam_maint.h). */
int cs_camera(int ch, cs_camera_t *out);

/* Stop the workers (waiting for the calls in flight to give up). */
void cs_shutdown(void);

/* Channel `ch`'s camera was put back to its defaults: what was read of it
 * counts no more, and its streams connect again (they may be others). */
void cs_forget(int ch);

/* ---- the model -------------------------------------------------------------------------------- */

/* Make the parts `parts` of `s` something `caps` can take: what is not
 * offered keeps `cur`'s value, numbers into their ranges, a profile the
 * codec has. 0 when nothing needed changing, 1 when something was (`why`:
 * the first), -1 when it cannot be (a codec, resolution or choice the
 * camera does not offer, a name too long: `why`). */
int cs_check(const cs_caps_t *caps, const cs_set_t *cur, unsigned parts, cs_set_t *s, char *why, size_t cap);

/* Which of `parts` differ between `a` and `b` (what `caps` offers). */
unsigned cs_differ(const cs_caps_t *caps, unsigned parts, const cs_set_t *a, const cs_set_t *b);

/* The differences between what was written and what reads back, in words
 * ("brightness 60 -> 50", "main bitrate 4096 -> 2048"), in the parts
 * `parts`, of the settings that `want` changes from `base` (NULL: every
 * one): a camera that moves the bitrate with the resolution was not asked
 * to keep it. Their number; 0 none. */
int cs_diff(const cs_caps_t *caps, unsigned parts, const cs_set_t *base, const cs_set_t *want, const cs_set_t *got,
            char *out, size_t cap);

/* ---- what one encoding setting leaves of the others (camset_enc.c, pure) ---------------------- */

/* The codec without its smart mode, and that mode: 0 none, 1 "+", 2
 * "++"; the codec of the two (the nearest below where there is none). */
int cs_codec_base(int v);
int cs_codec_smart(int v);
int cs_codec_with(int base, int smart);

/* Stream `st`'s highest frame rate with the rest of `s` as it is. */
int cs_fps_max(const cs_caps_t *caps, const cs_set_t *s, int st);
/* Which of its resolutions (bits) can be chosen likewise. */
unsigned cs_res_ok(const cs_caps_t *caps, const cs_set_t *s, int st);

/* The bitrate, kbit/s, that `v`'s quality means in VBR (0: not known), the
 * table's figure behind it (H.264, vbr_fps pictures a second), and the
 * quality 1..6 nearest to the bitrate it has. */
#define CS_VBR_H265 65                  /* % of H.264's */
#define CS_VBR_I    9                   /* what an I-frame costs over the others, in them */
int cs_vbr_bitrate(const cs_caps_t *caps, int st, const cs_stream_t *v);
int cs_vbr_rate(const cs_res_t *r, int quality);
int cs_vbr_quality(const cs_caps_t *caps, int st, const cs_stream_t *v);
/* `v`'s bitrate is its quality's: not set apart. */
int cs_vbr_fixed(const cs_caps_t *caps, int st, const cs_stream_t *v);

/* Make `s` hold together after stream `st` was changed: the sub's
 * resolution one the main's allows, the frame rates within the camera's
 * power (`st`'s gives way first), VBR's bitrates the qualities' (`cur`'s
 * where nothing they come from changed). What it had to change: CS_FIT_*. */
#define CS_FPS_USUAL 25
enum { CS_FIT_RES = 1u, CS_FIT_FPS_MAIN = 2u, CS_FIT_FPS_SUB = 4u };
unsigned cs_enc_fit(const cs_caps_t *caps, const cs_set_t *cur, cs_set_t *s, int st);

/* What `want` changes from `base`, into `now`. */
void cs_merge(const cs_set_t *base, const cs_set_t *want, cs_set_t *now);

/* A resolution in words: "1920x1080", or the camera's name when that is
 * all there is. */
void cs_res_text(const cs_res_t *r, char *out, size_t cap);
/* `r` among the camera's (same size, or same name): its index, -1. */
int cs_res_find(const cs_stream_caps_t *c, const cs_res_t *r);

/* ---- JSON (the API's) ----------------------------------------------------------------------------- */

struct cJSON;
/* { "channel", "state", "error", "backend": {part: name}, "image": {...},
 *   "encoding": {"main": {...}, "sub": {...}}, "osd": {...}, "light":
 *   {...}, "params": {...}, "masks" and "roi": {"max", "areas": [{"x",
 *   "y", "width", "height" in 0..1}]}, "texts": {"max", "lines"}, and after a
 *   write "written", "refused", "verified", "mismatch" }: each setting
 *   {"value", and "min"/"max" or "options"}. */
struct cJSON *cs_info_json(int ch, const cs_info_t *i);
/* A PUT's body over `s` (what it leaves out stays): the parts it names
 * into *parts. 0, or -1 with `why`. */
int cs_set_from_json(const struct cJSON *o, const cs_caps_t *caps, cs_set_t *s, unsigned *parts, char *why,
                     size_t cap);

/* ---- the backends -------------------------------------------------------------------------------- */

/* A protocol. Each call on fresh connections, blocking, giving up once
 * *quit is set.
 *   fits   2 the camera's own protocol (its URL's), 1 it may answer it
 *          too, 0 never tried
 *   read   the parts `parts`, others too if it likes:
 *          0 with what it offers in `caps` and the values in `set` (a
 *          part it has nothing of left as cs_caps_none has it), 1 none
 *          at all (`err`), -1 failed (`err`)
 *   write  the parts `parts` of `want` (checked; `cur` is what read gave):
 *          only what differs. 0 all taken, the number of calls the camera
 *          refused (each said in `refused`, *n_refused counting), -1 none
 *          could be made (`refused[0]`: why)
 *   save   in place of write (NULL: it has none), for a camera whose every
 *          question takes long: on one connection, what `want` changes
 *          from `base` (as last read, however long ago) put into what the
 *          camera has now, and that read back into `caps` and `got`,
 *          *back the parts there (0: it could not be), with CS_RESTARTS
 *          when the camera restarts now to put it in force. Returns as write. */
#define CS_RESTARTS (1u << 31)
typedef struct {
    const char *name;                   /* "netip", "dahua", "isapi", "onvif": the API's "backend" */
    int (*fits)(const cs_camera_t *cam);
    int (*read)(const cs_camera_t *cam, const volatile int *quit, unsigned parts, cs_caps_t *caps, cs_set_t *set,
                char *err, size_t cap);
    int (*write)(const cs_camera_t *cam, const volatile int *quit, unsigned parts, const cs_set_t *cur,
                 const cs_set_t *want, char refused[][160], int max, int *n_refused);
    unsigned parts;                     /* the parts it can ever offer (0: any): not asked for others */
    int (*save)(const cs_camera_t *cam, const volatile int *quit, unsigned parts, const cs_set_t *base,
                const cs_set_t *want, cs_caps_t *caps, cs_set_t *got, unsigned *back, char refused[][160], int max,
                int *n_refused);
} cs_ops_t;

extern const cs_ops_t cs_netip_ops, cs_dahua_ops, cs_hik_ops, cs_onvif_ops;

/* Tests: these backends instead of the real ones (NULL: those again). */
void cs_set_ops_for_tests(const cs_ops_t *const *ops, int n);

/* A refusal into a backend's list. */
void cs_refuse(char refused[][160], int max, int *n, const char *fmt, ...) __attribute__((format(printf, 4, 5)));

/* ---- NETIP's wire (pure, for tests) ------------------------------------------------------------- */

/* One channel's objects: AVEnc.VideoColor's (a list of time sections),
 * Camera.Param's, Camera.ParamEx's, Simplify.Encode's, AVEnc.VideoWidget's,
 * EncodeCapability (the whole; may be NULL); any may be NULL (the camera
 * has none). `ch`: the channel, for EncodeCapability's per-channel lists. */
void cs_netip_parse(const struct cJSON *color, const struct cJSON *param, const struct cJSON *paramex,
                    const struct cJSON *encode, const struct cJSON *widget, const struct cJSON *enc_cap, int ch,
                    cs_caps_t *caps, cs_set_t *s);
/* `want` into those objects in place where it differs from `cur`, only the
 * fields vigil sets (the rest as the camera gave it). Which objects
 * changed: bits 0 color, 1 param, 2 paramex, 3 encode, 4 widget. */
unsigned cs_netip_apply(struct cJSON *color, struct cJSON *param, struct cJSON *paramex, struct cJSON *encode,
                        struct cJSON *widget, const cs_caps_t *caps, const cs_set_t *cur, const cs_set_t *want);
/* The light and the parameters, and what they add to the image (day_night's
 * two-light modes): one channel's objects, any NULL. */
typedef struct {
    struct cJSON       *param, *paramex;    /* as above */
    struct cJSON       *white, *fog;        /* Camera.WhiteLight, Camera.ClearFog */
    const struct cJSON *cam_cap, *sysfn;    /* the abilities "Camera" and "SystemFunction" */
    struct cJSON       *night, *volume;     /* Camera.SpecialNight, fVideo.Volume */
    const struct cJSON *dn_modes;           /* the ability "CameraDayLightModes" */
} cs_netip_x_t;
/* Into `caps` and `s` as cs_netip_parse left them. */
void cs_netip_parse_x(const cs_netip_x_t *o, cs_caps_t *caps, cs_set_t *s);
/* The differences into them, as cs_netip_apply: bits 1 param, 2 paramex, 5 white, 6 fog,
 * 8 night, 9 volume. */
unsigned cs_netip_apply_x(const cs_netip_x_t *o, const cs_caps_t *caps, const cs_set_t *cur, const cs_set_t *want);
/* The encoding's rest, after cs_netip_parse: AVEnc.SmartH264V2's object of
 * the channel (NULL: none) and the answers it is known from. */
typedef struct {
    struct cJSON       *smart;
    const struct cJSON *enc_cap, *sysfn, *h264;     /* EncodeCapability, SystemFunction, Encode264ability */
    const struct cJSON *sysinfo, *location;         /* SystemInfo, General.Location */
} cs_netip_enc_t;
void cs_netip_parse_enc(const cs_netip_enc_t *o, int ch, cs_caps_t *caps, cs_set_t *s);
/* The smart modes into it: 1 changed. */
int cs_netip_apply_smart(struct cJSON *smart, const cs_caps_t *caps, const cs_set_t *cur, const cs_set_t *want);
/* The masks and the regions of interest: AVEnc.VideoWidget's and AVEnc.ROI's
 * objects of the channel, the abilities "BlindCapability" and
 * "ROIRuleLimitAbility", SystemInfo; any may be NULL. */
typedef struct {
    struct cJSON       *widget, *roi;
    const struct cJSON *blind, *roi_cap, *sysinfo;
} cs_netip_areas_t;
void cs_netip_parse_areas(const cs_netip_areas_t *o, cs_caps_t *caps, cs_set_t *s);
/* Bits 4 widget, 10 roi. */
unsigned cs_netip_apply_areas(const cs_netip_areas_t *o, const cs_caps_t *caps, const cs_set_t *cur,
                              const cs_set_t *want);
/* XM's resolution names: the size of one (0 unknown), the name of mask bit `bit` ("" none). */
int cs_xm_res_size(const char *name, int *w, int *h);
const char *cs_xm_res_bit(int bit);

/* ---- Dahua's wire (pure, for tests) -------------------------------------------------------------- */

/* The configuration tables read (camset_dahua.c has their names), each
 * whole as the camera gave it, NULL what it has not. */
enum { CS_DH_COLOR, CS_DH_SHARP, CS_DH_CONTROL, CS_DH_DAYNIGHT, CS_DH_EXPOSURE, CS_DH_BACKLIGHT, CS_DH_WB, CS_DH_DENOISE,
       CS_DH_SCHEME, CS_DH_LIGHT, CS_DH_ENCODE, CS_DH_SMART, CS_DH_WIDGET, CS_DH_TITLE, CS_DH_ROI,
       CS_DH_MODE, CS_DH_STANDARD,      /* only read */
       CS_DH_N };
typedef struct {
    struct cJSON *t[CS_DH_N];
    struct cJSON *caps;                 /* devVideoInput.getCapsEx' caps */
    struct cJSON *enc;                  /* encode.getConfigCaps' params */
    int           covers;               /* the privacy masks it draws as VideoWidget's Covers */
} cs_dahua_t;
struct tm;
/* Channel `ch`'s, in the profile in force at `tm`. */
void cs_dahua_parse(const cs_dahua_t *d, int ch, const struct tm *tm, cs_caps_t *caps, cs_set_t *s);
/* `want` into the tables where it differs from `cur`: which changed, bits. */
unsigned cs_dahua_apply(cs_dahua_t *d, int ch, const struct tm *tm, const cs_caps_t *caps, const cs_set_t *cur,
                        const cs_set_t *want);
/* The Encode table into what `caps`, the camera's answer for it, allows. */
void cs_dahua_fit(cs_dahua_t *d, int ch, const struct cJSON *caps);
/* Table `name` to the camera: 0, 1 taken but in force only once it
 * restarts, -1 with `err`. */
struct dahua_ctl;
int cs_dahua_set(struct dahua_ctl *c, const char *name, const struct cJSON *table, char *err, size_t cap);
/* 1 the camera puts a smart codec in force only by a restart: it says so
 * of itself. */
int cs_dahua_smart_restarts(struct dahua_ctl *c);
/* Restart it: 0, -1 with `err`. */
int cs_dahua_restart(struct dahua_ctl *c, char *err, size_t cap);

/* ---- Hikvision's wire (pure, for tests) ----------------------------------------------------------- */

/* The documents read (camset_hik.c has their addresses) and what each can
 * be set to, empty what the camera has not. */
enum { CS_HK_IMAGE, CS_HK_LIGHT, CS_HK_MAIN, CS_HK_SUB, CS_HK_INPUT, CS_HK_OVERLAY, CS_HK_MASK, CS_HK_ROI, CS_HK_N };
typedef struct {
    hx_doc_t d[CS_HK_N], cap[CS_HK_N];
} cs_hik_t;
void cs_hik_free(cs_hik_t *h);
void cs_hik_parse(const cs_hik_t *h, cs_caps_t *caps, cs_set_t *s);
/* `want` into the documents where it differs from `cur`: which changed,
 * bits; of the picture's, which sections, and of those the ones that
 * have to go first (switched off). */
unsigned cs_hik_apply(cs_hik_t *h, const cs_caps_t *caps, const cs_set_t *cur, const cs_set_t *want, unsigned *sections,
                      unsigned *first);
/* Section `i`: its element, *at the end of its address; NULL past them. */
const char *cs_hik_section(int i, const char **at);

/* ---- ONVIF's wire (pure, for tests) -------------------------------------------------------------- */

/* GetImagingSettings and GetOptions (Imaging 2.0) into the image part. */
void cs_onvif_imaging(const char *settings, size_t slen, const char *options, size_t olen, cs_image_caps_t *c,
                      cs_image_t *v);
/* The ImagingSettings of a SetImagingSettings for what differs. "" when
 * nothing does. -1 when it does not fit. */
int cs_onvif_imaging_body(const cs_image_caps_t *c, const cs_image_t *cur, const cs_image_t *want, char *out,
                          size_t cap);
/* A Media (1) VideoEncoderConfiguration and its options; a Media2 one and
 * its options (one Options element per encoding). */
void cs_onvif_venc(const char *cfg, size_t clen, const char *opts, size_t olen, cs_stream_caps_t *c, cs_stream_t *v);
void cs_onvif_venc2(const char *cfg, size_t clen, const char *opts, size_t olen, cs_stream_caps_t *c,
                    cs_stream_t *v);
/* GetOSDs and GetOSDOptions into the OSD part. */
void cs_onvif_osd(const char *osds, size_t len, const char *opts, size_t olen, cs_osd_caps_t *c, cs_osd_t *v);
/* ... and the texts past the first, which is the name. */
void cs_onvif_texts(const char *osds, size_t len, const char *opts, size_t olen, cs_texts_caps_t *c, cs_texts_t *v);

#endif /* CAMSET_H */
