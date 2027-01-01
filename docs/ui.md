# The on-screen UI

`vigild` draws its user interface on the board's HDMI output with
[LVGL](https://lvgl.io) (v9.2), on the graphics layer above the video. It
is operated with a USB mouse (or a touch screen), a USB keyboard, or both.
This page describes how
the UI is built, how it gets its data, how the settings pages come from the
configuration schema, and how to run and test it without a board.

![Live view](../tests/ui/live.png)

Cameras are named by their channel everywhere ("CAM3": menus, lists,
toasts, notifications, a row's camera), whatever their titles; the
title is shown where it is the thing itself: on the tile (`display.name`)
and on the Channels page, where it is set. Where the number and
the camera's name are shown together it is one text, "D03-Gate", or
"A03-Gate" for an analog input, each kind counted from 1: the IP cameras of
a mixed Mode start at D01 after the inputs (`ui_chan_label`; the web's
`VG.chanName`; the core's `config_chan_ref`, in alarm messages and mails).
That is IPC Settings and its All channels, the alarm rules' camera, Manual
add's channel, Backup's list, the estimated depth, RTMP's list; the Bitrate
page numbers its rows so too (`ui_chan_num`). Where a channel is picked
(the AI searches' and statistics' cameras, PLAYBACK's squares, Backup,
the alarm rules' camera and PTZ camera, the alarm log's channel, a
recording schedule, the disk groups) it is its number alone, "3", in a
square as high as a button, the same for "1" and "16" (`ui_chan_btn`,
`ui_chan_pick` in `ui_app.h`), after a choice in words where there is one
("All", "None").

A picker for what only an IP camera has (the AI pages' cameras: the
cameras' own analytics; the alarm rules' camera events and PTZ camera)
takes that capability (`ui_set_chan_pick`, `ui_set_chan_btn`,
`ui_chan_pick_need`): a channel without it, an analog input of the Mode
([Operation](#settings-screens), Mode), is greyed and struck through and
cannot be chosen, and its reason shows under it while the pointer is on it
or it has the keyboard's focus, and on a click ("CAM2: analog input, no
camera events"). IPC Settings, PTZ and talk from a tile say the same
in a toast for an analog input. AI's Event search, Licence plates, Day
summary, Heatmap and Activity offer an analog input as any camera: its
video loss and what the recorder's own detection finds on it are its
events.

![AI, Activity: the analog inputs offered as the IP cameras are, CAM2 chosen](../tests/ui/ai_activity_analog.png)

## Screens

```
live view                  tiles over the whole screen, clock in a corner
 |  navigation bar         bottom edge; Main menu, layouts, < page >, Pin, the bell,
 |                         totals, clock
 |  the bell               a corner the clock leaves free, while it counts something:
 |                         the alarms to acknowledge and the unread notifications
 |  page arrows            < > at the left and right edges, half way down
 |  tile toolbar           pointer on a tile: Quick playback, Snapshot, Talk, sound
 |  quick playback         that camera's last 5 min in its own tile: -30 s, pause,
 |                         +30 s, a seekbar, the time, close; the other tiles live
 |  context menu           right button: Main menu, Channels, Playback (that camera,
 |                         5 min ago), Record, PTZ, [UTC Control, Color: an analog
 |                         camera's], Display, Split >
 |  PTZ panel              the camera full screen, a panel on the right: pad, zoom,
 |                         focus, iris, speed, presets, tours; the picture moves it
 |  UTC Control, Color     an analog camera: its menu and lens up the coax; its
 |                         picture in the decoder chip (the same panel's place)
 +-> Main menu             cards: PLAYBACK, AI, ALARM, OPERATION, BACKUP, DISPLAY
      |                    MANAGEMENT: CAMERA, NETWORK, STORAGE, SYSTEM, ACCOUNT
      +-> PLAYBACK         the recordings: video (1 or 2x2), the calendar and
      |                    the cameras at its right, one bar of controls,
      |                    four tracks
      +-> AI               settings screen: Event search (by camera, kind,
      |                    time, area), Day summary, Licence plates,
      |                    Heatmap, Activity, Face search, Lost things
      +-> ALARM            settings screen: Live alarms, Camera events,
      |                    Recorder events, System alarms, Actions
      +-> CAMERA           Channels: cameras found on the network (Search, Add,
      |    |               Change IP, Mass change, Auto add, Set password; Show; Preview)
      |    |               and every channel (bandwidth; Op: edit, delete / +; Diag;
      |    |               Camera; Clear, Delete, Title, Reorder)
      |    +-> Camera      settings screen: the camera's own Image, Encoding,
      |    |               OSD, Detection (read from it, written to it)
      |    +-> a camera    Manual add's window, filled in ("Edit CAM3"); More
      |                    settings...: the camera form (address, login, name, ...)
      +-> NETWORK          settings screen: Ethernet, Wi-Fi, LTE, Ports, DDNS,
      |                    UPnP, SMTP, Telegram, Webhooks, Alarm center, QoS, LLDP, P2P,
      |                    RTMP
      +-> STORAGE          settings screen: Basic, Schedule, Record Mode,
      |                    Disk Manager, RAID, Disk Groups, Disk Quota,
      |                    Disk Maintenance, Network Storage
      +-> SYSTEM           settings screen: General, HTTP API
      +-> ACCOUNT          settings screen: Users, Groups
      +-> BACKUP           Search (cameras, days, events; the spans to tick, where
      |                    they go, how) and Jobs (progress, Cancel, Unmount)
      +-> OPERATION        settings screen: Status, Bitrate (with Channel info),
      |    |               Upgrade (the firmware), Maintenance
      |    |               (scheduled reboot, watchdog), Export,
      |    |               Import, Factory reset (the configuration), Logs
      |    |               (System, Alarm and Operation log: filters, 50 rows
      |    |               a page, an entry whole, Export to a disk)
      |    +-> Channel info: every channel's state, stream, codec,
      |                   size, fps, main stream, recording, events
      +-> DISPLAY          settings screen: Output, OSD (Clock, Camera names,
                           Status icons, Video, Tiles on one page)
```

**Text cut short.** On every screen, a label cut with "..." to fit (a
table's column, a model, a channel's name) shows its whole text in a tip
under it while the pointer rests on it (`ui_app.c`: labels take no
pointer events, so a timer looks at the label under the pointer).

**Live view.** The tiles take the whole screen (2x2 on a 1280x720 output:
four 640x360 tiles); there is no header or footer bar. Each tile is a
*hole*: LVGL paints it in the colour the platform keys out (or fully
transparent where the UI layer has alpha, `hal_ui_hole`), so the decoded
video below shows through. In one corner (bottom left by default), the
camera's name from the configuration (else the name a NETIP camera gives
the channel, its ChannelTitle; else `CAM n`) as outlined text straight
on the picture (see below); in another (bottom right), icons only, a red
dot while the channel records and an amber icon for each event the camera
reports now (motion, human, face, vehicle, line crossing, intrusion, video
loss, tamper, alarm input, other; each while it goes on, or 5 s after a
momentary report), and weak signal bars while the camera's pictures keep
coming late (a slow or dropping link: more than a second behind three
times within a minute, until a whole minute without; `link_late.h`). Where they go, their size and what they stand on are
`display.*` (Display, below), and so are whether REC and the event icons
are shown at all, the 1-pixel line around each tile (2 px between two;
without it the pictures touch), and an alarm frame: a red 3-pixel frame
inside the edge of a tile while its camera reports any event, blinking
(750 ms on, 250 ms off; on and off, never faded, as a translucent edge over
a colour-keyed hole would show the key colour), off by default. The events
are the camera's own (its NETIP alarms or ONVIF events, `cameras[].events`,
[API](api.md#camera-events)) or reported from outside,
`POST /api/v1/channels/<n>/events`; an icon is on while its event goes on
and goes off at its stop (5 s after a momentary one, a line crossed). One
icon per type, Tabler's: motion (activity), human (walk), face (face-id),
vehicle (car), line crossing (arrow-bar-both), intrusion (fence), video
loss (video-off), tamper (eye-off), alarm input (bell-bolt), other
(alert-triangle). Camera events are not notifications and do not flash the tile:
the icons and the frame say them. The stream's codec, size
and frame rate are not on the tiles but on the Channel info page
(System). The middle of a tile says something only when there is no
picture, outlined like the name. It is about the stream on screen: a small
tile showing the sub-stream is live while its sub-stream plays, whatever the
main stream does; the main stream's own state is the Channel info page's
*Main stream* column (and the recording's state says why nothing is
recorded). When the connection of the stream on screen is lost, its last
picture is taken off the tile (`channel.c` tile_blank) rather than left up
as if live, and the tile says why until the next picture comes:

| `status` (core `ch_state_t`) | Tile |
|---|---|
| `connecting` | Connecting... |
| `offline`: refused, timed out, no route, connection lost | Offline |
| `auth`: RTSP 401/403, NETIP login 203/205/206 | Authentication error |
| `codec`: neither H.264 nor H.265 | Unsupported codec |
| `no_video`: connected, no video for 3 s | No video |
| `error`: anything else | No video, and the error |
| `disabled` | Disabled |
| `live`, but no decoder free | No decoder |
| `empty`: no camera in this slot | a small "+" |

An **analog input** (`protocol: capture`, CAM1..) never connects: a
camera's signal is on it or not, as its decoder chip says
(`hal_cap_status`, read about once a second, the status' `signal`). With
a signal the tile says nothing over the picture, whatever its encoder does
(the capture starting, "waiting for video", "no video for 5 s"); without
one it says **No video**. Where the platform cannot tell (no chip status),
the picture arriving says: live, nothing; otherwise No video. Disabled and
an error ("no capture input") are said as for any channel.

When an input's signal comes (a camera turned on or plugged in), its
format changes, or the channel starts with a signal already there, the
middle of its tile names the format for 3 s, white and outlined like the
name: the picture's class as the Mode's table names it, then the kind of
signal as the name's plate says it, `1080P (AHD)`, `720P (TVI)`,
`960H (CVBS)`, `5MP (AHD)` (the rate and PAL/NTSC left out: the class and
the kind are what tell one camera from another, and the label stays short
in a small tile). It goes at once rather than fading (a translucent text
over a colour-keyed hole would show the key), at once too if the signal
goes, and gives way to any state the middle has to say. The core gives
each such moment a number (`channel_status_t.signal_seq`); the live view
watches every channel's, so a camera plugged in while its tile is on
another page is not named later when that page comes up.

![An analog input without a signal](../tests/ui/live_analog_no_signal.png)
![A camera plugged in: its format a moment](../tests/ui/live_analog_format.png)
![Another format](../tests/ui/live_analog_format_change.png)

The **"+"** of an empty slot, a 36-pixel disc with "Add camera" under it
while it is hovered or its tile has the keyboard (a click, or Enter on its
tile) opens the Channels page as the context menu's Channels opens it
(with the same `cameras` permission), that channel marked and scrolled
into view: a device found goes straight to the channel (Add, or "Add
checked" on its row), and Manual add adds one there. Saving puts the
camera at that position, the slots before it staying empty. There is a tile for
every channel the platform shows (`hal_caps()->max_channels`), paged by
the layout. A tile flashes when its camera has an event.

![Every state, 16 channels](../tests/ui/split16.png)

The date and time are at the top right of the screen by default, outlined
like the names; `display.clock_position` puts them in another corner, the
middle of the top or bottom edge, or nowhere. A name or the icons that
would meet the clock move inward (down from the top, up from the bottom)
past it, in whichever tile and corner that happens; icons in the names'
corner go just past the name.

Camera events come through `cam_events.h` into `events` of the channel
status, the API and `ui_chan_t` (the same bits, `UI_EV_*` = `CH_EV_*`);
`test_ui` injects each type and checks its icon and the frame
(`live_events.png`).

**Events: notifications and the bell.** Nothing the user did not ask for
comes up over the screen. A tile shows its channel's state all the time;
what the tiles do not show becomes a **notification**, a line in a list
(`ui_notes.c`; the HTTP API's WebSocket carries every event): recording
trouble (`REC failed`, `REC waiting for disk`, ...), a channel that cannot
run (`no decoder`, `bad address`), a configuration that could not be applied, a
camera going offline or failing to connect (`down`) or coming back while
its tile is not on the screen, an alarm's message (a rule's *Message on
screen*), a licence plate a camera read ([api.md](api.md#licence-plates):
`CAM2`, `A123BC 77`, each read a line), and the on-screen session ending for
want of use. Each line has its time, the camera (`CAM3`, `Recorder` for the
recorder's own) and the text, coloured by severity: red for what is broken
(`no decoder`, an alarm), amber for trouble (`REC failed`, `offline`), white
for information (a plate, a camera back). The same trouble on several
cameras at once is one line (`2 cameras`, `REC waiting for disk`). `REC
on`, `online` for a tile in view, `config applied` and the like would only
be noise. The newest 200 are kept, in memory only (the logs keep what
lasts: Operation > Logs).

The **bell** counts what wants a look: the alarms waiting to be
acknowledged plus the unread red and amber notifications (a plate, a camera
back and an alarm's message, whose alarm is counted already, are listed
without adding to it). The number is in a red circle at the bell's bottom
right, `99+` past 99, none at 0. There are three bells, all opening
**Events > Live alarms** (the live permission): in the main menu's top bar
between LIVE and the account; in the navigation bar, before the totals and
the clock; and, as that bar is down most of the time, a small one in a
corner of the live view while the number is not 0: the top left, or the
first corner (top right, bottom left, bottom right) that the clock
(`display.clock_position`), the tiles' names and their icons leave free.
Opening the list reads the notifications, and the bell keeps only the
alarms still to acknowledge.

![The bell in the live view's corner](../tests/ui/live_bell.png)
![The bell in the navigation bar](../tests/ui/navbar_bell.png)

**Toasts** are only the answer to what the user just did: "Saved",
"CAM2: snapshot saved (...)", "CAM3 has no talk", why a save failed, "1
alarm acknowledged". One at a time (the next takes its place), small, at
the bottom right just above where the navigation bar comes up, for 2.5 s:
the middle of the screen stays the user's.

**Other scripts on the screen.** Names and plates are drawn as the
cameras and users wrote them. The UI's fonts (`src/ui/fonts`, made by
`scripts/gen-fonts.sh` from LVGL's Montserrat) have, at every size, Latin
with its accents (Latin-1 and Extended-A: the European languages),
Cyrillic (Russian, Ukrainian, Belarusian, Serbian, Bulgarian...) and
LVGL's symbols; about 240 KB more in the binary than LVGL's ASCII-only
fonts. Chinese (the 3755 common characters of GB2312 level 1, from Noto
Sans SC, SIL OFL 1.1) is their fallback at 16 px, 2 bits a pixel: 260 KB
in the binary, about 150 KB of flash after the squashfs' xz. The
characters of the menus' own Chinese (docs/i18n.md) are there at 12, 14
and 20 px too, so the menus' text is as large as its Latin; a rarer one in
a name is 16 px beside any size. Those three: 180 KB, 110 KB of flash. A
build for a small flash leaves them all out (`-DVIGIL_UI_CJK=OFF`: Chinese
is drawn as boxes, and is not among the screen's languages). A character in none of them is a box too (Vietnamese,
Japanese kana, Korean, rarer Chinese). The lines are LVGL's Montserrat's
own height, which the pages are laid out for: an accent over a capital
may reach a pixel above it. A name from a camera or a search is kept as
UTF-8 and cut on a character; bytes that are not UTF-8 (GB2312 from an
old firmware) become `?`.

![Navigation bar](../tests/ui/navbar.png)

The **navigation bar** slides up over the video when the pointer reaches
the bottom edge of the screen and hides 3 s after the pointer leaves it,
unless pinned. Besides the actions it shows the LIVE and REC totals and the
clock. **Double-clicking** a tile shows that channel full screen;
double-clicking again returns to the layout before.

**Kept across restarts.** The layout and the page the user picks (Split,
the navigation bar, the page arrows, the keys) are saved in `live.layout`
and `live.page` 3 s after the last change, so a run of page flips is one
write to the flash, and at once when vigild stops (the Exit menu's Reboot
and Shutdown, a SIGTERM): the next start shows the same windows and the
same cameras. A double click's full screen is not kept: it is a look at one
camera, and the grid it came from is what comes back (a grid still waiting
to be saved is saved meanwhile, a stop in full screen saves the grid). The
tiles always show the channels in order (page *p*
of *n* windows: channels *(p-1)n+1* to *pn*), so there is no window order to
keep. Set through the API (`PUT /api/v1/config/live`), the layout and page
are shown at once, over a change of the user's still waiting to be saved.
**The splits offered** are every one up to the board's channels and the
smallest square one that holds them all, its tiles past the last channel
empty: 3x3 for 8 channels (as well as 1+7, one large tile and small
ones, which not everyone wants), 4x4 for 16. The two 6x6 splits are
offered one at a time: **32** windows on a board of up to 32 channels
(26 or more), its last 4 cells kept empty for the grid's shape, and
**36** on a larger one; the bar calls them 32 and 36, the Split menu
"32 windows (6x6)" and "36 windows (6x6)". A layout
offered by neither (a file from another board) shows the largest one
that is; a page past the last, the last.

The clock, here and on every page's header, has digits of equal width
(`ui_tnum_font`: the widest digit's advance for each, the glyph centred in
it, no kerning), so it does not move sideways as the seconds change; the
zero channel shows the same pixels.

**Page arrows.** With more channels than windows, a round arrow comes up
while the pointer moves within 80 pixels of the left or right edge in the
middle third of the height: previous page on the left, next on the right.
It goes when the pointer leaves, or after 2 s without moving. Opaque, like
every chip over the video. PgUp/PgDn and `[`/`]` do the same.

![Page arrow](../tests/ui/page_arrow.png)

The **context menu** (right button, or the Menu key) is, in this order:
**Main menu**; **Channels** (the Channels page); **Playback** (the camera
the menu was opened on, from five minutes ago: [below](#playback));
**Record** (the recording settings); **PTZ** (the camera the menu was
opened on, [below](#ptz)); for an analog camera whose decoder chip can,
**UTC Control** and **Color** ([below](#utc-control-and-color)), not there
for other channels; **AI Events** (a bar beside the tiles on or off,
[below](#ai-events)); **Display** (the Display settings screen,
below); **Split**, a submenu of the layouts; and **Exit**: Logout, Reboot,
Shutdown, Cancel (below). Nothing else: full screen is a double click or
Enter, pages the arrows, pinning the bar its own button, and what is done
to one camera its tile's toolbar. Backing recordings up is BACKUP's.

![Context menu with Split](../tests/ui/split_menu16.png)

### AI Events

The context menu's **AI Events** puts a bar at the right edge of the live
view: what the cameras detected (people, faces, vehicles, plates, lines
crossed, intrusions, animals, loitering; not plain motion), the newest on
top, as many as the screen is high. Each has its picture (the plate, the
person where the camera sent that), its kind, a plate's text, the time (with
the day when it is not today's) and the camera. A click opens the pictures
the camera sent larger, with Play in there; an event without them plays its
recording. The menu's item again, or the bar's cross, puts it away; it is kept over
a restart (`live.ai_events`). Turning it on and opening an event need the
`playback` permission.

The same kind again from the same camera (for plates, the same plate) within
30 s of the last is one entry with how many, "Person ×3", by its newest time
and picture. The bar's title is a list of the kinds: All, or any of them
ticked, looked for and shown at once and kept (`live.ai_show`); one chosen,
its name is the title.

**Display > AI Events** (`ai_feed.*`) says what may show there at all, on the
screen and in the web interface: Show (the bar itself, on the screen), Cameras,
Events (the list offers only these) and Group repeats (Off to 15 min). It
is about the bar alone: recording, alarms and Event search have them all.

![Display > AI Events](../tests/ui/display_ai.png)

Where a login is required the bar shows only while a user who may play
recordings is logged in; the choice stays.

![AI Events beside the live view](../tests/ui/ai_feed.png)

The tiles, the clock and the navigation bar keep to the rest of the screen,
so the bar covers no picture (but where the platform places the tiles
itself). While a camera's PTZ, UTC Control or Color is open it is away.

The events are Event search's, asked for off the UI's thread: the last hour
as the bar opens, then the last day while it has room; after that only the
last minute and a half, when a camera reports something, every 2 s at most.
The camera's own picture may come seconds after its event: until then the
kind's icon stands there. A camera that sends none: the recording's picture, 12 s
after the event, when it is on the disk. With no recording disk: the ones
kept in memory ([recording.md](recording.md#without-a-disk)).

### A tile's toolbar

While the pointer moves on a camera's tile, a row of buttons comes up on the
line of its icons (REC, the events: in their corner, bottom right by
default, the line of the name), centred on that line and next to the
icons on the tile's inner side, for that camera, each where the recorder
and the camera have it:

- **Quick playback** (a clock turning back): [below](#quick-playback);
- **Snapshot** (a camera);
- **Talk** (a microphone; red while talking): [below](#talk);
- **sound** (a speaker, crossed out while muted): [below](#sound).

It goes when the pointer leaves the tile, and stays off while a menu or
PTZ is open. As icons come and go (recording starts, an event ends) it
moves along beside them. The line is laid out as a whole: with the icons
in a top corner it is at the top, below the name when they share the
corner, and the line keeps clear of the clock. Where the name is on the
same line (the edge's other corner), the toolbar has the room first: the
name is cut while the toolbar is up, or hidden when less than 40 pixels
(at 100 %) of it would be left; back when the pointer leaves. On a tile
too narrow for every button beside the icons (32 and 64 windows), the
buttons that do not fit are left out, the sound first, then Talk, then
Quick playback; Snapshot last.

![A tile's toolbar](../tests/ui/tile_toolbar.png)
![Beside a recording camera's icons](../tests/ui/tile_toolbar_icons.png)
![In a 64-way split's tile: the name hidden meanwhile](../tests/ui/tile_toolbar64.png)

The toolbar goes 2 s after the pointer stops (`TB_IDLE`), unless it
rests on the toolbar itself; moving or a click brings it back.

### Digital zoom

Where the platform can crop a tile's picture (`hal_caps()->zoom`:
SigmaStar, hi3536dv100, Rockchip, Novatek; `model->zoom`), a camera's picture can
be enlarged on the screen. It is the display's crop alone: what is
decoded, recorded and served stays the whole picture.

- **Wheel** over a tile with a picture: in or out about the point under
  the pointer, which stays under it (unless an edge of the picture would
  come inside the tile: the picture stops at its edges). Three notches
  double, from 1x to 8x; each tile on its own, in a grid too (a grid's
  tile stays on its sub-stream).
- **Drawing an area** (single view, at 1x): a left drag draws a thin
  rectangle over the video; a click inside it zooms to it, the rectangle
  grown to the screen's shape about its middle (at most 8x); a click
  outside it, or Esc, drops it. A rectangle of a few pixels is none.
- **Panning** (zoomed, any view): a left drag moves the picture with the
  pointer, as far as its edges. The middle button is not used: not every
  mouse has one, and evdev's reader passes on the left button only.
- **Back to 1x**: the chip in the tile's first free corner ("2.0x", with
  a magnifier and a cross; not where the name or the icons and toolbar
  are, and clear of the clock), Esc (the selected tile), `-`, or the wheel
  out. Every rebuild of the tiles (another layout or page, full screen and
  back, the OSD's settings), PTZ (the camera's own zoom), quick playback in
  the tile and anything over the live view (the main menu's pages,
  PLAYBACK, which takes the windows) go back to 1x too.

How it stays out of the other gestures: a press that moves less than
8 pixels (at 100 %) is still a click, so a click selects the tile and two
make a double click as before; the release of a drag, or of a click on a
rectangle, is the zoom's and is not counted as a click
(`ui_zoom_click_taken`). In a grid a drag at 1x means nothing and stays
a click. The toolbar's buttons and the chip take their own presses; the
right button is the context menu as always; with PTZ open the wheel and
the picture are PTZ's, and nothing is zoomed.

The gestures and the rectangle are `src/ui/ui_zoom.c`, for PLAYBACK too:
a tile's rectangle is in `UI_ZOOM_ONE` (65536) units of the tile's width
and height, always as wide as high in those units, so the picture keeps
its shape; the platform turns it into pixels for the picture it has
(`hal_display_set_zoom`, `aspect_zoom`: in fit, a part that reaches into
the bars leaves bars, smaller).

![The wheel over CAM1: 2x](../tests/ui/zoom_grid.png)
![An area drawn in single view](../tests/ui/zoom_select.png)
![... and clicked: zoomed to it](../tests/ui/zoom_area.png)

### Quick playback

The toolbar's **Quick playback** plays the camera's last five minutes in
its own tile while the other tiles stay live: the player
(`ui_play_src_t.start_in_tile`) borrows that camera's decoder and window
alone (`channels_lend` of its channel). In a grid it plays the sub-stream
where one was recorded, full screen the main. A bar the tile's width,
at the edge of the icons' line just inside it (above it at the bottom,
below it at the top, past a name at that edge), has 30 s back,
pause/play, 30 s on, a seekbar, the time played ("14:27:05"; or no
recording, no decoder, disk offline) and close; a tile narrower than 240
pixels (at 100 %) leaves the 30 s buttons out.

The seekbar spans the last five minutes up to now, and follows now as
time goes on, so its right end is always live; when the playhead is
further back (paused a while, 30 s back past the start) it reaches back
to it. Like a PLAYBACK track it shows the recording in green with its
gaps and the events in their colours (`ui_play_track_draw`, asked again
every 10 s), the playhead in white. A click plays from there, a drag
shows where it would (the time in the accent colour) until the release;
at the right end it is live again. From the keyboard: `Q` starts (or
ends) quick playback of the selected tile with its seekbar focused, Tab
reaches the seekbar from the tiles; there Left/Right go 10 s back and on
(with Shift a minute), Space pauses, Home goes to the range's start, End
back to live, Esc back to the tiles.

It ends at close or the same button again, when it catches up with now
("CAM1: live again"), at another layout or page, at a change of the
OSD's settings, and when anything comes over the live view (the main
menu, PTZ, PLAYBACK, which takes the player over). One tile at a time; it
needs the `playback` permission.

![Quick playback in a tile](../tests/ui/quick_playback.png)
![... clicked half way along the seekbar](../tests/ui/quick_seekbar.png)

**Snapshot** (the toolbar's, or `S` or F12 for the selected tile, or the
one full screen) keeps a still picture of the camera in the snapshot directory on
the recording disk ([api.md](api.md#snapshots)): the camera's own JPEG at
its full size when it gives one (NETIP, ONVIF, a snapshot path), else the
picture decoded for the screen, at the tile's size. It is taken off the
UI thread. Nothing is written on the screen about it: the snapshot button
says it. Its icon turns the accent colour while the picture is taken; the
button lights up in the accent colour for 0.6 s when it is kept; when
there is none it flashes red twice (0.2 s on, off, on), and the log says
why (no disk for it, the camera has none and the channel is not decoded,
no answer). From the keyboard, with the toolbar not up, the selected
tile shows its snapshot button alone in the toolbar's place for as long
as that lasts. `S` on an empty slot flashes it red the same way; only
with no tile at all ("No camera to take a snapshot of") is there a
toast. There is no page to look through them yet: the API lists and
serves them.

![A snapshot kept](../tests/ui/snapshot_saved.png)
![None: red](../tests/ui/snapshot_failed.png)
![`S`: the selected tile's button alone](../tests/ui/snapshot_key.png)

### Sound

On a board that plays sound (HiSilicon, SigmaStar, Xiongmai; Novatek, on
HDMI and the line out; Rockchip and Intel through ALSA where there is an
HDMI/DP sound device; `hal_caps()->audio_out`)
one camera is heard at a time, never two mixed (`src/core/audio_out.c`):

- every camera is muted at first, full screen too;
- a tile's toolbar speaker (crossed out while muted) turns its camera on,
  and the one heard before off; the same again turns it off; `A` does the
  same for the selected tile;
- full screen and back keep the camera heard; a view without it (another
  page, another camera full screen) turns it off;
- a tile playing back ([quick playback](#quick-playback)) is not heard live.

The tile heard shows the speaker in the accent colour among its icons
(a click on it turns it off). A camera without sound has no speaker. The
volume is Display → Output's **Volume** (`display.hdmi_volume`).

![CAM2 heard, from its toolbar](../tests/ui/audio_menu.png)
![CAM1's toolbar, muted](../tests/ui/audio_tile.png)

### Talk

Where the recorder has an audio input (a microphone or line input on the
board, `hal_caps()->audio_in`; or `vigild -A WAV`), the camera shown full
screen, when it takes talk ([api.md](api.md#talk)), is talked to with **T**
(until T again; **Esc** stops, the view stays) or its toolbar's **Talk**.
No hint is shown while nobody talks: a chip at the bottom comes up only
while talking (a click on it stops), connecting, or while someone else
talks to that camera.

While it talks the chip says "Connecting to CAM1..." and then "Talking to
CAM1 (G.711A): let go to stop" (or "click or T to stop"), with a red
microphone and the input's level; leaving the camera (a view without it,
PTZ, the main menu) stops it. In a grid a tile's toolbar **Talk** talks
to its camera until it is clicked again (`T` does it for the selected
tile), the chip up meanwhile. When someone else talks to that camera
(from a browser, the API) the chip says who, "admin (web 192.168.1.20) is
talking to this camera", and holding it says the same in a toast. A
camera without talk has no chip, and T says it has none; a talk that ends
by itself (the camera hung up, the input gives no sound) says why in a
toast. With the on-screen login on, talking asks for a user with the
`talk` permission. The camera's own sound goes on meanwhile (above), so a
half-duplex camera speaker may cut in and out as it does.

![A camera full screen: no talk hint while nobody talks](../tests/ui/talk_chip.png)
![Talking: the level](../tests/ui/talk_talking.png)
![Someone else talks to the camera](../tests/ui/talk_busy.png)

**A submenu opens under the pointer**, as on a desktop: resting on Split
for 200 ms (`duration.submenu_open` in `src/ui/theme.json`) opens it, so
sweeping across the menu opens nothing; a click (or Enter, or Right)
opens it at once, and a second click leaves it open. With it open, the
pointer on another item closes it after 300 ms (`duration.submenu_close`)
unless the pointer reaches the submenu first, so the diagonal way from
Split to a layout may cross Exit. Leaving both menus changes nothing;
a click outside, the right button or Esc close them as before. The
submenu sits to the right of the menu, level with its item, or to the
left when there is no room, and is kept on the screen. The hover comes
from LVGL's pointer, so a USB mouse and the zero channel's browser do
the same (`ui_popup_sub_item` in `src/ui/ui_app.c`, for any popup item
with a submenu).

![Split opened by the pointer resting on it](../tests/ui/split_hover.png)

**Split** offers 1, 4, 8, 9, 10, 16, 25, 32, 36 and 64 windows, those up to the
number of channels the platform can show (`hal_caps()->max_channels`:
4 on most platforms, so 1 and 4; 8 on a hi3520dv200 DVR, whose analog inputs
and IP cameras run together, so 1, 4 and 8); the current one is checked.
The geometry is `ui_layout_cells`: N x N grids for 1, 4, 9, 16 and 64;
**8** is the classic one large window (3 x 3 cells of a 4 x 4 grid) with
three small ones down the right and four along the bottom; **10** (2+8)
is two large windows (2 x 2 cells each) across the top of a 4 x 4 grid
and two rows of four small ones under them, each large one about a
quarter of the screen, so it shows its sub-stream as any quarter tile
does at 720p and 1080p (the main stream in a tile larger than a quarter,
`channel.c` view_for); **32** is an
8 x 4 grid of equal windows, which on a 16:9 screen is the usual way to
show 32. Window edges are on 16-pixel columns and even rows. Paging walks
through the channels a page at a time (1 window with four cameras: four
pages). Every platform places its tiles where the layout puts them, an
analog input's (hi3520dv200: its VPSS group, scaled to the tile) as a
decoded camera's; the encoder takes the input's whole picture, whatever
the tile.

![8 windows](../tests/ui/split8.png)

**Views.** After the ready splits Split lists the user's own, by name
(`views[]`, Display > Views), and *New view...*, which opens that page with
one added. A view is up to 36 windows of any size on a grid of 24 x 24
units over the screen, so 12 x 12 is a quarter of it: a window as wide as
high in units has the screen's 16:9, twice as wide is a panoramic camera's
32:9, three times as high a corridor camera's 9:16. A window may keep one
camera (it is then there on every page); the others take the remaining
cameras in order, top to bottom and left to right, a page at a time. What
no window covers is black. The largest window gets the main stream when it
is over a quarter of the screen, any other its sub-stream. The view shown
is kept by name (`live.view`; `live.layout` keeps the split from before): a
view renamed on the page stays on screen, one removed gives way to that
split.

![Split with views](../tests/ui/views_split.png)
![A panoramic window over ordinary and corridor ones](../tests/ui/views_live.png)

The 16- and 64-channel pictures here come from the headless test, which
fakes those capabilities.

**Main menu.** A bar at the top (vigil and the role, "Main menu", the
clock, **LIVE** back to the live view, the bell (the alarms and
notifications, [above](#screens)), and the account icon, muted: the
on-screen UI does not log in yet, so there is no log-out either), six function cards
(3 x 2, a large icon, an upper-case title and what it is for), and the
**MANAGEMENT** row of the settings. The cards: PLAYBACK, AI, ALARM,
OPERATION (Status, Bitrate and the firmware Upgrade), BACKUP (the video backup,
below), DISPLAY (the Display page) and AI ([below](#ai)). Six cards fill one page at 1280x720, so there are no page
dots. The management row: CAMERA (the Channels page), NETWORK, STORAGE,
SYSTEM and ACCOUNT, each a settings screen (below). The arrows move over
the cards and along the row, Tab goes from the cards to the row to LIVE
and the bell,
Esc and the right button go back to the live view. The background is a
dark navy vertical gradient (`menu_top`, `menu_bottom`), the cards a
little lighter (`card`, `card_hover`).

![Main menu](../tests/ui/menu.png)

**Pages.** Every other page has a header with Back, its title, its
actions (Save, Cancel, Add) and the clock. Back is the header button, the
**right mouse button** or **Esc**, which go back one level (closing the
on-screen keyboard or a question first). The **mouse wheel** scrolls the
list or page under the pointer (`ui_app_wheel`; LVGL's pointer has no
wheel), two table rows a notch; lists that can scroll show a scroll bar.
Over the live view it goes, in this order, to PTZ while its panel is open,
to PLAYBACK's timeline, and to the tile under the pointer ([digital
zoom](#digital-zoom)).

**Operation → Export, Import, Factory reset** (`ui_set_backup.c`): the
configuration, three entries of the Operation screen with nothing to
save, each needing the `system` and `users` permissions (it holds the
accounts) and saying so, with Log in, when the user lacks them:

- **Export**: where to (the mounted disks, by path, filesystem, free
  space and model; none: plug a stick in), the passwords included and
  protected by one typed twice, or left out; *Export now* writes
  `vigil-config-<host>-<date>.tar` and says where. What is in the file and
  what is not is on the page.
- **Import**: the exports found at the top of the disks, the newest
  first; the export's password; *Take its host name*. *Check* reads it
  and lists what changes under *What changes* (warnings in amber: the
  address after the reboot, root's password, passwords left out); a wrong
  password, a changed file or a newer vigil is said in words and Import
  stays off. *Import now* asks once more, applies it, and offers the
  reboot the network settings need.
- **Factory reset**: vigil's settings (with *Also the network* and its
  warning) and the whole firmware, each a red button that asks first in
  a red-framed question saying what is lost (Cancel focused, so Enter
  right away resets nothing); "Recordings on the disks are never touched"
  above both.

The work runs on a thread of the bridge's (the export's key takes a
second to derive); the page shows "Exporting...", "Checking...", then the
outcome.

![Configuration, Import checked](../tests/ui/config_import.png)

### Settings screens

NETWORK, STORAGE, SYSTEM and ACCOUNT open the classic NVR settings
layout (`ui_settings.c`): a list of sub-pages on the left, each an icon and
a label, the one shown in the accent colour; the sub-page on the right; and
in the header, "Network › Ethernet", Cancel and Save for that sub-page
(none on a sub-page with nothing to save: a status, an action list, "No
Wi-Fi adapter"). Leaving a sub-page or the screen with unsaved changes
asks first, as every page does. With a keyboard: Tab goes Back, the list
(Up and Down move in it, Enter opens one), the sub-page's widgets, Cancel,
Save; Ctrl+S saves.

![Network, Ethernet](../tests/ui/network_ethernet.png)

A sub-page is either a schema form placed in the pane (`ui_form_embed`:
DDNS, UPnP, SMTP, Alarm center, HTTP API are sections of
`vigil.yaml` and need no code of their own beyond the action they offer)
or widgets of its own built from `ui_settings.h`'s blocks (a titled panel,
label/widget rows, read-only rows, text, numbers, switches, drop-downs).
What changes the system goes through the model's management calls
(`ui_mgmt_t` in `ui_model.h`, filled by `src/app/ui_mgmt.c` from
`src/sys`); a slow one is a job the sub-page follows on a timer
(`ui_set_follow_job`), so the screen never waits.

**Network.** *Ethernet*: every interface in one tree, each with its
address, mode (DHCP, static, or VNIC) and speed (a wired port's, or "no
cable"; the others say only what is wrong: "no lease", "down"), refreshed every 2 s: the wired ports, each with its aliases and
its VLANs set in under it, then Wi-Fi's and LTE's. Under it is the form of
the row chosen, with only what applies to it. A port: DHCP; the address,
netmask and gateway under one another, two DNS servers beside them; the link speed, MTU,
MAC and VNIC (eth0). A VLAN: the same without DNS, speed and VNIC. An
alias (`ip_aliases`, [management.md](management.md#ip-aliases-and-vnic)):
its address and netmask; VNIC's are shown greyed, VNIC removes them.
Wi-Fi's and LTE's: a button to their own page. *Add VLAN* and *Add alias*
open the form empty, on the chosen row's port or interface, with *Add* and
*Cancel* under its fields (an alias chosen: *Apply*); the page's Save does the
same; *Remove* takes
the chosen VLAN or alias away, asked first; a port has none. Choosing
another row with unsaved changes asks first, as leaving the page does.

DHCP switched off leaves the lease's values in the fields. A bad value is
marked and named in a toast (an alias listed already, VNIC's, the
interface's own address); a change is made at once and nothing is asked.
An alias just added says "not in force yet" until the interface has it.

![Network, Ethernet: an alias refused](../tests/ui/network_alias_refused.png)

*Wi-Fi*: a USB adapter (its name and USB id,
its driver and the firmware profile that loads it, `wlandev`), the
interface's state once it is up, the network to join (Scan once the
interface is up and `iw` is there) and the password; with an adapter whose
interface is not up yet, Save also sets `wlandev` and loads the driver;
without one, "No Wi-Fi adapter" and nothing to fill in. *LTE*: the USB
modems plugged in, each with its driver and profile and "Use this profile"
(`wlandev`, for the next boot), and the modem's interface once it is up;
or "No modem found". *Ports*: the web server's, the HTTP API's, the ONVIF
server's, the RTSP server's and the NETIP server's ports (`web.listen`,
`api.listen`, the address part kept; `onvif_server.port`,
`rtsp_server.port`, `netip_server.port`), NETIP's encryption
(`netip_server.encryption`) below its port, and under
one that does not listen why not, or the last move that failed, looked at
every second.
Save refuses two on one
port (the one changed is marked, both named in a toast) and saves one
section at a time, those moving onto a port another one leaves last; the
store refuses a port that is taken, with the reason, and the port typed
stays there, marked. The web, API and RTSP ports need the users permission
too, as their sections do. *DDNS*, *SMTP*, *Telegram*: the form, the last
update, mail or message and its result, and "Update now" / "Send test
mail" / "Send test message" (which
use the saved settings: with unsaved changes they ask to save first).
*Webhooks*: a row a hook (`hooks[]`) with its URL and its last request
(green when it was answered 2xx, red with the status or curl's words),
and on each row Edit (the hook's form, a page over this one), Test (a
request with state `test`, as a job) and Remove (asked first; refused
while an alarm rule sends to it); Add webhook under the list. *UPnP*: the form, marked not active. *Alarm center*: the form and the last
post. *QoS*: `qos`, the DSCP vigild marks its packets with: the type (Off,
Standard (RFC 4594), Custom) and, unless off, a number 0..63 per traffic
class with its name beside it (AF41, CS2, EF, ...): Video (the zero
channel's picture), Management (the API, the web pages, DDNS, camera
searches), Cameras (vigild's connections to them), Alarms and events.
Standard shows its values greyed; Custom makes them editable. Saved, it
applies at once: new connections, the cameras' sessions and open
WebSockets are marked again; an open web page or API connection keeps its
mark until it reconnects. *LLDP*: the form (`lldp`: on, the interval,
the interfaces), then This recorder (each interface announced on, or
why not: "raw sockets need root") and Neighbours, a table of what was
heard: the interface, the neighbour's name, its port (with its
description and VLAN), its management address and what it is (bridge,
router, ...), refreshed every 2 s. *P2P*: the Camex networks this recorder joins
(`p2p`, [p2p.md](p2p.md)): a table of name, server and the state of each
one's camex client (connected with the tunnel's interface and address,
connecting, camex's error and the seconds to the next start, off, not
available), refreshed every second; under it the selected one's client
ID, mesh peers (direct or via the server) and restarts; Add, Edit and
Remove, Remove asked first. Add and Edit open a window: Name, Server,
Port, Network name (dots; left as it is, the stored one is kept), Server
key, Client ID (both optional), Enabled. Without camex on the image the
page says P2P is not available. *RTMP*: the cameras' streams pushed to RTMP
servers (`rtmp_push`, [rtmp.md](rtmp.md)): a table of name, channel (with
its name, "sub" for a sub-stream) and state (live with its rate, the
server's own words for an error and the seconds to the next try, waiting
for the camera, off), refreshed every second; under it the selected one's
server, what it sends (the video, the sound), how much in how long, the
frames dropped for a slow network and the connections made again; Add,
Edit and Remove, Remove asked first. Add and Edit open a window: Name,
Channel (every channel), Stream (Main, Sub), Server, Stream key (dots;
left as it is, the stored one is kept), Sound (the camera's, silence,
none), Enabled. A build without rtmps:// or without the AAC encoder says
so above the table. *Plugins* ([plugins.md](plugins.md); listed only while
one is installed): a list of them, each with its version, its state and a
switch, which acts at once. A click on one opens its page: its QR code and
the text under it where it has one, its state, its own settings, states
and buttons, in blocks where it asks for them, and its clients now;
*Plugins* above it leads back to the list. Who may come in through it, and its other rights, are under
the table of *Account > Groups*, a choice for each group and the system
account.

![Network, Plugins: the list](../tests/ui/network_plugins.png)

![Network, Plugins: one online, its settings](../tests/ui/network_plugin.png)

![Network, Plugins: one with a QR code and blocks](../tests/ui/network_plugin_qr.png)

![Account, Groups: a plugin's rights](../tests/ui/account_plugin_rights.png)

![Network, RTMP: a push live, one refused by its server, one off](../tests/ui/network_rtmp.png)

![Network, Webhooks: three hooks, their last requests, one off](../tests/ui/network_webhooks.png)

![Network, Webhooks: a hook's form](../tests/ui/network_webhooks_edit.png)

**Storage** (also the context menu's Record). *Basic*: when the disk is
full (Overwrite: the oldest recordings make room; Stop: recording stops
until there is room), right after it **Block size**: a drop-down, Time
or Size, and the number it takes beside it, minutes (1..120,
`record.block_min`, default 60) or MB (16..8192, `record.block_mb`,
default 1024), each kept while the other is shown: the length or size
of a recording's segments, what Playback's Files, Backup's results and
its files are (`record.block`, docs/recording.md "Segments"); its help
says so, and that a segment also ends where recording stops and where
it changes from continuous to event recording. Then the event
images' share (`record.images_pct`, % of the disk): settings only. There is
no recording directory to set: recording goes onto each disk, array or
share set to Record in *Disk Manager*, into a directory of its own there
(`record_targets[].dir`, `rec`: `/mnt/sda1/rec`, `/mnt/nas/<name>/rec`).
`record.path` is kept in the file for older files (with no
`record_targets`, it is the one pool) and `record.allow_rootfs` for the
host tests; neither is shown, and the recorder never records onto its own
flash, only onto disks (SATA, USB) and network shares. Sizes on every
Storage page are in decimal units (TB, GB, MB), as disks are sold and
quotas set.
*Schedule*: a channel (every channel the platform has, a square each,
those without a camera yet dimmed: a week can be set before the camera is
added; the squares alone) and **All** after them; two tabs, **Record**
(when the channel's streams are recorded, by Record Mode Auto) and
**Snapshot** (when pictures are taken), the same grid; the brushes Draw
and Erase. The grid is one drawn object: 7 days by 48 half hours, each
day a row per kind of event, a dot of its colour before it and the legend
under the grid: Continuous (green, the playback's recording colour),
Motion (yellow), Alarm (red), AI (purple), POS (cyan). Click or drag over a
row to draw or erase that kind's half hours, or with the keyboard move a
cursor over the rows with the arrows and paint with Space or Enter. A half
hour records (takes pictures) when its Continuous row is drawn, or the row
of an event that goes on: Motion the camera's motion; AI a person, a face,
a vehicle, an animal, a line crossed, a field entered; Alarm the camera's
alarm input or other alarm, or an alarm rule's Record action (Alarm,
below); POS a sale at a POS terminal, which nothing reports yet (the row is
there for when something does). With All chosen the grid shows the channel
shown before it, and what is drawn on it is every channel's. Under the
grid: a day list and "Copy to every day" (the day picked to the other six,
every kind's rows; the list follows the day last painted), then a kind list
(Continuous, Motion, Alarm, AI, POS, All events) with Always and Clear,
which fill or empty that kind's rows all week (All events: every kind's,
each row its own letter) and keep the other kinds' rows. Edits are kept
until Save; a week as it is by default
(Record: Continuous all week; Snapshot: nothing) writes no entry, a Record
week with nothing drawn writes its Continuous row empty (never recorded).
Under the grid, on Record: "Before an event (s)" (`record.pre_s`) and "After
it ends (s)" (`record.post_s`), the event rows' recording around an event;
on Snapshot: "Continuous: a picture every (s)" (`snapshot.interval`); the
event rows take `snapshot.event_count` pictures as the event starts. The
grid is `ui_week.c` (`ui_week_rows`), which the Alarm page's arming week
draws too. *Record Mode*: a table drawn as the grid is, a column per
channel (every channel the platform has, those without a camera dimmed
and settable, kept in their empty slots of `cameras[]`) with **All**
before them, and three parts: Main stream and Sub stream, each with the
rows Auto (by the Record week), Manual (all the time) and Stop (never),
and Snapshot, On (by the Snapshot week) and Off: a radio button per
channel in each row, one of a part's rows chosen per channel; All's
chooses that row for every channel and is shown chosen when every channel
has it. The arrows move a cursor over the cells, Space or Enter chooses.
Saved into `cameras[].record_main`, `record_sub` and `snapshots` (the
passwords kept). *Disk
Manager*: one list of everything that can hold recordings, refreshed every
2 s so a disk plugged in shows up: a row per disk (its one partition, when
it covers the disk, on the same row; a row of its own for each partition
only where a disk has more than one, or one that leaves much of the disk
out), the RAID arrays as disks (their members as disks "in md0", without
Format or Mount), the network shares, and a disk recorded onto that is not
connected now ("not connected", offline). Each row: the name and, under
it, what it is (model and filesystem; a share's protocol), capacity, used
(by recordings where it is recorded onto, else by files), its mode, group,
state (recording, ready, mounted, not mounted, unformatted, offline,
scanning, ...) and its disk's SMART verdict, then Format and Mount /
Unmount (never on a device that holds the system; under the row where the
language's words or the UI's size leave no room beside it); a row that holds
recordings has a line under it with the span of its video, oldest and
newest ("Video 2026-11-11  12:26 ... 2026-11-26  14:25", the target's
`oldest` and `newest` in `/api/v1/record/status`). The model is cut short
with dots where it does not fit its column (SATA disks' models come
without the kernel's `ATA` vendor field). Health is a link on a disk's
row (not a share's or an array's), by mouse or Tab and Enter: Disk
Maintenance opens on that disk's SMART. The mode is
a drop-down, Record, Read only or Not used, offered where it can be
recorded onto (mounted, not the system's, not a RAID member); it edits
`record_targets` at once (a disk added by its filesystem's UUID, else its
label, else its name); the first change makes `record.path` the entry
`main` on its disk's UUID; Not used on the last one empties `record.path`
too. Format (ext4 by default where the firmware has `mkfs.ext4`, else
exFAT) opens a red-framed panel in the page naming the disk (model,
size) and what is lost, the filesystem, Cancel (focused) and a red Format;
it runs as a job. A surface scan under way shows as a line above the list
and its disk's state, `scanning`. Under the list, **Estimated depth**: a
table of the channels recorded (the streams recorded, main or main + sub,
their incoming Mbit/s averaged over about 5 minutes, MB an hour, GB a
day; "no video" for one not coming), their total, and each disk group's
capacity, what it takes a day and its days at that rate (docs/recording.md
"Estimated depth"), with a line saying it takes every stream as recorded
all the time; built again only when a number shown changes, hidden with
no channel recorded.
*RAID* ([management.md](management.md#raid)): the arrays, a row each:
level, size, state (clean in green; degraded, resyncing or rebuilding with
its percentage and time left in amber; failed or not running in red) and
the members (`sda ok, sdb failed`, empty slots counted), with **Replace
disk** (not for RAID 0, nor a failed array) and **Delete** (asked first,
naming the disks it frees). Replace opens a panel: *In place of* (the
failed and missing ones, or a good member, which is taken out first) and
*New disk* (a free whole disk), then **Replace and rebuild**. Below, *New
array*: the level (those the kernel has, mirror first), a checkbox per
free whole disk, a line saying what the ticked disks give (room, how many
may fail) or what is missing, and **Create array**, which asks first,
naming the disks it erases; one job makes, formats and mounts it. With no
array yet the table says so under its header, kept off the header's line
(`ui_set_empty`, as every empty table of the settings pages). A note
says that an array is recorded onto from the Disk Manager, and that a
second copy of chosen cameras on another disk or a share is Disk Groups'
redundant group. *Disk Groups*: the groups, each a name to edit and a red
Delete (asked first with a warning: its disks go into the first other
group, its channels into the first group; no word typed), and Add group;
each target's group (a drop-down); and a table of every channel (dimmed
without a camera yet, set all the same) with a group per column: Main
stream, Sub-stream, Snapshots (Default or a record group: Default is
where snapshots went before groups, `snapshot.path` or the recording
disk's, and stays so until a group is picked), and Copy (None or a group
of redundant targets) where there is one. A channel's main stream moved
takes its sub-stream and snapshots along where they were with it; what
the file leaves unset shows as it records (the first group, the
sub-stream beside the main, snapshots Default). Save writes the targets'
groups and `record_groups` (`cameras`, `sub`, `snap`: a list, or `all` for
every channel; a copy group's `cameras` and `sub` both); when the groups
are refused, the targets' groups go back as they were.
*Disk Maintenance*: a disk (whole disks only) and two tabs. *SMART*: the
verdict (Good, Warning, Failing, or Unknown where the drive gives none, as
a USB stick) with its reason, the identity (model, serial, firmware,
capacity, rotation or SSD, SATA link, temperature, hours, the drive's own
check), Short and Extended self-tests (Abort while one runs; it is read
again every 30 s meanwhile), the attribute table with amber rows for counts
that should be zero and red ones at or below their threshold, and the
self-test log; read as a job, since a sleeping disk spins up first.
*Surface scan*: mode (Read, Verify, Write), block size, start and end LBA,
for Write *Read back and compare* (ticked), Start, or Pause/Resume and
Stop while one runs. Read or Verify of a disk recorded onto first asks
whether recording onto it pauses for the scan (naming the cameras that
stop and those that carry on onto their group's other disks) or goes on
beside it, with Cancel focused; paused, the status has a line saying so
until the scan ends. Then the sector map, one drawn
object of up to 2000 cells coloured by the worst latency class in each,
the current position outlined; the counts per class, speed, elapsed and
left, the bad LBA ranges. Write first opens a red-framed panel naming the
disk's model, serial and size and what is lost, and, for a disk recorded
onto or mounted, that recording onto it stops (which cameras stop, which
carry on) and that it is unmounted first; Cancel (focused) and a red
Erase and test. During a Write the map is the writes' times; once it
ended, the disk has no filesystem and **Format it in Disk Manager**
goes there. The scan runs in vigild:
the page can be left and shows it again when opened (on the scan's tab).
*Disk Quota*: the quotas as a list (name, channels, the main streams'
and the sub-streams' limits) with Edit and Remove (asked first) per row and
Add quota under it; Add and Edit open the editor in the list's place: the
name, the channels (every channel, a square each, dimmed without a camera;
a channel is in one quota at most, so lighting it here takes it out of the
one it was in), and for the main streams and the sub-streams the most
gigabytes their recordings take together and the most days any is kept
(0: no limit); Done keeps it on the page, Save writes it. Whether a
channel's sub-stream is recorded at all is chosen on *Record Mode*; the
sub-streams' share of a full pool (`record.sub_share`) is set in the file
or the API only. *Network Storage*: the shares (`nas[]`, up to 8), a row each: name, type
(SMB, NFSv3, NFSv4, FTP), server and share (`ftp://server[:port]/path`),
and state (mounted, with what mounted: `SMB 2.1`, `NFS 4.1`; or why not,
in red; an FTP share how many files went up, or why its uploads fail),
refreshed every 2 s.
Under the list **Add**, **Edit** and **Remove**; Edit and Remove act on
the selected row (a click or Enter selects it), Remove asks first. Add and
Edit open a window: **Type** (SMB / NFS / FTP) and **Name** at the top, and
the type's fields below, swapped when the type changes: NFS has Server,
Share, NFSv3 / NFSv4 (radio buttons) and Mount options; SMB has Server,
Share, User, Password and **Guest**, which greys User and Password and
logs in as the guest; FTP has Server, **Port** (21), **Path**, User,
Password, **Anonymous** (greys User and Password), and what is uploaded,
two blocks: **Upload video** and **Upload snapshots**. Each is the
Schedule's channel picker (every channel the recorder has, those without
a camera dimmed but chosen like the others, **All** after them, which
ticks every one, or none when every one was; here any number are
ticked) and under it the Schedule's kinds of event, a box each with the
Schedule's dot and name (a click on the name ticks it too): Continuous,
Motion, Alarm, AI, POS. A new share uploads every channel's event clips
(not Continuous) and every snapshot. With a keyboard or a remote each
picker is one stop the arrows move along (Enter ticks), each box one
more. An FTP server is not mounted: the snapshots and recordings chosen
are uploaded to it ([recording.md](recording.md#uploads-to-ftp)). A type (or NFS version) this kernel cannot mount is
said in one line in the window and OK is refused. **Test** mounts what the
window holds, not saved, at a test directory, writes and reads a file and
unmounts (FTP: logs in, makes the path, writes a small file there and
deletes it; a password left as it was is the saved one's); **OK** saves,
**Cancel** closes. A click outside the window does not close it. A mounted
share is a row of *Disk Manager*, to be set to Record there. There a click
on its capacity (a link on every disk and share recorded onto) opens its
**Size limit (GB)** under the list: the most its recordings take there, the
limit then shown under the capacity; 0 none. Lowered below what they take,
the video in the part cut off is deleted.

![Storage, Network Storage: two shares](../tests/ui/storage_nas.png)

![Storage, Network Storage: adding an SMB share as the guest](../tests/ui/storage_nas_add_smb.png)

![Storage, Network Storage: an NFS share, NFSv3 refused by this kernel](../tests/ui/storage_nas_nfs3.png)

![Storage, Network Storage: adding an FTP share, anonymous, video of channels 1 and 3 with Continuous, snapshots of every channel's events](../tests/ui/storage_nas_add_ftp.png)

![Storage, Network Storage: an FTP share edited, its uploads as saved](../tests/ui/storage_nas_edit_ftp.png)

![Storage, Basic](../tests/ui/storage_basic.png)

![Storage, Schedule: CAM1's Record week, Saturday on motion and AI](../tests/ui/storage_schedule.png)

![Storage, Schedule: the Snapshot tab, AI pictures on Monday](../tests/ui/storage_schedule_snapshot.png)

![Storage, Record Mode: every main stream Manual, channel 2's sub stream Auto before its camera, CAM1's snapshots Off](../tests/ui/storage_record_mode.png)

![Storage, Basic: segments by size, 512 MB](../tests/ui/storage_basic_block_size.png)

![Storage, Disk Manager: the estimated depth under the list](../tests/ui/storage_disks_depth.png)

![Storage, Disk Manager: a disk, an array, a disk of two partitions and a share in one list](../tests/ui/storage_disks_mixed.png)

![Storage, Disk Manager: two disks recorded onto, the oldest and newest video under each](../tests/ui/storage_disks_targets.png)

![Storage, Disk Manager: sdb's size limit, 20 GB, opened from its capacity](../tests/ui/storage_disks_limit.png)

![Storage, Disk Manager: a long model cut short in its column](../tests/ui/storage_disks_video.png)

A disk set to Record whose pool another recorder made (moved from another
box: docs/recording.md, "Owner lock") is mounted for playback only. Its
row's state is *playback only*, and a line under it says **Another
recorder's disk (*its host name*): its recordings are played back,
nothing is recorded onto it.** with **Take over**. Take over asks first,
with a red button and Cancel focused: the recordings already on it stay
and can still be played; from now on this recorder records onto it, and
when the disk is full the oldest recordings, the other recorder's
included, are overwritten. Confirmed, the store takes it over off the
UI's thread (the API's `POST /api/v1/record/takeover?target=`), and the
row is an ordinary one a moment later.

![Storage, Disk Manager: a disk from another recorder, played back, not recorded onto](../tests/ui/storage_disks_foreign.png)

![Storage, Disk Manager: Take over asked first](../tests/ui/storage_disks_takeover.png)

![Storage, Disk Manager: a USB stick recorded onto, pulled out](../tests/ui/storage_disks_offline.png)

![Storage, Disk Quota: two quotas](../tests/ui/storage_quota.png)

![Storage, Disk Quota: a quota's channels and limits](../tests/ui/storage_quota_edit.png)

![Storage, Disk Groups](../tests/ui/storage_groups.png)

![Storage, RAID: no array yet](../tests/ui/storage_raid_empty.png)

![Storage, RAID: a mirror, the free disks for a new array](../tests/ui/storage_raid.png)

![Storage, RAID: the mirror degraded, a disk put in the failed one's place](../tests/ui/storage_raid_replace.png)

![Storage, RAID: the rebuild under way](../tests/ui/storage_raid_rebuild.png)

![Storage, Disk Maintenance: SMART](../tests/ui/storage_maint.png)

![Storage, Disk Maintenance: a surface scan, recording onto the disk paused for it](../tests/ui/storage_maint_scan.png)

![Storage, Disk Maintenance: Read of a disk recorded onto asks whether recording pauses](../tests/ui/storage_maint_pause_question.png)

![Storage, Disk Maintenance: Write of a disk recorded onto, said in full](../tests/ui/storage_maint_write_recorded.png)

![Storage, Disk Maintenance: a write test, the map of the writes' times](../tests/ui/storage_maint_write_map.png)

**System.** *General*: the device name (the host name; shown in the main
menu's bar and the API's status), the language (the languages there are),
the date and time formats (the clock follows at once), the time now and
"Set the clock", the time zone (a named one, described in words — offset,
and when daylight saving time starts and ends — or Custom: an offset,
daylight saving time with how far the clocks go forward and the week,
weekday, month and time it starts and ends, previewed as its POSIX string),
and NTP (on or off, servers, how often vigild checks, Sync now and the last
sync). Save writes only the parts that changed. *HTTP API*: the API's form.
*Zero channel*: one page for this screen in a browser (below, Input) and
as a video stream: the `web` section's form (on or off, the most pictures
a second, the browsers and streams with live video) without its port,
which Network -> Ports sets (the zero channel is the web server's), then
the `zero_channel` section's (the RTSP `ch0` stream), with a line under
its heading saying how the stream goes, every second: running (its size,
rate and codec), off, or on but not running and why (the recorder cannot
encode its screen, as on Rockchip and Intel; no room beside the cameras in the
mode in force; the encoder did not start). Without a running stream
`/ch0` answers 404. Save writes both parts.

![System, General](../tests/ui/system_general.png)

**Account.** *Users*: name, group, enabled, password set; Add and Edit open
an editor in the pane (an empty password on Edit keeps it), Remove asks
first; the list follows changes made through the API. Changes apply at
once. *System account password* changes root's (the board's console and
SSH login too, so it asks for the current one first), in the shadow file
and sealed for RTSP, ONVIF and NETIP ([security.md](security.md)). *Groups*: a row per group (its permissions named on their buttons,
under it, where the table would be wider than the page) with a toggle per permission (Live,
Playback, PTZ, Cameras, Storage, Network, System, Users, Remote: the zero
channel, this screen from a browser), saved with Save;
`admin` is read-only, `user` cannot be removed. The on-screen UI does not
ask for a login yet: the accounts are enforced on the HTTP API, where the
system account (root) always logs in as an administrator.

**Display.** *Output*: the resolution in use, "Auto (W x H, Hz)" first
(`ui_model_t.out_auto`: the monitor's own mode from its EDID, or 1280x720
at 60 Hz where the board cannot read it; `display.output: auto`, the
default), then the board's modes (`ui_model_t.out_modes`, from
`hal_display_modes`). Save switches at once
and asks "Keep this resolution?" with a 15 s countdown; Keep saves
`display.output` (the mode, or `auto`; Auto that changes nothing on the
output is saved at once), while Undo, Esc, the right button or no answer put the
old mode back and save nothing, so a monitor that cannot show the new mode
gets its picture back by itself. A mode the board takes only when it
starts again (`hal_display_set_mode`'s 1: on Novatek one of another size
than the display's planes) is saved at once and the toast says it is in
force after a reboot; the list shows it, chosen, until then. The menus keep their 1280x720 layout and
are scaled to the output (stretched on a 5:4 or 16:10 monitor); a board
with one mode says so. **UI size** under it (`display.ui_scale`: 100, 90,
80 or 70 %, default 80) makes the menus, panels, buttons and text smaller
in that canvas, leaving more of the screen to the video ([UI size](#ui-size));
it is saved and in force at once, the page coming back at the new size.
**UI colours** below it, only where the board has the choice
(`ui_model_t.ui_depth`, `hal_caps()->ui_depth`: Novatek), sets
`display.ui_format`: ARGB8888 (32 bits, the default) or ARGB1555 (16 bits:
half the display's memory reads for the UI and 4 MB of video memory, with
an on/off alpha, harder text edges and dithered colours;
[novatek.md](platforms/novatek.md#the-ui-plane-at-16-bits-a-pixel)). It is
saved at once and in force after a reboot; *In force after a reboot.*
stays under it while the saved one is not the one in use.
Below them, where the board has them
(`ui_model_t.out_adj_caps`, from `hal_caps()`; hidden otherwise), three
controls that act at once, without Save, and are saved as they change:
**Picture**, a preset for HDMI and VGA (`display.picture`: Standard as the
display starts, Bright, Soft, Vivid; the values are in `src/core/picture.h`);
**Margins (overscan)**, four sliders 0..10 % (`display.margin_top`,
`_bottom`, `_left`, `_right`, a percentage of the output's height or width,
so they hold at every resolution) and *No margins*: for a TV that cuts the
picture's edges off, everything on the output (the video, the menus, the
pointer) is drawn inside what the margins leave, black around it, while
the screen keeps its 1280x720 coordinates (mouse, layout, the zero
channel's picture, which stays the whole screen). A slider is put in force
while it is dragged and saved when it is let go (from the keyboard, at each
step). **TV out (CVBS)**, on a board with a composite output
(`hal_caps()->tv_out`): *Standard* Off (the default), PAL or NTSC
(`display.tv_standard`), and a *Margin* slider 0..10 % (`display.tv_margin`):
the TV shows the HDMI/VGA picture, menus and all, scaled to 720x576 or
720x480, the margin black round it; both in force at once and saved as
they change. **Volume**, in the Output section, a slider 0..100 for HDMI and
the line out at once (`display.hdmi_volume`; 0 is silent; a
`display.hdmi_mute` set before shows as 0 and is cleared by a change).
*OSD*: everything drawn over the video, on one page that scrolls,
in sections, with one Save (one write per settings section changed:
`display`, and `ui` for the clock's format). **Clock**: position (off, a
corner, the middle of the top or bottom edge), size, background, and the
date and time formats (the same settings as System, General). **Camera
names**: position (Auto, off or a tile corner), size (a step smaller in tiles
under 400 pixels wide), background. **Status icons**: REC and Alarms
(`display.rec_icon`, `display.alarm_icons`, switches, on by default), the
corner, background. **Video**:
`display.video_aspect`, Stretch (the default, as recorders show it: the
whole picture fills its tile or the full screen, whatever its shape, not a
pixel of border), Fit (each picture at its camera's shape inside its tile,
black bars where the shapes differ, a sub-stream at its main stream's
shape; see [architecture](architecture.md)) or Fill (the picture keeps its shape and covers the
whole tile, what overflows cut off: the top and bottom of a 4:3 camera in a
16:9 tile); the web interface's Live and Playback follow it. **Tiles**: Lines between tiles (`display.tile_dividers`, on) and
Alarm frame (`display.alert_frame`, off).
Sizes are Small,
Medium, Large and Extra large (Montserrat 14, 16, 20, 24, with the other
scripts above: the only family built in; another would cost the
firmware's flash). Backgrounds are
**Outline** (the default: hard-edged text with a black outline straight on
the video), **None** (hard-edged, no outline) and **Box** (the opaque chip
of earlier versions). A save applies to the live view at once.

**Auto**, the names' default, is the bottom left corner, but a camera that
draws a name on its picture itself, whatever it is, is left to it: the tile
has none of ours. vigild asks each camera, in its own protocol, whether it
does (when it goes live, and once an hour). A camera that draws none,
cannot say, or has no picture now has its name as before. The web
interface's Live does the same.

**Operation.** A settings screen: Status, Bitrate, Upgrade,
Maintenance, Mode, then the configuration's Export, Import and Factory reset
(above), and Logs (below), opening on Status.

*Mode* (`ui_set_mode.c`): the recorder's channel mode
([architecture.md](architecture.md#mode-and-capabilities), [api.md](api.md#mode)).
What is in force is the row chosen when the page opens (the platform's
own mode until one is chosen); where that mode is none of the rows, none
is chosen and one line above the table says so. On an NVR, a radio list of its channel counts (1, 4, 8, 9, 10, 16, 25, 32, 36, 64
as the platform decodes them); on a board with analog inputs, a DVR's
table: a row per mode, a column per kind of input, the analog resolutions
from the largest (1080P, 1080N, 720P, 960H, ...) then the IP classes (IP
1080P, IP 4MP, ...), each cell the channels of that kind (empty: none),
then the analog inputs' frame rate (25 fps, or in yellow the lower rate
a row runs at where the encoder does not take every input at 25: a DVR
always offers all its inputs, never part of them), one row chosen. Only
the rows the platform can run are listed, computed from its budgets; "In force" marks the current one, "Not verified" the
ones not yet run on such a board. A row chosen says what applying it does,
above a red Apply and reboot: the reboot and, where the platform splits
its memory, Linux's and the video's share; the IP cameras that move
("CAM1 becomes CAM5", analog inputs coming first); in red, the IP cameras
that no longer fit and are taken off the channels (their recordings stay
on the disk); "Not verified" for a row not run on a board. Apply asks
once more (red, Cancel focused), then saves the mode and reboots, in the
background ("Applying...", Apply off until it is done: the U-Boot
environment's writes take seconds). On a
system vigild does not manage, Apply saves it and says to restart vigild.

On an NVR whose decoders and the recorder's analytics share one video
memory (Novatek; [detection.md](detection.md#what-fits-the-modes-trade)),
the page is the trade instead, with no section of its own for what is in
force: the drop-downs open at the size and display in force (none chosen:
the largest size and Live view, as the platform's own layout runs) and the
table at the mode in force's channels; a trade saved but not laid out
yet says in one line that it takes effect after the reboot. Decoding: *Max
Resolution*, the sizes the decoder takes (2MP, 4MP, 5MP: 2592x1944,
8MP, 12MP); *Local
display*: Live view, Menus only (cameras on the web and the app), None
(nothing here, no zero channel); with Live view, *Playback*: a number,
the cameras played at once from their main streams (1, 4, 9, ... those a
row fits), and beside it, read only, *Sub-stream playback*: how many play
at once from their sub-streams in the row chosen (the decoders' room the
live grid gives back, the sessions and rates; it follows every choice).
Every help is one line. Channels and
analytics: a row per channel count (4, 9, 10, 16, 32, 36, 64 up to the
board's, its own count last), columns Detection, Plates, Faces,
Loitering, Face search (a tick where it fits, a dash where not) and
For analytics (the video memory left), "does not fit" in red where the
decoders alone do not. Each choice above computes the table again. The
row chosen (the mode in force's channels at first) says what it gives the
decoders and the analytics, why each kind that does not fit does not
("Plates: needs 42 MB of video memory, 38 MB left"), how many cameras
detection has room for (every kind that fits counted) and how often the
engine looks at each with all on, and the warning above Apply and reboot:
the memory is laid out at start.

A camera whose main stream has more pixels than the size chosen records
it as it is and shows its sub-stream at every size; full screen says so
once ("8MP mode: CAM5's 12MP main stream is shown from its sub-stream"),
playback reads its sub-stream where it was recorded, and its Camera
settings, Encoding, names the resolutions that would show the main
stream. With Menus only the live view says that no camera is decoded for
this screen.

![Operation, Mode: an NVR's channel counts, 8 chosen](../tests/ui/operation_mode_nvr.png)
![Operation, Mode: an NVR's trade at 12MP, 16 channels in force, 9 and 16 do not fit 280 MB](../tests/ui/operation_mode_nvr_trade.png)
![Operation, Mode: at 2MP, 16 channels chosen: every kind fits, 15 cameras analysed](../tests/ui/operation_mode_nvr_2mp.png)
![Operation, Mode: menus only: the live view's memory to the analytics](../tests/ui/operation_mode_nvr_menus.png)
![Operation, Mode: a hybrid DVR's table](../tests/ui/operation_mode_dvr.png)
![Operation, Mode: 4x720P + 2xIP 1080P chosen: the cameras that move, one that has no room](../tests/ui/operation_mode_renumber.png)

The Channels page lists an analog input by the format its decoder chip
detects while a camera's signal is on it ("1080P (AHD)"; the picture's
size, "1280x720", where the chip does not say), "No signal" while the
chip reports video loss on the input, or "Analog input" before the chip
has said (the input is the row's CAM, in the board's BNC order) (`hal_cap_status`, read about once a second; the channel's status is
then no video, and its live tile says so), kept up to date while the page
is open; its address cannot be edited or deleted there: the Mode owns it.
Its State, like the live tile's, follows the signal and never says
Connecting: Live with a signal (even before its encoder's first frame), No
video without one (`ui_chan_signal_status`, the same rule for the live
view, Channels, Bitrate and Channel info).

![Channels: CAM2 an analog input with a signal](../tests/ui/channels_analog.png)

*Maintenance* (`ui_system.c`): the scheduled reboot and the hardware
watchdog ([management.md](management.md#maintenance-scheduled-reboot-and-watchdog)):
the `reboot` and `watchdog` forms, saved together. What they do now (the
next reboot, the watchdog's state) is in the API's
`GET /api/v1/system/maintenance`.

![Operation, Maintenance](../tests/ui/operation_maintenance.png)

*Status* (`ui_status.c`): how the box is doing, a tile per part, each
with its figures and a graph of the last 10 minutes (one sample each
2 s, the newest at the right). vigild samples from its start on a thread
of its own (`src/app/ui_status_bridge.c`, `ui_model_t.status`), so the
graphs are full when the page opens and a slow read (a share's statvfs,
the disk list) never holds the UI up; the page reads the samples every
2 s and draws the graphs itself (a line over a faint area; no lv_chart).
Four tiles by three fill the pane at any UI size, without scrolling. With
two network interfaces or more (up to 8: ports, Wi-Fi, modems, tunnels)
theirs have a row of their own under the first, from five on two rows; at
the largest UI sizes the page then scrolls:

| Tile | Figures | Graph | From |
|---|---|---|---|
| CPU | the SoC's temperature, or "No sensor"; load | load (area), temperature | `/proc/stat` (I/O wait counted idle); a thermal zone named for the CPU or SoC, else the first; on SigmaStar infinity2m (SSR621Q), which has none, the cpufreq driver's `/sys/devices/system/cpu/cpufreq/temp_out` (whole degrees, uncalibrated: the driver's eFuse trim is fixed); else the platform's (`hal_soc_temp`: on Hi3536DV100 and Hi3536CV100 the die's sensor through its registers, as OpenIPC's ipctool reads it; not run on a board yet) |
| Memory | RAM used, of the total; the media heap free | both, as shares | `/proc/meminfo` (MemAvailable); `hal_dec_stats` (SigmaStar: mi_sys_mma's heap line) |
| Cameras | online of added, the offline ones (CAM3); incoming bitrate against the chip's rating | incoming bitrate, to the rating | the channels; `hal_caps()->max_in_kbps` |
| Decoders | in use of the platform's most | in use | `hal_dec_stats` (SigmaStar: what mi_vdec takes, MaxChnNum) |
| Network, one for each interface that has moved anything; no VLAN or alias, which are in their port's figures | its name; in and out | in above the line, out below | `/proc/net/dev`, between two readings |
| Disks | per disk: used of size, or a recording pool's own figures; SMART's verdict and temperature | written above, read below | the disk list and the recording targets every 30 s; SMART as last read (mgmt's cache: never a read or a scan); `/proc/diskstats` |
| Network shares | mounted of set, those not mounted, the fullest one's room | mounted | mgmt's share states |
| Recording | per target: record depth (how far back its recordings go), state, write rate; at the top, the write rate and the event images' share, what it holds of what it may ("Images 734 MB of 18 GB") | write rate | the store's targets, in RAM (their oldest video from the chunk table); `ai_img_status` |
| Alarms | active and not acknowledged, which | active | the alarm list |
| System | uptime, vigild's; the P2P networks connected of those set (when any is) | - | `/proc/uptime`; the camex clients' states (`mgmt_p2p.h`) |

A figure past a limit turns amber, then red: the SoC at 80 and 95 C, the
load at 85 and 95 %, RAM used at 85 and 95 %, the media heap's free
under 10 and 3 %, a disk at 50 and 60 C or SMART's warning and failing,
a filesystem 90 and 97 % full, the cameras' bitrate at 90 % of the rating
and past it; a camera offline, a share not mounted, every decoder in use
and a target waiting: amber; an active alarm, a target offline or in
error: red. A disk or share holding a recording pool is full by design
(its chunks are made up front): its pool's figures are shown and never
coloured for room, only for health. P2P links are not counted yet (vigil
has no P2P service).

![Operation, Status](../tests/ui/operation_status.png)

*Bitrate*: a row per channel: its main and sub-stream's
resolution, its state (Connected, Connecting, Offline, the error), and
what its streams bring in together (the core's 2 s average, refreshed
every 2 s), with the Total under the table, and Channel info (each
channel's stream, codec, FPS, recording and events). An analog input's
state there follows its signal as on its tile (Connected or Live with
one, No video without, never Connecting), and Channel info's Resolution
is the format its chip detects ("1080P (AHD)").

![Channel info: CAM2 an analog input, its format](../tests/ui/channel_info_analog.png)

![Operation, Bitrate](../tests/ui/operation_bitrate.png)

*Upgrade*: the firmware (docs/management.md, "Firmware
upgrade"). At the top what runs (its build, version, platform and SoC,
the build's date). **Online**: Check online reads OpenIPC's build index
for this board, then says whether a newer build is out and offers the
nightly and latest channels and each build (date, size, "running now")
with Upgrade...; a board the index does not list yet, or a check that
failed (no network, a wrong clock for the certificate), is said in a line.
**From a USB stick or disk**: the release archives found on the mounted
disks (`openipc.<soc>-....tgz` in a disk's top folder or one below), with
Upgrade... for this board's and "for <soc>" for another's; the list
follows a stick plugged in. **After the upgrade**: Settings, Keep them
(default) or Reset to the factory defaults, spelt out in red. Upgrade...
gets the archive (a download shows its progress, with Cancel), checks it,
then asks, naming the build running and the one in the archive (read from
its rootfs before anything is written), where it comes from and what
happens to the settings; Enter on the question cancels, writing takes a
move to its button (red, "Reset and upgrade", with the reset). From then
on, **the upgrade's screen** covers everything, whatever is open and
whether the upgrade came from here or the API: the steps (got, checked,
recording stopped, writing the flash, restart), the bar and sysupgrade's
stage, **Do not power off or unplug the recorder**, and that this picture
stays while the flash is written. It takes no click or key. sysupgrade
stops vigild a second or two into it and the screen keeps that last
picture (`hal_keep_screen`) until the board restarts on the new firmware;
the page then says Upgraded, from which build. A refusal before anything
was written brings vigild back at once, and the page says why, in
sysupgrade's words, with OK. Needs the `system` permission, as Operation.

![Operation, Upgrade](../tests/ui/upgrade.png)
![Operation, Upgrade: after Check online](../tests/ui/upgrade-online.png)
![Operation, Upgrade: the question](../tests/ui/upgrade-confirm.png)
![Operation, Upgrade: the question, settings reset](../tests/ui/upgrade-confirm-reset.png)
![Operation, Upgrade: a download](../tests/ui/upgrade-download.png)
![The upgrade's screen](../tests/ui/upgrade-flashing.png)
![Operation, Upgrade: refused](../tests/ui/upgrade-failed.png)
![Operation, Upgrade: done](../tests/ui/upgrade-done.png)

![Display, Output](../tests/ui/display.png)
![Display, Output: picture, margins, sound](../tests/ui/display_output.png)
![Display, OSD](../tests/ui/display_osd.png)
![Display, OSD, scrolled to the end](../tests/ui/display_osd_end.png)

*Views* (`ui_set_views.c`; the web's `views.js`; not on a board whose
tiles are fixed): the user's own splits, put together with the mouse. A
list of them with Add and Remove, the Name, *Start from* (empty or a ready
split to change), a small screen, and beside it the shapes, normal 16:9,
panoramic 32:9 and corridor 9:16, each in a few sizes. A shape is dragged
onto the screen (or clicked: the first place with room), a window dragged
to move it and by its corner to size it; it snaps to the screen's and the
other windows' edges when less than the smallest window away, so no strip
is left nothing fits in, goes green where it may be let go and red where
there is no room, and changes places with a window of its size. The
selected window has *Window's camera* (in order, or one that stays in it)
and *Remove window*. On the keyboard: the arrows move it, + and - size it,
Delete removes it.

![Display, Views](../tests/ui/views_made.png)

### Video backup

BACKUP (`ui_backup.c`, permission `backup`) finds recordings and copies
them to a USB disk or a share, in the settings layout with three
sub-pages.

**Search.** On the left, what to look for: the cameras (All, or each
configured one), the stream (main or sub), **All recordings** or only
**events** (any, or one type: the windows around them, 5 s before and
10 s after), the days on a calendar (the days with video of the cameras
chosen filled with the accent colour, the days picked outlined in white,
today in grey; a click picks a day, a second click the last day of a
range), the hours (From, To,
HH:MM), and **Search**. On the right, what was found: a row per
segment of a recording (`record.block`, docs/recording.md "Segments":
camera, date once per day, start and end, length, size, and its kind,
Continuous or Event, with the event types in it), all ticked at first;
each one becomes a file of its own; a click on a row ticks or
unticks it, Choose all / Choose none. Under the list the total chosen,
the destination (the mounted disks and the network storage, with their
filesystem and free room; never a disk or share that recording uses),
a line about it (free room against what is chosen; **Does not fit**
in red, and Back up stays off; vfat splits files over 4 GB), the files'
layout (fragmented MP4; classic MP4 once the store makes it), gaps kept
on the clock, removed, or a file per span, the largest file (auto: under
4 GB on vfat; 512 MB, 1 GB, 2 GB), and **Unmount when done** for a disk.
The search stays while vigild runs: Jobs and back, or the page closed
and opened again, find it as it was.

**Timelapse** (`ui_lapse.c`): a camera's days as one short MP4
(docs/recording.md "Time-lapse"). On the left the camera, its stream (the
main one at first), the days and the times it starts and ends, as in
Search. On the right **All day**, or the hours of each day; **Length** and
**Speed**, each following the other; what it would be (recorded, the
video's length and size, whether that is the slowest there is); the
destination and **Back up**, a job as Search's. Playback's clock button
opens it with the camera and the day it shows, or the scissors' range.

**Jobs.** The backups vigild runs ([management.md](management.md#video-backup)),
newest first: the destination and the state, a bar for the whole, the
bytes, the file being written of how many, the speed and the time left
(and "waiting: recording is busy" while the recording writer holds it
back); the newest one's files around the one being written, each with
its size. **Cancel** stops one queued or under way (the file being
written is removed, the ones done stay); once done, **Unmount sdb1**
unmounts the stick ("safe to remove"), and **Remove** takes the job off
the list. The jobs run in vigild, not in the page: leaving it leaves them
running, and BACKUP opens on Jobs while one is under way.

The files are named `CAM<n>_<name>_<YYYYmmdd-HHMMSS>-<HHMMSS>.mp4`
(local time; the end with its date when it is another day; `_sub` for the
sub-stream, `_2` when the name is taken) in `vigil-backup` on the
destination, and each plays on its own (VLC, a browser).
### Logs

Operation's last entry, **Logs**, is one pane with three pages behind
the buttons on its top: **System log**, **Alarm log** (first) and
**Operation log** (what each holds and where it is kept:
[management.md](management.md#logs)).

![The alarm log](../tests/ui/logs_alarms.png)

- **Filters** at the top: Time (Today, Last 24 hours, Last 7 days, All,
  or From ... to ..., which shows two date fields, `YYYY-MM-DD` with a
  time if wanted), Type (the alarm types) or Action (the operations),
  Channel (alarms), From (operations: screen, web, api, onvif, netip,
  rtsp, system) or Level (system: errors, warnings and worse, ...), and
  Search: text anywhere in the entry, any case, applied half a second
  after the last key or at once with Enter; a mouse user gets the
  on-screen keyboard. The system log's second drop-down picks syslog or
  the kernel's (dmesg).
- **The table**, newest first, 50 rows a page: **Newer** and **Older**
  move by a page, the line between them says which entries are shown
  ("51 - 100", "(the oldest)" on the last page). The 50 rows are made
  once and refilled, so a long log costs no more of LVGL's memory than a
  short one; past the newest 1000 alarms or 500 operations the pages come
  from the files on the disk. The first page follows what comes in
  (checked every 2 s); the system log does with **Follow** on.
- **An entry**: the arrows move over the rows, Enter (or a click) shows
  it whole, wrapped.
- **Export** writes what the filters show, every page, into a new file
  on a mounted disk or USB stick (`/mnt/...`, `/media/...`), as CSV or
  text: `vigil-alarms-20261126-143205.csv`. It runs on a thread of its
  own; a toast says how many entries went where. The operation log notes
  the export. For the system log this is the way to keep it: the
  firmware's ring is in RAM.

The page needs the `system` permission, the Operation card's. The
source behind it is `ui_logs_src_t` (`src/ui/ui_logs.h`), filled by
`src/app/ui_logs_bridge.c`; it is not in `ui_model.h`, so the page stays
one file and one line in the Operation page. Another settings screen can
list the logs as one of its entries (`ui_logs_pane_open` /
`ui_logs_pane_close`: the three logs with buttons to switch on top) or
one log per entry (`ui_logs_page_open` / `ui_logs_close`).

## Playback

**PLAYBACK** (the main menu's card, or the context menu's **Playback**
for the camera under the pointer, from five minutes ago) plays the
recordings ([recording.md](recording.md)) on the screen. It needs the
`playback` permission. The video takes the most room the page can give
it: the width the calendar's panel leaves, and the height the header,
one bar of controls and four short tracks leave (1033x567 at 1280x720
and the default 80 %, 974x528 at 100 %; the first page, with a wider
panel and taller rows, had 960x548).

![Playback, one camera](../tests/ui/playback.png)

![Playback, two cameras](../tests/ui/playback_quad.png)

- **Calendar**, always there in a panel at the right of the video, as
  narrow as its days stay legible (36 px a day at 100 %): a month, the
  days with video of the chosen cameras filled with the accent, the day
  shown outlined, today grey; a click on a day plays it from its first
  video; the arrows change the month (`ui_calendar.c`, which BACKUP's
  search uses too).
- **Channel:**, at the bottom of the panel: a square per channel with its
  number, eight to a row up to the recorder's channels (scrolling when
  there are more rows than fit), those without a camera greyed; a click
  adds or removes it, as many at once as Operation > Mode's Playback
  plays (from sub-streams; past that a toast says the count).
  Between them and the calendar, the pictures of the event the pointer is
  on (**An event's pictures**, below).
- **Video**: one camera, or the live view's grids (2x2 up to 4, 3x3 up
  to 9, 2+8 for 10, 4x4 up to 16, ... up to the recorder's channels,
  `ui_layout_cells`), nothing written
  over the picture but what a tile does instead of showing it: **No
  recording** with nothing recorded at the clock, **End of the
  recordings** at the end of what is recorded, **No decoder free** (asked
  for again), **Disk offline** (recorded on a disk that is offline now),
  **Loading...**. Which tile is which camera: the tracks' numbers, in the
  tiles' order (left to right, top to bottom). A click on a tile, or on
  a track's number, chooses it (an accent frame and a mark by its track):
  Snapshot, Stream, the sound and Save take the chosen tile. The live view
  is hidden while the page is open and has given its decoders over;
  closing the page brings it back at once, from the GOP
  each stream keeps. Recording never stops.
- **Digital zoom**, as the live view's ([Digital zoom](#digital-zoom): `ui_zoom.c`, where
  the platform crops, `hal_caps()->zoom`): the wheel over a tile showing a
  picture zooms it about the pointer; with one camera, a drag draws an
  area and a click inside it zooms to it; zoomed, a drag pans; the chip
  at the top right ("2.0x") or **Esc** goes back to 1x (Esc drops an area
  first, and only then closes the page). Every tile is back at 1x when
  the cameras, their streams or the layout change and when the page
  closes, so no zoom is left on a channel the live view takes back
  (`ui_play_src_t.zoom`, the bridge's `hal_display_set_zoom` on the
  slot's channel).
- **The controls**, one bar, in groups:
  - **Play/Pause**, **Stop** (paused at the scissors' start, else at the
    day's first video), **Backwards** (lit while playing backwards; again:
    forwards at the same speed), **Previous** and **Next fragment** (the
    start of the previous or next recorded span or event, of the kinds
    shown, of the cameras played, that day; Previous within 2 s of a start
    goes to the one before), **Slower**, **Faster** and the speed.
  - **Sound**: the speaker mutes and unmutes the chosen tile's recorded
    sound on HDMI (choosing another tile moves the sound to it); the slider
    is its volume, 0..100 % of the output's (`display.hdmi_volume`), kept
    while vigild runs; a volume set while muted unmutes. Muted at each
    opening of the page. A recording without sound says so.
  - **Scissors**: shows a start and an end; a click on either takes the
    clock, **I** and **O** too, and a keyboard (Tab to the field) types
    one (`14:27:00`, `142700`); **Save** (the floppy) sends start..end of
    the chosen tile's camera and stream to the first USB disk or share
    offered (never one recording uses): a job BACKUP's Jobs follows (the
    `backup` permission). The range is shaded on the tracks.
  - **Timelapse** (the clock): BACKUP's Timelapse with the chosen tile's
    camera and the day, or the scissors' start..end.
  - **Files**: the chosen tile's camera's segments of the day in the
    stream it plays (`record.block`, docs/recording.md "Segments"), as a
    recorder lists its files: start and end, size, kind (Continuous or
    Event, with the kinds of the events in it); the one playing is
    marked; a click plays one from its start. The first 288 of a day.
  - **Stream**: the chosen tile's camera plays **Auto**, **Main** or
    **Sub** (the button says what Auto plays now: "Auto (sub)"). Up to
    the Mode's Playback count (main streams at once) Auto is the main
    stream; with more cameras it is the sub-stream where it has video at
    the clock (`record_sub`) and the main stream where only that has, per
    time, not per day (docs/recording.md "Auto"): a seek, a start and
    playing on from one into the other alike, the track drawing both
    streams' spans. Main chosen counts against that count too (past it:
    said). The speed never changes the stream.
  - **Events**: a list with a box per kind in its colour, and **All**
    (the default): what the tracks draw, and what Previous and Next stop
    at.
  - **Snapshot** (of the picture shown, kept in the snapshot directory
    and named after the recorded moment), and the tracks' **zoom**: 24h,
    6h, 1h, 10m.
  - At the end, the **day and the clock** played.
- **Speeds**: 1/4x, 1/2x, 1x, 2x, 4x decode every picture at that pace.
  8x, 16x, 32x and 64x decode every picture too, as fast as the clock
  wants them, a timelapse: the player measures how far the pictures fall
  behind the clock; past a second (or with pictures the decoder refused)
  that speed and the faster ones go on with keyframes, and the speed says
  so in warning colour ("64x keyframes") until the cameras or their
  streams change ([recording.md](recording.md#phase-2-the-screens-playback-as-built)).
  128x and backwards (-1x to -128x) are keyframes only, said. A picture
  forward (**.**) decodes the next one; a picture back (**,**) decodes
  from the keyframe before the previous picture up to it (the pictures
  between flash by: the decoders show whatever they decode).
- **Tracks**: four rows, about half as high as the rows before: up to
  four cameras a bar each, the camera's number at the left; with more,
  the first row is **All** (every camera's recording merged, their
  events one mark a pixel column a kind) and the other three the chosen
  tile's camera and the two after it. The playhead across the four. On the
  bar, each over the one before (the owner's order):

  | Colour | Kind | The store's events |
  |---|---|---|
  | green (`rec`) | recording | the stream played's recorded spans; the other stream's dim under them |
  | red (`track_alarm`) | alarm | alarm input, video loss, tamper, other, and the recorder's own (disk) on every track |
  | yellow (`track_motion`) | motion | motion, line crossed, intrusion |
  | blue (`track_vehicle`) | vehicle | vehicle, a licence plate read |
  | purple (`track_human`) | human | person, face |
  | cyan (`track_animal`) | animal | animal ([recording.md](recording.md)) |

  So a vehicle during continuous recording is a blue mark over the green
  for its time; a kind unchecked in **Events** shows what is under it. A
  moment (a plate) is at least 2 px wide. 24 h shows the whole day, the
  others a window that follows the playhead. A click seeks; a drag shows
  where it would go and seeks on release. The wheel over them zooms.
  While today is shown, its spans are read again every 10 s; the tracks
  stay as they were until the new ones come. Playing past midnight moves
  the page to the next day.
- **An event's pictures**: with the pointer on an event the camera sent
  pictures with (a NETIP camera's AI push: a plate, a person, a face;
  [recording.md](recording.md#event-images)), a card in the panel under
  the cameras shows them, the frame and the target side by side, with the
  time and the kind ("14:28:10   Plate A123BC 77"); off the event it
  goes. Of two events as near the shorter: a plate read while a person
  walks by has its mark inside the person's. A click still seeks. The
  pictures are decoded off the UI thread (the AI page's worker, a cache of
  PLAYBACK's own: `ui_play_src_t.picture`).
- **Gaps** are jumped: when no camera has video for 2 s, the clock goes
  on to the next video of any of them, and "No recording: on to 14:37:12"
  shows for a moment. The cameras play on one clock: one whose video has
  not been read yet holds the others.

![The events: Motion unchecked](../tests/ui/playback_filter.png)
![The scissors, a start and an end](../tests/ui/playback_scissors.png)
![Zoomed to one hour](../tests/ui/playback_zoom.png)
![The pointer on CAM2's plate: the car and the plate the camera sent](../tests/ui/playback_card.png)

Keys (the help, F1, lists them):

| Key | |
|---|---|
| **Space** | play, pause |
| **Left** / **Right** | back, on 10 s (**Shift**: a minute) |
| **+** / **-** | faster, slower |
| **R** | backwards, and forwards again |
| **X** | stop |
| **[** / **]** | the previous, next fragment |
| **,** / **.** | a picture back, on |
| **Home** / **End** | the day's start, its last video |
| **PgUp** / **PgDn** | the day before, after |
| **I** / **O** | the scissors' start, end from the clock |
| **A** | the sound on, off |
| **S** | snapshot |
| **Z** | the next zoom; **Up**/**Down** zoom when the tracks have the focus |
| **Esc** | close a list; a tile's zoom; back |

The arrows keep moving among the camera squares and in the calendar when
one of them has the focus; a scissors' field takes what is typed.

What the page shows comes from `ui_play_src_t` (`src/ui/ui_play.h`),
filled by `src/app/ui_play_bridge.c`, never from the disk on the UI
thread: the calendar's days from the chunk table in RAM, a day's spans and
events from a thread of the bridge (asked for, picked up when ready), the
video from the player's reader thread (`src/core/playback.c`). The bridge
hides the live tiles (`channels_set_tiles`), borrows HAL channels 0..3
(`channels_lend`) for the player's four tracks, places their tiles and
gives everything back when the page closes (`channels_reclaim`; the live
view places its tiles again, `ui_live_tiles_again`). Back up goes through
the model's video backup (`ui_vbackup_range`, `ui_backup.c`); the sound
through the source's `audio` (the bridge hands the player's frames to
`audio_out_feed` / `audio_out_push`). Each frame step logs, per camera,
the pictures sent, the last one's time and its place after its keyframe,
and the one shown before (`playback: step back: CAM2 main: 15 pictures
sent, ...`), to hold against what the screen shows on a board.

## AI

The main menu's **AI** (the playback permission) is where what the
cameras and the recorder detected is found again and looked back on:
Event search, Day summary, Licence plates, Heatmap, Activity and Face
search (`ui_ai.c`, the
model's `ui_ai_t`, filled by `ui_ai_bridge.c` from `ai_events.h` and
`activity.h`; the API's side is [api.md](api.md#detection)). What a
camera detects, and where, is set in its own settings (Channels > the
camera > **Detection**, [below](#channels)); the recorder's own detection
in Events > Recorder events.

Their questions (a search, a count, the heatmap, a day's summary, faces)
read the recording disk's event log and grids, seconds on a busy
recorder with a slow disk, so they are answered off the UI thread, on the
model's jobs worker (`job_start`, `ui_ai_bridge.c`): the page shows a
turning mark, **Loading...** (with how far, a day at a time, for
Activity) and **Cancel**, and the screen keeps going. Cancel, leaving the
page or asking again drops the question being answered (a count stops at
its next day). The web pages do the same with their API calls; the web's
Activity asks a day at a time for its days, so it shows how far too.

**Event search.** Cameras and kinds as chips (All, or any of them; Other
is video loss, tamper, alarm input and the rest), a time (the last hour,
today, yesterday, the last 24 hours, 7 or 30 days, or the Heatmap's chosen
days), an **Area** with one camera chosen, Search: the events,
newest first, five a page, each with its picture, when, the camera, the
kind, how long, and whether it was recorded. The picture is what the
camera sent with the detection (`cameras[].ai_push`: the person, the face,
the plate; else the frame), else the one taken when it began (its
Snapshot week's event rows), else the recording's of that moment, made as
the row is shown ([recording.md](recording.md#day-summary-pictures)): a
camera that only reports motion sends none, and nothing is saved for it;
else (not recorded) the kind's icon. A click (or Play) opens
PLAYBACK ([above](#playback)) on its camera from `record.pre_s` (5 s)
before it; **Back up** copies it, from
those seconds before to `record.post_s` (10 s) after, to the first USB disk
or share, as the live view's quick backup does. The events are the
store's event log, with the alarm log for what the store has not (no disk
then): `ai_events.h`.

![AI, Event search](../tests/ui/ai_search.png)

**Area.** With one camera chosen, **Draw on the picture** opens its
picture; a drag draws a box, OK keeps it ("Area set", **Clear** forgets
it): only the events with a detection's box overlapping it are listed
(the boxes' log, [recording.md](recording.md#detection-boxes-and-activity-grids)).
An event with no box (a plain motion alarm, one of the alarm log) is left
out. Another camera chosen forgets the area: it was drawn on that
camera's picture.

![Event search: the area drawn on CAM1's picture](../tests/ui/ai_area_draw.png)
![Event search: the person in that area alone](../tests/ui/ai_search_area.png)

A click on a picture the camera sent opens it larger: the whole frame
with the target's box drawn on it, the target beside it, and what the
camera said (the plate, its colour and confidence, the time, the camera,
its id of the object, its word for the detection, the frame's size);
**Play** from before it, **Close** (or a click outside, Back). The
pictures are decoded off the UI thread (`ui_ai_bridge.c`'s worker, as the
thumbnails), the details read from the images share's day index
(`ui_ai_t.image`).

![AI, Event search: a person's pictures, larger](../tests/ui/ai_view_person.png)

A licence plate read is an event of its own kind (Plate, under the
Vehicles chip), its plate beside it.

**Day summary.** A camera (one) and a day (today, yesterday, or one
chosen on a calendar): a wall of tiles, oldest first, one for each
person, vehicle, face, plate, animal or loitering the camera or the
recorder found, its time, its kind's icon, how many events it folds
(`x3`) or its plate. **Repeats within** (1 minute, the default; 5 or 15
minutes; every event) folds one thing seen again and again in one spot
into its first tile ([recording.md](recording.md#day-summary-pictures)):
someone at a door for ten minutes is one tile. Each tile's picture is the
camera's (the person, the plate; else its frame cut around the box), else
the snapshot taken when it began (cut around the box), else the
recording's, cut around the box, made the first time it is shown and
kept on the recording disk; else the kind's icon. A page is as many tiles
as the screen holds (28 at 1280 x 720, 100 %), the pictures made for that
page only; ‹ › page through a busy day. A click plays from
`record.pre_s` before it.

![AI, Day summary: camera 1's day, repeats within a minute folded](../tests/ui/ai_summary.png)

**Face search.** Where the recorder has a face-recognition model
([detection.md](detection.md#face-search)): the faces of the last 7 days
(the face events with their pictures) to pick one from, then the faces
like it in the last 30 days, newest first, each with how alike (100 %
the same picture) and its camera and time; a click plays from before it,
**Another face** goes back. Without a model, why (no recorder has one
yet).

![AI, Face search: the faces like the one picked](../tests/ui/ai_faces.png)

**Lost things.** When did a thing go ([recording.md](recording.md#lost-things)):
a camera (its square, on rows of their own: up to 36), and the
recording's picture of a
moment to find the thing in, as large as the page has room for, decoded
on the side (no player: one still, the newest asked for). Under it the day: green where it was recorded, the
day's events over it in their kind's colour, the hours labelled; a click
or a drag there (Left and Right with the focus on it: a minute) goes to
that moment; under it the day (**<** and **>**) and the time, **-10m** ..
**+10m** a step from it. A box dragged round
the thing on the picture, then in the column beside it what to search,
**After**, **Before** or **Around** the moment and how long, **1 hour** to
**30 days** (6 hours first; the stretch underlined on the day), and
**Search** (off until a box is drawn; **Stop** while it
runs). The search runs in vigild (one at a time; it goes on when the page
is left, and the page shows it again): how far it is, then its changes,
surest
first, each **Gone**, **Back** or **Day/night** with its time (said when
it fell in a gap of the recording, or at night), the recording's picture
before and after round the box, **Play** (PLAYBACK from 3 s before) and
**Show** (the moment on this page). The changes are marked on the day in
orange.

![AI, Lost things: the moment found, the box drawn](../tests/ui/ai_lost.png)
![AI, Lost things: the change found, before and after](../tests/ui/ai_lost_found.png)

**Licence plates.** The plates the cameras read
([api.md](api.md#licence-plates)): a **Plate** field (part of a plate;
empty for all; `?` any one character, `*` any number), the cameras as chips, a time as
above, Search (or Enter in the field). Case, spaces and the alphabet do
not count: the twelve Cyrillic letters of Russian plates match their
Latin look-alikes, so `a123` typed on the on-screen keyboard's Latin
letters finds `А123ВС 77`. The plates, newest first, a page of them, each
with its pictures: the car and the plate side by side as the camera sent
them (a NETIP camera's AI push; from OpenIPC majestic three: the frame,
the car close up, the plate cut out of the picture it was read in), else the picture taken as it was read
(the Snapshot week's AI row), else the recording's of that moment, else
the plate icon; the plate large, when, the
camera, its country and confidence when the camera gave them, and whether
it was recorded; Play and Back up as the event search's (from
`record.pre_s` before it). A click on the car or the plate opens them
larger, as above.

![AI, Licence plates: today's](../tests/ui/ai_plates.png)
![AI, Licence plates: a123 finds the Cyrillic and the Latin plate](../tests/ui/ai_plates_match.png)
![AI, Licence plates: the car and its plate, larger, the plate's box drawn](../tests/ui/ai_view_plate.png)

**Heatmap.** Where in a camera's picture things happened, as a thermal
camera shows heat: a camera, a **Period** (today, yesterday, the last 7
days, or Custom: the first and the last day on a calendar) and a **Kind**
(Motion, People, Vehicles, All), its activity grid
([recording.md](recording.md#activity-grids): 32 x 18 cells, each the
seconds something of that kind was there) over its picture in grey: the
whole picture coloured from deep blue (nothing, or the least) through
cyan, green and yellow to orange (the most), the grid blurred and
upsampled smoothly so it reads as gradients, not blocks, by the square
root of each part's share of the busiest so light activity still shows
as a cooler colour. Made once when the camera, the period, the kind or
the picture changes (`heat_render`), not on each frame; the web draws it
the same way. The picture takes all the room the page has; under it is
the same ramp as a scale, 0 to the busiest part's seconds. A click on a part with something in it opens
Event search for that camera, the period, the kind's events (people:
persons and faces; vehicles: vehicles and plates) and the 3 x 3 cells
around it as the area, searched at once. The heatmap is kept with the
recordings: without a recording disk nothing is gathered, and the page
shows the picture in grey and says it needs one.

![AI, Heatmap: CAM1's day, a doorway and the path from it](../tests/ui/ai_heatmap.png)
![AI, Heatmap without a recording disk](../tests/ui/ai_heatmap_nodisk.png)

**Activity.** Today or the last 24 hours by hour, the last 7 or 30 days
by day, every camera or one: totals (events, people, vehicles, motion),
stacked bars per hour or day (motion, people with the faces, vehicles
with the plates read, lines and fields, other: the rest, animals and
loitering among them, so a bar is all its events), a row per camera, and
the **line crossings by the hour of the
day** they happened in, over the whole range (24 bars; where there were
none, it says so).
A day that has ended is counted once and kept (`ai_stats_collect_p`:
40 days, about 10 KiB each, by hour, camera and kind): Last 30 days asks
the disk only for today after the first time.

![AI, Activity](../tests/ui/ai_activity.png)

`test_ui` runs the pages with the real bridge and detection core over a
fake camera (`det_set_ops_for_tests`): Detection, from the camera's
settings, the picture decoded (the camera's 4:4:0 JPEG refused, the
decoder's used), cells dragged, a line and a field drawn and saved, what
the camera got checked, a camera that keeps its own, one without
detection; the search, its area drawn and the events in it, the plates
(matched with the real `plate_match`), the heatmap painted and a hot spot
clicked through to the search, and the counts are faked.

## Events

The main menu's **EVENTS** (the live permission) opens a settings screen
(`ui_alarm.c`) for the alarm rules ([api.md](api.md#alarms)): Live
alarms, Camera events, Recorder events, System alarms and Actions.

**Live alarms.** What is going off now and what waits to be acknowledged:
since when, the camera (or Recorder for its own), the alarm and the
camera's name for it, its state (active now; active, not armed; active, acknowledged;
ended, waiting) and what its rule did, with **OK** per alarm and
**Acknowledge all**, which also stops the buzzer; below, the latest of the
history (began, with what it did; ended; acknowledged by whom). It follows
the engine as alarms come and go.

![Events, Live alarms](../tests/ui/alarm_live.png)

Between them, **Notifications**: the list the bells count, newest first
(the time, with the date for another day; the camera; the text in its
severity's colour), a blue dot on the lines not read when the page
opened, how many there are and how many new, **Mark all read** and
**Clear**. Opening the page reads them (what was new keeps its dot while
the page is open); what comes while it is open is listed and counted
until **Mark all read** or the next opening.

![Events, Live alarms: the notifications](../tests/ui/alarm_notifications.png)

**Camera events, Recorder events, System alarms** are one page each, the
same way:
- **The camera** at the top (not on System alarms): a button with the
  channel's number and name that opens a list of every channel the
  platform has, the IP cameras first and the analog inputs after them
  (each under its heading where there are both); a channel without a
  camera yet is dimmed and can be picked (its rules can be set before it is
  added). Beside it **Copy to...** (below).
- **A row per event**, the camera's: its **switch**, its name, and, while
  it is on, two fields: **Schedule** ("Always", "Never", "22:00-06:00" for
  one stretch every day, "Custom") and **Actions** (what it does, "Full
  screen, Message, Mail"); a click on either opens its editor in place of
  the rows. Off, the row says what that means. An event the camera cannot
  have is greyed with the reason (an analog input reports only its video
  loss; its events set to Off; "Not supported by this camera" for a kind
  the camera itself says it lacks; Dahua and Hikvision cameras send no
  animals; Face or Plate read on a recorder without the model); one that
  is on can still be switched off.
- **What the camera says it reports** (Camera events, over the rows): the
  camera is asked over the protocol its events come from (NETIP's
  SystemFunction, ONVIF's event properties, Dahua's configuration tables,
  Hikvision's ISAPI event capabilities) when it is first picked, and the
  answer kept until the camera changes; **Ask again** asks once more. A
  kind the answer does not mention is offered as the protocol can send it;
  a camera that could not be asked says why, and its rows are the
  protocol's guess.
- **The switch:** on Camera events and System alarms it arms the event's
  actions (off: it is still shown on its tile and listed in Live alarms);
  on Recorder events it turns the recorder's own detection of that kind on
  for the camera (off: not looked for). Each page's note says so.
- **Under the rows:** Camera events, nothing but a note for an analog
  input or an empty channel (where a camera's events come from is its own
  setting: Channels, a camera's edit icon, Events from; whether they take
  pictures is its Snapshot week's, Storage > Schedule); Recorder events, how often the camera is looked at (**Looks**: Low 1/s,
  Normal 4/s, High 8/s, `cameras[].rec_detect`; "Off: no kind switched on"
  while none is), its **Sensitivity** (`rec_sensitivity`) and what it gets
  now by the settings saved, then the engine's bar (its use now, a mark
  where the settings put it at their most, how many more cameras fit at
  Normal).

The rows of a camera are its rules (`alarm_rules`, `camera` its number):
a camera without one of its own for an event follows every camera's
(`camera` 0), shown as its own. Changing anything on a row (its switch,
in its Schedule or Actions) gives the camera a rule of its own, made from
every camera's; one left the same as every camera's goes again (it
follows every camera's). On Recorder events, switching a kind on for a
camera that does not look sets it to Normal, its last kind off sets it
to Off, another rate stays the one chosen; vigild keeps the two in step
the same way on every write ([detection.md](detection.md#what-it-looks-for)).

Camera events' rows: Motion, Human, Face, Vehicle, Line crossing,
Intrusion, Video loss, Tamper, Alarm input, Other alarm, Animal, **Plate**
(any plate the camera read, `plate_read`) and **Listed plate** (a plate of
Actions' list, read by the camera or the recorder). Recorder events' rows: Person, Vehicle, Animal, Face, Plate
read, Loitering (rules of their own, `rec_human`, ..., apart from Camera events'
Human and Vehicle, though the events are the camera's); a row's name says
which classes it reports when some are left out ("Vehicle: car, truck").
System alarms' rows: the recorder's own, the storage's together (camera
offline, disk full, disk error, disk health warning, no disk, RAID
degraded, network storage lost, recording failed, network cable
unplugged, IP address conflict, logins locked out). Every alarm about the
disks and the shares is set here, none in Storage: disk health warning is
SMART's Warning verdict of Disk Maintenance, one alarm per disk; network
storage lost a share that recordings or pictures go to, not mounted or
not answering, one per share
([management.md](management.md#the-systems-alarms)).

![Events, Camera events: Yard's Motion and Tamper on, their schedules and actions](../tests/ui/events_camera.png)
![Events, Camera events: the camera's list, the channels without a camera dimmed](../tests/ui/events_camera_pick.png)
![Events, Camera events on an analog input: its video loss, the rest greyed with the reason](../tests/ui/events_camera_analog.png)
![Events, Recorder events: Gate's Person on, how often it is looked at and how sure](../tests/ui/events_recorder.png)

**Loitering** (Recorder events) has a third field, **Stay** ("30 s,
anyone"), whose editor sets how long a person or vehicle must stay
(5 s to an hour), who (people and vehicles, people, vehicles) and the
**Area**, drawn on the camera's picture as Event search's is (the whole
picture by default): `cameras[].loiter_s`, `loiter_kinds`, `loiter_area`,
saved with the page ([detection.md](detection.md#loitering)).

![Events, Recorder events: Loitering's editor, how long, who, where](../tests/ui/events_recorder_loiter.png)
![Events, System alarms: Disk full, with the buzzer](../tests/ui/events_system.png)

**The Schedule editor:** Always, Night 22-06, Day 06-22 and Custom (lit:
the one the week is); Custom shows the brushes Armed (blue) and Off and
Copy the day to all days over the week's grid (the Storage schedule's).
Outside the armed half hours the event is still shown, recorded by the
Record schedule and listed (on Recorder events, still looked for); the
actions stay quiet.

![Events, a row's schedule: Motion, not on Sundays](../tests/ui/events_schedule.png)

**The Actions editor:** Until acknowledged, Cooldown; on Recorder events'
Vehicle and Animal **Classes**, a check box per class of the network
(bicycle, car, motorcycle, bus, truck; cat, dog), ticked when the camera
reports it (one stays ticked at least: to report none the kind is switched
off; unticked classes are `cameras[].rec_ignore`); then what it does: Show
full screen (not on System alarms), Message on screen, Buzzer, Record (the
camera records while the alarm lasts and `alarm_actions.record_post`
after, whatever its Record schedule says; not with its Record Mode Stop),
Also record cameras, Snapshot, Mail, Telegram, Alarm center, **Alarm
output** (the recorder's relays, "1,2"; how many it has is said, and none
without Actions' GPIOs on a board vigil knows none of), **Camera's alarm
output** (the camera's own relays over its protocol, as many as it said
it has; not on System alarms), **FTP upload** (the snapshot and clip to
Actions' FTP share; not on System alarms), **Tour cameras** (those cameras
full screen on this screen in turn, Actions' time each), Webhook (None,
All, or one of Network > Webhooks), a PTZ camera and its preset (the
camera's presets listed when it has some). Actions holds the outputs'
time and GPIOs, the FTP share and what goes there, and the tour's time.

![Events, a row's actions: Yard's motion full screen, mailed, PTZ Gate to 3](../tests/ui/events_actions.png)
![Events, Recorder events: Vehicle's classes for Gate, buses and trucks left out](../tests/ui/events_recorder_classes.png)

Both editors end with Cancel (the row as it was) and OK (kept on the
page); Save writes `alarm_rules` (and `cameras`, for where events come
from or how the recorder looks). Saving the rules needs the system
permission, the cameras' the cameras permission; without them the page
says so, the switches refuse with a message, Copy to... refuses, and the
Schedule and Actions editors open read only (every control disabled,
Close alone).

![Events, a row's actions read only: a user without the system permission](../tests/ui/events_readonly.png)

**Copy to...** opens a window with an **All** check box at the top, which
ticks and unticks every channel's box, then a box per channel (the camera
copied from left out, channels without a camera dimmed), each ticked on
its own as well: the camera's switches, schedules and actions of the
page's events go to the cameras ticked (a kind a camera cannot have is
left as it is there). With every camera ticked they become every
camera's rules, the cameras' own dropped, so every camera follows them.
Save writes them.

![Events, Copy to...: Yard's events to CAM3](../tests/ui/events_copy.png)

On a board without an engine, Recorder events says so, and nothing more.

**Plate models**, under the rules ([detection.md](detection.md#models)):
- **Models directory:** `models.path`, a directory of your own (a mounted
  NFS share), Apply; empty: `vigil-models` on the recording disk. Under it,
  where downloads go and the room there (or why there is nowhere), and the
  set in use (`models.plates`), with a warning when it is not installed.
- **Installed:** each plate set in the directories looked in, its
  countries, the release it was downloaded from ("copied" by hand), where
  it is and its size; Use (or Stop using) writes `models.plates`, Remove
  (asked first) deletes it from the directory downloads go to.
- **On GitHub:** Check GitHub lists the sets in OpenIPC/nvtnpu-models'
  releases, each with what is installed of it (installed, another release,
  incomplete); Download (Again for one installed) fetches it, each file
  checked against the release's size and sha256, with a bar, the file it is
  on and Cancel; then its outcome. A download stopped half way continues
  where it was. A set only on master's files (in no release yet) shows its
  release as `master*`, explained under the table.
- **Face models:** the face detector (`yunet-160x160`, Face detection) and
  recognizer (`sface-112`, Face search): each one's name, where the
  catalogue offers it (a release, "master (unreleased)" in amber, "not
  published yet"), where it is here and its size; Download (Again) and,
  for one in the directory downloads go to, Remove.

Its buttons act at once (they are not the rules' edits, which wait for
Save); acting needs the system permission.

![Events, Recorder events, Plate models: lpr-world-v2 downloaded into a directory of the user's and in use](../tests/ui/events_recorder_models.png)

![Events, Recorder events, Plate models: the face detector downloaded from master's files, the recognizer not published yet](../tests/ui/events_recorder_models_faces.png)

**Actions.** `alarm_actions` as a form (the popup's time, the buzzer's GPIO
and polarity and its longest time, the time recorded after an alarm, where
alarm mails go and how often) and **Test the buzzer** (a second, with the
saved settings); under it **Snapshots**, the `snapshot` section's form
(where pictures go, from the camera or the decoder, how many per event,
mailed or not), which had no page of its own (saving it needs the
storage permission).

![Alarm, Actions](../tests/ui/alarm_actions.png)

**On the live view.** A rule's popup shows its camera full screen for
`popup_secs` and then the view it came from, as a double click would
both ways; if the user changes the view meanwhile (another layout, a
double click, PTZ) it stays as the user left it, and with a menu, a popup
or the PTZ panel open there is no popup at all. A rule's message is a
notification (the same alarm again at once is one line). While alarms
wait to be acknowledged the bell counts them (in the live view's corner
too); its list, Live alarms, acknowledges them, and so does F9 from any
screen.

![An alarm's popup](../tests/ui/alarm_popup.png)
![An alarm ended, waiting: the bell](../tests/ui/alarm_bell.png)

`test_ui` drives the engine (`alarm_process`) with the real configuration
store: rules made on the pages and saved, the popup and its return, none
over a menu, the buzzer (`hal_buzzer`, faked) on a latched disk full until
F9, acknowledging one alarm.

## PTZ

The context menu's **PTZ** (or **P** on the selected camera) shows the
camera the menu was opened on full screen, with the PTZ panel on the right
edge of the screen, top to bottom; closing it (the X, Esc, the right
button) brings back the grid it came from. Everything on it is opaque and
square, like every chip over the video.

- The top: PTZ, the camera's name, and what the panel knows: the
  protocol (NETIP or ONVIF) and "moving", "Asking the camera what it can
  do..." while the camera is being asked, or why there is no PTZ ("This
  camera has no PTZ", "Cannot reach its PTZ: ...").
- A **direction pad**: eight directions held down to move, and in the
  middle the home position (a camera without one: stop). Beside it
  **zoom**, **focus** and **iris**, each - and +, held. The **speed**
  (1 to 8) for the pad, the keys and the wheel; **AF** for a camera with
  its own automatic focus.
- The **presets**: a click on one goes there; beside each, store the
  position now as that preset (asks first), rename, delete (asks first);
  **+** stores the position now as a new preset, with a name typed on
  the keyboard or the on-screen keyboard. Below, the **tours** the camera
  has: start or stop one.
- **On the picture**: press and hold moves the camera towards the
  pointer, faster further from the middle (nothing close to it), and the
  chip at the top says where; letting go stops it, and so does the pointer
  leaving the picture for the panel. The **wheel** zooms in or out a
  moment per notch.

Only what the camera can do is shown (the capabilities its protocol
reports: a lens with zoom and focus has no pad and no presets).

**Nothing is left moving.** A move lasts while something holds it, and the
panel repeats it every 250 ms (`duration.ptz_repeat`) for a 1 s hold in
the core (`duration.ptz_hold`), so the camera stops within a second of the
panel no longer asking: on the release of the button, the key or the
picture, when the pointer slides off what it pressed, on Esc, the right
button or closing the panel, and after two minutes held without a change.
A key is kept going by its own repeats (the kernel's, or the browser's),
not by the panel, so a keyboard unplugged with an arrow down, which never
says it was let go, stops the camera after the hold. The core stops it
again if anything was lost on the way ([api.md](api.md#ptz)).

**Keys**: the arrows move (two at once: a diagonal), + and - zoom, PgUp
and PgDn focus far and near, all while held; 1 to 9 go to preset 1 to 9
(0: 10; a camera whose presets are not numbered: the one at that place
in the list), Home to the home position, Esc closes. Tab moves over the
panel; with the speed slider or the tour list focused the arrows change
it instead. The zero channel's browser does all of this too, as a USB
mouse and keyboard.

With the on-screen login on, PTZ asks for a user with the `ptz`
permission.

## UTC Control and Color

An analog camera on a DVR board's input, where the board's decoder chip
has them (the channel's `coax` and `picture` capabilities), has two more
items in the context menu, right below PTZ: **UTC Control** and
**Color**. Each shows the camera the menu was opened on full screen with
a panel at PTZ's place on the right; closing it (the X, Esc, the right
button) brings the grid back.

![UTC Control in the context menu](../tests/ui/utc_menu.png)

**UTC Control** drives the camera up its coax cable: a pad for its own
OSD menu (up, down, left, right, **Set** in the middle), **Menu** (opens
the camera's menu), **Close** (where the protocol has it: CVI; greyed
otherwise, the camera's menu has its own Exit), **Stop**, and where the
protocol has them zoom, focus and iris (- and +) and presets 1-3. One
click is one command (the chip takes a quarter of a second); the status
line speaks only when one was refused or failed ("acp16: Menu refused"):
one that went out shows on the camera's picture. Keys: the arrows
move in the camera's menu (a held key one step each 0.4 s), Enter
presses the focused button (Set at first), M opens the menu, Backspace
closes it, + and - zoom, PgUp and PgDn focus, 1-3 the presets, Tab moves
over the panel, Esc closes it. Without a signal (or for a format with no
coax) it says so. With the on-screen login on, it asks for the `ptz`
permission.

![UTC Control](../tests/ui/utc_panel.png)

**Color** adjusts the camera's picture in the recorder's decoder chip:
Brightness, Contrast, Saturation, Hue, Sharpness, U gain and V gain,
0..100, 50 the camera format's own. Each slider is tried on the picture
as it moves (at most every 250 ms each), **Default** puts them all at 50,
and they are saved (`cameras[].brightness` ...) when the panel closes.
Keys: Tab moves between them, the arrows change the focused one. It asks
for the `cameras` permission. (An IP camera's image settings are the
camera's own: IPC Settings.)

![Color](../tests/ui/color_panel.png)

**The signal's plate.** Beside an analog channel's name, where its
decoder chip can choose (the channel's `signal` capability), a small
plate says the kind of signal asked for, cut into it: **AUTO** (the
default: the input set to whatever its camera sends, followed when
another camera is plugged in), **AHD**, **CVI**, **TVI** or **CVBS**. A
click goes on to the next, in that order, and back to AUTO after CVBS;
each is saved (`cameras[].signal`) and the chip set up again at once.
Where the board takes each camera at its own picture (NA51068) every
kind is carried in an HD Mode; elsewhere a kind the Mode does not carry
(CVBS in a 720P or 1080N Mode, an HD one in a D1 or 960H Mode) is saved
and said so, and the input keeps what it has until a Mode carries it. When the toolbar shares the name's line, the name is cut
before the plate goes. It asks for the `cameras` permission.
([api.md](api.md#get-put-apiv1channelsnsignal) has what each Mode offers.)

![The plate on auto](../tests/ui/live_signal_auto.png)
![CVI chosen](../tests/ui/live_signal_cvi.png)

## Login and Exit

**Exit**, the context menu's last item, offers Logout, Reboot, Shutdown and
Cancel. Reboot and Shutdown ask first; then vigild stops as on SIGTERM
(each channel closes its recording), the disks are synced, and busybox's
`reboot` or `poweroff` runs (`mgmt_power_request`, also
`POST /api/v1/system/reboot` and `/system/shutdown`). Where vigild does not
manage the system (a desktop), it says so instead.

**The on-screen login** is off by default (`ui.login`, System > General >
Log in): everyone may do everything, and Logout is shown muted. Turned on,
the live view stays as it is, but the menus and settings ask for a user and
its password first, with vigil's users and groups (the Account pages,
`users.h`) and the system account (`api.user`, root), which always logs in
with every permission, so nobody is locked out. Each part needs its
permission: Camera and Channels `cameras`, Storage and Record `storage`,
Network `network`, Account `users`, System, Display, Operation, Reboot and
Shutdown `system`; the main menu itself, any user. A user without it is
told. The dialog lists the system account and the enabled users; the
password takes the on-screen keyboard for a mouse user. Exit > Logout, or
`ui.idle_logout` minutes (default 10; 0: never) without a key or the
mouse, end the session and go back to the live view.

![Exit](../tests/ui/exit.png)

![Log in](../tests/ui/login.png)

## Architecture

```
src/app/frontend_ui.c   main loop: lv_timer_handler, applying configurations (tick)
src/app/ui_bridge.c     ui_model_t from the core: channels_status, events cursor,
                        channels_set_tiles, config store + schema, system info
src/app/link_ping.c     Channels -> Diag: a camera's link probed (ICMP, else TCP), a thread
src/app/cam_preview.c   Channels -> Preview: a found device's snapshots, a thread
src/app/input_evdev.c   mice / touch screens -> LVGL pointer, right button -> back
        |
        v  ui_model.h (no core types)
src/ui/ui_app.c         screen stack, subjects, popups, toasts, questions
src/ui/ui_notes.c       notifications (what came unasked) and the bell that counts them
src/ui/ui_feed.c        the AI events beside the live view
src/ui/ui_live.c        live view, clock, navigation bar, context menu, events as notifications
src/ui/ui_menu.c        main menu
src/ui/ui_form.c        settings forms and lists, from the schema
src/ui/ui_channels.c    Channels: camera search (discovery jobs, Preview) and the channel table (Op, Diag, Camera, Order, Enable)
src/ui/ui_camset.c      Channels -> IPC Settings: a camera's own settings, log, reboot, versions (src/app/ui_cam_bridge.c, camset.h, cam_maint.h)
src/ui/ui_camset_all.c  its All channels: every camera's Encode or Light in a table
src/ui/ui_areas.c       a camera's picture with things drawn on it, and its rectangles: IPC Settings' Privacy masks and ROI
src/ui/ui_system.c      Operation: Information, Channel info
src/ui/ui_set_fwup.c    Operation > Upgrade, and the upgrade's screen over everything
src/ui/ui_set_mode.c    Operation > Mode: the channel mode (src/app/ui_mode_bridge.c, chmode.h, mgmt_mode.c)
src/ui/ui_lapse.c       BACKUP: Timelapse
src/ui/ui_backup.c      BACKUP: Search and Jobs (the jobs are vigild's: src/app/ui_bak.c, bak_jobs.h)
src/ui/ui_set_display.c Display: Output (the resolution with its keep-or-undo question, the UI size, picture, margins, volume) and OSD (clock, names, icons, video, tiles)
src/ui/ui_set_views.c   Display > Views: the user's own splits (views[]), put together on a small screen
src/ui/ui_layout.c      tile geometry (plain C, shared with frontend_tiles)
src/ui/ui_theme.c       LVGL styles from the design tokens
src/ui/ui_scale.c       the UI's size (display.ui_scale): UI_PX, the fonts at each size
src/ui/ui_cursor.c      the mouse pointer's arrow
src/ui/ui_ptz.c         the PTZ panel over a camera full screen (model->ptz_*, src/core/ptz.c);
                        the same panel's UTC Control and Color (model->coax_*, pic_*, src/core/analog.c)
```

The layering rule holds: `src/ui` includes LVGL and `hal_ui.h` only. All
it knows about the rest of vigild is `ui_model.h`, a table of functions and
plain data that `src/app/ui_bridge.c` fills from the core. The tests fill
the same table with fake channels.

Everything runs on the main thread. Channel threads never touch LVGL:

- **Status**: every 250 ms the UI asks the model for each channel's
  snapshot (`channels_status()` underneath) and, when one changed, notifies
  that channel's `lv_subject`. Tiles and the navigation bar's totals observe the
  subjects, so they redraw only when something changed.
- **Events**: the UI has its own cursor on the events ring (as the API's
  WebSocket has), so it sees every event; each flashes its tile, and the
  ones that need attention become notifications (above).
- **Configuration**: the store's generation is a subject too. The camera
  list observes it and rebuilds when the configuration changed, whether
  the change came from this UI or from the HTTP API.
- **Clock** and **navigation bar pinned** are subjects as well; the live
  view's clock, the bar and the pages bind labels to the clock
  (`lv_label_bind_text`).

**Layouts move the video.** Changing the layout, the page or going full
screen computes the cells (`ui_layout_cells`) and hands one rectangle per
channel to `model->show_tiles`, which calls `channels_set_tiles()` in the
core. That moves each running channel's picture with the existing HAL calls
(`hal_display_set_tile`, or `hal_display_clear_tile` for a channel not on
the page) and remembers the tiles for channels that start later; the
platform fits the picture inside its tile at the shape the core gives it
(`hal_display_set_aspect`, below). The same
`ui_layout_cells` gives `frontend_tiles()` the start-up 2x2 tiles, so the
holes and the video cannot disagree; the live view then puts the kept
layout (`live.*`) in place as it is built, before the first picture.

**Sub-streams in small tiles.** The tile size also picks the stream: a
tile of a quarter of the screen or less (2x2 and smaller, the small
windows of the 8-split) shows the camera's sub-stream, a larger one (1x1,
full screen, the 8-split's large window) its main stream. The sub-stream is
the camera's `sub_path` for RTSP, derived for NETIP and Dahua (the same
channel's sub-stream); an RTSP camera without a `sub_path`, or a NETIP or
Dahua one whose main is already its sub-stream, shows its main stream
everywhere.
Both streams stay connected whatever is on screen, and each keeps the GOP
it is in, so full screen and back, or another page, shows the new stream
at once rather than at the camera's next keyframe (see
[architecture](architecture.md), "Main stream and sub-stream"); when there
is no GOP to start from, the old picture stays up until the new stream's
first keyframe (and the tile's state stays that picture's stream until
then). The tile's stream line
(`H.264 352x288 10 fps`) is the stream on screen; recording always takes
the main stream. Where decoders are scarce (`dec_shown_only`, SigmaStar)
channels not on the page decode nothing, and a tile whose camera is live
but which got no decoder (out of media memory or decoder channels) says
**No decoder** until one is free.

## Settings pages from the schema

The settings are the table in `src/core/config_schema.c`, the same one
`GET /api/v1/schema` serves. `ui_bridge.c` turns it into `ui_section_t` and
`ui_field_t` at start-up, and the UI builds every form from those at run
time:

| Schema type | Widget |
|---|---|
| string | one-line text area; the on-screen keyboard opens next to it (not once a keyboard is in use) |
| integer | text area for digits with `-` / `+` buttons kept within min..max; the range is shown |
| boolean | switch |
| enum | drop-down list of the values |

The field's `label` names the row and its `help` is shown under the widget.
A field that is not `live` carries "applies after restart". A section that
is an array of objects (the cameras) becomes a list with Add, Edit and
Remove; Edit and Add open a form for one item.

![Recording settings with a validation error](../tests/ui/error.png)

**Saving** sends the whole section to `config_put_json()`, the function
behind `PUT /api/v1/config/<section>`: the values are checked against the
schema, the file is saved atomically, the generation moves, and the main
loop applies the new configuration (`channels_apply`), exactly as for an
API request. When the store refuses, nothing is changed and each of its
errors (`record.path: must be an absolute path`) is shown under its field,
with a toast. A success shows "Saved" (or that some changes apply after a
restart); a configuration that was saved but whose directory sync failed
shows the store's warning.

**Secrets.** A password is shown as the API shows it, `***`. Saved back
so, it keeps the stored password (the store's rule for `***`: the
channel's own camera, whatever else of it changed, or the camera with the
same protocol, host, port and user moved from another channel; docs/api.md,
Camera passwords); typing a new one replaces it, clearing it means none. The camera form shows every field of `cameras[]`; an empty
`protocol` shows as "-".

Leaving a page with unsaved changes asks first. Removing a camera asks
first and saves at once.

**Camera slots.** Cameras are in channel order (`cameras[i]` is channel
i + 1), so a camera with an empty `protocol` is an empty slot: a camera can be
on channel 7 with 3 to 6 empty. The list shows an empty slot as "Empty"
with "Add here"; removing a camera empties its slot rather than moving the
later cameras up; empty slots at the end are not saved (`config_trim`). In
YAML an empty slot is `- protocol: ""` (or `- ~` by hand). In the UI model a
section with positions is `ui_section_t.slots`; `ui_form_open_slot(sec,
slot)` opens the form for a new item at a position.

![The Channels page](../tests/ui/cameras.png)

### Channels: finding cameras and putting them on channels

The page CAMERA and the context menu's **Channels** open
(`ui_channels.c`) has two panes, as an NVR's camera page does.

**Search** (top): the protocols to ask, a list whose options are check
marks (**All protocols**, the default, and NETIP, DHIP (Dahua), ONVIF,
SADP (Hikvision)): picking one checks or clears it and the list stays
open; All protocols checks the four, or clears them when all were; the
list shows "All protocols", the names checked or "No protocol" (then no
Search), **Search**
(its progress and how many have answered beside it), and a table of the
devices found: the row's number, a check box, address, port, MAC,
**Vendor**, **Model** and **Hostname**, each its own column ("-" when the
answers named none; the host name is what the search answer carries:
NETIP's HostName, DHIP's MachineName, the ONVIF name scope, SADP's
DeviceName), the protocols that answered, **Status**: "New", or the
channel whose camera's host is that address as the Title window numbers
it ("CH03"), **Preview** and **Add to...**. Vendor, model and host name
are first of all the preferred answer's: NETIP or DHIP when the device
answers either (they name its own make: an XM camera also runs a small
SADP responder that says Hikvision and a DS-... model), else ONVIF or
SADP, each pair in the order of `discovery.prefer` (NETIP, DHIP, ONVIF,
SADP by default). Another protocol's answer fills what that one left
empty, and an ONVIF or DHIP vendor replaces NETIP's "Xiongmai" (NETIP
names none; that word is vigil's), but SADP's fill no gaps in NETIP's or
DHIP's, and what SADP said is dropped once one of them names the device
(it may fill ONVIF's: a Hikvision camera's ONVIF scopes often name no
manufacturer). **Show** (after Select all) narrows
the table to the devices **Not added** to a channel or those **Added**
(a channel in Status), or shows **All**; the count beside it says "N
found, M shown", **Select all** checks the rows shown, and a device the
filter hides is not checked. Devices show **as they answer**: the
page polls the model's generation (`disc_gen`, moved by the core with each
answer that tells something new) and reads the devices only when it moved.
A row keeps its place while the list fills: a device already listed stays
where it is (a camera answering NETIP and later ONVIF is one row whose
protocols grow), a new one goes to the end, and rows are updated in place,
so the row under the pointer or the keyboard's focus does not move. A new
search starts from the list sorted by address; devices an earlier search
found are dimmed, "No answer", until they answer this one. While it runs,
Search is **Stop** (the search ends, keeping what it found), and the list
stays usable: Add, Add to..., a channel's +, and the Change IP, Mass change,
Auto add and Manual add windows stop it first (discovery runs one job at a
time). The two panes share the page equally, each table scrolling inside
(wheel, drag, or the keyboard's focus). A device row's **Add to...** opens a small menu of the empty
channels. The buttons act on the checked devices: **Add** puts each on
the next empty channel, **Change IP...** (one device) and **Mass
change...** (the checked ones, or all) open a window with the address, mask,
gateway and the credentials; one device takes any address, one a channel has
too, and the window says what came of it; the mass change's **Preview** shows which
device gets which address (addresses in use skipped) and **Apply** applies
exactly that. **Auto add all**, a window too, asks for the credentials and fills the empty
channels with every new device's channels (all of an NVR's or a multi-sensor
camera's), showing where each went or why not.
**Add with user / password** are the credentials Add uses (admin, empty
password by default); they are not kept, except as the login of a camera
added. Discovery itself is in the core ([api.md](api.md#discovery)); the
page starts its jobs through the model (`disc_*` in `ui_model.h`) and
follows them on a timer, so the screen never waits for the network.
**Search settings** in the header opens the `discovery` section
(interfaces, addresses also asked, protocol order).

A device row's **Preview** (the eye; V on the keyboard) shows the device
before it is added, in a popup: its own JPEG snapshot, fetched with the
credentials Add would use (**Add with user / password**) and fetched
again as soon as the last one is shown, at most twice a second, so it
reads as a slow live picture. The way is the first that gives a picture:
NETIP's snapshot (OPSNAP) for a device that answered NETIP, else ONVIF's
GetSnapshotUri (a Dahua answers it too), else Dahua's
`/cgi-bin/snapshot.cgi`; the line under the picture says which, its size
and how many have come, or why there is none ("the user or password was
refused": then nothing more is asked; discovery's count of refused
passwords applies, as for Add). The model's worker (`preview_*` in
`ui_model.h`, `src/app/cam_preview.c`) fetches and decodes the pictures
(`jpeg_dec.h`) off the UI thread; closing the popup (Close, back, a click
outside) stops it and frees the picture. A snapshot rather than the
sub-stream: decoders and their windows belong to the live view
(`channels_lend` would take one from a camera on screen), a picture there
would need a hole through the page and the popup, and a stream's first
picture waits for a keyframe and a new decoder; a snapshot needs none of
it and shows on every platform, the generic one included. A device that
has no snapshot at all says so.

![Preview of a device found](../tests/ui/channels_preview.png)

**Set password** (with one or more devices checked; greyed with none)
opens a page that sets the password of a user on each of them: the new
password and its confirmation (the eye shows the new one as typed and
greys the confirmation, not needed then), the protocol (Auto: the first
by preference that the device answered and that can; NETIP, DHIP
(Dahua), ONVIF), and the user with the password it has now (from the
Search pane's "Add with user"). A confirmation that differs is refused
before anything is sent. The results, a row a device, say what came of
each, and which channels using it took the new password
(`disc_password`, `POST /api/v1/discovery/password`).

![Set password, done](../tests/ui/channels_setpw_done.png)

**Manual add** (the "+" of an empty channel, or a camera's edit, in the
Channels table) opens a window over the page for a camera that the search
does not find, a field per line and no hints: the protocol (XM (NETIP);
Dahua (DVRIP, DHIP): Dahua's own, with a Transport of Auto, DHIP or DVRIP
for its login and calls; Hikvision: its RTSP paths by channel with events,
PTZ and pictures over ISAPI; ONVIF; RTSP; RTMP; RTMPS; HLS (M3U)), the
address or host name, the port (34567, 37777, 554, 80, 554 by protocol; it
follows a change of protocol until edited), user and password (any
characters), the device's channel (an NVR's or DVR's; empty: all of a NETIP
or ONVIF device's), and for RTSP a **Template**, a maker's default paths
(Axis, Dahua, Foscam, Hikvision, Milesight, OpenIPC, Reolink, TP-Link,
Uniview, its NVRs: `ui_cam_url.c`, `k_tpl`) filled in by the device's
channel where they name one, or Custom, which a path typed becomes; the
paths themselves can be edited, the main and the optional
sub-stream's paths (`/stream1`; an `rtsp://` URL there is taken for its path
when it is on the same host and port and has no user or password in it).
**Channel**, only when adding, is a drop-down of every channel but the
analog inputs (the Mode puts those) with the first empty one chosen (or the
channel the window was opened for); an occupied one is asked about in the
window, "Channel 1 has a camera. Replace it?", Save then being **Replace**.
**Time sync** (`cameras[].time_sync`; on for a camera being added, by hand or from a
search) sets the camera's
clock to the recorder's; off and grey for RTSP, which cannot set it (unless the
camera's ONVIF is known); an RTMP server's stream and HLS have none. RTSP
chosen for a camera added over ONVIF drops its ONVIF address and takes its
stream's own port. **Test**
connects as a channel would and says "OK: H.264 1920x1080", or why not in
the tiles' words (Authentication error, Offline, Unsupported codec, No
video, Not an ONVIF device) with the device's message under it. **Save**
puts the camera there (for ONVIF with the stream URIs the camera gives then)
and closes the window. **Events from** and **Snapshot source** say where the
camera's events and pictures come from (`cameras[].events`,
`snapshot_source`; a NETIP camera gets the recorder's own pictures unless
another is chosen), **HTTP port** is Hikvision's alone (`snapshot_port`). Its
sound, PTZ, talk and AI pictures are not asked for: the camera says what it
has (the file and the API still set them). The title says what Save does: "Add channel 3", following the channel
chosen.

![Manual add, tested](../tests/ui/manual_test_ok.png)

![Manual add, a Hikvision device](../tests/ui/manual_hikvision.png)

The same window **edits a camera** ("Edit CAM3": a channel's edit icon, E
on its row), filled in from the camera's fields as the model shows them
(`ui_cam_url.c`):

| Camera | Window |
|---|---|
| `protocol: netip`, `channel` N | XM (NETIP), device channel N+1 |
| `protocol: dahua`, `channel` N, `transport` | Dahua (DVRIP, DHIP), device channel N+1, its Transport |
| `protocol: rtsp`, `path` `/cam/realmonitor?channel=N&subtype=0` and `sub_path` the same with `subtype=1` | RTSP, the Dahua template, device channel N |
| `protocol: hikvision`, `channel` N | Hikvision, device channel N+1 |
| `protocol: rtsp` with `onvif_port` or `onvif_path` set | ONVIF, the port its device service's; the paths kept for RTSP |
| any other `protocol: rtsp` | RTSP, the paths and the template they are |
| `capture` | the name and Enable alone |

The channel is the camera's own and not shown (a camera is not moved here).
The password shows as dots for the stored "***": left so, Test and Save use
the camera's stored password, whatever else changed (a new address, port,
protocol or user: the password is not typed again, and goes to the new
address); what is typed takes its place; cleared, the camera has none.
Every password's field, here and on the other pages but the login, has an
eye in it that shows what is typed (`ui_secret`; the web's `secret()`); not
over a stored "***", which the recorder does not tell.
Save rewrites the address only when a field of the window changed (an
ONVIF camera is then asked for its streams again), else only the name;
every other setting of the camera (enabled, events, ONVIF port and path,
audio, PTZ, talk, metadata, snapshot, recording the sub-stream) is kept,
and its ONVIF device service and snapshot, being on the camera's host,
follow it to a new one. Saved after the settings changed
elsewhere (the API), it is refused: "Not saved: the settings were changed
elsewhere meanwhile". An analog input's window has its name and Enable
alone.
**Enable**, only when editing, switches the camera off or on, as the
channel table's switch does.

![Editing a NETIP camera](../tests/ui/channel_edit_netip.png)

**Channels** (bottom): after the title, **Bandwidth**: what the cameras
bring in, every stream (main and sub-stream) of every channel, against
what the chip is rated for (`hal_caps()->max_in_kbps`: 64 Mbit/s on the
SSR621Q, from its recorders' spec sheets; only the figure where the
platform does not know it). The channels' rates (`main_kbps` and
`sub_kbps`, the core's 2 s averages) are averaged again on the page,
exponentially with a 10 s time constant (the last 30 s carry 95 % of the
figure), and the figure shown changes only every 5 s, so it reads as a
level rather than jumping at every refresh. It turns amber from 80 % of
the rating and red over it. One row per channel: its number, a check box
(the one in the header checks every channel, or none when every one is),
the camera's address (its host, never the user or password), **Op**: edit (the camera in
Manual add's window, filled in; on an empty channel, the window adding
one there) and delete (the camera off the channel, asked first), or on
an empty channel **+** in place of delete (the one device checked above
goes there; otherwise Manual add opens with that channel chosen), protocol, state (as the tiles say it;
"Disabled" for a camera switched off), the channel's name (the configured
one, else the camera's), **Diag**, **Camera**, **Order** and **Enable**. A click on a row checks it.
**Order**'s arrows (U and J on the keyboard) move the camera up or down a
channel, trading places with the camera there or onto an empty channel;
it takes its settings and its recordings with it (`rec_id`), and the
schedules, disk groups, quotas, FTP uploads and alarm rules that name
either channel follow their camera (`config_swap_channels`). An analog
input stays where the Mode puts it: its arrows, and a neighbour's towards
it, are greyed. **Enable** switches a camera off without deleting it: it
keeps its channel and settings, its tile empty ("Disabled"), until it is
switched on again.

![Order and Enable: channel 2 switched off](../tests/ui/channels_disabled.png)

The
buttons beside the title act on the channels checked: **Clear** deletes
every channel's camera (asked first: "Clear every channel? The 3 cameras
are removed at once."), **Delete** the checked channels' cameras (asked
first); an analog input stays, the Mode puts it. **Title**, always there, opens every channel's
name in one window, in columns (two, three or four by how many channels
the device has): a camera that is online and whose own title can be set
(NETIP, ONVIF; read first, "reading..." meanwhile) has its field to edit,
showing vigil's name for the channel or else the camera's; the others are
greyed with why (empty, off, offline, its title cannot be set). Save
writes each changed name as vigil's name for the channel and as the
camera's own title, the one it draws on its picture (the OSD name, as
IPC Settings writes it); the cameras are written one at a time after
the window closes, and say how it went in a toast. A name longer than the
camera takes (in bytes: a letter past ASCII is two or three) is refused
before anything is saved. A button that does not apply is greyed. Deleting empties the slot: the cameras after it keep
their channels.

**Reorder** opens a window with every channel the device has as a tile,
in a grid as square as holds them: a configured channel's picture now
(`chan_picture`: the camera's snapshot, else the decoder's) with its
number and the name the list shows (CAM*n* without one), an empty channel
black with "Empty". A tile dragged onto another, or clicked and then the
other clicked (Enter on the keyboard), trades places with it; a tile
moved says which channel it came from ("was 3"). An analog input stays
where the Mode puts it (refused with a note). **Reset** puts everything
back, **Cancel** closes, **Apply** saves the whole order at once
(`chan_reorder`, `config_reorder_channels`; `POST /api/v1/channels/order`
does the same): each camera takes its settings and its recordings
(`rec_id`) to its new channel, and the schedules, disk groups, quotas,
FTP uploads and alarm rules naming a channel follow its camera, as with
the arrows. The recordings stay where they are on disk: they belong to
the camera's store number, not to the channel. What addresses a camera
by its channel's number from outside (RTSP's `/chN`, the ONVIF server's
profiles, a CMS's NETIP channels, a webhook receiver's `{camera}`) gets
the camera now on that channel: the window says so once a tile is moved.

![Reorder: Gate 1 dragged onto the empty channel 4, Yard and CAM3 traded](../tests/ui/channels_reorder_moved.png)

**Diag** (D on the keyboard) opens a window on the link to that camera,
"CAM*n*: link diagnostics". The model's worker (`diag_*` in `ui_model.h`,
`src/app/link_ping.c`) probes the camera's address once a second for as
long as the window is open, off the UI thread: by **ICMP echo** where
vigild may send it (an unprivileged ping socket where
`net.ipv4.ping_group_range` allows one, else a raw socket: root, as
vigild is on the board), otherwise by the time a **TCP connection** to the
camera's port (its `port`, else 554 for RTSP, 34567 for NETIP, 37777 for
Dahua) takes to
be answered, accepted or refused, then reset at once. The window says
which, and why not ICMP. A TCP round trip includes the camera's stack
accepting the connection, so it reads a little higher than ICMP's, and a
camera that drops connections to a busy port shows loss ICMP would not.
It shows the round trips' **min**, **avg** and **max**, the **jitter**
(the mean change between consecutive answers, as mtr's) and the **loss**
over the last two minutes (`src/core/link_stats.c`), a graph of every
probe of those two minutes (newest at the right, a red mark for each lost
one), the last probe's failure, the camera's **bitrate** (the
bandwidth's figure for that channel, main and sub), and each stream's
state. Closing it (Close, back, a click outside) stops the probing. A
local input has no Diag.

![Diag: a camera's link](../tests/ui/channels_diag.png)

**IPC Settings** (the toolbar's button; **Camera** in a channel's row, S on
the keyboard, for that one) opens the camera's own settings in a window
over the page (`ui_page_push_win`: 92 % of the screen, the page under it in
sight and out of reach). Its header has the camera, a drop-down of every
camera whose settings can be set (the toolbar's button opens on the first
one checked, else the first there is; another one chosen keeps the
sub-page), Read again, Cancel and Save, and Close. Under the list of
sub-pages is the camera's sub-stream, live, whichever of them is shown
(`preview_make`): a hole in the UI (`ui_hole`, through the window and the
page under it) with the camera's tile placed there
(`ui_live_tiles_lend`), the other tiles hidden until the window closes;
without a picture, why.

**All channels**, in the header on Encode and Light, opens a table of every
camera, one a row, over the window (`ui_camset_all.c`): on Encode the codec,
resolution, frame rate, bitrate mode, quality, bitrate, GOP (in seconds for
every camera) and sound of the main or the sub-stream; on Light the
day/night mode, when it switches and how readily, the warm light, how
bright, how long, how sensitive, and the backlight mode. A choice in the
first row, **To all**, goes to every camera that offers it; the others keep
theirs, a number goes as near as the camera takes it. A cell changes one
camera alone. What differs from the camera is in the accent colour, with
what one encoding choice leaves of the others, as on Encode. Save writes the
cameras that changed, four at a time, only the parts that changed, and
closes the window; when a camera refuses or keeps something else, the window
stays, its row marked and a line saying what. The cameras are read as it
opens, four at a time, what was read before shown at once. One that
cannot be read has a dash in every column; one switched off in Channels is
not listed.

The sub-pages:

- **Encode**: the main and the sub-stream side by side: enabled (greyed
  on a camera that never switches its main one off), its sound, codec with
  the camera's smart modes (H.265+, H.265++), resolution, frame rate,
  bitrate mode, quality, bitrate, GOP in the camera's unit, profile for
  the codec chosen. Each choice is followed by the rest (`enc_show`, the
  rules in `src/core/camset_enc.c`): the frame rates the camera's encoding
  power leaves, the sub-stream's resolutions under the main one, in VBR the
  bitrate the quality means, shown and not set; in CBR the quality greyed.
- **Light**: day and night (Auto, Color, B/W; on a camera with a white and
  an infrared light also Smart Alert, Warm Light: the white one only, and
  Infrared; on one that reads plates, Licence plates), which light a camera
  that sets it apart uses (Infrared, Warm Light, Smart Alert), when it switches (by itself, with
  its threshold or, in the lights' modes, its sensitivity; always day or
  night; by the clock), the special night mode, the IR-cut filter; backlight compensation, the overexposure
  guard, highlight suppression, on some cameras both and WDR as choices of
  one mode, each with its level; the warm light (auto, on, by time, off, how
  bright, how long, how sensitive; mood and music on a lamp that has them).
- **Image**: brightness, contrast, saturation, sharpness, hue, sliders; the
  colour style; mirror and flip, or "Turned 180 degrees" on a camera that only
  turns its picture; corridor mode (two ways round, or mirrored); the
  shutter and its limits, exposure, metering, slow shutter, iris,
  anti-flicker; gain, a slider; DWDR (WDR of a camera set over ONVIF: XM's
  is done in software); noise reduction; white balance, defog,
  stabilization, lens correction, low light mode; the volume of its
  speaker, a slider.
- **OSD**: the name the camera draws, whether it and the date and time are
  drawn, in which corner; on a camera that can draw them, lines of text of
  its own, each with its corner (an empty one is removed).
- **Privacy masks**, **ROI** (`ui_areas.c`): rectangles on the camera's
  picture, "2 of 4" of those it takes: a drag over the free picture adds
  one, on one moves it, on its corner sizes it; a click picks one for
  Delete; Delete all. A mask is covered in the camera itself, before it
  encodes; a region of interest is encoded better than the rest, by its
  Level.
- **Detection** (below).
- **Maintenance**: whether the camera's maker has a newer firmware (the
  camera looks on its own server; nothing is installed), a reboot and
  Restore defaults (its address and password stay), both asked first, and the camera's log of today, 3, 7 or 30 days, 50 lines at a time,
  the newest first (at most 500).
- **Info**: model, hardware, firmware and its build date, serial number,
  address, MAC, the camera's clock and how long it has run.

Each is built from what the camera offers, in its own ranges and choices;
what it lacks is not shown, a sub-page it offers nothing of says so, and
what has no effect as the others stand (the warm light's times when it is
not by time, the limits of a fixed shutter) is greyed. Light, most of
Image, Maintenance and Info come over NETIP or, for a camera added over it,
Dahua's own protocol or Hikvision's (`docs/api.md`, Camera settings). A camera is
asked in the protocol it was added with alone.
The camera is read when the window opens, when another is chosen and with
Read again, under what was last read of it, which is shown at once and can be
changed meanwhile (over NETIP all is asked at once, `netip_ctl_ask`: a camera
takes as long to a dozen answers as to one) (`camset.h`), through the core's worker (`cs_request_*`,
`cm_request` of `cam_maint.h`; `ui_camset_t` in `ui_model.h`): nothing is
editable while it is read. **Save** writes what the sub-page shown changed,
without a question, and reads it back. The page stays as it was set, with
the header saying it is being written, and can be changed meanwhile: that
stays too, and a Save goes out after the one under way. It is made anew
only when the camera answers something else than it shows. The toast says it was taken
(and that the camera restarts, where a smart codec needs it), or what the camera refused, or what reads back
otherwise, and a line over the settings keeps saying it. An encoding change
makes the channel connect again, so the recording and the tiles take the
new stream at once. Saving and a reboot need the cameras permission. A
local input has none.

**Detection** (`ui_detect.c`) is the camera's own, as Image and OSD are,
of the camera in the window's header; Events > Camera events'
**Area** links (on Motion, Line crossing and Intrusion) open it for the
camera chosen there. It is read from the camera
(`detect.h`: NETIP's `Detect.*` configuration for a netip camera,
ONVIF's Analytics service for the others, a camera added over Dahua's own protocol that
alone (motion: its switch, sensitivity and area), ISAPI for a camera added over
Hikvision's (motion, lines, fields), as `cameras[].events` says)
with its picture: the camera's own JPEG (its snapshot, `snapshot.h`), or
the decoder's when there is none or it is one TJpgDec cannot read (4:4:0),
made small off the UI thread (`jpeg_dec.c`). On the right, Detects: a row per
kind the camera has (the others are not listed), a switch where it can be
turned on and off here, else On or Off (ONVIF: a line crossed is on while
a line is drawn), and under it its sensitivity (0..100 on the camera's
steps: XM's motion in 20s). Under it, where the camera has them, On
motion, what it does itself: its siren, which sound and how often, its
light; and On the picture: whether it draws the targets' traces.
On the picture, in three modes (only those the camera has), the modes and
the shown one's tools in one row over it:

- **Motion area**: the camera's cell grid (22 x 18 on XM), the watched
  cells tinted. A drag from a cell not watched watches the cells it
  passes; from a watched one, unwatches them. All, None, Invert.
- **Lines**: New line, then a drag from A to B. A drag on an end moves
  it, on the line moves it whole; a click picks one, for **Direction**
  (both ways, A to B: crossing from its left to its right walking from A
  to B, B to A; the arrows show the side that counts) and Delete.
- **Fields**: New field, then a click per corner; a click on the first
  corner (or Finish) closes it. Corners and whole fields are dragged;
  a click inside picks one for Delete.

Nothing is sent while drawing. **Save** writes them to the camera, reads
it back and says how it went: written and read
back, or the camera answered but reads back otherwise (what differs, also
under the picture: XM's ONVIF answers OK and keeps its rules). Cancel
returns to what the camera has; Read again with changes asks to discard
them. Changing a camera's detection needs the
cameras permission; without it the page says so.

![IPC Settings, Detection: the camera's picture, its motion cells, a line](../tests/ui/ai_detection.png)
![Detection: a line and a field drawn](../tests/ui/ai_shapes.png)
![Detection: a camera that kept its own](../tests/ui/ai_mismatch.png)

![IPC Settings: Encode, the streams side by side](../tests/ui/camset_encoding.png)
![Encode, All channels: a camera a row](../tests/ui/camset_all_encode.png)
![Light](../tests/ui/camset_light.png)
![Light, All channels](../tests/ui/camset_all_light.png)
![Image](../tests/ui/camset_image.png)
![Image: its gain, a slider](../tests/ui/camset_image_end.png)
![OSD: the name and the time](../tests/ui/camset_osd.png)
![Privacy masks](../tests/ui/camset_masks.png)
![ROI: a region with its level](../tests/ui/camset_roi.png)
![A refusal, said on the page](../tests/ui/camset_refused.png)
![A NETIP camera's encoding: XM's resolutions, GOP in seconds](../tests/ui/camset_netip.png)
![Maintenance: a newer firmware, the camera's log](../tests/ui/camset_maint.png)
![Info](../tests/ui/camset_info.png)
![Every channel checked from the header](../tests/ui/channels_check_all.png)

![A search running: the first two devices](../tests/ui/channels_searching.png)
![Search results, one device checked](../tests/ui/channels_results.png)
![Show: Added](../tests/ui/channels_show_added.png)
![Channel titles](../tests/ui/channels_title.png)
![34 devices, scrolled to the end](../tests/ui/channels_scroll_bottom.png)
![Opened from channel 4's "+"](../tests/ui/tile_add_channels.png)
![Mass change preview](../tests/ui/channels_mass_preview.png)

### The on-screen keyboard

For text entry with the mouse only (`ui_osk.c`): about 560 x 190 pixels,
a popup attached to the field, directly below it or above it when the
screen ends first, aligned with it and kept on the screen; it never covers
the field. Digits on top, QWERTY, Shift (one capital; twice, caps lock),
`#+=` to a page of every symbol a URL or a password needs
(`: / @ . - _ ? & = % # ! $ * + ~ , ; ' " ( ) [ ] { } < > \ | ^` and the
backquote), cursor keys, space and done. A number field gets digits and
`-`. It closes on done, Esc or the right button, and a click outside; a
click on another text field of the page moves it there. Once a keyboard
has been used, it does not open at all.

![The on-screen keyboard](../tests/ui/osk.png)

### Adding a setting to both UIs

1. Add the member to `vigil_config_t` (`src/core/config.h`).
2. Add a row to `src/core/config_schema.c`: key, type, default, limits,
   `label`, `help`, `live`, and a `check` function if it needs one.
3. Use the value where it applies (`channels_apply`, or wherever it is
   read).

Nothing else: the HTTP API, `GET /api/v1/schema` and the configuration
file follow from the row. On the screen, a new section is shown where it
belongs: as a sub-page of a settings screen (an item in its table in
`ui_set_<screen>.c` whose open() calls `ui_set_form`), or by a page of its
own.

### Words

Every text is written in English where it is used, marked `_("...")`, and
translated through `i18n/strings.tsv` (docs/i18n.md: Spanish, Portuguese, Russian,
Chinese). The settings screens' common words are also a table of their own
(`ui_i18n.h`), each a row `X(S_ID, "English")` used as `TR(S_ID)`, looked up
in the same catalogue. The Language selector (System › General,
`ui.language`) offers the languages of `ui_i18n.c`'s list.

## Design tokens

The look is defined once, in `src/ui/theme.json`: colours of the dark NVR
theme (`bg`, `panel`, `panel2`, `hover`, `line`, `accent`, `ok`, `bad`,
`warn`, `text`, `text2`, `chip`, `focus`), spacing, radii, font sizes, component
sizes (including the keyboard focus ring, `focus_ring` and `focus_gap`)
and durations (navigation bar hide delay, double-click interval, toast). `scripts/gen-theme.py` (Python 3, standard library) generates

- `src/ui/theme_tokens.h`: `VG_COLOR_ACCENT`, `VG_SPACE_MD`,
  `VG_FONT_LG_LV` (the LVGL font), `VG_DURATION_NAVBAR_HIDE`, ...; and
- `web/theme.css`: the same values as CSS custom properties
  (`--vg-color-accent`, `--vg-space-md`, ...) for the web UI.

Both outputs are committed, so building needs no Python; the
`theme_tokens` test fails when they do not match `theme.json`. To change
the look: edit `theme.json`, run `scripts/gen-theme.py`, regenerate the
reference screenshots (below), commit all of it.

### UI size

The canvas is 1280x720 on every platform, scaled by the display hardware
to the output; on SigmaStar it cannot be larger (the fbdev buffer is set
when the module loads). So the UI does not grow its canvas: it shrinks
itself in it. `display.ui_scale` (100, 90, 80 or 70 %; another number is
taken as the nearest; default 80, the owners having found 100 % 15 to 25 %
too large over the video) is the share of their full size that the UI's
pixel sizes take:

- `src/ui/ui_scale.h`: `ui_scale_pct` and `UI_PX(v)`, `v` pixels at 100 %
  at the UI's size (rounded; `LV_PCT` and `LV_SIZE_CONTENT` pass through).
  Every size in the pages goes through it, and `theme_tokens.h` writes the
  spaces, radii and sizes as `UI_PX(value)`.
- Fonts: the four theme sizes are the Montserrat sizes `theme.json` gives
  for each scale (`font_scaled`): 14/16/20/24 at 100 %, 12/14/18/22 at 90,
  12/12/16/20 at 80, 10/12/14/16 at 70 (Montserrat 10 to 24 compiled in,
`src/ui/fonts/vg_font_<px>.c`, with Latin, Cyrillic and a Chinese
fallback: "Other scripts on the screen").
- Icons: rendered again at each size from the same SVGs (`gen-icons.py`),
  picked by `ui_icon_at` (in `ui_icon`), so they stay sharp.
- LVGL's own widgets (switch, drop-down list, slider) follow through the
  display's DPI, which `ui_theme_init` sets to the scale.
- Not scaled: the canvas, the live view's tiles and their colour-key holes
  (the video always fills the screen; only what is drawn over it shrinks:
  names, clock, icons, toolbar, chips, the navigation bar, menus and
  popups), one-pixel lines and borders, the keyboard focus ring
  (`theme.json`'s `unscaled`) and the pointer.
- The pages that were laid out from 1280x720 give the freed space to their
  content: PLAYBACK's picture grows, tables widen their flexible column,
  lists grow; the main menu's cards keep their size and sit in the middle.

Every object holds its sizes in pixels, so a new size rebuilds the UI
(`ui_app_rescale`): the pages close, the live view is made again with the
styles at the new size, and the Display page that asked comes back. A
change through the API or the web interface waits until nothing is open
over the live view, so no unsaved page is lost. The web interface does
not scale (`web/theme.css` keeps the 100 % values).

To look at the four sizes: `scripts/screenshots.sh build OUT PCT`, or
`test_ui --shots OUT --scale PCT --lint`, which also lists per screenshot
what is cut off or drawn over other text (the 100 % list is the baseline:
some are meant). `ui_screens`' references are at the default, 80 %.

No interface asks for a word typed to confirm anything (a disk's name,
RESET): typing on the on-screen keyboard is no confirmation. What cannot
be undone is a warning saying what is lost and a red button, with Cancel
focused (`ui_confirm_danger`, or a red-framed panel in the page; in the
web interface `VG.ask`); the API's own `confirm` fields stay, filled by
the interfaces. `ui_no_typed_confirm` (`tests/no_typed_confirm.py`)
fails a "Type ... to confirm" or a `prompt()` in either.

Every screenshot, in `ui_screens` and in `--shots` (`ui_screenshots` at
80 %, `ui_screenshots_70`, `_90`, `_100`), fails when two controls
(buttons, fields, drop-downs, switches, anything clickable) overlap or
are closer than `VG_SPACE_XS`, when a text comes that close to a control
(a line of text just over a row of buttons), when a text outside a
table's rows comes within `VG_SPACE_XS` of a ruled line (a note squeezed
under a table's header or over a `ui_set_row`'s rule: `ui_set_empty` and
`ui_set_row`'s margin after a note keep them off), or when a text lies over a
control or another text it is not part of; each finding is a `GAP` line naming
both and where they are. What is meant is not counted: a popup over the
page, the navbar or the PTZ panel over the video, a split's tiles edge
to edge, a list's rows (their texts against each other's rules), a text
scrolled half under a bar, an open drop-down's list, a tile's text on its
picture. Rows of controls
put straight into a section (not `ui_set_row`) need the section's own
row gap: its column has none.

### Icons

The main menu's icons are [Tabler Icons](https://tabler.io/icons) (MIT,
`src/ui/icons/LICENSE`; the SVGs are in `src/ui/icons/`, from release
3.50.0). `scripts/gen-icons.py` renders each at the size it is shown at
(96 px on the cards, 28 px in the management row and the top bar; and at
90, 80 and 70 % of that for the [UI size](#ui-size)) into
`src/ui/icons.c` and `icons.h` as LVGL **A8** images: alpha only, one byte
a pixel, coloured when drawn with `image_recolor` from the tokens
(`icon_playback`, `icon_ai`, ... for the cards). That is a quarter of
ARGB8888: six 96 px and five 28 px icons take 59 KB. Rendering uses
librsvg and cairo through ctypes (no Python packages); the generated files
are committed and record a hash of each source and of the parameters, so
the `ui_icons` test (`gen-icons.py --check`) needs neither library. To add
an icon: put its SVG in `src/ui/icons/`, add a line to the script's
`ICONS`, run it, commit all three.

Everything drawn over a video tile is opaque and has no shadow: on a
colour-keyed layer (HiSilicon hifb, SigmaStar GOP) a half-transparent pixel
is a blend with the key colour and shows as a pink fringe. For the same reason the chips over the video are square (a
rounded corner's soft edge is such a blend), and the round page arrows and
the "+" of an empty channel stand on a disc with hard edges (`ui_disc`:
every pixel opaque or not drawn, like the mouse pointer).

**Text straight on the video** (a tile's name and its state) has no chip:
`ui_outlined` draws it in a hard-edged version of the font (`ui_hard_font`:
the Montserrat glyphs with their anti-aliasing cut at a little under half,
every pixel opaque or not drawn) with a one-pixel black outline made of the
same glyphs drawn eight times around it. Nothing is blended, so nothing
fringes, and the outline keeps it readable on a bright or a dark picture.
The other way out, per-pixel alpha on the UI plane instead of the colour
key, was looked at: SigmaStar's GOP has it (`MI_FB_GlobalAlpha_t` with
`bAlphaChannel` in `sstarFb.h`, `FBIOSET_GLOBAL_ALPHA`), but the
emulator's GOP composites the plane opaque with only the key, so it could
not be checked there, and the HiSilicon boards would still key. Text on a
chip (menus, or a clock, name or icons with the `box` background) keeps its
smoothing: its edges lie on the chip. The icons over the video get the same
treatment as the text (`ui_osd_icon`: a hard-edged copy of the A8 icon,
outlined by drawing it eight times in black).

The screenshot target (below) shows it over a made-up picture
(`live-16-text-over-video.png`): with `--shots` the tests' screens use the
boards' magenta key and put a picture where it is, as the video layer
would, so a blended pixel would show as magenta there.

## Input

`src/app/input_evdev.c` reads every `/dev/input/event*` that is a pointer
or a keyboard. A mouse (relative X/Y and a left button) or a touch screen
or tablet (absolute X/Y) moves the one LVGL pointer; a keyboard (a device
with letter keys and Enter) types into the one LVGL keypad. Several of
each work at once. The directory is scanned again every 2 s, so a mouse or
a keyboard plugged in later works (the boards have no udev). The left
button clicks; the **right button** calls `ui_app_back`.

LVGL's own evdev driver (`LV_USE_EVDEV`) is not used: it opens one device
and reports only `BTN_MOUSE`/`BTN_TOUCH`, so the right button and the keys
would be lost. Button changes are queued, so a click shorter than LVGL's
input poll (16 ms) still counts. A key's release is not LVGL's to see (each
press reaches it as a press and a release), but it goes to a hook
(`key_up`, `ui_app_key_up`), so the PTZ panel stops what a key held
moving. The reader is in `src/app` rather than
`src/core` (it needs Linux headers, which the core must not depend on) or
`src/ui` (LVGL only); it is plain Linux, so every platform with a display
uses it.

The pointer (`ui_cursor.c`, an arrow with only opaque and fully
transparent pixels) is shown while a pointer device is present. Where the
platform has a cursor plane (`hal_ui_cursor_create`; SigmaStar's GOP 0,
fbdev.ko's hardware cursor), the display draws it: a thread of the reader's
own wakes on each mouse event and hands the new position to the platform,
which moves the plane at the next frame, without LVGL redrawing anything.
So the pointer follows the mouse at the output's refresh rate (60 or 50
Hz) even while the UI is busy drawing a page; LVGL's pointer reads the same
position, under a lock, for clicks and hovering. Elsewhere LVGL draws it,
moving it at its frame rate: LVGL draws and polls the input every 16 ms
(`LV_DEF_REFR_PERIOD`), redrawing only the arrow's old and new places, and
the UI loop sleeps no longer than until LVGL's next timer.

**The zero channel** (`docs/api.md`, Zero channel) is this screen in a
browser at `http://<recorder>/`, for users with the `remote` permission.
Each viewer plugs one more absolute pointer and keyboard into this reader:
pipes (`input_evdev_attach`, `input_evdev_attach_keyboard`) that the web
server's threads write evdev events into (`src/app/kvm.c`), taken on the
LVGL thread. Its mouse, wheel, right button and keys are therefore those
of a USB mouse and keyboard, through the same code, and the monitor shows
its pointer. When a viewer goes, its pipes end and the reader lets go of
any button or modifier it held, as for a device unplugged. The pictures
are LVGL's own flushes (`LV_EVENT_FLUSH_START`) over the platform's
video; with a cursor plane the pointer is not among them (the browser shows
its own).

### Keyboard

**Layout.** Keys are translated in the reader with a US layout: Shift,
Caps Lock (letters only) and Num Lock (on at start: the keypad types
digits; off, its keys are arrows, Home, End, Page Up/Down and Delete), and
the keyboards' Caps Lock and Num Lock lights follow. There is no XKB: a
keyboard with another layout types the US characters of its keys.
Autorepeat is the kernel's (the repeats it reports for a key held down).
Each key reaches LVGL as a press and a release, so a held key never blocks
another keyboard; unplugging a keyboard drops its held Shift or Ctrl.

**Focus.** Every screen and popup has an `lv_group`: the live view (the
tile grid, then the navigation bar), each page (Back, the page's content
in reading order, then its actions such as Cancel and Save), the context
menu, a question, the help. Grids and lists are LVGL `gridnav`
containers: the arrows move between the tiles of the live view and of the
main menu, the rows of the camera list and the items of a menu. Tab and
Shift+Tab go through everything; Enter activates. The focused item has a
white ring (`focus` token): around a button or a field, and inside the
edge of a video tile or a list row, drawn on the UI layer over the
outermost pixels of the video rather than filling the hole.

![Keyboard focus on a tile](../tests/ui/focus.png)

**Mouse and keyboard together.** The focus is shown from the first key
until the last keyboard is unplugged; a mouse-only user never sees it.
The mouse's hover highlight and the keyboard's ring are separate states
and can be on two different things; clicking a tile or a field also moves
the keyboard's focus there, so Enter after a click means what was clicked.
The pointer stays as it is. Once the keyboard is in use, a text field no
longer opens the on-screen keyboard: type into it.

**Shortcuts** (F1 or `?` shows them on the screen):

| Where | Key | Does |
|---|---|---|
| live view | arrows | select a camera |
| | Enter | the selected camera full screen; again: back to the layout before |
| | `1`, `4`, `8`, `9`, `0` | 1, 4, 8, 9 or 16 windows, with the selected camera in view (up to what the platform shows) |
| | PgUp / PgDn, `[` / `]` | previous / next page |
| | `M`, F2 | main menu |
| | `S`, F12 | a snapshot of the selected camera (or the one full screen), kept; its tile's snapshot button lights up (red: none) |
| | `Q` | quick playback of the selected camera in its tile, its seekbar focused; again: live ([quick playback](#quick-playback)) |
| | Tab | (quick playback) to its seekbar: Left/Right 10 s (Shift: 1 min), Space pause, Home its start, End live, Esc back |
| | `A` | the selected camera's sound, and off again (where the board plays sound) |
| | `T` | the camera full screen: talk to it until `T` again (where the recorder has an audio input); `Esc` stops |
| | Menu key, Shift+F10 | context menu of the selected camera; Right (or Enter) on Split opens it, Left or Esc closes it |
| | Tab | to the navigation bar (it comes up while it has the focus) |
| | `P` | PTZ of the selected camera |
| | `+` (or `=`) / `-` | zoom the selected camera's picture in / out about its middle ([digital zoom](#digital-zoom)) |
| | Esc | close a menu or popup; from the navigation bar back to the tiles; drop a zoom's rectangle, else the selected camera back to 1x |
| PTZ | arrows, `+` / `-` | move, zoom, while held (two arrows: a diagonal) |
| | PgUp / PgDn | focus far / near, while held |
| | `1` .. `9`, `0` | preset 1 to 9, 10 |
| | Home | the home position |
| | Esc | close (the camera stops) |
| everywhere | Tab / Shift+Tab | next / previous item |
| | arrows | move between items (in a text field Left/Right move the cursor) |
| | Enter, Space | activate a button, turn a switch on or off |
| | Esc | back, as the right button; closes a popup first |
| | F1, `?` | help |
| | F9 | acknowledge every alarm (the buzzer stops) |
| forms | typing | goes into the focused text field |
| | Enter in a text field | next field (after the last: Save) |
| | Up / Down on a number | +1 / -1 |
| | arrows on a drop-down | previous / next value; Enter opens the list |
| | Ctrl+S | Save |
| | Esc with unsaved changes | asks first (Cancel is focused: Enter keeps the page) |
| Channels: devices | arrows, Enter or Space | move, check the device |
| | V | preview the device |
| Channels: channels | arrows, Enter or Space | move, check the channel |
| | E | edit the camera in Manual add's window (an empty channel: add one) |
| | Delete | delete the channel's camera (asks first) |
| | A, + | an empty channel: the device checked above, else Manual add for it |
| | D | the camera's link (Diag) |
| | S | the camera's own settings (Camera) |
| | U, J | move the camera up, down a channel (Order) |

![Keyboard shortcuts](../tests/ui/help.png)

## Running and testing without a board

`test_ui` (built in every host build, run by `ctest`) is the UI without
hardware: LVGL renders into memory, pipes stand in for the mouse and the
keyboards and go through the real evdev reader, settings go through the real configuration
store (a file in the build directory), and only the channels, events and
clock are fakes. It walks through the screens with the mouse, checks the
widget states (tile texts, the navigation bar showing and hiding, the
context menu, its Split submenu opening under a resting pointer (and not
for a pointer sweeping past, kept on a diagonal way into it), full screen
and back with the rectangles handed to the
platform, a validation error with nothing saved, a change saved and in
force, the camera password kept) and writes a screenshot of each step.
Then it does it again with the keyboard: moving the selection over the
tiles, full screen with Enter, `1`, `4`, the pages, the navigation bar and
the context menu, the help, the main menu by the arrows, typing into a
field (with a held key's repeats, Shift and Caps Lock), Enter to the next
field, a number stepped by the arrows, Ctrl+S saved and in force, Esc
asking before it discards, the camera list's rows, a switch, a drop-down,
and a keyboard unplugged with Shift held. The PTZ panel, over a fake that
records each command: opened from the context menu on the camera
clicked (full screen, the grid back on close), a move held on the
picture (its direction and speed, repeated, stopped on release and when
the pointer reaches the panel), the wheel, the pad and lens buttons held
and slid off, arrows held, together and with the release never told, +,
-, PgUp, digits and Home, presets stored, named, renamed, deleted and
gone to, a tour, Esc and the right button stopping what moves, a camera
without PTZ, one still being asked, a lens without pan and tilt, and the
login it asks for. UTC Control and Color, over a fake analog CAM2: the
items only for it, below PTZ; Menu, a key held (one step), Set, a command
the protocol lacks said, M and a preset; a slider moved and tried, saved
on Esc, Default saved on the right button.

`tests/ui_compare.py` compares those with the references in `tests/ui/*.png`
(a pixel differs when a channel is off by more than 24; at most 0.3 % may
differ) and writes a `.diff.ppm` for a screen that does not match. After an
intended change to the look:

```sh
cmake --build build && (cd build && UPDATE=1 ctest -R ui_screens)
git add tests/ui
```

**Every screen, to look at.** `scripts/screenshots.sh BUILD [OUT]` (or
`cmake --build build --target screenshots`, into `build/screenshots/`)
writes a PNG of every screen and menu state with made-up but realistic
cameras (named, recording, one with motion, one connecting, one failing;
16 channels faked for the larger layouts): `live-2x2.png`,
`live-1x1.png`, `live-8.png`, `live-9.png`, `live-16.png`,
`live-navbar.png`, `live-overlays.png`, `live-focus.png`,
`context-menu.png`, `context-split.png`, `context-split-16.png`,
`menu-p1.png`, `menu-focus.png`, `not-available.png`, `cameras.png`,
`confirm-discard.png`,
the settings screens (`network-*.png`, `storage-*.png`, `system-*.png`,
`account-*.png`, `settings-discard.png`: every sub-page, the Ethernet
question and error, the format panel, a painted schedule, a custom time
zone, the user editor),
`record.png`, `record-focus.png`, `validation-error.png`, `network.png`,
`display.png`, `system.png`, `help-f1.png`, and since then the page
arrows (`live-page-arrow-next.png`, `-prev`), every tile state and the
empty slots' "+" (`live-16.png`), `live-empty-plus-hover.png`,
`channels-from-plus.png`, the Channel info page (`channel-info.png`,
`channel-info-16.png`), the Logs screen (`logs-alarms.png`,
`logs-alarms-page2.png`, `logs-operations.png`, `logs-system.png`) and the on-screen keyboard (`osk-letters.png`,
`osk-shifted.png`, `osk-symbols.png`, `osk-above.png`), the text over a
picture (`live-16-text-over-video.png`), Exit (`context-menu-exit.png`,
`exit-chooser.png`, `reboot-confirm.png`, `shutdown-confirm.png`), the
login (`login.png`, `login-keyboard.png`), the firmware upgrade
(`operation-upgrade*.png`: the page, online, the questions, a download,
the upgrade's screen, refused, done, a board not in the index), the
configuration (`config-export.png`, `config-import.png`,
`config-reset.png`) and the PTZ panel (`ptz-panel.png`, `ptz-moving.png`,
`ptz-new-preset.png`, `ptz-delete-preset.png`, `ptz-lens-only.png`,
`ptz-none.png`, over a fake camera that records what it is asked). They are for people reviewing
a change to the UI, not committed: run it after changing a screen or a
menu and look at the set. The `ui_screenshots` tests only check that the
walk still gets through every screen, at each UI size, with nothing
over or against anything else (above); the references above guard the
look.

The screenshots on this page are those references. No display, SDL or GPU
is needed, so this runs in CI. There is no interactive desktop simulator
yet: an LVGL SDL window (`hal_ui` for the generic platform) is the
natural next step.

On a board, `vigild` logs each input device it finds
(`input: <device> (<name>): mouse`, `... keyboard`) and when one goes
away.
