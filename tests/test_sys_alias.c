/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_sys_alias.c — aliases on a fake system (sys_alias.h): ip's output
 * read, aliases added, kept across a reapply and after the interface lost
 * them, removed only when they are vigild's; VNIC's subnet and its probe
 * of free addresses. */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sys.h"
#include "sys_alias.h"
#include "sys_fake.h"

void test_sys_alias(void);

/* What busybox ip prints (iproute2's form, label last). */
static const char IP_OUT[] =
    "1: lo: <LOOPBACK,UP,LOWER_UP> mtu 65536 qdisc noqueue qlen 1000\n"
    "    inet 127.0.0.1/8 scope host lo\n"
    "2: eth0: <BROADCAST,MULTICAST,UP,LOWER_UP> mtu 1500 qdisc pfifo_fast qlen 1000\n"
    "    link/ether 00:12:31:a5:7c:02 brd ff:ff:ff:ff:ff:ff\n"
    "    inet 192.168.0.20/24 brd 192.168.0.255 scope global eth0\n"
    "       valid_lft forever preferred_lft forever\n"
    "    inet 192.168.0.250/24 brd 192.168.0.255 scope global secondary eth0:vg\n"
    "    inet 10.1.1.5/16 scope global eth0:7\n"
    "3: eth0.5@eth0: <BROADCAST,MULTICAST,UP,LOWER_UP> mtu 1500 qdisc noqueue\n"
    "    inet 172.20.0.2/24 brd 172.20.0.255 scope global eth0.5\n";

