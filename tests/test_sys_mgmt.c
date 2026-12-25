/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_sys_mgmt.c — the management layer's jobs and timers on a fake
 * system: a network change confirmed and one rolled back, NTP, mail and
 * the alarm center from events, the alarm rules' mail and posts and the
 * system's alarms (the cable, an address conflict), a refused format
 * (mgmt.h); the network shares mounted, changed, removed and tested. */
#define _DEFAULT_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "alarm.h"
#include "config.h"
#include "events.h"
#include "logs.h"
#include "mgmt.h"
#include "sys.h"
#include "sys_fake.h"
#include "sys_gpio.h"

void test_sys_mgmt(void);
void test_sys_nas_mounts(void);
void test_sys_nas_lost(void);

#define FW_ETH0 "iface eth0 inet dhcp\n    hwaddress ether $(get_mac eth0)\n"

/* The job's end state, waiting up to `secs`. */
static mgmt_job_state_t wait_job(int id, int secs, mgmt_job_t *j)
{
    for (int i = 0; i < secs * 20; ++i) {
        if (mgmt_job(id, j) == 0 && j->state >= JOB_DONE) return j->state;
        usleep(50 * 1000);
    }
    return mgmt_job(id, j) == 0 ? j->state : JOB_FAILED;
}

static int wait_for(const char *substr, int secs)
{
    for (int i = 0; i < secs * 20; ++i) {
        if (fake_ran(substr)) return 1;
        usleep(50 * 1000);
    }
    return 0;
}

/* Alarm `src` listed and on (`on`) or not listed, within 4 s; with
 * `detail` when given. */
static int wait_alarm(int src, int on, const char *detail)
{
    for (int i = 0; i < 80; ++i) {
        alarm_process(time(NULL));
        alarm_entry_t al[8];
        int n = alarm_list(al, 8), found = 0;
        for (int k = 0; k < n; ++k)
            if (al[k].src == src && al[k].active && (!detail || !strcmp(al[k].detail, detail))) found = 1;
        if (found == on) return 1;
        usleep(50 * 1000);
    }
    return 0;
}

