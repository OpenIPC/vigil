/* SPDX-License-Identifier: GPL-3.0-or-later */
/* channel.c — camera channels (see channel.h).
 *
 * A channel has up to two sessions with its camera, each a thread with its
 * own source and au_norm, both connected for as long as the channel runs,
 * whatever the view:
 *
 *   main   the camera (cam_addr.h): the connection the events follow,
 *          the recording, and the picture when the tile is large
 *   sub    the sub-stream (cam_addr_sub: an RTSP camera's sub_path, the
 *          same channel's sub-stream of a NETIP or Dahua one):
 *          the picture while the tile is small (multi-window)
 *
 * The channel's one decoder (hal_decoder.h) belongs to one session at a
 * time. Each session keeps the GOP it is in (gop_cache.h: the sub-stream
 * always, the main stream while the tile is on screen), so the one the
 * tile wants (`view`) takes the decoder over at its next AU, not its next
 * keyframe: the decoder opens at the cached keyframe and is fed the GOP so
 * far, then the live stream. Without a GOP (dropped, too big, just
 * connected) it waits for the keyframe, and the other session keeps the
 * picture up until then; a channel coming on screen with no picture to
 * keep shows its sub-stream's GOP meanwhile. A view change never touches
 * the main session, so recording goes on unbroken. Each session keeps its
 * own state; the channel's status is that of the one whose picture is on
 * screen.
 *
 * Each session also hands its AUs to the taps open on its stream
 * (stream_tap.h: vigild's RTSP and NETIP servers), with its GOP so far
 * for a tap that has just opened; a tap keeps its stream's GOP too.
 */
#define _DEFAULT_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "analog.h"
#include "aspect.h"
#include "au_blk.h"
#include "au_norm.h"
#include "audio_fmt.h"
#include "cam_events.h"
#include "channel.h"
#include "events.h"
#include "gop_cache.h"
#include "hal.h"
#include "hal_decoder.h"
#include "hal_display.h"
#include "health.h"
#include "link_late.h"
#include "key_req.h"
#include "log.h"
#include "onvif_events.h"
#include "onvif_time.h"
#include "plate_majestic.h"
#include "rec_place.h"
#include "rec_sched.h"
#include "rec_store.h"
#include "schema.h"
#include "seg_writer.h"
#include "source.h"
#include "stream_tap.h"
#include "vg_thread.h"
#include "vg_wait.h"

#define NO_DATA_SECS       5        /* reconnect after this long without video */
#define LIVE_SECS          3        /* "live" while video arrived this recently */
#define RECONNECT_MAX_SECS 10
#define DEC_RETRY_SECS     10       /* retry a failed decoder setup */
#define REC_RETRY_SECS     10       /* retry a recording directory that could not be set up */
#define KBPS_AVG_N         150      /* 2 s samples in the long rate: 5 minutes */
#define PATH_MAX_WHY       400      /* a reason, with a path in it, for the log */
/* The most a session's GOP cache may hold: a sub-stream's GOP is far
 * smaller, a 4 MP main stream's at 4 Mbit/s and 4 s about 2 MiB. All of
 * them together: gop_cache_budget() (mem_budget.h). */
#define GOP_SUB_MAX        (1u << 20)
#define GOP_MAIN_MAX       (4u << 20)
/* A sub-stream waits this long for its main stream's first SPS before its
 * decoder opens at its own shape (aspect_of_camera). */
#define MAIN_SPS_WAIT_SECS 3

enum { S_MAIN, S_SUB, S_N };
#define VIEW_NONE (-1)

typedef struct channel channel_t;

typedef struct {
    channel_t      *c;
    int             id;             /* S_MAIN or S_SUB */
    volatile int    stop;           /* its source watches it too */
    source_t       *src;
    au_norm_t       norm;
    pthread_t       thread;
    int             thread_up;      /* under c->lock (the sub's is read by the status) */
    int             done;           /* the thread is ending (under c->lock) */
    int             dec_ok;         /* feeding the decoder since the last keyframe */
    /* The GOP so far, the session thread's own; whether it holds one is
     * also read by the other session (gop_ok). */
    gop_cache_t     gop;
    atomic_int      gop_ok;
    int             gop_told;       /* a dropped GOP was logged */
    int             was_viewed;
    unsigned        frames;
    unsigned        frames_total;   /* video AUs on this connection, for the log */
    int             title_taken;    /* the source's title went to the channel */
    atomic_int      kick;           /* connect again: the camera's encoding changed (channels_reconnect) */
    int             key_told;       /* the camera's ignoring keyframe requests was logged */
    unsigned long long wait_ms;     /* the tile has waited for this stream's keyframe since (0: not) */
    time_t          last_video;     /* last access unit from the source */
    time_t          info_at;        /* sub: its first SPS came then */
    /* Its recording into the pool (rec_feed; the session thread's own):
     * when the schedule and the hold were last looked at, and what was
     * last said of the disk being full and of a failure. */
    time_t          rec_why_at;
    unsigned        rec_sched_gen;  /* rec_sched_gen when they were looked at */
    int             rec_full_told, rec_fail_told;
    int             rec_was_on;     /* sub: was being recorded (record_sub) */
    /* Status, under c->lock. */
    ch_state_t      status;
    char            state[48];
    int             live;
    unsigned        fps, width, height, refs;
    vg_codec_t      codec;
    uint64_t        bytes;          /* video received since the last rate (its thread's) */
    /* The camera's sound (the main session's): its thread's own, but for
     * the status (`audio`, under c->lock). */
    time_t          last_audio;
    vg_audio_info_t audio;
    int             audio_on;       /* frames came within LIVE_SECS (status) */
    unsigned        kbps;           /* ... over 2 s, under c->lock */
    double          kbps_avg;       /* ... over about 5 minutes (KBPS_AVG_N samples), under c->lock */
    unsigned        n_avg;
    link_late_t     late;           /* its thread's */
    int             slow_link;      /* ... under c->lock */
} sess_t;

struct channel {
    int             idx;
    int             active;         /* set up and running (status readers: under lock) */
    /* What it was started with, to tell whether a new configuration
     * changes it. */
    cam_addr_t      cam, sub;       /* sub: valid when has_sub */
    int             has_sub;
    atomic_int      sub_absent;     /* it turned out to have none (source_t.absent) */
    char            rec_dir[192];
    int             rec_wanted;     /* recording asked for (rec_dir, "" with record targets, or none) */
    int             seg_secs, keep, allow_rootfs, stop_when_full;
    int             audio_off;      /* cameras[].audio off */
    int             metadata;       /* channels_config_t.metadata */
    uint64_t        quota_bytes;
    time_t          quota_age;
    int             self_displayed; /* the platform shows its source (local capture) */
    /* The format whose signal_seq was given (sig_note), "" none since the
     * input's signal went; the main session's thread's, under lock. */
    char            sig_named[24];
    /* Recorded into the pool (rec_store.h): every camera, a board's own
     * inputs too (their encoders' access units, as a camera's). */
    int             store;
    char            title[32];      /* the camera's name for the channel (under lock) */
    /* Where its events come from (channels_config_t.events, cam_addr_onvif_url):
     * the main session's NETIP connection (its source's `events`). */
    ch_events_mode_t ev_mode;
    char            onvif_url[160];
    onvif_ev_t     *onvif;          /* the ONVIF events' watcher; NULL none */
    plate_mj_t     *majestic;       /* majestic's plates (events majestic); NULL none */

    sess_t          s[S_N];
    seg_writer_t    seg;            /* the main session's */
    int             rec_on, rec_fail_told;
    time_t          rec_retry_at;   /* not set up then: try again later */
    time_t          rec_checked_at; /* the directory was last looked at then (rec_check) */
    rec_place_t     rec_place;      /* the last answer, to say each change once */
    int             rec_told;
    /* Set up, but not writing now and why: "disk full", "schedule off", "stopped",
     * "waiting for motion", "paused" (status, under lock); "" writing. */
    char            rec_why[24];
    char            sub_rec_why[24];    /* the same for the sub-stream */
    int             full_told;          /* a local input's segments (seg_writer) */
    /* Record the sub-stream too (channels_config_t.record_sub): set by the
     * thread that calls channels_apply, read by the sub's session. */
    atomic_int      rec_sub;

    /* The session whose picture the tile wants: S_MAIN, S_SUB or
     * VIEW_NONE (off screen where decoders are scarce). Set by the thread
     * that calls channels_set_tiles. */
    atomic_int      view;
    /* The tile is on the screen: only then is the main stream's GOP kept
     * (only such a tile can be double-clicked). Set with `view`. */
    atomic_int      on_screen;
    /* The decoder, under *dec_lock: which session's stream it was opened
     * for (VIEW_NONE: none), and for what. */
    pthread_mutex_t *dec_lock;      /* g_dec_locks[idx] */
    atomic_int      dec_holder;
    vg_codec_t      dec_codec;
    unsigned        dec_gen;        /* the holder's au_norm info_gen */
    vg_stream_info_t dec_info;      /* the stream it was opened for */
    /* The main stream's SPS, for the picture's shape (aspect_of_camera):
     * copied by the main session's thread, its only writer, when it
     * changes. */
    vg_stream_info_t main_info;
    int             main_known;
    /* The main stream is larger than the platform's decoder takes
     * (hal_caps: dec_max_w x dec_max_h): its tile shows the sub-stream
     * enlarged, never nothing. Set with main_info, read by view_for. */
    atomic_int      main_big;
    atomic_int      main_capped;    /* ... over the Mode's largest picture (channels_set_dec_cap) */
    /* The platform had no decoder for the main stream (memory), and the
     * camera has a sub-stream: that one is shown meanwhile. Tried again
     * when the tile changes, or when a decoder was given back since
     * (main_ref_frees) and main_ref_at is past: each try takes the
     * sub-stream's picture down. Set and read by the session threads, let
     * go by the layout's too (main_tries: how many in a row). */
    atomic_int      main_refused, main_tries;
    unsigned        main_ref_frees;     /* under dec_lock */
    unsigned long long main_ref_at;     /* health_now_ms */
    atomic_ullong   main_ref_since;     /* ... of the first of them */
    /* The camera's shape from the main stream (aspect_of_stream: w << 32
     * | h, 0 unknown), at its keyframes (on_au, decoded here or not), for
     * channels_status without a lock. */
    _Atomic uint64_t cam_aspect;
    vg_ratio_t      aspect;         /* what the platform was told ... */
    vg_aspect_t     aspect_how;
    int             aspect_told;    /* ... if anything yet */
    int             blanked;        /* its tile's video hidden: the stream on screen lost (g_tile_lock) */
    time_t          dec_failed_at;
    unsigned        dec_failed_frees; /* g_dec_frees when it failed */
    atomic_int      dec_told;       /* the failure was reported (status: no_decoder) */

    /* Status (read by the UI and the API under `lock`). */
    pthread_mutex_t *lock;          /* g_locks[idx]: outlives every restart */
    channel_status_t st;
};

static channel_t       g_ch[CHANNEL_MAX];
static pthread_mutex_t g_locks[CHANNEL_MAX], g_dec_locks[CHANNEL_MAX];
static pthread_once_t  g_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t g_n_lock = PTHREAD_MUTEX_INITIALIZER;
/* Per slot, under g_locks: switched off (with its name). Kept whether a
 * channel runs or not, as its events are (cam_events.c). */
static char            g_disabled[CHANNEL_MAX];
static char            g_off_name[CHANNEL_MAX][32];   /* the configured name, for when it is not running */
static int             g_n;         /* tiles in use */
static int             g_can_decode;
static int             g_running;   /* past the first apply: changes are news */
static vg_rect_t       g_tiles[CHANNEL_MAX];
static int             g_have_tiles;
/* g_tiles, g_have_tiles and the channels' `blanked`: the layout's thread
 * places tiles, a session thread hides and restores its own. */
static pthread_mutex_t g_tile_lock = PTHREAD_MUTEX_INITIALIZER;
static int             g_shown_only;   /* hal_caps()->dec_shown_only with a display */
static unsigned long long g_screen_area; /* 0: unknown, the main stream everywhere */
static atomic_int      g_aspect;    /* display.video_aspect: a vg_aspect_t */
/* Decoders closed so far: a channel that could not get one (memory, the
 * decoder's channels) tries again as soon as another lets its go. */
static atomic_uint     g_dec_frees;
/* The last channel_status_t.signal_seq given, any channel's. */
static atomic_uint     g_sig_seq;
/* HAL channels lent to playback (channels_lend): bit i, channel i's
 * decoder and tile are not the live view's. Changed under every lent
 * channel's dec_lock, so a session holding it sees it stable. */
