/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_menu.c — the main menu.
 *
 *   top bar      vigil and the role; the clock, LIVE (back to the live
 *                view), the bell (the alarms and notifications: ui_notes.c),
 *                the account (not there yet: shown muted)
 *   cards        the functions, 3 x 2 on 1280x720: a large icon, an
 *                upper-case title, a line or two of what it is for;
 *                at a smaller UI size (ui_scale.h), smaller, in the
 *                middle of the screen
 *   MANAGEMENT   the settings: a button per section of the schema (a new
 *                section shows up here by itself), System, Account
 *
 * Every function card leads somewhere now; the cards of functions a build
 * lacks say so (ui_not_yet).
 * are there and say so (ui_not_yet), so the menu has its final shape. The
 * cards and the management row are gridnav containers for the keyboard;
 * Tab goes from one to the other, to LIVE and the bell.
 */
#include <ctype.h>
#include <stdio.h>
#include <string.h>

#include "icons.h"
#include "ui_app.h"
#include "ui_i18n.h"
#include "ui_play.h"
#include "ui_settings.h"
#include "ui_theme.h"

#define GAP      VG_SPACE_XL
#define BAR_H    VG_SIZE_PAGE_HEADER
#define MGMT_T   UI_PX(36)      /* MANAGEMENT's line, to the row under it */
#define BOTTOM   UI_PX(92)      /* below the row */

enum { FN_PLAYBACK, FN_AI, FN_ALARM, FN_OPERATION, FN_BACKUP, FN_DISPLAY, FN_CAMERA, FN_NETWORK, FN_STORAGE,
       FN_SYSTEM, FN_ACCOUNT };

typedef struct {
    const lv_image_dsc_t *icon;
    uint32_t              color;
    const char           *title, *text, *later;     /* later: not there yet, its name */
    int                   fn;
} card_t;

static const card_t k_cards[] = {
    { &ui_icon_playback, VG_COLOR_ICON_PLAYBACK, N_("PLAYBACK"), N_("View, search and play recorded video."), NULL,
      FN_PLAYBACK },
    { &ui_icon_ai, VG_COLOR_ICON_AI, N_("AI"), N_("View, search and play back smart events."), NULL, FN_AI },
    { &ui_icon_alarm, VG_COLOR_ICON_ALARM, N_("EVENTS"), N_("Live alarms, camera, recorder and system events."), NULL,
      FN_ALARM },
    { &ui_icon_operation, VG_COLOR_ICON_OPERATION, N_("OPERATION"),
      N_("System information; update, configuration import and export."), NULL, FN_OPERATION },
    { &ui_icon_backup, VG_COLOR_ICON_BACKUP, N_("BACKUP"), N_("Search and back up video files."), NULL, FN_BACKUP },
    { &ui_icon_display, VG_COLOR_ICON_DISPLAY, N_("DISPLAY"), N_("Display settings and OSD."), NULL,
      FN_DISPLAY },
};

static void open_now(void *arg)
{
    int fn = (int)(intptr_t)arg;
    if (fn == FN_CAMERA) {
        ui_channels_open();
    } else if (fn == FN_NETWORK) {
        ui_network_open(0);
    } else if (fn == FN_STORAGE) {
        ui_storage_open(UI_STORAGE_BASIC);
    } else if (fn == FN_SYSTEM) {
        ui_sysset_open(0);
    } else if (fn == FN_ACCOUNT) {
        ui_account_open(0);
    } else if (fn == FN_OPERATION) {
        ui_system_open();
    } else if (fn == FN_DISPLAY) {
        ui_display_open();
    } else if (fn == FN_BACKUP) {
        ui_vbackup_open();
    } else if (fn == FN_ALARM) {
        ui_alarm_open(UI_ALARM_LIVE);
    } else if (fn == FN_AI) {
        ui_ai_open(UI_AI_SEARCH);
    }
}

