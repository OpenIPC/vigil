/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_play_bridge.c — PLAYBACK's source (ui_play.h) on the core: the
 * recording store's queries, a player (playback.h) into the platform's
 * decoders, which the live view lends it (channels_lend), and the
 * snapshots' worker for a still of what it shows.
 *
 * The UI thread never reads the disk: the days come from the chunk table
 * in RAM; a day's spans (which may read fragment tables) and events (the
 * event log) are read by a thread of this file, and the video by the
 * player's reader. Both run at the lowest best-effort I/O priority, below
 * the recording's writer (docs/recording.md, "Sessions").
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "schema.h"
#include "ai_events.h"
#include "ai_img.h"
#include "aspect.h"
#include "audio_fmt.h"
#include "audio_out.h"
#include "channel.h"
#include "hal.h"
#include "hal_decoder.h"
#include "hal_display.h"
#include "log.h"
#include "lost_job.h"
#include "mp4.h"
#include "nvr_budget.h"
#include "plate.h"
#include "playback.h"
#include "rec_read.h"
#include "rec_store.h"
#include "snapshot.h"
#include "sps.h"
#include "ui_ai_bridge.h"
#include "ui_play_bridge.h"
#include "vg_thread.h"

_Static_assert(UI_PLAY_MAX == PLAY_TRACKS, "the page's cameras are the player's tracks");
_Static_assert(PLAY_TRACKS == CHANNEL_MAX, "every channel plays");
_Static_assert(UI_PLAY_Q == PLAY_Q, "speeds in the same quarters");
_Static_assert((int)UI_PLAY_T_NODEC == (int)PLAY_T_NODEC && (int)UI_PLAY_T_NONE == (int)PLAY_T_NONE &&
                   (int)UI_PLAY_T_OFFLINE == (int)PLAY_T_OFFLINE,
               "the tracks' states in the same order");

#define SNAP_REDECODE_MS 400            /* a paused picture decoded again while a still waits */
#define SNAP_WAIT_MS     4000

static rec_pool_t *(*g_pool)(void) = rec_store_pool;
static uint64_t (*g_now)(void *) = NULL;
static play_t      *g_play;
static play_track_t g_tr[PLAY_TRACKS];
static int          g_n;
static int          g_lent;
/* The platform's channel (decoder and display window) each slot plays
 * on: slot i on channel i for the page; a tile's quick playback
 * (start_in_tile) plays slot 0 on that camera's own channel, the other
 * tiles staying live. */
static int          g_hw[PLAY_TRACKS];     /* hw_identity's; slot i on channel i */
static int          g_quick;            /* the slots are a tile's quick playback */
static ui_rect_t    g_tiles[PLAY_TRACKS];
static int          g_n_tiles;
static volatile long long g_pos_hint;   /* the clock, for a sub-stream's shape */
static int          g_snap_id;
static long long    g_snap_next, g_snap_until;

static long long mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Below the writer: the lowest best-effort priority (ioprio_set, the
 * calling thread). */
static void io_low(void *user)
{
    (void)user;
#ifdef SYS_ioprio_set
    if (syscall(SYS_ioprio_set, 1 /* IOPRIO_WHO_PROCESS: this thread */, 0, 2 << 13 | 7 /* BE, 7 */) < 0)
        vg_log("playback: cannot lower its I/O priority");
#endif
}

/* The store's view over every target (rec_store_pool), or the tests'
 * pool: rec_read.h's queries check what is mounted themselves; nothing
 * here reads a pool's table. */
static rec_pool_t *pool_now(void) { return g_pool(); }

/* ---- the player's decoders: the HAL's, on the channels lent ---------------------------- */

/* A sub-stream is shown at its camera's shape (aspect.h): the main
 * stream's, from its recording holding the clock, else the next one
 * within a day (the sub-stream is often kept longer); as the web's
 * player has it (api_rec.c, rec_shape). */
