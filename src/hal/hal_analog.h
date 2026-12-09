/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hal_analog.h — what a DVR board's decoder chip does for an analog input
 * besides capturing it: the camera's own controls sent up the coax (UTC:
 * its OSD menu, its lens and head) and the picture's adjustments in the
 * decoder (brightness, contrast...). Inputs are capture inputs (0-based,
 * as hal_capture.h's). The calls may wait for the chip (a coax command
 * takes the chip a quarter of a second): the core calls them from its own
 * worker (analog.c), never from the UI's thread or the API's. */
#ifndef HAL_ANALOG_H
#define HAL_ANALOG_H

/* What the platform can do for input `in` at all (whatever format a
 * camera sends): HAL_ANALOG_* bits, 0 for none (an NVR, another chip). */
enum { HAL_ANALOG_COAX = 1u << 0, HAL_ANALOG_PICTURE = 1u << 1 };
unsigned hal_analog_caps(int in);

/* ---- coax ------------------------------------------------------------------- */

/* One camera command (vendor-neutral). */
enum {
    HAL_COAX_STOP = 0,          /* whatever moves stops */
    HAL_COAX_MENU,              /* the camera's OSD menu opens */
    HAL_COAX_MENU_CLOSE,        /* ... closes (where the protocol has it) */
    HAL_COAX_UP, HAL_COAX_DOWN, HAL_COAX_LEFT, HAL_COAX_RIGHT,
    HAL_COAX_ENTER,             /* the menu's item chosen (Set) */
    HAL_COAX_ZOOM_TELE, HAL_COAX_ZOOM_WIDE,
    HAL_COAX_FOCUS_NEAR, HAL_COAX_FOCUS_FAR,
    HAL_COAX_IRIS_OPEN, HAL_COAX_IRIS_CLOSE,
    HAL_COAX_PRESET1, HAL_COAX_PRESET2, HAL_COAX_PRESET3,
    HAL_COAX_CMDS
};

/* The commands (bit per HAL_COAX_*) the input takes now, with the format
 * its camera sends and the protocol in force; 0 none (no signal yet, a
 * format without coax). Never waits: the platform keeps it. */
unsigned hal_coax_cmds(int in);
/* The protocol for the input: "auto" (its format's) or one the platform
 * names ("pelco", "acp16", "acp8", "tvi", "cvi" on the Nextchip chips);
 * NULL only reads it. *now (when not NULL) gets the one in force ("" none
 * set up yet). 0, or -1 (unknown name, not for this format). */
int hal_coax_protocol(int in, const char *proto, char *now, unsigned cap);
/* Send one command. 0; -1 the input or its protocol has no such command;
 * -2 the chip did not take it. */
int hal_coax_send(int in, int cmd);

/* ---- the signal --------------------------------------------------------------
 * The kind of HD-over-coax a camera sends: AHD, HD-CVI, HD-TVI, or plain
 * CVBS. The decoder chip takes each on its own input, set to that kind
 * (one picture size, the Mode's, for all). AUTO: the kind the chip
 * detects on the input, followed when a camera of another kind is
 * plugged in. */
enum { HAL_SIG_AUTO = 0, HAL_SIG_CVBS, HAL_SIG_AHD, HAL_SIG_TVI, HAL_SIG_CVI, HAL_SIGS };

/* The kinds input `in` can be set to in the Mode in force (bit per
 * HAL_SIG_*, never AUTO's), 0: none (no chip, no plan). The kind it is
 * set to now (HAL_SIG_*; AUTO: not set up). Never wait. */
unsigned hal_signal_caps(int in);
int hal_signal_now(int in);
/* The kind for input `in`: AUTO or any kind. One of hal_signal_caps's is
 * set up at once (may wait for the chip); another, or any while the input
 * is not up, is kept for the next set-up whose Mode carries it. 0; -1
 * refused (no such input); -2 kept, but the chip's write failed (worth
 * trying again). */
int hal_signal_set(int in, int sig);

/* ---- the picture ------------------------------------------------------------ */

enum {
    HAL_PIC_BRIGHTNESS = 0, HAL_PIC_CONTRAST, HAL_PIC_SATURATION, HAL_PIC_HUE, HAL_PIC_SHARPNESS,
    HAL_PIC_U_GAIN, HAL_PIC_V_GAIN,
    HAL_PICS
};
#define HAL_PIC_DEFAULT 50

/* Adjustment `which` of input `in`: 0..100, 50 the format's own look. Kept
 * by the platform and written again whenever the chip sets the input up
 * (a format change rewrites its registers). 0, or -1. */
int hal_pic_set(int in, int which, int value);

#endif /* HAL_ANALOG_H */
