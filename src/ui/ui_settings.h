/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_settings.h — the management pages' screen: a classic NVR settings
 * layout, and the widgets its sub-pages are made of.
 *
 *   +-------------------------------------------------------------------+
 *   | < Back   Network                         Cancel  Save    14:32:05 |
 *   +--------------+----------------------------------------------------+
 *   | > Ethernet   |  the sub-page: a form from the schema, or widgets  |
 *   |   Wi-Fi      |  of its own (a grid, a disk table, ...)            |
 *   |   LTE        |                                                    |
 *   |   ...        |                                                    |
 *   +--------------+----------------------------------------------------+
 *
 * The left pane lists the sub-pages (icon and label), the current one
 * highlighted; the arrows move in it, Enter opens one. The right pane is
 * the sub-page. Save and Cancel in the header belong to the sub-page
 * shown (hidden when it has nothing to save); leaving a sub-page, or the
 * screen, with unsaved changes asks first. The keyboard's order: Back,
 * the list, the sub-page, Cancel, Save.
 */
#ifndef UI_SETTINGS_H
#define UI_SETTINGS_H

#include <stdint.h>

#include "lvgl.h"
#include "ui_app.h"

typedef struct ui_set ui_set_t;

typedef struct {
    const char           *label;    /* English, marked N_(): translated where it is shown */
    const lv_image_dsc_t *icon;
    /* Build the sub-page into `pane`; returns its state (passed to the
     * others), or NULL. Widgets that take the keyboard join
     * ui_set_group(s) in reading order. */
    void *(*open)(ui_set_t *s, lv_obj_t *pane);
    int   (*dirty)(void *st);       /* NULL: never */
    int   (*save)(void *st);        /* NULL: no Save; 0 saved */
    void  (*cancel)(void *st);      /* back to what is stored */
    void  (*close)(void *st);       /* free it (the widgets go with the pane) */
} ui_set_item_t;

/* Open the screen `title` with `n` sub-pages, showing `first`. The items
 * must outlive the screen (static tables). */
void ui_settings_open(const char *title, const ui_set_item_t *items, int n, int first);
/* The same in a window over the page shown (ui_page_push_win); `head`
 * adds to its header, after the title, `under` below its list of sub-pages
 * (ui_set_under_nav), before the first is built (NULL: nothing). NULL: not
 * opened. */
ui_set_t *ui_settings_open_win(const char *title, const ui_set_item_t *items, int n, int first,
                               void (*head)(ui_set_t *s, lv_obj_t *box), void (*under)(ui_set_t *s));
/* Room under the list of a window's sub-pages, there whichever is shown;
 * the list as wide as `w` (before the UI's scale) where the sub-pages
 * leave it that. */
lv_obj_t *ui_set_under_nav(ui_set_t *s, int32_t w);
/* The sub-page's room, in pixels, its padding left out. */
void ui_set_pane_size(ui_set_t *s, int32_t *w, int32_t *h);
/* Do `go(user)`, asking first when the sub-page shown has changes (which
 * are then dropped). */
void ui_set_ask(ui_set_t *s, void (*go)(void *user), void *user);
/* Two columns in `pane`, side by side, for sections (ui_set_section):
 * their rows' labels narrower (until the next sub-page). */
void ui_set_columns(lv_obj_t *pane, lv_obj_t *col[2]);

/* The management row's screens (ui_set_*.c). `first`: the sub-page. */
void ui_network_open(int first);
/* Network > P2P (ui_set_p2p.c): the Camex networks joined. */
void *ui_p2p_open(ui_set_t *s, lv_obj_t *pane);
/* Network > Plugins (ui_set_plugins.c): there while a plugin is. */
const char *ui_plugins_lang(void);      /* the menus' language, for the plugins' own texts */
void *ui_plugins_open(ui_set_t *s, lv_obj_t *pane);
int   ui_plugins_dirty(void *st);
int   ui_plugins_save(void *st);
void  ui_plugins_cancel(void *st);
void  ui_plugins_close(void *st);
void *ui_rtmp_open(ui_set_t *s, lv_obj_t *pane);
void  ui_rtmp_close(void *st);
void  ui_p2p_close(void *st);
void ui_storage_open(int first);
void ui_sysset_open(int first);
void ui_account_open(int first);
/* The configuration (ui_set_backup.c): export, import, factory reset,
 * entries of Operation (ui_system.c), each checking the system and users
 * permissions itself. ui_backup_open: Operation on one of them. */