static _Atomic uint64_t g_lent;

static int lent(int i) { return (atomic_load(&g_lent) >> i) & 1; }

int channels_lent(int i) { return i >= 0 && i < 64 && lent(i); }

void channels_decoder_freed(void) { atomic_fetch_add(&g_dec_frees, 1); }

static void locks_init(void)
{
    for (int i = 0; i < CHANNEL_MAX; ++i) {
        pthread_mutex_init(&g_locks[i], NULL);
        pthread_mutex_init(&g_dec_locks[i], NULL);
    }
}

const char *ch_state_name(ch_state_t s)
{
    static const char *const names[] = { "empty", "disabled", "connecting", "live", "no_video",
                                         "offline", "auth", "codec", "error" };
    return (unsigned)s < sizeof names / sizeof names[0] ? names[s] : "error";
}

/* What a failed source means for the tile. */
static ch_state_t fail_state(src_fail_t f)
{
    switch (f) {
    case SRC_FAIL_UNREACHABLE: return CH_OFFLINE;
    case SRC_FAIL_AUTH:        return CH_AUTH;
    case SRC_FAIL_CODEC:       return CH_CODEC;
    default:                   return CH_ERROR;
    }
}

/* A session's state. */
static void set_state(sess_t *s, int live, ch_state_t status, const char *fmt, ...)
{
    pthread_mutex_lock(s->c->lock);
    s->live = live;
    s->status = status;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s->state, sizeof s->state, fmt, ap);
    va_end(ap);
    pthread_mutex_unlock(s->c->lock);
}

/* A session's state as the status says it: connected without video for
 * LIVE_SECS is "no video". */
static ch_state_t sess_status(const sess_t *s)
{
    return s->status == CH_LIVE && !s->live ? CH_NO_VIDEO : s->status;
}

/* A local input's signal as its source's poll said it (the main
 * session's): into the status, with a new signal_seq when a signal with
 * a format comes or the format changes. Kept across the session's
 * reconnections: an encoder that stalls is not a camera plugged in. */
static void sig_note(channel_t *c, const source_t *src)
{
    int sig = !src->signal_known ? CH_SIG_UNKNOWN : src->no_signal ? CH_SIG_NONE : CH_SIG_ON;
    const char *fmt = sig == CH_SIG_ON ? src->signal : "";
    pthread_mutex_lock(c->lock);
    c->st.signal = sig;
    if (strcmp(c->st.signal_format, fmt)) {
        snprintf(c->st.signal_format, sizeof c->st.signal_format, "%s", fmt);
        analog_format_label(fmt, c->st.signal_label, sizeof c->st.signal_label);
    }
    if (sig == CH_SIG_NONE) {
        c->sig_named[0] = 0;
    } else if (sig == CH_SIG_ON && fmt[0] && strcmp(c->sig_named, fmt)) {
        snprintf(c->sig_named, sizeof c->sig_named, "%s", fmt);
        c->st.signal_seq = atomic_fetch_add(&g_sig_seq, 1) + 1;
    }
    pthread_mutex_unlock(c->lock);
}

static const char *view_name(int v) { return v == S_SUB ? "sub" : v == S_MAIN ? "main" : ""; }

const char *channel_rec_word(int store_state, const char *place)
{
    switch ((rec_pstate_t)store_state) {
    case RP_WAITING: return place && place[0] ? place : "error";
    case RP_READONLY: return "read-only";
    case RP_READY: return "paused";
    case RP_OFF: return "starting";
    default: return "error";
    }
}

/* A stream's recording into the pool, for the status (under c->lock):
 * writing, the state's word, the bytes written. */
static void store_state(const channel_t *c, int stream, const char *why, int *writing, char state[24],
                        uint64_t *bytes)
{
    rec_stream_status_t rs;
    rec_store_stream(c->idx, stream, &rs);
    *writing = rs.writing;              /* a chunk open and data going into it */
    *bytes = rs.bytes;
    const char *w;
    if (why[0]) {
        w = why;
    } else if (!rs.on && rs.why[0]) {
        w = rs.why;                     /* every target of the camera's group is away: why */
    } else if (!rs.on) {
        rec_store_status_t ss;
        rec_store_status(&ss);
        w = channel_rec_word(ss.state, ss.place);
    } else {
        w = rs.full ? "disk full" : rs.failed ? "failed" : rs.open ? "recording" : "ready";
    }
    snprintf(state, 24, "%s", w);
}

#define MAIN_REFUSED_MS 3000            /* a main stream without a decoder: said after so long */

void channels_status(int idx, channel_status_t *st)
{
    memset(st, 0, sizeof *st);
    if (idx < 0 || idx >= CHANNEL_MAX) return;
    pthread_once(&g_once, locks_init);
    channel_t *c = &g_ch[idx];
    pthread_mutex_lock(&g_locks[idx]);
    if (!c->active) {
        /* Disabled, or not running: restarting for a new configuration
         * (record.segment restarts them all), or a camera that could not
         * start. Its name stays: a live view starting then took "". */
        if (g_disabled[idx]) st->status = CH_DISABLED;
        snprintf(st->name, sizeof st->name, "%s", g_off_name[idx]);
    } else {
        *st = c->st;
        /* The stream on screen: the decoder's, else the one the tile waits
         * for, else the main one. The main stream failing while a small
         * tile shows the sub-stream is not "no video" there: that is the
         * main state's to say (and the recording's). */
        int holder = atomic_load(&c->dec_holder), view = atomic_load(&c->view);
        const sess_t *sub = &c->s[S_SUB];
        int sub_up = sub->thread_up && !sub->done && !atomic_load(&c->sub_absent);
        int shown = holder != VIEW_NONE ? holder : view == S_SUB && sub_up ? S_SUB : S_MAIN;
        const sess_t *v = &c->s[shown];
        st->status = sess_status(v);
        st->live = v->live;
        snprintf(st->state, sizeof st->state, "%s", v->state);
        st->main_status = sess_status(&c->s[S_MAIN]);
        snprintf(st->main_state, sizeof st->main_state, "%s", c->s[S_MAIN].state);
        st->sub_status = sub_up ? sess_status(sub) : CH_EMPTY;
        snprintf(st->sub_state, sizeof st->sub_state, "%s", sub_up ? sub->state : "");
        snprintf(st->title, sizeof st->title, "%s", c->title);
        if (!st->name[0]) snprintf(st->name, sizeof st->name, "%s", c->title);
        st->events = cam_events_held(idx, time(NULL));
        st->decoding = holder != VIEW_NONE;
        st->no_decoder = !st->decoding && view != VIEW_NONE && atomic_load(&c->dec_told);
        st->main_capped = atomic_load(&c->main_capped);
        /* not the moment the hidden tiles take to give their decoders back */
        st->main_refused = atomic_load(&c->main_refused) &&
                           health_now_ms() - atomic_load(&c->main_ref_since) >= MAIN_REFUSED_MS;
        st->codec = v->codec ? v->codec : c->s[S_MAIN].codec;
        st->width = v->width;
        st->height = v->height;
        st->fps = v->fps;
        st->main_kbps = c->s[S_MAIN].kbps;
        st->sub_kbps = sub_up ? sub->kbps : 0;
        st->main_kbps_avg = c->s[S_MAIN].live ? (unsigned)(c->s[S_MAIN].kbps_avg + 0.5) : 0;
        st->sub_kbps_avg = sub_up && sub->live ? (unsigned)(sub->kbps_avg + 0.5) : 0;
        st->slow_link = c->s[S_MAIN].slow_link || (sub_up && sub->slow_link);
        if (c->s[S_MAIN].audio_on) st->audio = c->s[S_MAIN].audio;
        uint64_t ca = atomic_load(&c->cam_aspect);
        st->aspect_w = (unsigned)(ca >> 32);
        st->aspect_h = (unsigned)ca;
        for (int i = 0; i < S_N; ++i) {
            const sess_t *si = &c->s[i];
            if (i == S_SUB && !sub_up) continue;
            st->streams[i].codec = si->codec;
            st->streams[i].width = si->width;
            st->streams[i].height = si->height;
            st->streams[i].fps = si->fps;
            st->streams[i].refs = si->refs;
        }
        snprintf(st->view, sizeof st->view, "%s", view_name(holder != VIEW_NONE ? holder : view));
        st->recording = c->rec_on && c->seg.f != NULL;
        st->rec_bytes = c->seg.bytes;
        if (c->store && c->rec_on) {
            store_state(c, 0, c->rec_why, &st->recording, st->rec_state, &st->rec_bytes);
            if (atomic_load(&c->rec_sub) && c->has_sub)
                store_state(c, 1, c->sub_rec_why, &st->sub_recording, st->sub_rec_state, &st->sub_rec_bytes);
        } else if (c->rec_on)
            snprintf(st->rec_state, sizeof st->rec_state, "%s",
                     c->rec_why[0] ? c->rec_why
                     : c->rec_fail_told ? "failed" : st->recording ? "recording" : "ready");
    }
    pthread_mutex_unlock(&g_locks[idx]);
}

void channels_reconnect(int idx, unsigned streams)
{
    if (idx < 0 || idx >= CHANNEL_MAX) return;
    pthread_once(&g_once, locks_init);
    channel_t *c = &g_ch[idx];
    pthread_mutex_lock(&g_locks[idx]);
    for (int i = 0; c->active && i < S_N; ++i)
        if ((streams & 1u << i) && c->s[i].thread_up && !c->s[i].done) atomic_store(&c->s[i].kick, 1);
    pthread_mutex_unlock(&g_locks[idx]);
}

void channels_want_keyframe(int idx, unsigned streams)
{
    if (idx < 0 || idx >= CHANNEL_MAX) return;
    pthread_once(&g_once, locks_init);
    channel_t *c = &g_ch[idx];
    pthread_mutex_lock(&g_locks[idx]);
    for (int i = 0; c->active && i < S_N; ++i)
        if ((streams & 1u << i) && c->s[i].thread_up && !c->s[i].done && c->s[i].src)
            key_req_want(&c->s[i].src->key);
    pthread_mutex_unlock(&g_locks[idx]);
}

int channels_count(void)
{
    pthread_mutex_lock(&g_n_lock);
    int n = g_n;
    pthread_mutex_unlock(&g_n_lock);
    return n;
}

/* ---- decoding (under c->dec_lock) ------------------------------------------- */

/* Tell the platform the shape of the picture for `si` (`id` the session
 * whose stream it is) and how it fills the tile, if that changed: the
 * camera's display aspect ratio (0:0 when stretched over the tile). */
static void aspect_tell(channel_t *c, const vg_stream_info_t *si, int id)
{
    if (!hal_caps()->display || c->self_displayed || lent(c->idx)) return;
    vg_aspect_t how = (vg_aspect_t)atomic_load(&g_aspect);
    vg_ratio_t a = { 0, 0 };
    if (how != VG_ASPECT_STRETCH)
        a = aspect_of_camera(si, id == S_SUB, c->main_known ? &c->main_info : NULL);
    if (c->aspect_told && a.w == c->aspect.w && a.h == c->aspect.h && how == c->aspect_how) return;
    /* With what it came from: a wrong shape on a board is a misread SPS
     * (size, VUI) or a camera that says something odd, and only this tells
     * which. */
    char main[64] = "main unknown";
    if (c->main_known)
        snprintf(main, sizeof main, "main %ux%u sar %u:%u", c->main_info.width, c->main_info.height,
                 c->main_info.sar_w, c->main_info.sar_h);
    if (a.w)
        vg_log("CAM%d: picture %u:%u%s (%s, shown %s %ux%u sar %u:%u)", c->idx + 1, a.w, a.h,
               how == VG_ASPECT_FILL ? " filled" : "", main, id == S_SUB ? "sub" : "main", si->width, si->height, si->sar_w, si->sar_h);
    else
        vg_log("CAM%d: picture stretched over the tile (%s, shown %s %ux%u)", c->idx + 1, main,
               id == S_SUB ? "sub" : "main", si->width, si->height);
    hal_display_set_aspect(c->idx, a.w, a.h, how);
    c->aspect = a;
    c->aspect_how = how;
    c->aspect_told = 1;
}

/* The decoder's picture, as it is now: again after the main stream's SPS
 * or the setting changed. */
static void aspect_update(channel_t *c)
{
    int holder = atomic_load(&c->dec_holder);
    if (holder != VIEW_NONE) aspect_tell(c, &c->dec_info, holder);
}

