# Rockchip

`VIGIL_PLATFORM=rockchip` targets RK3588 (Orange Pi 5 / 5 Plus, Rock 5,
…) and, by design, RK356x, running Rockchip's vendor kernel (for example
the Armbian "vendor" images with kernel 6.1). It is an NVR: network
cameras are decoded and shown on HDMI and recorded without re-encoding.

## How it works

```
channel thread:  hal_dec_send -> MPP decoder -> newest picture in the channel's slot
compositor:      on a new picture or a moved tile, at most 30 times a
                 second, RGA scales each new picture into its tile of an
                 NV12 "mosaic" buffer -> flip onto the video plane
UI (main):       LVGL -> ARGB8888 buffer -> flip onto the UI plane above
```

- **MPP** (Media Process Platform) is Rockchip's library for the hardware
  video decoder. Each channel has its own MPP decoder. Decoded pictures stay
  in DMA buffers and are never copied by the CPU.
- **RGA** is Rockchip's 2D engine. It scales each picture into its tile,
  keeping the aspect ratio (or stretched, or in `display.video_aspect:
  fill` the middle of the frame over the whole tile), inside one 1280×720
  NV12 buffer. Why compose at
  all, instead of giving each camera its own hardware plane? On RK3588 only
  the "Esmart" planes accept NV12, and only two of them can be attached to
  one output. So the four tiles are combined into one mosaic, shown on one
  Esmart plane. The mosaic is double-buffered: RGA writes one buffer while
  the other is on screen.
- The compositor sleeps while nothing changes: with no new pictures and no
  tile moved it neither composes nor flips.
- The DRM/KMS output, the UI plane and the compositor are the SoC-neutral
  code in `src/platform/drm/` (`kms.c`, `ui_plane.c`, `mosaic.c`);
  `hal_rockchip.c` brings the MPP decoder and RGA.
- **DRM/KMS** (the Linux display API) drives the output with atomic
  commits. The UI is on a separate ARGB8888 plane above the video (a
  "Cluster" plane) with per-pixel alpha. Tiles are fully transparent in
  the UI, so no colour key is needed. The UI plane is double-buffered too.
- **Writeback**: VOP2 (the display controller) can write the blended output
  (video and UI, as a monitor would get it) back into memory. vigil uses
  this to run and to check the output with no monitor attached.

Display selection at start:

