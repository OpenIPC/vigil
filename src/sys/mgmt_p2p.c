/* SPDX-License-Identifier: GPL-3.0-or-later */
/* mgmt_p2p.c — the camex clients of vigil.yaml's p2p list (mgmt_p2p.h,
 * docs/p2p.md). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "config.h"
#include "log.h"
#include "mgmt_p2p.h"
#include "sys.h"
#include "vg_thread.h"

#define TICK_MS     250
#define STOP_MS     5000            /* SIGTERM, then SIGKILL: camex takes its routes down first */
#define LOG_KEEP    (64 * 1024)     /* a client's log file is emptied beyond this */
#define LOOK_MS     10000           /* camex looked for again (installed meanwhile) */

static const char *const DIRS[] = { "/usr/bin", "/usr/sbin", "/bin", "/sbin" };

typedef struct {
    int          bound;             /* `want` is an entry to run */
    config_p2p_t want;
    config_p2p_t run;               /* what the client running was started with */
    pid_t        pid;
    int          stopping;
    long long    kill_at, next_start, up_at;
    int          fails, restarts;
    /* its log */
    long         off;
    char         part[512];
    size_t       plen;
    /* its state */
    p2p_state_t  state;
    long long    since;
    char         iface[16], address[24], client_id[32], message[160], last_err[160];
    int          n_peers;
    mgmt_p2p_peer_t peer[MGMT_P2P_PEERS];
} slot_t;

static pthread_mutex_t L = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_wake = PTHREAD_COND_INITIALIZER;
static pthread_t       g_thr;
static int             g_up, g_stop;
static int             g_first_ms = 2000, g_max_ms = 60000, g_reset_ms = 60000;

/* What the thread publishes (under L). */
static mgmt_p2p_status_t g_st[CONFIG_P2P_MAX];
static int               g_n_st;
static char              g_bin[256];        /* "" when not found */

/* The thread's own. */
static slot_t       g_slot[CONFIG_P2P_MAX];
static config_p2p_t g_cfg[CONFIG_P2P_MAX];
static int          g_n_cfg;

const char *mgmt_p2p_state_name(p2p_state_t s)
{
    static const char *const n[] = { "off", "unavailable", "connecting", "connected", "error" };
    return (unsigned)s < sizeof n / sizeof n[0] ? n[s] : "?";
}

void mgmt_p2p_set_backoff(int first_ms, int max_ms, int reset_ms)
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

/* ---- finding camex ------------------------------------------------------------------- */

static int exec_at(const char *dir, char *out, size_t cap)
{
    char rel[240], p[600];
    snprintf(rel, sizeof rel, "%.200s/camex", dir);
    struct stat st;
    if (stat(sys_path(p, sizeof p, rel), &st) < 0 || !S_ISREG(st.st_mode) || access(p, X_OK) < 0) return 0;
    snprintf(out, cap, "%s", rel);
    return 1;
}

/* camex's path on the system (without the root): PATH's directories
 * first, then the usual ones. */
static int look_up(char *out, size_t cap)
{
    const char *path = getenv("PATH");
    char dirs[512];
    snprintf(dirs, sizeof dirs, "%s", path ? path : "");
    for (char *save = NULL, *d = strtok_r(dirs, ":", &save); d; d = strtok_r(NULL, ":", &save))
        if (d[0] == '/' && exec_at(d, out, cap)) return 1;
    for (size_t i = 0; i < sizeof DIRS / sizeof DIRS[0]; ++i)
        if (exec_at(DIRS[i], out, cap)) return 1;
    out[0] = 0;
    return 0;
}

int mgmt_p2p_available(char *path, size_t cap)
{
    pthread_mutex_lock(&L);
    int up = g_up;
    char p[256];
    snprintf(p, sizeof p, "%s", g_bin);
    pthread_mutex_unlock(&L);
    if (!up && !p[0]) look_up(p, sizeof p);         /* not running (a tool, a test) */
    if (path && cap) snprintf(path, cap, "%s", p);
    return p[0] != 0;
}

