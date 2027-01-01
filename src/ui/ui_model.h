/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_model.h — everything the UI shows or changes, as the app provides it.
 *
 * The UI (src/ui) knows LVGL and hal_ui.h only; it never includes the
 * core. The app fills a ui_model_t (src/app/ui_bridge.c) from the core's
 * snapshots and the configuration store, and the tests fill one with fake
 * channels. Every function is called on the UI (main) thread.
 *
 * Settings are described by the same table the HTTP API serves
 * (GET /api/v1/schema): sections of fields with a kind, limits, label,
 * help and whether a change applies at run time. Values travel as text:
 * integers in decimal, booleans "0"/"1", strings as they are; secret
 * fields (camera URLs) come redacted ("user:***@") and a value sent back
 * unchanged keeps the stored secret, as in the API.
 */
#ifndef UI_MODEL_H
#define UI_MODEL_H

#include "ui_layout.h"
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#define UI_MAX_CHANNELS 64          /* the largest layout; platforms have fewer */
#define UI_REC_CAMS     36          /* the cameras the recorder records, searches, backs up
                                     * (rec_pool.h's REC_CAMS): masks of them are uint64_t */
#define UI_ERRORS_MAX   16
#define UI_MAX_ITEMS    684         /* items of an array section, the longest: alarm_rules (ui_bridge.c checks) */

/* ---- live view ------------------------------------------------------------------ */

/* What a channel is doing (the core's ch_state_t, in the same order). */
typedef enum {
    UI_CH_EMPTY = 0,            /* no camera in this slot: the tile offers to add one */
    UI_CH_DISABLED,
    UI_CH_CONNECTING,
    UI_CH_LIVE,
    UI_CH_NO_VIDEO,
    UI_CH_OFFLINE,              /* cannot be reached */
    UI_CH_AUTH,                 /* user or password refused */
    UI_CH_CODEC,                /* neither H.264 nor H.265 */
    UI_CH_ERROR,                /* `state` has the text */
} ui_ch_status_t;

/* Events a camera reports now (while they last, or a few seconds after a
 * moment's report), as bits; UI_EV_N of them. */
enum {
    UI_EV_MOTION = 1u << 0, UI_EV_HUMAN = 1u << 1, UI_EV_FACE = 1u << 2, UI_EV_VEHICLE = 1u << 3,
    UI_EV_LINE = 1u << 4, UI_EV_INTRUSION = 1u << 5, UI_EV_VIDEO_LOSS = 1u << 6, UI_EV_TAMPER = 1u << 7,
    UI_EV_ALARM_IN = 1u << 8, UI_EV_OTHER = 1u << 9, UI_EV_ANIMAL = 1u << 10,
    UI_EV_LOITER = 1u << 11,
    UI_EV_N = 12,
};

typedef struct {
    int      configured;        /* a camera is set for this channel */
    ui_ch_status_t status;      /* of the stream on screen (`view`) */
    int      live;              /* its video is arriving */
    /* Each stream on its own: the main one (recorded, large tiles) and the
     * sub-stream (small tiles; UI_CH_EMPTY while none runs). */
    ui_ch_status_t main_status, sub_status;
    char     main_state[48], sub_state[48];
    int      recording;
    unsigned events;            /* UI_EV_* */
    char     view[8];           /* the stream on screen: "main", "sub", "" */
    char     rec_state[24];     /* "" (not recording), "recording", "ready", "failed",
                                   "starting", "waiting for disk", "not a disk", "read-only",
                                   "error" */
    uint64_t rec_bytes;
    char     name[32];          /* the configured name, else the camera's; "": "CAM n" */
    char     title[32];         /* what the camera calls it (NETIP ChannelTitle), "" */
    int      own_name;          /* its picture is there with a name the camera draws on it */
    char     state[48];         /* not live: "CONNECTING" or the last error */
    char     codec[8];          /* "H.264", "H.265", "" */
    int      no_decoder;        /* live, but the platform has no decoder for it now */
    /* its main stream is over the Mode's largest picture (an NVR's,
     * ui_model_t.max_res): full screen and playback show the sub-stream */
    int      main_capped;
    int      main_refused;              /* no memory for its main stream's decoder now: the sub-stream shown */
    int      slow_link;         /* its pictures keep coming late: the tile's icon */
    unsigned width, height, fps;
    unsigned main_kbps, sub_kbps;   /* what each stream brings in (2 s average), 0: not running */
    unsigned main_w, main_h, sub_w, sub_h;  /* each stream's picture, shown or not; 0: not known */
    unsigned main_fps, sub_fps;             /* ... its rate (2 s average) */
    char     main_codec[8], sub_codec[8];   /* ... "H.264", "H.265"; "" not known */
    char     audio[24];         /* the camera's sound while it comes: "G.711A 8 kHz"; "": none */
    /* An analog input's camera signal (its decoder chip's), UI_SIGNAL_*:
     * the tile says "No video" or nothing by it, never "Connecting". The
     * format detected for people ("1080P (AHD)"), "" not known; sig_seq
     * moves whenever a signal comes or its format changes (and at the
     * channel's first look at one): the tile names the format a moment. */
    int      signal;
    char     sig_label[24];
    unsigned sig_seq;
    int      analog;            /* an analog input (ui_app.c fills it from chan_analog) */
} ui_chan_t;

/* ui_chan_t.signal (the core's CH_SIG_*): not known (an IP channel, or the
 * platform cannot tell), no camera's signal, a signal. */
enum { UI_SIGNAL_UNKNOWN = 0, UI_SIGNAL_NONE, UI_SIGNAL_ON };

typedef struct {
    int    ch;                  /* 1-based; 0 = system */
    time_t time;
    char   text[40];
    /* A licence plate the camera read, as the screen's font draws it (its
     * Cyrillic look-alikes as Latin letters); "" for any other event. */
    char   plate[32];
} ui_event_t;

typedef struct {
    int x, y, w, h;
} ui_rect_t;

/* ---- talking to a camera ----------------------------------------------------------- */

/* A channel's talk as the screen shows it: whether the camera takes it
 * (the core's talk_info), whether this screen talks to it now (the app's
 * talk_local), or someone else does. */
enum { UI_TALK_IDLE = 0, UI_TALK_CONNECTING, UI_TALK_TALKING };
typedef struct {
    int      supported;             /* 1 the camera takes talk, 0 not, -1 not known yet */
    int      state;                 /* UI_TALK_*: this screen's talk to the channel */
    int      busy;                  /* someone else talks to it: `who` */
    char     who[112];
    char     codec[12];             /* "G.711A" while talking */
    unsigned level;                 /* the input's level, 0..100, while talking */
    char     error[112];            /* why not (supported 0), or why the last talk ended */
} ui_talk_t;

/* ---- PTZ ------------------------------------------------------------------------ */

/* A channel's PTZ (the core's ptz_info_t): its state, what it can do
 * (UI_PTZ_CAP_*), its presets. */
typedef enum { UI_PTZ_OFF, UI_PTZ_PROBING, UI_PTZ_READY, UI_PTZ_NONE, UI_PTZ_ERROR } ui_ptz_state_t;
enum {
    UI_PTZ_CAP_PAN_TILT = 1u << 0, UI_PTZ_CAP_ZOOM = 1u << 1, UI_PTZ_CAP_FOCUS = 1u << 2,
    UI_PTZ_CAP_FOCUS_AUTO = 1u << 3, UI_PTZ_CAP_IRIS = 1u << 4, UI_PTZ_CAP_PRESETS = 1u << 5,
    UI_PTZ_CAP_TOURS = 1u << 6, UI_PTZ_CAP_HOME = 1u << 7,
};
#define UI_PTZ_PRESETS 32

typedef struct {
    char token[32];                 /* NETIP: "1".."255"; ONVIF: the camera's */
    char name[32];                  /* "": none */
} ui_ptz_preset_t;

typedef struct {
    ui_ptz_state_t  state;
    char            backend[12];    /* "netip", "onvif", "dahua", "hikvision", "" */
    unsigned        caps;
    char            error[96];      /* why not, or the last command's failure */
    unsigned        error_seq;      /* moves with every new failure */
    int             n_presets;
    ui_ptz_preset_t presets[UI_PTZ_PRESETS];
    int             tours;          /* 1..tours can be started; 0 none */
    int             moving;
    unsigned        gen;            /* moves when anything above does */
} ui_ptz_t;

enum { UI_PTZ_PRESET_GOTO, UI_PTZ_PRESET_SET, UI_PTZ_PRESET_REMOVE, UI_PTZ_PRESET_RENAME };

/* ---- an analog camera's UTC control and color --------------------------------- */

/* One command up the coax (hal_analog.h's HAL_COAX_* order). */
enum {
    UI_COAX_STOP, UI_COAX_MENU, UI_COAX_MENU_CLOSE, UI_COAX_UP, UI_COAX_DOWN, UI_COAX_LEFT, UI_COAX_RIGHT,
    UI_COAX_ENTER, UI_COAX_ZOOM_TELE, UI_COAX_ZOOM_WIDE, UI_COAX_FOCUS_NEAR, UI_COAX_FOCUS_FAR,
    UI_COAX_IRIS_OPEN, UI_COAX_IRIS_CLOSE, UI_COAX_PRESET1, UI_COAX_PRESET2, UI_COAX_PRESET3,
    UI_COAX_CMDS
};

typedef struct {
    unsigned seq;                   /* moves with every command asked for; 0 none yet */
    int      cmd;                   /* UI_COAX_*, -1 none */
    char     state[12];             /* "queued", "sent", "refused", "failed" */
    char     protocol[8];           /* "acp16", "pelco"...; "" not set up yet */
} ui_coax_last_t;

/* The picture's adjustments (hal_analog.h's HAL_PIC_* order), 0..100. */
enum { UI_PIC_BRIGHTNESS, UI_PIC_CONTRAST, UI_PIC_SATURATION, UI_PIC_HUE, UI_PIC_SHARPNESS, UI_PIC_U_GAIN,
       UI_PIC_V_GAIN, UI_PICS };
#define UI_PIC_DEFAULT 50
enum { UI_PTZ_FOCUS, UI_PTZ_IRIS };
/* An analog input's signal kind (hal_analog.h's HAL_SIG_* order). */
enum { UI_SIG_AUTO, UI_SIG_CVBS, UI_SIG_AHD, UI_SIG_TVI, UI_SIG_CVI, UI_SIGS };

/* ---- alarms (the core's alarm.h) ------------------------------------------------ */

/* The actions a rule ran (ALARM_ACT_*, the same bits). */
enum {
    UI_ALARM_ACT_POPUP = 1u << 0, UI_ALARM_ACT_TOAST = 1u << 1, UI_ALARM_ACT_BUZZER = 1u << 2,
    UI_ALARM_ACT_RECORD = 1u << 3, UI_ALARM_ACT_SNAPSHOT = 1u << 4, UI_ALARM_ACT_MAIL = 1u << 5,
    UI_ALARM_ACT_CENTER = 1u << 6, UI_ALARM_ACT_PTZ = 1u << 7, UI_ALARM_ACT_TELEGRAM = 1u << 8,
    UI_ALARM_ACT_HOOK = 1u << 9, UI_ALARM_ACT_OUT = 1u << 10, UI_ALARM_ACT_CAM_OUT = 1u << 11,
    UI_ALARM_ACT_FTP = 1u << 12, UI_ALARM_ACT_TOUR = 1u << 13,
    UI_ALARM_N_ACTS = 14,
};
#define UI_ALARMS_MAX  64
#define UI_ALARM_HIST  128

/* An alarm listed now: on, or over and waiting to be acknowledged. */
typedef struct {
    unsigned  id;
    int       src;                  /* index in ui_alarms_t.source_keys */
    int       ch;                   /* 0-based; -1 the recorder's own */
    int       active, armed, latched, acked, cooled;
    unsigned  actions;              /* UI_ALARM_ACT_* that ran */
    long long start, end;           /* end 0 while on */
    char      detail[48];
} ui_alarm_t;

enum { UI_ALARM_START, UI_ALARM_STOP, UI_ALARM_ACK };
typedef struct {
    unsigned  id;
    int       what;                 /* UI_ALARM_START / STOP / ACK */
    int       src, ch;
    long long time;
    int       armed, cooled;
    unsigned  actions;
    char      detail[48];           /* ACK: who */
} ui_alarm_rec_t;

/* For the live view: show a camera full screen, a line, or cameras full
 * screen in turn (a tour). */
enum { UI_ALARM_NOTE_POPUP, UI_ALARM_NOTE_TOAST, UI_ALARM_NOTE_TOUR };
typedef struct {
    int  kind;
    int  ch;                        /* -1: the recorder's own (a toast) */
    int  secs;                      /* POPUP: how long; TOUR: each camera's time */
    unsigned long long chans;       /* TOUR: its cameras, bit k channel k */
    int  src;
    char text[96];                  /* TOAST */
} ui_alarm_note_t;

/* What a camera says it reports (cam_io.h), for Camera events' rows. */
enum { UI_EVC_UNKNOWN, UI_EVC_BUSY, UI_EVC_KNOWN, UI_EVC_NONE, UI_EVC_ERROR };
typedef struct {
    int       state;                /* UI_EVC_* */
    unsigned  events, said;         /* CH_EV_* bits (k_cam_sources' first ones): reported, covered by the answer */
    int       inputs, outputs;      /* its alarm inputs and outputs; -1 not said */
    char      via[16];
    long long when;
    char      error[96];
    unsigned  gen;
} ui_ev_caps_t;

/* The recorder's own detection (Events > Recorder events; recdet.h): what
 * the board can look for and how busy its engine is. */
enum { UI_DET_PERSON = 1, UI_DET_VEHICLE = 2, UI_DET_ANIMAL = 4, UI_DET_PLATE = 8, UI_DET_FACE = 16 };
typedef struct {
    unsigned kinds;                 /* UI_DET_*; 0: no engine, nothing to show */
    int      planned_pct, planned_min_pct;  /* the engine asked for by the settings (motion: at its most / least) */
    int      actual_pct;            /* used over the last seconds */
    int      room_normal;           /* more cameras at Normal that fit what is left */
    char     why_face[96];          /* faces, plates not in kinds: why ("" they are) */
    char     why_plate[160];
    /* The video memory set aside for the analytics (an NVR's Mode) and
     * what detection, plates, faces and face search hold of it, MB; mem_mb
     * 0: not counted. Kinds the Mode in force has no room for: why_mode
     * (per UI_NVR_KINDS: "needs mode 16 channels at 4MP (Operation >
     * Mode)"), "" otherwise. */
    unsigned mem_mb, mem_used_mb[4];
    char     why_mode[5][96];
    struct {
        int   looking;              /* its stream is being decoded for detection */
        float want_ps, got_ps;      /* looks a second asked for now and had */
        char  why[48];              /* not looking: why */
    } ch[UI_MAX_CHANNELS];
} ui_rec_det_t;

typedef struct {
    int                n_sources;
    const char *const *source_keys;         /* alarm_rules[].source */
    const char *(*source_label)(int src);   /* "Motion", "Disk full" */
    int  (*per_camera)(int src);            /* a camera's (its rules can be per camera) */
    unsigned (*gen)(void);                  /* moves when list or history would change */
    int  (*list)(ui_alarm_t *out, int max); /* oldest first */
    int  (*history)(ui_alarm_rec_t *out, int max);  /* newest first */
    int  (*ack)(unsigned id, const char *who, long long now);  /* id 0: every one; how many */
    int  (*next_note)(ui_alarm_note_t *n);  /* 1 and `n`, 0 when none */
    int  (*buzzing)(void);
    /* The buzzer now (alarm_actions.buzzer_gpio, else the board's): 0, or
     * -1 when there is none to sound. */
    int  (*buzzer_test)(int on);
    int  snapshots;                         /* the snapshot action works in this build */
    /* Recorder events' figures now; NULL: none in this build. */
    void (*rec_status)(ui_rec_det_t *out);
    /* The classes the recorder's kinds are made of (the network's: "car"),
     * each one's kind (UI_DET_*): the ones cameras[].rec_ignore may name
     * are those of a kind with several. 0: none. */
    int                n_classes;
    const char *const *class_names;
    const unsigned    *class_kinds;
    /* What channel `ch`'s camera says it reports (asked when not known
     * and `ask`); NULL: not in this build. */
    void (*ev_caps)(int ch, int ask, ui_ev_caps_t *out);
    /* Ask it again (-1: every camera). */
    int  (*ev_caps_refresh)(int ch);
    /* The recorder's alarm outputs: alarm_actions.out_gpios', else the
     * board's own; 0 none. */
    int  (*outputs)(void);
} ui_alarms_t;

/* The models (Events > Recorder events, Plate models; models.h,
 * mgmt_models.h): where they are, the licence-plate sets and the face
 * networks installed and in the GitHub catalogue, a download. */
#define UI_MODEL_SETS  12
#define UI_MODEL_FACES 2                    /* the face detector, the face recognizer */
typedef struct {
    char               name[48];
    char               countries[64];       /* "ru,cn,nl"; "" */
    char               release[32];         /* "v3"; "" copied by hand */
    char               where[12];           /* installed: "custom", "disk", "firmware" */
    char               id[80];              /* offered: "v3/lpr-world-v2" */
    char               published[24];
    char               state[12];           /* offered: "no", "same", "differs", "partial", "installed" */
    unsigned long long bytes;
    int                fixed, complete, selected, removable;
    char               kind[12];            /* "plates", "face", "face_embed" (models_kind_name) */
    int                unreleased;          /* offered from master's files, in no release yet */
} ui_model_set_t;

typedef struct {
    char               path[160];           /* models.path */
    char               plates[48];          /* models.plates */
    char               install_dir[256];    /* where downloads go; "" none (install_error says why) */
    char               install_kind[12];
    char               install_error[200];
    unsigned long long free_bytes;
    int                engine;              /* a detection engine at all */
    int                engine_plates;       /* the engine reads plates now */
    char               plates_why[160];     /* an engine that does not: why ("" it does, or no engine) */
    int                n_installed;
    ui_model_set_t     installed[UI_MODEL_SETS];    /* the plate sets */
    int                n_faces;
    ui_model_set_t     faces[UI_MODEL_FACES];       /* the face networks there */
    int                checking;
    long long          checked;             /* 0: never */
    char               check_error[200];
    int                n_offers;
    ui_model_set_t     offers[UI_MODEL_SETS];       /* plate sets and face networks (kind) */
    char               dl_state[12];        /* "idle", "downloading", "done", "failed", "cancelled" */
    char               dl_id[80], dl_file[64], dl_msg[240];
    int                dl_file_no, dl_files, dl_percent;
    unsigned long long dl_done, dl_total;
} ui_models_st_t;

typedef struct {
    void (*status)(ui_models_st_t *out);    /* a snapshot; cheap enough for once a second */
    int  (*check)(char *err, size_t cap);   /* fetch the catalogue (at once; status says when) */
    int  (*download)(const char *id, int use, char *err, size_t cap);
    void (*cancel)(void);
    /* `dir`: the directory the question named (refused if downloads go
     * elsewhere now); NULL or "" not checked */
    int  (*remove)(const char *name, const char *dir, char *err, size_t cap);
    /* models.path and models.plates saved together: 0, or -1 with `err`. */
    int  (*set)(const char *path, const char *plates, char *err, size_t cap);
} ui_models_t;

/* ---- settings -------------------------------------------------------------------- */

typedef enum { UI_FIELD_STRING, UI_FIELD_INT, UI_FIELD_BOOL, UI_FIELD_ENUM } ui_field_kind_t;

typedef struct {
    const char         *key;
    const char         *label;
    const char         *help;
    ui_field_kind_t     kind;
    int                 min, max;   /* INT */
    int                 max_len;    /* STRING: bytes */
    const char *const  *values;     /* ENUM: NULL-terminated */
    const char         *def;        /* default, as text (new array items) */
    int                 secret;     /* shown redacted; "***" keeps the stored one */
    int                 live;       /* applies without restarting vigild */
    int                 required;
    int                 hidden;     /* vigild's own (schema_field_t.internal): kept, not shown */
} ui_field_t;

typedef struct {
    const char       *key;
    const char       *label;
    const char       *help;
    int               is_array;     /* a list of items (cameras) */
    int               slots;        /* items are positions (channels): removing one
                                       empties its slot, one can be added anywhere */
    int               max_items;
    const ui_field_t *fields;
    int               n_fields;
} ui_section_t;

typedef struct {
    int  item;                  /* array item, or -1 */
    int  field;                 /* index in the section's fields, or -1 */
    char msg[200];              /* with the path when field is -1 */
} ui_error_t;

typedef struct {
    int        n, total;
    ui_error_t e[UI_ERRORS_MAX];
} ui_errors_t;

typedef enum {
    UI_SAVE_OK,
    UI_SAVE_INVALID,            /* nothing changed: errs says why, per field */
    UI_SAVE_FAILED,             /* not saved (I/O): errs->e[0] */
    UI_SAVE_UNSYNCED,           /* in force, but may not survive a power cut */
    UI_SAVE_STALE,              /* the settings changed since `gen`: nothing saved */
} ui_save_rc_t;

typedef struct {
    char label[32];
    char value[96];
} ui_info_t;

/* An output mode (HDMI/VGA): the UI's screen keeps its size, scaled to it. */
typedef struct {
    int w, h, hz;
} ui_mode_t;
#define UI_MODES_MAX 16

/* ---- camera discovery ------------------------------------------------------------- */

enum { UI_DISC_NETIP = 1u, UI_DISC_ONVIF = 2u, UI_DISC_DHIP = 4u, UI_DISC_SADP = 8u };
#define UI_DISC_MAX 64

typedef struct {
    char     key[24];               /* what the jobs take: the MAC, else the address */
    char     ip[16], mac[18], mask[16], gateway[16];
    char     vendor[32], model[64], name[64];
    unsigned protos;                /* UI_DISC_* that answered */
    int      port;                  /* of the first protocol it would be added with */
    int      channel;               /* 1-based channel whose camera is this address; 0 none */
    int      stale;                 /* not heard by the last search (heard by one before) */
} ui_disc_dev_t;

typedef enum {
    UI_JOB_NONE, UI_JOB_SCAN, UI_JOB_IP, UI_JOB_ASSIGN, UI_JOB_AUTOADD, UI_JOB_TEST, UI_JOB_PASSWORD
} ui_job_kind_t;

typedef struct {
    char     key[24], ip[16], new_ip[16];
    unsigned proto;                 /* UI_DISC_* used */
    int      channel;
    int      done, ok, reprobed;
    char     msg[96];
    char     error[16];             /* not ok: "auth", "unreachable", "codec", "unsupported",
                                       "timeout", "protocol", "invalid" */
    char     codec[8];              /* TEST: the main stream's */
    int      width, height;
} ui_disc_res_t;

typedef struct {
    unsigned      id;               /* 0: none yet */
    ui_job_kind_t kind;
    int           running, dry_run, progress;
    int           found;            /* SCAN: devices that answered it so far */
    char          msg[96];
    int           n;
    ui_disc_res_t r[UI_DISC_MAX];
} ui_disc_job_t;

typedef struct {
    char key[24];
    char ip[16];                    /* "": the next free one from the start address */
} ui_disc_ip_t;

/* A camera entered by hand (Channels -> Manual add). DAHUA: its RTSP
 * paths; DAHUA_TCP: Dahua's own protocol (protocol dahua, port 37777);
 * HIK: Hikvision (protocol hikvision, its RTSP on 554, ISAPI on 80);
 * RTMP, RTMPS: a stream played from an RTMP server, its paths;
 * HLS: a stream's address (.m3u8), whole, in main_path. */
typedef enum {
    UI_MANUAL_NETIP, UI_MANUAL_ONVIF, UI_MANUAL_DAHUA, UI_MANUAL_RTSP, UI_MANUAL_DAHUA_TCP, UI_MANUAL_HIK,
    UI_MANUAL_RTMP, UI_MANUAL_RTMPS, UI_MANUAL_HLS,
    UI_MANUAL_KEEP                  /* editing: a connection the window has no fields for (a local
                                     * input), left as it is; the window's own, never the core's */
} ui_manual_kind_t;

typedef struct {
    ui_manual_kind_t kind;
    char host[128];                 /* address or host name */
    int  port;                      /* 0: the protocol's */
    char user[64], pass[128];       /* any characters */
    int  dev_channel;               /* 1-based, of an NVR/DVR; 0: all of them (NETIP, ONVIF; else 1) */
    char main_path[256], sub_path[256];     /* RTSP: paths (or URLs on host:port, no credentials) */
    int  stored;                    /* editing channel `stored` (1-based): a password "***" is
                                     * its camera's stored one; 0: adding */
    char transport[8];              /* DAHUA_TCP: "auto", "dvrip", "dhip" */
    int  time_sync;                 /* adding: its clock set to the recorder's */
    /* Adding, cameras[]'s own values ("", 0: the usual ones). */
    char events[12];                /* events */
    char snapshot[8];               /* snapshot_source */
    int  http_port;                 /* snapshot_port */
} ui_manual_t;


/* ---- management pages (NULL members: not there in this build) ------------------- */

/* Network, time, disks, accounts: what src/sys and the accounts file do,
 * as plain data. Calls that start something slow return a job id (> 0)
 * to poll with job(); a value <= 0 is an error with `err` (UI_MGMT_*). */
enum { UI_MGMT_EINVAL = -1, UI_MGMT_EUNMANAGED = -2, UI_MGMT_EBUSY = -3, UI_MGMT_EFAIL = -4 };
enum { UI_JOBST_QUEUED, UI_JOBST_RUNNING, UI_JOBST_DONE, UI_JOBST_FAILED };

typedef struct {
    int  dhcp;
    char address[16], netmask[16], gateway[16], dns1[16], dns2[16];
    int  mtu;
    int  speed;                     /* 10, 100, 1000 Mbit/s offered alone; 0 all the port has */
} ui_net_cfg_t;

/* An address of an interface as ip lists it: "a.b.c.d/p", vigild's alias
 * or not, VNIC's or not. */
typedef struct {
    char address[20];
    int  alias, is_auto;
} ui_addr_t;

typedef struct {
    int  present, up, link, speed;
    char duplex[8], mac[18];
    int  mtu;
    char address[16], netmask[16], gateway[16], dns1[46], dns2[46];
    ui_addr_t addrs[8];             /* every IPv4 address in force, at vigild's last look */
    int  n_addrs;                   /* -1: not looked (a system vigild does not manage) */
} ui_net_status_t;

/* A row of Network > Ethernet's list. */
enum { UI_IF_PORT, UI_IF_VLAN, UI_IF_WIFI, UI_IF_LTE };
typedef struct {
    char            name[16];       /* "eth0", "eth0.10", "wlan0" */
    int             kind;           /* UI_IF_* */
    int             vlan;           /* a VLAN's number, and its port */
    char            on[16];
    ui_net_cfg_t    cfg;
    ui_net_status_t st;
    int             speeds[3], n_speeds;    /* a port's, Mbit/s (none: not to be set) */
    int             vnic;           /* VNIC adds its addresses here */
} ui_iface_t;
#define UI_IFACES_MAX 14
#define UI_VLANS_MAX  8

/* An alias: one more address of an interface (ip_aliases). */
typedef struct {
    char ifname[16];
    char address[20];               /* "a.b.c.d/p" */
    int  is_auto;                   /* VNIC's */
    int  applied;                   /* the interface has it */
} ui_alias_t;

/* A USB Wi-Fi adapter or modem plugged in, and the firmware's profile
 * (U-Boot wlandev) that loads its driver. */
typedef struct {
    char id[10], name[64], driver[32], profile[48];
    int  bound;
} ui_radio_t;

typedef struct {
    char       ifname[16];          /* "": no wireless interface (yet) */
    char       ssid[64];
    int        password_set, can_scan;
    char       profile[48];         /* wlandev */
    ui_radio_t adapters[4];
    int        n_adapters;
} ui_wifi_t;

typedef struct {
    char ssid[64];
    int  signal, secured;
} ui_wifi_net_t;

typedef struct {
    char       ifname[16], driver[32], profile[48];
    ui_radio_t modems[4];
    int        n_modems;
} ui_lte_t;

typedef struct {
    int  id, state;                 /* UI_JOBST_* */
    char kind[24];
    char msg[256];
} ui_mjob_t;

/* Operation -> Configuration (src/api/backup.h): where an export goes and
 * the exports found on the disks. */
typedef struct {
    char path[128];
    char label[128];
} ui_cfg_place_t;

typedef struct {
    char      path[256];
    char      name[100];
    long long size, mtime;
} ui_cfg_file_t;

/* The outcome of an export, an import (checked or applied) or a reset. */
enum { UI_CFG_OK = 0, UI_CFG_EINVAL = -1, UI_CFG_EPASSWORD = -2, UI_CFG_ECHANGED = -3, UI_CFG_EVERSION = -4,
       UI_CFG_EIO = -5, UI_CFG_EUNMANAGED = -6, UI_CFG_EBUSY = -7 };
#define UI_CFG_LINES 24
typedef struct {
    int  rc;                        /* UI_CFG_* */
    char msg[300];                  /* why not; or what was done */
    char path[256];                 /* an export: the file written */
    int  secrets;                   /* an import: the export has its passwords, sealed */
    int  applied, reboot;           /* applied; the network settings wait for a reboot */
    int  net_cuts;                  /* the recorder's address may change at that reboot */
    int  n_lines;
    int  kind[UI_CFG_LINES];        /* 0 information, 1 warning */
    char line[UI_CFG_LINES][200];
} ui_cfg_result_t;

typedef struct {
    long long last;                 /* 0: never */
    int       ok;
    char      result[160];
} ui_svc_t;

/* A P2P network's client (vigil.yaml's p2p list, mgmt_p2p.h): its state. */
#define UI_P2P_MAX   8
#define UI_P2P_PEERS 16
enum { UI_P2P_OFF, UI_P2P_UNAVAILABLE, UI_P2P_CONNECTING, UI_P2P_CONNECTED, UI_P2P_ERROR };
typedef struct {
    char      name[24];
    int       state;                /* UI_P2P_* */
    long long since;
    char      iface[16], address[24], client_id[32];
    char      message[160];         /* the error's line; a warning while connecting */
    int       restarts, retry_in;
    int       n_peers, n_direct;
    char      peers[UI_P2P_PEERS][32];  /* "CAM-b" */
    int       direct[UI_P2P_PEERS];
} ui_p2p_state_t;

/* A plugin (vigil.yaml's plugins, mgmt_plugin.h): what it is, its own
 * settings and what it says, its texts in the language asked for. */
#define UI_PLUGINS       4
#define UI_PLUGIN_FIELDS 24
#define UI_PLUGIN_OPTS   8
#define UI_QR_MAX        49      /* the largest QR code's side */
enum { UI_PLUGIN_BOOL, UI_PLUGIN_TEXT, UI_PLUGIN_PASSWORD, UI_PLUGIN_NUMBER, UI_PLUGIN_LIST, UI_PLUGIN_STATE,
       UI_PLUGIN_BUTTON, UI_PLUGIN_QR, UI_PLUGIN_BLOCK };
enum { UI_PLUGIN_OFF, UI_PLUGIN_MISSING, UI_PLUGIN_STARTING, UI_PLUGIN_OFFLINE, UI_PLUGIN_ONLINE, UI_PLUGIN_ERROR };
typedef struct {
    char key[24], label[64], hint[160], value[128], show_if[24];
    char empty[48];                 /* shown in it while it is empty; with one a number may be left empty */
    char right[24];                 /* a right of the plugin's that it takes to see it; "" none */
    int  right_def;                 /* ... its level where none is set */
    int  type, min, max, n_opt;     /* UI_PLUGIN_BOOL ... */
    struct { char value[32], label[48]; } opt[UI_PLUGIN_OPTS];
} ui_plugin_field_t;
typedef struct {
    char id[24], name[48], version[16], about[200], message[160];
    int  enabled, clients, state, retry_in;    /* clients: it brings some; UI_PLUGIN_OFF ... */
    int  n_fields;
    ui_plugin_field_t field[UI_PLUGIN_FIELDS];
} ui_plugin_t;
/* A client logged in through one. */
typedef struct {
    char from[48], user[32];
    int  streams;
} ui_plugin_client_t;

/* A right a plugin brings (users.h), given to a group or to the system
 * account: who comes in through it (`clients`: off, view, full) or a
 * switch of its own (off, full). */
#define UI_RIGHTS 16
enum { UI_RIGHT_OFF, UI_RIGHT_VIEW, UI_RIGHT_FULL };
typedef struct {
    char id[48], plugin[48], label[64];
    int  clients, def;              /* def: its level until set */
} ui_right_t;
typedef struct {
    const char *group, *right;      /* group NULL: the system account */
    int         level;
} ui_right_set_t;

/* An RTMP push (vigil.yaml's rtmp_push list, rtmp_push.h): its state. */
#define UI_RTMP_MAX 8
enum { UI_RTMP_OFF, UI_RTMP_WAITING, UI_RTMP_CONNECTING, UI_RTMP_LIVE, UI_RTMP_ERROR };
typedef struct {
    char      name[24];
    int       state;                /* UI_RTMP_* */
    char      message[192];         /* the error, or what it waits for */
    int       retry_in;
    char      server[160];          /* never the key */
    char      video[24], audio[64];
    unsigned  kbps, dropped, reconnects;
    long long bytes, live_s;
} ui_rtmp_state_t;

/* LLDP (mgmt_lldp.h): the interfaces announced on, the neighbours heard. */
#define UI_LLDP_IFS        8
#define UI_LLDP_NEIGHBORS  32
typedef struct {
    int enabled, n_ifs, n_nb;
    struct {
        char name[32];
        int  sending;
        char error[96];
    } ifs[UI_LLDP_IFS];
    struct {
        char iface[32], name[64], port[64], addr[48], caps[64];
        int  vlan;
    } nb[UI_LLDP_NEIGHBORS];
} ui_lldp_t;

/* A network share as Storage > Network Storage edits it (vigil.yaml's
 * nas list), and its state. */
#define UI_NAS_MAX 8
typedef struct {
    char name[24], type[8], server[64], share[128], user[64], password[64], options[128];
    int  nfs_version, guest;
    char path[128];                 /* FTP */
    int  port, anonymous;
} ui_nas_t;

typedef struct {
    char      name[24];
    char      mount[64];            /* /mnt/nas/<name> */
    int       mounted;
    char      proto[16];            /* what was mounted: "SMB 2.1", "NFS 4.1" */
    long long last;                 /* the last attempt; 0: none yet */
    int       ok;
    char      result[160];          /* its outcome: why it did not mount */
    int       ftp;                  /* FTP: not mounted; its uploads: */
    int       connected, fails, queued;
    unsigned  done;
    long long last_ok;              /* the last file uploaded; 0 none */
} ui_nas_state_t;

typedef struct {
    char name[32], parent[32];
    int  is_part;
    unsigned long long size;
    char model[64];
    int  removable, ro;
    char fs[16], mnt[128];
    unsigned long long total, avail;
    int  system;
    char state[24];
    char uuid[40], label[32];       /* the filesystem's (a recording target names the disk by them) */
    int  usb;
    int  raid;                      /* an md array itself (md0) */
    char array[16];                 /* the array it is a member of ("" none) */
} ui_disk_t;

/* A RAID array (sys_raid.h), as Storage > RAID shows it. The states worst
 * first, as sys_raid's. */
enum { UI_RAID_FAILED, UI_RAID_INACTIVE, UI_RAID_DEGRADED, UI_RAID_REBUILDING, UI_RAID_RESYNCING,
       UI_RAID_CHECKING, UI_RAID_CLEAN };
enum { UI_RAID_M_OK, UI_RAID_M_REBUILDING, UI_RAID_M_SPARE, UI_RAID_M_FAILED, UI_RAID_M_MISSING };
#define UI_RAID_MAX     8
#define UI_RAID_MEMBERS 8

typedef struct {
    char disk[32];                  /* "" a missing slot */
    int  slot;                      /* -1 none */
    int  state;                     /* UI_RAID_M_* */
} ui_raid_member_t;

typedef struct {
    char name[16], level[12];       /* "md0", "raid1" */
    int  raid_disks, degraded, state;
    int  progress;                  /* of a resync or rebuild, per mille; -1 none */
    long eta;                       /* s left of it; -1 not known */
    unsigned long long size;
    char fs[16], mnt[128];
    int  n;
    ui_raid_member_t m[UI_RAID_MEMBERS];
} ui_raid_t;

/* A recording target (rec_store.h: a disk or a share recorded onto), as
 * Disk Manager shows it. */
typedef struct {
    char id[24];
    char disk[64];                  /* "uuid:...": the disk it is; "" a directory (a share) */
    char path[192];                 /* where its pool is (or was) */
    char dev[32];                   /* the device its disk is now ("" not connected, a share) */
    char role[12];                  /* "record", "redundant", "read-only" */
    char group[24];
    char state[24];                 /* "recording", "ready", "offline", "waiting for disk", "read-only", "error" */
    char why[96];
    int  fault;                     /* 0, 1 its disk missing, 2 failing (an alarm) */
    int  health;                    /* its disk's SMART verdict: UI_SMART_*; -1 none (a share, not read) */
    unsigned long long size, used;
    unsigned long long limit;       /* its own size limit (record_targets[].size_gb), bytes; 0 none */
    long long oldest, newest;       /* its oldest and newest video, Unix seconds; 0 none */
    uint64_t writing;               /* bit c: CAMc+1 writing there */
    /* Set to Record, but its pool is another recorder's (state
     * "read-only"): played back, not recorded onto until taken over
     * (rec_takeover). Its owner's MAC and host name, as vigil-rec.id says. */
    int  foreign;
    char owner[64], owner_host[64];
} ui_rec_target_t;

/* Disk Manager's Estimated depth (rec_depth.h): each channel recorded,
 * what its recorded streams bring in (their long average), and each disk
 * group's days at that rate. */
#define UI_DEPTH_GROUPS 8
typedef struct {
    int      ch;                        /* 1-based */
    char     name[32];
    int      rec_main, rec_sub;         /* recording of each asked for */
    unsigned main_kbps, sub_kbps;       /* 0: not coming now */
    unsigned long long bytes_day;
} ui_depth_ch_t;
typedef struct {
    char     name[24];
    int      redundant;
    uint64_t cams;                      /* bit c: CAMc+1 */
    unsigned long long size, bytes_day;
    double   days;                      /* 0: not known (no pool ready, nothing coming) */
} ui_depth_grp_t;
typedef struct {
    int      n;
    ui_depth_ch_t ch[16];
    int      ng;
    ui_depth_grp_t g[UI_DEPTH_GROUPS];
    unsigned long long bytes_day;
} ui_rec_depth_t;

/* Disk Maintenance: a disk's SMART (sys_smart.h), as the page shows it. */
enum { UI_SMART_GOOD, UI_SMART_WARN, UI_SMART_FAIL, UI_SMART_UNKNOWN };
#define UI_SMART_ATTRS 30
#define UI_SMART_TESTS 8

typedef struct {
    int  id, value, worst, thresh;
    int  level;                     /* UI_SMART_GOOD / WARN / FAIL */
    int  critical;
    char name[32], raw[40], note[96];
} ui_smart_attr_t;

typedef struct {
    char type[24], status[48];
    int  hours, failed;
    unsigned long long lba;
} ui_smart_test_t;

typedef struct {
    int  available;                 /* the drive answered */
    char transport[24], model[44], serial[24], firmware[12];
    unsigned long long bytes;
    int  rpm;                       /* 0 unknown, 1 solid state */
    int  sata_cur;                  /* SATA link speed: generation 1..3, 0 unknown */
    int  smart_enabled;
    int  health;                    /* the drive's own check: 1 passed, 0 failing, -1 unknown */
    int  temp;                      /* °C, -1 */
    long hours;                     /* power on, -1 */
    int  verdict;                   /* UI_SMART_* */
    char reason[200];
    int  test_supported, test_running, test_remaining, short_min, ext_min;
    char test_status[48];
    int  n_attrs;
    ui_smart_attr_t attrs[UI_SMART_ATTRS];
    int  n_tests;                   /* newest first */
    ui_smart_test_t tests[UI_SMART_TESTS];
    long long read_at;
} ui_smart_t;

/* The surface scan (sys_scan.h): one at a time, in vigild. */
enum { UI_SCAN_READ, UI_SCAN_VERIFY, UI_SCAN_WRITE };
enum { UI_SCAN_IDLE, UI_SCAN_RUNNING, UI_SCAN_PAUSED, UI_SCAN_DONE, UI_SCAN_STOPPED, UI_SCAN_FAILED };
#define UI_SCAN_CLASSES 7           /* < 5, < 20, < 50, < 150, < 500, >= 500 ms, error */
#define UI_SCAN_MAP     2000
#define UI_SCAN_BAD     16

typedef struct {
    int    state, mode, read_instead;
    int    compare;                 /* Write: reads back and compares */
    int    rec_paused;              /* recording onto the disk suspended for the scan */
    char   disk[32], model[64], serial[24];
    unsigned long long start, end, lba, blocks_done, blocks_total;
    unsigned long long counts[UI_SCAN_CLASSES];
    unsigned block, sector;
    int    pass, passes;
    double mbps;
    long   elapsed, eta;            /* s; eta -1 unknown */
    char   msg[200];
    int    n_bad;
    unsigned long long bad_more;    /* ranges not listed */
    unsigned long long bad_lba[UI_SCAN_BAD], bad_count[UI_SCAN_BAD];
    int    cells;
    unsigned char map[UI_SCAN_MAP]; /* 0 not yet, 1 + class */
} ui_scan_t;

/* What a scan of a disk would touch (mgmt_scan_impact): its mounts, the
 * recording targets on it, the cameras that would stop recording and
 * those that would carry on onto their group's other disks (bit c:
 * channel c + 1), whether it holds the system or is in an array (`array`
 * a running one; `md_member` also one that did not assemble). */
typedef struct {
    int      mounted, recorded, system, md_member;
    char     array[16];
    uint64_t stop_cams, move_cams;
} ui_scan_impact_t;
#define UI_SCAN_PAUSE_REC 1u        /* scan_start's flags: Read / Verify suspend recording onto the disk */
#define UI_SCAN_COMPARE   2u        /* Write reads back and compares */

/* A time zone as fields (minutes east of UTC; rules: month 1..12, week
 * 1..5 (5 = last), weekday 0..6 (0 = Sunday), minutes after midnight). */
typedef struct {
    int std_offset, dst, dst_offset;
    int start_month, start_week, start_wday, start_min;
    int end_month, end_week, end_wday, end_min;
} ui_tz_rule_t;

typedef struct {
    char      zone[64], tz[96];
    int       rtc;
    char      servers[4][64];
    int       n_servers;
    int       ntp, ntp_interval;
    long long ntp_last_try, ntp_last_ok;
    char      ntp_result[160];
} ui_time_t;

typedef struct {
    char name[32], group[32];
    int  enabled, password_set;
} ui_user_t;

typedef struct {
    char     name[32];
    unsigned perms;
    int      builtin, editable, members;
} ui_group_t;

/* One of vigild's servers (Network -> Ports): what it listens on now
 * ("": nothing), and why not, or the last move to another port that
 * failed (""). */
enum { UI_SERVER_WEB, UI_SERVER_API, UI_SERVER_ONVIF, UI_SERVER_RTSP, UI_SERVER_NETIP };
typedef struct {
    int  on;
    char listen[64];
    char why[200];
} ui_listen_t;

/* The firmware upgrade (Operation -> Upgrade; mgmt.h's, the bridge
 * asserts the enums agree). */
enum {
    UI_FW_IDLE, UI_FW_RECEIVING, UI_FW_DOWNLOADING, UI_FW_VERIFYING, UI_FW_READY, UI_FW_STOPPING, UI_FW_FLASHING,
    UI_FW_FAILED, UI_FW_CANCELLED, UI_FW_DONE,
};
enum { UI_FW_SRC_NONE, UI_FW_SRC_UPLOAD, UI_FW_SRC_ONLINE, UI_FW_SRC_FILE };
#define UI_FW_OFFERS 12
#define UI_FW_FILES  8

typedef struct {
    char      build[64], version[64], platform[48], soc[24];
    long long date;                 /* of the build id, 0 */
} ui_fw_build_t;

typedef struct {
    int       state, source, wipe, percent;
    char      what[192];            /* the file, the build or channel, the upload's name */
    char      stage[96], msg[256];
    unsigned long long bytes, total, size;
    ui_fw_build_t from;
    char      vigil[32], vigil_hash[16];   /* vigild's own version (a date) and commit, "" unknown */
    char      to[96], to_id[64], note[96], kernel[33];
    long long kernel_time;
    int       written;
} ui_fw_t;

typedef struct {
    char      build[64];
    long long date;
    unsigned long long size;
    int       current;              /* the build running */
} ui_fw_offer_t;

typedef struct {
    int       running;
    long long checked;              /* 0: never */
    int       ok;
    char      error[200], platform[48];
    int       listed;               /* the running build is among the published ones */
    char      nightly[64], latest[64];
    int       n;                    /* newest first */
    ui_fw_offer_t b[UI_FW_OFFERS];
} ui_fw_online_t;

typedef struct {
    char      path[192];
    unsigned long long size;
    long long mtime;
    char      soc[24];
    int       ours;                 /* named for this recorder's SoC */
} ui_fw_file_t;

/* Operation > Maintenance: the scheduled reboot and the watchdog now. */
typedef struct {
    int       reboot_on;            /* a schedule in force */
    long long reboot_next;          /* its next time, 0 */
    long long reboot_held;          /* the time held off now (busy), 0 */
    char      reboot_why[128];      /* what holds it */
    char      reboot_last[160];     /* the last thing it did, "" */
    int       wd_enabled, wd_armed, wd_fed, wd_timeout, wd_magic_close;
    char      wd_driver[32];        /* the driver's name, "" */
    char      wd_state[192];        /* in words */
} ui_maint_t;

/* Permissions, users.h's PERM_* bits (the bridge asserts they agree). */
enum {
    UI_PERM_LIVE = 1u << 0, UI_PERM_PLAYBACK = 1u << 1, UI_PERM_PTZ = 1u << 2, UI_PERM_CAMERAS = 1u << 3,
    UI_PERM_STORAGE = 1u << 4, UI_PERM_NETWORK = 1u << 5, UI_PERM_SYSTEM = 1u << 6, UI_PERM_USERS = 1u << 7,
    UI_PERM_REMOTE = 1u << 8, UI_PERM_BACKUP = 1u << 9,
    UI_PERM_TALK = 1u << 10,
};

typedef struct {
    int (*managed)(void);           /* vigild may change this system */

    /* The interfaces: each wired port with its VLANs after it, then
     * Wi-Fi's and LTE's (which have pages of their own). `vlans`: this
     * kernel has VLANs. iface_apply sets a port or a VLAN (one not there
     * is made), whatever happens then. iface_remove: a VLAN, with its
     * aliases. Both job ids. */
    int  (*ifaces_get)(ui_iface_t *out, int max, int *vlans);
    int  (*iface_apply)(const char *name, const ui_net_cfg_t *cfg, char *field, size_t fcap, char *err, size_t cap);
    int  (*iface_remove)(const char *name, char *err, size_t cap);
    void (*wifi_get)(ui_wifi_t *w, ui_net_status_t *st);
    /* A scan runs in the background (iw takes up to 20 s): wifi_scan_start
     * starts one (0, or < 0 with err; one already running is joined), and
     * wifi_scan says UI_MGMT_EBUSY while it runs, then gives its networks
     * (>= 0) or < 0 with err. */
    int  (*wifi_scan_start)(char *err, size_t cap);
    int  (*wifi_scan)(ui_wifi_net_t *out, int max, char *err, size_t cap);
    /* `profile` ("" or NULL: as it is) becomes wlandev; a job id */
    int  (*wifi_set)(const char *ssid, const char *password, const char *profile, char *err, size_t cap);
    void (*lte_get)(ui_lte_t *l, ui_net_status_t *st);
    /* IP aliases and VNIC: what is set (every interface's), the check of
     * one being added (not `list`'s, not an interface's own address: 0,
     * or < 0 with a short reason), and saving them with VNIC (VNIC's own
     * aliases in `list` are skipped: they stay VNIC's). */
    int  (*aliases_get)(int *vnic, ui_alias_t *out, int max);
    int  (*alias_check)(const char *ifname, const char *cidr, const ui_alias_t *list, int n, char *err, size_t cap);
    int  (*aliases_set)(int vnic, const ui_alias_t *list, int n, char *err, size_t cap);
    int  (*lte_profile)(const char *profile, char *msg, size_t cap);   /* 0, or < 0 with msg */

    /* services: the last DDNS update, mail, alarm post */
    void (*services)(ui_svc_t *ddns, ui_svc_t *smtp, ui_svc_t *alarm);
    int  (*ddns_update)(void);
    int  (*smtp_test)(void);
    /* Telegram: the last message's outcome; a test message as a job */
    void (*telegram_state)(ui_svc_t *out);
    int  (*telegram_test)(void);
    /* A webhook (hooks[].name): its last request's outcome (last 0: none
     * since vigild started); a test request as a job (-1: no such hook) */
    void (*hook_state)(const char *name, ui_svc_t *out);
    int  (*hook_test)(const char *name);
    /* network storage: a test of `n` (not saved; a password "***" is the
     * saved share's named `stored`) as a job; whether the kernel can
     * mount `type` ("smb", "nfs") at `nfs_version` (1, or 0 with why);
     * each saved share's state, in their order */
    int  (*nas_test)(const ui_nas_t *n, const char *stored);
    int  (*nas_support)(const char *type, int nfs_version, char *why, size_t cap);
    int  (*nas_states)(ui_nas_state_t *out, int max);
    int  (*curl)(void);             /* mail and DDNS can work */

    int  (*job)(int id, ui_mjob_t *j);              /* 0, or -1 when forgotten */

    /* configuration export and import, the resets (NULL: not in this
     * build). Each of cfg_export, cfg_import and cfg_reset starts the
     * work on a thread of its own (the key derivation alone takes a
     * second): 0, or < 0 with err; cfg_poll says UI_MGMT_EBUSY while it
     * runs, then gives the outcome once (0). cfg_import with apply 0 only
     * checks and summarises. cfg_reset: level 0 vigil's settings (network
     * 1: the interfaces too, and a reboot), 1 the whole firmware. */
    int (*cfg_places)(ui_cfg_place_t *out, int max);
    int (*cfg_files)(ui_cfg_file_t *out, int max);
    int (*cfg_export)(const char *dir, const char *password, char *err, size_t cap);
    int (*cfg_import)(const char *path, const char *password, int hostname, int apply, char *err, size_t cap);
    int (*cfg_reset)(int level, int network, char *err, size_t cap);
    int (*cfg_poll)(ui_cfg_result_t *r);

    /* disks */
    int  (*disks)(ui_disk_t *out, int max);
    int  (*disk_formats)(char out[][8], int max);
    int  (*disk_format)(const char *name, const char *fs, const char *confirm, char *err, size_t cap);
    int  (*disk_mount)(const char *name, char *err, size_t cap);
    int  (*disk_unmount)(const char *name, char *err, size_t cap);
    /* the recording targets now (record_targets, or record.path's one) */
    int  (*rec_targets)(ui_rec_target_t *out, int max);
    /* Record into target `id`'s pool though another recorder made it (a
     * foreign one): its recordings stay and play; from now on this
     * recorder writes there, overwriting the oldest, the other's too, when
     * it is full (POST /api/v1/record/takeover?target=). 0, or -1 with err.
     * `user` for the operation log. */
    int  (*rec_takeover)(const char *id, const char *user, char *err, size_t cap);
    /* the estimated depth now (NULL: none in this build) */
    void (*rec_depth)(ui_rec_depth_t *out);

    /* RAID (Storage > RAID): raid_supported 0, or -1 with why; the levels
     * this system makes, mirror first; the arrays now. The changes are
     * jobs (their id, or < 0 with err): create of whole disks, formatted
     * and mounted; replace a member ("" the failed and missing ones) with
     * a disk, rebuilt onto; delete. */
    int  (*raid_supported)(char *why, size_t cap);
    int  (*raid_levels)(char out[][8], int max);
    int  (*raids)(ui_raid_t *out, int max);
    int  (*raid_create)(const char *level, const char *const *disks, int n, char *err, size_t cap);
    int  (*raid_replace)(const char *md, const char *member, const char *disk, char *err, size_t cap);
    int  (*raid_delete)(const char *md, char *err, size_t cap);

    /* disk maintenance: SMART (smart_read is a job; smart_get the last
     * read, 0, or -1 before one), self-tests (1 short, 2 extended, 0
     * abort), the surface scan (scan_start 0 started, > 0 a job that
     * starts it, < 0 with err; Write needs `confirm` = the disk's name,
     * which the page fills after its red button; flags UI_SCAN_*) */
    int  (*smart_read)(const char *disk, char *err, size_t cap);
    int  (*smart_get)(const char *disk, ui_smart_t *out);
    int  (*selftest)(const char *disk, int type, char *err, size_t cap);
    int  (*scan_start)(const char *disk, int mode, unsigned long long start, unsigned long long end,
                       unsigned block, const char *confirm, unsigned flags, char *err, size_t cap);
    int  (*scan_impact)(const char *disk, ui_scan_impact_t *out);   /* 0, -1 */
    void (*scan_get)(ui_scan_t *out);
    int  (*scan_pause)(int on);
    int  (*scan_stop)(void);

    /* time and name */
    void        (*time_get)(ui_time_t *t);
    int         (*zones)(void);                     /* how many named zones */
    const char *(*zone_name)(int i);
    const char *(*zone_tz)(int i);          /* its POSIX TZ string */
    int         (*tz_parse)(const char *posix, ui_tz_rule_t *r);
    int         (*tz_build)(const ui_tz_rule_t *r, char *out, size_t cap, char *err, size_t ecap);
    int         (*time_set)(const char *zone, const char *tz, int set_clock, long long t, char *err, size_t cap);
    int         (*ntp_set)(int enabled, const char *servers, int interval, char *err, size_t cap);
    int         (*ntp_sync)(void);
    void        (*hostname_get)(char *buf, size_t cap);
    int         (*hostname_set)(const char *name, char *err, size_t cap);

    /* accounts (users.h); errors name the field ("name", "password", ...) */
    unsigned           (*users_gen)(void);
    int                (*users)(ui_user_t *out, int max);
    int                (*groups)(ui_group_t *out, int max);
    const char *const *perm_names;  /* n_perms of them: bit i */
    int                n_perms;
    int (*user_add)(const char *name, const char *group, const char *pass, int enabled, char *field,
                    size_t fcap, char *err, size_t cap);
    /* group NULL, enabled < 0, pass NULL: unchanged */
    int (*user_update)(const char *name, const char *group, int enabled, const char *pass, char *field,
                       size_t fcap, char *err, size_t cap);
    int (*user_delete)(const char *name, char *err, size_t cap);
    int (*group_set)(const char *name, unsigned perms, int create, char *field, size_t fcap, char *err,
                     size_t cap);
    int (*group_delete)(const char *name, char *err, size_t cap);
    /* the plugins' rights: which there are, a group's (NULL: the system
     * account's), a user's; set all at once (0, or -1 with err). NULL: none */
    int (*rights)(ui_right_t *out, int max, const char *lang);
    int (*right_of)(const char *group, const char *right, int def);
    int (*right_user)(const char *user, const char *right, int def);
    int (*rights_set)(const ui_right_set_t *s, int n, char *err, size_t cap);
    /* the system account's password (root's, also the console and SSH
     * login), given its current one ("current" names it when wrong) */
    int (*system_password)(const char *current, const char *pass, char *field, size_t fcap, char *err,
                           size_t cap);

    /* the on-screen login: 1 with *perms, 0 wrong user or password, -1
     * when it cannot be checked (`why`) */
    int  (*login)(const char *name, const char *pass, unsigned *perms, char *why, size_t cap);
    /* the system account (api.user), which always logs in */
    void (*system_user)(char *buf, size_t cap);
    /* Exit: reboot (1) or power off (0), after vigild stops cleanly; 0, or
     * < 0 on a system vigild does not manage */
    int  (*power)(int reboot);
    /* UI_SERVER_*; NULL: not known in this build */
    void (*listening)(int server, ui_listen_t *out);

    /* firmware upgrade: the state, the online check's result (fw_check
     * starts one), the archives on the disks; fw_start (UI_FW_SRC_ONLINE:
     * "nightly", "latest" or a build id; UI_FW_SRC_FILE: a path) with
     * confirm 0 stops at UI_FW_READY for fw_confirm. 0, or < 0 with err. */
    void (*fw_status)(ui_fw_t *st);
    void (*fw_online)(ui_fw_online_t *o);
    int  (*fw_files)(ui_fw_file_t *out, int max, int *others);
    int  (*fw_check)(char *err, size_t cap);
    int  (*fw_start)(int source, const char *what, int wipe, int confirm, char *err, size_t cap);
    int  (*fw_confirm)(char *err, size_t cap);
    int  (*fw_cancel)(void);
    void (*fw_dismiss)(void);

    /* the scheduled reboot and the hardware watchdog now (NULL: not in
     * this build) */
    void (*maint)(ui_maint_t *m);

    /* P2P: camex on the image (1, with its path), each saved network's
     * client in their order (the count) */
    int  (*p2p_available)(char *path, size_t cap);
    int  (*p2p_states)(ui_p2p_state_t *out, int max);

    /* plugins: how many there are, themselves, who is connected through
     * them; plugin_save (0, or -1 with the field and why) switches one
     * (`enabled` -1: as it is) and takes `n` of its own settings by key;
     * plugin_press one of its buttons */
    int  (*plugin_count)(void);
    int  (*plugins)(ui_plugin_t *out, int max, const char *lang);
    int  (*plugin_clients)(ui_plugin_client_t *out, int max);
    int  (*plugin_save)(const char *id, int enabled, int n, const char *const *key, const char *const *value,
                        char *field, size_t fcap, char *err, size_t cap);
    int  (*plugin_press)(const char *id, const char *key);
    /* `text` as a QR code: its side, m[y * side + x] 1 where dark; 0: none */
    int  (*qr)(const char *text, unsigned char *m);

    /* RTMP: each saved push's state in their order (the count); what the
     * build has (rtmps://, the AAC encoder) */
    int  (*rtmp_states)(ui_rtmp_state_t *out, int max);
    void (*rtmp_caps)(int *tls, int *aac);

    /* LLDP now (NULL: not in this build) */
    void (*lldp)(ui_lldp_t *out);
} ui_mgmt_t;

/* ---- backup (backup.h, mgmt_backup.h) ------------------------------------------------ */

/* Times are UTC microseconds, cameras 1-based, streams 0 main, 1 sub.
 * Event types are the recording store's (1 motion .. 11 disk), as bits
 * 1u << type. */
#define UI_BAK_EV_TYPES 15
enum { UI_BAK_LAYOUT_FRAG, UI_BAK_LAYOUT_FASTSTART };
enum { UI_BAK_GAPS_KEEP, UI_BAK_GAPS_REMOVE, UI_BAK_GAPS_SPLIT };
enum { UI_BAK_QUEUED, UI_BAK_RUNNING, UI_BAK_DONE, UI_BAK_FAILED, UI_BAK_CANCELLED };
enum { UI_BAK_F_WAITING, UI_BAK_F_WRITING, UI_BAK_F_DONE, UI_BAK_F_FAILED, UI_BAK_F_EMPTY };

typedef struct {
    int                cam, stream;
    unsigned long long from_us, to_us, bytes;   /* bytes: an estimate */
    unsigned           events;
    int                event;           /* its segment recorded for an event; 0 continuous */
} ui_bak_row_t;

typedef struct {
    char               id[32], label[64], fs[16];
    unsigned long long total, avail;
    int                removable, usable;
    char               why[96];
} ui_bak_dest_t;

typedef struct {
    const ui_bak_row_t *rows;           /* the segments chosen */
    int                 n;
    unsigned            events;         /* 0: as they are; else only around these */
    int                 layout, gaps, eject;
    unsigned            split_mb;       /* files at most this large, MiB; 0 auto (under 4 GiB on vfat) */
    char                dest[32];
    char                user[32];       /* who asked ("" with the login off) */
} ui_bak_req_t;

typedef struct {
    unsigned           id;
    int                state;           /* UI_BAK_QUEUED .. */
    char               dest[32], label[64], msg[200];
    int                planned, n_files, files_done, files_failed, cur;     /* cur -1: none */
    unsigned long long total, done, cur_bytes, cur_est;
    unsigned           bps;
    long               eta;             /* s, -1 unknown */
    int                held, eject, ejected;
    long long          created, started, finished;
} ui_bak_job_t;

typedef struct {
    char               name[96];
    int                state;           /* UI_BAK_F_* */
    unsigned long long est, bytes;
} ui_bak_file_t;

#define UI_BAK_JOBS 16

/* A time-lapse (the core's lapse.h): `speed` times faster, or 0 and
 * `length_s` long; of the hours [day_a, day_b) of each day, minutes (the
 * same: all of it). */
typedef struct {
    int                cam, stream;
    unsigned long long from_us, to_us;
    int                day_a, day_b;
    double             speed, length_s;
} ui_lapse_t;

typedef struct {
    int                state;           /* 1 being looked up, 2 known, -1 not to be made (why) */
    double             recorded_s, speed, slowest, length_s;
    unsigned long long bytes;           /* an estimate */
    int                files;
    char               why[128];
} ui_lapse_info_t;

typedef struct {
    int (*available)(void);             /* there are recordings to back up (a store) */
    int (*faststart)(void);             /* classic MP4 (index first) can be made */
    /* Days of a month with video on any of `cams` (bit cam-1). 0, or -1. */
    int (*days)(uint64_t cams, int stream, int year, int month, uint32_t *mask);
    /* The segments (record.block) of `cams` in [from, to), at most `max`;
     * how many there are (may be more than max), or -1 (no recordings here). */
    int (*search)(uint64_t cams, int stream, unsigned long long from_us, unsigned long long to_us, unsigned events,
                  ui_bak_row_t *out, int max);
    int (*dests)(ui_bak_dest_t *out, int max);              /* usable first */
    int (*start)(const ui_bak_req_t *r, char *err, size_t cap);    /* the job's id, or < 0 with err */
    int (*jobs)(ui_bak_job_t *out, int max);                /* newest first */
    /* A job and up to `max` of its files from `first` (*n: copied); -1 when gone. */
    int (*job)(unsigned id, ui_bak_job_t *out, ui_bak_file_t *files, int first, int max, int *n);
    int (*cancel)(unsigned id);
    int (*forget)(unsigned id);
    /* What a time-lapse would be: asked for (what was asked before is
     * forgotten) and looked at; both at once, a thread reads the disk.
     * NULL: none here. lapse_start: as start. */
    void (*lapse_ask)(const ui_lapse_t *l);
    void (*lapse_get)(ui_lapse_info_t *out);
    int (*lapse_start)(const ui_lapse_t *l, const char *dest, const char *user, char *err, size_t cap);
    /* Unmount the disk of a destination: a management job (ui_mgmt_t.job). */
    int (*eject)(const char *dest, char *err, size_t cap);
} ui_vbackup_t;

/* ---- AI (detection set in the cameras, their events found again) ------------------- */

/* What a camera detects and how it is set (the core's detect.h): kinds
 * as UI_EV_* bits 0..5 (motion .. intrusion), sensitivities 0..100 on
 * the camera's steps, the motion grid (row r: bit c, column c from the
 * left), lines and fields in 0..UI_DET_COORD from the picture's top left. */
#define UI_DET_KINDS   6
#define UI_DET_GRID    32
#define UI_DET_LINES   4
#define UI_DET_FIELDS  4
#define UI_DET_PTS     8
#define UI_DET_COORD   10000
enum { UI_DET_OFF, UI_DET_IDLE, UI_DET_BUSY, UI_DET_READY, UI_DET_NONE, UI_DET_ERROR };
enum { UI_DIR_BOTH, UI_DIR_AB, UI_DIR_BA };

typedef struct {
    int x, y;
} ui_pt_t;

typedef struct {
    ui_pt_t a, b;
    int     dir;                    /* UI_DIR_* */
} ui_det_line_t;

typedef struct {
    int     n;
    ui_pt_t p[UI_DET_PTS];
} ui_det_field_t;

#define UI_DET_SOUNDS     16
#define UI_DET_REPEAT_MAX 3600
typedef struct {
    int  id;                        /* the camera's */
    char name[48];
} ui_det_sound_t;

typedef struct {
    int            state;           /* UI_DET_* */
    char           backend[8];      /* "netip", "onvif" */
    char           error[160];      /* why NONE or ERROR */
    /* what can be set here */
    unsigned       supported, switchable, sensitive;
    int            sens_step[UI_DET_KINDS];
    int            cols, rows;      /* 0: no grid here */
    int            max_lines, max_fields, line_dir, field_pts, max_shapes;
    /* how it is set */
    unsigned       enabled;
    int            sens[UI_DET_KINDS];      /* -1 not known */
    uint32_t       grid[UI_DET_GRID];
    int            n_lines;
    ui_det_line_t  lines[UI_DET_LINES];
    int            n_fields;
    ui_det_field_t fields[UI_DET_FIELDS];
    /* what the camera does itself on motion: what can be set, how it is */
    int            can_siren, can_repeat, can_light, can_traces;
    int            n_sounds;        /* 0: not chosen here */
    ui_det_sound_t sounds[UI_DET_SOUNDS];
    int            siren, sound, repeat, light, traces;     /* sound: its id; repeat: seconds, 0 once */
    /* the last write: 1 read back as written, 0 not (`mismatch`), -1 none */
    int            verified;
    char           mismatch[160];
    unsigned       gen;             /* moves with every result */
} ui_det_t;

/* A picture for the page, XRGB8888, owned by the model until
 * pictures_drop. */
typedef struct {
    int             w, h;
    const uint32_t *px;
} ui_pic_t;

/* An event found again: kinds are the store's (1 motion .. 10 other, as
 * UI_BAK_EV_TYPES), cameras 1-based, times Unix seconds. */
typedef struct {
    long long time;
    unsigned  dur_ms;               /* 0: not known */
    int       cam, type;
    int       recorded, from_log;
    char      snapshot[64];         /* its picture (a snapshot file's name); "" none */
    char      plate[32];            /* kind 12, a licence plate: as the screen draws it; "" */
    unsigned long long img;         /* the pictures the camera sent with it (ui_ai_t.image); 0 none */
    int       img_pics;             /* UI_AI_PIC_* among them */
    /* Where its detections were: how many boxes, the first UI_AI_EV_BOXES
     * (x, y, w, h in 255ths of the picture); 0 none. */
    int       n_boxes;
    unsigned char box[4][4];
} ui_ai_event_t;
#define UI_AI_EV_BOXES 4
/* What the live view's AI events lists: a person, a face, a vehicle, a
 * line crossed, an intrusion, a plate, an animal, loitering. Not plain
 * motion, nor what is no detection (video loss, an alarm input). */
#define UI_AI_FEED_TYPES (1u << 2 | 1u << 3 | 1u << 4 | 1u << 5 | 1u << 6 | 1u << 12 | 1u << 13 | 1u << 14)

/* An area of the picture, fractions from its top left. */
typedef struct {
    float x, y, w, h;
} ui_ai_area_t;

/* The activity grid (Heatmap): cells across and down; kinds. */
#define UI_AI_HEAT_W 32
#define UI_AI_HEAT_H 18
enum { UI_AI_HEAT_MOTION = 0, UI_AI_HEAT_PEOPLE, UI_AI_HEAT_VEHICLES, UI_AI_HEAT_ALL };

/* A licence plate found again: cameras 1-based, times Unix seconds, the
 * plate as the screen's font draws it (its Cyrillic look-alikes as Latin
 * letters: the font has no Cyrillic). */
typedef struct {
    long long time;
    int       cam;
    char      plate[32];
    char      country[8], kind[16];
    int       conf;                 /* 0..100; -1 not said */
    int       recorded;
    char      snapshot[64];         /* the picture taken as it was read; "" none */
    unsigned long long img;         /* the car and the plate the camera sent; 0 none */
    int       img_pics;
} ui_ai_plate_t;

/* A detection's pictures the camera sent (the images share): picture
 * keys "img:<id>:f" (the whole frame) and "img:<id>:t" (the target: the
 * plate, the person, the face; the car's close-up from OpenIPC majestic),
 * "img:<id>:p" (the plate cut out of the picture it was read in). */
enum { UI_AI_PIC_FULL = 1, UI_AI_PIC_TARGET = 2, UI_AI_PIC_PLATE = 4 };
typedef struct {
    unsigned long long id;
    long long time_ms;
    int       cam, type;            /* 1-based; the event kind (12 a plate) */
    int       pics;                 /* UI_AI_PIC_* */
    int       full_w, full_h, target_w, target_h;
    int       box_x, box_y, box_w, box_h;   /* the target in the frame, its pixels; box_w 0 none */
    int       conf;                 /* 0..100; -1 not said */
    char      color[8];             /* the plate's: "blue", ...; "" */
    char      plate[32];            /* as the screen draws it; "" */
    char      object[24], detect[32];
} ui_ai_image_t;

/* A tile of a camera's day (Day summary, day_sum.h): a person, vehicle,
 * face, plate, animal or loitering, its repeats folded in. Its picture's
 * key (ui_ai_t.picture) is made by the page: the camera's ("img:..."), a
 * snapshot's name, or the recording's ("rec:<cam>:<time>:<box>"), the
 * first two cut around the box ("crop:<box>:<key>"). */
typedef struct {
    long long time, last;           /* its first start, its last end */
    int       cam, type;            /* 1-based; the store's kind */
    int       events, recorded;
    int       has_box;
    unsigned char box[4];           /* where it first was, 255ths: x, y, w, h */
    unsigned long long img;
    int       img_pics;
    char      snapshot[64];
    long long pic_time;             /* the moment its picture is of */
    char      plate[32];
} ui_ai_tile_t;
#define UI_AI_TILES 1000

/* A face found again by likeness (Face search, face_emb.h). */
typedef struct {
    long long time_ms;
    int       cam;                  /* 1-based */
    int       sim;                  /* cosine x 1000 */
    unsigned long long img;         /* its pictures (the images share); 0 none */
    int       img_pics;
} ui_ai_face_t;

#define UI_AI_BUCKETS 96
#define UI_AI_CAMS    36            /* = ai_events.h's AI_CAMS (cameras the recorder records) */
typedef struct {
    int       n_buckets, bucket_s;
    long long start[UI_AI_BUCKETS + 1];
    unsigned  by_bucket[UI_AI_BUCKETS][UI_BAK_EV_TYPES];
    unsigned  by_cam[UI_AI_CAMS + 1][UI_BAK_EV_TYPES];  /* [cam 1..UI_AI_CAMS][type] */
    unsigned  by_hod[24][UI_BAK_EV_TYPES];              /* by the local hour of the day */
    unsigned  total[UI_BAK_EV_TYPES];
    unsigned  events;
} ui_ai_stats_t;

/* Lost things (AI > Lost things; docs/recording.md "Lost things"): when
 * did a thing go, searched in one camera's recording for a box drawn on
 * its picture. */
#define UI_LOST_MAX 12
enum { UI_LOST_IDLE, UI_LOST_RUNNING, UI_LOST_DONE, UI_LOST_FAILED, UI_LOST_CANCELLED };
enum { UI_LOST_GONE = 1, UI_LOST_BACK, UI_LOST_DAYNIGHT };
typedef struct {
    int       state;                    /* UI_LOST_* */
    int       ch;                       /* 0-based */
    char      box[12];                  /* x, y, w, h as 8 hex digits of 0..255 of the picture */
    char      phase[12];                /* "reference", "scan", "refine" */
    int       done, total;
    long long from_ms, to_ms;
    char      err[96];
    int       n;
    struct {
        int       kind;                 /* UI_LOST_GONE, ... */
        long long before_ms, after_ms;  /* the last picture as it was, the first as it became */
        int       gap, night;
    } c[UI_LOST_MAX];
} ui_lost_t;

typedef struct {
    /* The camera of channel `ch` (0-based) read again, or `want` written
     * to it (only from Save, after the user said yes): queued, the
     * outcome in det_get (state UI_DET_BUSY meanwhile). 0, or -1. */
    int  (*det_read)(int ch);
    int  (*det_write)(int ch, const ui_det_t *want);
    void (*det_get)(int ch, ui_det_t *out);
    /* A picture: key "live:<ch>" (the camera's picture now, else the
     * decoder's), a snapshot file's name, or "img:<id>:f" / "img:<id>:t"
     * (a detection's frame or target, ui_ai_image_t), "rec:<cam>:<time>:<box
     * as 8 hex digits, or all>" (a recording's picture around the box,
     * made and cached by the app) or "crop:<box>:<key>" (key's picture
     * cut around the box, ui_ai_tile_t), at most max_w x max_h. 1 with
     * `out`, 0 still coming (ask again), -1 none to be had. */
    int  (*picture)(const char *key, int max_w, int max_h, ui_pic_t *out);
    /* Every picture given is forgotten (none of them is shown any more). */
    void (*pictures_drop)(void);
    /* The live view's AI events: `picture` with a store of its own (those
     * keys, and "now:<ch>:<anything>": the decoder's picture as it is
     * asked for), and all but `keys` forgotten. */
    int  (*feed_picture)(const char *key, int max_w, int max_h, ui_pic_t *out);
    void (*feed_keep)(const char *const *keys, int n);
    /* How many detections (UI_AI_FEED_TYPES) the cameras have reported
     * since the start: moves when there is one to look for. */
    unsigned (*detections)(void);
    /* Events of `cams` (bit cam-1; 0 every one) and `types` (bit type; 0
     * every kind) that began in [from, to), newest first, the first `max`;
     * how many there are, or -1. */
    int  (*search)(uint64_t cams, unsigned types, long long from, long long to, ui_ai_event_t *out, int max);
    /* The same, only the events with a box overlapping `area` (NULL: any). */
    int  (*search_area)(uint64_t cams, unsigned types, long long from, long long to, const ui_ai_area_t *area,
                        ui_ai_event_t *out, int max);
    /* Channel `ch`'s (0-based) activity grid over [from, to): kind
     * UI_AI_HEAT_*, cells[UI_AI_HEAT_W * UI_AI_HEAT_H] (row by row from the
     * top left: seconds something was there). 1 with them, 0 with only
     * what RAM holds (no grid kept: no recording disk), -1. NULL: none in
     * this build. */
    int  (*heatmap)(int ch, long long from, long long to, int kind, unsigned *cells);
    /* Licence plates of `cams` read in [from, to) whose text holds `match`
     * (case, spaces and the Latin and Cyrillic look-alikes do not count;
     * '?' any one character; "" every plate), newest first, the first
     * `max`; how many there are, or -1. NULL: none in this build. */
    int  (*plates)(uint64_t cams, const char *match, long long from, long long to, ui_ai_plate_t *out, int max);
    /* Channel `ch`'s (0-based) day [from, to) as tiles (day_sum.h),
     * repeats within `gap_s` folded, oldest first, the first `max`; how
     * many, or -1; *events the events they were made of. NULL: none in
     * this build. */
    int  (*summary)(int ch, long long from, long long to, int gap_s, ui_ai_tile_t *out, int max, int *events);
    /* Faces' likeness here (a face-recognition model): 1, else 0 with
     * `why`. NULL: none in this build. */
    int  (*face_ready)(char *why, size_t cap);
    /* Faces like the one of camera `cam` (1-based) kept at `time_ms` (a
     * face event's picture's, ui_ai_image_t.time_ms), found in [from, to),
     * at least `min` alike (cosine x 1000), newest first, the first `max`:
     * how many, -1 (no recording disk), -2 (no likeness kept of that face). */
    int  (*face_search)(int cam, long long time_ms, long long from, long long to, int min, ui_ai_face_t *out, int max);
    /* Their counts in buckets of bucket_s (3600, or 86400 from local
     * midnights). 0, or -1. */
    int  (*stats)(uint64_t cams, long long from, long long to, int bucket_s, ui_ai_stats_t *out);
    /* What detection `id` (an event's img) says, its pictures' sizes and
     * box. 0, or -1. NULL: no images share in this build. */
    int  (*image)(unsigned long long id, ui_ai_image_t *out);
    /* Play channel `ch` from `t` (Unix s): PLAYBACK (ui_play_open); NULL:
     * no playback screen in this build (the page says so). */
    void (*play)(int ch, long long t);
    /* A long question off the UI thread (searches, counts, the heatmap,
     * a summary, faces: seconds on a busy recorder's slow disk, the
     * screen standing still meanwhile): run(arg) on the jobs' worker, one
     * at a time, in order. A job number (> 0), or -1 (none free: run it
     * in place). NULL: no worker in this build. */
    int  (*job_start)(int (*run)(void *arg), void *arg, void (*drop)(void *arg));
    /* 1 done (*rc run's answer; the job forgotten, arg the caller's
     * again), 0 not yet (*pct how far, 0..100, or -1 not known), -1 no
     * such job. */
    int  (*job_poll)(int id, int *rc, int *pct);
    /* Not wanted any more: a count stops at its next day; drop(arg) when
     * it ends (on the worker; at once when it had). */
    void (*job_cancel)(int id);
    /* A recording's whole picture to find a moment in (Lost things): camera
     * `cam` (1-based) at `t` (Unix s; its first keyframe from there, within
     * 10 s), at most max_w x max_h, decoded off this thread. Asked: a
     * number; the one asked before is forgotten. frame_get: 1 with `out`
     * (kept until the next 1 or frame_drop), 0 still coming, -1 none (with
     * `why`: nothing recorded then, no decoder). NULL: none in this build. */
    int  (*frame_ask)(int cam, long long t, int max_w, int max_h);
    /* Camera `cam`'s (1-based) recorded spans in [from, to) (Unix s),
     * either stream, as from, to pairs into out[2 * max]: how many, or -1
     * (no recording disk). Reads the store: from the jobs' worker. */
    int  (*spans)(int cam, long long from, long long to, long long *out, int max);
    int  (*frame_get)(int id, ui_pic_t *out, char *why, size_t cap);
    void (*frame_drop)(void);
    /* Lost things: camera `cam`'s (1-based) recording searched from `from`
     * to `to` (Unix s) for when `box` (fractions of the picture), drawn on
     * its picture at `at`, changed. 0, or -1 with `err` (one runs already,
     * no decoder for recordings). The search goes on in vigild; status and
     * cancel as named. NULL: none in this build. */
    int  (*lost_start)(int cam, const ui_ai_area_t *box, long long at, long long from, long long to, char *err,
                       size_t cap);
    void (*lost_status)(ui_lost_t *out);
    void (*lost_cancel)(void);
} ui_ai_t;

/* ---- a camera's own settings (Channels -> Camera settings) --------------------------- */

/* As the core has them (camset.h, the same layout: ui_cam_bridge.c checks
 * it): what the camera offers, in its own units, and how it is set. */
#define UI_CS_STREAMS 2
#define UI_CS_RES_MAX 32
#define UI_CS_NAME    64
#define UI_CS_REFUSED 4
enum { UI_CS_PART_IMAGE = 1u, UI_CS_PART_ENC = 2u, UI_CS_PART_OSD = 4u, UI_CS_PART_LIGHT = 8u, UI_CS_PART_PARAM = 16u,
       UI_CS_PART_MASKS = 32u, UI_CS_PART_ROI = 64u, UI_CS_PART_TEXTS = 128u };
enum { UI_CS_OFF, UI_CS_IDLE, UI_CS_BUSY, UI_CS_READY, UI_CS_NONE, UI_CS_ERROR };
enum { UI_DN_AUTO, UI_DN_DAY, UI_DN_NIGHT, UI_DN_SMART, UI_DN_WHITE, UI_DN_IR, UI_DN_PLATE, UI_DN_N };
enum { UI_CODEC_H264, UI_CODEC_H264P, UI_CODEC_H265, UI_CODEC_H265P, UI_CODEC_H265PP, UI_CODEC_N };
enum { UI_CS_EN_NONE, UI_CS_EN_FIXED, UI_CS_EN_SET };   /* a stream's switch: none, always on, can be set */
enum { UI_RC_CBR, UI_RC_VBR, UI_RC_N };
enum { UI_PROF_BASELINE, UI_PROF_MAIN, UI_PROF_HIGH, UI_PROF_N };
enum { UI_CSPOS_UL, UI_CSPOS_UR, UI_CSPOS_LL, UI_CSPOS_LR, UI_CSPOS_CUSTOM, UI_CSPOS_N };

typedef struct {
    int min, max;                   /* min > max: not offered */
} ui_range_t;

typedef struct {
    ui_range_t brightness, contrast, saturation, sharpness, hue, wdr_level;
    unsigned   daynight;            /* UI_DN_* bits */
    int        mirror, flip, rotate_only, wdr;
} ui_cs_image_caps_t;

typedef struct {
    int brightness, contrast, saturation, sharpness, hue;
    int daynight, mirror, flip, wdr, wdr_level;
} ui_cs_image_t;

typedef struct {
    int  w, h;                      /* 0x0: the camera names it only */
    char name[16];
} ui_cs_res_t;

typedef struct {
    int         present;
    int         enable, audio;      /* UI_CS_EN_*; its sound can be switched */
    unsigned    codecs;             /* UI_CODEC_* bits */
    int         n_res;
    ui_cs_res_t res[UI_CS_RES_MAX];
    unsigned    with_main[UI_CS_RES_MAX];   /* the sub's res[] that go with the main's; 0 all */
    ui_range_t  fps, bitrate, gop, quality;
    int         gop_secs;           /* GOP in seconds, else frames */
    unsigned    rcs;                /* UI_RC_* bits */
    unsigned    profiles[UI_CODEC_N];   /* of H.264 and H.265 (codec_profiles) */
} ui_cs_stream_caps_t;

typedef struct {
    int         on, audio;
    int         codec;
    ui_cs_res_t res;
    int         fps, bitrate, rc, gop, profile, quality;
} ui_cs_stream_t;

typedef struct {
    int      name_len, name_switch, time_switch;
    unsigned positions;             /* UI_CSPOS_* bits */
} ui_cs_osd_caps_t;

typedef struct {
    int on, pos, x, y;
} ui_cs_osd_item_t;

typedef struct {
    char             name[UI_CS_NAME];
    ui_cs_osd_item_t title, time;
} ui_cs_osd_t;

/* Lines of text beside the name: "" none, those there are first. */
#define UI_CS_TEXTS 4
typedef struct {
    int      max, len;              /* how many, of how many bytes; 0 none */
    unsigned positions;             /* UI_CSPOS_* bits */
} ui_cs_texts_caps_t;

typedef struct {
    struct {
        char s[UI_CS_NAME];
        int  pos;                   /* UI_CSPOS_* */
    } t[UI_CS_TEXTS];
} ui_cs_texts_t;

/* Rectangles on the picture: the privacy masks, the regions of interest. */
#define UI_CS_AREAS 8
#define UI_CS_COORD 10000
typedef struct {
    int        max;                 /* 0: the camera has none */
    ui_range_t level;               /* regions: how much better */
} ui_cs_areas_caps_t;

typedef struct {
    int x, y, w, h, level;          /* 0..UI_CS_COORD from the top left */
} ui_cs_area_t;

typedef struct {
    int          n;
    ui_cs_area_t a[UI_CS_AREAS];
} ui_cs_areas_t;

/* Light and parameters (camset.h, CS_X_*: the same order). */
enum {
    UI_CSX_WHITE, UI_CSX_WHITE_FROM, UI_CSX_WHITE_TO, UI_CSX_WHITE_LEVEL, UI_CSX_WHITE_SECS, UI_CSX_WHITE_SENS,
    UI_CSX_WHITE_HOURS, UI_CSX_BACKLIGHT, UI_CSX_OVEREXPOSURE, UI_CSX_HIGHLIGHT, UI_CSX_IRCUT, UI_CSX_IRCUT_SWAP,
    UI_CSX_DN_SWITCH, UI_CSX_DAY_FROM, UI_CSX_DAY_TO, UI_CSX_DN_SENS, UI_CSX_SPECIAL_NIGHT, UI_CSX_DN_LEVEL,
    UI_CSX_EXPOSURE, UI_CSX_EXP_MIN, UI_CSX_EXP_MAX, UI_CSX_EXP_LEVEL, UI_CSX_AE_SPEED, UI_CSX_METERING, UI_CSX_AGC,
    UI_CSX_GAIN, UI_CSX_SLOW, UI_CSX_IRIS, UI_CSX_WB, UI_CSX_FLICKER, UI_CSX_NR_DAY, UI_CSX_NR_NIGHT, UI_CSX_DEFOG,
    UI_CSX_DEFOG_LEVEL, UI_CSX_DIS, UI_CSX_LDC, UI_CSX_LOW_LIGHT, UI_CSX_CORRIDOR, UI_CSX_STYLE,
    UI_CSX_VOLUME, UI_CSX_LIGHTS, UI_CSX_WDR_LEVEL, UI_CSX_MAINS, UI_CSX_NR,
    UI_CSX_N
};
enum { UI_WHITE_AUTO, UI_WHITE_ON, UI_WHITE_TIMER, UI_WHITE_OFF, UI_WHITE_SMART, UI_WHITE_MOOD, UI_WHITE_MUSIC, UI_WHITE_N };
#define UI_CS_SHUTTERS 32
typedef struct {
    ui_range_t r[UI_CSX_N];         /* min > max: not offered (every kind) */
    unsigned   opts[UI_CSX_N];      /* a choice's bits */
    int        n_fixed, n_shutters; /* the exposure's own; its limits' too */
    int        shutter[UI_CS_SHUTTERS]; /* us */
} ui_cs_x_caps_t;

typedef struct {
    int v[UI_CSX_N];
} ui_cs_x_t;

typedef struct {
    ui_cs_image_caps_t  image;
    ui_cs_stream_caps_t stream[UI_CS_STREAMS];
    ui_cs_osd_caps_t    osd;
    ui_cs_x_caps_t      x;
    ui_cs_areas_caps_t  masks, roi;
    ui_cs_texts_caps_t  texts;
    long long           power;      /* pixels a second its streams share; 0 not said */
    int                 vbr_fps;
} ui_cs_caps_t;

typedef struct {
    ui_cs_image_t  image;
    ui_cs_stream_t stream[UI_CS_STREAMS];
    ui_cs_osd_t    osd;
    ui_cs_x_t      x;
    ui_cs_areas_t  masks, roi;
    ui_cs_texts_t  texts;
} ui_cs_set_t;

typedef struct {
    int          state;             /* UI_CS_* */
    char         backend[8][8];     /* per part: "netip", "onvif", "" */
    ui_cs_caps_t caps;
    ui_cs_set_t  set;
    char         error[160];
    /* the last write: the parts written, what the camera refused, whether
     * it reads back as written (1, 0 `mismatch`, -1 no write) */
    unsigned     written;
    int          n_refused;
    char         refused[UI_CS_REFUSED][160];
    int          verified;
    char         mismatch[256];
    int          restarting;        /* the camera restarts to put it in force */
    unsigned     gen;               /* moves with every result */
} ui_cs_t;

/* What a camera is, its own log, a newer firmware for it, a reboot, its
 * maker's settings again (cam_maint.h, the same layout). */
enum { UI_CM_INFO = 1, UI_CM_LOG, UI_CM_UPDATE, UI_CM_REBOOT, UI_CM_DEFAULTS };
enum { UI_CM_IDLE, UI_CM_BUSY, UI_CM_DONE, UI_CM_FAILED };
typedef struct {
    char model[64], hardware[64], firmware[80], built[32], serial[48];
    char mac[24], ip[48];
    char time[24];                  /* "YYYY-MM-DD HH:MM:SS" */
    long long run_min;              /* -1 not said */
} ui_cm_info_t;

typedef struct {
    char time[20], type[24], user[24], text[128];
} ui_cm_log_t;

typedef struct {
    int       newer;
    char      version[96], date[32], notes[512];
    long long size;                 /* bytes, 0 not said */
} ui_cm_update_t;

typedef struct {
    unsigned       id;
    int            ch, what, state;
    char           error[160];
    ui_cm_info_t   info;
    ui_cm_update_t update;
    int            n_log;
} ui_cm_t;

typedef struct {
    /* Read channel `ch`'s (0-based) camera again, or write the parts
     * `parts` (UI_CS_PART_*) of `want` to it (only from Save): queued, the outcome in get (state UI_CS_BUSY
     * meanwhile). 0, or -1. */
    int  (*read)(int ch);
    int  (*write)(int ch, unsigned parts, const ui_cs_set_t *base, const ui_cs_set_t *want);   /* what differs of the two */
    void (*get)(int ch, ui_cs_t *out);
    /* What an encoding setting leaves of the others (camset.h, "what one
     * encoding setting leaves"): stream `st`'s highest frame rate, its
     * resolutions (bits), its profiles; whether its quality sets its
     * bitrate; and `s` made to hold together after `st` was changed. */
    int      (*fps_max)(const ui_cs_caps_t *c, const ui_cs_set_t *s, int st);
    unsigned (*res_ok)(const ui_cs_caps_t *c, const ui_cs_set_t *s, int st);
    unsigned (*codec_profiles)(const ui_cs_caps_t *c, const ui_cs_set_t *s, int st);
    int      (*rate_by_quality)(const ui_cs_caps_t *c, const ui_cs_set_t *s, int st);
    void     (*fit)(const ui_cs_caps_t *c, const ui_cs_set_t *cur, ui_cs_set_t *s, int st);
    /* UI_CM_* asked of the camera (the log of `days` days): its id, 0
     * when it cannot be; how it is going; the log's lines from `from`,
     * newest first; nobody looks any more. */
    unsigned (*maint)(int ch, int what, int days);
    void     (*maint_get)(ui_cm_t *out);
    int      (*maint_log)(int from, ui_cm_log_t *out, int max);
    void     (*maint_forget)(void);
} ui_camset_t;

/* ---- Operation -> Status ------------------------------------------------------------ */

/* What the box is doing now and over the last 10 minutes: vigild samples
 * it every UI_STAT_MS from its start, off the UI thread, so the graphs are
 * full when the page opens. A graph is up to UI_STAT_N samples, oldest
 * first, the newest the figure beside it; UI_STAT_NONE where a sample was
 * not known (no sensor yet, a disk not there then). */
#define UI_STAT_N        300
#define UI_STAT_MS       2000
#define UI_STAT_NONE     INT32_MIN
#define UI_STAT_DISKS    6
#define UI_STAT_IFS      8
#define UI_STAT_TARGETS  4
#define UI_STAT_SHARES   8

typedef struct {
    int     n;
    int32_t v[UI_STAT_N];
} ui_hist_t;

/* A disk. One that holds a recording pool
 * (docs/recording.md) is full by design, its space taken up front: `pool`
 * says so, and `size` and `used` are then the pool's (its chunks holding
 * video), not the filesystem's. */
typedef struct {
    char name[32];                  /* "sda" */
    char what[48];                  /* its model */
    int  pool;
    int  usb;
    unsigned long long size, used;  /* bytes; size 0: not mounted (no filesystem to measure) */
    int  health;                    /* UI_SMART_*: the last SMART read's verdict; -1 never read */
    int  temp;                      /* C, from that read; -1 */
    char state[24];                 /* "" fine; "read-only", "offline", "not mounted", "error" */
    int  fault;                     /* that state is a failure */
    ui_hist_t wr, rd;               /* KiB/s written, read */
} ui_stat_disk_t;

typedef struct {
    char name[16];                  /* "eth0" */
    unsigned long long rx, tx;      /* bytes/s now */
    ui_hist_t rx_h, tx_h;           /* kbit/s */
} ui_stat_if_t;

/* A network share (Storage -> Network Storage's). Its room matters unless
 * a recording pool is on it (`pool`: size and used are then the pool's). */
typedef struct {
    char name[24];
    int  mounted, pool;
    unsigned long long size, used;  /* bytes; size 0: not known (not mounted, or not looked at yet) */
} ui_stat_share_t;

/* A recording target (Storage -> Disk Manager's). */
typedef struct {
    char id[24];
    char state[24];                 /* "recording", "ready", "read-only", "offline", "waiting for disk", "error" */
    int  fault;
    long long oldest;               /* its oldest video, Unix seconds; 0 none */
    unsigned long long rate;        /* bytes/s written (10 s average) */
    unsigned chunks, used;          /* the pool's chunks, those holding video */
    ui_hist_t rate_h;               /* kbit/s */
} ui_stat_target_t;

typedef struct {
    long long now;                  /* when sampled (Unix seconds) */
    int  load;                      /* CPU, every core: tenths of a percent; -1 */
    int  temp;                      /* the SoC's, C; UI_STAT_NONE: no sensor */
    ui_hist_t load_h, temp_h;
    unsigned long long mem_total, mem_used;     /* bytes */
    long long heap_total, heap_free;            /* the decoders' media heap, bytes; -1 none */
    ui_hist_t mem_h, heap_h;        /* RAM and heap used, permille */
    int  n_disks;
    ui_stat_disk_t disk[UI_STAT_DISKS];
    int  n_ifs;
    ui_stat_if_t ifs[UI_STAT_IFS];
    ui_hist_t in_h;                 /* what the cameras bring in, kbit/s */
    int  n_targets;
    ui_stat_target_t target[UI_STAT_TARGETS];
    unsigned long long rec_rate;    /* bytes/s written, every target */
    /* The event images' share (the cameras' AI pictures): ready, what it
     * holds and may hold (bytes), its detections. */
    int  img_ready;
    unsigned long long img_used, img_limit;
    unsigned img_count;
    ui_hist_t rec_h;                /* kbit/s */
    int  dec_open, dec_max;         /* decoders; dec_max 0: not known */
    int  npu, npu_pct;              /* the recorder's detection engine (recdet.h): there is one, its use % */
    ui_hist_t dec_h;
    int  alarms;                    /* active now, not acknowledged */
    ui_hist_t alarm_h;
    long long uptime, running;      /* s: the system's, vigild's */
    int  n_shares;
    ui_stat_share_t share[UI_STAT_SHARES];
    ui_hist_t share_h;              /* shares mounted */
    int  p2p_set, p2p_up;           /* P2P networks enabled, and connected */
} ui_status_t;
/* ---- Channels: a camera's link and a device's picture ------------------------------ */

/* Channels -> Diag: a camera's link probed once a second (the app's
 * worker), the last UI_DIAG_HIST probes and what they come to. */
#define UI_DIAG_HIST 120
typedef struct {
    int      running;
    char     method[40];            /* "ICMP echo", "TCP connect to port 554" */
    char     note[96];              /* why that way ("no ICMP socket here: ..."); "" */
    char     target[64];            /* the address probed */
    char     error[96];             /* the last probe's failure; "" */
    int      sent, lost;            /* over the window */
    int      min_us, avg_us, max_us, jitter_us;     /* -1: none yet */
    int      loss_permille;
    int      n;                     /* rtt_us[0..n): oldest first, -1 lost */
    int32_t  rtt_us[UI_DIAG_HIST];
    unsigned gen;                   /* moves with every probe */
} ui_diag_t;

/* Channels -> Preview: a device found by a search, its picture now and
 * again (the app's worker), with the credentials Add would use. */
enum { UI_PREVIEW_OFF = 0, UI_PREVIEW_WAIT, UI_PREVIEW_LIVE, UI_PREVIEW_FAILED };
typedef struct {
    int      state;                 /* UI_PREVIEW_* */
    char     how[40];               /* "NETIP snapshot", "ONVIF snapshot", ... */
    char     msg[96];               /* WAIT: what it does; FAILED: why */
    unsigned frames;                /* pictures so far */
    unsigned gen;                   /* moves with every picture */
    int      w, h;                  /* the newest picture's */
} ui_preview_t;

/* ---- the recorder's Mode (Operation > Mode) ----------------------------------------- */

/* What a channel can do (the core's CHMODE_CAP_*): an IP camera the
 * first five, an analog input the last two where its decoder chip can. */
enum {
    UI_CAP_ANALYTICS = 1u << 0,         /* the camera's AI: people, vehicles, plates */
    UI_CAP_CAMSET = 1u << 1,            /* the camera's own settings */
    UI_CAP_PTZ = 1u << 2,
    UI_CAP_TALK = 1u << 3,
    UI_CAP_CAM_EVENTS = 1u << 4,        /* events the camera reports */
    UI_CAP_COAX = 1u << 5,              /* its controls up the coax (UTC) */
    UI_CAP_PICTURE = 1u << 6,           /* its picture in the decoder chip (Color) */
    UI_CAP_SIGNAL = 1u << 7,            /* its signal kind in the decoder chip (the tile's plate) */
};

#define UI_MODE_ROWS 96
#define UI_MODE_COLS 16
#define UI_NVR_KINDS 5                  /* detection, plates, face detection, loitering, face search */
#define UI_NVR_RES   5
#define UI_NVR_PLAYS 8                  /* the playback counts offered: 1, 4, 9, ... */

typedef struct {
    char id[40];                        /* "4x720p+2xip1080p" */
    char name[48];                      /* "4x720P + 2xIP 1080P", "8 channels" */
    int  cells[UI_MODE_COLS];           /* channels of each column; 0: none */
    int  verified;                      /* run on a board */
    int  current;                       /* the mode in force */
    int  no_zero;                       /* the zero channel's stream (on) does not fit beside it */
    int  fps;                           /* the analog inputs' rate, capped below 25 past the encoder; 0: none */
    /* An NVR's trade (ui_mode_cat_t.nvr): the row at the picture size and
     * local display chosen above the table. */
    int      nvr_fits;                  /* its decoders fit the video memory */
    char     nvr_why[120];              /* ... else why not */
    int      kind_fits[UI_NVR_KINDS];   /* each kind of analytics (ui_mode_cat_t.kinds) */
    char     kind_why[UI_NVR_KINDS][96];
    int      analysed;                  /* channels analysed, every kind that fits counted */
    unsigned look_ms;                   /* each looked at every so many ms */
    unsigned left_mb, dec_mb;           /* video memory: the analytics', the decoders' */
    char     dec_note[120];             /* what sets dec_mb, where not the tiles ("full screen and ...") */
    char     rate_note[160];            /* near a measured rate limit: which ("" none) */
    char     play_note[120];            /* the playback chosen plays keyframes ("" every picture) */
    int      play_subs;                 /* cameras played at once from their sub-streams in this row */
    int      in_force_count;            /* the mode in force's channels (at another size or display) */
} ui_mode_row_t;

typedef struct {
    int  dvr;                           /* analog inputs: a table; else channel counts */
    int  n_cols;
    char cols[UI_MODE_COLS][16];        /* "1080P", "720P", "IP 1080P"; an NVR's: "IP" */
    int  n_rows;
    ui_mode_row_t rows[UI_MODE_ROWS];
    char current[40], current_name[48]; /* the mode in force */
    int  chosen;                        /* 0: none chosen, the platform's own */
    int  restart;                       /* applying reboots the recorder (else vigild just applies it) */
    /* The split in force is short of the mode with the zero channel's
     * stream (when it is on) or what an NVR's cameras send: applying the mode in force again changes the
     * split (zero_note says to what); "" otherwise. */
    int  resplit;
    char zero_note[240];
    /* An NVR's trade (nvr_budget.h): the picture sizes the decoder takes
     * and the displays, above the table; the rows at those chosen. */
    int  nvr;
    int  n_res;
    char res[UI_NVR_RES][8];            /* keys: "2mp", ... */
    char res_name[UI_NVR_RES][8];       /* "2MP", ... */
    char res_now[8], disp_now[8];       /* in force ("" none chosen; "live", "menus", "none") */
    char res_sel[8], disp_sel[8];       /* the rows' */
    /* The playback the rows count (nvr_row_play): main streams at once,
     * the counts offered (those some row fits), in force and chosen. */
    int  n_play;
    int  play[UI_NVR_PLAYS];
    int  play_now, play_sel;
    int  pending;                       /* the trade saved waits for the reboot (nvr_boot_pending) */
    char kinds[UI_NVR_KINDS][20];       /* "Detection", "Plates", ... */
    unsigned video_mb;
    /* The recorder has an analytics engine: the kinds' columns. Without
     * one (a SigmaStar's), the rows are the channels and the decoders'
     * memory alone, said once. */
    int  analytics;
    int  estimated;                     /* the board's figures are the SDK's sizing, not measured */
    int  no_decoder;                    /* no decoder at all: nothing decoded in any row */
} ui_mode_cat_t;

#define UI_MODE_DROPPED 16
typedef struct {
    int      moved;                     /* IP cameras that change their number */
    char     moves[160];                /* "CAM1-CAM2 become CAM5-CAM6" */
    int      n_dropped;
    char     dropped[UI_MODE_DROPPED][48];  /* "CAM7 Yard": IP cameras that do not fit */
    unsigned mmz_mb, os_mb;             /* the memory split it sets (0: none) */
} ui_mode_plan_t;

typedef struct {
    int (*catalogue)(ui_mode_cat_t *out);
    /* An NVR's table at picture size `res` and local display `disp`
     * (keys; NULL: those in force), as catalogue fills it. May be NULL. */
    int (*catalogue_nvr)(const char *res, const char *disp, int play, ui_mode_cat_t *out);
    /* Apply `id` with picture size `res`, display `disp` and `play` main
     * streams at once (0: kept) (as apply). */
    int (*apply_nvr)(const char *id, const char *res, const char *disp, int play, char *msg, size_t cap);
    /* What applying `id` would do: 0, or -1 with `err`. */
    int (*plan)(const char *id, ui_mode_plan_t *out, char *err, size_t cap);
    /* Start applying it, away from the UI thread (it writes the U-Boot
     * environment and the configuration, seconds): 0 started, or -1 with
     * `msg` (another is under way, no such mode). */
    int (*apply)(const char *id, char *msg, size_t cap);
    /* Its outcome: 1 still under way; 0 applied (the recorder reboots;
     * `msg` may say otherwise); -1 not, with `msg`. Reported once. */
    int (*apply_poll)(char *msg, size_t cap);
    /* vigild set the memory split the mode in force needs at start and
     * restarts for it in a moment (mode.auto_split): 1, once, with the
     * mode's name, for the notice; else 0. May be NULL. */
    int (*auto_split)(char *mode, size_t cap);
} ui_modes_t;

typedef struct ui_model {
    /* platform */
    const char *role;           /* "NVR" / "DVR" */
    char        max_res[8];     /* the Mode's largest picture decoded, "8MP" ("" none chosen) */
    unsigned    max_res_w, max_res_h;   /* ... its size (a main stream of more pixels: over it) */
    int         menus_only;     /* the Mode's local display: the menus only, no camera decoded here */
    int         channels;       /* tiles the platform can show */
    int         fixed_tiles;    /* no layouts, no full screen */
    unsigned    max_in_kbps;    /* the chip's rated incoming bandwidth, kbit/s; 0: not known */

    /* live view */
    void   (*chan_status)(int idx, ui_chan_t *st);
    int    (*next_event)(ui_event_t *ev);           /* 1 and `ev`, 0 when none */
    /* Show channel i in tiles[i] (screen pixels; w == 0: hidden), n == channels. */
    void   (*show_tiles)(const ui_rect_t *tiles, int n);
    /* Digital zoom: channel i's tile shows part `z` of what it shows at
     * 1x (ui_zoom.h: UI_ZOOM_ONE units of the tile), NULL 1x; the display
     * alone (hal_display_set_zoom). NULL: the platform cannot crop, no
     * zoom offered. */
    void   (*zoom)(int ch, const ui_rect_t *z);
    /* 1 while channel ch's tile shows no settled picture yet after
     * show_tiles (another stream taking over, the picture changing shape):
     * the live view covers the tile meanwhile. NULL: never. */
    int    (*settling)(int ch);
    time_t (*now)(void);
    /* A snapshot of channel `ch` (0-based) kept in the snapshot directory,
     * taken off the UI thread: the request's id, or -1 (busy); then how it
     * went: 0 still to come, 1 kept (`msg`: the file), -1 failed (`msg`:
     * why). NULL: no snapshots. */
    int    (*snapshot)(int ch);
    int    (*snapshot_result)(int id, char *msg, size_t cap);

    /* settings */
    const ui_section_t *sections;
    int                 n_sections;
    unsigned (*config_generation)(void);
    int      (*item_count)(int sec);
    /* Field `field` of item `item` (-1 for an object section) as text. */
    void     (*get_value)(int sec, int item, int field, char *buf, size_t cap);
    /* Replace section `sec` with `values` (n_items x n_fields strings, item
     * by item; n_items is ignored for an object section) through the
     * configuration store, as PUT /api/v1/config/<section> does, but only
     * if the settings are still generation `gen` (the one the values were
     * read from). `origin[k]` is the stored item that item k was read from
     * (-1: new; NULL for an object section): an unchanged redacted secret
     * keeps that item's own secret, even when another item's redacts the
     * same way. */
    ui_save_rc_t (*save)(int sec, int n_items, const char *const *values, const int *origin,
                         unsigned gen, ui_errors_t *errs);

    /* The user's own split views (views[]). views_save replaces them all;
     * origin[i]: the stored view that view i was read as (-1 new), so the
     * live view stays on one that was renamed. 0, or -1 with why. */
    int (*views_get)(ui_view_t *v, int max);
    int (*views_save)(const ui_view_t *v, int n, const int *origin, char *err, size_t cap);

    /* system page */
    int (*system_info)(ui_info_t *info, int max);

    /* The output: the modes the board can switch to (0: no choice), the
     * one in force, and a switch now, not saved (0, or -1 with the old one
     * still in force, or 1: a mode the board takes only when it starts
     * again, nothing switched): the Display page keeps it by saving
     * display.output, or switches back. NULL: none. */
    int  (*out_modes)(ui_mode_t *out, int max);
    void (*out_mode)(ui_mode_t *cur);
    int  (*out_set)(const ui_mode_t *m);
    /* What display.output "auto" means now: the monitor's own mode
     * (1), or the board's default without one (0). NULL: no "auto". */
    int  (*out_auto)(ui_mode_t *m);

    /* Camera discovery (NULL when vigild has none). Each starting call
     * returns the job's id, or -1 with `err` (another job runs, too many
     * refused passwords: wait, bad values); disc_job shows the current or
     * last one. Credentials go to that job only. */
    int  (*disc_scan)(unsigned protos, char *err, size_t cap);
    int  (*disc_devices)(ui_disc_dev_t *out, int max);      /* by address */
    /* Moves whenever disc_devices would answer something new (a scan
     * fills the table as devices answer); NULL: ask disc_devices on every
     * poll while a scan runs. */
    unsigned (*disc_gen)(void);
    /* End the running scan now, keeping what it found; -1 if none runs. */
    int  (*disc_stop)(void);
    void (*disc_job)(ui_disc_job_t *job);
    /* The password of `user` (`pass` the one it has now) set to `newpw`
     * on each of the `n` devices `keys` over `proto` (0: the first by
     * preference that can; UI_DISC_NETIP, _DHIP or _ONVIF); the channels
     * using a device with that user take it too. A job as above
     * (UI_JOB_PASSWORD). NULL: not in this build. */
    int  (*disc_password)(const char *const *keys, int n, unsigned proto, const char *user, const char *pass,
                          const char *newpw, char *err, size_t cap);
    int  (*disc_ip)(const ui_disc_ip_t *items, int n, const char *start, const char *mask, const char *gw,
                    const char *user, const char *pass, int dry_run, char *err, size_t cap);
    int  (*disc_assign)(const char *key, int channel, const char *user, const char *pass, int replace,
                        char *err, size_t cap);
    int  (*disc_autoadd)(const char *user, const char *pass, char *err, size_t cap);
    /* A camera entered by hand: test it (one result: codec and size, or
     * why not), or put it on `channel` (1-based). Jobs as above. */
    int  (*disc_test)(const ui_manual_t *m, char *err, size_t cap);
    int  (*disc_assign_manual)(const ui_manual_t *m, int channel, const char *name, int replace, char *err,
                               size_t cap);
    /* Channel `channel`'s camera edited in the same window: its URLs
     * built from `m` (NULL: kept), its name, every other setting kept. A
     * job as above. NULL: cameras are edited in the camera form. */
    int  (*disc_edit_manual)(const ui_manual_t *m, int channel, const char *name, char *err, size_t cap);
    /* Channels `from` and `to` (0-based) trade cameras, each with its
     * settings, recordings and the schedules, groups and alarm rules that
     * name it; only if the settings are still generation `gen`. 0, or -1
     * with `err`. NULL: no reordering in this build. */
    int  (*chan_swap)(int from, int to, unsigned gen, char *err, size_t cap);
    /* The channels 0..n-1 in a new order at once: channel i takes channel
     * order[i]'s camera, as chan_swap does for two (an analog input
     * stays where it is); only if the settings are still generation
     * `gen`. 0, or -1 with `err`. NULL: no reorder window. */
    int  (*chan_reorder)(const int *order, int n, unsigned gen, char *err, size_t cap);
    /* Channel `ch`'s (0-based) picture now, at most max_w x max_h: 1 with
     * `out` (the model's until chan_pictures_drop), 0 still coming (ask
     * again), -1 none (no camera, no picture). NULL: none. */
    int  (*chan_picture)(int ch, int max_w, int max_h, ui_pic_t *out);
    void (*chan_pictures_drop)(void);

    /* PTZ (NULL: none in this build). Every call returns at once (the
     * core's worker talks to the camera); what came of it shows in
     * ptz_info, which also starts finding out what the camera can do.
     * A move (-1..1 each: pan + right, tilt + up, zoom + in; lens: focus
     * + far, iris + open) lasts hold_ms unless repeated; all zero stops.
     * 0, or < 0 (refused: no PTZ, not supported, bad value). Presets:
     * UI_PTZ_PRESET_*; SET with token "" or NULL makes a new one. */
    int  (*ptz_info)(int ch, ui_ptz_t *out);
    int  (*ptz_move)(int ch, double pan, double tilt, double zoom, int hold_ms);
    int  (*ptz_lens)(int ch, int what, double dir, int hold_ms);
    int  (*ptz_stop)(int ch);
    int  (*ptz_preset)(int ch, int op, const char *token, const char *name);
    int  (*ptz_home)(int ch);
    int  (*ptz_focus_auto)(int ch);
    int  (*ptz_tour)(int ch, int n, int start);

    /* An analog camera's UTC control (NULL: none in this build): the
     * commands (bit per UI_COAX_*) its input takes now, 0 none; one sent
     * (queued: 0, or < 0 refused); what came of the last one. */
    unsigned (*coax_cmds)(int ch);
    int  (*coax_send)(int ch, int cmd);
    void (*coax_last)(int ch, ui_coax_last_t *out);
    /* Its color (NULL: none): the saved values (UI_PICS of them), one
     * tried on the picture now (not saved), all saved (and in force). 0,
     * or < 0. */
    int  (*pic_get)(int ch, int *vals);
    int  (*pic_preview)(int ch, int which, int value);
    int  (*pic_save)(int ch, const int *vals);
    /* Its signal kind (NULL: none): the one asked for and the one in
     * force (UI_SIG_*; now AUTO: not known), the kinds it can be set to
     * (bit per UI_SIG_*); one asked for, saved (and in force). 0, or < 0. */
    int  (*sig_get)(int ch, int *want, int *now, unsigned *offered);
    int  (*sig_save)(int ch, int sig);

    /* The management pages (NULL: none in this build). */
    const ui_mgmt_t *mgmt;

    /* The alarm rules' state (NULL: none in this build). */
    const ui_alarms_t *alarms;

    /* The output's adjustments (Display -> Output): what the board has
     * (UI_OUT_* bits; 0 or NULL: none), and each put in force now, not
     * saved, for the page's preview (display.margin_*, display.picture,
     * display.hdmi_volume and hdmi_mute save them). 0, or -1. */
    unsigned (*out_adj_caps)(void);
    int  (*out_margins)(int top, int bottom, int left, int right);     /* % of the output */
    int  (*out_picture)(const char *preset);
    int  (*out_volume)(int volume, int mute);
    /* The TV output (UI_OUT_TV): display.tv_standard ("off", "pal",
     * "ntsc") and tv_margin (% of its picture) in force now. */
    int  (*out_tv)(const char *standard, int margin);
    /* The UI plane's bits a pixel in force where display.ui_format
     * chooses it (32 or 16); 0 or NULL: the board has no choice. */
    int  (*ui_depth)(void);

    /* The cameras' sound on the HDMI output: play channel `ch` (0-based),
     * -1 none; one at a time, never mixed. NULL: the board plays none. */
    void (*audio_select)(int ch);
    /* What is heard now (vigild -a CH chose it before the UI came up), -1
     * none; NULL as audio_select. */
    int  (*audio_selected)(void);
    /* Backup (NULL: none in this build). */
    const ui_vbackup_t *vbackup;

    /* Talking to a camera from the recorder's own audio input (NULL: the
     * board has none). talk_start, as `user` ("": nobody logged in on the
     * screen): 0, or -1 with `why` (busy: who talks; no talk; the input
     * would not start); talk_stop lets go; talk_get
     * says how it goes (asking starts finding out whether the camera
     * takes talk). Each returns at once. */
    int  (*talk_start)(int ch, const char *user, char *why, size_t cap);
    void (*talk_stop)(void);
    void (*talk_get)(int ch, ui_talk_t *out);
    /* AI (NULL: none in this build). */
    const ui_ai_t *ai;
    /* A camera's own image, encoding and OSD settings (NULL: none in this
     * build). */
    const ui_camset_t *camset;
    /* Operation -> Status: the samples so far into `out` (~40 KB): 0, or
     * -1 (none yet). NULL: no status page. */
    int (*status)(ui_status_t *out);

    /* System -> Zero channel: how its video stream (RTSP /ch0) goes, in
     * words into `text`: 1 running, 0 off, -1 on but not running (why).
     * NULL: not shown. */
    int  (*zero_status)(char *text, size_t cap);

    /* Channels -> Diag (NULL: none in this build): probe channel `ch`'s
     * camera (0-based) until diag_stop, one at a time; 0, or -1 with
     * `err`. diag_get: how it goes. Each returns at once. */
    int  (*diag_start)(int ch, char *err, size_t cap);
    void (*diag_get)(ui_diag_t *out);
    void (*diag_stop)(void);
    /* Channels -> Preview (NULL: none): device `key` (ui_disc_dev_t)
     * with `user`/`pass`, pictures at most max_w x max_h, until
     * preview_stop; 0, or -1 with `err`. preview_get: how it goes, and
     * the newest picture (XRGB8888) copied into `px` (`cap` pixels) when
     * it is newer than `have` (a gen): 1 then, else 0. At once. */
    int  (*preview_start)(const char *key, const char *user, const char *pass, int max_w, int max_h, char *err,
                          size_t cap);
    int  (*preview_get)(ui_preview_t *st, unsigned have, uint32_t *px, size_t cap);
    void (*preview_stop)(void);

    /* The recorder's Mode (NULL: none in this build). */
    const ui_modes_t *modes;
    /* Channel `ch` (0-based): an analog input (1) or an IP channel (0),
     * and what it can do (UI_CAP_*). NULL: every channel is IP. */
    int      (*chan_analog)(int ch);
    unsigned (*chan_caps)(int ch);
    /* The models directory and the plate sets (NULL: none in this build). */
    const ui_models_t *models;
} ui_model_t;

enum { UI_OUT_MARGINS = 1u, UI_OUT_PICTURE = 2u, UI_OUT_AUDIO = 4u, UI_OUT_TV = 8u };

#endif /* UI_MODEL_H */
