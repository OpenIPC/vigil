/* SPDX-License-Identifier: GPL-3.0-or-later */
/* api_mgmt.c — the management pages over HTTP: network, time and name,
 * disks, network storage, the services' state and jobs (docs/api.md,
 * "Management"). Everything goes through mgmt.h, as the on-screen pages
 * do; slow changes answer 202 with a job to poll. */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "civetweb.h"
#include "cJSON.h"

#include "api.h"
#include "api_int.h"
#include "netip_srv.h"
#include "onvif.h"
#include "rtsp_server.h"
#include "web.h"
#include "zero_stream.h"
#include "config.h"
#include "config_mode.h"
#include "hal.h"
#include "hal_detect.h"
#include "nvr_budget.h"
#include "playback.h"
#include "mgmt.h"
#include "mgmt_lldp.h"
#include "mgmt_p2p.h"
#include "sys.h"
#include "sys_curl.h"
#include "sys_nas.h"
#include "wdog.h"

#define ETH "eth0"

/* ---- helpers ------------------------------------------------------------------------ */

static int is(const char *m, const char *want) { return !strcmp(m, want); }
static int get(const char *m) { return is(m, "GET") || is(m, "HEAD"); }

/* The body as a JSON object; NULL after answering 400/413. */
static cJSON *body_json(struct mg_connection *conn)
{
    size_t len = 0;
    int status = 0;
    char *b = read_body(conn, &len, &status);
    if (!b) {
        send_error(conn, status, status == 413 ? "body too large" : "out of memory", NULL);
        return NULL;
    }
    cJSON *doc = len ? cJSON_ParseWithLength(b, len) : cJSON_CreateObject();
    memset(b, 0, len);                      /* it may hold a password */
    free(b);
    if (!cJSON_IsObject(doc)) {
        cJSON_Delete(doc);
        send_error(conn, 400, "the body must be a JSON object", NULL);
        return NULL;
    }
    return doc;
}

static const char *jstr(const cJSON *o, const char *k, const char *dflt)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsString(v) ? v->valuestring : dflt;
}

static int jint(const cJSON *o, const char *k, int dflt)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsNumber(v) ? (int)v->valuedouble : cJSON_IsBool(v) ? cJSON_IsTrue(v) : dflt;
}

static int has(const cJSON *o, const char *k) { return cJSON_GetObjectItemCaseSensitive(o, k) != NULL; }

static int bad_request(struct mg_connection *conn, const char *path, const char *msg)
{
    schema_errors_t e = { 0 };
    schema_error(&e, path, "%s", msg);
    return send_error(conn, 400, "invalid request", &e);
}

/* A mgmt_* answer: a job id (202), or its error. */
static int answer(struct mg_connection *conn, int rc, const char *field, const char *err)
{
    if (rc > 0) {
        cJSON *d = cJSON_CreateObject();
        cJSON_AddNumberToObject(d, "job", rc);
        return send_json(conn, 202, d);
    }
    switch (rc) {
    case MGMT_OK: {
        cJSON *d = cJSON_CreateObject();
        cJSON_AddBoolToObject(d, "ok", 1);
        return send_json(conn, 200, d);
    }
    case MGMT_EINVAL: return bad_request(conn, field ? field : "", err && *err ? err : "invalid");
    case MGMT_EUNMANAGED:
        return send_error(conn, 409, "vigild does not manage this system (it is not OpenIPC firmware)", NULL);
    case MGMT_EBUSY: return send_error(conn, 409, err && *err ? err : "busy", NULL);
    default: return send_error(conn, 500, err && *err ? err : "failed", NULL);
    }
}

static void add_time(cJSON *o, const char *k, time_t t)
{
    if (t) cJSON_AddNumberToObject(o, k, (double)t);
    else cJSON_AddNullToObject(o, k);
}

/* The recorder's local time, as its schedules read it (a browser's
 * toLocaleString would use the browser's zone). */
static void add_local(cJSON *o, const char *k, time_t t)
{
    char s[32] = "";
    struct tm tm;
    if (t && localtime_r(&t, &tm)) strftime(s, sizeof s, "%a %Y-%m-%d %H:%M %Z", &tm);
    cJSON_AddStringToObject(o, k, s);
}

static cJSON *svc_json(const mgmt_svc_status_t *s, int enabled)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "enabled", enabled);
    add_time(o, "last", s->last);
    cJSON_AddBoolToObject(o, "ok", s->ok);
    cJSON_AddStringToObject(o, "result", s->result);
    return o;
}

/* ---- network ------------------------------------------------------------------------- */

/* Every IPv4 address of `ifname` (NULL: of every interface) as ip listed
 * them at vigild's last look; null when it has not looked (a system it
 * does not manage). */
static cJSON *addrs_json(const char *ifname)
{
    net_addr_t a[NET_ADDRS_MAX];
    int n = mgmt_net_addrs(ifname, a, NET_ADDRS_MAX);
    if (n < 0) return cJSON_CreateNull();
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < n; ++i) {
        cJSON *o = cJSON_CreateObject();
        char cidr[24];
        snprintf(cidr, sizeof cidr, "%s/%d", a[i].addr, a[i].prefix);
        cJSON_AddStringToObject(o, "interface", a[i].ifname);
        cJSON_AddStringToObject(o, "address", cidr);
        cJSON_AddStringToObject(o, "label", a[i].label);
        cJSON_AddBoolToObject(o, "alias", a[i].ours);
        cJSON_AddBoolToObject(o, "auto", a[i].is_auto);
        cJSON_AddItemToArray(arr, o);
    }
    return arr;
}

static cJSON *net_status_json(const char *ifname)
{
    net_status_t st;
    net_status(ifname, &st);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "interface", ifname);
    cJSON_AddBoolToObject(o, "present", st.present);
    cJSON_AddBoolToObject(o, "up", st.up);
    cJSON_AddBoolToObject(o, "link", st.carrier);
    cJSON_AddNumberToObject(o, "speed", st.speed);
    cJSON_AddStringToObject(o, "duplex", st.duplex);
    cJSON_AddStringToObject(o, "mac", st.mac);
    cJSON_AddNumberToObject(o, "mtu", st.mtu);
    cJSON_AddStringToObject(o, "address", st.address);
    cJSON_AddStringToObject(o, "netmask", st.netmask);
    cJSON_AddStringToObject(o, "gateway", st.gateway);
    cJSON *dns = cJSON_AddArrayToObject(o, "dns");
    if (st.dns1[0]) cJSON_AddItemToArray(dns, cJSON_CreateString(st.dns1));
    if (st.dns2[0]) cJSON_AddItemToArray(dns, cJSON_CreateString(st.dns2));
    cJSON_AddItemToObject(o, "addresses", addrs_json(ifname));
    return o;
}

static cJSON *net_cfg_json(const net_cfg_t *c)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "dhcp", c->dhcp);
    cJSON_AddStringToObject(o, "address", c->address);
    cJSON_AddStringToObject(o, "netmask", c->netmask);
    cJSON_AddStringToObject(o, "gateway", c->gateway);
    cJSON_AddStringToObject(o, "dns1", c->dns1);
    cJSON_AddStringToObject(o, "dns2", c->dns2);
    cJSON_AddNumberToObject(o, "mtu", c->mtu);
    if (!net_vlan_id(c->ifname, NULL, 0)) cJSON_AddNumberToObject(o, "speed", c->speed);
    return o;
}

/* A body's settings over `c`: what it leaves out stays as it is. */
static void net_cfg_from(net_cfg_t *c, const cJSON *b)
{
    c->dhcp = jint(b, "dhcp", c->dhcp);
    snprintf(c->address, sizeof c->address, "%s", jstr(b, "address", c->address));
    snprintf(c->netmask, sizeof c->netmask, "%s", jstr(b, "netmask", c->netmask));
    snprintf(c->gateway, sizeof c->gateway, "%s", jstr(b, "gateway", c->gateway));
    snprintf(c->dns1, sizeof c->dns1, "%s", jstr(b, "dns1", c->dns1));
    snprintf(c->dns2, sizeof c->dns2, "%s", jstr(b, "dns2", c->dns2));
    c->mtu = jint(b, "mtu", c->mtu);
    c->speed = jint(b, "speed", c->speed);
    /* An address alone is a /24's, as people mean it. */
    if (!c->dhcp && !c->netmask[0]) snprintf(c->netmask, sizeof c->netmask, "255.255.255.0");
}

static void speeds_json(cJSON *d, const char *ifname)
{
    unsigned can = 0;
    sys_ops()->link_speed(ifname, -1, &can);
    cJSON *sp = cJSON_AddArrayToObject(d, "speeds");
    if (can & SYS_LINK_10) cJSON_AddItemToArray(sp, cJSON_CreateNumber(10));
    if (can & SYS_LINK_100) cJSON_AddItemToArray(sp, cJSON_CreateNumber(100));
    if (can & SYS_LINK_1000) cJSON_AddItemToArray(sp, cJSON_CreateNumber(1000));
}

static void pending_json(cJSON *d)
{
    char ifn[16];
    int left;
    if (mgmt_net_pending(ifn, sizeof ifn, &left)) {
        cJSON *p = cJSON_AddObjectToObject(d, "pending");
        cJSON_AddStringToObject(p, "interface", ifn);
        cJSON_AddNumberToObject(p, "seconds", left);
    } else {
        cJSON_AddNullToObject(d, "pending");
    }
}

/* PUT of one interface's settings, `ifname` a wired port or a VLAN. */
static int iface_put(struct mg_connection *conn, const char *ifname)
{
    cJSON *b = body_json(conn);
    if (!b) return 400;
    net_cfg_t c;
    net_status_t st;
    char err[256] = "", field[32] = "";
    int vlan = net_vlan_id(ifname, NULL, 0) != 0;
    net_read(ifname, &c, err, sizeof err);
    net_status(ifname, &st);
    if (vlan && !st.stanza) c.dhcp = !*jstr(b, "address", "");      /* a new one given an address has that */
    net_cfg_from(&c, b);
    /* Over the API the change is undone unless vigild is reached at the
     * new address (or it is confirmed): the client may be cut off by it.
     * "confirm": false: it stays whatever happens. */
    int confirm = jint(b, "confirm", 1) && !vlan;
    cJSON_Delete(b);
    int rc = mgmt_net_apply(&c, confirm, field, sizeof field, err, sizeof err);
    if (rc <= 0) return answer(conn, rc, field, err);
    cJSON *d = cJSON_CreateObject();
    cJSON_AddNumberToObject(d, "job", rc);
    if (confirm) {
        char tok[33];
        mgmt_net_token(tok, sizeof tok);
        cJSON_AddNumberToObject(d, "confirm_within", MGMT_CONFIRM_SECS);
        cJSON_AddStringToObject(d, "token", tok);
    }
    return send_json(conn, 202, d);
}

static int ethernet(struct mg_connection *conn, const char *m)
{
    if (is(m, "PUT")) return iface_put(conn, ETH);
    if (!get(m)) return method_not_allowed(conn, "GET, HEAD, PUT");
    net_cfg_t c;
    char err[128];
    net_read(ETH, &c, err, sizeof err);
    cJSON *d = cJSON_CreateObject();
    cJSON_AddBoolToObject(d, "managed", sys_managed());
    cJSON_AddItemToObject(d, "config", net_cfg_json(&c));
    cJSON_AddItemToObject(d, "status", net_status_json(ETH));
    speeds_json(d, ETH);
    pending_json(d);
    return send_json(conn, 200, d);
}

static void radio_iface_json(cJSON *arr, const char *ifname, const char *kind)
{
    if (!ifname[0]) return;
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "interface", ifname);
    cJSON_AddStringToObject(o, "kind", kind);
    cJSON_AddItemToObject(o, "status", net_status_json(ifname));
    cJSON_AddItemToArray(arr, o);
}

/* /api/v1/network/interfaces: GET every interface, the wired ports each
 * followed by its VLANs, then Wi-Fi's and LTE's (set on their own); PUT
 * .../<name> a port or a VLAN (one not there is made), DELETE a VLAN. */
static int interfaces(struct mg_connection *conn, const char *uri, const char *m)
{
    const char *rest = uri + strlen("/api/v1/network/interfaces");
    if (!*rest) {
        if (!get(m)) return method_not_allowed(conn, "GET, HEAD");
        net_cfg_t v[NET_IFACES_MAX];
        int n = net_ifaces(v, NET_IFACES_MAX);
        cJSON *d = cJSON_CreateObject();
        cJSON_AddBoolToObject(d, "managed", sys_managed());
        cJSON_AddBoolToObject(d, "vlans_supported", net_vlan_supported());
        cJSON_AddNumberToObject(d, "vlans_max", NET_VLANS_MAX);
        pending_json(d);
        cJSON *arr = cJSON_AddArrayToObject(d, "interfaces");
        for (int i = 0; i < n; ++i) {
            char on[16] = "";
            int id = net_vlan_id(v[i].ifname, on, sizeof on);
            cJSON *o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "interface", v[i].ifname);
            cJSON_AddStringToObject(o, "kind", id ? "vlan" : "ethernet");
            if (id) {
                cJSON_AddNumberToObject(o, "vlan", id);
                cJSON_AddStringToObject(o, "parent", on);
            } else {
                speeds_json(o, v[i].ifname);
            }
            cJSON_AddItemToObject(o, "config", net_cfg_json(&v[i]));
            cJSON_AddItemToObject(o, "status", net_status_json(v[i].ifname));
            cJSON_AddItemToArray(arr, o);
        }
        char wifi[16], lte[16];
        net_radio_ifs(wifi, lte);
        radio_iface_json(arr, wifi, "wifi");
        radio_iface_json(arr, lte, "lte");
        return send_json(conn, 200, d);
    }
    ++rest;
    /* eth0, eth1, eth0.10: nothing else is set here. */
    char on[16] = "";
    int id = strlen(rest) < 16 ? net_vlan_id(rest, on, sizeof on) : 0;
    const char *port = id ? on : rest;
    if (strncmp(port, "eth", 3) || strlen(port) != 4 || port[3] < '0' || port[3] > '9')
        return send_error(conn, 404, "no such interface", NULL);
    if (is(m, "PUT")) return iface_put(conn, rest);
    if (!is(m, "DELETE")) return method_not_allowed(conn, "PUT, DELETE");
    if (!id) return send_error(conn, 409, "a port cannot be removed", NULL);
    char err[256] = "";
    int rc = mgmt_net_remove(rest, err, sizeof err);
    if (rc == MGMT_EINVAL) return send_error(conn, 404, err, NULL);
    if (rc <= 0) return answer(conn, rc, NULL, err);
    cJSON *d = cJSON_CreateObject();
    cJSON_AddNumberToObject(d, "job", rc);
    return send_json(conn, 202, d);
}

