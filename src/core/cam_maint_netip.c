/* SPDX-License-Identifier: GPL-3.0-or-later */
/* cam_maint_netip.c — cam_maint.h over Xiongmai NETIP (netip_ctl.h):
 *
 *   SystemInfo   1020 {"Name": "SystemInfo"} -> {"HardWare", "DeviceModel",
 *                "SoftWareVersion", "BuildTime", "SerialNo",
 *                "DeviceRunTime": minutes, hex, ...}
 *   OPTimeQuery  1452 -> "YYYY-MM-DD HH:MM:SS", the camera's clock
 *   NetWork.NetCommon  (ConfigGet) "MAC", "HostIP"
 *   OPLogQuery   1442 {"BeginTime", "EndTime", "LogPosition", "Type":
 *                "LogAll"} -> a page (up to 128) of {"Position", "Time",
 *                "Type", "User", "Data"}, oldest first; the next page is
 *                asked with the LogPosition after the last (BeginTime then
 *                counts for nothing)
 *   OPMachine    1450 {"Action": "Reboot"}
 *   OPDefaultConfig  1450 {"General": true, ...}: the kinds of settings
 *                put back; Account and NetCommon false: the users and the
 *                address stay. Ret 603: in force after a restart
 *   OPVersionReq 2016 {"Expect", "Manual", "Language", "UUID"} -> Ret 100
 *                with "OPVersionRep" {"FileVer", "FileName", "Date",
 *                "FileSize", "ChangeLog"}; 109 when the camera's server
 *                has none for it (or was not reached: it does not say
 *                which). It only asks: installing is another message
 *                (1525), never sent here.
 *
 * As four Xiongmai cameras of 2016..2026 and OpenIPC's majestic answered
 * them (the reboot read from python-dvr and the defaults from Xiongmai's
 * own web client, not from those). */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "cam_maint.h"
#include "cJSON.h"
#include "disc_proto.h"
#include "netip_ctl.h"
#include "netip_proto.h"
#include "schema.h"

#define LOG_PAGES   48                  /* a page about 15 KB */
#define UPDATE_SECS 15                  /* it asks a server on the internet */
#define REBOOT_SECS 15
#define DEFAULT_SECS 15                 /* it writes its flash */

static const cJSON *item(const cJSON *o, const char *k) { return o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL; }
static const char *str(const cJSON *o, const char *k)
{
    const cJSON *v = item(o, k);
    return cJSON_IsString(v) ? v->valuestring : "";
}

/* -2: no NETIP session (cm_ops_t). */
static int login(netip_ctl_t *c, const cs_camera_t *cam, const volatile int *quit, char *err, size_t cap)
{
    return netip_ctl_init(c, &cam->addr, quit, err, cap) < 0 || netip_ctl_login(c, err, cap) < 0 ? -2 : 0;
}

/* {"Name": name, "SessionID": ..., name: value} sent as `msgid`. */
static cJSON *call(netip_ctl_t *c, int msgid, const char *name, cJSON *value, char *err, size_t cap)
{
    char sid[16];
    snprintf(sid, sizeof sid, "0x%08X", (unsigned)c->session);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "Name", name);
    cJSON_AddStringToObject(o, "SessionID", sid);
    cJSON_AddItemToObject(o, name, value);
    char *s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (!s) {
        snprintf(err, cap, "out of memory");
        return NULL;
    }
    cJSON *r = netip_ctl_call(c, msgid, s, err, cap);
    free(s);
    return r;
}

/* ---- what it is ---- */

void cm_netip_sysinfo(const cJSON *si, cm_info_t *o)
{
    schema_clean_text(str(si, "HardWare"), o->hardware, sizeof o->hardware);
    schema_clean_text(str(si, "DeviceModel"), o->model, sizeof o->model);
    if (!strcmp(o->model, o->hardware)) o->model[0] = 0;        /* newer ones say it twice */
    schema_clean_text(str(si, "SoftWareVersion"), o->firmware, sizeof o->firmware);
    schema_clean_text(str(si, "BuildTime"), o->built, sizeof o->built);
    schema_clean_text(str(si, "SerialNo"), o->serial, sizeof o->serial);
    const cJSON *up = item(si, "DeviceRunTime");
    o->run_min = cJSON_IsString(up) ? (long long)strtoul(up->valuestring, NULL, 0)
                 : cJSON_IsNumber(up) ? (long long)up->valuedouble : -1;
}

