/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_mgmt.c — the management pages' model (ui_model.h: ui_mgmt_t) on top
 * of mgmt.h, the system backends and the accounts file. The UI does not
 * include any of them; this file copies between their structs and the
 * model's plain ones. Everything is quick, or a job the page polls. */
#define _DEFAULT_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <string.h>
#include <strings.h>

#include "ai_img.h"
#include "log.h"
#include "logs.h"
#include "mgmt.h"
#include "mgmt_lldp.h"
#include "mgmt_p2p.h"
#include "mgmt_plugin.h"
#include "rtmp_push.h"
#include "vg_conn.h"
#include "aac_enc.h"
#include "rec_depth.h"
#include "rec_store.h"
#include "secret.h"
#include "sys.h"
#include "sys_curl.h"
#include "sys_disk.h"
#include "sys_nas.h"
#include "sys_smart.h"
#include "ui_bridge.h"
#include "ui_i18n.h"
#include "vg_thread.h"
#include "wdog.h"
#ifdef VIGIL_HAVE_USERS
#include "api.h"
#include "backup.h"
#include "netip_srv.h"
#include "onvif.h"
#include "rtsp_server.h"
#include "qr.h"
#include "users.h"
#include "web.h"
#endif

#define ETH "eth0"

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
#ifndef VIGIL_VERSION
#define VIGIL_VERSION "dev"
#endif
#ifndef VIGIL_HASH
#define VIGIL_HASH ""
#endif

#define CP(dst, src) cp((dst), sizeof(dst), (src))

static int managed(void) { return sys_managed(); }

static void status_copy(const char *ifname, ui_net_status_t *u)
{
    net_status_t st;
    memset(u, 0, sizeof *u);
    if (!ifname || !*ifname) return;
    net_status(ifname, &st);
    u->present = st.present;
    u->up = st.up;
    u->link = st.carrier;
    u->speed = st.speed;
    CP(u->duplex, st.duplex);
    CP(u->mac, st.mac);
    u->mtu = st.mtu;
    CP(u->address, st.address);
    CP(u->netmask, st.netmask);
    CP(u->gateway, st.gateway);
    CP(u->dns1, st.dns1);
    CP(u->dns2, st.dns2);
    net_addr_t a[8];
    int n = mgmt_net_addrs(ifname, a, 8);
    u->n_addrs = n;
    for (int i = 0; i < n; ++i) {
        snprintf(u->addrs[i].address, sizeof u->addrs[i].address, "%.15s/%d", a[i].addr, a[i].prefix);
        u->addrs[i].alias = a[i].ours;
        u->addrs[i].is_auto = a[i].is_auto;
    }
}

static void alias_to(mgmt_alias_t *m, const ui_alias_t *u)
{
    memset(m, 0, sizeof *m);
    CP(m->ifname, u->ifname);
    CP(m->address, u->address);
    m->is_auto = u->is_auto;
}

static int aliases_get(int *vnic, ui_alias_t *out, int max)
{
    mgmt_alias_t a[IP_ALIASES_MAX];
    int n = mgmt_aliases(vnic, a, IP_ALIASES_MAX);
    if (n > max) n = max;
    for (int i = 0; i < n; ++i) {
        memset(&out[i], 0, sizeof out[i]);
        CP(out[i].ifname, a[i].ifname);
        CP(out[i].address, a[i].address);
        out[i].is_auto = a[i].is_auto;
        out[i].applied = a[i].applied;
    }
    return n;
}

static int alias_check(const char *ifname, const char *cidr, const ui_alias_t *list, int n, char *err, size_t cap)
{
    mgmt_alias_t a[IP_ALIASES_MAX];
    if (n > IP_ALIASES_MAX) n = IP_ALIASES_MAX;
    for (int i = 0; i < n; ++i) alias_to(&a[i], &list[i]);
    return mgmt_alias_check(ifname, cidr, a, n, err, cap) == MGMT_OK ? 0 : UI_MGMT_EINVAL;
}

static int aliases_set(int vnic, const ui_alias_t *list, int n, char *err, size_t cap)
{
    mgmt_alias_t a[IP_ALIASES_MAX];
    if (n > IP_ALIASES_MAX) n = IP_ALIASES_MAX;
    for (int i = 0; i < n; ++i) alias_to(&a[i], &list[i]);
    char field[32];
    int rc = mgmt_aliases_set(vnic, a, n, field, sizeof field, err, cap);
    return rc == MGMT_OK ? 0 : rc == MGMT_EUNMANAGED ? UI_MGMT_EUNMANAGED : rc == MGMT_EINVAL ? UI_MGMT_EINVAL
                                                                                          : UI_MGMT_EFAIL;
}

static void cfg_out(ui_net_cfg_t *c, const net_cfg_t *n)
{
    memset(c, 0, sizeof *c);
    c->dhcp = n->dhcp;
    CP(c->address, n->address);
    CP(c->netmask, n->netmask);
    CP(c->gateway, n->gateway);
    CP(c->dns1, n->dns1);
    CP(c->dns2, n->dns2);
    c->mtu = n->mtu;
    c->speed = n->speed;
}

static void cfg_in(net_cfg_t *n, const ui_net_cfg_t *c)
{
    n->dhcp = c->dhcp;
    CP(n->address, c->address);
    CP(n->netmask, c->netmask);
    CP(n->gateway, c->gateway);
    CP(n->dns1, c->dns1);
    CP(n->dns2, c->dns2);
    n->mtu = c->mtu;
    n->speed = c->speed;
}

static int ifaces_get(ui_iface_t *out, int max, int *vlans)
{
    net_cfg_t v[NET_IFACES_MAX];
    int n = net_ifaces(v, NET_IFACES_MAX), k = 0;
    if (vlans) *vlans = net_vlan_supported();
    for (int i = 0; i < n && k < max; ++i, ++k) {
        ui_iface_t *u = &out[k];
        memset(u, 0, sizeof *u);
        CP(u->name, v[i].ifname);
        u->vlan = net_vlan_id(u->name, u->on, sizeof u->on);
        u->kind = u->vlan ? UI_IF_VLAN : UI_IF_PORT;
        cfg_out(&u->cfg, &v[i]);
        status_copy(u->name, &u->st);
        if (u->vlan) continue;
        unsigned can = 0;
        sys_ops()->link_speed(u->name, -1, &can);
        if (can & SYS_LINK_10) u->speeds[u->n_speeds++] = 10;
        if (can & SYS_LINK_100) u->speeds[u->n_speeds++] = 100;
        if (can & SYS_LINK_1000) u->speeds[u->n_speeds++] = 1000;
        u->vnic = !strcmp(u->name, ETH);
    }
    char radio[2][16];
    net_radio_ifs(radio[0], radio[1]);
    for (int i = 0; i < 2 && k < max; ++i) {
        if (!radio[i][0]) continue;
        ui_iface_t *u = &out[k++];
        net_cfg_t c;
        char err[128];
        memset(u, 0, sizeof *u);
        CP(u->name, radio[i]);
        u->kind = i ? UI_IF_LTE : UI_IF_WIFI;
        net_read(u->name, &c, err, sizeof err);
        cfg_out(&u->cfg, &c);
        status_copy(u->name, &u->st);
    }
    return k;
}

static int iface_apply(const char *name, const ui_net_cfg_t *c, char *field, size_t fcap, char *err, size_t cap)
{
    net_cfg_t n;
    memset(&n, 0, sizeof n);
    CP(n.ifname, name);
    cfg_in(&n, c);
    return mgmt_net_apply(&n, 0, field, fcap, err, cap);
}

static void radios_copy(ui_radio_t *u, int *nu, const usb_radio_t *r, int n)
{
    *nu = n > 4 ? 4 : n;
    for (int i = 0; i < *nu; ++i) {
        CP(u[i].id, r[i].id);
        CP(u[i].name, r[i].name);
        CP(u[i].driver, r[i].driver);
        CP(u[i].profile, r[i].profile);
        u[i].bound = r[i].bound;
    }
}

