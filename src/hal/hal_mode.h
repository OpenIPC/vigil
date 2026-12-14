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
    int      split;                     /* the split is U-Boot's osmem: applying a mode sets it */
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
} hal_run_mode_t;

/* Before hal_init; a platform without analog inputs may ignore it. */
void hal_mode_set(const hal_run_mode_t *m);

#endif /* HAL_MODE_H */
