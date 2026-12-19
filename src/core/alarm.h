/* SPDX-License-Identifier: GPL-3.0-or-later */
/* alarm.h — the alarm rules: what vigild does when a camera reports an
 * event or the recorder itself is in trouble (docs/api.md, Alarms).
 *
 * An alarm is a source (alarm_src_t: each camera event type of
 * cam_events.h, and the system's own: a camera offline, the disk full or
 * failing, recording failed, the network cable out, an address conflict,
 * logins locked out, a share lost, a disk's SMART warning) on a channel
 * (0-based; -1 for the system's), or, for the system's alarms that are
 * one per thing (a share, a disk), on a subject (alarm_report_subject).
 * Whoever
 * sees one reports its start and stop (alarm_report: any thread, never
 * blocks: it is queued); the engine's worker thread matches it with the
 * rules (alarm_rules in the configuration: the first rule for that source
 * and camera, else the first for that source and every camera; looked up
 * in a table built when they are applied), checks
 * the rule's arming week (48 half hours a day, 'A' armed) and its
 * cooldown, and runs the rule's actions:
 *
 *   popup     the camera full screen on the live view for
 *             alarm_actions.popup_secs, then back (the UI polls
 *             alarm_ui_next; not while a menu is open)
 *   toast     a line at the top of the screen (alarm_ui_next)
 *   buzzer    the board's buzzer while the alarm lasts (or is latched),
 *             at most alarm_actions.buzzer_secs, until acknowledged
 *   record    the camera (and record_cameras) records while the alarm
 *             lasts and record_post s after, whatever its Record week
 *             says (rec_sched_alarm; not when its Record Mode is stop)
 *   snapshot  a picture of the camera (ops.snapshot; none in this build
 *             without it)
 *   mail      one mail per burst: alarms that start within a few seconds
 *             go in one mail, and mails go out at most every
 *             alarm_actions.mail_interval s
 *   center    the alarm's start and stop POSTed to the alarm center
 *   ptz       a PTZ camera goes to a preset
 *   telegram  a message through the Telegram bot, each start its own
 *   hook      the start (and the stop, as the webhook says) to a webhook,
 *             or to every one (config hooks[], src/app/hooks.c)
 *   alarm_out the recorder's alarm outputs (relays) on for
 *             alarm_actions.out_secs (0: while the alarm lasts, or is
 *             latched), until acknowledged; an output any alarm holds
 *             stays on
 *   camera_out the camera's own alarm outputs the same way, over its
 *             protocol (cam_io.h)
 *   ftp       the alarm's snapshot and, once it ended, its clip to
 *             alarm_actions.ftp_share (as alarm_actions.ftp_what says)
 *   tour      the rule's cameras full screen on the live view in turn,
 *             alarm_actions.tour_secs each (alarm_ui_next)
 *
 * The actions themselves are the app's (alarm_ops_t: mail and the alarm
 * center through src/sys, the buzzer through the HAL, PTZ through ptz.h);
 * each must return at once (queue its work). A rule with `latch` keeps its
 * alarm listed after it ends until somebody acknowledges it
 * (alarm_ack); acknowledging also silences the buzzer. Everything that
 * happens is kept in a short history (alarm_next), which the API's
 * WebSocket and the Alarm page read.
 */
#ifndef ALARM_H
#define ALARM_H

#include <stdint.h>
#include <time.h>

#include "config.h"