enum { UI_BACKUP_EXPORT, UI_BACKUP_IMPORT, UI_BACKUP_RESET };
void  ui_backup_open(int first);
void *ui_cfg_export_open(ui_set_t *s, lv_obj_t *pane);
void  ui_cfg_export_close(void *st);
void *ui_cfg_import_open(ui_set_t *s, lv_obj_t *pane);
void  ui_cfg_import_close(void *st);
void *ui_cfg_reset_open(ui_set_t *s, lv_obj_t *pane);
void  ui_cfg_reset_close(void *st);
/* Events (ui_alarm.c): Live alarms, Camera events, Recorder events,
 * System alarms, Actions. Needs the live permission; saving the rules,
 * system. */
enum { UI_ALARM_LIVE, UI_ALARM_CAMERAS, UI_ALARM_RECORDER, UI_ALARM_SYSTEM, UI_ALARM_ACTIONS };
void ui_alarm_open(int first);
/* Recorder events' Plate models section, under its rules (ui_set_models.c);
 * NULL when this build has none. */
void *ui_models_open(ui_set_t *s, lv_obj_t *pane);
void  ui_models_close(void *st);

/* AI (ui_ai.c): searching and looking back: Event search, Day summary,
 * Licence plates, Heatmap, Activity, Face search. Needs playback. ui_ai_viewer_open: a
 * detection's pictures are shown larger now (the tests'). ui_ai_heat_area:
 * where the Heatmap's picture is on the screen (the tests'), 0, or -1 when
 * it is not shown. */
enum { UI_AI_SEARCH, UI_AI_SUMMARY, UI_AI_PLATES, UI_AI_HEATMAP, UI_AI_ACTIVITY, UI_AI_FACES };
void ui_ai_open(int first);
/* Lost things' picture and day on the screen (tests): 0, or -1 not shown. */
int  ui_ai_lost_areas(lv_area_t *pic, lv_area_t *bar);
int  ui_ai_viewer_open(void);
int  ui_ai_heat_area(lv_area_t *out);
/* Event search's area window is open (the tests'). */
int  ui_ai_area_open(void);
/* The same window for another page: channel `ch`'s picture, `init` drawn
 * (NULL: none yet); OK calls done(user, the box) after it closes, Cancel
 * nothing. */
void ui_ai_area_pick(int ch, const ui_ai_area_t *init, const char *title, const char *hint,
                     void (*done)(void *user, const ui_ai_area_t *a), void *user);

/* IPC Settings (ui_camset.c), a window: channel `ch`'s (0-based; -1: the
 * first camera's) own settings, read from the camera and written to it,
 * its log, reboot and versions; `first` the sub-page. Another camera is
 * chosen in its header. Saving needs the cameras permission. */
enum {
    UI_CAMSET_ENCODING, UI_CAMSET_LIGHT, UI_CAMSET_IMAGE, UI_CAMSET_OSD, UI_CAMSET_MASKS,
    UI_CAMSET_ROI, UI_CAMSET_DETECTION, UI_CAMSET_MAINT, UI_CAMSET_INFO,
    UI_CAMSET_N
};
void ui_camset_open(int ch, int first);

/* The camera settings' Detection (ui_detect.c): channel `ch`'s own
 * detection, as a settings sub-page. ui_det_picture_area: where its
 * picture is on the screen (the tests'), 0, or -1 when it is not shown. */
void *ui_det_open(ui_set_t *s, lv_obj_t *pane, int ch);
int   ui_det_dirty(void *st);
int   ui_det_save(void *st);
void  ui_det_cancel(void *st);
void  ui_det_close(void *st);
int   ui_det_picture_area(lv_area_t *out);

/* Display (ui_set_display.c; ui_display_open in ui_app.h: Output first). */
enum { UI_DISPLAY_OUTPUT, UI_DISPLAY_OSD, UI_DISPLAY_AI, UI_DISPLAY_VIEWS };
void ui_display_open_at(int first);
/* Its Views (ui_set_views.c): splits of the user's own. ui_views_new: that
 * page with a new one. ui_views_canvas: where its small screen is (the
 * tests'), 0, or -1 when it is not shown. */
extern const ui_set_item_t ui_views_item;
void ui_views_new(void);
int  ui_views_canvas(lv_area_t *a);

/* Storage's sub-pages, for the context menu's Record. */
enum { UI_STORAGE_BASIC, UI_STORAGE_SCHEDULE, UI_STORAGE_REC_MODE, UI_STORAGE_DISKS, UI_STORAGE_RAID, UI_STORAGE_GROUPS,
       UI_STORAGE_QUOTA, UI_STORAGE_MAINT, UI_STORAGE_NAS };

/* Storage > Disk Maintenance (ui_set_maint.c): SMART and the surface
 * scan. ui_maint_scan_line: while a scan runs, a line about it (and its
 * disk) for the Disk Manager; 1, else 0. */
void *ui_maint_open(ui_set_t *s, lv_obj_t *pane);
void  ui_maint_close(void *st);
/* The disk (sda) the page opens on next, at its SMART: Disk Manager's
 * Health leads there. */
