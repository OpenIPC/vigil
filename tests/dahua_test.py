#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""End-to-end test of Dahua cameras over Dahua's own protocol (dahua://,
src/core/source/source_dahua.c) against tests/dahua_server.py.

    dahua_test.py VIGILD DATA_DIR

Two fake Dahua cameras on 127.0.0.x, each on a free TCP port:
  A  .31  the older dialect (version 5: f1 / 11 live view), an H.265
          1920x1080 main stream with G.711A sound and an H.264 sub-stream
  B  .32  the newer dialect (version 6: the text commands), H.264, RPC
          answers in 9-byte parts, media in 1000-byte packets
and vigild with CAM1 on A, CAM2 on A with a wrong password, CAM3 on B;
the API and the RTSP server without logins. Then: the logins, both
streams of A and B's main stream live and through vigild's RTSP server
(ffprobe), the channels' names from the cameras; A dropping every
connection and CAM1 back live. Only the standard library and ffprobe
(skipped without it).
"""
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request

from test_ports import free_port

HERE = os.path.dirname(os.path.abspath(__file__))
PW = "camsecret"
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
            return [json.loads(x) for x in f if x.strip()]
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
    port = {k: free_port() for k in ("a", "b", "api", "rtsp")}
    ctl = {k: free_port(socket.SOCK_DGRAM) for k in ("a", "b")}
    log = {k: os.path.join(tmp, "cam_%s.log" % k) for k in ("a", "b")}

    def cam(k, host, clip, *extra):
        out = open(os.path.join(tmp, "cam_%s.out" % k), "w")
        procs.append(subprocess.Popen([sys.executable, os.path.join(HERE, "dahua_server.py"), clip, "--host", host,
                                       "--port", str(port[k]), "--password", PW, "--ctl", str(ctl[k]),
                                       "--log", log[k]] + list(extra), stdout=out, stderr=subprocess.STDOUT))
    cam("a", "127.0.0.31", h265, "--width", "1920", "--height", "1080", "--sub-file", h264, "--audio", "pcma",
        "--title", "Gate", "--version", "5")
    cam("b", "127.0.0.32", h264, "--version", "6", "--rpc-split", "9", "--chunk", "1000", "--title", "Yard")
    cfg = os.path.join(tmp, "vigil.yaml")
    with open(cfg, "w") as f:
        f.write("cameras:\n"
                "  - url: \"dahua://admin:%s@127.0.0.31:%d/?ch=0&stream=main\"\n"
                "  - url: \"dahua://admin:wrong@127.0.0.31:%d/?ch=0\"\n"
                "  - url: \"dahua://admin:%s@127.0.0.32:%d/\"\n"
                "record:\n  path: \"\"\n"
                "api:\n  listen: \"127.0.0.1:%d\"\n  auth: false\n"
                "rtsp_server:\n  port: %d\n  auth: false\n"
                "onvif_server:\n  enabled: false\nnetip_server:\n  enabled: false\nweb:\n  enabled: false\n"
                % (PW, port["a"], port["a"], PW, port["b"], port["api"], port["rtsp"]))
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
    lb = lines(log["b"])
    check(any(x["what"] == "text" and x["method"] == "AddObject" for x in lb) and
          any(x["what"] == "ack" and x["ok"] for x in lb) and
          any(x["what"] == "monitor" and x["state"] == "start" and x["stream"] == "main" for x in lb),
          "B: AddObject, AckSubChannel, Monitor.General")
    la = lines(log["a"])
    check(any(x["what"] == "subconn" and x["ok"] for x in la) and
          {x["stream"] for x in la if x["what"] == "monitor" and x["state"] == "start"} == {"main", "sub"},
          "A: f1 and 11 for both streams")
    check("audio: G.711A 8000 Hz mono" in said(), "CAM1: its G.711A sound")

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

    # ---- the camera drops everything: back live
    logins = len([x for x in lines(log["a"]) if x["what"] == "login" and x["ok"]])
    say("a", "drop")
    check(wait_for(lambda: len([x for x in lines(log["a"]) if x["what"] == "login" and x["ok"]]) >= logins + 2, 25),
          "reconnected, both streams logged in again")
    check(wait_for(lambda: chan(1).get("live") and (chan(1).get("sub") or {}).get("status") == "live", 20),
          "CAM1 live again, both streams")
    text = said()
    check(PW not in text, "no camera password in vigild's log")


if __name__ == "__main__":
    sys.exit(main())
