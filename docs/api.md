# Configuration and HTTP API

`vigild` keeps its settings in one YAML file and serves them, as JSON, together with
its status and live events, over a small HTTP/WebSocket API. A web page, a
phone app or a script can read and change the configuration while video
keeps running; the TV UI and the recorder do not stop.

## The configuration file

Default `/etc/vigil.yaml`, or `vigild -f FILE`. A missing file means the
defaults. It is YAML, like majestic's `/etc/majestic.yaml`;
[vigil.example.yaml](vigil.example.yaml) is a complete one with every
setting explained, exactly as `vigild -w -` prints it; in short:

```yaml
version: 2
cameras:
  - protocol: rtsp
    host: "192.168.1.10"
    user: admin
    password: "enc:v1:…"
    path: /stream=0
    name: Gate
    enabled: true
  - protocol: netip
    host: "192.168.1.11"
    user: admin
    name: Yard
record:
  path: /mnt/sda1/rec
  segment: 60
  keep: 0
api:
  listen: "0.0.0.0:8080"
  auth: true
```

Sections and settings may be left out (they get their defaults), in any
order. Values are typed by the setting they belong to: a boolean is
`true`/`false`, `yes`/`no` or `on`/`off` (any case), an integer is written
in decimal (`060` is refused rather than read as octal), and a string
setting takes the text as it is, so `name: 123` is the name "123". Quote
a value that YAML would otherwise cut short or read differently: a path
with `?`, `#`, `&` or `: `, a password with special characters, leading or
trailing spaces, or an empty string (`""`). `cameras:` with nothing after
it is no cameras. JSON is also valid YAML, so a JSON document loads too.

**Older files.** `version` is the file's format, now 2. Until version 2 a
camera was a URL with its user and password inside
(`url: rtsp://user:pass@host/path`, with `sub_url`, `onvif_url` and
`snapshot_url`), which could not carry a password with `@ / ? # " \ %` or
spaces. A version 1 file, or any camera item with one of those keys, is
converted when it loads and written back in the new form (logged, with
what changed):

- `url` becomes `protocol`, `host`, `port`, `user`, `password`, `channel`
  and `stream` (NETIP and Dahua: `ch=`, `stream=`) and `path` (RTSP). The
  user and password are taken as written, without `%` decoding (vigil
  never escaped them), up to the last `@` before the path; a sealed
  password is opened under its old name (`config:cameras[N].url`).
- `sub_url` on the same host and port: RTSP's path becomes `sub_path`;
  NETIP's and Dahua's is dropped, as their sub-stream is derived; on
  another host or protocol it is dropped and logged. A `sub_url`'s own
  user or password, when they differ from `url`'s, are not kept: a camera
  has one login, the main's (logged).
