# RTSP server

`vigild` passes its cameras on to other clients over RTSP: a VMS, VLC or
ffmpeg, another recorder, a phone app. It plays its recordings to them
too ([below](#recordings)), as ONVIF's replay has it. What a client gets is what the camera
sent, H.264 or H.265 as recorded, without re-encoding and without a second
connection to the camera: the session that records and shows a stream hands
each access unit to the server too (`src/core/stream_tap.c`).

## Addresses

`rtsp://<recorder>:554/ch<N>/main` and `/ch<N>/sub`, N from 1 (the
camera's tile, CAM1 is `ch1`); `/ch<N>` alone is the main stream. A `sub`
exists when the camera has a sub-stream (an RTSP camera's `sub_path`,
derived for NETIP and Dahua).
For clients that only know other recorders' paths, these name the same
streams:

| Path | Stream |
|------|--------|
| `/ch1/main`, `/ch1/sub`, `/ch1` | vigil's own |
| `/Streaming/Channels/101`, `/Streaming/Channels/102`, also under `/ISAPI` | Hikvision style: channel × 100 + 1 main, 2 sub |
| `/h264/ch1/main/av_stream`, `/h264/ch1/sub/av_stream` | older Hikvision (whatever the codec) |
| `/cam/realmonitor?channel=1&subtype=0` (`1`: sub) | Dahua style |

A channel without a camera, or without that stream, answers `404`; one
whose camera has not sent its first picture yet (connecting, offline)
answers `503` with `Retry-After`.

`/ch0` (or `/ch0/main`) is the **zero channel**: the recorder's own
screen as the monitor shows it, the cameras' tiles and the UI over them,
encoded by the SoC's video encoder (`zero_channel.stream` on; [api.md,
Zero channel](api.md#zero-channel)). vigil's own path only, main stream
only, no sound, never recorded (`/playback/ch0` and a `/ch0?start=` are
refused). While it is off, or on a platform that cannot encode its screen,
`/ch0` answers `404`; `GET /api/v1/system/zero_stream` says why. It shows
the menus as much as the video, so it needs the **`remote`** permission
besides `live`, as the web interface's Console does, and therefore a login:
with `rtsp_server.auth: false` it answers `403` to everyone. Where the
SoC's encoder makes JPEG and nothing else (SigmaStar's i2m, the SSR621Q),
it is MJPEG: RTP/JPEG (RFC 2435, payload type 26, the quantisation tables
in each picture), which ffmpeg, mpv and VLC play; a client that takes only
H.264 cannot.

## What it serves

- **The camera's sound** as a second track (`trackID=1`) when the camera
  sends some ([architecture](architecture.md#sound), `cameras[].audio`),
  as it came: G.711 A-law and µ-law (payload types 8 and 0 at 8 kHz mono,
  97 `PCMA/16000` and the like otherwise), AAC (`MPEG4-GENERIC`, RFC 3640
  AAC-hbr: one 13-bit-size AU header a packet, an AU larger than a packet
  in parts with the same header; `config=` the camera's
  AudioSpecificConfig) and Opus (RFC 7587, `opus/48000/2`, `sprop-stereo`).
  Its frames are packetized once into the stream's buffer between the
  pictures, in the order they came, so a client starting at a keyframe has
  the sound from there; a client that does not set the track up never
  gets its packets. Its own SSRC, sequence and sender reports, from the
  same wall clock as the video's, so players line the two up. A camera
  that changes its sound (codec, rate) gets a new stream for the next
  client; the clients already playing go on with the picture.
- **H.264** (RFC 6184, packetization mode 1: single NAL units and FU-A)
  and **H.265** (RFC 7798: single NAL units and FUs), payload type 96,
  payloads of at most 1400 bytes. The SDP carries the parameter sets of the
  stream's last keyframe (`sprop-parameter-sets`, or `sprop-vps`,
  `sprop-sps`, `sprop-pps`) and `profile-level-id`; every keyframe carries
  them in-band as well.
- **RTP timestamps** at 90 kHz from the access units' times, continuing
  smoothly over a camera's reconnect. One SSRC and one sequence per stream;
  RTCP sender reports (with a CNAME) every 5 s.
- **Transports**: RTP over the RTSP connection (`RTP/AVP/TCP;interleaved`)
  and RTP over UDP unicast (`RTP/AVP;unicast;client_port=`), the default of
  most VMSs. UDP goes out of one pair of ports, the first free from 6970
  (`server_port` in the reply); RTCP from clients is read there and keeps a
  session alive. No multicast, no RTSP over HTTP.
- **Methods**: `OPTIONS`, `DESCRIBE`, `SETUP`, `PLAY`, `PAUSE`, `TEARDOWN`,
  and `GET_PARAMETER` / `SET_PARAMETER` as keepalives. One session per
  connection, with the video track, the audio track or both (both over
  TCP, or both over UDP); closing the connection ends it. A UDP session
  without a request or RTCP for 60 s ends (`Session: …;timeout=60`); a TCP
  client that takes no data for 20 s is dropped.
- **No audio back channel.** This server offers none: a client's
  `Require: www.onvif.org/ver20/backchannel` gets the stream without one
  (no `a=sendonly` track), so a VMS cannot talk to a camera through
  vigild's RTSP server. The back channel vigil does use is the *client*
  side: talking to a camera (`talk_rtsp.c`, [api.md](api.md#talk)) sends a
  `DESCRIBE` with that `Require` header to the camera itself, on an RTSP
  session of its own beside the channel's stream (`rtsp_client.c`,
  `rtsp_open_backchannel`).

## Recordings

The recordings play over the same server, from a time, as they were
recorded (no re-encoding), with the sound when the camera's was recorded:

| Path | Plays |
|------|-------|
| `/ch1/main?start=20261130T101500Z` (any stream's path above, with `start=`) | CAM1's main stream from 10:15:00 UTC |
| `/ch1/sub?start=…&end=…` | the sub-stream's recording (`cameras[].record_sub`), up to `end` |
| `/playback/ch1/main`, `/playback/ch1` | the oldest recording on, or `start=` (ONVIF's `GetReplayUri` gives this one) |
| `/Streaming/tracks/101?starttime=…&endtime=…`, also under `/ISAPI` | Hikvision style |
| `/cam/playback?channel=1&subtype=0&starttime=2026_11_30_10_15_00&endtime=…` | Dahua style |

Times are `20261130T101500Z` (ONVIF and Hikvision; `.250` for a fraction
of a second), `2026-11-30T10:15:00Z` or with an offset (`+03:00`,
URL-encoded or not), Unix seconds, or Dahua's `2026_11_30_10_15_00`;
without `Z` or an offset they are the recorder's local time, as its screen
shows it. A start inside recorded video starts at the keyframe at or
before it; inside a gap, at the next recorded video. A channel without
recordings answers `404`; recordings that cannot be read (no disk mounted
yet) `503`.

```sh
ffmpeg -rtsp_transport tcp -i 'rtsp://user:pass@nvr/ch1/main?start=20261130T101500Z&end=20261130T101600Z' -c copy cut.mkv
```

What a client can do with it, by RFC 2326 and the ONVIF Streaming
Specification's section 6 (*Playback*):

- **Seek**: a `PLAY` with `Range: clock=20261130T101700Z-` (absolute) or
  `Range: npt=90-` (seconds from the URL's start, or from the oldest
  recording; VLC's and ffmpeg's seek bar). It acts at once, whether or
  not the client says `Immediate: yes`; the packets of the new place come
  after its answer, whose `Range` and `RTP-Info` say where it starts. A
  closed range (`clock=a-b`, or the URL's `end=`) stops there.
- **Pause and resume**: `PAUSE`, then a `PLAY` without `Range` goes on
  where it stopped.
- **Speed**: `Scale:` from 0.25 to 64 forward, back with a minus. Up to
  4x every picture, paced; faster, keyframes only (at most 8 a second,
  as the screen's fast playback does); backwards, keyframes, from later
  to earlier. The sound is sent at 1x only. The answer repeats the
  `Scale`.
- **As fast as the client takes it**: `Rate-Control: no` (ONVIF): no
  pacing, the transport's flow control alone, for export and for
  clients that pace themselves; `Scale: -1` with it sends whole GOPs from
  later to earlier, each GOP's pictures in their own order.
- **Fewer pictures**: `Frames: intra` (keyframes only) or `intra/<ms>`
  (at least that far apart in the recording); `predicted` and `all` send
  every picture.
- **Gaps** are skipped: with Rate-Control (the default) the next recorded
  video follows the last before the gap at once, the RTP times going on
  smoothly.
- **The end**: at the end of what is recorded, a stream still being
  recorded goes on with what is written next (a few seconds behind live:
  the fragments as they are flushed); one that is not ends there. At the
  end of a closed range, the end of a stream not being recorded, or the
  start of the recordings going back, a client that did not send
  `Require: onvif-replay` gets an RTCP `BYE` on each track once it has
  every packet, so ffmpeg finishes; an ONVIF client is told by the T bit
  below and the session stays (a later recording is sent as it comes,
  6.9).
- **A codec change**: the SDP describes the recording where the stream
  starts. Where the camera was recorded in another codec later (set from
  H.265 to H.264, say), the stream ends as at the end of a range, T and
  `BYE`; a new `DESCRIBE` from there plays the rest. Recorded sound
  unlike the SDP's (another codec or rate) is not sent.

**The replay header extension** (ONVIF Streaming 6.3, id `0xABAC`): the
first packet of every picture and every packet of the sound carries the
recording's own time (NTP, the camera's time as recorded) and the bits
C (a keyframe; every sound frame), E (the last picture before a gap, or
before the end), D (it does not follow the one sent before: the first
after a `PLAY`, each GOP going back, the first after a stretch that had
ended), T (the last there is: the end of the range or of the recording)
and the low byte of the `PLAY`'s CSeq, so a client tells the packets of
a new `PLAY` from the old ones. Every client gets it; RTSP clients that
do not know it skip it, as RFC 3550 has them.

**RTP times**: with Rate-Control, when the client is to show each
picture (RFC 2326 Appendix B): the recording's time divided by the
speed, going on over gaps and seeks; sender reports map them to the wall
clock from before the first packet. With `Rate-Control: no`, the
recording's own times (6.6.3: going back, a GOP's times rise and each
GOP's start falls), and the sender reports' times are zero (6.11).

ONVIF clients send `Require: onvif-replay` with their requests: it is
taken (another option there is answered `551 Option not supported`), the
SDP then gives the range as `a=range:clock=…` and each track its
`a=x-onvif-track:VIDEO001` / `AUDIO001`, the track tokens of
[ONVIF's recordings](onvif.md#recordings-profile-g).

Each playback session counts as one of `rtsp_server.clients_max` from
its `DESCRIBE` (which starts its reader), over TCP or UDP alike, and
needs the **`playback`** permission (below). Its reading is a thread of
its own, at the pace the client takes the packets: a ring of 1 MiB
(main stream; 512 KiB sub-stream, larger for a picture that does not
fit) that the reader waits on when it is full,
rather than overwriting packets the client has not had, so a slow client
only slows its own reading. The server thread never reads the disk.

## The picture at once

A decoder can only start at a keyframe, which cameras send every 1 to 4 s.
The channel keeps each stream's GOP so far (the keyframe and every picture
since), and a stream nobody was watching starts with it: the client gets
the keyframe at once and the GOP up to the present. Each stream being
served keeps its own last GOP in its buffer, so a second client of it
starts at that keyframe, with no wait at all (while the viewers' memory is
short only what the clients have not had yet is kept, and the camera is
asked for a keyframe). Measured on the host
(`tests/rtsp_server_test.py`): the first packet after `PLAY` is the
keyframe, within one frame time of the camera (about 40 ms at 25 fps) for
a stream not yet served, under a millisecond for one already served.

While the server runs, every stream's GOP is kept as long as the GOP caches
hold less than half their budget (a share of the board's RAM, 24 MiB at
most: [architecture.md](architecture.md#memory-budgets)), after what the decoders need: on a
recorder with many large GOPs the first client of a stream that is not on
screen would wait for its keyframe: its camera is asked for one at once
instead ([architecture.md](architecture.md), keyframe requests), where its
protocol can; the next clients do not wait either.

## Logins

`rtsp_server.auth` (on by default): **Digest** (RFC 2617, MD5, realm
`vigil`) against [vigil's users](api.md#accounts-and-permissions); the user's
group needs the **`live`** permission for the cameras live (the same right
as watching a camera on the screen or through the API) and the
**`playback`** permission for their recordings (as the API's
`/api/v1/record/`), so `admin` and the built-in `user` group can do both,
a group without the one asked for gets `403`. Basic is not offered: the
password would cross the network in clear.

Digest needs the password, or `md5(user:vigil:password)` (HA1), and
vigil's users file holds `crypt(3)` hashes, from which it cannot be had. So
the HA1 is worked out at each login from the user's sealed password
([security.md](security.md)), which vigil keeps beside the hash for every
password set through the API or the screen: a new password works here at
once. The system account (`root`, `admin` while no user has that name)
has its password in `/etc/shadow`; vigil knows it when it was set through
vigil, or since the account last logged in to the screen, the web page or
the API, for as long as its shadow entry is the same (after a `passwd`
elsewhere, until its next such login; the log says why it is refused).
**Give a VMS a user of its own** in a group with just `live`.

Five failed logins in a row from one address make that address wait 2, 4,
8, … up to 300 s, without its credentials being looked at; other addresses
are not affected. `rtsp_server.auth: false` lets anyone who reaches the port
watch every camera (logged as `WITHOUT authentication`), but not the zero
channel (`/ch0`, which needs `remote`).

## Settings

| Key | Type | Default | Meaning |
|-----|------|---------|---------|
| `rtsp_server.enabled` | boolean | `true` | Serve the cameras over RTSP. |
| `rtsp_server.port` | 1..65535 | `554` | The RTSP port (TCP). |
| `rtsp_server.auth` | boolean | `true` | Require a Digest login, with the `live` permission (cameras; and `remote` for `/ch0`) or `playback` (recordings). |
| `rtsp_server.clients_max` | 0..160 | `0` | Sessions being sent a stream at once; one more gets `453 Not Enough Bandwidth`. 0: no limit, up to 160 connections. Recordings are limited apart: 8 at once, more with more RAM (24 from 384 MB). |

All of them apply while `vigild` runs: a new port or `enabled` restarts the
server (its clients reconnect), `auth` and `clients_max` count for the next
request. The port is one of [Network -> Ports](api.md#ports): no other of
vigild's servers may have it, a new one is tried before it is saved, and
the page shows what the server listens on, or why it does not. Changing
the section needs the `users` permission, as `api` and `web` do: `auth`
decides who sees every camera.

**QoS** ([`qos`](api.md#qos-dscp-marking)): requests are marked
`management`; the video, `video`: RTP and RTCP over UDP from the start, an
interleaved connection from its `PLAY` (back to `management` at its
`TEARDOWN`).

## Inside

`src/api/rtsp_server.c`, one thread with `poll()` for every client;
`src/api/rtsp_play.c`, a thread per recording being played, reading the
store through `src/core/rec_replay.c`.

- A stream being served has a **tap** (`stream_tap.h`) and a **ring** of
  RTP packets. The camera's session thread packetizes each access unit
  into the ring once, however many clients watch it, and wakes the server
  thread; it never waits for a client.
- A **client is a position in the ring**. The server thread copies the
  packets from there into the client's output (64 KiB, framed for
  interleaved TCP) as fast as its socket takes them, or sends them as UDP
  datagrams (at most 32 KiB a turn, turns 4 ms apart while it is behind:
  UDP has no flow control, and a GOP sent at once would overflow buffers
  on the way).
- A **client that falls behind** (it stopped reading, or its link is slower
  than the camera) is overtaken by the camera: the packets it missed are
  gone, so it goes on at the next keyframe still in the ring, or the next
  to come; its RTP sequence numbers show the gap. Its own socket and
  output are all it holds up. The log says how often (`skipped to a
  keyframe N times`).
- A camera's ring holds the packets' headers and references to its access
  units, which every viewer shares, the NETIP server's and the browsers'
  too ([architecture.md](architecture.md)), at most 4 MiB of them (main
  stream) or 1 MiB (sub-stream). The ring itself starts at 64 KiB or 32 KiB
  and doubles, up to 512 or 256 KiB, at a keyframe when the GOP before it did
  not fit. It is freed 10 s after the stream's last client leaves (at once
  while the viewers' memory is short).
- No allocation per packet or per access unit: per client, a few KiB, and
  its 64 KiB output only while it is behind; per stream, its ring.