static int main_shape(int cam, vg_stream_info_t *si)
{
    rec_pool_t *p = pool_now();
    rec_plan_t pl;
    uint64_t at = g_pos_hint > 0 ? (uint64_t)g_pos_hint * 1000 : 0;
    if (!p) return -1;
    memset(&pl, 0, sizeof pl);
    if (rec_q_plan(p, cam, 0, at, at + 1000000, 1, 0, &pl) < 0 || !pl.n) {
        rec_plan_free(&pl);
        if (rec_q_plan(p, cam, 0, at, at + 86400ull * 1000000, 1, 1, &pl) < 0) return -1;
    }
    if (!pl.init) {
        rec_plan_free(&pl);
        return -1;
    }
    mp4_track_t t;
    int sps = 0, rc = -1;
    if (mp4_init_track(pl.init, pl.init_len, &t) == 0) {
        sps = t.codec == VG_CODEC_H265 ? 1 : 0;
        rc = sps_parse(t.codec, t.ps[sps], t.ps_len[sps], si);
    }
    rec_plan_free(&pl);
    return rc;
}

/* Each slot's decoder as the player last opened it. The player closes
 * its decoders when it stops, which a change of cameras does; a decoder
 * is made again only when the stream needs another (on the SSR621Q a new
 * decoder takes a moment, and in emulation seconds), so a closed one is
 * kept until the page closes or the slot is no longer used. */
static struct {
    int              open, parked;
    vg_codec_t       codec;
    vg_stream_info_t si;
} g_dec[PLAY_TRACKS];

static void dec_release(int slot)
{
    if (g_dec[slot].open) hal_dec_close(g_hw[slot]);
    memset(&g_dec[slot], 0, sizeof g_dec[slot]);
}

static int dec_open(void *u, int slot, vg_codec_t codec, const vg_stream_info_t *si, int sub)
{
    (void)u;
    vg_aspect_t how = channels_aspect();
    vg_stream_info_t m;
    int have_main = sub && slot < g_n && main_shape(g_tr[slot].cam, &m) == 0;
    vg_ratio_t a = { 0, 0 };
    if (how != VG_ASPECT_STRETCH) a = aspect_of_camera(si, sub, have_main ? &m : NULL);
    hal_display_set_aspect(g_hw[slot], a.w, a.h, how);
    if (g_dec[slot].open && g_dec[slot].codec == codec && g_dec[slot].si.width == si->width &&
        g_dec[slot].si.height == si->height && g_dec[slot].si.refs >= si->refs) {
        g_dec[slot].parked = 0;             /* the same shape: the next keyframe starts it */
        return 0;
    }
    int rc = hal_dec_open(g_hw[slot], codec, si);
    if (rc < 0) hal_dec_close(g_hw[slot]);  /* whatever the platform left, as channel.c does */
    g_dec[slot].open = rc == 0;
    g_dec[slot].parked = 0;
    g_dec[slot].codec = codec;
    g_dec[slot].si = *si;
    vg_log("playback: slot %d: CAM%d %s %s %ux%u%s", slot, slot < g_n ? g_tr[slot].cam : 0, sub ? "sub" : "main",
           vg_codec_name(codec), si->width, si->height, rc < 0 ? ": no decoder" : "");
    return rc;
}

static int dec_send(void *u, int slot, const vg_au_t *au)
{
    (void)u;
    return hal_dec_send(g_hw[slot], au);
}
static void dec_close(void *u, int slot)
{
    (void)u;
    g_dec[slot].parked = 1;
}

/* The sound: one track's (the page's choice) to the HDMI output in place
 * of whatever camera was heard, which is heard again when the page
 * closes (audio_out.h: one sound at a time). */
static int g_audio_slot = -1;           /* read by the feeder */
static int g_audio_prev = -2;           /* the camera heard before (-2: not taken) */

static void dec_audio(void *u, int slot, const vg_audio_t *a)
{
    (void)u;
    if (slot != __atomic_load_n(&g_audio_slot, __ATOMIC_SEQ_CST)) return;
    if (a) audio_out_push(a);
    else audio_out_feed_break();
}

static void audio_to(int slot)
{
    __atomic_store_n(&g_audio_slot, slot, __ATOMIC_SEQ_CST);
    if (slot >= 0 && g_audio_prev == -2) g_audio_prev = audio_out_selected();
    if (slot >= 0) audio_out_feed(g_tr[slot].cam - 1);
    else if (g_audio_prev != -2) audio_out_feed(-1);
}

static void audio_back(void)
{
    __atomic_store_n(&g_audio_slot, -1, __ATOMIC_SEQ_CST);
    if (g_audio_prev != -2) audio_out_select(g_audio_prev);
    g_audio_prev = -2;
}

static play_ops_t ops(void)
{
    return (play_ops_t){ dec_open, dec_send, dec_close, g_now, io_low, dec_audio, NULL };
}

