/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_set_fwup.c — Operation > Upgrade (docs/ui.md, docs/management.md):
 * the firmware that runs, the builds on offer online, release archives on
 * USB sticks and disks, and the upgrade's own screen.
 *
 *   the page      what runs; Check online and the builds this board has
 *                 in the manifest; the archives found under /mnt; Keep
 *                 the settings or reset them to the firmware's. Getting
 *                 and checking an archive shows here with Cancel; then a
 *                 question names the build running and the one to be
 *                 written, and the settings' fate.
 *   the overlay   from the confirmation on, the whole screen, whatever
 *                 page is open and whether the upgrade came from here or
 *                 the API: the steps, how far, and "do not power off". It
 *                 takes every click and key. sysupgrade stops vigild
 *                 seconds into it; the screen then keeps this picture
 *                 (hal_keep_screen) until the board restarts, so what it
 *                 says holds for the minutes that follow.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ui_i18n.h"
#include "ui_settings.h"
#include "ui_theme.h"

#define TICK_MS 1000

static const ui_mgmt_t *MG(void) { return ui_model()->mgmt; }
static int have(void) { return MG() && MG()->fw_status && MG()->fw_start; }

static int busy_state(int s) { return s >= UI_FW_RECEIVING && s <= UI_FW_VERIFYING; }
static int flash_state(int s) { return s == UI_FW_STOPPING || s == UI_FW_FLASHING; }

/* Megabytes to a tenth: an archive is a few of them. */
static void mb(unsigned long long b, char *out, size_t cap)
{
    if (b >= 100ull << 20) ui_set_size_text(b, out, cap);
    else snprintf(out, cap, _("%.1f MB"), (double)b / (1 << 20));
}

static void day(long long t, char *out, size_t cap)
{
    if (!t) {
        snprintf(out, cap, "-");
        return;
    }
    time_t tt = (time_t)t;
    struct tm tm;
    gmtime_r(&tt, &tm);
    ui_format_date(&tm, out, cap);
}

/* "nightly-20261128-aaaaaaa (master+aaaaaaa, 2026-11-28)", or what can
 * be said without the rootfs. */
static void to_text(const ui_fw_t *f, char *out, size_t cap)
{
    if (f->to[0]) {
        snprintf(out, cap, "%s", f->to);
    } else if (f->kernel[0]) {
        char d[16];
        day(f->kernel_time, d, sizeof d);
        snprintf(out, cap, _("not known before writing (kernel %s, built %s)"), f->kernel, d);
    } else {
        snprintf(out, cap, _("not known before writing"));
    }
}

static void from_text(const ui_fw_t *f, char *out, size_t cap)
{
    if (f->from.version[0]) snprintf(out, cap, "%s (%s)", f->from.build[0] ? f->from.build : "?", f->from.version);
    else snprintf(out, cap, "%s", f->from.build[0] ? f->from.build : _("unknown"));
}

