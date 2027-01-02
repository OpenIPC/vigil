/* SPDX-License-Identifier: GPL-3.0-or-later */
/* mgmt_plugin.c — the plugins' thread (mgmt_plugin.h, docs/plugins.md). */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <ifaddrs.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "cJSON.h"
#include "cam_events.h"
#include "channel.h"
#include "config.h"
#include "log.h"
#include "mgmt_plugin.h"
#include "models.h"
#include "sys.h"
#include "vg_thread.h"

#define TICK_MS   250
#define STOP_MS   3000              /* SIGTERM, then SIGKILL */
#define END_MS    700               /* ... as vigild ends */
#define LOOK_MS   10000             /* the directories looked at again */
#define LOG_KEEP  (64 * 1024)
#define FILE_MAX  (32 * 1024)       /* a plugin.json */
#define PKT_MAX   (16 * 1024)       /* a packet from a plugin */
#define NOBODY    65534
#define MEM_MB    32                /* what one may use unless plugin.json says more */
#define MEM_MAX   256
#define MEM_MS    5000              /* how often that is looked at */
#define PEEK_MS   10000             /* one that is off, asked for its QR code's text */
#define PKTS      32                /* ... read a turn, from each */

typedef struct {
    int           used;
    char          id[24], dir[256], prog[320];
    time_t        mtime, run_mtime; /* its plugin.json's; the one running's */
    int           installed;
    cJSON        *man;              /* its plugin.json; NULL while missing */
    char          bad[160];         /* why it cannot be run */
    config_plugin_t want, run;      /* the entry in force; what the one running was given */
    pid_t         pid;
    int           fd;               /* our end of its socket, -1 none */
    int           stopping, fails, restarts, online, said;
    long long     kill_at, next_start, up_at;
    char          message[160];
    struct { char key[24], value[PLUGIN_VALUE], detail[64]; } state[PLUGIN_FIELDS];
    int           port;             /* the NETIP server's, as it was told */
    int           told;             /* its settings reached it */
    long long     mem_at;           /* its memory looked at next */
    long long     gone_at;          /* it closed its socket: killed then; 0 it has not */
    int           fat;              /* ended for using too much */
    int           peek;             /* it runs only to say its QR code's text */
    time_t        peeked;           /* ... the plugin.json that was done for */
    char          serial[33];       /* the serial number it gives the recorder */
} slot_t;

static pthread_mutex_t L = PTHREAD_MUTEX_INITIALIZER;     /* the slots; not held in hooks.take and .drop */
static slot_t          g_slot[CONFIG_PLUGINS];
static pthread_t       g_thr;
static int             g_up, g_stop, g_wake = -1;
static int             g_first_ms = 2000, g_max_ms = 60000, g_reset_ms = 60000;
static plugin_hooks_t  g_hooks;
static char            g_serial[33];                      /* as hooks.serial was told; the thread's own */

const char *plugin_ftype_name(plugin_ftype_t t)
{
    static const char *const n[] = { "bool", "text", "password", "number", "list", "state", "button", "qr", "block" };
    return (unsigned)t < sizeof n / sizeof n[0] ? n[t] : "?";
}

const char *plugin_state_name(plugin_state_t s)
{
    static const char *const n[] = { "off", "missing", "starting", "offline", "online", "error" };
    return (unsigned)s < sizeof n / sizeof n[0] ? n[s] : "?";
}

void mgmt_plugin_hooks(const plugin_hooks_t *h) { g_hooks = *h; }

void mgmt_plugin_set_backoff(int first_ms, int max_ms, int reset_ms)
{
    pthread_mutex_lock(&L);
    if (first_ms > 0) g_first_ms = first_ms;
    if (max_ms > 0) g_max_ms = max_ms;
    if (reset_ms > 0) g_reset_ms = reset_ms;
    pthread_mutex_unlock(&L);
}

static long long mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void wipe(void *p, size_t n)
{
    volatile unsigned char *v = p;
    while (n--) *v++ = 0;
}

static void wake(void)
{
    uint64_t one = 1;
    if (g_wake >= 0 && write(g_wake, &one, sizeof one) < 0) { /* its tick comes soon anyway */ }
}

static const char *str(const cJSON *o, const char *k)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsString(v) ? v->valuestring : "";
}

static int num(const cJSON *o, const char *k, int dflt)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsNumber(v) ? v->valueint : dflt;
}

/* ---- finding them ---------------------------------------------------------------------- */

static int id_ok(const char *s)
{
    size_t n = strspn(s, "abcdefghijklmnopqrstuvwxyz0123456789-_");
    return n && !s[n] && n <= CONFIG_PLUGIN_ID_MAX;
}

/* Nobody but root (or whom vigild runs as) may put another program there. */
static int safe(const struct stat *st)
{
    return (st->st_uid == 0 || st->st_uid == geteuid()) && !(st->st_mode & (S_IWGRP | S_IWOTH));
}

static plugin_ftype_t ftype_of(const char *s)
{
    for (int t = 0; t <= PLUGIN_F_BLOCK; ++t)
        if (!strcmp(plugin_ftype_name((plugin_ftype_t)t), s)) return (plugin_ftype_t)t;
    return (plugin_ftype_t)-1;
}

/* Its permission `key` (NULL: any) of the kind, or NULL. */
static const cJSON *right_of(const cJSON *man, const char *key, int clients)
{
    const cJSON *r;
    cJSON_ArrayForEach(r, cJSON_GetObjectItemCaseSensitive(man, "permissions"))
        if ((!key || !strcmp(str(r, "key"), key)) && !strcmp(str(r, "type"), clients ? "clients" : "switch")) return r;
    return NULL;
}

/* A permission's "default": off (0, also when it has none), view (1),
 * full or true (2), users.h's levels; -1 not understood. */
static int right_def(const cJSON *r)
{
    const cJSON *d = cJSON_GetObjectItemCaseSensitive(r, "default");
    if (strcmp(str(r, "type"), "clients")) return !d ? 0 : cJSON_IsBool(d) ? 2 * cJSON_IsTrue(d) : -1;
    const char *t = d ? str(r, "default") : "off";
    return !strcmp(t, "off") ? 0 : !strcmp(t, "view") ? 1 : !strcmp(t, "full") ? 2 : -1;
}

