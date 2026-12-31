#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Render the UI's icons from SVG into LVGL images.

  scripts/gen-icons.py           write src/ui/icons.c and src/ui/icons.h
  scripts/gen-icons.py --check   exit 1 if they are out of date (ctest)

The sources, but for OpenIPC's mark (src/api/web/logo.svg), are Tabler
Icons (MIT, src/ui/icons/LICENSE), outline icons on
a 24x24 grid drawn with a stroke. Each is rendered at the size it is shown
at into an LVGL A8 image (alpha only): one byte a pixel, coloured when it
is drawn (image_recolor, from the design tokens), which costs a quarter of
ARGB8888 and lets one image serve any colour.

Rendering takes librsvg and cairo (the shared libraries, through ctypes;
no Python packages). The check needs neither: icons.c records a hash of
each source and of the rendering parameters, and --check compares those,
so it runs anywhere and does not depend on a librsvg version's
anti-aliasing.

The on-screen UI has a size (display.ui_scale): each icon is also rendered
at that share of its size for every smaller UI size theme.json lists
(font_scaled: 90, 80, 70 %), rounded as UI_PX rounds, so an icon stays as
sharp as the text beside it; ui_icon_at picks the one for the UI's size.
"""
import json
import ctypes
import ctypes.util
import hashlib
import os
import re
import sys

TOP = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(TOP, "src", "ui", "icons")
OUT_C = os.path.join(TOP, "src", "ui", "icons.c")
OUT_H = os.path.join(TOP, "src", "ui", "icons.h")
VERSION = 2                     # bump when the rendering changes


def ui_scales():
    """The UI's sizes in percent, largest first (100, then theme.json's)."""
    with open(os.path.join(TOP, "src", "ui", "theme.json"), encoding="utf-8") as f:
        t = json.load(f)
    return [100] + sorted((int(p) for p in t.get("font_scaled", {})), reverse=True)


SCALES = ui_scales()


def dims(size):
    """An icon's width and height: size is the side of a square, or both."""
    return size if isinstance(size, tuple) else (size, size)


def scaled(size, pct):
    """size at pct %, as ui_px rounds it."""
    if isinstance(size, tuple):
        return tuple(scaled(x, pct) for x in size)
    return (size * pct + 50) // 100