void test_sys_alias(void)
{
    fake_init();
    fake_answer("ip", 0, IP_OUT);
    net_addr_t a[NET_ADDRS_MAX];
    int n = net_addrs(NULL, a, NET_ADDRS_MAX);
    CHECK(n == 5, "ip's output: 5 addresses (%d)", n);
    CHECK(n == 5 && !strcmp(a[0].ifname, "lo") && !strcmp(a[1].addr, "192.168.0.20") && a[1].prefix == 24 &&
          !a[1].secondary && !a[1].ours && !strcmp(a[1].label, "eth0"), "the interface's own");
    CHECK(n == 5 && a[2].secondary && a[2].ours && !strcmp(a[2].label, "eth0:vg"), "vigild's: labelled eth0:vg");
    CHECK(n == 5 && !a[3].ours && !strcmp(a[3].label, "eth0:7") && a[3].prefix == 16, "a script's alias: not ours");
    CHECK(n == 5 && !strcmp(a[4].ifname, "eth0.5") && !strcmp(a[4].addr, "172.20.0.2"), "a VLAN: its name, not @eth0");
    CHECK(fake_ran("ip -4 addr show"), "ip -4 addr show");
    fake_answer("ip", 1, "ip: can't find device 'eth9'");
    CHECK(net_addrs("eth9", a, NET_ADDRS_MAX) < 0 && fake_ran("ip -4 addr show dev eth9"), "ip failed: -1");

    /* coverage and private ranges */
    CHECK(net_private(0x0a000001u) && net_private(0xac100001u) && net_private(0xac1fffffu) &&
          !net_private(0xac200001u) && net_private(0xc0a80101u) && !net_private(0x08080808u),
          "10/8, 172.16/12, 192.168/16");
    fake_answer("ip", 0, IP_OUT);
    n = net_addrs(NULL, a, NET_ADDRS_MAX);
    CHECK(net_covers(a, n, 0xc0a8000au) == 1, "192.168.0.10: eth0's subnet");
    CHECK(net_covers(a, n, 0x0a01fe01u) == 3, "10.1.254.1: in 10.1/16");
    CHECK(net_covers(a, n, 0xc0a8010au) < 0, "192.168.1.10: no address there");

    /* applying on a stateful ip */
    fake_init();
    fake_net_on();
    fake_mkdir("/sys/class/net/eth0");
    fake_file("/proc/sys/net/ipv4/conf/eth0/promote_secondaries", "0\n");
    fake_net_addr("eth0", "192.168.0.20/24", NULL);
    fake_net_addr("eth0", "10.1.1.5/16", "eth0:7");
    const char *want[] = { "192.168.1.250/24", "172.16.5.250/24" };
    net_sync_t r;
    CHECK(net_alias_sync("eth0", want, 2, &r) == 0 && r.added == 2 && !r.removed && !r.failed,
          "two added (%d, %d, %s)", r.added, r.removed, r.err);
    CHECK(fake_ran("ip addr add 192.168.1.250/24 brd + dev eth0 label eth0:vg") &&
          fake_net_has("eth0", "192.168.1.250/24") == 2 && fake_net_has("eth0", "172.16.5.250/24") == 2,
          "ip addr add ... label eth0:vg: %s", fake_log);
    fake_clear_log();
    CHECK(net_alias_sync("eth0", want, 2, &r) == 0 && !r.added && !r.removed && !fake_ran("ip addr add"),
          "a reapply: nothing to do");
    CHECK(fake_net_count("eth0") == 4, "no address twice: %d", fake_net_count("eth0"));

    /* the interface loses them (ifdown, a DHCP deconfig): they come back */
    fake_net_flush("eth0");
    fake_net_addr("eth0", "192.168.0.21/24", NULL);     /* a new lease */
    CHECK(net_alias_sync("eth0", want, 2, &r) == 0 && r.added == 2 && fake_net_has("eth0", "192.168.1.250/24") &&
          fake_net_has("eth0", "192.168.0.21/24") == 1, "lost, added again; the lease left alone");

    /* one removed: only it goes, the script's and the interface's stay */
    fake_net_addr("eth0", "10.1.1.5/16", "eth0:7");
    fake_clear_log();
    CHECK(net_alias_sync("eth0", want, 1, &r) == 0 && r.removed == 1 && !r.added &&
          fake_ran("ip addr del 172.16.5.250/24 dev eth0") && !fake_net_has("eth0", "172.16.5.250/24") &&
          fake_net_has("eth0", "10.1.1.5/16") && fake_net_has("eth0", "192.168.0.21/24"),
          "removed with ip addr del: %s", fake_log);
    char *ps = fake_read("/proc/sys/net/ipv4/conf/eth0/promote_secondaries");
    CHECK(ps && ps[0] == '1', "secondaries promoted before a removal");
    free(ps);
    CHECK(net_alias_sync("eth0", NULL, 0, &r) == 0 && r.removed == 1 && fake_net_count("eth0") == 2,
          "none wanted: vigild's gone, the others there");
    /* an address the interface has by other means counts as there */
    const char *own[] = { "192.168.0.21/24" };
    fake_clear_log();
    CHECK(net_alias_sync("eth0", own, 1, &r) == 0 && !r.added && !fake_ran("ip addr add"),
          "the interface's own address: not added again");
    /* the same address with another prefix: replaced */
    const char *w16[] = { "192.168.1.250/16" }, *w24[] = { "192.168.1.250/24" };
    net_alias_sync("eth0", w24, 1, &r);
    CHECK(net_alias_sync("eth0", w16, 1, &r) == 0 && r.added == 1 && r.removed == 1 &&
          fake_net_has("eth0", "192.168.1.250/16") && !fake_net_has("eth0", "192.168.1.250/24"), "prefix changed");
    char err[160];
    CHECK(net_alias_add("eth0", "192.168.1.250/16", err, sizeof err) == 0, "add: already there is fine");
    CHECK(net_alias_del("eth0", "192.168.9.9/24", err, sizeof err) == 0, "del: not there is fine");
    CHECK(net_alias_add("eth0 up", "192.168.1.250/24", err, sizeof err) < 0 &&
          net_alias_add("eth0", "192.168.1.0/24", err, sizeof err) < 0, "a bad name or address: refused, no ip run");

    /* VNIC: the /24 around the camera, from .250 down, asked by ARP */
    fake_clear_log();
    char cidr[24];
    uint32_t avoid[] = { 0xc0a801f9u };    /* 192.168.1.249: another camera */
    fake_net_taken("192.168.1.250");
    fake_net_taken("192.168.1.248");
    CHECK(vnic_pick("eth0", 0xc0a8010au, avoid, 1, cidr, sizeof cidr, err, sizeof err) == 0 &&
          !strcmp(cidr, "192.168.1.247/24"), "taken .250, a camera's .249, taken .248: .247 (%s %s)", cidr, err);
    CHECK(fake_ran("arping -D -q -c 2 -w 2 -I eth0 192.168.1.250") && !fake_ran("192.168.1.249") &&
          fake_ran("-I eth0 192.168.1.248") && fake_ran("-I eth0 192.168.1.247") && !fake_ran("192.168.1.246"),
          "asked: .250, .248, .247: %s", fake_log);
    fake_clear_log();
    CHECK(vnic_pick("eth0", 0xc0a801fau, NULL, 0, cidr, sizeof cidr, err, sizeof err) == 0 &&
          !strcmp(cidr, "192.168.1.249/24") && !fake_ran("192.168.1.250"),
          "the camera at .250: its own address not even asked, .249 (%s)", cidr);
    for (int h = 250; h > 240; --h) {
        char t[16];
        snprintf(t, sizeof t, "10.0.7.%d", h);
        fake_net_taken(t);
    }
    CHECK(vnic_pick("eth0", 0x0a000705u, NULL, 0, cidr, sizeof cidr, err, sizeof err) < 0 &&
          strstr(err, "no free address in 10.0.7.0/24"), "all asked answer: %s", err);
    fake_have("arping", 0);
    CHECK(vnic_pick("eth0", 0xac100a0au, NULL, 0, cidr, sizeof cidr, err, sizeof err) < 0 && strstr(err, "arping"),
          "no arping: nothing taken unasked (%s)", err);
    fake_done();
}
