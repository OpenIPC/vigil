/* SPDX-License-Identifier: GPL-3.0-or-later */
/* mgmt_fw.c — the firmware upgrade and the online check (mgmt.h,
 * "firmware upgrade"; docs/management.md). */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "channel.h"
#include "config.h"
#include "events.h"
#include "log.h"
#include "logs.h"
#include "mgmt.h"
#include "sys.h"
#include "sys_fwup.h"
#include "sys_scan.h"
#include "rec_place.h"
#include "rec_store.h"
#include "vg_thread.h"
#include <sys/statvfs.h>

#define FW_UPLOAD    FW_DIR "/upload.tgz"
#define FW_DOWNLOAD  FW_DIR "/download.tgz"
#define FW_DISK_DIR  "vigil-fwup"           /* beside the recordings: a download kept out of RAM */
#define FW_MANIFEST  FW_DIR "/manifest.flat"
#define FW_CHECKED   FW_DIR "/manifest.check"
#define FW_CURL_LOG  FW_DIR "/curl.log"
#define FW_CHK_LOG   FW_DIR "/check.log"
#define FW_SU_LOG    FW_DIR "/sysupgrade.log"
#define FW_STATE     FW_DIR "/state"
#define FW_MARKER    "/etc/vigil.upgrade"
#define SYSUPGRADE   "/usr/sbin/sysupgrade"
#define QUIET_WAIT_MS 5000
#define HANDOVER_MS  700

static pthread_mutex_t  L = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t   C = PTHREAD_COND_INITIALIZER;
static mgmt_fw_status_t g_st;
static mgmt_fw_online_t g_on;
static char             g_path[192];        /* FILE: the archive (under the root) */
static int              g_confirmed, g_cancel, g_stop;
static pid_t            g_child, g_chk_child;   /* the curls being watched */
static int              g_threads;          /* fw and check threads alive */
static int              g_quiet, g_quiet_ack, g_quiet_hooked;
static int              g_handed;           /* sysupgrade started */
/* An online download's archive: FW_DOWNLOAD (under the root), or a file
 * on the recording disk (absolute, as the store's own paths). */
static char             g_dl[512];
static int              g_dl_disk;
static int              g_held;             /* recording held off record.path */
/* Who confirmed the upgrade (the operation log's actor on that thread):
 * the flash and its outcome happen on the job's thread, logged as theirs. */
static char             g_by_user[64], g_by_src[24];

/* The upgrade's changes, in order (mgmt_fw_change_next): a copy of the
 * status each time its state moves, so a state that lasts
 * a moment (a damaged upload failed, then dismissed; ready, then
 * confirmed) still reaches the WebSocket. One entry per state: while the
 * state stays, its entry is kept up to date. Every release of L records it
 * (unlock(), and before each wait on C), so no reader of the status sees
 * a state the queue has not. */
static mgmt_fw_status_t g_chg[FW_CHANGES];
static unsigned long long g_chg_head;        /* changes recorded so far */

/* Copy, cut to fit. A loop, not strnlen(s, n - 1): the source is often
 * the smaller buffer, and a bound past its end is what _FORTIFY_SOURCE's
 * strnlen check aborts on (gcc -O2 warns of it, -Wstringop-overread). */
static void cp(char *d, size_t n, const char *s)
{
    size_t l = 0;
    if (s)
        while (l + 1 < n && s[l]) ++l;
    if (l) memcpy(d, s, l);
    d[l] = 0;
}
#define CP(dst, src) cp((dst), sizeof(dst), (src))

const char *mgmt_fw_state_name(mgmt_fw_state_t s)
{
    static const char *const N[] = { "idle", "receiving", "downloading", "verifying", "ready", "stopping",
                                     "flashing", "failed", "cancelled", "done" };
    return s <= FWU_DONE ? N[s] : "idle";
}

static int active(mgmt_fw_state_t s) { return s >= FWU_RECEIVING && s <= FWU_FLASHING; }

/* Caller holds L. */
static void changed(void)
{
    mgmt_fw_status_t *last = g_chg_head ? &g_chg[(g_chg_head - 1) % FW_CHANGES] : NULL;
    if (last ? last->state == g_st.state : g_st.state == FWU_IDLE) {
        /* The same state: its entry follows the progress, for a reader
         * that has not taken it yet (its message, its percent). */
        if (last) *last = g_st;
        return;
    }
    g_chg[g_chg_head % FW_CHANGES] = g_st;
    ++g_chg_head;
}

static void unlock(void)
{
    changed();
    pthread_mutex_unlock(&L);
}

unsigned long long mgmt_fw_changes(void)
{
    pthread_mutex_lock(&L);
    unsigned long long h = g_chg_head;
    pthread_mutex_unlock(&L);
    return h;
}

int mgmt_fw_change_next(unsigned long long *cursor, mgmt_fw_status_t *st, unsigned *missed)
{
    pthread_mutex_lock(&L);
    unsigned long long c = *cursor, lost = 0;
    if (c > g_chg_head) c = g_chg_head;     /* not one of ours: from now on */
    if (g_chg_head - c > FW_CHANGES) {
        lost = g_chg_head - FW_CHANGES - c;
        c = g_chg_head - FW_CHANGES;
    }
    int got = c < g_chg_head;
    if (got) *st = g_chg[c++ % FW_CHANGES];
    *cursor = c;
    pthread_mutex_unlock(&L);
    if (missed) *missed = (unsigned)lost;
    return got;
}

void mgmt_fw_status(mgmt_fw_status_t *st)
{
    pthread_mutex_lock(&L);
    *st = g_st;
    unlock();
}

void mgmt_fw_online(mgmt_fw_online_t *o)
{
    pthread_mutex_lock(&L);
    *o = g_on;
    unlock();
}

/* Caller holds L. */
static void step(mgmt_fw_state_t s, int pct, const char *stage)
{
    g_st.state = s;
    if (pct >= 0) g_st.percent = pct;
    if (stage) CP(g_st.stage, stage);
}

static void rm(const char *rel)
{
    char p[512];
    unlink(sys_path(p, sizeof p, rel));
}

/* What this upgrade put in RAM, gone (an archive on a disk is not ours). */
static void cleanup(void)
{
    rm(FW_UPLOAD);
    rm(FW_DOWNLOAD);
    rm(FW_MANIFEST);
    rm(FW_CURL_LOG);
    if (g_dl_disk && g_dl[0]) unlink(g_dl);
}

