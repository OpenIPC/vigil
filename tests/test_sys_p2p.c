/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_sys_p2p.c — the camex clients (mgmt_p2p.h) on a fake system, with
 * fake_camex.sh as camex: none on the image, started and come up (the
 * tunnel, the client ID, the mesh peers), the server lost, an error and
 * the starts again with pauses that double, only what changed restarted,
 * stopped when disabled and when removed, a client left by an earlier
 * vigild stopped, all stopped at the end.
 *
 * With VIGIL_TEST_CAMEX set to a camex binary, also a real one against a
 * camex server on 127.0.0.1 (TUN descriptors from CAMEX_TUN_FD: no TUN
 * device or root needed): it connects, and its command line no longer
 * holds the network's name. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "config.h"
#include "mgmt_p2p.h"
#include "sys.h"
#include "sys_fake.h"

extern char **environ;

void test_sys_p2p(void);

static void sh(const char *fmt, const char *a, const char *b)
{
    char cmd[1400];
    snprintf(cmd, sizeof cmd, fmt, a, b);
    if (system(cmd) != 0) fprintf(stderr, "failed: %s\n", cmd);
}

static int put(const char *json)
{
    schema_errors_t e = { 0 };
    config_rc_t rc = config_put_json("p2p", json, strlen(json), &e);
    if (rc != CONFIG_OK) fprintf(stderr, "p2p not saved: %s: %s\n", e.n ? e.e[0].path : "", e.n ? e.e[0].msg : "");
    return rc == CONFIG_OK;
}

static int status_of(const char *name, mgmt_p2p_status_t *out)
{
    mgmt_p2p_status_t st[CONFIG_P2P_MAX];
    int n = mgmt_p2p_status(st, CONFIG_P2P_MAX);
    for (int i = 0; i < n; ++i)
        if (!strcmp(st[i].name, name)) {
            *out = st[i];
            return 1;
        }
    memset(out, 0, sizeof *out);
    return 0;
}

/* Entry `name` in `state` within `ms` (and with `msg` in its message,
 * when given). */
static int wait_state(const char *name, p2p_state_t state, int ms, mgmt_p2p_status_t *st, const char *msg)
{
    for (int t = 0; t < ms; t += 50) {
        if (status_of(name, st) && st->state == state && (!msg || strstr(st->message, msg))) return 1;
        usleep(50 * 1000);
    }
    return 0;
}

static int gone(int pid)
{
    for (int i = 0; i < 100; ++i) {
        if (pid > 0 && kill(pid, 0) < 0) return 1;
        usleep(50 * 1000);
    }
    return 0;
}

/* The start times (ms) fake_camex.sh wrote for `host`; their count. */
static int starts(const char *dir, const char *host, long long *t, int max, char *last_args, size_t cap)
{
    char p[400];
    snprintf(p, sizeof p, "%s/starts.%s", dir, host);
    FILE *f = fopen(p, "r");
    if (!f) return 0;
    int n = 0;
    char line[600];
    while (fgets(line, sizeof line, f)) {
        if (n < max) t[n] = atoll(line);
        ++n;
        if (last_args) {
            char *sp = strchr(line, ' ');
            snprintf(last_args, cap, "%s", sp ? sp + 1 : "");
        }
    }
    fclose(f);
    return n;
}