/* The stream on screen is gone: its last picture must not stay up as if
 * live, so the tile's video is hidden until a new picture comes
 * (tile_restore). Under c->dec_lock. */
static void tile_blank(channel_t *c)
{
    if (!hal_caps()->display || c->self_displayed || lent(c->idx)) return;
    pthread_mutex_lock(&g_tile_lock);
    hal_display_clear_tile(c->idx);
    c->blanked = 1;
    pthread_mutex_unlock(&g_tile_lock);
}

/* Before a decoder opens again: the tile placed where the layout has it
 * now. Under c->dec_lock. */
static void tile_restore(channel_t *c)
{
    if (!c->blanked || lent(c->idx)) return;
    pthread_mutex_lock(&g_tile_lock);
    int i = c->idx;
    if (g_have_tiles && g_tiles[i].w > 0 && g_tiles[i].h > 0) hal_display_set_tile(i, &g_tiles[i]);
    c->blanked = 0;
    pthread_mutex_unlock(&g_tile_lock);
}

static void decoder_close(channel_t *c)
{
    if (atomic_load(&c->dec_holder) == VIEW_NONE) return;
    hal_dec_close(c->idx);
    atomic_store(&c->dec_holder, VIEW_NONE);
    atomic_fetch_add(&g_dec_frees, 1);
}

static void view_set(channel_t *c, int i);

static int sub_live(channel_t *c)
{
    pthread_mutex_lock(c->lock);
    int live = c->has_sub && c->s[S_SUB].live && !atomic_load(&c->sub_absent);
    pthread_mutex_unlock(c->lock);
    return live;
}

static void view_again(channel_t *c)
{
    pthread_mutex_lock(&g_tile_lock);
    view_set(c, c->idx);
    pthread_mutex_unlock(&g_tile_lock);
}

/* The first try again soon: where one camera takes the screen from many,
 * the hidden ones give their decoders back at their next pictures. Then
 * four times as long each time, up to 64 s. */
#define MAIN_AGAIN_MS 250
#define MAIN_AGAIN_STEPS 4

/* The main stream has no decoder to be had: the sub-stream in its place
 * (main_refused), if it is live. Counted from `frees`, as decoder_failed. */
static int sub_instead(channel_t *c, sess_t *s, vg_codec_t codec, unsigned frees)
{
    if (s->id != S_MAIN || !sub_live(c)) return 0;
    int n = atomic_fetch_add(&c->main_tries, 1);
    if (!n) atomic_store(&c->main_ref_since, health_now_ms());
    if (!n) vg_log("CAM%d: no decoder for its main stream (%s %ux%u, %u refs): the sub-stream shown", c->idx + 1,
                   vg_codec_name(codec), s->norm.info.width, s->norm.info.height, s->norm.info.refs);
    c->main_ref_frees = frees;
    c->main_ref_at = health_now_ms() + ((unsigned long long)MAIN_AGAIN_MS << 2 * (n < MAIN_AGAIN_STEPS ? n : MAIN_AGAIN_STEPS));
    c->dec_failed_at = 0;                   /* the sub-stream has not been tried */
    atomic_store(&c->main_refused, 1);
    view_again(c);
    return 1;
}

/* No decoder for session s's stream: none could be opened, or the one
 * opened refused the stream (hal_dec_send -2). Close what is left, say
 * so, and try again after DEC_RETRY_SECS or once another decoder is freed
 * (counted from `frees`). */
static void decoder_failed(channel_t *c, sess_t *s, vg_codec_t codec, unsigned frees)
{
    unsigned before = atomic_load(&g_dec_frees);
    decoder_close(c);                       /* whatever the platform left */
    /* the sub-stream shown in its place failed too: its own decoder given
     * back is no news for the main one */
    if (s->id == S_SUB && c->main_ref_frees == before) c->main_ref_frees = frees;
    if (sub_instead(c, s, codec, frees)) return;
    /* Said once until it works: with more cameras than decoders it
     * fails again at every retry. */
    if (!atomic_load(&c->dec_told)) {
        vg_log("CAM%d%s: no decoder for %s %ux%u", c->idx + 1, s->id == S_SUB ? " sub" : "",
               vg_codec_name(codec), s->norm.info.width, s->norm.info.height);
        events_push(c->idx + 1, "no decoder");
        atomic_store(&c->dec_told, 1);
    }
    c->dec_failed_at = vg_mono_s();
    c->dec_failed_frees = frees;
}

/* At session s's keyframe, s being the view: make sure the decoder is open
 * for its stream, taking it from the other session if that one has it.
 * Returns 1 if the AU can go to the decoder. */
static int decoder_ensure(channel_t *c, sess_t *s, vg_codec_t codec)
{
    int mine = atomic_load(&c->dec_holder) == s->id;
    if (!s->norm.info_gen) return mine;                 /* no SPS seen yet */
    if (mine && c->dec_codec == codec && c->dec_gen == s->norm.info_gen) return 1;
    /* A sub-stream is shown at its main stream's shape, which the main
     * stream's SPS tells: at the start give it a moment, rather than show
     * the (often anamorphic) picture at its own shape first and make the
     * decoder again for the right one a second later. */
    if (s->id == S_SUB && !c->main_known && atomic_load(&g_aspect) != VG_ASPECT_STRETCH) {
        time_t now = vg_mono_s();
        if (!s->info_at) s->info_at = now;
        if (now - s->info_at < MAIN_SPS_WAIT_SECS) return 0;
    }
    if (c->dec_failed_at && vg_mono_s() - c->dec_failed_at < DEC_RETRY_SECS &&
        atomic_load(&g_dec_frees) == c->dec_failed_frees) {
        /* it failed before the sub-stream was there to stand in */
        sub_instead(c, s, codec, c->dec_failed_frees);
        return 0;
    }

    const vg_stream_info_t *si = &s->norm.info;
    const char *tag = s->id == S_SUB ? " sub" : "";
    /* Before the attempt: a decoder freed while it runs counts as news. */
    unsigned frees = atomic_load(&g_dec_frees);
    /* a decoder this one replaces is closed when it fails (decoder_failed):
     * no news */
    if (atomic_load(&c->dec_holder) != VIEW_NONE) ++frees;
    tile_restore(c);
    /* The shape first: the platform sizes the decoder's output for it. */
    aspect_tell(c, si, s->id);
    /* hal_dec_open replaces a decoder the channel has (the other session's,
     * or this one's for an older stream) without a close first: the
     * platform may keep its picture up until the new one has one. */
    if (hal_dec_open(c->idx, codec, si) < 0) {
        decoder_failed(c, s, codec, frees);
        return 0;
    }
    vg_log("CAM%d%s: decoder %s %ux%u, %u refs", c->idx + 1, tag, vg_codec_name(codec), si->width,
           si->height, si->refs);
    atomic_store(&c->dec_holder, s->id);
    c->dec_info = *si;
    c->dec_codec = codec;
    c->dec_gen = s->norm.info_gen;
    c->dec_failed_at = 0;
    atomic_store(&c->dec_told, 0);
    if (s->id == S_MAIN) atomic_store(&c->main_tries, 0);
    return 1;
}

static long ms_since(const struct timespec *t)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - t->tv_sec) * 1000L + (now.tv_nsec - t->tv_nsec) / 1000000L;
}

/* Session s has just been given the decoder in the middle of a GOP: feed
 * it the GOP so far, the current AU being its last. Returns 0, or -1 if
 * the platform dropped one (then the next keyframe, as after any drop).
 * The platform decodes the pictures as fast as it can and keeps them off
 * the screen up to the present, where it can (hal_dec_catch_up): shown,
 * the picture runs fast for a moment. It takes a GOP in a few ms
 * where its queue has room; one that makes each picture wait for room
 * (Rockchip: up to 100 ms) is given up after REPLAY_MS, under dec_lock
 * as it runs, and at a stop. */
#define REPLAY_MS 500
#define REPLAY_SHOWN 3          /* this many at once are not seen to run */
static int dec_replay_all(channel_t *c, sess_t *s)
{
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (unsigned i = 0; i < s->gop.n; ++i) {
        vg_au_t au;
        gop_cache_get(&s->gop, i, &au);
        int slow = i && ms_since(&t0) > REPLAY_MS, rc = 0;
        if (s->stop || slow || (rc = hal_dec_send(c->idx, &au)) < 0) {
            if (rc == -2) {                     /* cannot take this stream: see dec_feed */
                decoder_failed(c, s, au.codec, atomic_load(&g_dec_frees) + 1);
                return -1;
            }
            if (!s->stop)
                vg_log("CAM%d%s: the GOP so far was not taken (%u of %u pictures%s); waiting for a keyframe",
                       c->idx + 1, s->id == S_SUB ? " sub" : "", i, s->gop.n, slow ? " in time" : "");
            return -1;
        }
    }
    vg_log("CAM%d%s: decoding from the GOP so far: %u pictures, %zu KB in %ld ms", c->idx + 1,
           s->id == S_SUB ? " sub" : "", s->gop.n, s->gop.len >> 10, ms_since(&t0));
    return 0;
}

static int dec_replay(channel_t *c, sess_t *s)
{
    int hide = s->gop.n > REPLAY_SHOWN;
    if (hide) hal_dec_catch_up(c->idx, 1);
    int rc = dec_replay_all(c, s);
    if (hide) hal_dec_catch_up(c->idx, 0);
    return rc;
}

/* One AU of session s, for the decoder. The session the tile wants takes
 * the decoder at once from its GOP so far, else at its keyframe; the other
 * one keeps feeding a decoder it holds until then, so the picture stays up
 * through a switch; off screen (VIEW_NONE) the holder gives it back. A
 * channel with no picture at all whose wanted stream has no GOP to start
 * from shows its sub-stream's meanwhile (back on screen with a full-size
 * tile, the main stream's GOP was not kept). */

/* The Mode's largest picture (channels_set_dec_cap): pixels, 0 none. */
static uint64_t g_cap_px;
static unsigned g_cap_w, g_cap_h;

