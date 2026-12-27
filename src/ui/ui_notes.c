/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_notes.c — the notifications and the bell (see ui_app.h).
 *
 * What happens without being asked for (a camera off the screen going
 * offline, recording trouble, a channel that cannot run, an alarm's
 * message, a plate read) used to be a toast in the middle of the screen,
 * over whatever the user was doing. It is a line in a list now, which
 * Events -> Live alarms shows, and a number on the bell: in the main
 * menu's top bar, in the live view's bar, and in a corner of the live
 * view while it is not 0. In memory only: the logs keep what lasts. */
#include <stdio.h>
#include <string.h>

#include "icons.h"
#include "ui_app.h"
#include "ui_i18n.h"
#include "ui_settings.h"
#include "ui_theme.h"

#define BADGE_D UI_PX(20)          /* the red circle across */

static ui_note_t g_notes[UI_NOTES_MAX];    /* [0] the newest */
static int       g_n;
static unsigned  g_gen;
static int       g_alarms_waiting;
lv_subject_t     ui_subj_bell;

void ui_notes_init(void)
{
    static int done;
    if (done) return;
    done = 1;
    lv_subject_init_int(&ui_subj_bell, 0);
}

static void bell_set(void)
{
    int n = g_alarms_waiting + ui_notes_unread();
    if (n != lv_subject_get_int(&ui_subj_bell)) lv_subject_set_int(&ui_subj_bell, n);
}

void ui_bell_sync(void)
{
    const ui_alarms_t *al = ui_model() ? ui_model()->alarms : NULL;
    int waiting = 0;
    if (al) {
        static ui_alarm_t l[UI_ALARMS_MAX];
        int n = al->list(l, UI_ALARMS_MAX);
        for (int i = 0; i < n; ++i) waiting += l[i].armed && !l[i].acked;
    }
    g_alarms_waiting = waiting;
    bell_set();
}

void ui_note(ui_note_sev_t sev, const char *who, const char *key, const char *text)
{
    uint32_t now = lv_tick_get();
    int at = -1;
    for (int i = 0; key && key[0] && i < g_n; ++i)
        if (!strcmp(g_notes[i].key, key) && lv_tick_elaps(g_notes[i].tick) < VG_DURATION_TOAST) {
            at = i;
            break;
        }
    if (at < 0) at = g_n < UI_NOTES_MAX ? g_n++ : UI_NOTES_MAX - 1;     /* the oldest goes */
    memmove(&g_notes[1], &g_notes[0], sizeof g_notes[0] * (size_t)at);
    ui_note_t *n = &g_notes[0];
    memset(n, 0, sizeof *n);
    n->time = ui_model() && ui_model()->now ? (long long)ui_model()->now() : 0;
    n->tick = now;
    n->sev = sev;
    snprintf(n->who, sizeof n->who, "%s", who && who[0] ? who : _("Recorder"));
    snprintf(n->key, sizeof n->key, "%s", key ? key : "");
    snprintf(n->text, sizeof n->text, "%s", text);
    ++g_gen;
    bell_set();
}

int ui_notes_count(void) { return g_n; }
const ui_note_t *ui_note_at(int i) { return i >= 0 && i < g_n ? &g_notes[i] : NULL; }
unsigned ui_notes_gen(void) { return g_gen; }

int ui_notes_unread(void)
{
    int k = 0;
    for (int i = 0; i < g_n; ++i) k += !g_notes[i].read && (g_notes[i].sev == UI_NOTE_WARN || g_notes[i].sev == UI_NOTE_BAD);
    return k;
}

void ui_notes_read_all(void)
{
    int changed = 0;
    for (int i = 0; i < g_n; ++i) {
        changed |= !g_notes[i].read;
        g_notes[i].read = 1;
    }
    if (!changed) return;
    ++g_gen;
    bell_set();
}

void ui_notes_clear(void)
{
    if (!g_n) return;
    g_n = 0;
    ++g_gen;
    bell_set();
}

/* ---- the bell ------------------------------------------------------------------------------ */

static void open_now(void *u)
{
    (void)u;
    ui_alarm_open(UI_ALARM_LIVE);
}

void ui_bell_open(void) { ui_with_perm(UI_PERM_LIVE, open_now, NULL); }

static void bell_cb(lv_event_t *e)
{
    (void)e;
    ui_bell_open();
}

/* The badge's children: the left disc, a bar and the right disc (a pill
 * as wide as "99+" needs), the number. */
