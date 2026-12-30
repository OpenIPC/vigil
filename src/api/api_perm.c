/* SPDX-License-Identifier: GPL-3.0-or-later */
/* api_perm.c — which permission each endpoint needs (api_int.h). One
 * table, read before any request is dispatched: an endpoint added later
 * gets "system" until it is listed here, never "anyone". */
#include <stdio.h>
#include <string.h>

#include "api_int.h"
#include "users.h"

/* `uri` is `p` or below it ("p/..."). */
static int at(const char *uri, const char *p)
{
    size_t n = strlen(p);
    return !strncmp(uri, p, n) && (uri[n] == 0 || uri[n] == '/');
}

static const struct { const char *key; unsigned perm; } SECTIONS[] = {
    { "cameras", PERM_CAMERAS }, { "discovery", PERM_CAMERAS },
    { "record", PERM_STORAGE }, { "snapshot", PERM_STORAGE }, { "schedule", PERM_STORAGE }, { "quota", PERM_STORAGE },
    { "nas", PERM_STORAGE },
    { "ddns", PERM_NETWORK }, { "upnp", PERM_NETWORK }, { "smtp", PERM_NETWORK },
    /* Where the alarms' pictures and clips go (and their credentials):
     * the network's and the alarm rules' (system) both, so a network-only
     * account cannot send them to a place of its own. */
    { "telegram", PERM_NETWORK | PERM_SYSTEM }, { "hooks", PERM_NETWORK | PERM_SYSTEM },
    /* The cameras' streams sent to a server: as the alarms' pictures. */
    { "rtmp_push", PERM_NETWORK | PERM_SYSTEM },
    /* Who gets in from outside, and through what. */
    { "plugins", PERM_NETWORK | PERM_USERS },
    { "alarm", PERM_NETWORK }, { "qos", PERM_NETWORK }, { "lldp", PERM_NETWORK }, { "onvif_server", PERM_NETWORK },
    /* What leaves the recorder for the OpenIPC Club, and its key. */
    { "samples", PERM_NETWORK },
    { "netip_server", PERM_NETWORK }, { "network", PERM_NETWORK }, { "ip_aliases", PERM_NETWORK },
    { "time", PERM_SYSTEM }, { "ui", PERM_SYSTEM }, { "display", PERM_SYSTEM },
    /* What the alarms do: the buzzer's GPIO, mails, the alarm center. */
    { "alarm_rules", PERM_SYSTEM }, { "alarm_actions", PERM_SYSTEM },
    /* The live view's layout and page: what the screen's Split and page
     * arrows change, which need no login there either. */
    { "live", PERM_LIVE },
    /* api.auth and api.user decide who gets in at all; web, who reaches
     * the console; rtsp_server.auth, who sees every camera. */
    { "api", PERM_USERS }, { "web", PERM_USERS }, { "rtsp_server", PERM_USERS },
    /* Where the neural networks' files are read from, and which plate set. */
    { "models", PERM_SYSTEM },
};

