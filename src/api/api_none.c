/* SPDX-License-Identifier: GPL-3.0-or-later */
/* api_none.c — vigild built without the API (-DVIGIL_API=OFF). */
#include <stdio.h>

#include "api.h"
#include "config.h"
#include "log.h"
#include "netip_srv.h"
#include "rtsp_server.h"
#include "onvif.h"
#include "web.h"

int api_start(void)
{
    vigil_config_t c;
    config_get(&c);
    if (c.api.listen[0]) vg_log("api.listen is set, but this vigild is built without the API");
    return 0;
}

void api_stop(void) {}

int web_start(void)
{
    vigil_config_t c;
    config_get(&c);
    if (c.web.enabled && c.web.listen[0]) vg_log("web.enabled is on, but this vigild is built without the web server");
    return 0;
}

void web_stop(void) {}

int api_restart(const char *listen, char *err, size_t cap)
{
    (void)listen;
    (void)err;
    (void)cap;
    return 0;
}

int api_listening(char *listen, size_t cap, char *why, size_t wcap)
{
    if (listen && cap) listen[0] = 0;
    if (why) snprintf(why, wcap, "this vigild is built without the API");
    return 0;
}

int web_restart(const char *listen, char *err, size_t cap)
{
    (void)listen;
    (void)err;
    (void)cap;
    return 0;
}

int web_listening(char *listen, size_t cap, char *why, size_t wcap)
{
    if (listen && cap) listen[0] = 0;
    if (why) snprintf(why, wcap, "this vigild is built without the web server");
    return 0;
}

int rtsp_server_start(void)
{
    vigil_config_t c;
    config_get(&c);
    if (c.rtsp_server.enabled) vg_log("rtsp_server.enabled is on, but this vigild is built without the API's users");
    return 0;
}

void rtsp_server_stop(void) {}
void rtsp_server_apply(void) {}

int rtsp_server_listening(char *listen, size_t cap, char *why, size_t wcap)
{
    if (listen && cap) listen[0] = 0;
    if (why) snprintf(why, wcap, "this vigild is built without the RTSP server");
    return 0;
}

int onvif_start(void)
{
    vigil_config_t c;
    config_get(&c);
    if (c.onvif_server.enabled) vg_log("onvif_server.enabled is on, but this vigild is built without the API");
    return 0;
}

void onvif_stop(void) {}

int onvif_listening(char *listen, size_t cap, char *why, size_t wcap)
{
    if (listen && cap) listen[0] = 0;
    if (why) snprintf(why, wcap, "this vigild is built without the API");
    return 0;
}

int netip_server_start(const config_netip_server_t *cfg, const char *platform)
{
    (void)platform;
    if (cfg->enabled) vg_log("netip_server.enabled is on, but this vigild is built without the API, "
                             "whose users it logs in");
    return 0;
}

void netip_server_stop(void) {}
int netip_server_take(int fd, const netip_origin_t *o)
{
    (void)fd;
    (void)o;
    return -1;
}
void netip_server_drop(int via) { (void)via; }
void netip_server_recheck(void) {}
void netip_server_serial(const char *sn) { (void)sn; }
int netip_server_remotes(netip_remote_t *out, int max)
{
    (void)out;
    (void)max;
    return 0;
}
int netip_server_port(void) { return 0; }

void netip_server_apply(const config_netip_server_t *cfg) { (void)cfg; }

int netip_server_listening(char *listen, size_t cap, char *why, size_t wcap)
{
    if (listen && cap) listen[0] = 0;
    if (why) snprintf(why, wcap, "this vigild is built without the API");
    return 0;
}

void api_set_snapshots(const api_snapshot_ops_t *ops) { (void)ops; }
void api_set_stats(int (*fill)(struct cJSON *doc)) { (void)fill; }
void api_set_buzzer(int (*fn)(int on, char *err, size_t cap)) { (void)fn; }
void api_set_outputs(int (*fn)(void)) { (void)fn; }
void api_set_display(const api_display_ops_t *ops) { (void)ops; }
void api_set_display_modes(const char *const *names, int n) { (void)names; (void)n; }
void api_set_cam_tools(const api_cam_tools_t *t) { (void)t; }
void api_set_thumb(int (*fn)(int cam1, time_t t, const uint8_t *box, unsigned char **jpeg, size_t *len, char *err,
                             size_t cap)) { (void)fn; }
void api_set_frame(int (*fn)(int cam1, time_t t, int within_s, unsigned max_w, unsigned max_h, unsigned char **jpeg,
                             size_t *len, unsigned *w, unsigned *h, char *err, size_t cap)) { (void)fn; }
