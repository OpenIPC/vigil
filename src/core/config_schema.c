/* SPDX-License-Identifier: GPL-3.0-or-later */
/* config_schema.c — every vigild setting, as data (see schema.h). A new
 * setting is a row here plus its member in vigil_config_t. */
#define _DEFAULT_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "view_tiles.h"
#include "alarm.h"
#include "autoreboot.h"
#include "cJSON.h"
#include "config.h"
#include "disc_proto.h"
#include "overscan.h"
#include "picture.h"
#include "plate.h"
#include "recdet.h"
#include "rtmp_proto.h"
#include "loiter.h"
#include "seg_writer.h"
#include "source.h"

/* A host name or address (an IPv6 literal without brackets). */
static int check_cam_host(const char *v, char *msg, size_t cap)
{
    for (const unsigned char *p = (const unsigned char *)v; *p; ++p)
        if (*p <= 0x20 || *p == 0x7f || strchr("/?#@[]\\\"'", *p)) {
            snprintf(msg, cap, "a host name or address, nothing else");
            return -1;
        }
    return 0;
}

/* An HTTP or RTSP request path: it goes on the request line as it is. */
static int check_cam_path(const char *v, char *msg, size_t cap)
{
    if (!*v) return 0;
    if (v[0] != '/') {
        snprintf(msg, cap, "must start with /");
        return -1;
    }
    for (const unsigned char *p = (const unsigned char *)v; *p; ++p)
        if (*p <= 0x20 || *p == 0x7f) {
            snprintf(msg, cap, "no spaces or control characters (write a space as %%20)");
            return -1;
        }
    return 0;
}

static int check_abs_path(const char *v, char *msg, size_t cap, int empty_ok)
{
    if (!*v && empty_ok) return 0;
    if (v[0] != '/') {
        snprintf(msg, cap, "must be an absolute path");
        return -1;
    }
    return 0;
}

/* "." and ".." are refused: the directory is judged by the part of the path
 * that exists (rec_place.c), and a ".." in the part still to be created
 * could climb out of the disk it names. */
static int check_rec_path(const char *v, char *msg, size_t cap)
{
    if (check_abs_path(v, msg, cap, 1) < 0) return -1;
    for (const char *p = v; *p; ) {
        while (*p == '/') ++p;
        size_t n = strcspn(p, "/");
        if ((n == 1 && p[0] == '.') || (n == 2 && p[0] == '.' && p[1] == '.')) {
            snprintf(msg, cap, "must not contain \".\" or \"..\"");
            return -1;
        }
        p += n;
    }
    return 0;
}
static int check_shadow(const char *v, char *msg, size_t cap) { return check_abs_path(v, msg, cap, 0); }

/* "port" or "a.b.c.d:port" (IPv4: CivetWeb is built without IPv6); "" =
 * no API. */
static int check_listen(const char *v, char *msg, size_t cap)
{
    if (!*v) return 0;
    const char *colon = strrchr(v, ':');
    const char *port = colon ? colon + 1 : v;
    char *end;
    long p = strtol(port, &end, 10);
    if (end == port || *end || p < 1 || p > 65535) {
        snprintf(msg, cap, "needs a port 1..65535 (\"8080\" or \"0.0.0.0:8080\")");
        return -1;
    }
    if (colon) {
        char addr[INET_ADDRSTRLEN];
        struct in_addr a;
        size_t n = (size_t)(colon - v);
        if (n >= sizeof addr) n = sizeof addr - 1;
        memcpy(addr, v, n);
        addr[n] = 0;
        if (inet_pton(AF_INET, addr, &a) != 1) {
            snprintf(msg, cap, "'%s' is not an IPv4 address", addr);
            return -1;
        }
    }
    return 0;
}

static int check_user(const char *v, char *msg, size_t cap)
{
    if (!*v || strpbrk(v, ": /")) {
        snprintf(msg, cap, "must be an account name");
        return -1;
    }
    return 0;
}


/* ---- management settings -------------------------------------------------------- */

const char *const config_day_keys[7] = { "mon", "tue", "wed", "thu", "fri", "sat", "sun" };

/* One letter a half hour, - off: the row's own letter (C continuous, M
 * motion, A alarm, I AI, P POS; any of them counts as on), or an older
 * entry's C and M (config_sched_bits). */
static int check_slots(const char *v, char *msg, size_t cap)
{
    if (strlen(v) != CONFIG_DAY_SLOTS || strspn(v, "CMAIP-") != CONFIG_DAY_SLOTS) {
        snprintf(msg, cap, "must be %d letters, one per half hour: C, M, A, I or P (on), - (off)",
                 CONFIG_DAY_SLOTS);
        return -1;
    }
    return 0;
}

/* An alarm rule's arming week: one letter a half hour, A armed, - not. */
static int check_arm(const char *v, char *msg, size_t cap)
{
    if (strlen(v) != CONFIG_DAY_SLOTS || strspn(v, "A-") != CONFIG_DAY_SLOTS) {
        snprintf(msg, cap, "must be %d letters, one per half hour: A (armed), - (not)", CONFIG_DAY_SLOTS);
        return -1;
    }
    return 0;
}

/* "1,3,5": channels, separated by commas. */
static int check_channels(const char *v, char *msg, size_t cap)
{
    for (const char *p = v; *p;) {
        while (*p == ',' || *p == ' ') ++p;
        if (!*p) break;
        char *end;
        long n = strtol(p, &end, 10);
        if (end == p || n < 1 || n > CHANNEL_MAX || (*end && *end != ',' && *end != ' ')) {
            snprintf(msg, cap, "channels 1..%d, separated by commas", CHANNEL_MAX);
            return -1;
        }
        p = end;
    }
    return 0;
}

/* An alarm rule's day: 48 letters outside, A armed, - not; a bit each
 * inside (config_slot_on). */
static int day_parse(const char *v, void *dst, size_t size, char *msg, size_t cap)
{
    if (check_arm(v, msg, cap) < 0) return -1;
    unsigned char *d = dst;
    memset(d, 0, size);
    for (int i = 0; i < CONFIG_DAY_SLOTS && (size_t)(i >> 3) < size; ++i)
        if (v[i] == 'A') d[i >> 3] = (unsigned char)(d[i >> 3] | 1u << (i & 7));
    return 0;
}

static void day_format(const void *src, size_t size, char *out, size_t cap)
{
    const unsigned char *d = src;
    size_t i = 0;
    for (; i < CONFIG_DAY_SLOTS && i + 1 < cap; ++i) out[i] = (i >> 3) < size && d[i >> 3] >> (i & 7) & 1 ? 'A' : '-';
    if (cap) out[i] = 0;
}

static const schema_codec_t k_day_codec = { day_parse, day_format, CONFIG_DAY_SLOTS };

/* A schedule's day: 48 letters outside (check_slots), 3 bits each inside
 * (config_sched_letter). */
static int sched_day_parse(const char *v, void *dst, size_t size, char *msg, size_t cap)
{
    if (check_slots(v, msg, cap) < 0) return -1;
    if (size < CONFIG_SCHED_DAY_BYTES) return -1;
    memset(dst, 0, size);
    for (int i = 0; i < CONFIG_DAY_SLOTS; ++i) config_sched_set_letter(dst, i, v[i]);
    return 0;
}

static void sched_day_format(const void *src, size_t size, char *out, size_t cap)
{
    size_t i = 0;
    for (; size >= CONFIG_SCHED_DAY_BYTES && i < CONFIG_DAY_SLOTS && i + 1 < cap; ++i)
        out[i] = config_sched_letter(src, (int)i);
    if (cap) out[i] = 0;
}

static const schema_codec_t k_sched_day_codec = { sched_day_parse, sched_day_format, CONFIG_DAY_SLOTS };

/* Channels "1,3" outside, a mask (bit k: CAMk+1) inside; written back in
 * order, without spaces. */
static int chans_parse(const char *v, void *dst, size_t size, char *msg, size_t cap)
{
    if (check_channels(v, msg, cap) < 0) return -1;
    uint64_t m = 0;
    for (const char *p = v; *p;) {
        while (*p == ',' || *p == ' ') ++p;
        if (!*p) break;
        char *end;
        long n = strtol(p, &end, 10);
        m |= 1ull << (n - 1);
        p = end;
    }
    if (size == sizeof m) memcpy(dst, &m, sizeof m);
    return 0;
}

static void chans_format(const void *src, size_t size, char *out, size_t cap)
{
    uint64_t m = 0;
    if (size == sizeof m) memcpy(&m, src, sizeof m);
    if (cap) out[0] = 0;
    for (int k = 0; k < CHANNEL_MAX; ++k) {
        if (!(m >> k & 1)) continue;
        size_t l = strlen(out);
        snprintf(out + l, cap - l, "%s%d", l ? "," : "", k + 1);
    }
}

/* "1,2,...,CHANNEL_MAX": 9 one-digit, the rest two, commas between */
static const schema_codec_t k_chans_codec = { chans_parse, chans_format, 2 * 9 - 1 + (CHANNEL_MAX - 9) * 3 };

/* Alarm outputs "1,2" outside (1..ALARM_OUTS_MAX), a byte's bits inside. */
static int outs_parse(const char *v, void *dst, size_t size, char *msg, size_t cap)
{
    unsigned m = 0;
    for (const char *p = v; *p;) {
        while (*p == ',' || *p == ' ') ++p;
        if (!*p) break;
        char *end;
        long n = strtol(p, &end, 10);
        if (end == p || n < 1 || n > ALARM_OUTS_MAX || (*end && *end != ',' && *end != ' ')) {
            snprintf(msg, cap, "alarm outputs 1..%d, separated by commas", ALARM_OUTS_MAX);
            return -1;
        }
        m |= 1u << (n - 1);
        p = end;
    }
    if (size == 1) *(unsigned char *)dst = (unsigned char)m;
    return 0;
}

static void outs_format(const void *src, size_t size, char *out, size_t cap)
{
    unsigned m = size == 1 ? *(const unsigned char *)src : 0;
    if (cap) out[0] = 0;
    for (int k = 0; k < ALARM_OUTS_MAX; ++k) {
        if (!(m >> k & 1)) continue;
        size_t l = strlen(out);
        snprintf(out + l, cap - l, "%s%d", l ? "," : "", k + 1);
    }
}

static const schema_codec_t k_outs_codec = { outs_parse, outs_format, 2 * ALARM_OUTS_MAX - 1 };