static void wifi_get(ui_wifi_t *u, ui_net_status_t *st)
{
    wifi_info_t w;
    wifi_info(&w);
    memset(u, 0, sizeof *u);
    CP(u->ifname, w.ifname);
    CP(u->ssid, w.ssid);
    u->password_set = w.has_password;
    u->can_scan = w.can_scan && w.ifname[0];
    CP(u->profile, w.profile);
    radios_copy(u->adapters, &u->n_adapters, w.adapters, w.n_adapters);
    status_copy(w.ifname, st);
}

static int scan_now(ui_wifi_net_t *out, int max, char *err, size_t cap)
{
    wifi_info_t w;
    wifi_info(&w);
    if (!w.ifname[0]) {
        snprintf(err, cap, _("no Wi-Fi adapter"));
        return -1;
    }
    wifi_net_t nets[32];
    int n = wifi_scan(w.ifname, nets, max < 32 ? max : 32, err, cap);
    for (int i = 0; i < n; ++i) {
        CP(out[i].ssid, nets[i].ssid);
        out[i].signal = nets[i].signal;
        out[i].secured = nets[i].secured;
    }
    return n;
}

/* The Wi-Fi scan, off the UI thread: iw takes seconds, up to its 20 s
 * timeout, and the screen must go on meanwhile. */
#define SCAN_NETS 16
static pthread_mutex_t g_scan_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    int           running, n;
    ui_wifi_net_t nets[SCAN_NETS];
    char          err[160];
} g_scan;                           /* under g_scan_lock */

static void *scan_main(void *arg)
{
    vg_thread_name("wifi-scan");
    (void)arg;
    ui_wifi_net_t nets[SCAN_NETS];
    char err[160] = "";
    int n = scan_now(nets, SCAN_NETS, err, sizeof err);
    pthread_mutex_lock(&g_scan_lock);
    g_scan.n = n;
    if (n > 0) memcpy(g_scan.nets, nets, (size_t)n * sizeof nets[0]);
    snprintf(g_scan.err, sizeof g_scan.err, "%s", err);
    g_scan.running = 0;
    pthread_mutex_unlock(&g_scan_lock);
    return NULL;
}

static int wifi_scan_start(char *err, size_t cap)
{
    if (!sys_have("iw")) {
        snprintf(err, cap, _("this firmware has no iw to scan with"));
        return UI_MGMT_EFAIL;
    }
    pthread_mutex_lock(&g_scan_lock);
    int busy = g_scan.running;
    g_scan.running = 1;
    pthread_mutex_unlock(&g_scan_lock);
    if (busy) return 0;
    pthread_t th;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    int rc = pthread_create(&th, &at, scan_main, NULL);
    pthread_attr_destroy(&at);
    if (rc != 0) {
        pthread_mutex_lock(&g_scan_lock);
        g_scan.running = 0;
        pthread_mutex_unlock(&g_scan_lock);
        snprintf(err, cap, _("cannot start the scan"));
        return UI_MGMT_EFAIL;
    }
    return 0;
}

static int wifi_scan_(ui_wifi_net_t *out, int max, char *err, size_t cap)
{
    pthread_mutex_lock(&g_scan_lock);
    int n = g_scan.running ? UI_MGMT_EBUSY : g_scan.n;
    if (n > max) n = max;
    if (n > 0) memcpy(out, g_scan.nets, (size_t)n * sizeof out[0]);
    if (n < 0) snprintf(err, cap, "%s", g_scan.err);
    pthread_mutex_unlock(&g_scan_lock);
    return n;
}

static int wifi_set_(const char *ssid, const char *pass, const char *profile, char *err, size_t cap)
{
    wifi_info_t w;
    wifi_info(&w);
    if (!w.ifname[0] && !w.n_adapters) {
        snprintf(err, cap, _("no Wi-Fi adapter"));
        return UI_MGMT_EINVAL;
    }
    if ((!profile || !*profile) && !w.profile[0] && w.n_adapters) profile = w.adapters[0].profile;
    return mgmt_wifi_set(w.ifname, ssid, pass, profile, err, cap);
}

static void lte_get(ui_lte_t *u, ui_net_status_t *st)
{
    lte_info_t l;
    lte_info(&l);
    memset(u, 0, sizeof *u);
    CP(u->ifname, l.ifname);
    CP(u->driver, l.driver);
    CP(u->profile, l.profile);
    radios_copy(u->modems, &u->n_modems, l.modems, l.n_modems);
    status_copy(l.ifname, st);
}

static void svc(ui_svc_t *u, const mgmt_svc_status_t *s)
{
    u->last = (long long)s->last;
    u->ok = s->ok;
    CP(u->result, s->result);
}

static void services(ui_svc_t *ddns, ui_svc_t *smtp, ui_svc_t *alarm)
{
    mgmt_services_t s;
    mgmt_services(&s);
    svc(ddns, &s.ddns);
    svc(smtp, &s.smtp);
    svc(alarm, &s.alarm);
}

static void telegram_state(ui_svc_t *out)
{
    mgmt_services_t s;
    mgmt_services(&s);
    svc(out, &s.telegram);
}

static void hook_state(const char *name, ui_svc_t *out)
{
    mgmt_services_t s;
    mgmt_services(&s);
    memset(out, 0, sizeof *out);
    for (int k = 0; k < s.n_hooks; ++k)
        if (!strcmp(s.hook_name[k], name)) svc(out, &s.hook[k]);
}

static int nas_test(const ui_nas_t *u, const char *stored)
{
    config_nas_t n = { .nfs_version = u->nfs_version, .guest = u->guest, .port = u->port, .anonymous = u->anonymous };
    CP(n.path, u->path);
    CP(n.name, u->name);
    CP(n.type, u->type);
    CP(n.server, u->server);
    CP(n.share, u->share);
    CP(n.user, u->user);
    CP(n.password, u->password);
    CP(n.options, u->options);
    int id = mgmt_nas_test(&n, stored);
    memset(n.password, 0, sizeof n.password);
    return id;
}

static int nas_states(ui_nas_state_t *out, int max)
{
    mgmt_nas_status_t st[CONFIG_NAS_MAX];
    int n = mgmt_nas_status(st, CONFIG_NAS_MAX);
    if (n > max) n = max;
    for (int i = 0; i < n; ++i) {
        ui_nas_state_t *o = &out[i];
        memset(o, 0, sizeof *o);
        CP(o->name, st[i].name);
        CP(o->mount, st[i].mount);
        o->mounted = st[i].mounted;
        CP(o->proto, st[i].proto);
        o->last = (long long)st[i].st.last;
        o->ok = st[i].st.ok;
        CP(o->result, st[i].st.result);
        o->ftp = st[i].ftp;
        o->connected = st[i].up.connected;
        o->fails = st[i].up.fails;
        o->queued = st[i].up.queued;
        o->done = st[i].up.done;
        o->last_ok = (long long)st[i].up.last_ok;
    }
    return n;
}

static int job(int id, ui_mjob_t *u)
{
    mgmt_job_t j;
    if (mgmt_job(id, &j) < 0) return -1;
    u->id = j.id;
    u->state = (int)j.state;
    CP(u->kind, j.kind);
    CP(u->msg, j.msg);
    return 0;
}

static int disks(ui_disk_t *out, int max)
{
    sys_disk_t *d = calloc(SYS_DISK_MAX, sizeof *d);
    if (!d) return 0;
    int n = mgmt_disks(d, SYS_DISK_MAX);
    if (n > max) n = max;
    for (int i = 0; i < n; ++i) {
        ui_disk_t *u = &out[i];
        memset(u, 0, sizeof *u);
        CP(u->name, d[i].name);
        CP(u->parent, d[i].parent);
        u->is_part = d[i].is_part;
        u->size = d[i].size;
        CP(u->model, d[i].model);
        u->removable = d[i].removable;
        u->ro = d[i].ro;
        CP(u->fs, d[i].fs);
        CP(u->mnt, d[i].mnt);
        u->total = d[i].total;
        u->avail = d[i].avail;
        u->system = d[i].system;
        CP(u->state, d[i].state);
        CP(u->uuid, d[i].uuid);
        CP(u->label, d[i].label);
        u->usb = d[i].usb;
        u->raid = d[i].raid;
        CP(u->array, d[i].array);
    }
    free(d);
    return n;
}

/* ---- RAID --------------------------------------------------------------------------- */

