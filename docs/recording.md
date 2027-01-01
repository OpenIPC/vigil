# Recording

How `vigild` stores video, finds it again and gives it back: on the
recorder's screen, in a browser, to a VMS, and as files people take away.
This replaces the raw elementary-stream segments of `seg_writer`
(`CAMn_YYYYmmdd_HHMMSS.h264|h265`), which carry no timestamps, no audio
and no events, and so cannot be searched or played by time.

Status: phase 1 is built (the store, recovery and rebuild, the read API,
fMP4 export; "Phase 1 as built" at the end says where it settles what
this page left open or differs from it), sub-stream recording from
phase 4 ("Sub-streams") and several targets in disk groups ("Several
targets"), and of phase 3 the event recording with pre and post ("Pre
and post"). Of phase 2, playback on the screen is built ("Phase 2: the
screen's playback as built"); the browser's player, classic MP4 and
export to USB and shares are not yet. The phases say what comes next.

## What it must do

- Record every camera's main stream, and optionally its sub-stream, all
  the time or on events, for months, on a disk that is always nearly full:
  the oldest video goes when room is needed.
- Survive power cuts, which recorders get often: lose seconds, never the
  disk, never the index.
- Answer fast, on a dual Cortex-A7 with ~84 MB of Linux RAM: which days of a
  month have video (calendar), what a day looks like (timeline), which
  events happened, where 14:37:12 starts.
- Play from any point without reading more than the few seconds around it:
  on HDMI, in a browser over a slow link, to a VMS, while recording goes on.
- Export any range (50 minutes of the last 24 hours, with gaps if it was
  event recording) as a file every player opens.
- Work the same on a SATA disk, an SSD, an SD card, a USB disk and a
  network share (NFS, SMB), and leave a disk readable on a PC.

Not goals: re-encoding (the SoCs here have no encoder to spare, the
SSR621Q has none), RAID of our own (the kernel's md does it: an array is
one more disk to the store, [management.md](management.md#raid)), a
filesystem of our own.

## Why not a vendor-style filesystem

Recorder vendors format disks their own way (Hikvision's pre-allocated
data files with index files, Dahua's DHFS, Xiongmai's WFS). What that buys
them is space split into fixed pieces once, so nothing fragments and the
oldest piece is simply reused, and a built-in index by time. What it costs:
a disk no PC can read without the vendor's or forensic tools, robustness
only as good as one implementation, no other files on the disk, no network
shares (a raw layout needs a block device), and a filesystem and its fsck
to write and keep. vigil gets the same two advantages inside a standard
filesystem: a pool of pre-allocated chunk files used as a ring, and an
index of its own.

## On the disk

Everything lives in one directory on each recording target (`record.path`,
e.g. `/mnt/sda1/rec`, or a directory on a share; with several targets,
each its own: "Several targets" below), so a disk or share carries all it
needs to be played elsewhere:

```
<path>/
  vigil-rec.id            which recorder owns this directory (lock, see below)
  pool/
    c000000.mp4 ...       chunk files, all the same size, pre-allocated
  index/
    chunks.a  chunks.b    the chunk table, two alternating copies
    events.log            the event log (a ring)
    plates.log            the licence plates' text (a ring)
    boxes.log             where in the picture the detections were (a ring)
    journal               appends since the last chunk-table save
```

Beside it on the same disk, `vigil-logs` (the alarm and operation logs),
`vigil-images` (the pictures of the cameras' AI detections, in a
share of the disk: "Event images" below) and `vigil-activity` (where in
each picture things happened, by the hour: "Activity grids" below).

A chunk's camera is the camera's number in the store, which is its
channel's unless the recorder's Mode moved the camera to another channel
(analog inputs come first, [architecture.md](architecture.md#mode-and-capabilities)):
then it keeps the number it had (`cameras[].rec_id`), and `rec_ids.c`
turns channels into these numbers at every call of the store and back, so
its recordings, events and plates stay its own under its new channel and
nothing on the disk is rewritten. A camera a Mode takes off keeps its
recordings on the disk under its number, found by no channel, until the
ring reuses their chunks: the number is retired (`mode.rec_retired`), so
no empty channel shows them and no camera added later records after them
while another number is free.

### Filesystem

- **ext4** is the default, as now: journaled, readable on any Linux.
  Formatted with an inode per 128 KiB (`mkfs.ext4 -i 131072`: the
  pool's few large files and the event pictures' many small ones), mounted
  `noatime`. On flash, aligned to the card's or drive's erase block.
- **exFAT** and **vfat** keep working for a disk meant for Windows, with a
  warning that a power cut can damage them (no journal). vfat cannot hold
  files over 4 GiB, which chunks never are.
- **NFS and SMB** shares are a directory like any other (below for what
  differs): each share of `nas[]` is mounted at `/mnt/nas/<name>`
  ([management.md](management.md#network-storage)), so `record.path:
  /mnt/nas/office/rec` records onto the share `office`. (An older file's
  single share, at `/mnt/nas`, becomes the share `nas`, and its paths
  `/mnt/nas/...` become `/mnt/nas/nas/...` when the file is read.)

### The chunk pool

A chunk is a file of fixed size (`record.chunk_mb`, default 256 MiB;
4..1024, below 64 only for tests and very small media),
created when the pool is set up, until the pool fills the target except
for a reserve (`max(2 %, 1 GiB)`; less on small media: at most a tenth of
it), or up to `record.pool_mb`. Each chunk holds
one stream of one camera (CAM3 main, or CAM3 sub) for as long as it lasts:
at 4 Mbit/s about 8.5 minutes, at 512 kbit/s about an hour.

- **Pre-allocation**: `fallocate()` on ext4, XFS, exFAT and NFS 4.2; where
  the filesystem cannot (NFSv3, some SMB servers, vfat), the file is filled
  with zeros once, in the background at idle priority, and the pool grows
  as files are ready (recording starts with what is there).
- **Ring**: when a stream needs a chunk and none is free, the oldest
  closed chunk on the target is reused, whichever camera it held, subject
  to the quotas (`quota[]`): a stream whose quota is full gives up the
  oldest chunk of that quota's cameras (of its kind) first; with the pool split between main streams and
  sub-streams (`record.sub_share`), a kind over its share gives up its own
  ("Sub-streams"). `record.on_full: stop` reuses nothing and stops
  recording when the pool is used up.
- **Rewritten in place**: a reused chunk is written from its start over the
  old data; the file is never deleted or truncated, so the filesystem's
  metadata does not change and nothing fragments. A page (4 KiB) of it is
  written whole the first time in a use: what a write leaves of a page
  not yet written (the tail after a picture, the room kept for a moof)
  gets zeros first. Otherwise the kernel reads the old page from the disk
  before it merges a part of it, one seek per picture: on a 5400 rpm
  laptop disk under ten cameras (an NT98321, 2.7 MB/s) those reads kept
  the disk 99 % busy for 0.5 MB/s written, and two thirds of the pictures
  were dropped.
- **Not keeping up**: a target whose queue fills drops its streams to the
  next keyframe (sub-streams first) and is the `rec_slow` alarm, Recording
  can't keep up, on System alarms, until 60 s pass without a drop.
- **Free chunks first**: a new pool, or chunks freed by deleting a camera's
  recordings, are used before any is reused.

### Segments

What a recording is listed as, and backed up as, is its **segments**:
what vendors' recorders call files (their "pack duration"). A continuous
recording is cut into segments of `record.block_min` minutes (1..120,
default 60; `record.block: time`, the default) or of `record.block_mb`
MiB (16..8192, default 1024; `block: size`), Storage > Basic's *Block
size*. A segment also ends where recording stops (the schedule, an
event's recording over, Record Mode's Stop, a reconnect, the disk held)
and where it changes kind, from continuous (a continuous half hour,
Record Mode manual) to recorded for an event or back. Each starts at a
keyframe: the first one that much time or that many bytes after the
segment began.

A segment boundary is a mark in the index, not a file: the chunks fill
whole as before, and a segment runs across as many of them as it
takes. `rec_store.c` marks the AUs before they are queued, the same for
every target and every copy (`rec_au_t.seg`: this keyframe starts one;
`event`: its kind); the writer keeps them in the fragment that keyframe
starts: two bits of its fragment entry (`REC_FRAG_SEG`, `REC_FRAG_EVENT`;
in the vgix, the journal and the `vgfr` pad a rebuild reads), and the
chunk's flags (`RCF_SEGS`: a segment starts inside it; `RCF_EVENT`).
Reading them (`rec_q_segments`) needs the fragment table of only the
chunks a segment starts in or with a gap; the others continue the
segment before them. A segment's bytes are its fragments'.

Where they show: Playback's *Files* on the screen and the web page's
list under the day's bar (start, end, size, kind; a click plays one, the
web downloads one), Backup's search results (a row per segment) and its
jobs (each segment a file of its own at least),
`GET /api/v1/record/segments` and the backup API's search. The timeline
still draws the recorded spans whole: segments only divide them. The
ONVIF recording search keeps its tracks' states over the spans (Profile
G has no files), and the FTP event clips are cut as before. Recordings
made before the marks are one segment per span, continuous.

### Estimated depth

Disk Manager (and `GET /api/v1/record/depth`, the web page's Disks)
shows how many days the disks keep at the rate the cameras send now
(`rec_depth.c`): for each channel with recording asked for, the
incoming rate of its recorded streams (the main stream, and the
sub-stream with `record_sub`), averaged over about 5 minutes
(`channel_status_t.main_kbps_avg`; a stream not coming counts nothing),
as megabytes an hour and gigabytes a day, and their total; then for each
disk group its capacity (its targets' pools, counted at the chunks they
are to have, not only those made yet) over what its cameras take of it
a day. A redundant group holds a copy
of its cameras and has days of its own. The estimate takes every stream
as recorded all the time: motion-only hours keep more; quotas and the
sub-streams' share divide the same days, they do not add any.

### Inside a chunk: fragmented MP4

A chunk is a valid fragmented MP4 (ISO BMFF, the CMAF profile where it
applies) up to the point written so far:

```
[vgch]               vigil's chunk header (a 'uuid' box, ignored by players)
[ftyp][moov]         the stream's initialisation: codec, size, parameter sets
[moof][mdat] ...     fragments, each starting at a keyframe
[vgix]               fragment table and events, written when the chunk closes
[free ...]           the rest of the pre-allocated space
```

- **`vgch`** (fixed 4 KiB, a `uuid` box): magic and version, chunk number,
  pool id, camera, stream (main/sub), codec, start time (UTC, µs), the
  sequence number of this use of the chunk (incremented on every reuse,
  so data left from an earlier use is never mistaken for this one), and a
  CRC. Rewritten in place when the chunk closes, with its end time and the
  offset of `vgix`.
- **`moov`**: one video track (H.264 `avc1` / H.265 `hvc1` with the
  parameter sets in `avcC`/`hvcC`), timescale 90 kHz, and, when the
  camera sends sound, one audio track ([The sound](#the-sound)). A stream that changes size or codec closes the chunk and opens a
  new one: one chunk, one format.
- **Fragments**: one per GOP, cut at the keyframe that starts the next
  one, at most `record.fragment_s` (default 4 s; a longer GOP is cut at
  the first frame past it and the fragment does not start with a keyframe,
  which the fragment table says). Each `moof` has `mfhd` (sequence),
  `tfhd`, `tfdt` (decode time from the chunk start) and `trun` (sizes,
  durations, keyframe flags, composition offsets for B-frames). Sample
  times are the camera's, smoothed over a reconnect, never going back.
- **`vgix`** (a `uuid` box): the fragment table, one entry per fragment
  (time, offset, size, keyframe, gap and segment flags; 16 bytes), and the events inside the
  chunk's time span (the event records below). Written at close; while a
  chunk is open, the same table lives in RAM and in the journal.
- **Unused tail**: a `free` box covers the rest of the file, so the file
  is valid MP4 at every close. An open chunk's tail is old data or zeros;
  readers stop at the last fragment the index or `vgch` vouches for.

A chunk file copied off the disk plays in VLC or ffmpeg as it is, and
`vgix` lets any tool find events and times without the index.

### The sound

The camera's sound (vigil's `audio` branch: G.711, AAC or Opus from its
main stream, `vg_audio_t` frames stamped on the video's clock) is track 2
of the same chunk, recorded as it came, never transcoded:

| Camera | Sample entry | Codec box | Timescale | MSE codecs |
|---|---|---|---|---|
| AAC | `mp4a` | `esds` (MPEG-4 audio, the AudioSpecificConfig) | its rate | `mp4a.40.2` (`.5` HE-AAC) |
| Opus | `Opus` | `dOps` (InputSampleRate 48000, as the entry's) | 48000 | `opus` |
| G.711 A-law, µ-law | `alaw`, `ulaw` | none | its rate (8000) | none |

- Each fragment's `moof` has a second `traf` (track 2: `tfhd`, `tfdt` in
  the audio's timescale, `trun` with each frame's size and duration);
  the `mdat` holds the fragment's pictures, then its sound. The frames in
  a fragment are those whose time falls before the keyframe that cuts
  the next one; a gap in the sound (lost frames, a reconnect) shows as a
  `tfdt` past the end of the previous fragment's sound.
- An edit list is per track, in its own timescale: `mp4_init_edit`
  scales the video's media time into the audio's.
- VLC and ffmpeg play all of it. Browsers (MSE) play AAC everywhere, Opus
  in MP4 in Chrome, Edge and Firefox (Safari's support varies with its
  version), and G.711 nowhere: a G.711 camera's recordings need the
  sound transcoded for the web (recommended: to Opus with libopus's
  encoder, cheap at 8 kHz mono), the picture plays without it.

How it is written (`rec_pool.c`):

- `channel.c`'s `on_audio` hands the main session's frames to
  `rec_store_put_audio` while the pictures are recorded (the schedule and
  a hold stop both); they go through the writer's queue with the AUs,
  dropped, never waited for, when it is full or the pictures are dropping
  to a keyframe.
- A chunk opens with the camera's sound as the writer last saw it
  (`vg_audio_info_t` to `mp4_audio_t`: PCMA `alaw`, PCMU `ulaw`, AAC with
  its config, Opus with PreSkip 0: RTP and NETIP do not carry the
  encoder's). A chunk opened before any sound (a NETIP camera's first
  picture comes before its first audio frame) keeps 1 KiB of room in its
  first fragment: sound arriving during that fragment rewrites the init
  with the audio track in place (then the chunk header with its new
  length), so a reconnect does not cost a chunk. Sound of another format
  than the chunk's, or sound coming later into a chunk without it, closes
  the chunk at the next keyframe, as a picture that changes size does;
  `RCF_AUDIO` marks a chunk with sound.
- The fragment's frames are kept in RAM (at most 512 frames, 512 KiB) and
  written after its pictures when the fragment is cut; the moof keeps
  room for their traf. Their time is the camera's (on the pictures'
  clock, the same anchor), in samples from the chunk's start, carried on
  from the fragment before when it follows on within 200 ms, a gap
  otherwise; a gap between two frames lengthens the first.
- The recovery after a power cut checks the mdat against both trafs.
- Readers: `rec_q_send` moves each fragment's sound with its pictures
  (the same distance between them, in the sound's timescale), keep or
  remove the gaps; exports keep track 2 whatever its codec, with its edit
  list; the plan's `codecs` add the sound's when MSE takes it, and the
  API's MSE init and fragments leave G.711 out (`mp4_init_drop_audio`,
  the audio traf turned into a `free` box of the same size: the
  `Content-Length` stays what the fragment table says).

### The index

Small, fixed-size, checksummed records. Everything in it can be rebuilt
from the chunks; it exists to answer queries without reading them.

- **Chunk table** (`index/chunks.a`, `.b`): a header (magic, version, pool
  id, generation, chunk size, number of chunks, CRC) and one 64-byte
  record per chunk: state (free / open / closed / bad), camera, stream,
  codec, use sequence, start and end time (µs), bytes used, number of
  fragments, flags (has events, has gaps, a segment starts in it, recorded
  for an event), CRC. 32 000 chunks (8 TB of 256
  MiB) are 2 MiB; the whole table is held in RAM.
- **Two copies**: a save writes the whole table to the older copy with the
  next generation, `fsync`s, and only then is the save done. At start the
  newest copy whose CRCs check is used; a torn save leaves the other.
- **Journal** (`index/journal`): what happened since the last save, as
  32-byte records with a CRC each: chunk opened, fragment written (chunk,
  time, offset, size, flags), chunk closed, event. Replayed onto the table
  at start; a torn last record is dropped. The table is saved, and the
  journal emptied, every `record.index_save_s` (default 300 s), at every
  chunk close, and on a clean stop.
- **Event log** (`index/events.log`): a ring of 32-byte records in time
  order: time (µs), duration (ms), camera, type (motion, human, face,
  vehicle, line crossing, intrusion, video loss, tamper, alarm input,
  disk...), detail (zone, rule), the chunk and fragment it falls in (or
  none: an event while not recording), CRC. Sized for about a year of a
  busy recorder (e.g. 4 M events, 128 MiB on a large disk; scaled down on
  small media). A per-day table of offsets into it is kept in RAM.
- **Licence plates.** A plate a camera read ([api.md](api.md#licence-plates))
  is an event of type `plate` (12, after `disk`) in the event log, a
  moment (duration 0), in the chunks being written like any event (their
  vgix too), so the timeline and the event search have it; the playback
  timeline draws it as a vehicle. Its text does not fit a 32-byte record:
  it is in **the plates' log** (`index/plates.log`), a ring like the
  event log's: a 4 KiB header (`VGPL`, version 1, record size 64; two
  copies at 0 and 512, the newer valid one used), then 64-byte records in
  time order: time (µs), the number of its `plate` record in the event log,
  camera, confidence (0..100, 255 not said), flags (bit 0: the camera's
  unconfirmed guess; 0 in a record from before), the plate (24 bytes, UTF-8,
  NUL-padded: `А123ВС 77` is 13), country (4), plate type (12), its own
  number, CRC (from the pool id). A quarter of the event log's records
  (1024 at least, 1 M at most: 64 MiB). A plate's event is found from its
  record by its number, else (a refilled event log numbers events again)
  by its time and camera. The search reads the plates' log alone (a
  binary search on time, then the text matched).
- **Animals.** A camera that says it saw an animal (an ONVIF `DogCat` or
  `Animal` rule, an object detector's `Animal`, `Dog`, `Cat` or `Pet`
  item; a NETIP alarm with `Animal` in its name) has events of type
  `animal` (13, after `plate`: the types' numbers are on the disk, so a
  new one goes at the end; a vigild from before reads them as an unnamed
  type). The camera's own event bit is `animal` too (`CH_EV_ANIMAL`, bit
  10, after `other`), an alarm source and a kind of the AI search.
- **Versions.** The event log's header says its version: 1 (vigild before
  the plates), 2 (it may hold `plate` records). The records are the same;
  a version-1 log is read as it is and written as version 2 at its next
  header save, and a pool without a plates' log gets an empty one at its
  mount: an older pool's events are all there, its plates begin then.
  The other way, an older vigild refuses a version-2 log as not its own
  and starts a new one, refilled from the chunks' vgix (the events of
  what was recorded; the plates' text stays in `plates.log`, unread). A
  lost plates' log starts empty: the events keep their `plate` records,
  without their text.
- **Detection boxes.** Where in the picture an event's detections were
  does not fit its 32-byte record either: it is in **the boxes' log**
  (`index/boxes.log`), a ring like the plates' (a 4 KiB header `VGBX`,
  version 1, record size 16, two copies), then 16-byte records in time
  order: its own number (u32), the time (Unix seconds), camera, type (the
  event's, `REC_EV_*`), the box as x, y, w, h in 255ths of the picture from
  its top left (w and h at least 1, so a record of zeros is none), and the
  low 16 bits of a CRC32C from the pool's seed: 32 boxes a sector. As many
  records as the event log has (4096 at least, 4 M at most: 64 MiB on the
  largest disks, half the event log). A box belongs to the event of its
  camera and type going on when it was seen (from its start to 2 s after
  its end): no event number is kept, so a refilled event log loses none.
  What comes is thinned before it is logged (`det_box.h`): per camera and
  type a box a second at most, and while it stays where it was (half of it
  or more on the last one kept) one every 10 s; a person walking through
  is a few boxes, a car parked for an hour 360. A plain motion alarm has
  no box. An older pool gets an empty log at its next mount; an older
  vigild leaves the file alone. The search reads it by time (a binary
  search) for the events it lists, 10 minutes past the range for those
  still going on.
- **RAM**: chunk table plus day offsets, ~2-3 MiB for 8 TB. A fragment
  table is loaded from a chunk's `vgix` only while that chunk is played.

### Recovery

At mount (a disk plugged in, the share mounted, vigild started):

1. Read both chunk-table copies, take the newest valid one, replay the
   journal. Normally done in well under a second.
2. Check the open chunks (the ones the table says were being written):
   read their tail from the last fragment the journal vouches for, keep
   every further fragment that parses and whose `moof` sequence follows,
   close the chunk there. A power cut costs what was not yet flushed.
3. If neither copy is valid (or the directory has chunks and no index):
   **rebuild** in the background from the chunks' `vgch` and `vgix` (for
   an open chunk, by walking its fragments). Recording starts at once
   regardless: it needs only to know which chunks are free or oldest,
   which the `vgch` headers tell, read first. Playback shows what has been
   rebuilt so far, and the UI says a rebuild is running. About 32 000
   small reads for 8 TB: minutes on a hard disk.

Events are in the chunks too (`vgix`), so a rebuild recovers them, except
those logged while nothing was recorded, which live only in the event log
(two-copy safe by its per-record CRCs and ring header copies).

### The owner lock

`vigil-rec.id` holds the pool id, the recorder's id (from the MAC) and its
host name. A recorder writes only to a pool it owns. A pool owned by
another recorder (a disk moved over, a share two recorders point at) is
mounted read-only for playback and export, with the choice in the UI to
take it over (or to set up a pool of its own in another directory).

## Writing

- **One writer thread per target**, fed by the camera sessions through a
  bounded queue of access units (references to the session's shared
  blocks, `au_blk.h`, not copies; the session thread never waits on
  a disk). The queue holds ~10 s at the target's bitrate; a disk that
  stalls longer (a share gone, a dying disk) drops to the next keyframe,
  marks a gap in the journal, and raises a disk alarm. Recording never
  stalls a camera, live view or the servers.
- **Writes are a fragment at a time**, aligned to 4 KiB where the
  filesystem allows (O_DIRECT is not needed; large sequential writes go
  through the page cache well).
- **Flush**: `fdatasync` the chunk and append to the journal every
  `record.flush_s`: by default 2 s on a hard disk, 5 s on flash (SD, eMMC,
  SSD: fewer small writes, less wear), 2 s on a share. A power cut loses at
  most that. Index and journal appends are batched with the flush, never
  written one record at a time.
- **Out of the page cache once synced**: after each flush the chunk's
  synced pages, up to the open fragment, are dropped from the page cache
  (`posix_fadvise` `DONTNEED`), and the whole chunk once it is closed. A
  recording is written once and read seldom; kept cached it only pushed
  out what the board uses. On an NT98321 (121 MiB for Linux, 2.9 MB/s to
  the disk) Cached went from 35 to 15 MB and kswapd and kcompactd, 2 % of
  a core before, stopped showing up.
  Playing back the last minutes reads them from the disk.
- **Pre-record**: event recording starts `record.pre_s` (default 5 s)
  before the event, from a buffer of the last seconds of each stream
  that waits for an event, and goes on `record.post_s` (default 10 s)
  after it ends ("Pre and post" below: why the buffer is not the GOP
  cache).
- **Schedule** (`schedule`, `kind: record`): per half hour per channel,
  continuous, or on events of the kinds drawn there (motion, alarm, AI,
  POS), or off ("Pre and post" below).
- **Streams**: each by its Record Mode (`cameras[].record_main`,
  `record_sub`: `auto` by the schedule, `manual` always, `stop` never): the
  main stream as now; the sub-stream too when its mode is not `stop`, into
  chunks of its own, for remote playback over slow links (below, and
  "Sub-streams").
- **Flash media**: `fstrim` weekly on SSDs; the surface scan's Write mode
  refuses flash; SMART wear (percentage used, wear levelling count) shown
  and alarmed, with an estimate of the remaining life from the measured
  write rate.
- **Shares**: pre-allocation by writing zeros where `fallocate` is not
  supported (NFSv3), at idle priority; a share that goes away is handled
  by the queue above; mounted `hard` with a timeout so a returning server
  resumes, the writer thread being the only one that waits.

## Reading

All queries are answered from RAM or from one small read.

| Question | From | Cost |
|---|---|---|
| Days of a month with video, per camera | chunk table | < 1 ms |
| A day's timeline (recorded ranges, per stream) | chunk table | < 1 ms |
| Events of a day / of a month, by camera and type | day offsets + event log | one read, ms |
| Where 14:37:12 starts | chunk table, then the chunk's fragment table | two reads |

### Sessions

A playback session reads fragments, never whole chunks: from the fragment
that holds the start time (the keyframe at or before it), then forward,
keeping a few seconds to ~30 s ahead of what is shown. Readers run at
lower I/O priority than the writer, a few at a time (`record.readers`,
default 4 remote sessions plus the screen); export is rate-limited so that
recording never waits.

A range that spans chunks is joined fragment by fragment: decode times are
re-based to one continuous timeline, `moof` sequences renumbered. A range
with gaps (event recording, a camera offline) is reported as separate
recorded spans; players skip the gaps.

### On the screen (HDMI)

Playback uses the same decoders as live view and replaces it while it
runs: as many cameras at once as the Mode's budget plays
(`nvr_play_limits`): Operation > Mode's Playback from their main
streams, and from their sub-streams as many as the decoders' room the
live grid gives back, the sessions and the measured rates take (often
every channel). The queues read ahead share 8 MB (at least 160 KB a
track), so 36 cameras fit an 80 MB SSR621Q. Speeds: 1/4x to 4x by
pacing; 8x to 64x every picture as fast as the decoder takes them (a
timelapse), falling back to keyframes where it cannot keep up; 128x
keyframes only; backwards keyframe by keyframe. The timeline's tracks
show the recorded spans and the events.

Where the board measured its decoder engine (`hal_mem_budget_t`'s
`dec_pic_us`, `dec_mpx_us`, `dec_busy_pct`; `play_set_rate`), cameras
whose every picture would take more of it than it keeps up at (four 12MP
main streams on an NT98332) play their keyframes only, and the screen
says so with the share they would take, rather than every picture
falling behind and stuttering; their sub-streams, or fewer cameras, play
every picture. A double-click on a tile (screen and web alike) plays
that camera's main stream alone from the same moment; a double-click or
Back (Esc) returns to the cameras before, from where it is then.
Recording the sub-stream too (Record Mode) is what lets many cameras
play every picture at once (Operation > Mode, Sub-stream playback); it costs
the sub-stream's share of the disk.

### In a browser

Fragments go to the browser as they are stored, for Media Source
Extensions (`video/mp4; codecs="avc1..."` / `"hvc1..."`): an init segment
from the chunk's `moov`, then `moof`+`mdat` fragments, over HTTP (one
request per few fragments, or HLS with fMP4 segments) or the API's
WebSocket. No conversion on the recorder.

- **Slow links**: the recorder cannot lower a bitrate (no encoder). The
  answers are the sub-stream's recordings (`cameras[].record_sub`), and keyframes
  only (about one picture per GOP, a fraction of the bitrate; also how
  fast-forward works).
- **H.265**: browsers decode it only with hardware support (Safari; Chrome
  and Edge on capable machines; Firefox mostly not). The player checks
  `MediaSource.isTypeSupported` and offers the H.264 sub-stream where
  there is one, or says why it cannot play.

### To other clients

The RTSP server plays recordings too ([rtsp.md](rtsp.md#recordings)):
`rtsp://NVR/ch1/main?start=20261130T101500Z`, seeks with `Range: clock=`,
`Scale:` for speed, ONVIF's replay extensions. It reads the store through
`src/core/rec_replay.c`: the same plans and fragments as the screen's
playback, pulled one access unit at a time by the session's own thread
(every picture with the sound merged in by time; keyframes only forward
or back at a distance; back a GOP at a time, each GOP forward), saying
where the recording has a gap. ONVIF Profile G's search and replay
([onvif.md](onvif.md#recordings-profile-g)) answer from the same queries.

### Export

A range of one camera's stream becomes one MP4, made while it is sent,
without re-encoding:

- **fMP4** (default): the `ftyp`+`moov` of the first chunk, then the
  range's fragments re-based. Starts at the keyframe at or before the start
  time; an edit list (`elst`) tells players to begin showing at the exact
  start time.
- **Classic MP4** (`faststart`, for players that want an index at the
  front): the `moov` with full sample tables is built from the fragments'
  `trun`s (no video is read for it), then the samples follow. Same cost.
- **Gaps**: kept on the clock (one file, timestamps jump; the default),
  removed (continuous playback, the real times in a subtitle track and in
  the file's metadata), or one file per recorded span (event clips).
- **Format change inside the range** (resolution, codec): the export is
  split there; players handle two formats in one MP4 badly.
- **Size**: a range over 4 GiB is split when the destination is vfat.
- Destinations: the browser (download), a USB stick on the recorder, a
  share. A watermark-free file: the recorder signs nothing yet.

To a USB stick or a share, exports are **backup jobs** in vigild
([management.md](management.md#video-backup), `src/core/bak_jobs.c`): a job reads
the store through `src/core/bak_rec.c` (the segments with their sizes,
each a file of its own at least: "Segments"; the cut at a size; the export above, fragment by fragment
into a file), paced to a rate and held back while the writer's queue is
over half full, so recording never waits for it. A size cut or a format
change ends a file at a fragment's start, and the next file starts with
that fragment (`rec_q_plan`'s `cont`), so the parts hold every frame once.
Files are `CAM<n>_<name>_<YYYYmmdd-HHMMSS>-<HHMMSS>.mp4`. The browser's
download is `GET /api/v1/record/export.mp4` (`ranges=` joins several into one
file, `rec_q_plan_ranges`), or `export.zip`, a file per range (`src/core/zip_out.c`).

## Time-lapse

Days of a camera's recording as one short MP4 (`src/core/lapse.c`), from
the browser or as a backup job. Nothing is decoded or encoded: the file is
the camera's own keyframes, one every so much recorded time, shown 25 a
second. So every platform makes it, the main stream at its full size too,
at the cost of reading those pictures from the disk
(`rec_q_plan_step` finds them in the chunks' fragment tables, one table
read per chunk that a picture is due in).

- **Speed or length**: either gives the other from what is recorded in the
  range. A camera sends a keyframe every second or few, so slower than
  that at 25 a second takes fewer pictures a second, down to 5; that is
  the slowest there is, some 5 to 25 times real time.
- **Hours of each day** (`08:00-18:00`, the recorder's local time): the
  nights left out. Those hours and the gaps in the recording take no time
  in the video.
- 24 minutes of video at most (36 000 pictures), no sound, and no clock on
  the picture but the camera's own.
- The file is a plain MP4: its index comes last, once the sizes are known,
  so it is written as it is read, holding a few bytes per picture. A
  picture overwritten meanwhile is left out. Where the codec or the
  picture's size changes, or at 4 GB on vfat, another file goes on. A
  camera that changes only its parameter sets (some do with the bitrate)
  stays in one file: the sets then go with every picture.

## The API

Under `/api/v1/record/` (permission `playback`):

- `GET days?camera=&stream=&month=YYYY-MM` → days with video.
- `GET spans?camera=&stream=&from=&to=` → recorded spans, with the events
  in them (types and times).
- `GET segments?camera=&stream=&from=&to=` → the segments overlapping the
  range ("Segments"), whole: start, end, bytes, kind (`continuous`,
  `event`), the event types in each.
- `GET events?camera=&type=&from=&to=&limit=` → events, newest first or
  oldest first.
- `GET init?camera=&stream=&at=` and `GET fragments?camera=&stream=&from=&count=`
  → the MSE pieces (init segment, then fragments re-based from `from`).
- `GET export.mp4?camera=&stream=&from=&to=&gaps=keep|remove|split&layout=frag|faststart`
  → the file, streamed.
- `GET status` → targets, pools, sizes, oldest video per camera, rebuild
  progress, write rate, estimated days kept.
- `DELETE recordings?camera=&from=&to=` → frees the chunks wholly inside the
  range (permission `storage`).

## Configuration

New keys under `record` (the existing `path`, `on_full`, `schedule`,
`quota` keep their meaning; `segment` and `keep` belong to the old format
and go):

| Key | Default | Meaning |
|---|---|---|
| `chunk_mb` | 256 | Chunk size, MiB (4..1024); set when the pool is made |
| `block`, `block_min`, `block_mb` | `time`, 60, 1024 | A recording's segments: `block_min` minutes long, or `block_mb` MiB with `size` ("Segments") |
| `pool_mb` | 0 | The most the pool takes; 0: the target less the reserve. Grows, never shrinks |
| `fragment_s` | 4 | Longest fragment, seconds |
| `flush_s` | auto | 2 on disks and shares, 5 on flash |
| `pre_s`, `post_s` | 5, 10 | Event recording before and after |
| `cameras[].record_main`, `record_sub` | auto, stop | Record Mode of each stream: auto (the schedule), manual, stop (Storage, Record Mode, per channel) |
| `sub_share` | 0 | Percent of a full pool the sub-streams keep (0: no split); the file and the API only |
| `index_save_s` | 300 | Chunk table save interval |
| `images_pct` | 1 | The event images' share of the disk, percent ("Event images"); 0: none kept |

## Old recordings

The `CAMn_*.h264|h265` segments of earlier builds stay where they are and
are not part of the pool; Storage shows them, and they can be deleted
there. Setting up a pool on a disk that has them keeps them unless the
user formats. (Wrapping them into chunks is possible, their times coming
from the file names and the frame count, but not planned.)

The DVR boards' own inputs (`capture:N`, hi3520dv200's encoder) go into
the pool like the cameras, a recorded sub-stream (`record_sub`) being the
platform's second encoder at a quarter of the picture; `seg_writer` is no
longer used by the channels.

## Several targets

A recorder may record onto several disks and shares at once: the SATA
disk, USB disks and sticks, an NFS or SMB share. Each is a **target** with
a pool of its own as above (its own owner lock, chunk table, journal,
event log), and a writer thread and a background thread of its own, so a
slow or hung target (a share gone) never holds another up.

```yaml
record_targets:
  - id: sata
    disk: uuid:3f1c0b6e-9d0e-4b8b-a1f4-0c2d5e7a9b10    # its filesystem's UUID
    dir: rec                                            # the pool: <its mount point>/rec
  - id: usb1
    disk: uuid:89AB-CDEF
  - id: nas
    path: /mnt/nas/office/rec                           # a directory: the share "office"'s
    group: yard
    size_gb: 500                                        # the most it takes there
  - id: old
    disk: label:OLDNVR
    role: read-only                                     # playback only
record_groups:
  - name: main
    cameras: all                                        # main streams
    sub: "1,2,3,4,7,8"                                  # sub-streams
    snap: all                                           # snapshots
  - name: yard
    cameras: "5,6"
    sub: "5,6"
```

**A disk by what stays.** Disks are mounted at `/mnt/<device>`, and
devices are named in the order the kernel finds them: a USB stick found
before the SATA disk makes the disk `sdb` (seen on QEMU's `ssr621q`
machine), and a target at `/mnt/sda1/rec` would then record onto the
stick. A target names its disk instead: `uuid:` (its filesystem's UUID,
as `blkid` shows it: ext4 and XFS a UUID, FAT and exFAT the volume
serial `89AB-CDEF`, NTFS its serial), `label:`, or `dev:sda1` (the name,
which does not stay). vigild reads the UUIDs and labels from the
superblocks (`sys_disk_find`) and records into `dir` under wherever that
disk is mounted now; a target found at another mount point than before is
closed there and opened at the new place. A share, or a fixed mount, is a
`path`.

**A size of its own.** A pool takes all of its filesystem but the reserve
(or `record.pool_mb`, the same for every target), and makes its chunks
ahead (pre-allocation above), so on a share or a disk that holds other
things too it would take all the room there is. A target's `size_gb` (GB,
10^9 bytes; 0: none) is the most its pool takes there, whatever the
filesystem reports. Unlike `record.pool_mb` it also shrinks a pool:
lowered below what the pool holds, the pool is cut to it when the target
opens again (at once: a change remounts it), the chunk files past it
deleted with the video in them; chunks are numbered files, so the last ones
go, whichever video they held, and the log says how many
(`cut to its size, N MiB: n chunks deleted, m kept`; a chunk the place
would not delete stops the cut, the log says how far over the size the
pool stays, and the next mount cuts it again). A pool is two chunks at
least, a size under that too. Raised again, the pool grows as before.
Once the pool is full at its size it is a ring like any other: the oldest
chunks are overwritten (on_full, above), so the target's recordings, and
Playback, reach back only as far as its size holds, and its `oldest` in
`GET /api/v1/record/status` moves on with them; recording does not stop.
That status shows the size as the target's `limit_bytes`. Disk Manager sets it (a click on the capacity of a
disk or share recorded onto), and so does the web's Disk Groups page.

**Groups.** A group is one ring over its targets for the streams
assigned to it (a target's `group`, empty: `main`), each channel's main
stream, sub-stream and snapshots set on their own:

- `cameras`: the channels whose **main stream** records here. A channel
  records in the first group that lists it; a channel in no group records
  in the group of the first record target.
- `sub`: the channels whose **sub-stream** (when it is recorded) records
  here. A channel in no group's `sub` records it beside its main stream,
  so a file written before groups had `sub` records as it did.
- `snap`: the channels whose **snapshots** are kept on this group's disks,
  in `snapshots` beside its first record target writing (`/mnt/sdb1/rec`:
  `/mnt/sdb1/snapshots`, `snap_where.c`). A channel in no group's `snap`,
  or while its group has no disk writing, keeps them where they went
  before: `snapshot.path`, else beside the first record target writing.
  The snapshot API and the AI page look in every such directory, and each
  is capped by `snapshot.max_mb` on its own; with a group's `snap` set,
  every pool leaves the snapshots' room. A group's destination of another
  kind (an FTP share's upload, later) is decided in `snap_where` alone.

Each is a list of channels (`"1,3"`), `all`, or empty. With no
`record_groups`, everything records into every target. Storage > Disk
Groups (the screen's and the web page's) makes, renames and deletes the
groups, puts each disk and share in one, and sets every channel the
platform has (one without a camera too) in a table: Main stream,
Sub-stream, Snapshots, and Copy where there is a redundant group; moving a
channel's main stream takes its sub-stream and snapshots along where they
were with it.

- **Balance**: when a stream needs a new chunk (the one it fills is full,
  or it starts), the group's target with the most free chunks takes it;
  with equal room the target it is on keeps it. One camera alone goes
  back and forth between two empty disks; several spread over them.
- **One ring**: when no target of the group has a free chunk, the
  target whose oldest chunk is the group's oldest takes the stream, and
  reuses that chunk: the group's oldest video goes first, whichever disk
  holds it. `record.on_full: stop` stops when the whole group is full.
- **Hand-over**: the stream moves at the keyframe that opens the chunk,
  with its clock (rec_pool's time mapping), so its times run on without a
  jump: the spans show one recording across the targets, and an export
  reads it fragment by fragment from both.
- **Quotas** (`quota[]`) are split between a group's targets in
  proportion to their size, so a quota's cameras keep what it says across
  the group (a quota whose cameras record into different groups applies
  in each group to the cameras there).

**Roles.** `record` (the default); `redundant`: a group whose targets are
all redundant holds a second copy of the cameras it lists (`cameras:
all` for every one): their AUs are queued to both groups, each with its
own queue, so a slow copy drops its own frames, never the first copy's;
`read-only`: mounted for playback whoever owns it (another recorder's
disk, an old pool), nothing created or written, in no group.

**A target that goes away** (its disk not found any more, its mount point
on the root filesystem, the disk mounted elsewhere, three writes failing
within the check) is **offline**: its files are closed as a power cut
would close them, its streams look for another target of their group at
their next keyframe (a gap of at most a GOP), and the other targets and
groups go on untouched. Its chunk table stays in RAM: the calendar and the
timeline still show its recordings, while a plan over them leaves them out
and says so (`rec_plan_t.offline`; the API answers `503 disk offline`). It
is looked for every 10 s; when its disk is back it is mounted again and
recovered (the open chunks closed where the journal and the fragments
say), its video readable again, and new chunks go there again as the
balance says. Each target missing raises `no_disk`, each failing
`disk_error`, its name in the alarm's detail (`alarm.c`), while it lasts.

**Queries** are unchanged in shape: `rec_store_pool()` is a view over every
target's pool (`rec_pool_t.members`), and the queries merge the members'
answers in time order: days, spans (joined across targets), events (one
per event, though logged on every target of the camera's groups), plans
and sends (each piece read from its target: `rec_piece_t.src`,
`rec_piece_pool`). What is held twice (a redundant copy, the overlap of a
hand-over) is taken once. The playback on the screen, the browser's, the
exports and the backup jobs all read through them.

**Where, automatically**: no directory is set on the screen or the web
page. A disk, array or share set to Record in Disk Manager becomes a
target whose pool is in a directory on it (`dir`, `rec`: `/mnt/sda1/rec`,
`/mnt/nas/<name>/rec`), so a fresh install records as soon as one disk is
set to Record (`raid_e2e` does exactly that: `record.path` empty, one
target by its UUID). Only disks (SATA, USB block devices) and network
shares are recorded onto, never the recorder's own flash.
`record.allow_rootfs` is for the host tests only, which record into the
build tree.

**record.path** stays for older files: with no `record_targets`, it is the
one target, named `main`, in one group with every camera, the pool the
same as before. The logs and the snapshots go beside it (else beside the
first target writing). Disk Manager's first change (Record, Read only,
Remove) turns it into the target `main` on its disk's UUID; removing the
last target empties `record.path` too. No page shows or sets it.

**With sub-streams** ("Sub-streams" below): a camera's two streams
are routed each on its own, so its main and its sub-stream may be on
different targets of its group, or in different groups (`sub` above);
each goes to its own group (and its redundant copy: a redundant group's
`sub`, else its main stream's copy). Each pool keeps `record.sub_share` inside itself, as
one pool does; the ring of a kind goes across the group: with the share
set, a stream that finds no free chunk in the group goes to the target
whose oldest chunk *of its own kind* is the group's oldest of that kind
(without it, the oldest of any kind). A sub-stream gives up first in its
target's queue (three quarters of it). The quotas, the main streams'
and the sub-streams', are split between a group's targets by their
size. `record/status` sums every target: `streams.main` and
`streams.sub`, each camera's `dropped` (both lanes), the store's `log`;
each of `targets[]` has its own `streams` and `sub_share`.

**Measured** (QEMU's `ssr621q` machine, not a board): four NETIP
cameras (720p 15 fps, ~2.6 Mbit/s) into an IDE disk and a USB disk
(`usb-storage`, which the kernel found first: `sda`, the IDE disk `sdb`),
each named by its UUID, 256 MiB pools of 32 MiB chunks, one group. The
ring went round across both (the IDE disk's oldest went, then the USB
disk's, the group's oldest). The USB disk pulled (the monitor's
`device_del`) while idle: offline within 3 s, `no_disk` raised, nothing
else stopped. Pulled while three cameras wrote to it: its writes failed,
it went offline (`disk_error`, then `no_disk` once its mount was gone),
and the three cameras went on on the IDE disk after 2 s each, the fourth
without a gap. Put back (`device_add`): the automount mounted it, the
store found it by its UUID, recovered its open chunks and wrote to it
again; exports across the cut (2 250 and 6 060 frames) decoded without
an error. A power cut (QEMU killed) and the reboot: both pools back. The
emulated USB disk wrote about 1 MB/s with the guest's CPU saturated, so
three cameras on it dropped a few frames; the balance goes by room, not
by a disk's speed.

**Status**: `GET /api/v1/record/status` lists `targets[]` and `groups[]`
([api.md](api.md#recordings)); Storage, Disk Manager shows each target
with its role, group, state, its disk's SMART verdict, use, and under its
row the span of its video (`oldest` to `newest`, from the chunk table);
Disk Groups puts targets in groups and each channel's streams and
snapshots in one ([ui.md](ui.md)).

## Phases

1. **Store**: pool, chunk format, writer thread, journal, index, recovery
   and rebuild, quotas and the ring, the owner lock; the `record/` read
   API (days, spans, events, init, fragments, status) and fMP4 export;
   continuous recording of the main stream replacing `seg_writer` on
   SigmaStar. Tests: format round-trip, power cut at every write point
   (truncated chunk, torn journal and table), rebuild equals the index,
   ring and quota order, a 24 h range export across chunks with gaps.
2. **Playback**: on the screen (timeline, calendar, speeds, four cameras)
   and in the browser (MSE player in the web UI, sub-stream and keyframe
   modes), classic MP4 export, export to USB and shares (built: the
   backup jobs, fMP4 only so far).
3. **Events**: camera events (NETIP alarms, ONVIF events) into the log and
   the timeline, event recording with pre/post (built: "Pre and post"
   below), search by type. The alarm rules' record action (`alarm_record`
   in `main.c`, `rec_sched_alarm`: the motion slots keep recording until
   the alarm's end plus `alarm_actions.record_post`) starts and ends such
   a recording like a camera's own detection.
4. **More**: sub-stream recording (built: "Sub-streams"), RTSP playback
   and ONVIF Profile G (built: "To other clients"), audio, several
   targets (built: "Several targets"), flash wear estimates.

## Sub-streams

Every camera's two streams are connected all the time (the main one for
recording and large tiles, the sub-stream for small ones), so recording
the sub-stream too costs no connection, only disk. It buys:

- playback over slow links: 0.5-1 Mbit/s instead of 4 or more;
- four cameras played at once on the SSR621Q's four decoders, smoothly;
- a low-resolution copy kept longer than the full one;
- H.264 for a browser when the main stream is H.265 (the player asks
  `MediaSource.isTypeSupported` and falls back to `stream=sub`).

**Auto** (playback of several cameras at once, on the screen and in a
browser, `rec_q_auto`): a camera's sub-stream where it has video at the
time, its main stream where only that has. It is decided per time, not
per day: a moment of sub-stream (Record Mode's Auto on and off at once:
a 40 ms span) is played for that moment, the main stream on either side
of it. Between recordings (playing on, or a time asked for with
nothing), the stream whose video comes first that way; at the same time
the sub-stream. A player of the screen (`PLAY_AUTO`) goes over from one
to the other as its clock crosses where that changes, forward and back,
its decoder opened again for the other's format; the browser's asks the
API (`stream=auto` on `record/init` and `record/fragments`), which
answers which one (`X-Vigil-Stream`) and cuts the fragments where the
other takes over (`X-Vigil-Format-Change` there: a new init). The spans
of either stream from the fragment tables within an hour of the time,
the chunk table beyond.

**Configuration**: `cameras[].record_sub` per camera, `auto` (by the
main stream's Record week), `manual` (always) or `stop` (the default;
changed without reconnecting; an older file's `on` is `auto`, `off`
`stop`), `record.sub_share` for the pool, and per quota
`quota[].sub_max_gb` and `sub_max_days` beside the main streams'
`max_gb` and `max_days`. On the screen: Storage, Record Mode (Sub stream,
per channel; a channel without a camera keeps it in its empty slot) and
Disk Quota (the limits); `sub_share` in the file or the API only.

**Writing**: the sub-stream's session hands its access units to the
store as stream 1 of the camera, through the same queue, writer, flush,
journal and recovery as the main stream; its chunks say `sub` in their
vgch, in the chunk table and in the journal, as the format always
allowed. The session never waits: the store copies the AU into its
queue, and a sub-stream may fill only three quarters of it, so a disk
that falls behind drops the sub-streams to their next keyframe first. A
change of the sub-stream's codec or size closes its chunk, as the main
stream's does. The schedule, the hold for disk work and the alarm rules'
record action apply to both streams alike (a motion slot records both
while a detection or an alarm lasts); a stream not recorded any more
tells the writer, so what follows is a new span.

**Sound**: the camera's sound is recorded with the pictures of each
stream that carries it (an audio track per chunk, a `traf` of it per
fragment, as for the main stream): the sub session hands the sub-stream's
own sound to the sub chunks, held back with its pictures and dropped
with them.

**Diagnosis**: `record/status` counts the AUs each camera's stream lost
for a full queue (`dropped`, per camera and stream and per kind) and
keeps the store's own last 32 lines (`log`: a drop and its end with how
much it cost, a recovery, an error). On the emulated SSR621Q the
kernel's display interrupt fills the syslog ring with debug lines and
vigild's own are gone within seconds; these stay.

**Events** go into the log once, pointing into the main stream's chunk
(the sub-stream's when the main one is not being written), and into the
vgix of every chunk being written for the camera, so a sub chunk that
outlives the main ones keeps its events, and a rebuild finds them there
(an event in both chunks comes back once).

**When the pool is full** (the order `pick_chunk` takes):

1. a stream that one more chunk would put its quota over its size
   (`max_gb`, `sub_max_gb`: what the quota's cameras keep of that kind
   together) reuses the oldest chunk of that kind among the quota's
   cameras, whichever of them recorded it;
2. else a free chunk is taken;
3. else, with `on_full: stop`, none: the stream stops, `disk full`;
4. else, with `record.sub_share` set, the pool is split between the two
   kinds of stream, every camera's main streams and every camera's
   sub-streams: a kind that one more chunk would put over its share
   (`sub_share` percent of the usable chunks for the sub-streams, the
   rest for the main streams) reuses its own oldest chunk, and a kind
   within its share takes the other kind's oldest. Each kind is a ring
   inside its share: the main streams' oldest go first while the
   sub-streams grow into theirs, and the sub-streams keep their days;
5. else (no split) the oldest closed chunk, whichever camera and stream.

The share a kind does not use is the other's: free chunks are taken
first, so with no sub-stream recorded the main streams fill the pool; a
sub-stream switched on later takes main chunks until it has its share. A
sub-stream at a fifth of its main stream's bitrate is kept as long as the
main stream with a share of 17 %, 2.5 times as long with 33 %, five times
with 50 %. Once a minute, a stream older than its days (`max_days`,
`sub_max_days`) frees those chunks, and a stream over its size (one
lowered meanwhile) frees its oldest down to it.

Why a share of the pool rather than "keep N days of sub-stream": a share
is bounded by construction (the main streams always keep the rest), needs
no rate estimate, and cannot starve the main streams when the sub-streams
run faster than expected; the days it gives show in the status (per
camera and stream, and `streams.sub.days_kept`), and `sub_max_days` caps
them.

**Reading**: days, spans, events, init, fragments and export take
`stream=sub`, unchanged; an export of a sub-stream is named
`CAM1_sub_….mp4`. `GET record/status` has `streams.main` and
`streams.sub` (chunks, bytes, write rate, span, days kept) and per camera
the main stream's figures at the top, as before, with `sub` beside them;
`DELETE record/recordings` takes `stream=`. `GET /api/v1/status` has each
channel's `sub_recording`, `sub_rec_state` and `sub_rec_bytes`.

**Tests**: `test_rec` records both streams of a camera (events in both
chunks, a sub-stream codec change closing its chunk, quotas per stream,
the order above with and without a split, a rebuild with the event in
both), and its power-cut scenario has both of a camera's streams open
(every one of its 4 347 writes cut, torn, with and without the unsynced
writes: nothing vouched for lost); `rec_sub_e2e` runs vigild with an
H.265 camera whose H.264 sub-stream is recorded, the pool split, the ring
gone round, the read API with `stream=sub` (exports checked with
ffprobe), a SIGKILL with both streams open, `record_sub` switched off
through the API, and `DELETE stream=sub`.

**Measured** (QEMU's `ssr621q` machine, not a board): four NETIP
cameras, 720p 15 fps main streams (~2.5 Mbit/s, one H.265) and 640x360
sub-streams (~0.45 Mbit/s) all recorded, into 16 MiB chunks of a 512 MiB
pool on ext4 with `sub_share: 40`. The ring went round with the main
streams kept about 4 minutes and the sub-streams about 14 (3.4 times as
long while they were still growing into their share; at a sixth of the
bitrate and 40 % the share holds about 3.8 times). vigild's CPU did not
differ beyond the emulator's own noise with the sub-streams recorded or
not (15-32 % of a core either way, sampled in turns of 90 s); its writer
thread used about half as much again (5 to 7.5 % of a core), and its
resident size stayed at 20 MiB, 27 MiB at most. The machine killed (a
power cut) with all eight streams open: after the reboot every stream's
chunk was recovered, 1.4 to 5.5 s lost before the cut (a flush of 2 s
and the fragment in progress), and an export of 300 s of a sub-stream
(16 MiB, H.264 and H.265) and of 60 s of a main stream decoded without an
error. While the emulator stalled on its host, the writer's queue
dropped AUs in bursts (none in quiet minutes).

## Phase 1 as built

Where the code settles what the design leaves open, or differs from it:

- **Configuration**: `chunk_mb` (4..1024), `pool_mb` (new: a pool's
  largest size; a pool grows to a larger value, never shrinks),
  `fragment_s`, `flush_s`, `index_save_s`; `pre_s` and `post_s` came
  with phase 3 ("Pre and post"), the sub-stream's settings later
  ("Sub-streams"). `segment` and `keep` are no longer used (a
  board's own inputs, `capture:N`, go into the pool too) and stay in the
  file only so that older ones load. The
  environment variable `VIGIL_REC_POOL_MB_MAX` caps every pool's size
  (the tests set it, so a `record.path` in a build tree never fills the
  build machine's disk).
- **Writing a fragment**: not a fragment at a time. A fragment's samples
  are written as they arrive (no GOP is held in RAM: sixteen cameras'
  would not fit in the SSR621Q's), into room kept before them for the
  moof (enough for 1.5 times the most samples a fragment of the stream
  has had, 32..1024); at the next keyframe (or `fragment_s`, or that room
  full) the moof and the mdat header are written into it, and a `free`
  box pads what the moof did not need. The pad begins `vgfr`, the chunk's
  use and the fragment's flags (key, gap, segment, event), so a tail scan
  knows a fragment of this use, whether it follows a gap and where a
  segment starts. Writes are not aligned.
- **vgch**: its 4 KiB hold the record twice, copy A (written when the
  chunk opens) at 64 and copy B (written when it closes) at 2048, in
  another sector: a torn rewrite of B leaves A. B counts only when it is
  of A's use.
- **Fragment entries** (16 B): start and duration in ms from the chunk's
  start, the moof's offset, the size of moof and mdat (28 bits) with four
  flag bits (starts with a keyframe, follows a gap, starts a segment,
  recorded for an event: "Segments"). Exact times are in the moofs.
- **Journal**: records are 32 B with the CRC seeded by the pool id and the
  table's generation; the journal is rewritten from its start at each
  save, never truncated, and a record of another generation never
  checks. Before a chunk is reused, its "open" record is appended and
  synced (write-ahead): a power cut never leaves the table saying a chunk
  holds what was already overwritten. Fragment records follow an
  `fdatasync` of the chunk, so the journal vouches only for data on the
  disk.
- **Recovery**: an open chunk is walked from the init segment; fragments
  past what the journal vouched for are kept only when their samples
  parse as length-prefixed NAL units (a moof can reach the disk before
  its data). A chunk whose header for this use never got written is free
  again; one that closed but whose close missed the journal is taken
  from its vgch. Recovered chunks are closed (flag "recovered"). A power
  cut at every one of the test scenario's 3 728 writes, torn, with and
  without the writes not yet synced, loses nothing vouched for
  (`tests/test_rec.c`, `REC_CUT_ALL=1`).
- **Rebuild**: while it runs, only chunks already read back are used or
  reused, and the table is not saved (a table saved half-way would hide
  the rest). A lost event log is refilled from the chunks' vgix.
- **Ring**: the oldest by start time; a stream that finds no chunk while
  the pool is still being made or rebuilt waits, it is not "disk full".
  A quota's size counts its cameras' chunks at their full size.
- **Room for the others on the disk**: the pool leaves, beside its
  reserve, what the logs keep beside the recording directory (`vigil-logs`:
  8 x 2 MiB of alarms, 4 x 512 KiB of operations) and, when the snapshots'
  directory is on the same filesystem (`snapshot.path` empty:
  `<record.path>/../snapshots`), `snapshot.max_mb` of it (1 GiB when it
  has no cap), at most a tenth of the disk. An existing pool keeps the
  chunks it was made with.
- **Disk work**: a format or an unmount from Storage holds recording off
  the disk (`channels_rec_hold`, which closes the pool and opens it again
  at `channels_rec_release`) beside the logs' `logs_hold`. Freeing chunks
  (`DELETE recordings`) and taking a pool over are the writer thread's
  work inside the pool and need no hold.
- **Two event logs, for now**: the pool's event log (per chunk, for the
  timeline and search) and the logs' alarm log (logs-viewer:
  what happened, for people) both take the camera event hub's edges.
  One may come to read the other later.
- **Random**: a new pool's id comes from the kernel (`vg_random_wait`, up
  to 5 s on the writer thread); if it is still not ready, from
  `VG_RAND_WEAK` (clocks, pid, counter), said in the log: the id is not a
  secret, it only has to differ from other pools'. A chunk's use number is
  a counter, not random.
- **Pre-allocation**: `posix_fallocate`; where it is not supported the
  file is filled with zeros 1 MiB at a time, resting three times as long
  as each write took (the core is POSIX: no I/O priorities).
- **Flush default**: from the mount (`nfs`, `cifs`, `smb3`... a share: 2 s)
  and the device's `/sys/class/block/*/queue/rotational` (`mmcblk*` and 0:
  flash, 5 s; else 2 s).
- **Queue**: 10 s of what came in over the last 10 s, at least 4 MiB and
  at most a share of the board's RAM: 1/8 of `MemTotal`, 24 MiB at most
  ([architecture.md](architecture.md#memory-budgets)).
- **Times**: sample times are the camera's, anchored to the wall clock
  and anchored again when they are more than 2 s off it. Arrival-time
  timestamps (NETIP) jitter with the network; without B-frames they are
  smoothed (each frame an average interval after the one before,
  corrected towards the camera's time by at most an eighth of an
  interval), so players see even frame durations. The interval is time
  over frames, measured over 2 s and more, so that it stays right when a
  camera's pictures come a second's worth at a time (a 4K one's behind
  each keyframe); 2 s without any is a hole and stays one. A chunk starts on a
  multiple of 100 us (9 ticks), so times convert exactly.
- **Events**: from the camera event hub (`cam_events.h`) as they begin
  and end: a record at the start, its duration at the stop; events going
  on when a pool is mounted begin then. The log holds 256 events per
  chunk (4 096 .. 4 M) and is searched by time with a binary search, not
  a per-day table: records go in at their start, so the log is in time
  order.
- **Owner lock**: the recorder's id is the MAC address of its first
  network interface by name (else its host name). Another recorder's
  pool (a disk moved from another box: its `vigil-rec.id` names another
  owner) is mounted read-only, by design: its recordings are played back,
  nothing is recorded onto it, and it is never written over without being
  asked. Its target's status says so (`foreign`, the other's `owner` and
  `owner_host`); Storage > Disk Manager's row, on the screen and the web,
  says "Another recorder's disk (*host*)", state *playback only*, with
  **Take over**, asked first (the recordings stay and play; from now on
  this recorder writes there, and when it is full the oldest recordings,
  the other's included, are overwritten). That, or
  `POST /api/v1/record/takeover[?target=]`, rewrites its `vigil-rec.id`
  and makes it ours (logged as `rec_takeover`). Until then the cameras
  that record only there raise `disk_error` (nothing is recorded: what
  that alarm's rules are for), its detail naming the target first
  (`sda1: another recorder's; CAM1, ...`); a quieter alarm of its own
  would silence the rules people have for `disk_error`. The models are
  still looked for on it, not downloaded to it (detection.md, "Models").
- **API** (docs/api.md, "Recordings"): times are Unix seconds with
  decimals. `fragments` re-bases to `base` (default: local midnight of
  `from`) and says where to go on (`X-Vigil-Next`, then `cont=1`).
  `export.mp4` knows its size ahead (`Content-Length`) and carries a
  `sidx` after its init segment and the duration in `mvhd`/`tkhd`/`mehd`
  (without them Chrome took the first fragment's length for the file's); `gaps=split`
  answers a list of one URL per span; `gaps=remove` has no subtitle track
  with the real times yet; a change of format ends the file there
  (`X-Vigil-Format-Change`); `layout=faststart` is phase 2 (501).
  `DELETE recordings` is there already.
- **Status**: a channel is "recording" while data goes into an open chunk
  (written within the last 3 s), not merely while one is open.
- **Old recordings**: the `CAMn_*` files are left alone; showing them in
  Storage and deleting them there is for phase 2.
- **Measured** (QEMU's `ssr621q` machine, not a board; a rough proxy):
  four NETIP cameras at 720p 15 fps (~2.6 Mbit/s each) into an ext4 disk,
  32 MiB chunks, a 384 MiB pool that went round in ten minutes: vigild at
  12 % of one core (decoding included) and 8.5-9 MiB resident, nothing
  dropped. The guest killed (a power cut) and booted again: the open
  chunks were recovered, 0.1 to 2.1 s lost before the cut (flush 2 s), a
  155 s export across chunks read 2 340 frames without an error. The
  writer alone (`test_rec --bench`) wrote 16 streams of 4 Mbit/s there at
  11 times real time, 9 % of a core at real time. On the build host the
  calendar and a day's timeline on a 32 000-chunk table take 0.1-0.3 ms.

## Phase 2: the screen's playback as built

PLAYBACK ([ui.md](ui.md#playback)) on the store, with the API untouched:

- **The player** (`src/core/playback.c`, `playback.h`) is the core's,
  not the UI's: up to four tracks (a camera's main or sub-stream each) on
  one clock, into whatever decoders the caller gives it, so a later
  reader of the same kind (RTSP playback, a VMS) can use it. A reader
  thread reads fragments with `rec_q_plan` (windows of 32 fragments,
  joined across chunks; a format change opens the decoder again) and
  `rec_q_read` (one fragment, or its first sample only), about 3 s of
  real time ahead of the clock and at most 4 MiB per track, the track
  furthest behind first; samples become Annex-B access units again, the
  init segment's parameter sets before each keyframe (`mp4_init_track`).
  A feeder thread moves the clock and sends each picture when the clock
  reaches its decode time.
- **Sync**: one clock for every track. A track whose reader has not
  produced what the clock has reached holds the clock there (the slowest
  gates the rest); a track with nothing recorded at the clock holds
  nothing and says "no recording". When no track has anything within
  2 s, the clock jumps to the next video of any of them, and says so.
- **Speeds**: in quarters, 1/4x to 4x every picture at the pace. 8x to
  64x (`PLAY_FULL_MAX`) send every picture too, when the clock reaches
  it, unless the keyframes alone come at 16 a second or more on every
  track (`PLAY_KEYS_SMOOTH`, each track's GOP as read: from 32x with 2 s
  between keyframes, 16x with 1 s), which looks as smooth (a timelapse)
  for a fraction of the decoding and the reading, and then only they are
  sent; else every picture: a timelapse rather than jumps, the decoder decoding 8 to 64 times
  the camera's rate (at 25 fps, 64x is 1600 pictures a second) and the
  display showing the newest at its own rate. The feeder measures, with
  every picture it sends, how far the pictures trail the clock that speed
  would give since the first (in real time: a lagging decoder's send
  blocks, a reader that cannot read fast enough holds the clock); past
  1 s, or after three pictures a decoder refused, it says so in the log
  and goes on with keyframes from the clock, and that speed and the
  faster ones stay keyframes (`play_status_t.fell_back`, "64x
  keyframes" on the page) until the tracks change; a slower speed tries
  every picture again. 128x and -1x to -128x (reverse) send only the
  keyframe each fragment starts with (fragments are GOPs), and of those
  at most sixteen a second per track (`PLAY_KEYS_PER_S`): at 128x with
  1 s GOPs, one in 8.
  Reverse reads windows of time before the clock (2 minutes, widened
  when empty, up to a month) from their end. Reading every picture at
  64x reads 64 s of the stream a second (a 4 Mbit/s main stream: 32 MB/s
  off the disk beside the recording). The speed never changes the
  stream: the one chosen (or Auto's, by the cameras playing) is played,
  every picture or keyframes.
- **Steps**: paused, forward sends the next picture of any track; back
  seeks to just before the newest picture shown, which decodes from the
  GOP's keyframe up to it. The platforms put on the screen what they
  decode, so those pictures flash by; a decoder that could decode
  without showing would hide them.
- **Seeks** start at the keyframe at or before the time and send every
  picture up to it at once (the decoder catches up), then the pace; the
  decoders stay open across seeks.
- **Decoders**: HAL channels 0..3 (the display's input ports are the
  HAL's channel numbers, so playback has no channels of its own): the
  live view lends them (`channels_lend`) and hides its tiles while the
  page is open, and gets them back from its GOP caches when it closes.
  Recording goes on throughout.
- **Reading off the UI thread**: the calendar's days come from the chunk
  table in RAM (`rec_q_days`); a day's spans and events (which may read
  fragment tables and the event log) from a thread of the app's bridge;
  the video from the reader. The reader and that thread lower their I/O
  priority to the lowest best-effort level (`ioprio_set`, in the app: the
  core is POSIX), below the writer.
- **A still** of the picture shown is the decoder's next picture
  (`hal_display_still`); paused, the bridge has the player decode the
  picture again every 400 ms until the snapshot is taken.
- **Days**: `rec_q_days` marks every day a chunk's start and end span; a
  chunk with a gap across midnight (a stream that stopped and came back
  within the minute an idle chunk stays open) marks the days in between
  too. The spans of a day are exact.
- **Measured** (QEMU's `ssr621q` machine, not a board; a loaded build
  host): four NETIP cameras at 720p 15 fps (~2.6 Mbit/s each) recorded
  for 16 minutes into 32 MiB chunks, events injected through the API
  every 30 s, one camera off for 106 s. On the page: the gap jumped with
  its note; 4x moved 20 s of video in about 5 s, 8x 40 s, 64x 192 s in
  about 3 s, -8x 32 s back in about 4 s; forward steps one picture each
  (the fake cameras number their pictures); the four cameras played
  together on the 2x2, each row with its spans and events. The recording
  went on without a gap through one- and four-camera playback and back
  (one span per camera, nothing dropped). vigild took about 0.94 of one
  core with four main streams playing and four cameras recording, 0.57
  with the live 2x2 instead; the player's two threads about 3 % of a core
  each, the page's UI thread about 18 % (the timeline redrawn as the
  clock moves). 21 MiB resident either way. Effects of the emulation, not
  of vigild: a decoder takes seconds to make there, so the live pictures
  were back about 14 s after closing the page (the GOP caches replay as
  soon as the decoders exist); the emulated display shows the picture
  before the newest decoded one, so a paused picture is one behind the
  clock there, and the first step back after steps forward showed a
  picture the decoder still held; a playback still was the decoder's
  newest picture, named after the recorded moment.
- **Sound**: a chunk's audio track (track 2 of each fragment) is read
  with the pictures; at 1x going forward the feeder hands one camera's
  frames, on the clock, to the HDMI output's one sound (`audio_out_feed`:
  decoded and resampled as a live camera's; the live choice back when
  playback ends). Other speeds, pauses and seeks break it off.
- **Back up** from the timeline: In..Out of a camera's stream to the
  video backup's jobs (`ui_vbackup_range`).
- **Frame steps** log what was sent (pictures, times, the place after the
  keyframe) and what was shown before, for judging a board's decoder
  against the emulated one, which shows the picture before the newest.
- **Several targets**: the player reads the store's view over every
  target (`rec_store_pool`), each fragment from the target that holds it
  (`rec_piece_pool`). Video on a target gone offline is not read: a
  camera whose clock falls into it says "Disk offline" (the plan's
  `REC_PLAN_OFFLINE_FIRST`) and the clock goes on to what can be read,
  as over a gap; the timeline still shows its spans.
- **Sub-streams** (`record_sub`): Auto, when two to four cameras play,
  plays a camera's sub-stream where it has video at the time and its main
  stream where only that has (see "Auto" below); its track draws both
  streams' spans alike.
- **Not yet**: the browser's player (the web UI).

## Pre and post

Event recording as built (phase 3). In a half hour of a channel's Record
week whose event rows are on (`rec_sched.h`), the camera records while an
event of one of those kinds goes on: motion (`motion`); a person, a face,
a vehicle, an animal, a line crossed, a field entered (`ai`); its alarm
input or another alarm it raises, or an alarm rule's record action
(`alarm`); a POS terminal's sale (`pos`: nothing reports one yet, the row
never fires). An older file's motion-only slot (`M`) is the motion, AI
and alarm rows together, as it was. The recording reaches back
`record.pre_s` before and goes on `record.post_s` after:

- **The buffer** (`src/core/rec_pre.c`, a stage in front of the store's
  queue): a stream that waits for an event hands its AUs to the store
  with `rec_store_pre` instead of `rec_store_put`. Each AU is converted
  to the writer's form once (`rec_au_from`: length-prefixed NAL units, the
  parameter sets beside them) and kept as a queue item with the time it
  came. The buffer starts at a keyframe and keeps the newest keyframe at
  least `pre_s` old and everything after it: `pre_s` to `pre_s` plus one
  GOP before the event (`pre_s` 0..30).
- **Event start** (a detection begins, an alarm's record action, a
  continuous slot begins): the channel looks at the schedule again at
  once (`rec_sched_gen`), and its next `rec_store_put` splices the buffer
  into the queue ahead of that AU, without a copy. The writer stamps each
  AU with the time it came (`wall_us`) and the camera's timestamps, so the
  span starts `pre_s` before the event and the chunk's timeline stays
  continuous and monotonic. What a flush adds to the queue does not count
  against the live AUs' limit (a flush never makes a stream drop), but is
  bounded by the queue's most (its budget) until the writer takes it (a disk that does
  not keep up loses the buffer, not the live stream).
- **Post**: after the camera's last event of a kind ends, that kind's
  rows go on recording `record.post_s` (default 10; `rec_sched_events`,
  per kind, to the second). An alarm rule's record action keeps its own
  `alarm_actions.record_post` (default 30, for the cameras it names,
  which may not be the one that reported): the two are separate settings
  and the later end counts.
- **Stopping**: a stream that stops being recorded (the post is over,
  continuous to motion-only) records its GOP to its end, then the writer
  closes the fragment without a gap (`REC_ITEM_PAUSE`, `rec_pool_pause`:
  the clock and the chunk kept) and the buffer starts at that keyframe.
  Flushed while it still holds every AU since (nothing let go), the
  recording goes on as one span: overlapping events are one recording,
  and events whose gap (the first one's post end to the next one's start)
  is shorter than `pre_s` are too, which is two events closer than
  `pre_s` + `post_s`. Once the buffer has let a GOP go, a flush begins
  with a break (a gap: a new span). Continuous to motion-only to
  continuous writes every frame once: the buffer only ever holds what
  was not recorded.
- **Events in their spans**: an event that begins while its camera is not
  recorded is logged with no chunk at once (`recorded` false for now);
  when the flushed recording reaches its start (within 2 s), the record
  is rewritten with the chunk and fragment it falls in and goes into that
  chunk's `vgix`. So an event's mark lies inside its span, after `pre_s`
  of video, in the log and in the chunk.
- **Memory**: all buffers together within a budget of their own, 1/16 of
  the board's RAM and 16 MiB at most
  ([architecture.md](architecture.md#memory-budgets)), beside the GOP
  caches' (also 1/16, 24 MiB at most): a decoder's GOP (a live
  view's switch) and a buffer never take each other's room. Four 4 Mbit/s
  main streams with 2 s GOPs need about 14 MiB for 5 s; sixteen would need
  56 MiB. The budget rises, up to 1/8 of the RAM and 24 MiB (what a target's
  queue takes of flushed pre-record), to what the
  waiting streams need to keep their current GOP each (each one's last
  GOP measured between its keyframes, plus a keyframe): a 128 MB board's
  7.5 MiB would otherwise cost eight such cameras the start of their
  event clips. Over the cap the stream holding the most gives up its oldest GOP
  (then the next biggest...), so the busiest cameras get less than
  `pre_s` first (sixteen such cameras keep about two seconds); said once
  in the log (`rec: the pre-record buffers are over their ...`), again
  only after a minute well within it. When not even each stream's
  current GOP fits, the biggest buffer goes whole until its next
  keyframe. `GET record/status` says what they hold (`pre`).
- **Why not the GOP cache**: the design above meant to stretch
  `gop_cache.c` over `pre_s` seconds, to keep one copy. As built, the
  pre-record buffer is a copy of its own: the GOP cache holds AUs as they
  came (Annex-B), the writer wants them converted, and converting a 5 s
  buffer at the event's moment would copy it again exactly when many
  cameras trigger at once (an alarm input wired to all of them); a
  camera's main stream has a GOP cache only while it is on screen (four
  of sixteen on the SSR621Q), so arming it would make one anyway; and the
  GOP cache is one contiguous GOP, where a buffer drops GOPs from its
  front. What is held twice is the current GOP of a main stream that is
  on screen and waiting for an event.
- **Sound**: a camera's audio frames (track 2, "The sound") go into the
  buffer beside its pictures, in the order they came (none before the
  first keyframe kept), leave with the GOP they follow when it is let
  go, and are flushed with them (`rec_store_pre_audio`); the GOP that ends
  a recording takes its sound to its end too. A recording has its sound
  from its first picture.
- **Sub-streams**: the buffer is per stream (camera and main/sub): a
  recorded sub-stream (`record_sub` `auto`) has its own, with the main
  stream's schedule, post and events, so both streams' recordings start and end
  together; its sound goes with it.
- **Several targets**: the buffers sit in front of the targets' queues.
  A flush goes the way the stream's live AUs go: onto the target the
  stream is routed to in its group (one is chosen at the buffer's
  keyframe when it has none), and a copy onto its redundant group's when
  the camera has one; the pause and the break go to the targets the
  stream is on. What a flush queues on a target is outside that target's
  live limit and within the queue's most until its writer takes it; over
  that, the stream drops to its next keyframe there. A stream that moves
  to another target at a new chunk takes its flushed AUs with it. The
  queries merge the targets' event logs, and an event counts as recorded
  when any of them recorded it.
- **Measured** (QEMU's `ssr621q` machine, not a board): four NETIP
  cameras at 720p 15 fps, 2 s GOPs, ~2.6 Mbit/s, all in motion-only hours
  (`pre_s` 5, `post_s` 10): the four buffers hold 7.1 MiB (8.6 MiB at their
  peak, nothing trimmed), vigild 16.4 MiB resident against 8.5-9 MiB
  recording continuously. Motion through the API: recordings start 5.3 to
  7.0 s before their events (5 s and up to a GOP, the arrival times'
  jitter), end 11.4 s after (the post, to the second, and the GOP's end);
  two events 13 s apart (the first one's post over 3 s before the second)
  are one recording of 56 s whose export has its 840 frames at 15.0 fps,
  none twice and no hole; two 32 s apart are two. A camera switched
  continuous, motion only for 5 s, continuous again: one span, 570 frames
  in 38 s.
- **Tests**: `tests/test_rec.c` (the buffer's contents, the flush, the
  pause, the cap, sound; a store fed 90 s of two cameras with events, one
  with its sub-stream and sound, first into one target, then into two
  targets of a group with a redundant copy: the spans of both streams and
  of the copy, the events in them, the exports' frames and sound counted
  with ffprobe) and `tests/prepost_test.py` (vigild with fake NETIP
  cameras on two targets and a redundant one, a sub-stream recorded,
  events through the API, a continuous camera switched to motion only and
  back).


## Uploads to FTP

An FTP share (`nas[]` with `type: ftp`; [management.md](management.md#network-storage))
is where copies go, not a disk: the boards have no FTP filesystem and no
FUSE to record onto one. `src/core/nas_up.c` uploads, through vigild's own
client (`src/core/ftp.c`: EPSV, else PASV to the control connection's
server whatever address it names; binary; each folder of the path made).

What goes is each share's choice, for video and snapshots apart: the
channels (`video_cameras`, `snapshot_cameras`: `"1,3"`, `"all"`, or `""`
for none; every channel the recorder has can be ticked, a camera there
or not yet) and, of those, the kinds of event, the Schedule's
(`video_events`, `snapshot_events`: any of `continuous`, `motion`,
`alarm`, `ai`, `pos`). A new share takes every channel's event clips
and every snapshot.

```yaml
nas:
  - name: cloud
    type: ftp
    server: ftp.example.org
    path: /nvr
    user: nvr
    password: "enc:v1:..."
    video_cameras: "1,3"
    video_events: continuous,motion,ai
    snapshot_cameras: all
    snapshot_events: motion,alarm,ai,pos
```

- **Snapshots**: each one saved of a ticked channel, read from the
  snapshot directory when its turn comes, when its cause is ticked:
  *Continuous*, the Snapshot week's pictures every `snapshot.interval`
  (named `schedule`); *Motion*, *Alarm*, *AI*, *POS*, the pictures taken
  for that event, by the Snapshot week's event rows or an alarm rule's
  snapshot action (a camera's event by its kind as the schedule maps it:
  a person, a face, a vehicle, an animal, a line crossed, a field entered
  are AI; a plate is AI; the alarm input, another camera alarm, video
  loss, tampering and the recorder's own alarms are Alarm). A snapshot
  taken by hand (the live view, playback, the API) goes for a ticked
  channel whatever kinds are ticked: someone asked for that picture.
- **Event clips** (video, the event kinds): when a camera's events have
  ended and `record.post_s` gone by (and 5 s more for the writer to reach
  the store), the MP4 of `record.pre_s` before they began to
  `record.post_s` after they ended, from the main stream, to each share
  that ticks the channel and one of the kinds in it. The kinds are the
  Schedule's event rows': Motion the camera's motion, AI what it
  recognised (a person, a face, a vehicle, an animal, a line crossed, a
  field entered), Alarm its alarm input or another alarm it raises, and
  an alarm rule's record action (that clip goes on until the rule's
  record time ends, if that is later than the post); POS, nothing reports
  it yet. An event that starts again within the post is the same clip
  (of every kind in it, named after the first one the share ticks), and
  one that goes on is cut every 10 minutes. Nothing recorded then (a
  channel not recording, the ring took it): no file.
- **Continuous** (video): the recording itself, in pieces cut on the
  clock, every `record.block_min` minutes when the recording's blocks are
  by time (`record.block: time`), else every hour, counted from local
  midnight (on the hour for 60), each sent once it has ended (and 5 s
  more), for the ticked channels that have a camera. A piece of a channel
  that recorded nothing then makes no file; one that recorded a part has
  that part.

Clips are read from the store as a backup reads it (fragmented MP4) and
written straight into the data connection: never held in memory or
written to a disk.

An older file's `upload_snapshots` and `upload_events` are read as the
lists: on is every channel and the kinds they uploaded (snapshots: all
five; event clips: motion and AI), off is no channel (the kinds kept for
when one is ticked); the file is written anew with the lists.

Where (local time; `<why>` the snapshot's kind, the event that began the
clip, or `continuous`):

```
<path>/chNN/YYYY-MM-DD/HHMMSS-mmm_<why>.jpg       a snapshot
<path>/chNN/YYYY-MM-DD/HHMMSS-HHMMSS_<why>.mp4    a clip (start-end)
```

One thread does the uploads, one share's session at a time, from a queue
of 64 (full: the oldest goes, logged): recording, the screen and the API
never wait for a server. A server that cannot be reached or will not log
in holds that share's files, tried again after 5 s, 15 s, 45 s, ... at
most 5 minutes; a file the server refuses is tried 5 times, 5 s, 10 s,
15 s ... apart, then given up (logged). A transfer that fails half way
is deleted on the server. Each share's state (logged in, files sent,
waiting and given up, the last failure) is its row on Network Storage
and `upload` in `GET /api/v1/storage/nas`; two sessions in a row that
cannot get in are the `nas_lost` alarm. Other parts of vigild queue
their own files with `nas_up_file` and `nas_up_clip` (a file or a range
of the store, to a share, under a name).

Tests: `test_ftp` (the client, the configuration and the older keys,
the uploads by channel and kind, the continuous pieces, and the Test
button against a small FTP server of the test's own).

## Event images

The pictures a camera sends with its AI detections: a NETIP camera's AI
push (XM's `OPIntelAnalysePushImg`, which OpenIPC majestic implements:
[api.md](api.md#camera-events)) brings, per detection, the whole frame
and the target (a car and its plate, a person, a face; from OpenIPC
majestic the car's close-up, and the plate's own picture as well) with what the
camera says of them. They are neither video nor snapshots: a chunk holds
one camera's stream and is reused whole, and the snapshot directory's
names are its only index. So they get a share of the recording disk of
their own, as the owner asked for in place of a partition: recorders here
seldom have partitions, so a quota, `record.images_pct` (1 % by default,
0..20, 0: none kept).

**Where.** `vigil-images` beside the recording directory, on its disk,
as the logs are (`/mnt/sda1/rec` → `/mnt/sda1/vigil-images`; inside it
when its parent is another filesystem, a share's mount point: so on an
NFS or SMB target it is on the share). With several targets, beside the
first one recording (`rec_store_main_dir`), as the logs and snapshots.
Never on the flash or a RAM disk (`rec_place.h`), and nothing is written
while the disk is held for work (an unmount, a format).

```
vigil-images/
  days                  "#vigil-images 1", then "YYYYMMDD <bytes> <detections>" a day; rewritten whole
  2026/11/29/
    index               a line per detection, appended
    pics                the day's pictures, appended: each detection's
                        whole frame, as the camera sent it, then its target,
                        then the plate's own picture
    pics.1, pics.2 ...  the next ones: a pack is a sixteenth of the room,
                        1 to 64 MiB
```

A day's pictures are a few files, not a file each: a plate camera's
17,000 pictures a day would take as many inodes (a disk made with an
inode per 4 MiB ran out in a week) and, on exFAT, a cluster each. Days
written before the pack (`000012-f.jpg`, `000012-t.jpg`, a file each)
are read as they are.

An index line is tab-separated text, readable on a PC: seq, time (Unix
ms), camera, kind (`plate`, `human`, `face`, `vehicle`), the pictures kept
(1 the frame, 2 the target, 4 the plate's own: their sum), the
frame's and the target's bytes, width and height, the
target's box in the frame (x y w h), confidence, plate colour, the
camera's object id, the plate, the camera's word for the detection, the
unconfirmed mark, the frame's offset in its pack plus the pack's number
<< 40 (the target right after it, then the plate; -1 or none: a file
each), the plate's own picture's bytes, width and height (0 or none: none). A pack's
number is not used again that day. A
detection's id is its day and seq (`20261129000012`): the API and the
screen go from an id to its day's index and its files without listing a
directory. A line torn by a power cut (no newline) is not read, and the
next one starts on a line of its own; a picture written whose line was
not is dropped with its day. The pictures are written before their line:
a power cut leaves at most bytes in the pack no line points to, and a
write that fails is cut off again.

**Room.** The share is `images_pct` of the filesystem. A pool made or
grown on that disk leaves it free beside its reserve, as it does the
logs' and the snapshots' room (`rec_pool_cfg_t.images_pct`, `others_of`);
every recording target keeps it, since the images move to the next one
when the first goes. A pool made before the share is **not** made
smaller (its chunks are not shrunk or dropped): the share is then what is
free beside it, at most `images_pct`, never past the pool's reserve (2 %
of the disk; 1 % where the filesystem itself holds back 2 % or more, as
ext4 does for root: the disk is then far from full anyway). The
pool's mount says so (`the pool keeps its N chunks; the event images'
share (1 %) has what is free beside them, M MiB`), and so does the
status (`images.why`, the Storage page). When a detection's pictures
would pass that limit, the oldest pack goes, whichever day's: today's
too when a busy day fills the room alone, so the newest pictures are
always kept. A day goes, with its directory, when its last pack does;
until then its lines stay, without pictures. Only a detection larger than
all of the room is not kept (`dropped`). For the
disk's files (inodes): the pictures are small, tens of KiB, so a disk
with few inodes runs out of files before bytes (one made with an inode
per 4 MiB had 119264 on 500 GB, a week of a plate camera's pictures).
While fewer than 2 % of the disk's files (256 at least) would be left
for the rest, the oldest day goes, never the day being written; a filesystem that does not count
files is not limited so.

**Restarts.** The days file holds each day's bytes and count; at start
the newest day is counted again from its index (it may have grown after
the file was written), and without the file every day is counted from the
directories. A detection's number goes on from its day's last.

**Who writes.** `src/core/ai_img.c`: the camera's connection hands a
detection to `ai_img_report` (any thread), which reports its plate to
the plate hub (`plate.h`, origin `netip`) or its kind to the camera
events (a person, a face, a vehicle: a moment), and queues the pictures
(16 detections or 24 MiB at most; past that they are dropped and
counted) for a writer thread of its own, so a camera's thread never
waits for the disk. A camera pushes a detection for every frame it tracks
it in: the same plate (as the plate hub compares them) or the same object
id from the same camera within 30 s, or a detection without either
within 5 s, keeps no new pictures.

**Who reads.** The AI page's searches and PLAYBACK tie each event to its
pictures (`ai_events_images`: the same camera and kind from 2 s before
the event to its end, at least 10 s; a plate by its text within 30 s;
a `PlateDetect` alarm's vehicle event takes its plate's), the API serves
them ([api.md](api.md#event-images)), and the screen shows them
([ui.md](ui.md#ai)). Readers read the index files themselves: one day's
index is a few hundred KiB for thousands of detections.

**Snapshots stay where they are.** The camera snapshots taken on events
(the Snapshot weeks) and by hand keep their own directory, cap and API:
`snapshot.path` may point at another disk or a USB stick, their names
are the index `GET /api/v1/snapshots` lists and mails attach, and the
pool already leaves their cap free (`snapshot.max_mb`). Moving them under
the images share would change all of that for no gain in room; the two
sit side by side on the disk, each with its own limit.

**Tests.** `test_rec` (`test_images_store`: the index, the ids, a torn
line, a restart with and without the days file, the oldest day going;
`test_images_ring`: a day larger than the room keeps its newest pictures; `test_pool_images_share`: a new pool leaving the
share, an older one not made smaller; the AI searches tying plates and
events to their pictures); `test_core` (the push records and their
pairing); `aiimg_e2e` (two fake NETIP cameras pushing, vigild keeping and
serving the pictures, a restart).

### Without a disk

A recorder with no recording disk, or only a read-only one, has nowhere for
any of these. The last 64
detections (motion alone is not one) are then kept in memory with one small
picture each, 2 MB together at most (`src/core/ev_ram.c`): the target the
camera sent, else the recorder's picture of that moment. They have a
snapshot's name, so Event search, the AI events beside the live view and
`GET /api/v1/snapshots/<file>` find them as any other; the plates read are
in Event search too. A restart forgets them.

With a recording disk the same is done for a camera that is not recorded
when it reports something: there is no recording to make a picture from, so
the recorder's picture of that moment is kept in memory. Pictures the camera
sends itself, and plates', are on the disk as any other's.

## Lost things

When did a thing go: a box drawn round it on a recorded picture of one
camera, and that camera's recording searched over a stretch of time for
when the box stopped looking like it (`src/core/lost.c`, the search in
`src/core/lost_job.c`, `POST /api/v1/record/lost`). It works on the
recordings there are: nothing is kept for it while recording, and no
neural engine is needed.

**What is compared.** The box and a ring round it (the box grown by a
quarter of its size each side) are read from a decoded keyframe as 48 x
48 cells of mean luma and colour, the box the middle 32 x 32
(`src/app/lost_pic.c`; pixels stay outside the core).

- *Shape.* Not brightness but detail: each cell, smoothed with its
  neighbours, less the mean of those within 5 cells, over their spread. A
  lamp lit on one side, a shadow's edge or the evening's low contrast then
  change little. Two boxes' likeness is their detail's correlation (0.7)
  and its gradients' (0.3), matched up to two cells either way, for a
  camera that shakes.
- *The ring* compares the same way, unshifted, its detail taken among its
  own cells only. Light that changes changes the ring as much as the box,
  a thing taken changes the box alone, so the score is the box's change
  less 0.7 of the ring's.
- *Colour*, where the thing has one: how its cells differ from the ring's
  median colour, so a white balance that drifts takes nothing away. Other
  colours add to the score, the same ones cut it to 0.3 of itself. A grey
  thing, or one no more coloured than what is round it, is judged by its
  shape alone, and a cell washed out to white has no colour to compare.

**What counts as a change.** The samples go in time order; a score above
0.25 is unlike the reference, below 0.12 like it, between them neither.
Two references are kept per colour mode: the picture drawn on, and the
newest sample like it, so the light drifting through the day never adds
up to a change. A change counts when it lasts 90 s (at least two
samples): someone standing in front of the thing for a minute is no
change. The colour modes are a picture with colour, one with none
(infrared), and one all of a colour (a camera that lets infrared in at
night without going to black and white shows its light as red). Another
mode's reference is its first picture while the thing was there; pictures
of two modes are never compared, but when the box's gradients across a
switch do not match either, the switch is a change of its own
(`day_night`), for a look.

**The search.** The reference is decoded on the sub-stream where the box
is at least 40 x 30 of its pixels (a quarter of the main stream's
decoding), else on the main stream. Then a keyframe every step (60 s by
default, 2 s at least) from `from` to `to`: the first keyframe at or after
each step (`rec_q_keyframe`), decoded on the side (`hal_dec_still`, the
one decoder the snapshots and the Day summary's pictures share, one at a
time), a keyframe met twice (a GOP longer than the step) decoded once,
and a step with nothing recorded a gap. A change across a gap says so:
it happened somewhere in it, and it is left at that. Last, the six surest
changes are looked at again, in steps thirty times closer while one is
wider than 2 minutes (a search of weeks steps by up to half an hour),
then on every keyframe, so each is placed to its keyframe, not to the
step. A stretch with nothing recorded fails and says so. A keyframe that does not decode is a gap; when more than half
of the first 16 do not, the search fails with the decoder's reason.

The answer is the changes, surest first: `gone` (unlike the reference
from then on), `back` (like it again), `day_night`, each with the last
picture as it was and the first as it became; their pictures are the
Day summary's (`GET /api/v1/ai/thumb` with the same box). One search
runs at a time.

Measured on an SSR621Q recording five cameras, main and sub-streams, a
car park's 800x448 H.265 sub-stream searched: a keyframe read from the
pool in 20 ms (median of 120 over a day; 553 ms the slowest), a step
about 0.11 s in all. A day at a keyframe a minute, 170 s; an hour, 31 s;
three and a half days at one every 7 minutes, 56 s: each placed a red
car's leaving to the same two seconds.

**How it does.** The numbers were set on made-up scenes
(`tests/test_lost.c`) and on three days of two cameras, a picture every 5
to 17 minutes: the car park, five of its cars searched for from 13
pictures, and a yard whose lamps turn the picture red, yellow and white at
night. Things were also taken out of the pictures by hand, by copying the
ground beside them over them. Before colour and detail were compared, then
with them:

| | Shape of the luma alone | Detail and colour |
| --- | --- | --- |
| Cars coming and going, found | 11 of 22 | 21 of 22 |
| Things taken out by hand, found within 4 hours | 51 of 102 | 69 of 102 |
| Changes reported on 8 things that never moved | 6 | 1 |
| The same, 7 harder places (a house front half floodlit, a tree, a table under a lamp) | 71 | 22 |

The first three rows' scenes set the numbers; the last row's were looked
at only to choose between settings that did as well on the others.

**Its limits.** Another thing of the same colour and much the same shape in
the same place counts as the first one `back`: another red car did. A
thing hidden behind another for longer than 90 s is reported gone, then
back. A lamp that lights half the box or bleaches it still gives a false
change now and then. A thing taken when the scene no longer looks as it
did in the picture drawn on (snow melted since, night after day) is the
one most often missed: draw it on a picture close to when it went.
`GET /api/v1/record/lost?trace=1` gives every step's score.

## Detection boxes and activity grids

Where the cameras saw things, for the AI menu's Heatmap and Event
search's area. Every source's box goes through one hub
(`src/core/det_box.c`) as fractions of the picture:

| Source | Its box | As |
|---|---|---|
| XM's AI push (`ai_push.h`) | the target's rect (`PlateRect`, `TargetRect`, `HumanRect`, ...) | against the pushed frame's size; a push without the frame has none (the camera's coordinate space is not confirmed) |
| OpenIPC majestic (`/api/v1/analytics`, polled every second with the plates) | each detector's latest event: `r` = `[x, y, w, h, class, score(, track)]` in main-stream pixels, `w` and `h` the picture's | `motion`'s motion, `face`'s faces, `object`'s by class (1 human, 2 vehicle, 3 face, 4 animal), `plate`'s the vehicle (OpenIPC's wiki, en/analytics-metadata.md); each new event ("t" moved) is also the camera's event of its kinds (origin `majestic`) |
| ONVIF analytics metadata (the RTSP metadata track) | `tt:Object`'s `tt:BoundingBox` in ONVIF's frame (-1..1, y up) after `tt:Transformation` | its `tt:Class` (`Human`, `Vehicle`, `Face`, `LicensePlate`, `Animal`, ...); none: motion |
| Dahua IVS events | `Data.Object.BoundingBox` `[x0, y0, x1, y1]` in 8192 x 8192, its `ObjectType` | the event's type; a person's or vehicle's in the grid as one (not checked against a device) |
| Hikvision smart events | the rule's region (`RegionCoordinates`, 0..1000, y up) | the event's place for the area filter only, not the grid: it is the rule's, not the object's (not checked against a device) |
| The recorder's own (`recdet.h`) | the network's boxes | person, vehicle, animal, face, a plate's |
| Novatek's DEI (the motion gate's measure, `nvt_detect.c`) | the moved blocks of its map, the scene's habitual ones left out (`mblock.h`); measured on every look of the recorder's detection, the gate's or not (a camera looked at for its own alarms too: 0.8 ms of the DEI a look, `hal_det_caps_t.motion_map`) | the grid's motion only |
| The tiles' pictures, where there is no detection engine (`src/app/tile_motion.c`) | each decoded tile's picture read back (`hal_display_still`) about once a second and measured on the CPU (`mgate.h`, the measure Novatek's detection falls back to without the DEI), its map of moved blocks (4x4 of its 80x48 cells, past 10 luma levels) | the grid's motion only; only what is decoded (on a recorder that decodes only the tiles on screen, a camera off the screen has none, nor any with the local display off), and not where the platform cannot read its video back (`hal_caps()->video_grab` 0: generic). Not run on a board yet |

The box goes to the boxes' log above (thinned) and to the activity grid.

### Day summary pictures

The AI menu's Day summary (`src/core/day_sum.c`, `GET /api/v1/ai/summary`)
shows a camera's day as a tile per person, vehicle, face, plate, animal
or loitering. Its events (the event log, oldest first, at most 6000 of a
day) are folded: an event joins the tile before it when it is of the
same kind, began within the gap (1 minute by default; 5, 15, or none)
of that tile's last event's end, its box overlaps the tile's last by 0.2
(or their centres are within 0.12 of the picture; an event without a box
goes with any of its kind) and, for plates, it is the same plate. The
store keeps no tracker's ids, so place and time are the tracking: someone
at a door for ten minutes is one tile, not forty.

A tile's picture is the first one of its events has: the camera's own
(its target as it is, else its frame, cut around the box), else the
snapshot taken when it began (cut around the box), else, where it was
recorded, the **recording's**: the first keyframe of the camera's
sub-stream (its main stream when it recorded no sub-stream) at or after
the moment, within 4 s (`rec_q_keyframe`; else the keyframe of the
moment's GOP), decoded on the side (`hal_dec_still`, one at a time with
the main stream's snapshots), the part around the box (its box with half
as much again around it, the tile's shape, at least a fifth of the
picture) scaled to 192 x 108 and encoded in software at quality 70 (a few
KiB). Event search and Licence plates show the same, whole, for an event
with no picture of its own. They are made lazily, only for the tiles (the
rows) shown, at most two at once, and kept beside the activity grids:

```
vigil-thumbs/                beside the recordings
  <camera>-<unix time>-<box as 8 hex digits, or all>.jpg
```

written aside and renamed; the oldest go past 16 MiB (a quarter at a
time). The sub-stream: a quarter of a 1080p decode's memory and time.
The screen's cuts of the camera's and the snapshots' JPEGs are made from
them decoded at 640 x 360 at most (`jpeg_dec.h` samples down as it
decodes), so a 4K picture is never in RAM whole; the page keeps one
page's pictures (at most 32 tiles of 152 x 86, 1.5 MiB). The web cuts
them in the browser. `test_rec` checks `rec_q_keyframe`, `test_core`
the folding and the cut (`test_day_summary`).

### Face likeness

Where the recorder has a face-recognition model (none yet:
[detection.md](detection.md#face-search)), each face it keeps has its
likeness kept beside the recordings, a file a local day:

```
vigil-faces/                 beside the recordings
  20261218.emb               records of 144 bytes: u64 time (Unix ms), u8 camera,
                             u8 version 1, u16 0, 128 int8, u32 CRC32C
```

A torn last record (a power cut) fails its CRC, is not read, and is cut
before the next append; days go oldest first past 400 days or 64 MiB
(460 000 faces). A face's pictures are the images share's face record of
the same camera within 3 s.

### Activity grids

The picture is 32 x 18 cells. For each camera, hour and kind (motion,
people: persons and faces, vehicles: vehicles and plates), a cell counts
the **seconds** in which a box of that kind covered it (its centre inside
the box, or the cell holding a small box's centre) or a moved block of
the motion map lay over it. A second counts once whatever number of boxes
or pictures came in it, so a camera that sends a box a frame and majestic
polled once a second count alike, and a cell's number reads as "seconds
something was there".

A person or vehicle that stays put counts only its **first 10 seconds**
there (`act_track_count`): a box overlapping by half or more (IoU 0.5)
where a box of that kind came to rest, seen again within 10 s, is the
same thing standing still. A parked car would otherwise count every
second it stands and outshine everything else on the heatmap; what
moves keeps counting, because each move puts its box somewhere new. A
thing unseen for 10 s is gone (the recorder looks at least every 3 s), so
one parked there later counts its first 10 s again. 16 resting places
per camera and kind are remembered (the least recently seen makes room),
0.8 KiB a camera. Motion is not affected: a still picture moves no block.

In RAM, with a recording disk, per camera with activity: the counts since the last write (u16
each), the second being gathered (a bit a cell) and the resting places: 4.5 KiB a camera, 160
KiB for 36; nothing for a camera without boxes. A thread
(`src/core/activity.c`) adds each second's cells to the counts, and as
the hour turns (and when vigild stops) appends them as records to a file
a day; a crash loses the hour going on, which the Heatmap shows from RAM
until then. The grids are kept with the recordings: without a recording
disk (the thread looks every 10 s) nothing is gathered, not in RAM
either, and what was held is dropped; the Heatmap says it needs one:

```
vigil-activity/              beside the recordings, as vigil-images
  20261217.act               the records of the hours of that local day
```

The file: a 16-byte header (`VGAC`, version 1, u8 32, u8 18), then
records, each: u16 its length, u8 the camera (its store number,
`rec_ids.h`), u8 the kind, u32 the hour (Unix s, a multiple of 3600), u8
a shift, u8 the encoding, u16 the cells not 0, the cells, a CRC32C. The
cells are bytes, value << shift (the least shift that fits the largest,
rounded up so nothing seen becomes 0); encoding 0 writes all 576, 1 a
72-byte bitmap of those not 0 and a byte each, whichever is smaller.
Records add up (an hour has one, or more where vigild restarted in it). A torn
last record (a power cut) fails its CRC: readers stop there and the
writer cuts it before it appends. Hours are UTC's (a zone a half hour off
has its hours half an hour from the local ones).

**Cost.** A record is 16 + 72 + the busy cells bytes, at most 592: a
camera with something moving in a fifth of its picture all day writes
about 24 x 3 x 200 B = 14 KiB a day, at most 24 x 3 x 592 B = 42 KiB; a
quiet one nothing. 36 cameras busy everywhere all day: 1.5 MiB a day, so
the 64 MiB keep 6 weeks of that and the 400 days of an ordinary
recorder. Days are removed oldest first beyond 400 days
or 64 MiB, whichever comes first. The Heatmap reads the days of its range
and adds the hours held in RAM: a week of one camera is a few hundred KiB
read.

**Tests.** `test_core` (`test_det_box_sources`: each source's boxes;
`test_det_box_thin_grid`: the thinning, the cells, the records, the
running grid written and read back, a torn tail; `test_ai_area_filter`);
`test_rec` (the boxes' log: records, a pool's log, a remount, the area
filter through the store).
