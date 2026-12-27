# SigmaStar

| | infinity2m |
|---|---|
| SoCs | SSR621Q (NVRs) |
| Role | NVR: decodes network cameras |
| `VIGIL_PLATFORM` | `sigmastar` |
| SDK | the i2m NVR SDK's MI libraries (2020-03), shared |
| C library | glibc |
| UI format | ARGB8888, colour key |
| Status | **experimental**: run only in emulation ([qemu-bench](https://github.com/OpenIPC/qemu-bench)'s `ssr621q` machine), not on hardware |

Up to 16 channels. Channel *i* is shown through input port *i* of
`MI_DISP` video layer 0, which the display scans out on HDMI and VGA at the
same timing; its decoder is whichever `MI_VDEC` channel is free when it
opens (see below). By default (`display.video_aspect: stretch`) the
picture's window is the whole tile. In `fit` it is a window fitted inside
the tile at the camera's display aspect ratio (a sub-stream at its main
stream's; see [architecture](../architecture.md), "The picture's shape"),
centred, with black bars in the rest of the tile. Either way the decoder
shrinks the picture to about the window's size (below, "Picture
geometry"). In `fill` the window is the whole tile, the decoder
shrinks the picture to about the size that covers it, and the display's
zoom-in window shows the middle of that (below).

The UI is drawn on the GOP framebuffer `/dev/fb0` above the video layer.
fbdev.ko sets its size and format from `fbdev.ini` (1280x720, ARGB8888 on
OpenIPC); vigild checks them and paints tiles magenta, which the GOP's
colour key makes see-through.

The mouse pointer is fbdev.ko's hardware cursor (`FBIOSET_CURSOR_ATTRIBUTE`),
a window on GOP 0 above the UI's GOP 1, set up by `fbdev.ini`'s
`[FB_CURSOR]` section (memory `E_MMAP_ID_HW_CURSOR`). A move is one ioctl
and no redraw, so the pointer follows the mouse once a frame, at the
output's 60 or 50 Hz, however busy the UI is ([ui.md](../ui.md), Input).
What vigild does with it follows from fbdev.ko and the region code under
it (opensigmastar `kernel/rgn`): GOP 0 cannot scale, so fbdev.ko places it
1:1 in output pixels, and vigild scales the position and the arrow from
the UI's 1280x720 to the output; GOP 0 has no ARGB8888, so the arrow goes
as ARGB1555 (alpha 0 and 255), `[FB_CURSOR]`'s own `FB_HWWIN_FORMAT` being
unused; and each call waits for the next vsync, so a thread of vigild's own
makes the calls with the newest position. Without `[FB_CURSOR]` in the
file fbdev.ko loaded (`default_config_path_file`) LVGL draws the pointer
instead: the cursor ioctl would dereference a NULL pointer in fbdev.ko.

Layouts and full screen ([ui.md](../ui.md)) move a channel's input port
window (`hal_display_set_tile`). A smaller tile shrinks the decoder's
output at once; a larger one is enlarged by the display until the next
keyframe, where a new decoder takes over at the new size (making the
output larger on a running decoder scrambled the pictures in emulation).

Whenever a decoder is replaced (a larger tile, the main stream in place of
the sub-stream full screen, a reconnect), the port keeps showing the old
decoder's last picture, enlarged, until the new one's first picture: the
new decoder is made beside the old one when the heap and `mi_vdec` have
room for both, else the old one goes without the port being cleared, and
the port keeps the old picture's size until a picture of the new size has
reached it (`RecvBuf_W/H` in `/proc/mi_modules/mi_disp/mi_disp0`; set at
once, the display read the old picture at the wrong size). A decoder made
beside the old one holds a second `MI_VDEC` channel number until it goes
on screen; when another channel needs a number and none is free, that
takeover is finished at once (its port keeps the old picture until the
new decoder's first), rather than the other channel saying "no decoder"
until the core asks again 10 s later: with 4 numbers, a 2x2 page coming
back from full screen ran into it every time. In emulation
the new decoder's first picture comes about 5 s after the switch; an
`MI_VDEC` channel bound to nothing decodes nothing there.

## Zero channel

The [zero channel](../api.md#zero-channel) (the screen in a browser) needs
the picture the monitor shows, and this display cannot give it: it has no
writeback, and `MI_DISP_GetScreenFrame`, though in the SDK's API, is
answered by the SDK's `mi_disp.ko` with an error without looking (its
`MI_DISP_IMPL_GetScreenFrame` is `return 31`); the display HAL whose source
the boot release has (opensigmastar `kernel/disp`) reads nothing back
either. So the picture is made in software: the UI from LVGL's own pixels as it draws them, and each tile
from its decoder's newest picture (`hal_display_grab`): while a viewer is
connected each decoder's output port keeps a user queue of one
(`MI_SYS_SetChnOutputPortDepth(1, 4)`, back to `(0, 4)` when the last
viewer goes), read with `MI_SYS_ChnOutputPortGetBuf` a row at a time after
`MI_SYS_FlushInvCache`, scaled to the port's window and handed back at
once. The decoders' pictures are linear NV12 in emulation; any other
layout (tiled, compressed) is logged once and the tile stays black.

**The video stream** (`zero_channel.stream`, RTSP `/ch0`) is that same
picture encoded by `MI_VENC` (`hal_zero.h`: `push`). While it runs and
someone watches it (an RTSP or NETIP client of it, the web's zero channel
tile), and for 5 s after the last one leaves, the zero channel composes
the screen as for a viewer (`kvm_feed_start` in `src/app/kvm.c`; it runs
5 s from its start too, so its size is known to a `DESCRIBE`). Composing
took 45 % of a core on the SSR621Q at 1280x720 with no one watching; in
between it costs nothing and its buffers (3.5 MiB) are freed. It composes
at the stream's rate (composing at most half the time,
as a viewer's pictures) and size (nearest pixel from the screen's
1280x720), and hands each picture to `hal_zero_push`. That copies it into
an encoder input buffer (`MI_SYS_ChnInputPortGetBuf` on `VENC` channel 0,
not waiting: a busy encoder loses the picture), as NV12 in full range
(JFIF's), flushes the cache and gives it back; a thread reads the
pictures (`MI_VENC_GetFd`, `MI_VENC_GetStream`) and hands them on, each
with the time it was pushed. **MJPEG only**: i2m's MI_VENC has the JPEG
engine and no H.264 or H.265 one. `open_mi_venc.ko` keeps a table of
each chip's encoders, and the infinity2m entry has only JPEG (its boot
log says just `create dev:2`). Asked for H.265 it answers "DevID not
found"; asked for H.264 it fails every size ("should align with 0x0").
So the stream is MJPEG whatever `zero_channel.codec` says, sent over
RTSP as RTP/JPEG (`docs/rtsp.md`), CBR at the configured rate, the size
in 16s (the engine takes 8 by 2, from 16x16), at most 1280x720 (auto:
1280x720). The browser's Live view cannot show it; the Console shows the
screen there.

**A keyframe decoded on the side** (`hal_dec_still`: a snapshot at the
main stream's size while the tile decodes the sub-stream, or a channel
off screen, which has no decoder here: `dec_shown_only`): a spare
`MI_VDEC` channel and its share of the heap's account (`dec_footprint`),
the keyframe sent with `bEndOfStream` so the picture comes out at once,
copied, and the channel given back. Refused, with why, when the heap has
no room for it beside the channels' decoders. One such picture is in
memory at a time, on every platform (`snapshot_key_pic`): a camera's 4K
one is 12 MiB, 15 with its JPEG, and an SSR621Q, with 80 MiB for
everything, has no room for two. Nor always for one: with 13 MiB
available a 2592x1944 picture had the kernel kill vigild for memory. So
the memory available is read first (`pic_room.h`, every platform), and
where it is short the picture is made 2 or 4 times smaller each way as it
is copied out of the media memory.

**Single JPEGs** (`hal_zero_jpeg`: the Console's pictures, the snapshots
and `/image.jpg` at a size) come from the same JPEG engine on a channel of
their own (`VENC` channel 1, fixed Q factor), set up for one size and
quality and kept (`src/app/hw_jpeg.c`: given back when the Console's last
viewer leaves; a snapshot leaves it set up for the next, and encodes in
software rather than wait while the Console's picture is on it). vigild scales the picture
first; a size the engine does not take (width not in 8s, height odd,
below 16x16, past 2688 wide or 7225344 pixels) is encoded in software.
Not run on a board yet.

`libmi_venc.so` is opened when the stream is first asked for, not linked:
without it (or without `open_mi_venc` loaded) the Zero channel page says
why and nothing else changes. The firmware loads `open_mi_venc` after the
other MI modules and ships the library from the same SDK build as the
other i2m MI libraries. The stream costs the CPU the composing (about
what one Console viewer costs) for as long as it is on. On an SSR621Q the
module and library load, and `/ch0` plays as MJPEG over RTSP (with
OpenIPC/firmware#3181's image).

## Picture geometry

Each tile is mapped from the UI's 1280x720 to the output's own size, edge by
edge (`aspect_map`, even pixels), and in `fit` the picture's window is
fitted inside the mapped tile (`aspect_fit`), so on a 5:4 or 16:10 output,
where the UI is stretched, the picture keeps its shape: a 16:9 camera full screen at
1280x1024 is 1280x720 with bars above and below. What the SDK's modules do,
read off them:

- **mi_disp**'s zoom-in window (`MI_DISP_SetZoomInWindow`) is a rectangle
  of the port's source picture (`u16SrcWidth` x `u16SrcHeight`, the
  decoder's output), every edge even (open_mhal's
  `_HalDispIfGetInfoInputPortCrop` refuses odd ones); one outside the
  source is dropped with only a log line. mi_disp keeps it and crops every
  picture to it on its way to the MOP (`MHAL_DISP_InputPortSetCropAttr`:
  the plane's address moved to the corner, the low four bits of x in the
  window's ADDR16 field, the source size and the scaling ratios the
  part's), whatever the picture's size, until it is given another: in
  emulation the top left of a larger picture showed, enlarged, after a
  fill tile went back to fit and then full screen. So vigild sets it at
  every placement of a port, to all of the picture outside fill, as the
  SDK's NVR demo ends a zoom (`st_main_vdec.c`). In fill the part is never
  larger than the window, as the display only enlarges (next point).
- **mi_disp** (open_mhal's `_HalDispIfSetInputPortAttr`, the MOP windows)
  only enlarges: a window larger than the port's source size gets the ratio
  source / window, a smaller one 1:1, so the picture's top left part shows
  and the rest is cut. In emulation (the SDK's modules on the emulated
  hardware) it shows the frame's content size, not the buffer's: for a
  1080-line stream scaled to 720 lines mi_vdec marks 714 of them as content
  (below) and mi_disp spreads those over the window.
- **mi_vdec**'s output port size (`MI_VDEC_SetOutputPortAttr`) is checked
  for 8..8192, even, and no larger than the channel's picture
  (`_MI_VDEC_ChkOutputPortAttr`); nothing about 16. The scaler's frames are
  sized by `CalcScaleDown`: the size asked for rounded **up** to a multiple
  of 8, and no less than an eighth of the picture (rounded up to 8). The
  scaler takes the whole decoded frame, the lines below the crop included:
  a 1920x1080 stream (1088 coded) scaled to 1280x720 has content 1280x714
  (`Content_W/H` in `/proc/mi_modules/mi_disp/mi_disp0`).

So vigild asks the decoder for the window's size rounded **down** to a
multiple of 8 (never larger than the window, which would be cut) and no
smaller than an eighth of the picture (`aspect_scaled_size`); the display
enlarges that by the few pixels left. Where the window is smaller than an
eighth of the picture (a 5 MP main stream in a 4x4 tile at 720p, 240x180
for 2592x1944: the decoder gives 328x248 at least) the picture is cut, not
squeezed: give such cameras a sub-stream. The SDK's decoder sample uses DIVP
behind the decoder there.

### Digital zoom

The UI's digital zoom ([ui.md](../ui.md#digital-zoom)) reaches the
display as `hal_display_set_zoom`: a rectangle of the tile in 1/65536ths
of its width and height, kept per channel as it is and turned into
pixels at every placement of the port (`port_place`, through
`sstar_port` in `sstar_geom.c`), so it follows a new tile, fill, a new
output mode or margins, and a new decoder (the sub-stream for the main
one full screen, a new picture size) without the UI saying it again:

- The window and the part of the picture at 1x are worked out as before
  (fit's window, fill's crop of the decoder's output, never larger than
  the window); `aspect_zoom` then takes the zoomed part of the tile: the
  part of the picture it covers becomes the zoom-in window, and the
  window is the tile, or less of it where the zoomed part reaches into
  fit's bars. Every edge even, inside the decoder's picture, and the part
  cut again to no larger than the window (mi_disp only enlarges).
- x even is enough for mi_disp (open_mhal's crop check), as in fill; the
  low four bits of x go to the MOP's ADDR16 field. The stock qemu-bench
  MOP model ignored that field, and a crop whose x was not a multiple of
  16 showed shifted by up to 15 source pixels: a zoom needs the changed
  model, as fill did.
- The decoder outputs the picture up to as many times larger than the
  window as the zoom, rounded down to 2, 4 or 8 (`sstar_out_size`, still
  no larger than the picture): the part shown at 2x is then the decoder's
  own pixels at about 1:1, not the window's picture enlarged twice. The
  rounding keeps the part no larger than the window (which the display
  could not shrink), and keeps the decoders made again few: a larger
  output is a new decoder from the next keyframe, as for a larger tile
  (the old picture enlarged meanwhile), a smaller one is set at once. In
  a grid a sub-stream's own size is the most it gets, so only single view
  with a main stream asks the heap for much more (its decoder's frames at
  up to the picture's size, counted in `dec_footprint` as any other).
- The zero channel's picture follows: it reads the port's window and
  zoom-in window as they are (`hal_display_grab`).

## Channels, decoders and memory

| | limit | evidence |
|---|---|---|
| tiles | 16 | `MI_DISP_INPUTPORT_MAX 16` (`mi_disp_datatype.h`); the SDK's display test binds layer 0's ports as DISP channels 0..15 |
| `MI_VDEC` channels | **4 or 32** | the SDK's `mi_vdec.ko` (2020-03) sets its `MaxChnNum` in `_MI_VDEC_CreateDevice`: 32 when the chip's efuse UUID (bits 16..47, efuse regs 0x17/0x18) reads zero, **4 otherwise**; `/proc/mi_modules/mi_vdec/mi_vdec0` shows it. A `mi_vdec.ko` from a vendor's 16-channel i2m NVR firmware has a fixed limit of 32 instead |
| picture | 4096 x 4096 | `dec_max_w`/`dec_max_h`: XM's own firmware on these boards shows 4K and 12 MP (4000x3000) cameras; past that `MI_VDEC_CreateChn` refuses, and a picture that does not fit the heap's account gets no decoder |
| media heap | 160 MiB | `mma_heap=...,sz=0xA000000` on 256 MiB boards; about 157 MiB free with the display up |

The 4-channel case is what the emulated SSR621Q shows (its efuse holds a
real chip's UUID): `MI_VDEC_CreateChn` refuses channel 4 with
`0xA0082002` (invalid channel). Real SSR621Q boards are limited the same
way with the SDK's module. OpenIPC's `open_mi_vdec` leaves the UUID check
out, and its `/proc` file shows `ChnNum 32` on the user's SSR621Q. vigild
copes with either: it hands out `MI_VDEC`
channel numbers as decoders open (the one free longest), learns the limit
from that refusal, and decodes only the channels on screen
(`dec_shown_only`), so with 4 decoder channels a 2x2 page and paging
through all 16 cameras work, and a 3x3 or 4x4 layout decodes 4 of its tiles
(the others say "no decoder" and get one as soon as one is free).

**Memory.** `MI_VDEC` allocates its frame buffers only when the first
picture decodes, after `MI_VDEC_CreateChn` has succeeded, so vigild keeps
its own account of the heap: what is free with no decoder open (from
`/proc/mi_modules/mi_sys_mma/mma_heap_name0`), less 4 MiB, against an
estimate per decoder, and refuses a decoder that would not fit; the
channel reports "no decoder" and tries again when another decoder closes.
What the decoders took in emulation, read from that file:

| stream | refs | heap per decoder |
|---|---|---|
| 1280x720 H.264 | 3 | 8.2 MiB + output pictures |
| 1280x720 H.265 | 3 | 5.6 MiB + output pictures |
| 640x360 H.264 | 3 | 3.0 MiB + output pictures |
| 352x288 H.264 / H.265 (sub-streams) | 3 | about 1.5 MiB |

Sixteen 720p decoders fit (6 H.264, 5 H.265 and five 640x360 in a 4x4 view
took 95 MiB, 64 MiB were left); 1080p or 4 MP main streams fit far fewer.
Sixteen CIF sub-streams took 24 MiB.

**Sub-streams.** The 9- and 16-window views are meant for the cameras'
sub-streams: a tile of a quarter of the screen or less shows the camera's
sub-stream (an RTSP camera's `sub_path`; derived for NETIP and Dahua, the
same channel's sub-stream), a larger tile and full screen its main
stream, and recording always takes the main stream
([architecture](../architecture.md)). Give RTSP cameras a `sub_path` (the
vendor's second stream, e.g. `/stream2` or `/h264Preview_01_sub`):
without one they decode their main stream in every tile. Both streams of every camera stay connected, and a switch
between them (full screen and back, another page) opens the decoder at
once from the GOP the stream kept, the whole GOP so far sent in one go
([architecture](../architecture.md), "Main stream and sub-stream").
`MI_VDEC_SendStream` takes it into the bitstream buffer in a few
milliseconds (a 720p GOP of 500 KiB in a 1 MiB buffer); the decoder is in
`E_MI_VDEC_DISPLAY_MODE_PREVIEW` and the display port in free-run, so what
is decoded faster than the display shows is not shown. In emulation the
first picture after the switch was the live one, without artefacts; what
the board's VPU makes of a GOP burst was seen on an SSR621Q: all of it
shown, fast. So the pictures of the past are kept off the screen
(`hal_dec_catch_up`): the decoder is bound to nothing until it has given
nearly all of those sent (`catch_up.h`), a thread takes and drops them, and
then it is bound to the display. The caches take about 1 MiB per 720p main stream
at 1.5 Mbit/s with a 3 s GOP and 128 KiB per sub-stream; all of them at
most 24 MiB of the about 80 MiB Linux has.

The bitstream buffer is sized as the SDK's decoder sample does (512 KiB up
to D1, 1 MiB up to 1080p, 2 MiB above) and grows, with a new decoder, at a
keyframe that does not fit, up to 4 MiB.

The SDK has no `mi_hdmi`. The HDMI transmitter is
[opensigmastar](https://github.com/OpenIPC/opensigmastar)'s
`open_hdmitx.ko`, built from SigmaStar's source, and vigild switches it on
by writing the display's timing to `/sys/kernel/open_hdmi/output`. Without
that module only VGA has a picture.

The display hands the transmitter RGB (its colour engine's output, the
same as the VGA DAC's; "Picture" below), and open_hdmi must say so:
`enInColor` RGB444, as SigmaStar's own U-Boot for this chip does
(`boot_621_release`, `common/cmd_bootlogo.c`: RGB444 in and out) and as
XM's firmware's `mi_hdmi.ko` does whatever its application asks
(`_MI_HDMI_ChkColorFormatForSpecTiming` forces RGB444 in, and YCbCr 4:4:4
out once the sink's EDID reads, the transmitter converting). An
open_hdmi that declared YUV444 in and sent it out unchanged under a YCbCr
AVI infoframe gave a green picture on boards (the UI too) while VGA was
right; opensigmastar's `hdmi-color` change sends RGB444 by default
(`color=yuv444` has the transmitter convert to YCbCr for a sink that wants
it).

### B-frames

`mi_vdec` gives pictures out as it decodes them, whatever the channel's
display mode, with the firmware it loads by default
(`chagall-latency.bin`): a stream with B-frames, which cameras do not send
and HLS nearly always has, showed them out of order. With the other
firmware (`chagall-normal.bin`, `MI_VDEC_InitDev`'s `bDisableLowLatency`)
`mi_sys` stopped within seconds of eight decoders bound to the display, also
after the module was loaded afresh. So the decoder of a stream whose SPS
says it reorders pictures is not bound to the display: `order_main` takes
its pictures, puts them in order (`pic_order.h`) and injects them into the
display's port (`MI_SYS_ChnPortInjectBuf`, nothing copied). A picture
injected is gone from the process, its mapping too: reading it afterwards
was a kernel oops, so the zero channel and the snapshots get a copy made
before. On an SSR621Q, a 25 fps clip with its frame numbers drawn in, read
off the zero channel: 13 of 65 readings went back before, none of 58 after.

## Video memory: the Mode's table

The SSR621Q has no analytics engine, so Operation > Mode trades nothing
for analytics here. Its NVR table ([detection.md](../detection.md#what-fits-the-modes-trade),
`hal_mem_budget`) still has the largest camera picture decoded (2MP to
12MP: the decoder takes up to 4096 x 4096), the local display (Live view,
Menus only, None) and a row per channel count. The page says once that
there is no analytics engine. Each row shows the video memory its
decoders take of the media heap, and a row that does not fit says why:
its memory, or the decoder's channels. A camera whose main stream is
larger than the picture size chosen still records it. Full screen and
playback then show its sub-stream, with the note, as on Novatek
(`channels_set_dec_cap`, `play_set_cap`). Menus only decodes no tile
(`hal_caps().decoder` off). None also leaves the display device alone
(no MI_DISP, no UI, no zero channel). The heap's account and the stills'
decoder stay.

**Measured** with `tools/sstar_decmem` on the user's SSR621Q (OpenIPC's
`open_mi_vdec`, 160 MiB heap, vigild stopped). The tool opens one decoder
at a time, as `vdec_make` does. It sends the stream until four output
pictures are held, the port's queue. Then it reads
`/proc/mi_modules/mi_sys_mma/mma_heap_name0` chunk by chunk. The streams
were the user's cameras' own (5MP, 4K, 4MP H.265 main streams; 800x448
and 704x576 sub-streams, one H.264) and synthetic ones (ffmpeg's
`testsrc2`, one reference, no B pictures) at the sizes and codecs the
cameras lack. A decoder's chunks:

| chunk | what | 704x576 | 1920x1080 | 3840x2160 | 4000x3000 |
|---|---|---|---|---|---|
| `vdec-esBuf` | the bitstream buffer (`buf_for`) | 512 | 1024 | 4096 | 4096 |
| `work-buf` | 104 KiB H.264, 172 H.265 | 104 | 104 | 104 | 104 |
| `comprs-frm-buf` | 2 decoded pictures at 1.5 bytes a pixel (not compressed, despite the name), more where the stream's SPS asks | 1192 | 6120 | 24480 | 35256 |
| `mv-buf` | their motion vectors: H.264 80 bytes a macroblock, H.265 about a fifth of that | 288 | 1376 | 5080 | 7536 |
| `fbc-ytbl-buf`, `fbc-ctbl-buf` | | 72 | 224 | 800 | 1144 |
| `vdecN-outM` | output pictures, NV12 at the size asked (a tile's, full screen 1920x1080): up to 4 | 4 x 594 | 4 x 3060 | 4 x 3060 | 4 x 3060 |
| **a decoder (H.264)** | | **4544** | **21088** | **46800** | **60376** |

These are KiB, H.264, the codec that takes more (its motion vectors).
H.265 4K takes 42820 KiB. 1280x720 takes 9984 KiB and 2592x1944 33120 KiB.
The cameras' H.265 5MP and 4K main streams and their 800x448 H.264
sub-stream (4132 KiB) agree with these. The DPB's picture count follows
the stream's SPS, not `u32RefFrameNum`: references 1 to 5 asked for a
one-reference stream all gave two pictures.

Two chunks are allocated once for the whole device. The VPU's common buffer
(`vpu-common`, 1716 KiB) comes with the first decoder. The VLC buffer
(`vlc-buf`) is sized by the largest picture open: 512 KiB up to D1,
1280 at 1080p, 2432 to 3200 at 4MP, 4480 (synthetic) to 5504 (the
camera's) at 4K, 6656 at 12MP. The display's planes take nothing from the
heap: the video layer shows the decoders' own output pictures, and the
UI's GOP layer is fbdev's memory. The zero channel's MJPEG encoder takes
its ring (`venc-ring-mem0`, 1368 KiB), watched or not.

**The table's figures** (`hal_sigmastar.c`, `hal_mem_budget`). These are
data for the shared model (`nvr_budget.c`'s `nvr_dec_cost_kb`,
`hal_dec_cost_t`; [detection.md](../detection.md#what-fits-the-modes-trade)):
- the heap free when `hal_init` ran: 161788 KiB, which the page shows as
  157 MB;
- every layout's part: `MMA_RESERVE`, 4 MiB (the VPU's common buffer, the
  VLC buffer up to D1);
- the zero channel's 1368 KiB, unless there is no display;
- a decoder, fitted to the chunks above (never under them, at most 2%
  over):
  - two pictures, each 1.9 bytes a 32-aligned pixel plus 32 KiB;
  - the bitstream buffer in `buf_for`'s steps;
  - a 172 KiB work buffer;
  - four NV12 output pictures of at most 1920x1080.

  That counts 4629 KiB at D1, 21252 at 1080p, 47580 at 4K and 61222 at
  12MP;
- the VLC buffer's growth at the largest picture: 0.68 bytes a pixel less
  512 KiB (5037 KiB at 4K);
- in the live view only, the larger of two things, since only the tiles
  on screen are decoded (`shown_only`):
  - a split of all the channels at D1 sub-streams, with one main stream
    at the size chosen decoded beside it (a snapshot's still, a Day
    summary thumbnail: `hal_dec_still`), plus the VLC buffer's growth;
  - two main streams at the size chosen alone (a full-screen tile and a
    playback or a still, the grid's decoders closed), plus the VLC
    buffer's growth.

  Where the second is the larger, two rows can show the same figure; the
  row then says so ("Only the tiles on screen are decoded: full screen
  and a playback (2 main streams) take more than 4 tiles with a still
  beside them"). Before this, the grid was counted without the still
  beside it, so 4 and 9 channels showed the same figure with no reason
  given.

A live view with more channels than `mi_vdec` takes does not fit. vigild
reads that limit from the module's `/proc` file (`MaxChnNum`, or
`ChnNum` on OpenIPC's module), or learns it from a refusal.

The SSR621Q's table (OpenIPC's `open_mi_vdec`, 32 channels; MB of the
157):

| picture | Live view, 4 / 9 / 16 channels | Menus only | None |
|---|---|---|---|
| 2MP | 47\* / 67 / 99 MB | 5 MB | 4 MB |
| 4MP | 65\* / 77 / 108 MB | 5 MB | 4 MB |
| 8MP | 103\* / 103\* / 129 MB | 5 MB | 4 MB |
| 12MP | 132\* / 132\* / 144 MB | 5 MB | 4 MB |

\* full screen and a playback (two main streams) take more than the
grid with a still beside it; the row says so.

**Run on the board** (a vigild from `/tmp`, the user's cameras, the
configuration's `mode` edited):
- **12MP, Live view:** the page's table above. The log says
  `the Mode's figures: 161788 KiB of the heap, 32 decoders at once`.
- **4MP, Live view:** the 5MP and 4K cameras' main streams are
  `main_capped` (shown from their sub-streams), the two 4MP ones
  (2688x1520, 2560x1440) are not, and all five record.
- **4MP, Menus only:** `decoder no`; no channel decodes; all five record.
- **4MP, None:** `display no, decoder no`; no zero channel ("no screen to
  encode"); all five record. Linux had 7 MB more RAM than with the live
  view (31.6 against 38.8 MB used).

Every row fits. With the SDK's `mi_vdec.ko` and a real chip UUID (4
decoders), 9 and 16 channels in the live view do not fit ("a split of all
16 channels needs 16 decoders, the recorder's decoder takes 4"). Menus
only and None fit any count there, since they decode no tile. The Linux side
(80 MB on the SSR621Q) is not part of the table.

## What you need (none of it is in this repository)

- **Headers**: opensigmastar's `include/infinity2m`, the MI headers that
  match the SDK's libraries.
- **Libraries**: `libmi_sys.so`, `libmi_vdec.so`, `libmi_disp.so`,
  `libmi_ao.so` and `libmi_common.so` from the i2m NVR SDK. OpenIPC firmware ships them in `/usr/lib`
  (`sigmastar-osdrv-infinity2m`).
- **A cross toolchain** for `arm-openipc-linux-gnueabihf` (glibc).
- **libyaml for the target** (`yaml.h`, `libyaml.so`): the configuration
  file is YAML. `cmake/toolchains/cross.cmake` looks in the toolchain's
  sysroot (OpenIPC firmware builds with `yaml-cli` have it); otherwise add a
  firmware build's staging directory with `-DCMAKE_FIND_ROOT_PATH=<firmware>/output/staging`,
  or give `-DLIBYAML_INCLUDE_DIR=… -DLIBYAML_LIBRARY=…`.
- **libmbedcrypto for the target** (`mbedtls/gcm.h`, `libmbedcrypto.so`,
  mbedTLS 2.28 or 3.x): it seals the passwords vigild keeps
  ([security.md](../security.md)). OpenIPC images carry it
  (`mbedtls-openipc`); found the same way as libyaml (the staging
  directory, or `-DMBEDCRYPTO_INCLUDE_DIR=… -DMBEDCRYPTO_LIBRARY=…`). The
  toolchain's sysroot may hold an mbedTLS of its own: put the firmware's
  staging first so the headers match the library on the image.
- **Optional, for the cameras' sound on HDMI**: faad2 (AAC) and libopus
  (Opus) for the target, found like libyaml (`-DVIGIL_AAC=OFF`,
  `-DVIGIL_OPUS=OFF` leave them out; G.711 needs nothing). OpenIPC
  firmware: buildroot's `faad2` and `opus` packages.
- **On the board**: the media modules and `/config` (panel timings, PQ
  tables, memory map, decoder firmware), loaded by the firmware's
  `load_sigmastar`, and opensigmastar's `open_hdmitx.ko` and `open_hdmi.ko`
  (`sigmastar-opensdk`; an `open_hdmi.ko` with `/sys/kernel/open_hdmi/audio`
  for HDMI sound, below).

## Build

```sh
cmake -B build-ss --toolchain cmake/toolchains/cross.cmake \
      -DCROSS_PREFIX=<toolchain>/bin/arm-openipc-linux-gnueabihf- \
      -DVIGIL_PLATFORM=sigmastar \
      -DSIGMASTAR_INCLUDE_DIR=<opensigmastar>/include/infinity2m \
      -DSIGMASTAR_LIB_DIR=<dir with libmi_*.so>
cmake --build build-ss
```

## Run

```sh
load_sigmastar             # the firmware runs it at boot
vigild -o /mnt/disk/rec -c rtsp://user:pass@camera/stream -c netip://admin:@dvr:34567/
```

## Output resolution

The UI is laid out on a 1280x720 screen, always; `display.output` (Display
→ Output on screen, `PUT /api/v1/config/display`) picks the timing the
display sends to HDMI and VGA:

| `display.output` | `MI_DISP` timing | open_hdmi |
|---|---|---|
| `auto` (default), `1280x720@60` | `E_MI_DISP_OUTPUT_720P60` | `720p60` |
| `1280x720@50` | `E_MI_DISP_OUTPUT_720P50` | `720p50` |
| `1920x1080@60` | `E_MI_DISP_OUTPUT_1080P60` | `1080p60` |
| `1920x1080@50` | `E_MI_DISP_OUTPUT_1080P50` | `1080p50` |
| `1280x1024@60` | `E_MI_DISP_OUTPUT_1280x1024_60` | `1280x1024p60` |
| `1440x900@60` | `E_MI_DISP_OUTPUT_1440x900_60` | `1440x900p60` |

`auto` is the monitor's own mode elsewhere; here open_hdmi reads the EDID
inside the kernel and passes nothing of it on, so `hal_display_preferred`
cannot tell and `auto` is 1280x720@60.

These are the modes both `MI_DISP` and open_hdmi have, at least as wide and
as tall as the screen. The GOP scales the UI layer to the output in
hardware: fbdev.ko keeps its buffer at `fbdev.ini`'s size, and vigild sets
the screen (the timing's size) and the stretch window's destination with
`FBIOSET_DISPLAYLAYER_ATTRIBUTES` (`MASK_SCREEN_SIZE | MASK_DISP_POS |
MASK_DISP_SIZE`); fbdev.ko then programs the GOP's scale registers
(`HSTRCH`/`VSTRCH`, 0x1000 = 1:1, 0xaaa for 720 → 1080). It refuses a
destination smaller than the buffer (EINVAL), so the GOP does not shrink:
1024x768 is not offered. The UI's 16:9 layout is stretched on 5:4 and 16:10
monitors. The video layer runs at the output's own size and each tile is
scaled to it (`to_output`), so a camera is decoded for its tile at 1080p
(960x540 in 2x2) rather than enlarged twice.

A switch (`hal_display_set_mode`) turns HDMI off, disables the display,
sets the new timing on HDMI and VGA, enables it, resizes the video layer,
moves every input port window (a decoder whose window grew is made again
at its next keyframe, as for a larger tile), scales the UI layer, and turns
HDMI on at the new timing; the ports and their bindings stay. If any step
fails, the old mode is set again the same way. vigild starts at the
configured mode directly; a mode this board does not have is logged and
1280x720@60 used. `fbdev.ini` needs no change: its `FB_TIMMING_*` is only
the start-up screen, which vigild sets anyway (a stretch left by an earlier
run stays in fbdev.ko).

On screen a new resolution must be kept within 15 s ("Keep this
resolution?"): with no answer, Undo, Esc or the right button, the old mode
comes back and nothing is saved. Through the API or the file it applies at
once, without that question.

## Margins, picture and HDMI sound

**Margins** (`display.margin_*`, `hal_display_set_margins`) put the screen
into the output's inner rectangle (`overscan_inner`: each margin a
percentage of the output, even). Each layer follows:

- *Video*: every tile is mapped into the inner rectangle (`to_output`,
  `overscan_map`) and its input port window placed there, as for a new
  mode; the video layer stays the whole output, its black background
  around. The zero channel reads the windows back into screen coordinates
  (`overscan_unmap`), so its picture is the 1280x720 screen, undistorted.
  In fill the zoom-in window is cut from the tile's window as placed in
  the inner rectangle, so the crop shows the same part with margins, and
  the zero channel's copy follows it (seen in emulation at 720p and
  1080p, 5 %).
- *UI layer*: the GOP's stretch window stays the whole output and the UI
  is shrunk into the buffer as LVGL flushes it (`hal_ui_fbdev.c`,
  `soft_flush`: nearest pixel, which keeps the colour key exact; the
  margins black). The GOP cannot do it: GOP 1 never shrinks (open_mhal's
  `HalGopSetStretchWindowSize`, "GOP1 Not Support H/V scaling down"; any
  margin at 720p needs that), and a placed destination smaller than the
  screen (`FBIOSET_DISPLAYLAYER_ATTRIBUTES` with `u32Xpos/u32YPos` and a
  smaller `u32dstWidth/Height`, which fbdev.ko takes) is undone by fbdev.ko
  itself: its vsync interrupt (`_sstar_FB_VsyncISR`) compares the
  destination with the display's timing and queues
  `GOPTimingSync_WorkHandler`, which sets it back to the whole timing,
  keeping the position (switched on at open, nothing switches it off; seen
  in emulation). The UI's coordinates do not change: LVGL, the mouse, the
  zero channel's input and picture all stay 1280x720.
- *Pointer*: the hardware cursor's position and arrow are scaled into the
  inner rectangle (`cursor_output`), so it reaches every UI pixel and
  nothing outside.

**Picture** (`display.picture`, `hal_display_set_picture`): MI_DISP's HDMI
and VGA parameters (`MI_DISP_SetHdmiParam`/`SetVgaParam`: luma, contrast,
hue, saturation 0..100, 50 the non-linear curves' unity in open_mhal, which
build the colour engine's matrix from them; sharpness to the peaking
filter, which needs the PQ tables, "Peaking is not set" without them; for
VGA the gain, the DAC's trim):

| preset | luma | contrast | hue | saturation | sharpness |
|---|---|---|---|---|---|
| standard | 50 | 50 | 50 | 50 | as started |
| bright | 50 | 60 | 50 | 50 | as started |
| soft | 50 | 44 | 50 | 45 | -25 |
| vivid | 50 | 58 | 50 | 64 | +10 |

Every preset keeps each output's matrix as `MI_DISP_GetHdmiParam`/
`GetVgaParam` answer it and sends a VGA gain of 50. Until a preset
other than standard is chosen vigild sets nothing. The values show in
`/proc/mi_modules/mi_disp/mi_disp0` (the `Luma Contrast Hue Saturation
Sharpness` columns per interface). What the display does with them, from
open_mhal's source (opensigmastar `kernel/disp`), mi_disp's code and the
boards:

- *One colour engine, before both outputs, after the UI is mixed in.*
  open_mhal drives one engine for HDMI and VGA (`HAL_DISP_COLOR_CSC_ID`
  in `hal_disp_if.c`; matrix 1 in `hal_disp_color.c`): a YUV->RGB matrix,
  the product of the YUV->RGB table, the hue/saturation matrix, the
  contrast diagonal and a fixed colour correction. Its RGB goes to the VGA
  DAC and to the HDMI transmitter. On the boards the presets changed the
  colour of the UI as well as of the video, and the GOP is set to output
  YUV (open_mhal's `hal_gop.c`, `E_HAL_GOP_OUT_FMT_YUV`; `fbdev.ini`'s
  `FB_HWLAYER_OUTPUTCOLOR = 1`, in XM's firmware too), so the UI layer is
  mixed in **before** the engine, not after it: every preset is a change
  to the whole screen. (An emulator model had the UI mixed after the
  engine and keeping its colours; that came from MStar's TV chips, not
  from this one.)
- *The matrix.* `_HalDispIfSetDeviceInit` sets the engine to the HDTV
  (BT.709) table with the controls at 128, its unity: Standard, never
  left, is that. `MI_DISP_GetHdmiParam`/`GetVgaParam` answer
  BT601_TO_RGB_PC with 50s and gain and sharpness 0: mi_disp's own
  defaults (`_MI_DISP_CreateDevice`), which reach the engine with a Set.
  XM's own firmware for these boards (NBD80S16S-KL V4.03.R11) sets the
  parameters at start (`XmCap_ViVo_Vo_configPubAttr`) with the matrix as
  read back, so it runs BT.601; the presets keep the matrix read back too.
  (An earlier vigild chose BT.709 from an emulator's registers.) Standard
  at start and Standard after another preset can so differ a little in
  saturated colours, not in greys.
- *The VGA gain.* `_HalDispIfSetDeviceVgaParam` turns it into the DAC's
  trim of each channel (`HalDispSetDacTrimming`, DAC bank 0x1127 regs
  0x1a-0x1c) through a curve centred on the chip's own trim (read at
  device init): 50 keeps the trim, 0 puts all three channels at the
  curve's bottom (0 when the chip has a trim). vigild used to send the 0
  read back, for every preset but standard: the likely cause of Soft's
  blue on a board's VGA, which had no gamma to blame. It sends 50, the
  look of Standard; HDMI ignores the gain. (XM's firmware sends 15.)
- *No gamma.* The gamma table (`MI_DISP_DeviceSetGammaParam`, DISP_TOP
  bank 0x112b, 33 points for each of three channels) does not act on RGB
  on this display: with the same curve on all three, 0.8 (the old Bright)
  turned the whole screen purple and 1.1 (the old Vivid) green on a
  board, which is what a curve on Y, Cb and Cr does (Cb and Cr lifted
  from 128, or lowered). Which table is Y is not known, so vigild leaves
  the gamma off, as the display starts (`gamma_en 0`), and switches it off
  once with the first preset in case an earlier vigild left it on. The
  looks are in contrast and saturation alone (XM's firmware never sets
  a gamma table either; its `pq.ini` has `gamma_en = 0`): both scale the engine's
  matrix, which keeps a grey grey. Luma and hue stay at 50: the luma is
  an offset (`OP2` regs 0x46/0x47, the same value three times) whose
  place, before or after the matrix, is not established either.

**HDMI sound** (`display.hdmi_volume`, `display.hdmi_mute`,
`hal_audio_set_volume`, and the camera heard: `hal_audio_open`/`write`/
`close`, [architecture](../architecture.md#sound)). The path, read off the
sources and binaries, implemented from the SDK's headers and audio demo:

- The i2m's audio block feeds the HDMI transmitter itself; there is no
  I2S/SPDIF input to choose in open_hdmitx (its audio source and FIFO
  calls are empty). open_mhal's `HalAud2Hdmi` routes the audio DMA to it
  when an output device with the HDMI flag opens (`MHAL_AUDIO_OpenPcmOut`).
- MI_AO devices (the SDK's audio demo, `open_mi_ao.ko`'s strings,
  `open_mhal.ko`'s device table): 0 line out (DAC), 1 I2S out, 2 HDMI,
  3 HDMI and line out, all on one DMA channel and one digital gain stage.
  vigild opens device 3 (HDMI and the line out, on boards that have one),
  device 2 when 3 is refused: `MI_AO_SetPubAttr` (48 kHz, 16-bit, stereo,
  I2S master, 8 frames of 1024 samples), `MI_AO_Enable`,
  `MI_AO_EnableChn(dev, 0)`, then `MI_AO_SendFrame` with the interleaved
  frames (the demo's layout: `apVirAddr[0]`, `u32Len` the bytes), retried
  while the buffer is full. `libmi_ao.so` takes `CamOs*` from
  `libmi_common.so` without naming it (no `NEEDED`): vigild links both.
  The core resamples to 48 kHz; `MI_AO_EnableReSmp` is not used.
- The volume is `MI_AO_SetVolume` on that device, whole dB -60..+30 (the
  shared gain, 0.5 dB steps), 0 muted and 1..100 as (v - 100) / 2 dB (100
  is 0 dB: camera sound would clip above); `MI_AO_SetMute` zeroes the
  samples in `SendFrame`. Both answer "has not been enabled" until
  `MI_AO_Enable`, so the setting is kept and applied when the device
  opens. The HDMI transmitter itself has only a mute, which also stops
  the audio packets (TVs resynchronise): not for the user's mute.
- open_hdmi set `bAudioEn = false`: the transmitter sent no audio packets.
  opensigmastar's `hdmi-audio` change adds `/sys/kernel/open_hdmi/audio`
  (and `audio=` at load): `48000`, `44100`, `32000` or `off` (default, as
  before). With it on, open_hdmitx writes N/CTS from its fixed table
  (48 kHz: N 6144, CTS 27000), the channel status and the audio infoframe.
  open_hdmi keeps the setting across `output` writes (vigild's mode
  switch turns HDMI off and on again: the audio comes back with it) and
  sets the attributes again at once when it changes while HDMI is on.
  vigild writes `48000` when its output opens and `off` when it closes.
  On a hot plug the transmitter's own state machine sets the audio up
  again from what it was given (`hdmitx_audio_flag` and the rest,
  `drvHDMITx.c`); nothing is needed from vigild for that, as read from the
  source.

`u32ChnCnt` is 2 for stereo. With 1, `libmi_ao` takes the interleaved samples
for mono and doubles each: the output then takes them at half their rate,
and half the sound is dropped. On an SSR621Q (line out) with 2, the output
takes 192000 bytes a second, all of 48 kHz stereo.

Not checked on a board: whether the HDMI tap is after the gain stage (the
volume heard at all), whether device 3 needs the line out's codec set up
(`u32CodecChnCnt`) or picks HDMI alone, whether CTS is measured by the transmitter
at 1080p (bank 0x1125 reg 0x30 bit 0, never written), the audio block's
clocks, whether keeping the device open with silence avoids the TV's
resync clicks, and lip sync: the sound goes out as it is decoded, about
60-100 ms behind the camera, the picture as the decoder shows it.

Measured in QEMU (`ssr621q`, which models neither the audio block nor
HDMI audio: `MI_AO_*` calls are answered by the kernel modules without
any sound): with four cameras with sound (G.711A 8 kHz and AAC 16 kHz
over NETIP, AAC 16 kHz and Opus 48 kHz over RTSP), `vigild -a 2` opened
device 3, `/sys/kernel/open_hdmi/audio` took `48000`, and 40 s of AAC went
out through `MI_AO_SendFrame` at the camera's pace (40.3 s in 40.4 s);
`-a N:WAV` gave a 48 kHz WAV of the camera's 1 kHz tone as long as the
run. The audio thread took, of the emulated Cortex-A7 (TCG, much slower
than the chip's: an upper bound, not a measurement of the board), 4.0 %
of a core for G.711 (8 to 48 kHz), 4.7-5.1 % for AAC with faad2 (16 to
48 kHz) and 5.0 % for Opus with libopus (1.3.1, fixed point; the same
rate, before the resampler learned to copy rather than filter then). The
video stayed live and vigild's RTSP server gave ffprobe each camera's
picture and sound.

## Talk

Talking to a camera ([api.md](../api.md#talk)) needs nothing of the
platform when the voice comes from a browser: the core sends it to the
camera over the network. Talking from the recorder itself (the screen's
talk chip, [ui.md](../ui.md#talk)) reads the board's audio input
(`hal_audio_in_*`): the i2m's codec has an analog microphone input and a
line input, and `libmi_ai.so` (the i2m NVR SDK's, shipped with
`sigmastar-osdrv-infinity2m`) reads them. vigild opens MI_AI device 0 (the
microphone input) at 16 kHz mono, 20 ms frames, or device 3 (line in) when
0 is refused; the numbering is read off libmi_ai's own gain checks ("Amic
Front Gain only support 0~21", "Linein Front Gain only support 0~7"),
not from a document.

Whether a board has either input on a connector is the board's. On the
XM NBD80S16S-KL (an SSR621Q NVR) the stock firmware's device tree enables
the codec with `micin-gain-level`, `linein-gain-level` and an amplifier
GPIO (`sound`, `sstar,audio`), and its `App` opens MI_AI for its own talk
("MIC Open", "MI_AI_EnableAenc"), so its codec input is used by the
vendor; which pins reach a jack on that board was not looked at (no board
here).

Measured in QEMU (`ssr621q`), which models no audio block: MI_AI device 0
opens (`sigmastar: audio input on MI_AI device 0 (microphone), 16000 Hz
mono`; libmi_ai logs that it cannot load `libBF_LINUX.so`, its optional
noise filter) and never fills a frame, so the screen's talk connects to
the camera and ends 3 s later saying "the audio input gives no sound",
the input closed again. With `vigild -A WAV` standing in for it, T on the
camera shown sent the file's 1 kHz tone to a fake NETIP camera on the
host (5.1 s of 1 kHz for T pressed twice 5 s apart), and talking from
headless Chrome on the host (the web interface forwarded to
`http://localhost:2380`, a secure context; a fake microphone playing a
1 kHz tone) and through the API reached a fake NETIP camera and a fake
ONVIF camera's back channel as 3.0 s of 1 kHz each; vigild's share of
the emulated A7 moved within its noise while talking (3.7-6.4 % with
CAM1's sound on HDMI, 3.7-4.5 % without talk). Unverified on a board:
MI_AI's frames on the real codec (the attributes, `u32ChnCnt` 1 for mono,
the gain), the input's level, and any echo when the recorder plays the
camera's sound on its line out while its microphone listens (MI_AI's AEC
is not enabled).

## Verified

Only in emulation: [qemu-bench](https://github.com/OpenIPC/qemu-bench)'s
`ssr621q` machine, whose decoder and display are emulated (OpenIPC firmware
image, four cameras over RTSP and NETIP, H.264 and H.265; see the pull
request that added the platform). The UI (live view, navigation bar,
context menu, full screen and back, settings saved and applied) was driven
there with the machine's emulated USB mouse. Nothing has run on an SSR621Q
board yet.

Output modes, also only in emulation, on that machine with its GOP model
scaling the UI layer as fbdev.ko programs it (a change to the emulator's
GOP model; the stock model ignored the scale registers
and showed the 1280x720 layer unscaled): every mode in the table set
through the API and the Display page, the video layer and the decoders
following (960x540 decoders at 1080p in 2x2), vigild started at 1080p, a
mode left unanswered back after 15 s, and the UI layer free of pixels
blended with the key in every clock and name style. The emulator scales
nearest-neighbour; what the GOP's own stretch filter does at the edge of a
keyed pixel (whether it blends the key colour into the text's edge at
1080p) and how monitors take each timing are unverified.

The hardware cursor, also only in emulation, on a GOP 0 model added for it
(the emulator's `mstar-disp`, its fourth region, banks 0x1231/0x1232: the window,
its ARGB1555 alphas, blended above GOP 1): the arrow at the UI's position at
720p and at 1080p (1.5 times larger, at 1.5 times the coordinates), hidden
with no mouse, and the pointer moved in 55 to 60 of every 60 frames while
the emulated mouse reported about 100 times a second. That GOP 0 is mixed
above GOP 1, how the real GOP 0 blends the ARGB1555 arrow, and the rate
fbdev.ko's vsync wait gives on a board (the emulator raises its vsync
interrupt several times a frame) are unverified.

Sixteen channels, also only in emulation (OpenIPC firmware image, 16 fake
cameras: ten NETIP with a CIF sub-stream on `stream=extra`, six RTSP with a
sub-stream; 720p main streams, H.264 and H.265): with the stock emulated
efuse, `mi_vdec` takes 4 channels, 2x2 pages through all 16 cameras and
4x4 decodes 4 of them; with the efuse UUID zeroed in the emulator (32
channels), 4x4 decodes all 16 sub-streams and full screen switches to the
main stream. In emulation a decoder made again right after another one on
the same port took 10-40 s to show a picture (the emulated VPU); one on a
fresh `MI_VDEC` channel shows it within about 5 s, the old picture staying
up meanwhile. An `MI_VDEC` channel reused right after another camera gave
it up showed a few of that camera's pictures first (only 4 numbers, none
free for longer).

The picture's shape, also only in emulation (OpenIPC firmware image, four
NETIP cameras with a circle-and-grid test picture: 2592x1944 4:3 with a
704x576 sub-stream drawn at 4:3, 2560x1440 with 800x448, 1920x1080 with a
704x576 sub-stream drawn at 16:9, 2560x1440 H.265 with a 704x576 H.265 one
at 16:9): the circle's width over its height measured in screendumps of
2x2 and each camera full screen at 1280x720, 1920x1080, 1280x1024 and
1440x900, and of 3x3 and 4x4 at 1280x720, was 1.00 within 1 % in fit (the
two nearest-neighbour scalers' rounding of a thick line), and the tile's
own shape in stretch. Full screen and back switched between the
sub-stream and the main stream without the picture changing shape. That
took a fix to the emulator's VPU model, which scaled the cropped picture
where mi_vdec's content size says the firmware scales the whole decoded
frame: with the stock model a 1080-line stream came out 0.8 % too tall.
Whether mi_disp on a board crops to the content as it does in emulation is
unverified.

Fill, also only in emulation (OpenIPC firmware image, four NETIP cameras
with a test picture of a circle, a grid and a coloured band along each
edge: 2592x1944 4:3 with a 704x576 sub-stream drawn at 4:3, 2560x1440 with
800x448, 2048x1536 4:3 with a sub-stream coded 800x448 but drawn at 4:3,
1920x1080 H.265 with a 704x576 H.265 one at 16:9), on the emulated machine
with a MOP model changed to read the ADDR16 field (the stock model ignored it, and a crop whose x
was not a multiple of 16 showed shifted by up to 15 source pixels, 4 to 10
screen pixels at 1280x1024): in 2x2 and full screen at 1280x720 the 4:3
cameras lost their top and bottom bands and the 16:9 ones nothing; at
1280x1024 (5:4 tiles) the 16:9 cameras lost the sides, x offsets 20, 104,
118 and 268. The circle stayed round (width over height 1.00 within 1 %)
and centred in its tile to 2 pixels, mi_disp's `/proc` file listed the
crops, and the zero channel's picture matched the screendump. Back to fit
and stretch, the whole picture came back, full screen included. What a
board's MOP does with the crop, and the zero channel's on a board, are
unverified.

Digital zoom: built for the platform and its geometry checked by
`test_core` (`sstar_port`, `sstar_out_size`: the part under a zoom,
combined with fill, even, no larger than the window), but not run in
emulation or on a board yet.

The zero channel, also only in emulation (OpenIPC firmware image, the four
NETIP cameras above at 10 pictures a second, a 2x2 live view at 720p, on
the emulated machine with the cursor plane model): headless Chrome logged
in, showed the picture (the tiles where the screendump has them, the
names, clock and bars), opened the context menu with the right button,
went through the menus, typed into a text field, and the monitor's
screendump showed the remote pointer on the cursor plane. With one viewer
at the screen's size the pictures came at 8 to 14 a second, each made in
13 to 65 ms (a whole 1280x720 picture of the four tiles about 100 KB, a
changed part a few KB), the context menu was on the page 130 to 220 ms
after the click; at half size 11 to 12 a second; vigild took about 45 %
of one emulated core with a viewer (35 % at half size) and 4 % with none,
its memory 10 MB more while one watched, and the display took as many
pictures from each decoder with a viewer as without. Emulated cores are
not a board's: the time a picture takes on a Cortex-A7, whether the
decoders' pictures are linear NV12 on a board too, and whether keeping
one of them aside costs a board's decoder anything are unverified.

Both streams connected and the switch from the GOP so far, also only in
emulation (OpenIPC firmware image, four NETIP cameras with 720p main
streams and 640x360 sub-streams, 10 pictures a second, a keyframe every
3 s, three H.264 and one H.265; mi_vdec with 4 channel numbers; each of
the four tiles of a 2x2 view full screen with Enter and back, twice): the
eight connections stayed up through every switch (none was made again),
the main stream's decoder opened 70 to 320 ms after the key (a median of
1.9 s before, waiting for the keyframe) and back on the grid all four
tiles had a new picture within 0.24 to 0.4 s (once 1.9 s; before, every
sub-stream connected again, and the last channel back often had no
decoder number for 10 s). The full-screen picture itself still came about
6 s after the key, as before: the emulated machine stops for 4 to 6 s
whenever a 720p decoder is made. vigild's resident memory went from 3.5
to 7.8 MiB.

The HDMI and VGA signals, hot-plug and decoder limits are unverified on
hardware.

Margins and picture presets, also only in emulation, on that machine with
the GOP and cursor models plus, for this, the display timing from the OP2
timing generator (bank 0x1129: the output's size no longer comes from the
GOP's window), the GOP stretch window's position, and the colour engine
and gamma applied to the video plane as open_mhal programs them (changes
to the emulator's display models): at 720p and 1080p with 0 and 5 %
margins the video, the UI and the pointer inside the inner rectangle,
black around, a slider dragged on the Display page moving everything as it
went and saved when let go, the zero channel's picture the whole screen;
each preset's values in `/proc/mi_modules/mi_disp/mi_disp0` and in the
colour engine's and gamma's registers. Whether the GOP is mixed before or
after the colour engine and gamma on the chip (the model leaves the UI
alone), how the picture looks on a TV, and anything of the HDMI sound
heard are unverified.


Backup, also only in emulation (OpenIPC firmware image, four NETIP
cameras at 720p and 10 fps, H.264 and one H.265, recorded into the pool on
an ext4 SATA disk, and a 1 GiB vfat USB stick on the machine's third EHCI
port, `usb-storage`): from the BACKUP page, the four cameras' five
minutes 16:12-16:17 searched (four spans, about 247 MB, the stick's free
room shown), backed up with Unmount when done: four files, 248.9 MB, in
19 s at the 12 MiB/s the jobs are paced to, the stick then unmounted
("safe to remove"), the recording dropping nothing meanwhile. Read on the
host from the stick's image, each file decoded without an error, 3030
frames over 303 s (the 300 s asked for, from the keyframe 1.45 s before
16:12:00, where the edit list starts the picture). In emulation the USB
stick is `sda`, probed before the SATA disk (`sdb`); and the board takes a
new MAC at each boot, so after a restart the pool counts as another
recorder's (read-only) until taken over. On a board, a stick's speed, a
USB disk's power and how the store's reads share a hard disk with its
writes are unverified.

RAID, also only in emulation ([management.md](../management.md#raid)): on
the `ssr621q` machine with a disk on its AHCI port and a `usb-storage`
disk, a mirror made, recorded onto, a member pulled, another disk rebuilt
onto, and the array assembled after a reset, with the image's md modules
and mdadm (the firmware's RAID option). The machine takes at most two
disks at once (a third aborts QEMU). Nothing has run on a board with
several disks.
