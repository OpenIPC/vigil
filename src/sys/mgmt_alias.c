/* SPDX-License-Identifier: GPL-3.0-or-later */
/* mgmt_alias.c — the interfaces' aliases kept as ip_aliases says, and
 * VNIC (mgmt.h, sys_alias.h).
 *
 * One job (mgmt.c's J_ALIAS, on the I/O queue) does it all: it runs when
 * the settings change (a camera added anywhere: the Channels page, the
 * API, a search's auto-add; an alias added on a page), right after a
 * network change, and every ALIAS_EVERY seconds, which is what brings
 * aliases back after an interface lost them (ifdown, a DHCP deconfig).
 *
 *   VNIC     with network.vnic, an enabled camera at a private address
 *            that no address of the recorder reaches (but VNIC's own)
 *            gets an automatic alias in its /24 on eth0 (vnic_pick:
 *            .250 down, asked by ARP); an automatic alias whose subnet
 *            holds no such camera any more goes. Both are writes of
 *            ip_aliases through the store, so the pages and the file
 *            show them.
 *   apply    net_alias_sync on every interface named there, and on every
 *            one that still has an alias of vigild's.
 *   status   the addresses ip lists afterwards, for the pages. */
#define _DEFAULT_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cJSON.h"
#include "config.h"
#include "disc_proto.h"
#include "events.h"
#include "log.h"
#include "mgmt.h"
#include "sys.h"
#include "sys_alias.h"
#include "sys_net.h"

#define VNIC_IF     "eth0"
#define VNIC_RETRY  300             /* s before a subnet with no free address is tried again */
#define FAILS       8

static pthread_mutex_t g_al = PTHREAD_MUTEX_INITIALIZER;
static struct {
    net_addr_t addrs[NET_ADDRS_MAX];
    int        n, known;
    unsigned   gen;
    int        gen_known, queued, now;
    time_t     next, started;
    struct { uint32_t net; time_t at; } fail[FAILS];
    char       last_err[160];
} g;
static int g_every = 10, g_settle = 30;

static time_t mono(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec;
}

void mgmt_alias_timing(int every_s, int settle_s)
{
    g_every = every_s > 0 ? every_s : 1;
    g_settle = settle_s;
}

/* ---- the system's own addresses ------------------------------------------------------ */

/* An address an interface has other than as vigild's alias: refused as
 * an alias (config_set_alias_check). */
static int alias_clash(const char *ifname, uint32_t ip, char *err, size_t cap)
{
    char a[16];
    disc_ip_str(ip, a, sizeof a);
    pthread_mutex_lock(&g_al);
    for (int i = 0; i < g.n; ++i) {
        uint32_t v;
        if (!g.addrs[i].ours && disc_ip_parse(g.addrs[i].addr, &v) == 0 && v == ip) {
            snprintf(err, cap, "%s is %s's own address", a, g.addrs[i].ifname);
            pthread_mutex_unlock(&g_al);
            return -1;
        }
    }
    pthread_mutex_unlock(&g_al);
    /* What it has this moment, and its static address (down, or the
     * addresses not read yet). */
    char now[16] = "", mask[16];
    uint32_t v;
    if (sys_ops()->ifaddr(ifname, now, mask, sizeof now) == 0 && disc_ip_parse(now, &v) == 0 && v == ip) {
        snprintf(err, cap, "%s is %s's own address", a, ifname);
        return -1;
    }
    net_cfg_t nc;
    char e[64];
    if (net_read(ifname, &nc, e, sizeof e) == 0 && !nc.dhcp && disc_ip_parse(nc.address, &v) == 0 && v == ip) {
        snprintf(err, cap, "%s is %s's static address", a, ifname);
        return -1;
    }
    return 0;
}

void mgmt_alias_init(void)
{
    pthread_mutex_lock(&g_al);
    memset(&g, 0, sizeof g);
    g.started = mono();
    pthread_mutex_unlock(&g_al);
    config_set_alias_check(alias_clash);
}

void mgmt_alias_shutdown(void) { config_set_alias_check(NULL); }

/* ---- when -------------------------------------------------------------------------------- */

int mgmt_alias_due(time_t now, unsigned gen)
{
    pthread_mutex_lock(&g_al);
    int due = !g.queued && (!g.gen_known || gen != g.gen || g.now || now >= g.next);
    if (due) {
        g.queued = 1;
        g.gen = gen;
        g.gen_known = 1;
        g.now = 0;
        g.next = now + g_every;
    }
    pthread_mutex_unlock(&g_al);
    return due;
}

