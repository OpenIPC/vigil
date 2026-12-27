/* SPDX-License-Identifier: GPL-3.0-or-later */
/* nvr_budget.h — an NVR's Mode as a trade (Operation > Mode): channels and
 * the largest camera picture decoded against the recorder's own analytics,
 * from the board's figures (hal_mode.h, hal_mem_budget_t). Pure C11.
 *
 * The decoders and the analytics share one video memory, laid out once a
 * boot. A mode is a row of the NVR's table: its channels, at the picture
 * size chosen above the table (the largest main stream decoded) and what
 * the local display shows. Every figure is the board's (docs/detection.md,
 * "What fits"):
 *
 *   taken whatever        base_kb, and gui_kb unless no display
 *   the live view only    plane_kb (the video plane's frames);
 *                         channels x dec(sub-stream): the grid;
 *                         (dec: hal_dec_cost_t's formula, the
 *                         board's constants)
 *                         main_decoders x dec(the largest picture):
 *                         a full-screen tile and a playback, and the
 *                         decoder device's buffer kept once (once) at
 *                         that size; where only the tiles on screen are
 *                         decoded (shown_only) the larger of the grid
 *                         with one main stream beside it (a still, a
 *                         thumbnail decoded on the side) and the main
 *                         streams alone (full screen and a playback,
 *                         the grid closed): the row says which; a
 *                         board whose decoder
 *                         takes fewer channels than a split of them all
 *                         (max_decoders) does not fit
 *   the zero channel      zero_kb unless no display (it encodes the screen)
 *   the rates, measured   the decoder engine (a picture's time:
 *   where the board has   dec_pic_us + dec_mpx_us a megapixel, at
 *   them                  HAL_CAM_FPS, the grid or a full-screen main
 *                         stream where only shown tiles decode, else
 *                         both, and the channels analysed) against
 *                         dec_busy_pct; the decoder sessions (the grid's
 *                         and the channels analysed) against dec_slots;
 *                         where the display scales every tile at its
 *                         tick (tile_hz) the pictures and scaler jobs a
 *                         second against pipe_jobs_s and the scaler's
 *                         input against scl_mpx_s; past one the row does
 *                         not fit, past warn_pct (80 %) of one it says so
 *   left                  the analytics' (the detection pool)
 *
 * and of what is left each kind of analytics needs, besides the others':
 *
 *   detection             its network's arena, det_kb, and one channel
 *                         analysed (det_chan of a sub-stream)
 *   plates                detection's, the plate set's networks,
 *                         plate_kb, the keyframe decoder at the largest
 *                         picture (key)
 *   face detection        detection's, YuNet's arena, face_kb
 *   loitering             detection's (it tracks the looks' boxes)
 *   face search           face detection's, SFace's arena, embed_kb
 *
 * A kind that does not fit is greyed with what it needs and what is left.
 * With every kind that fits counted, the rest is the channels analysed:
 * that many sub-streams' decoders (det_chan), at most the row's channels.
 * The engine's time a second (npu_us) shared by them gives how often each
 * is looked at.
 *
 * A board without the engine (analytics 0: SigmaStar's SSR621Q) has the
 * same table without the kinds: which channels fit at which picture size
 * and display, and why a row does not.
 *
 * DVRs are not traded here: their rows (chmode.h) keep every analog
 * input at every class the chip takes; this table is an NVR's.
 */
#ifndef NVR_BUDGET_H
#define NVR_BUDGET_H

#include <stddef.h>
#include <stdint.h>

#include "hal_mode.h"

/* The largest camera picture decoded: its class and the size it is costed
 * at (a camera whose main stream has more pixels than that is shown from
 * its sub-stream). */
typedef enum { NVR_RES_NONE = 0, NVR_RES_2MP, NVR_RES_4MP, NVR_RES_5MP, NVR_RES_8MP, NVR_RES_12MP, NVR_RES_N } nvr_res_t;