/* GET: the aliases set, VNIC, and the addresses in force; PUT: VNIC and
 * the user's aliases (VNIC's own stay as they are). */
static int aliases(struct mg_connection *conn, const char *m)
{
    mgmt_alias_t a[IP_ALIASES_MAX];
    int vnic = 0, n = mgmt_aliases(&vnic, a, IP_ALIASES_MAX);
    if (get(m)) {
        cJSON *d = cJSON_CreateObject();
        cJSON_AddBoolToObject(d, "managed", sys_managed());
        cJSON_AddBoolToObject(d, "vnic", vnic);
        cJSON *arr = cJSON_AddArrayToObject(d, "aliases");
        for (int i = 0; i < n; ++i) {
            cJSON *o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "interface", a[i].ifname);
            cJSON_AddStringToObject(o, "address", a[i].address);
            cJSON_AddBoolToObject(o, "auto", a[i].is_auto);
            cJSON_AddBoolToObject(o, "applied", a[i].applied);
            cJSON_AddItemToArray(arr, o);
        }
        cJSON_AddItemToObject(d, "addresses", addrs_json(NULL));
        return send_json(conn, 200, d);
    }
    if (!is(m, "PUT")) return method_not_allowed(conn, "GET, HEAD, PUT");
    cJSON *b = body_json(conn);
    if (!b) return 400;
    /* What the body leaves out stays as it is. */
    vnic = jint(b, "vnic", vnic);
    const cJSON *list = cJSON_GetObjectItemCaseSensitive(b, "aliases");
    if (list && !cJSON_IsArray(list)) {
        cJSON_Delete(b);
        return bad_request(conn, "aliases", "a list of {\"interface\", \"address\"}");
    }
    if (list) {
        n = 0;
        const cJSON *it;
        cJSON_ArrayForEach(it, list) {
            const char *addr = jstr(it, "address", NULL);
            char path[24];
            snprintf(path, sizeof path, "aliases[%d]", n);
            if (!cJSON_IsObject(it) || !addr || strlen(addr) >= sizeof a[0].address ||
                strlen(jstr(it, "interface", ETH)) >= sizeof a[0].ifname) {
                cJSON_Delete(b);
                return bad_request(conn, path, "an object with \"address\" (192.168.1.250/24) and \"interface\"");
            }
            if (n >= IP_ALIASES_MAX) {
                cJSON_Delete(b);
                return bad_request(conn, path, "too many aliases");
            }
            memset(&a[n], 0, sizeof a[n]);
            snprintf(a[n].ifname, sizeof a[n].ifname, "%s", jstr(it, "interface", ETH));
            snprintf(a[n].address, sizeof a[n].address, "%s", addr);
            ++n;
        }
    }
    cJSON_Delete(b);
    char field[32], err[160];
    return answer(conn, mgmt_aliases_set(vnic, a, n, field, sizeof field, err, sizeof err), field, err);
}

static cJSON *radios_json(const usb_radio_t *r, int n)
{
    cJSON *a = cJSON_CreateArray();
    for (int i = 0; i < n; ++i) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "usb_id", r[i].id);
        cJSON_AddStringToObject(o, "name", r[i].name);
        cJSON_AddStringToObject(o, "driver", r[i].driver);
        cJSON_AddStringToObject(o, "profile", r[i].profile);
        cJSON_AddBoolToObject(o, "bound", r[i].bound);
        cJSON_AddItemToArray(a, o);
    }
    return a;
}

static int wifi(struct mg_connection *conn, const char *m)
{
    wifi_info_t w;
    wifi_info(&w);
    if (get(m)) {
        cJSON *d = cJSON_CreateObject();
        cJSON_AddBoolToObject(d, "present", w.ifname[0] || w.n_adapters);
        cJSON_AddStringToObject(d, "interface", w.ifname);
        cJSON_AddStringToObject(d, "profile", w.profile);
        cJSON_AddItemToObject(d, "adapters", radios_json(w.adapters, w.n_adapters));
        if (w.ifname[0] || w.n_adapters) {
            cJSON_AddStringToObject(d, "ssid", w.ssid);
            cJSON_AddBoolToObject(d, "password_set", w.has_password);
            cJSON_AddBoolToObject(d, "can_scan", w.can_scan && w.ifname[0]);
        }
        if (w.ifname[0]) cJSON_AddItemToObject(d, "status", net_status_json(w.ifname));
        return send_json(conn, 200, d);
    }
    if (!is(m, "PUT")) return method_not_allowed(conn, "GET, HEAD, PUT");
    if (!w.ifname[0] && !w.n_adapters) return send_error(conn, 409, "no Wi-Fi adapter", NULL);
    cJSON *b = body_json(conn);
    if (!b) return 400;
    char err[256] = "";
    const char *ssid = jstr(b, "ssid", NULL), *pass = jstr(b, "password", "");
    /* The profile: as asked, else the adapter's own when wlandev does not
     * name one yet. */
    const char *profile = jstr(b, "profile", NULL);
    if (!profile && !w.profile[0] && w.n_adapters) profile = w.adapters[0].profile;
    int rc = ssid ? mgmt_wifi_set(w.ifname, ssid, pass, profile, err, sizeof err) : MGMT_EINVAL;
    if (!ssid) snprintf(err, sizeof err, "needs an ssid");
    cJSON_Delete(b);
    return answer(conn, rc, "ssid", err);
}

static int wifi_scan_req(struct mg_connection *conn, const char *m)
{
    if (!get(m)) return method_not_allowed(conn, "GET, HEAD");
    wifi_info_t w;
    wifi_info(&w);
    if (!w.ifname[0]) return send_error(conn, 409, "no Wi-Fi adapter", NULL);
    wifi_net_t nets[32];
    char err[256];
    int n = wifi_scan(w.ifname, nets, 32, err, sizeof err);
    if (n < 0) return send_error(conn, 501, err, NULL);
    cJSON *d = cJSON_CreateObject(), *a = cJSON_AddArrayToObject(d, "networks");
    for (int i = 0; i < n; ++i) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "ssid", nets[i].ssid);
        cJSON_AddNumberToObject(o, "signal", nets[i].signal);
        cJSON_AddBoolToObject(o, "secured", nets[i].secured);
        cJSON_AddItemToArray(a, o);
    }
    return send_json(conn, 200, d);
}

/* GET /api/v1/network/ports: each server's listening now, or why not
 * (Network -> Ports' line under each port, as the screen's). */
static int ports_state(struct mg_connection *conn, const char *m)
{
    if (!get(m)) return method_not_allowed(conn, "GET, HEAD");
    static const struct { const char *key; int (*fn)(char *, size_t, char *, size_t); } S[] = {
        { "web", web_listening }, { "api", api_listening }, { "onvif", onvif_listening },
        { "rtsp", rtsp_server_listening }, { "netip", netip_server_listening },
    };
    cJSON *d = cJSON_CreateObject();
    for (size_t i = 0; d && i < sizeof S / sizeof S[0]; ++i) {
        char listen[96] = "", why[160] = "";
        int on = S[i].fn(listen, sizeof listen, why, sizeof why);
        cJSON *o = cJSON_AddObjectToObject(d, S[i].key);
        cJSON_AddBoolToObject(o, "listening", on);
        cJSON_AddStringToObject(o, "listen", listen);
        cJSON_AddStringToObject(o, "why", why);
    }
    return send_json(conn, 200, d);
}

static int lte(struct mg_connection *conn, const char *m)
{
    if (is(m, "PUT")) {
        cJSON *b = body_json(conn);
        if (!b) return 400;
        char err[256] = "";
        int rc = mgmt_lte_profile(jstr(b, "profile", ""), err, sizeof err);
        cJSON_Delete(b);
        if (rc != MGMT_OK) return answer(conn, rc, "profile", err);
    } else if (!get(m)) {
        return method_not_allowed(conn, "GET, HEAD, PUT");
    }
    lte_info_t l;
    lte_info(&l);
    cJSON *d = cJSON_CreateObject();
    cJSON_AddBoolToObject(d, "present", l.ifname[0] != 0);
    cJSON_AddStringToObject(d, "profile", l.profile);
    cJSON_AddItemToObject(d, "modems", radios_json(l.modems, l.n_modems));
    if (l.ifname[0]) {
        cJSON_AddStringToObject(d, "interface", l.ifname);
        cJSON_AddStringToObject(d, "driver", l.driver);
        cJSON_AddItemToObject(d, "status", net_status_json(l.ifname));
    }
    return send_json(conn, 200, d);
}

static int services(struct mg_connection *conn, const char *m)
{
    if (!get(m)) return method_not_allowed(conn, "GET, HEAD");
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) return send_error(conn, 500, "out of memory", NULL);
    config_get(c);
    mgmt_services_t s;
    mgmt_services(&s);
    cJSON *d = cJSON_CreateObject();
    cJSON_AddBoolToObject(d, "curl", curl_available());
    cJSON_AddItemToObject(d, "ddns", svc_json(&s.ddns, c->ddns.enabled));
    cJSON_AddItemToObject(d, "smtp", svc_json(&s.smtp, c->smtp.enabled));
    cJSON_AddItemToObject(d, "alarm", svc_json(&s.alarm, c->alarm.enabled));
    cJSON_AddItemToObject(d, "telegram", svc_json(&s.telegram, c->telegram.enabled));
    /* Each webhook set, with its last request since vigild started. */
    cJSON *hs = cJSON_AddArrayToObject(d, "hooks");
    for (int i = 0; i < c->n_hooks; ++i) {
        mgmt_svc_status_t none = { 0 }, *st = &none;
        for (int k = 0; k < s.n_hooks; ++k)
            if (!strcmp(s.hook_name[k], c->hooks[i].name)) st = &s.hook[k];
        cJSON *o = svc_json(st, c->hooks[i].enabled);
        cJSON_AddStringToObject(o, "name", c->hooks[i].name);
        cJSON_AddItemToArray(hs, o);
    }
    cJSON *u = cJSON_AddObjectToObject(d, "upnp");
    cJSON_AddBoolToObject(u, "enabled", c->upnp.enabled);
    cJSON_AddBoolToObject(u, "active", 0);
    cJSON_AddStringToObject(u, "note", "vigild has no UPnP client yet; the settings are kept");
    cJSON *p = cJSON_AddObjectToObject(d, "p2p");
    mgmt_p2p_status_t ps[CONFIG_P2P_MAX];
    int np = mgmt_p2p_status(ps, CONFIG_P2P_MAX), up = 0;
    for (int i = 0; i < np; ++i) up += ps[i].state == P2P_CONNECTED;
    cJSON_AddBoolToObject(p, "available", mgmt_p2p_available(NULL, 0));
    cJSON_AddNumberToObject(p, "networks", c->n_p2ps);
    cJSON_AddNumberToObject(p, "connected", up);
    free(c);
    return send_json(conn, 200, d);
}

/* LLDP: the interfaces announced on and the neighbours heard. */
static int lldp(struct mg_connection *conn, const char *m)
{
    if (!get(m)) return method_not_allowed(conn, "GET, HEAD");
    mgmt_lldp_status_t *s = malloc(sizeof *s);
    if (!s) return send_error(conn, 500, "out of memory", NULL);
    mgmt_lldp_status(s);
    cJSON *d = cJSON_CreateObject();
    cJSON_AddBoolToObject(d, "enabled", s->enabled);
    cJSON *ifs = cJSON_AddArrayToObject(d, "interfaces");
    for (int i = 0; i < s->n_ifs; ++i) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "name", s->ifs[i].ifname);
        cJSON_AddBoolToObject(o, "sending", s->ifs[i].sending);
        if (s->ifs[i].last_sent) cJSON_AddNumberToObject(o, "last_sent", (double)s->ifs[i].last_sent);
        if (s->ifs[i].error[0]) cJSON_AddStringToObject(o, "error", s->ifs[i].error);
        cJSON_AddItemToArray(ifs, o);
    }
    cJSON *nbs = cJSON_AddArrayToObject(d, "neighbors");
    for (int i = 0; i < s->n_neighbors; ++i) {
        const mgmt_lldp_neighbor_t *x = &s->neighbor[i];
        cJSON *o = cJSON_CreateObject();
        char caps[96];
        cJSON_AddStringToObject(o, "interface", x->ifname);
        cJSON_AddStringToObject(o, "chassis_id", x->n.chassis);
        cJSON_AddStringToObject(o, "port_id", x->n.port);
        cJSON_AddStringToObject(o, "port_description", x->n.port_desc);
        cJSON_AddStringToObject(o, "system_name", x->n.sysname);
        cJSON_AddStringToObject(o, "system_description", x->n.sysdesc);
        cJSON_AddStringToObject(o, "management_address", x->n.mgmt);
        lldp_caps_text(x->n.caps, caps, sizeof caps);
        cJSON_AddStringToObject(o, "capabilities", caps);
        lldp_caps_text(x->n.caps_on, caps, sizeof caps);
        cJSON_AddStringToObject(o, "enabled_capabilities", caps);
        if (x->n.vlan) cJSON_AddNumberToObject(o, "vlan", x->n.vlan);
        cJSON_AddNumberToObject(o, "ttl", x->n.ttl);
        cJSON_AddNumberToObject(o, "expires_in", x->expires_in);
        cJSON_AddNumberToObject(o, "first_seen", (double)x->first_seen);
        cJSON_AddItemToArray(nbs, o);
    }
    free(s);
    return send_json(conn, 200, d);
}

/* ---- time and name ---------------------------------------------------------------------- */

static cJSON *rule_json(int month, int week, int wday, int min)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "month", month);
    cJSON_AddNumberToObject(o, "week", week);
    cJSON_AddNumberToObject(o, "wday", wday);
    cJSON_AddNumberToObject(o, "minute", min);
    return o;
}