/* ---- the live view's decoders ---------------------------------------------------------- */

/* The page's slots: the live view's channels, each a decoder and a
 * window, as many as the platform has (and the player plays). */
static int slots_max(void)
{
    int n = hal_caps()->max_channels ? hal_caps()->max_channels : 4;
    return n > PLAY_TRACKS ? PLAY_TRACKS : n;
}

static uint64_t lend_mask(void)
{
    int n = slots_max();
    return n >= 64 ? ~0ull : (1ull << n) - 1;
}

static void hw_identity(void)
{
    for (int i = 0; i < PLAY_TRACKS; ++i) g_hw[i] = i;
}

/* The slots in use: every one for the page, the first for a tile. */
static int slots_used(void) { return g_quick ? 1 : slots_max(); }

static void tiles_apply(void)
{
    if (!hal_caps()->display) return;
    for (int i = 0; i < slots_used(); ++i) {
        if (i < g_n_tiles && g_tiles[i].w > 0 && g_tiles[i].h > 0) {
            vg_rect_t r = { g_tiles[i].x, g_tiles[i].y, g_tiles[i].w, g_tiles[i].h };
            hal_display_set_tile(g_hw[i], &r);
        } else {
            hal_display_clear_tile(g_hw[i]);
        }
    }
}

/* The page: the live view off the screen, its first channels' decoders
 * lent. A tile: that channel's alone, the other tiles left as they are
 * (where decoders are scarce the ones on screen keep theirs). */
static void take(void)
{
    if (g_lent) return;
    if (g_quick) {
        channels_lend(1ull << g_hw[0]);
    } else {
        vg_rect_t none[CHANNEL_MAX];
        memset(none, 0, sizeof none);
        channels_set_tiles(none);
        channels_lend(lend_mask());
    }
    g_lent = 1;
}

/* The decoders closed and lent back; the live view puts its pictures
 * where it last placed them (channels_reclaim). */
static void give_back(void)
{
    /* No zoom left on a channel the live view takes back (the page resets
     * its tiles' first; a tile's quick playback has none). */
    if (g_lent && hal_caps()->zoom)
        for (int i = 0; i < slots_used(); ++i) hal_display_set_zoom(g_hw[i], NULL);
    for (int i = 0; i < PLAY_TRACKS; ++i) dec_release(i);
    if (g_lent) {
        if (hal_caps()->display)
            for (int i = 0; i < slots_used(); ++i) hal_display_clear_tile(g_hw[i]);
        channels_reclaim();
        g_lent = 0;
    }
    g_quick = 0;
    g_n_tiles = 0;
    hw_identity();
}

/* ---- the source ------------------------------------------------------------------------ */

static int available(char *why, size_t cap)
{
    if (g_pool != rec_store_pool) {
        if (!pool_now()) snprintf(why, cap, "no recordings");
        return pool_now() != NULL;
    }
    rec_store_status_t st;
    rec_store_status(&st);
    /* Offline: what it held still shows on the timeline ("disk offline"). */
    if (st.state == RP_READY || st.state == RP_READONLY || st.state == RP_OFFLINE) return 1;
    if (st.state == RP_OFF) snprintf(why, cap, "nothing is recorded (no disk set to Record in Disk Manager)");
    else snprintf(why, cap, "the recordings are not there: %s", st.why[0] ? st.why : "the disk is not ready");
    return 0;
}

static int days(uint64_t chs, int stream, int year, int month, uint32_t *mask)
{
    *mask = 0;
    rec_pool_t *p = pool_now();
    if (!p) return -1;
    for (int ch = 0; ch < REC_CAMS; ++ch) {
        if (!(chs >> ch & 1)) continue;
        for (int s = 0; s < REC_STREAMS; ++s) {
            if (stream >= 0 && s != stream) continue;
            uint32_t m = 0;
            if (rec_q_days(p, ch + 1, s, year, month, &m) == 0) *mask |= m;
        }
    }
    return 0;
}

/* A day's spans and events, read on a thread of its own. */
static struct {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    int             up;
    unsigned        want, done;
    int             chs[UI_PLAY_MAX], n;
    long long       from, to;
    ui_play_day_t  *res;
    int             ok;
} Q = { .mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };

/* The events' pictures: the AI page's decoder, a cache of PLAYBACK's own
 * (the AI page may be under it, showing its own). */