static void dec_feed(sess_t *s, const vg_au_t *au)
{
    channel_t *c = s->c;
    /* The main stream's size is the camera's shape, also while the
     * sub-stream is on screen. */
    if (s->id == S_MAIN && s->norm.info_gen &&
        (!c->main_known || memcmp(&c->main_info, &s->norm.info, sizeof c->main_info))) {
        pthread_mutex_lock(c->dec_lock);
        c->main_info = s->norm.info;
        c->main_known = 1;
        aspect_update(c);
        const hal_caps_t *hc = hal_caps();
        int big = hc->dec_max_w && hc->dec_max_h &&
                  (s->norm.info.width > hc->dec_max_w || s->norm.info.height > hc->dec_max_h);
        /* over the Mode's largest picture: no decoder memory was laid out for it */
        int capped = !big && g_cap_px && (uint64_t)s->norm.info.width * s->norm.info.height > g_cap_px;
        atomic_store(&c->main_capped, capped);
        big |= capped;
        if (atomic_exchange(&c->main_big, big) != big) {
            if (big && capped)
                vg_log("CAM%d: its main stream (%ux%u) is over the mode's largest picture (%ux%u): %s", c->idx + 1,
                       s->norm.info.width, s->norm.info.height, g_cap_w, g_cap_h,
                       c->has_sub ? "the sub-stream shown at every size" : "no picture");
            else if (big)
                vg_log("CAM%d: its main stream (%ux%u) is over the decoder's %ux%u: %s", c->idx + 1,
                       s->norm.info.width, s->norm.info.height, hc->dec_max_w, hc->dec_max_h,
                       c->has_sub ? "the sub-stream shown at every size" : "no picture");
            view_again(c);
        }
        pthread_mutex_unlock(c->dec_lock);
    }
    if (s->id == S_MAIN && atomic_load(&c->main_refused)) {
        pthread_mutex_lock(c->dec_lock);
        if ((atomic_load(&g_dec_frees) != c->main_ref_frees && health_now_ms() >= c->main_ref_at) || !sub_live(c)) {
            atomic_store(&c->main_refused, 0);
            view_again(c);
        }
        pthread_mutex_unlock(c->dec_lock);
    }
    int view = atomic_load(&c->view), viewed = view == s->id;
    int gop = gop_cache_ready(&s->gop) && s->gop.gen == s->norm.info_gen;
    int stand_in = !viewed && view != VIEW_NONE && s->id == S_SUB && gop &&
                   !atomic_load(&c->s[view].gop_ok);
    if (!viewed && !stand_in && atomic_load(&c->dec_holder) != s->id) {
        s->dec_ok = 0;
        s->was_viewed = 0;
        s->wait_ms = 0;             /* off screen: no tile waits */
        return;
    }
    pthread_mutex_lock(c->dec_lock);
    if (lent(c->idx)) {
        /* Playback has its decoder (channels_lend): the GOP cache and the
         * recording go on, the picture comes back at channels_reclaim. */
        s->dec_ok = 0;
        s->was_viewed = 0;
        s->wait_ms = 0;
        pthread_mutex_unlock(c->dec_lock);
        return;
    }
    int holder = atomic_load(&c->dec_holder);
    stand_in = stand_in && holder == VIEW_NONE;
    if (viewed && !s->was_viewed) c->dec_failed_at = 0;  /* back on screen: try at once */
    s->was_viewed = viewed;
    if (view == VIEW_NONE) {
        decoder_close(c);
        s->dec_ok = 0;
    } else if ((viewed || stand_in) && holder != s->id && !au->key && gop) {
        /* The GOP holds this AU too. */
        s->dec_ok = decoder_ensure(c, s, s->gop.codec) && dec_replay(c, s) == 0;
    } else {
        if (au->key)
            s->dec_ok = viewed || stand_in ? decoder_ensure(c, s, au->codec)
                                           : c->dec_codec == au->codec && c->dec_gen == s->norm.info_gen;
        /* A dropped AU breaks the reference chain: wait for the next
         * keyframe instead of feeding pictures that cannot decode. */
        if (s->dec_ok && atomic_load(&c->dec_holder) == s->id) {
            int rc = hal_dec_send(c->idx, au);
            if (rc < 0) s->dec_ok = 0;
            /* Only decoding showed it cannot take this stream: as if it
             * had not opened, rather than fed again at every keyframe.
             * Our own close is no news for the retry. */
            if (rc == -2) decoder_failed(c, s, au->codec, atomic_load(&g_dec_frees) + 1);
        }
    }
    /* The tile waits for this stream's next keyframe (no GOP to start
     * from, a picture dropped, a decoder opened again): the camera is
     * asked for one rather than waited for, up to a GOP. Not while there
     * is no decoder to be had, nor while a sub-stream waits for its main
     * stream's shape. */
    int failed = c->dec_failed_at && atomic_load(&c->dec_holder) == VIEW_NONE;
    if (viewed && !s->dec_ok && !au->key && !failed && !(s->id == S_SUB && !c->main_known)) {
        key_req_want(&s->src->key);
        if (!s->wait_ms) s->wait_ms = health_now_ms();
    } else if (!viewed || s->dec_ok) {
        /* How long the tile waited for a keyframe: what asking for one
         * saves, and what it costs when the camera does not answer. */
        if (viewed && s->wait_ms)
            vg_log("CAM%d%s: decoding at a keyframe, %llu ms after its tile wanted one", c->idx + 1,
                   s->id == S_SUB ? " sub" : "", health_now_ms() - s->wait_ms);
        s->wait_ms = 0;
    }
    pthread_mutex_unlock(c->dec_lock);
}

/* Keep AU au in session s's GOP, if its GOP is kept: for the decoder
 * (`dec`), the sub-stream's always and the main stream's while the tile
 * is on screen; for a server's taps (stream_tap.h), while one is open, or
 * while one stands by and the cache has room to spare. Returns whether
 * the GOP holds au now, as its last AU. */
static int gop_keep(sess_t *s, au_blk_share_t *sh, int dec)
{
    const vg_au_t *au = sh->au;
    channel_t *c = s->c;
    int need = dec && (s->id == S_SUB || atomic_load(&c->on_screen));
    int tap = stream_tap_keep(c->idx, s->id == S_SUB);
    /* Spare room: a GOP only a server might want waits while the caches
     * hold half their budget, and one of a stream being watched while they
     * hold three quarters (every camera's may be, both streams), so they
     * never take what a decoder needs. */
    if (!need && tap && au->key &&
        gop_cache_used() > gop_cache_budget() / 4 * (tap == TAP_KEEP_SPARE ? 2 : 3))
        tap = 0;
    if (!need && !tap) {
        if (gop_cache_holds(&s->gop)) gop_cache_free(&s->gop);
        atomic_store(&s->gop_ok, 0);
        return 0;
    }
    int whole = gop_cache_ready(&s->gop);          /* the last GOP, until this keyframe */
    /* kept as the block the recorder and the servers share, unless it
     * waits for a keyframe (nothing kept) */
    int rc = gop_cache_add(&s->gop, au->key || s->gop.valid ? au_blk_share(sh) : au, s->norm.info_gen);
    atomic_store(&s->gop_ok, gop_cache_ready(&s->gop));
    if (rc == GOP_KEPT || rc == GOP_IDLE) {
        if (au->key && whole) s->gop_told = 0;     /* said again once one fitted */
        return rc == GOP_KEPT;
    }
    if (s->gop_told || (!need && tap != TAP_KEEP_MUST)) return 0;
    s->gop_told = 1;
    if (rc == GOP_OVER_CAP)
        vg_log("CAM%d%s: its GOP is over %zu KB, not kept: a switch to it waits for a keyframe",
               c->idx + 1, s->id == S_SUB ? " sub" : "", s->gop.limit >> 10);
    else
        vg_log("CAM%d%s: the %zu KB for every channel's GOP are taken: a switch to it waits for a keyframe",
               c->idx + 1, s->id == S_SUB ? " sub" : "", gop_cache_budget() >> 10);
    return 0;
}

/* Close the open segment (caller holds c->lock); report a lost tail. */
static void rec_close(channel_t *c)
{
    if (seg_close(&c->seg) < 0) {
        vg_log("CAM%d: closing a recording failed; its last data is lost", c->idx + 1);
        events_push(c->idx + 1, "REC failed");
    }
}

/* ---- recording (the main session) ----------------------------------------- */

/* Set up recording into c->rec_dir, if it may go there (rec_place.h): never
 * into a directory that would land on the root filesystem or in RAM, so a
 * disk that is not mounted (yet, or any more) leaves recording off and
 * reported, not written to the flash. Called when the channel starts and
 * again every REC_RETRY_SECS at a keyframe while recording is off, so it
 * starts by itself once the disk is there. Takes c->lock. */
static void rec_setup(channel_t *c, vg_codec_t codec)
{
    char why[PATH_MAX_WHY], prefix[16];
    int ch = c->idx + 1;
    rec_place_t p = rec_place_check(c->rec_dir, c->allow_rootfs, NULL, why, sizeof why);
    snprintf(prefix, sizeof prefix, "CAM%d", ch);
    pthread_mutex_lock(c->lock);
    if (p == REC_PLACE_OK) {
        if (seg_init(&c->seg, c->rec_dir, prefix, c->seg_secs, c->keep) == 0) {
            seg_set_overwrite(&c->seg, !c->stop_when_full);
            seg_set_quota(&c->seg, c->quota_bytes, c->quota_age);
            if (codec != VG_CODEC_NONE) seg_set_ext(&c->seg, codec == VG_CODEC_H264 ? "h264" : "h265");
            c->rec_on = 1;
            c->rec_fail_told = 0;
            c->st.rec_state[0] = 0;         /* set up: channels_status says how it goes */
        } else {
            snprintf(why, sizeof why, "cannot create %s: %s", c->rec_dir, strerror(errno));
            p = REC_PLACE_ERROR;
        }
    }
    if (p != REC_PLACE_OK) snprintf(c->st.rec_state, sizeof c->st.rec_state, "%s", rec_place_name(p));
    pthread_mutex_unlock(c->lock);
    if (c->rec_told && p == c->rec_place) return;
    c->rec_place = p;
    c->rec_told = 1;
    if (p == REC_PLACE_OK) {
        vg_log("CAM%d: recording into %s, on %s", ch, c->rec_dir, why);
        events_push(ch, "REC on");
    } else {
        vg_log("CAM%d: not recording into %s: %s; trying again every %d s", ch, c->rec_dir, why,
               REC_RETRY_SECS);
        events_push(ch, "REC %s", rec_place_name(p));
    }
}

/* Recording is off: try again at a keyframe every REC_RETRY_SECS. */
static void rec_retry(channel_t *c, vg_codec_t codec)
{
    time_t now = vg_mono_s();
    if (now - c->rec_retry_at < REC_RETRY_SECS) return;
    c->rec_retry_at = now;
    rec_setup(c, codec);
}

/* While recording: is the directory still where it may record? Asked
 * before every new segment and after a failed write, at most once a second
 * (each is a stat and a read of mountinfo). A disk that was pulled or
 * unmounted leaves the mount point behind on the root filesystem; a new
 * segment opened there would go onto the flash. So recording goes off and
 * waits for the disk as at the start, rather than trying the files again. */
static void rec_check(channel_t *c)
{
    time_t now = vg_mono_s();
    if (now == c->rec_checked_at) return;
    c->rec_checked_at = now;
    char why[PATH_MAX_WHY];
    rec_place_t p = rec_place_check(c->rec_dir, c->allow_rootfs, NULL, why, sizeof why);
    if (p == REC_PLACE_OK) return;
    pthread_mutex_lock(c->lock);
    seg_close(&c->seg);                 /* its tail is lost with the disk */
    c->rec_on = 0;
    snprintf(c->st.rec_state, sizeof c->st.rec_state, "%s", rec_place_name(p));
    pthread_mutex_unlock(c->lock);
    c->rec_retry_at = now;
    c->rec_place = p;
    vg_log("CAM%d: recording stopped: %s; trying again every %d s", c->idx + 1, why, REC_RETRY_SECS);
    events_push(c->idx + 1, "REC %s", rec_place_name(p));
}


/* ---- what keeps a set-up recording from writing ------------------------------ */

/* channels_rec_hold: a directory no channel may record into now. */
static pthread_mutex_t g_hold_lock = PTHREAD_MUTEX_INITIALIZER;
static char            g_hold[192];

static int under(const char *dir, const char *top)
{
    size_t n = strlen(top);
    while (n > 1 && top[n - 1] == '/') --n;
    return n && !strncmp(dir, top, n) && (dir[n] == 0 || dir[n] == '/');
}

static int held(const char *dir)
{
    pthread_mutex_lock(&g_hold_lock);
    int h = g_hold[0] && under(dir, g_hold);
    pthread_mutex_unlock(&g_hold_lock);
    return h;
}

/* A motion slot between events: the stream goes to the pre-record
 * buffer (rec_store_pre), not to the disk. */
#define REC_WAIT_MOTION "waiting for motion"

/* Why session s must not write now ("" when it may): the hold, the
 * stream's Record Mode (stop), the Record week (an event half hour
 * records while an event of its kinds lasts and record.post_s after, or
 * while an alarm's record action says so: rec_sched_record).
 * Looked at once a second, and when rec_sched says something changed. */
static const char *rec_blocked(channel_t *c, sess_t *s, time_t now)
{
    /* At once when an event begins or ends: the pre-record buffer covers
     * pre_s before the AU that flushes it. */
    unsigned gen = rec_sched_gen(c->idx);
    if (now == s->rec_why_at && gen == s->rec_sched_gen) return NULL;  /* unchanged */
    s->rec_why_at = now;
    s->rec_sched_gen = gen;
    if (held(c->rec_dir)) return "paused";
    switch (rec_sched_record(c->idx, s->id == S_SUB, now)) {
    case REC_STOPPED: return "stopped";
    case REC_OFF: return "schedule off";
    case REC_WAIT: return REC_WAIT_MOTION;
    default:
        /* Recorded for an event or all the time: a segment of each kind
         * (record.block). */
        rec_store_kind(c->idx, s->id, rec_sched_by_event(c->idx, s->id == S_SUB, now));
        return "";
    }
}

int channels_rec_hold(const char *dir, int timeout_ms)
{
    pthread_once(&g_once, locks_init);
    pthread_mutex_lock(&g_hold_lock);
    snprintf(g_hold, sizeof g_hold, "%s", dir);
    pthread_mutex_unlock(&g_hold_lock);
    int open = rec_store_hold(dir, timeout_ms);
    if (open) return open;
    for (int waited = 0;; waited += 100) {
        open = 0;
        for (int i = 0; i < CHANNEL_MAX; ++i) {
            channel_t *c = &g_ch[i];
            pthread_mutex_lock(&g_locks[i]);
            open += c->active && c->rec_on && c->seg.f && under(c->rec_dir, dir);
            pthread_mutex_unlock(&g_locks[i]);
        }
        if (!open || waited >= timeout_ms) break;
        usleep(100 * 1000);
    }
    return open;
}

