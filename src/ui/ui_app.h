/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_app.h — vigild's on-screen application: a stack of screens on top of
 * the live view.
 *
 *   live view (ui_live.c)   tiles over the video, header, event strip,
 *                           auto-hiding navigation bar, context menu
 *     -> main menu (ui_menu.c)
 *        -> settings: one page per schema section (ui_form.c), the
 *           camera list and a camera's form; system (ui_system.c)
 *
 * Back is the header's back button, the right mouse button or Esc; on the
 * live view the right button opens the context menu. Every screen and
 * popup has an lv_group for the keyboard (LVGL keypad): Tab and the arrows
 * move the focus (lv_gridnav in grids and menus), Enter activates, and the
 * shortcuts are in ui_app_key (docs/ui.md lists them). State comes from the
 * model (ui_model.h): channel snapshots, events and the configuration
 * generation are polled on a timer and published as lv_subjects that the
 * widgets observe. LVGL thread (the main thread) only.
 */
#ifndef UI_APP_H
#define UI_APP_H

#include "lvgl.h"
#include "ui_keys.h"
#include "ui_fmt.h"
#include "ui_model.h"

/* ---- for the app --------------------------------------------------------------- */

/* Build the UI on the default display (after hal_ui_create). `m` must
 * outlive the UI. */
void ui_app_create(const ui_model_t *m);

/* The right mouse button: close a popup, go back one screen, or on the
 * live view open the context menu at the pointer. */
void ui_app_back(void);

/* The pointer device (for the navigation bar's bottom edge and where the
 * context menu opens); NULL: none. */
void ui_app_set_pointer(lv_indev_t *indev);

/* The keypad (keyboards); NULL: none. */
void ui_app_set_keypad(lv_indev_t *indev);

/* A key from the keyboard (ui_keys.h): a shortcut is started (after the
 * current input processing) and 0 returned, else the key LVGL's keypad
 * gets. The first key shows the focus and stops the on-screen keyboard
 * opening on text fields. */
uint32_t ui_app_key(uint32_t key, unsigned mods);

/* The mouse wheel, `steps` notches (> 0: up): what is under the pointer
 * scrolls (the nearest list or page that can go that way), not what has
 * the focus; over the PTZ panel's picture, it zooms. */
void ui_app_wheel(int steps);

/* A key let go (input_hooks_t.key_up): the PTZ panel stops what the key
 * moved. */
void ui_app_key_up(uint32_t key);

/* `n` keyboards are plugged in; with none, the UI is for the mouse again
 * (no focus shown, the on-screen keyboard back). */
void ui_app_keyboards(int n);

/* The keypad's group changed (the PTZ panel opened or closed). */
void ui_app_focus_changed(void);

/* A keyboard has been used (and is still plugged in). */
int ui_keyboard_in_use(void);

/* Poll the model now instead of at the next refresh tick (tests). */
void ui_app_refresh(void);

/* Save now what waits to be saved (the live view's layout and page, which
 * wait a few seconds for the user to stop changing them): before vigild
 * stops, reboots or powers off. */
void ui_app_flush(void);

/* ---- between the screens ------------------------------------------------------------- */

/* The UI made again at display.ui_scale as stored (ui_scale.h), after the
 * current input processing: every page closes (without asking about
 * changes), the live view and the main menu, if it was open, come back,
 * then `then()` (NULL: nothing), which reopens the page the change came
 * from. A change through the API waits for the live view with nothing
 * over it. */
void ui_app_rescale(void (*then)(void));

const ui_model_t *ui_model(void);

/* Snapshots, published as subjects: one pointer subject per channel (its
 * ui_chan_t; notified when it changes), the configuration generation (int),
 * the clock ("YYYY-MM-DD HH:MM:SS"), and whether the navigation bar is
 * pinned (int). */
