/* SPDX-License-Identifier: GPL-3.0-or-later */
/* config.h — vigild's settings: one YAML file and the store around it.
 *
 * The file (default /etc/vigil.yaml, -f FILE) is YAML, like majestic's:
 *
 *   version: 2
 *   cameras:
 *     - protocol: rtsp
 *       host: 192.168.1.10
 *       user: admin
 *       password: "enc:v1:..."     (sealed; any characters)
 *       path: /stream=0
 *       name: Gate
 *       enabled: true
 *   record:
 *     path: /mnt/sda1/rec
 *     segment: 60
 *     keep: 0
 *   api:
 *     listen: "0.0.0.0:8080"
 *     auth: true
 *
 * and is written back with the settings alone; `vigild -w -` prints it with
 * each setting's help text as a comment (schema_yaml.h). A file whose name ends in ".json" is read and written
 * as JSON instead (the format of earlier versions). Inside vigild, and in
 * the API, the settings are JSON (cJSON) either way.
 *
 * Every setting is a row of config_schema (config_schema.c): defaults,
 * validation, the API's GET /api/v1/schema and redaction all come from it.
 *
 * The store holds the settings in force. Readers (the main loop, API
 * threads) take a snapshot with config_get(); writers (the API) replace a
 * section or the whole document with config_put_json(), which validates,
 * saves the file atomically and only then bumps the generation. The main
 * thread watches the generation and applies a new one (channels_apply).
 * Precedence: schema defaults < the file < command-line options; options
 * change the settings in force for that run (config_override) but are
 * written to the file only when the API saves the document.
 */
#ifndef CONFIG_H
#define CONFIG_H

#include <stddef.h>
#include <stdint.h>

#include "cam_addr.h"
#include "channel.h"
#include "vg_qos.h"
#include "rec_sched.h"
#include "schema.h"

#define CONFIG_VERSION      2
#define CONFIG_DEFAULT_PATH "/etc/vigil.yaml"

typedef struct {
    cam_addr_t addr;                /* where it is, its login (cam_addr.h); protocol "": no camera */
    char name[32];
    int  enabled;
    char events[12];                /* "auto" | "netip" | "onvif" | "majestic" | "off" (ch_events_mode) */
    /* The recorder's own detection of it (recdet.h, Events > Recorder events):
     * how often it looks, "off" | "low" | "normal" | "high" | "motion", and
     * how sure it must be, "low" | "normal" | "high". */
    char rec_detect[8];
    char rec_sensitivity[8];
    char rec_ignore[64];            /* the classes its kinds leave out: "bicycle,bus" (recdet_ignore_check) */
    int  loiter_s;                  /* Loitering (rec_loiter): staying this long, seconds (loiter.h) */
    char loiter_area[40];           /* "" the whole picture, "x,y,w,h" fractions */
    char loiter_kinds[12];          /* "people" | "vehicles" | "both" */
    char audio[8];                  /* "auto" | "off" (channels_config_t.audio_off) */
    char metadata[8];               /* "auto" | "on" | "off" (channels_config_t.metadata) */
    char ptz[12];                   /* "auto" | "netip" | "onvif" | "dahua" | "hikvision" | "off" (ptz.h) */
    char talk[8];                   /* "auto" | "netip" | "onvif" | "off" (talk.h) */
    /* Record Mode (rec_sched.h): "auto" (the Record week), "manual"
     * (always), "stop" (never); pictures by the Snapshot week "on" | "off". */
    char record_main[8];
    char record_sub[8];             /* its sub-stream, beside the main one */
    char snapshots[4];
    char snapshot_source[8];        /* "auto" | "camera" | "nvr" (snapshot.h) */
    char ai_push[8];                /* "auto" | "plates" | "people" | "faces" | "all" | "off" (ai_push.h) */
    char time_sync[4];              /* "off" | "on": the camera's clock set to the recorder's */
    int  rec_id;                    /* its recordings' number in the store; 0: its channel's (config_rec_ids) */
    /* An analog input (capture): its picture in the decoder chip, 0..100
     * with 50 the format's own (HAL_PIC_* order), and the protocol its
     * camera's controls take up the coax (hal_analog.h). */
    int  pic[7];
    char coax_protocol[8];          /* "auto" | "pelco" | "acp16" | "acp8" | "tvi" | "cvi" */
    char signal[8];                 /* "auto" | "ahd" | "cvi" | "tvi" | "cvbs": the kind its camera sends */
} config_camera_t;

/* The recorder's Mode (chmode.h, Operation > Mode): analog inputs and IP
 * cameras. ip -1: none chosen, the platform's own (chmode_default). */
typedef struct {
    int  analog;
    char analog_format[8];          /* chmode_fmt_key; "" without analog */
    int  ip;
    char ip_format[8];              /* "": unclassed */
    char rec_retired[128];          /* "5,6": store numbers of cameras taken off (config_rec_ids) */
    int  auto_split;                /* set the memory split the mode needs at start (mgmt_mode_auto) */
    /* An NVR's trade of decoders for analytics (nvr_budget.h): the largest
     * camera picture decoded ("" none chosen: the platform's own layout)
     * and what the local display shows. */
    char max_res[8];                /* nvr_res_key: "", "2mp", "4mp", "5mp", "8mp", "12mp" */
    char display[8];                /* nvr_disp_key: "live", "menus", "none" */
    /* ... and the playback it is laid out for: cameras played at once
     * from their main streams (nvr_row_play; from sub-streams as many as
     * what is left takes, play_subs). */
    int  play_n;
    /* The video memory the cameras needed beyond the table's when the mode
     * was applied, MB: in the split set then, and in the check of it at
     * each start (mgmt_mode_cams_mb). */
    int  cams_mb;
} config_mode_t;

