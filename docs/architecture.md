# Architecture

vigil is one program, `vigild`, that turns a cheap recorder board into a
DVR/NVR: it takes video from cameras, shows it on the HDMI output in a
grid of tiles with a mouse and keyboard UI on top ([ui.md](ui.md)), and records
the streams to disk. The same source tree builds for very different hardware. This page
explains how the code is split so that this works.

## Terms

- **DVR** (digital video recorder): cameras are wired straight into the
  board (analog, through a video decoder chip); the board digitises,
  shows and *encodes* the video.
- **NVR** (network video recorder): cameras are on the network and already
  send compressed H.264/H.265; the board *decodes* them for display and
  stores the compressed stream without re-encoding.
- **Access unit (AU)**: one compressed picture plus the units that belong
  with it, in Annex-B form (each unit prefixed by `00 00 00 01`).
- **Keyframe**: an AU that decodes on its own (IDR). Every other picture
  depends on earlier ones, so decoding and recording can only start at a
  keyframe.
- **Parameter sets**: SPS/PPS (H.264) and VPS/SPS/PPS (H.265), small units
  that describe the stream. A decoder cannot start without them, and the SPS
  also gives the picture size and how many reference frames the decoder must
  keep.
- **HAL** (hardware abstraction layer): the small set of C functions every
  platform implements (`src/hal/`).
- **Platform**: one implementation of the HAL for a SoC family, picked when
  the program is built.

vigil does not have fixed "DVR" and "NVR" modes. Each tile is a **channel**
with one source. A network source is decoded if the platform has a decoder.
A local input is recorded if the platform has an encoder. So the role
follows from the hardware plus the configuration, and a board that has both
decoder and capture inputs can mix the two.

## Layers

```
            src/app      vigild: command line, channels, UI or status loop
               |
   +-----------+------------+----------------+
   |                        |                |
src/core                 src/ui           src/api      HTTP/WebSocket API
 channel  source/*  au_norm  sps          (CivetWeb, crypt)
 rec_store/pool  mp4  playback  events  net
 config  schema                LVGL app: live view, menus, schema-driven
                               settings; sees only ui_model.h and hal_ui.h
   |                        |                |
   +-----------+------------+----------------+
               |
            src/hal        hal.h, hal_decoder.h, hal_display.h,
               |           hal_capture.h, hal_ui.h — declarations only
               |
          src/platform/<name>   generic | hisilicon/hi3536dv100 |
                                hisilicon/hi3520dv200 | rockchip | intel
                                (drm/: KMS output, UI plane and the
                                mosaic compositor, shared by the
                                platforms that compose into one plane;
                                x86/: the decoder through libavcodec's
                                hwaccel, any device)
```

Rules that keep the layers apart:

- `src/core` is plain C11 + POSIX. It never includes a vendor header and
  never uses `#ifdef` to test which platform it is on. It builds and runs
  its tests on any Linux host. CI runs them on x86.
- `src/ui` only knows LVGL and `hal_ui.h`. What it shows and changes comes
  through `ui_model.h`, which `src/app/ui_bridge.c` fills from the core.
- `src/api` knows CivetWeb, `crypt(3)` and the core's public headers. It
  reads snapshots and writes the configuration store; it never drives the
  channels or the UI itself. What it asks of a camera (discovery's jobs,
  a PTZ command) is queued for a thread of the core's that does it. The
  web interface's server (`web.c`, [web.md](web.md)) serves the API's own
  handlers as each session's user, and its live view (`web_live.c`)
  remuxes stream taps into fMP4 for the browsers' Media Source Extensions.
  Its zero channel gets the screen's pictures and hands the browser's input on through `kvm.h`,
  which the app implements (`src/app/kvm.c`): the pictures are composed
  from LVGL's flushes and the platform's `hal_display_grab` (the UI kept
  only as YUV and coverage, and of a viewer's last picture only a sum per
  block: at 1280x720 about 3.5 MiB, and 0.1 for each viewer), the input
  goes into the evdev reader as one more mouse and keyboard. The NETIP
  server (`netip_srv.c`) takes the cameras' access units from stream taps
  (`stream_tap.h`) and passes them on unchanged. Snapshots are the app's
  too (`src/app/snapshot.c`, set with `api_set_snapshots`): a camera's own
  JPEG comes through the core (`snap_cam.c`, compressed bytes like an
  access unit), the recorder's own picture stays in the platform until it
  is a JPEG (`hal_display_still`, then `jpeg_enc.c` in the app).
  The zero channel's video stream ([api.md](api.md#zero-channel)) is the
  same rule: the platform reads its output back and encodes it
  (`hal_zero.h`), and only its access units reach the core
  (`zero_stream.c`), which serves them through a stream-tap slot past the
  cameras' (`STREAM_TAP_ZERO`): RTSP `/ch0`, `/live` camera 0. It is no
  channel: nothing records or decodes it. The app starts and stops it as
  the configuration says (`main.c`, `apply_zero`), within the Mode's
  budget (`chmode_check_zero`); its JPEG encoder takes the zero channel's
  whole pictures (`hal_zero_jpeg`, `kvm_enc.c`).
- A platform provides every HAL function. Functions it cannot support
  return an error, and `hal_caps()` reports what it can do. The core reads
  those capabilities at run time and does not assume them.
- CMake picks exactly one platform (`-DVIGIL_PLATFORM=…`) and links its
  files into `vigild`. Nothing is loaded at run time: a plugin
  ([plugins.md](plugins.md)) is a program of its own, spoken to over a
  socket (`src/sys/mgmt_plugin.c`).
- Vendor SDKs, kernel modules and libraries stay outside the repository.
  Their paths are given to CMake or to the scripts.

## Data path of one channel

```
 source (protocol: rtsp | netip | dahua | capture)
    |  Annex-B access units, as the protocol delivers them
    v
 au_norm  -- parameter-set cache, waits for a keyframe, SPS -> size/refs
    |
    +--> hal_dec_* (if the platform decodes and the source is not shown
    |               by the platform itself) --> tile on screen
    |
    +--> rec_store (if recording) --> writer thread --> <dir>/pool/c<n>.mp4
                                                        <dir>/index/...
```

Each channel runs on its own thread (`src/core/channel.c`). The thread:

1. Creates the source from the camera's address (`cam_addr.h`: protocol,
   host, port, user, password and the protocol's own fields). The
   protocol picks the driver (`src/core/source/source.c`).
2. Opens it. On failure it retries with a back-off growing from 1 to 10
   seconds.
3. Calls the driver's `poll` in a loop. The driver hands back complete
   access units.
4. Runs each AU through the **normalizer** (`au_norm.c`). It makes AUs from
   every protocol look the same:
   - Each keyframe gets every parameter set seen so far. Some cameras send
     them only once or out of band (in the RTSP SDP), so the normalizer
     caches them and adds the ones a keyframe lacks. It cannot invent sets
     the camera has not sent yet.
   - Units without a picture, which some cameras send as their own
     "frame", are merged into the next picture.
   - Nothing is passed on before the first keyframe, or after a gap until
     the next one.
   - The SPS gives the stream's size and reference count.
   It reads the NAL units only up to the first slice: the parameter sets
   come before it and the slice says whether the picture is a keyframe, so
   the slice data, nearly every byte, is not scanned. Every byte the
   recorder and the web live view copy is scanned once for start codes
   (`au_nals_t`), looking at every third byte where none can begin.
5. Feeds the result to the decoder and the recorder independently.
   Recording does not depend on decoding: a stream the board cannot decode
   is still stored.

The decoder is created from the SPS information (size, references), so
each channel gets only the memory it needs. When the SPS changes, the
decoder is rebuilt. If the HAL drops an AU (`hal_dec_send` fails), the
channel stops feeding the decoder until the next keyframe, because the
pictures after it would refer to a picture the decoder never got.

### Main stream and sub-stream

