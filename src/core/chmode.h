/* SPDX-License-Identifier: GPL-3.0-or-later */
/* chmode.h — the recorder's Mode (Operation > Mode, /api/v1/system/mode): how
 * many analog inputs at which resolution and how many network cameras
 * vigild runs, and what each channel can do. Pure C11.
 *
 * A mode is a row of a DVR's "channel mode" table: "4x720P",
 * "4x960H + 2xIP 1080P", "8xIP". The rows are not listed per board:
 * chmode_catalogue() enumerates those that fit the platform's budgets
 * (hal_mode.h) by these rules:
 *
 *   - every analog input of a row runs at one resolution, one the
 *     board's decoder chip takes; a row has all the inputs or none: a
 *     DVR never offers fewer channels than it has inputs, and a row with
 *     none has at least as many IP cameras as the board has inputs;
 *   - IP cameras come in 1, 2, 4, 8, 16, 32 or 64 (an NVR's channel
 *     counts are 1, 4, 8, 9, 16, 32 and 64), each of one class (IP
 *     1080P, IP 4M, ...) where the platform offers classes;
 *   - for each analog part (format and count) a row with no IP camera,
 *     and for each IP class the row with the most cameras that fit; then
 *     the IP-only rows, the most of each class; a row another one beats
 *     on both counts with the same formats is left out;
 *   - a row fits when the encoder takes its analog channels (main and a
 *     quarter-size sub-stream each), the decoder its IP cameras, the
 *     channels the display's tiles, and its media memory leaves Linux
 *     the platform's least (hal_mode_budget_t). Where the encoder does
 *     not take every input at CHMODE_FPS, the row caps the frame rate
 *     instead of dropping inputs (chmode_analog_fps), down to
 *     CHMODE_FPS_MIN: "8x1080N at 15 fps", as the stock firmwares of
 *     such boards run them. Likewise a class the decoder chips carry on
 *     the board's ports only at a camera's reduced rate (AHD 1080P12.5 in
 *     a 74.25 MHz slot) is offered for every input at that rate
 *     (hal_mode_budget_t.analog_fps), never for fewer inputs.
 *
 * Channel numbers follow the mode: analog inputs are always CAM1..CAMn
 * (protocol capture, channel 0..n-1), the IP cameras after them. A new
 * analog count moves the IP cameras (chmode_renumber): they keep their
 * order, and those that no longer fit are listed before the mode is
 * applied.
 */
#ifndef CHMODE_H
#define CHMODE_H

#include <stddef.h>
#include <stdint.h>

#include "hal.h"
#include "hal_mode.h"

#define CHMODE_ROWS_MAX  96
#define CHMODE_SLOTS_MAX 64
#define CHMODE_ID_MAX    40
#define CHMODE_FPS       25             /* the frame rate every class is costed at */
/* The least frame rate a row's analog inputs are capped to: 6, the
 * sub-stream rate Xiongmai's DVR firmware (V4.03.R11, AVEnc.custom) sets
 * by default. Below it the row is not offered. */
#define CHMODE_FPS_MIN   6

/* The platform's budgets (hal_caps_t.mode), or, for one that declares
 * none, those of an NVR of its max_channels (`max_total` without), in
 * `tmp`. */
const hal_mode_budget_t *chmode_budget(const hal_caps_t *caps, int max_total, hal_mode_budget_t *tmp);

/* ---- formats ---------------------------------------------------------------------- */

/* "1080p", "960h", "4mp": the key in ids and the configuration (the name
 * in lower case); NULL past the end. */
const char *chmode_fmt_key(hal_fmt_t f);
/* "1080P", "960H", "4MP": for people, and the analog front end's short
 * names (src/platform/afe, afe_fmt_info()->name) one for one. */
const char *chmode_fmt_name(hal_fmt_t f);
unsigned    chmode_fmt_w(hal_fmt_t f);
unsigned    chmode_fmt_h(hal_fmt_t f);
/* By key (case ignored); HAL_FMT_NONE for "" and the unknown. */
hal_fmt_t   chmode_fmt_parse(const char *key);
/* By the analog front end's short name (afe_fmt_info()->name: "D1",
 * "960H", "720P", "1080P", "3MP", "4MP", "5MP", "720N", "1080N"), the
 * same words as chmode_fmt_name; HAL_FMT_NONE for the unknown. */
hal_fmt_t   chmode_fmt_by_name(const char *name);
/* The class a picture of w x h belongs to (an analog decoder's format,
 * PAL or NTSC, 25 or 30 fps: by its size): the class with that size, or
 * the largest one whose width and height it reaches; HAL_FMT_NONE below
 * D1. */
hal_fmt_t   chmode_fmt_by_size(unsigned w, unsigned h);

/* ---- rows ---------------------------------------------------------------------------- */

typedef struct {
    int       analog;                   /* analog inputs used (CAM1..) */
    hal_fmt_t afmt;                     /* their format; NONE without analog */
    int       ip;                       /* IP cameras (after them) */
    hal_fmt_t ipfmt;                    /* their class; NONE: unclassed (an NVR's count) */
} chmode_row_t;