/* ---- a client's files ------------------------------------------------------------------ */

static void file_of(int i, const char *ext, char *out, size_t cap)
{
    snprintf(out, cap, "/tmp/vigil-p2p-%d.%s", i, ext);
}

static void unlink_at(const char *path)
{
    char p[300];
    unlink(sys_path(p, sizeof p, path));
}

/* When process `pid` started (/proc/<pid>/stat's 22nd field, clock ticks
 * after boot): with the pid, which process it is. 0 when not known. */
static unsigned long long started_at(long pid)
{
    char p[64], buf[1024];
    snprintf(p, sizeof p, "/proc/%ld/stat", pid);
    if (sys_read(p, buf, sizeof buf) <= 0) return 0;
    const char *f = strrchr(buf, ')');      /* past the name, which may hold spaces and ')' */
    if (!f) return 0;
    ++f;
    for (int k = 3; k <= 22; ++k) {         /* the state is the 3rd */
        while (*f == ' ') ++f;
        if (!*f) return 0;
        if (k == 22) return strtoull(f, NULL, 10);
        while (*f && *f != ' ') ++f;
    }
    return 0;
}

/* A client a vigild before this one left running: its pid file names it
 * and when it started, and that process is still a camex. A pid alone is
 * not enough: the client may have ended and its pid gone to another
 * camex since (a pid file in /tmp outlives its process when vigild was
 * killed). */
static void stop_leftover(int i)
{
    char pf[64], buf[64], comm[64];
    file_of(i, "pid", pf, sizeof pf);
    long pid = 0;
    unsigned long long t0 = 0;
    if (sys_read(pf, buf, sizeof buf) <= 0 || sscanf(buf, "%ld %llu", &pid, &t0) != 2) pid = 0;
    unlink_at(pf);
    if (pid <= 1 || !t0) return;
    char cp[64];
    snprintf(cp, sizeof cp, "/proc/%ld/comm", pid);
    if (strcmp(sys_read_line(cp, comm, sizeof comm), "camex") != 0) return;
    if (started_at(pid) != t0) {
        vg_log("p2p: pid %ld is not the camex client the vigild before started: left running", pid);
        return;
    }
    vg_log("p2p: stopping the camex client (pid %ld) left by the vigild before", pid);
    kill((pid_t)pid, SIGTERM);
    for (int k = 0; k < STOP_MS / 100 && kill((pid_t)pid, 0) == 0; ++k) {
        /* Ours to reap only if this vigild started it (a test's child). */
        waitpid((pid_t)pid, NULL, WNOHANG);
        usleep(100 * 1000);
    }
    if (kill((pid_t)pid, 0) == 0) kill((pid_t)pid, SIGKILL);
    waitpid((pid_t)pid, NULL, WNOHANG);
}

/* ---- what camex says ------------------------------------------------------------------- */

static void set_state(slot_t *s, p2p_state_t st)
{
    if (s->state != st) s->since = (long long)time(NULL);
    s->state = st;
}

static mgmt_p2p_peer_t *peer_of(slot_t *s, const char *id)
{
    for (int i = 0; i < s->n_peers; ++i)
        if (!strcmp(s->peer[i].id, id)) return &s->peer[i];
    if (s->n_peers >= MGMT_P2P_PEERS) return NULL;
    mgmt_p2p_peer_t *p = &s->peer[s->n_peers++];
    memset(p, 0, sizeof *p);
    snprintf(p->id, sizeof p->id, "%s", id);
    return p;
}

static int starts(const char *s, const char *pre) { return !strncmp(s, pre, strlen(pre)); }