/* `<dir>/<id>`'s plugin.json, checked; NULL with `why`. */
static cJSON *manifest(const char *dir, char *prog, size_t cap, time_t *mtime, char *why, size_t wcap)
{
    char p[400];
    struct stat ds, ps, ms;
    snprintf(p, sizeof p, "%s/plugin.json", dir);
    if (stat(dir, &ds) < 0 || stat(p, &ms) < 0 || !S_ISREG(ms.st_mode)) {
        snprintf(why, wcap, "no plugin.json");
        return NULL;
    }
    *mtime = ms.st_mtime;
    if (!safe(&ds) || !safe(&ms)) {
        snprintf(why, wcap, "others than root may write to its files");
        return NULL;
    }
    if (ms.st_size > FILE_MAX) {
        snprintf(why, wcap, "plugin.json is too large");
        return NULL;
    }
    char *text = malloc((size_t)ms.st_size + 1);
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    ssize_t n = text && fd >= 0 ? read(fd, text, (size_t)ms.st_size) : -1;
    if (fd >= 0) close(fd);
    cJSON *o = n > 0 ? cJSON_ParseWithLength(text, (size_t)n) : NULL;
    free(text);
    const char *pr = str(o, "program");
    const char *bad = NULL;
    if (!cJSON_IsObject(o)) bad = "plugin.json is not a JSON object";
    else if (num(o, "api", 0) != PLUGIN_API) bad = "made for another version of vigil";
    else if (!str(o, "name")[0]) bad = "plugin.json gives no name";
    else if (!pr[0] || strchr(pr, '/') || pr[0] == '.') bad = "plugin.json names no program in its directory";
    else if (num(o, "memory", MEM_MB) < 4 || num(o, "memory", MEM_MB) > MEM_MAX) bad = "plugin.json asks for too much memory";
    int k = 0, nr = 0, nc = 0;
    const cJSON *f;
    cJSON_ArrayForEach(f, cJSON_GetObjectItemCaseSensitive(o, "permissions")) {
        const char *key = str(f, "key");
        size_t l = strspn(key, "abcdefghijklmnopqrstuvwxyz0123456789-_");
        int clients = !strcmp(str(f, "type"), "clients");
        if (bad) break;
        nc += clients;
        if (++nr > PLUGIN_RIGHTS || nc > 1) bad = "plugin.json has too many permissions";
        else if (!l || key[l] || l > 20 || !str(f, "label")[0] || (!clients && strcmp(str(f, "type"), "switch")) || right_def(f) < 0)
            bad = "a permission of plugin.json is not understood";
    }
    cJSON_ArrayForEach(f, cJSON_GetObjectItemCaseSensitive(o, "fields")) {
        const char *key = str(f, "key");
        if (bad) break;
        if (++k > PLUGIN_FIELDS) bad = "plugin.json has too many fields";
        else if (!key[0] || strlen(key) > 23 || (int)ftype_of(str(f, "type")) < 0 || !str(f, "label")[0])
            bad = "a field of plugin.json is not understood";
        else if (str(f, "permission")[0] && !right_of(o, str(f, "permission"), 0))
            bad = "a field of plugin.json names no switch of its permissions";
    }
    if (!bad) {
        snprintf(prog, cap, "%s/%s", dir, pr);
        if (stat(prog, &ps) < 0 || !S_ISREG(ps.st_mode) || access(prog, X_OK) < 0) bad = "its program is not there";
        else if (!safe(&ps)) bad = "others than root may write to its files";
    }
    if (bad) {
        snprintf(why, wcap, "%s", bad);
        cJSON_Delete(o);
        return NULL;
    }
    return o;
}

static slot_t *slot_of(const char *id)
{
    for (int i = 0; i < CONFIG_PLUGINS; ++i)
        if (g_slot[i].used && !strcmp(g_slot[i].id, id)) return &g_slot[i];
    return NULL;
}

static slot_t *slot_new(const char *id)
{
    slot_t *s = slot_of(id);
    for (int i = 0; i < CONFIG_PLUGINS && !s; ++i)
        if (!g_slot[i].used) {
            s = &g_slot[i];
            memset(s, 0, sizeof *s);
            s->used = 1;
            s->fd = -1;
            snprintf(s->id, sizeof s->id, "%s", id);
        }
    return s;
}

static void look_in(const char *root, int *seen)
{
    struct stat rs;
    /* Who may write to it may put another directory in a plugin's place. */
    if (stat(root, &rs) < 0 || !safe(&rs)) return;
    DIR *d = opendir(root);
    struct dirent *e;
    while (d && (e = readdir(d))) {
        char dir[256], prog[320] = "", why[160] = "";
        if (!id_ok(e->d_name)) continue;
        if (snprintf(dir, sizeof dir, "%s/%s", root, e->d_name) >= (int)sizeof dir) continue;
        struct stat st;
        if (stat(dir, &st) < 0 || !S_ISDIR(st.st_mode)) continue;
        /* Read before the lock: the screen and the events wait for that, and
         * a disk may take its time. */
        time_t mt = 0;
        cJSON *m = manifest(dir, prog, sizeof prog, &mt, why, sizeof why);
        pthread_mutex_lock(&L);
        slot_t *s = slot_new(e->d_name);
        int i = s ? (int)(s - g_slot) : -1;
        if (i >= 0 && !seen[i]) {               /* the firmware's comes before a disk's */
            seen[i] = 1;
            if (strcmp(s->bad, why)) {
                snprintf(s->bad, sizeof s->bad, "%s", why);
                if (why[0]) vg_log("plugin %s: %s", s->id, why);
            }
            if (m && (!s->man || strcmp(s->dir, dir))) vg_log("plugin %s: %s in %s", s->id, str(m, "name"), dir);
            cJSON_Delete(s->man);
            s->man = m;
            s->mtime = mt;
            s->installed = 1;
            snprintf(s->dir, sizeof s->dir, "%s", dir);
            snprintf(s->prog, sizeof s->prog, "%s", prog);
            m = NULL;
        }
        pthread_mutex_unlock(&L);
        cJSON_Delete(m);
    }
    if (d) closedir(d);
}

static void look(void)
{
    int seen[CONFIG_PLUGINS] = { 0 };
    char root[300];
    look_in(sys_path(root, sizeof root, PLUGIN_ROOT), seen);
    /* A disk of another recorder is not run from: only one recorded onto. */
    models_dir_t *d = calloc(MODELS_DIRS, sizeof *d);
    int n = d ? models_dirs(d) : 0;
    for (int i = 0; i < n; ++i) {
        if (d[i].kind != MODELS_DIR_DISK || !d[i].writable) continue;
        char p[MODELS_PATH + 32];
        snprintf(p, sizeof p, "%s", d[i].path);
        char *sl = strrchr(p, '/');
        if (!sl) continue;
        snprintf(sl + 1, sizeof p - (size_t)(sl + 1 - p), "%s", PLUGIN_DISK_DIR);
        look_in(p, seen);
    }
    free(d);
    pthread_mutex_lock(&L);
    for (int i = 0; i < CONFIG_PLUGINS; ++i) {
        slot_t *s = &g_slot[i];
        if (!s->used || seen[i]) continue;
        if (s->installed) vg_log("plugin %s: gone from %s", s->id, s->dir);
        cJSON_Delete(s->man);
        s->man = NULL;
        s->installed = 0;
        s->bad[0] = 0;
    }
    pthread_mutex_unlock(&L);
}

