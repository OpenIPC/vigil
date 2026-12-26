/* SPDX-License-Identifier: GPL-3.0-or-later */
/* channel.h — a camera channel: source -> au_norm -> decoder + recorder.
 *
 * A thread per channel opens the camera's main stream (any protocol,
 * source.h), normalizes its access units, records them as they are (into
 * the pool, rec_store.h; a board's own inputs as segment files,
 * seg_writer.h) and decodes them into the channel's tile when the
 * platform has a decoder (hal_decoder.h, sized from the stream's SPS;
 * rebuilt when the stream changes). A camera with a sub-stream has a
 * second thread for it, connected as long as the main one, whatever the
 * view: a small tile (a quarter of the screen or less) decodes the
 * sub-stream, a large one the main stream, and the main stream is
 * recorded whatever the view. Each stream keeps the GOP it is in, so a
 * switch between them (full screen and back, another page or layout)
 * decodes the new one at once instead of at its next keyframe.
 * Sources the platform displays itself (local capture) are only recorded.
 * Recording does not depend on decoding. A decoder that cannot be had (the
 * platform out of memory or decoder channels) is asked for again after a
 * while, or at once when another channel frees one. Lost connections
 * reconnect with a 1 -> 10 s back-off.
 */
#ifndef CHANNEL_H
#define CHANNEL_H

#include <stdint.h>
#include <time.h>

#include "vg_types.h"
#include "cam_addr.h"

#define CHANNEL_MAX  36

/* Where a camera's events come from (cameras[].events): its NETIP
 * connection's alarms for a netip:// camera, its own connection's events
 * for a dahua:// one, else ONVIF events
 * (CH_EVENTS_AUTO); one of them; none. CH_EVENTS_MAJESTIC: as auto, and
 * the licence plates of OpenIPC majestic's own analytics feed
 * (plate_majestic.h). */
typedef enum { CH_EVENTS_AUTO = 0, CH_EVENTS_NETIP, CH_EVENTS_ONVIF, CH_EVENTS_OFF, CH_EVENTS_MAJESTIC } ch_events_mode_t;
/* "auto", "netip", "onvif", "off", "majestic" -> mode; -1 if unknown. */
int ch_events_mode(const char *s);

typedef struct {
    /* The cameras, in tile order (cam_addr.h); NULL: an empty tile. The
     * sub-stream, shown in small tiles, is cam_addr_sub's (an RTSP
     * camera's sub_path, NETIP's and Dahua's own); none: the main
     * stream everywhere. */
    const cam_addr_t *cams[CHANNEL_MAX];
    const char *names[CHANNEL_MAX]; /* optional display names (NULL or "") */
    /* A camera in the slot but switched off (cams[] NULL): the tile
     * says "Disabled" rather than offering to add one. */
    char        disabled[CHANNEL_MAX];
    int         n;
    const char *rec_dir;            /* NULL: do not record */
    int         seg_secs;           /* segment length */
    int         keep;               /* segments kept per camera, 0 = all */
    int         allow_rootfs;       /* record onto the root filesystem too (rec_place.h) */
    int         stop_when_full;     /* record.on_full "stop": nothing deleted for space */
    uint64_t    quota_bytes[CHANNEL_MAX];   /* per camera, 0: none (seg_set_quota) */
    time_t      quota_age[CHANNEL_MAX];     /* seconds, 0: none */
    /* Where each camera's events come from (its ONVIF device service:
     * cam_addr_onvif_url). Changed without a restart of the camera's
     * streams. */
    ch_events_mode_t events[CHANNEL_MAX];
    /* Record the camera's sub-stream too (into the pool, rec_store.h):
     * its Record Mode (cameras[].record_sub) is not stop; when it is
     * auto, by the same Record week as the main stream (rec_sched.h).
     * Changed without a restart. */
    char        record_sub[CHANNEL_MAX];
    /* The camera's sound is not asked for (cameras[].audio off): its RTSP
     * audio track is not set up, NETIP audio frames are dropped. A change
     * restarts the camera's main stream. */
    char        audio_off[CHANNEL_MAX];
    /* The camera's ONVIF analytics metadata is asked for (its RTSP
     * metadata track, for the licence plates in it): cameras[].metadata
     * on, or auto with events auto or onvif. A change restarts the
     * camera's main stream. */
    char        metadata[CHANNEL_MAX];
    /* The AI detections' pictures asked of a NETIP camera over its main
     * connection (ai_push.h's AI_SUB_* bits; cameras[].ai_push). Changed
     * without a restart. */
    unsigned char ai_push[CHANNEL_MAX];
    /* The camera's clock set to the recorder's, where its protocol can
     * (cameras[].time_sync; source_t.time_sync). Changed without a
     * restart. */
    char        time_sync[CHANNEL_MAX];
} channels_config_t;