static void oplog_outcome(const char *outcome);
static void end(mgmt_fw_state_t s, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void end(mgmt_fw_state_t s, const char *fmt, ...)
{
    char msg[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&L);
    int confirmed = g_confirmed;
    g_st.state = s;
    CP(g_st.msg, msg);
    g_st.finished = time(NULL);
    unlock();
    cleanup();
    vg_log("mgmt: firmware upgrade %s: %s", mgmt_fw_state_name(s), msg);
    if (confirmed && s == FWU_FAILED) {
        char o[300];
        snprintf(o, sizeof o, "failed: %s", msg);
        oplog_outcome(o);
    }
    if (s == FWU_FAILED) events_push(0, "firmware upgrade failed");
}

/* "<from> -> <to>" for the operation log (caller holds L or owns g_st). */
static void route(char *out, size_t cap)
{
    snprintf(out, cap, "%.60s -> %.70s", g_st.from.id[0] ? g_st.from.id : "?",
             g_st.to_id[0] ? g_st.to_id : g_st.to[0] ? g_st.to : g_st.what[0] ? g_st.what : "?");
}

/* The upgrade's outcome in the operation log, once it was confirmed. */
static void oplog_outcome(const char *outcome)
{
    char r[160], d[400];
    pthread_mutex_lock(&L);
    route(r, sizeof r);
    unlock();
    snprintf(d, sizeof d, "%s: %.230s", r, outcome);
    oplog_push("", "system", "firmware_upgrade", d);
}

static void take_actor(void)
{
    oplog_actor_get(g_by_user, sizeof g_by_user, g_by_src, sizeof g_by_src, NULL, 0);
}

/* Another change that must not run under an upgrade: 1 and why. */
static int busy(char *err, size_t cap)
{
    char what[96];
    int pid = fw_lock_pid();
    if (pid) {
        snprintf(err, cap, "sysupgrade is already running (pid %d)", pid);
        return 1;
    }
    if (mgmt_disk_busy(what, sizeof what)) {
        snprintf(err, cap, "a disk change (%s) is under way", what);
        return 1;
    }
    if (scan_active(NULL) >= 0) {
        scan_status_t *st = malloc(sizeof *st);
        if (st) scan_status(st);
        snprintf(err, cap, "a surface scan of %.31s is under way: stop it first (Storage, Disk Maintenance)",
                 st ? st->disk : "a disk");
        free(st);
        return 1;
    }
    if (mgmt_net_pending(NULL, 0, NULL)) {
        snprintf(err, cap, "a network change waits for its confirmation");
        return 1;
    }
    return 0;
}

/* ---- watching a child --------------------------------------------------------------------- */

/* Run argv to its end, its output into `log`, `tick` every 100 ms (may be
 * NULL; non-zero: stop it). Its exit status; -2 when cancelled (killed),
 * -3 when stopped by `tick`; -1 when it could not start. `*slot` holds
 * its pid meanwhile, for a cancel to kill. */
static int watch(const char *const *argv, const char *log, pid_t *slot, int use_cancel, int (*tick)(void))
{
    pid_t pid = sys_ops()->spawn(argv, log);
    if (pid < 0) return -1;
    pthread_mutex_lock(&L);
    *slot = pid;
    unlock();
    int status = 0, killed = 0;
    for (;;) {
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid || (w < 0 && errno != EINTR)) break;
        pthread_mutex_lock(&L);
        int stop = g_stop || (use_cancel && g_cancel);
        unlock();
        int enough = !killed && tick && tick();
        if ((stop || enough) && !killed) {
            kill(-pid, SIGTERM);
            kill(pid, SIGTERM);
            killed = stop ? 1 : 2;
        }
        usleep(100 * 1000);
    }
    pthread_mutex_lock(&L);
    *slot = 0;
    unlock();
    if (killed) return killed == 2 ? -3 : -2;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
}

/* curl's failure in words, from its exit status and what it said. */
static void curl_error(int rc, const char *log, char *err, size_t cap)
{
    char said[256] = "";
    if (sys_read(log, said, sizeof said) > 0) {
        said[strcspn(said, "\n")] = 0;
        sys_trim(said);
    }
    /* a static address without a DNS server leaves no resolv.conf at all */
    char rc_buf[512];
    int no_dns = rc == 6 && (sys_read("/etc/resolv.conf", rc_buf, sizeof rc_buf) <= 0 || !strstr(rc_buf, "nameserver"));
    const char *w = no_dns ? "cannot resolve the server's name: no DNS server is set (Network, DNS)"
                  : rc == 6 ? "cannot resolve the server's name (DNS)"
                  : rc == 7 ? "cannot connect to the server"
                  : rc == 28 ? "the server did not answer in time"
                  : rc == 22 ? "the server answered with an error"
                  : rc == 35 ? "the secure connection failed"
                  : rc == 60 ? "the server's certificate could not be verified: is the clock right?"
                  : rc == 77 ? "cannot read the CA certificates (/etc/ssl/certs)"
                  : rc == 1 ? "the server sent it to an address that is not https://"
                  : rc == 127 ? "this firmware has no curl"
                  : NULL;
    if (w && said[0]) snprintf(err, cap, "%s (%.150s)", w, said);
    else if (w) snprintf(err, cap, "%s", w);
    else if (said[0]) snprintf(err, cap, "%.200s", said);
    else snprintf(err, cap, "curl failed (status %d)", rc);
}

/* The index a file MANIFEST_URL names: its archives may be files too. */
static int local_index(void)
{
    const char *m = getenv("MANIFEST_URL");
    return m && !strncmp(m, "file://", 7);
}

/* curl's --proto: TLS only (fw_url_ok); a redirect always to https://. */
static const char *protos(void) { return local_index() ? "=https,file" : "=https"; }

/* The manifest into `dest`, read for this build. 0, or -1 with `err`. */
/* The recording disk's directory for a download (made), absolute: 0 with
 * `out` and its free bytes, or -1 (no recording disk). */
static int disk_dir(char *out, size_t cap, long long *free_b)
{
    /* the store's paths are real ones: under a fake root (the tests) they
     * would be put under it twice by the readers' sys_path, so not used */
    char r[8];
    if (strcmp(sys_path(r, sizeof r, "/"), "/")) return -1;
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) return -1;
    config_get(c);
    char main_dir[192];
    const char *rp = c->record.path[0] || rec_store_main_dir(main_dir, sizeof main_dir) < 0 ? c->record.path : main_dir;
    int rc = rp[0] ? rec_place_beside(rp, c->record.allow_rootfs, FW_DISK_DIR, out, cap) : -1;
    free(c);
    struct statvfs v;
    if (rc < 0 || (mkdir(out, 0700) < 0 && errno != EEXIST) || statvfs(out, &v) < 0) return -1;
    *free_b = (long long)v.f_bavail * (long long)v.f_frsize;
    return 0;
}