void mgmt_alias_done(void)
{
    pthread_mutex_lock(&g_al);
    g.queued = 0;
    pthread_mutex_unlock(&g_al);
}

void mgmt_alias_kick(void)
{
    pthread_mutex_lock(&g_al);
    g.now = 1;
    pthread_mutex_unlock(&g_al);
}

/* ---- VNIC ------------------------------------------------------------------------------- */

static uint32_t prefix_mask(int p) { return p >= 32 ? 0xffffffffu : p <= 0 ? 0 : ~(0xffffffffu >> p); }

static char *aliases_json(const config_ip_alias_t *a, int n)
{
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < n; ++i) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "interface", a[i].interface);
        cJSON_AddStringToObject(o, "address", a[i].address);
        cJSON_AddBoolToObject(o, "auto", a[i].is_auto);
        cJSON_AddItemToArray(arr, o);
    }
    char *s = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    return s;
}

static int failed_lately(uint32_t net, time_t now)
{
    pthread_mutex_lock(&g_al);
    int r = 0;
    for (int i = 0; i < FAILS; ++i) r |= g.fail[i].net == net && g.fail[i].at && now - g.fail[i].at < VNIC_RETRY;
    pthread_mutex_unlock(&g_al);
    return r;
}

static void failed_now(uint32_t net, time_t now)
{
    pthread_mutex_lock(&g_al);
    int k = 0;
    for (int i = 0; i < FAILS; ++i) {
        if (g.fail[i].net == net) {
            k = i;
            break;
        }
        if (g.fail[i].at < g.fail[k].at) k = i;
    }
    g.fail[k].net = net;
    g.fail[k].at = now;
    pthread_mutex_unlock(&g_al);
}

/* The enabled cameras at a private IPv4 address. */
static int private_cams(const vigil_config_t *c, uint32_t *out)
{
    int n = 0;
    for (int i = 0; i < c->n_cameras; ++i) {
        if (!c->cameras[i].enabled || !c->cameras[i].addr.protocol[0]) continue;
        uint32_t ip;
        if (disc_ip_parse(c->cameras[i].addr.host, &ip) < 0 || !net_private(ip)) continue;
        int dup = 0;
        for (int k = 0; k < n && !dup; ++k) dup = out[k] == ip;
        if (!dup) out[n++] = ip;
    }
    return n;
}

/* What VNIC changes in ip_aliases, written through the store: 1 when
 * written, 0 when nothing changed (or another write came first: the
 * timer sees its generation and runs again). */
