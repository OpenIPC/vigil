/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hal.h — what a platform provides, and how the core asks for it.
 *
 * One platform is linked into vigild (CMake VIGIL_PLATFORM). It implements
 * the functions declared in the hal_*.h headers; what it cannot do it
 * reports through hal_caps() and stubs out. The core and the UI never
 * include a vendor header and never #ifdef on the platform.
 */
#ifndef HAL_H
#define HAL_H

#include "hal_mode.h"
#include "vg_types.h"

typedef struct {
    const char *name;           /* "hi3536dv100", "rockchip", "generic", ... */
    int      display;           /* HDMI/VO output with a UI layer */
    int      decoder;           /* can decode network streams into tiles */
    unsigned dec_max_w, dec_max_h;
    int      max_channels;      /* tiles / decoder channels */
    int      capture;           /* local video inputs (capture:N sources) */
    int      fixed_tiles;       /* the platform places the tiles itself, in the
                                 * quad view: hal_display_set_tile cannot move
                                 * them (no other layouts, no full screen) */
    int      dec_shown_only;    /* decoders (memory, channel numbers) do not
                                 * stretch to every channel at once: the core
                                 * decodes only the channels with a tile on
                                 * screen, and frees a channel's decoder when
                                 * its tile goes (recording carries on) */
    /* The output's adjustments (Display -> Output); 0: the call is a
     * no-op returning -1, and the UI hides the control. */
    int      margins;           /* hal_display_set_margins */
    int      picture;           /* hal_display_set_picture */
    int      tv_out;            /* hal_display_set_tv: a TV (CVBS) output showing the screen */
    int      ui_depth;          /* the UI plane's bits a pixel in force where the board
                                 * offers 16 or 32 (hal_display_set_ui_depth,
                                 * display.ui_format); 0: no choice, the control hidden */
    int      zoom;              /* hal_display_set_zoom crops the picture; 0: a no-op,
                                 * and the UI offers no digital zoom */
    int      audio_out;         /* hal_audio_set_volume reaches the HDMI sound */
    int      audio_in;          /* the board has an audio input (hal_audio_in_open)
                                 * someone may talk to a camera through */
    unsigned max_in_kbps;       /* the chip's rated incoming bandwidth for
                                 * network cameras (every stream, main and
                                 * sub), kbit/s, as its datasheet or product
                                 * brief gives it; 0: not known */
    /* What it runs at once, for the recorder's Mode (hal_mode.h); NULL:
     * an NVR of max_channels channels (chmode_budget). */
    const hal_mode_budget_t *mode;
    int      dec_still;         /* hal_dec_still decodes a keyframe on the side
                                 * (a snapshot at the main stream's size) */
    int      video_grab;        /* hal_display_grab reads the video layer back:
                                 * the Console's pictures show the cameras under
                                 * the UI; 0: the menus over black (it says so) */
} hal_caps_t;

/* Bring up the media system and the display: a w x h screen (the UI's
 * and the tiles' coordinates), sent out at `out` (NULL: w x h at 60 Hz;
 * all zero: the monitor's own mode, hal_display_preferred, and w x h at
 * 60 Hz without one) where the platform can (hal_display_modes);
 * otherwise at its own mode.
 * Returns 0 or -1. */
int  hal_init(unsigned w, unsigned h, const vg_mode_t *out);
const hal_caps_t *hal_caps(void);
void hal_shutdown(void);
/* The next hal_shutdown leaves the output on, showing the UI layer's last
 * picture (vigild is ending for a firmware upgrade, and the screen says
 * "do not power off" until the board reboots); the decoders still close.
 * Where the output goes with the process (a DRM master's planes), the
 * screen goes dark all the same. */
void hal_keep_screen(void);

/* The board's own buzzer (the alarm rules' buzzer action), on (1) or off
 * (0): 0, or -1 where the platform knows of none (the default
 * alarm_actions.buzzer_gpio -1 then sounds nothing; a GPIO set there is
 * driven through sysfs instead of this). Any thread; quick. */
int hal_buzzer(int on);

/* The SoC's temperature, whole degrees C, from a sensor the kernel does not
 * show (sys_temp_read looks at the kernel's first); HAL_TEMP_NONE where
 * there is none or it is not known how to read it. Every 2 s, from the
 * status sampler's thread. */
#define HAL_TEMP_NONE (-1000)
int hal_soc_temp(void);

/* The board's own alarm outputs (relays: the alarm rules' alarm_out
 * action): how many (0 where the platform knows of none: then
 * alarm_actions.out_gpios drives GPIOs through sysfs instead), and output
 * `n` (0-based) on or off: 0, or -1. Any thread; quick. */
int hal_alarm_outs(void);
int hal_alarm_out(int n, int on);

#endif /* HAL_H */