/* What each needs with the on-screen login on (users.h's permissions). */
static unsigned perm_of(int fn)
{
    switch (fn) {
    case FN_CAMERA:  return UI_PERM_CAMERAS;
    case FN_NETWORK: return UI_PERM_NETWORK;
    case FN_STORAGE: return UI_PERM_STORAGE;
    case FN_ACCOUNT: return UI_PERM_USERS;
    case FN_BACKUP:  return UI_PERM_BACKUP;
    /* What goes off is for whoever watches the screen; changing what it
     * does asks for system on Save (ui_alarm.c). */
    case FN_ALARM:   return UI_PERM_LIVE;
    /* The detections found again are the recordings'; changing what a
     * camera detects asks for cameras on Save (ui_ai.c). */
    case FN_AI:      return UI_PERM_PLAYBACK;
    default:         return UI_PERM_SYSTEM;     /* System, Operation, Display */
    }
}

static void open_fn(int fn, const char *later)
{
    if (fn == FN_PLAYBACK && !later && ui_play_source()) {
        ui_play_open(-1, 0);                /* asks for the playback permission itself */
        return;
    }
    if (later || fn == FN_PLAYBACK) {
        ui_not_yet(later ? later : _("Playback"));
        return;
    }
    ui_with_perm(perm_of(fn), open_now, (void *)(intptr_t)fn);
}

static void card_cb(lv_event_t *e)
{
    const card_t *c = lv_event_get_user_data(e);
    open_fn(c->fn, c->later);
}

static void live_cb(lv_event_t *e)
{
    (void)e;
    ui_app_back();
}

/* A clickable surface with the card look: hover and focus per the tokens. */
static lv_obj_t *surface(lv_obj_t *parent)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_remove_style_all(b);
    lv_obj_set_style_bg_color(b, UI_C(CARD), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(b, VG_RADIUS_MD, 0);
    lv_obj_set_style_border_color(b, UI_C(LINE), 0);
    lv_obj_set_style_border_width(b, 1, 0);
    lv_obj_set_style_bg_color(b, UI_C(CARD_HOVER), LV_STATE_HOVERED);
    lv_obj_set_style_border_color(b, UI_C(ACCENT), LV_STATE_HOVERED);
    lv_obj_add_style(b, &ui_st_btn_pressed, LV_STATE_PRESSED);
    lv_obj_add_style(b, &ui_st_focus, LV_STATE_FOCUSED);
    lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
    return b;
}

/* Whether a card's title is wider than its text's room, in the language
 * in use: the cards' spacing gives way then, on all of them alike. */