/* "4x720p+2xip1080p", "4x960h", "8xip": the row's id. */
void chmode_row_id(const chmode_row_t *r, char *out, size_t cap);
/* "4x720P + 2xIP 1080P", "8 channels" (an NVR's). */
void chmode_row_name(const chmode_row_t *r, char *out, size_t cap);
/* The name with the frame rate a capped row runs at: "8x1080N at 15 fps"
 * (chmode_analog_fps below CHMODE_FPS); the id stays the name's. */
void chmode_row_label(const hal_mode_budget_t *b, const chmode_row_t *r, char *out, size_t cap);
/* An id back into a row: 0, or -1. */
int  chmode_row_parse(const char *id, chmode_row_t *r);
int  chmode_row_eq(const chmode_row_t *a, const chmode_row_t *b);
static inline int chmode_row_channels(const chmode_row_t *r) { return r->analog + r->ip; }

/* The frame rate row `r`'s analog inputs are encoded at: CHMODE_FPS, or
 * the class's own reduced rate where the decoder carries it only at that
 * (hal_mode_budget_t.analog_fps: "8x1080P at 12 fps"), where the encoder
 * takes them all at it (enc_px_s, main and quarter sub-stream each), else
 * the most whole frames a second it takes them at; 0 below
 * CHMODE_FPS_MIN (the row does not fit) and for a row without analog. */
unsigned chmode_analog_fps(const hal_mode_budget_t *b, const chmode_row_t *r);

/* Whether `r` keeps to the rules and fits budget `b` with `mem_mb` of RAM
 * (0: the budget's own), at most `max_total` channels (vigild's own
 * limit, CHANNEL_MAX). 0, or -1 with why not in `why` (may be NULL). */
int chmode_check(const hal_mode_budget_t *b, const chmode_row_t *r, unsigned mem_mb, int max_total, char *why,
                 size_t cap);

/* The zero channel's stream (zero_stream.h) beside the mode's channels:
 * w x h pictures at fps, encoded by the same encoder; NULL or 0 x 0 none.
 * On a DVR (an encoder budget) it takes encoder time from the analog
 * inputs, and media memory where the platform works that out (mmz_kb). */
typedef struct {
    unsigned w, h, fps;
} chmode_zero_t;

/* chmode_check with the stream running too. */
int chmode_check_zero(const hal_mode_budget_t *b, const chmode_row_t *r, unsigned mem_mb, int max_total,
                      const chmode_zero_t *z, char *why, size_t cap);
/* Whether the stream has room beside row `r` (the mode in force) with
 * the media memory split in force, `mmz_now` MiB (0: not known, or the
 * platform does not split): 0 it has; 1 the split in force is short of
 * what `r` needs with it, *mmz_mb and *os_mb the split applying `r` again
 * would set (the Mode reserves exactly what its mode needs, the stream
 * counted when it is on); -1 it does not fit `r` at all (why). */
int chmode_zero_room(const hal_mode_budget_t *b, const chmode_row_t *r, unsigned mem_mb, unsigned mmz_now,
                     const chmode_zero_t *z, unsigned *mmz_mb, unsigned *os_mb, char *why, size_t cap);

/* chmode_split with the stream's memory counted. */
int chmode_split_zero(const hal_mode_budget_t *b, const chmode_row_t *r, unsigned mem_mb, const chmode_zero_t *z,
                      unsigned *mmz_mb, unsigned *os_mb);

/* The media memory row `r` needs (MiB, rounded up to the budget's step),
 * and Linux's share of `mem_mb` (0: the budget's) with it: osmem. 0, or
 * -1 when the RAM is not known or too small. */
int chmode_split(const hal_mode_budget_t *b, const chmode_row_t *r, unsigned mem_mb, unsigned *mmz_mb,
                 unsigned *os_mb);

/* ---- the split set at start (mode.auto_split) -----------------------------------------
 *
 * vigild compares, at start, the memory split in force with the one the
 * mode in force needs (chmode_split_zero) and, where the platform splits
 * its memory through U-Boot's osmem and vigild manages the system, sets it
 * and reboots once, so that a fresh board does not run with the
 * firmware's default split (osmem=32M: Linux thrashing under vigild). It
 * marks the split it set (`vigil_split=<linux>M/<total>M` in the same
 * environment): a split that is still not in force after that reboot
 * (U-Boot ignored osmem, the read-back differs) is reported, never
 * rebooted for again. */
typedef enum {
    CHMODE_AUTO_FITS = 0,               /* the split in force is the mode's, within the margin */
    CHMODE_AUTO_SET,                    /* set it and reboot */
    CHMODE_AUTO_STUCK,                  /* set once already for this target and still not in force */
} chmode_auto_t;
/* Linux's share the kernel was booted with: the last mem= of a kernel
 * command line (memparse's K, M, G; none: bytes), in KiB; 0 without one. */