static void test_fake(void)
{
    fake_init();
    fake_mkdir("/tmp");
    char dir[300], cfgpath[300];
    snprintf(dir, sizeof dir, "%s/tmp", fake_root);
    setenv("FAKE_CAMEX_DIR", dir, 1);
    snprintf(cfgpath, sizeof cfgpath, "%s/etc/vigil.yaml", fake_root);
    fake_file("/etc/vigil.yaml",
              "p2p:\n  - name: office\n    server: mesh.example.org\n    network: \"north site cameras 42\"\n"
              "    client_id: nvr-hall\n    server_pubkey: \"08/L44r+k5Xqrv8CCooDPTJXsbrnC/qynZNfjAYM8ws=\"\n"
              "    options: \"--mtu 1280 --transport=udp\"\n");
    CHECK(config_init(cfgpath) == 0, "config loaded");
    mgmt_p2p_set_backoff(200, 800, 1500);

    /* No camex on the image: said so, nothing started. */
    char bin[256];
    CHECK(!mgmt_p2p_available(bin, sizeof bin), "no camex");
    CHECK(mgmt_p2p_init() == 0, "p2p thread started");
    mgmt_p2p_status_t st;
    CHECK(wait_state("office", P2P_UNAVAILABLE, 2000, &st, NULL) && strstr(st.message, "not on this image"),
          "unavailable: %s (%s)", mgmt_p2p_state_name(st.state), st.message);

    /* camex installed; the next change of the settings finds it. */
    char p[400];
    sys_path(p, sizeof p, "/usr/bin");
    char dst[440];
    snprintf(dst, sizeof dst, "%s/camex", p);
    sh("mkdir -p '%s' && cp '" FAKE_CAMEX "' '%s'", p, dst);
    chmod(dst, 0755);
    CHECK(put("[{\"name\":\"office\",\"server\":\"mesh.example.org\",\"network\":\"***\",\"client_id\":\"nvr-hall\","
              "\"server_pubkey\":\"08/L44r+k5Xqrv8CCooDPTJXsbrnC/qynZNfjAYM8ws=\","
              "\"options\":\"--mtu 1280 --transport=udp\"}]"),
          "saved again, the network kept by ***");
    CHECK(wait_state("office", P2P_CONNECTED, 3000, &st, NULL), "connected: %s %s", mgmt_p2p_state_name(st.state),
          st.message);
    CHECK(mgmt_p2p_available(bin, sizeof bin) && !strcmp(bin, "/usr/bin/camex"), "camex at %s", bin);
    CHECK(!strcmp(st.iface, "tun0") && !strcmp(st.address, "10.151.232.12/16") && !strcmp(st.client_id, "nvr-hall"),
          "the tunnel and the client ID: %s %s %s", st.iface, st.address, st.client_id);
    for (int i = 0; i < 20 && st.n_peers < 2; ++i) {
        usleep(50 * 1000);
        status_of("office", &st);
    }
    CHECK(st.n_peers == 2 && !strcmp(st.peer[0].id, "CAM-b") && st.peer[0].direct &&
              !strcmp(st.peer[0].addr, "203.0.113.7:41508") && !strcmp(st.peer[1].id, "CAM-c") && !st.peer[1].direct,
          "mesh peers: %d", st.n_peers);
    long long t[16];
    char args[600] = "";
    CHECK(starts(dir, "mesh.example.org", t, 16, args, sizeof args) == 1, "started once");
    CHECK(strstr(args, "--server-host=mesh.example.org --port=5800 --network=north site cameras 42 "
                       "--server-pubkey=08/L44r+k5Xqrv8CCooDPTJXsbrnC/qynZNfjAYM8ws= --name=nvr-hall --mtu=1280 "
                       "--transport=udp") != NULL,
          "its arguments: %s", args);
    int office = st.pid;
    CHECK(office > 0, "a pid");
    char pidf[64];
    int found = 0;
    for (int i = 0; i < CONFIG_P2P_MAX; ++i) {
        snprintf(pidf, sizeof pidf, "/tmp/vigil-p2p-%d.pid", i);
        char *x = fake_read(pidf);
        if (x && atoi(x) == office) found = 1;
        free(x);
    }
    CHECK(found, "a pid file holds %d", office);

    /* A second network that dies at once: an error, started again after
     * 200, 400, 800, 800 ms. */
    CHECK(put("[{\"name\":\"office\",\"server\":\"mesh.example.org\",\"network\":\"***\",\"client_id\":\"nvr-hall\","
              "\"server_pubkey\":\"08/L44r+k5Xqrv8CCooDPTJXsbrnC/qynZNfjAYM8ws=\","
              "\"options\":\"--mtu 1280 --transport=udp\"},"
              "{\"name\":\"broken\",\"server\":\"die.example.org\",\"network\":\"another network name\"}]"),
          "a second network");
    CHECK(wait_state("broken", P2P_ERROR, 3000, &st, NULL) &&
              !strcmp(st.message, "Server die.example.org:5800 does not know this network (or is not the real server)"),
          "error, camex's line: %s", st.message);
    CHECK(fake_exists("/etc/camex"), "no server key given: /etc/camex made for the key camex keeps");
    usleep(3200 * 1000);
    int n = starts(dir, "die.example.org", t, 16, NULL, 0);
    CHECK(n >= 4 && n <= 7, "started again %d times in 3 s", n);
    if (n >= 5) {
        long long g0 = t[1] - t[0], g1 = t[2] - t[1], g2 = t[3] - t[2], g3 = t[4] - t[3];
        CHECK(g0 >= 200 && g1 >= 400 && g2 >= 800 && g1 > g0 && g2 > g1 && g3 < 1400,
              "pauses that double, up to 800 ms: %lld %lld %lld %lld", g0, g1, g2, g3);
    }
    status_of("broken", &st);
    CHECK(st.state == P2P_ERROR && st.restarts >= 3, "restarts counted: %d", st.restarts);
    mgmt_p2p_status_t o;
    CHECK(status_of("office", &o) && o.pid == office && o.state == P2P_CONNECTED, "office untouched");

    /* Renamed only: the same client. The other one changed: only it is
     * started again (and stays an error: die.* always dies). */
    CHECK(put("[{\"name\":\"head office\",\"server\":\"mesh.example.org\",\"network\":\"***\","
              "\"client_id\":\"nvr-hall\",\"server_pubkey\":\"08/L44r+k5Xqrv8CCooDPTJXsbrnC/qynZNfjAYM8ws=\","
              "\"options\":\"--mtu 1280 --transport=udp\"},"
              "{\"name\":\"broken\",\"server\":\"lost.example.org\",\"port\":5801,\"network\":\"***\"}]"),
          "renamed one, changed the other");
    CHECK(wait_state("broken", P2P_CONNECTING, 3000, &st, "Connection lost"),
          "the server lost: connecting again, %s: %s", mgmt_p2p_state_name(st.state), st.message);
    CHECK(starts(dir, "lost.example.org", t, 16, args, sizeof args) == 1 && strstr(args, "--port=5801") &&
              strstr(args, "--network=another network name"),
          "started with the new server, the network kept: %s", args);
    CHECK(status_of("head office", &o) && o.pid == office && o.state == P2P_CONNECTED, "the renamed one kept its client");
    CHECK(starts(dir, "mesh.example.org", t, 16, NULL, 0) == 1, "and was not started again");

    /* Disabled: stopped. Removed: stopped. */
    int broken = st.pid;
    CHECK(put("[{\"name\":\"head office\",\"enabled\":false,\"server\":\"mesh.example.org\",\"network\":\"***\","
              "\"client_id\":\"nvr-hall\",\"server_pubkey\":\"08/L44r+k5Xqrv8CCooDPTJXsbrnC/qynZNfjAYM8ws=\","
              "\"options\":\"--mtu 1280 --transport=udp\"},"
              "{\"name\":\"broken\",\"server\":\"lost.example.org\",\"port\":5801,\"network\":\"***\"}]"),
          "office disabled");
    CHECK(wait_state("head office", P2P_OFF, 3000, &o, NULL) && gone(office), "disabled: off, its camex ended");
    CHECK(status_of("broken", &st) && st.pid == broken, "the other one runs on");
    CHECK(put("[{\"name\":\"head office\",\"enabled\":false,\"server\":\"mesh.example.org\",\"network\":\"***\","
              "\"client_id\":\"nvr-hall\",\"server_pubkey\":\"08/L44r+k5Xqrv8CCooDPTJXsbrnC/qynZNfjAYM8ws=\"}]"),
          "broken removed");
    CHECK(gone(broken) && !status_of("broken", &st), "removed: its camex ended, no state");
    /* vigil takes the file away just after it reaps the client: gone() may see
     * the process gone between the two. */
    int left = 0;
    for (int k = 0; k < 60; ++k) {
        left = 0;
        for (int i = 0; i < CONFIG_P2P_MAX; ++i) {
            snprintf(pidf, sizeof pidf, "/tmp/vigil-p2p-%d.pid", i);
            left += fake_exists(pidf);
        }
        if (!left) break;
        usleep(50 * 1000);
    }
    CHECK(left == 0, "no pid files left: %d", left);

    /* Enabled again, then vigild stops: its client with it. */
    CHECK(put("[{\"name\":\"head office\",\"server\":\"mesh.example.org\",\"network\":\"***\","
              "\"client_id\":\"nvr-hall\",\"server_pubkey\":\"08/L44r+k5Xqrv8CCooDPTJXsbrnC/qynZNfjAYM8ws=\"}]"),
          "enabled again");
    CHECK(wait_state("head office", P2P_CONNECTED, 3000, &o, NULL), "connected again");
    office = o.pid;
    mgmt_p2p_shutdown();
    CHECK(gone(office), "stopped with vigild");

    /* A client an earlier vigild left (its pid file, a camex): stopped
     * by the next one. */
    pid_t old = fork();
    if (old == 0) {
        execlp("sleep", "sleep", "30", (char *)NULL);
        _exit(127);
    }
    char txt[64], comm[64], stat[64], line[160];
    snprintf(txt, sizeof txt, "%d 4242\n", (int)old);
    fake_file("/tmp/vigil-p2p-5.pid", txt);
    snprintf(comm, sizeof comm, "/proc/%d/comm", (int)old);
    fake_file(comm, "camex\n");
    /* when it started: the 22nd field, after a name with a space and ')' */
    snprintf(stat, sizeof stat, "/proc/%d/stat", (int)old);
    snprintf(line, sizeof line, "%d (camex) x) S 1 1 1 0 -1 0 0 0 0 0 0 0 0 0 20 0 1 0 4242 0 0\n", (int)old);
    fake_file(stat, line);
    /* Another camex where a stale pid file's process was: its pid, not
     * its start. Left running. (Slot 4: the leftovers are looked at in
     * order, so it is done once slot 5's is gone.) */
    pid_t other = fork();
    if (other == 0) {
        execlp("sleep", "sleep", "30", (char *)NULL);
        _exit(127);
    }
    snprintf(txt, sizeof txt, "%d 4141\n", (int)other);
    fake_file("/tmp/vigil-p2p-4.pid", txt);
    snprintf(comm, sizeof comm, "/proc/%d/comm", (int)other);
    fake_file(comm, "camex\n");
    snprintf(stat, sizeof stat, "/proc/%d/stat", (int)other);
    snprintf(line, sizeof line, "%d (camex) S 1 1 1 0 -1 0 0 0 0 0 0 0 0 0 20 0 1 0 5151 0 0\n", (int)other);
    fake_file(stat, line);
    put("[]");
    CHECK(mgmt_p2p_init() == 0, "started again");
    CHECK(gone(old), "the client left behind stopped");
    CHECK(kill(other, 0) == 0 && waitpid(other, NULL, WNOHANG) == 0 && !fake_exists("/tmp/vigil-p2p-4.pid"),
          "another camex at a stale pid file's pid: left running, the file gone");
    kill(other, SIGKILL);
    waitpid(other, NULL, 0);
    mgmt_p2p_shutdown();
    unsetenv("FAKE_CAMEX_DIR");
    fake_done();
}