typedef enum {
    /* 0..CH_EV_TYPES-1: the camera's events, 1 << src their CH_EV_* bit (channel.h) */
    ALARM_SRC_MOTION = 0, ALARM_SRC_HUMAN, ALARM_SRC_FACE, ALARM_SRC_VEHICLE, ALARM_SRC_LINE, ALARM_SRC_INTRUSION, ALARM_SRC_VIDEO_LOSS,
    ALARM_SRC_TAMPER, ALARM_SRC_ALARM_IN, ALARM_SRC_OTHER, ALARM_SRC_ANIMAL, ALARM_SRC_LOITER,
    ALARM_SRC_CAMERA_OFFLINE,      /* a camera's stream cannot be had for ALARM_OFFLINE_SECS */
    ALARM_SRC_DISK_FULL,                /* recording stopped for want of room (record.on_full: stop) */
    ALARM_SRC_DISK_ERROR,               /* the recording disk read-only or failing, or SMART says failing */
    ALARM_SRC_NO_DISK,                  /* recording is set up and waits for its disk */
    ALARM_SRC_REC_FAILED,               /* a camera's recording failed to write */
    ALARM_SRC_NET_DOWN,                 /* the Ethernet cable is unplugged (no carrier) */
    ALARM_SRC_IP_CONFLICT,              /* another device answers for this recorder's address */
    ALARM_SRC_LOGIN_LOCKOUT,            /* logins from an address locked out after wrong passwords */
    ALARM_SRC_PLATE,                    /* a camera read a licence plate of alarm_actions.plates (a moment) */
    ALARM_SRC_RAID,                     /* a RAID array degraded, rebuilding, failed or not running */
    /* Appended: the sources' numbers are in the history and the API. */
    ALARM_SRC_NAS_LOST,                 /* a share recorded onto is not mounted, or its server does not answer */
    ALARM_SRC_DISK_WARN,                /* SMART's verdict on a disk is Warning (pre-failure signs) */
    /* The recorder's own detection of a camera (recdet.h, Events > Recorder
     * events): rules of their own, apart from the camera's human, vehicle,
     * animal; the events themselves are the camera's (cam_events.h). */
    ALARM_SRC_REC_HUMAN, ALARM_SRC_REC_VEHICLE, ALARM_SRC_REC_ANIMAL,
    ALARM_SRC_REC_PLATE,                /* any plate the recorder read (a moment) */
    ALARM_SRC_REC_FACE,                 /* a face on a person the recorder found (recdet.h) */
    ALARM_SRC_REC_LOITER,               /* a person or vehicle the recorder saw stay in an area (loiter.h) */
    ALARM_SRC_PLATE_READ,               /* any plate a camera read, listed or not (a moment) */
    ALARM_SRC_REC_SLOW,                 /* a recording target's disk does not keep up: pictures dropped */
    ALARM_SRC_N
} alarm_src_t;

/* The sources' keys ("motion", ..., "login_lockout"), NULL-terminated:
 * alarm_rules[].source. */
extern const char *const alarm_src_keys[ALARM_SRC_N + 1];
const char *alarm_src_name(int src);            /* "motion"; NULL past the last */
int         alarm_src_bit(const char *name);    /* -1 if none */
const char *alarm_src_label(int src);           /* "Motion", "Disk full" */
/* A source of a channel (its rules can be per camera); the others are the
 * recorder's own (channel -1). */
int alarm_src_per_camera(int src);

#define ALARM_OFFLINE_SECS 10       /* before a camera that went offline is an alarm */
#define ALARM_PULSE_SECS   10       /* how long a momentary report (ALARM_PULSE) is held */
#define ALARM_MAIL_GATHER  5        /* alarms within this of the first go in one mail */
#define ALARM_HISTORY      128
#define ALARM_ACTIVE_MAX   64       /* alarm_list's most */

/* Who says so: a key is on while any of them does (or a pulse is held). */
typedef enum {
    ALARM_ORIG_CAMERA = 0,          /* cam_events.h: the camera's own report */
    ALARM_ORIG_STATE,               /* the channels' state (offline, no video, recording) */
    ALARM_ORIG_SYSTEM,              /* src/sys: carrier, address conflict, SMART */
    ALARM_ORIG_AUTH,                /* the logins */
    ALARM_ORIG_N
} alarm_orig_t;

enum { ALARM_STOP = 0, ALARM_START = 1, ALARM_PULSE = 2 };

