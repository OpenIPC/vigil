// SPDX-License-Identifier: GPL-3.0-or-later
// app.js: the web interface's frame (docs/web.md): the bar, the pages and
// their routes (#/<page>/<args>), the API behind them (/api/v1 on this
// port, as the logged-in user), the status and events pushed over
// /api/v1/ws. Other files register pages with VG.page (live.js,
// settings.js, kvm.js; a feature branch adds one more file).
'use strict';
(function () {
  // Tabler Icons (MIT, src/ui/icons/): each a list of path data; "F": filled.
  const ICONS = {
    motion: 'M3 12h4l3 8l4 -16l3 8h4',
    volume: 'M15 8a5 5 0 0 1 0 8|M17.7 5a9 9 0 0 1 0 14|M6 15h-2a1 1 0 0 1 -1 -1v-4a1 1 0 0 1 1 -1h2l3.5 -4.5a.8 .8 0 0 1 1.5 .5v14a.8 .8 0 0 1 -1.5 .5l-3.5 -4.5',
    human: 'M12 4a1 1 0 1 0 2 0a1 1 0 1 0 -2 0|M7 21l3 -4|M16 21l-2 -4l-3 -3l1 -6|M6 12l2 -3l4 -1l3 3l3 1',
    face: 'M4 8v-2a2 2 0 0 1 2 -2h2|M4 16v2a2 2 0 0 0 2 2h2|M16 4h2a2 2 0 0 1 2 2v2|M16 20h2a2 2 0 0 0 2 -2v-2|M9 10l.01 0|M15 10l.01 0|M9.5 15a3.5 3.5 0 0 0 5 0',
    vehicle: 'M5 17a2 2 0 1 0 4 0a2 2 0 1 0 -4 0|M15 17a2 2 0 1 0 4 0a2 2 0 1 0 -4 0|M5 17h-2v-6l2 -5h9l4 5h1a2 2 0 0 1 2 2v4h-2m-4 0h-6m-6 -6h15m-6 0v-5',
    line_crossing: 'M8 12h-6|M5 15l-3 -3l3 -3|M22 12h-6|M19 15l3 -3l-3 -3|M12 4v16',
    intrusion: 'M4 12v4h16v-4z|M6 16v4h4v-4m0 -4v-6l-2 -2l-2 2v6|M14 16v4h4v-4m0 -4v-6l-2 -2l-2 2v6',
    video_loss: 'M3 3l18 18|M15 11v-1l4.553 -2.276a1 1 0 0 1 1.447 .894v6.764a1 1 0 0 1 -.675 .946|M10 6h3a2 2 0 0 1 2 2v3m0 4v1a2 2 0 0 1 -2 2h-8a2 2 0 0 1 -2 -2v-8a2 2 0 0 1 2 -2h1',
    tamper: 'M10.585 10.587a2 2 0 0 0 2.829 2.828|M16.681 16.673a8.717 8.717 0 0 1 -4.681 1.327c-3.6 0 -6.6 -2 -9 -6c1.272 -2.12 2.712 -3.678 4.32 -4.674m2.86 -1.146a9.055 9.055 0 0 1 1.82 -.18c3.6 0 6.6 2 9 6c-.666 1.11 -1.379 2.067 -2.138 2.87|M3 3l18 18',
    alarm_input: 'M13.5 17h-9.5a4 4 0 0 0 2 -3v-3a7 7 0 0 1 4 -6a2 2 0 1 1 4 0a7 7 0 0 1 4 6v1|M9 17v1a3 3 0 0 0 4.368 2.67|M19 16l-2 3h4l-2 3',
    other: 'M12 9v4|M10.363 3.591l-8.106 13.534a1.914 1.914 0 0 0 1.636 2.871h16.214a1.914 1.914 0 0 0 1.636 -2.87l-8.106 -13.536a1.914 1.914 0 0 0 -3.274 0z|M12 16h.01',
    animal: 'M14.7 13.5c-1.1 -2 -1.441 -2.5 -2.7 -2.5c-1.259 0 -1.736 .755 -2.836 2.747c-.942 1.703 -2.846 1.845 -3.321 3.291c-.097 .265 -.145 .677 -.143 .962c0 1.176 .787 2 1.8 2c1.259 0 3 -1 4.5 -1s3.241 1 4.5 1c1.013 0 1.8 -.823 1.8 -2c0 -.285 -.049 -.697 -.146 -.962c-.475 -1.451 -2.512 -1.835 -3.454 -3.538z|M20.188 8.082a1.039 1.039 0 0 0 -.406 -.082h-.015c-.735 .012 -1.56 .75 -1.993 1.866c-.519 1.335 -.28 2.7 .538 3.052c.129 .055 .267 .082 .406 .082c.739 0 1.575 -.742 2.011 -1.866c.516 -1.335 .273 -2.7 -.54 -3.052z|M9.474 9c.055 0 .109 0 .163 -.011c.944 -.128 1.533 -1.346 1.32 -2.722c-.203 -1.297 -1.047 -2.267 -1.932 -2.267c-.055 0 -.109 0 -.163 .011c-.944 .128 -1.533 1.346 -1.32 2.722c.204 1.293 1.048 2.267 1.933 2.267z|M16.456 6.733c.214 -1.376 -.375 -2.594 -1.32 -2.722a1.164 1.164 0 0 0 -.162 -.011c-.885 0 -1.728 .97 -1.93 2.267c-.214 1.376 .375 2.594 1.32 2.722c.054 .007 .108 .011 .162 .011c.885 0 1.73 -.974 1.93 -2.267z|M5.69 12.918c.816 -.352 1.054 -1.719 .536 -3.052c-.436 -1.124 -1.271 -1.866 -2.009 -1.866c-.14 0 -.277 .027 -.407 .082c-.816 .352 -1.054 1.719 -.536 3.052c.436 1.124 1.271 1.866 2.009 1.866c.14 0 .277 -.027 .407 -.082z',
    loitering: 'M6.5 7h11|M6.5 17h11|M6 20v-2a6 6 0 1 1 12 0v2a1 1 0 0 1 -1 1h-10a1 1 0 0 1 -1 -1z|M6 4v2a6 6 0 1 0 12 0v-2a1 1 0 0 0 -1 -1h-10a1 1 0 0 0 -1 1z',
    grid: 'M4 4m0 1a1 1 0 0 1 1 -1h4a1 1 0 0 1 1 1v4a1 1 0 0 1 -1 1h-4a1 1 0 0 1 -1 -1z|M14 4m0 1a1 1 0 0 1 1 -1h4a1 1 0 0 1 1 1v4a1 1 0 0 1 -1 1h-4a1 1 0 0 1 -1 -1z|M4 14m0 1a1 1 0 0 1 1 -1h4a1 1 0 0 1 1 1v4a1 1 0 0 1 -1 1h-4a1 1 0 0 1 -1 -1z|M14 14m0 1a1 1 0 0 1 1 -1h4a1 1 0 0 1 1 1v4a1 1 0 0 1 -1 1h-4a1 1 0 0 1 -1 -1z',
    rec: 'FM8 5.072a8 8 0 1 1 -3.995 7.213l-.005 -.285l.005 -.285a8 8 0 0 1 3.995 -6.643z',
    cctv: 'M3 4a1 1 0 0 1 1 -1h16a1 1 0 0 1 1 1v2a1 1 0 0 1 -1 1h-16a1 1 0 0 1 -1 -1l0 -2|M8 14a4 4 0 1 0 8 0a4 4 0 1 0 -8 0|M19 7v7a7 7 0 0 1 -14 0v-7|M12 14l.01 0',
    settings: 'M10.325 4.317c.426 -1.756 2.924 -1.756 3.35 0a1.724 1.724 0 0 0 2.573 1.066c1.543 -.94 3.31 .826 2.37 2.37a1.724 1.724 0 0 0 1.065 2.572c1.756 .426 1.756 2.924 0 3.35a1.724 1.724 0 0 0 -1.066 2.573c.94 1.543 -.826 3.31 -2.37 2.37a1.724 1.724 0 0 0 -2.572 1.065c-.426 1.756 -2.924 1.756 -3.35 0a1.724 1.724 0 0 0 -2.573 -1.066c-1.543 .94 -3.31 -.826 -2.37 -2.37a1.724 1.724 0 0 0 -1.065 -2.572c-1.756 -.426 -1.756 -2.924 0 -3.35a1.724 1.724 0 0 0 1.066 -2.573c-.94 -1.543 .826 -3.31 2.37 -2.37c1 .608 2.296 .07 2.572 -1.065|M9 12a3 3 0 1 0 6 0a3 3 0 0 0 -6 0',
    storage: 'M4 6a8 3 0 1 0 16 0a8 3 0 1 0 -16 0|M4 6v6a8 3 0 0 0 16 0v-6|M4 12v6a8 3 0 0 0 16 0v-6',
    network: 'M6 9a6 6 0 1 0 12 0a6 6 0 0 0 -12 0|M12 3c1.333 .333 2 2.333 2 6s-.667 5.667 -2 6|M12 3c-1.333 .333 -2 2.333 -2 6s.667 5.667 2 6|M6 9h12|M3 20h7|M14 20h7|M10 20a2 2 0 1 0 4 0a2 2 0 0 0 -4 0|M12 15v3',
    user: 'M3 12a9 9 0 1 0 18 0a9 9 0 1 0 -18 0|M9 10a3 3 0 1 0 6 0a3 3 0 1 0 -6 0|M6.168 18.849a4 4 0 0 1 3.832 -2.849h4a4 4 0 0 1 3.834 2.855',
    desktop: 'M3 5a1 1 0 0 1 1 -1h16a1 1 0 0 1 1 1v10a1 1 0 0 1 -1 1h-16a1 1 0 0 1 -1 -1v-10|M7 20h10|M9 16v4|M15 16v4',
    display: 'M3 5a1 1 0 0 1 1 -1h16a1 1 0 0 1 1 1v10a1 1 0 0 1 -1 1h-16a1 1 0 0 1 -1 -1v-10|M7 20h10|M9 16v4|M15 16v4',
    play: 'M7 4v16l13 -8l-13 -8',
    pause: 'M6 5h4v14h-4z|M14 5h4v14h-4z',
    camera: 'M5 7h1a2 2 0 0 0 2 -2a1 1 0 0 1 1 -1h6a1 1 0 0 1 1 1a2 2 0 0 0 2 2h1a2 2 0 0 1 2 2v9a2 2 0 0 1 -2 2h-14a2 2 0 0 1 -2 -2v-9a2 2 0 0 1 2 -2|M9 13a3 3 0 1 0 6 0a3 3 0 0 0 -6 0',
    download: 'M4 17v2a2 2 0 0 0 2 2h12a2 2 0 0 0 2 -2v-2|M7 11l5 5l5 -5|M12 4l0 12',
    backup: 'M4 6c0 1.657 3.582 3 8 3s8 -1.343 8 -3s-3.582 -3 -8 -3s-8 1.343 -8 3|M4 6v6c0 1.657 3.582 3 8 3c1.118 0 2.183 -.086 3.15 -.241|M20 12v-6|M4 12v6c0 1.657 3.582 3 8 3c.157 0 .312 -.002 .466 -.005|M16 19h6|M19 16l3 3l-3 3',
    search: 'M3 10a7 7 0 1 0 14 0a7 7 0 1 0 -14 0|M21 21l-6 -6',
    lost: 'M11.5 12a.5 .5 0 1 0 1 0a.5 .5 0 1 0 -1 0|M5 12a7 7 0 1 0 14 0a7 7 0 1 0 -14 0|M12 3l0 2|M3 12l2 0|M12 19l0 2|M19 12l2 0',
    plus: 'M12 5l0 14|M5 12l14 0',
    check: 'M5 12l5 5l10 -10',
    users: 'M5 7a4 4 0 1 0 8 0a4 4 0 1 0 -8 0|M3 21v-2a4 4 0 0 1 4 -4h4a4 4 0 0 1 4 4v2|M16 3.13a4 4 0 0 1 0 7.75|M21 21v-2a4 4 0 0 0 -3 -3.85',
    clock: 'M3 12a9 9 0 1 0 18 0a9 9 0 0 0 -18 0|M12 7v5l3 3',
    timelapse: 'M12 7v5l2 2|M17 22l5 -3l-5 -3z|M13.017 20.943a9 9 0 1 1 7.831 -7.292',
    // drawn here
    expand: 'M4 8v-4h4|M20 8v-4h-4|M4 16v4h4|M20 16v4h-4',
    full: 'M4 4l6 6|M20 4l-6 6|M4 20l6 -6|M20 20l-6 -6|M4 9v-5h5|M15 4h5v5|M4 15v5h5|M20 15v5h-5',
    back: 'M15 6l-6 6l6 6',
    next: 'M9 6l6 6l-6 6',
    keyboard: 'M2 8a2 2 0 0 1 2 -2h16a2 2 0 0 1 2 2v8a2 2 0 0 1 -2 2h-16a2 2 0 0 1 -2 -2z|M6 10h.01|M10 10h.01|M14 10h.01|M18 10h.01|M7 14h10',
    ptz: 'M12 3l3 3h-6z|M12 21l3 -3h-6z|M3 12l3 -3v6z|M21 12l-3 -3v6z|M10 12a2 2 0 1 0 4 0a2 2 0 1 0 -4 0',
    logs: 'M9 5h-2a2 2 0 0 0 -2 2v12a2 2 0 0 0 2 2h10a2 2 0 0 0 2 -2v-12a2 2 0 0 0 -2 -2h-2|M9 3h6v4h-6z|M9 12h6|M9 16h6',
    mic: 'M9 5a3 3 0 0 1 3 -3a3 3 0 0 1 3 3v5a3 3 0 0 1 -3 3a3 3 0 0 1 -3 -3z|M5 10a7 7 0 0 0 14 0|M8 21l8 0|M12 17l0 4',
    // the on-screen UI's own (scripts/gen-icons.py: its main menu, the
    // settings screens' left panes, the tables' rows, playback's controls)
    ai: 'M15.5 13a3.5 3.5 0 0 0 -3.5 3.5v1a3.5 3.5 0 0 0 7 0v-1.8|M8.5 13a3.5 3.5 0 0 1 3.5 3.5v1a3.5 3.5 0 0 1 -7 0v-1.8|M17.5 16a3.5 3.5 0 0 0 0 -7h-.5|M19 9.3v-2.8a3.5 3.5 0 0 0 -7 0|M6.5 16a3.5 3.5 0 0 1 0 -7h.5|M5 9.3v-2.8a3.5 3.5 0 0 1 7 0v10',
    alarm: 'M8 16v-4a4 4 0 0 1 8 0v4|M3 12h1m8 -9v1m8 8h1m-15.4 -6.4l.7 .7m12.1 -.7l-.7 .7|M6 17a1 1 0 0 1 1 -1h10a1 1 0 0 1 1 1v2a1 1 0 0 1 -1 1h-10a1 1 0 0 1 -1 -1l0 -2',
    operation: 'M3 12a9 9 0 1 0 18 0a9 9 0 1 0 -18 0|M11 12a1 1 0 1 0 2 0a1 1 0 1 0 -2 0|M13.41 10.59l2.59 -2.59|M7 12a5 5 0 0 1 5 -5',
    floppy: 'M6 4h10l4 4v10a2 2 0 0 1 -2 2h-12a2 2 0 0 1 -2 -2v-12a2 2 0 0 1 2 -2|M10 14a2 2 0 1 0 4 0a2 2 0 1 0 -4 0|M14 4l0 4l-6 0l0 -4',
    calendar: 'M11.795 21h-6.795a2 2 0 0 1 -2 -2v-12a2 2 0 0 1 2 -2h12a2 2 0 0 1 2 2v4|M14 18a4 4 0 1 0 8 0a4 4 0 1 0 -8 0|M15 3v4|M7 3v4|M3 11h16|M18 16.496v1.504l1 1',
    adjust: 'M12 6a2 2 0 1 0 4 0a2 2 0 1 0 -4 0|M4 6l8 0|M16 6l4 0|M6 12a2 2 0 1 0 4 0a2 2 0 1 0 -4 0|M4 12l2 0|M10 12l10 0|M15 18a2 2 0 1 0 4 0a2 2 0 1 0 -4 0|M4 18l11 0|M19 18l1 0',
    server: 'M3 7a3 3 0 0 1 3 -3h12a3 3 0 0 1 3 3v2a3 3 0 0 1 -3 3h-12a3 3 0 0 1 -3 -3v-2|M3 15a3 3 0 0 1 3 -3h12a3 3 0 0 1 3 3v2a3 3 0 0 1 -3 3h-12a3 3 0 0 1 -3 -3l0 -2|M7 8l0 .01|M7 16l0 .01|M11 8h6|M11 16h6',
    stethoscope: 'M6 4h-1a2 2 0 0 0 -2 2v3.5h0a5.5 5.5 0 0 0 11 0v-3.5a2 2 0 0 0 -2 -2h-1|M8 15a6 6 0 1 0 12 0v-3|M11 3v2|M6 3v2|M18 10a2 2 0 1 0 4 0a2 2 0 1 0 -4 0',
    pie: 'M10 3.2a9 9 0 1 0 10.8 10.8a1 1 0 0 0 -1 -1h-6.8a2 2 0 0 1 -2 -2v-7a.9 .9 0 0 0 -1 -.8|M15 3.5a9 9 0 0 1 5.5 5.5h-4.5a1 1 0 0 1 -1 -1v-4.5',
    share: 'M13 19h-8a2 2 0 0 1 -2 -2v-11a2 2 0 0 1 2 -2h4l3 3h7a2 2 0 0 1 2 2v4|M16 22l5 -5|M21 21.5v-4.5h-4.5',
    stack: 'M12 4l-8 4l8 4l8 -4l-8 -4|M4 12l8 4l8 -4|M4 16l8 4l8 -4',
    usersgroup: 'M10 13a2 2 0 1 0 4 0a2 2 0 0 0 -4 0|M8 21v-1a2 2 0 0 1 2 -2h4a2 2 0 0 1 2 2v1|M15 5a2 2 0 1 0 4 0a2 2 0 0 0 -4 0|M17 10h2a2 2 0 0 1 2 2v1|M5 5a2 2 0 1 0 4 0a2 2 0 0 0 -4 0|M3 13v-1a2 2 0 0 1 2 -2h2',
    bellring: 'M10 5a2 2 0 0 1 4 0a7 7 0 0 1 4 6v3a4 4 0 0 0 2 3h-16a4 4 0 0 0 2 -3v-3a7 7 0 0 1 4 -6|M9 17v1a3 3 0 0 0 6 0v-1|M21 6.727a11.05 11.05 0 0 0 -2.794 -3.727|M3 6.727a11.05 11.05 0 0 1 2.792 -3.727',
    www: 'M19.5 7a9 9 0 0 0 -7.5 -4a8.991 8.991 0 0 0 -7.484 4|M11.5 3a16.989 16.989 0 0 0 -1.826 4|M12.5 3a16.989 16.989 0 0 1 1.828 4|M19.5 17a9 9 0 0 1 -7.5 4a8.991 8.991 0 0 1 -7.484 -4|M11.5 21a16.989 16.989 0 0 1 -1.826 -4|M12.5 21a16.989 16.989 0 0 0 1.828 -4|M2 10l1 4l1.5 -4l1.5 4l1 -4|M17 10l1 4l1.5 -4l1.5 4l1 -4|M9.5 10l1 4l1.5 -4l1.5 4l1 -4',
    router: 'M3 15a2 2 0 0 1 2 -2h14a2 2 0 0 1 2 2v4a2 2 0 0 1 -2 2h-14a2 2 0 0 1 -2 -2l0 -4|M17 17l0 .01|M13 17l0 .01|M15 13l0 -2|M11.75 8.75a4 4 0 0 1 6.5 0|M8.5 6.5a8 8 0 0 1 13 0',
    mail: 'M3 7a2 2 0 0 1 2 -2h14a2 2 0 0 1 2 2v10a2 2 0 0 1 -2 2h-14a2 2 0 0 1 -2 -2v-10|M3 7l9 6l9 -6',
    telegram: 'M15 10l-4 4l6 6l4 -16l-18 7l4 2l2 6l3 -4',
    webhook: 'M4.876 13.61a4 4 0 1 0 6.124 3.39h6|M15.066 20.502a4 4 0 1 0 1.934 -7.502c-.706 0 -1.424 .179 -2 .5l-3 -5.5|M16 8a4 4 0 1 0 -8 0c0 1.506 .77 2.818 2 3.5l-3 5.5',
    sitemap: 'M3 17a2 2 0 0 1 2 -2h2a2 2 0 0 1 2 2v2a2 2 0 0 1 -2 2h-2a2 2 0 0 1 -2 -2z|M15 17a2 2 0 0 1 2 -2h2a2 2 0 0 1 2 2v2a2 2 0 0 1 -2 2h-2a2 2 0 0 1 -2 -2z|M9 5a2 2 0 0 1 2 -2h2a2 2 0 0 1 2 2v2a2 2 0 0 1 -2 2h-2a2 2 0 0 1 -2 -2z|M6 15v-1a2 2 0 0 1 2 -2h8a2 2 0 0 1 2 2v1|M12 9l0 3',
    broadcast: 'M18.364 19.364a9 9 0 1 0 -12.728 0|M15.536 16.536a5 5 0 1 0 -7.072 0|M11 13a1 1 0 1 0 2 0a1 1 0 1 0 -2 0',
    cloudnet: 'M3 20h7|M14 20h7|M10 20a2 2 0 1 0 4 0a2 2 0 0 0 -4 0|M12 16v2|M8 16.004h-1.343c-2.572 -.004 -4.657 -2.011 -4.657 -4.487c0 -2.475 2.085 -4.482 4.657 -4.482c.393 -1.762 1.794 -3.2 3.675 -3.773c1.88 -.572 3.956 -.193 5.444 1c1.488 1.19 2.162 3.007 1.77 4.769h.99c1.913 0 3.464 1.56 3.464 3.486c0 1.927 -1.551 3.487 -3.465 3.487h-2.535',
    traffic: 'M7 7a5 5 0 0 1 5 -5h0a5 5 0 0 1 5 5v10a5 5 0 0 1 -5 5h0a5 5 0 0 1 -5 -5z|M11 7a1 1 0 1 0 2 0a1 1 0 1 0 -2 0|M11 12a1 1 0 1 0 2 0a1 1 0 1 0 -2 0|M11 17a1 1 0 1 0 2 0a1 1 0 1 0 -2 0',
    puzzle: 'M4 7h3a1 1 0 0 0 1 -1v-1a2 2 0 0 1 4 0v1a1 1 0 0 0 1 1h3a1 1 0 0 1 1 1v3a1 1 0 0 0 1 1h1a2 2 0 0 1 0 4h-1a1 1 0 0 0 -1 1v3a1 1 0 0 1 -1 1h-3a1 1 0 0 1 -1 -1v-1a2 2 0 0 0 -4 0v1a1 1 0 0 1 -1 1h-3a1 1 0 0 1 -1 -1v-3a1 1 0 0 1 1 -1h1a2 2 0 0 0 0 -4h-1a1 1 0 0 1 -1 -1v-3a1 1 0 0 1 1 -1',
    plug: 'M7 12l5 5l-1.5 1.5a3.536 3.536 0 1 1 -5 -5l1.5 -1.5z|M17 12l-5 -5l1.5 -1.5a3.536 3.536 0 1 1 5 5l-1.5 1.5z|M3 21l2.5 -2.5|M18.5 5.5l2.5 -2.5|M10 11l-2 2|M13 14l-2 2',
    wifi: 'M12 18l.01 0|M9.172 15.172a4 4 0 0 1 5.656 0|M6.343 12.343a8 8 0 0 1 11.314 0|M3.515 9.515c4.686 -4.687 12.284 -4.687 17 0',
    info: 'M3 12a9 9 0 1 0 18 0a9 9 0 0 0 -18 0|M12 9h.01|M11 12h1v4h1',
    file: 'M14 3v4a1 1 0 0 0 1 1h4|M17 21h-10a2 2 0 0 1 -2 -2v-14a2 2 0 0 1 2 -2h7l5 5v11a2 2 0 0 1 -2 2z|M9 9l1 0|M9 13l6 0|M9 17l6 0',
    pencil: 'M4 20h4l10.5 -10.5a2.828 2.828 0 1 0 -4 -4l-10.5 10.5v4|M13.5 6.5l4 4',
    'arrow-up': 'M12 5l0 14|M18 11l-6 -6|M6 11l6 -6',
    'arrow-down': 'M12 5l0 14|M18 13l-6 6|M6 13l6 6',
    trash: 'M4 7l16 0|M10 11l0 6|M14 11l0 6|M5 7l1 12a2 2 0 0 0 2 2h8a2 2 0 0 0 2 -2l1 -12|M9 7v-3a1 1 0 0 1 1 -1h4a1 1 0 0 1 1 1v3',
    x: 'M18 6l-12 12|M6 6l12 12',
    heartbeat: 'M3 12h4.5l1.5 -6l4 12l2 -9l1.5 3h4.5',
    minus: 'M5 12l14 0',
    stop: 'M5 7a2 2 0 0 1 2 -2h10a2 2 0 0 1 2 2v10a2 2 0 0 1 -2 2h-10a2 2 0 0 1 -2 -2l0 -10',
    slower: 'M21 5v14l-8 -7z|M10 5v14l-8 -7z',
    faster: 'M3 5v14l8 -7z|M14 5v14l8 -7z',
    reverse: 'M17 4v16l-13 -8l13 -8',
    prev: 'M20 5v14l-12 -7z|M4 5l0 14',
    skip: 'M4 5v14l12 -7z|M20 5l0 14',
    scissors: 'M3 7a3 3 0 1 0 6 0a3 3 0 1 0 -6 0|M3 17a3 3 0 1 0 6 0a3 3 0 1 0 -6 0|M8.6 8.6l10.4 10.4|M8.6 15.4l10.4 -10.4',
    filter: 'M4 4h16v2.172a2 2 0 0 1 -.586 1.414l-4.414 4.414v7l-6 2v-8.5l-4.48 -4.928a2 2 0 0 1 -.52 -1.345v-2.227z',
    mute: 'M15 8a5 5 0 0 1 1.912 4.934m-1.377 2.602a5 5 0 0 1 -.535 .464|M17.7 5a9 9 0 0 1 2.362 11.086m-1.676 2.299a9 9 0 0 1 -.686 .615|M9.069 5.054l.431 -.554a.8 .8 0 0 1 1.5 .5v2m0 4v8a.8 .8 0 0 1 -1.5 .5l-3.5 -4.5h-2a1 1 0 0 1 -1 -1v-4a1 1 0 0 1 1 -1h2l1.294 -1.664|M3 3l18 18',
    down: 'M6 9l6 6l6 -6',
    slow_link: 'M6 18l0 -3|M10 18l0 .01|M14 18l0 .01|M18 18l0 .01',
    antenna: 'M6 18l0 -3|M10 18l0 -6|M14 18l0 -9|M18 18l0 -12',
    bellbolt: 'M13.5 17h-9.5a4 4 0 0 0 2 -3v-3a7 7 0 0 1 4 -6a2 2 0 1 1 4 0a7 7 0 0 1 4 6v1|M9 17v1a3 3 0 0 0 4.368 2.67|M19 16l-2 3h4l-2 3',
    chartline: 'M4 19l16 0|M4 15l4 -6l4 2l4 -5l4 4',
    eye: 'M10 12a2 2 0 1 0 4 0a2 2 0 0 0 -4 0|M21 12c-2.4 4 -5.4 6 -9 6c-3.6 0 -6.6 -2 -9 -6c2.4 -4 5.4 -6 9 -6c3.6 0 6.6 2 9 6',
    'eye-off': 'M10.585 10.587a2 2 0 0 0 2.829 2.828|M16.681 16.673a8.717 8.717 0 0 1 -4.681 1.327c-3.6 0 -6.6 -2 -9 -6c1.272 -2.12 2.712 -3.678 4.32 -4.674m2.86 -1.146a9.055 9.055 0 0 1 1.82 -.18c3.6 0 6.6 2 9 6c-.666 1.11 -1.379 2.067 -2.138 2.87|M3 3l18 18',
    // drawn here: the main menu's list and the decoders' film
    gauge: 'M3 12a9 9 0 1 0 18 0a9 9 0 1 0 -18 0|M11 12a1 1 0 1 0 2 0a1 1 0 1 0 -2 0|M13.41 10.59l2.59 -2.59|M7 12a5 5 0 0 1 5 -5',
    focus: 'M11.5 12a.5 .5 0 1 0 1 0a.5 .5 0 1 0 -1 0|M5 12a7 7 0 1 0 14 0a7 7 0 1 0 -14 0|M12 3l0 2|M3 12l2 0|M12 19l0 2|M19 12l2 0',
    aperture: 'M3 12a9 9 0 1 0 18 0a9 9 0 1 0 -18 0|M3.6 15h10.55|M6.551 4.938l3.26 10.034|M17.032 4.636l-8.535 6.201|M20.559 14.51l-8.535 -6.201|M12.257 20.916l3.261 -10.034',
    bulb: 'M3 12h1m8 -9v1m8 8h1m-15.4 -6.4l.7 .7m12.1 -.7l-.7 .7|M9 16a5 5 0 1 1 6 0a3.5 3.5 0 0 0 -1 3a2 2 0 0 1 -4 0a3.5 3.5 0 0 0 -1 -3|M9.7 17l4.6 0',
    refresh: 'M20 11a8.1 8.1 0 0 0 -15.5 -2m-.5 -4v4h4|M4 13a8.1 8.1 0 0 0 15.5 2m.5 4v-4h-4',
    power: 'M7 6a7.75 7.75 0 1 0 10 0|M12 4l0 8',
    menu: 'M4 6l16 0|M4 12l16 0|M4 18l16 0',
    film: 'M4 6a2 2 0 0 1 2 -2h12a2 2 0 0 1 2 2v12a2 2 0 0 1 -2 2h-12a2 2 0 0 1 -2 -2z|M8 4l0 16|M16 4l0 16|M4 8l4 0|M4 16l4 0|M4 12l16 0|M16 8l4 0|M16 16l4 0',
  };
  const SVGNS = 'http://www.w3.org/2000/svg';
  function icon(name, title) {
    let d = ICONS[name] || ICONS.other;
    const s = document.createElementNS(SVGNS, 'svg');
    s.setAttribute('viewBox', '0 0 24 24');
    s.setAttribute('class', 'icon' + (d[0] === 'F' ? ' f' : ''));
    if (d[0] === 'F') d = d.slice(1);
    if (title) { const t = document.createElementNS(SVGNS, 'title'); t.textContent = title; s.appendChild(t); }
    for (const p of d.split('|')) {
      const e = document.createElementNS(SVGNS, 'path');
      e.setAttribute('d', p);
      s.appendChild(e);
    }
    return s;
  }

  // h('div.cls#id', {props, on: {click}}, children...): elements without
  // innerHTML, so nothing from the recorder is ever parsed as markup.
  function h(sel, props, ...kids) {
    const m = /^([a-z0-9]+)?((?:[.#][\w-]+)*)$/i.exec(sel) || [];
    const e = document.createElement(m[1] || 'div');
    for (const part of (m[2] || '').match(/[.#][\w-]+/g) || []) {
      if (part[0] === '.') e.classList.add(part.slice(1)); else e.id = part.slice(1);
    }
    if (props && (typeof props !== 'object' || props instanceof Node || Array.isArray(props))) { kids.unshift(props); props = null; }
    for (const [k, v] of Object.entries(props || {})) {
      if (k === 'on') for (const [ev, fn] of Object.entries(v)) e.addEventListener(ev, fn);
      else if (k === 'class') e.className = v;
      else if (k === 'style') { if (typeof v === 'string') e.style.cssText = v; else Object.assign(e.style, v); }
      else if (k === 'dataset') Object.assign(e.dataset, v);
      else if (k in e && typeof v !== 'string') e[k] = v;
      else if (v !== false && v != null) e.setAttribute(k, v === true ? '' : v);
    }
    const add = (c) => {
      if (c == null || c === false) return;
      if (Array.isArray(c)) c.forEach(add);
      else e.appendChild(c instanceof Node ? c : document.createTextNode(String(c)));
    };
    kids.forEach(add);
    return e;
  }

  const listeners = {};
  let cur = null, cleanup = null, started = false;
  const VG = window.VG = {
    h, icon,
    me: null,               // {user, permissions: [...], console}
    status: null,           // the last GET /api/v1/status, as the WebSocket pushes it
    pages: {},              // id -> page (VG.page)
    store(k, v) { try { localStorage.setItem('vigil-web-' + k, JSON.stringify(v)); } catch (e) { /* none */ } },
    load(k, def) { try { const v = localStorage.getItem('vigil-web-' + k); return v == null ? def : JSON.parse(v); } catch (e) { return def; } },
    can(p) { return !!VG.me && VG.me.permissions.indexOf(p) >= 0; },
    on(type, fn) { (listeners[type] = listeners[type] || []).push(fn); return () => VG.off(type, fn); },
    off(type, fn) { listeners[type] = (listeners[type] || []).filter((f) => f !== fn); },
    emit(type, data) { for (const f of (listeners[type] || []).slice()) { try { f(data); } catch (e) { console.error(e); } } },
  };

  // ---- what a channel can do ----------------------------------------------------
  // /api/v1/status's channels[].caps (Operation > Mode): an IP camera has
  // them all, an analog input none yet. VG.lacks(cam, cap): '' when it has
  // `cap`, else why not, as the recorder's screen says it ("CAM2: analog
  // input, no camera analytics"). VG.chanOptions(n, cap, sel): <option>s
  // CAM1..CAMn for a <select>, those lacking `cap` disabled (greyed, as the
  // screen's) with the reason as their title.
  const LACK = { analytics: T('no camera analytics'), camset: T('no camera settings'), ptz: T('no PTZ'), talk: T('no talk'),
    camera_events: T('no camera events') };
  // Where a channel's number and its camera's name are shown together, one form (the screen's
  // ui_chan_label): D01-Gate, A01 for an analog input, each kind counted from 1. `n` is the
  // channel's own number, from 1.
  const statusOf = (n) => ((VG.status && VG.status.channels) || [])[n - 1] || {};
  const analogAt = (n) => statusOf(n).kind === 'analog';
  VG.chanNum = (n) => {
    let no = 1;
    for (let i = 1; i < n; ++i) if (analogAt(i) === analogAt(n)) ++no;
    return (analogAt(n) ? 'A' : 'D') + String(no).padStart(2, '0');
  };
  VG.chanName = (n, name) => { const c = statusOf(n), t = name || c.name || c.title; return VG.chanNum(n) + (t ? '-' + t : ''); };
  VG.lacks = function (cam, cap) {
    const c = ((VG.status && VG.status.channels) || [])[cam - 1];
    if (!c || !Array.isArray(c.caps) || c.caps.indexOf(cap) >= 0) return '';
    return 'CAM' + cam + ': ' + (c.kind === 'analog' ? T('analog input') : T('this channel')) + ', ' + (LACK[cap] || T('not here'));
  };
  // A channel's status `s` (its own or a stream's) as the screen says it
  // (ui_chan_signal_status, ui_system.c): an analog input never connects,
  // its decoder chip's `signal` says live or no_video (null: its video
  // arriving does); anything else as it is.
  VG.sigStatus = function (c, s) {
    if (!c || c.kind !== 'analog' || ['connecting', 'no_video', 'live'].indexOf(s) < 0) return s;
    if (c.signal === true) return 'live';
    if (c.signal === false) return 'no_video';
    return s === 'live' ? 'live' : 'no_video';
  };
  VG.chanOptions = function (n, cap, sel) {
    return Array.from({ length: n }, (_, i) => {
      const why = cap ? VG.lacks(i + 1, cap) : '';
      const o = h('option', { value: String(i + 1), title: why }, 'CAM' + (i + 1));
      if (why) o.disabled = true;
      if (sel === i + 1 && !why) o.selected = true;
      return o;
    });
  };

  // ---- the API -----------------------------------------------------------------
  // Every call carries X-Vigil-Request: the server refuses a change without
  // it, which another site's page cannot add without a CORS preflight.
  VG.api = async function (method, path, body) {
    const opt = { method, cache: 'no-store', credentials: 'same-origin', headers: { 'X-Vigil-Request': '1' } };
    if (body !== undefined) { opt.body = JSON.stringify(body); opt.headers['Content-Type'] = 'application/json'; }
    let r;
    try { r = await fetch('/api/v1' + path, opt); } catch (e) { return { status: 0, ok: false, data: { error: T('the recorder does not answer') } }; }
    if (r.status === 401) { location.href = '/login'; return { status: 401, ok: false, data: { error: T('log in first') } }; }
    let data = null;
    try { data = await r.json(); } catch (e) { /* none */ }
    // The configuration is edited and sent back: as it is. Its errors are shown.
    if (!r.ok || !path.startsWith('/config')) T.data(data);
    return { status: r.status, ok: r.ok, data };
  };
  // A request whose body or answer is not JSON (a file up, a file down):
  // the Response itself, after the same header and the same 401; `signal`
  // (an AbortController's) gives it up.
  VG.raw = async function (method, path, body, headers, signal) {
    const h = Object.assign({ 'X-Vigil-Request': '1' }, headers || {});
    let r;
    try { r = await fetch('/api/v1' + path, { method, body, headers: h, cache: 'no-store', credentials: 'same-origin', signal }); } catch (e) { return null; }
    if (r.status === 401) location.href = '/login';
    return r;
  };
  // A file the browser saves: a Blob, under `name`.
  VG.save = function (blob, name) {
    const a = h('a', { href: URL.createObjectURL(blob), download: name });
    document.body.appendChild(a);
    a.click();
    setTimeout(() => { URL.revokeObjectURL(a.href); a.remove(); }, 1000);
  };
  // Recordings to this computer: [{ camera, stream, from, to }]. One
  // continuous MP4 per camera, what is between the spans left out (another
  // where the video changes format: no player goes on through that); with
  // `zip`, one archive with a file per recording. Asked for with HEAD
  // first: a link that fails would leave the page for the error's.
  VG.download = async function (spans, zip) {
    const t3 = (t) => Math.round(t * 1000) / 1000, urls = [];
    const no = (r) => { VG.toast(!r ? T('no answer') : r.status === 404 ? T('Nothing recorded then.') : T('The recordings cannot be read now.'), 'bad'); return false; };
    if (zip) {
      urls.push('/record/export.zip?spans=' + spans.map((x) => [x.camera, x.stream, t3(x.from), t3(x.to)].join(':')).join(','));
      const r = await VG.raw('HEAD', urls[0]);
      if (!r || !r.ok) return no(r);
    } else {
      const by = new Map();
      for (const x of [...spans].sort((a, b) => a.from - b.from)) {
        const k = 'camera=' + x.camera + '&stream=' + x.stream, l = by.get(k) || [], z = l[l.length - 1];
        // recordings one after another are one range
        if (z && x.from - z[1] < 1) z[1] = Math.max(z[1], x.to); else l.push([x.from, x.to]);
        by.set(k, l);
      }
      for (const [k, all] of by) {
        for (let l = all, cont = ''; l.length;) {
          const part = l.slice(0, 256), rest = l.slice(256);
          const u = '/record/export.mp4?' + k + '&ranges=' + part.map((x) => t3(x[0]) + '-' + t3(x[1])).join(',') + cont;
          const r = await VG.raw('HEAD', u);
          if (!r || (!r.ok && r.status !== 404)) return no(r);
          if (r.ok) urls.push(u);
          const fc = r.ok ? Number(r.headers.get('X-Vigil-Format-Change') || 0) : 0;
          const next = fc || (r.ok ? Number(r.headers.get('X-Vigil-Truncated') || 0) : 0);
          if (next && next <= part[0][0]) return no({});     // no further: said, not left out
          l = (next ? part.filter((x) => x[1] > next).map((x) => [Math.max(x[0], next), x[1]]) : []).concat(rest);
          // From the change itself: without the old format's last GOP, whose end may round past it.
          cont = fc && l.length && l[0][0] === fc ? '&cont=1' : '';
          // A browser keeps six connections to a server: more files at once
          // would leave none for the pages.
          if (urls.length > 5) { VG.toast(T('More than 5 files at once: choose fewer cameras, or ZIP.'), 'bad'); return false; }
        }
      }
      if (!urls.length) return no({ status: 404 });
    }
    for (const u of urls) {
      const a = h('a', { href: '/api/v1' + u, download: '' });
      document.body.appendChild(a);
      a.click();
      a.remove();
      // clicked together, a browser may keep only the last
      if (urls.length > 1) await new Promise((done) => setTimeout(done, 500));
    }
    return true;
  };
  // How a picture fills its box (a Live or Playback tile), as on the
  // recorder's screen (display.video_aspect): 'stretch' the whole picture
  // over the whole box; 'fit' at the camera's shape r (width / height),
  // bars around; 'fill' at it covering the box, cut off. With r known the
  // picture is stretched over its box (.fill) and --arfix, a transform under
  // the digital zoom's (app.css), scales it to the camera's shape about the
  // box's middle: a stream coded at another shape (an 800x448 sub-stream of
  // a 2592x1944 camera) is shown at the camera's, and nothing is cut before
  // the tile cuts it. The box stays the tile's, so the zoom's fractions still
  // hold. r not known (0): the browser fits (covers) it at its own shape.
  // The box is watched for its size until VG.aspectForget(box).
  const arState = new WeakMap();
  let arWatch = null;
  function arApply(box, how, r) {
    const keep = how === 'fit' || how === 'fill';
    const bw = keep && r > 0 ? box.clientWidth : 0, bh = bw ? box.clientHeight : 0;   // measured only when needed
    const known = keep && r > 0 && bw > 0 && bh > 0;
    let v = '';
    if (known) {
      const wide = how === 'fit' ? r > bw / bh : r < bw / bh;
      const sx = wide ? 1 : bh * r / bw, sy = wide ? bw / r / bh : 1;
      if (Math.abs(sx - 1) > 0.005 || Math.abs(sy - 1) > 0.005)
        v = 'translate(' + ((1 - sx) * 50) + '%, ' + ((1 - sy) * 50) + '%) scale(' + sx + ', ' + sy + ')';
    }
    box.classList.toggle('fill', !keep || known);
    box.classList.toggle('cover', keep && !known && how === 'fill');
    const val = v || 'translate(0px, 0px)';
    if (box.style.getPropertyValue('--arfix') !== val) box.style.setProperty('--arfix', val);
  }
  // Called at every status (Live's paint): with the mode and the shape as
  // before nothing is measured again; the observer follows the box's size.
  VG.aspectFix = function (box, how, r) {
    const st = arState.get(box);
    if (st && st.how === how && st.r === r && window.ResizeObserver) return;   // else a repaint is the only resize
    arState.set(box, { how, r });
    if (!st && window.ResizeObserver) {
      arWatch = arWatch || new ResizeObserver((es) => {
        for (const e of es) { const s = arState.get(e.target); if (s) arApply(e.target, s.how, s.r); }
      });
      arWatch.observe(box);
    }
    arApply(box, how, r);
  };
  // Camera c's (the status' entry) as the recorder's screen shows it
  // (display.video_aspect, the status' `video_aspect`; stretch the default):
  // in fit and fill at the camera's shape (its `aspect`, the main stream's,
  // as the screen shows a sub-stream at), not the stream's own. An analog
  // input always fills its tile (its picture is the decoder's, 1080N half
  // its width, whose shape says nothing a tile should keep).
  VG.aspectCam = function (box, c) {
    const m = VG.status && VG.status.video_aspect, a = c.aspect;
    VG.aspectFix(box, c.kind !== 'analog' && (m === 'fit' || m === 'fill') ? m : 'stretch',
      Array.isArray(a) && a[0] > 0 && a[1] > 0 ? a[0] / a[1] : 0);
  };
  VG.aspectForget = function (box) {
    if (arWatch) arWatch.unobserve(box);
    arState.delete(box);
  };
  // A video tile's digital zoom, as the screen's (ui_zoom.c), for Live
  // and Playback alike: the wheel zooms about the point under the
  // pointer, which stays there (3 notches double, up to 8x); dragged while
  // zoomed, the picture follows; two fingers pinch (and move it); one
  // finger moves it while zoomed; a chip ("2.0x") shows it, a click on it
  // is the whole picture again. The zoom is the tile's CSS variable --dz,
  // which its video and the software decoder's canvas take (app.css), so
  // a canvas made later is zoomed too. o.allowed(): whether it may zoom
  // now (on a touch screen: one camera only). A press that moved is not
  // a click on the tile.
  const DZ_MAX = 8, DZ_NOTCH = 3;
  VG.zoomable = function (el, o) {
    o = o || {};
    // the scale, and the picture's corner in fractions of the tile (0 .. 1 - s):
    // a tile resized (a phone turned) keeps the same part in view
    const z = { s: 1, x: 0, y: 0 };
    const chip = h('button.dzchip.hidden', { type: 'button', title: T('The whole picture again') });
    chip.addEventListener('click', (e) => { e.stopPropagation(); set(1, 0, 0); });
    chip.addEventListener('dblclick', (e) => e.stopPropagation());
    chip.addEventListener('pointerdown', (e) => e.stopPropagation());
    el.appendChild(chip);
    // kept inside: the picture's edges never come inside the tile; back to
    // 1x only when zooming out near it (small steps in add up)
    function set(s, x, y) {
      s = Math.max(1, Math.min(DZ_MAX, s));
      if (s < 1.02 && s < z.s) { s = 1; x = 0; y = 0; }
      z.s = s;
      z.x = Math.min(0, Math.max(1 - s, x));
      z.y = Math.min(0, Math.max(1 - s, y));
      // percentages of the video's box, the tile's size
      // (at 1x an identity, not 'none': the camera's shape comes after it, app.css)
      el.style.setProperty('--dz', s === 1 ? 'translate(0px, 0px)' : 'translate(' + (z.x * 100) + '%, ' + (z.y * 100) + '%) scale(' + s + ')');
      chip.textContent = s.toFixed(1) + 'x';
      chip.classList.toggle('hidden', s < 1.05);
      el.classList.toggle('zoomed', s > 1);
    }
    // the picture point under a (tile fractions) at scale s comes under b, now at scale s2
    function move(a, b, s2) {
      const ix = (a[0] - z.x) / z.s, iy = (a[1] - z.y) / z.s;
      set(s2, b[0] - ix * s2, b[1] - iy * s2);
    }
    const local = (e) => { const r = el.getBoundingClientRect(); return [(e.clientX - r.left) / (r.width || 1), (e.clientY - r.top) / (r.height || 1)]; };
    const ok = () => !o.allowed || o.allowed();
    el.addEventListener('wheel', (e) => {
      if (!ok()) return;
      e.preventDefault();
      const p = local(e);
      // a notch is 100 pixels, 3 lines or 0.3 of a page (a touchpad's are smaller)
      const notches = -e.deltaY / (e.deltaMode === 1 ? 3 : e.deltaMode === 2 ? 0.3 : 100);
      move(p, p, Math.max(1, Math.min(DZ_MAX, z.s * Math.pow(2, notches / DZ_NOTCH))));
    }, { passive: false });
    const pts = new Map();
    let pinch = null, moved = 0;
    el.addEventListener('pointerdown', (e) => {
      if (e.pointerType === 'mouse' && e.button !== 0) return;
      if (e.target.closest('button, select, input, a, .tpanel, .btns, .ptz')) return;
      pts.set(e.pointerId, local(e));
      if (pts.size === 1) moved = 0;
      pinch = null;
      // a zoomed picture dragged by the mouse follows it out of the tile and back
      if (e.pointerType === 'mouse' && z.s > 1) { try { el.setPointerCapture(e.pointerId); } catch (x) { /* not a live pointer */ } }
    });
    el.addEventListener('pointermove', (e) => {
      const was = pts.get(e.pointerId);
      if (!was) return;
      const p = local(e);
      pts.set(e.pointerId, p);
      const r = el.getBoundingClientRect();
      if (pts.size >= 2) {
        if (!ok()) return;
        const [a, b] = [...pts.values()];
        const mid = [(a[0] + b[0]) / 2, (a[1] + b[1]) / 2], d = Math.hypot((a[0] - b[0]) * r.width, (a[1] - b[1]) * r.height);
        // the picture point under the fingers' middle stays under it as they spread and move
        if (pinch && pinch.d > 0) move(pinch.mid, mid, z.s * d / pinch.d);
        pinch = { d, mid };
        moved += 10;
        return;
      }
      if (z.s > 1 && ok()) {
        moved += Math.abs(p[0] - was[0]) * r.width + Math.abs(p[1] - was[1]) * r.height;
        set(z.s, z.x + p[0] - was[0], z.y + p[1] - was[1]);
      }
    });
    const up = (e) => { pts.delete(e.pointerId); pinch = null; };
    for (const ev of ['pointerup', 'pointercancel', 'lostpointercapture']) el.addEventListener(ev, up);
    // a pointer leaving the tile is let go unless it is held (captured, a drag)
    el.addEventListener('pointerleave', (e) => { if (!el.hasPointerCapture || !el.hasPointerCapture(e.pointerId)) up(e); });
    // a drag's or a pinch's end is not a click on the tile (a button's click, the chip's, still is)
    el.addEventListener('click', (e) => {
      if (moved > 8 && !e.target.closest('button, select, input, a')) { e.stopPropagation(); e.preventDefault(); }
      moved = 0;
    }, true);
    return { reset: () => set(1, 0, 0), factor: () => z.s };
  };
  // Local time as the recorder's files name it: 20261128-153101.
  VG.stamp = (d) => { const p = (n) => String(n).padStart(2, '0'); d = d || new Date();
    return d.getFullYear() + p(d.getMonth() + 1) + p(d.getDate()) + '-' + p(d.getHours()) + p(d.getMinutes()) + p(d.getSeconds()); };
  VG.get = async function (path) { const r = await VG.api('GET', path); if (!r.ok) throw new Error(VG.why(r)); return r.data; };
  // The error in the API's own words, to decide by.
  VG.whyEn = (r) => (r.data && (r.data.errorEn || r.data.error)) || '';
  VG.why = (r) => (r.data && (VG.whyEn(r) === 'permission denied' && r.data.needs ? T('permission denied: needs {0}', r.data.needs) : r.data.error)) ||
    (r.status ? T('HTTP {0}', r.status) : T('no answer'));
  // A job (202 {"job": n}) followed to its end.
  VG.job = async function (id, onStep) {
    for (;;) {
      await new Promise((res) => setTimeout(res, 700));
      const r = await VG.api('GET', '/jobs/' + id);
      if (!r.ok) return r.data || {};
      if (onStep) onStep(r.data);
      if (r.data.state === 'done' || r.data.state === 'failed') return r.data;
    }
  };

  // A question in the page, for what cannot be undone: a warning, what is
  // asked (`body`, nodes), a red button (`yes`) and Cancel, which has the
  // focus so that Enter does not destroy anything by accident. Never a
  // word typed to confirm. Resolves true for the red button, else false.
  // `safe`: a choice that destroys nothing, its button not red and with the
  // focus; `alt`: another way, a plain button (resolves 'alt').
  VG.ask = function (opt) {
    return new Promise((done) => {
      const yes = h(opt.safe ? 'button.primary' : 'button.danger.solid', { type: 'button' }, opt.yes || 'OK');
      const alt = opt.alt ? h('button', { type: 'button', on: { click: () => end('alt') } }, opt.alt) : null;
      const no = h('button', { type: 'button' }, T('Cancel'));
      const box = h(opt.safe ? 'div.ask.safe' : 'div.ask', { role: 'dialog', 'aria-modal': 'true' }, h('h3', opt.title || ''), opt.body || null,
        h('div.acts', no, alt, yes));
      const veil = h('div.veil', box);
      const end = (v) => { veil.remove(); document.removeEventListener('keydown', key); done(v); };
      const key = (e) => { if (e.key === 'Escape') end(false); };
      yes.onclick = () => end(true);
      no.onclick = () => end(false);
      document.addEventListener('keydown', key);
      document.body.appendChild(veil);
      (opt.safe ? yes : no).focus();
    });
  };

  // Exit, as the screen's (ui_session.c): Logout; Reboot and Shutdown
  // for a group with the system permission, each asked first; Cancel.
  VG.exit = function () {
    const veil = h('div.veil');
    const end = () => { veil.remove(); document.removeEventListener('keydown', key); };
    const key = (e) => { if (e.key === 'Escape') end(); };
    const power = (what, label) => async () => {
      end();
      if (!(await VG.ask({ title: what === 'reboot' ? T('Reboot the recorder?') : T('Shut down the recorder?'), yes: label,
        body: h('p', what === 'reboot' ? T('vigild closes the recordings, syncs the disks, then the board starts again. This page goes with it.')
          : T('vigild closes the recordings, syncs the disks, then the board turns off. This page goes with it.')) }))) return;
      const r = await VG.api('POST', '/system/' + what);
      VG.toast(r.ok ? label + '…' : VG.why(r), r.ok ? 'ok' : 'bad');
    };
    const logout = async () => {
      end();
      await fetch('/logout', { method: 'POST', headers: { 'X-Vigil-Request': '1' } }).catch(() => null);
      location.href = '/login';
    };
    const sys = VG.can('system');
    const box = h('div.ask.exit', { role: 'dialog', 'aria-modal': 'true' }, h('h3', T('Exit')),
      h('div.acts',
        h('button', { type: 'button', on: { click: logout } }, T('Logout')),
        sys ? h('button', { type: 'button', on: { click: power('reboot', T('Reboot')) } }, T('Reboot')) : null,
        sys ? h('button.danger', { type: 'button', on: { click: power('shutdown', T('Shutdown')) } }, T('Shutdown')) : null,
        h('button', { type: 'button', on: { click: end } }, T('Cancel'))));
    veil.appendChild(box);
    document.addEventListener('keydown', key);
    document.body.appendChild(veil);
    box.querySelector('button').focus();
  };

  // A screen as the on-screen UI draws its settings (ui_settings.c): a
  // header with Back and where this is ("Storage > Basic"), a column of
  // the screen's sub-pages on the left, the page on the right. A page's
  // Save and Cancel (.acts.sticky) show in the header, at its right, as
  // the screen's do (app.css). opt: {crumbs: [..], back: '#/...',
  // side: [{href, title, icon, cur, dim}]}; returns {root, pane, head}.
  VG.frame = function (el, opt) {
    const side = opt.side || [];
    const crumbs = [];
    (opt.crumbs || []).forEach((c, i) => { if (i) crumbs.push(icon('next')); crumbs.push(h('span', { title: c }, c)); });
    const head = h('div.shead', opt.back ? h('a.back', { href: opt.back }, icon('back'), T('Back')) : null, h('h1', crumbs));
    const pane = h('div.pane');
    const aside = side.length > 1 ? h('aside', side.map((x) => {
      const a = h('a', { href: x.href, title: x.dim ? T('not available yet') : '' }, x.icon ? icon(x.icon) : null, h('span', x.title));
      if (x.cur) { a.classList.add('cur'); a.setAttribute('aria-current', 'page'); }
      if (x.dim) a.classList.add('dim');
      return a;
    })) : null;
    const root = h('div.set' + (aside ? '' : '.wide'), head, aside, pane);
    el.appendChild(root);
    if (aside && window.innerWidth <= 720) {
      const cs = aside.querySelector('a.cur');
      if (cs && cs.scrollIntoView) cs.scrollIntoView({ inline: 'center', block: 'nearest' });
    }
    return { root, pane, head };
  };

  VG.toast = function (text, kind) {
    const t = h('div', { class: kind || '' }, text);
    document.getElementById('toast').appendChild(t);
    setTimeout(() => t.remove(), kind === 'bad' ? 6000 : 3000);
  };

  // ---- dates and times --------------------------------------------------------------
  // As chosen in System > General (ui.date_format, ui.time_format), on every
  // page, written and typed (ui_fmt.c on the screen): /session says them
  // first, then each status. `t`: a Date, or Unix seconds.
  const p2 = (n) => String(n).padStart(2, '0');
  const at = (t) => (t instanceof Date ? t : new Date(t * 1000));
  const F = VG.fmt = {
    order: 'YYYY-MM-DD', h12: false,
    set(o) {
      if (!o || !o.date || (o.date === F.order && (o.time === '12h') === F.h12)) return false;
      F.order = o.date;
      F.h12 = o.time === '12h';
      document.body.classList.toggle('h12', F.h12);
      return true;
    },
    ymd(y, m, d) {
      const v = { YYYY: String(y).padStart(4, '0'), MM: p2(m), DD: p2(d) };
      return (y == null ? F.order.replace(/^YYYY.|.YYYY$/, '') : F.order).replace(/YYYY|MM|DD/g, (k) => v[k]);
    },
    hms(h, m, s) {
      const t = (F.h12 ? String(h % 12 || 12) : p2(h)) + ':' + p2(m) + (s == null ? '' : ':' + p2(s));
      return F.h12 ? t + '\u00a0' + (h % 24 < 12 ? T('AM') : T('PM')) : t;
    },
    date(t) { const d = at(t); return F.ymd(d.getFullYear(), d.getMonth() + 1, d.getDate()); },
    day(t) { const d = at(t); return F.ymd(null, d.getMonth() + 1, d.getDate()); },       // where the year is plain
    time(t, secs = true) { const d = at(t); return F.hms(d.getHours(), d.getMinutes(), secs ? d.getSeconds() : null); },
    dt(t, secs = true) { return F.date(t) + '  ' + F.time(t, secs); },
    min(m) { return F.hms(Math.floor(m / 60), m % 60); },                                 // minutes into the day
    hour(h) { return F.h12 ? (h % 12 || 12) + '\u00a0' + (h % 24 < 12 ? T('AM') : T('PM')) : p2(h); },
    // the recorder's own local time, "YYYY-MM-DD HH:MM[:SS]", in its zone
    local(s) { const v = String(s).match(/\d+/g).map(Number); return F.ymd(v[0], v[1], v[2]) + '  ' + F.hms(v[3], v[4], v[5]); },
    iso(t) { const d = at(t); return d.getFullYear() + '-' + p2(d.getMonth() + 1) + '-' + p2(d.getDate()); },
    // A date typed, in the chosen order or ISO's: "YYYY-MM-DD", or null.
    readDate(s) {
      const m = /^\s*(\d{1,4})[-./](\d{1,2})[-./](\d{1,4})\s*$/.exec(s);
      if (!m) return null;
      const v = m[1].length === 4 ? [m[1], m[2], m[3]] : m[3].length !== 4 ? null : F.order[0] === 'M' ? [m[3], m[1], m[2]] : [m[3], m[2], m[1]];
      if (!v) return null;
      const d = new Date(+v[0], v[1] - 1, +v[2]);
      return d.getMonth() === v[1] - 1 && d.getDate() === +v[2] ? F.iso(d) : null;
    },
    // A time typed, HH:MM[:SS] or HHMM[SS], with AM or PM or in 24 hours:
    // seconds into the day, or null.
    readTime(s) {
      const m = /^\s*(\d{1,2})(?:[:.-](\d{1,2})(?:[:.-](\d{1,2}))?)?\s*(\D*?)\s*$/.exec(s) || /^\s*(\d\d)(\d\d)(\d\d)?\s*(\D*?)\s*$/.exec(s);
      if (!m) return null;
      const w = m[4].toLowerCase(), pm = w === 'pm' || m[4] === T('PM'), am = w === 'am' || m[4] === T('AM');
      let h = Number(m[1]);
      if (m[4] && !am && !pm) return null;
      if (am || pm) { if (h < 1 || h > 12) return null; h = h % 12 + (pm ? 12 : 0); }
      const mi = Number(m[2] || 0), sec = Number(m[3] || 0);
      return h > 23 || mi > 59 || sec > 59 ? null : h * 3600 + mi * 60 + sec;
    },
    hint(secs) { return F.hms(14, 30, secs ? 0 : null); },
    // A field for a time: .seconds, those into the day, or null.
    timeField(sec, secs) {
      const el = h('input.tfield', { type: 'text', spellcheck: 'false', autocomplete: 'off', placeholder: F.hint(secs) });
      const show = (v) => F.hms(Math.floor(v / 3600), Math.floor(v / 60) % 60, secs ? v % 60 : null);
      Object.defineProperty(el, 'seconds', { get: () => F.readTime(el.value), set: (v) => { el.value = v == null ? '' : show(v); } });
      el.seconds = sec;
      el.addEventListener('change', () => { if (el.seconds != null) el.seconds = el.seconds; el.classList.toggle('bad', el.seconds == null); });
      return el;
    },
    // A field for a date, typed or picked in the browser's calendar (whose
    // own field shows the browser's format, whatever is chosen here):
    // .value is ISO, as <input type="date">'s; 'change' when it is another.
    dateField(iso) {
      const txt = h('input', { type: 'text', spellcheck: 'false', autocomplete: 'off', placeholder: F.date(new Date()) });
      const nat = h('input', { type: 'date', tabindex: '-1', 'aria-hidden': 'true' });
      const el = h('span.dfield', txt, h('button.icon-btn', { type: 'button', title: T('Calendar'), on: { click: () => {
        try { nat.showPicker(); } catch (e) { nat.focus(); }
      } } }, icon('calendar')), nat);
      const show = () => { txt.value = nat.value ? F.date(new Date(nat.value + 'T00:00:00')) : ''; txt.classList.remove('bad'); };
      const said = () => el.dispatchEvent(new Event('change'));
      txt.addEventListener('change', (e) => {
        e.stopPropagation();
        const v = F.readDate(txt.value);
        if (!v) { txt.classList.add('bad'); VG.toast(T('Type a date as {0}', F.date(new Date())), 'bad'); return; }
        nat.value = v;
        show();
        said();
      });
      nat.addEventListener('change', (e) => { e.stopPropagation(); show(); said(); });
      Object.defineProperty(el, 'value', { get: () => nat.value, set: (v) => { nat.value = v; show(); } });
      el.value = iso;
      return el;
    },
  };

  // ---- the clock -------------------------------------------------------------------
  // The recorder's, as its screen shows it in every header: the status's
  // `time` and how far the browser's clock is from it.
  let skew = 0;
  function clock() {
    const c = document.getElementById('clock');
    if (!c) return;
    c.textContent = F.dt(new Date(Date.now() + skew));
  }
  VG.on('status', (st) => { if (st && st.time) skew = st.time * 1000 - Date.now(); if (st) F.set(st.formats); clock(); });

  // ---- pushed status and events --------------------------------------------------
  let ws = null, wsRetry = 0;
  // The bar's left end, a link to the menu, as the screen's main menu has
  // it: OpenIPC's mark, what the recorder is and which one it is
  // (System > General). A long name ends in dots, whole in its tooltip.
  function brand(s) {
    const n = document.getElementById('host');
    n.textContent = n.title = s.hostname || '';
    document.getElementById('kind').textContent = s.platform && s.platform.capture_inputs ? T('DVR') : T('NVR');
  }

  function statusWs() {
    if (!VG.can('live')) return;
    ws = new WebSocket((location.protocol === 'https:' ? 'wss://' : 'ws://') + location.host + '/api/v1/ws');
    ws.onopen = () => { wsRetry = 0; VG.emit('ws-open'); };
    ws.onmessage = (e) => {
      let m;
      try { m = T.data(JSON.parse(e.data)); } catch (err) { return; }
      if (m.type === 'status') {
        VG.status = m.data;
        brand(m.data);
      }
      VG.emit(m.type, m.data);
    };
    ws.onclose = () => {
      ws = null;
      fetch('/session', { cache: 'no-store' }).then((r) => {
        if (r.status === 401) { location.href = '/login'; return; }
        setTimeout(statusWs, Math.min(10, 1 << Math.min(wsRetry++, 4)) * 1000);
      }).catch(() => setTimeout(statusWs, 5000));
    };
  }

  // ---- pages and routes ------------------------------------------------------------
  // VG.page({id, title, icon, nav: 'main' | false, order, perm, probe,
  //          render(el, args) -> optional cleanup function})
  // `probe`: an API path whose 404 means the feature is not in this
  // vigild; the entry then shows "not available yet". A page registered
  // again with the same id replaces the first (a feature branch's real
  // page replaces the placeholder below).
  VG.page = function (p) {
    const old = VG.pages[p.id];
    VG.pages[p.id] = Object.assign({ nav: 'main', order: 50 }, old && old.placeholder ? { probe: old.probe } : {}, p);
    if (started) { buildNav(); probe(VG.pages[p.id]); if (cur && cur.id === p.id) route(); }
  };

  // What other branches deliver: placeholders until their page is here.
  function later(id, title, ic, perm, probe, what, order) {
    VG.page({
      id, title, icon: ic, perm, probe, order, placeholder: true,
      render(el) {
        const avail = VG.pages[id].avail;
        el.appendChild(h('div.na-page', icon(ic),
          h('h2', title),
          h('p', avail ? T('This recorder\'s API has it, but its web page is not built in yet.') : T('Not available yet: {0}', what)),
          VG.me.console ? h('p', T('The '), h('a', { href: '#/console' }, T('Console')), T(' (the recorder\'s own screen) may have it.')) : null));
      },
    });
  }

  // ---- the main menu -----------------------------------------------------------------
  // As on the screen (ui_menu.c): six cards, then MANAGEMENT's five
  // settings screens, each a link.
  const CARDS = [
    ['playback', T('PLAYBACK'), T('View, search and play recorded video.'), '#/playback', 'playback', '--vg-color-icon-playback', 'play'],
    ['ai', T('AI'), T('View, search and play back smart events.'), '#/settings/ai/events', 'playback', '--vg-color-icon-ai', 'ai'],
    ['alarm', T('EVENTS'), T('Live alarms, camera, recorder and system events.'), '#/settings/alarm/live', 'live', '--vg-color-icon-alarm', 'alarm'],
    ['operation', T('OPERATION'), T('System information; update, configuration import and export.'), '#/settings/operation', null, '--vg-color-icon-operation', 'operation'],
    ['backup', T('BACKUP'), T('Search and back up video files.'), '#/settings/backup/search', 'backup', '--vg-color-icon-backup', 'backup'],
    ['display', T('DISPLAY'), T('Display settings and OSD.'), '#/settings/display', 'system', '--vg-color-icon-display', 'display'],
  ];
  const MGMT = [[T('CAMERA'), '#/settings/camera', 'cctv'], [T('NETWORK'), '#/settings/network', 'network'],
    [T('STORAGE'), '#/settings/storage', 'storage'], [T('SYSTEM'), '#/settings/system', 'settings'], [T('ACCOUNT'), '#/settings/account', 'user']];
  VG.page({
    id: 'menu', title: T('Menu'), icon: 'menu', order: 5,
    render(el) {
      const cards = CARDS.map(([id, t, text, href, perm, color, ic]) => {
        const p = VG.pages[id];
        const off = (perm && !VG.can(perm)) || (p && p.avail === false);
        const a = h('a.card', { href, title: off ? (perm && !VG.can(perm) ? T('Your group has no {0} permission', perm) : T('Not in the web interface yet')) : '' },
          h('span.ic', { style: { color: 'var(' + color + ')' } }, icon(ic)), h('span.tx', h('b', t), h('span', text)));
        if (off) a.classList.add('off');
        return a;
      });
      el.appendChild(h('div.menu', h('div.cards', cards), h('h3', T('MANAGEMENT')),
        h('div.mgmt', MGMT.map(([t, href, ic]) => h('a', { href }, icon(ic), t)))));
    },
  });

  const main = () => document.getElementById('main');

  function allowed(p) { return !p.perm || VG.can(p.perm); }

  function buildNav() {
    const nav = document.getElementById('nav');
    nav.textContent = '';
    const list = Object.values(VG.pages).filter((p) => p.nav && allowed(p) && p.avail !== 'hidden' && !(p.hidden && p.hidden()))
      .sort((a, b) => a.order - b.order);
    for (const p of list) {
      const a = h('a', { href: '#/' + p.id, title: p.title + (p.avail === false ? T(': not available yet') : '') },
        icon(p.icon), h('span', p.title));
      if (p.avail === false) a.classList.add('na');
      if (cur && (cur.id === p.id || cur.navAs === p.id)) a.classList.add('cur');
      nav.appendChild(a);
    }
  }

  // Which features this vigild has: a 404 is "not yet", a 403 "not for
  // this user" (hidden), anything else is there.
  async function probe(p) {
    if (!p.probe || !allowed(p)) return;
    const r = await VG.api('GET', p.probe);
    p.avail = r.status === 404 || r.status === 0 ? false : r.status === 403 ? 'hidden' : true;
    buildNav();
    if (cur && cur.id === 'menu') route();         // its cards say what is not here
  }

  // Routes that moved (a bookmark of an older page): fn(parts) -> the
  // route now, or null. The old one is replaced in the history.
  VG.aliases = [];
  // Alarm is a settings screen as on the recorder (alarm.js).
  VG.aliases.push((parts) => (parts[0] === 'alarm' ? '#/settings/alarm/' + (parts[1] ? parts.slice(1).map(encodeURIComponent).join('/') : 'live') : null));
  // ... AI (ai.js) ...
  VG.aliases.push((parts) => (parts[0] === 'ai' ? '#/settings/ai/' + (parts[1] ? parts.slice(1).map(encodeURIComponent).join('/') : 'events') : null));
  // ... whose Detection moved into the camera form and Statistics became Activity ...
  VG.aliases.push((parts) => (parts[0] === 'settings' && parts[1] === 'ai' && parts[2] === 'detection' ? '#/camset/1/detection'
    : parts[0] === 'settings' && parts[1] === 'ai' && parts[2] === 'stats' ? '#/settings/ai/activity' : null));
  // ... and Backup (backup.js).
  VG.aliases.push((parts) => (parts[0] === 'backup' ? '#/settings/backup/' + (parts[1] ? parts.slice(1).map(encodeURIComponent).join('/') : 'search') : null));
  // A recording opened from a page's result (AI's searches): Playback has a
  // Back to it then (VG.from), and the page, opened again from there by that
  // Back or the browser's, gets what it gave to keep (VG.kept) and is
  // scrolled to where it was.
  let from = null, was = '';
  VG.from = VG.kept = null;
  const scrollers = () => [main(), main().querySelector('.pane')];
  VG.playFrom = (play, keep) => {
    from = { hash: location.hash, play, keep: keep || null, tops: scrollers().map((e) => (e ? e.scrollTop : 0)),
      crumbs: [...main().querySelectorAll('.shead h1 span')].map((e) => e.textContent) };
    VG.go(play);
  };
  // The results come after the page: tried until they reach so far down, 5 s
  // at most, or until the user scrolls or presses something.
  function scrollBack(tops) {
    let left = 50;
    const evs = ['wheel', 'pointerdown', 'keydown'];
    const end = () => { clearInterval(iv); evs.forEach((n) => document.removeEventListener(n, end, true)); };
    const iv = setInterval(() => {
      if (!VG.kept || VG.kept.tops !== tops) { end(); return; }
      const all = scrollers().map((e, i) => { if (e && tops[i]) e.scrollTop = tops[i]; return !tops[i] || (e && Math.abs(e.scrollTop - tops[i]) < 2); });
      if (all.every(Boolean) || !--left) end();
    }, 100);
    evs.forEach((n) => document.addEventListener(n, end, true));
  }
  function route() {
    const parts = location.hash.replace(/^#\/?/, '').split('/').filter(Boolean).map(decodeURIComponent);
    for (const fn of VG.aliases) {
      const to = fn(parts);
      if (to) { location.replace(to); return; }
    }
    const p = VG.pages[parts[0]];
    if (!p) {
      // the live view when this user may open it (the bar puts Menu first,
      // but Live is where a login lands), else the first page in the bar
      const open = Object.values(VG.pages).filter((x) => x.nav && allowed(x) && !x.placeholder);
      const first = open.find((x) => x.id === 'live') || open.sort((x, y) => x.order - y.order)[0];
      if (first) { location.replace('#/' + first.id); return; }
    }
    VG.from = from && location.hash === from.play ? from : null;
    VG.kept = from && location.hash === from.hash && was === from.play ? from : null;
    was = location.hash;
    if (cleanup) { try { cleanup(); } catch (e) { console.error(e); } cleanup = null; }
    const el = main();
    el.textContent = '';
    cur = p;
    buildNav();
    if (!p) { el.appendChild(h('div.na-page', h('h2', T('Nothing here')))); return; }
    if (!allowed(p)) {
      el.appendChild(h('div.na-page', h('h2', p.title), h('p', T('Your group has no {0} permission.', p.perm))));
      return;
    }
    document.title = p.title + ' - vigil';
    const r = p.render(el, parts.slice(1));
    cleanup = typeof r === 'function' ? r : null;
    if (VG.kept) scrollBack(VG.kept.tops);
  }
  VG.go = (hash) => { if (location.hash === hash) route(); else location.hash = hash; };
  VG.route = route;

  async function start() {
    const r = await fetch('/session', { cache: 'no-store' });
    if (r.status === 401) { location.href = '/login'; return; }
    VG.me = await r.json();
    F.set(VG.me.formats);
    document.getElementById('user').textContent = VG.me.user;
    document.getElementById('user').before(icon('user'));
    document.getElementById('exit').onclick = VG.exit;
    // the browser's language: its own choice, else the recorder's
    const lang = document.getElementById('lang');
    for (const [k, n] of [['', T('Auto')]].concat(T.langs)) lang.appendChild(h('option', { value: k }, n));
    lang.value = T.chosen();
    lang.onchange = () => T.choose(lang.value);
    T.page(document.getElementById('top'));
    setInterval(clock, 1000);
    started = true;
    statusWs();
    // The first status, before the WebSocket's.
    if (VG.can('live')) VG.api('GET', '/status').then((s) => { if (s.ok && !VG.status) { VG.status = s.data; VG.emit('status', s.data); brand(s.data); } });
    window.addEventListener('hashchange', route);
    route();
    for (const p of Object.values(VG.pages)) probe(p);
  }
  // after the other files' pages (all scripts are deferred, in order)
  document.addEventListener('DOMContentLoaded', () => { start().catch((e) => { main().textContent = T('Cannot start: {0}', e); }); });
})();
