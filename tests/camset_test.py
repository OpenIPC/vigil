#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""End-to-end test of the cameras' own settings (docs/api.md, Camera
settings): image, encoding and OSD read from fake cameras and written to
them through the API.

    camset_test.py VIGILD CLIP_H264 CLIP_H265 CLIP_D1

Fakes only (never a real camera):
  CAM1  an XM camera over NETIP (netip_server.py --camset xm), its video
        following its encoding (--clip-h265, --clip-d1), Camera.ParamEx
        refused (Ret 605)
  CAM2  an RTSP camera with ONVIF Media2 and Imaging (fake_onvif_camset.py)
  CAM3  an ONVIF camera with Media only that answers OK and keeps its values
  CAM4  a NETIP camera with Simplify.Encode alone (--camset encode) whose
        ONVIF (CAM3's fake) has the picture and the OSD: never asked
  CAM5  a NETIP camera without any of them, and no ONVIF
Through the API: what each offers and how it is set, from which protocol;
changes written and read back, and what reached the fakes (only what
changed; the rest of XM's objects as they were); the recorder's own session
taking a new codec and size at once; a refusal said; a camera that keeps
its values found out; bad values refused before anything is sent; the
permission. Only the standard library.
"""
import base64
import json
import os
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
from netip_server import HDR, sofia
from test_ports import free_port                  # noqa: E402  one registry for parallel ctest

HERE = os.path.dirname(os.path.abspath(__file__))
# openssl passwd -6 -salt vigiltestsalt secret
HASH = ("$6$vigiltestsalt$YNf0cVVTPqcmB27N7LaoJSiqJTsS7DvT6GejoILXrgfuBwdj8rCp9"
        "lnFrtSM5TO4kEOwYmcBLCsL4TzvT5U4b1")

failures = []


def check(cond, what):
    print(("ok   " if cond else "FAIL ") + what, flush=True)
    if not cond:
        failures.append(what)
    return cond


def api(port, method, path, body=None, user="root", password="secret"):
    req = urllib.request.Request("http://127.0.0.1:%d%s" % (port, path), method=method,
                                 data=None if body is None else json.dumps(body).encode())
    req.add_header("Authorization", "Basic " + base64.b64encode(("%s:%s" % (user, password)).encode()).decode())
    req.add_header("Content-Type", "application/json")
    try:
        with urllib.request.urlopen(req, timeout=60) as r:
            return r.status, json.loads(r.read() or b"null")
    except urllib.error.HTTPError as e:
        try:
            return e.code, json.loads(e.read() or b"null")
        except ValueError:
            return e.code, None


def listening(port, secs=15):
    end = time.time() + secs
    while time.time() < end:
        try:
            socket.create_connection(("127.0.0.1", port), 1).close()
            return True
        except OSError:
            time.sleep(0.05)
    return False


def jlines(path):
    try:
        with open(path) as f:
            return [json.loads(line) for line in f if line.endswith("\n") and line.strip()]
    except OSError:
        return []


def val(d, *keys):
    """d[k1][k2]...["value"], or None."""
    for k in keys:
        d = d.get(k) if isinstance(d, dict) else None
    return d.get("value") if isinstance(d, dict) else None


def stream_of(port, ch, secs, want):
    """Channel ch's status entry once want(entry) holds, within secs; the last one."""
    end, last = time.time() + secs, None
    while time.time() < end:
        st, d = api(port, "GET", "/api/v1/status")
        if st == 200:
            last = next((c for c in d.get("channels", []) if c.get("camera") == ch), None)
            if last and want(last):
                return last
        time.sleep(0.3)
    return last


def xm_change(port, password, name, change):
    """As another client of the camera: its configuration `name` read, changed and written."""
    s = socket.create_connection(("127.0.0.1", port), 5)
    sess = 0

    def call(msgid, body):
        b = json.dumps(body).encode() + b"\x0a\x00"
        s.sendall(HDR.pack(0xFF, 0, sess, 0, msgid, len(b)) + b)
        f = s.makefile("rb")
        n = HDR.unpack(f.read(20))[5]
        return json.loads(f.read(n).rstrip(b"\x00\x0a"))
    r = call(1000, {"EncryptType": "MD5", "LoginType": "DVRIP-Web", "PassWord": sofia(password), "UserName": "admin"})
    sess = int(r["SessionID"], 16)
    v = call(1042, {"Name": name, "SessionID": r["SessionID"]})[name]
    change(v)
    check(call(1040, {"Name": name, "SessionID": r["SessionID"], name: v})["Ret"] == 100, "another client changes %s" % name)
    s.close()


def main():
    vigild, clip, clip265, clip_d1 = sys.argv[1:5]
    tmp = tempfile.mkdtemp(prefix="vigil-camset-", dir=os.getcwd())
    api_port, n1, n4, n5, n6 = free_port(), free_port(), free_port(), free_port(), free_port()
    o2, o3, o7 = free_port(), free_port(), free_port()
    shadow = os.path.join(tmp, "shadow")
    with open(shadow, "w") as f:
        f.write("root:%s:19000:0:99999:7:::\n" % HASH)
    cfg = os.path.join(tmp, "vigil.yaml")
    with open(cfg, "w") as f:
        f.write("cameras:\n"
                "  - url: \"netip://admin:cam@127.0.0.1:%d/?ch=0\"\n    name: Gate\n    events: \"off\"\n"
                "  - url: \"rtsp://admin:onv@127.0.0.1:9/a\"\n    name: Yard\n    events: \"off\"\n"
                "    onvif_url: \"http://127.0.0.1:%d/onvif/device_service\"\n"
                "  - url: \"rtsp://admin:onv@127.0.0.1:9/b\"\n    name: Old\n    events: \"off\"\n"
                "    onvif_url: \"http://127.0.0.1:%d/onvif/device_service\"\n"
                "  - url: \"netip://admin:onv@127.0.0.1:%d/?ch=0\"\n    name: Both\n    events: \"off\"\n"
                "    onvif_url: \"http://127.0.0.1:%d/onvif/device_service\"\n"
                "  - url: \"netip://admin:cam@127.0.0.1:%d/?ch=0\"\n    name: Bare\n    events: \"off\"\n"
                "    onvif_url: \"http://127.0.0.1:9/onvif/device_service\"\n"
                "  - url: \"netip://admin:cam@127.0.0.1:%d/?ch=0\"\n    name: Lights\n    events: \"off\"\n"
                "  - url: \"rtsp://admin:onv@127.0.0.1:9/g\"\n    name: Coords\n    events: \"off\"\n"
                "    onvif_url: \"http://127.0.0.1:%d/onvif/device_service\"\n"
                "api:\n  listen: 127.0.0.1:%d\n  shadow: %s\n  users: %s\n"
                "onvif_server:\n  enabled: false\nrtsp_server:\n  enabled: false\nnetip_server:\n  enabled: false\n"
                % (n1, o2, o3, n4, o3, n5, n6, o7, api_port, json.dumps(shadow), json.dumps(os.path.join(tmp, "users.yaml"))))
    nlog, olog = os.path.join(tmp, "netip.log"), [os.path.join(tmp, "onvif%d.log" % i) for i in (2, 3, 7)]
    netip = os.path.join(HERE, "netip_server.py")
    procs = [
        subprocess.Popen([sys.executable, netip, clip, "--port", str(n1), "--password", "cam", "--camset-log", nlog,
                          "--camset-refuse", "Camera.ParamEx", "--clip-h265", clip265, "--clip-d1", clip_d1],
                         stdout=open(os.path.join(tmp, "cam1.log"), "w"), stderr=subprocess.STDOUT),
        subprocess.Popen([sys.executable, netip, clip, "--port", str(n4), "--password", "onv", "--camset", "encode"],
                         stdout=open(os.path.join(tmp, "cam4.log"), "w"), stderr=subprocess.STDOUT),
        subprocess.Popen([sys.executable, netip, clip, "--port", str(n5), "--password", "cam", "--camset", "none"],
                         stdout=open(os.path.join(tmp, "cam5.log"), "w"), stderr=subprocess.STDOUT),
        subprocess.Popen([sys.executable, netip, clip, "--port", str(n6), "--password", "cam", "--camset-dual",
                          "--camset-log", nlog + "6", "--update", "newer", "--defaults-restart"],
                         stdout=open(os.path.join(tmp, "cam6.log"), "w"), stderr=subprocess.STDOUT),
        subprocess.Popen([sys.executable, os.path.join(HERE, "fake_onvif_camset.py"), "--port", str(o2),
                          "--password", "onv", "--log", olog[0]],
                         stdout=open(os.path.join(tmp, "onvif2.out"), "w"), stderr=subprocess.STDOUT),
        subprocess.Popen([sys.executable, os.path.join(HERE, "fake_onvif_camset.py"), "--port", str(o3),
                          "--password", "onv", "--log", olog[1], "--no-media2", "--stubborn"],
                         stdout=open(os.path.join(tmp, "onvif3.out"), "w"), stderr=subprocess.STDOUT),
        subprocess.Popen([sys.executable, os.path.join(HERE, "fake_onvif_camset.py"), "--port", str(o7),
                          "--password", "onv", "--log", olog[2], "--no-media2", "--osd-xy"],
                         stdout=open(os.path.join(tmp, "onvif7.out"), "w"), stderr=subprocess.STDOUT),
    ]
    for port in (n1, n4, n5, n6, o2, o3, o7):
        if not listening(port):
            for pr in procs:
                pr.kill()
            check(False, "the fake on %d listens" % port)
            print("%d failure(s)" % len(failures))
            sys.exit(1)
    vlog = os.path.join(tmp, "vigild.log")
    vd = subprocess.Popen([vigild, "-f", cfg, "-o", "none", "-t", "240"], stdout=open(vlog, "w"),
                          stderr=subprocess.STDOUT)
    try:
        end, st = time.time() + 30, 0
        while time.time() < end:
            try:
                st, _ = api(api_port, "GET", "/api/v1/status")
            except OSError:
                st = 0
            if st == 200:
                break
            time.sleep(0.2)
        if not check(st == 200, "vigild answers"):
            sys.exit(1)                 # a plain return would count as passed

        # ---- CAM1: NETIP (XM) ----
        live = stream_of(api_port, 1, 15, lambda c: c.get("live") and c.get("width") == 640)
        check(live and live.get("codec") == "H.264", "CAM1 live: H.264 640x360 (%s)" % live)
        # What it draws itself is asked for without anyone opening its settings (display.name_position auto).
        t = stream_of(api_port, 1, 15, lambda c: c.get("own_name"))
        check(t and t["own_name"] is True, "CAM1 draws a name: its tile has none (%s)" % (t or {}).get("own_name"))
        t = stream_of(api_port, 2, 1, lambda c: True)
        check(t and t["own_name"] is False, "CAM2, no picture: its tile has one (%s)" % (t or {}).get("own_name"))
        st, d = api(api_port, "GET", "/api/v1/channels/1/camera")
        check(st == 200 and d["state"] == "ready" and d.get("backend") == {"image": "netip", "encoding": "netip",
                                                                         "osd": "netip", "light": "netip",
                                                                         "params": "netip", "masks": "netip"},
              "CAM1: every part over NETIP (%s %s)" % (st, d.get("backend") if d else ""))
        img, enc, osd = d.get("image", {}), d.get("encoding", {}), d.get("osd", {})
        check(val(img, "brightness") == 50 and img["brightness"]["max"] == 100 and val(img, "sharpness") == 12 and
              img.get("day_night", {}).get("options") == ["auto", "day", "night"] and val(img, "mirror") is False and
              val(img, "wdr") is False and val(img, "wdr_level") == 50, "CAM1 image: %s" % json.dumps(img)[:300])
        m = enc.get("main", {})
        check(val(m, "codec") == "h264" and m["codec"]["options"] == ["h264", "h264+", "h265", "h265+", "h265++"] and
              val(m, "enabled") is True and m["enabled"].get("fixed") is True and val(m, "audio") is False and
              enc["sub"]["codec"]["options"] == ["h264", "h264+", "h265", "h265+"] and
              "fixed" not in enc["sub"]["enabled"] and m["fps"]["max"] == 25 and enc.get("vbr", {}).get("fps") == 25 and
              enc["sub"]["resolution"].get("with_main", {}).get("704x576") == ["352x288"] and
              val(m, "resolution") == "1920x1080" and m["resolution"]["options"] == ["704x576", "1280x720", "1920x1080"]
              and val(m, "bitrate") == 4096 and val(m, "bitrate_mode") == "vbr" and val(m, "gop") == 2 and
              m["gop"]["unit"] == "s" and "profile" not in m and val(enc, "sub", "resolution") == "704x576",
              "CAM1 encoding: H.264 1080P 4096 VBR, GOP 2 s, no profile; sub D1: %s" % json.dumps(enc)[:400])
        check(val(osd, "name") == "CAM1" and val(osd, "name_shown") is True and val(osd, "time_shown") is True and
              val(osd, "name_position") == "bottom_right" and val(osd, "time_position") == "top_left",
              "CAM1 OSD: CAM1 bottom right, the time top left: %s" % json.dumps(osd))

        put = {"image": {"brightness": 65, "day_night": "night", "mirror": True}}
        st, d = api(api_port, "PUT", "/api/v1/channels/1/camera", put)
        check(st == 200 and d.get("verified") is True and d.get("refused") == [] and d.get("written") == ["image"] and
              val(d, "image", "brightness") == 65 and val(d, "image", "day_night") == "night",
              "CAM1 image written and read back (%s %s)" % (st, json.dumps(d)[:300] if d else ""))
        sets = jlines(nlog)
        names = [x["name"] for x in sets]
        check(names == ["AVEnc.VideoColor", "Camera.Param"], "the camera got VideoColor and Camera.Param only: %s" % names)
        if len(sets) == 2:
            sec = sets[0]["value"][0]
            check(sec[0]["VideoColorParam"]["Brightness"] == 65 and sec[1]["VideoColorParam"]["Brightness"] == 50 and
                  sec[0]["VideoColorParam"]["Whitebalance"] == 128, "the enabled section only, the rest as it was")
            p = sets[1]["value"][0]
            check(p["DayNightColor"] == "0x00000002" and p["PictureMirror"] == "0x00000001" and p["DncThr"] == 30,
                  "Camera.Param: night, mirrored, hex as the camera writes them, DncThr untouched")

        # A refusal: Camera.ParamEx (WDR) answered Ret 605.
        st, d = api(api_port, "PUT", "/api/v1/channels/1/camera", {"image": {"wdr": True}})
        check(st == 502 and "Camera.ParamEx" in (d or {}).get("error", "") and "605" in d["error"],
              "WDR alone, refused: 502 with the camera's answer (%s)" % (d.get("error") if d else st))
        st, d = api(api_port, "PUT", "/api/v1/channels/1/camera", {"image": {"wdr": True, "contrast": 40}})
        check(st == 200 and len(d.get("refused", [])) == 1 and "Camera.ParamEx: Ret 605" in d["refused"][0] and
              d.get("verified") is False and "WDR" in d.get("mismatch", "") and val(d, "image", "contrast") == 40,
              "WDR with contrast: contrast taken, WDR refused and said (%s)" % (json.dumps(d)[:300] if d else st))

        # The encoding: H.265, and the recorder's session follows.
        n_sets = len(jlines(nlog))
        st, d = api(api_port, "PUT", "/api/v1/channels/1/camera",
                    {"encoding": {"main": {"codec": "h265", "bitrate": 2048, "bitrate_mode": "cbr"}}})
        check(st == 200 and d.get("verified") is True and val(d, "encoding", "main", "codec") == "h265" and
              val(d, "encoding", "main", "bitrate_mode") == "cbr",
              "CAM1: H.265 2048 CBR written and read back (%s)" % (json.dumps(d)[:300] if d else st))
        sets = jlines(nlog)[n_sets:]
        check([x["name"] for x in sets] == ["Simplify.Encode"] and
              sets[0]["value"][0]["ExtraFormat"]["Video"]["Resolution"] == "D1" and
              sets[0]["value"][0]["MainFormat"]["Video"]["GOP"] == 2,
              "Simplify.Encode alone, the sub-stream and the GOP as they were")
        live = stream_of(api_port, 1, 20, lambda c: c.get("live") and c.get("codec") == "H.265")
        check(live and live.get("codec") == "H.265", "CAM1's session took the H.265 stream (%s)" % live)
        # The smart mode, the sub-stream's sound and more pictures than the power has.
        n_sets = len(jlines(nlog))
        st, d = api(api_port, "PUT", "/api/v1/channels/1/camera",
                    {"encoding": {"main": {"codec": "h265++"}, "sub": {"audio": True, "fps": 25}}})
        sets = jlines(nlog)[n_sets:]
        check(st == 200 and d.get("verified") is True and val(d, "encoding", "main", "codec") == "h265++" and
              val(d, "encoding", "sub", "fps") == 15 and "sub frame rate 15" in d.get("adjusted", "") and val(d, "encoding", "sub", "audio") is True and
              [x["name"] for x in sets] == ["Simplify.Encode", "AVEnc.SmartH264V2"] and
              sets[1]["value"][0]["Smart264V2"][0]["SmartH264"] is True and
              sets[1]["value"][0]["Smart264PlusV2"][0]["SmartH264Plus"] == 1,
              "CAM1: H.265++, the sub's sound on, its rate held to the camera's power (%s)" % (json.dumps(d)[:300] if d else st))
        st, d = api(api_port, "PUT", "/api/v1/channels/1/camera", {"encoding": {"main": {"enabled": False}}})
        check(st == 200 and val(d, "encoding", "main", "enabled") is True and d.get("written") in ([], None),
              "CAM1's main stream stays on: nothing written (%s)" % (json.dumps(d.get("written")) if d else st))
        st, d = api(api_port, "PUT", "/api/v1/channels/1/camera",
                    {"encoding": {"main": {"codec": "h264", "resolution": "704x576"}}})
        check(val(d, "encoding", "sub", "resolution") == "352x288", "a D1 main stream: the sub-stream CIF")
        check(st == 200 and d.get("verified") is True and val(d, "encoding", "main", "resolution") == "704x576",
              "CAM1: H.264 D1 (%s)" % (d.get("mismatch") if d else st))
        live = stream_of(api_port, 1, 20, lambda c: c.get("live") and c.get("width") == 704 and c.get("codec") == "H.264")
        check(live and live.get("width") == 704 and live.get("height") == 576, "... and the session took 704x576 (%s)" % live)
        with open(vlog) as f:
            check("encoding changed: connecting again" in f.read(), "vigild connected again for it")

        # The light and the parameters.
        lt, pr = d.get("light", {}), d.get("params", {})
        check(val(lt, "white_light") == "auto" and lt["white_light"]["options"] == ["auto", "on", "timer", "off"] and
              val(lt, "white_light_from") == "18:00" and val(lt, "white_light_brightness") == 50 and
              val(lt, "backlight") == "off" and val(lt, "over_exposure_guard") is False and
              val(lt, "day_night_threshold") == 30, "CAM1 light: %s" % json.dumps(lt)[:400])
        check(val(pr, "exposure") == 0 and pr["exposure"]["options"][:3] == [0, 20000, 8333] and
              pr["exposure"]["options"][-1] == 100 and val(pr, "exposure_max") == 65536 and
              65536 in pr["exposure_max"]["options"] and val(pr, "slow_shutter") == "low" and
              val(pr, "auto_gain") is True and val(pr, "style") == "style1" and "corridor" not in pr and
              val(pr, "low_light") is True and val(pr, "defog_level") == 50,
              "CAM1 params: %s" % json.dumps(pr)[:400])
        n_sets = len(jlines(nlog))
        st, d = api(api_port, "PUT", "/api/v1/channels/1/camera",
                    {"light": {"white_light": "timer", "white_light_from": "19:30", "backlight": "auto"},
                     "params": {"exposure": 8333, "gain": 70, "auto_gain": False, "defog": True}})
        check(st == 200 and d.get("verified") is True and sorted(d.get("written", [])) == ["light", "params"] and
              val(d, "light", "white_light_from") == "19:30" and val(d, "params", "exposure") == 8333,
              "CAM1: light and params written and read back (%s)" % (json.dumps(d)[:300] if d else st))
        sets = jlines(nlog)[n_sets:]
        check([x["name"] for x in sets] == ["Camera.Param", "Camera.WhiteLight", "Camera.ClearFog"],
              "each object once: %s" % [x["name"] for x in sets])
        if len(sets) == 3:
            p, w = sets[0]["value"][0], sets[1]["value"]
            check(p["ExposureParam"] == {"LeastTime": "0x00000064", "Level": 2, "MostTime": "0x00010000"} and
                  p["GainParam"] == {"AutoGain": 0, "Gain": 70} and p["BLCMode"] == "0x00000002" and p["DncThr"] == 30,
                  "Camera.Param: Level 2, gain 70 by hand, backlight auto: %s" % p)
            check(w["WorkMode"] == "Timing" and w["WorkPeriod"] == {"EHour": 6, "EMinute": 0, "Enable": 1, "SHour": 19,
                                                                    "SMinute": 30} and w["Brightness"] == 50,
                  "Camera.WhiteLight: the timer from 19:30: %s" % w)

        # Both lights: the day/night mode says which is lit.
        st, d = api(api_port, "GET", "/api/v1/channels/6/camera")
        check(st == 200 and val(d, "image", "day_night") == "smart" and d["image"]["day_night"]["options"] ==
              ["auto", "day", "night", "smart", "white", "ir", "plate"] and "white_light" not in d["light"] and
              val(d, "light", "white_light_seconds") == 60, "CAM6: both lights, smart (%s)" % json.dumps(d)[:200])
        st, d = api(api_port, "PUT", "/api/v1/channels/6/camera", {"image": {"day_night": "ir"}})
        sets = jlines(nlog + "6")
        check(st == 200 and d.get("verified") is True and [x["name"] for x in sets] == ["Camera.Param",
              "Camera.WhiteLight"] and sets[0]["value"][0]["DayNightColor"] == "0x00000005" and
              sets[1]["value"]["WorkMode"] == "Close", "CAM6: infrared only, the white light closed (%s)" %
              [x["name"] for x in sets])

        # When it switches, its loudspeaker, the corridor mode, the special night mode.
        lt, pr = d.get("light", {}), d.get("params", {})
        check(val(lt, "day_night_switch") == "auto" and lt["day_night_switch"]["options"] == ["auto", "day", "night", "timer"] and
              val(lt, "day_from") == "07:00" and val(lt, "day_to") == "00:00" and val(lt, "day_night_sensitivity") == 3 and
              val(lt, "special_night") is False and val(pr, "speaker_volume") == 60 and val(pr, "corridor") == "off" and
              pr["corridor"]["options"] == ["off", "corridor1", "mirrored", "corridor2"], "CAM6: %s" % json.dumps(lt)[:400])
        n_sets = len(jlines(nlog + "6"))
        st, d = api(api_port, "PUT", "/api/v1/channels/6/camera", {
            "light": {"day_night_switch": "timer", "day_from": "06:30", "day_night_sensitivity": 5, "special_night": True},
            "params": {"corridor": "corridor2", "speaker_volume": 35}})
        sets = jlines(nlog + "6")[n_sets:]
        check(st == 200 and d.get("verified") is True and [x["name"] for x in sets] ==
              ["Camera.ParamEx", "Camera.SpecialNight", "fVideo.Volume"], "CAM6: written, read back (%s)" % [x["name"] for x in sets])
        if len(sets) == 3:
            x = sets[0]["value"][0]
            check(x["DayNightSwitch"] == {"KeepDayPeriod": "0 06:30:00-24:00:00", "SwitchMode": 3} and
                  x["AutomaticAdjustment"] == 5 and x["CorridorMode"] == 3 and sets[1]["value"] == {"enable": True} and
                  sets[2]["value"][0] == {"AudioMode": "Single", "LeftVolume": 35, "RightVolume": 35},
                  "CAM6: the day until midnight, both sides of the sound: %s" % json.dumps([y["value"] for y in sets])[:400])

        # Changed elsewhere since it was read: a write over that read (the
        # page's) changes its own setting only, and asks for no abilities.
        xm_change(n6, "cam", "Camera.ParamEx", lambda v: v[0].update(CorridorMode=1))
        n_sets = len(jlines(nlog + "6"))
        st, d = api(api_port, "PUT", "/api/v1/channels/6/camera?cached=1", {"light": {"day_night_sensitivity": 2}})
        sets = jlines(nlog + "6")[n_sets:]
        check(st == 200 and d.get("verified") is True and len(sets) == 1 and sets[0]["value"][0]["CorridorMode"] == 1 and
              sets[0]["value"][0]["AutomaticAdjustment"] == 2 and val(d["light"], "day_night_sensitivity") == 2 and
              val(d["params"], "speaker_volume") == 35 and d.get("encoding"),
              "CAM6: over what was read, another's change kept (%s)" % [x["value"] for x in sets][:1])

        # Privacy masks and the region of interest: whole lists.
        mk, ro = d.get("masks", {}), d.get("roi", {})
        check(mk.get("max") == 4 and mk.get("areas") == [] and ro.get("max") == 3 and ro.get("level") == {"min": 0, "max": 5},
              "CAM6: four masks of the eight it lists, three regions: %s %s" % (mk, ro))
        n_sets = len(jlines(nlog + "6"))
        st, d = api(api_port, "PUT", "/api/v1/channels/6/camera?cached=1", {
            "masks": {"areas": [{"x": 0.1, "y": 0.2, "width": 0.3, "height": 0.4}, {"x": 0.995, "y": 0, "width": 0.002, "height": 0.5}]},
            "roi": {"areas": [{"x": 0.5, "y": 0.5, "width": 0.25, "height": 0.25, "level": 4}]}})
        sets = jlines(nlog + "6")[n_sets:]
        check(st == 200 and d.get("verified") is True and [x["name"] for x in sets] == ["AVEnc.VideoWidget", "AVEnc.ROI"] and
              len(d["masks"]["areas"]) == 2 and d["roi"]["areas"][0]["level"] == 4 and d["masks"]["areas"][1]["width"] >= 0.0099,
              "CAM6: masks and region written, read back (%s %s)" % (st, json.dumps(d)[:300] if d else ""))
        if len(sets) == 2:
            cv, r = sets[0]["value"][0]["Covers"], sets[1]["value"][0]["ROIList"]
            check(cv[0]["RelativePos"] == [819, 1638, 3277, 4915] and [x["EncodeBlend"] for x in cv] == [True, True] + [False] * 6 and
                  cv[0]["BackColor"] == "0x80000000" and r[0]["Enable"] is True and r[0]["Level"] == 4 and r[1]["Enable"] is False,
                  "CAM6: what it got: %s %s" % (json.dumps(cv[:2]), json.dumps(r[:2])))
        st, d = api(api_port, "PUT", "/api/v1/channels/6/camera", {"masks": {"areas": [{"x": 0, "y": 0, "width": 1, "height": 1}] * 5}})
        check(st == 400 and "at most 4" in d.get("error", ""), "five masks of four: 400 (%s)" % d)
        st, d = api(api_port, "PUT", "/api/v1/channels/6/camera", {"masks": {"areas": []}})
        check(st == 200 and d.get("verified") is True and d["masks"]["areas"] == [] and len(d["roi"]["areas"]) == 1, "none again, the region kept")

        # What it is, its log, updates, a reboot, its defaults.
        base = "/api/v1/channels/6/camera/"
        st, d = api(api_port, "GET", base + "info")
        check(st == 200 and d.get("model") == "IPC_TEST_G6S" and d.get("hardware") == "TEST_HW" and
              d.get("firmware") == "V1.00.T01" and d.get("built") == "2026-05-25 14:45:45" and
              d.get("run_minutes") == 9842 and d.get("ip") == "192.0.2.10" and d.get("mac") == "02:00:5e:00:53:01" and
              len(d.get("time", "")) == 19, "CAM6 info: %s" % d)
        st, d = api(api_port, "GET", base + "log")
        lines = (d or {}).get("lines", [])
        check(st == 200 and len(lines) >= 250 and lines[0]["text"] == "\u043a\u0430\u043c\u0435\u0440\u0430ok" and
              lines[0]["time"] > lines[-1]["time"], "CAM6 log: today's, the newest first (%d, %s)" % (len(lines), lines[:1]))
        st, d = api(api_port, "GET", base + "log?days=7")
        check(st == 200 and len(d["lines"]) == 300, "a week of it: all 300 (%s)" % (len(d["lines"]) if st == 200 else d))
        check(api(api_port, "GET", base + "log?days=0")[0] == 400, "days=0: 400")
        st, d = api(api_port, "GET", base + "update")
        check(st == 200 and d.get("newer") is True and d.get("version") == "V1.00.T02" and d.get("size") == 8388608,
              "CAM6: a newer firmware (%s)" % d)
        st, d = api(api_port, "GET", "/api/v1/channels/1/camera/update")
        check(st == 200 and d.get("newer") is False, "CAM1: none (%s)" % d)
        check(api(api_port, "GET", base + "reboot")[0] == 405 and api(api_port, "POST", base + "reboot")[0] == 200,
              "a reboot: POST only")
        with open(os.path.join(tmp, "cam6.log")) as f:
            check("machine: Reboot" in f.read(), "the camera got it")
        check(api(api_port, "GET", base + "defaults")[0] == 405, "its defaults: POST only")
        st, d = api(api_port, "POST", base + "defaults")
        check(st == 200 and d.get("restored") is True, "CAM6: its defaults (%s %s)" % (st, d))
        with open(os.path.join(tmp, "cam6.log")) as f:
            t = f.read()
            asked = [json.loads(x.split("defaults: ")[1]) for x in t.splitlines() if "defaults: " in x]
            check(len(asked) == 1 and asked[0].get("NetCommon") is False and asked[0].get("Account") is False and
                  asked[0].get("CameraPARAM") is True and t.count("machine: Reboot") == 2,
                  "its address and users left out, restarted as it asked (%s)" % asked)
        st, d = api(api_port, "GET", "/api/v1/channels/6/camera")
        check(st == 200 and val(d, "image", "day_night") == "smart" and d["roi"]["areas"] == [], "and read as they are now")
        check(api(api_port, "POST", "/api/v1/channels/2/camera/defaults")[0] == 502, "CAM2, no NETIP: 502")
        st, d = api(api_port, "GET", "/api/v1/channels/2/camera/info")
        check(st == 502 and "not over this camera's protocol" in d.get("error", ""), "CAM2, no NETIP: said (%s)" % d)
        check(api(api_port, "GET", "/api/v1/channels/30/camera/info")[0] == 404 and
              api(api_port, "GET", base + "nothing")[0] == 404, "no camera there, no such page: 404")

        # Bad values: nothing sent.
        n_sets = len(jlines(nlog))
        for body, why in (({"encoding": {"main": {"resolution": "3840x2160"}}}, "a resolution it lacks"),
                          ({"encoding": {"main": {"codec": "mjpeg"}}}, "a codec vigil does not name"),
                          ({"image": {"day_night": "dusk"}}, "a mode that is not one"),
                          ({"osd": {"name": "x" * 40}}, "a name too long"),
                          ({"osd": {"time_position": "custom"}}, "custom chosen"),
                          ({"params": {"exposure": 777}}, "a shutter time it lacks"),
                          ({"params": {"style": "red"}}, "a style that is not one"),
                          ({"light": {"white_light_to": "25:00"}}, "a time that is not one"),
                          ({"light": {"gain": 5}}, "a setting of another part"),
                          ({"audio": {}}, "a part that is not one")):
            st, d = api(api_port, "PUT", "/api/v1/channels/1/camera", body)
            check(st == 400, "%s: 400 (%s)" % (why, d.get("error") if d else st))
        check(len(jlines(nlog)) == n_sets, "nothing sent to the camera for them")

        st, d = api(api_port, "PUT", "/api/v1/channels/1/camera",
                    {"osd": {"name": "Gate", "time_shown": False, "name_position": "top_left"}})
        check(st == 200 and d.get("verified") is True and val(d, "osd", "name") == "Gate" and
              val(d, "osd", "time_shown") is False and val(d, "osd", "name_position") == "top_left",
              "CAM1 OSD: Gate top left, no time (%s)" % (d.get("mismatch") if d else st))
        w = [x for x in jlines(nlog) if x["name"] == "AVEnc.VideoWidget"]
        if check(len(w) == 1, "AVEnc.VideoWidget sent once"):
            v = w[0]["value"][0]
            check(v["ChannelTitle"]["Name"] == "Gate" and v["ChannelTitle"]["SerialNo"] == "H264DVR00001" and
                  v["TimeTitleAttribute"]["EncodeBlend"] is False and v["ChannelTitleAttribute"]["RelativePos"][:2] ==
                  [128, 128] and v["ChannelTitleAttribute"]["FrontColor"] == "0x00FFFFFF",
                  "the widget: Gate, the time not drawn, the name at the top left, its colours kept")
        st, d = api(api_port, "GET", "/api/v1/channels/1/camera?cached=1")
        check(st == 200 and d["state"] == "ready" and val(d, "osd", "name") == "Gate", "cached: what was read last")

        # ---- CAM2: ONVIF, Media2 and Imaging ----
        st, d = api(api_port, "GET", "/api/v1/channels/2/camera")
        check(st == 200 and d["state"] == "ready" and set(d.get("backend", {}).values()) == {"onvif"},
              "CAM2: every part over ONVIF (%s)" % (d.get("error") if d else st))
        img, m, s = d.get("image", {}), d.get("encoding", {}).get("main", {}), d.get("encoding", {}).get("sub", {})
        check(val(img, "sharpness") == 5 and img["sharpness"]["max"] == 10 and "hue" not in img and
              val(img, "day_night") == "auto" and img.get("mirror_and_flip_together") is True and
              val(img, "wdr") is False, "CAM2 image: sharpness 5 of 10, no hue, auto, rotate: %s" % json.dumps(img)[:300])
        check(m.get("codec", {}).get("options") == ["h264", "h265"] and val(m, "resolution") == "1920x1080" and
              val(m, "gop") == 50 and m["gop"]["unit"] == "frames" and val(m, "profile") == "main" and
              m["profile"]["options"] == ["baseline", "main", "high"] and val(m, "bitrate_mode") == "vbr" and
              m["fps"]["min"] == 1 and m["fps"]["max"] == 25 and val(s, "resolution") == "640x360",
              "CAM2 encoding (Media2): H.264/H.265, GOP 50 frames, Main, VBR; sub 640x360: %s" % json.dumps(m)[:400])
        check(val(d, "osd", "name") == "Yard" and val(d, "osd", "time_position") == "top_right",
              "CAM2 OSD: Yard, the time top right")
        put = {"image": {"brightness": 70, "day_night": "day", "mirror": True, "flip": True, "wdr": True,
                         "wdr_level": 80},
               "encoding": {"main": {"codec": "h265", "resolution": "1280x720", "bitrate_mode": "cbr",
                                     "bitrate": 3000, "gop": 25}, "sub": {"fps": 10}},
               "osd": {"name": "Yard & gate", "name_position": "bottom_right", "time_shown": False}}
        st, d = api(api_port, "PUT", "/api/v1/channels/2/camera", put)
        check(st == 200 and d.get("verified") is True and d.get("refused") == [] and
              val(d, "encoding", "main", "codec") == "h265" and val(d, "encoding", "main", "profile") == "main" and
              val(d, "image", "flip") is True and val(d, "osd", "name") == "Yard & gate",
              "CAM2: everything written and read back (%s %s %s)" % (st, d.get("mismatch") if d else "",
                                                                     d.get("refused") if d else ""))
        ops = jlines(olog[0])
        names = [x["op"] for x in ops]
        check(names.count("SetImagingSettings") == 1 and names.count("SetVideoSourceConfiguration") == 1 and
              names.count("SetVideoEncoderConfiguration") == 2 and "SetOSD" in names and "DeleteOSD" in names,
              "the fake got Imaging, the rotation, both encoders, the name and the time's removal: %s" % names)
        im = next((x for x in ops if x["op"] == "SetImagingSettings"), {})
        check(sorted(set(im.get("elements", []))) == ["Brightness", "IrCutFilter", "Level", "Mode",
                                                      "WideDynamicRange"],
              "SetImagingSettings carried only what changed: %s" % im.get("elements"))
        enc2 = [x for x in ops if x["op"] == "SetVideoEncoderConfiguration"]
        check(enc2 and enc2[0]["path"] == "/onvif/media2_service" and enc2[0]["config"]["Encoding"] == "H265" and
              enc2[0]["config"]["CBR"] is True and enc2[0]["config"]["Gov"] == 25 and
              enc2[1]["config"]["FPS"] == 10 and enc2[1]["config"]["W"] == 640,
              "Media2: H.265 CBR GOP 25 on the main, 10 fps on the sub: %s" % [e.get("config") for e in enc2])
        st, d = api(api_port, "PUT", "/api/v1/channels/2/camera", {"osd": {"time_shown": True, "time_position":
                                                                          "bottom_left"}})
        check(st == 200 and d.get("verified") is True and val(d, "osd", "time_position") == "bottom_left" and
              [x["op"] for x in jlines(olog[0])][-1] == "CreateOSD", "the time shown again: CreateOSD, bottom left "
              "(%s %s %s)" % (st, d.get("mismatch") if d else "", [x["op"] for x in jlines(olog[0])][-2:]))

        # Texts of its own on the picture.
        tx = d.get("texts", {})
        check(tx.get("max") == 2 and tx.get("lines") == [] and "top_left" in tx.get("positions", []), "CAM2: two lines, none yet (%s)" % tx)
        n2 = len(jlines(olog[0]))
        st, d = api(api_port, "PUT", "/api/v1/channels/2/camera", {"texts": {"lines": [
            {"text": "Dock <3>", "position": "top_left"}, {"text": "Gate 2", "position": "bottom_right"}]}})
        ops = [x["op"] for x in jlines(olog[0])[n2:]]
        check(st == 200 and d.get("verified") is True and ops == ["CreateOSD", "CreateOSD"] and
              [x["text"] for x in d["texts"]["lines"]] == ["Dock <3>", "Gate 2"] and val(d, "osd", "name") == "Yard & gate",
              "CAM2: two lines made, the name as it was (%s %s)" % (ops, d.get("texts") if d else st))
        n2 = len(jlines(olog[0]))
        st, d = api(api_port, "PUT", "/api/v1/channels/2/camera", {"texts": {"lines": [{"text": "Gate 2", "position": "bottom_right"}]}})
        ops = [x["op"] for x in jlines(olog[0])[n2:]]
        check(st == 200 and d.get("verified") is True and [x["text"] for x in d["texts"]["lines"]] == ["Gate 2"] and "DeleteOSD" in ops,
              "CAM2: one of them gone (%s %s)" % (ops, d.get("texts") if d else st))
        check(ops == ["DeleteOSD"], "CAM2: the one left is not written over the one gone (%s)" % ops)
        # The name is the camera's first text: hidden, the other would be read as it, and be hidden next.
        n2 = len(jlines(olog[0]))
        st, d = api(api_port, "PUT", "/api/v1/channels/2/camera", {"osd": {"name_shown": False}})
        check(not jlines(olog[0])[n2:], "CAM2: the name is not hidden while there is another text (%s)" % st)
        st, d = api(api_port, "GET", "/api/v1/channels/2/camera")
        check(st == 200 and val(d, "osd", "name") == "Yard & gate" and [x["text"] for x in d["texts"]["lines"]] == ["Gate 2"] and
              "name_shown" not in d["osd"], "CAM2: both as they were (%s %s)" % (d.get("osd"), d.get("texts")))
        check(api(api_port, "PUT", "/api/v1/channels/2/camera", {"texts": {"lines": [{"text": "x"}] * 3}})[0] == 400, "three of two: 400")

        # ---- CAM3: Media only, a camera that keeps its values ----
        st, d = api(api_port, "GET", "/api/v1/channels/3/camera")
        m = (d or {}).get("encoding", {}).get("main", {})
        check(st == 200 and m.get("codec", {}).get("options") == ["h264"] and "bitrate_mode" not in m and
              m["bitrate"]["max"] == 8192, "CAM3 (Media): H.264 only, no bitrate mode: %s" % json.dumps(m)[:300])
        st, d = api(api_port, "PUT", "/api/v1/channels/3/camera", {"encoding": {"main": {"bitrate": 2000}},
                                                                  "image": {"contrast": 20}})
        check(st == 200 and d.get("verified") is False and "main bitrate 2000 -> 4096" in d.get("mismatch", "") and
              "contrast 20 -> 50" in d.get("mismatch", ""),
              "CAM3 answered OK and kept its own: said (%s)" % (d.get("mismatch") if d else st))
        ops = [x["op"] for x in jlines(olog[1])]
        check(ops == ["SetImagingSettings", "SetVideoEncoderConfiguration"], "it was sent both: %s" % ops)

        # ---- CAM7: its OSDs placed by coordinates alone ----
        st, d = api(api_port, "GET", "/api/v1/channels/7/camera")
        check(st == 200 and val(d, "osd", "name_position") == "bottom_left" and val(d, "osd", "time_position") == "top_right" and
              d["osd"]["name_position"]["options"] == ["top_left", "top_right", "bottom_left", "bottom_right"] and
              d["texts"]["max"] == 1 and len(d["texts"]["positions"]) == 4, "CAM7: the corners told from coordinates (%s)" % d.get("osd"))
        st, d = api(api_port, "PUT", "/api/v1/channels/7/camera", {"osd": {"time_position": "bottom_right", "name_position": "top_left"},
                                                                  "texts": {"lines": [{"text": "Warehouse entrance 2", "position": "top_right"}]}})
        ops = jlines(olog[2])
        xy = [tuple(round(float(v), 2) for v in x["osd"]["xy"]) for x in ops if x.get("osd")]
        check(st == 200 and d.get("verified") is True and d.get("refused") == [] and [x["op"] for x in ops] == ["SetOSD", "SetOSD", "CreateOSD"] and
              sorted(xy) == [(-0.96, 0.91), (0.3, -0.83), (0.3, 0.91)] and val(d, "osd", "time_position") == "bottom_right" and
              d["texts"]["lines"] == [{"text": "Warehouse entrance 2", "position": "top_right"}],
              "CAM7: a corner written as coordinates, read back as a corner (%s %s)" % (xy, d.get("mismatch") if d else st))

        # ---- CAM4: NETIP's encoding, and its ONVIF asked nothing ----
        st, d = api(api_port, "GET", "/api/v1/channels/4/camera")
        check(st == 200 and d.get("backend") == {"encoding": "netip"} and "image" not in d and "osd" not in d,
              "CAM4: what NETIP has and no more (%s)" % (d.get("backend") if d else st))
        n3 = len(jlines(olog[1]))
        st, d = api(api_port, "PUT", "/api/v1/channels/4/camera",
                    {"image": {"brightness": 30}, "encoding": {"sub": {"bitrate": 256}}})
        check(st == 409 and not jlines(olog[1])[n3:], "a picture setting NETIP lacks: refused, not sent over ONVIF (%s %s)" % (st, d))
        st, d = api(api_port, "PUT", "/api/v1/channels/4/camera", {"encoding": {"sub": {"bitrate": 256}}})
        check(st == 200 and d.get("written") == ["encoding"] and not jlines(olog[1])[n3:], "its encoding over NETIP (%s)" % st)

        # ---- CAM5: none ----
        st, d = api(api_port, "GET", "/api/v1/channels/5/camera")
        err = d.get("error", "") if d else ""
        check(st == 200 and d["state"] == "none" and err.startswith("netip: ") and "onvif" not in err,
              "CAM5: nothing to set, NETIP's reason (%s: %s)" % (d.get("state") if d else st, err))
        st, d = api(api_port, "PUT", "/api/v1/channels/5/camera", {"image": {"brightness": 1}})
        check(st == 409, "writing to it: 409 (%s)" % st)
        st, d = api(api_port, "GET", "/api/v1/channels/9/camera")
        check(st == 200 and d["state"] == "off", "an empty channel: off")
        check(api(api_port, "GET", "/api/v1/channels/99/camera")[0] == 404, "no such channel: 404")
        check(api(api_port, "POST", "/api/v1/channels/1/camera", {})[0] == 405, "POST: 405")

        # ---- permissions ----
        check(api(api_port, "POST", "/api/v1/users", {"name": "anna", "group": "user", "password": "annapw"})[0]
              in (200, 201), "a user of the group user")
        st, _ = api(api_port, "PUT", "/api/v1/channels/1/camera", {"image": {"brightness": 1}}, "anna", "annapw")
        check(st == 403, "anna cannot change a camera's settings: 403 (%s)" % st)
        st, _ = api(api_port, "GET", "/api/v1/channels/1/camera", None, "anna", "annapw")
        check(st == 403, "nor read them: 403 (%s)" % st)

        with open(vlog) as f:
            text = f.read()
        check("onv@" not in text and ":cam@" not in text, "no camera password in the log")
    finally:
        if vd.poll() is None:
            vd.kill()
        for p in procs:
            p.kill()
    print("%d failure(s)" % len(failures))
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
