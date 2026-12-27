/* SPDX-License-Identifier: GPL-3.0-or-later */
/* alarm_src.c — the alarms' sources and actions by name (alarm.h): apart
 * from the engine, so that the configuration's schema links without the
 * channels. */
#include <string.h>

#include "alarm.h"
#include "channel.h"

/* ---- the sources ------------------------------------------------------------------ */

const char *const alarm_src_keys[ALARM_SRC_N + 1] = {
    "motion", "human", "face", "vehicle", "line_crossing", "intrusion", "video_loss", "tamper", "alarm_input",
    "other", "animal", "loitering", "camera_offline", "disk_full", "disk_error", "no_disk", "rec_failed", "net_down", "ip_conflict",
    "login_lockout", "plate", "raid_degraded", "nas_lost", "disk_warning", "rec_human", "rec_vehicle", "rec_animal",
    "rec_plate", "rec_face", "rec_loiter", "plate_read", "rec_slow", NULL,
};

/* i18n: the web and the screen translate them (docs/i18n.md) */
const char *const alarm_src_labels[ALARM_SRC_N] = {
    "Motion", "Human", "Face", "Vehicle", "Line crossing", "Intrusion", "Video loss", "Tamper", "Alarm input",
    "Other alarm", "Animal", "Loitering", "Camera offline", "Disk full", "Disk error", "No disk", "Recording failed",
    "Network cable unplugged", "IP address conflict", "Logins locked out", "Listed plate", "RAID degraded",
    "Network storage lost", "Disk health warning", "Person (recorder)", "Vehicle (recorder)", "Animal (recorder)",
    "Plate read (recorder)", "Face (recorder)", "Loitering (recorder)", "Plate", "Recording can't keep up",
};

_Static_assert((int)CH_EV_TYPES == (int)ALARM_SRC_CAMERA_OFFLINE && (1u << ALARM_SRC_VIDEO_LOSS) == CH_EV_VIDEO_LOSS &&
                   (1u << ALARM_SRC_OTHER) == CH_EV_OTHER && (1u << ALARM_SRC_LINE) == CH_EV_LINE &&
                   (1u << ALARM_SRC_ANIMAL) == CH_EV_ANIMAL && (1u << ALARM_SRC_LOITER) == CH_EV_LOITER,
               "the camera events come first, by their bit");

const char *alarm_src_name(int src) { return src >= 0 && src < ALARM_SRC_N ? alarm_src_keys[src] : NULL; }
const char *alarm_src_label(int src) { return src >= 0 && src < ALARM_SRC_N ? alarm_src_labels[src] : "?"; }

int alarm_src_bit(const char *name)
{
    for (int s = 0; name && s < ALARM_SRC_N; ++s)
        if (!strcmp(name, alarm_src_keys[s])) return s;
    return -1;
}

int alarm_src_per_camera(int src)
{
    return (src >= 0 && src < CH_EV_TYPES) || src == ALARM_SRC_CAMERA_OFFLINE || src == ALARM_SRC_PLATE ||
           (src >= ALARM_SRC_REC_HUMAN && src <= ALARM_SRC_REC_LOITER) || src == ALARM_SRC_PLATE_READ;
}

const char *alarm_act_name(int bit)
{
    static const char *const n[ALARM_N_ACTS] = { "popup", "toast", "buzzer", "record", "snapshot", "mail",
                                                 "center", "ptz", "telegram", "hook", "alarm_out",
                                                 "camera_out", "ftp", "tour" };
    return bit >= 0 && bit < ALARM_N_ACTS ? n[bit] : NULL;
}

const char *alarm_what_name(alarm_what_t w)
{
    return w == ALARM_REC_START ? "start" : w == ALARM_REC_STOP ? "stop" : "ack";
}

int alarm_week_armed(const unsigned char w[7][CONFIG_DAY_BYTES], const struct tm *tm)
{
    int day = (tm->tm_wday + 6) % 7;                    /* Monday first */
    int slot = tm->tm_hour * 2 + (tm->tm_min >= 30);
    return config_slot_on(w[day], slot);
}