static const char *base(const char *path)
{
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

/* ---- the overlay --------------------------------------------------------------------------- */

static struct {
    lv_obj_t *root, *route, *steps[5], *fill, *pct, *stage, *settings;
    int       shown;
    ui_fw_t   fw;
} O;

static const char *const DONE[5] = { "", N_("Checked"), N_("Recording stopped"), N_("Written"), "" };
static const char *const STEP[5] = { N_("Get the firmware"), N_("Check it"), N_("Stop recording"), N_("Write it to the flash"),
                                     N_("Restart on the new firmware") };

static void overlay_build(void)
{
    O.root = lv_obj_create(lv_layer_top());
    ui_plain(O.root);
    lv_obj_set_size(O.root, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(O.root, UI_C(BG), 0);
    lv_obj_set_style_bg_opa(O.root, LV_OPA_COVER, 0);
    lv_obj_add_flag(O.root, LV_OBJ_FLAG_CLICKABLE);     /* nothing below takes a click */
    lv_obj_t *card = lv_obj_create(O.root);
    ui_plain(card);
    lv_obj_add_style(card, &ui_st_panel, 0);
    lv_obj_set_size(card, UI_PX(860), LV_SIZE_CONTENT);
    lv_obj_center(card);
    lv_obj_set_style_pad_all(card, VG_SPACE_XL + VG_SPACE_SM, 0);
    lv_obj_set_style_pad_row(card, VG_SPACE_LG, 0);
    lv_obj_set_layout(card, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    ui_label(card, _(LV_SYMBOL_DOWNLOAD "  Firmware upgrade"), VG_FONT_XL_LV, UI_C(TEXT));
    O.route = ui_label(card, "", VG_FONT_MD_LV, UI_C(TEXT2));
    lv_obj_set_width(O.route, LV_PCT(100));
    lv_label_set_long_mode(O.route, LV_LABEL_LONG_WRAP);
    lv_obj_t *list = lv_obj_create(card);
    ui_plain(list);
    lv_obj_set_size(list, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(list, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(list, VG_SPACE_SM, 0);
    for (int i = 0; i < 5; ++i) O.steps[i] = ui_label(list, "", VG_FONT_LG_LV, UI_C(TEXT2));
    lv_obj_t *track = lv_obj_create(card);
    ui_plain(track);
    lv_obj_set_size(track, LV_PCT(100), UI_PX(14));
    lv_obj_set_style_bg_color(track, UI_C(PANEL2), 0);
    lv_obj_set_style_bg_opa(track, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(track, VG_RADIUS_SM, 0);
    O.fill = lv_obj_create(track);
    ui_plain(O.fill);
    lv_obj_set_size(O.fill, 0, LV_PCT(100));
    lv_obj_set_style_bg_color(O.fill, UI_C(ACCENT), 0);
    lv_obj_set_style_bg_opa(O.fill, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(O.fill, VG_RADIUS_SM, 0);
    lv_obj_t *row = lv_obj_create(card);
    ui_plain(row);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    O.stage = ui_label(row, "", VG_FONT_MD_LV, UI_C(TEXT2));
    lv_obj_align(O.stage, LV_ALIGN_LEFT_MID, 0, 0);
    O.pct = ui_label(row, "", VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_align(O.pct, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_t *warn = ui_label(card, _(LV_SYMBOL_WARNING "  Do not power off or unplug the recorder."), VG_FONT_XL_LV,
                              UI_C(WARN));
    (void)warn;
    lv_obj_t *n = ui_label(card, _("The recording has stopped. While the flash is written vigil is not running: this "
                                 "picture stays as it is, and the recorder restarts by itself on the new firmware "
                                 "when it is done, in a few minutes."), VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_width(n, LV_PCT(100));
    lv_label_set_long_mode(n, LV_LABEL_LONG_WRAP);
    O.settings = ui_label(card, "", VG_FONT_MD_LV, UI_C(TEXT2));
    lv_obj_set_width(O.settings, LV_PCT(100));
    lv_label_set_long_mode(O.settings, LV_LABEL_LONG_WRAP);
}

static void overlay_fill(const ui_fw_t *f)
{
    char a[160], b[160], t[400];
    from_text(f, a, sizeof a);
    to_text(f, b, sizeof b);
    snprintf(t, sizeof t, "%s  " LV_SYMBOL_RIGHT "  %s", a, b);
    lv_label_set_text(O.route, t);
    const char *got = f->source == UI_FW_SRC_UPLOAD ? _("Received the file") : f->source == UI_FW_SRC_ONLINE
                                                                            ? _("Downloaded") : _("Read from the disk");
    /* Steps 0..2 are vigild's and done by now; the flash is sysupgrade's. */
    int cur = f->state == UI_FW_STOPPING ? 2 : 3;
    for (int i = 0; i < 5; ++i) {
        const char *mark = i < cur ? LV_SYMBOL_OK : i == cur ? LV_SYMBOL_RIGHT : "  ";
        snprintf(t, sizeof t, "%s   %s", mark, i >= cur ? _(STEP[i]) : i == 0 ? got : _(DONE[i]));
        lv_label_set_text(O.steps[i], t);
        lv_obj_set_style_text_color(O.steps[i], i < cur ? UI_C(OK) : i == cur ? UI_C(TEXT) : UI_C(TEXT2), 0);
    }
    int pct = f->percent < 0 ? 0 : f->percent > 100 ? 100 : f->percent;
    lv_obj_set_width(O.fill, LV_PCT(pct));
    snprintf(t, sizeof t, "%d %%", pct);
    lv_label_set_text(O.pct, t);
    snprintf(t, sizeof t, "%s", f->stage[0] ? f->stage : "");
    lv_label_set_text(O.stage, t);
    lv_label_set_text(O.settings, f->wipe ? _("The settings are reset to the factory defaults: cameras, users and "
                                            "passwords are erased.")
                                          : _("The settings are kept."));
    lv_obj_set_style_text_color(O.settings, f->wipe ? UI_C(BAD) : UI_C(TEXT2), 0);
}

static int g_page_open;              /* Operation > Upgrade is open: it says it itself */

static void details_now(void *arg)
{
    (void)arg;
    ui_operation_open(UI_OPERATION_UPGRADE);
}

static void announce_cb(lv_event_t *e)
{
    int more = lv_obj_get_user_data(lv_event_get_target(e)) != NULL;
    ui_popup_close();
    if (more) ui_with_perm(UI_PERM_SYSTEM, details_now, NULL);
}

/* How an upgrade ended, said once wherever the user is: after a refusal
 * (the upgrade's screen goes, or sysupgrade started vigild again) or
 * after the reboot onto the new firmware. */
static void announce(const ui_fw_t *f)
{
    int ok = f->state == UI_FW_DONE;
    lv_obj_t *panel = ui_popup_open(NULL, 620);
    lv_obj_set_style_pad_all(panel, VG_SPACE_XL, 0);
    lv_obj_set_style_pad_row(panel, VG_SPACE_LG, 0);
    lv_obj_set_style_border_color(panel, ok ? UI_C(OK) : UI_C(BAD), 0);
    ui_label(panel, ok ? _(LV_SYMBOL_OK "  Firmware upgraded") : _(LV_SYMBOL_WARNING "  The firmware upgrade did not happen"),
             VG_FONT_LG_LV, ok ? UI_C(OK) : UI_C(BAD));
    lv_obj_t *l = ui_label(panel, f->msg[0] ? ui_tm(f->msg) : "-", VG_FONT_MD_LV, UI_C(TEXT));
    lv_obj_set_width(l, LV_PCT(100));
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_t *row = lv_obj_create(panel);
    ui_plain(row);
    ui_ring_room(row);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(row, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, VG_SPACE_MD, 0);
    lv_obj_t *more = ui_btn(row, NULL, _("Details"));
    lv_obj_set_user_data(more, (void *)1);
    lv_obj_add_event_cb(more, announce_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *close = ui_btn(row, NULL, _("Close"));
    ui_btn_accent(close);
    lv_obj_add_event_cb(close, announce_cb, LV_EVENT_CLICKED, NULL);
    ui_popup_focus(row, close, LV_GRIDNAV_CTRL_ROLLOVER);
    ui_popup_place(NULL);
}

void ui_fwup_tick(void)
{
    if (!have()) return;
    ui_fw_t f;
    MG()->fw_status(&f);
    static int last = -1;
    int ended = (f.state == UI_FW_FAILED || f.state == UI_FW_DONE) &&
                (last < 0 || flash_state(last) || (last != f.state && !busy_state(last) && last != UI_FW_READY));
    if (ended && !g_page_open && !(ui_popup_is_open())) announce(&f);
    last = f.state;
    int on = flash_state(f.state);
    if (on && !O.shown) {
        ui_popup_close();
        if (!O.root) overlay_build();
        lv_obj_remove_flag(O.root, LV_OBJ_FLAG_HIDDEN);
        O.shown = 1;
    } else if (!on && O.shown) {
        lv_obj_add_flag(O.root, LV_OBJ_FLAG_HIDDEN);
        O.shown = 0;
    }
    if (!on) return;
    lv_obj_move_foreground(O.root);
    if (memcmp(&f, &O.fw, sizeof f)) {
        O.fw = f;
        overlay_fill(&f);
    }
}

int ui_fwup_blocking(void) { return O.shown; }

/* ---- the page -------------------------------------------------------------------------------- */

typedef struct {
    ui_set_t       *s;
    lv_obj_t       *pane, *body;
    lv_timer_t     *timer;
    ui_fw_t         fw;
    ui_fw_online_t  on;
    ui_fw_file_t    files[UI_FW_FILES];
    int             n_files, others;
    /* what the page was built for */
    int             b_state, b_running, b_files;
    long long       b_checked;
    char            b_sig[UI_FW_FILES * 32];
    int             wipe;           /* the Settings choice, kept across rebuilds */
    int             ver;            /* the online choice */
    int             asked;          /* the question for this ready state was put */
    int             asking;         /* it is on the screen */
    lv_obj_t       *wipe_dd, *ver_dd, *fill, *prog;
} fwup_t;

static void build(fwup_t *u);

static void files_sig(fwup_t *u, char *out, size_t cap)
{
    out[0] = 0;
    for (int i = 0; i < u->n_files; ++i) {
        size_t l = strlen(out);
        snprintf(out + l, cap - l, "%s%llu|", u->files[i].path, u->files[i].size);
    }
}

static void poll(fwup_t *u)
{
    MG()->fw_status(&u->fw);
    if (MG()->fw_online) MG()->fw_online(&u->on);
    u->n_files = MG()->fw_files ? MG()->fw_files(u->files, UI_FW_FILES, &u->others) : 0;
}

static lv_obj_t *track(lv_obj_t *parent, lv_obj_t **fill)
{
    lv_obj_t *t = lv_obj_create(parent);
    ui_plain(t);
    lv_obj_set_size(t, LV_PCT(100), UI_PX(8));
    lv_obj_set_style_bg_color(t, UI_C(PANEL2), 0);
    lv_obj_set_style_bg_opa(t, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(t, VG_RADIUS_SM, 0);
    *fill = lv_obj_create(t);
    ui_plain(*fill);
    lv_obj_set_size(*fill, 0, LV_PCT(100));
    lv_obj_set_style_bg_color(*fill, UI_C(ACCENT), 0);
    lv_obj_set_style_bg_opa(*fill, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(*fill, VG_RADIUS_SM, 0);
    return t;
}

/* How far the step under way is, 0..100: the bytes in, or the check. */
static int bar(const ui_fw_t *f)
{
    int v = f->state == UI_FW_VERIFYING ? (f->percent - 40) * 10
          : f->total ? (int)(f->bytes * 100 / f->total) : 0;
    return v < 0 ? 0 : v > 100 ? 100 : v;
}

static void progress_text(const fwup_t *u, char *out, size_t cap)
{
    const ui_fw_t *f = &u->fw;
    char a[24], b[24];
    mb(f->bytes, a, sizeof a);
    mb(f->total, b, sizeof b);
    if ((f->state == UI_FW_DOWNLOADING || f->state == UI_FW_RECEIVING) && f->total)
        snprintf(out, cap, _("%s: %s of %s"), f->stage, a, b);
    else if (f->state == UI_FW_RECEIVING) snprintf(out, cap, "%s: %s", f->stage, a);
    else snprintf(out, cap, "%s", f->stage);
}

/* ---- the question ---- */

static void ask_gone_cb(lv_event_t *e)
{
    fwup_t *u = lv_event_get_user_data(e);
    u->asking = 0;
}

static void ask_cb(lv_event_t *e)
{
    fwup_t *u = lv_event_get_user_data(e);
    int yes = lv_obj_get_user_data(lv_event_get_target(e)) != NULL;
    ui_popup_close();
    char err[256] = "";
    if (yes) {
        if (MG()->fw_confirm(err, sizeof err) < 0) ui_toast(UI_TOAST_BAD, "%s", err[0] ? ui_tm(err) : _("not started"));
    } else {
        MG()->fw_cancel();
        ui_toast(UI_TOAST_OK, _("Upgrade cancelled: nothing was changed"));
    }
    poll(u);
    build(u);
}

static void kv(lv_obj_t *panel, const char *k, const char *v, lv_color_t c)
{
    lv_obj_t *r = lv_obj_create(panel);
    ui_plain(r);
    lv_obj_set_size(r, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(r, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(r, VG_SPACE_LG, 0);
    lv_obj_t *kl = ui_label(r, k, VG_FONT_MD_LV, UI_C(TEXT2));
    lv_obj_set_width(kl, UI_PX(170));
    lv_obj_t *vl = ui_label(r, v, VG_FONT_MD_LV, c);
    lv_obj_set_flex_grow(vl, 1);
    lv_label_set_long_mode(vl, LV_LABEL_LONG_WRAP);
}

static void ask(fwup_t *u)
{
    const ui_fw_t *f = &u->fw;
    lv_obj_t *panel = ui_popup_open(NULL, 760);
    lv_obj_set_style_pad_all(panel, VG_SPACE_XL, 0);
    lv_obj_set_style_pad_row(panel, VG_SPACE_MD, 0);
    lv_obj_set_style_border_color(panel, f->wipe ? UI_C(BAD) : UI_C(ACCENT), 0);
    lv_obj_add_event_cb(panel, ask_gone_cb, LV_EVENT_DELETE, u);
    u->asking = 1;
    ui_label(panel, _("Upgrade the firmware?"), VG_FONT_XL_LV, UI_C(TEXT));
    char a[200], b[200], c[400];
    from_text(f, a, sizeof a);
    to_text(f, b, sizeof b);
    kv(panel, _("Running now"), a, UI_C(TEXT));
    kv(panel, _("New firmware"), b, f->to[0] ? UI_C(ACCENT) : UI_C(TEXT));
    char size[24];
    mb(f->size, size, sizeof size);
    if (f->source == UI_FW_SRC_FILE) snprintf(c, sizeof c, "%s (%s)", f->what, size);
    else if (f->source == UI_FW_SRC_ONLINE) {
        int chan = !strcmp(f->what, "nightly") || !strcmp(f->what, "latest");
        if (chan) snprintf(c, sizeof c, _("downloaded from the build index, the %s channel (%s)"), f->what, size);
        else snprintf(c, sizeof c, _("downloaded from the build index (%s)"), size);
    }
    else snprintf(c, sizeof c, _("uploaded: %s"), f->what);
    kv(panel, _("Source"), c, UI_C(TEXT2));
    kv(panel, _("Settings"), f->wipe ? _("RESET to the factory defaults: every camera, user, password and setting is "
                                    "erased")
                                  : _("kept (cameras, users, recordings)"),
       f->wipe ? UI_C(BAD) : UI_C(TEXT));
    lv_obj_t *n = ui_label(panel, _("Recording stops, the flash is written and the recorder restarts by itself in a "
                                  "few minutes. Do not power it off meanwhile. The boot loader is not touched."),
                           VG_FONT_SM_LV, UI_C(TEXT2));
    lv_obj_set_width(n, LV_PCT(100));
    lv_label_set_long_mode(n, LV_LABEL_LONG_WRAP);
    lv_obj_t *row = lv_obj_create(panel);
    ui_plain(row);
    ui_ring_room(row);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(row, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, VG_SPACE_MD, 0);
    lv_obj_t *no = ui_btn(row, NULL, _("Cancel"));
    lv_obj_add_event_cb(no, ask_cb, LV_EVENT_CLICKED, u);
    lv_obj_t *yes = ui_btn(row, LV_SYMBOL_DOWNLOAD, f->wipe ? _("Reset and upgrade") : _("Upgrade now"));
    if (f->wipe) {
        lv_obj_set_style_bg_color(yes, UI_C(BAD), 0);
        lv_obj_set_style_bg_opa(yes, LV_OPA_COVER, 0);
    } else {
        ui_btn_accent(yes);
    }
    lv_obj_set_user_data(yes, (void *)1);
    lv_obj_add_event_cb(yes, ask_cb, LV_EVENT_CLICKED, u);
    /* Enter at once keeps the firmware: writing it takes a deliberate move. */
    ui_popup_focus(row, no, LV_GRIDNAV_CTRL_ROLLOVER);
    ui_popup_place(NULL);
}

/* ---- actions ---- */

static void start(fwup_t *u, int source, const char *what)
{
    char err[256] = "";
    u->wipe = u->wipe_dd ? (int)lv_dropdown_get_selected(u->wipe_dd) : 0;
    if (MG()->fw_start(source, what, u->wipe, 0, err, sizeof err) < 0) {
        ui_toast(UI_TOAST_BAD, "%s", err[0] ? ui_tm(err) : _("the upgrade did not start"));
        return;
    }
    u->asked = 0;
    poll(u);
    build(u);
}

static void file_cb(lv_event_t *e)
{
    fwup_t *u = lv_event_get_user_data(e);
    int i = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    if (i >= 0 && i < u->n_files) start(u, UI_FW_SRC_FILE, u->files[i].path);
}

/* The online choice's build: the channels first, then every build. */
static const char *choice(fwup_t *u, int sel)
{
    int k = 0;
    if (u->on.nightly[0] && sel == k++) return "nightly";
    if (u->on.latest[0] && sel == k++) return "latest";
    for (int i = 0; i < u->on.n; ++i)
        if (sel == k++) return u->on.b[i].build;
    return NULL;
}

static void online_cb(lv_event_t *e)
{
    fwup_t *u = lv_event_get_user_data(e);
    const char *what = u->ver_dd ? choice(u, (int)lv_dropdown_get_selected(u->ver_dd)) : NULL;
    if (what) start(u, UI_FW_SRC_ONLINE, what);
}

static void ver_cb(lv_event_t *e)
{
    fwup_t *u = lv_event_get_user_data(e);
    u->ver = (int)lv_dropdown_get_selected(u->ver_dd);
}

static void wipe_cb(lv_event_t *e)
{
    fwup_t *u = lv_event_get_user_data(e);
    u->wipe = (int)lv_dropdown_get_selected(u->wipe_dd);
    build(u);
}

static void check_cb(lv_event_t *e)
{
    fwup_t *u = lv_event_get_user_data(e);
    char err[256] = "";
    if (!MG()->fw_check || MG()->fw_check(err, sizeof err) < 0) {
        ui_toast(UI_TOAST_BAD, "%s", err[0] ? ui_tm(err) : _("cannot check"));
        return;
    }
    poll(u);
    build(u);
}

static void cancel_cb(lv_event_t *e)
{
    fwup_t *u = lv_event_get_user_data(e);
    MG()->fw_cancel();
    poll(u);
    build(u);
}

static void review_cb(lv_event_t *e) { ask(lv_event_get_user_data(e)); }

static void dismiss_cb(lv_event_t *e)
{
    fwup_t *u = lv_event_get_user_data(e);
    MG()->fw_dismiss();
    poll(u);
    build(u);
}

/* ---- building ---- */

static const ui_fw_offer_t *offer(const fwup_t *u, const char *id)
{
    for (int i = 0; i < u->on.n; ++i)
        if (!strcmp(u->on.b[i].build, id)) return &u->on.b[i];
    return NULL;
}

static void offer_text(const ui_fw_offer_t *o, char *out, size_t cap)
{
    char d[16], s[24];
    day(o->date, d, sizeof d);
    mb(o->size, s, sizeof s);
    snprintf(out, cap, "%s  (%s, %s%s)", o->build, d, s, o->current ? _(", running now") : "");
}

static void online_build(fwup_t *u)
{
    lv_obj_t *p = ui_set_section(u->body, _("Online"));
    lv_obj_set_style_pad_row(p, VG_SPACE_SM, 0);
    lv_obj_t *row = ui_set_hbox(p);
    lv_obj_t *btn = ui_set_button(u->s, row, LV_SYMBOL_REFRESH, u->on.running ? _("Checking...") : _("Check online"));
    lv_obj_add_event_cb(btn, check_cb, LV_EVENT_CLICKED, u);
    if (u->on.running || !MG()->fw_check) lv_obj_add_state(btn, LV_STATE_DISABLED);
    char t[320];
    if (!u->on.checked) {
        ui_label(row, _("  The OpenIPC build index: which builds exist for this recorder."), VG_FONT_SM_LV,
                 UI_C(TEXT2));
        return;
    }
    char when[32];
    ui_set_time_text(u->on.checked, when, sizeof when);
    if (!u->on.ok) {
        snprintf(t, sizeof t, _(LV_SYMBOL_WARNING "  The check at %s failed: %s"), when, ui_tm(u->on.error));
        ui_set_note(p, t, UI_C(WARN));
        return;
    }
    if (!u->on.n) {
        snprintf(t, sizeof t, _("Checked %s: the build index has no builds for %s yet. Upgrade from a file instead "
                 "(below, or through the API)."), when, u->on.platform[0] ? u->on.platform : _("this board"));
        ui_set_note(p, t, UI_C(TEXT2));
        return;
    }
    const ui_fw_offer_t *n = u->on.nightly[0] ? offer(u, u->on.nightly) : NULL;
    if (n && n->current) snprintf(t, sizeof t, _("Checked %s: this is the newest nightly build."), when);
    else if (n && n->date > u->fw.from.date) snprintf(t, sizeof t, _("Checked %s: a newer build is out."), when);
    else snprintf(t, sizeof t, _("Checked %s: %d build(s) for %s."), when, u->on.n, u->on.platform);
    ui_set_note(p, t, n && !n->current && n->date > u->fw.from.date ? UI_C(OK) : UI_C(TEXT2));
    /* Nightly, latest, then each build. */
    char opts[UI_FW_OFFERS * 96 + 256] = "";
    int count = 0;
    static const char *const CH[2] = { N_("Nightly"), N_("Latest") };
    const char *ids[2] = { u->on.nightly, u->on.latest };
    for (int c = 0; c < 2; ++c) {
        if (!ids[c][0]) continue;
        const ui_fw_offer_t *o = offer(u, ids[c]);
        char line[128];
        if (o) offer_text(o, line, sizeof line);
        else snprintf(line, sizeof line, "%s", ids[c]);
        size_t l = strlen(opts);
        snprintf(opts + l, sizeof opts - l, "%s%s: %s", count ? "\n" : "", _(CH[c]), line);
        ++count;
    }
    for (int i = 0; i < u->on.n; ++i) {
        char line[128];
        offer_text(&u->on.b[i], line, sizeof line);
        size_t l = strlen(opts);
        snprintf(opts + l, sizeof opts - l, "%s%s", count ? "\n" : "", line);
        ++count;
    }
    lv_obj_t *box = ui_set_row(p, _("Version"), NULL);
    lv_obj_t *hb = ui_set_hbox(box);
    /* a long word for Upgrade goes under the list, not past the edge */
    lv_obj_set_width(hb, LV_PCT(100));
    lv_obj_set_flex_flow(hb, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_row(hb, VG_SPACE_SM, 0);
    u->ver_dd = ui_set_dropdown(u->s, hb, opts, u->ver < count ? u->ver : 0, 470);
    lv_obj_add_event_cb(u->ver_dd, ver_cb, LV_EVENT_VALUE_CHANGED, u);
    lv_obj_t *go = ui_set_button(u->s, hb, LV_SYMBOL_DOWNLOAD, _("Upgrade..."));
    ui_btn_accent(go);
    lv_obj_add_event_cb(go, online_cb, LV_EVENT_CLICKED, u);
    if (!u->on.listed && u->fw.from.build[0]) {
        snprintf(t, sizeof t, _("%s is not in the index (a local build, or an old one): a build chosen here cannot "
                 "take you back to it."), u->fw.from.build);
        ui_set_note(p, t, UI_C(TEXT2));
    }
}

static void files_build(fwup_t *u)
{
    lv_obj_t *p = ui_set_section(u->body, _("From a USB stick or disk"));
    char t[384];
    if (!u->n_files) {
        snprintf(t, sizeof t, _("No firmware archive found. Copy openipc.%s-nor-lite-split.tgz (from the OpenIPC "
                 "release for this board) to a USB stick, in its top folder, and plug it in.%s"),
                 u->fw.from.soc[0] ? u->fw.from.soc : "<soc>",
                 u->others ? _(" (Other .tgz files are there, not named like a release archive.)") : "");
        ui_set_note(p, t, UI_C(TEXT2));
        return;
    }
    for (int i = 0; i < u->n_files; ++i) {
        const ui_fw_file_t *f = &u->files[i];
        char size[24], when[32];
        mb(f->size, size, sizeof size);
        ui_set_time_text(f->mtime, when, sizeof when);
        lv_obj_t *box = ui_set_row(p, base(f->path), NULL);
        lv_obj_t *hb = ui_set_hbox(box);
        char dir[192];
        snprintf(dir, sizeof dir, "%.*s", (int)(base(f->path) - f->path > 1 ? base(f->path) - f->path - 1 : 1),
                 f->path);
        snprintf(t, sizeof t, _("%s   %s   in %s"), size, when, dir);
        lv_obj_t *l = ui_label(hb, t, VG_FONT_SM_LV, UI_C(TEXT2));
        /* What a smaller UI leaves of the row's width goes to it. */
        int sw = lv_display_get_horizontal_resolution(NULL);
        lv_obj_set_width(l, UI_PX(380) + sw - UI_PX(sw));
        lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
        if (f->ours) {
            lv_obj_t *b = ui_set_button(u->s, hb, LV_SYMBOL_DOWNLOAD, _("Upgrade..."));
            lv_obj_set_user_data(b, (void *)(intptr_t)i);
            lv_obj_add_event_cb(b, file_cb, LV_EVENT_CLICKED, u);
        } else {
            snprintf(t, sizeof t, _("for %s"), f->soc);
            ui_label(hb, t, VG_FONT_SM_LV, UI_C(WARN));
        }
    }
}

static void build(fwup_t *u)
{
    lv_obj_clean(u->body);
    u->wipe_dd = u->ver_dd = u->fill = u->prog = NULL;
    const ui_fw_t *f = &u->fw;
    u->b_state = f->state;
    u->b_running = u->on.running;
    u->b_checked = u->on.checked;
    u->b_files = u->n_files;
    files_sig(u, u->b_sig, sizeof u->b_sig);

    char t[512], a[200];
    lv_obj_t *p = ui_set_section(u->body, NULL);
    ui_set_info(p, _("Firmware"), f->from.build[0] ? f->from.build : "unknown");
    ui_set_info(p, _("Version"), f->from.version[0] ? f->from.version : "-");
    snprintf(t, sizeof t, "%s%s%s", f->from.platform[0] ? f->from.platform : "-", f->from.soc[0] ? _("   SoC ") : "",
             f->from.soc);
    ui_set_info(p, _("Platform"), t);
    day(f->from.date, a, sizeof a);
    ui_set_info(p, _("Built"), a);

    if (busy_state(f->state) || f->state == UI_FW_READY) {
        lv_obj_t *s = ui_set_section(u->body, f->state == UI_FW_READY ? _("Ready to upgrade") : _("Getting the firmware"));
        lv_obj_set_style_pad_row(s, VG_SPACE_MD, 0);
        lv_obj_set_style_pad_ver(s, VG_SPACE_LG, 0);
        if (f->state == UI_FW_READY) {
            char b[200];
            from_text(f, a, sizeof a);
            to_text(f, b, sizeof b);
            snprintf(t, sizeof t, "%s  " LV_SYMBOL_RIGHT "  %s", a, b);
            ui_set_note(s, t, UI_C(TEXT));
            ui_set_note(s, f->wipe ? _("The settings will be reset to the factory defaults.") : _("The settings are kept."),
                        f->wipe ? UI_C(BAD) : UI_C(TEXT2));
        } else {
            track(s, &u->fill);
            lv_obj_set_width(u->fill, LV_PCT(bar(f)));
            progress_text(u, t, sizeof t);
            u->prog = ui_set_note(s, t, UI_C(TEXT2));
        }
        lv_obj_t *hb = ui_set_hbox(s);
        lv_obj_t *c = ui_set_button(u->s, hb, LV_SYMBOL_CLOSE, TR(S_CANCEL));
        lv_obj_add_event_cb(c, cancel_cb, LV_EVENT_CLICKED, u);
        if (f->state == UI_FW_READY) {
            lv_obj_t *r = ui_set_button(u->s, hb, LV_SYMBOL_DOWNLOAD, _("Upgrade..."));
            ui_btn_accent(r);
            lv_obj_add_event_cb(r, review_cb, LV_EVENT_CLICKED, u);
            if (!u->asked) {
                u->asked = 1;
                ask(u);
            }
        }
        return;
    }
    if (flash_state(f->state)) {
        ui_set_note(u->body, _("Upgrading..."), UI_C(TEXT2));
        return;
    }
    if (f->state == UI_FW_FAILED || f->state == UI_FW_DONE) {
        int ok = f->state == UI_FW_DONE;
        lv_obj_t *s = ui_set_section(u->body, NULL);
        lv_obj_set_style_pad_row(s, VG_SPACE_MD, 0);
        lv_obj_set_style_pad_ver(s, VG_SPACE_LG, 0);
        lv_obj_set_style_border_color(s, ok ? UI_C(OK) : UI_C(BAD), 0);
        lv_obj_set_style_border_width(s, 2, 0);
        ui_label(s, ok ? _(LV_SYMBOL_OK "  Upgraded") : _(LV_SYMBOL_WARNING "  The upgrade did not happen"), VG_FONT_LG_LV,
                 ok ? UI_C(OK) : UI_C(BAD));
        ui_set_note(s, f->msg[0] ? ui_tm(f->msg) : "-", UI_C(TEXT));
        lv_obj_t *hb = ui_set_hbox(s);
        lv_obj_t *b = ui_set_button(u->s, hb, LV_SYMBOL_OK, _("OK"));
        lv_obj_add_event_cb(b, dismiss_cb, LV_EVENT_CLICKED, u);
    }
    online_build(u);
    files_build(u);
    lv_obj_t *s = ui_set_section(u->body, _("After the upgrade"));
    lv_obj_t *box = ui_set_row(s, _("Settings"), NULL);
    u->wipe_dd = ui_set_dropdown(u->s, box, _("Keep them\nReset to the factory defaults"), u->wipe, 360);
    lv_obj_add_event_cb(u->wipe_dd, wipe_cb, LV_EVENT_VALUE_CHANGED, u);
    ui_set_note(s, u->wipe ? _(LV_SYMBOL_WARNING "  Every camera, user, password and setting is erased: the recorder "
                             "starts as from the factory. Recordings on the disks stay.")
                           : _("Cameras, users, passwords and every setting carry over to the new firmware."),
                u->wipe ? UI_C(BAD) : UI_C(TEXT2));
    ui_set_note(u->body, _("The upgrade writes the kernel and the system (OpenIPC's sysupgrade); the boot loader is "
                         "never touched. An archive can also be sent from a computer: POST "
                         "/api/v1/system/firmware/upgrade."), UI_C(TEXT2));
}

static void tick(lv_timer_t *t)
{
    fwup_t *u = lv_timer_get_user_data(t);
    poll(u);
    char sig[sizeof u->b_sig];
    files_sig(u, sig, sizeof sig);
    if (u->fw.state == UI_FW_CANCELLED) {
        MG()->fw_dismiss();
        poll(u);
    }
    if (u->fw.state != u->b_state || u->on.running != u->b_running || u->on.checked != u->b_checked ||
        strcmp(sig, u->b_sig)) {
        if (u->fw.state != UI_FW_READY) u->asked = 0;
        build(u);
        return;
    }
    if (u->fill && u->prog) {
        lv_obj_set_width(u->fill, LV_PCT(bar(&u->fw)));
        char txt[200];
        progress_text(u, txt, sizeof txt);
        lv_label_set_text(u->prog, txt);
    }
}

void *ui_fwup_open(ui_set_t *s, lv_obj_t *pane)
{
    ui_set_hide_actions(s);
    if (!have()) {
        ui_set_note(pane, _("This build has no firmware upgrade."), UI_C(WARN));
        return NULL;
    }
    fwup_t *u = calloc(1, sizeof *u);
    if (!u) return NULL;
    u->s = s;
    u->pane = pane;
    if (MG()->managed && !MG()->managed())
        ui_set_note(pane, _(LV_SYMBOL_WARNING "  vigild does not manage this system (it is not OpenIPC firmware): "
                                            "there is no firmware to upgrade here."), UI_C(WARN));
    u->body = lv_obj_create(pane);
    ui_plain(u->body);
    lv_obj_set_size(u->body, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(u->body, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(u->body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(u->body, VG_SPACE_LG, 0);
    ui_ring_room(u->body);
    poll(u);
    build(u);
    u->timer = lv_timer_create(tick, TICK_MS, u);
    g_page_open = 1;
    return u;
}

void ui_fwup_close(void *st)
{
    fwup_t *u = st;
    g_page_open = 0;
    if (!u) return;
    lv_timer_delete(u->timer);
    /* The question is this page's: it goes with it. */
    if (u->asking) ui_popup_close();
    free(u);
}