static int raid_supported(char *why, size_t cap) { return sys_raid_supported(why, cap); }

static int raids(ui_raid_t *out, int max)
{
    sys_raid_t *a = calloc(SYS_RAID_MAX, sizeof *a);
    sys_disk_t *d = calloc(SYS_DISK_MAX, sizeof *d);
    int n = a && d ? mgmt_raid_list(a, SYS_RAID_MAX) : 0, nd = n && d ? sys_disk_list(d, SYS_DISK_MAX, NULL) : 0;
    if (n > max) n = max;
    _Static_assert(UI_RAID_CLEAN == (int)RAID_CLEAN && UI_RAID_M_MISSING == (int)RAID_M_MISSING &&
                       UI_RAID_MEMBERS == SYS_RAID_MEMBERS, "the UI's RAID states are sys_raid's");
    for (int i = 0; i < n; ++i) {
        ui_raid_t *u = &out[i];
        memset(u, 0, sizeof *u);
        CP(u->name, a[i].name);
        CP(u->level, a[i].level);
        u->raid_disks = a[i].raid_disks;
        u->degraded = a[i].degraded;
        u->state = (int)a[i].state;
        u->progress = a[i].progress;
        u->eta = a[i].speed_kb > 0 && a[i].total > a[i].done
                     ? (long)((a[i].total - a[i].done) / 2 / (unsigned long long)a[i].speed_kb) : -1;
        u->size = a[i].size;
        for (int k = 0; k < nd; ++k)
            if (!strcmp(d[k].name, a[i].name)) {
                CP(u->fs, d[k].fs);
                CP(u->mnt, d[k].mnt);
            }
        u->n = a[i].n_members;
        for (int k = 0; k < u->n; ++k) {
            CP(u->m[k].disk, a[i].m[k].name);
            u->m[k].slot = a[i].m[k].slot;
            u->m[k].state = (int)a[i].m[k].state;
        }
    }
    free(a);
    free(d);
    return n;
}

/* The UI's create: ext4 (or what this firmware makes first), the disks
 * named as the confirmation (the page asked). */
static int raid_create(const char *level, const char *const *disks, int n, char *err, size_t cap)
{
    char confirm[256] = "";
    for (int i = 0; i < n; ++i) {
        size_t l = strlen(confirm);
        snprintf(confirm + l, sizeof confirm - l, "%s%s", i ? "," : "", disks[i]);
    }
    return mgmt_raid_create(level, disks, n, "", confirm, err, cap);
}

static int raid_delete(const char *md, char *err, size_t cap) { return mgmt_raid_delete(md, md, err, cap); }

/* The estimated depth (rec_depth.h), as the UI's own. */
static void rec_depth(ui_rec_depth_t *out)
{
    memset(out, 0, sizeof *out);
    rec_depth_t *d = malloc(sizeof *d);
    if (!d) return;
    rec_depth_now(d);
    for (int i = 0; i < d->n_ch && out->n < (int)(sizeof out->ch / sizeof out->ch[0]); ++i) {
        const rec_depth_ch_t *c = &d->ch[i];
        int k = out->n++;
        out->ch[k].ch = c->ch;
        CP(out->ch[k].name, c->name);
        out->ch[k].rec_main = c->rec[0];
        out->ch[k].rec_sub = c->rec[1];
        out->ch[k].main_kbps = c->kbps[0];
        out->ch[k].sub_kbps = c->kbps[1];
        out->ch[k].bytes_day = c->bytes_day;
    }
    for (int i = 0; i < d->n_groups && out->ng < UI_DEPTH_GROUPS; ++i) {
        const rec_depth_grp_t *g = &d->g[i];
        int k = out->ng++;
        CP(out->g[k].name, g->name);
        out->g[k].redundant = g->redundant;
        out->g[k].cams = g->cams;
        out->g[k].size = g->size;
        out->g[k].bytes_day = g->bytes_day;
        out->g[k].days = g->days;
    }
    out->bytes_day = d->bytes_day;
    free(d);
}

/* The recording targets: the store's status, the device each disk is
 * now, its disk's last SMART verdict. */
static int rec_targets(ui_rec_target_t *out, int max)
{
    rec_target_status_t *ts = calloc(REC_TARGETS, sizeof *ts);
    sys_disk_t *d = calloc(SYS_DISK_MAX, sizeof *d);
    smart_info_t *si = malloc(sizeof *si);
    int n = 0;
    if (ts && d && si) {
        int nt = rec_store_targets(ts, REC_TARGETS), nd = sys_disk_list(d, SYS_DISK_MAX, NULL);
        for (int i = 0; i < nt && n < max; ++i) {
            const rec_target_status_t *t = &ts[i];
            ui_rec_target_t *u = &out[n++];
            memset(u, 0, sizeof *u);
            CP(u->id, t->id);
            CP(u->disk, t->disk);
            CP(u->path, t->path);
            CP(u->role, t->role == REC_ROLE_REDUNDANT ? "redundant" : t->role == REC_ROLE_READONLY ? "read-only"
                                                                                               : "record");
            CP(u->group, t->group);
            const char *st = "off";
            switch (t->state) {
            case RP_READY: st = t->writing ? "recording" : "ready"; break;
            case RP_READONLY: st = "read-only"; break;
            case RP_OFFLINE: st = "offline"; break;
            case RP_WAITING: st = t->place[0] ? t->place : "waiting for disk"; break;
            case RP_ERROR: st = "error"; break;
            default: break;
            }
            CP(u->state, st);
            CP(u->why, t->why);
            u->fault = t->fault;
            u->size = t->size_bytes;
            u->used = t->used_bytes;
            u->limit = t->limit_bytes;
            u->oldest = (long long)(t->oldest_us / 1000000);
            u->newest = (long long)(t->newest_us / 1000000);
            u->writing = t->writing;
            u->foreign = t->foreign;
            CP(u->owner, t->owner);
            CP(u->owner_host, t->owner_host);
            u->health = -1;
            /* The device: the disk it names, or the mount holding its path. */
            const sys_disk_t *dev = NULL;
            size_t best = 0;
            for (int k = 0; k < nd; ++k) {
                char id[80];
                sys_disk_ident(&d[k], id, sizeof id);
                if (t->disk[0] ? !strcasecmp(id, t->disk) : d[k].mnt[0] && strlen(d[k].mnt) > best &&
                                     !strncmp(t->path, d[k].mnt, strlen(d[k].mnt)) &&
                                     (t->path[strlen(d[k].mnt)] == '/' || !t->path[strlen(d[k].mnt)])) {
                    dev = &d[k];
                    best = strlen(d[k].mnt);
                    if (t->disk[0]) break;
                }
            }
            if (!dev) continue;
            CP(u->dev, dev->name);
            const char *disk = dev->is_part ? dev->parent : dev->name;
            time_t when;
            if (mgmt_smart_cached(disk, si, &when) == 0 && si->available) u->health = si->verdict;
        }
    }
    free(ts);
    free(d);
    free(si);
    return n;
}

/* Take over another recorder's pool: the writer thread rewrites its
 * vigil-rec.id and mounts the pool again as ours (rec_store_takeover_target),
 * reading its index: disk work, so off the UI's thread. Asked only of a
 * target whose pool is another recorder's now. */
static void *takeover_main(void *arg)
{
    vg_thread_name("disk-takeover");
    char *id = arg;
    if (rec_store_takeover_target(id) < 0) vg_log("rec: %s: not taken over", id);
    free(id);
    return NULL;
}

static int rec_takeover(const char *id, const char *user, char *err, size_t cap)
{
    rec_target_status_t *ts = calloc(REC_TARGETS, sizeof *ts);
    int nt = ts ? rec_store_targets(ts, REC_TARGETS) : 0, foreign = 0;
    for (int i = 0; id && i < nt; ++i) foreign |= ts[i].foreign && !strcmp(ts[i].id, id);
    free(ts);
    if (!foreign) {
        snprintf(err, cap, _("%s holds no pool of another recorder"), id && id[0] ? id : _("the target"));
        return -1;
    }
    char *arg = strdup(id);
    pthread_t th;
    if (!arg || pthread_create(&th, NULL, takeover_main, arg) != 0) {
        free(arg);
        snprintf(err, cap, _("out of memory"));
        return -1;
    }
    pthread_detach(th);
    oplog_pushf(user && user[0] ? user : NULL, "screen", "rec_takeover", "%.23s", id);
    return 0;
}

