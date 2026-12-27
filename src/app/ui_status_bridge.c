/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_status_bridge.c — Operation -> Status's samples (ui_model.h:
 * ui_status_t), taken every UI_STAT_MS by a thread of their own from
 * vigild's start, so the page's graphs are full when it opens and a slow
 * read (a share's statvfs, a disk list) never holds the UI up.
 *
 * Every 2 s: the CPU (sys_stat.h), memory and the decoders' heap
 * (hal_dec_stats), each interface's and disk's traffic, the cameras'
 * incoming bitrate, the recording targets (the store's table in RAM:
 * nothing is read from the disks), active alarms (not those acknowledged). Every 30 s: which disks
 * there are, which of them hold a recording pool, and their last SMART
 * reading (cached by mgmt: never a new read, never a scan). */
#define _DEFAULT_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#include "recdet.h"
#include "ai_img.h"
#include "alarm.h"
#include "channel.h"
#include "hal_decoder.h"
#include "log.h"
#include "mgmt.h"
#include "mgmt_p2p.h"
#include "rec_store.h"
#include "sys.h"
#include "sys_net.h"
#include "sys_stat.h"
#include "ui_bridge.h"
#include "vg_thread.h"
#include "ui_i18n.h"

_Static_assert(UI_STAT_N == STAT_HIST_N, "a graph is the ring");
_Static_assert(UI_STAT_NONE == STAT_NONE, "unknown samples");

#define DISKS_EVERY 30                      /* s between looks at the disks and their SMART */

/* A share's room, looked at with the disks. */
typedef struct {
    char name[24];
    int  pool;
    unsigned long long size, used;
} room_t;

/* A list item's two rings, kept by name across the lists' changes. */
typedef struct {
    char        name[32];
    stat_hist_t a, b;
} keyed_t;

static struct {
    pthread_mutex_t lock;
    pthread_t       thread;
    int             running;
    /* Set by stop, read by the sampler (atomic: no lock between them);
     * done set by the sampler as it returns. */
    atomic_int      stop, done;
    int             have;                   /* a sample was taken */
    ui_status_t     cur;                    /* the figures (its graphs unused) */
    stat_hist_t     load, temp, mem, heap, in, rec, dec, alarm, share;
    room_t          room[UI_STAT_SHARES];
    int             n_room;
    keyed_t         dk[UI_STAT_DISKS], ik[UI_STAT_IFS], tk[UI_STAT_TARGETS];
} g = { .lock = PTHREAD_MUTEX_INITIALIZER };

/* `k` (n_old items) in the order of `names` (n): each item's rings follow
 * its name, a new name starts empty. */
#define MAX2(a, b) ((a) > (b) ? (a) : (b))
static void rekey(keyed_t *k, int n_old, const char names[][32], int n)
{
    static keyed_t tmp[MAX2(UI_STAT_DISKS, MAX2(UI_STAT_IFS, UI_STAT_TARGETS))];
    for (int i = 0; i < n; ++i) {
        const char *name = names[i];
        int found = -1;
        for (int j = 0; j < n_old && found < 0; ++j)
            if (!strcmp(k[j].name, name)) found = j;
        if (found >= 0) tmp[i] = k[found];
        else {
            memset(&tmp[i], 0, sizeof tmp[i]);
            snprintf(tmp[i].name, sizeof tmp[i].name, "%s", name);
        }
    }
    memcpy(k, tmp, (size_t)n * sizeof *k);
}

static int32_t clamp32(unsigned long long v) { return v > INT32_MAX ? INT32_MAX : (int32_t)v; }

static int32_t permille(unsigned long long part, unsigned long long whole)
{
    return whole ? (int32_t)(part * 1000 / whole) : STAT_NONE;
}

/* ---- the disks, every DISKS_EVERY s ----------------------------------------------------- */

static void disks_look(ui_status_t *s)
{
    const ui_mgmt_t *m = ui_mgmt_model();
    ui_disk_t *d = calloc(32, sizeof *d);
    ui_rec_target_t *t = calloc(UI_STAT_TARGETS * 2, sizeof *t);
    ui_smart_t *sm = malloc(sizeof *sm);
    int n = 0;
    if (!d || !t || !sm) goto out;
    int nd = m->disks(d, 32), nt = m->rec_targets(t, UI_STAT_TARGETS * 2);
    ui_stat_disk_t rows[UI_STAT_DISKS];
    for (int i = 0; i < nd && n < UI_STAT_DISKS; ++i) {
        const ui_disk_t *w = &d[i];
        if (w->is_part || w->system) continue;
        ui_stat_disk_t *r = &rows[n++];
        memset(r, 0, sizeof *r);
        snprintf(r->name, sizeof r->name, "%s", w->name);
        snprintf(r->what, sizeof r->what, "%s", w->model);
        r->usb = w->usb;
        r->health = r->temp = -1;
        int mounted = 0, ro = w->ro;
        unsigned long long fs_total = 0, fs_avail = 0;
        for (int j = i; j < nd; ++j) {
            const ui_disk_t *p = &d[j];
            if (j != i && strcmp(p->parent, w->name)) continue;
            if (p->mnt[0]) {
                mounted = 1;
                fs_total += p->total;
                fs_avail += p->avail;
            }
            ro |= !strcmp(p->state, "read-only");
            /* Its pools: targets on this disk or one of its partitions. */
            for (int k = 0; k < nt; ++k) {
                if (!t[k].dev[0] || strcmp(t[k].dev, p->name)) continue;
                r->pool = 1;
                r->size += t[k].size;
                r->used += t[k].used;
                if (t[k].fault && !r->fault) {
                    r->fault = 1;
                    snprintf(r->state, sizeof r->state, "%s", t[k].state);
                }
                if (t[k].health >= 0 && t[k].health > r->health) r->health = t[k].health;
            }
        }
        if (!r->pool) {
            r->size = fs_total;
            r->used = fs_total - fs_avail;
        }
        if (!r->state[0]) {
            if (ro) snprintf(r->state, sizeof r->state, "read-only");
            else if (!mounted && !r->pool) snprintf(r->state, sizeof r->state, "not mounted");
        }
        if (m->smart_get && m->smart_get(w->name, sm) == 0 && sm->available) {
            r->health = sm->verdict;
            r->temp = sm->temp;
        }
    }
    /* The network shares' room, or their pool's when a target records
     * onto one. A share that does not answer holds this thread up, not
     * the UI. */
    mgmt_nas_status_t ns[UI_STAT_SHARES];
    int nn = mgmt_nas_status(ns, UI_STAT_SHARES);
    room_t room[UI_STAT_SHARES];
    for (int i = 0; i < nn; ++i) {
        room_t *r = &room[i];
        memset(r, 0, sizeof *r);
        snprintf(r->name, sizeof r->name, "%.23s", ns[i].name);
        size_t ml = strlen(ns[i].mount);
        for (int k = 0; k < nt; ++k)
            if (!strncmp(t[k].path, ns[i].mount, ml) && (t[k].path[ml] == '/' || !t[k].path[ml])) {
                r->pool = 1;
                r->size += t[k].size;
                r->used += t[k].used;
            }
        struct statvfs fs;
        char p[256];
        if (!r->pool && ns[i].mounted && statvfs(sys_path(p, sizeof p, ns[i].mount), &fs) == 0) {
            r->size = (unsigned long long)fs.f_blocks * fs.f_frsize;
            r->used = r->size - (unsigned long long)fs.f_bavail * fs.f_frsize;
        }
    }
    pthread_mutex_lock(&g.lock);
    char names[UI_STAT_DISKS][32];
    for (int i = 0; i < n; ++i) memcpy(names[i], rows[i].name, 32);
    rekey(g.dk, s->n_disks, (const char (*)[32])names, n);
    for (int i = 0; i < n; ++i) s->disk[i] = rows[i];
    s->n_disks = n;
    memcpy(g.room, room, (size_t)nn * sizeof *room);
    g.n_room = nn;
    pthread_mutex_unlock(&g.lock);
out:
    free(d);
    free(t);
    free(sm);
}

/* ---- every UI_STAT_MS ------------------------------------------------------------------ */

static const char *target_state(const rec_target_status_t *t, int *fault)
{
    *fault = t->fault != 0;
    switch (t->state) {
    case RP_READY: return t->writing ? "recording" : "ready";
    case RP_READONLY: return "read-only";
    case RP_OFFLINE: *fault = 1; return "offline";
    case RP_WAITING: return t->place[0] ? t->place : "waiting for disk";
    case RP_ERROR: *fault = 1; return "error";
    default: return "off";
    }
}

static struct {
    sys_cpu_t     cpu;
    int           have_cpu;
    sys_counter_t net[SYS_COUNTERS_MAX], dsk[SYS_COUNTERS_MAX];
    int           n_net, n_dsk;
    struct timespec at;
} p;                                        /* the previous readings (the thread's own) */

static unsigned ms_since(const struct timespec *a, const struct timespec *b)
{
    long long ms = (b->tv_sec - a->tv_sec) * 1000LL + (b->tv_nsec - a->tv_nsec) / 1000000;
    return ms > 0 ? (unsigned)ms : 0;
}

static int is_vlan(const char *ifname)
{
    char p[64];
    snprintf(p, sizeof p, "/proc/net/vlan/%.31s", ifname);
    return net_vlan_id(ifname, NULL, 0) || access(p, F_OK) == 0;
}

static int name_cmp(const void *a, const void *b) { return strcmp(a, b); }

static void sample(time_t started)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    unsigned ms = p.at.tv_sec ? ms_since(&p.at, &now) : 0;

    sys_cpu_t cpu;
    int load = -1;
    if (sys_cpu_read(&cpu) == 0) {
        if (p.have_cpu) load = sys_cpu_load(&p.cpu, &cpu);
        p.cpu = cpu;
        p.have_cpu = 1;
    }
    int32_t temp = sys_temp_read(NULL, 0);
    if (temp == STAT_NONE) {
        int t = hal_soc_temp();
        if (t != HAL_TEMP_NONE) temp = t;
    }
    sys_mem_t mem = { 0, 0 };
    sys_mem_read(&mem);
    hal_dec_stats_t dec;
    hal_dec_stats(&dec);

    sys_counter_t net[SYS_COUNTERS_MAX], dsk[SYS_COUNTERS_MAX];
    int n_net = sys_netdev_read(net, SYS_COUNTERS_MAX), n_dsk = sys_diskstats_read(dsk, SYS_COUNTERS_MAX);

    /* The interfaces that ever moved a byte (no idle tunnels or bridges'
     * slaves at 0), but no VLAN: its port counts the same bytes. */
    char if_names[UI_STAT_IFS][32];
    int n_if = 0;
    for (int i = 0; i < n_net && n_if < UI_STAT_IFS; ++i)
        if ((net[i].in || net[i].out) && !is_vlan(net[i].name)) snprintf(if_names[n_if++], 32, "%.31s", net[i].name);
    /* By name: the kernel lists them in no order of use. */
    qsort(if_names, (size_t)n_if, sizeof if_names[0], name_cmp);

    rec_target_status_t *ts = calloc(REC_TARGETS, sizeof *ts);
    int nt = ts ? rec_store_targets(ts, REC_TARGETS) : 0;
    if (nt > UI_STAT_TARGETS) nt = UI_STAT_TARGETS;

    unsigned in_kbps = 0;
    for (int i = 0; i < CHANNEL_MAX; ++i) {
        channel_status_t cs;
        channels_status(i, &cs);
        if (cs.configured) in_kbps += cs.main_kbps + cs.sub_kbps;
    }
    mgmt_p2p_status_t ps[CONFIG_P2P_MAX];
    int np = mgmt_p2p_status(ps, CONFIG_P2P_MAX), p2p_set = 0, p2p_up = 0;
    for (int i = 0; i < np; ++i) {
        p2p_set += ps[i].enabled;
        p2p_up += ps[i].enabled && ps[i].state == P2P_CONNECTED;
    }
    mgmt_nas_status_t ns[UI_STAT_SHARES];
    int nn = mgmt_nas_status(ns, UI_STAT_SHARES);
    alarm_entry_t al[ALARM_ACTIVE_MAX];
    int na = alarm_list(al, ALARM_ACTIVE_MAX), active = 0;
    for (int i = 0; i < na; ++i) active += al[i].active && !al[i].acked;

    pthread_mutex_lock(&g.lock);
    ui_status_t *s = &g.cur;
    s->now = time(NULL);
    s->load = load;
    s->temp = temp;
    stat_hist_push(&g.load, load >= 0 ? load : STAT_NONE);
    stat_hist_push(&g.temp, temp);
    s->mem_total = mem.total;
    s->mem_used = mem.total - mem.avail;
    stat_hist_push(&g.mem, permille(s->mem_used, s->mem_total));
    s->heap_total = dec.heap_total;
    s->heap_free = dec.heap_free;
    stat_hist_push(&g.heap, dec.heap_total > 0 && dec.heap_free >= 0
                                ? permille((unsigned long long)(dec.heap_total - dec.heap_free),
                                           (unsigned long long)dec.heap_total)
                                : STAT_NONE);
    s->dec_open = dec.open;
    s->dec_max = dec.max;
    {
        recdet_status_t *rs = calloc(1, sizeof *rs);
        s->npu = 0;
        if (rs) {
            recdet_status(rs);
            s->npu = rs->kinds != 0;
            s->npu_pct = rs->actual_pct;
            free(rs);
        }
    }
    stat_hist_push(&g.dec, dec.open);

    rekey(g.ik, s->n_ifs, (const char (*)[32])if_names, n_if);
    s->n_ifs = n_if;
    for (int i = 0; i < n_if; ++i) {
        ui_stat_if_t *f = &s->ifs[i];
        snprintf(f->name, sizeof f->name, "%.15s", if_names[i]);
        unsigned long long rx = 0, tx = 0;
        int ok = ms && sys_counter_rate(p.net, p.n_net, net, n_net, if_names[i], ms, &rx, &tx) == 0;
        f->rx = rx;
        f->tx = tx;
        stat_hist_push(&g.ik[i].a, ok ? clamp32(rx * 8 / 1000) : STAT_NONE);
        stat_hist_push(&g.ik[i].b, ok ? clamp32(tx * 8 / 1000) : STAT_NONE);
    }
    for (int i = 0; i < s->n_disks; ++i) {
        unsigned long long wr = 0, rd = 0;
        int ok = ms && sys_counter_rate(p.dsk, p.n_dsk, dsk, n_dsk, s->disk[i].name, ms, &wr, &rd) == 0;
        stat_hist_push(&g.dk[i].a, ok ? clamp32(wr >> 10) : STAT_NONE);
        stat_hist_push(&g.dk[i].b, ok ? clamp32(rd >> 10) : STAT_NONE);
    }

    char t_names[UI_STAT_TARGETS][32];
    for (int i = 0; i < nt; ++i) snprintf(t_names[i], 32, "%.23s", ts[i].id);
    rekey(g.tk, s->n_targets, (const char (*)[32])t_names, nt);
    s->n_targets = nt;
    s->rec_rate = 0;
    for (int i = 0; i < nt; ++i) {
        ui_stat_target_t *u = &s->target[i];
        const rec_target_status_t *t = &ts[i];
        snprintf(u->id, sizeof u->id, "%s", t->id);
        snprintf(u->state, sizeof u->state, "%s", target_state(t, &u->fault));
        u->oldest = (long long)(t->oldest_us / 1000000);
        u->rate = t->rate;
        u->chunks = t->chunks;
        u->used = t->chunks >= t->free ? t->chunks - t->free : 0;
        s->rec_rate += t->rate;
        stat_hist_push(&g.tk[i].a, clamp32((unsigned long long)t->rate * 8 / 1000));
    }
    stat_hist_push(&g.rec, clamp32(s->rec_rate * 8 / 1000));
    ai_img_status_t im;
    ai_img_status(&im);
    s->img_ready = im.ready;
    s->img_used = im.used;
    s->img_limit = im.limit;
    s->img_count = im.records;
    stat_hist_push(&g.in, (int32_t)in_kbps);
    s->alarms = active;
    s->p2p_set = p2p_set;
    s->p2p_up = p2p_up;
    stat_hist_push(&g.alarm, active);
    int up = 0;
    s->n_shares = nn;
    for (int i = 0; i < nn; ++i) {
        ui_stat_share_t *u = &s->share[i];
        memset(u, 0, sizeof *u);
        snprintf(u->name, sizeof u->name, "%.23s", ns[i].name);
        u->mounted = ns[i].mounted;
        up += u->mounted;
        for (int k = 0; k < g.n_room; ++k)
            if (!strcmp(g.room[k].name, u->name) && (u->mounted || g.room[k].pool)) {
                u->pool = g.room[k].pool;
                u->size = g.room[k].size;
                u->used = g.room[k].used;
            }
    }
    stat_hist_push(&g.share, nn ? up : STAT_NONE);
    s->uptime = sys_uptime();
    s->running = time(NULL) - started;
    g.have = 1;
    pthread_mutex_unlock(&g.lock);

    memcpy(p.net, net, sizeof net);
    memcpy(p.dsk, dsk, sizeof dsk);
    p.n_net = n_net;
    p.n_dsk = n_dsk;
    p.at = now;
    free(ts);
}