static cJSON *time_json(void)
{
    sys_clock_t c;
    clock_read(&c);
    mgmt_ntp_status_t ns;
    mgmt_ntp_status(&ns);
    vigil_config_t *cfg = malloc(sizeof *cfg);
    if (cfg) config_get(cfg);
    time_t now = time(NULL);
    struct tm tm;
    char local[40];
    localtime_r(&now, &tm);
    strftime(local, sizeof local, "%Y-%m-%d %H:%M:%S", &tm);
    cJSON *d = cJSON_CreateObject();
    cJSON_AddBoolToObject(d, "managed", sys_managed());
    cJSON_AddNumberToObject(d, "time", (double)now);
    cJSON_AddStringToObject(d, "local", local);
    cJSON_AddStringToObject(d, "zone", c.zone);
    cJSON_AddStringToObject(d, "tz", c.tz);
    tz_rule_t r;
    if (c.tz[0] && tz_parse(c.tz, &r) == 0) {
        cJSON *o = cJSON_AddObjectToObject(d, "rule");
        cJSON_AddNumberToObject(o, "std_offset", r.std_offset);
        cJSON_AddBoolToObject(o, "dst", r.dst);
        if (r.dst) {
            cJSON_AddNumberToObject(o, "dst_offset", r.dst_offset);
            cJSON_AddItemToObject(o, "start", rule_json(r.start_month, r.start_week, r.start_wday, r.start_min));
            cJSON_AddItemToObject(o, "end", rule_json(r.end_month, r.end_week, r.end_wday, r.end_min));
        }
    } else {
        cJSON_AddNullToObject(d, "rule");
    }
    cJSON_AddBoolToObject(d, "rtc", c.rtc);
    cJSON *n = cJSON_AddObjectToObject(d, "ntp");
    cJSON_AddBoolToObject(n, "enabled", cfg ? cfg->time.ntp : 1);
    cJSON_AddNumberToObject(n, "interval", cfg ? cfg->time.ntp_interval : 60);
    cJSON *sv = cJSON_AddArrayToObject(n, "servers");
    for (int i = 0; i < c.n_servers; ++i) cJSON_AddItemToArray(sv, cJSON_CreateString(c.servers[i]));
    add_time(n, "last_try", ns.last_try);
    add_time(n, "last_ok", ns.last_ok);
    cJSON_AddStringToObject(n, "result", ns.result);
    free(cfg);
    return d;
}

static void rule_from(const cJSON *o, int *month, int *week, int *wday, int *min)
{
    *month = jint(o, "month", 0);
    *week = jint(o, "week", 0);
    *wday = jint(o, "wday", -1);
    *min = jint(o, "minute", 120);
}

static int system_time(struct mg_connection *conn, const char *m)
{
    if (get(m)) return send_json(conn, 200, time_json());
    if (!is(m, "PUT")) return method_not_allowed(conn, "GET, HEAD, PUT");
    cJSON *b = body_json(conn);
    if (!b) return 400;
    char err[256] = "", tz[96] = "";
    int rc = MGMT_OK;
    const char *zone = jstr(b, "zone", NULL);
    const cJSON *rule = cJSON_GetObjectItemCaseSensitive(b, "rule");
    if (cJSON_IsObject(rule)) {
        /* A zone of one's own, from its fields: offset, DST and its rules. */
        tz_rule_t r = { .std_offset = jint(rule, "std_offset", 0), .dst = jint(rule, "dst", 0),
                        .dst_offset = jint(rule, "dst_offset", 0) };
        if (r.dst) {
            rule_from(cJSON_GetObjectItemCaseSensitive(rule, "start"), &r.start_month, &r.start_week,
                      &r.start_wday, &r.start_min);
            rule_from(cJSON_GetObjectItemCaseSensitive(rule, "end"), &r.end_month, &r.end_week, &r.end_wday,
                      &r.end_min);
        }
        if (tz_build(&r, tz, sizeof tz, err, sizeof err) < 0) {
            cJSON_Delete(b);
            return bad_request(conn, "rule", err);
        }
        zone = "";
    } else if (jstr(b, "tz", NULL)) {
        snprintf(tz, sizeof tz, "%s", jstr(b, "tz", ""));
        zone = "";
    }
    int set_clock = has(b, "time");
    time_t t = set_clock ? (time_t)cJSON_GetObjectItemCaseSensitive(b, "time")->valuedouble : 0;
    if (zone || tz[0] || set_clock) rc = mgmt_time_set(zone, tz, set_clock, t, err, sizeof err);
    const cJSON *ntp = cJSON_GetObjectItemCaseSensitive(b, "ntp");
    if (rc == MGMT_OK && cJSON_IsObject(ntp)) {
        char servers[4][64];
        int n = 0;
        const cJSON *a = cJSON_GetObjectItemCaseSensitive(ntp, "servers");
        if (cJSON_IsArray(a)) {
            for (const cJSON *s = a->child; s && n < 4; s = s->next)
                if (cJSON_IsString(s) && s->valuestring[0]) snprintf(servers[n++], 64, "%.63s", s->valuestring);
        } else {
            sys_clock_t c;
            clock_read(&c);
            n = c.n_servers;
            memcpy(servers, c.servers, sizeof servers);
        }
        vigil_config_t *cfg = malloc(sizeof *cfg);
        if (cfg) config_get(cfg);
        rc = mgmt_ntp_set(jint(ntp, "enabled", cfg ? cfg->time.ntp : 1), servers, n,
                          jint(ntp, "interval", cfg ? cfg->time.ntp_interval : 60), err, sizeof err);
        free(cfg);
        if (rc == MGMT_EINVAL) {
            cJSON_Delete(b);
            return bad_request(conn, "ntp", err);
        }
    }
    cJSON_Delete(b);
    if (rc != MGMT_OK) return answer(conn, rc, set_clock ? "time" : "zone", err);
    return send_json(conn, 200, time_json());
}

static int zones(struct mg_connection *conn, const char *m)
{
    if (!get(m)) return method_not_allowed(conn, "GET, HEAD");
    cJSON *a = cJSON_CreateArray();
    for (const tz_zone_t *z = tz_zones; z->name; ++z) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "name", z->name);
        cJSON_AddStringToObject(o, "tz", z->posix);
        cJSON_AddItemToArray(a, o);
    }
    return send_json(conn, 200, a);
}

static int hostname(struct mg_connection *conn, const char *m)
{
    if (!get(m) && !is(m, "PUT")) return method_not_allowed(conn, "GET, HEAD, PUT");
    if (is(m, "PUT")) {
        cJSON *b = body_json(conn);
        if (!b) return 400;
        char err[160] = "";
        const char *h = jstr(b, "hostname", "");
        int rc = mgmt_hostname_set(h, err, sizeof err);
        cJSON_Delete(b);
        if (rc != MGMT_OK) return answer(conn, rc, "hostname", err);
    }
    char h[64];
    host_get(h, sizeof h);
    cJSON *d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "hostname", h);
    return send_json(conn, 200, d);
}

/* ---- disks and network storage --------------------------------------------------------------- */

static int disks(struct mg_connection *conn, const char *m)
{
    if (!get(m)) return method_not_allowed(conn, "GET, HEAD");
    sys_disk_t *d = calloc(SYS_DISK_MAX, sizeof *d);
    if (!d) return send_error(conn, 500, "out of memory", NULL);
    int n = mgmt_disks(d, SYS_DISK_MAX);
    smart_info_t *si = malloc(sizeof *si);
    cJSON *doc = cJSON_CreateObject();
    cJSON_AddBoolToObject(doc, "managed", sys_managed());
    cJSON *a = cJSON_AddArrayToObject(doc, "disks");
    for (int i = 0; i < n; ++i) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "name", d[i].name);
        cJSON_AddStringToObject(o, "parent", d[i].parent);
        cJSON_AddBoolToObject(o, "partition", d[i].is_part);
        cJSON_AddNumberToObject(o, "size", (double)d[i].size);
        cJSON_AddStringToObject(o, "model", d[i].model);
        cJSON_AddBoolToObject(o, "removable", d[i].removable);
        cJSON_AddBoolToObject(o, "read_only", d[i].ro);
        cJSON_AddStringToObject(o, "fs", d[i].fs);
        cJSON_AddStringToObject(o, "mount", d[i].mnt);
        cJSON_AddNumberToObject(o, "total", (double)d[i].total);
        cJSON_AddNumberToObject(o, "free", (double)d[i].avail);
        cJSON_AddBoolToObject(o, "system", d[i].system);
        cJSON_AddStringToObject(o, "state", d[i].state);
        cJSON_AddStringToObject(o, "uuid", d[i].uuid);
        cJSON_AddStringToObject(o, "label", d[i].label);
        cJSON_AddBoolToObject(o, "raid", d[i].raid);
        cJSON_AddStringToObject(o, "array", d[i].array);
        /* A whole disk's SMART verdict as last read (Disk Manager's Health:
         * nothing is read from the drive here): "unknown" for a drive read
         * that has no SMART, null when never read. */
        time_t when;
        if (!d[i].is_part && si && mgmt_smart_cached(d[i].name, si, &when) == 0)
            cJSON_AddStringToObject(o, "health", si->available ? smart_verdict_name(si->verdict) : "unknown");
        else if (!d[i].is_part)
            cJSON_AddNullToObject(o, "health");
        cJSON_AddItemToArray(a, o);
    }
    free(si);
    free(d);
    char fss[4][8];
    int nf = sys_disk_formats(fss, 4);
    cJSON *f = cJSON_AddArrayToObject(doc, "formats");
    for (int i = 0; i < nf; ++i) cJSON_AddItemToArray(f, cJSON_CreateString(fss[i]));
    return send_json(conn, 200, doc);
}

/* ---- disk maintenance ---------------------------------------------------------------------- */

static const char *level_name(int l) { return l == SMART_FAIL ? "failing" : l == SMART_WARN ? "warning" : "good"; }

static void add_or_null(cJSON *o, const char *k, int have, double v)
{
    if (have) cJSON_AddNumberToObject(o, k, v);
    else cJSON_AddNullToObject(o, k);
}

static const char *sata_speed(int gen) { return gen == 3 ? "6.0 Gb/s" : gen == 2 ? "3.0 Gb/s" : "1.5 Gb/s"; }

static cJSON *smart_json(const char *name, const smart_info_t *s)
{
    cJSON *d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "disk", name);
    cJSON_AddBoolToObject(d, "available", s->available);
    cJSON_AddStringToObject(d, "why", s->why);
    cJSON_AddStringToObject(d, "verdict", smart_verdict_name(s->verdict));
    cJSON_AddStringToObject(d, "reason", s->reason);
    cJSON_AddStringToObject(d, "transport", s->transport);
    if (!s->available) return d;
    cJSON_AddStringToObject(d, "model", s->model);
    cJSON_AddStringToObject(d, "serial", s->serial);
    cJSON_AddStringToObject(d, "firmware", s->firmware);
    cJSON_AddNumberToObject(d, "sectors", (double)s->sectors);
    cJSON_AddNumberToObject(d, "sector_size", s->sector_size);
    cJSON_AddNumberToObject(d, "physical_sector_size", s->phys_sector_size);
    cJSON_AddNumberToObject(d, "capacity", (double)s->sectors * s->sector_size);
    if (s->rpm == 1) cJSON_AddStringToObject(d, "rotation", "ssd");
    else add_or_null(d, "rotation", s->rpm > 1, s->rpm);
    if (s->sata_max) {
        cJSON *l = cJSON_AddObjectToObject(d, "sata");
        cJSON_AddStringToObject(l, "max", sata_speed(s->sata_max));
        if (s->sata_cur) cJSON_AddStringToObject(l, "current", sata_speed(s->sata_cur));
        else cJSON_AddNullToObject(l, "current");
    } else {
        cJSON_AddNullToObject(d, "sata");
    }
    cJSON_AddBoolToObject(d, "smart_supported", s->smart_supported);
    cJSON_AddBoolToObject(d, "smart_enabled", s->smart_enabled);
    if (s->health < 0) cJSON_AddNullToObject(d, "health");
    else cJSON_AddStringToObject(d, "health", s->health ? "passed" : "failing");
    add_or_null(d, "temperature", s->temp >= 0, s->temp);
    add_or_null(d, "power_on_hours", s->hours >= 0, (double)s->hours);
    cJSON *t = cJSON_AddObjectToObject(d, "self_test");
    char txt[64];
    smart_test_status_text((uint8_t)(s->test_status << 4 | s->test_remaining / 10), txt, sizeof txt);
    cJSON_AddBoolToObject(t, "supported", s->selftest_supported);
    cJSON_AddBoolToObject(t, "running", s->test_status == 15);
    cJSON_AddStringToObject(t, "status", s->has_data ? txt : "");
    cJSON_AddNumberToObject(t, "remaining", s->test_remaining);
    cJSON_AddNumberToObject(t, "short_minutes", s->short_min);
    cJSON_AddNumberToObject(t, "extended_minutes", s->ext_min);
    cJSON *a = cJSON_AddArrayToObject(d, "attributes");
    for (int i = 0; i < s->n_attrs; ++i) {
        const smart_attr_t *x = &s->attrs[i];
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "id", x->id);
        cJSON_AddStringToObject(o, "name", x->name);
        cJSON_AddBoolToObject(o, "prefailure", x->flags & 1);
        cJSON_AddNumberToObject(o, "value", x->value);
        cJSON_AddNumberToObject(o, "worst", x->worst);
        cJSON_AddNumberToObject(o, "threshold", x->thresh);
        cJSON_AddNumberToObject(o, "raw", (double)x->raw);
        cJSON_AddStringToObject(o, "raw_text", x->raw_text);
        cJSON_AddStringToObject(o, "level", level_name(x->level));
        cJSON_AddBoolToObject(o, "critical", x->critical);
        cJSON_AddStringToObject(o, "note", x->note);
        cJSON_AddItemToArray(a, o);
    }
    cJSON *lg = cJSON_AddArrayToObject(d, "self_test_log");
    for (int i = 0; i < s->n_tests; ++i) {
        const smart_test_t *x = &s->tests[i];
        cJSON *o = cJSON_CreateObject();
        smart_test_status_text(x->status, txt, sizeof txt);
        cJSON_AddStringToObject(o, "type", smart_test_type_text(x->type));
        cJSON_AddStringToObject(o, "status", txt);
        cJSON_AddBoolToObject(o, "failed", (x->status >> 4) >= 3 && (x->status >> 4) <= 8);
        cJSON_AddNumberToObject(o, "hours", x->hours);
        cJSON_AddNumberToObject(o, "lba", x->lba);
        cJSON_AddItemToArray(lg, o);
    }
    return d;
}

static int smart_req(struct mg_connection *conn, const char *m, const char *name)
{
    if (!get(m)) return method_not_allowed(conn, "GET, HEAD");
    smart_info_t *s = malloc(sizeof *s);
    if (!s) return send_error(conn, 500, "out of memory", NULL);
    char err[256];
    int rc = mgmt_smart(name, s, err, sizeof err);
    if (rc != MGMT_OK) {
        free(s);
        return answer(conn, rc, "name", err);
    }
    cJSON *d = smart_json(name, s);
    free(s);
    return send_json(conn, 200, d);
}

