/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_sys.c — src/sys on a fake system (sys_fake.h): one function per
 * area, each in its own test_sys_<area>.c. */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <time.h>

#include "sys.h"
#include "sys_fake.h"

void test_sys_seams(void);
void test_sys_net(void);
void test_sys_alias(void);
void test_sys_vnic(void);
void test_sys_time(void);
void test_sys_curl(void);
void test_sys_disk(void);
void test_sys_mgmt(void);
void test_sys_nas_mounts(void);
void test_sys_nas_lost(void);
void test_sys_smart(void);
void test_sys_scan(void);
void test_sys_fwup(void);
void test_sys_log(void);
void test_sys_backup(void);
void test_sys_p2p(void);
void test_sys_stat(void);
void test_sys_raid(void);
void test_sys_reboot(void);
void test_sys_mode(void);
void test_sys_wdog(void);

static long long test_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* A worker's stop, 300 ms on. */
static void *set_later(void *flag)
{
    usleep(300 * 1000);
    __atomic_store_n((int *)flag, 1, __ATOMIC_RELAXED);
    return NULL;
}

void test_sys_seams(void)
{
    fake_init();
    char p[512];
    sys_path(p, sizeof p, "/etc/hostname");
    CHECK(!strncmp(p, fake_root, strlen(fake_root)) && !strcmp(p + strlen(fake_root), "/etc/hostname"),
          "sys_path: under the root (%s)", p);
    CHECK(sys_managed(), "a test root is managed");
    fake_file("/etc/hostname", "nvr1\n");
    char line[64];
    CHECK(!strcmp(sys_read_line("/etc/hostname", line, sizeof line), "nvr1"), "read_line: %s", line);
    CHECK(sys_read_ll("/etc/hostname", 7) == 7, "not a number: the default");
    fake_file("/sys/x", "42\n");
    CHECK(sys_read_ll("/sys/x", 0) == 42, "read_ll");
    char err[200];
    CHECK(sys_write("/etc/new", "abc", 3, 0644, err, sizeof err) == 0, "sys_write: %s", err);
    char *t = fake_read("/etc/new");
    CHECK(t && !strcmp(t, "abc"), "written");
    free(t);
    fake_answer("ifup", 1, "no luck");
    char out[64];
    CHECK(sys_run(out, sizeof out, 5, "ifup", "eth0", NULL) == 1 && !strcmp(out, "no luck") &&
          fake_ran("ifup eth0"), "the runner is the fake's");
    fake_have("mkfs.ext4", 0);
    CHECK(!sys_have("mkfs.ext4") && sys_have("mkfs.vfat"), "have");
    CHECK(sys_run(out, sizeof out, 5, "mkfs.ext4", NULL) == 127, "not there: 127");
    fake_done();

    /* The real runner (no fake): status, output, stdin, a timeout. */
    sys_set_ops(NULL);
    sys_set_root("");
    CHECK(sys_run(out, sizeof out, 5, "sh", "-c", "echo hi; exit 3", NULL) == 3 && !strcmp(out, "hi\n"),
          "real run: %s", out);
    const char *argv[] = { "cat", NULL };
    CHECK(sys_ops()->run(argv, "in put", 5, out, sizeof out) == 0 && !strcmp(out, "in put"), "stdin: %s", out);
    CHECK(sys_run(out, sizeof out, 1, "sleep", "5", NULL) == 124, "timeout: 124");
    /* A worker's stop flag: the program killed soon after it is set, and
     * none started while it is. */
    {
        static int stop;
        pthread_t th;
        stop = 0;
        sys_run_cancel_on(&stop);
        pthread_create(&th, NULL, set_later, &stop);
        long long t0 = test_ms();
        int rc = sys_run(out, sizeof out, 30, "sleep", "30", NULL);
        long long took = test_ms() - t0;
        pthread_join(th, NULL);
        CHECK(rc == 125 && took < 2000, "stopped: 125 after %lld ms", took);
        t0 = test_ms();
        CHECK(sys_run(out, sizeof out, 30, "sleep", "30", NULL) == 125 && test_ms() - t0 < 100, "stopped: none started");
        sys_run_cancel_on(NULL);
    }
    CHECK(sys_run(out, sizeof out, 1, "no-such-program-here", NULL) == 127, "not found: 127");

    /* spawn: its own session, the output appended to a fresh log, the
     * caller reaps it. */
    char log[64];
    snprintf(log, sizeof log, "/tmp/vigil-spawn-%d.log", (int)getpid());
    FILE *old = fopen(log, "w");
    if (old) {
        fputs("from before\n", old);
        fclose(old);
    }
    const char *sp[] = { "sh", "-c", "echo out; echo err >&2; read x || echo no-stdin; exit 4", NULL };
    pid_t pid = sys_ops()->spawn(sp, log);
    int st = 0;
    CHECK(pid > 0 && getsid(pid) == pid, "spawn: a session of its own");
    CHECK(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 4, "spawn: reaped, 4");
    char *lt = NULL;
    FILE *lf = fopen(log, "r");
    if (lf) {
        lt = calloc(1, 256);
        if (lt && fread(lt, 1, 255, lf) == 0) lt[0] = 0;
        fclose(lf);
    }
    CHECK(lt && !strcmp(lt, "out\nerr\nno-stdin\n"), "spawn: stdout and stderr in the log, no stdin: %s",
          lt ? lt : "");
    free(lt);
    unlink(log);
    const char *nx[] = { "no-such-program-here", NULL };
    CHECK(sys_ops()->spawn(nx, log) < 0, "spawn: not found");
}

int main(void)
{
    test_sys_seams();
    test_sys_net();
    test_sys_alias();
    test_sys_time();
    test_sys_curl();
    test_sys_disk();
    test_sys_mgmt();
    test_sys_nas_mounts();
    test_sys_nas_lost();
    test_sys_smart();
    test_sys_scan();
    test_sys_fwup();
    test_sys_log();
    test_sys_backup();
    test_sys_p2p();
    test_sys_stat();
    test_sys_raid();
    test_sys_vnic();
    test_sys_reboot();
    test_sys_mode();
    test_sys_wdog();
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