static void *sampler(void *arg)
{
    vg_thread_name("ui-status");
    (void)arg;
    time_t started = time(NULL), disks_at = 0;
    while (!atomic_load(&g.stop)) {
        time_t t = time(NULL);
        if (!disks_at || t - disks_at >= DISKS_EVERY || t < disks_at) {
            disks_at = t;
            disks_look(&g.cur);
        }
        if (atomic_load(&g.stop)) break;        /* a slow look outlived the stop: nothing more */
        sample(started);
        for (int i = 0; i < UI_STAT_MS / 100 && !atomic_load(&g.stop); ++i) usleep(100 * 1000);
    }
    atomic_store(&g.done, 1);
    return NULL;
}

void ui_status_start(void)
{
    if (g.running) return;
    atomic_store(&g.stop, 0);
    atomic_store(&g.done, 0);
    g.cur.temp = STAT_NONE;
    if (pthread_create(&g.thread, NULL, sampler, NULL) == 0) g.running = 1;
}

void ui_status_stop(void)
{
    if (!g.running) return;
    atomic_store(&g.stop, 1);
    /* Waited for a while only: a network share that stopped answering can
     * hold its statvfs() for minutes, and shutdown (the recordings closed
     * after this) must not wait on it. Left behind, the thread ends with
     * the process; it touches only this file's state. */
    for (int i = 0; i < 30 && !atomic_load(&g.done); ++i) usleep(100 * 1000);
    if (atomic_load(&g.done)) pthread_join(g.thread, NULL);
    else {
        vg_log("status: the sampler is still in a disk or share's statistics; not waited for");
        pthread_detach(g.thread);
    }
    g.running = 0;
}