typedef struct {
    char path[192];                 /* the pool's directory (rec_store.h); "" = not recording */
    int  segment;                   /* seconds; local inputs' segments only (seg_writer.h) */
    int  keep;                      /* segments per camera, 0 = all; local inputs only */
    int  allow_rootfs;              /* the root filesystem counts as a disk (rec_place.h) */
    char on_full[12];               /* "overwrite" | "stop" */
    int  chunk_mb;                  /* chunk size of a new pool */
    char block[8];                  /* "time" | "size": how a recording is cut into segments */
    int  block_min;                 /* with block "time": a segment's length, minutes */
    int  block_mb;                  /* with block "size": a segment's size, MiB */
    int  pool_mb;                   /* the most the pool takes; 0: the target less its reserve */
    int  fragment_s;                /* longest fragment */
    int  flush_s;                   /* 0: by the medium */
    int  index_save_s;              /* chunk table save interval */
    int  sub_share;                 /* the sub-streams' share of a full pool, percent; 0: no split */
    int  pre_s;                     /* event recording: kept before an event (rec_store_pre) */
    int  post_s;                    /* ... and recorded after it ends (rec_sched_set_post) */
    int  images_pct;                /* the event images' share of the disk, percent (ai_img.h); 0: none */
} config_record_t;

/* Recording targets and groups (rec_store.h, docs/recording.md
 * "Several targets"). */
#define CONFIG_REC_TARGETS 8
#define CONFIG_REC_GROUPS  8

typedef struct {
    char id[24];                    /* a name: "sata", "usb1", "nas" */
    char disk[64];                  /* "uuid:<filesystem UUID>", "label:<name>", "dev:sda1"; "": `path` */
    char dir[64];                   /* with `disk`: the directory under its mount point ("": rec) */
    char path[192];                 /* without `disk`: the directory (a share's, a fixed mount's) */
    char role[12];                  /* "record" | "redundant" | "read-only" */
    char group[24];                 /* "": main */
    int  size_gb;                   /* the most its pool takes, GB (10^9); 0: record.pool_mb */
} config_rec_target_t;

/* A group's channels, a list per stream (docs/recording.md "Several
 * targets"): a channel's main stream records in the first group that lists
 * it in `cameras`; its sub-stream in the first that lists it in `sub`,
 * else beside its main stream; its snapshots go onto the first that lists
 * it in `snap`, else where they went before groups had them. */
typedef struct {
    char name[24];
    char cameras[128];              /* main streams: "1,3,5", "all", "": none (every channel listed fits) */
    char sub[128];                  /* sub-streams, as cameras */
    char snap[128];                 /* snapshots, as cameras */
} config_rec_group_t;

/* Still pictures (snapshot.h, snap_store.h). */
typedef struct {
    char path[192];                 /* "": next to record.path (snap_store.h) */
    char source[8];                 /* "auto" | "camera" | "nvr" */
    int  max_mb;                    /* the directory's cap; 0: no limit */
    int  quality;                   /* the NVR's own JPEGs, 10..95 */
    int  event_count;               /* pictures per camera event */
    int  event_interval;            /* seconds between them */
    int  interval;                  /* a Snapshot week's continuous half hours: seconds between pictures */
    int  mail;                      /* send them with smtp */
} config_snapshot_t;

/* One row of a channel's week (rec_sched.h): the half hours of one kind
 * of event, a letter each, 48 a day; '-' off. An older file's entry has
 * no event: its letters are C (continuous), M (motion, AI and alarms)
 * and - (config_sched_bits). Inside, each letter is 3 bits
 * (config_sched_letter): the table has a row for every channel, week
 * and kind, and as text it was 131 KiB of each copy of the
 * configuration; packed it is 54 KiB, the file and the API unchanged. */
#define CONFIG_DAY_SLOTS 48
#define CONFIG_SCHED_MAX (CHANNEL_MAX * REC_SCHED_WEEKS * SCHED_EV_KINDS)
#define CONFIG_SCHED_DAY_BYTES ((CONFIG_DAY_SLOTS * 3 + 7) / 8)
typedef struct {
    int  camera;                    /* 1-based */
    char kind[12];                  /* "record" | "snapshot" */
    char event[12];                 /* "continuous" | "motion" | "alarm" | "ai" | "pos"; "": an older entry */
    unsigned char day[7][CONFIG_SCHED_DAY_BYTES];   /* mon .. sun, packed (config_sched_letter) */
} config_sched_t;

/* The letters of a schedule's half hours, as their 3-bit codes index them. */
#define CONFIG_SCHED_LETTERS "-CMAIP"

/* Half hour `slot` of a packed schedule day: its letter ('-' off). */
static inline char config_sched_letter(const unsigned char d[CONFIG_SCHED_DAY_BYTES], int slot)
{
    unsigned code = 0;
    for (int b = 0; b < 3; ++b) {
        unsigned bit = (unsigned)slot * 3u + (unsigned)b;
        code |= (unsigned)(d[bit >> 3] >> (bit & 7) & 1) << b;
    }
    return code < sizeof CONFIG_SCHED_LETTERS - 1 ? CONFIG_SCHED_LETTERS[code] : '-';
}
/* Set it to `letter` (one of CONFIG_SCHED_LETTERS; anything else is off). */
static inline void config_sched_set_letter(unsigned char d[CONFIG_SCHED_DAY_BYTES], int slot, char letter)
{
    unsigned code = 0;
    for (unsigned i = 1; letter && i < sizeof CONFIG_SCHED_LETTERS - 1; ++i)
        if (CONFIG_SCHED_LETTERS[i] == letter) code = i;
    for (int b = 0; b < 3; ++b) {
        unsigned bit = (unsigned)slot * 3u + (unsigned)b;
        if (code >> b & 1) d[bit >> 3] = (unsigned char)(d[bit >> 3] | 1u << (bit & 7));
        else d[bit >> 3] = (unsigned char)(d[bit >> 3] & ~(1u << (bit & 7)));
    }
}

/* A disk quota: channels that share one limit. Their main streams'
 * recordings together stay under max_gb, their sub-streams' under
 * sub_max_gb; max_days applies to each recording of theirs. A channel is
 * in one quota at most (config_check_quotas). */
