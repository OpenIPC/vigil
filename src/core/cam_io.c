/* SPDX-License-Identifier: GPL-3.0-or-later */
/* cam_io.c — what a camera says it reports, and its alarm outputs
 * (cam_io.h): the wire of each protocol (pure), the calls, the worker and
 * the channels' answers. */
#define _DEFAULT_SOURCE
#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "cJSON.h"
#include "cam_io.h"
#include "config.h"
#include "dahua_ctl.h"
#include "detect.h"
#include "disc_ops.h"
#include "disc_proto.h"
#include "discovery.h"
#include "hik_isapi.h"
#include "log.h"
#include "netip_ctl.h"
#include "netip_proto.h"
#include "onvif_events.h"
#include "onvif_proto.h"
#include "vg_thread.h"
#include "vg_wait.h"

#define CALL_MS   5000
#define RELAYS    ALARM_OUTS_MAX

const char *cio_state_name(int s)
{
    static const char *const n[] = { "unknown", "busy", "known", "none", "error" };
    return s >= 0 && s < (int)(sizeof n / sizeof n[0]) ? n[s] : "error";
}

/* ---- the wire ------------------------------------------------------------------------------ */

static const cJSON *item(const cJSON *o, const char *k) { return o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL; }

/* A flag or a count: 1 yes, 0 no, -1 not said. */
static int yes(const cJSON *v)
{
    if (!v) return -1;
    if (cJSON_IsBool(v)) return cJSON_IsTrue(v);
    if (cJSON_IsNumber(v)) return v->valueint != 0;
    if (cJSON_IsString(v)) return !strcasecmp(v->valuestring, "true") || atoi(v->valuestring) != 0;
    return -1;
}

static int count(const cJSON *v)
{
    if (cJSON_IsNumber(v)) return v->valueint < 0 ? 0 : v->valueint;
    if (cJSON_IsString(v)) return atoi(v->valuestring);
    return -1;
}

/* Kind `bits` said yes (1), no (0) or not at all (-1). */
static void say(cio_caps_t *c, unsigned bits, int v)
{
    if (v < 0) return;
    c->said |= bits;
    if (v) c->events |= bits;
}

void cio_netip_parse(const cJSON *sysfn, const cJSON *sysinfo, cio_caps_t *c)
{
    c->inputs = c->outputs = -1;
    const cJSON *fn = item(sysfn, "AlarmFunction");
    if (!fn) fn = sysfn;
    static const struct { const char *key; unsigned bits; } k[] = {
        { "MotionDetect", CH_EV_MOTION }, { "BlindDetect", CH_EV_TAMPER }, { "LossDetect", CH_EV_VIDEO_LOSS },
        { "HumanDection", CH_EV_HUMAN }, { "HumanPedDetection", CH_EV_HUMAN }, { "HumanDetection", CH_EV_HUMAN },
        { "PEAInHumanPed", CH_EV_LINE | CH_EV_INTRUSION }, { "FaceDetect", CH_EV_FACE },    /* as cameras say it */
        { "FaceDetection", CH_EV_FACE },
        { "CarShapeDetection", CH_EV_VEHICLE },
    };
    for (size_t i = 0; fn && i < sizeof k / sizeof k[0]; ++i) say(c, k[i].bits, yes(item(fn, k[i].key)));
    int in = count(item(sysinfo, "AlarmInChannel")), out = count(item(sysinfo, "AlarmOutChannel"));
    if (in >= 0) {
        c->inputs = in;
        say(c, CH_EV_ALARM_IN, in > 0);
    }
    if (out >= 0) c->outputs = out;
}

/* AlarmOutType's words: the "DVR interface protocol"'s and the
 * "configuration exchange format"'s, [own rules, manual, closed]. */
static const char *const k_xm_short[3] = { "AUTO", "MANUAL", "CLOSE" };
static const char *const k_xm_long[3] = { "ConfigAlarm", "ManualAlarm", "ClosedAlarm" };

int cio_netip_out(cJSON *arr, int n, int on, int *saved)
{
    cJSON *o = cJSON_IsArray(arr) ? cJSON_GetArrayItem(arr, n) : NULL;
    if (!cJSON_IsObject(o) || n < 0) return -1;
    const cJSON *t = item(o, "AlarmOutType");
    const char *const *w = k_xm_short;
    int cur = 0;
    if (cJSON_IsString(t))
        for (int i = 0; i < 3; ++i) {
            if (!strcasecmp(t->valuestring, k_xm_long[i])) {
                w = k_xm_long;
                cur = i;
            } else if (!strcasecmp(t->valuestring, k_xm_short[i])) {
                cur = i;
            }
        }
    if (on) *saved = cur;
    int type = on ? 1 : *saved >= 0 && *saved < 3 ? *saved : 0;
    cJSON_DeleteItemFromObjectCaseSensitive(o, "AlarmOutType");
    cJSON_AddStringToObject(o, "AlarmOutType", w[type]);
    cJSON_DeleteItemFromObjectCaseSensitive(o, "AlarmOutStatus");
    cJSON_AddStringToObject(o, "AlarmOutStatus", on ? "OPEN" : "CLOSE");
    return 0;
}

