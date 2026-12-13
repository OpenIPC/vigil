/* SPDX-License-Identifier: GPL-3.0-or-later */
/* nvt_net.c — networks on the Novatek CNN engine (nvt_net.h). A .nvtm is
 * the engine's own link-list program, the weights it reads and where its
 * input and outputs are: loading one is copying its blobs into an HDAL
 * allocation and turning the program's arena offsets into physical
 * addresses; running it is one link list on the CNN, the whole network in
 * one go. No part of the vendor's AI user-space stack is involved. */
#define _GNU_SOURCE
#include "nvt_net.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

/* ---- the engine's user link-list commands (opennovatek kflow_ai_net_abi.h) ---- */

#define AI_IOC_OPEN         _IOWR('M', 7, uint32_t)
#define AI_IOC_SET_MODE     _IOWR('M', 10, uint32_t)
#define AI_IOC_SET_LL       _IOWR('M', 12, uint32_t)
#define AI_IOC_TRIGGER      _IOWR('M', 16, uint32_t)
#define AI_IOC_SET_MAP_ADDR _IOWR('M', 19, uint32_t)
#define AI_IOC_ENG_INIT     _IOWR('M', 21, uint32_t)

typedef struct { uint32_t user_pa, user_va, kerl_pa, kerl_va, net_id; } ai_map_t;
typedef struct { uint32_t mode, engine, net_id; } ai_mode_t;
typedef struct { uint32_t mode, parm_addr, parm_size, eng; } ai_head_t;
typedef struct { uint32_t p_head, head_cnt, engine, net_id; } ai_ll32_t;
typedef struct { unsigned long long p_head; uint32_t head_cnt, engine, net_id, pad; } ai_ll64_t;
typedef struct { uint32_t is_nonblock, time_out_ms, is_isr_trigger, engine, net_id; } ai_trig_t;

/* A YOLOv8n arena is 7.8 MB, the plate recognizer's 5.1 MB: far past that
 * a file is not one (and the sizes below must not wrap). */
#define ARENA_MAX (64u << 20)
/* A file's most for its arena: the arena's contents and a relocation word
 * per 4 bytes of it, the tensors' table and headers besides. */
#define FILE_MAX(arena) (2ull * (arena) + (64u << 10))

static int g_fd = -1;

static uint32_t rd32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

void nvt_net_free(nvt_net_t *n)
{
    if (!n) return;
    if (n->va_nc) hd_common_mem_munmap((void *)n->va_nc, n->size);
    if (n->va) hd_common_mem_free(n->pa, n->va);
    memset(n, 0, sizeof *n);
}

