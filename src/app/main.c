/* SPDX-License-Identifier: GPL-3.0-or-later */
/* main.c — vigild: open DVR/NVR recorder.
 *
 *   config_init (-f FILE) + command-line overrides
 *   -> -w OUT: write that configuration to OUT and exit
 *   -> hal_init (media system + HDMI on platforms that have it, at
 *      display.output)
 *   -> ai_img_start (the pictures of the cameras' AI detections, kept in
 *      the images share of the recording disk: its writer thread)
 *   -> channels_start (one thread per camera: source -> decode + record)
 *   -> mgmt_start (the management pages' jobs and timers: network
 *      rollback, NTP, DDNS, network storage, alarm center, mail)
 *   -> snapshot_start (still pictures: on camera events, for the screen)
 *   -> ptz_start (the cameras' PTZ: a worker per channel once used),
 *      talk_apply (talking to the cameras: a worker per session)
 *   -> det_apply (the cameras' detection settings, detect.h: read and
 *      written only when asked), cs_apply (the cameras' own image,
 *      encoding and OSD settings, camset.h: the same; a new encoding
 *      makes its channel connect again)
 *   -> alarm_start (the alarm rules' worker, alarm.h: camera events and
 *      the recorder's own alarms to their actions)
 *   -> api_start (HTTP/WebSocket API on its own threads, if configured),
 *      web_start (the zero channel), onvif_start (the ONVIF server and
 *      WS-Discovery, while onvif_server.enabled), netip_server_start (the
 *      cameras for XM's clients, netip_srv.h), rtsp_server_start (the
 *      cameras' streams to other clients, its own thread)
 *   -> frontend_run (LVGL quad view, or status lines when headless); on
 *      this thread, a configuration the API saved is applied
 *      (channels_apply)
 *   -> SIGINT/SIGTERM: api_stop, alarm_stop (the buzzer off),
 *      ptz_shutdown (every move stopped), talk_shutdown (every talk
 *      ended), det_shutdown, cm_shutdown, cs_shutdown,
 *      channels_stop, hal_shutdown.
 */
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>

#include "activity.h"
#include "ai_img.h"
#include "samples_relay.h"
#include "alarm.h"
#include "models.h"
#include "recdet.h"
#include "loiter.h"
#include "rec_thumb.h"
#include "lost_job.h"
#include "lost_src.h"
#include "api.h"
#ifdef VIGIL_JPEG_DEC
#include "jpeg_dec.h"
#endif
#include "audio_out.h"
#include "buzzer.h"
#include "cam_tools.h"
#ifdef VIGIL_HAVE_USERS
#include "backup.h"
#endif
#include "cJSON.h"
#include "mem_budget.h"
#include "nvr_budget.h"
#include "playback.h"
#include "netip_srv.h"
#include "cam_events.h"
#include "channel.h"
#include "config.h"
#include "hw_jpeg.h"
#include "status_json.h"
#include "config_mode.h"
#include "events.h"
#include "discovery.h"
#include "disp_api.h"
#include "frontend.h"
#include "analog.h"
#include "hal.h"
#include "hal_display.h"
#include "hal_analog.h"
#include "hal_audio.h"
#include "health.h"
#include "log.h"
#include "logs.h"
#include "mgmt.h"
#include "mgmt_plugin.h"
#include "nas_up.h"
#include "net.h"
#include "source.h"
#include "onvif.h"
#include "rec_store.h"
#include "sys_stat.h"
#include "bak_rec.h"
#include "mgmt_backup.h"
#include "ptz.h"
#include "talk.h"
#include "talk_local.h"
#include "cam_maint.h"
#include "camset.h"
#include "clock_sync.h"
#include "detect.h"
#include "cam_io.h"
#include "onvif_events.h"
#include "rtmp_push.h"
#include "rtsp_server.h"
#include "secret.h"
#include "sys.h"
#include "sys_disk.h"
#include "tile_motion.h"
#include "snapshot.h"
#include "telegram.h"
#include "hooks.h"
#include "web.h"
#include "wdog.h"
#include "hal_zero.h"
#include "stream_tap.h"
#include "zero_stream.h"
#include "vg_thread.h"

static volatile sig_atomic_t g_stop;

/* The API's snapshots (api.h) are snapshot.h's. */
static int api_snap_take(int ch, const char *source, unsigned char **jpeg, size_t *len, char *used, size_t ucap,
                         int *status, char *err, size_t cap)
{
    int src = snapshot_src(source);
    return snapshot_take(ch, src < 0 ? SNAPSHOT_AUTO : (snapshot_src_t)src, jpeg, len, used, ucap, status, err, cap);
}

static int api_snap_save(int ch, const char *source, char *name, size_t ncap, char *used, size_t ucap, int *status,
                         char *err, size_t cap)
{
    int src = snapshot_src(source);
    return snapshot_save(ch, src < 0 ? SNAPSHOT_AUTO : (snapshot_src_t)src, "manual", name, ncap, used, ucap, status,
                         err, cap);
}

static int api_snap_take_sized(int ch, const char *source, unsigned w, unsigned h, int quality, unsigned char **jpeg,
                               size_t *len, unsigned *ow, unsigned *oh, char *used, size_t ucap, int *status,
                               char *err, size_t cap)
{
    int src = snapshot_src(source);
    snapshot_size_t sz = { w, h, quality, 1 };      /* asked: only called with a parameter given */
    return snapshot_take_sized(ch, src < 0 ? SNAPSHOT_AUTO : (snapshot_src_t)src, &sz, jpeg, len, ow, oh, used, ucap,
                               status, err, cap);
}

static const api_snapshot_ops_t g_snap_ops = { api_snap_take, api_snap_save, api_snap_take_sized };

static void on_signal(int s) { (void)s; g_stop = 1; }

/* ---- -s: everything written to stdout/stderr goes to syslog ---------------
 * Not only vg_log: the platforms and the vendor SDK libraries print to
 * stderr themselves, so the descriptors are redirected into a pipe and a
 * thread turns its lines into syslog messages (tag "vigil"). The init
 * script runs vigild with -s and its stdio on /dev/null, as majestic. */

static int       g_log_fd = -1;
static int       g_saved_out = -1, g_saved_err = -1;     /* the original stdio */
static pthread_t g_log_thread;

static void *log_reader(void *arg)
{
    vg_thread_name("log-reader");
    (void)arg;
    char buf[1024];
    size_t have = 0;
    for (;;) {
        if (have == sizeof buf - 1) {                       /* overlong line */
            buf[have] = 0;
            syslog(LOG_INFO, "%s", buf);
            have = 0;
        }
        ssize_t n = read(g_log_fd, buf + have, sizeof buf - 1 - have);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;                                  /* EOF: every writer is gone */
        have += (size_t)n;
        size_t start = 0;
        for (size_t i = 0; i < have; ++i) {
            if (buf[i] != '\n') continue;
            buf[i] = 0;
            const char *line = buf + start;
            if (!strncmp(line, "vigil: ", 7)) line += 7;     /* the tag says so */
            if (*line) syslog(LOG_INFO, "%s", line);
            start = i + 1;
        }
        memmove(buf, buf + start, have - start);
        have -= start;
    }
    if (have) {
        buf[have] = 0;
        syslog(LOG_INFO, "%s", buf);
    }
    return NULL;
}

/* Put the original stdout/stderr back. This is also what ends the reader:
 * the pipe's last write ends were descriptors 1 and 2. */
static void restore_fd(int *saved, int fd)
{
    if (*saved < 0) return;
    int rc;
    while ((rc = dup2(*saved, fd)) < 0 && errno == EINTR)
        ;
    if (rc < 0) close(fd);              /* at least release the pipe's write end */
    close(*saved);
    *saved = -1;
}

static void restore_stdio(void)
{
    fflush(stdout);
    fflush(stderr);
    restore_fd(&g_saved_out, STDOUT_FILENO);
    restore_fd(&g_saved_err, STDERR_FILENO);
}

static int log_to_syslog_start(void)
{
    int p[2];
    g_saved_out = dup(STDOUT_FILENO);
    g_saved_err = dup(STDERR_FILENO);
    if (g_saved_out < 0 || g_saved_err < 0 || pipe(p) < 0) {
        if (g_saved_out >= 0) close(g_saved_out);
        if (g_saved_err >= 0) close(g_saved_err);
        g_saved_out = g_saved_err = -1;
        return -1;
    }
    fflush(stdout);
    fflush(stderr);
    if (dup2(p[1], STDOUT_FILENO) < 0 || dup2(p[1], STDERR_FILENO) < 0) {
        close(p[0]);
        close(p[1]);
        restore_stdio();
        return -1;
    }
    close(p[1]);
    g_log_fd = p[0];
    if (pthread_create(&g_log_thread, NULL, log_reader, NULL) != 0) {
        restore_stdio();                /* before anyone writes into a pipe nobody reads */
        close(g_log_fd);
        g_log_fd = -1;
        return -1;
    }
    openlog("vigil", LOG_PID, LOG_DAEMON);
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IOLBF, 0);
    return 0;
}

/* Flush what is left and wait for the reader to log it. */
static void log_to_syslog_stop(void)
{
    if (g_log_fd < 0) return;
    restore_stdio();
    pthread_join(g_log_thread, NULL);
    close(g_log_fd);
    g_log_fd = -1;
    closelog();
}