/* The local name of the tag at xml[i] ('<' there), into out; its end. */
static size_t tag_name(const char *xml, size_t len, size_t i, char *out, size_t cap, int *closing)
{
    size_t p = i + 1;
    *closing = p < len && xml[p] == '/';
    if (*closing) ++p;
    size_t s = p;
    while (p < len && !isspace((unsigned char)xml[p]) && xml[p] != '>' && xml[p] != '/') ++p;
    size_t n = p - s < cap - 1 ? p - s : cap - 1;
    memcpy(out, xml + s, n);
    out[n] = 0;
    return p;
}

/* A topic element: an attribute (any prefix) "topic" that is true. */
static int is_topic(const char *a, size_t n)
{
    for (size_t i = 0; i + 6 < n; ++i) {
        if (strncmp(a + i, "topic=", 6) || (i && a[i - 1] != ':' && !isspace((unsigned char)a[i - 1]))) continue;
        const char *v = a + i + 6;
        return (size_t)(v - a) + 5 < n + 1 && (!strncasecmp(v, "\"true\"", 6) || !strncasecmp(v, "'true'", 6));
    }
    return 0;
}

int cio_onvif_topics(const char *xml, size_t len, cio_caps_t *c)
{
    size_t c0, c1;
    if (disc_xml_elem(xml, len, "TopicSet", 0, NULL, &c0, &c1, NULL) < 0) return -1;
    char stack[8][64];
    int depth = 0, n = 0;
    unsigned unsure = 0;
    for (size_t i = c0; i < c1; ++i) {
        if (xml[i] != '<') continue;
        if (i + 1 < c1 && (xml[i + 1] == '?' || xml[i + 1] == '!')) continue;
        char nm[64];
        int closing;
        size_t p = tag_name(xml, c1, i, nm, sizeof nm, &closing);
        size_t e = p;
        while (e < c1 && xml[e] != '>') ++e;
        int self = e > i && xml[e - 1] == '/';
        if (closing) {
            if (depth) --depth;
            i = e;
            continue;
        }
        /* the first element keeps its prefix (tns1:RuleEngine), the rest
         * their local names, as a notification's topic is written */
        const char *local = depth ? (strchr(nm, ':') ? strchr(nm, ':') + 1 : nm) : nm;
        if (depth < 8) snprintf(stack[depth], sizeof stack[0], "%s", local);
        ++depth;
        if (is_topic(xml + p, e - p) && depth <= 8) {
            char path[256] = "";
            for (int d = 0; d < depth; ++d) {
                size_t l = strlen(path);
                snprintf(path + l, sizeof path - l, "%s%s", d ? "/" : "", stack[d]);
            }
            unsigned t = onvif_ev_topic_type(path, NULL);
            c->events |= t;
            ++n;
            /* an object detector says what it saw in its items: which
             * classes it has, its topic cannot tell */
            char low[256];
            size_t k = 0;
            for (; path[k] && k < sizeof low - 1; ++k) low[k] = (char)tolower((unsigned char)path[k]);
            low[k] = 0;
            if (strstr(low, "object")) unsure |= CH_EV_HUMAN | CH_EV_VEHICLE | CH_EV_FACE | CH_EV_ANIMAL;
        }
        if (self && depth) --depth;
        i = e;
    }
    /* a class the object detector may see is known only once a topic of its
     * own named it; "other" gathers vendors' topics a list may leave out */
    c->said |= ((1u << CH_EV_TYPES) - 1) & ~(unsure & ~c->events) & ~(CH_EV_OTHER & ~c->events);
    return n;
}

int cio_onvif_relays(const char *xml, size_t len, char tok[][64], int max)
{
    int n = 0;
    size_t from = 0, tag, after;
    while (n < max && disc_xml_elem(xml, len, "RelayOutputs", from, &tag, NULL, NULL, &after) == 0) {
        if (disc_xml_attr(xml + tag, after - tag, "RelayOutputs", "token", tok[n], 64, NULL) == 0 && tok[n][0]) ++n;
        from = after;
    }
    return n;
}

void cio_hik_events(const char *xml, size_t len, cio_caps_t *c)
{
    static const struct { const char *part; unsigned bits; } k[] = {
        { "motiondetection", CH_EV_MOTION }, { "tamperdetection", CH_EV_TAMPER }, { "videoloss", CH_EV_VIDEO_LOSS },
        { "linedetection", CH_EV_LINE }, { "fielddetection", CH_EV_INTRUSION }, { "regionentrance", CH_EV_INTRUSION },
        { "facedetect", CH_EV_FACE }, { "facesnap", CH_EV_FACE }, { "humanrecognition", CH_EV_HUMAN },
        { "peopledetection", CH_EV_HUMAN }, { "vehicledetection", CH_EV_VEHICLE },
    };
    for (size_t i = 0; i + 11 < len; ++i) {
        if (xml[i] != '<' || strncasecmp(xml + i + 1, "isSupport", 9)) continue;
        char nm[64];
        int closing;
        size_t p = tag_name(xml, len, i, nm, sizeof nm, &closing);
        while (p < len && xml[p] != '>') ++p;
        size_t v = p + 1;
        while (v < len && isspace((unsigned char)xml[v])) ++v;
        int on = v + 4 <= len && !strncasecmp(xml + v, "true", 4);
        int off = v + 5 <= len && !strncasecmp(xml + v, "false", 5);
        for (char *q = nm; *q; ++q) *q = (char)tolower((unsigned char)*q);
        for (size_t j = 0; (on || off) && j < sizeof k / sizeof k[0]; ++j)
            if (strstr(nm, k[j].part)) {
                c->said |= k[j].bits;
                if (on) c->events |= k[j].bits;
            }
        i = p;
    }
}