const char *nvr_res_key(nvr_res_t r);       /* "2mp", ...; "" for none */
const char *nvr_res_name(nvr_res_t r);      /* "2MP", ... */
nvr_res_t   nvr_res_parse(const char *key); /* NVR_RES_NONE for "" and the unknown */
unsigned    nvr_res_w(nvr_res_t r);
unsigned    nvr_res_h(nvr_res_t r);
/* w x h is within class r (its pixels at most the class's); NONE: any. */
int         nvr_res_fits(nvr_res_t r, unsigned w, unsigned h);

const char *nvr_disp_key(int d);            /* HAL_DISP_*: "live", "menus", "none" */
const char *nvr_disp_name(int d);           /* "Live view", "Menus only", "None" */
int         nvr_disp_parse(const char *key);    /* -1 unknown */

/* A figure of table `p` (n points, smallest first) at w x h: the points'
 * KiB interpolated by pixels; past the last, the last two's slope; 0 for
 * no table. */
unsigned nvr_mem_at(const hal_mem_point_t *p, int n, unsigned w, unsigned h);

/* One decoder of a w x h picture as the board's constants size it
 * (hal_dec_cost_t's formula), KiB; and the buffer the device keeps once
 * at that size as the largest open. 0 without constants. */
unsigned nvr_dec_cost_kb(const hal_dec_cost_t *c, unsigned w, unsigned h);
unsigned nvr_dec_once_kb(const hal_dec_cost_t *c, unsigned w, unsigned h);

/* The kinds of analytics a row is judged for. */
enum { NVR_K_DETECT = 0, NVR_K_PLATE, NVR_K_FACE, NVR_K_LOITER, NVR_K_EMBED, NVR_KINDS };
const char *nvr_kind_key(int k);            /* "detection", "plates", "faces", "loitering", "face_search" */
const char *nvr_kind_name(int k);           /* "Detection", "Plates", ... */

/* What the networks of this recorder take, as found (an .nvtm's arena
 * from its header; 0: not there, the board's default counted) and their
 * looks' engine time as measured (0: the board's default). */
typedef struct {
    unsigned det_arena_kb, plate_arena_kb, face_arena_kb, embed_arena_kb;
    unsigned det_us, plate_us, face_us, embed_us;
} nvr_models_t;

typedef struct {
    int      fits;                      /* every kind needs the row itself to fit */
    unsigned need_kb;                   /* the video memory it needs, with detection's */
    char     why[120];                  /* not fitting: "needs 23 MB of video memory, 9 MB left" */
} nvr_kind_t;

typedef struct {
    int        channels;
    int        fits;                    /* the decoders fit the video memory */
    char       why[120];                /* ... else why not */
    unsigned   video_kb;                /* the board's */
    unsigned   display_kb;              /* the planes and the zero channel's encoder */
    unsigned   grid_kb;                 /* the live grid's decoders */
    unsigned   main_kb;                 /* the main streams' (and the decoder's buffer kept once) */
    unsigned   side_kb;                 /* one of them (and that buffer): beside the grid where shown_only */
    unsigned   wish_kb;                 /* a large tile's main stream beside small ones (side_subs): not needed to fit */
    int        shown_only;              /* the grid's and all the main streams' not open together */
    int        mains_peak;              /* shown_only: the main streams alone take more than the grid with one */
    char       note[120];               /* fitting, mains_peak: "full screen and a playback take more than ..." */
    /* The rates the row asks for where the board measured its limits
     * (hal_mem_budget_t: 0 not counted): the decoder engine's busy share
     * (%, the grid or a full-screen main stream and the channels
     * analysed), the pictures and scaler jobs a second, the scaler's input
     * megapixels a second, the decoder sessions; past a limit the row does
     * not fit (why), past warn_pct of one rate_note says which. */
    unsigned   busy_pct, jobs_s, scl_mpx, slots;
    char       rate_note[160];
    /* The playback counted (nvr_row_play): play_n main streams at once,
     * their decoders' memory, and when the engine keeps up with fewer
     * pictures than every one of them, that it plays keyframes. */
    int        play_n;
    unsigned   play_kb;
    int        play_peak;               /* the playback's memory sets the figure */
    char       play_note[120];
    /* ... and from sub-streams: as many at once as the decoders' room,
     * sessions and rates take (play_subs_of), the channels at most; 0
     * with no live view (nothing decoded for the screen). */
    int        play_subs;
    unsigned   base_kb;
    unsigned   left_kb;                 /* the analytics' */
    nvr_kind_t kind[NVR_KINDS];
    int        analysed;                /* channels detection looks at, every kind that fits counted */
    unsigned   look_ms;                 /* each of them looked at every so many ms (detection alone) */
} nvr_row_t;