/* One line of camex's output: "18:31:02 [INFO]  Tunnel up: tun0 ...". */
static void parse_line(slot_t *s, const char *line, long long now)
{
    char lvl = 0;
    const char *t = line;
    const char *b = strstr(line, " [");
    if (b && b - line <= 8 && strchr(b, ']')) {     /* the time and the level */
        lvl = b[2];
        t = strchr(b, ']') + 1;
    }
    while (*t == ' ') ++t;
    if (!*t) return;
    char id[32];
    if (starts(t, "Tunnel up: ")) {
        char ifn[16] = "", addr[24] = "";
        if (sscanf(t + 11, "%15s %23[^,]", ifn, addr) >= 1) {
            snprintf(s->iface, sizeof s->iface, "%s", ifn);
            if (addr[0]) snprintf(s->address, sizeof s->address, "%s", addr);
        }
        s->message[0] = 0;
        s->up_at = now;
        if (s->state != P2P_CONNECTED) vg_log("p2p: %s: connected, %s %s", s->want.name, s->iface, s->address);
        set_state(s, P2P_CONNECTED);
    } else if (starts(t, "Received config from server: ")) {
        char addr[24] = "";
        if (sscanf(t + 29, "%23[^,]", addr) == 1) snprintf(s->address, sizeof s->address, "%s", addr);
    } else if (starts(t, "Connection to server ") && strstr(t, " established")) {
        if (s->iface[0]) {
            s->message[0] = 0;
            set_state(s, P2P_CONNECTED);
        }
    } else if (starts(t, "Connection lost") || starts(t, "Reconnecting to server") ||
               starts(t, "No answer from server") || starts(t, "Cannot reach server")) {
        if (s->state == P2P_CONNECTED) vg_log("p2p: %s: %s", s->want.name, t);
        if (s->state != P2P_ERROR || lvl == 'E') {
            /* "Reconnecting" says less than the line before it. */
            if (!starts(t, "Reconnecting") || s->state == P2P_CONNECTED || !s->message[0])
                snprintf(s->message, sizeof s->message, "%.159s", t);
            set_state(s, P2P_CONNECTING);
        }
    } else if (starts(t, "camex ") && strstr(t, ", client ")) {
        if (sscanf(strstr(t, ", client ") + 9, "%31s", id) == 1) snprintf(s->client_id, sizeof s->client_id, "%s", id);
    } else if (starts(t, "Client ID ")) {
        if (sscanf(t + 10, "%31[^: ]", id) == 1) snprintf(s->client_id, sizeof s->client_id, "%s", id);
    } else if (starts(t, "Mesh: peer ")) {
        const char *r = t + 11;
        size_t n = strcspn(r, " ");
        snprintf(id, sizeof id, "%.*s", (int)(n < 31 ? n : 31), r);
        mgmt_p2p_peer_t *p = peer_of(s, id);
        r += n;
        if (p && starts(r, " direct at ")) {
            p->direct = 1;
            snprintf(p->addr, sizeof p->addr, "%.47s", r + 11);
        } else if (p) {
            p->direct = 0;
            p->addr[0] = 0;
        }
    } else if (lvl == 'E') {
        /* What it ends with says nothing of why. */
        if (strcmp(t, "Initialization failed") != 0 && strcmp(t, "Client stopped") != 0)
            snprintf(s->last_err, sizeof s->last_err, "%.159s", t);
        if (s->state != P2P_CONNECTED) {
            if (s->state != P2P_ERROR) vg_log("p2p: %s: %s", s->want.name, s->last_err);
            set_state(s, P2P_ERROR);
            snprintf(s->message, sizeof s->message, "%s", s->last_err);
        }
    } else if (lvl == 'W' && s->state == P2P_CONNECTING) {
        snprintf(s->message, sizeof s->message, "%.159s", t);
    } else if (!lvl) {
        /* Not camex's own words: the shell's "not found", a crash. */
        snprintf(s->last_err, sizeof s->last_err, "%.159s", t);
    }
}