int cio_hik_ports(const char *xml, size_t len, int *ids, int max)
{
    const char *port = NULL;
    size_t c0, c1;
    if (disc_xml_elem(xml, len, "IOOutputPortList", 0, NULL, &c0, &c1, NULL) == 0) port = "IOOutputPort";
    else if (disc_xml_elem(xml, len, "IOInputPortList", 0, NULL, &c0, &c1, NULL) == 0) port = "IOInputPort";
    if (!port) return -1;
    int n = 0;
    size_t from = c0, a0, a1, after;
    while (n < max && disc_xml_elem(xml, c1, port, from, NULL, &a0, &a1, &after) == 0) {
        char id[16];
        if (disc_xml_text(xml + a0, a1 - a0, "id", id, sizeof id, NULL) == 0 && atoi(id) > 0) ids[n++] = atoi(id);
        from = after;
    }
    return n;
}

int cio_dahua_out(cJSON *table, int n, int on, int *saved)
{
    cJSON *o = cJSON_IsArray(table) ? cJSON_GetArrayItem(table, n) : n == 0 && cJSON_IsObject(table) ? table : NULL;
    if (!cJSON_IsObject(o) || n < 0) return -1;
    const cJSON *m = item(o, "Mode");
    int cur = cJSON_IsNumber(m) ? m->valueint : 0;
    if (on) *saved = cur;
    int mode = on ? 1 : *saved == 1 ? 0 : *saved;
    cJSON_DeleteItemFromObjectCaseSensitive(o, "Mode");
    cJSON_AddNumberToObject(o, "Mode", mode);
    return 0;
}

static cJSON *kinds_json(unsigned bits)
{
    cJSON *a = cJSON_CreateArray();
    for (int k = 0; a && k < CH_EV_TYPES; ++k)
        if (bits >> k & 1) cJSON_AddItemToArray(a, cJSON_CreateString(ch_event_name(k)));
    return a;
}

cJSON *cio_caps_json(int ch, const cio_caps_t *c)
{
    cJSON *o = cJSON_CreateObject();
    if (!o) return NULL;
    cJSON_AddNumberToObject(o, "channel", ch + 1);
    cJSON_AddStringToObject(o, "state", cio_state_name(c->state));
    cJSON_AddStringToObject(o, "via", c->via);
    cJSON_AddNumberToObject(o, "when", (double)c->when);
    cJSON_AddStringToObject(o, "error", c->error);
    cJSON_AddItemToObject(o, "events", kinds_json(c->events & c->said));
    cJSON_AddItemToObject(o, "said", kinds_json(c->said));
    cJSON_AddNumberToObject(o, "inputs", c->inputs);
    cJSON_AddNumberToObject(o, "outputs", c->outputs);
    return o;
}

/* ---- the protocols --------------------------------------------------------------------------- */

enum { P_NONE, P_NETIP, P_ONVIF, P_DAHUA, P_HIK };
static const char *const k_via[] = { "", "netip", "onvif", "dahua", "hikvision" };

/* Which protocol asks camera `c` what it reports. */
static int proto_events(const det_camera_t *c)
{
    if (!strcmp(c->events, "off") || !strcmp(c->events, "majestic") || cam_is(&c->addr, "capture")) return P_NONE;
    if (!strcmp(c->events, "netip")) return P_NETIP;
    if (!strcmp(c->events, "onvif")) return P_ONVIF;
    if (cam_is(&c->addr, "netip")) return P_NETIP;
    if (cam_is(&c->addr, "dahua")) return P_DAHUA;
    if (cam_is(&c->addr, "hikvision")) return P_HIK;
    return cam_by_onvif(&c->addr) ? P_ONVIF : P_NONE;
}

/* ... and drives its outputs: its own protocol, ONVIF for RTSP. */
static int proto_outputs(const det_camera_t *c)
{
    if (cam_is(&c->addr, "capture")) return P_NONE;
    if (cam_is(&c->addr, "netip")) return P_NETIP;
    if (cam_is(&c->addr, "dahua")) return P_DAHUA;
    if (cam_is(&c->addr, "hikvision")) return P_HIK;
    return cam_by_onvif(&c->addr) ? P_ONVIF : P_NONE;
}

static volatile int g_quit;
/* An output's call is never told to give up (its own time limits end it):
 * the outputs switched off as vigild stops must reach the cameras. */
static volatile int g_quit_out;

/* NETIP. 0, or -1 with `err`. */
static int netip_caps(const det_camera_t *cam, cio_caps_t *c, char *err, size_t cap)
{
    netip_ctl_t n;
    if (netip_ctl_init(&n, &cam->addr, &g_quit, err, cap) < 0) return -1;
    int ret, rc = -1;
    cJSON *fn = netip_ctl_get(&n, NETIP_ABILITY_GET, "SystemFunction", &ret, err, cap);
    char e2[96];
    cJSON *si = fn ? netip_ctl_get(&n, NETIP_SYSINFO, "SystemInfo", &ret, e2, sizeof e2) : NULL;
    if (fn) {
        cio_netip_parse(fn, si, c);
        rc = 0;
    }
    cJSON_Delete(fn);
    cJSON_Delete(si);
    netip_ctl_close(&n);
    return rc;
}

