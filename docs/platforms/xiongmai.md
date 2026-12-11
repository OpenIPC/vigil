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
"auto" is the monitor's own mode, from the EDID `open_vo` reads on a hot-plug
(it needs `hdmi=1`, the XM8536D's default): its native timing when that is
one of these, else the largest of them the EDID lists (a 4K television gets
1920x1080). Without a monitor's EDID (VGA alone), "auto" is 1280x720.

Each tile is a channel of its own on the VO's video layer, the UI above them
on the image layer. Both layers are vigil's 1280x720 screen, which the VO
scales to the output. Until there is a decoder the channels stay hidden and
the tiles are black. What `open_vo` allows, for the decoder to come:

- A channel has no scaler: pictures must arrive at their tile's size, and
  there is no digital zoom.
- A channel that has buffers moves only while no other has any. So a new
  layout sets the whole video layer up again.

The UI has two cached MMZ blocks, flushed before they are shown. The mouse
pointer is on the VO's cursor plane (up to 32x32 ARGB1555, in the output's
pixels), scaled with the output mode, so it moves without the UI being
redrawn. The plane reads the bitmap's rows as long as its window is wide,
and shows nothing until its opacity (the effect word's +0x902c byte) is
set; near the right and bottom edges the window is cut down and the bitmap
packed again, so the arrow's tip reaches the last pixel.

Display → Picture sets `open_vo`'s colour controls (luma, contrast, hue,
saturation) on HDMI and VGA alike; sharpness is not there. Until a setting
other than standard, the controls are left as the driver set them.

## What this HAL does not do yet

There is no decoder in this HAL (the XM8536D has one; `open_vdec` is not
driven yet), so the tiles are black and every feature built on decoded
pictures has nothing to work with here: `hal_dec_still` (snapshots at the
main stream's size, the Day summary's recording pictures) answers that
this platform decodes nothing, and the Console's pictures are the menus
over black (`hal_caps()->video_grab` 0: the Console's bar says so, as
there is no video to read back). The snapshots are the cameras' own.

## The Mode's table

The shared NVR table ([detection.md](../detection.md#what-fits-the-modes-trade)).
There is no decoder yet (`max_decoders` -1) and no analytics engine, so
no row decodes a camera and the page says both. The memory counted is
the UI's two ARGB8888 frames in the MMZ, which is **estimated**:
`open_mmz` reports no total.

## Sound

One camera's sound plays on both outputs: HDMI (`/dev/hdmi`, 32 kHz stereo) and
the line out (`/dev/ao`, 8 kHz mono). vigil's 48 kHz comes down to each, and
the volume is applied to the samples. HDMI needs an `open_vo` that sends the
audio InfoFrame. If `/dev/hdmi` fails, the line out plays on and HDMI is tried
again every 5 seconds.

The codec's input (`/dev/ai`, 8 kHz mono), where the board has `open_i2s`'s
`ai`, is the microphone for talking to a camera from the recorder.

Known issues, on an NBD88X09S-KL:

- `open_vo` saw the HDMI plug but read an EDID of all zeros with every
  monitor tried, so "auto" falls back to 1280x720.
- After an overload on the audio input (a cable plugged in while it is on),
  `/dev/ai` gave only silence until `open_acodec` was loaded again.

## Decoder

The decoder is the XM8536D's VeriSilicon VC8000D (`open_h265d`, `/dev/h265d`),
driven by vigil's own code: `vc8kd.c` runs one picture at a time from a
register image, and `vdec_xm.c` feeds every channel from one worker thread.
The core's post-processor writes each picture at its tile's size straight
into a buffer of the tile's VO channel (`open_vo` hands them out and shows
what it is given back), so no picture passes through the CPU.

So far this is the plumbing, checked in qemu-bench's `xm8520d` machine,
whose decoder model decodes with libavcodec and reads only the mode, the
stream and the post-processor's output: H.265 and H.264 cameras show in
their tiles, two at once, and a change of layout while they decode sets
the channels up again at their new size. What the chip needs to decode a picture (the
parameter sets' and the slice header's fields, the reference pictures and
their order) is not written yet, so the decoder is off unless vigild runs
with `VIGIL_XM_DECODER=plumbing` in its environment, and the tiles stay black
on a board. Not run on a board.

What `open_vo`'s buffers mean for the decoder:

- A buffer it gives out must be given back, filled or not: it shows it, and
  a layer is set up again only when none is out.
- A channel must be enabled and shown to give buffers, and hidden and
  disabled before the layer is set up again.
- The buffers have no width of their own: the channel's window is it.

## Build

With OpenIPC's toolchain for `xm8536d_lite`:

```sh
cmake -B build -DVIGIL_PLATFORM=xiongmai -DCMAKE_TOOLCHAIN_FILE=<buildroot output>/host/share/buildroot/toolchainfile.cmake
cmake --build build -j
```