static unsigned long long jull(const cJSON *o, const char *k, int *bad)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    if (!v || cJSON_IsNull(v)) return 0;
    if (!cJSON_IsNumber(v) || v->valuedouble < 0 || v->valuedouble > 9007199254740992.0) {
        *bad = 1;
        return 0;
    }
    return (unsigned long long)v->valuedouble;
}

static cJSON *scan_json(const scan_status_t *st)
{
    static const char *const CLASSES[SCAN_NCLASS] = { "lt5", "lt20", "lt50", "lt150", "lt500", "ge500", "error" };
    cJSON *d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "state", scan_state_name(st->state));
    if (st->state == SCAN_IDLE) return d;
    cJSON_AddStringToObject(d, "disk", st->disk);
    cJSON_AddStringToObject(d, "model", st->model);
    cJSON_AddStringToObject(d, "serial", st->serial);
    cJSON_AddStringToObject(d, "mode", scan_mode_name(st->mode));
    cJSON_AddBoolToObject(d, "read_instead", st->read_instead);
    cJSON_AddBoolToObject(d, "compare", st->compare);
    cJSON_AddBoolToObject(d, "recording_paused", st->rec_paused);
    cJSON_AddNumberToObject(d, "start", (double)st->start);
    cJSON_AddNumberToObject(d, "end", (double)st->end);
    cJSON_AddNumberToObject(d, "block", st->block);
    cJSON_AddNumberToObject(d, "sector_size", st->sector);
    cJSON_AddNumberToObject(d, "pass", st->pass);
    cJSON_AddNumberToObject(d, "passes", st->passes);
    cJSON_AddNumberToObject(d, "lba", (double)st->lba);
    cJSON_AddNumberToObject(d, "blocks_done", (double)st->blocks_done);
    cJSON_AddNumberToObject(d, "blocks_total", (double)st->blocks_total);
    cJSON_AddNumberToObject(d, "progress",
                            st->blocks_total ? (double)st->blocks_done * 100.0 / (double)st->blocks_total : 0);
    cJSON_AddNumberToObject(d, "mbps", st->mbps);
    cJSON_AddNumberToObject(d, "elapsed", (double)st->elapsed);
    add_or_null(d, "eta", st->eta >= 0, (double)st->eta);
    add_time(d, "started", st->started);
    add_time(d, "finished", st->finished);
    cJSON_AddStringToObject(d, "message", st->msg);
    cJSON *c = cJSON_AddObjectToObject(d, "counts");
    for (int i = 0; i < SCAN_NCLASS; ++i) cJSON_AddNumberToObject(c, CLASSES[i], (double)st->counts[i]);
    cJSON *b = cJSON_AddArrayToObject(d, "bad");
    for (int i = 0; i < st->n_bad; ++i) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "lba", (double)st->bad[i].lba);
        cJSON_AddNumberToObject(o, "count", (double)st->bad[i].count);
        cJSON_AddItemToArray(b, o);
    }
    cJSON_AddNumberToObject(d, "bad_more", (double)st->bad_more);
    /* One digit a cell: 0 not yet, 1..7 the classes above. */
    char *map = malloc((size_t)st->cells + 1);
    if (map) {
        for (int i = 0; i < st->cells; ++i) map[i] = (char)('0' + st->map[i]);
        map[st->cells] = 0;
        cJSON_AddStringToObject(d, "map", map);
        free(map);
    }
    return d;
}

static int scan_req(struct mg_connection *conn, const char *m, const char *action)
{
    if (!*action) {
        if (get(m)) {
            scan_status_t *st = malloc(sizeof *st);
            if (!st) return send_error(conn, 500, "out of memory", NULL);
            mgmt_scan_status(st);
            cJSON *d = scan_json(st);
            free(st);
            return send_json(conn, 200, d);
        }
        if (!is(m, "POST")) return method_not_allowed(conn, "GET, HEAD, POST");
        cJSON *b = body_json(conn);
        if (!b) return 400;
        int bad = 0;
        unsigned long long start = jull(b, "start", &bad), end = jull(b, "end", &bad), block = jull(b, "block", &bad);
        int mode = scan_mode_parse(jstr(b, "mode", "read"));
        char disk[32], confirm[32], err[256] = "";
        snprintf(disk, sizeof disk, "%s", jstr(b, "disk", ""));
        snprintf(confirm, sizeof confirm, "%s", jstr(b, "confirm", ""));
        unsigned flags = (jint(b, "pause_recording", 0) ? MGMT_SCAN_PAUSE_REC : 0) |
                         (jint(b, "compare", 1) ? MGMT_SCAN_COMPARE : 0);
        cJSON_Delete(b);
        if (bad || block > SCAN_BLOCK_MAX) return bad_request(conn, bad ? "start" : "block", "not a valid number");
        if (mode < 0) return bad_request(conn, "mode", "read, verify or write");
        int rc = mgmt_scan_start(disk, mode, start, end, (unsigned)block, confirm, flags, err, sizeof err);
        return answer(conn, rc, strstr(err, "confirm must") ? "confirm" : strstr(err, "range") ? "start"
                                : strstr(err, "block") ? "block" : "disk", err);
    }
    if (!strcmp(action, "/impact")) {
        if (!get(m)) return method_not_allowed(conn, "GET, HEAD");
        const struct mg_request_info *ri = mg_get_request_info(conn);
        char disk[32] = "", err[256] = "";
        if (ri->query_string) mg_get_var(ri->query_string, strlen(ri->query_string), "disk", disk, sizeof disk);
        mgmt_scan_impact_t im;
        if (mgmt_scan_impact(disk, &im, err, sizeof err) != MGMT_OK) return bad_request(conn, "disk", err);
        cJSON *d = cJSON_CreateObject();
        cJSON_AddStringToObject(d, "disk", disk);
        cJSON_AddNumberToObject(d, "mounted", im.mounted);
        cJSON_AddNumberToObject(d, "recorded", im.recorded);
        cJSON_AddBoolToObject(d, "system", im.system);
        cJSON_AddStringToObject(d, "array", im.array);
        cJSON_AddBoolToObject(d, "raid_member", im.md_member);
        cJSON *st = cJSON_AddArrayToObject(d, "cameras_stop"), *mv = cJSON_AddArrayToObject(d, "cameras_move");
        for (int c = 0; c < 64; ++c) {
            if (im.stop_cams >> c & 1) cJSON_AddItemToArray(st, cJSON_CreateNumber(c + 1));
            if (im.move_cams >> c & 1) cJSON_AddItemToArray(mv, cJSON_CreateNumber(c + 1));
        }
        return send_json(conn, 200, d);
    }
    if (!is(m, "POST")) return method_not_allowed(conn, "POST");
    int rc;
    if (!strcmp(action, "/pause")) rc = mgmt_scan_pause(1);
    else if (!strcmp(action, "/resume")) rc = mgmt_scan_pause(0);
    else if (!strcmp(action, "/stop")) rc = mgmt_scan_stop();
    else return send_error(conn, 404, "not found", NULL);
    if (rc != MGMT_OK) return send_error(conn, 409, "no surface scan is running", NULL);
    return answer(conn, MGMT_OK, NULL, NULL);
}

/* /api/v1/disks/<name>/<action> */
static int disk_action(struct mg_connection *conn, const char *m, const char *rest)
{
    char name[32], action[16];
    const char *slash = strchr(rest, '/');
    if (!slash || (size_t)(slash - rest) >= sizeof name || strlen(slash + 1) >= sizeof action)
        return send_error(conn, 404, "not found", NULL);
    snprintf(name, sizeof name, "%.*s", (int)(slash - rest), rest);
    snprintf(action, sizeof action, "%s", slash + 1);
    if (!strcmp(action, "smart")) return smart_req(conn, m, name);
    if (!is(m, "POST")) return method_not_allowed(conn, "POST");
    if (!strcmp(action, "selftest")) {
        cJSON *b = body_json(conn);
        if (!b) return 400;
        const char *t = jstr(b, "type", "short");
        int type = !strcmp(t, "short") ? 1 : !strcmp(t, "extended") ? 2 : !strcmp(t, "abort") ? 0 : -1;
        cJSON_Delete(b);
        if (type < 0) return bad_request(conn, "type", "short, extended or abort");
        char err[256] = "";
        return answer(conn, mgmt_selftest(name, type, err, sizeof err), "name", err);
    }
    char err[256] = "";
    int rc;
    if (!strcmp(action, "format")) {
        cJSON *b = body_json(conn);
        if (!b) return 400;
        char fss[4][8];
        int nf = sys_disk_formats(fss, 4);
        const char *fs = jstr(b, "fs", nf ? fss[0] : "");
        rc = mgmt_disk_format(name, fs, jstr(b, "confirm", ""), err, sizeof err);
        cJSON_Delete(b);
        return answer(conn, rc, strstr(err, "confirm must") ? "confirm" : strstr(err, "cannot make") ? "fs" : "name",
                      err);
    }
    if (!strcmp(action, "mount")) rc = mgmt_disk_mount(name, err, sizeof err);
    else if (!strcmp(action, "unmount")) rc = mgmt_disk_unmount(name, err, sizeof err);
    else return send_error(conn, 404, "not found", NULL);
    return answer(conn, rc, "name", err);
}

/* ---- RAID: /api/v1/storage/raid ------------------------------------------------------------ */

static cJSON *raid_json(const sys_raid_t *a, const sys_disk_t *d, int nd)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "name", a->name);
    cJSON_AddStringToObject(o, "level", a->level);
    cJSON_AddStringToObject(o, "state", sys_raid_state_name(a->state));
    cJSON_AddBoolToObject(o, "initial", mgmt_raid_initial(a->name) &&
                                        (a->state == RAID_REBUILDING || a->state == RAID_RESYNCING));
    cJSON_AddStringToObject(o, "array_state", a->array_state);
    cJSON_AddStringToObject(o, "sync_action", a->sync_action);
    cJSON_AddNumberToObject(o, "raid_disks", a->raid_disks);
    cJSON_AddNumberToObject(o, "degraded", a->degraded);
    cJSON_AddNumberToObject(o, "redundancy", sys_raid_redundancy(a->level, a->raid_disks));
    cJSON_AddNumberToObject(o, "size", (double)a->size);
    if (a->progress >= 0) {
        cJSON_AddNumberToObject(o, "progress", a->progress / 10.0);
        cJSON_AddNumberToObject(o, "speed", (double)a->speed_kb);
        long eta = a->speed_kb > 0 && a->total > a->done ? (long)((a->total - a->done) / 2 / (unsigned long long)a->speed_kb) : -1;
        if (eta >= 0) cJSON_AddNumberToObject(o, "eta", (double)eta);
        else cJSON_AddNullToObject(o, "eta");
    } else {
        cJSON_AddNullToObject(o, "progress");
    }
    const char *mnt = "", *fs = "";
    for (int i = 0; i < nd; ++i)
        if (!strcmp(d[i].name, a->name)) mnt = d[i].mnt, fs = d[i].fs;
    cJSON_AddStringToObject(o, "fs", fs);
    cJSON_AddStringToObject(o, "mount", mnt);
    cJSON *m = cJSON_AddArrayToObject(o, "members");
    for (int i = 0; i < a->n_members; ++i) {
        cJSON *x = cJSON_CreateObject();
        if (a->m[i].name[0]) cJSON_AddStringToObject(x, "disk", a->m[i].name);
        else cJSON_AddNullToObject(x, "disk");
        if (a->m[i].slot >= 0) cJSON_AddNumberToObject(x, "slot", a->m[i].slot);
        else cJSON_AddNullToObject(x, "slot");
        cJSON_AddStringToObject(x, "state", sys_raid_member_state_name(a->m[i].state));
        cJSON_AddItemToArray(m, x);
    }
    return o;
}

/* The disks's names from a JSON array of strings: how many, -1 when not one. */
static int raid_disks_of(const cJSON *b, char names[][32], int max)
{
    const cJSON *l = cJSON_GetObjectItemCaseSensitive(b, "disks");
    if (!cJSON_IsArray(l)) return -1;
    int n = 0;
    const cJSON *it;
    cJSON_ArrayForEach(it, l) {
        if (!cJSON_IsString(it) || strlen(it->valuestring) >= 32 || n >= max) return -1;
        snprintf(names[n++], 32, "%s", it->valuestring);
    }
    return n;
}

