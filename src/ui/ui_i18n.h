/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_i18n.h — the on-screen UI's words in the language chosen
 * (ui.language).
 *
 * The code says the English text, marked: _("Save"), and a format the
 * same way, snprintf(t, sizeof t, _("%d of %d"), a, b). The translations
 * are rows of i18n/strings.tsv, one table for the screen and the web
 * interface, looked up by the English text; one that is not there stays
 * English. After adding or changing a text: scripts/i18n.py update, then
 * fill in its row (docs/i18n.md; the test `i18n` says what is missing).
 *
 *   _("text")            now, in the language in force
 *   N_("text")           in a static table: marked only; its reader says
 *                        _(table[i])
 *   ui_tn(n, "%d event", "%d events")    by number: one, else many
 *
 * The strings many pages share are also rows of UI_STRINGS below, by id:
 * TR(S_SAVE).
 */
#ifndef UI_I18N_H
#define UI_I18N_H

#include <stddef.h>

#define UI_STRINGS(X) \
    X(S_CAMERA, "Camera") \
    X(S_NETWORK, "Network") \
    X(S_STORAGE, "Storage") \
    X(S_SYSTEM, "System") \
    X(S_ACCOUNT, "Account") \
    X(S_ETHERNET, "Ethernet") \
    X(S_WIFI, "Wi-Fi") \
    X(S_LTE, "LTE") \
    X(S_DDNS, "DDNS") \
    X(S_UPNP, "UPnP") \
    X(S_SMTP, "SMTP") \
    X(S_ALARM_CENTER, "Alarm center") \
    X(S_P2P, "P2P") \
    X(S_RTMP, "RTMP") \
    X(S_QOS, "QoS") \
    X(S_LLDP, "LLDP") \
    X(S_TELEGRAM, "Telegram") \
    X(S_WEBHOOKS, "Webhooks") \
    X(S_PORTS, "Ports") \
    X(S_BASIC, "Basic") \
    X(S_SCHEDULE, "Schedule") \
    X(S_DISK_MANAGER, "Disk Manager") \
    X(S_DISK_MAINT, "Disk Maintenance") \
    X(S_DISK_QUOTA, "Disk Quota") \
    X(S_DISK_GROUPS, "Disk Groups") \
    X(S_RAID, "RAID") \
    X(S_NET_STORAGE, "Network Storage") \
    X(S_GENERAL, "General") \
    X(S_USERS, "Users") \
    X(S_GROUPS, "Groups") \
    X(S_SAVE, "Save") \
    X(S_CANCEL, "Cancel") \
    X(S_DISCARD_Q, "Discard the changes on this page?") \
    X(S_DISCARD, "Discard") \
    X(S_SAVED, "Saved") \
    X(S_NOT_MANAGED, "vigild does not manage this system (it is not OpenIPC firmware): shown, not changed.") \
    X(S_KEEP_Q, "Keep these network settings?") \
    X(S_KEEP, "Keep") \
    X(S_UNDO, "Undo") \
    X(S_DEVICE_NAME, "Device name") \
    X(S_LANGUAGE, "Language") \
    X(S_DATE_TIME, "Date and time") \
    X(S_TIME_ZONE, "Time zone") \
    X(S_DST, "Daylight saving time") \
    X(S_NTP, "NTP") \
    X(S_SYNC_NOW, "Sync now") \
    X(S_FORMAT, "Format") \
    X(S_MOUNT, "Mount") \
    X(S_UNMOUNT, "Unmount") \
    X(S_TAKE_OVER, "Take over") \
    X(S_TEST, "Test") \
    X(S_ADD, "Add") \
    X(S_EDIT, "Edit") \
    X(S_REMOVE, "Remove") \
    X(S_ADD_CAMERA, "Add camera") \
    X(S_ST_DISABLED, "Disabled") \
    X(S_ST_CONNECTING, "Connecting...") \
    X(S_ST_NO_DECODER, "No decoder") \
    X(S_ST_NO_VIDEO, "No video") \
    X(S_ST_OFFLINE, "Offline") \
    X(S_ST_AUTH, "Authentication error") \
    X(S_ST_CODEC, "Unsupported codec") \
    X(S_EXIT, "Exit") \
    X(S_LOGOUT, "Logout") \
    X(S_REBOOT, "Reboot") \
    X(S_SHUTDOWN, "Shutdown") \
    X(S_REBOOT_Q, "Reboot the recorder? Recording stops until it is back up.") \
    X(S_SHUTDOWN_Q, "Shut the recorder down? Recording stops until it is switched on again.") \
    X(S_REBOOTING, "Rebooting: recording stops cleanly first") \
    X(S_AUTO_SPLIT, "Setting up memory for mode") \
    X(S_RESTARTING, "restarting") \
    X(S_SHUTTING_DOWN, "Shutting down: recording stops cleanly first") \
    X(S_POWER_UNMANAGED, "Not here: vigild does not manage this system") \
    X(S_LOG_IN, "Log in") \
    X(S_USER, "User") \
    X(S_PASSWORD, "Password") \
    X(S_WRONG_LOGIN, "Wrong user or password") \
    X(S_NO_PERMISSION, "no permission for this") \
    X(S_LOGGED_OUT, "Logged out") \
    X(S_BACKUP, "Backup") \
    X(S_SEARCH, "Search") \
    X(S_JOBS, "Jobs") \
    X(S_CHANNEL, "Channel") \
    X(S_DISK, "Disk") \
    X(S_CAPACITY, "Capacity") \
    X(S_USED, "Used") \
    X(S_MODE, "Mode") \
    X(S_GROUP, "Group") \
    X(S_STATE, "State") \
    X(S_HEALTH, "Health") \
    X(S_RECORD, "Record") \
    X(S_READ_ONLY, "Read only") \
    X(S_NOT_USED, "Not used") \
    X(S_COPY, "Copy") \
    X(S_DISKS_NOTE, "Mode: Record: new video goes to the disk of its group with the most room, and when all of " \
                    "the group's disks are full its oldest video is overwritten. Read only: its recordings are " \
                    "played back, nothing is written. Not used: nothing is recorded onto it. A disk is known by " \
                    "its filesystem's ID wherever it is plugged in; which channels record onto which disks: " \
                    "Disk Groups. Capacity, of one recorded onto: the most its recordings may take there. " \
                    "Health: the disk's SMART, in Disk Maintenance.") \
    X(S_NONE, "none") \
    X(S_DAYS, "days") \
    X(S_NO_LIMIT, "no limit") \
    X(S_QUOTAS, "Quotas") \
    X(S_NAME, "Name") \
    X(S_CHANNELS, "Channels") \
    X(S_MAIN_STREAMS, "Main streams") \
    X(S_SUB_STREAMS, "Sub-streams") \
    X(S_NO_QUOTAS, "No quotas: every channel may use the whole disk.") \
    X(S_ADD_QUOTA, "Add quota") \
    X(S_NEW_QUOTA, "New quota") \
    X(S_QUOTA_CHANNELS_HELP, "Lit: in this quota. A channel is in one quota at most: lit here, it leaves the one " \
                             "it was in. Dimmed: no camera yet.") \
    X(S_MAX_SIZE_GB, "Max size (GB)") \
    X(S_MAX_DAYS, "Max days") \
    X(S_DONE, "Done") \
    X(S_RECORD_MODE, "Record Mode") \
    X(S_SNAPSHOT, "Snapshot") \
    X(S_MAIN_STREAM, "Main stream") \
    X(S_SUB_STREAM, "Sub stream") \
    X(S_ALL, "All") \
    X(S_AUTO, "Auto") \
    X(S_MANUAL, "Manual") \
    X(S_STOP, "Stop") \
    X(S_ON, "On") \
    X(S_OFF, "Off") \
    X(S_EV_CONTINUOUS, "Continuous") \
    X(S_EV_MOTION, "Motion") \
    X(S_EV_ALARM, "Alarm") \
    X(S_EV_AI, "AI") \
    X(S_EV_POS, "POS") \
    X(S_DRAW, "Draw") \
    X(S_ERASE, "Erase") \
    X(S_COPY_DAY, "Copy to every day") \
    X(S_ALWAYS, "Always") \
    X(S_CLEAR, "Clear") \
    X(S_SNAP_EVERY, "Continuous: a picture every (s)") \
    X(S_QUOTA_NOTE, "A quota limits what its channels keep: their recordings together stay within its size, the " \
                    "oldest of them going first, and none is kept longer than its days (checked once a minute). " \
                    "A channel in no quota is limited only by the disk (Basic: when the disk is full).")