typedef struct {
    char name[24];
    char cameras[128];              /* "1,3,5", "": none (every channel listed fits) */
    int  max_gb;                    /* 0: no limit */
    int  max_days;                  /* 0: no limit */
    int  sub_max_gb, sub_max_days;  /* the same for their sub-streams */
} config_quota_t;

/* Network storage: SMB and NFS shares mounted at /mnt/nas/<name>
 * (sys_nas.h); FTP servers, never mounted, that snapshots and recordings
 * are uploaded to (nas_up.h), by channel and kind of event. An older
 * file's single `nas:` object is read as one share named "nas", and an
 * FTP share's upload_snapshots / upload_events as the lists below
 * (config.c, "Older files"). */
#define CONFIG_NAS_MAX      8
#define CONFIG_NAS_NAME_MAX 16
typedef struct {
    char name[CONFIG_NAS_NAME_MAX + 1];    /* [a-z0-9_-]; its mount point's name */
    char type[8];                   /* "smb" | "nfs" | "ftp" */
    char server[64];
    char share[128];
    int  nfs_version;               /* 3 | 4 (4: 4.2, else 4.1, else 4.0) */
    char user[64];                  /* SMB, FTP */
    char password[64];
    int  guest;                     /* SMB: the guest login, not user and password */
    char options[128];
    int  port;                      /* FTP: the control port (21) */
    int  anonymous;                 /* FTP: the anonymous login, not user and password */
    char path[128];                 /* FTP: the directory uploads go under ("": the login's) */
    char video_cams[96];            /* FTP: the channels whose recordings go: "1,3", "all", "": none */
    char video_events[48];          /* FTP: which: "continuous,motion,alarm,ai,pos" (config_events_bits) */
    char snap_cams[96];             /* FTP: the channels whose snapshots go, as video_cams */
    char snap_events[48];           /* FTP: which, as video_events */
} config_nas_t;

typedef struct {
    int  enabled;
    char provider[12];              /* "dyndns" | "noip" | "freedns" | "custom" */
    char host[128];
    char user[64];
    char password[64];
    char url[256];                  /* custom: {host} {ip} {user} {password} */
    int  interval;                  /* minutes */
} config_ddns_t;

typedef struct {
    int enabled;
    int http_port;                  /* external ports to map; 0: none */
    int rtsp_port;
} config_upnp_t;

typedef struct {
    int  enabled;
    char server[128];
    int  port;
    char security[12];              /* "none" | "starttls" | "tls" */
    char user[64];
    char password[64];
    char from[128];
    char to[256];                   /* addresses, separated by commas */
} config_smtp_t;

/* The Telegram bot the alarms' telegram action sends through (src/app/telegram.c). */
typedef struct {
    int  enabled;
    char token[96];                 /* the bot's, from @BotFather: sealed */
    char chats[192];                /* chat ids or @channels, separated by commas */
    int  photo;                     /* a picture of the camera with the message */
    int  clip;                      /* seconds of video after the alarm's start; 0: none */
    char api[128];                  /* the Bot API's address: Telegram's, or a server of one's own */
} config_telegram_t;

/* Webhooks: the alarms' hook action sends each alarm to these
 * (src/app/hooks.c, docs/api.md "Webhooks"). */
#define CONFIG_HOOKS 8
typedef struct {
    char name[24];                  /* what alarm_rules[].hook names it by */
    int  enabled;
    char url[256];                  /* http(s), with {placeholders} (hook_tmpl.h) */
    char method[8];                 /* "post" | "put" | "get" */
    char body[512];                 /* a template; "": the alarm as JSON */
    char auth[8];                   /* "none" | "bearer" | "basic" */
    char user[64];                  /* basic's */
    char token[128];                /* the bearer token or basic's password: sealed */
    int  snapshot;                  /* a picture of the camera with it (multipart) */
    int  on_stop;                   /* the alarm's end too */
    int  timeout;                   /* s */
    int  verify_tls;                /* 0: a self-signed certificate is taken */
} config_hook_t;

/* Samples to train the cameras' models on, sent to the OpenIPC Club
 * (samples.h, docs/samples.md). */
typedef struct {
    int  enabled;
    char code[32];                  /* data-xxxx-xxxx from openipc.org/club, spent once */
    char token[80];                 /* what enrolling gave: sealed */
    char server[128];               /* "" the Club; a lab's server */
    int  budget_mb;                 /* the most to send a day */
} config_samples_t;

typedef struct {
    int  enabled;
    char protocol[8];               /* "http" (JSON POST) */
    char host[128];
    int  port;
    char path[128];
    int  interval;                  /* heartbeat, seconds; 0: none */
} config_alarm_t;

/* The alarm rules (alarm.h): what happens when a source goes off. Room
 * for a rule of its own for every camera and every source a camera's
 * page sets (Events > Camera events, Recorder events: 18), and for every
 * source's every-camera rule; a rule is kept small (its week as bits, its
 * cameras as masks, its switches and small numbers a byte each: a quarter
 * of a rule of letters), so ten times the rules cost 2.6 times the old
 * table (~101 KiB at 36 channels) per copy of the configuration. */
#define ALARM_RULES_MAX (CHANNEL_MAX * 19)
#define CONFIG_DAY_BYTES (CONFIG_DAY_SLOTS / 8)
#define ALARM_OUTS_MAX   8          /* a rule's alarm outputs, the recorder's or a camera's: 1..8 */
typedef struct {
    char          source[16];       /* alarm_src_keys */
    int           cooldown;         /* s after the actions ran in which a new start runs none */
    unsigned char camera;           /* 1-based; 0 every camera (and the system's sources) */
    unsigned char ptz_camera;       /* 1-based; 0 none */
    unsigned char day[7][CONFIG_DAY_BYTES]; /* mon .. sun: bit s, half hour s armed (config_slot_on) */
    unsigned char enabled;
    unsigned char latch;            /* listed until acknowledged */
    unsigned char popup, toast, buzzer, record;
    unsigned char snapshot, mail, center;
    unsigned char telegram;         /* a message through the Telegram bot */
    unsigned char ftp;              /* the snapshot and clip to alarm_actions.ftp_share */
    unsigned char alarm_out;        /* the recorder's alarm outputs, bit k output k+1 ("1,2" outside) */
    unsigned char camera_out;       /* the camera's own alarm outputs, the same way */
    uint64_t      record_cameras;   /* also these, bit k CAMk+1 ("1,3" outside) */
    uint64_t      tour;             /* these cameras full screen in turn on the screen (alarm_actions.tour_secs) */
    char          hook[24];         /* a webhook's name, "all", or "" none */
    char          ptz_preset[32];
} config_alarm_rule_t;