static int raid_req(struct mg_connection *conn, const char *m, const char *rest)
{
    char err[256] = "";
    if (!*rest) {
        if (get(m)) {
            cJSON *doc = cJSON_CreateObject();
            cJSON_AddBoolToObject(doc, "managed", sys_managed());
            int ok = sys_raid_supported(err, sizeof err) == 0;
            cJSON_AddBoolToObject(doc, "supported", ok);
            cJSON_AddStringToObject(doc, "why", ok ? "" : err);
            char lv[8][8];
            int nl = ok ? sys_raid_levels(lv, 8) : 0;
            cJSON *levels = cJSON_AddArrayToObject(doc, "levels");
            for (int i = 0; i < nl; ++i) {
                cJSON *x = cJSON_CreateObject();
                cJSON_AddStringToObject(x, "level", lv[i]);
                cJSON_AddNumberToObject(x, "min_disks", sys_raid_min_disks(lv[i]));
                cJSON_AddItemToArray(levels, x);
            }
            sys_raid_t *a = calloc(SYS_RAID_MAX, sizeof *a);
            sys_disk_t *d = calloc(SYS_DISK_MAX, sizeof *d);
            if (!a || !d) {
                free(a);
                free(d);
                cJSON_Delete(doc);
                return send_error(conn, 500, "out of memory", NULL);
            }
            int n = mgmt_raid_list(a, SYS_RAID_MAX), nd = mgmt_disks(d, SYS_DISK_MAX);
            cJSON *arr = cJSON_AddArrayToObject(doc, "arrays");
            for (int i = 0; i < n; ++i) cJSON_AddItemToArray(arr, raid_json(&a[i], d, nd));
            /* The disks an array could be made of, or rebuilt onto. */
            cJSON *fr = cJSON_AddArrayToObject(doc, "disks");
            for (int i = 0; i < nd; ++i) {
                char why[160];
                if (d[i].is_part || sys_raid_usable(d, nd, d[i].name, why, sizeof why) < 0) continue;
                cJSON *x = cJSON_CreateObject();
                cJSON_AddStringToObject(x, "name", d[i].name);
                cJSON_AddStringToObject(x, "model", d[i].model);
                cJSON_AddNumberToObject(x, "size", (double)d[i].size);
                cJSON_AddBoolToObject(x, "usb", d[i].usb);
                cJSON_AddStringToObject(x, "state", d[i].state);
                cJSON_AddItemToArray(fr, x);
            }
            free(a);
            free(d);
            return send_json(conn, 200, doc);
        }
        if (!is(m, "POST")) return method_not_allowed(conn, "GET, HEAD, POST");
        cJSON *b = body_json(conn);
        if (!b) return 400;
        char names[SYS_RAID_MEMBERS][32];
        int n = raid_disks_of(b, names, SYS_RAID_MEMBERS);
        if (n < 0) {
            cJSON_Delete(b);
            return bad_request(conn, "disks", "a list of disks' names");
        }
        const char *disks[SYS_RAID_MEMBERS];
        for (int i = 0; i < n; ++i) disks[i] = names[i];
        int rc = mgmt_raid_create(jstr(b, "level", ""), disks, n, jstr(b, "fs", ""), jstr(b, "confirm", ""), err,
                                  sizeof err);
        cJSON_Delete(b);
        return answer(conn, rc, strstr(err, "confirm") ? "confirm" : strstr(err, "level") ? "level"
                                : strstr(err, "make") ? "fs" : "disks", err);
    }
    if (!strcmp(rest, "/assemble")) {
        if (!is(m, "POST")) return method_not_allowed(conn, "POST");
        return answer(conn, mgmt_raid_assemble(err, sizeof err), "", err);
    }
    /* /<md>/<action> */
    char md[16], action[16];
    const char *slash = strchr(rest + 1, '/');
    if (rest[0] != '/' || !slash || (size_t)(slash - rest - 1) >= sizeof md || strlen(slash + 1) >= sizeof action)
        return send_error(conn, 404, "not found", NULL);
    snprintf(md, sizeof md, "%.*s", (int)(slash - rest - 1), rest + 1);
    snprintf(action, sizeof action, "%s", slash + 1);
    if (!is(m, "POST")) return method_not_allowed(conn, "POST");
    cJSON *b = body_json(conn);
    if (!b) return 400;
    int rc;
    if (!strcmp(action, "replace") || !strcmp(action, "add"))
        rc = mgmt_raid_replace(md, jstr(b, "member", ""), jstr(b, "disk", ""), err, sizeof err);
    else if (!strcmp(action, "remove"))
        rc = mgmt_raid_remove(md, jstr(b, "member", ""), err, sizeof err);
    else if (!strcmp(action, "delete"))
        rc = mgmt_raid_delete(md, jstr(b, "confirm", ""), err, sizeof err);
    else {
        cJSON_Delete(b);
        return send_error(conn, 404, "not found", NULL);
    }
    cJSON_Delete(b);
    return answer(conn, rc, strstr(err, "confirm must") ? "confirm" : strstr(err, "no array") ? "name"
                            : strstr(err, " is not in ") || strstr(err, "do without") ? "member" : "disk", err);
}

/* ---- network storage: the shares (vigil.yaml's nas list) and their state ------------- */

static const schema_section_t *nas_sec(void) { return schema_section(&config_schema, "nas"); }

/* A JSON text that holds passwords, wiped before it is freed. */
static void wipe_free(char *t)
{
    if (t) memset(t, 0, strlen(t));
    free(t);
}

/* A share (or a list of them) whose passwords are wiped before it is freed. */
static void wipe_pw(cJSON *o)
{
    cJSON *pw = cJSON_GetObjectItemCaseSensitive(o, "password");
    if (cJSON_IsString(pw)) memset(pw->valuestring, 0, strlen(pw->valuestring));
}

static void wipe_delete(cJSON *o)
{
    cJSON *it;
    if (cJSON_IsArray(o)) cJSON_ArrayForEach(it, o) wipe_pw(it);
    else if (cJSON_IsObject(o)) wipe_pw(o);
    cJSON_Delete(o);
}

/* The share at `i` of `c`, redacted, with its state. */
static cJSON *nas_entry_json(const vigil_config_t *c, int i, const mgmt_nas_status_t *st, int nst)
{
    cJSON *all = schema_section_to_json(nas_sec(), c, 1);
    cJSON *o = cJSON_DetachItemFromArray(all, i);
    cJSON_Delete(all);
    if (!o) return NULL;
    char mnt[64];
    mgmt_nas_mount_path(c->nas[i].name, mnt, sizeof mnt);
    const mgmt_nas_status_t *s = NULL;
    for (int k = 0; k < nst && !s; ++k)
        if (!strcmp(st[k].name, c->nas[i].name)) s = &st[k];
    if (s && s->ftp) {
        /* Not mounted: how its uploads go. */
        cJSON *u = cJSON_AddObjectToObject(o, "upload");
        cJSON_AddBoolToObject(u, "connected", s->up.connected);
        cJSON_AddNumberToObject(u, "fails", s->up.fails);
        cJSON_AddNumberToObject(u, "queued", s->up.queued);
        cJSON_AddNumberToObject(u, "done", s->up.done);
        cJSON_AddNumberToObject(u, "dropped", s->up.dropped);
        add_time(u, "last_try", s->up.last_try);
        add_time(u, "last_ok", s->up.last_ok);
        cJSON_AddStringToObject(u, "last_file", s->up.last_file);
        cJSON_AddStringToObject(u, "error", s->up.error);
        cJSON_AddItemToObject(o, "status", svc_json(&s->st, 1));
        return o;
    }
    cJSON_AddStringToObject(o, "mount", mnt);
    cJSON_AddBoolToObject(o, "mounted", s && s->mounted);
    cJSON_AddStringToObject(o, "protocol", s && s->mounted ? s->proto : "");
    mgmt_svc_status_t none = { 0 };
    cJSON_AddItemToObject(o, "status", svc_json(s ? &s->st : &none, 1));
    return o;
}

static int nas_index(const vigil_config_t *c, const char *name)
{
    for (int i = 0; i < c->n_nas; ++i)
        if (!strcmp(c->nas[i].name, name)) return i;
    return -1;
}

/* The older upload_snapshots / upload_events (deprecated) and the lists
 * that took their place: one sent without them replaces the stored ones
 * (config.c reads it as those lists). */
static const char *const k_up_old[][3] = {
    { "upload_snapshots", "snapshot_cameras", "snapshot_events" },
    { "upload_events", "video_cameras", "video_events" },
};

/* `base` (a share as stored, unredacted; NULL: none) with the body's
 * fields over it. A password sent as "***" keeps base's; "cifs" is smb. */
static cJSON *nas_merge(const cJSON *base, const cJSON *body)
{
    cJSON *o = base ? cJSON_Duplicate(base, 1) : cJSON_CreateObject();
    for (size_t k = 0; o && k < sizeof k_up_old / sizeof k_up_old[0]; ++k)
        if (cJSON_HasObjectItem(body, k_up_old[k][0]) && !cJSON_HasObjectItem(body, k_up_old[k][1]) &&
            !cJSON_HasObjectItem(body, k_up_old[k][2])) {
            cJSON_DeleteItemFromObjectCaseSensitive(o, k_up_old[k][1]);
            cJSON_DeleteItemFromObjectCaseSensitive(o, k_up_old[k][2]);
        }
    for (const cJSON *b = body ? body->child : NULL; o && b; b = b->next) {
        if (!strcmp(b->string, "stored")) continue;
        if (!strcmp(b->string, "password") && cJSON_IsString(b) && !strcmp(b->valuestring, SCHEMA_REDACTED) && base)
            continue;
        cJSON *v = !strcmp(b->string, "type") && cJSON_IsString(b) && !strcmp(b->valuestring, "cifs")
                       ? cJSON_CreateString("smb") : cJSON_Duplicate(b, 1);
        if (cJSON_GetObjectItemCaseSensitive(o, b->string)) cJSON_ReplaceItemInObjectCaseSensitive(o, b->string, v);
        else cJSON_AddItemToObject(o, b->string, v);
    }
    return o;
}

/* An error at "nas[k].field" of the share being changed, as "field". */
static void nas_errors_local(schema_errors_t *e, int k)
{
    char pre[24];
    snprintf(pre, sizeof pre, "nas[%d].", k);
    size_t l = strlen(pre);
    for (int i = 0; i < e->n; ++i) {
        char *p = e->e[i].path;
        if (!strncmp(p, pre, l)) memmove(p, p + l, strlen(p + l) + 1);
    }
}

/* Change the list: `op` 'a' add `body`, 'u' update share `name` with
 * `body`, 'd' delete `name`. Answers. */
static int nas_change(struct mg_connection *conn, char op, const char *name, const cJSON *body)
{
    for (int attempt = 0; attempt < 3; ++attempt) {
        vigil_config_t *c = malloc(sizeof *c);
        if (!c) return send_error(conn, 500, "out of memory", NULL);
        unsigned gen = config_get(c);
        int i = op == 'a' ? -1 : nas_index(c, name);
        if (op != 'a' && i < 0) {
            free(c);
            return send_error(conn, 404, "no such share", NULL);
        }
        const cJSON *nm = cJSON_GetObjectItemCaseSensitive(body, "name");
        const char *new_name = cJSON_IsString(nm) ? nm->valuestring : op == 'u' ? name : "";
        int other = op == 'd' ? -1 : nas_index(c, new_name);
        if (other >= 0 && other != i) {
            free(c);
            return send_error(conn, 409, "a share of that name exists", NULL);
        }
        if (op == 'a' && c->n_nas >= CONFIG_NAS_MAX) {
            free(c);
            return bad_request(conn, "", "at most 8 shares");
        }
        cJSON *list = schema_section_to_json(nas_sec(), c, 0);
        int at = i;
        if (op == 'd') {
            cJSON_DeleteItemFromArray(list, i);
        } else {
            cJSON *it = nas_merge(op == 'u' ? cJSON_GetArrayItem(list, i) : NULL, body);
            if (op == 'u') {
                cJSON_ReplaceItemInArray(list, i, it);
            } else {
                cJSON_AddItemToArray(list, it);
                at = cJSON_GetArraySize(list) - 1;
            }
        }
        char *text = cJSON_PrintUnformatted(list);
        wipe_delete(list);
        schema_errors_t errs = { 0 };
        config_rc_t rc = text ? config_put_json_at("nas", text, strlen(text), gen, &errs) : CONFIG_EIO;
        wipe_free(text);
        if (rc == CONFIG_ESTALE) {
            free(c);
            continue;
        }
        if (rc == CONFIG_EINVAL) {
            free(c);
            nas_errors_local(&errs, at);
            return send_error(conn, 400, "invalid share", &errs);
        }
        if (rc == CONFIG_EIO) {
            free(c);
            return send_error(conn, 500, "cannot save the configuration", &errs);
        }
        if (op == 'd') {
            free(c);
            return answer(conn, MGMT_OK, NULL, NULL);
        }
        config_get(c);
        mgmt_nas_status_t st[CONFIG_NAS_MAX];
        int nst = mgmt_nas_status(st, CONFIG_NAS_MAX);
        cJSON *d = nas_entry_json(c, nas_index(c, new_name), st, nst);
        free(c);
        return d ? send_json(conn, op == 'a' ? 201 : 200, d) : send_error(conn, 500, "out of memory", NULL);
    }
    return send_error(conn, 409, "the configuration keeps changing; try again", NULL);
}

/* Test the share in the body, not saved: over the saved one named
 * "stored" (or its own name) when there is one, so that "***" and the
 * fields left out are that one's. */
static int nas_test(struct mg_connection *conn)
{
    cJSON *b = body_json(conn);
    if (!b) return 400;
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) {
        wipe_delete(b);
        return send_error(conn, 500, "out of memory", NULL);
    }
    config_get(c);
    int i = nas_index(c, jstr(b, "stored", jstr(b, "name", "")));
    cJSON *list = schema_section_to_json(nas_sec(), c, 0);
    cJSON *it = nas_merge(i >= 0 ? cJSON_GetArrayItem(list, i) : NULL, b);
    wipe_delete(list);
    wipe_delete(b);
    if (!cJSON_GetObjectItemCaseSensitive(it, "name")) cJSON_AddStringToObject(it, "name", "test");
    cJSON *one = cJSON_CreateArray();
    cJSON_AddItemToArray(one, it);
    schema_errors_t errs = { 0 };
    int rc = schema_section_from_json(&config_schema, nas_sec(), one, c, 1, &errs);
    wipe_delete(one);
    config_nas_t n = c->nas[0];
    memset(c, 0, sizeof *c);
    free(c);
    if (rc < 0) {
        memset(&n, 0, sizeof n);
        nas_errors_local(&errs, 0);
        return send_error(conn, 400, "invalid share", &errs);
    }
    int id = mgmt_nas_test(&n, NULL);
    memset(&n, 0, sizeof n);
    return answer(conn, id, NULL, NULL);
}

static void support_json(cJSON *sup, const char *key, const char *type, int v)
{
    char why[256] = "";
    int ok = sys_nas_support(type, v, why, sizeof why);
    cJSON *o = cJSON_AddObjectToObject(sup, key);
    cJSON_AddBoolToObject(o, "ok", ok == 1);
    cJSON_AddStringToObject(o, "why", ok == 1 ? "" : why);
}

