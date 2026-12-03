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
                 an NV12 "mosaic" surface (one job) -> flip onto the video plane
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
  tile), into an NV12 surface the size of the screen. Every shown picture
  goes into one job and the parts no picture covers are painted black by
  the GPU. The mosaic is double-buffered.
- **Output**: the mosaic surfaces are exported once as dmabufs and shown as
  they are (tiled, with their DRM format modifier) on the display's
  primary plane; no copy. The UI is on an overlay plane above it (ARGB8888,
  pre-multiplied alpha, tiles fully transparent); the mouse pointer is on
  the cursor plane, so moving it redraws nothing.
- The KMS output, the UI plane and the compositor are the same code as on
  Rockchip (`src/platform/drm/`); `src/platform/intel/hal_intel.c` brings
  the decoder and VPP.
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

## Dependencies

Everything comes from the distribution. On Debian/Ubuntu:

```sh
sudo apt install cmake pkg-config libyaml-dev libmbedtls-dev \
    libva-dev libdrm-dev libavcodec-dev libavutil-dev \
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

The zero channel's video stream and JPEGs in hardware are not written for
this platform yet (`hal_zero_caps` says so): the mosaic and the UI would be
blended by VPP into one NV12 surface for VA-API's encoder.

Not verified yet: other Intel
generations (the code makes no Gen11-specific choice), more than four
channels, and the xe kernel driver.
