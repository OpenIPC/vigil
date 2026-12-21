/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_play.h — PLAYBACK: recordings on the recorder's screen.
 *
 *   panel      at the right of the video: the calendar (the days with
 *              video of the chosen cameras marked; a click chooses the
 *              day), under it a numbered square per channel, eight to a
 *              row (as many at once as the Mode's playback budget takes:
 *              ui_play_src_t.limits), then an event's pictures
 *   video      what the panel, the controls and the tracks leave: one
 *              camera, or the live view's grids (2x2, 3x3, 2+8 for 10, ...);
 *              nothing written over it but a tile's state. The live view is hidden and gives its
 *              decoders over while the page is open, and is back the
 *              moment it closes (recording never stops)
 *   controls   one bar: play/pause, stop, backwards, the previous and next
 *              fragment, slower, faster and the speed (1/4x .. 4x every
 *              picture; 8x .. 64x every picture while the decoder keeps
 *              up, else keyframes, said; 128x and backwards keyframes);
 *              the sound (mute, muted at each opening, and a volume); the
 *              scissors (a start and an end, Save: to BACKUP's jobs); the
 *              chosen tile's stream (Auto, Main, Sub); its files (the
 *              day's segments, record.block: start, end, size, kind; a
 *              click plays one); the events shown;
 *              snapshot; the timeline's zoom; the day and the clock
 *   zoom       digital zoom of a tile (ui_zoom.h): the wheel over it, an
 *              area drawn in the 1-camera view, a chip for 1x, Esc
 *   tracks     four rows, a bar per camera (more cameras than four: the
 *              first row all of them together, then the chosen tile's and
 *              the two after it): the recording green, its events over
 *              it in their kind's colour (UI_PLAY_K_*), the playhead; 24 h,
 *              6 h, 1 h or 10 min wide; a click or a drag seeks; an event
 *              the camera sent pictures with (a plate, a person) shows
 *              them in a card above it while the pointer is on it
 *
 * What it shows and plays comes from the app (src/app/ui_play_bridge.c,
 * on the core's playback.h and the recording store), never from the
 * disk on this thread: the day's spans and events are asked for and
 * picked up when ready. LVGL thread only.
 */
#ifndef UI_PLAY_H
#define UI_PLAY_H

#include <stddef.h>
#include <stdint.h>

#include "lvgl.h"
#include "ui_model.h"

#define UI_PLAY_MAX     36              /* cameras at once at most (CHANNEL_MAX); the Mode's budget says how many */
#define UI_PLAY_SPANS   512             /* per camera and stream, in a day */
#define UI_PLAY_EVENTS  2048            /* in a day, every camera */
#define UI_PLAY_SEGS    288             /* per camera and stream, in a day: 5-minute segments */
#define UI_PLAY_Q       4               /* speeds are in quarters: 4 is 1x */

/* A track's stream: 0 main, 1 sub, or Auto: the sub-stream where it has
 * video at the clock, else the main one (the core's PLAY_AUTO; the track
 * goes over from one to the other as it plays). */
#define UI_PLAY_AUTO 2

typedef struct {
    int ch;                             /* 0-based channel */
    int stream;                         /* 0 main, 1 sub, UI_PLAY_AUTO */
} ui_play_track_t;

typedef struct {
    long long from_ms, to_ms;           /* Unix ms */
} ui_play_span_t;

/* A segment of a recording (record.block): what vendors list as a file. */
typedef struct {
    long long          from_ms, to_ms;  /* Unix ms */
    unsigned long long bytes;
    int                event;           /* recorded for an event; 0 continuous */
    unsigned           kinds;           /* bit UI_PLAY_K_*: the kinds of the events during it */
} ui_play_seg_t;

/* What a track's bar shows, drawn in this order, each over the one
 * before: the recording, then the events' kinds (the bridge maps the
 * store's types onto them: docs/ui.md, Playback). */
enum { UI_PLAY_K_REC, UI_PLAY_K_ALARM, UI_PLAY_K_MOTION, UI_PLAY_K_VEHICLE, UI_PLAY_K_HUMAN, UI_PLAY_K_ANIMAL,
       UI_PLAY_K_N };
#define UI_PLAY_K_ALL ((1u << UI_PLAY_K_N) - 1)

typedef struct {
    long long t_ms;
    int       dur_ms;
    int       ch;                       /* 0-based; -1 the recorder (every track) */
    int       type;                     /* the store's REC_EV_* - 1: 0 motion .. 9 other, 10 disk, 12 animal */
    int       kind;                     /* UI_PLAY_K_* */
    int       plate;                    /* a licence plate read (type: vehicle) */
    char      text[24];                 /* the plate, as the screen draws it; "" */
    unsigned long long img;             /* the pictures the camera sent with it (ui_ai_image_t); 0 none */
    int       img_pics;                 /* UI_AI_PIC_* */
} ui_play_event_t;

/* A camera's day: its spans and segments, [stream]. */
typedef struct {
    int             n_spans[2];
    ui_play_span_t  spans[2][UI_PLAY_SPANS];
    int             n_segs[2];                       /* the first UI_PLAY_SEGS of the day */
    ui_play_seg_t   segs[2][UI_PLAY_SEGS];
} ui_play_cam_day_t;

/* A day of some cameras: ui_play_src_t.day_query's answer. Only the
 * first n_ch of cam[] are written or copied (ui_play_day_copy), so a
 * day of a few cameras touches only their pages of it. */
typedef struct {
    int               n_ch;
    int               ch[UI_PLAY_MAX];
    int               n_events;
    ui_play_event_t   ev[UI_PLAY_EVENTS];
    ui_play_cam_day_t cam[UI_PLAY_MAX];
} ui_play_day_t;

/* `src` into `dst`: its header, events and n_ch cameras. */
void ui_play_day_copy(ui_play_day_t *dst, const ui_play_day_t *src);

/* A track's state (the core's play_tstate_t, in the same order). */
enum { UI_PLAY_T_OFF, UI_PLAY_T_READING, UI_PLAY_T_SHOWING, UI_PLAY_T_NONE, UI_PLAY_T_NODEC, UI_PLAY_T_OFFLINE };

typedef struct {
    int       running, paused, speed, keyframes, at_end;
    int       fell_back;                /* keyframes: every picture could not keep up at this speed */
    int       rate_keys;                /* keyframes: every picture of these cameras is more than the decoder does */
    unsigned  rate_pct;                 /* ... the decoder engine's share they would take (%) */
    long long pos_ms;
    unsigned  gap_seq;                  /* +1 at each gap jumped (to gap_to_ms) */
    long long gap_to_ms;
    int       n;
    struct {
        int      state;                 /* UI_PLAY_T_* */
        int      sub;                   /* its pictures are the sub-stream's (Auto: the last shown) */
        int      capped;                /* its main stream is over the Mode's largest picture: the sub-stream */
        char     codec[8];
        unsigned width, height;
        char     acodec[8];             /* its recorded sound ("G.711A", "AAC", ...), "" none */
    } t[UI_PLAY_MAX];
    int       audio_slot;               /* the track heard, -1 none */
} ui_play_status_t;

/* Lost things (docs/recording.md "Lost things"): when did a thing go,
 * searched in one camera's recording for a box drawn on its picture. */
#define UI_LOST_MAX 12
enum { UI_LOST_IDLE, UI_LOST_RUNNING, UI_LOST_DONE, UI_LOST_FAILED, UI_LOST_CANCELLED };
enum { UI_LOST_GONE = 1, UI_LOST_BACK, UI_LOST_DAYNIGHT };
typedef struct {
    int       state;                    /* UI_LOST_* */
    int       ch;                       /* 0-based */
    char      box[12];                  /* x, y, w, h as 8 hex digits of 0..255 of the picture */
    char      phase[12];                /* "reference", "scan", "refine" */
    int       done, total;
    long long from_ms, to_ms;
    char      err[96];
    int       n;
    struct {
        int       kind;                 /* UI_LOST_GONE, ... */
        long long before_ms, after_ms;  /* the last picture as it was, the first as it became */
        int       gap, night;
    } c[UI_LOST_MAX];
} ui_lost_t;

typedef struct ui_play_src {
    /* Whether there are recordings to play: 1, or 0 with why (no pool). */
    int  (*available)(char *why, size_t cap);
    /* The days of year-month with video of any of `chs` (bit per 0-based
     * channel) in `stream` (0 main, 1 sub, -1 either); from RAM. 0, or -1. */
    int  (*days)(uint64_t chs, int stream, int year, int month, uint32_t *mask);
    /* The spans, segments and events of `chs` (n of them) in [from, to): asked for
     * (the answer read off this thread), then day_result gives it once
     * ready: 1 and *out, 0 not yet, -1 failed or another asked since. */
    unsigned (*day_query)(const int *chs, int n, long long from_ms, long long to_ms);
    int      (*day_result)(unsigned id, ui_play_day_t *out);
    /* How many cameras play at once (the Mode's budget, nvr_play_limits):
     * from their main streams, from their sub-streams. NULL: four, four. */
    void (*limits)(int *main_n, int *sub_n);
    /* The video area's tiles (screen pixels), slot i for track i. */
    void (*tiles)(const ui_rect_t *r, int n);
    /* Play `t` from `at_ms`: the live view's decoders taken (the first
     * call), the tracks' decoders opened as their pictures come. 0, or -1. */
    int  (*start)(const ui_play_track_t *t, int n, long long at_ms, int speed, int paused);
    /* Playback over, the live view's decoders given back (closing the page). */
    void (*stop)(void);
    void (*seek)(long long at_ms);
    void (*speed)(int speed);
    void (*pause)(int on);
    void (*step)(int dir);
    void (*status)(ui_play_status_t *st);
    /* A still of track `slot`'s picture now (the decoded one): a request
     * id for ui_model_t.snapshot_result, or -1. */
    int  (*snapshot)(int slot);
    /* Track `slot`'s recorded sound on HDMI at 1x, in place of a live
     * camera's (one at a time; the live one is back when the page closes);
     * on 0: none. 0, or -1 (no sound output on this board). NULL: none. */
    int  (*audio)(int slot, int on);
    /* That sound's volume, 0..100 % of the output's. NULL: none. */
    void (*volume)(int pct);
    /* Track `slot`'s tile shows part `z` of its picture (ui_zoom.h's
     * units), NULL 1x (hal_display_set_zoom). NULL: the platform cannot
     * crop, no zoom offered. */
    void (*zoom)(int slot, const ui_rect_t *z);
    /* Camera `ch`'s `stream` played in its own live tile `r` (screen
     * pixels) from `at_ms`, at 1x: that channel's decoder and window lent,
     * the other tiles live (the live view's quick playback). Then seek,
     * pause, status and stop as for the page; the page's start ends it.
     * 0, or -1. NULL: none. */
    int  (*start_in_tile)(int ch, int stream, const ui_rect_t *r, long long at_ms);
    /* The channel playing in its tile now, -1 none (the page's, or
     * nothing). NULL: none. */
    int  (*in_tile)(void);
    /* An event's picture (ui_ai_t.picture's keys "img:<id>:f|t"), decoded
     * off this thread: 1 with `out`, 0 still coming, -1 none. Every one
     * given is forgotten by pictures_drop. NULL: none. */
    int  (*picture)(const char *key, int max_w, int max_h, ui_pic_t *out);
    void (*pictures_drop)(void);
    /* Lost things: search track `slot`'s camera for `box`, drawn on its
     * tile (tile pixels of a tile_w x tile_h tile, at 1x; the bridge maps
     * it onto the picture as the tile shows it), the picture at `at_ms`,
     * from `from_ms` to `to_ms`. 0, or -1 with `err`. NULL: none. */
    int  (*lost_start)(int slot, const ui_rect_t *box, int tile_w, int tile_h, long long at_ms, long long from_ms,
                       long long to_ms, char *err, size_t cap);
    void (*lost_status)(ui_lost_t *out);
    void (*lost_cancel)(void);
} ui_play_src_t;

/* The source (it must outlive the UI); NULL: PLAYBACK says not there. */
void ui_play_set_source(const ui_play_src_t *src);
const ui_play_src_t *ui_play_source(void);

/* PLAYBACK for channel `ch` (0-based; -1: the cameras chosen last time,
 * else the first) at `at_ms` (0: five minutes ago), playing. Asks for the
 * playback permission first when the on-screen login is on. */
void ui_play_open(int ch, long long at_ms);
/* The page is the top one. */
int  ui_play_is_open(void);
/* A key while it is: 1 when it was the page's (seek, pause, speed...). */
int  ui_play_key(uint32_t key, unsigned mods);
/* The mouse wheel over its timeline zooms: 1 when taken. */
int  ui_play_wheel(int steps);
/* An event's pictures are shown over the timeline now (the tests'). */
int  ui_play_card_shown(void);

/* Camera `k` of `day` as a track's bar draws it, on x0..x1, y0..y1 (screen
 * pixels) showing [v0, v0 + len): `stream`'s video in the recording's
 * colour over the other stream's, dim (UI_PLAY_AUTO: both, which it
 * plays); then the events of the kinds in
 * `filter` (bit UI_PLAY_K_*) in theirs. PLAYBACK's tracks and the live
 * view's quick playback seekbar. */
void ui_play_track_draw(lv_layer_t *layer, int x0, int x1, int y0, int y1, long long v0, long long len,
                        const ui_play_day_t *day, int k, int stream, unsigned filter);

/* The live view puts its tiles back (the playback page closed). */
void ui_live_tiles_again(void);

#endif /* UI_PLAY_H */