/* /api/v1/storage/nas[/<name>|/test] */
static int nas(struct mg_connection *conn, const char *m, const char *rest)
{
    if (!strcmp(rest, "/test") && is(m, "POST")) return nas_test(conn);
    if (*rest) {
        const char *name = rest + 1;
        if (is(m, "DELETE")) return nas_change(conn, 'd', name, NULL);
        if (is(m, "PUT")) {
            cJSON *b = body_json(conn);
            if (!b) return 400;
            int rc = nas_change(conn, 'u', name, b);
            wipe_delete(b);
            return rc;
        }
        if (!get(m)) return method_not_allowed(conn, !strcmp(rest, "/test") ? "GET, HEAD, PUT, DELETE, POST"
                                                                            : "GET, HEAD, PUT, DELETE");
        vigil_config_t *c = malloc(sizeof *c);
        if (!c) return send_error(conn, 500, "out of memory", NULL);
        config_get(c);
        int i = nas_index(c, name);
        mgmt_nas_status_t st[CONFIG_NAS_MAX];
        int nst = i >= 0 ? mgmt_nas_status(st, CONFIG_NAS_MAX) : 0;
        cJSON *d = i >= 0 ? nas_entry_json(c, i, st, nst) : NULL;
        free(c);
        return d ? send_json(conn, 200, d) : send_error(conn, 404, "no such share", NULL);
    }
    if (is(m, "POST")) {
        cJSON *b = body_json(conn);
        if (!b) return 400;
        int rc = nas_change(conn, 'a', NULL, b);
        wipe_delete(b);
        return rc;
    }
    if (!get(m)) return method_not_allowed(conn, "GET, HEAD, POST");
    cJSON *d = cJSON_CreateObject(), *sup = cJSON_AddObjectToObject(d, "support");
    support_json(sup, "smb", "smb", 0);
    support_json(sup, "nfs3", "nfs", 3);
    support_json(sup, "nfs4", "nfs", 4);
    /* FTP needs nothing of the kernel: a client of vigild's own. */
    cJSON *ftp = cJSON_AddObjectToObject(sup, "ftp");
    cJSON_AddBoolToObject(ftp, "ok", 1);
    cJSON_AddStringToObject(ftp, "why", "");
    cJSON_AddStringToObject(d, "mount", MGMT_NAS_MOUNT);
    cJSON_AddNumberToObject(d, "max", CONFIG_NAS_MAX);
    vigil_config_t *c = malloc(sizeof *c);
    cJSON *arr = cJSON_AddArrayToObject(d, "shares");
    if (c) {
        config_get(c);
        mgmt_nas_status_t st[CONFIG_NAS_MAX];
        int nst = mgmt_nas_status(st, CONFIG_NAS_MAX);
        for (int i = 0; i < c->n_nas; ++i) {
            cJSON *o = nas_entry_json(c, i, st, nst);
            if (o) cJSON_AddItemToArray(arr, o);
        }
        free(c);
    }
    return send_json(conn, 200, d);
}

/* The scheduled reboot and the watchdog: what they do now (their settings
 * are the reboot and watchdog sections of /config). */
static int maintenance(struct mg_connection *conn, const char *m)
{
    if (!get(m)) return method_not_allowed(conn, "GET, HEAD");
    mgmt_reboot_status_t r;
    mgmt_reboot_status(&r);
    char busy[128] = "";
    mgmt_reboot_busy(busy, sizeof busy);
    cJSON *d = cJSON_CreateObject();
    cJSON *o = cJSON_AddObjectToObject(d, "reboot");
    cJSON_AddBoolToObject(o, "scheduled", r.on);
    add_time(o, "next", r.next);
    add_local(o, "next_local", r.next);
    add_time(o, "held", r.held);
    add_local(o, "held_local", r.held);
    cJSON_AddStringToObject(o, "held_by", r.why);
    cJSON_AddStringToObject(o, "busy", busy);
    cJSON_AddStringToObject(o, "last", r.last);
    add_time(o, "last_at", r.last_at);
    wdog_status_t w;
    wdog_status(&w);
    o = cJSON_AddObjectToObject(d, "watchdog");
    cJSON_AddBoolToObject(o, "enabled", w.enabled);
    cJSON_AddBoolToObject(o, "armed", w.armed);
    cJSON_AddBoolToObject(o, "fed", w.fed);
    cJSON_AddNumberToObject(o, "timeout", w.timeout);
    cJSON_AddBoolToObject(o, "magic_close", w.magic_close);
    cJSON_AddStringToObject(o, "driver", w.identity);
    cJSON_AddStringToObject(o, "state", w.state);
    add_time(o, "since", w.since);
    cJSON_AddBoolToObject(d, "managed", sys_managed());
    return send_json(conn, 200, d);
}

static int job(struct mg_connection *conn, const char *m, const char *id)
{
    if (!get(m)) return method_not_allowed(conn, "GET, HEAD");
    mgmt_job_t j;
    char *end;
    long n = strtol(id, &end, 10);
    if (*end || n <= 0 || mgmt_job((int)n, &j) < 0) return send_error(conn, 404, "no such job", NULL);
    cJSON *d = cJSON_CreateObject();
    cJSON_AddNumberToObject(d, "id", j.id);
    cJSON_AddStringToObject(d, "kind", j.kind);
    cJSON_AddStringToObject(d, "target", j.target);
    cJSON_AddStringToObject(d, "state", mgmt_job_state_name(j.state));
    cJSON_AddStringToObject(d, "message", j.msg);
    add_time(d, "started", j.started);
    add_time(d, "finished", j.finished);
    return send_json(conn, 200, d);
}


/* ---- the recorder's Mode: /api/v1/system/mode (docs/api.md) ------------------------------ */

static const hal_mode_budget_t *mode_budget(void)
{
    static hal_mode_budget_t tmp;       /* only for a platform declaring none: the same every time */
    return chmode_budget(hal_caps(), CHANNEL_MAX, &tmp);
}

/* name: with the frame rate a capped row runs at ("8x1080N at 15 fps");
 * fps: the analog inputs' encode rate, 0 without them. */
static void mode_fields(const hal_mode_budget_t *b, cJSON *o, const chmode_row_t *r)
{
    char id[CHMODE_ID_MAX], name[64];
    chmode_row_id(r, id, sizeof id);
    chmode_row_label(b, r, name, sizeof name);
    cJSON_AddStringToObject(o, "id", id);
    cJSON_AddStringToObject(o, "name", name);
    cJSON_AddNumberToObject(o, "analog", r->analog);
    cJSON_AddStringToObject(o, "analog_format", r->analog ? chmode_fmt_key(r->afmt) : "");
    cJSON_AddNumberToObject(o, "fps", chmode_analog_fps(b, r));
    cJSON_AddNumberToObject(o, "ip", r->ip);
    cJSON_AddStringToObject(o, "ip_format", r->ip ? chmode_fmt_key(r->ipfmt) : "");
}

static cJSON *fmt_list(uint32_t bits)
{
    cJSON *a = cJSON_CreateArray();
    for (int f = 1; f < HAL_FMT_N; ++f)
        if (bits & HAL_FMT_BIT(f)) cJSON_AddItemToArray(a, cJSON_CreateString(chmode_fmt_key((hal_fmt_t)f)));
    return a;
}

/* An NVR's trade (nvr_budget.h) at picture size `res_q` and display
 * `disp_q` (the query's; "" those in force): the sizes and displays
 * offered, and a row per channel count. */
static void mode_nvr(cJSON *d, const hal_mode_budget_t *b, const vigil_config_t *c, const chmode_row_t *cur,
                     const char *res_q, const char *disp_q, int play_q)
{
    hal_mem_budget_t most;
    const hal_mem_budget_t *mb = mgmt_mode_mem_budget(b, hal_mem_budget(), &most);
    if (!mb || b->analog_inputs) return;
    cJSON *o = cJSON_AddObjectToObject(d, "nvr");
    const char *disp_now = c->mode.display[0] ? c->mode.display : "live";
    cJSON_AddStringToObject(o, "max_res", c->mode.max_res);
    cJSON_AddStringToObject(o, "display", disp_now);
    /* saved, but this start laid the memory out for another: after the reboot */
    cJSON_AddBoolToObject(o, "pending", nvr_boot_pending(c->mode.max_res, c->mode.display, chmode_row_channels(cur)) ||
                                            nvr_boot_play_pending(c->mode.play_n));
    cJSON_AddNumberToObject(o, "video_mb", mb->video_kb / 1024);
    /* no engine (a SigmaStar's): the rows are the channels and the decoders' memory */
    cJSON_AddBoolToObject(o, "analytics", mb->analytics);
    if (mb->max_decoders > 0) cJSON_AddNumberToObject(o, "decoders_max", mb->max_decoders);
    /* no decoder at all (Xiongmai's so far): no row decodes anything */
    cJSON_AddBoolToObject(o, "decoder", mb->max_decoders >= 0);
    /* the board's figures measured, or estimated from the SDK's sizing */
    cJSON_AddBoolToObject(o, "measured", mb->measured);
    nvr_res_t cls[NVR_RES_N];
    int nc = nvr_classes(mb, cls, NVR_RES_N);
    cJSON *a = cJSON_AddArrayToObject(o, "resolutions");
    for (int i = 0; i < nc; ++i) {
        cJSON *x = cJSON_CreateObject();
        cJSON_AddStringToObject(x, "key", nvr_res_key(cls[i]));
        cJSON_AddStringToObject(x, "name", nvr_res_name(cls[i]));
        cJSON_AddNumberToObject(x, "width", nvr_res_w(cls[i]));
        cJSON_AddNumberToObject(x, "height", nvr_res_h(cls[i]));
        cJSON_AddItemToArray(a, x);
    }
    a = cJSON_AddArrayToObject(o, "displays");
    for (int i = HAL_DISP_LIVE; i <= HAL_DISP_NONE; ++i) {
        cJSON *x = cJSON_CreateObject();
        cJSON_AddStringToObject(x, "key", nvr_disp_key(i));
        cJSON_AddStringToObject(x, "name", nvr_disp_name(i));
        cJSON_AddItemToArray(a, x);
    }
    a = cJSON_AddArrayToObject(o, "kinds");
    for (int k = 0; k < NVR_KINDS; ++k) {
        cJSON *x = cJSON_CreateObject();
        cJSON_AddStringToObject(x, "key", nvr_kind_key(k));
        cJSON_AddStringToObject(x, "name", nvr_kind_name(k));
        cJSON_AddItemToArray(a, x);
    }
    nvr_res_t r = nvr_res_parse(res_q && *res_q ? res_q : c->mode.max_res);
    if (r == NVR_RES_NONE) r = nvr_res_default(mb);
    int dp = nvr_disp_parse(disp_q && *disp_q ? disp_q : disp_now);
    if (dp < 0) dp = HAL_DISP_LIVE;
    cJSON_AddStringToObject(o, "table_max_res", nvr_res_key(r));
    cJSON_AddStringToObject(o, "table_display", nvr_disp_key(dp));
    /* the playback laid out for: in force, the table's */
    cJSON_AddNumberToObject(o, "playback", c->mode.play_n);
    int pn = play_q > 0 ? play_q : c->mode.play_n > 0 ? c->mode.play_n : 1;
    nvr_models_t m;
    nvr_models_find(&m);
    hal_det_caps_t dc;
    hal_det_caps(&dc);
    if (dc.kinds) {
        m.det_us = dc.look_us[0];
        if (dc.kinds & HAL_DET_PLATE) m.plate_us = dc.look_us[3];
        if (dc.kinds & HAL_DET_FACE) m.face_us = dc.look_us[4];
    }
    int cap = b->channels_max > 0 && b->channels_max < CHANNEL_MAX ? b->channels_max : CHANNEL_MAX;
    int counts[8], n = nvr_counts(cap, counts, 8);
    int same = !strcmp(nvr_res_key(r), c->mode.max_res) && !strcmp(nvr_disp_key(dp), disp_now);
    /* the counts offered: those some row fits at this size and display */
    int pc[16], npc = nvr_play_offered(mb, &m, counts, n, r, dp, pc, 16);
    a = cJSON_AddArrayToObject(o, "playbacks");
    for (int i = 0; i < npc; ++i) cJSON_AddItemToArray(a, cJSON_CreateNumber(pc[i]));
    if (npc && pn > pc[npc - 1]) pn = pc[npc - 1];
    cJSON_AddNumberToObject(o, "table_playback", pn);
    a = cJSON_AddArrayToObject(o, "rows");
    for (int i = 0; i < n; ++i) {
        chmode_row_t cr = { 0, HAL_FMT_NONE, counts[i], HAL_FMT_NONE };
        char id[CHMODE_ID_MAX];
        chmode_row_id(&cr, id, sizeof id);
        nvr_row_t nr;
        nvr_row_play(mb, &m, counts[i], r, dp, pn < counts[i] ? pn : counts[i], &nr);
        cJSON *x = cJSON_CreateObject();
        cJSON_AddStringToObject(x, "id", id);
        cJSON_AddNumberToObject(x, "channels", counts[i]);
        cJSON_AddBoolToObject(x, "current", same && chmode_row_eq(&cr, cur));
        cJSON_AddBoolToObject(x, "channels_in_force", chmode_row_eq(&cr, cur));
        cJSON_AddBoolToObject(x, "fits", nr.fits);
        if (!nr.fits) cJSON_AddStringToObject(x, "why", nr.why);
        cJSON_AddNumberToObject(x, "decoders_mb", nvr_dec_kb(&nr) / 1024);
        if (nr.fits && nr.note[0]) cJSON_AddStringToObject(x, "decoders_note", nr.note);
        if (nr.fits && nr.rate_note[0]) cJSON_AddStringToObject(x, "rate_note", nr.rate_note);
        if (nr.fits && nr.play_note[0]) cJSON_AddStringToObject(x, "playback_note", nr.play_note);
        /* the cameras that play at once from their sub-streams in this row */
        if (nr.fits) cJSON_AddNumberToObject(x, "sub_playback", nr.play_subs);
        if (mb->dec_busy_pct || mb->pipe_jobs_s || mb->scl_mpx_s || mb->dec_slots) {
            cJSON *rt = cJSON_AddObjectToObject(x, "rates");
            cJSON_AddNumberToObject(rt, "decoder_busy_pct", nr.busy_pct);
            cJSON_AddNumberToObject(rt, "jobs_s", nr.jobs_s);
            cJSON_AddNumberToObject(rt, "scaler_mpx_s", nr.scl_mpx);
            cJSON_AddNumberToObject(rt, "decoders", nr.slots);
        }
        cJSON_AddNumberToObject(x, "analytics_mb", nr.left_kb / 1024);
        cJSON_AddNumberToObject(x, "analysed", nr.analysed);
        cJSON_AddNumberToObject(x, "look_ms", nr.look_ms);
        cJSON *k = cJSON_AddObjectToObject(x, "kinds");
        for (int j = 0; j < NVR_KINDS; ++j) {
            cJSON *y = cJSON_AddObjectToObject(k, nvr_kind_key(j));
            cJSON_AddBoolToObject(y, "fits", nr.kind[j].fits);
            if (nr.kind[j].need_kb) cJSON_AddNumberToObject(y, "need_mb", (nr.kind[j].need_kb + 1023) / 1024);
            if (!nr.kind[j].fits) cJSON_AddStringToObject(y, "why", nr.kind[j].why);
        }
        cJSON_AddItemToArray(a, x);
    }
}