/* ---- its settings ---------------------------------------------------------------------- */

static const cJSON *field_of(const cJSON *man, const char *key)
{
    const cJSON *f;
    cJSON_ArrayForEach(f, cJSON_GetObjectItemCaseSensitive(man, "fields"))
        if (!strcmp(str(f, "key"), key)) return f;
    return NULL;
}

static int is_setting(plugin_ftype_t t) { return t < PLUGIN_F_STATE; }
static int is_state(plugin_ftype_t t) { return t == PLUGIN_F_STATE || t == PLUGIN_F_QR; }

static int has_qr(const cJSON *man)
{
    const cJSON *f;
    cJSON_ArrayForEach(f, cJSON_GetObjectItemCaseSensitive(man, "fields"))
        if (ftype_of(str(f, "type")) == PLUGIN_F_QR) return 1;
    return 0;
}

/* What it said is forgotten, but the QR codes' texts: they are shown
 * while it is off too. */
static void forget(slot_t *s)
{
    for (int i = 0; i < PLUGIN_FIELDS; ++i) {
        const cJSON *f = field_of(s->man, s->state[i].key);
        if (!f || ftype_of(str(f, "type")) != PLUGIN_F_QR) memset(&s->state[i], 0, sizeof s->state[i]);
    }
}

/* A field's default, or what is stored, as a text. */
static void value_of(const cJSON *f, const cJSON *set, char *out, size_t cap)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(set, str(f, "key"));
    if (!v) v = cJSON_GetObjectItemCaseSensitive(f, "default");
    if (cJSON_IsString(v)) snprintf(out, cap, "%s", v->valuestring);
    else if (cJSON_IsNumber(v)) snprintf(out, cap, "%d", v->valueint);
    else snprintf(out, cap, "%s", cJSON_IsTrue(v) ? "1" : ftype_of(str(f, "type")) == PLUGIN_F_BOOL ? "0" : "");
}

/* An Ethernet interface's own address (the first's), "" none: what a
 * service knows the recorder by when it has no name of its own. */
static void own_mac(char out[18])
{
    struct ifaddrs *ifa = NULL;
    char best[IF_NAMESIZE] = "";
    out[0] = 0;
    if (getifaddrs(&ifa) < 0) return;
    for (struct ifaddrs *i = ifa; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_PACKET || (i->ifa_flags & IFF_LOOPBACK)) continue;
        const struct sockaddr_ll *l = (const struct sockaddr_ll *)(const void *)i->ifa_addr;
        static const unsigned char none[6];
        if (l->sll_hatype != ARPHRD_ETHER || l->sll_halen != 6 || !memcmp(l->sll_addr, none, 6)) continue;
        /* eth0 before a VLAN, a bridge or a Wi-Fi adapter, whatever their order */
        int eth = !strncmp(i->ifa_name, "eth", 3), had = !strncmp(best, "eth", 3);
        if (best[0] && (had > eth || (had == eth && strcmp(best, i->ifa_name) <= 0))) continue;
        snprintf(best, sizeof best, "%s", i->ifa_name);
        const unsigned char *a = l->sll_addr;
        snprintf(out, 18, "%02x:%02x:%02x:%02x:%02x:%02x", a[0], a[1], a[2], a[3], a[4], a[5]);
    }
    freeifaddrs(ifa);
}

/* A packet to it, never waiting: one that does not read loses it. */
static int tell(slot_t *s, cJSON *o)
{
    char *t = cJSON_PrintUnformatted(o);
    int rc = -1;
    if (t && s->fd >= 0) rc = send(s->fd, t, strlen(t), MSG_DONTWAIT | MSG_NOSIGNAL) < 0 ? -1 : 0;
    if (t) wipe(t, strlen(t));
    free(t);
    cJSON_Delete(o);
    return rc;
}

/* s->told says whether it got them: a socket full of events refuses, and
 * step() tells it again. */
static void tell_settings(slot_t *s)
{
    cJSON *o = cJSON_CreateObject(), *v = cJSON_AddObjectToObject(o, "settings");
    cJSON *set = s->want.settings[0] ? cJSON_Parse(s->want.settings) : NULL;
    const cJSON *f;
    char mac[18], t[PLUGIN_VALUE];
    cJSON_AddStringToObject(o, "op", "settings");
    cJSON_ArrayForEach(f, cJSON_GetObjectItemCaseSensitive(s->man, "fields")) {
        if (!is_setting(ftype_of(str(f, "type")))) continue;
        value_of(f, set, t, sizeof t);
        cJSON_AddStringToObject(v, str(f, "key"), t);
    }
    cJSON_Delete(set);
    own_mac(mac);
    cJSON_AddStringToObject(o, "mac", mac);
    s->port = g_hooks.port ? g_hooks.port() : 0;
    cJSON_AddNumberToObject(o, "netip_port", s->port);
    cJSON_AddBoolToObject(o, "enabled", !s->peek);
    s->told = tell(s, o) == 0;
}

/* ---- running it ------------------------------------------------------------------------ */

static void log_name(const slot_t *s, char *out, size_t cap) { snprintf(out, cap, "/tmp/vigil-plugin-%s.log", s->id); }

static void failed(slot_t *s, const char *why, long long now)
{
    ++s->fails;
    long long d = (long long)g_first_ms << (s->fails - 1 < 10 ? s->fails - 1 : 10);
    if (d > g_max_ms) d = g_max_ms;
    s->next_start = now + d;
    snprintf(s->message, sizeof s->message, "%s", why);
    vg_log("plugin %s: %s; again in %.1f s", s->id, why, (double)d / 1000);
}

/* vigild's own program, started again for a moment to become the plugin
 * (mgmt_plugin.h): what is done to a process before it runs somebody
 * else's code cannot safely be done in a fork of one with threads. */