static int fetch_index(const char *dest, const char *log, pid_t *slot, int use_cancel, char *url, size_t ucap,
                       fw_index_t *x, char *err, size_t cap)
{
    fw_build_t cur;
    fw_current(&cur);
    fw_manifest_url(&cur, url, ucap);
    if (!fw_url_ok(url, local_index())) {
        snprintf(err, cap, "%.100s: the manifest is fetched over https:// only", url);
        return -1;
    }
    if (!sys_have("curl")) {
        snprintf(err, cap, "this firmware has no curl to fetch the manifest with");
        return -1;
    }
    /* The manifest (2 MB and growing) on the recording disk when there is
     * one: in /tmp it is RAM, and on an 80 MB SigmaStar NVR those 2 MB were
     * what the OOM killer took vigild for. */
    char abs[512], ddir[400];
    long long dfree;
    int on_disk = disk_dir(ddir, sizeof ddir, &dfree) == 0 && dfree > (64ll << 20);
    if (on_disk) {
        snprintf(abs, sizeof abs, "%s/%s", ddir, strrchr(dest, '/') ? strrchr(dest, '/') + 1 : dest);
        dest = abs;                     /* absolute: the store's own paths are */
    } else {
        sys_path(abs, sizeof abs, dest);
    }
    const char *argv[] = { "curl", "-s", "-S", "-f", "-L", "--proto", protos(), "--proto-redir", "=https",
                           "--connect-timeout", "20", "-m", "120", "-o", abs, url, NULL };
    int rc = watch(argv, log, slot, use_cancel, NULL);
    if (rc != 0) {
        if (rc == -2) snprintf(err, cap, "cancelled");
        else if (rc == -1) snprintf(err, cap, "cannot run curl: %s", strerror(errno));
        else curl_error(rc, log, err, cap);
        unlink(abs);
        rm(log);
        return -1;
    }
    rm(log);
    int r = fw_manifest_read(dest, &cur, x, err, cap);
    unlink(abs);
    return r;
}

/* ---- the online check ----------------------------------------------------------------------------- */

static void *check_main(void *arg)
{
    vg_thread_name("fw-check");
    (void)arg;
    fw_index_t *x = malloc(sizeof *x);
    char err[200] = "", url[160] = "";
    int rc = x ? fetch_index(FW_CHECKED, FW_CHK_LOG, &g_chk_child, 0, url, sizeof url, x, err, sizeof err) : -1;
    if (!x) snprintf(err, sizeof err, "out of memory");
    pthread_mutex_lock(&L);
    g_on.running = 0;
    g_on.checked = time(NULL);
    g_on.ok = rc == 0;
    CP(g_on.error, err);
    CP(g_on.url, url);
    if (rc == 0) g_on.index = *x;
    else memset(&g_on.index, 0, sizeof g_on.index);
    --g_threads;
    pthread_cond_broadcast(&C);
    unlock();
    if (rc == 0) vg_log("mgmt: firmware: %d build(s) for %s online, nightly %s%s", x->n, x->key,
                        x->nightly[0] ? x->nightly : "-",
                        x->to_ultimate ? " (no lite image is published for this SoC any more: its ultimate)" : "");
    else vg_log("mgmt: firmware: online check: %s", err);
    free(x);
    return NULL;
}

static int thread(void *(*fn)(void *))
{
    pthread_t th;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    int rc = pthread_create(&th, &at, fn, NULL);
    pthread_attr_destroy(&at);
    return rc;
}

int mgmt_fw_check(char *err, size_t cap)
{
    err[0] = 0;
    if (!sys_managed()) return MGMT_EUNMANAGED;
    char d[512];
    mkdir(sys_path(d, sizeof d, FW_DIR), 0700);
    pthread_mutex_lock(&L);
    if (g_on.running) {
        unlock();
        return MGMT_OK;
    }
    g_on.running = 1;
    ++g_threads;
    unlock();
    if (thread(check_main) != 0) {
        pthread_mutex_lock(&L);
        g_on.running = 0;
        --g_threads;
        unlock();
        snprintf(err, cap, "cannot start the check");
        return MGMT_EFAIL;
    }
    return MGMT_OK;
}

/* ---- the upgrade -------------------------------------------------------------------------------------- */

static void kv_write(const char *path, const mgmt_fw_status_t *s)
{
    char buf[1024], err[200];
    int n = snprintf(buf, sizeof buf, "source=%d\nwhat=%s\nwipe=%d\nfrom=%s\nto=%s\nto_id=%s\nstarted=%lld\n",
                     s->source, s->what, s->wipe, s->from.id, s->to, s->to_id, (long long)s->started);
    if (sys_write(path, buf, (size_t)n, 0600, err, sizeof err) < 0) vg_log("mgmt: firmware upgrade: %s", err);
}

/* `key`'s value in a kv_write file's text. */
static void kv_get(const char *text, const char *key, char *out, size_t cap)
{
    out[0] = 0;
    size_t k = strlen(key);
    for (const char *l = text; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL) {
        if (strncmp(l, key, k) || l[k] != '=') continue;
        const char *v = l + k + 1;
        size_t n = strcspn(v, "\n");
        cp(out, n + 1 < cap ? n + 1 : cap, v);
        return;
    }
}

static unsigned long long file_size(const char *rel)
{
    char p[512];
    struct stat st;
    return stat(sys_path(p, sizeof p, rel), &st) == 0 ? (unsigned long long)st.st_size : 0;
}

static unsigned long long g_dl_max;          /* the download's limit (the fw thread's) */

/* The bytes so far; non-zero once past the limit (a curl without
 * --max-filesize's check during the transfer, or a server that does not
 * say the length first). */
static int download_tick(void)
{
    struct stat fs;
    unsigned long long n = g_dl[0] && stat(g_dl, &fs) == 0 ? (unsigned long long)fs.st_size : 0;
    pthread_mutex_lock(&L);
    g_st.bytes = n;
    if (g_st.total) g_st.percent = (int)(n * 40 / g_st.total > 40 ? 40 : n * 40 / g_st.total);
    unlock();
    return g_dl_max && n > g_dl_max;
}

static int knows_vigil(const char *prog);

/* Does this firmware's sysupgrade take --vigil (and so stop vigild when
 * the unpack is short of memory)? */
static int su_vigil(void)
{
    char prog[512];
    return knows_vigil(sys_path(prog, sizeof prog, SYSUPGRADE));
}

/* Enough RAM for an archive of `size` bytes, in /tmp (`in_tmp`) or on a
 * disk, and sysupgrade's unpack of it: 0, or -1 with `err`. */