static int mode_get(struct mg_connection *conn)
{
    const hal_mode_budget_t *b = mode_budget();
    unsigned total = 0, os = 0;
    mgmt_mode_mem(&total, &os);
    vigil_config_t *c = malloc(sizeof *c);
    chmode_row_t *rows = malloc(CHMODE_ROWS_MAX * sizeof *rows);
    cJSON *d = cJSON_CreateObject();
    if (!c || !rows || !d) {
        free(c);
        free(rows);
        cJSON_Delete(d);
        return send_error(conn, 500, "out of memory", NULL);
    }
    config_get(c);
    chmode_row_t cur;
    char why[160] = "";
    int rc = config_mode_row(c, b, total, &cur, why, sizeof why);
    cJSON *o = cJSON_AddObjectToObject(d, "current");
    mode_fields(b, o, &cur);
    cJSON_AddBoolToObject(o, "chosen", rc == 1);
    if (rc < 0) cJSON_AddStringToObject(o, "refused", why);     /* the file's mode does not fit here */
    o = cJSON_AddObjectToObject(d, "platform");
    cJSON_AddNumberToObject(o, "analog_inputs", b->analog_inputs);
    cJSON_AddItemToObject(o, "analog_formats", fmt_list(b->analog_fmts));
    cJSON_AddItemToObject(o, "ip_formats", fmt_list(b->ip_fmts));
    cJSON_AddBoolToObject(o, "mixed", b->mixed);
    cJSON_AddNumberToObject(o, "channels_max", b->channels_max);
    cJSON_AddBoolToObject(o, "memory_split", b->split);
    cJSON_AddBoolToObject(o, "reboots", sys_managed());
    cJSON_AddNumberToObject(o, "memory_mb", total ? total : b->mem_mb);
    cJSON_AddNumberToObject(o, "linux_mb", os);
    chmode_zero_t zw;
    int zon = zero_stream_wanted(&zw);
    unsigned now_mmz = b->split && total > os && os ? total - os : 0;
    if (now_mmz) cJSON_AddNumberToObject(o, "media_mb", now_mmz);
    /* The split vigild set by itself at start (mode.auto_split). */
    mgmt_auto_t au;
    mgmt_mode_auto_status(&au);
    if (mgmt_auto_state_key(au.state)) {
        cJSON *x = cJSON_AddObjectToObject(d, "auto_split");
        cJSON_AddStringToObject(x, "state", mgmt_auto_state_key(au.state));
        if (au.linux_mb) {
            cJSON_AddNumberToObject(x, "linux_mb", au.linux_mb);
            cJSON_AddNumberToObject(x, "media_mb", au.media_mb);
            cJSON_AddNumberToObject(x, "booted_linux_mb", au.now_linux_mb);
        }
        if (au.mode[0]) cJSON_AddStringToObject(x, "mode", au.mode);
        if (au.msg[0]) cJSON_AddStringToObject(x, "message", au.msg);
    }
    if (zon) {
        /* The stream is on: the split in force may be short of the mode
         * with it, which applying the mode again puts right. */
        cJSON *z = cJSON_AddObjectToObject(d, "zero_stream");
        cJSON_AddNumberToObject(z, "width", zw.w);
        cJSON_AddNumberToObject(z, "height", zw.h);
        cJSON_AddNumberToObject(z, "fps", zw.fps);
        unsigned rm = 0, ro = 0;
        char zwhy[200] = "";
        int room = chmode_zero_room(b, &cur, total, now_mmz, &zw, &rm, &ro, zwhy, sizeof zwhy);
        cJSON_AddBoolToObject(z, "fits", room == 0);
        if (room == 1) {
            cJSON *n = cJSON_AddObjectToObject(z, "split_needed");
            cJSON_AddNumberToObject(n, "media_mb", rm);
            cJSON_AddNumberToObject(n, "linux_mb", ro);
        }
        if (room) cJSON_AddStringToObject(z, "why", zwhy);
    }
    {
        /* An NVR split by its table: what the mode, the stream and the
         * connected cameras need against the split in force. */
        const hal_mem_budget_t *mb = hal_mem_budget();
        unsigned cams = mgmt_mode_cams_mb(b, mb, &cur, c->mode.max_res, c->mode.display, c->mode.play_n);
        mgmt_mode_need_t need;
        if (mgmt_mode_need(b, mb, &cur, &c->mode, zon ? &zw : NULL, cams, &need) == 0) {
            cJSON *x = cJSON_AddObjectToObject(d, "video_memory");
            cJSON_AddNumberToObject(x, "needed_mb", need.need_mb);
            cJSON_AddNumberToObject(x, "set_mb", need.now_mb);
            cJSON_AddNumberToObject(x, "cameras_mb", cams);
            cJSON_AddBoolToObject(x, "short", need.is_short);
            if (need.helps) {
                cJSON *n = cJSON_AddObjectToObject(x, "split_needed");
                cJSON_AddNumberToObject(n, "media_mb", need.mmz_mb);
                cJSON_AddNumberToObject(n, "linux_mb", need.os_mb);
            }
        }
    }
    {
        const struct mg_request_info *ri = mg_get_request_info(conn);
        char rq[8] = "", dq[8] = "", pq[8] = "";
        if (ri && ri->query_string) {
            mg_get_var(ri->query_string, strlen(ri->query_string), "max_res", rq, sizeof rq);
            mg_get_var(ri->query_string, strlen(ri->query_string), "display", dq, sizeof dq);
            mg_get_var(ri->query_string, strlen(ri->query_string), "playback", pq, sizeof pq);
        }
        mode_nvr(d, b, c, &cur, rq, dq, pq[0] ? atoi(pq) : 0);
    }
    int n = chmode_catalogue(b, total, CHANNEL_MAX, rows, CHMODE_ROWS_MAX);
    cJSON *a = cJSON_AddArrayToObject(d, "modes");
    for (int i = 0; i < n; ++i) {
        cJSON *m = cJSON_CreateObject();
        mode_fields(b, m, &rows[i]);
        cJSON_AddBoolToObject(m, "verified", chmode_verified(b, &rows[i]));
        cJSON_AddBoolToObject(m, "current", chmode_row_eq(&rows[i], &cur));
        unsigned mmz = 0, lin = 0;
        if (zon) {
            /* The zero channel's stream is on: does this row leave it room? */
            char zwhy[160] = "";
            int fits = chmode_check_zero(b, &rows[i], total, CHANNEL_MAX, &zw, zwhy, sizeof zwhy) == 0;
            cJSON_AddBoolToObject(m, "zero_stream", fits);
            if (!fits) cJSON_AddStringToObject(m, "zero_stream_why", zwhy);
        }
        if (b->split && mgmt_mode_split(b, hal_mem_budget(), &rows[i], c->mode.max_res, c->mode.display, c->mode.play_n,
                                        total, zon ? &zw : NULL,
                                        mgmt_mode_cams_mb(b, hal_mem_budget(), &rows[i], c->mode.max_res, c->mode.display,
                                                          c->mode.play_n),
                                        &mmz, &lin, NULL) == 0) {
            cJSON_AddNumberToObject(m, "media_mb", mmz);
            cJSON_AddNumberToObject(m, "linux_mb", lin);
            /* The mode in force applied again would change the split. */
            if (chmode_row_eq(&rows[i], &cur) && now_mmz) cJSON_AddBoolToObject(m, "split_changes", mmz != now_mmz);
        }
        cJSON_AddItemToArray(a, m);
    }
    free(rows);
    free(c);
    return send_json(conn, 200, d);
}

/* PUT {"id": "4x720p+2xip1080p"} (or analog, analog_format, ip, ip_format);
 * "dry_run": true answers what it would do and changes nothing. */
/* A field of a mode request, checked as it is given: a count a whole
 * number in 0..max, a format one of chmode's keys or "". Absent: `dflt`.
 * 0, or -1 with the reason in `why`. */
static int mode_count(const cJSON *doc, const char *k, int max, int *out, char *why, size_t cap)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(doc, k);
    *out = 0;
    if (!v) return 0;
    if (!cJSON_IsNumber(v) || v->valuedouble != (double)(int)v->valuedouble || v->valuedouble < 0 ||
        v->valuedouble > max) {
        snprintf(why, cap, "a whole number, 0..%d", max);
        return -1;
    }
    *out = (int)v->valuedouble;
    return 0;
}

static int mode_fmt(const cJSON *doc, const char *k, hal_fmt_t *out, char *why, size_t cap)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(doc, k);
    *out = HAL_FMT_NONE;
    if (!v) return 0;
    if (!cJSON_IsString(v) || (v->valuestring[0] && (*out = chmode_fmt_parse(v->valuestring)) == HAL_FMT_NONE)) {
        snprintf(why, cap, "one of d1, 720n, 960h, 720p, 1080n, 3mn, 4mn, 1080p, 5mn, 3mp, 4mp, 5mp, or \"\"");
        return -1;
    }
    return 0;
}

static int mode_put(struct mg_connection *conn)
{
    cJSON *doc = body_json(conn);
    if (!doc) return 400;
    /* What would reboot the recorder is taken only as it is meant: a
     * field of the wrong type or out of range is refused, not read as its
     * default (a dry_run of "yes" is no dry run of false). */
    chmode_row_t row = { 0 };
    char why[120] = "";
    const char *bad = NULL;
    const cJSON *jid = cJSON_GetObjectItemCaseSensitive(doc, "id");
    const cJSON *jdry = cJSON_GetObjectItemCaseSensitive(doc, "dry_run");
    if (jdry && !cJSON_IsBool(jdry)) {
        bad = "dry_run";
        snprintf(why, sizeof why, "true or false");
    } else if (jid) {
        if (!cJSON_IsString(jid) || chmode_row_parse(jid->valuestring, &row) < 0) {
            bad = "id";
            snprintf(why, sizeof why, "a mode's id: 4x720p, 4x960h+2xip1080p, 8xip");
        }
    } else if (!has(doc, "analog") && !has(doc, "ip")) {
        bad = "id";
        snprintf(why, sizeof why, "a mode: its id, or analog, analog_format, ip, ip_format");
    } else if (mode_count(doc, "analog", CHANNEL_MAX, &row.analog, why, sizeof why) < 0) {
        bad = "analog";
    } else if (mode_fmt(doc, "analog_format", &row.afmt, why, sizeof why) < 0) {
        bad = "analog_format";
    } else if (mode_count(doc, "ip", 64, &row.ip, why, sizeof why) < 0) {
        bad = "ip";
    } else if (mode_fmt(doc, "ip_format", &row.ipfmt, why, sizeof why) < 0) {
        bad = "ip_format";
    }
    /* an NVR's trade: the largest picture and the local display (absent: kept) */
    char res[8] = "", disp[8] = "";
    int has_res = 0, has_disp = 0, play = 0;
    const cJSON *jr = cJSON_GetObjectItemCaseSensitive(doc, "max_res"), *jd = cJSON_GetObjectItemCaseSensitive(doc, "display");
    const cJSON *jp = cJSON_GetObjectItemCaseSensitive(doc, "playback");
    if (jp) {
        if (!cJSON_IsNumber(jp) || jp->valuedouble != (int)jp->valuedouble || jp->valueint < 1 ||
            jp->valueint > CHANNEL_MAX) {
            bad = "playback";
            snprintf(why, sizeof why, "the cameras at once from their main streams: 1 to %d", CHANNEL_MAX);
        } else {
            play = jp->valueint;
        }
    }
    if (!bad && jr) {
        if (!cJSON_IsString(jr) || (jr->valuestring[0] && nvr_res_parse(jr->valuestring) == NVR_RES_NONE)) {
            bad = "max_res";
            snprintf(why, sizeof why, "2mp, 4mp, 5mp, 8mp, 12mp or \"\"");
        } else {
            /* as the file's enum has it (the parse takes any case) */
            snprintf(res, sizeof res, "%s", jr->valuestring[0] ? nvr_res_key(nvr_res_parse(jr->valuestring)) : "");
            has_res = 1;
        }
    }
    if (!bad && jd) {
        if (!cJSON_IsString(jd) || nvr_disp_parse(jd->valuestring) < 0) {
            bad = "display";
            snprintf(why, sizeof why, "live, menus or none");
        } else {
            snprintf(disp, sizeof disp, "%s", nvr_disp_key(nvr_disp_parse(jd->valuestring)));
            has_disp = 1;
        }
    }
    int dry = cJSON_IsTrue(jdry);
    cJSON_Delete(doc);
    if (bad) return bad_request(conn, bad, why);
    const hal_mode_budget_t *b = mode_budget();
    char err[240] = "";
    chmode_plan_t plan;
    unsigned mmz = 0, os = 0;
    hal_mem_budget_t most;
    const hal_mem_budget_t *mb = mgmt_mode_mem_budget(b, hal_mem_budget(), &most);
    int rc = mgmt_mode_preview_nvr(b, mb, &row, has_res ? res : NULL, has_disp ? disp : NULL, play, &plan, &mmz, &os, err,
                                   sizeof err);
    if (rc != MGMT_OK) return answer(conn, rc, "id", err);
    vigil_config_t *c = malloc(sizeof *c);
    if (!c) return send_error(conn, 500, "out of memory", NULL);
    config_get(c);
    cJSON *d = cJSON_CreateObject();
    cJSON *o = cJSON_AddObjectToObject(d, "mode");
    mode_fields(b, o, &row);
    cJSON *mv = cJSON_AddArrayToObject(d, "moved");
    for (int i = 0; i < plan.n_old; ++i) {
        int to = plan.new_of_old[i];
        if (to < 0 || to == i || !c->cameras[i].addr.protocol[0] || cam_is(&c->cameras[i].addr, "capture")) continue;
        cJSON *x = cJSON_CreateObject();
        cJSON_AddNumberToObject(x, "from", i + 1);
        cJSON_AddNumberToObject(x, "to", to + 1);
        cJSON_AddStringToObject(x, "name", c->cameras[i].name);
        cJSON_AddItemToArray(mv, x);
    }
    cJSON *dr = cJSON_AddArrayToObject(d, "dropped");
    for (int i = 0; i < plan.n_dropped; ++i) {
        cJSON *x = cJSON_CreateObject();
        cJSON_AddNumberToObject(x, "camera", plan.dropped[i] + 1);
        cJSON_AddStringToObject(x, "name", c->cameras[plan.dropped[i]].name);
        cJSON_AddItemToArray(dr, x);
    }
    free(c);
    if (mmz) cJSON_AddNumberToObject(d, "media_mb", mmz);
    if (os) cJSON_AddNumberToObject(d, "linux_mb", os);
    if (mb && !row.analog) {
        vigil_config_t *cc = malloc(sizeof *cc);
        if (cc) {
            config_get(cc);
            nvr_res_t r = nvr_res_parse(has_res ? res : cc->mode.max_res);
            int dp = nvr_disp_parse(has_disp ? disp : cc->mode.display[0] ? cc->mode.display : "live");
            nvr_models_t nm;
            nvr_models_find(&nm);
            nvr_row_t nr;
            nvr_row(mb, &nm, chmode_row_channels(&row), r, dp < 0 ? HAL_DISP_LIVE : dp, &nr);
            cJSON_AddStringToObject(o, "max_res", nvr_res_key(r));
            cJSON_AddStringToObject(o, "display", nvr_disp_key(dp < 0 ? HAL_DISP_LIVE : dp));
            cJSON_AddNumberToObject(d, "decoders_mb", nvr_dec_kb(&nr) / 1024);
            cJSON_AddNumberToObject(d, "analytics_mb", nr.left_kb / 1024);
            free(cc);
        }
    }
    if (dry) {
        /* the trade's own checks too: what Apply would refuse */
        vigil_config_t *cc = malloc(sizeof *cc);
        char nerr[160] = "";
        int bad_nvr = 0;
        if (!cc) {
            cJSON_Delete(d);
            return answer(conn, MGMT_EFAIL, "id", "out of memory");
        }
        config_get(cc);
        bad_nvr = mgmt_mode_check_nvr_play(mb, &row, has_res ? res : NULL, has_disp ? disp : NULL, play,
                                           cc->mode.max_res, cc->mode.display, cc->mode.play_n, nerr,
                                           sizeof nerr) < 0;
        free(cc);
        if (bad_nvr) {
            cJSON_Delete(d);
            return answer(conn, MGMT_EINVAL, "id", nerr);
        }
        return send_json(conn, 200, d);
    }
    rc = mgmt_mode_apply_nvr_play(b, mb, &row, has_res ? res : NULL, has_disp ? disp : NULL, play,
                                  api_request_user(), err, sizeof err);
    if (rc != MGMT_OK) {
        cJSON_Delete(d);
        return answer(conn, rc, "id", err);
    }
    cJSON_AddBoolToObject(d, "rebooting", sys_managed());
    if (err[0]) cJSON_AddStringToObject(d, "message", err);
    return send_json(conn, 200, d);
}

