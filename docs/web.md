# The web interface

`http://<recorder>/` (port 80, `web.listen`) is the recorder in a browser:
the live view, the settings, and the zero channel (the monitor's own
screen with its mouse and keyboard), each user with what the group's
permissions allow. It is `vigild`'s second web server (`src/api/web.c`),
beside the HTTP API (`api.listen`, port 8080), and it works with the API's
port turned off.

The pages are plain HTML, CSS and JavaScript (ES2017) in `src/api/web/`:
no framework, no npm, no bundler, nothing to build but what CMake already
does. They are built into `vigild` (`cmake/embed.cmake`), gzip-compressed at
build time when the build host has `gzip`, each with an ETag; nothing is
read from the filesystem at run time. They look like the on-screen UI:
the colours, sizes and times are its design tokens (`web/theme.css`,
generated from `src/ui/theme.json` by `scripts/gen-theme.py`), the icons
its Tabler icons (`src/ui/icons/`). They work at a phone's width.

| File | |
|---|---|
| `index.html` | The frame: the bar, the navigation, the page. |
| `app.js` | Routes, the API client, the status and events, the page registry, placeholders. |
| `app.css` | Styles over `theme.css`. |
| `live.js` | The live view, with snapshots, PTZ, sound and talk. |
| `talk-worklet.js` | The microphone's AudioWorklet for talk (20 ms blocks of 16-bit PCM). |
| `playback.js` | Playback. |
| `logs.js` | The logs. |
| `settings.js` | The settings: the screens and their frame, the schema forms, the helpers the pages share (`VG.set`), Display. |
| `storage.js` | Storage's pages (Disk Groups is `groups.js`). |
| `network.js` | Network's pages. |
| `system.js` | System's, Operation's and Account's pages. |
| `kvm.js`, `kvm.html` | The zero channel: the Console page, and `/console` on its own. |
| `login.html`, `login.js` | The login form (sent as it is: vigild puts its message in), and its few texts in the other languages. |
| `logo.svg` | OpenIPC's mark: the login form's, the bar's (before NVR or DVR and the host name) and, through `scripts/gen-icons.py`, the screen's main menu's. |

Size: about 32 KB gzip-compressed in all (app.js 6, live.js 5, settings.js
13, kvm.js 4, the styles 4). With the server code (`web.c`, `web_live.c`)
the stripped `vigild` for SigmaStar grows by 56 KiB (1,412,724 to
1,470,076 bytes); the pages, already compressed, take as much in the
squashfs image.

## Who gets in

Logging in is always required (`POST /login`, a form), whatever `api.auth`
says: vigil's users and the system account, checked as the API checks
them, failures counted with the API's (five in a row from one address lock
it out for a doubling time). A login is a session cookie (`HttpOnly`,
`SameSite=Strict`, 12 hours at most), ended by `POST /logout`, or when the
contents of the shadow or users file change (a password changed, a user
disabled or moved to another group). With "Stay signed in" it lasts 30
days and holds across restarts and firmware updates (`vigil.sessions`
beside the key, a hash of each token). The cookie is named after the port
the browser asked (`vigil_zc_8080`; `vigil_zc` without one), so recorders
behind one address do not sign each other's browsers out. The form keeps
the last name and choice in the browser, never the password. Each account's first login after its password was set
writes its sealed copy into the users file ([security.md](security.md)),
which also ends the other sessions open then: they log in again once.