static int room_for(unsigned long long size, int in_tmp, char *err, size_t cap)
{
    int on_disk;
    return fw_dl_place(size, in_tmp ? -1 : (long long)(size + FW_DISK_SPARE), fw_fs_free(FW_DIR), fw_mem_available(),
                       fw_self_rss(), su_vigil(), &on_disk, err, cap)
               ? 0
               : -1;
}


/* The build asked for, downloaded into FW_DOWNLOAD. 0, or -1 (ended). */
static int download(const char *what)
{
    fw_index_t *x = malloc(sizeof *x);
    char err[256], url[160];
    if (!x) {
        end(FWU_FAILED, "out of memory");
        return -1;
    }
    pthread_mutex_lock(&L);
    step(FWU_DOWNLOADING, 0, "looking the build up");
    unlock();
    if (fetch_index(FW_MANIFEST, FW_CURL_LOG, &g_child, 1, url, sizeof url, x, err, sizeof err) < 0) {
        free(x);
        if (!strcmp(err, "cancelled")) end(FWU_CANCELLED, "cancelled");
        else end(FWU_FAILED, "the manifest: %s", err);
        return -1;
    }
    const fw_offer_t *o = fw_index_pick(x, what);
    if (!o) {
        int chan = !strcmp(what, "nightly") || !strcmp(what, "latest");
        if (!x->n) end(FWU_FAILED, "the manifest has no builds for %s yet", x->key);
        else end(FWU_FAILED, chan ? "the %s channel has no build for %s" : "%s is not one of %s's builds", what,
                 x->key);
        free(x);
        return -1;
    }
    fw_offer_t off = *o;
    free(x);
    if (!fw_url_ok(off.url, local_index())) {
        end(FWU_FAILED, "the manifest gives %.100s for %.60s: refused, the firmware is fetched over https:// only",
            off.url, off.id);
        return -1;
    }
    /* The archive to the recording disk when it has room, else /tmp:
     * there it is RAM beside the image sysupgrade unpacks (#2425). */
    char ddir[400];
    long long dfree = -1;
    int have_disk = off.size && disk_dir(ddir, sizeof ddir, &dfree) == 0;
    int on_disk = 0;
    if (have_disk) {
        /* a download of the free space before: the old archive's room is free */
        char old[512];
        snprintf(old, sizeof old, "%s/download.tgz", ddir);
        struct stat os;
        if (stat(old, &os) == 0) {
            dfree += os.st_size;
            unlink(old);
        }
    }
    if (!fw_dl_place(off.size, have_disk ? dfree : -1, fw_fs_free(FW_DIR), fw_mem_available(), fw_self_rss(), su_vigil(),
                     &on_disk, err, sizeof err)) {
        end(FWU_FAILED, "%s", err);
        return -1;
    }
    if (on_disk) snprintf(g_dl, sizeof g_dl, "%s/download.tgz", ddir);
    else sys_path(g_dl, sizeof g_dl, FW_DOWNLOAD);
    g_dl_disk = on_disk;
    /* The most it may be: the manifest's size (room_for found room for
     * it), else FW_MAX_BYTES (an upload's limit too) within the room /tmp
     * and RAM have. A server
     * that sends more is stopped there, before /tmp (RAM) is full. */
    unsigned long long max = off.size;
    if (!max) {
        sys_path(g_dl, sizeof g_dl, FW_DOWNLOAD);
        g_dl_disk = 0;
        long long mem = fw_mem_available(), tmp = fw_fs_free(FW_DIR);
        unsigned long long in_tmp = tmp > (1ll << 20) ? (unsigned long long)tmp - (1ull << 20) : 0;
        unsigned long long in_ram = mem > (long long)(8ull << 20) ? ((unsigned long long)mem - (8ull << 20)) / 2 : 0;
        max = FW_MAX_BYTES;
        if (tmp >= 0 && in_tmp < max) max = in_tmp;
        if (mem >= 0 && in_ram < max) max = in_ram;
        if (!max) {
            end(FWU_FAILED, "no room in RAM (/tmp) for a download");
            return -1;
        }
    }
    g_dl_max = max;
    char maxs[24];
    snprintf(maxs, sizeof maxs, "%llu", max);
    pthread_mutex_lock(&L);
    g_st.total = off.size;
    g_st.size = off.size;
    CP(g_st.to_id, off.id);
    CP(g_st.to, off.id);
    char stage[96];
    snprintf(stage, sizeof stage, "downloading %.60s", off.id);
    step(FWU_DOWNLOADING, 0, stage);
    unlock();
    vg_log("mgmt: firmware upgrade: downloading %s (%llu bytes) from %s to %s", off.id, off.size, off.url,
           on_disk ? "the recording disk" : "/tmp (RAM)");
    char abs[512];
    snprintf(abs, sizeof abs, "%s", g_dl);
    /* Given up only once the transfer stalls, as sysupgrade's own
     * download: a slow link still finishes. */
    const char *argv[] = { "curl", "-s", "-S", "-f", "-L", "--proto", protos(), "--proto-redir", "=https",
                           "--max-filesize", maxs, "--connect-timeout", "30", "--speed-limit", "1024",
                           "--speed-time", "60", "-m", "1800", "-o", abs, off.url, NULL };
    int rc = watch(argv, FW_CURL_LOG, &g_child, 1, download_tick);
    download_tick();
    g_dl_max = 0;
    if (rc == -2) {
        end(FWU_CANCELLED, "cancelled");
        return -1;
    }
    if (rc == -3 || rc == 63) {             /* 63: curl's --max-filesize */
        end(FWU_FAILED, "the download: the server sends more than the %llu bytes %s: stopped", max,
            off.size ? "the manifest says" : "an archive may be here");
        return -1;
    }
    if (rc != 0) {
        if (rc == -1) snprintf(err, sizeof err, "cannot run curl: %s", strerror(errno));
        else curl_error(rc, FW_CURL_LOG, err, sizeof err);
        end(FWU_FAILED, "the download: %s", err);
        return -1;
    }
    rm(FW_CURL_LOG);
    struct stat ds;
    unsigned long long got = stat(g_dl, &ds) == 0 ? (unsigned long long)ds.st_size : 0;
    if (off.size && got != off.size) {
        end(FWU_FAILED, "the download is %llu bytes, the manifest says %llu", got, off.size);
        return -1;
    }
    return 0;
}

static int cancelled(void)
{
    pthread_mutex_lock(&L);
    int c = g_cancel || g_stop;
    unlock();
    if (c) end(FWU_CANCELLED, "cancelled");
    return c;
}

