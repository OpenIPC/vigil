/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_sys_alias.c — aliases on a fake system (sys_alias.h): ip's output
 * read, aliases added, kept across a reapply and after the interface lost
 * them, removed only when they are vigild's; VNIC's subnet and its probe
 * of free addresses. */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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
    CHECK(!sys_fake_files_only(), "the fake's commands: aliases may be applied");
    sys_set_ops(NULL);
    CHECK(sys_fake_files_only(), "a test root with the host's commands: the host's interfaces left alone");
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
    CHECK(net_private(0x64400001u) && net_private(0x647fffffu) && !net_private(0x643fffffu) && !net_private(0x64800000u) &&
          !net_private(0x0b000001u) && !net_private(0x09ffffffu) && !net_private(0xc0a70101u) && !net_private(0xc0a90101u) &&
          !net_private(0xac0fffffu) && !net_private(0xa9fe0101u) && !net_private(0xcb007101u), "100.64/10; nothing public");
    /* routes: a tunnel's and a router's count, the default one and eth0's own subnets do not */
    fake_file("/proc/net/route", "Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT\n"
                                 "eth0\t00000000\t0102000A\t0003\t0\t0\t0\t00000000\t0\t0\t0\n"
                                 "eth0\t0002000A\t00000000\t0001\t0\t0\t0\t00FFFFFF\t0\t0\t0\n"
                                 "tun0\t00004064\t00000000\t0001\t0\t0\t0\t0000C0FF\t0\t0\t0\n"
                                 "eth0\t0009A8C0\t0102000A\t0003\t0\t0\t0\t00FFFFFF\t0\t0\t0\n"
                                 "eth0\t0008A8C0\t00000000\t0201\t0\t0\t0\t00FFFFFF\t0\t0\t0\n");
    CHECK(net_routed("eth0", 0x64410203u) && net_routed("eth0", 0xc0a8090au), "a tunnel's route, a router's");
    CHECK(!net_routed("eth0", 0xc0a8010au) && !net_routed("eth0", 0x0a000205u) && !net_routed("eth0", 0xc0a80805u),
          "the default route, eth0's own subnet, an unreachable one: no");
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

/* ---- through the management layer: kept, refused, VNIC ------------------------------- */

#include "config.h"
#include "mgmt.h"

void test_sys_vnic(void);

static int g_w_if;
static const char *g_w_cidr;
static int has_it(void) { return fake_net_has("eth0", g_w_cidr) == g_w_if; }

/* fake_net_has(eth0, cidr) == want within `secs`. */
static int wait_net(const char *cidr, int want, int secs)
{
    g_w_cidr = cidr;
    g_w_if = want;
    for (int i = 0; i < secs * 20; ++i) {
        if (has_it()) return 1;
        usleep(50 * 1000);
    }
    return 0;
}

/* ip_aliases holds `cidr` (auto as `is_auto`), or not (`there` 0). */
static int wait_cfg(const char *cidr, int there, int is_auto, int secs)
{
    for (int i = 0; i < secs * 20; ++i) {
        mgmt_alias_t a[IP_ALIASES_MAX];
        int n = mgmt_aliases(NULL, a, IP_ALIASES_MAX), found = 0;
        for (int k = 0; k < n; ++k) found |= !strcmp(a[k].address, cidr) && a[k].is_auto == is_auto;
        if (found == there) return 1;
        usleep(50 * 1000);
    }
    return 0;
}

static int put(const char *section, const char *json)
{
    schema_errors_t e = { 0 };
    config_rc_t rc = config_put_json(section, json, strlen(json), &e);
    if (rc != CONFIG_OK) fprintf(stderr, "put %s: %s %s\n", section, e.n ? e.e[0].path : "", e.n ? e.e[0].msg : "");
    return rc == CONFIG_OK;
}

