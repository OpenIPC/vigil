/* SPDX-License-Identifier: GPL-3.0-or-later */
/* uclibc_abi.c — what the FY01 SDK's static archives, built against
 * uClibc for the hard-float ABI, call that musl has not, or has with
 * another ABI. The build renames the calls in copies of the archives to
 * the vg_uc_* here (cmake/platforms/fy01.cmake); the rest are uClibc's
 * own names.
 *
 *   the maths and atof
 *             the archives pass float and double in VFP registers, the
 *             firmware's toolchain in the integer ones: taken here as the
 *             archives pass them. printf's kind is the same in both
 *             (variadic calls always use the integer registers), and no
 *             FY_MPI call takes or returns a float.
 *   mmap      a 32-bit off_t in uClibc, 64-bit in musl
 *   mmap64, open64, fopen64
 *             musl's one form is the 64-bit one
 *   __ctype_b, __ctype_toupper
 *             the tables its ctype.h macros read
 *   __assert, __stdin, __fgetc_unlocked, __fputc_unlocked
 *
 * uClibc's getc and putc macros look into FILE before calling the last
 * two. In musl's FILE the words they compare are wend with a field that
 * is always 0 (getc) and with wbase, never above wend (putc): both always
 * take the call. The rest of what the archives call matches on 32-bit
 * ARM, as in hi3536cv100/uclibc_abi.c: the times go to musl's 32-bit-time
 * compatibility symbols, the pthread, semaphore and termios types have
 * the same sizes. */
#define _GNU_SOURCE
#include <ctype.h>
#include <fcntl.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>

void *vg_uc_mmap(void *addr, size_t len, int prot, int flags, int fd, int32_t off);
void *vg_uc_mmap(void *addr, size_t len, int prot, int flags, int fd, int32_t off)
{
    return mmap(addr, len, prot, flags, fd, (off_t)(uint32_t)off);
}

void *vg_uc_mmap64(void *addr, size_t len, int prot, int flags, int fd, int64_t off);
void *vg_uc_mmap64(void *addr, size_t len, int prot, int flags, int fd, int64_t off)
{
    return mmap(addr, len, prot, flags, fd, off);
}

int vg_uc_open64(const char *path, int flags, ...);
int vg_uc_open64(const char *path, int flags, ...)
{
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, mode_t);
        va_end(ap);
    }
    return open(path, flags, mode);
}

FILE *vg_uc_fopen64(const char *path, const char *mode);
FILE *vg_uc_fopen64(const char *path, const char *mode) { return fopen(path, mode); }

#define HARD __attribute__((pcs("aapcs-vfp")))
#define MATH1(t, f)                 \
    HARD t vg_uc_##f(t x);          \
    HARD t vg_uc_##f(t x) { return f(x); }
#define MATH2(t, f)                 \
    HARD t vg_uc_##f(t x, t y);     \
    HARD t vg_uc_##f(t x, t y) { return f(x, y); }
MATH1(double, acos)
MATH1(double, atan)
MATH1(double, ceil)
MATH1(double, cos)
MATH1(double, exp)
MATH1(double, floor)
MATH1(double, log)
MATH1(double, log10)
MATH1(double, sin)
MATH1(double, sqrt)
MATH1(double, tan)
MATH1(double, tanh)
MATH1(float, cosf)
MATH1(float, sinf)
MATH1(float, sqrtf)
MATH2(double, atan2)
MATH2(double, pow)
MATH2(float, powf)
HARD double vg_uc_atof(const char *s);
HARD double vg_uc_atof(const char *s) { return atof(s); }

int __fgetc_unlocked(FILE *f);
int __fgetc_unlocked(FILE *f) { return getc_unlocked(f); }
int __fputc_unlocked(int c, FILE *f);
int __fputc_unlocked(int c, FILE *f) { return putc_unlocked(c, f); }

void __assert(const char *what, const char *file, int line, const char *func);
void __assert(const char *what, const char *file, int line, const char *func)
{
    fprintf(stderr, "%s:%d: %s: %s\n", file, line, func ? func : "?", what);
    abort();
}

/* Indexed from -128 to 255; the class bits are uClibc's (little endian). */
static uint16_t g_class[384];
static int16_t g_upper[384];
extern const uint16_t *__ctype_b;
extern const int16_t *__ctype_toupper;
const uint16_t *__ctype_b = g_class + 128;
const int16_t *__ctype_toupper = g_upper + 128;
extern FILE *__stdin;
FILE *__stdin;

#define BIT(n) ((n) < 8 ? 1u << (n) << 8 : 1u << (n) >> 8)

static __attribute__((constructor)) void uc_tables(void)
{
    __stdin = stdin;
    for (int i = -128; i < 256; ++i) g_upper[i + 128] = (int16_t)i;
    for (int c = 0; c < 128; ++c) {
        g_class[c + 128] = (uint16_t)((isupper(c) ? BIT(0) : 0) | (islower(c) ? BIT(1) : 0) | (isalpha(c) ? BIT(2) : 0) |
                                      (isdigit(c) ? BIT(3) : 0) | (isxdigit(c) ? BIT(4) : 0) | (isspace(c) ? BIT(5) : 0) |
                                      (isprint(c) ? BIT(6) : 0) | (isgraph(c) ? BIT(7) : 0) | (isblank(c) ? BIT(8) : 0) |
                                      (iscntrl(c) ? BIT(9) : 0) | (ispunct(c) ? BIT(10) : 0) | (isalnum(c) ? BIT(11) : 0));
        g_upper[c + 128] = (int16_t)toupper(c);
    }
}
