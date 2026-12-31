/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_live.c — the live view.
 *
 *   grid              1, 4, 9 or 16 tiles over the whole screen
 *                     (ui_layout.c). A tile is a hole the channel's video
 *                     shows through (hal_ui_hole), with text and icons on
 *                     it: the camera's name and the REC and event icons in
 *                     corners, its state ("Connecting...", "No video") in
 *                     the middle
 *   clock             date and time at a corner or an edge's middle
 *
 * Where the clock, the names and the icons go, their size and what they
 * stand on (an outline, nothing, a box) are display.* (ui_osd_get); a
 * change rebuilds them at once.
 *   navigation bar    over the bottom of the grid: shown when the pointer
 *                     reaches the bottom edge, hidden 3 s after it leaves,
 *                     or pinned
 *
 * Changing the layout or the page, and double-clicking a tile (that channel
 * full screen, and back), moves the video through model->show_tiles. The
 * right button opens a context menu: the main menu, Channels, Playback,
 * Record, PTZ, AI Events (a bar at the right the tiles make room for,
 * ui_feed.c), Display, Split and Exit.
 *
 * A tile's toolbar: while the pointer moves on a camera's tile (gone
 * TB_IDLE after it stops, unless on the toolbar), buttons on
 * the line of its icons, beside them, for that camera: Quick playback,
 * Snapshot, Talk and its sound (each where the recorder and the camera
 * have it, and as many as fit there). A snapshot says how it went on its
 * button alone, no message (snap_look). The layout and
 * the page the user picks are kept in live.* (saved SAVE_DELAY after the
 * last change, and by ui_live_flush when vigild stops), so a restart comes
 * back to them; a full screen by double click is a moment's look and is
 * not kept, the grid it came from is. live.* set through the API is shown
 * at once. Events that
 * need attention become toasts (event_toast).
 *
 * Keyboard: the grid is an lv_gridnav container, so the arrows select a
 * tile (a ring inside its edge, ui_st_focus_in) and Enter shows it full
 * screen; Tab reaches the navigation bar, which comes up while it has the
 * focus. The shortcuts (1, 4, pages, menu, S or F12 a snapshot of the
 * selected tile, Q its quick playback, A for sound) are in ui_live_key.
 *
 * PTZ (the context menu's, or P) shows the camera full screen with the
 * PTZ panel over it (ui_ptz.c), which has the keys, the wheel and the
 * right button while it is open; closing it brings the grid back.
 *
 * Sound (where the board plays some: model->audio_select): one camera at
 * a time, never mixed, and none at first: every camera is muted until its
 * toolbar's speaker (or A on the selected tile) turns it on, which turns
 * off the one heard before; the same again turns it off. Full screen and
 * back keep it; a view without that camera turns it off. The tile heard
 * shows a speaker among its icons.
 *
 * Quick playback (where there are recordings: ui_play_src_t.start_in_tile):
 * the toolbar's button (Q) plays the camera's last five minutes in its own
 * tile, the other tiles live; a bar the tile's width, inside the icons'
 * line, has 30 s back, pause, 30 s on, a seekbar over the last five
 * minutes up to now (the recording, its gaps, the events), the time
 * played and close; Tab reaches the seekbar (quick_key). It ends at
 * close, the same button, catching up with now, another view, or
 * anything over the live view. One tile at a time; its live sound is not
 * heard meanwhile.
 *
 * Talk (where the recorder has an audio input: model->talk_start): the
 * camera shown in single view, when it takes talk, has a chip at the
 * bottom: held, the recorder's microphone goes to its speaker while held;
 * a short click talks until the next one; T does the same, Esc stops. In
 * a grid, a tile's toolbar talks to its camera (a click, until the next;
 * T for the selected tile), the chip up while it does. The chip says
 * connecting, talking (with the input's level) or who else is talking to
 * that camera; a talk that ends by itself says why in a toast. Leaving
 * the camera (a view without it, PTZ, the main menu) stops it.
 *
 * Digital zoom (where the platform crops the picture: model->zoom;
 * ui_zoom.c): the wheel over a tile with a picture zooms it in or out
 * about the point under the pointer, 1x to 8x, each tile on its own; in
 * single view a left drag at 1x draws a rectangle, and a click inside it
 * zooms to it (a click outside, or Esc, drops it); zoomed, a left drag
 * pans. A short press stays a click (select, double click for full
 * screen); a drag or a click on a rectangle is not one. A chip ("2.0x")
 * in a free corner of a zoomed tile goes back to 1x when clicked, as Esc
 * does (the selected tile), and + / - zoom the selected tile about its
 * middle. Anything that builds the tiles again (another layout or page,
 * full screen and back, the OSD's settings), PTZ, quick playback in the
 * tile and anything over the live view (PLAYBACK, a menu page) go back
 * to 1x. Only the display's crop: recording and the servers see the
 * whole picture.
 *
 * Alarms (alarm.h, through model->alarms): a rule's popup shows its camera
 * full screen for a while and then the view before, as a double click
 * would but by itself, unless the user changed the view meanwhile, and
 * never while a menu, a popup or PTZ is open; a rule's message is a
 * notification (ui_notes.c). The bell counts the alarms waiting to be
 * acknowledged with the unread notifications: in the navigation bar, and
 * in a corner of the screen while it counts something; F9 acknowledges.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "hal_ui.h"
#include "icons.h"
#include "ui_app.h"
#include "ui_feed.h"
#include "ui_i18n.h"
#include "ui_play.h"
#include "ui_settings.h"
#include "ui_layout.h"
#include "ui_settings.h"
#include "ui_theme.h"
#include "ui_zoom.h"

#define NAV_EDGE   3            /* px from the bottom that bring the bar up */
#define NAV_POLL   100          /* ms */
#define ARROW_EDGE UI_PX(80)    /* px from the left or right edge that bring up a page arrow */
#define ARROW_IDLE 2000         /* ms without the pointer moving that put it away */
#define TB_IDLE    2000         /* ... and a tile's toolbar, unless the pointer is on it */
#define SAVE_DELAY 3000         /* ms after the last layout or page change that it is saved */
/* After a layout change a tile is covered while its picture settles
 * (model->settling: another stream taking over, the picture changing
 * shape), so the steps between do not show: at least VEIL_MIN ms, at most
 * VEIL_MAX, looked at every VEIL_POLL. */
#define VEIL_MIN   60
#define VEIL_MAX   1000
#define VEIL_POLL  20

#define N_EVENT_ICONS UI_EV_N
#define NAME_W        UI_PX(200)  /* px a name takes at most, for keeping it off the clock */
#define ICONS_W       UI_PX(140)  /* ... the icons: REC and a few events at once */
#define ICON_PX       UI_PX(20)   /* the icons' size (icons.h, at the UI's size) */
#define TALK_POLL     150       /* ms between looks at the talk's state */
#define TALK_HOLD     300       /* ms: a press longer talks while held, a shorter one until the next */
#define TALK_METER_W  UI_PX(80)
#define TB_BTN        UI_PX(28)   /* a toolbar button's side */
#define TB_MAX        (4 * TB_BTN + 3 * VG_SPACE_XS)  /* the toolbar with every button */
#define NAME_MIN      UI_PX(40)   /* a name cut narrower than this is hidden instead */
#define SNAP_LIT_MS   600         /* a snapshot kept: its button lit this long */
#define SNAP_BLINK_MS 200         /* none: its button red, plain, red, this long each */
#define QBAR_PAD      UI_PX(2)    /* quick playback's bar: its chip round the buttons */
#define QBAR_H        (TB_BTN + 2 * QBAR_PAD)
#define QUICK_BACK_MS (5 * 60 * 1000)   /* quick playback starts this far back */
#define QUICK_STEP_MS 30000
#define QUICK_POLL    250       /* ms */
#define QUICK_LIVE_MS 2000      /* this close to now is live again */
#define QUICK_DAY_MS  10000     /* the seekbar's recordings asked for again: the recording goes on */
#define QUICK_TRACK_H UI_PX(10) /* the seekbar's track, in its button-high bar */

enum { ACT_MENU = 1, ACT_PREV, ACT_NEXT, ACT_PIN, ACT_FULL, ACT_CONTEXT, ACT_ESC, ACT_CHANNELS, ACT_RECORD,
       ACT_DISPLAY, ACT_EXIT, ACT_SNAPSHOT, ACT_PTZ, ACT_AUDIO, ACT_PLAYBACK, ACT_ZOOM_IN, ACT_ZOOM_OUT,
       ACT_QUICK, ACT_UTC, ACT_COLOR, ACT_FEED, ACT_LAYOUT = 100 };

typedef struct {
    int         ch;
    lv_obj_t   *obj;
    lv_obj_t   *name;                  /* a corner (display.name_position); NULL: none */
    /* An analog input's signal kind beside the name, a plate with the
     * kind cut into it ("AHD"): a click goes on to the next kind. NULL:
     * none (no name, an IP channel's tile). sig_want/sig_now as shown. */
    lv_obj_t   *sig, *sig_l;
    int         sig_want, sig_now, sig_on;
    lv_obj_t   *icons, *rec, *slow;    /* a corner: REC, a slow link, then the events */
    lv_obj_t   *ev[N_EVENT_ICONS];
    lv_obj_t   *mid, *mid_l1, *mid_l2; /* centre: the state when there is no picture, outlined */
    lv_obj_t   *fmt;                   /* centre: an analog input's format a moment (fmt_update) */
    lv_obj_t   *add, *add_caption;     /* centre: a small "+" on an empty slot */
    lv_obj_t   *flash;
    lv_timer_t *flash_timer;
    lv_obj_t   *alert;                 /* display.alert_frame: on while the camera reports an event */
    lv_obj_t   *spk;                   /* in the icons: the camera heard */
    /* The toolbar while the pointer is on the tile, and its buttons. */
    lv_obj_t   *bar, *b_quick, *b_snap, *b_talk, *b_spk;
    /* Quick playback's bar (built when it starts here). */
    lv_obj_t   *qbar, *q_back, *q_pause, *q_fwd, *q_seek, *q_time;
    /* Where the toolbar and quick playback's bar go (osd_place's dy):
     * the toolbar on the icons' line, the bar past everything at that
     * edge. The name may share the icons' line (name_line: the edge's
     * other corner): name_max wide while the toolbar leaves it the room,
     * cut or hidden while it does not (name_cut). */
    int         w, line_dy, q_dy, name_line, name_max, name_cut;
    int         name_off;              /* the camera draws its own (display.name_position auto) */
    int         tiny;                  /* small tile: one line of state, a smaller "+" */
    int         veiled;                /* covered while its picture settles */
    ui_zoom_t   zoom;                  /* its digital zoom (obj NULL: none offered) */
} cell_t;

#define N_LAYOUTS 10                   /* ui_n_layouts */

static struct {
    lv_obj_t  *scr, *grid, *clock, *summary;
    lv_group_t *group;                  /* the grid, then the navigation bar */
    ui_rect_t  tiles[UI_MAX_CHANNELS];  /* where the video was put last (show_tiles) */
    int        n_tiles;
    int        sel_ch;                  /* the tile the keyboard selected (its channel) */
    lv_obj_t  *nav, *nav_page, *nav_prev, *nav_next, *nav_pin;
    lv_obj_t  *arrow[2];                /* previous / next page, at the screen's edges */
    lv_point_t arrow_pt;                /* where the pointer was */
    uint32_t   arrow_moved_ms;          /* ... and when it last moved */
    lv_obj_t  *layout_btn[N_LAYOUTS];
    int        sw, sh;
    int        gw;                      /* the tiles' width: the screen's, less the AI events' bar */
    int        layout, page;
    int        fs, fs_layout, fs_page;  /* full screen by double click: where back goes */
    int        want_layout, want_page;  /* the grid to keep in live.* (never the double click's) */
    int        cfg_layout, cfg_page;    /* live.* as last read (0: none) */
    lv_timer_t *save_timer;             /* want_* waits to be saved */
    lv_timer_t *veil_timer;             /* tiles covered while their pictures settle */
    uint32_t    veil_t0;
    cell_t     cells[UI_LAYOUT_MAX];
    int        n_cells;
    int        lent;                    /* a page shows video of its own (ui_live_tiles_lend) */
    uint32_t   click_ms;
    int        click_ch;
    int        nav_shown;
    uint32_t   nav_seen_ms;             /* the pointer was last on the edge or the bar */
    lv_color_t hole;
    lv_opa_t   hole_opa;
    ui_osd_t   osd;                     /* display.*, as the screen shows it */
    lv_timer_t *alert_timer;            /* the alarm frames' blink */
    unsigned   alert_tick;
    /* Sound: the camera turned on (-1 none), what was asked of the
     * model last (-2: nothing yet). */
    int        audio_ch, audio_sent;
    int        hover_ch;                /* the tile whose toolbar is up (its channel; -1 none) */
    /* Quick playback: the channel playing in its tile (-1 none), its
     * stream, the player's state as last seen, the seekbar's drag (to
     * where), started from the keyboard (its seekbar gets the focus);
     * the recordings of the seekbar's range (q_day once have_day), asked
     * for as q_id (q_wait) over [q_from, ...), again at q_due. */
    int        quick_ch, quick_stream, quick_kbd;
    lv_timer_t *quick_timer;
    ui_play_status_t q_st;
    int        q_drag;
    long long  q_drag_ms, q_from;
    ui_play_day_t *q_day;
    int        q_have_day, q_wait;
    unsigned   q_id;
    uint32_t   q_due;
    int        menu_ch;                 /* the channel the context menu was opened on */
    int        ptz_ch, ptz_switched;    /* PTZ open on: full screen for it (back on close) */
    int        feed, feed_away;         /* the AI events wanted; put away while a PTZ panel is open */
    char       feed_kinds[96];          /* those chosen in its list (live.ai_show) */
    /* An alarm's popup: the camera full screen until the timer, then
     * the view it came from (pop_*); pop_ch -1: none. */
    ui_view_t *views;               /* UI_VIEWS_MAX of them, the user's own (ui_layout_views) */
    int        n_views;
    int        pop_ch, pop_layout, pop_page, pop_fs, pop_fs_layout, pop_fs_page;
    lv_timer_t *pop_timer;
    /* An alarm's tour: the cameras still to show after pop_ch, each
     * tour_secs (bit k channel k) */
    unsigned long long tour_left;
    int        tour_secs;
    lv_obj_t  *bell;                    /* the corner's, while the bell's number is not 0 */
    /* Talking to the camera shown: the chip, the channel this screen
     * talks to (-1 none), pressed when (0: not held), latched (a click:
     * until the next), the press that was a stop. */
    lv_obj_t  *talk_chip, *talk_icon, *talk_text, *talk_meter, *talk_level;
    lv_timer_t *talk_timer, *nav_timer;
    int        talk_ch, talk_latched, talk_stop_press;
    uint32_t   talk_down_ms;
    uint64_t   zoomed;                  /* channels given a zoom (model->zoom), by bit */
} L;

static int n_channels(void)
{
    int n = ui_model()->channels;
    return n > UI_MAX_CHANNELS ? UI_MAX_CHANNELS : n < 1 ? 1 : n;
}

/* A layout is offered when the platform can show that many channels:
 * more windows than channels would only add empty ones. */
/* Every split up to the channels, and the smallest square one that has
 * them all, its tiles past them empty: 9 for 8 channels, 36 for 32 (the
 * 8 and 32 splits, one large tile and small ones, are not everyone's). */
static int layout_offered(int layout)
{
    if (ui_model()->fixed_tiles) return layout == 4;
    if (layout >= UI_LAYOUT_VIEW) return ui_layout_valid(layout);
    if (!ui_layout_valid(layout)) return 0;
    int n = n_channels();
    /* the two 6 x 6 splits, one at a time: 32 windows (4 cells spare) on a
     * board of up to 32 channels, 36 on a larger one */
    if (layout == 32) return n > 25 && n <= 32;
    if (layout == 36) return n > 32;
    if (layout <= n) return 1;
    int sq = 1;
    while (sq * sq < n) ++sq;
    return layout == sq * sq;
}

int ui_live_layout_offered(int layout) { return layout_offered(layout); }

/* ---- display.* --------------------------------------------------------------------- */

const char *const ui_pos_keys[UI_N_POS] = { "off", "top-left", "top-center", "top-right", "bottom-left",
                                            "bottom-center", "bottom-right" };
const char *const ui_size_keys[UI_N_SIZES] = { "small", "medium", "large", "xlarge" };
const char *const ui_bg_keys[UI_N_BGS] = { "outline", "none", "box" };

static int key_index(const char *const *keys, int n, const char *v, int def)
{
    for (int i = 0; i < n; ++i)
        if (!strcmp(keys[i], v)) return i;
    return def;
}

void ui_osd_get(ui_osd_t *o)
{
    *o = (ui_osd_t){ .clock = UI_POS_TR, .clock_size = 1, .clock_bg = UI_OSD_OUTLINE, .name = UI_POS_BL,
                     .name_size = 1, .name_bg = UI_OSD_OUTLINE, .icons = UI_POS_BR, .icons_bg = UI_OSD_OUTLINE,
                     .rec = 1, .alarms = 1, .dividers = 1, .alert_frame = 0 };
    const ui_model_t *m = ui_model();
    for (int s = 0; s < m->n_sections; ++s) {
        if (strcmp(m->sections[s].key, "display")) continue;
        for (int f = 0; f < m->sections[s].n_fields; ++f) {
            const char *k = m->sections[s].fields[f].key;
            char v[24];
            m->get_value(s, -1, f, v, sizeof v);
            if (!strcmp(k, "clock_position")) o->clock = key_index(ui_pos_keys, UI_N_POS, v, o->clock);
            else if (!strcmp(k, "clock_size")) o->clock_size = key_index(ui_size_keys, UI_N_SIZES, v, 1);
            else if (!strcmp(k, "clock_background")) o->clock_bg = key_index(ui_bg_keys, UI_N_BGS, v, 0);
            else if (!strcmp(k, "name_position")) {
                o->name_auto = !strcmp(v, "auto");
                o->name = o->name_auto ? UI_POS_BL : key_index(ui_pos_keys, UI_N_POS, v, o->name);
            }
            else if (!strcmp(k, "name_size")) o->name_size = key_index(ui_size_keys, UI_N_SIZES, v, 1);
            else if (!strcmp(k, "name_background")) o->name_bg = key_index(ui_bg_keys, UI_N_BGS, v, 0);
            else if (!strcmp(k, "icons_position")) o->icons = key_index(ui_pos_keys, UI_N_POS, v, o->icons);
            else if (!strcmp(k, "icons_background")) o->icons_bg = key_index(ui_bg_keys, UI_N_BGS, v, 0);
            else if (!strcmp(k, "rec_icon")) o->rec = v[0] == '1';
            else if (!strcmp(k, "alarm_icons")) o->alarms = v[0] == '1';
            else if (!strcmp(k, "tile_dividers")) o->dividers = v[0] == '1';
            else if (!strcmp(k, "alert_frame")) o->alert_frame = v[0] == '1';
        }
    }
    /* In a tile there is no middle of an edge, and the icons are always shown. */
    if (o->name == UI_POS_TC) o->name = UI_POS_TL;
    if (o->name == UI_POS_BC) o->name = UI_POS_BL;
    if (o->icons == UI_POS_OFF || o->icons == UI_POS_TC || o->icons == UI_POS_BC) o->icons = UI_POS_BR;
}

static const lv_font_t *osd_font(int size)
{
    switch (size) {
    case 0:  return VG_FONT_SM_LV;
    case 1:  return VG_FONT_MD_LV;
    case 2:  return VG_FONT_LG_LV;
    default: return VG_FONT_XL_LV;
    }
}

static int pos_top(int p) { return p == UI_POS_TL || p == UI_POS_TC || p == UI_POS_TR; }
static int pos_left(int p) { return p == UI_POS_TL || p == UI_POS_BL; }
static int pos_right(int p) { return p == UI_POS_TR || p == UI_POS_BR; }

/* `o` at position `p` of its parent, SPACE_SM in from the edges, `dx`
 * further in from the side and `dy` up or down. */
static void osd_place_at(lv_obj_t *o, int p, int dx, int dy)
{
    static const lv_align_t align[UI_N_POS] = { LV_ALIGN_DEFAULT,     LV_ALIGN_TOP_LEFT,   LV_ALIGN_TOP_MID,
                                                LV_ALIGN_TOP_RIGHT,   LV_ALIGN_BOTTOM_LEFT, LV_ALIGN_BOTTOM_MID,
                                                LV_ALIGN_BOTTOM_RIGHT };
    int x = pos_left(p) ? VG_SPACE_SM + dx : pos_right(p) ? -VG_SPACE_SM - dx : 0;
    int y = pos_top(p) ? VG_SPACE_SM + dy : -VG_SPACE_SM - dy;
    lv_obj_align(o, align[p], x, y);
}

static void osd_place(lv_obj_t *o, int p, int dy) { osd_place_at(o, p, 0, dy); }

/* The settings section with `key`, or -1. */
static int section_of(const char *key)
{
    for (int i = 0; i < ui_model()->n_sections; ++i)
        if (!strcmp(ui_model()->sections[i].key, key)) return i;
    return -1;
}

/* ---- one tile ----------------------------------------------------------------------- */

/* A row of icons over the video: on a chip (box), or with room for their
 * outline around them. */
static lv_obj_t *icon_row(lv_obj_t *parent, int bg)
{
    lv_obj_t *c = lv_obj_create(parent);
    ui_plain(c);
    if (bg == UI_OSD_BOX) {
        lv_obj_add_style(c, &ui_st_chip, 0);
        lv_obj_set_style_pad_ver(c, VG_SPACE_XS, 0);
    } else {
        lv_obj_set_style_pad_all(c, 1, 0);
        lv_obj_set_style_pad_column(c, VG_SPACE_SM, 0);
    }
    lv_obj_set_size(c, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_layout(c, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(c, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(c, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(c, LV_OBJ_FLAG_CLICKABLE);    /* clicks go to the tile */
    return c;
}

static void show(lv_obj_t *o, int on)
{
    if (on) lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
}

/* An analog input never connects: a camera's signal is on it, and the
 * tile says nothing over its picture, or none is, "No video" (the
 * capture starting, or its encoder late with a frame, is neither).
 * Where the platform cannot tell, the picture arriving says. 1: "No
 * video", 0: nothing, -1: not for this rule (an IP channel; disabled, an
 * error). */
static int analog_state(const ui_chan_t *st)
{
    if (!ui_chan_by_signal(st, st->status)) return -1;
    return ui_chan_signal_status(st, st->status) == UI_CH_NO_VIDEO;
}

/* An analog input's format in the middle of its tile for FMT_SHOW_MS when
 * its signal comes (a camera turned on or plugged in), its format
 * changes, or the channel starts with one there: a new sig_seq. Watched
 * for every channel, on screen or not, so one that changed off screen is
 * not named when it comes into view later. Then gone at once, not faded:
 * a translucent text over a colour-keyed hole would show the key. */
#define FMT_SHOW_MS 3000
static struct {
    unsigned seen;                      /* the sig_seq looked at */
    int      on;                        /* ... was a signal's, with a label */
    uint32_t at;
} g_fmt[UI_MAX_CHANNELS];

static void fmt_watch(int ch)
{
    const ui_chan_t *st = ui_channel(ch);
    if (st->sig_seq == g_fmt[ch].seen) return;
    g_fmt[ch].seen = st->sig_seq;
    g_fmt[ch].on = st->signal == UI_SIGNAL_ON && st->sig_label[0] && st->analog;
    g_fmt[ch].at = lv_tick_get();
}

static int fmt_due(int ch)
{
    const ui_chan_t *st = ui_channel(ch);
    return g_fmt[ch].on && lv_tick_elaps(g_fmt[ch].at) < FMT_SHOW_MS && st->signal == UI_SIGNAL_ON;
}

/* What the centre says when there is no picture. */
static const char *status_text(const ui_chan_t *st, lv_color_t *col, const char **detail)
{
    *col = UI_C(BAD);
    *detail = "";
    switch (st->status) {
    case UI_CH_DISABLED:   *col = UI_C(TEXT2); return TR(S_ST_DISABLED);
    case UI_CH_CONNECTING: *col = UI_C(WARN); return TR(S_ST_CONNECTING);
    case UI_CH_LIVE:       *col = UI_C(WARN); return TR(S_ST_NO_DECODER);  /* live, nothing to show it */
    case UI_CH_NO_VIDEO:   return TR(S_ST_NO_VIDEO);
    case UI_CH_OFFLINE:    return TR(S_ST_OFFLINE);
    case UI_CH_AUTH:       return TR(S_ST_AUTH);
    case UI_CH_CODEC:      return TR(S_ST_CODEC);
    default:               *detail = st->state; return TR(S_ST_NO_VIDEO);
    }
}

/* The alarm frame: while the camera reports an event and
 * display.alert_frame is on, blinking (L.alert_tick: 3 of 4 on). On and
 * off, never fading: a translucent edge over a colour-keyed hole would
 * show the key colour through it. */
static void alert_show(cell_t *c)
{
    int on = L.osd.alert_frame && c->ch >= 0 && ui_channel(c->ch)->events && L.alert_tick % 4 != 3;
    if (on == !lv_obj_has_flag(c->alert, LV_OBJ_FLAG_HIDDEN)) return;   /* no redraw */
    show(c->alert, on);
}

static void feed_perm(void);

static void alert_tick_cb(lv_timer_t *t)
{
    (void)t;
    feed_perm();
    if (!L.osd.alert_frame) return;
    ++L.alert_tick;
    for (int i = 0; i < L.n_cells; ++i) alert_show(&L.cells[i]);
}

/* ---- sound ------------------------------------------------------------------------- */

static int audio_offered(void) { return ui_model()->audio_select != NULL; }

static int on_screen(int ch);

/* The channel heard now: the one turned on, while its tile is live on
 * the screen (not playing back in it). */
static int audio_heard(void)
{
    if (!audio_offered() || L.audio_ch < 0 || L.audio_ch == L.quick_ch || !on_screen(L.audio_ch)) return -1;
    return L.audio_ch;
}

static void speaker_show(cell_t *c)
{
    if (!c->spk) return;
    /* Only a camera that sends sound: a silent one shows none. */
    show(c->spk, c->ch >= 0 && ui_channel(c->ch)->audio[0] && c->ch == audio_heard());
}

static void cell_update(cell_t *c);

/* The model told what is heard; every tile's speaker follows. */
static void audio_apply(void)
{
    int ch = audio_heard();
    if (audio_offered() && ch != L.audio_sent) {
        L.audio_sent = ch;
        ui_model()->audio_select(ch);
    }
    for (int i = 0; i < L.n_cells; ++i) cell_update(&L.cells[i]);
}

/* Channel `ch` heard, in place of any other, or not (it was): the
 * toolbar's speaker, A. */
static void audio_toggle(int ch)
{
    if (ch < 0 || !audio_offered()) return;
    L.audio_ch = L.audio_ch == ch ? -1 : ch;
    audio_apply();
}

static void speaker_click_cb(lv_event_t *e)
{
    cell_t *c = lv_event_get_user_data(e);
    audio_toggle(c->ch);
}

/* ---- a tile's toolbar ------------------------------------------------------------------------ */

static int talk_allowed(int ch);
static void quick_toggle(int ch);
static void talk_tile(int ch);
static void do_action(int act, int ch);

/* A snapshot's only answer on the screen is its button, no message: the
 * icon in the accent colour while it is taken, the button lit for a
 * moment when it is kept, red twice when there is none (the reason goes
 * to the log). Kept by channel, as the tiles are built again; a tile
 * whose toolbar is not up (S, F12) shows that button alone meanwhile, in
 * the toolbar's place. */
enum { SNAP_FB_NONE, SNAP_FB_TAKING, SNAP_FB_SAVED, SNAP_FB_FAILED };
static struct {
    int      state;
    uint32_t t0;
} g_snap_fb[UI_MAX_CHANNELS];
static lv_timer_t *g_snap_fb_timer;

static int snap_fb(int ch) { return ch >= 0 && ch < UI_MAX_CHANNELS ? g_snap_fb[ch].state : SNAP_FB_NONE; }

/* A toolbar button: square and opaque, as everything over the video
 * (a translucent edge over a colour-keyed hole shows the key). */
static lv_obj_t *tb_btn(lv_obj_t *bar, const lv_image_dsc_t *img, lv_event_cb_t cb, void *u)
{
    lv_obj_t *b = lv_obj_create(bar);
    ui_plain(b);
    lv_obj_set_size(b, TB_BTN, TB_BTN);
    lv_obj_set_style_bg_color(b, UI_C(PANEL), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(b, UI_C(LINE), 0);
    lv_obj_set_style_border_width(b, 1, 0);
    lv_obj_set_style_bg_color(b, UI_C(HOVER), LV_STATE_HOVERED);
    lv_obj_set_style_border_color(b, UI_C(ACCENT), LV_STATE_HOVERED);
    lv_obj_set_style_bg_color(b, UI_C(PANEL2), LV_STATE_PRESSED);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, u);
    lv_obj_center(ui_icon(b, img, VG_COLOR_TEXT));
    return b;
}

static void tb_icon(lv_obj_t *b, const lv_image_dsc_t *img, uint32_t rgb)
{
    lv_obj_t *i = lv_obj_get_child(b, 0);
    img = ui_icon_at(img, ui_scale_pct);
    if (lv_image_get_src(i) != img) lv_image_set_src(i, img);
    lv_obj_set_style_image_recolor(i, lv_color_hex(rgb), 0);
}

static int quick_offered(void)
{
    const ui_play_src_t *src = ui_play_source();
    return src && src->start_in_tile && !ui_model()->fixed_tiles;
}

/* The snapshot button as its feedback is now (g_snap_fb). */
static void snap_look(cell_t *c)
{
    int fb = snap_fb(c->ch);
    int red = fb == SNAP_FB_FAILED && lv_tick_elaps(g_snap_fb[c->ch].t0) / SNAP_BLINK_MS % 2 == 0;
    if (fb == SNAP_FB_SAVED) lv_obj_add_state(c->b_snap, LV_STATE_USER_1);
    else lv_obj_remove_state(c->b_snap, LV_STATE_USER_1);
    if (red) lv_obj_add_state(c->b_snap, LV_STATE_USER_2);
    else lv_obj_remove_state(c->b_snap, LV_STATE_USER_2);
    tb_icon(c->b_snap, &ui_icon_tb_snapshot, fb == SNAP_FB_TAKING ? VG_COLOR_ACCENT : VG_COLOR_TEXT);
}

/* The name sharing the icons' line gets `room` px (-1: its own width
 * again, the toolbar down): the toolbar's buttons go first, the name is
 * cut, or hidden when that would leave too little of it to read. */
static void sig_update(cell_t *c);

static void name_room(cell_t *c, int room)
{
    if (!c->name || !c->name_line || c->ch < 0 || c->name_off) return;
    /* The signal's plate goes with the name: the toolbar leaves room for
     * both, the name is cut first. */
    if (c->sig && c->sig_on && room >= 0) {
        lv_obj_update_layout(c->sig);
        room -= lv_obj_get_width(c->sig) + VG_SPACE_XS;
    }
    if (c->name_cut) {
        lv_obj_set_style_max_width(c->name, c->name_max, 0);
        show(c->name, 1);
        c->name_cut = 0;
    }
    if (room < 0) return;
    lv_obj_update_layout(c->name);
    if (lv_obj_get_width(c->name) <= room) return;
    c->name_cut = 1;
    if (room >= NAME_MIN) lv_obj_set_style_max_width(c->name, room, 0);
    else show(c->name, 0);
}

/* What the toolbar of tile `c` has, and whether it is up: while the
 * pointer is on the tile, or (the snapshot button alone) while a
 * snapshot's feedback shows. On the icons' line, centred on it, next to
 * the icons on the tile's inner side, so it moves along as they come and
 * go; the buttons that do not fit there go, the last first: a 32- or
 * 64-way split's tile has room for one or two. */
static void toolbar_update(cell_t *c)
{
    if (!c->bar) return;
    const ui_chan_t *st = c->ch >= 0 ? ui_channel(c->ch) : NULL;
    int up = st && c->ch == L.hover_ch && st->configured && st->status != UI_CH_EMPTY;
    int fb = snap_fb(c->ch) != SNAP_FB_NONE && ui_model()->snapshot;
    if (!up && !fb) {
        show(c->bar, 0);
        name_room(c, -1);
        sig_update(c);
        return;
    }
    enum { B_QUICK, B_SNAP, B_TALK, B_SPK };
    lv_obj_t *const b[4] = { c->b_quick, c->b_snap, c->b_talk, c->b_spk };
    int on[4] = { 0, ui_model()->snapshot != NULL, 0, 0 };
    if (up) {
        on[B_QUICK] = quick_offered();
        if (on[B_QUICK])
            tb_icon(c->b_quick, &ui_icon_tb_quick, L.quick_ch == c->ch ? VG_COLOR_ACCENT : VG_COLOR_TEXT);
        if (talk_allowed(c->ch)) {
            ui_talk_t t;
            ui_model()->talk_get(c->ch, &t);
            on[B_TALK] = t.supported != 0 || t.state != UI_TALK_IDLE;
            if (on[B_TALK]) tb_icon(c->b_talk, &ui_icon_talk, L.talk_ch == c->ch ? VG_COLOR_BAD : VG_COLOR_TEXT);
        }
        on[B_SPK] = audio_offered() && st->audio[0] && c->ch != L.quick_ch;
        if (on[B_SPK]) {
            int heard = audio_heard() == c->ch;
            tb_icon(c->b_spk, heard ? &ui_icon_audio : &ui_icon_tb_mute, heard ? VG_COLOR_ACCENT : VG_COLOR_TEXT2);
        }
    }
    if (on[B_SNAP]) snap_look(c);
    int room = c->w - 2 * VG_SPACE_SM, dx = 0;
    if (!lv_obj_has_flag(c->icons, LV_OBJ_FLAG_HIDDEN)) {
        lv_obj_update_layout(c->icons);
        dx = lv_obj_get_width(c->icons) + VG_SPACE_SM;
    }
    room -= dx;
    static const int drop[] = { B_SPK, B_TALK, B_QUICK, B_SNAP };
    int n = on[0] + on[1] + on[2] + on[3];
    for (size_t i = 0; i < sizeof drop / sizeof drop[0] && n && n * TB_BTN + (n - 1) * VG_SPACE_XS > room; ++i)
        if (on[drop[i]]) {
            on[drop[i]] = 0;
            --n;
        }
    for (int i = 0; i < 4; ++i) show(b[i], on[i]);
    if (!n) {
        show(c->bar, 0);
        name_room(c, -1);
        sig_update(c);
        return;
    }
    osd_place_at(c->bar, L.osd.icons, dx, c->line_dy);
    show(c->bar, 1);
    lv_obj_move_foreground(c->bar);
    name_room(c, room - (n * TB_BTN + (n - 1) * VG_SPACE_XS) - VG_SPACE_SM);
    sig_update(c);
}

static cell_t *cell_of(int ch)
{
    for (int i = 0; ch >= 0 && i < L.n_cells; ++i)
        if (L.cells[i].ch == ch) return &L.cells[i];
    return NULL;
}

static void toolbar_refresh(int ch)
{
    cell_t *c = cell_of(ch);
    if (c) toolbar_update(c);
}

/* The tile under the pointer gets its toolbar (polled with the bar's)
 * while the pointer moves: TB_IDLE after it stops, the toolbar goes,
 * unless the pointer rests on the toolbar itself. Moving or a click
 * (arrows_poll's arrow_moved_ms) brings it back. */
static void hover_poll(void)
{
    lv_point_t p;
    int ch = -1, on_bar = 0;
    if (ui_pointer(&p) && lv_screen_active() == L.scr && !ui_popup_is_open() && !ui_ptz_is_open())
        for (int i = 0; i < L.n_cells; ++i) {
            lv_area_t a;
            lv_obj_get_coords(L.cells[i].obj, &a);
            if (p.x >= a.x1 && p.x <= a.x2 && p.y >= a.y1 && p.y <= a.y2) {
                ch = L.cells[i].ch;
                lv_obj_t *bar = L.cells[i].bar;
                if (bar && !lv_obj_has_flag(bar, LV_OBJ_FLAG_HIDDEN)) {
                    lv_obj_get_coords(bar, &a);
                    on_bar = p.x >= a.x1 && p.x <= a.x2 && p.y >= a.y1 && p.y <= a.y2;
                }
            }
        }
    if (ch >= 0 && !on_bar && lv_tick_elaps(L.arrow_moved_ms) >= TB_IDLE) ch = -1;
    if (ch == L.hover_ch) return;
    int was = L.hover_ch;
    L.hover_ch = ch;
    toolbar_refresh(was);
    toolbar_refresh(ch);
}

static void tb_quick_cb(lv_event_t *e)
{
    L.quick_kbd = 0;
    quick_toggle(((cell_t *)lv_event_get_user_data(e))->ch);
}
static void tb_snap_cb(lv_event_t *e) { do_action(ACT_SNAPSHOT, ((cell_t *)lv_event_get_user_data(e))->ch); }
static void tb_talk_cb(lv_event_t *e) { talk_tile(((cell_t *)lv_event_get_user_data(e))->ch); }

/* ---- the signal kind's plate ---------------------------------------------------- */

static const char *sig_text(int s)
{
    static const char *const k[UI_SIGS] = { N_("AUTO"), N_("CVBS"), N_("AHD"), N_("TVI"), N_("CVI") };
    return s >= 0 && s < UI_SIGS ? _(k[s]) : "?";
}

/* The plate as the channel has it now: hidden without a kind to choose
 * (or without its name, which it stands beside); the kind asked for cut
 * into it, AUTO by default. */
static void sig_update(cell_t *c)
{
    if (!c->sig) return;
    int want = 0, now = 0;
    unsigned offered = 0;
    c->sig_on = c->ch >= 0 && c->name && ui_model()->sig_get &&
                ui_model()->sig_get(c->ch, &want, &now, &offered) == 0 && offered;
    if (!c->sig_on || lv_obj_has_flag(c->name, LV_OBJ_FLAG_HIDDEN)) {
        show(c->sig, 0);
        return;
    }
    if (want != c->sig_want || lv_obj_has_flag(c->sig, LV_OBJ_FLAG_HIDDEN)) {
        c->sig_want = want;
        c->sig_now = now;
        lv_label_set_text(c->sig_l, sig_text(want));
    }
    show(c->sig, 1);
    /* Beside the name, on the tile's side of it. */
    lv_obj_update_layout(c->name);
    if (pos_right(L.osd.name)) lv_obj_align_to(c->sig, c->name, LV_ALIGN_OUT_LEFT_MID, -VG_SPACE_XS, 0);
    else lv_obj_align_to(c->sig, c->name, LV_ALIGN_OUT_RIGHT_MID, VG_SPACE_XS, 0);
}

/* The next kind after the one asked for, in the order auto, AHD, CVI,
 * TVI, CVBS, then auto again; saved (cameras[].signal). A kind the Mode
 * does not carry (CVBS in an HD one) is kept for when one does. */
static void sig_next_now(void *arg)
{
    int ch = (int)(intptr_t)arg, want = 0, now = 0;
    unsigned offered = 0;
    const ui_model_t *m = ui_model();
    if (!m->sig_get || !m->sig_save || m->sig_get(ch, &want, &now, &offered) || !offered) return;
    static const int order[] = { UI_SIG_AUTO, UI_SIG_AHD, UI_SIG_CVI, UI_SIG_TVI, UI_SIG_CVBS };
    int at = 0, n = (int)(sizeof order / sizeof order[0]);
    for (int k = 0; k < n; ++k)
        if (order[k] == want) at = k;
    int next = order[(at + 1) % n];
    if (m->sig_save(ch, next) < 0) {
        ui_toast(UI_TOAST_BAD, _("Signal not saved"));
        return;
    }
    if (next != UI_SIG_AUTO && !(offered & (1u << next)))
        ui_toast(UI_TOAST_WARN, _("%s: not in this Mode (%s), kept for one that has it"), sig_text(next),
                 next == UI_SIG_CVBS ? _("CVBS needs D1 or 960H") : _("HD needs 720P or 1080"));
    cell_t *c = cell_of(ch);
    if (c && c->sig) {
        c->sig_want = -1;                       /* drawn again */
        sig_update(c);
    }
}

static void sig_click_cb(lv_event_t *e)
{
    cell_t *c = lv_event_get_user_data(e);
    if (c->ch >= 0) ui_with_perm(UI_PERM_CAMERAS, sig_next_now, (void *)(intptr_t)c->ch);
}

static void sig_create(cell_t *c, lv_obj_t *tile, const lv_font_t *f)
{
    if (c->ch < 0 || !c->name) return;
    c->sig = lv_obj_create(tile);
    ui_plain(c->sig);
    lv_obj_set_size(c->sig, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(c->sig, LV_OPA_90, 0);
    lv_obj_set_style_bg_color(c->sig, UI_C(TEXT), 0);
    /* Cut in: the tile's own dark through a light plate, a dark rim. */
    lv_obj_set_style_border_width(c->sig, 1, 0);
    lv_obj_set_style_border_color(c->sig, UI_C(OUTLINE), 0);
    lv_obj_set_style_border_opa(c->sig, LV_OPA_60, 0);
    lv_obj_set_style_pad_hor(c->sig, UI_PX(3), 0);
    lv_obj_set_style_pad_ver(c->sig, 0, 0);
    lv_obj_set_style_radius(c->sig, UI_PX(3), 0);
    /* 75 % of that, its left edge and middle where they were. */
    lv_obj_set_style_transform_scale(c->sig, 192, 0);
    lv_obj_set_style_transform_pivot_x(c->sig, 0, 0);
    lv_obj_set_style_transform_pivot_y(c->sig, LV_PCT(50), 0);
    lv_obj_add_flag(c->sig, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(c->sig, VG_SPACE_XS);
    lv_obj_set_style_bg_opa(c->sig, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_add_event_cb(c->sig, sig_click_cb, LV_EVENT_CLICKED, c);
    c->sig_l = lv_label_create(c->sig);
    lv_obj_set_style_text_font(c->sig_l, f, 0);
    lv_obj_set_style_text_color(c->sig_l, UI_C(BG), 0);
    lv_obj_set_style_text_letter_space(c->sig_l, 0, 0);
    c->sig_want = c->sig_now = -1;
    lv_obj_add_flag(c->sig, LV_OBJ_FLAG_HIDDEN);
}

/* The format's moment on tile `c`, while the centre has nothing else to
 * say (its state goes first) and no recording plays in it. */
static void fmt_update(cell_t *c)
{
    if (!c->fmt) return;
    int on = c->ch >= 0 && c->ch != L.quick_ch && fmt_due(c->ch) && lv_obj_has_flag(c->mid, LV_OBJ_FLAG_HIDDEN);
    if (on) ui_outlined_set_text(c->fmt, ui_channel(c->ch)->sig_label);
    if (on == !lv_obj_has_flag(c->fmt, LV_OBJ_FLAG_HIDDEN)) return;   /* no redraw */
    show(c->fmt, on);
}

static void cell_update(cell_t *c)
{
    if (c->ch < 0) {                    /* past the platform's channels */
        if (c->name) show(c->name, 0);
        if (c->sig) show(c->sig, 0);
        show(c->icons, 0);
        show(c->mid, 0);
        show(c->add, 0);
        show(c->alert, 0);
        if (c->bar) show(c->bar, 0);
        if (c->fmt) show(c->fmt, 0);
        return;
    }
    const ui_chan_t *st = ui_channel(c->ch);
    fmt_watch(c->ch);
    char buf[64];
    ui_chan_title(c->ch, buf, sizeof buf);
    int empty = st->status == UI_CH_EMPTY;
    if (c->name) {
        int off = L.osd.name_auto && st->own_name;
        if (off != c->name_off) {
            name_room(c, -1);           /* its own width again; the toolbar cuts it anew */
            c->name_off = off;
            show(c->name, !off);
        }
        ui_outlined_set_text(c->name, buf);
        ui_outlined_set_color(c->name, empty ? UI_C(TEXT2) : UI_C(TEXT));
    }
    sig_update(c);

    int rec = L.osd.rec && st->recording, any = rec;
    show(c->rec, rec);
    int slow = st->slow_link && st->status == UI_CH_LIVE;
    show(c->slow, slow);
    any |= slow;
    speaker_show(c);
    any |= c->spk && !lv_obj_has_flag(c->spk, LV_OBJ_FLAG_HIDDEN);
    for (int i = 0; i < N_EVENT_ICONS; ++i) {
        int on = L.osd.alarms && ((st->events >> i) & 1);
        show(c->ev[i], on);
        any |= on;
    }
    show(c->icons, any);
    alert_show(c);

    show(c->add, empty);
    if (!empty) show(c->add_caption, 0);
    toolbar_update(c);
    int an = analog_state(st);
    /* Playing back in the tile: the recording's state is on its bar. */
    if (empty || c->ch == L.quick_ch || (st->status == UI_CH_LIVE && !st->no_decoder) || an == 0) {
        show(c->mid, 0);
        fmt_update(c);
        return;
    }
    lv_color_t col = UI_C(BAD);
    const char *detail = "";
    ui_outlined_set_text(c->mid_l1, an == 1 ? TR(S_ST_NO_VIDEO) : status_text(st, &col, &detail));
    ui_outlined_set_color(c->mid_l1, col);
    ui_outlined_set_text(c->mid_l2, detail);
    show(c->mid_l2, *detail && !c->tiny);
    show(c->mid, 1);
    fmt_update(c);
}

/* Full screen from the sub-stream, no decoder to be had for the main one:
 * said once each time it comes to that. */
static void refused_note(const cell_t *c, const ui_chan_t *st)
{
    static int told = -1;
    if (L.layout != 1 && !L.fs) {
        told = -1;
        return;
    }
    if (!st->main_refused) {
        if (told == c->ch) told = -1;
        return;
    }
    if (told == c->ch) return;
    told = c->ch;
    ui_toast(UI_TOAST_WARN, _("CAM%d: not enough video memory for its main stream, the sub-stream is shown"), c->ch + 1);
}

static void cell_observer_cb(lv_observer_t *o, lv_subject_t *s)
{
    (void)s;
    cell_t *c = lv_observer_get_user_data(o);
    cell_update(c);
    if (c->ch >= 0) refused_note(c, ui_channel(c->ch));
}

static void set_layout(int layout, int page);
static void show_layout(int layout, int page);

/* A camera whose main stream is over the Mode's largest picture shows its
 * sub-stream full screen too: said, and where to change it. */
static void capped_note(int ch)
{
    const ui_chan_t *st = ch >= 0 && ch < n_channels() ? ui_channel(ch) : NULL;
    if (!st || !st->main_capped || !ui_model()->max_res[0]) return;
    ui_toast(UI_TOAST_WARN,
             _("%s mode: CAM%d's %.0fMP main stream is shown from its sub-stream (Operation > Mode; or lower it in "
             "the camera's settings)"),
             ui_model()->max_res, ch + 1, (double)st->main_w * st->main_h / 1e6);
}

static void toggle_full_screen(int ch)
{
    if (ui_model()->fixed_tiles || ch < 0) return;
    if (L.fs) {
        L.fs = 0;
        /* the page it was opened from, when the camera is on it (a view's
         * window may keep one on every page) */
        ui_cell_t g[UI_LAYOUT_MAX];
        int page = ui_layout_page_of(L.fs_layout, ch), n = ui_layout_cells(L.gw, L.sh, L.fs_layout, L.fs_page, n_channels(), g);
        for (int i = 0; i < n; ++i)
            if (g[i].ch == ch) page = L.fs_page;
        set_layout(L.fs_layout, page);
    } else if (L.layout == 1) {
        int back = layout_offered(4) ? 4 : 1;
        set_layout(back, ui_layout_page_of(back, ch));
    } else {
        L.fs_layout = L.layout;
        L.fs_page = L.page;
        show_layout(1, ch);
        L.fs = 1;
        capped_note(ch);
    }
}

/* After the click's event: the new layout deletes the tile clicked. */
static void full_screen_async(void *ch) { toggle_full_screen((int)(intptr_t)ch); }

/* An empty tile's "+": Channels, the channel's row marked and in view, its
 * Add and Manual add putting a camera there (after the click's event). */
static void add_now(void *ch) { ui_channels_open_at((int)(intptr_t)ch); }

static void add_async(void *ch) { ui_with_perm(UI_PERM_CAMERAS, add_now, ch); }

static void channels_now(void *u)
{
    (void)u;
    ui_channels_open();
}

static void record_now(void *u)
{
    (void)u;
    ui_storage_open(UI_STORAGE_BASIC);
}

static void display_now(void *u)
{
    (void)u;
    ui_display_open();
}

static void add_click_cb(lv_event_t *e)
{
    cell_t *c = lv_event_get_user_data(e);
    if (c->ch >= 0) lv_async_call(add_async, (void *)(intptr_t)c->ch);
}

/* "Add camera" under the "+": while the pointer is on it, or the
 * keyboard on its tile. */
static void add_caption(cell_t *c, int on)
{
    show(c->add_caption, on && c->ch >= 0 && ui_channel(c->ch)->status == UI_CH_EMPTY);
}

static void add_hover_cb(lv_event_t *e)
{
    cell_t *c = lv_event_get_user_data(e);
    add_caption(c, lv_event_get_code(e) == LV_EVENT_HOVER_OVER ||
                       (lv_obj_has_state(c->obj, LV_STATE_FOCUSED) && ui_keyboard_in_use()));
}

/* ---- digital zoom ------------------------------------------------------------------------ */

static int clock_offset(const ui_cell_t *g, int p, int w, int h);

static void zoom_apply(void *u, const ui_rect_t *z)
{
    cell_t *c = u;
    if (c->ch < 0 || !ui_model()->zoom) return;
    ui_model()->zoom(c->ch, z);
    if (z) L.zoomed |= 1ull << c->ch;
    else L.zoomed &= ~(1ull << c->ch);
}

/* A picture to zoom, nothing over it that has the pointer or the wheel. */
static int zoom_allowed(void *u)
{
    cell_t *c = u;
    if (c->ch < 0 || c->ch == L.quick_ch || lv_screen_active() != L.scr || ui_popup_is_open() || ui_ptz_is_open())
        return 0;
    const ui_chan_t *st = ui_channel(c->ch);
    return st->status == UI_CH_LIVE && !st->no_decoder;
}

/* Every tile at 1x (their selections dropped), and any channel still
 * given a zoom (its tile gone) too. */
static void zoom_reset_all(void)
{
    for (int i = 0; i < L.n_cells; ++i) ui_zoom_reset(&L.cells[i].zoom);
    for (int ch = 0; L.zoomed && ch < UI_MAX_CHANNELS; ++ch)
        if (L.zoomed & 1ull << ch) {
            ui_model()->zoom(ch, NULL);
            L.zoomed &= ~(1ull << ch);
        }
}

static void zoom_reset_ch(int ch)
{
    cell_t *c = cell_of(ch);
    if (c) ui_zoom_reset(&c->zoom);
}

/* The zoom's chip in the first corner the name leaves at the edge
 * without the icons (their line, with the toolbar, may reach across the
 * other), clear of the clock. */
static void zoom_chip_place(cell_t *c, const ui_cell_t *g)
{
    static const int corners[] = { UI_POS_TL, UI_POS_TR, UI_POS_BL, UI_POS_BR };
    int p = UI_POS_TL;
    for (size_t i = 0; i < sizeof corners / sizeof corners[0]; ++i)
        if (corners[i] != L.osd.name && pos_top(corners[i]) != pos_top(L.osd.icons)) {
            p = corners[i];
            break;
        }
    lv_obj_t *chip = ui_zoom_chip(&c->zoom);
    lv_obj_update_layout(chip);
    osd_place(chip, p, clock_offset(g, p, lv_obj_get_width(chip), lv_obj_get_height(chip)));
}

/* The wheel over the live view: the tile under the pointer zooms. */
int ui_live_wheel(int steps)
{
    lv_point_t p;
    if (!L.scr || lv_screen_active() != L.scr || !ui_pointer(&p)) return 0;
    for (int i = 0; i < L.n_cells; ++i)
        if (ui_zoom_wheel_at(&L.cells[i].zoom, steps, &p)) return 1;
    return 0;
}

static void cell_click_cb(lv_event_t *e)
{
    cell_t *c = lv_event_get_user_data(e);
    lv_indev_t *in = lv_indev_active();
    if (in && lv_indev_get_type(in) == LV_INDEV_TYPE_KEYPAD) {
        /* Enter on the selected tile (gridnav passes the click on): an
         * empty one adds a camera there, another goes full screen. */
        if (c->ch >= 0 && ui_channel(c->ch)->status == UI_CH_EMPTY)
            lv_async_call(add_async, (void *)(intptr_t)c->ch);
        else if (c->ch >= 0)
            lv_async_call(full_screen_async, (void *)(intptr_t)c->ch);
        return;
    }
    /* The end of a zoom's drag, or a click on its rectangle: not the tile's. */
    if (ui_zoom_click_taken(&c->zoom)) return;
    /* The keyboard's selection follows the mouse: Enter after a click
     * means the tile clicked. */
    ui_gridnav_focus(L.grid, c->obj);
    L.sel_ch = c->ch;
    /* LVGL 9.2 has no double-click event: two clicks on the same tile
     * within the token's interval are one. */
    if (c->ch >= 0 && c->ch == L.click_ch && lv_tick_elaps(L.click_ms) <= VG_DURATION_DOUBLE_CLICK) {
        L.click_ch = -1;
        lv_async_call(full_screen_async, (void *)(intptr_t)c->ch);
        return;
    }
    L.click_ch = c->ch;
    L.click_ms = lv_tick_get();
}

static void flash_done_cb(lv_timer_t *t)
{
    cell_t *c = lv_timer_get_user_data(t);
    lv_obj_add_flag(c->flash, LV_OBJ_FLAG_HIDDEN);
    c->flash_timer = NULL;
}

static void cell_focused_cb(lv_event_t *e)
{
    cell_t *c = lv_event_get_user_data(e);
    if (lv_event_get_code(e) == LV_EVENT_FOCUSED) {
        L.sel_ch = c->ch;
        for (int i = 0; i < L.n_cells; ++i) cell_update(&L.cells[i]);
    }
    add_caption(c, lv_event_get_code(e) == LV_EVENT_FOCUSED && ui_keyboard_in_use());
}

static void cell_deleted_cb(lv_event_t *e)
{
    cell_t *c = lv_event_get_user_data(e);
    if (c->flash_timer) lv_timer_delete(c->flash_timer);
    c->flash_timer = NULL;
}

/* How far something about w x h at corner `p` of tile `g` moves in (up
 * from the bottom, down from the top) to clear the clock, which can be at
 * any corner of the screen or the middle of its top or bottom edge: 0
 * when the two do not meet. */
static int clock_offset(const ui_cell_t *g, int p, int w, int h)
{
    if (!L.clock) return 0;
    lv_area_t c;
    lv_obj_get_coords(L.clock, &c);
    int top = pos_top(p);
    int x0 = pos_left(p) ? g->x + VG_SPACE_SM : g->x + g->w - VG_SPACE_SM - w, x1 = x0 + w;
    int y0 = top ? g->y + VG_SPACE_SM : g->y + g->h - VG_SPACE_SM - h, y1 = y0 + h;
    /* the outline reaches a pixel past either */
    if (x1 + 1 < c.x1 - 1 || x0 - 1 > c.x2 + 1 || y1 + 1 < c.y1 - 1 || y0 - 1 > c.y2 + 1) return 0;
    return top ? c.y2 + VG_SPACE_XS + 2 - y0 : y1 - (c.y1 - VG_SPACE_XS - 2);
}

static void cell_build(cell_t *c, const ui_cell_t *g)
{
    memset(c, 0, sizeof *c);
    c->ch = g->ch;
    lv_obj_t *o = lv_obj_create(L.grid);
    ui_plain(o);
    lv_obj_set_pos(o, g->x, g->y);
    lv_obj_set_size(o, g->w, g->h);
    /* The hole: a plain fill (no gradient), or a colour key would not
     * match every pixel. */
    lv_obj_set_style_bg_color(o, L.hole, 0);
    lv_obj_set_style_bg_opa(o, L.hole_opa, 0);
    /* The dividers: each tile's edge, 2 px between two. Without them the
     * holes touch and so do the pictures (the tiles share their edges,
     * and so do the video windows they are mapped to). */
    lv_obj_set_style_border_color(o, UI_C(LINE), 0);
    lv_obj_set_style_border_width(o, L.osd.dividers ? 1 : 0, 0);
    lv_obj_add_flag(o, LV_OBJ_FLAG_CLICKABLE);
    /* The focus ring inside the tile's edge, over the video's outermost
     * pixels: outside it would cover the neighbour. */
    lv_obj_add_style(o, &ui_st_focus_in, LV_STATE_FOCUSED);
    lv_obj_add_event_cb(o, cell_click_cb, LV_EVENT_CLICKED, c);
    lv_obj_add_event_cb(o, cell_focused_cb, LV_EVENT_FOCUSED, c);
    lv_obj_add_event_cb(o, cell_focused_cb, LV_EVENT_DEFOCUSED, c);
    lv_obj_add_event_cb(o, cell_deleted_cb, LV_EVENT_DELETE, c);
    c->obj = o;
    /* Digital zoom: the wheel anywhere; a rectangle in single view. */
    if (c->ch >= 0 && ui_model()->zoom && !ui_model()->fixed_tiles)
        ui_zoom_attach(&c->zoom, o, L.n_cells == 1, zoom_apply, zoom_allowed, c);

    /* Small for the UI's size: at a smaller one, more fits. */
    int small = g->w < UI_PX(400);
    c->tiny = g->w < UI_PX(240);
    const ui_osd_t *osd = &L.osd;
    /* The name in its corner, a size smaller in a small tile, clear of the
     * clock. */
    int name_dy = 0, name_h = 0;
    if (osd->name != UI_POS_OFF) {
        const lv_font_t *f = osd_font(osd->name_size - (small && osd->name_size > 0));
        c->name = ui_osd_text(o, f, VG_COLOR_TEXT, osd->name_bg);
        lv_obj_set_style_max_width(c->name, g->w / 2, 0);
        lv_label_set_long_mode(c->name, LV_LABEL_LONG_CLIP);
        name_h = lv_font_get_line_height(f) + (osd->name_bg == UI_OSD_BOX ? 2 * VG_SPACE_XS : 0);
        name_dy = clock_offset(g, osd->name, LV_MIN(NAME_W, g->w / 2), name_h);
        osd_place(c->name, osd->name, name_dy);
        /* The plate a size below the name, and smaller still beside the
         * smallest name: a note on it, not a second title. */
        int nsz = osd->name_size - (small && osd->name_size > 0);
        sig_create(c, o, osd_font(nsz > 0 ? nsz - 1 : 0));
    }

    /* Icons only, small, in the design tokens' colours; past the name
     * when they share its corner. */
    static const lv_image_dsc_t *const ev_img[N_EVENT_ICONS] = {
        &ui_icon_ev_motion, &ui_icon_ev_human,      &ui_icon_ev_face,   &ui_icon_ev_vehicle,  &ui_icon_ev_line,
        &ui_icon_ev_intrusion, &ui_icon_ev_video_loss, &ui_icon_ev_tamper, &ui_icon_ev_alarm_in, &ui_icon_ev_other,
        &ui_icon_ev_animal, &ui_icon_ev_loiter,
    };
    c->icons = icon_row(o, osd->icons_bg);
    int icons_h = ICON_PX + (osd->icons_bg == UI_OSD_BOX ? 2 * VG_SPACE_XS : 2);
    /* The icons' line carries the toolbar too, taller than the icons and
     * centred on them, and as long as both: the whole of it keeps clear
     * of the name and the clock, not only the icons. */
    int line_h = c->ch >= 0 ? LV_MAX(icons_h, TB_BTN) : icons_h, half = (line_h - icons_h) / 2, icons_dy;
    if (osd->icons == osd->name) {
        icons_dy = name_dy + name_h + VG_SPACE_XS + half;
    } else {
        int line_w = LV_MIN(g->w - 2 * VG_SPACE_SM, ICONS_W + (c->ch >= 0 ? VG_SPACE_SM + TB_MAX : 0));
        int d = clock_offset(g, osd->icons, line_w, line_h);
        icons_dy = d ? d + half : 0;
    }
    osd_place(c->icons, osd->icons, icons_dy);
    c->w = g->w;
    c->line_dy = icons_dy - half;
    c->name_line = c->name && osd->name != osd->icons && pos_top(osd->name) == pos_top(osd->icons);
    c->name_max = g->w / 2;
    /* Quick playback's bar, the tile's width, at the icons' edge past
     * the line and a name there (and the clock). */
    int edge = pos_top(osd->icons) ? UI_POS_TL : UI_POS_BL, q_dy = c->line_dy + line_h;
    if (c->name && pos_top(osd->name) == pos_top(osd->icons)) q_dy = LV_MAX(q_dy, name_dy + name_h);
    c->q_dy = LV_MAX(q_dy + VG_SPACE_XS, clock_offset(g, edge, g->w - 2 * VG_SPACE_SM, QBAR_H));
    /* Left to right, the briefest first: events come and go, the speaker
     * stays while the channel is heard, REC for as long as it records. */
    for (int i = 0; i < N_EVENT_ICONS; ++i) c->ev[i] = ui_osd_icon(c->icons, ev_img[i], VG_COLOR_WARN, osd->icons_bg);
    if (audio_offered() && c->ch >= 0) {
        /* The camera heard; a click turns it off (the row passes the
         * rest on to the tile). */
        c->spk = ui_osd_icon(c->icons, &ui_icon_audio, VG_COLOR_ACCENT, osd->icons_bg);
        lv_obj_add_flag(c->spk, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_ext_click_area(c->spk, VG_SPACE_SM);
        lv_obj_add_event_cb(c->spk, speaker_click_cb, LV_EVENT_CLICKED, c);
        lv_obj_add_flag(c->spk, LV_OBJ_FLAG_HIDDEN);
    }
    c->slow = ui_osd_icon(c->icons, &ui_icon_slow_link, VG_COLOR_WARN, osd->icons_bg);
    c->rec = ui_osd_icon(c->icons, &ui_icon_rec, VG_COLOR_BAD, osd->icons_bg);

    /* The toolbar, on the icons' line next to them (toolbar_update): up
     * while the pointer is on the tile (hover_poll). */
    if (c->ch >= 0) {
        c->bar = lv_obj_create(o);
        ui_plain(c->bar);
        lv_obj_set_size(c->bar, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_layout(c->bar, LV_LAYOUT_FLEX);
        lv_obj_set_flex_flow(c->bar, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(c->bar, VG_SPACE_XS, 0);
        lv_obj_remove_flag(c->bar, LV_OBJ_FLAG_CLICKABLE);
        c->b_quick = tb_btn(c->bar, &ui_icon_tb_quick, tb_quick_cb, c);
        c->b_snap = tb_btn(c->bar, &ui_icon_tb_snapshot, tb_snap_cb, c);
        /* Kept (lit) and none (red): over hovered and pressed. */
        lv_obj_set_style_bg_color(c->b_snap, UI_C(ACCENT), LV_STATE_USER_1);
        lv_obj_set_style_border_color(c->b_snap, UI_C(ACCENT), LV_STATE_USER_1);
        lv_obj_set_style_bg_color(c->b_snap, UI_C(BAD), LV_STATE_USER_2);
        lv_obj_set_style_border_color(c->b_snap, UI_C(BAD), LV_STATE_USER_2);
        c->b_talk = tb_btn(c->bar, &ui_icon_talk, tb_talk_cb, c);
        c->b_spk = tb_btn(c->bar, &ui_icon_tb_mute, speaker_click_cb, c);
        lv_obj_add_flag(c->bar, LV_OBJ_FLAG_HIDDEN);
    }
    if (c->zoom.obj) zoom_chip_place(c, g);

    c->mid = lv_obj_create(o);
    ui_plain(c->mid);
    ui_inert(c->mid);
    lv_obj_set_size(c->mid, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(c->mid, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_layout(c->mid, LV_LAYOUT_FLEX);
    lv_obj_set_flex_align(c->mid, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(c->mid, VG_SPACE_XS, 0);
    lv_obj_center(c->mid);
    c->mid_l1 = ui_outlined(c->mid, c->tiny ? VG_FONT_SM_LV : small ? VG_FONT_MD_LV : VG_FONT_LG_LV, VG_COLOR_TEXT2);
    c->mid_l2 = ui_outlined(c->mid, VG_FONT_SM_LV, VG_COLOR_TEXT);
    lv_obj_set_style_max_width(c->mid_l2, g->w - 4 * VG_SPACE_LG, 0);
    lv_obj_set_style_text_align(c->mid_l2, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(c->mid_l2, LV_LABEL_LONG_WRAP);
    /* An analog input's format, where the state would be (never both);
     * on every channel's tile, as a Mode may make any analog. */
    if (c->ch >= 0) {
        c->fmt = ui_outlined(o, c->tiny ? VG_FONT_SM_LV : small ? VG_FONT_MD_LV : VG_FONT_LG_LV, VG_COLOR_TEXT);
        lv_obj_center(c->fmt);
        lv_obj_add_flag(c->fmt, LV_OBJ_FLAG_HIDDEN);
    }

    /* An empty slot: a small "+" that adds a camera on this channel, with
     * "Add camera" under it while it is hovered or its tile focused. */
    c->add = ui_disc_button(o, VG_SIZE_ADD_DISC);
    lv_obj_center(c->add);
    lv_obj_add_event_cb(c->add, add_click_cb, LV_EVENT_CLICKED, c);
    lv_obj_add_event_cb(c->add, add_hover_cb, LV_EVENT_HOVER_OVER, c);
    lv_obj_add_event_cb(c->add, add_hover_cb, LV_EVENT_HOVER_LEAVE, c);
    lv_obj_center(ui_icon(c->add, &ui_icon_add, VG_COLOR_TEXT));
    lv_obj_add_flag(c->add, LV_OBJ_FLAG_HIDDEN);
    c->add_caption = ui_outlined(o, VG_FONT_SM_LV, VG_COLOR_TEXT);
    ui_outlined_set_text(c->add_caption, TR(S_ADD_CAMERA));
    lv_obj_align(c->add_caption, LV_ALIGN_CENTER, 0, VG_SIZE_ADD_DISC / 2 + VG_SPACE_LG);
    lv_obj_add_flag(c->add_caption, LV_OBJ_FLAG_HIDDEN);

    c->alert = lv_obj_create(o);
    ui_plain(c->alert);
    lv_obj_set_size(c->alert, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_border_color(c->alert, UI_C(BAD), 0);
    lv_obj_set_style_border_width(c->alert, 3, 0);
    ui_inert(c->alert);
    lv_obj_add_flag(c->alert, LV_OBJ_FLAG_HIDDEN);

    c->flash = lv_obj_create(o);
    ui_plain(c->flash);
    lv_obj_set_size(c->flash, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_border_color(c->flash, UI_C(WARN), 0);
    lv_obj_set_style_border_width(c->flash, 3, 0);
    ui_inert(c->flash);
    lv_obj_add_flag(c->flash, LV_OBJ_FLAG_HIDDEN);

    if (c->ch >= 0)
        lv_subject_add_observer_obj(ui_subject_channel(c->ch), cell_observer_cb, o, c);
    else
        cell_update(c);
}

/* ---- layouts ---------------------------------------------------------------------------- */

static void nav_update(void)
{
    int pages = ui_layout_pages(L.layout, n_channels());
    for (int i = 0; i < N_LAYOUTS; ++i) {
        if (!L.layout_btn[i]) continue;
        if (ui_layouts[i] == L.layout) lv_obj_add_state(L.layout_btn[i], LV_STATE_CHECKED);
        else lv_obj_remove_state(L.layout_btn[i], LV_STATE_CHECKED);
    }
    lv_label_set_text_fmt(L.nav_page, "%d / %d", L.page + 1, pages);
    if (pages > 1) {
        lv_obj_remove_state(L.nav_prev, LV_STATE_DISABLED);
        lv_obj_remove_state(L.nav_next, LV_STATE_DISABLED);
    } else {
        lv_obj_add_state(L.nav_prev, LV_STATE_DISABLED);
        lv_obj_add_state(L.nav_next, LV_STATE_DISABLED);
    }
}

/* The tiles of L.layout's page L.page, anew; where each channel's goes
 * into `tiles`. */
static void cells_build(ui_rect_t *tiles)
{
    zoom_reset_all();                           /* the tiles go: 1x */
    lv_obj_clean(L.grid);
    ui_cell_t g[UI_LAYOUT_MAX];
    L.n_cells = ui_layout_cells(L.gw, L.sh, L.layout, L.page, n_channels(), g);
    memset(tiles, 0, sizeof *tiles * UI_MAX_CHANNELS);
    int sel = 0;
    for (int i = 0; i < L.n_cells; ++i) {
        cell_build(&L.cells[i], &g[i]);
        /* the 32 windows' spare cells: no channel ever, so the arrows and
         * clicks pass them by (a focused one would leave nothing selected) */
        if (i >= L.layout) ui_inert(L.cells[i].obj);
        if (g[i].ch >= 0) tiles[g[i].ch] = (ui_rect_t){ g[i].x, g[i].y, g[i].w, g[i].h };
        if (g[i].ch == L.sel_ch) sel = i;
    }
    /* The selected camera stays selected when it is still on the screen
     * (full screen and back), else the page's first tile is. */
    if (L.n_cells) {
        ui_gridnav_focus(L.grid, L.cells[sel].obj);
        L.sel_ch = L.cells[sel].ch;
    }
}

/* The tile's hole covered (black, opaque: the video under it does not
 * show), or open again. */
static void veil_set(cell_t *c, int on)
{
    if (c->veiled == on || !c->obj) return;
    c->veiled = on;
    lv_obj_set_style_bg_color(c->obj, on ? lv_color_black() : L.hole, 0);
    lv_obj_set_style_bg_opa(c->obj, on ? LV_OPA_COVER : L.hole_opa, 0);
}

static void veil_cb(lv_timer_t *t)
{
    (void)t;
    uint32_t ms = lv_tick_elaps(L.veil_t0);
    int any = 0;
    for (int i = 0; i < L.n_cells; ++i) {
        cell_t *c = &L.cells[i];
        if (!c->veiled) continue;
        if (ms >= VEIL_MAX || (ms >= VEIL_MIN && !ui_model()->settling(c->ch))) veil_set(c, 0);
        else any = 1;
    }
    if (!any) {
        lv_timer_delete(L.veil_timer);
        L.veil_timer = NULL;
    }
}

/* Every camera's tile covered until its picture settles (veil_cb), and
 * the screen drawn so now: the video moves only after this (show_tiles),
 * under the cover, not under the last frame's holes. */
static void veil_start(void)
{
    if (!ui_model()->settling) return;
    L.veil_t0 = lv_tick_get();
    int any = 0;
    for (int i = 0; i < L.n_cells; ++i)
        if (L.cells[i].ch >= 0) {
            veil_set(&L.cells[i], 1);
            any = 1;
        }
    if (!any) return;
    if (lv_screen_active() == L.scr) lv_refr_now(NULL);
    if (!L.veil_timer) L.veil_timer = lv_timer_create(veil_cb, VEIL_POLL, NULL);
}

/* The layout and page, shown (not kept: the double click's full screen,
 * or what live.* already holds). */
static void quick_stop(void);

static void show_layout(int layout, int page)
{
    if (!ui_layout_valid(layout)) return;
    quick_stop();                               /* before its tile goes */
    int n = n_channels(), pages = ui_layout_pages(layout, n);
    page = (page % pages + pages) % pages;      /* paging wraps around */
    L.layout = layout;
    L.page = page;
    L.fs = 0;
    L.click_ch = -1;

    cells_build(L.tiles);
    L.n_tiles = n;
    if (ui_model()->show_tiles && !ui_model()->fixed_tiles && !L.lent) {
        veil_start();
        ui_model()->show_tiles(L.tiles, n);
    }
    if (L.nav) nav_update();
    L.hover_ch = -1;                            /* the tiles are new: hover_poll finds it again */
    /* A view without the camera heard turns it off. */
    if (L.audio_ch >= 0 && !on_screen(L.audio_ch)) L.audio_ch = -1;
    audio_apply();
}

/* Back from playback, which had the decoders: the video where it was. */
void ui_live_tiles_again(void)
{
    L.lent = 0;
    if (!L.scr) return;                 /* vigild stops: LVGL took the live view first, then playback's page */
    if (L.n_tiles && ui_model()->show_tiles && !ui_model()->fixed_tiles) {
        veil_start();
        ui_model()->show_tiles(L.tiles, L.n_tiles);
    }
}

void ui_live_tiles_lend(const ui_rect_t *tiles, int n)
{
    if (!ui_model()->show_tiles || ui_model()->fixed_tiles) return;
    L.lent = 1;
    ui_model()->show_tiles(tiles, n);
}

/* ---- live.*: the grid kept across restarts --------------------------------------------- */

/* The user's views, `v` of UI_VIEWS_MAX: how many. */
static int views_read(ui_view_t *v)
{
    return ui_model()->views_get && !ui_model()->fixed_tiles ? ui_model()->views_get(v, UI_VIEWS_MAX) : 0;
}

/* View `name`'s layout, 0 none. */
static int view_named(const char *name)
{
    for (int i = 0; name[0] && i < L.n_views; ++i)
        if (!strcmp(L.views[i].name, name)) return UI_LAYOUT_VIEW + i;
    return 0;
}

/* live.layout as windows, or live.view's layout (0: none stored), and
 * live.page from 0. */
static void live_stored(int *layout, int *page)
{
    *layout = *page = 0;
    int view = 0;
    int s = section_of("live");
    if (s < 0) return;
    const ui_section_t *u = &ui_model()->sections[s];
    for (int f = 0; f < u->n_fields; ++f) {
        char v[sizeof((ui_view_t *)0)->name];
        ui_model()->get_value(s, -1, f, v, sizeof v);
        if (!strcmp(u->fields[f].key, "view")) view = view_named(v);
        else if (!strcmp(u->fields[f].key, "page")) *page = atoi(v) > 1 ? atoi(v) - 1 : 0;
        else if (!strcmp(u->fields[f].key, "layout"))
            for (int i = 0; i < ui_n_layouts; ++i)
                if (!strcmp(ui_layout_name(ui_layouts[i]), v)) *layout = ui_layouts[i];
    }
    if (view) *layout = view;
}

/* live.ai_show. */
static void feed_show_stored(char *out, size_t cap)
{
    int s = section_of("live");
    out[0] = 0;
    if (s < 0) return;
    const ui_section_t *u = &ui_model()->sections[s];
    for (int f = 0; f < u->n_fields; ++f)
        if (!strcmp(u->fields[f].key, "ai_show")) ui_model()->get_value(s, -1, f, out, cap);
}

/* live.ai_events, on a build that has them. */
static int feed_stored(void)
{
    int s = section_of("live");
    if (s < 0 || !ui_feed_offered()) return 0;
    const ui_section_t *u = &ui_model()->sections[s];
    for (int f = 0; f < u->n_fields; ++f) {
        char v[8];
        if (strcmp(u->fields[f].key, "ai_events")) continue;
        ui_model()->get_value(s, -1, f, v, sizeof v);
        return v[0] == '1';
    }
    return 0;
}

static int default_layout(void) { return n_channels() > 1 && layout_offered(4) ? 4 : 1; }

/* What `layout` windows become on this board: the largest layout offered
 * that is not larger (a file from a board with more channels). */
static int layout_fit(int layout)
{
    if (layout >= UI_LAYOUT_VIEW) return layout_offered(layout) ? layout : default_layout();
    /* the 32 windows of a file from a smaller board are this board's 6x6:
     * 36, not the 25 that are fewer */
    if (layout == 32 && !layout_offered(32) && layout_offered(36)) return 36;
    int best = 0;
    for (int i = 0; i < ui_n_layouts; ++i)
        if (ui_layouts[i] <= layout && layout_offered(ui_layouts[i])) best = ui_layouts[i];
    return best ? best : default_layout();
}

static int page_fit(int layout, int page)
{
    int pages = ui_layout_pages(layout, n_channels());
    return page < 0 ? 0 : page >= pages ? pages - 1 : page;
}

#define LIVE_FIELDS 6

/* want_* into live.*, now (when it differs). */
static void live_save(void)
{
    if (L.save_timer) lv_timer_delete(L.save_timer);
    L.save_timer = NULL;
    int s = section_of("live"), layout, page;
    if (s < 0 || !L.want_layout) return;
    live_stored(&layout, &page);
    char shown[sizeof L.feed_kinds];
    feed_show_stored(shown, sizeof shown);
    if (layout == L.want_layout && page == L.want_page && feed_stored() == L.feed && !strcmp(shown, L.feed_kinds)) return;
    const ui_section_t *u = &ui_model()->sections[s];
    char buf[LIVE_FIELDS][96];
    int view = L.want_layout >= UI_LAYOUT_VIEW;
    const char *v[LIVE_FIELDS];
    for (int f = 0; f < u->n_fields && f < LIVE_FIELDS; ++f) {
        /* a view's own field; `layout` keeps the split from before it */
        if (!strcmp(u->fields[f].key, "view")) snprintf(buf[f], sizeof buf[f], "%s", view ? ui_layout_name(L.want_layout) : "");
        else if (!strcmp(u->fields[f].key, "layout") && !view)
            snprintf(buf[f], sizeof buf[f], "%s", ui_layout_name(L.want_layout));
        else if (!strcmp(u->fields[f].key, "page")) snprintf(buf[f], sizeof buf[f], "%d", L.want_page + 1);
        else if (!strcmp(u->fields[f].key, "ai_events")) snprintf(buf[f], sizeof buf[f], "%d", L.feed);
        else if (!strcmp(u->fields[f].key, "ai_show")) snprintf(buf[f], sizeof buf[f], "%s", L.feed_kinds);
        else ui_model()->get_value(s, -1, f, buf[f], sizeof buf[f]);
        v[f] = buf[f];
    }
    ui_errors_t errs;
    memset(&errs, 0, sizeof errs);
    /* No generation: live.* is the live view's own, the last change wins. */
    ui_save_rc_t rc = u->n_fields <= LIVE_FIELDS ? ui_model()->save(s, 1, v, NULL, 0, &errs) : UI_SAVE_FAILED;
    if (rc == UI_SAVE_OK || rc == UI_SAVE_UNSYNCED) {
        L.cfg_layout = L.want_layout;
        L.cfg_page = L.want_page;
    } else {
        ui_toast(UI_TOAST_WARN, _("The live view's layout was not saved: %s"), errs.n ? ui_tm(errs.e[0].msg) : _("failed"));
    }
}

static void save_timer_cb(lv_timer_t *t)
{
    (void)t;
    L.save_timer = NULL;                /* deleted after this (one run) */
    live_save();
}

/* The grid shown is the one to keep: saved SAVE_DELAY after the last
 * change, so a run of page flips is one write to the flash. */
static void live_remember(void)
{
    if (ui_model()->fixed_tiles || (L.layout == L.want_layout && L.page == L.want_page)) return;
    L.want_layout = L.layout;
    L.want_page = L.page;
    if (L.save_timer) {
        lv_timer_reset(L.save_timer);
        return;
    }
    L.save_timer = lv_timer_create(save_timer_cb, SAVE_DELAY, NULL);
    lv_timer_set_repeat_count(L.save_timer, 1);
}

void ui_live_flush(void)
{
    if (L.save_timer) live_save();
}

static void show_layout(int layout, int page);

/* ---- the AI events beside the tiles (ui_feed.c) ---------------------------------------- */

static void feed_off_cb(void);
static void feed_kinds_cb(const char *show);

/* The bar there or not, and what is left of the screen the tiles': the
 * clock, the bell, the arrows and the navigation bar keep to that too (the
 * screen's padding). Where the platform places the tiles itself, the bar
 * lies over them. */
static void feed_room(int on)
{
    if (on && ui_allowed(UI_PERM_PLAYBACK)) ui_feed_open(L.scr, L.sw, L.sh, L.feed_kinds, feed_off_cb, feed_kinds_cb);
    else ui_feed_close();
    int w = ui_feed_is_open() ? ui_feed_width(L.sw) : 0;
    L.gw = ui_model()->fixed_tiles ? L.sw : L.sw - w;
    lv_obj_set_style_pad_right(L.scr, w, 0);
    lv_obj_set_width(L.grid, L.gw);
    lv_obj_update_layout(L.scr);
}

/* The same view in the room there is now. */
static void feed_relayout(void)
{
    int fs = L.fs;                              /* one camera by a double click stays so */
    show_layout(L.layout, L.page);
    L.fs = fs;
}

static void feed_show(int on)
{
    if (on == L.feed) return;
    if (ui_ptz_is_open()) ui_ptz_close();       /* the picture it was over changes */
    L.feed = on;
    feed_room(on);
    feed_relayout();
}

/* What was recorded is for who may play it: with a login required the bar
 * goes at the log-out and is back with a user who may. The choice stays. */
static void feed_perm(void)
{
    if (!L.feed || ui_ptz_is_open() || lv_screen_active() != L.scr || !ui_feed_offered()) return;
    if (ui_feed_is_open() == !!ui_allowed(UI_PERM_PLAYBACK)) return;
    feed_room(1);
    feed_relayout();
}

/* The user's choice, kept at once. */
static void feed_now(void *on)
{
    feed_show(on != NULL);
    live_save();
}

static void feed_off_cb(void) { feed_now(NULL); }

/* Others chosen in the bar's list. */
static void feed_kinds_cb(const char *show)
{
    snprintf(L.feed_kinds, sizeof L.feed_kinds, "%s", show);
    live_save();
}

/* The views as they are now. What is shown, or gone back to, follows its
 * view by name; one that is gone gives way to what live.* says. 1 when the
 * tiles were laid out anew for it. */
static int views_changed(void)
{
    ui_view_t *v = L.views ? calloc(UI_VIEWS_MAX, sizeof *v) : NULL;
    if (!v) return 0;
    int n = views_read(v);
    if (n == L.n_views && !memcmp(v, L.views, sizeof *v * UI_VIEWS_MAX)) {
        free(v);
        return 0;
    }
    ui_view_t *was = L.views;
    int shown = L.fs ? L.fs_layout : L.layout, touched = shown >= UI_LAYOUT_VIEW;
    L.views = v;
    L.n_views = n;
    int layout, page;
    int *at[] = { &L.layout, &L.want_layout, &L.cfg_layout, &L.fs_layout, &L.pop_layout, &L.pop_fs_layout };
    ui_layout_views(v, n);
    live_stored(&layout, &page);
    layout = layout ? layout_fit(layout) : default_layout();
    for (size_t i = 0; i < sizeof at / sizeof at[0]; ++i) {
        if (*at[i] < UI_LAYOUT_VIEW) continue;
        int now = view_named(was[*at[i] - UI_LAYOUT_VIEW].name);
        *at[i] = now ? now : layout;
        if (!now && layout < UI_LAYOUT_VIEW && at[i] == &L.layout) L.page = ui_layout_page_of(layout, L.sel_ch < 0 ? 0 : L.sel_ch);
    }
    free(was);
    if (!touched) return 0;
    if (L.fs) {
        L.fs_page = page_fit(L.fs_layout, L.fs_page);
        return 0;
    }
    if (ui_ptz_is_open()) ui_ptz_close();       /* the picture it was over goes */
    show_layout(L.layout, page_fit(L.layout, L.page));
    return 1;
}

/* live.* changed (the API; or our own save coming back): shown at once,
 * over a change of ours still waiting to be saved. */
static void live_cfg_cb(lv_observer_t *o, lv_subject_t *s)
{
    (void)o;
    (void)s;
    int layout, page;
    feed_show_stored(L.feed_kinds, sizeof L.feed_kinds);
    feed_show(feed_stored());
    ui_feed_config(L.feed_kinds);
    if (views_changed()) return;
    live_stored(&layout, &page);
    if (!layout || (layout == L.cfg_layout && page == L.cfg_page)) return;
    if (ui_ptz_is_open()) ui_ptz_close();       /* the picture it was over goes */
    L.cfg_layout = layout;
    L.cfg_page = page;
    if (L.save_timer) lv_timer_delete(L.save_timer);
    L.save_timer = NULL;
    layout = layout_fit(layout);
    page = page_fit(layout, page);
    L.want_layout = layout;
    L.want_page = page;
    int shown = L.fs ? L.fs_layout : L.layout, shown_page = L.fs ? L.fs_page : L.page;
    if (layout != shown || page != shown_page) show_layout(layout, page);
}

/* A layout or page the user chose: shown and kept. */
static void set_layout(int layout, int page)
{
    show_layout(layout, page);
    live_remember();
}

/* ---- clock and totals ------------------------------------------------------------------- */

static void summary_cb(lv_observer_t *o, lv_subject_t *s)
{
    (void)s;
    lv_obj_t *label = lv_observer_get_target_obj(o);
    int n = n_channels(), cams = 0, live = 0, rec = 0;
    for (int i = 0; i < n; ++i) {
        const ui_chan_t *st = ui_channel(i);
        cams += st->configured;
        live += st->configured && st->live;
        rec += st->recording;
    }
    lv_label_set_text_fmt(label, _("LIVE %d/%d   REC %d/%d"), live, cams, rec, cams);
}

/* The clock over the video, as display.clock_* say: outlined or plain
 * hard-edged text, or soft text on an opaque chip (never translucent: a
 * blend with the key colour shows as a pink fringe). Over the grid,
 * under the page arrows and the navigation bar. */
static void make_clock(void)
{
    if (L.clock) lv_obj_delete(L.clock);
    L.clock = NULL;
    if (L.osd.clock == UI_POS_OFF) return;
    L.clock = ui_osd_text(L.scr, osd_font(L.osd.clock_size), VG_COLOR_TEXT, L.osd.clock_bg);
    if (L.osd.clock_bg == UI_OSD_BOX) lv_obj_set_style_pad_hor(L.clock, VG_SPACE_MD, 0);
    ui_tnum(L.clock);
    lv_label_bind_text(L.clock, &ui_subj_clock, NULL);
    osd_place(L.clock, L.osd.clock, 0);
    lv_obj_move_to_index(L.clock, 1);
    lv_obj_update_layout(L.clock);
}

static void corner_place(void);

/* display.* changed: the clock and the tiles again, the video where it is. */
static void osd_cb(lv_observer_t *o, lv_subject_t *s)
{
    (void)o;
    (void)s;
    ui_osd_t n;
    ui_osd_get(&n);
    if (!memcmp(&n, &L.osd, sizeof n)) return;
    L.osd = n;
    quick_stop();                               /* before its tile goes */
    make_clock();
    corner_place();
    ui_rect_t tiles[UI_MAX_CHANNELS];
    cells_build(tiles);
}

/* ---- navigation bar ------------------------------------------------------------------------ */


/* ---- snapshots ----------------------------------------------------------------------------- */

/* The requests under way: their result shows on the snapshot button
 * (g_snap_fb). */
#define SNAP_PENDING 4
#define SNAP_POLL    200            /* ms */
#define SNAP_GIVE_UP 30000          /* ms: the worker answers long before */
#define SNAP_FB_POLL 50             /* ms: the button's blink */
static struct {
    int      id, ch;
    uint32_t since;
} g_snap[SNAP_PENDING];
static lv_timer_t *g_snap_timer;

static void snap_fb_cb(lv_timer_t *t)
{
    (void)t;
    int going = 0;
    for (int ch = 0; ch < UI_MAX_CHANNELS; ++ch) {
        int fb = g_snap_fb[ch].state;
        if (fb != SNAP_FB_SAVED && fb != SNAP_FB_FAILED) continue;
        if (lv_tick_elaps(g_snap_fb[ch].t0) >= (fb == SNAP_FB_SAVED ? SNAP_LIT_MS : 3 * SNAP_BLINK_MS)) {
            g_snap_fb[ch].state = SNAP_FB_NONE;
            toolbar_refresh(ch);                /* plain again; gone unless the pointer is on it */
            continue;
        }
        going = 1;
        cell_t *c = cell_of(ch);
        if (c && c->bar) snap_look(c);
    }
    if (!going) {
        lv_timer_delete(g_snap_fb_timer);
        g_snap_fb_timer = NULL;
    }
}

static void snap_fb_set(int ch, int state)
{
    if (ch < 0 || ch >= UI_MAX_CHANNELS) return;
    g_snap_fb[ch].state = state;
    g_snap_fb[ch].t0 = lv_tick_get();
    if (!L.scr) return;                         /* the live view being built again */
    toolbar_refresh(ch);
    if (state != SNAP_FB_TAKING && state != SNAP_FB_NONE && !g_snap_fb_timer)
        g_snap_fb_timer = lv_timer_create(snap_fb_cb, SNAP_FB_POLL, NULL);
}

static void snap_poll_cb(lv_timer_t *t)
{
    int left = 0;
    for (int i = 0; i < SNAP_PENDING; ++i) {
        if (!g_snap[i].id) continue;
        char msg[200];
        int rc = ui_model()->snapshot_result(g_snap[i].id, msg, sizeof msg);
        if (rc == 0 && lv_tick_elaps(g_snap[i].since) < SNAP_GIVE_UP) {
            ++left;
            continue;
        }
        /* The worker logs why it kept none (snapshot.c); one that never
         * answered is logged here, as vg_log would. */
        if (rc == 0) fprintf(stderr, "vigil: CAM%d: no snapshot: no answer in %d s\n", g_snap[i].ch + 1,
                             SNAP_GIVE_UP / 1000);
        snap_fb_set(g_snap[i].ch, rc > 0 ? SNAP_FB_SAVED : SNAP_FB_FAILED);
        g_snap[i].id = 0;
    }
    if (!left) {
        lv_timer_delete(t);
        g_snap_timer = NULL;
    }
}

static void snapshot_now(void *arg)
{
    int ch = (int)(intptr_t)arg;
    if (ch < 0 || ch >= n_channels() || !ui_channel(ch)->configured) {
        /* An empty slot's tile shows it as a failure; with no tile at
         * all there is nothing to show it on but words. */
        if (cell_of(ch)) snap_fb_set(ch, SNAP_FB_FAILED);
        else ui_toast(UI_TOAST_WARN, _("No camera to take a snapshot of"));
        return;
    }
    int slot = -1;
    for (int i = 0; i < SNAP_PENDING && slot < 0; ++i)
        if (!g_snap[i].id) slot = i;
    int id = slot >= 0 ? ui_model()->snapshot(ch) : -1;
    if (id < 0) {
        fprintf(stderr, "vigil: CAM%d: no snapshot: snapshots are busy\n", ch + 1);
        snap_fb_set(ch, SNAP_FB_FAILED);
        return;
    }
    g_snap[slot].id = id;
    g_snap[slot].ch = ch;
    g_snap[slot].since = lv_tick_get();
    snap_fb_set(ch, SNAP_FB_TAKING);
    if (!g_snap_timer) g_snap_timer = lv_timer_create(snap_poll_cb, SNAP_POLL, NULL);
}

/* The channel a snapshot is of: the one full screen, else the selected tile. */
static int snapshot_channel(int ch)
{
    if (ch >= 0) return ch;
    if (L.n_cells == 1) return L.cells[0].ch;
    return L.sel_ch;
}


static void nav_show(int show)
{
    if (show == L.nav_shown) return;
    L.nav_shown = show;
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, L.nav);
    lv_anim_set_exec_cb(&a, (lv_anim_exec_xcb_t)lv_obj_set_y);
    lv_anim_set_duration(&a, VG_DURATION_FAST);
    lv_anim_set_values(&a, lv_obj_get_y(L.nav), show ? L.sh - VG_SIZE_NAVBAR : L.sh);
    lv_anim_start(&a);
    if (show) L.nav_seen_ms = lv_tick_get();
}

static void do_action(int act, int ch)
{
    int pages = ui_layout_pages(L.layout, n_channels());
    switch (act) {
    case ACT_MENU:
        ui_menu_open();
        break;
    case ACT_CHANNELS:
        ui_with_perm(UI_PERM_CAMERAS, channels_now, NULL);
        break;
    case ACT_RECORD:
        ui_with_perm(UI_PERM_STORAGE, record_now, NULL);
        break;
    case ACT_DISPLAY:
        ui_with_perm(UI_PERM_SYSTEM, display_now, NULL);
        break;
    case ACT_EXIT:
        ui_exit_open();
        break;
    case ACT_SNAPSHOT:
        if (ui_model()->snapshot) ui_with_perm(UI_PERM_LIVE, snapshot_now, (void *)(intptr_t)snapshot_channel(ch));
        break;
    case ACT_PTZ:
        ui_live_ptz(ch);
        break;
    case ACT_UTC:
        ui_live_utc(ch);
        break;
    case ACT_COLOR:
        ui_live_color(ch);
        break;
    case ACT_FEED:
        if (L.feed && ui_allowed(UI_PERM_PLAYBACK)) feed_now(NULL);
        else ui_with_perm(UI_PERM_PLAYBACK, feed_now, &L);
        break;
    case ACT_PLAYBACK:
        /* The camera under the pointer, from five minutes ago. */
        quick_stop();
        ui_play_open(ch >= 0 && ch < n_channels() && ui_channel(ch)->configured ? ch : -1, 0);
        break;
    case ACT_PREV:
    case ACT_NEXT:
        if (pages > 1) set_layout(L.layout, L.page + (act == ACT_NEXT ? 1 : -1));
        break;
    case ACT_PIN:
        lv_subject_set_int(&ui_subj_nav_pinned, !lv_subject_get_int(&ui_subj_nav_pinned));
        break;
    case ACT_FULL:
        toggle_full_screen(ch);
        break;
    case ACT_QUICK:
        L.quick_kbd = 1;                        /* its seekbar gets the focus */
        quick_toggle(snapshot_channel(ch));
        break;
    case ACT_AUDIO:
        audio_toggle(ch);
        break;
    default:
        if (act >= ACT_LAYOUT) {
            int layout = act - ACT_LAYOUT;
            /* keep the first channel of the page in view */
            int first = 0;
            for (int i = L.n_cells; i-- > 0;)
                if (L.cells[i].ch >= 0) first = L.cells[i].ch;
            set_layout(layout, ui_layout_page_of(layout, first));
        }
    }
}

static void action_cb(lv_event_t *e)
{
    int act = (int)(intptr_t)lv_event_get_user_data(e);
    int ch = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e)) - 1;
    ui_popup_close();
    do_action(act, ch);
}

static void pinned_cb(lv_observer_t *o, lv_subject_t *s)
{
    (void)o;
    int pinned = lv_subject_get_int(s);
    if (pinned) {
        lv_obj_add_state(L.nav_pin, LV_STATE_CHECKED);
        nav_show(1);
    } else {
        lv_obj_remove_state(L.nav_pin, LV_STATE_CHECKED);
        L.nav_seen_ms = lv_tick_get();
    }
}

/* The page arrows: one comes up while the pointer is near its edge
 * around the middle of the screen and moving, when there is more than
 * one page. */
static void arrows_poll(void)
{
    lv_point_t p;
    int has = ui_pointer(&p), side = -1;
    if (has && (p.x != L.arrow_pt.x || p.y != L.arrow_pt.y)) {
        L.arrow_pt = p;
        L.arrow_moved_ms = lv_tick_get();
    }
    if (has && lv_screen_active() == L.scr && !ui_popup_is_open() && !ui_ptz_is_open() &&
        ui_layout_pages(L.layout, n_channels()) > 1 && !ui_model()->fixed_tiles &&
        lv_tick_elaps(L.arrow_moved_ms) < ARROW_IDLE && p.y >= L.sh / 3 && p.y < L.sh * 2 / 3)
        side = p.x < ARROW_EDGE ? 0 : p.x >= L.gw - ARROW_EDGE && p.x < L.gw ? 1 : -1;
    for (int i = 0; i < 2; ++i) show(L.arrow[i], i == side);
}

static void nav_poll_cb(lv_timer_t *t)
{
    (void)t;
    lv_point_t p;
    arrows_poll();
    hover_poll();
    for (int i = 0; i < n_channels(); ++i) fmt_watch(i);
    for (int i = 0; i < L.n_cells; ++i) fmt_update(&L.cells[i]);
    if (lv_screen_active() != L.scr) return;
    /* The signal kinds the chips found come and go without the channel's
     * state moving: their plates once a second. */
    static unsigned sig_tick;
    if (++sig_tick % (1000 / NAV_POLL) == 0)
        for (int i = 0; i < L.n_cells; ++i)
            if (L.cells[i].sig) sig_update(&L.cells[i]);
    if (ui_ptz_is_open()) {                     /* the PTZ panel has the screen */
        if (L.nav_shown) nav_show(0);
        return;
    }
    if (lv_subject_get_int(&ui_subj_nav_pinned)) {
        nav_show(1);
        return;
    }
    if (!ui_pointer(&p)) p.y = 0;                /* no mouse: up only while it has the focus */
    if (lv_obj_has_state(L.nav, LV_STATE_FOCUSED)) {
        nav_show(1);
        L.nav_seen_ms = lv_tick_get();
    } else if (p.y >= L.sh - NAV_EDGE) {
        nav_show(1);
        L.nav_seen_ms = lv_tick_get();
    } else if (L.nav_shown && (p.y >= L.sh - VG_SIZE_NAVBAR || ui_popup_is_open())) {
        L.nav_seen_ms = lv_tick_get();
    } else if (L.nav_shown && lv_tick_elaps(L.nav_seen_ms) >= VG_DURATION_NAVBAR_HIDE) {
        nav_show(0);
    }
}

/* Tab to the bar: up at once (and kept up by nav_poll_cb while focused). */
static void nav_focused_cb(lv_event_t *e)
{
    (void)e;
    nav_show(1);
}

static void arrow_cb(lv_event_t *e)
{
    int next = (int)(intptr_t)lv_event_get_user_data(e);
    L.arrow_moved_ms = lv_tick_get();               /* stays up for the next click */
    do_action(next ? ACT_NEXT : ACT_PREV, -1);
}

/* Round, opaque (a colour key shows any blend over video as a fringe). */
static void make_arrows(void)
{
    for (int i = 0; i < 2; ++i) {
        lv_obj_t *b = ui_disc_button(L.scr, VG_SIZE_PAGE_ARROW);
        lv_obj_align(b, i ? LV_ALIGN_RIGHT_MID : LV_ALIGN_LEFT_MID, i ? -VG_SPACE_LG : VG_SPACE_LG, 0);
        lv_obj_t *l = ui_label(b, i ? LV_SYMBOL_RIGHT : LV_SYMBOL_LEFT, VG_FONT_LG_LV, UI_C(TEXT));
        lv_obj_center(l);
        lv_obj_add_event_cb(b, arrow_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_add_flag(b, LV_OBJ_FLAG_HIDDEN);
        L.arrow[i] = b;
    }
}

static lv_obj_t *nav_btn(const char *sym, const char *text, int act)
{
    lv_obj_t *b = ui_btn(L.nav, sym, text);
    lv_obj_add_event_cb(b, action_cb, LV_EVENT_CLICKED, (void *)(intptr_t)act);
    return b;
}

static void nav_sep(void)
{
    lv_obj_t *s = lv_obj_create(L.nav);
    ui_plain(s);
    ui_inert(s);
    lv_obj_set_size(s, 1, VG_SIZE_BUTTON - VG_SPACE_SM);
    lv_obj_set_style_bg_color(s, UI_C(LINE), 0);
    lv_obj_set_style_bg_opa(s, LV_OPA_COVER, 0);
}

static void make_nav(void)
{
    L.nav = lv_obj_create(L.scr);
    ui_plain(L.nav);
    lv_obj_set_size(L.nav, LV_PCT(100), VG_SIZE_NAVBAR);
    lv_obj_set_pos(L.nav, 0, L.sh);                 /* below the screen: hidden */
    lv_obj_set_style_bg_color(L.nav, UI_C(PANEL), 0);
    lv_obj_set_style_bg_opa(L.nav, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(L.nav, UI_C(ACCENT), 0);
    lv_obj_set_style_border_side(L.nav, LV_BORDER_SIDE_TOP, 0);
    lv_obj_set_style_border_width(L.nav, 2, 0);
    lv_obj_set_style_pad_hor(L.nav, VG_SPACE_LG, 0);
    lv_obj_set_style_pad_column(L.nav, VG_SPACE_SM, 0);
    lv_obj_set_layout(L.nav, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(L.nav, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(L.nav, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *menu = nav_btn(LV_SYMBOL_LIST, _("Main menu"), ACT_MENU);
    ui_btn_accent(menu);
    nav_sep();
    int any = 0;
    for (int i = 0; i < ui_n_layouts && i < N_LAYOUTS; ++i) {
        if (!layout_offered(ui_layouts[i]) || ui_model()->fixed_tiles) continue;
        L.layout_btn[i] = nav_btn(NULL, ui_layout_label(ui_layouts[i]), ACT_LAYOUT + ui_layouts[i]);
        any = 1;
    }
    if (any) nav_sep();
    L.nav_prev = nav_btn(LV_SYMBOL_LEFT, NULL, ACT_PREV);
    L.nav_page = ui_label(L.nav, "", VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_style_min_width(L.nav_page, UI_PX(64), 0);
    lv_obj_set_style_text_align(L.nav_page, LV_TEXT_ALIGN_CENTER, 0);
    L.nav_next = nav_btn(LV_SYMBOL_RIGHT, NULL, ACT_NEXT);
    if (ui_model()->fixed_tiles) {
        lv_obj_add_flag(L.nav_prev, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(L.nav_page, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(L.nav_next, LV_OBJ_FLAG_HIDDEN);
    }

    lv_obj_t *spring = lv_obj_create(L.nav);
    ui_plain(spring);
    ui_inert(spring);
    lv_obj_set_height(spring, 1);
    lv_obj_set_flex_grow(spring, 1);
    L.nav_pin = nav_btn(LV_SYMBOL_DOWNLOAD, _("Pin"), ACT_PIN);
    lv_obj_set_style_margin_right(ui_bell(L.nav, 0), UI_PX(6), 0);       /* the red circle's room */
    L.summary = ui_label(L.nav, "", VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_set_style_pad_left(L.summary, VG_SPACE_LG, 0);
    for (int i = 0; i < n_channels(); ++i)
        lv_subject_add_observer_obj(ui_subject_channel(i), summary_cb, L.summary, NULL);
    lv_obj_t *clk = ui_label(L.nav, "", VG_FONT_MD_LV, UI_C(TEXT));
    ui_tnum(clk);
    lv_label_bind_text(clk, &ui_subj_clock, NULL);
    lv_obj_set_style_pad_left(clk, VG_SPACE_LG, 0);

    lv_subject_add_observer_obj(&ui_subj_nav_pinned, pinned_cb, L.nav, NULL);
    L.nav_timer = lv_timer_create(nav_poll_cb, NAV_POLL, NULL);
    ui_gridnav(L.nav, LV_GRIDNAV_CTRL_ROLLOVER);
    lv_obj_add_event_cb(L.nav, nav_focused_cb, LV_EVENT_FOCUSED, NULL);
    lv_group_add_obj(L.group, L.nav);
}

/* ---- context menu --------------------------------------------------------------------------- */

static lv_obj_t *menu_item(lv_obj_t *panel, const char *sym, const char *text, int act, int ch)
{
    lv_obj_t *b = ui_btn(panel, sym, text);
    lv_obj_set_width(b, LV_PCT(100));
    lv_obj_set_flex_align(b, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_border_width(b, 0, 0);
    lv_obj_set_style_bg_color(b, UI_C(PANEL), 0);
    lv_obj_set_user_data(b, (void *)(intptr_t)(ch + 1));
    if (act) lv_obj_add_event_cb(b, action_cb, LV_EVENT_CLICKED, (void *)(intptr_t)act);
    return b;
}

static void menu_sep(lv_obj_t *panel)
{
    lv_obj_t *s = lv_obj_create(panel);
    ui_plain(s);
    ui_inert(s);
    lv_obj_set_size(s, LV_PCT(100), 1);
    lv_obj_set_style_bg_color(s, UI_C(LINE), 0);
    lv_obj_set_style_bg_opa(s, LV_OPA_COVER, 0);
}

/* Not there yet (playback, PTZ): in the menu, muted, so it already has
 * the product's shape; choosing one says so (ui_not_yet), as the main
 * menu's cards of such features do. */
static void later_cb(lv_event_t *e)
{
    ui_not_yet(lv_event_get_user_data(e));
}

static void menu_item_later(lv_obj_t *panel, const char *sym, const char *text)
{
    lv_obj_t *b = menu_item(panel, sym, text, 0, -1);
    lv_obj_set_style_text_color(b, UI_C(TEXT2), 0);
    lv_obj_add_event_cb(b, later_cb, LV_EVENT_CLICKED, (void *)text);
}

static void split_pick_cb(lv_event_t *e)
{
    int layout = (int)(intptr_t)lv_event_get_user_data(e);
    ui_popup_close();
    /* keep the selected camera in view */
    set_layout(layout, ui_layout_page_of(layout, L.sel_ch < 0 ? 0 : L.sel_ch));
}

static void view_new_now(void *u)
{
    (void)u;
    ui_views_new();
}

static void view_new_cb(lv_event_t *e)
{
    (void)e;
    ui_popup_close();
    ui_with_perm(UI_PERM_SYSTEM, view_new_now, NULL);
}

static void split_open(lv_obj_t *item)
{
    lv_obj_t *sub = ui_popup_sub(item, 220), *cur = NULL;
    for (int i = 0; i < ui_n_layouts; ++i) {
        int n = ui_layouts[i];
        if (!layout_offered(n)) continue;
        char text[64];
        snprintf(text, sizeof text, ui_tn(n, "%d window  (%s)", "%d windows  (%s)"), n, ui_layout_grid(n));
        lv_obj_t *b = menu_item(sub, n == L.layout ? LV_SYMBOL_OK : NULL, text, 0, -1);
        lv_obj_add_event_cb(b, split_pick_cb, LV_EVENT_CLICKED, (void *)(intptr_t)n);
        if (n == L.layout) {
            lv_obj_set_style_text_color(b, UI_C(ACCENT), 0);
            cur = b;
        } else {
            lv_obj_set_style_pad_left(b, VG_SPACE_MD + UI_PX(22), 0);  /* aligned with the checked one */
        }
    }
    /* the user's own, by name, and where another is made */
    if (L.n_views) menu_sep(sub);
    for (int i = 0; i < L.n_views; ++i) {
        int n = UI_LAYOUT_VIEW + i;
        lv_obj_t *b = menu_item(sub, n == L.layout ? LV_SYMBOL_OK : NULL, L.views[i].name, 0, -1);
        lv_obj_set_flex_grow(ui_btn_label(b), 1);
        lv_label_set_long_mode(ui_btn_label(b), LV_LABEL_LONG_DOT);
        lv_obj_add_event_cb(b, split_pick_cb, LV_EVENT_CLICKED, (void *)(intptr_t)n);
        if (n == L.layout) {
            lv_obj_set_style_text_color(b, UI_C(ACCENT), 0);
            cur = b;
        } else {
            lv_obj_set_style_pad_left(b, VG_SPACE_MD + UI_PX(22), 0);
        }
    }
    if (ui_model()->views_save) {
        menu_sep(sub);
        lv_obj_add_event_cb(menu_item(sub, LV_SYMBOL_PLUS, _("New view..."), 0, -1), view_new_cb, LV_EVENT_CLICKED, NULL);
    }
    ui_popup_sub_place(cur);
}

/* The channel whose tile is at `at` (the keyboard's when NULL or none). */
static int channel_at(const lv_point_t *at)
{
    for (int i = 0; at && i < L.n_cells; ++i) {
        lv_area_t a;
        lv_obj_get_coords(L.cells[i].obj, &a);
        if (at->x >= a.x1 && at->x <= a.x2 && at->y >= a.y1 && at->y <= a.y2) return L.cells[i].ch;
    }
    return L.sel_ch;
}

/* The camera has said it has no PTZ. Asking also starts finding out: the
 * first menu over a camera still offers it. */
static int has_no_ptz(int ch)
{
    static ui_ptz_t p;                          /* the UI's thread only */
    if (ch < 0 || ch >= n_channels() || !ui_channel(ch)->configured || ui_chan_lacks(ch, UI_CAP_PTZ, NULL, 0)) return 0;
    return ui_model()->ptz_info(ch, &p) == 0 && p.state == UI_PTZ_NONE;
}

/* Main menu, Channels, Playback, Record, PTZ, AI Events, Display, Split, Exit: nothing
 * else (full screen is a double click or Enter, pages the edge arrows or
 * PgUp/PgDn, pinning the bar its own button; a camera's snapshot, quick
 * playback, talk and sound its tile's toolbar). Playback and PTZ are for
 * the camera whose tile the menu was opened on. */
void ui_live_context_menu(const lv_point_t *at)
{
    L.menu_ch = channel_at(at);
    lv_obj_t *panel = ui_popup_open(at, 260);
    menu_item(panel, LV_SYMBOL_LIST, _("Main menu"), ACT_MENU, -1);
    if (section_of("cameras") >= 0) menu_item(panel, LV_SYMBOL_VIDEO, _("Channels"), ACT_CHANNELS, -1);
    if (ui_play_source()) menu_item(panel, LV_SYMBOL_PLAY, _("Playback"), ACT_PLAYBACK, L.menu_ch);
    else menu_item_later(panel, LV_SYMBOL_PLAY, _("Playback"));
    if (section_of("record") >= 0) menu_item(panel, LV_SYMBOL_SAVE, _("Record"), ACT_RECORD, -1);
    if (ui_model()->ptz_info && has_no_ptz(L.menu_ch)) (void)0;
    else if (ui_model()->ptz_info) menu_item(panel, LV_SYMBOL_GPS, "PTZ", ACT_PTZ, L.menu_ch);
    else menu_item_later(panel, LV_SYMBOL_GPS, "PTZ");
    /* An analog camera whose decoder chip can: its own menu and lens up
     * the coax, its picture in the chip. Not there for other channels. */
    if (ui_model()->coax_cmds && L.menu_ch >= 0 && !ui_chan_lacks(L.menu_ch, UI_CAP_COAX, NULL, 0))
        menu_item(panel, LV_SYMBOL_KEYBOARD, _("UTC Control"), ACT_UTC, L.menu_ch);
    if (ui_model()->pic_get && L.menu_ch >= 0 && !ui_chan_lacks(L.menu_ch, UI_CAP_PICTURE, NULL, 0))
        menu_item(panel, LV_SYMBOL_IMAGE, _("Color"), ACT_COLOR, L.menu_ch);
    if (ui_feed_offered()) {
        lv_obj_t *b = menu_item(panel, ui_feed_is_open() ? LV_SYMBOL_OK : LV_SYMBOL_EYE_OPEN, _("AI Events"), ACT_FEED, -1);
        if (ui_feed_is_open()) lv_obj_set_style_text_color(b, UI_C(ACCENT), 0);
    }
    menu_item(panel, LV_SYMBOL_SETTINGS, _("Display"), ACT_DISPLAY, -1);
    if (!ui_model()->fixed_tiles) {
        lv_obj_t *split = menu_item(panel, LV_SYMBOL_BARS, _("Split"), 0, -1);
        lv_obj_set_flex_grow(ui_btn_label(split), 1);
        ui_label(split, LV_SYMBOL_RIGHT, VG_FONT_SM_LV, UI_C(TEXT2));
        ui_popup_sub_item(split, split_open);
    }
    menu_item(panel, LV_SYMBOL_POWER, TR(S_EXIT), ACT_EXIT, -1);
    /* Left and Right go to the item (Right opens Split). */
    ui_popup_focus(panel, NULL, LV_GRIDNAV_CTRL_ROLLOVER | LV_GRIDNAV_CTRL_VERTICAL_MOVE_ONLY);
    ui_popup_place(at);
}

/* ---- quick playback in a tile ------------------------------------------------------------- */

/* The model's clock, as PLAYBACK's (whole seconds). */
static long long now_ms(void) { return (long long)ui_model()->now() * 1000; }

/* The seekbar's range: the last QUICK_BACK_MS up to now, following now
 * as the recording goes on, so that its right end is always live; back
 * to where it plays when that is earlier (paused a while, 30 s back past
 * its start), so the playhead is always on it. */
static void quick_range(long long *r0, long long *r1)
{
    *r1 = now_ms();
    *r0 = *r1 - QUICK_BACK_MS;
    if (L.q_st.pos_ms > 0 && L.q_st.pos_ms < *r0) *r0 = L.q_st.pos_ms;
}

static int quick_seek_focused(void)
{
    cell_t *c = cell_of(L.quick_ch);
    return c && c->q_seek && lv_group_get_focused(L.group) == c->q_seek;
}

static void quick_ui_off(void)
{
    cell_t *c = cell_of(L.quick_ch);
    if (c && c->qbar) {
        /* The keyboard back on the tiles first: taken out of the group
         * while it has the focus, the seekbar would hand it on to the
         * navigation bar, which would come up. */
        if (quick_seek_focused()) lv_group_focus_obj(L.grid);
        lv_group_remove_obj(c->q_seek);
        show(c->qbar, 0);
    }
    if (L.quick_timer) lv_timer_delete(L.quick_timer);
    L.quick_timer = NULL;
    free(L.q_day);
    L.q_day = NULL;
    L.q_have_day = L.q_wait = L.q_drag = 0;
    int ch = L.quick_ch;
    L.quick_ch = -1;
    L.audio_sent = -2;                          /* the live sound asked for again */
    audio_apply();
    toolbar_refresh(ch);
}

/* Back to live: the player stopped (unless something else has it now:
 * the page, another start), the tile's live picture back. */
static void quick_stop(void)
{
    if (L.quick_ch < 0) return;
    const ui_play_src_t *src = ui_play_source();
    if (src && src->in_tile && src->in_tile() == L.quick_ch) {
        src->stop();
        ui_live_tiles_again();
    }
    quick_ui_off();
}

static void quick_close_async(void *u)
{
    (void)u;
    quick_stop();
}

/* The recordings and events of the seekbar's range (and a minute before
 * it, so a paused playhead creeping back does not ask at every look),
 * asked for again every QUICK_DAY_MS: the recording goes on. */
static void quick_day_ask(const ui_play_src_t *src)
{
    if (!src->day_query || !src->day_result || !L.q_day) return;
    long long r0, r1;
    quick_range(&r0, &r1);
    int ch = L.quick_ch;
    L.q_from = r0 - 60000;
    L.q_id = src->day_query(&ch, 1, L.q_from, r1 + 1000);
    L.q_wait = 1;
    L.q_due = lv_tick_get() + QUICK_DAY_MS;
}

static void quick_day_poll(const ui_play_src_t *src)
{
    if (L.q_wait) {
        int rc = src->day_result(L.q_id, L.q_day);
        if (rc > 0) L.q_have_day = 1;
        if (rc != 0) L.q_wait = 0;
        return;
    }
    long long r0, r1;
    quick_range(&r0, &r1);
    if ((int32_t)(lv_tick_get() - L.q_due) >= 0 || r0 < L.q_from) quick_day_ask(src);
}

/* Where on the seekbar: its track inside the focus ring's room. */
static void quick_track(const cell_t *c, int *x0, int *x1, lv_area_t *a)
{
    lv_obj_get_coords(c->q_seek, a);
    *x0 = a->x1 + VG_SIZE_FOCUS_RING + 1;
    *x1 = a->x2 - VG_SIZE_FOCUS_RING - 1;
}

static int quick_x(int x0, int x1, long long r0, long long r1, long long t)
{
    if (t < r0) t = r0;
    if (t > r1) t = r1;
    return x0 + (int)((t - r0) * (x1 - x0) / (r1 > r0 ? r1 - r0 : 1));
}

static long long quick_t_at(const cell_t *c, int x)
{
    int x0, x1;
    lv_area_t a;
    quick_track(c, &x0, &x1, &a);
    long long r0, r1;
    quick_range(&r0, &r1);
    if (x < x0) x = x0;
    if (x > x1) x = x1;
    return r0 + (long long)(x - x0) * (r1 - r0) / (x1 > x0 ? x1 - x0 : 1);
}

static void fill(lv_layer_t *layer, int x1, int y1, int x2, int y2, lv_color_t col)
{
    if (x2 < x1 || y2 < y1) return;
    lv_draw_rect_dsc_t d;
    lv_draw_rect_dsc_init(&d);
    d.bg_color = col;
    d.bg_opa = LV_OPA_COVER;
    lv_area_t a = { x1, y1, x2, y2 };
    lv_draw_rect(layer, &d, &a);
}

/* The seekbar: the range's track as PLAYBACK's (the recording, its gaps,
 * the events), the playhead across it, and where a drag would go. */
static void q_seek_draw_cb(lv_event_t *e)
{
    cell_t *c = lv_event_get_user_data(e);
    lv_layer_t *layer = lv_event_get_layer(e);
    int x0, x1;
    lv_area_t a;
    quick_track(c, &x0, &x1, &a);
    int y0 = a.y1 + VG_SIZE_FOCUS_RING + 1, y1 = a.y2 - VG_SIZE_FOCUS_RING - 1;
    int ty0 = (a.y1 + a.y2 - QUICK_TRACK_H) / 2, ty1 = ty0 + QUICK_TRACK_H - 1;
    long long r0, r1;
    quick_range(&r0, &r1);
    fill(layer, x0, ty0, x1, ty1, UI_C(LINE));
    for (int k = 0; L.q_have_day && L.q_day && k < L.q_day->n_ch; ++k)
        if (L.q_day->ch[k] == c->ch)
            ui_play_track_draw(layer, x0, x1, ty0, ty1, r0, r1 - r0, L.q_day, k, L.quick_stream, UI_PLAY_K_ALL);
    if (L.q_st.pos_ms > 0) {
        int x = quick_x(x0, x1, r0, r1, L.q_st.pos_ms);
        fill(layer, x - 1, y0, x, y1, UI_C(PLAYHEAD));
    }
    if (L.q_drag) {
        int x = quick_x(x0, x1, r0, r1, L.q_drag_ms);
        fill(layer, x - 1, y0, x, y1, UI_C(ACCENT));
    }
}

/* The bar as the player is: the time played (where a drag would go,
 * while dragging), pause or play, the seekbar. */
static void quick_show(cell_t *c)
{
    if (!c || !c->qbar) return;
    const ui_play_status_t *st = &L.q_st;
    long long at = L.q_drag ? L.q_drag_ms : st->pos_ms;
    char hm[24] = "";
    if (at > 0) ui_time_clock(at / 1000, 1, hm, sizeof hm);
    int ts = st->n ? st->t[0].state : UI_PLAY_T_READING;
    if (L.q_drag) lv_label_set_text(c->q_time, hm);
    else if (ts == UI_PLAY_T_NONE) lv_label_set_text_fmt(c->q_time, _("%s%sno recording"), c->tiny ? "" : hm, c->tiny ? "" : " ");
    else if (ts == UI_PLAY_T_NODEC) lv_label_set_text(c->q_time, _("no decoder"));
    else if (ts == UI_PLAY_T_OFFLINE) lv_label_set_text(c->q_time, _("disk offline"));
    else lv_label_set_text(c->q_time, hm);
    lv_obj_set_style_text_color(c->q_time, L.q_drag ? UI_C(ACCENT) : UI_C(TEXT), 0);
    tb_icon(c->q_pause, st->paused ? &ui_icon_tb_play : &ui_icon_tb_pause, VG_COLOR_TEXT);
    lv_obj_invalidate(c->q_seek);
}

/* To `t`: at the range's right end (now), live again. */
static void quick_seek_to(long long t)
{
    const ui_play_src_t *src = ui_play_source();
    if (!src || L.quick_ch < 0) return;
    if (t >= now_ms() - QUICK_LIVE_MS) {
        lv_async_call(quick_close_async, NULL);         /* after the event of the bar's own button */
        return;
    }
    if (t < 0) t = 0;
    src->seek(t);
    L.q_st.pos_ms = t;
    L.q_st.at_end = 0;
    quick_show(cell_of(L.quick_ch));
}

static void quick_seek(int dir)
{
    const ui_play_src_t *src = ui_play_source();
    if (!src || L.quick_ch < 0) return;
    src->status(&L.q_st);
    quick_seek_to(L.q_st.pos_ms + dir * QUICK_STEP_MS);
}

static void quick_pause(void)
{
    const ui_play_src_t *src = ui_play_source();
    if (!src || L.quick_ch < 0) return;
    src->status(&L.q_st);
    src->pause(!L.q_st.paused);
    src->status(&L.q_st);
    quick_show(cell_of(L.quick_ch));
}

static void q_back_cb(lv_event_t *e)
{
    (void)e;
    quick_seek(-1);
}

static void q_fwd_cb(lv_event_t *e)
{
    (void)e;
    quick_seek(1);
}

static void q_pause_cb(lv_event_t *e)
{
    (void)e;
    quick_pause();
}

/* After the click: the bar it came from goes. */
static void q_close_cb(lv_event_t *e)
{
    (void)e;
    lv_async_call(quick_close_async, NULL);
}

/* A click or a drag on the seekbar: there, on release. */
static void q_seek_cb(lv_event_t *e)
{
    cell_t *c = lv_event_get_user_data(e);
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *in = lv_indev_active();
    if (!in || lv_indev_get_type(in) != LV_INDEV_TYPE_POINTER || c->ch != L.quick_ch) return;
    lv_point_t p;
    lv_indev_get_point(in, &p);
    if (code == LV_EVENT_PRESSED || code == LV_EVENT_PRESSING) {
        L.q_drag = 1;
        L.q_drag_ms = quick_t_at(c, p.x);
        quick_show(c);
    } else if (code == LV_EVENT_RELEASED && L.q_drag) {
        L.q_drag = 0;
        quick_seek_to(quick_t_at(c, p.x));
    } else if (code == LV_EVENT_PRESS_LOST) {
        L.q_drag = 0;
        quick_show(c);
    }
}

/* The seekbar's keys while it has the focus, as PLAYBACK's: Left and
 * Right 10 s (Shift: a minute), Space pause, Home the range's start, End
 * live. */
static int quick_key(uint32_t key, unsigned mods)
{
    if (!quick_seek_focused()) return 0;
    const ui_play_src_t *src = ui_play_source();
    long long r0, r1;
    switch (key) {
    case LV_KEY_LEFT:
    case LV_KEY_RIGHT:
        src->status(&L.q_st);
        quick_seek_to(L.q_st.pos_ms + (key == LV_KEY_LEFT ? -1 : 1) * (mods & UI_MOD_SHIFT ? 60000LL : 10000LL));
        return 1;
    case ' ':
        quick_pause();
        return 1;
    case LV_KEY_HOME:
        quick_range(&r0, &r1);
        quick_seek_to(r0);
        return 1;
    case LV_KEY_END:
        lv_async_call(quick_close_async, NULL);
        return 1;
    }
    return 0;
}

/* The bar over the tile, its width, at the icons' edge past their line
 * (cell_build's q_dy): 30 s back, pause, 30 s on, the seekbar, the time,
 * close; built once, shown again. */
static void quick_bar(cell_t *c)
{
    if (!c->qbar) {
        c->qbar = lv_obj_create(c->obj);
        ui_plain(c->qbar);
        lv_obj_add_style(c->qbar, &ui_st_chip, 0);
        lv_obj_set_style_pad_all(c->qbar, QBAR_PAD, 0);
        lv_obj_set_style_pad_column(c->qbar, VG_SPACE_XS, 0);
        lv_obj_set_size(c->qbar, c->w - 2 * VG_SPACE_SM, LV_SIZE_CONTENT);
        lv_obj_set_layout(c->qbar, LV_LAYOUT_FLEX);
        lv_obj_set_flex_flow(c->qbar, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(c->qbar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_remove_flag(c->qbar, LV_OBJ_FLAG_CLICKABLE);
        c->q_back = tb_btn(c->qbar, &ui_icon_tb_back30, q_back_cb, c);
        c->q_pause = tb_btn(c->qbar, &ui_icon_tb_pause, q_pause_cb, c);
        c->q_fwd = tb_btn(c->qbar, &ui_icon_tb_fwd30, q_fwd_cb, c);
        /* A small tile keeps pause, the seekbar, the time and close: the
         * seekbar goes 30 s either way too. */
        if (c->tiny) {
            show(c->q_back, 0);
            show(c->q_fwd, 0);
        }
        /* The keyboard's way in is Tab (quick_key); a click on it is a
         * seek, and leaves the focus where it was. */
        c->q_seek = lv_obj_create(c->qbar);
        ui_plain(c->q_seek);
        lv_obj_set_height(c->q_seek, TB_BTN);
        lv_obj_set_flex_grow(c->q_seek, 1);
        lv_obj_add_style(c->q_seek, &ui_st_focus_in, LV_STATE_FOCUSED);
        lv_obj_add_flag(c->q_seek, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(c->q_seek, LV_OBJ_FLAG_CLICK_FOCUSABLE);
        lv_obj_remove_flag(c->q_seek, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(c->q_seek, q_seek_cb, LV_EVENT_PRESSED, c);
        lv_obj_add_event_cb(c->q_seek, q_seek_cb, LV_EVENT_PRESSING, c);
        lv_obj_add_event_cb(c->q_seek, q_seek_cb, LV_EVENT_RELEASED, c);
        lv_obj_add_event_cb(c->q_seek, q_seek_cb, LV_EVENT_PRESS_LOST, c);
        lv_obj_add_event_cb(c->q_seek, q_seek_draw_cb, LV_EVENT_DRAW_MAIN, c);
        c->q_time = ui_label(c->qbar, "", VG_FONT_SM_LV, UI_C(TEXT));
        ui_tnum(c->q_time);
        tb_btn(c->qbar, &ui_icon_tb_close, q_close_cb, c);
        osd_place(c->qbar, pos_top(L.osd.icons) ? UI_POS_TL : UI_POS_BL, c->q_dy);
    }
    show(c->qbar, 1);
    lv_obj_move_foreground(c->qbar);
    /* Tab goes from the tiles to the seekbar, then the navigation bar. */
    lv_group_add_obj(L.group, c->q_seek);
    lv_group_swap_obj(c->q_seek, L.nav);
}

static void quick_timer_cb(lv_timer_t *t)
{
    (void)t;
    const ui_play_src_t *src = ui_play_source();
    cell_t *c = cell_of(L.quick_ch);
    if (!src || !c || !src->in_tile || src->in_tile() != L.quick_ch) {
        quick_ui_off();                         /* the page (or anything else) took the player */
        return;
    }
    if (lv_screen_active() != L.scr || ui_ptz_is_open()) {
        quick_stop();
        return;
    }
    src->status(&L.q_st);
    /* Caught up with now: live again. */
    if (L.q_st.at_end || (!L.q_st.paused && L.q_st.pos_ms > 0 && L.q_st.pos_ms >= now_ms() - QUICK_LIVE_MS)) {
        ui_toast(UI_TOAST_OK, _("CAM%d: live again"), L.quick_ch + 1);
        quick_stop();
        return;
    }
    quick_day_poll(src);
    quick_show(c);
}

/* Whether channel `ch` has video in `stream` on the day of `at_ms`. */
static int recorded_on(const ui_play_src_t *src, int ch, int stream, long long at_ms)
{
    if (!src->days) return stream == 0;
    time_t t = (time_t)(at_ms / 1000);
    struct tm tm;
    localtime_r(&t, &tm);
    uint32_t m = 0;
    if (src->days(1ull << ch, stream, tm.tm_year + 1900, tm.tm_mon + 1, &m) < 0) return 0;
    return (m >> (tm.tm_mday - 1)) & 1;
}

static void quick_now(void *arg)
{
    int ch = (int)(intptr_t)arg;
    int kbd = L.quick_kbd;
    L.quick_kbd = 0;
    const ui_play_src_t *src = ui_play_source();
    cell_t *c = cell_of(ch);
    if (!quick_offered() || !c || lv_screen_active() != L.scr) return;     /* the view changed under a login */
    char why[96] = "";
    if (src->available && !src->available(why, sizeof why)) {
        ui_toast(UI_TOAST_WARN, _("Quick playback: %s"), why[0] ? ui_tm(why) : _("no recordings"));
        return;
    }
    long long at = now_ms() - QUICK_BACK_MS;
    /* A grid's tile: the sub-stream where it was recorded, as the live
     * view shows it; full screen, or none recorded: the main. */
    int stream = L.layout > 1 && recorded_on(src, ch, 1, at) ? 1 : 0;
    if (!recorded_on(src, ch, stream, at) && !recorded_on(src, ch, stream ^ 1, at)) {
        ui_toast(UI_TOAST_WARN, _("CAM%d: nothing recorded today"), ch + 1);
        return;
    }
    quick_stop();
    zoom_reset_ch(ch);                          /* the player has the window now */
    if (src->start_in_tile(ch, stream, &L.tiles[ch], at) < 0) {
        ui_toast(UI_TOAST_BAD, _("CAM%d: quick playback did not start"), ch + 1);
        return;
    }
    L.quick_ch = ch;
    L.quick_stream = stream;
    memset(&L.q_st, 0, sizeof L.q_st);
    L.q_st.pos_ms = at;
    L.q_day = malloc(sizeof *L.q_day);          /* the seekbar shows no recordings without it */
    quick_bar(c);
    if (kbd) lv_group_focus_obj(c->q_seek);
    L.quick_timer = lv_timer_create(quick_timer_cb, QUICK_POLL, NULL);
    audio_apply();                              /* its live sound off */
    quick_day_ask(src);
    quick_timer_cb(NULL);
}

/* The toolbar's button (Q for the selected tile): playing in this tile,
 * or back to live. */
static void quick_toggle(int ch)
{
    if (ch < 0) return;
    if (ch == L.quick_ch) {
        lv_async_call(quick_close_async, NULL);
        return;
    }
    ui_with_perm(UI_PERM_PLAYBACK, quick_now, (void *)(intptr_t)ch);
}

/* ---- PTZ ------------------------------------------------------------------------------------ */

/* The panel closed: the grid it came from back, if PTZ made it full screen. */
static void ptz_closed(void)
{
    int ch = L.ptz_ch, away = L.feed_away;
    L.feed_away = 0;
    if (away) feed_room(1);
    if (L.ptz_switched && L.fs && L.layout == 1 && L.page == ch) toggle_full_screen(ch);
    else if (away) feed_relayout();
    L.ptz_switched = 0;
}

/* The panel of `kind` (UI_PANEL_*) over channel `ch`, full screen. */
static void panel_now(int ch, int kind)
{
    static const char *const what[] = { "PTZ", "UTC", N_("Color") };
    static const unsigned need[] = { UI_CAP_PTZ, UI_CAP_COAX, UI_CAP_PICTURE };
    if (ch < 0 || ch >= n_channels() || !ui_channel(ch)->configured) {
        ui_toast(UI_TOAST_WARN, _("%s: no camera on this channel"), _(what[kind]));
        return;
    }
    char why[96];
    if (ui_chan_lacks(ch, need[kind], why, sizeof why)) {
        ui_toast(UI_TOAST_WARN, "%s", ui_tm(why));
        return;
    }
    quick_stop();
    zoom_reset_ch(ch);                          /* the camera's own zoom, not the display's */
    L.ptz_ch = ch;
    L.ptz_switched = 0;
    /* The panel takes the right edge, and aims by the middle of the screen:
     * the AI events are away meanwhile. */
    L.feed_away = L.feed;
    if (L.feed_away) {
        feed_room(0);
        if (L.layout == 1 && L.page == ch) feed_relayout();
    }
    if (!ui_model()->fixed_tiles && !(L.layout == 1 && L.page == ch)) {
        toggle_full_screen(ch);                 /* the grid is kept to come back to */
        L.ptz_switched = 1;
    }
    ui_ptz_open_kind(L.scr, ch, kind, ptz_closed);
    if (!ui_ptz_is_open()) ptz_closed();        /* it did not open: all as before */
}

static void ptz_now(void *arg) { panel_now((int)(intptr_t)arg, UI_PANEL_PTZ); }
static void utc_now(void *arg) { panel_now((int)(intptr_t)arg, UI_PANEL_UTC); }
static void color_now(void *arg) { panel_now((int)(intptr_t)arg, UI_PANEL_COLOR); }

void ui_live_ptz(int ch)
{
    if (ch < 0) ch = L.sel_ch;
    ui_with_perm(UI_PERM_PTZ, ptz_now, (void *)(intptr_t)ch);
}

/* Moving through a camera's own menu is moving it: the ptz permission.
 * Its picture is its settings: cameras. */
void ui_live_utc(int ch)
{
    if (ch < 0) ch = L.sel_ch;
    ui_with_perm(UI_PERM_PTZ, utc_now, (void *)(intptr_t)ch);
}

void ui_live_color(int ch)
{
    if (ch < 0) ch = L.sel_ch;
    ui_with_perm(UI_PERM_CAMERAS, color_now, (void *)(intptr_t)ch);
}

/* ---- keyboard ----------------------------------------------------------------------------- */

lv_group_t *ui_live_group(void) { return L.group; }

static void key_async(void *arg)
{
    int act = (int)(intptr_t)arg;
    if (lv_screen_active() != L.scr || ui_popup_is_open()) return;  /* something came over it */
    if (act >= ACT_LAYOUT) {
        int layout = act - ACT_LAYOUT;
        /* Single view of the selected camera; the grid around it. */
        set_layout(layout, ui_layout_page_of(layout, L.sel_ch < 0 ? 0 : L.sel_ch));
    } else if (act == ACT_CONTEXT) {
        lv_point_t at = { L.gw / 2, L.sh / 2 };
        for (int i = 0; i < L.n_cells; ++i)
            if (L.cells[i].ch == L.sel_ch && L.sel_ch >= 0) {
                lv_area_t a;
                lv_obj_get_coords(L.cells[i].obj, &a);
                at = (lv_point_t){ (a.x1 + a.x2) / 2, (a.y1 + a.y2) / 2 };
            }
        ui_live_context_menu(&at);
    } else if (act == ACT_ESC) {
        cell_t *c = cell_of(L.sel_ch);
        if (lv_obj_has_state(L.nav, LV_STATE_FOCUSED) || quick_seek_focused()) lv_group_focus_obj(L.grid);
        else if (c) ui_zoom_escape(&c->zoom);  /* its rectangle, else its zoom */
    } else if (act == ACT_ZOOM_IN || act == ACT_ZOOM_OUT) {
        cell_t *c = cell_of(L.sel_ch);
        if (c) ui_zoom_step(&c->zoom, act == ACT_ZOOM_IN ? 1 : -1);
    } else {
        do_action(act, L.sel_ch);
    }
}

static void talk_key_async(void *u);
static void talk_end(void);

int ui_live_key(uint32_t key, unsigned mods)
{
    if (ui_ptz_is_open()) return ui_ptz_key(key, mods);
    if (key == 't' || key == 'T') {
        lv_async_call(talk_key_async, NULL);
        return 1;
    }
    if (key == LV_KEY_ESC && L.talk_ch >= 0) {
        talk_end();
        return 1;
    }
    if (quick_key(key, mods)) return 1;
    int act;
    switch (key) {
    case '1': act = ACT_LAYOUT + 1; break;
    case '4': act = ACT_LAYOUT + 4; break;
    case '8': act = ACT_LAYOUT + 8; break;
    case '9': act = ACT_LAYOUT + 9; break;
    case '0': act = ACT_LAYOUT + 16; break;
    case UI_KEY_PGUP: case '[': act = ACT_PREV; break;
    case UI_KEY_PGDN: case ']': act = ACT_NEXT; break;
    case 'm': case 'M': case UI_KEY_F(2): act = ACT_MENU; break;
    case 'a': case 'A': act = ACT_AUDIO; break;
    case 's': case 'S': case UI_KEY_F(12): act = ACT_SNAPSHOT; break;
    case 'q': case 'Q': act = ACT_QUICK; break;
    case UI_KEY_MENU: act = ACT_CONTEXT; break;
    case 'p': case 'P': act = ACT_PTZ; break;
    case LV_KEY_ESC: act = ACT_ESC; break;
    case '+': case '=': act = ACT_ZOOM_IN; break;
    case '-': act = ACT_ZOOM_OUT; break;
    default: return 0;
    }
    if (act >= ACT_LAYOUT && (ui_model()->fixed_tiles || !layout_offered(act - ACT_LAYOUT))) return 1;
    if (act == ACT_ESC) {
        key_async((void *)(intptr_t)act);       /* already outside the input processing */
        return 1;
    }
    lv_async_call(key_async, (void *)(intptr_t)act);
    return 1;
}

/* ---- talking to the camera shown (the recorder's audio input) ----------------------------- */

/* Channel `ch` may be talked to now: the recorder can talk, its tile is
 * on the screen with a camera on it, nothing covers the view. */
static int talk_allowed(int ch)
{
    if (!ui_model()->talk_start || !ui_model()->talk_get || ch < 0 || !on_screen(ch) || ui_ptz_is_open() ||
        lv_screen_active() != L.scr || ui_chan_lacks(ch, UI_CAP_TALK, NULL, 0))
        return 0;
    ui_ch_status_t s = ui_channel(ch)->status;
    return s != UI_CH_EMPTY && s != UI_CH_DISABLED;
}

/* The channel the chip is for: the one talked to, else single view's
 * camera; -1 none. */
static int talk_cam(void)
{
    if (L.talk_ch >= 0) return talk_allowed(L.talk_ch) ? L.talk_ch : -1;
    if (L.layout != 1 || !L.n_cells) return -1;
    return talk_allowed(L.cells[0].ch) ? L.cells[0].ch : -1;
}

static void talk_refresh(void);

static void talk_now(void *arg)
{
    int ch = (int)(intptr_t)arg;
    if (!talk_allowed(ch)) return;              /* the view changed under a login */
    char why[160];
    if (ui_model()->talk_start(ch, ui_session_user(), why, sizeof why) < 0) {
        ui_toast(UI_TOAST_BAD, "CAM%d: %s", ch + 1, ui_tm(why));
        L.talk_ch = -1;
    } else {
        L.talk_ch = ch;
    }
    talk_refresh();
}

static void talk_begin(int ch, int latched)
{
    L.talk_latched = latched;
    ui_with_perm(UI_PERM_TALK, talk_now, (void *)(intptr_t)ch);
}

static void talk_end(void)
{
    if (L.talk_ch >= 0 && ui_model()->talk_stop) ui_model()->talk_stop();
    L.talk_ch = -1;
    L.talk_latched = 0;
    L.talk_down_ms = 0;
    talk_refresh();
}

static void talk_press_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    int ch = talk_cam();
    if (code == LV_EVENT_PRESSED) {
        L.talk_stop_press = 0;
        if (L.talk_ch >= 0) {                   /* talking (a click's latch): this press stops it */
            L.talk_stop_press = 1;
            talk_end();
            return;
        }
        if (ch < 0) return;
        L.talk_down_ms = lv_tick_get();
        talk_begin(ch, 0);
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        if (L.talk_stop_press || !L.talk_down_ms) {
            L.talk_stop_press = 0;
            return;
        }
        uint32_t held = lv_tick_elaps(L.talk_down_ms);
        L.talk_down_ms = 0;
        if (code == LV_EVENT_RELEASED && held < TALK_HOLD && L.talk_ch >= 0) L.talk_latched = 1;
        else if (!L.talk_latched) talk_end();
    }
}

static void talk_make_chip(void)
{
    L.talk_chip = lv_obj_create(L.scr);
    ui_plain(L.talk_chip);
    lv_obj_add_style(L.talk_chip, &ui_st_chip, 0);
    lv_obj_set_style_border_width(L.talk_chip, 2, 0);
    lv_obj_set_style_pad_hor(L.talk_chip, VG_SPACE_MD, 0);
    lv_obj_set_style_pad_ver(L.talk_chip, VG_SPACE_SM, 0);
    lv_obj_set_style_pad_column(L.talk_chip, VG_SPACE_SM, 0);
    lv_obj_set_size(L.talk_chip, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_layout(L.talk_chip, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(L.talk_chip, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(L.talk_chip, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_add_flag(L.talk_chip, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(L.talk_chip, talk_press_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(L.talk_chip, talk_press_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(L.talk_chip, talk_press_cb, LV_EVENT_PRESS_LOST, NULL);
    L.talk_icon = ui_icon(L.talk_chip, &ui_icon_talk, VG_COLOR_TEXT);
    L.talk_text = ui_label(L.talk_chip, "", VG_FONT_MD_LV, UI_C(TEXT));
    /* The level: square and opaque, as everything over the video. */
    L.talk_meter = lv_obj_create(L.talk_chip);
    ui_plain(L.talk_meter);
    ui_inert(L.talk_meter);
    lv_obj_set_size(L.talk_meter, TALK_METER_W, UI_PX(8));
    lv_obj_set_style_bg_opa(L.talk_meter, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(L.talk_meter, UI_C(LINE), 0);
    L.talk_level = lv_obj_create(L.talk_meter);
    ui_plain(L.talk_level);
    ui_inert(L.talk_level);
    lv_obj_set_size(L.talk_level, 0, UI_PX(8));
    lv_obj_set_style_bg_opa(L.talk_level, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(L.talk_level, UI_C(OK), 0);
}

static void talk_refresh(void)
{
    int ch = talk_cam();
    if (L.talk_ch >= 0 && ch != L.talk_ch) {    /* the camera left the view */
        if (ui_model()->talk_stop) ui_model()->talk_stop();
        L.talk_ch = -1;
        L.talk_latched = 0;
        L.talk_down_ms = 0;
    }
    ui_talk_t t;
    if (ch >= 0) ui_model()->talk_get(ch, &t);
    if (ch >= 0 && L.talk_ch == ch && t.state == UI_TALK_IDLE) {    /* ended by itself */
        if (t.error[0]) ui_toast(UI_TOAST_BAD, _("CAM%d: talk ended: %s"), ch + 1, ui_tm(t.error));
        L.talk_ch = -1;
        L.talk_latched = 0;
    }
    toolbar_refresh(L.hover_ch);
    /* Only while something goes on: talking, connecting, or someone else
     * talking to this camera. Idle, no hint: T and the tile's toolbar
     * are how to talk. */
    if (ch < 0 || (t.state == UI_TALK_IDLE && L.talk_ch != ch && !t.busy)) {
        if (L.talk_chip) lv_obj_add_flag(L.talk_chip, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    if (!L.talk_chip) talk_make_chip();
    uint32_t border = VG_COLOR_LINE, icon = VG_COLOR_TEXT;
    int meter = 0;
    char cam[48];
    ui_chan_ref(ch, cam, sizeof cam);
    if (t.state == UI_TALK_TALKING) {
        lv_label_set_text_fmt(L.talk_text, _("Talking to %s%s%s%s: %s"), cam, t.codec[0] ? " (" : "", t.codec,
                              t.codec[0] ? ")" : "", L.talk_latched ? _("click or T to stop") : _("let go to stop"));
        border = icon = VG_COLOR_BAD;
        meter = 1;
    } else if (t.state == UI_TALK_CONNECTING || L.talk_ch == ch) {
        lv_label_set_text_fmt(L.talk_text, _("Connecting to %s..."), cam);
        border = icon = VG_COLOR_ACCENT;
    } else if (t.busy) {
        lv_label_set_text_fmt(L.talk_text, _("%s is talking to this camera"), t.who);
        icon = VG_COLOR_TEXT2;
    }
    lv_obj_set_style_border_color(L.talk_chip, lv_color_hex(border), 0);
    lv_obj_set_style_image_recolor(L.talk_icon, lv_color_hex(icon), 0);
    show(L.talk_meter, meter);
    lv_obj_set_width(L.talk_level, (int32_t)(TALK_METER_W * (t.level > 100 ? 100 : t.level) / 100));
    lv_obj_align(L.talk_chip, LV_ALIGN_BOTTOM_MID, 0, -(VG_SPACE_LG + UI_PX(56)));
    lv_obj_remove_flag(L.talk_chip, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(L.talk_chip);
}

static void talk_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (L.talk_ch >= 0 || talk_cam() >= 0 || (L.talk_chip && !lv_obj_has_flag(L.talk_chip, LV_OBJ_FLAG_HIDDEN)))
        talk_refresh();
}

/* T: talk to the camera shown, until T again (or Esc). */
static void talk_key(void)
{
    if (L.talk_ch >= 0) {
        talk_end();
        return;
    }
    int ch = talk_cam();
    if (ch < 0 && talk_allowed(L.sel_ch)) ch = L.sel_ch;   /* a grid: the selected tile */
    if (ch < 0) return;
    ui_talk_t t;
    ui_model()->talk_get(ch, &t);
    if (t.supported == 0) {
        ui_toast(UI_TOAST_WARN, _("CAM%d has no talk%s%s"), ch + 1, t.error[0] ? ": " : "", ui_tm(t.error));
        return;
    }
    talk_begin(ch, 1);
}

/* A tile's toolbar: talking to its camera until the next click (another
 * camera talked to stops first). */
static void talk_tile(int ch)
{
    if (ch == L.talk_ch) {
        talk_end();
        return;
    }
    if (!talk_allowed(ch)) return;
    if (L.talk_ch >= 0) talk_end();
    ui_talk_t t;
    ui_model()->talk_get(ch, &t);
    if (t.supported == 0) {
        ui_toast(UI_TOAST_WARN, _("CAM%d has no talk%s%s"), ch + 1, t.error[0] ? ": " : "", ui_tm(t.error));
        return;
    }
    talk_begin(ch, 1);
}

static void talk_key_async(void *u)
{
    (void)u;
    talk_key();
}

/* ---- events --------------------------------------------------------------------------------- */

static int on_screen(int ch)
{
    for (int i = 0; i < L.n_cells; ++i)
        if (L.cells[i].ch == ch) return 1;
    return 0;
}

/* What the tiles do not show becomes a notification (ui_note: the
 * bell's list, not over the screen): recording trouble (failed, waiting
 * for a disk), a channel that cannot run (no decoder, bad address), a
 * configuration that could not be applied, and a camera failing to
 * connect, going offline or coming back while its tile is not on the
 * screen; and every licence plate read. "REC on", "added", "config
 * applied" and the rest are left to the tiles (the HTTP API's WebSocket
 * has every event). The same text from several cameras within
 * VG_DURATION_TOAST is one line ("3 cameras", "REC failed"). */
static void event_note(const ui_event_t *ev)
{
    static char     last[sizeof ev->text];
    static uint32_t last_ms;
    static uint64_t chans;              /* the cameras it came from, within that time */
    const char *t = ev->text;
    ui_note_sev_t sev;
    int off = ev->ch > 0 && !on_screen(ev->ch - 1);
    char who[40] = "";
    /* A licence plate read: "CAM2", "A123BC 77", each one a line. */
    if (ev->plate[0] && ev->ch > 0) {
        ui_chan_ref(ev->ch - 1, who, sizeof who);
        ui_note(UI_NOTE_INFO, who, NULL, ev->plate);
        return;
    }
    if (!strncmp(t, "REC ", 4) && strcmp(t, "REC on"))
        sev = UI_NOTE_WARN;
    else if (!strcmp(t, "no decoder") || !strcmp(t, "bad address") || (!strncmp(t, "config:", 7) && strstr(t, "failed")))
        sev = UI_NOTE_BAD;
    else if (off && (!strcmp(t, "offline") || !strcmp(t, "down")))
        sev = UI_NOTE_WARN;
    else if (off && !strcmp(t, "online"))
        sev = UI_NOTE_INFO;
    else
        return;
    if (strcmp(last, t) || lv_tick_elaps(last_ms) >= VG_DURATION_TOAST) chans = 0;
    if (ev->ch > 0) chans |= 1ull << ((ev->ch - 1) & 63);
    snprintf(last, sizeof last, "%s", t);
    last_ms = lv_tick_get();
    int count = 0;
    for (uint64_t m = chans; m; m &= m - 1) ++count;
    if (count > 1) snprintf(who, sizeof who, _("%d cameras"), count);
    else if (ev->ch > 0) ui_chan_ref(ev->ch - 1, who, sizeof who);
    char key[sizeof ev->text + 8];
    snprintf(key, sizeof key, "ev:%s", t);
    ui_note(sev, who, key, ui_tm(t));
}

void ui_live_event(const ui_event_t *ev)
{
    event_note(ev);
    for (int i = 0; ev->ch > 0 && i < L.n_cells; ++i) {
        cell_t *c = &L.cells[i];
        if (c->ch != ev->ch - 1) continue;
        lv_obj_remove_flag(c->flash, LV_OBJ_FLAG_HIDDEN);
        if (c->flash_timer) lv_timer_delete(c->flash_timer);
        c->flash_timer = lv_timer_create(flash_done_cb, VG_DURATION_FLASH, c);
        lv_timer_set_repeat_count(c->flash_timer, 1);
        lv_timer_set_auto_delete(c->flash_timer, 1);
    }
}

/* ---- alarms --------------------------------------------------------------------------------- */

static void popup_end_cb(lv_timer_t *t)
{
    (void)t;
    L.pop_timer = NULL;
    int ch = L.pop_ch;
    /* A tour goes on to its next camera, unless the user took over. */
    while (L.tour_left && ch >= 0 && L.fs && L.layout == 1 && L.page == ch && !ui_ptz_is_open()) {
        int next = __builtin_ctzll(L.tour_left);
        L.tour_left &= L.tour_left - 1;
        if (next >= n_channels()) continue;
        show_layout(1, next);
        L.fs = 1;
        L.pop_ch = next;
        L.pop_timer = lv_timer_create(popup_end_cb, (uint32_t)(L.tour_secs > 0 ? L.tour_secs : 10) * 1000, NULL);
        lv_timer_set_repeat_count(L.pop_timer, 1);
        return;
    }
    L.tour_left = 0;
    L.pop_ch = -1;
    /* The user took over (another layout, a double click, PTZ): leave it. */
    if (ch < 0 || !L.fs || L.layout != 1 || L.page != ch || ui_ptz_is_open()) return;
    show_layout(L.pop_layout, L.pop_page);
    L.fs = L.pop_fs;
    L.fs_layout = L.pop_fs_layout;
    L.fs_page = L.pop_fs_page;
}

static void alarm_popup(int ch, int secs)
{
    if (ui_model()->fixed_tiles || ch < 0 || ch >= n_channels()) return;
    if (lv_screen_active() != L.scr || ui_popup_is_open() || ui_ptz_is_open()) return;
    if (L.pop_ch < 0) {
        if (L.layout == 1 && L.page == ch) return;     /* already on it, the user's own view */
        L.pop_layout = L.layout;
        L.pop_page = L.page;
        L.pop_fs = L.fs;
        L.pop_fs_layout = L.fs_layout;
        L.pop_fs_page = L.fs_page;
        if (!L.fs) {
            L.fs_layout = L.layout;
            L.fs_page = L.page;
        }
    }
    show_layout(1, ch);
    L.fs = 1;
    L.pop_ch = ch;
    if (L.pop_timer) lv_timer_delete(L.pop_timer);
    L.pop_timer = lv_timer_create(popup_end_cb, (uint32_t)(secs > 0 ? secs : 10) * 1000, NULL);
    lv_timer_set_repeat_count(L.pop_timer, 1);
}

/* An alarm's tour: its cameras full screen in turn, `secs` each, then the
 * view before (as a popup's). A new one replaces one under way. */
static void alarm_tour(unsigned long long chans, int secs)
{
    int first = -1;
    while (chans && first < 0) {
        int c = __builtin_ctzll(chans);
        chans &= chans - 1;
        if (c < n_channels()) first = c;
    }
    if (first < 0) return;
    L.tour_left = 0;
    alarm_popup(first, secs);
    /* refused (a menu open, PTZ, fixed tiles): no tour either */
    if (L.pop_ch != first) return;
    if (L.layout != 1 || L.page != first) return;
    L.tour_left = chans;
    L.tour_secs = secs;
}

void ui_live_alarm(const ui_alarm_note_t *n)
{
    if (n->kind == UI_ALARM_NOTE_POPUP) {
        L.tour_left = 0;
        alarm_popup(n->ch, n->secs);
        return;
    }
    if (n->kind == UI_ALARM_NOTE_TOUR) {
        alarm_tour(n->chans, n->secs);
        return;
    }
    char who[40] = "", key[24];
    if (n->ch >= 0) ui_chan_ref(n->ch, who, sizeof who);
    /* The same alarm again at once is one line. */
    snprintf(key, sizeof key, "alarm:%d:%d", n->src, n->ch);
    ui_note(UI_NOTE_ALARM, who, key, n->text);
}

static void ack_now(void *u)
{
    (void)u;
    const ui_alarms_t *al = ui_model()->alarms;
    if (!al) return;
    const char *who = ui_session_user();
    int n = al->ack(0, who && who[0] ? who : "screen", (long long)ui_model()->now());
    if (n) ui_toast(UI_TOAST_OK, ui_tn(n, "%d alarm acknowledged", "%d alarms acknowledged"), n);
    ui_bell_sync();
}

void ui_live_alarm_ack(void) { ui_with_perm(UI_PERM_LIVE, ack_now, NULL); }

/* ---- the bell in the corner ------------------------------------------------------------------ */

/* The navigation bar is down most of the time: while there is something
 * to see (the bell's number is not 0), a bell in a corner of the screen
 * the clock, the tiles' names and their icons leave free, top left first. */
static void corner_place(void)
{
    if (!L.bell) return;
    static const int order[] = { UI_POS_TL, UI_POS_TR, UI_POS_BL, UI_POS_BR };
    int p = UI_POS_TL;
    for (size_t i = 0; i < sizeof order / sizeof order[0]; ++i)
        if (order[i] != L.osd.clock && order[i] != L.osd.name && order[i] != L.osd.icons) {
            p = order[i];
            break;
        }
    /* Room on the right and below for the red circle past the bell. */
    lv_align_t a = p == UI_POS_TL ? LV_ALIGN_TOP_LEFT : p == UI_POS_TR ? LV_ALIGN_TOP_RIGHT
                 : p == UI_POS_BL ? LV_ALIGN_BOTTOM_LEFT : LV_ALIGN_BOTTOM_RIGHT;
    int x = pos_left(p) ? VG_SPACE_SM : -(VG_SPACE_SM + UI_PX(6));
    int y = pos_top(p) ? VG_SPACE_SM : -(VG_SPACE_SM + UI_PX(6));
    lv_obj_align(L.bell, a, x, y);
}

static void corner_cb(lv_observer_t *o, lv_subject_t *s)
{
    (void)o;
    if (lv_subject_get_int(s) > 0) {
        lv_obj_remove_flag(L.bell, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(L.bell);
        if (L.nav) lv_obj_move_foreground(L.nav);
    } else {
        lv_obj_add_flag(L.bell, LV_OBJ_FLAG_HIDDEN);
    }
}

static void make_corner_bell(void)
{
    L.bell = ui_bell(L.scr, 1);
    lv_obj_add_flag(L.bell, LV_OBJ_FLAG_HIDDEN);
    corner_place();
    lv_subject_add_observer_obj(&ui_subj_bell, corner_cb, L.bell, NULL);
}

void ui_live_destroy(void)
{
    if (!L.scr) return;
    ui_live_flush();
    quick_stop();
    talk_end();
    lv_timer_t **timers[] = { &L.alert_timer, &L.talk_timer, &L.nav_timer, &L.pop_timer, &L.veil_timer };
    for (size_t i = 0; i < sizeof timers / sizeof timers[0]; ++i) {
        if (*timers[i]) lv_timer_delete(*timers[i]);
        *timers[i] = NULL;
    }
    if (g_snap_fb_timer) lv_timer_delete(g_snap_fb_timer);
    g_snap_fb_timer = NULL;
    memset(g_snap_fb, 0, sizeof g_snap_fb);
    ui_layout_views(NULL, 0);
    free(L.views);
    L.views = NULL;
    L.n_views = 0;
    lv_obj_delete(L.scr);               /* the cells' own timers go with them */
    lv_group_delete(L.group);
    L.scr = NULL;
    L.n_cells = 0;                      /* a snapshot's answer finds no tile until the next */
}

/* Something over the live view (PLAYBACK, which may take the decoders
 * and their windows, a menu page): back to 1x. */
static void unload_cb(lv_event_t *e)
{
    (void)e;
    zoom_reset_all();
}

static void scr_deleted_cb(lv_event_t *e)
{
    (void)e;
    L.scr = NULL;
    L.n_cells = 0;
}

lv_obj_t *ui_live_create(void)
{
    memset(&L, 0, sizeof L);
    L.click_ch = -1;
    L.audio_ch = -1;
    L.audio_sent = -2;
    L.hover_ch = L.quick_ch = L.talk_ch = -1;
    /* A camera heard before the UI came up (vigild -a CH) stays heard. */
    if (ui_model()->audio_selected) L.audio_ch = L.audio_sent = ui_model()->audio_selected();
    L.pop_ch = -1;
    L.sel_ch = 0;
    L.sw = lv_display_get_horizontal_resolution(NULL);
    L.sh = lv_display_get_vertical_resolution(NULL);
    L.gw = L.sw;
    hal_ui_hole(&L.hole, &L.hole_opa);

    L.scr = lv_obj_create(NULL);
    ui_plain(L.scr);
    lv_obj_add_style(L.scr, &ui_st_screen, 0);
    lv_obj_add_event_cb(L.scr, unload_cb, LV_EVENT_SCREEN_UNLOAD_START, NULL);
    lv_obj_add_event_cb(L.scr, scr_deleted_cb, LV_EVENT_DELETE, NULL);

    L.grid = lv_obj_create(L.scr);
    ui_plain(L.grid);
    lv_obj_set_size(L.grid, L.sw, L.sh);
    L.group = lv_group_create();
    ui_gridnav(L.grid, LV_GRIDNAV_CTRL_ROLLOVER);
    lv_group_add_obj(L.group, L.grid);
    /* With alpha holes (not a colour key), whatever lies under a tile must
     * be transparent too, or it would paint over the video. */
    if (L.hole_opa < LV_OPA_COVER) lv_obj_set_style_bg_opa(L.scr, LV_OPA_TRANSP, 0);

    ui_osd_get(&L.osd);
    /* The Mode's menus only: no camera decoded for this screen, said over
     * the tiles (their names and states still there). */
    if (ui_model()->menus_only) {
        lv_obj_t *n = ui_label(L.scr,
                               _("Menus only (Operation > Mode): no camera is decoded for this screen; the web and "
                               "the app show them."),
                               VG_FONT_SM_LV, UI_C(TEXT2));
        lv_obj_set_style_bg_color(n, UI_C(PANEL), 0);
        lv_obj_set_style_bg_opa(n, LV_OPA_80, 0);
        lv_obj_set_style_pad_all(n, VG_SPACE_SM, 0);
        lv_obj_set_style_radius(n, VG_SPACE_SM, 0);
        lv_obj_align(n, LV_ALIGN_BOTTOM_MID, 0, -UI_PX(48));
    }
    make_clock();
    make_arrows();
    make_nav();
    make_corner_bell();
    L.views = calloc(UI_VIEWS_MAX, sizeof *L.views);
    L.n_views = L.views ? views_read(L.views) : 0;
    ui_layout_views(L.views, L.n_views);
    L.feed = feed_stored();
    feed_show_stored(L.feed_kinds, sizeof L.feed_kinds);
    feed_room(L.feed);
    /* As it was left (live.*), on this board's layouts. */
    live_stored(&L.cfg_layout, &L.cfg_page);
    L.want_layout = L.cfg_layout ? layout_fit(L.cfg_layout) : default_layout();
    L.want_page = page_fit(L.want_layout, L.cfg_page);
    show_layout(L.want_layout, L.want_page);
    lv_subject_add_observer_obj(&ui_subj_config, osd_cb, L.scr, NULL);
    lv_subject_add_observer_obj(&ui_subj_config, live_cfg_cb, L.scr, NULL);
    L.alert_timer = lv_timer_create(alert_tick_cb, 250, NULL);
    L.talk_ch = -1;
    L.talk_timer = lv_timer_create(talk_timer_cb, TALK_POLL, NULL);
    return L.scr;
}