/* The archive at `path` checked; the status says from -> to. */
static int verify(const char *path)
{
    fw_archive_t *a = calloc(1, sizeof *a);
    char err[256];
    if (!a) {
        end(FWU_FAILED, "out of memory");
        return -1;
    }
    pthread_mutex_lock(&L);
    step(FWU_VERIFYING, 40, "reading the archive");
    char soc[24];
    CP(soc, g_st.from.soc);
    unlock();
    if (fw_archive_list(path, soc, a, err, sizeof err) < 0) {
        free(a);
        end(FWU_FAILED, "%s", err);
        return -1;
    }
    if (cancelled()) {
        free(a);
        return -1;
    }
    pthread_mutex_lock(&L);
    step(FWU_VERIFYING, 44, "checking the checksums");
    unlock();
    if (fw_archive_check(path, a, err, sizeof err) < 0) {
        free(a);
        end(FWU_FAILED, "%s", err);
        return -1;
    }
    pthread_mutex_lock(&L);
    g_st.size = a->n == 1 ? a->img[0].size : a->img[0].size + a->img[1].size;
    CP(g_st.kernel, a->kernel);
    g_st.kernel_time = a->kernel_time;
    CP(g_st.note, a->to_note);
    if (a->to.id[0]) {
        CP(g_st.to_id, a->to.id);
        if (a->to.version[0]) snprintf(g_st.to, sizeof g_st.to, "%.40s (%.48s)", a->to.id, a->to.version);
        else CP(g_st.to, a->to.id);
    }
    step(FWU_VERIFYING, 50, "checked");
    unlock();
    vg_log("mgmt: firmware upgrade: %s checked: %s, kernel %s, rootfs %s", path, a->img[0].name,
           a->kernel[0] ? a->kernel : "?", a->to.id[0] ? a->to.id : a->to_note);
    free(a);
    return cancelled() ? -1 : 0;
}

/* Back to running, after a refusal while vigild still runs. */
static void release(void)
{
    pthread_mutex_lock(&L);
    int held = g_held;
    g_held = 0;
    g_quiet = 0;
    g_handed = 0;
    unlock();
    if (held) channels_rec_release();
    rm(FW_STATE);
    rm(FW_MARKER);
}

/* sysupgrade's refusals mostly say so themselves. */
static int said_unwritten(const char *s) { return strstr(s, "othing was written") != NULL; }

static void flash_tick(fw_su_t *su)
{
    memset(su, 0, sizeof *su);
    su->write_pct = -1;
    fw_su_log(FW_SU_LOG, su);
    pthread_mutex_lock(&L);
    g_st.su_stage = su->stage;
    g_st.written = su->wrote;
    int pct = 55 + su->percent * 45 / 100;
    if (pct > g_st.percent) g_st.percent = pct;
    if (su->stage > FW_SU_NONE) {
        char s[96];
        if (su->write_pct >= 0 && su->stage >= FW_SU_KERNEL && su->stage <= FW_SU_ROOTFS)
            snprintf(s, sizeof s, "%s (%d%%)", fw_su_stage_name(su->stage), su->write_pct);
        else snprintf(s, sizeof s, "%s", fw_su_stage_name(su->stage));
        CP(g_st.stage, s);
    }
    if (su->text[0]) CP(g_st.msg, su->text);
    unlock();
}

/* Whether the sysupgrade at `prog` (absolute) takes --vigil. */
static int knows_vigil(const char *prog)
{
    FILE *f = fopen(prog, "r");
    if (!f) return 0;
    char line[512];
    int yes = 0;
    while (!yes && fgets(line, sizeof line, f)) yes = strstr(line, "--vigil)") != NULL;
    fclose(f);
    return yes;
}

/* Hand over to sysupgrade. Returns when it ended (vigild still up) or
 * vigild is stopping. */
static void flash(const char *path)
{
    char err[256];
    if (busy(err, sizeof err)) {
        end(FWU_FAILED, "%s", err);
        return;
    }
    pthread_mutex_lock(&L);
    step(FWU_STOPPING, 52, "stopping recording and the servers");
    g_quiet = 1;
    g_quiet_ack = 0;
    if (g_quiet_hooked) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += QUIET_WAIT_MS / 1000;
        changed();
        while (!g_quiet_ack && !g_stop)
            if (pthread_cond_timedwait(&C, &L, &ts) == ETIMEDOUT) break;
    }
    unlock();
    /* The recordings closed and on the disk before anything else: the
     * hold takes the recording pool at record.path (rec_store_hold: the
     * queue written out, every chunk closed, the index saved, the pool
     * unmounted) and any segment a channel still writes; sync() then puts
     * it all on the disk. A pool that does not let go within 5 s is closed
     * again by vigild's own stop (rec_store_shutdown) when sysupgrade
     * stops it. */
    vigil_config_t *c = malloc(sizeof *c);
    if (c) {
        config_get(c);
        /* With recording targets, every one of them ("/"). */
        const char *hd = c->n_rec_targets ? "/" : c->record.path;
        if (hd[0]) {
            int open = channels_rec_hold(hd, 5000);
            pthread_mutex_lock(&L);
            g_held = 1;
            unlock();
            vg_log("mgmt: firmware upgrade: recording held off %s%s", hd,
                   open ? " (still open after 5 s)" : ": closed, its index saved");
        }
        free(c);
    }
    sync();

    char abs[512], arg[540];
    sys_path(abs, sizeof abs, path);
    snprintf(arg, sizeof arg, "--archive=%s", abs);
    char prog[512];
    sys_path(prog, sizeof prog, SYSUPGRADE);
    pthread_mutex_lock(&L);
    int wipe = g_st.wipe;
    mgmt_fw_status_t snap = g_st;
    unlock();
    /* What a vigild after this one needs to tell the user: in RAM for a
     * refusal (sysupgrade starts vigild again), on the overlay for the
     * reboot (carried over with the settings, unless -n). */
    kv_write(FW_STATE, &snap);
    if (!wipe) kv_write(FW_MARKER, &snap);
    sync();
    /* A sysupgrade that knows --vigil keeps vigild running until just
     * before the flash, as --web keeps majestic (docs/management.md): the
     * screen then shows its unpack and checks too. */
    const char *argv[4] = { prog, arg, NULL, NULL };
    int k = 2;
    if (wipe) argv[k++] = "-n";
    if (knows_vigil(prog)) argv[k++] = "--vigil";
    pthread_mutex_lock(&L);
    step(FWU_FLASHING, 55, "starting sysupgrade");
    g_st.msg[0] = 0;
    g_handed = 1;
    unlock();
    vg_log("mgmt: firmware upgrade: sysupgrade %s%s (%s -> %s)", arg, wipe ? " -n" : "",
           snap.from.id[0] ? snap.from.id : "?", snap.to[0] ? snap.to : "?");
    {
        char r[160], d[200];
        pthread_mutex_lock(&L);
        route(r, sizeof r);
        unlock();
        snprintf(d, sizeof d, "%s%s", r, wipe ? ", settings reset" : "");
        oplog_push(g_by_user, g_by_src[0] ? g_by_src : NULL, "firmware_upgrade", d);
    }
    events_push(0, "firmware upgrade: do not power off");
    /* sysupgrade stops vigild within a second or two: the screen (a
     * refresh, a frame) and the pages (a WebSocket push) see the hand-over
     * first. */
    usleep(HANDOVER_MS * 1000);
    pid_t pid = sys_ops()->spawn(argv, FW_SU_LOG);
    if (pid < 0) {
        int e = errno;
        release();
        end(FWU_FAILED, "cannot start sysupgrade: %s", strerror(e));
        return;
    }
    fw_su_t su;
    int status = 0;
    for (;;) {
        usleep(200 * 1000);
        flash_tick(&su);
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid || (w < 0 && errno != EINTR)) break;
        pthread_mutex_lock(&L);
        int stop = g_stop;
        unlock();
        if (stop) return;               /* vigild ends: sysupgrade goes on alone */
    }
    flash_tick(&su);
    int rc = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
    if (rc == 0) {
        pthread_mutex_lock(&L);
        CP(g_st.msg, "sysupgrade has finished: the recorder restarts");
        unlock();
        vg_log("mgmt: firmware upgrade: sysupgrade finished");
        return;
    }
    const char *why = su.failed ? su.error : su.last[0] ? su.last : "sysupgrade gave up";
    int wrote = su.wrote;
    release();
    if (wrote) end(FWU_FAILED, "%.200s (the flash was written: the recorder reboots)", why);
    else end(FWU_FAILED, "%.200s%s", why, said_unwritten(why) ? "" : " Nothing was written.");
}

