/* SPDX-License-Identifier: GPL-3.0-or-later */
/* uclibc_abi.c — the two C library calls whose ABI differs between the
 * uClibc the Hi3536CV100 SDK's static archives were built against
 * (arm-hisiv500) and the musl vigild links with. The build renames them in
 * copies of the archives (cmake/platforms/hi3521dv100.cmake) to these:
 *
 *   mmap  uClibc passes a 32-bit off_t (one word on the stack); musl's
 *         mmap takes a 64-bit one (two, aligned), so the offset of the
 *         SDK's mappings of /dev/mem and the MMZ would be read from the
 *         wrong words.
 *   stat  uClibc's struct stat is the 88-byte non-LFS layout (32-bit
 *         size, times); musl's is larger, and would overrun the SDK's
 *         buffer (mpi_vdec.o), as glibc's did on Hi3520DV200.
 *
 * The rest matches on 32-bit ARM: the time calls (gettimeofday,
 * nanosleep) take musl's 32-bit-time compatibility symbols, and sem_t,
 * pthread_mutex_t, pthread_attr_t, sigset_t, jmp_buf (musl's setjmp
 * writes less than uClibc's buffer holds), FILE, errno and the stack
 * guard are the same size or opaque. */
#define _GNU_SOURCE
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>

void *vg_uc_mmap(void *addr, size_t len, int prot, int flags, int fd, int32_t off);
void *vg_uc_mmap(void *addr, size_t len, int prot, int flags, int fd, int32_t off)
{
    return mmap(addr, len, prot, flags, fd, (off_t)(uint32_t)off);
}

/* uClibc's (and glibc's) struct stat on 32-bit ARM. */
struct uc_stat {
    unsigned long long st_dev;
    unsigned short     pad1;
    unsigned long      st_ino;
    unsigned int       st_mode, st_nlink, st_uid, st_gid;
    unsigned long long st_rdev;
    unsigned short     pad2;
    long               st_size, st_blksize, st_blocks;
    long               st_atim, st_atim_ns, st_mtim, st_mtim_ns, st_ctim, st_ctim_ns;
    unsigned long      unused4, unused5;
};
_Static_assert(sizeof(struct uc_stat) == 88, "uClibc's struct stat on ARM is 88 bytes");

int vg_uc_stat(const char *path, struct uc_stat *u);
int vg_uc_stat(const char *path, struct uc_stat *u)
{
    struct stat s;
    if (stat(path, &s) != 0) return -1;
    memset(u, 0, sizeof *u);
    u->st_dev = s.st_dev;
    u->st_ino = (unsigned long)s.st_ino;
    u->st_mode = s.st_mode;
    u->st_nlink = s.st_nlink;
    u->st_uid = s.st_uid;
    u->st_gid = s.st_gid;
    u->st_rdev = s.st_rdev;
    u->st_size = (long)s.st_size;
    u->st_blksize = (long)s.st_blksize;
    u->st_blocks = (long)s.st_blocks;
    u->st_atim = (long)s.st_atim.tv_sec;
    u->st_atim_ns = s.st_atim.tv_nsec;
    u->st_mtim = (long)s.st_mtim.tv_sec;
    u->st_mtim_ns = s.st_mtim.tv_nsec;
    u->st_ctim = (long)s.st_ctim.tv_sec;
    u->st_ctim_ns = s.st_ctim.tv_nsec;
    return 0;
}
