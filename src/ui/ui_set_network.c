/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_set_network.c — Network: Ethernet, Wi-Fi, LTE, Ports, DDNS, UPnP,
 * SMTP, Telegram, Alarm center, QoS, LLDP, P2P, RTMP (docs/management.md).
 *
 * Ethernet and Wi-Fi change the system through the model's management
 * calls (jobs); an Ethernet change is asked nothing about: it stays, or
 * (a switch) is undone unless the recorder's web is opened at the new
 * address in time. DDNS, UPnP, SMTP and the
 * alarm center are settings of vigil.yaml: the schema's forms, with the
 * service's last result and its action (update now, a test mail). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "icons.h"
#include "ui_i18n.h"
#include "ui_settings.h"
#include "ui_theme.h"

#define STATUS_MS 2000

static const ui_mgmt_t *MG(void) { return ui_model()->mgmt; }

static int managed(void) { return MG() && MG()->managed && MG()->managed(); }

static void not_managed_note(lv_obj_t *pane)
{
    if (!managed()) ui_set_note(pane, _(LV_SYMBOL_WARNING "  " "vigild does not manage this system (it is not "
                                      "OpenIPC firmware): the settings are shown, not changed."), UI_C(WARN));
}

static const char *or_dash(const char *s) { return s && *s ? s : "-"; }

/* ---- interface status --------------------------------------------------------------- */

typedef struct {
    lv_obj_t *link, *mac, *addr, *all, *gw, *dns;
} status_w_t;

static void status_build(lv_obj_t *pane, status_w_t *w)
{
    lv_obj_t *sec = ui_set_section(pane, _("Status"));
    w->link = ui_set_info(sec, _("Link"), "");
    w->mac = ui_set_info(sec, _("MAC address"), "");
    w->addr = ui_set_info(sec, _("Address"), "");
    w->all = ui_set_info(sec, _("Addresses in force"), "");
    w->gw = ui_set_info(sec, _("Gateway"), "");
    w->dns = ui_set_info(sec, "DNS", "");
}

static void status_fill(status_w_t *w, const ui_net_status_t *st)
{
    if (!st->present) lv_label_set_text(w->link, _("no such interface"));
    else if (!st->up) lv_label_set_text(w->link, _("down"));
    else if (!st->link) lv_label_set_text(w->link, _("no cable"));
    else if (st->speed) lv_label_set_text_fmt(w->link, _("up, %d Mb/s %s"), st->speed, ui_tm(st->duplex));
    else lv_label_set_text(w->link, _("up"));
    lv_obj_set_style_text_color(w->link, st->link ? UI_C(OK) : UI_C(WARN), 0);
    lv_label_set_text(w->mac, or_dash(st->mac));
    if (st->address[0]) lv_label_set_text_fmt(w->addr, "%s / %s", st->address, st->netmask);
    else lv_label_set_text(w->addr, "-");
    /* What ip lists, the aliases marked: the address alone does not say
     * what the interface answers on. */
    char all[8 * 40] = "";
    for (int i = 0; i < st->n_addrs && i < 8; ++i) {
        size_t l = strlen(all);
        snprintf(all + l, sizeof all - l, "%s%s%s", l ? "\n" : "", st->addrs[i].address,
                 st->addrs[i].is_auto ? _("   alias, auto (VNIC)") : st->addrs[i].alias ? _("   alias") : "");
    }
    lv_label_set_text(w->all, all[0] ? all : "-");
    lv_label_set_text(w->gw, or_dash(st->gateway));
    if (st->dns2[0]) lv_label_set_text_fmt(w->dns, "%s, %s", st->dns1, st->dns2);
    else lv_label_set_text(w->dns, or_dash(st->dns1));
}

/* ---- extra addresses (IP aliases) ----------------------------------------------------- */

/* The extra addresses of one interface: each a button that takes it off,
 * and an Add checked at once, saved with the sub-page. The list holds
 * every interface's: a save of one keeps the others'. VNIC's are shown as
 * auto, not removable: VNIC removes them (its switch is under Ethernet's
 * More). */
#define ALIASES_MAX 16

typedef struct {
    ui_set_t   *s;
    char        ifname[16];
    int         vnic;
    ui_alias_t  stored[ALIASES_MAX], cur[ALIASES_MAX];
    int         n_stored, n_cur;
    lv_obj_t   *vnic_sw, *row, *list, *addr, *prefix, *why;
} aliases_t;

static void aliases_rows(aliases_t *a);

/* The line under the Add row: why not, or what happens; hidden when none. */
static void why_set(aliases_t *a, const char *text, lv_color_t c)
{
    if (!a->why) return;
    lv_label_set_text(a->why, text);
    lv_obj_set_style_text_color(a->why, c, 0);
    if (text[0]) lv_obj_remove_flag(a->why, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(a->why, LV_OBJ_FLAG_HIDDEN);
}

static void alias_remove_cb(lv_event_t *ev)
{
    aliases_t *a = lv_event_get_user_data(ev);
    int i = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(ev));
    if (i < 0 || i >= a->n_cur) return;
    memmove(&a->cur[i], &a->cur[i + 1], (size_t)(a->n_cur - i - 1) * sizeof a->cur[0]);
    --a->n_cur;
    aliases_rows(a);
}

static void alias_add_cb(lv_event_t *ev)
{
    aliases_t *a = lv_event_get_user_data(ev);
    ui_alias_t n;
    memset(&n, 0, sizeof n);
    snprintf(n.ifname, sizeof n.ifname, "%s", a->ifname);
    snprintf(n.address, sizeof n.address, "%.15s/%d", lv_textarea_get_text(a->addr), ui_set_number_get(a->prefix));
    char err[160] = "";
    lv_obj_remove_state(a->addr, LV_STATE_USER_1);
    if (a->n_cur >= ALIASES_MAX) snprintf(err, sizeof err, _("%d addresses at most"), ALIASES_MAX);
    else if (!MG()->alias_check) snprintf(err, sizeof err, _("not in this build"));
    else MG()->alias_check(a->ifname, n.address, a->cur, a->n_cur, err, sizeof err);
    char t[220];
    if (err[0]) {
        lv_obj_add_state(a->addr, LV_STATE_USER_1);
        snprintf(t, sizeof t, _(LV_SYMBOL_WARNING "  Not added: %s"), ui_tm(err));
        why_set(a, t, UI_C(BAD));
        return;
    }
    a->cur[a->n_cur++] = n;
    lv_textarea_set_text(a->addr, "");
    snprintf(t, sizeof t, _("%s is added when you save."), n.address);
    why_set(a, t, UI_C(TEXT2));
    aliases_rows(a);
}

static int alias_stored(const aliases_t *a, const ui_alias_t *x)
{
    for (int i = 0; i < a->n_stored; ++i)
        if (!strcmp(a->stored[i].address, x->address) && !strcmp(a->stored[i].ifname, x->ifname)) return 1;
    return 0;
}