static void usage(const char *argv0)
{
    printf("usage: %s [-f FILE] [-c URL]... [-o DIR|none] [-S SECS] [-K N] [-t SECS] [-a CH[:WAV]] [-A WAV] [-s] [-w OUT]\n"
           "  -f FILE  configuration (default %s; missing = defaults);\n"
           "           YAML, or JSON when the name ends in .json\n"
           "  -c URL   camera source, in tile order (up to %d); replaces the file's cameras:\n"
           "             rtsp://[user:pass@]host[:554]/path\n"
           "             netip://[user:pass@]host[:34567]/[?ch=N&stream=main|extra]\n"
           "             capture:N   (local video input N, DVR boards)\n"
           "  -o DIR   record the streams here as received (none = off)\n"
           "  -S SECS  segment length (default 60)\n"
           "  -K N     segments kept per camera (default 3; 0 = keep all)\n"
           "  -t SECS  exit after SECS seconds (default: run until SIGINT)\n"
           "  -a CH[:WAV]  play camera CH's sound (1-based) from the start; with WAV,\n"
           "           into that file (48 kHz 16-bit stereo) instead of the HDMI output\n"
           "  -A WAV   talking to a camera from the recorder (the screen's Talk) takes\n"
           "           this file (16-bit PCM, looped) instead of the board's audio input\n"
           "  -s       log to syslog (tag vigil) instead of stderr\n"
           "  -w OUT   write the configuration (the file with the options applied) to\n"
           "           OUT and exit: YAML, or JSON when OUT ends in .json; - = stdout,\n"
           "           with every setting explained in a comment\n"
           "Options override the file for this run; the API saves what is in force.\n",
           argv0, CONFIG_DEFAULT_PATH, CHANNEL_MAX);
}

/* -S / -K: out of range is brought into range, as the segment writer
 * always did with -K, rather than refusing to start an NVR over it. */
static int int_option(const char *opt, const char *v, const char *section, const char *key)
{
    const schema_field_t *f = schema_field(schema_section(&config_schema, section), key);
    int n = atoi(v);
    int c = n < f->min ? f->min : n > f->max ? f->max : n;
    if (c != n) vg_log("%s %s: out of range %d..%d, using %d", opt, v, f->min, f->max, c);
    return c;
}

/* -w: the configuration in force, as a file (converting one from JSON to
 * YAML), or with every setting explained on stdout. Not over a file that failed to
 * load: that would write the defaults in its place. */
static int write_config(const char *out, const char *in, int loaded, const vigil_config_t *c)
{
    if (loaded < 0) {
        vg_log("%s is invalid; not writing %s", in, out);
        return 1;
    }
    if (!strcmp(out, "-")) {
        /* The caller's stdout, also under -s: the descriptor 1 then leads
         * to syslog, and the text holds the cameras' passwords. */
        int fd = g_saved_out >= 0 ? g_saved_out : STDOUT_FILENO;
        char err[200];
        if (config_check_text(c, CONFIG_YAML, err, sizeof err) < 0) {
            vg_log("%s", err);
            return 1;
        }
        char *text = config_file_text(c, CONFIG_YAML);
        int ok = text != NULL;
        fflush(stdout);
        for (size_t len = ok ? strlen(text) : 0, done = 0; ok && done < len;) {
            ssize_t n = write(fd, text + done, len - done);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) ok = 0;
            else done += (size_t)n;
        }
        free(text);
        if (!ok) vg_log("cannot write the configuration to stdout");
        return ok ? 0 : 1;
    }
    char err[700];
    int rc = config_save_file(out, c, err, sizeof err);
    if (rc != 0) {
        /* rc > 0: in place, but its directory was not synced; a caller
         * that removes the original next must not take it as done. */
        vg_log("%s", err);
        return 1;
    }
    vg_log("%s written", out);
    return 0;
}

/* ---- applying a new configuration (main thread) ------------------------------------ */

static unsigned g_applied_gen;
static char     g_api_listen[64];
static char     g_web_listen[64];
static char     g_output[16];           /* display.output last applied */

/* display.video_aspect, as the channels take it */
static vg_aspect_t video_aspect(const char *v)
{
    return !strcmp(v, "stretch") ? VG_ASPECT_STRETCH : !strcmp(v, "fill") ? VG_ASPECT_FILL : VG_ASPECT_FIT;
}

/* display.output, when it changed in the file (the API, the UI's Keep):
 * the output follows. The UI tries a mode before it saves it (its "keep
 * this resolution?"), so a mode the output already runs at is left as
 * it is. */
static void apply_output(const char *output)
{
    if (!strcmp(output, g_output)) return;
    snprintf(g_output, sizeof g_output, "%s", output);
    vg_mode_t m, cur;
    if (config_output_mode(output, &m.w, &m.h, &m.hz) < 0) return;
    if (!m.w && hal_display_preferred(&m) < 0) m = (vg_mode_t){ SCREEN_W, SCREEN_H, 60 };   /* auto */
    hal_display_mode(&cur);                         /* 0x0: none, or down after a failed switch */
    if (!hal_caps()->display || (cur.w == m.w && cur.h == m.h && cur.hz == m.hz)) return;
    int rc = hal_display_set_mode(&m);
    if (rc < 0) vg_log("display.output %s: not on this board, or it failed", output);
    else if (rc > 0) vg_log("display.output %s: when the board starts again", output);
    else vg_log("display: %s (%ux%u@%u)", output, m.w, m.h, m.hz);
}

/* display.tv_standard as the HAL has it: HAL_TV_OFF for "off" or anything else */
static int tv_standard_of(const char *s)
{
    return !strcmp(s, "pal") ? HAL_TV_PAL : !strcmp(s, "ntsc") ? HAL_TV_NTSC : HAL_TV_OFF;
}

/* display.margin_*, picture, tv_standard, tv_margin, hdmi_volume and hdmi_mute, each when it
 * changed (the Display page previews them through the same calls before
 * it saves). `force`: all of them (start-up). */
static void apply_output_adj(const config_display_t *d, int force)
{
    static config_display_t last;
    const hal_caps_t *caps = hal_caps();
    vg_margins_t m = { (unsigned)d->margin_top, (unsigned)d->margin_bottom, (unsigned)d->margin_left,
                       (unsigned)d->margin_right };
    if (force || d->margin_top != last.margin_top || d->margin_bottom != last.margin_bottom ||
        d->margin_left != last.margin_left || d->margin_right != last.margin_right) {
        if (hal_display_set_margins(&m) == 0)
            vg_log("display: margins top %u%% bottom %u%% left %u%% right %u%%", m.top, m.bottom, m.left, m.right);
        else if (caps->margins || !overscan_none(&m))
            vg_log("display.margin_*: not on this board, or it failed");
    }
    if (force || strcmp(d->picture, last.picture)) {
        vg_picture_t p;
        picture_preset(d->picture, &p);
        if (hal_display_set_picture(&p) == 0) vg_log("display: picture %s", d->picture);
        else if (caps->picture || strcmp(d->picture, "standard"))
            vg_log("display.picture %s: not on this board, or it failed", d->picture);
    }
    if (caps->tv_out && (force || strcmp(d->tv_standard, last.tv_standard) || d->tv_margin != last.tv_margin)) {
        int std = tv_standard_of(d->tv_standard);
        unsigned mg = d->tv_margin < 0 ? 0u : d->tv_margin > OVERSCAN_MAX_PCT ? OVERSCAN_MAX_PCT : (unsigned)d->tv_margin;
        if (hal_display_set_tv(std, mg) == 0)
            vg_log("display: TV out %s, margin %u%%", d->tv_standard, mg);
        else
            vg_log("display.tv_standard %s: it failed", d->tv_standard);
    }
    if (force || d->hdmi_volume != last.hdmi_volume || d->hdmi_mute != last.hdmi_mute) {
        if (hal_audio_set_volume((unsigned)d->hdmi_volume, d->hdmi_mute) == 0)
            vg_log("display: HDMI volume %d%s", d->hdmi_volume, d->hdmi_mute ? ", muted" : "");
    }
    last = *d;
}

/* vg_qos.h: the values in force, and the open sockets marked again. */
/* The weeks and Record Modes (rec_sched.h): what the channels record and
 * the snapshot worker takes, without a restart. */
static void apply_sched(const vigil_config_t *c)
{
    rec_week_t weeks[CHANNEL_MAX];
    rec_sched_set(REC_SCHED_RECORD, weeks, config_to_schedule(c, REC_SCHED_RECORD, weeks));
    rec_sched_set(REC_SCHED_SNAP, weeks, config_to_schedule(c, REC_SCHED_SNAP, weeks));
    rec_mode_t modes[CHANNEL_MAX];
    rec_sched_set_modes(modes, config_to_rec_modes(c, modes));
}

static void apply_qos(const vigil_config_t *c)
{
    static int last[QOS_CLASSES] = { -1 };
    int dscp[QOS_CLASSES];
    config_to_qos(c, dscp);
    if (!memcmp(dscp, last, sizeof dscp)) return;
    int n = qos_set(dscp);
    vg_log("qos: %s: DSCP video %d, management %d, camera %d, alarm %d (%d open socket(s) marked)", c->qos.type,
           dscp[QOS_VIDEO], dscp[QOS_MANAGEMENT], dscp[QOS_CAMERA], dscp[QOS_ALARM], n);
    memcpy(last, dscp, sizeof dscp);
}

/* api.listen or web.listen changed: the server moves there now. If it
 * cannot (the port was taken since the store checked it), it goes back
 * to `cur` and the setting is put back, so that the file says what runs;
 * Network -> Ports shows why (api_listening, web_listening). */
