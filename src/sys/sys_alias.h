/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sys_alias.h — more IPv4 addresses on an interface (aliases), and VNIC's
 * choice of one for a camera's subnet.
 *
 * An alias is added with the system's ip (busybox or iproute2):
 *
 *   ip addr add 192.168.1.250/24 brd + dev eth0 label eth0:vg
 *
 * The label marks it as vigild's: what vigild removes is only what it
 * labelled, never the interface's own address (static or DHCP) or one a
 * script of the user's added. The interface loses its aliases when it is
 * taken down (ifdown, a network change) and may lose them when the DHCP
 * client deconfigures it, so the caller (mgmt.c) puts them back by
 * calling net_alias_sync again, now and then and after such a change.
 *
 * VNIC (vnic_pick): a camera at 192.168.1.10 that none of the recorder's
 * addresses reaches gets one in its /24, the highest free one from .250
 * down, each asked by ARP (arping -D, duplicate address detection, which
 * needs no address in that subnet) before it is taken. */
#ifndef SYS_ALIAS_H
#define SYS_ALIAS_H

#include <stddef.h>
#include <stdint.h>

#define NET_ADDRS_MAX   32
#define NET_ALIAS_TAG   ":vg"       /* the label: <interface>:vg */

typedef struct {
    char ifname[16];
    char addr[16];                  /* dotted quad */
    int  prefix;
    char label[16];                 /* the interface's name when it has none of its own */
    int  secondary;                 /* ip's "secondary": another address of a subnet it has */
    int  ours;                      /* labelled <interface>:vg */
    int  is_auto;                   /* filled by mgmt.c: VNIC's */
} net_addr_t;

/* The IPv4 addresses of `ifname` (NULL: of every interface) as ip -4 addr
 * show lists them: their number, or -1 when ip failed. */
int net_addrs(const char *ifname, net_addr_t *out, int max);

/* "a.b.c.d/p" (config_cidr's form) on `ifname`, labelled as vigild's;
 * one that is there already is no error. 0, or -1 with `err`. */
int net_alias_add(const char *ifname, const char *cidr, char *err, size_t cap);
/* Remove it; one that is not there is no error. Secondaries are promoted
 * first, so that removing the first address of a subnet does not take the
 * others in it along. */
int net_alias_del(const char *ifname, const char *cidr, char *err, size_t cap);

typedef struct {
    int  added, removed, failed;
    char err[160];                  /* the first failure */
} net_sync_t;

/* Make vigild's aliases on `ifname` exactly `want` (n "a.b.c.d/p"): the
 * missing ones added, its labelled ones that are not wanted removed. An
 * address the interface has already by other means counts as there. 0,
 * or -1 when the addresses could not be read (`r->err`); a failure to add
 * one is counted in r->failed. */
int net_alias_sync(const char *ifname, const char *const *want, int n, net_sync_t *r);

/* 10/8, 172.16/12, 192.168/16 or 100.64/10 (host order). */
int net_private(uint32_t ip);

/* Whether a route other than the default one takes `ip` somewhere: through
 * a gateway, or out of another interface than `ifname` (a VPN's tunnel).
 * `ifname`'s own subnets do not count, its addresses say those. */
int net_routed(const char *ifname, uint32_t ip);

/* The address among `a` whose subnet holds `ip`: its index, or -1. */
int net_covers(const net_addr_t *a, int n, uint32_t ip);

#define VNIC_FIRST 250              /* the first host number tried */
#define VNIC_TRIES 8                /* addresses asked, at most */

/* An address for camera `cam`'s /24 on `ifname`: from .250 down, not the
 * camera's, not one of `avoid` (the other cameras, the recorder's own),
 * the first one no device answers ARP for. 0 and "a.b.c.h/24" in `cidr`,
 * or -1 with `err` (none free among VNIC_TRIES, no arping). */
int vnic_pick(const char *ifname, uint32_t cam, const uint32_t *avoid, int n_avoid, char *cidr, size_t cap,
              char *err, size_t ecap);

#endif /* SYS_ALIAS_H */
