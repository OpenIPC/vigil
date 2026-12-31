/* SPDX-License-Identifier: GPL-3.0-or-later */
/* api.h — vigild's HTTP/WebSocket API (docs/api.md).
 *
 * CivetWeb serves it on its own threads, at api.listen from the
 * configuration: JSON endpoints under /api/v1 for the status, the
 * configuration and its schema, and a WebSocket (/api/v1/ws) that pushes
 * status, events and configuration changes. The API never touches the
 * channels or the UI: it reads snapshots (channels_status, config_get,
 * events_next) and writes the configuration store, whose new generation
 * the main thread applies.
 *
 * A build with -DVIGIL_API=OFF links api_none.c instead.
 */
#ifndef API_H
#define API_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>

/* Start serving as the configuration says ("" = no API). Returns 0 when
 * serving or not configured, -1 when it could not start (logged: vigild
 * records and shows video without it). */
int  api_start(void);
void api_stop(void);

/* Stop and listen on `listen` instead (api.listen changed while running):
 * 0, or -1 with `err` (nothing listens then; the caller starts the old
 * one again, with `err` NULL, which keeps the failure reported). Main
 * thread, as api_start. */
int  api_restart(const char *listen, char *err, size_t cap);
/* 1 while the API listens, with `listen` what on and `why` the last move
 * that failed ("" if none); 0 with `why` it does not listen (off, the
 * port in use, ...). Any thread. */
int  api_listening(char *listen, size_t cap, char *why, size_t wcap);

/* Snapshots: taking one is the app's (src/app/snapshot.c: the camera, or
 * the platform's decoded picture), set before api_start; without it the
 * snapshot endpoints answer 503. Each as snapshot.h's snapshot_take and
 * snapshot_save, the source by name ("auto", "camera", "nvr"). */
typedef struct {
    int (*take)(int ch, const char *source, unsigned char **jpeg, size_t *len, char *used, size_t ucap,
                int *status, char *err, size_t cap);
    int (*save)(int ch, const char *source, char *name, size_t ncap, char *used, size_t ucap, int *status,
                char *err, size_t cap);
    /* take at a size (w, h: 0 as it is; one alone keeps the shape) and
     * quality (1..100, 0 the configured one), as snapshot_take_sized:
     * *ow, *oh the size made (0 when unknown: the camera's own). */
    int (*take_sized)(int ch, const char *source, unsigned w, unsigned h, int quality, unsigned char **jpeg,
                      size_t *len, unsigned *ow, unsigned *oh, char *used, size_t ucap, int *status, char *err,
                      size_t cap);
} api_snapshot_ops_t;
void api_set_snapshots(const api_snapshot_ops_t *ops);

/* Operation -> Status's samples (src/app/status_json.c) for GET
 * /api/v1/system/stats: fills a JSON object, 0 or -1 (none yet). Set
 * before api_start; without it the endpoint answers 503. */
struct cJSON;
void api_set_stats(int (*fill)(struct cJSON *doc));

/* A recording's picture around a detection (src/app/rec_thumb.c's
 * rec_thumb_get), for GET /api/v1/ai/thumb; without it that answers 503. */
void api_set_thumb(int (*fn)(int cam1, time_t t, const uint8_t *box, unsigned char **jpeg, size_t *len, char *err,
                             size_t cap));
/* A recording's whole picture at a size (GET /api/v1/ai/frame; the app's
 * is rec_thumb.h's rec_thumb_frame). */
void api_set_frame(int (*fn)(int cam1, time_t t, int within_s, unsigned max_w, unsigned max_h, unsigned char **jpeg,
                             size_t *len, unsigned *w, unsigned *h, char *err, size_t cap));

/* A JPEG decoded into XRGB8888 at most max_w x max_h (src/app/jpeg_dec.c's
 * jpeg_dec_xrgb), for a picture given to POST /api/v1/ai/faces/search;
 * without it such a picture is refused (422). */
void api_set_jpeg_dec(int (*fn)(const uint8_t *jpg, size_t len, int max_w, int max_h, uint32_t **px, int *w, int *h));

/* A kept picture made small for a list (src/app/rec_thumb.h's
 * rec_thumb_small), for ?small=1; without it, or where it makes none, the
 * picture itself is sent. */
void api_set_small(int (*fn)(const char *name, const uint8_t *jpg, size_t len, uint8_t **out, size_t *out_len));

/* The buzzer (src/app/buzzer.c's app_buzzer) for POST
 * /api/v1/alarms/buzzer_test; without it that answers 503. */
void api_set_buzzer(int (*fn)(int on, char *err, size_t cap));
/* How many alarm outputs the recorder has (buzzer.h's app_alarm_outs), for
 * GET /api/v1/alarms. */
void api_set_outputs(int (*fn)(void));

/* The output for /api/v1/system/display (docs/api.md): the display HAL
 * is the main thread's, so the app (src/app/disp_api.c) carries each call
 * over to it and waits for the answer. Modes are display.output's keys:
 * "1920x1080@60", "auto". Without them the endpoints answer 503. */
typedef struct {
    char in_use[24];                /* the output's mode now; "" none */
    char auto_mode[24];             /* what "auto" stands for now */
    int  monitor;                   /* 1: auto is the monitor's own; 0: the board's default */
    char trying[24];                /* the mode being tried ("" none) ... */
    char old[24];                   /* ... the one it goes back to ... */
    int  left_s;                    /* ... in this many seconds */
} api_display_t;
typedef struct {
    int (*info)(api_display_t *out);
    /* Switch to `output` for `secs` seconds unless kept: 0 trying; 1
     * nothing to look at (the mode in use already, or one the board takes
     * only when it starts again: the output as it is), to be saved at
     * once; -1 with `err` (409: another try under way, 400 the rest in
     * *status). */
    int (*try_mode)(const char *output, int secs, int *status, char *err, size_t cap);
    /* End the try: keep it (its output in `out`, to be saved), or go back. 0, or -1: none under way. */
    int (*keep)(char *out, size_t cap);
    int (*undo)(void);
} api_display_ops_t;
void api_set_display(const api_display_ops_t *ops);

/* Channels' Preview and Diag, the app's (src/app/cam_tools.c): one of
 * each at a time, shared with the screen. Without them their endpoints
 * answer 503. */
typedef struct {
    int  (*preview_start)(const char *device, const char *user, const char *pass, char *err, size_t cap);
    void (*preview_state)(struct cJSON *o);
    int  (*preview_jpeg)(unsigned char **out, size_t *len);    /* malloc'd; -1 none yet */
    void (*preview_stop)(void);
    int  (*diag_start)(int ch, char *err, size_t cap);         /* 0-based */
    void (*diag_state)(struct cJSON *o);
    void (*diag_stop)(void);
} api_cam_tools_t;
void api_set_cam_tools(const api_cam_tools_t *t);
/* The output's modes (hal_display_modes, read by the main thread after
 * hal_init) as display.output names them ("1920x1080@50"), for GET
 * /api/v1/status's platform.display_modes and the web's Output. Set
 * before api_start; at most API_DISPLAY_MODES are kept. */
#define API_DISPLAY_MODES 16
void api_set_display_modes(const char *const *names, int n);
/* The ops set (the NETIP server takes its snapshots the same way); NULL none. */
const api_snapshot_ops_t *api_snapshot_ops(void);

#endif /* API_H */