static void relisten(const char *what, const char *want, char *cur, int (*restart)(const char *, char *, size_t))
{
    char err[160] = "";
    if (restart(want, err, sizeof err) == 0) {
        vg_log("%s: now on '%s' (was '%s')", what, want, cur);
        snprintf(cur, 64, "%s", want);
        return;
    }
    vg_log("%s.listen '%s': %s; back on '%s'", what, want, err, cur);
    events_push(0, "%s port: %.24s", what, err);
    restart(cur, NULL, 0);
    char *json = config_get_json(what, 0);
    cJSON *doc = json ? cJSON_Parse(json) : NULL;
    free(json);
    if (doc) {
        cJSON_ReplaceItemInObjectCaseSensitive(doc, "listen", cJSON_CreateString(cur));
        char *body = cJSON_PrintUnformatted(doc);
        schema_errors_t errs = { 0 };
        if (!body || config_put_json(what, body, strlen(body), &errs) != CONFIG_OK)
            vg_log("%s.listen: cannot put '%s' back: %s", what, cur, errs.n ? errs.e[0].msg : "out of memory");
        free(body);
        cJSON_Delete(doc);
    }
}

/* config_put_json asks before saving a new api.listen, web.listen, or
 * ONVIF, RTSP or NETIP port: a port vigild's own server holds now is free
 * for it (the server moves). */
static int listen_check(const char *what, const char *listen, char *err, size_t cap)
{
    char cur[64] = "";
    if (!strcmp(what, "api")) api_listening(cur, sizeof cur, NULL, 0);
    else if (!strcmp(what, "web")) web_listening(cur, sizeof cur, NULL, 0);
    else if (!strcmp(what, "rtsp")) rtsp_server_listening(cur, sizeof cur, NULL, 0);
    else if (!strcmp(what, "netip")) netip_server_listening(cur, sizeof cur, NULL, 0);
    else onvif_listening(cur, sizeof cur, NULL, 0);
    if (cur[0] && config_listen_port(cur) == config_listen_port(listen)) return 0;
    return net_listen_check(listen, err, cap);
}

/* A firmware upgrade past its confirmation wants the servers others
 * stream from stopped (mgmt_fw_quiet): no client holds a camera's
 * stream, a socket or memory while sysupgrade takes over. Started again
 * if the upgrade is refused with vigild still running. */
static int g_servers_quiet;

static void servers_quiet(void)
{
    int q = mgmt_fw_quiet();
    if (q == g_servers_quiet) return;
    if (q) {
        rtsp_server_stop();
        rtmp_push_stop();
        netip_server_stop();
        onvif_stop();
        disc_scan_stop();
        vg_log("firmware upgrade: the RTMP pushes and the RTSP, ONVIF and NETIP servers stopped");
    } else {
        vigil_config_t *c = malloc(sizeof *c);
        if (c) {
            config_get(c);
            onvif_start();
            netip_server_start(&c->netip_server, hal_caps()->name);
            rtmp_push_apply(c);
            rtsp_server_start();
            free(c);
        }
        vg_log("firmware upgrade not done: the servers are back");
    }
    g_servers_quiet = q;
    mgmt_fw_quiet_ack(q);
}

/* Who owns a recording pool (vigil-rec.id): this recorder's MAC address
 * (the first interface that has one, by name), and its host name. */
static void recorder_id(char *id, size_t cap, char *host, size_t hcap)
{
    id[0] = 0;
    if (gethostname(host, hcap) < 0) host[0] = 0;
    host[hcap - 1] = 0;
    DIR *d = opendir("/sys/class/net");
    char best[32] = "";
    struct dirent *e;
    while (d && (e = readdir(d))) {
        if (e->d_name[0] == '.' || !strcmp(e->d_name, "lo") || strlen(e->d_name) > 15) continue;
        if (best[0] && strcmp(e->d_name, best) > 0) continue;
        char path[64], mac[32] = "";
        snprintf(path, sizeof path, "/sys/class/net/%.15s/address", e->d_name);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        if (!fgets(mac, sizeof mac, f)) mac[0] = 0;
        fclose(f);
        mac[strcspn(mac, "\r\n")] = 0;
        if (strlen(mac) != 17 || !strcmp(mac, "00:00:00:00:00:00")) continue;
        snprintf(best, sizeof best, "%.15s", e->d_name);
        snprintf(id, cap, "%s", mac);
    }
    if (d) closedir(d);
    if (!id[0] && cap) {
        size_t n = strlen(host) < cap ? strlen(host) : cap - 1;    /* the host name cut to fit */
        memcpy(id, host, n);
        id[n] = 0;
    }
}

/* A recording target named by its disk ("uuid:..."): where that disk is
 * mounted now, whatever its device is called (rec_store_set_resolver).
 * Under a test's root (VIGIL_SYS_ROOT) the mount point is that root's
 * directory, as every other path of the system is; on a device the same. */
static int resolve_disk(const char *disk, char *mnt, size_t cap, char *why, size_t wcap)
{
    char at[192];
    if (cap) mnt[0] = 0;
    if (sys_disk_find(disk, at, sizeof at, NULL, 0, why, wcap) < 0) return -1;
    sys_path(mnt, cap, at);
    return 0;
}

static void apply_store(const vigil_config_t *c)
{
    static char id[32], host[64];
    rec_store_set_resolver(resolve_disk);
    if (!id[0]) recorder_id(id, sizeof id, host, sizeof host);
    rec_store_cfg_t rc;
    config_to_store(c, &rc);
    snprintf(rc.pool.owner, sizeof rc.pool.owner, "%s", id);
    snprintf(rc.pool.host, sizeof rc.pool.host, "%s", host);
    rec_store_configure(&rc);
}

/* The analog inputs' picture and coax protocol (cameras[] of protocol
 * capture) to the decoder chip, through analog.c's worker: only what
 * changed since the last configuration (the platform keeps the rest and
 * writes it again after any set-up of the input). */
static void apply_analog(const vigil_config_t *c)
{
    static int pic[ANALOG_INPUTS][HAL_PICS], seen;
    static char proto[ANALOG_INPUTS][8];
    static int sig[ANALOG_INPUTS];
    if (!seen) {
        memset(pic, 0xFF, sizeof pic);          /* -1: never applied */
        memset(sig, 0xFF, sizeof sig);
        seen = 1;
    }
    for (int i = 0; i < c->n_cameras && i < CHANNEL_MAX; ++i) {
        const config_camera_t *cam = &c->cameras[i];
        int in = (int)cam->addr.channel;
        if (!cam_is(&cam->addr, "capture") || in < 0 || in >= ANALOG_INPUTS || !analog_caps(in)) continue;
        for (int w = 0; w < HAL_PICS; ++w)
            if (pic[in][w] != cam->pic[w] && analog_pic_set(in, w, cam->pic[w]) == ANALOG_OK) pic[in][w] = cam->pic[w];
        const char *p = cam->coax_protocol[0] ? cam->coax_protocol : "auto";
        if (strcmp(proto[in], p) && analog_coax_protocol(in, p) == ANALOG_OK)
            snprintf(proto[in], sizeof proto[in], "%s", p);
        int s = analog_signal_by_name(cam->signal[0] ? cam->signal : "auto");
        if (s >= 0 && sig[in] != s && analog_signal_set(in, s) == ANALOG_OK) sig[in] = s;
    }
    /* An input no camera entry takes any more (removed, or an IP camera
     * in its place): its kind back to auto, not the last one forced. */
    for (int in = 0; in < ANALOG_INPUTS; ++in) {
        int named = 0;
        for (int i = 0; i < c->n_cameras && i < CHANNEL_MAX && !named; ++i)
            named = cam_is(&c->cameras[i].addr, "capture") && (int)c->cameras[i].addr.channel == in;
        if (!named && sig[in] > HAL_SIG_AUTO && analog_caps(in) &&
            analog_signal_set(in, HAL_SIG_AUTO) == ANALOG_OK)
            sig[in] = HAL_SIG_AUTO;
    }
}

static const analog_ops_t k_analog_ops = {
    .caps = hal_analog_caps, .cmds = hal_coax_cmds, .protocol = hal_coax_protocol, .send = hal_coax_send,
    .pic_set = hal_pic_set, .sig_caps = hal_signal_caps, .sig_now = hal_signal_now, .sig_set = hal_signal_set,
};

/* The camera lists below that found no memory: tried again at each turn
 * of the main loop until they are in (apply_config_), not left at the
 * settings before while the configuration says it is applied. */
enum { CAMS_PTZ = 1, CAMS_TALK = 2, CAMS_DET = 4, CAMS_CS = 8 };
static unsigned g_cams_retry;

static void cams_failed(unsigned bit, const char *what)
{
    if (!(g_cams_retry & bit))
        vg_log("%s: no memory for the cameras; their settings tried again until there is", what);
    g_cams_retry |= bit;
}

/* The cameras as the PTZ core takes them (ptz_apply). These lists are
 * made for the call and freed: static ones, for every channel there could
 * be, kept ~170 KiB resident for nothing. */
static void apply_ptz(const vigil_config_t *c)
{
    int n = c->n_cameras < PTZ_CH_MAX ? c->n_cameras : PTZ_CH_MAX;
    ptz_camera_t *cams = calloc(n ? (size_t)n : 1, sizeof *cams);
    if (!cams) {
        cams_failed(CAMS_PTZ, "ptz");
        return;
    }
    for (int i = 0; i < n; ++i) {
        cams[i].addr = c->cameras[i].addr;
        snprintf(cams[i].mode, sizeof cams[i].mode, "%s", c->cameras[i].ptz[0] ? c->cameras[i].ptz : "auto");
        cams[i].enabled = c->cameras[i].enabled;
    }
    ptz_apply(cams, n);
    g_cams_retry &= ~(unsigned)CAMS_PTZ;
    secret_wipe(cams, (n ? (size_t)n : 1) * sizeof *cams);
    free(cams);
}