# C name, source, size in pixels (a square's side, or width and height),
# stroke width (in the 24-unit grid)
ICONS = [
    ("playback", "player-play.svg", 96, 1.5),
    ("ai", "brain.svg", 96, 1.5),
    ("alarm", "urgent.svg", 96, 1.5),
    ("operation", "gauge.svg", 96, 1.5),
    ("backup", "database-export.svg", 96, 1.5),
    ("display", "device-desktop.svg", 96, 1.5),
    ("camera", "device-cctv.svg", 28, 2),
    ("network", "network.svg", 28, 2),
    ("storage", "database.svg", 28, 2),
    ("system", "settings.svg", 28, 2),
    ("account", "user-circle.svg", 28, 2),
    # On the video tiles: what the channel is doing, and an empty slot.
    ("rec", "player-record-filled.svg", 20, 2),
    ("ev_motion", "activity.svg", 20, 2.25),
    ("ev_human", "walk.svg", 20, 2.25),
    ("ev_face", "face-id.svg", 20, 2.25),
    ("ev_vehicle", "car.svg", 20, 2.25),
    ("ev_line", "arrow-bar-both.svg", 20, 2.25),
    ("ev_intrusion", "fence.svg", 20, 2.25),
    ("ev_video_loss", "video-off.svg", 20, 2.25),
    ("ev_tamper", "eye-off.svg", 20, 2.25),
    ("ev_alarm_in", "bell-bolt.svg", 20, 2.25),
    ("ev_other", "alert-triangle.svg", 20, 2.25),
    ("ev_animal", "paw.svg", 20, 2.25),
    ("ev_loiter", "hourglass.svg", 20, 2.25),
    ("slow_link", "antenna-bars-2.svg", 20, 2.5),
    ("add", "plus.svg", 20, 2),
    ("audio", "volume.svg", 20, 2.25),
    ("talk", "microphone.svg", 20, 2.25),
    # A tile's toolbar (shown while the pointer is on it), and its quick playback.
    ("tb_quick", "history.svg", 20, 2.25),
    ("tb_snapshot", "camera.svg", 20, 2.25),
    ("tb_mute", "volume-off.svg", 20, 2.25),
    ("tb_back30", "rewind-backward-30.svg", 20, 2),
    ("tb_fwd30", "rewind-forward-30.svg", 20, 2),
    ("tb_pause", "player-pause.svg", 20, 2.25),
    ("tb_play", "player-play.svg", 20, 2.25),
    ("tb_close", "x.svg", 20, 2.25),
    # a tile's digital zoom (ui_zoom.c): its chip
    ("zoom", "zoom-in.svg", 20, 2.25),
    # The Channels page: its two panes.
    ("search", "search.svg", 24, 2),
    ("channels", "device-cctv.svg", 24, 2),
    # ... their tables' rows: a channel's Op (edit, delete, or add on an
    # empty one), Diag and the camera's own settings, a device's Preview
    ("row_edit", "pencil.svg", 18, 2),
    ("row_delete", "trash.svg", 18, 2),
    ("row_add", "plus.svg", 18, 2.25),
    ("row_diag", "activity-heartbeat.svg", 18, 2),
    ("row_preview", "player-play.svg", 18, 2),
    ("btn_key", "key.svg", 16, 2),       # Set password, on its button
    ("btn_wand", "wand.svg", 16, 2),     # Auto add all
    ("row_camset", "adjustments-horizontal.svg", 18, 2),
    # ... and its order: up, down
    ("row_up", "arrow-up.svg", 18, 2),
    ("row_down", "arrow-down.svg", 18, 2),
    # the settings screens' left panes
    ("nav_ethernet", "network.svg", 22, 2),
    ("nav_image", "aperture.svg", 22, 2),
    ("nav_encoding", "gauge.svg", 22, 2),
    ("nav_light", "bulb.svg", 22, 2),
    ("nav_wifi", "wifi.svg", 22, 2),
    ("nav_lte", "antenna-bars-5.svg", 22, 2),
    ("nav_ddns", "world-www.svg", 22, 2),
    ("nav_upnp", "router.svg", 22, 2),
    ("nav_smtp", "mail.svg", 22, 2),
    ("nav_telegram", "brand-telegram.svg", 22, 2),
    ("nav_webhook", "webhook.svg", 22, 2),
    ("nav_alarm", "bell-ringing.svg", 22, 2),
    ("nav_p2p", "cloud-network.svg", 22, 2),
    ("nav_plugins", "puzzle.svg", 22, 2),
    ("nav_rtmp", "broadcast.svg", 22, 2),
    ("nav_qos", "traffic-lights.svg", 22, 2),
    ("nav_lldp", "sitemap.svg", 22, 2),
    ("nav_ports", "plug-connected.svg", 22, 2),
    ("nav_basic", "device-floppy.svg", 22, 2),
    ("nav_schedule", "calendar-time.svg", 22, 2),
    ("nav_rec_mode", "adjustments-horizontal.svg", 22, 2),
    ("nav_disks", "server-2.svg", 22, 2),
    ("nav_maint", "stethoscope.svg", 22, 2),
    ("nav_quota", "chart-pie.svg", 22, 2),
    ("nav_nas", "folder-share.svg", 22, 2),
    ("nav_disk_groups", "database.svg", 22, 2),
    ("nav_raid", "stack-2.svg", 22, 2),
    ("nav_general", "settings.svg", 22, 2),
    ("nav_users", "users.svg", 22, 2),
    ("nav_groups", "users-group.svg", 22, 2),
    ("nav_output", "device-desktop.svg", 22, 2),
    ("nav_osd", "clock.svg", 22, 2),
    ("nav_masks", "eye-off.svg", 22, 2),
    ("nav_roi", "focus-2.svg", 22, 2),
    ("nav_cam_events", "device-cctv.svg", 22, 2),
    ("nav_sys_alarms", "alert-triangle.svg", 22, 2),
    ("nav_actions", "bell-bolt.svg", 22, 2),
    # the PTZ panel (ui_ptz.c): its direction pad, lens and preset buttons
    ("ptz_up", "arrow-up.svg", 24, 2.25),
    ("ptz_down", "arrow-down.svg", 24, 2.25),
    ("ptz_left", "arrow-left.svg", 24, 2.25),
    ("ptz_right", "arrow-right.svg", 24, 2.25),
    ("ptz_up_left", "arrow-up-left.svg", 24, 2.25),
    ("ptz_up_right", "arrow-up-right.svg", 24, 2.25),
    ("ptz_down_left", "arrow-down-left.svg", 24, 2.25),
    ("ptz_down_right", "arrow-down-right.svg", 24, 2.25),
    ("ptz_home", "home.svg", 24, 2),
    ("ptz_zoom", "zoom-in.svg", 20, 2),
    ("ptz_focus", "focus-2.svg", 20, 2),
    ("ptz_iris", "aperture.svg", 20, 2),
    ("ptz_minus", "minus.svg", 20, 2.25),
    ("ptz_plus", "plus.svg", 20, 2.25),
    ("ptz_save", "device-floppy.svg", 18, 2),
    ("ptz_edit", "pencil.svg", 18, 2),
    ("ptz_delete", "trash.svg", 18, 2),
    ("ptz_play", "player-play.svg", 18, 2),
    ("ptz_stop", "player-stop.svg", 18, 2),
    ("ptz_close", "x.svg", 20, 2.25),
    ("nav_status", "dashboard.svg", 22, 2),
    ("nav_info", "info-circle.svg", 22, 2),
    ("nav_bitrate", "chart-line.svg", 22, 2),
    ("nav_upgrade", "download.svg", 22, 2),
    ("nav_logs", "file-text.svg", 22, 2),
    ("nav_search", "search.svg", 22, 2),
    ("nav_timelapse", "clock-play.svg", 22, 2),
    ("nav_export", "database-export.svg", 22, 2),
    ("nav_plates", "badge-ad.svg", 22, 2),
    ("nav_summary", "layout-grid.svg", 22, 2),
    ("nav_faces", "face-id.svg", 22, 2),
    ("nav_lost", "focus-2.svg", 22, 2),
    ("nav_ai_events", "brain.svg", 22, 2),
    # the notifications' bell: the main menu's top bar, the live view's bar and corner
    ("bell", "bell.svg", 20, 2.25),
    # PLAYBACK's controls (with tb_play, tb_pause, tb_snapshot, audio and
    # tb_mute); player-play-reverse.svg is player-play.svg mirrored
    ("pb_stop", "player-stop.svg", 20, 2.25),
    ("pb_reverse", "player-play-reverse.svg", 20, 2.25),
    ("pb_prev", "player-skip-back.svg", 20, 2.25),
    ("pb_next", "player-skip-forward.svg", 20, 2.25),
    ("pb_slower", "player-track-prev.svg", 20, 2.25),
    ("pb_faster", "player-track-next.svg", 20, 2.25),
    ("pb_scissors", "scissors.svg", 20, 2.25),
    ("pb_timelapse", "clock-play.svg", 20, 2.25),
    ("pb_save", "device-floppy.svg", 20, 2.25),
    ("pb_filter", "filter.svg", 20, 2.25),
    # OpenIPC's mark in the main menu's bar: the web interface's file
    ("logo", "../../api/web/logo.svg", (87, 24), 0),
]