static void *fw_main(void *arg)
{
    vg_thread_name("fw-upgrade");
    (void)arg;
    pthread_mutex_lock(&L);
    int src = g_st.source;
    char what[192];
    CP(what, g_st.what);
    unlock();
    g_dl[0] = 0;
    g_dl_disk = 0;
    int ok = src != FWU_SRC_ONLINE || download(what) == 0;
    /* an online build's archive: in /tmp (under the root), or on the recording disk */
    const char *path = src == FWU_SRC_UPLOAD ? FW_UPLOAD : src != FWU_SRC_ONLINE ? g_path : g_dl_disk ? g_dl : FW_DOWNLOAD;
    if (ok) ok = verify(path) == 0;
    if (ok) {
        pthread_mutex_lock(&L);
        step(FWU_READY, 50, "ready");
        changed();
        while (!g_confirmed && !g_cancel && !g_stop) pthread_cond_wait(&C, &L);
        int go = g_confirmed && !g_cancel && !g_stop;
        unlock();
        if (go) flash(path);
        else end(FWU_CANCELLED, "cancelled");
    }
    pthread_mutex_lock(&L);
    --g_threads;
    pthread_cond_broadcast(&C);
    unlock();
    return NULL;
}

/* The checks every start makes; MGMT_OK or an error with `err`. Caller
 * does not hold L. */
static int may_start(char *err, size_t cap)
{
    if (!sys_managed()) return MGMT_EUNMANAGED;
    if (!sys_exists(SYSUPGRADE)) {
        snprintf(err, cap, "this firmware has no sysupgrade");
        return MGMT_EINVAL;
    }
    pthread_mutex_lock(&L);
    int a = active(g_st.state);
    unlock();
    if (a) {
        snprintf(err, cap, "an upgrade is already under way");
        return MGMT_EBUSY;
    }
    if (busy(err, cap)) return MGMT_EBUSY;
    return MGMT_OK;
}

/* A new upgrade's status (caller holds L). */
static void fresh(int source, const char *what, int wipe, int confirm)
{
    fw_build_t from = g_st.from;
    memset(&g_st, 0, sizeof g_st);
    g_st.from = from;
    g_st.source = source;
    CP(g_st.what, what);
    g_st.wipe = wipe != 0;
    g_st.started = time(NULL);
    g_confirmed = confirm != 0;
    g_cancel = 0;
    take_actor();
}

int mgmt_fw_start(int source, const char *what, int wipe, int confirm, char *err, size_t cap)
{
    err[0] = 0;
    int rc = may_start(err, cap);
    if (rc != MGMT_OK) return rc;
    if (!what || !*what) {
        snprintf(err, cap, source == FWU_SRC_FILE ? "which archive?" : "which build or channel?");
        return MGMT_EINVAL;
    }
    fw_build_t cur;
    fw_current(&cur);
    if (!cur.soc[0]) {
        snprintf(err, cap, "cannot tell this recorder's SoC (no BUILD_PLATFORM, no U-Boot soc)");
        return MGMT_EFAIL;
    }
    if (source == FWU_SRC_FILE) {
        size_t n = strlen(what);
        struct stat st;
        char p[512];
        if (strncmp(what, "/mnt/", 5) || strstr(what, "/../") || n < 5 || strcasecmp(what + n - 4, ".tgz") ||
            n >= sizeof g_path) {
            snprintf(err, cap, "an archive is a .tgz file on a disk under /mnt");
            return MGMT_EINVAL;
        }
        if (stat(sys_path(p, sizeof p, what), &st) < 0 || !S_ISREG(st.st_mode)) {
            snprintf(err, cap, "%s: %s", what, errno ? strerror(errno) : "not a file");
            return MGMT_EINVAL;
        }
        if (room_for((unsigned long long)st.st_size, 0, err, cap) < 0) return MGMT_EFAIL;
    } else if (source == FWU_SRC_ONLINE) {
        for (const char *c = what; *c; ++c)
            if (!isalnum((unsigned char)*c) && *c != '-' && *c != '_' && *c != '.') {
                snprintf(err, cap, "not a build id: %.64s", what);
                return MGMT_EINVAL;
            }
        if (!sys_have("curl")) {
            snprintf(err, cap, "this firmware has no curl to download with");
            return MGMT_EINVAL;
        }
    } else {
        snprintf(err, cap, "an upload starts with mgmt_fw_upload_begin");
        return MGMT_EINVAL;
    }
    char d[512];
    mkdir(sys_path(d, sizeof d, FW_DIR), 0700);
    pthread_mutex_lock(&L);
    if (active(g_st.state)) {
        unlock();
        snprintf(err, cap, "an upgrade is already under way");
        return MGMT_EBUSY;
    }
    fresh(source, what, wipe, confirm);
    fw_current(&g_st.from);
    if (source == FWU_SRC_FILE) CP(g_path, what);
    step(source == FWU_SRC_ONLINE ? FWU_DOWNLOADING : FWU_VERIFYING, 0, "starting");
    ++g_threads;
    unlock();
    if (thread(fw_main) != 0) {
        pthread_mutex_lock(&L);
        --g_threads;
        unlock();
        end(FWU_FAILED, "cannot start the upgrade");
        snprintf(err, cap, "cannot start the upgrade");
        return MGMT_EFAIL;
    }
    vg_log("mgmt: firmware upgrade from %s %s%s", source == FWU_SRC_FILE ? "the archive" : "the build", what,
           wipe ? ", settings reset" : "");
    return MGMT_OK;
}

