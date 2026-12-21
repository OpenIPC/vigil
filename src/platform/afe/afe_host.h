/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe_host.h — a DVR board's analog decoder chips through vigil's
 * analog front end (src/platform/afe, docs/afe.md), for a platform's
 * capture pipeline: the chips found once, set up for a mode's plan, their
 * inputs' signal and format read by a thread, the cameras' coax controls
 * and the picture adjustments (hal_analog.h), all under one lock so that
 * one thread at a time selects the chips' register banks.
 *
 * SoC-neutral: the platform names the bus (/dev/i2c-N, or HiSilicon's
 * /dev/gpioi2c) and the limits of its capture unit. Used by hi3521a,
 * hi3521dv100 and Novatek's NA51068 (nvt_cap.c); the same steps are in
 * hi3520dv200's hi_video_pipe.c. */
#ifndef AFE_HOST_H
#define AFE_HOST_H

#include "afe_plan.h"
#include "hal_analog.h"
#include "hal_capture.h"

#define AFE_HOST_IN_MAX 16                    /* inputs counted over every chip */

/* The chips on `bus` (a Linux i2c-dev path; NULL: /dev/gpioi2c), found
 * once, `soc` naming the log's lines: their number (0: none, an NVR).
 * When /dev/gpioi2c cannot be opened or answers with no chip, `fallback`
 * (an i2c-dev path; may be NULL) is probed instead: a driver loaded for
 * the wrong board does not hide the decoders on the controller's bus.
 * `hisi`: the i2c-dev is HiSilicon's i2c-hisilicon controller
 * (afe_i2c_open_hisi).
 * `wire` (may be NULL) then says which of each chip's ports the board
 * sends to VI (afe_dev_t.wired). */
int afe_host_probe(const char *soc, const char *bus, const char *fallback, int hisi,
                 void (*wire)(afe_dev_t *devs, int n));
const afe_dev_t *afe_host_chips(int *n);

/* The plan for `inputs` at class `cls` on at most `max_ports` ports of
 * `max_khz` each (up to `max_khz_dual` on both edges, 0: never), at PAL /
 * 25 fps (what the pools are sized for), from the chips' capabilities
 * alone. 0, or -1. */
int afe_host_plan(const char *cls, int inputs, unsigned max_khz, unsigned max_khz_dual, int max_ports, afe_plan_t *p);

/* Every chip initialised, the inputs' cameras asked their frame rate and
 * signal (a camera at 30 fps, or TVI, picks that variant of the class),
 * then the plan made and set up. 0, or -1. */
int afe_host_bringup(const char *cls, int inputs, unsigned max_khz, unsigned max_khz_dual, int max_ports,
                   afe_plan_t *p);

/* The board's clock delay step for the chips' ports (0..15; -1, the
 * default: each chip profile's own), as measured on the board where the
 * profile's sampling point misses its capture; VIGIL_AFE_DELAY still
 * overrides it. Before afe_host_bringup. */
void afe_host_port_delay(int step);

/* The board takes each edge of a dual-edge 4-mux port on a VI of its own
 * (afe_port_cfg_t.split_edges). Before afe_host_bringup. */
void afe_host_split_edges(int on);

/* Plans (afe_host_plan, afe_host_bringup) at a class's reduced rate
 * where its real-time one has none (afe_plan_reduced): the platform's
 * Mode shows that rate (hal_mode_budget_t.analog_fps). Before either. */
void afe_host_reduced(int on);

/* The signal thread (video loss once a second, the format every few
 * seconds) on, and off with the inputs forgotten. */
void afe_host_signal_start(void);
void afe_host_signal_stop(void);
/* What the chip says of input `in` (hal_cap_status). */
void afe_host_status(int in, hal_cap_status_t *st);

/* The chips' audio set up for the board's line out (afe_audio_out),
 * kept through later bring-ups: the chips set up, 0 none (no chip, or
 * none vigil has the audio of). */
int afe_host_audio_out(void);

/* hal_analog.h through the chips. */
unsigned afe_host_analog_caps(int in);
unsigned afe_host_coax_cmds(int in);
int afe_host_coax_protocol(int in, const char *proto, char *now, unsigned cap);
int afe_host_coax_send(int in, int cmd);
int afe_host_pic_set(int in, int which, int value);

/* hal_analog.h's signal kinds through the chips: in the plan's class,
 * each input AHD, TVI, CVI or CVBS where the chip has that class in it;
 * on auto the kind the chip detects, followed. */
unsigned afe_host_signal_caps(int in);
int afe_host_signal_now(int in);
int afe_host_signal_set(int in, int sig);
/* An input's picture as its chip sends it: what the capture keeps (w x h),
 * its line on the port (`samples`, of which the capture keeps one in
 * `dup`: CVBS sampled four times over and halved on a 1080N slot is 1920
 * samples, 2 to 1, for a 960-wide picture), its rate and scan. */
typedef struct {
    unsigned w, h;
    unsigned samples, dup;
    unsigned fps_num, fps_den;
    int      interlaced;
    char     label[24];             /* the format: "CVBS PAL 960H" */
} afe_host_pic_t;

/* The capture told of an input's picture when its format changes (the
 * camera's own size: 960x1080 for 1080P in a 1080N Mode, 1280x720 for
 * 720P beside it), from the signal thread (under afe_host's lock: it must
 * not wait for a lock held around afe_host's calls) or a set; NULL none.
 * It returns -1 when the capture cannot take it: the input's chip is put
 * back. */
void afe_host_on_input(int (*cb)(int in, const afe_host_pic_t *pic));
/* Input `in`'s picture now: 0, or -1 (not in the plan). */
int afe_host_input_pic(int in, afe_host_pic_t *pic);
/* The capture takes each input at its own picture, any kind (CVBS, AHD,
 * TVI, CVI) on any input: on a plan of slots (a chip with mixed_slots),
 * each input is set to its camera's format or the kind asked for, at the
 * largest picture its slot carries and at most the plan's in pixels
 * (afe_fit), and the capture is told (afe_host_on_input). Elsewhere, and
 * without it, an input takes the plan's class. Before afe_host_bringup. */
void afe_host_mixed(int on);
/* The largest picture the capture takes from an input (0: any): a camera
 * whose own picture is larger gets the Mode's format. */
void afe_host_max(unsigned w, unsigned h);
/* Input `in`'s picture now: 0, or -1 (not in the plan). */
int afe_host_input_size(int in, unsigned *w, unsigned *h);

#endif /* AFE_HOST_H */