int channels_rec_held(const char *dir)
{
    pthread_mutex_lock(&g_hold_lock);
    int held = g_hold[0] && under(dir, g_hold);
    pthread_mutex_unlock(&g_hold_lock);
    return held;
}

void channels_rec_release(void)
{
    pthread_mutex_lock(&g_hold_lock);
    g_hold[0] = 0;
    pthread_mutex_unlock(&g_hold_lock);
    rec_store_release();
}

/* A stream into the pool: the writer thread does the rest. The schedule
 * and the hold are looked at once a second, and apply to the main stream
 * and the sub-stream alike (a motion slot records both while a detection
 * or an alarm's record action lasts); a stream that stops being recorded
 * tells the writer, so what follows is a new span. In a motion slot
 * between events each stream goes to its pre-record buffer instead,
 * which the next recorded AU flushes ahead of it: the recording begins
 * record.pre_s before the event, and one that stops for less than that
 * goes on as one span (rec_pre.h). Never waits: the store copies the AU
 * into its queue (rec_store_put). */
static void rec_feed(channel_t *c, sess_t *s, au_blk_share_t *sh)
{
    if (!c->rec_on) return;
    int sub = s->id == S_SUB;
    char *why_now = sub ? c->sub_rec_why : c->rec_why;
    const char *tag = sub ? " sub" : "";
    if (sub) {
        /* record_sub switched on or off, without a restart */
        int on = atomic_load(&c->rec_sub);
        if (on != s->rec_was_on) {
            s->rec_was_on = on;
            s->rec_why_at = 0;
            pthread_mutex_lock(c->lock);
            why_now[0] = 0;
            pthread_mutex_unlock(c->lock);
            if (!on) {
                rec_store_break(c->idx, 1);
                vg_log("CAM%d: sub-stream no longer recorded", c->idx + 1);
            } else {
                vg_log("CAM%d: recording the sub-stream too", c->idx + 1);
            }
        }
        if (!on) return;
    }
    const char *why = rec_blocked(c, s, time(NULL));
    if (why) {
        pthread_mutex_lock(c->lock);
        int was = why_now[0] != 0, was_waiting = !strcmp(why_now, REC_WAIT_MOTION);
        if (*why) snprintf(why_now, sizeof c->rec_why, "%s", why);
        else why_now[0] = 0;
        pthread_mutex_unlock(c->lock);
        if (*why && !was) vg_log("CAM%d%s: not recording: %s", c->idx + 1, tag, why);
        /* Off or paused: what follows is a new span, and nothing kept
         * from before goes into it. */
        if (*why && strcmp(why, REC_WAIT_MOTION) && (!was || was_waiting)) rec_store_break(c->idx, s->id);
        rec_stream_status_t rs;
        rec_store_stream(c->idx, s->id, &rs);
        if (rs.full != s->rec_full_told) {
            s->rec_full_told = rs.full;
            if (rs.full) {
                vg_log("CAM%d%s: the disk is full; recording stops until there is room (record.on_full: stop)",
                       c->idx + 1, tag);
                if (!sub) events_push(c->idx + 1, "REC disk full");
            } else {
                vg_log("CAM%d%s: room on the disk again; recording", c->idx + 1, tag);
                if (!sub) events_push(c->idx + 1, "REC on");
            }
        }
        if (rs.failed != s->rec_fail_told) {
            s->rec_fail_told = rs.failed;
            if (rs.failed) {
                vg_log("CAM%d%s: recording failed", c->idx + 1, tag);
                events_push(c->idx + 1, "REC failed");     /* either stream: the disk failed it */
            }
        }
    }
    /* the queue and the pre-record keep the session's block, not a copy */
    if (!why_now[0]) rec_store_put(c->idx, s->id, au_blk_share(sh));
    else if (!strcmp(why_now, REC_WAIT_MOTION)) rec_store_pre(c->idx, s->id, au_blk_share(sh));
}

/* ---- per-session thread --------------------------------------------------- */

static void on_au(void *user, const vg_au_t *au)
{
    sess_t *s = user;
    channel_t *c = s->c;

    if (au->key) {
        long ms = key_req_seen(&s->src->key, (int64_t)health_now_ms());
        if (ms >= 0)
            vg_log("CAM%d%s: keyframe %ld ms after asking (%s)", c->idx + 1, s->id == S_SUB ? " sub" : "", ms,
                   s->src->key_how ? s->src->key_how : "?");
    }
    int dec = g_can_decode && !s->src->ops->self_displayed;
    /* One block of the AU for all that keep it (au_blk.h), made by the
     * first that does. */
    au_blk_share_t sh;
    au_blk_share_init(&sh, au);
    int in_gop = gop_keep(s, &sh, dec);
    if (dec) dec_feed(s, au);
    /* A server's client that opened with no GOP to start from waits for
     * the next keyframe: asked for. */
    int sub = s->id == S_SUB, viewed = stream_tap_clients(c->idx, sub) > 0;
    if (stream_tap_feed(c->idx, sub, viewed ? au_blk_share(&sh) : au_blk_shared(&sh), &s->norm.info, s->norm.info_gen,
                        in_gop ? &s->gop : NULL))
        key_req_want(&s->src->key);
    if (au->key && s->norm.info_gen) {
        pthread_mutex_lock(c->lock);
        s->width = s->norm.info.width;
        s->height = s->norm.info.height;
        s->refs = s->norm.info.refs;
        pthread_mutex_unlock(c->lock);
        /* The camera's shape for the status (the web's Live): also where
         * nothing is decoded here (dec_feed keeps the screen's own). */
        if (s->id == S_MAIN) {
            vg_ratio_t a = aspect_of_stream(&s->norm.info);
            atomic_store(&c->cam_aspect, (uint64_t)a.w << 32 | a.h);
        }
    }
    ++s->frames;
    if (c->store) rec_feed(c, s, &sh);
    au_blk_share_done(&sh);
    if (c->store || s->id != S_MAIN) return;    /* else a local input: the main stream's segments */

    if (!c->rec_on && c->rec_dir[0] && au->key) rec_retry(c, au->codec);
    if (c->rec_on) {
        const char *why = rec_blocked(c, s, time(NULL));
        if (why) {
            pthread_mutex_lock(c->lock);
            int was = c->rec_why[0] != 0 && strcmp(c->rec_why, "disk full") != 0;
            if (*why) {
                if (c->seg.f) rec_close(c);
                snprintf(c->rec_why, sizeof c->rec_why, "%s", why);
            } else if (was) {
                c->rec_why[0] = 0;          /* "disk full" is seg_write's to clear */
            }
            pthread_mutex_unlock(c->lock);
            if (*why && !was) vg_log("CAM%d: not recording: %s", c->idx + 1, why);
        }
        if (c->rec_why[0] && strcmp(c->rec_why, "disk full") != 0) return;
    }
    /* A keyframe that will open a new segment (seg_write's own test). */
    if (c->rec_on && au->key && (!c->seg.f || time(NULL) - c->seg.seg_start >= c->seg.seg_secs))
        rec_check(c);
    if (c->rec_on) {
        pthread_mutex_lock(c->lock);
        int was_open = c->seg.f != NULL;
        int rc = seg_write(&c->seg, au->data, au->len, au->key);
        int is_open = c->seg.f != NULL;
        if (rc == SEG_FULL) snprintf(c->rec_why, sizeof c->rec_why, "disk full");
        else if (!strcmp(c->rec_why, "disk full")) c->rec_why[0] = 0;
        pthread_mutex_unlock(c->lock);
        if (rc == SEG_FULL) {
            if (!c->full_told) {
                vg_log("CAM%d: the disk is full; recording stops until there is room (record.on_full: stop)",
                       c->idx + 1);
                events_push(c->idx + 1, "REC disk full");
                c->full_told = 1;
            }
            return;
        }
        if (c->full_told) {
            vg_log("CAM%d: room on the disk again; recording", c->idx + 1);
            events_push(c->idx + 1, "REC on");
            c->full_told = 0;
        }
        if (rc < 0 && !c->rec_fail_told) {
            vg_log("CAM%d: recording failed", c->idx + 1);
            events_push(c->idx + 1, "REC failed");
            c->rec_fail_told = 1;
        } else if (rc == 0 && is_open && !was_open) {
            c->rec_fail_told = 0;
        }
        if (rc < 0) rec_check(c);
    }
}

/* An audio frame of the main session's camera: to the taps (vigild's
 * servers, the HDMI sound), to the recording, and what it is to the status. Nothing here
 * blocks or touches the video. The sub-stream's sound (when the camera
 * puts some in it) goes only into the sub-stream's recording, as track 2
 * of its chunks: the taps and the status are the main stream's. */
static void on_audio(void *user, const vg_audio_t *a)
{
    sess_t *s = user;
    channel_t *c = s->c;
    if (s->id == S_SUB) {
        if (c->store && c->rec_on && atomic_load(&c->rec_sub) && s->rec_was_on) {
            if (!c->sub_rec_why[0]) rec_store_put_audio(c->idx, 1, a);
            else if (!strcmp(c->sub_rec_why, REC_WAIT_MOTION)) rec_store_pre_audio(c->idx, 1, a);
        }
        return;
    }
    time_t now = vg_mono_s();
    if (!s->audio_on || now != s->last_audio || !audio_info_same(&s->audio, a->info)) {
        pthread_mutex_lock(c->lock);
        s->audio = *a->info;
        s->audio_on = 1;
        pthread_mutex_unlock(c->lock);
    }
    s->last_audio = now;
    stream_tap_feed_audio(c->idx, a);
    /* Recorded with the pictures, as track 2 of their chunk: whatever
     * holds the pictures back (the schedule, a hold) holds it too, and
     * between events it goes to the pre-record buffer with them. */
    if (s->id == S_MAIN && c->store && c->rec_on) {
        if (!c->rec_why[0]) rec_store_put_audio(c->idx, 0, a);
        else if (!strcmp(c->rec_why, REC_WAIT_MOTION)) rec_store_pre_audio(c->idx, 0, a);
    }
}

/* Its sound stopped (the connection ended, or none for LIVE_SECS). */
static void audio_gone(sess_t *s)
{
    if (!s->audio_on) return;
    pthread_mutex_lock(s->c->lock);
    s->audio_on = 0;
    memset(&s->audio, 0, sizeof s->audio);
    pthread_mutex_unlock(s->c->lock);
    stream_tap_feed_audio(s->c->idx, NULL);
}

/* Raw AU from the source: (re)start normalization on a codec change. */
/* Whether how its pictures come tells of the camera's link: not a local
 * input, nor what comes in pieces by its nature (HLS) or through a server. */
static int is_server(const channel_t *c);
static int link_told(const channel_t *c) { return !c->self_displayed && !is_server(c); }

static void on_raw_au(void *user, const vg_au_t *au)
{
    sess_t *s = user;
    channel_t *c = s->c;
    if (au->codec == VG_CODEC_NONE) return;
    /* Only video counts as "the camera is alive": RTCP, audio or info
     * packets must not hold off the no-data reconnect. */
    s->last_video = vg_mono_s();
    ++s->frames_total;
    s->bytes += au->len;
    unsigned long long came = health_now_ms();
    if (link_told(c)) link_late_push(&s->late, au->pts_us, (int64_t)came);
    if (au->codec != s->norm.codec) {
        au_norm_free(&s->norm);
        au_norm_init(&s->norm, au->codec);
        pthread_mutex_lock(c->lock);
        if (s->id == S_MAIN) {
            rec_close(c);
            seg_set_ext(&c->seg, au->codec == VG_CODEC_H264 ? "h264" : "h265");
        }
        s->codec = au->codec;
        pthread_mutex_unlock(c->lock);
    }
    au_norm_push(&s->norm, au, on_au, s);
    /* Just connected mid-GOP, or after a loss: nothing of this stream is
     * recorded, decoded or served before its next keyframe. (A source's
     * own key flag is not to be trusted: RTP's is never set; au_norm's
     * is.) */
    if (s->norm.need_key) key_req_want(&s->src->key);
    /* Held up here (the disk, the decoder), not on the way. */
    if (health_now_ms() - came > LATE_MS / 4) link_late_restart(&s->late);
}

/* Between two polls: a keyframe asked of the camera, if one is wanted
 * and due (key_req.h). */