def source(icon):
    name, file, size, stroke = icon
    with open(os.path.join(SRC, file), "rb") as f:
        svg = f.read()
    return re.sub(rb'stroke-width="[0-9.]+"', b'stroke-width="%g"' % stroke, svg, count=1)


def stamp(icon):
    h = hashlib.sha256(source(icon))
    h.update(repr((VERSION, icon, SCALES)).encode())
    return h.hexdigest()[:16]


class Viewport(ctypes.Structure):
    _fields_ = [("x", ctypes.c_double), ("y", ctypes.c_double),
                ("width", ctypes.c_double), ("height", ctypes.c_double)]


def render(icon, size):
    """Alpha bytes, row by row."""
    w, h = dims(size)
    def lib(name, soname):
        path = ctypes.util.find_library(name) or soname
        return ctypes.CDLL(path)
    rsvg = lib("rsvg-2", "librsvg-2.so.2")
    cairo = lib("cairo", "libcairo.so.2")
    rsvg.rsvg_handle_new_from_data.restype = ctypes.c_void_p
    rsvg.rsvg_handle_new_from_data.argtypes = [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_void_p]
    rsvg.rsvg_handle_render_document.argtypes = [ctypes.c_void_p, ctypes.c_void_p,
                                                 ctypes.POINTER(Viewport), ctypes.c_void_p]
    cairo.cairo_image_surface_create.restype = ctypes.c_void_p
    cairo.cairo_create.restype = ctypes.c_void_p
    cairo.cairo_create.argtypes = [ctypes.c_void_p]
    cairo.cairo_image_surface_get_data.restype = ctypes.POINTER(ctypes.c_uint8)
    cairo.cairo_image_surface_get_data.argtypes = [ctypes.c_void_p]
    cairo.cairo_image_surface_get_stride.argtypes = [ctypes.c_void_p]
    cairo.cairo_surface_flush.argtypes = [ctypes.c_void_p]
    cairo.cairo_destroy.argtypes = [ctypes.c_void_p]
    cairo.cairo_surface_destroy.argtypes = [ctypes.c_void_p]

    svg = source(icon)
    handle = rsvg.rsvg_handle_new_from_data(svg, len(svg), None)
    if not handle:
        sys.exit(f"{icon[1]}: librsvg cannot read it")
    surface = cairo.cairo_image_surface_create(0, w, h)     # CAIRO_FORMAT_ARGB32
    cr = cairo.cairo_create(surface)
    vp = Viewport(0, 0, w, h)
    if not rsvg.rsvg_handle_render_document(ctypes.c_void_p(handle), cr, ctypes.byref(vp), None):
        sys.exit(f"{icon[1]}: librsvg cannot render it")
    cairo.cairo_surface_flush(surface)
    stride = cairo.cairo_image_surface_get_stride(surface)
    data = cairo.cairo_image_surface_get_data(surface)
    # ARGB32 in native (little-endian) order: alpha is the fourth byte.
    alpha = bytes(data[y * stride + x * 4 + 3] for y in range(h) for x in range(w))
    cairo.cairo_destroy(cr)
    cairo.cairo_surface_destroy(surface)
    return alpha


