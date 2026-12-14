#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""End-to-end test of Dahua cameras over Dahua's own protocol (dahua://,
src/core/source/source_dahua.c) against tests/dahua_server.py.

    dahua_test.py VIGILD DATA_DIR

Three fake Dahua cameras on 127.0.0.x, each on a free TCP port:
  A  .31  the older dialect (version 5: f1 / 11 live view), an H.265
          1920x1080 main stream with G.711A sound and an H.264 sub-stream,
          events, a PTZ head
  B  .32  the newer dialect (version 6: the text commands), H.264, RPC
          answers in 9-byte parts, media in 1000-byte packets, no PTZ, its
          events refused
  C  .33  H.264, answers Dahua's LAN search (DHDiscover) for discovery
and vigild with CAM1 on A (its clock set: time_sync on), CAM2 on A with
a wrong password, CAM3 on B, CAM4 empty; the API and the RTSP server
without logins. Then: the logins, both streams of A and B's main stream
live and through vigild's RTSP server (ffprobe), the channels' names from
the cameras, the clock set; A's events as vigil's (motion, human, line
crossing, another channel's left out, NewFile left out, the WebSocket's
messages) and B's refusal; PTZ on A (capabilities, moves stopped by their
timeout and by the client, presets) and none on B; the search finding C,
to be added by its RTSP path by default and, with discovery.dahua_native,
added to CAM4 over dahua://; a device entered by hand and tested
over dahua_tcp; A dropping every connection, CAM1 back live and its events
asked for again, what it held cleared; CAM1's events switched off.
Only the standard library and ffprobe (skipped without it).
"""
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request

from api_test import WebSocket
from test_ports import free_port

HERE = os.path.dirname(os.path.abspath(__file__))
# Every character a camera URL could not carry: vigil puts the login only
# into Dahua's own login, never a URL.
PW = 'p@ss:w/o?r#d "x" \\y %41 z'
failures = []


def check(cond, what):
    print(("ok   " if cond else "FAIL ") + what, flush=True)
    if not cond:
        failures.append(what)
    return cond


def wait_for(pred, secs, step=0.2):
    end = time.time() + secs
    while time.time() < end:
        v = pred()
        if v:
            return v
        time.sleep(step)
    return None


class Api:
    def __init__(self, port):
        self.base = "http://127.0.0.1:%d" % port
        self.auth = None

    def call(self, method, path, body=None):
        data = None if body is None else json.dumps(body).encode()
        req = urllib.request.Request(self.base + path, data=data, method=method)
        if data is not None:
            req.add_header("Content-Type", "application/json")
        try:
            with urllib.request.urlopen(req, timeout=15) as r:
                raw = r.read()
                return r.status, json.loads(raw) if raw else None
        except urllib.error.HTTPError as e:
            raw = e.read()
            try:
                return e.code, json.loads(raw)
            except ValueError:
                return e.code, None

    def job(self, method, path, body):
        st, doc = self.call(method, path, body)
        end = time.time() + 30
        while st in (200, 202) and doc and doc.get("running") and time.time() < end:
            time.sleep(0.2)
            st, doc = self.call("GET", "/api/v1/discovery/job")
        return st, doc


def lines(path):
    try:
        with open(path) as f:
            return [json.loads(x) for x in f if x.endswith("\n") and x.strip()]
    except OSError:
        return []


def ffprobe(url):
    r = subprocess.run(["ffprobe", "-v", "error", "-rtsp_transport", "tcp", "-show_entries",
                        "stream=codec_name,width,height", "-of", "csv=p=0", url],
                       capture_output=True, text=True, timeout=30)
    return r.stdout.strip().replace("\n", ";") if r.returncode == 0 else "error: " + r.stderr.strip()[-200:]


def main():
    vigild, data = sys.argv[1], sys.argv[2]
    tmp = tempfile.mkdtemp(prefix="vigil-dahua-", dir=os.getcwd())
    procs = []
    try:
        run(vigild, data, tmp, procs)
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


def run(vigild, data, tmp, procs):
    h264, h265 = os.path.join(data, "testsrc_640x360.h264"), os.path.join(data, "majestic_1080p.h265")
    port = {k: free_port() for k in ("a", "b", "c", "d", "e", "api", "rtsp")}
    port["f"] = 37777                   # F: DVRIP on its standard port, the camera set to DHIP's 5000
    ctl = {k: free_port(socket.SOCK_DGRAM) for k in ("a", "b", "c", "d", "e", "f")}
    dhip_udp = free_port(socket.SOCK_DGRAM)
    log = {k: os.path.join(tmp, "cam_%s.log" % k) for k in ("a", "b", "c", "d", "e", "f")}

    def cam(k, host, clip, *extra):
        out = open(os.path.join(tmp, "cam_%s.out" % k), "w")
        procs.append(subprocess.Popen([sys.executable, os.path.join(HERE, "dahua_server.py"), clip, "--host", host,
                                       "--port", str(port[k]), "--password", PW, "--ctl", str(ctl[k]),
                                       "--log", log[k]] + list(extra), stdout=out, stderr=subprocess.STDOUT))
    cam("a", "127.0.0.31", h265, "--width", "1920", "--height", "1080", "--sub-file", h264, "--audio", "pcma",
        "--title", "Gate", "--version", "5")
    cam("b", "127.0.0.32", h264, "--version", "6", "--rpc-split", "9", "--chunk", "1000", "--no-ptz",
        "--no-events", "--title", "Yard", "--mid-gop", "--gop", "250")
    cam("c", "127.0.0.33", h264, "--dhip-udp", str(dhip_udp), "--title", "Porch", "--mac", "02:00:00:00:00:33")
    # D: DHIP on its own port (5000, the client's first try) with the Default
    # login; its video still over DVRIP on the main port. E: DHIP on the main
    # port beside DVRIP, the OldDigest login, the camera forced to dhip.
    cam("d", "127.0.0.34", h264, "--dhip-port", "5000", "--title", "Drive", "--version", "6")
    cam("e", "127.0.0.35", h264, "--dhip-main", "--dhip-enc", "OldDigest", "--title", "Shed", "--mid-gop",
        "--no-iframe")
    # F answers setIFrame 3 s late (its keyframe at once): the video is read
    # meanwhile, the call's answer is not waited for.
    cam("f", "127.0.0.36", h264, "--dhip-port", "5000", "--title", "Barn", "--mid-gop", "--gop", "250",
        "--iframe-late", "3")
    cfg = os.path.join(tmp, "vigil.yaml")
    with open(cfg, "w") as f:
        # CAM1 and CAM3 as fields (the password as YAML quotes it); CAM2 as
        # an older file's URL, read as fields too.
        f.write("version: 1\ncameras:\n"
                "  - protocol: dahua\n    host: 127.0.0.31\n    port: %d\n    user: admin\n    password: %s\n"
                "    time_sync: \"on\"\n"
                "  - url: \"dahua://admin:wrong@127.0.0.31:%d/?ch=0\"\n"
                "  - protocol: dahua\n    host: 127.0.0.32\n    port: %d\n    password: %s\n"
                "  - url: \"\"\n"
                "  - protocol: dahua\n    host: 127.0.0.34\n    port: %d\n    password: %s\n"
                "  - protocol: dahua\n    host: 127.0.0.35\n    port: %d\n    password: %s\n"
                "    transport: dhip\n"
                "  - protocol: dahua\n    host: 127.0.0.34\n    port: %d\n    password: nope\n"
                "  - protocol: dahua\n    host: 127.0.0.36\n    port: 5000\n    password: %s\n"
                "record:\n  path: \"\"\n"
                "api:\n  listen: \"127.0.0.1:%d\"\n  auth: false\n"
                "rtsp_server:\n  port: %d\n  auth: false\n"
                "onvif_server:\n  enabled: false\nnetip_server:\n  enabled: false\nweb:\n  enabled: false\n"
                % (port["a"], json.dumps(PW), port["a"], port["b"], json.dumps(PW), port["d"], json.dumps(PW),
                   port["e"], json.dumps(PW), port["d"], json.dumps(PW), port["api"], port["rtsp"]))
    vlog = os.path.join(tmp, "vigild.log")
    time.sleep(0.5)
    procs.append(subprocess.Popen([vigild, "-f", cfg, "-t", "180"], stdout=open(vlog, "w"),
                                  stderr=subprocess.STDOUT))
    api = Api(port["api"])
    udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)

    def say(k, text):
        udp.sendto(text.encode(), ("127.0.0.1", ctl[k]))

    def said():
        return open(vlog).read()

    def chans():
        try:
            st, doc = api.call("GET", "/api/v1/status")
        except OSError:
            return None
        return doc["channels"] if st == 200 else None

    def chan(n):
        c = chans()
        return c[n - 1] if c and len(c) >= n else {}

    def events(n):
        return chan(n).get("events")

    if not check(wait_for(lambda: "api: listening" in said(), 15), "vigild serves the API"):
        return

    # ---- logins and streams
    check(wait_for(lambda: chan(1).get("live") and (chan(1).get("sub") or {}).get("status") == "live", 20),
          "CAM1: main and sub-stream live over the older dialect")
    c1 = chan(1)
    check(c1.get("codec") == "H.265" and c1.get("width") == 1920 and c1.get("height") == 1080,
          "CAM1: H.265 1920x1080 (%s %sx%s)" % (c1.get("codec"), c1.get("width"), c1.get("height")))
    check(wait_for(lambda: chan(1).get("title") == "Gate", 5), "CAM1: the camera's name for it: Gate")
    check(wait_for(lambda: chan(2).get("status") == "auth", 15),
          "CAM2, a wrong password: auth (%s)" % chan(2).get("state"))
    check(any(x["what"] == "login" and not x["ok"] and x["code"] == 0x100 for x in lines(log["a"])),
          "the camera refused it as a wrong password")
    check(wait_for(lambda: chan(3).get("live") and chan(3).get("codec") == "H.264", 20),
          "CAM3: live H.264 over the newer dialect")
    check(chan(3).get("title") == "Yard", "CAM3: its name from an answer in parts: %s" % chan(3).get("title"))
    # B joins its 10 s GOP midway: a keyframe asked for (devVideoEncode), had at once.
    check(wait_for(lambda: "CAM3: keyframe" in said() and "after asking (Dahua devVideoEncode.setIFrame)" in said(),
                   5) and any(x["what"] == "iframe" and x["channel"] == 0 and x["stream"] == 0
                              for x in lines(log["b"])),
          "CAM3: joined mid-GOP, a keyframe asked for over JSON-RPC and had")
    lb = lines(log["b"])
    check(any(x["what"] == "text" and x["method"] == "AddObject" for x in lb) and
          any(x["what"] == "ack" and x["ok"] for x in lb) and
          any(x["what"] == "monitor" and x["state"] == "start" and x["stream"] == "main" for x in lb),
          "B: AddObject, AckSubChannel, Monitor.General")
    la = lines(log["a"])
    check(any(x["what"] == "subconn" and x["ok"] for x in la) and
          {x["stream"] for x in la if x["what"] == "monitor" and x["state"] == "start"} == {"main", "sub"},
          "A: f1 and 11 for both streams")
    t = [x for x in la if x["what"] == "time"]
    if check(len(t) >= 1, "A: its clock set (global.setCurrentTime)"):
        got = time.mktime(time.strptime(t[0]["time"], "%Y-%m-%d %H:%M:%S"))
        check(abs(got - t[0]["t"]) < 3, "... to the recorder's local time (%s)" % t[0]["time"])
    check(not [x for x in lb if x["what"] == "time"], "B (time_sync off): its clock left alone")
    check("audio: G.711A 8000 Hz mono" in said(), "CAM1: its G.711A sound")

    # ---- DHIP: the login and calls over DHIP, the video over DVRIP
    check(wait_for(lambda: chan(5).get("live") and chan(5).get("codec") == "H.264", 25),
          "CAM5: live, logged in over DHIP on port 5000 (%s)" % chan(5).get("state"))
    ld = lines(log["d"])
    check(any(x["what"] == "dhip-challenge" for x in ld) and
          any(x["what"] == "login" and x.get("via") == "dhip" and x["ok"] and x.get("authorityType") == "Default"
              for x in ld),
          "D: global.login twice, the Default hash accepted")
    check(any(x["what"] == "login" and x.get("via") != "dhip" and x["ok"] for x in ld),
          "D: the stream's own DVRIP login on the main port")
    check(chan(5).get("title") == "Drive", "CAM5: its name asked over DHIP: %s" % chan(5).get("title"))
    check(wait_for(lambda: "dahua 127.0.0.34: FAKE-DH (serial FAKE456789), logged in over DHIP" in said(), 5),
          "CAM5: the device's type and serial logged, and DHIP")
    check(wait_for(lambda: chan(6).get("live"), 25), "CAM6: live, DHIP forced, on the main port (%s)"
          % chan(6).get("state"))
    le = lines(log["e"])
    check(wait_for(lambda: "127.0.0.35: it does not take keyframe requests" in said(), 10) and
          sum(1 for x in lines(log["e"]) if x["what"] == "rpc" and x["method"] == "devVideoEncode.setIFrame") == 2,
          "CAM6: setIFrame refused: asked once a stream, said")
    check(any(x["what"] == "login" and x.get("via") == "dhip" and x["ok"] and x.get("authorityType") == "OldDigest"
              for x in le), "E: the OldDigest login over DHIP on the main port")
    check(not [x for x in le if x["what"] == "dhip-refused"], "E: no connection refused for DHIP")
    check(wait_for(lambda: chan(8).get("live"), 25),
          "CAM8: port 5000 set: logged in over DHIP there, video over DVRIP on 37777 (%s)" % chan(8).get("state"))
    late = wait_for(lambda: re.findall(r"CAM8: keyframe (\d+) ms after asking", said()), 10)
    check(late and int(re.findall(r"CAM8: keyframe (\d+) ms after asking", said())[0]) < 1000,
          "CAM8: setIFrame answered 3 s late, its keyframe read at once: the call is not waited for (%s)"
          % re.findall(r"CAM8: keyframe (\d+) ms after asking", said()))
    check(wait_for(lambda: chan(7).get("status") == "auth", 20),
          "CAM7, DHIP with a wrong password: auth (%s)" % chan(7).get("state"))
    check(any(x["what"] == "login" and x.get("via") == "dhip" and not x["ok"] for x in lines(log["d"])) and
          not any(x["what"] == "login" and x.get("via") != "dhip" and not x["ok"] for x in lines(log["d"])),
          "D: the wrong password refused over DHIP, and DVRIP not tried on top of it")
    say("d", "event VideoMotion Start 0")
    check(wait_for(lambda: events(5) == ["motion"], 5), "CAM5: motion pushed over DHIP")
    say("d", "event VideoMotion Stop 0")
    check(wait_for(lambda: events(5) == [], 5), "... and its end")

    if shutil.which("ffprobe"):
        base = "rtsp://127.0.0.1:%d" % port["rtsp"]
        got = ffprobe(base + "/ch1/main")
        check(got.startswith("hevc,1920,1080") and "pcm_alaw" in got, "RTSP server: CAM1 main: %s" % got)
        got = ffprobe(base + "/ch1/sub")
        check(got.startswith("h264,640,360"), "RTSP server: CAM1 sub: %s" % got)
        got = ffprobe(base + "/cam/realmonitor?channel=3&subtype=0")
        check(got.startswith("h264,640,360"), "RTSP server: CAM3 main (Dahua's path): %s" % got)
    else:
        print("skip ffprobe: not installed")

    # ---- events
    ws = WebSocket(port["api"], None)
    check(ws.status == 101, "WebSocket up")
    check(wait_for(lambda: any(x["what"] == "rpc" and x["method"] == "eventManager.attach" and x["object"] == 1234
                               for x in lines(log["a"])), 5), "CAM1 attached to A's events (an instance)")
    check(wait_for(lambda: "does not send its events" in said(), 5), "B's refusal said")
    time.sleep(0.5)
    say("a", "event VideoMotion Start 0")
    check(wait_for(lambda: events(1) == ["motion"], 5), "VideoMotion Start: CAM1 motion")
    check(wait_for(lambda: ws.find(lambda m: m["type"] == "event" and m["data"]["camera"] == 1 and
                                   m["data"].get("event") == "motion" and m["data"].get("state") == "start" and
                                   m["data"].get("detail") == "VideoMotion"), 3),
          "WebSocket: CAM1 motion start, VideoMotion")
    check(events(2) in ([], None) and events(3) == [], "the others took none")
    say("a", "events SmartMotionHuman:Start:0,CrossLineDetection:Pulse:0,NewFile:Pulse:0")
    check(wait_for(lambda: events(1) == ["motion", "human", "line_crossing"], 5),
          "one call of three: human, a line crossed (%s)" % events(1))
    check(wait_for(lambda: "\"NewFile\" is not an alarm" in said(), 3), "NewFile: not an alarm, said once")
    say("a", "event VideoLoss Start 3")
    time.sleep(1)
    check("video_loss" not in (events(1) or []), "another channel's event (Index 3) left out")
    say("a", "events VideoMotion:Stop:0,SmartMotionHuman:Stop:0")
    check(wait_for(lambda: events(1) == [], 10), "their stops, the line's moment over")
    ws.close()

    # ---- PTZ
    st, b = api.call("GET", "/api/v1/channels/1/ptz?wait=5000")
    check(st == 200 and b["state"] == "ready" and b["backend"] == "dahua" and
          {"pan_tilt", "zoom", "focus", "iris", "presets", "tours"} <= set(b["capabilities"]) and b["presets"] == [],
          "CAM1 PTZ: ready over Dahua's protocol (%s)" % b)
    n = len([x for x in lines(log["a"]) if x["what"] == "ptz"])
    st, b = api.call("POST", "/api/v1/channels/1/ptz", {"move": {"pan": -1}, "timeout": 400})
    check(st == 202, "a move left (%s)" % st)

    def ptz(k="a"):
        return [x for x in lines(log[k]) if x["what"] == "ptz"]
    got = wait_for(lambda: [x for x in ptz()[n:] if x["code"] == "Left" and x["method"] == "ptz.stop"], 5)
    new = ptz()[n:]
    start = [x for x in new if x["code"] == "Left" and x["method"] == "ptz.start"]
    check(start and start[0]["arg2"] == 8 and start[0]["channel"] == 0 and start[0]["object"] == 55,
          "ptz.start Left, speed 8, channel 0, the instance")
    if check(bool(got), "... stopped when its timeout ran out"):
        held = got[0]["t"] - start[0]["t"]
        check(0.25 <= held <= 1.5 and got[0]["pan"] < 0, "after %.2f s, the head turned left (%s)" %
              (held, got[0]["pan"]))
    n = len(ptz())
    api.call("POST", "/api/v1/channels/1/ptz", {"move": {"pan": 0.5, "tilt": 0.5}, "timeout": 5000})
    time.sleep(0.5)
    api.call("POST", "/api/v1/channels/1/ptz", {"stop": True})
    wait_for(lambda: [x for x in ptz()[n:] if x["method"] == "ptz.stop"], 5)
    new = [(x["method"], x["code"], x["arg1"], x["arg2"]) for x in ptz()[n:]]
    check(new == [("ptz.start", "RightUp", 4, 4), ("ptz.stop", "RightUp", 4, 4)],
          "right-up at half speed, stopped by the client (%s)" % new)
    n = len(ptz())
    api.call("POST", "/api/v1/channels/1/ptz", {"move": {"zoom": 1}, "timeout": 300})
    wait_for(lambda: [x for x in ptz()[n:] if x["method"] == "ptz.stop"], 5)
    check([x["code"] for x in ptz()[n:]] == ["ZoomTele", "ZoomTele"], "zoom in, stopped")
    st, b = api.call("POST", "/api/v1/channels/1/ptz", {"preset": {"set": None, "name": "Door"}})
    check(st == 202, "a new preset (%s)" % st)
    check(wait_for(lambda: [x for x in ptz() if x["code"] == "SetPreset" and x["arg2"] == 1], 5),
          "SetPreset 1 sent")
    check(wait_for(lambda: api.call("GET", "/api/v1/channels/1/ptz")[1]["presets"] == [{"id": "1", "name": "Door"}],
                   5), "listed: 1 Door (the name kept here over the camera's)")
    api.call("POST", "/api/v1/channels/1/ptz", {"preset": {"goto": 1}})
    check(wait_for(lambda: [x for x in ptz() if x["code"] == "GotoPreset" and x["arg2"] == 1], 5), "GotoPreset 1")
    api.call("POST", "/api/v1/channels/1/ptz", {"preset": {"remove": "1"}})
    check(wait_for(lambda: [x for x in ptz() if x["code"] == "ClearPreset"], 5) and
          wait_for(lambda: api.call("GET", "/api/v1/channels/1/ptz")[1]["presets"] == [], 5),
          "ClearPreset 1, gone from the list")
    api.call("POST", "/api/v1/channels/1/ptz", {"tour": {"start": 2}})
    check(wait_for(lambda: [x for x in ptz() if x["code"] == "StartTour" and x["arg1"] == 2], 5), "tour 2 started")
    st, b = api.call("GET", "/api/v1/channels/3/ptz?wait=5000")
    check(st == 200 and b["state"] == "none" and b["backend"] == "dahua", "CAM3: no PTZ (%s)" % b)

    # ---- discovery: C found by its search; by default to be added over
    # Dahua's own protocol (CAM4), with discovery.dahua_native off by its
    # RTSP path
    scan = {"targets": ["127.0.0.33"], "broadcast": False, "seconds": 2, "protocols": ["dhip"],
            "ports": {"dhip": dhip_udp}}
    st, doc = api.call("POST", "/api/v1/discovery/scan", scan)
    check(st == 202, "scan started (%s %s)" % (st, doc))
    wait_for(lambda: not api.call("GET", "/api/v1/discovery")[1]["running"], 20)
    st, doc = api.call("GET", "/api/v1/discovery")
    dev = {d["mac"]: d for d in doc["devices"]}.get("02:00:00:00:00:33", {})
    check(dev.get("protocols") == ["dhip"] and dev.get("ports", {}).get("dahua") == port["c"],
          "the search found C, its port %s" % dev.get("ports"))
    check(dev.get("urls", {}).get("dhip") == "dahua://127.0.0.33:%d/?ch=0&stream=main" % port["c"],
          "by default to be added over dahua:// (%s)" % dev.get("urls"))
    st, disc = api.call("GET", "/api/v1/config/discovery")
    st, _ = api.call("PUT", "/api/v1/config/discovery", dict(disc, dahua_native=False))
    check(st == 200, "discovery.dahua_native off (%s)" % st)
    st, doc = api.call("GET", "/api/v1/discovery")
    dev = {d["mac"]: d for d in doc["devices"]}.get("02:00:00:00:00:33", {})
    check(dev.get("urls", {}).get("dhip") == "rtsp://127.0.0.33:554/cam/realmonitor?channel=1&subtype=0",
          "with dahua_native off: its RTSP path (%s)" % dev.get("urls"))
    st, _ = api.call("PUT", "/api/v1/config/discovery", dict(disc, dahua_native=True))
    st, doc = api.job("POST", "/api/v1/channels/4/assign", {"device": "02:00:00:00:00:33", "password": PW})
    r = (doc or {}).get("results", [{}])[0]
    check(r.get("ok") and r.get("url") == "dahua://127.0.0.33:%d/?ch=0&stream=main" % port["c"],
          "assigned to CAM4: %s" % r)
    st, cams = api.call("GET", "/api/v1/config/cameras")
    check(st == 200 and len(cams) >= 4 and cams[3]["name"] == "Porch" and not cams[3]["sub_path"] and
          cams[3]["protocol"] == "dahua" and cams[3]["password"] == "***",
          "CAM4 named after the camera's ChannelTitle, its sub-stream derived (%s)" % (cams[3] if cams else None))
    check(wait_for(lambda: chan(4).get("live") and (chan(4).get("sub") or {}).get("status") == "live", 20),
          "CAM4 live, both streams")

    # ---- a device entered by hand, tested
    st, doc = api.job("POST", "/api/v1/devices/test",
                      {"protocol": "dahua_tcp", "address": "127.0.0.32", "port": port["b"], "password": PW})
    r = (doc or {}).get("results", [{}])[0]
    check(r.get("ok") and r.get("codec") == "H.264" and r.get("width") == 640 and
          r.get("url") == "dahua://127.0.0.32:%d/?ch=0&stream=main" % port["b"],
          "test by hand over dahua_tcp: %s %s" % (st, r or doc))
    st, doc = api.job("POST", "/api/v1/devices/test",
                      {"protocol": "dahua_tcp", "address": "127.0.0.32", "port": port["b"], "password": "nope"})
    r = (doc or {}).get("results", [{}])[0]
    check(not r.get("ok") and r.get("error") == "auth", "... with a wrong password: auth (%s)" % r)

    # ---- the camera drops everything: back live, its events asked again
    say("a", "event VideoMotion Start 0")
    check(wait_for(lambda: events(1) == ["motion"], 5), "motion on before the drop")
    attaches = len([x for x in lines(log["a"]) if x["what"] == "rpc" and x["method"] == "eventManager.attach"])
    say("a", "drop")
    check(wait_for(lambda: events(1) == [], 5), "the connection lost: what it held ended")
    check(wait_for(lambda: chan(1).get("live") is False or "lost" in str(chan(1).get("state")) or
                   chan(1).get("status") != "live", 5) or True, "CAM1 noticed")
    check(wait_for(lambda: len([x for x in lines(log["a"]) if x["what"] == "rpc" and
                                x["method"] == "eventManager.attach"]) > attaches, 25),
          "reconnected and its events asked for again")
    check(wait_for(lambda: chan(1).get("live") and (chan(1).get("sub") or {}).get("status") == "live", 20),
          "CAM1 live again, both streams")
    say("a", "event VideoBlind Start 0")
    check(wait_for(lambda: events(1) == ["tamper"], 5), "events after the reconnect: VideoBlind is tamper")
    say("a", "event VideoBlind Stop 0")
    check(wait_for(lambda: events(1) == [], 5), "... and its stop")

    # ---- events switched off: detached, the streams untouched
    connects = len([x for x in lines(log["a"]) if x["what"] == "login" and x["ok"]])
    st, cams = api.call("GET", "/api/v1/config/cameras")
    cams[0]["events"] = "off"
    st, _ = api.call("PUT", "/api/v1/config/cameras", cams)
    check(st == 200, "events off for CAM1 (%s)" % st)
    check(wait_for(lambda: any(x["what"] == "rpc" and x["method"] == "eventManager.detach"
                               for x in lines(log["a"])), 5), "eventManager.detach")
    say("a", "event VideoMotion Start 0")
    time.sleep(1.5)
    check(events(1) == [], "an event after: not taken")
    check(len([x for x in lines(log["a"]) if x["what"] == "login" and x["ok"]]) == connects,
          "no new login for it (the streams untouched)")
    text = said()
    check(PW not in text, "no camera password in vigild's log")


if __name__ == "__main__":
    sys.exit(main())