/* Half hour `s` (0..47) of a packed day (config_alarm_rule_t.day): on. */
static inline int config_slot_on(const unsigned char d[CONFIG_DAY_BYTES], int s)
{
    return d[s >> 3] >> (s & 7) & 1;
}
static inline void config_slot_set(unsigned char d[CONFIG_DAY_BYTES], int s, int on)
{
    if (on) d[s >> 3] = (unsigned char)(d[s >> 3] | 1u << (s & 7));
    else d[s >> 3] = (unsigned char)(d[s >> 3] & ~(1u << (s & 7)));
}

typedef struct {
    int  popup_secs;                /* a popup's time full screen */
    int  buzzer_gpio;               /* -1: the board's own (hal_buzzer) */
    int  buzzer_active_low;
    int  buzzer_secs;               /* at most this long; 0: until acknowledged or over */
    int  record_post;               /* s recorded after an alarm ends */
    char mail_to[256];              /* "": smtp.to */
    int  mail_interval;             /* s between alarm mails, at least */
    char plates[256];               /* the plates of alarm source "plate" (plate_listed) */
    int  out_secs;                  /* an alarm output's time on; 0: while the alarm lasts */
    char out_gpios[64];             /* the recorder's alarm outputs as GPIOs ("12,13"); "": the board's own */
    int  out_active_low;
    char ftp_share[CONFIG_NAS_NAME_MAX + 1];   /* the FTP share the ftp action sends to */
    char ftp_what[12];              /* "both", "snapshot", "clip" */
    int  tour_secs;                 /* each camera of a tour full screen this long */
} config_alarm_actions_t;

/* The recorder's own network beyond the interfaces' stanzas (sys_net.h):
 * extra IPv4 addresses (aliases) and VNIC, which adds one by itself for a
 * camera on a private subnet the recorder has no address in (mgmt.c). */
typedef struct {
    int vnic;
} config_network_t;

#define IP_ALIASES_MAX 16
typedef struct {
    char interface[16];             /* "eth0" */
    char address[20];               /* "192.168.1.250/24" (config_cidr) */
    int  is_auto;                   /* VNIC's: removed with the last camera of its subnet */
} config_ip_alias_t;

typedef struct {
    int ntp;                        /* sync the clock from the servers in /etc/ntp.conf */
    int ntp_interval;               /* minutes between vigild's own checks */
} config_time_t;

/* The scheduled reboot (autoreboot.h). */
typedef struct {
    char schedule[8];               /* "off" | "daily" | "weekly" */
    char day[4];                    /* weekly: "mon" .. "sun" */
    char time[6];                   /* "HH:MM", local time */
} config_reboot_t;

/* Where the neural-network models are (models.h). */
typedef struct {
    char path[160];                 /* a directory of the user's (an NFS mount); "": vigil-models on the recording disk */
    char plates[48];                /* the licence-plate model set in use (its manifest's name); "": none */
} config_models_t;

/* The hardware watchdog (src/sys/wdog.h). */
typedef struct {
    int enabled;
    int timeout;                    /* s */
} config_watchdog_t;

typedef struct {
    char language[8];
    char date_format[12];           /* "YYYY-MM-DD" | "DD.MM.YYYY" | "MM/DD/YYYY" */
    char time_format[4];            /* "24h" | "12h" */
    int  login;                     /* the menus ask for a user (users.h) */
    int  idle_logout;               /* minutes without input that log out; 0: never */
} config_ui_t;

/* The HDMI/VGA output and what the live view draws over the video. */
typedef struct {
    char output[16];                /* "1920x1080@60" or "auto" (config_output_mode) */
    int  ui_scale;                  /* the on-screen UI's size, %: 100, 90, 80, 70 (ui_scale.h) */
    char ui_format[10];             /* the UI plane where the board has the choice (hal_caps_t.ui_depth):
                                     * "argb8888" | "argb1555"; read at start */
    char video_aspect[8];           /* "fit" | "stretch" | "fill" */
    char clock_position[16];        /* "off" | "top-left" | "top-center" | ... | "bottom-right" */
    char clock_size[8];             /* "small" | "medium" | "large" | "xlarge" */
    char clock_background[8];       /* "outline" | "none" | "box" */
    char name_position[16];         /* "auto" | "off" | a tile corner */
    char name_size[8];
    char name_background[8];
    char icons_position[16];        /* a tile corner */
    char icons_background[8];
    /* The output's margins (overscan.h), picture preset (picture.h) and
     * HDMI sound: */
    int  margin_top, margin_bottom; /* % of the output's height, 0..OVERSCAN_MAX_PCT */
    int  margin_left, margin_right; /* % of its width */
    char picture[12];               /* "standard" | "bright" | "soft" | "vivid" */
    int  hdmi_volume;               /* 0..100 */
    int  hdmi_mute;
    char tv_standard[8];            /* the TV output (CVBS): "off" | "pal" | "ntsc" */
    int  tv_margin;                 /* % of its picture left black round the HD picture */
    /* What the tiles show besides the video (booleans). */
    int  rec_icon;                  /* REC while the channel records */
    int  alarm_icons;               /* the camera's events (CH_EV_*: motion, human, ...) */
    int  tile_dividers;             /* a line between the tiles */
    int  alert_frame;               /* a frame around a tile while its camera reports an event */
} config_display_t;

/* What the live view shows, as the user left it: kept so that a restart
 * comes back to it (ui_live.c saves it a few seconds after a change). */