static int play_picture(const char *key, int max_w, int max_h, ui_pic_t *out)
{
    return ui_ai_picture(UI_AI_PICS_PLAY, key, max_w, max_h, out);
}

static void play_pictures_drop(void) { ui_ai_pictures_drop(UI_AI_PICS_PLAY); }

/* The tracks' kinds (ui_play.h's UI_PLAY_K_*, docs/ui.md): what the
 * camera found is motion (line and field rules too), a vehicle (a plate
 * read too), a person (a face too) or an animal; the rest, the alarm
 * input, video loss, tamper, other alarms and the recorder's disk, an
 * alarm. */
static int kind_of(int type)
{
    switch (type) {
    case REC_EV_MOTION:
    case REC_EV_LINE:
    case REC_EV_INTRUSION: return UI_PLAY_K_MOTION;
    case REC_EV_VEHICLE:
    case REC_EV_PLATE: return UI_PLAY_K_VEHICLE;
    case REC_EV_HUMAN:
    case REC_EV_FACE: return UI_PLAY_K_HUMAN;
    case REC_EV_ANIMAL: return UI_PLAY_K_ANIMAL;
    case REC_EV_LOITER: return UI_PLAY_K_HUMAN;     /* someone (or a vehicle) staying: the people's track */
    default: return UI_PLAY_K_ALARM;
    }
}

static int day_read(const int *chs, int n, long long from, long long to, ui_play_day_t *d)
{
    /* the header and the cameras asked for: the rest of it untouched */
    memset(d, 0, offsetof(ui_play_day_t, cam));
    rec_pool_t *p = pool_now();
    if (!p) return -1;
    uint64_t a = (uint64_t)from * 1000, b = (uint64_t)to * 1000;
    d->n_ch = n;
    for (int k = 0; k < n; ++k) {
        d->ch[k] = chs[k];
        d->cam[k].n_spans[0] = d->cam[k].n_spans[1] = d->cam[k].n_segs[0] = d->cam[k].n_segs[1] = 0;
        for (int s = 0; s < 2; ++s) {
            rec_span_t *sp;
            int m = rec_q_spans(p, chs[k] + 1, s, a, b, &sp);
            for (int i = 0; i < m && i < UI_PLAY_SPANS; ++i)
                d->cam[k].spans[s][i] = (ui_play_span_t){ (long long)(sp[i].from_us / 1000), (long long)(sp[i].to_us / 1000) };
            d->cam[k].n_spans[s] = m < 0 ? 0 : m < UI_PLAY_SPANS ? m : UI_PLAY_SPANS;
            free(sp);
            rec_seg_t *sg;
            m = rec_q_segments(p, chs[k] + 1, s, a, b, &sg);
            for (int i = 0; i < m && i < UI_PLAY_SEGS; ++i) {
                unsigned kinds = 0;
                for (int t = 1; t < REC_EV_TYPES && t < 32; ++t)
                    if (sg[i].events >> t & 1) kinds |= 1u << kind_of(t);
                d->cam[k].segs[s][i] = (ui_play_seg_t){ (long long)(sg[i].from_us / 1000), (long long)(sg[i].to_us / 1000),
                                                    sg[i].bytes, sg[i].event, kinds };
            }
            d->cam[k].n_segs[s] = m < 0 ? 0 : m < UI_PLAY_SEGS ? m : UI_PLAY_SEGS;
            free(sg);
        }
    }
    rec_event_t *ev;
    int m = rec_q_events(p, 0, 0, a, b, 0, 100000, &ev);
    /* The cameras' detections, to be given their pictures (ai_img.h). */
    ai_event_t *ai = calloc(UI_PLAY_EVENTS, sizeof *ai);
    int *at = calloc(UI_PLAY_EVENTS, sizeof *at), n_ai = 0;
    for (int i = 0; i < m && d->n_events < UI_PLAY_EVENTS; ++i) {
        int ch = ev[i].cam ? ev[i].cam - 1 : -1, mine = ch < 0;
        for (int k = 0; k < n; ++k) mine |= chs[k] == ch;
        if (!mine || ev[i].type < 1) continue;
        /* A plate read is its vehicle's moment on the timeline. */
        int plate = ev[i].type == REC_EV_PLATE;
        int type = plate ? REC_EV_VEHICLE - 1 : ev[i].type - 1;
        d->ev[d->n_events] = (ui_play_event_t){ .t_ms = (long long)(ev[i].time_us / 1000),
                                                .dur_ms = (int)ev[i].dur_ms,
                                                .ch = ch,
                                                .type = type,
                                                .kind = kind_of(ev[i].type),
                                                .plate = plate };
        int t = ev[i].type;
        if (ai && at && ch >= 0 && (plate || t == REC_EV_HUMAN || t == REC_EV_FACE || t == REC_EV_VEHICLE)) {
            ai_event_t *e = &ai[n_ai];
            e->time = (time_t)(ev[i].time_us / 1000000);
            e->dur_ms = ev[i].dur_ms;
            e->cam = ch + 1;
            e->type = t;
            rec_plate_t pl;
            if (plate && rec_q_plate_of(p, &ev[i], &pl) == 0) {
                snprintf(e->plate, sizeof e->plate, "%s", pl.text);
                schema_clean_text(pl.text, d->ev[d->n_events].text, sizeof d->ev[d->n_events].text);
            }
            at[n_ai++] = d->n_events;
        }
        ++d->n_events;
    }
    free(ev);
    char root[256];
    if (n_ai && ai_img_root(root, sizeof root) == 0) {
        ai_events_images(root, ai, n_ai);
        for (int i = 0; i < n_ai; ++i) {
            d->ev[at[i]].img = ai[i].img;
            d->ev[at[i]].img_pics = ai[i].img_pics;
        }
    }
    free(ai);
    free(at);
    return 0;
}