int mgmt_plugin_exec(int argc, char **argv)
{
    if (argc != 5) return 2;
    int root = atoi(argv[2]);
    rlim_t mem = (rlim_t)atoi(argv[3]) << 20;
    /* The recording goes first: the plugin has what is left of the CPU,
     * and is what the kernel ends when the memory is gone. */
    if (setpriority(PRIO_PROCESS, 0, 5) < 0) perror("priority");
    int fd = open("/proc/self/oom_score_adj", O_WRONLY | O_CLOEXEC);
    if (fd < 0 || write(fd, "1000", 4) != 4) perror("oom_score_adj");
    if (fd >= 0) close(fd);
    /* A stop to one that takes it all at once; what it really uses is
     * looked at by vigild. Twice as much: threads' stacks count whole. */
    struct rlimit r = { .rlim_cur = 2 * mem, .rlim_max = 2 * mem };
    if (setrlimit(RLIMIT_DATA, &r) < 0) perror("memory limit");
    /* Only its log and its socket: a file of the recorder's left open here
     * (a recording's, say) could be written by nobody too. */
    long most = sysconf(_SC_OPEN_MAX);
    for (int k = 4; k < (most > 0 && most < 65536 ? most : 65536); ++k) close(k);
    if (!root && geteuid() == 0 && (setgroups(0, NULL) < 0 || setgid(NOBODY) < 0 || setuid(NOBODY) < 0)) {
        perror("cannot become nobody");
        return 126;
    }
    if (!root) prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    char *av[] = { argv[4], NULL };
    execv(argv[4], av);
    fprintf(stderr, "%s cannot be run%s: %s\n", argv[4], root ? "" : " by nobody", strerror(errno));
    return 127;
}

/* What it uses of its own, bytes; 0 not known. */
static long long memory_of(pid_t pid)
{
    char p[40];
    long all, held, shared;
    snprintf(p, sizeof p, "/proc/%d/statm", (int)pid);
    FILE *f = fopen(p, "re");
    int n = f ? fscanf(f, "%ld %ld %ld", &all, &held, &shared) : 0;
    if (f) fclose(f);
    return n == 3 ? (long long)(held - shared) * sysconf(_SC_PAGESIZE) : 0;
}

static void start(slot_t *s, long long now)
{
    int sp[2];
    char lf[64];
    log_name(s, lf, sizeof lf);
    s->said = s->online = 0;
    s->message[0] = 0;
    forget(s);
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sp) < 0) {
        failed(s, "no socket for it", now);
        return;
    }
    char mem[16], lp[300];
    /* What another plugin put there under that name is not written to. */
    unlink(sys_path(lp, sizeof lp, lf));
    snprintf(mem, sizeof mem, "%d", num(s->man, "memory", MEM_MB));
    const char *argv[] = { "/proc/self/exe", PLUGIN_EXEC, cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(s->man, "root")) ? "1" : "0",
                           mem, s->prog, NULL };
    pid_t pid = sys_ops()->spawn_fd(argv, lf, sp[1]);
    int e = errno;
    close(sp[1]);
    if (pid < 0) {
        char why[120];
        close(sp[0]);
        snprintf(why, sizeof why, "cannot be started: %s", strerror(e));
        failed(s, why, now);
        return;
    }
    s->fd = sp[0];
    s->pid = pid;
    s->stopping = 0;
    s->up_at = now;
    s->mem_at = now + MEM_MS;
    s->fat = 0;
    s->gone_at = 0;
    s->run = s->want;
    s->run_mtime = s->mtime;
    if (!s->peek) vg_log("plugin %s: started (pid %d)", s->id, (int)pid);
    tell_settings(s);
}

/* To it and what it started: it leads a process group (sys.c). */
static void signal_all(pid_t pid, int sig)
{
    if (kill(-pid, sig) < 0) kill(pid, sig);
}

static void stop_now(slot_t *s, long long now)
{
    if (s->pid <= 0 || s->stopping) return;
    signal_all(s->pid, SIGTERM);
    s->stopping = 1;
    s->kill_at = now + STOP_MS;
}

/* 1 when it ended: its clients are to be dropped. */
static int reap(slot_t *s, long long now)
{
    int status = 0;
    pid_t w = waitpid(s->pid, &status, WNOHANG);
    if (w != s->pid && !(w < 0 && errno == ECHILD)) {
        if (s->stopping && now >= s->kill_at) {
            signal_all(s->pid, SIGKILL);
            s->kill_at = now + STOP_MS;
        }
        return 0;
    }
    kill(-s->pid, SIGKILL);                 /* whatever it left running */
    if (s->fd >= 0) close(s->fd);
    s->fd = -1;
    s->pid = 0;
    s->online = s->said = 0;
    forget(s);
    if (s->peek) {
        s->peek = s->stopping = s->fails = 0;
        s->next_start = 0;
        s->message[0] = 0;
        return 0;
    }
    if (s->stopping) {
        s->stopping = 0;
        s->fails = 0;
        s->next_start = 0;
        s->message[0] = 0;
        vg_log("plugin %s: stopped", s->id);
        return 1;
    }
    if (now - s->up_at >= g_reset_ms) s->fails = 0;
    ++s->restarts;
    char how[64];
    if (s->fat) snprintf(how, sizeof how, "ended: it used more than %d MB", num(s->man, "memory", MEM_MB));
    else if (WIFSIGNALED(status)) snprintf(how, sizeof how, "ended (signal %d)", WTERMSIG(status));
    else snprintf(how, sizeof how, "ended (exit status %d)", WEXITSTATUS(status));
    failed(s, how, now);
    return 1;
}

static void trim_log(const slot_t *s)
{
    char lf[64], p[300];
    struct stat st;
    log_name(s, lf, sizeof lf);
    sys_path(p, sizeof p, lf);
    /* The program appends (O_APPEND): emptied, it goes on from its start. */
    int fd = open(p, O_WRONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > LOG_KEEP && ftruncate(fd, 0) < 0) { /* next time */ }
    close(fd);
}

/* ---- what it says ---------------------------------------------------------------------- */

static void clean(char *t)
{
    for (; *t; ++t)
        if ((unsigned char)*t < ' ' || *t == 127) *t = ' ';
}

/* What apps are to know the recorder by: letters, digits and '-', as it
 * goes out to whoever searches the network. */
static void take_serial(slot_t *s, const char *sn)
{
    size_t n = strspn(sn, "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ-");
    if (sn[n] || n >= sizeof s->serial) n = 0;
    memcpy(s->serial, sn, n);
    s->serial[n] = 0;
}

