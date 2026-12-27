/* SPDX-License-Identifier: GPL-3.0-or-later */
/* cam_maint.h — looking after a camera from the recorder (docs/api.md,
 * Camera settings; docs/ui.md, IPC Settings, Maintenance and Info): what
 * it is (model, firmware, build date), the log it keeps, whether its
 * maker has a newer firmware for it, a reboot, its settings put back to
 * its maker's.
 *
 * Only asked for by a user. The camera looks for a newer firmware on its
 * own server and says what it found: nothing is downloaded or installed.
 *
 * Protocols sit behind cm_ops_t, as camset.h's do: NETIP
 * (cam_maint_netip.c), Dahua's own (cam_maint_dahua.c) and Hikvision's
 * ISAPI (cam_maint_hik.c). A camera is asked in the one it was added
 * with, and in no other.
 *
 * cm_info, cm_log, cm_update, cm_reboot and cm_defaults block for seconds, on a
 * connection of their own; the screen asks through cm_request / cm_poll
 * (a worker, one thing at a time, the latest asked for wins). */
#ifndef CAM_MAINT_H
#define CAM_MAINT_H

#include <stddef.h>

#include "camset.h"

typedef struct {
    char model[64], hardware[64], firmware[80], built[32], serial[48];
    char mac[24], ip[48];
    char time[24];                      /* the camera's clock, "YYYY-MM-DD HH:MM:SS" */
    long long run_min;                  /* minutes it has run; -1 not said */
} cm_info_t;

/* A line of the camera's log. Newest first in a list. */
typedef struct {
    char time[20], type[24], user[24], text[128];
} cm_log_t;
#define CM_LOG_MAX  500                 /* the newest kept */
#define CM_LOG_DAYS 30

typedef struct {
    int       newer;                    /* 1: its server has a newer one; 0: it found none */
    char      version[96], date[32], notes[512];
    long long size;                     /* bytes, 0 not said */
} cm_update_t;

/* Channel `ch`'s (0-based) camera. 0, or -1 with `err`. */
int cm_info(int ch, cm_info_t *out, char *err, size_t cap);
/* Its log of the last `days` days, today the first: at most `max` lines
 * into `out`, their number into *n. */
int cm_log(int ch, int days, cm_log_t *out, int max, int *n, char *err, size_t cap);
int cm_update(int ch, cm_update_t *out, char *err, size_t cap);
/* Restart it: 0 once it took the command (its stream comes back by itself). */
int cm_reboot(int ch, char *err, size_t cap);
/* Its settings back to its maker's, but its address and its users: it
 * stays where it is and takes the same password. A camera that needs it
 * restarts. */
int cm_defaults(int ch, char *err, size_t cap);

/* ---- the screen's worker ---- */

enum { CM_INFO = 1, CM_LOG, CM_UPDATE, CM_REBOOT, CM_DEFAULTS };
typedef enum { CM_IDLE = 0, CM_BUSY, CM_DONE, CM_FAILED } cm_state_t;
typedef struct {
    unsigned    id;                     /* cm_request's */
    int         ch, what;
    cm_state_t  state;
    char        error[160];
    cm_info_t   info;
    cm_update_t update;
    int         n_log;                  /* cm_poll_log's lines */
} cm_result_t;
/* Queue it, in place of one still waiting: its id, 0 when it cannot be. */
unsigned cm_request(int ch, int what, int days);
/* The last one asked for. */
void cm_poll(cm_result_t *out);
/* Its log's lines from `from`, at most `max`: how many. */
int cm_poll_log(int from, cm_log_t *out, int max);
/* Nobody looks any more: what was found is forgotten. */
void cm_forget(void);
void cm_shutdown(void);

/* ---- the backends ---- */

/* Each: 0, -1 failed (`err`). */
typedef struct {
    const char *name;
    int (*info)(const cs_camera_t *cam, const volatile int *quit, cm_info_t *out, char *err, size_t cap);
    /* Lines with a time in from..to ("YYYY-MM-DD HH:MM:SS"), oldest first,
     * each given to `line` (0 stops). */
    int (*log)(const cs_camera_t *cam, const volatile int *quit, const char *from, const char *to,
               int (*line)(void *u, const cm_log_t *l), void *u, char *err, size_t cap);
    /* NULL: such a camera cannot look. */
    int (*update)(const cs_camera_t *cam, const volatile int *quit, cm_update_t *out, char *err, size_t cap);
    int (*reboot)(const cs_camera_t *cam, const volatile int *quit, char *err, size_t cap);
    int (*defaults)(const cs_camera_t *cam, const volatile int *quit, char *err, size_t cap);
} cm_ops_t;
extern const cm_ops_t cm_netip_ops, cm_dahua_ops, cm_hik_ops;
/* Tests: this one instead (NULL: the real one again). */
void cm_set_ops_for_tests(const cm_ops_t *ops);

/* ---- NETIP's wire (pure, for tests) ---- */

struct cJSON;
/* SystemInfo (1020) into `o`. */
void cm_netip_sysinfo(const struct cJSON *si, cm_info_t *o);
/* One element of OPLogQuery; its Position into *pos. 0, -1 not one. */
int cm_netip_log_line(const struct cJSON *e, cm_log_t *l, int *pos);
/* OPVersionReq's answer: 0, or -1 with `err`. */
int cm_netip_version(const struct cJSON *doc, cm_update_t *o, char *err, size_t cap);

/* ---- Hikvision's wire (pure, for tests) ---- */

/* deviceInfo, status and time; any may be empty. */
void cm_hik_info(const hx_doc_t *dev, const hx_doc_t *status, const hx_doc_t *time, cm_info_t *o);
/* One searchMatchItem of its log: 0, -1 not one. */
int cm_hik_log_line(hx_el_t e, cm_log_t *l);

/* ---- Dahua's wire (pure, for tests) ---- */

/* The answers' params: getDeviceType, getSoftwareVersion,
 * getHardwareVersion, getSerialNo, getNetInterfaces, getUpTime,
 * getCurrentTime; any may be NULL. */
void cm_dahua_info(const struct cJSON *type, const struct cJSON *sw, const struct cJSON *hw, const struct cJSON *sn,
                   const struct cJSON *net, const struct cJSON *up, const struct cJSON *now, cm_info_t *o);
/* One of log.doFind's items: 0, -1 not one. */
int cm_dahua_log_line(const struct cJSON *e, cm_log_t *l);

#endif /* CAM_MAINT_H */
