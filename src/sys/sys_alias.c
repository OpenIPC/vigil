/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sys_alias.c — interface aliases with ip, VNIC's address (sys_alias.h). */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>

#include "config.h"
#include "disc_proto.h"
#include "sys.h"
#include "sys_alias.h"

#define IP_SECS     5
#define ARPING_SECS 5
#define ADDRS_OUT   (16u << 10)
#define ROUTES_OUT  (16u << 10)

static void label_of(const char *ifname, char *out, size_t cap)
{
    snprintf(out, cap, "%.12s%s", ifname, NET_ALIAS_TAG);
}

/* One "inet a.b.c.d/p ... [secondary] ... [label]" line of interface
 * `ifname`. */
static int parse_inet(const char *line, const char *ifname, net_addr_t *a)
{
    char tok[16][48];
    int n = 0;
    for (const char *p = line; *p && n < 16;) {
        while (*p == ' ' || *p == '\t') ++p;
        size_t l = strcspn(p, " \t\n");
        if (!l) break;
        snprintf(tok[n++], sizeof tok[0], "%.*s", (int)(l < 47 ? l : 47), p);
        p += l;
    }
    if (n < 2 || strcmp(tok[0], "inet")) return -1;
    memset(a, 0, sizeof *a);
    snprintf(a->ifname, sizeof a->ifname, "%s", ifname);
    char *slash = strchr(tok[1], '/');
    a->prefix = slash ? atoi(slash + 1) : 32;
    if (slash) *slash = 0;
    uint32_t v;
    if (disc_ip_parse(tok[1], &v) < 0 || a->prefix < 0 || a->prefix > 32) return -1;
    snprintf(a->addr, sizeof a->addr, "%.15s", tok[1]);
    snprintf(a->label, sizeof a->label, "%s", ifname);
    /* Keywords that take a value: their value is not the label. */
    static const char *const valued[] = { "brd", "peer", "scope", "metric", "proto", NULL };
    for (int i = 2; i < n; ++i) {
        int skip = 0;
        for (int k = 0; valued[k]; ++k)
            if (!strcmp(tok[i], valued[k])) skip = 1;
        if (skip) {
            ++i;
            continue;
        }
        if (!strcmp(tok[i], "secondary")) a->secondary = 1;
        else if (!strncmp(tok[i], ifname, strlen(ifname)) && tok[i][strlen(ifname)] == ':')
            snprintf(a->label, sizeof a->label, "%.15s", tok[i]);
    }
    char ours[24];
    label_of(ifname, ours, sizeof ours);
    a->ours = !strcmp(a->label, ours);
    return 0;
}

int net_addrs(const char *ifname, net_addr_t *out, int max)
{
    char *buf = malloc(ADDRS_OUT);
    if (!buf) return -1;
    int rc = ifname ? sys_run(buf, ADDRS_OUT, IP_SECS, "ip", "-4", "addr", "show", "dev", ifname, NULL)
                    : sys_run(buf, ADDRS_OUT, IP_SECS, "ip", "-4", "addr", "show", NULL);
    if (rc != 0) {
        free(buf);
        return -1;
    }
    int n = 0;
    char cur[16] = "";
    for (char *line = buf; line && *line && n < max;) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = 0;
        if (line[0] >= '0' && line[0] <= '9') {
            /* "2: eth0: <BROADCAST,...>", "3: eth0.5@eth0: <...>" */
            const char *p = strchr(line, ':');
            if (p) {
                p += 1 + strspn(p + 1, " ");
                size_t l = strcspn(p, ":@ ");
                snprintf(cur, sizeof cur, "%.*s", (int)(l < 15 ? l : 15), p);
            }
        } else if (cur[0] && parse_inet(line, cur, &out[n]) == 0) {
            ++n;
        }
        line = nl ? nl + 1 : NULL;
    }
    free(buf);
    return n;
}

static int cidr_ok(const char *ifname, const char *cidr, char *err, size_t cap)
{
    size_t l = strlen(ifname);
    if (!l || l > 12 || strspn(ifname, "abcdefghijklmnopqrstuvwxyz0123456789_.-") != l || ifname[0] == '.') {
        snprintf(err, cap, "not an interface name");
        return -1;
    }
    return config_cidr(cidr, NULL, NULL, err, cap);
}

int net_alias_add(const char *ifname, const char *cidr, char *err, size_t cap)
{
    if (cidr_ok(ifname, cidr, err, cap) < 0) return -1;
    char label[24], out[256];
    label_of(ifname, label, sizeof label);
    int rc = sys_run(out, sizeof out, IP_SECS, "ip", "addr", "add", cidr, "brd", "+", "dev", ifname, "label", label,
                     NULL);
    if (rc == 0 || strstr(out, "File exists")) return 0;
    sys_trim(out);
    snprintf(err, cap, "ip addr add %s: %s", cidr, out[0] ? out : "failed");
    return -1;
}

/* Without promote_secondaries the kernel removes every other address of
 * a subnet with its first one: an alias added before the DHCP lease came
 * would take the lease's address along. */
static void promote_secondaries(const char *ifname)
{
    char p[96], v[8], full[512];
    snprintf(p, sizeof p, "/proc/sys/net/ipv4/conf/%s/promote_secondaries", ifname);
    if (!sys_exists(p) || !strcmp(sys_read_line(p, v, sizeof v), "1")) return;
    FILE *f = fopen(sys_path(full, sizeof full, p), "w");
    if (!f) return;
    fputs("1\n", f);
    fclose(f);
}

