/* SPDX-License-Identifier: GPL-3.0-or-later */
/* analog.h — an analog input's camera controls up the coax (UTC) and its
 * picture in the decoder chip, through the platform (hal_analog.h).
 *
 * The chip takes a quarter of a second for a coax command, under the lock
 * the platform shares with its signal polling, so neither the UI's thread
 * nor the API's calls it: they queue here and one worker thread runs the
 * queue in order. The picture and the protocol are not queued but kept
 * as what the chip should have (a slider dragged sends many: the chip
 * gets the last of each; a boot asks for every input's at once), given
 * by the worker before its next command. What came of the last command is
 * kept per channel for the API and the panel. The platform's calls come
 * in through analog_ops_t (main.c gives hal_analog.h's), so the core's
 * tests run it on a fake. */
#ifndef VIGIL_ANALOG_H
#define VIGIL_ANALOG_H

#include <stddef.h>
#include <stdint.h>

#include "hal_analog.h"

#define ANALOG_INPUTS 16
#define ANALOG_QUEUE  16

typedef struct {
    unsigned (*caps)(int in);
    unsigned (*cmds)(int in);
    int (*protocol)(int in, const char *proto, char *now, unsigned cap);
    int (*send)(int in, int cmd);
    int (*pic_set)(int in, int which, int value);
    /* hal_analog.h's signal kinds (NULL: none). */
    unsigned (*sig_caps)(int in);
    int (*sig_now)(int in);
    int (*sig_set)(int in, int sig);
} analog_ops_t;

/* The worker started with the platform's calls (copied). 0, or -1. */
int  analog_start(const analog_ops_t *ops);
void analog_stop(void);

/* HAL_ANALOG_* of input `in`; the commands it takes now (HAL_COAX_*). 0
 * before analog_start. Never wait. */
unsigned analog_caps(int in);
unsigned analog_cmds(int in);

/* "stop", "menu", "menu_close", "up", "down", "left", "right", "enter",
 * "zoom_tele", "zoom_wide", "focus_near", "focus_far", "iris_open",
 * "iris_close", "preset1".."preset3"; and back (-1: unknown). */
const char *analog_cmd_name(int cmd);
int analog_cmd_by_name(const char *name);
/* "brightness", "contrast", "saturation", "hue", "sharpness", "u_gain",
 * "v_gain"; and back. */
const char *analog_pic_name(int which);
int analog_pic_by_name(const char *name);
/* The protocols' names ("auto", "pelco", "acp16", "acp8", "tvi", "cvi"):
 * 1 when `name` is one. */
int analog_proto_known(const char *name);

enum { ANALOG_OK = 0, ANALOG_EUNSUP = -1, ANALOG_EOFF = -2, ANALOG_EBUSY = -3, ANALOG_EINVAL = -4 };
const char *analog_rc_text(int rc);

/* Channel `ch`'s (0-based) camera on input `in`: command `cmd` queued.
 * ANALOG_OK, or EUNSUP (the input does not take it now), EOFF (not
 * started), EBUSY (the queue is full), EINVAL. */
int analog_coax_send(int ch, int in, int cmd);
/* Input `in`'s coax protocol ("auto"...), to be given. OK, EOFF or
 * EINVAL; never EBUSY. */
int analog_coax_protocol(int in, const char *proto);
/* The signal kinds (HAL_SIG_*): "auto", "cvbs", "ahd", "tvi", "cvi"; and
 * back (-1: unknown). */
const char *analog_signal_name(int sig);
int analog_signal_by_name(const char *name);
/* The kinds input `in` can be set to now (bit per HAL_SIG_*), the one in
 * force (HAL_SIG_AUTO: none). 0 before analog_start. Never wait. */
unsigned analog_signal_caps(int in);
int analog_signal_now(int in);
/* Input `in`'s kind (HAL_SIG_*), to be given (the chip set up again for
 * it). OK, EOFF or EINVAL; never EBUSY. */
int analog_signal_set(int in, int sig);
/* A decoder chip's detected format (hal_cap_status_t.format: "AHD
 * 1080P25", "CVBS PAL 960H", "TVI 5M12.5") for people: its picture class
 * as the Mode's table names it, then its signal kind as the tile's plate
 * does, "1080P (AHD)", "960H (CVBS)", "5MP (TVI)"; the rate and the
 * colour system left out. A format of no known kind is given as it is;
 * "" for "". `out` is always terminated. */
void analog_format_label(const char *format, char *out, size_t cap);
/* Input `in`'s picture adjustment, to be given (only the last of each
 * counts). OK, EOFF or EINVAL; never EBUSY. */
int analog_pic_set(int in, int which, int value);

/* What came of channel `ch`'s last command. */
enum { ANALOG_LAST_NONE, ANALOG_LAST_QUEUED, ANALOG_LAST_SENT, ANALOG_LAST_REFUSED, ANALOG_LAST_FAILED };
typedef struct {
    unsigned seq;                   /* moves with every command asked for */
    int      cmd;                   /* HAL_COAX_*, -1 none yet */
    int      state;                 /* ANALOG_LAST_* */
    int64_t  when_ms;               /* CLOCK_REALTIME ms it was sent (or refused) */
    char     protocol[8];           /* the one in force on its input then, "" none */
} analog_last_t;
void analog_last(int ch, analog_last_t *out);
const char *analog_last_state(int state);   /* "none", "queued", "sent", "refused", "failed" */

/* For the tests: until the queue is empty and the worker idle, at most
 * `timeout_ms`. 0, or -1 on the timeout. */
int analog_wait_idle(int timeout_ms);

#endif /* VIGIL_ANALOG_H */