The pages may not be framed, run no inline script (`Content-Security-Policy`),
and every request that changes something must come from this host's page
(`Origin`) **and** carry the header `X-Vigil-Request`: a page of another
site cannot add a header without a CORS preflight, which this server never
grants, and the cookie is `SameSite=Strict` besides. The WebSockets check
`Origin` too. Like the API, it has no TLS: on an untrusted network, put a
TLS proxy or an SSH tunnel in front (which talking to a camera from the
browser needs anyway: [Talk](#talk)).

## The API behind the pages

`/api/v1/...` on this port is the API itself (`api_mount`): the same
handlers, run as the session's user, so the permissions are those of the
API's one table (`src/api/api_perm.c`) and nothing is decided twice. A
viewer's group with `live` alone sees the live view and the status; a
`PUT` of a section it may not change is `403 {"error": "permission
denied", "needs": "storage"}`, as on port 8080. Without a session the
answer is `401` without a Basic challenge (no browser login dialog). The
status WebSocket (`/api/v1/ws`, [api.md](api.md)) is the API's too, shared
with port 8080 (six clients at most, both ports together), and closes when
the session ends.

What a channel can do comes with the status (`channels[].kind` and
`caps`, [api.md](api.md#mode)): `VG.lacks(cam, cap)` says why a channel
lacks a capability ("CAM2: analog input, no talk"), `VG.chanOptions` makes a
channel `<select>` with those channels disabled and the reason as their
title. The live view offers no talk button and no PTZ panel on an analog
input; the Channels page lists one by its detected format ("1080P (AHD)") or "No signal", set by the Mode.

| Path | |
|---|---|
| `GET /` | The web interface; without a session `302` to `/login`. |
| `GET /login`, `POST /login` | The login form; `303` to `/` with the cookie, or the form again with `401`, `403` (posted from another site), `429` (locked out). |
| `POST /logout` | `303` to `/login`, the cookie cleared. |
| `GET /session` | `{"user", "permissions": [...], "console": true, "formats": {"date", "time"}}`, or `401`. |
| `GET /app.js`, `/app.css`, ... | The pages' files: `Content-Encoding: gzip` (`406` for a client that takes no gzip), `ETag`, `Cache-Control: no-cache` (a `304` when unchanged). |
| `GET /console` | The zero channel alone in a page (`remote`). |
| `/api/v1/...` | The API as the session's user. |
| WebSocket `/api/v1/ws` | The API's status, events and configuration messages (`live`). |
| WebSocket `/live` | The live video (`live`), below. |
| WebSocket `/ws` | The zero channel (`remote`, [api.md](api.md#zero-channel)). |

## Pages and routes

The address's fragment is the route: `#/<page>/<args>`.

The pages follow the on-screen UI's menus and look ([ui.md](ui.md)): the
bar at the top has Menu, Live, Playback, Alarm log (as
Operation > Logs shows it) and Console (the recorder's clock, the user and Exit
at its right: Exit asks as the screen's does, Logout, and Reboot and
Shutdown for a user with `system`); a login lands on Live (on the first page the user may open
when Live is not one); the menu
(`#/menu`) is the screen's, six cards (Playback, AI, Events, Operation,
Backup, Display) and MANAGEMENT's Camera, Network, Storage, System and
Account, each a link. A settings screen is drawn as the recorder draws
it: a header with Back (to the main menu), where this is ("Storage >
Basic") and, at its right, the page's Cancel and Save; the screen's
sub-pages down the left with their icons; the page in panels of rows,
a label at the left, the control with its help under it, a number
between - and + with its range. What the screen does only with a mouse
on a television stays the browser's: text is typed in the fields (no
on-screen keyboard), a page scrolls, every page is an address (the
browser's Back works), and on a phone the left column is a row of tabs
and Save sticks to the bottom of the page.

| Route | Page | Needs |
|---|---|---|
| `#/live` | Live view | `live` |
| `#/menu` | The main menu | |
| `#/playback` | Playback | `playback` |
| `#/ai` | AI: opens `#/settings/ai/events` | `playback` |
| `#/backup` | Backup: opens `#/settings/backup/search` | `backup` |
| `#/alarm` | Events: opens `#/settings/alarm/live` | `live` |
| `#/settings/<screen>/<sub-page>` | A settings screen | each sub-page its own |
| `#/console` | The zero channel | `remote`, and a screen on this platform |

The routes before the pages followed the screen's menus (`#/logs/...`,
`#/settings/recording/record`, `#/settings/channels/cameras`,
`#/settings/accounts/...`, `#/settings/system/mode`, ...) still open the
page, replaced in the history by its route now.

Settings' screens and sub-pages are the on-screen UI's, the same pages in
its order, with its names, its sections and its functions; the web has
none of its own (only the bar above is the web's), and a page the screen
merges is merged here (System > General holds the host name, language
and formats, time, NTP and the login's timeout; Zero channel the web's
pictures and the stream; Users the system account's password). The
routes of pages the screen does not have open where their settings went
(`network/rtsp`, `onvif`, `netip`: Ports; `system/web`: Zero channel;
`system/ui`: General; `display/live`: OSD; `account/password`: Users;
`operation/power`: Status, reboot and shutdown being Exit's):

| Screen | Sub-pages |
|---|---|
| `camera` (Channels) | `channels` (`channels.js`), the screen's Channels page: Search (the protocols asked, Search and Stop, Add: the devices checked, each on the next empty channel; Change IP... for one device checked, Mass change of addresses for several, Preview then Apply; Auto add all, each in a window; Set password, `POST /api/v1/discovery/password`; Select all, Show All, Not added, Added; Add with user and password; Search settings, the `discovery` section; the devices found (the screen's columns: address, port, MAC, Vendor, Model, Hostname, protocols, Status with "CH03" for a device on a channel), a column a click sorts by, a device that did not answer the last search dimmed, each with Preview, its picture with that login, `/api/v1/discovery/preview`, and Add to..., the empty channels), Channels (the cameras' bandwidth against the chip's rating, amber from 80 %, red over it; Clear, Delete the channels checked, asked first; Title, every channel's name and, read from each live camera, its own title, written to it on Save; Reorder, every channel's camera trading places with another's, dragged onto it or clicked and then the other, an analog input staying, `POST /api/v1/channels/order`; each channel: a check box, the address, edit, delete or + (the Manual add window, a field per line, no hints: protocol, address, port, user, password, kept as the stored one while `***` whatever else changed (a new address too), device channel, transport, RTSP's Template (the makers' default paths, as the screen's) and the paths, channel (adding only), name, Time sync (`cameras[].time_sync`), Events from (`events`) and Snapshot source (`snapshot_source`; a NETIP camera added gets Recorder), these three not for an RTMP server's or HLS stream, HTTP port (`snapshot_port`) for Hikvision alone, and, editing, Enable; an analog input shows its name and Enable alone; Test, `POST /api/v1/devices/test`; Save, `assign` or `edit`), protocol, state, name, Diag, the link probed, `/api/v1/channels/<n>/diag`, Camera, its own settings, Order, Enable); never a camera's user or password. IPC Settings, a window over the page, as the screen's (`VG.camset`; `#/camset/<n>/<encode | light | image | osd | masks | roi | detection | maintenance | info>` opens it over Channels): the camera chosen in its header, the same sub-pages, each built from what the camera offers (one "Turned 180 degrees" switch for a camera that turns its picture, `mirror_and_flip_together`), read once for all of them (what was last read is shown at once), Read again, All channels on Encode and Light (every camera a row, a choice in the first row to all of them, `allChannels`), Save, only what was changed sent, the screen's words for what the write came to (`/api/v1/channels/<n>/camera`), the camera's log, updates, reboot and versions (`.../camera/log`, `/update`, `/reboot`, `/defaults`, `/info`), Privacy masks and ROI, rectangles dragged on its picture; Detection, the camera's own detection (the kinds it detects each on or off with its sensitivity, and on its picture the motion cells (All, None, Invert), lines (New line, Delete, the direction that counts) and fields (New field, Finish, Delete), dragged; Read again; Save asked, written to the camera and read back, `/api/v1/channels/<n>/detection`; an analog input has none); the old `#/settings/ai/detection` lands on CAM1's |
| `network` | `ethernet` (every interface in one tree, `GET /api/v1/network/interfaces` and `/network/aliases`, looked at every 5 s: the wired ports, each with its aliases and its VLANs, Wi-Fi's and LTE's, whose form is a button to their pages; under it the chosen row's settings, DHCP's lease shown greyed while it is on and left in the fields when it goes off, the speeds the port has, MTU, MAC, VNIC; Add VLAN, Add alias (Add and Cancel under their fields, Enter adds), Remove asked first; Save on a port asks how: Apply, undone unless the recorder is opened at its new address, Apply without checking, or Cancel; then a window has a link to the new address, whose token keeps the change, and after Apply the seconds left until it is undone, `pending.seconds`; while the old address still answers it says how it ended), `wifi` (the adapter, its driver and firmware profile, the warnings; Status; the network to join with Scan, `GET /api/v1/network/wifi/scan`, the networks found to pick), `lte` after Wi-Fi (each USB modem, its driver and firmware profile, Use this profile, the interface), `ports` (the screen's order, Web server, HTTP API, ONVIF, RTSP, NETIP, a line under one that does not listen or whose move failed, looked at every second, `GET /api/v1/network/ports`; disabled without the permission its section needs; two on one port refused; saved one by one so that a port another frees can be taken; this page's own last, the page reloaded there), `ddns`, `upnp`, `smtp`, `telegram` (no curl said; Update now, Send test mail, Send test message refused while the form has unsaved changes), `hooks` (Webhooks: a row a hook with its URL and last request, Edit in a form under the list, Test, Remove asked first, Add webhook), `alarm` (Alarm center), `qos` (as the screen's: QoS type, Off showing no classes, Standard its numbers greyed, Custom editable, each with its DSCP name; only Custom's saved), `lldp` (the form, the interfaces announced on and the neighbours heard, every 2 s), `p2p` (the Camex networks with their clients' state and restarts, client ID and mesh peers; Add, Edit, Remove; the window without `options`) |
| `storage` | `basic` (`record`: the screen's fields, When the disk is full, Block size, its drop-down and the minutes or MB its choice takes in one row, Event images; the rest is the file's and the API's), `schedule` (as the screen's: every channel and All after them, the Record and Snapshot tabs, each day a row per kind of event, Continuous, Motion, Alarm, AI, POS, with a dot of its colour, drawn and erased with a click or a drag; Copy the day picked (the day last painted) to all days, Always and Clear on the kind picked or all events; the pre/post seconds on Record, the picture interval on Snapshot), `recmode` (Record Mode: a table, a column per channel and All, radio buttons Auto, Manual, Stop for the main and the sub stream and On, Off for snapshots: `cameras[].record_main`, `record_sub`, `snapshots`, an empty slot made for a channel without a camera), `disks` (Disk Manager, as the screen's: a row a disk, one partition over the whole disk being the disk, then the mounted shares and the targets recorded onto that are not connected; Disk with what it is, Capacity (a link to the target's size limit, `record_targets[].size_gb`), Used, Mode (Record, Read only, Not used: `record_targets`, `record.path` taken in first as the screen does), Group, State, Health (the disk's SMART as last read, `GET /api/v1/disks`'s `health`, a link to it in Disk Maintenance); Format (asked in the page with the filesystem, a warning and a red button, never a name typed), Mount, Unmount where the screen offers them, as jobs; a line of video's span under a row recorded onto; another recorder's disk (`/record/status`'s `foreign`) as the screen's: state *playback only*, the line naming its host with Take over, asked in the screen's words (`VG.ask`, a red button, Cancel focused), `POST /api/v1/record/takeover?target=`; a running scan's line; the screen's note; under the list the estimated depth, `GET /api/v1/record/depth`), `raid` after it (as the screen's: the arrays with their state, rebuild progress and members, Replace disk and Delete asked first; New array, its level and the free disks ticked, what they give said before Create), `groups` (Disk Groups, `groups.js`, as the screen's: the groups named, added, deleted with a warning and a red button; each disk's and share's group and size limit; a table of every channel the platform has with its Main stream, Sub-stream, Snapshots and Copy groups), `quota` (Disk Quota, as the screen's: the quotas with their channels and limits, Edit opening one (its channel buttons, a channel lit leaving its other quota; the main and sub-streams' size and days), Done, Cancel, Remove asked first; Save writes the page), `maintenance` (Disk Maintenance, as the screen's, a disk then SMART (the verdict and why, model, type, interface, temperature, SMART status, the short and extended self-tests with their minutes, Abort, the attributes with their notes, the self-test log; read again while a test runs) and Surface scan (Mode Read, Verify, Write, Block, Start and End LBA, Read back and compare, Start, Pause or Resume, Stop; Write asked with the disk named, Erase and test; a disk recorded onto asked Pause recording or Keep recording; the sector map, the counts per latency class, the bad blocks; `/api/v1/storage/scan`); it opens on a running scan, or on the disk of `#/settings/storage/maintenance/<disk>`), `nas` (Network Storage: the shares with their state; Add, Edit with Test, Remove; what this system cannot mount; each type's fields only (mount options for NFS), Anonymous greying the user and password; an FTP share's Upload video and Upload snapshots as the screen's) |
| `system` | `general` (as the screen's sections: Device, Language and formats, Date and time with the time zone, NTP with Sync now, Log in), `api` (HTTP API), `zero` (Zero channel: the web's pictures, its port being on Ports, and the video stream, with the stream's state) |
| `account` | `users` (Add user and System account password above the list, each opening its form), `groups` (a permission per column) |
| `operation` | `status` (the screen's tiles, CPU, Memory, Cameras, Decoders, Network, Disks, Network shares, Recording, Alarms, System, with their graphs, every 2 s from `GET /api/v1/system/stats`), `bitrate` (every channel's main and sub resolution, state and bitrate, the total; Channel info, the screen's second table), `firmware` (Upgrade, as the screen's: the firmware that runs, Online with Check online and a version, From a USB stick or disk, a file from this computer, After the upgrade; it stops at ready and asks, then the steps while the flash is written, the page waiting for the recorder to answer again), `maintenance` (the scheduled reboot's and the watchdog's settings), `mode` (the recorder's channel mode as on the screen's Operation > Mode: an NVR's channel counts or a DVR's table, a row chosen says what it does through a `dry_run`, then a red Apply; an NVR that trades its decoders for analytics: no Now section (the drop-downs and the row chosen are what is in force; a trade saved waiting for the reboot says so in one line), Decoding with Max Resolution, Local display and Playback (a number) with Sub-stream playback read only beside it, each change asking `GET /api/v1/system/mode?max_res=&display=&playback=` again, the rows' analytics (no Analysed column: the row chosen's reasons say how many cameras are analysed), the warning and Apply; [api.md](api.md#mode)), `export`, `import` (with a check first), `reset` (Factory reset; these three need `system` and `users`), `logs/<system \| alarms \| operations>` (below). |
| `alarm` | Events (`alarm.js`), as the screen's: `live` (Live alarms: Acknowledge all and the summary, Now with each alarm's OK, Recent; `GET /api/v1/alarms`, `POST /api/v1/alarms/ack`; the screen's Notifications are its own viewer's and stay there), `camera` (Camera events: Camera, a drop-down of every channel, the IP cameras and the analog inputs under their headings where there are both, those without a camera dimmed, and Copy to...; a row per event the camera sends (Plate and Listed plate among them), over them what the camera says it reports (`GET /api/v1/alarms/caps`) with Ask again, with its switch (arms its actions) and, while on, its Schedule and Actions fields, an event it cannot have greyed with the reason; Motion, Line crossing and Intrusion with Area ›, the camera's Detection in its camera form (`#/camset/<n>/detection`); Schedule opens its editor in place of the rows: Always, Night 22-06, Day 06-22, Custom with Armed, Off and Copy the day to all days over the week; Actions opens today's: Until acknowledged, Cooldown; What it does, Show full screen, Message, Buzzer, Record, Also record cameras, Snapshot, Mail, Telegram, Alarm center, Alarm output, Camera's alarm output, FTP upload, Tour cameras, Webhook, PTZ camera and preset with its presets listed; both Cancel and OK; Copy to... a window with an All check box over a box per channel; Save writes `alarm_rules`, each rule sent with only what is not a default), `recorder` (Recorder events: the same rows for Person, Vehicle, Animal, Face, Plate read, Loitering (with a Stay field whose editor sets Staying at least (s), Who and the Area drawn on the camera's snapshot or the whole picture: `cameras[].loiter_s`, `loiter_kinds`, `loiter_area`), the switch turning the recorder's detection of that kind on, Face and Plate read greyed without their model, in Vehicle's and Animal's Actions their Classes, `cameras[].rec_ignore`; under the rows the camera's Looks and Sensitivity, `cameras[].rec_detect` and `rec_sensitivity`, and what it gets now, then the engine's bar and, where the platform counts it, the analytics' video memory by part, `GET /api/v1/ai/recorder` every second; switching a kind on or off sets Looks as the screen does; Plate models under them as on the screen (`models.js`: Models directory and Apply, `models.path`; Installed with Use and Remove; Check GitHub and Download with the bar and Cancel, a set from master marked `master*`; Face models, the face detector and recognizer with where each is offered, Download and Remove; `/api/v1/ai/models`); on a board without an engine a note only), `system` (System alarms: the recorder's own, the same rows, no camera), `actions` (Test the buzzer, `POST /api/v1/alarms/buzzer_test`; `alarm_actions`; Snapshots, the `snapshot` section). Live alarms and the rules' pages need `live` (the rules are read with it, written with `system`: without it the Schedule and Actions editors open read only, Copy to... refuses), Actions `system`, a source needs `cameras` too, the snapshots `storage` |
| `ai` | AI (`ai.js`), as the screen's, its texts the screen's own: `events` (Event search: Cameras as chips, All and the channels with a camera, an analog input among them (its video loss and the recorder's own detections are its events); Kinds as chips, All, Motion, People (persons and faces), Vehicles (vehicles and plates), Lines, Intrusion, Loitering, Other (video loss, tamper, alarm input, animals and the rest), none chosen being All; When (Last hour, Today, Yesterday, Last 24 hours, Last 7 days and Last 30 days from midnight 6 and 29 days ago, Chosen days: the Heatmap's, `d.mm - d.mm` beside it); on the When line Area, Draw on the picture (one camera only: else "Anywhere (one camera to draw)") opening the camera's snapshot where a drag draws the box, Cancel or OK, then "Area set" and Clear, `area=` of `/api/v1/ai/events`, and Search; "N events, the newest 210 shown"; each event its picture, time, camera, kind with how long or its plate, and recorded, not recorded or alarm log only; a click plays it from `record.pre_s` before, Play too; Download, greyed when not recorded, saves it as an MP4 from `record.pre_s` before to `record.post_s` after (the screen's Back up copies it to a disk); a click on the picture the camera sent opens the viewer: the frame with the target's box drawn on it, the target, Plate, Colour, Confidence, Time, Camera, Object, Detection, Frame, `/api/v1/ai/images/<id>`, Play and Close; what was searched is kept while the page is left), `summary` (Day summary: Camera, every channel with a camera (an analog input's events are the recorder's own detection's), Day (Today, Yesterday, Chosen day), Repeats within (1, 5, 15 minutes, every event); the tiles, 28 a page with ‹ ›, each its picture (the camera's target, else its frame or the snapshot cut around the box by the browser, else `/api/v1/ai/thumb`), time, kind and count or plate; a click plays from `record.pre_s` before; `/api/v1/ai/summary`), `faces` (Face search: as the screen's, and, the web's own since the screen has no file to give, a picture of the face sent instead, `POST /api/v1/ai/faces/search` with the JPEG; without a model why, from `/ai/recorder`), `plates` (Licence plates: Plate, any part, Latin or Cyrillic letters, `?` any one character; Cameras as Event search's; When as Event search's, Today first; "N plates, the newest 210 shown"; each the car and the plate as the camera sent them (three pictures where it sent the plate's own), the plate, time, camera, country, confidence and recorded or not, Play and Download as Event search's), `heatmap` (Heatmap: Camera, Period (Today, Yesterday, Last 7 days, Custom: from and to days), Kind (Motion, People, Vehicles, All); the camera's snapshot in grey with its 32 x 18 cells over it as the screen draws them, a thermal picture (blurred 1-2-1, `sqrt` of each cell's share of the busiest, upsampled bilinearly, deep blue through cyan, green and yellow to orange), as large as the page allows, and under it the scale, 0 to the most seconds; without a recording disk the grey picture and "it needs a recording disk"; a click on a hot spot opens Event search of that camera, period (Chosen days for Custom) and kind in the 3 x 3 cells around it, searched at once, one on nothing says so; `/api/v1/ai/heatmap`), `activity` (Activity, once Statistics, whose `stats` link lands here: Today or Last 24 hours by hour, Last 7 or 30 days by day (the default), Camera, All or one, an analog input among them; the totals Events, People, Vehicles, Motion; the bars of the five series Motion, People (with faces), Vehicles (with plates), Lines and fields, Other (the rest), their legend, the hours every third or the days under them; a row per camera with each series and All; Line crossings by the hour of the day, `hours` of `/api/v1/ai/stats`), `lost` (Lost things, as the screen's: Camera, the recording's picture of a moment (`/api/v1/ai/frame`) where a drag draws the box, the day under it (`/api/v1/record/spans`: recorded, its events, the hours, the changes found in orange) clicked or dragged, the day with ‹ › and the time with -10m .. +10m; beside the picture what to search (After, Before or Around the moment; 1 hour to 30 days, underlined on the day) and Search (off until a box is drawn on a picture), `POST /api/v1/record/lost`, followed every 0.7 s while it runs, Stop in Search's place; the changes surest first, the pictures before and after round the box (`/api/v1/ai/thumb`), Gone, Back or Day/night and the time, in a gap or at night, Play (Playback from 3 s before) and Show; `#/settings/ai/lost/<camera>/<time>` opens it there). A camera's own detection is set in its camera form (`#/camset/<n>/detection`). Seeing needs `playback` |
| `backup` | Backup (`backup.js`), as the screen's BACKUP: `search` (Cameras, All or each; Main stream or Sub-stream; All recordings, Events: any, or a type; the calendar marking the days with video of the cameras chosen, a click a day, a second the range to it; From and To, HH:MM; Search, `GET /api/v1/backup/search`; the spans found, each a file, ticked, all or none by the box in the header, an arrow a row that downloads it alone, the total; Copy to, This computer first: Download, one continuous MP4 per camera of what is ticked, `GET /api/v1/record/export.mp4?ranges=`, or a ZIP with a file per recording, `export.zip`; or the recorder's destinations with their free room and a warning when it does not fit: Files, Fragmented MP4, Gaps kept, removed or a file per span, the largest file; Unmount when done; Back up, `POST /api/v1/backup/jobs`, then Jobs), `timelapse` (a camera's days as one short MP4: the camera, Main stream or Sub-stream, From, To, All day or the hours of each day, Length and Speed, each following the other, what it would be, `GET /api/v1/backup/timelapse`; Copy to, This computer first: Download, `timelapse.mp4`, or a destination: a job. Playback's clock button opens it with the camera and the day shown, or the clip), `jobs` (each backup, newest first: its progress, files, bytes, speed, time left, Cancel; once ended its files, Unmount and Remove). What the search chose stays while the page is open elsewhere |
| `display` | `output` (the screen's sections, rows, helps and option names, not the schema's: Output with In use and Resolution (`GET /api/v1/system/display`: Auto with what it stands for, "Auto (1920 x 1080, 60 Hz)", and the board's modes, `platform.display_modes`, as "1920 x 1080, 60 Hz", and the one saved; one mode or none: the screen's note instead) and Volume (0 while `display.hdmi_mute` is set; a changed volume clears it, as the screen's), the note on scaling, Menus (UI size, 100, 90, 80 or 70 %; UI colours, `display.ui_format`, only where `platform.ui_depth` is not 0, with the screen's note while the one chosen is not in force), Picture (Preset), Margins (overscan) (Top, Bottom, Left, Right) with No margins, TV out (CVBS) (Standard, Margin), each of them and Volume only where the board has it (`platform.display_features`, the screen's caps); a new resolution is tried, not saved (`POST /api/v1/system/display/try`), then "Keep this resolution?": Keep saves it, Undo, Esc, a click outside it, the page closed or 15 s without an answer put the one before back, and vigild does so by itself when the time is up) and `osd` (the screen's Clock: Position, Size, Background, Date and Time, `ui.date_format` and `ui.time_format`; Camera names; Status icons: REC, Alarms, Position, Background; Video; Tiles; one Save, one write per section changed, `display` then `ui`): they change the monitor, not the page |
A sub-page that is one section of `vigil.yaml` is a form built from
`GET /api/v1/schema` (each setting's type, limits, label and help) over
`GET /api/v1/config/<section>`, saved with `PUT`; a refused value is shown
at its field with the API's message (`errors[].path`, e.g.
`record.segment`), and a password is sent back as `***` to keep it, as the
API expects (the channel's camera keeps its own even with a new address). The others are small pages over the management endpoints.
Not every special page of the on-screen UI has its full web version yet:
the surface scan is shown, not started (start it on the screen or in the
Console), and the Ethernet page asks to keep a change with two buttons
instead of the screen's countdown dialog.

### The language

`/i18n.js` has the texts of the browser's language (the cookie `vigil_lang`,
set by the drop-down in the header bar and the one on the sign-in page,
else `ui.language`), in the order of the English ones in `/i18n_keys.js`, and
`T()`; both are loaded before every other script. A page's texts go through
`T('...')` (docs/i18n.md).

### Adding a page (other features)

A feature that brings its own page adds one file to `src/api/web/`, lists
it in `_web_serve` (`cmake/api.cmake`) and in a `<script src>` of
`index.html` after `app.js`, and registers what it shows:

```js
// a page of its own, in the bar
VG.page({ id: 'playback', title: 'Playback', icon: 'play', order: 20, perm: 'playback',
          render(el, args) { /* fill el; return a function that stops what runs */ } });

// a sub-page of a settings screen, at the screen's place for it, with
// one of the screen's icons (app.js)
VG.subpage({ group: 'operation', id: 'firmware', title: 'Upgrade', perm: 'system', order: 40, icon: 'download',
             render(pane, args) { /* ... */ } });
```

A page registered with the id of a placeholder replaces it (`backup`,
`ai`, `alarm`, `operation/firmware` are left). Until then the placeholder asks the API
whether the feature is there: its probe (`GET /api/v1/backup`,
`/system/firmware`) answering `404` makes it "not available yet" (dimmed),
`403` hides it (not for this user), anything else says the API has it but
its page is not built in. A real page may probe too (Playback:
`/record/status`; Logs: `/logs/alarms`), to be shown dimmed where the
recorder has no such thing. What the pages may use:

| | |
|---|---|
| `VG.raw(method, path, body, headers)`, `VG.save(blob, name)` | A request that is not JSON (a file up or down): the `Response`; a file the browser saves. |
| `VG.api(method, path, body)` | `/api/v1` + path as the session's user, with `X-Vigil-Request`; `{status, ok, data}`. `401` goes to the login. |
| `VG.get(path)` | The JSON, or a thrown `Error` with the API's message. |
| `VG.job(id, onStep)` | Follows a `202 {"job": n}` to its end. |
| `VG.me`, `VG.can(perm)` | Who is logged in, with which permissions. |
| `VG.status`, `VG.on('status' \| 'event' \| 'config', fn)` | The API's WebSocket messages (`on` returns what unsubscribes). |
| `VG.h(sel, props, ...children)`, `VG.icon(name)` | DOM without `innerHTML`: nothing from the recorder is ever parsed as markup. |
| `VG.toast(text, 'ok' \| 'bad')`, `VG.go(hash)`, `VG.store/load` | |
| `VG.frame(el, {crumbs, back, side})` | A screen's frame: the header with Back and "Screen > Page", the sub-pages down the left; `{pane}` to fill. A `div.acts.sticky` in the pane (Cancel, Save) is shown in the header. |
| `VG.aliases.push(fn)` | A route that moved: `fn(parts)` gives the route now, or null. |
| `VG.playable()` | The codecs this browser's MSE plays (`h264`, `h265`). |

## Snapshots, PTZ

**`GET /image.jpg?ch=N`** (`&width=W&height=H&qfactor=Q`) is OpenIPC
majestic's still, for scripts and other recorders: channel N's picture now
(`ch` 1 when not given), at a size if one is asked
([api.md](api.md#get-apiv1channelsnsnapshotjpg): scaled down from the
decoded picture, the platform's JPEG encoder where there is one). Unlike
the pages it takes the request's own login, HTTP Basic or Digest against
vigil's users (and a `401` offers both), as well as a session; it needs
`live` (`403` otherwise).

```sh
curl -s -u admin:PASSWORD -o cam3.jpg "http://$NVR/image.jpg?ch=3&width=640&qfactor=80"
```

Each tile has a Snapshot button: `GET /api/v1/channels/<n>/snapshot.jpg`
(the camera's own JPEG when it has one, else the recorder's decoded
picture), saved by the browser as `CAM<n>_<date>-<time>.jpg`; why there is
none is said in a toast. A user with `ptz` has, on an enlarged (or full
screen) tile, a PTZ button; it opens, for a camera whose PTZ is `ready`, a
panel (not shown until asked, and closed by the button again): eight directions (and home where the
camera has one), zoom, focus and iris where it has them, its presets. A
button held sends the move (`timeout` 1 s) again every 0.4 s and a stop
when let go; leaving the view stops it too, and vigild stops a move that
is not repeated.

## Playback

The screen's Playback ([ui.md](ui.md)), its layout, controls, order and
keys. The picture fills the window's room; at its right the month (Monday
first, the days with video, `/record/days`, in the accent colour, the day
shown outlined) and at the bottom every channel's button, those without a
camera greyed; under them the controls and the timeline, always four rows.
On a phone the month and the channels come under the timeline. Opened it
plays from 5 minutes ago, muted; `#/playback/<camera>/<time>` opens on that
camera and plays from that Unix time (AI's Play, Live's menu).
Opened from a result of AI's searches it has a header, Back and where that
was (AI > Face search > Playback): Back, or the browser's, opens the search
as it was left, its results, choices and place on the page
(`VG.playFrom`, `VG.kept` in `app.js`).

The controls: Play or pause, Stop (paused at the clip's start, else the
day's first video), Backwards, Previous and Next (the recording or the
event of the kinds shown, before or after), Slower and Faster, the speed
(and "keyframes" when those alone play), the sound and its volume, the
scissors (a start and an end: a click on a field takes the clock, or a time
is typed; Save downloads the clip as an MP4, or, where the recorder has a
disk or share for it, asks: Download, or back it up there), the stream (Auto, with what it plays now, Main, Sub), Files
(the day's segments, `/record/segments`, `record.block`:
[recording.md](recording.md#segments): a click plays one, its arrow
downloads it as an MP4 file), the kinds the timeline shows (a box each:
Recording, Alarm, Motion, Vehicle, Human, Animal), Snapshot (a JPEG file of
the picture shown), the timeline's span (24h, 6h, 1h, 10m), and the clock.

**The timeline.** A click plays from there (between spans, from the next
one). The wheel over it changes its span, about the time under the pointer.
Zoomed in, a drag moves it along; at 24h a drag takes the playhead, its
time beside it, and plays from where it is let go. A zoomed timeline
follows the playhead; one moved away from it stays where it was put until
something is played, or 10 s after the pointer left it. The playhead is
where the last command put it while the video loads: a tile's clock counts
only once its start is set (before, the player stands at the recorder's
midnight). Over an event the camera sent pictures with, they show between
the month and the channels, with its time and what it is (`/ai/events`,
`/ai/images`). A short event goes before a longer one it is in. Events with
nothing recorded are on the timeline too (`outside` of `/record/spans`);
Previous and Next pass over them: there is nothing to play.

**Keys**, the screen's: Space play or pause; Left and Right 10 s (with
Shift a minute); Up, Down and `z` the span; `+` and `-` the speed; `r`
backwards; `x` stop; `[` and `]` previous and next; `,` and `.` a picture
back or on; `i` and `o` the clip's start and end; `s` snapshot; `a` the
sound; Home and End the day's start and last video; Page Up and Page Down
the day before and after.

As the screen's, as many cameras at once as the Mode's budget plays
(`GET /api/v1/record/status`'s `playback`: `main`, `sub`): a camera's
button adds it or takes it out (past `sub` a toast says the count), one
tile or the live view's grids (2+8 for 10 cameras), four rows on the timeline (up to
four cameras a row each; more: All, then the chosen tile's camera and the
two after it). A click on a tile chooses it: Stream (Auto: up to `main`
cameras the main stream; more, the sub-stream where it has video at the
time and the main stream where only that has, the recorder's choice at
each time, docs/recording.md "Auto": a seek, a start and playing on from
one into the other alike, its track both streams' spans; or Main, up to
`main` of them, Sub; the
files and a clip are of the stream it plays then), Snapshot, the sound, Save and Files are
its. The chosen tile's clock is the others' while its video moves (at the
end of its video, or stalled, another tile's is): a tile that drifts more
than 2 s (or a second of the speed) from it is set to it again. A camera
with no video at that time says so in its tile; one whose video starts
later waits ("No video here until ...") and starts when the clock comes
to it (when every tile waits, the earliest starts). Pause is the page's:
a tile started again (another camera added or taken out, another stream)
stays paused.

The player is Media Source Extensions over the recording
store's own fMP4: `/record/init` (its `X-Vigil-Codecs` checked with
`isTypeSupported`; an H.265 recording in a browser without H.265 plays
in software, below, and what cannot be played is said: the stream
chosen is the one played, never the other), then `/record/fragments` eight at a time,
from the keyframe before the time asked and on with `cont=1` from
`X-Vigil-Next`, kept 20 s ahead of the playhead; decode times are seconds
since `X-Vigil-Base` (local midnight), so the clock under the picture is
`base + currentTime`. A format change starts a new init there.
A start fetches a few fragments (three at 1x), and gives up what the one before it was
still fetching: the picture comes sooner over a slow link.

**Backwards.** The keyframes alone (`keys=1`), from 1x to 128x: the page
asks for a few seconds of playing of them before the ones it has (in the
span before, when that is where they are, `/record/spans`), cuts the answer
into its fragments and appends them in the opposite order with their times
turned round, so the browser (or the software decoder) plays forwards what
was recorded backwards; the clock counts down. A format change ends a
piece: what is before it starts again with its own init segment.

**Fast.** Speeds 1/4x to 128x of the stream chosen (the speed never changes
the stream), as smooth as the decoder and the link allow: every picture
while they keep up, and keyframes only (`/record/fragments?keys=1`, each
fragment's keyframe held for the fragment's length, a fraction of the
bytes and the decoding) once keyframes alone come at 16 or more a
second, which looks like a timelapse rather than a slideshow, or when
every picture does not keep up. With 2 s between keyframes that is from
32x; at 4x to 16x every picture is decoded when it can be. What the
stream costs (pictures and bytes a second, the time between keyframes)
is measured from the fragments as they come, the link from the fetches;
when the picture moves at less than 60 % of the speed for 2 s with
video to play, or the software decoder drops pictures, what it managed
becomes the limit and keyframes are taken, from the time played. The
way it plays is said beside the speed (every picture, keyframes).
Browsers' `playbackRate` stops at 16: past it the page divides the
fragments' times (`tfdt`, `trun` durations) so that the browser plays
them at 16, the clock multiplying back; the sound is left out then and
with keyframes only (`audio=0` on the init and the fragments), and heard
only at 1x anyway. It fetches a few seconds of playing ahead (20 s of
recording at 1x).

**H.265 in software.** An H.265 recording in a browser without H.265
plays through the same software decoder as the live view (above, "Live
video"). The store's fragments
are a GOP each, many pictures in one, and the decoder paints each
picture as soon as it has it, so the page splits each fragment into its
pictures (from the `trun`) and hands them over when its own clock
reaches them; the speed, pause and the clock under the picture are that
clock's. The pictures from the keyframe to the time asked go over at
once, so the first picture shown is the one asked for.

The camera's sound comes with the picture when it was recorded and the
browser plays it: AAC and Opus are in the init and the fragments, and in
`X-Vigil-Codecs` (`avc1.4D401E,mp4a.40.2`), so the one SourceBuffer takes
both; G.711 is left out of what MSE gets (`X-Vigil-Audio: left out`) and
the picture plays alone. The export keeps any sound.

## Logs

Operation > Logs, as on the screen: the System, Alarm and Operation logs
(`/api/v1/logs/...`) as tabs and tables, the
newest first, 100 at a time (More), filtered by range, event or action,
camera, level and text; Export saves the log with those filters as CSV or
text. A request made through the web interface is in the operation log as
its user with the source `web`.

## Live video

A tile's right button opens the screen's context menu: Main menu,
Channels, Playback (this camera's last five minutes), Record, PTZ, UTC
Control and Color (an analog camera's, where its decoder chip can: its
own menu, lens and presets up the coax, `/api/v1/channels/<n>/coax`; the
decoder's picture, `/picture`), AI Events, Display, Split, Exit; each where the
user's group may. A tile has Quick playback (its last five minutes in
Playback); an empty one, Add camera (Channels' Manual add for it,
`#/settings/camera/channels/add/<n>`); an analog one, its signal kind
beside its name (`/signal`).

**AI Events** puts the screen's bar ([ui.md](ui.md#ai-events)) beside the
tiles, on or off as this browser had it last: the newest 30, scrolled; on a
phone a row under the tiles. The kinds ticked in its title's list are this
browser's too; which it offers, whose cameras and how repeats are grouped is
the recorder's (Display > AI Events, `#/settings/display/ai`), and comes with
the answers (`feed=1`). It asks `/api/v1/ai/events` for the last minute
and a half when `/api/v1/ws` tells of a detection.

The live view is a grid of 1, 4, 9, 10, 16, 25 or 36 tiles, or one of the user's own
views (Display > Views, `views.js`; [ui.md](ui.md), "Views"; the bar under
them has the layouts and views, each button drawn as its grid, the pages, and how this
browser decodes H.265: "H.265 HW" its own decoder, "H.265 SW" the
software one, "H.265 off" none; the long story in its tooltip); each tile
shows its
camera's sub-stream, and the one enlarged (double-click, or its button)
its main stream; Full screen is per tile. Over the picture, as on the
screen: the name at the bottom left, the REC mark and the camera's events
as icons at the bottom right (from the status and the `event` messages of
`/api/v1/ws`, the camera-events hub's), held while the camera says they
go on, and an orange frame meanwhile; weak signal bars among them while
the camera's link is slow (the status' `slow_link`) or this browser keeps
falling behind (`keys_only`, below), which its tooltip says; the tile's buttons at its top
right while the pointer is on it. An analog input's tile follows the
screen's rule ([ui.md](ui.md), the live view's states): never
"Connecting…", "No video" without a camera's signal and nothing with one
(the status' `signal`), and its format for 3 s in the middle
(`signal_label`, "1080P (AHD)") whenever the status' `signal_seq` moves;
the browser's own connection says nothing over an analog tile either.
The Channels page, Bitrate and Channel info say an analog input's state
by the same rule (`VG.sigStatus`, the screen's `ui_chan_signal_status`),
the Channels list "1080P (AHD)" or "No signal", and
Channel info's Resolution the detected format. On
a touch screen there is no pointer
resting on a tile: in a split the buttons, the info line and the signal
select are hidden (and take no taps; a double tap enlarges a camera);
on one camera a tap shows them for 4 s (and they stay while talking or
with a tile's panel open).

Digital zoom, as the screen's (`ui_zoom.c`), on Live's tiles and
Playback's alike (`VG.zoomable`): the wheel over a tile zooms about the
point under the pointer, which stays there (3 notches double, up to 8x);
dragged while zoomed, the picture follows; a chip at the top ("2.0x")
shows it, a click on it is the whole picture again. On a touch screen
two fingers pinch it (and move it), one finger moves it while zoomed, on
one camera only: a pinch on a split's tile zooms neither it nor the page
(`touch-action`), and the page itself is never zoomed by a pinch on a
tile.

**Transport.** One WebSocket per browser window (`/live`,
`src/api/web_live.c`) carries every tile. The page says what each tile
shows; vigild opens a stream tap ([stream_tap.h](../src/core/stream_tap.h))
per tile and sends, for each, a `track` message, an fMP4 init segment
(`ftyp`+`moov`, `avcC`/`hvcC` from the keyframe's parameter sets) and then
one `moof`+`mdat` fragment per access unit, the camera's own bytes with
4-byte NAL lengths instead of start codes (the SoC has no encoder; nothing
is re-encoded). The boxes are the recording store's MP4 writer
(`src/core/mp4.c`). The page feeds each tile's `<video>` through Media
Source Extensions.

A stream with B-frames comes in decoding order, each picture with its
display time only. Its fragments carry both times: the decode times are
the display times sorted (`src/core/live_order.c`), the display times
offsets from them. No picture waits in the recorder for a later one.
After lost pictures the decode times catch up in small steps, as a
browser takes a jump for a break and drops all up to the next keyframe.
A camera added by NETIP or Dahua sends no display times vigil could use:
its pictures are timed by their arrival, B-frames too.

| From the page (JSON) | |
|---|---|
| `{"t": "play", "codecs": ["h264", "h265"], "tiles": [{"id": 0, "camera": 1, "stream": "sub", "keys": false}]}` | What each tile shows (`id` 0..35; `keys`: keyframes only). A tile left out is closed; one asked for again as it is goes on untouched. `codecs`: what this browser decodes. `camera` 0: the zero channel's video stream, the screen as the recorder encodes it (`zero_channel.stream`; main only, for users with `remote`): the Console page plays it. |
| `{"t": "ping", "c"}` | `pong`. |

| From vigild | |
|---|---|
| `{"type": "hello", "user", "tiles": 36}` | First. |
| `{"type": "track", "id", "camera", "stream": "main" \| "sub", "codec": "h264" \| "h265", "codecs": "avc1.4D401E", "width", "height", "name"}` | Before each init segment: the tile's player starts again. |
| binary | 8 bytes (`'I'` init or `'M'` media, the tile, flags: bit 0 a keyframe, 0; a sequence number, little-endian), then the segment. |
| `{"type": "error", "id", "camera", "code", "message"}` | The tile cannot show it: `codec` (no stream this browser plays), `offline` (no video yet: tried again every second), `limit` (`web.streams_max`). |
| `{"type": "note", "id", "code", "message"}` | Shown instead: the other stream, for its codec. |
| `{"type": "stats", "queued", "queued_max", "tiles": [{"id", "kbps", "fps", "keys_only", "dropped"}]}` | Every 2 s. |
| `{"type": "error", "message"}` | Before a close: the session ended, the live view turned off. |

**Delay.** A tile starts at the stream's GOP so far (the tap replays the
cached GOP; vigild keeps every stream's GOP while a browser watches,
room permitting), so the first picture comes at once, and the page jumps to
the newest picture. One fragment per frame: the delay is the network's and
the browser's (about 0.2 to 0.8 s in Chrome). Decode times are the sum of
the durations (each frame lasts what the camera's clock says since the
last one), so a dropped run of pictures leaves no hole the player stops at.
The page keeps 6 s behind the playhead and jumps when more than 1 s
behind.

**A slow browser or link.** The taps' callbacks run on the cameras'
threads and never wait: each AU is copied once, with room for the boxes in
front, into the browser's queue. At most 1.5 MiB waits per browser, and
nothing older than 1.5 s: past that a tile drops pictures up to its next
keyframe, a keyframe drops what its tile still had waiting, and the tile
goes on with keyframes only while its browser stays behind (`keys_only`
in the stats; three times within a minute, the tile's slow-link icon). The socket's own send buffer is bounded
too (192 KiB), so the backlog is in the queue, where it can be dropped,
not seconds of video in the kernel. The page does the same with its own
buffer (a tab in the background). A browser that reads nothing for 10 s
is closed (CivetWeb's write timeout) and reconnects.

**H.265.** Browsers decode H.265 only with the platform's decoder (Safari;
Chrome and Edge with hardware support; Firefox mostly not), so the page
asks `MediaSource.isTypeSupported` and tells vigild what it plays. A tile
whose stream it cannot play gets the camera's other stream when that one
is H.264 (an H.265 main stream enlarged: the H.264 sub-stream, said under
the tile), or a message saying why, with the Console (the zero channel,
which always works) as the way to see it.

**H.265 in software.** Where the browser has no H.265 of its own, the
page decodes it itself: OpenIPC's [hevc-wasm](https://github.com/OpenIPC/hevc-wasm)
(libde265 built for WebAssembly, the decoder majestic's page uses), a
submodule (`third_party/hevc-wasm`, pinned) built into vigild and served
from the recorder (`/decoder-worker.js`, `/de265.wasm` and three small
modules, about 150 KB compressed), so it works on a network with no way
out and the page's Content-Security-Policy stays `'self'` (plus
`'wasm-unsafe-eval'`, which compiling WebAssembly needs). The page
checks that the browser can run it (a module Worker, WebAssembly, an
OffscreenCanvas: no secure page needed) and that vigild serves it, then
adds `h265` to what it tells vigild it plays; tiles that had fallen back
to the other stream are opened again with the one asked for. Each H.265
tile is then a worker in hevc-wasm's feed mode: the page hands it the
same init segment and fragments it would give Media Source Extensions,
and the worker decodes and paints a `<canvas>` through WebGL in the
video's place (its decoded and dropped pictures on the canvas as
`data-frames`, `data-dropped`). It costs the viewer's CPU, single
threaded: a few ms a picture at 1080p, about 50 ms at 4K (hevc-wasm's
measurements), so a wall of H.265 main streams is better served by a
browser with the hardware decoder. `-DVIGIL_WEB_HEVC=OFF` builds vigild
without it. libde265 is LGPL-3.0: vigild serves its licence beside the
WebAssembly (`/COPYING.libde265`); the corresponding source is
[OpenIPC/libde265](https://github.com/OpenIPC/libde265), built by
hevc-wasm's published script (`tools/build.sh`, its README) at the
revision the `third_party/hevc-wasm` submodule pins; hevc-wasm's own code
is MIT.

**Sound.** A tile's speaker button plays its camera's sound, one tile at
a time (another tile's button moves it there; the same again stops it):
WebSocket `/api/v1/channels/<n>/audio` ([api.md](api.md)), the main
stream's sound as the camera sends it, G.711 decoded in the page, AAC and
Opus by the browser's WebCodecs (`AudioDecoder`; a browser without it is
told). It plays as it comes, about 0.1 s behind, not lined up with the
pictures; a slow browser loses sound, never holds the camera up. Lining
the two up would take more than one more track in the same fragments:
without B-frames the tiles' decode times are gapless sums of frame durations (dropped
pictures leave no hole, a tile on keyframes only compresses its clock),
which a sound track would drift from at once. The way it is meant to go:
the sound of one tile at a time (the one enlarged, as on the HDMI
output), its frames from an audio tap (`stream_tap_open_av`) as fragments
of their own (`moof` with track 2 only) into a second SourceBuffer, both
tracks' decode times taken from the camera's clock against one base set
at the init (pictures and sound share it: `av_sync.h`), the sound
dropped while its tile skips pictures; AAC and Opus as they come, G.711
left out (MSE has no G.711; a browser would need it transcoded, e.g. to
Opus, or decoded to PCM and played through an AudioWorklet).

**Limits.** `web.viewers_max` (default and at most 16) browser windows with
the live view at once (one more gets `503`, said on the page); no limit on
their camera streams unless `web.streams_max` sets one (a tile past it says
so). Browsers showing the same camera share its pictures in memory
([architecture.md](architecture.md)). Each viewer has a writer thread below the
cameras' priority.

## Talk

A tile whose camera takes talk (`GET /api/v1/channels/<n>/talk`,
[api.md](api.md#talk)), for a user with the `talk` permission, has a
microphone among its buttons, and so has the enlarged tile. Held, the
browser's microphone goes to the camera's speaker while it is held; a
short click talks until the next click; on the enlarged camera `T` does
the same and `Esc` stops. While it talks the tile has a bar saying
"Connecting to CAM1..." and then "Talking to CAM1 (G.711A)", with the
microphone's level. Only one talk goes on from a page; changing the view
ends it. A camera that says it has no talk has no button; the others
explain themselves in a toast: no microphone permission, no microphone,
the camera's refusal, or who else is talking to it ("CAM1: admin (web
192.168.1.20) is talking to this camera").

The microphone is `getUserMedia` (echo cancellation, noise suppression
and automatic gain on) into an `AudioContext` at 16 kHz, which Chrome and
Safari resample the microphone to; Firefox will not connect a microphone
to a context at another rate than the device's, and then the device's
rate is sent (44.1 or 48 kHz) and vigild resamples. An AudioWorklet
(`talk-worklet.js`, served like the other files: the page's
`Content-Security-Policy` allows no `blob:` script) cuts it into 20 ms
blocks of 16-bit PCM with their level; each goes as one message on the
talk WebSocket with its 4-byte header.

**A secure page only.** Browsers give the microphone only to a [secure
context](https://w3c.github.io/webappsec-secure-contexts/): `https://`, or
`http://` on `localhost`, `127.0.0.1` or `[::1]`. A page at
`http://192.168.1.10/` is not one: browsers leave
`navigator.mediaDevices` undefined there and never ask (Chrome checked
here; Firefox and Safari as their documentation says), and the page then
says, at the button, "The browser gives the microphone only to a secure
page: this one is http://192.168.1.10. Open the recorder over https, or as
http://localhost (an SSH tunnel), to talk." (checked in headless Chrome
under a name that is not this host: no `navigator.mediaDevices`). Ways
round it today:

- an SSH tunnel to the recorder (`ssh -L 8080:127.0.0.1:80 root@recorder`,
  then `http://localhost:8080/`): a secure context, nothing to install;
- a TLS reverse proxy in front of port 80 (with the `Host` passed through,
  so the `Origin` check holds);
- for one's own browser only, Chrome's
  `--unsafely-treat-insecure-origin-as-secure=http://192.168.1.10` (or the
  same at `chrome://flags`), and Firefox's
  `media.devices.insecure.enabled` with `media.getusermedia.insecure.enabled`
  in `about:config` (not tried here): a user's own setting, not something
  the recorder can do for its users.

The camera's answer is heard with the tile's speaker button ([Live
video](#live-video), "Sound"), or on the HDMI output's
([ui.md](ui.md#sound)): talk and listen together make two-way audio.

**TLS on the web interface** is the real fix and is not built yet. What it
would take: CivetWeb has an mbedTLS backend (`USE_MBEDTLS`,
`third_party/civetweb/src/mod_mbedtls.inl`; built today with `NO_SSL`),
and the OpenIPC image already carries mbedTLS 3.6 with the server side,
X.509 writing and ECDSA (`libmbedtls`, `libmbedx509` beside the
`libmbedcrypto` vigil links; `MBEDTLS_SSL_SRV_C`,
`MBEDTLS_X509_CRT_WRITE_C`, `MBEDTLS_PEM_WRITE_C`, `MBEDTLS_ECDSA_C` in its
`mbedtls_config.h`). So: build CivetWeb with `USE_MBEDTLS` and link those
two libraries; a `web.tls_listen` (`443s` in CivetWeb's `listening_ports`)
and `web.certificate` setting; and, at first start without a certificate,
a self-signed one made by vigild (an ECDSA P-256 key, the host name and the
addresses as subjectAltName, `mbedtls_x509write_crt`), kept beside
`vigil.key` and sealed like the passwords, with an upload of the owner's
own. The browser then warns once ("not private": a self-signed
certificate), and once accepted the page is a secure context and the
microphone works on the LAN address. A few hundred lines with tests, and
nothing more in the image; the cost to measure is the handshakes on the
A7 (an ECDSA P-256 signature per connection, and the live view's and
status WebSockets each one).

## Measured

QEMU `ssr621q` (the emulator's two Cortex-A7, TCG: far slower than the
chip, and shared with other guests on the host, so a minute's figure moves
by ±10 points), four fake NETIP cameras (1280x720 main, 640x360 sub,
10 fps; CAM4 an H.265 main with an H.264 sub), vigild showing the 2x2
view on HDMI and recording, 60 s per figure, browsers in headless Chrome
on the host showing four sub-streams each:

| | vigild, % of one core | the live view's writer threads | VmRSS |
|---|---|---|---|
| no browser | 16 to 23 | | 9.4 MiB |
| 1 browser | 12 to 24 | 3.4 to 6.9 | 9.4 MiB |
| 2 browsers | 28 | 13.0 | 9.4 MiB |

The writers' share is what a browser costs beyond the copy each AU gets on
its camera's thread; the resident memory did not move (each browser's
queue held a few frames). In Chrome the pictures were 0.2 to 0.8 s behind
the newest one buffered (0.15 to 0.4 s with two browsers).