static void on_state(slot_t *s, const cJSON *o)
{
    const cJSON *v;
    int was = s->online, first = !s->said && !s->peek;
    s->online = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(o, "online"));
    s->said = 1;
    snprintf(s->message, sizeof s->message, "%s", str(o, "message"));
    clean(s->message);
    /* Left out, it stays; from one that is off, it is nobody's yet. */
    if (!s->peek && cJSON_GetObjectItemCaseSensitive(o, "serial")) take_serial(s, str(o, "serial"));
    if (was != s->online || first)
        vg_log("plugin %s: %s%s%s", s->id, s->online ? "online" : "offline", s->message[0] ? ": " : "", s->message);
    const cJSON *vals = cJSON_GetObjectItemCaseSensitive(o, "values");
    if (!cJSON_IsObject(vals)) return;      /* an array's have no names */
    cJSON_ArrayForEach(v, vals) {
        const cJSON *f = field_of(s->man, v->string);
        /* a text, or {"text", "detail"}: the detail (an address) is no language's */
        const char *t = cJSON_IsString(v) ? v->valuestring : str(v, "text");
        if (!f || !is_state(ftype_of(str(f, "type")))) continue;
        /* Half a code is another code. */
        if (ftype_of(str(f, "type")) == PLUGIN_F_QR && strlen(t) >= PLUGIN_VALUE) t = "";
        for (int i = 0; i < PLUGIN_FIELDS; ++i) {
            if (s->state[i].key[0] && strcmp(s->state[i].key, v->string)) continue;
            snprintf(s->state[i].key, sizeof s->state[i].key, "%s", v->string);
            snprintf(s->state[i].value, sizeof s->state[i].value, "%s", t);
            clean(s->state[i].value);
            snprintf(s->state[i].detail, sizeof s->state[i].detail, "%s", str(v, "detail"));
            clean(s->state[i].detail);
            break;
        }
    }
}

/* A client it carries, `fd` the way to them. Taken with the entry's
 * rules; closed when refused, which is all the plugin needs to know. */
static void on_client(int i, const cJSON *o, int fd)
{
    static const char *const paths[] = { "p2p", "relay" };
    char name[48] = "", client[INET_ADDRSTRLEN] = "", right[48] = "";
    int right_def_ = 0;
    const char *path = "remote", *a = str(o, "client");
    struct in_addr ip;
    for (size_t k = 0; k < sizeof paths / sizeof paths[0]; ++k)
        if (!strcmp(str(o, "path"), paths[k])) path = paths[k];
    if (inet_pton(AF_INET, a, &ip) == 1 && ip.s_addr) snprintf(client, sizeof client, "%s", a);
    pthread_mutex_lock(&L);
    slot_t *s = &g_slot[i];
    const cJSON *r = right_of(s->man, NULL, 1);
    int ok = s->pid > 0 && !s->stopping && !s->peek && r;
    if (ok) {
        snprintf(name, sizeof name, "%s", str(s->man, "name"));
        snprintf(right, sizeof right, "%s.%s", s->id, str(r, "key"));
        right_def_ = right_def(r);
    }
    pthread_mutex_unlock(&L);
    plugin_client_t c = { .slot = i + 1, .plugin = name, .path = path, .client = client, .right = right,
                          .right_def = right_def_ };
    if (fd < 0) return;
    if (!ok || strcmp(str(o, "service"), "netip") || !g_hooks.take || g_hooks.take(fd, &c) < 0) close(fd);
}

/* -1: it closed its end, or sent an empty packet, which looks the same. */
static int read_from(int i, int fd)
{
    int rc = 0;
    char *b = malloc(PKT_MAX + 1);
    for (int k = 0; b && k < PKTS; ++k) {
        union { char b[CMSG_SPACE(4 * sizeof(int))]; struct cmsghdr h; } cb;
        struct iovec iov = { .iov_base = b, .iov_len = PKT_MAX };
        struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cb.b, .msg_controllen = sizeof cb.b };
        ssize_t n = recvmsg(fd, &m, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
        if (n < 0) break;
        int got = -1;
        for (struct cmsghdr *h = CMSG_FIRSTHDR(&m); h; h = CMSG_NXTHDR(&m, h)) {
            if (h->cmsg_level != SOL_SOCKET || h->cmsg_type != SCM_RIGHTS) continue;
            size_t c = (h->cmsg_len - CMSG_LEN(0)) / sizeof(int);
            for (size_t j = 0; j < c; ++j) {
                int x;
                memcpy(&x, CMSG_DATA(h) + j * sizeof x, sizeof x);
                if (got < 0) got = x;
                else close(x);
            }
        }
        if (n == 0) {
            if (got >= 0) close(got);           /* an empty one may still bring some */
            rc = -1;
            break;
        }
        cJSON *o = m.msg_flags & MSG_TRUNC ? NULL : cJSON_ParseWithLength(b, (size_t)n);
        const char *op = str(o, "op");
        if (!strcmp(op, "client")) {
            on_client(i, o, got);
            got = -1;
        } else if (!strcmp(op, "state")) {
            pthread_mutex_lock(&L);
            if (g_slot[i].man) on_state(&g_slot[i], o);
            pthread_mutex_unlock(&L);
        }
        if (got >= 0) close(got);
        cJSON_Delete(o);
    }
    free(b);
    return rc;
}

/* ---- the cameras' events, for those that asked ------------------------------------------ */

static void on_event(void *user, const cam_event_t *ev)
{
    (void)user;
    int bit = 0;
    while (bit < CH_EV_TYPES && !(ev->type & 1u << bit)) ++bit;
    pthread_mutex_lock(&L);
    for (int i = 0; i < CONFIG_PLUGINS; ++i) {
        slot_t *s = &g_slot[i];
        if (s->pid <= 0 || s->stopping || s->peek || !s->man ||
            !cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(s->man, "events")))
            continue;
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "op", "event");
        cJSON_AddStringToObject(o, "event", ch_event_name(bit));
        cJSON_AddNumberToObject(o, "channel", ev->channel);
        cJSON_AddBoolToObject(o, "active", ev->active);
        cJSON_AddNumberToObject(o, "time", (double)ev->time);
        tell(s, o);
    }
    pthread_mutex_unlock(&L);
}

/* ---- the thread ------------------------------------------------------------------------ */

static void take_config(const vigil_config_t *c)
{
    pthread_mutex_lock(&L);
    for (int i = 0; i < CONFIG_PLUGINS; ++i) {
        wipe(&g_slot[i].want, sizeof g_slot[i].want);
        g_slot[i].want.enabled = 0;
    }
    for (int k = 0; k < c->n_plugins; ++k) {
        slot_t *s = slot_new(c->plugins[k].id);
        if (s) s->want = c->plugins[k];
    }
    pthread_mutex_unlock(&L);
}