unsigned long long chmode_cmdline_mem_kb(const char *cmdline);
/* The marker's text, "164M/256M" (Linux's share, the RAM); 0, or -1 when
 * it is not one. */
int chmode_auto_marker_parse(const char *s, unsigned *os_mb, unsigned *total_mb);
/* What to do at start: the mode's split `want_os_mb` of `total_mb`; the
 * kernel's share in force `now_os_kb` (0: none, the kernel took all the
 * RAM); the marker (0, 0: none). The split in force fits within
 * `margin_mb` (the budget's step: the media memory is rounded up to it,
 * so a split a step's rounding away is the same one; at least 1). */
chmode_auto_t chmode_auto_split(unsigned want_os_mb, unsigned total_mb, unsigned long long now_os_kb,
                                unsigned marker_os_mb, unsigned marker_total_mb, unsigned margin_mb);
/* Run on a board (the budget's verified list). */
int chmode_verified(const hal_mode_budget_t *b, const chmode_row_t *r);

/* Every row that fits, in the table's order (analog formats from the
 * largest, all the inputs before half, no IP before IP; then IP only).
 * Returns how many (at most `max`). */
int chmode_catalogue(const hal_mode_budget_t *b, unsigned mem_mb, int max_total, chmode_row_t *rows, int max);

/* The mode in force before one was chosen, as vigild ran until now: on a
 * board with analog inputs and `capture_cams` capture cameras set, every
 * input at the platform's format; otherwise every channel the platform
 * has (capped at `max_total`) for IP cameras, unclassed. */
chmode_row_t chmode_default(const hal_mode_budget_t *b, int capture_cams, int max_total);

/* ---- renumbering ------------------------------------------------------------------- */

enum { CHMODE_SLOT_EMPTY = 0, CHMODE_SLOT_ANALOG, CHMODE_SLOT_IP };
enum { CHMODE_GONE = -1 };

typedef struct {
    int n_old;
    /* Old slot (0-based) -> new slot, or CHMODE_GONE: an IP camera that
     * does not fit, an analog input the mode no longer uses, an empty slot. */
    int new_of_old[CHMODE_SLOTS_MAX];
    /* Analog slot k (k < row.analog) comes from old slot from_analog[k]
     * (its capture camera of input k), or -1: a new one. */
    int from_analog[CHMODE_SLOTS_MAX];
    int dropped[CHMODE_SLOTS_MAX];      /* old slots of the IP cameras that do not fit */
    int n_dropped;
    int moved;                          /* IP cameras that change their number */
} chmode_plan_t;

/* Where the cameras go under `row`. `kind` (CHMODE_SLOT_*) and
 * `input` (a capture camera's input; others ignored) per old slot,
 * `n_old` of them; `old_analog`: the analog slots of the mode in force
 * (the IP cameras' numbers counted after them). The IP cameras keep
 * their order: shifted together, gaps and all, when they fit so; packed
 * otherwise, the last ones dropped when there is no room. 0, or -1. */
int chmode_renumber(const int *kind, const int *input, int n_old, int old_analog, const chmode_row_t *row,
                    chmode_plan_t *p);

/* ---- capabilities ------------------------------------------------------------------- */

/* What a channel can do: an IP camera the first five, through its
 * protocol; an analog input the last two where the board's decoder chip
 * has them (chmode_caps gives the kind's; config_chan_caps adds the
 * chip's), not the IP ones (its own motion detection comes later). */
enum {
    CHMODE_CAP_ANALYTICS = 1u << 0,     /* the camera's AI: people, vehicles, plates */
    CHMODE_CAP_CAMSET = 1u << 1,        /* the camera's own settings (image, encoding, OSD) */
    CHMODE_CAP_PTZ = 1u << 2,           /* PTZ over its protocol */
    CHMODE_CAP_TALK = 1u << 3,          /* talking to its speaker */
    CHMODE_CAP_CAM_EVENTS = 1u << 4,    /* events the camera reports */
    CHMODE_CAP_COAX = 1u << 5,          /* its controls up the coax (UTC: OSD menu, lens) */
    CHMODE_CAP_PICTURE = 1u << 6,       /* its picture adjusted in the decoder chip */
    CHMODE_CAP_SIGNAL = 1u << 7,        /* its signal kind (AHD, CVI, TVI, CVBS) chosen in the chip */
    CHMODE_CAPS = 8,
    CHMODE_CAP_IP = (1u << 5) - 1,
    CHMODE_CAP_ANALOG = 0,
};

unsigned    chmode_caps(int analog);
/* "analytics", "camset", "ptz", "talk", "camera_events", "coax", "picture", "signal"
 * (bit index i). */
const char *chmode_cap_key(int i);
/* What a channel without capability bit `cap` lacks, in words: "no camera
 * analytics". */
const char *chmode_cap_lack(unsigned cap);

#endif /* CHMODE_H */