/* The client's new output. */
static void read_log(int i, slot_t *s, long long now)
{
    char lf[64], p[300];
    file_of(i, "log", lf, sizeof lf);
    int fd = open(sys_path(p, sizeof p, lf), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    struct stat st;
    if (fstat(fd, &st) == 0 && st.st_size < s->off) {
        s->off = 0;
        s->plen = 0;
    }
    char buf[4096];
    ssize_t n;
    while ((n = pread(fd, buf, sizeof buf, s->off)) > 0) {
        s->off += n;
        for (ssize_t k = 0; k < n; ++k) {
            if (buf[k] == '\n' || s->plen + 1 >= sizeof s->part) {
                s->part[s->plen] = 0;
                if (s->plen && s->part[s->plen - 1] == '\r') s->part[s->plen - 1] = 0;
                parse_line(s, s->part, now);
                s->plen = 0;
                if (buf[k] == '\n') continue;
            }
            s->part[s->plen++] = buf[k];
        }
    }
    close(fd);
    /* camex appends (O_APPEND): emptied, the file goes on from its start. */
    if (s->off > LOG_KEEP && truncate(p, 0) == 0) s->off = 0;
}

/* ---- starting and stopping ---------------------------------------------------------------- */

static int same_run(const config_p2p_t *a, const config_p2p_t *b)
{
    return !strcmp(a->server, b->server) && a->port == b->port && !strcmp(a->network, b->network) &&
           !strcmp(a->server_pubkey, b->server_pubkey) && !strcmp(a->client_id, b->client_id) &&
           !strcmp(a->options, b->options);
}

static void wipe(void *p, size_t n)
{
    volatile unsigned char *v = p;
    while (n--) *v++ = 0;
}

static void start(int i, slot_t *s, const char *bin, long long now)
{
    const config_p2p_t *c = &s->want;
    char prog[300], host[160], port[24], net[80], key[64], name[48], obuf[256], err[160];
    const char *argv[32];
    int n = 0;
    sys_path(prog, sizeof prog, bin);
    argv[n++] = prog;
    snprintf(host, sizeof host, "--server-host=%s", c->server);
    snprintf(port, sizeof port, "--port=%d", c->port);
    /* The key, on the command line: camex reads it nowhere else, and
     * overwrites it there at once (mgmt_p2p.h). */
    snprintf(net, sizeof net, "--network=%s", c->network);
    argv[n++] = host;
    argv[n++] = port;
    argv[n++] = net;
    if (c->server_pubkey[0]) {
        snprintf(key, sizeof key, "--server-pubkey=%s", c->server_pubkey);
        argv[n++] = key;
    }
    if (c->client_id[0]) {
        snprintf(name, sizeof name, "--name=%s", c->client_id);
        argv[n++] = name;
    }
    int k = config_p2p_options(c->options, obuf, sizeof obuf, argv + n, 32 - n - 1, err, sizeof err);
    if (k > 0) n += k;
    argv[n] = NULL;

    if (!c->server_pubkey[0]) {
        /* camex keeps the key a server gave first in its known_servers,
         * but does not make the directory. */
        char kd[300];
        mkdir(sys_path(kd, sizeof kd, "/etc/camex"), 0700);
    }
    char lf[64];
    file_of(i, "log", lf, sizeof lf);
    s->off = 0;
    s->plen = 0;
    s->iface[0] = s->address[0] = s->client_id[0] = s->last_err[0] = 0;
    s->n_peers = 0;
    s->run = *c;
    pid_t pid = k < 0 ? -1 : sys_ops()->spawn(argv, lf);
    int e = errno;
    wipe(net, sizeof net);
    if (pid < 0) {
        snprintf(s->last_err, sizeof s->last_err, "cannot start camex: %.130s", k < 0 ? err : strerror(e));
        s->pid = 0;
        ++s->fails;
        long long d = (long long)g_first_ms << (s->fails - 1 < 10 ? s->fails - 1 : 10);
        s->next_start = now + (d < g_max_ms ? d : g_max_ms);
        snprintf(s->message, sizeof s->message, "%s", s->last_err);
        set_state(s, P2P_ERROR);
        vg_log("p2p: %s: %s", c->name, s->last_err);
        return;
    }
    s->pid = pid;
    s->stopping = 0;
    s->up_at = 0;
    s->message[0] = 0;
    set_state(s, P2P_CONNECTING);
    char pf[64], txt[48], werr[200];
    file_of(i, "pid", pf, sizeof pf);
    snprintf(txt, sizeof txt, "%d %llu\n", (int)pid, started_at(pid));
    if (sys_write(pf, txt, strlen(txt), 0644, werr, sizeof werr) < 0) vg_log("p2p: %s", werr);
    vg_log("p2p: %s: camex started (pid %d), server %s:%d", c->name, (int)pid, c->server, c->port);
}

/* Reap a client that ended: on purpose, or by itself (a pause, then
 * again). */
static void reaped(int i, slot_t *s, int status, long long now)
{
    char pf[64];
    file_of(i, "pid", pf, sizeof pf);
    unlink_at(pf);
    read_log(i, s, now);
    s->pid = 0;
    if (s->stopping) {
        s->stopping = 0;
        vg_log("p2p: %s: camex stopped", s->want.name);
        set_state(s, P2P_OFF);
        return;
    }
    /* Up for a while: this end starts the pauses over. */
    if (s->up_at && now - s->up_at >= g_reset_ms) s->fails = 0;
    ++s->fails;
    ++s->restarts;
    long long d = (long long)g_first_ms << (s->fails - 1 < 10 ? s->fails - 1 : 10);
    if (d > g_max_ms) d = g_max_ms;
    s->next_start = now + d;
    char how[64];
    if (WIFEXITED(status)) snprintf(how, sizeof how, "camex ended (exit status %d)", WEXITSTATUS(status));
    else snprintf(how, sizeof how, "camex ended (signal %d)", WIFSIGNALED(status) ? WTERMSIG(status) : 0);
    snprintf(s->message, sizeof s->message, "%s", s->last_err[0] ? s->last_err : how);
    set_state(s, P2P_ERROR);
    vg_log("p2p: %s: %s%s%s; again in %.1f s", s->want.name, how, s->last_err[0] ? ": " : "", s->last_err,
           (double)d / 1000);
}

static void stop_now(slot_t *s, long long now)
{
    if (s->pid <= 0 || s->stopping) return;
    kill(s->pid, SIGTERM);
    s->stopping = 1;
    s->kill_at = now + STOP_MS;
}

/* Entries to slots: one with the same command line keeps its client (a
 * rename, another entry changed), then one of the same name (it changed:
 * stopped and started again), then a free one. */
static void bind_slots(void)
{
    int taken[CONFIG_P2P_MAX] = { 0 }, done[CONFIG_P2P_MAX] = { 0 };
    for (int e = 0; e < g_n_cfg; ++e) {
        if (!g_cfg[e].enabled) continue;
        for (int i = 0; i < CONFIG_P2P_MAX && !done[e]; ++i)
            if (!taken[i] && g_slot[i].bound && same_run(&g_slot[i].want, &g_cfg[e])) {
                g_slot[i].want = g_cfg[e];
                taken[i] = done[e] = 1;
            }
    }
    for (int e = 0; e < g_n_cfg; ++e) {
        if (!g_cfg[e].enabled || done[e]) continue;
        for (int i = 0; i < CONFIG_P2P_MAX && !done[e]; ++i)
            if (!taken[i] && g_slot[i].bound && !strcmp(g_slot[i].want.name, g_cfg[e].name)) {
                g_slot[i].want = g_cfg[e];
                g_slot[i].fails = 0;
                g_slot[i].next_start = 0;
                taken[i] = done[e] = 1;
            }
    }
    for (int i = 0; i < CONFIG_P2P_MAX; ++i)
        if (!taken[i]) g_slot[i].bound = 0;
    for (int e = 0; e < g_n_cfg; ++e) {
        if (!g_cfg[e].enabled || done[e]) continue;
        for (int i = 0; i < CONFIG_P2P_MAX && !done[e]; ++i)
            if (!taken[i]) {
                slot_t *s = &g_slot[i];
                s->bound = 1;
                s->want = g_cfg[e];
                s->fails = 0;
                s->restarts = 0;
                s->next_start = 0;
                if (!s->pid) {
                    /* Nothing of the entry it held before. */
                    s->message[0] = s->iface[0] = s->address[0] = s->client_id[0] = s->last_err[0] = 0;
                    s->n_peers = 0;
                    s->state = P2P_OFF;
                }
                taken[i] = done[e] = 1;
            }
    }
}

static void step(long long now, int can_run)
{
    for (int i = 0; i < CONFIG_P2P_MAX; ++i) {
        slot_t *s = &g_slot[i];
        if (s->pid > 0) {
            int status = 0;
            pid_t w = waitpid(s->pid, &status, WNOHANG);
            if (w == s->pid || (w < 0 && errno == ECHILD)) {
                reaped(i, s, status, now);
            } else {
                read_log(i, s, now);
                if (!s->stopping && (!s->bound || !can_run || !same_run(&s->run, &s->want))) stop_now(s, now);
                if (s->stopping && now >= s->kill_at) {
                    kill(s->pid, SIGKILL);
                    s->kill_at = now + STOP_MS;
                }
            }
        }
        if (s->bound && s->pid <= 0 && can_run && now >= s->next_start) start(i, s, g_bin, now);
    }
}

/* The entries' states for the readers. */
static void publish(int managed, long long now)
{
    mgmt_p2p_status_t st[CONFIG_P2P_MAX];
    memset(st, 0, sizeof st);
    for (int e = 0; e < g_n_cfg; ++e) {
        mgmt_p2p_status_t *o = &st[e];
        snprintf(o->name, sizeof o->name, "%.23s", g_cfg[e].name);
        o->enabled = g_cfg[e].enabled;
        const slot_t *s = NULL;
        for (int i = 0; i < CONFIG_P2P_MAX && !s; ++i)
            if (g_slot[i].bound && !strcmp(g_slot[i].want.name, g_cfg[e].name)) s = &g_slot[i];
        if (!o->enabled || !s) {
            o->state = P2P_OFF;
            continue;
        }
        if (!g_bin[0] || !managed) {
            o->state = P2P_UNAVAILABLE;
            snprintf(o->message, sizeof o->message, "%s",
                     !managed ? "vigild does not manage this system" : "camex is not on this image");
            continue;
        }
        o->state = s->pid > 0 || s->state == P2P_ERROR ? s->state : P2P_CONNECTING;
        if (s->stopping) o->state = P2P_CONNECTING;     /* changed: started again in a moment */
        o->since = s->since;
        snprintf(o->iface, sizeof o->iface, "%s", s->iface);
        snprintf(o->address, sizeof o->address, "%s", s->address);
        snprintf(o->client_id, sizeof o->client_id, "%s", s->client_id);
        snprintf(o->message, sizeof o->message, "%s", s->message);
        o->pid = s->pid > 0 ? (int)s->pid : 0;
        o->restarts = s->restarts;
        if (s->pid <= 0 && s->next_start > now) o->retry_in = (int)((s->next_start - now + 999) / 1000);
        o->n_peers = s->n_peers;
        memcpy(o->peer, s->peer, sizeof o->peer);
    }
    pthread_mutex_lock(&L);
    memcpy(g_st, st, sizeof st);
    g_n_st = g_n_cfg;
    pthread_mutex_unlock(&L);
    wipe(st, sizeof st);
}

static void *thread_main(void *arg)
{
    vg_thread_name("p2p");
    (void)arg;
    for (int i = 0; i < CONFIG_P2P_MAX; ++i) stop_leftover(i);
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) return NULL;
    unsigned gen = 0;
    int have_gen = 0;
    long long looked = 0;
    char bin[256] = "";
    pthread_mutex_lock(&L);
    while (!g_stop) {
        pthread_mutex_unlock(&L);
        long long now = mono_ms();
        unsigned g = config_generation();
        if (!have_gen || g != gen) {
            gen = config_get(c);
            have_gen = 1;
            g_n_cfg = c->n_p2ps;
            memcpy(g_cfg, c->p2p, sizeof g_cfg);
            wipe(c, sizeof *c);
            bind_slots();
            looked = 0;
        }
        if (!looked || now - looked >= LOOK_MS) {
            char was[256];
            snprintf(was, sizeof was, "%s", bin);
            look_up(bin, sizeof bin);
            if (strcmp(was, bin) != 0) {
                if (bin[0]) vg_log("p2p: the client is %s", bin);
                else if (was[0]) vg_log("p2p: %s is gone", was);
            }
            looked = now;
            pthread_mutex_lock(&L);
            snprintf(g_bin, sizeof g_bin, "%s", bin);
            pthread_mutex_unlock(&L);
        }
        int managed = sys_managed();
        step(now, managed && bin[0]);
        publish(managed, now);
        pthread_mutex_lock(&L);
        if (g_stop) break;
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += TICK_MS * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&g_wake, &L, &ts);
    }
    pthread_mutex_unlock(&L);

    /* Every client stopped, and waited for. */
    long long now = mono_ms();
    for (int i = 0; i < CONFIG_P2P_MAX; ++i) {
        g_slot[i].bound = 0;
        stop_now(&g_slot[i], now);
    }
    for (int left = 1; left;) {
        left = 0;
        now = mono_ms();
        for (int i = 0; i < CONFIG_P2P_MAX; ++i) {
            slot_t *s = &g_slot[i];
            if (s->pid <= 0) continue;
            int status = 0;
            pid_t w = waitpid(s->pid, &status, WNOHANG);
            if (w == s->pid || (w < 0 && errno == ECHILD)) {
                reaped(i, s, status, now);
                continue;
            }
            if (now >= s->kill_at) {
                kill(s->pid, SIGKILL);
                s->kill_at = now + STOP_MS;
            }
            left = 1;
        }
        if (left) usleep(50 * 1000);
    }
    free(c);
    return NULL;
}