/* One that is off, and whose page begins with a QR code: run for the
 * moment it takes to say its text. Only the firmware's own: what lies on
 * a disk does not run before somebody switches it on. */
static int to_peek(const slot_t *s)
{
    char root[300];
    size_t n = strlen(sys_path(root, sizeof root, PLUGIN_ROOT));
    return s->man && s->peeked != s->mtime && !strncmp(s->dir, root, n) && s->dir[n] == '/' && has_qr(s->man);
}

static void step(long long now)
{
    unsigned drop = 0;
    char sn[sizeof g_serial] = "";
    pthread_mutex_lock(&L);
    for (int i = 0; i < CONFIG_PLUGINS; ++i) {
        slot_t *s = &g_slot[i];
        if (!s->used) continue;
        if (s->pid > 0) {
            if (reap(s, now)) {
                drop |= 1u << i;
            } else if (s->peek ? s->want.enabled || !s->man || now - s->up_at >= PEEK_MS : !s->want.enabled || !s->man) {
                stop_now(s, now);
            } else if (s->mtime != s->run_mtime && !s->stopping) {
                /* Another version: the clients of the old one end with it. */
                vg_log("plugin %s: its plugin.json changed: started again", s->id);
                stop_now(s, now);
            } else if (now >= s->mem_at && !s->stopping && !s->fat) {
                s->mem_at = now + MEM_MS;
                if (memory_of(s->pid) > (long long)num(s->man, "memory", MEM_MB) << 20) {
                    s->fat = 1;
                    signal_all(s->pid, SIGKILL);
                }
            } else if (!s->stopping && !s->peek) {
                /* Its own settings it takes as it runs. */
                int port = g_hooks.port ? g_hooks.port() : 0;
                /* The server may come up after it, at the start too, and go. */
                if (!s->told || strcmp(s->run.settings, s->want.settings) || port != s->port) tell_settings(s);
                s->run = s->want;
            }
        }
        if (s->pid <= 0 && s->man && (s->want.enabled ? now >= s->next_start : to_peek(s))) {
            s->peek = !s->want.enabled;
            s->peeked = s->mtime;
            start(s, now);
            if (s->pid <= 0) s->peek = 0;
        }
        if (s->pid <= 0 && !s->want.enabled) {
            s->fails = s->restarts = 0;
            s->next_start = 0;
            s->message[0] = 0;
            if (!s->installed) {                /* neither there nor set up */
                int listed = s->want.id[0] != 0;
                if (!listed) s->used = 0;
            }
        }
        /* While it is switched on, also as it is started again: an app
         * would take the recorder for another one. */
        if (!s->used || !s->man || !s->want.enabled) s->serial[0] = 0;
        else if (!sn[0]) snprintf(sn, sizeof sn, "%s", s->serial);
    }
    pthread_mutex_unlock(&L);
    if (strcmp(sn, g_serial)) {
        memcpy(g_serial, sn, sizeof sn);
        if (g_hooks.serial) g_hooks.serial(sn);
    }
    for (int i = 0; i < CONFIG_PLUGINS; ++i)
        if (drop >> i & 1 && g_hooks.drop) g_hooks.drop(i + 1);
    if (g_hooks.recheck) g_hooks.recheck();
}

static void *thread_main(void *arg)
{
    vg_thread_name("plugins");
    (void)arg;
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) return NULL;
    unsigned gen = 0;
    int have = 0, sub = -1;
    long long looked = 0;
    for (;;) {
        pthread_mutex_lock(&L);
        int stop = g_stop, events = 0;
        pthread_mutex_unlock(&L);
        if (stop) break;
        long long now = mono_ms();
        if (!looked || now - looked >= LOOK_MS) {
            look();
            pthread_mutex_lock(&L);
            for (int i = 0; i < CONFIG_PLUGINS; ++i)
                if (g_slot[i].pid > 0) trim_log(&g_slot[i]);
            pthread_mutex_unlock(&L);
            looked = now;
        }
        if (!have || config_generation() != gen) {
            gen = config_get(c);
            have = 1;
            take_config(c);
            wipe(c, sizeof *c);
        }
        step(now);
        struct pollfd pf[CONFIG_PLUGINS + 1] = { { .fd = g_wake, .events = POLLIN } };
        int at[CONFIG_PLUGINS + 1] = { 0 }, n = 1;
        pthread_mutex_lock(&L);
        for (int i = 0; i < CONFIG_PLUGINS; ++i) {
            const slot_t *s = &g_slot[i];
            if (s->fd < 0 || !s->used) continue;
            events |= cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(s->man, "events"));
            pf[n].fd = s->fd;
            pf[n].events = POLLIN;
            at[n++] = i;
        }
        pthread_mutex_unlock(&L);
        /* Never under the lock: on_event takes it, and unsubscribing waits for that. */
        if (events && sub < 0) sub = cam_events_subscribe(on_event, NULL);
        else if (!events && sub >= 0) {
            cam_events_unsubscribe(sub);
            sub = -1;
        }
        if (poll(pf, (nfds_t)n, TICK_MS) <= 0) continue;
        uint64_t b;
        if (pf[0].revents && read(g_wake, &b, sizeof b) < 0) { /* taken */ }
        int hup = 0;
        for (int k = 1; k < n; ++k) {
            if (!(pf[k].revents & POLLIN ? read_from(at[k], pf[k].fd) < 0 : pf[k].revents & (POLLHUP | POLLERR))) continue;
            hup = 1;
            /* No way to it any more: ended, if it does not itself, and
             * started again as any that ended. */
            pthread_mutex_lock(&L);
            slot_t *s = &g_slot[at[k]];
            if (!s->gone_at) s->gone_at = now + STOP_MS;
            else if (now >= s->gone_at && s->pid > 0 && !s->stopping) signal_all(s->pid, SIGKILL);
            pthread_mutex_unlock(&L);
        }
        if (hup) usleep(50 * 1000);             /* its end comes; not a busy wait until then */
    }
    if (sub >= 0) cam_events_unsubscribe(sub);
    long long now = mono_ms();
    pthread_mutex_lock(&L);
    for (int i = 0; i < CONFIG_PLUGINS; ++i) {
        g_slot[i].want.enabled = 0;
        stop_now(&g_slot[i], now);
        if (g_slot[i].kill_at > now + END_MS) g_slot[i].kill_at = now + END_MS;
    }
    for (int left = 1; left;) {
        left = 0;
        for (int i = 0; i < CONFIG_PLUGINS; ++i)
            if (g_slot[i].pid > 0 && !reap(&g_slot[i], mono_ms())) left = 1;
        pthread_mutex_unlock(&L);
        if (left) usleep(50 * 1000);
        pthread_mutex_lock(&L);
    }
    pthread_mutex_unlock(&L);
    free(c);
    return NULL;
}