/* The actions a rule asks for (alarm_entry_t.actions, alarm_rec_t). */
enum {
    ALARM_ACT_POPUP = 1u << 0, ALARM_ACT_TOAST = 1u << 1, ALARM_ACT_BUZZER = 1u << 2,
    ALARM_ACT_RECORD = 1u << 3, ALARM_ACT_SNAPSHOT = 1u << 4, ALARM_ACT_MAIL = 1u << 5,
    ALARM_ACT_CENTER = 1u << 6, ALARM_ACT_PTZ = 1u << 7, ALARM_ACT_TELEGRAM = 1u << 8,
    ALARM_ACT_HOOK = 1u << 9, ALARM_ACT_OUT = 1u << 10, ALARM_ACT_CAM_OUT = 1u << 11, ALARM_ACT_FTP = 1u << 12,
    ALARM_ACT_TOUR = 1u << 13,
    ALARM_N_ACTS = 14
};
const char *alarm_act_name(int bit);            /* "popup", ...; NULL past the last */

/* An alarm's start or stop for a webhook (alarm_ops_t.hook). */
typedef struct {
    unsigned id;
    int      src;                   /* alarm_src_t */
    int      ch;                    /* 0-based; -1 the recorder's own */
    int      stop;
    time_t   time;
    char     detail[96];
} alarm_hook_ev_t;

/* The app's side of the actions; NULL members: that action is not in
 * this build. Called on the engine's worker thread; each returns at once. */
typedef struct {
    void (*buzzer)(void *user, int on);
    /* channel `ch` (0-based) records until `until` (rec_sched_alarm) */
    void (*record)(void *user, int ch, time_t until);
    void (*snapshot)(void *user, int ch, const char *kind);
    /* `to`: "" for smtp.to */
    void (*mail)(void *user, const char *to, const char *subject, const char *body);
    /* the alarm as JSON, to the alarm center */
    void (*post)(void *user, const char *json);
    void (*ptz_goto)(void *user, int ch, const char *preset);
    /* the alarm's line ("CAM2 Gate: Motion") started at `t` on channel
     * `ch` (-1: the recorder's own), to the Telegram bot */
    void (*telegram)(void *user, int ch, time_t t, const char *text);
    /* to webhook `hook` (hooks[].name; "all": every one) */
    void (*hook)(void *user, const char *hook, const alarm_hook_ev_t *ev);
    /* the recorder's alarm output `n` (0-based), on or off */
    void (*alarm_out)(void *user, int n, int on);
    /* channel `ch`'s camera's alarm output `n` (0-based), on or off */
    void (*camera_out)(void *user, int ch, int n, int on);
    /* a snapshot of channel `ch` for source `kind`, to FTP share `share` */
    void (*ftp_snapshot)(void *user, int ch, const char *kind, const char *share);
    /* channel `ch`'s recording from `from` (wall clock) to `until`, a clip
     * to FTP share `share` (alarm_actions.ftp_share): told again as `until`
     * moves on while the alarm lasts, and once more as it ends */
    void (*ftp_clip)(void *user, int ch, time_t from, time_t until, const char *share);
    void *user;
} alarm_ops_t;

/* ---- the engine ----------------------------------------------------------------- */

/* Source `src` on channel `ch` (0-based; -1: the system's) began
 * (ALARM_START), ended (ALARM_STOP) or happened (ALARM_PULSE, held
 * ALARM_PULSE_SECS) as origin `orig` says. `detail` may be NULL. Any
 * thread, never blocks: dropped (and counted) when the queue is full. */
void alarm_report(int src, int ch, alarm_orig_t orig, int what, const char *detail);
void alarm_report_at(int src, int ch, alarm_orig_t orig, int what, const char *detail, time_t now);

/* The same for a system source with one alarm per thing: `subject` (a
 * share's name, a disk's: "office", "sda"; at most ALARM_SUBJECT_MAX
 * - 1 characters) is the alarm's own, so that a second share lost is an
 * alarm of its own, with its own actions and its own stop. The detail
 * names the subject too: alarm_entry_t has no field for it. At most
 * ALARM_SUBJECTS at once per source; more are dropped (logged). */
#define ALARM_SUBJECT_MAX 24
#define ALARM_SUBJECTS    16
void alarm_report_subject(int src, const char *subject, alarm_orig_t orig, int what, const char *detail);
void alarm_report_subject_at(int src, const char *subject, alarm_orig_t orig, int what, const char *detail,
                             time_t now);