typedef enum {
#define UI_STR_ID(id, en) id,
    UI_STRINGS(UI_STR_ID)
#undef UI_STR_ID
    S_COUNT
} ui_str_t;

/* The text of `id` in the language in force. */
const char *ui_tr(ui_str_t id);
#define TR(id) ui_tr(id)

/* English text `en` in the language in force: a string that stays (the
 * built-in table's), or `en` itself where there is no translation. Any
 * thread. The table's formats take the same arguments in the same order
 * as the English ones (checked by scripts/i18n.py), hence format_arg. */
const char *ui_t(const char *en) __attribute__((format_arg(1)));
#define _(s)  ui_t(s)
#define N_(s) s
/* ... of two forms, by `n`: `one` for 1, `many` else. */
const char *ui_tn(long n, const char *one, const char *many) __attribute__((format_arg(2), format_arg(3)));

/* A message made elsewhere in the recorder (a camera's answer, a disk's
 * state, an event), where it is shown: ui_t's, or, for one put together as
 * "what: why" or "this; that" and not known whole, each part's. One with
 * numbers is the row with {0}, {1}... for them. The main thread's only; good
 * for the next few calls. */
const char *ui_tm(const char *msg);
/* A setting's stored choice ("overwrite") as shown: its name's translation
 * ("Overwrite"), or the choice itself. */