A camera can have a second session: its **sub-stream** (RTSP's
`sub_path`; NETIP and Dahua derive theirs, the same channel's sub-stream,
`extra` in NETIP), a second thread with its own
source and normalizer. Both sessions run, and reconnect with the same
back-off, for as long as the channel does, whatever is on screen: the main
one carries the camera's events and the recording, the sub-stream is there
the moment a small tile wants it. Each session keeps its own state; the
channel's status is the state of the one whose picture is on screen (the
decoder's holder, else the one the tile waits for), and the status carries
the main and the sub-stream's states besides, so a main stream that fails
while a small tile shows the sub-stream is said there, not as "No video"
on the tile. The tile decides which one is
decoded (`channels_set_tiles`): a tile of a quarter of the screen or less
shows the sub-stream, a larger one or full screen the main stream; a
channel off screen, where the platform's decoders are scarce
(`dec_shown_only`), neither. The channel's one decoder belongs to one
session at a time, and the wanted one takes it over at once, without
waiting for its camera's next keyframe (1-4 s on most cameras): each
session keeps the GOP it is in (`gop_cache.c`: the access units since the
last keyframe, as `au_norm` hands them out: a reference to each one's
shared block, `au_blk.h`, the one the recorder keeps too), the sub-stream always and the
main stream while its tile is on screen (only such a tile can go full
screen). At its next access unit after the view changes the wanted session
opens the decoder at the cached keyframe, feeds it the GOP so far and goes
on live; the platform decodes the cached pictures as fast as it can.
Shown, they would run: people walk faster for a moment. More than three of
them are sent between `hal_dec_catch_up` on and off, and the platform
decodes them without showing them; the tile is settling meanwhile
(`hal_display_settling`: the UI covers it after a layout change), and shows
again within a few pictures of the present. How each one hides them:

- SigmaStar: the decoder bound to nothing, its pictures taken and dropped.
- Intel, Rockchip: kept aside by the mosaic, the newest alone (`mosaic.c`).
- Xiongmai: decoded with no output; the decoder's queue, six pictures
  otherwise, takes the whole GOP.
- Novatek: the window opened hidden, shown when the eight pictures the
  decoder can still have waiting are through, their time worked out.
- HiSilicon: the VO channel hidden until the decoder has nothing left.