/* ---- a real camex, against a camex server on 127.0.0.1 ----------------------------------- */

static pid_t spawn_env(const char *const *argv, const char *log, int tun_fd)
{
    char env[32];
    snprintf(env, sizeof env, "%d", tun_fd);
    setenv("CAMEX_TUN_FD", env, 1);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, log, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    posix_spawn_file_actions_adddup2(&fa, 1, 2);
    pid_t pid = -1;
    if (posix_spawn(&pid, argv[0], &fa, NULL, (char *const *)argv, environ) != 0) pid = -1;
    posix_spawn_file_actions_destroy(&fa);
    unsetenv("CAMEX_TUN_FD");
    return pid;
}

/* A fifo opened both ways: a TUN that never has a packet. */
static int fifo_fd(const char *path)
{
    unlink(path);
    if (mkfifo(path, 0600) < 0) return -1;
    return open(path, O_RDWR | O_NONBLOCK);
}

static void test_real(const char *camex)
{
    fake_init();
    fake_mkdir("/tmp");
    char p[400], key[400], conf[400], slog[400], pub[64] = "", priv[64] = "";
    sys_path(p, sizeof p, "/usr/bin");
    char dst[440];
    snprintf(dst, sizeof dst, "%s/camex", p);
    sh("mkdir -p '%s'%s", p, "");
    if (symlink(camex, dst) < 0) perror("symlink");
    snprintf(key, sizeof key, "%s/tmp/key", fake_root);
    sh("'%s' --genkey > '%s'", camex, key);
    FILE *f = fopen(key, "r");
    char line[128];
    while (f && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\n")] = 0;
        if (!strncmp(line, "public_key=", 11)) snprintf(pub, sizeof pub, "%.63s", line + 11);
        if (!strncmp(line, "server_key=", 11)) snprintf(priv, sizeof priv, "%.63s", line + 11);
    }
    if (f) fclose(f);
    snprintf(conf, sizeof conf, "%s/tmp/server.conf", fake_root);
    f = fopen(conf, "w");
    if (f) {
        fprintf(f, "[server]\nport=15899\nbind_ip=127.0.0.1\nlocal_cidr=10.0.0.1/24\nserver_key=%s\n"
                   "control_socket=none\n\n[network vigil test network on loopback]\nmesh = yes\n", priv);
        fclose(f);
    }
    char sfifo[400], cfifo[400];
    snprintf(sfifo, sizeof sfifo, "%s/tmp/tun-s", fake_root);
    snprintf(cfifo, sizeof cfifo, "%s/tmp/tun-c", fake_root);
    snprintf(slog, sizeof slog, "%s/tmp/server.log", fake_root);
    int sfd = fifo_fd(sfifo), cfd = fifo_fd(cfifo);
    const char *sv[] = { camex, "--mode", "server", "--config", conf, NULL };
    pid_t server = sfd >= 0 ? spawn_env(sv, slog, sfd) : -1;
    CHECK(server > 0 && pub[0], "a camex server on 127.0.0.1:15899");
    usleep(500 * 1000);

    char cfgpath[300], yaml[600];
    snprintf(cfgpath, sizeof cfgpath, "%s/etc/vigil.yaml", fake_root);
    snprintf(yaml, sizeof yaml,
             "p2p:\n  - name: loopback\n    server: 127.0.0.1\n    port: 15899\n"
             "    network: \"vigil test network on loopback\"\n    client_id: nvr-e2e\n    server_pubkey: \"%s\"\n",
             pub);
    fake_file("/etc/vigil.yaml", yaml);
    CHECK(config_init(cfgpath) == 0, "config loaded");
    /* The client's TUN: its descriptor, inherited through vigild's start. */
    char env[16];
    snprintf(env, sizeof env, "%d", cfd);
    setenv("CAMEX_TUN_FD", env, 1);
    CHECK(mgmt_p2p_init() == 0, "p2p thread started");
    mgmt_p2p_status_t st;
    CHECK(wait_state("loopback", P2P_CONNECTED, 8000, &st, NULL), "a real camex connected: %s (%s)",
          mgmt_p2p_state_name(st.state), st.message);
    CHECK(!strncmp(st.address, "10.", 3) && !strcmp(st.client_id, "nvr-e2e") && st.iface[0],
          "its tunnel: %s %s, client %s", st.iface, st.address, st.client_id);
    char cl[300], cmd[2048];
    snprintf(cl, sizeof cl, "/proc/%d/cmdline", st.pid);
    int fd = open(cl, O_RDONLY);
    ssize_t n = fd >= 0 ? read(fd, cmd, sizeof cmd - 1) : -1;
    if (fd >= 0) close(fd);
    for (ssize_t i = 0; i < n; ++i)
        if (!cmd[i]) cmd[i] = ' ';
    cmd[n > 0 ? n : 0] = 0;
    CHECK(n > 0 && !strstr(cmd, "loopback\"") && !strstr(cmd, "test network") && strstr(cmd, "--network=xxxx"),
          "the network's name gone from its command line: %s", cmd);
    mgmt_p2p_shutdown();
    CHECK(gone(st.pid), "stopped");
    unsetenv("CAMEX_TUN_FD");
    if (server > 0) {
        kill(server, SIGTERM);
        waitpid(server, NULL, 0);
    }
    close(sfd);
    close(cfd);
    fake_done();
}

void test_sys_p2p(void)
{
    test_fake();
    const char *camex = getenv("VIGIL_TEST_CAMEX");
    if (camex && *camex) test_real(camex);
    else printf("p2p: VIGIL_TEST_CAMEX not set, no test against a real camex\n");
}