static int cards_tight(int w)
{
    for (size_t i = 0; i < sizeof k_cards / sizeof k_cards[0]; ++i) {
        lv_point_t sz;
        lv_text_get_size(&sz, _(k_cards[i].title), VG_FONT_LG_LV, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        if (sz.x > w - 3 * VG_SPACE_XL - (int)k_cards[i].icon->header.w - 2) return 1;
    }
    return 0;
}

static void card(lv_obj_t *grid, const card_t *c, int w, int h, int tight)
{
    lv_obj_t *b = surface(grid);
    lv_obj_set_size(b, w, h);
    lv_obj_set_style_pad_all(b, VG_SPACE_XL, 0);
    lv_obj_set_style_pad_column(b, tight ? VG_SPACE_MD : VG_SPACE_XL, 0);
    if (tight) lv_obj_set_style_pad_right(b, VG_SPACE_SM, 0);
    lv_obj_set_layout(b, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(b, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(b, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_add_event_cb(b, card_cb, LV_EVENT_CLICKED, (void *)c);
    ui_icon(b, c->icon, c->color);
    lv_obj_t *col = lv_obj_create(b);
    ui_plain(col);
    ui_inert(col);
    lv_obj_set_height(col, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(col, 1);
    lv_obj_set_layout(col, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(col, VG_SPACE_SM, 0);
    ui_label(col, _(c->title), VG_FONT_LG_LV, UI_C(TEXT));
    lv_obj_t *t = ui_label(col, _(c->text), VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_set_width(t, LV_PCT(100));
    lv_label_set_long_mode(t, LV_LABEL_LONG_WRAP);
}

/* ---- the management row ------------------------------------------------------------------- */

typedef struct {
    int         fn;
    const char *later;
} mgmt_t;

static mgmt_t g_mgmt[UI_MAX_ITEMS + 4];

static void mgmt_cb(lv_event_t *e)
{
    const mgmt_t *m = lv_event_get_user_data(e);
    open_fn(m->fn, m->later);
}

static void mgmt_btn(lv_obj_t *row, const lv_image_dsc_t *img, const char *label, mgmt_t *m)
{
    lv_obj_t *b = surface(row);
    lv_obj_set_style_bg_opa(b, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(b, 0, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, LV_STATE_HOVERED);
    lv_obj_set_size(b, LV_SIZE_CONTENT, VG_SIZE_BUTTON + VG_SPACE_SM);
    lv_obj_set_style_pad_hor(b, VG_SPACE_LG, 0);
    lv_obj_set_style_pad_column(b, VG_SPACE_SM, 0);
    lv_obj_set_layout(b, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(b, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(b, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_add_event_cb(b, mgmt_cb, LV_EVENT_CLICKED, m);
    ui_icon(b, img, VG_COLOR_TEXT);
    char up[96];
    ui_upper(up, sizeof up, label);
    ui_label(b, up, VG_FONT_MD_LV, UI_C(TEXT));
}

/* ---- the screen ------------------------------------------------------------------------------- */

static void top_bar(ui_page_t *p)
{
    lv_obj_t *bar = lv_obj_create(p->body);
    ui_plain(bar);
    ui_inert(bar);
    ui_ring_room(bar);
    lv_obj_set_size(bar, LV_PCT(100), BAR_H);
    lv_obj_set_style_border_color(bar, UI_C(LINE), 0);
    lv_obj_set_style_border_side(bar, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(bar, 1, 0);
    /* Its ends over the cards' (MARGIN at 100 %). */
    lv_obj_set_style_pad_hor(bar, (lv_display_get_horizontal_resolution(NULL) - 3 * VG_SIZE_CARD_W - 2 * GAP) / 2, 0);
    lv_obj_set_layout(bar, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(bar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(bar, VG_SPACE_MD, 0);

    /* OpenIPC's mark over what the recorder is (NVR, DVR), then which one
     * it is: the device name (System > General). */
    lv_obj_t *mark = lv_obj_create(bar);
    ui_plain(mark);
    ui_inert(mark);
    lv_obj_set_size(mark, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_layout(mark, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(mark, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(mark, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    ui_icon(mark, &ui_icon_logo, VG_COLOR_TEXT);
    ui_label(mark, ui_model()->role ? ui_model()->role : "", VG_FONT_SM_LV, UI_C(TEXT2));
    const ui_mgmt_t *mg = ui_model()->mgmt;
    if (mg && mg->hostname_get) {
        char host[64] = "";
        mg->hostname_get(host, sizeof host);
        if (host[0]) {
            lv_obj_t *hl = ui_label(bar, host, VG_FONT_LG_LV, UI_C(TEXT));
            /* Up to 63 characters: dots rather than the clock pushed out. */
            lv_point_t sz;
            lv_text_get_size(&sz, host, VG_FONT_LG_LV, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
            if (sz.x > UI_PX(420)) {
                lv_obj_set_size(hl, UI_PX(420), sz.y);
                lv_label_set_long_mode(hl, LV_LABEL_LONG_DOT);
            }
        }
    }
    lv_obj_t *title = ui_label(bar, _("Main menu"), VG_FONT_MD_LV, UI_C(TEXT2));
    lv_obj_set_style_pad_left(title, VG_SPACE_LG, 0);
    lv_obj_set_flex_grow(title, 1);
    lv_obj_t *clk = ui_label(bar, "", VG_FONT_SM_LV, UI_C(TEXT2));
    ui_tnum(clk);
    lv_label_bind_text(clk, &ui_subj_clock, NULL);
    lv_obj_t *live = ui_btn(bar, LV_SYMBOL_VIDEO, _("LIVE"));
    lv_obj_add_event_cb(live, live_cb, LV_EVENT_CLICKED, NULL);
    lv_group_add_obj(p->group, live);
    /* The bell: the alarms to acknowledge and the unread notifications;
     * a click lists them (Events -> Live alarms). */
    lv_obj_t *bell = ui_bell(bar, 0);
    lv_obj_set_style_margin_right(bell, UI_PX(10), 0);      /* the red circle's room */
    lv_group_add_obj(p->group, bell);
    /* Accounts do not exist yet: the icon is there, muted, and does
     * nothing; there is no log-out until there is a log-in. */
    ui_icon(bar, &ui_icon_account, VG_COLOR_TEXT2);
}

static ui_page_t *g_menu;           /* the main menu while it is open */

int ui_menu_is(const ui_page_t *p) { return p && p == g_menu; }

static void menu_closed(ui_page_t *p)
{
    if (g_menu == p) g_menu = NULL;
}

static void menu_now(void *u)
{
    (void)u;
    ui_menu_open();
}

void ui_menu_open(void)
{
    /* With the on-screen login on, the menu is for someone logged in. */
    if (!ui_allowed(0)) {
        ui_with_perm(0, menu_now, NULL);
        return;
    }
    ui_page_t *p = ui_page_push_plain();
    if (!p) return;
    g_menu = p;
    p->on_close = menu_closed;
    lv_obj_set_style_bg_color(p->body, UI_C(MENU_TOP), 0);
    lv_obj_set_style_bg_grad_color(p->body, UI_C(MENU_BOTTOM), 0);
    lv_obj_set_style_bg_grad_dir(p->body, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_bg_opa(p->body, LV_OPA_COVER, 0);

    /* The cards and the management row in the middle of the screen: as
     * at 100 % (MARGIN and BOTTOM around them) at that size, the space a
     * smaller one leaves split around them. */
    int sw = lv_display_get_horizontal_resolution(NULL), sh = lv_display_get_vertical_resolution(NULL);
    int card_w = VG_SIZE_CARD_W, card_h = VG_SIZE_CARD_H, block_w = 3 * card_w + 2 * GAP;
    int block_h = GAP + 2 * card_h + GAP + VG_SPACE_XL + MGMT_T + VG_SIZE_BUTTON + VG_SPACE_SM;
    int x0 = (sw - block_w) / 2, extra = sh - BAR_H - block_h - BOTTOM;
    int y0 = BAR_H + GAP + (extra > 0 ? extra / 2 : 0);

    /* The keyboard's order: the cards, the management row, LIVE, the bell. */
    lv_obj_t *grid = lv_obj_create(p->body);
    ui_plain(grid);
    ui_ring_room(grid);
    lv_obj_set_pos(grid, x0, y0);
    lv_obj_set_size(grid, block_w, 2 * card_h + GAP);
    lv_obj_set_layout(grid, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(grid, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_row(grid, GAP, 0);
    lv_obj_set_style_pad_column(grid, GAP, 0);
    /* Six cards: one page at 1280x720, so no page dots. */
    int tight = cards_tight(card_w);
    for (size_t i = 0; i < sizeof k_cards / sizeof k_cards[0]; ++i) card(grid, &k_cards[i], card_w, card_h, tight);
    ui_gridnav(grid, LV_GRIDNAV_CTRL_ROLLOVER);
    lv_group_add_obj(p->group, grid);

    int y = y0 + 2 * card_h + GAP + VG_SPACE_XL;
    lv_obj_t *l = ui_label(p->body, _("MANAGEMENT"), VG_FONT_LG_LV, UI_C(TEXT2));
    lv_obj_set_pos(l, x0, y);
    lv_obj_t *row = lv_obj_create(p->body);
    ui_plain(row);
    ui_ring_room(row);
    lv_obj_set_pos(row, x0, y + MGMT_T);
    lv_obj_set_size(row, block_w, VG_SIZE_BUTTON + VG_SPACE_SM);
    lv_obj_set_layout(row, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    /* The settings: each opens its screen of sub-pages (ui_settings.h). */
    static const struct { int fn; const lv_image_dsc_t *img; ui_str_t name; } mg[] = {
        { FN_CAMERA, &ui_icon_camera, S_CAMERA }, { FN_NETWORK, &ui_icon_network, S_NETWORK },
        { FN_STORAGE, &ui_icon_storage, S_STORAGE }, { FN_SYSTEM, &ui_icon_system, S_SYSTEM },
        { FN_ACCOUNT, &ui_icon_account, S_ACCOUNT },
    };
    for (size_t k = 0; k < sizeof mg / sizeof mg[0]; ++k) {
        g_mgmt[k] = (mgmt_t){ mg[k].fn, NULL };
        mgmt_btn(row, mg[k].img, TR(mg[k].name), &g_mgmt[k]);
    }
    ui_gridnav(row, LV_GRIDNAV_CTRL_ROLLOVER);
    lv_group_add_obj(p->group, row);

    top_bar(p);
    ui_page_ready(p);
}