/* Row `channels` at class `res` and display `disp` on board `b` with
 * models `m` (NULL: the board's defaults). */
void nvr_row(const hal_mem_budget_t *b, const nvr_models_t *m, int channels, nvr_res_t res, int disp, nvr_row_t *out);

/* ... and a playback of `play_n` cameras at once from their main
 * streams at `res` (0: none counted beyond the main streams). While
 * Playback is open the live grid's decoders are released where only the
 * tiles on screen are decoded (its tiles are hidden): the larger of the
 * live view and the playback then counts, else both. Its memory and the
 * decoder sessions it needs fit the row or it does not fit (why); past the
 * engine's rate play_note says it plays keyframes. play_subs: the cameras
 * that play at once from their sub-streams in what the row lays out. */
void nvr_row_play(const hal_mem_budget_t *b, const nvr_models_t *m, int channels, nvr_res_t res, int disp, int play_n,
                  nvr_row_t *out);

/* The live view's grids, 1, 4, 9, 10 (2+8), 16, 25, 36, ... up to `cap`:
 * the playback counts there are. Their number (at most `max`). */
int nvr_play_counts(int cap, int *out, int max);
/* The playback counts offered at `res` and `disp` (1 always): those some
 * row of `rows` (channel counts, n_rows) fits. Their number. */
int nvr_play_offered(const hal_mem_budget_t *b, const nvr_models_t *m, const int *rows, int n_rows, nvr_res_t res,
                     int disp, int *out, int max);
/* What Playback may play at once under the mode laid out (`channels`,
 * `res`, `disp`, `play_n`): from main streams play_n (the channels at
 * most), from sub-streams the row's play_subs (the channels where the row
 * does not fit or there is no live view: the web's browser decodes its
 * own; never fewer than the main streams). Pure. */
void nvr_play_limits(const hal_mem_budget_t *b, int channels, nvr_res_t res, int disp, int play_n, int *main_n,
                     int *sub_n);

/* The table's channel counts, smallest first, those the board takes
 * (`cap`: its channels at most): 4, 9, 10, 16, 32, 36, 64 up to it, and `cap`
 * itself last when it is none of them. Their number (at most `max`). */
int nvr_counts(int cap, int *out, int max);

/* The classes offered: those whose size the decoder takes (b->max_w x
 * max_h), smallest first; NONE without a budget. Their number. */
int nvr_classes(const hal_mem_budget_t *b, nvr_res_t *out, int max);

/* The video memory the decoders take under the row (the grid's, the main
 * streams', the planes', the base: everything but the analytics'), KiB:
 * what the platform lays out for them (hal_run_mode_t.dec_kb). */
unsigned nvr_dec_kb(const nvr_row_t *r);

/* The class where none was chosen: the largest within the budget's default
 * (def_w x def_h); NONE without a budget. */
nvr_res_t nvr_res_default(const hal_mem_budget_t *b);

/* The zero channel's video stream of w x h while it is on, KiB, where the
 * table does not have it in every layout (zero_bpp; else 0). */
unsigned nvr_zero_kb(const hal_mem_budget_t *b, unsigned w, unsigned h);

/* What the connected cameras send: a stream's size and reference frames
 * (w 0: not seen). no_sub: the camera has no sub-stream, its tile decodes
 * the main one. */
typedef struct {
    unsigned w, h, refs;
} nvr_stream_t;

typedef struct {
    nvr_stream_t main, sub;
    int          no_sub;
} nvr_cam_t;

