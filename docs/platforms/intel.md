# Intel (x86 boxes with an Intel iGPU)

`VIGIL_PLATFORM=intel` targets x86 mini PCs and NVR boxes with Intel
graphics (Celeron J/N, Pentium, Core with UHD or Iris Xe graphics) running
an ordinary Linux distribution. It is an NVR: network cameras are decoded
and shown on HDMI/DP and recorded without re-encoding.

Decoding is done by the GPU, not the CPU. On these boxes, decoding a few
cameras in software would take most of the CPU and much more power
(see "Verified" for measurements).

## How it works

```
channel thread:  hal_dec_send -> libavcodec (vaapi) -> VA surface into the channel's slot
compositor:      on a new picture or a moved tile, at most 30 times a
                 second, VA-VPP scales every shown picture into its tile of
                 an NV12 "mosaic" surface (one job, or one a row of tiles
                 past 8 pictures) -> flip onto the video plane
UI (main):       LVGL -> ARGB8888 buffer -> flip onto the UI plane above
```

- **Decoding**: libavcodec's H.264 and HEVC decoders with the VA-API
  hwaccel. The CPU only reads the headers (parameter sets, slice headers);
  the GPU's decoder writes the picture into a VA surface in video memory.
  A stream the GPU cannot decode (a profile it lacks) is refused and logged,
  never decoded in software: the camera's tile says it has no decoder, and
  it is tried again every few seconds.
- **Composition**: VA-API's video processing (VPP, iHD's composition) scales
  each picture into its tile, keeping the aspect ratio (or stretched, or
  in `display.video_aspect: fill` the middle of the frame over the whole
  tile), into an NV12 surface the size of the screen. Up to 8 shown
  pictures go into one job, and the parts no picture covers are painted
  black by the GPU. Past 8, each row of tiles is composed into a band of
  its own and the bands into the mosaic: iHD (26.1.2, Gen11) places 8 or 9
  layers of a job exactly, but draws 16 a few pixels larger and to the
  right of their rectangles and 36 about 13, over the grid's lines. The
  rows are also far cheaper: 36 cameras took the render engine from 63%
  busy to 11%, and the package 2.4 W less. The mosaic is double-buffered.
- **Output**: the mosaic surfaces are exported once as dmabufs and shown as
  they are (tiled, with their DRM format modifier) on the display's
  primary plane; no copy. The UI is on an overlay plane above it (ARGB8888,
  pre-multiplied alpha, tiles fully transparent); the mouse pointer is on
  the cursor plane, so moving it redraws nothing.
- The KMS output, the UI plane and the compositor are the same code as on
  Rockchip (`src/platform/drm/`). The decoder is `src/platform/x86/av_dec.c`,
  libavcodec's hwaccel on any device, given the VA device and the mosaic;
  `src/platform/intel/hal_intel.c` brings those, and VPP.
- The compositor sleeps while nothing changes: with no new pictures and no
  tile moved it neither composes nor flips.

Display selection at start: the first `/dev/dri/card*` with a monitor
connected (`VIGIL_DRM_CARD=/dev/dri/cardN` picks one), at the screen's size
(1280×720) at 60 Hz when the monitor offers it, otherwise the monitor's
preferred mode with the planes scaled to it (the log says so). The VA
device is the render node of that card.

vigild needs the display to itself: run it on a console (no display
manager, `systemctl set-default multi-user.target`), as root or as a
user in the `video` and `render` groups. Only one process can drive DRM at
a time.

## Sound

The live view's speaker plays a camera's sound on the monitor through
ALSA (`src/platform/alsa/`, shared with `rockchip`): the HDA controller's
HDMI/DP devices (`HDA Intel PCH`, `HDMI 0` … `HDMI 3`, one per display
port, in no fixed order against the DRM connectors).

The device, chosen when vigild starts and again each time a camera is
turned on (a monitor plugged in later is found):

- `$VIGIL_ALSA_DEVICE`, when set: any ALSA name (`plughw:1,3`,
  `default`, a `.asoundrc` device); `none` for no sound at all.
- Otherwise the HDMI or DisplayPort playback device with a monitor that
  takes sound on it (its ELD filled), which on Intel is what ties a device
  to the connector the picture is on; with no ELD anywhere, the first HDMI
  device (never the analog out).
- Otherwise ALSA's `default`.

