/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vc8kd.c — the VC8000D decoder core through openxiongmai's open_h265d
 * (/dev/h265d, drivers/xm_dvr_h265d): VeriSilicon's hantrodec ioctls
 * ('k'), a run being reserve, push (swreg1 last, which starts the core),
 * wait, release.
 *
 * Two generations of the driver, told apart at open by what ASIC_ID
 * answers:
 *   - the XM8536D's (H265D_CHIP=xm8520d, NXP's hantrodec): a 16-byte
 *     core_desc, the register image as long as the caller says, and a
 *     wait that gives up after 2 s with the core stopped;
 *   - the XM8536E's (the XM8521DV200's, VeriSilicon's later driver): a
 *     20-byte core_desc with the core type, reserve and release taking
 *     a pointer to their word, the push and the read-back
 *     always the core's whole window (0xc00 bytes, 768 registers), and a
 *     wait with no time limit (built without USE_SW_TIMEOUT): a run that
 *     never ends is broken off here, by a signal to the waiting thread.
 * Either way the wait says 0 when it returns: what happened is in the
 * swreg1 read back. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "vc8kd.h"

#ifndef sigev_notify_thread_id          /* glibc before 2.35 names it only so */
#define sigev_notify_thread_id _sigev_un._tid
#endif

/* open_h265d's struct core_desc, the XM8536D's: 16 bytes on the 32-bit
 * kernel */
struct core_desc {
    uint32_t  id;
    uint32_t *regs;
    uint32_t  size;
    uint32_t  reg_id;
};
_Static_assert(sizeof(void *) != 4 || sizeof(struct core_desc) == 16, "open_h265d's core_desc");

/* the XM8536E's: the core's type in front of the registers */
struct core_desc2 {
    uint32_t  id;
    uint32_t  type;                 /* HW_VC8000D, 0 */
    uint32_t *regs;
    uint32_t  size;
    uint32_t  reg_id;
};
_Static_assert(sizeof(void *) != 4 || sizeof(struct core_desc2) == 20, "open_h265d's core_desc (VC8000D driver)");

/* the XM8536E's ASIC_ID record; the XM8536D's driver takes a word (the
 * core) and writes the ID over it, so over `slice` here */
struct core_param {
    uint32_t slice, id, type, size, asic_id;
};

#define K_MAGIC 'k'
#define K_PUSH     _IOW(K_MAGIC, 9, struct core_desc *)
#define K_RESERVE  _IO(K_MAGIC, 11)
#define K_RELEASE  _IO(K_MAGIC, 12)
#define K_WAIT     _IOWR(K_MAGIC, 15, struct core_desc *)
#define K_ASIC_ID  _IOWR(K_MAGIC, 20, uint32_t *)
#define K_BUILD_ID _IOWR(K_MAGIC, 24, uint32_t *)

/* swreg1 */
#define DEC_E         (1u << 0)
#define DEC_RDY_INT   (1u << 12)
#define DEC_BUS_INT   (1u << 13)
#define DEC_BUFFER_INT (1u << 14)
#define DEC_ERROR_INT (1u << 16)
#define DEC_TIMEOUT   (1u << 18)

/* DWL client types open_h265d reserves a core for */
#define CLIENT_H264 1
#define CLIENT_HEVC 12

/* The XM8536E's core window: what its driver pushes and reads back. */
#define WIN_REGS (0xc00 / 4)
_Static_assert(WIN_REGS >= VC8KD_REGS, "the window holds a run's image");

/* A run on the XM8536E's driver that has not ended in this long is broken
 * off: the core's own timeout (swreg 0x5000000 cycles) ends a picture
 * the stream stalls in well before. */
#define WAIT_MS 2000

static int g_fd = -1;
static int g_v2;                    /* the XM8536E's driver */
static int g_sig;
static uint32_t g_id;               /* swreg0 */                   /* the signal that breaks off a wait */

static void on_sig(int sig) { (void)sig; }

int vc8kd_open(vc8kd_info_t *info)
{
    if (g_fd >= 0) close(g_fd);
    g_fd = open("/dev/h265d", O_RDWR | O_CLOEXEC);
    if (g_fd < 0) {
        perror("xiongmai: /dev/h265d");
        return -1;
    }
    struct core_param p = { 0, 0, 0, 0, 0 };   /* core 0, HW_VC8000D */
    if (ioctl(g_fd, K_ASIC_ID, &p) != 0) {
        perror("xiongmai: /dev/h265d, no core");
        vc8kd_close();
        return -1;
    }
    g_v2 = p.asic_id != 0;
    info->id = g_id = g_v2 ? p.asic_id : p.slice;
    uint32_t v = 0;
    info->build = ioctl(g_fd, K_BUILD_ID, &v) == 0 ? v : 0;
    if (g_v2 && !g_sig) {
        /* no SA_RESTART: the wait comes back with EINTR */
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_handler = on_sig;
        sigemptyset(&sa.sa_mask);
        if (sigaction(SIGRTMIN + 3, &sa, NULL) == 0) g_sig = SIGRTMIN + 3;
    }
    return 0;
}