static int n_info(const cs_camera_t *cam, const volatile int *quit, cm_info_t *out, char *err, size_t cap)
{
    netip_ctl_t c;
    int rc;
    if ((rc = login(&c, cam, quit, err, cap)) < 0) goto done;
    rc = -1;
    netip_ask_t q[3] = { { .id = NETIP_SYSINFO, .name = "SystemInfo" }, { .id = NETIP_TIME_QUERY, .name = "OPTimeQuery" },
                         { .id = NETIP_CONFIG_GET, .name = "NetWork.NetCommon" } };
    if (netip_ctl_ask(&c, q, 3, err, cap) < 0) goto done;
    char e[160];
    for (int i = 0; i < 3; ++i)         /* one that does not take them together: by itself */
        if (q[i].got == NETIP_ASK_NOT && (i == 0 || q[0].v))
            q[i].v = netip_ctl_get(&c, q[i].id, q[i].name, &q[i].ret, i ? e : err, i ? sizeof e : cap);
    cJSON *si = q[0].v;
    if (!si) {
        if (q[0].got != NETIP_ASK_NOT) snprintf(err, cap, "SystemInfo: Ret %d", q[0].ret);
        cJSON_Delete(q[1].v);
        cJSON_Delete(q[2].v);
        goto done;
    }
    cm_netip_sysinfo(si, out);
    cJSON_Delete(si);
    rc = 0;
    /* The rest is a bonus: a camera may not have it. */
    cJSON *v = q[1].v;
    if (cJSON_IsString(v)) schema_clean_text(v->valuestring, out->time, sizeof out->time);
    cJSON_Delete(v);
    v = q[2].v;
    if (cJSON_IsObject(v)) {
        schema_clean_text(str(v, "MAC"), out->mac, sizeof out->mac);
        if (disc_netip_hexip(str(v, "HostIP"), out->ip, sizeof out->ip) < 0) out->ip[0] = 0;
    }
    cJSON_Delete(v);
done:
    netip_ctl_close(&c);
    return rc;
}

/* ---- its log ---- */

int cm_netip_log_line(const cJSON *e, cm_log_t *l, int *pos)
{
    const cJSON *p = item(e, "Position");
    if (!cJSON_IsNumber(p) || p->valueint < 0) return -1;
    *pos = p->valueint;
    schema_clean_text(str(e, "Time"), l->time, sizeof l->time);
    schema_clean_text(str(e, "Type"), l->type, sizeof l->type);
    schema_clean_text(str(e, "User"), l->user, sizeof l->user);
    const char *d = str(e, "Data");
    while (*d == ':' || *d == ' ') ++d;                         /* majestic's syslog lines */
    schema_clean_text(d, l->text, sizeof l->text);
    return 0;
}

static int n_log(const cs_camera_t *cam, const volatile int *quit, const char *from, const char *to,
                 int (*line)(void *u, const cm_log_t *l), void *u, char *err, size_t cap)
{
    netip_ctl_t c;
    int rc, last = -1;
    if ((rc = login(&c, cam, quit, err, cap)) < 0) goto done;
    rc = -1;
    for (int page = 0; page < LOG_PAGES && !(quit && *quit); ++page) {
        cJSON *q = cJSON_CreateObject();
        cJSON_AddStringToObject(q, "BeginTime", from);
        cJSON_AddStringToObject(q, "EndTime", to);
        cJSON_AddNumberToObject(q, "LogPosition", last + 1);
        cJSON_AddStringToObject(q, "Type", "LogAll");
        cJSON *r = call(&c, NETIP_LOG_QUERY, "OPLogQuery", q, err, cap);
        if (!r) goto done;
        int ret = netip_ctl_ret(r), n = 0, before = last;
        const cJSON *e;
        cJSON_ArrayForEach(e, item(r, "OPLogQuery")) {
            cm_log_t l;
            int pos;
            if (cm_netip_log_line(e, &l, &pos) < 0 || pos <= last) continue;
            last = pos;
            ++n;
            if (strcmp(l.time, from) >= 0 && !line(u, &l)) break;
        }
        cJSON_Delete(r);
        /* A log with nothing in it may be answered with an error: that is
         * its end too, unless it is the first question's. */
        if (ret != 100 && !page) {
            snprintf(err, cap, ret == 607 || ret == 605 || ret == 103 ? "the camera keeps no log it can show"
                                                                       : "the camera refused (Ret %d)", ret);
            goto done;
        }
        if (!n || last == before) break;
    }
    rc = 0;
done:
    netip_ctl_close(&c);
    return rc;
}

/* ---- a newer firmware ---- */

