#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""End-to-end test of a Dahua camera's settings over its own protocol
(src/core/camset_dahua.c, detect_dahua.c, cam_maint_dahua.c) against
tests/dahua_server.py --settings, which answers as real cameras did.

    dahua_settings_test.py VIGILD DATA_DIR

CAM1 one with infrared and white light, CAM2 a newer one with white light
only, CAM3 and CAM4 the two cameras of a recorder; none has ONVIF. Read; written: one table for one setting, the
rest of it as it was; the streams connected again after a new encoding; a
smaller picture's bitrate; masks; the motion switch; what it is, its log,
a reboot, its defaults table by table; how it was logged in to remembered.
"""
import os
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import urllib.request
from http.server import BaseHTTPRequestHandler, HTTPServer

from dahua_test import HERE, Api, check, failures, free_port, lines, wait_for


def val(d, *k):
    for x in k:
        d = (d or {}).get(x)
    return d.get("value") if isinstance(d, dict) else d


def http_camera(jpg):
    """A camera's web server: its picture, and every path asked."""
    asked = []

    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):
            asked.append(self.path)
            ok = self.path.startswith("/cgi-bin/snapshot.cgi?")
            self.send_response(200 if ok else 404)
            self.send_header("Content-Type", "image/jpeg" if ok else "text/plain")
            self.send_header("Content-Length", str(len(jpg) if ok else 0))
            self.end_headers()
            if ok:
                self.wfile.write(jpg)

        def do_POST(self):                      # ONVIF's
            asked.append(self.path)
            self.send_error(404)

        def log_message(self, *a):
            pass

    srv = HTTPServer(("127.0.0.43", 0), Handler)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    return srv.server_port, asked