lv_subject_t    *ui_subject_channel(int ch);
const ui_chan_t *ui_channel(int ch);
extern lv_subject_t ui_subj_config;
extern lv_subject_t ui_subj_clock;
extern lv_subject_t ui_subj_nav_pinned;

/* A page: a screen with a header (back button, title, actions on the
 * right) and a body below it. */
typedef struct ui_page ui_page_t;
struct ui_page {
    lv_obj_t *scr;
    lv_group_t *group;              /* the keyboard's focus order: Back, the body, actions */
    lv_obj_t *save;                 /* Ctrl+S clicks it (NULL: none) */
    lv_obj_t *header;
    lv_obj_t *title;
    lv_obj_t *tools;                /* ui_page_push_win's: header, after the title */
    lv_obj_t *actions;              /* header, right: add buttons here */
    lv_obj_t *body;                 /* below the header, scrolls */
    /* Back was asked for: return 1 when handled here (a keyboard closed, a
     * "discard changes?" question asked), 0 to close the page. */
    int  (*on_back)(ui_page_t *p);
    void (*on_close)(ui_page_t *p); /* free `user` */
    void *user;
};

ui_page_t *ui_page_push(const char *title);
/* A page in a window over the one shown (all but its edge of the screen;
 * the page under it stays in sight, out of reach): a page in all else, so
 * a question or another page opens over it. */
ui_page_t *ui_page_push_win(const char *title);
/* A page without the header: `body` is the whole screen, laid out by the
 * caller (the main menu). */
ui_page_t *ui_page_push_plain(void);
/* The page is built: its actions join the focus order after the body
 * (whose widgets the builder added to p->group), and with a keyboard in
 * use the focus starts on the first of them. */
void ui_page_ready(ui_page_t *p);
/* Close the top page (it must be `p`) and show the one below. */
void ui_page_close(ui_page_t *p);
ui_page_t *ui_page_top(void);       /* NULL on the live view */
/* `o` shows the video under the UI, whatever is drawn below it (a window
 * over a page); what is drawn later is over the video. */
void       ui_hole(lv_obj_t *o);

/* A toast: the answer to what the user just did ("Saved", "CAM3 has no
 * talk"), small, at the bottom right, for VG_DURATION_TOAST; the next one
 * takes its place. What happens without being asked for is a
 * notification (ui_note) instead. */