int nvt_net_load(const char *path, uint32_t tail, const char *who, nvt_net_t *n)
{
    memset(n, 0, sizeof *n);
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    /* a plain file whose header is an NVTM v1's and whose length its arena
     * can account for, before its length is allocated: whatever else lies
     * in a models directory is refused without reading it all */
    struct stat st;
    uint8_t hd[32];
    if (fstat(fileno(f), &st) < 0 || !S_ISREG(st.st_mode) || st.st_size <= 32 || fread(hd, 1, 32, f) != 32 ||
        memcmp(hd, "NVTM", 4) || rd32(hd + 4) != 1) {
        fprintf(stderr, "novatek: %s: not an NVTM v1 file\n", path);
        fclose(f);
        return -1;
    }
    if (!rd32(hd + 8) || rd32(hd + 8) > ARENA_MAX || (unsigned long long)st.st_size > FILE_MAX(rd32(hd + 8))) {
        fprintf(stderr, "novatek: %s: %lld bytes, an arena of %u: refused\n", path, (long long)st.st_size,
                rd32(hd + 8));
        fclose(f);
        return -1;
    }
    size_t len = (size_t)st.st_size;
    uint8_t *m = malloc(len);
    if (!m || fseek(f, 0, SEEK_SET) != 0 || fread(m, 1, len, f) != len) {
        fclose(f);
        free(m);
        return -1;
    }
    fclose(f);
    int rc = -1;
    n->arena = rd32(m + 8), n->prog_off = rd32(m + 12), n->prog_size = rd32(m + 16);
    if (!n->arena || n->arena > ARENA_MAX || (uint64_t)n->prog_off + n->prog_size > n->arena) {
        fprintf(stderr, "novatek: %s: arena of %u bytes refused\n", path, n->arena);
        goto out;
    }
    uint32_t nt = rd32(m + 20), nb = rd32(m + 24), nr = rd32(m + 28);
    if (!nt || nt > NVT_NET_MAX_T) {
        fprintf(stderr, "novatek: %s: %u tensors refused\n", path, nt);
        goto out;
    }
    size_t o = 32;
    for (uint32_t i = 0; i < nt; ++i, o += 48) {
        if (o + 48 > len) goto out;
        nvt_tensor_t *t = &n->t[i];
        memcpy(t->name, m + o, 32);
        t->name[32] = 0;
        t->off = rd32(m + o + 32);
        t->c = m[o + 36] | m[o + 37] << 8;
        t->h = m[o + 38] | m[o + 39] << 8;
        t->w = m[o + 40] | m[o + 41] << 8;
        t->bytes = m[o + 42];
        t->flags = m[o + 43];
        memcpy(&t->scale, m + o + 44, 4);
        if ((t->bytes != 1 && t->bytes != 2) || (uint64_t)t->off + (uint64_t)t->c * t->h * t->w * t->bytes > n->arena)
            goto out;
    }
    n->nt = (int)nt;
    n->out_lo = n->arena, n->out_hi = 0;
    for (int i = 0; i < n->nt; ++i) {
        const nvt_tensor_t *t = &n->t[i];
        if (t->flags & NVT_T_INPUT) continue;
        uint32_t end = t->off + t->c * t->h * t->w * t->bytes;
        if (t->off < n->out_lo) n->out_lo = t->off;
        if (end > n->out_hi) n->out_hi = end;
    }
    /* the arena's lines around them hold nothing the CPU wrote since its
     * flush, so the span is widened to whole lines */
    n->out_lo &= ~63u;
    n->out_hi = (n->out_hi + 63u) & ~63u;
    n->tail_off = (n->arena + 63u) & ~63u;
    n->size = (n->tail_off + tail + 4095u) & ~4095u;
    void *va = NULL;
    if (hd_common_mem_alloc((char *)who, &n->pa, &va, n->size, DDR_ID0) != HD_OK || !va) {
        fprintf(stderr, "novatek: no %u bytes of HDAL memory for %s\n", n->size, path);
        goto out;
    }
    if ((uint64_t)n->pa + n->size > 0x100000000ull) {
        /* the relocations and the engines' list addresses are 32-bit */
        fprintf(stderr, "novatek: %s: its memory is above 4 GiB\n", path);
        hd_common_mem_free(n->pa, va);
        goto out;
    }
    n->va = va;
    memset(n->va, 0, n->size);
    for (uint32_t i = 0; i < nb; ++i) {
        if (o + 8 > len) goto bad;
        uint32_t off = rd32(m + o), sz = rd32(m + o + 4);
        o += 8;
        if (o + sz > len || (uint64_t)off + sz > n->arena) goto bad;
        memcpy(n->va + off, m + o, sz);
        o += (sz + 3) & ~3u;
    }
    for (uint32_t i = 0; i < nr; ++i, o += 4) {
        if (o + 4 > len) goto bad;
        uint32_t e = rd32(m + o), off = e & 0x7fffffff;
        if ((uint64_t)off + 8 > n->arena) goto bad;
        if (e & 0x80000000u) {          /* a jump: its address at bit 8 of the 64-bit command */
            uint64_t v;
            memcpy(&v, n->va + off, 8);
            v += (uint64_t)n->pa << 8;
            memcpy(n->va + off, &v, 8);
        } else {                        /* an update: the low word is the address */
            uint32_t v;
            memcpy(&v, n->va + off, 4);
            v += (uint32_t)n->pa;
            memcpy(n->va + off, &v, 4);
        }
    }
    hd_common_mem_flush_cache(n->va, n->size);
    n->va_nc = hd_common_mem_mmap(HD_COMMON_MEM_MEM_TYPE_NONCACHE, n->pa, n->size);
    if (!n->va_nc) {
        fprintf(stderr, "novatek: no uncached mapping of %s's memory\n", path);
        goto bad;
    }
    n->ov = n->va_nc;
    rc = 0;
    goto out;
bad:
    nvt_net_free(n);
out:
    free(m);
    return rc;
}