static void *day_worker(void *arg)
{
    vg_thread_name("play-days");
    (void)arg;
    io_low(NULL);
    ui_play_day_t *d = malloc(sizeof *d);
    pthread_mutex_lock(&Q.mu);
    while (d) {
        while (Q.want == Q.done) pthread_cond_wait(&Q.cv, &Q.mu);
        unsigned id = Q.want;
        int chs[UI_PLAY_MAX], n = Q.n;
        memcpy(chs, Q.chs, sizeof chs);
        long long from = Q.from, to = Q.to;
        pthread_mutex_unlock(&Q.mu);
        int rc = day_read(chs, n, from, to, d);
        pthread_mutex_lock(&Q.mu);
        if (id != Q.want) continue;         /* asked again meanwhile */
        ui_play_day_t *t = Q.res;
        Q.res = d;
        d = t ? t : malloc(sizeof *d);
        Q.ok = rc == 0;
        Q.done = id;
    }
    Q.up = 0;
    pthread_mutex_unlock(&Q.mu);
    return NULL;
}

static unsigned day_query(const int *chs, int n, long long from, long long to)
{
    pthread_mutex_lock(&Q.mu);
    if (!Q.up) {
        pthread_t th;
        Q.up = pthread_create(&th, NULL, day_worker, NULL) == 0;
        if (Q.up) pthread_detach(th);
    }
    if (++Q.want == 0) ++Q.want;
    if (Q.want == Q.done) Q.done = 0;
    Q.n = n < UI_PLAY_MAX ? n : UI_PLAY_MAX;
    memcpy(Q.chs, chs, (size_t)Q.n * sizeof *chs);
    Q.from = from;
    Q.to = to;
    unsigned id = Q.want;
    pthread_cond_signal(&Q.cv);
    pthread_mutex_unlock(&Q.mu);
    return id;
}

static int day_result(unsigned id, ui_play_day_t *out)
{
    pthread_mutex_lock(&Q.mu);
    int rc = id != Q.want || !Q.up ? -1 : Q.done != id ? 0 : Q.ok && Q.res ? 1 : -1;
    if (rc > 0) ui_play_day_copy(out, Q.res);
    pthread_mutex_unlock(&Q.mu);
    return rc;
}

/* The Mode's budget (nvr_play_limits) under the layout this start made,
 * the slots at most. */
static void limits(int *main_n, int *sub_n) { nvr_boot_play_limits(hal_mem_budget(), slots_max(), main_n, sub_n); }

static void tiles(const ui_rect_t *r, int n)
{
    g_n_tiles = n < PLAY_TRACKS ? n : PLAY_TRACKS;
    memcpy(g_tiles, r, (size_t)g_n_tiles * sizeof *r);
    if (g_lent) tiles_apply();
}

static void stop(void);