/* ---- disk maintenance ------------------------------------------------------------- */

_Static_assert((int)UI_SMART_GOOD == (int)SMART_GOOD && (int)UI_SMART_WARN == (int)SMART_WARN &&
               (int)UI_SMART_FAIL == (int)SMART_FAIL && (int)UI_SMART_UNKNOWN == (int)SMART_UNKNOWN,
               "SMART verdicts");
_Static_assert((int)UI_SCAN_READ == (int)SCAN_READ && (int)UI_SCAN_VERIFY == (int)SCAN_VERIFY &&
               (int)UI_SCAN_WRITE == (int)SCAN_WRITE && (int)UI_SCAN_RUNNING == (int)SCAN_RUNNING &&
               (int)UI_SCAN_PAUSED == (int)SCAN_PAUSED && (int)UI_SCAN_FAILED == (int)SCAN_FAILED &&
               (int)UI_SCAN_CLASSES == (int)SCAN_NCLASS && UI_SCAN_MAP == SCAN_MAP,
               "scan modes, states, classes, map");

/* The UI's fonts have no degree sign: "37 °C" shows as "37 C". */
static void cp_text(char *d, size_t n, const char *s)
{
    size_t o = 0;
    for (; *s && o + 1 < n; ++s) {
        if ((unsigned char)s[0] == 0xc2 && (unsigned char)s[1] == 0xb0) {
            ++s;
            continue;
        }
        d[o++] = *s;
    }
    d[o] = 0;
}
#define CPT(dst, src) cp_text((dst), sizeof(dst), (src))

static int smart_read_(const char *disk, char *err, size_t cap) { return mgmt_smart_job(disk, err, cap); }

static int smart_get(const char *disk, ui_smart_t *u)
{
    smart_info_t *s = malloc(sizeof *s);
    time_t when = 0;
    if (!s || mgmt_smart_cached(disk, s, &when) < 0) {
        free(s);
        return -1;
    }
    memset(u, 0, sizeof *u);
    u->available = s->available;
    CP(u->transport, s->transport);
    CP(u->model, s->model);
    CP(u->serial, s->serial);
    CP(u->firmware, s->firmware);
    u->bytes = (unsigned long long)s->sectors * s->sector_size;
    u->rpm = s->rpm;
    u->sata_cur = s->sata_cur;
    u->smart_enabled = s->smart_enabled;
    u->health = s->health;
    u->temp = s->temp;
    u->hours = s->hours;
    u->verdict = s->verdict;
    CPT(u->reason, s->reason);
    u->test_supported = s->selftest_supported;
    u->test_running = s->test_status == 15;
    u->test_remaining = s->test_remaining;
    u->short_min = s->short_min;
    u->ext_min = s->ext_min;
    if (s->has_data)
        smart_test_status_text((uint8_t)(s->test_status << 4 | s->test_remaining / 10), u->test_status,
                               sizeof u->test_status);
    u->n_attrs = s->n_attrs < UI_SMART_ATTRS ? s->n_attrs : UI_SMART_ATTRS;
    for (int i = 0; i < u->n_attrs; ++i) {
        const smart_attr_t *a = &s->attrs[i];
        ui_smart_attr_t *x = &u->attrs[i];
        x->id = a->id;
        x->value = a->value;
        x->worst = a->worst;
        x->thresh = a->thresh;
        x->level = a->level;
        x->critical = a->critical;
        CP(x->name, a->name);
        CPT(x->raw, a->raw_text);
        CPT(x->note, a->note);
    }
    u->n_tests = s->n_tests < UI_SMART_TESTS ? s->n_tests : UI_SMART_TESTS;
    for (int i = 0; i < u->n_tests; ++i) {
        const smart_test_t *t = &s->tests[i];
        CP(u->tests[i].type, smart_test_type_text(t->type));
        smart_test_status_text(t->status, u->tests[i].status, sizeof u->tests[i].status);
        u->tests[i].hours = t->hours;
        u->tests[i].failed = (t->status >> 4) >= 3 && (t->status >> 4) <= 8;
        u->tests[i].lba = t->lba;
    }
    u->read_at = (long long)when;
    free(s);
    return 0;
}

static void scan_get(ui_scan_t *u)
{
    scan_status_t *s = malloc(sizeof *s);
    memset(u, 0, sizeof *u);
    if (!s) return;
    mgmt_scan_status(s);
    u->state = s->state;
    u->mode = s->mode;
    u->read_instead = s->read_instead;
    u->compare = s->compare;
    u->rec_paused = s->rec_paused;
    CP(u->disk, s->disk);
    CP(u->model, s->model);
    CP(u->serial, s->serial);
    u->start = s->start;
    u->end = s->end;
    u->lba = s->lba;
    u->blocks_done = s->blocks_done;
    u->blocks_total = s->blocks_total;
    for (int i = 0; i < UI_SCAN_CLASSES; ++i) u->counts[i] = s->counts[i];
    u->block = s->block;
    u->sector = s->sector;
    u->pass = s->pass;
    u->passes = s->passes;
    u->mbps = s->mbps;
    u->elapsed = s->elapsed;
    u->eta = s->eta;
    CP(u->msg, s->msg);
    u->n_bad = s->n_bad < UI_SCAN_BAD ? s->n_bad : UI_SCAN_BAD;
    u->bad_more = s->bad_more + (unsigned long long)(s->n_bad - u->n_bad);
    for (int i = 0; i < u->n_bad; ++i) {
        u->bad_lba[i] = s->bad[i].lba;
        u->bad_count[i] = s->bad[i].count;
    }
    u->cells = s->cells;
    memcpy(u->map, s->map, sizeof u->map);
    free(s);
}

static int scan_start_(const char *disk, int mode, unsigned long long start, unsigned long long end, unsigned block,
                       const char *confirm, unsigned flags, char *err, size_t cap)
{
    unsigned f = (flags & UI_SCAN_PAUSE_REC ? MGMT_SCAN_PAUSE_REC : 0) | (flags & UI_SCAN_COMPARE ? MGMT_SCAN_COMPARE : 0);
    return mgmt_scan_start(disk, mode, start, end, block, confirm, f, err, cap);
}

static int scan_impact_(const char *disk, ui_scan_impact_t *out)
{
    mgmt_scan_impact_t im;
    char err[200];
    memset(out, 0, sizeof *out);
    if (mgmt_scan_impact(disk, &im, err, sizeof err) != MGMT_OK) return -1;
    out->mounted = im.mounted;
    out->recorded = im.recorded;
    out->system = im.system;
    out->md_member = im.md_member;
    CP(out->array, im.array);
    out->stop_cams = im.stop_cams;
    out->move_cams = im.move_cams;
    return 0;
}

static void time_get(ui_time_t *u)
{
    sys_clock_t c;
    clock_read(&c);
    mgmt_ntp_status_t ns;
    mgmt_ntp_status(&ns);
    vigil_config_t *cfg = malloc(sizeof *cfg);
    if (cfg) config_get(cfg);
    memset(u, 0, sizeof *u);
    CP(u->zone, c.zone);
    CP(u->tz, c.tz);
    u->rtc = c.rtc;
    u->n_servers = c.n_servers;
    memcpy(u->servers, c.servers, sizeof u->servers);
    u->ntp = cfg ? cfg->time.ntp : 1;
    u->ntp_interval = cfg ? cfg->time.ntp_interval : 60;
    u->ntp_last_try = (long long)ns.last_try;
    u->ntp_last_ok = (long long)ns.last_ok;
    CP(u->ntp_result, ns.result);
    free(cfg);
}

static int zones(void)
{
    int n = 0;
    while (tz_zones[n].name) ++n;
    return n;
}

static const char *zone_name(int i) { return i >= 0 && i < zones() ? tz_zones[i].name : NULL; }

static const char *zone_tz(int i) { return i >= 0 && i < zones() ? tz_zones[i].posix : NULL; }

