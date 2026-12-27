/* SPDX-License-Identifier: GPL-3.0-or-later */
/* cam_addr.h — where a camera is and how vigil logs in to it.
 *
 * A camera is kept as fields (cameras[] in the configuration), never as a
 * URL with the credentials in it: the user and the password go to the
 * camera only inside its protocol's login (RTSP's Authorization header,
 * NETIP's and Dahua's login messages, ONVIF's WS-Security token, HTTP's
 * Authorization header for a snapshot), each escaped the way that
 * protocol needs. So a password may hold any character but NUL.
 *
 *   protocol   "rtsp" | "netip" | "dahua" | "hikvision" | "rtmp" | "rtmps" | "hls" |
 *              "hlss" | "capture";
 *              "": no camera
 *   host, port the camera (port 0: the protocol's own, cam_default_port)
 *   user, password   one login for everything vigil asks of the camera
 *   channel    NETIP, Dahua and Hikvision: the device's channel (an NVR's
 *              or an encoder's input, a multi-sensor camera's picture);
 *              rtsp: the same channel's ONVIF profiles (snapshot, PTZ,
 *              detection, settings); capture: the local input
 *   stream     NETIP, Dahua and Hikvision: "main" or "sub", the stream of
 *              `channel` taken as this camera's main stream ("" is "main")
 *   path       RTSP: the request path and query of the main stream; RTMP:
 *              the application and the stream, /live/cam1 (a query after
 *              the stream goes with it, ?token=...)
 *   sub_path   RTSP, RTMP: the sub-stream's; "": none (NETIP, Dahua and
 *              Hikvision derive theirs: the same channel's sub-stream)
 *   HLS: hls is http://, hlss https://; `path` the playlist's path and
 *              query, its small size the sub-stream (source_hls.c)
 *   Hikvision: `port` is its RTSP port (554), whose /Streaming/Channels/N0S
 *              carries the video (hik_proto.h); ISAPI, for the rest, is on
 *              `snapshot_port` (0: 80)
 *   snapshot_path, snapshot_port   HTTP: where the camera gives a JPEG
 *              (same host and login; port 0: 80); "": none
 *   transport  Dahua: the framing of its login and calls, auto (DHIP where
 *              the device has it, else DVRIP), dvrip or dhip; the stream
 *              is DVRIP's either way
 *   onvif_path, onvif_port   its ONVIF device service (same host and
 *              login); both unset: found from the host
 *
 * Text for logs and the status (cam_addr_str) has the same shape as the
 * URLs older files kept, without the credentials. Pure C11.
 */
#ifndef CAM_ADDR_H
#define CAM_ADDR_H

#include <stddef.h>

#define CAM_USER_MAX 64                 /* bytes, with the NUL */
#define CAM_PASS_MAX 128

typedef struct {
    char protocol[12];
    char host[128];
    int  port;
    char user[CAM_USER_MAX];
    char password[CAM_PASS_MAX];
    int  channel;
    char stream[8];
    char path[256];
    char sub_path[256];
    char snapshot_path[192];
    int  snapshot_port;
    char onvif_path[96];
    int  onvif_port;
    char transport[8];              /* Dahua: "auto" ("": the same), "dvrip", "dhip" (dahua_ctl.h) */
} cam_addr_t;

/* "rtsp", "netip", "dahua", "hikvision", "rtmp", "rtmps", "hls", "hlss",
 * "capture": 1;
 * anything else 0. */
int cam_protocol_known(const char *protocol);
/* 554, 34567, 37777, 554 (Hikvision's RTSP), 1935, 443; 0 for capture and
 * the unknown. */
int cam_default_port(const char *protocol);
/* The port connected to: a->port, else the protocol's. */
int cam_port(const cam_addr_t *a);
int cam_is(const cam_addr_t *a, const char *protocol);
/* A camera to connect to: a known protocol with a host (capture: none). */
int cam_addr_set(const cam_addr_t *a);
/* NETIP and Dahua: whether `stream` asks for the sub-stream. */
int cam_stream_sub(const cam_addr_t *a);

/* The sub-stream of camera `a` as an address of its own (path = the
 * sub_path, stream = "sub"; a local input's: stream = "sub", the
 * platform's quarter-size encoder): 0, or -1 when it has none (RTSP
 * without a sub_path, NETIP, Dahua or capture whose main is the
 * sub-stream already). */
int cam_addr_sub(const cam_addr_t *a, cam_addr_t *sub);

/* Whether `a` and `b` reach the same stream with the same login (the
 * fields a source connects with; not the snapshot's or ONVIF's). */
int cam_addr_same_stream(const cam_addr_t *a, const cam_addr_t *b);
/* Everything equal. */
int cam_addr_same(const cam_addr_t *a, const cam_addr_t *b);

/* For logs, the status and the screen: "rtsp://host:554/path",
 * "netip://host:34567/?ch=0&stream=main", "dahua://...", "capture:N";
 * never the user or the password. "" for no camera. */
void cam_addr_str(const cam_addr_t *a, char *out, size_t cap);

/* Its ONVIF device service as an http URL without credentials, or ""
 * when unset (found from the host). */
void cam_addr_onvif_url(const cam_addr_t *a, char *out, size_t cap);
/* The camera is asked over ONVIF: added over it or over RTSP, which has no
 * more than the pictures. Never one with a protocol of its own, which may
 * have no ONVIF; an RTMP or HLS server only where its ONVIF is set. */
int cam_by_onvif(const cam_addr_t *a);
/* Its snapshot as an http URL without credentials, or "" when unset. */
void cam_addr_snapshot_url(const cam_addr_t *a, char *out, size_t cap);

/* An older file's or an API client's camera URL into `a`'s connection
 * fields (protocol, host, port, user, password, channel, stream, path),
 * the other fields left alone:
 *   rtsp://[user[:pass]@]host[:port]/path?query
 *   rtmp://host[:port]/app/stream[?query], rtmps://...
 *   netip://[user[:pass]@]host[:port]/[?ch=N&stream=main|extra]
 *   dahua://[user[:pass]@]host[:port]/[?ch=N&stream=main|sub]
 *   hikvision://[user[:pass]@]host[:port]/[?ch=N&stream=main|sub]
 *   capture:N
 * The credentials are taken as written (older vigil never escaped them:
 * no '%' decoding), up to the last '@' before the path. 0, or -1 with
 * `why` set (not a URL vigil reads, a field too long). */
int cam_addr_from_url(const char *url, cam_addr_t *a, char *why, size_t cap);

/* The parts of an http URL as cam_addr_from_url reads them (for the
 * older snapshot_url and onvif_url): 0, or -1. `path` gets the path and
 * query ("/" when none). An https URL is -1: vigil's HTTP client has no
 * TLS and the fields it would go into are plain http, so taking it would
 * send to a TLS endpoint, in clear, what was meant to go encrypted. */
int cam_http_split(const char *url, char *user, size_t ul, char *pass, size_t pl, char *host, size_t hl,
                   int *port, char *path, size_t pathcap);

/* The host, the user (empty: `dflt_user`, when not NULL) and the password
 * copied out, for a protocol's own login: 0, or -1 (no host, capture, a
 * field longer than its buffer). */
int cam_addr_login(const cam_addr_t *a, const char *dflt_user, char *host, size_t hl, char *user, size_t ul,
                   char *pass, size_t pl);

/* Wipe the password (a copy going out of use). */
void cam_addr_wipe(cam_addr_t *a);

#endif /* CAM_ADDR_H */
