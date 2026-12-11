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

`VIGIL_XM_DECODER` in vigild's environment picks what runs while the
decoder is brought up; without it there is no decoder and the tiles stay
black:

- `h265`: H.265 decoded for real. The stream side (`src/core/h265_hdr.c`)
  parses the parameter sets and each picture's first slice header up to its
  reference picture set, derives the picture order count and the reference
  pictures, and keeps the decoded picture buffer's slots; `vc8kd_h265.c`
  writes every register the picture needs from that (the field positions in
  `vc8kd_regs.h`). Streams that reorder pictures (B-frames) are refused,
  as the post-processor puts pictures out in decoding order: the core then
  takes the camera's other stream. H.264 is not offered yet.
- `plumbing`: both codecs with only the registers qemu-bench's model reads
  (the mode, the stream, the post-processor's output).

Both run in qemu-bench's `xm8520d` machine (two cameras at once, layout
changes while decoding), whose decoder model decodes with libavcodec and
does not check the registers it does not read. Not run on a board yet. The
`h265` register images were set against those of a decoder that works on an
NBD88X09S-KL (six pictures, IDR and P, at the coded size and scaled down):
vigil's are the same, register for register. Not covered by those records
yet: long-term reference pictures, scaling lists, tiles, cropping, PCM.

What an NBD88X09S-KL showed (core 0x80017030, build 0x1f52): IRQ 108 is the
decoder's; H.264 decodes only in mode 15 (High 10), a mode 0 run hanging the
core until a reboot.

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