/* The cameras as talk takes them (talk_apply). */
static void apply_talk(const vigil_config_t *c)
{
    int n = c->n_cameras < TALK_CH_MAX ? c->n_cameras : TALK_CH_MAX;
    talk_camera_t *cams = calloc(n ? (size_t)n : 1, sizeof *cams);
    if (!cams) {
        cams_failed(CAMS_TALK, "talk");
        return;
    }
    for (int i = 0; i < n; ++i) {
        cams[i].addr = c->cameras[i].addr;
        snprintf(cams[i].mode, sizeof cams[i].mode, "%s", c->cameras[i].talk[0] ? c->cameras[i].talk : "auto");
        cams[i].enabled = c->cameras[i].enabled;
    }
    talk_apply(cams, n);
    g_cams_retry &= ~(unsigned)CAMS_TALK;
    secret_wipe(cams, (n ? (size_t)n : 1) * sizeof *cams);
    free(cams);
}

/* The cameras as the detection settings take them (det_apply). */
static void apply_detect(const vigil_config_t *c)
{
    int n = c->n_cameras < DET_CH_MAX ? c->n_cameras : DET_CH_MAX;
    det_camera_t *cams = calloc(n ? (size_t)n : 1, sizeof *cams);
    if (!cams) {
        cams_failed(CAMS_DET, "det");
        return;
    }
    for (int i = 0; i < n; ++i) {
        cams[i].addr = c->cameras[i].addr;
        snprintf(cams[i].events, sizeof cams[i].events, "%s", c->cameras[i].events[0] ? c->cameras[i].events : "auto");
        cams[i].enabled = c->cameras[i].enabled;
    }
    det_apply(cams, n);
    g_cams_retry &= ~(unsigned)CAMS_DET;
    secret_wipe(cams, (n ? (size_t)n : 1) * sizeof *cams);
    free(cams);
}

/* The cameras as their own settings take them (cs_apply). */
static void apply_camset(const vigil_config_t *c)
{
    int n = c->n_cameras < CS_CH_MAX ? c->n_cameras : CS_CH_MAX;
    cs_camera_t *cams = calloc(n ? (size_t)n : 1, sizeof *cams);
    if (!cams) {
        cams_failed(CAMS_CS, "cs");
        return;
    }
    for (int i = 0; i < n; ++i) {
        cams[i].addr = c->cameras[i].addr;
        cams[i].enabled = c->cameras[i].enabled;
    }
    cs_apply(cams, n);
    g_cams_retry &= ~(unsigned)CAMS_CS;
    secret_wipe(cams, (n ? (size_t)n : 1) * sizeof *cams);
    free(cams);
}

/* ---- the alarm rules' actions (alarm.h), on its worker thread ---------------------- */

static void alarm_buzzer(void *user, int on)
{
    (void)user;
    char err[160] = "";
    static int told;
    int rc = app_buzzer(on, err, sizeof err);
    if (rc < 0 && !told) vg_log("alarm: buzzer: %s", err);
    told = rc < 0;
    if (rc == 0) vg_log("alarm: buzzer %s", on ? "on" : "off");
}

/* The rules' record action. Recording goes into the recording store's
 * pool (rec_store.h) through the channel, which writes whatever its
 * Record week says (not with its Record Mode stop) while rec_sched_alarm
 * says so (`until`: the alarm's end plus
 * alarm_actions.record_post) or a detection and record.post_s after it
 * do, whichever is later; the record.pre_s before come from the store's
 * pre-record buffer, flushed as the channel starts writing
 * (docs/recording.md "Pre and post"). */
static void alarm_record(void *user, int ch, time_t until)
{
    (void)user;
    rec_sched_alarm(ch, until);
    nas_up_alarm(ch, time(NULL), until);
}

/* The pictures the rules' snapshot action asked for since the last alarm
 * mail: the next one attaches those taken by then. */
static pthread_mutex_t g_snap_lock = PTHREAD_MUTEX_INITIALIZER;
static int             g_snap_ids[MGMT_MAIL_FILES];
static int             g_n_snaps;

static void alarm_snapshot(void *user, int ch, const char *kind)
{
    (void)user;
    int id = snapshot_request_as(ch, kind);
    if (id < 0) {
        vg_log("alarm: CAM%d: no snapshot (the queue is full or snapshots are off)", ch + 1);
        return;
    }
    pthread_mutex_lock(&g_snap_lock);
    if (g_n_snaps < MGMT_MAIL_FILES) g_snap_ids[g_n_snaps++] = id;
    pthread_mutex_unlock(&g_snap_lock);
}

static void alarm_mail(void *user, const char *to, const char *subject, const char *body)
{
    (void)user;
    char files[MGMT_MAIL_FILES][320];
    const char *fp[MGMT_MAIL_FILES];
    int n = 0;
    pthread_mutex_lock(&g_snap_lock);
    for (int i = 0; i < g_n_snaps; ++i)
        if (snapshot_result_path(g_snap_ids[i], files[n], sizeof files[n]) == 1 && files[n][0]) {
            fp[n] = files[n];
            ++n;
        }
    g_n_snaps = 0;
    pthread_mutex_unlock(&g_snap_lock);
    if (mgmt_alarm_mail(to, subject, body, fp, n) < 0) vg_log("alarm: mail not sent: the job queue is full");
}

static void alarm_post_center(void *user, const char *json)
{
    (void)user;
    if (mgmt_alarm_post(json) < 0) vg_log("alarm: alarm center: none set (alarm.host), or the job queue is full");
}

static void alarm_ptz(void *user, int ch, const char *preset)
{
    (void)user;
    int rc = ptz_preset_goto(ch, preset);
    if (rc < 0) vg_log("alarm: CAM%d to preset %s: %s", ch + 1, preset, ptz_rc_text(rc));
}

static void alarm_telegram(void *user, int ch, time_t t, const char *text)
{
    (void)user;
    telegram_alarm(ch, t, text);
}

static void alarm_hook(void *user, const char *hook, const alarm_hook_ev_t *ev)
{
    (void)user;
    hooks_alarm(hook, ev);
}

static void alarm_out(void *user, int n, int on)
{
    (void)user;
    char err[160] = "";
    if (app_alarm_out(n, on, err, sizeof err) == 0) vg_log("alarm: alarm output %d %s", n + 1, on ? "on" : "off");
    else vg_log("alarm: alarm output %d: %s", n + 1, err);
}

static void alarm_camera_out(void *user, int ch, int n, int on)
{
    (void)user;
    cam_io_output(ch, n, on);
}

static void alarm_ftp_snapshot(void *user, int ch, const char *kind, const char *share)
{
    (void)user;
    if (snapshot_request_ftp(ch, kind, share) < 0)
        vg_log("alarm: CAM%d: no snapshot for FTP (the queue is full or snapshots are off)", ch + 1);
}

static void alarm_ftp_clip(void *user, int ch, time_t from, time_t until, const char *share)
{
    (void)user;
    nas_up_alarm_share(ch, from, until, share);
}

static const alarm_ops_t k_alarm_ops = {
    .buzzer = alarm_buzzer, .record = alarm_record, .mail = alarm_mail, .post = alarm_post_center,
    .ptz_goto = alarm_ptz, .snapshot = alarm_snapshot, .telegram = alarm_telegram, .hook = alarm_hook,
    .alarm_out = alarm_out, .camera_out = alarm_camera_out, .ftp_snapshot = alarm_ftp_snapshot,
    .ftp_clip = alarm_ftp_clip,
};

/* The preset names next to the configuration file: /etc/vigil.ptz.json. */
static void ptz_names_path(char *out, size_t cap)
{
    const char *cfg = config_path(), *slash = cfg ? strrchr(cfg, '/') : NULL;
    if (slash) snprintf(out, cap, "%.*s/vigil.ptz.json", (int)(slash - cfg), cfg);
    else snprintf(out, cap, "vigil.ptz.json");
}

static void apply_config_(void);
static void apply_zero(const vigil_config_t *c);
static void zero_feed_poll(void);
static void titles_poll(void);

/* On the main thread, which is also the screen's: what applying a
 * configuration changes by itself (a port put back) is the system's. */
static void apply_config(void)
{
    char user[32], source[16], addr[48];
    oplog_actor_get(user, sizeof user, source, sizeof source, addr, sizeof addr);
    oplog_actor("", "system", "");
    apply_config_();
    oplog_actor(user, source, addr);
    zero_feed_poll();
    disp_api_poll();
    titles_poll();
}

/* The settings the main thread runs, at the start and after each change:
 * one copy (~250 KiB at CHANNEL_MAX cameras), not one for the start, one
 * for the changes and one on main's stack. Only the main thread writes it. */
static vigil_config_t g_run;

