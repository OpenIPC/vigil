/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_channels.c — Channels: finding cameras on the network and putting
 * them on channels, in the two panes of an NVR's camera page.
 *
 *   Search    the protocols to ask (a list of check marks: All protocols,
 *             NETIP, DHIP, ONVIF, SADP), Search, the devices found
 *             (check one or more):
 *             Add, Change IP..., Mass change..., Auto add all, Manual
 *             add; Select all (the rows shown), Show: All, Not added,
 *             Added (on a channel: a camera's address is the device's);
 *             the user and password Add uses. Each device: its number,
 *             a check box, address, port, MAC, vendor, model, host
 *             name (what the search answers said), protocols, status
 *             ("CH03": on that channel), Preview (its picture in a popup, the
 *             model's worker fetching it with those credentials) and
 *             Add to... (a menu of the empty channels)
 *   Channels  the bandwidth the cameras bring in, every stream, averaged
 *             (BW_TAU_MS) and shown every BW_SHOW_MS, against what the
 *             chip is rated for (hal_caps max_in_kbps; amber from 80 %,
 *             red over it); every channel: its number, a check box (the
 *             header's checks every channel or none), the camera's
 *             address, Op (edit: the camera in the Manual add window,
 *             filled in; delete its camera, asked first; on an empty one,
 *             + instead of delete: the one device checked above, else
 *             Manual add for that channel, as edit does there),
 *             protocol, state, name, Diag (the link to its camera in a
 *             window: round trips, loss, a graph, its bitrate and
 *             streams). Clear (every camera), Delete (the checked
 *             channels') act on the channels checked; Title opens every
 *             channel's name in one window (the cameras' own titles)
 *
 * A search shows each device the moment it answers: the page polls the
 * model's generation (disc_gen) and reads the devices only when it moved.
 * Rows keep their places while the list fills (a device already listed
 * stays where it is, a new one goes to the end), so nothing moves under
 * the pointer or the focus; devices an earlier search found are dimmed
 * until they answer this one. Search turns into Stop while it runs, and
 * the list stays usable: adding a device, or opening Change IP and the
 * other pages, ends the search first (one discovery job at a time).
 *
 * Opened for a channel (the "+" of an empty tile, with Manual add for it
 * on top), that channel's row is marked and shown, Add puts the first
 * device checked there, and Manual add offers it first.
 *
 * A device row's "Add to..." opens a small menu of the empty channels.
 * Change IP, Mass change, Auto add and Manual add are windows over the
 * page, with the credentials and the result of the job. All network work is the
 * model's (ui_model.h): discovery jobs, Diag's probes and Preview's
 * pictures, each on a thread of the app's; this page starts them and
 * follows them on a timer, the screen never waits.
 *
 * Keyboard: Tab goes Back, the search row, Select all, Show, the
 * credentials, the device table, the channel pane's buttons, the channel
 * table's header check box, the channel table, the header's actions. In
 * the device table the arrows move and Enter or Space checks a device, V
 * previews it; in the channel table Enter or Space checks a channel, E
 * edits its camera (adds one), Delete deletes it, A or + puts the device
 * checked above on an empty one (+), D opens its Diag window.
 */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "icons.h"
#include "ui_app.h"
#include "ui_i18n.h"
#include "ui_osk.h"
#include "ui_settings.h"
#include "ui_theme.h"

#define POLL_MS     200
#define QUEUE_MAX   UI_DISC_MAX
#define SCROLLBAR_W UI_PX(12)       /* room at the tables' right for their scroll bar */
/* The bandwidth: each stream's rate (the core's own 2 s average) averaged
 * again, exponentially with this time constant (the last 30 s carry 95 %
 * of it), and the figure on the screen changed only this often, so it
 * reads as a level, not a flicker. */
#define BW_TAU_MS   10000
#define BW_SHOW_MS  5000
#define ICON_COL    34              /* an icon column's width at 100 % */

typedef struct {
    ui_page_t     *page;
    unsigned       proto_bits;      /* the protocols checked in proto (UI_DISC_*) */
    char           proto_text[48];  /* proto's own text (LVGL keeps the pointer) */
    int            sec;             /* the cameras section */
    lv_obj_t      *kb;
    lv_obj_t      *proto, *search, *status, *user, *pass, *hint;
    lv_obj_t      *add, *chip, *autoadd, *setpw, *all, *show;
    lv_obj_t      *devs, *chans, *empty;
    lv_obj_t      *bw, *chint;      /* the channel pane's bandwidth and hint */
    lv_obj_t      *clr, *del, *ttl, *reorder;
    lv_obj_t      *ch_all;          /* the channel table's header check box */
    lv_obj_t      *state_cell[UI_MAX_CHANNELS];
    lv_obj_t      *name_cell[UI_MAX_CHANNELS];  /* no name configured: the camera's, when it says */
    lv_obj_t      *where_cell[UI_MAX_CHANNELS]; /* a local input's: its signal, kept up to date */
    char           where_txt[UI_MAX_CHANNELS][64];  /* ... its whole text (the label's may be cut) */
    lv_timer_t    *timer;
    ui_disc_dev_t  dev[UI_DISC_MAX];
    int            n_dev;
    unsigned       dev_gen;         /* the model's disc_gen when `dev` was read */
    int            target;          /* the channel (0-based) the page was opened for; -1 */
    char           checked[UI_DISC_MAX][24];
    int            n_checked;
    int            filter;          /* Show: 0 all, 1 not added, 2 added */
    int            sort_col, sort_desc;     /* the devices' order: a k_dev_cols column (DEV_IP ...), its way */
    lv_obj_t      *devh;            /* the devices' header row */
    int            shown[UI_DISC_MAX];  /* the device table's rows: indexes into dev */
    int            n_shown;
    char           ch_checked[UI_MAX_CHANNELS];
    unsigned       job;             /* the job this page started and waits for */
    ui_disc_job_t *jb;
    /* Adding: one assign job after another (one device: a queue of one).
     * The first goes to q_ch (0: the first empty channel), replacing its
     * camera with q_replace; q_wait: a search is being stopped first. */
    char           queue[QUEUE_MAX][24];
    int            q_n, q_i, q_ok, q_fail, q_ch, q_replace, q_wait;
    char           q_err[96];
    int            pick_ch;         /* "Add to..." menu: the device's index when opened */
    char           pick_key[32];    /* ... and its key: the list may be sorted again meanwhile */
    unsigned       gen;
    /* Each channel's streams (main, sub) in kbit/s: averaged, and as shown. */
    double         bw_avg[UI_MAX_CHANNELS][2];
    unsigned       bw_shown[UI_MAX_CHANNELS][2];
    uint32_t       bw_t, bw_shown_t;
    int            bw_seeded;
    int            focus_ch;        /* the row to focus at the next build (a moved camera), -1 */
} chans_t;

static chans_t *g_ch;               /* the open page, for the model's job timer */

static const ui_model_t *M(void) { return ui_model(); }

static const char *proto_word(unsigned p)
{
    return p == UI_DISC_NETIP  ? "NETIP"
         : p == UI_DISC_ONVIF ? "ONVIF"
         : p == UI_DISC_DHIP  ? _("DHIP")
         : p == UI_DISC_SADP  ? _("SADP")
                              : "-";
}

/* The protocols in the order a device answering several is named and
 * added by (discovery.prefer's default): NETIP, DHIP, ONVIF, SADP. */
static const unsigned k_protos[4] = { UI_DISC_NETIP, UI_DISC_DHIP, UI_DISC_ONVIF, UI_DISC_SADP };

static void protos_text(unsigned bits, char *out, size_t cap)
{
    out[0] = 0;
    for (int i = 0; i < 4; ++i)
        if (bits & k_protos[i]) {
            size_t n = strlen(out);
            snprintf(out + n, cap - n, "%s%s", n ? ", " : "", proto_word(k_protos[i]));
        }
}

#define PROTOS_ALL (UI_DISC_NETIP | UI_DISC_DHIP | UI_DISC_ONVIF | UI_DISC_SADP)

/* The protocols checked for a search. */
static unsigned protos_chosen(const chans_t *c) { return c->proto_bits; }

/* ---- small widgets ------------------------------------------------------------------- */

static lv_obj_t *row_box(lv_obj_t *parent, int gap)
{
    lv_obj_t *r = lv_obj_create(parent);
    ui_plain(r);
    ui_ring_room(r);
    lv_obj_set_size(r, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(r, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(r, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(r, gap, 0);
    return r;
}

static lv_obj_t *pane(lv_obj_t *parent)
{
    lv_obj_t *p = lv_obj_create(parent);
    ui_plain(p);
    lv_obj_add_style(p, &ui_st_panel, 0);
    lv_obj_set_size(p, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(p, VG_SPACE_MD, 0);
    lv_obj_set_style_pad_row(p, VG_SPACE_SM, 0);
    lv_obj_set_layout(p, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(p, LV_FLEX_FLOW_COLUMN);
    return p;
}

static void pane_title(lv_obj_t *row, const lv_image_dsc_t *icon, const char *title)
{
    ui_icon(row, icon, VG_COLOR_ACCENT);
    ui_label(row, title, VG_FONT_LG_LV, UI_C(TEXT));
}

/* A table: rows of cells, the header first, the rows scrolled inside. */
static lv_obj_t *table_rows(lv_obj_t *parent, int h)
{
    lv_obj_t *t = lv_obj_create(parent);
    ui_plain(t);
    lv_obj_set_width(t, LV_PCT(100));
    if (h > 0) lv_obj_set_height(t, h);
    else lv_obj_set_flex_grow(t, 1);
    lv_obj_add_flag(t, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(t, LV_DIR_VER);
    lv_obj_set_layout(t, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(t, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_hor(t, VG_SPACE_XS, 0);     /* room for the focus ring */
    lv_obj_set_style_pad_right(t, SCROLLBAR_W, 0);   /* ... and the scroll bar, beside the rows' buttons */
    ui_scrollbar(t);
    return t;
}

static lv_obj_t *trow(lv_obj_t *table, int header)
{
    lv_obj_t *r = lv_obj_create(table);
    ui_plain(r);
    lv_obj_set_size(r, LV_PCT(100), header ? LV_SIZE_CONTENT : UI_PX(36));
    lv_obj_set_style_pad_ver(r, header ? VG_SPACE_XS : 0, 0);
    lv_obj_set_style_pad_hor(r, VG_SPACE_SM, 0);
    lv_obj_set_style_pad_column(r, VG_SPACE_MD, 0);
    lv_obj_set_style_border_color(r, UI_C(LINE), 0);
    lv_obj_set_style_border_side(r, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(r, 1, 0);
    lv_obj_set_layout(r, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(r, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    if (header) ui_inert(r);
    else {
        lv_obj_add_style(r, &ui_st_focus_in, LV_STATE_FOCUSED);
        lv_obj_set_style_bg_color(r, UI_C(HOVER), LV_STATE_HOVERED);
        lv_obj_set_style_bg_opa(r, LV_OPA_COVER, LV_STATE_HOVERED);
    }
    return r;
}

/* A cell `w` wide (pixels at 100 %, scaled here; 0: takes the rest). */
static lv_obj_t *tcell(lv_obj_t *row, const char *text, int w, lv_color_t c)
{
    lv_obj_t *l = ui_label(row, text, VG_FONT_SM_LV, c);
    /* One line, cut with "...": a label wraps unless its height is set. */
    lv_obj_set_height(l, lv_font_get_line_height(VG_FONT_SM_LV));
    if (w) lv_obj_set_width(l, UI_PX(w));
    else {
        lv_obj_set_width(l, 1);
        lv_obj_set_flex_grow(l, 1);
    }
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    return l;
}

/* A small button in a table row. */
static lv_obj_t *tbtn(lv_obj_t *row, const char *sym, const char *text, lv_event_cb_t cb, void *u, int v)
{
    lv_obj_t *b = ui_btn(row, sym, text);
    lv_obj_set_height(b, UI_PX(30));
    lv_obj_set_style_min_height(b, 0, 0);           /* a row is lower than a button */
    lv_obj_set_style_pad_hor(b, VG_SPACE_SM, 0);
    lv_obj_set_style_text_font(b, VG_FONT_SM_LV, 0);
    lv_obj_set_user_data(b, (void *)(intptr_t)v);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, u);
    return b;
}

/* A column of icon buttons `w` wide (at 100 %), the buttons centred. */
static lv_obj_t *icon_col(lv_obj_t *row, int w)
{
    lv_obj_t *o = lv_obj_create(row);
    ui_plain(o);
    ui_ring_room(o);
    lv_obj_set_size(o, UI_PX(w), LV_PCT(100));
    lv_obj_set_layout(o, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(o, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(o, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(o, VG_SPACE_XS, 0);
    ui_inert(o);
    return o;
}

/* A row's icon button: a small square with the icon in `rgb`; `v` its
 * user data (the channel, the device). */
static lv_obj_t *ibtn(lv_obj_t *parent, const lv_image_dsc_t *img, uint32_t rgb, lv_event_cb_t cb, void *u, int v)
{
    lv_obj_t *b = ui_btn(parent, NULL, NULL);
    lv_obj_delete(lv_obj_get_child(b, 0));          /* the empty label: the icon instead */
    lv_obj_set_size(b, UI_PX(30), UI_PX(30));
    lv_obj_set_style_min_height(b, 0, 0);
    lv_obj_set_style_pad_all(b, 0, 0);
    lv_obj_set_style_opa(b, LV_OPA_40, LV_STATE_DISABLED);
    ui_icon(b, img, rgb);
    lv_obj_set_user_data(b, (void *)(intptr_t)v);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, u);
    return b;
}

/* The check box of a device row: a bordered square with a tick. */
static void tick_set(lv_obj_t *b, int on)
{
    lv_obj_set_style_border_color(b, on ? UI_C(ACCENT) : UI_C(TEXT2), 0);
    lv_obj_set_style_bg_opa(b, on ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    lv_obj_t *l = lv_obj_get_child(b, 0);
    if (on && !l) {
        l = ui_label(b, LV_SYMBOL_OK, VG_FONT_SM_LV, UI_C(TEXT));
        lv_obj_center(l);
    } else if (!on && l) {
        lv_obj_delete(l);
    }
}

static lv_obj_t *tick(lv_obj_t *row)
{
    lv_obj_t *b = lv_obj_create(row);
    ui_plain(b);
    ui_inert(b);
    lv_obj_set_size(b, UI_PX(20), UI_PX(20));
    lv_obj_set_style_border_width(b, 2, 0);
    lv_obj_set_style_radius(b, VG_RADIUS_SM, 0);
    lv_obj_set_style_bg_color(b, UI_C(ACCENT), 0);
    tick_set(b, 0);
    return b;
}

/* A label's text and colour, each set only when it differs: a row set
 * again with what it shows already is not redrawn. */
static void label_set(lv_obj_t *l, const char *text, lv_color_t col)
{
    if (strcmp(lv_label_get_text(l), text)) lv_label_set_text(l, text);
    if (!lv_color_eq(lv_obj_get_style_text_color(l, 0), col)) lv_obj_set_style_text_color(l, col, 0);
}

/* ---- text fields and the on-screen keyboard -------------------------------------------- */

static void ta_click_cb(lv_event_t *e)
{
    lv_obj_t *kb = lv_event_get_user_data(e);
    if (!ui_keyboard_in_use() && kb) ui_osk_show(kb, lv_event_get_target(e), 0);
}

static void kb_done_cb(lv_event_t *e)
{
    ui_osk_hide(lv_event_get_target(e));
}

static lv_obj_t *osk_for(ui_page_t *p)
{
    lv_obj_t *kb = ui_osk_create(p->scr);
    if (kb) {
        lv_obj_add_event_cb(kb, kb_done_cb, LV_EVENT_READY, NULL);
        lv_obj_add_event_cb(kb, kb_done_cb, LV_EVENT_CANCEL, NULL);
    }
    return kb;
}

static lv_obj_t *field(lv_obj_t *parent, ui_page_t *p, lv_obj_t *kb, const char *text, int w, int secret,
                       const char *accept, int max)
{
    lv_obj_t *ta = lv_textarea_create(parent);
    lv_textarea_set_one_line(ta, 1);
    if (accept) lv_textarea_set_accepted_chars(ta, accept);
    if (max) lv_textarea_set_max_length(ta, (uint32_t)max);
    lv_textarea_set_text(ta, text);
    lv_obj_set_width(ta, UI_PX(w));          /* w: pixels at 100 % */
    lv_obj_add_event_cb(ta, ta_click_cb, LV_EVENT_CLICKED, kb);
    ui_focus_style(ta);
    lv_group_add_obj(p->group, ta);
    if (secret) lv_group_add_obj(p->group, ui_secret(ta));
    return ta;
}

static int osk_back(lv_obj_t *kb)
{
    if (kb && ui_osk_shown(kb)) {
        ui_osk_hide(kb);
        return 1;
    }
    return 0;
}

#define IP_CHARS "0123456789."

/* ---- jobs ------------------------------------------------------------------------------ */

/* Start and remember a job; -1 with a toast. */
static int started(chans_t *c, int id, const char *err)
{
    if (id < 0) {
        ui_toast(UI_TOAST_BAD, "%s", err[0] ? ui_tm(err) : _("Cannot start"));
        return -1;
    }
    c->job = (unsigned)id;
    return 0;
}

static int device_index(const chans_t *c, const char *key)
{
    for (int i = 0; i < c->n_dev; ++i)
        if (!strcmp(c->dev[i].key, key)) return i;
    return -1;
}

static int is_checked(const chans_t *c, const char *key)
{
    for (int i = 0; i < c->n_checked; ++i)
        if (!strcmp(c->checked[i], key)) return 1;
    return 0;
}

static void devs_build(chans_t *c);
static void chans_build(chans_t *c);
static void buttons_sync(chans_t *c);

/* ---- the device table ----------------------------------------------------------------- */

static void check_toggle(chans_t *c, int i)
{
    if (i < 0 || i >= c->n_dev) return;
    const char *key = c->dev[i].key;
    for (int k = 0; k < c->n_checked; ++k)
        if (!strcmp(c->checked[k], key)) {
            memmove(c->checked[k], c->checked[k + 1], sizeof c->checked[0] * (size_t)(c->n_checked - k - 1));
            --c->n_checked;
            devs_build(c);
            buttons_sync(c);
            return;
        }
    if (c->n_checked < UI_DISC_MAX) memcpy(c->checked[c->n_checked++], key, sizeof c->checked[0]);
    devs_build(c);
    buttons_sync(c);
}

/* Show: All, Not added, Added (a device is added when a channel's camera
 * has its address: "CH03"). */
static int dev_shown(const chans_t *c, int i)
{
    return c->filter == 0 || (c->filter == 1 ? !c->dev[i].channel : c->dev[i].channel != 0);
}

/* After the click's event: the table it came from is built anew. */
static void toggle_async(void *u)
{
    chans_t *c = g_ch;
    if (c) check_toggle(c, (int)(intptr_t)u);
}

static void dev_click_cb(lv_event_t *e)
{
    lv_async_call(toggle_async, lv_obj_get_user_data(lv_event_get_current_target(e)));
}

static void preview_open(chans_t *c, int i);

static void dev_key_cb(lv_event_t *e)
{
    uint32_t k = lv_event_get_key(e);
    void *i = lv_obj_get_user_data(lv_event_get_target(e));
    if (k == ' ') lv_async_call(toggle_async, i);
    else if ((k == 'v' || k == 'V') && g_ch) preview_open(g_ch, (int)(intptr_t)i);
}

static void assign_start(chans_t *c, const char *key, int ch, int replace);

static void pick_cb(lv_event_t *e)
{
    chans_t *c = lv_event_get_user_data(e);
    int ch = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    ui_popup_close();
    if (c->pick_key[0]) assign_start(c, c->pick_key, ch, 0);
}

/* "Add to...": the empty channels, in a small menu by the button. */
static void add_to_cb(lv_event_t *e)
{
    chans_t *c = lv_event_get_user_data(e);
    lv_obj_t *btn = lv_event_get_target(e);
    c->pick_ch = (int)(intptr_t)lv_obj_get_user_data(btn);
    c->pick_key[0] = 0;
    if (c->pick_ch >= 0 && c->pick_ch < c->n_dev) snprintf(c->pick_key, sizeof c->pick_key, "%s", c->dev[c->pick_ch].key);
    lv_area_t a;
    lv_obj_get_coords(btn, &a);
    lv_point_t at = { a.x1, a.y2 };
    lv_obj_t *panel = ui_popup_open(&at, 220);
    lv_obj_set_style_max_height(panel, UI_PX(360), 0);
    lv_obj_add_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
    int n = M()->item_count(c->sec), shown = 0;
    lv_obj_t *first = NULL;
    char buf[1024], t[64];
    for (int ch = 0; ch < M()->channels && ch < UI_MAX_CHANNELS; ++ch) {
        if (ch < n) {
            M()->get_value(c->sec, ch, 0, buf, sizeof buf);
            if (buf[0]) continue;
        }
        snprintf(t, sizeof t, _("Add to channel %d"), ch + 1);
        lv_obj_t *b = ui_btn(panel, LV_SYMBOL_PLUS, t);
        lv_obj_set_width(b, LV_PCT(100));
        lv_obj_set_user_data(b, (void *)(intptr_t)(ch + 1));
        lv_obj_add_event_cb(b, pick_cb, LV_EVENT_CLICKED, c);
        if (!first) first = b;
        ++shown;
    }
    if (!shown) ui_label(panel, _("No empty channel"), VG_FONT_MD_LV, UI_C(TEXT2));
    ui_popup_focus(panel, first, LV_GRIDNAV_CTRL_NONE);
    ui_popup_place(&at);
}

/* The devices' Play column. */
#define PLAY_COL 76
static void dev_preview_cb(lv_event_t *e)
{
    preview_open(lv_event_get_user_data(e), (int)(intptr_t)lv_obj_get_user_data(lv_event_get_current_target(e)));
}

/* A device row's children. */
enum {
    DEV_NUM, DEV_TICK, DEV_IP, DEV_PORT, DEV_MAC, DEV_VENDOR, DEV_MODEL, DEV_HOST, DEV_PROTOS, DEV_STATUS, DEV_PREVIEW,
    DEV_ADD
};

/* A device row: its cells, empty until dev_row_set fills them. */
static lv_obj_t *dev_row_new(chans_t *c, int i)
{
    lv_obj_t *r = trow(c->devs, 0);
    lv_obj_set_user_data(r, (void *)(intptr_t)i);
    lv_obj_add_event_cb(r, dev_click_cb, LV_EVENT_CLICKED, c);
    lv_obj_add_event_cb(r, dev_key_cb, LV_EVENT_KEY, c);
    tcell(r, "", 28, UI_C(TEXT2));
    tick(r);
    static const int w[] = { 130, 56, 150, 118, 0, 0, 200, 90 };
    for (size_t k = 0; k < sizeof w / sizeof w[0]; ++k) tcell(r, "", w[k], UI_C(TEXT));
    lv_obj_t *pv = ibtn(icon_col(r, PLAY_COL), &ui_icon_row_preview, VG_COLOR_TEXT, dev_preview_cb, c, i);
    if (!M()->preview_start) lv_obj_add_state(pv, LV_STATE_DISABLED);
    lv_obj_t *b = tbtn(r, LV_SYMBOL_PLUS, _("Add to..."), add_to_cb, c, i);
    lv_obj_set_width(b, UI_PX(96));
    return r;
}

/* Row `r`, the table's `k`th, shows c->dev[i]; only what changed is set. */
static void dev_row_set(chans_t *c, lv_obj_t *r, int k, int i)
{
    const ui_disc_dev_t *d = &c->dev[i];
    lv_obj_set_user_data(r, (void *)(intptr_t)i);                     /* the filter moves rows */
    lv_obj_set_user_data(lv_obj_get_child(r, DEV_ADD), (void *)(intptr_t)i);
    lv_obj_set_user_data(lv_obj_get_child(lv_obj_get_child(r, DEV_PREVIEW), 0), (void *)(intptr_t)i);
    char num[8], port[16], pr[48], st[32];
    snprintf(num, sizeof num, "%d", k + 1);
    snprintf(port, sizeof port, "%d", d->port);
    protos_text(d->protos, pr, sizeof pr);
    /* The channel as the Title window numbers it: short, so the column
     * leaves the room to the model and host name. */
    if (d->channel) snprintf(st, sizeof st, "CH%02d", d->channel);
    else snprintf(st, sizeof st, "%s", d->stale ? _("No answer") : _("New"));
    /* Not heard by the last search: dimmed until it answers. */
    lv_color_t text = d->stale ? UI_C(TEXT2) : UI_C(TEXT);
    label_set(lv_obj_get_child(r, DEV_NUM), num, UI_C(TEXT2));
    tick_set(lv_obj_get_child(r, DEV_TICK), is_checked(c, d->key));
    label_set(lv_obj_get_child(r, DEV_IP), d->ip, text);
    label_set(lv_obj_get_child(r, DEV_PORT), d->port ? port : "-", text);
    label_set(lv_obj_get_child(r, DEV_MAC), d->mac[0] ? d->mac : "-", text);
    label_set(lv_obj_get_child(r, DEV_VENDOR), d->vendor[0] ? d->vendor : "-", text);
    label_set(lv_obj_get_child(r, DEV_MODEL), d->model[0] ? d->model : "-", text);
    label_set(lv_obj_get_child(r, DEV_HOST), d->name[0] ? d->name : "-", text);
    label_set(lv_obj_get_child(r, DEV_PROTOS), pr, text);
    label_set(lv_obj_get_child(r, DEV_STATUS), st, d->stale ? UI_C(TEXT2) : d->channel ? UI_C(OK) : UI_C(ACCENT));
    lv_obj_t *b = lv_obj_get_child(r, DEV_ADD);
    if (!!d->channel != lv_obj_has_state(b, LV_STATE_DISABLED)) {
        if (d->channel) lv_obj_add_state(b, LV_STATE_DISABLED);
        else lv_obj_remove_state(b, LV_STATE_DISABLED);
    }
}

/* The device table shows c->dev: rows set in place, added at the end or
 * taken from it, never built anew, so the row under the pointer or the
 * focus, and the scroll position, stay while a search fills the list. */
static void devs_build(chans_t *c)
{
    lv_obj_t *t = c->devs;
    /* The rows Show lets through; a device it hides is not checked (Add
     * and the others act on what can be seen). */
    c->n_shown = 0;
    for (int i = 0; i < c->n_dev; ++i)
        if (dev_shown(c, i)) c->shown[c->n_shown++] = i;
    int m = 0;
    for (int k = 0; k < c->n_checked; ++k) {
        int i = device_index(c, c->checked[k]);
        if (i >= 0 && dev_shown(c, i)) memmove(c->checked[m++], c->checked[k], sizeof c->checked[0]);
    }
    c->n_checked = m;
    if (!c->n_shown) {
        const char *w = !c->n_dev ? (M()->disc_scan ? _("No devices yet: Search finds the cameras on the network.")
                                                    : _("This vigild cannot search for cameras."))
                      : c->filter == 1 ? _("Every device found is on a channel.")
                                       : _("None of the devices found is on a channel.");
        if (!c->empty) {
            lv_obj_clean(t);
            c->empty = ui_label(t, w, VG_FONT_MD_LV, UI_C(TEXT2));
            lv_obj_set_style_pad_ver(c->empty, VG_SPACE_LG, 0);
        } else if (strcmp(lv_label_get_text(c->empty), w)) {
            lv_label_set_text(c->empty, w);
        }
        return;
    }
    if (c->empty) {
        lv_obj_delete(c->empty);
        c->empty = NULL;
    }
    int rows = (int)lv_obj_get_child_count(t);
    for (int k = rows - 1; k >= c->n_shown; --k) lv_obj_delete(lv_obj_get_child(t, k));
    for (int k = rows; k < c->n_shown; ++k) dev_row_new(c, c->shown[k]);
    for (int k = 0; k < c->n_shown; ++k) dev_row_set(c, lv_obj_get_child(t, k), k, c->shown[k]);
    /* LVGL redraws only the rows added or taken: the scroll bar, beside
     * them, would keep its old length (or not appear). */
    if (rows != c->n_shown) lv_obj_invalidate(t);
}

typedef struct {
    const char *t;
    int         w;
} col_t;

static const col_t k_dev_cols[] = {
    { "#", 28 }, { "", 20 }, { N_("IP address"), 130 }, { N_("Port"), 56 }, { "MAC", 150 }, { N_("Vendor"), 118 },
    { N_("Model"), 0 }, { N_("Hostname"), 0 }, { N_("Protocols"), 200 }, { N_("Status"), 90 }, { N_("Play"), PLAY_COL }, { "", 96 },
};
/* The Op column: two icon buttons (edit; delete, or + on an empty channel). */
#define OP_COL 72
static const col_t k_ch_cols[] = {
    { "#", 28 }, { "", 20 }, { N_("IP address"), 150 }, { "", OP_COL }, { N_("Protocol"), 78 }, { N_("State"), 150 },
    { N_("Channel name"), 0 }, { N_("Diag"), 48 }, { N_("Camera"), 64 }, { N_("Order"), OP_COL }, { N_("Enable"), 64 },
};

/* The channel table's State column: 150 px at 100 %, and at a smaller UI
 * size at least as wide as its longest word in the smaller font
 * ("Authentication error"), the name column giving way. */
static int state_px(void)
{
    int w = UI_PX(150);
    for (int k = UI_CH_EMPTY; k < UI_CH_ERROR; ++k) {
        ui_chan_t st;
        memset(&st, 0, sizeof st);
        st.status = (ui_ch_status_t)k;
        st.configured = k != UI_CH_EMPTY;
        lv_point_t sz;
        lv_text_get_size(&sz, ui_chan_status_word(&st), VG_FONT_SM_LV, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        if (sz.x + UI_PX(4) > w) w = sz.x + UI_PX(4);
    }
    return w;
}

/* A table's header, above its scrolled rows (so it stays); an icon
 * column's word centred over its buttons. */
static lv_obj_t *header(lv_obj_t *parent, const col_t *cols, size_t n)
{
    lv_obj_t *h = trow(parent, 1);
    lv_obj_set_style_pad_hor(h, VG_SPACE_SM + VG_SPACE_XS, 0);  /* the rows' own and their container's */
    lv_obj_set_style_pad_right(h, VG_SPACE_SM + SCROLLBAR_W, 0);
    for (size_t i = 0; i < n; ++i) {
        lv_obj_t *l = tcell(h, _(cols[i].t), cols[i].w, UI_C(TEXT2));
        if (!strcmp(cols[i].t, "Diag") || !strcmp(cols[i].t, "Play") || !strcmp(cols[i].t, "Camera") ||
            !strcmp(cols[i].t, "Order") || !strcmp(cols[i].t, "Enable"))
            lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    }
    return h;
}

/* ---- the channel table ---------------------------------------------------------------- */

static int field_of(int sec, const char *key)
{
    const ui_section_t *s = &M()->sections[sec];
    for (int f = 0; f < s->n_fields; ++f)
        if (!strcmp(s->fields[f].key, key)) return f;
    return -1;
}

static void slot_value(chans_t *c, int ch, const char *key, char *buf, size_t cap)
{
    int f = field_of(c->sec, key);
    buf[0] = 0;
    if (f >= 0 && ch < M()->item_count(c->sec)) M()->get_value(c->sec, ch, f, buf, cap);
}

static int slot_empty(chans_t *c, int ch)
{
    char buf[16];
    slot_value(c, ch, "protocol", buf, sizeof buf);
    return !buf[0];
}

/* The one device checked, or -1. */
static int one_checked(const chans_t *c)
{
    return c->n_checked == 1 ? device_index(c, c->checked[0]) : -1;
}

static int n_channels(void) { return M()->channels < UI_MAX_CHANNELS ? M()->channels : UI_MAX_CHANNELS; }

/* The channels checked: how many, how many of them have a camera, and the
 * first one (-1: none). */
static int chans_checked(const chans_t *c, int *with_camera, int *first)
{
    int n = 0, cams = 0;
    if (first) *first = -1;
    for (int ch = 0; ch < n_channels(); ++ch)
        if (c->ch_checked[ch]) {
            if (first && *first < 0) *first = ch;
            ++n;
            cams += !slot_empty((chans_t *)c, ch);
        }
    if (with_camera) *with_camera = cams;
    return n;
}

/* What the channels' list says of where camera `ch` is. */
static void slot_where(chans_t *c, int ch, const char *proto, char *out, size_t cap)
{
    char v[128];
    if (!strcmp(proto, "capture")) {
        /* Its signal as the decoder chip reports it, short enough for the
         * column: the format detected ("1080P (AHD)"), else the picture's
         * size while live, "No signal", or "Analog input" before the chip
         * has said. The input itself is the row's CAM: the board's BNC
         * order maps them. */
        const ui_chan_t *st = ui_channel(ch);
        ui_ch_status_t s = ui_chan_signal_status(st, st->status);
        if (s == UI_CH_LIVE && st->signal == UI_SIGNAL_ON && st->sig_label[0])
            snprintf(out, cap, "%s", st->sig_label);
        else if (s == UI_CH_LIVE && st->live && st->main_w)
            snprintf(out, cap, "%ux%u", st->main_w, st->main_h);
        else if (s == UI_CH_NO_VIDEO) snprintf(out, cap, _("No signal"));
        else snprintf(out, cap, _("Analog input"));
        return;
    }
    slot_value(c, ch, "host", v, sizeof v);
    snprintf(out, cap, "%s", v[0] ? v : "?");
}

static const char *scheme_word(const char *proto)
{
    if (!strcmp(proto, "netip")) return "NETIP";
    /* Dahua's own protocol (DVRIP or DHIP underneath, dahua_ctl.h); a
     * Dahua camera added over RTSP says RTSP. */
    if (!strcmp(proto, "dahua")) return _("Dahua");
    if (!strcmp(proto, "hikvision")) return _("Hikvision");
    if (!strcmp(proto, "rtsp")) return "RTSP";
    if (!strcmp(proto, "rtmp")) return "RTMP";
    if (!strcmp(proto, "rtmps")) return _("RTMPS");
    if (!strcmp(proto, "hls") || !strcmp(proto, "hlss")) return "HLS";
    if (!strcmp(proto, "capture")) return _("Local");
    return proto[0] ? "?" : "-";
}

static lv_color_t state_color(const ui_chan_t *st)
{
    ui_ch_status_t s = ui_chan_signal_status(st, st->status);
    return s == UI_CH_LIVE ? UI_C(OK)
         : s == UI_CH_EMPTY || s == UI_CH_DISABLED ? UI_C(TEXT2)
         : s == UI_CH_CONNECTING ? UI_C(WARN) : UI_C(BAD);
}

static int  scan_out_of_the_way(chans_t *c);
static void manual_open(chans_t *c, int at);

static void put_here(chans_t *c, int ch)
{
    int i = one_checked(c);
    if (i < 0) {
        ui_toast(UI_TOAST_WARN, _("Check one device above first"));
        return;
    }
    assign_start(c, c->dev[i].key, ch + 1, !slot_empty(c, ch));
}

/* "+" on an empty channel: the device checked above, if one is; else
 * Manual add, for that channel. */
static void plus_on(chans_t *c, int ch)
{
    if (!slot_empty(c, ch)) {
        ui_toast(UI_TOAST_WARN, _("Channel %d has a camera: delete it first"), ch + 1);
        return;
    }
    if (one_checked(c) >= 0) {
        put_here(c, ch);
        return;
    }
    scan_out_of_the_way(c);
    manual_open(c, ch);
}

/* The cameras section saved again, with the channels in `clear` emptied
 * (their slots stay: the cameras after them keep their channels) and
 * channel `set_ch`'s fields `set` (`n_set` of them) set. */
typedef struct {
    const char *key;
    char        val[16];
} slot_set_t;

static ui_save_rc_t slots_save(chans_t *c, const char *clear, int set_ch, const slot_set_t *set, int n_set,
                               ui_errors_t *errs)
{
    const ui_section_t *s = &M()->sections[c->sec];
    int n = M()->item_count(c->sec);
    memset(errs, 0, sizeof *errs);
    if (n > UI_MAX_ITEMS) return UI_SAVE_FAILED;
    char **v = calloc((size_t)(n * s->n_fields) + 1, sizeof *v);
    int origin[UI_MAX_ITEMS];
    char buf[1024];
    int ok = v != NULL;
    for (int i = 0; ok && i < n; ++i) {
        int gone = clear && i < UI_MAX_CHANNELS && clear[i];
        origin[i] = gone ? -1 : i;
        for (int f = 0; f < s->n_fields; ++f) {
            if (gone) snprintf(buf, sizeof buf, "%s", f == 0 || !s->fields[f].def ? "" : s->fields[f].def);
            else M()->get_value(c->sec, i, f, buf, sizeof buf);
            for (int k = 0; !gone && i == set_ch && k < n_set; ++k)
                if (!strcmp(s->fields[f].key, set[k].key)) snprintf(buf, sizeof buf, "%s", set[k].val);
            if (!(v[i * s->n_fields + f] = strdup(buf))) ok = 0;
        }
    }
    ui_save_rc_t rc = ok ? M()->save(c->sec, n, (const char *const *)v, origin, c->gen, errs) : UI_SAVE_FAILED;
    for (int i = 0; v && i < n * s->n_fields; ++i) free(v[i]);
    free(v);
    return rc;
}

/* Several channels' names at once (vals[ch], NULL: as it is). */
static ui_save_rc_t slots_save_names(chans_t *c, const char *const *vals, unsigned gen, ui_errors_t *errs)
{
    const ui_section_t *s = &M()->sections[c->sec];
    int n = M()->item_count(c->sec), fname = field_of(c->sec, "name");
    memset(errs, 0, sizeof *errs);
    if (n > UI_MAX_ITEMS || fname < 0) return UI_SAVE_FAILED;
    char **v = calloc((size_t)(n * s->n_fields) + 1, sizeof *v);
    int origin[UI_MAX_ITEMS];
    char buf[1024];
    int ok = v != NULL;
    for (int i = 0; ok && i < n; ++i) {
        origin[i] = i;
        for (int f = 0; f < s->n_fields; ++f) {
            if (f == fname && i < UI_MAX_CHANNELS && vals[i]) snprintf(buf, sizeof buf, "%s", vals[i]);
            else M()->get_value(c->sec, i, f, buf, sizeof buf);
            if (!(v[i * s->n_fields + f] = strdup(buf))) ok = 0;
        }
    }
    ui_save_rc_t rc = ok ? M()->save(c->sec, n, (const char *const *)v, origin, gen, errs) : UI_SAVE_FAILED;
    for (int i = 0; v && i < n * s->n_fields; ++i) free(v[i]);
    free(v);
    return rc;
}

/* Deleting cameras: the channels' (X, Delete) or every one (Clear). */
typedef struct {
    chans_t *c;
    char     ch[UI_MAX_CHANNELS];
    int      n, first;
} rm_t;

static rm_t g_rm;

static void rm_now(void *u)
{
    rm_t *k = u;
    chans_t *c = k->c;
    ui_errors_t errs;
    ui_save_rc_t rc = slots_save(c, k->ch, -1, NULL, 0, &errs);
    if (rc == UI_SAVE_OK) {
        for (int ch = 0; ch < UI_MAX_CHANNELS; ++ch)
            if (k->ch[ch]) c->ch_checked[ch] = 0;
        if (k->n == 1) ui_toast(UI_TOAST_OK, _("Channel %d cleared"), k->first + 1);
        else ui_toast(UI_TOAST_OK, _("%d channels cleared"), k->n);
    } else if (rc == UI_SAVE_STALE) {
        ui_toast(UI_TOAST_WARN, _("Not deleted: the channels changed meanwhile"));
    } else {
        ui_toast(UI_TOAST_BAD, _("Not deleted: %s"), errs.n ? ui_tm(errs.e[0].msg) : _("error"));
    }
    chans_build(c);
    buttons_sync(c);
}

static int slot_local(chans_t *c, int ch);

/* Ask before deleting the cameras of the channels in `pick` (NULL: every
 * channel, Clear); channels without one are left out, and analog inputs:
 * the Mode puts those on their channels. */
static void rm_ask(chans_t *c, const char *pick)
{
    memset(&g_rm, 0, sizeof g_rm);
    g_rm.c = c;
    g_rm.first = -1;
    char list[160] = "";
    for (int ch = 0; ch < n_channels(); ++ch) {
        if ((pick && !pick[ch]) || slot_empty(c, ch) || slot_local(c, ch)) continue;
        g_rm.ch[ch] = 1;
        if (g_rm.first < 0) g_rm.first = ch;
        size_t l = strlen(list);
        if (l < sizeof list - 8) snprintf(list + l, sizeof list - l, "%s%d", g_rm.n ? ", " : "", ch + 1);
        ++g_rm.n;
    }
    if (!g_rm.n) return;
    char q[256];
    if (!pick)
        snprintf(q, sizeof q, ui_tn(g_rm.n, "Clear every channel? The %d camera is removed at once.",
                                    "Clear every channel? The %d cameras are removed at once."), g_rm.n);
    else if (g_rm.n == 1)
        snprintf(q, sizeof q, _("Delete the camera of channel %d? It is removed at once."), g_rm.first + 1);
    else
        snprintf(q, sizeof q, _("Delete the cameras of channels %s? They are removed at once."), list);
    ui_confirm(q, pick ? _("Delete") : _("Clear"), rm_now, &g_rm);
}

static void rm_one(chans_t *c, int ch)
{
    char pick[UI_MAX_CHANNELS] = { 0 };
    pick[ch] = 1;
    rm_ask(c, pick);
}

/* A row's Op: edit (the camera form, a new camera on an empty channel),
 * delete its camera (asked first), + on an empty one; and its Diag. */
static int btn_ch(lv_event_t *e) { return (int)(intptr_t)lv_obj_get_user_data(lv_event_get_current_target(e)); }

static void edit_open(chans_t *c, int ch);

static void edit_cb(lv_event_t *e)
{
    chans_t *c = lv_event_get_user_data(e);
    edit_open(c, btn_ch(e));
}

static void x_cb(lv_event_t *e) { rm_one(lv_event_get_user_data(e), btn_ch(e)); }

static void plus_cb(lv_event_t *e) { plus_on(lv_event_get_user_data(e), btn_ch(e)); }

static void diag_open(chans_t *c, int ch);

static void diag_cb(lv_event_t *e) { diag_open(lv_event_get_user_data(e), btn_ch(e)); }

/* The camera's own image, encoding and OSD (ui_camset.c). */
static void camset_cb(lv_event_t *e)
{
    (void)lv_event_get_user_data(e);
    ui_camset_open(btn_ch(e), UI_CAMSET_ENCODING);
}

/* The toolbar's: the camera checked first, else the first there is. */
static void ipc_cb(lv_event_t *e)
{
    chans_t *c = lv_event_get_user_data(e);
    int ch = -1;
    for (int i = 0; i < n_channels() && ch < 0; ++i)
        if (c->ch_checked[i] && !slot_empty(c, i) && !slot_local(c, i)) ch = i;
    ui_camset_open(ch, UI_CAMSET_ENCODING);
}

/* Order: the channel's camera trades places with the one above or below
 * (an empty channel too), its settings and recordings going with it. */
static void move_ch(chans_t *c, int ch, int to)
{
    if (!M()->chan_swap || to < 0 || to >= n_channels() || slot_empty(c, ch)) return;
    char err[96] = "";
    if (M()->chan_swap(ch, to, c->gen, err, sizeof err) < 0) {
        ui_toast(UI_TOAST_BAD, _("Not moved: %s"), err[0] ? ui_tm(err) : _("error"));
    } else {
        char t = c->ch_checked[ch];
        c->ch_checked[ch] = c->ch_checked[to];
        c->ch_checked[to] = t;
        c->focus_ch = to;
    }
    chans_build(c);
    buttons_sync(c);
}

static void up_cb(lv_event_t *e) { move_ch(lv_event_get_user_data(e), btn_ch(e), btn_ch(e) - 1); }

static void down_cb(lv_event_t *e) { move_ch(lv_event_get_user_data(e), btn_ch(e), btn_ch(e) + 1); }

/* Enable: a camera off keeps its channel and settings, its tile empty. */
static void enable_set(chans_t *c, int ch, int on)
{
    ui_errors_t errs;
    slot_set_t set = { "enabled", "" };
    snprintf(set.val, sizeof set.val, "%d", on);
    ui_save_rc_t rc = slots_save(c, NULL, ch, &set, 1, &errs);
    if (rc == UI_SAVE_OK) ui_toast(UI_TOAST_OK, _("Channel %d %s"), ch + 1, on ? _("enabled") : _("disabled"));
    else if (rc == UI_SAVE_STALE) ui_toast(UI_TOAST_WARN, _("Not changed: the channels changed meanwhile"));
    else ui_toast(UI_TOAST_BAD, _("Not changed: %s"), errs.n ? ui_tm(errs.e[0].msg) : _("error"));
    chans_build(c);
    buttons_sync(c);
}

static void enable_cb(lv_event_t *e)
{
    lv_obj_t *sw = lv_event_get_current_target(e);
    enable_set(lv_event_get_user_data(e), (int)(intptr_t)lv_obj_get_user_data(sw),
               lv_obj_has_state(sw, LV_STATE_CHECKED));
}

static int slot_local(chans_t *c, int ch)
{
    char buf[16];
    slot_value(c, ch, "protocol", buf, sizeof buf);
    return !strcmp(buf, "capture");
}

/* A channel row's children. */
enum { CH_NUM, CH_TICK, CH_IP, CH_OP, CH_PROTO, CH_STATE, CH_NAME, CH_DIAG };

/* The header's check box shows whether every channel is checked. */
static void all_sync(chans_t *c)
{
    int n = n_channels(), on = n > 0;
    for (int ch = 0; ch < n; ++ch)
        if (!c->ch_checked[ch]) on = 0;
    if (on != (lv_obj_get_child(c->ch_all, 0) != NULL)) tick_set(c->ch_all, on);
}

/* ... and checks every channel, or none when every one is. */
static void all_cb(lv_event_t *e)
{
    chans_t *c = lv_event_get_user_data(e);
    int n = n_channels(), all = n > 0;
    for (int ch = 0; ch < n; ++ch)
        if (!c->ch_checked[ch]) all = 0;
    for (int ch = 0; ch < n; ++ch) {
        c->ch_checked[ch] = (char)!all;
        lv_obj_t *row = lv_obj_get_child(c->chans, ch);
        if (row) tick_set(lv_obj_get_child(row, CH_TICK), !all);
    }
    buttons_sync(c);
}

static void chan_toggle(chans_t *c, lv_obj_t *row)
{
    int ch = (int)(intptr_t)lv_obj_get_user_data(row);
    if (ch < 0 || ch >= UI_MAX_CHANNELS) return;
    c->ch_checked[ch] = !c->ch_checked[ch];
    tick_set(lv_obj_get_child(row, CH_TICK), c->ch_checked[ch]);
    buttons_sync(c);
}

/* A click on the row, or Enter or Space on it (the keyboard's Space is
 * Enter outside a text field): the channel checked or not. */
static void chan_click_cb(lv_event_t *e)
{
    chan_toggle(lv_event_get_user_data(e), lv_event_get_current_target(e));
}

static void chan_key_cb(lv_event_t *e)
{
    chans_t *c = lv_event_get_user_data(e);
    lv_obj_t *row = lv_event_get_target(e);
    int ch = (int)(intptr_t)lv_obj_get_user_data(row);
    uint32_t k = lv_event_get_key(e);
    if (k == ' ') chan_toggle(c, row);
    else if (k == 'e' || k == 'E') edit_open(c, ch);
    else if (k == LV_KEY_DEL) rm_one(c, ch);
    else if (k == 'a' || k == 'A' || k == '+') plus_on(c, ch);
    else if ((k == 'd' || k == 'D') && !slot_empty(c, ch)) diag_open(c, ch);
    else if ((k == 's' || k == 'S') && !slot_empty(c, ch) && M()->camset) ui_camset_open(ch, UI_CAMSET_ENCODING);
    else if (k == 'u' || k == 'U') move_ch(c, ch, ch - 1);
    else if (k == 'j' || k == 'J') move_ch(c, ch, ch + 1);
}

static void chans_build(chans_t *c)
{
    lv_obj_t *t = c->chans;
    int32_t sy = lv_obj_get_scroll_y(t);
    /* The keyboard's row stays its row (the table is built anew when the
     * channels change). */
    int focus = c->target;
    for (uint32_t i = 0; i < lv_obj_get_child_count(t); ++i)
        if (lv_obj_has_state(lv_obj_get_child(t, (int32_t)i), LV_STATE_FOCUSED)) focus = (int)i;
    /* A camera moved: the keyboard follows it. */
    if (c->focus_ch >= 0) focus = c->focus_ch;
    c->focus_ch = -1;
    lv_obj_clean(t);
    memset(c->state_cell, 0, sizeof c->state_cell);
    memset(c->name_cell, 0, sizeof c->name_cell);
    memset(c->where_cell, 0, sizeof c->where_cell);
    c->gen = M()->config_generation ? M()->config_generation() : 0;
    lv_obj_t *first = NULL;
    char url[1024], name[64], idx[8], host[128];
    for (int ch = 0; ch < n_channels(); ++ch) {
        lv_obj_t *r = trow(t, 0);
        lv_obj_set_user_data(r, (void *)(intptr_t)ch);
        lv_obj_add_event_cb(r, chan_click_cb, LV_EVENT_CLICKED, c);
        lv_obj_add_event_cb(r, chan_key_cb, LV_EVENT_KEY, c);
        if (!first || ch == focus) first = r;
        if (ch == c->target) {
            lv_obj_set_style_bg_color(r, UI_C(ACCENT), 0);
            lv_obj_set_style_bg_opa(r, LV_OPA_20, 0);
        }
        snprintf(idx, sizeof idx, "%d", ch + 1);
        tcell(r, idx, 28, ch == c->target ? UI_C(ACCENT) : UI_C(TEXT));
        tick_set(tick(r), c->ch_checked[ch]);
        slot_value(c, ch, "protocol", url, sizeof url);
        const ui_chan_t *st = ui_channel(ch);
        int empty = !url[0];
        if (empty) {
            tcell(r, _("Empty"), 150, UI_C(TEXT2));
        } else {
            slot_where(c, ch, url, host, sizeof host);
            lv_obj_t *wc = tcell(r, host, 150, UI_C(TEXT));
            if (!strcmp(url, "capture")) {
                c->where_cell[ch] = wc;
                snprintf(c->where_txt[ch], sizeof c->where_txt[ch], "%s", host);
            }
        }
        lv_obj_t *op = icon_col(r, OP_COL);
        /* An analog input is the Mode's (Operation > Mode): its name and
         * switch to edit, nothing to delete. */
        int local = !strcmp(url, "capture");
        ibtn(op, &ui_icon_row_edit, VG_COLOR_TEXT, edit_cb, c, ch);
        if (empty) ibtn(op, &ui_icon_row_add, VG_COLOR_ACCENT, plus_cb, c, ch);
        else if (local) lv_obj_add_state(ibtn(op, &ui_icon_row_delete, VG_COLOR_BAD, x_cb, c, ch), LV_STATE_DISABLED);
        else ibtn(op, &ui_icon_row_delete, VG_COLOR_BAD, x_cb, c, ch);
        tcell(r, empty ? "-" : scheme_word(url), 78, empty ? UI_C(TEXT2) : UI_C(TEXT));
        c->state_cell[ch] = tcell(r, empty ? "-" : ui_chan_status_word(st), 150, empty ? UI_C(TEXT2) : state_color(st));
        lv_obj_set_width(c->state_cell[ch], state_px());
        if (empty) {
            tcell(r, "-", 0, UI_C(TEXT2));
            icon_col(r, 48);
            icon_col(r, 64);
            icon_col(r, OP_COL);
            icon_col(r, 64);
            continue;
        }
        slot_value(c, ch, "name", name, sizeof name);
        int named = name[0] != 0;
        if (!named) ui_chan_title(ch, name, sizeof name);
        lv_obj_t *nc = tcell(r, name, 0, UI_C(TEXT));
        if (!named) c->name_cell[ch] = nc;
        /* A local input has no link to look at. */
        lv_obj_t *b = ibtn(icon_col(r, 48), &ui_icon_row_diag, VG_COLOR_TEXT, diag_cb, c, ch);
        if (!M()->diag_start || !strcmp(url, "capture")) lv_obj_add_state(b, LV_STATE_DISABLED);
        /* A local input has no settings of its own to set. */
        b = ibtn(icon_col(r, 64), &ui_icon_row_camset, VG_COLOR_TEXT, camset_cb, c, ch);
        if (!M()->camset || !strcmp(url, "capture")) lv_obj_add_state(b, LV_STATE_DISABLED);
        /* Order: not an analog input's (the Mode's place), nor past one. */
        lv_obj_t *oc = icon_col(r, OP_COL);
        lv_obj_t *ub = ibtn(oc, &ui_icon_row_up, VG_COLOR_TEXT, up_cb, c, ch);
        lv_obj_t *db = ibtn(oc, &ui_icon_row_down, VG_COLOR_TEXT, down_cb, c, ch);
        if (!M()->chan_swap || local || ch == 0 || slot_local(c, ch - 1)) lv_obj_add_state(ub, LV_STATE_DISABLED);
        if (!M()->chan_swap || local || ch + 1 >= n_channels() || slot_local(c, ch + 1))
            lv_obj_add_state(db, LV_STATE_DISABLED);
        char en[8];
        slot_value(c, ch, "enabled", en, sizeof en);
        lv_obj_t *sw = lv_switch_create(icon_col(r, 64));
        lv_obj_set_size(sw, UI_PX(40), UI_PX(22));
        lv_obj_set_user_data(sw, (void *)(intptr_t)ch);
        if (strcmp(en, "0")) lv_obj_add_state(sw, LV_STATE_CHECKED);
        ui_focus_style(sw);
        lv_obj_add_event_cb(sw, enable_cb, LV_EVENT_VALUE_CHANGED, c);
    }
    if (first) ui_gridnav_focus(t, first);
    lv_obj_scroll_to_y(t, sy, LV_ANIM_OFF);
    all_sync(c);
}

/* The states only, every poll. */
static void chans_states(chans_t *c)
{
    for (int ch = 0; ch < n_channels(); ++ch) {
        lv_obj_t *l = c->state_cell[ch];
        if (!l || slot_empty(c, ch)) continue;
        const ui_chan_t *st = ui_channel(ch);
        label_set(l, ui_chan_status_word(st), state_color(st));
        if (c->where_cell[ch]) {
            char w[128];
            slot_where(c, ch, "capture", w, sizeof w);
            if (strcmp(c->where_txt[ch], w)) {
                snprintf(c->where_txt[ch], sizeof c->where_txt[ch], "%s", w);
                lv_label_set_text(c->where_cell[ch], w);
            }
        }
        if (c->name_cell[ch]) {
            char name[64];
            ui_chan_title(ch, name, sizeof name);
            if (strcmp(lv_label_get_text(c->name_cell[ch]), name)) lv_label_set_text(c->name_cell[ch], name);
        }
    }
}

/* kbit/s as Mbit/s: one decimal, none for a round number (the maximum). */
static void mbps(char *out, size_t cap, unsigned kbps, int round)
{
    if (round && kbps % 1000 == 0) snprintf(out, cap, "%u", kbps / 1000);
    else snprintf(out, cap, "%u.%u", (kbps + 50) / 1000, (kbps + 50) % 1000 / 100);
}

/* Each stream's rate into its average, every poll; the figures shown
 * move every BW_SHOW_MS (the first at once). 1 when they did. */
static int bw_sample(chans_t *c)
{
    uint32_t now = lv_tick_get();
    double a = 1;                       /* the first sample is the average */
    if (c->bw_seeded) {
        uint32_t dt = now - c->bw_t;
        a = (double)dt / (BW_TAU_MS + dt);
    }
    for (int ch = 0; ch < n_channels(); ++ch) {
        const ui_chan_t *st = ui_channel(ch);
        c->bw_avg[ch][0] += (st->main_kbps - c->bw_avg[ch][0]) * a;
        c->bw_avg[ch][1] += (st->sub_kbps - c->bw_avg[ch][1]) * a;
    }
    c->bw_t = now;
    if (c->bw_seeded && now - c->bw_shown_t < BW_SHOW_MS) return 0;
    c->bw_seeded = 1;
    c->bw_shown_t = now;
    for (int ch = 0; ch < n_channels(); ++ch)
        for (int k = 0; k < 2; ++k) c->bw_shown[ch][k] = (unsigned)(c->bw_avg[ch][k] + 0.5);
    return 1;
}

/* What the cameras bring in, every stream, against what the chip is
 * rated for: amber from 80 %, red over it. */
static void bw_sync(chans_t *c)
{
    unsigned now = 0, max = M()->max_in_kbps;
    for (int ch = 0; ch < n_channels(); ++ch) now += c->bw_shown[ch][0] + c->bw_shown[ch][1];
    char a[16], b[16], t[48];
    mbps(a, sizeof a, now, 0);
    if (max) {
        mbps(b, sizeof b, max, 1);
        snprintf(t, sizeof t, _("%s / %s Mbit/s"), a, b);
    } else {
        snprintf(t, sizeof t, _("%s Mbit/s"), a);
    }
    lv_color_t col = !max ? UI_C(TEXT)
                   : now > max ? UI_C(BAD)
                   : (unsigned long long)now * 10 >= (unsigned long long)max * 8 ? UI_C(WARN) : UI_C(TEXT);
    label_set(c->bw, t, col);
}

/* ---- the channel pane's buttons --------------------------------------------------------- */

static void clear_all_cb(lv_event_t *e) { rm_ask(lv_event_get_user_data(e), NULL); }

static void delete_cb(lv_event_t *e)
{
    chans_t *c = lv_event_get_user_data(e);
    rm_ask(c, c->ch_checked);
}

/* ---- Reorder: every channel as a tile, dragged into a new order --------------------- */

/* The window: a tile per channel the device has, in the order being made
 * (pos i shows the camera of channel order[i] now), its picture or
 * "Empty"; a tile dragged onto another, or clicked and then the other,
 * trades places with it; an analog input stays (its place is the Mode's).
 * Apply saves the whole order at once (chan_reorder): each camera keeps
 * its settings and recordings, the schedules, groups and rules naming it
 * follow. */
#define RO_POLL_MS 300

static struct {
    chans_t          *c;
    lv_obj_t         *grid, *hint;
    lv_obj_t         *tile[UI_MAX_CHANNELS], *img[UI_MAX_CHANNELS], *name[UI_MAX_CHANNELS], *from[UI_MAX_CHANNELS];
    int               order[UI_MAX_CHANNELS], n, sel, drag, over, tw, th;
    int               dropped;                  /* a drag just ended on another tile: its click is not one */
    char              have[UI_MAX_CHANNELS];   /* by channel: its picture is set (1) or will not come (-1) */
    lv_image_dsc_t    dsc[UI_MAX_CHANNELS];     /* by channel */
    lv_timer_t       *timer;
    unsigned  gen;              /* the configuration the window opened on */
} g_ro;

static int ro_local(int ch) { return g_ro.c && slot_local(g_ro.c, ch); }

/* Tile `pos` shows the camera of channel order[pos]. */
static void ro_tile_set(int pos)
{
    int ch = g_ro.order[pos];
    lv_obj_t *t = g_ro.tile[pos];
    char name[64] = "", from[32] = "";
    int empty = slot_empty(g_ro.c, ch);
    /* The name the Channels list shows, else CAMn. */
    if (empty) snprintf(name, sizeof name, _("Empty"));
    else slot_value(g_ro.c, ch, "name", name, sizeof name);
    if (!empty && !name[0]) ui_chan_title(ch, name, sizeof name);    /* the camera's title, else CAMn */
    char num[96];
    snprintf(num, sizeof num, "%d  %s%s", pos + 1, ro_local(ch) ? LV_SYMBOL_EYE_CLOSE " " : "", name);
    label_set(g_ro.name[pos], num, empty ? UI_C(TEXT2) : UI_C(TEXT));
    if (ch != pos && !empty) snprintf(from, sizeof from, _("was %d"), ch + 1);
    label_set(g_ro.from[pos], from, UI_C(ACCENT));
    if (g_ro.have[ch] == 1) {
        lv_image_set_src(g_ro.img[pos], &g_ro.dsc[ch]);
        lv_obj_remove_flag(g_ro.img[pos], LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(g_ro.img[pos], LV_OBJ_FLAG_HIDDEN);
    }
    lv_color_t edge = pos == g_ro.sel ? UI_C(ACCENT) : pos == g_ro.over ? UI_C(ACCENT) : UI_C(LINE);
    lv_obj_set_style_border_color(t, edge, 0);
    lv_obj_set_style_border_width(t, pos == g_ro.sel || pos == g_ro.over ? 3 : 1, 0);
    lv_obj_set_style_opa(t, pos == g_ro.drag && g_ro.over >= 0 ? LV_OPA_50 : LV_OPA_COVER, 0);
}

static void ro_tiles_set(void)
{
    for (int i = 0; i < g_ro.n; ++i) ro_tile_set(i);
    int moved = 0;
    for (int i = 0; i < g_ro.n; ++i) moved += g_ro.order[i] != i;
    int local = 0;
    for (int i = 0; i < g_ro.n; ++i) local |= ro_local(i);
    char h[320];
    /* Outside the recorder a camera is its channel's number (RTSP /chN,
     * ONVIF profiles, a CMS's NETIP channels, a webhook's {camera}). */
    if (moved) snprintf(h, sizeof h, ui_tn(moved, "%d channel in a new place: Apply saves the order. Clients that ask for a "
                                     "channel by number (RTSP, ONVIF, CMS) then get its new camera.", "%d channels in a new place: Apply saves the order. Clients that ask for a "
                                     "channel by number (RTSP, ONVIF, CMS) then get its new camera."),
                        moved);
    else snprintf(h, sizeof h, _("Drag a channel onto another to trade places, or click one and then the other.%s"),
                  local ? _(" Analog inputs (" LV_SYMBOL_EYE_CLOSE ") stay where the Mode puts them.") : "");
    label_set(g_ro.hint, h, moved ? UI_C(ACCENT) : UI_C(TEXT2));
}

/* Positions a and b trade what they show, unless an analog input is in
 * either. */
static void ro_trade(int a, int b)
{
    if (a == b || a < 0 || b < 0 || a >= g_ro.n || b >= g_ro.n) return;
    if (ro_local(g_ro.order[a]) || ro_local(g_ro.order[b])) {
        ui_toast(UI_TOAST_WARN, _("An analog input stays where the Mode puts it"));
        return;
    }
    int t = g_ro.order[a];
    g_ro.order[a] = g_ro.order[b];
    g_ro.order[b] = t;
}

/* The tile under the pointer, or -1. */
static int ro_pos_at(void)
{
    lv_indev_t *in = lv_indev_active();
    if (!in) return -1;
    lv_point_t p;
    lv_indev_get_point(in, &p);
    for (int i = 0; i < g_ro.n; ++i) {
        lv_area_t a;
        lv_obj_get_coords(g_ro.tile[i], &a);
        if (p.x >= a.x1 && p.x <= a.x2 && p.y >= a.y1 && p.y <= a.y2) return i;
    }
    return -1;
}

static void ro_tile_cb(lv_event_t *e)
{
    int pos = (int)(intptr_t)lv_event_get_user_data(e);
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        g_ro.drag = pos;
        g_ro.over = -1;
        g_ro.dropped = 0;
    } else if (code == LV_EVENT_PRESSING && g_ro.drag >= 0) {
        int at = ro_pos_at();
        int over = at >= 0 && at != g_ro.drag ? at : -1;
        if (over != g_ro.over) {
            int was = g_ro.over;
            g_ro.over = over;
            if (was >= 0) ro_tile_set(was);
            if (over >= 0) ro_tile_set(over);
            ro_tile_set(g_ro.drag);
        }
    } else if (code == LV_EVENT_RELEASED && g_ro.drag >= 0) {
        int from = g_ro.drag, to = g_ro.over;
        g_ro.drag = g_ro.over = -1;
        if (to >= 0) {
            ro_trade(from, to);
            g_ro.sel = -1;
            g_ro.dropped = 1;
        }
        ro_tiles_set();
    } else if (code == LV_EVENT_CLICKED) {
        /* A click (or Enter): the first picks a tile, the second trades
         * with it; the same one again lets go. */
        if (g_ro.dropped) {
            g_ro.dropped = 0;
            return;
        }
        if (g_ro.sel < 0) g_ro.sel = pos;
        else {
            ro_trade(g_ro.sel, pos);
            g_ro.sel = -1;
        }
        ro_tiles_set();
    }
}

/* The pictures as they come (each asked of the model at the tile's size). */
static void ro_poll_cb(lv_timer_t *t)
{
    (void)t;
    if (!M()->chan_picture) return;
    int waiting = 0;
    for (int ch = 0; ch < g_ro.n; ++ch) {
        if (g_ro.have[ch] || slot_empty(g_ro.c, ch)) continue;
        ui_pic_t pic;
        int rc = M()->chan_picture(ch, g_ro.tw, g_ro.th, &pic);
        if (rc == 0) {
            ++waiting;
            continue;
        }
        g_ro.have[ch] = rc == 1 ? 1 : -1;
        if (rc == 1) {
            lv_image_dsc_t *d = &g_ro.dsc[ch];
            memset(d, 0, sizeof *d);
            d->header.magic = LV_IMAGE_HEADER_MAGIC;
            d->header.cf = LV_COLOR_FORMAT_XRGB8888;
            d->header.w = (uint32_t)pic.w;
            d->header.h = (uint32_t)pic.h;
            d->header.stride = (uint32_t)pic.w * 4;
            d->data = (const uint8_t *)pic.px;
            d->data_size = (uint32_t)pic.w * (uint32_t)pic.h * 4;
        }
        for (int pos = 0; pos < g_ro.n; ++pos)
            if (g_ro.order[pos] == ch) ro_tile_set(pos);
    }
    if (!waiting && g_ro.timer) {
        lv_timer_delete(g_ro.timer);
        g_ro.timer = NULL;
    }
}

static void ro_gone_cb(lv_event_t *e)
{
    (void)e;
    if (g_ro.timer) lv_timer_delete(g_ro.timer);
    g_ro.timer = NULL;
    if (M()->chan_pictures_drop) M()->chan_pictures_drop();
    g_ro.c = NULL;
}

static void ro_reset_cb(lv_event_t *e)
{
    (void)e;
    for (int i = 0; i < g_ro.n; ++i) g_ro.order[i] = i;
    g_ro.sel = g_ro.drag = g_ro.over = -1;
    ro_tiles_set();
}

static void ro_cancel_cb(lv_event_t *e)
{
    (void)e;
    ui_popup_close();
}

static void ro_apply_cb(lv_event_t *e)
{
    (void)e;
    chans_t *c = g_ro.c;
    int moved = 0;
    for (int i = 0; i < g_ro.n; ++i) moved += g_ro.order[i] != i;
    if (!moved || !c) {
        ui_popup_close();
        return;
    }
    char err[96] = "";
    /* Over the channels the window opened on: the page may have been
     * rebuilt meanwhile (c->gen moved), the tiles not. */
    if (M()->chan_reorder(g_ro.order, g_ro.n, g_ro.gen, err, sizeof err) < 0) {
        ui_toast(UI_TOAST_BAD, _("Not reordered: %s"), err[0] ? ui_tm(err) : _("error"));
        return;
    }
    ui_toast(UI_TOAST_OK, _("Channels reordered: recordings and settings went with their cameras"));
    /* The check marks go with their cameras, as the Order arrows' do. */
    char was[sizeof c->ch_checked];
    memcpy(was, c->ch_checked, sizeof was);
    for (int i = 0; i < g_ro.n && i < (int)sizeof was; ++i) c->ch_checked[i] = was[g_ro.order[i]];
    ui_popup_close();
    chans_build(c);
    buttons_sync(c);
}

static void reorder_cb(lv_event_t *e)
{
    chans_t *c = lv_event_get_user_data(e);
    if (!M()->chan_reorder) return;
    memset(&g_ro, 0, sizeof g_ro);
    g_ro.gen = M()->config_generation ? M()->config_generation() : 0;
    g_ro.c = c;
    g_ro.n = n_channels();
    g_ro.sel = g_ro.drag = g_ro.over = -1;
    for (int i = 0; i < g_ro.n; ++i) g_ro.order[i] = i;

    lv_obj_t *panel = ui_popup_open(NULL, 1120);
    ui_popup_modal();                   /* a stray click outside does not throw the order away */
    lv_obj_set_style_pad_all(panel, VG_SPACE_LG, 0);
    lv_obj_set_style_pad_row(panel, VG_SPACE_MD, 0);
    lv_obj_set_style_border_color(panel, UI_C(ACCENT), 0);
    lv_obj_add_event_cb(panel, ro_gone_cb, LV_EVENT_DELETE, NULL);
    ui_label(panel, _("Reorder channels"), VG_FONT_LG_LV, UI_C(TEXT));
    g_ro.hint = ui_label(panel, "", VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_set_width(g_ro.hint, LV_PCT(100));

    /* As square a grid as holds them all, 16:9 tiles as large as fit. */
    int cols = 1;
    while (cols * cols < g_ro.n) ++cols;
    int rows = (g_ro.n + cols - 1) / cols, gap = UI_PX(6);
    int gw = UI_PX(1120) - 2 * VG_SPACE_LG, gh = lv_display_get_vertical_resolution(NULL) - UI_PX(220);
    int tw = (gw - gap * (cols - 1)) / cols, th = tw * 9 / 16;
    if (th * rows + gap * (rows - 1) > gh) {
        th = (gh - gap * (rows - 1)) / rows;
        tw = th * 16 / 9;
    }
    g_ro.tw = tw;
    g_ro.th = th;
    g_ro.grid = lv_obj_create(panel);
    ui_plain(g_ro.grid);
    lv_obj_remove_flag(g_ro.grid, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(g_ro.grid, tw * cols + gap * (cols - 1), th * rows + gap * (rows - 1));
    lv_obj_set_layout(g_ro.grid, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(g_ro.grid, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_row(g_ro.grid, gap, 0);
    lv_obj_set_style_pad_column(g_ro.grid, gap, 0);
    lv_obj_set_style_align(g_ro.grid, LV_ALIGN_CENTER, 0);
    for (int i = 0; i < g_ro.n; ++i) {
        lv_obj_t *t = lv_obj_create(g_ro.grid);
        ui_plain(t);
        lv_obj_set_size(t, tw, th);
        lv_obj_set_style_bg_color(t, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(t, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(t, 1, 0);
        lv_obj_set_style_radius(t, VG_RADIUS_SM, 0);
        lv_obj_set_style_clip_corner(t, true, 0);
        lv_obj_remove_flag(t, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(t, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_PRESS_LOCK);
        ui_focus_style(t);
        g_ro.img[i] = lv_image_create(t);
        lv_obj_center(g_ro.img[i]);
        lv_obj_add_flag(g_ro.img[i], LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(g_ro.img[i], LV_OBJ_FLAG_CLICKABLE);
        g_ro.name[i] = ui_label(t, "", VG_FONT_SM_LV, UI_C(TEXT));
        lv_obj_set_width(g_ro.name[i], tw - UI_PX(12));
        lv_label_set_long_mode(g_ro.name[i], LV_LABEL_LONG_DOT);
        lv_obj_align(g_ro.name[i], LV_ALIGN_BOTTOM_LEFT, UI_PX(6), -UI_PX(4));
        lv_obj_set_style_bg_color(g_ro.name[i], lv_color_black(), 0);
        lv_obj_set_style_bg_opa(g_ro.name[i], LV_OPA_60, 0);
        g_ro.from[i] = ui_label(t, "", VG_FONT_SM_LV, UI_C(ACCENT));
        lv_obj_align(g_ro.from[i], LV_ALIGN_TOP_RIGHT, -UI_PX(6), UI_PX(4));
        lv_obj_set_style_bg_color(g_ro.from[i], lv_color_black(), 0);
        lv_obj_set_style_bg_opa(g_ro.from[i], LV_OPA_70, 0);
        lv_obj_set_style_pad_hor(g_ro.from[i], UI_PX(4), 0);
        static const lv_event_code_t ev[] = { LV_EVENT_PRESSED, LV_EVENT_PRESSING, LV_EVENT_RELEASED,
                                              LV_EVENT_CLICKED };
        for (unsigned k = 0; k < sizeof ev / sizeof ev[0]; ++k)
            lv_obj_add_event_cb(t, ro_tile_cb, ev[k], (void *)(intptr_t)i);
        g_ro.tile[i] = t;
    }

    lv_obj_t *row = row_box(panel, VG_SPACE_SM);
    lv_obj_t *gapb = lv_obj_create(row);
    ui_plain(gapb);
    lv_obj_set_size(gapb, 1, 1);
    lv_obj_set_flex_grow(gapb, 1);
    lv_obj_t *reset = ui_btn(row, LV_SYMBOL_REFRESH, _("Reset"));
    lv_obj_add_event_cb(reset, ro_reset_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *no = ui_btn(row, NULL, _("Cancel"));
    lv_obj_add_event_cb(no, ro_cancel_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *ok = ui_btn(row, LV_SYMBOL_OK, _("Apply"));
    ui_btn_accent(ok);
    lv_obj_add_event_cb(ok, ro_apply_cb, LV_EVENT_CLICKED, NULL);
    ui_popup_focus(g_ro.grid, g_ro.tile[0], LV_GRIDNAV_CTRL_NONE);
    ui_popup_focus(row, ok, LV_GRIDNAV_CTRL_ROLLOVER);
    ui_popup_focus_obj(g_ro.grid);
    ro_tiles_set();
    ui_popup_place(NULL);
    ro_poll_cb(NULL);
    g_ro.timer = lv_timer_create(ro_poll_cb, RO_POLL_MS, NULL);
}

/* ---- Title: every channel's name in one window ----------------------------------------
 *
 * A field per channel, in columns. Editable: a camera that is online and
 * whose own title can be changed (its OSD name, camset over NETIP or
 * ONVIF), once it has been read; the others are greyed (empty, off,
 * offline, a camera with no title to set). Save writes the camera's title
 * and vigil's name for the channel; the cameras' answers come as toasts
 * after the window closes (the worker takes them one at a time). */
#define TT_POLL_MS 250

enum { TT_GREY, TT_READING, TT_EDIT };

typedef struct {
    chans_t     *c;
    int          n;
    lv_obj_t    *ta[UI_MAX_CHANNELS], *osk, *note;
    char         state[UI_MAX_CHANNELS], asked[UI_MAX_CHANNELS];
    unsigned short polls[UI_MAX_CHANNELS];      /* ticks spent asking, then waiting */
    unsigned     gen[UI_MAX_CHANNELS];
    int          name_len[UI_MAX_CHANNELS];
    char         orig[UI_MAX_CHANNELS][UI_CS_NAME];  /* as shown when read */
    char         cam[UI_MAX_CHANNELS][UI_CS_NAME];   /* the camera's own, as read */
    lv_timer_t  *timer;
    unsigned     cfg_gen;           /* the configuration the window opened on */
} tt_t;

static tt_t g_tt;

/* The writes after Save: what is left, polled until each camera answers. */
static struct {
    char        want[UI_MAX_CHANNELS], queued[UI_MAX_CHANNELS];
    unsigned    gen[UI_MAX_CHANNELS];
    unsigned short tries[UI_MAX_CHANNELS];
    char        name[UI_MAX_CHANNELS][UI_CS_NAME];      /* the title to write */
    ui_cs_set_t *set;
    int         ok, bad;
    lv_timer_t  *timer;
} g_tw;

/* The most bytes a title may have: the camera's and vigil's own (a
 * channel's name: 31). */
static int tt_limit(int ch)
{
    return g_tt.name_len[ch] < 31 ? g_tt.name_len[ch] : 31;
}

static int tt_live(int ch)
{
    const ui_chan_t *st = ui_channel(ch);
    return st && st->status == UI_CH_LIVE;
}

static void tt_grey(int ch, const char *why)
{
    lv_obj_t *ta = g_tt.ta[ch];
    lv_obj_add_state(ta, LV_STATE_DISABLED);
    lv_obj_remove_flag(ta, LV_OBJ_FLAG_CLICKABLE);
    if (!lv_textarea_get_text(ta)[0]) lv_textarea_set_placeholder_text(ta, why);
    g_tt.state[ch] = TT_GREY;
}

static void tt_poll_cb(lv_timer_t *t)
{
    (void)t;
    const ui_camset_t *cs = M()->camset;
    ui_cs_t *info = malloc(sizeof *info);
    if (!info) return;
    int reading = 0;
    for (int ch = 0; ch < g_tt.n; ++ch) {
        if (g_tt.state[ch] != TT_READING) continue;
        ++reading;
        /* Not taken in 10 s, or not answered in 30 s after: greyed, not
         * "reading..." for ever (a camera the worker does not know, a
         * queue that stays full). */
        ++g_tt.polls[ch];
        if (!g_tt.asked[ch]) {                  /* the worker's queue is short: asked as it empties */
            cs->get(ch, info);
            g_tt.gen[ch] = info->gen;
            if (cs->read(ch) == 0) {
                g_tt.asked[ch] = 1;
                g_tt.polls[ch] = 0;
            } else if (g_tt.polls[ch] > 10000 / TT_POLL_MS) {
                --reading;
                tt_grey(ch, _("not read (the camera settings are busy)"));
            }
            continue;
        }
        cs->get(ch, info);
        if (info->gen == g_tt.gen[ch] || info->state == UI_CS_BUSY) {
            if (g_tt.polls[ch] > 30000 / TT_POLL_MS) {
                --reading;
                tt_grey(ch, _("no answer from the camera"));
            }
            continue;
        }
        --reading;
        if (info->state != UI_CS_READY) {
            tt_grey(ch, info->error[0] ? _("not read") : _("no camera settings"));
            continue;
        }
        if (info->caps.osd.name_len <= 0) {
            tt_grey(ch, _("its title cannot be set"));
            continue;
        }
        g_tt.name_len[ch] = info->caps.osd.name_len;
        snprintf(g_tt.cam[ch], sizeof g_tt.cam[ch], "%s", info->set.osd.name);
        lv_obj_t *ta = g_tt.ta[ch];
        /* vigil's name where one is set, else the camera's */
        if (!lv_textarea_get_text(ta)[0]) lv_textarea_set_text(ta, info->set.osd.name);
        snprintf(g_tt.orig[ch], sizeof g_tt.orig[ch], "%s", lv_textarea_get_text(ta));
        lv_textarea_set_max_length(ta, (uint32_t)tt_limit(ch));    /* characters: bytes checked on Save */
        lv_obj_remove_state(ta, LV_STATE_DISABLED);
        lv_obj_add_flag(ta, LV_OBJ_FLAG_CLICKABLE);
        ui_popup_focus_add(ta);
        g_tt.state[ch] = TT_EDIT;
    }
    free(info);
    lv_label_set_text(g_tt.note, reading ? _("Reading the cameras' titles...") : "");
    if (!reading && g_tt.timer) {
        lv_timer_delete(g_tt.timer);
        g_tt.timer = NULL;
    }
}

static void tt_gone_cb(lv_event_t *e)
{
    (void)e;
    if (g_tt.timer) lv_timer_delete(g_tt.timer);
    g_tt.timer = NULL;
    g_tt.osk = NULL;
}

static void tw_poll_cb(lv_timer_t *t)
{
    (void)t;
    const ui_camset_t *cs = M()->camset;
    ui_cs_t *info = malloc(sizeof *info);
    if (!info) return;
    int left = 0;
    for (int ch = 0; ch < UI_MAX_CHANNELS; ++ch) {
        if (!g_tw.want[ch]) continue;
        ++left;
        cs->get(ch, info);
        if (!g_tw.queued[ch]) {
            /* The camera's OSD as it is now (another page may have changed
             * it since the window read it), only its name ours. */
            const char *why = NULL;
            if (++g_tw.tries[ch] > 10000 / TT_POLL_MS) why = _("not taken (the camera settings are busy)");
            else if (info->state == UI_CS_BUSY) continue;
            else if (info->state != UI_CS_READY) why = _("its settings could not be read");
            if (!why) {
                g_tw.set[ch] = info->set;
                snprintf(g_tw.set[ch].osd.name, sizeof g_tw.set[ch].osd.name, "%s", g_tw.name[ch]);
                g_tw.gen[ch] = info->gen;
                if (cs->write(ch, UI_CS_PART_OSD, &info->set, &g_tw.set[ch]) == 0) {
                    g_tw.queued[ch] = 1;
                    g_tw.tries[ch] = 0;
                }
                continue;
            }
            g_tw.want[ch] = 0;
            --left;
            ++g_tw.bad;
            ui_toast(UI_TOAST_BAD, _("CAM%d: title not written to the camera: %s"), ch + 1, ui_tm(why));
            continue;
        }
        if (info->gen == g_tw.gen[ch] || info->state == UI_CS_BUSY) {
            if (++g_tw.tries[ch] <= 60000 / TT_POLL_MS) continue;
        }
        g_tw.want[ch] = 0;
        --left;
        /* Written only when it reads back as that title: a result that is
         * not this write's (another read or write came first) does not
         * count as one. */
        if (info->state == UI_CS_READY && !info->n_refused && info->verified == 1 &&
            !strcmp(info->set.osd.name, g_tw.name[ch]))
            ++g_tw.ok;
        else {
            ++g_tw.bad;
            ui_toast(UI_TOAST_BAD, _("CAM%d: title not written to the camera: %s"), ch + 1,
                     info->n_refused ? ui_tm(info->refused[0]) : info->error[0] ? ui_tm(info->error)
                     : info->mismatch[0] ? info->mismatch : _("it does not read back as written"));
        }
    }
    free(info);
    if (left) return;
    if (g_tw.ok) ui_toast(g_tw.bad ? UI_TOAST_WARN : UI_TOAST_OK, ui_tn(g_tw.ok, "Titles written to %d camera", "Titles written to %d cameras"), g_tw.ok);
    lv_timer_delete(g_tw.timer);
    g_tw.timer = NULL;
    free(g_tw.set);
    g_tw.set = NULL;
}

/* Save: the changed names into the channels' configuration at once, then
 * the cameras' titles through the worker. */
static void tt_save_cb(lv_event_t *e)
{
    (void)e;
    chans_t *c = g_tt.c;
    const char *vals[UI_MAX_CHANNELS] = { 0 };
    char names[UI_MAX_CHANNELS][UI_CS_NAME];
    int changed = 0, too_long = -1;
    for (int ch = 0; ch < g_tt.n; ++ch) {
        if (g_tt.state[ch] != TT_EDIT) continue;
        /* unchanged, and the camera has it too: a title the camera
         * refused before is written again */
        if (!strcmp(lv_textarea_get_text(g_tt.ta[ch]), g_tt.orig[ch]) &&
            !strcmp(g_tt.orig[ch], g_tt.cam[ch]))
            continue;
        /* bytes, before any copy: the camera's limit and vigil's own
         * (a channel's name, 31); a letter past ASCII is 2 or 3 */
        const char *text = lv_textarea_get_text(g_tt.ta[ch]);
        if ((int)strlen(text) > tt_limit(ch)) {
            too_long = ch;
            break;
        }
        snprintf(names[ch], sizeof names[ch], "%s", text);
        vals[ch] = names[ch];
        ++changed;
    }
    if (too_long >= 0) {
        ui_toast(UI_TOAST_WARN, _("CAM%d: %d bytes at most (a letter past ASCII is 2 or 3)"), too_long + 1,
                 tt_limit(too_long));
        ui_popup_focus_obj(g_tt.ta[too_long]);
        return;
    }
    if (!changed) {
        ui_popup_close();
        return;
    }
    /* Room for the cameras' writes first: nothing is saved without it. */
    if (!g_tw.set) {
        g_tw.set = calloc(UI_MAX_CHANNELS, sizeof *g_tw.set);
        g_tw.ok = g_tw.bad = 0;
        if (!g_tw.set) {
            ui_toast(UI_TOAST_BAD, _("Not saved: out of memory"));
            return;
        }
    }
    /* Over the configuration the window was opened on: the page may have
     * been rebuilt meanwhile, another camera on a channel. */
    ui_errors_t errs;
    ui_save_rc_t rc = slots_save_names(c, vals, g_tt.cfg_gen, &errs);
    if (rc != UI_SAVE_OK) {
        ui_toast(rc == UI_SAVE_STALE ? UI_TOAST_WARN : UI_TOAST_BAD, _("Not saved: %s"),
                 rc == UI_SAVE_STALE ? _("the channels changed meanwhile") : errs.n ? ui_tm(errs.e[0].msg) : _("error"));
        if (!g_tw.timer) {
            free(g_tw.set);
            g_tw.set = NULL;
        }
        return;
    }
    /* the cameras' own titles: queued after any writes still going */
    for (int ch = 0; ch < g_tt.n; ++ch) {
        if (!vals[ch]) continue;
        snprintf(g_tw.name[ch], sizeof g_tw.name[ch], "%s", vals[ch]);
        g_tw.want[ch] = 1;
        g_tw.queued[ch] = 0;
        g_tw.tries[ch] = 0;
    }
    if (!g_tw.timer) g_tw.timer = lv_timer_create(tw_poll_cb, TT_POLL_MS, NULL);
    ui_toast(UI_TOAST_OK, ui_tn(changed, "%d title saved; writing to the camera", "%d titles saved; writing to the cameras"), changed);
    ui_popup_close();
    chans_build(c);
}

static void tt_cancel_cb(lv_event_t *e)
{
    (void)e;
    ui_popup_close();
}

static void tt_click_cb(lv_event_t *e)
{
    if (!ui_keyboard_in_use() && g_tt.osk) ui_osk_show(g_tt.osk, lv_event_get_target(e), 0);
}

static void tt_osk_cb(lv_event_t *e)
{
    ui_osk_hide(lv_event_get_target(e));
}

static void title_cb(lv_event_t *e)
{
    chans_t *c = lv_event_get_user_data(e);
    memset(&g_tt, 0, sizeof g_tt);
    g_tt.c = c;
    g_tt.n = n_channels();
    g_tt.cfg_gen = M()->config_generation ? M()->config_generation() : 0;
    int cols = g_tt.n <= 8 ? 2 : g_tt.n <= 24 ? 3 : 4;
    lv_obj_t *panel = ui_popup_open(NULL, UI_PX(cols == 2 ? 560 : cols == 3 ? 820 : 1000));
    lv_obj_set_style_pad_all(panel, VG_SPACE_XL, 0);
    lv_obj_set_style_pad_row(panel, VG_SPACE_MD, 0);
    lv_obj_set_style_border_color(panel, UI_C(ACCENT), 0);
    lv_obj_add_event_cb(panel, tt_gone_cb, LV_EVENT_DELETE, NULL);
    ui_label(panel, _("Channel titles"), VG_FONT_LG_LV, UI_C(TEXT));
    lv_obj_t *hl = ui_label(panel, _("The name each camera draws on its picture and the screen shows. "
                                   "Only online cameras that let it be changed can be edited."),
                            VG_FONT_SM_LV, UI_C(TEXT2));
    lv_label_set_long_mode(hl, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(hl, LV_PCT(100));
    lv_obj_t *grid = lv_obj_create(panel);
    ui_plain(grid);
    ui_ring_room(grid);
    lv_obj_set_size(grid, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_max_height(grid, UI_PX(440), 0);
    lv_obj_set_layout(grid, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(grid, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_row(grid, VG_SPACE_SM, 0);
    lv_obj_set_style_pad_column(grid, VG_SPACE_LG, 0);
    int reading = 0;
    for (int ch = 0; ch < g_tt.n; ++ch) {
        lv_obj_t *cell = lv_obj_create(grid);
        ui_plain(cell);
        lv_obj_set_size(cell, lv_pct(100 / cols - 2), LV_SIZE_CONTENT);
        lv_obj_set_layout(cell, LV_LAYOUT_FLEX);
        lv_obj_set_flex_flow(cell, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(cell, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(cell, VG_SPACE_SM, 0);
        char lab[12], name[64];
        snprintf(lab, sizeof lab, "CH%02d", ch + 1);
        lv_obj_t *l = ui_label(cell, lab, VG_FONT_SM_LV, UI_C(TEXT2));
        lv_obj_set_width(l, UI_PX(44));
        lv_obj_t *ta = lv_textarea_create(cell);
        g_tt.ta[ch] = ta;
        lv_textarea_set_one_line(ta, 1);
        lv_obj_set_flex_grow(ta, 1);
        lv_obj_set_style_text_font(ta, VG_FONT_SM_LV, 0);
        lv_obj_add_event_cb(ta, tt_click_cb, LV_EVENT_CLICKED, NULL);
        ui_focus_style(ta);
        int empty = slot_empty(c, ch);
        name[0] = 0;
        if (!empty) {
            slot_value(c, ch, "name", name, sizeof name);
            if (!name[0] && !tt_live(ch)) ui_chan_title(ch, name, sizeof name);
        }
        lv_textarea_set_text(ta, name);
        const ui_chan_t *st = ui_channel(ch);
        if (empty) tt_grey(ch, _("empty"));
        else if (!tt_live(ch)) tt_grey(ch, st ? ui_chan_status_word(st) : _("offline"));
        else if (!M()->camset || (M()->chan_analog && M()->chan_analog(ch))) tt_grey(ch, _("its title cannot be set"));
        else {
            lv_obj_add_state(ta, LV_STATE_DISABLED);
            lv_obj_remove_flag(ta, LV_OBJ_FLAG_CLICKABLE);
            lv_textarea_set_placeholder_text(ta, _("reading..."));
            g_tt.state[ch] = TT_READING;
            ++reading;
        }
    }
    g_tt.note = ui_label(panel, "", VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_t *row = lv_obj_create(panel);
    ui_plain(row);
    ui_ring_room(row);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(row, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, VG_SPACE_MD, 0);
    lv_obj_t *no = ui_btn(row, NULL, _("Cancel"));
    lv_obj_add_event_cb(no, tt_cancel_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *ok = ui_btn(row, LV_SYMBOL_OK, _("Save"));
    ui_btn_accent(ok);
    lv_obj_add_event_cb(ok, tt_save_cb, LV_EVENT_CLICKED, NULL);
    ui_popup_focus(row, ok, LV_GRIDNAV_CTRL_ROLLOVER);
    g_tt.osk = ui_osk_create(lv_obj_get_parent(panel));
    if (g_tt.osk) {
        lv_obj_add_event_cb(g_tt.osk, tt_osk_cb, LV_EVENT_READY, NULL);
        lv_obj_add_event_cb(g_tt.osk, tt_osk_cb, LV_EVENT_CANCEL, NULL);
    }
    ui_popup_place(NULL);
    if (reading) {
        g_tt.timer = lv_timer_create(tt_poll_cb, TT_POLL_MS, NULL);
        tt_poll_cb(NULL);
    }
}

static void creds(const chans_t *c, const char **user, const char **pass);

/* ---- Diag: a camera's link ------------------------------------------------------------ */

/* The window: what the model's prober says, read every DIAG_POLL_MS; the
 * camera's bitrate is the bandwidth's figure (averaged, moving every
 * BW_SHOW_MS), its streams the channel's states. Closed (Close, back, a
 * click outside), the probing stops. */
#define DIAG_POLL_MS 250

static struct {
    chans_t   *c;
    int        ch;
    lv_obj_t  *panel, *how, *note, *err, *graph, *rate, *main_s, *sub_s;
    lv_obj_t  *val[5];              /* min, avg, max, jitter, loss */
    lv_timer_t *timer;
    ui_diag_t  d;
    unsigned   gen, rate_t;
} g_diag;

/* Microseconds as milliseconds: "0.42 ms", "12.3 ms", "143 ms"; "-". */
static void ms_text(char *out, size_t cap, int us)
{
    if (us < 0) snprintf(out, cap, "-");
    else if (us < 10000) snprintf(out, cap, _("%d.%02d ms"), us / 1000, us % 1000 / 10);
    else if (us < 100000) snprintf(out, cap, _("%d.%d ms"), us / 1000, us % 1000 / 100);
    else snprintf(out, cap, _("%d ms"), (us + 500) / 1000);
}

/* The graph's top: 1, 2 or 5 x 10^n ms, the first above the highest
 * round trip (with an eighth of room); 1 ms at least. */
static int graph_top_us(const ui_diag_t *d)
{
    static const int m[] = { 1, 2, 5 };
    int max = 0;
    for (int i = 0; i < d->n; ++i)
        if (d->rtt_us[i] > max) max = d->rtt_us[i];
    long need = max + max / 8;
    for (long dec = 1000; dec < 100000000; dec *= 10)
        for (int k = 0; k < 3; ++k)
            if (m[k] * dec >= need) return (int)(m[k] * dec);
    return 100000000;
}

static void diag_line(lv_layer_t *layer, int x1, int y1, int x2, int y2, lv_color_t col, int w)
{
    lv_draw_line_dsc_t l;
    lv_draw_line_dsc_init(&l);
    l.color = col;
    l.width = w;
    l.round_start = l.round_end = 1;
    l.p1 = (lv_point_precise_t){ x1, y1 };
    l.p2 = (lv_point_precise_t){ x2, y2 };
    lv_draw_line(layer, &l);
}

/* The round trips of the window, newest at the right; a lost probe is a
 * red mark at the top. */
static void graph_draw_cb(lv_event_t *e)
{
    lv_layer_t *layer = lv_event_get_layer(e);
    const ui_diag_t *d = &g_diag.d;
    lv_area_t a;
    lv_obj_get_content_coords(lv_event_get_current_target(e), &a);
    int w = lv_area_get_width(&a), h = lv_area_get_height(&a);
    int top = graph_top_us(d);
    for (int g = 0; g <= 2; ++g) {
        int y = a.y2 - h * g / 2;
        diag_line(layer, a.x1, y, a.x2, y, UI_C(LINE), 1);
    }
    char t[24];
    ms_text(t, sizeof t, top);
    lv_draw_label_dsc_t ld;
    lv_draw_label_dsc_init(&ld);
    ld.color = UI_C(TEXT2);
    ld.font = VG_FONT_SM_LV;
    ld.text = t;
    ld.text_local = 1;
    lv_area_t ta = { a.x1 + UI_PX(4), a.y1 + UI_PX(2), a.x1 + UI_PX(160), a.y1 + UI_PX(2) + lv_font_get_line_height(ld.font) };
    lv_draw_label(layer, &ld, &ta);
    int px = -1, py = 0;
    for (int i = 0; i < d->n; ++i) {
        int x = a.x1 + (int)((long)(w - 1) * (UI_DIAG_HIST - d->n + i) / (UI_DIAG_HIST - 1));
        int v = d->rtt_us[i];
        if (v < 0) {
            diag_line(layer, x, a.y1, x, a.y1 + h / 4, UI_C(BAD), UI_PX(2));
            px = -1;
            continue;
        }
        int y = a.y2 - (int)((long long)v * h / top);
        if (y < a.y1) y = a.y1;
        if (px >= 0) diag_line(layer, px, py, x, y, UI_C(ACCENT), UI_PX(2));
        else diag_line(layer, x, y, x, y, UI_C(ACCENT), UI_PX(2));
        px = x;
        py = y;
    }
}

/* One stream's state in words: "Live, H.265 1920x1080 25 fps". */
static void stream_text(const ui_chan_t *st, int sub, char *out, size_t cap)
{
    ui_chan_t one;
    memset(&one, 0, sizeof one);
    one.configured = 1;
    one.status = sub ? st->sub_status : st->main_status;
    snprintf(one.state, sizeof one.state, "%s", sub ? st->sub_state : st->main_state);
    if (sub && one.status == UI_CH_EMPTY) {
        snprintf(out, cap, _("not running"));
        return;
    }
    /* Each stream's own codec, size and rate, on the screen or not. */
    unsigned w = sub ? st->sub_w : st->main_w, h = sub ? st->sub_h : st->main_h, fps = sub ? st->sub_fps : st->main_fps;
    const char *codec = sub ? st->sub_codec : st->main_codec;
    if (!strcmp(st->view, sub ? "sub" : "main")) {      /* the one on the screen: what its decoder saw */
        if (!codec[0]) codec = st->codec;
        if (!fps) fps = st->fps;
    }
    if (one.status == UI_CH_LIVE && w)
        snprintf(out, cap, _("%s, %s %ux%u %u fps"), ui_chan_status_word(&one), codec[0] ? codec : "?", w, h, fps);
    else snprintf(out, cap, "%s", ui_chan_status_word(&one));
}

static void diag_rate(void)
{
    chans_t *c = g_diag.c;
    int ch = g_diag.ch;
    char t[160], a[16], b[16], m[16];
    unsigned mk = c->bw_shown[ch][0], sk = c->bw_shown[ch][1];
    mbps(m, sizeof m, mk + sk, 0);
    mbps(a, sizeof a, mk, 0);
    mbps(b, sizeof b, sk, 0);
    snprintf(t, sizeof t, _("%s Mbit/s  (main %s, sub %s)"), m, a, b);
    label_set(g_diag.rate, t, UI_C(TEXT));
    const ui_chan_t *st = ui_channel(ch);
    stream_text(st, 0, t, sizeof t);
    label_set(g_diag.main_s, t, st->main_status == UI_CH_LIVE ? UI_C(OK) : UI_C(TEXT2));
    stream_text(st, 1, t, sizeof t);
    label_set(g_diag.sub_s, t, st->sub_status == UI_CH_LIVE ? UI_C(OK) : UI_C(TEXT2));
}

static void diag_show(void)
{
    const ui_diag_t *d = &g_diag.d;
    char t[160];
    if (d->method[0]) snprintf(t, sizeof t, _("%s  by %s"), d->target, d->method);
    else snprintf(t, sizeof t, "%s", d->running ? d->target : _("Not probing"));
    label_set(g_diag.how, t, UI_C(TEXT2));
    label_set(g_diag.note, d->note, UI_C(WARN));
    label_set(g_diag.err, d->error, UI_C(BAD));
    /* Each line there only when it says something. */
    lv_obj_t *opt[] = { g_diag.note, g_diag.err };
    for (int k = 0; k < 2; ++k) {
        int empty = !lv_label_get_text(opt[k])[0];
        if (empty != lv_obj_has_flag(opt[k], LV_OBJ_FLAG_HIDDEN)) {
            if (empty) lv_obj_add_flag(opt[k], LV_OBJ_FLAG_HIDDEN);
            else lv_obj_remove_flag(opt[k], LV_OBJ_FLAG_HIDDEN);
        }
    }
    int v[4] = { d->min_us, d->avg_us, d->max_us, d->jitter_us };
    for (int k = 0; k < 4; ++k) {
        ms_text(t, sizeof t, v[k]);
        label_set(g_diag.val[k], t, UI_C(TEXT));
    }
    if (d->sent) snprintf(t, sizeof t, _("%d.%d %%  (%d of %d)"), d->loss_permille / 10, d->loss_permille % 10, d->lost, d->sent);
    else snprintf(t, sizeof t, "-");
    label_set(g_diag.val[4], t, d->lost ? UI_C(BAD) : UI_C(TEXT));
    lv_obj_invalidate(g_diag.graph);
}

static void diag_poll_cb(lv_timer_t *t)
{
    (void)t;
    if (!g_diag.panel) return;
    if (M()->diag_get) M()->diag_get(&g_diag.d);
    if (g_diag.d.gen != g_diag.gen || !g_diag.d.running) {
        g_diag.gen = g_diag.d.gen;
        diag_show();
    }
    if (g_diag.c && g_diag.c->bw_shown_t != g_diag.rate_t) {
        g_diag.rate_t = g_diag.c->bw_shown_t;
        diag_rate();
    }
}

/* The window gone, however it was closed: the probing stops. (A popup
 * goes after the event that closed it: one opened meanwhile is not this
 * one, and keeps its probing.) */
static void diag_gone_cb(lv_event_t *e)
{
    if (lv_event_get_target(e) != g_diag.panel) return;
    if (M()->diag_stop) M()->diag_stop();
    if (g_diag.timer) lv_timer_delete(g_diag.timer);
    memset(&g_diag, 0, sizeof g_diag);
}

static void diag_close_cb(lv_event_t *e)
{
    (void)e;
    ui_popup_close();
}

/* "Label: value" in a column of the stats row. */
static lv_obj_t *stat(lv_obj_t *row, const char *label)
{
    lv_obj_t *col = lv_obj_create(row);
    ui_plain(col);
    lv_obj_set_size(col, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(col, 1);
    lv_obj_set_layout(col, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    ui_label(col, label, VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_t *v = ui_label(col, "-", VG_FONT_MD_LV, UI_C(TEXT));
    ui_tnum(v);
    return v;
}

static lv_obj_t *kv(lv_obj_t *panel, const char *k)
{
    lv_obj_t *r = row_box(panel, VG_SPACE_MD);
    lv_obj_t *l = ui_label(r, k, VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_set_width(l, UI_PX(120));
    lv_obj_t *v = ui_label(r, "", VG_FONT_SM_LV, UI_C(TEXT));
    lv_obj_set_flex_grow(v, 1);
    lv_label_set_long_mode(v, LV_LABEL_LONG_DOT);
    return v;
}

static void diag_open(chans_t *c, int ch)
{
    if (!M()->diag_start || ch < 0 || ch >= n_channels() || slot_empty(c, ch)) return;
    char err[96] = "";
    if (M()->diag_start(ch, err, sizeof err) < 0) {
        ui_toast(UI_TOAST_BAD, _("Diag: %s"), err[0] ? ui_tm(err) : _("cannot start"));
        return;
    }
    lv_obj_t *panel = ui_popup_open(NULL, 640);
    if (g_diag.timer) lv_timer_delete(g_diag.timer);    /* a window not yet gone */
    memset(&g_diag, 0, sizeof g_diag);
    g_diag.c = c;
    g_diag.ch = ch;
    g_diag.panel = panel;
    lv_obj_set_style_pad_all(panel, VG_SPACE_LG, 0);
    lv_obj_set_style_pad_row(panel, VG_SPACE_SM, 0);
    lv_obj_add_event_cb(panel, diag_gone_cb, LV_EVENT_DELETE, NULL);
    char t[96], ref[16];
    ui_chan_ref(ch, ref, sizeof ref);
    lv_obj_t *r = row_box(panel, VG_SPACE_SM);
    ui_icon(r, &ui_icon_row_diag, VG_COLOR_ACCENT);
    snprintf(t, sizeof t, _("%s: link diagnostics"), ref);
    ui_label(r, t, VG_FONT_LG_LV, UI_C(TEXT));
    g_diag.how = ui_label(panel, "", VG_FONT_SM_LV, UI_C(TEXT2));
    g_diag.note = ui_label(panel, "", VG_FONT_SM_LV, UI_C(WARN));
    lv_obj_set_width(g_diag.note, LV_PCT(100));
    lv_label_set_long_mode(g_diag.note, LV_LABEL_LONG_WRAP);
    lv_obj_t *sr = row_box(panel, VG_SPACE_MD);
    static const char *const names[5] = { N_("RTT min"), N_("avg"), N_("max"), N_("Jitter"), N_("Loss") };
    for (int k = 0; k < 5; ++k) g_diag.val[k] = stat(sr, _(names[k]));
    lv_obj_set_flex_grow(lv_obj_get_parent(g_diag.val[4]), 2);     /* "4.4 %  (2 of 45)" */
    g_diag.graph = lv_obj_create(panel);
    ui_plain(g_diag.graph);
    lv_obj_set_size(g_diag.graph, LV_PCT(100), UI_PX(120));
    lv_obj_set_style_bg_color(g_diag.graph, UI_C(BG), 0);
    lv_obj_set_style_bg_opa(g_diag.graph, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(g_diag.graph, VG_RADIUS_SM, 0);
    lv_obj_set_style_pad_all(g_diag.graph, VG_SPACE_XS, 0);
    lv_obj_add_event_cb(g_diag.graph, graph_draw_cb, LV_EVENT_DRAW_MAIN_END, NULL);
    ui_label(panel, _("The last 2 minutes, a probe a second; red: no answer"), VG_FONT_SM_LV, UI_C(TEXT2));
    g_diag.err = ui_label(panel, "", VG_FONT_SM_LV, UI_C(BAD));
    g_diag.rate = kv(panel, _("Bitrate"));
    g_diag.main_s = kv(panel, _("Main stream"));
    g_diag.sub_s = kv(panel, _("Sub stream"));
    lv_obj_t *br = row_box(panel, VG_SPACE_MD);
    lv_obj_set_flex_align(br, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_t *close = ui_btn(br, LV_SYMBOL_CLOSE, _("Close"));
    lv_obj_add_event_cb(close, diag_close_cb, LV_EVENT_CLICKED, NULL);
    ui_popup_focus(br, close, LV_GRIDNAV_CTRL_NONE);
    if (M()->diag_get) M()->diag_get(&g_diag.d);
    g_diag.gen = g_diag.d.gen;
    g_diag.rate_t = c->bw_shown_t;
    diag_show();
    diag_rate();
    g_diag.timer = lv_timer_create(diag_poll_cb, DIAG_POLL_MS, NULL);
    ui_popup_place(NULL);
}

/* ---- Preview: a device found, before it is added ------------------------------------ */

/* The popup: the model's worker brings the device's pictures with the
 * page's credentials; each new one is copied into the popup's buffer and
 * shown. Closed, the worker stops and the buffer goes. */
#define PREVIEW_POLL_MS 100
#define PREVIEW_W       640         /* the picture's box at 100 % */
#define PREVIEW_H       360

static struct {
    lv_obj_t      *panel, *box, *img, *msg;
    lv_timer_t    *timer;
    uint32_t      *px;
    int            w, h;
    size_t         cap;
    unsigned       have;
    lv_image_dsc_t dsc;
} g_pv;

static void preview_poll_cb(lv_timer_t *t)
{
    (void)t;
    if (!g_pv.panel || !M()->preview_get) return;
    ui_preview_t st;
    if (M()->preview_get(&st, g_pv.have, g_pv.px, g_pv.cap)) {
        g_pv.have = st.gen;
        lv_image_cache_drop(&g_pv.dsc);
        g_pv.dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
        g_pv.dsc.header.cf = LV_COLOR_FORMAT_XRGB8888;
        g_pv.dsc.header.w = (uint32_t)st.w;
        g_pv.dsc.header.h = (uint32_t)st.h;
        g_pv.dsc.header.stride = (uint32_t)st.w * 4;
        g_pv.dsc.data = (const uint8_t *)g_pv.px;
        g_pv.dsc.data_size = (uint32_t)(st.w * st.h * 4);
        lv_image_set_src(g_pv.img, &g_pv.dsc);
        lv_obj_center(g_pv.img);
        lv_obj_remove_flag(g_pv.img, LV_OBJ_FLAG_HIDDEN);
        lv_obj_invalidate(g_pv.img);
    }
    char m[192];
    lv_color_t col = UI_C(TEXT2);
    if (st.state == UI_PREVIEW_FAILED) {
        snprintf(m, sizeof m, _(LV_SYMBOL_WARNING "  No picture: %s"), ui_tm(st.msg));
        col = UI_C(BAD);
    } else if (st.state == UI_PREVIEW_LIVE) {
        snprintf(m, sizeof m, ui_tn(st.frames, "%s, %dx%d shown, %u picture%s%s", "%s, %dx%d shown, %u pictures%s%s"), st.how, st.w, st.h, st.frames, st.msg[0] ? "; " : "", ui_tm(st.msg));
        if (st.msg[0]) col = UI_C(WARN);
    } else {
        snprintf(m, sizeof m, LV_SYMBOL_REFRESH "  %s...", st.msg[0] ? ui_tm(st.msg) : _("connecting"));
    }
    label_set(g_pv.msg, m, col);
}

static void preview_gone_cb(lv_event_t *e)
{
    if (lv_event_get_target(e) != g_pv.panel) return;   /* as diag_gone_cb */
    if (M()->preview_stop) M()->preview_stop();
    if (g_pv.timer) lv_timer_delete(g_pv.timer);
    if (g_pv.img) lv_image_cache_drop(&g_pv.dsc);
    free(g_pv.px);
    memset(&g_pv, 0, sizeof g_pv);
}

static void preview_open(chans_t *c, int i)
{
    if (!M()->preview_start || i < 0 || i >= c->n_dev) return;
    const ui_disc_dev_t *d = &c->dev[i];
    const char *user, *pass;
    creds(c, &user, &pass);
    int bw = UI_PX(PREVIEW_W), bh = UI_PX(PREVIEW_H);
    size_t cap = (size_t)bw * (size_t)bh;
    /* Outside LVGL's heap: a picture is most of a megabyte. */
    uint32_t *px = malloc(cap * sizeof *px);
    char err[96] = "";
    if (!px || M()->preview_start(d->key, user, pass, bw, bh, err, sizeof err) < 0) {
        free(px);
        ui_toast(UI_TOAST_BAD, _("Preview: %s"), err[0] ? ui_tm(err) : _("out of memory"));
        return;
    }
    lv_obj_t *panel = ui_popup_open(NULL, PREVIEW_W + 48);
    if (g_pv.timer) lv_timer_delete(g_pv.timer);        /* a popup not yet gone: */
    if (g_pv.img) lv_obj_add_flag(g_pv.img, LV_OBJ_FLAG_HIDDEN);   /* its picture not drawn again */
    free(g_pv.px);
    memset(&g_pv, 0, sizeof g_pv);
    g_pv.panel = panel;
    g_pv.px = px;
    g_pv.cap = cap;
    lv_obj_set_style_pad_all(panel, VG_SPACE_LG, 0);
    lv_obj_set_style_pad_row(panel, VG_SPACE_SM, 0);
    lv_obj_add_event_cb(panel, preview_gone_cb, LV_EVENT_DELETE, NULL);
    lv_obj_t *r = row_box(panel, VG_SPACE_SM);
    ui_icon(r, &ui_icon_row_preview, VG_COLOR_ACCENT);
    char t[200];
    const char *who = d->model[0] ? d->model : d->name;
    snprintf(t, sizeof t, "%s%s%s%s%s", d->ip, d->vendor[0] || who[0] ? "  " : "", d->vendor,
             d->vendor[0] && who[0] ? " / " : "", who);
    lv_obj_t *tl = ui_label(r, t, VG_FONT_LG_LV, UI_C(TEXT));
    lv_obj_set_flex_grow(tl, 1);
    lv_label_set_long_mode(tl, LV_LABEL_LONG_DOT);
    g_pv.box = lv_obj_create(panel);
    ui_plain(g_pv.box);
    lv_obj_set_size(g_pv.box, bw, bh);
    lv_obj_set_style_bg_color(g_pv.box, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(g_pv.box, LV_OPA_COVER, 0);
    g_pv.img = lv_image_create(g_pv.box);
    lv_obj_add_flag(g_pv.img, LV_OBJ_FLAG_HIDDEN);
    g_pv.msg = ui_label(panel, "", VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_set_width(g_pv.msg, LV_PCT(100));
    lv_label_set_long_mode(g_pv.msg, LV_LABEL_LONG_DOT);
    snprintf(t, sizeof t, _("As user %s, the credentials Add would use"), user);
    ui_label(panel, t, VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_t *br = row_box(panel, VG_SPACE_MD);
    lv_obj_set_flex_align(br, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_t *close = ui_btn(br, LV_SYMBOL_CLOSE, _("Close"));
    lv_obj_add_event_cb(close, diag_close_cb, LV_EVENT_CLICKED, NULL);
    ui_popup_focus(br, close, LV_GRIDNAV_CTRL_NONE);
    preview_poll_cb(NULL);
    g_pv.timer = lv_timer_create(preview_poll_cb, PREVIEW_POLL_MS, NULL);
    ui_popup_place(NULL);
}

/* ---- adding ----------------------------------------------------------------------------- */

static void creds(const chans_t *c, const char **user, const char **pass)
{
    *user = lv_textarea_get_text(c->user);
    *pass = lv_textarea_get_text(c->pass);
    if (!**user) *user = "admin";
}

/* A search of anyone's runs (and could be stopped). */
static int scanning(const chans_t *c)
{
    return M()->disc_job && c->jb->running && c->jb->kind == UI_JOB_SCAN;
}

/* A search runs: stop it, and run what waits (q_wait) when it has ended.
 * 0 if nothing has to wait. */
static int scan_out_of_the_way(chans_t *c)
{
    if (!scanning(c) || !M()->disc_stop) return 0;
    M()->disc_stop();
    return 1;
}

/* The next device of the queue, until one starts: 1, or 0 when none is
 * left (each that could not start counted as not added). */
static int add_next(chans_t *c)
{
    const char *user, *pass;
    creds(c, &user, &pass);
    while (c->q_i < c->q_n) {
        char err[96] = "";
        int first = c->q_i == 0;
        int id = M()->disc_assign(c->queue[c->q_i++], first ? c->q_ch : 0, user, pass, first && c->q_replace, err,
                                  sizeof err);
        if (id >= 0) {
            c->job = (unsigned)id;
            return 1;
        }
        ++c->q_fail;
        snprintf(c->q_err, sizeof c->q_err, "%s", err[0] ? err : _("Cannot start"));
    }
    return 0;
}

/* The queue is through: how it went (`r`: the last job's result). */
static void queue_end(chans_t *c, const ui_disc_res_t *r)
{
    if (c->q_n == 1 && c->q_ok && r) ui_toast(UI_TOAST_OK, _("%s added to channel %d"), r->ip, r->channel);
    else if (c->q_n == 1) ui_toast(UI_TOAST_BAD, _("Not added: %s"), c->q_err);
    else if (c->q_fail) ui_toast(UI_TOAST_BAD, _("%d added, %d not: %s"), c->q_ok, c->q_fail, c->q_err);
    else ui_toast(UI_TOAST_OK, _("%d added"), c->q_ok);
    c->q_n = 0;
    c->n_checked = 0;
}

/* Start adding the `n` devices in c->queue, the first to channel `ch`
 * (1-based; 0: the first empty one); a search is stopped first. */
static void queue_start(chans_t *c, int n, int ch, int replace)
{
    c->q_n = n;
    c->q_i = c->q_ok = c->q_fail = 0;
    c->q_err[0] = 0;
    c->q_ch = ch;
    c->q_replace = replace;
    c->q_wait = scan_out_of_the_way(c);
    if (!c->q_wait && !add_next(c)) queue_end(c, NULL);
    buttons_sync(c);
}

static void assign_start(chans_t *c, const char *key, int ch, int replace)
{
    if (!M()->disc_assign) return;
    snprintf(c->queue[0], sizeof c->queue[0], "%s", key);
    queue_start(c, 1, ch, replace);
}

/* Add: the checked devices, each to the next empty channel; the first to
 * the channel the page was opened for, while it is empty. */
static void add_cb(lv_event_t *e)
{
    chans_t *c = lv_event_get_user_data(e);
    if (!c->n_checked || !M()->disc_assign) {
        ui_toast(UI_TOAST_WARN, _("Check the devices to add first"));
        return;
    }
    int n = 0;
    for (int k = 0; k < c->n_checked; ++k) {
        int i = device_index(c, c->checked[k]);
        if (i >= 0 && !c->dev[i].channel) snprintf(c->queue[n++], sizeof c->queue[0], "%s", c->checked[k]);
    }
    if (!n) {
        ui_toast(UI_TOAST_WARN, _("The devices checked are on channels already"));
        return;
    }
    queue_start(c, n, c->target >= 0 && slot_empty(c, c->target) ? c->target + 1 : 0, 0);
}

/* Select all: the rows shown (Show); all of them checked already, none. */
static void select_all_cb(lv_event_t *e)
{
    chans_t *c = lv_event_get_user_data(e);
    int all = c->n_shown && c->n_checked == c->n_shown;
    c->n_checked = 0;
    for (int k = 0; !all && k < c->n_shown; ++k)
        memcpy(c->checked[c->n_checked++], c->dev[c->shown[k]].key, sizeof c->checked[0]);
    devs_build(c);
    buttons_sync(c);
}

static void show_cb(lv_event_t *e)
{
    chans_t *c = lv_event_get_user_data(e);
    c->filter = (int)lv_dropdown_get_selected(c->show);
    lv_obj_scroll_to_y(c->devs, 0, LV_ANIM_OFF);
    devs_build(c);
    buttons_sync(c);
}

static void devices_load(chans_t *c, int sorted);
static void buttons_sync(chans_t *c);

/* The protocol list: its options with a check mark on those checked
 * (spaces as wide as the mark on the others, so the names line up), and
 * its own text: "All protocols", the names checked, or "No protocol". */
static void proto_sync(chans_t *c, uint32_t sel)
{
    static const char *const names[4] = { "NETIP", N_("DHIP (Dahua)"), "ONVIF", N_("SADP (Hikvision)") };
    const lv_font_t *f = lv_obj_get_style_text_font(c->proto, LV_PART_MAIN);
    int32_t mark = lv_font_get_glyph_width(f, 0xF00C, 0), space = lv_font_get_glyph_width(f, ' ', 0);
    int pad = space > 0 ? (int)((mark + space / 2) / space) : 2;
    char blank[16];
    snprintf(blank, sizeof blank, "%.*s", pad < 15 ? pad : 15, "               ");
    char opts[192];
    snprintf(opts, sizeof opts, _("%s All protocols"), c->proto_bits == PROTOS_ALL ? LV_SYMBOL_OK : blank);
    for (int i = 0; i < 4; ++i) {
        size_t n = strlen(opts);
        snprintf(opts + n, sizeof opts - n, "\n%s %s", (c->proto_bits & k_protos[i]) ? LV_SYMBOL_OK : blank, _(names[i]));
    }
    lv_dropdown_set_options(c->proto, opts);
    lv_dropdown_set_selected(c->proto, sel);
    if (c->proto_bits == PROTOS_ALL) snprintf(c->proto_text, sizeof c->proto_text, _("All protocols"));
    else if (!c->proto_bits) snprintf(c->proto_text, sizeof c->proto_text, _("No protocol"));
    else protos_text(c->proto_bits, c->proto_text, sizeof c->proto_text);
    lv_dropdown_set_text(c->proto, c->proto_text);
}

/* An option picked: checked or cleared (All protocols: all, or none when
 * all were), and the list stays open for the next one. */
static void proto_cb(lv_event_t *e)
{
    chans_t *c = lv_event_get_user_data(e);
    uint32_t sel = lv_dropdown_get_selected(c->proto);
    if (sel == 0) c->proto_bits = c->proto_bits == PROTOS_ALL ? 0 : PROTOS_ALL;
    else if (sel <= 4) c->proto_bits ^= k_protos[sel - 1];
    proto_sync(c, sel);
    buttons_sync(c);                    /* none checked: nothing to search */
    lv_dropdown_open(c->proto);
}

/* Search, or Stop while a search runs. */
static void search_cb(lv_event_t *e)
{
    chans_t *c = lv_event_get_user_data(e);
    if (scanning(c)) {
        if (M()->disc_stop) M()->disc_stop();
        return;
    }
    if (!M()->disc_scan) return;
    unsigned bits = protos_chosen(c);
    if (!bits) return;
    char err[96] = "";
    if (started(c, M()->disc_scan(bits, err, sizeof err), err) == 0) {
        /* A new search starts from the list in address order; what it
         * finds then goes to the end. */
        devices_load(c, 1);
        devs_build(c);
        if (M()->disc_job) M()->disc_job(c->jb);
    }
    buttons_sync(c);
}

/* Change IP, Mass change, Auto add: windows over the page (below). */
static void change_ip_open(chans_t *c, int dev);
static void mass_open(chans_t *c);
static void autoadd_open(chans_t *c);

/* One button for both: one device checked, its address (Change IP);
 * several, addresses one after another (Mass change). */
static void change_ip_cb(lv_event_t *e)
{
    chans_t *c = lv_event_get_user_data(e);
    if (!c->n_checked) return;
    scan_out_of_the_way(c);             /* its job starts later, from that window */
    if (c->n_checked > 1) {
        mass_open(c);
        return;
    }
    int i = device_index(c, c->checked[0]);
    if (i >= 0) change_ip_open(c, i);
}
static void setpw_open(chans_t *c);

static void setpw_cb(lv_event_t *e)
{
    chans_t *c = lv_event_get_user_data(e);
    if (!c->n_checked) return;
    scan_out_of_the_way(c);
    setpw_open(c);
}
static void autoadd_cb(lv_event_t *e)
{
    chans_t *c = lv_event_get_user_data(e);
    scan_out_of_the_way(c);
    autoadd_open(c);
}

static void settings_cb(lv_event_t *e)
{
    (void)e;
    for (int s = 0; s < M()->n_sections; ++s)
        if (!strcmp(M()->sections[s].key, "discovery")) ui_form_open(s, -1);
}

static void enable(lv_obj_t *o, int on)
{
    if (on == lv_obj_has_state(o, LV_STATE_DISABLED)) {
        if (on) lv_obj_remove_state(o, LV_STATE_DISABLED);
        else lv_obj_add_state(o, LV_STATE_DISABLED);
    }
}

static void buttons_sync(chans_t *c)
{
    /* A search does not make the page busy: what needs the job thread
     * stops it first. Another job (or one about to start) does. */
    int scan = scanning(c);
    int busy = 0;
    if (M()->disc_job && c->jb) busy = (c->jb->running && !scan) || (c->job && c->jb->id != c->job) || c->q_wait;
    enable(c->add, !busy && c->n_checked);
    enable(c->chip, !busy && c->n_checked && (c->n_checked == 1 || M()->disc_scan));
    {
        const char *w = c->n_checked > 1 ? _(LV_SYMBOL_EDIT "  Mass change...") : _(LV_SYMBOL_EDIT "  Change IP...");
        lv_obj_t *l = ui_btn_label(c->chip);
        if (strcmp(lv_label_get_text(l), w)) lv_label_set_text(l, w);
        /* Select all, or Select none while every row shown is checked. */
        const char *a = c->n_shown && c->n_checked == c->n_shown ? _(LV_SYMBOL_CLOSE "  Select none")
                                                                 : _(LV_SYMBOL_OK "  Select all");
        l = ui_btn_label(c->all);
        if (strcmp(lv_label_get_text(l), a)) lv_label_set_text(l, a);
    }
    enable(c->setpw, !busy && c->n_checked && M()->disc_password);
    enable(c->autoadd, !busy && M()->disc_scan && c->n_dev);
    enable(c->search, M()->disc_scan && (scan ? M()->disc_stop != NULL : !busy && protos_chosen(c)));
    const char *w = scan ? _(LV_SYMBOL_STOP "  Stop") : _(LV_SYMBOL_REFRESH "  Search");
    lv_obj_t *l = ui_btn_label(c->search);
    if (strcmp(lv_label_get_text(l), w)) lv_label_set_text(l, w);
    int stale = 0;
    for (int i = 0; i < c->n_dev; ++i) stale += c->dev[i].stale;
    char h[96];
    if (c->n_checked) snprintf(h, sizeof h, _("%d checked"), c->n_checked);
    else if (scan) h[0] = 0;                /* the status says how many so far */
    else if (stale) snprintf(h, sizeof h, _("%d found, %d did not answer"), c->n_dev - stale, stale);
    else snprintf(h, sizeof h, _("%d found"), c->n_dev);
    if (!c->n_checked && !scan && c->filter) {
        size_t l = strlen(h);
        snprintf(h + l, sizeof h - l, _(", %d shown"), c->n_shown);
    }
    if (strcmp(lv_label_get_text(c->hint), h)) lv_label_set_text(c->hint, h);

    /* The channel pane: its buttons act on the channels checked. */
    int cams_all = 0, cams, first;
    for (int ch = 0; ch < n_channels(); ++ch) cams_all += !slot_empty(c, ch);
    int n = chans_checked(c, &cams, &first);
    enable(c->clr, cams_all > 0);
    enable(c->del, cams > 0);
    enable(c->ttl, 1);                  /* every channel, in its window */
    all_sync(c);
    char t[160];
    if (n) snprintf(t, sizeof t, _("%d checked"), n);
    else if (c->target >= 0) snprintf(t, sizeof t, _("Channel %d: check a device above, then + on its row."), c->target + 1);
    else t[0] = 0;
    label_set(c->chint, t, c->target >= 0 && !n ? UI_C(ACCENT) : UI_C(TEXT2));
}

/* The same device as `d`, in got[] (not yet `used`): the same key, else,
 * one of them without a MAC, the same address (its key becomes the MAC
 * when a protocol that tells it answers). */
static int same_device(const ui_disc_dev_t *got, int n, const char *used, const ui_disc_dev_t *d)
{
    for (int j = 0; j < n; ++j)
        if (!used[j] && !strcmp(got[j].key, d->key)) return j;
    for (int j = 0; j < n; ++j)
        if (!used[j] && (!got[j].mac[0] || !d->mac[0]) && !strcmp(got[j].ip, d->ip)) return j;
    return -1;
}

/* The devices again. With `sorted`, in the model's order (by address);
 * else the rows keep their places: a device listed stays where it is
 * (merged with what it said since), a new one goes to the end, one gone
 * is taken out. */
/* ---- the devices' order: by any column, the address by default ------------------------ */

static int g_sort_col, g_sort_desc;     /* for dev_cmp (qsort has no user pointer) */

static uint32_t ip_num(const char *ip)
{
    unsigned a, b, c, d;
    return sscanf(ip, "%u.%u.%u.%u", &a, &b, &c, &d) == 4 ? a << 24 | b << 16 | c << 8 | d : 0;
}

static int dev_cmp(const void *x, const void *y)
{
    const ui_disc_dev_t *a = x, *b = y;
    int r = 0;
    char pa[48], pb[48];
    switch (g_sort_col) {
    case DEV_PORT: r = (a->port > b->port) - (a->port < b->port); break;
    case DEV_MAC: r = strcmp(a->mac, b->mac); break;
    case DEV_VENDOR: r = strcasecmp(a->vendor, b->vendor); break;
    case DEV_MODEL: r = strcasecmp(a->model, b->model); break;
    case DEV_HOST: r = strcasecmp(a->name, b->name); break;
    case DEV_PROTOS:
        protos_text(a->protos, pa, sizeof pa);
        protos_text(b->protos, pb, sizeof pb);
        r = strcmp(pa, pb);
        break;
    case DEV_STATUS: {
        /* New, then on a channel (by channel), then no answer. */
        int ka = a->stale ? 2 : a->channel ? 1 : 0, kb = b->stale ? 2 : b->channel ? 1 : 0;
        r = ka != kb ? ka - kb : a->channel - b->channel;
        break;
    }
    default: break;
    }
    if (g_sort_desc) r = -r;
    if (!r) {                           /* the address, then: always one order */
        uint32_t ia = ip_num(a->ip), ib = ip_num(b->ip);
        r = (ia > ib) - (ia < ib);
        if (g_sort_col == DEV_IP && g_sort_desc) r = -r;
    }
    return r;
}

static void devices_sort(chans_t *c)
{
    g_sort_col = c->sort_col;
    g_sort_desc = c->sort_desc;
    if (c->n_dev > 1) qsort(c->dev, (size_t)c->n_dev, sizeof c->dev[0], dev_cmp);
}

/* The header's sortable columns say which and which way. */
static void sort_marks(chans_t *c)
{
    if (!c->devh) return;
    for (int col = DEV_IP; col <= DEV_STATUS; ++col) {
        char t[48];
        snprintf(t, sizeof t, "%s%s", _(k_dev_cols[col].t),
                 col != c->sort_col ? "" : c->sort_desc ? "  " LV_SYMBOL_DOWN : "  " LV_SYMBOL_UP);
        lv_obj_t *l = lv_obj_get_child(c->devh, col);
        if (l && strcmp(lv_label_get_text(l), t)) lv_label_set_text(l, t);
    }
}

static void devs_build(chans_t *c);

/* A header clicked: by that column; again, the other way. */
static void sort_cb(lv_event_t *e)
{
    chans_t *c = lv_event_get_user_data(e);
    int col = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_current_target(e));
    if (col == c->sort_col) c->sort_desc = !c->sort_desc;
    else {
        c->sort_col = col;
        c->sort_desc = 0;
    }
    devices_sort(c);
    sort_marks(c);
    devs_build(c);
}

static void devices_load(chans_t *c, int sorted)
{
    static ui_disc_dev_t got[UI_DISC_MAX], out[UI_DISC_MAX];  /* the UI thread's only */
    if (M()->disc_gen) c->dev_gen = M()->disc_gen();         /* first: news after it shows next time */
    int n = M()->disc_devices ? M()->disc_devices(got, UI_DISC_MAX) : 0, k = 0;
    char used[UI_DISC_MAX] = { 0 };
    for (int i = 0; !sorted && i < c->n_dev; ++i) {
        int j = same_device(got, n, used, &c->dev[i]);
        if (j < 0) continue;
        used[j] = 1;
        for (int m = 0; m < c->n_checked; ++m)         /* a check follows a key that changed */
            if (!strcmp(c->checked[m], c->dev[i].key)) snprintf(c->checked[m], sizeof c->checked[0], "%s", got[j].key);
        out[k++] = got[j];
    }
    for (int j = 0; j < n; ++j)
        if (!used[j]) out[k++] = got[j];
    memcpy(c->dev, out, (size_t)k * sizeof *out);
    c->n_dev = k;
    devices_sort(c);
    /* Forget checks of devices no longer there. */
    int m = 0;
    for (int i = 0; i < c->n_checked; ++i)
        if (device_index(c, c->checked[i]) >= 0) memmove(c->checked[m++], c->checked[i], sizeof c->checked[0]);
    c->n_checked = m;
}

/* The devices, when the model says they changed (or, without disc_gen,
 * while a search runs); the channel table too if checks went away. */
static void devices_poll(chans_t *c)
{
    int news = M()->disc_gen ? M()->disc_gen() != c->dev_gen : scanning(c);
    if (!news) return;
    int checked = c->n_checked;
    devices_load(c, 0);
    devs_build(c);
    if (checked != c->n_checked) chans_build(c);
}

/* An assign job of the queue's ended: the next one, or the outcome. */
static void assign_done(chans_t *c)
{
    const ui_disc_job_t *j = c->jb;
    const ui_disc_res_t *r = j->n ? &j->r[0] : NULL;
    if (r && r->ok) ++c->q_ok;
    else {
        ++c->q_fail;
        if (c->q_n == 1) snprintf(c->q_err, sizeof c->q_err, "%.90s", r ? r->msg : j->msg);
        else snprintf(c->q_err, sizeof c->q_err, "%s: %.64s", r ? r->ip : "?", r ? ui_tm(r->msg) : ui_tm(j->msg));
    }
    if (!add_next(c)) queue_end(c, r);
}

/* A job of this page's ended. */
static void job_done(chans_t *c)
{
    ui_disc_job_t *j = c->jb;
    c->job = 0;
    if (j->kind == UI_JOB_ASSIGN && c->q_n) assign_done(c);
    devices_load(c, 0);
    devs_build(c);
    chans_build(c);
}

static void poll_cb(lv_timer_t *t)
{
    chans_t *c = lv_timer_get_user_data(t);
    if (M()->disc_job) {
        M()->disc_job(c->jb);
        const ui_disc_job_t *j = c->jb;
        char s[128];
        if (j->running && j->kind == UI_JOB_SCAN)
            snprintf(s, sizeof s, _(LV_SYMBOL_REFRESH " Searching (%d%%)... %d found"), j->progress, j->found);
        else if (j->running) snprintf(s, sizeof s, LV_SYMBOL_REFRESH " %s", ui_tm(j->msg));
        else s[0] = 0;                  /* the count beside it says how many */
        if (strcmp(lv_label_get_text(c->status), s)) lv_label_set_text(c->status, s);
        if (c->job && j->id == c->job && !j->running) job_done(c);
        if (c->q_wait && !j->running) {     /* the search stopped for an add has ended */
            c->q_wait = 0;
            if (!add_next(c)) queue_end(c, NULL);
        }
    }
    devices_poll(c);
    chans_states(c);
    if (bw_sample(c)) bw_sync(c);
    buttons_sync(c);
}

static void config_cb(lv_observer_t *o, lv_subject_t *s)
{
    (void)s;
    chans_t *c = lv_observer_get_user_data(o);
    devices_load(c, 0);             /* the Status column ("CH03") follows the cameras */
    devs_build(c);
    chans_build(c);
}

static int chans_back(ui_page_t *p) { return osk_back(((chans_t *)p->user)->kb); }

static void chans_close(ui_page_t *p)
{
    chans_t *c = p->user;
    if (g_diag.c == c) g_diag.c = NULL;         /* its window may go after the page */
    if (c->timer) lv_timer_delete(c->timer);
    if (g_ch == c) g_ch = NULL;
    lv_free(c->jb);
    lv_free(c);
}

/* Returning from a sub-page: what it changed shows. */
static void refresh_async(void *u)
{
    chans_t *c = u;
    if (g_ch != c) return;
    devices_load(c, 0);
    devs_build(c);
    chans_build(c);
}

static lv_obj_t *toolbar_btn(lv_obj_t *row, chans_t *c, const char *sym, const char *text, lv_event_cb_t cb)
{
    lv_obj_t *b = ui_btn(row, sym, text);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, c);
    lv_group_add_obj(c->page->group, b);
    return b;
}

void ui_channels_open(void) { ui_channels_open_at(-1); }

void ui_channels_open_at(int target)
{
    int sec = -1;
    for (int s = 0; s < M()->n_sections; ++s)
        if (!strcmp(M()->sections[s].key, "cameras")) sec = s;
    if (sec < 0) return;
    chans_t *c = lv_malloc_zeroed(sizeof *c);
    if (!c) return;
    c->jb = lv_malloc_zeroed(sizeof *c->jb);
    c->focus_ch = -1;
    ui_page_t *p = ui_page_push(_("Channels"));
    if (!p || !c->jb) {
        lv_free(c->jb);
        lv_free(c);
        return;
    }
    g_ch = c;
    c->page = p;
    c->sec = sec;
    c->target = target >= 0 && target < M()->channels && target < UI_MAX_CHANNELS ? target : -1;
    p->user = c;
    p->on_back = chans_back;
    p->on_close = chans_close;
    lv_obj_remove_flag(p->body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_all(p->body, VG_SPACE_LG, 0);
    lv_obj_set_style_pad_row(p->body, VG_SPACE_MD, 0);
    c->kb = osk_for(p);

    /* Search, and Channels below, sharing the page equally, both lists
     * scrolled inside: a search can find dozens of devices, a board has
     * 16 channels. */
    lv_obj_t *sp = pane(p->body);
    lv_obj_set_height(sp, 1);
    lv_obj_set_flex_grow(sp, 1);
    lv_obj_t *r1 = row_box(sp, VG_SPACE_SM);
    pane_title(r1, &ui_icon_search, _("Search"));
    /* The protocols asked: all by default. */
    c->proto = lv_dropdown_create(r1);
    lv_obj_set_width(c->proto, UI_PX(220));
    c->proto_bits = PROTOS_ALL;
    proto_sync(c, 0);
    ui_focus_style(c->proto);
    lv_group_add_obj(p->group, c->proto);
    lv_obj_add_event_cb(c->proto, proto_cb, LV_EVENT_VALUE_CHANGED, c);
    c->search = toolbar_btn(r1, c, LV_SYMBOL_REFRESH, _("Search"), search_cb);
    ui_btn_accent(c->search);
    lv_obj_t *gap = lv_obj_create(r1);
    ui_plain(gap);
    lv_obj_set_size(gap, 1, 1);
    lv_obj_set_flex_grow(gap, 1);
    c->add = toolbar_btn(r1, c, LV_SYMBOL_PLUS, _("Add"), add_cb);
    c->chip = toolbar_btn(r1, c, LV_SYMBOL_EDIT, _("Change IP..."), change_ip_cb);
    c->autoadd = toolbar_btn(r1, c, NULL, _("Auto add all"), autoadd_cb);
    lv_obj_move_to_index(ui_icon(c->autoadd, &ui_icon_btn_wand, VG_COLOR_TEXT), 0);
    lv_obj_set_style_pad_column(c->autoadd, VG_SPACE_SM, 0);
    c->setpw = toolbar_btn(r1, c, NULL, _("Set password"), setpw_cb);
    /* A key before the words (the label stays the button's first child). */
    lv_obj_move_to_index(ui_icon(c->setpw, &ui_icon_btn_key, VG_COLOR_TEXT), 0);
    lv_obj_set_style_pad_column(c->setpw, VG_SPACE_SM, 0);

    lv_obj_t *r2 = row_box(sp, VG_SPACE_SM);
    c->all = toolbar_btn(r2, c, LV_SYMBOL_OK, _("Select all"), select_all_cb);
    ui_label(r2, _("Show"), VG_FONT_SM_LV, UI_C(TEXT2));
    c->show = lv_dropdown_create(r2);
    lv_dropdown_set_options(c->show, _("All\nNot added\nAdded"));
    lv_obj_set_width(c->show, UI_PX(140));
    ui_focus_style(c->show);
    lv_group_add_obj(p->group, c->show);
    lv_obj_add_event_cb(c->show, show_cb, LV_EVENT_VALUE_CHANGED, c);
    c->hint = ui_label(r2, "", VG_FONT_SM_LV, UI_C(TEXT2));
    /* What the search does, or found, beside the count. */
    c->status = ui_label(r2, "", VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_set_width(c->status, 1);
    lv_obj_set_flex_grow(c->status, 1);
    lv_label_set_long_mode(c->status, LV_LABEL_LONG_DOT);
    ui_label(r2, _("Add with user"), VG_FONT_SM_LV, UI_C(TEXT2));
    c->user = field(r2, p, c->kb, "admin", 150, 0, NULL, 63);
    ui_label(r2, _("password"), VG_FONT_SM_LV, UI_C(TEXT2));
    c->pass = field(r2, p, c->kb, "", 170, 1, NULL, 127);

    c->devh = header(sp, k_dev_cols, sizeof k_dev_cols / sizeof k_dev_cols[0]);
    c->sort_col = DEV_IP;
    for (int col = DEV_IP; col <= DEV_STATUS; ++col) {
        lv_obj_t *l = lv_obj_get_child(c->devh, col);
        lv_obj_add_flag(l, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_user_data(l, (void *)(intptr_t)col);
        lv_obj_add_event_cb(l, sort_cb, LV_EVENT_CLICKED, c);
    }
    sort_marks(c);
    c->devs = table_rows(sp, 0);
    ui_gridnav(c->devs, LV_GRIDNAV_CTRL_NONE);
    lv_group_add_obj(p->group, c->devs);

    /* Channels */
    lv_obj_t *cp = pane(p->body);
    lv_obj_set_height(cp, 1);
    lv_obj_set_flex_grow(cp, 1);
    /* Its title, the bandwidth the cameras take against the chip's, a
     * hint, and the buttons for the channels checked (each row's Op has
     * its own edit and delete). */
    lv_obj_t *r3 = row_box(cp, VG_SPACE_SM);
    ui_label(r3, _("Channels"), VG_FONT_LG_LV, UI_C(TEXT));
    lv_obj_t *bl = ui_label(r3, _("Bandwidth"), VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_set_style_margin_left(bl, VG_SPACE_MD, 0);
    c->bw = ui_label(r3, "", VG_FONT_MD_LV, UI_C(TEXT));
    c->chint = ui_label(r3, "", VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_set_style_pad_left(c->chint, VG_SPACE_MD, 0);    /* not a margin: flex does not count a
                                                                 * growing item's (the buttons spill) */
    lv_obj_set_width(c->chint, 1);
    lv_obj_set_flex_grow(c->chint, 1);
    lv_label_set_long_mode(c->chint, LV_LABEL_LONG_DOT);
    c->clr = toolbar_btn(r3, c, LV_SYMBOL_TRASH, _("Clear"), clear_all_cb);
    c->del = toolbar_btn(r3, c, LV_SYMBOL_CLOSE, _("Delete"), delete_cb);
    c->ttl = toolbar_btn(r3, c, LV_SYMBOL_KEYBOARD, _("Title"), title_cb);
    c->reorder = toolbar_btn(r3, c, LV_SYMBOL_SHUFFLE, _("Reorder"), reorder_cb);
    if (!M()->chan_reorder) lv_obj_add_state(c->reorder, LV_STATE_DISABLED);
    lv_obj_t *ipc = toolbar_btn(r3, c, LV_SYMBOL_SETTINGS, _("IPC Settings"), ipc_cb);
    if (!M()->camset) lv_obj_add_state(ipc, LV_STATE_DISABLED);
    /* A little lower than the search pane's: four channels without scrolling. */
    lv_obj_t *cb[] = { c->clr, c->del, c->ttl, c->reorder, ipc };
    for (int i = 0; i < 5; ++i) lv_obj_set_height(cb[i], UI_PX(32));
    lv_obj_t *ch_h = header(cp, k_ch_cols, sizeof k_ch_cols / sizeof k_ch_cols[0]);
    lv_obj_set_width(lv_obj_get_child(ch_h, CH_STATE), state_px());
    /* Its check box: every channel, or none. */
    lv_obj_delete(lv_obj_get_child(ch_h, CH_TICK));
    c->ch_all = tick(ch_h);
    lv_obj_move_to_index(c->ch_all, CH_TICK);
    lv_obj_add_flag(c->ch_all, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(c->ch_all, VG_SPACE_XS);
    lv_obj_add_style(c->ch_all, &ui_st_focus, LV_STATE_FOCUSED);
    lv_obj_add_event_cb(c->ch_all, all_cb, LV_EVENT_CLICKED, c);
    lv_group_add_obj(p->group, c->ch_all);
    c->chans = table_rows(cp, 0);
    lv_subject_add_observer_obj(&ui_subj_config, config_cb, c->chans, c);
    ui_gridnav(c->chans, LV_GRIDNAV_CTRL_NONE);
    lv_group_add_obj(p->group, c->chans);

    for (int s = 0; s < M()->n_sections; ++s)
        if (!strcmp(M()->sections[s].key, "discovery")) {
            lv_obj_t *b = ui_btn(p->actions, LV_SYMBOL_SETTINGS, _("Search settings"));
            lv_obj_add_event_cb(b, settings_cb, LV_EVENT_CLICKED, c);
        }

    devices_load(c, 1);
    devs_build(c);
    chans_build(c);
    if (M()->disc_job) M()->disc_job(c->jb);
    bw_sample(c);
    bw_sync(c);
    buttons_sync(c);
    c->timer = lv_timer_create(poll_cb, POLL_MS, c);
    if (c->kb) lv_obj_move_foreground(c->kb);       /* over the panes */
    ui_page_ready(p);
    if (c->target >= 0) {
        /* The channel it was opened for, in view (and the keyboard's). */
        lv_obj_update_layout(p->body);
        lv_obj_t *row = lv_obj_get_child(c->chans, c->target);
        if (row) lv_obj_scroll_to_view(row, LV_ANIM_OFF);
        if (ui_keyboard_in_use()) lv_group_focus_obj(c->chans);
    }
}

/* ---- windows over the page ----------------------------------------------------------------- */

/* A window with a form (Change IP, Mass change, Auto add, a camera added
 * or edited): its title, the form's rows (a label column, one field per
 * line; scrolled when the screen is too low), what the caller puts under
 * them, the buttons last. A click beside it does not close it: what was
 * typed stays. `gone` when it goes, however that happens. */
typedef struct {
    lv_obj_t *panel, *title, *form, *kb;
    int       label_w;              /* the label column, pixels at 100 % */
    int       field_w;              /* a field's */
} win_t;

static void win_open(win_t *w, const char *title, int label_w, int field_w, lv_event_cb_t gone, void *u)
{
    w->label_w = label_w;
    w->field_w = field_w;
    w->panel = ui_popup_open(NULL, label_w + field_w + 78);
    ui_popup_modal();
    lv_obj_set_style_pad_all(w->panel, VG_SPACE_XL, 0);
    lv_obj_set_style_pad_row(w->panel, VG_SPACE_MD, 0);
    lv_obj_set_style_border_color(w->panel, UI_C(ACCENT), 0);
    lv_obj_add_event_cb(w->panel, gone, LV_EVENT_DELETE, u);
    w->title = ui_label(w->panel, title, VG_FONT_LG_LV, UI_C(TEXT));
    lv_obj_set_width(w->title, LV_PCT(100));
    lv_obj_set_height(w->title, lv_font_get_line_height(VG_FONT_LG_LV));
    lv_label_set_long_mode(w->title, LV_LABEL_LONG_DOT);
    w->form = lv_obj_create(w->panel);
    ui_plain(w->form);
    lv_obj_set_size(w->form, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(w->form, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(w->form, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(w->form, VG_SPACE_XS, 0);
    lv_obj_set_style_max_height(w->form, lv_display_get_vertical_resolution(NULL) - UI_PX(210), 0);
    lv_obj_add_flag(w->form, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(w->form, LV_DIR_VER);
    ui_scrollbar(w->form);
    /* The on-screen keyboard over the window, gone with it. */
    w->kb = ui_osk_create(lv_obj_get_parent(w->panel));
    if (w->kb) {
        lv_obj_add_event_cb(w->kb, kb_done_cb, LV_EVENT_READY, NULL);
        lv_obj_add_event_cb(w->kb, kb_done_cb, LV_EVENT_CANCEL, NULL);
    }
}

static lv_obj_t *win_row(win_t *w, const char *label, lv_obj_t **row)
{
    lv_obj_t *r = row_box(w->form, VG_SPACE_MD);
    lv_obj_t *l = ui_label(r, label, VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_width(l, UI_PX(w->label_w));
    if (row) *row = r;
    return r;
}

/* A field in a row of its own; `fw` its width, 0 the window's. */
static lv_obj_t *win_field(win_t *w, const char *label, lv_obj_t **row, const char *text, int fw, int secret,
                           const char *accept, int max)
{
    lv_obj_t *ta = lv_textarea_create(win_row(w, label, row));
    lv_textarea_set_one_line(ta, 1);
    if (accept) lv_textarea_set_accepted_chars(ta, accept);
    lv_textarea_set_max_length(ta, (uint32_t)max);
    lv_textarea_set_text(ta, text);
    lv_obj_set_width(ta, UI_PX(fw ? fw : w->field_w));
    lv_obj_add_event_cb(ta, ta_click_cb, LV_EVENT_CLICKED, w->kb);
    ui_focus_style(ta);
    ui_popup_focus_add(ta);
    if (secret) ui_popup_focus_add(ui_secret(ta));
    return ta;
}

static lv_obj_t *win_choice(win_t *w, const char *label, lv_obj_t **row, const char *opts)
{
    lv_obj_t *dd = lv_dropdown_create(win_row(w, label, row));
    lv_dropdown_set_options(dd, opts);
    lv_obj_set_width(dd, UI_PX(w->field_w));
    ui_focus_style(dd);
    ui_popup_focus_add(dd);
    return dd;
}

static lv_obj_t *win_switch(win_t *w, const char *label, lv_obj_t **row, int on)
{
    lv_obj_t *s = lv_switch_create(win_row(w, label, row));
    lv_obj_set_size(s, UI_PX(56), UI_PX(30));
    if (on) lv_obj_add_state(s, LV_STATE_CHECKED);
    ui_focus_style(s);
    ui_popup_focus_add(s);
    return s;
}

static lv_obj_t *win_btn(lv_obj_t *row, const char *sym, const char *text, lv_event_cb_t cb, void *u)
{
    lv_obj_t *b = ui_btn(row, sym, text);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, u);
    ui_popup_focus_add(b);
    return b;
}

/* What pushes the buttons after it to the row's end. */
static void win_gap(lv_obj_t *row)
{
    lv_obj_t *g = lv_obj_create(row);
    ui_plain(g);
    ui_inert(g);
    lv_obj_set_height(g, 1);
    lv_obj_set_flex_grow(g, 1);
}

static void win_cancel_cb(lv_event_t *e)
{
    (void)e;
    ui_popup_close();
}

/* ---- Change IP, Mass change, Auto add ------------------------------------------------------ */

typedef enum { SUB_IP, SUB_MASS, SUB_AUTO } sub_kind_t;

typedef struct {
    chans_t      *c;
    sub_kind_t    kind;
    win_t         w;
    lv_obj_t     *ip, *mask, *gw, *user, *pass;
    lv_obj_t     *run, *preview, *status, *box, *table;
    lv_timer_t   *timer;
    unsigned      job;
    ui_disc_job_t *jb;
    ui_disc_ip_t  items[UI_DISC_MAX];
    int           n;
    int           planned;          /* Mass change: a preview to apply */
} sub_t;

static void sub_gone_cb(lv_event_t *e)
{
    sub_t *s = lv_event_get_user_data(e);
    if (s->timer) lv_timer_delete(s->timer);
    lv_async_call(refresh_async, s->c);
    lv_free(s->jb);
    lv_free(s);
}

/* The job's results as a table: address(es), protocol, outcome. */
static void sub_results(sub_t *s)
{
    lv_obj_t *t = s->table;
    lv_obj_clean(t);
    lv_obj_remove_flag(s->box, LV_OBJ_FLAG_HIDDEN);
    const ui_disc_job_t *j = s->jb;
    lv_obj_t *h = trow(t, 1);
    tcell(h, _("Address"), 130, UI_C(TEXT2));
    tcell(h, s->kind == SUB_AUTO ? _("Channel") : _("New address"), 130, UI_C(TEXT2));
    tcell(h, _("Protocol"), 80, UI_C(TEXT2));
    tcell(h, _("Result"), 0, UI_C(TEXT2));
    for (int i = 0; i < j->n; ++i) {
        const ui_disc_res_t *r = &j->r[i];
        lv_obj_t *row = trow(t, 0);
        ui_inert(row);
        char ch[16];
        snprintf(ch, sizeof ch, "%d", r->channel);
        tcell(row, r->ip[0] ? r->ip : r->key, 130, UI_C(TEXT));
        tcell(row, s->kind == SUB_AUTO ? (r->channel ? ch : "-") : r->new_ip, 130, UI_C(TEXT));
        tcell(row, proto_word(r->proto), 80, UI_C(TEXT));
        const char *word = !r->done ? _("waiting") : ui_tm(r->msg);
        lv_color_t col = !r->done ? UI_C(TEXT2) : r->ok ? (j->dry_run ? UI_C(TEXT) : UI_C(OK)) : UI_C(BAD);
        lv_obj_t *why = tcell(row, word, 0, col);
        lv_label_set_long_mode(why, LV_LABEL_LONG_WRAP);        /* a refusal's reason, whole */
        lv_obj_set_height(why, LV_SIZE_CONTENT);
        lv_obj_set_height(row, LV_SIZE_CONTENT);
        lv_obj_set_style_pad_ver(row, (UI_PX(36) - lv_font_get_line_height(VG_FONT_SM_LV)) / 2, 0);
    }
}

static void sub_poll_cb(lv_timer_t *t)
{
    sub_t *s = lv_timer_get_user_data(t);
    if (!s->job || !M()->disc_job) return;
    M()->disc_job(s->jb);
    if (s->jb->id != s->job) return;
    const ui_disc_res_t *one = s->kind == SUB_IP && !s->jb->running && s->jb->n ? &s->jb->r[0] : NULL;
    char m[192];
    if (one) snprintf(m, sizeof m, "%s", ui_tm(one->msg));      /* one device: what came of it */
    else snprintf(m, sizeof m, "%s%s", s->jb->running ? LV_SYMBOL_REFRESH " " : "", ui_tm(s->jb->msg));
    label_set(s->status, m, !one ? UI_C(TEXT2) : one->ok ? UI_C(OK) : UI_C(BAD));
    if (s->kind != SUB_IP) sub_results(s);
    if (s->jb->running) return;
    s->job = 0;
    lv_obj_remove_state(s->run, LV_STATE_DISABLED);
    if (s->preview) lv_obj_remove_state(s->preview, LV_STATE_DISABLED);
    if (s->kind == SUB_MASS && s->jb->dry_run) {
        /* The plan: applied as it is shown. */
        s->planned = 0;
        for (int i = 0; i < s->jb->n && i < s->n; ++i) {
            snprintf(s->items[i].ip, sizeof s->items[i].ip, "%s", s->jb->r[i].ok ? s->jb->r[i].new_ip : "");
            s->planned += s->jb->r[i].ok;
        }
        if (s->planned) lv_obj_remove_state(s->run, LV_STATE_DISABLED);
        else lv_obj_add_state(s->run, LV_STATE_DISABLED);
    } else if (s->kind == SUB_MASS) {
        s->planned = 0;
        lv_obj_add_state(s->run, LV_STATE_DISABLED);
    }
}

static void sub_run(sub_t *s, int dry)
{
    char err[96] = "";
    const char *user = lv_textarea_get_text(s->user), *pass = lv_textarea_get_text(s->pass);
    int id = -1;
    if (s->kind == SUB_AUTO) {
        id = M()->disc_autoadd ? M()->disc_autoadd(user, pass, err, sizeof err) : -1;
    } else {
        const char *start = s->kind == SUB_MASS ? lv_textarea_get_text(s->ip) : "";
        ui_disc_ip_t items[UI_DISC_MAX];
        memcpy(items, s->items, sizeof items);
        if (s->kind == SUB_IP) snprintf(items[0].ip, sizeof items[0].ip, "%s", lv_textarea_get_text(s->ip));
        if (s->kind == SUB_MASS && dry)
            for (int i = 0; i < s->n; ++i) items[i].ip[0] = 0;
        if (s->kind == SUB_MASS && !dry) {
            /* Only those the plan gave an address. */
            int k = 0;
            for (int i = 0; i < s->n; ++i)
                if (items[i].ip[0]) items[k++] = items[i];
            if (!k) return;
            id = M()->disc_ip(items, k, "", lv_textarea_get_text(s->mask), lv_textarea_get_text(s->gw), user,
                              pass, 0, err, sizeof err);
        } else {
            id = M()->disc_ip ? M()->disc_ip(items, s->n, start, lv_textarea_get_text(s->mask),
                                              lv_textarea_get_text(s->gw), user, pass, dry, err, sizeof err)
                              : -1;
        }
    }
    if (id < 0) {
        ui_toast(UI_TOAST_BAD, "%s", err[0] ? ui_tm(err) : _("Cannot start"));
        return;
    }
    s->job = (unsigned)id;
    lv_obj_add_state(s->run, LV_STATE_DISABLED);
    if (s->preview) lv_obj_add_state(s->preview, LV_STATE_DISABLED);
    label_set(s->status, _(LV_SYMBOL_REFRESH " Starting..."), UI_C(TEXT2));
}

static void run_cb(lv_event_t *e) { sub_run(lv_event_get_user_data(e), 0); }
static void preview_cb(lv_event_t *e) { sub_run(lv_event_get_user_data(e), 1); }

static sub_t *sub_open(chans_t *c, sub_kind_t kind, const char *title, const char *about)
{
    sub_t *s = lv_malloc_zeroed(sizeof *s);
    if (!s) return NULL;
    s->jb = lv_malloc_zeroed(sizeof *s->jb);
    if (!s->jb) {
        lv_free(s);
        return NULL;
    }
    s->c = c;
    s->kind = kind;
    /* Several devices: room for the table of results. */
    win_open(&s->w, title, 160, kind == SUB_IP ? 260 : 460, sub_gone_cb, s);
    lv_obj_t *l = ui_label(s->w.form, about, VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_set_width(l, LV_PCT(100));
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    return s;
}

static void sub_addresses(sub_t *s, const char *label, const ui_disc_dev_t *d)
{
    s->ip = win_field(&s->w, label, NULL, d ? d->ip : "", 260, 0, IP_CHARS, 15);
    s->mask = win_field(&s->w, _("Subnet mask"), NULL, d && d->mask[0] ? d->mask : "255.255.255.0", 260, 0, IP_CHARS, 15);
    s->gw = win_field(&s->w, _("Gateway"), NULL, d ? d->gateway : "", 260, 0, IP_CHARS, 15);
}

/* The fields every one of them has, the results and the buttons. */
static void sub_finish(sub_t *s, const char *run_text)
{
    const char *u, *pw;
    creds(s->c, &u, &pw);
    s->user = win_field(&s->w, _("User"), NULL, u, 260, 0, NULL, 63);
    s->pass = win_field(&s->w, _("Password"), NULL, pw, 260, 1, NULL, 127);
    lv_obj_t *panel = s->w.panel;
    if (s->kind != SUB_IP) {
        s->box = lv_obj_create(panel);
        ui_plain(s->box);
        lv_obj_add_style(s->box, &ui_st_panel, 0);
        lv_obj_set_size(s->box, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_style_pad_all(s->box, VG_SPACE_SM, 0);
        lv_obj_add_flag(s->box, LV_OBJ_FLAG_HIDDEN);        /* until a job runs */
        s->table = table_rows(s->box, -1);
        lv_obj_set_height(s->table, LV_SIZE_CONTENT);
        /* A long list scrolls inside: the buttons stay on the screen. */
        int room = lv_display_get_vertical_resolution(NULL) - UI_PX(480);
        lv_obj_set_style_max_height(s->table, room > UI_PX(230) ? UI_PX(230) : room > UI_PX(80) ? room : UI_PX(80), 0);
    }
    s->status = ui_label(panel, "", VG_FONT_MD_LV, UI_C(TEXT2));
    lv_obj_set_width(s->status, LV_PCT(100));
    lv_label_set_long_mode(s->status, LV_LABEL_LONG_WRAP);
    lv_obj_t *r = row_box(panel, VG_SPACE_MD);
    if (s->kind == SUB_MASS) s->preview = win_btn(r, LV_SYMBOL_EYE_OPEN, _("Preview"), preview_cb, s);
    win_gap(r);
    win_btn(r, NULL, _("Close"), win_cancel_cb, NULL);
    s->run = win_btn(r, LV_SYMBOL_OK, run_text, run_cb, s);
    ui_btn_accent(s->run);
    if (s->kind == SUB_MASS) lv_obj_add_state(s->run, LV_STATE_DISABLED);
    s->timer = lv_timer_create(sub_poll_cb, POLL_MS, s);
    ui_popup_focus_obj(s->ip ? s->ip : s->user);
    ui_popup_place(NULL);
}

static void change_ip_open(chans_t *c, int i)
{
    const ui_disc_dev_t *d = &c->dev[i];
    char title[64], about[200];
    snprintf(title, sizeof title, _("Change IP: %s"), d->ip);
    snprintf(about, sizeof about, "%s %s  MAC %s", d->vendor, d->model, d->mac[0] ? d->mac : "-");
    sub_t *s = sub_open(c, SUB_IP, title, about);
    if (!s) return;
    snprintf(s->items[0].key, sizeof s->items[0].key, "%s", d->key);
    s->n = 1;
    sub_addresses(s, _("New IP address"), d);
    sub_finish(s, _("Change"));
}

static void mass_open(chans_t *c)
{
    char about[200];
    int n = 0;
    for (int i = 0; i < c->n_dev; ++i) n += !c->n_checked || is_checked(c, c->dev[i].key);
    snprintf(about, sizeof about, ui_tn(n, "%d device, one address after another; addresses in use are skipped",
                                        "%d devices, one address after another; addresses in use are skipped"), n);
    sub_t *s = sub_open(c, SUB_MASS, _("Mass change of addresses"), about);
    if (!s) return;
    /* The devices checked, or all of them. */
    for (int i = 0; i < c->n_dev; ++i)
        if (!c->n_checked || is_checked(c, c->dev[i].key))
            snprintf(s->items[s->n++].key, sizeof s->items[0].key, "%s", c->dev[i].key);
    sub_addresses(s, _("Start address"), s->n ? &c->dev[device_index(c, s->items[0].key)] : NULL);
    sub_finish(s, _("Apply"));
}

static void autoadd_open(chans_t *c)
{
    int fresh = 0, empty = 0;
    for (int i = 0; i < c->n_dev; ++i) fresh += !c->dev[i].channel;
    for (int ch = 0; ch < M()->channels && ch < UI_MAX_CHANNELS; ++ch) empty += slot_empty(c, ch);
    char about[160];
    snprintf(about, sizeof about, ui_tn(fresh, "%d new device, %d empty channels", "%d new devices, %d empty channels"),
             fresh, empty);
    sub_t *s = sub_open(c, SUB_AUTO, _("Auto add all"), about);
    if (s) sub_finish(s, _("Add all"));
}

/* ---- Set password: a popup over the page ---------------------------------------------------- */

/* The password of a user on the devices checked: the new one and its
 * confirmation (the eye shows it as typed and greys the confirmation),
 * the protocol, the user with the password it has now (the Search pane's
 * "Add with user"); a job sets it on each, the results under it. */
static struct {
    chans_t      *c;
    lv_obj_t     *newpw, *confirm, *proto, *user, *pass, *run, *status, *table, *osk;
    lv_timer_t   *timer;
    unsigned      job;
    ui_disc_job_t jb;
    char          keys[UI_DISC_MAX][24];
    int           n;
} g_pw;

static void pw_osk_cb(lv_event_t *e)
{
    (void)e;
    if (g_pw.osk) ui_osk_hide(g_pw.osk);
}

static void pw_click_cb(lv_event_t *e)
{
    if (!ui_keyboard_in_use() && g_pw.osk) ui_osk_show(g_pw.osk, lv_event_get_target(e), 0);
}

static lv_obj_t *pw_field(lv_obj_t *panel, const char *label, const char *text, int secret, lv_obj_t **eye)
{
    lv_obj_t *r = row_box(panel, VG_SPACE_MD);
    lv_obj_t *l = ui_label(r, label, VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_width(l, UI_PX(170));
    lv_obj_t *ta = lv_textarea_create(r);
    lv_textarea_set_one_line(ta, 1);
    lv_textarea_set_max_length(ta, 127);
    lv_textarea_set_text(ta, text);
    lv_obj_set_width(ta, UI_PX(300));
    lv_obj_add_event_cb(ta, pw_click_cb, LV_EVENT_CLICKED, NULL);
    ui_focus_style(ta);
    ui_popup_focus_add(ta);
    lv_obj_t *e = secret ? ui_secret(ta) : NULL;
    if (e) ui_popup_focus_add(e);
    if (eye) *eye = e;
    return ta;
}

/* The new password shown: typing it again is not needed. */
static void pw_eye_cb(lv_event_t *e)
{
    (void)e;
    if (!lv_textarea_get_password_mode(g_pw.newpw)) lv_obj_add_state(g_pw.confirm, LV_STATE_DISABLED);
    else lv_obj_remove_state(g_pw.confirm, LV_STATE_DISABLED);
}

static void pw_results(void)
{
    lv_obj_t *t = g_pw.table;
    lv_obj_clean(t);
    lv_obj_remove_flag(lv_obj_get_parent(t), LV_OBJ_FLAG_HIDDEN);
    const ui_disc_job_t *j = &g_pw.jb;
    lv_obj_t *h = trow(t, 1);
    tcell(h, _("Address"), 130, UI_C(TEXT2));
    tcell(h, _("Protocol"), 80, UI_C(TEXT2));
    tcell(h, _("Result"), 0, UI_C(TEXT2));
    for (int i = 0; i < j->n; ++i) {
        const ui_disc_res_t *r = &j->r[i];
        lv_obj_t *row = trow(t, 0);
        ui_inert(row);
        tcell(row, r->ip[0] ? r->ip : r->key, 130, UI_C(TEXT));
        tcell(row, proto_word(r->proto), 80, UI_C(TEXT));
        tcell(row, !r->done ? _("waiting") : ui_tm(r->msg), 0, !r->done ? UI_C(TEXT2) : r->ok ? UI_C(OK) : UI_C(BAD));
    }
}

static void pw_poll_cb(lv_timer_t *t)
{
    (void)t;
    if (!g_pw.job || !M()->disc_job) return;
    M()->disc_job(&g_pw.jb);
    if (g_pw.jb.id != g_pw.job) {
        /* Another job (a search, another client's) took its place: its
         * results are gone, the window usable again. */
        g_pw.job = 0;
        label_set(g_pw.status, _("The results were lost: another search or job started. Check the cameras."), UI_C(WARN));
        lv_obj_remove_state(g_pw.run, LV_STATE_DISABLED);
        return;
    }
    pw_results();
    if (g_pw.jb.running) return;
    g_pw.job = 0;
    int ok = 0;
    for (int i = 0; i < g_pw.jb.n; ++i) ok += g_pw.jb.r[i].ok;
    char m[64];
    snprintf(m, sizeof m, _("%d of %d set"), ok, g_pw.jb.n);
    label_set(g_pw.status, m, ok == g_pw.jb.n ? UI_C(OK) : UI_C(WARN));
    lv_obj_remove_state(g_pw.run, LV_STATE_DISABLED);
}

static void pw_run_cb(lv_event_t *e)
{
    (void)e;
    const char *np = lv_textarea_get_text(g_pw.newpw);
    if (!np[0]) {
        ui_toast(UI_TOAST_WARN, _("Type the new password"));
        return;
    }
    if (lv_textarea_get_password_mode(g_pw.newpw) && strcmp(np, lv_textarea_get_text(g_pw.confirm))) {
        ui_toast(UI_TOAST_WARN, _("The new password and its confirmation differ"));
        return;
    }
    static const unsigned protos[] = { 0, UI_DISC_NETIP, UI_DISC_DHIP, UI_DISC_ONVIF };
    uint32_t sel = lv_dropdown_get_selected(g_pw.proto);
    const char *keys[UI_DISC_MAX];
    for (int i = 0; i < g_pw.n; ++i) keys[i] = g_pw.keys[i];
    char err[96] = "";
    int id = M()->disc_password(keys, g_pw.n, protos[sel < 4 ? sel : 0], lv_textarea_get_text(g_pw.user),
                                lv_textarea_get_text(g_pw.pass), np, err, sizeof err);
    if (id < 0) {
        ui_toast(UI_TOAST_BAD, "%s", err[0] ? ui_tm(err) : _("Cannot start"));
        return;
    }
    g_pw.job = (unsigned)id;
    lv_obj_add_state(g_pw.run, LV_STATE_DISABLED);
    label_set(g_pw.status, _(LV_SYMBOL_REFRESH " Setting..."), UI_C(TEXT2));
}

static void pw_close_cb(lv_event_t *e)
{
    (void)e;
    ui_popup_close();
}

static void pw_gone_cb(lv_event_t *e)
{
    (void)e;
    if (g_pw.timer) lv_timer_delete(g_pw.timer);
    g_pw.timer = NULL;
    g_pw.osk = NULL;
    if (g_pw.c) lv_async_call(refresh_async, g_pw.c);
    g_pw.c = NULL;
}

static void setpw_open(chans_t *c)
{
    memset(&g_pw, 0, sizeof g_pw);
    g_pw.c = c;
    for (int i = 0; i < c->n_dev && g_pw.n < UI_DISC_MAX; ++i)
        if (is_checked(c, c->dev[i].key)) snprintf(g_pw.keys[g_pw.n++], sizeof g_pw.keys[0], "%s", c->dev[i].key);
    lv_obj_t *panel = ui_popup_open(NULL, 640);
    ui_popup_modal();                   /* a stray click does not throw the passwords away */
    lv_obj_set_style_pad_all(panel, VG_SPACE_XL, 0);
    lv_obj_set_style_pad_row(panel, VG_SPACE_MD, 0);
    lv_obj_set_style_border_color(panel, UI_C(ACCENT), 0);
    lv_obj_add_event_cb(panel, pw_gone_cb, LV_EVENT_DELETE, NULL);
    char t[96], about[384];
    snprintf(t, sizeof t, ui_tn(g_pw.n, "Set password: %d device", "Set password: %d devices"), g_pw.n);
    ui_label(panel, t, VG_FONT_LG_LV, UI_C(TEXT));
    snprintf(about, sizeof about, _("The user's password on the devices checked, signed in to with the password they "
             "have now. A channel using one of them with that user takes the new password too."));
    lv_obj_t *hl = ui_label(panel, about, VG_FONT_SM_LV, UI_C(TEXT2));
    lv_label_set_long_mode(hl, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(hl, LV_PCT(100));
    lv_obj_t *eye;
    g_pw.newpw = pw_field(panel, _("New password"), "", 1, &eye);
    lv_obj_add_event_cb(eye, pw_eye_cb, LV_EVENT_CLICKED, NULL);
    g_pw.confirm = pw_field(panel, _("Confirm"), "", 1, NULL);
    lv_obj_t *pr = row_box(panel, VG_SPACE_MD);
    lv_obj_t *pl = ui_label(pr, _("Protocol"), VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_width(pl, UI_PX(170));
    g_pw.proto = lv_dropdown_create(pr);
    lv_dropdown_set_options(g_pw.proto, _("Auto (by preference)\nNETIP\nDHIP (Dahua)\nONVIF"));
    lv_obj_set_width(g_pw.proto, UI_PX(300));
    ui_focus_style(g_pw.proto);
    ui_popup_focus_add(g_pw.proto);
    const char *u, *pw;
    creds(c, &u, &pw);
    g_pw.user = pw_field(panel, _("User"), u, 0, NULL);
    g_pw.pass = pw_field(panel, _("Password now"), pw, 1, NULL);
    lv_obj_t *box = lv_obj_create(panel);
    ui_plain(box);
    lv_obj_add_style(box, &ui_st_panel, 0);
    lv_obj_set_size(box, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(box, VG_SPACE_SM, 0);
    lv_obj_add_flag(box, LV_OBJ_FLAG_HIDDEN);           /* until a job runs */
    g_pw.table = table_rows(box, -1);
    lv_obj_set_height(g_pw.table, LV_SIZE_CONTENT);
    /* A long batch scrolls inside: the window keeps its buttons on the
     * screen. */
    lv_obj_set_style_max_height(box, UI_PX(180), 0);
    lv_obj_add_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(box, LV_DIR_VER);
    lv_obj_t *row = row_box(panel, VG_SPACE_MD);
    g_pw.status = ui_label(row, "", VG_FONT_MD_LV, UI_C(TEXT2));
    lv_obj_set_flex_grow(g_pw.status, 1);
    lv_obj_t *no = ui_btn(row, NULL, _("Close"));
    lv_obj_add_event_cb(no, pw_close_cb, LV_EVENT_CLICKED, NULL);
    g_pw.run = ui_btn(row, LV_SYMBOL_OK, _("Set password"));
    ui_btn_accent(g_pw.run);
    lv_obj_add_event_cb(g_pw.run, pw_run_cb, LV_EVENT_CLICKED, NULL);
    ui_popup_focus(row, g_pw.run, LV_GRIDNAV_CTRL_ROLLOVER);
    ui_popup_focus_obj(g_pw.newpw);
    g_pw.osk = ui_osk_create(lv_obj_get_parent(panel));
    if (g_pw.osk) {
        lv_obj_add_event_cb(g_pw.osk, pw_osk_cb, LV_EVENT_READY, NULL);
        lv_obj_add_event_cb(g_pw.osk, pw_osk_cb, LV_EVENT_CANCEL, NULL);
    }
    ui_popup_place(NULL);
    g_pw.timer = lv_timer_create(pw_poll_cb, POLL_MS, NULL);
}

/* ---- Manual add: a camera entered by hand, and edited -------------------------------------- */

/* One window adds a camera by hand ("Add channel 3": Manual add, an empty
 * channel's + and edit icon, the live view's "+") and edits one ("Edit
 * CAM3": a channel's edit icon, E), filled from its settings then
 * (ui_manual_from_fields). Editing, the channel is that one (a camera is
 * not moved here), the password is the stored one as "***" until typed
 * over (the model takes the stored one for it: Test and Save work
 * untouched), Save changes the address only when a field changed, and the
 * name, and keeps the camera's every other setting. What its connection
 * has no fields for (a local input) shows the rest alone
 * (UI_MANUAL_KEEP). Its sound, PTZ, talk and AI pictures are not asked
 * for: the camera says what it has. */

/* The protocols in the order the list offers them (ui_manual_kind_t's
 * order is the API's). */
static const char *const k_manual_opts =        /* names, the same in every language */
    "XM (NETIP)\nDahua (DVRIP, DHIP)\nHikvision\nONVIF\nRTSP\nRTMP\nRTMPS\nHLS (M3U)";
static const int k_manual_kind[] = { UI_MANUAL_NETIP, UI_MANUAL_DAHUA_TCP, UI_MANUAL_HIK, UI_MANUAL_ONVIF,
                                     UI_MANUAL_RTSP, UI_MANUAL_RTMP, UI_MANUAL_RTMPS, UI_MANUAL_HLS };

/* Where its events and its snapshots come from (cameras[].events,
 * snapshot_source), in the lists' order. */
static const char *const k_ev_opts = N_("Auto\nNETIP\nONVIF\nMajestic\nOff");
static const char *const k_ev_vals[] = { "auto", "netip", "onvif", "majestic", "off" };
static const char *const k_snap_opts = N_("Auto\nCamera\nRecorder");
static const char *const k_snap_vals[] = { "auto", "camera", "nvr" };
#define SNAP_AUTO 0
#define SNAP_REC  2

static uint32_t val_index(const char *const *vals, int n, const char *v)
{
    for (int i = 0; i < n; ++i)
        if (!strcmp(vals[i], v)) return (uint32_t)i;
    return 0;
}

static uint32_t manual_index(int kind)
{
    for (uint32_t i = 0; i < sizeof k_manual_kind / sizeof k_manual_kind[0]; ++i)
        if (k_manual_kind[i] == kind) return i;
    return 0;
}

static int manual_port(int kind)
{
    return kind == UI_MANUAL_NETIP ? 34567 : kind == UI_MANUAL_ONVIF ? 80 : kind == UI_MANUAL_DAHUA_TCP ? 37777
         : kind == UI_MANUAL_RTMP ? 1935 : kind == UI_MANUAL_RTMPS || kind == UI_MANUAL_HLS ? 443 : 554;
}

typedef struct {
    chans_t       *c;
    win_t          w;
    unsigned       proto_bits;      /* the protocols checked in proto (UI_DISC_*) */
    char           proto_text[48];  /* proto's own text (LVGL keeps the pointer) */
    lv_obj_t      *proto, *host, *port, *user, *pass, *devch, *mainp, *subp, *target, *name;
    lv_obj_t      *row_devch, *row_main, *row_sub, *row_user, *row_pass, *row_host, *row_port;
    lv_obj_t      *transport, *row_transport;  /* Dahua's own protocol: Auto, DHIP, DVRIP */
    lv_obj_t      *test, *save, *result, *detail;
    lv_timer_t    *timer;
    unsigned       job;
    int            saving, kind;
    int            edited;          /* a field changed since Test was pressed */
    int            target_ch[UI_MAX_CHANNELS];      /* dropdown index -> channel (1-based) */
    int            occupied[UI_MAX_CHANNELS];
    ui_disc_job_t *jb;
    int            edit_ch;         /* editing this channel's camera (0-based); -1: adding */
    ui_manual_t    orig;            /* editing: the fields as filled, to tell a change */
    unsigned       gen;             /* editing: the configuration's generation they came from */
    int            pass_kept;       /* the password shown is "***", the stored one */
    int            asking;          /* Save asked "Replace it?": pressed again, it replaces */
    lv_obj_t      *enable;          /* editing: the camera on or off */
    int            was_on;
    lv_obj_t      *sync, *row_sync; /* its clock set to the recorder's (cameras[].time_sync) */
    int            onvif_known;     /* an RTSP camera whose ONVIF is set: its clock can be */
    int            rtsp_port;       /* editing one added over ONVIF: its stream's port */
    int            want_sync;       /* the switch as it was before RTSP greyed it */
    int            was_sync;
    lv_obj_t      *events, *snap, *http;        /* events, snapshot_source, snapshot_port (Hikvision) */
    lv_obj_t      *tpl, *row_tpl;   /* RTSP: whose paths (0 Custom, else ui_rtsp_tpl + 1) */
    int            filling;         /* the paths are being set, not typed */
    lv_obj_t      *row_proto, *row_events, *row_snap, *row_http;
    int            snap_set;        /* the snapshot source was chosen: a new protocol leaves it */
    uint32_t       was_events, was_snap;
    int            was_http;
} man_t;

static void man_gone_cb(lv_event_t *e)
{
    man_t *m = lv_event_get_user_data(e);
    if (m->timer) lv_timer_delete(m->timer);
    lv_async_call(refresh_async, m->c);
    lv_free(m->jb);
    lv_free(m);
}

static void row_shown(lv_obj_t *row, int on)
{
    if (on) lv_obj_remove_flag(row, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(row, LV_OBJ_FLAG_HIDDEN);
}

static int man_tpl(man_t *m) { return (int)lv_dropdown_get_selected(m->tpl) - 1; }

/* The rows a protocol has. */
static void man_rows(man_t *m)
{
    int keep = m->kind == UI_MANUAL_KEEP, hls = m->kind == UI_MANUAL_HLS;
    int rtmp = m->kind == UI_MANUAL_RTMP || m->kind == UI_MANUAL_RTMPS;
    int served = rtmp || hls;       /* a server's stream: no camera behind it to ask or set */
    int paths = m->kind == UI_MANUAL_RTSP || served;
    row_shown(m->row_proto, !keep);
    /* An HLS stream is its address alone, pasted whole. */
    row_shown(m->row_host, !keep && !hls);
    row_shown(m->row_port, !keep && !hls);
    /* An RTMP server takes no login (a token goes in the path). */
    row_shown(m->row_user, !keep && !served);
    row_shown(m->row_pass, !keep && !served);
    row_shown(m->row_http, m->kind == UI_MANUAL_HIK);
    row_shown(m->row_tpl, m->kind == UI_MANUAL_RTSP);
    row_shown(m->row_devch, !keep && (!paths || (m->kind == UI_MANUAL_RTSP && ui_rtsp_tpl_channels(man_tpl(m)))));
    row_shown(m->row_transport, m->kind == UI_MANUAL_DAHUA_TCP);
    row_shown(m->row_main, paths);
    row_shown(m->row_sub, paths && !hls);
    lv_textarea_set_placeholder_text(m->mainp, hls ? "https://.../stream.m3u8" : "/stream1");
    row_shown(m->row_sync, !keep && !served);
    /* RTSP has no way to set a clock: the switch off and grey, back as it was with another protocol. */
    int no_clock = m->kind == UI_MANUAL_RTSP && !m->onvif_known;
    if (no_clock != lv_obj_has_state(m->sync, LV_STATE_DISABLED)) {
        if (no_clock) m->want_sync = lv_obj_has_state(m->sync, LV_STATE_CHECKED);
        lv_obj_set_state(m->sync, LV_STATE_CHECKED, !no_clock && m->want_sync);
        lv_obj_set_state(m->sync, LV_STATE_DISABLED, no_clock);
    }
    row_shown(m->row_events, !keep && !served);
    row_shown(m->row_snap, !keep && !served);
}

/* The maker chosen, or its device's channel changed: its paths. */
static void man_tpl_cb(lv_event_t *e)
{
    man_t *m = lv_event_get_user_data(e);
    const ui_rtsp_tpl_t *t = m->kind == UI_MANUAL_RTSP ? ui_rtsp_tpl(man_tpl(m)) : NULL;
    if (t && !m->filling) {
        char p[256];
        int ch = atoi(lv_textarea_get_text(m->devch));
        m->filling = 1;
        ui_rtsp_tpl_path(t->main, ch > 0 ? ch : 1, p, sizeof p);
        lv_textarea_set_text(m->mainp, p);
        ui_rtsp_tpl_path(t->sub, ch > 0 ? ch : 1, p, sizeof p);
        lv_textarea_set_text(m->subp, p);
        m->filling = 0;
    }
    man_rows(m);
}

/* A path typed, or read: the maker whose it is, else Custom. */
static void man_path_seen(man_t *m)
{
    int ch = 0, i = ui_rtsp_tpl_find(lv_textarea_get_text(m->mainp), lv_textarea_get_text(m->subp), &ch);
    lv_dropdown_set_selected(m->tpl, (uint32_t)(i + 1));
    if (ui_rtsp_tpl_channels(i)) {
        char num[16];
        snprintf(num, sizeof num, "%d", ch);
        m->filling = 1;
        if (atoi(lv_textarea_get_text(m->devch)) != ch) lv_textarea_set_text(m->devch, num);
        m->filling = 0;
    }
}

static void man_path_cb(lv_event_t *e)
{
    man_t *m = lv_event_get_user_data(e);
    if (m->filling || m->kind != UI_MANUAL_RTSP) return;
    man_path_seen(m);
    man_rows(m);
}

static int row_is_shown(const lv_obj_t *row) { return !lv_obj_has_flag(row, LV_OBJ_FLAG_HIDDEN); }

/* A camera added: the snapshot source its protocol usually wants (XM's
 * cameras give their sub-stream's size: the recorder's own picture). */
static void man_snap_usual(man_t *m)
{
    if (m->edit_ch < 0 && !m->snap_set)
        lv_dropdown_set_selected(m->snap, m->kind == UI_MANUAL_NETIP ? SNAP_REC : SNAP_AUTO);
}

static void man_snap_cb(lv_event_t *e) { ((man_t *)lv_event_get_user_data(e))->snap_set = 1; }

static void man_show(man_t *m, const char *word, const char *detail, lv_color_t col);

/* Save puts the camera over the one on the channel: said in the window,
 * the button then says so, and pressed again does it. */
static void man_ask(man_t *m, int on)
{
    if (m->asking == on) return;
    m->asking = on;
    char t[48];
    snprintf(t, sizeof t, LV_SYMBOL_SAVE "  %s", on ? _("Replace") : _("Save"));
    lv_label_set_text(ui_btn_label(m->save), t);
    if (!on) man_show(m, "", "", UI_C(TEXT2));
}

/* A field the connection depends on changed: a result shown is about
 * other details now, and one still to come will be. */
static void man_edited_cb(lv_event_t *e)
{
    man_t *m = lv_event_get_user_data(e);
    m->edited = 1;
    man_ask(m, 0);
    if (!m->saving) man_show(m, "", "", UI_C(TEXT2));
}

/* The port a protocol starts with: the camera's own where it is known (its
 * RTSP one too when it was added over ONVIF), else the usual. */
static int man_port(const man_t *m, int kind)
{
    if (m->edit_ch >= 0 && kind == (int)m->orig.kind && m->orig.port > 0) return m->orig.port;
    if (kind == UI_MANUAL_RTSP && m->rtsp_port > 0) return m->rtsp_port;
    return manual_port(kind);
}

static void man_proto_cb(lv_event_t *e)
{
    man_t *m = lv_event_get_user_data(e);
    int old = m->kind;
    uint32_t sel = lv_dropdown_get_selected(m->proto);
    m->kind = sel < sizeof k_manual_kind / sizeof k_manual_kind[0] ? k_manual_kind[sel] : UI_MANUAL_NETIP;
    /* A port still the old protocol's follows the new one. */
    const char *t = lv_textarea_get_text(m->port);
    char buf[8];
    if (!*t || atoi(t) == man_port(m, old)) {
        snprintf(buf, sizeof buf, "%d", man_port(m, m->kind));
        lv_textarea_set_text(m->port, buf);
    }
    man_snap_usual(m);
    if (m->kind == UI_MANUAL_RTSP) man_path_seen(m);
    man_rows(m);
}

static void man_read(man_t *m, ui_manual_t *u)
{
    memset(u, 0, sizeof *u);
    u->kind = (ui_manual_kind_t)m->kind;
    snprintf(u->host, sizeof u->host, "%s", lv_textarea_get_text(m->host));
    u->port = atoi(lv_textarea_get_text(m->port));
    snprintf(u->user, sizeof u->user, "%s", lv_textarea_get_text(m->user));
    snprintf(u->pass, sizeof u->pass, "%s", lv_textarea_get_text(m->pass));
    /* empty: all of the device's channels (NETIP, ONVIF) */
    u->dev_channel = atoi(lv_textarea_get_text(m->devch));
    if (u->dev_channel < 1) u->dev_channel = 0;
    if (m->kind == UI_MANUAL_RTSP || m->kind == UI_MANUAL_RTMP || m->kind == UI_MANUAL_RTMPS ||
        m->kind == UI_MANUAL_HLS) {
        u->dev_channel = 0;         /* it is in the paths */
        snprintf(u->main_path, sizeof u->main_path, "%s", lv_textarea_get_text(m->mainp));
        if (m->kind != UI_MANUAL_HLS)
            snprintf(u->sub_path, sizeof u->sub_path, "%s", lv_textarea_get_text(m->subp));
        else u->host[0] = 0, u->port = 0, u->user[0] = 0, u->pass[0] = 0;     /* the rows not shown */
    }
    if (m->kind == UI_MANUAL_DAHUA_TCP) {
        static const char *const tr[] = { "auto", "dhip", "dvrip" };
        uint32_t i = lv_dropdown_get_selected(m->transport);
        snprintf(u->transport, sizeof u->transport, "%s", tr[i < 3 ? i : 0]);
    }
    u->stored = m->edit_ch >= 0 ? m->edit_ch + 1 : 0;
    if (m->edit_ch >= 0) return;    /* the rest are settings of their own then (man_settings) */
    u->time_sync = row_is_shown(m->row_sync) && lv_obj_has_state(m->sync, LV_STATE_CHECKED);
    if (row_is_shown(m->row_events))
        snprintf(u->events, sizeof u->events, "%s", k_ev_vals[lv_dropdown_get_selected(m->events)]);
    if (row_is_shown(m->row_snap))
        snprintf(u->snapshot, sizeof u->snapshot, "%s", k_snap_vals[lv_dropdown_get_selected(m->snap)]);
    if (row_is_shown(m->row_http)) u->http_port = atoi(lv_textarea_get_text(m->http));
}

/* The channel Save puts the camera on (1-based), 0: none. */
static int man_channel(const man_t *m)
{
    if (m->edit_ch >= 0) return m->edit_ch + 1;
    uint32_t sel = lv_dropdown_get_selected(m->target);
    return sel < UI_MAX_CHANNELS ? m->target_ch[sel] : 0;
}

/* The title says what Save does: "Add channel 3", "Edit CAM3". */
static void man_title(man_t *m)
{
    char t[64], ref[16];
    if (m->edit_ch >= 0) {
        ui_chan_ref(m->edit_ch, ref, sizeof ref);
        snprintf(t, sizeof t, _("Edit %s"), ref);
    } else if (man_channel(m)) {
        snprintf(t, sizeof t, _("Add channel %d"), man_channel(m));
    } else {
        snprintf(t, sizeof t, _("Add a camera"));
    }
    lv_label_set_text(m->w.title, t);
}

static void man_target_cb(lv_event_t *e)
{
    man_t *m = lv_event_get_user_data(e);
    man_ask(m, 0);
    man_title(m);
}

/* The words for a failure: the tiles' (Authentication error, Offline,
 * ...), and what the device said underneath. */
static const char *fail_word(const ui_disc_res_t *r)
{
    if (!strcmp(r->error, "auth")) return _("Authentication error");
    if (!strcmp(r->error, "unreachable")) return _("Offline");
    if (!strcmp(r->error, "codec")) return _("Unsupported codec");
    if (!strcmp(r->error, "timeout")) return strstr(r->msg, "no video") ? _("No video") : _("No answer");
    if (strstr(r->msg, "not an ONVIF device")) return _("Not an ONVIF device");
    if (!strcmp(r->error, "invalid")) return _("Check the values");
    return _("Error");
}

static void man_show(man_t *m, const char *word, const char *detail, lv_color_t col)
{
    lv_label_set_text(m->result, word);
    lv_obj_set_style_text_color(m->result, col, 0);
    lv_label_set_text(m->detail, detail);
    if (*detail) lv_obj_remove_flag(m->detail, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(m->detail, LV_OBJ_FLAG_HIDDEN);
}

static void man_busy(man_t *m, int busy)
{
    lv_obj_t *b[] = { m->test, m->save };
    for (int i = 0; i < 2; ++i) {
        if (busy) lv_obj_add_state(b[i], LV_STATE_DISABLED);
        else lv_obj_remove_state(b[i], LV_STATE_DISABLED);
    }
}

static void man_poll_cb(lv_timer_t *t)
{
    man_t *m = lv_timer_get_user_data(t);
    if (!m->job || !M()->disc_job) return;
    M()->disc_job(m->jb);
    const ui_disc_job_t *j = m->jb;
    if (j->id != m->job) return;
    if (j->running && !m->saving && m->edited) return;
    if (j->running) {
        char s[128];
        snprintf(s, sizeof s, LV_SYMBOL_REFRESH " %s...", j->msg[0] ? ui_tm(j->msg) : _("working"));
        man_show(m, s, "", UI_C(TEXT2));
        return;
    }
    m->job = 0;
    man_busy(m, 0);
    if (!m->saving && m->edited) return;          /* a test of what was there before */
    const ui_disc_res_t *r = j->n ? &j->r[0] : NULL;
    if (!r) {
        man_show(m, _("Error"), j->msg, UI_C(BAD));
        return;
    }
    if (m->saving) {
        m->saving = 0;
        if (r->ok) {
            char ref[16];
            if (m->edit_ch >= 0) ui_chan_ref(m->edit_ch, ref, sizeof ref);
            if (m->edit_ch >= 0) ui_toast(UI_TOAST_OK, _("%s saved"), ref);
            else if (strchr(r->msg, ';'))
                /* other channels, or some not added and why */
                ui_toast(UI_TOAST_OK, _("Added to channel %d%s"), r->channel, strchr(r->msg, ';'));
            else ui_toast(UI_TOAST_OK, _("Added to channel %d"), r->channel);
            ui_popup_close();
        } else {
            man_show(m, fail_word(r), r->msg, UI_C(BAD));
        }
        return;
    }
    if (r->ok) {
        char s[96];
        if (r->width) snprintf(s, sizeof s, _(LV_SYMBOL_OK " OK: %s %dx%d"), r->codec, r->width, r->height);
        else snprintf(s, sizeof s, _(LV_SYMBOL_OK " OK: %s"), r->codec);
        man_show(m, s, "", UI_C(OK));
    } else {
        char s[64];
        snprintf(s, sizeof s, LV_SYMBOL_WARNING " %s", fail_word(r));
        man_show(m, s, r->msg, UI_C(BAD));
    }
}

static void man_test_cb(lv_event_t *e)
{
    man_t *m = lv_event_get_user_data(e);
    ui_manual_t u;
    char err[96] = "";
    man_read(m, &u);
    int id = M()->disc_test ? M()->disc_test(&u, err, sizeof err) : -1;
    memset(&u, 0, sizeof u);
    if (id < 0) {
        man_show(m, _("Not tested"), err[0] ? err : _("cannot start"), UI_C(BAD));
        return;
    }
    m->job = (unsigned)id;
    m->saving = 0;
    m->edited = 0;
    man_busy(m, 1);
    man_show(m, _(LV_SYMBOL_REFRESH " Connecting..."), "", UI_C(TEXT2));
}

/* Editing: the settings that are not the connection's, those changed
 * saved together; -1, said. */
static int man_settings(man_t *m)
{
    slot_set_t set[7];
    int n = 0;
    int on = lv_obj_has_state(m->enable, LV_STATE_CHECKED), sync = lv_obj_has_state(m->sync, LV_STATE_CHECKED);
    int http = atoi(lv_textarea_get_text(m->http));
    uint32_t ev = lv_dropdown_get_selected(m->events), sn = lv_dropdown_get_selected(m->snap);
    memset(set, 0, sizeof set);
#define SET(k, ...) (set[n].key = k, snprintf(set[n++].val, sizeof set[0].val, __VA_ARGS__))
    if (on != m->was_on) SET("enabled", "%d", on);
    int has_sync = row_is_shown(m->row_sync) && !lv_obj_has_state(m->sync, LV_STATE_DISABLED);
    if (has_sync && sync != m->was_sync) SET("time_sync", "%s", sync ? "on" : "off");
    if (row_is_shown(m->row_events) && ev != m->was_events) SET("events", "%s", k_ev_vals[ev]);
    if (row_is_shown(m->row_snap) && sn != m->was_snap) SET("snapshot_source", "%s", k_snap_vals[sn]);
    if (row_is_shown(m->row_http) && http != m->was_http) SET("snapshot_port", "%d", http);
    /* RTSP chosen for one added over ONVIF: it is asked nothing over ONVIF's address any more. */
    if (m->orig.kind == UI_MANUAL_ONVIF && m->kind == UI_MANUAL_RTSP) {
        SET("onvif_port", "0");
        set[n++].key = "onvif_path";
    }
#undef SET
    if (!n) return 0;
    ui_errors_t errs;
    if (slots_save(m->c, NULL, m->edit_ch, set, n, &errs) != UI_SAVE_OK) {
        man_show(m, _("Not saved"), errs.n ? errs.e[0].msg : "error", UI_C(BAD));
        return -1;
    }
    m->was_on = on;
    if (has_sync) m->was_sync = sync;
    if (row_is_shown(m->row_events)) m->was_events = ev;
    if (row_is_shown(m->row_snap)) m->was_snap = sn;
    if (row_is_shown(m->row_http)) m->was_http = http;
    /* What comes after it starts from the settings as they are now. */
    if (M()->config_generation) m->gen = m->c->gen = M()->config_generation();
    return 0;
}

static void man_save(man_t *m, int replace)
{
    ui_manual_t u;
    char err[96] = "";
    man_read(m, &u);
    int ch = man_channel(m), id;
    const char *name = lv_textarea_get_text(m->name);
    if (m->edit_ch >= 0 && m->gen && M()->config_generation && M()->config_generation() != m->gen) {
        /* The camera may be another one now, or gone: not over it. */
        memset(&u, 0, sizeof u);
        ui_toast(UI_TOAST_WARN, _("Not saved: the settings were changed elsewhere meanwhile"));
        ui_popup_close();
        return;
    }
    /* The settings first, through the cameras section; the edit after it
     * keeps every other setting, these too. */
    if (m->edit_ch >= 0 && man_settings(m) < 0) {
        memset(&u, 0, sizeof u);
        return;
    }
    if (m->edit_ch >= 0) {
        /* Nothing the URLs come from changed: they stay exactly as they
         * are (an ONVIF camera is not asked again, a URL read back with
         * defaults filled in is not rewritten). */
        int same = m->kind == UI_MANUAL_KEEP || !memcmp(&u, &m->orig, sizeof u);
        id = M()->disc_edit_manual ? M()->disc_edit_manual(same ? NULL : &u, ch, name, err, sizeof err) : -1;
    } else {
        id = M()->disc_assign_manual ? M()->disc_assign_manual(&u, ch, name, replace, err, sizeof err) : -1;
    }
    memset(&u, 0, sizeof u);
    if (id < 0) {
        man_show(m, _("Not saved"), err[0] ? err : _("cannot start"), UI_C(BAD));
        return;
    }
    m->job = (unsigned)id;
    m->saving = 1;
    man_busy(m, 1);
    man_show(m, _(LV_SYMBOL_REFRESH " Saving..."), "", UI_C(TEXT2));
}

static void man_save_cb(lv_event_t *e)
{
    man_t *m = lv_event_get_user_data(e);
    uint32_t sel = m->target ? lv_dropdown_get_selected(m->target) : UI_MAX_CHANNELS;
    int replace = sel < UI_MAX_CHANNELS && m->occupied[sel];
    if (replace && !m->asking) {
        char q[96];
        snprintf(q, sizeof q, _("Channel %d has a camera. Replace it?"), m->target_ch[sel]);
        man_ask(m, 1);
        man_show(m, q, "", UI_C(WARN));
        return;
    }
    man_ask(m, 0);
    man_save(m, replace);
}

/* A password field still "***" stands for the stored one: the first
 * change takes the stars away, what is typed is the new password. */
static void man_pass_cb(lv_event_t *e)
{
    man_t *m = lv_event_get_user_data(e);
    const char *t = lv_textarea_get_text(m->pass);
    if (!m->pass_kept || !strcmp(t, "***")) return;
    m->pass_kept = 0;
    char now[128] = "";
    const char *stars = strstr(t, "***");
    if (stars) snprintf(now, sizeof now, "%.*s%s", (int)(stars - t), t, stars + 3);
    else if (strspn(t, "*") != strlen(t)) return;       /* another text put there */
    lv_textarea_set_text(m->pass, now);
    memset(now, 0, sizeof now);
}

/* The window: adding (`edit` NULL), the channel `at` (0-based) chosen
 * in it, else the one the page was opened for, else the first empty one;
 * or editing channel `at`'s camera, `edit` its fields. */
static void man_open(chans_t *c, int at, const ui_manual_t *edit)
{
    man_t *m = lv_malloc_zeroed(sizeof *m);
    if (!m) return;
    m->jb = lv_malloc_zeroed(sizeof *m->jb);
    if (!m->jb) {
        lv_free(m);
        return;
    }
    win_t *w = &m->w;
    m->c = c;
    m->edit_ch = edit ? at : -1;
    win_open(w, _("Add a camera"), 160, 330, man_gone_cb, m);
    const char *user, *pass;
    creds(c, &user, &pass);
    if (edit) user = edit->user, pass = edit->pass;

    m->proto = win_choice(w, _("Protocol"), &m->row_proto, _(k_manual_opts));
    lv_obj_add_event_cb(m->proto, man_proto_cb, LV_EVENT_VALUE_CHANGED, m);
    m->host = win_field(w, _("Address"), &m->row_host, "", 0, 0, NULL, 127);
    lv_textarea_set_placeholder_text(m->host, "192.168.1.10");
    m->port = win_field(w, _("Port"), &m->row_port, "34567", 100, 0, "0123456789", 5);
    m->user = win_field(w, _("User"), &m->row_user, user, 0, 0, NULL, 63);
    m->pass = win_field(w, _("Password"), &m->row_pass, pass, 0, 1, NULL, 127);
    if (edit && !strcmp(pass, "***")) {
        m->pass_kept = 1;
        lv_obj_add_event_cb(m->pass, man_pass_cb, LV_EVENT_VALUE_CHANGED, m);
    }
    m->http = win_field(w, _("HTTP port"), &m->row_http, "", 100, 0, "0123456789", 5);
    lv_textarea_set_placeholder_text(m->http, "80");
    char tpls[256] = "";
    snprintf(tpls, sizeof tpls, "%s", _("Custom"));
    for (int i = 0; ui_rtsp_tpl(i); ++i) {
        size_t l = strlen(tpls);
        snprintf(tpls + l, sizeof tpls - l, "\n%s", ui_rtsp_tpl(i)->name);
    }
    m->tpl = win_choice(w, _("Template"), &m->row_tpl, tpls);
    lv_obj_add_event_cb(m->tpl, man_tpl_cb, LV_EVENT_VALUE_CHANGED, m);
    m->devch = win_field(w, _("Device channel"), &m->row_devch, "", 100, 0, "0123456789", 3);
    lv_textarea_set_placeholder_text(m->devch, _("All"));
    m->transport = win_choice(w, _("Transport"), &m->row_transport, _("Auto\nDHIP\nDVRIP"));
    m->mainp = win_field(w, _("Main stream"), &m->row_main, "", 0, 0, NULL, 255);
    m->subp = win_field(w, _("Sub-stream"), &m->row_sub, "", 0, 0, NULL, 255);
    lv_textarea_set_placeholder_text(m->subp, _("optional"));
    lv_obj_add_event_cb(m->devch, man_tpl_cb, LV_EVENT_VALUE_CHANGED, m);
    lv_obj_add_event_cb(m->mainp, man_path_cb, LV_EVENT_VALUE_CHANGED, m);
    lv_obj_add_event_cb(m->subp, man_path_cb, LV_EVENT_VALUE_CHANGED, m);

    char nm[64] = "";
    if (!edit) {
        /* Every IP channel; the one the page was opened for chosen, else
         * the first empty one, a camera's name shown. An analog input is
         * not a place for a camera: the Mode puts it on its channel. */
        char opts[UI_MAX_CHANNELS * 48] = "", url[1024];
        int first = -1, n = 0, want = -1, at_or = at >= 0 ? at : c->target;
        for (int ch = 0; ch < M()->channels && ch < UI_MAX_CHANNELS; ++ch) {
            if (slot_local(c, ch) || (M()->chan_analog && M()->chan_analog(ch))) continue;
            if (ch == at_or) want = n;
            slot_value(c, ch, "protocol", url, sizeof url);
            m->target_ch[n] = ch + 1;
            char num[16];
            ui_chan_num(ch, num, sizeof num);
            m->occupied[n] = url[0] != 0;
            size_t l = strlen(opts);
            if (url[0]) {
                slot_value(c, ch, "name", nm, sizeof nm);
                if (!nm[0]) snprintf(nm, sizeof nm, "%s", ui_channel(ch)->name);
                snprintf(opts + l, sizeof opts - l, _("%s%s%s%.24s (replace)"), n ? "\n" : "", num, nm[0] ? "-" : "", nm);
            } else {
                snprintf(opts + l, sizeof opts - l, _("%s%s  empty"), n ? "\n" : "", num);
                if (first < 0) first = n;
            }
            ++n;
        }
        m->target = win_choice(w, _("Channel"), NULL, opts);
        if (want >= 0) first = want;
        if (first >= 0) lv_dropdown_set_selected(m->target, (uint32_t)first);
        lv_obj_add_event_cb(m->target, man_target_cb, LV_EVENT_VALUE_CHANGED, m);
        nm[0] = 0;
    } else {
        slot_value(c, at, "name", nm, sizeof nm);
    }
    m->name = win_field(w, _("Name"), NULL, nm, 0, 0, NULL, 31);
    lv_textarea_set_placeholder_text(m->name, _("optional"));
    char v[8] = "on";                   /* a camera added: its clock is set unless switched off here */
    if (edit) slot_value(c, at, "time_sync", v, sizeof v);
    m->was_sync = !strcmp(v, "on");
    m->sync = win_switch(w, _("Time sync"), &m->row_sync, m->was_sync);
    m->events = win_choice(w, _("Events from"), &m->row_events, _(k_ev_opts));
    m->snap = win_choice(w, _("Snapshot source"), &m->row_snap, _(k_snap_opts));
    lv_obj_add_event_cb(m->snap, man_snap_cb, LV_EVENT_VALUE_CHANGED, m);
    if (edit) {
        char t[16] = "";
        slot_value(c, at, "events", t, sizeof t);
        m->was_events = val_index(k_ev_vals, 5, t);
        lv_dropdown_set_selected(m->events, m->was_events);
        slot_value(c, at, "snapshot_source", t, sizeof t);
        m->was_snap = val_index(k_snap_vals, 3, t);
        lv_dropdown_set_selected(m->snap, m->was_snap);
        slot_value(c, at, "snapshot_port", t, sizeof t);
        m->was_http = atoi(t);
        if (m->was_http > 0) lv_textarea_set_text(m->http, t);
        /* Off: the channel keeps the camera and its settings, its tile
         * empty, until it is on again. */
        slot_value(c, at, "enabled", v, sizeof v);
        m->was_on = strcmp(v, "0") != 0;
        m->enable = win_switch(w, _("Enable"), NULL, m->was_on);
    }

    m->result = ui_label(w->panel, "", VG_FONT_MD_LV, UI_C(TEXT2));
    m->detail = ui_label(w->panel, "", VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_t *say[] = { m->result, m->detail };
    for (int i = 0; i < 2; ++i) {
        lv_obj_set_width(say[i], LV_PCT(100));
        lv_label_set_long_mode(say[i], LV_LABEL_LONG_WRAP);
    }
    lv_obj_add_flag(m->detail, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t *r = row_box(w->panel, VG_SPACE_SM);
    m->test = win_btn(r, NULL, _("Test"), man_test_cb, m);
    win_gap(r);
    win_btn(r, NULL, TR(S_CANCEL), win_cancel_cb, NULL);
    m->save = win_btn(r, LV_SYMBOL_SAVE, _("Save"), man_save_cb, m);
    ui_btn_accent(m->save);

    lv_obj_t *conn[] = { m->proto, m->host, m->port, m->user, m->pass, m->devch, m->mainp, m->subp, m->transport };
    for (size_t i = 0; i < sizeof conn / sizeof conn[0]; ++i)
        lv_obj_add_event_cb(conn[i], man_edited_cb, LV_EVENT_VALUE_CHANGED, m);
    m->kind = UI_MANUAL_NETIP;
    if (edit) {
        char num[16];
        m->kind = (int)edit->kind;
        char ov[128] = "", op[16] = "";
        slot_value(c, at, "onvif_path", ov, sizeof ov);
        slot_value(c, at, "onvif_port", op, sizeof op);
        slot_value(c, at, "port", num, sizeof num);
        if (m->kind == UI_MANUAL_ONVIF) m->rtsp_port = atoi(num);
        m->onvif_known = m->kind == UI_MANUAL_RTSP && (ov[0] || atoi(op) > 0);
        lv_dropdown_set_selected(m->proto, manual_index(m->kind));
        m->filling = 1;
        lv_textarea_set_text(m->host, edit->host);
        snprintf(num, sizeof num, "%d", edit->port > 0 ? edit->port : manual_port(m->kind));
        lv_textarea_set_text(m->port, num);
        snprintf(num, sizeof num, "%d", edit->dev_channel > 0 ? edit->dev_channel : 1);
        lv_textarea_set_text(m->devch, num);
        lv_textarea_set_text(m->mainp, edit->main_path);
        lv_textarea_set_text(m->subp, edit->sub_path);
        lv_dropdown_set_selected(m->transport, !strcmp(edit->transport, "dhip") ? 1 : !strcmp(edit->transport, "dvrip") ? 2 : 0);
        m->filling = 0;
        if (m->kind == UI_MANUAL_RTSP) man_path_seen(m);
        man_read(m, &m->orig);
        m->edited = 0;
        m->gen = M()->config_generation ? M()->config_generation() : 0;
    }
    man_snap_usual(m);
    man_rows(m);
    man_title(m);
    if (m->kind == UI_MANUAL_KEEP) lv_obj_add_flag(m->test, LV_OBJ_FLAG_HIDDEN);
    m->timer = lv_timer_create(man_poll_cb, POLL_MS, m);
    ui_popup_focus_obj(m->kind == UI_MANUAL_KEEP ? m->name : m->proto);
    ui_popup_place(NULL);
}

static void manual_open(chans_t *c, int at) { man_open(c, at, NULL); }

/* A channel's edit icon, E: its camera in the window, filled in. An empty
 * channel: the window adding one there. */
static void edit_open(chans_t *c, int ch)
{
    if (slot_empty(c, ch)) {
        scan_out_of_the_way(c);
        manual_open(c, ch);
        return;
    }
    ui_cam_fields_t f;
    char num[16];
    memset(&f, 0, sizeof f);
    slot_value(c, ch, "protocol", f.protocol, sizeof f.protocol);
    slot_value(c, ch, "host", f.host, sizeof f.host);
    slot_value(c, ch, "user", f.user, sizeof f.user);
    slot_value(c, ch, "password", f.pass, sizeof f.pass);
    slot_value(c, ch, "stream", f.stream, sizeof f.stream);
    slot_value(c, ch, "path", f.path, sizeof f.path);
    slot_value(c, ch, "sub_path", f.sub_path, sizeof f.sub_path);
    slot_value(c, ch, "onvif_path", f.onvif_path, sizeof f.onvif_path);
    slot_value(c, ch, "transport", f.transport, sizeof f.transport);
    slot_value(c, ch, "port", num, sizeof num);
    f.port = atoi(num);
    slot_value(c, ch, "channel", num, sizeof num);
    f.channel = atoi(num);
    slot_value(c, ch, "onvif_port", num, sizeof num);
    f.onvif_port = atoi(num);
    ui_manual_t u;
    if (ui_manual_from_fields(&f, &u) < 0) {
        memset(&u, 0, sizeof u);
        u.kind = UI_MANUAL_KEEP;
    }
    memset(&f, 0, sizeof f);
    scan_out_of_the_way(c);
    man_open(c, ch, &u);
    memset(&u, 0, sizeof u);
}

void ui_channels_add_at(int ch)
{
    ui_channels_open_at(ch);
    if (g_ch && ch >= 0 && ch < n_channels()) manual_open(g_ch, ch);
}