const char *ui_t_choice(const char *value);
/* `s` in capitals, Latin accents and Cyrillic too, into `out`. */
void ui_upper(char *out, size_t cap, const char *s);
/* The words of that kind, compared as they are and translated where shown
 * (not used: here for scripts/i18n.py, which reads the core's messages from
 * its code). */
#define UI_CODE_WORDS \
    N_("recording") N_("ready") N_("read-only") N_("offline") N_("online") N_("error") N_("off") N_("on") \
    N_("mounted") N_("not mounted") N_("waiting for disk") N_("system") N_("raid member") N_("scanning") N_("down") \
    N_("no decoder") N_("bad address") N_("no video") N_("video loss") N_("connecting") N_("connected") \
    N_("disabled") N_("REC on") N_("REC failed") N_("REC dropped") N_("REC disk full") N_("restarted") \
    N_("removed") N_("no signal") N_("config applied") N_("clock set") N_("clean") N_("active") N_("degraded") \
    N_("inactive") N_("missing") N_("not running") N_("half") N_("full") N_("changed") N_("start") N_("stop") \
    N_("main") N_("sub") N_("Plate read") N_("sent") N_("updated") N_("no camera")

/* The languages there are: codes ("en") and names in their own language
 * ("English"); NULL past the last. */
const char *ui_i18n_code(int i);
const char *ui_i18n_name(int i);

/* Use language `code` (an unknown one: English). 1 when that changed it. */
int ui_i18n_set(const char *code);
/* 1 when `code` is another language than the one in force. */
int ui_i18n_other(const char *code);

/* For the tests: every marked text through `fn` instead (NULL: as usual). */
void ui_i18n_hook(const char *(*fn)(const char *en));

#endif /* UI_I18N_H */