static int netip_output(const det_camera_t *cam, int o, int on, int *saved, char *err, size_t cap)
{
    netip_ctl_t n;
    if (netip_ctl_init(&n, &cam->addr, &g_quit_out, err, cap) < 0) return -1;
    int ret, rc = -1;
    cJSON *arr = netip_ctl_get(&n, NETIP_CONFIG_GET, "Alarm.AlarmOut", &ret, err, cap);
    if (arr && cio_netip_out(arr, o, on, saved) < 0) {
        snprintf(err, cap, "the camera has no alarm output %d", o + 1);
    } else if (arr) {
        ret = netip_ctl_set(&n, "Alarm.AlarmOut", arr, err, cap);
        if (ret == 100 || ret == 603) rc = 0;
        else if (ret >= 0) snprintf(err, cap, "the camera refused Alarm.AlarmOut (Ret %d)", ret);
    }
    cJSON_Delete(arr);
    netip_ctl_close(&n);
    return rc;
}

/* ONVIF: the device service found as detection finds it. */
typedef struct {
    char host[128], user[CAM_USER_MAX], pass[CAM_PASS_MAX], url[160];
    disc_onvif_t dev;
} oconn_t;

static void wipe(void *p, size_t n)
{
    volatile unsigned char *q = p;
    while (n--) *q++ = 0;
}

static int onvif_open(const det_camera_t *cam, const volatile int *stop, oconn_t *o, char *events, size_t ecap,
                      char *err, size_t cap)
{
    memset(o, 0, sizeof *o);
    if (cam_addr_login(&cam->addr, "admin", o->host, sizeof o->host, o->user, sizeof o->user, o->pass,
                       sizeof o->pass) < 0) {
        snprintf(err, cap, "no camera address ONVIF can use");
        return -1;
    }
    cam_addr_onvif_url(&cam->addr, o->url, sizeof o->url);
    char cand[3][192];
    int n = 0;
    if (o->url[0]) {
        snprintf(cand[n++], sizeof cand[0], "%s", o->url);
    } else {
        char x[160];
        if (disc_xaddr_of(o->host, x, sizeof x) == 0 && !strncasecmp(x, "http://", 7))
            snprintf(cand[n++], sizeof cand[0], "%s", x);
        snprintf(cand[n++], sizeof cand[0], "http://%s/onvif/device_service", o->host);
        snprintf(cand[n++], sizeof cand[0], "http://%s:8899/onvif/device_service", o->host);
    }
    snprintf(err, cap, "no ONVIF device service");
    for (int i = 0; i < n && !*stop; ++i) {
        if (disc_onvif_init(&o->dev, cand[i], o->url[0] ? NULL : o->host, o->user, o->pass) < 0) continue;
        o->dev.stop = stop;
        disc_onvif_clock(&o->dev);
        disc_http_t r;
        char e[128];
        disc_rc_t rc = disc_onvif_call(&o->dev, NULL, NULL,
                                       "<tds:GetCapabilities><tds:Category>All</tds:Category></tds:GetCapabilities>",
                                       CALL_MS, &r, "GetCapabilities", e, sizeof e);
        if (rc != DISC_OK) {
            snprintf(err, cap, "%.70s: %s", cand[i], e);
            if (rc == DISC_EAUTH) return -1;
            continue;
        }
        if (events && onvif_ev_service(r.body, r.len, events, ecap) < 0) events[0] = 0;
        free(r.body);
        return 0;
    }
    return -1;
}

static int onvif_caps(const det_camera_t *cam, cio_caps_t *c, char *err, size_t cap)
{
    oconn_t o;
    char ev[192];
    int rc = onvif_open(cam, &g_quit, &o, ev, sizeof ev, err, cap);
    if (rc == 0 && !ev[0]) {
        snprintf(err, cap, "the camera has no ONVIF events service");
        rc = -1;
    }
    disc_onvif_t es;
    disc_http_t r;
    if (rc == 0 && disc_onvif_sub(&es, &o.dev, ev, o.url[0] ? NULL : o.host) == 0) {
        if (disc_onvif_call(&es, NULL, NULL, "<tev:GetEventProperties/>", CALL_MS, &r, "GetEventProperties", err,
                            cap) == DISC_OK) {
            if (cio_onvif_topics(r.body, r.len, c) < 0) {
                snprintf(err, cap, "GetEventProperties: no topics");
                rc = -1;
            }
            free(r.body);
        } else {
            rc = -1;
        }
    } else if (rc == 0) {
        snprintf(err, cap, "a bad events service address");
        rc = -1;
    }
    /* its relays: what it can switch (its inputs are DigitalInput topics) */
    if (rc == 0 && disc_onvif_call(&o.dev, NULL, NULL, "<tds:GetRelayOutputs/>", CALL_MS, &r, "GetRelayOutputs",
                                   (char[96]){ 0 }, 96) == DISC_OK) {
        char tok[RELAYS][64];
        c->outputs = cio_onvif_relays(r.body, r.len, tok, RELAYS);
        free(r.body);
    }
    wipe(&o, sizeof o);
    return rc;
}