void test_sys_vnic(void)
{
    fake_init();
    fake_net_on();
    fake_mkdir("/tmp");
    fake_mkdir("/sys/class/net/eth0");
    fake_file("/etc/network/interfaces.d/eth0", "iface eth0 inet dhcp\n");
    fake_net_addr("eth0", "10.0.2.15/24", NULL);        /* the DHCP lease */
    fake_ifaddr("eth0", "10.0.2.15", "255.255.255.0");
    fake_file("/etc/vigil.yaml", "ip_aliases:\n  - interface: eth0\n    address: 172.16.9.250/24\n");
    char cfgpath[300];
    snprintf(cfgpath, sizeof cfgpath, "%s/etc/vigil.yaml", fake_root);
    CHECK(config_init(cfgpath) == 0, "config loaded");
    mgmt_alias_timing(1, 0);
    CHECK(mgmt_start() == 0, "start");

    CHECK(wait_net("172.16.9.250/24", 2, 4), "the alias in the file: applied at start, labelled");
    net_addr_t ad[8];
    int na = 0;
    for (int i = 0; i < 40 && na < 2; ++i, usleep(50 * 1000)) na = mgmt_net_addrs("eth0", ad, 8);
    CHECK(na == 2 && !strcmp(ad[0].addr, "10.0.2.15") && !ad[0].ours && ad[1].ours && !ad[1].is_auto,
          "the addresses in force, the alias marked (%d)", na);

    /* lost with the lease (udhcpc's deconfig), a new lease: back by itself */
    fake_net_flush("eth0");
    fake_net_addr("eth0", "10.0.2.16/24", NULL);
    CHECK(wait_net("172.16.9.250/24", 2, 4), "lost: back within the next look");
    CHECK(fake_net_count("eth0") == 2, "nothing twice");

    /* refused: the interface's own address, a duplicate, a bad form */
    mgmt_alias_t l[4] = { { "eth0", "172.16.9.250/24" }, { "eth0", "10.0.2.16/24" } };
    char field[32], err[160];
    CHECK(mgmt_aliases_set(0, l, 2, field, sizeof field, err, sizeof err) == MGMT_EINVAL &&
          !strcmp(field, "aliases[1]") && strstr(err, "10.0.2.16 is eth0's own address"), "own address: %s: %s",
          field, err);
    snprintf(l[1].address, sizeof l[1].address, "172.16.9.250/16");
    CHECK(mgmt_aliases_set(0, l, 2, field, sizeof field, err, sizeof err) == MGMT_EINVAL &&
          strstr(err, "listed already"), "the same address twice: %s", err);
    CHECK(mgmt_alias_check("eth0", "172.16.9.250/24", l, 1, err, sizeof err) == MGMT_EINVAL &&
          strstr(err, "listed already"), "Add's check: a duplicate (%s)", err);
    CHECK(mgmt_alias_check("eth0", "10.0.2.16/24", NULL, 0, err, sizeof err) == MGMT_EINVAL &&
          strstr(err, "own address"), "Add's check: the lease's address (%s)", err);
    CHECK(mgmt_alias_check("eth0", "10.0.3.250", NULL, 0, err, sizeof err) == MGMT_EINVAL && strstr(err, "prefix"),
          "Add's check: no prefix (%s)", err);
    CHECK(mgmt_alias_check("eth0", "10.0.3.250/24", l, 1, err, sizeof err) == MGMT_OK, "Add's check: a free one");

    /* one more, then the first removed: on the interface as in the list */
    snprintf(l[1].address, sizeof l[1].address, "10.0.3.250/24");
    CHECK(mgmt_aliases_set(0, l, 2, field, sizeof field, err, sizeof err) == MGMT_OK, "two saved: %s", err);
    CHECK(wait_net("10.0.3.250/24", 2, 4), "the second applied");
    CHECK(mgmt_aliases_set(0, l + 1, 1, field, sizeof field, err, sizeof err) == MGMT_OK, "the first removed");
    CHECK(wait_net("172.16.9.250/24", 0, 4) && fake_net_has("eth0", "10.0.3.250/24") &&
          fake_net_has("eth0", "10.0.2.16/24"), "removed from the interface; the other and the lease stay");
    mgmt_alias_t got[4];
    CHECK(mgmt_aliases(NULL, got, 4) == 1 && got[0].applied && !got[0].is_auto, "listed: applied");

    /* VNIC off: a camera on another subnet changes nothing */
    CHECK(put("cameras", "[{\"url\":\"rtsp://192.168.1.10/stream\"}]"), "XM camera added");
    usleep(1300 * 1000);
    CHECK(fake_net_count("eth0") == 2 && wait_cfg("192.168.1.250/24", 0, 1, 1), "without VNIC: no alias");

    /* VNIC on: an address in the camera's /24, the first free from .250 */
    fake_net_taken("192.168.1.250");
    CHECK(mgmt_aliases_set(1, l + 1, 1, field, sizeof field, err, sizeof err) == MGMT_OK, "VNIC on: %s", err);
    CHECK(wait_cfg("192.168.1.249/24", 1, 1, 4) && wait_net("192.168.1.249/24", 2, 4),
          "VNIC: 192.168.1.249/24 (.250 answers ARP), in ip_aliases as auto, on eth0");
    CHECK(fake_ran("arping -D -q -c 2 -w 2 -I eth0 192.168.1.250") &&
          fake_ran("arping -D -q -c 2 -w 2 -I eth0 192.168.1.249"), "asked by ARP first");
    int marked = 0;
    for (int i = 0; i < 40 && !marked; ++i, usleep(50 * 1000)) {
        na = mgmt_net_addrs("eth0", ad, 8);
        for (int k = 0; k < na; ++k) marked |= ad[k].is_auto && ad[k].ours && !strcmp(ad[k].addr, "192.168.1.249");
    }
    CHECK(na == 3 && marked, "in force, marked auto");
    char *yaml = fake_read("/etc/vigil.yaml");
    CHECK(yaml && strstr(yaml, "address: \"192.168.1.249/24\"") && strstr(yaml, "auto: true"), "in the file");
    free(yaml);

    /* more cameras: the same subnet, the lease's, a public one, a name: nothing more */
    fake_clear_log();
    CHECK(put("cameras", "[{\"url\":\"rtsp://192.168.1.10/stream\"},{\"url\":\"netip://192.168.1.11:34567/\"},"
                         "{\"url\":\"rtsp://10.0.2.77/x\"},{\"url\":\"rtsp://8.8.8.8/x\"},"
                         "{\"url\":\"rtsp://cam.example.org/x\"}]"), "four more cameras");
    usleep(1300 * 1000);
    CHECK(!fake_ran("arping -D -q -c 2 -w 2 -I eth0 10.") && !fake_ran("arping -D -q -c 2 -w 2 -I eth0 8.") &&
          fake_net_count("eth0") == 3, "one alias for the subnet, none for the others: %s", fake_log);
    /* the user's alias kept by a save with VNIC on; Save does not drop VNIC's */
    CHECK(mgmt_aliases_set(1, l + 1, 1, field, sizeof field, err, sizeof err) == MGMT_OK &&
          wait_cfg("192.168.1.249/24", 1, 1, 1), "a page's save keeps VNIC's alias");
    CHECK(mgmt_alias_check("eth0", "192.168.1.249/24", got, mgmt_aliases(NULL, got, 4), err, sizeof err) ==
          MGMT_EINVAL && strstr(err, "VNIC"), "Add's check: VNIC's address is listed (%s)", err);

    /* the last camera of the subnet goes: so does the alias */
    CHECK(put("cameras", "[{\"url\":\"netip://192.168.1.11:34567/\"}]"), "192.168.1.10 removed");
    usleep(1300 * 1000);
    CHECK(wait_cfg("192.168.1.249/24", 1, 1, 1) && fake_net_has("eth0", "192.168.1.249/24"),
          "192.168.1.11 still there: kept");
    CHECK(put("cameras", "[{\"url\":\"rtsp://10.0.2.77/x\"}]"), "the subnet's last camera removed");
    CHECK(wait_cfg("192.168.1.249/24", 0, 1, 4) && wait_net("192.168.1.249/24", 0, 4),
          "removed from ip_aliases and from eth0");
    CHECK(fake_net_has("eth0", "10.0.3.250/24") == 2, "the user's alias stays");

    /* one a tunnel reaches already is left on it; without the tunnel, an alias */
    fake_file("/proc/net/route", "Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT\n"
                                 "tun0\t00504064\t00000000\t0001\t0\t0\t0\t00FFFFFF\t0\t0\t0\n");
    CHECK(put("cameras", "[{\"url\":\"rtsp://100.64.80.10/x\"}]"), "a camera in 100.64/10");
    usleep(1300 * 1000);
    CHECK(wait_cfg("100.64.80.250/24", 0, 1, 1), "reached through a tunnel: no alias");
    fake_file("/proc/net/route", "Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT\n");
    CHECK(put("cameras", "[{\"url\":\"rtsp://100.64.80.11/x\"}]"), "the tunnel gone");
    CHECK(wait_cfg("100.64.80.250/24", 1, 1, 4) && wait_net("100.64.80.250/24", 2, 4), "100.64/10: its alias");

    /* a disabled camera needs none; VNIC off takes its aliases along */
    CHECK(put("cameras", "[{\"url\":\"rtsp://192.168.5.10/x\",\"enabled\":false}]"), "a disabled camera");
    usleep(1300 * 1000);
    CHECK(wait_cfg("192.168.5.250/24", 0, 1, 1), "disabled: no alias");
    CHECK(put("cameras", "[{\"url\":\"rtsp://192.168.5.10/x\"}]"), "enabled");
    CHECK(wait_cfg("192.168.5.250/24", 1, 1, 4) && wait_net("192.168.5.250/24", 2, 4), "enabled: its alias");
    CHECK(mgmt_aliases_set(0, l + 1, 1, field, sizeof field, err, sizeof err) == MGMT_OK, "VNIC off");
    CHECK(wait_cfg("192.168.5.250/24", 0, 1, 2) && wait_net("192.168.5.250/24", 0, 4), "VNIC off: its alias gone");

    /* no free address: none taken, said so */
    for (int h = 250; h > 240; --h) {
        char t[16];
        snprintf(t, sizeof t, "192.168.7.%d", h);
        fake_net_taken(t);
    }
    CHECK(put("cameras", "[{\"url\":\"rtsp://192.168.7.10/x\"}]") &&
          mgmt_aliases_set(1, l + 1, 1, field, sizeof field, err, sizeof err) == MGMT_OK, "a crowded subnet");
    usleep(1300 * 1000);
    mgmt_alias_t now[4];
    CHECK(mgmt_aliases(NULL, now, 4) == 1, "nothing taken where everything answers");

    mgmt_stop();
    mgmt_alias_timing(10, 30);
    fake_done();
}