int mgmt_fw_upload_begin(unsigned long long size, const char *name, int wipe, int confirm, char *path,
                         size_t pcap, char *err, size_t cap)
{
    err[0] = 0;
    int rc = may_start(err, cap);
    if (rc != MGMT_OK) return rc;
    if (size > FW_MAX_BYTES) {
        snprintf(err, cap, "the file is %llu MB: no firmware archive is larger than %llu MB", size >> 20,
                 FW_MAX_BYTES >> 20);
        return MGMT_EINVAL;
    }
    if (room_for(size ? size : 8ull << 20, 1, err, cap) < 0) return MGMT_EFAIL;
    char d[512];
    mkdir(sys_path(d, sizeof d, FW_DIR), 0700);
    pthread_mutex_lock(&L);
    if (active(g_st.state)) {
        unlock();
        snprintf(err, cap, "an upgrade is already under way");
        return MGMT_EBUSY;
    }
    fresh(FWU_SRC_UPLOAD, name && *name ? name : "upload", wipe, confirm);
    fw_current(&g_st.from);
    g_st.total = size;
    step(FWU_RECEIVING, 0, "receiving the file");
    unlock();
    sys_path(path, pcap, FW_UPLOAD);
    return MGMT_OK;
}

int mgmt_fw_upload_progress(unsigned long long bytes)
{
    pthread_mutex_lock(&L);
    g_st.bytes = bytes;
    if (g_st.total) g_st.percent = (int)(bytes * 40 / g_st.total > 40 ? 40 : bytes * 40 / g_st.total);
    int go = g_st.state == FWU_RECEIVING && !g_cancel && !g_stop;
    unlock();
    return go ? 0 : -1;
}

void mgmt_fw_upload_end(int ok, const char *why)
{
    pthread_mutex_lock(&L);
    int receiving = g_st.state == FWU_RECEIVING, cancel = g_cancel;
    unlock();
    if (!receiving) return;
    if (cancel) {
        end(FWU_CANCELLED, "cancelled");
        return;
    }
    if (!ok) {
        end(FWU_FAILED, "the upload: %s", why && *why ? why : "it did not arrive whole");
        return;
    }
    pthread_mutex_lock(&L);
    g_st.total = g_st.bytes;
    step(FWU_VERIFYING, 40, "received");
    ++g_threads;
    unlock();
    if (thread(fw_main) != 0) {
        pthread_mutex_lock(&L);
        --g_threads;
        unlock();
        end(FWU_FAILED, "cannot start the upgrade");
    }
}

int mgmt_fw_confirm(char *err, size_t cap) { return mgmt_fw_confirm_at(0, err, cap); }

int mgmt_fw_confirm_at(long long started, char *err, size_t cap)
{
    err[0] = 0;
    pthread_mutex_lock(&L);
    int ready = g_st.state == FWU_READY;
    unlock();
    if (!ready) {
        snprintf(err, cap, "no upgrade waits for a confirmation");
        return MGMT_EINVAL;
    }
    if (busy(err, cap)) return MGMT_EBUSY;
    pthread_mutex_lock(&L);
    /* Checked again here, with the confirmation: what was asked about is
     * still the upgrade waiting (another may have taken its place since). */
    if (g_st.state != FWU_READY || (started && (long long)g_st.started != started)) {
        unlock();
        snprintf(err, cap, "the upgrade waiting is not the one confirmed: look at it again");
        return MGMT_EINVAL;
    }
    take_actor();
    g_confirmed = 1;
    pthread_cond_broadcast(&C);
    unlock();
    return MGMT_OK;
}

int mgmt_fw_cancel(void) { return mgmt_fw_cancel_at(0); }

int mgmt_fw_cancel_at(long long started)
{
    pthread_mutex_lock(&L);
    int can = g_st.state >= FWU_RECEIVING && g_st.state <= FWU_READY &&
              (!started || (long long)g_st.started == started);
    if (can) {
        g_cancel = 1;
        if (g_child > 0) kill(-g_child, SIGTERM);
        pthread_cond_broadcast(&C);
    }
    unlock();
    return can ? MGMT_OK : MGMT_EINVAL;
}

void mgmt_fw_dismiss(void)
{
    pthread_mutex_lock(&L);
    if (g_st.state >= FWU_FAILED) {
        fw_build_t from = g_st.from;
        memset(&g_st, 0, sizeof g_st);
        g_st.from = from;
    }
    unlock();
}

void mgmt_fw_log(char *out, size_t cap)
{
    if (!cap) return;
    out[0] = 0;
    char p[512];
    FILE *f = fopen(sys_path(p, sizeof p, FW_SU_LOG), "r");
    if (!f) return;
    /* The end of it, colour codes and \r rewrites out. */
    fseek(f, 0, SEEK_END);
    long len = ftell(f), from = len > 16384 ? len - 16384 : 0;
    fseek(f, from, SEEK_SET);
    char *buf = malloc(16385);
    size_t n = buf ? fread(buf, 1, 16384, f) : 0;
    fclose(f);
    if (!buf) return;
    buf[n] = 0;
    size_t o = 0;
    for (size_t i = 0; i < n; ++i) {
        char ch = buf[i];
        if (ch == '\033' && buf[i + 1] == '[') {
            i += 2;
            while (i < n && !isalpha((unsigned char)buf[i])) ++i;
            continue;
        }
        if (ch == '\r') ch = '\n';
        if (ch == '\n' && o && buf[o - 1] == '\n') continue;
        buf[o++] = ch;
    }
    buf[o] = 0;
    const char *s = buf;
    if (o + 1 > cap) {
        s = buf + o - (cap - 1);
        const char *nl = strchr(s, '\n');
        if (nl) s = nl + 1;
    }
    while (*s == '\n') ++s;
    snprintf(out, cap, "%s", s);
    free(buf);
}

/* ---- vigild's part ---------------------------------------------------------------------------------- */