void test_sys_mgmt(void)
{
    fake_init();
    fake_mkdir("/tmp");
    fake_file("/etc/network/interfaces.d/eth0", FW_ETH0);
    fake_file("/etc/ntp.conf", "server 0.pool.ntp.org iburst\n");
    fake_file("/etc/init.d/S49ntpd", "#!/bin/sh\n");
    char cfgpath[300];
    snprintf(cfgpath, sizeof cfgpath, "%s/etc/vigil.yaml", fake_root);
    fake_file("/etc/vigil.yaml", "smtp:\n  enabled: true\n  server: mail.example.org\n  from: nvr@example.org\n"
                                 "  to: me@example.org\nalarm:\n  enabled: true\n  host: 10.0.0.5\n  port: 8000\n"
                                 "  path: /events\n  interval: 0\n");
    CHECK(config_init(cfgpath) == 0, "config loaded");
    mgmt_set_confirm_secs(2);
    CHECK(mgmt_start() == 0, "start");

    char field[32], err[256];
    mgmt_job_t j;
    net_cfg_t bad = { .ifname = "eth0", .dhcp = 0, .address = "10.0.2.15", .netmask = "255.0.255.0" };
    CHECK(mgmt_net_apply(&bad, 1, field, sizeof field, err, sizeof err) == MGMT_EINVAL && !strcmp(field, "netmask"),
          "invalid: refused before any job (%s: %s)", field, err);

    /* Static, confirmed in time: it stays. */
    net_cfg_t st = { .ifname = "eth0", .dhcp = 0, .address = "10.0.2.15", .netmask = "255.255.255.0",
                     .gateway = "10.0.2.2", .dns1 = "10.0.2.3" };
    int id = mgmt_net_apply(&st, 1, field, sizeof field, err, sizeof err);
    CHECK(id > 0 && wait_job(id, 5, &j) == JOB_DONE, "static applied: %s", j.msg);
    char ifn[16];
    int left = 0;
    CHECK(mgmt_net_pending(ifn, sizeof ifn, &left) && !strcmp(ifn, "eth0") && left <= 2, "waits for a confirmation");
    CHECK(mgmt_net_confirm() == 0 && !mgmt_net_pending(NULL, 0, NULL), "confirmed");
    CHECK(mgmt_net_confirm() < 0, "nothing more to confirm");
    sleep(3);
    char *t = fake_read("/etc/network/interfaces.d/eth0");
    CHECK(t && strstr(t, "inet static") && strstr(t, "address 10.0.2.15"), "confirmed: kept");
    free(t);

    /* Back to DHCP, not confirmed: the static settings come back. */
    net_cfg_t dh = { .ifname = "eth0", .dhcp = 1 };
    fake_clear_log();
    id = mgmt_net_apply(&dh, 1, field, sizeof field, err, sizeof err);
    CHECK(id > 0 && wait_job(id, 5, &j) == JOB_DONE, "DHCP applied");
    t = fake_read("/etc/network/interfaces.d/eth0");
    CHECK(t && strstr(t, "inet dhcp"), "DHCP written");
    free(t);
    for (int i = 0; i < 100 && mgmt_net_pending(NULL, 0, NULL); ++i) usleep(100 * 1000);
    usleep(300 * 1000);
    t = fake_read("/etc/network/interfaces.d/eth0");
    CHECK(t && strstr(t, "inet static") && strstr(t, "address 10.0.2.15"), "not confirmed: rolled back:\n%s", t);
    free(t);
    const char *second = strstr(fake_log, "ifup eth0");
    CHECK(second && strstr(second + 1, "ifup eth0"), "restarted twice: %s", fake_log);

    /* Reached at the new address: by who is logged in, or with the link's
     * token; at another address, or with another token, it still waits. */
    fake_ifaddr("eth0", "10.0.2.77", "255.255.255.0");
    char tok[33] = "";
    for (int by = 0; by < 2; ++by) {
        id = mgmt_net_apply(&dh, 1, field, sizeof field, err, sizeof err);
        mgmt_net_token(tok, sizeof tok);
        CHECK(id > 0 && wait_job(id, 5, &j) == JOB_DONE && strlen(tok) == 32, "DHCP applied, its token");
        CHECK(!mgmt_net_reached("10.0.2.15", NULL) && !mgmt_net_reached("127.0.0.1", tok) &&
                  !mgmt_net_reached("10.0.2.77", "0123456789abcdef0123456789abcdef") && mgmt_net_pending(NULL, 0, NULL),
              "elsewhere, or another's token: it waits");
        CHECK(mgmt_net_reached(by ? "10.0.2.77" : "::ffff:10.0.2.77", by ? tok : NULL) && !mgmt_net_pending(NULL, 0, NULL),
              "reached: kept (%d)", by);
        CHECK(!mgmt_net_reached("10.0.2.77", tok), "nothing waits any more");
    }
    /* Not waited for: kept whatever happens. */
    id = mgmt_net_apply(&st, 0, field, sizeof field, err, sizeof err);
    CHECK(id > 0 && wait_job(id, 5, &j) == JOB_DONE && !mgmt_net_pending(NULL, 0, NULL), "forced: nothing waits");

    /* A VLAN: refused without the kernel's, in eth0's subnet; made, removed. */
    net_cfg_t vl = { .ifname = "eth0.20", .address = "10.0.2.9", .netmask = "255.255.255.0" };
    CHECK(mgmt_net_apply(&vl, 0, field, sizeof field, err, sizeof err) == MGMT_EINVAL && strstr(err, "no VLANs"), "no VLANs: %s", err);
    fake_mkdir("/proc/net/vlan");
    CHECK(mgmt_net_apply(&vl, 0, field, sizeof field, err, sizeof err) == MGMT_EINVAL && !strcmp(field, "address"),
          "eth0's subnet: %s", err);
    snprintf(vl.address, sizeof vl.address, "10.0.20.9");
    fake_clear_log();
    id = mgmt_net_apply(&vl, 1, field, sizeof field, err, sizeof err);
    CHECK(id > 0 && wait_job(id, 5, &j) == JOB_DONE && fake_ran("ifup eth0.20") && !mgmt_net_pending(NULL, 0, NULL),
          "VLAN 20, nothing waits: %s", j.msg);
    id = mgmt_net_apply(&st, 0, field, sizeof field, err, sizeof err);
    CHECK(id > 0 && wait_job(id, 5, &j) == JOB_DONE, "eth0 changed: %s", j.msg);
    /* In that order; other workers' commands may come between. */
    const char *up = strstr(fake_log, "ifup eth0\n"), *dn = up ? strstr(up, "ifdown -f eth0.20\n") : NULL;
    CHECK(dn && strstr(dn, "ifup eth0.20\n"), "eth0 restarted, then its VLAN: %s", fake_log);
    CHECK(mgmt_net_remove("eth0.21", err, sizeof err) == MGMT_EINVAL && mgmt_net_remove("eth0", err, sizeof err) == MGMT_EINVAL,
          "no VLAN 21, eth0 stays");
    net_cfg_t e3 = { .ifname = "eth3", .dhcp = 1 };
    CHECK(mgmt_net_apply(&e3, 0, field, sizeof field, err, sizeof err) == MGMT_EINVAL && !strcmp(field, "interface"), "no port eth3: %s", err);
    id = mgmt_net_remove("eth0.20", err, sizeof err);
    CHECK(id > 0 && wait_job(id, 5, &j) == JOB_DONE && !fake_exists("/etc/network/interfaces.d/eth0.20"), "removed");
    net_cfg_t gb = { .ifname = "eth0", .dhcp = 1, .speed = 1000 };
    CHECK(mgmt_net_apply(&gb, 0, field, sizeof field, err, sizeof err) == MGMT_EINVAL && !strcmp(field, "speed"), "no gigabit: %s", err);

    /* ifup fails: the old file is back at once, the job says so. */
    fake_answer("ifup", 1, "ip: RTNETLINK answers: File exists");
    id = mgmt_net_apply(&dh, 1, field, sizeof field, err, sizeof err);
    CHECK(wait_job(id, 5, &j) == JOB_FAILED && strstr(j.msg, "previous settings are back") &&
          !mgmt_net_pending(NULL, 0, NULL), "ifup failure: %s", j.msg);
    t = fake_read("/etc/network/interfaces.d/eth0");
    CHECK(t && strstr(t, "inet static"), "ifup failure: file restored");
    free(t);
    fake_answer("ifup", 0, "");

    /* NTP: servers into ntp.conf and time.* into vigil.yaml; sync now. */
    char srv[4][64] = { "10.0.2.2" };
    CHECK(mgmt_ntp_set(1, srv, 1, 30, err, sizeof err) == MGMT_OK, "ntp settings: %s", err);
    vigil_config_t *c = malloc(sizeof *c);
    config_get(c);
    CHECK(c->time.ntp == 1 && c->time.ntp_interval == 30, "time section saved");
    t = fake_read("/etc/ntp.conf");
    CHECK(t && !strcmp(t, "server 10.0.2.2 iburst\n"), "ntp.conf");
    free(t);
    CHECK(wait_for("/etc/init.d/S49ntpd restart", 5), "ntpd restarted for the new servers");
    id = mgmt_ntp_sync();
    CHECK(wait_job(id, 5, &j) == JOB_DONE && fake_ran("ntpd -n -q -p 10.0.2.2"), "sync now: %s", j.msg);
    mgmt_ntp_status_t ns;
    mgmt_ntp_status(&ns);
    CHECK(ns.last_ok && ns.last_try == ns.last_ok, "last sync recorded");
    /* Many within a second: how one ended is still known ten jobs later. */
    int ids[40], lost = 0;
    for (int i = 0; i < 40; ++i) {
        ids[i] = mgmt_ntp_sync();
        for (int k = 0; k < 5000 && (mgmt_job(ids[i], &j) < 0 || j.state < JOB_DONE); ++k) usleep(1000);
        lost += mgmt_job(ids[i >= 10 ? i - 10 : 0], &j) < 0;
    }
    CHECK(!lost, "%d jobs forgotten before older ones", lost);
    CHECK(mgmt_ntp_set(0, srv, 1, 5, err, sizeof err) == MGMT_EINVAL, "interval 5 min refused: %s", err);
    /* Off is applied by the once-a-second tick through the slow queue,
     * behind whatever job is still running there: a loaded CI machine
     * needs more than a few seconds. */
    CHECK(mgmt_ntp_set(0, srv, 1, 60, err, sizeof err) == MGMT_OK && wait_for("/etc/init.d/S49ntpd stop", 20),
          "NTP off stops ntpd");

    /* A test mail through curl; trouble events become a mail and alarm posts. */
    fake_clear_log();
    id = mgmt_smtp_test();
    CHECK(wait_job(id, 5, &j) == JOB_DONE && strstr(fake_stdin, "smtp://mail.example.org:587"), "test mail: %s",
          j.msg);
    mgmt_services_t sv;
    mgmt_services(&sv);
    CHECK(sv.smtp.ok && sv.smtp.last, "smtp status");
    fake_clear_log();
    events_push(3, "REC disk full");
    CHECK(wait_for("curl -K -\ncurl -K -", 5), "event: alarm post and mail: %s", fake_log);
    mgmt_services(&sv);
    CHECK(sv.alarm.last && sv.alarm.ok, "alarm status");

    /* The alarm rules' actions: a mail to their own addresses, a post. */
    fake_clear_log();
    id = mgmt_alarm_mail("guard@example.org, boss@example.org", "CAM2: Motion", "Alarms on this recorder:\n\nx\n", NULL, 0);
    CHECK(wait_job(id, 5, &j) == JOB_DONE && strstr(fake_stdin, "mail-rcpt = \"guard@example.org\"") &&
              strstr(fake_stdin, "mail-rcpt = \"boss@example.org\"") && !strstr(fake_stdin, "me@example.org"),
          "an alarm mail to alarm_actions.mail_to: %s", fake_stdin);
    id = mgmt_alarm_mail("", "Disk full", "x\n", NULL, 0);
    CHECK(wait_job(id, 5, &j) == JOB_DONE && strstr(fake_stdin, "mail-rcpt = \"me@example.org\""),
          "... or to smtp.to");
    fake_clear_log();
    CHECK(mgmt_alarm_post("{\"type\":\"alarm\",\"state\":\"start\",\"source\":\"motion\"}") == 0 &&
              wait_for("curl -K -", 5) && strstr(fake_stdin, "http://10.0.0.5:8000/events"),
          "an alarm to the alarm center: %s", fake_stdin);
    CHECK(mgmt_alarm_post("not json") < 0, "not JSON: refused");

    /* An address conflict, the cable out: alarms for the rules. */
    alarm_reset();
    fake_file("/sys/class/net/eth0/flags", "0x1003\n");
    fake_file("/sys/class/net/eth0/carrier", "1\n");
    fake_answer("arping", 1, "");
    fake_ifaddr("eth0", "10.0.2.15", "255.255.255.0");
    mgmt_alarm_watch_now();
    CHECK(wait_alarm(ALARM_SRC_IP_CONFLICT, 1, "eth0 10.0.2.15") && fake_ran("arping -D -q -c 2 -w 3 -I eth0 10.0.2.15"),
          "arping -D answered: an address conflict (%s)", fake_log);
    fake_file("/sys/class/net/eth0/carrier", "0\n");
    CHECK(wait_alarm(ALARM_SRC_NET_DOWN, 1, "eth0"), "no carrier: the cable is out");
    fake_file("/sys/class/net/eth0/carrier", "1\n");
    fake_answer("arping", 0, "");
    CHECK(wait_alarm(ALARM_SRC_NET_DOWN, 0, NULL), "the carrier back: over");
    mgmt_alarm_watch_now();
    CHECK(wait_alarm(ALARM_SRC_IP_CONFLICT, 0, NULL), "nobody else answers: over");
    alarm_reset();

    /* The buzzer on a GPIO: exported, made an output, set. */
    fake_file("/sys/class/gpio/export", "");
    fake_file("/sys/class/gpio/gpio34/direction", "in\n");
    fake_file("/sys/class/gpio/gpio34/value", "0\n");
    CHECK(sys_gpio_set(34, 1, err, sizeof err) == 0, "GPIO 34 set: %s", err);
    t = fake_read("/sys/class/gpio/gpio34/direction");
    char *v = fake_read("/sys/class/gpio/gpio34/value");
    CHECK(t && v && !strcmp(t, "out") && !strcmp(v, "1"), "an output, high (%s, %s)", t, v);
    free(t);
    free(v);
    CHECK(sys_gpio_set(7, 1, err, sizeof err) < 0, "GPIO 7: the kernel made nothing of the export: %s", err);
    t = fake_read("/sys/class/gpio/export");
    CHECK(t && !strcmp(t, "7"), "it was asked for (%s)", t);
    free(t);

    /* Disks: a format must be confirmed by the name; no such disk. */
    CHECK(mgmt_disk_format("sda", "exfat", "sdb", err, sizeof err) == MGMT_EINVAL &&
              strstr(err, "confirm must be the disk's name"), "format needs the name as its confirm: %s", err);
    CHECK(mgmt_disk_format("sdz", "exfat", "sdz", err, sizeof err) == MGMT_EINVAL, "unknown disk: %s", err);

    /* Host name and time zone go straight through. */
    CHECK(mgmt_hostname_set("nvr-2", err, sizeof err) == MGMT_OK && !strcmp(fake_hostname, "nvr-2"), "hostname");
    CHECK(mgmt_time_set("Europe/Berlin", NULL, 1, 1800000000, err, sizeof err) == MGMT_OK && fake_time == 1800000000,
          "zone and clock: %s", err);
    CHECK(mgmt_time_set("", "nonsense", 0, 0, err, sizeof err) == MGMT_EINVAL, "bad zone refused");

    /* Reboot: asked for, seen by the main loop, then busybox's reboot;
     * the operation log says who asked (the thread's actor, logs.h). */
    oplog_actor("anna", "api", "10.1.2.3");
    CHECK(mgmt_power_pending() == MGMT_POWER_NONE, "nothing asked for");
    CHECK(mgmt_power_request(MGMT_POWER_NONE) == MGMT_EINVAL, "neither reboot nor shutdown");
    CHECK(mgmt_power_request(MGMT_POWER_REBOOT) == MGMT_OK && mgmt_power_pending() == MGMT_POWER_REBOOT,
          "reboot asked for");
    {
        logrec_t r[8];
        logfilter_t f = { .ch = -1, .type = "reboot,hostname_set,time_zone_set,clock_set" };
        int n = logbook_query(logs_ops(), &f, 0, 8, r, NULL);
        CHECK(n == 4 && !strcmp(r[0].type, "reboot") && !strcmp(r[0].who, "anna") && !strcmp(r[0].source, "api") &&
                  !strcmp(r[3].type, "hostname_set") && !strcmp(r[3].detail, "nvr-2") && !strcmp(r[3].source, "system"),
              "the operation log: %d, %s by %s/%s", n, n ? r[0].type : "", n ? r[0].who : "", n ? r[0].source : "");
    }
    oplog_actor("", "system", "");
    /* A shutdown replaces a reboot; a reboot (the scheduled one, the split
     * set at start) never replaces a shutdown. */
    CHECK(mgmt_power_request(MGMT_POWER_OFF) == MGMT_OK && mgmt_power_pending() == MGMT_POWER_OFF,
          "a shutdown after the reboot: shutting down");
    CHECK(mgmt_power_request(MGMT_POWER_REBOOT) == MGMT_EBUSY && mgmt_power_pending() == MGMT_POWER_OFF,
          "a reboot after the shutdown: refused, still shutting down");
    mgmt_power_clear();
    mgmt_power_run(MGMT_POWER_OFF);
    CHECK(fake_ran("poweroff"), "poweroff run");
    mgmt_power_run(MGMT_POWER_REBOOT);
    CHECK(fake_ran("reboot"), "reboot run");

    mgmt_stop();
    free(c);
    /* Not OpenIPC: every setter refuses. */
    sys_set_managed(0);
    CHECK(mgmt_net_apply(&st, 1, field, sizeof field, err, sizeof err) == MGMT_EUNMANAGED &&
          mgmt_hostname_set("x", err, sizeof err) == MGMT_EUNMANAGED &&
          mgmt_power_request(MGMT_POWER_OFF) == MGMT_EUNMANAGED, "unmanaged: refused");
    sys_set_managed(1);
    fake_done();
}

