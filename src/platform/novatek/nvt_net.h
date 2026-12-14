/* SPDX-License-Identifier: GPL-3.0-or-later */
/* nvt_net.h — networks on the Novatek CNN engine (NA51103): a .nvtm from
 * OpenIPC/nvtnpu-models (its FORMAT.md) loaded into one HDAL allocation,
 * its program relocated, and run through open_kdrv_ai's user link-list
 * commands on /dev/nvt_ai_module0 (OpenIPC/opennovatek#28).
 *
 * Several networks may be loaded (the detector's, the plate reader's
 * three); the engine is opened once and every run is serialised by the
 * caller (nvt_detect.c's look lock). */
#ifndef NVT_NET_H
#define NVT_NET_H

#include <stdint.h>

#include "hdal.h"

#define NVT_NET_MAX_T 16

/* Tensor flags (FORMAT.md): the network's input; signed elements (an
 * input: int8 pixel - 128); planar uint8 R, G, B in the engine's image
 * mode; with signed, the input's planes are Y, U, V. */
enum { NVT_T_INPUT = 1, NVT_T_SIGNED = 2, NVT_T_IMAGE = 4, NVT_T_YUV = 8 };

/* The engines a link list can run on. */
enum { NVT_ENG_CNN = 0, NVT_ENG_NUE2 = 2 };

typedef struct {
    char     name[33];
    uint32_t off;                   /* in the arena */
    unsigned c, h, w, bytes, flags;
    float    scale;
} nvt_tensor_t;

typedef struct {
    int            nt;
    nvt_tensor_t   t[NVT_NET_MAX_T];
    uint32_t       arena, prog_off, prog_size;
    UINTPTR        pa;
    uint8_t       *va;              /* cached: what the CPU writes (cleaned before a run) */
    const uint8_t *va_nc;           /* uncached: what the engines wrote, where it cannot be invalidated */
    const uint8_t *ov;              /* where the outputs are read: va once invalidated, else va_nc */
    uint32_t       size;            /* the allocation: the arena, then `tail` bytes */
    uint32_t       tail_off;        /* room the caller asked for past the arena (64-aligned) */
    uint32_t       out_lo, out_hi;  /* the outputs' span in the arena, whole cache lines */
} nvt_net_t;

/* `path` into one HDAL allocation named `who`, with `tail` bytes of the
 * caller's past the arena (the detector keeps its NUE2 list there), the
 * program relocated, the whole flushed out to memory. Only a regular file
 * whose NVTM v1 header and arena account for its length is read at all
 * (a models directory may be a user's or a share). 0, or -1 saying why on
 * stderr, nothing held. */
int  nvt_net_load(const char *path, uint32_t tail, const char *who, nvt_net_t *n);
void nvt_net_free(nvt_net_t *n);

/* The first tensor with all of `flags` set; -1 none. */
int  nvt_net_find(const nvt_net_t *n, unsigned flags);
/* The tensor named `name`; -1 none. */
int  nvt_net_named(const nvt_net_t *n, const char *name);

static inline uint8_t *nvt_net_in(const nvt_net_t *n, int i) { return n->va + n->t[i].off; }
/* Output `i`, as the last nvt_net_outputs (or nvt_net_run) left it readable. */
static inline const void *nvt_net_out(const nvt_net_t *n, int i) { return n->ov + n->t[i].off; }

/* After a run, the outputs made readable: through the cached mapping with
 * their lines invalidated (an uncached read is slow on these CPUs:
 * NA51068's Cortex-A9 takes 0.35 us an int16, 13 ms for the detector's
 * class maps alone, the YOLO decode 1.1 ms from cached memory), else
 * through the uncached one. The base the tensors' offsets add to. */
const uint8_t *nvt_net_outputs(nvt_net_t *n);

/* The engine, opened once, its map the identity from 0 (the programs'
 * addresses are physical, every network's allocation wherever HDAL put
 * it). 0, or -1 saying why. */
int  nvt_engine_open(void);
int  nvt_engine_is_open(void);
void nvt_engine_close(void);

/* One link list on engine `eng` from `prog_pa`; blocks till its end (1 s
 * at most). 0, -1. */
int  nvt_engine_run(uint32_t eng, uint32_t prog_pa, uint32_t prog_size);

/* One run of the whole network on the CNN: its inputs (written by the CPU
 * through va) cleaned out to memory first, its outputs made readable
 * after (nvt_net_outputs). 0, -1. */
int  nvt_net_run(nvt_net_t *n);

#endif /* NVT_NET_H */