void  ui_maint_select(const char *disk);
int   ui_maint_scan_line(char *out, size_t cap, char *disk, size_t dcap);

/* Storage > RAID (ui_set_raid.c): the arrays, replacing a disk, a new array. */
void *ui_raid_open(ui_set_t *s, lv_obj_t *pane);
void  ui_raid_close(void *st);

/* Operation > Status (ui_status.c): a tile per part of the box, each
 * with its figures and a graph of the last 10 minutes. */
void *ui_status_open(ui_set_t *s, lv_obj_t *pane);
void  ui_status_close(void *st);

/* Operation > Mode (ui_set_mode.c): the recorder's channel mode, applied
 * with a reboot. */
void *ui_mode_open(ui_set_t *s, lv_obj_t *pane);
void  ui_mode_close(void *st);

/* Operation > Upgrade (ui_set_fwup.c): the firmware upgrade. */
void *ui_fwup_open(ui_set_t *s, lv_obj_t *pane);
void  ui_fwup_close(void *st);
/* Operation, on entry `first`. */
enum {
    UI_OPERATION_STATUS, UI_OPERATION_BITRATE, UI_OPERATION_UPGRADE, UI_OPERATION_MAINT,
    UI_OPERATION_MODE,
    UI_OPERATION_EXPORT, UI_OPERATION_IMPORT, UI_OPERATION_RESET,
    UI_OPERATION_LOGS,
};
void  ui_operation_open(int first);

lv_group_t *ui_set_group(ui_set_t *s);
lv_obj_t   *ui_set_save_btn(ui_set_t *s);
lv_obj_t   *ui_set_kb(ui_set_t *s);
/* From open(): this sub-page has nothing to save now (no adapter, read
 * only): Save and Cancel are not shown. */
void        ui_set_hide_actions(ui_set_t *s);
/* Rebuild the sub-page shown (after a change it cannot show in place). */
void        ui_set_reopen(ui_set_t *s);
/* The same once the current event is handled (from a widget of the
 * sub-page, which goes with it). Its changes are dropped: ui_set_ask. */
void        ui_set_reopen_later(ui_set_t *s);
/* Show sub-page `i` once the current event is handled (from a widget of
 * the sub-page shown, which goes with it). */
void        ui_set_goto(ui_set_t *s, int i);

/* Section `key` of the model's settings, or -1. */
/* A camera's picture to draw on (ui_areas.c), 16:9 and as large as the
 * sub-page has room for, `beside` px left at its side; polled until it is
 * there. ui_campic_area: where the picture itself is on the screen. */
typedef struct {
    lv_obj_t      *pic, *img, *none;
    lv_image_dsc_t dsc;
    int            ch, have, w, h;
    lv_area_t      in;                  /* the picture inside `pic` */
} ui_campic_t;
void ui_campic_make(ui_campic_t *c, ui_set_t *s, lv_obj_t *parent, int ch, int beside);
void ui_campic_size(ui_campic_t *c, ui_set_t *s, int beside);
void ui_campic_poll(ui_campic_t *c);
void ui_campic_area(const ui_campic_t *c, lv_area_t *a);
void ui_campic_drop(void);
void ui_draw_dot(lv_layer_t *layer, lv_point_t p, int r, lv_color_t fill, lv_color_t border);
void ui_draw_tag(lv_layer_t *layer, lv_point_t p, const char *t, lv_color_t c);

/* Rectangles on it, `v` edited in place, as `c` allows: the camera's
 * privacy masks (`mask`) or its regions of interest. ui_areas_picture:
 * the picture's place (the tests'): 0, 1 while the picture is awaited,
 * -1 when it is not shown. */
typedef struct ui_areas ui_areas_t;
ui_areas_t *ui_areas_open(ui_set_t *s, lv_obj_t *pane, int ch, const ui_cs_areas_caps_t *c, ui_cs_areas_t *v, int mask);
void ui_areas_close(ui_areas_t *e);
int  ui_areas_picture(lv_area_t *out);

int ui_set_section_index(const char *key);
/* A form of the object section `key` inside `parent` (NULL if none). */
ui_form_t *ui_set_form(ui_set_t *s, lv_obj_t *parent, const char *key);

/* ---- channels, where something is set up per channel ---------------------------------
 * A schedule, a disk group, a quota or an alarm rule can be set up before
 * the channel's camera is added: those pages offer every channel the
 * platform has, the ones without a camera yet dimmed (ui_chan_btn_unset)
 * but chosen like the others. Pages for what only a camera has (live
 * view, playback, PTZ, the camera's own settings) list its cameras. */

/* The channels, 0-based, into `chans` (at most `max`): every one the
 * platform has, and any further one that has a camera. Their count.
 * `has_cam` (may be NULL): bit c set where channel c has a camera (a
 * URL in cameras[]). */