static int tz_parse_(const char *s, ui_tz_rule_t *u)
{
    tz_rule_t r;
    if (tz_parse(s, &r) < 0) return -1;
    *u = (ui_tz_rule_t){ r.std_offset, r.dst, r.dst_offset, r.start_month, r.start_week, r.start_wday,
                         r.start_min, r.end_month, r.end_week, r.end_wday, r.end_min };
    return 0;
}

static int tz_build_(const ui_tz_rule_t *u, char *out, size_t cap, char *err, size_t ecap)
{
    tz_rule_t r = { u->std_offset, u->dst, u->dst_offset, u->start_month, u->start_week, u->start_wday,
                    u->start_min, u->end_month, u->end_week, u->end_wday, u->end_min };
    return tz_build(&r, out, cap, err, ecap);
}

static int time_set(const char *zone, const char *tz, int set_clock, long long t, char *err, size_t cap)
{
    return mgmt_time_set(zone, tz, set_clock, (time_t)t, err, cap);
}

/* "a.org, b.org c.org" -> up to four names. */
static int ntp_set(int enabled, const char *list, int interval, char *err, size_t cap)
{
    char servers[4][64];
    int n = 0;
    for (const char *p = list; *p && n < 4;) {
        while (*p == ' ' || *p == ',') ++p;
        size_t l = strcspn(p, ", ");
        if (l) snprintf(servers[n++], sizeof servers[0], "%.*s", (int)(l < 63 ? l : 63), p);
        p += l;
    }
    if (!n && enabled) {
        snprintf(err, cap, _("give at least one NTP server"));
        return UI_MGMT_EINVAL;
    }
    return mgmt_ntp_set(enabled, servers, n, interval, err, cap);
}

static int ntp_sync_now(void) { return mgmt_ntp_sync(); }
static void hostname_get(char *b, size_t cap) { host_get(b, cap); }

#ifdef VIGIL_HAVE_USERS
static int urc(users_rc_t rc, const users_err_t *e, char *field, size_t fcap, char *err, size_t cap)
{
    if (field) snprintf(field, fcap, "%s", e->field);
    snprintf(err, cap, "%s", e->msg);
    if (rc == USERS_OK) return 0;
    if (!err[0]) snprintf(err, cap, rc == USERS_ENOENT ? _("no such name") : rc == USERS_EEXIST ? _("the name is taken")
                                    : rc == USERS_EPROTECTED ? _("a built-in group cannot be changed so")
                                    : rc == USERS_EINUSE ? _("the group still has users") : _("cannot save"));
    return rc == USERS_EIO ? UI_MGMT_EFAIL : UI_MGMT_EINVAL;
}

static int users_(ui_user_t *out, int max)
{
    users_user_t u[USERS_MAX];
    int n = users_list(u, USERS_MAX);
    if (n > max) n = max;
    for (int i = 0; i < n; ++i) {
        CP(out[i].name, u[i].name);
        CP(out[i].group, u[i].group);
        out[i].enabled = u[i].enabled;
        out[i].password_set = u[i].password_set;
    }
    return n;
}

static int groups_(ui_group_t *out, int max)
{
    users_group_t g[GROUPS_MAX];
    int n = users_groups(g, GROUPS_MAX);
    if (n > max) n = max;
    for (int i = 0; i < n; ++i) {
        CP(out[i].name, g[i].name);
        out[i].perms = g[i].perms;
        out[i].builtin = g[i].builtin;
        out[i].editable = g[i].editable;
        out[i].members = g[i].members;
    }
    return n;
}

static unsigned users_gen(void)
{
    users_reload();
    return users_generation();
}

static int user_add(const char *name, const char *group, const char *pass, int enabled, char *field,
                    size_t fcap, char *err, size_t cap)
{
    users_err_t e = { 0 };
    return urc(users_add(name, group, pass, enabled, &e), &e, field, fcap, err, cap);
}

static int user_update(const char *name, const char *group, int enabled, const char *pass, char *field,
                       size_t fcap, char *err, size_t cap)
{
    users_err_t e = { 0 };
    return urc(users_update(name, group, enabled, pass, &e), &e, field, fcap, err, cap);
}

static int user_delete(const char *name, char *err, size_t cap)
{
    users_err_t e = { 0 };
    return urc(users_delete(name, &e), &e, NULL, 0, err, cap);
}

static int group_set(const char *name, unsigned perms, int create, char *field, size_t fcap, char *err,
                     size_t cap)
{
    users_err_t e = { 0 };
    return urc(users_group_set(name, perms, create, &e), &e, field, fcap, err, cap);
}

static int group_delete(const char *name, char *err, size_t cap)
{
    users_err_t e = { 0 };
    return urc(users_group_delete(name, &e), &e, NULL, 0, err, cap);
}

_Static_assert((unsigned)UI_PERM_LIVE == (unsigned)PERM_LIVE && (unsigned)UI_PERM_CAMERAS == (unsigned)PERM_CAMERAS &&
                   (unsigned)UI_PERM_STORAGE == (unsigned)PERM_STORAGE &&
                   (unsigned)UI_PERM_NETWORK == (unsigned)PERM_NETWORK &&
                   (unsigned)UI_PERM_SYSTEM == (unsigned)PERM_SYSTEM && (unsigned)UI_PERM_USERS == (unsigned)PERM_USERS &&
                   (unsigned)UI_PERM_REMOTE == (unsigned)PERM_REMOTE &&
                   (unsigned)UI_PERM_BACKUP == (unsigned)PERM_BACKUP &&
                   (unsigned)UI_PERM_TALK == (unsigned)PERM_TALK,
               "UI_PERM_* are users.h's PERM_*");

static void system_user(char *buf, size_t cap);

static int system_password(const char *current, const char *pass, char *field, size_t fcap, char *err,
                           size_t cap)
{
    char user[64], why[200] = "";
    unsigned perms;
    system_user(user, sizeof user);
    users_reload();
    /* The screen may be anyone's while ui.login is off: the password
     * opens the board's console and SSH too, so it takes the current one. */
    int rc = users_login(user, current, &perms, why, sizeof why);
    if (rc != 1) {
        snprintf(field, fcap, "current");
        snprintf(err, cap, "%s", rc < 0 ? why : _("not the current password"));
        return -1;
    }
    users_err_t e = { 0 };
    return urc(users_set_system_password(pass, &e), &e, field, fcap, err, cap);
}

static int login_(const char *name, const char *pass, unsigned *perms, char *why, size_t cap)
{
    users_reload();
    int rc = users_login(name, pass, perms, why, cap);
    oplog_actor("", "screen", "");
    oplog_login(name, rc == 1, 0, 0);
    return rc;
}
#endif

static void system_user(char *buf, size_t cap)
{
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) {
        snprintf(buf, cap, "root");
        return;
    }
    config_get(c);
    snprintf(buf, cap, "%s", c->api.user[0] ? c->api.user : "root");
    free(c);
}

static int power(int reboot) { return mgmt_power_request(reboot ? MGMT_POWER_REBOOT : MGMT_POWER_OFF); }

static void maint(ui_maint_t *m)
{
    memset(m, 0, sizeof *m);
    mgmt_reboot_status_t r;
    mgmt_reboot_status(&r);
    m->reboot_on = r.on;
    m->reboot_next = r.next;
    m->reboot_held = r.held;
    snprintf(m->reboot_why, sizeof m->reboot_why, "%s", r.why);
    snprintf(m->reboot_last, sizeof m->reboot_last, "%s", r.last);
    wdog_status_t w;
    wdog_status(&w);
    m->wd_enabled = w.enabled;
    m->wd_armed = w.armed;
    m->wd_fed = w.fed;
    m->wd_timeout = w.timeout;
    m->wd_magic_close = w.magic_close;
    snprintf(m->wd_driver, sizeof m->wd_driver, "%s", w.identity);
    snprintf(m->wd_state, sizeof m->wd_state, "%s", w.state);
}

#ifdef VIGIL_HAVE_USERS
static void listening(int server, ui_listen_t *out)
{
    memset(out, 0, sizeof *out);
    int (*fn)(char *, size_t, char *, size_t) = server == UI_SERVER_API     ? api_listening
                                                : server == UI_SERVER_ONVIF ? onvif_listening
                                                : server == UI_SERVER_RTSP  ? rtsp_server_listening
                                                : server == UI_SERVER_NETIP ? netip_server_listening
                                                                            : web_listening;
    out->on = fn(out->listen, sizeof out->listen, out->why, sizeof out->why);
}
#endif