static void apply_config_(void)
{
    /* The split set at start (mode.auto_split): written, the notice on
     * the screen for a moment, then the reboot. */
    if (mgmt_mode_auto_due() && mgmt_power_request(MGMT_POWER_REBOOT) != MGMT_OK)
        vg_log("memory split: the reboot was refused; the new split takes effect at the next one");
    if (mgmt_power_pending() != MGMT_POWER_NONE) g_stop = 1;    /* reboot or shutdown: stop first */
    servers_quiet();
    if (config_generation() == g_applied_gen) {
        unsigned r = g_cams_retry;
        if (r & CAMS_PTZ) apply_ptz(&g_run);
        if (r & CAMS_TALK) apply_talk(&g_run);
        if (r & CAMS_DET) apply_detect(&g_run);
        if (r & CAMS_CS) apply_camset(&g_run);
        return;
    }
    vigil_config_t *c = &g_run;         /* channels_config_t points into it */
    unsigned gen = config_get(c);
    channels_config_t cc;
    config_to_channels(c, &cc);
    apply_sched(c);
    rec_sched_set_post((unsigned)c->record.post_s);
    nas_up_apply(c);
    apply_qos(c);
    /* A channel whose recordings' store number changes (a reorder: the
     * camera and its number move together) stops before the store takes
     * the new numbers, so that its old session writes nothing under the
     * new one; channels_apply starts it again, with its new camera. */
    {
        static int prev[CHANNEL_MAX], have;
        int ids[CHANNEL_MAX];
        char moved[CHANNEL_MAX] = { 0 };
        int any = 0;
        config_rec_ids(c, ids);
        for (int i = 0; have && i < CHANNEL_MAX; ++i) any |= moved[i] = ids[i] != prev[i];
        if (any) channels_stop_slots(moved);
        memcpy(prev, ids, sizeof prev);
        have = 1;
    }
    apply_store(c);
    onvif_ev_set_self_port(c->onvif_server.enabled ? c->onvif_server.port : 0);
    int failed = channels_apply(&cc);
    apply_ptz(c);
    apply_analog(c);
    apply_talk(c);
    apply_detect(c);
    apply_camset(c);
    alarm_apply(c);
    models_apply(c);
    loiter_apply(c);
    recdet_apply(c);
    wdog_apply(c->watchdog.enabled, c->watchdog.timeout);
    apply_output(c->display.output);
    apply_output_adj(&c->display, 0);
    channels_set_aspect(video_aspect(c->display.video_aspect));
    if (!g_servers_quiet) rtsp_server_apply();
    if (!g_servers_quiet) rtmp_push_apply(c);
    apply_zero(c);
    g_applied_gen = gen;
    config_mark_applied(gen);
    if (failed) {
        vg_log("configuration %u applied; %d camera(s) could not start", gen, failed);
        events_push(0, "config: %d camera(s) failed", failed);
    } else {
        vg_log("configuration %u applied", gen);
        events_push(0, "config applied");
    }
    if (strcmp(c->api.listen, g_api_listen) != 0) relisten("api", c->api.listen, g_api_listen, api_restart);
    if (strcmp(c->web.listen, g_web_listen) != 0) relisten("web", c->web.listen, g_web_listen, web_restart);
    if (!g_servers_quiet) netip_server_apply(&c->netip_server);
}


/* ---- the zero channel's stream (zero_stream.h, hal_zero.h) ---------------------------- */

static struct {
    int            on;
    hal_zero_cfg_t cfg;
    int            push;            /* the platform encodes what the screen's feed gives it */
    int            fed;             /* ... and the feed runs (it waits for the UI at start) */
    int            feed_told;
} g_zero;

/* Where the platform has no writeback, the screen composed in software
 * (kvm.c) for its encoder: started once the UI is up (apply_zero runs
 * before it at start), from the main loop. */
/* Anyone watching the zero channel's stream: a tap on it (the RTSP and
 * NETIP servers' clients, the web's zero channel tile). */
static int zero_watched(void) { return stream_tap_clients(STREAM_TAP_ZERO, 0) > 0; }

/* Which cameras draw a name on their pictures, so that the tiles do not say it twice. */
static void titles_poll(void)
{
    static time_t last;
    time_t now = clock_sync_mono();
    if (now == last) return;
    last = now;
    unsigned char live[CHANNEL_MAX] = { 0 };
    int on = !strcmp(g_run.display.name_position, "auto"), n = on ? channels_count() : 0;
    for (int i = 0; i < n && i < CHANNEL_MAX; ++i) {
        channel_status_t st;
        channels_status(i, &st);
        live[i] = (unsigned char)(st.live != 0);
    }
    cs_titles_poll(on, live, n, now);
}

static void zero_feed_poll(void)
{
    if (!g_zero.on || !g_zero.push || g_zero.fed) return;
    char why[160];
    int rc = frontend_zero_feed(g_zero.cfg.w, g_zero.cfg.h, g_zero.cfg.fps, zero_watched, why, sizeof why);
    if (rc == 0) {
        g_zero.fed = 1;
        return;
    }
    if (rc == -2) {                     /* the UI is not up yet: asked again at the next tick */
        if (!g_zero.feed_told) {
            g_zero.feed_told = 1;
            vg_log("zero channel: the screen's feed waits: %s", why);
        }
        return;
    }
    /* Not to be had as configured: the stream stops and says why, until
     * the configuration changes (apply_zero). */
    vg_log("zero channel: the stream does not start: %s", why);
    hal_zero_stop();
    g_zero.on = g_zero.fed = g_zero.feed_told = 0;
    zero_stream_stopped(ZS_FAILED, why);
}

/* What the local display shows under an NVR's Mode (HAL_DISP_*, tell_mode). */
static int g_display = HAL_DISP_LIVE;

/* A stream of the screen's own size takes video memory and encoder time
 * a small recorder has better use for (16 MB at 1080p on HiSilicon). */
#define ZERO_SMALL_RAM_MB 256
#define ZERO_SMALL_W      1280
#define ZERO_SMALL_H      720

/* What zero_channel asks for, at the size the platform would run it:
 * 1 with *zc, 0 off, -1 the platform cannot (state and why). */
static int zero_want(const config_zero_t *z, hal_zero_cfg_t *zc, zs_state_t *st, char *why, size_t cap)
{
    memset(zc, 0, sizeof *zc);
    if (!z->stream) {
        *st = ZS_OFF;
        why[0] = 0;
        return 0;
    }
    /* it encodes the screen: there is none */
    if (g_display == HAL_DISP_NONE) {
        *st = ZS_UNSUPPORTED;
        snprintf(why, cap, "no local display (Operation > Mode): no screen to encode");
        return -1;
    }
    hal_zero_caps_t hc;
    hal_zero_caps(&hc);
    if (!hc.stream || !hc.max_w || !hc.max_h || !hc.codecs) {
        *st = ZS_UNSUPPORTED;
        snprintf(why, cap, "%s", hc.why && *hc.why ? hc.why : "the platform does not encode its screen");
        return -1;
    }
    unsigned w = 0, h = 0;
    if (!strcmp(z->size, "auto") || sscanf(z->size, "%ux%u", &w, &h) != 2) {
        unsigned ram = 0, mw = hc.max_w, mh = hc.max_h;
        mgmt_mode_mem_known(&ram, NULL);
        if (ram && ram <= ZERO_SMALL_RAM_MB) {
            if (mw > ZERO_SMALL_W) mw = ZERO_SMALL_W;
            if (mh > ZERO_SMALL_H) mh = ZERO_SMALL_H;
        }
        zero_stream_auto_size(SCREEN_W, SCREEN_H, mw, mh, hc.align, &w, &h);
    } else if (w > hc.max_w || h > hc.max_h || (hc.align > 1 && (w % hc.align || h % hc.align))) {
        *st = ZS_FAILED;
        snprintf(why, cap, "zero_channel.size %s: this platform encodes at most %ux%u, each a multiple of %u", z->size,
                 hc.max_w, hc.max_h, hc.align > 1 ? hc.align : 2);
        return -1;
    }
    /* the codec asked for, else the other one, else what the platform
     * makes (MJPEG where its encoder makes nothing else) */
    vg_codec_t codec = !strcmp(z->codec, "h265") ? VG_CODEC_H265 : VG_CODEC_H264;
    if (!(hc.codecs & (1u << codec))) codec = codec == VG_CODEC_H265 ? VG_CODEC_H264 : VG_CODEC_H265;
    if (!(hc.codecs & (1u << codec))) codec = VG_CODEC_MJPEG;
    *zc = (hal_zero_cfg_t){ w, h, (unsigned)z->fps, (unsigned)z->kbps, codec };
    return 1;
}

/* The connected cameras' streams, for the video memory they need
 * (mgmt_mode_cams_mb). */
static int cams_streams(nvr_cam_t *out, int max)
{
    int n = channels_count();
    if (n > max) n = max;
    for (int i = 0; i < n; ++i) {
        channel_status_t st;
        channels_status(i, &st);
        memset(&out[i], 0, sizeof out[i]);
        out[i].main = (nvr_stream_t){ st.streams[0].width, st.streams[0].height, st.streams[0].refs };
        out[i].sub = (nvr_stream_t){ st.streams[1].width, st.streams[1].height, st.streams[1].refs };
        out[i].no_sub = st.configured && st.sub_status == CH_EMPTY;
    }
    return n;
}

