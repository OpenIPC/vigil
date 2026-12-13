/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe_plan.h — a recorder mode's analog part on a board's decoder chips:
 * which input format a resolution class means, the picture each port
 * makes of it, and how many inputs a port carries. SoC-neutral: the SoC
 * says how fast a port may run and how many it captures; the platform
 * wires the ports to its capture unit (docs/afe.md, "Wiring it into
 * hi3520dv200").
 *
 * A class is the format's short name (afe_fmt_info()->name), the Mode's
 * columns: "D1", "960H", "720P", "1080P", ..., and the half-width
 * pictures "720N" and "1080N", which are AHD 720P and 1080P inputs on an
 * X-format port. The frame rate and the colour system are not part of a
 * class: PAL / 25 fps unless asked for NTSC / 30 (`rate30`); the signal
 * (AHD, TVI, CVI) is the one asked for where the chip takes it, AHD
 * otherwise. */
#ifndef VIGIL_AFE_PLAN_H
#define VIGIL_AFE_PLAN_H

#include "afe.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AFE_PLAN_PORTS (AFE_MAX_CHIPS * AFE_MAX_PORTS)

typedef struct {
    afe_fmt_t in;               /* every input's format */
    afe_fmt_t pic;              /* the picture a port makes of each: `in`, or its half width */
    int       half;             /* X-format ports */
    int       mux;              /* inputs a port carries: 1, 2 or 4 */
    int       inputs;           /* inputs in use: the board's first, chip after chip */
    unsigned  rate_khz;         /* each port's byte rate */
    int       dual_edge;        /* sampled on both clock edges (rate_khz is twice the clock) */
    unsigned  slot_khz;         /* half-width ports of slots (afe_port_cfg_t), 0: plain */
    /* The ports' clock delay step (afe_port_cfg_t.delay) when delay_set,
     * else the chip's default: the board's wiring decides it, measured. */
    int       delay_set, delay;
    int       split_edges;      /* afe_port_cfg_t.split_edges for its ports */
    int       nport;            /* ports in use, in the order the capture unit takes them */
    struct {
        uint8_t chip, port;     /* devs[chip]'s port (0-based; its dev->wired[group]) */
        uint8_t group;          /* the chip's inputs group*mux .. group*mux+mux-1 on it */
        int8_t  in[4];          /* the board's inputs in its slots (0-based; -1 none) */
    } port[AFE_PLAN_PORTS];
} afe_plan_t;

/* The input format of class `name` that the chip takes: `rate30` NTSC /
 * 30 fps, else PAL / 25; `signal` AFE_SIG_AHD, _TVI or _CVI (AFE_SIG_NONE
 * or one it does not take for that class: AHD, then TVI, then CVI). The
 * half-width classes need X-format ports (caps->half_width); *half (may
 * be NULL) is set for them. AFE_FMT_NONE when the chip has nothing. */
afe_fmt_t afe_fmt_for(const afe_caps_t *caps, const char *name, int rate30, int signal, int *half);
/* afe_fmt_for at a reduced rate, below 25 fps: the family's half rate
 * where the class has it (AHD 1080P12.5 for PAL, 1080P15 for NTSC), else
 * the class's one reduced format (3M18, 4M15, 5M12.5, and their half
 * widths "3M-N", "4M-N", "5M-N"). What a Mode of the class runs at where
 * the real-time format fits no port: the stock firmwares' "1080P" on a
 * DVR whose slots are 720P's, and their N classes over 2M. */
afe_fmt_t afe_fmt_for_reduced(const afe_caps_t *caps, const char *name, int rate30, int signal, int *half);

/* The plan for `inputs` of the board's inputs (the chips `devs[0..n)` in
 * order) at class `name`: the fewest inputs a port that carries them on
 * at most `max_ports` ports (the SoC's capture devices; 0: no limit),
 * each port at most `max_khz` (0: no limit; one clock edge). 0, or
 * AFE_EUNSUP (a chip does not take the class), AFE_ECOMBO (no
 * multiplexing fits the limits), AFE_EINVAL. */
int afe_plan(const afe_dev_t *devs, int n, const char *name, int inputs, int rate30, int signal, unsigned max_khz,
             int max_ports, afe_plan_t *p);
/* afe_plan, and a port faster than `max_khz` may run up to `max_khz_dual`
 * sampled on both edges where the chip has such a mode (the Hi3521A
 * SDK's SAMPLE_VI_MODE_8_1080P: two 1080P a port, VI_CLK_EDGE_DOUBLE).
 * A chip's ports are its dev->wired ones when it has them. */
int afe_plan_ex(const afe_dev_t *devs, int n, const char *name, int inputs, int rate30, int signal,
                unsigned max_khz, unsigned max_khz_dual, int max_ports, afe_plan_t *p);
/* afe_plan_ex, and where the class's real-time format has no plan (none,
 * or no multiplexing fits), its reduced-rate one (afe_fmt_for_reduced):
 * the plan's `in` then runs below 25 fps, which the Mode shows
 * (hal_mode_budget_t.analog_fps). On a chip that halves slot by slot a
 * full-width one gets a port of slots too (`half` set, `pic` whole): AHD
 * 1080P12.5 whole in its 74.25 MHz slot, a 1080P25 camera beside it
 * halved. Every input stays in: a DVR's Mode never drops inputs for its
 * class, it runs them slower. */
int afe_plan_reduced(const afe_dev_t *devs, int n, const char *name, int inputs, int rate30, int signal,
                     unsigned max_khz, unsigned max_khz_dual, int max_ports, afe_plan_t *p);

/* Per input on a plan of slots (afe_plan_t.slot_khz, a chip with
 * caps->mixed_slots): the format input `in` of chip `d` (its ports set up
 * for the plan) is set to for a camera sending `seen` (AFE_FMT_NONE:
 * none seen), of kind `want` (AFE_SIG_*; AFE_SIG_NONE: the kind `seen`
 * is, else the one the input has). In order, the first its port carries
 * (it fills its slot whole or halved) with a picture of at most `max_px`
 * pixels, 16-aligned as the capture's buffers (0: any): the camera's own
 * format, its oversampled form (afe_fmt_wide: CVBS beside 1080N), the
 * plan's class `cls` (full width: "1080P" for 1080N) in that kind at
 * `rate30`, then the kind's other formats at that rate, largest first.
 * The vendor's 4MUX_MIX: 1080P halved, 720P whole, CVBS four times over
 * and halved, in one port. AFE_FMT_NONE: none, or not a port of slots. */
afe_fmt_t afe_fit(const afe_dev_t *d, int in, afe_fmt_t seen, int want, const char *cls, int rate30,
                  unsigned max_px);
/* On a plan of slots: the rate input `in`'s AHD camera should be asked
 * for over the coax (afe_coax_rate), it sending `seen` and set to `f`
 * (afe_fit's): its other rate (afe_fmt_rate_twin) where its slot carries
 * that with more pixels than `f` makes of `seen` (a 1080P25 camera, which
 * a 74.25 MHz slot halves, is whole there at 12.5 fps; a 1080P12.5 one
 * in a 1080N Mode, whose pictures are half as wide, back at 25), *nrt the
 * direction (1: reduced). AFE_FMT_NONE: as it is. */
afe_fmt_t afe_fit_rate(const afe_dev_t *d, int in, afe_fmt_t seen, afe_fmt_t f, unsigned max_px, int *nrt);

/* Sets the chips, initialised (afe_init), up for the plan: every input
 * of every chip at its format (the unused ones idle at it), and the
 * plan's ports as afe_setup would set them. 0, or the first error with
 * the chip in *failed. */
int afe_plan_apply(afe_dev_t *devs, int n, const afe_plan_t *p, int *failed);

/* From what the inputs report (afe_detect, one per input; AFE_FMT_NONE
 * where nothing is detected), the frame-rate family and the signal most
 * of those of class `name` (or of its full-width class) are in: *rate30
 * and *signal are left alone when none is. Returns how many matched. */
int afe_plan_vote(const afe_fmt_t *seen, int n, const char *name, int *rate30, int *signal);

/* What the inputs a plan of `inputs` uses report (afe_detect), in the
 * plan's order (chip by chip, as afe_plan places them), into seen[]: the
 * unused inputs have no say in the vote, so a camera left on one cannot
 * pick the active inputs' frame rate or signal. Returns how many. */
int afe_plan_seen(afe_dev_t *devs, int n, int inputs, afe_fmt_t *seen);

#ifdef __cplusplus
}
#endif

#endif /* VIGIL_AFE_PLAN_H */