unsigned api_perm_needed(const char *method, const char *uri)
{
    int get = !strcmp(method, "GET") || !strcmp(method, "HEAD");
    if (!strcmp(uri, "/api/v1/status") || !strcmp(uri, "/api/v1/ws")) return PERM_LIVE;
    /* The alarms listed, and acknowledging them: whoever watches the screen. */
    /* ... but the buzzer's test sounds at the recorder: Actions' (system). */
    if (!strcmp(uri, "/api/v1/alarms/buzzer_test")) return PERM_SYSTEM;
    if (at(uri, "/api/v1/alarms")) return PERM_LIVE;
    if (!strcmp(uri, "/api/v1/schema") || !strcmp(uri, "/api/v1/me") || at(uri, "/api/v1/jobs")) return 0;
    /* Every permission over the configuration: "remote" (the zero
     * channel's, web.c) and "talk" give no say in it, and a group with
     * all the others always could. */
    if (!strcmp(uri, "/api/v1/config")) return get ? PERM_SYSTEM : PERM_ALL & ~(PERM_REMOTE | PERM_TALK);
    /* The event rules are seen with the live view, as the screen's Events
     * pages show them (their editors read only); written with system. */
    if (!strcmp(uri, "/api/v1/config/alarm_rules") && get) return PERM_LIVE;
    /* The Split menu's views: chosen by whoever watches, made with system. */
    if (!strcmp(uri, "/api/v1/config/views") && get) return PERM_LIVE;
    if (!strncmp(uri, "/api/v1/config/", 15)) {
        for (size_t i = 0; i < sizeof SECTIONS / sizeof SECTIONS[0]; ++i)
            if (!strcmp(uri + 15, SECTIONS[i].key)) return SECTIONS[i].perm;
        return PERM_SYSTEM;
    }
    /* Recordings: playing and exporting them; freeing or taking a pool over is storage work. */
    /* A lost thing's search reads the recordings only: playback, whatever the method. */
    if (at(uri, "/api/v1/record/lost")) return PERM_PLAYBACK;
    if (at(uri, "/api/v1/record"))
        return get ? PERM_PLAYBACK : PERM_STORAGE;
    /* The alarm log is what the live view shows as it happens (events,
     * a camera offline, recording failing): a viewer may read it. The
     * system and operation logs (addresses, users, who did what) are an
     * administrator's: "system", the default below. */
    if (at(uri, "/api/v1/logs/alarms")) return PERM_LIVE;
    /* Their tests send a picture there too. */
    if (at(uri, "/api/v1/network/telegram") || at(uri, "/api/v1/network/hooks")) return PERM_NETWORK | PERM_SYSTEM;
    if (at(uri, "/api/v1/plugins")) return PERM_NETWORK | PERM_USERS;
    if (at(uri, "/api/v1/rights")) return PERM_USERS;
    if (at(uri, "/api/v1/network")) return PERM_NETWORK;
    /* The whole configuration, the accounts with it, in or out; a reset
     * removes every user. */
    if (at(uri, "/api/v1/system/config") || at(uri, "/api/v1/system/reset")) return PERM_SYSTEM | PERM_USERS;
    if (at(uri, "/api/v1/system")) return PERM_SYSTEM;
    if (!strncmp(uri, "/api/v1/disks", 13) || at(uri, "/api/v1/storage")) return PERM_STORAGE;
    /* Files written on the recorder's disks and shares; a download to the
     * browser is the recordings' (playback). */
    if (at(uri, "/api/v1/backup")) return PERM_BACKUP;
    /* A picture of a camera is what its live view shows; the kept ones are
     * like recordings (and removing one is the storage's). */
    int ch, used = 0;
    if (sscanf(uri, "/api/v1/channels/%d/snapshot%n", &ch, &used) == 1 && used &&
        (!uri[used] || !strcmp(uri + used, ".jpg")))
        return PERM_LIVE;
    if (at(uri, "/api/v1/snapshots")) return get ? PERM_PLAYBACK : PERM_STORAGE;
    /* Moving a camera is its own permission, reading its PTZ too. */
    used = 0;
    if (sscanf(uri, "/api/v1/channels/%d/ptz%n", &ch, &used) == 1 && used && !uri[used]) return PERM_PTZ;
    /* An analog camera's controls up the coax (its OSD menu, its lens) are
     * moving it as PTZ is; its picture in the decoder is its settings. */
    used = 0;
    if (sscanf(uri, "/api/v1/channels/%d/coax%n", &ch, &used) == 1 && used && !uri[used]) return PERM_PTZ;
    used = 0;
    if (sscanf(uri, "/api/v1/channels/%d/picture%n", &ch, &used) == 1 && used && !uri[used]) return PERM_CAMERAS;
    used = 0;
    if (sscanf(uri, "/api/v1/channels/%d/signal%n", &ch, &used) == 1 && used && !uri[used]) return PERM_CAMERAS;
    /* Talking to a camera is heard wherever it stands: its own, apart
     * from watching it; asking whether it can, too. */
    used = 0;
    if (sscanf(uri, "/api/v1/channels/%d/talk%n", &ch, &used) == 1 && used && !uri[used]) return PERM_TALK;
    /* What a camera detects is the camera's settings (writing it changes
     * the camera); the detections found again are like the recordings. */
    used = 0;
    if (sscanf(uri, "/api/v1/channels/%d/detection%n", &ch, &used) == 1 && used && !uri[used]) return PERM_CAMERAS;
    /* A camera's own settings, its log, its reboot (.../camera/reboot): as above. */
    used = 0;
    if (sscanf(uri, "/api/v1/channels/%d/camera%n", &ch, &used) == 1 && used && (!uri[used] || uri[used] == '/'))
        return PERM_CAMERAS;
    /* the recorder's own detection: Events > Recorder events' figures, the Alarm pages' (live) */
    if (!strcmp(uri, "/api/v1/ai/recorder")) return PERM_LIVE;
    /* the models: seen with Recorder events (live); fetched, downloaded
     * (onto the disk, and models.plates set) and removed with system */
    if (at(uri, "/api/v1/ai/models")) return get ? PERM_LIVE : PERM_SYSTEM;
    if (at(uri, "/api/v1/ai")) return PERM_PLAYBACK;
    /* What the recorder sends the OpenIPC Club: its samples settings'. */
    if (at(uri, "/api/v1/samples")) return PERM_NETWORK;
    if (!strncmp(uri, "/api/v1/discovery", 17) || at(uri, "/api/v1/channels")) return PERM_CAMERAS;
    if (!strncmp(uri, "/api/v1/users", 13) || !strncmp(uri, "/api/v1/groups", 14)) return PERM_USERS;
    return PERM_SYSTEM;
}