static int onvif_output(const det_camera_t *cam, int n, int on, char *err, size_t cap)
{
    oconn_t o;
    int rc = onvif_open(cam, &g_quit_out, &o, NULL, 0, err, cap);
    disc_http_t r;
    char tok[RELAYS][64];
    int nt = 0;
    if (rc == 0 && disc_onvif_call(&o.dev, NULL, NULL, "<tds:GetRelayOutputs/>", CALL_MS, &r, "GetRelayOutputs", err,
                                   cap) == DISC_OK) {
        nt = cio_onvif_relays(r.body, r.len, tok, RELAYS);
        free(r.body);
    } else {
        rc = -1;
    }
    if (rc == 0 && n >= nt) {
        snprintf(err, cap, "the camera has %d relay output%s", nt, nt == 1 ? "" : "s");
        rc = -1;
    }
    if (rc == 0) {
        char t[160], body[400];
        onvif_xml_escape(tok[n], t, sizeof t);
        snprintf(body, sizeof body,
                 "<tds:SetRelayOutputState><tds:RelayOutputToken>%s</tds:RelayOutputToken>"
                 "<tds:LogicalState>%s</tds:LogicalState></tds:SetRelayOutputState>",
                 t, on ? "active" : "inactive");
        if (disc_onvif_call(&o.dev, NULL, NULL, body, CALL_MS, &r, "SetRelayOutputState", err, cap) == DISC_OK)
            free(r.body);
        else
            rc = -1;
    }
    wipe(&o, sizeof o);
    return rc;
}

/* Dahua: a table's length, 0 refused (a kind it has not), -1 no answer. */
static int dahua_table(dahua_ctl_t *d, const char *name, int ch, cJSON **keep, char *err, size_t cap)
{
    char p[96];
    snprintf(p, sizeof p, "{\"name\":\"%.60s\"}", name);
    int code = 0;
    cJSON *doc = dahua_ctl_rpc(d, "configManager.getConfig", p, 0, 5, &code, err, cap);
    if (!doc) return code ? 0 : -1;
    cJSON *t = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(doc, "params"), "table");
    int n = cJSON_IsArray(t) ? cJSON_GetArraySize(t) : t ? 1 : 0;
    /* a channel's own entry: a table per channel names it by index */
    if (ch >= 0 && cJSON_IsArray(t) && ch >= n) n = 0;
    if (keep) *keep = cJSON_DetachItemFromObjectCaseSensitive(cJSON_GetObjectItemCaseSensitive(doc, "params"), "table");
    cJSON_Delete(doc);
    return n;
}

static int dahua_caps(const det_camera_t *cam, cio_caps_t *c, char *err, size_t cap)
{
    dahua_ctl_t d;
    if (dahua_ctl_init(&d, &cam->addr, &g_quit, err, cap) < 0) return -1;
    int rc = -1;
    if (dahua_ctl_login(&d, NULL, NULL, err, cap) == 0) {
        int ch = cam->addr.channel;
        static const struct { const char *name; unsigned bits; int per_ch; } k[] = {
            { "MotionDetect", CH_EV_MOTION, 1 }, { "BlindDetect", CH_EV_TAMPER, 1 },
            { "LossDetect", CH_EV_VIDEO_LOSS, 1 }, { "VideoAnalyseRule", CH_EV_LINE | CH_EV_INTRUSION, 1 },
        };
        rc = 0;
        for (size_t i = 0; i < sizeof k / sizeof k[0] && !g_quit; ++i) {
            char e[96];
            int n = dahua_table(&d, k[i].name, k[i].per_ch ? ch : -1, NULL, e, sizeof e);
            if (n >= 0) say(c, k[i].bits, n > 0);
        }
        char e[96];
        int in = dahua_table(&d, "Alarm", -1, NULL, e, sizeof e), out = dahua_table(&d, "AlarmOut", -1, NULL, e, sizeof e);
        if (in >= 0) {
            c->inputs = in;
            say(c, CH_EV_ALARM_IN, in > 0);
        }
        if (out >= 0) c->outputs = out;
        /* Dahua's events have no animal (dahua_proto.c) */
        say(c, CH_EV_ANIMAL, 0);
    }
    dahua_ctl_close(&d);
    return rc;
}

static int dahua_output(const det_camera_t *cam, int n, int on, int *saved, char *err, size_t cap)
{
    dahua_ctl_t d;
    if (dahua_ctl_init(&d, &cam->addr, &g_quit_out, err, cap) < 0) return -1;
    int rc = -1;
    if (dahua_ctl_login(&d, NULL, NULL, err, cap) == 0) {
        cJSON *t = dahua_ctl_get_config(&d, "AlarmOut", err, cap);
        if (t && cio_dahua_out(t, n, on, saved) < 0) {
            snprintf(err, cap, "the camera has no alarm output %d", n + 1);
        } else if (t) {
            char *s = cJSON_PrintUnformatted(t);
            if (s && dahua_ctl_set_config(&d, "AlarmOut", s, err, cap) == 0) rc = 0;
            free(s);
        }
        cJSON_Delete(t);
    }
    dahua_ctl_close(&d);
    return rc;
}