/* The rules and settings in force (the main thread, when the
 * configuration changes). */
void alarm_apply(const vigil_config_t *c);
void alarm_set_ops(const alarm_ops_t *ops);

/* Everything queued handled and the clock's work done at `now`: pulses
 * running out, the buzzer's time, recording kept on, the mail gathered.
 * The worker calls it twice a second and when woken; tests call it
 * themselves (without alarm_start). */
void alarm_process(time_t now);

/* The worker, subscribed to cam_events.h, watching the channels' state.
 * 0, or -1. */
int  alarm_start(void);
void alarm_stop(void);

/* The channels' state looked at now (the worker does it every second):
 * offline, no video, the recording's trouble, as origin ALARM_ORIG_STATE. */
void alarm_poll_channels(time_t now);

/* An alarm that is on, or latched: listed until it ends and, if latched,
 * until acknowledged. */
typedef struct {
    unsigned id;                    /* > 0, new at each start */
    int      src, ch;               /* ch -1: the system's */
    int      active;                /* still going on */
    int      armed;                 /* a rule armed it now (its actions ran or were held back) */
    int      latched, acked;
    unsigned actions;               /* ALARM_ACT_* that ran at its start */
    int      cooled;                /* started within the rule's cooldown: actions held back */
    int      rule;                  /* index in alarm_rules, -1 none */
    time_t   start, end;            /* end 0 while active */
    char     detail[48];
} alarm_entry_t;

/* The alarms listed now, oldest first: how many (at most `max`). */
int alarm_list(alarm_entry_t *out, int max);

/* Acknowledge alarm `id` (0: every one): latched ones that ended go, the
 * buzzer stops for them. How many were acknowledged. */
int alarm_ack(unsigned id);
int alarm_ack_by(unsigned id, const char *who);
/* The same, recorded at `now` (the screen's clock, tests). */
int alarm_ack_at(unsigned id, const char *who, time_t now);

/* What happened, for the history and the WebSocket. */
typedef enum { ALARM_REC_START, ALARM_REC_STOP, ALARM_REC_ACK } alarm_what_t;
const char *alarm_what_name(alarm_what_t w);    /* "start", "stop", "ack" */

typedef struct alarm_rec {
    uint64_t     seq;               /* 1, 2, ... */
    unsigned     id;                /* the alarm's */
    alarm_what_t what;
    int          src, ch;
    time_t       time;
    int          armed, cooled;
    unsigned     actions;           /* start: those that ran */
    char         detail[48];        /* ack: who */
} alarm_rec_t;

/* The next record after *cursor (0: the oldest kept; alarm_head(): new
 * ones only): 1 and the cursor moved, 0 when none. */
int      alarm_next(uint64_t *cursor, alarm_rec_t *out);
uint64_t alarm_head(void);

/* Moves whenever alarm_list or the history would answer something new. */
unsigned alarm_gen(void);

/* The buzzer as the engine wants it now. */
int alarm_buzzing(void);

/* For the screen (one reader, the UI thread): a popup or a toast. */
typedef enum { ALARM_UI_POPUP, ALARM_UI_TOAST, ALARM_UI_TOUR } alarm_ui_kind_t;
typedef struct {
    alarm_ui_kind_t kind;
    int             ch;             /* popup: the camera; toast: -1 for the system's */
    int             secs;           /* popup: how long; tour: each camera's time */
    uint64_t        chans;          /* tour: its cameras, bit k CAMk+1 */
    int             src;
    char            text[96];       /* toast */
} alarm_ui_t;
int alarm_ui_next(alarm_ui_t *out);

/* Reports dropped because the queue was full (logged too). */
unsigned alarm_dropped(void);

/* Forget everything (tests). */
void alarm_reset(void);

/* `w` (7 days of 48 letters) armed at broken-down local time `tm`. */
int alarm_week_armed(const unsigned char w[7][CONFIG_DAY_BYTES], const struct tm *tm);

#endif /* ALARM_H */