int mgmt_plugin_init(void)
{
    pthread_mutex_lock(&L);
    if (g_up) {
        pthread_mutex_unlock(&L);
        return 0;
    }
    g_stop = 0;
    memset(g_slot, 0, sizeof g_slot);
    for (int i = 0; i < CONFIG_PLUGINS; ++i) g_slot[i].fd = -1;
    g_wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    int rc = g_wake < 0 || pthread_create(&g_thr, NULL, thread_main, NULL) != 0 ? -1 : 0;
    g_up = rc == 0;
    if (rc < 0 && g_wake >= 0) {
        close(g_wake);
        g_wake = -1;
    }
    pthread_mutex_unlock(&L);
    return rc;
}

void mgmt_plugin_shutdown(void)
{
    pthread_mutex_lock(&L);
    if (!g_up) {
        pthread_mutex_unlock(&L);
        return;
    }
    g_stop = 1;
    pthread_mutex_unlock(&L);
    wake();
    pthread_join(g_thr, NULL);
    pthread_mutex_lock(&L);
    for (int i = 0; i < CONFIG_PLUGINS; ++i) cJSON_Delete(g_slot[i].man);
    wipe(g_slot, sizeof g_slot);
    close(g_wake);
    g_wake = -1;
    g_up = 0;
    pthread_mutex_unlock(&L);
}

/* ---- for the pages and the API ---------------------------------------------------------- */

/* `text` in `lang`, from plugin.json's "i18n": {"ru": {"Text": "..."}}. */
static const char *tr(const cJSON *man, const char *lang, const char *text)
{
    if (!lang || !*text) return text;
    const cJSON *l = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(man, "i18n"), lang);
    const char *t = str(l, text);
    return *t ? t : text;
}

static void fill(const slot_t *s, mgmt_plugin_t *o, const char *lang, long long now)
{
    memset(o, 0, sizeof *o);
    snprintf(o->id, sizeof o->id, "%s", s->id);
    snprintf(o->name, sizeof o->name, "%s", s->man ? tr(s->man, lang, str(s->man, "name")) : s->id);
    snprintf(o->version, sizeof o->version, "%s", str(s->man, "version"));
    snprintf(o->about, sizeof o->about, "%s", tr(s->man, lang, str(s->man, "about")));
    o->remote = right_of(s->man, NULL, 1) != NULL;
    o->enabled = s->want.enabled;
    o->pid = s->peek ? 0 : (int)s->pid;
    o->restarts = s->restarts;
    snprintf(o->message, sizeof o->message, "%s", tr(s->man, lang, s->message));
    if (!s->man) {
        o->state = s->installed ? PLUGIN_ERROR : PLUGIN_MISSING;
        snprintf(o->message, sizeof o->message, "%s", s->bad);
    } else if (!s->want.enabled) {
        o->state = PLUGIN_OFF;
    } else if (s->pid <= 0) {
        o->state = s->fails ? PLUGIN_ERROR : PLUGIN_STARTING;
        if (s->next_start > now) o->retry_in = (int)((s->next_start - now + 999) / 1000);
    } else {
        o->state = !s->said ? PLUGIN_STARTING : s->online ? PLUGIN_ONLINE : PLUGIN_OFFLINE;
    }
    cJSON *set = s->want.settings[0] ? cJSON_Parse(s->want.settings) : NULL;
    const cJSON *f, *x;
    cJSON_ArrayForEach(f, cJSON_GetObjectItemCaseSensitive(s->man, "fields")) {
        if (o->n_fields == PLUGIN_FIELDS) break;
        plugin_field_t *p = &o->field[o->n_fields++];
        snprintf(p->key, sizeof p->key, "%s", str(f, "key"));
        p->type = ftype_of(str(f, "type"));
        snprintf(p->label, sizeof p->label, "%s", tr(s->man, lang, str(f, "label")));
        snprintf(p->hint, sizeof p->hint, "%s", tr(s->man, lang, str(f, "hint")));
        snprintf(p->empty, sizeof p->empty, "%s", tr(s->man, lang, str(f, "placeholder")));
        snprintf(p->show_if, sizeof p->show_if, "%s", str(f, "show_if"));
        snprintf(p->right, sizeof p->right, "%s", str(f, "permission"));
        p->right_def = p->right[0] ? right_def(right_of(s->man, p->right, 0)) : 0;
        p->min = num(f, "min", 0);
        p->max = num(f, "max", p->type == PLUGIN_F_NUMBER ? 65535 : PLUGIN_VALUE - 1);
        if (p->type != PLUGIN_F_NUMBER && (p->max < 1 || p->max > PLUGIN_VALUE - 1)) p->max = PLUGIN_VALUE - 1;
        value_of(f, NULL, p->def, sizeof p->def);
        cJSON_ArrayForEach(x, cJSON_GetObjectItemCaseSensitive(f, "options")) {
            if (p->n_opt == PLUGIN_OPTIONS) break;
            snprintf(p->opt[p->n_opt].value, sizeof p->opt[0].value, "%s", str(x, "value"));
            snprintf(p->opt[p->n_opt++].label, sizeof p->opt[0].label, "%s", tr(s->man, lang, str(x, "label")));
        }
        if (is_setting(p->type)) {
            value_of(f, set, p->value, sizeof p->value);
            if (p->type == PLUGIN_F_PASSWORD && p->value[0]) {
                wipe(p->value, sizeof p->value);
                snprintf(p->value, sizeof p->value, "%s", SCHEMA_REDACTED);
            }
        } else if (is_state(p->type)) {
            for (int i = 0; i < PLUGIN_FIELDS; ++i)
                if (!strcmp(s->state[i].key, p->key))
                    snprintf(p->value, sizeof p->value, "%s%s%s", tr(s->man, lang, s->state[i].value),
                             s->state[i].detail[0] ? ", " : "", s->state[i].detail);
        }
    }
    cJSON_Delete(set);
}

int mgmt_plugins(mgmt_plugin_t *out, int max, const char *lang)
{
    int n = 0;
    long long now = mono_ms();
    pthread_mutex_lock(&L);
    for (int i = 0; i < CONFIG_PLUGINS && n < max; ++i)
        if (g_slot[i].used) fill(&g_slot[i], &out[n++], lang, now);
    pthread_mutex_unlock(&L);
    return n;
}

