#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""End-to-end test of a Hikvision camera's settings over ISAPI
(src/core/camset_hik.c, detect_hik.c, cam_maint_hik.c) against
tests/hik_server.py, which answers with real cameras' published documents.

    hik_settings_test.py VIGILD DATA_DIR

CAM1 a camera with infrared and white light, CAM2 an older one that takes
its picture's settings only as a whole, CAM3 the third channel of a
recorder. Read; written: one section for one setting, the rest as it was;
what excludes one another in the order the camera takes; a smart codec
with its restart; a camera's refusal said; masks; detection; what it is,
its log, a reboot, its defaults; nothing asked over ONVIF.
"""
import os
import shutil
import subprocess
import sys
import tempfile
import time

from dahua_test import HERE, Api, check, failures, free_port, lines, wait_for


def val(d, *k):
    for x in k:
        d = (d or {}).get(x)
    return d.get("value") if isinstance(d, dict) else d


def run(vigild, data, tmp, procs):
    ports = {k: free_port() for k in ("a", "b", "c", "api")}
    log = {k: os.path.join(tmp, "cam_%s.log" % k) for k in "abc"}
    for k, host, name, more in (("a", "127.0.0.51", "hik_two_light.json", ["--restart"]),
                                ("b", "127.0.0.52", "hik_older.json", ["--no-sections", "--zone-only"]),
                                ("c", "127.0.0.53", "hik_two_light.json", ["--type", "NVR", "--channel", "3", "--restart"])):
        procs.append(subprocess.Popen([sys.executable, os.path.join(HERE, "hik_server.py"), os.path.join(data, name), "--host", host,
                                       "--port", str(ports[k]), "--log", log[k]] + more,
                                      stdout=open(os.path.join(tmp, k + ".out"), "w"), stderr=subprocess.STDOUT))
    cfg = os.path.join(tmp, "vigil.yaml")
    with open(cfg, "w") as f:
        f.write("version: 1\ncameras:\n" + "".join(
            "  - protocol: hikvision\n    host: %s\n    port: 1\n    snapshot_port: %d\n    user: admin\n    password: pw\n    channel: %d\n"
            % (h, ports[k], c) for k, h, c in (("a", "127.0.0.51", 0), ("b", "127.0.0.52", 0), ("c", "127.0.0.53", 2))) +
            "record:\n  path: \"\"\napi:\n  listen: \"127.0.0.1:%d\"\n  auth: false\n"
            "rtsp_server:\n  enabled: false\nonvif_server:\n  enabled: false\nnetip_server:\n  enabled: false\n"
            "web:\n  enabled: false\n" % ports["api"])
    vlog = os.path.join(tmp, "vigild.log")
    time.sleep(0.5)
    procs.append(subprocess.Popen([vigild, "-f", cfg, "-t", "90"], stdout=open(vlog, "w"), stderr=subprocess.STDOUT))
    api = Api(ports["api"])
    if not check(wait_for(lambda: "api: listening" in open(vlog).read(), 15), "vigild serves the API"):
        return

    def sent(k="a", since=0):
        return [x for x in lines(log[k]) if x["what"] == "put" and "requestKeyFrame" not in x["path"]][since:]

    def put(ch, body, k):
        n = len(sent(k))
        t0 = time.time()
        st, d = api.call("PUT", "/api/v1/channels/%d/camera" % ch, body)
        return st, d or {}, sent(k, n), time.time() - t0

    def tail(s):
        return [x["path"].split("/channels/")[-1] for x in s]

    # ---- read
    t0 = time.time()
    st, d = api.call("GET", "/api/v1/channels/1/camera")
    took = time.time() - t0
    b = (d or {}).get("backend", {})
    check(st == 200 and d["state"] == "ready" and
          {b.get(k) for k in ("image", "encoding", "osd", "light", "params", "masks", "roi", "texts")} == {"isapi"},
          "CAM1: every part over ISAPI, %.2f s (%s)" % (took, b or d))
    check(val(d, "encoding", "main", "resolution") == "2688x1520" and val(d, "light", "lights") == "smart" and
          d["light"]["lights"]["options"] == ["infrared", "white", "smart", "off"] and val(d, "light", "backlight") == "wdr" and
          val(d, "light", "day_night_switch") == "auto" and val(d, "osd", "name") == "Camera 01", "its values (%s)" % d["light"])
    st, d = api.call("GET", "/api/v1/channels/2/camera")
    check(st == 200 and "lights" not in d["light"] and "masks" not in d and val(d, "light", "backlight") == "highlight", "CAM2: what it has")

    # ---- the picture, by section
    st, d, s, took = put(1, {"image": {"brightness": 61}}, "a")
    check(st == 200 and d.get("verified") is True and val(d, "image", "brightness") == 61 and tail(s) == ["1/color"], "brightness: %s, %.2f s"
          % (tail(s), took))
    check("<contrastLevel>50</contrastLevel>" in s[0]["body"] and s[0]["body"].count("<Color") == 1 and "ImageChannel" not in s[0]["body"],
          "its section alone, the rest of it as it was")
    st, d, s, _ = put(1, {"light": {"backlight": "highlight", "highlight": 70}}, "a")
    check(st == 200 and d.get("verified") is True and tail(s) == ["1/WDR", "1/HLC"] and all(x["http"] == 200 for x in s),
          "highlights: WDR off first (%s)" % tail(s))
    st, d, s, _ = put(1, {"light": {"lights": "off", "day_night_switch": "timer", "day_from": "07:30"}}, "a")
    check(st == 200 and d.get("verified") is True and tail(s) == ["1/ircutFilter", "1/supplementLight"] and
          val(d, "light", "day_from") == "07:30" and val(d, "light", "lights") == "off", "the light off, the day by the clock (%s)" % d.get("mismatch"))
    st, d, s, _ = put(2, {"image": {"contrast": 30}, "light": {"backlight": "off"}}, "b")
    check(st == 200 and d.get("verified") is True and tail(s)[-1] == "1" and s[-1]["http"] == 200 and val(d, "image", "contrast") == 30,
          "CAM2: as a whole (%s)" % tail(s))

    # ---- encoding
    st, d, s, _ = put(1, {"encoding": {"sub": {"bitrate": 768, "gop": 20}}}, "a")
    check(st == 200 and d.get("verified") is True and tail(s) == ["102"] and s[0]["body"].count("<GovLength>20</GovLength>") == 2,
          "the sub-stream alone (%s)" % d.get("mismatch"))
    st, d, s, _ = put(1, {"encoding": {"main": {"codec": "h265+"}}}, "a")
    check(st == 200 and d.get("verified") is True and d.get("restarting") is True and s[-1]["path"] == "/ISAPI/System/reboot",
          "a smart codec: restarted once it is read back (%s)" % [x["path"] for x in s])
    st, d, s, _ = put(3, {"encoding": {"main": {"codec": "h265+"}}}, "c")
    check(st in (200, 502) and tail(s) == ["301"] and not d.get("restarting") and "restarts" in str(d.get("refused")),
          "a recorder is not restarted for one camera (%s)" % d.get("refused"))

    # ---- texts, masks
    st, d, s, _ = put(1, {"osd": {"name": "Gate <A>"}, "texts": {"lines": [{"text": "One", "position": "top_right"}]},
                          "masks": {"areas": [{"x": 0, "y": 0, "width": 0.25, "height": 0.25}]}}, "a")
    check(st == 200 and d.get("verified") is True and tail(s) == ["1", "1/overlays", "1/privacyMask"] and val(d, "osd", "name") == "Gate <A>" and
          len(d["masks"]["areas"]) == 1, "name, text, mask (%s %s)" % (tail(s), d.get("mismatch")))

    # ---- detection
    st, d = api.call("GET", "/api/v1/channels/1/detection")
    check(st == 200 and d["backend"] == "isapi" and d["settings"]["enabled"] == ["motion"], "detection (%s)" % (d or {}).get("settings"))
    n = len(sent("a"))
    st, d = api.call("PUT", "/api/v1/channels/1/detection", {"enabled": ["motion", "line_crossing"], "sensitivity": {"motion": 80}})
    s = sent("a", n)
    check(st == 200 and d.get("verified") == 1 or d.get("verified") is True, "motion and a line set (%s)" % d.get("mismatch"))
    check([x["path"].split("/")[-1] for x in s] == ["motionDetection", "1"] and "LineDetection" in s[1]["path"], "two documents alone")
    st, d = api.call("GET", "/api/v1/channels/3/detection")
    check(st == 200 and d["backend"] == "isapi", "a recorder's channel by its number")

    # ---- what it is, its log, a reboot, its defaults
    st, d = api.call("GET", "/api/v1/channels/1/camera/info")
    check(st == 200 and d.get("model") == "DS-0000CAM-G3A" and d.get("firmware") == "V1.0.0", "what it is (%s)" % d)
    for ch in (1, 2):
        st, d = api.call("GET", "/api/v1/channels/%d/camera/log?days=1" % ch)
        got = (d or {}).get("lines") or (d or {}).get("log") or []
        check(st == 200 and len(got) == 120 and "192.0.2.120" in str(got[0]), "CAM%d: its log, the newest first (%d)" % (ch, len(got)))
    st, d = api.call("POST", "/api/v1/channels/1/camera/reboot")
    check(st in (200, 202) and sent("a")[-1]["path"] == "/ISAPI/System/reboot", "a reboot (%s)" % st)
    n = len(sent("a"))
    st, d = api.call("POST", "/api/v1/channels/1/camera/defaults")
    check(st == 200 and [x["path"] for x in sent("a", n)] == ["/ISAPI/System/factoryReset?mode=basic", "/ISAPI/System/reboot"],
          "its defaults, but its address and users; the restart it asks for (%s)" % d)
    n = len(sent("c"))
    st, d = api.call("POST", "/api/v1/channels/3/camera/defaults")
    check(st == 502 and not sent("c", n), "not a whole recorder's (%s)" % d)

    asked = [x["path"] for k in "abc" for x in lines(log[k])]
    check(all(p.startswith("/ISAPI/") for p in asked), "ISAPI alone")
    check("pw" not in open(vlog).read().replace("pwd", ""), "the password is not in the log")


def main():
    vigild, data = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    tmp = tempfile.mkdtemp(prefix="vigil-hik-set-")
    procs = []
    try:
        run(vigild, data, tmp, procs)
    finally:
        for p in reversed(procs):
            p.terminate()
        for p in procs:
            try:
                p.wait(10)
            except subprocess.TimeoutExpired:
                p.kill()
        if failures:
            print("\n".join(open(os.path.join(tmp, "vigild.log")).read().splitlines()[-40:]))
        shutil.rmtree(tmp, ignore_errors=True)
    print("%d failed" % len(failures))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