void vc8kd_close(void)
{
    if (g_fd >= 0) close(g_fd);                 /* releases a core still reserved */
    g_fd = -1;
}

int vc8kd_pp_at384(void) { return g_id >> 16 == 0x9001; }

static int may_log(void)
{
    static time_t last;
    time_t now = time(NULL);
    if (now - last < 10) return 0;
    last = now;
    return 1;
}

/* The XM8536E's wait, broken off by a signal to this thread after
 * WAIT_MS: 0, or -1 with errno (ETIMEDOUT when it was broken off). */
static int wait_v2(struct core_desc2 *d)
{
    timer_t t;
    struct sigevent ev;
    memset(&ev, 0, sizeof ev);
    ev.sigev_notify = SIGEV_THREAD_ID;
    ev.sigev_signo = g_sig;
    ev.sigev_notify_thread_id = (pid_t)syscall(SYS_gettid);
    int armed = g_sig && timer_create(CLOCK_MONOTONIC, &ev, &t) == 0;
    if (armed) {
        struct itimerspec its = { { 0, 50000000 }, { WAIT_MS / 1000, (WAIT_MS % 1000) * 1000000L } };
        timer_settime(t, 0, &its, NULL);
    }
    int rc = ioctl(g_fd, K_WAIT, d);
    int e = errno;
    if (armed) timer_delete(t);
    if (rc != 0 && e == EINTR) e = ETIMEDOUT;
    errno = e;
    return rc;
}

int vc8kd_run(uint32_t regs[VC8KD_REGS])
{
    if (g_fd < 0) return -1;
    unsigned mode = regs[3] >> 27;
    /* the XM8536E's driver reads the client type and the core through a
     * pointer, the XM8536D's takes them as the argument; with a value it
     * found no core for client 0 and waited for one forever */
    unsigned long client = mode == VC8KD_MODE_HEVC ? CLIENT_HEVC : CLIENT_H264;
    long core = g_v2 ? ioctl(g_fd, K_RESERVE, &client) : ioctl(g_fd, K_RESERVE, client);
    if (core < 0) {
        if (may_log()) fprintf(stderr, "xiongmai: no decoder core: %s\n", strerror(errno));
        return -1;
    }
    regs[1] |= DEC_E;
    int rc, e;
    if (g_v2) {
        /* the whole window, the registers past the image 0 */
        uint32_t win[WIN_REGS];
        memcpy(win, regs, VC8KD_REGS * 4);
        memset(win + VC8KD_REGS, 0, sizeof win - VC8KD_REGS * 4);
        struct core_desc2 d = { (uint32_t)core, 0, win, sizeof win, 0 };
        rc = ioctl(g_fd, K_PUSH, &d);
        if (rc == 0) rc = wait_v2(&d);
        e = errno;
        /* a run broken off: K_RELEASE aborts a core still enabled */
        if (rc == 0) memcpy(regs, win, VC8KD_REGS * 4);
    } else {
        struct core_desc d = { (uint32_t)core, regs, VC8KD_REGS * 4, 0 };
        rc = ioctl(g_fd, K_PUSH, &d);
        if (rc == 0) rc = ioctl(g_fd, K_WAIT, &d);
        e = errno;
    }
    unsigned long held = (unsigned long)core;
    if (g_v2) ioctl(g_fd, K_RELEASE, &held);
    else ioctl(g_fd, K_RELEASE, held);
    if (rc != 0) {
        if (may_log()) fprintf(stderr, "xiongmai: decoder run: %s\n", strerror(e));
        return -1;
    }
    uint32_t st = regs[1];
    if ((st & DEC_RDY_INT) && !(st & (DEC_ERROR_INT | DEC_BUS_INT | DEC_TIMEOUT | DEC_BUFFER_INT)) && !(st & DEC_E))
        return 0;
    if (may_log())
        fprintf(stderr, "xiongmai: decoder: swreg1 0x%08x (%s)\n", st,
                st & DEC_E ? "no answer in 2 s" : st & DEC_ERROR_INT ? "stream error" :
                st & DEC_BUFFER_INT ? "the stream ran out" : st & DEC_BUS_INT ? "bus error" :
                st & DEC_TIMEOUT ? "timeout" : "not done");
    return -1;
}