static const mgmt_nas_status_t *nas_st(mgmt_nas_status_t *st, int n, const char *name)
{
    for (int i = 0; i < n; ++i)
        if (!strcmp(st[i].name, name)) return &st[i];
    return NULL;
}

/* The shares: each at /mnt/nas/<name>, an older vigild's share at
 * /mnt/nas itself unmounted first; a changed one mounted again, a
 * removed one unmounted, the others left alone; a test of settings not
 * saved, its "***" the saved share's password. */
void test_sys_nas_mounts(void)
{
    fake_init();
    fake_mkdir("/tmp");
    fake_mkdir("/mnt/nas");
    fake_file("/proc/filesystems", "nodev\tcifs\nnodev\tnfs\nnodev\tnfs4\n");
    fake_file("/proc/mounts", "//10.0.0.5/old /mnt/nas cifs rw 0 0\n");
    char cfgpath[300], line[400];
    snprintf(cfgpath, sizeof cfgpath, "%s/etc/vigil.yaml", fake_root);
    fake_file("/etc/vigil.yaml", "nas:\n  - name: office\n    server: 10.0.0.5\n    share: rec\n    user: nvr\n"
                                 "    password: Office-Pw\n  - name: lab\n    type: nfs\n    server: 10.0.0.6\n"
                                 "    share: /export/nvr\n");
    CHECK(config_init(cfgpath) == 0, "config loaded");
    CHECK(mgmt_start() == 0, "start");
    snprintf(line, sizeof line, "umount %s/mnt/nas 0", fake_root);
    CHECK(wait_for(line, 5), "the older vigild's share at /mnt/nas unmounted");
    CHECK(wait_for("/mnt/nas/office cifs", 5) && wait_for("/mnt/nas/lab nfs 0 addr=10.0.0.6,vers=4.2", 5),
          "each share mounted at /mnt/nas/<name>:\n%s", fake_log);
    fake_file("/proc/mounts", "//10.0.0.5/rec /mnt/nas/office cifs rw 0 0\n10.0.0.6:/export/nvr /mnt/nas/lab nfs4 rw 0 0\n");
    mgmt_nas_status_t st[CONFIG_NAS_MAX];
    int n = 0;
    const mgmt_nas_status_t *o = NULL, *l = NULL;
    for (int i = 0; i < 40 && !(o && l && o->st.ok && l->st.ok); ++i) {
        usleep(100 * 1000);
        n = mgmt_nas_status(st, CONFIG_NAS_MAX);
        o = nas_st(st, n, "office");
        l = nas_st(st, n, "lab");
    }
    CHECK(n == 2 && o && l && o->st.ok && o->mounted && !strcmp(o->proto, "SMB 2.1") && l->st.ok &&
              !strcmp(l->proto, "NFS 4.2") && !strcmp(l->mount, "/mnt/nas/lab"),
          "each with its state: %s (%s), %s (%s)", o ? o->st.result : "", o ? o->proto : "", l ? l->st.result : "",
          l ? l->proto : "");

    /* lab changed: off and on again; office left alone. */
    fake_clear_log();
    schema_errors_t e = { 0 };
    const char *ch = "[{\"name\": \"office\", \"server\": \"10.0.0.5\", \"share\": \"rec\", \"user\": \"nvr\", "
                     "\"password\": \"***\"}, {\"name\": \"lab\", \"type\": \"nfs\", \"nfs_version\": 3, "
                     "\"server\": \"10.0.0.6\", \"share\": \"/export/nvr\"}]";
    CHECK(config_put_json("nas", ch, strlen(ch), &e) == CONFIG_OK, "lab to NFS 3: %s", e.n ? e.e[0].msg : "");
    snprintf(line, sizeof line, "umount %s/mnt/nas/lab 0", fake_root);
    CHECK(wait_for(line, 5) && wait_for("/mnt/nas/lab nfs 0 addr=10.0.0.6,nolock,vers=3", 5),
          "the changed share unmounted and mounted again:\n%s", fake_log);
    usleep(1500 * 1000);
    CHECK(!fake_ran("/mnt/nas/office"), "the other left alone");

    /* office removed: unmounted, its mount point gone; lab left alone. */
    fake_clear_log();
    const char *rm = "[{\"name\": \"lab\", \"type\": \"nfs\", \"nfs_version\": 3, \"server\": \"10.0.0.6\", "
                     "\"share\": \"/export/nvr\"}]";
    CHECK(config_put_json("nas", rm, strlen(rm), &e) == CONFIG_OK, "office removed: %s", e.n ? e.e[0].msg : "");
    snprintf(line, sizeof line, "umount %s/mnt/nas/office 0", fake_root);
    CHECK(wait_for(line, 5), "the removed share unmounted");
    for (int i = 0; i < 20 && fake_exists("/mnt/nas/office"); ++i) usleep(50 * 1000);
    CHECK(!fake_exists("/mnt/nas/office") && !fake_ran("/mnt/nas/lab"), "its mount point gone, lab untouched");
    n = mgmt_nas_status(st, CONFIG_NAS_MAX);
    CHECK(n == 1 && !strcmp(st[0].name, "lab"), "one share left");

    /* Test settings not saved: "***" is the saved share's password. */
    fake_file("/etc/vigil.yaml", "nas:\n  - name: office\n    server: 10.0.0.5\n    share: rec\n    user: nvr\n"
                                 "    password: Office-Pw\n");
    CHECK(config_init(cfgpath) == 0, "office back");
    fake_clear_log();
    config_nas_t t = { .name = "office2", .type = "smb", .server = "10.0.0.7", .share = "bak", .user = "nvr",
                       .password = "***" };
    mgmt_job_t j;
    int id = mgmt_nas_test(&t, "office");
    CHECK(id > 0 && wait_job(id, 5, &j) == JOB_DONE && strstr(j.msg, "written") && !strstr(j.msg, "Office-Pw"),
          "tested: %s", id > 0 ? j.msg : "no job");
    CHECK(fake_ran("//10.0.0.7/bak") && fake_ran("password=Office-Pw"), "with the saved password");
    mgmt_stop();
    fake_done();
}