int mgmt_p2p_init(void)
{
    pthread_mutex_lock(&L);
    if (g_up) {
        pthread_mutex_unlock(&L);
        return 0;
    }
    g_stop = 0;
    g_n_st = 0;
    memset(g_slot, 0, sizeof g_slot);
    g_n_cfg = 0;
    pthread_mutex_unlock(&L);
    if (pthread_create(&g_thr, NULL, thread_main, NULL) != 0) return -1;
    pthread_mutex_lock(&L);
    g_up = 1;
    pthread_mutex_unlock(&L);
    return 0;
}

void mgmt_p2p_shutdown(void)
{
    pthread_mutex_lock(&L);
    if (!g_up) {
        pthread_mutex_unlock(&L);
        return;
    }
    g_stop = 1;
    pthread_cond_broadcast(&g_wake);
    pthread_mutex_unlock(&L);
    pthread_join(g_thr, NULL);
    pthread_mutex_lock(&L);
    g_up = 0;
    g_n_st = 0;
    memset(g_st, 0, sizeof g_st);
    pthread_mutex_unlock(&L);
    wipe(g_cfg, sizeof g_cfg);
    wipe(g_slot, sizeof g_slot);
}

int mgmt_p2p_status(mgmt_p2p_status_t *out, int max)
{
    pthread_mutex_lock(&L);
    int n = g_n_st < max ? g_n_st : max;
    if (n > 0) memcpy(out, g_st, sizeof *out * (size_t)n);
    int up = g_up;
    pthread_mutex_unlock(&L);
    if (up) return n;
    /* No thread (a tool, the API's tests): the settings, nothing running. */
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) return 0;
    config_get(c);
    n = c->n_p2ps < max ? c->n_p2ps : max;
    char bin[256];
    int have = look_up(bin, sizeof bin), managed = sys_managed();
    for (int i = 0; i < n; ++i) {
        memset(&out[i], 0, sizeof out[i]);
        snprintf(out[i].name, sizeof out[i].name, "%.23s", c->p2p[i].name);
        out[i].enabled = c->p2p[i].enabled;
        out[i].state = !out[i].enabled ? P2P_OFF : P2P_UNAVAILABLE;
        if (out[i].enabled)
            snprintf(out[i].message, sizeof out[i].message, "%s",
                     !have ? "camex is not on this image" : !managed ? "vigild does not manage this system"
                                                                    : "not started");
    }
    wipe(c, sizeof *c);
    free(c);
    return n;
}