#define LIVE_PAGE_MAX 64            /* one channel a page, the UI's most channels */
typedef struct {
    char layout[8];                 /* "1x1" | "2x2" | "1+7" | "3x3" | "2+8" | "4x4" | "5x5" | "8x4" | "6x6" | "8x8" */
    int  page;                      /* 1..: which `layout` channels (1: the first ones) */
    char view[48];                  /* a views[] name shown instead of `layout`; "" none */
    int  ai_events;                 /* the cameras' detections in a bar beside the windows (ui_feed.c) */
    char ai_show[96];               /* the kinds chosen in the bar's own list; "" all it may show */
} config_live_t;

/* What that bar may show, on the screen and the web (Display > AI Events). */
typedef struct config_ai_feed {
    char cameras[128];              /* "all", or "1,3,5" */
    char kinds[96];                 /* "all", or config_feed_kinds: "human,plate" */
    int  repeat_s;                  /* the same again from a camera within this: one entry; 0 each its own */
} config_ai_feed_t;
extern const char *const config_feed_kinds[];   /* as rec_event_name has them, NULL after the last */

/* A split view of the user's own (view_tiles.h). */
#define CONFIG_VIEWS 12
typedef struct {
    char name[48];                  /* any language's letters: up to 23 of two bytes */
    char tiles[576];                /* VIEW_TILES_MAX of "x,y,w,h,cam" */
} config_view_t;

typedef struct {
    char listen[64];                /* "addr:port", "port"; "" = no API */
    int  auth;
    char user[32];
    char shadow[192];
    char users[192];                /* vigil's own accounts (src/api/users.h) */
} config_api_t;

typedef struct {
    int  enabled;
    char listen[64];                /* "addr:port", "port"; "" = off */
    int  fps;                       /* at most this many pictures a second */
    int  viewers_max;               /* browsers with the live view at once */
    int  streams_max;               /* camera streams to those browsers, all together; 0: no limit */
} config_web_t;

/* The zero channel's picture as a video stream (zero_stream.h). */
typedef struct {
    int  stream;                    /* on: the platform encodes the screen */
    char size[16];                  /* "auto" or "WxH" */
    int  fps;
    int  kbps;
    char codec[8];                  /* "h264", "h265" */
} config_zero_t;

/* vigild's RTSP server: the cameras' streams to other clients (docs/rtsp.md). */
typedef struct {
    int enabled;
    int port;
    int auth;                       /* Digest against vigil's users (live permission) */
    int clients_max;                /* streams being sent at once; 0: no limit */
} config_rtsp_server_t;

/* P2P: the Camex networks joined (docs/p2p.md), a camex client each. */
#define CONFIG_P2P_MAX      8
#define CONFIG_P2P_NAME_MAX 23
typedef struct {
    char name[24];                  /* a label, unique */
    int  enabled;
    char server[128];               /* the camex server's host */
    int  port;
    char network[64];               /* the network's name: its key (sealed in the file) */
    char server_pubkey[48];         /* base64; "": the key the server gives, kept */
    char client_id[32];             /* "": camex's own, the default route's MAC */
    char options[128];              /* more of camex's client options */
} config_p2p_t;

/* Plugins (docs/plugins.md): programs of their own that vigild starts. An
 * entry is made when one is first set up; what is installed is found in
 * the plugins' directories (mgmt_plugin.h). */
#define CONFIG_PLUGINS       4
#define CONFIG_PLUGIN_ID_MAX 23
typedef struct {
    char id[24];                    /* its directory's name */
    int  enabled;
    char settings[1024];            /* its own, a JSON object of texts (sealed in the file) */
} config_plugin_t;

/* RTMP: the cameras' streams pushed to servers (rtmp_push.h, docs/rtmp.md). */
#define CONFIG_RTMP_MAX      8
#define CONFIG_RTMP_NAME_MAX 23
typedef struct {
    char name[24];                  /* a label, unique */
    int  enabled;
    int  channel;                   /* 1-based */
    char stream[8];                 /* "main" | "sub" */
    char url[256];                  /* rtmp[s]://host[:port]/app */
    char key[256];                  /* the stream key (sealed in the file) */
    char audio[8];                  /* "camera" | "silent" | "off" */
} config_rtmp_push_t;

typedef struct {
    int  enabled;
    int  port;                      /* TCP; discovery answers on UDP 34569 */
    int  changes;                   /* XM's clients may change settings (as their permissions allow) */
    char encryption[12];            /* "disable" | "enable" | "force" (netip_crypt.h) */
} config_netip_server_t;

typedef struct {
    char interfaces[128];           /* "eth0,eth1"; "" = every IPv4 interface */
    char targets[256];              /* unicast addresses also searched */
    char prefer[32];                /* "netip,dhip,onvif,sadp" */
    int  dahua_native;              /* a Dahua device added over its own protocol (disc_set_dahua_native) */
} config_discovery_t;

/* vigild as an ONVIF device (src/api/onvif.c, docs/onvif.md). */
typedef struct {
    int  enabled;
    int  port;                      /* its web service; WS-Discovery is UDP 3702 */
} config_onvif_server_t;

/* DSCP marking of vigild's packets (vg_qos.h). */
typedef struct {
    char type[12];                  /* "off" | "standard" | "custom" */
    int  video, management, camera, alarm;     /* custom: DSCP 0..63 */
} config_qos_t;

/* LLDP (src/sys/mgmt_lldp.c): announced on the wired interfaces, the
 * neighbours heard. */
typedef struct {
    int  enabled;
    int  interval;                  /* seconds between frames; their TTL is 4 times it */
    char interfaces[96];            /* "eth0 eth1"; empty: every wired Ethernet interface that is up */
} config_lldp_t;