static int vnic_plan(const vigil_config_t *c, unsigned gen, const net_addr_t *all, int n)
{
    int n_auto = 0;
    for (int i = 0; i < c->n_ip_aliases; ++i) n_auto += c->ip_alias[i].is_auto;
    if (!c->network.vnic && !n_auto) return 0;
    uint32_t cams[CHANNEL_MAX];
    int nc = private_cams(c, cams);

    /* The recorder's addresses but VNIC's own: what reaches a camera
     * without it. */
    net_addr_t base[NET_ADDRS_MAX];
    int nb = 0;
    for (int k = 0; k < n; ++k) {
        uint32_t v, ip;
        int is_vnic = 0;
        char e[64];
        if (disc_ip_parse(all[k].addr, &v) < 0) continue;
        for (int i = 0; i < c->n_ip_aliases && !is_vnic; ++i)
            is_vnic = c->ip_alias[i].is_auto && config_cidr(c->ip_alias[i].address, &ip, NULL, e, sizeof e) == 0 &&
                      ip == v;
        if (!is_vnic) base[nb++] = all[k];
    }
    uint32_t need[CHANNEL_MAX];
    int nn = 0, met[CHANNEL_MAX] = { 0 };
    for (int i = 0; c->network.vnic && i < nc; ++i) {
        /* an alias would take the camera off the route that reaches it */
        if (net_covers(base, nb, cams[i]) >= 0 || net_routed(VNIC_IF, cams[i])) continue;
        int dup = 0;
        for (int k = 0; k < nn && !dup; ++k) dup = (need[k] & 0xffffff00u) == (cams[i] & 0xffffff00u);
        if (!dup) need[nn++] = cams[i];
    }

    config_ip_alias_t out[IP_ALIASES_MAX];
    int no = 0, changed = 0;
    for (int i = 0; i < c->n_ip_aliases; ++i) {
        const config_ip_alias_t *a = &c->ip_alias[i];
        uint32_t ip;
        int p, keep = 0;
        char e[64];
        if (a->is_auto && config_cidr(a->address, &ip, &p, e, sizeof e) == 0)
            for (int k = 0; k < nn; ++k)
                if ((need[k] & prefix_mask(p)) == (ip & prefix_mask(p))) keep = met[k] = 1;
        if (!a->is_auto || keep) {
            out[no++] = *a;
            continue;
        }
        changed = 1;
        vg_log("mgmt: VNIC: %s on %s removed: no camera left in its subnet%s", a->address, a->interface,
               c->network.vnic ? "" : " (VNIC is off)");
        events_push(0, "VNIC: %s removed", a->address);
    }

    time_t now = mono();
    char p_if[64];
    snprintf(p_if, sizeof p_if, "/sys/class/net/%s", VNIC_IF);
    for (int k = 0; k < nn; ++k) {
        if (met[k] || no >= IP_ALIASES_MAX) continue;
        uint32_t net = need[k] & 0xffffff00u;
        /* At start the DHCP lease may not be there yet: a camera on the
         * lease's subnet would get an alias it does not need. */
        if (now - g.started < g_settle || failed_lately(net, now) || !sys_exists(p_if)) continue;
        uint32_t avoid[CHANNEL_MAX + NET_ADDRS_MAX];
        int na = 0;
        for (int i = 0; i < nc; ++i) avoid[na++] = cams[i];
        for (int i = 0; i < n; ++i)
            if (disc_ip_parse(all[i].addr, &avoid[na]) == 0) ++na;
        char cidr[24], err[160], cam[16];
        disc_ip_str(need[k], cam, sizeof cam);
        if (vnic_pick(VNIC_IF, need[k], avoid, na, cidr, sizeof cidr, err, sizeof err) < 0) {
            failed_now(net, now);
            vg_log("mgmt: VNIC: for camera %s: %s", cam, err);
            events_push(0, "VNIC: no address for %s", cam);
            continue;
        }
        config_ip_alias_t *a = &out[no++];
        memset(a, 0, sizeof *a);
        snprintf(a->interface, sizeof a->interface, "%s", VNIC_IF);
        snprintf(a->address, sizeof a->address, "%.19s", cidr);
        a->is_auto = 1;
        changed = 1;
        vg_log("mgmt: VNIC: %s on %s for camera %s", cidr, VNIC_IF, cam);
        events_push(0, "VNIC: %s for %s", cidr, cam);
    }
    if (!changed) return 0;
    char *body = aliases_json(out, no);
    schema_errors_t e = { 0 };
    config_rc_t rc = body ? config_put_json_at("ip_aliases", body, strlen(body), gen, &e) : CONFIG_EIO;
    free(body);
    if (rc == CONFIG_OK || rc == CONFIG_EUNSYNCED) return 1;
    if (rc != CONFIG_ESTALE)
        vg_log("mgmt: VNIC: ip_aliases not saved: %s%s%s", e.n ? e.e[0].path : "", e.n ? ": " : "",
               e.n ? e.e[0].msg : "");
    return 0;
}

/* ---- the job ----------------------------------------------------------------------------- */

static void cache(const vigil_config_t *c, net_addr_t *all, int n)
{
    for (int k = 0; k < n; ++k)
        for (int i = 0; i < c->n_ip_aliases; ++i) {
            char a[24];
            snprintf(a, sizeof a, "%s/%d", all[k].addr, all[k].prefix);
            if (c->ip_alias[i].is_auto && !strcmp(c->ip_alias[i].address, a) &&
                !strcmp(c->ip_alias[i].interface, all[k].ifname))
                all[k].is_auto = 1;
        }
    pthread_mutex_lock(&g_al);
    memcpy(g.addrs, all, (size_t)n * sizeof *all);
    g.n = n;
    g.known = 1;
    pthread_mutex_unlock(&g_al);
}