Where a platform sees each picture come out, `catch_up.h` says when: three
pictures behind, none for 60 ms, no nearer for six pictures (some the
decoder made nothing of), or 1.5 s at most. Full screen and
back, another page or layout all switch that way. Without a GOP to start
from (dropped, or the stream just connected) the wanted session takes the
decoder at its keyframe as before, and the other keeps feeding it until
then, so the picture stays up through a switch; a channel that comes on
screen full size, whose main stream's GOP was not kept, shows its
sub-stream's meanwhile. A GOP may take 1 MiB (sub-stream) or 4 MiB (main
stream), and all of them a share of the board's RAM (24 MiB at most; see
[Memory budgets](#memory-budgets)): one that outgrows
either is dropped until the next keyframe, and a switch to it waits for
that keyframe. A camera has at most two connections; full screen, the
display and the recording share the main one. A view change never touches
the main session, so recording goes on unbroken in the same chunk.

The same access units go to vigild's own servers, which pass the cameras
on to other clients (`stream_tap.c`): a server opens a tap on a channel's
main or sub-stream and its callback gets each AU on the session thread
(it copies and returns; it must never block the camera). A tap that opens
mid-GOP gets the GOP so far first, so a client starts at a keyframe at
once. An open tap keeps its stream's GOP like a tile on screen does, and
while a server listens (`stream_tap_standby`) every stream's GOP is kept
as long as the caches hold less than half their budget, so the decoders'
GOPs come first. A tap outlives its camera's reconnects and goes on at
the next keyframe. A keyframes-only tap (`stream_tap_open_keys`) gets the
stream's keyframes alone, as they come, and keeps no GOP: the recorder's
plate reader takes a main stream's picture that way, one keyframe now and
then ([detection.md](detection.md#licence-plates)), so a 4K main stream
costs it nothing between them. The RTSP server ([rtsp.md](rtsp.md)) is the first such
server: its tap packetizes each AU once into a ring of RTP packets, which
its own thread sends to every client of the stream.

**Viewers share the pictures.** What waits for a network viewer (a NETIP
client, a browser's live view, an RTSP stream's ring) is references to the
session's own block of each AU (`au_blk.h`, the one the recorder and the GOP
cache keep), never a copy: each server adds its headers as it sends
(`src/core/view_mem.h`). A block is counted against the viewers' budget
once, however many hold it, so a second viewer of the same 16 cameras costs
its connections and the sending, not their pictures again. There is no
limit on streams or viewers for memory's sake: a viewer that falls behind
loses pictures up to the next keyframe, and while over half the budget is
taken one that already holds something may only grow to its part of it. The
servers' connections are bounded (256 NETIP, 160 RTSP, 16 browsers) to keep
the process its file descriptors, which the recordings need first.
Recordings played over RTSP share nothing (each has a reader and a buffer of
its own) and so keep a limit: 8 at once, up to 24 with more RAM.
`tests/viewers_test.py` plays every main and sub-stream of 36 cameras to two
NETIP clients, the sub-streams to an RTSP client and a browser as well, and
stalls another client beside them.

Where nothing kept a GOP to start from, the camera is asked for a keyframe
rather than waited for, up to a whole GOP (`key_req.c`): a stream joined
mid-GOP or after a loss (`au_norm` still waiting for one), a tile whose
stream has no GOP to start from or whose decoder dropped a picture or was
opened again, a server's client that opened with no GOP (`stream_tap_feed`
says so), a device tested from the Channels page, and anything else
through `channels_want_keyframe` (any thread: the NETIP server's own
1562, the ONVIF server's `SetSynchronizationPoint`, the plate reader's
one main-stream picture to come). Any of them only sets the stream's wish
(`key_req_want`); the session thread asks between two polls
(`source_keyframe_tick`, the driver's `keyframe` call), in the camera's
protocol:

| Camera | How it is asked |
|---|---|
| NETIP | msgid 1562 (XM's `OPForceIframe`) on the stream's connection, the channel in header byte 12 and the stream (0 main, 1 extra) in byte 13, answered 1563 `Ret` 100; another `Ret` counts as unanswered (XM cameras say `Ret` -1 now and then, even to a connection's first request, and take the next) |
| RTSP | RTCP feedback when the SDP offers it for the video (`a=rtcp-fb: ... ccm fir`, else `nack pli`; RFC 5104, 4585), after an empty receiver report on the interleaved RTCP channel; otherwise ONVIF's `SetSynchronizationPoint` of the stream's profile (the one whose `GetStreamUri` is the path played, else the slot's; Media, and Media2 where Media does not take the call; the device service found as for snapshots), on a thread of its own |
| Dahua | JSON-RPC `devVideoEncode.factory.instance` `{channel, stream}` once a connection, then `devVideoEncode.setIFrame` on that object; their answers read by the poll, never waited for |
| Hikvision | ISAPI `PUT /ISAPI/Streaming/channels/<id>/requestKeyFrame`, on a thread of its own ([hikvision.md](hikvision.md)) |
| `capture:N` | the platform's encoder (`hal_cap_force_idr`: HiSilicon `HI_MPI_VENC_RequestIDR` with `bInstant`, `RequestIDRInst` on Hi3520DV200's MPP, Novatek `HD_VIDEOENC_PARAM_OUT_REQUEST_IFRAME`; nothing where the platform has no encoder of its own) |

The requests are bounded per stream whoever wants them: one a second at
most, twelve a minute; each waits 1.5 s for its keyframe before the next
(from when it has gone: an HTTP request's lookup is not counted; one that
could not go is neither counted nor forgotten).
A camera that lets three in a row go unanswered, or says it cannot, is
not asked again on that connection (said once in the log), and the
stream goes on as before. Each answered one is logged with its delay
("CAM3 sub: keyframe 41 ms after asking (NETIP OPForceIframe)"), and a
tile that had to wait for one says how long ("CAM8 sub: decoding at a
keyframe, 2057 ms after its tile wanted one").

A decoder the platform cannot give (out of media memory or decoder
channels) is retried after 10 s, or as soon as another channel closes its
decoder.

### Sound

A camera's sound comes with its main stream (`source_t.audio`, set by the
channel unless `cameras[].audio` is `off`): the RTSP source sets up the
SDP's first audio track vigil takes on interleaved channels 2-3, the NETIP
source takes the `0x1FA` frames between the pictures. Codecs: G.711 A-law
and µ-law, AAC (RFC 3640 AAC-hbr over RTSP, ADTS frames over NETIP) and
Opus (RFC 7587); anything else (G.726, L16, MP4A-LATM) is named once in
the log and the video goes on alone, as it does when the camera refuses
the audio SETUP or sends malformed packets. Only video holds off the
no-data reconnect.

Frames (`vg_audio_t`: a G.711 block, an AAC access unit or an Opus packet,
with its `vg_audio_info_t`) are stamped on the **video's clock**
(`av_sync.c`): over RTSP from both tracks' RTCP sender reports (which RTP
time is which wall-clock time), checked against when the frame arrives;
before the reports, or when they are more than 500 ms off what arrives,
from the arrival anchored to the newest picture's and then counted on by
the samples. NETIP has no times: its pictures are stamped as they arrive
and its sound counted by samples from its first frame's arrival.

The channel hands the frames to the audio taps (`stream_tap_open_av`) on
the session thread, as it does the pictures, and says what the camera
sends in its status (`channel_status_t.audio`, the API's
`channels[].audio`):

```
 source --(audio frames, on the video's clock)--> channel on_audio
     +--> RTSP server: a second track in the stream's ring
     +--> NETIP server: 0x1FA frames between the pictures
     +--> audio_out: the one camera heard on HDMI (below)
     +--> rec_store: track 2 of the recording's chunks
```

**Playing** (`audio_out.c`) is one camera at a time, never mixed: the one
the UI selects (full screen, or the tile picked; [ui.md](ui.md)). Its
frames go from an audio tap into a short queue (the camera's thread copies
and returns); a thread of its own decodes them (`audio_dec.c`: G.711
tables; AAC with faad2 and Opus with libopus, each optional when vigild
is built), resamples to 48 kHz stereo (`resample.c`: polyphase
windowed-sinc, 24 taps a phase) and writes them to the platform
(`hal_audio.h`), which plays them on HDMI and its line out. Lost frames
become silence so the sound keeps its time; a queue more than 400 ms
ahead of the output (a camera's clock faster than the output's) drops
frames; an output that fails is opened again 10 s later. The volume is
the platform's (`hal_audio_set_volume`). `vigild -a CH:WAV` writes the
sound into a WAV file instead, for tests and boards without sound.

Decoders and licences: vigil is GPL-3.0-or-later; faad2 is
GPL-2.0-or-later and libopus BSD, both compatible. fdk-aac is not used:
its licence is not GPL-compatible. A build without faad2 or libopus still
receives, serves and (with the recording store) records AAC and Opus; only
the HDMI output cannot play them.

Recorded: the main stream's sound is track 2 of its chunks
([recording.md](recording.md#the-sound)), in every export, and in the MSE
fragments when a browser plays it (AAC, Opus; G.711 is left out there).
Not done: sound in the browser's live view (AAC and Opus play in MSE,
G.711 needs transcoding, e.g. to Opus).

**Talking to a camera** (two-way audio, `talk.c`) goes the other way: a
voice, from a browser's microphone (the talk WebSocket, `api_talk.c`) or
the recorder's own audio input (`hal_audio_in_*`, `src/app/talk_local.c`,
the screen's talk chip), to the camera's speaker:

```
 voice (PCM, 8..48 kHz) --talk_write--> resample to 8 kHz --> queue (600 ms at most)
     worker: a frame every 20 ms --> G.711 (audio_enc.c) --> backend:
         netip: OPTalk Claim + Start, 0x1FA frames in 1432 messages (talk_netip.c)
         onvif: RTSP back channel, RTP on its interleaved channel (talk_rtsp.c)
```

One talker per channel (the next is told who), on a connection of its
own, so the channel's stream and its sound go on; the backend is chosen
like PTZ's (`cameras[].talk`). [api.md](api.md#talk) has the wire formats.

### The picture's shape

By default (`display.video_aspect: stretch`) a picture is stretched over
its whole tile (or the full screen), whatever its shape. With `fit` it is
shown at its camera's display aspect ratio, fitted inside its tile and
centred, with black bars where the shapes differ, and with `fill` at that
ratio covering the tile (`aspect.c`, the same geometry on every platform).
In `fit` and `fill` the ratio is not
the coded size's: D1 and CIF sub-streams (704x576, 720x576, 704x480,
352x288) are anamorphic, so a sub-stream is shown at its **main stream's**
ratio, which the main session (always running) knows from its SPS; then
the sub-stream and the main stream look the same, and full screen and back
do not change the picture's shape. Before the main stream's SPS has been
seen, or for the main stream itself, the stream's own size times the
sample aspect ratio its SPS's VUI gives (1:1 when it gives none). A ratio
within 2 % of a common one (16:9, 4:3, 16:10, 5:4, 3:2, 1:1, 2:1, 32:9) is
taken as that one: 800x448 or an uncropped 1920x1088 is 16:9. The core
tells the platform the ratio before a decoder opens and whenever it
changes (`hal_display_set_aspect`), with how the picture fills the tile:
`stretch` (no ratio) over the tile whatever its shape, `fit` inside it,
and `fill` keeping its shape and covering the whole tile, the part that
overflows cut off, centred (`aspect_crop`: a 4:3 camera in a 16:9 tile
loses a strip at the top and at the bottom).

### Recording

The design is [recording.md](recording.md): a pool of pre-allocated chunk
files on the recording target, each a fragmented MP4 of one camera's
stream, used as a ring, with an index of its own. `rec_store.c` runs it.
The main session hands each access unit to `rec_store_put` after the
schedule and the hold say it may: a reference to the AU's shared block
(`au_blk.h`, the one the GOP cache holds; no copy), its parameter sets
found beside it, into a bounded queue (~10 s
of what comes in, from 4 MiB to a share of the RAM, 24 MiB at most). The session thread never waits on the disk;
a stream whose AU does not fit drops to its next keyframe, the gap marked.
One writer thread empties the queue into the pool (`rec_pool.c`; each NAL
unit written after its 4-byte length straight from the block, one
`pwritev` an AU, `vg_io.h`): it maps
the camera's timestamps onto the wall clock, cuts a fragment at each
keyframe, writes the samples as they come and the fragment's `moof` into
room kept before them, closes a chunk when the next GOP would not fit or
the format changes, and every `record.flush_s` syncs the chunks and then
the journal. A background thread creates the chunk files still wanted
and rebuilds a lost index. Readers (`rec_read.c`, the API's `record/`
endpoints) take the chunk table and open chunks' fragment tables under
the pool's lock and read the chunk files themselves.

Playback on the screen (`playback.c`, docs/recording.md "On the screen")
is a player of up to `PLAY_TRACKS` (every channel) tracks on one clock,
their queues sharing a few MB: a reader thread reads each
track's fragments (`rec_q_plan`, `rec_q_read`) a few seconds ahead,
turns the samples back into Annex-B access units with the init segment's
parameter sets before each keyframe, and queues them; a feeder thread
moves the clock at the speed and hands each picture to its decoder when
the clock reaches it, holding the clock for a track whose reader is behind
and jumping over gaps in every track. The core's player knows no HAL: the
app's bridge (`src/app/ui_play_bridge.c`) gives it the HAL's decoders on
channels the live view lends (`channels_lend`: the live sessions close
those decoders and leave them, their tiles and their aspect alone until
`channels_reclaim`; connections, GOP caches and recording go on).

What is recorded is the normalizer's output, so it is not a byte-for-byte
copy of the network data: picture-less units are merged into the next
picture, and anything before the first keyframe is dropped. The pictures
themselves are untouched; the parameter sets are in each chunk's init
segment. Every closed chunk plays as it is in VLC or ffmpeg.

A DVR board's own inputs (`capture:N`) go into the same pool: the
platform's encoder hands their access units over (`hal_capture.h`) as a
camera's protocol would, and an input's sub-stream, when it is recorded
(`record_sub`), is the platform's second encoder at a quarter of the
picture. `seg_writer.c` (elementary-stream segments) is no longer used by
the channels; `record.segment` and `record.keep` stay in the file only so
that older ones load.

Before anything is written, `rec_place.c` decides whether the directory
may be recorded to at all: only on a disk, never on the root filesystem (a
board's flash; `record.allow_rootfs`, for the host tests, lets them
record into the build tree), never on RAM
or flash filesystems ([api.md](api.md#where-recordings-may-go)). A target
refused, or whose disk goes away, is looked at again every 10 s; the
channels keep their video meanwhile.

### Status and events

Channel threads never touch the UI. They publish a status snapshot
(`channels_status()`: live, fps, codec, size, recording, last error, each
stream's state, the camera's own name for the channel) and
short events ("CAM2 offline") through a thread-safe ring (`events.c`).
The ring has many readers, each with its own cursor: the UI thread (tile
flashes, the notifications' list) and the API's WebSocket feed both see every event, and a reader that
falls behind skips ahead and is told how many it missed. Without a display,
`frontend_headless.c` prints the status to the log.

### Camera events

What the cameras report (motion, people, vehicles, faces, a line crossed,
something inside a field, video loss, tamper, an alarm input, anything
else: `CH_EV_*` in `channel.h`) goes through `cam_events.c`, whatever its
origin: the main session's NETIP connection (`source_netip.c` asks for
AlarmInfo with AlarmSet and reports each Start and Stop), a Dahua
camera's control connection (`source_dahua.c` attaches to its
eventManager and reports the codes it is called with), the channel's
ONVIF watcher (`onvif_events.c`: a pull-point subscription on a thread of
its own) or the API (`POST /api/v1/channels/<n>/events`). Each channel's
type is held while any origin has a start without its stop, or 5 s after
a momentary report; an origin that loses its camera (a connection
dropped, a subscription lost, the camera removed) clears what it held.
`cameras[].events` picks the origin per camera and changes without
touching the streams. The held state's edges go to the log, to the events
ring as camera events (`event_t.cam_type`: the WebSocket's `event`
messages carry `event`, `state`, `detail`; the live view leaves them to
the tiles' icons and alarm frame), and to subscribers:

```c
#include "cam_events.h"

static void on_event(void *user, const cam_event_t *ev)
{
    /* ev->channel (0-based), ev->type (one CH_EV_* bit), ev->active
     * (1 began, 0 ended), ev->time, ev->source (CAM_EV_SRC_NETIP, ...),
     * ev->detail ("VideoMotion", "RuleEngine/LineDetector/Crossed") */
}

int id = cam_events_subscribe(on_event, ctx);   /* -1: CAM_EV_SUBS taken */
...
cam_events_unsubscribe(id);                     /* after it, on_event is not running */
```

A subscriber is called on the reporting thread, one edge at a time and in
order; it must be quick (queue the work) and must not report events
itself. `cam_events_held(ch, now)` is the current state, for one that
starts late. The alarm log is one (`alarm_feed.c`, [management.md](management.md#logs)),
and so are the alarm rules; the recorder's event log and motion recording
are meant to be others.

### Alarm rules

`alarm.c` subscribes to the camera events and adds the recorder's own
alarms (from the channels' state, which its worker reads once a second:
a camera offline, no video, the recording's trouble; from `mgmt.c`'s timer:
the cable, an address conflict, SMART failing or warning, a share lost;
from the logins: a lockout). An alarm is keyed by its source and camera;
the system's that are one per thing (a share lost, a disk's SMART
warning) by their subject instead (`alarm_report_subject`, the share's or
the disk's name), in the keys a system source leaves unused.
`alarm_report` only queues, from any thread. The worker matches each
start with `alarm_rules` (the camera's own rule, else every camera's),
its arming week and cooldown, and runs the actions, the app's
(`alarm_ops_t`, set in `main.c`: mail and the alarm center as `mgmt`
jobs, `ptz_preset_goto`, `rec_sched_alarm` for recording in the motion
hours, the buzzer through `hal_buzzer` or a sysfs GPIO) or the screen's
(a popup and a message queued for the UI thread, `alarm_ui_next`). What it
lists, the history and the acknowledgements are read by the API
(`/api/v1/alarms`, the WebSocket's `alarm` messages) and the Alarm page
through `ui_model_t.alarms`. The core stays POSIX: the engine knows the
actions only as callbacks, and `test_core` runs it with fakes and a
clock of its own (`alarm_process(now)`).

## Management

The management pages (network, time, host name, disks, network storage,
mail, users) change the operating system, not only vigild's settings.
`src/sys` does that the OpenIPC firmware's way ([management.md](management.md)):
each backend (`sys_net`, `sys_time`, `sys_disk`, `sys_nas`, `sys_curl`) is
one kind of change, reading and writing files under a root and running
commands through replaceable actions (`sys.h`), so `test_sys` exercises
them on a fake system. `mgmt.c` sits between them and the two front ends:
slow changes run as jobs on worker threads (the API answers 202 and a job
id, the UI polls), and a timer thread undoes a network change nobody
confirmed, keeps NTP, DDNS and the network storage going and passes events
to the alarm center and the mail. It holds recording off a disk before it
is unmounted or formatted (`channels_rec_hold`: the store closes its pool
there and opens it again after).

## Configuration

The settings live in one YAML file (`/etc/vigil.yaml`, `-f FILE`; format
and API in [api.md](api.md)). Each setting is one row of a table,
`config_schema.c`: its place in `vigil_config_t`, type, default, limits,
label, help text, and whether it applies at run time. A generic engine
(`schema.c`) does every job from that table: defaults, parsing and
checking JSON (every error with its path), checking a struct built in C
(the command-line options), writing JSON with camera passwords redacted,
and describing the table itself so a UI can build its forms from it.
Adding a setting is a row and a struct member. Inside, a configuration is
always a JSON document (cJSON); the file is the one place it is YAML:
`schema_yaml.c` reads the YAML with libyaml into that document, typing
each scalar by the schema field it belongs to, and writes it back,
with the schema's labels and help as comments only for `vigild -w -` (they
are some 90% of the text, and a board's flash is small). A file named `*.json` is read
and written as JSON instead.

`config.c` is the store: the settings in force behind a mutex, with a
generation counter. Readers take snapshots (`config_get`); a writer
(`config_put_json`) validates the new document, saves it atomically
(temporary file, `fsync`, `rename`, `fsync` of the directory) and only
then bumps the generation. Precedence at start: defaults < the file <
command-line options.

Applying is the main thread's job, so the UI is never touched from
elsewhere. The on-screen settings pages ([ui.md](ui.md)) write through
`config_put_json` too, so a change made on the screen is checked, saved
and applied exactly like one made through the API. The frontend loop (LVGL or headless) calls a tick several times
a second; when the generation moved, it hands the new camera list and
recording settings to `channels_apply()`. That compares each tile with
what runs there: a renamed camera keeps its stream, a changed address
(protocol, host, port, login, paths) or a changed recording setting stops and restarts just those channels (all the
stops first, so their timeouts overlap). Each channel has its own stop
flag, and its status lock outlives restarts, so `channels_status()` is
safe from any thread at any time. The outcome goes out as events. A
changed `display.output` switches the output (`hal_display_set_mode`;
`auto`, the default, being the monitor's own mode from
`hal_display_preferred`, or 1280x720@60 where the platform cannot tell)
unless it already runs at that mode: the Display page switches first and
saves only a mode the user keeps. Changed margins, picture preset or HDMI
volume go to the platform the same way (`apply_output_adj`), the Display
page having put them in force already as the user moved them.

## Mode and capabilities

A recorder runs in one **mode** at a time (Operation > Mode, [ui.md](ui.md);
`/api/v1/system/mode`, [api.md](api.md#mode)): how many analog inputs at
which resolution (a DVR board's: BNC inputs through a video decoder chip,
captured and encoded by the SoC) and how many IP cameras, of which class.
It is a row of the table DVR vendors call "channel mode": `4x1080N`,
`4x960H + 2xIP 1080P`, `8xIP 1080P`.

**What the platform declares.** Nothing per board is listed; each HAL
declares its budgets in `hal_caps_t.mode` (`src/hal/hal_mode.h`): its analog
inputs and the formats the decoder chip takes (as a bit set of the
resolution classes, which are the analog front end's short names one for
one, `src/platform/afe`: D1, 720N, 960H, 720P, 1080N, 1080P, 3MP, 4MP, 5MP;
an AFE chip's `afe_caps_t.in_fmts`, `partial_fmts` and `one_format` map onto
`analog_fmts`, `analog_partial` and `one_format` by name), the IP classes
it offers, whether analog and IP run together, its channels, the encoder's
and the decoder's pixels a second, and its media memory (what a mode
allocates, worked out by the platform from its parts, `mmz_kb`, or else a
base and bytes per pixel of each kind; the least Linux needs; the RAM when
the U-Boot environment does not say). The rows that have run on a board are listed
(`verified`); the rest are offered marked "not verified". A platform that
declares nothing is an NVR of its `max_channels`.

**The catalogue** (`src/core/chmode.c`, pure): every row that fits. All the
analog inputs of a row share one format, and a row has all the inputs or
none: a DVR never offers fewer channels than it has inputs, so a row
without them has at least as many IP cameras; IP cameras come in 1, 2, 4, 8, 16, 32, 36 or 64
(an NVR's counts are 1, 4, 8, 9, 10, 16, 25, 32, 36, 64); for each analog part the row
without IP and, per IP class, the row with the most IP cameras that fit;
then the IP-only rows; a row another beats on both counts is left out. A
row fits when the encoder takes its analog channels (main stream and a
quarter-size sub-stream each, at 25 fps), the decoder its IP cameras (each
at its sub-stream, D1 at most, and one at its main stream: only one large
tile or full screen decodes a main stream at a time; the decoders' pools
the same, `hal_mode.h` `HAL_SUB_W`), the
channels the platform's, and its media memory (in whole MB, or the
platform's step) leaves Linux at least its least. Where the encoder does
not take every input at 25 fps, the row caps their frame rate to the most
it takes (`chmode_analog_fps`, at least 6 fps) instead of dropping inputs,
and says so ("8x1080N at 15 fps"); the platform encodes at that rate.

**The memory split.** The MMZ a mode needs is what Linux's share leaves of
the RAM: on OpenIPC, U-Boot boots Linux with `mem=${osmem}` and
`load_hisilicon` gives the rest of `totalmem` to the MMZ. Neither can be
resized while running, so applying a mode (`src/sys/mgmt_mode.c`) rewrites
the configuration, sets `fw_setenv osmem <N>M` where the platform splits
its memory that way (`split`) and the split changes, saves (totalmem and
osmem put back as they were, unset where they were not there, if a later
step fails) and asks for a reboot as the scheduled reboot does
(`mgmt_power_request`). The split takes effect only where U-Boot's saved
`bootargs` pass `mem=${osmem}` on (load_hisilicon takes the kernel's
`mem=` first): a fixed `mem=` there refuses a new split before anything
is written, and a `totalmem` missing from the environment (load_hisilicon
would take 256 MB) is written, the RAM the split was worked out on,
whether osmem changes or not. The environment is read once at start
(`mgmt_mode_mem`) and the Mode page and previews use that
(`mgmt_mode_mem_known`): fw_printenv and fw_setenv take seconds, never
on the UI thread, where Apply runs in a worker and is polled.

**The split set at start** (`mode.auto_split`, on by default). A fresh
board boots with the firmware's split (`osmem=32M` on the lite images),
under which Linux thrashes with vigild, two cameras and sound, and a
platform may not come up at all. So vigild checks it first, before the
platform starts (`hal_init`), and reboots at once when it sets it: nothing
else has started yet. On a platform that does not split per mode
(`split` 0: the Novatek DVRs, Xiongmai) but boots
Linux with `mem=${osmem}`, only a share below the least vigild runs in
(the budget's `os_min_mb`: Novatek's RAM outside its HDAL region, 64 MB
elsewhere) is set, to the platform's `os_mb` (Xiongmai 145 MB, 64 MB on
the XM8520D's 128 MB) or the least, marked and never set
twice for the same target as below. A Novatek NVR publishes no Mode
budget and is not checked. With the zero channel's stream on, a platform
split per mode is checked at start only for that least too: the check
after the stream starts sets the exact split. Novatek's
osmem stays in its hex bytes (`osmem=0x8200000`). SigmaStar sizes its media
heap with `memsz` and `memlx` instead, and is left alone. Where the
platform splits per mode and vigild manages the
system, the check (`mgmt_mode_auto`) compares the split in force with the
one the mode in force needs (`chmode_split_zero`: media memory exactly what
the mode allocates, the zero channel's stream counted when it is on, Linux
the rest). The split in force is the boot's: the kernel's `mem=` read from
`/proc/cmdline` (osmem may have changed since; the MMZ is the rest of
`totalmem`, as `load_hisilicon` gives it). It fits when the two differ by
less than the budget's rounding step (`mmz_step_mb`, else 1 MB), so a split
a rounding away is left alone. Otherwise vigild writes osmem (and
`totalmem` where there is none), then a marker, `vigil_split=<linux>M/<total>M`,
puts "Setting up memory for mode <name>: restarting" on the screen, in the
log, the operation log and the events, and reboots 3 s later
(`MGMT_AUTO_DELAY_S`). No confirmation: nothing records yet on a fresh
board. The marker is in the U-Boot environment beside osmem rather than a
file in vigil's directory, so the two go together: an environment reset to
its defaults takes both and the split is set again, an overlay reset
leaves both and the split in force fits. A split marked for the same
target and still not in force after that reboot (U-Boot ignored osmem, the
read-back differs) is logged and left, never rebooted for again. Nothing
is written and nothing reboots without `fw_setenv`, after a write that
failed (the marker is written last, so the next start checks again), or
where the saved `bootargs` give a fixed `mem=`. The check before the
platform starts cannot count the zero channel's stream (its encoder is the
platform's); where it is on, the check runs again once it is, and may move
the split by its share. Only these checks at start
reboot: a configuration change that would change the split (the zero
channel's stream switched on) still says "over budget" and points to
applying the mode again, and is set at the next start. `GET
/api/v1/system/mode` reports it (`auto_split`). The generic platform with
`VIGIL_GENERIC_SPLIT=MB` splits that much RAM so, with made-up figures,
for `tests/autosplit_test.py` on a fake system.

**An NVR's split** (`split` `HAL_SPLIT_NVR`: the HiSilicon NVRs). Its video
memory goes to the decoders, so the split comes from their table
(`nvr_split`, over `hal_mem_budget_t`), with the largest size the mode
takes (`mode.max_res`; none chosen: the platform's `def_w`x`def_h`, 8 MP,
larger ones still there to choose):

- Only the tiles on the screen are decoded (`shown_only`, `hal_caps_t`'s
  `dec_shown_only`), so a mode needs the larger of its sub-streams' grid
  and its main stream, not both. A sub-stream is planned with two
  reference frames, the main stream with four (`main_pics`).
- Asked for beside that, as far as Linux keeps `os_min_mb`: a main stream
  beside seven sub-streams (`side_subs`, a split with one large tile);
  the zero channel's stream, when it is on (`zero_bpp`; its automatic size
  is at most 1280x720 with 256 MB of RAM or less); and what the cameras
  connected at that moment need past the plan, from the sizes and reference
  frames they send (`nvr_cams_extra_kb`), kept with the mode as
  `mode.cams_mb` so that the next start asks for the same.
- A row is judged by what the RAM can give (`mgmt_mode_mem_budget`), not
  by the split in force. A camera that needs more later does not reboot
  the recorder: the Mode page says what is short and offers Apply
  (`mgmt_mode_need`, `video_memory` in the API).

A main stream whose decoder is refused is shown from its sub-stream
(`main_refused`, `channel.c`), said once on the screen, and tried again
when another decoder has been given back: after 250 ms, then four times as
long each time, up to 64 s. That is also how one camera takes the screen
from sixteen: the hidden ones give their decoders back first.

The generic platform declares no split; with
`VIGIL_GENERIC_ANALOG=N` it pretends to be a hybrid DVR of N inputs, for
the Mode page and the API on a host, and with `VIGIL_GENERIC_CAPTURE` (an
H.264 file each input plays as its encoder's output),
`VIGIL_GENERIC_SIGNAL` (a file: a line of a `1` or `0` per input, its
signal, then a line per input of the format detected, `AHD 1080P25`;
none: `test input`) and
`VIGIL_GENERIC_CAPTURE_JPEG` (the inputs' snapshot) its inputs run, for
`tests/capture_test.py`.

**Channel numbers.** Analog inputs are always CAM1..CAMn (`protocol:
capture`, `channel` 0..n-1), the IP cameras after them. A new analog count
moves the IP cameras (`chmode_renumber`: in order, shifted with their gaps
when they fit, packed otherwise, those past the last channel listed before
anything is applied), and `config_mode_apply` makes every setting that
names a channel follow its camera: schedules, quotas, disk groups, alarm
rules (their record and PTZ cameras); a rule of a camera taken off goes.
The recording store keys its chunks and events by a camera number written
on the disk, so a moved camera keeps its own: `cameras[].rec_id` (set by
the mode, then kept; 0 is the channel's own number), and `rec_ids.c` turns
channels into store numbers at every `rec_store`/`rec_read` call and back,
so everything above the store still counts channels. A new analog input
gets a number no camera had: it does not inherit anyone's video. The
numbers of the cameras a mode takes off (and of a moved camera deleted
later) are retired (`mode.rec_retired`): their recordings stay on the disk
under no channel, a channel without a camera has its own number only while
no camera has it and it is not retired (else none, and it finds nothing),
and a camera added later gets a number neither taken nor retired (a
retired one only when all are, which ends its retirement). The
store takes the map whole (`rec_ids_set`, a sequence count), so a reader
racing a change sees the old map or the new one, never a mix. The
event images, snapshots and alarm logs are still kept by channel.

**Capabilities.** A channel's kind decides what it can do
(`chmode_caps`): an IP camera the first five, through its protocol: camera
analytics (AI, plates, people), the camera's own settings, PTZ, talk,
events the camera reports; an analog input the last two where the board's
decoder chip has them (`config_chan_caps` asks `analog.c`): its controls
up the coax (UTC: the camera's OSD menu, its lens) and its picture in the
chip (its own motion detection comes later). A channel without a camera has its mode's kind. The UI's channel
pickers take the capability a page needs (`ui_set_chan_pick`,
`ui_set_chan_btn`, `ui_chan_pick_need`): a channel without it is greyed,
struck through and cannot be chosen, its reason shown under it on hover
and focus ("CAM2: analog input, no camera analytics"). The API gives each
channel's `kind` and `caps` in `/api/v1/status`, which the web interface
uses the same way (`VG.lacks`).

## Memory budgets

The buffers that grow with the cameras take a share of the RAM the
board's Linux has (`MemTotal`), with the values vigil had before as the
most (`src/core/mem_budget.h`; main reads `MemTotal` through `src/sys`
and sets them once, before any camera or server starts, and logs them:
"memory: 120 MiB; budgets: ..." on an NT98321):

| Buffer | Share of MemTotal | At least | At most |
|---|---|---|---|
| GOP caches, all together (`gop_cache.h`) | 1/16 | 4 MiB | 24 MiB |
| pre-record buffers, all together (`rec_pre.h`) | 1/16 | 4 MiB | 16 MiB |
| the same, raised to keep each waiting camera's current GOP (no more than a target's queue takes of it) | 1/8 | 4 MiB | 24 MiB |
| a recording target's queue (`rec_store.h`; ~10 s of what comes in) | 1/8 | 4 MiB | 24 MiB |
| the same before its rate is known (a MiB a stream routed to it) | 1/8 | 4 MiB | 64 MiB |
| what waits for the network's viewers, all together, each picture once (`view_mem.h`) | 1/16 | 4 MiB | 24 MiB |
| the NETIP server's AI pictures waiting, together | 1/16 | 4 MiB | 24 MiB |

A board whose Linux has 512 MiB or more gets the most of each (384 MiB
gets them all but the queue before its rate is known, 48 of 64 MiB). An
NT98321 (121 MiB for Linux) gets 7.5, 7.5 (15 raised), 15, 15, 7.5 and
7.5 MiB. These are limits, not what is in use: with the pre-record share
raised and one recording target, the GOP caches, the pre-record buffers,
the target's queue, the viewers and the NETIP server's pictures may hold up
to 7.5 + 15 + 15 + 7.5 + 7.5, about 53 MiB; a target also has its own
limit, the queue's again, for an event's pre-record flushed into it and
not yet written (counted apart from its queue), and each further target
its own pair. The fixed values before added up to 94 to 134 MiB, more
than its Linux has. What a smaller budget costs: a switch to a camera
whose GOP did not fit waits for its next keyframe, the busiest cameras
keep less than `pre_s` before an event (but each its current GOP, measured
between its keyframes, while the raised share holds them all: eight
4 Mbit/s cameras of 2 s GOPs need some 9 MiB), and a disk that stalls makes the
streams drop to their next keyframe sooner.

What a peak took goes back: a C library keeps freed memory for the next
`malloc`, each group of threads its own, so a queue filled once by the
cameras' threads stayed with `vigild` for good. The management timer has it
given back every 20 s (`vg_mem_give_back`, `src/arch/vg_mem.h`: glibc's
`malloc_trim`; nothing under a C library without it).

## Threads

Each thread names itself as it starts (`vg_thread_name`, `src/arch/vg_thread.h`),
so `top -H` and `/proc/<pid>/task/<tid>/comm` show which job uses the CPU.
How long something takes is told by the steady clock (`vg_wait.h`): NTP or a
clock chip's driver sets the wall one while vigild runs, and a "no video for
5 s" or a wait measured with it would then be over at once, or last as long
as the clock went back (glibc). Schedules, recordings and logs are the wall
clock's.
N is the camera's number (CAM1 = 1) unless said otherwise.

| Thread | Name | Does |
|---|---|---|
| main | `vigild` | `hal_init`, the frontend loop (LVGL or headless), applying configurations, `hal_shutdown` |
| one per channel | `camN-main` | main stream: source → `au_norm` → recorder, and the decoder for large tiles (`channel.c`) |
| one per channel in a small tile | `camN-sub` | sub-stream: source → `au_norm` → decoder (`channel.c`) |
| recording writer | `rec-writeN` (N the target's slot) | the queue of AUs into the pool's chunks, flushes, the index (`rec_store.c`, `rec_pool.c`) |
| recording background | `rec-bgN` | creates the chunk files, rebuilds a lost index (`rec_store.c`) |
| playback reader | `play-read` | while the playback page plays: each track's fragments read ahead of the clock, at the lowest best-effort I/O priority (`playback.c`) |
| playback feeder | `play-feed` | moves the clock, hands each picture to its decoder on time (`playback.c`) |
| playback day queries | `play-days` | a day's spans and events for the timeline, off the UI thread, low I/O priority (`src/app/ui_play_bridge.c`) |
| platform threads | e.g. `venc0`, `tiles`, `cursor`, `zero-stream`, `det-decode` | e.g. capture readers (hi3520dv200), as each platform needs |
| CivetWeb master + up to 8 workers (started on demand) | CivetWeb's own (`civetweb-master`, `civetweb-worker`) | HTTP requests and WebSocket sessions (`src/api`) |
| API pusher | `api-push` | gathers status, events and configuration changes for the WebSocket clients |
| API writers (6) | `api-ws` | one per WebSocket client (of either port): writes its messages, so a stalled client stalls only itself |
| listen-in writers | `api-listen` | one per browser hearing a camera: its sound's queue to the socket (`src/api/api_listen.c`) |
| web interface: CivetWeb master + up to 36 workers | CivetWeb's own | its pages, logins, the API on port 80 and the WebSockets (`src/api/web.c`) |
| live view writers (up to 16) | `web-live` | one per browser with the live view, at nice 10: sends its tiles' fMP4 from a bounded queue (`src/api/web_live.c`) |
| zero channel viewers (2) | `kvm-view` | one per viewer, at nice 10: composes, encodes and sends its pictures (`kvm_next`) |
| zero channel stream's feed (no writeback: SigmaStar) | `kvm-feed` | composes the screen for the platform's encoder while the stream has a client, and 5 s after (`kvm_feed_start`) |
| NETIP server: listener | `netip-server` | accepts NETIP connections, answers XM's LAN search (`src/api/netip_srv.c`) |
| NETIP server: its RSA key | `netip-key` | makes it once after the start, a second or more on a small board, then ends ([security.md](security.md)) |
| NETIP server: one per connection (256 at most) | `netip-conn` | its requests, and its stream's queue onto the socket; the camera's session thread only puts a reference in that queue |
| audio out (where the board plays sound, or `-a CH:WAV`) | `audio-out` | the camera heard: decodes, resamples and writes its sound (`audio_out.c`) |
| ONVIF events: one per camera that has them | `onvif-evN` | its pull-point subscription: PullMessages, Renew, subscribing again (`onvif_events.c`) |
| NETIP AI pushes: one while a stock XM camera's are opened | `aipush` | connects and logs in beside the video, whose thread then reads those connections too (`source_netip.c`) |
| keyframe request: one while a camera is asked over HTTP (ONVIF, ISAPI) | `key-req` | sends the request off the stream's thread and waits for its answer (`key_req.c`) |
| camera events ticker | `cam-events` | ends momentary events when their 5 s are over (`cam_events.c`) |
| talk: one per session, while someone talks to a camera (and one a probe, asking whether a camera takes talk) | `talk`, `talk-probe` | connects, paces the voice out as G.711 every 20 ms, tells the camera to stop (`talk.c`) |
| talk from the recorder's input, while the screen's talk chip is on | `talk-local` | reads the board's audio input 20 ms at a time into the session (`talk_local.c`) |
| analog: one, on a DVR board | `analog` | the analog inputs' coax commands, queued and run one at a time on the decoder chip, and their picture and coax protocol, kept as what the chip should have and given before the next command (`analog.c` through `hal_analog.h`): a command takes the chip a quarter of a second, under the lock its signal polling shares |
| camera I/O: one, once asked | `cam_io` | asks a camera what events it reports and switches its alarm outputs for the alarm rules, one call at a time, an output's first (`cam_io.c`) |
| PTZ: one per channel, once its PTZ is used | `ptzN` | probes the camera, sends the moves, presets and their stops (`ptz.c`); its connection closes after a minute idle |
| snapshot worker | `snapshot` | the screen's snapshot requests and the pictures on camera events, mailing them (`src/app/snapshot.c`); the API's snapshots run on its own workers |
| log reader (`-s`) | `log-reader` | turns stdout/stderr lines into syslog messages |

## Sources (camera protocols)

A camera is fields (`cameras[]` in [api.md](api.md#the-configuration-file),
`cam_addr.h`), never a URL with its credentials in it: `protocol`,
`host`, `port` (0: the protocol's own), one `user` and `password` for
everything vigil asks of the camera, and the protocol's own fields below.
The user and password reach the camera only inside its protocol's login,
escaped as that protocol needs (RTSP's `Authorization` header, NETIP's
login JSON, Dahua's binary login, ONVIF's WS-Security token, HTTP's
`Authorization` for a snapshot), so they may hold any character but NUL.
Logs and the status show a camera as `cam_addr_str` writes it, in the
shape of older files' URLs without the credentials
(`rtsp://host:554/path`, `netip://host:34567/?ch=0&stream=main`).

| `protocol` and its fields | Protocol | Driver |
|---|---|---|
| `rtsp`: `host`, `port` (554), `path`, `sub_path` | RTSP, RTP interleaved over TCP; Basic and Digest auth; H.264 and H.265; sound: G.711, AAC, Opus | `source_rtsp.c`, `rtsp_client.c`, `rtp_depay.c`, `rtp_audio.c` |
| `netip`: `host`, `port` (34567), `channel`, `stream` (`main`, `sub`) | Xiongmai NETIP / DVRIP: XM cameras and DVRs, and OpenIPC majestic with `netip` enabled; sound: G.711, AAC, Opus | `source_netip.c` |
| `dahua`: `host`, `port` (37777), `channel`, `stream` (`main`, `sub`), `transport` (`auto`, `dhip`, `dvrip`) | Dahua's private protocol: Dahua cameras and recorders and their OEMs. The login and the JSON-RPC (events, title, clock, PTZ, settings) over DHIP (the newer framing; its own port 5000, or 37777 beside DVRIP) or DVRIP (TCP 37777), `auto` trying DHIP first; the video over DVRIP's second connection, both of the dialects live view comes in (DHIP carries no media); DHAV frames; sound: G.711, AAC | `source_dahua.c`, `dahua_ctl.c`, `dahua_proto.c` |
| `capture`: `channel` N | Local video input N of the board (DVR) | `source_capture.c` → `hal_capture.h` |

A driver implements `source_ops_t` (`source.h`): `create` checks the address,
`open` connects, `poll` waits up to about a second and emits complete AUs,
and `close`/`destroy` clean up. Every driver watches the channel's stop
flag, so stopping never waits for a slow camera. Adding a protocol (RTMP,
HTTP-FLV, …) means writing one new `source_<name>.c` and listing it in
`source.c`. Nothing else changes.

**Discovery** is not a source: `discovery.c` finds cameras (NETIP, ONVIF
WS-Discovery, Dahua DHIP: added over Dahua's own protocol, or by its RTSP
path with `discovery.dahua_native` off), changes their addresses and adds them to the
cameras section through the configuration store, as the API and the
settings pages do. Its network work runs as jobs on a thread of its own;
the API (`api_disc.c`) and the UI (through `ui_model.h`) start them and
read their state. Formats, sources and the protocol matrix are in
`disc_proto.h`, `disc_ops.h` and [api.md](api.md#discovery).

**PTZ** is not a source either: `ptz.c` gives each channel a backend
(`ptz_netip.c`: NETIP's `OPPTZControl` on a control connection of its
own; `ptz_dahua.c`: Dahua's `ptz.start` / `ptz.stop` the same way;
`ptz_onvif.c`: ONVIF's PTZ and Imaging services), chosen by
`cameras[].ptz` and the camera's protocol, and a worker thread of the
channel's own, started the first time the channel's PTZ is used, which
does every network call; the UI (through `ui_model.h`) and the API
(`api_ptz.c`) only queue commands and read its state. A continuous move
lasts a hold (1 s) unless asked again, and a stop is retried, then the
connection dropped; so a lost stop, or a client gone, never leaves a
camera moving ([api.md](api.md#ptz), [ui.md](ui.md#ptz)).

The other way round, the **ONVIF server** (`src/api/onvif.c`,
[onvif.md](onvif.md)) makes the recorder an ONVIF device for VMS: like
the API it only reads snapshots (`channels_status` gives each stream's
codec and size, `config_get`), its wire formats are pure functions in
`src/core/onvif_proto.c`, and the camera search skips its WS-Discovery
answers by their endpoint reference (`disc_set_self`).

## The HAL

| Header | What the platform does |
|---|---|
| `hal.h` | `hal_init(w, h, out)` brings up the media system and the output (a w x h screen sent out at mode `out` where the platform can); `hal_caps()` says what is there (display, decoder and its maximum size, number of channels, capture inputs, and in `mode` the Mode's budgets); `hal_shutdown()`. |
| `hal_mode.h` | The Mode's budgets ([Mode and capabilities](#mode-and-capabilities)): analog inputs and their formats, IP classes, encoder and decoder pixel rates, channels, media memory and whether its split is U-Boot's `osmem`, the modes run on a board. Declarations only, filled by each platform. `hal_mode_set`: the mode in force, told to the platform before `hal_init` (a DVR board's capture plan and its media memory's pools follow it). |
| `hal_decoder.h` | One hardware decoder per channel: open for a codec, size and reference count; send an AU; reset after a reconnect; close. Decoded pictures go to that channel's tile without passing through the core. |
| `hal_display.h` | Where each channel's tile is on the screen, and the display aspect ratio its picture is fitted inside it at (`aspect_fit`), stretched over it, or covering it with the overflow cut off (`aspect_crop`). The output modes it can switch to, the one in force, and a switch while running (the screen keeps its size, scaled to the mode). |
| `hal_capture.h` | Local inputs: start input N in tile `ch` (the platform shows it itself) and deliver its *encoded* AUs to a callback for recording; its quarter-size sub-stream (`hal_cap_sub_start`); its signal as the board's decoder chip reports it (`hal_cap_status`: video loss, the detected format); a JPEG of its picture from the platform's encoder (`hal_cap_jpeg`); its encoder's next picture an IDR when one is wanted (`hal_cap_force_idr`, -1 where it cannot). |
| `hal_ui.h` | Create the LVGL display on the graphics layer above the video, and say how the UI makes a tile transparent (a colour key, or alpha). |
| `hal_audio.h` | The HDMI output's volume and mute, and its sound: open for 16-bit PCM at 48 kHz stereo, write (blocking while the output's buffer is full), close. The board's audio input (`hal_audio_in_open`, `read`, `close`: mono 16-bit at 16 or 8 kHz) for talking to a camera from the recorder. Platforms without either return -1. |

Video never passes through the core as raw pixels. Decoded and captured
pictures stay inside the platform (VDEC→VPSS→VO on HiSilicon, MPP→RGA→DRM
on Rockchip). The core only handles compressed data, which keeps it
portable and cheap on small CPUs.

## Screen layout

The screen is 1280×720, all of it a grid of 1, 4, 9, 16, 25, 32, 36 or 64 tiles,
or one large and seven small
(`src/ui/ui_layout.c`; tile edges on 16-pixel columns and even rows, which
every video layer places exactly). Channels start in the 2×2 grid (`frontend_tiles`); the UI moves
them for another layout, another page or one channel full screen through
`channels_set_tiles()`, which places each running channel with
`hal_display_set_tile` (or hides it with `hal_display_clear_tile`) from the
main thread. LVGL draws the clock, each tile's name and icons (where and
how: `display.*`) and, when asked for, the navigation bar and menus over
the video, and
paints the rest of each tile as a "hole" so the video plane underneath
shows through: a colour key on HiSilicon hifb and SigmaStar's GOP, full
transparency on Rockchip's alpha-blended plane, and on Novatek alpha 0 in
an ARGB8888 plane, or ARGB1555 with `display.ui_format` (16 bits a pixel,
half the display's DDR reads; LVGL draws ARGB8888 and the platform's scale
converts, [novatek.md](platforms/novatek.md#the-ui-plane-at-16-bits-a-pixel)). The screens, the
schema-driven settings pages, mouse and keyboard input and the UI tests are described in
[ui.md](ui.md).

## Build

```
CMakeLists.txt
  cjson           static library: third_party/cJSON (MIT)
  vigil_yaml      the system's libyaml (MIT), by pkg-config (yaml-0.1) or a
                  search; cross builds look in the toolchain's sysroot
  vigil_core      static library: src/core (+ host unit tests)
  vigil_platform  object library: the files listed by cmake/platforms/<p>.cmake
  vigil_api       static library: src/api + CivetWeb (cmake/api.cmake;
                  -DVIGIL_API=OFF leaves it and libcrypt out)
  lvgl, vigil_ui  LVGL and src/ui (platforms with a display; host builds
                  for the UI tests)
  vigild          src/app + vigil_ui (when the platform has a display)
cmake/platforms/<p>.cmake   sources, include paths, SDK/library paths
cmake/toolchains/cross.cmake   cross compiling: -DCROSS_PREFIX=…/bin/<triplet>-
```

Per-platform build and run steps are in [platforms/](platforms/), and
adding a platform is covered in [porting.md](porting.md).

## Tests

`ctest` in a generic build runs:

- `audio`: the cameras' sound: AudioSpecificConfig and ADTS, Opus
  packets' lengths, XM's codec and rate codes, SDP audio formats, RTP
  depacketizing (G.711, AAC-hbr with several AUs and with fragments, loss,
  Opus), timestamps by sender reports, across the RTP clocks' wrap and by
  arrival, NETIP audio frames, the G.711 tables, resampling, and AAC and
  Opus decoded from `tests/data` when the build has the decoders.
  `audio_e2e`: RTSP cameras (`tests/fake_rtsp.py`, plain Python, with
  sender reports) and NETIP cameras (`netip_server.py --audio`) with
  G.711, AAC and Opus behind vigild: the status, vigild's RTSP server
  through ffprobe and ffmpeg (both tracks over TCP and UDP, the 1 kHz tone,
  picture and sound together), a second vigild hearing each codec through
  the NETIP server, `-a` decoding each into a WAV, and cameras that refuse
  the audio track, send garbage or have it off.
- `talk`: talking to the cameras: G.711 encoding (every code back to
  itself), XM's OPTalk messages and audio frames, `TalkAudioFormat` and
  `SystemFunction`, the back channel's SDP, RTP packets, and the sessions
  with fake backends: one talker per channel, the pacing of bursts, the
  idle end, a failing camera, a camera without talk, one changed under a
  talker, the next talker waiting for the last one's stop, a tap released
  while connecting. `talk_e2e`: a 1 kHz tone through the talk WebSocket
  at 8, 16 and 48 kHz into a fake NETIP camera (`netip_server.py
  --talk-wav`) and a fake ONVIF one with a back channel (`fake_rtsp.py
  --backchannel`) arrives as a 1 kHz tone as long as it was sent; cameras
  without talk (551, Ret 607, an AAC back channel, talk off), the busy
  channel, the quiet talker, the permission, the web session; and, with
  Chrome, the live view's microphone button with a fake microphone, and a
  page that is no secure context.
- `core`: unit tests for SPS parsing, the normalizer, RTP depacketizing,
  RTSP framing and helpers, the capture source (with a fake HAL), the
  segment writer, the settings schema (types, limits, enums, unknown keys),
  the configuration file (YAML round trip, the generated comments, quoting,
  boolean spellings, invalid YAML, aliases, depth, `.json` files, atomic
  save, `docs/vigil.example.yaml` being what `vigild -w -` prints), the
  passwords' cipher (`secret.c`: round trip, another field's or key's
  value, a changed one, no key) and the file's sealed passwords (shape,
  migration from the clear, without the key), the
  store (sections, password redaction and `***`), the event ring, and
  channels following a new layout (`channels_set_tiles`, with a fake
  HAL).
- `api_auth`: Basic credentials, the shadow/`crypt(3)` check, the accounts
  file (hashing, logging in, the root fallback, built-in groups, the sealed
  passwords every protocol logs in with, the older files' fields migrated,
  the system account's password set into the shadow file and forgotten
  after `passwd`, a lost key) and the table of permissions per endpoint.
- `api_auth`: Basic credentials and the shadow/`crypt(3)` check.
- `discovery`: the discovery parsers on good, malformed, oversized and
  truncated replies, and on thousands of randomly changed ones (two ONVIF
  replies are real cameras'), the WS-Security and Dahua login hashes, the
  address plan; `discovery_e2e`: the discovery API against
  `tests/fake_discovery.py` (NETIP, ONVIF and Dahua devices on 127.0.0.x):
  scan, merge, address changes over each protocol with wrong and right
  passwords, a dry run, adding to a channel, auto-add, the rate limit and
  that no password leaks.
- `onvif`: SOAP requests, UsernameToken and HTTP Digest (published
  vectors), WS-Discovery probes and their matching, our ProbeMatches as
  the camera search reads them; each request cut at every length.
  `onvif_e2e`: `vigild`'s ONVIF server as a client sees it.
- `ptz`: NETIP's PTZ commands and bodies, the backend chosen per camera,
  the safety stops (a hold that runs out, a stop retried then hung up, a
  camera replaced or vigild stopping while it moves), presets and their
  names across a restart, and the NETIP backend against a camera in a
  thread over a socket. `ptz_e2e`: the API against the NETIP emulator's
  simulated head (`netip_server.py --ptz-log`): moves stopped by their
  timeout and by the client, presets, refusals, the `ptz` permission, a
  move stopped when vigild stops.
- `theme_tokens`: the generated `theme_tokens.h` and `web/theme.css` match
  `src/ui/theme.json`.
- `ui_screens`: the UI on an in-memory display, driven through the evdev
  reader with a fake mouse, saving through the real store; widget checks
  and screenshots compared with `tests/ui/*.png` ([ui.md](ui.md)).
- `api_e2e`: `vigild` with a hand-written YAML configuration, shadow file and port,
  driven over HTTP and a WebSocket by `tests/api_test.py`: authentication
  and lockout, a camera added from the NETIP emulator coming up live,
  invalid configurations refused with every error, redaction, the file
  saved as YAML (read back with `vigild -w`), and the pushed
  status, event and configuration messages.
- `clock_e2e`: the wall clock moved ahead and back under a running `vigild`
  (`tests/clock_shim.c`, preloaded): the camera stays connected and the
  watchdog is fed (`tests/clock_test.py`).
- `secrets_e2e`: passwords set through the API, a user's and the system
  account's, logging in over RTSP, ONVIF and NETIP at once and after a
  restart (the camera's sealed password too); none in the clear in a file,
  the log or the API (`tests/secrets_test.py`).
- `dahua`: Dahua's private protocol: the login's hashes against published
  vectors, DHIP's header and its login's password for each encryption
  (Default, OldDigest, Plain, Basic) against values worked out apart, the
  `transport=` of a dahua:// URL, the packets against captured layouts, the DHAV demuxer on
  frames cut at every byte with garbage and damaged frames between, the
  events, the PTZ codes, the control connection reading answers in parts
  and the device's own calls. `dahua_e2e`: `vigild` against
  `tests/dahua_server.py`, fake Dahua cameras of both dialects: logins
  (a wrong password too), DHIP on its own port and beside DVRIP (Default
  and OldDigest logins, a wrong password refused over DHIP without a DVRIP
  try after it, events and the title over DHIP, the video over DVRIP), both streams through the RTSP server (ffprobe),
  the channels' names, the clock, events, PTZ, the LAN search and adding
  over Dahua's own protocol, a test by hand, a camera dropping every connection.
- `camset_hik`: a Hikvision camera's settings, detection and information
  over real cameras' published documents; `hik_settings_e2e`: `vigild`
  against `tests/hik_server.py`, which answers with them and keeps what it
  is given.
- `netip_*`: `vigild` against `tests/netip_server.py`, a NETIP camera
  emulator, with H.264 and H.265 clips and a wrong password; its alarms
  pushed and refused, and asked for again after a dropped connection
  (`netip_alarms`, `netip_noalarms`).
- `events_e2e`: the cameras' events through the API's status and
  WebSocket, from the NETIP emulator's alarms and from
  `tests/fake_onvif_events.py`, an ONVIF event service (pull point,
  reference parameters, renewal, a camera that forgets its subscriptions),
  and switched off without a reconnect (`tests/events_test.py`).
- `alarm_e2e`: the alarm rules against two fake cameras, a fake SMTP
  server and a fake alarm center: a rule's actions (the PTZ preset on the
  emulator's head, one mail, the posts, recording kept on), the latch
  and acknowledgement, the cooldown, a lockout (`tests/alarm_test.py`).
- `fault_*`: misbehaving servers. A NETIP login that is never answered
  while other messages keep coming, a message body that stops halfway
  (vigild must not spin the CPU), a camera sending only audio (the channel
  must reconnect), and RTSP and NETIP servers that accept the connection
  and never answer (vigild must still stop promptly).
- `rtsp_*`: `vigild` against `tests/rtsp_server.py` (GStreamer) with no
  auth, Basic, Digest and a wrong password. These are skipped when the
  GStreamer RTSP server is not installed.

The `netip_*` and `rtsp_*` tests also check that the recorded files decode
cleanly with ffmpeg.