static int start(const ui_play_track_t *t, int n, long long at_ms, int speed, int paused)
{
    if (n < 1 || n > slots_max()) return -1;
    if (g_quick) stop();                    /* a tile's playback ends before the page's */
    if (!g_play) {
        play_ops_t o = ops();
        g_play = play_new(g_pool, &o);
        if (!g_play) return -1;
    }
    /* What played before stops first: its decoders close before the
     * tiles move. */
    play_stop(g_play);
    take();
    tiles_apply();
    /* The camera heard stays heard if it still plays (in another slot). */
    int heard = g_audio_slot >= 0 && g_audio_slot < g_n ? g_tr[g_audio_slot].cam : 0;
    for (int i = 0; i < n; ++i)
        g_tr[i] = (play_track_t){ t[i].ch + 1, t[i].stream == UI_PLAY_AUTO ? PLAY_AUTO : t[i].stream };
    for (int i = n; i < PLAY_TRACKS; ++i) dec_release(i);       /* slots no longer used */
    g_n = n;
    g_pos_hint = at_ms;
    if (heard) {
        int slot = -1;
        for (int i = 0; i < n; ++i)
            if (g_tr[i].cam == heard) slot = i;
        audio_to(slot);
    }
    return play_start(g_play, g_tr, n, (uint64_t)at_ms * 1000, speed, paused);
}

static void stop(void)
{
    if (g_play) play_stop(g_play);
    g_n = 0;
    g_snap_id = 0;
    audio_back();
    give_back();
}

static int in_tile(void) { return g_quick && g_lent ? g_hw[0] : -1; }

/* Camera `ch`'s recordings in its own live tile `r`, from `at_ms`: its
 * channel's decoder and window lent, the rest of the grid live. */
static int start_in_tile(int ch, int stream, const ui_rect_t *r, long long at_ms)
{
    if (ch < 0 || ch >= CHANNEL_MAX || !r || r->w <= 0 || r->h <= 0) return -1;
    if (!g_play) {
        play_ops_t o = ops();
        g_play = play_new(g_pool, &o);
        if (!g_play) return -1;
    }
    /* Whatever played before (the page, another tile) stops and gives
     * its decoders back first. */
    stop();
    g_quick = 1;
    g_hw[0] = ch;
    g_tiles[0] = *r;
    g_n_tiles = 1;
    take();
    tiles_apply();
    g_tr[0] = (play_track_t){ ch + 1, stream };
    g_n = 1;
    g_pos_hint = at_ms;
    int rc = play_start(g_play, g_tr, 1, (uint64_t)at_ms * 1000, PLAY_Q, 0);
    if (rc < 0) stop();
    return rc;
}

static void seek(long long at_ms)
{
    if (g_play) play_seek(g_play, at_ms > 0 ? (uint64_t)at_ms * 1000 : 0);
}

static void speed(int s)
{
    if (g_play) play_set_speed(g_play, s);
}

static void pause_(int on)
{
    if (g_play) play_pause(g_play, on);
}

static void step(int dir)
{
    if (g_play) play_step(g_play, dir);
}

static void status(ui_play_status_t *st)
{
    memset(st, 0, sizeof *st);
    st->audio_slot = -1;
    if (!g_play) return;
    play_status_t ps;
    play_status(g_play, &ps);
    st->running = ps.running;
    st->paused = ps.paused;
    st->speed = ps.speed;
    st->keyframes = ps.keyframes;
    st->fell_back = ps.fell_back;
    st->rate_keys = ps.rate_keys;
    st->rate_pct = ps.rate_pct;
    st->at_end = ps.at_end;
    st->pos_ms = (long long)(ps.pos_us / 1000);
    st->gap_seq = ps.gap_seq;
    st->gap_to_ms = (long long)(ps.gap_to_us / 1000);
    st->n = ps.n;
    for (int i = 0; i < ps.n && i < UI_PLAY_MAX; ++i) {
        st->t[i].state = (int)ps.t[i].state;
        st->t[i].sub = ps.t[i].sub;
        st->t[i].capped = ps.t[i].capped;
        snprintf(st->t[i].codec, sizeof st->t[i].codec, "%s",
                 ps.t[i].codec != VG_CODEC_NONE ? vg_codec_name(ps.t[i].codec) : "");
        st->t[i].width = ps.t[i].width;
        st->t[i].height = ps.t[i].height;
        snprintf(st->t[i].acodec, sizeof st->t[i].acodec, "%s", audio_codec_name(ps.t[i].acodec));
    }
    g_pos_hint = st->pos_ms;
    st->audio_slot = g_audio_slot;
    /* A still of a paused picture waits for the decoder's next one: decode
     * it again until the snapshot is taken. */
    if (g_snap_id > 0) {
        char msg[8];
        long long now = mono_ms();
        if (snapshot_result(g_snap_id, msg, sizeof msg) != 0 || now > g_snap_until) g_snap_id = 0;
        else if (ps.paused && now >= g_snap_next) {
            play_redecode(g_play);
            g_snap_next = now + SNAP_REDECODE_MS;
        }
    }
}