static void hist_out(ui_hist_t *o, const stat_hist_t *h) { o->n = stat_hist_copy(h, o->v, UI_STAT_N); }

int ui_status_get(ui_status_t *out)
{
    pthread_mutex_lock(&g.lock);
    if (!g.have) {
        pthread_mutex_unlock(&g.lock);
        return -1;
    }
    *out = g.cur;
    hist_out(&out->load_h, &g.load);
    hist_out(&out->temp_h, &g.temp);
    hist_out(&out->mem_h, &g.mem);
    hist_out(&out->heap_h, &g.heap);
    hist_out(&out->in_h, &g.in);
    hist_out(&out->rec_h, &g.rec);
    hist_out(&out->dec_h, &g.dec);
    hist_out(&out->alarm_h, &g.alarm);
    hist_out(&out->share_h, &g.share);
    for (int i = 0; i < out->n_disks; ++i) {
        hist_out(&out->disk[i].wr, &g.dk[i].a);
        hist_out(&out->disk[i].rd, &g.dk[i].b);
    }
    for (int i = 0; i < out->n_ifs; ++i) {
        hist_out(&out->ifs[i].rx_h, &g.ik[i].a);
        hist_out(&out->ifs[i].tx_h, &g.ik[i].b);
    }
    for (int i = 0; i < out->n_targets; ++i) hist_out(&out->target[i].rate_h, &g.tk[i].a);
    pthread_mutex_unlock(&g.lock);
    return 0;
}