int nvt_net_find(const nvt_net_t *n, unsigned flags)
{
    for (int i = 0; i < n->nt; ++i)
        if ((n->t[i].flags & flags) == flags) return i;
    return -1;
}

int nvt_net_named(const nvt_net_t *n, const char *name)
{
    for (int i = 0; i < n->nt; ++i)
        if (!strcmp(n->t[i].name, name)) return i;
    return -1;
}

int nvt_engine_is_open(void) { return g_fd >= 0; }

int nvt_engine_open(void)
{
    if (g_fd >= 0) return 0;
    int fd = open("/dev/nvt_ai_module0", O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "novatek: /dev/nvt_ai_module0: %s\n", strerror(errno));
        return -1;
    }
    /* the programs' addresses are physical (relocated); the heads' go
     * through this mapping, the identity from 0: open_kdrv_ai refuses a head
     * below the mapping's start, and each network is an HDAL allocation of
     * its own, which may lie below the first's (measured on an NT98332: a
     * second network failed every run with EINVAL until this) */
    ai_map_t map = { 0, 0, 0, 0, 0 };
    uint32_t eng = NVT_ENG_CNN;
    if (ioctl(fd, AI_IOC_SET_MAP_ADDR, &map) || ioctl(fd, AI_IOC_ENG_INIT, &eng) || ioctl(fd, AI_IOC_OPEN, &eng)) {
        fprintf(stderr, "novatek: the engine's link-list commands: %s (open_kdrv_ai with them, "
                        "OpenIPC/opennovatek#28)\n", strerror(errno));
        close(fd);
        return -1;
    }
    g_fd = fd;
    return 0;
}

void nvt_engine_close(void)
{
    if (g_fd >= 0) close(g_fd);
    g_fd = -1;
}

int nvt_engine_run(uint32_t eng, uint32_t prog_pa, uint32_t prog_size)
{
    if (g_fd < 0) return -1;
    ai_mode_t mode = { 1, eng, 0 };
    ai_head_t head = { 1, prog_pa, prog_size, eng };
    ai_trig_t trig = { 0, 1000, 0, eng, 0 };
    int r;
    if (sizeof(void *) == 8) {
        ai_ll64_t ll = { (uintptr_t)&head, 1, eng, 0, 0 };
        r = ioctl(g_fd, AI_IOC_SET_MODE, &mode) || ioctl(g_fd, AI_IOC_SET_LL, &ll);
    } else {
        ai_ll32_t ll = { (uint32_t)(uintptr_t)&head, 1, eng, 0 };
        r = ioctl(g_fd, AI_IOC_SET_MODE, &mode) || ioctl(g_fd, AI_IOC_SET_LL, &ll);
    }
    if (r || ioctl(g_fd, AI_IOC_TRIGGER, &trig)) return -1;
    return 0;
}

int nvt_net_run(nvt_net_t *n)
{
    /* what the CPU wrote through the cached mapping, out to memory for the
     * engine; the outputs made readable after it (nvt_net_outputs) */
    for (int i = 0; i < n->nt; ++i)
        if (n->t[i].flags & NVT_T_INPUT)
            hd_common_mem_flush_cache(n->va + n->t[i].off, n->t[i].c * n->t[i].h * n->t[i].w * n->t[i].bytes);
    if (nvt_engine_run(NVT_ENG_CNN, (uint32_t)n->pa + n->prog_off, n->prog_size) < 0) return -1;
    nvt_net_outputs(n);
    return 0;
}

const uint8_t *nvt_net_outputs(nvt_net_t *n)
{
    if (n->va && n->out_hi > n->out_lo &&
        hd_common_mem_cache_sync(n->va + n->out_lo, n->out_hi - n->out_lo, HD_COMMON_MEM_DMA_FROM_DEVICE) == HD_OK)
        n->ov = n->va;
    else
        n->ov = n->va_nc;
    return n->ov;
}