static void apply_zero(const vigil_config_t *c)
{
    hal_zero_cfg_t zc;
    zs_state_t st = ZS_OFF;
    char why[256] = "";
    int want = zero_want(&c->zero_channel, &zc, &st, why, sizeof why);
    chmode_zero_t z = { zc.w, zc.h, zc.fps };
    zero_stream_want(want > 0 ? &z : NULL);
    if (want > 0) {
        /* On a DVR it shares the encoder (and the media memory) with the
         * analog inputs: only where the mode in force leaves room. */
        hal_mode_budget_t tmp;
        const hal_mode_budget_t *b = chmode_budget(hal_caps(), CHANNEL_MAX, &tmp);
        unsigned total = 0, os = 0;
        mgmt_mode_mem_known(&total, &os);
        chmode_row_t row;
        char mwhy[200];
        config_mode_row(c, b, total, &row, mwhy, sizeof mwhy);
        /* The split reserves what the mode needs, the stream counted only
         * when it is on: one switched on under a split made without it
         * waits for the mode to be applied again, rather than running past
         * the media memory the split set aside. */
        int room = chmode_zero_room(b, &row, total, total > os && os ? total - os : 0, &z, NULL, NULL, mwhy,
                                    sizeof mwhy);
        const hal_mem_budget_t *mb = hal_mem_budget();
        mgmt_mode_need_t need;
        if (room == 0 && mgmt_mode_need(b, mb, &row, &c->mode, &z, (unsigned)c->mode.cams_mb, &need) == 0 &&
            need.is_short) {
            room = need.helps ? 1 : -1;
            if (need.helps)
                snprintf(mwhy, sizeof mwhy, "the memory split in force (%u MB of video memory) has no room for it: applying "
                         "the mode again (Operation -> Mode) sets %u MB of video memory and %u MB for Linux", need.now_mb,
                         need.mmz_mb, need.os_mb);
            else
                snprintf(mwhy, sizeof mwhy, "%u MB of video memory needed, %u MB there is", need.need_mb, need.now_mb);
        }
        if (room != 0) {
            want = -1;
            st = ZS_OVER_BUDGET;
            snprintf(why, sizeof why, "%s%.200s", room < 0 ? "the mode in force with it: " : "", mwhy);
        }
    }
    if (want > 0 && g_zero.on && !memcmp(&zc, &g_zero.cfg, sizeof zc)) return;
    if (g_zero.on) {
        if (g_zero.fed) frontend_zero_feed_stop();
        hal_zero_stop();
        g_zero.on = g_zero.fed = g_zero.feed_told = 0;
        vg_log("zero channel: stream stopped");
    }
    if (want <= 0) {
        zs_status_t cur;
        zero_stream_status(&cur);
        if (cur.state != st || strcmp(cur.why, why)) {
            if (want < 0) vg_log("zero channel: no stream: %s", why);
            zero_stream_stopped(st, why);
        }
        return;
    }
    if (hal_zero_start(&zc, zero_stream_au, NULL, why, sizeof why) < 0) {
        vg_log("zero channel: the stream does not start: %s", why);
        zero_stream_stopped(ZS_FAILED, why);
        return;
    }
    g_zero.on = 1;
    g_zero.cfg = zc;
    {
        hal_zero_caps_t hc;
        hal_zero_caps(&hc);
        g_zero.push = hc.push;
    }
    /* Running, then the feed (which may stop it again, and says why). */
    zero_stream_started(zc.w, zc.h, zc.fps, zc.kbps, zc.codec);
    zero_feed_poll();
    if (!g_zero.on) return;
    vg_log("zero channel: stream %ux%u %u fps %u kbit/s %s (rtsp /ch0)", zc.w, zc.h, zc.fps, zc.kbps,
           vg_codec_name(zc.codec));
}

static void stop_zero(void)
{
    if (!g_zero.on) return;
    if (g_zero.fed) frontend_zero_feed_stop();
    hal_zero_stop();
    g_zero.on = g_zero.fed = g_zero.feed_told = 0;
    zero_stream_stopped(ZS_OFF, "");
}

/* The mode in force (Operation > Mode; the platform's own until one is
 * chosen) to the platform before hal_init: a DVR board's capture and its
 * media memory's pools follow it. A mode that no longer fits (another
 * board, less RAM) falls back to the default, as the Mode page shows it. */