static void key_tick(sess_t *s)
{
    source_t *src = s->src;
    if (source_keyframe_tick(src, (int64_t)health_now_ms()) != KEY_DUE_IGNORED) return;
    if (!s->key_told)
        vg_log("CAM%d%s %s: no keyframe came for %d requests in a row (%s): not asked again on this connection",
               s->c->idx + 1, s->id == S_SUB ? " sub" : "", src->host, KEY_IGNORED_N,
               src->key_how ? src->key_how : "?");
    s->key_told = 1;
}

/* The camera named the channel (source.h, title): the name the tile shows
 * while the configuration gives none. Either session may hear it first. */
static void take_title(sess_t *s)
{
    channel_t *c = s->c;
    s->title_taken = 1;
    pthread_mutex_lock(c->lock);
    int news = strcmp(c->title, s->src->title) != 0;
    if (news) snprintf(c->title, sizeof c->title, "%s", s->src->title);
    pthread_mutex_unlock(c->lock);
    if (news) vg_log("CAM%d: the camera calls it \"%s\"", c->idx + 1, s->src->title);
}

static void sleep_interruptible(volatile int *stop, int secs)
{
    for (int i = 0; i < secs * 10 && !*stop; ++i) usleep(100 * 1000);
}

static void *sess_thread(void *arg)
{
    sess_t *s = arg;
    channel_t *c = s->c;
    int ch = c->idx + 1, backoff = 1, told_fail = 0, main = s->id == S_MAIN;
    const char *tag = main ? "" : " sub";
    vg_thread_name("cam%d-%s", ch, main ? "main" : "sub");
    /* The watchdog's (health.h): this loop also feeds the decoder, so a
     * decoder call that never returns stops the beats too. */
    char hname[HEALTH_NAME];
    snprintf(hname, sizeof hname, "CAM%d %s", ch, main ? "main" : "sub");
    int hb = health_add(hname, HEALTH_SESSION_MS);

    while (!s->stop) {
        health_beat(hb);
        set_state(s, 0, CH_CONNECTING, "CONNECTING");
        /* A change said before this connection starts is in what it gets;
         * one said while it connects may not be (the camera described its
         * stream first): that one stays for the loop below. */
        /* ... and the camera's shape of before goes with it (also for a
         * change said while waiting to reconnect) */
        if (atomic_exchange(&s->kick, 0) && main) atomic_store(&c->cam_aspect, 0);
        int opened = s->src->ops->open(s->src) == 0;
        if (!main && atomic_exchange(&c->sub_absent, s->src->absent) != s->src->absent) {
            pthread_mutex_lock(&g_tile_lock);
            view_set(c, c->idx);
            pthread_mutex_unlock(&g_tile_lock);
        }
        if (!opened) {
            set_state(s, 0, fail_state(s->src->fail), "%.40s", s->src->err);
            if (!told_fail) {
                vg_log("CAM%d%s %s: %s", ch, tag, s->src->host, s->src->err);
                if (main) events_push(ch, "down");
            }
            told_fail = 1;
            sleep_interruptible(&s->stop, backoff);
            if (backoff < RECONNECT_MAX_SECS) backoff *= 2;
            continue;
        }
        backoff = 1;
        told_fail = 0;
        key_req_reset(&s->src->key);

        /* A new stream: same codec keeps the cache but waits for a keyframe. */
        if (s->src->codec != VG_CODEC_NONE && s->src->codec != s->norm.codec) {
            au_norm_free(&s->norm);
            au_norm_init(&s->norm, s->src->codec);
        } else {
            au_norm_reset(&s->norm);
        }
        for (int i = 0; i < s->src->ps_n; ++i) au_norm_add_param_set(&s->norm, s->src->ps[i], s->src->ps_len[i]);
        if (s->norm.codec != VG_CODEC_NONE) {
            pthread_mutex_lock(c->lock);
            if (main) seg_set_ext(&c->seg, s->norm.codec == VG_CODEC_H264 ? "h264" : "h265");
            s->codec = s->norm.codec;
            pthread_mutex_unlock(c->lock);
        }
        pthread_mutex_lock(c->dec_lock);
        if (atomic_load(&c->dec_holder) == s->id) hal_dec_reset(c->idx);
        if (atomic_load(&c->view) == s->id) c->dec_failed_at = 0;
        pthread_mutex_unlock(c->dec_lock);
        s->dec_ok = 0;

        vg_log("CAM%d%s %s: online", ch, tag, s->src->host);
        if (main) events_push(ch, "online");
        if (main) onvif_time_online(c->idx);
        /* Live at its first frame, not at the login: a camera that takes
         * the claim and then sends nothing is not live meanwhile. */
        set_state(s, 0, CH_CONNECTING, "waiting for video");

        unsigned long long rate_t0 = health_now_ms();
        s->last_video = vg_mono_s();
        s->frames_total = 0;
        s->bytes = 0;
        int nosig = 0;                  /* the source said no signal (a local input) */
        char sig_said[sizeof s->src->signal] = "";
        while (!s->stop) {
            health_beat(hb);
            int rc = s->src->ops->poll(s->src, on_raw_au, s);
            if (rc >= 0) key_tick(s);
            time_t now = vg_mono_s();
            if (main && c->self_displayed) sig_note(c, s->src);
            if (s->src->title[0] && !s->title_taken) take_title(s);
            if (atomic_exchange(&s->kick, 0)) {
                /* A stream whose codec or size changed may not say so in
                 * band (an RTSP session keeps its SDP): a new connection
                 * describes it afresh. */
                vg_log("CAM%d%s %s: the camera's encoding changed: connecting again", ch, tag, s->src->host);
                set_state(s, 0, CH_CONNECTING, "CONNECTING");
                /* the old shape no longer holds: unknown until the new
                 * stream's first keyframe (on_au), the web meanwhile at
                 * the picture's own */
                if (main) atomic_store(&c->cam_aspect, 0);
                break;
            }
            if (rc < 0) {
                vg_log("CAM%d%s %s: %s", ch, tag, s->src->host, s->src->err);
                if (main) events_push(ch, "offline");
                set_state(s, 0, fail_state(s->src->fail), "%.40s", s->src->err);
                break;
            }
            if (now - s->last_video >= NO_DATA_SECS) {
                /* Reconnect. No frame at all since connecting: the camera
                 * sends nothing the source reads as H.264 or H.265. */
                vg_log("CAM%d%s %s: no video for %d s, %u frames since connecting", ch, tag, s->src->host,
                       NO_DATA_SECS, s->frames_total);
                if (main) events_push(ch, "offline");
                set_state(s, 0, CH_NO_VIDEO, "no video for %d s", NO_DATA_SECS);
                break;
            }
            /* Rate over 2 s: cameras deliver in bursts over TCP, so a
             * one-second sample reads 0 or half the rate now and then.
             * Timed in milliseconds: whole seconds of time() made the
             * window anything from 1 to 3 s while counted as 2, and a
             * steady 25 fps read from 13 to 37 (a DVR input, on a board). */
            unsigned long long ms = health_now_ms();
            if (ms - rate_t0 >= 2000) {
                unsigned long long el = ms - rate_t0;
                pthread_mutex_lock(c->lock);
                s->fps = (unsigned)((s->frames * 1000ull + el / 2) / el);
                s->frames = 0;
                s->kbps = (unsigned)(s->bytes * 8 / el);
                /* The mean of the samples so far, then a moving average:
                 * a VBR camera's 2 s rate swings with the scene, an
                 * estimate of the days a disk keeps wants the long one. */
                s->n_avg += s->n_avg < KBPS_AVG_N;
                s->kbps_avg += (s->kbps - s->kbps_avg) / s->n_avg;
                s->bytes = 0;
                s->slow_link = link_late_slow(&s->late, (int64_t)ms);
                pthread_mutex_unlock(c->lock);
                rate_t0 = ms;
            }
            if (s->audio_on && now - s->last_audio >= LIVE_SECS) audio_gone(s);
            /* A local input with no camera on it: its encoder still sends
             * (the decoder chip's blank picture), but the channel has no
             * video, and says so until a signal comes. */
            if (s->src->no_signal != nosig) {
                nosig = s->src->no_signal;
                vg_log("CAM%d%s %s: %s", ch, tag, s->src->host, nosig ? "no signal" : "signal");
                if (main) events_push(ch, nosig ? "no signal" : "signal");
                if (nosig) set_state(s, 0, CH_NO_VIDEO, "no signal");
                else set_state(s, s->frames_total && now - s->last_video < LIVE_SECS, s->frames_total ? CH_LIVE : CH_CONNECTING,
                               "%s", s->src->signal);
            }
            if (nosig) continue;
            /* What a local input's decoder chip detects there, as its state. */
            if (strcmp(sig_said, s->src->signal)) {
                snprintf(sig_said, sizeof sig_said, "%s", s->src->signal);
                pthread_mutex_lock(c->lock);
                if (s->status == CH_LIVE) snprintf(s->state, sizeof s->state, "%s", sig_said);
                pthread_mutex_unlock(c->lock);
            }
            /* Live = video within the last LIVE_SECS, not "fps > 0". */
            int live = s->frames_total && now - s->last_video < LIVE_SECS;
            if (s->frames_total && s->status == CH_CONNECTING) {
                set_state(s, live, CH_LIVE, "%s", sig_said);
            } else if (live != s->live) {
                pthread_mutex_lock(c->lock);
                s->live = live;
                pthread_mutex_unlock(c->lock);
            }
        }
        s->src->ops->close(s->src);
        audio_gone(s);
        /* The picture on screen was this stream's: it goes with the
         * connection rather than staying up as if live. */
        pthread_mutex_lock(c->dec_lock);
        if (atomic_load(&c->dec_holder) == s->id) {
            decoder_close(c);
            if (!s->stop) tile_blank(c);
        }
        pthread_mutex_unlock(c->dec_lock);
        if (c->store) rec_store_break(c->idx, s->id);
        pthread_mutex_lock(c->lock);
        if (main) rec_close(c);
        s->fps = 0;
        s->kbps = 0;
        s->live = 0;
        s->slow_link = 0;
        pthread_mutex_unlock(c->lock);
        link_late_restart(&s->late);
        /* The next connection starts at a keyframe: nothing to keep. */
        atomic_store(&s->gop_ok, 0);
        gop_cache_free(&s->gop);
        if (!s->stop) sleep_interruptible(&s->stop, 1);
    }
    /* A decoder this stream still holds goes with it. */
    pthread_mutex_lock(c->dec_lock);
    if (atomic_load(&c->dec_holder) == s->id) decoder_close(c);
    pthread_mutex_unlock(c->dec_lock);
    health_del(hb);
    atomic_store(&s->gop_ok, 0);
    gop_cache_free(&s->gop);
    pthread_mutex_lock(c->lock);
    s->done = 1;
    pthread_mutex_unlock(c->lock);
    return NULL;
}

/* ---- sessions (from the thread that calls channels_apply) --------------- */

static int sess_start(channel_t *c, int id, const cam_addr_t *a)
{
    sess_t *s = &c->s[id];
    s->src = source_create(a, c->idx);
    if (!s->src) return -1;
    s->c = c;
    s->id = id;
    s->stop = 0;
    s->src->stop = &s->stop;
    s->src->sub = id == S_SUB;
    s->key_told = 0;
    /* The sound is the main stream's: the recording's, and the one
     * connection that is there whatever the view. The sub-stream's, when
     * it has any, is recorded with it (cameras[].record_sub). */
    if (!c->audio_off) {
        s->src->audio = on_audio;
        s->src->audio_user = s;
    }
    /* The analytics metadata, the plates in it, comes with the main stream. */
    s->src->metadata = id == S_MAIN && c->metadata;
    s->audio_on = 0;
    memset(&s->audio, 0, sizeof s->audio);
    s->dec_ok = s->was_viewed = s->title_taken = 0;
    s->frames = 0;
    s->info_at = 0;
    au_norm_init(&s->norm, VG_CODEC_NONE);
    gop_cache_init(&s->gop, id == S_SUB ? GOP_SUB_MAX : GOP_MAIN_MAX);
    atomic_store(&s->gop_ok, 0);
    s->gop_told = 0;
    pthread_mutex_lock(c->lock);
    s->done = 0;
    s->status = CH_CONNECTING;
    snprintf(s->state, sizeof s->state, "CONNECTING");
    s->live = 0;
    s->fps = s->width = s->height = 0;
    s->kbps = 0;
    s->kbps_avg = 0;
    s->n_avg = 0;
    s->bytes = 0;
    s->slow_link = 0;
    memset(&s->late, 0, sizeof s->late);
    s->codec = VG_CODEC_NONE;
    pthread_mutex_unlock(c->lock);
    stream_tap_present(c->idx, id == S_SUB, 1);
    if (pthread_create(&s->thread, NULL, sess_thread, s) != 0) {
        stream_tap_present(c->idx, id == S_SUB, 0);
        source_destroy(s->src);
        s->src = NULL;
        au_norm_free(&s->norm);
        return -1;
    }
    pthread_mutex_lock(c->lock);
    s->thread_up = 1;
    pthread_mutex_unlock(c->lock);
    return 0;
}