`hal_caps()->audio_out` is set where there is an HDMI/DP device (or the
variable's), whether or not it opens at start: without a monitor it may
not, and is tried again when a camera is heard, every 10 s while it is.
ALSA's `default` counts only when it opens. The
log says which (`intel: sound on plughw:CARD=…,DEV=… (…)`). 48 kHz stereo
16-bit through `plughw` (no conversion where the card takes that, which
HDMI cards do), 20 ms periods in a 160 ms buffer: the level stays at the
60 ms of silence the core puts ahead of the first frame, so the larger
buffer adds no delay and takes a burst after a network stall. An underrun
is recovered and counted (`ran dry N times`, at the close); a card that
takes nothing for half a second fails the write, and the core opens it
again 10 s later, so a stop is never held. `display.hdmi_volume` and
`hdmi_mute` are a gain on the PCM (squared: 50 is a quarter of the
amplitude); at 100 the core's buffer goes to ALSA without a copy.

With PulseAudio or PipeWire running, the HDMI device is theirs: set
`VIGIL_ALSA_DEVICE=default` to play through them, or stop them (vigild
wants the display to itself anyway).

Not yet run on an Intel box: compiled only (CI's Intel build). The choice
of device and the playback itself are tested on a host
(`tests/alsa_test.py`, `test_audio`), not on the hardware.

## The Mode's table

The shared NVR table ([detection.md](../detection.md#what-fits-the-modes-trade)),
with no analytics engine. An integrated GPU's surfaces are system RAM, so
the video memory counted is half of `MemTotal`. A decoder is **estimated**
from libavcodec's VA-API pool, not measured: its two pictures and
`EXTRA_FRAMES` more, each 25/16 bytes a 64-aligned pixel, and 512 KiB of
packets. The planes are three NV12 mosaics and two ARGB UI frames.

## Dependencies

Everything comes from the distribution. On Debian/Ubuntu:

```sh
sudo apt install cmake pkg-config libyaml-dev libmbedtls-dev \
    libva-dev libdrm-dev libavcodec-dev libavutil-dev libasound2-dev \
    intel-media-va-driver-non-free linux-firmware-intel-graphics
```

- `intel-media-va-driver-non-free` (or `intel-media-va-driver`) is iHD,
  the VA-API driver for Broadwell and later. `vainfo` (package `vainfo`)
  should list `VAEntrypointVLD` for the H.264 and HEVC profiles and
  `VAProfileNone : VAEntrypointVideoProc`.
- `linux-firmware-intel-graphics`: a minimal Ubuntu install has no i915
  firmware at all. Without the DMC firmware the kernel turns the display's
  runtime power management off (`Failed to load DMC firmware … Disabling
  runtime power management` in dmesg), which costs power even when idle.
  After installing it, run `update-initramfs -u -k all` and reboot; dmesg
  then says `Finished loading DMC firmware`. Decoding needs neither GuC
  nor HuC (those matter for hardware encoding, which vigil does not do
  here yet).

## Build and run

Natively on the box:

```sh
git clone --recursive <repo> vigil && cd vigil
cmake -B build -DVIGIL_PLATFORM=intel && cmake --build build -j
./build/vigild -o /mnt/rec -c rtsp://user:pass@cam1/stream=0 -c netip://admin:@cam2:34567/
```

The log names the planes and says, for each decoder, that its pictures
come from the GPU:

```
intel: VA-API on /dev/dri/renderD128: Intel iHD driver for Intel(R) Gen Graphics - 26.1.2 ()
intel: mosaic 1280x720 NV12, modifier 0x100000000000002
intel: output 1280x720@60, video plane 34, UI plane 44, cursor plane
intel: decoder 0: H.264 1920x1080 (vaapi)
intel: decoder 0: first picture 1920x1080, decoded on the GPU
```

## Pictures read back: the Console, snapshots, stills

The Console's pictures and a tile's snapshot (`hal_display_grab`,
`hal_display_still`, shared with rockchip in `src/platform/drm/mosaic.c`)
read the mosaic on screen: the front surface, untiled by `vaGetImage`
into an NV12 image while the compositor waits (no round composes into it
or flips meanwhile), scaled into the Console's picture or cut at the
tile's picture (`src/platform/pic/sp420.c`). A snapshot at the main
stream's size and a Day summary tile's recording picture
(`hal_dec_still`, `src/platform/x86/av_dec.c`) are one keyframe decoded
on a decoder of its own on the GPU (flushed so it comes out at once,
`av_hwframe_transfer_data` to NV12), never on the CPU: a stream the GPU
cannot take is refused, as for the tiles. Compiled (Ubuntu 24.04's
libavcodec and libva); **not run on a box**.

## Capture the output

i915 has no writeback connector. Instead `SIGUSR1` reads the next composed
mosaic back (the video layer, without the UI) as raw NV12 at the screen's
size into `$VIGIL_SNAPSHOT` (default `/tmp/vigil-snapshot.argb`):

```sh
kill -USR1 $(pidof vigild)
ffmpeg -f rawvideo -pix_fmt nv12 -s 1280x720 \
       -i "${VIGIL_SNAPSHOT:-/tmp/vigil-snapshot.argb}" snapshot.png
```

## Checking that the GPU decodes

- `intel_gpu_top` (package `intel-gpu-tools`): the `Video` engine is busy
  while cameras are shown, and `Render/3D` or `VideoEnhance` for the
  composition.
- `perf top -p $(pidof vigild)`: libavcodec shows only header parsing, no
  macroblock decoding, CABAC or IDCT functions.

## Verified

On a Celeron J6412 box (Elkhart Lake, UHD Graphics Gen11, i915, iHD
26.1.2, Ubuntu 26.04, kernel 7.0), with a monitor on HDMI and four RTSP
cameras (1080p H.264, 1080p H.265, 2592×1920 and 2592×1944 H.265):

- 1280×720@60 on the monitor. The mosaic is a Y-tiled NV12 surface
  (modifier `0x100000000000002`) on the primary plane, the UI ARGB8888 on
  the overlay above it (`i915_display_info` in debugfs).
- All four decoded on the GPU. Snapshots of the mosaic showed the four
  pictures fitted in their tiles with black bars, and one camera alone in
  its tile with the rest black.
- Recording two of the cameras: both chunks decoded without an error
  (`tests/rec_check.py`).
- Package power (RAPL) and CPU, 30 s each:

  | | package | CPU (4 cores) |
  |---|---|---|
  | idle, no vigild (display off) | 2.8 W | 0.1% |
  | vigild, no cameras (display and UI on) | 3.5 W | 0.3% |
  | vigild, four cameras shown | 6.4 W | 3.5% |
  | ffmpeg, the same four decoded on the GPU, nothing shown | 5.3 W | 3.5% |
  | ffmpeg, the same four decoded in software, nothing shown | 8.8 W | 31.6% |

  Of vigild's CPU time with four cameras, about a sixth is receiving
  the streams, an eighth each is iHD preparing decode and VPP jobs, and
  libavcodec's header parsing is 3%.
- Again after rebasing onto the zero channel's main, the same cameras with
  their sub-streams set (the quad view shows those: 640×360 to 704×576
  H.264): all four decoded on the GPU, 6.2 W, CPU 3.2%, the snapshot
  right.
- A USB mouse: found when plugged in with vigild running, its pointer a
  256×256 ARGB framebuffer on the cursor plane, moved by plane position
  alone (relative motion written into its evdev node moved the plane by
  exactly that much), and followed the mouse on the monitor.

Up to 36 channels, run with an earlier revision of the 36-channel change:
before #39's review fixes, the recording queue sized as streams are
routed, and the band jobs synced on a failure; not run since (the Mode
marks only 4 channels verified). Each tile from the camera's sub-stream
(7 lab cameras' sub-streams, 640x360 to 704x576 H.264, each pulled several times through
an RTSP relay on another machine; the main streams received, not
decoded):

| channels, layout | package | CPU (4 cores) | vigild | GPU render, video |
|---|---|---|---|---|
| 16, 4x4 | 6.9 W | 9.2% | 39% of a core | 8%, 12% |
| 32, 8x4 | 7.8 W | 13.1% | 57% of a core | 10%, 18% |
| 36, 6x6 | 8.0 W | 14.1% | 58% of a core | 11%, 20% |

Every channel's decoder opened and showed pictures. Synthetic 640x360
sub-streams at a full 25 fps (25 in 5x5, 36 in 6x6) ran too, the latter at
10 W. Snapshots of 4x4, 5x5 and 6x6 colour bars put every picture on its
tile's rectangle to the pixel, and on the monitor the 6x6 pictures met
the UI's grid lines. Recording all 36 main streams at once: all
36 recorded, with no drop to a keyframe; the first run, before the
recording queue was sized by the streams it takes, dropped every camera
once in the first 20 s.

The zero channel's video stream and JPEGs in hardware are not written for
this platform yet (`hal_zero_caps` says so): the mosaic and the UI would be
blended by VPP into one NV12 surface for VA-API's encoder.

On a Core i3-N300 box (Alder Lake-N, UHD Graphics Gen12, display version
13, i915 with its DMC, GuC and HuC firmware, iHD 26.1.2, Ubuntu 26.04,
kernel 7.0), the same four cameras:

- Every decoder on the GPU, 1280×720@60 on the monitor, the snapshot's
  quad right. Display version 13 shows NV12 on two planes: the primary
  takes Y and links an overlay (plane 4A) for UV (`planar: Linked to` in
  `i915_display_info`); the UI is on the next overlay up, the pointer on
  the cursor plane, which moved by exactly the mouse movement written
  into its evdev device.
- All four main streams recorded: 40 s of each exported through the API
  decode with no error, nothing dropped.
- Package power (RAPL) 0.79 W with vigild decoding, showing and recording
  the four, 0.17 W without it; vigild 16% of one core.

Not verified yet: more than 4 channels on the current code (above),
other Intel generations and the xe kernel driver.