enum { B_LEFT, B_BAR, B_RIGHT, B_TEXT };

static void badge_cb(lv_observer_t *o, lv_subject_t *s)
{
    lv_obj_t *badge = lv_observer_get_target_obj(o);
    int n = lv_subject_get_int(s);
    if (n <= 0) {
        lv_obj_add_flag(badge, LV_OBJ_FLAG_HIDDEN);
        lv_obj_refresh_ext_draw_size(lv_obj_get_parent(badge));
        return;
    }
    char t[8];
    snprintf(t, sizeof t, n > 99 ? "99+" : "%d", n);
    lv_obj_t *l = lv_obj_get_child(badge, B_TEXT);
    lv_label_set_text(l, t);
    lv_obj_update_layout(l);
    int w = LV_MAX(BADGE_D, lv_obj_get_width(l) + UI_PX(8));
    lv_obj_set_width(badge, w);
    lv_obj_set_width(lv_obj_get_child(badge, B_BAR), w - BADGE_D);
    lv_obj_align(badge, LV_ALIGN_BOTTOM_RIGHT, w - BADGE_D + BADGE_D / 3, BADGE_D / 4);
    lv_obj_remove_flag(badge, LV_OBJ_FLAG_HIDDEN);
    lv_obj_refresh_ext_draw_size(lv_obj_get_parent(badge));
}

/* The badge stands out of the button to the right (and less below): drawn
 * there too (LVGL clips an object's children to it and its extra draw
 * size), and no further, or the bar's bell below the screen would reach
 * into it. */
static void badge_room_cb(lv_event_t *e)
{
    lv_obj_t *badge = lv_event_get_user_data(e);
    if (!lv_obj_has_flag(badge, LV_OBJ_FLAG_HIDDEN))
        lv_event_set_ext_draw_size(e, lv_obj_get_width(badge) - BADGE_D + BADGE_D / 3 + 1);
}

lv_obj_t *ui_bell(lv_obj_t *parent, int over_video)
{
    lv_obj_t *b;
    if (over_video) {
        b = ui_disc_button(parent, VG_SIZE_BUTTON);
    } else {
        b = lv_button_create(parent);
        lv_obj_remove_style_all(b);
        lv_obj_add_style(b, &ui_st_btn, 0);
        lv_obj_add_style(b, &ui_st_btn_hover, LV_STATE_HOVERED);
        lv_obj_add_style(b, &ui_st_btn_pressed, LV_STATE_PRESSED);
        lv_obj_add_style(b, &ui_st_focus, LV_STATE_FOCUSED);
        lv_obj_set_style_pad_all(b, 0, 0);
        lv_obj_set_size(b, VG_SIZE_BUTTON, VG_SIZE_BUTTON);
        lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
    }
    lv_obj_add_flag(b, LV_OBJ_FLAG_OVERFLOW_VISIBLE);
    lv_obj_t *i = ui_icon(b, &ui_icon_bell, VG_COLOR_TEXT);
    lv_obj_center(i);
    /* The red circle over the bell's bottom right corner, a little past
     * it: hard edges (it may stand over the video), the number on it. */
    lv_obj_t *badge = lv_obj_create(b);
    ui_plain(badge);
    ui_inert(badge);
    lv_obj_add_flag(badge, LV_OBJ_FLAG_OVERFLOW_VISIBLE);
    lv_obj_set_size(badge, BADGE_D, BADGE_D);
    lv_obj_align(ui_disc(badge, BADGE_D, VG_COLOR_BAD), LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_t *bar = lv_obj_create(badge);
    ui_plain(bar);
    ui_inert(bar);
    lv_obj_set_size(bar, 0, BADGE_D);
    lv_obj_set_style_bg_color(bar, UI_C(BAD), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_align(bar, LV_ALIGN_LEFT_MID, BADGE_D / 2, 0);
    lv_obj_align(ui_disc(badge, BADGE_D, VG_COLOR_BAD), LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_t *l = ui_label(badge, "", VG_FONT_SM_LV, lv_color_white());
    lv_obj_center(l);
    lv_obj_add_event_cb(b, badge_room_cb, LV_EVENT_REFR_EXT_DRAW_SIZE, badge);
    lv_subject_add_observer_obj(&ui_subj_bell, badge_cb, badge, NULL);
    lv_obj_add_event_cb(b, bell_cb, LV_EVENT_CLICKED, NULL);
    return b;
}