static void aliases_rows(aliases_t *a)
{
    int shown = 0;
    lv_obj_clean(a->list);
    for (int i = 0; i < a->n_cur; ++i) {
        const ui_alias_t *x = &a->cur[i];
        if (strcmp(x->ifname, a->ifname)) continue;
        ++shown;
        const char *state = !alias_stored(a, x) ? _("new") : x->applied ? "" : _("not in force yet");
        char t[96];
        snprintf(t, sizeof t, "%s%s%s%s%s", x->address, x->is_auto ? "  " : "", x->is_auto ? _("auto") : "",
                 state[0] ? "  " : "", state);
        if (x->is_auto) {
            ui_label(a->list, t, VG_FONT_MD_LV, UI_C(TEXT2));
            continue;
        }
        size_t l = strlen(t);
        snprintf(t + l, sizeof t - l, "  " LV_SYMBOL_CLOSE);
        lv_obj_t *rm = ui_set_button(a->s, a->list, NULL, t);
        lv_obj_set_user_data(rm, (void *)(intptr_t)i);
        lv_obj_add_event_cb(rm, alias_remove_cb, LV_EVENT_CLICKED, a);
    }
    if (shown) lv_obj_remove_flag(a->list, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(a->list, LV_OBJ_FLAG_HIDDEN);
}

static void aliases_load(aliases_t *a)
{
    a->n_stored = MG()->aliases_get ? MG()->aliases_get(&a->vnic, a->stored, ALIASES_MAX) : 0;
    memcpy(a->cur, a->stored, sizeof a->cur);
    a->n_cur = a->n_stored;
    if (a->vnic_sw) {
        if (a->vnic) lv_obj_add_state(a->vnic_sw, LV_STATE_CHECKED);
        else lv_obj_remove_state(a->vnic_sw, LV_STATE_CHECKED);
    }
    aliases_rows(a);
}

/* Their row in section `sec`. */
static void aliases_build(ui_set_t *s, lv_obj_t *sec, aliases_t *a, const char *ifname)
{
    memset(a, 0, sizeof *a);
    a->s = s;
    snprintf(a->ifname, sizeof a->ifname, "%s", ifname);
    if (!MG()->aliases_get) return;
    lv_obj_t *box = ui_set_row(sec, _("Extra addresses"), NULL), *right = lv_obj_get_parent(box);
    a->row = lv_obj_get_parent(right);
    a->list = box;
    box = lv_obj_create(right);
    ui_plain(box);
    ui_ring_room(box);
    lv_obj_set_size(box, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(box, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(box, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(box, VG_SPACE_SM, 0);
    a->addr = ui_set_text(s, box, "", 15, 176);
    ui_label(box, "/", VG_FONT_MD_LV, UI_C(TEXT));
    a->prefix = ui_set_number(s, box, 24, 1, 32);
    lv_obj_t *add = ui_set_button(s, box, LV_SYMBOL_PLUS, _("Add"));
    lv_obj_add_event_cb(add, alias_add_cb, LV_EVENT_CLICKED, a);
    a->why = ui_set_note(right, "", UI_C(TEXT2));   /* under the field, in the row */
    why_set(a, "", UI_C(TEXT2));
    aliases_load(a);
}

static int aliases_dirty(const aliases_t *a)
{
    if (!a->list) return 0;
    if (a->vnic_sw && lv_obj_has_state(a->vnic_sw, LV_STATE_CHECKED) != !!a->vnic) return 1;
    int ns = 0, nc = 0;
    for (int i = 0; i < a->n_stored; ++i) ns += !a->stored[i].is_auto;
    for (int i = 0; i < a->n_cur; ++i) {
        if (a->cur[i].is_auto) continue;
        ++nc;
        if (!alias_stored(a, &a->cur[i])) return 1;
    }
    return ns != nc;
}

/* 0 saved (or nothing to save), -1 refused (said so). */
static int aliases_save(aliases_t *a)
{
    if (!aliases_dirty(a)) return 0;
    int vnic = a->vnic_sw ? lv_obj_has_state(a->vnic_sw, LV_STATE_CHECKED) : a->vnic;
    char err[200] = "";
    int rc = MG()->aliases_set ? MG()->aliases_set(vnic, a->cur, a->n_cur, err, sizeof err) : UI_MGMT_EFAIL;
    if (rc < 0) {
        ui_toast(UI_TOAST_BAD, _("Extra addresses not saved: %s"),
                 rc == UI_MGMT_EUNMANAGED ? _("vigild does not manage this system") : ui_tm(err));
        return -1;
    }
    why_set(a, "", UI_C(TEXT2));
    aliases_load(a);
    return 0;
}

/* The list again (applied, VNIC's coming and going) unless it is being
 * edited. */
static void aliases_tick(aliases_t *a)
{
    if (!a->list || aliases_dirty(a) || !MG()->aliases_get) return;
    ui_alias_t now[ALIASES_MAX];
    int vnic = 0, n = MG()->aliases_get(&vnic, now, ALIASES_MAX), same = n == a->n_stored && !vnic == !a->vnic;
    for (int i = 0; i < n && same; ++i)
        same = !strcmp(now[i].address, a->stored[i].address) && !strcmp(now[i].ifname, a->stored[i].ifname) &&
               now[i].applied == a->stored[i].applied && now[i].is_auto == a->stored[i].is_auto;
    if (!same) aliases_load(a);             /* else the keyboard keeps its place */
}

/* ---- Ethernet: a change that waits to be reached ------------------------------------------ */

typedef struct eth eth_t;
static eth_t       *g_eth;          /* the Ethernet sub-page while it is open */
static lv_timer_t  *g_wait;         /* a change waits, whatever page is open */
static ui_net_cfg_t g_want;         /* ... these settings, of this port */
static char         g_want_if[16];
static void         eth_look(eth_t *e, int fill);
static void         eth_note(eth_t *e, const char *text);

static int cfg_same(const ui_net_cfg_t *a, const ui_net_cfg_t *b)
{
    if (a->dhcp != b->dhcp || a->mtu != b->mtu || a->speed != b->speed) return 0;
    if (a->dhcp) return 1;
    return !strcmp(a->address, b->address) && !strcmp(a->netmask, b->netmask) && !strcmp(a->gateway, b->gateway) &&
           !strcmp(a->dns1, b->dns1) && !strcmp(a->dns2, b->dns2);
}

/* Interface `name` as it is now, NULL when there is none (until the next call). */
static const ui_iface_t *iface_now(const char *name)
{
    static ui_iface_t it[UI_IFACES_MAX];
    int n = MG()->ifaces_get(it, UI_IFACES_MAX, NULL);
    for (int i = 0; i < n; ++i)
        if (!strcmp(it[i].name, name)) return &it[i];
    return NULL;
}

static void wait_tick(lv_timer_t *t)
{
    int secs = 0;
    const ui_iface_t *f = iface_now(g_want_if);
    if (MG()->net_pending(NULL, 0, &secs)) {
        char line[320];
        const char *at = !f ? "" : f->st.address[0] ? f->st.address : f->cfg.address;
        snprintf(line, sizeof line, _("Undone in %d s unless the recorder's web is opened at %s."), secs, at[0] ? at : "...");
        if (g_eth) eth_note(g_eth, line);
        return;
    }
    lv_timer_delete(t);
    g_wait = NULL;
    if (f && cfg_same(&f->cfg, &g_want)) ui_toast(UI_TOAST_OK, "%s", _("Network settings changed"));
    else ui_toast(UI_TOAST_WARN, "%s", _("Not reached at the new address: the previous settings are back"));
    if (g_eth) {
        eth_note(g_eth, "");
        eth_look(g_eth, 1);
    }
}

/* ---- Ethernet ------------------------------------------------------------------------ */

/* Every interface in one list: the wired ports, each with its VLANs under
 * it, and Wi-Fi's and LTE's, which open their own pages. The form under
 * the list is the selected one's, with only what applies to it; Add VLAN
 * opens it empty. What is seldom changed is behind More. */
#define MASK24 "255.255.255.0"

struct eth {
    ui_set_t     *s;
    ui_iface_t    it[UI_IFACES_MAX];
    int           n, vlans;                 /* vlans: this kernel has them */
    char          sel[16];                  /* the form's interface; adding: its port */
    int           adding, busy;             /* a VLAN being added; a change being applied */
    char          want[16];                 /* the row to go to, once asked about the changes */
    lv_obj_t     *row[UI_IFACES_MAX], *cell[UI_IFACES_MAX][4];
    lv_obj_t     *job, *table, *add, *remove, *no_vlan, *title;
    lv_obj_t     *id, *dhcp, *addr, *mask, *gw, *dns1, *dns2, *gw_note;
    lv_obj_t     *more, *more_box, *speed, *speed_note, *mtu, *mac, *undo;
    int           speeds[5], n_speeds;      /* [0] 0: Auto */
    lv_timer_t   *timer;
    aliases_t     al;
};

static int g_more;                          /* More is open: as it was left */

static void show_obj(lv_obj_t *o, int on)
{
    if (on) lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
}

/* The row ui_set_row gave the box of. */
static lv_obj_t *row_of(lv_obj_t *box) { return lv_obj_get_parent(lv_obj_get_parent(box)); }

/* The line over the page: what happens, hidden when nothing does. */
static void eth_note(eth_t *e, const char *text)
{
    lv_label_set_text(e->job, text);
    show_obj(e->job, text[0] != 0);
}

static const ui_iface_t *eth_sel(const eth_t *e)
{
    for (int i = 0; i < e->n; ++i)
        if (!strcmp(e->it[i].name, e->sel)) return &e->it[i];
    return NULL;
}

static int prefix_of(const char *mask)
{
    unsigned a, b, c, d;
    if (sscanf(mask, "%u.%u.%u.%u", &a, &b, &c, &d) != 4) return 24;
    return __builtin_popcount((a & 255) << 24 | (b & 255) << 16 | (c & 255) << 8 | (d & 255));
}

static void row_fill(eth_t *e, int i)
{
    const ui_iface_t *f = &e->it[i];
    char t[64];
    if (f->kind == UI_IF_VLAN) snprintf(t, sizeof t, "VLAN %d", f->vlan);
    else snprintf(t, sizeof t, "%s%s", f->name, f->kind == UI_IF_WIFI ? "  Wi-Fi" : f->kind == UI_IF_LTE ? "  LTE" : "");
    lv_label_set_text(e->cell[i][0], t);
    const char *ip = f->st.address[0] ? f->st.address : f->cfg.dhcp ? "" : f->cfg.address;
    if (ip[0]) snprintf(t, sizeof t, "%s/%d", ip, prefix_of(f->st.address[0] ? f->st.netmask : f->cfg.netmask));
    else snprintf(t, sizeof t, "-");
    lv_label_set_text(e->cell[i][1], t);
    lv_label_set_text(e->cell[i][2], f->cfg.dhcp ? "DHCP" : _("Static"));
    int ok = 0;
    const char *w = t;
    if (!f->st.present || !f->st.up) w = _("down");
    else if (!f->st.link) w = _("no cable");
    else if (f->cfg.dhcp && !f->st.address[0]) w = _("no lease");
    else {
        ok = 1;
        if (f->st.speed && f->kind == UI_IF_PORT) {
            snprintf(t, sizeof t, _("%d Mbit/s"), f->st.speed);
            if (!strcmp(f->st.duplex, "half")) {
                size_t l = strlen(t);
                snprintf(t + l, sizeof t - l, ", %s", ui_tm("half"));
            }
        } else w = _("up");
    }
    lv_label_set_text(e->cell[i][3], w);
    lv_obj_set_style_text_color(e->cell[i][3], ok ? UI_C(OK) : UI_C(TEXT2), 0);
}

static lv_obj_t *if_cell(lv_obj_t *row, const char *text, int pct, lv_color_t c)
{
    lv_obj_t *l = ui_label(row, text, VG_FONT_MD_LV, c);
    if (pct) lv_obj_set_width(l, LV_PCT(pct));
    else {
        lv_obj_set_width(l, 0);
        lv_obj_set_flex_grow(l, 1);
    }
    lv_obj_set_height(l, lv_font_get_line_height(VG_FONT_MD_LV));
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    return l;
}

static void eth_row_cb(lv_event_t *ev);

static lv_obj_t *if_row(eth_t *e, int header)
{
    lv_obj_t *r = header ? lv_obj_create(e->table) : lv_button_create(e->table);
    lv_obj_remove_style_all(r);
    lv_obj_set_size(r, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_ver(r, VG_SPACE_SM, 0);
    lv_obj_set_style_pad_hor(r, VG_SPACE_SM, 0);
    lv_obj_set_style_pad_column(r, VG_SPACE_MD, 0);
    lv_obj_set_style_border_color(r, UI_C(LINE), 0);
    lv_obj_set_style_border_side(r, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(r, 1, 0);
    lv_obj_set_layout(r, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(r, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    if (header) {
        ui_inert(r);
        return r;
    }
    lv_obj_set_style_radius(r, VG_RADIUS_SM, 0);
    lv_obj_set_style_bg_color(r, UI_C(HOVER), LV_STATE_HOVERED);
    lv_obj_set_style_bg_opa(r, LV_OPA_COVER, LV_STATE_HOVERED);
    lv_obj_set_style_bg_color(r, UI_C(CARD_HOVER), LV_STATE_CHECKED);
    lv_obj_set_style_bg_opa(r, LV_OPA_COVER, LV_STATE_CHECKED);
    lv_obj_add_style(r, &ui_st_focus, LV_STATE_FOCUSED);
    lv_obj_add_event_cb(r, eth_row_cb, LV_EVENT_CLICKED, e);
    lv_group_add_obj(ui_set_group(e->s), r);
    return r;
}

static void rows_build(eth_t *e)
{
    static const char *const head[] = { N_("Interface"), N_("Address"), N_("Mode"), N_("Link") };
    static const int pct[] = { 22, 30, 18, 0 };
    lv_obj_clean(e->table);
    lv_obj_t *h = if_row(e, 1);
    for (int k = 0; k < 4; ++k) if_cell(h, _(head[k]), pct[k], UI_C(TEXT2));
    for (int i = 0; i < e->n; ++i) {
        lv_obj_t *r = e->row[i] = if_row(e, 0);
        for (int k = 0; k < 4; ++k) e->cell[i][k] = if_cell(r, "", pct[k], k == 2 ? UI_C(TEXT2) : UI_C(TEXT));
        /* a VLAN stands in from its port */
        if (e->it[i].kind == UI_IF_VLAN) lv_obj_set_style_pad_left(e->cell[i][0], VG_SPACE_XL, 0);
        /* the keyboard's order: the list before the buttons under it */
        lv_group_t *g = ui_set_group(e->s);
        if (e->add) {
            lv_obj_t *f = lv_group_get_focused(g);
            uint32_t at = 0, ng = lv_group_get_obj_count(g);
            while (at < ng && lv_group_get_obj_by_index(g, at) != e->add) ++at;
            for (uint32_t k = ng - 1; at < ng && k > at; --k) {
                lv_obj_t *prev = lv_group_get_obj_by_index(g, k - 1);
                lv_group_swap_obj(prev, r);
            }
            if (f) lv_group_focus_obj(f);
        }
    }
}

static int kind_vlans(const eth_t *e)
{
    int n = 0;
    for (int i = 0; i < e->n; ++i) n += e->it[i].kind == UI_IF_VLAN;
    return n;
}

static void eth_fields_enable(eth_t *e)
{
    int dhcp = lv_obj_has_state(e->dhcp, LV_STATE_CHECKED);
    lv_obj_t *w[] = { e->addr, e->mask, e->gw, e->dns1, e->dns2 };
    for (size_t i = 0; i < sizeof w / sizeof w[0]; ++i) lv_obj_set_state(w[i], LV_STATE_DISABLED, dhcp);
}

static void eth_dhcp_cb(lv_event_t *ev) { eth_fields_enable(lv_event_get_user_data(ev)); }

static void ta_set(lv_obj_t *ta, const char *v)
{
    if (strcmp(lv_textarea_get_text(ta), v)) lv_textarea_set_text(ta, v);
}

/* With DHCP the fields show what the lease gave, greyed; it stays in
 * them, to be changed, when DHCP is switched off. */
static void addr_fill(eth_t *e, const ui_iface_t *f)
{
    int d = f->cfg.dhcp;
    ta_set(e->addr, d ? f->st.address : f->cfg.address);
    ta_set(e->mask, !d && f->cfg.netmask[0] ? f->cfg.netmask : d && f->st.netmask[0] ? f->st.netmask : MASK24);
    ta_set(e->gw, d ? f->st.gateway : f->cfg.gateway);
    ta_set(e->dns1, d ? f->st.dns1 : f->cfg.dns1);
    ta_set(e->dns2, d ? f->st.dns2 : f->cfg.dns2);
}

static void unmark(eth_t *e)
{
    lv_obj_t *w[] = { e->id, e->addr, e->mask, e->gw, e->dns1, e->dns2, e->mtu, e->speed };
    for (size_t i = 0; i < sizeof w / sizeof w[0]; ++i) lv_obj_remove_state(w[i], LV_STATE_USER_1);
}

/* The form as the selected interface (or the new VLAN) has it. */
static void form_fill(eth_t *e)
{
    ui_iface_t none;
    const ui_iface_t *f = eth_sel(e);
    char t[360];                            /* in Cyrillic, two bytes a letter */
    if (e->adding || !f) {
        memset(&none, 0, sizeof none);
        none.kind = UI_IF_VLAN;
        f = &none;
    }
    int port = f->kind == UI_IF_PORT, first = port && f->vnic;
    if (e->adding) snprintf(t, sizeof t, _("New VLAN on %s"), e->sel);
    else if (port) snprintf(t, sizeof t, "%s", f->name);
    else snprintf(t, sizeof t, "%s, VLAN %d", f->on, f->vlan);
    lv_label_set_text(e->title, t);
    for (int i = 0; i < e->n; ++i)
        lv_obj_set_state(e->row[i], LV_STATE_CHECKED, !e->adding && !strcmp(e->it[i].name, e->sel));
    unmark(e);
    show_obj(row_of(lv_obj_get_parent(e->id)), e->adding);
    lv_obj_set_style_border_width(row_of(lv_obj_get_parent(e->dhcp)), e->adding ? 1 : 0, 0);
    if (e->adding) lv_textarea_set_text(e->id, "");
    lv_obj_set_state(e->dhcp, LV_STATE_CHECKED, f->cfg.dhcp);
    addr_fill(e, f);
    eth_fields_enable(e);
    /* resolv.conf is one for all: a VLAN gives it nothing */
    show_obj(lv_obj_get_parent(e->dns1), port);
    show_obj(lv_obj_get_parent(e->dns2), port);
    show_obj(e->gw_note, !first);
    snprintf(t, sizeof t, "%d", f->cfg.mtu);
    ta_set(e->mtu, t);
    show_obj(row_of(lv_obj_get_parent(e->speed)), port);
    if (port) {
        int max = 0;
        e->n_speeds = 1;
        for (int i = 0; i < f->n_speeds; ++i) e->speeds[e->n_speeds++] = f->speeds[i];
        int at = 0;
        for (int i = 1; i < e->n_speeds; ++i) {
            if (e->speeds[i] > max) max = e->speeds[i];
            if (e->speeds[i] == f->cfg.speed) at = i;
        }
        if (f->cfg.speed && !at) e->speeds[at = e->n_speeds++] = f->cfg.speed;
        snprintf(t, sizeof t, "%s", _("Auto"));
        for (int i = 1; i < e->n_speeds; ++i) {
            size_t l = strlen(t);
            t[l++] = '\n';
            snprintf(t + l, sizeof t - l, _("%d Mbit/s"), e->speeds[i]);
        }
        lv_dropdown_set_options(e->speed, t);
        lv_dropdown_set_selected(e->speed, (uint32_t)at);
        lv_obj_set_state(e->speed, LV_STATE_DISABLED, !max);
        if (max) snprintf(t, sizeof t, _("Auto: the fastest both ends have. This port: up to %d Mbit/s."), max);
        else snprintf(t, sizeof t, "%s", _("This port's driver does not let it be set."));
        lv_label_set_text(e->speed_note, t);
    }
    show_obj(row_of(lv_obj_get_parent(e->undo)), port);
    show_obj(row_of(lv_obj_get_parent(e->mac)), !e->adding);
    lv_label_set_text(e->mac, or_dash(f->st.mac));
    if (e->al.row) show_obj(e->al.row, !e->adding);
    if (e->al.vnic_sw) show_obj(row_of(lv_obj_get_parent(e->al.vnic_sw)), first);
    snprintf(e->al.ifname, sizeof e->al.ifname, "%s", f->name);
    if (e->al.row) {
        why_set(&e->al, "", UI_C(TEXT2));
        lv_textarea_set_text(e->al.addr, "");
        aliases_load(&e->al);
    }
    lv_obj_set_state(e->remove, LV_STATE_DISABLED, e->adding || port || !managed());
}

/* What the form says. */
static void eth_values(eth_t *e, ui_net_cfg_t *c)
{
    const ui_iface_t *f = e->adding ? NULL : eth_sel(e);
    memset(c, 0, sizeof *c);
    if (f) *c = f->cfg;                     /* what the form does not show stays */
    c->dhcp = lv_obj_has_state(e->dhcp, LV_STATE_CHECKED);
    snprintf(c->address, sizeof c->address, "%s", lv_textarea_get_text(e->addr));
    snprintf(c->netmask, sizeof c->netmask, "%s", lv_textarea_get_text(e->mask));
    snprintf(c->gateway, sizeof c->gateway, "%s", lv_textarea_get_text(e->gw));
    c->mtu = ui_set_number_get(e->mtu);
    if (!f || f->kind != UI_IF_PORT) return;
    snprintf(c->dns1, sizeof c->dns1, "%s", lv_textarea_get_text(e->dns1));
    snprintf(c->dns2, sizeof c->dns2, "%s", lv_textarea_get_text(e->dns2));
    uint32_t k = lv_dropdown_get_selected(e->speed);
    if (k < (uint32_t)e->n_speeds) c->speed = e->speeds[k];
}

static int eth_if_dirty(eth_t *e)
{
    if (e->adding) return lv_textarea_get_text(e->id)[0] || lv_textarea_get_text(e->addr)[0];
    const ui_iface_t *f = eth_sel(e);
    ui_net_cfg_t c, was;
    if (!f) return 0;
    eth_values(e, &c);
    was = f->cfg;
    if (!was.netmask[0]) snprintf(was.netmask, sizeof was.netmask, MASK24);     /* as the form fills it in */
    return !cfg_same(&c, &was);
}

static int eth_dirty(void *st)
{
    eth_t *e = st;
    return !e->busy && (eth_if_dirty(e) || (!e->adding && aliases_dirty(&e->al)));
}

/* The interfaces again: the list, and the form when nothing in it was
 * changed (or `fill`). */
static void eth_look(eth_t *e, int fill)
{
    ui_iface_t *now = malloc(sizeof e->it);
    if (!now) return;
    int dirty = eth_dirty(e), n = MG()->ifaces_get(now, UI_IFACES_MAX, &e->vlans), same = n == e->n && e->row[0];
    for (int i = 0; i < n && same; ++i) same = !strcmp(now[i].name, e->it[i].name);
    /* What is being changed is compared with what it was. */
    if (!fill && (dirty || e->busy))
        for (int i = 0; i < n; ++i)
            for (int k = 0; k < e->n; ++k)
                if (!strcmp(now[i].name, e->it[k].name) && !strcmp(now[i].name, e->sel)) now[i].cfg = e->it[k].cfg;
    memcpy(e->it, now, (size_t)n * sizeof *now);
    free(now);
    e->n = n;
    if (!same) rows_build(e);
    for (int i = 0; i < n; ++i) row_fill(e, i);
    const ui_iface_t *f = eth_sel(e);
    if (!f) {                               /* gone (or the first look) */
        snprintf(e->sel, sizeof e->sel, "%.15s", n ? e->it[0].name : "");
        e->adding = 0;
        fill = 1;
        f = eth_sel(e);
    }
    if (fill || !same) {
        if (fill || !dirty) form_fill(e);
    } else if (!dirty && !e->busy && !e->adding) {
        if (f->cfg.dhcp) addr_fill(e, f);
        lv_label_set_text(e->mac, or_dash(f->st.mac));
        aliases_tick(&e->al);
    }
    if (!same)
        for (int i = 0; i < n; ++i)
            lv_obj_set_state(e->row[i], LV_STATE_CHECKED, !e->adding && !strcmp(e->it[i].name, e->sel));
    show_obj(e->no_vlan, !e->vlans);
    lv_obj_set_state(e->add, LV_STATE_DISABLED, !e->vlans || kind_vlans(e) >= UI_VLANS_MAX || !managed());
}

static void eth_tick(lv_timer_t *t) { eth_look(lv_timer_get_user_data(t), 0); }

/* The form shows `e->want` ("+": a new VLAN on the selected port). */
static void eth_goto(void *user)
{
    (void)user;
    eth_t *e = g_eth;
    if (!e) return;
    if (e->want[0] == '+') {
        const ui_iface_t *f = eth_sel(e);
        if (f && f->kind == UI_IF_VLAN) snprintf(e->sel, sizeof e->sel, "%s", f->on);
        e->adding = 1;
    } else {
        e->adding = 0;
        snprintf(e->sel, sizeof e->sel, "%s", e->want);
    }
    form_fill(e);
    if (e->adding) lv_group_focus_obj(e->id);
}

static void eth_want(eth_t *e, const char *name)
{
    if (e->busy || (!e->adding && !strcmp(name, e->sel))) return;
    snprintf(e->want, sizeof e->want, "%s", name);
    if (eth_dirty(e)) ui_confirm(TR(S_DISCARD_Q), TR(S_DISCARD), eth_goto, NULL);
    else eth_goto(NULL);
}

static void eth_row_cb(lv_event_t *ev)
{
    eth_t *e = lv_event_get_user_data(ev);
    lv_obj_t *r = lv_event_get_current_target(ev);
    for (int i = 0; i < e->n; ++i) {
        if (e->row[i] != r) continue;
        if (e->it[i].kind == UI_IF_WIFI) ui_set_goto(e->s, 1);
        else if (e->it[i].kind == UI_IF_LTE) ui_set_goto(e->s, 2);
        else eth_want(e, e->it[i].name);
        return;
    }
}

static void eth_add_cb(lv_event_t *ev)
{
    eth_t *e = lv_event_get_user_data(ev);
    if (!e->adding) eth_want(e, "+");
}

static void eth_done(void *user, int ok, const char *msg)
{
    (void)user;
    eth_t *e = g_eth;
    int was = e && e->busy;
    if (e) e->busy = 0;
    if (!ok) {
        ui_toast(UI_TOAST_BAD, _("Not applied: %s"), ui_tm(msg));
        if (e) {
            eth_note(e, "");
            if (was) eth_look(e, !e->adding);       /* a new VLAN's form stays, to be corrected */
        }
        return;
    }
    if (was) {
        e->adding = 0;
        snprintf(e->sel, sizeof e->sel, "%s", e->want);
    }
    int secs = 0;
    if (g_wait) lv_timer_delete(g_wait);
    g_wait = NULL;
    if (MG()->net_pending(g_want_if, sizeof g_want_if, &secs)) {
        if (was) eth_look(e, 1);
        g_wait = lv_timer_create(wait_tick, 500, NULL);
        wait_tick(g_wait);
        return;
    }
    ui_toast(UI_TOAST_OK, "%s", _("Network settings changed"));
    if (e) {
        eth_note(e, "");
        if (was) eth_look(e, 1);
    }
}

/* Job `rc` runs; after it the form shows `next`. Followed without a
 * label: how it ended is said even if this sub-page has been left. */
static void eth_follow(eth_t *e, int rc, const char *next)
{
    snprintf(e->want, sizeof e->want, "%s", next);
    e->busy = 1;                            /* nothing left to save while it runs */
    eth_note(e, _(LV_SYMBOL_REFRESH "  Applying..."));
    ui_set_follow_job(e->s, rc, NULL, eth_done, NULL);
}

static void eth_remove_yes(void *user)
{
    (void)user;
    const ui_iface_t *f = g_eth ? eth_sel(g_eth) : NULL;
    if (!f || f->kind != UI_IF_VLAN || g_eth->busy) return;
    char err[200] = "";
    int rc = MG()->iface_remove(f->name, err, sizeof err);
    if (rc <= 0) ui_toast(UI_TOAST_BAD, _("Not applied: %s"), ui_tm(err));
    else eth_follow(g_eth, rc, f->on);
}

static void eth_remove_cb(lv_event_t *ev)
{
    const ui_iface_t *f = eth_sel(lv_event_get_user_data(ev));
    if (!f || f->kind != UI_IF_VLAN) return;
    char q[64];
    snprintf(q, sizeof q, _("Remove VLAN %d?"), f->vlan);
    ui_confirm(q, TR(S_REMOVE), eth_remove_yes, NULL);
}

static void more_show(eth_t *e)
{
    show_obj(e->more_box, g_more);
    lv_label_set_text_fmt(lv_obj_get_child(e->more, -1), "%s  %s", g_more ? LV_SYMBOL_DOWN : LV_SYMBOL_RIGHT, _("More"));
}

static void more_cb(lv_event_t *ev)
{
    eth_t *e = lv_event_get_user_data(ev);
    g_more = !g_more;
    more_show(e);
    if (g_more) {
        lv_obj_update_layout(e->more_box);
        lv_obj_scroll_to_view_recursive(e->more_box, LV_ANIM_OFF);
    }
}

/* A field under its own name, several beside each other in one row. */
static lv_obj_t *addr_cell(eth_t *e, lv_obj_t *box, const char *name)
{
    lv_obj_t *c = lv_obj_create(box);
    ui_plain(c);
    ui_ring_room(c);
    lv_obj_set_size(c, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_layout(c, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(c, VG_SPACE_XS, 0);
    ui_label(c, name, VG_FONT_SM_LV, UI_C(TEXT2));
    return ui_set_text(e->s, c, "", 15, 176);
}

static void *eth_open(ui_set_t *s, lv_obj_t *pane)
{
    if (!MG() || !MG()->ifaces_get) return NULL;
    eth_t *e = calloc(1, sizeof *e);
    if (!e) return NULL;
    char t[360];
    e->s = s;
    not_managed_note(pane);
    e->job = ui_set_note(pane, "", UI_C(WARN));
    eth_note(e, "");
    lv_obj_t *sec = ui_set_section(pane, NULL);
    e->table = lv_obj_create(sec);
    ui_plain(e->table);
    ui_ring_room(e->table);
    lv_obj_set_size(e->table, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(e->table, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(e->table, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(e->table, 0, 0);
    /* the list first in the keyboard's order: built before the buttons */
    e->n = MG()->ifaces_get(e->it, UI_IFACES_MAX, &e->vlans);
    rows_build(e);
    lv_obj_t *box = ui_set_hbox(sec);
    lv_obj_set_style_pad_top(box, VG_SPACE_SM, 0);
    e->add = ui_set_button(s, box, LV_SYMBOL_PLUS, _("Add VLAN"));
    lv_obj_add_event_cb(e->add, eth_add_cb, LV_EVENT_CLICKED, e);
    e->remove = ui_set_button(s, box, LV_SYMBOL_TRASH, _("Remove"));
    lv_obj_add_event_cb(e->remove, eth_remove_cb, LV_EVENT_CLICKED, e);
    e->no_vlan = ui_label(box, _("This firmware's kernel has no VLANs."), VG_FONT_SM_LV, UI_C(TEXT2));

    e->title = ui_label(pane, "", VG_FONT_LG_LV, UI_C(TEXT));
    sec = ui_set_section(pane, NULL);
    e->id = ui_set_text(s, ui_set_row(sec, _("VLAN number"), _("1 to 4094: the tag the switch sends on this port.")), "", 4, 100);
    lv_textarea_set_accepted_chars(e->id, "0123456789");
    e->dhcp = ui_set_switch(s, ui_set_row(sec, "DHCP", NULL), 0);
    lv_obj_add_event_cb(e->dhcp, eth_dhcp_cb, LV_EVENT_VALUE_CHANGED, e);
    box = ui_set_row(sec, _("Address"), _("Usually no gateway here: eth0's is used first."));
    e->gw_note = lv_obj_get_child(lv_obj_get_parent(box), -1);
    e->addr = addr_cell(e, box, _("IP address"));
    e->mask = addr_cell(e, box, _("Netmask"));
    e->gw = addr_cell(e, box, _("Gateway"));
    e->dns1 = addr_cell(e, box, "DNS 1");
    e->dns2 = addr_cell(e, box, "DNS 2");
    aliases_build(s, sec, &e->al, "");
    e->more = ui_set_button(s, sec, NULL, _("More"));
    lv_obj_set_style_margin_top(e->more, VG_SPACE_SM, 0);
    lv_obj_add_event_cb(e->more, more_cb, LV_EVENT_CLICKED, e);
    e->more_box = lv_obj_create(sec);
    ui_plain(e->more_box);
    ui_ring_room(e->more_box);
    lv_obj_set_size(e->more_box, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(e->more_box, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(e->more_box, LV_FLEX_FLOW_COLUMN);
    box = ui_set_row(e->more_box, _("Link speed"), " ");
    e->speed_note = lv_obj_get_child(lv_obj_get_parent(box), -1);
    e->speed = ui_set_dropdown(s, box, _("Auto"), 0, 160);
    e->mtu = ui_set_number(s, ui_set_row(e->more_box, _("MTU"), _("0: the interface's default.")), 0, 0, 9000);
    e->mac = ui_set_info(e->more_box, _("MAC address"), "");
    if (e->al.row)
        e->al.vnic_sw = ui_set_switch(s, ui_set_row(e->more_box, _("VNIC"),
                                                    _("A camera added at a private address that none of the "
                                                    "recorder's addresses reaches (XM's 192.168.1.10) gives the recorder one in its /24 on this interface: the first free one from "
                                                    ".250 down, shown as auto. It goes when no camera is left in "
                                                    "that subnet.")), 0);
    snprintf(t, sizeof t, _("On: the old settings come back after %d s unless the recorder's web is opened at the new address."), 120);
    e->undo = ui_set_switch(s, ui_set_row(e->more_box, _("Undo if not reached"), t), 0);
    more_show(e);
    g_eth = e;
    eth_look(e, 1);
    e->timer = lv_timer_create(eth_tick, STATUS_MS, e);
    /* A change asked for elsewhere (the web) waits: say so here too. */
    int secs = 0;
    if (!g_wait && MG()->net_pending(g_want_if, sizeof g_want_if, &secs)) {
        const ui_iface_t *f = iface_now(g_want_if);
        if (f) g_want = f->cfg;
        g_wait = lv_timer_create(wait_tick, 500, NULL);
        wait_tick(g_wait);
    }
    return e;
}

static lv_obj_t *eth_field(eth_t *e, const char *f)
{
    if (!strcmp(f, "vlan")) return e->id;
    if (!strcmp(f, "address")) return e->addr;
    if (!strcmp(f, "netmask")) return e->mask;
    if (!strcmp(f, "gateway")) return e->gw;
    if (!strcmp(f, "dns1")) return e->dns1;
    if (!strcmp(f, "dns2")) return e->dns2;
    if (!strcmp(f, "mtu")) return e->mtu;
    if (!strcmp(f, "speed")) return e->speed;
    return NULL;
}

static int eth_save(void *st)
{
    eth_t *e = st;
    if (e->busy) return 0;
    const ui_iface_t *f = eth_sel(e);
    int al = !e->adding && aliases_dirty(&e->al);
    if (al && aliases_save(&e->al) < 0) return -1;
    if (al && !eth_if_dirty(e)) {
        ui_toast(UI_TOAST_OK, _("Extra addresses saved"));
        return 0;
    }
    ui_net_cfg_t c;
    eth_values(e, &c);
    if (c.dhcp) c.address[0] = c.netmask[0] = c.gateway[0] = c.dns1[0] = c.dns2[0] = 0;
    char field[32] = "", err[200] = "", name[32];
    int rc = 0, undo = 0;
    unmark(e);
    snprintf(name, sizeof name, "%s", e->sel);
    if (e->adding) {
        int id = atoi(lv_textarea_get_text(e->id));
        snprintf(name, sizeof name, "%s.%d", e->sel, id);
        snprintf(field, sizeof field, "vlan");
        if (id < 1 || id > 4094) rc = UI_MGMT_EINVAL, snprintf(err, sizeof err, "%s", _("1 to 4094"));
        for (int i = 0; i < e->n && !rc; ++i)
            if (!strcmp(e->it[i].name, name)) rc = UI_MGMT_EINVAL, snprintf(err, sizeof err, "%s", _("Listed already"));
    } else if (f && f->kind == UI_IF_PORT) undo = lv_obj_has_state(e->undo, LV_STATE_CHECKED);
    if (!rc) {
        field[0] = 0;
        rc = MG()->iface_apply(name, &c, undo, field, sizeof field, err, sizeof err);
    }
    if (rc == UI_MGMT_EUNMANAGED) {
        ui_toast(UI_TOAST_BAD, _("Not changed: vigild does not manage this system"));
        return -1;
    }
    if (rc <= 0) {
        lv_obj_t *bad = eth_field(e, field);
        if (bad) {
            lv_obj_add_state(bad, LV_STATE_USER_1);
            if (!g_more && (bad == e->mtu || bad == e->speed)) {
                g_more = 1;
                more_show(e);
            }
        }
        ui_toast(UI_TOAST_BAD, _("Not applied: %s%s%s"), bad == e->id ? "" : field, field[0] && bad != e->id ? ": " : "", ui_tm(err));
        return -1;
    }
    g_want = c;
    eth_follow(e, rc, name);
    return 0;
}

static void eth_cancel(void *st)
{
    eth_t *e = st;
    if (e->busy) return;
    e->adding = 0;
    eth_look(e, 1);
}

static void eth_close(void *st)
{
    eth_t *e = st;
    lv_timer_delete(e->timer);
    if (g_eth == e) g_eth = NULL;
    free(e);
}

/* ---- Wi-Fi ------------------------------------------------------------------------- */

typedef struct {
    ui_set_t  *s;
    ui_wifi_t  w;
    status_w_t st;
    lv_obj_t  *ssid, *pass, *list, *job, *scan_note;
    lv_timer_t *scan_timer;         /* while a scan runs */
    char       profile[48];         /* wlandev to set: the adapter's when none is */
    aliases_t  al;
} wifi_t;

static void net_pick_cb(lv_event_t *ev)
{
    wifi_t *w = lv_event_get_user_data(ev);
    lv_obj_t *b = lv_event_get_target(ev);
    lv_textarea_set_text(w->ssid, lv_label_get_text(lv_obj_get_child(b, -1)));
}

static void scan_show(wifi_t *w, const ui_wifi_net_t *nets, int n, const char *err)
{
    lv_obj_clean(w->list);
    if (n < 0) {
        ui_set_note(w->list, ui_tm(err), UI_C(BAD));
        return;
    }
    if (!n) ui_set_note(w->list, _("No networks found."), UI_C(TEXT2));
    for (int i = 0; i < n; ++i) {
        char t[96];
        snprintf(t, sizeof t, "%s %d dBm", nets[i].secured ? LV_SYMBOL_EYE_CLOSE : LV_SYMBOL_WIFI, nets[i].signal);
        lv_obj_t *b = ui_set_button(w->s, w->list, NULL, t);
        ui_label(b, nets[i].ssid, VG_FONT_MD_LV, UI_C(TEXT));
        lv_obj_add_event_cb(b, net_pick_cb, LV_EVENT_CLICKED, w);
    }
}

static void scan_tick(lv_timer_t *t)
{
    wifi_t *w = lv_timer_get_user_data(t);
    ui_wifi_net_t nets[16];
    char err[160] = "";
    int n = MG()->wifi_scan(nets, 16, err, sizeof err);
    if (n == UI_MGMT_EBUSY) return;
    lv_timer_delete(t);
    w->scan_timer = NULL;
    scan_show(w, nets, n, err);
}

static void scan_cb(lv_event_t *ev)
{
    wifi_t *w = lv_event_get_user_data(ev);
    char err[160] = "";
    if (MG()->wifi_scan_start(err, sizeof err) < 0) {
        scan_show(w, NULL, -1, err);
        return;
    }
    lv_obj_clean(w->list);
    ui_set_note(w->list, _(LV_SYMBOL_REFRESH "  Scanning..."), UI_C(TEXT2));
    if (!w->scan_timer) w->scan_timer = lv_timer_create(scan_tick, 250, w);
}

static void wifi_close(void *st)
{
    wifi_t *w = st;
    if (w->scan_timer) lv_timer_delete(w->scan_timer);
    free(w);
}

/* A USB adapter or modem: what it is, its driver and the firmware profile
 * that loads it. */
static void radio_rows(lv_obj_t *sec, const ui_radio_t *r)
{
    char t[96];
    snprintf(t, sizeof t, "%s (USB %s)", r->name[0] ? r->name : _("unnamed"), r->id);
    ui_set_info(sec, _("Device"), t);
    if (r->driver[0]) snprintf(t, sizeof t, "%s%s", r->driver, r->bound ? _(", loaded") : _(", not loaded yet"));
    else snprintf(t, sizeof t, _("none in this firmware"));
    ui_set_info(sec, _("Driver"), t);
    ui_set_info(sec, _("Firmware profile"), r->profile[0] ? r->profile : _("none for it"));
}

static void *wifi_open(ui_set_t *s, lv_obj_t *pane)
{
    if (!MG() || !MG()->wifi_get) return NULL;
    wifi_t *w = calloc(1, sizeof *w);
    if (!w) return NULL;
    w->s = s;
    ui_net_status_t st;
    MG()->wifi_get(&w->w, &st);
    if (!w->w.ifname[0] && !w->w.n_adapters) {
        ui_set_hide_actions(s);
        lv_obj_t *sec = ui_set_section(pane, NULL);
        ui_label(sec, _("No Wi-Fi adapter"), VG_FONT_LG_LV, UI_C(TEXT));
        ui_set_note(sec, _("No wireless interface and no USB Wi-Fi adapter this firmware has a driver for. "
                         "Plug one in: it shows up here."), UI_C(TEXT2));
        return w;
    }
    not_managed_note(pane);
    const ui_radio_t *ad = w->w.n_adapters ? &w->w.adapters[0] : NULL;
    if (ad) {
        lv_obj_t *sec = ui_set_section(pane, _("Adapter"));
        radio_rows(sec, ad);
        snprintf(w->profile, sizeof w->profile, "%s", w->w.profile[0] ? w->w.profile : ad->profile);
        ui_set_info(sec, "wlandev", w->w.profile[0] ? w->w.profile : _("not set"));
        if (!ad->driver[0] || !ad->profile[0]) {
            ui_set_hide_actions(s);
            ui_set_note(pane, _(LV_SYMBOL_WARNING "  This firmware has no driver profile for this adapter "
                              "(/etc/wireless/usb), so it cannot be used."), UI_C(WARN));
            return w;
        }
        if (!w->w.ifname[0])
            ui_set_note(pane, _("No wireless interface yet: Save sets wlandev to the profile above, loads the "
                              "driver the firmware's way and joins the network; the firmware starts it by itself "
                              "at every boot from then on."), UI_C(TEXT2));
    }
    if (w->w.ifname[0]) {
        status_build(pane, &w->st);
        status_fill(&w->st, &st);
    }
    lv_obj_t *sec = ui_set_section(pane, _("Network to join"));
    lv_obj_t *box = ui_set_row(sec, _("SSID"), NULL);
    w->ssid = ui_set_text(s, box, w->w.ssid, 32, 320);
    lv_obj_t *scan = ui_set_button(s, box, LV_SYMBOL_REFRESH, _("Scan"));
    lv_obj_add_event_cb(scan, scan_cb, LV_EVENT_CLICKED, w);
    if (!w->w.can_scan) {
        lv_obj_add_state(scan, LV_STATE_DISABLED);
        ui_set_note(box, w->w.ifname[0] ? _("Scanning needs iw, which this firmware does not have.")
                                        : _("Scanning works once the adapter's interface is up."), UI_C(TEXT2));
    }
    w->list = lv_obj_create(sec);
    ui_plain(w->list);
    lv_obj_set_size(w->list, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(w->list, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(w->list, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_gap(w->list, VG_SPACE_SM, 0);
    w->pass = ui_set_password(s, ui_set_row(sec, _("Password"), w->w.password_set
                                                                  ? _("Set. Type a new one to change it; empty: an "
                                                                    "open network.")
                                                                  : _("Empty: an open network.")),
                              64, 320);
    if (w->w.ifname[0]) aliases_build(s, ui_set_section(pane, NULL), &w->al, w->w.ifname);
    w->job = ui_set_note(pane, "", UI_C(TEXT2));
    return w;
}

static int wifi_join_dirty(wifi_t *w)
{
    return strcmp(lv_textarea_get_text(w->ssid), w->w.ssid) || lv_textarea_get_text(w->pass)[0];
}

static int wifi_dirty(void *st)
{
    wifi_t *w = st;
    if (!w->ssid) return 0;
    return wifi_join_dirty(w) || aliases_dirty(&w->al);
}

static void wifi_done(void *user, int ok, const char *msg)
{
    (void)user;
    ui_toast(ok ? UI_TOAST_OK : UI_TOAST_BAD, "%s", ui_tm(msg));
}

static int wifi_save(void *st)
{
    wifi_t *w = st;
    if (!w->ssid) return 0;
    int al = aliases_dirty(&w->al);
    if (al && aliases_save(&w->al) < 0) return -1;
    if (al && !wifi_join_dirty(w)) {
        ui_toast(UI_TOAST_OK, _("Extra addresses saved"));
        return 0;
    }
    char err[200] = "";
    int rc = MG()->wifi_set(lv_textarea_get_text(w->ssid), lv_textarea_get_text(w->pass), w->profile, err,
                            sizeof err);
    if (rc <= 0) {
        ui_toast(UI_TOAST_BAD, _("Not saved: %s"), rc == UI_MGMT_EUNMANAGED ? _("vigild does not manage this system")
                                                                         : ui_tm(err));
        return -1;
    }
    snprintf(w->w.ssid, sizeof w->w.ssid, "%s", lv_textarea_get_text(w->ssid));
    lv_textarea_set_text(w->pass, "");
    ui_set_follow_job(w->s, rc, w->job, wifi_done, w);
    return 0;
}

static void wifi_cancel(void *st)
{
    wifi_t *w = st;
    if (!w->ssid) return;
    lv_textarea_set_text(w->ssid, w->w.ssid);
    lv_textarea_set_text(w->pass, "");
    if (w->al.list) {
        why_set(&w->al, "", UI_C(TEXT2));
        aliases_load(&w->al);
    }
}

/* ---- LTE --------------------------------------------------------------------------- */

static void lte_profile_cb(lv_event_t *ev)
{
    const char *profile = lv_event_get_user_data(ev);
    char msg[200] = "";
    int rc = MG()->lte_profile ? MG()->lte_profile(profile, msg, sizeof msg) : UI_MGMT_EFAIL;
    if (rc == UI_MGMT_EUNMANAGED) ui_toast(UI_TOAST_BAD, _("Not changed: vigild does not manage this system"));
    else ui_toast(rc < 0 ? UI_TOAST_BAD : UI_TOAST_OK, "%s", msg[0] ? ui_tm(msg) : _("failed"));
}

static ui_lte_t g_lte;              /* the page's: profile buttons point into it */

static void *lte_open(ui_set_t *s, lv_obj_t *pane)
{
    ui_set_hide_actions(s);
    if (!MG() || !MG()->lte_get) return NULL;
    ui_net_status_t st;
    MG()->lte_get(&g_lte, &st);
    ui_lte_t *l = &g_lte;
    if (!l->ifname[0] && !l->n_modems) {
        lv_obj_t *sec = ui_set_section(pane, NULL);
        ui_label(sec, _("No modem found"), VG_FONT_LG_LV, UI_C(TEXT));
        ui_set_note(sec, _("No LTE modem's network interface (RNDIS, ECM, NCM or QMI) and no USB modem this "
                         "firmware has a driver or a profile for. Plug one in: it shows up here."), UI_C(TEXT2));
        if (l->profile[0]) ui_set_info(sec, "wlandev", l->profile);
        return NULL;
    }
    for (int i = 0; i < l->n_modems; ++i) {
        const ui_radio_t *r = &l->modems[i];
        lv_obj_t *sec = ui_set_section(pane, i ? NULL : _("Modem"));
        radio_rows(sec, r);
        if (!r->profile[0]) {
            ui_set_note(sec, _("No profile of /etc/wireless/modem names this modem: the firmware loads its "
                             "driver only if the device's class matches (RNDIS, ECM, NCM)."), UI_C(TEXT2));
        } else if (!strcmp(r->profile, l->profile)) {
            ui_set_note(sec, _("wlandev names this profile: the firmware starts the modem at boot."), UI_C(OK));
        } else {
            lv_obj_t *b = ui_set_button(s, sec, LV_SYMBOL_OK, _("Use this profile"));
            lv_obj_set_style_margin_bottom(b, VG_SPACE_SM, 0);     /* off the note under it */
            lv_obj_add_event_cb(b, lte_profile_cb, LV_EVENT_CLICKED, (void *)r->profile);
            ui_set_note(sec, _("Sets wlandev; the modem starts at the next boot. Wi-Fi and the modem share "
                             "wlandev: a Wi-Fi profile set there is replaced."), UI_C(TEXT2));
        }
    }
    if (l->ifname[0]) {
        lv_obj_t *sec = ui_set_section(pane, _("Interface"));
        ui_set_info(sec, _("Interface"), l->ifname);
        ui_set_info(sec, _("Driver"), or_dash(l->driver));
        ui_set_info(sec, "wlandev", or_dash(l->profile));
        status_w_t w;
        status_build(pane, &w);
        status_fill(&w, &st);
    }
    return NULL;
}

/* ---- Ports ------------------------------------------------------------------------- */

/* The ports of vigild's servers: the web server (web.listen), the API
 * (api.listen), ONVIF (onvif_server.port), RTSP (rtsp_server.port) and
 * NETIP (netip_server.port), which move at once when saved (main.c
 * restarts the API, the web server, RTSP and NETIP, onvif.c's thread
 * follows its setting; a port that cannot be had is refused by the store,
 * or put back, and said here).
 * No two on one port. */

#define PORTS_N   5
#define SERVERS_N 5                     /* all of them run */
enum { P_WEB, P_API, P_ONVIF, P_RTSP, P_NETIP };
static const char *const k_port_sec[PORTS_N] = { "web", "api", "onvif_server", "rtsp_server", "netip_server" };
static const char *const k_port_key[PORTS_N] = { "listen", "listen", "port", "port", "port" };
static const char *const k_port_name[PORTS_N] = { N_("Web server"), N_("HTTP API"), "ONVIF", "RTSP", "NETIP" };
static const int         k_port_server[SERVERS_N] = { UI_SERVER_WEB, UI_SERVER_API, UI_SERVER_ONVIF,
                                                      UI_SERVER_RTSP, UI_SERVER_NETIP };

typedef struct {
    ui_set_t   *s;
    char        stored[PORTS_N][64];    /* the setting as stored: "0.0.0.0:80", "554" */
    int         port[PORTS_N];          /* its port; 0: off (an empty listen) */
    lv_obj_t   *num[PORTS_N], *state[SERVERS_N];
    lv_timer_t *timer;
} ports_t;

static int listen_port(const char *v)
{
    const char *colon = strrchr(v, ':');
    return *v ? atoi(colon ? colon + 1 : v) : 0;
}

static int sec_field(int sec, const char *key)
{
    const ui_section_t *u = &ui_model()->sections[sec];
    for (int f = 0; f < u->n_fields; ++f)
        if (!strcmp(u->fields[f].key, key)) return f;
    return -1;
}

/* A server on its port says nothing: the field has the port. */
static void ports_state(ports_t *p)
{
    for (int i = 0; i < SERVERS_N; ++i) {
        if (!p->state[i]) continue;
        ui_listen_t l;
        if (MG() && MG()->listening) MG()->listening(k_port_server[i], &l);
        if (!MG() || !MG()->listening || (l.on && !l.why[0])) {
            lv_obj_add_flag(p->state[i], LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        if (l.on) lv_label_set_text_fmt(p->state[i], _(LV_SYMBOL_WARNING "  Listening on %s; %s"), l.listen, ui_tm(l.why));
        else lv_label_set_text_fmt(p->state[i], _(LV_SYMBOL_WARNING "  Not listening: %s"), l.why[0] ? ui_tm(l.why) : _("not started"));
        lv_obj_remove_flag(p->state[i], LV_OBJ_FLAG_HIDDEN);
    }
}

static void ports_tick(lv_timer_t *t) { ports_state(lv_timer_get_user_data(t)); }

static void ports_load(ports_t *p)
{
    for (int i = 0; i < PORTS_N; ++i) {
        int sec = ui_set_section_index(k_port_sec[i]), f = sec < 0 ? -1 : sec_field(sec, k_port_key[i]);
        p->stored[i][0] = 0;
        if (f >= 0) ui_model()->get_value(sec, -1, f, p->stored[i], sizeof p->stored[i]);
        p->port[i] = listen_port(p->stored[i]);
        if (!p->num[i]) continue;
        lv_obj_remove_state(p->num[i], LV_STATE_USER_1);
        char t[8];
        snprintf(t, sizeof t, "%d", p->port[i]);
        lv_textarea_set_text(p->num[i], t);
    }
    ports_state(p);
}

static void ports_enable(lv_obj_t *num, int on)
{
    lv_obj_t *box = lv_obj_get_parent(num);
    for (uint32_t i = 0; i < lv_obj_get_child_count(box); ++i) {
        if (on) lv_obj_remove_state(lv_obj_get_child(box, (int32_t)i), LV_STATE_DISABLED);
        else lv_obj_add_state(lv_obj_get_child(box, (int32_t)i), LV_STATE_DISABLED);
    }
}

static void *ports_open(ui_set_t *s, lv_obj_t *pane)
{
    ports_t *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->s = s;
    ports_load(p);
    static const char *const helps[PORTS_N] = {
        N_("The zero channel: this screen in a browser (web.listen). 80 is HTTP's own port."),
        N_("The HTTP API (api.listen): apps, scripts, the API's event WebSocket."),
        N_("ONVIF for video management software and other recorders (onvif_server). 8899 is XM's ONVIF "
        "port; 80, ONVIF's usual one, is the web server's here."),
        N_("The cameras' streams to players, VMS and other recorders (rtsp_server). 554 is RTSP's own; "
        "RTP over UDP goes from a pair of ports from 6970 up."),
        N_("XM's NETIP for CMS, VMS and XMEye (netip_server); 34567 is XM's. It also answers XM's search "
        "on UDP 34569."),
    };
    lv_obj_t *sec = ui_set_section(pane, _("Servers"));
    int users = ui_allowed(UI_PERM_USERS);
    for (int i = 0; i < SERVERS_N; ++i) {
        lv_obj_t *box = ui_set_row(sec, _(k_port_name[i]), _(helps[i]));
        p->num[i] = ui_set_number(s, box, p->port[i], 1, 65535);
        p->state[i] = ui_set_note(box, "", UI_C(WARN));
        if (i == P_ONVIF || i == P_NETIP) continue;     /* the network permission's, as the rest of this screen */
        if (!p->port[i] || !users) ports_enable(p->num[i], 0);
        if (!p->port[i])
            ui_label(box, i == P_WEB ? _("Off: web.listen is empty (System -> Zero channel).")
                                      : _("Off: api.listen is empty (System -> HTTP API)."),
                     VG_FONT_SM_LV, UI_C(TEXT2));
    }
    if (!users)
        ui_set_note(pane, _("Changing the web server's, the API's and RTSP's ports needs the users permission, as "
                          "their sections (api, web, rtsp_server: who gets in) do."),
                    UI_C(TEXT2));
    ui_set_note(pane, _("Saved, a server moves to its new port at once; its open connections close (a browser "
                      "showing the zero channel reconnects at the new address; ONVIF clients find the new port "
                      "by WS-Discovery, XM's clients by their search). A port that cannot be had is refused, "
                      "and said why."), UI_C(TEXT2));
    ports_load(p);
    p->timer = lv_timer_create(ports_tick, 1000, p);
    return p;
}

static int ports_dirty(void *st)
{
    ports_t *p = st;
    for (int i = 0; i < PORTS_N; ++i)
        if (p->port[i] && ui_set_number_get(p->num[i]) != p->port[i]) return 1;
    return 0;
}

/* `stored` with its port replaced: "0.0.0.0:80" -> "0.0.0.0:8081", "554" -> "8554". */
static void with_port(const char *stored, int port, char *out, size_t cap)
{
    const char *colon = strrchr(stored, ':');
    if (colon) snprintf(out, cap, "%.*s:%d", (int)(colon - stored), stored, port);
    else snprintf(out, cap, "%d", port);
}

static int ports_save_one(ports_t *p, int i, int port)
{
    int sec = ui_set_section_index(k_port_sec[i]);
    if (sec < 0) return -1;
    const ui_section_t *u = &ui_model()->sections[sec];
    char buf[16][192];
    const char *v[16];
    if (u->n_fields > 16) return -1;
    for (int f = 0; f < u->n_fields; ++f) {
        ui_model()->get_value(sec, -1, f, buf[f], sizeof buf[f]);
        if (!strcmp(u->fields[f].key, k_port_key[i])) with_port(p->stored[i], port, buf[f], sizeof buf[f]);
        v[f] = buf[f];
    }
    unsigned gen = ui_model()->config_generation ? ui_model()->config_generation() : 0;
    ui_errors_t errs;
    memset(&errs, 0, sizeof errs);
    ui_save_rc_t rc = ui_model()->save(sec, 1, v, NULL, gen, &errs);
    if (rc == UI_SAVE_OK || rc == UI_SAVE_UNSYNCED) return 0;
    lv_obj_add_state(p->num[i], LV_STATE_USER_1);
    ui_toast(UI_TOAST_BAD, _("%s port not saved: %s"), _(k_port_name[i]), errs.n ? ui_tm(errs.e[0].msg) : _("the settings changed meanwhile"));
    return -1;
}

static int ports_save(void *st)
{
    ports_t *p = st;
    int want[PORTS_N];
    for (int i = 0; i < PORTS_N; ++i) {
        lv_obj_remove_state(p->num[i], LV_STATE_USER_1);
        want[i] = p->port[i] ? ui_set_number_get(p->num[i]) : 0;
    }
    for (int i = 0; i < PORTS_N; ++i)
        for (int k = 0; k < i; ++k)
            if (want[i] && want[i] == want[k]) {
                /* the one that was changed onto the other's port */
                lv_obj_add_state(p->num[want[i] != p->port[i] ? i : k], LV_STATE_USER_1);
                ui_toast(UI_TOAST_BAD, _("%s and %s cannot both be on port %d"), _(k_port_name[k]), _(k_port_name[i]), want[i]);
                return -1;
            }
    /* One section at a time, each checked against the others as stored:
     * first those whose new port no other holds now, so that moving one
     * onto a port another leaves works. Swapping two takes a free port in
     * between. */
    int left = 0;
    for (int i = 0; i < PORTS_N; ++i) left += want[i] != p->port[i];
    for (int pass = 0; left && pass < PORTS_N; ++pass)
        for (int i = 0; i < PORTS_N; ++i) {
            if (want[i] == p->port[i]) continue;
            int held = 0;
            for (int k = 0; k < PORTS_N; ++k) held |= k != i && p->port[k] == want[i];
            if (held && pass < PORTS_N - 1) continue;
            /* Refused: what was typed stays, marked, with the toast;
             * the ones saved before it are saved. */
            if (ports_save_one(p, i, want[i]) < 0) return -1;
            p->port[i] = want[i];
            --left;
        }
    ports_load(p);
    ui_toast(UI_TOAST_OK, _("Ports saved"));
    return 0;
}

static void ports_cancel(void *st) { ports_load(st); }

static void ports_close(void *st)
{
    ports_t *p = st;
    lv_timer_delete(p->timer);
    free(p);
}

/* ---- services: a form of vigil.yaml and the service's state --------------------------- */

typedef struct {
    ui_set_t  *s;
    ui_form_t *form;
    lv_obj_t  *state, *job;
    int        which;               /* 0 ddns, 1 smtp, 2 alarm, 3 upnp, 4 telegram */
} svc_t;

/* Where the alarms' pictures and clips go (Telegram, webhooks): changed
 * or tried only with the system permission too, as the API asks. */
static int alarm_dest_allowed(void)
{
    if (ui_allowed(UI_PERM_SYSTEM)) return 1;
    ui_toast(UI_TOAST_WARN, _("Where alarms send their pictures needs the system permission too"));
    return 0;
}

static void svc_state(svc_t *v)
{
    if (!v->state || !MG() || !MG()->services) return;
    ui_svc_t d, m, a, t = { 0 }, *x = v->which == 0 ? &d : v->which == 1 ? &m : v->which == 4 ? &t : &a;
    MG()->services(&d, &m, &a);
    if (v->which == 4 && MG()->telegram_state) MG()->telegram_state(&t);
    char when[48];
    ui_set_time_text(x->last, when, sizeof when);
    if (!x->last) lv_label_set_text(v->state, _("Last: never"));
    else lv_label_set_text_fmt(v->state, _("Last: %s, %s%s%s"), when, x->ok ? _("ok") : _("failed"), x->result[0] ? ": " : "",
                               ui_tm(x->result));
    lv_obj_set_style_text_color(v->state, !x->last ? UI_C(TEXT2) : x->ok ? UI_C(OK) : UI_C(BAD), 0);
}

static void svc_done(void *user, int ok, const char *msg)
{
    svc_t *v = user;
    (void)ok;
    (void)msg;
    svc_state(v);
}

static void svc_action_cb(lv_event_t *ev)
{
    svc_t *v = lv_event_get_user_data(ev);
    if (v->which == 4 && !alarm_dest_allowed()) return;
    if (ui_form_embed_dirty(v->form)) {
        ui_toast(UI_TOAST_WARN, _("Save the settings first: the action uses the saved ones"));
        return;
    }
    int id = v->which == 0 ? MG()->ddns_update()
             : v->which == 4 ? (MG()->telegram_test ? MG()->telegram_test() : -1)
                             : MG()->smtp_test();
    if (id <= 0) {
        ui_toast(UI_TOAST_BAD, _("Cannot start it now"));
        return;
    }
    ui_set_follow_job(v->s, id, v->job, svc_done, v);
}

static svc_t *svc_open(ui_set_t *s, lv_obj_t *pane, int which, const char *key, const char *note,
                       const char *action)
{
    svc_t *v = calloc(1, sizeof *v);
    if (!v) return NULL;
    v->s = s;
    v->which = which;
    if (note) ui_set_note(pane, note, UI_C(WARN));
    if ((which <= 1 || which == 4) && MG() && MG()->curl && !MG()->curl())
        ui_set_note(pane, _(LV_SYMBOL_WARNING "  This firmware has no curl: nothing can be sent."), UI_C(WARN));
    /* The service's state and action first, where they are seen. */
    lv_obj_t *action_btn = NULL;
    if (which <= 2 || which == 4) {
        lv_obj_t *row = ui_set_hbox(pane);
        if (action && MG()) action_btn = ui_btn(row, LV_SYMBOL_UPLOAD, action);
        v->state = ui_label(row, "", VG_FONT_SM_LV, UI_C(TEXT2));
        v->job = ui_set_note(pane, "", UI_C(TEXT2));
        svc_state(v);
    }
    v->form = ui_set_form(s, pane, key);
    /* In the keyboard's order after the form: Tab goes through the
     * settings first. */
    if (action_btn) {
        lv_obj_add_event_cb(action_btn, svc_action_cb, LV_EVENT_CLICKED, v);
        lv_group_add_obj(ui_set_group(s), action_btn);
    }
    return v;
}

static void *ddns_open(ui_set_t *s, lv_obj_t *pane)
{
    return svc_open(s, pane, 0, "ddns", NULL, _("Update now"));
}

static void *smtp_open(ui_set_t *s, lv_obj_t *pane)
{
    return svc_open(s, pane, 1, "smtp", NULL, _("Send test mail"));
}

static void *telegram_open(ui_set_t *s, lv_obj_t *pane)
{
    return svc_open(s, pane, 4, "telegram", NULL, _("Send test message"));
}

static void *alarm_open(ui_set_t *s, lv_obj_t *pane)
{
    return svc_open(s, pane, 2, "alarm", NULL, NULL);
}

static void *upnp_open(ui_set_t *s, lv_obj_t *pane)
{
    return svc_open(s, pane, 3, "upnp",
                    _(LV_SYMBOL_WARNING "  Not active yet: vigild has no UPnP client, so no port is forwarded. "
                                      "The settings are kept for when it has one."), NULL);
}

static int svc_dirty(void *st) { return st && ui_form_embed_dirty(((svc_t *)st)->form); }
static int svc_save(void *st)
{
    if (!st) return 0;
    if (((svc_t *)st)->which == 4 && !alarm_dest_allowed()) return -1;
    return ui_form_embed_save(((svc_t *)st)->form);
}
static void svc_cancel(void *st)
{
    if (st) ui_form_embed_reset(((svc_t *)st)->form);
}
static void svc_close(void *st)
{
    if (!st) return;
    ui_form_embed_free(((svc_t *)st)->form);
    free(st);
}

/* ---- QoS --------------------------------------------------------------------------- */

/* vigil.yaml's `qos`: the type, and a DSCP per traffic class. "standard"
 * is the fields' defaults (the schema's), shown greyed; "custom", the
 * fields themselves. Saved like a form: through the store, applied at
 * once (main.c marks the open sockets again). */

#define QOS_N 4
static const char *const k_qos_keys[QOS_N] = { "video", "management", "camera", "alarm" };
static const char *const k_qos_types[] = { "off", "standard", "custom" };

typedef struct {
    int       sec;                  /* the section's index in the model */
    int       type;                 /* stored: index in k_qos_types */
    int       val[QOS_N], def[QOS_N];   /* stored custom values; the defaults */
    lv_obj_t *type_dd, *classes, *classes_title, *off_note;
    lv_obj_t *num[QOS_N], *name[QOS_N];
} qos_t;

/* The common names of DSCP values (RFC 2474, 2597, 3246, 5865, 8622). */
static const char *dscp_name(int v)
{
    static const char *const af[] = { N_("AF11"), N_("AF12"), N_("AF13"), N_("AF21"), N_("AF22"), N_("AF23"),
                                      N_("AF31"), N_("AF32"), N_("AF33"), N_("AF41"), N_("AF42"), N_("AF43") };
    static const char *const cs[] = { N_("CS0 (best effort)"), N_("CS1"), N_("CS2"), N_("CS3"), N_("CS4"), N_("CS5"), N_("CS6"), N_("CS7") };
    if (v % 8 == 0 && v >= 0 && v <= 56) return _(cs[v / 8]);
    if (v >= 10 && v <= 38 && v % 2 == 0 && (v % 8) != 0 && (v % 8) <= 6) return _(af[(v / 8 - 1) * 3 + (v % 8) / 2 - 1]);
    if (v == 46) return _("EF");
    if (v == 44) return _("VOICE-ADMIT");
    if (v == 1) return _("LE (lower effort)");
    return "";
}

static int qos_field(const qos_t *q, const char *key)
{
    const ui_section_t *u = &ui_model()->sections[q->sec];
    for (int f = 0; f < u->n_fields; ++f)
        if (!strcmp(u->fields[f].key, key)) return f;
    return -1;
}

static void qos_name_cb(lv_event_t *ev)
{
    lv_obj_t *name = lv_event_get_user_data(ev);
    lv_obj_t *ta = lv_event_get_target(ev);
    lv_label_set_text(name, dscp_name(ui_set_number_get(ta)));
}

static void qos_set_num(qos_t *q, int k, int v)
{
    char t[8];
    snprintf(t, sizeof t, "%d", v);
    lv_textarea_set_text(q->num[k], t);
    lv_label_set_text(q->name[k], dscp_name(v));
}

/* The rows as the type chosen shows them. */
static void show_if(lv_obj_t *o, int shown)
{
    if (shown) lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
}

static void qos_show(qos_t *q, int type)
{
    show_if(q->classes, type != 0);
    show_if(q->classes_title, type != 0);
    show_if(q->off_note, type == 0);
    for (int k = 0; k < QOS_N; ++k) {
        qos_set_num(q, k, type == 1 ? q->def[k] : q->val[k]);
        lv_obj_t *box = lv_obj_get_parent(q->num[k]);
        for (uint32_t i = 0; i < lv_obj_get_child_count(box); ++i) {
            lv_obj_t *c = lv_obj_get_child(box, (int32_t)i);
            if (type == 2) lv_obj_remove_state(c, LV_STATE_DISABLED);
            else lv_obj_add_state(c, LV_STATE_DISABLED);
        }
    }
}

static void qos_type_cb(lv_event_t *ev)
{
    qos_t *q = lv_event_get_user_data(ev);
    qos_show(q, (int)lv_dropdown_get_selected(q->type_dd));
}

static void qos_load(qos_t *q)
{
    const ui_section_t *u = &ui_model()->sections[q->sec];
    char v[32];
    int f = qos_field(q, "type");
    q->type = 0;
    if (f >= 0) {
        ui_model()->get_value(q->sec, -1, f, v, sizeof v);
        for (int i = 0; i < 3; ++i)
            if (!strcmp(v, k_qos_types[i])) q->type = i;
    }
    for (int k = 0; k < QOS_N; ++k) {
        f = qos_field(q, k_qos_keys[k]);
        q->val[k] = q->def[k] = 0;
        if (f < 0) continue;
        ui_model()->get_value(q->sec, -1, f, v, sizeof v);
        q->val[k] = atoi(v);
        q->def[k] = u->fields[f].def ? atoi(u->fields[f].def) : 0;
    }
    lv_dropdown_set_selected(q->type_dd, (uint32_t)q->type);
    qos_show(q, q->type);
}

static void *qos_open(ui_set_t *s, lv_obj_t *pane)
{
    int sec = ui_set_section_index("qos");
    if (sec < 0) return NULL;
    qos_t *q = calloc(1, sizeof *q);
    if (!q) return NULL;
    q->sec = sec;
    static const char *const labels[QOS_N] = { N_("Video"), N_("Management"), N_("Cameras"), N_("Alarms and events") };
    static const char *const helps[QOS_N] = {
        N_("The zero channel's picture (the web server's WebSocket), the NETIP server's live streams."),
        N_("The HTTP API, the web pages and logins, the ONVIF service and WS-Discovery, the NETIP server's "
        "requests and search answers, DDNS, camera searches."),
        N_("vigild's connections to cameras: RTSP and NETIP control, and the ACKs of the video they send."),
        N_("The API's event WebSocket, the alarm center's POSTs and the mails."),
    };
    lv_obj_t *sec_o = ui_set_section(pane, _("QoS (DSCP marking)"));
    q->type_dd = ui_set_dropdown(s, ui_set_row(sec_o, _("QoS type"),
                                               _("Marks the packets vigild sends with a DSCP class, for switches "
                                               "and routers that queue by it.")),
                                 _("Off\nStandard (RFC 4594)\nCustom"), 0, 320);
    lv_obj_add_event_cb(q->type_dd, qos_type_cb, LV_EVENT_VALUE_CHANGED, q);
    q->off_note = ui_set_note(pane, _("Nothing is marked: every packet goes with DSCP 0 (best effort)."), UI_C(TEXT2));
    q->classes = ui_set_section(pane, _("DSCP per traffic class"));
    q->classes_title = lv_obj_get_child(pane, lv_obj_get_index(q->classes) - 1);
    for (int k = 0; k < QOS_N; ++k) {
        q->num[k] = ui_set_number(s, ui_set_row(q->classes, _(labels[k]), _(helps[k])), 0, 0, 63);
        q->name[k] = ui_label(lv_obj_get_parent(q->num[k]), "", VG_FONT_MD_LV, UI_C(TEXT));
        lv_obj_add_event_cb(q->num[k], qos_name_cb, LV_EVENT_VALUE_CHANGED, q->name[k]);
    }
    ui_set_note(pane, _("Applied at once to new connections, to the cameras' sessions and to open WebSockets; an "
                      "open web page or API connection keeps its old mark until it reconnects. Only vigild's own "
                      "packets are marked, not other programs' (sshd, ntpd)."), UI_C(TEXT2));
    qos_load(q);
    return q;
}

static int qos_dirty(void *st)
{
    qos_t *q = st;
    if (!q) return 0;
    int type = (int)lv_dropdown_get_selected(q->type_dd);
    if (type != q->type) return 1;
    if (type != 2) return 0;
    for (int k = 0; k < QOS_N; ++k)
        if (ui_set_number_get(q->num[k]) != q->val[k]) return 1;
    return 0;
}

static int qos_save(void *st)
{
    qos_t *q = st;
    if (!q) return 0;
    const ui_section_t *u = &ui_model()->sections[q->sec];
    int type = (int)lv_dropdown_get_selected(q->type_dd);
    char buf[8][32];
    const char *v[8];
    if (u->n_fields > 8) return -1;
    for (int f = 0; f < u->n_fields; ++f) {
        ui_model()->get_value(q->sec, -1, f, buf[f], sizeof buf[f]);
        if (!strcmp(u->fields[f].key, "type")) snprintf(buf[f], sizeof buf[f], "%s", k_qos_types[type]);
        /* Only "custom" takes the numbers: the others keep the stored ones
         * for when it is chosen again. */
        for (int k = 0; k < QOS_N && type == 2; ++k)
            if (!strcmp(u->fields[f].key, k_qos_keys[k]))
                snprintf(buf[f], sizeof buf[f], "%d", ui_set_number_get(q->num[k]));
        v[f] = buf[f];
    }
    unsigned gen = ui_model()->config_generation ? ui_model()->config_generation() : 0;
    ui_errors_t errs;
    memset(&errs, 0, sizeof errs);
    ui_save_rc_t rc = ui_model()->save(q->sec, 1, v, NULL, gen, &errs);
    if (rc != UI_SAVE_OK && rc != UI_SAVE_UNSYNCED) {
        ui_toast(UI_TOAST_BAD, _("Not saved: %s"), errs.n ? ui_tm(errs.e[0].msg) : _("the settings changed meanwhile"));
        return -1;
    }
    ui_toast(UI_TOAST_OK, "QoS: %s", type == 0 ? _("off") : _("applied"));
    qos_load(q);
    return 0;
}

static void qos_cancel(void *st)
{
    if (st) qos_load(st);
}

/* ---- LLDP ------------------------------------------------------------------------------ */

/* vigil.yaml's `lldp` as a form; under it where this recorder is
 * announced and the neighbours heard (mgmt_lldp.h), refreshed while the
 * page is open. */
typedef struct {
    ui_form_t *form;
    lv_obj_t  *ifs, *table;
    lv_timer_t *timer;
    uint32_t   sig;                 /* what the table shows, hashed: rebuilt only when it changes */
} lldp_page_t;

static uint32_t fnv(uint32_t h, const void *p, size_t n)
{
    const unsigned char *b = p;
    while (n--) h = (h ^ *b++) * 16777619u;
    return h;
}

static lv_obj_t *lldp_row(lv_obj_t *table)
{
    lv_obj_t *r = lv_obj_create(table);
    lv_obj_remove_style_all(r);
    lv_obj_set_size(r, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_ver(r, VG_SPACE_SM, 0);
    lv_obj_set_style_pad_hor(r, VG_SPACE_SM, 0);
    lv_obj_set_style_pad_column(r, VG_SPACE_MD, 0);
    lv_obj_set_style_border_color(r, UI_C(LINE), 0);
    lv_obj_set_style_border_side(r, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(r, 1, 0);
    lv_obj_set_layout(r, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(r, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    ui_inert(r);
    return r;
}

static void lldp_cell(lv_obj_t *row, const char *text, int pct, lv_color_t c)
{
    lv_obj_t *l = ui_label(row, text, VG_FONT_MD_LV, c);
    if (pct) {
        lv_obj_set_width(l, LV_PCT(pct));
    } else {
        lv_obj_set_width(l, 0);
        lv_obj_set_flex_grow(l, 1);
    }
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    lv_obj_set_height(l, lv_font_get_line_height(VG_FONT_MD_LV));
}

static void lldp_refresh(lldp_page_t *p)
{
    ui_lldp_t *d = calloc(1, sizeof *d);
    if (!d) return;
    if (MG() && MG()->lldp) MG()->lldp(d);
    char t[400] = "";
    size_t k = 0;
    if (!d->enabled) {
        snprintf(t, sizeof t, _("Off: nothing is announced."));
    } else if (!d->n_ifs) {
        snprintf(t, sizeof t, _("No interface to announce on: none is up, or none of those listed is there."));
    } else {
        for (int i = 0; i < d->n_ifs && k + 1 < sizeof t; ++i) {
            int w = snprintf(t + k, sizeof t - k, "%s%s: %s", i ? "\n" : "", d->ifs[i].name,
                             d->ifs[i].sending ? _("announced") : d->ifs[i].error[0] ? ui_tm(d->ifs[i].error) : _("starting"));
            if (w < 0) break;
            k += (size_t)w;
        }
    }
    lv_label_set_text(p->ifs, t);
    /* On or off too: the empty table says which. */
    uint32_t sig = fnv(2166136261u, &d->n_nb, sizeof d->n_nb);
    sig = fnv(sig, &d->enabled, sizeof d->enabled);
    sig = fnv(sig, d->nb, sizeof d->nb[0] * (size_t)d->n_nb);
    if (sig != p->sig || !lv_obj_get_child_count(p->table)) {
        p->sig = sig;
        lv_obj_clean(p->table);
        if (!d->n_nb) {
            ui_set_empty(p->table, d->enabled ? _("No neighbour heard yet.") : _("LLDP is off."));
        } else {
            static const char *const head[] = { N_("Interface"), N_("Neighbour"), N_("Port"), N_("Address"), N_("Is") };
            static const int pct[] = { 12, 26, 24, 16, 0 };
            lv_obj_t *h = lldp_row(p->table);
            for (int c = 0; c < 5; ++c) lldp_cell(h, _(head[c]), pct[c], UI_C(TEXT2));
            for (int i = 0; i < d->n_nb; ++i) {
                char port[96], caps[96];
                if (d->nb[i].vlan) snprintf(port, sizeof port, _("%s, VLAN %d"), d->nb[i].port, d->nb[i].vlan);
                else snprintf(port, sizeof port, "%s", d->nb[i].port);
                snprintf(caps, sizeof caps, "%s", d->nb[i].caps);
                lv_obj_t *r = lldp_row(p->table);
                lldp_cell(r, d->nb[i].iface, pct[0], UI_C(TEXT));
                lldp_cell(r, d->nb[i].name, pct[1], UI_C(TEXT));
                lldp_cell(r, port, pct[2], UI_C(TEXT));
                lldp_cell(r, d->nb[i].addr[0] ? d->nb[i].addr : "-", pct[3], UI_C(TEXT));
                lldp_cell(r, caps, pct[4], UI_C(TEXT2));
            }
        }
    }
    free(d);
}

static void lldp_tick(lv_timer_t *t) { lldp_refresh(lv_timer_get_user_data(t)); }

static void *lldp_open(ui_set_t *s, lv_obj_t *pane)
{
    lldp_page_t *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->form = ui_set_form(s, pane, "lldp");
    lv_obj_t *sec = ui_set_section(pane, _("This recorder"));
    p->ifs = ui_label(sec, "", VG_FONT_MD_LV, UI_C(TEXT2));
    p->table = ui_set_section(pane, _("Neighbours"));
    lv_obj_set_style_pad_row(p->table, 0, 0);
    lldp_refresh(p);
    p->timer = lv_timer_create(lldp_tick, 2000, p);
    return p;
}

static int lldp_dirty(void *st) { return st && ui_form_embed_dirty(((lldp_page_t *)st)->form); }
static int lldp_save(void *st)
{
    if (!st) return 0;
    int rc = ui_form_embed_save(((lldp_page_t *)st)->form);
    lldp_refresh(st);
    return rc;
}
static void lldp_cancel(void *st)
{
    if (st) ui_form_embed_reset(((lldp_page_t *)st)->form);
}
static void lldp_close(void *st)
{
    lldp_page_t *p = st;
    if (!p) return;
    lv_timer_delete(p->timer);
    ui_form_embed_free(p->form);
    free(p);
}

/* ---- Webhooks ------------------------------------------------------------------------- */

/* vigil.yaml's hooks[]: a row each, its URL and last request, Edit (the
 * section's form, a page over this one), Test (a request with state
 * test, as a job), Remove (asked first). Built again when the settings
 * or a hook's last outcome change. */
#define HOOK_ROWS 8

typedef struct {
    ui_set_t   *s;
    int         sec;
    lv_obj_t   *table, *job;
    lv_timer_t *timer;
    uint32_t    sig;
    char        names[HOOK_ROWS][24];
    int         remove;             /* the row asked about */
} hooks_page_t;

static int hook_field(int sec, const char *key)
{
    const ui_section_t *s = &ui_model()->sections[sec];
    for (int i = 0; i < s->n_fields; ++i)
        if (!strcmp(s->fields[i].key, key)) return i;
    return -1;
}

static void hook_value(int sec, int item, const char *key, char *buf, size_t cap)
{
    int f = hook_field(sec, key);
    buf[0] = 0;
    if (f >= 0) ui_model()->get_value(sec, item, f, buf, cap);
}

static void hooks_build(hooks_page_t *p);

static void hook_job_done(void *user, int ok, const char *msg)
{
    hooks_page_t *p = user;
    ui_toast(ok ? UI_TOAST_OK : UI_TOAST_BAD, "%s", msg && *msg ? ui_tm(msg) : ok ? _("Sent") : _("Failed"));
    p->sig = 0;
    hooks_build(p);
}

static void hook_edit_cb(lv_event_t *e)
{
    if (!alarm_dest_allowed()) return;
    hooks_page_t *p = lv_event_get_user_data(e);
    ui_form_open(p->sec, (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e)));
}

static void hook_add_cb(lv_event_t *e)
{
    if (!alarm_dest_allowed()) return;
    hooks_page_t *p = lv_event_get_user_data(e);
    ui_form_open(p->sec, ui_model()->item_count(p->sec));
}

static void hook_test_cb(lv_event_t *e)
{
    if (!alarm_dest_allowed()) return;
    hooks_page_t *p = lv_event_get_user_data(e);
    int k = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    int id = MG() && MG()->hook_test && k >= 0 && k < HOOK_ROWS ? MG()->hook_test(p->names[k]) : -1;
    if (id <= 0) {
        ui_toast(UI_TOAST_BAD, _("Cannot start it now"));
        return;
    }
    lv_label_set_text_fmt(p->job, _(LV_SYMBOL_REFRESH "  A test request to %s..."), p->names[k]);
    ui_set_follow_job(p->s, id, p->job, hook_job_done, p);
}

static void hook_remove_now(void *user)
{
    hooks_page_t *p = user;
    const ui_section_t *s = &ui_model()->sections[p->sec];
    int n = ui_model()->item_count(p->sec), nf = s->n_fields, k = p->remove;
    unsigned gen = ui_model()->config_generation ? ui_model()->config_generation() : 0;
    if (k < 0 || k >= n || n > HOOK_ROWS) return;
    char(*v)[192] = calloc((size_t)(n ? n : 1) * (size_t)nf, 192);
    const char **pv = calloc((size_t)(n ? n : 1) * (size_t)nf, sizeof *pv);
    int origin[HOOK_ROWS], m = 0;
    if (v && pv) {
        for (int i = 0; i < n; ++i) {
            if (i == k) continue;
            for (int f = 0; f < nf; ++f) {
                ui_model()->get_value(p->sec, i, f, v[m * nf + f], 192);
                pv[m * nf + f] = v[m * nf + f];
            }
            origin[m++] = i;
        }
        ui_errors_t errs;
        memset(&errs, 0, sizeof errs);
        ui_save_rc_t rc = ui_model()->save(p->sec, m, pv, origin, gen, &errs);
        if (rc == UI_SAVE_OK || rc == UI_SAVE_UNSYNCED) ui_toast(UI_TOAST_OK, _("%s removed"), p->names[k]);
        else ui_toast(UI_TOAST_BAD, _("Not removed: %s"), errs.n ? ui_tm(errs.e[0].msg) : _("the settings changed meanwhile"));
    }
    free(v);
    free(pv);
    p->sig = 0;
    hooks_build(p);
}

static void hook_remove_cb(lv_event_t *e)
{
    if (!alarm_dest_allowed()) return;
    hooks_page_t *p = lv_event_get_user_data(e);
    int k = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    if (k < 0 || k >= HOOK_ROWS) return;
    p->remove = k;
    char q[224];
    snprintf(q, sizeof q, _("Remove the webhook %s? An alarm rule that sends to it must be changed first."),
             p->names[k]);
    ui_confirm(q, TR(S_REMOVE), hook_remove_now, p);
}

static lv_obj_t *hook_btn(hooks_page_t *p, lv_obj_t *row, const char *text, int k, lv_event_cb_t cb)
{
    lv_obj_t *b = ui_set_button(p->s, row, NULL, text);
    lv_obj_set_height(b, UI_PX(32));
    lv_obj_set_user_data(b, (void *)(intptr_t)k);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, p);
    return b;
}

static void hooks_build(hooks_page_t *p)
{
    int n = ui_model()->item_count(p->sec);
    if (n > HOOK_ROWS) n = HOOK_ROWS;
    ui_svc_t st[HOOK_ROWS];
    char url[HOOK_ROWS][192], on[HOOK_ROWS][8];
    unsigned gen = ui_model()->config_generation ? ui_model()->config_generation() : 0;
    uint32_t sig = fnv(2166136261u, &gen, sizeof gen);
    sig = fnv(sig, &n, sizeof n);
    for (int k = 0; k < n; ++k) {
        hook_value(p->sec, k, "name", p->names[k], sizeof p->names[k]);
        hook_value(p->sec, k, "url", url[k], sizeof url[k]);
        hook_value(p->sec, k, "enabled", on[k], sizeof on[k]);
        memset(&st[k], 0, sizeof st[k]);
        if (MG() && MG()->hook_state) MG()->hook_state(p->names[k], &st[k]);
        sig = fnv(sig, &st[k], sizeof st[k]);
    }
    if (sig == p->sig) return;
    p->sig = sig;
    lv_obj_t *foc = lv_group_get_focused(ui_set_group(p->s));
    int refocus = foc && lv_obj_get_parent(foc) && lv_obj_get_parent(lv_obj_get_parent(foc)) == p->table;
    lv_obj_clean(p->table);
    if (!n) {
        ui_set_empty(p->table, _("No webhook yet: Add one, then pick it in an alarm rule (Events > Camera events)."));
        return;
    }
    static const char *const head[] = { N_("Name"), N_("URL"), N_("Last request") };
    static const int pct[] = { 14, 0, 26 };
    lv_obj_t *h = lldp_row(p->table);
    for (int c = 0; c < 3; ++c) lldp_cell(h, _(head[c]), pct[c], UI_C(TEXT2));
    lldp_cell(h, "", 25, UI_C(TEXT2));
    lv_obj_t *first = NULL;
    for (int k = 0; k < n; ++k) {
        lv_obj_t *r = lldp_row(p->table);
        int enabled = !strcmp(on[k], "1") || !strcmp(on[k], "true") || !strcmp(on[k], "on");
        lldp_cell(r, p->names[k], pct[0], enabled ? UI_C(TEXT) : UI_C(TEXT2));
        lldp_cell(r, url[k], pct[1], UI_C(TEXT2));
        char last[200], when[48];
        lv_color_t c = UI_C(TEXT2);
        if (!enabled) {
            snprintf(last, sizeof last, _("off"));
        } else if (!st[k].last) {
            snprintf(last, sizeof last, _("none yet"));
        } else {
            ui_set_time_text(st[k].last, when, sizeof when);
            snprintf(last, sizeof last, "%s, %s", when, st[k].result[0] ? st[k].result : st[k].ok ? _("ok") : _("failed"));
            c = st[k].ok ? UI_C(OK) : UI_C(BAD);
        }
        lldp_cell(r, last, pct[2], c);
        lv_obj_t *bx = ui_set_hbox(r);
        lv_obj_set_width(bx, LV_PCT(25));
        lv_obj_t *b = hook_btn(p, bx, TR(S_EDIT), k, hook_edit_cb);
        if (!first) first = b;
        hook_btn(p, bx, _("Test"), k, hook_test_cb);
        hook_btn(p, bx, TR(S_REMOVE), k, hook_remove_cb);
    }
    if (refocus && first) lv_group_focus_obj(first);
}

static void hooks_tick(lv_timer_t *t) { hooks_build(lv_timer_get_user_data(t)); }

static void *hooks_open(ui_set_t *s, lv_obj_t *pane)
{
    hooks_page_t *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->s = s;
    p->sec = ui_set_section_index("hooks");
    if (p->sec < 0) {
        free(p);
        return NULL;
    }
    if (MG() && MG()->curl && !MG()->curl())
        ui_set_note(pane, _(LV_SYMBOL_WARNING "  This firmware has no curl: nothing can be sent."), UI_C(WARN));
    ui_set_note(pane, _("HTTP requests the alarm rules send (Events > Camera events, Webhook): Home Assistant, Node-RED, n8n "
                      "or a server of your own. Each alarm's start, and its end where a hook says so, with the "
                      "alarm in the URL and the body as its templates say."), UI_C(TEXT2));
    p->table = ui_set_section(pane, NULL);
    lv_obj_set_style_pad_row(p->table, 0, 0);
    lv_obj_t *row = ui_set_hbox(pane);
    lv_obj_t *add = ui_set_button(s, row, LV_SYMBOL_PLUS, _("Add webhook"));
    lv_obj_add_event_cb(add, hook_add_cb, LV_EVENT_CLICKED, p);
    p->job = ui_set_note(pane, "", UI_C(TEXT2));
    ui_set_hide_actions(s);
    hooks_build(p);
    p->timer = lv_timer_create(hooks_tick, 1000, p);
    return p;
}

static void hooks_close(void *st)
{
    hooks_page_t *p = st;
    if (!p) return;
    lv_timer_delete(p->timer);
    free(p);
}

/* ---- the screen ------------------------------------------------------------------------ */

static void free_st(void *st) { free(st); }

static ui_set_item_t g_items[14];

void ui_network_open(int first)
{
    const ui_set_item_t items[] = {
        { N_("Ethernet"), &ui_icon_nav_ethernet, eth_open, eth_dirty, eth_save, eth_cancel, eth_close },
        { N_("Wi-Fi"), &ui_icon_nav_wifi, wifi_open, wifi_dirty, wifi_save, wifi_cancel, wifi_close },
        { N_("LTE"), &ui_icon_nav_lte, lte_open, NULL, NULL, NULL, NULL },
        { N_("Ports"), &ui_icon_nav_ports, ports_open, ports_dirty, ports_save, ports_cancel, ports_close },
        { N_("DDNS"), &ui_icon_nav_ddns, ddns_open, svc_dirty, svc_save, svc_cancel, svc_close },
        { N_("UPnP"), &ui_icon_nav_upnp, upnp_open, svc_dirty, svc_save, svc_cancel, svc_close },
        { N_("SMTP"), &ui_icon_nav_smtp, smtp_open, svc_dirty, svc_save, svc_cancel, svc_close },
        { N_("Telegram"), &ui_icon_nav_telegram, telegram_open, svc_dirty, svc_save, svc_cancel, svc_close },
        { N_("Webhooks"), &ui_icon_nav_webhook, hooks_open, NULL, NULL, NULL, hooks_close },
        { N_("Alarm center"), &ui_icon_nav_alarm, alarm_open, svc_dirty, svc_save, svc_cancel, svc_close },
        { N_("QoS"), &ui_icon_nav_qos, qos_open, qos_dirty, qos_save, qos_cancel, free_st },
        { N_("LLDP"), &ui_icon_nav_lldp, lldp_open, lldp_dirty, lldp_save, lldp_cancel, lldp_close },
        { N_("P2P"), &ui_icon_nav_p2p, ui_p2p_open, NULL, NULL, NULL, ui_p2p_close },
        { N_("RTMP"), &ui_icon_nav_rtmp, ui_rtmp_open, NULL, NULL, NULL, ui_rtmp_close },
    };
    memcpy(g_items, items, sizeof items);
    ui_settings_open(TR(S_NETWORK), g_items, (int)(sizeof items / sizeof items[0]), first);
}