static void tell_mode(const vigil_config_t *c)
{
    hal_mode_budget_t tmp;
    const hal_mode_budget_t *b = chmode_budget(hal_caps(), CHANNEL_MAX, &tmp);
    unsigned total = 0;
    mgmt_mode_mem(&total, NULL);
    chmode_row_t row;
    char why[160] = "";
    int rc = config_mode_row(c, b, total, &row, why, sizeof why);
    if (rc < 0) vg_log("mode: the one chosen does not fit here (%s): the default instead", why);
    config_chan_ref_mode(row.analog);
    hal_run_mode_t m = { row.analog, row.afmt, row.ip, row.ipfmt, config_analog_sub(c), 0, 0, 0 };
    /* An NVR's trade (nvr_budget.h): the largest picture decoded and the
     * local display, which the platform lays its video memory out for. */
    nvr_res_t res = nvr_res_parse(c->mode.max_res);
    int disp = nvr_disp_parse(c->mode.display);
    if (!row.analog && res != NVR_RES_NONE) {
        m.max_w = nvr_res_w(res);
        m.max_h = nvr_res_h(res);
        m.display = disp < 0 ? HAL_DISP_LIVE : disp;
        /* the playback the Mode lays out for: main streams at once (the
         * sub-streams play in the live grid's room) */
        m.play_n = c->mode.play_n;
        m.play_w = m.max_w;
        m.play_h = m.max_h;
    }
    g_display = m.max_w ? m.display : HAL_DISP_LIVE;
    nvr_boot_set(m.max_w ? res : NVR_RES_NONE, g_display, chmode_row_channels(&row));
    if (m.max_w) nvr_boot_play_set(m.play_n);
    channels_set_dec_cap(m.max_w, m.max_h);
    channels_set_no_tiles(g_display != HAL_DISP_LIVE);
    play_set_cap(m.max_w, m.max_h);
    hal_zero_cfg_t zc;
    zs_state_t zst;
    char zwhy[128];
    if (zero_want(&c->zero_channel, &zc, &zst, zwhy, sizeof zwhy) > 0)
        m.zero_w = zc.w, m.zero_h = zc.h, m.zero_fps = zc.fps;
    char id[CHMODE_ID_MAX];
    chmode_row_id(&row, id, sizeof id);
    vg_log("mode %s%s%s", id, rc == 1 ? "" : " (the platform's own)", m.sub ? ", analog sub-streams recorded" : "");
    if (m.max_w)
        vg_log("mode: pictures decoded up to %s (%ux%u), local display: %s", nvr_res_name(res), m.max_w, m.max_h,
               nvr_disp_name(m.display));
    hal_mode_set(&m);
}
/* A client a plugin carries: the NETIP server's, with where it came from. */
static int plugin_take(int fd, const plugin_client_t *c)
{
    netip_origin_t o = { .via = c->slot, .plugin = c->plugin, .path = c->path, .client = c->client,
                         .right = c->right, .right_def = c->right_def };
    return netip_server_take(fd, &o);
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], PLUGIN_EXEC)) return mgmt_plugin_exec(argc, argv);
    const char *cfg_path = CONFIG_DEFAULT_PATH, *rec_dir = NULL, *seg = NULL, *keep = NULL;
    const char *write_path = NULL;
    const char *audio_wav = NULL;
    int audio_ch = 0;
    const char *urls[CHANNEL_MAX];
    int n_urls = 0, run_secs = 0, use_syslog = 0;

    /* -s first, so that what parsing the rest has to say (a bad option, too
     * many cameras) reaches syslog too: at boot stdio is /dev/null. */
    for (int i = 1; i < argc; ++i) {
        const char *a = argv[i];
        if (!strcmp(a, "-s"))
            use_syslog = 1;
        else if (a[0] == '-' && a[1] && !a[2] && strchr("fcoSKtwA", a[1]))
            ++i;                                    /* skip the option's value */
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);
    /* For the tests (tests/fwup_test.py): the system vigild looks after is
     * a fake one under this directory (sys.h), which it then manages. */
    const char *sys_root = getenv("VIGIL_SYS_ROOT");
    if (sys_root && *sys_root) sys_set_root(sys_root);

    if (use_syslog && log_to_syslog_start() < 0)
        perror("vigild: cannot log to syslog, logging to stderr");

    for (int i = 1; i < argc; ++i) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "-s"))
            continue;
        if (!strcmp(a, "-c") && v) {
            if (n_urls == CHANNEL_MAX) {
                fprintf(stderr, "at most %d cameras\n", CHANNEL_MAX);
                log_to_syslog_stop();
                return 2;
            }
            urls[n_urls++] = v;
        } else if (!strcmp(a, "-f") && v) {
            cfg_path = v;
        } else if (!strcmp(a, "-o") && v) {
            rec_dir = v;
        } else if (!strcmp(a, "-S") && v) {
            seg = v;
        } else if (!strcmp(a, "-K") && v) {
            keep = v;
        } else if (!strcmp(a, "-t") && v) {
            run_secs = atoi(v);
        } else if (!strcmp(a, "-w") && v) {
            write_path = v;
        } else if (!strcmp(a, "-A") && v) {
            talk_local_set_wav(v);
        } else if (!strcmp(a, "-a") && v) {
            audio_ch = atoi(v);
            const char *colon = strchr(v, ':');
            audio_wav = colon && colon[1] ? colon + 1 : NULL;
            if (audio_ch < 1 || audio_ch > CHANNEL_MAX) {
                fprintf(stderr, "-a %s: a camera 1..%d\n", v, CHANNEL_MAX);
                log_to_syslog_stop();
                return 2;
            }
        } else {
            usage(argv[0]);
            log_to_syslog_stop();
            return strcmp(a, "-h") && strcmp(a, "--help") ? 2 : 0;
        }
        ++i;
    }

    /* defaults < the file < the options */
    int loaded = config_init(cfg_path);
    if (loaded == -2) {
        log_to_syslog_stop();
        return 2;
    }
    vigil_config_t *cfg = &g_run;
    config_get(cfg);
    /* A value that does not fit is refused, not shortened: a shortened URL
     * or path can still be valid, and name another camera or directory.
     * -c takes a camera as the URL older files had (cam_addr_from_url:
     * the credentials as written), for a quick run. */
    int too_long = 0;
    static cam_addr_t cli_cams[CHANNEL_MAX];
    for (int i = 0; i < n_urls; ++i) {
        char why[96];
        memset(&cli_cams[i], 0, sizeof cli_cams[i]);
        if (cam_addr_from_url(urls[i], &cli_cams[i], why, sizeof why) < 0) {
            char red[512];
            schema_redact_url(urls[i], red, sizeof red);
            vg_log("-c %.64s: %s", red, why);
            too_long = 1;
        }
    }
    if (rec_dir && strlen(rec_dir) >= sizeof cfg->record.path) {
        vg_log("-o %.64s...: too long (at most %zu bytes)", rec_dir, sizeof cfg->record.path - 1);
        too_long = 1;
    }
    if (too_long) {
        log_to_syslog_stop();
        return 2;
    }
    if (n_urls) {
        cfg->n_cameras = n_urls;
        for (int i = 0; i < n_urls; ++i) {
            config_camera_t *cam = &cfg->cameras[i];
            memset(cam, 0, sizeof *cam);
            cam->addr = cli_cams[i];
            cam_addr_wipe(&cli_cams[i]);
            if (!cam->addr.stream[0]) snprintf(cam->addr.stream, sizeof cam->addr.stream, "main");
            if (!cam->addr.transport[0]) snprintf(cam->addr.transport, sizeof cam->addr.transport, "auto");
            snprintf(cam->events, sizeof cam->events, "auto");
            snprintf(cam->audio, sizeof cam->audio, "auto");
            snprintf(cam->metadata, sizeof cam->metadata, "auto");
            snprintf(cam->record_main, sizeof cam->record_main, "auto");
            snprintf(cam->record_sub, sizeof cam->record_sub, "stop");
            snprintf(cam->snapshots, sizeof cam->snapshots, "on");
            snprintf(cam->ai_push, sizeof cam->ai_push, "auto");
            snprintf(cam->snapshot_source, sizeof cam->snapshot_source, "auto");
            snprintf(cam->rec_detect, sizeof cam->rec_detect, "off");
            snprintf(cam->rec_sensitivity, sizeof cam->rec_sensitivity, "normal");
            snprintf(cam->loiter_kinds, sizeof cam->loiter_kinds, "both");
            snprintf(cam->time_sync, sizeof cam->time_sync, "off");
            cam->enabled = 1;
            snprintf(cam->ptz, sizeof cam->ptz, "auto");
            snprintf(cam->talk, sizeof cam->talk, "auto");
            snprintf(cam->coax_protocol, sizeof cam->coax_protocol, "auto");
            snprintf(cam->signal, sizeof cam->signal, "auto");
            for (int k = 0; k < HAL_PICS; ++k) cam->pic[k] = HAL_PIC_DEFAULT;
        }
    }
    if (rec_dir) snprintf(cfg->record.path, sizeof cfg->record.path, "%s", strcmp(rec_dir, "none") ? rec_dir : "");
    if (seg) cfg->record.segment = int_option("-S", seg, "record", "segment");
    if (keep) cfg->record.keep = int_option("-K", keep, "record", "keep");
    schema_errors_t errs = { 0 };
    if (schema_validate(&config_schema, cfg, &errs) < 0) {
        for (int i = 0; i < errs.n; ++i) {
            /* Only an option can be wrong here: the file was checked. */
            const char *p = errs.e[i].path;
            int cam = -1;
            if (sscanf(p, "cameras[%d]", &cam) == 1 && cam >= 0 && cam < n_urls) {
                char red[512];
                schema_redact_url(urls[cam], red, sizeof red);
                vg_log("-c %s: %s", red, errs.e[i].msg);
            } else {
                vg_log("%s: %s", p, errs.e[i].msg);
            }
        }
        log_to_syslog_stop();
        return 2;
    }
    config_override(cfg);
    snprintf(g_api_listen, sizeof g_api_listen, "%s", cfg->api.listen);
    config_set_listen_check(listen_check);
    snprintf(g_web_listen, sizeof g_web_listen, "%s", cfg->web.listen);
    if (write_path) {
        int wrc = write_config(write_path, cfg_path, loaded, cfg);
        log_to_syslog_stop();
        return wrc;
    }
    /* The passwords' key (secret.h) is not made here but when the first
     * password is sealed: just after a first power-on the kernel's random
     * numbers may not be ready yet, and start-up does not wait for them. */
    /* The alarm and operation logs: their copies on flash beside the
     * configuration, the recording disk once there is one (logs.h). */
    char logdir[300];
    snprintf(logdir, sizeof logdir, "%s", cfg_path);
    char *slash = strrchr(logdir, '/');
    if (slash) snprintf(slash + 1, sizeof logdir - (size_t)(slash + 1 - logdir), "%s", LOGS_DIR);
    else snprintf(logdir, sizeof logdir, "%s", LOGS_DIR);
    if (logs_start(logdir, alarm_feed_poll) < 0) vg_log("logs: cannot start their thread; the alarm and operation logs stay in memory");
    oplog_push("", "system", "start", *VIGIL_HASH ? "vigild " VIGIL_VERSION " (" VIGIL_HASH ")" : "vigild " VIGIL_VERSION);
    /* The memory split first (mgmt.h, "the split set at start"): a board
     * that boots Linux with too little (a fresh one's osmem=32M) cannot
     * bring its platform up at all, so the split is set and the board
     * rebooted before anything else starts, on every platform whose
     * budget says how much Linux needs. The zero channel's stream is not
     * counted here (its encoder is the platform's, not up yet): with one
     * set, this check only raises a share below the least vigild runs in,
     * as on a platform not split per mode, and the check after the stream
     * starts sets the exact split, so the two never set different ones. */
    {
        hal_mode_budget_t tmpb, floor;
        const hal_mode_budget_t *bb = chmode_budget(hal_caps(), CHANNEL_MAX, &tmpb);
        if (bb->split == HAL_SPLIT_MODE && cfg->zero_channel.stream) {
            floor = *bb;
            floor.split = HAL_SPLIT_NONE;
            floor.os_mb = 0;
            bb = &floor;
        }
        /* An NVR's table counts the stream here already, at the size it
         * would run at (the encoder's limits are known before it is up). */
        if (bb->split == HAL_SPLIT_NVR && cfg->zero_channel.stream && strcmp(cfg->mode.display, "none")) {
            hal_zero_cfg_t zc;
            zs_state_t zst;
            char zwhy[256];
            mgmt_mode_mem(NULL, NULL);
            if (zero_want(&cfg->zero_channel, &zc, &zst, zwhy, sizeof zwhy) > 0)
                zero_stream_want(&(chmode_zero_t){ zc.w, zc.h, zc.fps });
        }
        mgmt_auto_t a;
        if (mgmt_mode_auto(bb, hal_mem_budget(), cfg->mode.auto_split, &a) == MGMT_AUTO_REBOOTING) {
            vg_log("memory split: rebooting now, before the platform starts");
            /* reboot only tells init: S95vigil stop ends vigild on its way
             * down; nothing is started meanwhile */
            int ran = mgmt_power_run(MGMT_POWER_REBOOT) == 0;
            for (int i = 0; ran && i < 600 && !g_stop; ++i) usleep(100 * 1000);
            if (ran && g_stop) {
                logs_stop();
                log_to_syslog_stop();
                return 0;
            }
            vg_log("memory split: %s; starting with the split in force",
                   ran ? "no reboot after a minute" : "the reboot failed");
        }
    }
    /* The hardware watchdog (wdog.h), armed before the platform comes up,
     * so a board that hangs in its init resets too: "start" stands for the
     * main loop until that turns. */
    int start_hb = health_add("start", HEALTH_START_MS);
    wdog_apply(cfg->watchdog.enabled, cfg->watchdog.timeout);

    /* The buffers that grow with the cameras take a share of the board's
     * RAM (mem_budget.h), set before any camera or server starts. */
    sys_mem_t mem = { 0 };
    if (sys_mem_read(&mem) < 0) vg_log("memory: MemTotal not read; the buffers' budgets at their most");
    mem_budget_set(mem.total);
    const mem_budget_t *mb = mem_budget();
    vg_log("memory: %llu MB; budgets: GOP caches %zu KB, pre-record %zu KB (up to %zu for a GOP a camera), "
           "a recording queue %zu KB (%zu before its rate), network viewers %zu KB and NETIP's AI pictures %zu KB",
           mem.total >> 20, mb->gop >> 10, mb->pre >> 10, mb->pre_gops >> 10, mb->queue >> 10, mb->queue_start >> 10,
           mb->views >> 10, mb->netip_ai >> 10);

    tell_mode(cfg);
    if (g_display == HAL_DISP_NONE) frontend_no_display();
    vg_mode_t out = { SCREEN_W, SCREEN_H, 60 };
    if (config_output_mode(cfg->display.output, &out.w, &out.h, &out.hz) < 0) vg_log("display.output: bad");
    snprintf(g_output, sizeof g_output, "%s", cfg->display.output);
    hal_display_set_ui_depth(!strcmp(cfg->display.ui_format, "argb1555") ? 16 : 32);
    if (hal_init(SCREEN_W, SCREEN_H, &out) < 0) {
        vg_log("platform init failed");
        wdog_stop(1);
        logs_stop();
        log_to_syslog_stop();
        return 1;
    }
    /* the decoder engine's measured rate: a playback of more than it keeps
     * up with plays keyframes, and says so (playback.h) */
    {
        const hal_mem_budget_t *rb = hal_mem_budget();
        if (rb) play_set_rate(rb->dec_pic_us, rb->dec_mpx_us, rb->dec_busy_pct);
    }
    /* no display after all (the boot's video memory layout has none) */
    if (!hal_caps()->display && g_display != HAL_DISP_NONE && hal_mem_budget()) {
        g_display = HAL_DISP_NONE;
        frontend_no_display();
    }
    const hal_caps_t *caps = hal_caps();