- If an HDMI or DP connector reports a monitor, vigil uses 1280×720@60
  when the monitor offers that mode, and otherwise the monitor's preferred
  mode. In that case the 1280×720 video and UI planes are scaled to fill
  the screen, and the log says so. The CRTC (display pipe) is one that the
  connector can be driven from and that has the planes vigil needs. The
  output is RGB (the vendor kernel's `color_format`): left to itself the
  kernel sends YCbCr 4:4:4 to a monitor that takes it, and VOP2's
  writeback cannot capture a YUV output.
- With no monitor, vigil drives the writeback connector alone ("headless").
  Everything is composed as usual and can be captured.

vigild needs the display to itself: run it on a console image, or stop the
desktop / display manager first. Only one process can drive DRM at a time.

## Sound

The live view's speaker plays a camera's sound on the HDMI output through
ALSA (`src/platform/alsa/`, shared with `intel`): the RK3588's HDMI
transmitters are sound cards of their own (`rockchip-hdmi0` and
`rockchip-hdmi1` on the vendor kernel, `HDMI0`/`HDMI1` on mainline).

The device, chosen when vigild starts and again each time a camera is
turned on (a monitor plugged in later is found):

- `$VIGIL_ALSA_DEVICE`, when set: any ALSA name (`plughw:1,3`,
  `default`, a `.asoundrc` device); `none` for no sound at all.
- Otherwise the HDMI or DisplayPort playback device with a monitor that
  takes sound on it (its ELD filled), the card of the connector the
  picture is on first (HDMI-A-1 is `hdmi0`'s, HDMI-A-2 `hdmi1`'s, DP-1
  `dp0`'s); with no ELD anywhere, that card, or the first HDMI/DP one.
- Otherwise ALSA's `default`.

`hal_caps()->audio_out` is set where there is an HDMI/DP device (or the
variable's), whether or not it opens at start: without a monitor it may
not, and is tried again when a camera is heard, every 10 s while it is.
ALSA's `default` counts only when it opens. The
log says which (`rockchip: sound on plughw:CARD=…,DEV=… (…)`). 48 kHz stereo
16-bit through `plughw` (no conversion where the card takes that, which
HDMI cards do), 20 ms periods in a 160 ms buffer: the level stays at the
60 ms of silence the core puts ahead of the first frame, so the larger
buffer adds no delay and takes a burst after a network stall. An underrun
is recovered and counted (`ran dry N times`, at the close); a card that
takes nothing for half a second fails the write, and the core opens it
again 10 s later, so a stop is never held. `display.hdmi_volume` and
`hdmi_mute` are a gain on the PCM (squared: 50 is a quarter of the
amplitude); at 100 the core's buffer goes to ALSA without a copy.

Not yet run on an RK3588: compiled only (CI's arm64 build). The choice of
card and the playback itself are tested on a host (`tests/alsa_test.py`,
`test_audio`), not on the board.

## The Mode's table

The shared NVR table ([detection.md](../detection.md#what-fits-the-modes-trade)).
There is no analytics engine in vigil here: the RK3588's NPU is not used.
The decoders' buffers are DRM dma-bufs from system RAM, so the video
memory counted is half of `MemTotal`. A decoder is **estimated** from
MPP's sizing, not measured: six pictures of 13/8 bytes a 64-aligned
pixel and 1 MiB of packets. The planes are three NV12 mosaics and two
ARGB UI frames at 1080p.

## Dependencies

Neither MPP nor RGA is in the stock Debian/Ubuntu repositories, so a
script builds both from pinned source revisions, natively on the board,
into `/usr/local`:

- rockchip-linux/mpp (Apache-2.0)
- librga from the `jellyfin-rga` branch of nyanmisaka/rk-mirrors
  (Apache-2.0). This is the source Jellyfin's ffmpeg builds use; the
  airockchip/librga repository ships binaries only.

```sh
sudo apt install cmake meson ninja-build pkg-config libdrm-dev libyaml-dev libmbedtls-dev libasound2-dev git build-essential
sudo scripts/rockchip/build-deps.sh        # PREFIX=/usr/local, WORK=/tmp/vigil-deps
```

The script installs into `PREFIX` and runs `ldconfig`, so it needs root
for the default `/usr/local`.

CI runs the same script on a GitHub arm64 runner and compiles the platform
there. CI cannot run it: the runners have no VPU, RGA or display.

## Build and run

Natively on the board:

```sh
git clone --recursive <repo> vigil && cd vigil
cmake -B build -DVIGIL_PLATFORM=rockchip && cmake --build build -j
./build/vigild -o /mnt/rec -c rtsp://user:pass@cam1/stream=0 -c netip://admin:@cam2:34567/
```

The log lists the chosen display and planes, for example:

```
rockchip: headless (writeback only) 1280x720@60, video plane 194, UI plane 57, writeback available
rockchip: decoder 0: H.265 1920x1080
```

## Pictures read back: the Console, snapshots, stills

The Console's pictures and a tile's snapshot (`hal_display_grab`,
`hal_display_still`, shared with intel in `src/platform/drm/mosaic.c`)
read the mosaic on screen: the front NV12 buffer, through the dumb
buffer's own mapping here, while the compositor waits (no round composes
into it or flips meanwhile), scaled into the Console's picture or cut at
the tile's picture (`src/platform/pic/sp420.c`). A snapshot at the main
stream's size and a Day summary tile's recording picture
(`hal_dec_still`) are one keyframe decoded on an MPP context of its own,
sent with the end of the stream, its 8-bit NV12 frame copied and the
context destroyed before it returns (a 10-bit or FBC frame is refused,
with why). The zero channel's encoded stream is still not written (VOP2
writeback, RGA, MPP's encoder). Compiled (x86 against the pinned MPP and
librga); **not run on a board**.

## Capture the output

Send `SIGUSR1` to capture the next composed frame through the writeback
connector, with or without a monitor attached. It is saved as raw ARGB8888
to `$VIGIL_SNAPSHOT` (default `/tmp/vigil-snapshot.argb`) at the output's
size, which the log gives (`writeback capture 1920x1080 -> …`; VOP2 cannot
scale a capture of a 1080p output down to 1280×720). It is 1280×720 only
when that is the output's mode. Convert it to PNG at the logged size:

```sh
kill -USR1 $(pidof vigild)
SIZE=1280x720          # as in the log line: writeback capture WxH -> ...
ffmpeg -f rawvideo -pix_fmt bgra -s $SIZE \
       -i "${VIGIL_SNAPSHOT:-/tmp/vigil-snapshot.argb}" snapshot.png
```

On boards without a writeback connector, the request is logged as skipped.

## Verified

On an Orange Pi 5 Plus (RK3588, Armbian vendor kernel 6.1.115), headless
through writeback. Four cameras: RTSP 1080p H.265, two RTSP 5 MP H.265,
and a NETIP H.264 stream. All four decoded and were composed with the UI,
using about 5% CPU in total, and the recordings decoded cleanly.

On the same board with a monitor on HDMI-A-1 (an LG 34UM95, 3440×1440,
which offers 1280×720@60), four RTSP cameras (1080p H.265, two 5 MP
H.265, 1080p H.264): 1280×720@60 on the monitor, the cameras' video under
the UI and the outlined text clean over it, with no tearing, seen on the
monitor; writeback snapshots taken with the monitor attached, which kept
its picture. With a 1920×1080-only EDID loaded through
the connector's debugfs `edid_override`: 1920×1080@60, both planes scaled
to it, the log line about scaling, and a 1920×1080 snapshot.

Unplugging the monitor while vigild ran and plugging it back in 10 s
later: the connector went `disconnected` and back, the CRTC kept its mode
and planes, vigild ran on and logged nothing, and the monitor showed the
live view with video again; a snapshot afterwards worked. vigild does not
look at the monitor again (hotplug is not handled), so a different monitor
plugged in gets the mode chosen at start.

After the output, the UI plane and the compositor moved to
`src/platform/drm/` (the compositor sleeping while nothing changes), on the
same board with the same four RTSP cameras: the same planes chosen, writeback
snapshots with the monitor identical to the build before, a headless run
(the connector forced off through debugfs) captured through writeback, two
cameras' recordings decoding cleanly; vigild took 0.9% of a core with no
cameras, against 1.6% before.

Not verified yet: RK356x boards, and the UI's layouts and full screen
([ui.md](../ui.md)): moving tiles now clears both mosaic buffers, and a
hidden channel is no longer composed; this has only been compiled.
