/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vc8kd.c — the VC8000D decoder core through openxiongmai's open_h265d
 * (/dev/h265d, drivers/xm_dvr_h265d, built with H265D_CHIP=xm8520d for the
 * XM8536D): VeriSilicon's hantrodec ioctls ('k'), a run being reserve,
 * push (swreg1 last, which starts the core), wait, release.
 *
 * The wait returns after the core's interrupt, or after 2 s with the core
 * stopped, and says 0 either way: what happened is in the swreg1 read
 * back. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "vc8kd.h"

/* open_h265d's struct core_desc: 16 bytes on the 32-bit kernel. */
struct core_desc {
    uint32_t  id;
    uint32_t *regs;
    uint32_t  size;
    uint32_t  reg_id;
};
_Static_assert(sizeof(void *) != 4 || sizeof(struct core_desc) == 16, "open_h265d's core_desc");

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

static int g_fd = -1;

int vc8kd_open(vc8kd_info_t *info)
{
    if (g_fd >= 0) close(g_fd);
    g_fd = open("/dev/h265d", O_RDWR | O_CLOEXEC);
    if (g_fd < 0) {
        perror("xiongmai: /dev/h265d");
        return -1;
    }
    uint32_t v = 0;                             /* core 0 */
    info->id = ioctl(g_fd, K_ASIC_ID, &v) == 0 ? v : 0;
    v = 0;
    info->build = ioctl(g_fd, K_BUILD_ID, &v) == 0 ? v : 0;
    return 0;
}

void vc8kd_close(void)
{
    if (g_fd >= 0) close(g_fd);                 /* releases a core still reserved */
    g_fd = -1;
}

static int may_log(void)
{
    static time_t last;
    time_t now = time(NULL);
    if (now - last < 10) return 0;
    last = now;
    return 1;
}

int vc8kd_run(uint32_t regs[VC8KD_REGS])
{
    if (g_fd < 0) return -1;
    unsigned mode = regs[3] >> 27;
    long core = ioctl(g_fd, K_RESERVE, (unsigned long)(mode == VC8KD_MODE_HEVC ? CLIENT_HEVC : CLIENT_H264));
    if (core < 0) {
        if (may_log()) fprintf(stderr, "xiongmai: no decoder core: %s\n", strerror(errno));
        return -1;
    }
    struct core_desc d = { (uint32_t)core, regs, VC8KD_REGS * 4, 0 };
    regs[1] |= DEC_E;
    int rc = ioctl(g_fd, K_PUSH, &d);
    if (rc == 0) rc = ioctl(g_fd, K_WAIT, &d);
    int e = errno;
    ioctl(g_fd, K_RELEASE, (unsigned long)core);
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