#ifdef VIGIL_HAVE_USERS
    backup_set_platform(caps->name);
#endif
    apply_output_adj(&cfg->display, 1);
    vg_log("platform %s: display %s, decoder %s, capture inputs %d; %d camera(s)",
           caps->name, caps->display ? "yes" : "no", caps->decoder ? "yes" : "no",
           caps->capture, cfg->n_cameras);

    vg_rect_t tiles[CHANNEL_MAX];
    frontend_tiles(tiles, CHANNEL_MAX);
    mgmt_mode_cams_from(cams_streams);
    channels_set_screen(SCREEN_W, SCREEN_H);
    channels_set_aspect(video_aspect(cfg->display.video_aspect));
    int rc = 1;
    vigil_config_t *running = &g_run;   /* channels_config_t points into it */
    g_applied_gen = config_get(running);
    channels_config_t cc;
    config_to_channels(running, &cc);
    apply_sched(running);
    rec_sched_set_post((unsigned)running->record.post_s);
    apply_qos(running);
    apply_store(running);
    onvif_ev_set_self_port(running->onvif_server.enabled ? running->onvif_server.port : 0);
    if (cam_events_start() < 0) vg_log("camera events: cannot start the ticker; a pulse's stop comes late");
    if (alarm_feed_start() < 0) vg_log("logs: no room to subscribe to the camera events; not in the alarm log");
    if (ai_img_start() < 0) vg_log("event images: cannot start the writer; no AI pictures kept");
    if (activity_start() < 0) vg_log("activity: cannot start the writer; no heatmap kept");
    /* The detections worth learning from, sent to the OpenIPC Club when
     * samples.enabled (docs/samples.md): read from that share. */
    samples_relay_start();
    if (channels_start(&cc, caps->display ? tiles : NULL) == 0) {
        config_mark_applied(g_applied_gen);
        /* Backups read the recording store, and wait while its writer is busy. */
        bak_set_source(bak_rec_source());
        mgmt_backup_set_pace(bak_rec_pace);
        mgmt_backup_set_kept(bak_rec_kept);
        mgmt_backup_set_recorded(bak_rec_holds);
        /* Snapshots and event clips to the FTP shares, the clips read as a backup reads them. */
        nas_up_apply(running);
        if (nas_up_start(bak_rec_source()) < 0) vg_log("ftp: cannot start the uploader; nothing goes to FTP");
        static const plugin_hooks_t plugin_hooks = { plugin_take, netip_server_drop, netip_server_port,
                                                      netip_server_recheck, netip_server_serial };
        mgmt_plugin_hooks(&plugin_hooks);
        if (mgmt_start() < 0) vg_log("mgmt: cannot start its threads; the management pages will not act");
        mgmt_fw_quiet_hook(1);
        disc_set_max_channels(caps->max_channels);
        if (snapshot_start() < 0) vg_log("snapshots: cannot start the worker; none on events or from the screen");
        api_set_snapshots(&g_snap_ops);
        api_set_stats(status_json);
        api_set_buzzer(app_buzzer);
        api_set_thumb(rec_thumb_get);
        api_set_frame(rec_thumb_frame);
        /* the lost-things search decodes recordings where the platform
         * decodes a picture on the side (docs/recording.md "Lost things") */
        if (caps->dec_still) lost_job_set_sampler(lost_src_sample);
        api_set_outputs(app_alarm_outs);
#ifdef VIGIL_JPEG_DEC
        api_set_jpeg_dec(jpeg_dec_xrgb);
        rec_thumb_set_dec(jpeg_dec_xrgb);
        api_set_small(rec_thumb_small);
#endif
        {
            vg_mode_t dm[API_DISPLAY_MODES];
            char names[API_DISPLAY_MODES][40];
            const char *np[API_DISPLAY_MODES];
            int n = hal_display_modes(dm, API_DISPLAY_MODES);
            for (int i = 0; i < n; ++i) {
                snprintf(names[i], sizeof names[i], "%ux%u@%u", dm[i].w, dm[i].h, dm[i].hz);
                np[i] = names[i];
            }
            api_set_display_modes(np, n);
        }
        api_set_display(disp_api_ops());
        api_set_cam_tools(&cam_tools);
        char ptz_path[256];
        ptz_names_path(ptz_path, sizeof ptz_path);
        ptz_start(ptz_path);
        apply_ptz(running);
        if (analog_start(&k_analog_ops) < 0) vg_log("analog: cannot start its worker; no UTC control or picture");
        apply_analog(running);
        apply_talk(running);
        apply_detect(running);
        cs_set_reconnect(channels_reconnect);
        apply_camset(running);
        if (telegram_start() < 0) vg_log("telegram: cannot start its worker; no alarm goes to Telegram");
        if (hooks_start() < 0) vg_log("webhook: cannot start its worker; no alarm goes to a webhook");
        alarm_set_ops(&k_alarm_ops);
        alarm_apply(running);
        if (alarm_start() < 0) vg_log("alarm: cannot start its worker; the alarm rules do nothing");
        models_apply(running);
        loiter_apply(running);
        recdet_apply(running);
        recdet_on_face(snapshot_face);  /* a face's frame and crop to the images share */
        recdet_on_object(snapshot_object);  /* a person's, a vehicle's picture to the images share */
        if (recdet_start() < 0) vg_log("recorder detection: cannot start its thread; Recorder events find nothing");
        tile_motion_start();            /* without an engine: the Heatmap's motion from the tiles */
        api_start();                    /* failing to start it is logged, not fatal */
        web_start();                    /* the same */
        onvif_start();                  /* the same */
        netip_server_start(&running->netip_server, caps->name);     /* the same */
        rtsp_server_start();            /* the same */
        rtmp_push_apply(running);       /* the pushes to RTMP servers (docs/rtmp.md) */
        apply_zero(running);
        /* The split again where the zero channel's stream counts in it
         * (the check at start could not count it): after apply_zero, which
         * says whether it does. */
        {
            hal_mode_budget_t tmpb;
            chmode_zero_t z;
            const hal_mode_budget_t *bb = chmode_budget(caps, CHANNEL_MAX, &tmpb);
            /* the exact split here wherever the check at start only
             * raised the least (the stream set, whether or not it runs) */
            if (bb->split == HAL_SPLIT_MODE && (zero_stream_wanted(&z) || running->zero_channel.stream))
                mgmt_mode_auto_start(bb, NULL, running->mode.auto_split);
        }
        /* The cameras' sound, one at a time, where the board plays sound
         * (or into a WAV file, -a CH:WAV). */
        if ((caps->audio_out || audio_wav) && audio_out_start(audio_wav) < 0) vg_log("audio: cannot start its thread");
        if (audio_ch > 0) audio_out_select(audio_ch - 1);
        health_del(start_hb);
        start_hb = -1;
        rc = frontend_run(run_secs, &g_stop, apply_config) < 0 ? 1 : 0;
        /* A reboot vigild asked for (the UI, the API, the schedule) keeps
         * the watchdog fed through the stop, then counting (wdog_stop):
         * a reboot that hangs is finished by it. Any other stop
         * (S95vigil stop, sysupgrade, a shutdown) disarms it now, so that
         * nothing that follows -- a flash, a halt -- is reset under it. */
        if (mgmt_power_pending() == MGMT_POWER_REBOOT) wdog_stopping();
        else wdog_disarm(mgmt_power_pending() == MGMT_POWER_NONE ? "vigild stopping" : "shutdown or reset");
        audio_out_stop();
        /* Stopped by sysupgrade (S95vigil stop) under an upgrade: the
         * screen's last picture says "do not power off" until the board
         * reboots, so the display is left on. */
        if (mgmt_fw_keep_screen()) {
            vg_log("stopping for the firmware upgrade: the screen stays as it is");
            hal_keep_screen();
        }
        mgmt_fw_quiet_hook(0);
        stop_zero();
        rtmp_push_stop();
        rtsp_server_stop();
        netip_server_stop();
        onvif_stop();
        web_stop();
        api_stop();
        lost_job_stop();                /* after the API: none started anew; it decodes on the side */
        tile_motion_stop();
        recdet_stop();                  /* before the alarms: it reports into them */
        alarm_stop();
        telegram_stop();                /* after the alarms: nothing new is queued */
        hooks_stop();
        ptz_shutdown();                 /* every move stopped before the channels go */
        analog_stop();
        talk_local_shutdown();
        talk_shutdown();                /* every camera told to stop talking */
        det_shutdown();
        cam_io_shutdown();
        cm_shutdown();
        cs_shutdown();
        snapshot_stop();
        nas_up_stop();                  /* before the store goes: a clip may be reading it */
        disc_shutdown();
        mgmt_stop();
        channels_stop();
    }
    samples_relay_stop();
    ai_img_stop();                      /* the pictures queued written out */
    activity_stop();                    /* the counts held written out */
    rec_store_shutdown();               /* the open chunks closed, the index saved */
    alarm_feed_stop();
    cam_events_stop();
    hw_jpeg_stop();                     /* no VENC call once the platform goes */
    hal_shutdown();
    if (mgmt_power_pending() == MGMT_POWER_NONE) oplog_push("", "system", "stop", NULL);
    logs_stop();                        /* written out: the disk, the flash copies */
    vg_log("stopped");
    /* Reboot or shutdown asked for (UI, API): after the clean stop. */
    health_del(start_hb);
    wdog_stop(mgmt_power_pending() != MGMT_POWER_REBOOT);
    if (mgmt_power_pending() != MGMT_POWER_NONE) mgmt_power_run(mgmt_power_pending());
    log_to_syslog_stop();
    return rc;
}