/* What a channel is doing, for the tile and the API (ch_state_name). */
typedef enum {
    CH_EMPTY = 0,                   /* no camera in this slot */
    CH_DISABLED,                    /* a camera, switched off */
    CH_CONNECTING,
    CH_LIVE,                        /* connected; video arrives (or `live` says not) */
    CH_NO_VIDEO,                    /* connected, but no video for a while */
    CH_OFFLINE,                     /* cannot be reached: refused, timed out, no route, lost */
    CH_AUTH,                        /* the camera refused the user or the password */
    CH_CODEC,                       /* its video is not H.264 or H.265 */
    CH_ERROR,                       /* anything else: `state` has the text */
} ch_state_t;

/* "empty", "disabled", "connecting", "live", "no_video", "offline",
 * "auth", "codec", "error" */
const char *ch_state_name(ch_state_t s);

/* A stream's rec_state while the recording store does not take it, from
 * the store's state (rec_store_status_t.state, an rec_pstate_t) and the
 * place it waits for: "starting" before the store is set up (its first
 * mount still going: on a slow disk, seconds; not a fault), "error" only
 * when it cannot be (channel_status_t.rec_state). */
const char *channel_rec_word(int store_state, const char *place);

/* Events a camera reports, as bits of channel_status_t.events. A type
 * is held while the camera says it goes on (a start without its stop
 * yet) and for CHANNEL_EVENT_HOLD seconds after a momentary report (a
 * line crossed, POST /api/v1/channels/<n>/events): cam_events.h. */
enum {
    CH_EV_MOTION     = 1u << 0,
    CH_EV_HUMAN      = 1u << 1,
    CH_EV_FACE       = 1u << 2,
    CH_EV_VEHICLE    = 1u << 3,
    CH_EV_LINE       = 1u << 4,     /* a line (tripwire) crossed */
    CH_EV_INTRUSION  = 1u << 5,     /* something inside a watched field */
    CH_EV_VIDEO_LOSS = 1u << 6,     /* the camera (a DVR's input) lost its picture */
    CH_EV_TAMPER     = 1u << 7,     /* covered, turned away, out of focus */
    CH_EV_ALARM_IN   = 1u << 8,     /* the camera's alarm input (a dry contact) */
    CH_EV_OTHER      = 1u << 9,     /* any other alarm the camera raises */
    CH_EV_ANIMAL     = 1u << 10,    /* an animal (a pet, a dog or a cat) the camera recognised */
    CH_EV_LOITER     = 1u << 11,    /* a person or vehicle staying in an area (the recorder's, loiter.h) */
    CH_EV_TYPES      = 12,
};
/* What a detection is: motion, or something the camera recognised in the
 * picture (rec_sched's motion slots record on any of them). */
#define CH_EV_DETECTIONS \
    (CH_EV_MOTION | CH_EV_HUMAN | CH_EV_FACE | CH_EV_VEHICLE | CH_EV_LINE | CH_EV_INTRUSION | CH_EV_ANIMAL | CH_EV_LOITER)
#define CHANNEL_EVENT_HOLD 5
/* "motion", "human", "face", "vehicle", "line_crossing", "intrusion",
 * "video_loss", "tamper", "alarm_input", "other", "animal", "loitering" (the API's names); NULL
 * past the last. */
const char *ch_event_name(int bit);
/* The bit of a name; -1 if there is none. */
int ch_event_bit(const char *name);

/* A camera of channel `idx` reports events `bits` now, each held
 * CHANNEL_EVENT_HOLD s (cam_event_report with CAM_EV_PULSE from the
 * API). Any thread. */
void channels_report_events(int idx, unsigned bits);
/* The bits still held at `now`, given when each type was last reported
 * (0: never), CHANNEL_EVENT_HOLD s each. */
unsigned channel_events_held(const time_t last[CH_EV_TYPES], time_t now);