def gen_h():
    out = ["/* SPDX-License-Identifier: GPL-3.0-or-later */",
           "/* icons.h — GENERATED by scripts/gen-icons.py from the SVGs in src/ui/icons",
           " * (Tabler Icons, MIT: src/ui/icons/LICENSE); do not edit. A8 images:",
           " * colour them with the image_recolor style. */",
           "#ifndef ICONS_H", "#define ICONS_H", "", '#include "lvgl.h"', ""]
    for name, file, size, _ in ICONS:
        out.append(f"extern const lv_image_dsc_t ui_icon_{name};{'':<4}/* {'x'.join(map(str, dims(size))) if isinstance(size, tuple) else size} px, {os.path.basename(file)} */")
    sizes = ", ".join(f"{p} %" for p in SCALES[1:])
    out += ["",
            f"/* `icon` (one of the above) rendered for the UI's size `pct` ({sizes}:",
            " * ui_scale.h), the size above at 100 %; any other image as it is. */",
            "const lv_image_dsc_t *ui_icon_at(const lv_image_dsc_t *icon, int pct);",
            "", "#endif /* ICONS_H */"]
    return "\n".join(out) + "\n"


def gen_c():
    out = ["/* SPDX-License-Identifier: GPL-3.0-or-later */",
           "/* icons.c — GENERATED by scripts/gen-icons.py; do not edit. */",
           '#include "icons.h"', ""]

    def image(cname, data, size, static):
        w, h = dims(size)
        out.append(f"static const uint8_t k_{cname}[{w * h}] = {{")
        for i in range(0, len(data), 24):
            out.append("    " + ",".join(f"0x{b:02x}" for b in data[i:i + 24]) + ",")
        out.append("};")
        out.append(f"{'static ' if static else ''}const lv_image_dsc_t {'k_img_' if static else 'ui_icon_'}{cname} = {{")
        out.append("    .header = { .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_A8,")
        out.append(f"                .w = {w}, .h = {h}, .stride = {w} }},")
        out.append(f"    .data_size = sizeof k_{cname},")
        out.append(f"    .data = k_{cname},")
        out.append("};")

    for icon in ICONS:
        name, file, size, _ = icon
        out.append(f"/* stamp {name} {stamp(icon)} */")
        image(name, render(icon, size), size, False)
        for pct in SCALES[1:]:
            image(f"{name}_{pct}", render(icon, scaled(size, pct)), scaled(size, pct), True)
        out.append("")
    out.append(f"static const lv_image_dsc_t *const k_scaled[][{len(SCALES)}] = {{")
    for name, _, _, _ in ICONS:
        out.append("    { " + ", ".join([f"&ui_icon_{name}"] + [f"&k_img_{name}_{p}" for p in SCALES[1:]]) + " },")
    out.append("};")
    out.append(f"static const int k_pct[{len(SCALES)}] = {{ {', '.join(str(p) for p in SCALES)} }};")
    out += ["",
            "const lv_image_dsc_t *ui_icon_at(const lv_image_dsc_t *icon, int pct)",
            "{",
            "    for (unsigned i = 0; i < sizeof k_scaled / sizeof k_scaled[0]; ++i) {",
            "        if (k_scaled[i][0] != icon) continue;",
            "        for (unsigned s = 0; s < sizeof k_pct / sizeof k_pct[0]; ++s)",
            "            if (k_pct[s] == pct) return k_scaled[i][s];",
            "        break;",
            "    }",
            "    return icon;",
            "}", ""]
    return "\n".join(out)


def stamps_in(path):
    if not os.path.exists(path):
        return None
    with open(path, encoding="utf-8") as f:
        return re.findall(r"/\* stamp (\w+) ([0-9a-f]+) \*/", f.read())


def main():
    if "--check" in sys.argv[1:]:
        want = [(icon[0], stamp(icon)) for icon in ICONS]
        stale = []
        if stamps_in(OUT_C) != want:
            stale.append(os.path.relpath(OUT_C, TOP))
        with open(OUT_H, encoding="utf-8") as f:
            if f.read() != gen_h():
                stale.append(os.path.relpath(OUT_H, TOP))
        if stale:
            print("out of date (run scripts/gen-icons.py):", ", ".join(stale))
            return 1
        return 0
    for path, text in ((OUT_H, gen_h()), (OUT_C, gen_c())):
        with open(path, "w", encoding="utf-8") as f:
            f.write(text)
        print("wrote", os.path.relpath(path, TOP))
    return 0


if __name__ == "__main__":
    sys.exit(main())