typedef struct {
    config_mode_t   mode;
    int             n_cameras;
    config_camera_t cameras[CHANNEL_MAX];
    config_record_t record;
    int             n_rec_targets;
    config_rec_target_t rec_target[CONFIG_REC_TARGETS];
    int             n_rec_groups;
    config_rec_group_t rec_group[CONFIG_REC_GROUPS];
    config_snapshot_t snapshot;
    int             n_schedules;
    config_sched_t  schedule[CONFIG_SCHED_MAX];
    int             n_quotas;
    config_quota_t  quota[CHANNEL_MAX];
    int             n_nas;
    config_nas_t    nas[CONFIG_NAS_MAX];
    config_ddns_t   ddns;
    config_upnp_t   upnp;
    config_smtp_t   smtp;
    config_telegram_t telegram;
    int             n_hooks;
    config_hook_t   hooks[CONFIG_HOOKS];
    config_samples_t samples;
    config_alarm_t  alarm;
    int             n_alarm_rules;
    config_alarm_rule_t alarm_rule[ALARM_RULES_MAX];
    config_alarm_actions_t alarm_actions;
    config_network_t network;
    int             n_ip_aliases;
    config_ip_alias_t ip_alias[IP_ALIASES_MAX];
    config_time_t   time;
    config_reboot_t reboot;
    config_watchdog_t watchdog;
    config_ui_t     ui;
    config_display_t display;
    config_live_t   live;
    config_ai_feed_t ai_feed;
    int             n_views;
    config_view_t   views[CONFIG_VIEWS];
    config_api_t    api;
    config_web_t    web;
    config_zero_t   zero_channel;
    config_netip_server_t netip_server;
    config_discovery_t discovery;
    config_onvif_server_t onvif_server;
    config_qos_t    qos;
    config_lldp_t   lldp;
    config_rtsp_server_t rtsp_server;
    int             n_p2ps;
    config_p2p_t    p2p[CONFIG_P2P_MAX];
    int             n_plugins;
    config_plugin_t plugins[CONFIG_PLUGINS];
    int             n_rtmp_push;
    config_rtmp_push_t rtmp_push[CONFIG_RTMP_MAX];
    config_models_t models;
} vigil_config_t;

/* "mon".."sun" */
extern const char *const config_day_keys[7];

extern const schema_t config_schema;

void config_defaults(vigil_config_t *c);

/* Pointers into `c` (which must outlive `cc`); a disabled camera keeps its
 * tile, with no source. */
/* Drop the empty camera slots at the end of the list (the ones between
 * cameras stay: they keep the later cameras on their channels). Done to
 * what config_put_json saves. */
void config_trim(vigil_config_t *c);

void config_to_channels(const vigil_config_t *c, channels_config_t *cc);

/* Each channel's number in the recording store (1-based), ids[slot]: a
 * camera's rec_id when set, else its channel's own number, else (taken
 * by another's rec_id, or retired) the lowest number neither taken nor
 * retired, and only when none is left a retired one. The store keys its
 * recordings by these (rec_ids.h), so a camera moved to another channel
 * by a new Mode keeps its recordings. A channel without a camera has its
 * own number when no camera has it and it is not retired, else none (-1):
 * a camera a Mode took off (mode.rec_retired) leaves its recordings to no
 * channel, rather than to whichever empty channel came first. */
void config_rec_ids(const vigil_config_t *c, int ids[CHANNEL_MAX]);

/* Before `nc` replaces `old`: the store numbers of the cameras it no
 * longer has, where a number is not its channel's own (a camera a Mode
 * moved), are retired in nc->mode.rec_retired, so that no camera added
 * later records after them. A channel's own number stays the channel's,
 * as without a Mode. */
void config_rec_retire(const vigil_config_t *old, vigil_config_t *nc);

/* A camera's ai_push setting as AI_SUB_* bits (ai_push.h): 0 for "off"
 * and for a camera that is not netip. */
unsigned config_ai_push(const char *mode, const char *url);

/* The recording store's settings (rec_store.h); owner and host are the
 * caller's to fill. */
struct rec_store_cfg;
void config_to_store(const vigil_config_t *c, struct rec_store_cfg *rc);

/* record_targets: ids unique, each a disk or a path. 0, or -1 with the
 * error at the later one's path. config_put_json checks it. */
int config_check_targets(const vigil_config_t *c, schema_errors_t *errs);

/* p2p: names unique, no network joined twice with one client ID (the
 * server would take them for one client), no network name left "***"
 * (a redacted one sent for a new entry). 0, or -1 with the error at the
 * later one's path. config_put_json checks it. */
int config_check_p2p(const vigil_config_t *c, schema_errors_t *errs);

/* plugins: ids unique, the settings a JSON object. */
int config_check_plugins(const vigil_config_t *c, schema_errors_t *errs);

/* The RTMP pushes: unique names, an address that parses with its key,
 * a key sent for each new one. 0, or -1 with errs. */
int config_check_rtmp(const vigil_config_t *c, schema_errors_t *errs);
/* The entry named `name`, or NULL. */
const config_p2p_t *config_p2p_find(const vigil_config_t *c, const char *name);
/* An entry's options as camex arguments: each "--name=value" (or
 * "--name") into `buf`, pointed to by argv[0..]. Only the client options
 * vigild passes on, their values checked. The count, or -1 with `msg`. */
int config_p2p_options(const char *opts, char *buf, size_t cap, const char **argv, int max, char *msg,
                       size_t mcap);

/* cameras: an enabled camera has what its protocol needs (a host, but
 * for capture). One switched off may lack it (an older file's URL that
 * did not read). 0, or -1 with the error at its path. */
int config_check_cameras(const vigil_config_t *c, schema_errors_t *errs);

/* views: names unique, and none of live.layout's. 0, or -1 with `errs`. */
int config_check_views(const vigil_config_t *c, schema_errors_t *errs);
/* quota: names unique, a channel in one quota at most. 0, or -1 with
 * the error at the later one's path. config_put_json checks it. */
int config_check_quotas(const vigil_config_t *c, schema_errors_t *errs);
/* The webhooks' names unique (and not "all"), a secret where auth needs
 * one, each rule's hook one of them. */
int config_check_hooks(const vigil_config_t *c, schema_errors_t *errs);