typedef enum { UI_TOAST_OK, UI_TOAST_WARN, UI_TOAST_BAD } ui_toast_t;
void ui_toast(ui_toast_t kind, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* ---- notifications and the bell (ui_notes.c) --------------------------------------------- */

/* What happened without the user asking (a camera offline, recording
 * trouble, an alarm's message, a plate read): kept in a list, the newest
 * UI_NOTES_MAX, which Events -> Live alarms shows; the bell counts the
 * unread ones with the alarms waiting to be acknowledged. INFO (a plate,
 * a camera back) and ALARM (an alarm's message: the alarm itself is
 * counted until acknowledged) are listed without adding to the count. */
#define UI_NOTES_MAX 200
typedef enum { UI_NOTE_INFO, UI_NOTE_WARN, UI_NOTE_BAD, UI_NOTE_ALARM } ui_note_sev_t;
typedef struct {
    long long     time;             /* the model's clock (model->now) */
    uint32_t      tick;             /* lv_tick_get(), for the grouping */
    ui_note_sev_t sev;
    int           read;
    char          who[40];          /* "CAM3", "3 cameras", "Recorder" */
    char          text[200];
    char          key[48];
} ui_note_t;
/* A notification from `who` ("" or NULL: the recorder). One with the same
 * non-empty `key` noted within VG_DURATION_TOAST is replaced (the same
 * trouble, now on more cameras: "3 cameras") and becomes the newest. */
void ui_note(ui_note_sev_t sev, const char *who, const char *key, const char *text);
int  ui_notes_count(void);
const ui_note_t *ui_note_at(int i);     /* 0: the newest */
int  ui_notes_unread(void);             /* the unread that count (WARN, BAD) */
void ui_notes_read_all(void);
void ui_notes_clear(void);
unsigned ui_notes_gen(void);            /* changes with every change of the list */
/* The bell's number: the alarms waiting to be acknowledged (armed, not
 * acknowledged) plus ui_notes_unread(). */
extern lv_subject_t ui_subj_bell;
void ui_notes_init(void);
/* Count the alarms again (they changed: model->alarms->gen, an
 * acknowledgement) and set ui_subj_bell. */
void ui_bell_sync(void);
/* The bell: a button with the bell and, at its bottom right, the number
 * in a red circle ("99+" past 99; none at 0). A click opens Alarm ->
 * Live alarms. `over_video`: a disc with hard edges (ui_disc_button), for
 * the live view's corner; else a flat button for a bar. */
lv_obj_t *ui_bell(lv_obj_t *parent, int over_video);
void      ui_bell_open(void);           /* what a click does */

/* A modal question on top of everything: `on_yes(user)` if confirmed. */
void ui_confirm(const char *text, const char *yes, void (*on_yes)(void *), void *user);
/* The same for what cannot be undone (an erase, a reset): a red frame and
 * a red `yes`; Cancel has the focus. The text says what is lost and
 * what stops: no word is ever typed to confirm. */
void ui_confirm_danger(const char *text, const char *yes, void (*on_yes)(void *), void *user);

/* One popup at a time (context menu, question) on the top layer, closed by
 * a click outside it or by back. ui_popup_open returns the panel to fill,
 * `w` pixels wide at 100 % (scaled to the UI's size here, as ui_popup_sub's);
 * it is placed at `at` (kept on screen) or centred when `at` is NULL. */
lv_obj_t *ui_popup_open(const lv_point_t *at, int w);
void      ui_popup_place(const lv_point_t *at);    /* after it is filled */
/* A window with a form: a click outside it does not close it (and lose
 * what was typed); its Cancel or back does. */
void      ui_popup_modal(void);
void      ui_popup_close(void);
int       ui_popup_is_open(void);
/* The keyboard moves among `cont`'s clickable children with the arrows
 * (lv_gridnav with `ctrl`), starting at `first` (NULL: the first). */
void      ui_popup_focus(lv_obj_t *cont, lv_obj_t *first, lv_gridnav_ctrl_t ctrl);
/* A submenu: a second panel beside `item` (an item of the popup's panel),
 * filled by the caller; ui_popup_sub_place then places it and gives it
 * the keyboard, on `first` (NULL: its first item). Up and Down move in
 * it; back (Esc, Left, the right button) closes it before the popup. */
lv_obj_t *ui_popup_sub(lv_obj_t *item, int w);
void      ui_popup_sub_place(lv_obj_t *first);
void      ui_popup_sub_close(void);
int       ui_popup_sub_is_open(void);
/* `item` (of the popup's panel) opens a submenu: `open(item)` fills it
 * (ui_popup_sub, ui_popup_sub_place). A click, Enter or Right opens it at
 * once; the pointer resting on it VG_DURATION_SUBMENU_OPEN opens it too.
 * With a submenu open, the pointer on another item of the menu closes it
 * (or opens that item's) after VG_DURATION_SUBMENU_CLOSE, so a diagonal
 * path to the submenu across a neighbour keeps it: reaching the submenu
 * cancels that. The pointer outside both menus changes nothing. */
void      ui_popup_sub_item(lv_obj_t *item, void (*open)(lv_obj_t *item));
/* "<what> is not available yet": what a menu item or a card of a feature
 * vigil does not have yet (playback, PTZ, ...) opens. */
void      ui_not_yet(const char *what);
/* Also `o` in the popup's keyboard order (after what is there); focus
 * `o`. */
void      ui_popup_focus_add(lv_obj_t *o);
void      ui_popup_focus_obj(lv_obj_t *o);
/* The popup's keyboard group (a widget that adds itself, a calendar);
 * NULL: no popup. */
lv_group_t *ui_popup_group(void);

/* ---- the session (ui_session.c) ---------------------------------------------------- */

/* ui.login and ui.idle_logout, as they are now. */
void ui_session_config(int required, int idle_min);
void ui_session_init(void);
int  ui_login_required(void);
int  ui_logged_in(void);
const char *ui_session_user(void);
/* May the UI do what needs `perm` (UI_PERM_*; 0: any user) now? Always
 * with the on-screen login off. */
int  ui_allowed(unsigned perm);
/* fn(arg) now if allowed, else after a login that brings `perm`. */
void ui_with_perm(unsigned perm, void (*fn)(void *), void *arg);
void ui_login_open(void (*then)(void *), void *arg, unsigned perm);
/* End the session: back to the live view. `idle`: for want of use. */
void ui_logout(int idle);
/* Exit: Logout, Reboot, Shutdown, Cancel. */
void ui_exit_open(void);

/* The keyboard shortcuts (F1 or ?); open again: closed. */
void      ui_help_toggle(void);

/* Arrow keys go to this object (a gridnav container, a number field)
 * rather than moving the focus. */
#define UI_FLAG_ARROWS LV_OBJ_FLAG_USER_1
/* Make `o` a gridnav container that takes the arrows, its clickable
 * children the items; a pointer press on one makes it the keyboard's.
 * Call it after anything that handles LV_EVENT_DELETE is added to `o`
 * (an observer bound to it): see ui_app.c. */
void      ui_gridnav(lv_obj_t *o, lv_gridnav_ctrl_t ctrl);
/* Make `item` the gridnav container `cont`'s current item (marked
 * focused only while `cont` has the focus). */
void      ui_gridnav_focus(lv_obj_t *cont, lv_obj_t *item);
/* Not clickable, so not an item of a gridnav container (separators,
 * plain rows). */
void      ui_inert(lv_obj_t *o);

/* The pointer's position, or 0 when there is no pointer. */
int ui_pointer(lv_point_t *p);

/* Screens. */
lv_obj_t *ui_live_create(void);
/* The live view gone (its timers, quick playback, talk), for a new UI
 * size: ui_live_create makes it again. */
void      ui_live_destroy(void);
lv_group_t *ui_live_group(void);
/* A key on the live view with nothing over it: 1 when it was a shortcut
 * (started after the current input processing). */
int       ui_live_key(uint32_t key, unsigned mods);
/* The wheel over the live view: the tile under the pointer zoomed (ui_zoom.h); 1 when taken. */
int       ui_live_wheel(int steps);
void      ui_live_context_menu(const lv_point_t *at);
void      ui_live_event(const ui_event_t *ev);
/* An alarm's popup or message (model->alarms->next_note: the message
 * becomes a notification); acknowledge every alarm (F9). */
void      ui_live_alarm(const ui_alarm_note_t *n);
void      ui_live_alarm_ack(void);
void      ui_live_flush(void);          /* ui_app_flush */
void      ui_menu_open(void);
int       ui_menu_is(const ui_page_t *p);   /* `p` is the main menu */
void      ui_form_open(int sec, int item);  /* item -1: object section; n: new item */
/* A new item of array section `sec` at position `slot` (a camera on
 * channel slot + 1): the empty slots before it are kept empty. */
void      ui_form_open_slot(int sec, int slot);
void      ui_list_open(int sec);
/* The form of object section `sec` inside `parent` (a settings pane,
 * ui_settings.h): its widgets join `group`, Enter after the last text
 * field focuses `save_btn`, text fields use the on-screen keyboard `kb`.
 * The host saves, resets and frees it; deleting `parent` deletes its
 * widgets. */
typedef struct ui_form ui_form_t;
ui_form_t *ui_form_embed(lv_obj_t *parent, lv_group_t *group, lv_obj_t *save_btn, lv_obj_t *kb, int sec);
int        ui_form_embed_dirty(ui_form_t *f);
int        ui_form_embed_save(ui_form_t *f);       /* 0 saved; errors shown under the fields */
void       ui_form_embed_reset(ui_form_t *f);      /* the widgets show what is stored */
void       ui_form_embed_free(ui_form_t *f);
/* After another form of the same page saved (the store's generation
 * moved): this one's section unchanged, it saves over the new one. */
void       ui_form_embed_rebase(ui_form_t *f);
/* Field `key` not shown (kept and saved as it is): set on another page. */
void       ui_form_embed_hide(ui_form_t *f, const char *key);
void      ui_system_open(void);     /* Operation */
/* The firmware upgrade's screen over everything while vigild hands over
 * to sysupgrade (ui_set_fwup.c): kept up to date from the refresh, and
 * while it shows the UI takes no input. */
void      ui_fwup_tick(void);
int       ui_fwup_blocking(void);
void      ui_display_open(void);
/* PTZ (ui_ptz.c): the panel over channel `ch`'s picture on the live
 * screen `scr` (full screen: ui_live_ptz puts it so); `on_close` after it
 * closed. Closing stops whatever the camera was doing. ui_ptz_key and
 * ui_ptz_wheel return 1 for what they took. */
void        ui_ptz_open(lv_obj_t *scr, int ch, void (*on_close)(void));
/* The same panel for an analog camera: its UTC control (UI_PANEL_UTC)
 * or its Color (UI_PANEL_COLOR, saved when it closes). */
enum { UI_PANEL_PTZ, UI_PANEL_UTC, UI_PANEL_COLOR };
void        ui_ptz_open_kind(lv_obj_t *scr, int ch, int kind, void (*on_close)(void));
int         ui_ptz_kind(void);              /* UI_PANEL_*, -1: closed */
void        ui_ptz_close(void);
int         ui_ptz_is_open(void);
int         ui_ptz_channel(void);           /* -1: closed */
lv_group_t *ui_ptz_group(void);
int         ui_ptz_key(uint32_t key, unsigned mods);
void        ui_ptz_key_up(uint32_t key);
int         ui_ptz_wheel(int steps);
/* The live view's way in (context menu, P): channel `ch` full screen,
 * the panel over it, the grid back when it closes; asks for a login with
 * the ptz permission first when the on-screen login is on. */
void        ui_live_ptz(int ch);
/* The same for an analog camera's UTC Control and Color (ptz, cameras
 * permissions). */
void        ui_live_utc(int ch);
void        ui_live_color(int ch);

/* Every channel: state, stream on screen, codec, size, fps, recording,
 * events (System -> Channel info). */
void      ui_channel_info_open(void);
/* The live view's layouts (windows per page) the platform can show. */
int       ui_live_layout_offered(int layout);

/* What the live view draws over the video, as display.* has it: where
 * (UI_POS_*), how large (0 small .. 3 extra large) and on what
 * (ui_osd_bg_t, ui_theme.h). The live view follows a change at once. */
enum { UI_POS_OFF, UI_POS_TL, UI_POS_TC, UI_POS_TR, UI_POS_BL, UI_POS_BC, UI_POS_BR, UI_N_POS };
#define UI_N_SIZES 4
#define UI_N_BGS   3
typedef struct {
    int clock, clock_size, clock_bg;
    int name, name_size, name_bg;
    int name_auto;                  /* `name` bottom left, none where the camera draws its own */
    int icons, icons_bg;
    int rec, alarms;                /* REC, the events: shown in the icons' corner */
    int dividers;                   /* a line around each tile */
    int alert_frame;                /* a frame on a tile while its camera reports an event */
} ui_osd_t;
/* The values display.* takes, by index: positions (UI_POS_*), sizes,
 * backgrounds (ui_osd_bg_t). */
extern const char *const ui_pos_keys[UI_N_POS];
extern const char *const ui_size_keys[UI_N_SIZES];
extern const char *const ui_bg_keys[UI_N_BGS];
void ui_osd_get(ui_osd_t *o);

/* "CAM 3" or the camera's name: its title, where the title is the thing
 * shown (the tile's name, the Channels page). */
void ui_chan_title(int ch, char *buf, size_t cap);
/* "CAM3": how every other screen names a camera in words (menus, lists,
 * toasts, a row's camera), by its channel, whatever its title. */
void ui_chan_ref(int ch, char *buf, size_t cap);
/* "D01-Gate": where a channel's number and its camera's name are shown
 * together. A01 for an analog input, each kind counted from 1; "D01"
 * without a name (ui_chan_num: always). */
void ui_chan_num(int ch, char *buf, size_t cap);
void ui_chan_label(int ch, char *buf, size_t cap);

/* Where a channel is picked (cameras to search, back up, play, put in a
 * group), it is its number alone, "3": a ui_btn square as high as a
 * button, the same for "1" and "16", lit while chosen. Every channel
 * picker is made of these; a choice in words before them ("All") is a
 * plain ui_btn. */
lv_obj_t *ui_chan_btn(lv_obj_t *parent, int ch);
/* A channel's square shown for a channel with no camera yet, where
 * something is set up ahead of its camera: hollow, its number dimmed, the
 * same size, and lit as any other while chosen. */
void      ui_chan_btn_unset(lv_obj_t *b);
/* A channel's square that cannot be chosen here: what this page sets
 * needs a capability the channel lacks (an analog input has no camera
 * analytics, no talk, ...). Greyed; a click chooses nothing; the reason
 * (`why`, copied) shows under it while the pointer is on it or it has the
 * keyboard's focus, and on a click. */
void      ui_chan_btn_refuse(lv_obj_t *b, const char *why);
int       ui_chan_btn_refused(lv_obj_t *b);
/* Whether channel `ch` (0-based) lacks any of `need` (UI_CAP_*): 1 and
 * the reason, "CAM2: analog input, no camera analytics"; 0. */
int       ui_chan_lacks(int ch, unsigned need, char *why, size_t cap);
/* A short text under `anchor` on the top layer (a hint, a reason), until
 * ui_tip_hide or the anchor goes. */
void      ui_tip_show(lv_obj_t *anchor, const char *text);
void      ui_tip_hide(void);
/* A row of them to choose one from (`n` channels, 0-based, in `chans`),
 * after a choice in words, `first` ("All", "None"), when not NULL. The
 * choice counts as a drop-down's options would, `first` being 0:
 * `sel`, ui_chan_pick_get(), ui_chan_pick_set(). The row sends
 * LV_EVENT_VALUE_CHANGED when it changes, wraps when it is given a width,
 * and joins `grp` as one stop the arrows move along. */
lv_obj_t *ui_chan_pick(lv_obj_t *parent, lv_group_t *grp, const char *first, const int *chans, int n, int sel);
/* The channels of a ui_chan_pick row that lack `need` (UI_CAP_*) refused
 * (ui_chan_btn_refuse); a choice on one of them moves to the first
 * channel that has it. */
void      ui_chan_pick_need(lv_obj_t *row, int has_first, const int *chans, int n, unsigned need);
/* A choice in words (`text`: "All") after the channels of a ui_chan_pick
 * row made without `first`: its index is the channels' count. */
void      ui_chan_pick_add_last(lv_obj_t *row, const char *text);
int       ui_chan_pick_get(lv_obj_t *row);
void      ui_chan_pick_set(lv_obj_t *row, int sel);
/* A ui_chan_pick or ui_chan_multi row wider than the room its line has
 * (36 cameras on a 1280 wide screen) wrapped into it: called once the
 * line's other widgets are made. One that fits is left as it is. Returns
 * how much higher the row became, for a page that sizes what is under it. */
int       ui_chan_pick_fit(lv_obj_t *row);
/* The same row to tick any number of channels: each square on or off by
 * a click, `all` ("All"; NULL: none) after them ticks every one, or none
 * when every one was, and is lit while every one is. Bit i of `on`,
 * ui_chan_multi_get() and ui_chan_multi_set() is chans[i]. The row sends
 * LV_EVENT_VALUE_CHANGED when it changes. */
lv_obj_t *ui_chan_multi(lv_obj_t *parent, lv_group_t *grp, const int *chans, int n, uint64_t on, const char *all);
uint64_t  ui_chan_multi_get(lv_obj_t *row);
void      ui_chan_multi_set(lv_obj_t *row, uint64_t on);
/* What a channel is doing, in words ("Live", "Authentication error", ...). */
const char *ui_chan_status_word(const ui_chan_t *st);
/* Status `s` of channel `st` (its own or a stream's) as the screen says
 * it: an analog input never connects, its decoder chip's signal says
 * live or no video (where the chip cannot tell, its picture arriving
 * does); any other status, and an IP channel's, as it is. */
ui_ch_status_t ui_chan_signal_status(const ui_chan_t *st, ui_ch_status_t s);
/* The rule above applies to `s` of `st` (an analog input connecting,
 * without video or live). */
int ui_chan_by_signal(const ui_chan_t *st, ui_ch_status_t s);

/* BACKUP (ui_backup.c): search the recordings, back them up to a USB disk
 * or a share, follow the jobs. */
void      ui_vbackup_open(void);
/* ... at its Timelapse page, for channel `ch` (0-based) from..to (Unix
 * seconds). */
void      ui_vbackup_lapse(int ch, long long from, long long to);
/* Back up the last `minutes` of channel `ch` (0-based) to the first
 * destination that is not the recording disk: the job's id, or -1 (a
 * toast says why). */
int       ui_vbackup_quick(int ch, int minutes);
/* ... [from_us, to_us) (UTC microseconds) of its `stream` (0 main, 1 sub):
 * PLAYBACK's In..Out, an event's from the AI page; `what` names the part
 * in the toasts ("around the event"; NULL: the times). */
int       ui_vbackup_range(int ch, int stream, unsigned long long from_us, unsigned long long to_us, const char *what);

/* Channels: the cameras found on the network and the channels, in two
 * panes (ui_channels.c); what "Channels" and CAMERA open. */
void ui_channels_open(void);
/* ... opened for channel `ch` (0-based; an empty tile's "+"): its row
 * marked and in view, Add and Manual add putting a camera there. */
void ui_channels_open_at(int ch);
/* The same, and over it the window a camera is added in by hand, for
 * channel `ch` (0-based): the live view's "+". */
void ui_channels_add_at(int ch);

/* A camera's settings as the model shows them (cameras[] keys; the
 * password "***"). */
typedef struct {
    char protocol[12], host[128], user[64], pass[128], stream[8];
    char path[256], sub_path[256], onvif_path[96], transport[8];
    int  port, channel, onvif_port;
} ui_cam_fields_t;

/* ... read back into the add window's fields (ui_cam_url.c): 0, or -1
 * when the window cannot show the camera (capture, a NETIP or Dahua
 * camera whose main stream is its sub-stream): the camera form edits it. */
int ui_manual_from_fields(const ui_cam_fields_t *f, ui_manual_t *m);

/* The makers' default RTSP paths, to fill the window's two (ui_cam_url.c). */
typedef struct {
    const char *name, *main, *sub;
} ui_rtsp_tpl_t;
const ui_rtsp_tpl_t *ui_rtsp_tpl(int i);                /* NULL past the last */
int  ui_rtsp_tpl_channels(int i);                       /* its paths name the device's channel */
void ui_rtsp_tpl_path(const char *tpl, int ch, char *out, size_t cap);
/* Whose paths these are (the channel, from 1, into *ch), or -1. */
int  ui_rtsp_tpl_find(const char *main_path, const char *sub_path, int *ch);

#endif /* UI_APP_H */
