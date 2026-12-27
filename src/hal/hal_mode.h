/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hal_mode.h — what a platform can run at once, for the recorder's Mode
 * (Operation > Mode; src/core/chmode.h enumerates the modes from it).
 *
 * A mode is a row of a DVR's "channel mode" table: how many analog
 * inputs, at which resolution, and how many network (IP) cameras, of
 * which class. The platform does not list its modes: it declares its
 * budgets here, and chmode_catalogue() offers every row that fits them.
 *
 *   analog inputs   the BNC inputs and the formats the board's video
 *                   decoder chip takes (NVP6134: CVBS 960H, AHD 720P,
 *                   1080N, 1080P, ...)
 *   encoder         pixels a second the SoC encodes: every analog
 *                   channel is encoded by vigild, its main stream and a
 *                   sub-stream (chmode.h counts the sub-stream as a
 *                   quarter of the main's pixels)
 *   decoder         pixels a second it decodes: every IP camera's main
 *                   stream, at its class's size
 *   channels        how many the display and the HAL's tables take
 *                   (hal_caps_t.max_channels)
 *   media memory    the MMZ a mode needs: what the platform works out
 *                   from the mode's allocations (mmz_kb), else a base
 *                   (display, UI, common pools) and bytes per pixel of
 *                   each analog and IP channel; what is left of the RAM
 *                   is Linux's. Where
 *                   the split is the U-Boot environment's `osmem`
 *                   (`split`), applying a mode sets it and reboots.
 *
 * The figures are estimates per SoC; a row that fits them but has not
 * run on a board is offered marked "not verified" until its id is in
 * `verified` (docs/porting.md, "Verify").
 */
#ifndef HAL_MODE_H
#define HAL_MODE_H

#include <stdint.h>

/* Resolution classes, analog and IP alike, smallest first. They are the
 * analog front end's short format names (src/platform/afe: afe_fmt_info()
 * ->name "D1", "960H", "720P", "1080P", "3MP", "4MP", "5MP", "720N",
 * "1080N", "3M-N", "4M-N", "5M-N"), one for one, smallest picture first: an AFE format (CVBS PAL or NTSC, AHD at 25, 30,
 * 50 or 60 fps) maps onto its class by that name (chmode_fmt_by_name) or
 * its size (chmode_fmt_by_size); the frame rate and the colour system do
 * not change what a mode costs here beyond the class's own figures. */
typedef enum {
    HAL_FMT_NONE = 0,
    HAL_FMT_D1,                         /* CVBS 720x576 (PAL) / 720x480 (NTSC) */
    HAL_FMT_720N,                       /* half-width 720P: 640x720 */
    HAL_FMT_960H,                       /* CVBS 960x576 / 960x480 */
    HAL_FMT_720P,                       /* 1280x720 */
    HAL_FMT_1080N,                      /* half-width 1080P: 960x1080 */
    HAL_FMT_3MN,                        /* half-width 3MP: 1024x1536 */
    HAL_FMT_4MN,                        /* half-width 4MP: 1280x1440 */
    HAL_FMT_1080P,                      /* 1920x1080 */
    HAL_FMT_5MN,                        /* half-width 5MP: 1296x1944 */
    HAL_FMT_3M,                         /* 3MP: 2048x1536 */
    HAL_FMT_4M,                         /* 4MP: 2560x1440 */
    HAL_FMT_5M,                         /* 5MP: 2592x1944 */
    HAL_FMT_N
} hal_fmt_t;

#define HAL_FMT_BIT(f) (1u << (f))

struct hal_run_mode;                    /* hal_run_mode_t, below */

/* What an IP camera costs the decoder and its media memory: its
 * sub-stream, decoded wherever its tile is a quarter of the screen or
 * less, and one camera's main stream at the row's class, the one large
 * tile or full screen there is at a time (channels_set_tiles,
 * docs/architecture.md "Main stream and sub-stream"; recording never
 * decodes). Sub-streams are costed at D1 PAL, 704x576, the largest of
 * the sizes cameras send (D1 and CIF, architecture.md "the coded
 * size's"); a camera without one shows its main stream everywhere and
 * costs more than the Mode counted. */
#define HAL_SUB_W 704
#define HAL_SUB_H 576
/* The frame rate the Mode counts a camera at (its sub-stream and its main
 * stream alike), the display's tick where the platform scales every tile
 * each tick whatever its camera sends, and an analog input's live view at
 * the scaler (NA51068: 8 1080p-class inputs about 250 Mpx/s, an estimate). */
#define HAL_CAM_FPS        25
#define HAL_TICK_HZ        30
#define HAL_ANALOG_LIVE_HZ 15

/* How the RAM is split between Linux (U-Boot's osmem) and the media
 * memory: not by the mode; by this budget's figures for the mode's row
 * (mmz_kb, or the base and the bytes a pixel); or, an NVR's, by its
 * table's (hal_mem_budget: the channels, the largest picture and the
 * playback chosen). Linux gets the rest. */
enum { HAL_SPLIT_NONE = 0, HAL_SPLIT_MODE = 1, HAL_SPLIT_NVR = 2 };

typedef struct {
    int      analog_inputs;             /* BNC inputs; 0: an NVR */
    /* HAL_FMT_BIT of each format the board's decoder chip(s) take: on an
     * AFE board, afe_caps_t.in_fmts mapped by name (chmode_fmt_by_name). */
    uint32_t analog_fmts;
    uint32_t analog_partial;            /* of those, set up from incomplete datasheets (afe_caps_t
                                         * .partial_fmts): never "verified" */
    /* Per format, the frame rate its inputs run at where the decoder's
     * ports carry the class only at a reduced rate (0: CHMODE_FPS): 12 for
     * AHD 1080P12.5 in a 74.25 MHz slot, 18 for 3M-N, 15 for 4M-N. PAL's,
     * whole frames (12.5 shows as 12); a row's rate is the lower of it and
     * the encoder's (chmode_analog_fps). */
    uint8_t  analog_fps[HAL_FMT_N];
    /* The chip takes one format for every input (afe_caps_t.one_format;
     * NVP6114, NVP1914, NVP1918). Every row keeps its inputs at one
     * format anyway; 0 leaves room for rows mixing formats later. */
    int      one_format;
    hal_fmt_t analog_fmt;               /* the format the inputs run at before a mode is chosen */
    uint32_t ip_fmts;                   /* the IP classes offered as columns (none: one "IP" column) */
    int      mixed;                     /* analog inputs and IP cameras can run at once */
    int      ip_max;                    /* IP cameras the decoder opens at most */
    int      channels_max;              /* channels at once (display tiles, the HAL's tables) */
    uint64_t enc_px_s;                  /* the encoder's pixels a second; 0: no analog */
    uint64_t dec_px_s;                  /* the decoder's; 0: not counted (IP limited by ip_max only) */
    /* A hybrid row's (analog inputs and IP cameras at once) limits where
     * measured, 0: not counted: the decoder sessions the driver takes (the
     * IP tiles' and detection's), and the scaler's input pixels a second
     * (each analog input's live view about HAL_ANALOG_LIVE_HZ times a
     * second, each IP tile at the display's tick, HAL_TICK_HZ). An
     * analog-only or IP-only row is never refused by them: a DVR keeps
     * every input at every class. */
    int      hy_slots;
    uint64_t hy_scl_px_s;
    unsigned mem_mb;                    /* the board's RAM when the environment does not say (totalmem) */
    unsigned mmz_base_mb;               /* media memory with no channel */
    unsigned mmz_analog_bpp;            /* media memory per pixel of an analog channel, bytes */
    unsigned mmz_ip_bpp;                /* ... of an IP camera */
    unsigned mmz_step_mb;               /* the media memory rounded up to this (0: 1) */
    /* Where the platform works the media memory out from what a mode
     * allocates: KiB for mode `m` (every sub-stream counted), in place of
     * the base and the bytes per pixel above. */
    uint64_t (*mmz_kb)(const struct hal_run_mode *m);
    unsigned os_min_mb;                 /* the least Linux runs vigild in */
    int      split;                     /* HAL_SPLIT_*: the split is U-Boot's osmem, applying a mode sets it */
    /* Where the split is not worked out per mode but Linux still boots
     * with mem=${osmem} (HAL_SPLIT_NONE, and HAL_SPLIT_NVR while its
     * figures cannot be read): the share vigild sets at start when the one
     * in force is below os_min_mb (a fresh board's osmem=32M), and
     * reboots for (mgmt.h, "the split set at start"); 0: os_min_mb. */
    unsigned os_mb;
    const char *const *verified;        /* NULL-terminated ids (chmode_row_id) that ran on a board */
} hal_mode_budget_t;

/* The mode vigild runs (the configuration's, chmode's row in force),
 * told to the platform before hal_init: what it captures and how it
 * sizes its media memory's pools follow it. */
typedef struct hal_run_mode {
    int       analog;                   /* analog inputs in use, CAM1 onwards */
    hal_fmt_t afmt;                     /* their format; HAL_FMT_NONE without */
    int       ip;                       /* IP cameras after them */
    hal_fmt_t ipfmt;                    /* their class; HAL_FMT_NONE unclassed */
    int       sub;                      /* an analog input's sub-stream is recorded (record_sub) */
    /* The zero channel's stream (hal_zero.h) when it is on: its encoder
     * and buffers counted with the mode's (mmz_kb); 0 x 0 off. */
    unsigned  zero_w, zero_h, zero_fps;
    /* An NVR's video memory as the Mode laid it out (hal_mem_budget_t,
     * nvr_budget.h): the largest main stream decoded (0 x 0: no cap, the
     * platform's own layout as before a picture size was chosen), what the
     * local display shows (HAL_DISP_*), and the decoders' share (KiB: the
     * live grid's and the main streams', at the mode's channels); the
     * rest of the video memory is the analytics'. */
    unsigned  max_w, max_h;
    int       display;
    unsigned  dec_kb;
    /* ... and the playback it is laid out for (config mode.play_n): main
     * streams at once, each decoded at play_w x play_h (the largest; the
     * sub-streams play in the live grid's room); 0: the main streams'
     * room alone. */
    int       play_n;
    unsigned  play_w, play_h;
} hal_run_mode_t;

/* Before hal_init; a platform without analog inputs may ignore it. */
void hal_mode_set(const hal_run_mode_t *m);

/* ---- an NVR's video memory: decoders against analytics -------------------------------
 *
 * Where the decoders and the recorder's own analytics (hal_detect.h) share
 * one video memory laid out once a boot (Novatek's HDAL memory), the Mode
 * trades channels and the largest main stream decoded for analytics
 * (nvr_budget.h works the table out). Where a board has no analytics
 * engine but its decoders share a media memory of a known size
 * (SigmaStar's MMA heap), the same table says which channels fit at which
 * picture size and display, and why a row does not (its memory, its
 * decoder's channels): analytics = 0. The platform gives what it measured
 * (docs/platforms/<name>.md, "Video memory"), as data, never a table of
 * modes: the memory there is, the parts every layout has, what one
 * decoder of a picture size takes, and its networks' defaults until their
 * files are read.
 *
 * What the local display shows (Operation > Mode, "Local display"): the
 * live view (tiles decoded: the grid's sub-streams and a few main
 * streams); the menus only (the UI plane over black: no tile decoded,
 * no video plane); nothing (no display at all, no zero channel: the
 * recorder is used through the web and the app, which decode the
 * streams they get themselves). */
enum { HAL_DISP_LIVE = 0, HAL_DISP_MENUS = 1, HAL_DISP_NONE = 2 };

/* A size's figure, measured: w x h's KiB. A table smallest first; between
 * two the figure is interpolated by pixels, past the last extrapolated. */
typedef struct {
    unsigned w, h;
    unsigned kb;
} hal_mem_point_t;

/* What one decoder takes, as its SDK sizes its buffers: the platform's
 * constants (measured, or the SDK's rules where no board was measured:
 * docs/platforms/<name>.md says which), the formula nvr_budget.c's
 * (nvr_dec_cost_kb). P is the picture's pixels with its width and height
 * rounded up to `align`. In bytes:
 *
 *   pics x (P x pic_num / pic_den + pic_kb KiB)       its decoded pictures
 * + pics x P x copy_num / copy_den                    a reduced copy of each
 * + the bitstream buffer: P x bs_num / bs_den + bs_kb KiB, or the first
 *   of bs_steps whose pixels are at least P (a step table)
 * + work_kb KiB
 * + outs x NV12 of the picture at most out_w x out_h  output pictures
 *
 * and once for every decoder of the device, at the largest picture open,
 * P x once_num / once_den less once_less_kb KiB (none below that). */
typedef struct {
    unsigned align;                     /* 0: 16 */
    unsigned pics;                      /* decoded pictures held: references and the one decoded */
    unsigned pic_num, pic_den, pic_kb;
    unsigned copy_num, copy_den;        /* 0: no reduced copies */
    unsigned bs_num, bs_den, bs_kb;
    const hal_mem_point_t *bs_steps;    /* a step table instead (NULL: the line above) */
    int      n_bs_steps;
    unsigned work_kb;
    unsigned outs, out_w, out_h;        /* output pictures apart from the decoded ones (0: none) */
    unsigned once_num, once_den, once_less_kb;
} hal_dec_cost_t;

typedef struct {
    unsigned video_kb;                  /* the video memory there is */
    unsigned base_kb;                   /* every layout's: common pools, OSD, the decoders' scratch */
    unsigned plane_kb;                  /* the video plane's frames: the live view's only */
    unsigned gui_kb;                    /* the UI plane: the live view's and the menus' */
    unsigned zero_kb;                   /* the zero channel's encoder: not without a display */
    /* The zero channel's video stream (hal_zero.h), bytes a pixel of it:
     * counted only while it is on (nvr_zero_kb); 0: in zero_kb. */
    unsigned zero_bpp;
    /* One decoder of the live view (hal_dec_cost_t). */
    hal_dec_cost_t dec;
    /* A main stream's, where costed with more pictures held than the
     * sub-streams' (cameras send mains with more reference frames, and
     * one of them is open where every tile has a sub-stream's); 0: as
     * dec.pics. */
    unsigned main_pics;
    /* The reference frames dec.pics counts, where a decoder's pictures
     * follow its stream's own (the rest of dec.pics are the decoder's):
     * what the connected cameras need is worked out from their streams
     * (nvr_cams_extra_kb); 0: not told apart. */
    unsigned dec_refs;
    /* One channel analysed (its decoder of its own: a bitstream block and
     * the pictures detection holds), by the sub-stream's size. */
    const hal_mem_point_t *det_chan;
    int      n_det_chan;
    /* The plates' keyframe decoder: one picture and a bitstream block, by
     * the main stream's size (the mode's largest). */
    const hal_mem_point_t *key;
    int      n_key;
    /* Main streams decoded at once beside the grid, at the mode's largest
     * size: a full-screen tile and a playback. */
    int      main_decoders;
    /* Eighths more than the decoders take that the platform lays out for
     * them (sub-streams larger than costed): counted as theirs. */
    unsigned dec_spare_8ths;
    /* Only the tiles on screen are decoded (hal_caps_t.dec_shown_only):
     * the grid's decoders and the main streams' are not open together,
     * the larger of the two is what the live view needs. */
    int      shown_only;
    /* ... and a stream refused for want of memory is shown from its
     * sub-stream until the hidden ones have freed theirs, so a main
     * stream needs no room beside the whole grid: a row needs the larger
     * of the two, and the split (nvr_split) asks for a main stream beside
     * this many sub-streams as well (a split with a large tile) as far as
     * Linux can spare it. 0: one main stream beside the grid, always. */
    int      side_subs;
    /* Decoders open at once (0: no limit, as many as memory takes): a live
     * view whose split of every channel needs more does not fit. -1: no
     * decoder at all (the tiles show no picture: nothing decoded). */
    int      max_decoders;
    /* The decoder engine, where measured (0: not counted): its time a
     * picture, dec_pic_us and dec_mpx_us a megapixel (the slower codec's:
     * H.264 on Novatek), the share of its second it keeps up at
     * (dec_busy_pct); and the decoder sessions its driver takes, the
     * tiles', the main streams' and detection's together (dec_slots;
     * the platform reads it where the driver says). A row past one does
     * not fit, with why; past warn_pct of one (0: 80) it says so. */
    unsigned dec_pic_us, dec_mpx_us, dec_busy_pct;
    int      dec_slots;
    unsigned warn_pct;
    /* The decoders run only for the tiles on screen (hal_caps_t's
     * dec_shown_only) though their memory is laid out for all: the grid
     * and a full-screen main stream do not decode at once. */
    int      rate_shown_only;
    /* The display's scaler takes each tile again at its tick (tile_hz,
     * HAL_TICK_HZ) whatever its camera sends (0: only new pictures); the
     * pictures decoded and scaler jobs a second the pipeline keeps up with
     * (pipe_jobs_s), and its input megapixels a second (scl_mpx_s); 0:
     * not counted. */
    unsigned tile_hz, pipe_jobs_s, scl_mpx_s;
    /* Where the figures come from: 1 measured on a board, 0 estimated from
     * the SDK's sizing rules (the page says so). */
    int      measured;
    unsigned max_w, max_h;              /* the decoder's largest picture */
    /* The largest picture chosen where the user chose none (0 x 0: the
     * decoder's largest): larger ones are offered, not the default. */
    unsigned def_w, def_h;
    /* The analytics' memory beside their networks: detection's (its scaled
     * picture, the motion map), the plates' (a vehicle's picture), the face
     * stage's (crops, its list), face search's (the aligned face). */
    unsigned det_kb, plate_kb, face_kb, embed_kb;
    /* The networks' arenas where their files are not there to read (an
     * .nvtm's header says its own: models_nvtm_arena), KiB; and a look's
     * engine time until measured (hal_det_caps_t's look_us), us. */
    unsigned det_arena_kb, plate_arena_kb, face_arena_kb, embed_arena_kb;
    unsigned det_us, plate_us, face_us, embed_us;
    unsigned npu_us;                    /* engine time a second */
    /* The board has the engine (hal_det_caps' kinds possible). Without
     * one the table is the channels and the decoders' memory alone. */
    int      analytics;
} hal_mem_budget_t;

/* The board's, or NULL where the decoders' memory is not known to the
 * Mode (the NVR's table is then its channels only). */
const hal_mem_budget_t *hal_mem_budget(void);

#endif /* HAL_MODE_H */