int mgmt_fw_quiet(void)
{
    pthread_mutex_lock(&L);
    int q = g_quiet;
    unlock();
    return q;
}

void mgmt_fw_quiet_ack(int quiet)
{
    pthread_mutex_lock(&L);
    g_quiet_ack = quiet;
    pthread_cond_broadcast(&C);
    unlock();
}

void mgmt_fw_quiet_hook(int on)
{
    pthread_mutex_lock(&L);
    g_quiet_hooked = on;
    unlock();
}

int mgmt_fw_keep_screen(void)
{
    pthread_mutex_lock(&L);
    int k = g_handed || g_st.state == FWU_FLASHING;
    unlock();
    return k;
}

/* ---- life --------------------------------------------------------------------------------------------- */

/* How a sysupgrade an earlier vigild started ended, from its log. */
static void judge_log(void)
{
    fw_su_t su;
    memset(&su, 0, sizeof su);
    su.write_pct = -1;
    fw_su_log(FW_SU_LOG, &su);
    char msg[256];
    if (su.wrote) snprintf(msg, sizeof msg, "%.180s (the flash was touched: reboot the recorder)",
                           su.failed ? su.error : su.last);
    else {
        const char *why = su.failed ? su.error : su.last[0] ? su.last : "sysupgrade ended.";
        snprintf(msg, sizeof msg, "%.200s%s", why, said_unwritten(why) ? "" : " Nothing was written.");
    }
    pthread_mutex_lock(&L);
    g_st.state = FWU_FAILED;
    g_st.su_stage = su.stage;
    g_st.written = su.wrote;
    g_st.percent = 55 + su.percent * 45 / 100;
    CP(g_st.msg, msg);
    g_st.finished = time(NULL);
    unlock();
    rm(FW_STATE);
    rm(FW_MARKER);
    vg_log("mgmt: firmware upgrade failed: %s", msg);
    events_push(0, "firmware upgrade failed");
    char o[300];
    snprintf(o, sizeof o, "failed: %s", msg);
    oplog_outcome(o);
}

/* sysupgrade still holds its lock: watched until it lets go. */
static void *lock_main(void *arg)
{
    vg_thread_name("fw-lock");
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&L);
        int stop = g_stop;
        unlock();
        if (stop || !fw_lock_pid()) break;
        fw_su_t su;
        flash_tick(&su);
        usleep(500 * 1000);
    }
    pthread_mutex_lock(&L);
    int stop = g_stop;
    unlock();
    if (!stop) judge_log();
    pthread_mutex_lock(&L);
    --g_threads;
    pthread_cond_broadcast(&C);
    unlock();
    return NULL;
}

void mgmt_fw_init(void)
{
    pthread_mutex_lock(&L);
    memset(&g_st, 0, sizeof g_st);
    memset(&g_on, 0, sizeof g_on);
    g_stop = g_cancel = g_confirmed = g_handed = g_held = g_quiet = g_quiet_ack = 0;
    g_child = g_chk_child = 0;
    fw_current(&g_st.from);
    unlock();
    char text[1024], v[192];
    if (sys_read(FW_STATE, text, sizeof text) > 0) {
        pthread_mutex_lock(&L);
        kv_get(text, "source", v, sizeof v);
        g_st.source = atoi(v);
        kv_get(text, "what", g_st.what, sizeof g_st.what);
        kv_get(text, "wipe", v, sizeof v);
        g_st.wipe = atoi(v);
        kv_get(text, "to", g_st.to, sizeof g_st.to);
        kv_get(text, "to_id", g_st.to_id, sizeof g_st.to_id);
        kv_get(text, "started", v, sizeof v);
        g_st.started = (time_t)atoll(v);
        unlock();
        int pid = fw_lock_pid();
        if (pid) {
            /* A vigild started by hand while sysupgrade works. */
            pthread_mutex_lock(&L);
            g_st.state = FWU_FLASHING;
            snprintf(g_st.msg, sizeof g_st.msg, "sysupgrade (pid %d) is still running", pid);
            ++g_threads;
            unlock();
            if (thread(lock_main) != 0) {
                pthread_mutex_lock(&L);
                --g_threads;
                unlock();
            }
        } else {
            judge_log();
        }
        return;
    }
    if (sys_read(FW_MARKER, text, sizeof text) <= 0) return;
    char from[64], to_id[64], to[96];
    kv_get(text, "from", from, sizeof from);
    kv_get(text, "to_id", to_id, sizeof to_id);
    kv_get(text, "to", to, sizeof to);
    rm(FW_MARKER);
    pthread_mutex_lock(&L);
    CP(g_st.to, to);
    CP(g_st.to_id, to_id);
    kv_get(text, "started", v, sizeof v);
    g_st.started = (time_t)atoll(v);
    g_st.finished = time(NULL);
    g_st.percent = 100;
    const char *now = g_st.from.id[0] ? g_st.from.id : "an unnamed build";
    if (to_id[0] && !strcmp(g_st.from.id, to_id)) {
        g_st.state = FWU_DONE;
        snprintf(g_st.msg, sizeof g_st.msg, "upgraded from %.60s to %.60s", from[0] ? from : "?", now);
    } else if (from[0] && !strcmp(g_st.from.id, from)) {
        g_st.state = FWU_FAILED;
        snprintf(g_st.msg, sizeof g_st.msg, "the recorder came back on the build it ran before (%.60s)", from);
    } else {
        g_st.state = FWU_DONE;
        snprintf(g_st.msg, sizeof g_st.msg, "upgraded from %.60s; now running %.60s", from[0] ? from : "?", now);
    }
    mgmt_fw_state_t s = g_st.state;
    char msg[256];
    CP(msg, g_st.msg);
    unlock();
    vg_log("mgmt: firmware: %s", msg);
    events_push(0, s == FWU_DONE ? "firmware upgraded" : "firmware upgrade failed");
    char d[400];
    snprintf(d, sizeof d, "%.60s -> %.60s: %s", from[0] ? from : "?", now, s == FWU_DONE ? "done" : "failed: the old build came back");
    oplog_push("", "system", "firmware_upgrade", d);
}

void mgmt_fw_shutdown(void)
{
    pthread_mutex_lock(&L);
    g_stop = 1;
    if (g_child > 0) kill(-g_child, SIGTERM);
    if (g_chk_child > 0) kill(-g_chk_child, SIGTERM);
    pthread_cond_broadcast(&C);
    /* A thread in a tar or md5sum pass ends with it: 2 s at most, then it
     * is left to end with the process. */
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 2;
    changed();
    while (g_threads > 0)
        if (pthread_cond_timedwait(&C, &L, &ts) == ETIMEDOUT) break;
    unlock();
}