/* ---- firmware upgrade ---------------------------------------------------------------- */

_Static_assert((int)UI_FW_IDLE == (int)FWU_IDLE && (int)UI_FW_READY == (int)FWU_READY &&
               (int)UI_FW_FLASHING == (int)FWU_FLASHING && (int)UI_FW_DONE == (int)FWU_DONE &&
               (int)UI_FW_SRC_ONLINE == (int)FWU_SRC_ONLINE && (int)UI_FW_SRC_FILE == (int)FWU_SRC_FILE,
               "firmware upgrade states");

static void fw_build(ui_fw_build_t *u, const fw_build_t *b)
{
    CP(u->build, b->id);
    CP(u->version, b->version);
    CP(u->platform, b->platform);
    CP(u->soc, b->soc);
    u->date = (long long)fw_id_date(b->id);
}

static void fw_status(ui_fw_t *u)
{
    mgmt_fw_status_t s;
    mgmt_fw_status(&s);
    memset(u, 0, sizeof *u);
    u->state = (int)s.state;
    u->source = s.source;
    u->wipe = s.wipe;
    u->percent = s.percent;
    CP(u->what, s.what);
    CP(u->stage, s.stage);
    CP(u->msg, s.msg);
    u->bytes = s.bytes;
    u->total = s.total;
    u->size = s.size;
    fw_build(&u->from, &s.from);
    CP(u->vigil, VIGIL_VERSION);
    CP(u->vigil_hash, VIGIL_HASH);
    CP(u->to, s.to);
    CP(u->to_id, s.to_id);
    CP(u->note, s.note);
    CP(u->kernel, s.kernel);
    u->kernel_time = s.kernel_time;
    u->written = s.written;
}

static void fw_online(ui_fw_online_t *u)
{
    mgmt_fw_online_t *o = malloc(sizeof *o);
    memset(u, 0, sizeof *u);
    if (!o) return;
    mgmt_fw_online(o);
    fw_build_t cur;
    fw_current(&cur);
    u->running = o->running;
    u->checked = (long long)o->checked;
    u->ok = o->ok;
    CP(u->error, o->error);
    CP(u->platform, o->index.key);
    u->listed = o->index.listed;
    CP(u->nightly, o->index.nightly);
    CP(u->latest, o->index.latest);
    for (int i = 0; i < o->index.n && u->n < UI_FW_OFFERS; ++i) {
        ui_fw_offer_t *b = &u->b[u->n++];
        CP(b->build, o->index.b[i].id);
        b->date = (long long)fw_id_date(o->index.b[i].id);
        b->size = o->index.b[i].size;
        b->current = cur.id[0] && !strcmp(cur.id, o->index.b[i].id);
    }
    free(o);
}

static int fw_files(ui_fw_file_t *out, int max, int *others)
{
    fw_build_t cur;
    fw_current(&cur);
    fw_file_t *f = calloc(FW_FILES, sizeof *f);
    int n = f && sys_managed() ? fw_find_archives(cur.soc, f, FW_FILES, others) : 0;
    if (!f && others) *others = 0;
    int k = 0;
    for (int i = 0; i < n && k < max; ++i, ++k) {
        CP(out[k].path, f[i].path);
        out[k].size = f[i].size;
        out[k].mtime = f[i].mtime;
        CP(out[k].soc, f[i].soc);
        out[k].ours = f[i].ours;
    }
    free(f);
    return k;
}

static int fw_start(int source, const char *what, int wipe, int confirm, char *err, size_t cap)
{
    int rc = mgmt_fw_start(source, what, wipe, confirm, err, cap);
    if (rc == MGMT_EUNMANAGED) snprintf(err, cap, _("vigild does not manage this system (it is not OpenIPC firmware)"));
    return rc;
}

static int fw_check(char *err, size_t cap)
{
    int rc = mgmt_fw_check(err, cap);
    if (rc == MGMT_EUNMANAGED) snprintf(err, cap, _("vigild does not manage this system (it is not OpenIPC firmware)"));
    return rc;
}

#ifdef VIGIL_HAVE_USERS
/* ---- configuration export and import, the resets (backup.h) -------------------------
 * The work runs on a thread of its own: an export or import derives its
 * key for a second or more, and the screen must not stop meanwhile. One
 * at a time; the page polls for the outcome. */

_Static_assert((int)UI_CFG_EPASSWORD == (int)BACKUP_EPASSWORD && (int)UI_CFG_ECHANGED == (int)BACKUP_ECHANGED &&
                   (int)UI_CFG_EVERSION == (int)BACKUP_EVERSION && (int)UI_CFG_EBUSY == (int)BACKUP_EBUSY &&
                   (int)UI_CFG_EUNMANAGED == (int)BACKUP_EUNMANAGED,
               "the model's codes are backup.h's");

static struct {
    pthread_mutex_t lock;
    int             busy, done;
    int             op;             /* 0 export, 1 import, 2 reset */
    char            dir[128], path[256], pw[160];
    int             hostname, apply, level, network;
    ui_cfg_result_t r;
} g_cj = { .lock = PTHREAD_MUTEX_INITIALIZER };

static int cfg_places(ui_cfg_place_t *out, int max)
{
    backup_place_t p[16];
    int n = backup_places(p, max < 16 ? max : 16);
    for (int i = 0; i < n; ++i) {
        CP(out[i].path, p[i].path);
        CP(out[i].label, p[i].label);
    }
    return n;
}

static int cfg_files(ui_cfg_file_t *out, int max)
{
    backup_file_t *f = calloc(32, sizeof *f);
    int n = f ? backup_files(f, max < 32 ? max : 32) : 0;
    for (int i = 0; i < n; ++i) {
        CP(out[i].path, f[i].path);
        CP(out[i].name, f[i].name);
        out[i].size = f[i].size;
        out[i].mtime = f[i].mtime;
    }
    free(f);
    return n;
}

static void *cfg_worker(void *arg)
{
    vg_thread_name("ui-cfg");
    (void)arg;
    ui_cfg_result_t *r = calloc(1, sizeof *r);
    backup_summary_t *s = calloc(1, sizeof *s);
    char err[300] = "";
    if (!r || !s) {
        free(r);
        free(s);
        pthread_mutex_lock(&g_cj.lock);
        g_cj.r.rc = UI_CFG_EIO;
        snprintf(g_cj.r.msg, sizeof g_cj.r.msg, _("out of memory"));
        g_cj.busy = 0;
        g_cj.done = 1;
        pthread_mutex_unlock(&g_cj.lock);
        return NULL;
    }
    if (g_cj.op == 0) {
        r->rc = backup_export_to(g_cj.dir, g_cj.pw[0] ? g_cj.pw : NULL, r->path, sizeof r->path, err, sizeof err);
        if (r->rc == BACKUP_OK) snprintf(err, sizeof err, _("Saved as %s"), r->path);
    } else if (g_cj.op == 1) {
        backup_import_opts_t o = { .password = g_cj.pw, .apply = g_cj.apply, .hostname = g_cj.hostname };
        r->rc = backup_import_file(g_cj.path, &o, s, err, sizeof err);
        r->secrets = s->secrets;
        r->applied = s->applied;
        r->reboot = s->reboot;
        r->net_cuts = s->net_cuts;
        for (int i = 0; i < s->n_lines && i < UI_CFG_LINES; ++i) {
            r->kind[i] = s->kind[i];
            CP(r->line[i], s->line[i]);
        }
        r->n_lines = s->n_lines < UI_CFG_LINES ? s->n_lines : UI_CFG_LINES;
        if (r->rc == BACKUP_OK) snprintf(err, sizeof err, "%s", s->applied ? _("Imported") : _("Checked"));
    } else if (g_cj.level == 0) {
        r->rc = backup_reset_vigil(g_cj.network, &r->reboot, err, sizeof err);
        if (r->rc == BACKUP_OK)
            snprintf(err, sizeof err, _("vigil's settings are the image's again%s"),
                     r->reboot ? _("; rebooting for the network") : "");
    } else {
        r->rc = backup_reset_factory(err, sizeof err);
        r->reboot = r->rc == BACKUP_OK;
        if (r->rc == BACKUP_OK) snprintf(err, sizeof err, _("Factory reset: vigild stops, the firmware resets and reboots"));
    }
    CP(r->msg, err);
    pthread_mutex_lock(&g_cj.lock);
    g_cj.r = *r;
    secret_wipe(g_cj.pw, sizeof g_cj.pw);
    g_cj.busy = 0;
    g_cj.done = 1;
    pthread_mutex_unlock(&g_cj.lock);
    free(r);
    free(s);
    return NULL;
}

