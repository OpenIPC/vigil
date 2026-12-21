# RTMP: push and pull

vigil speaks RTMP both ways:

- **Push**: a camera's stream sent to an RTMP server, such as YouTube,
  Twitch, Facebook or a media server of your own (`rtmp_push`, Network >
  RTMP).
- **Pull**: a stream an RTMP server plays, taken as a camera
  (`protocol: rtmp` or `rtmps`). This is for a camera that can only push,
  such as one on 4G or behind a NAT: it pushes to a media server, and the
  recorder plays it from there.

Either way the video goes as the camera sends it. It is not re-encoded,
and a push opens no second connection to the camera: it sends the same
access units the recorder records and shows. `rtmps://` (RTMP in TLS) works
both ways.

## Push

Each entry of `rtmp_push` (up to 8) sends one channel's main or
sub-stream to one server:

```yaml
rtmp_push:
  - name: youtube
    channel: 2
    stream: main
    url: "rtmp://a.rtmp.youtube.com/live2"
    key: "xxxx-xxxx-xxxx-xxxx"        # sealed in the file (enc:v1:...)
    audio: camera
```

- **`url`**: the server as the service gives it, without the key. Use
  `rtmps://` for a service that wants TLS (Facebook does). Examples:
  `rtmp://a.rtmp.youtube.com/live2`,
  `rtmps://live-api-s.facebook.com:443/rtmp`, `rtmp://live.twitch.tv/app`,
  `rtmp://my-server/live`. The whole path after the host is RTMP's
  "application".
- **`key`**: the stream key, which is the stream's name on the server.
  Whoever has the key can stream there, so it is a secret:
  - It is shown as `***` and sealed in the file.
  - Sent back as `***` it is kept, also through a reorder or a rename,
    but only for the same server. With another host, port or scheme in
    `url`, the key has to be sent again, so a stored key never goes to a
    server it was not given for, nor in the clear after `rtmps://`.
- **`audio`**: what goes in the sound track, always AAC, which is all
  most services take:
  - **`camera`**: the camera's sound.
    - A camera's AAC goes as it is.
    - G.711 or Opus is decoded, mixed to mono, resampled to 48 kHz and
      encoded to AAC at 64 kbit/s.
    - Silence fills the track until the camera's first frame and through
      its gaps.
    - A camera whose AAC turns up after the push started (a camera still
      starting) gets a new connection that sends it as it is.
  - **`silent`**: AAC silence at 48 kHz mono, for a service that wants a
    sound track. YouTube warns without one, and some services drop the
    stream.
  - **`off`**: no sound track.