/* Wait for a session told to stop (or ending by itself) and free it. */
static void sess_reap(channel_t *c, int id)
{
    sess_t *s = &c->s[id];
    if (!s->thread_up) return;
    pthread_join(s->thread, NULL);
    stream_tap_present(c->idx, id == S_SUB, 0);
    pthread_mutex_lock(c->lock);
    s->thread_up = 0;
    s->live = 0;
    s->fps = 0;
    s->kbps = 0;
    pthread_mutex_unlock(c->lock);
    source_destroy(s->src);
    s->src = NULL;
    au_norm_free(&s->norm);
}

/* The Mode's menus only or no display: no tile decodes (channels_set_no_tiles). */
static int g_no_tiles;

void channels_set_no_tiles(int on) { g_no_tiles = on != 0; }

/* The Mode's largest picture decoded: a main stream over it shows its
 * sub-stream (main_capped). */
void channels_set_dec_cap(unsigned w, unsigned h)
{
    g_cap_w = w;
    g_cap_h = h;
    g_cap_px = (uint64_t)w * h;
}

/* The largest tile, the first of equal ones. Only a view of the user's own
 * (views[]) has more than one over a quarter of the screen, and the Mode
 * lays the decoders' memory out for one main stream beside the sub-streams
 * (hal_mode.h): the largest shows it. */
static int largest_tile(void)
{
    int best = -1;
    unsigned long long most = 0;
    for (int i = 0; i < CHANNEL_MAX; ++i) {
        const vg_rect_t *t = &g_tiles[i];
        unsigned long long a = t->w > 0 && t->h > 0 ? (unsigned long long)t->w * (unsigned)t->h : 0;
        if (a > most) {
            most = a;
            best = i;
        }
    }
    return best;
}

/* The session whose picture tile i wants: the sub-stream in a tile of a
 * quarter of the screen or less, or one that is not the largest, if the
 * camera has one; the main stream in a larger one; none off screen where
 * decoders are scarce. */
static int view_for(const channel_t *c, int i)
{
    if (!g_can_decode || c->self_displayed) return VIEW_NONE;
    if (!g_have_tiles) return S_MAIN;
    const vg_rect_t *t = &g_tiles[i];
    if (t->w <= 0 || t->h <= 0) return g_shown_only ? VIEW_NONE : S_MAIN;
    int has_sub = c->has_sub && !atomic_load(&c->sub_absent);
    if (has_sub && g_screen_area && (unsigned long long)t->w * (unsigned)t->h * 4 <= g_screen_area)
        return S_SUB;
    if (has_sub && (atomic_load(&c->main_big) || atomic_load(&c->main_refused) || largest_tile() != i)) return S_SUB;
    return S_MAIN;
}

static void view_set(channel_t *c, int i)
{
    atomic_store(&c->on_screen, g_have_tiles && g_tiles[i].w > 0 && g_tiles[i].h > 0);
    atomic_store(&c->view, view_for(c, i));
}

/* Set every channel's view: the sessions see it at their next AU. */
static void views_update(void)
{
    for (int i = 0; i < CHANNEL_MAX; ++i)
        if (g_ch[i].active) view_set(&g_ch[i], i);
}

/* ---- public ---------------------------------------------------------------- */

static const char *str_or_empty(const char *s) { return s ? s : ""; }

/* The sub-stream of camera i in `cfg` (cam_addr_sub): 1 with `out` set,
 * 0 for none. */
static int sub_of(const channels_config_t *cfg, int i, cam_addr_t *out)
{
    memset(out, 0, sizeof *out);
    return cfg->cams[i] && cam_addr_sub(cfg->cams[i], out) == 0;
}

/* The sub-stream channel i runs: a camera's whenever it has one; a local
 * input's only while it is recorded (record_sub), as the platform's second
 * encoder costs its encoding budget (chmode.h counts it in the mode). */
static int sub_of_run(const channels_config_t *cfg, int i, int self_displayed, cam_addr_t *out)
{
    int has = sub_of(cfg, i, out);
    return has && (!self_displayed || cfg->record_sub[i]);
}

/* Does channel i run what `cfg` asks for? (The name and the sub-stream do
 * not count: they change without a restart.) */
static int slot_matches(const channel_t *c, const channels_config_t *cfg, int i)
{
    const cam_addr_t *a = i < cfg->n ? cfg->cams[i] : NULL;
    if (!c->active) return a == NULL;
    /* rec_dir "" is both "no recording" (NULL) and "the record targets'
     * store": the first target added to a recorder with none must start
     * the recording, so whether it is asked for counts too. */
    return a && cam_addr_same_stream(&c->cam, a) && !strcmp(c->rec_dir, str_or_empty(cfg->rec_dir)) &&
           c->rec_wanted == (cfg->rec_dir != NULL) &&
           c->seg_secs == cfg->seg_secs && c->keep == cfg->keep && c->allow_rootfs == cfg->allow_rootfs &&
           c->stop_when_full == cfg->stop_when_full && c->quota_bytes == cfg->quota_bytes[i] &&
           c->audio_off == !!cfg->audio_off[i] && c->metadata == !!cfg->metadata[i] &&
           c->quota_age == cfg->quota_age[i];
}

static void slot_stop(channel_t *c)
{
    for (int i = 0; i < S_N; ++i) c->s[i].stop = 1;
    onvif_ev_signal(c->onvif);
}

/* Tear down a channel whose sessions have been told to stop. */
static void slot_teardown(channel_t *c)
{
    for (int i = 0; i < S_N; ++i) sess_reap(c, i);
    onvif_ev_join(c->onvif);
    c->onvif = NULL;
    onvif_time_gone(c->idx);
    plate_mj_stop(c->majestic);
    c->majestic = NULL;
    /* The camera is gone: nothing it said goes on. */
    cam_events_clear(c->idx, CAM_EV_SRC_NETIP);
    cam_events_clear(c->idx, CAM_EV_SRC_ONVIF);
    cam_events_clear(c->idx, CAM_EV_SRC_DAHUA);
    cam_events_clear(c->idx, CAM_EV_SRC_HIK);
    pthread_mutex_lock(c->lock);
    c->active = 0;
    pthread_mutex_unlock(c->lock);
    pthread_mutex_lock(c->dec_lock);
    decoder_close(c);
    pthread_mutex_unlock(c->dec_lock);
    if (hal_caps()->display && !lent(c->idx)) hal_display_clear_tile(c->idx);
    pthread_mutex_lock(c->lock);
    rec_close(c);
    pthread_mutex_unlock(c->lock);
    if (c->store) {
        rec_store_break(c->idx, 0);
        rec_store_break(c->idx, 1);
    }
}

/* ---- events ------------------------------------------------------------------ */

static int is_netip(const channel_t *c) { return cam_is(&c->cam, "netip"); }
static int is_dahua(const channel_t *c) { return cam_is(&c->cam, "dahua"); }
static int is_hik(const channel_t *c) { return cam_is(&c->cam, "hikvision"); }
/* An RTMP or a web server is not the camera: its ONVIF is asked only when set. */
static int is_server(const channel_t *c)
{
    return cam_is(&c->cam, "rtmp") || cam_is(&c->cam, "rtmps") || cam_is(&c->cam, "hls") || cam_is(&c->cam, "hlss");
}

/* Where channel c's camera events come from, from the thread that calls
 * channels_apply: its NETIP connection's alarms (auto or netip, a NETIP
 * camera), its Dahua connection's events (auto, a Dahua camera), its ISAPI
 * alert stream (auto, a Hikvision camera: the source's own thread), or ONVIF
 * events (onvif; auto, a camera that is neither), or none. A change
 * applies at once, the streams untouched; so does the camera's clock
 * (`time_sync`), which the main session's source sets, or for a camera
 * without a protocol of its own for it, onvif_time.h. */
static void events_apply(channel_t *c, ch_events_mode_t mode, unsigned ai, int time_sync)
{
    char onvif_url[sizeof c->onvif_url];
    cam_addr_onvif_url(&c->cam, onvif_url, sizeof onvif_url);
    if (c->s[S_MAIN].src) c->s[S_MAIN].src->time_sync = time_sync;
    int by_onvif = !c->self_displayed && c->cam.host[0] && cam_by_onvif(&c->cam);
    /* RTSP itself cannot set a clock: only where the camera's ONVIF is known, never guessed. */
    onvif_time_set(c->idx, time_sync && by_onvif && onvif_url[0] ? &c->cam : NULL, onvif_url);
    /* The AI pictures: the main session's NETIP connection asks for them. */
    if (c->s[S_MAIN].src) c->s[S_MAIN].src->ai = c->self_displayed ? 0 : ai;
    int changed = c->ev_mode != mode || strcmp(c->onvif_url, onvif_url) != 0;
    c->ev_mode = mode;
    /* majestic: its own feed's plates, and the events as auto. */
    int majestic = mode == CH_EVENTS_MAJESTIC && !c->self_displayed && c->cam.host[0];
    if (c->majestic && !majestic) {
        plate_mj_stop(c->majestic);
        c->majestic = NULL;
    }
    if (majestic && !c->majestic) {
        c->majestic = plate_mj_start(c->idx, &c->cam);
        if (!c->majestic) vg_log("CAM%d: cannot read majestic's plates", c->idx + 1);
    }
    if (mode == CH_EVENTS_MAJESTIC) mode = CH_EVENTS_AUTO;
    snprintf(c->onvif_url, sizeof c->onvif_url, "%s", onvif_url);
    int netip = (is_netip(c) && (mode == CH_EVENTS_AUTO || mode == CH_EVENTS_NETIP)) ||
                ((is_dahua(c) || is_hik(c)) && mode == CH_EVENTS_AUTO);
    int onvif = by_onvif ? mode == CH_EVENTS_AUTO || mode == CH_EVENTS_ONVIF
                         : !c->self_displayed && c->cam.host[0] && mode == CH_EVENTS_ONVIF;
    if (c->s[S_MAIN].src) c->s[S_MAIN].src->events = netip;
    if (c->onvif && (changed || !onvif)) {
        onvif_ev_join(c->onvif);
        c->onvif = NULL;
    }
    if (onvif && !c->onvif) {
        c->onvif = onvif_ev_start(c->idx, &c->cam, onvif_url, mode == CH_EVENTS_AUTO);
        if (!c->onvif) vg_log("CAM%d: cannot watch its ONVIF events", c->idx + 1);
    }
    if (changed && mode == CH_EVENTS_NETIP && !is_netip(c))
        vg_log("CAM%d: events netip: not a netip camera, no events", c->idx + 1);
}