/* Alarm `src` on for `subject` (its detail begins "<subject>: "), or
 * not, within `secs`; every tick looks again at once (the probes too). */
static int wait_subject(int src, const char *subject, int on, const char *detail, int secs)
{
    for (int i = 0; i < secs * 20; ++i) {
        mgmt_alarm_watch_now();
        alarm_process(time(NULL));
        alarm_entry_t al[16];
        int n = alarm_list(al, 16), found = 0;
        size_t l = strlen(subject);
        for (int k = 0; k < n; ++k)
            if (al[k].src == src && al[k].active && !strncmp(al[k].detail, subject, l) && al[k].detail[l] == ':' &&
                (!detail || !strcmp(al[k].detail, detail)))
                found = 1;
        if (found == on) return 1;
        usleep(50 * 1000);
    }
    return 0;
}

static int alarm_logged(const char *type, int active, const char *detail)
{
    logrec_t r[16];
    logfilter_t f = { .ch = -1, .type = type };
    int n = logbook_query(logs_alarms(), &f, 0, 16, r, NULL);
    for (int i = 0; i < n; ++i)
        if (r[i].active == active && !strcmp(r[i].detail, detail)) return 1;
    return 0;
}

/* A share recorded onto, lost: not mounted after the retry, its server
 * not answering while mounted, dropped after it had been mounted; each
 * over when it is back. A share only for backups raises nothing. */
