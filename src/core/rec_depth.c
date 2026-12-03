/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rec_depth.c — the days of video the disks keep at today's rates
 * (rec_depth.h). */
#include "rec_depth.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "channel.h"
#include "config.h"

/* What a stream of `bps` bytes/s takes of a pool a day: with blocks by
 * time each block is a chunk taken whole, so at least a chunk per
 * block_s. */
static uint64_t disk_day(uint64_t bps, unsigned block_s, uint32_t chunk)
{
    if (!bps) return 0;
    if (block_s && chunk && (uint64_t)chunk > bps * block_s) bps = ((uint64_t)chunk + block_s - 1) / block_s;
    return bps * 86400;
}

void rec_depth_calc(rec_depth_t *d)
{
    d->bytes_day = 0;
    for (int i = 0; i < d->n_ch; ++i) {
        rec_depth_ch_t *c = &d->ch[i];
        c->bytes_day = 0;
        for (int s = 0; s < REC_STREAMS; ++s)
            if (c->rec[s]) c->bytes_day += (uint64_t)c->kbps[s] * 125 * 86400;
        d->bytes_day += c->bytes_day;
    }
    for (int k = 0; k < d->n_groups; ++k) {
        rec_depth_grp_t *g = &d->g[k];
        g->bytes_day = g->disk_day = 0;
        g->days = 0;
        for (int i = 0; i < d->n_ch; ++i) {
            const rec_depth_ch_t *c = &d->ch[i];
            if (c->ch < 1 || c->ch > REC_CAMS || !(g->cams >> (c->ch - 1) & 1)) continue;
            g->bytes_day += c->bytes_day;
            for (int s = 0; s < REC_STREAMS; ++s)
                if (c->rec[s]) g->disk_day += disk_day((uint64_t)c->kbps[s] * 125, d->block_s, g->chunk_bytes);
        }
        if (g->size && g->disk_day) g->days = (double)g->size / (double)g->disk_day;
    }
}

void rec_depth_now(rec_depth_t *d)
{
    memset(d, 0, sizeof *d);
    vigil_config_t *c = malloc(sizeof *c);
    if (c) {
        config_get(c);
        if (!strcmp(c->record.block, "time") && c->record.block_min > 0) d->block_s = (unsigned)c->record.block_min * 60;
        free(c);
    }
    for (int i = 0; i < CHANNEL_MAX && i < REC_CAMS; ++i) {
        channel_status_t st;
        channels_status(i, &st);
        /* Asked for: a state other than none, or Record Mode's Stop. */
        int rec_main = st.rec_state[0] && strcmp(st.rec_state, "stopped") != 0;
        int rec_sub = st.sub_rec_state[0] && strcmp(st.sub_rec_state, "stopped") != 0;
        if (!st.configured || (!rec_main && !rec_sub)) continue;
        rec_depth_ch_t *o = &d->ch[d->n_ch++];
        o->ch = i + 1;
        snprintf(o->name, sizeof o->name, "%.31s", st.name);
        o->rec[0] = rec_main;
        o->rec[1] = rec_sub;
        o->kbps[0] = st.main_kbps_avg;
        o->kbps[1] = st.sub_kbps_avg;
    }
    rec_target_status_t *ts = calloc(REC_TARGETS, sizeof *ts);
    rec_group_status_t gs[REC_GROUPS];
    int nt = ts ? rec_store_targets(ts, REC_TARGETS) : 0, ng = rec_store_groups(gs, REC_GROUPS);
    for (int k = 0; k < ng; ++k) {
        rec_depth_grp_t *g = &d->g[d->n_groups++];
        snprintf(g->name, sizeof g->name, "%.23s", gs[k].name);
        g->redundant = gs[k].redundant;
        g->cams = gs[k].cams;
        for (int t = 0; t < nt; ++t) {
            if (!(gs[k].targets >> t & 1) || !ts[t].pool_id || ts[t].state == RP_OFFLINE) continue;
            uint64_t n = ts[t].want > ts[t].chunks ? ts[t].want : ts[t].chunks;
            g->size += n * ((uint64_t)ts[t].chunk_mb << 20);
            if (!g->chunk_bytes) g->chunk_bytes = ts[t].chunk_mb << 20;
        }
    }
    free(ts);
    rec_depth_calc(d);
}