int cm_netip_version(const cJSON *doc, cm_update_t *o, char *err, size_t cap)
{
    memset(o, 0, sizeof *o);
    int ret = netip_ctl_ret(doc);
    if (ret == 109) return 0;
    if (ret != 100) {
        if (ret == 607 || ret == 605 || ret == 103 || ret == 102)
            snprintf(err, cap, "the camera cannot look for updates");
        else snprintf(err, cap, "the camera refused (Ret %d)", ret);
        return -1;
    }
    const cJSON *r = item(doc, "OPVersionRep");
    if (cJSON_IsArray(r)) r = cJSON_GetArrayItem(r, 0);
    const char *v = str(r, "FileVer")[0] ? str(r, "FileVer") : str(r, "FileName");
    if (!v[0]) return 0;
    o->newer = 1;
    schema_clean_text(v, o->version, sizeof o->version);
    schema_clean_text(str(r, "Date"), o->date, sizeof o->date);
    /* Its lines on one. */
    char log[sizeof o->notes];
    snprintf(log, sizeof log, "%s", str(r, "ChangeLog"));
    for (char *p = log; *p; ++p)
        if (*p == '\n' || *p == '\r') *p = ' ';
    schema_clean_text(log, o->notes, sizeof o->notes);
    const cJSON *z = item(r, "FileSize");
    o->size = cJSON_IsNumber(z) ? (long long)z->valuedouble : cJSON_IsString(z) ? strtoll(z->valuestring, NULL, 0) : 0;
    if (o->size < 0) o->size = 0;
    return 0;
}

static int n_update(const cs_camera_t *cam, const volatile int *quit, cm_update_t *out, char *err, size_t cap)
{
    netip_ctl_t c;
    int rc;
    if ((rc = login(&c, cam, quit, err, cap)) < 0) goto done;
    rc = -1;
    cJSON *q = cJSON_CreateObject();
    cJSON_AddNumberToObject(q, "Expect", 0);
    cJSON_AddNumberToObject(q, "Manual", 1);
    cJSON_AddStringToObject(q, "Language", "English");
    cJSON_AddStringToObject(q, "UUID", "");
    c.wait = UPDATE_SECS;
    cJSON *r = call(&c, NETIP_VERSION_QUERY, "OPVersionReq", q, err, cap);
    if (!r) goto done;
    rc = cm_netip_version(r, out, err, cap);
    cJSON_Delete(r);
done:
    netip_ctl_close(&c);
    return rc;
}

/* ---- a reboot ---- */

/* Asked over `c`, logged in: 0 once it took it, -1. */
static int restart(netip_ctl_t *c, const volatile int *quit, char *err, size_t cap)
{
    cJSON *q = cJSON_CreateObject();
    cJSON_AddStringToObject(q, "Action", "Reboot");
    cJSON *r = call(c, NETIP_MACHINE, "OPMachine", q, err, cap);
    /* Gone before it answered: it is restarting. */
    if (!r) return strstr(err, "closed the connection") ? 0 : -1;
    int ret = netip_ctl_ret(r);
    cJSON_Delete(r);
    if (ret != 100) {
        snprintf(err, cap, ret == 107 ? "no permission" : "the camera refused (Ret %d)", ret);
        return -1;
    }
    /* Some give it up when the connection that asked goes first. */
    char e[160];
    for (int k = 0; k < REBOOT_SECS * 10 && !(quit && *quit); ++k) {
        if (netip_ctl_drain(c, e, sizeof e) < 0) break;
        usleep(100 * 1000);
    }
    return 0;
}

static int n_reboot(const cs_camera_t *cam, const volatile int *quit, char *err, size_t cap)
{
    netip_ctl_t c;
    int rc = login(&c, cam, quit, err, cap);
    if (rc == 0) rc = restart(&c, quit, err, cap);
    netip_ctl_close(&c);
    return rc;
}

/* ---- its maker's settings ---- */

static int n_defaults(const cs_camera_t *cam, const volatile int *quit, char *err, size_t cap)
{
    static const struct { const char *k; int v; } KIND[] = {
        { "General", 1 }, { "Encode", 1 }, { "Record", 1 }, { "NetServer", 1 }, { "Alarm", 1 }, { "CommPtz", 1 },
        { "Preview", 1 }, { "CameraPARAM", 1 },
        { "NetCommon", 0 }, { "Account", 0 },       /* or the recorder loses it */
    };
    netip_ctl_t c;
    int rc = login(&c, cam, quit, err, cap);
    if (rc < 0) goto done;
    rc = -1;
    cJSON *q = cJSON_CreateObject();
    for (size_t i = 0; i < sizeof KIND / sizeof KIND[0]; ++i) cJSON_AddBoolToObject(q, KIND[i].k, KIND[i].v);
    c.wait = DEFAULT_SECS;
    cJSON *r = call(&c, NETIP_MACHINE, "OPDefaultConfig", q, err, cap);
    if (!r) goto done;
    int ret = netip_ctl_ret(r);
    cJSON_Delete(r);
    if (ret == 100) rc = 0;
    else if (ret == 603) rc = restart(&c, quit, err, cap);
    else if (ret == 607 || ret == 103 || ret == 102) snprintf(err, cap, "the camera cannot restore its defaults");
    else snprintf(err, cap, ret == 107 ? "no permission" : "the camera refused (Ret %d)", ret);
done:
    netip_ctl_close(&c);
    return rc;
}

const cm_ops_t cm_netip_ops = { "netip", n_info, n_log, n_update, n_reboot, n_defaults };