int mgmt_plugin_rights(mgmt_right_t *out, int max, const char *lang)
{
    int n = 0;
    pthread_mutex_lock(&L);
    for (int i = 0; i < CONFIG_PLUGINS; ++i) {
        const slot_t *s = &g_slot[i];
        const cJSON *r;
        cJSON_ArrayForEach(r, cJSON_GetObjectItemCaseSensitive(s->used ? s->man : NULL, "permissions")) {
            if (n == max) break;
            snprintf(out[n].id, sizeof out[n].id, "%s.%s", s->id, str(r, "key"));
            snprintf(out[n].plugin, sizeof out[n].plugin, "%s", tr(s->man, lang, str(s->man, "name")));
            snprintf(out[n].label, sizeof out[n].label, "%s", tr(s->man, lang, str(r, "label")));
            out[n].def = right_def(r);
            out[n++].clients = !strcmp(str(r, "type"), "clients");
        }
    }
    pthread_mutex_unlock(&L);
    return n;
}

int mgmt_plugin_count(void)
{
    int n = 0;
    pthread_mutex_lock(&L);
    for (int i = 0; i < CONFIG_PLUGINS; ++i) n += g_slot[i].used;
    pthread_mutex_unlock(&L);
    return n;
}

int mgmt_plugin_press(const char *id, const char *key)
{
    pthread_mutex_lock(&L);
    slot_t *s = slot_of(id);
    const cJSON *f = s && s->man ? field_of(s->man, key) : NULL;
    int rc = -1;
    if (f && s->pid > 0 && !s->stopping && !s->peek && ftype_of(str(f, "type")) == PLUGIN_F_BUTTON) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "op", "button");
        cJSON_AddStringToObject(o, "key", key);
        rc = tell(s, o);
    }
    pthread_mutex_unlock(&L);
    return rc;
}

/* Is `v` a value of `f`? */
static int check_value(const cJSON *f, const char *v, char *why, size_t cap)
{
    plugin_ftype_t t = ftype_of(str(f, "type"));
    int max = num(f, "max", t == PLUGIN_F_NUMBER ? 65535 : PLUGIN_VALUE - 1);
    if (t != PLUGIN_F_NUMBER && (max < 1 || max > PLUGIN_VALUE - 1)) max = PLUGIN_VALUE - 1;
    if (t == PLUGIN_F_BOOL) {
        if (!strcmp(v, "0") || !strcmp(v, "1")) return 0;
        snprintf(why, cap, "true or false");
    } else if (t == PLUGIN_F_NUMBER) {
        char *end;
        if (!*v && str(f, "placeholder")[0]) return 0;
        errno = 0;
        long x = strtol(v, &end, 10);
        if (*v && !*end && !errno && x >= num(f, "min", 0) && x <= max) return 0;
        snprintf(why, cap, "a number %d..%d", num(f, "min", 0), max);
    } else if (t == PLUGIN_F_LIST) {
        const cJSON *x;
        cJSON_ArrayForEach(x, cJSON_GetObjectItemCaseSensitive(f, "options"))
            if (!strcmp(str(x, "value"), v)) return 0;
        snprintf(why, cap, "not one of the list");
    } else {
        if (strlen(v) <= (size_t)max) return 0;
        snprintf(why, cap, "at most %d characters", max);
    }
    return -1;
}

config_rc_t mgmt_plugin_save(const char *id, const mgmt_plugin_set_t *w, schema_errors_t *errs)
{
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) return CONFIG_EIO;
    config_rc_t rc = CONFIG_ESTALE;
    for (int attempt = 0; attempt < 3 && rc == CONFIG_ESTALE; ++attempt) {
        unsigned gen = config_get(c);
        int k = 0;
        while (k < c->n_plugins && strcmp(c->plugins[k].id, id)) ++k;
        if (k == c->n_plugins) {
            if (k == CONFIG_PLUGINS) {
                schema_error(errs, "", "at most %d plugins", CONFIG_PLUGINS);
                rc = CONFIG_EINVAL;
                break;
            }
            memset(&c->plugins[k], 0, sizeof c->plugins[k]);
            snprintf(c->plugins[k].id, sizeof c->plugins[k].id, "%s", id);
            ++c->n_plugins;
        }
        config_plugin_t *p = &c->plugins[k];
        int bad = 0;
        if (w->enabled >= 0) p->enabled = w->enabled;
        cJSON *set = p->settings[0] ? cJSON_Parse(p->settings) : NULL;
        if (!cJSON_IsObject(set)) {
            cJSON_Delete(set);
            set = cJSON_CreateObject();
        }
        pthread_mutex_lock(&L);
        slot_t *s = slot_of(id);
        if (!s) {
            pthread_mutex_unlock(&L);
            cJSON_Delete(set);
            rc = CONFIG_ENOENT;
            break;
        }
        for (int i = 0; i < w->n; ++i) {
            const cJSON *f = field_of(s->man, w->key[i]);
            char why[80] = "";
            if (!f || !is_setting(ftype_of(str(f, "type")))) snprintf(why, sizeof why, "no such setting");
            else if (ftype_of(str(f, "type")) == PLUGIN_F_PASSWORD && !strcmp(w->value[i], SCHEMA_REDACTED)) continue;
            else if (check_value(f, w->value[i], why, sizeof why) == 0) {
                cJSON_DeleteItemFromObjectCaseSensitive(set, w->key[i]);
                cJSON_AddStringToObject(set, w->key[i], w->value[i]);
                continue;
            }
            schema_error(errs, w->key[i], "%s", why);
            bad = 1;
        }
        pthread_mutex_unlock(&L);
        char *t = cJSON_PrintUnformatted(set);
        cJSON_Delete(set);
        if (!t || strlen(t) >= sizeof p->settings) {
            if (t) schema_error(errs, "", "its settings are too long");
            bad = 1;
        } else {
            snprintf(p->settings, sizeof p->settings, "%s", t);
        }
        if (t) wipe(t, strlen(t));
        free(t);
        if (bad) {
            rc = CONFIG_EINVAL;
            break;
        }
        cJSON *list = schema_section_to_json(schema_section(&config_schema, "plugins"), c, 0);
        t = cJSON_PrintUnformatted(list);
        cJSON_Delete(list);
        rc = t ? config_put_json_at("plugins", t, strlen(t), gen, errs) : CONFIG_EIO;
        if (t) wipe(t, strlen(t));
        free(t);
    }
    if (rc == CONFIG_OK || rc == CONFIG_EUNSYNCED) {
        config_get(c);                          /* shown at once, not at the thread's next turn */
        take_config(c);
    }
    wipe(c, sizeof *c);
    free(c);
    wake();
    return rc;
}