/* The channels of `cameras` ("1,3", "all") as bits: bit c for channel
 * c + 1, up to CHANNEL_MAX. */
uint64_t config_channels_bits(const char *cameras);
/* The kinds of event of `events` ("continuous,motion,alarm,ai,pos", the
 * schedule's names) as SCHED_EV_* bits; an unknown word counts nothing. */
unsigned config_events_bits(const char *events);
/* The other way: "1,3,5" ("" for none). */
void config_channels_list(uint64_t bits, char *s, size_t cap);

/* nas: names unique; each with a server; SMB and NFS with a share; SMB
 * with a user or guest; FTP with a user or anonymous. 0, or -1 with the error at the later one's path. config_put_json
 * checks it. */
int config_check_nas(const vigil_config_t *c, schema_errors_t *errs);

/* The share named `name` in `c`, or NULL. */
const config_nas_t *config_nas_find(const vigil_config_t *c, const char *name);

/* The channels' week `which` (REC_SCHED_RECORD, REC_SCHED_SNAP) for
 * rec_sched_set; returns the number of entries (CHANNEL_MAX). A channel's
 * week is set when the schedule has an entry of that kind for it; its
 * entries add up. */
int config_to_schedule(const vigil_config_t *c, int which, rec_week_t weeks[CHANNEL_MAX]);
/* The SCHED_EV_* bits entry `s` puts in half hour `slot` of day `d`. */
unsigned config_sched_bits(const config_sched_t *s, int d, int slot);
/* The week (REC_SCHED_*) entry `s` belongs to. */
int config_sched_week(const config_sched_t *s);
/* The channels' Record Modes for rec_sched_set_modes (CHANNEL_MAX of
 * them; a channel without an entry in cameras[]: the defaults). */
int config_to_rec_modes(const vigil_config_t *c, rec_mode_t modes[CHANNEL_MAX]);
/* The event names of the schedule's entries, SCHED_EV_* bit order. */
extern const char *const config_sched_events[SCHED_EV_KINDS];

/* The DSCP of each class (qos_class_t) that `c.qos` sets: 0 for "off",
 * the fields' defaults for "standard", the fields for "custom". */
void config_to_qos(const vigil_config_t *c, int dscp[QOS_CLASSES]);

/* The port of a listen setting ("port", "a.b.c.d:port"); 0 for "" (off),
 * -1 when it has none. */
int config_listen_port(const char *listen);

/* No two of vigild's servers on one port: web.listen, api.listen,
 * onvif_server.port, netip_server.port and rtsp_server.port (an empty
 * listen is none).
 * 0, or -1 with an error at the later one's path. config_put_json checks
 * it; a file is loaded anyway (the server that comes second does not
 * start, logged). */
int config_check_ports(const vigil_config_t *c, schema_errors_t *errs);

/* Before config_put_json saves a changed api.listen, web.listen, or the
 * port of ONVIF, RTSP or NETIP while that server is on (`what` "api",
 * "web", "onvif", "rtsp" or "netip"; for the last three `listen` is the
 * port alone), whether it can be listened on: 0, or -1 with
 * `err`. Set by vigild (it knows which ports its own servers hold); NULL
 * (the default): not asked. */
typedef int (*config_listen_check_fn)(const char *what, const char *listen, char *err, size_t cap);
void config_set_listen_check(config_listen_check_fn fn);

/* An alias's "a.b.c.d/prefix": the address (host order) and the prefix
 * (1..32). The address must be one a host can have (not 0/8, 127/8,
 * multicast or above) and, below /31, neither the subnet's own nor its
 * broadcast address. 0, or -1 with `err`. */
int config_cidr(const char *s, uint32_t *ip, int *prefix, char *err, size_t cap);

/* ip_aliases: no address listed twice (on any interface), and a new one
 * (not in `old`, which may be NULL) not an address the system has
 * already, as config_set_alias_check's function says. 0, or -1 with the
 * error at the later one's path. config_put_json checks it. */
int config_check_aliases(const vigil_config_t *c, const vigil_config_t *old, schema_errors_t *errs);

/* Whether `ip` (host order) may be added to `ifname` as an alias: -1
 * with `err` when it is an interface's own address. Set by vigild (src/sys
 * knows the interfaces); NULL (the default): not asked. */
typedef int (*config_alias_check_fn)(const char *ifname, uint32_t ip, char *err, size_t cap);
void config_set_alias_check(config_alias_check_fn fn);

/* display.output "1920x1080@60" as numbers, "auto" as all zero (the monitor's
 * own mode, hal_display_preferred); 0, or -1 when it is neither. */
int config_output_mode(const char *s, unsigned *w, unsigned *h, unsigned *hz);

/* ---- files ---------------------------------------------------------------------- */

typedef enum { CONFIG_YAML, CONFIG_JSON } config_format_t;

/* By the name: ".json" at the end is JSON, anything else YAML. */
config_format_t config_format(const char *path);

/* Whether `c` can be written in `fmt`: YAML takes UTF-8 text only (a
 * value loaded from a .json file may be other bytes). 0, or -1 with `err`
 * naming the setting. */
int config_check_text(const vigil_config_t *c, config_format_t fmt, char *err, size_t cap);

/* `c` as text to be read, in `fmt`: YAML with each setting's help as a
 * comment, which config_save_file leaves out (malloc'd, ends in a newline; NULL
 * when out of memory). Not redacted: the file holds the passwords. Check
 * it with config_check_text first. */
char *config_file_text(const vigil_config_t *c, config_format_t fmt);

/* Read `path` into `c`. Returns 1 if there is no such file (`c` holds the
 * defaults), 0 when loaded, -1 when it cannot be read or is invalid
 * (`c` holds the defaults; `errs` says why). */
int config_load_file(const char *path, vigil_config_t *c, schema_errors_t *errs);

/* Write `c` to `path` atomically, in the format its name says; returns
 * as config_write_atomic. */
int config_save_file(const char *path, const vigil_config_t *c, char *err, size_t cap);