int mgmt_alias_job(char *msg, size_t cap)
{
    vigil_config_t *c = malloc(sizeof *c);
    net_addr_t *all = malloc(NET_ADDRS_MAX * sizeof *all);
    if (!c || !all) {
        free(c);
        free(all);
        mgmt_alias_done();
        snprintf(msg, cap, "out of memory");
        return -1;
    }
    if (sys_fake_files_only()) {
        /* tests/fwup_test.py's vigild: never the host's interfaces */
        snprintf(msg, cap, "a test root with the host's commands: interfaces left alone");
        free(c);
        free(all);
        mgmt_alias_done();
        return 0;
    }
    unsigned gen = config_get(c);
    int n = net_addrs(NULL, all, NET_ADDRS_MAX);
    if (n < 0) {
        snprintf(msg, cap, "ip -4 addr show failed");
        free(c);
        free(all);
        mgmt_alias_done();
        return -1;
    }
    cache(c, all, n);
    if (vnic_plan(c, gen, all, n) > 0) config_get(c);

    /* Every interface named, and every one that has one of vigild's. */
    char ifs[IP_ALIASES_MAX + NET_ADDRS_MAX][16];
    int ni = 0;
    for (int i = 0; i < c->n_ip_aliases + n; ++i) {
        const char *name = i < c->n_ip_aliases ? c->ip_alias[i].interface
                           : all[i - c->n_ip_aliases].ours ? all[i - c->n_ip_aliases].ifname : NULL;
        int seen = !name;
        for (int k = 0; k < ni && !seen; ++k) seen = !strcmp(ifs[k], name);
        if (!seen) snprintf(ifs[ni++], sizeof ifs[0], "%s", name);
    }
    int added = 0, removed = 0, failed = 0;
    char ferr[160] = "";
    for (int k = 0; k < ni; ++k) {
        char p[64];
        snprintf(p, sizeof p, "/sys/class/net/%s", ifs[k]);
        if (!sys_exists(p)) continue;           /* a Wi-Fi adapter not plugged in */
        const char *want[IP_ALIASES_MAX];
        int nw = 0;
        for (int i = 0; i < c->n_ip_aliases; ++i)
            if (!strcmp(c->ip_alias[i].interface, ifs[k])) want[nw++] = c->ip_alias[i].address;
        net_sync_t r;
        if (net_alias_sync(ifs[k], want, nw, &r) < 0) {
            ++failed;
            snprintf(ferr, sizeof ferr, "%s", r.err);
            continue;
        }
        added += r.added;
        removed += r.removed;
        failed += r.failed;
        if (r.failed && !ferr[0]) snprintf(ferr, sizeof ferr, "%s", r.err);
    }
    if (added || removed) {
        vg_log("mgmt: aliases: %d added, %d removed", added, removed);
        n = net_addrs(NULL, all, NET_ADDRS_MAX);
        if (n >= 0) cache(c, all, n);
    }
    /* A failure is logged once, not every ALIAS_EVERY seconds. */
    pthread_mutex_lock(&g_al);
    int fresh = strcmp(g.last_err, ferr) != 0;
    snprintf(g.last_err, sizeof g.last_err, "%s", ferr);
    pthread_mutex_unlock(&g_al);
    if (fresh && ferr[0]) vg_log("mgmt: aliases: %s", ferr);
    snprintf(msg, cap, "%d added, %d removed%s%s", added, removed, failed ? "; " : "", failed ? ferr : "");
    free(c);
    free(all);
    mgmt_alias_done();
    return failed ? -1 : 0;
}

/* ---- for the pages ------------------------------------------------------------------------ */

int mgmt_net_addrs(const char *ifname, net_addr_t *out, int max)
{
    pthread_mutex_lock(&g_al);
    int n = -1;
    if (g.known) {
        n = 0;
        for (int i = 0; i < g.n && n < max; ++i)
            if (!ifname || !strcmp(g.addrs[i].ifname, ifname)) out[n++] = g.addrs[i];
    }
    pthread_mutex_unlock(&g_al);
    return n;
}

int mgmt_aliases(int *vnic, mgmt_alias_t *out, int max)
{
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) return 0;
    config_get(c);
    if (vnic) *vnic = c->network.vnic;
    int n = 0;
    for (int i = 0; i < c->n_ip_aliases && n < max; ++i, ++n) {
        mgmt_alias_t *a = &out[n];
        memset(a, 0, sizeof *a);
        snprintf(a->ifname, sizeof a->ifname, "%s", c->ip_alias[i].interface);
        snprintf(a->address, sizeof a->address, "%s", c->ip_alias[i].address);
        a->is_auto = c->ip_alias[i].is_auto;
        pthread_mutex_lock(&g_al);
        for (int k = 0; k < g.n; ++k) {
            char t[24];
            snprintf(t, sizeof t, "%s/%d", g.addrs[k].addr, g.addrs[k].prefix);
            if (!strcmp(g.addrs[k].ifname, a->ifname) && !strcmp(t, a->address)) a->applied = 1;
        }
        pthread_mutex_unlock(&g_al);
    }
    free(c);
    return n;
}

