/* SPDX-License-Identifier: GPL-3.0-or-later */
/* nvt_mem.c — vigild's own blocks of HDAL's user pool (nvt_hal.h,
 * nvt_mem_*), given back by the next vigild when this one could not.
 *
 * hd_common_mem_alloc takes a block of the user pool's media-system
 * pool, which the kernel keeps until hd_common_mem_free: a vigild that
 * ends without freeing them (killed by the init script's stop after
 * ten seconds of a slow disk, by the OOM killer, a crash) leaves them
 * taken until the board reboots, and the next vigild then finds no room
 * for the TV output's ring or the detection model (an NT98321's TV out
 * went dark after such a restart: "TV out: no 4579328 bytes of HDAL
 * memory", and its detection model could not load either). So each
 * block is written down in a file in /var/run (RAM: gone at a reboot,
 * with the blocks), and the next vigild frees what is still listed
 * before it allocates. The pools stay laid out across vigilds of one
 * boot (hal_novatek.c pools_init), so a listed address is still the
 * same pool's. */
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "hdal.h"
#include "nvt_hal.h"

#define BLOCKS_FILE "/var/run/vigild.hdal-blocks"
#define BLOCKS_MAX  32

typedef struct {
    unsigned long pa;
    unsigned      size;
} blk_t;

static blk_t g_b[BLOCKS_MAX];
static int   g_n;

static void save(void)
{
    char tmp[64];
    snprintf(tmp, sizeof tmp, "%s.new", BLOCKS_FILE);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    for (int i = 0; i < g_n; ++i) fprintf(f, "%lx %u\n", g_b[i].pa, g_b[i].size);
    if (fclose(f) == 0) rename(tmp, BLOCKS_FILE);
    else unlink(tmp);
}

void nvt_mem_reclaim(void)
{
    FILE *f = fopen(BLOCKS_FILE, "r");
    if (!f) return;
    unsigned long pa;
    unsigned size, n = 0, kb = 0;
    while (fscanf(f, "%lx %u", &pa, &size) == 2) {
        if (!pa || !size) continue;
        /* hd_common_mem_free unmaps what it is given: a mapping of our own */
        void *va = hd_common_mem_mmap(HD_COMMON_MEM_MEM_TYPE_NONCACHE, (UINTPTR)pa, size);
        if (va && hd_common_mem_free((UINTPTR)pa, va) == HD_OK) {
            ++n;
            kb += size >> 10;
        }
    }
    fclose(f);
    unlink(BLOCKS_FILE);
    if (n)
        fprintf(stderr, "novatek: %u block(s), %u KiB, of HDAL's user pool a vigild before this one left taken: "
                        "given back\n", n, kb);
}

int nvt_mem_alloc(const char *who, UINTPTR *pa, void **va, unsigned size)
{
    if (hd_common_mem_alloc((CHAR *)who, pa, va, size, DDR_ID0) != HD_OK || !*va) return -1;
    if (g_n < BLOCKS_MAX) {
        g_b[g_n++] = (blk_t){ (unsigned long)*pa, size };
        save();
    }
    return 0;
}

void nvt_mem_free(UINTPTR pa, void *va)
{
    hd_common_mem_free(pa, va);
    for (int i = 0; i < g_n; ++i)
        if (g_b[i].pa == (unsigned long)pa) {
            g_b[i] = g_b[--g_n];
            save();
            break;
        }
}