void test_sys_nas_lost(void)
{
    fake_init();
    fake_mkdir("/tmp");
    fake_mkdir("/mnt/nas");
    fake_file("/proc/filesystems", "nodev\tcifs\nnodev\tnfs\nnodev\tnfs4\n");
    fake_file("/proc/mounts", "");
    char cfgpath[300];
    snprintf(cfgpath, sizeof cfgpath, "%s/etc/vigil.yaml", fake_root);
    const char *nas = "nas:\n  - name: office\n    server: 10.0.0.5\n    share: rec\n    guest: true\n"
                      "  - name: lab\n    type: nfs\n    server: 10.0.0.6\n    share: /export/nvr\n";
    char yaml[512];
    snprintf(yaml, sizeof yaml, "%srecord:\n  path: /mnt/nas/office/rec\n", nas);
    fake_file("/etc/vigil.yaml", yaml);
    CHECK(config_init(cfgpath) == 0, "config loaded");
    alarm_reset();
    mgmt_set_nas_retry(1);
    fake_mount_errno = ETIMEDOUT;
    CHECK(mgmt_start() == 0, "start");

    /* Neither mounts: office, recorded onto, is lost once the retry failed
     * too; lab, a backup share, is not. */
    CHECK(wait_subject(ALARM_SRC_NAS_LOST, "office", 1, "office: the server did not answer", 10),
          "office not mounted after the retry: lost (%s)", fake_log);
    CHECK(fake_ran("/mnt/nas/lab nfs") && wait_subject(ALARM_SRC_NAS_LOST, "lab", 0, NULL, 1),
          "lab tried too, no alarm: nothing recorded there");
    CHECK(alarm_logged("nas_lost", 1, "office: the server did not answer"), "in the alarm log");

    /* Mounted: over. */
    fake_mount_errno = 0;
    fake_file("/proc/mounts", "//10.0.0.5/rec /mnt/nas/office cifs rw 0 0\n10.0.0.6:/export/nvr /mnt/nas/lab nfs4 rw 0 0\n");
    CHECK(wait_subject(ALARM_SRC_NAS_LOST, "office", 0, NULL, 10), "mounted: over");
    CHECK(alarm_logged("nas_lost", 0, "office: back"), "logged as back");

    /* Its server stops answering while it is mounted (an NFS or CIFS
     * mount stays listed): lost after two probes; over when it answers. */
    fake_clear_log();
    fake_unreachable = 1;
    CHECK(wait_subject(ALARM_SRC_NAS_LOST, "office", 1, "office: the server does not answer", 10),
          "unanswered probes: lost (%s)", fake_log);
    CHECK(fake_ran("reach 10.0.0.5:445") && !fake_ran("reach 10.0.0.6"), "office's server asked on 445, lab's not");
    fake_unreachable = 0;
    CHECK(wait_subject(ALARM_SRC_NAS_LOST, "office", 0, NULL, 10), "answering again: over");

    /* Dropped (unmounted under it) and its mount refused: lost at once,
     * without waiting for a second try. */
    fake_mount_errno = ECONNREFUSED;
    fake_file("/proc/mounts", "10.0.0.6:/export/nvr /mnt/nas/lab nfs4 rw 0 0\n");
    CHECK(wait_subject(ALARM_SRC_NAS_LOST, "office", 1, "office: the server refused the connection", 10),
          "dropped, not mounted again: lost");

    /* Recording moved off the share: no longer watched, over. */
    snprintf(yaml, sizeof yaml, "%srecord:\n  path: /mnt/sda1/rec\n", nas);
    fake_file("/etc/vigil.yaml", yaml);
    CHECK(config_init(cfgpath) == 0, "recording elsewhere");
    CHECK(wait_subject(ALARM_SRC_NAS_LOST, "office", 0, NULL, 10), "not recorded onto any more: over");
    mgmt_stop();
    mgmt_set_nas_retry(0);
    alarm_reset();
    fake_done();
}