/* ---- the zero channel's stream: GET /api/v1/system/zero_stream -------------------------- */

/* GET /api/v1/system/stats: Operation -> Status's samples (api_set_stats). */
static int (*g_stats_fill)(cJSON *doc);
void api_set_stats(int (*fill)(struct cJSON *doc)) { g_stats_fill = fill; }

static int stats_get(struct mg_connection *conn, const char *m)
{
    if (strcmp(m, "GET") != 0) return send_error(conn, 405, "GET only", NULL);
    cJSON *d = cJSON_CreateObject();
    if (!d) return send_error(conn, 500, "out of memory", NULL);
    if (!g_stats_fill || g_stats_fill(d) < 0) {
        cJSON_Delete(d);
        return send_error(conn, 503, "no samples yet", NULL);
    }
    return send_json(conn, 200, d);
}

static int zero_stream_get(struct mg_connection *conn, const char *m)
{
    if (!get(m)) return method_not_allowed(conn, "GET, HEAD");
    zs_status_t st;
    zero_stream_status(&st);
    cJSON *d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "state", zs_state_name(st.state));
    if (st.why[0]) cJSON_AddStringToObject(d, "why", st.why);
    if (st.state == ZS_RUNNING) {
        cJSON_AddStringToObject(d, "codec", st.codec == VG_CODEC_H265 ? "h265" : st.codec == VG_CODEC_MJPEG ? "mjpeg" : "h264");
        cJSON_AddNumberToObject(d, "width", st.w);
        cJSON_AddNumberToObject(d, "height", st.h);
        cJSON_AddNumberToObject(d, "fps", st.fps);
        cJSON_AddNumberToObject(d, "kbps", st.kbps);
        cJSON_AddNumberToObject(d, "frames", (double)st.frames);
        cJSON_AddNumberToObject(d, "bytes", (double)st.bytes);
        cJSON_AddNumberToObject(d, "fps_now", (int)(st.fps_now * 10 + 0.5) / 10.0);
        cJSON_AddNumberToObject(d, "kbps_now", (int)(st.kbps_now + 0.5));
        cJSON_AddNumberToObject(d, "clients", st.clients);
        cJSON_AddStringToObject(d, "rtsp", "/ch0");
    }
    return send_json(conn, 200, d);
}

static int mode_req(struct mg_connection *conn, const char *m)
{
    if (get(m)) return mode_get(conn);
    if (is(m, "PUT")) return mode_put(conn);
    return method_not_allowed(conn, "GET, HEAD, PUT");
}

/* ---- the output: /api/v1/system/display (docs/api.md) ------------------------------------ */

/* As the screen's Display > Output: a new mode is tried, not saved, and
 * kept within DISP_KEEP_S or it goes back by itself (the app's timer, on
 * the main thread: a client that goes away cannot leave it saved). */
#define DISP_KEEP_S 15

static const api_display_ops_t *g_disp;

void api_set_display(const api_display_ops_t *ops) { g_disp = ops; }

static cJSON *disp_json(const api_display_t *d)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "in_use", d->in_use);
    cJSON_AddStringToObject(o, "auto", d->auto_mode);
    cJSON_AddBoolToObject(o, "monitor", d->monitor);
    if (d->trying[0]) {
        cJSON *t = cJSON_AddObjectToObject(o, "trying");
        cJSON_AddStringToObject(t, "output", d->trying);
        cJSON_AddStringToObject(t, "back_to", d->old);
        cJSON_AddNumberToObject(t, "left_s", d->left_s);
    } else cJSON_AddNullToObject(o, "trying");
    return o;
}

/* display.output saved as `out`, the rest of the section as it is. */
static int disp_save(struct mg_connection *conn, const char *out)
{
    char *cur = config_get_json("display", 0);
    cJSON *d = cur ? cJSON_Parse(cur) : NULL;
    free(cur);
    if (!cJSON_IsObject(d)) {
        cJSON_Delete(d);
        return send_error(conn, 500, "the display settings cannot be read", NULL);
    }
    cJSON_DeleteItemFromObjectCaseSensitive(d, "output");
    cJSON_AddStringToObject(d, "output", out);
    char *t = cJSON_PrintUnformatted(d);
    cJSON_Delete(d);
    schema_errors_t e = { 0 };
    config_rc_t rc = t ? config_put_json("display", t, strlen(t), &e) : CONFIG_EIO;
    free(t);
    if (rc == CONFIG_EINVAL) return send_error(conn, 400, "invalid display.output", &e);
    if (rc != CONFIG_OK && rc != CONFIG_EUNSYNCED) return send_error(conn, 500, "not saved", &e);
    return 0;
}

static int display_req(struct mg_connection *conn, const char *uri, const char *m)
{
    if (!g_disp) return send_error(conn, 503, "this vigild has no display output", NULL);
    const char *sub = uri + strlen("/api/v1/system/display");
    api_display_t d;
    if (!*sub) {
        if (!get(m)) return method_not_allowed(conn, "GET, HEAD");
        if (g_disp->info(&d) < 0) return send_error(conn, 503, "the display did not answer", NULL);
        return send_json(conn, 200, disp_json(&d));
    }
    if (!is(m, "POST")) return method_not_allowed(conn, "POST");
    char out[24] = "";
    if (!strcmp(sub, "/try")) {
        cJSON *doc = body_json(conn);
        if (!doc) return 400;
        const cJSON *jo = cJSON_GetObjectItemCaseSensitive(doc, "output");
        unsigned w, h, hz;
        int ok = cJSON_IsString(jo) && config_output_mode(jo->valuestring, &w, &h, &hz) == 0;
        if (ok) snprintf(out, sizeof out, "%s", jo->valuestring);
        cJSON_Delete(doc);
        if (!ok) {
            schema_errors_t e = { 0 };
            schema_error(&e, "output", "\"auto\" or one of platform.display_modes");
            return send_error(conn, 400, "invalid output", &e);
        }
        int status = 400;
        char err[160] = "";
        int rc = g_disp->try_mode(out, DISP_KEEP_S, &status, err, sizeof err);
        if (rc < 0) return send_error(conn, status, err[0] ? err : "the output did not take it", NULL);
        if (rc == 1) {
            /* nothing to look at: saved at once, as the screen does */
            int r = disp_save(conn, out);
            if (r) return r;
        }
        g_disp->info(&d);
        cJSON *o = disp_json(&d);
        cJSON_AddStringToObject(o, "state", rc == 1 ? "saved" : "trying");
        return send_json(conn, 200, o);
    }
    if (!strcmp(sub, "/keep")) {
        if (g_disp->keep(out, sizeof out) < 0)
            return send_error(conn, 409, "no resolution is being tried: it went back already", NULL);
        int r = disp_save(conn, out);
        if (r) return r;
        g_disp->info(&d);
        cJSON *o = disp_json(&d);
        cJSON_AddStringToObject(o, "state", "kept");
        return send_json(conn, 200, o);
    }
    if (!strcmp(sub, "/undo")) {
        if (g_disp->undo() < 0) return send_error(conn, 409, "no resolution is being tried", NULL);
        g_disp->info(&d);
        cJSON *o = disp_json(&d);
        cJSON_AddStringToObject(o, "state", "back");
        return send_json(conn, 200, o);
    }
    return 0;
}

int api_mgmt_request(struct mg_connection *conn, const char *uri, const char *m)
{
    if (!strncmp(uri, "/api/v1/system/display", 22) && (!uri[22] || uri[22] == '/')) return display_req(conn, uri, m);
    if (!strcmp(uri, "/api/v1/system/mode")) return mode_req(conn, m);
    if (!strcmp(uri, "/api/v1/system/zero_stream")) return zero_stream_get(conn, m);
    if (!strcmp(uri, "/api/v1/system/stats")) return stats_get(conn, m);
    if (!strncmp(uri, "/api/v1/system/firmware", 23) && (!uri[23] || uri[23] == '/')) return api_fw_request(conn, uri, m);
    if (!strcmp(uri, "/api/v1/network/ethernet")) return ethernet(conn, m);
    if (!strcmp(uri, "/api/v1/network/ethernet/confirm") || !strcmp(uri, "/api/v1/network/ethernet/revert")) {
        if (!is(m, "POST")) return method_not_allowed(conn, "POST");
        int rc = strstr(uri, "confirm") ? mgmt_net_confirm() : mgmt_net_revert();
        if (rc < 0) return send_error(conn, 409, "no network change is waiting for a confirmation", NULL);
        return answer(conn, MGMT_OK, NULL, NULL);
    }
    if (!strncmp(uri, "/api/v1/network/interfaces", 26) && (!uri[26] || uri[26] == '/')) return interfaces(conn, uri, m);
    if (!strcmp(uri, "/api/v1/network/aliases")) return aliases(conn, m);
    if (!strcmp(uri, "/api/v1/network/wifi")) return wifi(conn, m);
    if (!strcmp(uri, "/api/v1/network/wifi/scan")) return wifi_scan_req(conn, m);
    if (!strcmp(uri, "/api/v1/network/lte")) return lte(conn, m);
    if (!strcmp(uri, "/api/v1/network/ports")) return ports_state(conn, m);
    if (!strcmp(uri, "/api/v1/network/services")) return services(conn, m);
    if (!strcmp(uri, "/api/v1/network/lldp")) return lldp(conn, m);
    if (!strcmp(uri, "/api/v1/network/ddns/update") || !strcmp(uri, "/api/v1/network/smtp/test") ||
        !strcmp(uri, "/api/v1/network/telegram/test")) {
        if (!is(m, "POST")) return method_not_allowed(conn, "POST");
        return answer(conn, strstr(uri, "ddns") ? mgmt_ddns_update() : strstr(uri, "telegram") ? mgmt_telegram_test()
                                                                                              : mgmt_smtp_test(),
                      NULL, "busy");
    }
    if (!strncmp(uri, "/api/v1/network/hooks/", 22) && strlen(uri) > 27 && !strcmp(uri + strlen(uri) - 5, "/test")) {
        if (!is(m, "POST")) return method_not_allowed(conn, "POST");
        char name[32];
        size_t n = strlen(uri) - 22 - 5;
        if (n >= sizeof name) return send_error(conn, 404, "no such webhook", NULL);
        memcpy(name, uri + 22, n);
        name[n] = 0;
        vigil_config_t *c = malloc(sizeof *c);
        if (!c) return send_error(conn, 500, "out of memory", NULL);
        config_get(c);
        int k = 0;
        while (k < c->n_hooks && strcmp(c->hooks[k].name, name)) ++k;
        int found = k < c->n_hooks;
        free(c);
        if (!found) return send_error(conn, 404, "no such webhook", NULL);
        return answer(conn, mgmt_hook_test(name), NULL, "busy");
    }
    if (!strcmp(uri, "/api/v1/system/time")) return system_time(conn, m);
    if (!strcmp(uri, "/api/v1/system/time/sync")) {
        if (!is(m, "POST")) return method_not_allowed(conn, "POST");
        return answer(conn, mgmt_ntp_sync(), NULL, "busy");
    }
    if (!strcmp(uri, "/api/v1/system/zones")) return zones(conn, m);
    if (!strcmp(uri, "/api/v1/system/hostname")) return hostname(conn, m);
    if (!strcmp(uri, "/api/v1/system/maintenance")) return maintenance(conn, m);
    if (!strcmp(uri, "/api/v1/system/reboot") || !strcmp(uri, "/api/v1/system/shutdown")) {
        if (!is(m, "POST")) return method_not_allowed(conn, "POST");
        /* Answered first; the main loop then stops vigild cleanly
         * (recordings closed) and reboots or powers off. */
        return answer(conn, mgmt_power_request(strstr(uri, "reboot") ? MGMT_POWER_REBOOT : MGMT_POWER_OFF),
                      NULL, NULL);
    }
    if (!strcmp(uri, "/api/v1/disks")) return disks(conn, m);
    if (!strncmp(uri, "/api/v1/disks/", 14)) return disk_action(conn, m, uri + 14);
    if (!strncmp(uri, "/api/v1/storage/nas", 19) && (!uri[19] || (uri[19] == '/' && uri[20])))
        return nas(conn, m, uri + 19);
    if (!strncmp(uri, "/api/v1/storage/scan", 20) && (!uri[20] || uri[20] == '/')) return scan_req(conn, m, uri + 20);
    if (!strncmp(uri, "/api/v1/storage/raid", 20) && (!uri[20] || uri[20] == '/')) return raid_req(conn, m, uri + 20);
    if (!strncmp(uri, "/api/v1/jobs/", 13)) return job(conn, m, uri + 13);
    return 0;
}