static int snapshot(int slot)
{
    if (!g_play || slot < 0 || slot >= g_n) return -1;
    int id = snapshot_request_still(g_tr[slot].cam - 1, g_hw[slot], g_pos_hint);
    if (id > 0) {
        g_snap_id = id;
        g_snap_next = mono_ms() + 100;
        g_snap_until = mono_ms() + SNAP_WAIT_MS;
    }
    return id;
}

static int audio(int slot, int on)
{
    if (!hal_caps()->audio_out || (on && (slot < 0 || slot >= g_n))) return -1;
    audio_to(on ? slot : -1);
    return 0;
}

static void volume(int pct) { audio_out_feed_gain(pct < 0 ? 0u : (unsigned)pct); }

/* ui_zoom.h's units are the HAL's: passed as they are. */
static void zoom(int slot, const ui_rect_t *z)
{
    if (slot < 0 || slot >= PLAY_TRACKS) return;
    hal_display_set_zoom(g_hw[slot], z ? &(vg_rect_t){ z->x, z->y, z->w, z->h } : NULL);
}

/* ---- lost things (lost_job.h) ---- */

/* The box drawn on slot `slot`'s tile, as fractions of the picture: the
 * tile shows the picture stretched over it, inside it with bars (fit), or
 * its middle over all of it (fill; aspect.h), at 1x (the page draws only
 * then). */
static int lost_box(int slot, const ui_rect_t *b, int tw, int th, lost_box_t *out)
{
    if (slot < 0 || slot >= g_n || tw <= 0 || th <= 0 || !g_dec[slot].si.width) return -1;
    const vg_stream_info_t *si = &g_dec[slot].si;
    vg_aspect_t how = channels_aspect();
    vg_rect_t tile = { 0, 0, tw, th }, win = tile, src = { 0, 0, (int)si->width, (int)si->height };
    if (how != VG_ASPECT_STRETCH) {
        vg_stream_info_t m;
        int have_main = main_shape(g_tr[slot].cam, &m) == 0;
        int sub = have_main && (m.width != si->width || m.height != si->height);
        vg_ratio_t a = aspect_of_camera(si, sub, have_main ? &m : NULL);
        if (how == VG_ASPECT_FIT) win = aspect_fit(&tile, a, 1);
        else src = aspect_crop(si->width, si->height, a, (unsigned)tw, (unsigned)th, 1);
    }
    /* the box inside the picture's window, then onto the part shown */
    int x0 = b->x < win.x ? win.x : b->x, y0 = b->y < win.y ? win.y : b->y;
    int x1 = b->x + b->w > win.x + win.w ? win.x + win.w : b->x + b->w;
    int y1 = b->y + b->h > win.y + win.h ? win.y + win.h : b->y + b->h;
    if (x1 - x0 < 2 || y1 - y0 < 2 || win.w <= 0 || win.h <= 0) return -1;
    double fx0 = (double)(x0 - win.x) / win.w, fx1 = (double)(x1 - win.x) / win.w;
    double fy0 = (double)(y0 - win.y) / win.h, fy1 = (double)(y1 - win.y) / win.h;
    out->x = (float)((src.x + fx0 * src.w) / si->width);
    out->y = (float)((src.y + fy0 * src.h) / si->height);
    out->w = (float)((fx1 - fx0) * src.w / si->width);
    out->h = (float)((fy1 - fy0) * src.h / si->height);
    return 0;
}