typedef struct {
    int        configured;          /* a source is set for this tile */
    /* What the stream on screen (`view`; the main one when none is) is
     * doing, `state` has the text: a tile showing the sub-stream is live
     * whatever the main stream does, and the other way round. */
    ch_state_t status;
    unsigned   events;              /* CH_EV_* the camera reports now */
    int        live;                /* video of that stream arrived within the last 3 s */
    /* Each stream on its own: the main one (recorded; the picture in a
     * large tile) and the sub-stream (small tiles; connected all along;
     * CH_EMPTY and "" when the camera has none). */
    ch_state_t main_status, sub_status;
    char       main_state[48], sub_state[48];
    int        decoding;            /* a decoder is running */
    int        main_capped;         /* its main stream is over the Mode's largest picture: shown from
                                     * its sub-stream (channels_set_dec_cap) */
    int        main_refused;        /* no decoder for its main stream now (memory): its sub-stream shown
                                     * meanwhile, the main one tried again as others free theirs */
    int        no_decoder;          /* the tile wants a picture but the platform has no
                                       decoder for it now (memory, decoder channels);
                                       asked for again */
    char       view[8];             /* the stream on screen (or about to be): "main",
                                       "sub", or "" (off screen, or none to decode);
                                       codec, size and fps are that stream's */
    int        recording;           /* being recorded: data going into an open chunk
                                       (or a segment open, for a local input) */
    char       rec_state[24];       /* "" (no recording asked for); set up: "recording",
                                       "ready" (no segment open yet: waiting for a keyframe
                                       or the camera), "failed" (the last write failed),
                                       "disk full" (record.on_full stop), "schedule off",
                                       "stopped" (Record Mode stop),
                                       "waiting for motion" (rec_sched.h), "paused" (held
                                       for disk work, channels_rec_hold); not
                                       set up: "starting" (the store's first mount still
                                       going), "waiting for disk", "not a disk", "read-only",
                                       "error" (channel_rec_word) */
    uint64_t   rec_bytes;
    /* The sub-stream's recording (cameras[].record_sub): the same as
     * `recording`, `rec_state` and `rec_bytes`; 0 and "" when it is not
     * asked for. */
    int        sub_recording;
    char       sub_rec_state[24];
    uint64_t   sub_rec_bytes;
    vg_codec_t codec;
    unsigned   width, height, fps;  /* fps averaged over 2 s */
    /* What each stream brings in, kbit/s of video averaged over 2 s (the
     * access units as received); 0 while it does not run. */
    unsigned   main_kbps, sub_kbps;
    /* The same over about 5 minutes (the mean since it started, before
     * that); 0 while the stream is not live. */
    unsigned   main_kbps_avg, sub_kbps_avg;
    int        slow_link;           /* its pictures keep coming late, either stream's (link_late.h) */
    /* Each stream's own, whether shown or not: [0] main, [1] sub (for the
     * ONVIF server's profiles). 0 / VG_CODEC_NONE until it is known. */
    struct { vg_codec_t codec; unsigned width, height, fps, refs; } streams[2];
    /* The camera's display aspect ratio: its main stream's (size and SAR,
     * aspect_of_stream), which the screen shows a sub-stream at too; 0:0
     * until the main stream's SPS has been seen. */
    unsigned   aspect_w, aspect_h;
    /* The camera's sound (its main stream's), while it arrives (within the
     * last 3 s): codec VG_AUDIO_NONE when it has none, or audio is off. */
    vg_audio_info_t audio;
    char       host[64];
    char       name[32];            /* the configured name, else `title` */
    char       title[32];           /* what the camera calls the channel (NETIP
                                       ChannelTitle); "" when it does not say */
    char       state[48];           /* "CONNECTING", the last error, ... */
    /* A local input's camera signal (capture: its decoder chip's video
     * loss and format detection), CH_SIG_*: whether a camera is on the
     * input, whatever its encoder sends meanwhile. signal_format is what
     * the chip detected there ("AHD 1080P25"), signal_label the same for
     * people ("1080P (AHD)", analog_format_label); "" not known.
     * signal_seq moves whenever a signal with a known format comes (the
     * channel's first look at it too) or its format changes, never back
     * and never to a number another channel had: the screen names the
     * format a moment then. 0 none yet. */
    int        signal;
    char       signal_format[24];
    char       signal_label[24];
    unsigned   signal_seq;
} channel_status_t;

/* channel_status_t.signal: not known (not a local input, or the platform
 * cannot tell), no camera's signal, a signal. */
enum { CH_SIG_UNKNOWN = 0, CH_SIG_NONE, CH_SIG_ON };

/* Start every configured channel. `tiles` (may be NULL) are the screen
 * rectangles for the decoders' output, CHANNEL_MAX of them. Returns 0, or
 * -1 on a bad address (nothing is left running). */
int  channels_start(const channels_config_t *cfg, const vg_rect_t *tiles);

/* Make the running channels match `cfg`, from the thread that called
 * channels_start: a channel whose URL and recording settings are unchanged
 * keeps running (a new name is just taken over), the others are stopped
 * and started again, together. Events say what happened. Returns the
 * number of channels that could not be started. */
int  channels_apply(const channels_config_t *cfg);
/* Stop the running channels with which[i] set (their sessions ended,
 * their segments closed), so that the next channels_apply starts them
 * again: before their recordings' store numbers change (a reorder), so
 * that nothing an old session still writes lands under the new number.
 * From the thread that calls channels_apply. */
void channels_stop_slots(const char which[CHANNEL_MAX]);
void channels_stop(void);