def run(vigild, data, tmp, procs):
    with open(os.path.join(data, "snapshot_640x360.jpg"), "rb") as f:
        jpg = f.read()
    web, asked = http_camera(jpg)
    clip = os.path.join(data, "testsrc_640x360.h264")
    port = {k: free_port() for k in ("a", "b", "c", "api")}
    log = {k: os.path.join(tmp, "cam_%s.log" % k) for k in ("a", "b", "c")}
    for k, host, key, chans in (("a", "127.0.0.41", "2840_ir_white", 1), ("b", "127.0.0.42", "3120_white", 1),
                                ("c", "127.0.0.43", "3120_ir_white", 2)):
        procs.append(subprocess.Popen([sys.executable, os.path.join(HERE, "dahua_server.py"), clip, "--host", host,
                                       "--port", str(port[k]), "--password", "pw", "--log", log[k], "--settings", key, "--channels", str(chans),
                                       "--clock-ahead", "8" if k == "b" else "0"],
                                      stdout=open(os.path.join(tmp, k + ".out"), "w"), stderr=subprocess.STDOUT))
    cfg = os.path.join(tmp, "vigil.yaml")
    with open(cfg, "w") as f:
        f.write("version: 1\ncameras:\n"
                "  - protocol: dahua\n    host: 127.0.0.41\n    port: %d\n    password: pw\n"
                "  - protocol: dahua\n    host: 127.0.0.42\n    port: %d\n    password: pw\n"
                "  - protocol: dahua\n    host: 127.0.0.43\n    port: %d\n    password: pw\n    channel: 0\n"
                "  - protocol: dahua\n    host: 127.0.0.43\n    port: %d\n    password: pw\n    channel: 1\n    snapshot_port: %d\n    onvif_port: %d\n"
                "record:\n  path: \"\"\napi:\n  listen: \"127.0.0.1:%d\"\n  auth: false\n"
                "rtsp_server:\n  enabled: false\nonvif_server:\n  enabled: false\nnetip_server:\n  enabled: false\n"
                "web:\n  enabled: false\n" % (port["a"], port["b"], port["c"], port["c"], web, web, port["api"]))
    vlog = os.path.join(tmp, "vigild.log")
    time.sleep(0.5)
    procs.append(subprocess.Popen([vigild, "-f", cfg, "-t", "90"], stdout=open(vlog, "w"), stderr=subprocess.STDOUT))
    api = Api(port["api"])

    def said():
        return open(vlog).read()

    def sets(k="a"):
        return [x for x in lines(log[k]) if x["what"] == "set"]

    if not check(wait_for(lambda: "api: listening" in said(), 15), "vigild serves the API"):
        return
    check(wait_for(lambda: said().count("logged in") >= 4, 15), "every camera logged in to")

    # ---- read
    st, d = api.call("GET", "/api/v1/channels/1/camera")
    b = (d or {}).get("backend", {})
    check(st == 200 and d["state"] == "ready" and {b.get(k) for k in ("image", "encoding", "osd", "light", "params", "masks", "roi", "texts")} == {"dahua"},
          "CAM1: read over its own protocol (%s)" % (b or d))
    m = d["encoding"]["main"]
    check(val(m, "resolution") == "2880x1620" and val(m, "codec") == "h265" and m["fps"]["max"] == 20 and
          val(d, "light", "lights") == "infrared" and d["light"]["lights"]["options"] == ["infrared", "white", "smart"] and
          d["light"]["backlight"]["options"] == ["off", "on", "highlight", "wdr"] and val(d, "image", "day_night") == "day",
          "its values (%s)" % d["light"])
    st, d2 = api.call("GET", "/api/v1/channels/2/camera")
    check(st == 200 and d2["light"]["lights"]["options"] == ["white", "smart"] and "masks" not in d2 and
          d2["image"]["day_night"]["options"] == ["day", "night"], "CAM2: what that one has")

    # ---- one setting: one table, in one profile
    t0 = time.time()
    st, d = api.call("PUT", "/api/v1/channels/1/camera", {"image": {"brightness": 61}})
    took = time.time() - t0
    s = sets()
    check(st == 200 and d.get("verified") is True and val(d, "image", "brightness") == 61 and took < 2, "brightness saved (%.1f s)" % took)
    check([x["name"] for x in s] == ["VideoColor"] and [p["Brightness"] for p in s[0]["table"][0]] == [61, 50, 50],
          "VideoColor alone, the profile in force alone")
    st, d = api.call("PUT", "/api/v1/channels/1/camera", {"image": {"day_night": "auto"}, "light": {"lights": "smart", "backlight": "wdr", "wdr_strength": 64}})
    check(st == 200 and d.get("verified") is True and sorted(x["name"] for x in sets()[1:]) ==
          ["LightingScheme", "VideoInBacklight", "VideoInDayNight"], "the light: its three tables")

    st, d = api.call("PUT", "/api/v1/channels/2/camera", {"image": {"brightness": 44}})
    check(st == 200 and d.get("verified") is True and [p["Brightness"] for p in sets("b")[-1]["table"][0]] == [50, 44, 50],
          "CAM2, eight hours ahead: the night's profile, by its own clock")

    # ---- encoding: connected again, a smaller picture's bitrate
    n = len([x for x in lines(log["a"]) if x["what"] == "login" and x["ok"]])
    st, d = api.call("PUT", "/api/v1/channels/1/camera", {"encoding": {"main": {"resolution": "1280x720"}, "sub": {"audio": True}}})
    v = sets()[-1]
    main, sub = v["table"][0]["MainFormat"][0], v["table"][0]["ExtraFormat"][0]
    check(st == 200 and d.get("verified") is True and v["name"] == "Encode" and main["Video"]["CustomResolutionName"] == "720P" and
          main["Video"]["Width"] == 1280 and main["Video"]["BitRate"] == 2048 and sub["AudioEnable"] is True,
          "720P: the bitrate within that size's (%s)" % d.get("mismatch"))
    check(wait_for(lambda: len([x for x in lines(log["a"]) if x["what"] == "login" and x["ok"]]) >= n + 2, 10), "the streams connect again")

    # ---- smart codecs: the camera that says so restarts, once it is read back
    st, d = api.call("PUT", "/api/v1/channels/2/camera", {"encoding": {"main": {"codec": "h264+"}}})
    s = sets("b")[-2:]
    check(st == 200 and d.get("verified") is True and d.get("restarting") is True and val(d, "encoding", "main", "codec") == "h264+" and
          [x["name"] for x in s] == ["Encode", "SmartEncode"] and s[1]["table"][0]["Enable"] is True and
          len([x for x in lines(log["b"]) if x["what"] == "reboot"]) == 1, "CAM2: H.264+, and it restarts (%s)" % d.get("mismatch"))
    st, d = api.call("PUT", "/api/v1/channels/3/camera", {"encoding": {"main": {"codec": "h265+"}}})
    v = sets("c")[-1]
    check(st == 200 and d.get("verified") is True and "restarting" not in d and v["name"] == "SmartEncode" and
          v["table"][0]["Enable"] is True and v["table"][1]["Enable"] is False and
          not [x for x in lines(log["c"]) if x["what"] == "reboot"], "CAM3: H.265+, no restart")

    # ---- masks
    st, d = api.call("PUT", "/api/v1/channels/1/camera", {"masks": {"areas": [{"x": 0.5, "y": 0.5, "width": 0.25, "height": 0.25}]}})
    c = sets()[-1]["table"][0]["Covers"]
    check(st == 200 and d.get("verified") is True and c[0]["EncodeBlend"] is True and c[0]["Rect"] == [4096, 4096, 6143, 6143] and
          c[1]["EncodeBlend"] is False, "a mask (%s)" % c[0])

    # ---- the name, the time, a text of its own
    st, d = api.call("PUT", "/api/v1/channels/1/camera", {"osd": {"name": "Gate", "time_shown": False, "name_position": "top_left"},
                                                          "texts": {"lines": [{"text": "Yard 2", "position": "top_left"}]}})
    s = {x["name"]: x["table"][0] for x in sets()[-2:]}
    g = s.get("VideoWidget", {})
    check(st == 200 and d.get("verified") is True and s.get("ChannelTitle", {}).get("Name") == "Gate" and
          g["TimeTitle"]["EncodeBlend"] is False and g["ChannelTitle"]["Rect"][:2] == [148, 352] and
          g["UserDefinedTitle"][0]["Text"] == "Yard 2" and g["UserDefinedTitle"][0]["Rect"][1] == 770 and g["Covers"][0]["EncodeBlend"] is True,
          "Gate and a text under it, no time, the mask kept (%s)" % (d.get("mismatch") if st == 200 else d))

    # ---- its own picture, a recorder's second camera's; its web server asked nothing else, ONVIF or not
    st, d = api.call("GET", "/api/v1/channels/4/camera")
    api.call("GET", "/api/v1/channels/4/detection")
    req = urllib.request.Request("http://127.0.0.1:%d/api/v1/channels/4/snapshot.jpg?source=camera" % port["api"])
    with urllib.request.urlopen(req, timeout=15) as r:
        got, via = r.read(), r.headers.get("X-Vigil-Source")
    check(got == jpg and via == "camera/dahua" and set(asked) == {"/cgi-bin/snapshot.cgi?channel=2"},
          "CAM4's picture over Dahua's own HTTP, no ONVIF (%s, %s)" % (via, asked))

    # ---- detection: no ONVIF, the switch and the sensitivity all the same
    st, d = api.call("GET", "/api/v1/channels/1/detection")
    check(st == 200 and d["state"] == "ready" and d["backend"] == "dahua" and d["editable"]["enabled"] == ["motion"] and
          d["settings"]["enabled"] == [] and d["settings"]["sensitivity"]["motion"] == 60, "motion: off, 60 (%s)" % d)
    st, d = api.call("PUT", "/api/v1/channels/1/detection", {"enabled": ["motion"], "sensitivity": {"motion": 70}})
    v = sets()[-1]
    check(st == 200 and d.get("verified") is True and v["name"] == "MotionDetect" and v["table"][0]["Enable"] is True and
          v["table"][0]["MotionDetectWindow"][0]["Sensitive"] == 70, "switched on, 70 (%s)" % (d if st != 200 else ""))

    top = ["1" * 22] * 8 + ["111" + "0" * 19] + ["0" * 22] * 9
    st, d = api.call("PUT", "/api/v1/channels/1/detection", {"motion_region": top})
    v = sets()[-1]["table"][0]["MotionDetectWindow"][0]["Region"]
    check(st == 200 and d.get("verified") is True and d["settings"]["motion_region"] == top and v == [4194303] * 8 + [0x380000] + [0] * 9,
          "its upper half and three cells on the left (%s)" % (d if st != 200 else v))

    # ---- what it is, its log, a reboot, its defaults
    base = "/api/v1/channels/1/camera/"
    st, d = api.call("GET", base + "info")
    check(st == 200 and d.get("model") == "FAKE-DH" and d.get("firmware") == "3.120.0.0" and d.get("mac") == "02:00:00:00:00:31" and
          d.get("ip") == "127.0.0.41" and len(d.get("time", "")) == 19, "info (%s)" % d)
    st, d = api.call("GET", base + "log?days=2")
    ls = (d or {}).get("lines", [])
    check(st == 200 and len(ls) == 500 and ls[0]["text"] == "n 0" and ls[-1]["text"] == "n 499" and ls[0]["type"] == "Account.LogIn",
          "its log: the newest 500, the newest first (%s)" % (len(ls) or d))
    st, d = api.call("GET", base + "update")
    check(st == 502, "updates: it cannot (%s)" % d)
    n = len(sets())
    st, d = api.call("POST", base + "defaults")
    got = sets()[n:]
    check(st == 200 and d.get("restored") is True and all(x["changed"] for x in got) and
          sorted(x["name"] for x in got) == ["ChannelTitle", "Encode", "LightingScheme", "MotionDetect", "VideoColor", "VideoInBacklight",
                                             "VideoInDayNight", "VideoWidget"], "its defaults: only the tables that differ (%s)" % [x["name"] for x in got])
    st, d = api.call("GET", "/api/v1/channels/1/camera")
    check(st == 200 and val(d, "image", "brightness") == 50 and val(d, "encoding", "main", "resolution") == "2880x1620", "... and read so")
    check(not [x for x in lines(log["a"]) if x["what"] == "reboot"], "no restart for them")
    st, d = api.call("POST", base + "reboot")
    check(st == 200 and len([x for x in lines(log["a"]) if x["what"] == "reboot"]) == 1, "a reboot")

    # ---- one camera of a recorder: the other's kept
    for n in (3, 4):
        st, d = api.call("PUT", "/api/v1/channels/%d/camera" % n, {"image": {"brightness": 60 + n}})
        check(st == 200 and d.get("verified") is True, "CAM%d: brightness %d" % (n, 60 + n))
    st, d = api.call("POST", "/api/v1/channels/4/camera/defaults")
    v = sets("c")[-1]
    check(st == 200 and v["name"] == "VideoColor" and [c[0]["Brightness"] for c in v["table"]] == [63, 50],
          "CAM4's defaults: CAM3's settings stay")

    # ---- the login each camera took is remembered
    a = lines(log["a"])
    check(len([x for x in a if x["what"] == "dhip-refused"]) <= 3 < 8 <= len([x for x in a if x["what"] == "login" and x["ok"]]),
          "DHIP asked for at the start only (%d, %d logins)" % (len([x for x in a if x["what"] == "dhip-refused"]),
                                                                len([x for x in a if x["what"] == "login" and x["ok"]])))


def main():
    tmp = tempfile.mkdtemp(prefix="vigil-dahua-set-", dir=os.getcwd())
    procs = []
    try:
        run(sys.argv[1], sys.argv[2], tmp, procs)
    finally:
        for p in procs:
            p.terminate()
        for p in procs:
            try:
                p.wait(10)
            except subprocess.TimeoutExpired:
                p.kill()
        if not failures:
            shutil.rmtree(tmp, ignore_errors=True)
    print("%d failure(s)" % len(failures))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