static int lost_start(int slot, const ui_rect_t *b, int tw, int th, long long at_ms, long long from_ms, long long to_ms,
                      char *err, size_t cap)
{
    lost_req_t r;
    memset(&r, 0, sizeof r);
    if (lost_box(slot, b, tw, th, &r.box) < 0) {
        snprintf(err, cap, "draw the box on the picture");
        return -1;
    }
    /* round to what the API and the pictures (rec: keys) say, so the box
     * searched is the box shown */
    uint8_t by[4];
    char hx[12];
    lost_box_bytes(&r.box, by);
    if (!by[2]) by[2] = 1;
    if (!by[3]) by[3] = 1;
    snprintf(hx, sizeof hx, "%02x%02x%02x%02x", by[0], by[1], by[2], by[3]);
    if (lost_box_parse(hx, &r.box) < 0) {
        snprintf(err, cap, "the box is too small");
        return -1;
    }
    r.cam1 = g_tr[slot].cam;
    r.stream = -1;
    r.at_us = (uint64_t)at_ms * 1000;
    r.from_us = from_ms > 0 ? (uint64_t)from_ms * 1000 : 0;
    r.to_us = (uint64_t)to_ms * 1000;
    /* a minute a step for a day; longer stretches, fewer, a day's worth at most */
    uint64_t span_s = r.to_us > r.from_us ? (r.to_us - r.from_us) / 1000000ull : 0;
    r.step_us = (span_s > 86400 ? (span_s + 1439) / 1440 : 60) * 1000000ull;
    if (lost_job_start(&r, err, cap) < 0) return -1;
    vg_log("lost: from Playback: CAM%d box %s", r.cam1, hx);
    return 0;
}

static void lost_status(ui_lost_t *out)
{
    lost_status_t *st = malloc(sizeof *st);
    memset(out, 0, sizeof *out);
    if (!st) return;
    lost_job_status(st);
    out->state = st->state == LOST_RUNNING ? UI_LOST_RUNNING : st->state == LOST_DONE ? UI_LOST_DONE
                 : st->state == LOST_FAILED ? UI_LOST_FAILED : st->state == LOST_CANCELLED ? UI_LOST_CANCELLED
                                                             : UI_LOST_IDLE;
    out->ch = st->req.cam1 - 1;
    uint8_t by[4];
    lost_box_bytes(&st->req.box, by);
    snprintf(out->box, sizeof out->box, "%02x%02x%02x%02x", by[0], by[1], by[2], by[3]);
    snprintf(out->phase, sizeof out->phase, "%s", st->phase ? st->phase : "");
    out->done = st->done;
    out->total = st->total;
    out->from_ms = (long long)(st->req.from_us / 1000);
    out->to_ms = (long long)(st->req.to_us / 1000);
    snprintf(out->err, sizeof out->err, "%s", st->err);
    for (int i = 0; i < st->n_cand && out->n < UI_LOST_MAX; ++i) {
        const lost_cand_t *c = &st->cand[i];
        int k = out->n++;
        out->c[k].kind = c->kind == LOST_GONE ? UI_LOST_GONE : c->kind == LOST_BACK ? UI_LOST_BACK : UI_LOST_DAYNIGHT;
        out->c[k].before_ms = (long long)(c->before_us / 1000);
        out->c[k].after_ms = (long long)(c->after_us / 1000);
        out->c[k].gap = c->gap;
        out->c[k].night = c->mono;
    }
    free(st);
}

static ui_play_src_t k_src = {
    .available = available,
    .days = days,
    .picture = play_picture,
    .pictures_drop = play_pictures_drop,
    .day_query = day_query,
    .day_result = day_result,
    .limits = limits,
    .tiles = tiles,
    .start = start,
    .stop = stop,
    .seek = seek,
    .speed = speed,
    .pause = pause_,
    .step = step,
    .status = status,
    .snapshot = snapshot,
    .audio = audio,
    .volume = volume,
    .zoom = zoom,
    .start_in_tile = start_in_tile,
    .in_tile = in_tile,
    .lost_start = lost_start,
    .lost_status = lost_status,
    .lost_cancel = lost_job_cancel,
};

const ui_play_src_t *ui_play_bridge(void)
{
    hw_identity();
    k_src.zoom = hal_caps()->zoom && hal_caps()->display ? zoom : NULL;
    return &k_src;
}

void ui_play_bridge_test(rec_pool_t *(*pool)(void), uint64_t (*now_us)(void *))
{
    stop();
    if (g_play) {
        play_free(g_play);
        g_play = NULL;
    }
    g_pool = pool ? pool : rec_store_pool;
    g_now = now_us;
}