static hik_rc_t hik_get(hik_conn_t *h, const char *path, snap_jpeg_t *out, char *err, size_t cap)
{
    int status;
    memset(out, 0, sizeof *out);
    return hik_request(h, "GET", path, NULL, CALL_MS, out, &status, err, cap);
}

static int hik_caps(const det_camera_t *cam, cio_caps_t *c, char *err, size_t cap)
{
    hik_conn_t h;
    if (hik_conn_init(&h, &cam->addr, &g_quit) < 0) {
        snprintf(err, cap, "no camera address ISAPI can use");
        return -1;
    }
    snap_jpeg_t r;
    int rc = -1;
    hik_rc_t hr = hik_get(&h, "/ISAPI/Event/capabilities", &r, err, cap);
    if (hr == HIK_OK) {
        cio_hik_events((const char *)r.p, r.len, c);
        snap_jpeg_free(&r);
        rc = 0;
    }
    if (hr == HIK_OK || hr == HIK_ENOTSUP) {
        int ids[RELAYS];
        char e[96];
        if (hik_get(&h, "/ISAPI/System/IO/inputs", &r, e, sizeof e) == HIK_OK) {
            c->inputs = cio_hik_ports((const char *)r.p, r.len, ids, RELAYS);
            if (c->inputs >= 0) say(c, CH_EV_ALARM_IN, c->inputs > 0);
            snap_jpeg_free(&r);
            rc = 0;
        }
        if (hik_get(&h, "/ISAPI/System/IO/outputs", &r, e, sizeof e) == HIK_OK) {
            c->outputs = cio_hik_ports((const char *)r.p, r.len, ids, RELAYS);
            snap_jpeg_free(&r);
            rc = 0;
        }
        say(c, CH_EV_ANIMAL, 0);                    /* hik_proto.c: none */
    }
    hik_conn_wipe(&h);
    return rc;
}

static int hik_output(const det_camera_t *cam, int n, int on, char *err, size_t cap)
{
    hik_conn_t h;
    if (hik_conn_init(&h, &cam->addr, &g_quit_out) < 0) {
        snprintf(err, cap, "no camera address ISAPI can use");
        return -1;
    }
    snap_jpeg_t r;
    int ids[RELAYS], nid = 0, rc = -1;
    if (hik_get(&h, "/ISAPI/System/IO/outputs", &r, err, cap) == HIK_OK) {
        nid = cio_hik_ports((const char *)r.p, r.len, ids, RELAYS);
        snap_jpeg_free(&r);
    }
    if (nid <= n) {
        snprintf(err, cap, "the camera has %d alarm output%s", nid < 0 ? 0 : nid, nid == 1 ? "" : "s");
    } else {
        char path[64], body[200];
        int status;
        snprintf(path, sizeof path, "/ISAPI/System/IO/outputs/%d/trigger", ids[n]);
        snprintf(body, sizeof body,
                 "<IOPortData xmlns=\"http://www.hikvision.com/ver20/XMLSchema\"><outputState>%s</outputState>"
                 "</IOPortData>", on ? "high" : "low");
        memset(&r, 0, sizeof r);
        if (hik_request(&h, "PUT", path, body, CALL_MS, &r, &status, err, cap) == HIK_OK) rc = 0;
        snap_jpeg_free(&r);
    }
    hik_conn_wipe(&h);
    return rc;
}

/* ---- the channels and the worker ----------------------------------------------------------- */

typedef struct {
    cio_caps_t    caps;
    uint32_t      fp;                   /* the camera's fingerprint when it was asked */
    int           queued;               /* asked, not done */
    int           pinned;               /* put by a test: kept whatever the camera */
    unsigned char saved[RELAYS];        /* NETIP's and Dahua's mode of an output before vigil switched it */
} slot_t;

typedef struct { int ch, n, on; } out_req_t;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cv = PTHREAD_COND_INITIALIZER;
static slot_t          g_slot[CHANNEL_MAX];
static unsigned        g_gen;
static uint64_t        g_ask;               /* channels to ask, bit ch */
/* The cameras' outputs as the alarms want them and as last sent, a bit per
 * output: the worker sends what differs, the latest wish winning, so
 * nothing is queued that could overflow or be dropped. */
static unsigned char   g_out_want[CHANNEL_MAX], g_out_sent[CHANNEL_MAX];
/* An "off" the camera did not take is sent again (a relay left on is a
 * siren left on): OUT_OFF_TRIES in all, OUT_RETRY_S apart. */
#define OUT_OFF_TRIES 3
#define OUT_RETRY_S   5
static unsigned char   g_out_tries[CHANNEL_MAX][8];
static time_t          g_out_retry[CHANNEL_MAX];
static pthread_t       g_thread;
static int             g_up, g_stop;

static uint32_t fingerprint(const det_camera_t *c)
{
    const unsigned char *p = (const unsigned char *)c;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < sizeof *c; ++i) h = (h ^ p[i]) * 16777619u;
    return h ? h : 1;
}