int mgmt_alias_check(const char *ifname, const char *cidr, const mgmt_alias_t *list, int n, char *err, size_t cap)
{
    size_t l = strlen(ifname);
    if (!l || l > 12 || strspn(ifname, "abcdefghijklmnopqrstuvwxyz0123456789_.-") != l || ifname[0] == '.') {
        snprintf(err, cap, "not an interface name");
        return MGMT_EINVAL;
    }
    uint32_t ip, v;
    if (config_cidr(cidr, &ip, NULL, err, cap) < 0) return MGMT_EINVAL;
    char e[64];
    for (int i = 0; i < n; ++i)
        if (config_cidr(list[i].address, &v, NULL, e, sizeof e) == 0 && v == ip) {
            snprintf(err, cap, "listed already%s", list[i].is_auto ? " (VNIC's)" : "");
            return MGMT_EINVAL;
        }
    return alias_clash(ifname, ip, err, cap) < 0 ? MGMT_EINVAL : MGMT_OK;
}

int mgmt_aliases_set(int vnic, const mgmt_alias_t *list, int n, char *field, size_t fcap, char *err, size_t cap)
{
    field[0] = err[0] = 0;
    if (!sys_managed()) return MGMT_EUNMANAGED;
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) return MGMT_EFAIL;
    int rc = MGMT_OK;
    for (int attempt = 0; attempt < 3; ++attempt) {
        unsigned gen = config_get(c);
        /* The user's own ones as given; VNIC's kept as they are now (they
         * are VNIC's to add and remove), none once it is off. */
        config_ip_alias_t out[IP_ALIASES_MAX];
        mgmt_alias_t seen[IP_ALIASES_MAX];
        int no = 0;
        for (int i = 0; vnic && i < c->n_ip_aliases; ++i)
            if (c->ip_alias[i].is_auto) {
                out[no] = c->ip_alias[i];
                memset(&seen[no], 0, sizeof seen[no]);
                snprintf(seen[no].address, sizeof seen[no].address, "%s", out[no].address);
                seen[no++].is_auto = 1;
            }
        rc = MGMT_OK;
        for (int i = 0; i < n && rc == MGMT_OK; ++i) {
            if (list[i].is_auto) continue;
            if (no >= IP_ALIASES_MAX) {
                snprintf(field, fcap, "aliases[%d]", i);
                snprintf(err, cap, "%d aliases at most", IP_ALIASES_MAX);
                rc = MGMT_EINVAL;
                break;
            }
            int known = 0;
            for (int k = 0; k < c->n_ip_aliases && !known; ++k)
                known = !c->ip_alias[k].is_auto && !strcmp(c->ip_alias[k].address, list[i].address) &&
                        !strcmp(c->ip_alias[k].interface, list[i].ifname);
            /* One saved before is not asked again: it is applied now, and
             * the system's own then. */
            if (!known && mgmt_alias_check(list[i].ifname, list[i].address, seen, no, err, cap) != MGMT_OK) {
                snprintf(field, fcap, "aliases[%d]", i);
                rc = MGMT_EINVAL;
                break;
            }
            memset(&out[no], 0, sizeof out[no]);
            snprintf(out[no].interface, sizeof out[no].interface, "%s", list[i].ifname);
            snprintf(out[no].address, sizeof out[no].address, "%s", list[i].address);
            seen[no] = list[i];
            ++no;
        }
        if (rc != MGMT_OK) break;
        schema_errors_t e = { 0 };
        config_rc_t r = CONFIG_OK;
        if (!vnic != !c->network.vnic) {
            const char *body = vnic ? "{\"vnic\":true}" : "{\"vnic\":false}";
            r = config_put_json_at("network", body, strlen(body), gen, &e);
            if (r == CONFIG_OK || r == CONFIG_EUNSYNCED) gen = config_generation();
        }
        int same = no == c->n_ip_aliases;
        for (int i = 0; i < no && same; ++i)
            same = !strcmp(out[i].address, c->ip_alias[i].address) &&
                   !strcmp(out[i].interface, c->ip_alias[i].interface) && out[i].is_auto == c->ip_alias[i].is_auto;
        if ((r == CONFIG_OK || r == CONFIG_EUNSYNCED) && !same) {
            char *body = aliases_json(out, no);
            r = body ? config_put_json_at("ip_aliases", body, strlen(body), gen, &e) : CONFIG_EIO;
            free(body);
        }
        if (r == CONFIG_ESTALE) continue;   /* VNIC wrote meanwhile: again, with its */
        if (r != CONFIG_OK && r != CONFIG_EUNSYNCED) {
            snprintf(field, fcap, "%s", e.n ? e.e[0].path : "");
            snprintf(err, cap, "%s", e.n ? e.e[0].msg : "cannot save");
            rc = r == CONFIG_EINVAL ? MGMT_EINVAL : MGMT_EFAIL;
        }
        break;
    }
    free(c);
    if (rc == MGMT_OK) mgmt_alias_kick();
    return rc;
}