**Video codecs.** H.264 goes as FLV's AVC. H.265 goes as
[Enhanced RTMP](https://github.com/veovera/enhanced-rtmp) (FourCC `hvc1`),
which YouTube and recent media servers take. A server that takes only
H.264 refuses an H.265 stream, and the entry's state says so; push that
camera's sub-stream there, which is often H.264. A new resolution or new
parameter sets on the camera's side go out as a new sequence header at the
next keyframe.

**Connection.** A lost connection is made again, 5 s after the first
failure and up to a minute apart after more. A push that ran a minute or
longer starts that back-off again.

**A slow uplink.** A push holds frames by reference, not as copies. When
more than 3 s of the stream (or 24 MB) waits for the network, what waits
is dropped back to the next keyframe: the stream jumps rather than
falling ever further behind. The frames dropped are counted in the
status and logged once a minute. The connection itself counts as lost
when nothing at all goes out for 10 s.

**What it costs.** No CPU for the video. A socket and the frames in
flight per push. An encoder for sound only with `audio: camera` and a
G.711 or Opus camera: 48 kHz mono AAC took 3.2 % of one Cortex-A7 core
(SSR621Q, measured). The upload is the stream's own bitrate, so 4–8 Mbit/s
for a 4 MP main stream.

`rtmps://` checks the server's certificate against the system's CA bundle
(`/etc/ssl/certs/ca-certificates.crt`, `ca-certificates` on OpenIPC) and its
name. A server whose certificate does not check out is not connected to,
since the key would be given away there. The bundle is parsed when the
first TLS connection needs it and freed when the last one ends (about
300 KB).

### The status

`GET /api/v1/network/rtmp` ([api.md](api.md#rtmp)), the screen's Network >
RTMP and the web's page show each push's state:

| State | |
|---|---|
| `off` | not enabled |
| `waiting` | the channel's stream is not running (no camera, the camera off) |
| `connecting` | |
| `live` | `server`, `video` ("H.265 2560x1440"), `audio` ("AAC 48 kHz from G.711A 8000 Hz mono"), `kbps`, `bytes`, `live_s`, `dropped` |
| `error` | `message` is the server's own words where it said any ("publish: NetStream.Publish.BadName: ..."), or the network's; `retry_in` |

`reconnects` counts the connections made again since vigild started. The
key is never in the status or the log. A token in the server address's
query (`?token=`) is left out of `server` too.

## Pull

A camera of `protocol: rtmp` (or `rtmps`):

```yaml
cameras:
  - protocol: rtmp
    host: media.example.org
    port: 0                      # 1935; rtmps: 443
    path: "/live/cam1"           # the application and the stream
    sub_path: "/live/cam1_sub"   # optional
```

- **`path`**: the application and the stream. The last element is the
  stream, and a query after it goes with it (`/live/cam1?token=...`).
  RTMP has no login, so `user` and `password` are not used; a server that
  wants a token takes it in the path.
- **Manual add**: offers *RTMP server* and *RTMPS server*, the paths as
  for RTSP. `rtmp://host/live/cam1` is also read as a camera URL.
- **Events**: an RTMP server is not the camera, so its events come over
  ONVIF only when the camera's `onvif_port`/`onvif_path` are set.

What it takes:

- **Video**: H.264, or H.265 as Enhanced RTMP or as the older codec id
  12 that Chinese servers and cameras send. The sequence header's
  parameter sets go before each keyframe.
- **Sound**: AAC and G.711 (8 kHz, as FLV has it). FLV's MP3, Speex and
  Nellymoser are not codecs vigil plays; the video goes on without them.

No keyframe can be asked of a server, so a stream waits for its next one.

## The protocol, as vigil speaks it

[Adobe's RTMP 1.0](https://rtmp.veriskope.com/docs/spec/): the simple
handshake (no digest, as OBS sends it), chunks of 4096 bytes out, the
server's window acknowledged, pings answered. Publishing is
`releaseStream`, `FCPublish`, `createStream`, `publish` (`live`), with
`@setDataFrame onMetaData`. Playing is `createStream`, `play`. `connect`
names `fourCcList: ["hvc1", "avc1"]`, so a server that speaks Enhanced
RTMP knows H.265 is understood.

The code:

- `src/core/rtmp_proto.c`: the formats, pure (addresses, AMF0, chunks
  both ways, FLV tag bodies).
- `src/core/rtmp_client.c`: a connection.
- `src/core/vg_conn.c`: TCP or TLS through mbedTLS.
- `src/core/rtmp_push.c`: the pushes.
- `src/core/source/source_rtmp.c`: the pull.
- `src/core/aac_enc.c`: AAC through vo-aacenc (Apache-2.0), and its
  silence.

Both TLS and the encoder are optional at build time (`VIGIL_TLS`,
`VIGIL_VOAAC`). Without TLS, `rtmps://` is refused with a reason. Without
the encoder, a camera's G.711 goes as silence. `GET /api/v1/network/rtmp`
says which the build has (`tls`, `aac_encoder`).

Tested by `tests/rtmp_test.py` (`rtmp_e2e`), with ffmpeg playing the
servers and socat in front of one for TLS, and the formats by
`test_core`'s `test_rtmp`.