/* Replace `path` with `data` so that a crash or power cut at any moment
 * leaves either the old file or the new one: write a new, exclusively
 * created PATH.XXXXXX (mode 0600, the file holds camera passwords), fsync
 * it, rename it over PATH, fsync the directory. Returns 0; -1 with `err`
 * when PATH is untouched; 1 with `err` when PATH was replaced but the
 * directory could not be synced (the rename may not survive a power cut). */
int config_write_atomic(const char *path, const char *data, size_t len, char *err, size_t cap);

/* ---- the store (thread-safe) ------------------------------------------------------------ */

/* Load `path` into the store and remember it for saves. A missing file
 * gives the defaults; an invalid one is logged field by field and the
 * defaults are used, the file left as it is (it is moved to PATH.bad when
 * a new configuration is saved over it; if no copy can be kept, nothing is
 * saved over it). Returns 0, -1 if invalid, -2 if `path` is too long to
 * keep or there is no memory to load it (nothing loaded: refuse to run
 * rather than use a shortened path or the defaults). */
int config_init(const char *path);

/* Replace the settings in force without saving (command-line options at
 * startup). `c` must be valid (schema_validate). */
void config_override(const vigil_config_t *c);

/* Snapshot of the settings in force; returns their generation. */
unsigned config_get(vigil_config_t *c);
/* A channel with its camera's name, in the alarms' messages and mails:
 * "D01-Gate", "A01-Gate" an analog input's, each kind counted from 1
 * (config_chan_no); "D01" without a name. A channel named by its number
 * alone is still CAM1 or 1, its own number. config_chan_ref_mode: the
 * analog inputs of the mode running, told once at the start (else the
 * settings'). */
void config_chan_ref_mode(int analog);
void config_chan_ref(int ch, const char *name, char *out, size_t cap);
/* The settings in force without a copy, read-only and unchanged until
 * config_unref (a reader that keeps them for long: ~250 KiB each copy);
 * *gen (may be NULL) their generation. NULL only without memory. */
const vigil_config_t *config_ref(unsigned *gen);
void config_unref(const vigil_config_t *c);
/* The tests: the allocator of the settings' copies (NULL: malloc), to
 * make one fail. */
void config_set_alloc_for_tests(void *(*alloc)(size_t));
unsigned config_generation(void);

/* The main thread reports which generation runs (for the API's status). */
void     config_mark_applied(unsigned gen);
unsigned config_applied(void);

const char *config_path(void);

typedef enum {
    CONFIG_OK = 0,
    CONFIG_EINVAL,                  /* bad JSON or values: `errs` */
    CONFIG_ENOENT,                  /* no such section */
    CONFIG_EIO,                     /* not saved, nothing changed: errs->e[0] */
    CONFIG_EUNSYNCED,               /* the file was replaced and is in force, but
                                     * its directory sync failed: errs->e[0] */
    CONFIG_ESTALE,                  /* config_put_json_at: another write came
                                     * first; nothing changed */
} config_rc_t;

/* Replace one section (`section`) or the whole document (NULL) from JSON
 * text. Settings the JSON omits get their defaults. Unknown keys are
 * errors. A camera URL equal to the redacted form of a stored one (the
 * password shown as "***") keeps the stored URL. Saved before it takes
 * effect; nothing changes on EINVAL, ENOENT and EIO. */
config_rc_t config_put_json(const char *section, const char *body, size_t len,
                            schema_errors_t *errs);

/* The same, only if the settings in force are still generation `gen`
 * (0: any), checked under the writers' lock: a client that built `body`
 * from generation `gen` cannot overwrite a newer change it has not seen. */
config_rc_t config_put_json_at(const char *section, const char *body, size_t len, unsigned gen,
                               schema_errors_t *errs);

/* ---- configuration exports (src/api/backup.c) ---------------------------------------
 * A password of the settings on its way into or out of an export: `in`
 * (as it is in memory, or as the export has it) into `out` (cap bytes,
 * enough for a sealed value), "" to leave it out. 0, or -1 to stop. */
typedef int (*config_secret_fn)(void *ctx, const char *aad, const char *in, char *out, size_t cap);

/* `c` as the YAML of an export, every password through `fn`. malloc'd, or
 * NULL with `err`. */
char *config_export_text(const vigil_config_t *c, config_secret_fn fn, void *ctx, char *err, size_t cap);

/* The settings of an export's YAML into `c`, every password through `fn`
 * (opened). As when the file is loaded, a key this vigild does not know is
 * skipped and a missing one gets its default. 0, or -1 with `errs`. */
int config_import_text(const char *text, size_t len, config_secret_fn fn, void *ctx, vigil_config_t *c,
                       schema_errors_t *errs);

/* Replace the whole configuration with `c` (an import, a reset), checked
 * as config_put_json checks a document, saved (the passwords sealed with
 * the key in force), then in force. */
config_rc_t config_replace(const vigil_config_t *c, schema_errors_t *errs);
/* The same, only over generation `gen` (config_get's): CONFIG_ESTALE,
 * nothing saved, when another write came after it. 0: whatever is there. */
config_rc_t config_replace_at(const vigil_config_t *c, unsigned gen, schema_errors_t *errs);

/* Channel `ch`'s analog picture (seven values, cameras[].pic; NULL: kept)
 * and coax protocol (NULL: kept), saved as config_put_json saves a
 * section, every other setting as it is. ENOENT: no camera there. */
config_rc_t config_camera_analog(int ch, const int *pic, const char *proto, schema_errors_t *errs);
/* Channel `ch`'s analog signal kind (cameras[].signal: "auto", "ahd"...),
 * saved as config_camera_analog saves. */
config_rc_t config_camera_signal(int ch, const char *signal, schema_errors_t *errs);

/* The settings in force as JSON text (malloc'd; NULL for an unknown
 * section). `redact` hides camera passwords. */
char *config_get_json(const char *section, int redact);

/* The schema as JSON text (malloc'd). */
char *config_schema_json(void);

#endif /* CONFIG_H */