static void ask(int ch)
{
    det_camera_t cam;
    cio_caps_t c;
    memset(&c, 0, sizeof c);
    c.inputs = c.outputs = -1;
    uint32_t fp = 0;
    if (det_camera(ch, &cam) < 0) {
        c.state = CIO_NONE;
        snprintf(c.error, sizeof c.error, "no camera, or it is switched off");
    } else {
        fp = fingerprint(&cam);
        int p = proto_events(&cam);
        snprintf(c.via, sizeof c.via, "%s", k_via[p]);
        char err[96] = "";
        int rc = p == P_NETIP ? netip_caps(&cam, &c, err, sizeof err)
               : p == P_ONVIF ? onvif_caps(&cam, &c, err, sizeof err)
               : p == P_DAHUA ? dahua_caps(&cam, &c, err, sizeof err)
               : p == P_HIK   ? hik_caps(&cam, &c, err, sizeof err) : 1;
        c.state = rc == 0 ? CIO_KNOWN : rc > 0 ? CIO_NONE : CIO_ERROR;
        if (rc > 0) snprintf(c.error, sizeof c.error, "its events come from no protocol vigil can ask");
        else if (rc < 0) snprintf(c.error, sizeof c.error, "%s", err[0] ? err : "no answer");
        if (rc < 0) {
            c.events = c.said = 0;
            c.inputs = c.outputs = -1;
        }
        if (rc == 0) vg_log("events: CAM%d: asked what it reports over %s", ch + 1, c.via);
        else if (rc < 0) vg_log("events: CAM%d: could not ask what it reports: %s", ch + 1, c.error);
        wipe(&cam, sizeof cam);
    }
    c.when = time(NULL);
    pthread_mutex_lock(&g_mu);
    slot_t *s = &g_slot[ch];
    s->queued = 0;
    c.gen = ++g_gen;
    s->caps = c;
    s->fp = fp;
    pthread_mutex_unlock(&g_mu);
}

/* 0 switched, -1 not. */
static int output(const out_req_t *q)
{
    det_camera_t cam;
    if (det_camera(q->ch, &cam) < 0) {
        vg_log("alarm: CAM%d: no camera for its alarm output %d", q->ch + 1, q->n + 1);
        return 0;       /* nothing to send it to again */
    }
    int p = proto_outputs(&cam), saved;
    pthread_mutex_lock(&g_mu);
    saved = g_slot[q->ch].saved[q->n];
    pthread_mutex_unlock(&g_mu);
    char err[96] = "";
    int rc = p == P_NETIP ? netip_output(&cam, q->n, q->on, &saved, err, sizeof err)
           : p == P_ONVIF ? onvif_output(&cam, q->n, q->on, err, sizeof err)
           : p == P_DAHUA ? dahua_output(&cam, q->n, q->on, &saved, err, sizeof err)
           : p == P_HIK   ? hik_output(&cam, q->n, q->on, err, sizeof err) : -1;
    if (p == P_NONE) snprintf(err, sizeof err, "this input has none");
    wipe(&cam, sizeof cam);
    pthread_mutex_lock(&g_mu);
    if (rc == 0 && q->on) g_slot[q->ch].saved[q->n] = (unsigned char)saved;
    pthread_mutex_unlock(&g_mu);
    if (rc == 0) vg_log("alarm: CAM%d: its alarm output %d %s", q->ch + 1, q->n + 1, q->on ? "on" : "off");
    else vg_log("alarm: CAM%d: its alarm output %d not switched %s: %s", q->ch + 1, q->n + 1, q->on ? "on" : "off", err);
    return rc == 0 || p == P_NONE ? 0 : -1;
}

static void *worker(void *arg)
{
    (void)arg;
    vg_thread_name("cam_io");
    pthread_mutex_lock(&g_mu);
    /* outputs switched off as vigild stops are still sent */
    for (;;) {
        out_req_t q = { -1, 0, 0 };
        time_t now = vg_mono_s(), next = 0;
        for (int ch = 0; ch < CHANNEL_MAX && q.ch < 0; ++ch) {
            unsigned d = (unsigned)(g_out_want[ch] ^ g_out_sent[ch]);
            if (!d) continue;
            if (g_out_retry[ch] > now && !g_stop) {     /* an "off" to try again later */
                if (!next || g_out_retry[ch] < next) next = g_out_retry[ch];
                continue;
            }
            q.ch = ch;
            q.n = __builtin_ctz(d);
            q.on = g_out_want[ch] >> q.n & 1;
            /* sent as wished, whatever comes of it (logged): a camera
             * that cannot be reached is not asked again and again; only
             * an "off" is tried a few times more (below) */
            g_out_sent[ch] = (unsigned char)(g_out_sent[ch] ^ (1u << q.n));
        }
        if (q.ch >= 0) {
            pthread_mutex_unlock(&g_mu);
            int rc = output(&q);
            pthread_mutex_lock(&g_mu);
            unsigned char *tries = &g_out_tries[q.ch][q.n & 7];
            if (rc == 0 || q.on || ++*tries >= OUT_OFF_TRIES) {
                *tries = 0;
            } else if (!(g_out_want[q.ch] >> q.n & 1) && !(g_out_sent[q.ch] >> q.n & 1)) {
                /* still wished off: not sent after all, again in a while */
                g_out_sent[q.ch] = (unsigned char)(g_out_sent[q.ch] | 1u << q.n);
                g_out_retry[q.ch] = vg_mono_s() + OUT_RETRY_S;
            }
            continue;
        }
        if (g_ask && !g_stop) {
            int ch = __builtin_ctzll(g_ask);
            g_ask &= ~(1ull << ch);
            pthread_mutex_unlock(&g_mu);
            ask(ch);
            pthread_mutex_lock(&g_mu);
            continue;
        }
        if (g_stop) break;
        if (next) {
            vg_cond_wait_ms(&g_cv, &g_mu, (unsigned)(next - now) * 1000u);
        } else {
            pthread_cond_wait(&g_cv, &g_mu);
        }
    }
    pthread_mutex_unlock(&g_mu);
    return NULL;
}