/* Start `op` with the arguments already in g_cj (under its lock). */
static int cfg_start_locked(char *err, size_t cap)
{
    g_cj.busy = 1;
    g_cj.done = 0;
    memset(&g_cj.r, 0, sizeof g_cj.r);
    pthread_t t;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    int rc = pthread_create(&t, &at, cfg_worker, NULL);
    pthread_attr_destroy(&at);
    if (rc != 0) {
        g_cj.busy = 0;
        secret_wipe(g_cj.pw, sizeof g_cj.pw);
        snprintf(err, cap, _("cannot start it (no thread)"));
        return UI_MGMT_EFAIL;
    }
    return 0;
}

static int cfg_begin(char *err, size_t cap)
{
    pthread_mutex_lock(&g_cj.lock);
    if (g_cj.busy) {
        pthread_mutex_unlock(&g_cj.lock);
        snprintf(err, cap, _("another export, import or reset is under way"));
        return UI_MGMT_EBUSY;
    }
    return 0;
}

static int cfg_export(const char *dir, const char *password, char *err, size_t cap)
{
    if (cfg_begin(err, cap) < 0) return UI_MGMT_EBUSY;
    g_cj.op = 0;
    CP(g_cj.dir, dir);
    CP(g_cj.pw, password ? password : "");
    int rc = cfg_start_locked(err, cap);
    pthread_mutex_unlock(&g_cj.lock);
    return rc;
}

static int cfg_import(const char *path, const char *password, int hostname, int apply, char *err, size_t cap)
{
    if (cfg_begin(err, cap) < 0) return UI_MGMT_EBUSY;
    g_cj.op = 1;
    CP(g_cj.path, path);
    CP(g_cj.pw, password ? password : "");
    g_cj.hostname = hostname;
    g_cj.apply = apply;
    int rc = cfg_start_locked(err, cap);
    pthread_mutex_unlock(&g_cj.lock);
    return rc;
}

static int cfg_reset(int level, int network, char *err, size_t cap)
{
    if (cfg_begin(err, cap) < 0) return UI_MGMT_EBUSY;
    g_cj.op = 2;
    g_cj.level = level;
    g_cj.network = network;
    g_cj.pw[0] = 0;
    int rc = cfg_start_locked(err, cap);
    pthread_mutex_unlock(&g_cj.lock);
    return rc;
}

static int cfg_poll(ui_cfg_result_t *r)
{
    pthread_mutex_lock(&g_cj.lock);
    int rc = g_cj.busy ? UI_MGMT_EBUSY : g_cj.done ? 0 : UI_MGMT_EINVAL;
    if (rc == 0) {
        *r = g_cj.r;
        g_cj.done = 0;
    }
    pthread_mutex_unlock(&g_cj.lock);
    return rc;
}
#endif

/* ---- LLDP ------------------------------------------------------------------------------ */

static void lldp_now(ui_lldp_t *out)
{
    mgmt_lldp_status_t *s = malloc(sizeof *s);
    memset(out, 0, sizeof *out);
    if (!s) return;
    mgmt_lldp_status(s);
    out->enabled = s->enabled;
    for (int i = 0; i < s->n_ifs && i < UI_LLDP_IFS; ++i, ++out->n_ifs) {
        CP(out->ifs[i].name, s->ifs[i].ifname);
        out->ifs[i].sending = s->ifs[i].sending;
        CP(out->ifs[i].error, s->ifs[i].error);
    }
    for (int i = 0; i < s->n_neighbors && i < UI_LLDP_NEIGHBORS; ++i, ++out->n_nb) {
        const lldp_neighbor_t *n = &s->neighbor[i].n;
        CP(out->nb[i].iface, s->neighbor[i].ifname);
        CP(out->nb[i].name, n->sysname[0] ? n->sysname : n->chassis);
        if (n->port_desc[0] && strcmp(n->port_desc, n->port))
            snprintf(out->nb[i].port, sizeof out->nb[i].port, "%.30s (%.30s)", n->port, n->port_desc);
        else CP(out->nb[i].port, n->port);
        CP(out->nb[i].addr, n->mgmt);
        lldp_caps_text(n->caps_on ? n->caps_on : n->caps, out->nb[i].caps, sizeof out->nb[i].caps);
        out->nb[i].vlan = n->vlan;
    }
    free(s);
}

/* ---- RTMP ------------------------------------------------------------------------------ */

static int rtmp_states(ui_rtmp_state_t *out, int max)
{
    rtmp_push_status_t st[CONFIG_RTMP_MAX];
    int n = rtmp_push_status(st, CONFIG_RTMP_MAX);
    if (n > max) n = max;
    for (int i = 0; i < n; ++i) {
        ui_rtmp_state_t *o = &out[i];
        memset(o, 0, sizeof *o);
        CP(o->name, st[i].name);
        o->state = st[i].state == RTMP_PUSH_WAITING      ? UI_RTMP_WAITING
                   : st[i].state == RTMP_PUSH_CONNECTING ? UI_RTMP_CONNECTING
                   : st[i].state == RTMP_PUSH_LIVE       ? UI_RTMP_LIVE
                   : st[i].state == RTMP_PUSH_ERROR      ? UI_RTMP_ERROR
                                                         : UI_RTMP_OFF;
        CP(o->message, st[i].message);
        o->retry_in = st[i].retry_in;
        CP(o->server, st[i].server);
        CP(o->video, st[i].video);
        CP(o->audio, st[i].audio);
        o->kbps = st[i].kbps;
        o->dropped = st[i].dropped;
        o->reconnects = st[i].reconnects;
        o->bytes = (long long)st[i].bytes;
        o->live_s = st[i].live_s;
    }
    return n;
}

static void rtmp_caps(int *tls, int *aac)
{
    *tls = vg_conn_tls_available();
    *aac = aac_enc_available();
}

/* ---- P2P ------------------------------------------------------------------------------- */

static int p2p_states(ui_p2p_state_t *out, int max)
{
    mgmt_p2p_status_t st[CONFIG_P2P_MAX];
    int n = mgmt_p2p_status(st, CONFIG_P2P_MAX);
    if (n > max) n = max;
    for (int i = 0; i < n; ++i) {
        ui_p2p_state_t *o = &out[i];
        memset(o, 0, sizeof *o);
        CP(o->name, st[i].name);
        o->state = st[i].state == P2P_OFF           ? UI_P2P_OFF
                   : st[i].state == P2P_UNAVAILABLE ? UI_P2P_UNAVAILABLE
                   : st[i].state == P2P_CONNECTED   ? UI_P2P_CONNECTED
                   : st[i].state == P2P_ERROR       ? UI_P2P_ERROR
                                                    : UI_P2P_CONNECTING;
        o->since = st[i].since;
        CP(o->iface, st[i].iface);
        CP(o->address, st[i].address);
        CP(o->client_id, st[i].client_id);
        CP(o->message, st[i].message);
        o->restarts = st[i].restarts;
        o->retry_in = st[i].retry_in;
        for (int k = 0; k < st[i].n_peers && k < UI_P2P_PEERS; ++k) {
            CP(o->peers[k], st[i].peer[k].id);
            o->direct[k] = st[i].peer[k].direct;
            o->n_direct += st[i].peer[k].direct;
            ++o->n_peers;
        }
    }
    return n;
}

/* ---- plugins --------------------------------------------------------------------------- */