/* The video memory the cameras' decoders take beyond the row's, KiB (0:
 * they fit it, or the platform's decoders do not follow the streams':
 * dec_refs). A channel not seen counts as the table costs it; a main
 * stream over `res` is not decoded. */
unsigned nvr_cams_extra_kb(const hal_mem_budget_t *b, const nvr_cam_t *cams, int n, int channels, nvr_res_t res,
                           int disp, int play_n);

/* The split of `total_mb` of RAM the NVR's mode needs (HAL_SPLIT_NVR):
 * the media memory its row takes (nvr_dec_kb, whole MB) and `extra_kb`
 * beside it (the zero channel's stream, what the cameras need), Linux the
 * rest. No size chosen (NONE): the default class, else the largest under
 * it that leaves Linux `os_min` MB. The extra is given as far as Linux
 * keeps `os_min`, and so is the row's own wish (wish_kb); *want_mb (may
 * be NULL) is the media memory with all of the extra. 0, or -1 when the row alone leaves Linux less than `os_min`. */
int nvr_split(const hal_mem_budget_t *b, unsigned total_mb, unsigned os_min, int channels, nvr_res_t res, int disp,
              int play_n, unsigned extra_kb, unsigned *mmz_mb, unsigned *os_mb, unsigned *want_mb);

/* The networks' arenas and looks' time of this recorder: an .nvtm's header
 * (NVTM v1: its arena size, the third u32) at `path`; 0 when it is not
 * one. */
unsigned nvr_nvtm_arena_kb(const char *path);

/* Kind `kind` (NVR_K_*) does not fit row `channels` at `res`, `disp`:
 * the nearest mode where it does, as words ("needs mode 16 channels at
 * 4MP (Operation > Mode)"): a smaller picture first, then a display that
 * decodes less, then fewer channels. 1 with `out`; 0 when it fits there
 * already; -1 when no mode of this board fits it (`out` says so). */
int nvr_mode_need(const hal_mem_budget_t *b, const nvr_models_t *m, int channels, nvr_res_t res, int disp, int kind,
                  char *out, size_t cap);

/* The trade this start laid the video memory out for (main.c, before
 * hal_init; a mode saved since waits for its reboot): its picture size
 * (NONE: none chosen) and display. Any thread. */
void nvr_boot_set(nvr_res_t res, int disp, int channels);
nvr_res_t nvr_boot_res(int *disp, int *channels);
/* The trade saved (`max_res`, `display`: the configuration's keys, ""
 * none chosen; `channels` its mode's) is not the one this start laid out:
 * it waits for the reboot. 0 too before nvr_boot_set (unknown). */
int nvr_boot_pending(const char *max_res, const char *display, int channels);
/* The playback this start laid out for (main.c: main streams at once; -1
 * none), and whether the one saved differs (it waits for the reboot too). */
void nvr_boot_play_set(int n);
int  nvr_boot_play_n(void);
int  nvr_boot_play_pending(int n);
/* nvr_play_limits under the layout this start made (nvr_boot_set,
 * nvr_boot_play_set), `slots` (the player's decoders and windows: the
 * live view's channels) at most: what Playback plays at once, on the
 * screen and the web alike. At least 1 each. */
void nvr_boot_play_limits(const hal_mem_budget_t *b, int slots, int *main_n, int *sub_n);
/* Per kind (NVR_K_*), on board `b` under the trade in force: what it
 * lacks, nvr_mode_need's words ("" where it fits, or nothing is traded). */
void nvr_boot_whys(const hal_mem_budget_t *b, char why[][96], int n);

/* This recorder's networks as found in the models directories (models.h:
 * yolov8n, the plate set in use, YuNet, SFace; each file's header): what
 * nvr_row counts instead of the board's defaults (the looks' times are
 * the caller's to add, from hal_det_caps). Reads files, possibly on a
 * share: not on the UI's thread. */
void nvr_models_find(nvr_models_t *m);

#endif /* NVR_BUDGET_H */