/* Locked. 0, or -1. */
static int wake(void)
{
    if (g_stop) return g_up ? 0 : -1;
    if (!g_up) {
        if (pthread_create(&g_thread, NULL, worker, NULL) != 0) return -1;
        g_up = 1;
    }
    pthread_cond_signal(&g_cv);
    return 0;
}

/* Locked: channel ch queued to be asked. */
static int queue_ask(int ch)
{
    if (wake() < 0) return -1;
    g_ask |= 1ull << ch;
    if (!g_slot[ch].queued) {
        g_slot[ch].queued = 1;
        g_slot[ch].caps.gen = ++g_gen;
    }
    return 0;
}

void cam_io_caps(int ch, int ask_now, cio_caps_t *out)
{
    memset(out, 0, sizeof *out);
    out->inputs = out->outputs = -1;
    if (ch < 0 || ch >= CHANNEL_MAX) {
        out->state = CIO_NONE;
        return;
    }
    det_camera_t cam;
    int have = det_camera(ch, &cam) == 0;
    uint32_t fp = have ? fingerprint(&cam) : 0;
    if (have) wipe(&cam, sizeof cam);
    pthread_mutex_lock(&g_mu);
    slot_t *s = &g_slot[ch];
    if (s->pinned) {
        *out = s->caps;
        pthread_mutex_unlock(&g_mu);
        return;
    }
    if (s->caps.state != CIO_UNKNOWN && s->fp != fp && !s->queued) {
        /* the camera changed (or went): what it said is not its */
        memset(&s->caps, 0, sizeof s->caps);
        memset(s->saved, 0, sizeof s->saved);
        s->caps.inputs = s->caps.outputs = -1;
        s->caps.gen = ++g_gen;
    }
    if (!have && !s->queued) {
        s->caps.state = CIO_NONE;
        s->caps.inputs = s->caps.outputs = -1;
        s->fp = 0;
    } else if (ask_now && s->caps.state == CIO_UNKNOWN && !s->queued) {
        queue_ask(ch);
    }
    *out = s->caps;
    if (s->queued) out->state = CIO_BUSY;
    if (out->state == CIO_UNKNOWN) out->inputs = out->outputs = -1;
    pthread_mutex_unlock(&g_mu);
}

void cam_io_put(int ch, const cio_caps_t *c)
{
    if (ch < 0 || ch >= CHANNEL_MAX) return;
    pthread_mutex_lock(&g_mu);
    slot_t *s = &g_slot[ch];
    s->pinned = c != NULL;
    memset(&s->caps, 0, sizeof s->caps);
    if (c) s->caps = *c;
    s->caps.gen = ++g_gen;
    pthread_mutex_unlock(&g_mu);
}

int cam_io_refresh(int ch)
{
    if (ch >= CHANNEL_MAX) return -1;
    int rc = 0;
    pthread_mutex_lock(&g_mu);
    for (int c = ch < 0 ? 0 : ch; c < (ch < 0 ? CHANNEL_MAX : ch + 1); ++c) {
        det_camera_t cam;
        if (det_camera(c, &cam) < 0) continue;
        wipe(&cam, sizeof cam);
        if (queue_ask(c) < 0) rc = -1;
    }
    pthread_mutex_unlock(&g_mu);
    return rc;
}

int cam_io_output(int ch, int n, int on)
{
    if (ch < 0 || ch >= CHANNEL_MAX || n < 0 || n >= RELAYS) return -1;
    pthread_mutex_lock(&g_mu);
    int rc = -1;
    if (wake() == 0) {
        if (on) g_out_want[ch] = (unsigned char)(g_out_want[ch] | 1u << n);
        else g_out_want[ch] = (unsigned char)(g_out_want[ch] & ~(1u << n));
        rc = 0;
    }
    pthread_mutex_unlock(&g_mu);
    if (rc < 0) vg_log("alarm: CAM%d: alarm output %d: not switched (stopping)", ch + 1, n + 1);
    return rc;
}

void cam_io_shutdown(void)
{
    pthread_mutex_lock(&g_mu);
    int up = g_up;
    g_stop = 1;
    /* a question in flight gives up; the outputs still to switch (off, as
     * alarm_stop asked) are sent before the worker ends */
    g_quit = 1;
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
    if (up) pthread_join(g_thread, NULL);
    pthread_mutex_lock(&g_mu);
    g_up = 0;
    g_stop = 0;
    g_quit = 0;
    memset(g_out_want, 0, sizeof g_out_want);
    memset(g_out_sent, 0, sizeof g_out_sent);
    memset(g_out_tries, 0, sizeof g_out_tries);
    memset(g_out_retry, 0, sizeof g_out_retry);
    g_ask = 0;
    for (int c = 0; c < CHANNEL_MAX; ++c) g_slot[c].queued = 0;
    pthread_mutex_unlock(&g_mu);
}