- `onvif_url` and `snapshot_url` on the camera's host become
  `onvif_port`/`onvif_path` and `snapshot_port`/`snapshot_path`; on
  another host, or `https://` (vigil's HTTP client has no TLS, and the
  fields are plain HTTP), they are dropped and logged (ONVIF is then
  found from the camera's host).
- A `url` that does not read keeps the camera, switched off
  (`enabled: false`) and without a host, logged, to be set again: never
  dropped.

A camera given as just its URL (`- rtsp://…`, enabled, no name), the form
of the `vigil.yaml` that OpenIPC firmware shipped before vigild read the
file itself, is converted the same way. So are the cameras of a version 1
backup on import, and the same keys in a `PUT` ([Camera
passwords](#camera-passwords)).

**Written by vigild.** When the configuration is saved (the API, the
on-screen settings), the file is written anew: two-space indentation,
`key: value`, the cameras as a list, values quoted where needed. Comments
and formatting written by hand are not kept. The file holds the settings
alone: a new one is written beside the old before it takes its place, and a
board's flash may have little room for two. To read it with each section's
and setting's label, help text, limits and default as comments, taken from
the schema below, print it with `vigild -w -` (`-f FILE` when it is not the
default one); a file that has them loads as
before, and loses them at the next save. The accounts file (`api.users`) is
written the same way.

**What the parser takes.** One document of maps, lists and scalars, up to
256 KiB, 8 levels deep (vigild's own file needs 3) and 4096 values. Aliases (`*name`)
are refused, so a small file cannot expand into a huge one; anchors and
tags are ignored; a key given twice is an error. Text is UTF-8: values
sent through the API must be. A `.json` file written by an earlier
version may hold other bytes; it still loads and is saved as JSON, but is
not converted to YAML (`-w` names the setting to fix).

**JSON files.** A file whose name ends in `.json` is read and written as
JSON, the format of earlier versions (`/etc/vigil.json`), so a
configuration in that format keeps working where its path is given with
`-f`. To convert one: `vigild -f /etc/vigil.json -w /etc/vigil.yaml`.
`-w OUT` writes the configuration (the file, with any command-line options
applied) to OUT, mode 0600, and exits without starting anything; `-w -`
prints it as YAML with every setting explained. It refuses to write when the file failed to load, which
would write the defaults instead. `vigild -f /dev/null -w -` prints the
defaults, commented.

| Setting | Type | Default | Meaning |
|---|---|---|---|
| `cameras[]` | array, one per channel at most | `[]` | In tile order: the first is CAM1. |
| `cameras[].protocol` | `rtsp`, `netip`, `dahua`, `hikvision`, `rtmp`, `rtmps`, `hls`, `hlss`, `capture`, `""` | `""` | How the camera is reached ([architecture.md](architecture.md#sources-camera-protocols)): RTSP, Xiongmai's NETIP, Dahua's own protocol, Hikvision, a stream played from an RTMP server ([rtmp.md](rtmp.md#pull)), HTTP Live Streaming over http or https (experimental, [below](#hls)), or a local video input of a DVR board. `""`: an empty slot, no camera. |
| `cameras[].host` | string, ≤ 127 | `""` | The camera's address or host name, nothing else (no `/ ? # @`, spaces, brackets). Required for an enabled camera but `capture` (error at `cameras[N].host`). |
| `cameras[].port` | integer 0..65535 | 0 | 0: the protocol's own (RTSP 554, NETIP 34567, Dahua 37777, RTMP 1935, RTMPS 443, HLS 80, HLSS 443). |
| `cameras[].user` | string, ≤ 63 | `""` | One login for everything vigil asks of the camera: its streams, sub-stream, snapshot, PTZ, talk, settings, ONVIF. Empty: `admin` for NETIP and Dahua, none for RTSP. |
| `cameras[].password` | string, ≤ 127, secret | `""` | The user's password. `***` in the API, sealed in the file ([Camera passwords](#camera-passwords)). |
| `cameras[].channel` | integer 0..255 | 0 | NETIP and Dahua: the device's channel, from 0 (an NVR's or an encoder's inputs); `capture`: the local input N. |
| `cameras[].stream` | `main`, `sub` | `main` | NETIP and Dahua: the channel's stream taken as the camera's main stream; `sub` leaves it without a sub-stream. |
| `cameras[].path` | request path, starts with `/` | `""` | RTSP: the main stream's path and query (`/stream1`, `/cam/realmonitor?channel=1&subtype=0`); empty: `/`. RTMP: the application and the stream (`/live/cam1`, a token after `?`). No spaces (write `%20`). |
| `cameras[].sub_path` | request path | `""` | RTSP: the sub-stream's, for small tiles; empty: none, the main stream everywhere. NETIP and Dahua derive theirs (the same channel's sub-stream). |
| `cameras[].name` | string, ≤ 31 | `""` | Shown in the status and on the tile instead of the host. |
| `cameras[].enabled` | boolean | `true` | A disabled camera keeps its tile (and its CAMn number), empty. |
| `cameras[].events` | `auto`, `netip`, `onvif`, `majestic`, `off` | `auto` | Where the camera's events come from ([Camera events](#camera-events)): `auto` NETIP alarms for a netip camera, a dahua camera's own events, else ONVIF events if it has them; `majestic` as `auto`, and the licence plates of majestic's own feed ([Licence plates](#licence-plates)). Changes without reconnecting the streams (but see `metadata`). |
| `cameras[].metadata` | `auto`, `on`, `off` | `auto` | The ONVIF analytics metadata track of an rtsp camera's stream, for the licence plates in it ([Licence plates](#licence-plates)): `auto` when offered and `events` is `auto` or `onvif`. A change that turns it on or off reconnects the main stream. |
| `cameras[].onvif_port`, `onvif_path` | integer 0..65535, request path | 0, `""` | Its ONVIF device service on the camera's host, for the events and PTZ; the camera's user and password log in. Both unset: found from the host. A port without a path: `/onvif/device_service`; a path with port 0: 80. Set when a camera is added over ONVIF. |
| `cameras[].snapshot_path`, `snapshot_port` | request path, integer 0..65535 | `""`, 0 | Where the camera gives a JPEG over HTTP on its host (`/cgi-bin/snapshot.cgi`; port 0: 80), for a camera whose protocol gives none; the camera's login, Digest or Basic. Empty: its protocol's own ([Snapshots](#snapshots)). |
| `cameras[].snapshots` | `on`, `off` | `on` | Record Mode: pictures by its Snapshot week (`schedule[]`, `kind: snapshot`); `off`, none by the schedule. An older file's (or a PUT's) `snapshot_on_event: on` is read as a Snapshot week of `motion`, `ai` and `alarm` all week, `off` as nothing. |
| `cameras[].rec_detect` | `off`, `low`, `normal`, `high` | `off` | The recorder looking at this camera itself, on a board with a neural-network engine ([detection.md](detection.md); Events > Recorder events): `low` once a second, `normal` 4 times, `high` 8 times, each look waiting for something to move ([detection.md](detection.md#the-motion-gate)); an older `motion` is read as `normal` and written so. What it looks for is the alarm rules' (`rec_human`, `rec_vehicle`, `rec_animal`, `rec_face`, `rec_plate`, `rec_loiter`: the kinds whose rule in force for the camera is enabled; a kind whose model the recorder lacks is not looked for), and the two are kept in step on every write: a kind switched on for a camera at `off` makes it `normal`; its last kind switched off makes it `off`; `off` written with kinds on switches them off (the camera's own rules, disabled); a rate written with no kind on switches all three on. What it finds are the camera's `human`, `vehicle`, `animal` events (origin `recorder`). The engine is shared: past what it has, each camera gets its share. |
| `cameras[].loiter_s`, `loiter_kinds`, `loiter_area` | 0..3600; `both`, `people`, `vehicles`; `x,y,w,h` | 30, `both`, `""` | Loitering (`rec_loiter`, [detection.md](detection.md#loitering)): staying this long (less than 5 counts as 5; 0, a camera from before it, 30), who, where (fractions of the picture; empty, the whole picture). |
| `cameras[].rec_sensitivity` | `low`, `normal`, `high` | `normal` | How sure the recorder's detection must be: the network's score of 60, 45, 30. |
| `cameras[].rec_ignore` | comma list of classes | `""` | The classes the recorder does not report for this camera ([detection.md](detection.md#what-it-looks-for)): of a vehicle `bicycle`, `car`, `motorcycle`, `bus`, `truck`; of an animal `cat`, `dog` (the network's class table, `GET /api/v1/ai/recorder`'s `classes`). Only classes of a kind with several, never every class of a kind (switch the kind off instead). Empty: every class of each kind switched on. |
| `cameras[].ai_push` | `auto`, `plates`, `people`, `faces`, `all`, `off` | `auto` | A netip camera's AI detections with their pictures, asked for over its NETIP connection ([Camera events](#camera-events), AI push) and kept in the images share ([Event images](#event-images)): `auto` licence plates and people, `all` plates, people and faces. A kind the camera refuses is asked again an hour later. Changes without reconnecting the streams. |
| `cameras[].time_sync` | `off`, `on` | `off` | Set the camera's clock to the recorder's local time when it connects, twice a day and when the recorder's own clock was moved: over NETIP (`OPTimeSetting`), a dahua camera's `global.setCurrentTime`, Hikvision's ISAPI, and for an RTSP camera whose `onvif_port` or `onvif_path` is set ONVIF (`SetSystemDateAndTime`, with the recorder's time zone; only when its clock is over 1 s off or its zone another). Changes without reconnecting the streams. |
| `cameras[].record_main` | `auto`, `manual`, `stop` | `auto` | Record Mode of its main stream: `auto` by its Record week (`schedule[]`, `kind: record`; none: all the time), `manual` all the time, `stop` never. Changes without reconnecting the streams. The Record Mode page sets it per channel; an empty slot (`protocol: ""`) keeps it, and `POST /api/v1/channels/N/assign` keeps it for the camera put there. |
| `cameras[].record_sub` | `auto`, `manual`, `stop` | `stop` | Record Mode of its sub-stream, recorded beside the main stream into chunks of its own ([recording.md](recording.md#sub-streams)): for playback over slow links, four cameras at once, an H.264 copy of an H.265 camera, a low-resolution copy kept longer. `auto` by the same Record week as the main stream, `manual` all the time, `stop` not recorded. An older file's (or a PUT's) `on` is read as `auto`, `off` as `stop`. Kept as `record_main` is. |
| `record.path` | absolute path, no `.` or `..` | `""` | For older files and tests; not on the screen or the web page. Where recording goes is automatic: a directory (`rec`) on each disk, array or share in `record_targets` (set to Record in Disk Manager). With `record_targets` empty, this is the one pool's directory ([recording.md](recording.md)). Empty: none. Used only on a disk: see [Where recordings may go](#where-recordings-may-go). |
| `record.segment` | integer 10..3600 | 60 | Not used: every camera, a DVR board's own inputs too, is recorded into the pool. Kept so that older files load. |
| `record.keep` | integer 0..64 | 3 | Not used, as `record.segment`. |
| `record.allow_rootfs` | boolean | `false` | Test-only: count the root filesystem as a disk, for the host tests that record into the build tree. Not on the screen or the web page; the recorder records only onto disks (SATA, USB) and network shares, never onto a board's flash. |
| `record.on_full` | `overwrite` or `stop` | `overwrite` | A full disk: the oldest recordings make room, or recording stops (`REC disk full`) until there is room. |
| `record.chunk_mb` | integer 4..1024 | 256 | The pool's chunk size in MB, set when the pool is made (an existing pool keeps its own). |
| `record.pool_mb` | integer 0..100000000 | 0 | The most the pool takes, MB, on every target; 0: the target less a reserve (2 %, at least 1 GB, less on small media). A pool grows to a larger value, never shrinks. One target's own: `record_targets[].size_gb`. |
| `record.fragment_s` | integer 1..10 | 4 | Longest fragment: one starts at every keyframe and at least this often. |
| `record.flush_s` | integer 0..60 | 0 | How often the recording is forced to the disk (at most this is lost in a power cut); 0: 2 s on disks and shares, 5 s on flash. |
| `record.index_save_s` | integer 30..3600 | 300 | How often the chunk table is saved whole (and at every chunk closed); the journal covers what is between. |
| `record.sub_share` | integer 0..90 | 0 | Set here or in the file only (no page has it). Percent of a full pool the recorded sub-streams keep; the main streams keep the rest, and each kind loses its own oldest video inside its part, so the sub-streams outlive the main ones. 0: no split, the oldest video goes first whichever stream it is ([recording.md](recording.md#sub-streams)). |
| `record.pre_s` | integer 0..30 | 5 | Motion-only hours (`M`): a recording starts this long before the event, from the seconds kept in memory (whole GOPs, so up to one GOP more; all cameras' buffers share 16 MB, and the busiest get less when they do not fit). 0: from the event. |
| `record.post_s` | integer 0..3600 | 10 | Motion-only hours: a recording goes on this long after the camera's last detection ends. An alarm rule's record action keeps its own `alarm_actions.record_post`; the later end counts. Events closer than `pre_s` + `post_s` are one recording. |
| `record.images_pct` | integer 0..20 | 1 | The share of the recording disk kept for the pictures the cameras send with their AI detections (`vigil-images` beside the recording directory; [recording.md](recording.md#event-images)). A pool made or grown leaves it free; an older pool is not made smaller (the share is then what is free beside it). The oldest pictures go when they would take more. 0: none kept. |
| `snapshot.path` | absolute path, no `.` or `..` | `""` | Where snapshots are kept, on a disk or a USB stick (judged like `record.path`). Empty: next to `record.path` (`/mnt/sda1/rec` → `/mnt/sda1/snapshots`; inside it when its parent is not on the disk). |
| `snapshot.source` | `auto`, `camera`, `nvr` | `auto` | Where the screen's and the events' pictures come from ([Snapshots](#snapshots)). |
| `snapshot.max_mb` | integer 0..1000000 | 1024 | The snapshot directory's size; the oldest go past it. 0: no limit (the disk's own space is the limit). |
| `snapshot.quality` | integer 10..95 | 85 | JPEG quality of the pictures vigild encodes itself. |
| `snapshot.event_count`, `event_interval` | 1..10, 1..60 s | 3, 1 | Pictures per camera event in its Snapshot week's event half hours, and the seconds between them. |
| `snapshot.interval` | 5..86400 s | 60 | A picture this often in the Snapshot week's continuous half hours. |
| `snapshot.mail` | boolean | `false` | Mail an event's pictures (to `smtp.to`, when `smtp.enabled`). |
| `schedule[]` | array | `[]` | Each channel's Record and Snapshot weeks, an entry per row (kind of event) of one week ([management.md](management.md#recording-policies)); a channel's entries of one week add up. A channel without Record entries records all the time, without Snapshot entries it takes no pictures by the schedule. |
| `schedule[].camera` | integer, a channel, required | | The channel. |
| `schedule[].kind` | `record`, `snapshot` | `record` | Which week: when its streams are recorded (Record Mode `auto`), or when pictures are taken. |
| `schedule[].event` | `continuous`, `motion`, `alarm`, `ai`, `pos`, `""` | `""` | The row's kind of event. A half hour records (takes pictures) when its `continuous` row is on, or an event row is on and that event goes on: `motion` the camera's motion; `ai` a person, a face, a vehicle, an animal, a line crossed, a field entered; `alarm` its alarm input or another alarm it raises, or an alarm rule's record action; `pos` a POS terminal's sale, which nothing reports yet (never on). Recording: from `record.pre_s` before an event to `record.post_s` after. `""`: an older file's entry, its letters `C` continuous and `M` motion, AI and alarms. |
| `schedule[].mon` … `sun` | 48 letters of `C`, `M`, `A`, `I`, `P`, `-` | all `C` | One per half hour from 00:00 local time: the row's letter (any letter counts) on, `-` off. |
| `quota[]` | array, one per channel at most | `[]` | Limits shared by channels ([management.md](management.md#recording-policies)); a channel in none is limited only by the disk. An older file's per-camera entry (`camera: N`) is read as a quota of that channel alone, named `CAMN`; so is one PUT in that shape. |
| `quota[].name` | `[A-Za-z0-9_-]`, 1..23, required, unique | | Its name. |
| `quota[].cameras` | text: channels `"1,3"` | `""` | The channels that share it; a channel is in one quota at most. |
| `quota[].max_gb`, `max_days` | integer | 0 | The most gigabytes their main streams' recordings take together, and the most days any of them is kept; 0: no limit. |
| `quota[].sub_max_gb`, `sub_max_days` | integer | 0 | The same for their recorded sub-streams (`cameras[].record_sub`). |
| `nas[]` | array, up to 8 | `[]` | Network shares, each mounted at `/mnt/nas/<name>` ([management.md](management.md#network-storage)). An older file's single `nas:` object is read as one share named `nas`, and the recording paths under `/mnt/nas` move to `/mnt/nas/nas`. |
| `nas[].name` | `[a-z0-9_-]`, 1..16, required, unique | | Its mount point's name. |
| `nas[].type` | `smb`, `nfs` | `smb` | `cifs` is read as `smb`. |
| `nas[].server`, `share` | strings, required | | Host name or IPv4 address; SMB: the share (`share/dir`), NFS: the exported path. |
| `nas[].nfs_version` | `3`, `4` | `4` | NFS: 3 is `vers=3,nolock`; 4 tries 4.2, then 4.1, then 4.0. |
| `nas[].user`, `password` | strings | `""` | SMB; the password is shown as `***` and kept when sent back so (matched by `name`). |
| `nas[].guest` | boolean | `false` | SMB: the guest login instead of a user (one of the two is required). |
| `nas[].options` | string | `""` | Added to the mount's own; a `vers=` here is taken as it is. |
| `ddns.enabled`, `provider`, `host`, `user`, `password`, `url`, `interval` | | off, `dyndns`, 10 min | Dynamic DNS: `dyndns`, `noip`, `freedns` (freedns.afraid.org: `user` and `password` of the account, or no `user` and the host's update key as `password`) or `custom` (`url` with `{host}`, `{user}`, `{password}`). |
| `telegram.enabled`, `token`, `chats` | | off | The Telegram bot the alarm rules' `telegram` action sends through: its token (sealed, `***` in answers), chat ids (`123456`, `-1001234567890`) or `@channel` names separated by commas. |
| `telegram.photo` | boolean | `true` | A picture of the camera with the message (a camera's alarms). |
| `telegram.api` | URL | `"https://api.telegram.org"` | The Bot API server: Telegram's, or one of your own (`telegram-bot-api`) where the recorder cannot reach Telegram. |
| `hooks[]` | array, at most 8 | `[]` | Webhooks: HTTP requests the alarm rules send ([Webhooks](#webhooks)). |
| `hooks[].name` | `[A-Za-z0-9_-]`, 1..23, required, unique, not `all` | | What `alarm_rules[].hook` names it by. |
| `hooks[].enabled` | boolean | `true` | Off: nothing is sent to it. |
| `hooks[].url` | `http://` or `https://`, required | | With placeholders, URL-encoded ([Webhooks](#webhooks)). |
| `hooks[].method` | `post`, `put`, `get` | `post` | `get` sends no body. |
| `hooks[].body` | text (line breaks and tabs, no other control characters) | `""` | A template with the same placeholders, JSON-escaped; empty: the alarm as JSON. `application/json` when it starts with `{` or `[`, else `text/plain`. |
| `hooks[].auth`, `user`, `token` | `none`, `bearer`, `basic`; string; string | `none` | `bearer`: `Authorization: Bearer <token>`; `basic`: `user` and the password in `token`. `token` sealed, `***` in answers; sent back as `***` it is kept (the stored hook's of that name). `bearer` and `basic` need it. |
| `hooks[].snapshot` | boolean | `false` | A picture of the camera as the alarm starts, sent with it as `multipart/form-data` (`post`, `put`): the body as the field `event`, the JPEG as the file `snapshot`. |
| `hooks[].on_stop` | boolean | `false` | The alarm's end too (`state` `stop`). |
| `hooks[].timeout` | seconds 1..60 | 10 | A request that takes longer is given up (and tried once more). |
| `hooks[].verify_tls` | boolean | `true` | Off: a server's self-signed certificate is taken. |
| `telegram.clip` | integer 0..60 | 0 | Seconds of the camera's recording from the alarm's start (with `record.pre_s` before it), sent once recorded; 0: none. At most 16 MB. |
| `upnp.enabled`, `http_port`, `rtsp_port` | | off | Kept; no UPnP client yet. |
| `smtp.enabled`, `server`, `port`, `security`, `user`, `password`, `from`, `to` | | off, 587, `starttls` | Mail: trouble events, and a test mail. `to` is a comma-separated list. |
| `network.vnic` | boolean | `false` | VNIC: a camera at a private address (10/8, 172.16/12, 192.168/16, 100.64/10) that none of the recorder's addresses and no route but the default one reaches gets an automatic alias in its /24 on `eth0` ([Management](#management), aliases). |
| `ip_aliases[]` | array, up to 16 | `[]` | More IPv4 addresses for an interface, kept by vigild (`ip addr add`, labelled `<interface>:vg`) beside its static or DHCP address. |
| `ip_aliases[].interface` | interface name, 12 characters at most | `eth0` | |
| `ip_aliases[].address` | `a.b.c.d/prefix`, required | | Not 0/8, 127/8 or multicast; below /31 not the subnet's own or broadcast address. Listed twice (on any interface), or an address an interface has already (its own, its static one): `400` at this path. |
| `ip_aliases[].auto` | boolean | `false` | Added by VNIC; it removes it again. |
| `alarm.enabled`, `protocol`, `host`, `port`, `path`, `interval` | | off, `http`, 80, `/`, 60 s | Every event POSTed as JSON, and a heartbeat. An alarm rule's `center` posts there too ([Alarms](#alarms)). |
| `alarm_rules[]` | array, a rule of its own for every camera and source of Events' pages at most | `[]` | What an alarm does ([Alarms](#alarms)). The file keeps of each rule only what differs from its defaults. |
| `alarm_rules[].source` | enum, required | | `motion`, `human`, `face`, `vehicle`, `line_crossing`, `intrusion`, `video_loss`, `tamper`, `alarm_input`, `other`, `animal`, `loitering` (a camera's events), `camera_offline`, `disk_full`, `disk_error`, `no_disk`, `rec_failed`, `net_down`, `ip_conflict`, `login_lockout`, `raid_degraded`, `nas_lost`, `disk_warning`, `rec_slow` (the recorder's own), `plate`, `plate_read`, `rec_human`, `rec_vehicle`, `rec_animal`, `rec_plate`, `rec_face`, `rec_loiter` (what the recorder's own detection finds, [detection.md](detection.md)). |
| `alarm_rules[].camera` | integer 0 up to the device's channels | 0 | CAMn the rule is for; 0 every camera (a camera's own rule comes first). The recorder's own alarms take 0. |
| `alarm_rules[].enabled` | boolean | `true` | Off: the alarm is only shown and listed. For `rec_*` also whether the recorder looks for that kind on the camera. |
| `alarm_rules[].mon` … `sun` | 48 letters of `A`, `-` | all `A` | Armed, per half hour from 00:00 local time; outside, the alarm is only listed. |
| `alarm_rules[].latch` | boolean | `false` | Listed (and the buzzer on) after it ends, until acknowledged. |
| `alarm_rules[].cooldown` | seconds 0..86400 | 30 | A start this soon after the actions ran runs none. |
| `alarm_rules[].popup`, `toast`, `buzzer`, `record`, `snapshot`, `mail`, `telegram`, `center` | booleans | `toast` on | The actions ([Alarms](#alarms)); `telegram`: a message through the `telegram` bot, each start its own. |
| `alarm_rules[].hook` | a webhook's name, `all`, or `""` | `""` | The webhook the alarm goes to (`hooks[].name`; `all`: every one), each start (and stop, as the hook says) after the cooldown. A name no hook has is refused, and a hook a rule names cannot be removed. |
| `alarm_rules[].record_cameras` | `"1,3"` | `""` | Channels recorded too. |
| `alarm_rules[].ptz_camera`, `ptz_preset` | 0..16, string | 0, `""` | A PTZ camera sent to a preset when the alarm starts. |
| `alarm_rules[].alarm_out`, `camera_out` | `"1,2"` (outputs 1..8) | `""` | The recorder's own alarm outputs, and the camera's, switched on ([Alarms](#alarms)). |
| `alarm_rules[].ftp` | boolean | `false` | The alarm's snapshot and clip to `alarm_actions.ftp_share`. |
| `alarm_rules[].tour` | `"1,3"` | `""` | Cameras shown full screen in turn on the recorder's screen, `alarm_actions.tour_secs` each. |
| `alarm_actions.popup_secs` | seconds 3..600 | 10 | How long a popup shows its camera full screen. |
| `alarm_actions.buzzer_gpio`, `buzzer_active_low` | -1..1023, boolean | -1, `false` | The buzzer's GPIO (sysfs numbering); -1 the board's own (SSR621Q NVR: GPIO 34), else none. |
| `alarm_actions.buzzer_secs` | seconds 0..3600 | 30 | At most this long after the alarm started; 0 until acknowledged or over. |
| `alarm_actions.record_post` | seconds 0..3600 | 30 | Recording goes on this long after an alarm ends (its record action; `record.post_s` is the camera's own detections', and the later end counts). |
| `alarm_actions.mail_to`, `mail_interval` | addresses, seconds 10..86400 | `""` (`smtp.to`), 60 | Where alarm mails go, and at most one this often. |
| `alarm_actions.out_secs` | seconds 0..3600 | 10 | How long an alarm keeps an alarm output on; 0 while it lasts (latched: until acknowledged). |
| `alarm_actions.out_gpios`, `out_active_low` | GPIO numbers, comma-separated (up to 8); boolean | `""`, `false` | The recorder's alarm outputs 1, 2, ... as GPIOs (sysfs numbering); `""` the board's own where vigil knows them (`hal_alarm_out`; none so far). |
| `alarm_actions.ftp_share`, `ftp_what` | an FTP share's name; `both`, `snapshot`, `clip` | `""`, `both` | Where the rules' `ftp` uploads go, and what. |
| `alarm_actions.tour_secs` | seconds 2..600 | 10 | Each camera of a rule's tour full screen this long. |
| `alarm_actions.plates` | plates, comma-separated | `""` | The licence plates that raise the alarm `plate` when a camera reads one (whole plates; case, spaces and the Latin and Cyrillic look-alikes do not count, `?` any one character, `*` any number, alone every plate; [Licence plates](#licence-plates)). |
| `time.ntp`, `time.ntp_interval` | boolean, minutes 10..1440 | `true`, 60 | NTP on (the firmware's ntpd, with the servers of `/etc/ntp.conf`), and how often vigild checks itself. |
| `ui.language`, `date_format`, `time_format` | enums | `en`, `YYYY-MM-DD`, `24h` | The on-screen UI. The language (`en`, `es`, `pt`, `ru`, `zh`) is also the web interface's where a browser has not chosen its own (docs/i18n.md). |
| `api.listen` | `"port"` or `"a.b.c.d:port"` | `"0.0.0.0:8080"` | Where the API listens (IPv4). Empty: no API. A change moves it at once ([Ports](#ports)). |
| `api.auth` | boolean | `true` | Require a login. See [Authentication](#authentication). |
| `api.user` | string | `"root"` | The system account: it logs in with every permission (and as `admin` while no user of that name exists). |
| `api.shadow` | absolute path | `"/etc/shadow"` | The shadow file holding that account's password hash. |
| `api.users` | absolute path | `"/etc/vigil.users.yaml"` | vigil's own users and groups ([Accounts and permissions](#accounts-and-permissions)). |
| `web.enabled` | boolean | `true` | The [zero channel](#zero-channel): the screen, mouse and keyboard in a browser. Off: its pages answer `503` and its viewers are disconnected. |
| `web.listen` | `"port"` or `"a.b.c.d:port"` | `"0.0.0.0:80"` | Where its web server listens (IPv4). Empty: none. A change moves it at once ([Ports](#ports)). |
| `web.fps` | integer 1..30 | 15 | Its pictures a second, at most. |
| `rtsp_server.enabled` | boolean | `true` | The cameras' streams and their recordings to other clients over RTSP ([docs/rtsp.md](rtsp.md)). |
| `rtsp_server.port` | integer 1..65535 | 554 | Its TCP port; it counts in [Ports](#ports). |
| `rtsp_server.auth` | boolean | `true` | Require a Digest login of a user with the `live` permission (the cameras), `playback` (their recordings). |
| `rtsp_server.clients_max` | integer 0..160 | 0 | Clients being sent a stream at once; 0: no limit but on the recordings played at once (8 to 24, by RAM). (`max_clients` before; its old default, 8, reads as no limit.) |
| `discovery.interfaces` | string | `""` | Interfaces to search for cameras on, comma separated; empty: every IPv4 interface ([Discovery](#discovery)). |
| `discovery.targets` | IPv4 addresses, comma separated | `""` | Also searched by unicast: cameras on a routed subnet. |
| `discovery.prefer` | `netip`, `dhip`, `onvif`, `sadp`, comma separated | `"netip,dhip,onvif,sadp"` | The protocol a camera that answers several is added with, and named by (vendor, model, host name), except that NETIP and DHIP name a device before ONVIF and SADP whatever the list (an XM camera's SADP responder says Hikvision); protocols the list leaves out come after it in this order. The earlier default, `"netip,sadp,onvif,dhip"`, reads as the new one. |
| `discovery.dahua_native` | boolean | `false` | A Dahua device found (DHIP) is added over Dahua's own protocol (`protocol: dahua`, its TCP port, events and PTZ over it) rather than its RTSP path. Off by default: Dahua's own protocol is not confirmed on a real camera yet, the RTSP path is. |
| `qos.type` | `off`, `standard`, `custom` | `"off"` | DSCP marking of vigild's packets ([QoS](#qos-dscp-marking)). `off`: DSCP 0 everywhere; `standard`: the defaults below; `custom`: the four values below. |
| `qos.video` | integer 0..63 | 34 (AF41) | The zero channel's picture (`web.listen`'s WebSocket); the RTSP server's video (its RTP over UDP, an interleaved connection from its `PLAY`); the NETIP server's live streams. |
| `qos.management` | integer 0..63 | 16 (CS2) | The HTTP API and the web server's pages and logins, the ONVIF service and WS-Discovery, the RTSP and NETIP servers' requests (and NETIP's search answers), DDNS, camera searches. |
| `qos.camera` | integer 0..63 | 34 (AF41) | vigild's connections to cameras: RTSP and NETIP control and the ACKs of their video. |
| `qos.alarm` | integer 0..63 | 18 (AF21) | The API's event WebSocket (`/api/v1/ws`), the alarm center's POSTs, mails. |
| `lldp.enabled` | boolean | `false` | Announce this recorder over LLDP (IEEE 802.1AB) and list the neighbours (`GET /api/v1/network/lldp`). Needs root. |
| `lldp.interval` | integer 5..3600 | 30 | Seconds between announcements; their TTL is 4 times it. |
| `lldp.interfaces` | interface names, comma separated | `""` | Where to announce; empty: every wired Ethernet interface that is up (not Wi-Fi, bridges or tunnels). |
| `onvif_server.enabled`, `.port` | boolean, integer 1..65535 | `true`, 8899 | vigild as an ONVIF device ([onvif.md](onvif.md)); 80, ONVIF's usual port, is the web server's, 8899 is XM's. Its port counts in [Ports](#ports). |
| `netip_server.encryption` | `disable`, `enable`, `force` | `enable` | Encrypted logins and requests from XM's clients: none, those that can, only those ([security.md](security.md), "NETIP encryption") |
| `netip_server.enabled`, `.port` | boolean, integer 1..65535 | `true`, 34567 | vigild as an XM NETIP device ([NETIP server](#netip-server)); 34567 is XM's. Its port counts in [Ports](#ports). |
| `rtmp_push[]` | array, up to 8 | `[]` | The cameras' streams pushed to RTMP servers ([rtmp.md](rtmp.md), [RTMP](#rtmp)). Needs the `network` and `system` permissions, as the alarms' pictures do. |
| `rtmp_push[].name` | 1..23 of letters, digits, space, `.`, `_`, `-`; required, unique | | A label. |
| `rtmp_push[].enabled` | boolean | `true` | Push it. |
| `rtmp_push[].channel` | integer 1.. | 1 | The channel pushed. |
| `rtmp_push[].stream` | `main`, `sub` | `main` | Its stream, as the camera sends it. |
| `rtmp_push[].url` | `rtmp://` or `rtmps://host[:port]/app`; required | | The server, without the key. |
| `rtmp_push[].key` | text; required, secret | | The stream key: `***` in answers, sealed in the file; `***` sent back keeps it for the same entry (by name; a renamed one by its address) on the same server (host, port and `rtmps`), and is refused otherwise. |
| `rtmp_push[].audio` | `camera`, `silent`, `off` | `camera` | The sound, as AAC: the camera's (encoded from G.711 or Opus), silence, or no track. |
| `p2p[]` | array, up to 8 | `[]` | Camex networks this recorder joins, a camex client each ([p2p.md](p2p.md), [P2P](#p2p)). |
| `p2p[].name` | 1..23 of letters, digits, space, `.`, `_`, `-`; required, unique | | A label; the API names the entry by it. |
| `p2p[].enabled` | boolean | `true` | Run its client. |
| `p2p[].server`, `port` | host name or IPv4 address (required), integer 1..65535 | 5800 | The camex server. |
| `p2p[].network` | string, 1..63 bytes, required | | The network's name, which is its key: shown as `***`, kept when sent back so (by position for `PUT /config/p2p`, by name for `/network/p2p/<name>`), sealed in the file. One network is joined once per client ID. |
| `p2p[].server_pubkey` | base64, 44 characters | `""` | The server's `public_key` (`camex --genkey`); empty: the key the server gives first is kept and checked from then on. |
| `p2p[].client_id` | 0..31 of letters, digits, `.`, `_`, `-` | `""` | The client's ID on the server, which its tunnel address follows from; empty: the MAC of the default route's interface. |
| `p2p[].options` | string | `""` | More of camex's client options, `--name=value` or `--name value`: `--mtu`, `--transport` (`udp`, `tcp`), `--keepalive`, `--server-timeout`, `--network-selector`, `--create-network`, `--web-port`, `--bind-dev`, `--verbose`; nothing else. |
| `plugins[]` | array, up to 4 | `[]` | The plugins set up ([plugins.md](plugins.md)); [Plugins](#plugins) sets them one at a time. |
| `plugins[].id` | the plugin's directory; required, unique | | |
| `plugins[].enabled` | boolean | `false` | Run it. |
| `plugins[].settings` | a JSON object as text | `""` | Its own settings: shown as `***`, sealed in the file. |

`GET /api/v1/schema` returns this table as data (below), so it is never out
of date for a client.

**Loading.** Every value is checked against the schema. A file that is not
valid YAML (`/etc/vigil.yaml: not valid YAML: ... (line 7, column 3)`), or
holds an invalid value, is logged with each error and its path
(`/etc/vigil.yaml: record.segment: 5 is out of range 10..3600`), and
`vigild` runs with the defaults; the file is left as it is, and kept as
`FILE.bad` (a hard link, or a copy where the filesystem has no links) when
a new configuration is saved over it. If no copy can be made, nothing is
saved over it. Keys `vigild` does
not know are skipped, so a configuration written by a newer `vigild` still
loads in an older one.

**Saving.** The API writes a new, exclusively created `FILE.XXXXXX` (mode
0600: it holds camera passwords; a fixed name could already be someone's
file or symlink), `fsync`s it, renames it over `FILE` and `fsync`s the
directory, so a power cut leaves either the old or the new file, never a
torn one. A new configuration takes effect only once it is saved. Paths
that do not fit vigild's buffers (`-f` 255 bytes, `-c` 511, `-o` 191) are
refused at startup rather than shortened.

**Command-line options** override the file for that run. Precedence:
schema defaults < the file < options. `-c URL` replaces the file's camera list
with cameras given as older files' URLs (`rtsp://user:pass@host/path`,
`netip://…`, `dahua://…`, `capture:N`; the user and password as written),
for a quick run (a password with `/`, `?` or `#` has to go in the file),
`-o` sets `record.path` (`none` = `""`), `-S` and `-K` set `record.segment`
and `record.keep` (out-of-range values are brought into range, with a log
line). Options are not written back by themselves; but the API's view, and
what a `PUT` saves, is the configuration in force, options included.

## Where recordings may go

`vigild` creates the recording directory itself. With the disk it is meant
for not mounted, that would create it on the root filesystem underneath the
mount point and record there: on a board, onto the flash, until it wears out
or fills up. So a directory is recorded to only when it is, or would be
created, on a disk. The deepest part of `record.path` that exists decides:

- it must not be on the root filesystem (its `st_dev` is not that of `/`),
  unless `record.allow_rootfs` is on;
- the filesystem it is on (the longest mount point in
  `/proc/self/mountinfo` that holds it, after links are resolved) must not be
  one without a disk — `tmpfs`, `ramfs`, `proc`, `sysfs` and the like — or
  flash — `jffs2`, `ubifs`, `squashfs`, `cramfs`, `romfs`, `yaffs`; any other
  type (`vfat`, `exfat`, `ext4`, `xfs`, `btrfs`, `ntfs`, `nfs`, `cifs`, FUSE, …)
  is a disk. RAM and flash are refused whatever `allow_rootfs` says, a root
  filesystem of that kind included. Where mountinfo cannot be read, a
  directory off the root filesystem cannot be told apart from RAM, and is
  refused (`error`);
- it must not be mounted read-only.

Only the part below that directory is created, so nothing is ever made
above the mount point. Otherwise nothing is recorded. The channels report
why (`rec_state`), and the store looks again every 10 s, so recording
starts by itself once the disk is mounted. While recording, the directory is
looked at again every 5 s, so a disk that goes away stops recording before
a chunk could be written on the mount point left behind; the store then
waits for it the same way. The
configuration is not changed: `record.path` stays what was set.

**Several targets** (`record_targets`, `record_groups`;
[recording.md](recording.md#several-targets)): each target's directory is
judged the same way, every 5 s while it is mounted. A target names a
directory (`path`) or a disk (`disk`: `uuid:<its filesystem's UUID>`,
`label:<label>`, `dev:<device>`) with `dir` under wherever that disk is
mounted; ids are unique, each target has a disk or a path; `size_gb` (0..1000000,
default 0) is the most its pool takes there, GB, a pool larger cut to it
(the video past it deleted; [recording.md](recording.md#several-targets)),
0: `record.pool_mb`. A `read-only`
target may be on a filesystem mounted read-only. Without `record_targets`,
`record.path` is the one target, `main`. A group lists the channels whose
main stream (`cameras`), sub-stream (`sub`) and snapshots (`snap`) go to
it; a sub-stream in no group's `sub` goes beside its main stream.

## What applies when

Every setting applies while `vigild` runs (`"live"` in the schema). The main thread notices the new configuration within a fraction
of a second and:

- **renames** a camera without touching its stream;
- **restarts** only the cameras whose address (protocol, host, port,
  login, paths) or enabled flag changed; a change
  to `record` restarts every camera; a new `record.path` closes the pool and
  opens the one there;
- leaves the others alone: their video and recordings go on.

The result is reported as events (`config applied`, `CAMn added`,
`restarted`, `removed`, `config: N camera(s) failed`) on the TV's event
strip, in the log and on the WebSocket. `status.config` shows the saved
(`generation`) and the running (`applied`) configuration.

## QoS (DSCP marking)

With `qos.type` other than `off`, vigild sets the DSCP of the packets it
sends (`IP_TOS` = DSCP << 2 on IPv4, `IPV6_TCLASS` on IPv6; the ECN bits
stay 0), by traffic class:

| Class | What |
|---|---|
| video | the zero channel's WebSocket on `web.listen` (port 80), from its upgrade on; the [RTSP server](rtsp.md)'s RTP and RTCP over UDP, and each interleaved RTSP connection from its `PLAY` to its `TEARDOWN`; a NETIP connection carrying a live stream, from the stream's start |
| management | the API's, the web server's, the ONVIF service's, the RTSP server's and the NETIP server's listeners, so every connection they accept (pages, logins, REST calls, ONVIF, RTSP and NETIP requests); WS-Discovery; the NETIP server's answers to XM's search; DDNS updates (curl); the camera searches' broadcasts |
| camera | every connection vigild makes to a camera (RTSP, NETIP, the discovery jobs' NETIP logins), from its SYN; RTSP runs over TCP (interleaved), so the video's ACKs carry it too |
| alarm | the API's event WebSocket `/api/v1/ws`, the alarm center's POSTs and the mails (curl's `ip-tos`, which curl has since 8.9: OpenIPC's curl 8.15 does) |

A change applies at once: new sockets get the new values; the listeners,
the camera sessions and the WebSockets open are marked again. An open
HTTP connection to the API or the web pages keeps its mark until it is
closed (they are short). What vigild does not send is not marked: sshd,
ntpd, the firmware's own `httpd` would need iptables' `DSCP` target, and
the OpenIPC kernels built for these boards have no netfilter.

## Ports

`web.listen`, `api.listen`, `rtsp_server.port`, `onvif_server.port` and
`netip_server.port`: no two on one port (an empty listen holds none); a
`PUT` that would put two there is refused (`400`, the later one's path:
`onvif_server.port: port 80 is web.listen's already`). A file that has
them clash is still loaded, with the clash logged: the server that starts
second does not get the port.

A changed `api.listen`, `web.listen` or (while that server is on)
`onvif_server.port`, `rtsp_server.port` or `netip_server.port` is tried before it is saved (bound for a moment, as
the server will): a port another program holds, one below
1024 without root, or an address the recorder does not have is refused
with the reason (`api.listen: port 8081 is in use ...`). Saved, the server
moves at once: it stops (its open connections and WebSockets close) and
listens on the new port. Should that fail all the same (the port was taken
in between), it goes back to the old one, the setting is put back, the
event `api port: ...` (`rtsp port: ...`) says why, and Network -> Ports
shows it. The ONVIF
server follows its port itself (`src/api/onvif.c`), and if the port cannot
be had it tries again every 30 s; the page says so. The NETIP server moves
with the configuration too (its clients reconnect and find it again by
XM's search); if the new port cannot be had it stays on the old one, the
event `netip port: ...` and the page saying so.

## Authentication

HTTP Basic, checked against vigil's own users ([Accounts and
permissions](#accounts-and-permissions)) or the system account: the hash
of `api.user` in `api.shadow` is verified with `crypt(3)` (whatever
methods the C library supports: `$1$`, `$5$`, `$6$`, …), and compared in
constant time. HTTP Digest (MD5, `qop=auth`, realm `vigil`) is taken too,
against vigil's users and the system account whose passwords vigil keeps
sealed ([security.md](security.md)): it is what ONVIF clients send for a
snapshot URI. Digest nonces are vigild's own, good five minutes (then
`stale=true`), and a request whose nonce count was used before is refused
as a replay. Without credentials, or with wrong ones, the answer is
`401` with `WWW-Authenticate: Basic realm="vigil"` and a second
`WWW-Authenticate: Digest realm="vigil", qop="auth", nonce=…`; a user who logged in
but lacks the permission an endpoint needs gets `403`
`{"error": "permission denied", "needs": "storage"}`.

- A failed login is answered after one second. From the fifth failure in a
  row **from one client address**, every login from that address (even a
  right one) gets `429` with `Retry-After` for 2, 4, 8, … up to 60 seconds,
  without the password being looked at; a success from it resets its count.
  Other addresses are not affected, so a stranger on the network cannot lock
  the owner out (32 addresses are tracked; the one that failed least
  recently makes room). The trade-off: an attacker with many addresses
  gets five tries per address before its lockout; what bounds guessing
  overall is the one-second answer on each of the 8 workers (at most 8
  guesses a second, whatever the addresses) and `crypt()` running one at a
  time. While such a flood lasts, the API answers slowly for everyone; it
  does not lock anyone out afterwards. Clients behind one NAT address share
  a count.
- An account without a password (an empty hash field, as OpenIPC ships
  `root`) or a locked one (`!`, `*`) cannot log in: set a password with
  `passwd`. The reason is logged once.
- A good login is remembered for five minutes (as a keyed digest, not the
  password, four logins at a time), so a polling client does not run
  `crypt()` every time; a change to the shadow file or the users file ends
  it, so a disabled user or a new password counts at once.
- Basic authentication sends the password in clear on every request. The
  API has no TLS: use it on a trusted network, or put a TLS proxy or an SSH
  tunnel in front.
- `"auth": false` turns all of this off, permissions included: **anyone who
  can reach the port can change the configuration** (and point a camera anywhere). `vigild`
  logs `listening … WITHOUT authentication`. Only for a closed network or
  with `listen` on `127.0.0.1`.

Browsers send cached credentials with a WebSocket upgrade, so the WebSocket
refuses an `Origin` that is not the host it was asked for: a page elsewhere
cannot read the NVR through the user's login. Plain HTTP calls from another
origin are stopped by the browser itself (`PUT` needs a CORS preflight, which
gets a `401`).

## Accounts and permissions

Besides the system account, vigil has users of its own, each in a group
that says what its users may do. They are kept in `api.users`
(`/etc/vigil.users.yaml`, mode 0600), YAML written by `vigild`
like `vigil.yaml`; passwords are stored as `crypt(3)` hashes (SHA-512,
`$6$`, with a random salt; SHA-256 or MD5 where the C library has no
SHA-512), which check the logins that send the password (the API, the web
page, the screen), and **sealed** beside them (`password_enc`, AES-256-GCM
under `vigil.key`: [security.md](security.md)), from which the RTSP, ONVIF
and NETIP servers work out what their clients prove they know. Neither
leaves `vigild`: the API shows `"password_set": true`. A password set
through the API or the screen works on every server at once.

Permissions: `live` (live view, status, events), `playback` (also the
detections found again and their statistics, the recordings over RTSP and ONVIF), `ptz`,
`cameras` (the camera list, discovery, the cameras' detection settings and their own image, encoding and OSD settings), `storage` (recording, schedule,
quota, disks, network storage), `network` (network, DDNS, UPnP, mail,
alarm center, QoS, LLDP), `system` (time, host name, the UI's settings, the whole
configuration), `users` (accounts, and the `api`, `web` and
`rtsp_server` sections, which decide who gets in at all), `remote` (the [zero
channel](#zero-channel): the screen, mouse and keyboard from a browser,
which is the console, and the screen's stream over RTSP, `/ch0`), `backup` (copying recordings to files on the
recorder's disks and shares, [Video backup](#video-backup): apart from `storage`,
which formats disks, and from `playback`, which is enough to download a
recording to the browser), `talk` (talking to the cameras' speakers,
[Talk](#talk): apart from `live` and `ptz`, as what is said is heard
wherever the camera stands). Two groups always exist: **admin**, every
permission, which cannot be changed or deleted, and **user**, live view
and playback to start with, which can be changed but not deleted. At most
16 groups and 32 users; user and group names are 1 to 31 of `a-z 0-9 _ . -`.

**Logging in.** A user of the file, enabled, with its password, gets its
group's permissions. The system account (`api.user`, `root`) always logs
in, with every permission, whatever the file says, so a broken or lost
users file never locks the owner out; `admin` is that account too, with
its password, until a user named `admin` is created. A user named `root`
cannot be created.

**Migration.** Nothing changes for an existing installation: with no users
file, only `root` (and `admin`, as its other name) can log in, with every
permission, as before. Users added through the API or the on-screen
settings create the file. If it cannot be loaded (invalid YAML, a bad
name), its users cannot log in (logged), `root` still can, and nothing is
saved over it until it is fixed or removed.

| Endpoint | Needs |
|---|---|
| `GET /status`, `/ws` | `live` |
| `GET /alarms`, `POST /alarms/ack` | `live` |
| `GET /schema`, `/me`, `/jobs/…` | a login |
| `GET /config` | `system` |
| `PUT /config` | every permission but `remote` and `talk` |
| `/config/cameras`, `discovery` | `cameras` |
| `/config/record`, `snapshot`, `schedule`, `quota`, `nas` | `storage` |
| `/config/ddns`, `upnp`, `smtp`, `alarm`, `onvif_server`, `qos`, `lldp`, `netip_server`, `network`, `ip_aliases` | `network` |
| `/config/telegram`, `hooks`, `/network/telegram/…`, `/network/hooks/…` (where the alarms' pictures and clips go) | `network` and `system` |
| `/config/time`, `ui`, `display`, `alarm_rules`, `alarm_actions`, `models` | `system` (`GET /config/alarm_rules`: `live`, as the screen's Events pages show the rules) |
| `/config/live` | `live` |
| `/config/ai_feed` | `system` |
| `/config/views` | `GET` `live`, `PUT` `system` |
| `/config/api`, `web`, `rtsp_server` | `users` |
| `/network/…` (the rest) | `network` |
| `/system/config/…`, `/system/reset` | `system` and `users` |
| `/system/…` | `system` |
| `/disks…`, `/storage/…` | `storage` |
| `GET /record/…` | `playback` |
| `DELETE /record/recordings`, `POST /record/takeover` | `storage` |
| `/channels/<n>/snapshot.jpg`, `POST /channels/<n>/snapshot` | `live` |
| `GET /snapshots…` | `playback` |
| `DELETE /snapshots/…` | `storage` |
| `/channels/<n>/ptz` | `ptz` |
| WebSocket `/channels/<n>/audio` | `live` |
| `/channels/<n>/talk` (and its WebSocket) | `talk` |
| `/discovery…`, `/channels/…` (the rest) | `cameras` |
| `/users…`, `/groups…` | `users` |
| `/alarms`, `/alarms/ack`, `/alarms/caps` | `live` |
| `/alarms/buzzer_test` | `system` |
| `/logs/alarms…` | `live` |
| `GET /ai/recorder`, `GET /ai/models` | `live` |
| `/ai/models/…` (check, download, cancel, remove) | `system` |
| `/logs`, `/logs/operations…`, `/logs/system…` | `system` |
| anything else | `system` |

The table is one function, `api_perm_needed` (`src/api/api_perm.c`),
read before any request is dispatched: an endpoint not listed there needs
`system`, never nothing.

| Method and path | |
|---|---|
| `GET /api/v1/me` | `{"user": "anna", "permissions": ["live", "playback"]}` (`user` is `""` with `api.auth` off). |
| `GET /api/v1/users` | `[{"name", "group", "enabled", "password_set"}]` |
| `POST /api/v1/users` | `{"name", "password", "group": "user", "enabled": true}` → `201` and the user. The password: 4 to 128 characters. |
| `GET`, `PUT`, `DELETE /api/v1/users/<name>` | `PUT` takes any of `group`, `enabled`, `password` (a user is not renamed). |
| `PUT /api/v1/users/<system account>` | `{"password"}` → `200`, `{"name", "system": true, "password_set": true}`: the system account's (`api.user`, `root`) password, written into `api.shadow` (its SSH and console login too) and sealed for RTSP, ONVIF and NETIP ([security.md](security.md)). Only the system account itself may (`403` otherwise, even for `admin`'s group); nothing else of it can be set (`400`). |
| `GET /api/v1/groups` | `[{"name", "builtin", "editable", "members", "permissions": {"live": true, …}}]` |
| `POST /api/v1/groups` | `{"name", "permissions": {"live": true}}` (missing permissions are off) → `201`. |
| `GET`, `PUT`, `DELETE /api/v1/groups/<name>` | `PUT {"permissions": {…}}` changes the ones it names. |

Invalid values are `400` with the usual `errors` list (`user.password`:
"at least 4 characters", `group.permissions.fly`: "unknown permission");
an unknown name `404`; a name taken, a group that still has users, or a
change to a built-in group that is not allowed `409`. Every change is
logged, without passwords.

```sh
curl -u root:PASSWORD -X POST $NVR/api/v1/groups -d '{"name": "viewer", "permissions": {"live": true}}'
curl -u root:PASSWORD -X POST $NVR/api/v1/users -d '{"name": "anna", "group": "viewer", "password": "s3cret"}'
curl -u anna:s3cret $NVR/api/v1/me
```

## Zero channel

The web interface ([web.md](web.md)) at `http://<recorder>/` (port 80,
`web.listen`) has the zero channel as its Console page (and `/console` on
its own): it shows the recorder's screen
as the monitor has it, the video tiles and the UI over them, live, and
takes the browser's mouse, wheel, touch and keyboard as if they were
plugged into the recorder: a KVM, or what DVRs call the zero channel. It
is part of `vigild`'s second web server (`src/api/web.c`), apart from the
API's port, and needs a screen: a platform without one has the web
interface without its Console.

**Who gets in.** A login is always required, whatever `api.auth` says: the
API's accounts and password check (vigil's users, the system account),
whose failures count with the API's (five in a row from one address lock
that address out, for a doubling time up to a minute; every failure is
answered a second late). Every user may log in to the web interface;
only users whose group has the `remote` permission get the zero channel:
by default only **admin** (and the system account).
Until such an account has a password, which on OpenIPC means until root
has one, nobody does. The page logs in with a form (`POST /login`) that
sets a session cookie (`HttpOnly`, `SameSite=Strict`, 12 hours at most,
ended by `POST /logout` or when the shadow or users file changes); the
login form and the WebSocket must come from the recorder's own page
(`Origin`), and the pages may not be framed (`X-Frame-Options`, a
`Content-Security-Policy` without inline scripts). Like the API it has no
TLS: the password and then the cookie cross the network in clear, so
anyone who can watch the traffic can take the session. Use it on a
trusted network, or behind a TLS proxy or an SSH tunnel.

**What they may do** is what someone at the monitor may do. With
`ui.login` off (the default) that is everything; with it on, the menus ask
for the UI's own login, as at the monitor, and check that user's
permissions. `remote` is therefore given to whom you would give the keys
to the room the recorder is in.

| Path | |
|---|---|
| `GET /` | The web interface (its Console page is the zero channel); without a session `302` to `/login`. |
| `GET /console` | The zero channel alone in a page; `403` without `remote`. |
| `GET /login`, `POST /login` | The login form; `user`, `password` → `303` to `/` with the cookie, or the form again with `401` (wrong), `403` (posted from another site), `429` (locked out, `Retry-After`). |
| `POST /logout` | `303` to `/login`, the cookie cleared. |
| `GET /session` | `{"user": "root", "permissions": [...], "console": true, "formats": {"date": "YYYY-MM-DD", "time": "24h"}}`, or `401`: the page asks after its WebSocket closed. |
| `GET /kvm.js` | The page's script (gzip-compressed, as every file of the web interface). |
| WebSocket `/ws` | The pictures and the input. `401` without a session, `403` without `remote` or from another site's page, `503` with two viewers already or `web.enabled` off. |

**The video stream.** Where the SoC encodes the screen
(`zero_channel.stream` on; HiSilicon: VO's writeback of the device, the
video and the UI layers mixed, bound to the encoder; SigmaStar i2m, whose
display reads nothing back: the pictures below, composed on the CPU, each
handed to MI_VENC ([platforms/sigmastar.md](platforms/sigmastar.md#zero-channel));
see the table below), the screen is also a video stream like a camera's: RTSP
`/ch0` ([rtsp.md](rtsp.md)), and camera 0 of the web interface's `/live`
(fMP4, for users with `remote`), which the Console page plays instead of
the pictures below when the hello says `"stream": true` (its "Video
stream" / "Pictures" choice); the input is the same either way. Settings:
`zero_channel.stream` (off by default), `size` (`auto`: the screen's shape
at the largest the platform encodes, at most 1280x720 with 256 MB of RAM
or less; or `WxH`), `fps`, `kbps`, `codec`
(`h264`, `h265` where the encoder has it; on a platform whose encoder
makes only JPEG the stream is MJPEG whatever is set, and
`zero_stream.codec` says `mjpeg`). It is never recorded. On a DVR
it shares the encoder and the media memory with the analog inputs: it
runs only where the Mode in force leaves room (`GET
/api/v1/system/mode`). `GET /api/v1/system/zero_stream` says what runs.

| Platform | Stream | JPEG encoder for the pictures |
|---|---|---|
| hi3520dv200 | VO writeback (mixer: video + hifb UI and pointer) → VENC H.264, at most 720x576, width and height multiples of 16 (720x400 for 16:9); ran on a board | VENC JPEG channel; ran on a board |
| hi3536dv100, hi3521a, hi3521dv100 | VO writeback (source: the device) → VENC H.264 (H.265 on hi3536dv100, hi3521dv100), at most the output's size; not run on a board | VENC JPEG channel; not run on a board |
| fy01 | VO writeback, handed to VENC by a thread: H.264 or H.265, at most the output's size; run in qemu only | VENC JPEG channel; run in qemu only |
| SigmaStar (SSR621Q) | no writeback: the pictures composed on the CPU (as for the Console) → `MI_VENC` **MJPEG** by user push (i2m's encoder has no H.264 or H.265: RTSP's RTP/JPEG, not the browser's Live view), at most 1280x720 (the composed screen), multiples of 16 (1280x720 for 16:9); needs `libmi_venc.so` and `open_mi_venc`; `/ch0` played on a board (SSR621Q) | `MI_VENC` JPEG, a channel of its own (sizes the engine takes; software for others); not run on a board |
| Rockchip | not yet (VOP2 writeback → RGA → MPP not written); the Console's pictures show the video (the mosaic on screen read back), not run on a board | no (software) |
| Intel | not yet (VPP → VA-API encoder not written); the Console's pictures show the video (the mosaic on screen, `vaGetImage`), not run on a box | no (software) |
| Xiongmai | none (no encoder driven; the Console shows the cameras) | no (software) |
| Novatek (NA51103) | LCD310 write-back (`HD_VIDEOOUT_PARAM_WRITEBACK_BUF`: the video and UI planes mixed) → `hd_videoenc` H.264 or H.265 by user push, at most the screen's size and 1920x1080 (1280x720 where the HDAL memory has no room for the larger encoder pool), multiples of 8; where the library or driver refuses the write-back, no stream (`why` says so); H.265 streamed on an NT98332 board at 1280x720 and 1920x1080, the latter with open_flcd300-drv sharing LCD310's line FIFO (OpenIPC/opennovatek#27; before it the write-back wrote nothing at 1080p) | `hd_videoenc` JPEG by user push (software where refused); run only in qemu-bench |
| Novatek (NA51068) | none: its open display driver has no write-back, so no stream (`why` says so) | `hd_videoenc` JPEG by user push, the picture copied into the encoder's 16x16 macroblock tiles (`HD_VIDEO_PXLFMT_YUV420_MB`; software where refused); run only in qemu-bench |
| generic | made up for tests (`VIGIL_GENERIC_ZERO=1`: I_PCM H.264; `=2`: MJPEG only) | no |

**The pictures** are composed in software: the UI's pixels and the
video under them, drawn by vigild (the writeback is the stream's, at the
encoder's size, not the screen's). The UI is LVGL's own pixels, copied as
LVGL flushes what it drew; the video under the UI's holes is each tile's
newest picture (SigmaStar: the decoder's output, a user queue of one kept
only while a viewer is connected; HiSilicon: the picture its VO channel
shows, lent by `HI_MPI_VO_GetChnFrame`; Novatek: the tile's window in the
display's video frame; Xiongmai: the buffer its VO channel was last given;
Rockchip and Intel: the composed mosaic on screen) drawn where the display
shows it. Where the platform cannot read its video back
(`hal_caps()->video_grab` 0: generic) the pictures are the menus over black,
and the Console's hello says `"video": false` (its bar says so).
Each viewer gets only the 16x16 blocks that changed since its last
picture, gathered into a few rectangles, each a baseline JPEG (a whole
picture by the platform's JPEG encoder where it has one: past a fifth of
the screen changed then, rather than half, as the hardware's whole
picture costs the CPU less than the bands of parts would; small parts
stay in software; `VIGIL_KVM_SOFT_JPEG=1` in vigild's environment keeps
them all in software, for comparing)
(`src/app/kvm_enc.h`): a moving pointer or a menu opening sends that
corner, a quad view of moving cameras the whole picture. The browser acks
each picture after drawing it and at most two are on the way, so a slow
link or browser lowers the rate instead of queueing; the rate is also at
most `web.fps` and at most what keeps the encoding under half the time
(half a core per viewer), and the viewer threads run below the cameras'.
Nothing is captured while nobody watches. The page offers the screen's
size or half of it, and three qualities.

Messages on `/ws`: from the server, `{"type": "hello", "width": 1280,
"height": 720, "user", "fps", "stream", "video"}` first (`video`: the
pictures show the cameras under the UI; false where the platform reads
no video back), then binary pictures (`'F'`, flags
(1: whole), width, height, the number of parts, a sequence number, then
each part's x, y, w, h, length and JPEG; little-endian), `{"type":
"stats", "fps", "kbps", "ms"}` every second, `{"type": "pong", "c"}`, and
`{"type": "error", "message"}` before a close. From the browser, as JSON:
`{"t": "ack", "seq"}`, `{"t": "opts", "scale": 1|2, "quality": 10..95,
"pictures": true|false}` (false: no pictures while the page plays the
video stream; the hello's `"stream"` says there is one),
`{"t": "ping", "c"}`, and the input, in screen pixels:
`{"t": "move", "x", "y"}`, `{"t": "btn", "b": 0|1|2, "down"}` (left,
middle, right: right opens the UI's menu), `{"t": "wheel", "n"}` (notches,
positive away from the user), `{"t": "key", "code": "KeyA", "v": 1|0|2}`
(press, release, repeat; `KeyboardEvent.code`, keys by their place on a
US keyboard, as a USB keyboard at the recorder types). The input goes into
the UI as one more absolute pointer and keyboard of the evdev reader
(`src/app/input_evdev.c`), so it is handled exactly as a USB mouse's and
keyboard's, and the monitor shows the remote pointer; a viewer that goes
lets go of whatever it held.

## NETIP server

`vigild` also speaks Xiongmai's NETIP (DVRIP), as an XM recorder does, so
that XM's own clients — CMS / VMS on a PC, XMEye on a phone on the same
LAN (not its cloud P2P) — find it, show its cameras live, play back and
download the recordings, move PTZ cameras, take snapshots, get the
cameras' alarms, talk to a camera's speaker, and set which camera is on
which channel. It is on by
default: `netip_server.enabled`, on `netip_server.port` (TCP 34567, XM's),
with its own threads (`src/api/netip_srv.c`); a change to either applies
at once ([Ports](#ports)). A build without the API has none, since it logs in as the API's
users.

**Who gets in.** vigil's users and the system account, with their own
passwords. XM's clients never send the password, only XM's 8-character
hash of it (an MD5 folded into 62 letters and digits), which cannot be
checked against the `crypt(3)` hash vigil keeps; it is checked against
the same hash of the user's sealed password ([security.md](security.md)),
so a password works over NETIP as soon as it is set. The system account's
password is in `/etc/shadow`: vigil knows it when it was set through vigil
(`PUT /api/v1/users/root`, the screen's Account → Users), or since that
account last logged in with it to the API, the web page or the UI; after
a `passwd` elsewhere it is not used until then, and such a login is
refused (the log says why). XM's hash is weak (any 8-character string with the same
fold logs in, and the hash is all a client needs), so the LAN is where
this server belongs: five wrong logins from one address lock that address
out for a minute (`Ret 205`). A wrong password or user answers `Ret 203`
and ends the connection.

**Encryption** (`netip_server.encryption`; [security.md](security.md)). A
client asks with a live view claim (1413) on session `0x0001869F`, before it
logs in. `Ret 103` says there is none; `Ret 100` comes with `PublicKey`
(`"<modulus>,010001"`, hex, RSA-1024), `LoginEncryptionType` (`MD5`, `NONE`,
`RSA`: only `RSA` true when forced), `DataEncryptionType` (`AES`) and
`NotEncryptMsgID`, the messages never encrypted. 1010 gets the same key in
1011. The login (1000) then has `UserName`, `PassWord` (the hash) and
`CommunicateKey` (16 characters, the AES key) each as RSA PKCS#1 v1.5 in 256
hex digits; its answer is clear. Every other body from then on is
AES-128-CBC with an IV of zeros, padded with 1 to 16 zero bytes, in base64
with a NUL behind. Without `CommunicateKey` only the login is wrapped. A
request in the clear after an encrypted login, a clear login where encryption
is forced, or a wrapped one where it is
disabled, gets `Ret 124`.

**What they may do**, each as the user's group allows (otherwise `Ret
107`): live view of every camera, main stream (`Main`) and sub-stream
(`Extra1`), snapshots and the cameras' alarms (`live`); the recordings'
list, playback and download (`playback`); PTZ moves, presets and tours
(`ptz`); the channels' cameras (`NetWork.RemoteDeviceV3`) and their
names (`ChannelTitle`) (`cameras`); setting the clock and a reboot
(`system`); talking to a camera's speaker (`talk`). Other configuration
writes, user management and upgrades get `Ret 107`.

| Message | Answer |
|---|---|
| 1000 login | `Ret`, `SessionID`, `AliveInterval` 20, `ChannelNum` (the channels), `"DeviceType "` `DVR` (with the space, as XM devices send it), `ExtraChannel` 0 |
| 1002 logout | `Ret 100`, the connection and its media connections end |
| 1006 keepalive | `Ret 100`; a logged-in connection without one for 60 s ends |
| 1020 `SystemInfo` | `DigChannel` = the channels, `VideoInChannel` 0, `SerialNo` (16 hex digits from the first interface's MAC, unless a [plugin](plugins.md) gives another), `HardWare` `OpenIPC <platform>`, `SoftWareVersion` `V<version>.vigil`; `WorkState` (video loss, motion, recording per channel), `StorageInfo` (each recording disk or share a "physical disk" with one partition: `TotalSpace` and `RemainSpace` in KiB as hex, `DirverType` 0 read/write, 1 read-only, 3 redundant, `Status` 0 working, the span of its recordings) |
| 1042 / 1044 config | `ChannelTitle`, `General.General`, `General.Location`, `General`, `NetWork.NetCommon`, `NetWork.ChnStatus` (each channel's `ChnName` and `Status`: `Connected`, `Disconnected` or `NoConfig`), `NetWork.RemoteDeviceV3` (below), `Simplify.Encode` (each channel's two streams as vigil last read the camera, else the codec, resolution and frame rate it receives), `SystemInfo`; any other name `Ret 607`. `NetWork.RemoteDeviceV3` and the cameras' own settings (below) need the `cameras` permission (`Ret 107`), as in the API |
| 1040 config set | `NetWork.RemoteDeviceV3` (below), the cameras' own settings (below), `Simplify.Encode` (each channel whose encoding changes); any other name `Ret 107`. All need the `cameras` permission |
| 1042 / 1040 a camera's settings | what an XM NVR passes through to the camera of channel N (0-based), here vigil's camera settings ([Camera settings](#camera-settings)) whatever the camera's protocol: `NetUse.DigitalEncode.[N]` (as one channel of `Simplify.Encode`: `Compression`, `Resolution` among the camera's, `FPS`, `BitRate`, `BitRateControl`, `GOP` in seconds, `Quality` 1..6), `Camera.Param.[N]` (`DayNightColor` 0 auto / 1 colour / 2 black and white, `PictureMirror`, `PictureFlip`), `Camera.ParamEx.[N]` (`BroadTrends`: `AutoGain` WDR, `Gain` its level), `AVEnc.VideoColor.[N]` (one all-day section: `Brightness`, `Contrast`, `Saturation`, `Hue` 0..100, `Acutance`). Only what the camera offers is there, scaled to XM's ranges; reading asks the camera (seconds). A write changes only what differs, is read back, and an encoding change makes the channel connect again; what the camera cannot take is `Ret 103`, logged. `Ret 607` while the camera cannot be read |
| 1046 `ChannelTitle` set | the channels' names, in order |
| 1048 `ChannelTitle` | the channels' names (the configured name, else the camera's own) |
| 1360 `SystemFunction` | two streams, PTZ, motion, video loss and blind alarms; what the cameras send (their `ai_push`): `AlarmFunction.HumanDection` (XM's spelling) for people, `CarShapeDetection` and `OtherFunction.SupportPlateDetect` for plates, `SupportFaceDetect` for faces, so that a client hides the filters nothing fills; other abilities `Ret 607` |
| 1400 `OPPTZControl` | `Direction*`, `ZoomTile`/`ZoomWide`, `FocusNear`/`FocusFar`, `IrisSmall`/`IrisLarge`: a move from `Preset` 65535 (or 0) at `Step` 1..8 until the same command with `Preset` -1 (10 s at most without it); `GotoPreset`, `SetPreset`, `ClearPreset` by `Preset` number; `StartTour`, `StopTour` by `Tour`. `Ret 103` for a channel there is not, `102` for what the camera cannot do |
| 1450 system | `OPTimeSetting` (`YYYY-MM-DD hh:mm:ss`, local): the clock set; `OPMachine` `Reboot`: the recorder reboots. `Ret 102` where vigild does not manage the system, and for the other actions |
| 1500 / 1502 alarms | subscribe / unsubscribe this login to the cameras' alarms: each start and stop is pushed as 1504 `AlarmInfo` (`Channel`, `Event` XM's name: `VideoMotion`, `appEventHumanDetectAlarm` (a person), `FaceDetect`, `CarShapeDetect`, `VideoLoss`, `VideoBlind`, `LocalIO` (the alarm input), an animal `VideoMotion` with `ObjectType` `animal`, a licence plate read `PlateDetect` (its own event, `Start` then `Stop` at once, its text as `CarPlate`; a guess raises none), else `VideoAnalyze`; `StartTime`, `Status` `Start` or `Stop`; `ObjectType` and `CarPlate` are keys stock clients ignore); 16 waiting at most, the oldest dropped |
| 1440 `OPFileQuery` | a camera's recordings (`Channel`, `BeginTime`, `EndTime` local, `StreamType` 0 main / 1 sub, `Event` `*` or XM's file subtype letters: `R` continuous, `M` motion, `A` another event, `N` a licence plate, `U` a person, `F` a face, `I` an intrusion or a line crossed, `T` a vehicle (car shape: XMApp's and the XM timeline's, not in the SDK's enum; stock clients do not send it); `H`, `K`, `V`, `P`, `S`, `G` none here; another letter `Ret 119`; vigil's `Plate`: only the recordings with a plate whose text holds it, look-alikes, case and spaces aside, `?` and `*` as in every plate search ([Licence plates](#licence-plates))): each segment (`record.block`) as an XM file named with the first letter asked it has; with `Type` `jpg`, the cameras' event pictures instead (their whole frame, `N` a plate, `U` a person, `F` a face, `T` a vehicle; named `...[N][@<id>][1].jpg`, downloaded as a recording is, its JPEG), with `N` (or a `Plate`) its plate's text as `CarPlate` and `PlateCode`; 64 at most an answer, the client asking on from the last one's `BeginTime` (below) |
| 1444 by-time search | a day's recordings minute by minute (`LowChannel`/`HighChannel` channel bit masks, `BeginTime` its day, `Type`, `Event` as `OPFileQuery`'s, `LowStreamType`/`HighStreamType` hex, a bit a channel for the sub-stream): XM's `SDK_SearchByTimeResult` raw, not JSON, as XM's NetSdk reads 1445's body: a u32 count, then per channel a u32 `iChannel` and 720 bytes, 1440 minutes at 4 bits (0 nothing, 1 regular, 2 alarm, 3 motion), the earlier minute in the low nibble (as XMEye draws it) |
| 1362 channel abilities | as VMS asks an NVR: `ChannelSystemFunction@<key>` (`SupportPeaInHumanPed`, `CarShapeDetection`, `HumanDection`, `FaceDetection`, `MotionDetect`, `SupportIPCTalk`; others 0) and `bypass@SystemFunction` (each camera's as a SystemFunction object), a `.[N]` suffix taken: the Name echoed, its value an array a channel each (1 has it); from what vigil knows of its cameras (their detection, their talk), without waiting on them; other names 607 |
| 2038 `OPBreviaryPic` | a range's thumbnails (`Channel`, `NumJpg`, `Type` F faces / N plates / U people / `*`, `StartTime`, `EndTime`): the first 2039 `JpgNum`, then a 2039 a picture, the JPEG in a 0x1FE media frame whose header has its time (as VMS reads them), from the cameras' event pictures; for `*` a slice with none gets the recording's own picture at its first recorded moment (XM's apps' playback strip; 192×108, on the platforms that decode a picture on the side) |
| 2060 / 2062 `OPIntelAnalysePushImg` | the cameras' detections with their pictures pushed as XM's cameras push them: 2060 (`Channel`, `IntelType` `CarPlate` / `HumanDetection` / `Face`, `Opr` `Start` / `Stop` / `Request`, `ImgTypeMsk` 1 whole, 2 target, 3 both; 4 more a plate's own picture, where the camera sent one) answered 2061 (`FDR`, `RSP` 605, others 607; live permission); 2062 `Claim` on a second connection naming the session, from the address that logged in, takes them (2063, `Name` "" as a stock IPC answers); each picture a record, 2064 for a plate, 3016 for a person or a face as XM's recorders read them (u32 picture length, 0, JSON length with its NUL, 0, 16 reserved bytes, the JPEG, the JSON: a plate's in both of XM's schemas, a person's or a face's as `Pedestrian` / `Face`, `ImgType` 1, 2 or 3; `Time` the recorder's clock when it came, as the recordings are indexed, the camera's own in `CameraTime`), 32 KiB a message, the rest in the next; 12 waiting at most a connection |
| `Detect.MotionDetect.[N]`, `Detect.HumanDetection.[N]`, `Detect.FaceDetection.[N]`, `Detect.CarShapeDetection.[N]` (1042 / 1040) | channel N's camera's detection as an XM NVR passes it through, whatever the camera's protocol: its switch, sensitivity, motion grid and human rules (tripwires, fields) read from the camera and, set, written to it and read back (`/api/v1/channels/N/detect`'s); the cameras permission; 607 for a kind the camera has not |
| 1446 `OPSCalendar` | the days of a month with a camera's recordings (`Channel`, `Year`, `Month`, `Event` as `OPFileQuery`'s, `FileType` `jpg` none): `Mask`, bit 0 day 1, as a stock XVR's (2047: days 1 to 11) |
| 1424 / 1420 `OPPlayBack` | playback and download, below; smart playback (`Action` `SetIntelligentType`, `IntelligentPlayBackEvent` XM's names joined with `|`: `MOTION`, `TRIPWIRE`, `PERIMETER`, `LOSS`, `BLIND`, `LOCALALARM`, `NETALARM`, `IPC` any camera event, `ALLALARM`, and vigil's `HUMAN`, `FACE`, `VEHICLE`, `PLATE`, `ANIMAL`; `IntelligentPlayBackSpeed` the rest's speed, 0 the fastest): the events at the speed set, the rest fast (`SupportIntelligentPlayBack`) |
| 1442 `OPLogQuery` | vigil's operations and alarm logs (`system`), newest first, 128 an answer from `LogPosition`; `Type` `LogAll`, `Alarm`, `Account` (logins, users, passwords) or `Config`; each `Time`, `User` (`System` for none), `Type` in XM's names (`LogIn`, `LogOut`, `SaveConfig`, `Reboot`, `ShutDown`, `SetTime`, `AddUser`, `ModifyPassword`, `StorageFormat`, `AlarmStart` / `AlarmEnd`, ...; vigil's own name where XM has none), `Data`, `Position` |
| 1434 / 1430 / 1432 `OPTalk` | talk, below; `TalkAudioFormat` (1360) offers G.711 A-law and µ-law at 8 kHz |
| 1560 `OPSNAP` | the channel's snapshot (as `GET /api/v1/channels/N/snapshot.jpg`): 1561 with the JPEG as its body |
| 1562 `OPForceIframe` | the stream's next picture a keyframe (the channel in header byte 12, the stream in byte 13, as XM's devices read them; live permission): its camera asked for one in its own protocol ([architecture.md](architecture.md), keyframe requests), 1563 `Ret` 100; the keyframe follows on the media as the camera sends it |
| 1452 `OPTimeQuery` | the local time, `YYYY-MM-DD hh:mm:ss` |
| 1413 / 1410 `OPMonitor` | live view, below |
| 1470 `AuthorityList` | the rights XM's clients tick, each standing for one of vigil's permissions: `Monitor_NN` / `Replay_NN` per channel (`live`, `playback`), `PTZControl`, `PtzConfig` (`ptz`), `IPCCamera`, `ChannelTitle`, `EncodeConfig`, `VideoConfig` (`cameras`), `RecordConfig`, `StorageManager` (`storage`), `NetConfig`, `CommConfig` (`network`), `GeneralConfig`, `SysInfo`, `QueryLog`, `DelLog`, `ShutDown`, `AutoMaintain`, `DefaultConfig`, `ImExport`, `SysUpgrade`, `AlarmConfig` (`system`), `Account` (`users`), `Backup` (`backup`), `Talk_01` (`talk`) |
| 1472 `Users` / 1474 `Groups` | vigil's users (`Name`, `Group`, the group's rights, `Password` always empty, `Reserved` for the system account) and groups (`Name`, rights); `users` permission, else `Ret 107` |
| 1476 / 1478 / 1480 group | `AddGroup`, `ModifyGroup` (its rights; a group keeps its name), `DelGroup` (`Name`; `Ret 103` while it has users); a right not listed above is ignored, any one of a permission's rights gives the permission; `users` permission |
| 1484 / 1486 user | `ModifyUser` (the group only: `Ret 102` when the name or a password would change), `DelUser` (`Name`; the system account `Ret 107`); `users` permission |
| 1482 / 1488 | `AddUser` and `ModifyPassword`: `Ret 102`, logged. XM's clients send only the 8-character hash of a password (above), and vigil keeps passwords of its own (`crypt()`) that a hash cannot make: users are added and passwords set on vigil's screen, its web page or the API |
| 1460, 1520, 1532, 1540, 1590 | `Ret 107`: read-only |
| anything else | `Ret 100` and nothing else, so a client does not wait; logged once |

Replies carry the request's msgid + 1 and its sequence number. Each kind
of request it does not serve is logged once (`netip server: ...`).

**Live view.** A client claims a stream (1413, `OPMonitor` `Claim`,
`Channel` from 0, `StreamType` `Main` or `Extra1`) and starts it (1410,
`Start`), as XM devices take it, in either of two ways:

- *XM's clients* (CMS, XMEye): the claim on a **new** connection that never
  logs in, with the session's id in its header, and the start on the
  logged-in one, which answers it (1411); the media go to the claiming
  connection. A start may come before its claim. A `Stop` closes the
  media connection; so does the session's logout or loss. Session ids are
  random (31 bits), and a claim is taken only from the address that
  logged in; any other gets `Ret 105` and the connection ends. The one
  exception is `0x0001869F` (99999), which XMEye claims with first of all:
  it asks whether the device encrypts. vigil does not: `Ret 103`, the
  number given back, and the connection stays for the login that follows
  on it.
- *python-dvr, vigil's own NETIP source*: claim and start on the logged-in
  connection, the media on it right after the start, which gets no answer
  (a reply among the media would be read as a frame).

The media are 1412 messages of at most 8 KiB, the channel in the
header's byte 12, sequence numbers from 1. Each picture is an XM frame:
`00 00 01 FC` and a 16-byte header for a keyframe (codec 2 H.264 / 3
H.265 in the low nibble of its byte, bits 8-9 of width/8 and height/8 in
its high bits, the frame rate, width/8, height/8, XM's packed local time,
the length), `00 00 01 FD` and the length for the others; the payload is
the camera's access unit as vigil records it (Annex-B, a keyframe with
its parameter sets), never re-encoded. A stream starts at a keyframe.
There is no limit on the streams: every camera's main and sub-stream, to
several clients at once (256 connections in all). What waits for a client
is queued, at most 4 MiB of a main stream and 1 MiB of a sub-stream, the
pictures shared by every viewer of the stream and counted once
([architecture.md](architecture.md#memory-budgets): 1/16 of the board's RAM,
4 to 24 MiB, for all of them; while over half of that is taken, each stream
its part of it): a client that falls behind loses pictures up to the next keyframe that fits,
and never slows the cameras, the recording or the other clients.

**Recordings.** `OPFileQuery` lists each segment of a camera's
recording as XM devices list their files: `BeginTime`, `EndTime` (local),
`FileLength` (KiB, hex), `DiskNo` 0, `SerialNo` 0 and a `FileName` in
XM's shape, `/idea0/<day>/<channel 1-based>/<from>-<to>[<kind>][@<start,
Unix seconds in hex>][<stream>].h264`, the kind `R` (recorded all the
time), `M` (motion) or `A` (another event). A client plays one by
claiming it (1424, `OPPlayBack` `Claim`, `Parameter.Channel`) and
starting it (1420, `Start`, or `DownloadStart` for a download, with
`Parameter.Channel`, `StreamType`, `FileName` and `StartTime` /
`EndTime`). Played by time (`PlayMode` `ByTime`), the camera is
`Parameter.Channel`'s and the `FileName` is not read: XMEye sends the
same made-up one for every camera. What is played is the start's: XM's SDK claims with its
template's dates (2018-09-12), as stock recorders it only reserves the
connection, and its range is used only when the start names none. The
same two ways as live view: XM's
clients claim on a new connection with the session's id (the start is
answered, 1421), python-dvr claims and starts on the logged-in one (the
start gets no answer, the data follow at once). The data are the
recording's access units as XM frames (the same framing as live view,
the recorded sound too where XM's frames can carry it): 1422 messages for
a playback, paced by the recording's own times (`Pause`, `Continue`,
`Fast` / `Slow` with `Parameter.Value` 2..8 as the speed, a gap in the
recording not waited through), 1426 for a download, as fast as the client
takes them; the end is an empty 1423. `Stop` / `DownloadStop` end it.
A claiming connection stays claimed after the end or a stop: XM's SDK
seeks with `Stop`, `Stop` and a `Start` of the new range on the
logged-in connection and no new claim, and the start plays on the
session's newest claiming connection (a `Start` while one plays starts
it over from the new range). Nothing is re-encoded or remuxed; the disk is read on the connection's
own thread.

**The channels' cameras.** `NetWork.RemoteDeviceV3` is each channel as an
XM NVR's digital channel: `Enable`, and a `Decoder` with the camera
(`IPAddress`, `Port`, `Channel` of an NVR/DVR from 0, `UserName`,
`Protocol` `TCP` for NETIP, `ONVIF` or `RTSP`, `ConfName` the channel's
name) or `null` for none; a local input of a DVR has no Decoder. The
password is never sent: `PassWord` is empty, and written back empty (or
`***`) it keeps the camera's own. Written (1040), the list is the channels
in the client's order: an entry is the camera with that address and
device channel (the same address on another port too), and a camera in
another place moves there with its settings and recordings, what names
its channel (schedules, disk groups, quotas, FTP uploads, alarm rules)
following it, as the Channels page's Order does; `Enable` false switches
it off without deleting it; a `Decoder` of `null` empties the channel, as
does leaving it out of a shorter list. A camera is its address, device
channel and `Protocol`: another protocol at the same address is a new
camera. A new NETIP camera, or an RTSP one (`MainRtspUrl`: its host and
port; `SubRtspUrl` a path on the same camera, else `Ret 103`), is written
as given; a new ONVIF one is asked for its streams first, one at a time
(the search's manual add), its channel keeping what it had until then.
A local input stays where the mode puts it (`Ret 103` to moving it).

**Talk.** A client claims talk (1434, `OPTalk` `Claim`, `Channel` the
camera's channel from 0, the first when it names none: XM's own protocol
has a device's speaker, not a channel's) and starts it (1430, `Start`),
on the logged-in connection or, as live view, on a second one naming the
session; its voice comes as 1432 messages of XM audio frames (`00 00 01
FA`, codec 14 G.711 A-law or 10 µ-law, 8 kHz), decoded and sent to that
camera's speaker the way the web page's talk is (vigil's talk: one talker
a channel, `Ret 503` to another's claim while one talks; `talk.h`). `Stop`
(1430) or the connection's end hangs up.

**The LAN search.** On UDP 34569 it answers XM's search (msgid 1530) as XM
devices do, with `NetWork.NetCommon`: the address, mask, gateway and MAC
of the interface the search came in on, `TCPPort`, `HostName`, `SN`,
`ChannelNum` and `Version` (`SN` is `SystemInfo`'s `SerialNo`), sent to the broadcast address, port 34569,
where XM's tools listen (and back to the asker when it asked from another
port, as vigil's own search does when it asks one address). At most 20
answers a second. vigil's own camera search hears its own answer and
leaves it out (the same serial and port); another vigil lists it as a
NETIP device.

Not verified with XM's own CMS / VMS or XMEye: they are tested only
through what python-dvr and vigil's own NETIP source do (`ctest -R
netip_server_e2e`).

## Camera events

Each camera's events come from one place, `cameras[].events`:

| `events` | netip camera | dahua camera | other camera (rtsp) |
|---|---|---|---|
| `auto` (default) | its NETIP alarms | its own events (eventManager) | its ONVIF events, if it has them |
| `netip` | its NETIP alarms | none | none |
| `onvif` | its ONVIF events | its ONVIF events | its ONVIF events |
| `majestic` | as `auto`, and the licence plates of OpenIPC majestic's own feed | as `auto`, and majestic's plates | as `auto`, and majestic's plates |
| `off` | none | none | none |

A change applies at once, without reconnecting the camera's streams. An
event is held while the camera says it goes on and ends at its stop; one
the camera reports only as a moment (a line crossed) is held 5 s. When the
connection or the subscription is lost, what it said goes on ends.

**NETIP alarms.** The main stream's connection, once logged in and
streaming, sends AlarmSet (msgid 1500) and is then pushed AlarmInfo
(msgid 1504), `{"AlarmInfo": {"Channel": 0, "Event": "VideoMotion",
"StartTime": "...", "Status": "Start"}}` and later `"Stop"`; asked again on
every connection. An NVR's or DVR's other channels' alarms are left out
(`Channel` against the camera's `channel`).

**Dahua events.** The main stream's control connection (TCP 37777), once
logged in and streaming, makes an `eventManager` instance and attaches to
every code (`eventManager.factory.instance`, then `eventManager.attach`
`{"codes": ["All"]}`; a device without the factory takes the attach
alone), and is then called `client.notifyEventStream` with
`{"eventList": [{"Code": "VideoMotion", "Action": "Start", "Index": 0,
"Data": {...}}]}`; `Action` `Start`, `Stop` or `Pulse` (a moment). The
codes vigil takes, as Dahua's HTTP API and its IVS rules name them:

| Code | event |
|---|---|
| `VideoMotion` | `motion` |
| `SmartMotionHuman`, `HumanTrait` | `human` |
| `SmartMotionVehicle`, `VehicleDetection`, `TrafficJunction` | `vehicle` |
| `CrossLineDetection` | `line_crossing` |
| `CrossRegionDetection` | `intrusion` |
| `FaceDetection`, `FaceRecognition` | `face` |
| `VideoLoss` | `video_loss` |
| `VideoBlind`, `VideoAbnormalDetection`, `VideoUnFocus`, `SceneChange` | `tamper` |
| `AlarmLocal` | `alarm_input` |
| `LeftDetection`, `TakenAwayDetection`, `WanderDetection`, `RioterDetection`, `ParkingDetection`, `MoveDetection`, `AudioMutation`, `AudioAnomaly` | `other` |

The device's other news (`NewFile`, `TimeChange`, ...) is left out, each
code named once in the log. A recorder's other channels' events are left
out by `Index` against the camera's `channel` (a camera's alarm inputs are its
own whatever their number). The detail is the code; the origin `dahua`.

| NETIP `Event` | Event |
|---|---|
| `VideoMotion` | `motion` |
| `HumanDetect`, `appEventHumanDetectAlarm` (OpenIPC majestic) | `human` |
| `FaceDetect` | `face` |
| `CarShapeDetect`, `PlateDetect` (a licence plate read) | `vehicle` |
| `VideoLoss` | `video_loss` |
| `VideoBlind` | `tamper` |
| `LocalAlarm` | `alarm_input` |
| any name with `Animal` or `PetDetect` (no XM name seen yet) | `animal` |
| `VideoAnalyze`, `NetAlarm`, `Storage…`, `NetAbort`, `NetIPConflict`, unknown | `other` (an unknown name is logged once) |

A camera that refuses AlarmSet is logged once and streams on. Some XM
firmwares accept it and push nothing: they send alarms only to the alarm
server of their own settings.

**NETIP AI push.** The same connection asks for the camera's AI
detections with their pictures (`cameras[].ai_push`, whatever `events`
says): `OPIntelAnalysePushImg` Start (msgid 2060) per kind, `CarPlate`,
`HumanDetection`, `Face` (else `FDR`), both pictures (`ImgTypeMsk` 3;
of a plate its own as well, 7, below), one at a time, each answered 2061. Each detection is then pushed as one
record per picture (the frame, the target): a person's or a face's is an
event of its kind (a moment), a plate a plate ([Licence plates](#licence-plates)),
their pictures kept ([Event images](#event-images)). The push's msgid is
not known yet: vigild recognises a record by what it holds and logs the
msgid once (`CAM1 <host>: AI push (OPIntelAnalysePushImg) records arrive
as msgid N`). A kind the camera refuses (or does not answer within 5 s)
is logged once and asked again an hour later; one of a kind vigil does
not know is logged once and dropped. Turning a kind off sends Stop.

**A plate's own picture.** From OpenIPC majestic the target of a
`CarPlate` is the car's close-up, and the box, from the moment the plate
was read, is not where the plate is in the frame when the car moves. So
the plates are asked for with `ImgTypeMsk` 7: 1 the whole frame, 2 the
target, 4 the plate cut out of the picture it was read in, which comes as
`ImgType` 3 (OpenIPC/majestic#537). It is kept beside the other two, not
in place of one. A camera that refuses 7 is asked again with 3 at once; one
that takes it and sends two pictures has its first plate held 2 s for the
third, and its next ones not. A stock XM camera (below) is asked with 3.

That is majestic's way. XM's own firmwares (measured on NT98566 IPCs,
V5.00.R02) never answer a 2060 on a connection that streams, though they
answer at once on one that does not, and push the pictures only to a
connection that claims the session's pushes. So when the first 2060 gets
no answer within 5 s among the video, vigild logs it once (`CAM1 <host>:
no answer to OPIntelAnalysePushImg … among the video: asked on a
connection of its own, the pictures on a claimed one (2062)`) and does
as XM's clients do: it logs in on a second connection, where the
subscriptions go, and on a third, without a login, claims that session's
pushes:

```
-> 2062 (header's session: the second connection's)
        {"Name": "OPIntelAnalysePushImg", "SessionID": "0x0000008C",
         "OPIntelAnalysePushImg": {"Channel": 0, "Opr": "Claim"}}
<- 2063 {"Name": "", "Ret": 100, "SessionID": "0x0000008c"}
<- 2066 (empty), every 30 s
<- 3016 the records
```

Their records keep whatever was in the camera's buffer from 0x0C to 0x20
(the reserved words are not 0 there), carry no padding between the JPEG
and the JSON, and count the JSON's `\n\0`; a record is then told by its
JPEG starting at 0x20. Asked for both pictures, they sent the target
alone (a face's 48x48 crop, its box as `OriginalCoordinates` in
0..8191); a picture alone smaller than QVGA is taken as the target. The
two connections live beside the video (opened on a thread of their own,
so that a slow login does not hold it up), the logged-in one kept alive at half the login's
`AliveInterval`: at the interval itself the cameras closed it within
minutes. Even so, both cameras closed it now and then, at the same
moment, minutes apart (the cause is not known): vigild opens them again 5 s
later when they had lasted a minute (else a minute later) and asks for
the kinds again there; the video does not notice. A connection that stays
open but goes silent is given up the same way: no answer to the
KeepAlives, or nothing on the claimed one, for three times as long as
usual (about 45 and 90 s with these cameras). That counts only where the
camera gave these signs of life before. A camera
where they never opened (no AI push at all) is tried again an hour
later. The camera's alarms (1500) stay on the media
connection, where XM's firmwares do send them.

Such a camera says Ret 100 to any `IntelType`, made-up ones too, so its
answer says nothing: vigild counts a kind as the camera's (the NETIP
server's `SystemFunction`) once a picture of it has come (`the camera
sends faces' pictures`).

The wire, from OpenIPC/majestic#375 (`src/core/ai_push.h`):

```
-> 2060 {"Name": "OPIntelAnalysePushImg", "SessionID": "0x...",
         "OPIntelAnalysePushImg": {"Channel": 0, "IntelType": "CarPlate",
                                   "Opr": "Start", "ImgTypeMsk": 3}}
<- 2061 {"Name": "OPIntelAnalysePushImg", "SessionID": "0x...", "Ret": 100}
<- ?    u32 JPEG length, u32 0, u32 JSON length + 1, u32 0, 16 bytes reserved,
        the JPEG, 16 bytes of padding, the JSON and its NUL:
        {"Name": "OPIntelAnalysePushImg", "OPIntelAnalysePushImg": {
          "FaceDetectType": "VehicleDetection", "VehicleID": "track-0001",
          "Time": "2026-11-29 12:00:00", "CarPlate": "ABC123", "CarPlateColor": 0,
          "CarPlateAccuracy": 95.0, "CarPlateX": 100, "CarPlateY": 200,
          "CarPlateWidth": 120, "CarPlateHeight": 40,
          "PlateCode": "ABC123", "PlateType": 1,
          "PlateRect": {"TopY": 200, "LeftX": 100, "Width": 120, "Height": 40}}}
```

Either of XM's plate schemas is taken (the old `CarPlate…`, the new
`PlateCode`/`PlateRect`), or both. `CarPlateColor` 0 blue, 1 yellow, 2
white, 3 black, 4 other. A record is at most 2 MiB of picture and 64 KiB
of JSON; one longer than its message goes on in the next messages of the
same msgid (dropped when its rest does not come within 5 s); a media
message is looked at only between frames. Which picture a record
carries is not in the spec: a field that says so (`ImgType`, `PicType`,
… 1 or `full`, 2 or `target`; `ImgType` 3 a plate's own, asked for) is taken, else the two pictures of one
detection (the same `VehicleID`/`ObjectID`, else the same time and plate,
either order, the first held 2 s for the other) are told apart by size,
and a picture alone is the frame when it is much larger than the
target's box (with no box in pixels, the target when smaller than QVGA; two
such of one detection are both crops of it, and the clearer, by
`Clearness`, is kept). The same plate pushed again within 30 s (a car tracked
frame after frame), the same object within 30 s, or a detection without
an id within 5 s keeps no new pictures.

**ONVIF events.** A thread per camera finds the device's Events service
(`GetCapabilities`, else `GetServices`) at `cameras[].onvif_port` and
`onvif_path` on the camera's host, else at the address discovery heard
from it, else `http://host/onvif/device_service` on port 80, then 8899
(XM's), logged in with the camera's user and password (WS-UsernameToken
in the camera's clock; HTTP Digest when it asks). It holds a pull-point subscription (`CreatePullPointSubscription`,
`PullMessages` with a 5 s timeout, `Renew` before its 120 s run out,
`Unsubscribe` at the end) and starts a new one after two failed calls or a
refused `Renew`. With `auto`, a camera without events is logged once and
tried again every 10 minutes; with `onvif`, sooner, each new failure
logged. A camera added over ONVIF gets its device service as `onvif_port`
and `onvif_path`.

| ONVIF topic (any prefixes; vendors' variants by what the name contains) | Event |
|---|---|
| `VideoSource/MotionAlarm`, `RuleEngine/CellMotionDetector/Motion`, `…/MotionRegionDetector/Motion`, Axis VMD | `motion` |
| `RuleEngine/MyRuleDetector/PeopleDetect`, `…/HumanDetect`, any `People`/`Human`/`Person` | `human` |
| `…/FaceDetect` | `face` |
| `…/VehicleDetect`, `Car` | `vehicle` |
| `RuleEngine/LineDetector/Crossed`, `LineCrossing`, `Tripwire` | `line_crossing` |
| `RuleEngine/FieldDetector/ObjectsInside`, `Intrusion` | `intrusion` |
| `VideoSource/SignalLoss` | `video_loss` |
| `VideoSource/GlobalSceneChange/…`, `RuleEngine/TamperDetector/Tamper`, `VideoSource/ImageToo…` | `tamper` |
| `Device/Trigger/DigitalInput`, Axis `IO/Port` | `alarm_input` |
| `…/DogCatDetect`, `Animal`, an object detector's `Animal`, `Dog`, `Cat` or `Pet` item | `animal` |
| `Visitor`, `Device/HardwareFailure/…`, an object detector of another class | `other` |
| `Monitoring/…`, `Device/Trigger/Relay`, configuration changes | not an event (logged once with `VIGIL_DEBUG` set) |

The first boolean Data item (`IsMotion`, `State`, `IsInside`, `IsTamper`,
`LogicalState`, …) says start or stop; without one (a line's `ObjectId`)
it is a moment. Each rule (its Source items) is followed on its own: two
field rules hold `intrusion` until both are over. All of a device's
notifications go to its channel; an ONVIF NVR's channels are not told
apart.

## Licence plates

A camera that reads the plates of the vehicles it detects reports each
plate it read; vigild takes them from three places, and on a board whose
engine has the plate models reads them itself as well (origin `recorder`:
the `rec_plate` rule's switch per camera, [detection.md](detection.md#licence-plates)):

- **ONVIF analytics metadata** (`cameras[].metadata`, below): the
  metadata track of the camera's RTSP stream (SDP `m=application`,
  `a=rtpmap:<pt> vnd.onvif.metadata/90000`, or `x-onvif-metadata`), set up
  on the main stream's own session (interleaved channels 4-5) beside the
  video and the sound: no second connection to the camera. Each
  `tt:MetadataStream` document (RTP packets up to the marker bit) is
  looked into only when it holds `PlateNumber`; a plate is
  `tt:Frame/tt:Object/tt:Appearance/tt:LicensePlateInfo/tt:PlateNumber`
  (its `Likelihood` the confidence), with `tt:PlateType`, `tt:CountryCode`
  and the vehicle's `ObjectId` when given ([onvif.md](onvif.md#analytics-metadata-from-cameras)).
  A document that lost a packet is dropped; one over 128 KiB too.
- **majestic's own plates** (`cameras[].events: majestic`): OpenIPC
  majestic keeps its last reads, numbered, at
  `http://<camera>/api/v1/plates` (OpenIPC wiki `ru/majestic-lpr.md`): the
  plate in `text`, the whole plate's confidence in `conf` (%), each
  character's in `chars`, the read's number in `seq`, `newest` the newest
  read's number. vigild asks every second for the reads after the last it
  took (`?after=<seq>`: nothing new is a few bytes, and no plate is missed
  between two asks), with the camera's user and password; once
  the camera has taken a Basic login it is sent with the first request,
  one request an ask. The first answer is where it starts; a `newest`
  below the last read taken is a camera that started again, asked from
  its first read. A camera without the list (`404`: an older majestic) or
  a login that may not read it (`403`: it is the camera's owner's) is
  asked instead for the latest event of each detector at
  `/api/v1/analytics` (`{"sources":[...]}`, OpenIPC wiki
  `en/analytics-metadata.md`; a plate's is `"src": "plate"`, its `read`,
  `text`, `chars`, the whole plate's confidence the score of its box
  `r[0][5]`), each read taken once by its text and `read`; two plates read
  within a second there can lose one. The list is asked for again every
  ten minutes. A camera that does not answer for a while loses nothing:
  the next answer has the reads made meanwhile. Off unless asked for; the WebSocket
  `/ws/analytics` is not used.
- **a NETIP camera's AI push** (`cameras[].ai_push`, a netip
  camera; XM's `OPIntelAnalysePushImg`, which majestic implements): the
  plate with the car's picture and the plate's, kept in the images share
  ([Event images](#event-images), [recording.md](recording.md#event-images)).
  Its origin is `netip`.

| `cameras[].metadata` | |
|---|---|
| `auto` (default) | The metadata track is set up when the camera's SDP offers one and its `events` are `auto` or `onvif`. |
| `on` | Set up whenever offered. |
| `off` | Never. |

Only rtsp cameras have the track. A change that turns it on or off
(of `metadata`, or of `events` with `metadata: auto`) reconnects the
camera's main stream; the log says once whether the track was set up
(`rtsp <host>: metadata: …`).

**One event per plate.** A camera repeats a plate for every frame its
vehicle is tracked in, or for every read that agrees. The same plate from
the same camera is one event as long as it is seen again within 30 s of
the last time; plates are the same when they differ only in case, spaces,
dashes and dots, and Latin and Cyrillic look-alikes (below). The text is
kept as the camera sent it: UTF-8, valid characters only, white space
squeezed, at most 23 bytes (`А123ВС 77`, Cyrillic, stays Cyrillic).

Each plate event:

- goes into the recording store's event log as an event of type `plate`
  (a moment, no length), its text in the plates' log beside it
  ([recording.md](recording.md#the-index)); the playback timeline shows
  it as a vehicle;
- takes a picture of the camera (in its Snapshot week's AI half hours; one, named
  `…_plate.jpg`; no mail);
- is a WebSocket `event` (`"event": "plate"`, `"plate": "А123ВС 77"`, the
  text `plate А123ВС 77`), a line in the screen's notifications (the bell:
  `CAM2`, `A123BC 77`)
  and in the web page's live view;
- raises the alarm `plate` (Listed plate) when it is one of
  `alarm_actions.plates` ([Alarms](#alarms)) -- unless it is
  unconfirmed.

**Unconfirmed plates.** A majestic camera that never reads a vehicle's
plate surely enough reports its best guess, marked unconfirmed
(`"unconfirmed": true` on its plates, `"Unconfirmed": true` in its NETIP
AI push; the confidence is the guess's). vigild keeps it like any plate,
marked: the WebSocket event has `"unconfirmed": true` and the text
`plate А123ВС 77 (unconfirmed)`, the log says so, and the store keeps the
mark (`"unconfirmed": true` in `/api/v1/ai/plates`, the events and the
event images). It raises no alarm: a guess can match a listed plate the
vehicle does not have. The same plate confirmed afterwards is an event of
its own, within the 30 s too, and raises the alarm a listed plate does. ONVIF has no
such mark; its `Likelihood` is the guess's.

**Matching.** A search (`plate=`) matches part of a plate; a list entry
(`alarm_actions.plates`) the whole plate. Both ignore case, spaces, `-`,
`.`, `_`, and take the twelve Cyrillic letters a Russian plate may have,
which have Latin look-alikes by design (А В Е К М Н О Р С Т У Х), for
their Latin twins (A B E K M H O P C T Y X), lower case too: `a123bc`
finds `А123ВС 77`, `К777ОО` finds `K777OO 99`. `?` stands for any one
character, `*` for any number of them, none too. A search with a `*` is the
whole plate's pattern, not a part of it: `A*77` starts with A and ends with
77, `*77` ends with 77, `A12*` starts with A12. The same goes for the text
a NETIP client sends as `Plate` in `OPFileQuery` (vigil's own key; stock
clients do not send it). Other Cyrillic letters are compared as themselves.

### `GET /api/v1/ai/plates`

The plates read in a time (permission `playback`), from the store's
plates' log:

| Query | |
|---|---|
| `from`, `to` | Unix times (required). |
| `camera` | a channel; none: every camera. |
| `plate` | Part of the plate, or a pattern with `*` (above); none: every plate. |
| `limit`, `order` | 1..5000 (default 500); `desc` (default) or `asc`. |

`{"total": 2, "plates": [{"time": 1795947214, "camera": 1, "plate": "А123ВС 77", "country": "RU",
"kind": "Normal", "confidence": 93, "recorded": true, "snapshot": "ch01_20261129-101334-598_plate.jpg"}]}`:
`country`, `kind` (ONVIF's `PlateType`) and `confidence` (0..100) when the
camera gave them; `recorded`, the camera's stream was being recorded
then; `snapshot`, its picture (`GET /api/v1/snapshots/<file>`); `image`
and `pictures`, the car and the plate the camera sent with it
([Event images](#event-images)).

```sh
# today's plates with "a123" in them, whichever alphabet the camera wrote
curl -u root:pw "http://nvr:8080/api/v1/ai/plates?from=$(date -d 00:00 +%s)&to=$(date +%s)&plate=a123"
```

### `POST /api/v1/channels/<n>/plates`

`{"plate": "А123ВС 77", "country": "RU", "kind": "Normal", "confidence": 90, "object": "12"}`
(all but `plate` optional) reports a plate read by channel n's camera
from outside (another reader, a script), as the camera's own would be:
one event per plate, the store, the picture, the alarm. The answer:
`{"plate": "А123ВС 77", "new": true}`, `new` false when it was the same
event as one before. `400` without a plate, `404` past the channels.
Needs `cameras`.

## Alarms

An **alarm** is a camera's event (the types above) or one of the
recorder's own: `camera_offline` (its stream cannot be had for 10 s),
`disk_full` (recording stopped for want of room, `record.on_full: stop`),
`disk_error` (the recording directory read-only, not a disk, failing, or
a disk whose SMART says failing; vigild reads it every six hours),
`no_disk` (recording waits for its disk), `rec_failed` (a write failed),
`net_down` (eth0's cable out: no carrier), `ip_conflict` (another device
answers ARP for the recorder's address; busybox `arping -D` once a
minute), `login_lockout` (an address locked out after five wrong
passwords, on the API, the web page, ONVIF or NETIP), `raid_degraded`
(a RAID array degraded, rebuilding, failed or not running: its detail
`md0 degraded`; [management.md](management.md#raid)), `nas_lost`
(Network storage lost: a share that recordings or pictures go to is not
mounted after the retry, dropped, or its server does not answer; one
alarm per share, its detail `office: the server did not answer`),
`disk_warning` (Disk health warning: a disk's SMART verdict is Warning,
the early signs Disk Maintenance shows; one alarm per disk, its detail
`sda: 8 reallocated sectors`; failing is `disk_error`'s;
[management.md](management.md#the-systems-alarms)), `rec_slow`
(Recording can't keep up: a recording target's queue full, the store
dropping pictures to the next keyframe; on while it dropped some within
the last 60 s, its detail `sda1: pictures dropped`; [recording.md](recording.md#the-chunk-pool)), `plate` (Listed
plate: a camera read a plate of `alarm_actions.plates`, a moment, the
plate its detail; [Licence plates](#licence-plates)), `plate_read` (Plate:
any plate a camera read, listed or not, a moment; the recorder's own reads
are `rec_plate`'s). `video_loss` is a
camera's report or its stream connected with no picture for 3 s.

`alarm_rules` say what each does. For an alarm on CAMn the first rule of
its source with `camera: n` applies, else the first with `camera: 0`; the
recorder's own alarms take the `camera: 0` one. An alarm without a rule,
with its rule off, or in a half hour its rule's week does not arm (`-`)
is listed and shown on its tile, nothing more. Otherwise its actions run
as it starts, unless the same alarm (source and camera) ran them less than
`cooldown` s before (a flapping camera; for `nas_lost` and `disk_warning`,
the same share or disk); the alarm is listed either way:

| Action | |
|---|---|
| `popup` | The camera full screen on the live view for `alarm_actions.popup_secs`, then the view before (unless the user changed it meanwhile); not over a menu, a popup or PTZ. |
| `toast` | A line in the screen's notifications (the bell's list, Alarm → Live alarms). |
| `buzzer` | The buzzer while the alarm lasts (latched: until acknowledged), at most `alarm_actions.buzzer_secs`. |
| `record` | The camera (and `record_cameras`) records while the alarm lasts and `alarm_actions.record_post` s after, whatever its Record week says (not with its Record Mode `stop`); hours that record anyway are not changed. It goes into the recording pool ([recording.md](recording.md)) like any recording, from `record.pre_s` before the alarm (the pre-record buffer); a camera's own detection keeps recording `record.post_s` after it, and the later end counts. |
| `snapshot` | A picture of the camera as the alarm starts ([Snapshots](#snapshots): `snapshot.*`), named after the alarm; the burst's mail attaches those taken by then (at most 4). |
| `mail` | Through `smtp`, to `alarm_actions.mail_to` (else `smtp.to`): alarms that start within 5 s of each other go in one mail, with the rules' snapshots taken by then attached, and the next waits `alarm_actions.mail_interval` s. |
| `telegram` | A message through the `telegram` bot to each of its chats, each start its own (the rule's `cooldown` keeps a flapping camera from flooding them): the alarm's line (`CAM2 Gate: Motion`), as the caption of a picture of the camera taken as it starts when `telegram.photo` is on, else as text; then, with `telegram.clip`, that many seconds of the camera's recording from the start (and `record.pre_s` before it) once recorded, as a video (or a file Telegram will not play inline). The last message's outcome is in `GET /api/v1/network/services` (`telegram`). |
| `hook` | The start to the webhook the rule names (`all`: every one enabled), and the stop to those with `on_stop` ([Webhooks](#webhooks)). |
| `center` | The start and the stop POSTed to the alarm center (`alarm.host`, `port`, `path`, whatever `alarm.enabled`), as the WebSocket's `alarm` message with `"type": "alarm"` and `"device"` added. |
| `ptz_camera`, `ptz_preset` | That camera goes to the preset. |
| `alarm_out` | The recorder's alarm outputs (relays) on for `alarm_actions.out_secs` (0: while the alarm lasts, latched: until acknowledged); acknowledging switches them off, and an output another alarm holds stays on. The outputs are `alarm_actions.out_gpios`, else the board's own (none known so far). |
| `camera_out` | The alarm's camera's own outputs the same way, over its protocol: NETIP `Alarm.AlarmOut` (the output's `AlarmOutType` manual with `AlarmOutStatus` `OPEN`, then back), ONVIF `SetRelayOutputState` (`active`, `inactive`), Dahua `AlarmOut[n].Mode` 1 then back, Hikvision `PUT /ISAPI/System/IO/outputs/<id>/trigger` (`high`, `low`). Queued for a worker of its own; the outcome is logged. |
| `ftp` | The alarm's snapshot as it starts and its clip (`record.pre_s` before it to `alarm_actions.record_post` after its end, of what the camera recorded) to the FTP share `alarm_actions.ftp_share`, as `ftp_what` says, whatever that share's own choice of cameras and events. |
| `tour` | Those cameras full screen on the live view in turn, `alarm_actions.tour_secs` each, then the view before (one camera: that one); as a popup, not over a menu or PTZ, and the user taking over ends it. |

Every action runs on the alarm worker's thread or is queued from it (a
mail, a post), so a camera's thread never waits for one. With `latch`, an
alarm that ended stays listed until somebody acknowledges it (the screen's
OK or Acknowledge all, F9, or the API); acknowledging an alarm that goes
on silences the buzzer for it.

**The buzzer.** `alarm_actions.buzzer_gpio` -1 uses the board's own: on
the SigmaStar SSR621Q NVR (Xiongmai's NBD80S16S-KL board) GPIO 34
(`PAD_TTL15`), active high, as the stock firmware's board file names it
and its `SystemBeep` drives it; elsewhere none. A GPIO number drives that
line through `/sys/class/gpio` (`buzzer_active_low` for one that sounds
low). The Alarm page's Actions has a one-second test.

### Webhooks

`hooks[]` are HTTP requests the alarm rules send (`alarm_rules[].hook`):
Home Assistant (`https://ha.local:8123/api/webhook/<id>`), Node-RED,
n8n, a server of one's own. A worker of its own sends them, so the alarm
engine never waits on the network; the token goes on curl's standard
input, never its command line, and is never logged.

Placeholders in `url` and `body`: `{camera}` (1-based; 0 the recorder's
own alarms), `{name}` (the camera's), `{event}` (`motion`,
`camera_offline`, ... as in `alarm_rules[].source`), `{label}`
(`Motion`), `{state}` (`start`, `stop`; `test` from Send test), `{time}`
(Unix seconds), `{iso_time}` (`2026-12-08T14:03:00+01:00`), `{detail}`,
`{device}` (the recorder's host name), `{id}` (the alarm's number). In the
URL they are URL-encoded; in the body JSON-escaped, for the inside of a
JSON string: `{"text": "{name}: {label}"}`. Braces that start no such
name are kept. Without a `body`, a `post` or `put` sends the alarm as
JSON:

```json
{"type": "alarm", "state": "start", "id": 12, "event": "motion", "label": "Motion", "camera": 1,
 "name": "Gate", "time": 1796709595, "iso_time": "2026-12-08T14:03:15+01:00", "detail": "", "device": "nvr"}
```

With `snapshot`, a camera's start waits up to 10 s for its picture and goes
as `multipart/form-data`: the body as the field `event` (with its content
type), the JPEG as the file `snapshot` (`snapshot.jpg`); without the
picture, as it would without `snapshot`. A request that gets no answer
or a 5xx is tried once more 5 s later; any other status than 2xx is a
failure. Each hook's last outcome (`HTTP 200`, `HTTP 401`, curl's words)
is in `GET /api/v1/network/services` (`hooks`), the log has the failures.

### `GET /api/v1/alarms`

`?recent=N` (0..128, default 50) is how much of the history comes too.

```json
{ "active": [ { "id": 12, "source": "motion", "label": "Motion", "camera": 2, "detail": "VideoMotion",
                "active": true, "armed": true, "latched": true, "acknowledged": false, "cooldown": false,
                "actions": ["popup", "toast", "mail", "ptz"], "rule": 0, "start": 1795700820, "end": null },
              { "id": 11, "source": "disk_full", "label": "Disk full", "camera": 0, "detail": "CAM1, CAM2",
                "active": false, "armed": true, "latched": true, "acknowledged": false, "cooldown": false,
                "actions": ["buzzer"], "rule": 3, "start": 1795700700, "end": 1795700790 } ],
  "recent": [ { "seq": 31, "state": "start", "id": 12, "source": "motion", "label": "Motion", "camera": 2,
                "detail": "VideoMotion", "time": 1795700820, "armed": true, "cooldown": false,
                "actions": ["popup", "toast", "mail", "ptz"] }, … ],
  "buzzer": true,
  "sources": [ { "key": "motion", "label": "Motion" }, … ] }
```

`camera` 0 is the recorder's own; `rule` the index in `alarm_rules` (-1
none); `cooldown` true when the actions were held back. The history keeps
the last 128 starts, stops and acknowledgements since vigild started.

`sources` is every alarm source with its name, in `alarm_rules[].source`'s
values (the web's Alarm pages list them).

`outputs` is how many alarm outputs the recorder has (`alarm_actions.out_gpios`, else the board's own).

### `GET /api/v1/alarms/caps`

What the cameras say they report, asked over their own protocol (the one
their events come from: NETIP `SystemFunction` and `SystemInfo`, ONVIF
`GetEventProperties` and `GetRelayOutputs`, Dahua's configuration tables
`MotionDetect`, `BlindDetect`, `LossDetect`, `VideoAnalyseRule`, `Alarm`,
`AlarmOut`, Hikvision's `/ISAPI/Event/capabilities` and IO ports) and
kept until the camera changes or it is asked again. `?channel=N` one
channel, asked now when not known yet; without it, every channel as known.

```json
{ "channels": [ { "channel": 2, "state": "known", "via": "netip", "when": 1796709595, "error": "",
                  "events": ["motion", "tamper"], "said": ["motion", "face", "tamper", "animal"],
                  "inputs": 0, "outputs": 1 } ] }
```

`state`: `unknown`, `busy` (being asked), `known`, `none` (nothing to ask:
no camera, events off or majestic, an analog input), `error`. `said` are
the kinds the answer covered; a kind it does not mention is not known, and
Events > Camera events offers it as the protocol can send it. `inputs`,
`outputs` -1 when not said. `POST /api/v1/alarms/caps` `{"channel": N}`
asks that camera again (`{}` every one): `202`.

### `POST /api/v1/alarms/buzzer_test`

The buzzer for a second, as Events > Actions tests it, with the saved
`alarm_actions`: `200 {"ok": true}` after the second; `409` when there is no
buzzer (the message says to set `buzzer_gpio`), a test is sounding, or an
alarm sounds it (acknowledge it first; an alarm that begins during the
second keeps it on);
`503` in a vigild without one. Needs `system`.

### `POST /api/v1/alarms/ack`

`{"id": 12}` acknowledges that alarm, `{}` (or no body) every one: `200
{"acknowledged": N}`; `404` when that id is not waiting; `400` a bad id.
The history and the WebSocket name the user (`"by"`); the operation log
has it as `alarm_ack`.

```sh
curl -u root:PASSWORD -X POST $NVR/api/v1/alarms/ack -d '{}'
```

## Camera passwords

A camera's login is its `user` and `password` fields, one for everything
vigil asks of it. A user or password may hold any character: they are
never written into a URL. (Only NUL is refused; a user is under 64 bytes,
a password under 128.) They go to the camera only inside its protocol's
login, escaped the way that protocol needs: RTSP's `Authorization` header
(Digest's username as an escaped quoted string, the hash over the values
as they are; Basic's base64), NETIP's login JSON, Dahua's binary login,
ONVIF's WS-Security token (the username XML-escaped), and HTTP Basic or
Digest for a snapshot. Dahua's own login cannot tell a user holding `&&`
apart: a limit of its protocol.

The API never shows a password: the configuration it returns has `***`
in its place (an empty one stays `""`). In the file it is sealed,
`password: "enc:v1:…"` ([security.md](security.md)).

On `PUT`, a `password` of `***` means "keep the stored one". Which
stored camera's, in this order:

1. the stored camera at the same place in the list (the same channel)
   with the same `protocol`, `host`, `port` and `user`;
2. else the first stored camera anywhere with those four: the list was
   reordered, a camera moved to another channel, and its password goes
   with it;
3. else the stored camera at the same place, whatever changed of it: its
   address, port, protocol, user, name or paths. That is the channel's
   camera edited (a new IP address, a user name's typo fixed), and its
   password stays. Not when that stored camera itself moved (rule 2 found
   it on another channel, where it is not the camera stored there): its
   password went with it, and what took its place gets none of it.

A client can therefore `GET` the configuration, change anything of a
camera and `PUT` it back without knowing the passwords. To change a
password, send the new one; `""` means no password. A `***` that matches
no stored camera (a channel that had none, or whose camera moved away) is
an error (`cameras[N].password`). (A real password `***` cannot be set
through the API.) A camera's host changed with `***` takes the stored
password to the new address: the edit of a user with the `cameras`
permission, who may set the camera anyway.

There is no way to read a password back through the API. The log never
shows them either; the file holds them sealed, readable by root only.

**The older keys.** For older clients, a `PUT` of the cameras (or of the
whole configuration) still takes a camera as `url` with `sub_url`,
`onvif_url` and `snapshot_url` (deprecated), converted as an older file's
are ([Older files](#the-configuration-file)), and logged. A URL's password
`***` is the stored one, by the rule above. The user and password are read
up to the last `@` before the path, so an `@` or a `:` in a password works
there, but `/`, `?` and `#` cannot: send those in the fields. A URL that
does not read is an error at `cameras[N].url`. A `GET` answers in the
fields only.

## Snapshots

Still pictures of the cameras, in JPEG. A picture comes from:

- **the camera**: its own encoder at its full size, none of the recorder's
  CPU. In this order: `cameras[].snapshot_path` when set (an HTTP GET of
  that path at `snapshot_port` on the camera's host, Digest or Basic with
  the camera's user and password); NETIP's
  snapshot for a netip camera (`NET_SNAP_REQ`, msgid 1560,
  `{"Name": "OPSNAP", "OPSNAP": {"Channel": N}}` on a connection of its own;
  the JPEG comes back as the body of `1561` messages, in one, split over
  several, or framed as a `0x1FE` media frame); ONVIF's `GetSnapshotUri`
  of the camera's first media profile (the device service as for the
  camera's events: `onvif_port` and `onvif_path`, the address discovery
  heard, ports 80 and 8899) for an rtsp camera, then that URI fetched as above; for a
  Dahua or a Hikvision camera its own HTTP picture (`/cgi-bin/snapshot.cgi`,
  ISAPI's) at `snapshot_port`. The URI is remembered per camera; a
  camera found to have no snapshot is not asked again for ten minutes by
  `auto` (`camera` asks every time). One request at a time goes to each
  camera.
- **the recorder** (`nvr`): the picture its decoder makes for the screen,
  encoded by vigild itself at `snapshot.quality`, at the size it is
  decoded at: a tile's in the grid (480x360 for a 4:3 camera in a 2x2 at
  1280x720), the screen's full screen (960x720). Only a channel being
  decoded has one, so only a channel on the screen: decoders are scarce
  (four on the SSR621Q) and vigild does not take one from another channel
  for a still. A channel off the screen gets `503` "not being decoded".
  Platforms without a way to read the decoder's picture back (all but
  SigmaStar, hi3536dv100 and hi3520dv200 so far) have none; on the two
  HiSilicon SoCs the picture is the one VO shows in the tile, at the
  tile's size. The board's CPU pays for the encode (in
  emulation of the SSR621Q's Cortex-A7: 50-80 ms for 480x360, 240-390 ms
  for 960x720).
- `auto`: the camera, else the recorder.
- **a local input** (`capture`, a DVR board's analog camera): there is no
  camera to ask, so `camera` and `auto` take the input's whole picture as
  the platform's own JPEG encoder makes it (hi3520dv200: a VENC JPEG
  channel bound to the input's VI channel for one picture), at the
  captured size; `nvr`, or `auto` when that fails, the tile's picture as
  for a decoded camera.

### `GET /api/v1/channels/<n>/snapshot.jpg`

`?source=auto|camera|nvr` (default `auto`). `200` with `image/jpeg` and
`X-Vigil-Source: camera/netip`, `camera/onvif`, `camera/url` (`snapshot_path`), `input` (a local input) or `nvr`;
`404` no camera on channel n (or a disabled one); `503` no picture to be
had (`{"error": "the camera: ...; no picture: the channel is not being
decoded ..."}`, both reasons); `502` the camera failed with `source=camera`;
`400` another source. Needs `live`. It is what the ONVIF server's
`GetSnapshotUri` points at, so ONVIF clients log in with HTTP Digest
([Authentication](#authentication)).

```sh
curl -s --digest -u admin:PASSWORD -o cam1.jpg "$NVR/api/v1/channels/1/snapshot.jpg"
```

**The recorder's own picture** (`source=nvr`, and `auto` when the camera
has none or the channel's `cameras[].snapshot_source` is `nvr`) is the
main stream's latest keyframe decoded on the side, at the camera's full
size, where the platform can (`hal_dec_still`: SigmaStar, Novatek, HiSilicon,
FY01, Rockchip, Intel; `docs/platforms/*.md` say which ran on a board): a
decoder and its share of the media memory taken for a moment and given
back. It waits for the next keyframe when the session keeps none (up to 5
s). A recorder short of memory makes it 2 or 4 times smaller each way
rather than run out. Elsewhere, or without room for that decoder now, it is
the picture the channel's tile decodes (the sub-stream in a grid). XM's
cameras give their sub-stream's size as their own snapshot: a NETIP camera
added by a search gets `snapshot_source: nvr`.

**At a size**, as OpenIPC majestic's `image.jpg` (and the web port's
[`/image.jpg`](web.md#snapshots-ptz)): `width`, `height` (pixels; one alone
keeps the picture's shape) and `qfactor` (1..99; else `snapshot.quality`).
The picture is the recorder's decoded one, scaled down (never up: asked
for more, it is the largest of that shape that fits), and encoded by the
platform's JPEG encoder where it has one (SigmaStar's JPEG engine;
HiSilicon's VENC), else in software. `X-Vigil-Size` says the size made.
With `source=auto` and any of the three the decoded picture comes first; a
channel not being decoded gives the camera's own JPEG as it is (no
`X-Vigil-Size`). `400`
for a bad value (`{"error": "width: 0..8192"}`).

### `POST /api/v1/channels/<n>/snapshot`

The same (`?source=`), kept: `201` `{"file": "ch01_20261128-101500-123_manual.jpg",
"channel": 1, "source": "camera/netip"}`; `507` when there is nowhere to keep
it (no disk: `snapshot.path` and `record.path` are judged like a recording
directory, never the flash or a RAM disk). A channel set to a disk group's
`snap` keeps it beside that group's recordings ([recording.md](recording.md#several-targets)).
Needs `live`.

### `GET /api/v1/snapshots`

`?channel=N` (only that channel's), `?limit=M` (default 500).

```json
{ "dir": "/mnt/sda1/snapshots", "dirs": ["/mnt/sda1/snapshots", "/mnt/sdb1/snapshots"],
  "count": 3, "bytes": 469650, "max_bytes": 1073741824,
  "snapshots": [ { "file": "ch01_20261128-153101-336_motion.jpg", "channel": 1,
                   "time": "2026-11-28T15:31:01", "unix": 1795879861.336, "kind": "motion",
                   "size": 156550 }, ... ] }
```

`dirs` are every directory snapshots are in now (the one before disk
groups had them first, `dir`, then each group's), listed together newest
first; `count` and `bytes` are theirs together, `max_bytes` each one's cap.
A file's name is its index: channel, local time to the millisecond, and
why it was taken (`manual`: the screen or the API; else the camera event,
`motion`, `human`, ... as in the status's `events`). Needs `playback`.
`GET /api/v1/snapshots/<file>` is the JPEG (`playback`), `DELETE` removes
it (`storage`); `404` for a name that is not a snapshot's.

### On camera events

A camera gets `snapshot.event_count` pictures, `snapshot.event_interval`
s apart, when an event starts in a half hour of its Snapshot week whose
row of that kind is on (`schedule[]`, `kind: snapshot`: `motion`, `ai`,
`alarm`; its `cameras[].snapshots` on); one burst for the types that start
together (motion, then a person, is one),
from `snapshot.source`, named after the event (`ch01_..._motion.jpg`).
With `snapshot.mail` and `smtp.enabled` they are mailed together, as
attachments, subject `vigil: CAM1 (Gate): motion`: one mail per
event. The management mailer's own mails ([management.md](management.md))
are about trouble (a camera down, recording failed), never a camera's
event, so an event is not mailed twice. Any event source counts:
NETIP alarms, ONVIF events, `POST /api/v1/channels/<n>/events`.

### Room

The directory is trimmed after each picture: the oldest go while the
snapshots there (files named as above; nothing else is touched) take more
than `snapshot.max_mb`. Pictures are not written while the disk is held for
unmounting or formatting.

## Endpoints

All under `/api/v1`, JSON in and out (`Content-Type: application/json`).
Errors are `{"error": "…"}`; validation errors add a list:

```json
{ "error": "invalid configuration",
  "errors": [ { "path": "record.segment", "message": "5 is out of range 10..3600" },
              { "path": "cameras[0].host", "message": "a netip camera needs its host" },
              { "path": "bogus", "message": "unknown section" } ] }
```

| Method and path | |
|---|---|
| `GET /api/v1/status` | Platform, uptime, configuration generation, one entry per camera. |
| `GET /api/v1/config` | The configuration in force, passwords redacted. |
| `PUT /api/v1/config` | Replace the whole configuration. Sections and keys it omits get their defaults. |
| `GET /api/v1/config/<section>` | One section (`mode`, `cameras`, `record`, `snapshot`, `schedule`, `quota`, `nas`, `ddns`, `upnp`, `smtp`, `alarm`, `alarm_rules`, `alarm_actions`, `time`, `ui`, `display`, `live`, `views`, `api`, `discovery`, `qos`, `rtsp_server`, `onvif_server`, `netip_server`, `web`, `zero_channel`). |
| `PUT /api/v1/config/<section>` | Replace one section; the others stay. |
| `GET /api/v1/schema` | Every setting: type, default, limits, label, help. |
| `GET /api/v1/ws` | WebSocket: pushed status, events, alarms and configuration changes. |
| `GET /api/v1/alarms` | The alarms listed now and the latest history ([Alarms](#alarms)). |
| `POST /api/v1/alarms/ack` | Acknowledge one alarm, or every one (the buzzer stops). |
| `POST /api/v1/alarms/buzzer_test` | The buzzer for a second (`system`). |
| `POST /api/v1/discovery/scan` | Search the LAN for cameras ([Discovery](#discovery)). |
| `GET /api/v1/discovery` | The devices found (so far, while a scan runs), and the current or last discovery job. |
| `POST /api/v1/discovery/stop` | End a running scan now, keeping what it found. |
| `DELETE /api/v1/discovery` | Forget the devices found. |
| `GET /api/v1/discovery/job` | The current or last discovery job. |
| `POST /api/v1/discovery/ip` | Change devices' addresses, or (`dry_run`) show the plan. |
| `POST /api/v1/channels/<n>/assign` | Add a device found to channel n. |
| `POST /api/v1/channels/<n>/events` | Events of channel n's camera, reported from outside ([below](#post-apiv1channelsnevents)). |
| `POST /api/v1/channels/order` | `{"order": [3, 1, 2, 4]}`: the channels 1..n (1-based, each once, n at most the channels there are) in a new order at once, channel i taking channel `order[i]`'s camera, an empty channel too, as the Channels screen's Reorder window: each camera keeps its settings and recordings, and what names its channel follows it, as with `swap`. Answers the order. `409` when an analog input would move (its place is the Mode's). Permission: `cameras`. |
| `POST /api/v1/channels/swap` | `{"a": 1, "b": 2}`: channels a and b (1-based) trade cameras, an empty channel too, as the Channels screen's order arrows: each camera keeps its settings and recordings, and the schedules, quotas, disk groups, FTP uploads and alarm rules naming its channel follow it. `409` for an analog input (its place is the Mode's). Permission: `cameras`. |
| `GET /api/v1/channels/<n>/snapshot.jpg` | A picture of channel n now, `image/jpeg` ([Snapshots](#snapshots)). |
| `POST /api/v1/channels/<n>/snapshot` | A picture of channel n, kept in the snapshot directory. |
| `GET /api/v1/snapshots` | The kept pictures, newest first. |
| `GET`, `DELETE /api/v1/snapshots/<file>` | One of them. |
| `GET /api/v1/channels/<n>/ptz` | Channel n's PTZ: state, capabilities, presets ([PTZ](#ptz)). |
| `POST /api/v1/channels/<n>/ptz` | Move channel n's camera, stop it, a preset, home, a tour ([PTZ](#ptz)). |
| `GET /api/v1/channels/<n>/talk` | Whether channel n's camera takes talk, in what, who talks now ([Talk](#talk)). |
| WebSocket `/api/v1/channels/<n>/talk` | Talk to channel n's camera: PCM in, its state out ([Talk](#talk)). |
| `GET /api/v1/channels/<n>/detection` | What channel n's camera detects and how it is set, read from the camera ([Detection](#detection)). |
| `PUT /api/v1/channels/<n>/detection` | Write detection settings to channel n's camera, then read them back. |
| `GET /api/v1/channels/<n>/camera` | Channel n's camera's own image, encoding, OSD, light and exposure settings and what it offers, read from it ([Camera settings](#camera-settings)). |
| `PUT /api/v1/channels/<n>/camera` | Write some of them to the camera, then read them back. |
| `GET /api/v1/channels/<n>/camera/info` | What the camera is: model, firmware, build date, addresses, its clock ([Camera maintenance](#camera-maintenance)). |
| `GET /api/v1/channels/<n>/camera/log?days=` | The camera's own log, the newest first. |
| `GET /api/v1/channels/<n>/camera/update` | Whether its maker has a newer firmware for it; nothing is installed. |
| `POST /api/v1/channels/<n>/camera/reboot` | Restart the camera. |
| `GET /api/v1/ai/events` | Detections found again: the store's event log, the alarm log, their pictures ([Detection](#detection)). |
| `GET /api/v1/ai/stats` | Detections counted per hour or day, camera and kind. |
| `GET /api/v1/ai/heatmap` | Where in a camera's picture things happened over a range: its activity grid. |
| `GET /api/v1/ai/summary` | A camera's day as tiles, a person, vehicle, face, plate, animal or loitering each, repeats folded ([Detection](#detection)). |
| `GET /api/v1/ai/thumb` | A recording's picture of a moment, around a box: a Day summary tile's. |
| `GET /api/v1/ai/frame?camera=&time=&w=&h=` | A recording's whole picture of a moment (the first keyframe of the camera's sub-stream, else its main stream, within 10 s of `time`), JPEG, at most `w` x `h` (default 960x540, never larger than it was recorded): the picture Lost things draws the box on. `404` nothing recorded then. |
| `POST /api/v1/ai/faces/search` | Faces found again by likeness: of a face kept, or a picture sent ([Detection](#detection)). |
| `GET /api/v1/ai/plates` | Licence plates read, by part of the plate, camera and time ([Licence plates](#licence-plates)). |
| `POST /api/v1/channels/<n>/plates` | A plate read by channel n's camera, reported from outside. |
| `POST /api/v1/discovery/autoadd` | Add every new device to the empty channels. |
| `POST /api/v1/discovery/password` | Set the password of devices found ([below](#post-apiv1discoverypassword)). |
| `POST /api/v1/devices/test` | Connect to a camera described by hand: codec and size, or why not. |
| `POST /api/v1/channels/<n>/edit` | Channel n's camera edited in place: its address and login (or none) and its name, every other setting kept ([below](#post-apiv1channelsnedit)). |
| `/api/v1/discovery/preview` | A device found, its picture with a login: `POST` starts, `GET` its state, `GET …/preview.jpg` the picture, `DELETE` stops ([below](#apiv1discoverypreview)). |
| `/api/v1/channels/<n>/diag` | Channel n's link to its camera probed once a second: `POST` starts, `GET` how it goes, `DELETE` stops ([below](#apiv1channelsndiag)). |
| `GET /api/v1/record/…` | The recordings: status, days, spans, events, MSE pieces, export ([Recordings](#recordings)). |
| `… /api/v1/backup/…` | Video backups to the recorder's disks and shares: destinations, search, jobs ([Video backup](#video-backup)). |
| `GET /api/v1/logs/...` | The alarm, operation and system logs ([Logs](#logs)). |
| `GET /api/v1/system/stats` | Operation > Status's samples, every 2 s, the screen's figures with their history (`*_hist`: up to 300 samples, oldest first, `null` where one was missed): `time`, `interval_ms`, `uptime` and `running` (s: the system's, vigild's); `cpu` (`load` %, `temperature` °C or `null`, `load_hist` permille, `temperature_hist`), `memory` (`total`, `used`, `heap_total` and `heap_free`, the decoders' media heap, bytes or `null`; `used_hist` and `heap_hist` permille), `decoders` (`open`, `max` or `null`, `open_hist`), `network` (`interfaces`, up to 8: `name`, `rx`, `tx` bytes/s, `rx_hist` and `tx_hist` kbit/s; `cameras_in_hist` kbit/s), `disks` (`name`, `model`, `usb`, `pool` (it holds a recording pool, which is full by design), `size`, `used`, `health` `good` \| `warning` \| `failing` \| `unknown` or `null`, `temperature`, `state`, `fault`, `write_hist` and `read_hist` KiB/s), `recording` (`rate` bytes/s, `rate_hist` kbit/s, `targets`: `id`, `state`, `fault`, `oldest`, `rate`, `chunks`, `used`; `images`: `ready`, `used`, `limit`, `count`), `alarms` (`active`, `active_hist`), `shares` (`name`, `mounted`, `pool`, `size`, `used`), `p2p` (`enabled`, `connected`). `503` before the first sample. `system`. |
| `GET /api/v1/system/zero_stream` | The zero channel's video stream ([Zero channel](#zero-channel)): `state` `off`, `running`, `unsupported`, `failed` or `over budget` (with `why`); running, its `codec`, `width`, `height`, `fps`, `kbps`, the pictures and bytes since it started, `fps_now`, `kbps_now`, `clients`, `rtsp` (`/ch0`). |
| `GET /api/v1/system/mode` | The recorder's Mode: the one in force and every one the platform can run; an NVR's trade of decoders for analytics ([Mode](#mode)). |
| `PUT /api/v1/system/mode` | Apply a mode (the cameras move, the memory split, a reboot), or with `dry_run` say what it would do. |

A `PUT` is validated as a whole (every error is reported, at most 16 listed,
`more_errors` counts the rest); unknown keys are errors here, to catch
typos. On success it is saved, then applied, and the answer is the stored
document (or section), redacted. Status codes: `200`; `400` invalid JSON or
values; `401`/`429` authentication; `404` unknown path or section; `405`
other methods (with `Allow`); `413` a body over 64 KiB; `500` the file could
not be saved (the configuration in force is unchanged), or — "the
configuration is in force, but saving it is not confirmed" — the new file
replaced the old one but its directory could not be synced, so it may not
survive a power cut.

`live` is what the screen's live view shows: `layout` (`1x1`, `2x2`, `1+7`,
`3x3`, `4x4`, `5x5`, `8x4`, `6x6`, `8x8`; `8x4` is the 32 windows, drawn
on a 6x6 grid with its last 4 cells empty, the name kept from when it was
8 by 4) and `page` (1 the first cameras, 2 the next
...). The on-screen UI saves it itself a few seconds after the user stops
changing it, and when vigild stops, so a restart comes back to it; a `PUT`
shows it at once (`curl -X PUT .../config/live -d '{"layout":"3x3","page":2}'`).
A layout larger than the board's channels shows the largest one that fits,
a page past the last the last one. `view` names one of `views` to show
instead of `layout`; empty, or a name that is not there: `layout`. As with
any section, a `PUT` without `view` clears it.

`views` is the user's own splits (up to 12): `name` (unique, up to 47
bytes) and `tiles`, its windows as `x,y,w,h` on a grid of 24 x 24 over
the screen, spaces between them; `x,y,w,h,N` keeps CAM*N* in that window on
every page. At least 3 units a side, 36 windows, none over another. A
panoramic CAM1 across the top and two cameras under it:
`[{"name":"Front","tiles":"0,0,24,12,1 0,12,12,12 12,12,12,12"}]`.

### Examples

```sh
NVR=http://192.168.1.20:8080
curl -u root:PASSWORD $NVR/api/v1/status
curl -u root:PASSWORD $NVR/api/v1/config

# add / replace the cameras
curl -u root:PASSWORD -X PUT $NVR/api/v1/config/cameras -d '[
  { "protocol": "rtsp", "host": "192.168.1.10", "user": "admin", "password": "12345",
    "path": "/stream=0", "name": "Gate" },
  { "protocol": "netip", "host": "192.168.1.11", "user": "admin", "password": "",
    "stream": "sub", "name": "Yard" }
]'

# start recording, 5-minute segments, keep everything
curl -u root:PASSWORD -X PUT $NVR/api/v1/config/record \
     -d '{ "path": "/mnt/sda1/rec", "segment": 300, "keep": 0 }'

# rename CAM1, keeping its password: edit what GET returned and send it back
curl -su root:PASSWORD $NVR/api/v1/config/cameras |
  jq '.[0].name = "Front gate"' |
  curl -u root:PASSWORD -X PUT $NVR/api/v1/config/cameras -d @-
```

### `GET /api/v1/status`

For example:

```json
{
  "version": "26.12.27",
  "hash": "a7c83da",
  "uptime": 3605,
  "time": 1795700819,
  "video_aspect": "stretch",
  "formats": { "date": "YYYY-MM-DD", "time": "24h" },
  "config": { "generation": 7, "applied": 7 },
  "platform": { "name": "sigmastar", "display": true,
                "display_modes": ["1920x1080@60", "1280x720@60"], "decoder": true,
                "decoder_max_width": 2592, "decoder_max_height": 2592,
                "max_channels": 4, "capture_inputs": 0, "max_in_kbps": 64000, "ui_depth": 0,
                "display_features": { "picture": true, "margins": true, "tv_out": false, "volume": true } },
  "channels": [
    { "camera": 1, "url": "rtsp://192.168.1.10:554/stream=0", "name": "Gate",
      "enabled": true, "host": "192.168.1.10", "running": true, "live": true,
      "state": "live", "status": "live", "title": "CAM01", "own_name": false,
      "main": { "status": "live", "state": "" }, "sub": null,
      "events": ["motion"], "decoding": true, "view": "main", "no_decoder": false, "recording": true, "rec_state": "recording",
      "rec_bytes": 73400320, "sub_recording": false, "sub_rec_state": "off", "sub_rec_bytes": 0,
      "codec": "H.265", "width": 1920, "height": 1080, "fps": 25,
      "main_kbps": 4096, "sub_kbps": 0,
      "streams": [ { "codec": "H.265", "width": 1920, "height": 1080, "fps": 25 }, null ],
      "aspect": [ 16, 9 ],
      "audio": { "codec": "G.711A", "rate": 8000, "channels": 1 },
      "signal": null, "signal_format": "", "signal_label": "", "signal_seq": 0 }
  ]
}
```

`mode` is the [Mode](#mode) in force (`{"id": "4x720p+2xip1080p",
"analog": 4, "ip": 2}`), and each channel says its `kind`, `analog` (a
local input, `capture`) or `ip`, and its `caps`, what it can do:
`analytics` (the camera's AI: people, vehicles, plates), `camset` (its own
image, encoding and OSD settings), `ptz`, `talk`, `camera_events`,
`coax` (its controls up the coax, [UTC control](#utc-control-and-picture-analog-inputs))
and `picture` (its picture in the decoder chip). An IP camera has the
first five (whether the camera itself does is asked of it, as before); an
analog input `coax` and `picture` where the board's decoder chip has them. A channel without a camera has its
mode's kind: the first `analog` channels are analog.

An analog input's status follows its signal as the board's decoder chip
reports it, read about once a second (`hal_cap_status`): without a camera
on the input, `status` is `no_video` and `state` "no signal", though the
platform's encoder still sends (and records) its blank picture; with
one, `main.state` is the format detected on it (`"AHD 720P25"`), and the
events say `no signal` and `signal` as it goes and comes. `signal` says
it on its own: `true`, `false`, or `null` (an IP camera, or a platform
that cannot tell); `signal_format` is the format as the chip says it
(`""` without a signal), `signal_label` the same for people
(`"720P (AHD)"`: the Mode's class, then the kind), and `signal_seq` a
number that moves whenever a signal comes, its format changes, or the
channel first sees one (never back, never another channel's number): the
live views name the format for 3 s then.

`version` is the date of vigil's last commit (UTC), `hash` that commit (`""`
where the build did not know it).
`uptime` is seconds since the API started, `time` the board's clock (Unix
time). One channel per camera slot, in tile order (an empty slot, a camera
whose `protocol` is `""`, is `status: "empty"`). `url` says where the
camera is, for people, in the shape older files' URLs had but never with
the user or the password (`rtsp://host:554/path`,
`netip://host:34567/?ch=0&stream=main`, `capture:N`). `running`: the
channel has a source (it is enabled and its address could be used); `live`:
video arrived in the last 3 s; `state` is `live`, `off`, `CONNECTING`,
`waiting for video` (connected, no frame yet; `status` is still
`connecting`), or the last error (`connect: Connection refused`, `login refused (Ret 203)`, …);
`status` says the same in one word: `empty` (no camera in this slot),
`disabled`, `connecting`, `live`, `no_video` (connected, no video for 3 s),
`offline` (refused, timed out, no route, lost), `auth` (the camera refused
the user or the password: RTSP 401 or 403, NETIP login 203, 205, 206),
`codec` (neither H.264 nor H.265) or `error` (anything else; `state` has
the text). `live`, `state` and `status` are those of the stream on screen
(`view`; the main stream when none is): a small tile showing the
sub-stream is `live` while the sub-stream plays, whatever the main stream
does. `main` and `sub` are each stream's own `status` and `state` (both
streams are connected all the time; `sub` is `null` when the camera has no
sub-stream; both are absent when the channel does not run): a main stream that fails while the sub-stream is shown is said
in `main` (and `rec_state` says nothing is recorded). `title` is what a
NETIP camera calls the channel (its ChannelTitle, asked at each login),
`""` when the camera does not say; with no `name` configured the UI shows
it. `own_name` (only while `display.name_position` is `auto`): the picture is
there and the camera draws a name on it itself, so the live view's tile has
none. `events` are the events the camera reports now: `motion`, `human`,
`face`, `vehicle`, `line_crossing`, `intrusion`, `video_loss`, `tamper`,
`alarm_input`, `other`, `animal` — from its NETIP alarms or ONVIF events
(`cameras[].events`, [Camera events](#camera-events)) or the `POST` below;
each is held while the camera says it goes on, and 5 s after a momentary
report;
`recording`: the main stream is going into the pool (an open chunk,
written within the last 3 s); `rec_state` is `off` (no `record.path`);
when recording is set up, `recording`, `ready` (no chunk open yet: waiting
for a keyframe or for the camera), `failed` (the last write failed) or
`disk full` (`record.on_full: stop`), or what holds it: `schedule off`,
`stopped` (Record Mode `stop`), `waiting for motion` (an event half hour
between events, whatever the kind), `paused` (disk work); when it is not set up, why:
`starting` (the store is still setting the disk up, its first mount:
seconds on a slow card; no alarm), `waiting for disk` (the path leads onto the root filesystem: nothing is
mounted there), `not a disk` (RAM or flash), `read-only` (the disk, or
another recorder's pool), `error` (not a directory, no permission,
mountinfo unreadable; the log says which);
`rec_bytes` counts what was written since vigild started;
`sub_recording`, `sub_rec_state` and `sub_rec_bytes` are the same for the
sub-stream when `cameras[].record_sub` is not `stop` (`sub_rec_state` `off`
otherwise); `decoding`: a
decoder shows the channel; `no_decoder`: the tile wants a picture but the
platform could not give a decoder (media memory, decoder channels), asked
for again; `view`: the stream on screen, or about to be
(`main`, `sub` for the camera's sub-stream in a small tile, `""` when the
channel is not on screen or nothing decodes it); `codec`, `width`,
`height` and `fps` (averaged over 2 s) are that stream's; `codec` is `null`
until the stream says. `main_kbps` and `sub_kbps` are what each stream
brings in, kbit/s of video averaged over 2 s (0 while it does not run);
`streams` is each stream's own `codec`, `width`, `height` and `fps`,
`[main, sub]`, shown on screen or not, `null` until it is known
(Operation > Bitrate's resolutions); `video_aspect` (top level) is
`display.video_aspect` as the live view takes it, `stretch` by default,
which the web interface's Live page follows too (Playback has it from
`record/init`); `aspect` is the camera's display
aspect ratio, `[w, h]` from its main stream's size and SAR (`[4, 3]` for
2592x1944), `null` until that stream has been seen (decoded here or not): the screen shows a
sub-stream at it whatever the sub-stream's own size (an 800x448 one of
that camera is shown 4:3) in `fit` and `fill`, and so does the web
interface's Live page;
the platform's `max_in_kbps` is the chip's rated incoming bandwidth for
network cameras, every stream together (0: not known), which the Channels
page shows their sum against; its `display_modes` are the output's modes
as `display.output` names them, the ones the screen's Display > Output
offers (empty without a display), which the web's Output offers too; its
`ui_depth` is the on-screen UI plane's bits a pixel in force (32 or 16)
where `display.ui_format` chooses it (Novatek), 0 where the board has no
choice and the setting is not offered; its `display_features` are what
Display > Output offers beside the resolution, as the screen does: the
picture preset, the margins, the TV output and the volume, where the board
has them. `audio` is the camera's sound while it
arrives (its main stream's: `codec` `G.711A`, `G.711U`, `AAC` or `Opus`,
`rate` in Hz, `channels`), `null` when it sends none, uses a codec vigil
does not take, or `cameras[].audio` is `off`. `main_capped` (only when true): the main stream has more pixels than an NVR's Mode decodes (`mode.max_res`): the tile shows the sub-stream at every size, full screen too, and playback on the screen reads the sub-stream. `main_refused` (only when true): there is no video memory for the main stream's decoder now: the sub-stream is shown, and the main one tried again once another decoder is given back. `slow_link` (only when true): the camera's pictures keep coming more than a second late (three times within a minute, until a whole minute without): its link is slow or drops; the tile shows an icon.

### `GET /api/v1/schema`

```json
{ "version": 1,
  "sections": [
    { "key": "record", "type": "object", "label": "Recording", "help": "",
      "fields": [
        { "key": "segment", "path": "record.segment", "type": "integer",
          "label": "Segment length (s)", "help": "A new file starts at …",
          "live": true, "required": false, "default": 60, "min": 10, "max": 3600 } ] },
    { "key": "cameras", "type": "array", "max_items": 16, "fields": [ … ] } ] }
```

Field types: `string` (`max_length`; `secret: "password"` marks a value
shown as `***`), `integer` (`min`, `max`), `boolean`, `enum` (`values`).
`path` uses `[]` for array items (`cameras[].host`); validation errors use the
index (`cameras[2].host`). `live: false` means the setting takes effect when
`vigild` starts again.

### WebSocket `/api/v1/ws`

Same authentication as the rest (the `Authorization` header on the upgrade
request; browsers send it after a login on the same origin). At most four
clients at once. The server sends text frames, each one JSON object
`{"type": …, "data": …}`; what a client sends is ignored, except close and
ping. The server pings an idle client every 10 s and drops one that stops
answering.

| `type` | When | `data` |
|---|---|---|
| `status` | On connect, every second, and at once when a camera goes live, offline or changes state | as `GET /api/v1/status` |
| `event` | As they happen | `{"seq": 42, "time": 1795700819, "camera": 2, "text": "online"}` — `camera` 0 is the system; `missed` counts events lost by a slow reader. A camera's event also has `event` (its name, as in the status), `state` (`start` or `stop`) and, when the camera names it, `detail`: `{"seq": 43, "time": 1795700820, "camera": 1, "text": "motion start", "event": "motion", "state": "start", "detail": "VideoMotion"}`. A licence plate read is a moment, no `state`: `{"seq": 44, "time": 1795700821, "camera": 1, "text": "plate А123ВС 77", "event": "plate", "plate": "А123ВС 77"}`, with `"unconfirmed": true` for a camera's unconfirmed guess ([Licence plates](#licence-plates)) |
| `alarm` | An alarm starts, stops or is acknowledged ([Alarms](#alarms)) | `{"seq": 7, "state": "start", "id": 3, "source": "motion", "label": "Motion", "camera": 2, "detail": "VideoMotion", "time": 1795700820, "armed": true, "cooldown": false, "actions": ["popup", "mail", "ptz"]}`; an acknowledgement has `"by": "root"` |
| `config` | On connect, and when a configuration is saved or applied | `{"generation": 8, "applied": 7}` |
| `upgrade` | When the firmware upgrade moves (state, percent, stage, message); every change of `state` in order, however briefly it lasted | as `GET /api/v1/system/firmware/upgrade` without `log` ([Firmware upgrade](#firmware-upgrade)); `missed` counts the changes of `state` lost before this one (more than 16 between two pushes), each message being the whole status all the same |

Events are the same ones the TV's event strip shows: `online`, `offline`,
`down`, `no decoder`, `REC failed`, `REC on`, `REC waiting for disk`,
`REC not a disk`, `REC read-only`, `REC error`, `added`, `restarted`, `removed`,
`bad address`, `config applied`, `config: N camera(s) failed`. A client that
wants to know when its change runs waits for a `config` message whose
`applied` reached the generation its `PUT` produced (`status.config` after
the `PUT`).

```sh
# with websocat
websocat -H "Authorization: Basic $(printf root:PASSWORD | base64)" ws://192.168.1.20:8080/api/v1/ws
```

## Management

The management pages ([management.md](management.md)) over HTTP. They change
the system, not only `vigil.yaml`, and only on OpenIPC firmware: elsewhere
every change answers `409` ("vigild does not manage this system") and the
`GET`s show what there is. Changes that take a while answer `202` with a job:

```json
{ "job": 7 }
```

and `GET /api/v1/jobs/7` says how it goes:
`{"id": 7, "kind": "format", "target": "sda", "state": "running", "message": "", "started": 1795700819, "finished": null}`
(`state`: `queued`, `running`, `done`, `failed`; the last 16 jobs are kept).

| Method and path | |
|---|---|
| `GET /api/v1/network/ethernet` | `{"managed", "config": {"dhcp", "address", "netmask", "gateway", "dns1", "dns2", "mtu", "speed"}, "status": {"interface", "present", "up", "link", "speed", "duplex", "mac", "mtu", "address", "netmask", "gateway", "dns": [...]}, "speeds": [10, 100], "pending": {"interface", "seconds"} \| null}`. `config.speed`: 0 (all the port has), 10, 100 or 1000 Mbit/s; `speeds`: those the port has, empty when its driver does not say. |
| `PUT /api/v1/network/ethernet` | Any of the `config` keys (the others stay) → `202` `{"job", "confirm_within": 120, "token"}`. Undone after 120 s unless vigild is reached at the new address: any request that is logged in, or the web's `/?net=<token>`, which needs no login ([management.md](management.md#an-interfaces-stanza)); `"confirm": false`: it stays whatever happens. A static address without a netmask is a /24's. `400` with the field on a bad address, netmask, gateway, DNS, MTU or speed. |
| `POST /api/v1/network/ethernet/confirm` | Keep the change; `409` when none waits. |
| `POST /api/v1/network/ethernet/revert` | Undo it now. |
| `GET /api/v1/network/interfaces` | `{"managed", "vlans_supported" (the kernel has them), "vlans_max": 8, "pending", "interfaces": [{"interface", "kind", "config", "status"}]}`: every interface, each wired port (`kind` `ethernet`, with `speeds`) followed by its tagged VLANs (`vlan`, with `vlan` its number and `parent`), then Wi-Fi's (`wifi`) and LTE's (`lte`), which have no `config`: they are set on their own. `config`, `status`, `speeds` and `pending` as in `/network/ethernet`, which is the same for `eth0` alone. |
| `PUT /api/v1/network/interfaces/<name>` | Set a wired port (`eth1`) or a VLAN (`eth0.10`, made when it is not there; no `speed`) as `/network/ethernet` sets eth0. A VLAN's change is not waited for: no `confirm_within`. `400` on a bad value, a subnet another interface is in, a port the recorder has not, a kernel without VLANs or a ninth one; `404` for any other name. |
| `DELETE /api/v1/network/interfaces/<name>` | Remove a VLAN and its aliases → `202` with a job; `404` when there is none, `409` for a port. |
| `GET /api/v1/network/aliases` | `{"managed", "vnic", "aliases": [{"interface", "address", "auto", "applied"}], "addresses": [{"interface", "address", "label", "alias", "auto"}] \| null}`: `ip_aliases` with whether the interface has each, and every IPv4 address as `ip -4 addr show` listed them at vigild's last look (every 10 s; `null` where vigild does not manage the system), vigild's aliases marked `alias`, VNIC's `auto`. `status.addresses` of `/network/ethernet` is the same for `eth0`. |
| `PUT /api/v1/network/aliases` | `{"vnic", "aliases": [{"interface", "address"}]}`, each optional (what is left out stays) → `{"ok": true}`, applied within a second. The list is the user's aliases; VNIC's stay as they are (all gone with `"vnic": false`). `400` at `aliases[n]` with the reason: not `a.b.c.d/prefix`, listed already, an interface's own or static address. |
| `GET /api/v1/network/wifi` | `{"present", "interface", "profile" (wlandev), "adapters": [{"usb_id", "name", "driver", "profile", "bound"}]}`, and with an adapter `ssid`, `password_set`, `can_scan`, and the interface's `status`. |
| `PUT /api/v1/network/wifi` | `{"ssid", "password", "profile"}` → `202`; `profile` (default: the adapter's, when `wlandev` is unset) becomes `wlandev`, and with no interface yet its driver is loaded the firmware's way. `409` without an adapter. |
| `GET /api/v1/network/wifi/scan` | `{"networks": [{"ssid", "signal", "secured"}]}`; `501` without `iw`. |
| `GET /api/v1/network/ports` | `{"web", "api", "onvif", "rtsp", "netip": {"listening", "listen", "why"}}`: each server listening now (on `listen`), or why not (Network > Ports' lines). |
| `GET /api/v1/network/lte` | `{"present", "interface", "driver", "profile", "modems": [{"usb_id", "name", "driver", "profile", "bound"}], "status"}` |
| `PUT /api/v1/network/lte` | `{"profile"}`: `wlandev` = that modem profile, for the next boot. |
| `GET /api/v1/network/services` | The last DDNS update, mail, alarm post and Telegram message (`ddns`, `smtp`, `alarm`, `telegram`: `{"enabled", "last", "ok", "result"}`), `hooks` (each webhook set: `{"name", "enabled", "last", "ok", "result"}`, `last` 0 when none was sent since vigild started), `upnp` (`"active": false`), `p2p` (`{"available", "networks", "connected"}`: camex on the image, the networks listed, those connected), and whether `curl` is there. |
| `GET`, `POST /api/v1/network/p2p`; `GET`, `PUT`, `DELETE /api/v1/network/p2p/<name>` | The Camex networks joined, each with its client's state: [P2P](#p2p). |
| `GET /api/v1/network/rtmp` | The RTMP pushes' states: [RTMP](#rtmp). |
| `GET /api/v1/network/lldp` | LLDP: `enabled`; `interfaces` announced on (`name`, `sending`, `last_sent`, `error` when not); `neighbors` heard (`interface`, `chassis_id`, `port_id`, `port_description`, `system_name`, `system_description`, `management_address`, `capabilities`, `enabled_capabilities` as text, `vlan` when given, `ttl`, `expires_in`, `first_seen`). What a neighbour sends is shown as printable ASCII only. |
| `POST /api/v1/network/ddns/update`, `/network/smtp/test`, `/network/telegram/test` | `202`: an update now, a test mail, a test Telegram message with the settings in force. |
| `POST /api/v1/network/hooks/<name>/test` | `202`: a test request to that webhook with the settings in force (`state` and `event` `test`, camera 0); `404` for no such hook. |
| `GET /api/v1/system/time` | `{"time", "local", "zone", "tz", "rule": {"std_offset", "dst", "dst_offset", "start": {"month", "week", "wday", "minute"}, "end": {…}}, "rtc", "ntp": {"enabled", "interval", "servers", "last_try", "last_ok", "result"}}`; offsets in minutes east of UTC. |
| `PUT /api/v1/system/time` | Any of `"zone"` (a name from `/system/zones`), `"tz"` (a POSIX string) or `"rule"` (as above: built into a POSIX string), `"time"` (Unix time: set the clock), `"ntp": {"enabled", "servers", "interval"}`. |
| `POST /api/v1/system/time/sync` | `202`: synchronise with the NTP servers now. |
| `GET /api/v1/system/zones` | `[{"name": "Europe/Berlin", "tz": "CET-1CEST,M3.5.0,M10.5.0/3"}, …]` |
| `GET`/`PUT /api/v1/system/hostname` | `{"hostname"}`; also in `GET /api/v1/status`. |
| `POST /api/v1/system/reboot`, `/system/shutdown` | `{"ok": true}`, then vigild stops as on SIGTERM (the channels close their recordings), syncs the disks and runs busybox's `reboot` or `poweroff`. Needs the `system` permission; `409` where vigild does not manage the system. The UI's Exit does the same. |
| `GET /api/v1/system/maintenance` | The scheduled reboot and the watchdog now ([management.md](management.md#maintenance-scheduled-reboot-and-watchdog)); their settings are the `reboot` and `watchdog` sections of `/config`. `{"managed", "reboot": {"scheduled", "next", "next_local", "held", "held_local", "held_by", "busy", "last", "last_at"}, "watchdog": {"enabled", "armed", "fed", "timeout", "magic_close", "driver", "state", "since"}}`: times as Unix time (`null` none) and as the recorder's local time (`"Sun 2026-12-06 03:00 CET"`); `held` the instant held off now and `held_by` what holds it; `busy` what would hold one now; `last` the last thing the schedule did; the watchdog's `state` in words (`"fed every second"`, `"not fed: CAM2 main has not turned for 125 s"`, `"no /dev/watchdog on this system ..."`), `timeout` as the driver took it. |
| `POST /api/v1/system/config/export` | The configuration as one file: [below](#configuration-export-and-import). |
| `POST /api/v1/system/config/import` | An export checked (`"dry_run": true`) or applied. |
| `GET /api/v1/system/config/files` | Where an export can be written, and the exports found there. |
| `POST /api/v1/system/reset` | `{"level": "vigil" \| "factory", "network": false}`: below. |
| `GET /api/v1/disks` | `{"managed", "disks": [{"name", "parent", "partition", "size", "model", "removable", "read_only", "fs", "mount", "total", "free", "system", "state", "uuid", "label", "raid", "array", "health"}], "formats": ["exfat", "vfat"]}`. `health` (a whole disk's): its SMART verdict as last read (`good`, `warning`, `failing`, `unknown`; nothing is read from the drive here), `null` when never read. `uuid` and `label`: the filesystem's, as blkid shows them, what `record_targets[].disk` names a disk by (`"uuid:<uuid>"`). `raid`: an md array (`md0`, its `model` `"RAID 1, 2 disks"`); `array`: the array a member (or a partition of the disk) is in; a member's `state` is `"raid member"`, also with `fs` `"mdraid"` for a disk carrying a member's superblock of no running array. |
| `POST /api/v1/disks/<name>/format` | `{"fs": "exfat", "confirm": "<name>"}` → `202`. A system device, or a wrong `confirm`, is `400`. |
| `POST /api/v1/disks/<name>/mount`, `/unmount` | `202`. |
| `GET /api/v1/disks/<name>/smart` | A whole disk's SMART, read now (a sleeping disk spins up first): `{"disk", "available", "why", "verdict": "good" \| "warning" \| "failing" \| "unknown", "reason", "transport": "SATA" \| "USB" \| …, "model", "serial", "firmware", "sectors", "sector_size", "physical_sector_size", "capacity", "rotation": rpm \| "ssd" \| null, "sata": {"max", "current"} \| null, "smart_supported", "smart_enabled", "health": "passed" \| "failing" \| null, "temperature", "power_on_hours", "self_test": {"supported", "running", "status", "remaining", "short_minutes", "extended_minutes"}, "attributes": [{"id", "name", "prefailure", "value", "worst", "threshold", "raw", "raw_text", "level": "good" \| "warning" \| "failing", "critical", "note"}], "self_test_log": [{"type", "status", "failed", "hours", "lba"}]}`. A drive that answers no ATA command (a USB stick, a bridge without SAT) is `"available": false` with `why`. A partition is `400`. |
| `POST /api/v1/disks/<name>/selftest` | `{"type": "short" \| "extended" \| "abort"}` → `{"ok": true}`; the drive runs it in the background (`self_test.running`, `remaining`). |
| `GET /api/v1/storage/scan` | The surface scan, running or the last one: `{"state": "idle" \| "running" \| "paused" \| "done" \| "stopped" \| "failed", "disk", "model", "serial", "mode", "read_instead", "compare", "recording_paused", "start", "end", "block", "sector_size", "pass", "passes", "lba", "blocks_done", "blocks_total", "progress", "mbps", "elapsed", "eta", "started", "finished", "message", "counts": {"lt5", "lt20", "lt50", "lt150", "lt500", "ge500", "error"}, "bad": [{"lba", "count"}], "bad_more", "map"}`. `map` is a digit a cell (up to 2000 cells over the range): `0` not yet, `1`…`7` the classes in `counts`' order, the worst block of the cell. Only `state` while idle. |
| `POST /api/v1/storage/scan` | `{"disk", "mode": "read" \| "verify" \| "write", "start", "end", "block", "confirm", "pause_recording", "compare"}` → `{"ok": true}` (started), or `202 {"job"}` when recording onto the disk is suspended (and, for Write, the disk unmounted) first: the job's message says whether the scan started. LBAs in the disk's logical sectors, `end` exclusive, 0 or absent: the end of the disk; `block` in sectors, default 256 (at most 2 MiB for Read and Write). `write` erases the disk: `confirm` must be the disk's name; never the system's disk nor a RAID member, in a running array or carrying the superblock of one that is not running (`400` naming the field); recording onto it is suspended and it is unmounted first; `compare` (default `true`): a second pass reads back and compares. `pause_recording` (Read, Verify; default `false`): recording onto a disk recorded onto is suspended for the scan. Either suspension ends with the scan, however it ends ([management.md](management.md#disks)). One scan at a time: `409` while one runs, and a format of its disk (or a mount, during Write) is `409` too. |
| `GET /api/v1/storage/scan/impact?disk=sdb` | What a scan of the disk would touch: `{"disk", "mounted", "recorded", "system", "array", "raid_member", "cameras_stop": [1, 4], "cameras_move": [2]}`: its partitions mounted, recording targets on it, whether it holds the system or is a RAID member (never written: `array` the running array it is in; `raid_member` also true for a disk carrying a member's superblock whose array is not running), the channels that would stop recording while recording onto it is suspended (their group has no other disk) and those that would carry on onto their group's other disks. |
| `GET /api/v1/storage/raid` | The RAID arrays ([management.md](management.md#raid)): `{"managed", "supported", "why", "levels": [{"level": "raid1" \| "raid0" \| "raid10" \| "raid5", "min_disks"}], "arrays": [{"name": "md0", "level", "state": "clean" \| "resyncing" \| "rebuilding" \| "checking" \| "degraded" \| "failed" \| "inactive", "initial": the first sync of an array made here (no alarm), "array_state", "sync_action", "raid_disks", "degraded", "redundancy", "size", "progress": percent \| null, "speed": KiB/s, "eta": s \| null, "fs", "mount", "members": [{"disk": "sdb" \| null, "slot": n \| null, "state": "ok" \| "rebuilding" \| "spare" \| "failed" \| "missing"}]}], "disks": [{"name", "model", "size", "usb", "state"}]}`. `members` lists the slots in order (a `missing` one has no disk), then spares and the failed members md took out of their slot. `disks`: the whole disks an array may be made of or rebuilt onto. `supported` is false without mdadm or md in the kernel (`why` says which). |
| `POST /api/v1/storage/raid` | `{"level", "disks": ["sdb", "sdc"], "fs": "ext4", "confirm": "sdb,sdc"}` → `202` (a job): the disks' mounts unmounted (recording held off them), the array made (`mdadm --create`, metadata 1.2, an internal bitmap but for RAID 0), formatted as `fs` (default: the first of `formats`) and mounted at `/mnt/<md>`. `confirm` is the disks' names joined by commas, as given: everything on them is erased. `400` naming `level`, `disks`, `fs` or `confirm`; `409` while another RAID change runs. |
| `POST /api/v1/storage/raid/<md>/replace` | `{"disk", "member"}` → `202`: `disk` rebuilt onto in place of `member` (taken out first; refused when the array cannot do without it) or, without `member`, of the failed and missing ones; a spare when none is missing. Not for RAID 0. `/add` is the same. |
| `POST /api/v1/storage/raid/<md>/remove` | `{"member"}` → `202`: the member marked failed and taken out; `""` takes out the failed and unplugged ones. `400` when the array would lose data. |
| `POST /api/v1/storage/raid/<md>/delete` | `{"confirm": "<md>"}` → `202`: unmounted, stopped, its members' superblocks erased. |
| `POST /api/v1/storage/raid/assemble` | `202`: `mdadm --assemble --scan --run` now (the timer does it by itself when it finds members of an array not running). |
| `POST /api/v1/storage/scan/pause`, `/resume`, `/stop` | `{"ok": true}`; `409` when no scan runs. A stop ends after the block under way. |
| `GET /api/v1/storage/nas` | `{"support": {"smb": {"ok", "why"}, "nfs3": {…}, "nfs4": {…}, "ftp": {…}}, "mount": "/mnt/nas", "max": 8, "shares": [share]}`: what this kernel can mount (FTP: always), and each share. A share is its `nas[]` settings (password `***` or `""`) with `"mount": "/mnt/nas/<name>"`, `"mounted"`, `"protocol"` (what was mounted: `"SMB 2.1"`, `"NFS 4.1"`; `""` when not mounted) and `"status": {"enabled", "last", "ok", "result"}` (the last attempt; `last` `null` before the first). An FTP share is not mounted: instead of `mount`, `mounted` and `protocol` it has `"upload": {"connected", "fails", "queued", "done", "dropped", "last_try", "last_ok", "last_file", "error"}` (its uploads: the last session logged in, sessions in a row that could not, files waiting, sent and given up since vigild started, the last file sent, the last failure), and `status` is its last session. |
| `POST /api/v1/storage/nas` | A share (`nas[]`'s fields; left out: the defaults) → `201` and the share. An FTP share's uploads are `video_cameras` and `snapshot_cameras` (`"1,3"`, `"all"`, `""` none) and `video_events` and `snapshot_events` (`"continuous,motion,alarm,ai,pos"`, any of them; [recording.md](recording.md#uploads-to-ftp)). The older `upload_snapshots` and `upload_events` (deprecated) are still taken, sent without the lists that replace them: `true` is every channel and the kinds uploaded before (snapshots: all five; video: motion and AI), `false` no channel. `409` when the name is taken; `400` with the errors at the fields (`name`, `user`, …); at most 8. |
| `GET /api/v1/storage/nas/<name>` | One share; `404` when there is none. |
| `PUT /api/v1/storage/nas/<name>` | The fields sent change, the others stay; `"password": "***"` (or none) keeps the password, also when `name` renames it. → `200` and the share. A changed share is unmounted (recording and the logs held off it) and mounted again. |
| `DELETE /api/v1/storage/nas/<name>` | `{"ok": true}`; it is unmounted and its mount point removed. |
| `POST /api/v1/storage/nas/test` | A share's fields, not saved → `202`: mounted at a test directory, a file written and read back, unmounted (FTP: logged in, the path made, a small file written there and deleted); the job's message says what mounted (`"NFS 4.1: mounted, …"`) or why not. Fields left out, and a password `***`, are those of the saved share named `"stored"` (or `name`). `409` where vigild does not manage the system. |
| `GET /api/v1/jobs/<id>` | A job, as above. |
| `GET /api/v1/system/firmware` | The build that runs, the online check's result, release archives on the disks, the upgrade's state and the upgrades this board has been through ([below](#firmware-upgrade)). |
| `POST /api/v1/system/firmware/check` | `202`: fetch the manifest and look this board's builds up, in the background. |
| `GET`/`POST /api/v1/system/firmware/upgrade` | The upgrade's state; start one from an upload, a build or channel, or an archive on a disk. |
| `POST /api/v1/system/firmware/upgrade/confirm`, `/cancel`, `/dismiss` | Go on from `ready`; cancel before the flash; forget a finished one. `confirm` and `cancel` take `{"started": t}`, the upgrade's `started`: only that upgrade, `409` when another waits (a question asked about one never acts on another); without it, whichever waits. |

### RTMP

The pushes of `rtmp_push[]` ([rtmp.md](rtmp.md)) are set through
`/api/v1/config/rtmp_push` (the whole list; `network` and `system`
permissions). A change applies at once: only the pushes changed connect
again.

`GET /api/v1/network/rtmp` (`network`):

```json
{ "tls": true, "aac_encoder": true,
  "push": [ { "name": "youtube", "state": "live", "message": "rtmp://a.rtmp.youtube.com/live2",
              "server": "rtmp://a.rtmp.youtube.com/live2", "video": "H.265 2560x1440",
              "audio": "AAC 48 kHz from G.711A 8000 Hz mono", "kbps": 4520, "bytes": 1250000000,
              "live_s": 2220, "dropped": 12, "reconnects": 0 } ] }
```

`tls` and `aac_encoder` say what this build has. `state` is `off`,
`waiting` (the channel's stream is not running), `connecting`, `live` or
`error` (`message` why, `retry_in` seconds to the next try). `dropped`
counts the frames dropped this connection for a network slower than the
stream; `reconnects` the connections made again since vigild started.
The key is never in it.

### P2P

The Camex networks of `p2p[]` ([p2p.md](p2p.md)), one at a time, each with
the state of its camex client. A change applies at once: only the client of
the entry changed is stopped and started again (a rename alone keeps it).
They need the `network` permission. The clients run only where vigild
manages the system and camex is on the image; elsewhere the entries are
kept and shown `unavailable`.

| Method and path | |
|---|---|
| `GET /api/v1/network/p2p` | `{"available", "client": "/usr/bin/camex", "managed", "max": 8, "networks": [network]}`. A network is its `p2p[]` settings (`network` `***`) with `"status": {"state", "since", "interface", "address", "client_id", "message", "pid", "restarts", "retry_in", "peers": [{"id", "path": "direct" \| "relay", "address"}]}`. |
| `POST /api/v1/network/p2p` | A network (`p2p[]`'s fields; left out: the defaults) → `201` and the network. `409` when the name is taken; `400` with the errors at the fields (`network`, `options`, …); at most 8. |
| `GET /api/v1/network/p2p/<name>` | One network (the name URL-encoded: `head%20office`); `404` when there is none. |
| `PUT /api/v1/network/p2p/<name>` | The fields sent change, the others stay; `"network": "***"` (or none) keeps the network's name, also through a rename; `status` is ignored. → `200` and the network. |
| `DELETE /api/v1/network/p2p/<name>` | `{"ok": true}`; its client is stopped. |

`state`: `off` (not enabled), `unavailable` (no camex, or a system vigild
does not manage; `message` says which), `connecting` (started, no tunnel
yet, or the server lost: `message` has camex's line), `connected`
(`interface`, `address` as `10.151.232.12/16`, `since`), `error` (camex
said why, or ended: `message`; `retry_in` seconds to the next start while
none runs). `client_id` is the ID camex took (the MAC when the entry has
none); `restarts` counts the times it ended by itself; `peers` are the
mesh peers it reported, direct (with their address) or through the server.

```sh
curl -u admin:pass -X POST http://nvr/api/v1/network/p2p \
     -d '{"name": "office", "server": "vpn.example.org", "network": "north site cameras 42"}'
```

### Firmware upgrade

The firmware is OpenIPC's, written by its `sysupgrade`; vigild gets the
archive, checks it, asks, and hands over (the steps:
[management.md](management.md#firmware-upgrade)). Everything here needs the
`system` permission and answers `409` where vigild does not manage the
system. U-Boot is never written.

`GET /api/v1/system/firmware`:

```json
{ "managed": true,
  "current": { "build": "nightly-20261127-11d097c", "version": "master+11d097c, 2026-11-27",
               "platform": "ssr621q_lite", "soc": "ssr621q", "openipc": "2.6.11.27", "date": 1795737600 },
  "vigil": "26.12.27",
  "vigil_hash": "a7c83da",
  "online": { "running": false, "checked": 1795800000, "ok": true, "error": null,
              "manifest": "https://openipc.github.io/firmware/manifest.flat", "platform": "ssr621q_lite",
              "listed": true,
              "nightly": { "build": "nightly-20261128-aaaaaaa", "date": 1795824000, "size": 5804947,
                           "flash": "nor_split", "url": "https://github.com/…/openipc.ssr621q-nor-lite-split.tgz",
                           "current": false },
              "latest": { … }, "builds": [ { … }, … ], "more": 0 },
  "archives": [ { "path": "/mnt/sda1/openipc.ssr621q-nor-lite-split.tgz", "size": 7578371,
                  "mtime": 1795800000, "soc": "ssr621q", "ours": true } ],
  "other_archives": 0,
  "upgrade": { … as GET …/upgrade … },
  "history": [ { "time": "2026-11-27T21:50:00Z", "from": "…", "to": "…", "door": "cli" } ] }
```

`online` is `{"running": false, "checked": null}` until a check ran. A board
the manifest does not list yet has `"builds": []` and `nightly`/`latest`
null. A lite build of a SoC no longer built lite (the glibc boards,
ultimate only: hi3536dv100, hi3521a, ssr621q, ...) is offered its
ultimate builds, as sysupgrade moves it: `platform` is then
`<soc>_ultimate` and `to_ultimate` true; when the manifest lists no lite
build of it, or its three newest builds or more have an ultimate and no
lite. `builds` are newest first (at most 20, `more` counts the rest); per
build the split NOR package where one is published. `archives`: `*.tgz`
named like release archives (`openipc.<soc>-…`, `<soc>_…`) in the
directories mounted under `/mnt` and one level below, this board's SoC
first; `other_archives` counts other `.tgz` files seen. `history` is
sysupgrade's own record (`/etc/sysupgrade.history`), newest first.

`POST /api/v1/system/firmware/upgrade` starts one, from

- a build of the manifest: `{"channel": "nightly"}` (or `"latest"`) or
  `{"build": "nightly-20261128-aaaaaaa"}`;
- an archive on a disk: `{"path": "/mnt/sda1/openipc.ssr621q-nor-lite-split.tgz"}`;
- an upload: the archive as the body (any `Content-Type` but JSON and
  multipart, e.g. `application/gzip`), with `?wipe=1` and `?confirm=0` in
  the query, or a `multipart/form-data` form whose file field is the
  archive (`wipe` and `confirm` fields before it, or in the query).

and `"wipe": true` to reset the settings to the firmware's (`sysupgrade -n`:
cameras, users, passwords, everything), `"confirm": false` to stop at
`ready` with from and to known (the screen asks then; `…/confirm` goes on).
An upload is streamed into `/tmp` as it arrives, never held in memory; it
is refused before a byte is stored when it is over 24 MiB or RAM cannot
hold it and sysupgrade's unpack of it (`507`, "not enough memory: the
upgrade needs N MB of RAM …"; vigild's own memory counts as room where
sysupgrade takes `--vigil`, which stops it when short). An online build is
downloaded onto the recording disk when that has room, else into `/tmp`. The answer is `202` with the state. `409` while another
upgrade, a sysupgrade started elsewhere, a disk format, mount or unmount, a
surface scan or a network change waiting for its confirmation is under
way; `400` for a bad request (`errors` says why: no such file, not under
`/mnt`, not a build id, an unknown channel).

`GET /api/v1/system/firmware/upgrade` (and the WebSocket's `upgrade`
messages, without `log`):

```json
{ "state": "flashing", "source": "file", "what": "/mnt/sda1/openipc.ssr621q-nor-lite-split.tgz",
  "wipe": false, "percent": 58, "stage": "stopping services", "message": "",
  "bytes": 0, "total": 0,
  "from": { "build": "nightly-20261127-11d097c", … },
  "to": { "build": "nightly-20261128-aaaaaaa", "text": "nightly-20261128-aaaaaaa (master+aaaaaaa, 2026-11-28)",
          "note": null, "kernel": "Linux-4.9.84-ssr621q", "kernel_time": 1795805739, "size": 7667712 },
  "sysupgrade": "stopping services", "written": false,
  "started": 1795800100, "finished": null,
  "log": "OpenIPC System Updater v1.0.87\n…" }
```

`state`: `idle`; `receiving` (an upload, `bytes` of `total`),
`downloading` (likewise), `verifying` (the archive's images for this SoC,
their checksums, the kernel's header, the build in the rootfs), `ready`
(waits for `confirm` or `cancel`), `stopping` (the servers stopped,
recording held, the disks synced), `flashing` (sysupgrade runs: `stage`
and `sysupgrade` are what it is doing, `log` the end of its output);
`failed` (`message`: why, in sysupgrade's words when it refused — "Nothing
was written." when nothing was), `cancelled`, `done` (after the reboot: the
build that runs is the new one). `to.build` is null when the rootfs could
not be looked into before writing (`to.note` says why); sysupgrade checks
it again. `percent` is of the whole upgrade: up to 40 getting the archive,
50 at `ready`, 55 when sysupgrade starts.

sysupgrade stops vigild within a second or two of starting (it stops
`S95vigil` as it frees memory for the unpack), so the API and the
WebSocket go away with `state` `flashing`: the board then writes its flash
and reboots, minutes later. While it writes, sysupgrade serves its own log
on port 80 (`curl -sN http://NVR/`), vigild's zero channel being gone. Poll
`GET /api/v1/system/firmware` until it answers again: `upgrade.state` is
`done` and `current.build` the new one, or `failed`, `message` saying why.
A refusal before the flash starts vigild again at once, and the same `GET`
says why.

```sh
# upload and go
curl -u root:PASSWORD -H 'Content-Type: application/gzip' --data-binary @openipc.ssr621q-nor-lite-split.tgz \
     http://NVR:8080/api/v1/system/firmware/upgrade
# or as a form, resetting the settings
curl -u root:PASSWORD -F wipe=1 -F firmware=@openipc.ssr621q-nor-lite-split.tgz \
     http://NVR:8080/api/v1/system/firmware/upgrade
# the newest nightly build
curl -u root:PASSWORD -H 'Content-Type: application/json' -d '{"channel": "nightly"}' \
     http://NVR:8080/api/v1/system/firmware/upgrade
```

### Configuration export and import

What the file holds, what it does not and how an import checks it are in
[management.md](management.md#configuration-export-import-factory-reset);
its encryption in [security.md](security.md#configuration-export). Each
needs the `system` and `users` permissions; one export, import or reset at
a time (`409`, `"code": "busy"`).

`POST /api/v1/system/config/export` — the body (a POST, so the password is
not in a URL or a log):

| Key | |
|---|---|
| `secrets` | `"password"` (default): every password sealed with `password`; `"none"`: left out |
| `password` | at least 4 characters, with `"password"` |
| `destination` | optional: a mounted disk (`GET .../files`' `destinations`) to write it onto instead |

The answer is the file, `application/x-tar`, with `Content-Disposition:
attachment; filename="vigil-config-<host>-<date>.tar"`; with `destination`,
`{"path": "/mnt/sdb1/vigil-config-....tar"}`. The key derivation takes
about a second.

```sh
curl -u root:PASS -H 'Content-Type: application/json' -o nvr.tar \
     -d '{"secrets": "password", "password": "export pw"}' \
     http://nvr:8080/api/v1/system/config/export
```

`POST /api/v1/system/config/import` — either JSON:

| Key | |
|---|---|
| `file` | the export, base64 (up to 1 MiB of file) |
| `path` | or an export on a mounted disk (`GET .../files`' `files`) |
| `password` | the export's, if it has one |
| `dry_run` | `true`: only check and summarise |
| `hostname` | `false`: keep this recorder's host name (default `true`) |

or the file itself as `Content-Type: application/x-tar`, with
`?dry_run=1&hostname=0` in the query and the password in an
`X-Config-Password` header:

```sh
curl -u root:PASS -H 'Content-Type: application/x-tar' -H 'X-Config-Password: export pw' \
     --data-binary @nvr.tar 'http://nvr:8080/api/v1/system/config/import?dry_run=1'
```

`200` with the summary:

```json
{
  "from": {"hostname": "nvr-hall", "mac": "aa:bb:cc:00:00:01", "vigil_version": "26.12.27",
           "board": "ssr621q_lite", "created": "2026-11-28T14:45:06Z"},
  "secrets": "password",
  "cameras": {"now": 3, "import": 4},
  "users": {"now": 1, "import": 2, "without_password": 0, "groups": 3},
  "root_password": true,
  "system": {"applies": true, "hostname": true, "hostname_now": "nvr-gate", "hostname_import": "nvr-hall",
             "timezone": false, "ntp": false, "ethernet": true, "wifi": false},
  "address_may_change": true,
  "reboot_required": true,
  "applied": false,
  "lines": [{"kind": "info", "text": "Cameras: 4 (now 3)"},
            {"kind": "warning", "text": "After the reboot the recorder is at 192.168.1.50, not 192.168.1.10: it can only be reached there."}]
}
```

Refused, nothing changed: `{"error", "code", "summary"}` with `400`
(`invalid`: not an export, a value it holds, settings that cannot apply
here such as a port in use), `403` (`password`: needed or wrong), `422`
(`changed`: a file changed or damaged since the export), `409`
(`version`: made by a newer vigil; `busy`). After an applied import with
`reboot_required`, `POST /api/v1/system/reboot` brings the network
settings in.

`GET /api/v1/system/config/files` — `{"destinations": [{"path": "/mnt/sdb1",
"label": "sdb1  exfat  14.2 GB free  SanDisk Ultra"}], "files": [{"path",
"name", "size", "mtime"}]}`: the mounted, writable disks (and the network
storage when mounted), and the `vigil-config*.tar` at the top of each,
the newest first.

`POST /api/v1/system/reset` — `{"level": "vigil"}` resets vigil's
settings (the image's `vigil.yaml`, no users, a new key; in force at
once); `"network": true` also the interfaces and the Wi-Fi network, then a
reboot. `{"level": "factory"}`: OpenIPC's `firstboot` after vigild stops,
the whole overlay erased, then a reboot. Answer `{"level", "rebooting"}`;
`409` (`unmanaged`) where vigild does not manage the system (the factory
reset, the network). Recordings stay.

### Plugins

The plugins installed ([plugins.md](plugins.md)), permissions `network` and
`users`: they decide who comes in from outside.

| Endpoint | |
|---|---|
| `GET /api/v1/plugins[?lang=]` | `{"plugins": [plugin], "clients": [{"from", "user", "seconds", "streams"}], "netip"}`: those installed, their clients now, whether the NETIP server runs. `lang` translates the plugins' texts. |
| `GET /api/v1/plugins/<id>[?lang=]` | One plugin: `id`, `name`, `version`, `about`, `enabled`, `state` (`off`, `starting`, `online`, `offline`, `error`, or `missing`: set up, its directory gone), `message`, `pid`, `restarts`, `retry_in` (s), `clients` (it brings some), `fields` (each with its `value`; a password `***`; a `qr` one its code as `qr`, rows of `0` and `1`; one whose right the account lacks is left out). `404` when there is none. |
| `PUT /api/v1/plugins/<id>` | `{"enabled", "settings": {key: value}}`, what is left out stays; a password `***` stays. → the plugin; `400` with the field that is wrong. |
| `POST /api/v1/plugins/<id>/button` | `{"key"}`: a button of its page. `409` while it does not run. |

The rights they bring ([plugins.md](plugins.md#rights)), permission `users`:

| Request | |
|---|---|
| `GET /api/v1/rights[?lang=]` | `{"rights": [{"id": "gate.in", "plugin", "label", "type"}], "groups": {name: {id: level}}, "system": {id: level}, "system_user", "system_editable"}`: a level is `"off"`, `"view"` or `"full"` for the type `clients`, `true` or `false` for a `switch`; `system` is the system account's. |
| `PUT /api/v1/rights` | `{"groups": {name: {id: level}}, "system": {id: level}}`, what is left out stays; all or nothing. `system` is taken from the system account only (`403`). → as GET; `400`, or `404` for an unknown group. |

## Mode

The recorder's channel mode, as on the screen's Operation > Mode
([ui.md](ui.md), Operation > Mode): how many analog inputs it runs at which
resolution (a DVR board's), and how many IP cameras, of which class where
the platform offers classes. The platform declares what it can run at once
(`hal_mode.h`: its analog inputs and the formats their decoder chip takes,
its encoder's and decoder's pixel rates, its channels, its media memory)
and vigild offers every mode that fits ([architecture.md](architecture.md#mode-and-capabilities)).
A mode's id is its parts: `4x720p`, `4x960h+2xip1080p`, `2x1080p+1xip4mp`;
an NVR's is a channel count, `8xip`. Formats: `d1`, `720n`, `960h`,
`720p`, `1080n`, `3mn`, `4mn`, `1080p`, `5mn`, `3mp`, `4mp`, `5mp`
(`3mn`, `4mn`, `5mn`: the half-width 3M-N, 4M-N and 5M-N pictures of a
DVR's 3MP, 4MP and 5MP cameras).

Analog inputs are always the first channels (CAM1.., `protocol: capture`,
`channel` 0..), the IP cameras after them. A new analog count moves the IP
cameras: they keep their order (and their gaps, when they fit so), those
without room are taken off; each camera's schedule, quota, disk group and
alarm rules follow it, and its recordings stay its own (`cameras[].rec_id`:
the number the store keeps them under, [recording.md](recording.md)).

Applying a mode reboots the recorder: on OpenIPC the media memory (MMZ) is
what Linux's `osmem` in the U-Boot environment leaves of `totalmem`
(`load_hisilicon`), and a mode needs its own split, so vigild sets
`fw_setenv osmem <N>M` where the platform splits its memory that way, saves
the configuration and reboots. On a system vigild does not manage (not
OpenIPC) it saves the mode and says to restart vigild. Needs `system`.

The configuration keeps the mode in its `mode` section (`analog`,
`analog_format`, `ip`, `ip_format`; `ip: -1`, the default, is "none chosen
yet": the platform's own, every channel it has, or on a DVR board with
capture cameras every input at the platform's format). It changes only
here: a `PUT /api/v1/config` or `/config/mode` that changes it is refused
(`mode`: "changed through /api/v1/system/mode"); one without it keeps it.
While a mode is chosen, `cameras` must keep to it (CAM1..CAMn capture
inputs 0..n-1 in order, no capture camera after them, nothing past its
channels).

### `/api/v1/system/display`

The output, as the screen's Display > Output (`system`). `GET`: the mode
in use, what `display.output` `"auto"` stands for now (the monitor's own,
`monitor` true, else the board's default) and a mode being tried:

```json
{ "in_use": "1280x720@60", "auto": "1920x1080@60", "monitor": true,
  "trying": { "output": "1280x720@60", "back_to": "1920x1080@60", "left_s": 12 } }
```

`trying` is `null` when none is. A new resolution is tried before it is
saved, so that a monitor that cannot show it gets its picture back by
itself: `POST /api/v1/system/display/try` with `{"output": "1280x720@60"}`
(or `"auto"`, or one of `platform.display_modes`) switches the output and
answers `"state": "trying"`; `POST .../keep` saves it as `display.output`
(`"state": "kept"`), `POST .../undo` puts the one before back (`"state":
"back"`), and without either within 15 s vigild puts it back by itself,
whatever became of the client. Nothing to look at (the mode in use
already, or one the board takes only when it starts again) is saved at
once: `"state": "saved"`. Another try while one is under way, or Keep and
Undo with none, are refused with 409; a mode the output does not have, or
a board with one mode or none, with 400. A `PUT /api/v1/config/display`
of `output` still applies it at once, without the question.

### `GET /api/v1/system/mode`

```json
{ "current": { "id": "4x720p", "name": "4x720P", "analog": 4, "analog_format": "720p",
               "ip": 0, "ip_format": "", "chosen": false },
  "platform": { "analog_inputs": 4, "analog_formats": ["960h", "720p", "1080n", "1080p"],
                "ip_formats": ["1080p"], "mixed": false, "channels_max": 4, "memory_split": true,
                "reboots": true, "memory_mb": 128, "linux_mb": 44 },
  "modes": [ { "id": "4x720p", "name": "4x720P", "analog": 4, "analog_format": "720p", "ip": 0,
               "ip_format": "", "verified": true, "current": true, "media_mb": 84, "linux_mb": 44 },
             { "id": "4x960h", "name": "4x960H", "analog": 4, "analog_format": "960h", "ip": 0,
               "ip_format": "", "verified": false, "current": false, "media_mb": 63, "linux_mb": 65 } ] }
```

`fps`: the frame rate the mode's analog inputs are encoded at, 25, or less
where the encoder does not take every input at 25, or where the board's
decoder chips carry the class only at the cameras' reduced rate (AHD
1080P at 12.5 fps in a 74.25 MHz slot, 5M-N at 12.5: whole frames, so 12)
(`name` then says so: "8x1080N at 15 fps", "8x1080P + 16xIP at 12 fps";
the `id` does not); 0 without analog inputs. A DVR's
modes always have all its analog inputs, or none and at least as many IP
cameras. `chosen`: false while no mode was chosen (the platform's own). `refused`
(with it): the file's mode does not fit this platform (another board's
file), and why; the platform's own runs. `verified`: the mode ran on such a
board; the others fit the chips' ratings but have not run yet.
`media_mb`/`linux_mb`: the split it sets, where the platform splits its
memory (`memory_split`): the media memory the mode allocates (on
hi3520dv200 worked out from what its drivers take, measured; every
sub-stream and the snapshot channel counted) and a small margin, in whole
MB, and the rest Linux's; `reboots`: applying reboots (a managed system).
With the zero channel's video stream on (`zero_channel.stream`), the
answer has `zero_stream` (its `width`, `height`, `fps`), each mode a
`zero_stream` boolean, whether the stream runs beside it (on a DVR it
takes encoder time and media memory from the analog inputs), and
`zero_stream_why` where it does not; `media_mb` counts the stream (only
while it is on: the split reserves what the mode needs). `platform.media_mb`
is the split in force. When the stream was switched on under a split made
without it and that split is short of the mode with it, the stream stays
off (`over budget`, its `why` saying so) rather than run past the media
memory set aside: `zero_stream.fits` is false, `zero_stream.split_needed`
gives the `media_mb` and `linux_mb` that applying the mode in force again
sets, and the current mode's `split_changes` is true. Applying it again
(`PUT` with its own `id`; the Mode page offers it) makes the room and
reboots. A mode in force that leaves the encoder no room keeps the stream
off too.

`video_memory`, on an NVR whose split follows its decoders (the HiSilicon
NVRs): what the mode in force needs with the zero channel's stream and the
cameras as they are, against what is set. `needed_mb`, `set_mb`,
`cameras_mb` (in it, what the cameras need past the mode's plan: larger
streams, more reference frames), `short` (clearly less is set than needed)
and, where applying the mode in force again helps, `split_needed`, the
`media_mb` and `linux_mb` it sets:

```json
"video_memory": { "needed_mb": 138, "set_mb": 128, "cameras_mb": 0, "short": true,
                  "split_needed": { "media_mb": 167, "linux_mb": 89 } }
```

`auto_split`, where the platform splits its memory through osmem (or, not
split per mode, sets a share too small for vigild: the Novatek DVRs,
Xiongmai) on a
system vigild manages: what the check at start did (`mode.auto_split`,
[architecture.md](architecture.md#mode-and-capabilities)). `state`: `off`
(switched off), `checking`, `fits` (the split in force is the mode's),
`set_at_start` (in force, and vigild set it at a start), `rebooting` (just
set: the recorder restarts in a moment), `not_taken` (set at a start
before and still not in force: U-Boot does not pass osmem on; not set
again), `failed` (not set: no `fw_setenv`, a write failed, `bootargs` with
a fixed `mem=`, too little RAM); `linux_mb` and `media_mb` the mode's
split, `booted_linux_mb` the kernel's `mem=` this boot, `mode` its name,
`message` in words:

```json
"auto_split": { "state": "set_at_start", "linux_mb": 176, "media_mb": 80, "booted_linux_mb": 176,
                "mode": "4 channels", "message": "Linux 176 MB, video 80 MB, as mode 4 channels needs; set at first start" }
```

An NVR whose decoders and analytics share one video memory (Novatek;
`hal_mem_budget`, [detection.md](detection.md#what-fits-the-modes-trade))
has `nvr` besides: the trade in force, the picture sizes its decoder takes
and the displays, and a row per channel count (4, 9, 10, 16, 32, 36, 64 up to
the board's, its own count last) at the size and display asked for
(`?max_res=4mp&display=menus`; else those in force, else the largest):

```json
"nvr": { "max_res": "8mp", "display": "live", "pending": false, "video_mb": 674,
         "resolutions": [ { "key": "2mp", "name": "2MP", "width": 1920, "height": 1080 }, "..." ],
         "displays": [ { "key": "live", "name": "Live view" }, { "key": "menus", "name": "Menus only" },
                       { "key": "none", "name": "None" } ],
         "kinds": [ { "key": "detection", "name": "Detection" }, "...plates, faces, loitering, face_search" ],
         "table_max_res": "8mp", "table_display": "live",
         "rows": [ { "id": "16xip", "channels": 16, "current": true, "channels_in_force": true, "fits": true,
                     "decoders_mb": 239, "analytics_mb": 434, "analysed": 16, "look_ms": 245,
                     "kinds": { "detection": { "fits": true, "need_mb": 11 },
                                "plates": { "fits": false, "need_mb": 42,
                                            "why": "needs 42 MB of video memory, 38 MB left" }, "..." } } ] }
```

`analytics` false: the recorder has no analytics engine (a SigmaStar's).
The page then shows no kinds' columns: each row is the channels and the
video memory their decoders take (`decoders_mb`), and `analytics_mb` is
what stays free. `decoders_max`: the decoders open at once that the
board's decoder takes, where it has a limit (`mi_vdec`'s 4 or 32): a live
view row with more channels does not fit ("needs 16 decoders, it has 4").

On a recorder that decodes only the tiles on screen (SigmaStar's), a
row's `decoders_mb` is the larger of its grid with one main stream
decoded beside it (a still, a Day summary thumbnail) and the main
streams alone (full screen and a playback, the grid closed); where the
latter is larger, `decoders_note` says so ("full screen and 2 main
streams take more than 4 tiles"), so two rows with the same figure say
why.

`fits` false: the row's decoders alone do not fit (`why`); `analysed`: the
channels detection has room for with every kind that fits counted;
`look_ms`: each of them looked at every so often with all on. `max_res`
`""`: none chosen (the platform's own layout, nothing traded). `pending`:
the trade saved (size, display, channels) is not the one this start laid
the video memory out for; it takes effect after the reboot.

The playback laid out for (`mode.play_n`; Operation > Mode, Playback):
`playback`, the cameras played at once from their main streams in force
(a number); `playbacks`, the counts offered (`[1, 4, 9, 10, 16]`: the live
view's grids, 2+8 among them, some row fits at this size and display);
`table_playback`, the rows' (`?playback=`). Each row counts it: while
Playback is open the live grid's decoders are given back where only the
tiles on screen decode, so the larger of the two counts; its memory and
decoder sessions must fit (`why`), and past the decoder engine's rate
`playback_note` says it plays keyframes. `sub_playback` (a row that
fits): how many cameras play at once from their recorded sub-streams in
what the row lays out (the grid's room, or with no analytics the free
memory too; the decoder's sessions and rates; at most its channels; 0
without a live view). `rates` (where the board measured them):
`decoder_busy_pct`, `jobs_s` (pictures decoded and scaler jobs a
second), `scaler_mpx_s`, `decoders`; `rate_note` past 80 % of one. `PUT`
takes `playback` (a number, 1 up to the device's channels; never more
than the row's) beside `max_res` and `display`.

`GET /api/v1/record/status` says what Playback plays at once under the
layout this start made, the screen's and the web's alike: `playback`
`{"main": 1, "sub": 16}`.

### `PUT /api/v1/system/mode`

`{"id": "4x720p+2xip1080p"}` (or `analog`, `analog_format`, `ip`,
`ip_format`), with `"dry_run": true` to see what it would do. The answer
(a 256 MB board):

```json
{ "mode": { "id": "4x720p+2xip1080p", "name": "4x720P + 2xIP 1080P", "analog": 4, "...": "..." },
  "moved": [ { "from": 1, "to": 5, "name": "Gate" }, { "from": 2, "to": 6, "name": "Yard" } ],
  "dropped": [ { "camera": 3, "name": "Garage" } ],
  "media_mb": 114, "linux_mb": 142, "rebooting": true }
```

On an NVR with `nvr`, `max_res` (`"2mp"`, `"4mp"`, `"8mp"`, `"12mp"`,
`""` none) and `display` (`"live"`, `"menus"`, `"none"`) are applied with
the row (absent: kept); the answer's `mode` has them and `decoders_mb`,
`analytics_mb` the split. A display other than `live` needs a size; the
row must fit its decoders ("needs 337 MB of video memory, it has 300
MB"). A reboot lays the memory out again. A board without
`nvr` (no figures: HiSilicon, Rockchip, Intel, Xiongmai, a DVR) refuses a size or a
display other than `live`; a DVR row drops a trade saved before.

`400` a mode the platform cannot run (`errors[0].message` says why: "more
than the encoder takes", "at most 4 channels", ...); `409` while a firmware
upgrade, a disk change, a scan or a video backup is under way; `500` when
`fw_setenv` or the save failed (nothing changed: osmem is put back).

## Logs

The three logs of the Logs page ([management.md](management.md#logs)),
read only. The alarm and the operation log are vigild's own (kept on the
recording disk, a short copy on the flash); the system log is the
firmware's syslog ring and the kernel's, read when asked.

| Method and path | |
|---|---|
| `GET /api/v1/logs` | `{"alarms": {"disk", "in_memory"}, "operations": {…}, "alarm_types": [...], "actions": [...]}`: where each is kept (`disk`: its directory, `""` while there is none), how many entries RAM holds, and the values the filters take. |
| `GET /api/v1/logs/alarms` | `{"entries": [{"id", "time", "channel", "type", "source", "state", "detail"}], "offset", "count", "more", "disk"}`, newest first. `channel` 1-based or `null` (a disk, the system); `source` where a camera event came from (`netip`, `onvif`, `api`) or `vigild` for what vigild saw itself; `state` `"start"`, `"stop"` or `null` (a single event). Needs `live`. |
| `GET /api/v1/logs/operations` | `{"entries": [{"id", "time", "user", "source", "action", "detail"}], …}` as above. `source`: `screen`, `web`, `api`, `onvif`, `netip`, `rtsp`, `system`. |
| `GET /api/v1/logs/system` | `{"source", "lines": [{"time", "level", "tag", "text"}], "offset", "count", "more"}`, newest first. `503` with `error` where there is neither `logread` nor `/var/log/messages`. |
| `GET /api/v1/logs/<log>/export` | The whole log (`alarms`, `operations`, `system`) with the same filters, as a download (`Content-Disposition: attachment`): `format=csv` (the default; a header line, RFC 4180, a cell starting with `= + - @` gets a `'` so that a spreadsheet does not run it) or `format=text`, oldest last for the alarm and operation logs, oldest first for the system log. The operation log notes the export. |

Parameters, all optional:

| | |
|---|---|
| `range` | `today`, `24h`, `7d`, `all` (the default). |
| `from`, `to` | Seconds since 1970, or local `YYYY-MM-DD`, `YYYY-MM-DDTHH:MM[:SS]` (a date alone in `to` is its end). With `range`, `from` wins. |
| `type` (alarms), `action` (operations) | One, or several separated by commas: `type=motion,offline`. |
| `channel` (alarms) | 1-based. |
| `user`, `source` (operations) | Exactly: `user=anna`, `source=web`. |
| `q` | Text anywhere in the entry, any case. |
| `limit`, `offset` | A page: default 100, at most 1000 entries, after `offset` matches; `more` says whether there are others. Past the newest ones (1000 alarms, 500 operations, in RAM) the disk's files are read. |
| `source` (system) | `syslog` (the default; vigild's own lines are in it with `-s`) or `kernel` (dmesg). |
| `level` (system) | `err`, `warning`, … (or 0–7): that and more urgent; lines without a level are kept. |
| `grep` (system) | Text in the tag or the line, any case. |
| `lines` (system) | Instead of `limit`: default 200, at most 2000. |

```sh
curl -s -u root:PASSWORD "$NVR/api/v1/logs/alarms?range=24h&type=offline,disk_full"
curl -s -u root:PASSWORD "$NVR/api/v1/logs/operations?action=login_failed,lockout&limit=20"
curl -s -u root:PASSWORD -OJ "$NVR/api/v1/logs/operations/export?format=csv&range=7d"
curl -s -u root:PASSWORD "$NVR/api/v1/logs/system?source=kernel&level=warning&lines=50"
```

## Discovery

vigild finds cameras on its network, changes their addresses and adds them
to channels, over four protocols:

| | NETIP (Xiongmai, OpenIPC majestic) | ONVIF | DHIP (Dahua and its OEMs) |
|---|---|---|---|
| Found by | search (msgid 1530) to UDP 34569, by broadcast; the answer comes by broadcast to 34569 | WS-Discovery Probe for `NetworkVideoTransmitter` to 239.255.255.250:3702; the answer comes back to the asker | `DHDiscover.search` to 239.255.255.251:37810 and by broadcast; the answer comes back to the asker |
| Address changed by | the broadcast set (msgid 1532, the MAC and the sofia hash of the password; no connection, so a device on another subnet can be moved into this one); if it does not answer, a login on TCP 34567 and `ConfigSet` of `NetWork.NetCommon` | `SetNetworkDefaultGateway` and `SetNetworkInterfaces` (static address), `SystemReboot` when the device asks for it; WS-Security digest, HTTP Digest on a 401 | RPC2 over HTTP: `global.login` (Default encryption), `configManager.setConfig` of `Network` |
| Added as | `protocol: netip`, port 34567, `channel: 0`; the sub-stream is derived | `protocol: rtsp`, `path` and `sub_path` from `GetStreamUri` of the first two profiles (`GetProfiles`; the second only on the same host and port), `onvif_port` and `onvif_path` its device service | `protocol: rtsp`, port 554, `path: /cam/realmonitor?channel=1&subtype=0`, `sub_path` `subtype=1`; with `discovery.dahua_native` `protocol: dahua`, `channel: 0` (Dahua's own protocol, on the TCP port the search answer gives; the sub-stream derived) |

and SADP, Hikvision's (cameras, NVRs, DVRs and its OEMs):

| | SADP (Hikvision) |
|---|---|
| Found by | an XML `Probe` (`<Types>inquiry</Types>`) to 239.255.255.250:37020; the `ProbeMatch` comes back to the group, which vigild joins on every interface |
| Address changed by | not changed: SADP's change needs the device's password in a form only Hikvision's tool makes, and vigil changes no Hikvision setting |
| Added as | `protocol: hikvision`, port 554, `channel: 0` (`/Streaming/Channels/101`, the sub-stream `102` derived), `snapshot_port` the device's HTTP port when it is not 80 (ISAPI). A device that says `Activated` false has no password yet and is not added: it is activated with Hikvision's SADP tool or its own web page |

ONVIF and DHIP changes need a TCP connection to the device, so the device
has to be reachable (on this subnet, or routed); NETIP's broadcast set does
not. A device that answers more than one protocol is one entry (merged by
MAC, else by address). When it can be added more than one way, the camera
comes from NETIP first (both streams without guessing a path), then SADP
(Hikvision's paths are fixed by channel, and its events and PTZ come over
ISAPI), then ONVIF
(the device names its own streams), then DHIP (Dahua's fixed RTSP path, or
its own protocol with `discovery.dahua_native`);
`discovery.prefer` changes the order.

Everything that touches the network is a **job** on discovery's own
thread, one at a time (another request gets `409`): `scan` returns at once
(`202`) with the running job; `ip`, `assign` and `autoadd` wait up to 8 s
and answer `200` with the outcome, or `202` with the job still running.
`GET /api/v1/discovery/job` (or the `job` of `GET /api/v1/discovery`)
follows it:

```json
{ "id": 7, "kind": "ip", "running": false, "dry_run": false, "progress": 100,
  "message": "1 changed, 0 failed",
  "results": [ { "device": "00:12:31:4f:2a:10", "ip": "192.168.1.10", "new_ip": "192.168.0.31",
                 "reprobed": true, "protocol": "netip", "done": true, "ok": true, "message": "changed" } ] }
```

A failed result has `"ok": false`, `error` (`auth`: the device refused the
credentials; `unsupported`; `timeout`; `unreachable`; `protocol`: an answer
that could not be used; `invalid`) and a `message` saying what happened.

**Credentials** (`user`, default `admin`; `password`, default empty) come
in the request, are used for that job and wiped; they are kept only as the
login of a device added to a channel. Answers and the log never show
them (`***` as everywhere else). Each refusal by a device is
counted: after 10 in a minute, requests with credentials get `429` with
`Retry-After` until the oldest is a minute old, and at most 30 such
requests a minute are taken in any case, so the API cannot be used to guess
a camera's password at speed or to lock its account.

### `POST /api/v1/discovery/scan`

```json
{ "protocols": ["netip", "onvif", "dhip", "sadp"], "seconds": 3,
  "interfaces": ["eth0"], "targets": ["10.1.2.3"], "broadcast": true,
  "ports": { "netip": 34569, "onvif": 3702, "dhip": 37810, "sadp": 37020 } }
```

All optional: `protocols` (or `"all"`, the default), `seconds` 1..15
(default 3; the searches go out three times, a second apart),
`interfaces` (default `discovery.interfaces`, or every IPv4 interface that
is up, not loopback), `targets`: addresses also asked by unicast (cameras
on a routed subnet; `discovery.targets` are asked too),
`broadcast: false` asks only those, and `ports` the UDP ports asked (devices
behind port forwarding, test responders). Devices are kept 10 minutes after
they last answered, 64 at most.

Each answer goes into the device list the moment it is parsed, merged by
MAC (else address) with what other protocols said, so `GET
/api/v1/discovery` shows the scan's results while it runs: poll it (every
few hundred milliseconds) while `running` is true. Its `generation` moves
whenever the list changes (a device heard for the first time or telling
something new, a scan starting, one dropped); `job.found` counts the
devices that have answered this scan, `answered` marks them.

### `POST /api/v1/discovery/stop`

Ends the running scan within a fraction of a second and answers its final
state (`200`; `message` "N devices, stopped"); what it found stays. `409`
if no scan runs: other jobs are not stopped (an address change half done
is worse than one not started).

### `GET /api/v1/discovery`

```json
{ "devices": [
    { "device": "00:12:31:4f:2a:10", "ip": "192.168.1.10", "mac": "00:12:31:4f:2a:10",
      "mask": "255.255.255.0", "gateway": "192.168.1.1", "dhcp": null,
      "protocols": ["netip", "onvif"], "vendor": "Xiongmai", "model": "V4.02.R11.00000117", "name": "LocalHost",
      "serial": "abcdef0123456789", "version": "V4.02.R11.00000117.10001.131900.00000", "channels": 1,
      "ports": { "netip": 34567, "http": 80 }, "onvif": "http://192.168.1.10:8899/onvif/device_service",
      "interface": "eth0", "age": 4, "answered": true, "channel": null,
      "urls": { "netip": "netip://192.168.1.10:34567/?ch=0&stream=main" } } ],
  "count": 1, "generation": 12, "running": true,
  "job": { "id": 9, "kind": "scan", "running": true, "progress": 40, "found": 1, ... } }
```

`device` is the key the other requests take (the MAC, else the address).
`vendor`, `model` and `name` (the host name the search answer carries:
NETIP HostName, DHIP MachineName, the ONVIF name scope, SADP DeviceName;
`""` when none) are first of all the preferred answer's: NETIP or DHIP
when the device answered either, else ONVIF or SADP (`discovery.prefer`).
Another protocol's answer fills what that one left empty, and an ONVIF or
DHIP vendor replaces NETIP's `"Xiongmai"` (NETIP names no vendor), but
SADP's fill no gaps in NETIP's or DHIP's and are dropped once one of
them names the device (they may fill ONVIF's): an XM camera that also answers SADP is
`"Xiongmai"` with its own model (or `""`), never a Hikvision `DS-...` one.
NETIP's model is the first 18 bytes of the device's software
version (`Version` in its answer, cut on a character): `V5.00.R02.000529B9` of
`V5.00.R02.000529B9.10010.346732.S.000000`, whose fourth field is XM's
board ID, the one thing in the answer that tells two XM models apart;
`version` keeps the whole string. Without a version (or one of only
spaces) it is `DeviceType`
(`IPC`, `DVR`, `NVR` for 1, 2, 3; text as it is).
A device found by SADP has `"protocols": [..., "sadp"]`, `ports`
`hikvision_sdk` (its SDK port, 8000, which vigil does not use) and `http`,
`activated` (false: no password set yet, not added) and the URL
`hikvision://192.168.1.30:554/?ch=0&stream=main`.
`channel` is the channel whose camera's host is this address, or
`null`. `urls` are what adding it would use, for people, as the status
shows a camera (never a user or password; ONVIF's come from the device
when it is added). `age`: seconds since it last
answered; `answered`: it answered the last scan (the running one, while one
runs). `count` is the number of devices listed, `running` the job's.

### `POST /api/v1/discovery/ip`

One device, `{"device": "00:12:31:4f:2a:10", "ip": "192.168.0.31", "mask":
"255.255.255.0", "gateway": "192.168.0.1", "user": "admin", "password":
"..."}`, or many: `"devices": ["mac1", {"device": "mac2", "ip": "..."}]`
with `"start": "192.168.0.31"` for those without an address: they get the
next free ones from `start` within its subnet, skipping the addresses of
known devices and cameras, this board's own, and any that answer ARP or
ping. `"dry_run": true` only plans (no credentials needed, nothing is sent
to the devices). Each device is changed over the first protocol it answered
in the order above; a refused password is not tried on another protocol.
An address given for one device is set whatever answers there, one a channel
has included; when another device answers there, the result says so. After a
change the device is looked for at its new address for up to 10 s
(`reprobed`).

### `POST /api/v1/channels/<n>/assign`

`{"device": "...", "user": "admin", "password": "...", "protocol": "onvif",
"name": "Gate", "replace": false}` puts a device found on channel n (the
channels before it, if empty, stay empty). `protocol` (default: the order
above) and `name` are optional. Without a `name`, a camera added over NETIP
(here, by hand below, or by `autoadd`) is named as it names the channel
itself (it is asked for its ChannelTitle; `""` when it does not say, and
the channel then shows the title it gives when it connects); any other,
the device's name. A channel with a camera is refused unless `replace`; a
device whose first channel is already on a channel is refused.

A device with several channels -- an NVR's or encoder's inputs, a
multi-sensor camera's pictures -- brings all of them: its first on channel n,
each other on the next empty channel, so every one is recorded. Its channels
are the most its search answers say (NETIP's `ChannelNum`) or, over ONVIF,
its video sources (each profile's `SourceToken`, in the order they appear; a
device that names none is one channel, though a channel asked for by number
then takes its profiles two at a time). The one result says where they all
went and which were not added, and why; channels already on a channel are
left where they are. A refused login, or a device that stops answering, ends
it; a channel the device no longer has is `nochannel`.

Over ONVIF a camera's `channel` also picks its snapshot, PTZ, detection and
settings profiles, and its events: on a device with several channels each
camera takes only the events whose source names its own channel (its
profiles, video source or their configurations); events naming no channel
(an alarm input) are every camera's.

A camera that discovery does not find (another subnet, a host name, a
plain RTSP camera) is described by hand instead of `device`. Over NETIP or
ONVIF without a `channel`, it brings all of its channels as a device found
does: as many as its NETIP login says (`ChannelNum`) or its ONVIF video
sources, its first on channel n and each other on the next empty one; with
a `channel`, that one alone (an NVR's input picked by hand):

```json
{ "manual": { "protocol": "netip", "address": "192.168.5.20", "port": 34567,
              "user": "admin", "password": "...", "channel": 1 },
  "name": "Gate", "replace": false }
```

| `manual.` | |
|---|---|
| `protocol` | `netip` (Xiongmai XMeye), `onvif`, `dahua_tcp` (Dahua's own protocol), `dahua` (or `dhip`: a Dahua camera's RTSP paths), `hikvision` (or `hik`, `sadp`), `rtsp`, `rtmp`, `rtmps` (a stream an RTMP server plays), `hls` (HTTP Live Streaming, below) |
| `address` | IPv4 address or host name |
| `port` | default 34567, 80, 37777, 554 (`dahua`: the RTSP port), 554 (`hikvision`: the RTSP port; ISAPI on 80), 554, 1935, 443 |
| `user`, `password` | default `admin` (plain RTSP: none) and empty; any characters; not used for `rtmp`, `rtmps` |
| `channel` | the device's video channel, 1-based: an NVR's or DVR's. Without it, a `netip` or `onvif` device brings all of its channels, as a device found does (below); the other protocols take channel 1 |
| `main`, `sub` | `rtsp`, `rtmp`, `rtmps` only: the main and the (optional) sub-stream's paths (`/stream1`, `/live/cam1`); an `rtsp://` (`rtmp://`, `rtmps://`) URL is taken for its path when it is on `address` and `port` and has no user or password (those go in their fields) |
| `transport` | `dahua_tcp` only: `auto` (default), `dhip` or `dvrip`, the camera's `transport` (its login and calls; the video is DVRIP's) |
| `time_sync` | `true`: set the camera's clock to the recorder's (`cameras[].time_sync: on`); default `true`, as for a device found or `autoadd`. Not for `rtsp`, `dahua`, `rtmp`, `rtmps`, `hls`; not read by `devices/test` |
| `events`, `snapshot_source`, `snapshot_port` | the camera's settings of those names (`cameras[]`), for one added; without them the usual ones (`snapshot_source`: `nvr` for `netip`). Not read by `devices/test`, nor by `edit`, which keeps the camera's |

<a id="hls"></a>
`hls` takes the whole address as `main`, as a player does
(`https://host/live/index.m3u8?token=…`), and nothing else: the host, the
port and whether it is `hls` or `hlss` come from it. It is experimental.
Of a playlist of several sizes the largest up to 1920x1080 is the main
stream and the largest up to 640x480 the sub-stream; one of a single size
has no sub-stream, and its main stream is decoded in every tile. Played:
MPEG transport stream segments (H.264 or H.265, AAC), plain or AES-128,
live or a file (which starts again at its end), and a transport stream
without a playlist. Not played, said in the channel's state: fMP4
segments, DRM and SAMPLE-AES, MPEG-2 video; a sound track in a playlist
of its own is left out. The path and query are not in the log or the
status, as they often carry a login.

NETIP gives `protocol: netip`, `channel: N-1` (sub-stream derived),
`dahua_tcp` `protocol: dahua`, `channel: N-1` (sub-stream derived),
`dahua` `protocol: rtsp` with `path` `/cam/realmonitor?channel=N&subtype=0`
and `sub_path` `subtype=1`, `hikvision` `protocol: hikvision`,
`channel: N-1` (sub-stream derived), ONVIF `protocol: rtsp` with the paths the
device names for its channel's two profiles (GetProfiles, GetStreamUri,
at the time of the request; any credentials in them replaced by the
login) and its device service as `onvif_port`/`onvif_path`, RTSP the
paths given; each with the host, port, user and password given. The
results show where, as the status does (`url`, `sub_url`: no user or
password). A
manual device is not refused for being on another channel already (an NVR's
channels share an address).

### `POST /api/v1/channels/<n>/events`

`{"events": ["motion", "human"]}` reports events of channel n's camera as
if the camera had (any of the status's `events` names): for an alarm
input vigild does not read itself (a script relaying a camera's or a
sensor's alarm), and for trying the tiles' alarm icons and frame
(`display.alarm_icons`, `display.alert_frame`). Without a `state` each is
held 5 s after its last report, so a source repeats it while it lasts;
`"state": "start"` holds it until the same events come with
`"state": "stop"` (a camera's own NETIP or ONVIF report does not end the
API's, nor the other way round). The status's `events`, the WebSocket's
`event` messages and the live view show it meanwhile. The answer is the
events held now, `{"channel": 1, "events": ["motion", "human"]}`. `400`
for an unknown event or state, `404` past the channels. Needs `cameras`.

```sh
while sleep 2; do
  curl -s -u root:PASSWORD -d '{"events": ["motion"]}' $NVR/api/v1/channels/1/events
done
```

## PTZ

A camera that moves (pan, tilt, zoom; its lens's focus and iris;
presets, tours, a home position) is driven over its own protocol, per
camera by `cameras[].ptz`: `auto` (the default) uses NETIP's
`OPPTZControl` for a netip camera, Dahua's `ptz.start` / `ptz.stop`
for a dahua one and ONVIF's PTZ service (with Imaging for focus and
iris) for the others when the camera has one; `netip`, `onvif` or `dahua`
forces one (`netip` on an RTSP camera: NETIP on port 34567 of its host;
`dahua`: Dahua's protocol on 37777); `off`, none. The camera is asked what it can do the
first time anyone looks (the screen's PTZ panel, a `GET` here). Commands
go out from a thread of the channel's own, so a request only queues them
and is answered at once. Both need the `ptz` permission. The camera's
user and password are its login; nothing here shows them.

### `GET /api/v1/channels/<n>/ptz`

```json
{ "channel": 1, "state": "ready", "backend": "netip",
  "capabilities": ["pan_tilt", "zoom", "focus", "iris", "presets", "tours"],
  "presets": [ { "id": "1", "name": "Gate" }, { "id": "5", "name": "Road" } ],
  "tours": 8, "moving": false, "error": "" }
```

`state`: `off` (no camera, disabled, `ptz: off`, or a `capture:` input),
`probing` (being asked), `ready`, `none` (the camera has no PTZ: a NETIP
camera answering `Ret 118` or `607`, an ONVIF one without a PTZ service),
`error` (it could not be reached, or refused the login; `error` says why,
and it is asked again a few seconds later). `capabilities`: what of
`pan_tilt`, `zoom`, `focus`, `focus_auto`, `iris`, `presets`, `tours`,
`home` it can do. `error` is also the last command's failure. `?wait=MS`
(up to 10000) waits that long for a camera being asked.

### `POST /api/v1/channels/<n>/ptz`

One of:

| Body | Does |
|---|---|
| `{"move": {"pan": -1..1, "tilt": -1..1, "zoom": -1..1}}` | A continuous move: pan + right, tilt + up, zoom + in; the size is the speed (NETIP: Step 1..8, one direction of eight, then zoom, at a time). |
| `{"stop": true}` | Stop whatever moves. |
| `{"focus": -1..1}`, `{"focus": "auto"}` | Focus + far, - near; or the camera's own focus. |
| `{"iris": -1..1}` | Iris + open, - close. |
| `{"preset": {"goto": ID}}` | Go to a preset. |
| `{"preset": {"set": ID or null, "name": "Gate"}}` | Store the position now as preset ID (null: a new one; NETIP: the lowest free number 1..255). |
| `{"preset": {"rename": ID, "name": "Lane"}}` | A new name (kept by vigild: the camera's position is not touched). |
| `{"preset": {"remove": ID}}` | Delete a preset. |
| `{"home": true}` | The home position. |
| `{"tour": {"start": N}}`, `{"tour": {"stop": N}}` | A tour (patrol) the camera has, 1..`tours`. |

**A move ends on its own**: it lasts `timeout` milliseconds (100..10000,
in `move` or beside it; default 1000) and is stopped then, unless the same
or another move or a stop comes first. A client holding a button repeats
the move (every few hundred milliseconds) and sends a stop on release; a
client that goes away leaves nothing moving. A stop the camera does not
take is sent three times, then the control connection is dropped (majestic
ends a move when its client hangs up); `vigild` stopping, or the camera's
address or login changing, stops a move first.

The answer is `202` with the state as `GET` gives it (the command is queued;
a failure shows in `error` afterwards, and on the screen). `400` a bad
body (an unknown member, a value out of range, two of `move`, `stop`,
`focus`, `iris` at once, two preset operations), `404` no such channel,
`409` no PTZ on the channel or not something it can do (`home` and
`focus: "auto"` on NETIP), `503` too many commands waiting.

```sh
# pan left at half speed for 2 s, then the preset named Gate
curl -s -u root:PASSWORD -d '{"move": {"pan": -0.5}, "timeout": 2000}' $NVR/api/v1/channels/1/ptz
curl -s -u root:PASSWORD -d '{"preset": {"goto": 1}}' $NVR/api/v1/channels/1/ptz
```

**Presets** are ids: a NETIP or Dahua camera's are numbers (`"1"` ..
`"255"`), an ONVIF camera's its own tokens (often `"1"`, `"Preset_1"`). XM cameras keep
no names and list nothing, so vigild keeps the list of what was stored
through it, with the names, in `vigil.ptz.json` beside the configuration
file (`/etc/vigil.ptz.json`), per camera (address, port and channel of an
NVR), with no password; a rename is kept there too for an ONVIF camera,
over the name the camera gives.

**NETIP** (XM cameras and NVRs, majestic with `netip`): message 1400 on a
connection of its own, logged in with the camera's user and password,
`{"Command": "DirectionLeft", "Parameter": {"Channel": 0, "Preset":
65535, "Step": 5, "Tour": 0, ...}}` to start and the same with `"Preset":
-1` to stop; `ZoomTile`/`ZoomWide`, `FocusNear`/`FocusFar`,
`IrisLarge`/`IrisSmall`, `SetPreset`/`GotoPreset`/`ClearPreset`,
`StartTour`/`StopTour`. There is no home position or automatic focus.

**Dahua** (`src/core/ptz_dahua.c`): JSON-RPC over Dahua's protocol on a
connection of its own (TCP 37777), logged in with the camera's user and
password: `ptz.factory.instance {"channel": N}` (on the devices that have
it; the calls then carry the instance), `ptz.getCurrentProtocolCaps`
(`Pan`, `Tile`, `Zoom`, `Focus`, `Iris`, `Preset`, `Tour`), the camera's
presets with their names (`ptz.getPresets`), and `ptz.start` /
`ptz.stop` `{"channel": N, "code": "Left", "arg1": 0, "arg2": 5, "arg3":
0}`: `Up`, `Down`, `Left`, `Right`, `LeftUp`, `RightUp`, `LeftDown`,
`RightDown` (speed 1..8 in `arg2`, a diagonal's in `arg1` too),
`ZoomTele`/`ZoomWide`, `FocusNear`/`FocusFar`, `IrisLarge`/`IrisSmall`;
`GotoPreset`/`SetPreset`/`ClearPreset` (`arg2` the number, 1..255),
`StartTour`/`StopTour` (`arg1` the number; not confirmed on a camera). A
preset renamed here is kept in `vigil.ptz.json` over the camera's name.

**ONVIF**: the device service at `cameras[].onvif_port` and `onvif_path`,
else the address discovery heard, else `http://<host>/onvif/device_service`
on port 80 and 8899 (as for the camera's events), logged in with the
camera's user and password (WS-UsernameToken in the camera's clock, HTTP Digest when it asks).
`GetCapabilities` (or `GetServices`) for the Media, PTZ and Imaging
services; `GetProfiles`: the first profile with a PTZ configuration (the
main stream's), its video source and node; `GetNode`: continuous pan/tilt
and zoom, presets, home, preset tours. A move is `ContinuousMove` (`PanTilt
x, y`, `Zoom x`) with `Timeout PT2S`, sent again every second while it
lasts so the camera ends it by itself if vigild goes quiet (a camera that
refuses the Timeout gets none), and `Stop`; focus is the Imaging service's
`Move` (`Continuous Speed`) and `Stop`, automatic focus `SetImagingSettings`
`AutoFocusMode AUTO`; presets `GetPresets`, `GotoPreset`, `SetPreset`,
`RemovePreset`; `GotoHomePosition`; tours `GetPresetTours` and
`OperatePresetTour` (tour N is the camera's Nth). ONVIF has no continuous
iris move, so there is no iris.

### `POST /api/v1/channels/<n>/edit`

`{"manual": {...} | null, "name": "Gate"}`: channel n's camera edited as
the Channels screen's Edit window does: the address and login from
`manual` (as `assign`'s; `null` keeps them), its name, and every other
setting of the camera kept (enabled, events, the ONVIF service, audio,
PTZ, talk, recording...). In `manual`, a `password` of `"***"`, or none,
keeps the camera's stored password, whatever else changed (its address,
port, protocol, user): the channel's camera edited, as `PUT` keeps it
([Camera passwords](#camera-passwords)); `""` means no password. In
`POST /api/v1/devices/test`, `"stored": n` with `"password": "***"` (or
none) stands for channel n's stored password, at whatever address the
test is for, as the edit saved takes it there: an Edit window's Test of a
new IP needs no password typed. A job, as `assign`. Needs `cameras`.

### `/api/v1/discovery/preview`

`POST {"device", "user", "password"}`: the picture of a device found, with
the login `assign` would use (NETIP's snapshot, else ONVIF's, Dahua's or
Hikvision's), fetched again every half second until `DELETE` or another
preview starts (one at a time, shared with the screen's Preview). `202`
and the state; `400` without `device`, `409` with why (the device is no
longer listed), `429` like the other requests with credentials. `GET`:
`{"state": "off" | "waiting" | "live" | "failed", "how", "message",
"pictures", "generation"}` (`generation` moves with each picture); `GET
/api/v1/discovery/preview.jpg`: the newest, as the device sent it, `404`
before one. A preview that gave up stays `failed` with its `message` until
the next start or `DELETE`. One the API started ends 15 s after its last
`GET` (a page left without closing its window); one started on the screen
since is not ended. Needs `cameras`.

### `/api/v1/channels/<n>/diag`

`POST`: channel n's link to its camera probed once a second (ICMP echo,
else the time a TCP connection to its port takes), one link at a time,
shared with the screen's Diag; `409` without a network camera there.
`GET`: `{"running", "method", "note", "target", "error", "sent", "lost",
"loss_percent", "min_ms", "avg_ms", "max_ms", "jitter_ms", "rtt_ms":
[the last 120, oldest first, null lost], "generation"}`. `DELETE` stops;
a probe the API started also ends 15 s after its last `GET`.
Needs `cameras`.

### `POST /api/v1/devices/test`

The same description as `manual` above, as the body. The job connects as
a channel would (NETIP login and stream, RTSP DESCRIBE/SETUP/PLAY; ONVIF
first asks for the stream URIs) and waits up to 6 s for the first
keyframe. Its one result:

```json
{ "device": "192.168.5.20", "ip": "192.168.5.20", "protocol": "netip",
  "url": "netip://192.168.5.20:34567/?ch=0&stream=main",
  "codec": "H.264", "width": 1920, "height": 1080, "done": true, "ok": true,
  "message": "H.264 1920x1080" }
```

or `"ok": false` with `error`: `auth` (the device refused the user or the
password), `unreachable` (nothing answers: offline), `codec` (neither
H.264 nor H.265), `unsupported` (for ONVIF, "not an ONVIF device": a web
server, but no SOAP), `timeout` (connected, no video), `invalid` (not an
address or host name, a path vigil cannot send, a field too long), `protocol`; `message` has the
device's words. The classification is the tiles' (`status` in
`GET /api/v1/status`). A test is a job like the others, and its refused
passwords count against the limit.

### `POST /api/v1/discovery/autoadd`

`{"user": "admin", "password": "..."}`: every channel of every device found
that is not on a channel yet goes to the next empty channel, in address
order, with these credentials -- all of an NVR's, a DVR's or a multi-sensor
camera's channels, as `assign` adds them, and the ones still missing of a
device already on a channel. The configuration is saved once, at the end;
one result per device says where its channels went.

### `POST /api/v1/discovery/password`

`{"devices": ["MAC or address", ...], "protocol": "auto", "user": "admin",
"password": "the one now", "new_password": "..."}`: the user's password
on each device, over `protocol`: `netip` (ModifyPassword, 1488), `dhip`
(Dahua RPC2 `userManager.modifyPassword`), `onvif` (SetUser, the user's
level kept), or `auto` (the first of those the device answered, in
`discovery.prefer`'s order). A wrong password now is refused (`error`
`auth`) and no other protocol is tried. A channel whose camera is that
device with that user takes the new password too (sealed in the file
like every password); the result's `message` says which ("set; channel
3 uses it now"). Neither password is logged or answered back. Hikvision's
own (ISAPI) and SADP activation are not done yet: a Hikvision device's
ONVIF password is its ONVIF user's, not its admin's. Permission:
`cameras`.

## UTC control and picture (analog inputs)

An analog camera on a DVR board's input (`capture:N`) can be driven up
its coax cable ("UTC"): its own OSD menu, its lens and head, where the
board's decoder chip has a coax transmitter (the NVP6134C,
[afe.md](afe.md#coax-the-cameras-controls)); and its picture can be
adjusted in the decoder chip itself (brightness, contrast...). The
channel's `caps` in `/api/v1/status` say which: `coax`, `picture`, and
`signal` where the kind of signal its camera sends can be chosen. The
commands run one at a time on vigild's worker (a quarter of a second each
on the chip); a request queues and answers at once.

### `GET /api/v1/channels/<n>/coax`

```json
{"channel": 1, "input": 1,
 "commands": ["stop", "menu", "up", "down", "left", "right", "enter", "zoom_tele", "zoom_wide",
              "focus_near", "focus_far", "iris_open", "iris_close", "preset1", "preset2", "preset3"],
 "protocol": "auto",
 "last": {"cmd": "menu", "state": "sent", "seq": 1, "time_ms": 1796205116278, "protocol": "acp16"}}
```

`commands` are those the input takes now: with the format its camera
sends and the protocol (`cameras[].coax_protocol`: `auto`, the format's;
`pelco` for CVBS, `acp16` and `acp8` for AHD 720P, `acp8` for AHD 1080P
and 3M, `tvi`, `cvi`); none without a signal or for a format without coax
(AHD 720P50/60, 4M, 5M). `last`: the last command asked for on this
channel, `queued`, `sent` (the chip sent it: whether the camera listened
cannot be told), `refused` or `failed`, with the protocol it went out in.
404: not an analog input, or no chip with coax for it. Permission: `ptz`.

### `POST /api/v1/channels/<n>/coax`

`{"cmd": "menu"}`: one of `stop`, `menu`, `menu_close` (CVI only),
`up`, `down`, `left`, `right`, `enter`, `zoom_tele`, `zoom_wide`,
`focus_near`, `focus_far`, `iris_open`, `iris_close`, `preset1`..`preset3`
(the Pelco protocols). 202 with the state above (`last.state` `queued`);
400 an unknown command or member; 409 a command the input does not take
now; 503 the queue is full (16). A move is the command's own (a few
fields of the video): `stop` ends one that goes on. Permission: `ptz`.

### `GET`, `PUT /api/v1/channels/<n>/picture`

```json
{"channel": 1, "input": 1, "default": 50, "brightness": 50, "contrast": 50, "saturation": 50,
 "hue": 50, "sharpness": 50, "u_gain": 50, "v_gain": 50}
```

Each 0..100, 50 being the value the format's set-up writes (the chip's
own look for that camera format). `PUT` takes any of them (others kept),
saves them in `cameras[n-1]` (`brightness` ... `v_gain`, settings edited
here and on the live view's Color panel, not on the camera form) and the
main thread applies them; the chip keeps them over a format change. 400
a value out of range or an unknown member; 404 not an analog input with
picture adjustments; 409 no camera on the channel. Permission: `cameras`.

### `GET`, `PUT /api/v1/channels/<n>/signal`

```json
{"channel": 3, "input": 3, "signal": "auto", "now": "ahd", "offered": ["ahd", "tvi", "cvi"]}
```

The kind of signal the input's decoder chip is set to: AHD, HD-CVI,
HD-TVI or CVBS, each input on its own (`cameras[].signal`). The Mode's
size is the most an input takes, not the one it must send.

- **Each input its own camera's format** (NA51068 boards: the decoder's
  ports in mixed slots, the capture following each input's picture), as
  the stock firmware and any DVR: whatever a camera sends is shown, up
  to the Mode's size, with no Mode switch. In an 8x1080N Mode a CVBS
  camera is captured at 960x576 interlaced, a 720P one whole at
  1280x720, a 1080P one at 960x1080, on any input, the kinds mixed; a
  camera larger than its slot carries (a 5M20 in 1080N) gets the Mode's
  class in its kind and is logged. `offered` is every kind the input's
  slot carries (in an HD Mode: AHD, CVI, TVI and CVBS).
- **Elsewhere** (the Hi3521A / Hi3520DV300, the Hi3521DV100, and a D1,
  960H or 1080P Mode, whose ports have no slots), each input takes the
  Mode's class in its kind: where the chip halves a port's slots one by
  one (the NVP6134 on a Hi3520DV300) a smaller camera is shown whole
  beside the Mode's (a 720P one in a 1080N Mode), as the stock
  firmwares do; `offered` is AHD, CVI and TVI in a 720P, 1080N or 1080P
  Mode, CVBS in a D1 or 960H one (a CVBS camera in an HD Mode, or the
  reverse, needs another Mode there).

`signal` is the one asked for: `auto` (the default) sets the input to
what the chip detects on it, at the Mode's start and again when a camera
of another kind is plugged in (seen twice in a row, a second apart); a
kind named keeps the input at it. `now` is the kind in force (`""` not
set up, or waiting for a camera in the chip's no-video mode). `PUT
{"signal": "cvi"}` saves it and the main thread applies it (the chip sets
the input up again: its picture adjustments and coax protocol follow; on
NA51068 the input's capture, live view and encoder follow its new
picture, and its stream restarts at the new size); a kind not offered is
saved too and kept for a Mode that carries it, the input staying as it
is meanwhile. 400 an unknown kind; 404 not an analog input whose chip
can choose; 409 no camera on the channel. Permission: `cameras`. Where it
is in force so far: NA51068 (`novatek`) and Hi3521A / Hi3520DV300
boards (`hi3521a`); hi3520dv200 keeps the kind most of its cameras send.

## Talk

Someone's voice to a camera's speaker (two-way audio; the camera's own
sound keeps coming meanwhile, [architecture](architecture.md#sound)),
over the camera's own protocol, per camera by `cameras[].talk`: `auto`
(the default) uses XM's talk for a netip camera and the RTSP audio
back channel (ONVIF) for an rtsp one; `netip` forces NETIP (on an
RTSP camera: port 34567 of its host), `onvif` the back channel; `off`,
none. What goes to the camera is G.711 at 8 kHz, A-law or µ-law as the
camera says it takes; the voice may come at 8 to 48 kHz and is resampled
(`resample.c`). Each talk is a connection of its own to the camera, beside
the channel's stream. Both endpoints need the `talk` permission (the
`admin` group has it; `user` has not); on the web interface's port they
are the session's, from this host's page only, like the other WebSockets
([web.md](web.md)).

**One talker per camera.** Whoever talks has the channel until they let
go; another is refused and told who talks. A talker that sends nothing for
5 s is ended (a browser gone without closing), and so is one whose camera
hangs up or changes. What was said before letting go still reaches the
camera; the next talker connects once the last one has told the camera to
stop (a camera takes one talker: XM answers another `Ret 503`).

### `GET /api/v1/channels/<n>/talk`

```json
{ "channel": 1, "state": "ready", "supported": true, "backend": "netip", "codec": "G.711A",
  "busy": true, "owner": "admin (web 192.168.1.20)", "talking": true, "since_ms": 4200, "error": "" }
```

`state`: `off` (no camera, disabled, `talk: off`, a `capture:` input:
`supported` false), `unknown` (not asked yet: asking starts now),
`probing`, `ready` (`supported` true, `codec` what it takes), `none` (the
camera has no talk, `error` says why: "the camera has no audio back
channel (551)", "the camera says it has no talk (SystemFunction)", "the
camera's back channel is MPEG4-GENERIC/16000/1, not G.711 at 8 kHz"),
`error` (it could not be reached or refused the login; asked again 10 s
later). `supported` is null until known. `busy`, `owner`, `talking`,
`since_ms`: who talks now (`owner`: the user, and where from: `web`, `api`,
`screen`, with the address). `?wait=MS` (up to 10000) waits for a camera
being asked.

### WebSocket `/api/v1/channels/<n>/audio`

The camera's sound (its main stream's) to the client, as it comes, from
the first frame (it does not wait for the pictures' keyframe). Text
messages say what comes: `{"state":"audio","codec":"pcma"|"pcmu"|"aac"|"opus",
"rate":8000,"channels":1,"config":"<hex>"}` (AAC: its
AudioSpecificConfig), again whenever it changes; no frame comes in a
format not said first. `{"state":"none"}` after 3 s with no sound, at
the start or since the last frame (it may still come). Each frame is one
binary message: G.711 bytes, one AAC access unit (no ADTS), one Opus
packet. Frames a slow client cannot take are dropped (64 KiB queued at
most), and the next is preceded by `{"state":"gap"}`: what the client
had queued is stale. Up to 4 at once on both servers together (`503`
past them; each holds a server worker while open). Permission: `live`;
from this host's page only. On port 80 it runs as the session's user
and closes when that session ends; on the API's port it is as every
`/api/v1` call (with `api.auth` off, open).

### WebSocket `/api/v1/channels/<n>/talk`

Opening it takes the channel; closing it lets go. From the client,
binary messages of 16-bit mono PCM, little-endian, after a 4-byte header:

| Bytes | |
|---|---|
| 0-1 | the sample rate, u16 little-endian: 8000 to 48000 |
| 2-3 | 0 |
| 4- | the samples, `int16` little-endian; 20 to 100 ms a message is usual (at most 200 ms at 48 kHz) |

A message that is not this ends the talk. From vigild, text:

| | |
|---|---|
| `{"state": "connecting", "backend": "netip"}` | First: the channel is yours; vigild connects to the camera (what you send meanwhile is kept, up to 600 ms). |
| `{"state": "talking", "backend", "codec": "G.711A"}` | The camera takes it. |
| `{"state": "ended", "error": "..."}` | The camera hung up or failed, the talker went quiet, logged out, or the camera changed; then the WebSocket closes. |
| `{"state": "refused", "error": "someone else is talking to this camera", "owner": "admin (web 10.0.0.5)"}` | Busy, or no talk ("this camera has no talk: ..."); then it closes. |

The state is said with the next message after it changes. Before the
upgrade: `403` without the `talk` permission or from another site's page,
`404` no such channel, `503` four talk WebSockets already open (each holds
one of the server's threads). The voice is paced out to the camera a
frame every 20 ms (NETIP: two to a 40 ms message) whatever the network did
to it on the way; a talker whose clock runs fast loses its oldest sound
past 600 ms queued, one that stalls is picked up again from its next
message.

A client sends one message per block, at the pace of the voice:
`tests/talk_test.py`'s `Talker` (the Python standard library only) is
one, and the web interface's live view another ([web.md](web.md#talk)).

**NETIP** (XM cameras, majestic with talk): on a connection of its own,
logged in with the camera's user and password, `SystemFunction` (1360) is
asked whether `PreviewFunction.Talk` is on and `TalkAudioFormat` (1360)
which codec (A-law unless only µ-law is listed); then `OPTalk` Claim
(1434) and Start (1430), each answered `Ret 100`:

```json
{"Name": "OPTalk", "OPTalk": {"Action": "Claim", "AudioFormat": {"EncodeType": "G711_ALAW"}}, "SessionID": "0x0000001A"}
```

and the voice as 1432 messages, each an XM audio frame: `00 00 01 FA`, the
codec byte (14 G.711A, 10 G.711U), the rate byte (2: 8000), the length
(u16 LE, 320), then 320 bytes (40 ms); `"Action": "Stop"` (1430) at the
end. That is the one-connection form go2rtc's dvrip client uses; XM's
protocol document (python-dvr `doc/`, 4.11) puts the claim on a second
connection carrying the first one's session id, which XM devices take too.
What the camera sends back on it (its microphone, 1433) is read and
dropped.

**ONVIF back channel** (ONVIF Streaming Specification 5.3): an RTSP session
of its own to the camera's main stream: `DESCRIBE` with `Require:
www.onvif.org/ver20/backchannel`, answered with an SDP whose back channel
is an audio track marked `a=sendonly` (or `551 Option not supported`: no
back channel); its first PCMU or PCMA format at 8 kHz is taken, that track
alone set up on interleaved channels 0-1 and played (each request with the
`Require` header), and RTP sent on it (20 ms, 160 bytes a packet, a random
SSRC, sequence and timestamp start, the marker on the first); `OPTIONS`
keeps the session alive; `TEARDOWN` ends it. AAC or Opus back channels are
not used (`none`, saying what the camera offers).
## Detection

The recorder runs no detector of its own (a dual Cortex-A7 without an NPU):
the cameras detect motion, people, faces, vehicles, a line crossed and a
field entered on their own SoCs, and their events come in already ([Camera
events](#camera-events)). What vigild does is read and change how each
camera is set to detect, in the camera's own protocol, chosen as its
events are (`cameras[].events`: `netip`, `onvif`; `auto`: NETIP for a
netip camera, Dahua's own for a dahua one, ISAPI for a hikvision one, ONVIF
for an rtsp one):

- **NETIP** (Xiongmai's configuration, ConfigGet 1042 / ConfigSet 1040):
  `Detect.MotionDetect` (`Enable`, `Level` 1..6, `Region`: a 32-bit mask
  per row, 22 columns x 18 rows honoured), `Detect.HumanDetection`
  (`Enable`, `Sensitivity`, `PedRule`: line and area rules sharing the
  slots), `Detect.FaceDetection`, `Detect.CarShapeDetection`; `SystemFunction`
  (1360) `AlarmFunction` says which exist. What the camera does itself on
  motion is `Detect.MotionDetect`'s `EventHandler` (`VoiceEnable`,
  `VoiceType`, `VoiceTipInterval`, `TipEnable`), offered where
  `SystemFunction` says it can (`SupportAlarmVoiceTips`,
  `SupportAlarmVoiceTipInterval`, `SupportAlarmLinkLight`), its sounds in
  `Ability.VoiceTipType`; the traces are `Detect.HumanDetection`'s
  `ShowTrack`. Each object is written back
  whole, as it was read, with only these fields changed.
- **ONVIF** (the Analytics service): `GetSupportedRules`,
  `GetAnalyticsModules` (the `tt:CellMotionEngine`'s `Sensitivity` and
  `CellLayout`), `GetRules` (`tt:CellMotionDetector`'s `ActiveCells`,
  `tt:LineDetector`'s `Segments`, `tt:FieldDetector`'s `Field`);
  `ModifyAnalyticsModules`, `ModifyRules`, `CreateRules`, `DeleteRules`.
  Which kinds are on is which rules there are (a line crossed while a line
  is drawn); a vendor's people or vehicle rule shows as supported, not set
  here.

A camera is changed only by a `PUT` (or the screen's
Save), never by vigild on its own. Every write is read back and
compared: `verified: false` with `mismatch` when the camera answered OK
and kept its own values (XM's ONVIF does: its `ModifyRules` and
`CreateRules` change nothing). Reading or writing takes a few seconds; the
request waits for it. Permission `cameras`.

### `GET /api/v1/channels/<n>/detection`

```json
{"channel": 1, "state": "ready", "backend": "netip", "error": "",
 "supported": ["motion", "human", "line_crossing", "intrusion"],
 "editable": {"enabled": ["motion", "human", "line_crossing", "intrusion"],
              "sensitivity": {"motion": 20, "human": 50},
              "motion_region": {"columns": 22, "rows": 18},
              "lines": 4, "line_direction": true, "fields": 4, "field_points": 8,
              "lines_and_fields": 4,
              "alarm": {"siren": true, "sounds": [{"id": 520, "name": "Please leave"}],
                        "repeat": 3600, "light": true},
              "traces": true},
 "settings": {"enabled": ["motion", "line_crossing"],
              "sensitivity": {"motion": 40, "human": 50},
              "motion_region": ["1111111111111111111111", "..."],
              "lines": [{"a": [0.1, 0.75], "b": [0.9, 0.75], "direction": "both"}],
              "fields": [[[0.2, 0.2], [0.8, 0.2], [0.8, 0.8], [0.2, 0.8]]],
              "alarm": {"siren": false, "sound": 520, "repeat": 0, "light": false},
              "traces": false}}
```

`state`: `ready`; `none` (the camera has no detection to set this way:
`error` says why); `error` (unreachable, refused); `off` (no camera, or it
is disabled). `editable` is what can be changed here: the kinds that can
be switched, the sensitivities with the camera's step on 0..100 (XM's
motion `Level` 1..6 is 0, 20, .. 100), the motion grid, how many lines and
fields (`lines_and_fields`: together at most, when they share the
camera's rules), whether a line's direction can be set. Points are `[x,
y]` from the picture's top left, 0..1; a row of `motion_region` is a
column per character, `1` watched. A line's `direction`: `both`, `a_to_b`
(crossing from its left to its right as seen walking from `a` to `b`),
`b_to_a`. `alarm`: what the camera does itself on motion: sounds its siren
(`sound`: which, of `sounds`; `repeat`: how often, in seconds, up to
`editable`'s, 0 there when it cannot be set) and lights its lamp; `traces`:
it draws the targets' traces on its picture. Only those the camera has.
`?cached=1`: what was read last, without asking the camera.

### `PUT /api/v1/channels/<n>/detection`

`{"settings": {...}}` (or the settings object itself), the keys of `GET`'s
`settings`; what it leaves out stays as the camera has it. The camera is
read first, the settings checked against what it can do (`400` with the
reason, nothing sent: too many lines, a field of fewer than 3 points, a
region of the wrong shape), written, and read back: `200` with the
camera's state after it, `verified` and `mismatch`. `409` for a camera
without detection settings, `502` when it cannot be read or refuses them,
`404` for an empty channel.

```sh
# motion on the top half only, a little more sensitive
curl -u root:pw -X PUT http://nvr:8080/api/v1/channels/1/detection -d '{"settings": {
  "sensitivity": {"motion": 60},
  "motion_region": ["1111111111111111111111", "... 9 rows of 1s, then 9 of 0s ..."]}}'
```

### `GET /api/v1/ai/events` and `GET /api/v1/ai/stats`

The detections found again, for the AI page's Event search and Activity
(permission `playback`). The store's event log (`GET /api/v1/record/events`,
[Recordings](#recordings)) is the source; the alarm log adds what the store
has not (no disk then; one the store has, the same camera and kind within
2 s, is not counted twice); a picture of the snapshot directory taken
within 30 s of the start, of the same camera and kind
(its Snapshot week's event rows), is the event's. Only the cameras' kinds
(`motion` .. `other`, `animal`, `loitering`, and `plate`: a licence plate
read, its `plate` in the answer), not the recorder's own alarms.

| Query | |
|---|---|
| `from`, `to` | Unix times: events that began in the range (required). |
| `camera` | a channel; none: every camera. |
| `type` | Kinds, `human,vehicle`; none: every kind. |
| `limit`, `order` | `/ai/events` only: 1..5000 (default 500); `desc` (default) or `asc`. |
| `feed` | `/ai/events` only. `1`: only what the live view's AI Events bar may show (`ai_feed`'s cameras and kinds), and those settings in the answer: `"feed": {"cameras", "kinds", "repeat_s"}`. |
| `bucket` | `/ai/stats` only: `hour` or `day` (default; from local midnight). At most 96 buckets: a longer range is cut. |
| `area` | `x,y,w,h`, fractions of the picture from its top left: only the events with a detection's box that overlaps it ([recording.md](recording.md#detection-boxes-and-activity-grids)); the alarm log's events, and the store's without a box, are left out. |

`/ai/events`: `{"total", "events": [{"time", "duration", "camera", "type",
"recorded", "source": "store" | "alarm_log", "snapshot", "plate", "image",
"pictures", "box_count", "boxes"}]}` (`snapshot`: the file's name, `GET /api/v1/snapshots/<file>`, or with no recording disk a picture
in memory under such a name;
`boxes`: the first four of its detections' boxes, `[x, y, w, h]` fractions,
`box_count` how many there were, given with an `area` or one `camera`;
`image` and `pictures`: the pictures the camera sent with it, below). `/ai/stats`: `{"bucket",
"from", "to", "events", "totals": {"motion": 12, ...}, "people" (human and
face), "vehicles", "plates", "buckets": [{"start", "counts"}], "hours": [24
counts, by the local hour of the day the events began in, over the whole
range: the Activity page's line crossings per hour], "cameras": [{"camera",
"counts"}]}`. Counted a local day at a time; a day that ended five minutes
ago or more is counted once, every camera and kind, and kept in RAM (40
days), so asking again, or for one camera, reads the disk only for today.
A client that wants to show how far a long range is asks a day at a time
(the web's Activity does).

### `GET /api/v1/ai/heatmap`

A camera's activity grid ([recording.md](recording.md#activity-grids)) over
a range (permission `playback`): `camera` (required), `from`, `to` (Unix
times; the hours that overlap them, at most 400 days), `kind` `motion`,
`people`, `vehicles` or `all` (default, their sum). `{"camera", "from",
"to", "kind", "w": 32, "h": 18, "kept", "max", "cells": [576 numbers, row
by row from the top left]}`: each cell the seconds something of that kind
was there; `kept` false when there is no recording disk: the grids are
kept with the recordings, none is gathered without one, and the cells are
all 0.

### `GET /api/v1/ai/summary` and `GET /api/v1/ai/thumb`

A camera's day at a glance, the AI page's Day summary (permission
`playback`; [recording.md](recording.md#day-summary-pictures)): `camera`
(required, one), `from`, `to` (Unix times, at most two days), `gap` (s,
0..3600, default 60: repeats of one thing in one spot this close are one
tile; 0 every event a tile), `offset`, `limit` (1..200, default 48).
`{"total" (tiles), "events" (they were made of), "partial" (a busy day:
its first 6000 events, or 1000 tiles), "tiles": [{"time", "last" (its last
event's end), "camera", "type" (`human`, `face`, `vehicle`, `plate`,
`animal`, `loitering`), "count" (events folded in), "recorded", "plate",
"box" ([x, y, w, h] fractions, where it first was), "box_key" (the same as
8 hex digits, for `/ai/thumb`), "image", "pictures" (the camera's, as
`/ai/events`), "snapshot", "picture_time"}]}`, oldest first. The tiles
of a question are kept 20 s, so paging reads the day once.

`/ai/thumb?camera=&time=&box=`: the recording's picture of that moment
(`time` a tile's `picture_time`), around `box` (`box_key`; none, the whole
picture), 192 x 108 JPEG at most, made the first time and kept on the
recording disk (`vigil-thumbs`); 404 when nothing was recorded then or
there is no recording disk, 503 in a build without it, or when the picture
could not be decoded just now (no decoder free): ask again.

### `POST /api/v1/ai/faces/search`

Faces like one, newest first (permission `playback`;
[detection.md](detection.md#face-search)). The query: `from`, `to` (Unix
times, required), `camera` (one; none every camera), `min` (the cosine
from which two faces are one person, -1..1, default 0.363), `limit`
(1..200, default 100). The body: `{"image": <id>}` (a face event's
picture, `/ai/events`' `image`) or `{"camera", "time_ms"}` of a face
kept, or a JPEG (`Content-Type: image/jpeg`, 8 MiB at most) whose largest
face the platform finds (a baseline JPEG, decoded by the CPU at most
1280 pixels a side). `{"total", "kept", "faces": [{"time", "time_ms",
"camera", "similarity", "image", "pictures"}]}`. 501 where the platform
has no face embedding model (`/ai/recorder`'s `face_search` false, with
`unavailable.face_search` saying why), 404 for a face with no likeness
kept, 422 for a picture with no face or not a JPEG this decodes, 503 for
a kept face without a recording disk; a picture without one is still
looked at, and answers `"kept": false` with no faces (none are kept).

## Camera settings

What a camera does with its picture before it sends it, set in the camera
itself, as a recorder's "camera parameters" pages do: the **image**
(brightness, contrast, saturation, sharpness, hue, day/night: the IR-cut
filter, mirror, flip, WDR and its level), the **encoding** of each stream
(codec, resolution, frame rate, bitrate and its mode, GOP, profile,
quality), the **OSD** (the name the camera draws on its picture, and
whether it and the time are drawn, in which corner), its **light** (white
light, backlight compensation, IR-cut filter) and its **params** (shutter,
gain, noise reduction, white balance, defog and the like; both over NETIP
so far). Each camera offers
some of these, with its own ranges and choices: what it does not offer is
not in the answer and cannot be written.

A camera is asked in the protocol it was added with, and in no other: NETIP
for a netip camera, Dahua's own for a `dahua://` one, ISAPI for a
`hikvision://` one, ONVIF for an rtsp one (for an RTMP or HLS
server only where `onvif_port` or `onvif_path` is set).
What that protocol does not give is not offered, though the camera's ONVIF
may have it: many have it switched off. `backend` names the
protocol, for each part (`netip`, `dahua`, `isapi`, `onvif`).

- **NETIP** (Xiongmai's configuration, ConfigGet 1042 / ConfigSet 1040, the
  camera's `channel` its index): `AVEnc.VideoColor` (the enabled time section's
  `Brightness`, `Contrast`, `Saturation`, `Hue` 0..100 and `Acutance`,
  two 0..15 sharpnesses set alike), `Camera.Param` (`DayNightColor` 0 auto,
  1 colour, 2 black and white, and with two lights 3 smart, 4 white, 5
  infrared; `PictureMirror`, `PictureFlip`; exposure, gain, backlight, slow
  shutter and the rest of light and params), `Camera.WhiteLight` and
  `Camera.ClearFog` where the camera has them,
  `Camera.ParamEx` (`BroadTrends`: `AutoGain` WDR on, `Gain` its level;
  metering, corridor, style, low light; `DayNightSwitch`: `SwitchMode`
  and `KeepDayPeriod`, `"0 07:00:00-18:00:00"`; `AutomaticAdjustment`, the
  switching's sensitivity), `Camera.SpecialNight` and `fVideo.Volume` (the
  speaker's), each where the abilities `Camera` and `SystemFunction` say the
  camera has it, and the day/night modes they name (or the ability
  `CameraDayLightModes` lists; `auto`, `day` and `night` always, also where
  `SupportHideNormalDLMode` asks clients not to show them),
  `Simplify.Encode` (`MainFormat`, `ExtraFormat`: `Compression`,
  `Resolution` by XM's names, `FPS`, `BitRate`, `BitRateControl`, `GOP` in
  seconds, `Quality` 1..6, `VideoEnable`, `AudioEnable`),
  `AVEnc.SmartH264V2` (the smart modes, of a camera whose `SystemFunction`
  has `SmartH264`; `Encode264ability` says which), `AVEnc.VideoWidget` (`ChannelTitle.Name`, the
  title's and the time's `EncodeBlend` and `RelativePos`), and the
  `EncodeCapability` ability (1360) for the resolutions, codecs and power
  each stream offers. `AVEnc.DefinitionCfgTable`, the camera's table of
  bitrates, is never asked for: the question makes some cameras restart.
  Each object is written back whole as it was read, with
  only what changed. XM's encoding has no profile; its GOP is in seconds.
- **ONVIF**: Imaging (`GetImagingSettings`, `GetOptions`,
  `SetImagingSettings` with only what changed; the IR-cut filter `ON` is
  day, `OFF` night), the video source's `Rotate` for mirror and flip
  (180 degrees: both at once, `mirror_and_flip_together`), Media2's video
  encoder configurations and their options when the camera has Media2
  (H.264 and H.265, CBR or VBR, profiles per codec), else Media's (H.264
  only, no bitrate mode), and the OSDs (`GetOSDs`, `GetOSDOptions`,
  `SetOSD`, `CreateOSD`, `DeleteOSD`: hiding the name or the time deletes
  its OSD, showing it creates one; on a camera that names no corners they
  are put there by coordinates; the plain texts after the name are
  `texts`, as many as `GetOSDOptions` allows). The main stream is the first
  profile's encoder, the sub-stream the next profile's other one.

A camera is changed only by a `PUT` (or the screen's
Save), never by vigild on its own. A write sends only what differs
from what the camera has now, and reads it back: `refused` lists what the
camera answered with an error (`"Camera.ParamEx: Ret 605 (feature not
supported)"`, an ONVIF fault's text), `verified` false with `mismatch`
what it answered OK to and kept. After an encoding change the channel's
session of that stream connects again, so the recorder (and the screen)
take the new codec and size at once. Reading or writing takes a few
seconds; the request waits for it. Permission `cameras`.

### `GET /api/v1/channels/<n>/camera`

```json
{"channel": 1, "state": "ready", "error": "",
 "backend": {"image": "netip", "encoding": "netip", "osd": "netip", "light": "netip", "params": "netip",
             "masks": "netip", "roi": "netip", "texts": "onvif"},
 "image": {"brightness": {"value": 50, "min": 0, "max": 100},
           "sharpness": {"value": 12, "min": 0, "max": 15},
           "day_night": {"value": "auto", "options": ["auto", "day", "night"]},
           "mirror": {"value": false}, "flip": {"value": false},
           "wdr": {"value": false}, "wdr_level": {"value": 50, "min": 0, "max": 100}},
 "encoding": {
   "main": {"enabled": {"value": true, "fixed": true}, "audio": {"value": false},
            "codec": {"value": "h265+", "options": ["h264", "h264+", "h265", "h265+", "h265++"]},
            "resolution": {"value": "1920x1080", "options": ["704x576", "1280x720", "1920x1080"],
                           "names": ["D1", "720P", "1080P"]},
            "fps": {"value": 25, "min": 1, "max": 25},
            "bitrate": {"value": 2662, "min": 32, "max": 16384, "unit": "kbit/s"},
            "bitrate_mode": {"value": "vbr", "options": ["cbr", "vbr"]},
            "gop": {"value": 2, "min": 1, "max": 12, "unit": "s"},
            "quality": {"value": 4, "min": 1, "max": 6}},
   "sub": {"...": "the same"},
   "power": 62208000,
   "vbr": {"fps": 25, "h265_pct": 65, "i_frame": 9,
           "rates": {"1920x1080": [1024, 2048, 3072, 4096, 6144, 8192]}}},
 "osd": {"name": {"value": "Gate", "max_length": 31}, "name_shown": {"value": true},
         "name_position": {"value": "bottom_right",
                           "options": ["top_left", "top_right", "bottom_left", "bottom_right"]},
         "time_shown": {"value": true}, "time_position": {"value": "top_left", "options": ["..."]}},
 "light": {"white_light": {"value": "auto", "options": ["auto", "on", "timer", "off"]},
           "white_light_from": {"value": "18:00"}, "white_light_to": {"value": "06:00"},
           "backlight": {"value": "off", "options": ["off", "on", "auto"]},
           "day_night_threshold": {"value": 30, "min": 10, "max": 50}},
 "params": {"exposure": {"value": 0, "options": [0, 20000, 8333, 4000], "unit": "us"},
            "auto_gain": {"value": true}, "gain": {"value": 50, "min": 0, "max": 100},
            "slow_shutter": {"value": "low", "options": ["off", "low", "medium", "high"]}},
 "masks": {"max": 4, "areas": [{"x": 0.1, "y": 0.2, "width": 0.3, "height": 0.25}]},
 "roi": {"max": 4, "level": {"min": 0, "max": 5},
         "areas": [{"x": 0.4, "y": 0.4, "width": 0.2, "height": 0.3, "level": 4}]},
 "texts": {"max": 2, "max_length": 31, "positions": ["top_left", "top_right", "bottom_left", "bottom_right"],
           "lines": [{"text": "Dock 3", "position": "bottom_left"}]}}
```

`state`: `ready`; `none` (the camera has no settings vigil can set:
`error` says why); `error` (unreachable, refused); `off` (no camera, or it
is disabled). Each setting is `{"value"}` with its `min` and `max` (in the
camera's own units), or its `options`; `gop`'s `unit` is `frames`
(ONVIF) or `s` (XM). A resolution is `"WIDTHxHEIGHT"`, or the camera's own
name for one whose size vigil does not know. `profile` (`baseline`,
`main`, `high`) lists what the stream's codec offers. A position the
camera has that is not a corner reads `custom`: kept, not chosen.
`?cached=1`: what was read last, without asking the camera.

Of `encoding`: `enabled` with `fixed` is a stream the camera never
switches off (XM's main one). A codec's `+` and `++` are the camera's
smart modes, listed where it has them. The sub-stream's `resolution` may
have `with_main`: under each main resolution, the sub-stream's that go
with it (all of them under one that is not listed). `power`: the pixels a
second (width x height x `fps`, a D1 counted 720 wide) that the streams
switched on may have together; the highest frame rate follows from it.
`vbr`: in VBR the `quality` (1 the lowest to 6) sets the bitrate, which is
then read only: `rates` of the resolution, `h265_pct` percent of it for
H.265, times `(gop x fps + i_frame) / (gop x vbr.fps + i_frame)`, each step
rounded down.

### `PUT /api/v1/channels/<n>/camera`

The parts to write, each with the settings to change (plain values, the
keys of `GET`'s); what it leaves out stays as the camera has it:

```sh
# night mode, the main stream in H.265 at 2 Mbit/s CBR, the time off
curl -u root:pw -X PUT http://nvr:8080/api/v1/channels/1/camera -d '{
  "image": {"day_night": "night"},
  "encoding": {"main": {"codec": "h265", "bitrate": 2048, "bitrate_mode": "cbr"}},
  "osd": {"time_shown": false}}'
```

The camera is read first and the values checked against what it offers
now: `400` with the reason, nothing sent, for a resolution, codec or
choice it does not offer, a name longer than it takes, an unknown key;
a number outside its range is brought into it, and so are a frame rate
over the camera's `power`, a sub-stream resolution that does not go with a
new main one, and a bitrate in VBR: `adjusted` says which. `200`: the camera's state
after it, with `written` (the parts sent), `refused`, `verified` and
`mismatch`. `409` for a part the camera has none of, `502` when it cannot
be read or refuses everything, `404` for an empty channel.

`?cached=1` writes over what was last read instead (as `GET`'s): for a
page that shows it and sends only what was changed there. Over NETIP that
is one connection: what the body names is put into what the camera has at
that moment, so a setting changed elsewhere since stays, and only what
was written is read back. About a second on a camera that takes three to
be read whole.

`light` and `params` are written the same way: `true` or `false`, a number,
one of the `options` (a shutter time in microseconds, `0` automatic), a time
of day `"HH:MM"`. `light`: `white_light`, `white_light_hours`,
`white_light_from`, `_to`, `_brightness`, `_seconds`, `_sensitivity`,
`backlight`, `over_exposure_guard`, `highlight`, `ir_cut`, `ir_cut_swap`,
`day_night_switch` (`auto`, `day`, `night`, or `timer`: day from `day_from`
to `day_to`), `day_night_sensitivity` (how readily it switches in the
modes `smart`, `white`, `ir` and `plate`), `day_night_threshold` (the same
in the others), `special_night`, `lights` (the light a camera with several
uses in the dark: `infrared`, `white`, `smart`, white once something
moves, or `off`), `wdr_strength` (with `backlight` `wdr`). `params`: `exposure`, `exposure_min`, `_max`,
`_level`, `_sensitivity`, `metering`, `auto_gain`, `gain`, `slow_shutter`,
`auto_iris`, `white_balance`, `anti_flicker`, `noise_day`, `noise_night`,
`defog`, `defog_level`, `stabilise`, `lens_correction`, `low_light`,
`corridor` (`off`, `corridor1`, `mirrored`, `corridor2`), `style`,
`speaker_volume`, `mains` (anti-flicker by the mains' frequency: `off`,
`50hz`, `60hz`), `noise` (day and night alike). `backlight` is `off`, `on`,
`auto`, `highlight` (`highlight` its level) or `wdr`, those the camera has.

A camera on Dahua's own protocol (`dahua://`) is read and written over it
(`backend` `dahua`): the picture, the encoding with the sub-stream's switch
and the sound, the light, the parameters, regions of interest, masks where
it draws them as covers, and its name, the time and texts on the picture. It is
asked in that protocol alone, ONVIF on or not. Its
picture has a profile for the day, the night and in general: the one in
force now, by the camera's own clock, is shown and written. Its
smart codecs are `h264+` and `h265+`; many such cameras take one only by a
restart, which vigild then asks for: `restarting: true`. Not set: the
shutter, and masks on newer cameras, which keep them in a service of their
own.

A Hikvision camera (`hikvision://`) is read and written over ISAPI
(`backend` `isapi`), every part, each setting only where the camera says
what it can be ([hikvision.md](hikvision.md#settings-detection-and-maintenance)).
WDR, backlight and highlight suppression are the one `backlight`: such a
camera refuses most of them together, and vigild switches the others off
first. Where a smart codec needs a restart the camera is restarted
(`restarting: true`), a recorder is not.

`masks` (privacy masks: covered in the camera, before it encodes), `roi`
(regions of interest: encoded better than the rest, `level` the higher the
better) and `texts` (lines drawn on the picture beside the name) are lists,
written whole: `{"masks": {"areas": [...]}}`, `{"texts": {"lines": [...]}}`,
an empty list removing them all. An area is in fractions of the picture
from its top left; one smaller than a hundredth of it is made that, one
over its edge is moved in (`adjusted`), one outside it is refused, and so
are more than `max`. A line without a `position` goes to the first corner
the camera offers. Masks and regions come over NETIP (`AVEnc.VideoWidget`'s
`Covers`, as many as its `BlindCapability` says; `AVEnc.ROI`, where its
`SystemFunction` has `SupportROI`); texts over ONVIF for an rtsp camera and
over Dahua's own protocol, not over NETIP. A camera running
OpenIPC lists masks over NETIP and does not draw them: none are offered.

## Camera maintenance

Asked of the camera in the protocol it was added with, and in no other:
NETIP, Dahua's own on a `dahua://` channel or ISAPI on a `hikvision://`
one, with the channel's user and password. A camera added over another protocol, or one that does not answer,
gives `502` with the reason. Each request waits for the camera (seconds). Permission
`cameras`; `404` for an empty channel.

| Method and path | |
|---|---|
| `GET /api/v1/channels/<n>/camera/info` | `{"model", "hardware", "firmware", "built", "serial", "mac", "ip", "time" (the camera's clock, "YYYY-MM-DD HH:MM:SS"), "run_minutes"}`, those it says. |
| `GET /api/v1/channels/<n>/camera/log?days=1..30` | `{"lines": [{"time", "type", "user", "text"}]}`: its own log of today (`days` 1) or the last days, the newest first, at most 500. |
| `GET /api/v1/channels/<n>/camera/update` | The camera asks its maker's server: `{"newer": false}`, or `{"newer": true, "version", "date", "notes", "size"}`. Nothing is downloaded or installed. |
| `POST /api/v1/channels/<n>/camera/reboot` | `{"rebooting": true}` once the camera took it; its stream comes back by itself. |
| `POST /api/v1/channels/<n>/camera/defaults` | `{"channel", "restored": true}`: its settings as its maker set them (`OPDefaultConfig`; a Dahua camera's picture, light, encoding, texts on the picture and motion detection, table by table; a Hikvision camera's `factoryReset` in its `basic` mode, `502` on a recorder's channel, as it would be the whole recorder's), but its address, ports to the network and users; a camera that needs it is restarted. What was read of it counts no more. |

## Event images

The pictures a camera sends with its AI detections (a NETIP camera's AI
push, `cameras[].ai_push`: the whole frame and the target, a car and its
plate, a person, a face; [recording.md](recording.md#event-images)),
kept with what the camera said of them in the images share of the
recording disk. A detection's id is its day and its number that day
(`20261129000012`); `/ai/events` and `/ai/plates` give each event's as
`image`, with `pictures` (`["full", "target", "plate"]`, those kept;
`plate`: the plate cut out of the picture it was read in, from a camera
that sends it), when the
camera sent some for it: the same camera and kind, from 2 s before the
event to its end (at least 10 s), a plate's by its text within 30 s.
Permission `playback`. `503` with the reason while there is no share
(`record.images_pct` 0, no recording disk, the disk being worked on).

| Method and path | |
|---|---|
| `GET /api/v1/ai/images?from=&to=&camera=&type=&kind=&limit=` | `{"total", "images": [...]}`: the detections kept in the range (at most 400 days), oldest first; `camera` a channel, `type` event kinds (`plate,human`), `kind` `plate`, `human`, `face` or `vehicle`; `limit` 1..5000 (500). |
| `GET /api/v1/ai/images/<id>` | One: `{"id", "time" (Unix s, ms in the decimals), "camera", "kind", "type" (its event kind), "plate", "plate_color" (`blue`, `yellow`, `white`, `black`, `other`), "confidence" (0..100), "object" (the camera's id of it), "detect" (the camera's word for it: `VehicleDetection`), "box" ({"x", "y", "w", "h"}: the target in the frame, the frame's pixels), "pictures": {"full": {"bytes", "width", "height"}, "target": {...}, "plate": {...}}}`, each when known. `404` for none. |
| `GET /api/v1/ai/recorder` | The recorder's own detection ([detection.md](detection.md)), `live`: `{"kinds" (`person`, `vehicle`, `animal`, `plate`, `face`; empty: no engine), "classes": [{"name", "kind"}] (the network's classes and the kind each is reported as: what `cameras[].rec_ignore` names; empty: no engine), "unavailable": {"face", "plate", "face_search"} (with an engine, the kinds it has the code for and does not offer now, each with why: no face model, none published in nvtnpu-models yet, or the release to copy it from; too little memory set aside for plates, the chosen set not installed, its networks refused; where an NVR's Mode has no room for the kind, the nearest mode that has: "Plates needs mode 16 channels at 4MP (Operation > Mode)"), "memory" (where the platform counts it: `{"total_mb"` (the video memory set aside for the analytics), `"detection"`, `"plates"`, `"faces"`, `"face_search"` (MB each holds now)`}`), "look_us" (a look's engine time), "face_us" (where there are faces: a look's face stage, on average when it ran), "plate_us" (where there are plates: a vehicle's read, on average), "planned_pct", "planned_min_pct" (the engine the settings ask for at their most; the two are the same since every rate waits for motion), "actual_pct" (used over the last seconds), "room_normal" (more cameras at `normal` that fit), "looks", "behind" (looks owed that could not be had), "gate" (the gate before the looks, [detection.md](detection.md#the-motion-gate): `{"pictures", "skipped"` (every camera's since its gate was made), `"measure"` (the platform's motion measure that ran: `dei`, `cpu`, `""` none), `"measured"` (pictures it measured since start), `"measure_us"` (what one took)`}`), "channels": [{"channel", "kinds" (what it looks for: the kinds switched on for it, `[]` when it does not look), "rate" (its `rec_detect` in force), "looking", "plates" (where the board reads plates: this camera's are read), "plate_keys", "plate_keys_missed", "plate_keys_unused", "plate_key_wait_ms" (a camera read for plates: its main stream's keyframes read for them, waits for one given up, keyframes asked for ahead of a vehicle that never came due, and the wait from asking to the keyframe on average), "want_per_s", "got_per_s", "faces" (looked at for faces: how many it found since start), "why" (not looking: why), "gate" (once it judged a picture: `{"by"` (what decides now: `alarms`, the camera's; `motion`, the platform's measure; `none`), `"alarm"` (the camera reports motion or a detection now), `"pictures"`, `"skipped"`, `"looked": {"ungated", "alarm", "moving", "forced"}` (looks by why), `"active"` (looks that found something new or moved)`}`)}]}`. |
| `GET /api/v1/ai/models` | The models ([detection.md](detection.md#models)), `live`: `{"dirs": [{"kind" (`custom`: models.path, `disk`: a recording disk's vigil-models, one per disk whose pool is mounted, another recorder's too, `firmware`), "path", "exists"}] (looked in, in order), "install_dir" (where downloads go: models.path, else the first disk recorded onto; `null` with "install_error": no recording disk, or "the recording disk is another recorder's, <host> (read-only): take it over, or set a models directory of your own (models.path)"), "install_kind", "free_bytes", "plates" (models.plates), "plates_installed", "engine", "engine_plates" (the engine reads plates now), "plates_why" (an engine that does not read plates: why, as `/ai/recorder`'s `unavailable.plate`), "installed": [{"name", "fixed_names", "countries", "dir", "dir_kind", "complete", "missing", "bytes", "release" (downloaded from; "" by hand), "selected", "removable", "files": [{"name", "size"}]}], "faces": [{"name" (`yunet-160x160`, `sface-112`), "kind" (`face`, `face_embed`), "dir", "dir_kind", "complete", "bytes", "release" (`master`: master's files), "removable", "files"}] (the face networks found), "catalog": {"repo", "checking", "checked" (Unix s; 0 never), "error", "sets": [{"id" (`v3/lpr-world-v2`), "name", "release", "published", "fixed_names", "countries", "bytes", "kind" (`plates`), "unreleased" (from master's files, in no release), "installed" (`no`, `same`, `differs`, `partial`, `installed`), "files": [{"name", "size", "sha256"}]}], "faces": [the face networks offered, as "sets" with "kind" `face` or `face_embed`; "id" `master/yunet-160x160` when from master]}, "download": {"state" (`idle`, `downloading`, `done`, `failed`, `cancelled`), "id", "dir", "file", "file_no", "files", "done", "total" (bytes), "percent", "message", "started", "finished"}}`. |
| `POST /api/v1/ai/models/check` | Fetch the catalogue from OpenIPC/nvtnpu-models' releases (then master's files, for what no release has) again, `system`; `202` with the document (its `catalog.checking` true until it is there). |
| `POST /api/v1/ai/models/download` | `{"id": "v3/lpr-world-v2", "use": true}`, `system`: download that set or face network of the catalogue (`use`: a set becomes `models.plates`; it does anyway while none is chosen; a face network is used wherever it is); `202` with the document, `409` with the reason (another under way, not in the catalogue, nowhere to put it, not enough room). Each file's size and sha256 are checked; a download that broke continues where it was when started again. |
| `POST /api/v1/ai/models/cancel` | Stop the download, `system`; what was fetched is kept for the next one. A catalogue check is not stopped by it. |
| `DELETE /api/v1/ai/models/sets/<name>` | Remove an installed set (or face network, `yunet-160x160`: its manifest, then the network) from the directory downloads go to, `system`; `?dir=<path>`: only if that is still the directory (the one the question named), else `409`; `404` when it is not there (the firmware's own cannot be removed); `409` while a download is under way. |
| `GET /api/v1/ai/images/<id>/image?kind=full\|target\|plate` | The picture, `image/jpeg`, as the camera sent it; no `kind`: the target, else the frame, else the plate. `404` when that one was not kept. `small=1` (also `GET /api/v1/snapshots/<file>`): made at most 480x270 for a list, kept with the recordings' small pictures; the picture itself where it is under 24 KB or cannot be made smaller. |
| `GET /api/v1/samples` | `{"enabled", "enrolled", "state", "sent", "refused", "failed", "bytes"}`: the samples sent today to the OpenIPC Club ([samples.md](samples.md)). Needs the network permission, as `samples` does. |

```sh
# the plate sets online, then lpr-world-v2 onto the recording disk, in use
curl -u root:pw -X POST http://nvr:8080/api/v1/ai/models/check
curl -u root:pw -X POST -d '{"id": "v3/lpr-world-v2", "use": true}' http://nvr:8080/api/v1/ai/models/download
curl -u root:pw http://nvr:8080/api/v1/ai/models
# today's plates with their pictures; one of them, the car and its plate
curl -u root:pw "http://nvr:8080/api/v1/ai/plates?from=$(date -d 00:00 +%s)&to=$(date +%s)"
curl -u root:pw -o car.jpg   "http://nvr:8080/api/v1/ai/images/20261129000012/image?kind=full"
curl -u root:pw -o plate.jpg "http://nvr:8080/api/v1/ai/images/20261129000012/image?kind=target"
```

`GET /api/v1/record/status` says how the share is, as `images`: `percent`
(`record.images_pct`), `ready`, `path`, `why` (why not ready, or a note:
an older pool leaves less than the share), `share_bytes`, `limit_bytes`
(what may be taken now), `used_bytes`, `days`, `detections`,
`oldest_day`, `newest_day` (YYYYMMDD), `kept` and `dropped` (detections
since vigild started: kept, or their pictures not kept for want of room
or a disk).

## Recordings

The pools of [recording.md](recording.md), read back. Times are Unix seconds
(decimals allowed: `1795700819.25`), cameras 1-based, `stream` `main` (the
default) or `sub`. Reading needs `playback`. With no pool mounted (no
`record.path` or `record_targets`, the disk not there yet) the answer is
`503` with the reason. With several targets
([recording.md](recording.md#several-targets)) the answers are the same in
shape: a camera's recordings on several targets come merged, in time
order. Video on a target that is offline is in `days` and `spans`, but
cannot be read: `init` and `fragments` asked for a time it holds answer
`503` "disk offline" (not the video after it; `fragments` with `cont=1`
goes on past it), and `export.mp4` leaves it out (`X-Vigil-Offline: 1`;
`503` when that is all there is).

| Method and path | |
|---|---|
| `GET /api/v1/record/status` | Every target together: `state` (the best of the targets': `ready`, `read-only`, `offline`, `waiting` with `place`, `error`, `off`), `why`, `path`, `pool` (`id`, `chunk_mb` of that target; `chunks`, `wanted`, `free`, `open`, `closed`, `bad`, `size_bytes`, `used_bytes` summed), `rebuild` (`running`, `done`, `total`), `media` (`disk`, `flash`, `share`), `flush_s`, `write_kbps`, `queue` (`bytes`, `max`), `dropped` (AUs dropped for a disk that did not keep up), `oldest`, `newest`, `days_kept` (the pools at the write rate now), `sub_share` (`record.sub_share`), `streams` (`main`, `sub`: each kind, every camera's on every target: `chunks`, `bytes`, `write_kbps`, `dropped`, `oldest`, `newest`, `days_kept`: its part of the pools at its rate when they are split, else the whole at the total rate), `cameras[]` (`camera`, and its main stream's `oldest`, `newest`, `days` (newest less oldest), `chunks`, `bytes`, `dropped` (AUs the queues had no room for since vigild started, in its group and its copy); `sub` with the same for its sub-stream when it has one recorded), `log` (the store's own last 32 lines, `{"time", "text"}`, oldest first: drops and their end, recoveries, targets going offline and back, errors; there even where the kernel floods the syslog). Then each target, `targets[]`: `id`, `role` (`record`, `redundant`, `read-only`), `group`, `disk` (when named by one), `path` (where its pool is, or was), `limit_bytes` (its `size_gb`, when set), `state`, `place` (why it is not recording: `waiting for disk`, `I/O errors`, `moved`, ...), `why`, `foreign` (`true` when its pool is another recorder's: `state` `read-only` though its role records; played back, not recorded into until taken over, `POST /record/takeover`) with that recorder's `owner` (MAC) and `owner_host`, `alarm` (`no_disk`, `disk_error`) while it raises one, `since`, `pool_id`, `chunk_mb`, `chunks`, `wanted`, `free`, `open`, `closed`, `bad`, `size_bytes`, `used_bytes`, `media`, `rebuild_done` (while rebuilding), `write_kbps`, `queue_bytes`, `dropped`, `io_errors`, `oldest`, `newest`, `writing` (the cameras writing there now), `sub_share`, `streams` (`main`, `sub`: `chunks`, `bytes`, `write_kbps`, `oldest`, `newest`); and each group, `groups[]`: `name`, `redundant`, `cameras` (the main streams recording there), `sub` (the sub-streams), `targets` (ids), `ready` (targets writing), `size_bytes`, `used_bytes`, `oldest`, `newest`. |
| `GET /api/v1/record/status` | The pool: `state` (`ready`, `waiting` with `place`, `read-only`, `error`, `off`), `why`, `path`, `pool` (`id`, `chunk_mb`, `chunks`, `wanted`, `free`, `open`, `closed`, `bad`, `size_bytes`, `used_bytes`), `rebuild` (`running`, `done`, `total`), `media` (`disk`, `flash`, `share`), `flush_s`, `write_kbps`, `queue` (`bytes`, `max`), `dropped` (AUs dropped for a disk that did not keep up), `pre` (the pre-record buffers: `seconds` is `record.pre_s`, `bytes` held now, `peak`, `max` their cap, `trimmed` GOPs given up for it), `oldest`, `newest`, `days_kept` (the pool at the write rate now), `cameras[]` (`camera`, `oldest`, `newest`, `chunks`, `bytes`). |
| `GET /api/v1/record/depth` | The estimated depth (docs/recording.md, "Estimated depth"): `cameras[]` (each channel with recording asked for: `camera`, `name`, `main_kbps` and `sub_kbps` for the streams recorded, their incoming rate averaged over about 5 minutes, 0 while not coming; `mb_per_hour`, `gb_per_day`), the total `mb_per_hour` and `gb_per_day`, and `groups[]` (`name`, `redundant`, `cameras`, `size_bytes` (its pools made whole), `gb_per_day` (its cameras'), `days` when known). Every stream is taken as recorded all the time. |
| `GET /api/v1/record/days?camera=&stream=&month=YYYY-MM` | `{"days": [1, 5, 28]}`: the days of the month (local time) with video. |
| `GET /api/v1/record/spans?camera=&stream=&from=&to=` | `{"spans": [{"from", "to", "events": [{"time", "type", "duration"}]}], "outside": [{"time", "type", "duration"}]}`: the recorded spans in the range, in time order, each with the events in it; `outside`: the events while the stream was not recorded. `stream=auto`: either stream's, joined (what Auto plays). |
| `GET /api/v1/record/segments?camera=&stream=&from=&to=` | `{"camera", "stream", "from", "to", "segments": [{"from", "to", "bytes", "kind", "events"}]}`: the recording's segments (`record.block`, docs/recording.md "Segments": what a recorder lists as its files) overlapping the range, in time order and whole (one that began more than 6 h before `from` is given from there); `kind` `continuous` or `event` (recorded for an event); `events` the event types during it (`["motion"]`); `bytes` its video's. A segment ends where the next begins or at a gap; the spans' timeline is not cut by them. |
| `GET /api/v1/record/events?camera=&type=&from=&to=&limit=&order=asc\|desc` | `{"events": [{"time", "duration", "camera", "type", "recorded"}]}`: events starting in the range (camera and type optional; types as in [Camera events](#camera-events), `disk`, and `plate`: a licence plate read, with its `plate` when the plates' log has it); `recorded`: the camera's stream was being recorded then; `duration` so far for one going on. `limit` 1..100000, default 1000. |
| `GET /api/v1/record/init?camera=&stream=&at=` | The MSE init segment (`ftyp`+`moov`) of the video at or after `at`; `X-Vigil-Codecs` has the codecs string for `MediaSource.isTypeSupported` (`avc1.640028`, `hvc1.1.6.L120.90`), with the camera's sound when a browser plays it (`avc1.640028,mp4a.40.2`, `…,opus`). `X-Vigil-Audio`: `included`, `none`, or `left out` (G.711, which MSE does not take: the init has the picture alone, and the fragments' sound is hidden, a `free` box, so the picture plays). `audio=0`: the picture alone whatever the sound, for keyframes-only fragments (`keys=1`). `stream=auto`: Auto's at `at` (docs/recording.md "Auto": the sub-stream where it has video, else the main one; with nothing at `at`, the one whose video comes first); `X-Vigil-Stream` says which (`main`, `sub`), with any stream. `X-Vigil-Aspect`: `display.video_aspect` (`stretch`, `fit`, `fill`), and in `fit` and `fill` `X-Vigil-Shape`, the camera's shape `w:h` as the recorder's player shows the recording at (a sub-stream's from the main stream's recording near `at`, else its own size and SAR): the web's Playback fits or fills at it, for a user without the live status too. |
| `GET /api/v1/record/fragments?camera=&stream=&from=&count=&cont=&base=` | `count` (1..64, default 4) fragments (`moof`+`mdat`), from the one holding `from` back to its keyframe, or with `cont=1` from the first starting at or after `from`. Their decode times are seconds since `base` (default: local midnight of `from`, in `X-Vigil-Base`), so requests one after another make one timeline; `X-Vigil-Next` is where the next request starts (`cont=1`). `X-Vigil-Format-Change: 1`: the video after these is of another format (or another sound: a chunk of its own): ask for a new init there. `keys=1`: keyframes only, for fast playback: each fragment that starts with a keyframe as a fragment of that picture alone, lasting the whole fragment, with no sound (take the init with `audio=0`); the others left out. `audio=0`: the sound hidden (a `free` box), to go with an init taken with `audio=0`. `X-Vigil-Stream`: the stream they are of. `stream=auto`: Auto's at `from`, up to where the other stream takes over: `X-Vigil-Next` there, with `X-Vigil-Format-Change: 1` when it is the other's (ask for its init there, `stream=auto`); a player sees which in `X-Vigil-Stream` and asks for a new init when it is not the one it has. |
| `GET /api/v1/record/export.mp4?camera=&stream=&from=&to=&gaps=&layout=frag` | The range as one fragmented MP4, made while it is sent (`Content-Length` known ahead, `Content-Disposition` `CAM1_YYYYmmdd_HHMMSS.mp4`, `CAM1_sub_…` for a sub-stream): the init segment with an edit list that starts the picture at `from` and the durations filled in, a segment index (`sidx`: each fragment's size and time, for a player to know the length and seek), then the fragments from the keyframe at or before `from` to the one holding `to`. `gaps=keep` (default) keeps the gaps on the clock; `remove` plays the spans one after the other; `split` answers `{"files": [{"from", "to", "url"}]}`, one export per span. A change of format inside the range ends the file there (`X-Vigil-Format-Change`). `layout=faststart` is not there yet (`501`). `404`: no video in the range. The camera's sound, when it was recorded, is the file's second track, whatever its codec (G.711 too: players other than browsers take it). |
| `GET /api/v1/record/export.mp4?camera=&stream=&ranges=<from>-<to>,...` | Several ranges of a camera (256 at most, in time order, none over another) joined into one continuous MP4: what is between them and the gaps in them left out. Headers as above; the video changing format ends the file (`X-Vigil-Format-Change`: ask again from there with `cont=1`, only what starts from there). |
| `GET /api/v1/record/export.zip?spans=<camera>:<main\|sub>:<from>:<to>,...` | Up to 256 ranges, of any cameras, as one ZIP made while it is sent (its length not known ahead): an MP4 each, named as a backup's files, another where the video changes format or the file would pass 4 GB. What could not be read is listed in a `missing.txt` inside. `404` when nothing is recorded in any of them. |
| `GET /api/v1/record/timelapse?camera=&stream=&from=&to=&hours=&speed=\|length=` | What a time-lapse of the range would be ([recording.md](recording.md#time-lapse)); `hours` `08:00-18:00`: only these of each day (over midnight when the first is the later one); `speed` how many times faster than it was, or `length` the video's in seconds (1440 at most, however it is asked). `recorded` (s there are to show), `speed` as it will be made (never slower than `slowest`: a camera's keyframes come only so often), `fps`, `frames`, `length`, `bytes` (an estimate), and `files[]` (`from`, `to`, `frames`, `width`, `height`, `bytes`): one, or more where the video changes format. `404` when nothing is recorded then. |
| `GET /api/v1/record/timelapse.mp4?…` | The time-lapse itself, made while it is sent (its length not known ahead): an MP4 without sound. The same arguments; for the 2nd of the `files` and on, its `from` and `to` with the `speed` and `fps` (5 to 25, only with a speed) of the answer above, so that each is made as they all are. A change of format ends it (`X-Vigil-Format-Change`: where the rest starts). |
| `DELETE /api/v1/record/recordings?camera=&stream=&from=&to=` | Frees the chunks of the camera (0 or none: every camera) and `stream` (`main`, `sub`; none: both) wholly inside the range: `{"freed": n}`. Needs `storage`. |
| `POST /api/v1/record/lost?camera=&at=&box=&from=&to=&step=&stream=` | When did a thing go ([recording.md](recording.md#lost-things)): `box` drawn on camera `camera`'s recorded picture at `at` (x, y, w, h as 8 hex digits, 0..ff each of the picture, as `/ai/thumb` takes), the recording from `from` to `to` (at most 31 days) searched at a keyframe every `step` s (2..3600, default 60) on `stream` (`auto`, the default: the sub-stream where the box is big enough there; `main`, `sub`). Answers as `GET`. `409` while one runs, `501` where the platform decodes no picture on the side. Needs `playback`. |
| `GET /api/v1/record/lost` | The search: `state` (`idle`, `running`, `done`, `failed`, `cancelled`), what was asked (`camera`, `box`, `at`, `from`, `to`, `step`), `stream` searched with its `width` and `height`, `phase` while it runs (`reference`, `scan`, `refine`), `done` of `total` steps, `decoded` keyframes, `samples`, `gaps`, `day_night_switches`, `elapsed_ms`, `error`, and `changes`, surest first: `kind` (`gone`, `back`, `day_night`), `before` (the last picture as it was) and `after` (the first as it became), `score` (0..1), `gap` (nothing recorded between the two), `night`. |
| `DELETE /api/v1/record/lost` | Stops the search; the changes found so far stay. |
| `POST /api/v1/record/takeover?target=` | Another recorder's pool (a target's `state` `read-only` with `foreign`, not by its role) becomes this one's: every such target, or the one named; its recordings stay and play, and are overwritten oldest first like ours once the disk is full. Answered with the status; logged as `rec_takeover`. `409` when there is none. Needs `storage`. |

```sh
# today's spans of camera 1, then 10 minutes of it as a file
curl -u root:pw "http://nvr:8080/api/v1/record/spans?camera=1&from=$(date -d 00:00 +%s)&to=$(date +%s)"
curl -u root:pw -OJ "http://nvr:8080/api/v1/record/export.mp4?camera=1&from=1795700000&to=1795700600"
# the same from its recorded sub-stream (cameras[].record_sub): a fraction of the size
curl -u root:pw -OJ "http://nvr:8080/api/v1/record/export.mp4?camera=1&stream=sub&from=1795700000&to=1795700600"
```

## Video backup

Recordings copied to files on a disk or share of the recorder, by jobs
that run in vigild ([management.md](management.md#video-backup)): a client
that goes away changes nothing. Permission `backup`. To download a range
to the browser instead, `GET /api/v1/record/export.mp4` or `export.zip`
(above, `playback`). Times are Unix seconds, cameras 1-based.

| Method and path | |
|---|---|
| `GET /api/v1/backup/destinations` | `{"destinations": [{"id", "label", "mount", "fs", "total", "available", "removable", "usable", "split_4g", "why"}]}`: the mounted disks and partitions (not the system's), and `nas:<name>` for each mounted share (labelled by its name), never one that recording uses (a recording target's, of any role, or `record.path`'s); usable ones first. `why`: not usable (read-only). |
| `POST /api/v1/backup/destinations/<id>/eject` | Unmount that destination's disk (all its partitions): `202 {"job"}`, a [management job](#management). `409` while a backup writes to it; `400` for the share. |
| `GET /api/v1/backup/search?cameras=&stream=&from=&to=&events=` | What a backup would hold: `{"spans": [{"camera", "stream", "from", "to", "bytes", "kind", "events"}], "bytes"}`, a row per segment of a recording (`record.block`; each one becomes a file of its own at least), cut to the range; `kind` `continuous` or `event`; `events` the types in it. `cameras` `1,2,5` or `all` (default); `events` `any` or a list of types (`motion,human`): only the windows around them (5 s before, 10 s after), with the types inside; `bytes` its video's (an event window's in proportion). |
| `GET /api/v1/backup/timelapse?…` | What a time-lapse would be: `GET /api/v1/record/timelapse`, for who may back up. |
| `POST /api/v1/backup/jobs` | Queue a backup → `202` with the job. The body: `cameras` (a list, or `"all"`) with `from` and `to`, or `spans` (`[{"camera", "from", "to", "stream"}]`, a search's choice); `stream` (`main`, `sub`); `events` (`true` for any, or a list of types) with `pre` and `post` (seconds, default 5 and 10); `layout` (`frag`, the default; `faststart` fails until the store makes classic MP4); `gaps` (`keep`, the default: one file per run of spans with nothing else recorded between them, the gaps on its clock; `remove`; `split`: a file per span); `split_mb` (the largest file, MiB; 0 auto: under 4 GiB on vfat); `dest` (an `id` from `destinations`, or the absolute path of a directory, judged as `record.path` would be; never one that recording uses: `400` "holds recordings"); `eject` (unmount the disk when done); `timelapse` (`{"speed"}` or `{"length"}`, with `"hours": "08:00-18:00"`: each camera's or span's range as a time-lapse instead, as `GET /api/v1/record/timelapse` tells; `events`, `layout` and `gaps` do not count then). `400` with the field; `409` when 8 backups are queued already; `503` without recordings. |
| `GET /api/v1/backup/jobs` | `{"jobs": [...]}`, the last 16, newest first. |
| `GET /api/v1/backup/jobs/<id>` | One job, with its `files` (`[{"name", "camera", "stream", "from", "to", "bytes", "estimate", "state"}]`, `state` `waiting`, `writing`, `done`, `failed`, `empty`). |
| `DELETE /api/v1/backup/jobs/<id>` | Cancel it (queued or running: the file being written is removed, the done ones stay), or forget it once it ended (`{"id", "state": "forgotten"}`). |

A job: `{"id", "state": "queued" | "running" | "done" | "failed" | "cancelled", "dest", "label", "dir", "user", "cameras", "from", "to", "events", "layout", "gaps", "eject", "ejected", "eject_note" (only when the unmount asked for did not come off: why), "planned", "files_total", "files_done", "files_failed", "current", "bytes_total", "bytes_done", "current_bytes", "current_estimate", "progress", "speed" (bytes/s), "eta" (s), "held" (waiting for the recording writer), "created", "started", "finished", "message"}`.
A job is `done` when its files are written even if some could not be read
(a chunk the ring reused meanwhile: `files_failed`, said in `message`), and
`failed` when nothing was there, the destination had no room for the
estimate, or it filled up or failed while writing.

```sh
# the last hour of cameras 1 and 2 to the USB stick, unmounted when done
curl -u root:pw -X POST http://nvr:8080/api/v1/backup/jobs \
     -d "{\"cameras\": [1, 2], \"from\": $(($(date +%s) - 3600)), \"to\": $(date +%s), \"dest\": \"sdb1\", \"eject\": true}"
curl -u root:pw http://nvr:8080/api/v1/backup/jobs/1
```

## Inside

- `src/core/schema.{h,c}`: the generic engine (defaults, JSON in and out,
  checks, describing itself). `src/core/schema_yaml.{h,c}`: the file's YAML,
  read with libyaml into the same JSON document and written back, with
  the schema's help as comments where asked (`-w -`). `src/core/config_schema.c`: vigild's table.
  `src/core/config.{h,c}`: the file and the thread-safe store with its
  generation counter.
- `src/api/api.c`: CivetWeb ([third_party/civetweb](../third_party/civetweb),
  MIT) built with `NO_SSL NO_CGI NO_FILES NO_CACHING USE_WEBSOCKET`, on its
  own threads (a master thread and up to 8 workers, started on demand; a
  WebSocket holds a worker for as long as it is open), one thread that
  gathers status, events and configuration changes, and a writer thread per
  WebSocket client with its own mailbox: a client that stops reading holds
  up only its own writer (each frame times out after 10 s, then the client
  is dropped), never the other clients or shutdown. A slow client loses the
  oldest of its 32 queued events and configuration messages, and only its
  latest status is kept.
  `src/api/auth.c`: Basic credentials, the shadow file, `crypt(3)`;
  `src/api/users.c`: the accounts file and logging in; `src/api/api_perm.c`:
  which permission each endpoint needs; `src/api/api_users.c`: the
  accounts' endpoints.
  `src/api/web.c`: the zero channel's web server, a second CivetWeb
  context with its pages built in (`src/api/web/`, embedded by
  `cmake/embed.cmake`); `src/app/kvm.c`, `kvm_enc.c`, `kvm_input.c`,
  `jpeg_enc.c`: its pictures, their changed parts as JPEGs (an encoder of
  its own: libjpeg is not on the firmware) and its input.
  `src/api/rtsp_server.c`: the [RTSP server](rtsp.md), its own thread,
  fed by `src/core/stream_tap.c`.
  `src/api/onvif.c`: the [ONVIF server](onvif.md#inside), a third
  CivetWeb context and the WS-Discovery responder.
  `src/api/api_disc.c`: the discovery endpoints, over
  `src/core/discovery.{h,c}` (the device table and the jobs),
  `src/core/disc_proto.{h,c}` (the searches and their answers, as pure
  parsers of untrusted input) and `src/core/disc_ops.{h,c}` (ONVIF, Dahua
  RPC2 and NETIP calls on one device). `tests/fake_discovery.py` plays
  devices of each kind for `tests/discovery_test.py`.
- JSON is parsed by cJSON ([third_party/cJSON](../third_party/cJSON), MIT),
  bodies capped at 64 KiB; YAML by [libyaml](https://github.com/yaml/libyaml)
  (MIT, the system's).
- `-DVIGIL_API=OFF` builds `vigild` without CivetWeb and `crypt`
  (`src/api/api_none.c`); the configuration file still works.
- If the port cannot be bound, `vigild` logs it and runs on without the API.