/* Show channel i's picture in tiles[i] (CHANNEL_MAX of them; w == 0: not
 * shown), e.g. for another layout or one channel full screen. From the
 * thread that calls channels_apply. Running channels move at once, the
 * others start in their tile; sources the platform shows itself (local
 * capture) stay where the platform put them. Where the decoders do not
 * stretch to every channel (hal_caps()->dec_shown_only), a channel that
 * leaves the screen frees its decoder and gets one again when it comes
 * back, from the GOP its sub-stream kept (else at the next keyframe);
 * neither the connections nor the recording are affected. */
void channels_set_tiles(const vg_rect_t *tiles);

/* Lend the decoders and tiles of HAL channels `mask` (bit i: channel i;
 * the platform's decoder and display window numbers) to another feeder of
 * pictures: playback (playback.h) uses channels 0..3 for its tracks. The
 * live view of those channels closes its decoder now and leaves the
 * decoder, the tile and its aspect alone until channels_reclaim; the
 * connections, the GOP caches and the recording go on, so the live
 * picture is back at once afterwards. Where decoders are scarce
 * (hal_caps()->dec_shown_only), the channels off screen give theirs back
 * now too: hide the live tiles first (channels_set_tiles). From the
 * thread that calls channels_apply. */
void channels_lend(uint64_t mask);
/* 1 while HAL channel i's decoder is lent (its pictures are not the live
 * camera's). Any thread. */
int  channels_lent(int i);
/* A decoder the platform had was given back outside the channels (a
 * snapshot's decoder on the side): a channel that could not get one tries
 * again at once. Any thread. */
void channels_decoder_freed(void);

/* 1 while channel i's tile does not show its picture as it will be: the
 * stream the tile wants has not taken the decoder over yet (a switch
 * between the main and the sub-stream), or the platform's picture is
 * between two shapes (hal_display_settling). The UI covers the tile
 * meanwhile, for a short while at most. 0 for a channel off screen, lent
 * to playback, or showing itself. Any thread. */
int  channels_settling(int i);
void channels_reclaim(void);

/* The screen's size, which tile sizes are judged by: a tile of a quarter
 * of it or less shows a camera's sub-stream, a larger one its main stream.
 * Unset (0), the main stream everywhere. Before channels_start. */
void channels_set_screen(unsigned w, unsigned h);

/* The Mode's largest picture decoded (an NVR's, nvr_budget.h): a camera
 * whose main stream has more pixels than w x h shows its sub-stream at
 * every size, full screen too, as one over the decoder's own limit does
 * (status: main_capped); 0 x 0 none. Before channels_start. */
void channels_set_dec_cap(unsigned w, unsigned h);

/* The Mode's local display is not the live view (menus only, none): no
 * tile is decoded, whatever the platform could (the core's own, so every
 * platform does it alike). Before channels_start. */
void channels_set_no_tiles(int on);

/* How pictures fill their tiles (display.video_aspect): fitted at the
 * camera's display aspect ratio, black bars around (aspect.h); stretched
 * over the whole tile; or covering it at that ratio, the overflow cut off.
 * From the thread that calls channels_apply; applies at once. */
void channels_set_aspect(vg_aspect_t how);
/* ... as it is now (any thread): playback fills its tiles the same way. */
vg_aspect_t channels_aspect(void);

/* Stop recording into `dir` and everything under it (a disk about to be
 * unmounted or formatted): the channels recording there close their
 * segments and open none until channels_rec_release. Waits up to
 * `timeout_ms` for the open segments to close; returns how many are still
 * open (0: the directory is free). Any thread; one hold at a time. */
int  channels_rec_hold(const char *dir, int timeout_ms);
void channels_rec_release(void);
/* 1 while `dir` is under the directory channels_rec_hold holds: nothing
 * else (snapshots) writes there either. Any thread. */
int  channels_rec_held(const char *dir);

/* Snapshot of channel `idx` (0-based). Any thread, at any time. */
void channels_status(int idx, channel_status_t *st);
/* Channel `idx`'s sessions of the streams `streams` (bit 0 main, 1 sub)
 * connect again, as soon as they can: the camera's encoding was changed
 * (camset.h), and a new connection describes the stream afresh. The
 * recording goes on in a new piece. Any thread. */
void channels_reconnect(int idx, unsigned streams);
/* Channel `idx`'s streams `streams` (bit 0 main, 1 sub) are wanted from
 * their next keyframe on, by something the channel does not see (a
 * client of vigild's servers asking, the plate reader's one picture of
 * the main stream): the camera is asked for one now, within the limits
 * of key_req.h. Any thread. */
void channels_want_keyframe(int idx, unsigned streams);
/* Tiles in use: the last configured channel + 1. */
int  channels_count(void);

#endif /* CHANNEL_H */