/* A target's or a group's name: letters, digits, "-", "_"; 1..23. */
static int check_name(const char *v, char *msg, size_t cap)
{
    size_t n = strspn(v, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_");
    if (v[n] || n > 23) {
        snprintf(msg, cap, "letters, digits, - and _ only, at most 23");
        return -1;
    }
    return 0;
}

/* A view's name, as it is in the Split menu. */
static int check_view_name(const char *v, char *msg, size_t cap)
{
    size_t n = strlen(v);
    int bad = !n || v[0] == ' ' || v[n - 1] == ' ';
    for (size_t i = 0; i < n && !bad; ++i) bad = (unsigned char)v[i] < 0x20 || v[i] == 0x7f;
    if (bad) {
        snprintf(msg, cap, "a name, without spaces around it");
        return -1;
    }
    return 0;
}

static int check_view_tiles(const char *v, char *msg, size_t cap)
{
    view_tile_t t[VIEW_TILES_MAX];
    return view_tiles_parse(v, t, msg, cap) < 0 ? -1 : 0;
}

/* A share's name, its mount point's: a-z, 0-9, "-", "_"; 1..16. */
static int check_nas_name(const char *v, char *msg, size_t cap)
{
    size_t n = strspn(v, "abcdefghijklmnopqrstuvwxyz0123456789-_");
    if (v[n] || !n || n > CONFIG_NAS_NAME_MAX) {
        snprintf(msg, cap, "a-z, 0-9, - and _ only, 1 to %d", CONFIG_NAS_NAME_MAX);
        return -1;
    }
    return 0;
}

/* A disk by what stays when the devices are named anew: uuid:, label:,
 * or dev: (the device's name, which does not stay). */
static int check_disk_id(const char *v, char *msg, size_t cap)
{
    if (!*v) return 0;
    const char *val = !strncmp(v, "uuid:", 5) || !strncmp(v, "dev:", 4) ? strchr(v, ':') + 1
                    : !strncmp(v, "label:", 6) ? v + 6 : NULL;
    size_t n = val ? strspn(val, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.") : 0;
    if (!val || !*val || val[n]) {
        snprintf(msg, cap, "uuid:<filesystem UUID>, label:<label> or dev:<device>");
        return -1;
    }
    return 0;
}

/* A directory under a mount point: relative, no "." or "..". */
static int check_rel_dir(const char *v, char *msg, size_t cap)
{
    if (v[0] == '/') {
        snprintf(msg, cap, "relative to the disk (rec, nvr/rec)");
        return -1;
    }
    char abs[80];
    snprintf(abs, sizeof abs, "/%s", v);
    return check_rec_path(abs, msg, cap);
}

/* "all", "" or channels. */
static int check_group_cams(const char *v, char *msg, size_t cap)
{
    return strcmp(v, "all") ? check_channels(v, msg, cap) : 0;
}

/* The AI Events bar's kinds: "all", "" or some of them. */
const char *const config_feed_kinds[] = { "human", "face", "vehicle", "plate", "line_crossing", "intrusion", "animal",
                                          "loitering", NULL };
static int check_feed_kinds(const char *v, char *msg, size_t cap)
{
    if (!strcmp(v, "all")) return 0;
    for (const char *p = v; *p;) {
        size_t n = strcspn(p, ",");
        int k = 0;
        while (config_feed_kinds[k] && (strlen(config_feed_kinds[k]) != n || memcmp(config_feed_kinds[k], p, n))) ++k;
        if (!config_feed_kinds[k]) {
            snprintf(msg, cap, "all, or some of human, face, vehicle, plate, line_crossing, intrusion, animal, loitering, "
                               "separated by commas");
            return -1;
        }
        p += n;
        if (*p) ++p;
    }
    return 0;
}

/* The schedule's kinds of event, SCHED_EV_* order. */
static const char *const k_event_words[SCHED_EV_KINDS] = { "continuous", "motion", "alarm", "ai", "pos" };

/* `events`' words, separated by commas (or spaces), as SCHED_EV_* bits
 * into `bits`; the count of words that are no kind of event. */
static int events_scan(const char *events, unsigned *bits)
{
    unsigned b = 0;
    int bad = 0;
    for (const char *p = events; p && *p;) {
        p += strspn(p, ", ");
        size_t n = strcspn(p, ", ");
        if (!n) break;
        int k = 0;
        while (k < SCHED_EV_KINDS && (strlen(k_event_words[k]) != n || strncmp(p, k_event_words[k], n))) ++k;
        if (k < SCHED_EV_KINDS) b |= 1u << k;
        else ++bad;
        p += n;
    }
    *bits = b;
    return bad;
}

/* "" or kinds of event: continuous, motion, alarm, ai, pos. */
static int check_events(const char *v, char *msg, size_t cap)
{
    unsigned b;
    if (!events_scan(v, &b)) return 0;
    snprintf(msg, cap, "continuous, motion, alarm, ai, pos, separated by commas");
    return -1;
}

unsigned config_events_bits(const char *events)
{
    unsigned b;
    events_scan(events, &b);
    return b;
}

/* A host name or an IPv4 address; "" = not set. */
static int check_host(const char *v, char *msg, size_t cap)
{
    if (!*v) return 0;
    size_t n = strspn(v, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-_");
    if (v[n] || v[0] == '-' || v[0] == '.') {
        snprintf(msg, cap, "must be a host name or an IPv4 address");
        return -1;
    }
    return 0;
}

/* Text that goes into mount options, a URL or a command's configuration:
 * no quotes, backslashes or white space, which every one of them reads in
 * its own way. */
static int check_word(const char *v, char *msg, size_t cap)
{
    if (strpbrk(v, "\"'\\ \t\r\n`$")) {
        snprintf(msg, cap, "must not contain spaces, line breaks, quotes, backslashes, ` or $");
        return -1;
    }
    return 0;
}

/* An FTP server's directory: no control characters (a line break would
 * end the command it is sent in), no backslash, no ".." part. */
static int check_ftp_path(const char *v, char *msg, size_t cap)
{
    for (const unsigned char *p = (const unsigned char *)v; *p; ++p)
        if (*p < 0x20 || *p == 0x7f || *p == '\\') {
            snprintf(msg, cap, "no control characters or backslashes");
            return -1;
        }
    for (const char *p = v; (p = strstr(p, "..")) != NULL; p += 2)
        if ((p == v || p[-1] == '/') && (!p[2] || p[2] == '/')) {
            snprintf(msg, cap, "no \"..\" in it");
            return -1;
        }
    return 0;
}

static int check_mount_opts(const char *v, char *msg, size_t cap)
{
    size_t n = strspn(v, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789=,._-:/");
    if (v[n]) {
        snprintf(msg, cap, "mount options: letters, digits and = , . _ - : / only");
        return -1;
    }
    if (strstr(v, "pass") || strstr(v, "cred")) {
        snprintf(msg, cap, "give the password in its own setting");
        return -1;
    }
    return 0;
}

/* "a@b.c, d@e.f" */
static int check_mails(const char *v, char *msg, size_t cap)
{
    for (const char *p = v; *p;) {
        while (*p == ' ' || *p == ',') ++p;
        if (!*p) break;
        size_t n = strcspn(p, ", ");
        const char *at = memchr(p, '@', n);
        int bad = !at || at == p || at == p + n - 1 || memchr(at + 1, '@', (size_t)(p + n - at - 1));
        for (size_t i = 0; i < n && !bad; ++i) bad = strchr("<>\"'\\`$;", p[i]) != NULL;
        if (bad) {
            snprintf(msg, cap, "'%.*s' is not a mail address", (int)(n > 40 ? 40 : n), p);
            return -1;
        }
        p += n;
    }
    return 0;
}

/* "eth0,wlan0": interface names, comma separated. */
static int check_ifaces(const char *v, char *msg, size_t cap)
{
    for (const char *p = v; *p; ++p)
        if (!(isalnum((unsigned char)*p) || strchr("_-.@:, ", *p))) {
            snprintf(msg, cap, "interface names, separated by commas");
            return -1;
        }
    return 0;
}

/* "10.0.1.5,10.0.2.0": IPv4 addresses, comma separated. */
static int check_targets(const char *v, char *msg, size_t cap)
{
    for (const char *p = v; *p; ) {
        while (*p == ',' || *p == ' ') ++p;
        size_t n = strcspn(p, ", ");
        char a[16];
        uint32_t ip;
        if (!n) break;
        if (n >= sizeof a) n = sizeof a - 1;
        memcpy(a, p, n);
        a[n] = 0;
        if (disc_ip_parse(a, &ip) < 0) {
            snprintf(msg, cap, "'%s' is not an IPv4 address", a);
            return -1;
        }
        p += strcspn(p, ", ");
    }
    return 0;
}

static int check_mail(const char *v, char *msg, size_t cap)
{
    if (strchr(v, ',')) {
        snprintf(msg, cap, "one address");
        return -1;
    }
    return check_mails(v, msg, cap);
}

static int check_http_url(const char *v, char *msg, size_t cap)
{
    if (!*v) return 0;
    if (strncmp(v, "http://", 7) && strncmp(v, "https://", 8)) {
        snprintf(msg, cap, "must start with http:// or https://");
        return -1;
    }
    return check_word(v, msg, cap);
}

static int check_url_path(const char *v, char *msg, size_t cap)
{
    if (v[0] != '/') {
        snprintf(msg, cap, "must start with /");
        return -1;
    }
    return check_word(v, msg, cap);
}

static const char *const off_on[] = { "off", "on", NULL };
static const char *const rec_modes[] = { "auto", "manual", "stop", NULL };
static const char *const sched_kinds[] = { "record", "snapshot", NULL };
/* "": an older file's entry, its letters C, M and - (config_sched_bits). */
static const char *const sched_events[] = { "", "continuous", "motion", "alarm", "ai", "pos", NULL };
static const char *const coax_protocols[] = { "auto", "pelco", "acp16", "acp8", "tvi", "cvi", NULL };
static const char *const analog_signals[] = { "auto", "ahd", "cvi", "tvi", "cvbs", NULL };
static const char *const cam_protocols[] = { "", "rtsp", "netip", "dahua", "hikvision", "rtmp", "rtmps", "hls", "hlss", "capture", NULL };
static const char *const cam_streams[] = { "main", "sub", NULL };
static const char *const cam_transports[] = { "auto", "dvrip", "dhip", NULL };
static const char *const zero_codecs[] = { "h264", "h265", NULL };
static const char *const snapshot_sources[] = { "auto", "camera", "nvr", NULL };
static const char *const events_modes[] = { "auto", "netip", "onvif", "majestic", "off", NULL };
static const char *const metadata_modes[] = { "auto", "on", "off", NULL };
static const char *const rec_detect_modes[] = { "off", "low", "normal", "high", "motion", NULL };
static const char *const rec_sens_modes[] = { "low", "normal", "high", NULL };
static const char *const ai_push_modes[] = { "auto", "plates", "people", "faces", "all", "off", NULL };
static const char *const audio_modes[] = { "auto", "off", NULL };
static const char *const ptz_modes[] = { "auto", "netip", "onvif", "dahua", "hikvision", "off", NULL };
static const char *const talk_modes[] = { "auto", "netip", "onvif", "off", NULL };
static const char *const on_full_values[] = { "overwrite", "stop", NULL };
static const char *const block_values[] = { "time", "size", NULL };
static const char *const rec_roles[] = { "record", "redundant", "read-only", NULL };
static const char *const nas_types[] = { "smb", "nfs", "ftp", NULL };
static const char *const ddns_providers[] = { "dyndns", "noip", "freedns", "custom", NULL };
static const char *const smtp_security[] = { "none", "starttls", "tls", NULL };
static const char *const alarm_protocols[] = { "http", NULL };
static const char *const languages[] = { "en", "es", "pt", "ru", "zh", NULL };
static const char *const date_formats[] = { "YYYY-MM-DD", "DD.MM.YYYY", "MM/DD/YYYY", NULL };
static const char *const time_formats[] = { "24h", "12h", NULL };

/* "auto" (the monitor's own mode, hal_display_preferred), then every mode
 * any platform drives; each platform offers its own subset
 * (hal_display_modes) and starts in its default when the one set here is
 * not among them. */
static const char *const output_modes[] = { "auto", "1280x720@60", "1280x720@50", "1920x1080@60", "1920x1080@50",
                                            "1920x1080@30", "1920x1080@25", "1024x768@60", "1280x1024@60", "1440x900@60",
                                            "3840x2160@30", NULL };
static const char *const clock_positions[] = { "off", "top-left", "top-center", "top-right", "bottom-left",
                                               "bottom-center", "bottom-right", NULL };
static const char *const name_positions[] = { "auto", "off", "top-left", "top-right", "bottom-left", "bottom-right", NULL };
static const char *const corners[] = { "top-left", "top-right", "bottom-left", "bottom-right", NULL };
static const char *const osd_sizes[] = { "small", "medium", "large", "xlarge", NULL };
static const char *const osd_backgrounds[] = { "outline", "none", "box", NULL };
static const char *const tv_standards[] = { "off", "pal", "ntsc", NULL };
static const char *const ui_formats[] = { "argb8888", "argb1555", NULL };
static const char *const video_aspects[] = { "fit", "stretch", "fill", NULL };
/* ui_layout_name's, smallest first */
static const char *const live_layouts[] = { "1x1", "2x2", "1+7", "3x3", "2+8", "4x4", "5x5", "8x4", "6x6", "8x8", NULL };

int config_output_mode(const char *s, unsigned *w, unsigned *h, unsigned *hz)
{
    char tail;
    if (s && !strcmp(s, "auto")) {
        *w = *h = *hz = 0;
        return 0;
    }
    if (!s || sscanf(s, "%ux%u@%u%c", w, h, hz, &tail) != 3 || !*w || !*h || !*hz) return -1;
    return 0;
}

static int check_prefer(const char *v, char *msg, size_t cap)
{
    if (*v && !disc_proto_bits(v)) {
        snprintf(msg, cap, "protocols: netip, sadp, onvif, dhip, separated by commas");
        return -1;
    }
    return 0;
}

#define STR(T, M) .type = SCHEMA_STRING, .off = offsetof(T, M), .size = sizeof(((T *)0)->M)
#define INT(T, M) .type = SCHEMA_INT, .off = offsetof(T, M)
#define BOOL(T, M) .type = SCHEMA_BOOL, .off = offsetof(T, M)
#define BOOL8(T, M) .type = SCHEMA_BOOL, .off = offsetof(T, M), .size = 1
#define INT8(T, M) .type = SCHEMA_INT, .off = offsetof(T, M), .size = 1
#define PACKED(T, M, C) .type = SCHEMA_STRING, .off = offsetof(T, M), .size = sizeof(((T *)0)->M), .codec = &C
#define ENUM(T, M, V) .type = SCHEMA_ENUM, .off = offsetof(T, M), .size = sizeof(((T *)0)->M), .values = V


static const schema_field_t camera_fields[] = {
    { .key = "protocol", ENUM(config_camera_t, addr.protocol, cam_protocols), .def_str = "", .live = 1,
      .label = "Protocol",
      .help = "How the camera is reached: rtsp, netip (Xiongmai), dahua (Dahua's own protocol), hikvision "
              "(its RTSP streams by channel, ISAPI for the rest), rtmp and rtmps (a stream played from an RTMP server: "
              "a camera that pushes to one, a media server's), hls and hlss (HTTP Live Streaming over http and https, "
              "experimental), capture (a local video input of a DVR board). Empty: no camera in this channel (the list is in channel "
              "order)." },
    { .key = "host", STR(config_camera_t, addr.host), .def_str = "", .live = 1, .check = check_cam_host,
      .label = "Host", .help = "The camera's address or host name (not for capture)." },
    { .key = "port", INT(config_camera_t, addr.port), .def_int = 0, .min = 0, .max = 65535, .live = 1,
      .label = "Port", .help = "0: the protocol's own (RTSP 554, NETIP 34567, Dahua 37777, Hikvision its RTSP "
                               "554, its HTTP port for ISAPI is snapshot_port; RTMP 1935, RTMPS 443, HLS 80, HLSS 443)." },
    { .key = "user", STR(config_camera_t, addr.user), .def_str = "", .live = 1, .label = "User",
      .help = "Logs in to the camera for everything vigil asks of it: its streams, snapshots, PTZ, talk, "
              "settings, ONVIF. Empty: admin for NETIP, Dahua and Hikvision, none for RTSP. Any characters." },
    { .key = "password", STR(config_camera_t, addr.password), .def_str = "", .secret = SCHEMA_SECRET,
      .live = 1, .label = "Password",
      .help = "The user's password; any characters. Shown as *** and kept when sent back so; in this "
              "file it is sealed (enc:v1:..., docs/security.md)." },
    { .key = "channel", INT(config_camera_t, addr.channel), .def_int = 0, .min = 0, .max = 255, .live = 1,
      .label = "Channel",
      .help = "NETIP, Dahua and Hikvision: the device's channel, counted from 0 (an NVR's or an encoder's inputs, "
              "a multi-sensor camera's pictures); rtsp: the same channel's ONVIF profiles, for the snapshot, PTZ, "
              "detection and settings; capture: the local input." },
    { .key = "stream", ENUM(config_camera_t, addr.stream, cam_streams), .def_str = "main", .live = 1,
      .label = "Stream",
      .help = "NETIP, Dahua and Hikvision: the channel's stream taken as this camera's main stream; sub leaves it "
              "without a sub-stream." },
    { .key = "transport", ENUM(config_camera_t, addr.transport, cam_transports), .def_str = "auto", .live = 1,
      .label = "Dahua transport",
      .help = "Dahua: how its login and calls (events, PTZ, the clock, its settings) go. auto: DHIP, the "
              "newer JSON framing, on port 5000 or the camera's port when the device answers it, else "
              "DVRIP; dvrip; dhip. The video is DVRIP's in each case." },
    { .key = "path", STR(config_camera_t, addr.path), .def_str = "", .live = 1, .check = check_cam_path,
      .label = "RTSP path",
      .help = "RTSP: the main stream's path and query on the camera, /stream1, "
              "/cam/realmonitor?channel=1&subtype=0; empty: /. RTMP: the application and the stream on the "
              "server, /live/cam1 (a query after it, ?token=..., goes with the stream). HLS: the playlist's, "
              "/stream/index.m3u8; its small size is the sub-stream." },
    { .key = "sub_path", STR(config_camera_t, addr.sub_path), .def_str = "", .live = 1, .check = check_cam_path,
      .label = "RTSP sub-stream path",
      .help = "RTSP and RTMP: the sub-stream's path and query, used in multi-window views (the main stream full "
              "screen and for recording). Empty: none, the main stream everywhere. NETIP, Dahua and "
              "Hikvision take their channel's sub-stream themselves." },
    { .key = "name", STR(config_camera_t, name), .def_str = "", .live = 1,
      .label = "Name", .help = "Shown in the status and the API; empty: the camera's host." },
    { .key = "enabled", BOOL(config_camera_t, enabled), .def_int = 1, .live = 1,
      .label = "Enabled", .help = "A disabled camera keeps its tile, empty." },
    { .key = "events", ENUM(config_camera_t, events, events_modes), .def_str = "auto", .live = 1,
      .label = "Events from",
      .help = "Where its alarms (motion, people, vehicles, line crossing, video loss, tamper, "
              "alarm input) come from; leave it at auto unless one of the cases below. auto: over the "
              "protocol it is connected with: NETIP alarms for a netip camera, the events of a dahua "
              "camera's own connection (Dahua's eventManager), a hikvision camera's ISAPI alert stream, "
              "else ONVIF events "
              "when it has them; netip; onvif (a NETIP camera's too); majestic: as auto, and OpenIPC "
              "majestic's own feed (http://host/api/v1/plates and /api/v1/analytics): its licence "
              "plates, and its detectors' people, vehicles and motion with where they were; off: "
              "silences the camera. Change it for an RTSP camera "
              "whose events come over ONVIF (onvif), an OpenIPC camera's own feed (majestic), or to "
              "silence a camera (off)." },
    { .key = "rec_detect", ENUM(config_camera_t, rec_detect, rec_detect_modes), .def_str = "off", .live = 1,
      .label = "Recorder detection",
      .help = "The recorder looking at this camera itself, on a board with a neural-network engine "
              "(Events > Recorder events): how often. low: once a second; normal: 4 times; high: 8 times; "
              "off. Each look waits for something to move (the camera's alarms, or the picture). motion, "
              "from older files, is read as normal. What it looks for is set by Recorder events' switches (alarm_rules "
              "rec_human, rec_vehicle, rec_animal, rec_face, rec_plate enabled for it), kept in step: a kind "
              "switched on makes off normal, the last one off makes it off. "
              "The engine is shared by every camera: when they ask for more than it has, each gets its "
              "share of what there is." },
    { .key = "rec_sensitivity", ENUM(config_camera_t, rec_sensitivity, rec_sens_modes), .def_str = "normal",
      .live = 1, .label = "Recorder detection sensitivity",
      .help = "How sure the recorder's detection must be before it reports something: low (fewer false "
              "reports, may miss far or partly hidden ones), normal, high (finds more, also more "
              "mistakes)." },
    { .key = "rec_ignore", STR(config_camera_t, rec_ignore), .def_str = "", .live = 1, .check = recdet_ignore_check,
      .label = "Recorder detection: classes left out",
      .help = "Classes the recorder does not report for this camera, separated by commas: of a vehicle "
              "bicycle, car, motorcycle, bus, truck; of an animal cat, dog (Events > Recorder events, a kind's "
              "classes). Never every class of a kind. Empty: every class of each kind switched on." },
    { .key = "loiter_s", INT(config_camera_t, loiter_s), .def_int = 30, .min = 0, .max = LOITER_SECS_MAX,
      .live = 1, .label = "Loitering: time",
      .help = "Events > Recorder events, Loitering (alarm_rules rec_loiter): a person or vehicle staying in "
              "loiter_area at least this many seconds is loitering. Less than 5 counts as 5; 0 (a camera from before the setting) as 30." },
    { .key = "loiter_area", STR(config_camera_t, loiter_area), .def_str = "", .live = 1, .check = loiter_area_check,
      .label = "Loitering: area",
      .help = "Where in the picture loitering counts: x,y,w,h as fractions of the picture from its top left "
              "(0.25,0.4,0.5,0.6); empty, the whole picture. A person counts by where their feet are, a "
              "vehicle by its middle." },
    { .key = "loiter_kinds", STR(config_camera_t, loiter_kinds), .def_str = "both", .live = 1,
      .check = loiter_kinds_check, .label = "Loitering: who",
      .help = "What loitering is looked for: people, vehicles or both (empty: both)." },
    { .key = "onvif_port", INT(config_camera_t, addr.onvif_port), .def_int = 0, .min = 0, .max = 65535,
      .live = 1, .label = "ONVIF port",
      .help = "Its ONVIF device service, for the events and PTZ: the HTTP port on the camera's host (0: 80 "
              "when onvif_path is set). With onvif_path empty too: found from its address. The camera's "
              "user and password log in." },
    { .key = "onvif_path", STR(config_camera_t, addr.onvif_path), .def_str = "", .live = 1,
      .check = check_cam_path, .label = "ONVIF path",
      .help = "The device service's path (/onvif/device_service when onvif_port is set and this is "
              "empty)." },
    { .key = "audio", ENUM(config_camera_t, audio, audio_modes), .def_str = "auto", .live = 1,
      .label = "Audio",
      .help = "The camera's sound (G.711, AAC or Opus, from its main stream): auto takes it when the "
              "camera sends some, for the recordings, the HDMI output and vigild's RTSP and NETIP "
              "servers; off leaves it out. A change reconnects the camera's main stream." },
    { .key = "metadata", ENUM(config_camera_t, metadata, metadata_modes), .def_str = "auto", .live = 1,
      .label = "Analytics metadata",
      .help = "The camera's ONVIF analytics metadata (its RTSP stream's metadata track), for the licence "
              "plates it reads and where in the picture its detections were. auto: taken when the camera's stream offers it and its events are auto or "
              "onvif; on: whenever offered; off: never. A change that turns it on or off reconnects the "
              "camera's main stream." },
    { .key = "ptz", ENUM(config_camera_t, ptz, ptz_modes), .def_str = "auto", .live = 1, .label = "PTZ",
      .help = "How the camera is moved (pan, tilt, zoom, focus, presets). auto: NETIP's PTZ control for a "
              "netip camera, Dahua's (port 37777) for a dahua one, ISAPI's PTZCtrl for a hikvision one, ONVIF's "
              "PTZ service for the others when the camera has one; netip, onvif, dahua, hikvision: that one "
              "(an RTSP camera's NETIP on port 34567 of its host, its Dahua protocol on 37777, its ISAPI on "
              "snapshot_port); off: no PTZ for this camera." },
    { .key = "talk", ENUM(config_camera_t, talk, talk_modes), .def_str = "auto", .live = 1, .label = "Talk",
      .help = "Talking to the camera's speaker (two-way audio). auto: NETIP's talk for a netip camera, "
              "the RTSP audio back channel (ONVIF) for an rtsp one; netip, onvif: that one (an RTSP "
              "camera's NETIP on port 34567 of its host); off: nobody talks to this camera." },
    { .key = "snapshot_path", STR(config_camera_t, addr.snapshot_path), .def_str = "", .live = 1,
      .check = check_cam_path, .label = "Snapshot path",
      .help = "Where the camera gives a JPEG over HTTP on its host (/cgi-bin/snapshot.cgi), for a camera "
              "with neither NETIP nor ONVIF; the camera's user and password log in. Empty: the camera's "
              "NETIP or ONVIF snapshot, else the recorder's own picture of it." },
    { .key = "snapshot_port", INT(config_camera_t, addr.snapshot_port), .def_int = 0, .min = 0, .max = 65535,
      .live = 1, .label = "HTTP port",
      .help = "Its HTTP port, for snapshot_path and a hikvision camera's ISAPI (snapshots, PTZ, events, "
              "clock); 0: 80." },
    { .key = "snapshot_source", ENUM(config_camera_t, snapshot_source, snapshot_sources), .def_str = "auto",
      .live = 1, .label = "Snapshot source",
      .help = "Where this channel's pictures come from. auto: the camera's own JPEG, else the recorder's; "
              "camera: the camera's only; nvr: the recorder's own, the main stream's keyframe decoded at "
              "its full size where the platform can (else the picture on screen). Cameras that give "
              "their sub-stream's size as their snapshot (XM's) want nvr; a NETIP camera added by a "
              "search gets it." },
    { .key = "record_main", ENUM(config_camera_t, record_main, rec_modes), .def_str = "auto", .live = 1,
      .label = "Main stream",
      .help = "Record Mode of its main stream. auto: by the schedule's Record week (a channel without one: "
              "all the time); manual: all the time; stop: never. Set per channel on the Record Mode page; "
              "an empty slot (protocol \"\") keeps it for the camera added there later." },
    { .key = "record_sub", ENUM(config_camera_t, record_sub, rec_modes), .def_str = "stop", .live = 1,
      .label = "Sub stream",
      .help = "Record Mode of its sub-stream, recorded beside the main stream into chunks of its own: for "
              "playback over slow links, four cameras at once, an H.264 copy of an H.265 camera, and a "
              "low-resolution copy kept longer (record.sub_share, quota[].sub_max_gb). auto: by the same "
              "Record week as the main stream; manual: all the time; stop: not recorded. An older file's "
              "on is auto, off stop." },
    { .key = "snapshots", ENUM(config_camera_t, snapshots, off_on), .def_str = "on", .live = 1,
      .label = "Snapshot",
      .help = "on: pictures are taken by the schedule's Snapshot week (a channel without one: none); off: "
              "none by the schedule. An older file's snapshot_on_event on becomes a Snapshot week of motion, "
              "AI and alarm events all week." },
    { .key = "ai_push", ENUM(config_camera_t, ai_push, ai_push_modes), .def_str = "auto", .live = 1,
      .label = "AI pictures",
      .help = "A netip camera's AI detections with their pictures (the whole frame and the plate, the "
              "person or the face), asked for over its NETIP connection (OPIntelAnalysePushImg) and kept in "
              "the images share (record.images_pct). auto: licence plates, people and faces, those "
              "the camera pushes; plates; people; faces; all (as auto); off. A kind the camera "
              "refuses is asked again an hour later." },
    { .key = "time_sync", ENUM(config_camera_t, time_sync, off_on), .def_str = "off", .live = 1,
      .label = "Time sync",
      .help = "on: the camera's clock is set to the recorder's (its local time) when it connects and twice "
              "a day, for the time it draws on the picture and keeps in its own recordings. off: its clock is "
              "left alone." },
    { .key = "rec_id", INT(config_camera_t, rec_id), .def_int = 0, .min = 0, .max = CHANNEL_MAX, .live = 1,
      .internal = 1,
      .label = "Recording number",
      .help = "The number its recordings are kept under; 0: its channel's. Set when a new Mode moves the "
              "camera to another channel, so its recordings follow it. Not to be edited by hand." },
#define PIC(k, i, l, what) \
    { .key = k, INT(config_camera_t, pic[i]), .def_int = 50, .min = 0, .max = 100, .live = 1, .internal = 1, \
      .label = l, .help = "An analog input's " what " in the decoder chip, 0..100; 50: the format's own. Set " \
                          "from the live view's Color panel or the API (/api/v1/channels/N/picture)." }
    PIC("brightness", 0, "Brightness", "brightness (the luma's DC level)"),
    PIC("contrast", 1, "Contrast", "contrast (the luma's gain)"),
    PIC("saturation", 2, "Saturation", "saturation (the colour's gain)"),
    PIC("hue", 3, "Hue", "hue (1.4 degrees a step)"),
    PIC("sharpness", 4, "Sharpness", "horizontal sharpness"),
    PIC("u_gain", 5, "U gain", "U (blue difference) gain"),
    PIC("v_gain", 6, "V gain", "V (red difference) gain"),
#undef PIC
    { .key = "coax_protocol", ENUM(config_camera_t, coax_protocol, coax_protocols), .def_str = "auto", .live = 1,
      .internal = 1, .label = "UTC protocol",
      .help = "An analog input: the protocol its camera's controls (UTC: OSD menu, lens) take up the coax. "
              "auto: its format's (CVBS pelco, AHD 720P acp16, AHD 1080P acp8, tvi, cvi); acp8 is the other "
              "one AHD 720P cameras may take. Set from the UTC Control panel or the API." },
    { .key = "signal", ENUM(config_camera_t, signal, analog_signals), .def_str = "auto", .live = 1,
      .internal = 1, .label = "Signal",
      .help = "An analog input: the kind of signal its camera sends, which its decoder chip is set to. auto: "
              "the kind the chip detects, followed when another camera is plugged in. ahd, cvi (HD-CVI), "
              "tvi (HD-TVI), cvbs: on any input where the board takes each camera at its own picture (as "
              "the stock firmware), up to the Mode's size; elsewhere HD at the Mode's picture size and cvbs "
              "in a D1 or 960H Mode. Set from the plate beside the channel's name in the live view, or the "
              "API (/api/v1/channels/N/signal)." },
};

static const char *const mode_formats[] = { "",    "d1",  "720n", "960h", "720p", "1080n", "3mn", "4mn",
                                            "1080p", "5mn", "3mp", "4mp", "5mp", NULL };

static const char *const mode_res[] = { "", "2mp", "4mp", "5mp", "8mp", "12mp", NULL };
static const char *const mode_displays[] = { "live", "menus", "none", NULL };

static const schema_field_t mode_fields[] = {
    { .key = "analog", INT(config_mode_t, analog), .def_int = 0, .min = 0, .max = CHANNEL_MAX,
      .label = "Analog inputs", .help = "In use, CAM1 onwards (a DVR board's)." },
    { .key = "analog_format", ENUM(config_mode_t, analog_format, mode_formats), .def_str = "",
      .label = "Analog format", .help = "Their resolution: d1, 720n, 960h, 720p, 1080n, 3mn, 4mn, 1080p, 5mn (3M-N, 4M-N, "
                                     "5M-N: half-width 3MP, 4MP, 5MP), 3mp, 4mp, 5mp." },
    { .key = "ip", INT(config_mode_t, ip), .def_int = -1, .min = -1, .max = 64, .label = "IP cameras",
      .help = "After the analog inputs. -1: no mode chosen yet, the platform's own (every channel "
              "it has; on a DVR board with capture cameras, every input)." },
    { .key = "ip_format", ENUM(config_mode_t, ip_format, mode_formats), .def_str = "", .label = "IP class",
      .help = "Where the platform offers classes (1080p, 4mp, 5mp); \"\": none." },
    { .key = "rec_retired", STR(config_mode_t, rec_retired), .def_str = "", .internal = 1, .check = check_channels,
      .label = "Retired recording numbers",
      .help = "The recording numbers of cameras a Mode took off the channels: their recordings stay on the "
              "disk under them, shown under no channel, and no camera added later records under them while "
              "another number is free. Not to be edited by hand." },
    { .key = "auto_split", BOOL(config_mode_t, auto_split), .def_int = 1, .label = "Memory split at start",
      .help = "Where the recorder splits its memory between Linux and video through U-Boot's osmem (OpenIPC "
              "on HiSilicon): at start, set the split the mode in force needs when another one is in force "
              "(a fresh board's osmem=32M) and reboot once, before anything records. Not again for the same "
              "split, even if it did not take effect. false: only applying a mode (Operation > Mode) sets it." },
    { .key = "max_res", ENUM(config_mode_t, max_res, mode_res), .def_str = "", .label = "Max Resolution",
      .help = "An NVR's largest main stream decoded for the screen (2mp, 4mp, 5mp, 8mp, 12mp); a larger camera shows "
              "its sub-stream. \"\": the platform's own layout. Applied by a reboot." },
    { .key = "display", ENUM(config_mode_t, display, mode_displays), .def_str = "live", .label = "Local display",
      .help = "live: cameras and menus; menus: menus only; none: nothing, no zero channel. Applied by a "
              "reboot." },
    { .key = "play_n", INT(config_mode_t, play_n), .def_int = 1, .min = 1, .max = CHANNEL_MAX,
      .label = "Playback",
      .help = "Cameras Playback plays at once from their main streams (Operation > Mode). Applied by a "
              "reboot." },
    { .key = "cams_mb", INT(config_mode_t, cams_mb), .def_int = 0, .min = 0, .max = 4096, .internal = 1,
      .label = "The cameras' extra video memory",
      .help = "Video memory, MB, the cameras needed beyond the mode's own when it was applied. "
              "Set by applying a mode, not by hand." },
};

static const schema_field_t snapshot_fields[] = {
    { .key = "path", STR(config_snapshot_t, path), .def_str = "", .live = 1, .check = check_rec_path,
      .label = "Snapshot directory",
      .help = "Where snapshots are kept; on a disk or a USB stick, never the flash. Empty: beside the "
              "recordings (/mnt/sda1/rec: /mnt/sda1/snapshots)." },
    { .key = "source", ENUM(config_snapshot_t, source, snapshot_sources), .def_str = "auto", .live = 1,
      .label = "Source",
      .help = "Of the event pictures. auto: the camera's own JPEG (NETIP, ONVIF, cameras[].snapshot_path), "
              "else the recorder's; camera; nvr: the recorder's own (the main stream's keyframe at its full "
              "size where the platform decodes one on the side, else the picture on screen). A channel's "
              "cameras[].snapshot_source, when not auto, comes first." },
    { .key = "max_mb", INT(config_snapshot_t, max_mb), .def_int = 1024, .min = 0, .max = 1000000, .live = 1,
      .label = "Space (MB)", .help = "The oldest snapshots go when they take more. 0: no limit." },
    { .key = "quality", INT(config_snapshot_t, quality), .def_int = 85, .min = 10, .max = 95, .live = 1,
      .label = "JPEG quality", .help = "Of the recorder's own pictures (a camera's JPEG is kept as it comes)." },
    { .key = "event_count", INT(config_snapshot_t, event_count), .def_int = 3, .min = 1, .max = 10, .live = 1,
      .label = "Pictures per event",
      .help = "Taken when a camera reports an event in its Snapshot week's half hours of that event (schedule)." },
    { .key = "event_interval", INT(config_snapshot_t, event_interval), .def_int = 1, .min = 1, .max = 60,
      .live = 1, .label = "Interval (s)", .help = "Between an event's pictures." },
    { .key = "interval", INT(config_snapshot_t, interval), .def_int = 60, .min = 5, .max = 86400, .live = 1,
      .label = "Continuous: every (s)",
      .help = "A picture this often in the Snapshot week's continuous half hours (schedule)." },
    { .key = "mail", BOOL(config_snapshot_t, mail), .def_int = 0, .live = 1, .label = "Mail them",
      .help = "An event's pictures go to smtp.to as attachments (smtp.enabled)." },
};

static const schema_field_t record_fields[] = {
    { .key = "path", STR(config_record_t, path), .def_str = "", .live = 1, .check = check_rec_path,
      .label = "Recording directory",
      .help = "Not set on the screen or the web page: where recording goes is automatic, a "
              "directory (rec) on each disk, array or share set to Record (record_targets, the Disk "
              "Manager). Kept for older files and tests: with no record_targets, the one pool's "
              "directory (docs/recording.md); the Disk Manager makes it a target when a disk is "
              "first set there. Empty: none." },
    { .key = "segment", INT(config_record_t, segment), .def_int = 60, .min = 10, .max = 3600,
      .live = 1, .label = "Segment length (s)",
      .help = "Not used: every camera, a DVR board's own inputs too, is recorded into the pool. Kept so "
              "that older files load." },
    /* The writer remembers the files it made in a ring of SEG_KEEP_MAX. */
    { .key = "keep", INT(config_record_t, keep), .def_int = 3, .min = 0, .max = SEG_KEEP_MAX,
      .live = 1, .label = "Segments kept per camera",
      .help = "Not used (record.segment): kept so that older files load." },
    { .key = "allow_rootfs", BOOL(config_record_t, allow_rootfs), .def_int = 0, .live = 1,
      .label = "Record onto the root filesystem",
      .help = "For the host tests only, which record into the build tree; never shown on the "
              "screen or the web page. Off: the recorder records only onto disks (SATA, USB) and "
              "network shares, never onto the root filesystem (on a board, its flash). RAM and "
              "flash filesystems are refused either way, the root included." },
    { .key = "on_full", ENUM(config_record_t, on_full, on_full_values), .def_str = "overwrite",
      .live = 1, .label = "When the disk is full",
      .help = "overwrite: the oldest recordings, whichever camera made them, make room; stop: "
              "recording stops (event \"REC disk full\") until there is room again." },
    /* docs/recording.md "Segments": what vendors' recorders call the pack
     * duration, the files a recording is listed and backed up as. */
    { .key = "block", ENUM(config_record_t, block, block_values), .def_str = "time", .live = 1,
      .label = "Block size",
      .help = "How a continuous recording is cut into segments, the items playback, search and backup "
              "list (each backed up as a file of its own): time, every block_min minutes; size, every "
              "block_mb MB. A segment also ends where recording stops or its kind changes (continuous, "
              "event). Only a mark in the index: the pool's chunks are filled whole either way." },
    { .key = "block_min", INT(config_record_t, block_min), .def_int = 60, .min = 1, .max = 120, .live = 1,
      .label = "Block length (min)",
      .help = "With block time: a segment ends at the first keyframe this long after it began." },
    { .key = "block_mb", INT(config_record_t, block_mb), .def_int = 1024, .min = 16, .max = 8192, .live = 1,
      .label = "Block size (MB)",
      .help = "With block size: a segment ends at the first keyframe once it holds this much." },
    /* docs/recording.md: the pool, its chunks and its index. */
    { .key = "chunk_mb", INT(config_record_t, chunk_mb), .def_int = 256, .min = 4, .max = 1024, .live = 1,
      .label = "Chunk size (MB)",
      .help = "The pool's files, all this size, each one camera's stream for a while (256 MB: about "
              "8 minutes at 4 Mbit/s). Set when the pool is made; a pool keeps its own." },
    { .key = "pool_mb", INT(config_record_t, pool_mb), .def_int = 0, .min = 0, .max = 100000000, .live = 1,
      .label = "Pool size (MB)",
      .help = "The most the pool takes on the disk. 0: all of it but a reserve (2%, at least 1 GB, "
              "less on small media). A pool grows to a larger value, never shrinks." },
    { .key = "fragment_s", INT(config_record_t, fragment_s), .def_int = 4, .min = 1, .max = 10, .live = 1,
      .label = "Longest fragment (s)",
      .help = "A fragment starts at every keyframe and at least this often." },
    { .key = "flush_s", INT(config_record_t, flush_s), .def_int = 0, .min = 0, .max = 60, .live = 1,
      .label = "Flush interval (s)",
      .help = "How often what was written is forced to the disk: at most this much is lost in a "
              "power cut. 0: 2 s on hard disks and shares, 5 s on flash (fewer small writes)." },
    { .key = "index_save_s", INT(config_record_t, index_save_s), .def_int = 300, .min = 30, .max = 3600,
      .live = 1, .label = "Index save interval (s)",
      .help = "How often the chunk table is saved whole (and at every chunk closed); the journal "
              "covers what came between." },
    { .key = "sub_share", INT(config_record_t, sub_share), .def_int = 0, .min = 0, .max = 90, .live = 1,
      .label = "Sub-streams' share (%)",
      .help = "In the file and the API only. When the pool is full, the recorded sub-streams "
              "(cameras[].record_sub) keep up to this "
              "part of it and the main streams the rest; each gives up its own oldest video inside its "
              "part: a sub-stream at a fifth of the main stream's bitrate is kept as long as it given 17 %, "
              "2.5 times as long given 33 %, five times given 50 %. 0: no split, the oldest video goes "
              "first, whichever stream it is." },
    /* docs/recording.md "Pre and post"; REC_PRE_MAX_S. */
    { .key = "pre_s", INT(config_record_t, pre_s), .def_int = 5, .min = 0, .max = 30, .live = 1,
      .label = "Pre-record (s)",
      .help = "Event half hours (schedule): a recording starts this long before the event (from the last "
              "seconds kept in memory, whole GOPs: up to one GOP more). With many busy cameras "
              "the memory set aside for it (16 MB) shortens it for the busiest. 0: from the event." },
    { .key = "post_s", INT(config_record_t, post_s), .def_int = 10, .min = 0, .max = 3600, .live = 1,
      .label = "Post-record (s)",
      .help = "Event half hours (schedule): a recording goes on this long after the camera's last event "
              "of the row's kind ends; an alarm whose rule records keeps its own alarm_actions.record_post, and the "
              "longer of the two counts. Events closer than pre_s plus post_s are one recording." },
    { .key = "images_pct", INT(config_record_t, images_pct), .def_int = 1, .min = 0, .max = 20, .live = 1,
      .label = "Event images (% of the disk)",
      .help = "The share of the recording disk kept for the pictures the cameras send with their AI "
              "detections (cameras[].ai_push), beside the recordings (vigil-images); the oldest "
              "day goes when they take more. A pool made or grown leaves it free; an older pool is not "
              "made smaller, the share is then what is free beside it. 0: no pictures kept." },
};



#define ALL_DAY "CCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCC"
#define DAY(K, I, L) { .key = K, PACKED(config_sched_t, day[I], k_sched_day_codec), .def_str = ALL_DAY, .live = 1, \
                       .label = L }

static const schema_field_t rec_target_fields[] = {
    { .key = "id", STR(config_rec_target_t, id), .required = 1, .live = 1, .check = check_name, .label = "Name",
      .help = "The target's name in the status, the groups and the log (sata, usb1, nas)." },
    { .key = "disk", STR(config_rec_target_t, disk), .def_str = "", .live = 1, .check = check_disk_id,
      .label = "Disk",
      .help = "The disk, as what stays when devices are named anew (a USB stick found before the SATA disk "
              "makes the disk sdb): uuid:<its filesystem's UUID>, label:<its label>, or dev:sda1 (by the "
              "name, which does not stay). The pool goes into `dir` wherever it is mounted. Empty: `path`." },
    { .key = "dir", STR(config_rec_target_t, dir), .def_str = "rec", .live = 1, .check = check_rel_dir,
      .label = "Directory on the disk", .help = "With a disk: the pool's directory under its mount point." },
    { .key = "path", STR(config_rec_target_t, path), .def_str = "", .live = 1, .check = check_rec_path,
      .label = "Directory",
      .help = "Without a disk: the pool's directory (a share's, /mnt/nas/rec; a fixed mount's)." },
    { .key = "role", ENUM(config_rec_target_t, role, rec_roles), .def_str = "record", .live = 1, .label = "Role",
      .help = "record: its group's cameras record here; redundant: a second copy of its group's cameras "
              "(the group's targets all redundant); read-only: playback only (a disk from another recorder, "
              "an old pool)." },
    { .key = "group", STR(config_rec_target_t, group), .def_str = "", .live = 1, .check = check_name,
      .label = "Group", .help = "The disk group it belongs to (record_groups); empty: main." },
    { .key = "size_gb", INT(config_rec_target_t, size_gb), .def_int = 0, .min = 0, .max = 1000000, .live = 1,
      .label = "Size limit (GB)",
      .help = "The most its recordings take there, for a share or a disk that holds other things too. "
              "Lowered below what it takes now, the space is given back at once: the video in the part "
              "cut off is deleted. 0: record.pool_mb (all of it but a reserve when that is 0)." },
};

static const schema_field_t rec_group_fields[] = {
    { .key = "name", STR(config_rec_group_t, name), .required = 1, .live = 1, .check = check_name,
      .label = "Group", .help = "The group's name, as record_targets[].group names it." },
    { .key = "cameras", STR(config_rec_group_t, cameras), .def_str = "", .live = 1, .check = check_group_cams,
      .label = "Main stream",
      .help = "The channels whose main stream records into this group (\"1,3\"), \"all\", or none. A channel "
              "in no group records into the first record target's group; in a redundant group, a channel is "
              "copied there as well." },
    { .key = "sub", STR(config_rec_group_t, sub), .def_str = "", .live = 1, .check = check_group_cams,
      .label = "Sub-stream",
      .help = "The channels whose sub-stream, when it is recorded, goes into this group, as cameras. A channel "
              "in no group's sub records it beside its main stream." },
    { .key = "snap", STR(config_rec_group_t, snap), .def_str = "", .live = 1, .check = check_group_cams,
      .label = "Snapshots",
      .help = "The channels whose snapshots are kept on this group's disks (in snapshots beside its first record "
              "target's directory), as cameras. A channel in no group's snap, or whose group has no disk "
              "recording now, keeps them where snapshot.path says." },
};

static const schema_field_t sched_fields[] = {
    { .key = "camera", INT(config_sched_t, camera), .min = 1, .max = CHANNEL_MAX, .required = 1,
      .live = 1, .label = "Camera", .help = "CAMn: the camera's channel." },
    { .key = "kind", ENUM(config_sched_t, kind, sched_kinds), .def_str = "record", .live = 1, .label = "Week",
      .help = "record: when its streams are recorded; snapshot: when pictures are taken." },
    { .key = "event", ENUM(config_sched_t, event, sched_events), .def_str = "", .live = 1, .label = "Event",
      .help = "The row's kind of event: continuous (always), motion, alarm (its alarm input, an alarm rule's "
              "record action), ai (a person, a vehicle, a line crossed, ...), pos (none reported yet). Empty: "
              "an older file's entry, C continuous and M motion, AI and alarms." },
    DAY("mon", 0, "Monday"), DAY("tue", 1, "Tuesday"), DAY("wed", 2, "Wednesday"),
    DAY("thu", 3, "Thursday"), DAY("fri", 4, "Friday"), DAY("sat", 5, "Saturday"),
    DAY("sun", 6, "Sunday"),
};

static const schema_field_t quota_fields[] = {
    { .key = "name", STR(config_quota_t, name), .required = 1, .live = 1, .check = check_name, .label = "Name",
      .help = "Letters, digits, - and _; unique." },
    { .key = "cameras", STR(config_quota_t, cameras), .def_str = "", .live = 1, .check = check_channels,
      .label = "Channels",
      .help = "The channels that share this quota (\"1,3\"); a channel is in one quota at most." },
    { .key = "max_gb", INT(config_quota_t, max_gb), .def_int = 0, .min = 0, .max = 1000000, .live = 1,
      .label = "Largest size (GB)",
      .help = "Their main streams' recordings together; beyond it the oldest of them are deleted. 0: no "
              "limit." },
    { .key = "max_days", INT(config_quota_t, max_days), .def_int = 0, .min = 0, .max = 3650, .live = 1,
      .label = "Kept at most (days)",
      .help = "Their main streams' recordings older than this are deleted. 0: no limit." },
    { .key = "sub_max_gb", INT(config_quota_t, sub_max_gb), .def_int = 0, .min = 0, .max = 1000000, .live = 1,
      .label = "Sub-streams: largest size (GB)",
      .help = "The same for their recorded sub-streams (cameras[].record_sub) together. 0: no limit." },
    { .key = "sub_max_days", INT(config_quota_t, sub_max_days), .def_int = 0, .min = 0, .max = 3650, .live = 1,
      .label = "Sub-streams: kept at most (days)",
      .help = "Their sub-streams' recordings older than this are deleted. 0: no limit." },
};

static const schema_field_t nas_fields[] = {
    { .key = "name", STR(config_nas_t, name), .required = 1, .live = 1, .check = check_nas_name, .label = "Name",
      .help = "SMB, NFS: mounted at /mnt/nas/<name>: a path under it records onto the share "
              "(/mnt/nas/<name>/rec). FTP: the share's name in the status and the log." },
    { .key = "type", ENUM(config_nas_t, type, nas_types), .def_str = "smb", .live = 1, .label = "Type",
      .help = "smb: SMB/CIFS (a Windows share, Samba); nfs: NFS; ftp: an FTP server, not mounted: "
              "snapshots and recordings are uploaded to it. cifs is read as smb." },
    { .key = "server", STR(config_nas_t, server), .def_str = "", .live = 1, .check = check_host,
      .label = "Server", .help = "Host name or IPv4 address." },
    { .key = "share", STR(config_nas_t, share), .def_str = "", .live = 1, .check = check_word,
      .label = "Share", .help = "SMB: the share's name (and a folder in it: share/dir). "
                                "NFS: the exported path (/export/nvr)." },
    { .key = "nfs_version", INT(config_nas_t, nfs_version), .def_int = 4, .min = 3, .max = 4, .live = 1,
      .label = "NFS version",
      .help = "NFS: 3 (vers=3,nolock), or 4: 4.2, else 4.1, else 4.0, the first the server takes." },
    { .key = "user", STR(config_nas_t, user), .def_str = "", .live = 1, .check = check_word,
      .label = "User", .help = "SMB, FTP." },
    { .key = "password", STR(config_nas_t, password), .def_str = "", .secret = SCHEMA_SECRET,
      .live = 1, .label = "Password",
      .help = "SMB, FTP. Shown as ***; sent back as *** it is kept. Sealed in this file (docs/security.md)." },
    { .key = "guest", BOOL(config_nas_t, guest), .def_int = 0, .live = 1, .label = "Guest",
      .help = "SMB: the guest login instead of the user and password." },
    { .key = "options", STR(config_nas_t, options), .def_str = "", .live = 1,
      .check = check_mount_opts, .label = "Mount options",
      .help = "Added to the mount's own (SMB vers=2.1; NFS vers=, ...)." },
    { .key = "port", INT(config_nas_t, port), .def_int = 21, .min = 0, .max = 65535, .live = 1, .label = "Port",
      .help = "FTP: the server's control port (0: 21)." },
    { .key = "anonymous", BOOL(config_nas_t, anonymous), .def_int = 0, .live = 1, .label = "Anonymous",
      .help = "FTP: the anonymous login instead of the user and password." },
    { .key = "path", STR(config_nas_t, path), .def_str = "", .live = 1, .check = check_ftp_path, .label = "Path",
      .help = "FTP: the directory uploads go under, made if missing (\"\": the login's own). Each file goes "
              "to <path>/chNN/<YYYY-MM-DD>/ (docs/recording.md, \"Uploads to FTP\")." },
    { .key = "video_cameras", STR(config_nas_t, video_cams), .def_str = "all", .live = 1, .check = check_group_cams,
      .label = "Video: channels",
      .help = "FTP: the channels whose recordings are uploaded (\"1,3\"), \"all\", or none (\"\")." },
    { .key = "video_events", STR(config_nas_t, video_events), .def_str = "motion,alarm,ai,pos", .live = 1,
      .check = check_events, .label = "Video: events",
      .help = "FTP: what of them, separated by commas. motion, alarm, ai, pos: a clip of each event "
              "(record.pre_s before it to record.post_s after it, as the schedule's event rows record); "
              "continuous: the recording itself, a clip per record.block_min minutes (block time; else an "
              "hour), on the clock, uploaded as each ends (docs/recording.md, \"Uploads to FTP\")." },
    { .key = "snapshot_cameras", STR(config_nas_t, snap_cams), .def_str = "all", .live = 1,
      .check = check_group_cams, .label = "Snapshots: channels",
      .help = "FTP: the channels whose snapshots are uploaded, as video_cameras." },
    { .key = "snapshot_events", STR(config_nas_t, snap_events), .def_str = "continuous,motion,alarm,ai,pos",
      .live = 1, .check = check_events, .label = "Snapshots: events",
      .help = "FTP: which of their snapshots, as video_events: continuous, the Snapshot week's pictures every "
              "snapshot.interval; motion, alarm, ai, pos, the pictures taken for that event (an alarm rule's "
              "among alarm, a plate's among ai). A snapshot taken by hand goes whatever is ticked here." },
};

static const schema_field_t ddns_fields[] = {
    { .key = "enabled", BOOL(config_ddns_t, enabled), .def_int = 0, .live = 1, .label = "Enabled",
      .help = "Tell a dynamic DNS service this recorder's public address." },
    { .key = "provider", ENUM(config_ddns_t, provider, ddns_providers), .def_str = "dyndns", .live = 1,
      .label = "Provider",
      .help = "dyndns: the dyndns2 protocol (Dyn and compatibles); noip: No-IP; freedns: "
              "freedns.afraid.org; custom: the URL below." },
    { .key = "host", STR(config_ddns_t, host), .def_str = "", .live = 1, .check = check_host,
      .label = "Host name", .help = "The name to update (nvr.example.org)." },
    { .key = "user", STR(config_ddns_t, user), .def_str = "", .live = 1, .check = check_word,
      .label = "User",
      .help = "freedns: the account's user name; or empty, with the host's update key as the password "
              "(the part after the ? of its Direct URL in Dynamic DNS)." },
    { .key = "password", STR(config_ddns_t, password), .def_str = "", .secret = SCHEMA_SECRET,
      .live = 1, .check = check_word, .label = "Password",
      .help = "Shown as ***; sent back as *** it is kept. Sealed in this file (docs/security.md)." },
    { .key = "url", STR(config_ddns_t, url), .def_str = "", .live = 1, .check = check_http_url,
      .label = "Update URL",
      .help = "custom: requested with GET; {host}, {user} and {password} are replaced." },
    { .key = "interval", INT(config_ddns_t, interval), .def_int = 10, .min = 5, .max = 1440, .live = 1,
      .label = "Update every (min)", .help = "" },
};

static const schema_field_t upnp_fields[] = {
    { .key = "enabled", BOOL(config_upnp_t, enabled), .def_int = 0, .live = 1, .label = "Enabled",
      .help = "Ask the router to forward ports to this recorder (not active yet: vigild has no "
              "UPnP client; the settings are kept)." },
    { .key = "http_port", INT(config_upnp_t, http_port), .def_int = 0, .min = 0, .max = 65535,
      .live = 1, .label = "External HTTP port", .help = "Forwarded to the HTTP API. 0: none." },
    { .key = "rtsp_port", INT(config_upnp_t, rtsp_port), .def_int = 0, .min = 0, .max = 65535,
      .live = 1, .label = "External RTSP port", .help = "0: none." },
};

static const schema_field_t smtp_fields[] = {
    { .key = "enabled", BOOL(config_smtp_t, enabled), .def_int = 0, .live = 1, .label = "Enabled",
      .help = "Mail the events that need attention (disk full, recording failed, a camera "
              "offline) to the addresses below." },
    { .key = "server", STR(config_smtp_t, server), .def_str = "", .live = 1, .check = check_host,
      .label = "Server", .help = "The SMTP server (smtp.example.org)." },
    { .key = "port", INT(config_smtp_t, port), .def_int = 587, .min = 1, .max = 65535, .live = 1,
      .label = "Port", .help = "587 with STARTTLS, 465 with TLS, 25 without." },
    { .key = "security", ENUM(config_smtp_t, security, smtp_security), .def_str = "starttls",
      .live = 1, .label = "Encryption", .help = "" },
    { .key = "user", STR(config_smtp_t, user), .def_str = "", .live = 1, .check = check_word,
      .label = "User", .help = "Empty: no login." },
    { .key = "password", STR(config_smtp_t, password), .def_str = "", .secret = SCHEMA_SECRET,
      .live = 1, .check = check_word, .label = "Password",
      .help = "Shown as ***; sent back as *** it is kept. Sealed in this file (docs/security.md)." },
    { .key = "from", STR(config_smtp_t, from), .def_str = "", .live = 1, .check = check_mail,
      .label = "Sender", .help = "The sender's address." },
    { .key = "to", STR(config_smtp_t, to), .def_str = "", .live = 1, .check = check_mails,
      .label = "Recipients", .help = "Addresses, separated by commas." },
};

/* A bot's token: digits, a colon, letters, digits, _ and -. */
static int check_tg_token(const char *v, char *msg, size_t cap)
{
    if (!*v || !strcmp(v, "***")) return 0;      /* empty, or kept as it is */
    size_t id = strspn(v, "0123456789");
    const char *k = v + id + 1;
    int ok = id > 0 && v[id] == ':' && *k;
    for (; ok && *k; ++k) ok = isalnum((unsigned char)*k) || *k == '_' || *k == '-';
    if (!ok) snprintf(msg, cap, "a bot token is 123456789:ABC... as @BotFather gave it");
    return ok ? 0 : -1;
}

/* Chats: ids ("123456", "-1001234567890") or public channels' names
 * ("@my_channel"), separated by commas. */
static int check_tg_chats(const char *v, char *msg, size_t cap)
{
    for (const char *p = v; *p;) {
        p += strspn(p, ", ");
        size_t n = strcspn(p, ", ");
        if (!n) break;
        int ok = 1;
        if (*p == '@') {
            ok = n >= 2;
            for (size_t i = 1; i < n; ++i) ok &= isalnum((unsigned char)p[i]) || p[i] == '_';
        } else {
            size_t i = *p == '-';
            ok = n > i;
            for (; i < n; ++i) ok &= isdigit((unsigned char)p[i]) != 0;
        }
        if (!ok) {
            snprintf(msg, cap, "chat ids (123456, -1001234567890) or @channel names, separated by commas");
            return -1;
        }
        p += n;
    }
    return 0;
}

static const schema_field_t telegram_fields[] = {
    { .key = "enabled", BOOL(config_telegram_t, enabled), .def_int = 0, .live = 1, .label = "Enabled",
      .help = "Send the alarms whose rule has Telegram on to the chats below, through a bot: the alarm as a "
              "text, a picture of the camera and a short clip of its recording." },
    { .key = "token", STR(config_telegram_t, token), .def_str = "", .secret = SCHEMA_SECRET, .live = 1,
      .check = check_tg_token, .label = "Bot token",
      .help = "The token @BotFather gave the bot (123456789:ABC...). Shown as ***; sent back as *** it is "
              "kept. Sealed in this file (docs/security.md)." },
    { .key = "chats", STR(config_telegram_t, chats), .def_str = "", .live = 1, .check = check_tg_chats,
      .label = "Chats",
      .help = "Where to send, separated by commas: a person's or a group's chat id (a group's starts with "
              "-), or a channel's @name. The bot must be in the group or channel; a person must have "
              "started a chat with it first." },
    { .key = "photo", BOOL(config_telegram_t, photo), .def_int = 1, .live = 1, .label = "Picture",
      .help = "A picture of the camera as the alarm starts, with the alarm as its caption (the recorder's "
              "own alarms, which have no camera, go as text)." },
    { .key = "clip", INT(config_telegram_t, clip), .def_int = 0, .min = 0, .max = 60, .live = 1,
      .label = "Clip (s)",
      .help = "Then this many seconds of the camera's recording from the alarm's start (record.pre_s "
              "before it too), sent once recorded; only what is recorded can go (a rule with Record "
              "on, or a schedule that records then). 0: no clip." },
    { .key = "api", STR(config_telegram_t, api), .def_str = "https://api.telegram.org", .live = 1,
      .check = check_http_url, .label = "Bot API server",
      .help = "Telegram's own, or a Bot API server of your own (telegram-bot-api) where the recorder "
              "cannot reach Telegram directly. Over http:// the bot token travels in the clear: "
              "only on a network you trust." },
};

/* A webhook's body template: any text but control characters other than
 * a line break or a tab. */
static int check_hook_body(const char *v, char *msg, size_t cap)
{
    for (const unsigned char *p = (const unsigned char *)v; *p; ++p)
        if ((*p < 0x20 && *p != '\n' && *p != '\t' && *p != '\r') || *p == 0x7f) {
            snprintf(msg, cap, "no control characters but line breaks and tabs");
            return -1;
        }
    return 0;
}

/* alarm_rules[].hook: a webhook's name, "all" or empty (config_check_hooks
 * says whether one by that name exists). */
static int check_hook_ref(const char *v, char *msg, size_t cap) { return check_name(v, msg, cap); }

static const char *const hook_methods[] = { "post", "put", "get", NULL };
static const char *const hook_auths[] = { "none", "bearer", "basic", NULL };

static const schema_field_t hook_fields[] = {
    { .key = "name", STR(config_hook_t, name), .required = 1, .live = 1, .check = check_name, .label = "Name",
      .help = "What an alarm rule names it by (alarm_rules[].hook): letters, digits, - and _. Not all." },
    { .key = "enabled", BOOL(config_hook_t, enabled), .def_int = 1, .live = 1, .label = "Enabled",
      .help = "Off: nothing is sent to it, whatever the rules say." },
    { .key = "url", STR(config_hook_t, url), .def_str = "", .required = 1, .live = 1, .check = check_http_url,
      .label = "URL",
      .help = "http:// or https:// (over http:// a token or password travels in the clear: only on a "
              "network you trust), with placeholders put in, URL-encoded: {camera} (1-based; 0 the recorder's "
              "own), {name} (the camera's), {event} (motion, camera_offline, ...), {label} (Motion), "
              "{state} (start, stop), {time} (Unix seconds), {iso_time}, {detail}, {device} (this "
              "recorder's host name), {id} (the alarm's number)." },
    { .key = "method", ENUM(config_hook_t, method, hook_methods), .def_str = "post", .live = 1, .label = "Method",
      .help = "post or put: the body below; get: no body, what it needs goes in the URL." },
    { .key = "body", STR(config_hook_t, body), .def_str = "", .live = 1, .check = check_hook_body,
      .label = "Body",
      .help = "A template with the same placeholders, put in JSON-escaped (inside a JSON string). Empty: the "
              "alarm as JSON, {\"type\": \"alarm\", \"state\", \"id\", \"event\", \"label\", \"camera\", "
              "\"name\", \"time\", \"detail\", \"device\"}. Sent as application/json when it starts with { "
              "or [, else as text/plain." },
    { .key = "auth", ENUM(config_hook_t, auth, hook_auths), .def_str = "none", .live = 1,
      .label = "Authentication",
      .help = "bearer: Authorization: Bearer with the token below (Home Assistant's long-lived token, ...); "
              "basic: the user, and the password in token." },
    { .key = "user", STR(config_hook_t, user), .def_str = "", .live = 1, .check = check_word, .label = "User",
      .help = "basic's user name." },
    { .key = "token", STR(config_hook_t, token), .def_str = "", .secret = SCHEMA_SECRET, .live = 1,
      .label = "Token or password",
      .help = "bearer's token or basic's password. Shown as ***; sent back as *** it is kept. Sealed in this "
              "file (docs/security.md)." },
    { .key = "snapshot", BOOL(config_hook_t, snapshot), .def_int = 0, .live = 1, .label = "Picture",
      .help = "A picture of the camera as the alarm starts, sent with it as multipart/form-data: the body as "
              "the field event, the JPEG as the file snapshot (post and put; the recorder's own alarms, which "
              "have no camera, go without)." },
    { .key = "on_stop", BOOL(config_hook_t, on_stop), .def_int = 0, .live = 1, .label = "Alarm's end too",
      .help = "Also when the alarm ends ({state} stop); otherwise only its start." },
    { .key = "timeout", INT(config_hook_t, timeout), .def_int = 10, .min = 1, .max = 60, .live = 1,
      .label = "Timeout (s)", .help = "A request that takes longer is given up (and tried once more)." },
    { .key = "verify_tls", BOOL(config_hook_t, verify_tls), .def_int = 1, .live = 1,
      .label = "Check the certificate",
      .help = "https: the server's certificate is checked against the firmware's CA bundle. Off for a server "
              "of your own with a self-signed one." },
};

static const schema_field_t samples_fields[] = {
    { .key = "enabled", BOOL(config_samples_t, enabled), .def_int = 0, .live = 1,
      .label = "Help train the cameras' models",
      .help = "Sends the cameras' detections worth learning from -- plates the camera only guessed, "
              "detections it was unsure of, and one an hour at random -- to the OpenIPC Club as they are "
              "kept. The pictures are not blurred: they show the plates, "
              "cars and people the cameras saw; no one at OpenIPC reviews or labels them, its training machines "
              "label them with larger models, and they are never published; revoke the recorder "
              "and delete everything it sent from your club page at any time (docs/samples.md)." },
    { .key = "code", STR(config_samples_t, code), .def_str = "", .live = 1, .check = check_word,
      .label = "Enrolment code",
      .help = "The data-xxxx-xxxx code from openipc.org/club. Used once: the recorder then sends with a key "
              "of its own." },
    { .key = "token", STR(config_samples_t, token), .def_str = "", .secret = SCHEMA_SECRET, .live = 1,
      .check = check_word, .label = "Recorder key",
      .help = "What enrolling gave; shown as ***. Empty: not enrolled." },
    { .key = "server", STR(config_samples_t, server), .def_str = "", .live = 1, .check = check_http_url,
      .label = "Server",
      .help = "Empty: the OpenIPC Club (https://openipc.org). Another only for a test." },
    { .key = "budget_mb", INT(config_samples_t, budget_mb), .def_int = 50, .min = 1, .max = 1000, .live = 1,
      .label = "Most to send a day (MB)", .help = "" },
};

static const schema_field_t alarm_fields[] = {
    { .key = "enabled", BOOL(config_alarm_t, enabled), .def_int = 0, .live = 1, .label = "Enabled",
      .help = "Send every event to an alarm center as it happens." },
    { .key = "protocol", ENUM(config_alarm_t, protocol, alarm_protocols), .def_str = "http", .live = 1,
      .label = "Protocol", .help = "http: each event as JSON, POSTed to http://server:port/path." },
    { .key = "host", STR(config_alarm_t, host), .def_str = "", .live = 1, .check = check_host,
      .label = "Server", .help = "" },
    { .key = "port", INT(config_alarm_t, port), .def_int = 80, .min = 1, .max = 65535, .live = 1,
      .label = "Port", .help = "" },
    { .key = "path", STR(config_alarm_t, path), .def_str = "/", .live = 1, .check = check_url_path,
      .label = "Path", .help = "" },
    { .key = "interval", INT(config_alarm_t, interval), .def_int = 60, .min = 0, .max = 86400, .live = 1,
      .label = "Heartbeat (s)", .help = "A heartbeat this often while there are no events. 0: none." },
};

#define ARM_ALL "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
#define ARM(K, I, L) { .key = K, PACKED(config_alarm_rule_t, day[I], k_day_codec), .def_str = ARM_ALL, .live = 1, \
                       .label = L }
static const schema_field_t alarm_rule_fields[] = {
    { .key = "source", ENUM(config_alarm_rule_t, source, alarm_src_keys), .def_str = "motion", .required = 1,
      .live = 1, .label = "Alarm",
      .help = "A camera's event (motion, human, face, vehicle, line_crossing, intrusion, video_loss, tamper, "
              "alarm_input, other, animal) or the recorder's own: camera_offline, disk_full, disk_error, no_disk, "
              "rec_failed, net_down (the Ethernet cable out), ip_conflict, login_lockout, raid_degraded (a RAID "
              "array degraded, rebuilding or failed), nas_lost (a share recorded onto not mounted or not answering), "
              "disk_warning (SMART's early signs on a disk), rec_slow (a recording disk does not keep up: "
              "pictures dropped); plate: a camera read a licence plate of "
              "alarm_actions.plates; plate_read: a camera read any plate. The recorder's own detection: "
              "rec_human, rec_vehicle, rec_animal, rec_face, rec_plate." },
    { .key = "camera", INT8(config_alarm_rule_t, camera), .def_int = 0, .min = 0, .max = CHANNEL_MAX, .live = 1,
      .label = "Camera",
      .help = "CAMn the rule is for; 0: every camera (a camera's own rule comes first). The recorder's own "
              "alarms (all but the camera events and camera_offline) take 0." },
    { .key = "enabled", BOOL8(config_alarm_rule_t, enabled), .def_int = 1, .live = 1, .label = "Enabled",
      .help = "Off: this alarm does nothing (for this camera, when the rule is a camera's own); it is still "
              "shown and listed. For the recorder's own detection (rec_human, rec_vehicle, rec_animal, "
              "rec_face, rec_plate) it is also whether the recorder looks for that kind on the camera." },
    ARM("mon", 0, "Monday"), ARM("tue", 1, "Tuesday"), ARM("wed", 2, "Wednesday"), ARM("thu", 3, "Thursday"),
    ARM("fri", 4, "Friday"), ARM("sat", 5, "Saturday"), ARM("sun", 6, "Sunday"),
    { .key = "latch", BOOL8(config_alarm_rule_t, latch), .def_int = 0, .live = 1, .label = "Until acknowledged",
      .help = "The alarm stays listed (and the buzzer on) after it ends, until somebody acknowledges it." },
    { .key = "cooldown", INT(config_alarm_rule_t, cooldown), .def_int = 30, .min = 0, .max = 86400, .live = 1,
      .label = "Cooldown (s)",
      .help = "After the actions ran, a new start within this runs none (a flapping event does not "
              "spam); it is still listed." },
    { .key = "popup", BOOL8(config_alarm_rule_t, popup), .def_int = 0, .live = 1, .label = "Show full screen",
      .help = "The camera full screen on the live view for alarm_actions.popup_secs, then the view before; "
              "not while a menu is open." },
    { .key = "toast", BOOL8(config_alarm_rule_t, toast), .def_int = 1, .live = 1, .label = "Message on screen",
      .help = "A line in the screen's notifications (the bell's list, Events > Live alarms)." },
    { .key = "buzzer", BOOL8(config_alarm_rule_t, buzzer), .def_int = 0, .live = 1, .label = "Buzzer",
      .help = "The recorder's buzzer while the alarm lasts (alarm_actions.buzzer_*)." },
    { .key = "record", BOOL8(config_alarm_rule_t, record), .def_int = 0, .live = 1, .label = "Record",
      .help = "The camera records while the alarm lasts and alarm_actions.record_post s after, whatever its "
              "Record week says (unless its Record Mode is stop); hours that record anyway are not changed." },
    { .key = "record_cameras", PACKED(config_alarm_rule_t, record_cameras, k_chans_codec), .def_str = "", .live = 1,
      .label = "Also record cameras",
      .help = "Other channels recorded the same way, separated by commas (\"1,3\")." },
    { .key = "snapshot", BOOL8(config_alarm_rule_t, snapshot), .def_int = 0, .live = 1, .label = "Snapshot",
      .help = "A picture of the camera as the alarm starts (snapshot.*), named after it; the alarm's mail "
              "attaches it when it is taken by then." },
    { .key = "mail", BOOL8(config_alarm_rule_t, mail), .def_int = 0, .live = 1, .label = "Mail",
      .help = "A mail through smtp to alarm_actions.mail_to (else smtp.to): alarms that start together go in "
              "one mail, at most one every alarm_actions.mail_interval s." },
    { .key = "telegram", BOOL8(config_alarm_rule_t, telegram), .def_int = 0, .live = 1, .label = "Telegram",
      .help = "A message through the Telegram bot (telegram): the alarm, a picture of the camera and a "
              "clip as telegram.photo and telegram.clip say. Each start sends one, after the cooldown." },
    { .key = "center", BOOL8(config_alarm_rule_t, center), .def_int = 0, .live = 1, .label = "Alarm center",
      .help = "The alarm's start and stop POSTed as JSON to the alarm center (alarm.host)." },
    { .key = "hook", STR(config_alarm_rule_t, hook), .def_str = "", .live = 1, .check = check_hook_ref,
      .label = "Webhook",
      .help = "The webhook (hooks[].name) the alarm is sent to as it starts (and ends, as the hook says), "
              "all for every hook, empty for none. Each start sends, after the cooldown." },
    { .key = "ptz_camera", INT8(config_alarm_rule_t, ptz_camera), .def_int = 0, .min = 0, .max = CHANNEL_MAX,
      .live = 1, .label = "PTZ camera", .help = "CAMn that goes to ptz_preset when the alarm starts; 0: none." },
    { .key = "ptz_preset", STR(config_alarm_rule_t, ptz_preset), .def_str = "", .live = 1, .check = check_word,
      .label = "PTZ preset", .help = "The preset's id (NETIP: 1..255; ONVIF: its token)." },
    { .key = "alarm_out", PACKED(config_alarm_rule_t, alarm_out, k_outs_codec), .def_str = "", .live = 1,
      .label = "Alarm output",
      .help = "The recorder's own alarm outputs (relays) switched on, separated by commas (\"1,2\"): for "
              "alarm_actions.out_secs, or while the alarm lasts; acknowledging switches them off. Outputs are "
              "alarm_actions.out_gpios, else the board's own where vigil knows them." },
    { .key = "camera_out", PACKED(config_alarm_rule_t, camera_out, k_outs_codec), .def_str = "", .live = 1,
      .label = "Camera's alarm output",
      .help = "The camera's own alarm outputs (relays) switched on the same way, over its protocol (NETIP "
              "Alarm.AlarmOut, ONVIF SetRelayOutputState, Dahua AlarmOut, Hikvision ISAPI IO outputs)." },
    { .key = "ftp", BOOL8(config_alarm_rule_t, ftp), .def_int = 0, .live = 1, .label = "FTP upload",
      .help = "The alarm's snapshot and its clip (as alarm_actions.ftp_what says) uploaded to the FTP share "
              "alarm_actions.ftp_share, whatever that share's own choice of cameras and events; the clip "
              "only of what the camera recorded." },
    { .key = "tour", PACKED(config_alarm_rule_t, tour, k_chans_codec), .def_str = "", .live = 1,
      .label = "Tour cameras",
      .help = "Cameras shown full screen on the recorder's screen in turn, alarm_actions.tour_secs each, "
              "then the view before (one: that camera for that long); not while a menu is open." },
};

static int check_plates(const char *v, char *msg, size_t cap)
{
    for (const char *p = v; *p;) {
        size_t n = strcspn(p, ",");
        char one[64], norm[64];
        if (n >= sizeof one) {
            snprintf(msg, cap, "plates: one of them is too long");
            return -1;
        }
        memcpy(one, p, n);
        one[n] = 0;
        if (!plate_norm(one, norm, sizeof norm) && strspn(one, " ") != n) {
            snprintf(msg, cap, "plates: \"%.20s\" is not a plate", one);
            return -1;
        }
        p += n;
        if (*p == ',') ++p;
    }
    return 0;
}

/* GPIOs "12,13": numbers 0..1023, at most ALARM_OUTS_MAX of them. */
static int check_gpios(const char *v, char *msg, size_t cap)
{
    int n = 0;
    for (const char *p = v; *p;) {
        while (*p == ',' || *p == ' ') ++p;
        if (!*p) break;
        char *end;
        long g = strtol(p, &end, 10);
        if (end == p || g < 0 || g > 1023 || (*end && *end != ',' && *end != ' ') || ++n > ALARM_OUTS_MAX) {
            snprintf(msg, cap, "out_gpios: up to %d GPIO numbers 0..1023, separated by commas", ALARM_OUTS_MAX);
            return -1;
        }
        p = end;
    }
    return 0;
}

/* A share's name or "": not checked against nas[] (a share removed would
 * refuse Storage's save); a name that is no FTP share is said in the log
 * when an upload finds none. */
static int check_nas_ref(const char *v, char *msg, size_t cap) { return v[0] ? check_nas_name(v, msg, cap) : 0; }

static const char *const k_ftp_what[] = { "both", "snapshot", "clip", NULL };

static const schema_field_t alarm_actions_fields[] = {
    { .key = "popup_secs", INT(config_alarm_actions_t, popup_secs), .def_int = 10, .min = 3, .max = 600,
      .live = 1, .label = "Full screen for (s)",
      .help = "How long an alarm shows its camera full screen before the live view goes back." },
    { .key = "buzzer_gpio", INT(config_alarm_actions_t, buzzer_gpio), .def_int = -1, .min = -1, .max = 1023,
      .live = 1, .label = "Buzzer GPIO",
      .help = "The GPIO the buzzer is on (/sys/class/gpio numbering). -1: the board's own, where vigil "
              "knows it (the SSR621Q NVR's, GPIO 34), else none." },
    { .key = "buzzer_active_low", BOOL(config_alarm_actions_t, buzzer_active_low), .def_int = 0, .live = 1,
      .label = "Buzzer active low", .help = "With buzzer_gpio: the buzzer sounds when the GPIO is low." },
    { .key = "buzzer_secs", INT(config_alarm_actions_t, buzzer_secs), .def_int = 30, .min = 0, .max = 3600,
      .live = 1, .label = "Buzzer at most (s)",
      .help = "After the alarm started; 0: until it is acknowledged (or ends, unless latched)." },
    { .key = "record_post", INT(config_alarm_actions_t, record_post), .def_int = 30, .min = 0, .max = 3600,
      .live = 1, .label = "Record after (s)", .help = "Recording goes on this long after an alarm ends." },
    { .key = "mail_to", STR(config_alarm_actions_t, mail_to), .def_str = "", .live = 1, .check = check_mails,
      .label = "Mail alarms to", .help = "Addresses, separated by commas. Empty: smtp.to." },
    { .key = "mail_interval", INT(config_alarm_actions_t, mail_interval), .def_int = 60, .min = 10, .max = 86400,
      .live = 1, .label = "A mail at most every (s)",
      .help = "Alarms meanwhile wait and go in the next mail." },
    { .key = "plates", STR(config_alarm_actions_t, plates), .def_str = "", .live = 1, .check = check_plates,
      .label = "Listed plates",
      .help = "Licence plates that raise the alarm \"plate\" (Listed plate) when a camera reads one, separated "
              "by commas: \"A123BC77, K777OO\". Case, spaces and the Latin and Cyrillic look-alikes do not count; "
              "? stands for any one character, * for any number (A12*; alone: every plate). Empty: none." },
    { .key = "out_secs", INT(config_alarm_actions_t, out_secs), .def_int = 10, .min = 0, .max = 3600, .live = 1,
      .label = "Alarm output for (s)",
      .help = "How long an alarm keeps an alarm output on (the recorder's or a camera's); 0: while the alarm "
              "lasts (or until acknowledged, when latched)." },
    { .key = "out_gpios", STR(config_alarm_actions_t, out_gpios), .def_str = "", .live = 1, .check = check_gpios,
      .label = "Alarm output GPIOs",
      .help = "The recorder's alarm outputs 1, 2, ... as GPIOs (/sys/class/gpio numbering), separated by "
              "commas: \"12,13\". Empty: the board's own, where vigil knows them." },
    { .key = "out_active_low", BOOL(config_alarm_actions_t, out_active_low), .def_int = 0, .live = 1,
      .label = "Alarm outputs active low", .help = "With out_gpios: an output is on when its GPIO is low." },
    { .key = "ftp_share", STR(config_alarm_actions_t, ftp_share), .def_str = "", .live = 1, .check = check_nas_ref,
      .label = "FTP upload to",
      .help = "The FTP share (nas[].name, type ftp) the rules' FTP upload sends to. Empty: none." },
    { .key = "ftp_what", ENUM(config_alarm_actions_t, ftp_what, k_ftp_what), .def_str = "both", .live = 1,
      .label = "FTP upload of",
      .help = "both: the snapshot as the alarm starts and the clip once it ended; snapshot; clip (record.pre_s "
              "before it to alarm_actions.record_post after)." },
    { .key = "tour_secs", INT(config_alarm_actions_t, tour_secs), .def_int = 10, .min = 2, .max = 600, .live = 1,
      .label = "Tour: each camera for (s)",
      .help = "A rule's tour shows each of its cameras full screen this long." },
};

static const schema_field_t time_fields[] = {
    { .key = "ntp", BOOL(config_time_t, ntp), .def_int = 1, .live = 1, .label = "Synchronise with NTP",
      .help = "Keep the clock from the servers in /etc/ntp.conf (the firmware's ntpd)." },
    { .key = "ntp_interval", INT(config_time_t, ntp_interval), .def_int = 60, .min = 10, .max = 1440,
      .live = 1, .label = "Check every (min)",
      .help = "How often vigild asks the servers itself, to show the last sync and to set the "
              "clock if the firmware's ntpd is not running." },
};

static int check_hhmm(const char *v, char *msg, size_t cap)
{
    int h, m;
    if (ar_parse_hhmm(v, &h, &m) < 0) {
        snprintf(msg, cap, "must be HH:MM, 00:00 to 23:59");
        return -1;
    }
    return 0;
}

static const char *const reboot_schedules[] = { "off", "daily", "weekly", NULL };
static const char *const week_days[] = { "mon", "tue", "wed", "thu", "fri", "sat", "sun", NULL };

static const schema_field_t reboot_fields[] = {
    { .key = "schedule", ENUM(config_reboot_t, schedule, reboot_schedules), .def_str = "off", .live = 1,
      .label = "Schedule",
      .help = "off; daily at the time below; weekly on the day below at that time. The recordings are "
              "closed and the disks synced first. Held while a firmware upgrade, a format, a surface scan, a "
              "video backup or an unconfirmed network change is under way (up to 2 hours, then skipped)." },
    { .key = "day", ENUM(config_reboot_t, day, week_days), .def_str = "sun", .live = 1, .label = "Day",
      .help = "weekly: the day of the week." },
    { .key = "time", STR(config_reboot_t, time), .def_str = "03:00", .live = 1, .check = check_hhmm,
      .label = "Time",
      .help = "Local time (System, General: the time zone). On the night the clocks go forward, a "
              "time they skip is the first minute after the jump; on the night they go back, the first of "
              "the two." },
};

static const schema_field_t watchdog_fields[] = {
    { .key = "enabled", BOOL(config_watchdog_t, enabled), .def_int = 1, .live = 1, .label = "Enabled",
      .help = "vigild feeds the board's watchdog (/dev/watchdog) while the screen, the cameras' sessions "
              "and the recording keep turning: a board, or vigild, that hangs resets itself. Off: disarmed." },
    { .key = "timeout", INT(config_watchdog_t, timeout), .def_int = 60, .min = 10, .max = 300, .live = 1,
      .label = "Timeout (s)",
      .help = "How long after the last feed the board resets. The driver may round it to what the "
              "hardware can count." },
};

static const schema_field_t ui_fields[] = {
    { .key = "language", ENUM(config_ui_t, language, languages), .def_str = "en", .live = 1,
      .label = "Language", .help = "Of the menus on the screen, and of the web interface where a browser has not "
                                   "chosen its own." },
    { .key = "date_format", ENUM(config_ui_t, date_format, date_formats), .def_str = "YYYY-MM-DD",
      .live = 1, .label = "Date format", .help = "" },
    { .key = "time_format", ENUM(config_ui_t, time_format, time_formats), .def_str = "24h", .live = 1,
      .label = "Time format", .help = "" },
    { .key = "login", BOOL(config_ui_t, login), .def_int = 0, .live = 1, .label = "Log in on screen",
      .help = "The menus and settings ask for a user and its password (vigil's users, or the "
              "system account, which always works); the live view stays." },
    { .key = "idle_logout", INT(config_ui_t, idle_logout), .def_int = 10, .min = 0, .max = 240, .live = 1,
      .label = "Log out after (min)", .help = "Without a key or the mouse for this long. 0: never." },
};

#define MARGIN_HELP "Shrinks everything on HDMI and VGA (the video, the menus, the pointer) by this " \
                    "much from the edge, black around it: for a TV that cuts off the picture's edges " \
                    "(overscan). A percentage of the output's height (left and right: of its width), so it " \
                    "holds at every resolution."
#define OSD_BG_HELP "outline: hard-edged text with a thin dark edge, straight on the video; none: " \
                    "the text alone; box: on a dark box."
static const schema_field_t display_fields[] = {
    { .key = "output", ENUM(config_display_t, output, output_modes), .def_str = "auto", .live = 1,
      .label = "Output resolution",
      .help = "HDMI and VGA, as WIDTHxHEIGHT@HZ, or auto: the monitor's own mode (its EDID) where the "
              "board can read it and drives it, 1280x720@60 otherwise. The menus keep their layout, scaled "
              "to it; the video is shown at the output's own resolution. A mode the board does not drive "
              "is ignored." },
    { .key = "ui_scale", INT(config_display_t, ui_scale), .def_int = 80, .min = 70, .max = 100, .live = 1,
      .label = "UI size (%)",
      .help = "The on-screen menus, panels, buttons and text at this share of their full size: 100, "
              "90, 80 or 70 (another number is taken as the nearest of them). Smaller leaves more of "
              "the screen to the video; the live view's tiles fill it at every size. The web "
              "interface keeps its own." },
    { .key = "ui_format", ENUM(config_display_t, ui_format, ui_formats), .def_str = "argb8888",
      .label = "UI colours",
      .help = "The on-screen UI's pixels, where the board has the choice (Novatek NVRs; ignored "
              "elsewhere). argb8888 (the default): 32 bits a pixel, smooth edges and see-through "
              "shades over the video. argb1555: 16 bits, half the display's memory reads for the UI "
              "(about 200 MB/s less at 1080p60) and 4 MB less of the video memory, for a board whose "
              "picture tears or drops out under load; the UI is either opaque or a hole over the video "
              "(no see-through shades), text edges are harder and colours are dithered. Read when "
              "vigild starts; back to argb8888 only after a reboot (the display keeps the plane it "
              "was given until then)." },
    { .key = "video_aspect", ENUM(config_display_t, video_aspect, video_aspects), .def_str = "stretch", .live = 1,
      .label = "Video aspect",
      .help = "stretch (the default, as recorders show it): the whole picture fills its tile or the full "
              "screen, whatever its shape, no bars. fit: each picture keeps its shape, with black bars "
              "where the shapes differ; a sub-stream (704x576, 800x448, ...) is shown at its main "
              "stream's shape. fill: the picture keeps its shape and covers the whole tile, what "
              "overflows cut off (a 4:3 camera in a 16:9 tile loses a strip at the top and at the "
              "bottom). The web interface's Live and Playback follow it." },
    { .key = "clock_position", ENUM(config_display_t, clock_position, clock_positions), .def_str = "top-right",
      .live = 1, .label = "Clock",
      .help = "Where the date and time are on the live view; their format is ui.date_format and "
              "ui.time_format." },
    { .key = "clock_size", ENUM(config_display_t, clock_size, osd_sizes), .def_str = "medium", .live = 1,
      .label = "Clock size", .help = "" },
    { .key = "clock_background", ENUM(config_display_t, clock_background, osd_backgrounds),
      .def_str = "outline", .live = 1, .label = "Clock background", .help = OSD_BG_HELP },
    { .key = "name_position", ENUM(config_display_t, name_position, name_positions), .def_str = "auto",
      .live = 1, .label = "Camera names",
      .help = "The corner of each tile with its camera's name. auto: bottom left, and none where the "
              "camera draws its own on its picture (on the web interface's Live too)." },
    { .key = "name_size", ENUM(config_display_t, name_size, osd_sizes), .def_str = "medium", .live = 1,
      .label = "Camera name size", .help = "A size smaller in small tiles." },
    { .key = "name_background", ENUM(config_display_t, name_background, osd_backgrounds),
      .def_str = "outline", .live = 1, .label = "Camera name background", .help = OSD_BG_HELP },
    { .key = "icons_position", ENUM(config_display_t, icons_position, corners), .def_str = "bottom-right",
      .live = 1, .label = "Status icons",
      .help = "The corner of each tile with REC and the camera's events; in the names' corner they go "
              "just above the name (below it at the top)." },
    { .key = "icons_background", ENUM(config_display_t, icons_background, osd_backgrounds),
      .def_str = "outline", .live = 1, .label = "Status icons background", .help = OSD_BG_HELP },
    /* the output's margins, picture and sound */
    { .key = "margin_top", INT(config_display_t, margin_top), .def_int = 0, .min = 0, .max = OVERSCAN_MAX_PCT,
      .live = 1, .label = "Top margin (%)", .help = MARGIN_HELP },
    { .key = "margin_bottom", INT(config_display_t, margin_bottom), .def_int = 0, .min = 0,
      .max = OVERSCAN_MAX_PCT, .live = 1, .label = "Bottom margin (%)", .help = "As margin_top, at the bottom edge." },
    { .key = "margin_left", INT(config_display_t, margin_left), .def_int = 0, .min = 0, .max = OVERSCAN_MAX_PCT,
      .live = 1, .label = "Left margin (%)", .help = "As margin_top, at the left edge (% of the width)." },
    { .key = "margin_right", INT(config_display_t, margin_right), .def_int = 0, .min = 0,
      .max = OVERSCAN_MAX_PCT, .live = 1, .label = "Right margin (%)", .help = "As margin_top, at the right edge." },
    { .key = "picture", ENUM(config_display_t, picture, picture_presets), .def_str = "standard", .live = 1,
      .label = "Picture",
      .help = "HDMI and VGA: standard (as the display starts), bright (more contrast), soft (less "
              "contrast, colour and sharpening), vivid (more contrast and colour). Where the board "
              "has no such controls it is ignored." },
    { .key = "hdmi_volume", INT(config_display_t, hdmi_volume), .def_int = 80, .min = 0, .max = 100, .live = 1,
      .label = "HDMI volume",
      .help = "0..100, the sound the HDMI output carries. Where the board has no sound on HDMI "
              "(or nothing plays yet) it is kept for when there is." },
    { .key = "hdmi_mute", BOOL(config_display_t, hdmi_mute), .def_int = 0, .live = 1, .label = "HDMI mute",
      .help = "" },
    { .key = "tv_standard", ENUM(config_display_t, tv_standard, tv_standards), .def_str = "off", .live = 1,
      .label = "TV out (CVBS)",
      .help = "The board's composite (CVBS) output, where it has one: the same picture as HDMI and "
              "VGA, menus and all, scaled to the TV. pal (720x576, 50 Hz), ntsc (720x480, 60 Hz) "
              "or off (the default: on an NA51103 NVR the copy for the TV stops the VGA picture). "
              "Ignored where the board has no TV output." },
    { .key = "tv_margin", INT(config_display_t, tv_margin), .def_int = 0, .min = 0, .max = OVERSCAN_MAX_PCT,
      .live = 1, .label = "TV margin (%)",
      .help = "Shrinks the picture on the TV output by this much from every edge, black around it: "
              "for a TV that cuts off the picture's edges. HDMI and VGA keep theirs (margin_*)." },
    { .key = "rec_icon", BOOL(config_display_t, rec_icon), .def_int = 1, .live = 1, .label = "REC icon",
      .help = "REC in the status icons' corner of each tile while its channel records." },
    { .key = "alarm_icons", BOOL(config_display_t, alarm_icons), .def_int = 1, .live = 1, .label = "Alarm icons",
      .help = "The events the camera reports (motion, people, vehicles, line crossing, video loss, "
              "tamper, alarm input, ...) as icons in the status icons' corner, while they last." },
    { .key = "tile_dividers", BOOL(config_display_t, tile_dividers), .def_int = 1, .live = 1,
      .label = "Lines between tiles",
      .help = "A thin line around each tile of the live view. Off: the pictures touch." },
    { .key = "alert_frame", BOOL(config_display_t, alert_frame), .def_int = 0, .live = 1, .label = "Alarm frame",
      .help = "A red frame, blinking, inside the edge of a tile while its camera reports an event "
              "(the alarm icons' events); none otherwise." },
};

static const schema_field_t live_fields[] = {
    { .key = "layout", ENUM(config_live_t, layout, live_layouts), .def_str = "2x2", .live = 1, .label = "Layout",
      .help = "The live view's windows (1+7: one large, seven small; 2+8: two large, eight small). One with "
              "more windows than the board has channels shows the largest that fits. A camera full screen by a double click is "
              "not kept, the grid it came from is." },
    { .key = "page", INT(config_live_t, page), .def_int = 1, .min = 1, .max = LIVE_PAGE_MAX, .live = 1,
      .label = "Page",
      .help = "Which cameras the layout shows: 1 the first ones (CAM1.. for 2x2: CAM1-CAM4), 2 the next, "
              "...; past the last page, the last." },
    { .key = "view", STR(config_live_t, view), .def_str = "", .live = 1, .label = "View",
      .help = "A view of your own (views[].name) shown instead of the layout; empty, or one that is not "
              "there: the layout." },
    { .key = "ai_events", BOOL(config_live_t, ai_events), .def_int = 0, .live = 1, .label = "AI Events",
      .help = "What the cameras detect (people, faces, vehicles, plates, lines crossed, ...) in a bar at the right of the "
              "windows, the newest on top, each with its picture and time." },
    { .key = "ai_show", STR(config_live_t, ai_show), .def_str = "", .live = 1, .check = check_feed_kinds,
      .label = "AI Events: shown",
      .help = "The kinds chosen in the bar's own list (human,plate); empty: every one ai_feed.kinds lets by." },
};

static const schema_field_t ai_feed_fields[] = {
    { .key = "cameras", STR(config_ai_feed_t, cameras), .def_str = "all", .live = 1, .check = check_group_cams,
      .label = "Cameras", .help = "Whose detections the bar shows: \"all\", or channels (1,3,5)." },
    { .key = "kinds", STR(config_ai_feed_t, kinds), .def_str = "all", .live = 1, .check = check_feed_kinds,
      .label = "Events",
      .help = "\"all\", or some of human, face, vehicle, plate, line_crossing, intrusion, animal, loitering, "
              "separated by commas." },
    { .key = "repeat_s", INT(config_ai_feed_t, repeat_s), .def_int = 30, .min = 0, .max = 3600, .live = 1,
      .label = "Group repeats (s)",
      .help = "The same kind again from the same camera (the same plate, for plates) within this many seconds: one "
              "entry, with how many. 0: each its own." },
};

static const schema_field_t view_fields[] = {
    { .key = "name", STR(config_view_t, name), .required = 1, .live = 1, .check = check_view_name, .label = "Name",
      .help = "What the Split menu calls it; unique." },
    { .key = "tiles", STR(config_view_t, tiles), .required = 1, .live = 1, .check = check_view_tiles,
      .label = "Windows",
      .help = "Each window as x,y,w,h on a grid of 24 x 24 over the screen, spaces between them; x,y,w,h,N keeps "
              "CAMn in it on every page, the others take the remaining cameras in order. \"0,0,24,12,1 0,12,12,12 "
              "12,12,12,12\": a panoramic CAM1 across the top, two cameras under it. 36 at most, none over "
              "another; what none covers stays black." },
};

static const schema_field_t api_fields[] = {
    { .key = "listen", STR(config_api_t, listen), .def_str = "0.0.0.0:8080", .check = check_listen, .live = 1,
      .label = "Listen on", .help = "IPv4 address and port of the HTTP API, or just the port. "
                                    "Empty: no API. A change moves it at once (Network -> Ports); a port "
                                    "that is taken is refused." },
    { .key = "auth", BOOL(config_api_t, auth), .def_int = 1, .live = 1,
      .label = "Require a password",
      .help = "HTTP Basic authentication: vigil's users (api.users), or the system account. "
              "Turning it off lets anyone on the network change the configuration." },
    { .key = "user", STR(config_api_t, user), .def_str = "root", .live = 1, .check = check_user,
      .label = "Account", .help = "The system account that logs in with every permission "
                                  "(also as \"admin\" while no user of that name exists)." },
    { .key = "shadow", STR(config_api_t, shadow), .def_str = "/etc/shadow", .live = 1,
      .check = check_shadow, .label = "Password file",
      .help = "The shadow file holding the account's password hash." },
    { .key = "users", STR(config_api_t, users), .def_str = "/etc/vigil.users.yaml", .live = 1,
      .check = check_shadow, .label = "Accounts file",
      .help = "vigil's own users and groups, with their permissions (written by the API and "
              "the UI, mode 0600). The account above always logs in too, with every "
              "permission, so nobody is locked out." },
};

static const schema_field_t web_fields[] = {
    { .key = "enabled", BOOL(config_web_t, enabled), .def_int = 1, .live = 1, .label = "Enabled",
      .help = "The web interface at http://<this recorder>/ (docs/web.md): the live view and the "
              "settings, each user with what the group's permissions allow, and the zero channel, "
              "this screen with its mouse and keyboard in a browser (docs/api.md, Zero channel), for "
              "groups with the remote permission (admin). Nobody gets in until an account has a "
              "password." },
    { .key = "listen", STR(config_web_t, listen), .def_str = "0.0.0.0:80", .check = check_listen, .live = 1,
      .label = "Listen on", .help = "IPv4 address and port of its web server, or just the port. "
                                    "Empty: off. A change moves it at once (Network -> Ports); a port "
                                    "that is taken is refused." },
    { .key = "fps", INT(config_web_t, fps), .def_int = 15, .min = 1, .max = 30, .live = 1,
      .label = "Pictures a second, at most",
      .help = "The zero channel's. Fewer when nothing moves, the network or the browser is slower, or "
              "encoding would take more than half a CPU core." },
    { .key = "viewers_max", INT(config_web_t, viewers_max), .def_int = 16, .min = 0, .max = 16, .live = 1,
      .label = "Browsers with live video, at most",
      .help = "Browser windows showing the live view at once; one more is told the recorder is busy. "
              "0: no video in browsers (the zero channel still shows the screen)." },
    { .key = "streams_max", INT(config_web_t, streams_max), .def_int = 0, .min = 0, .max = 576, .live = 1,
      .label = "Camera streams to browsers, at most",
      .help = "Every browser's tiles together; 0: no limit. Browsers showing the same camera share its "
              "pictures in memory. A tile past the limit says so." },
};

/* "auto", or WxH: even, 64x64 to 1920x1080 (what the platform takes is
 * its own: hal_zero.h, the status says what runs). */
static int check_zero_size(const char *v, char *msg, size_t cap)
{
    if (!strcmp(v, "auto")) return 0;
    unsigned w, h;
    char tail;
    if (sscanf(v, "%ux%u%c", &w, &h, &tail) == 2 && w >= 64 && h >= 64 && w <= 1920 && h <= 1080 && !(w & 1) &&
        !(h & 1))
        return 0;
    snprintf(msg, cap, "\"auto\", or WxH: even, from 64x64 to 1920x1080");
    return -1;
}

static const schema_field_t zero_fields[] = {
    { .key = "stream", BOOL(config_zero_t, stream), .def_int = 0, .live = 1, .label = "Video stream",
      .help = "The screen as the monitor shows it, the cameras' tiles and the UI over them, encoded by "
              "the recorder's own video encoder: rtsp://<this recorder>/ch0, and the Console page plays "
              "it instead of the pictures it puts together itself. Never recorded. On a DVR it takes "
              "encoder time and media memory from the analog inputs (Operation -> Mode). Only where the "
              "platform encodes its screen: its output read back (HiSilicon), or composed on the CPU "
              "as for the Console (SigmaStar; docs/api.md, Zero channel)." },
    { .key = "size", STR(config_zero_t, size), .def_str = "auto", .check = check_zero_size, .live = 1,
      .label = "Size",
      .help = "The stream's picture: auto, the screen's shape at the largest size the platform encodes "
              "it, at most 1280x720 on a recorder with 256 MB of memory or less; or WxH, at most the "
              "platform's." },
    { .key = "fps", INT(config_zero_t, fps), .def_int = 10, .min = 1, .max = 30, .live = 1,
      .label = "Pictures a second" },
    { .key = "kbps", INT(config_zero_t, kbps), .def_int = 1024, .min = 64, .max = 8192, .live = 1,
      .label = "Bit rate, kbit/s" },
    { .key = "codec", ENUM(config_zero_t, codec, zero_codecs), .def_str = "h264", .live = 1, .label = "Codec",
      .help = "H.265 only where the encoder has it; else H.264." },
};

static const schema_field_t rtsp_server_fields[] = {
    { .key = "enabled", BOOL(config_rtsp_server_t, enabled), .def_int = 1, .live = 1, .label = "Enabled",
      .help = "The cameras' streams to other clients (a VMS, VLC, another recorder) at "
              "rtsp://<this recorder>/ch1/main and /ch1/sub, as the cameras send them, and their "
              "recordings at /ch1/main?start=<time> (docs/rtsp.md)." },
    { .key = "port", INT(config_rtsp_server_t, port), .def_int = 554, .min = 1, .max = 65535, .live = 1,
      .label = "Port", .help = "Its TCP port; RTP over UDP goes from a pair of ports from 6970 up." },
    { .key = "auth", BOOL(config_rtsp_server_t, auth), .def_int = 1, .live = 1,
      .label = "Require a password",
      .help = "Digest authentication against vigil's users; their group needs the live permission "
              "for the cameras, playback for the recordings. Off: anyone on the network can watch every "
              "camera and its recordings." },
    { .key = "clients_max", INT(config_rtsp_server_t, clients_max), .def_int = 0, .min = 0, .max = 160,
      .live = 1, .label = "Clients at once, at most",
      .help = "Clients being sent a stream at the same time; 0: no limit. Clients of one stream share "
              "its pictures in memory." },
};

/* ---- P2P: Camex networks (docs/p2p.md) ----------------------------------------------- */

/* A label: letters, digits, space, '.', '_', '-'; the API names an entry
 * by it (/api/v1/network/p2p/<name>). */
static int check_p2p_name(const char *v, char *msg, size_t cap)
{
    size_t n = strspn(v, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 ._-");
    if (v[n] || !n || n > CONFIG_P2P_NAME_MAX || v[0] == ' ' || v[n - 1] == ' ') {
        snprintf(msg, cap, "letters, digits, space, '.', '_' and '-', 1 to %d", CONFIG_P2P_NAME_MAX);
        return -1;
    }
    return 0;
}

/* camex --genkey's public_key=: base64 of 32 bytes. */
static int check_pubkey(const char *v, char *msg, size_t cap)
{
    if (!*v) return 0;
    size_t n = strspn(v, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/");
    if (n != 43 || strcmp(v + n, "=") != 0) {
        snprintf(msg, cap, "the server's public_key (44 characters of base64, from camex --genkey)");
        return -1;
    }
    return 0;
}

/* A client ID is a name on the server (its logs, nginx's host names). */
static int check_client_id(const char *v, char *msg, size_t cap)
{
    size_t n = strspn(v, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-");
    if (v[n] || n > 31) {
        snprintf(msg, cap, "letters, digits, '.', '_' and '-', at most 31");
        return -1;
    }
    return 0;
}

/* The client options vigild passes on, each with what its value may be:
 * nothing else reaches camex's command line (a --mode, a --pid-file). */
static const struct {
    const char *name;
    char kind;                      /* 0 no value, 'n' a number, 'w' a word, 't' udp or tcp */
    int  min, max;                  /* 'n': the range; 'w': the longest */
} k_p2p_opts[] = {
    { "mtu", 'n', 576, 9000 },      { "transport", 't', 0, 0 },        { "keepalive", 'n', 0, 3600 },
    { "server-timeout", 'n', 5, 3600 }, { "network-selector", 'w', 0, 63 }, { "create-network", 0, 0, 0 },
    { "web-port", 'n', 1, 65535 },  { "bind-dev", 'w', 0, 15 },        { "verbose", 0, 0, 0 },
};

int config_p2p_options(const char *opts, char *buf, size_t cap, const char **argv, int max, char *msg,
                       size_t mcap)
{
    int n = 0;
    size_t used = 0;
    const char *p = opts;
    for (;;) {
        while (*p == ' ' || *p == '\t') ++p;
        if (!*p) return n;
        size_t len = strcspn(p, " \t");
        char tok[160];
        snprintf(tok, sizeof tok, "%.*s", (int)(len < sizeof tok ? len : sizeof tok - 1), p);
        p += len;
        if (strncmp(tok, "--", 2) != 0) {
            snprintf(msg, mcap, "%s: options are --name or --name=value", tok);
            return -1;
        }
        char *val = strchr(tok, '=');
        if (val) *val++ = 0;
        int k = -1;
        for (size_t i = 0; i < sizeof k_p2p_opts / sizeof k_p2p_opts[0] && k < 0; ++i)
            if (!strcmp(tok + 2, k_p2p_opts[i].name)) k = (int)i;
        if (k < 0) {
            snprintf(msg, mcap, "%s: not passed on (--mtu, --transport, --keepalive, --server-timeout, "
                                "--network-selector, --create-network, --web-port, --bind-dev, --verbose)", tok);
            return -1;
        }
        char kind = k_p2p_opts[k].kind;
        char v[80] = "";
        if (kind && !val) {                 /* "--mtu 1280": the value is the next word */
            while (*p == ' ' || *p == '\t') ++p;
            size_t vl = strcspn(p, " \t");
            snprintf(v, sizeof v, "%.*s", (int)(vl < sizeof v ? vl : sizeof v - 1), p);
            p += vl;
        } else if (val) {
            snprintf(v, sizeof v, "%s", val);
        }
        if (!kind && val) {
            snprintf(msg, mcap, "%s takes no value", tok);
            return -1;
        }
        if (kind == 'n') {
            char *end;
            long x = strtol(v, &end, 10);
            if (!*v || *end || x < k_p2p_opts[k].min || x > k_p2p_opts[k].max) {
                snprintf(msg, mcap, "%s: a number %d..%d", tok, k_p2p_opts[k].min, k_p2p_opts[k].max);
                return -1;
            }
        } else if (kind == 't' && strcmp(v, "udp") && strcmp(v, "tcp")) {
            snprintf(msg, mcap, "%s: udp or tcp", tok);
            return -1;
        } else if (kind == 'w') {
            size_t wl = strspn(v, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-");
            if (!*v || v[wl] || wl > (size_t)k_p2p_opts[k].max) {
                snprintf(msg, mcap, "%s: letters, digits, '.', '_' and '-', at most %d", tok, k_p2p_opts[k].max);
                return -1;
            }
        }
        char one[160];
        int ol = kind ? snprintf(one, sizeof one, "%s=%s", tok, v) : snprintf(one, sizeof one, "%s", tok);
        if (n >= max || used + (size_t)ol + 1 > cap) {
            snprintf(msg, mcap, "too many options");
            return -1;
        }
        memcpy(buf + used, one, (size_t)ol + 1);
        argv[n++] = buf + used;
        used += (size_t)ol + 1;
    }
}

static int check_p2p_opts(const char *v, char *msg, size_t cap)
{
    char buf[256];
    const char *argv[16];
    return config_p2p_options(v, buf, sizeof buf, argv, 16, msg, cap) < 0 ? -1 : 0;
}

static const schema_field_t p2p_fields[] = {
    { .key = "name", STR(config_p2p_t, name), .required = 1, .live = 1, .check = check_p2p_name, .label = "Name",
      .help = "A label of yours (office, site-2); the API names the entry by it." },
    { .key = "enabled", BOOL(config_p2p_t, enabled), .def_int = 1, .live = 1, .label = "Enabled",
      .help = "Join the network: vigild runs a camex client for it, and starts it again when it ends." },
    { .key = "server", STR(config_p2p_t, server), .required = 1, .live = 1, .check = check_host,
      .label = "Server", .help = "The camex server: host name or IPv4 address." },
    { .key = "port", INT(config_p2p_t, port), .def_int = 5800, .min = 1, .max = 65535, .live = 1, .label = "Port",
      .help = "The server's port, UDP (or TCP with --transport=tcp in options)." },
    { .key = "network", STR(config_p2p_t, network), .required = 1, .secret = SCHEMA_SECRET, .live = 1,
      .label = "Network name",
      .help = "The network's name is its key: whoever knows it can join. Shown as ***; sent back as *** it is "
              "kept. Sealed in this file (docs/security.md)." },
    { .key = "server_pubkey", STR(config_p2p_t, server_pubkey), .def_str = "", .live = 1, .check = check_pubkey,
      .label = "Server key",
      .help = "The server's public_key (camex --genkey). Empty: the key the server gives first is kept and "
              "checked from then on." },
    { .key = "client_id", STR(config_p2p_t, client_id), .def_str = "", .live = 1, .check = check_client_id,
      .label = "Client ID",
      .help = "This recorder's ID on the server; its tunnel address follows from it. Empty: the MAC of the "
              "default route's interface, as camex takes it." },
    { .key = "options", STR(config_p2p_t, options), .def_str = "", .live = 1, .check = check_p2p_opts,
      .label = "Options",
      .help = "More of camex's client options: --mtu=N, --transport=tcp, --keepalive=S, --server-timeout=S, "
              "--network-selector=WORD, --create-network, --web-port=N, --bind-dev=IFACE, --verbose." },
};

/* ---- plugins (docs/plugins.md) ------------------------------------------------------- */

static int check_plugin_id(const char *v, char *msg, size_t cap)
{
    size_t n = strspn(v, "abcdefghijklmnopqrstuvwxyz0123456789-_");
    if (v[n] || !n || n > CONFIG_PLUGIN_ID_MAX) {
        snprintf(msg, cap, "small letters, digits, '-' and '_', 1 to %d", CONFIG_PLUGIN_ID_MAX);
        return -1;
    }
    return 0;
}

static const schema_field_t plugin_fields[] = {
    { .key = "id", STR(config_plugin_t, id), .required = 1, .live = 1, .check = check_plugin_id, .label = "ID",
      .help = "The plugin: its directory's name." },
    { .key = "enabled", BOOL(config_plugin_t, enabled), .def_int = 0, .live = 1, .label = "Enabled",
      .help = "Run it: vigild starts it, and starts it again when it ends." },
    { .key = "settings", STR(config_plugin_t, settings), .def_str = "", .secret = SCHEMA_SECRET, .live = 1,
      .label = "Settings",
      .help = "The plugin's own settings, a JSON object. Sealed in this file, as they may hold passwords "
              "(docs/security.md); shown as ***, and kept when sent back so." },
};

/* ---- RTMP push (docs/rtmp.md) ------------------------------------------------------- */

static const char *const rtmp_audio_values[] = { "camera", "silent", "off", NULL };

static int check_rtmp_name(const char *v, char *msg, size_t cap)
{
    size_t n = strspn(v, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 ._-");
    if (v[n] || !n || n > CONFIG_RTMP_NAME_MAX || v[0] == ' ' || v[n - 1] == ' ') {
        snprintf(msg, cap, "letters, digits, space, '.', '_' and '-', 1 to %d", CONFIG_RTMP_NAME_MAX);
        return -1;
    }
    return 0;
}

static int check_rtmp_url(const char *v, char *msg, size_t cap)
{
    rtmp_url_t u;
    /* With a key: the whole path is the application (the key the stream). */
    if (rtmp_url_parse(v, "k", &u, msg, cap) < 0) return -1;
    for (const unsigned char *p = (const unsigned char *)v; *p; ++p)
        if (*p <= 0x20 || *p == 0x7f) {
            snprintf(msg, cap, "no spaces or control characters");
            return -1;
        }
    return 0;
}

static const schema_field_t rtmp_push_fields[] = {
    { .key = "name", STR(config_rtmp_push_t, name), .required = 1, .live = 1, .check = check_rtmp_name,
      .label = "Name", .help = "A label of yours (youtube, site-2); the API names the entry by it." },
    { .key = "enabled", BOOL(config_rtmp_push_t, enabled), .def_int = 1, .live = 1, .label = "Enabled",
      .help = "Push the stream: connected, and connected again when the connection is lost." },
    { .key = "channel", INT(config_rtmp_push_t, channel), .def_int = 1, .min = 1, .max = CHANNEL_MAX, .live = 1,
      .label = "Channel", .help = "The channel whose camera is pushed (1, 2, ...)." },
    { .key = "stream", ENUM(config_rtmp_push_t, stream, cam_streams), .def_str = "main", .live = 1,
      .label = "Stream",
      .help = "main or sub: the camera's stream as it sends it, never re-encoded. H.265 goes as Enhanced RTMP "
              "(YouTube takes it); for a server that takes only H.264, push an H.264 stream (often the sub)." },
    { .key = "url", STR(config_rtmp_push_t, url), .required = 1, .live = 1, .check = check_rtmp_url,
      .label = "Server",
      .help = "The server's address as the service gives it, without the key: rtmp://a.rtmp.youtube.com/live2, "
              "rtmps://live-api-s.facebook.com:443/rtmp, rtmp://my-server/live. rtmps:// checks the server's "
              "certificate." },
    { .key = "key", STR(config_rtmp_push_t, key), .required = 1, .secret = SCHEMA_SECRET, .live = 1,
      .label = "Stream key",
      .help = "The stream's name on the server, its stream key: whoever has it can stream there. Shown as "
              "***; sent back as *** it is kept. Sealed in this file (docs/security.md)." },
    { .key = "audio", ENUM(config_rtmp_push_t, audio, rtmp_audio_values), .def_str = "camera", .live = 1,
      .label = "Sound",
      .help = "camera: the camera's sound, as AAC (a camera's AAC as it is; G.711 or Opus encoded to AAC 48 kHz), "
              "silence while it has none; silent: silence, for services that want a sound track; off: no "
              "sound track." },
};

static const char *const netip_enc_values[] = { "disable", "enable", "force", NULL };

static const schema_field_t netip_server_fields[] = {
    { .key = "enabled", BOOL(config_netip_server_t, enabled), .def_int = 1, .live = 1, .label = "Enabled",
      .help = "Xiongmai's own clients (CMS, VMS, XMEye on the LAN) see this recorder as an XM one: "
              "they find it by its search, play live and recorded video, talk, move PTZ cameras, take "
              "snapshots, get the alarms and read the log; and, as the logged-in vigil user's "
              "permissions allow, change the channels' cameras and titles and the cameras' own "
              "settings (cameras), set the clock and reboot (system), and change groups and users "
              "(users; passwords only here or on the web page), unless Changes is off. Its login is "
              "XM's 8-character hash over plain TCP: keep it to the LAN, or turn it off." },
    { .key = "port", INT(config_netip_server_t, port), .def_int = 34567, .min = 1, .max = 65535,
      .live = 1, .label = "TCP port", .help = "NETIP's port, 34567 on XM devices." },
    { .key = "changes", BOOL(config_netip_server_t, changes), .def_int = 1, .live = 1, .label = "Changes",
      .help = "XM's clients may change what their user's permissions allow: the channels' cameras and "
              "titles, the cameras' own settings, the clock, a reboot, groups and users. Off: they "
              "watch, play back, talk, move PTZ cameras and get alarms, and every change is refused. "
              "NETIP's login is a hash anyone who sees one login can replay: off where the LAN is not "
              "trusted." },
    { .key = "encryption", ENUM(config_netip_server_t, encryption, netip_enc_values), .def_str = "enable", .live = 1,
      .label = "Encryption",
      .help = "The login and the requests encrypted as XM devices do it. enable: clients that can encrypt do, "
              "the others connect as before; force: only clients that encrypt log in; disable: none does. "
              "Video and sound are not encrypted in any case." },
};

int config_cidr(const char *s, uint32_t *ip, int *prefix, char *err, size_t cap)
{
    char a[20];
    const char *slash = strchr(s, '/');
    size_t n = slash ? (size_t)(slash - s) : 0;
    char *end = NULL;
    long p = slash ? strtol(slash + 1, &end, 10) : 0;
    if (!slash || n >= sizeof a || slash[1] < '0' || slash[1] > '9' || *end || p < 1 || p > 32) {
        snprintf(err, cap, "an address and its prefix: 192.168.1.250/24");
        return -1;
    }
    memcpy(a, s, n);
    a[n] = 0;
    uint32_t v;
    if (disc_ip_parse(a, &v) < 0) {
        snprintf(err, cap, "'%s' is not an IPv4 address", a);
        return -1;
    }
    if ((v >> 24) == 0 || (v >> 24) == 127 || (v >> 24) >= 224) {
        snprintf(err, cap, "%s is not an address a host can have", a);
        return -1;
    }
    uint32_t host = p == 32 ? 0 : 0xffffffffu >> p;
    if (p <= 30 && ((v & host) == 0 || (v & host) == host)) {
        snprintf(err, cap, "%s is the subnet's own or broadcast address", a);
        return -1;
    }
    if (ip) *ip = v;
    if (prefix) *prefix = (int)p;
    return 0;
}

static int check_cidr(const char *v, char *msg, size_t cap) { return config_cidr(v, NULL, NULL, msg, cap); }

/* An interface an address can be given to: its name, short enough for
 * the label vigild marks its aliases with ("eth0:vg", 15 at most). */
static int check_alias_if(const char *v, char *msg, size_t cap)
{
    size_t n = strspn(v, "abcdefghijklmnopqrstuvwxyz0123456789_.-");
    if (!*v || v[n] || v[0] == '.' || n > 12) {
        snprintf(msg, cap, "an interface name (eth0, wlan0), 12 characters at most");
        return -1;
    }
    return 0;
}

static const schema_field_t network_fields[] = {
    { .key = "vnic", BOOL(config_network_t, vnic), .def_int = 0, .live = 1, .label = "VNIC",
      .help = "Automatically adds an alias for cameras in a different subnet." },
};

static const schema_field_t ip_alias_fields[] = {
    { .key = "interface", STR(config_ip_alias_t, interface), .def_str = "eth0", .live = 1,
      .check = check_alias_if, .label = "Interface" },
    { .key = "address", STR(config_ip_alias_t, address), .def_str = "", .required = 1, .live = 1,
      .check = check_cidr, .label = "Address", .help = "With its prefix: 192.168.1.250/24." },
    { .key = "auto", BOOL(config_ip_alias_t, is_auto), .def_int = 0, .live = 1, .label = "Automatic",
      .help = "Added by VNIC for a camera's subnet; removed with the last camera there." },
};

static const schema_field_t discovery_fields[] = {
    { .key = "interfaces", STR(config_discovery_t, interfaces), .def_str = "", .live = 1,
      .check = check_ifaces, .label = "Search on interfaces",
      .help = "Network interfaces to search for cameras on, separated by commas. Empty: every "
              "IPv4 interface." },
    { .key = "targets", STR(config_discovery_t, targets), .def_str = "", .live = 1,
      .check = check_targets, .label = "Also ask addresses",
      .help = "IPv4 addresses searched by unicast as well, separated by commas: cameras on a "
              "routed subnet, which searches by broadcast do not reach." },
    { .key = "prefer", STR(config_discovery_t, prefer), .def_str = "netip,dhip,onvif,sadp", .live = 1,
      .check = check_prefer, .label = "Protocol order",
      .help = "Which protocol a camera found is added with, and named by (vendor, model), when it "
              "answers more than one: NETIP names both streams, DHIP is Dahua's own, ONVIF asks the "
              "camera, SADP adds a Hikvision device as hikvision (its streams by channel, ISAPI for "
              "events and PTZ). Protocols the list leaves out come after it in this order." },
    { .key = "dahua_native", BOOL(config_discovery_t, dahua_native), .def_int = 1, .live = 1,
      .label = "Dahua's own protocol",
      .help = "A Dahua camera found (DHIP) is added over Dahua's own protocol (protocol dahua: its login, "
              "events, PTZ and clock over DHIP or DVRIP, its video over DVRIP on TCP 37777) rather than its "
              "RTSP path. Off: the RTSP path, /cam/realmonitor." },
};

static const schema_field_t onvif_server_fields[] = {
    { .key = "enabled", BOOL(config_onvif_server_t, enabled), .def_int = 1, .live = 1, .label = "Enabled",
      .help = "Be an ONVIF device for video management software and other recorders: a profile "
              "for each camera's main and sub-stream with its RTSP address, and WS-Discovery "
              "so they find this recorder (docs/onvif.md). They log in as vigil's users; the "
              "video needs the live permission." },
    { .key = "port", INT(config_onvif_server_t, port), .def_int = 8899, .min = 1, .max = 65535, .live = 1,
      .label = "Port",
      .help = "TCP port of its web service, whose device service is /onvif/device_service (port "
              "80 is the zero channel's). Discovery tells clients which port it is." },
};

/* ---- QoS ------------------------------------------------------------------------- */

static const char *const qos_types[] = { "off", "standard", "custom", NULL };

/* The defaults are the "standard" preset (RFC 4594's classes): AF41 for
 * video, as surveillance video is usually queued; CS2 (OAM) for
 * management; AF21 (low-latency data) for alarms and events. */
#define DSCP(K, M, D, L, H) { .key = K, INT(config_qos_t, M), .def_int = D, .min = 0, .max = QOS_DSCP_MAX, \
                              .live = 1, .label = L, .help = H }
static const schema_field_t qos_fields[] = {
    { .key = "type", ENUM(config_qos_t, type, qos_types), .def_str = "off", .live = 1, .label = "QoS type",
      .help = "DSCP marking of the packets vigild sends, for switches and routers that queue by it. "
              "off: nothing marked (DSCP 0); standard: video AF41 (34), management CS2 (16), cameras "
              "AF41 (34), alarms AF21 (18); custom: the values below." },
    DSCP("video", video, 34, "Video DSCP",
         "With type custom: the zero channel's picture (web.listen's WebSocket), the RTSP "
         "and NETIP servers' video."),
    DSCP("management", management, 16, "Management DSCP",
         "With type custom: the HTTP API, the web pages and logins, the ONVIF service and its "
         "WS-Discovery, the RTSP server's requests, the NETIP server's requests and search answers, "
         "DDNS, camera searches."),
    DSCP("camera", camera, 34, "Camera DSCP",
         "With type custom: vigild's connections to cameras, RTSP and NETIP control and the ACKs of "
         "their video; a connection open when this changes is marked at once."),
    DSCP("alarm", alarm, 18, "Alarm DSCP",
         "With type custom: events, the API's event WebSocket, the alarm center's POSTs and mails "
         "(curl 8.9 or later marks those)."),
};

void config_to_qos(const vigil_config_t *c, int dscp[QOS_CLASSES])
{
    const config_qos_t *q = &c->qos;
    int custom[QOS_CLASSES] = { [QOS_VIDEO] = q->video, [QOS_MANAGEMENT] = q->management,
                                [QOS_CAMERA] = q->camera, [QOS_ALARM] = q->alarm };
    static const char *const keys[QOS_CLASSES] = { [QOS_VIDEO] = "video", [QOS_MANAGEMENT] = "management",
                                                   [QOS_CAMERA] = "camera", [QOS_ALARM] = "alarm" };
    for (int k = 0; k < QOS_CLASSES; ++k) {
        if (!strcmp(q->type, "custom")) dscp[k] = custom[k];
        else if (!strcmp(q->type, "standard")) {
            dscp[k] = 0;
            for (size_t f = 0; f < sizeof qos_fields / sizeof qos_fields[0]; ++f)
                if (!strcmp(qos_fields[f].key, keys[k])) dscp[k] = qos_fields[f].def_int;
        } else dscp[k] = 0;
    }
}

static const schema_field_t lldp_fields[] = {
    { .key = "enabled", BOOL(config_lldp_t, enabled), .def_int = 0, .live = 1, .label = "Enabled",
      .help = "Announce this recorder to the switches it is plugged into (LLDP, IEEE 802.1AB): its name, "
              "interface and address, so that the switch's neighbour table shows where it is; and list "
              "the switches and other devices that announce themselves here. Needs root (raw Ethernet "
              "frames)." },
    { .key = "interval", INT(config_lldp_t, interval), .def_int = 30, .min = 5, .max = 3600, .live = 1,
      .label = "Send every (s)",
      .help = "Seconds between announcements. Neighbours keep this recorder for 4 times as long; when "
              "LLDP is turned off they are told to forget it at once." },
    { .key = "interfaces", STR(config_lldp_t, interfaces), .def_str = "", .live = 1, .check = check_ifaces,
      .label = "Interfaces",
      .help = "Interfaces to announce on, separated by commas. Empty: every wired Ethernet interface that "
              "is up (not Wi-Fi, bridges or tunnels)." },
};

/* ---- ports of vigild's servers ---------------------------------------------------- */

int config_listen_port(const char *listen)
{
    if (!*listen) return 0;
    const char *colon = strrchr(listen, ':');
    char *end;
    long p = strtol(colon ? colon + 1 : listen, &end, 10);
    return *end || p < 1 || p > 65535 ? -1 : (int)p;
}

int config_check_ports(const vigil_config_t *c, schema_errors_t *errs)
{
    const struct { const char *path; int port; } p[] = {
        { "web.listen", config_listen_port(c->web.listen) }, { "api.listen", config_listen_port(c->api.listen) },
        { "rtsp_server.port", c->rtsp_server.port }, { "onvif_server.port", c->onvif_server.port },
        { "netip_server.port", c->netip_server.port },
    };
    int rc = 0;
    for (size_t i = 1; i < sizeof p / sizeof p[0]; ++i)
        for (size_t k = 0; k < i; ++k)
            if (p[i].port > 0 && p[i].port == p[k].port) {
                schema_error(errs, p[i].path, "port %d is %s's already", p[i].port, p[k].path);
                rc = -1;
                break;
            }
    return rc;
}

const config_p2p_t *config_p2p_find(const vigil_config_t *c, const char *name)
{
    for (int i = 0; i < c->n_p2ps; ++i)
        if (!strcmp(c->p2p[i].name, name)) return &c->p2p[i];
    return NULL;
}

int config_check_rtmp(const vigil_config_t *c, schema_errors_t *errs)
{
    int rc = 0;
    for (int i = 0; i < c->n_rtmp_push; ++i) {
        const config_rtmp_push_t *p = &c->rtmp_push[i];
        char path[48], msg[160];
        rtmp_url_t u;
        if (!strcmp(p->key, SCHEMA_REDACTED)) {
            snprintf(path, sizeof path, "rtmp_push[%d].key", i);
            schema_error(errs, path, "send the stream key (*** keeps only a stored one)");
            rc = -1;
        } else if (rtmp_url_parse(p->url, p->key, &u, msg, sizeof msg) < 0) {
            snprintf(path, sizeof path, "rtmp_push[%d].key", i);
            schema_error(errs, path, "%s", msg);
            rc = -1;
        }
        for (int k = 0; k < i; ++k)
            if (!strcmp(c->rtmp_push[k].name, p->name)) {
                snprintf(path, sizeof path, "rtmp_push[%d].name", i);
                schema_error(errs, path, "%s is rtmp_push[%d]'s already", p->name, k);
                rc = -1;
            }
    }
    return rc;
}

int config_check_p2p(const vigil_config_t *c, schema_errors_t *errs)
{
    int rc = 0;
    for (int i = 0; i < c->n_p2ps; ++i) {
        const config_p2p_t *p = &c->p2p[i];
        char path[48];
        if (!strcmp(p->network, SCHEMA_REDACTED)) {
            snprintf(path, sizeof path, "p2p[%d].network", i);
            schema_error(errs, path, "send the network's name (*** keeps only a stored one)");
            rc = -1;
        }
        for (int k = 0; k < i; ++k) {
            const config_p2p_t *q = &c->p2p[k];
            if (!strcmp(q->name, p->name)) {
                snprintf(path, sizeof path, "p2p[%d].name", i);
                schema_error(errs, path, "%s is p2p[%d]'s already", p->name, k);
                rc = -1;
            } else if (!strcmp(q->server, p->server) && q->port == p->port && !strcmp(q->network, p->network) &&
                       !strcmp(q->client_id, p->client_id)) {
                snprintf(path, sizeof path, "p2p[%d].network", i);
                schema_error(errs, path, "p2p[%d] (%s) joins this network already with the same client ID", k,
                             q->name);
                rc = -1;
            }
        }
    }
    return rc;
}

int config_check_plugins(const vigil_config_t *c, schema_errors_t *errs)
{
    int rc = 0;
    for (int i = 0; i < c->n_plugins; ++i) {
        const config_plugin_t *p = &c->plugins[i];
        char path[48];
        cJSON *o = p->settings[0] ? cJSON_Parse(p->settings) : NULL;
        if (p->settings[0] && !cJSON_IsObject(o)) {
            snprintf(path, sizeof path, "plugins[%d].settings", i);
            schema_error(errs, path, "a JSON object (*** keeps only stored ones)");
            rc = -1;
        }
        cJSON_Delete(o);
        for (int k = 0; k < i; ++k)
            if (!strcmp(c->plugins[k].id, p->id)) {
                snprintf(path, sizeof path, "plugins[%d].id", i);
                schema_error(errs, path, "%s is plugins[%d]'s already", p->id, k);
                rc = -1;
            }
    }
    return rc;
}

static config_alias_check_fn g_alias_check;

void config_set_alias_check(config_alias_check_fn fn) { g_alias_check = fn; }

int config_check_aliases(const vigil_config_t *c, const vigil_config_t *old, schema_errors_t *errs)
{
    int rc = 0;
    for (int i = 0; i < c->n_ip_aliases; ++i) {
        const config_ip_alias_t *a = &c->ip_alias[i];
        char path[48], err[128];
        snprintf(path, sizeof path, "ip_aliases[%d].address", i);
        uint32_t ip, ip2;
        if (config_cidr(a->address, &ip, NULL, err, sizeof err) < 0) continue;     /* schema_validate's */
        int dup = 0;
        for (int k = 0; k < i && !dup; ++k)
            if (config_cidr(c->ip_alias[k].address, &ip2, NULL, err, sizeof err) == 0 && ip2 == ip) {
                schema_error(errs, path, "listed already (ip_aliases[%d])", k);
                rc = dup = -1;
            }
        if (dup || !g_alias_check) continue;
        int known = 0;
        for (int k = 0; old && k < old->n_ip_aliases && !known; ++k)
            known = !strcmp(old->ip_alias[k].address, a->address) &&
                    !strcmp(old->ip_alias[k].interface, a->interface);
        err[0] = 0;
        if (!known && g_alias_check(a->interface, ip, err, sizeof err) < 0) {
            schema_error(errs, path, "%s", err[0] ? err : "the system has this address already");
            rc = -1;
        }
    }
    return rc;
}

int config_check_cameras(const vigil_config_t *c, schema_errors_t *errs)
{
    int rc = 0;
    for (int i = 0; i < c->n_cameras && i < CHANNEL_MAX; ++i) {
        const config_camera_t *cam = &c->cameras[i];
        if (!cam->addr.protocol[0] || !cam->enabled || cam_is(&cam->addr, "capture") || cam->addr.host[0]) continue;
        char path[48];
        snprintf(path, sizeof path, "cameras[%d].host", i);
        schema_error(errs, path, "a %s camera needs its host", cam->addr.protocol);
        rc = -1;
    }
    /* A chosen mode (Operation > Mode) owns the channels' kinds: its
     * analog inputs first, in order, the IP cameras after them. */
    if (c->mode.ip < 0) return rc;
    int analog = c->mode.analog, total = analog + c->mode.ip;
    for (int i = 0; i < c->n_cameras && i < CHANNEL_MAX; ++i) {
        const cam_addr_t *a = &c->cameras[i].addr;
        char path[48];
        snprintf(path, sizeof path, "cameras[%d].protocol", i);
        if (i < analog && (!cam_is(a, "capture") || a->channel != i)) {
            schema_error(errs, path, "CAM%d is analog input %d in this mode (Operation > Mode)", i + 1, i + 1);
            rc = -1;
        } else if (i >= analog && cam_is(a, "capture")) {
            schema_error(errs, path, "the mode's analog inputs are CAM1..CAM%d (Operation > Mode)", analog);
            rc = -1;
        } else if (i >= total && a->protocol[0]) {
            schema_error(errs, path, "the mode has %d channels (Operation > Mode)", total);
            rc = -1;
        }
    }
    return rc;
}

int config_check_targets(const vigil_config_t *c, schema_errors_t *errs)
{
    int rc = 0;
    for (int i = 0; i < c->n_rec_targets; ++i) {
        const config_rec_target_t *t = &c->rec_target[i];
        char path[48];
        snprintf(path, sizeof path, "record_targets[%d]", i);
        if (!t->id[0] || (!t->disk[0] && !t->path[0])) {
            schema_error(errs, path, !t->id[0] ? "an id" : "a disk or a path");
            rc = -1;
        }
        for (int k = 0; k < i; ++k)
            if (!strcmp(c->rec_target[k].id, t->id)) {
                schema_error(errs, path, "id %s is record_targets[%d]'s already", t->id, k);
                rc = -1;
            }
    }
    for (int i = 0; i < c->n_rec_groups; ++i)
        for (int k = 0; k < i; ++k)
            if (!strcmp(c->rec_group[k].name, c->rec_group[i].name)) {
                char path[48];
                snprintf(path, sizeof path, "record_groups[%d]", i);
                schema_error(errs, path, "group %s is listed already", c->rec_group[i].name);
                rc = -1;
            }
    return rc;
}

uint64_t config_channels_bits(const char *cameras)
{
    if (!strcmp(cameras, "all")) return (1ull << CHANNEL_MAX) - 1;
    uint64_t m = 0;
    for (const char *p = cameras; *p;) {
        char *end;
        long n = strtol(p, &end, 10);
        if (end == p) {
            ++p;
            continue;
        }
        if (n >= 1 && n <= CHANNEL_MAX) m |= 1ull << (n - 1);
        p = end;
    }
    return m;
}

int config_check_hooks(const vigil_config_t *c, schema_errors_t *errs)
{
    int rc = 0;
    char path[48];
    for (int i = 0; i < c->n_hooks; ++i) {
        const config_hook_t *h = &c->hooks[i];
        snprintf(path, sizeof path, "hooks[%d].name", i);
        if (!strcmp(h->name, "all")) {
            schema_error(errs, path, "all names every hook in a rule: another name");
            rc = -1;
        }
        for (int k = 0; k < i; ++k)
            if (!strcmp(c->hooks[k].name, h->name)) {
                schema_error(errs, path, "%s is hooks[%d]'s already", h->name, k);
                rc = -1;
            }
        if (strcmp(h->auth, "none") && !h->token[0]) {
            snprintf(path, sizeof path, "hooks[%d].token", i);
            schema_error(errs, path, "%s needs a %s", h->auth, strcmp(h->auth, "basic") ? "token" : "password");
            rc = -1;
        }
    }
    for (int i = 0; i < c->n_alarm_rules; ++i) {
        const char *n = c->alarm_rule[i].hook;
        if (!n[0] || !strcmp(n, "all")) continue;
        int k = 0;
        while (k < c->n_hooks && strcmp(c->hooks[k].name, n)) ++k;
        if (k == c->n_hooks) {
            snprintf(path, sizeof path, "alarm_rules[%d].hook", i);
            schema_error(errs, path, "no webhook named %s (hooks)", n);
            rc = -1;
        }
    }
    return rc;
}

int config_check_views(const vigil_config_t *c, schema_errors_t *errs)
{
    int rc = 0;
    for (int i = 0; i < c->n_views; ++i) {
        char path[48];
        snprintf(path, sizeof path, "views[%d].name", i);
        for (int k = 0; k < i; ++k)
            if (!strcmp(c->views[k].name, c->views[i].name)) {
                schema_error(errs, path, "another view has this name");
                rc = -1;
            }
        for (int k = 0; live_layouts[k]; ++k)
            if (!strcmp(live_layouts[k], c->views[i].name)) {
                schema_error(errs, path, "another view has this name");
                rc = -1;
            }
    }
    return rc;
}

int config_check_quotas(const vigil_config_t *c, schema_errors_t *errs)
{
    int rc = 0;
    uint64_t seen = 0;
    for (int i = 0; i < c->n_quotas; ++i) {
        const config_quota_t *q = &c->quota[i];
        char path[48];
        if (!q->name[0]) {
            snprintf(path, sizeof path, "quota[%d].name", i);
            schema_error(errs, path, "a name");
            rc = -1;
        }
        for (int k = 0; k < i; ++k)
            if (!strcmp(c->quota[k].name, q->name)) {
                snprintf(path, sizeof path, "quota[%d].name", i);
                schema_error(errs, path, "%s is quota[%d]'s already", q->name, k);
                rc = -1;
            }
        uint64_t m = config_channels_bits(q->cameras), twice = m & seen;
        if (twice) {
            int ch = 1;
            while (!(twice >> (ch - 1) & 1)) ++ch;
            int k = 0;
            while (k < i && !(config_channels_bits(c->quota[k].cameras) >> (ch - 1) & 1)) ++k;
            snprintf(path, sizeof path, "quota[%d].cameras", i);
            schema_error(errs, path, "channel %d is in quota %s already", ch, c->quota[k].name);
            rc = -1;
        }
        seen |= m;
    }
    return rc;
}

const config_nas_t *config_nas_find(const vigil_config_t *c, const char *name)
{
    for (int i = 0; i < c->n_nas; ++i)
        if (!strcmp(c->nas[i].name, name)) return &c->nas[i];
    return NULL;
}

int config_check_nas(const vigil_config_t *c, schema_errors_t *errs)
{
    int rc = 0;
    for (int i = 0; i < c->n_nas; ++i) {
        const config_nas_t *n = &c->nas[i];
        char path[48];
        int ftp = !strcmp(n->type, "ftp");
        const char *what = !n->server[0] ? "server" : !ftp && !n->share[0] ? "share" : NULL;
        if (what) {
            snprintf(path, sizeof path, "nas[%d].%s", i, what);
            schema_error(errs, path, "needed");
            rc = -1;
        } else if (!strcmp(n->type, "smb") && !n->guest && !n->user[0]) {
            snprintf(path, sizeof path, "nas[%d].user", i);
            schema_error(errs, path, "a user, or guest");
            rc = -1;
        } else if (ftp && !n->anonymous && !n->user[0]) {
            snprintf(path, sizeof path, "nas[%d].user", i);
            schema_error(errs, path, "a user, or anonymous");
            rc = -1;
        }
        for (int k = 0; k < i; ++k)
            if (!strcmp(c->nas[k].name, n->name)) {
                snprintf(path, sizeof path, "nas[%d].name", i);
                schema_error(errs, path, "%s is nas[%d]'s already", n->name, k);
                rc = -1;
            }
    }
    return rc;
}

#define N(a) (int)(sizeof(a) / sizeof((a)[0]))

/* The neural networks' files (models.h; docs/detection.md, "Models"). */
static int check_models_path(const char *v, char *msg, size_t cap) { return check_abs_path(v, msg, cap, 1); }

static int check_models_set(const char *v, char *msg, size_t cap)
{
    for (const char *c = v; *c; ++c)
        if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == '-' ||
              *c == '_' || *c == '.') || (c == v && *c == '.')) {
            snprintf(msg, cap, "a model set's name: letters, digits, '-', '_', '.'");
            return -1;
        }
    return 0;
}

static const schema_field_t models_fields[] = {
    { .key = "path", STR(config_models_t, path), .def_str = "", .live = 1, .check = check_models_path,
      .label = "Models directory",
      .help = "Where the neural networks' files are looked for first and where the ones downloaded go: a "
              "directory of your own, such as a mounted NFS share. Empty: vigil-models on the recording disk. "
              "Either way the firmware's own (/usr/share/vigil/models) come last." },
    { .key = "plates", STR(config_models_t, plates), .def_str = "", .live = 1, .check = check_models_set,
      .label = "Plate model set",
      .help = "The licence-plate model set the recorder's detection reads plates with (its manifest's name, "
              "e.g. lpr-world-v2), from OpenIPC/nvtnpu-models (Events > Recorder events, Plate models). Empty: "
              "none chosen." },
};

static const schema_section_t sections[] = {
    { .key = "mode", .off = offsetof(vigil_config_t, mode), .fields = mode_fields, .n_fields = N(mode_fields),
      .label = "Mode",
      .help = "The recorder's channel mode (Operation > Mode): analog inputs and IP cameras. Changed through "
              "/api/v1/system/mode, which moves the cameras' channels, sets the memory split and reboots." },
    { .key = "cameras", .is_array = 1, .off = offsetof(vigil_config_t, cameras),
      .count_off = offsetof(vigil_config_t, n_cameras), .item_size = sizeof(config_camera_t),
      .max_items = CHANNEL_MAX, .fields = camera_fields, .n_fields = N(camera_fields),
      .label = "Cameras", .help = "In tile order: the first is CAM1." },
    { .key = "record", .off = offsetof(vigil_config_t, record), .fields = record_fields,
      .n_fields = N(record_fields), .label = "Recording" },
    { .key = "record_targets", .is_array = 1, .off = offsetof(vigil_config_t, rec_target),
      .count_off = offsetof(vigil_config_t, n_rec_targets), .item_size = sizeof(config_rec_target_t),
      .max_items = CONFIG_REC_TARGETS, .fields = rec_target_fields, .n_fields = N(rec_target_fields),
      .label = "Recording targets",
      .help = "The disks and shares recorded onto (the Disk Manager's Record and Read only), each with a "
              "pool of its own in its directory (dir, rec). None: record.path, if set, is the one target "
              "(named main)." },
    { .key = "record_groups", .is_array = 1, .off = offsetof(vigil_config_t, rec_group),
      .count_off = offsetof(vigil_config_t, n_rec_groups), .item_size = sizeof(config_rec_group_t),
      .max_items = CONFIG_REC_GROUPS, .fields = rec_group_fields, .n_fields = N(rec_group_fields),
      .label = "Disk groups",
      .help = "Which channels' main streams, sub-streams and snapshots go onto which targets: a group is "
              "one ring over its targets. None: everything onto every target." },
    { .key = "snapshot", .off = offsetof(vigil_config_t, snapshot), .fields = snapshot_fields,
      .n_fields = N(snapshot_fields), .label = "Snapshots",
      .help = "Still pictures of the cameras: taken from the live view, the API, and on camera events." },
#define ARRAY(K, M, T, F, L, H) \
    { .key = K, .is_array = 1, .off = offsetof(vigil_config_t, M), \
      .count_off = offsetof(vigil_config_t, n_##M##s), .item_size = sizeof(T), \
      .max_items = CHANNEL_MAX, .fields = F, .n_fields = N(F), .label = L, .help = H }
#define OBJECT(K, M, F, L) { .key = K, .off = offsetof(vigil_config_t, M), .fields = F, \
                             .n_fields = N(F), .label = L }
    { .key = "schedule", .is_array = 1, .off = offsetof(vigil_config_t, schedule),
      .count_off = offsetof(vigil_config_t, n_schedules), .item_size = sizeof(config_sched_t),
      .max_items = CONFIG_SCHED_MAX, .fields = sched_fields, .n_fields = N(sched_fields),
      .label = "Recording schedule",
      .help = "Two weeks per channel, Record and Snapshot, each a row per kind of event: an entry is one "
              "row, each day 48 letters, one per half hour from 00:00, the row's letter (C continuous, "
              "M motion, A alarm, I AI, P POS) where it is on, - where not. A half hour records (takes "
              "pictures) when its continuous row is on, or an event row is on and that event goes on. "
              "A channel without a Record week records all the time; without a Snapshot week it takes "
              "no pictures by the schedule." },
    { .key = "views", .is_array = 1, .off = offsetof(vigil_config_t, views),
      .count_off = offsetof(vigil_config_t, n_views), .item_size = sizeof(config_view_t),
      .max_items = CONFIG_VIEWS, .fields = view_fields, .n_fields = N(view_fields), .label = "Views",
      .help = "Split views of your own, in the live view's Split menu after the ready ones (Display > Views)." },
    ARRAY("quota", quota, config_quota_t, quota_fields, "Disk quota",
          "Limits on what channels keep, each shared by its channels; a channel in none is limited only by "
          "the disk. An entry of an older file, {camera: N, ...}, is read as a quota of that channel alone, "
          "named CAMN."),
    { .key = "nas", .is_array = 1, .off = offsetof(vigil_config_t, nas), .count_off = offsetof(vigil_config_t, n_nas),
      .item_size = sizeof(config_nas_t), .max_items = CONFIG_NAS_MAX, .fields = nas_fields, .n_fields = N(nas_fields),
      .label = "Network storage",
      .help = "SMB and NFS shares, each mounted at /mnt/nas/<name> and mounted again when it drops; FTP "
              "servers that snapshots and recordings are uploaded to, by channel and event." },
    OBJECT("ddns", ddns, ddns_fields, "Dynamic DNS"),
    OBJECT("upnp", upnp, upnp_fields, "UPnP"),
    OBJECT("smtp", smtp, smtp_fields, "Mail (SMTP)"),
    OBJECT("telegram", telegram, telegram_fields, "Telegram"),
    { .key = "hooks", .is_array = 1, .off = offsetof(vigil_config_t, hooks),
      .count_off = offsetof(vigil_config_t, n_hooks), .item_size = sizeof(config_hook_t),
      .max_items = CONFIG_HOOKS, .fields = hook_fields, .n_fields = N(hook_fields), .label = "Webhooks",
      .help = "HTTP requests the alarm rules send (alarm_rules[].hook): Home Assistant, Node-RED, n8n, a "
              "server of your own. Each alarm's start (and end, with on_stop) to its URL, with the alarm in "
              "the URL and the body as the templates say." },
    OBJECT("samples", samples, samples_fields, "Training samples"),
    OBJECT("alarm", alarm, alarm_fields, "Alarm center"),
    { .key = "alarm_rules", .is_array = 1, .off = offsetof(vigil_config_t, alarm_rule),
      .count_off = offsetof(vigil_config_t, n_alarm_rules), .item_size = sizeof(config_alarm_rule_t),
      .max_items = ALARM_RULES_MAX, .fields = alarm_rule_fields, .n_fields = N(alarm_rule_fields), .sparse = 1,
      .label = "Alarm rules",
      .help = "What happens when an alarm goes off: when it is armed (a week of half hours, A armed) and its "
              "actions. An alarm without a rule is shown on its tile and listed, nothing more. Every camera's "
              "rule (camera 0) applies to a camera without one of its own. The file keeps of each rule only "
              "what differs from the defaults below." },
    { .key = "alarm_actions", .off = offsetof(vigil_config_t, alarm_actions), .fields = alarm_actions_fields,
      .n_fields = N(alarm_actions_fields), .label = "Alarm actions",
      .help = "The settings the rules' actions share." },
    OBJECT("time", time, time_fields, "Time"),
    { .key = "reboot", .off = offsetof(vigil_config_t, reboot), .fields = reboot_fields,
      .n_fields = N(reboot_fields), .label = "Scheduled reboot",
      .help = "A reboot by the clock, as a maintenance routine (docs/management.md, Maintenance)." },
    { .key = "watchdog", .off = offsetof(vigil_config_t, watchdog), .fields = watchdog_fields,
      .n_fields = N(watchdog_fields), .label = "Watchdog",
      .help = "The board's hardware watchdog, fed while vigild is healthy (docs/management.md, Maintenance)." },
    OBJECT("ui", ui, ui_fields, "On-screen UI"),
    { .key = "display", .off = offsetof(vigil_config_t, display), .fields = display_fields,
      .n_fields = N(display_fields), .label = "Display",
      .help = "The HDMI/VGA output, and the clock, names and icons over the live view." },
    { .key = "live", .off = offsetof(vigil_config_t, live), .fields = live_fields, .n_fields = N(live_fields),
      .label = "Live view",
      .help = "What the live view shows, saved by the on-screen UI a few seconds after the user changes "
              "it (and when vigild stops), so that a restart comes back to it. Through the API it applies "
              "at once." },
    { .key = "ai_feed", .off = offsetof(vigil_config_t, ai_feed), .fields = ai_feed_fields, .n_fields = N(ai_feed_fields),
      .label = "AI Events",
      .help = "What the live view's AI Events bar shows, on the screen and in the web interface. Recording, the alarms "
              "and Event search have every event all the same." },
    { .key = "api", .off = offsetof(vigil_config_t, api), .fields = api_fields,
      .n_fields = N(api_fields), .label = "HTTP API" },
    OBJECT("web", web, web_fields, "Web interface"),
    { .key = "zero_channel", .off = offsetof(vigil_config_t, zero_channel), .fields = zero_fields,
      .n_fields = N(zero_fields), .label = "Zero channel stream",
      .help = "The screen as a video stream (docs/web.md, Zero channel; docs/rtsp.md, ch0)." },
    { .key = "netip_server", .off = offsetof(vigil_config_t, netip_server), .fields = netip_server_fields,
      .n_fields = N(netip_server_fields), .label = "NETIP server",
      .help = "The cameras over Xiongmai's NETIP (DVRIP), for XM's clients (docs/api.md, NETIP server)." },
    { .key = "discovery", .off = offsetof(vigil_config_t, discovery), .fields = discovery_fields,
      .n_fields = N(discovery_fields), .label = "Camera search" },
    OBJECT("onvif_server", onvif_server, onvif_server_fields, "ONVIF server"),
    { .key = "network", .off = offsetof(vigil_config_t, network), .fields = network_fields,
      .n_fields = N(network_fields), .label = "Network",
      .help = "The interfaces themselves are set in /etc/network/interfaces.d (Network -> Ethernet, "
              "Wi-Fi); these are vigild's own additions." },
    { .key = "ip_aliases", .is_array = 1, .off = offsetof(vigil_config_t, ip_alias),
      .count_off = offsetof(vigil_config_t, n_ip_aliases), .item_size = sizeof(config_ip_alias_t),
      .max_items = IP_ALIASES_MAX, .fields = ip_alias_fields, .n_fields = N(ip_alias_fields),
      .label = "IP aliases",
      .help = "More IPv4 addresses for an interface, beside its own (static or DHCP): vigild adds them "
              "with ip addr, labelled <interface>:vg, and puts them back when the interface loses them "
              "(a restart, a DHCP renewal)." },
    { .key = "qos", .off = offsetof(vigil_config_t, qos), .fields = qos_fields, .n_fields = N(qos_fields),
      .label = "QoS", .help = "DSCP marking of vigild's packets, so that the network can prioritise them." },
    OBJECT("lldp", lldp, lldp_fields, "LLDP"),
    OBJECT("rtsp_server", rtsp_server, rtsp_server_fields, "RTSP server"),
    { .key = "p2p", .is_array = 1, .off = offsetof(vigil_config_t, p2p), .count_off = offsetof(vigil_config_t, n_p2ps),
      .item_size = sizeof(config_p2p_t), .max_items = CONFIG_P2P_MAX, .fields = p2p_fields, .n_fields = N(p2p_fields),
      .label = "P2P",
      .help = "Camex networks this recorder joins (docs/p2p.md): a camex client each, started again when it ends. "
              "Needs camex on the image." },
    { .key = "plugins", .is_array = 1, .off = offsetof(vigil_config_t, plugins),
      .count_off = offsetof(vigil_config_t, n_plugins), .item_size = sizeof(config_plugin_t),
      .max_items = CONFIG_PLUGINS, .fields = plugin_fields, .n_fields = N(plugin_fields), .label = "Plugins",
      .help = "The plugins set up (docs/plugins.md): programs of their own, each run by vigild. Who may "
              "come in through one is among the groups' rights (Account > Groups)." },
    { .key = "rtmp_push", .is_array = 1, .off = offsetof(vigil_config_t, rtmp_push),
      .count_off = offsetof(vigil_config_t, n_rtmp_push), .item_size = sizeof(config_rtmp_push_t),
      .max_items = CONFIG_RTMP_MAX, .fields = rtmp_push_fields, .n_fields = N(rtmp_push_fields),
      .label = "RTMP push",
      .help = "The cameras' streams pushed to RTMP servers (docs/rtmp.md): YouTube, Twitch, Facebook, a media "
              "server; connected again when the connection is lost." },
    { .key = "models", .off = offsetof(vigil_config_t, models), .fields = models_fields,
      .n_fields = N(models_fields), .label = "Models",
      .help = "The neural networks' files: where they are, and which licence-plate set is used." },
};

const schema_t config_schema = {
    .version = CONFIG_VERSION,
    .sections = sections,
    .n_sections = N(sections),
    .channels = CHANNEL_MAX,
};