static int slot_start(int i, const channels_config_t *cfg)
{
    channel_t *c = &g_ch[i];
    const cam_addr_t *a = cfg->cams[i];
    const char *name = cfg->names[i] ? cfg->names[i] : "";
    pthread_mutex_lock(&g_locks[i]);
    memset(c, 0, sizeof *c);
    c->idx = i;
    c->lock = &g_locks[i];
    c->dec_lock = &g_dec_locks[i];
    atomic_store(&c->dec_holder, VIEW_NONE);
    atomic_store(&c->view, VIEW_NONE);
    pthread_mutex_unlock(&g_locks[i]);

    source_t *probe = source_create(a, i);
    if (!probe) {
        char where[512];
        cam_addr_str(a, where, sizeof where);
        vg_log("CAM%d: cannot use '%s' (protocols: %s)", i + 1, where, source_schemes());
        events_push(i + 1, "bad address");
        return -1;
    }
    c->self_displayed = probe->ops->self_displayed;
    snprintf(c->st.host, sizeof c->st.host, "%.63s", probe->host);
    source_destroy(probe);

    c->cam = *a;
    c->has_sub = sub_of_run(cfg, i, c->self_displayed, &c->sub);
    atomic_store(&c->main_refused, 0);
    atomic_store(&c->main_tries, 0);
    atomic_store(&c->sub_absent, 0);
    snprintf(c->rec_dir, sizeof c->rec_dir, "%s", str_or_empty(cfg->rec_dir));
    c->rec_wanted = cfg->rec_dir != NULL;
    c->seg_secs = cfg->seg_secs;
    c->keep = cfg->keep;
    c->allow_rootfs = cfg->allow_rootfs;
    c->stop_when_full = cfg->stop_when_full;
    c->quota_bytes = cfg->quota_bytes[i];
    c->quota_age = cfg->quota_age[i];
    c->audio_off = !!cfg->audio_off[i];
    c->metadata = !!cfg->metadata[i];
    c->st.configured = 1;
    snprintf(c->st.name, sizeof c->st.name, "%s", name);
    c->store = 1;
    atomic_store(&c->rec_sub, c->store && cfg->record_sub[i]);
    if (cfg->rec_dir && c->store) {
        /* The store looks after the place itself (rec_store.h). */
        c->rec_on = 1;
    } else if (cfg->rec_dir) {
        rec_setup(c, VG_CODEC_NONE);
        if (!c->rec_on) c->rec_retry_at = vg_mono_s();
    }
    pthread_mutex_lock(&g_tile_lock);
    c->blanked = 0;
    if (g_have_tiles && hal_caps()->display && g_tiles[i].w > 0 && !lent(i))
        hal_display_set_tile(i, &g_tiles[i]);
    pthread_mutex_unlock(&g_tile_lock);
    view_set(c, i);
    /* Active before its first session starts: that session's pictures
     * reach the web's live view at once, and the status they are sent
     * with (the camera's name) must be this channel's, not an empty
     * slot's (a track named "" right after a restart). */
    pthread_mutex_lock(c->lock);
    c->active = 1;
    pthread_mutex_unlock(c->lock);
    if (sess_start(c, S_MAIN, &c->cam) < 0) {
        vg_log("CAM%d: cannot start its thread", i + 1);
        slot_teardown(c);
        return -1;
    }
    events_apply(c, cfg->events[i], cfg->ai_push[i], cfg->time_sync[i]);
    /* Both streams for as long as the channel runs: the sub-stream's
     * picture is there the moment a tile wants it. */
    if (c->has_sub && sess_start(c, S_SUB, &c->sub) < 0)
        vg_log("CAM%d: cannot start its sub-stream", i + 1);
    return 0;
}

void channels_stop_slots(const char which[CHANNEL_MAX])
{
    pthread_once(&g_once, locks_init);
    int was[CHANNEL_MAX] = { 0 };
    for (int i = 0; i < CHANNEL_MAX; ++i) {
        if (!which[i] || !g_ch[i].active) continue;
        was[i] = 1;
        slot_stop(&g_ch[i]);                /* all at once: each may wait for a source's timeout */
    }
    for (int i = 0; i < CHANNEL_MAX; ++i)
        if (was[i]) slot_teardown(&g_ch[i]);
}

int channels_apply(const channels_config_t *cfg)
{
    const hal_caps_t *caps = hal_caps();
    int limit = CHANNEL_MAX;
    pthread_once(&g_once, locks_init);
    if (caps->max_channels && caps->max_channels < limit) limit = caps->max_channels;
    if (cfg->n > limit) {
        int used = 0;
        for (int i = limit; i < cfg->n; ++i) used |= cfg->cams[i] != NULL;
        if (used) vg_log("%s shows at most %d channels; using the first %d", caps->name, limit, limit);
    }

    for (int i = 0; i < CHANNEL_MAX; ++i) {
        pthread_mutex_lock(&g_locks[i]);
        g_disabled[i] = i < cfg->n && i < limit && cfg->disabled[i];
        int named = g_disabled[i] || (i < cfg->n && i < limit && cfg->cams[i]);
        snprintf(g_off_name[i], sizeof g_off_name[i], "%s", named && cfg->names[i] ? cfg->names[i] : "");
        pthread_mutex_unlock(&g_locks[i]);
    }

    /* Stop every channel that changes first, all at once: each stop may
     * wait for a source's timeout, and they should overlap. */
    int change[CHANNEL_MAX] = { 0 }, was[CHANNEL_MAX] = { 0 };
    for (int i = 0; i < CHANNEL_MAX; ++i) {
        channel_t *c = &g_ch[i];
        if (i < limit && slot_matches(c, cfg, i)) {
            if (c->active) {
                const char *name = cfg->names[i] ? cfg->names[i] : "";
                pthread_mutex_lock(c->lock);
                snprintf(c->st.name, sizeof c->st.name, "%s", name);
                pthread_mutex_unlock(c->lock);
                /* What only ONVIF or the snapshot use changes without a restart. */
                c->cam = *cfg->cams[i];
                events_apply(c, cfg->events[i], cfg->ai_push[i], cfg->time_sync[i]);
                /* Its sub-stream recorded or not: the sub's session sees it at its next AU. */
                atomic_store(&c->rec_sub, c->store && cfg->record_sub[i]);
                /* A new sub-stream: only that session starts again. */
                cam_addr_t sub;
                int has = sub_of_run(cfg, i, c->self_displayed, &sub);
                if (has != c->has_sub || (has && !cam_addr_same_stream(&sub, &c->sub))) {
                    c->s[S_SUB].stop = 1;
                    sess_reap(c, S_SUB);
                    c->sub = sub;
                    c->has_sub = has;
                    view_set(c, i);
                    if (has && sess_start(c, S_SUB, &c->sub) < 0)
                        vg_log("CAM%d: cannot start its sub-stream", i + 1);
                }
            }
            continue;
        }
        change[i] = 1;
        was[i] = c->active;
        if (c->active) slot_stop(c);
    }
    for (int i = 0; i < CHANNEL_MAX; ++i) {
        if (!change[i] || !was[i]) continue;
        slot_teardown(&g_ch[i]);
        if (i >= cfg->n || !cfg->cams[i]) events_push(i + 1, "removed");
    }

    int failed = 0, n = 0;
    for (int i = 0; i < limit && i < cfg->n; ++i) {
        if (change[i] && cfg->cams[i]) {
            if (slot_start(i, cfg) < 0) ++failed;
            else if (g_running) events_push(i + 1, was[i] ? "restarted" : "added");
        }
        if (cfg->cams[i]) n = i + 1;
    }
    views_update();
    pthread_mutex_lock(&g_n_lock);
    g_n = n;
    pthread_mutex_unlock(&g_n_lock);
    g_running = 1;
    return failed;
}

int channels_start(const channels_config_t *cfg, const vg_rect_t *tiles)
{
    g_can_decode = hal_caps()->decoder && !g_no_tiles;
    g_shown_only = hal_caps()->dec_shown_only && hal_caps()->display;
    g_running = 0;
    g_have_tiles = tiles != NULL;
    if (tiles) memcpy(g_tiles, tiles, sizeof g_tiles);
    if (channels_apply(cfg) > 0) {
        channels_stop();
        return -1;
    }
    return 0;
}

void channels_set_screen(unsigned w, unsigned h)
{
    g_screen_area = (unsigned long long)w * h;
}

void channels_set_aspect(vg_aspect_t how)
{
    pthread_once(&g_once, locks_init);
    if (atomic_exchange(&g_aspect, (int)how) == (int)how) return;
    for (int i = 0; i < CHANNEL_MAX; ++i) {
        channel_t *c = &g_ch[i];
        /* Only this thread starts and stops channels: active is stable. */
        if (!c->active) continue;
        pthread_mutex_lock(c->dec_lock);
        aspect_update(c);
        pthread_mutex_unlock(c->dec_lock);
    }
}

vg_aspect_t channels_aspect(void) { return (vg_aspect_t)atomic_load(&g_aspect); }

void channels_set_tiles(const vg_rect_t *tiles)
{
    if (!hal_caps()->display) return;
    pthread_mutex_lock(&g_tile_lock);
    for (int i = 0; i < CHANNEL_MAX; ++i) {
        if (!memcmp(&g_tiles[i], &tiles[i], sizeof tiles[i])) continue;
        /* another tile: its main stream tried again at once */
        atomic_store(&g_ch[i].main_refused, 0);
        atomic_store(&g_ch[i].main_tries, 0);
    }
    memcpy(g_tiles, tiles, sizeof g_tiles);
    g_have_tiles = 1;
    for (int i = 0; i < CHANNEL_MAX; ++i) {
        channel_t *c = &g_ch[i];
        /* Only this thread starts and stops channels: active is stable
         * here. A self-displayed source's tile is placed too: the platform
         * shows it there. A blanked one stays hidden: its next picture
         * places it (tile_restore). */
        if (!c->active || lent(i) || c->blanked) continue;
        if (g_tiles[i].w > 0 && g_tiles[i].h > 0) {
            if (hal_display_set_tile(i, &g_tiles[i]) < 0)
                vg_log("CAM%d: cannot move its picture to %dx%d at %d,%d", i + 1, g_tiles[i].w,
                       g_tiles[i].h, g_tiles[i].x, g_tiles[i].y);
        } else
            hal_display_clear_tile(i);
    }
    pthread_mutex_unlock(&g_tile_lock);
    views_update();
}

int channels_settling(int i)
{
    if (i < 0 || i >= CHANNEL_MAX || lent(i)) return 0;
    channel_t *c = &g_ch[i];
    /* active and self_displayed change only on channels_apply's thread;
     * a stale read is a short cover, or none. */
    if (!c->active || c->self_displayed) return 0;
    int view = atomic_load(&c->view);
    if (view == VIEW_NONE) return 0;
    return atomic_load(&c->dec_holder) != view || hal_display_settling(i);
}

void channels_lend(uint64_t mask)
{
    pthread_once(&g_once, locks_init);
    /* Every lent channel's lock held while the mask changes: a session
     * feeding its decoder finishes that AU first, and the next one sees
     * the channel lent. */
    uint64_t m = mask & ((1ull << CHANNEL_MAX) - 1);
    for (int i = 0; i < CHANNEL_MAX; ++i)
        if (m >> i & 1) pthread_mutex_lock(&g_dec_locks[i]);
    atomic_store(&g_lent, m);
    for (int i = 0; i < CHANNEL_MAX; ++i) {
        if (!(m >> i & 1)) continue;
        channel_t *c = &g_ch[i];
        if (c->active) {
            decoder_close(c);
            c->aspect_told = 0;             /* playback tells the platform its own */
        }
        pthread_mutex_unlock(&g_dec_locks[i]);
        if (hal_caps()->display && !(c->active && c->self_displayed)) hal_display_clear_tile(i);
    }
    /* Off-screen channels give their decoders back at their next AU;
     * where decoders are scarce, they are needed now. */
    for (int i = 0; g_shown_only && i < CHANNEL_MAX; ++i) {
        channel_t *c = &g_ch[i];
        if ((m >> i & 1) || !c->active || atomic_load(&c->view) != VIEW_NONE) continue;
        pthread_mutex_lock(c->dec_lock);
        if (atomic_load(&c->view) == VIEW_NONE) decoder_close(c);
        pthread_mutex_unlock(c->dec_lock);
    }
}

void channels_reclaim(void)
{
    pthread_once(&g_once, locks_init);
    uint64_t m = atomic_load(&g_lent);
    if (!m) return;
    for (int i = 0; i < CHANNEL_MAX; ++i)
        if (m >> i & 1) pthread_mutex_lock(&g_dec_locks[i]);
    atomic_store(&g_lent, 0);
    for (int i = 0; i < CHANNEL_MAX; ++i) {
        if (!(m >> i & 1)) continue;
        g_ch[i].dec_failed_at = 0;          /* try at once */
        pthread_mutex_unlock(&g_dec_locks[i]);
    }
    atomic_fetch_add(&g_dec_frees, 1);
    /* The tiles as the live view last placed them; it usually places
     * them again (channels_set_tiles). */
    pthread_mutex_lock(&g_tile_lock);
    for (int i = 0; i < CHANNEL_MAX; ++i) {
        channel_t *c = &g_ch[i];
        if (!(m >> i & 1) || !c->active || c->blanked || !hal_caps()->display) continue;
        if (g_have_tiles && g_tiles[i].w > 0 && g_tiles[i].h > 0) hal_display_set_tile(i, &g_tiles[i]);
    }
    pthread_mutex_unlock(&g_tile_lock);
    views_update();
}

void channels_stop(void)
{
    for (int i = 0; i < CHANNEL_MAX; ++i)
        if (g_ch[i].active) slot_stop(&g_ch[i]);
    for (int i = 0; i < CHANNEL_MAX; ++i)
        if (g_ch[i].active) slot_teardown(&g_ch[i]);
    onvif_time_stop();
    pthread_mutex_lock(&g_n_lock);
    g_n = 0;
    pthread_mutex_unlock(&g_n_lock);
    g_running = 0;
}