static int plugins_(ui_plugin_t *out, int max, const char *lang)
{
    _Static_assert((int)UI_PLUGIN_BLOCK == (int)PLUGIN_F_BLOCK && (int)UI_PLUGIN_ERROR == (int)PLUGIN_ERROR &&
                   UI_PLUGIN_FIELDS >= PLUGIN_FIELDS && UI_PLUGIN_OPTS >= PLUGIN_OPTIONS, "ui_model.h's as mgmt_plugin.h's");
    _Static_assert(UI_QR_MAX == QR_MAX, "ui_model.h's as qr.h's");
    mgmt_plugin_t *p = calloc(CONFIG_PLUGINS, sizeof *p);
    if (!p) return 0;
    int n = mgmt_plugins(p, max < CONFIG_PLUGINS ? max : CONFIG_PLUGINS, lang);
    for (int i = 0; i < n; ++i) {
        ui_plugin_t *o = &out[i];
        memset(o, 0, sizeof *o);
        CP(o->id, p[i].id);
        CP(o->name, p[i].name);
        CP(o->version, p[i].version);
        CP(o->about, p[i].about);
        CP(o->message, p[i].message);
        o->enabled = p[i].enabled;
        o->clients = p[i].remote;
        o->state = (int)p[i].state;
        o->retry_in = p[i].retry_in;
        o->n_fields = p[i].n_fields;
        for (int k = 0; k < p[i].n_fields; ++k) {
            const plugin_field_t *f = &p[i].field[k];
            ui_plugin_field_t *u = &o->field[k];
            CP(u->key, f->key);
            CP(u->label, f->label);
            CP(u->hint, f->hint);
            CP(u->value, f->value);
            CP(u->empty, f->empty);
            CP(u->show_if, f->show_if);
            CP(u->right, f->right);
            u->right_def = f->right_def;
            u->type = (int)f->type;
            u->min = f->min;
            u->max = f->max;
            u->n_opt = f->n_opt;
            for (int j = 0; j < f->n_opt; ++j) {
                CP(u->opt[j].value, f->opt[j].value);
                CP(u->opt[j].label, f->opt[j].label);
            }
        }
    }
    free(p);
    return n;
}

static int plugin_clients(ui_plugin_client_t *out, int max)
{
    netip_remote_t r[16];
    int n = netip_server_remotes(r, max < 16 ? max : 16);
    for (int i = 0; i < n; ++i) {
        CP(out[i].from, r[i].from);
        CP(out[i].user, r[i].user);
        out[i].streams = r[i].streams;
    }
    return n;
}

static int plugin_save(const char *id, int enabled, int n, const char *const *key, const char *const *value, char *field,
                       size_t fcap, char *err, size_t cap)
{
    mgmt_plugin_set_t s = { .enabled = enabled };
    schema_errors_t e;
    memset(&e, 0, sizeof e);
    for (; s.n < n && s.n < PLUGIN_FIELDS; ++s.n) {
        s.key[s.n] = key[s.n];
        s.value[s.n] = value[s.n];
    }
    config_rc_t rc = mgmt_plugin_save(id, &s, &e);
    if (rc == CONFIG_OK || rc == CONFIG_EUNSYNCED) return 0;
    snprintf(field, fcap, "%s", e.n ? e.e[0].path : "");
    snprintf(err, cap, "%s", e.n ? e.e[0].msg : rc == CONFIG_ESTALE ? "the settings changed meanwhile" : "error");
    return -1;
}

/* ---- the plugins' rights ---- */

static int rights_(ui_right_t *out, int max, const char *lang)
{
    _Static_assert((int)UI_RIGHT_FULL == (int)RIGHT_FULL && (int)UI_RIGHT_VIEW == (int)RIGHT_VIEW, "ui_model.h's as users.h's");
    mgmt_right_t r[UI_RIGHTS];
    int n = mgmt_plugin_rights(r, max < UI_RIGHTS ? max : UI_RIGHTS, lang);
    for (int i = 0; i < n; ++i) {
        CP(out[i].id, r[i].id);
        CP(out[i].plugin, r[i].plugin);
        CP(out[i].label, r[i].label);
        out[i].clients = r[i].clients;
        out[i].def = r[i].def;
    }
    return n;
}

static int rights_set(const ui_right_set_t *s, int n, char *err, size_t cap)
{
    users_err_t e = { 0 };
    users_right_set_t *t = calloc((size_t)n + 1, sizeof *t);
    if (!t) {
        snprintf(err, cap, "out of memory");
        return -1;
    }
    for (int i = 0; i < n; ++i) t[i] = (users_right_set_t){ s[i].group, s[i].right, s[i].level };
    users_rc_t rc = users_rights_set(t, n, &e);
    free(t);
    if (rc) snprintf(err, cap, "%s", e.msg);
    return rc ? -1 : 0;
}

static const ui_mgmt_t g_mgmt = {
    .qr = qr_encode, .rights = rights_, .right_of = users_right_of, .right_user = users_right, .rights_set = rights_set,
    .plugin_count = mgmt_plugin_count, .plugins = plugins_, .plugin_clients = plugin_clients,
    .plugin_save = plugin_save, .plugin_press = mgmt_plugin_press,
    .managed = managed,
    .aliases_get = aliases_get, .alias_check = alias_check, .aliases_set = aliases_set,
    .ifaces_get = ifaces_get, .iface_apply = iface_apply, .iface_remove = mgmt_net_remove,
    .wifi_get = wifi_get, .wifi_scan_start = wifi_scan_start, .wifi_scan = wifi_scan_, .wifi_set = wifi_set_,
    .lte_get = lte_get, .lte_profile = mgmt_lte_profile,
    .services = services, .ddns_update = mgmt_ddns_update, .smtp_test = mgmt_smtp_test,
    .telegram_state = telegram_state, .telegram_test = mgmt_telegram_test,
    .hook_state = hook_state, .hook_test = mgmt_hook_test,
    .nas_test = nas_test, .nas_support = sys_nas_support, .nas_states = nas_states,
    .curl = curl_available, .job = job,
    .disks = disks, .disk_formats = sys_disk_formats, .disk_format = mgmt_disk_format,
    .disk_mount = mgmt_disk_mount, .disk_unmount = mgmt_disk_unmount, .rec_targets = rec_targets,
    .rec_takeover = rec_takeover,
    .rec_depth = rec_depth,
    .raid_supported = raid_supported, .raid_levels = sys_raid_levels, .raids = raids, .raid_create = raid_create,
    .raid_replace = mgmt_raid_replace, .raid_delete = raid_delete,
    .smart_read = smart_read_, .smart_get = smart_get, .selftest = mgmt_selftest, .scan_start = scan_start_, .scan_impact = scan_impact_,
    .scan_get = scan_get, .scan_pause = mgmt_scan_pause, .scan_stop = mgmt_scan_stop,
    .time_get = time_get, .zones = zones, .zone_name = zone_name, .zone_tz = zone_tz, .tz_parse = tz_parse_,
    .tz_build = tz_build_, .time_set = time_set, .ntp_set = ntp_set, .ntp_sync = ntp_sync_now,
    .hostname_get = hostname_get, .hostname_set = mgmt_hostname_set,
#ifdef VIGIL_HAVE_USERS
    .users_gen = users_gen, .users = users_, .groups = groups_, .perm_names = users_perm_names,
    .n_perms = PERM_N, .user_add = user_add, .user_update = user_update, .user_delete = user_delete,
    .group_set = group_set, .group_delete = group_delete, .login = login_, .listening = listening,
    .system_password = system_password,
    .cfg_places = cfg_places, .cfg_files = cfg_files, .cfg_export = cfg_export, .cfg_import = cfg_import,
    .cfg_reset = cfg_reset, .cfg_poll = cfg_poll,
#endif
    .system_user = system_user, .power = power, .maint = maint,
    .fw_status = fw_status, .fw_online = fw_online, .fw_files = fw_files, .fw_check = fw_check,
    .fw_start = fw_start, .fw_confirm = mgmt_fw_confirm, .fw_cancel = mgmt_fw_cancel, .fw_dismiss = mgmt_fw_dismiss,
    .p2p_available = mgmt_p2p_available, .p2p_states = p2p_states,
    .rtmp_states = rtmp_states, .rtmp_caps = rtmp_caps,
    .lldp = lldp_now,
};

const ui_mgmt_t *ui_mgmt_model(void) { return &g_mgmt; }
