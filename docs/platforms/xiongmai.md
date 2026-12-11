# Xiongmai

| | XM8536D |
|---|---|
| Boards | NBD88X09S-KL (256 MB RAM, 8 MB flash) |
| Role | NVR: records network cameras; the screen on HDMI and VGA, with sound. **No decoder yet: the tiles show no picture** |
| `VIGIL_PLATFORM` | `xiongmai` |
| Drivers | [openxiongmai](https://github.com/OpenIPC/openxiongmai)'s open modules, called directly: `open_vo`, `open_mmz`, `open_i2s`, `open_acodec` |
| UI format | ARGB8888, per-pixel alpha |

## Screen

HDMI and VGA carry the same picture at the same time (one VO device), at
1920x1080 (60 or 30 Hz), 1440x900, 1280x1024 or 1280x720 (60 Hz). On HDMI,
1440x900 and 1280x1024 need an `open_vo` that sets it up for the VESA modes.
The monitor's EDID is not read, so "auto" is 1280x720. vigil draws its 1280x720 screen and the VO scales
it up: the video mosaic (`src/platform/drm/mosaic.c`, black here) on the video
layer, the UI above it on the image layer, in two cached MMZ blocks flushed
before they are shown. LVGL draws the mouse pointer; there is no hardware
cursor.

## Sound

One camera's sound plays on both outputs: HDMI (`/dev/hdmi`, 32 kHz stereo) and
the line out (`/dev/ao`, 8 kHz mono). vigil's 48 kHz comes down to each, and
the volume is applied to the samples. HDMI needs an `open_vo` that sends the
audio InfoFrame. There is no microphone input yet.

## Build

With OpenIPC's toolchain for `xm8536d_lite`:

```sh
cmake -B build -DVIGIL_PLATFORM=xiongmai -DCMAKE_TOOLCHAIN_FILE=<buildroot output>/host/share/buildroot/toolchainfile.cmake
cmake --build build -j
```