int ui_set_channels(int *chans, int max, uint64_t *has_cam);
/* Channel `ch`'s square (ui_chan_btn), dimmed without a camera, refused
 * (greyed, not chosen, the reason on hover and focus) when it lacks a
 * capability of `need` (UI_CAP_*, ui_chan_lacks: an analog input for
 * what only an IP camera has). `need` 0: every channel. */
lv_obj_t *ui_set_chan_btn(lv_obj_t *parent, int ch, uint64_t has_cam, unsigned need);
/* ui_chan_pick of every channel (ui_set_channels), joined to the page's
 * group: choice i is channel i - 1 after `first`, channel i without;
 * those lacking `need` refused as above. */
lv_obj_t *ui_set_chan_pick(ui_set_t *s, lv_obj_t *parent, const char *first, int sel, unsigned need);
/* ui_chan_multi of every channel (ui_set_channels: bit c of `on` is
 * channel c), those without a camera dimmed, `all` after them, joined to
 * `grp` (a page's, ui_set_group; a window's, ui_popup_group). */
lv_obj_t *ui_set_chan_multi(lv_group_t *grp, lv_obj_t *parent, uint64_t on, const char *all);

/* ---- building blocks for the sub-pages ---------------------------------------------- */

/* A titled group of rows (a panel); returns the panel to add rows to. */
lv_obj_t *ui_set_section(lv_obj_t *pane, const char *title);
/* A row: a label on the left (LABEL_W), the returned box on the right for
 * the widgets. `help` (may be NULL) goes under them. */
lv_obj_t *ui_set_row(lv_obj_t *sect, const char *label, const char *help);
/* A line of text (wrapped), in `color` (UI_C(TEXT2), UI_C(WARN), ...). */
lv_obj_t *ui_set_note(lv_obj_t *parent, const char *text, lv_color_t color);
/* A table's "nothing here yet" line under its header row: kept off the
 * header's line and in line with the columns. */
lv_obj_t *ui_set_empty(lv_obj_t *table, const char *text);
/* "label   value" read-only rows; returns the value label. */
lv_obj_t *ui_set_info(lv_obj_t *sect, const char *label, const char *value);

/* Widgets that join the screen's group. A text field opens the
 * on-screen keyboard when clicked by a mouse user; Enter goes to the
 * next one. `w`: pixels at 100 %, scaled to the UI's size here
 * (ui_scale.h); 0: the row's width. */
lv_obj_t *ui_set_text(ui_set_t *s, lv_obj_t *box, const char *value, int max_len, int w);
lv_obj_t *ui_set_password(ui_set_t *s, lv_obj_t *box, int max_len, int w);
/* A number: - [ n ] + within min..max (Up/Down step it). */
lv_obj_t *ui_set_number(ui_set_t *s, lv_obj_t *box, int value, int min, int max);
int       ui_set_number_get(lv_obj_t *ta);
/* A slider, its value beside it; lv_slider_get_value() reads it. */
lv_obj_t *ui_set_slider(ui_set_t *s, lv_obj_t *box, int value, int min, int max);
lv_obj_t *ui_set_switch(ui_set_t *s, lv_obj_t *box, int on);
/* The width of a column of names (VG_FONT_SM_LV): `w` px (at 100 %), more
 * when one of the `n` names is longer in the language used. */
int32_t   ui_names_width(int w, const char *const *names, size_t n);
/* Drop-down `d` made wider when its longest option would run under the
 * arrow: other languages' words are longer. */
void      ui_dropdown_fit(lv_obj_t *d);
/* A drop-down of '\n'-separated `options`, `sel` selected; `w` px (at
 * 100 %), or as wide as its options take. */
lv_obj_t *ui_set_dropdown(ui_set_t *s, lv_obj_t *box, const char *options, int sel, int w);
lv_obj_t *ui_set_button(ui_set_t *s, lv_obj_t *box, const char *symbol, const char *text);
/* A row of widgets side by side (inside a row's box). */
lv_obj_t *ui_set_hbox(lv_obj_t *parent);

/* Follow job `id` (ui_mgmt_t.job) and call `done(user, ok, msg)` once it
 * ends; `label` (may be NULL) shows how it goes meanwhile. Cancelled when
 * `label` is deleted (or the screen closes). */
void ui_set_follow_job(ui_set_t *s, int id, lv_obj_t *label, void (*done)(void *user, int ok, const char *msg),
                       void *user);

/* "12.3 GB", "512 MB" */
void ui_set_size_text(unsigned long long bytes, char *out, size_t cap);
/* "2026-11-26 14:32" in the UI's date format, "" for 0. */
void ui_set_time_text(long long t, char *out, size_t cap);

#endif /* UI_SETTINGS_H */