int net_alias_del(const char *ifname, const char *cidr, char *err, size_t cap)
{
    if (cidr_ok(ifname, cidr, err, cap) < 0) return -1;
    promote_secondaries(ifname);
    char out[256];
    int rc = sys_run(out, sizeof out, IP_SECS, "ip", "addr", "del", cidr, "dev", ifname, NULL);
    if (rc == 0 || strstr(out, "Cannot assign")) return 0;
    sys_trim(out);
    snprintf(err, cap, "ip addr del %s: %s", cidr, out[0] ? out : "failed");
    return -1;
}

static void fail(net_sync_t *r, const char *err)
{
    if (!r->failed++) snprintf(r->err, sizeof r->err, "%s", err);
}

int net_alias_sync(const char *ifname, const char *const *want, int n, net_sync_t *r)
{
    memset(r, 0, sizeof *r);
    net_addr_t cur[NET_ADDRS_MAX];
    int nc = net_addrs(ifname, cur, NET_ADDRS_MAX);
    if (nc < 0) {
        snprintf(r->err, sizeof r->err, "ip -4 addr show dev %s failed", ifname);
        return -1;
    }
    char err[160], cidr[24];
    int keep[NET_ADDRS_MAX] = { 0 };
    for (int i = 0; i < n; ++i) {
        uint32_t ip;
        int p;
        if (config_cidr(want[i], &ip, &p, err, sizeof err) < 0) {
            fail(r, err);
            continue;
        }
        int there = 0;
        for (int k = 0; k < nc; ++k) {
            uint32_t v;
            if (disc_ip_parse(cur[k].addr, &v) < 0 || v != ip) continue;
            if (cur[k].prefix == p || !cur[k].ours) {
                keep[k] = there = 1;    /* there, or the system's own (config_check_aliases) */
            }
        }
        if (there) continue;
        if (net_alias_add(ifname, want[i], err, sizeof err) < 0) fail(r, err);
        else ++r->added;
    }
    for (int k = 0; k < nc; ++k) {
        if (!cur[k].ours || keep[k]) continue;
        snprintf(cidr, sizeof cidr, "%s/%d", cur[k].addr, cur[k].prefix);
        if (net_alias_del(ifname, cidr, err, sizeof err) < 0) fail(r, err);
        else ++r->removed;
    }
    return 0;
}

int net_private(uint32_t ip)
{
    return (ip >> 24) == 10 || (ip >> 20) == (0xac10u >> 4) || (ip >> 16) == 0xc0a8u || (ip >> 22) == (0x6440u >> 6);
}

int net_routed(const char *ifname, uint32_t ip)
{
    enum { UP = 1, REJECT = 0x200 };        /* RTF_UP, RTF_REJECT */
    int found = 0;
    char *buf = malloc(ROUTES_OUT);
    if (buf && sys_read("/proc/net/route", buf, ROUTES_OUT) > 0)
        for (char *l = strchr(buf, '\n'); l && *++l && !found; l = strchr(l, '\n')) {
            char dev[32];
            unsigned dst, gw, flags, mask;      /* addresses as they lie in memory */
            if (sscanf(l, "%31s %x %x %x %*s %*s %*s %x", dev, &dst, &gw, &flags, &mask) != 5) continue;
            if (!mask || !(flags & UP) || (flags & REJECT) || (!gw && !strcmp(dev, ifname))) continue;
            found = (htonl(ip) & mask) == dst;
        }
    free(buf);
    return found;
}

int net_covers(const net_addr_t *a, int n, uint32_t ip)
{
    for (int i = 0; i < n; ++i) {
        uint32_t v;
        if (disc_ip_parse(a[i].addr, &v) < 0 || a[i].prefix < 1) continue;
        uint32_t m = a[i].prefix >= 32 ? 0xffffffffu : ~(0xffffffffu >> a[i].prefix);
        if ((v & m) == (ip & m)) return i;
    }
    return -1;
}

int vnic_pick(const char *ifname, uint32_t cam, const uint32_t *avoid, int n_avoid, char *cidr, size_t cap,
              char *err, size_t ecap)
{
    uint32_t net = cam & 0xffffff00u;
    int asked = 0, last = VNIC_FIRST;
    for (int h = VNIC_FIRST; h >= 2 && asked < VNIC_TRIES; --h) {
        uint32_t v = net | (uint32_t)h;
        int skip = v == cam;
        for (int i = 0; i < n_avoid && !skip; ++i) skip = avoid[i] == v;
        if (skip) continue;
        char a[16], out[256];
        disc_ip_str(v, a, sizeof a);
        ++asked;
        last = h;
        /* -D: duplicate address detection, from 0.0.0.0, so the recorder
         * needs no address in that subnet to ask; 1 when one answered. */
        int rc = sys_run(out, sizeof out, ARPING_SECS, "arping", "-D", "-q", "-c", "2", "-w", "2", "-I", ifname, a,
                         NULL);
        if (rc == 0) {
            snprintf(cidr, cap, "%s/24", a);
            return 0;
        }
        if (rc == 127) {
            snprintf(err, ecap, "VNIC needs arping, which this firmware does not have");
            return -1;
        }
        if (rc != 1) {
            snprintf(err, ecap, "arping %s: exit %d", a, rc);
            return -1;
        }
    }
    char n0[16];
    disc_ip_str(net, n0, sizeof n0);
    snprintf(err, ecap, "no free address in %s/24 (.%d to .%d answer ARP)", n0, VNIC_FIRST, last);
    return -1;
}
